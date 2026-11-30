"""Camera-solve options: refinement interval, GPU bundle adjustment, loop detection, GLOMAP + fallback.

procrun.run is replaced by a recorder, so neither COLMAP nor GLOMAP is needed."""
import io
import os
import struct
import tempfile
import unittest
from unittest import mock

from pf360 import manifest, procrun
from pf360.backend import StageContext
from pf360.environment import Tools
from pf360.nerfstudio_backend import NerfstudioBackend, mapper_ba_args
from pf360.protocol import Emitter
from pf360.workspace import Workspace

from tests.test_mapper_reuse import _fake_jpeg


class _Stop(Exception):
    pass


def _arg(cmd, name):
    return cmd[cmd.index(name) + 1]


class MapperArgsTests(unittest.TestCase):
    def test_refinement_intervals(self):
        self.assertEqual(mapper_ba_args({"globalRefinement": "thorough"}), [])      # COLMAP defaults
        bal = mapper_ba_args({})                                                   # default = balanced
        self.assertEqual(_arg(bal, "--Mapper.ba_global_images_freq"), "2000")
        fast = mapper_ba_args({"globalRefinement": "fast"})
        self.assertEqual(_arg(fast, "--Mapper.ba_global_images_ratio"), "1.2")

    def test_gpu_bundle_adjustment_only_with_cuda(self):
        self.assertIn("--Mapper.ba_use_gpu", mapper_ba_args({"gpuBundleAdjustment": True}, cuda=True))
        self.assertNotIn("--Mapper.ba_use_gpu", mapper_ba_args({"gpuBundleAdjustment": True}, cuda=False))
        self.assertNotIn("--Mapper.ba_use_gpu", mapper_ba_args({}, cuda=True))


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.video = os.path.join(self.tmp, "v.mp4")
        open(self.video, "wb").close()

    def resolved(self, **pr):
        raw = {"schemaVersion": 1, "jobId": "j1", "input": {"videoPath": self.video},
               "processing": dict({"targetFrames": 4}, **pr), "output": {"directory": os.path.join(self.tmp, "ws")}}
        return manifest.resolve(raw, 10.0)

    def test_defaults_keep_the_proven_path(self):
        pr = manifest.validate(self.resolved())["processing"]
        self.assertEqual((pr["cameraSolver"], pr["loopDetection"], pr["globalRefinement"], pr["gpuBundleAdjustment"]),
                         ("colmap", False, "balanced", False))

    def test_bad_values_are_rejected(self):
        for bad in ({"cameraSolver": "openmvg"}, {"globalRefinement": "max"}, {"loopDetection": "yes"},
                    {"loopDetection": True, "matchingMethod": "exhaustive"}):
            with self.assertRaises(manifest.ManifestError, msg=bad):
                manifest.validate(self.resolved(**bad))


class CameraStageTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        video = os.path.join(self.tmp, "v.mp4")
        open(video, "wb").close()
        self.video = video
        exe = os.path.join(self.tmp, "tool.exe")
        open(exe, "wb").close()
        self.exe = exe
        self.vocab = os.path.join(self.tmp, "vocab.bin")
        open(self.vocab, "wb").close()

    def run_stage(self, tools_extra, fake, expect=_Stop, **pr):
        raw = {"schemaVersion": 1, "jobId": "c1", "input": {"videoPath": self.video},
               "processing": dict({"targetFrames": 4, "imagesPerEquirect": 14}, **pr),
               "training": {"qualityPreset": "high"}, "output": {"directory": os.path.join(self.tmp, "ws")}}
        m = manifest.validate(manifest.resolve(raw, 10.0))
        ws = Workspace(m["output"]["directory"], "out.ply")
        ws.init()
        ws.planar_dir.mkdir(parents=True, exist_ok=True)
        for k in range(1, 3):
            for v in range(14):
                _fake_jpeg(ws.planar_dir / ("frame_%05d_%d.jpg" % (k, v)), 64, 64)
        tools = Tools(ns_python=self.exe, ns_bin=self.tmp, colmap=self.exe, ffmpeg=self.exe, **tools_extra)
        out = io.StringIO()
        ctx = StageContext(manifest=m, tools=tools, workspace=ws, emitter=Emitter(out, "c1"),
                           cancel=procrun.CancelToken(), results={"_env": {"cuda": True}})
        self.sparse = ws.processed_dir / "colmap" / "sparse"
        calls = []

        def fake_run(args, **kw):
            args = [str(a) for a in args]
            calls.append(args)
            self.kw = kw                       # fakes may feed tool output lines through kw["on_line"]
            return fake(args)

        with mock.patch("pf360.nerfstudio_backend.procrun.run", fake_run):
            with self.assertRaises(expect):
                NerfstudioBackend()._camera_reconstruction(ctx)
        return calls, out.getvalue()

    def model(self, name="0"):
        (self.sparse / name).mkdir(parents=True, exist_ok=True)
        (self.sparse / name / "images.bin").write_bytes(struct.pack("<Q", 28))

    @staticmethod
    def joining(args):
        return any(a.endswith("rig_complete.py") for a in args)

    def test_loop_detection_uses_the_vocabulary_tree(self):
        def fake(args):
            if "sequential_matcher" in args:
                raise _Stop()
            return 0
        calls, _ = self.run_stage({"vocab_tree": self.vocab}, fake, loopDetection=True)
        self.assertEqual(_arg(calls[-1], "--SequentialMatching.loop_detection"), "1")
        self.assertEqual(_arg(calls[-1], "--SequentialMatching.vocab_tree_path"), self.vocab)
        self.assertEqual(_arg(calls[-1], "--SequentialMatching.loop_detection_max_num_features"), "512")

    def test_loop_detection_without_tree_warns_and_matches_anyway(self):
        def fake(args):
            if "sequential_matcher" in args:
                raise _Stop()
            return 0
        calls, out = self.run_stage({}, fake, loopDetection=True)
        self.assertNotIn("--SequentialMatching.loop_detection", calls[-1])
        self.assertIn("vocabulary tree engine pack is not installed", out)

    def test_glomap_replaces_the_colmap_mapper(self):
        glomap = os.path.join(self.tmp, "glomap.exe")
        open(glomap, "wb").close()

        def fake(args):
            if args[0] == glomap:
                self.model("0")
            if self.joining(args):
                raise _Stop()
            return 0
        calls, out = self.run_stage({"glomap": glomap}, fake, cameraSolver="glomap")
        names = [c[0] if c[0] == glomap else c[1] for c in calls]
        self.assertEqual(names[:3], ["feature_extractor", "sequential_matcher", glomap])
        self.assertNotIn("mapper", [c[1] for c in calls if c[0] != glomap])
        g = calls[2]
        self.assertEqual(_arg(g, "--BundleAdjustment.optimize_intrinsics"), "0")
        self.assertEqual(_arg(g, "--skip_retriangulation"), "1")
        self.assertIn("GLOMAP finished", out)
        self.assertNotIn("COLMAP mapper finished", out)
        self.assertTrue((self.sparse / "mapper_done.json").is_file())

    def test_failed_glomap_falls_back_to_colmap(self):
        glomap = os.path.join(self.tmp, "glomap.exe")
        open(glomap, "wb").close()

        def fake(args):
            if args[0] == glomap:
                return 3                      # crashed, no model
            if "mapper" in args:
                self.model("0")
            if self.joining(args):
                raise _Stop()
            return 0
        calls, out = self.run_stage({"glomap": glomap}, fake, cameraSolver="glomap")
        self.assertIn("mapper", calls[3])
        self.assertIn("falling back to COLMAP", out)
        self.assertIn("COLMAP mapper finished", out)

    def test_glomap_positioning_solver_failure_fails_the_stage(self):
        # BT-45: CHOLMOD ran out of memory in global positioning; GLOMAP still exited 0 with a "model".
        glomap = os.path.join(self.tmp, "glomap.exe")
        open(glomap, "wb").close()

        def fake(args):
            if args[0] == glomap:
                self.model("0")
                self.kw["on_line"]("I20261129 14:29:38 global_positioning.cc:88] Ceres Solver Report: "
                                   "Iterations: 1, Initial cost: 5.06e+08, Final cost: 5.06e+08, Termination: FAILURE")
            return 0
        from pf360.backend import StageFailed
        calls, out = self.run_stage({"glomap": glomap}, fake, expect=StageFailed, cameraSolver="glomap")
        self.assertEqual([c[0] for c in calls if c[0] == glomap], [glomap])      # no COLMAP fallback, no joining
        self.assertFalse(any(self.joining(c) for c in calls))
        self.assertNotIn("falling back", out)

    def test_late_bundle_adjustment_failure_is_not_fatal(self):
        # The final BA failing (cholmod_analyze) after positions converged only skips the refinement.
        glomap = os.path.join(self.tmp, "glomap.exe")
        open(glomap, "wb").close()

        def fake(args):
            if args[0] == glomap:
                self.model("0")
                self.kw["on_line"]("I20261128 02:26:41 global_positioning.cc:88] Ceres Solver Report: Iterations: 71, "
                                   "Initial cost: 4.06e+08, Final cost: 4.62e+03, Termination: CONVERGENCE")
                self.kw["on_line"]("E20261128 02:48:54 trust_region_minimizer.cc:95] Terminating: Linear solver failed")
            if self.joining(args):
                raise _Stop()
            return 0
        calls, out = self.run_stage({"glomap": glomap}, fake, cameraSolver="glomap")
        self.assertIn("GLOMAP finished", out)

    def test_glomap_track_cap_from_the_environment(self):
        glomap = os.path.join(self.tmp, "glomap.exe")
        open(glomap, "wb").close()

        def fake(args):
            if args[0] == glomap:
                self.model("0")
            if self.joining(args):
                raise _Stop()
            return 0
        with mock.patch.dict(os.environ, {"PF360_GLOMAP_MAX_TRACKS": "3500000"}):
            calls, _ = self.run_stage({"glomap": glomap}, fake, cameraSolver="glomap")
        self.assertEqual(_arg(calls[2], "--TrackEstablishment.max_num_tracks"), "3500000")
        with mock.patch.dict(os.environ, {"PF360_GLOMAP_MAX_TRACKS": ""}):
            calls, _ = self.run_stage({"glomap": glomap}, fake, cameraSolver="glomap")
        self.assertNotIn("--TrackEstablishment.max_num_tracks", calls[2])

    def test_missing_glomap_uses_colmap_with_a_warning(self):
        def fake(args):
            if "mapper" in args:
                self.model("0")
            if self.joining(args):
                raise _Stop()
            return 0
        calls, out = self.run_stage({}, fake, cameraSolver="glomap")
        self.assertIn("mapper", calls[2])
        self.assertIn("GLOMAP was chosen but its engine pack is not installed", out)


