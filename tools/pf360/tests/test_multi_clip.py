"""Several videos of one location -> one reconstruction (input.videos)."""
import json
import os
import sqlite3
import tempfile
import unittest
from pathlib import Path

from pf360 import clips, manifest, training_prep
from pf360.nerfstudio_backend import _COLMAP_PAIR_MOD, filter_long_range_edges
from tests import helpers
from tests import test_worker as tw
from tests.test_worker import FakeBackend

HAVE_FF = tw.HAVE_FF


class SplitAndMapTests(unittest.TestCase):
    def test_split_frames_is_proportional_and_exact(self):
        n = clips.split_frames(100, [60, 30, 10])
        self.assertEqual(sum(n), 100)
        self.assertTrue(n[0] > n[1] > n[2] >= 2)

    def test_split_frames_gives_every_clip_a_minimum(self):
        n = clips.split_frames(20, [1000, 1, 1])
        self.assertEqual(sum(n), 20)
        self.assertTrue(all(x >= 2 for x in n))

    def test_split_frames_tiny_total(self):
        self.assertEqual(sum(clips.split_frames(3, [5, 5, 5, 5])), 3)
        self.assertEqual(clips.split_frames(7, []), [])

    def test_clip_of(self):
        starts = [0, 10, 25]
        self.assertEqual([clips.clip_of(i, starts) for i in (0, 9, 10, 24, 25, 99)], [0, 0, 1, 1, 2, 2])
        self.assertEqual(clips.clip_of(50, [0]), 0)
        self.assertEqual(clips.clip_of(50, []), 0)

    def test_map_round_trip_and_missing_map(self):
        d = Path(tempfile.mkdtemp(prefix="pf360 clips "))
        self.assertEqual(clips.clip_starts(d), [])
        clips.write_map(d, [{"path": "a.mp4", "firstFrame": 1, "frameCount": 10},
                            {"path": "b.mp4", "firstFrame": 11, "frameCount": 5}])
        self.assertEqual(clips.clip_starts(d), [0, 10])


class ManifestTests(unittest.TestCase):
    def base(self, **inp):
        return {"schemaVersion": 1, "jobId": "m_1", "input": inp, "training": {"qualityPreset": "balanced"},
                "output": {"directory": tempfile.mkdtemp()}}

    def test_input_clips_forms(self):
        self.assertEqual(manifest.input_clips({"videoPath": "a.mp4", "startTimeSeconds": 2, "endTimeSeconds": 9}),
                         [{"path": "a.mp4", "start": 2, "end": 9, "gpx": None, "gpxOffsetSeconds": 0.0}])
        got = manifest.input_clips({"videoPath": "ignored.mp4",
                                    "videos": ["a.mp4", {"path": "b.mp4", "startTimeSeconds": 3}]})
        self.assertEqual([c["path"] for c in got], ["a.mp4", "b.mp4"])
        self.assertEqual(got[1]["start"], 3)

    def test_multi_defaults_loop_detection_and_scales_frames(self):
        m = manifest.resolve(self.base(videos=["a.mp4", "b.mp4", "c.mp4"]), 100.0, total_window=600.0)
        self.assertTrue(m["processing"]["loopDetection"])
        single = manifest.resolve(self.base(videoPath="a.mp4"), 600.0)
        self.assertFalse(single["processing"]["loopDetection"])
        # balanced: 3 fps, cap 300 per clip -> 3 clips may use up to 900
        self.assertGreater(m["processing"]["targetFrames"], single["processing"]["targetFrames"])
        self.assertLessEqual(m["processing"]["targetFrames"], 900)

    def test_explicit_loop_detection_wins(self):
        raw = self.base(videos=["a.mp4", "b.mp4"])
        raw["processing"] = {"loopDetection": False}
        self.assertFalse(manifest.resolve(raw, 10.0, 20.0)["processing"]["loopDetection"])

    def test_validation_of_video_lists(self):
        def problems(inp):
            try:
                manifest.validate(manifest.resolve(self.base(**inp), 10.0, 20.0), check_files=False)
                return []
            except manifest.ManifestError as e:
                return e.problems
        self.assertEqual(problems({"videos": ["a.mp4", "b.MOV"]}), [])
        self.assertTrue(any("listed twice" in p for p in problems({"videos": ["a.mp4", "a.mp4"]})))
        self.assertTrue(any("videos[1]" in p for p in problems({"videos": ["a.mp4", "b.avi"]})))
        self.assertTrue(any("endTimeSeconds" in p for p in
                            problems({"videos": ["a.mp4", {"path": "b.mp4", "startTimeSeconds": 5,
                                                           "endTimeSeconds": 2}]})))
        self.assertTrue(any("at most" in p for p in problems({"videos": ["v%d.mp4" % i for i in range(65)]})))


