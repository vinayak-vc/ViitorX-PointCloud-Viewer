"""Unit tests for semantic label lifting and PFLB sidecar I/O (BT-15)."""
import json
import struct
import tempfile
import unittest
from pathlib import Path

import numpy as np
from PIL import Image

from pf360.splat_label import lift_labels_from_views, read_labels_sidecar, write_labels_sidecar


def _write_test_ply(path: Path, xyz: np.ndarray) -> None:
    hdr = (
        "ply\n"
        "format binary_little_endian 1.0\n"
        f"element vertex {len(xyz)}\n"
        "property float x\n"
        "property float y\n"
        "property float z\n"
        "property float opacity\n"
        "end_header\n"
    ).encode("ascii")
    with open(path, "wb") as f:
        f.write(hdr)
        for p in xyz:
            f.write(struct.pack("<ffff", float(p[0]), float(p[1]), float(p[2]), 2.0))


class SplatLabelTest(unittest.TestCase):
    def test_sidecar_roundtrip(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "test.ply.labels.bin"
            names = ["Unlabeled", "building", "tree", "road"]
            arr = np.array([0, 1, 2, 3, 1], dtype=np.uint16)
            write_labels_sidecar(p, arr, names)
            got_names, got_arr = read_labels_sidecar(p)
            self.assertEqual(got_names, names)
            np.testing.assert_array_equal(got_arr, arr)

    def test_lift_majority_vote(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ply_path = root / "scene.ply"
            # Splat 0: left (-1, 0, -4) -> class 1 ("building")
            # Splat 1: right (+1, 0, -4) -> class 2 ("tree")
            # Splat 2: behind camera (0, 0, +2) -> Unlabeled (0)
            _write_test_ply(ply_path, np.array([[-1.0, 0.0, -4.0], [1.0, 0.0, -4.0], [0.0, 0.0, 2.0]]))

            labels_dir = root / "labels"
            labels_dir.mkdir()
            (labels_dir / "id2label.json").write_text(json.dumps({"0": "wall", "1": "building", "2": "tree"}), encoding="utf-8")

            # 100x100 image: left half = 1 (building), right half = 2 (tree)
            img = np.zeros((100, 100), dtype=np.uint8)
            img[:, :50] = 1
            img[:, 50:] = 2
            Image.fromarray(img, mode="L").save(labels_dir / "frame_00001.jpg.png")

            tf = {
                "fl_x": 100.0, "fl_y": 100.0, "cx": 50.0, "cy": 50.0, "w": 100, "h": 100,
                "frames": [{"file_path": "images/frame_00001.jpg", "transform_matrix": np.eye(4).tolist()}],
            }
            tf_path = root / "transforms.json"
            tf_path.write_text(json.dumps(tf), encoding="utf-8")

            stats = lift_labels_from_views(ply_path, tf_path, labels_dir)
            self.assertEqual(stats["viewsUsed"], 1)
            self.assertEqual(stats["labeledSplats"], 2)

            names, got = read_labels_sidecar(Path(str(ply_path) + ".labels.bin"))
            self.assertEqual(names[0], "Unlabeled")
            self.assertEqual(names[2], "building")
            self.assertEqual(names[3], "tree")
            # Splat 0 got raw 1 -> +1 = 2 ("building"), Splat 1 got raw 2 -> +1 = 3 ("tree"), Splat 2 = 0
            np.testing.assert_array_equal(got, np.array([2, 3, 0], dtype=np.uint16))

    def test_occlusion_blocks_background_splat(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ply_path = root / "occ.ply"
            # Splat 0: foreground at z=-2; Splat 1: occluded behind it at z=-6 (same pixel!)
            _write_test_ply(ply_path, np.array([[0.0, 0.0, -2.0], [0.0, 0.0, -6.0]]))
            labels_dir = root / "labels"
            labels_dir.mkdir()
            (labels_dir / "id2label.json").write_text(json.dumps({"0": "tree"}), encoding="utf-8")
            img = np.zeros((100, 100), dtype=np.uint8)
            Image.fromarray(img, mode="L").save(labels_dir / "frame_00001.jpg.png")
            tf = {
                "fl_x": 100.0, "fl_y": 100.0, "cx": 50.0, "cy": 50.0, "w": 100, "h": 100,
                "frames": [{"file_path": "images/frame_00001.jpg", "transform_matrix": np.eye(4).tolist()}],
            }
            tf_path = root / "transforms.json"
            tf_path.write_text(json.dumps(tf), encoding="utf-8")
            lift_labels_from_views(ply_path, tf_path, labels_dir)
            _, got = read_labels_sidecar(Path(str(ply_path) + ".labels.bin"))
            # Foreground gets label 1 ("tree"), occluded background stays 0 ("Unlabeled")
            np.testing.assert_array_equal(got, np.array([1, 0], dtype=np.uint16))


if __name__ == "__main__":
    unittest.main()
