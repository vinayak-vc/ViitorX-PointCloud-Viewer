"""Lift per-view 2D semantic label maps into a per-splat <ply>.labels.bin sidecar."""
from __future__ import annotations

import argparse
import json
import os
import struct
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np

from pf360.splat_clean import _read_binary_ply

LABELS_MAGIC = b"PFLB"
LABELS_VERSION = 1


def write_labels_sidecar(out_path: Path, labels: np.ndarray, class_names: List[str]) -> None:
    """Writes a viewer-owned PFLB v1 sidecar (<ply>.labels.bin) atomically."""
    labels_u16 = np.asarray(labels, dtype="<u2")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_path.with_suffix(out_path.suffix + ".tmp")
    with open(tmp, "wb") as f:
        f.write(LABELS_MAGIC)
        f.write(struct.pack("<IQI", LABELS_VERSION, len(labels_u16), len(class_names)))
        for name in class_names:
            raw = name.encode("utf-8", errors="replace")[:65535]
            f.write(struct.pack("<H", len(raw)))
            f.write(raw)
        f.write(labels_u16.tobytes())
    os.replace(tmp, out_path)


def read_labels_sidecar(path: Path) -> Tuple[List[str], np.ndarray]:
    """Reads and validates a PFLB v1 sidecar, returning (class_names, uint16 labels)."""
    with open(path, "rb") as f:
        magic = f.read(4)
        if magic != LABELS_MAGIC:
            raise ValueError(f"Invalid label sidecar magic in {path}: {magic!r}")
        ver, splat_count, class_count = struct.unpack("<IQI", f.read(16))
        if ver != LABELS_VERSION:
            raise ValueError(f"Unsupported label sidecar version {ver} in {path}")
        names: List[str] = []
        for _ in range(class_count):
            (nlen,) = struct.unpack("<H", f.read(2))
            names.append(f.read(nlen).decode("utf-8", errors="replace"))
        arr = np.frombuffer(f.read(splat_count * 2), dtype="<u2").copy()
        if len(arr) != splat_count:
            raise ValueError(f"Truncated label payload in {path}: expected {splat_count}, got {len(arr)}")
    return names, arr


def _load_class_names(id2label_path: Optional[Path], max_id: int) -> List[str]:
    """Builds class list where index 0 is 'Unlabeled' and 1..K map raw ID + 1."""
    mapping: Dict[int, str] = {}
    if id2label_path and id2label_path.is_file():
        raw = json.loads(id2label_path.read_text(encoding="utf-8"))
        for k, v in raw.items():
            mapping[int(k)] = str(v).split(",")[0].strip() or f"class_{k}"
            max_id = max(max_id, int(k))
    names = ["Unlabeled"]
    for i in range(max_id + 1):
        names.append(mapping.get(i, f"class_{i}"))
    return names


def _find_label_file(labels_dir: Path, file_path: str) -> Optional[Path]:
    p = Path(file_path)
    for cand in (labels_dir / (p.name + ".png"), labels_dir / p.name, labels_dir / (p.stem + ".png")):
        if cand.is_file():
            return cand
    return None


def _read_ply_xyz(path: Path) -> np.ndarray:
    """Reads only (N, 3) float32 xyz from a binary_little_endian PLY without copying all properties."""
    dtype_map = {
        "char": "i1", "int8": "i1",
        "uchar": "u1", "uint8": "u1",
        "short": "<i2", "int16": "<i2",
        "ushort": "<u2", "uint16": "<u2",
        "int": "<i4", "int32": "<i4",
        "uint": "<u4", "uint32": "<u4",
        "float": "<f4", "float32": "<f4",
        "double": "<f8", "float64": "<f8",
    }
    with open(path, "rb") as f:
        fmt_ok = False
        vertex_count = 0
        props: List[Tuple[str, str]] = []
        in_vertex = False
        while True:
            line = f.readline()
            if not line:
                raise ValueError(f"Unexpected EOF in PLY header: {path}")
            s = line.decode("ascii", errors="replace").strip()
            if s.startswith("format "):
                if s != "format binary_little_endian 1.0":
                    raise ValueError(f"Unsupported PLY format (expected binary_little_endian 1.0): {s}")
                fmt_ok = True
            elif s.startswith("element "):
                parts = s.split()
                in_vertex = len(parts) >= 3 and parts[1] == "vertex"
                if in_vertex:
                    vertex_count = int(parts[2])
            elif in_vertex and s.startswith("property "):
                parts = s.split()
                if len(parts) >= 3:
                    if parts[1] == "list" or parts[1] not in dtype_map:
                        raise ValueError(f"Unsupported PLY property type in {path}: {s}")
                    props.append((parts[1], parts[2]))
            elif s == "end_header":
                break
        if not fmt_ok:
            raise ValueError(f"Missing PLY format line in {path}")
        data_offset = f.tell()
    dt = np.dtype([(name, dtype_map[t]) for t, name in props])
    file_size = path.stat().st_size
    needed = data_offset + vertex_count * dt.itemsize
    if file_size < needed:
        raise ValueError(f"Truncated PLY {path}: size {file_size} < expected {needed}")
    mm = np.memmap(path, dtype=dt, mode="r", offset=data_offset, shape=(vertex_count,))
    pos = np.empty((vertex_count, 3), dtype=np.float32)
    pos[:, 0] = mm["x"]
    pos[:, 1] = mm["y"]
    pos[:, 2] = mm["z"]
    del mm
    return pos