class EdgeFilterTests(unittest.TestCase):
    def make_db(self, n_pano=40, views=2):
        d = tempfile.mkdtemp()
        db = Path(d) / "database.db"
        conn = sqlite3.connect(str(db))
        conn.execute("CREATE TABLE images (image_id INTEGER PRIMARY KEY, name TEXT)")
        conn.execute("CREATE TABLE two_view_geometries (pair_id INTEGER PRIMARY KEY, rows INTEGER)")
        iid = 0
        for p in range(n_pano):
            for v in range(views):
                iid += 1
                conn.execute("INSERT INTO images VALUES (?, ?)", (iid, "frame_%05d_%d.jpg" % (p + 1, v)))
        return db, conn

    @staticmethod
    def pair(a, b):
        a, b = min(a, b), max(a, b)
        return a * _COLMAP_PAIR_MOD + b

    def test_cross_clip_edges_survive_within_clip_long_edges_go(self):
        db, conn = self.make_db(40, 1)           # image id = pano index + 1
        conn.execute("INSERT INTO two_view_geometries VALUES (?, 10)", (self.pair(1, 2),))     # neighbours
        conn.execute("INSERT INTO two_view_geometries VALUES (?, 10)", (self.pair(1, 18),))    # gap 17, clip 0
        conn.execute("INSERT INTO two_view_geometries VALUES (?, 10)", (self.pair(3, 35),))    # clip 0 <-> clip 1
        conn.commit()
        conn.close()
        st = filter_long_range_edges(db, 10, clip_starts=[0, 20])
        self.assertEqual((st["total"], st["removed"], st["clips"]), (3, 1, 2))
        conn = sqlite3.connect(str(db))
        left = {r[0] for r in conn.execute("SELECT pair_id FROM two_view_geometries")}
        conn.close()
        self.assertEqual(left, {self.pair(1, 2), self.pair(3, 35)})

    def test_single_clip_unchanged(self):
        db, conn = self.make_db(40, 1)
        conn.execute("INSERT INTO two_view_geometries VALUES (?, 10)", (self.pair(3, 35),))
        conn.commit()
        conn.close()
        self.assertEqual(filter_long_range_edges(db, 10)["removed"], 1)


class MisplacedTests(unittest.TestCase):
    def pans(self, clips_xy):
        """clips_xy: list of clips, each a list of x positions; returns {frame key: [(fi, centre)]}."""
        out, fi, num = {}, 0, 1
        for xs in clips_xy:
            for x in xs:
                out["frame_%05d" % num] = [(fi, (x, 0.0, 0.0)), (fi + 1, (x, 0.0, 0.0))]
                fi += 2
                num += 1
        return out

    def test_clip_boundary_is_not_a_spike(self):
        # Two walks of 12 panoramas, 1 unit steps, the second clip starts 500 units away (its own
        # origin in the solve). Without clip boundaries the panoramas next to the jump look like spikes.
        a = [float(i) for i in range(12)]
        b = [500.0 + i for i in range(12)]
        pans = self.pans([a, b])
        bad, info = training_prep.find_misplaced(pans, [0, 12])
        self.assertEqual(bad, [])
        self.assertAlmostEqual(info["medianStep"], 1.0)

    def test_real_spike_inside_a_clip_is_still_found(self):
        a = [float(i) for i in range(12)]
        a[6] = 300.0
        b = [500.0 + i for i in range(12)]
        bad, _ = training_prep.find_misplaced(self.pans([a, b]), [0, 12])
        self.assertEqual(bad, ["frame_00007"])


@unittest.skipUnless(HAVE_FF, "ffmpeg/ffprobe not installed")
class LichtfeldPrepTests(unittest.TestCase):
    """Regression: the LichtFeld training path must hand the clip boundaries to training prep,
    like the Nerfstudio path does (otherwise a clip boundary is dropped as a 'spike')."""

    def test_train_lfs_passes_clip_starts(self):
        from unittest import mock
        from types import SimpleNamespace
        from pf360 import lichtfeld_engine

        class _Stop(Exception):
            pass

        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            frames = root / "frames"
            frames.mkdir()
            clips.write_map(frames, [{"fileName": "a.mp4", "firstFrame": 1, "frameCount": 95},
                                     {"fileName": "b.mp4", "firstFrame": 96, "frameCount": 151}])
            exe = root / "LichtFeld-Studio.exe"
            exe.write_bytes(b"")
            ws = SimpleNamespace(frames_dir=frames, training_dir=root / "training",
                                 processed_dir=root / "processed", planar_dir=root / "planar",
                                 reset_dir=lambda p: None)
            ctx = SimpleNamespace(workspace=ws, manifest={"training": {}}, results={},
                                  tools=SimpleNamespace(lichtfeld=str(exe)),
                                  emitter=SimpleNamespace(log=lambda *a, **k: None,
                                                          progress=lambda *a, **k: None,
                                                          warning=lambda *a, **k: None))
            seen = {}

            def fake_prepare(*a, **kw):
                seen.update(kw)
                raise _Stop()

            with mock.patch.object(lichtfeld_engine.training_prep, "prepare", fake_prepare):
                with self.assertRaises(_Stop):
                    lichtfeld_engine.train_lfs(ctx)
            self.assertEqual(seen.get("clip_starts"), [0, 95])


