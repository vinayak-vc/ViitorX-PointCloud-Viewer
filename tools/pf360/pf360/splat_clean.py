"""Rule-based post-training Gaussian splat floater/noise cleanup."""
from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Any, Dict, Optional, Tuple

import numpy as np


def _read_binary_ply(path: Path) -> Tuple[bytes, np.ndarray, Dict[str, int]]:
    """Reads a binary little-endian 3DGS PLY into (header_bytes, structured_array, prop_map)."""
    with open(path, "rb") as f:
        header_lines = []
        vertex_count = 0
        props: list[Tuple[str, str]] = []
        in_vertex = False
        while True:
            line = f.readline()
            if not line:
                raise ValueError(f"Unexpected EOF in PLY header: {path}")
            header_lines.append(line)
            s = line.decode("ascii", errors="replace").strip()
            if s.startswith("element "):
                parts = s.split()
                in_vertex = len(parts) >= 3 and parts[1] == "vertex"
                if in_vertex:
                    vertex_count = int(parts[2])
            elif in_vertex and s.startswith("property "):
                parts = s.split()
                if len(parts) >= 3:
                    props.append((parts[1], parts[2]))
            elif s == "end_header":
                break
        data_offset = f.tell()

    dtype_map = {
        "float": "<f4", "float32": "<f4",
        "double": "<f8", "float64": "<f8",
        "uchar": "u1", "uint8": "u1",
        "int": "<i4", "int32": "<i4",
    }
    dt = np.dtype([(name, dtype_map.get(t, "<f4")) for t, name in props])
    arr = np.memmap(path, dtype=dt, mode="r", offset=data_offset, shape=(vertex_count,))
    prop_idx = {name: i for i, (_, name) in enumerate(props)}
    return b"".join(header_lines), np.array(arr), prop_idx


def _write_binary_ply(out_path: Path, header_bytes: bytes, arr: np.ndarray) -> None:
    """Writes filtered vertex array with updated vertex count atomically."""
    header_str = header_bytes.decode("ascii", errors="replace")
    lines = []
    for ln in header_str.splitlines(keepends=True):
        if ln.strip().startswith("element vertex "):
            lines.append(f"element vertex {len(arr)}\n")
        else:
            lines.append(ln)
    new_hdr = "".join(lines).encode("ascii")
    tmp = out_path.with_suffix(out_path.suffix + ".tmp")
    with open(tmp, "wb") as f:
        f.write(new_hdr)
        f.write(arr.tobytes())
    os.replace(tmp, out_path)


