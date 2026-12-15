"""Rule-based post-training Gaussian splat floater/noise cleanup."""
from __future__ import annotations

import json
import os
import re
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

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


def _pano_key(fr: Dict[str, Any], pos: np.ndarray) -> Any:
    fp = fr.get("file_path") or ""
    if fp:
        stem = Path(fp).stem
        m = re.match(r"^(frame_\d+)", stem)
        if m:
            return m.group(1)
        if "_" in stem:
            return stem.rsplit("_", 1)[0]
    return (round(float(pos[0]), 2), round(float(pos[1]), 2), round(float(pos[2]), 2))


def _resolve_cameras(
    in_ply: Path,
    transforms_json: Optional[Path] = None,
) -> Tuple[Optional[np.ndarray], Optional[np.ndarray], Optional[np.ndarray], Optional[str]]:
    """Resolves (cam_pos, cam_fwd, pano_ids, warning) matching Recon360CameraPath."""
    ws = in_ply.parent.parent
    tf_path = transforms_json
    frame_type = "transforms" if (tf_path is not None and tf_path.is_file()) else "ns_dataparser"

    sidecar_path = Path(str(in_ply) + ".pf360.json")
    if sidecar_path.is_file():
        try:
            sc = json.loads(sidecar_path.read_text(encoding="utf-8"))
            frame_type = sc.get("frame", "ns_dataparser")
            cam_file = sc.get("camerasFile") or ""
            if cam_file:
                cp = Path(cam_file)
                if not cp.is_absolute():
                    cp = ws / cp
                if cp.is_file():
                    tf_path = cp
        except Exception:
            pass

    if tf_path is None or not tf_path.is_file():
        lfs_tf = ws / "training" / "lfs_input" / "transforms.json"
        proc_tf = ws / "processed" / "transforms.json"
        if lfs_tf.is_file():
            tf_path = lfs_tf
            frame_type = "transforms"
        elif proc_tf.is_file():
            tf_path = proc_tf

    if tf_path is None or not tf_path.is_file():
        return None, None, None, None

    try:
        tf = json.loads(tf_path.read_text(encoding="utf-8"))
    except Exception as e:
        return None, None, None, f"Could not read cameras ({e}); skipping visibility/distance rules."

    frames = tf.get("frames") or []
    if not frames:
        return None, None, None, None

    T = None
    scale = 1.0
    if frame_type != "transforms":
        dp_cands = list((ws / "training").rglob("dataparser_transforms.json")) if (ws / "training").is_dir() else []
        if not dp_cands:
            return None, None, None, "No dataparser_transforms.json for Nerfstudio frame; skipping visibility/distance rules."
        dp_path = max(dp_cands, key=lambda p: p.stat().st_mtime)
        dp = json.loads(dp_path.read_text(encoding="utf-8"))
        T = np.asarray(dp["transform"], dtype=np.float64)  # (3, 4)
        scale = float(dp["scale"])
        if "applied_transform" in tf:
            A = np.asarray(tf["applied_transform"], dtype=np.float64)[:3, :3]
            T = np.hstack([T[:, :3] @ A.T, T[:, 3:4]])

    raw_pos: List[np.ndarray] = []
    raw_fwd: List[np.ndarray] = []
    keys: List[Any] = []
    for fr in frames:
        m = np.asarray(fr["transform_matrix"], dtype=np.float64)
        p = m[:3, 3]
        f = -m[:3, 2]
        if T is not None:
            p = scale * (T[:, :3] @ p + T[:, 3])
            f = T[:, :3] @ f
        fn = float(np.linalg.norm(f))
        if fn > 1e-9:
            f = f / fn
        raw_pos.append(p)
        raw_fwd.append(f)
        keys.append(_pano_key(fr, p))

    # Group by panorama and sample up to 128 panoramas (keeping all views per panorama)
    pano_order: List[Any] = []
    pano_map: Dict[Any, int] = {}
    for k in keys:
        if k not in pano_map:
            pano_map[k] = len(pano_order)
            pano_order.append(k)

    step = max(1, len(pano_order) // 128)
    kept_panos = {pano_order[i]: idx for idx, i in enumerate(range(0, len(pano_order), step))}
    sel_pos, sel_fwd, sel_pano = [], [], []
    for p, f, k in zip(raw_pos, raw_fwd, keys):
        if k in kept_panos:
            sel_pos.append(p)
            sel_fwd.append(f)
            sel_pano.append(kept_panos[k])

    if not sel_pos:
        return None, None, None, None
    return np.array(sel_pos, dtype=np.float64), np.array(sel_fwd, dtype=np.float64), np.array(sel_pano, dtype=np.int32), None


def clean_splat_ply(
    in_ply: Path,
    out_ply: Path,
    transforms_json: Optional[Path] = None,
    min_views: int = 2,
    dist_factor: float = 0.0,
    fog_opacity_thresh: float = 0.0,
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

    cam_pos, cam_fwd, pano_ids, cam_warn = _resolve_cameras(in_ply, transforms_json)
    warnings_list: List[str] = [cam_warn] if cam_warn else []

    # Robust splat bbox for frame sanity check + voxel outlier grid
    p_lo = np.percentile(pos, 1.0, axis=0)
    p_hi = np.percentile(pos, 99.0, axis=0)
    core_span = np.maximum(p_hi - p_lo, 1.0)

    # Frame sanity check: camera centres must lie inside expanded robust splat bbox
    if cam_pos is not None and len(cam_pos) > 0:
        bbox_lo = p_lo - 0.5 * core_span
        bbox_hi = p_hi + 0.5 * core_span
        inside = np.all((cam_pos >= bbox_lo) & (cam_pos <= bbox_hi), axis=1)
        if float(np.mean(inside)) < 0.5:
            warnings_list.append("Camera centres lie outside expanded splat bbox (coordinate frame mismatch); skipping visibility/distance rules.")
            cam_pos = None

    # Rule 1 & 2: Visibility (grouped by panorama) + Distance from capture cameras
    if cam_pos is not None and len(cam_pos) > 0 and pano_ids is not None:
        cmin = cam_pos.min(axis=0)
        cmax = cam_pos.max(axis=0)
        extent = max(float(np.max(cmax - cmin)), 1.0)
        max_dist2 = (dist_factor * extent) ** 2 if dist_factor > 0 else np.inf

        num_panos = int(pano_ids.max()) + 1
        vis_counts = np.zeros(n, dtype=np.int32)
        min_dist2 = np.full(n, np.inf, dtype=np.float64)
        chunk = 250_000
        for s0 in range(0, n, chunk):
            s1 = min(n, s0 + chunk)
            p = pos[s0:s1]  # (C, 3)
            seen_pano = np.zeros((s1 - s0, num_panos), dtype=bool)
            for m0 in range(0, len(cam_pos), 32):
                m1 = min(len(cam_pos), m0 + 32)
                d = p[:, None, :] - cam_pos[None, m0:m1, :]  # (C, B, 3)
                d2 = np.sum(d * d, axis=2)
                min_dist2[s0:s1] = np.minimum(min_dist2[s0:s1], np.min(d2, axis=1))
                if min_views > 0:
                    z = np.sum(d * cam_fwd[None, m0:m1, :], axis=2)
                    in_front = (z > 0.01) & (z * z >= 0.25 * d2)  # ~60 deg half-angle cone
                    for b in range(m1 - m0):
                        seen_pano[:, pano_ids[m0 + b]] |= in_front[:, b]
            if min_views > 0:
                vis_counts[s0:s1] = np.sum(seen_pano, axis=1)
        if min_views > 0:
            drop_vis = vis_counts < min_views
        if dist_factor > 0:
            drop_dist = min_dist2 > max_dist2

    # Rule 3: Fog (large scale + low opacity; disabled when fog_opacity_thresh <= 0)
    names = arr.dtype.names or ()
    has_scales = "scale_0" in names and "scale_1" in names and "scale_2" in names
    max_log_scale = np.maximum(arr["scale_0"], np.maximum(arr["scale_1"], arr["scale_2"])) if has_scales else None
    if fog_opacity_thresh > 0.0 and "opacity" in names and max_log_scale is not None:
        op = 1.0 / (1.0 + np.exp(-np.clip(arr["opacity"].astype(np.float64), -30.0, 30.0)))
        thresh_log_scale = float(np.percentile(max_log_scale, fog_scale_percentile))
        drop_fog = (max_log_scale > thresh_log_scale) & (op < fog_opacity_thresh)

    # Rule 4: Voxel-density statistical outlier removal (O(N), sky-safe: skips far/background and large splats)
    if outlier_min_neighbors > 0 and n >= 32:
        core_ext = max(float(np.max(p_hi - p_lo)), 1e-3)
        grid_div = max(8.0, min(96.0, float(n) ** (1.0 / 3.0) * 1.5))
        cell_size = core_ext / grid_div
        coords = np.floor((pos - p_lo) / cell_size).astype(np.int64)
        off = 1 << 20
        cx = np.clip(coords[:, 0] + off, 0, (1 << 21) - 1)
        cy = np.clip(coords[:, 1] + off, 0, (1 << 21) - 1)
        cz = np.clip(coords[:, 2] + off, 0, (1 << 21) - 1)
        keys = (cx << 42) | (cy << 21) | cz
        uniq, counts = np.unique(keys, return_counts=True)
        idx = np.searchsorted(uniq, keys)
        drop_out = counts[idx] <= outlier_min_neighbors
        if max_log_scale is not None:
            large_thresh = float(np.percentile(max_log_scale, 90.0))
            drop_out &= (max_log_scale <= large_thresh)
        if cam_pos is not None and len(cam_pos) > 0:
            near_r2 = (2.5 * max(float(np.max(cam_pos.max(axis=0) - cam_pos.min(axis=0))), 1.0)) ** 2
            drop_out &= (min_dist2 <= near_r2)
        else:
            q_lo = np.percentile(pos, 2.0, axis=0)
            q_hi = np.percentile(pos, 98.0, axis=0)
            drop_out &= np.all((pos >= q_lo) & (pos <= q_hi), axis=1)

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
        "warnings": warnings_list,
    }