class MultiClipWorkerTests(tw.WorkerTests):
    """Runs the real probe + FFmpeg extraction on two synthetic clips (fake GPU stages)."""

    def setUp(self):
        super().setUp()
        self.video2 = os.path.join(self.tmp, "second.mp4")
        self.assertTrue(helpers.make_video(self.video2, 2048, 1024, 3))
        self.raw["input"] = {"videos": [self.video, self.video2], "projection": "equirectangular",
                             "projectionConfirmed": True}
        self.raw["processing"] = {"targetFrames": 9, "maxPanoGap": 30}

    def test_frames_are_numbered_across_clips_and_mapped(self):
        be = FakeBackend()
        code, ev = self.run_job(be)
        self.assertEqual(code, 0, [e for e in ev if e.get("type") in ("error", "job_failed")])
        frames = Path(self.tmp) / "ws" / "frames"
        names = sorted(p.name for p in frames.glob("frame_*.jpg"))
        self.assertEqual(len(names), 9)
        self.assertEqual(names[0], "frame_00001.jpg")
        self.assertEqual(names[-1], "frame_00009.jpg")
        cmap = clips.load_map(frames)
        self.assertEqual([c["fileName"] for c in cmap], ["clip ü.mp4", "second.mp4"])
        self.assertEqual(cmap[0]["firstFrame"], 1)
        self.assertEqual(cmap[1]["firstFrame"], 1 + cmap[0]["frameCount"])
        self.assertEqual(cmap[0]["frameCount"] + cmap[1]["frameCount"], 9)
        self.assertGreater(cmap[0]["frameCount"], cmap[1]["frameCount"])     # 6 s vs 3 s
        man = json.loads((Path(self.tmp) / "ws" / "manifest.json").read_text(encoding="utf-8"))
        self.assertTrue(man["processing"]["loopDetection"])
        ref = json.loads((Path(self.tmp) / "ws" / "source_reference.json").read_text(encoding="utf-8"))
        self.assertEqual(len(ref["videos"]), 2)
        done = [e for e in ev if e.get("type") == "job_completed"][-1]
        self.assertEqual(done["data"]["input"]["videos"], ["clip ü.mp4", "second.mp4"])
        # second run: every stage reused from the cache
        be2 = FakeBackend()
        code, _ = self.run_job(be2)
        self.assertEqual((code, be2.ran), (0, []))

    def test_clip_resolution_mismatch_fails(self):
        small = os.path.join(self.tmp, "small.mp4")
        self.assertTrue(helpers.make_video(small, 1024, 512, 2))
        self.raw["input"]["videos"] = [self.video, small]
        code, ev = self.run_job(FakeBackend())
        self.assertEqual(code, 2)
        self.assertIn("same resolution", [e for e in ev if e.get("type") == "job_failed"][-1]["message"])

    def test_ply_named_after_the_folder(self):
        code, ev = self.run_job(FakeBackend())
        self.assertEqual(code, 0)
        out = [e for e in ev if e.get("type") == "job_completed"][-1]["outputPath"]
        self.assertTrue(os.path.basename(out).startswith(os.path.basename(self.tmp).replace(" ", "_")[:20]))

    # The inherited single-video tests do not apply to this fixture.
    test_full_pipeline_and_cache = None
    test_masking_stage_runs_and_invalidates_downstream = None
    test_masking_without_model_fails_before_gpu_work = None
    test_stage_failure_reports_job_failed = None
    test_cancellation = None
    test_pause_then_resume_continues_the_interrupted_stage = None
    test_crash_counts_as_interrupted_and_settings_change_restarts = None
    test_unconfirmed_projection_fails = None
    test_invalid_manifest = None
    test_frames_only = None


if __name__ == "__main__":
    unittest.main()