def lift_labels_from_views(
    ply_path: Path,
    transforms_path: Path,
    labels_dir: Path,
    out_path: Optional[Path] = None,
    id2label_path: Optional[Path] = None,
    chunk_size: int = 250_000,
    max_views: int = 400,
    downsample: int = 4,
    depth_rel_tol: float = 0.02,
    depth_abs_tol: float = 0.05,
    progress_cb=None,
) -> Dict[str, object]:
    """Projects splat centres into labelled camera views with z-buffer occlusion test and writes uint16 labels."""
    from PIL import Image

    pos = _read_ply_xyz(ply_path)
    n_splats = len(pos)

    tf = json.loads(transforms_path.read_text(encoding="utf-8"))
    frames = tf.get("frames") or []
    default_fl_x = float(tf.get("fl_x", 0.0))
    default_fl_y = float(tf.get("fl_y", default_fl_x))
    default_cx = float(tf.get("cx", 0.0))
    default_cy = float(tf.get("cy", 0.0))
    default_w = int(tf.get("w", 0))
    default_h = int(tf.get("h", 0))

    # Collect view metadata lazily (do NOT load all label PNGs into RAM upfront).
    cand_views = []
    for fr in frames:
        lfile = _find_label_file(labels_dir, fr.get("file_path", ""))
        mat = fr.get("transform_matrix")
        if lfile is None or mat is None:
            continue
        fl_x = float(fr.get("fl_x", default_fl_x))
        fl_y = float(fr.get("fl_y", default_fl_y or fl_x))
        if fl_x <= 0.0 or fl_y <= 0.0:
            continue
        c2w = np.asarray(mat, dtype=np.float64)
        w2c = np.linalg.inv(c2w).astype(np.float32)
        cand_views.append((lfile, w2c, fl_x, fl_y, fr.get("cx", default_cx), fr.get("cy", default_cy)))

    if max_views > 0 and len(cand_views) > max_views:
        step = len(cand_views) / float(max_views)
        cand_views = [cand_views[int(i * step)] for i in range(max_views)]

    ds = max(1, int(downsample))
    views = []
    max_raw_lbl = 0
    for lfile, w2c, fl_x, fl_y, raw_cx, raw_cy in cand_views:
        with Image.open(lfile) as im:
            raw_w, raw_h = im.size
            lbl_full = np.asarray(im.convert("L"), dtype=np.uint8)
        lbl_ds = lbl_full[::ds, ::ds].copy()
        h, w = lbl_ds.shape[:2]
        if lbl_ds.size > 0:
            max_raw_lbl = max(max_raw_lbl, int(lbl_ds.max()))
        cx = float(raw_cx or (raw_w or default_w) * 0.5) / float(ds)
        cy = float(raw_cy or (raw_h or default_h) * 0.5) / float(ds)
        views.append((w2c, fl_x / float(ds), fl_y / float(ds), cx, cy, w, h, lbl_ds))

    if id2label_path is None:
        cand = labels_dir / "id2label.json"
        if cand.is_file():
            id2label_path = cand

    class_names = _load_class_names(id2label_path, max_raw_lbl)
    num_classes = len(class_names)
    out_labels = np.zeros(n_splats, dtype=np.uint16)

    if views and n_splats > 0:
        # Pass A: build per-view downsampled min-depth z-buffer (float16 keeps 400 views < 200 MB).
        zbufs: List[np.ndarray] = []
        for vi_idx, (w2c, fl_x, fl_y, cx, cy, w, h, _lbl_img) in enumerate(views):
            zbuf = np.full((h, w), np.inf, dtype=np.float32)
            for start in range(0, n_splats, chunk_size):
                pts = pos[start:min(n_splats, start + chunk_size)]
                cam = pts @ w2c[:3, :3].T + w2c[:3, 3]
                zc = -cam[:, 2]
                in_front = zc > 0.05
                if not np.any(in_front):
                    continue
                idx_f = np.nonzero(in_front)[0]
                zf = zc[idx_f]
                ui = np.rint(fl_x * (cam[idx_f, 0] / zf) + cx).astype(np.int32)
                vi = np.rint(fl_y * (-cam[idx_f, 1] / zf) + cy).astype(np.int32)
                ok = (ui >= 0) & (ui < w) & (vi >= 0) & (vi < h)
                if np.any(ok):
                    np.minimum.at(zbuf, (vi[ok], ui[ok]), zf[ok])
            zbufs.append(zbuf.astype(np.float16))
            if progress_cb is not None and (vi_idx % 20 == 0 or vi_idx + 1 == len(views)):
                progress_cb("zbuffer", vi_idx + 1, len(views))

        # Pass B: visibility-weighted majority vote for unoccluded splats (zf <= zbuf*(1+rel) + abs).
        for start in range(0, n_splats, chunk_size):
            end = min(n_splats, start + chunk_size)
            pts = pos[start:end]
            votes = np.zeros((end - start, num_classes), dtype=np.float32)
            for (w2c, fl_x, fl_y, cx, cy, w, h, lbl_img), zbuf_h in zip(views, zbufs):
                cam = pts @ w2c[:3, :3].T + w2c[:3, 3]
                zc = -cam[:, 2]
                in_front = zc > 0.05
                if not np.any(in_front):
                    continue
                idx_f = np.nonzero(in_front)[0]
                zf = zc[idx_f]
                ui = np.rint(fl_x * (cam[idx_f, 0] / zf) + cx).astype(np.int32)
                vi = np.rint(fl_y * (-cam[idx_f, 1] / zf) + cy).astype(np.int32)
                ok = (ui >= 0) & (ui < w) & (vi >= 0) & (vi < h)
                if not np.any(ok):
                    continue
                idx_ok = idx_f[ok]
                u_ok, v_ok, z_ok = ui[ok], vi[ok], zf[ok]
                zref = zbuf_h[v_ok, u_ok].astype(np.float32)
                vis = z_ok <= (zref * (1.0 + depth_rel_tol) + depth_abs_tol)
                if not np.any(vis):
                    continue
                idx_vis = idx_ok[vis]
                cls = lbl_img[v_ok[vis], u_ok[vis]].astype(np.int32) + 1
                weight = (1.0 / np.maximum(z_ok[vis], 0.1)).astype(np.float32)
                np.add.at(votes, (idx_vis, cls), weight)
            best_score = votes.max(axis=1)
            best_cls = votes.argmax(axis=1).astype(np.uint16)
            out_labels[start:end] = np.where(best_score > 0.0, best_cls, 0)
            if progress_cb is not None:
                progress_cb("vote", end, n_splats)

    target = out_path if out_path is not None else Path(str(ply_path) + ".labels.bin")
    write_labels_sidecar(target, out_labels, class_names)
    labeled = int(np.count_nonzero(out_labels))
    return {
        "outPath": str(target),
        "splats": n_splats,
        "labeledSplats": labeled,
        "viewsUsed": len(views),
        "classes": num_classes,
    }


def main(argv=None) -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--ply", required=True, help="3DGS binary PLY path")
    ap.add_argument("--transforms", required=True, help="transforms.json with camera poses + intrinsics")
    ap.add_argument("--labels-dir", required=True, help="directory of per-view uint8 label PNGs")
    ap.add_argument("--id2label", help="optional id2label.json path")
    ap.add_argument("--out", help="output sidecar path (default <ply>.labels.bin)")
    a = ap.parse_args(argv)
    stats = lift_labels_from_views(
        Path(a.ply),
        Path(a.transforms),
        Path(a.labels_dir),
        Path(a.out) if a.out else None,
        Path(a.id2label) if a.id2label else None,
    )
    print(json.dumps(stats))


if __name__ == "__main__":
    main()