class MaxPanoGapTests(unittest.TestCase):
    def _base(self, **pr_over):
        pr = {"targetFrames": 100}
        pr.update(pr_over)
        return {
            "schemaVersion": 1,
            "jobId": "gap_test",
            "input": {"videoPath": "C:\\fake\\clip.mp4"},
            "output": {"directory": "C:\\fake\\ws"},
            "processing": pr,
        }

    def test_manifest_default_and_validation(self):
        m = manifest.validate(manifest.resolve(self._base()), check_files=False)
        self.assertEqual(m["processing"]["maxPanoGap"], 30)

        for ok_val in (0, None, 15):
            m2 = manifest.validate(manifest.resolve(self._base(maxPanoGap=ok_val)), check_files=False)
            self.assertEqual(m2["processing"]["maxPanoGap"], ok_val)

        with self.assertRaises(manifest.ManifestError):
            manifest.validate(manifest.resolve(self._base(maxPanoGap=-1)), check_files=False)

    def test_stage_inputs_fingerprint_tracks_max_pano_gap(self):
        from types import SimpleNamespace
        be = NerfstudioBackend()

        def _ctx(gap):
            m = manifest.resolve(self._base(maxPanoGap=gap))
            return SimpleNamespace(manifest=m, tools=SimpleNamespace(colmap="colmap.exe"))

        self.assertEqual(be.stage_inputs("camera_reconstruction", _ctx(30))["maxPanoGap"], 30)
        self.assertNotIn("maxPanoGap", be.stage_inputs("camera_reconstruction", _ctx(0)))
        self.assertNotIn("maxPanoGap", be.stage_inputs("camera_reconstruction", _ctx(None)))

    def test_filter_long_range_edges_synthetic_db(self):
        import shutil
        import sqlite3
        from pathlib import Path
        from pf360.nerfstudio_backend import filter_long_range_edges

        tmp = tempfile.mkdtemp(prefix="pf360_gap_")
        try:
            db = Path(tmp) / "database.db"
            conn = sqlite3.connect(str(db))
            conn.execute("CREATE TABLE images (image_id INTEGER PRIMARY KEY, name TEXT)")
            conn.execute("CREATE TABLE two_view_geometries (pair_id INTEGER PRIMARY KEY, rows INTEGER)")
            # 4 images across panos 1, 2, 50
            imgs = [
                (1, "frame_00001_0.jpg"),
                (2, "frame_00002_0.jpg"),
                (3, "frame_00050_0.jpg"),
                (4, "frame_00051_0.jpg"),
            ]
            conn.executemany("INSERT INTO images VALUES (?, ?)", imgs)
            MOD = 2147483647
            edges = [
                (1 * MOD + 2, 100),   # |dp| = 1  -> keep
                (3 * MOD + 4, 80),    # |dp| = 1  -> keep
                (1 * MOD + 3, 25),    # |dp| = 49 -> remove
                (2 * MOD + 3, 0),     # rows = 0  -> ignored
            ]
            conn.executemany("INSERT INTO two_view_geometries VALUES (?, ?)", edges)
            conn.commit()
            conn.close()

            st_dry = filter_long_range_edges(db, 30, dry_run=True)
            self.assertEqual((st_dry["total"], st_dry["kept"], st_dry["removed"]), (3, 2, 1))
            self.assertEqual((st_dry["isolated"], st_dry["components"]), (0, 2))

            st_real = filter_long_range_edges(db, 30, dry_run=False)
            self.assertEqual((st_real["total"], st_real["kept"], st_real["removed"]), (3, 2, 1))

            conn = sqlite3.connect(str(db))
            rem = conn.execute("SELECT pair_id FROM two_view_geometries WHERE rows > 0").fetchall()
            conn.close()
            self.assertEqual([r[0] for r in rem], [1 * MOD + 2, 3 * MOD + 4])
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
