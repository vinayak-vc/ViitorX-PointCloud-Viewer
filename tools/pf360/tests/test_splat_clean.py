import json
import struct
import tempfile
import unittest
from pathlib import Path

from pf360.splat_clean import clean_splat_ply


def _write_test_ply(path: Path, splats):
    hdr = (
        "ply\nformat binary_little_endian 1.0\n"
        f"element vertex {len(splats)}\n"
        "property float x\nproperty float y\nproperty float z\n"
        "property float opacity\n"
        "property float scale_0\nproperty float scale_1\nproperty float scale_2\n"
        "end_header\n"
    ).encode("ascii")
    with open(path, "wb") as f:
        f.write(hdr)
        for x, y, z, op_logit, ls in splats:
            f.write(struct.pack("<7f", x, y, z, op_logit, ls, ls, ls))


class TestSplatClean(unittest.TestCase):
    def test_removes_far_fog_and_outliers_keeps_core(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            splats = []
            # 100 core splats in a tight cluster around (0, 5, 0)
            for i in range(100):
                splats.append((0.01 * (i % 10), 5.0 + 0.01 * (i // 10), 0.0, 2.0, -3.0))
            # 2 far floaters (distance > 3x extent)
            splats.append((0.0, 200.0, 0.0, 2.0, -3.0))
            splats.append((200.0, 0.0, 0.0, 2.0, -3.0))
            # 1 fog splat (huge scale, low opacity)
            splats.append((0.0, 5.0, 0.0, -3.0, 2.0))
            # 1 isolated outlier near core (within 2.5x camera extent)
            splats.append((1.2, 5.5, 0.2, 2.0, -3.0))

            in_ply = d / "in.ply"
            out_ply = d / "in_clean.ply"
            _write_test_ply(in_ply, splats)

            tf = d / "transforms.json"
            frames = [
                {"transform_matrix": [[1, 0, 0, 0.0], [0, 0, -1, 4.6], [0, 1, 0, 0.0], [0, 0, 0, 1]]},
                {"transform_matrix": [[1, 0, 0, 1.0], [0, 0, -1, 4.6], [0, 1, 0, 0.0], [0, 0, 0, 1]]},
            ]
            tf.write_text(json.dumps({"frames": frames}), encoding="utf-8")

            stats = clean_splat_ply(
                in_ply, out_ply, transforms_json=tf,
                min_views=1, dist_factor=10.0, fog_opacity_thresh=0.25,
                fog_scale_percentile=98.0, outlier_min_neighbors=2,
            )
            self.assertEqual(stats["total"], 104)
            self.assertEqual(stats["kept"], 100)
            self.assertGreaterEqual(stats["removedDistance"], 2)
            self.assertGreaterEqual(stats["removedFog"], 1)
            self.assertGreaterEqual(stats["removedOutliers"], 1)
            self.assertTrue(out_ply.is_file())

    def test_frame_sanity_check_skips_vis_and_dist_on_mismatch(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            splats = [(0.01 * (i % 10), 5.0 + 0.01 * (i // 10), 0.0, 2.0, -3.0) for i in range(100)]
            in_ply = d / "in.ply"
            out_ply = d / "in_clean.ply"
            _write_test_ply(in_ply, splats)
            tf = d / "transforms.json"
            frames = [
                {"transform_matrix": [[1, 0, 0, 500.0], [0, 0, -1, 500.0], [0, 1, 0, 0.0], [0, 0, 0, 1]]},
            ]
            tf.write_text(json.dumps({"frames": frames}), encoding="utf-8")
            stats = clean_splat_ply(in_ply, out_ply, transforms_json=tf, min_views=1, dist_factor=2.0, outlier_min_neighbors=0)
            self.assertEqual(stats["kept"], 100)
            self.assertEqual(stats["removedVisibility"], 0)
            self.assertEqual(stats["removedDistance"], 0)
            self.assertTrue(any("outside expanded splat bbox" in w for w in stats.get("warnings", [])))


if __name__ == "__main__":
    unittest.main()
