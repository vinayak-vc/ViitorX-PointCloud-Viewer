"""Disk pre-flight estimate: a resumed job must only be charged for the stages that still have to run."""
import unittest

from pf360.worker import estimate_disk_bytes

W, H, N = 5760, 2880, 2000
F = N * W * H * 0.35                     # equirect frames estimate
FRAMES, PROJECTION, RECON = "frame_extraction", "panorama_projection", "camera_reconstruction"
LFS4M = {"engine": "lichtfeld", "maxGaussians": 4000000}


class DiskEstimateTests(unittest.TestCase):
    def test_fresh_job_counts_every_stage(self):
        est = estimate_disk_bytes(W, H, N, None, set(), {"engine": "nerfstudio"})
        self.assertAlmostEqual(est, F * (1 + 0.9 + 1.0) + 1.5e9, delta=1)

    def test_frame_extraction_only_is_just_the_frames(self):
        self.assertAlmostEqual(estimate_disk_bytes(W, H, N, FRAMES, set(), LFS4M), F, delta=1)

    def test_camera_stage_rerun_on_existing_frames_needs_only_the_processed_images(self):
        # BT-45: frames + projection exist, poses are redone, no training in this run.
        est = estimate_disk_bytes(W, H, N, RECON, {FRAMES, PROJECTION}, LFS4M)
        self.assertAlmostEqual(est, F, delta=1)
        self.assertLess(est, 12e9)

    def test_resume_after_reconstruction_only_needs_training_space(self):
        est = estimate_disk_bytes(W, H, N, None, {FRAMES, PROJECTION, RECON}, {"engine": "nerfstudio"})
        self.assertAlmostEqual(est, 1.5e9, delta=1)

    def test_resume_after_training_only_needs_the_export_copy(self):
        est = estimate_disk_bytes(W, H, N, None, {FRAMES, PROJECTION, RECON, "training"}, LFS4M)
        self.assertAlmostEqual(est, 1.2e9, delta=1)

    def test_lichtfeld_training_term_scales_with_gaussian_cap(self):
        done = {FRAMES, PROJECTION, RECON}
        big = estimate_disk_bytes(W, H, N, None, done, LFS4M)
        mid = estimate_disk_bytes(W, H, N, None, done, {"engine": "lichtfeld", "maxGaussians": 500000})
        tiny = estimate_disk_bytes(W, H, N, None, done, {"engine": "lichtfeld", "maxGaussians": 100000})
        self.assertAlmostEqual(big, 4000000 * 3.0e3 + 0.5e9, delta=1)
        self.assertGreater(big, 11.9e9)          # BT-45 measured peak at 4M gaussians (10.3 GB free was NOT enough)
        self.assertAlmostEqual(mid, 500000 * 3.0e3 + 0.5e9, delta=1)
        self.assertEqual(tiny, 1.5e9)            # baseline floor


if __name__ == "__main__":
    unittest.main()