def clean_splat_ply(
    in_ply: Path,
    out_ply: Path,
    transforms_json: Optional[Path] = None,
    min_views: int = 2,
    dist_factor: float = 3.0,
    fog_opacity_thresh: float = 0.25,
    fog_scale_percentile: float = 99.0,
    outlier_min_neighbors: int = 2,
) -> Dict[str, Any]:
    """Applies 4 rule-based floater filters and writes out_ply (never overwrites in_ply)."""
    if in_ply.resolve() == out_ply.resolve():
        raise ValueError("out_ply must differ from in_ply")

    hdr, arr, _ = _read_binary_ply(in_ply)
    n = len(arr)
    if n == 0:
        _write_binary_ply(out_ply, hdr, arr)
        return {"total": 0, "kept": 0, "removedVisibility": 0, "removedDistance": 0, "removedFog": 0, "removedOutliers": 0}

    pos = np.column_stack([arr["x"], arr["y"], arr["z"]]).astype(np.float64, copy=False)
    drop_vis = np.zeros(n, dtype=bool)
    drop_dist = np.zeros(n, dtype=bool)
    drop_fog = np.zeros(n, dtype=bool)
    drop_out = np.zeros(n, dtype=bool)

    cam_pos = None
    cam_fwd = None
    if transforms_json and transforms_json.is_file():
        with open(transforms_json, "r", encoding="utf-8") as f:
            tf = json.load(f)
        frames = tf.get("frames") or []
        if frames:
            step = max(1, len(frames) // 128)
            sub = frames[::step]
            cam_pos = np.array([np.asarray(fr["transform_matrix"], dtype=np.float64)[:3, 3] for fr in sub])
            cam_fwd = np.array([-np.asarray(fr["transform_matrix"], dtype=np.float64)[:3, 2] for fr in sub])
            norms = np.linalg.norm(cam_fwd, axis=1, keepdims=True)
            cam_fwd = cam_fwd / np.maximum(norms, 1e-9)

    # Rule 1 & 2: Visibility + Distance from capture cameras
    if cam_pos is not None and len(cam_pos) > 0:
        cmin = cam_pos.min(axis=0)
        cmax = cam_pos.max(axis=0)
        extent = max(float(np.max(cmax - cmin)), 1.0)
        max_dist2 = (dist_factor * extent) ** 2 if dist_factor > 0 else np.inf

        vis_counts = np.zeros(n, dtype=np.int32)
        min_dist2 = np.full(n, np.inf, dtype=np.float64)
        # Chunk over splats to bound memory
        chunk = 250_000
        for s0 in range(0, n, chunk):
            s1 = min(n, s0 + chunk)
            p = pos[s0:s1]  # (C, 3)
            # (C, 1, 3) - (1, M, 3) -> process in camera batches of 32
            for m0 in range(0, len(cam_pos), 32):
                m1 = min(len(cam_pos), m0 + 32)
                d = p[:, None, :] - cam_pos[None, m0:m1, :]  # (C, B, 3)
                d2 = np.sum(d * d, axis=2)
                min_dist2[s0:s1] = np.minimum(min_dist2[s0:s1], np.min(d2, axis=1))
                if min_views > 0:
                    z = np.sum(d * cam_fwd[None, m0:m1, :], axis=2)
                    in_front = (z > 0.01) & (z * z >= 0.25 * d2)  # ~60 deg half-angle cone
                    vis_counts[s0:s1] += np.sum(in_front, axis=1)
        if min_views > 0:
            drop_vis = vis_counts < min_views
        if dist_factor > 0:
            drop_dist = min_dist2 > max_dist2

    # Rule 3: Fog (large scale + low opacity)
    names = arr.dtype.names or ()
    if "opacity" in names and "scale_0" in names and "scale_1" in names and "scale_2" in names:
        op = 1.0 / (1.0 + np.exp(-np.clip(arr["opacity"].astype(np.float64), -30.0, 30.0)))
        max_log_scale = np.maximum(arr["scale_0"], np.maximum(arr["scale_1"], arr["scale_2"]))
        thresh_log_scale = float(np.percentile(max_log_scale, fog_scale_percentile))
        drop_fog = (max_log_scale > thresh_log_scale) & (op < fog_opacity_thresh)

    # Rule 4: Voxel-density statistical outlier removal (O(N))
    if outlier_min_neighbors > 0 and n >= 32:
        p_lo = np.percentile(pos, 1.0, axis=0)
        p_hi = np.percentile(pos, 99.0, axis=0)
        core_ext = max(float(np.max(p_hi - p_lo)), 1e-3)
        grid_div = max(8.0, min(96.0, float(n) ** (1.0 / 3.0) * 1.5))
        cell_size = core_ext / grid_div
        coords = np.floor((pos - p_lo) / cell_size).astype(np.int64)
        # Pack into 64-bit key (21 bits per axis, offset by 1<<20)
        off = 1 << 20
        cx = np.clip(coords[:, 0] + off, 0, (1 << 21) - 1)
        cy = np.clip(coords[:, 1] + off, 0, (1 << 21) - 1)
        cz = np.clip(coords[:, 2] + off, 0, (1 << 21) - 1)
        keys = (cx << 42) | (cy << 21) | cz
        uniq, counts = np.unique(keys, return_counts=True)
        idx = np.searchsorted(uniq, keys)
        drop_out = counts[idx] <= outlier_min_neighbors

    drop = drop_vis | drop_dist | drop_fog | drop_out
    kept_arr = arr[~drop]
    _write_binary_ply(out_ply, hdr, kept_arr)
    return {
        "total": int(n),
        "kept": int(len(kept_arr)),
        "removedVisibility": int(np.sum(drop_vis)),
        "removedDistance": int(np.sum(drop_dist)),
        "removedFog": int(np.sum(drop_fog)),
        "removedOutliers": int(np.sum(drop_out)),
    }
