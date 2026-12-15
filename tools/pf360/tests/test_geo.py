"""Unit tests for GPX parsing, time sync, and RANSAC Sim3 georeferencing (BT-13)."""
import math
import tempfile
import unittest
from pathlib import Path

import numpy as np

from pf360.geo import (
    GpxPoint,
    ecef_to_enu,
    interpolate_gpx,
    parse_gpx,
    ransac_sim3,
    redact_geo_result,
    resolve_clip_start_utc,
    utm_zone_epsg,
    wgs84_to_ecef,
)


class GeoTest(unittest.TestCase):
    def test_parse_gpx_edges_and_size_cap(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "track.gpx"
            p.write_text(
                '<?xml version="1.0" encoding="UTF-8"?>\n'
                '<gpx version="1.1" xmlns="http://www.topografix.com/GPX/1/1">\n'
                '  <trk><trkseg>\n'
                '    <trkpt lat="23.0000" lon="72.5000"><time>2026-12-11T07:28:31Z</time></trkpt>\n'
                '    <trkpt lat="23.0001" lon="72.5001"><ele>78.5</ele><time>2026-12-11T07:28:33Z</time></trkpt>\n'
                '    <trkpt lat="23.0002" lon="72.5002"><ele>79.0</ele></trkpt>\n'
                '  </trkseg></trk>\n'
                '</gpx>\n',
                encoding="utf-8",
            )
            pts = parse_gpx(p)
            self.assertEqual(len(pts), 2)
            self.assertAlmostEqual(pts[0].ele, 0.0)
            self.assertAlmostEqual(pts[1].ele, 78.5)
            mid = interpolate_gpx(pts, pts[0].time_utc + 1.0)
            self.assertIsNotNone(mid)
            self.assertAlmostEqual(mid[0], 23.00005, places=6)

            with self.assertRaises(ValueError):
                parse_gpx(p, max_bytes=32)

            bad = Path(td) / "bad.gpx"
            bad.write_text('<!DOCTYPE foo><gpx/>', encoding="utf-8")
            with self.assertRaises(ValueError):
                parse_gpx(bad)

            malformed = Path(td) / "malformed.gpx"
            malformed.write_text('<gpx><trk><trkseg><trkpt lat="23.0" lon="72.5">', encoding="utf-8")
            with self.assertRaises(Exception):
                parse_gpx(malformed)

    def test_ransac_sim3_recovery_and_refusal(self):
        rng = np.random.default_rng(7)
        t_param = np.linspace(0.0, 2.0 * math.pi, 40)
        # Non-planar 3D helical path in arbitrary local units
        cam = np.column_stack([
            5.0 * np.cos(t_param),
            4.0 * np.sin(t_param),
            0.8 * np.sin(2.0 * t_param),
        ])
        true_scale = 3.5
        ang = 0.7
        true_r = np.array([
            [math.cos(ang), -math.sin(ang), 0.0],
            [math.sin(ang),  math.cos(ang), 0.0],
            [0.0, 0.0, 1.0],
        ])
        true_t = np.array([12.0, -7.0, 4.0])
        enu = true_scale * (cam @ true_r.T) + true_t + rng.normal(0.0, 0.05, size=cam.shape)
        # Inject 2 gross outliers
        enu[5] += np.array([50.0, -40.0, 10.0])
        enu[22] += np.array([-30.0, 60.0, -15.0])

        res = ransac_sim3(cam, enu)
        self.assertTrue(res["ok"], res)
        self.assertAlmostEqual(res["scale"], true_scale, delta=0.05)
        self.assertLess(res["residualM"], 0.25)
        self.assertGreaterEqual(res["inliers"], 36)

        # Bad fit (wrong/inconsistent track with large non-rigid distortion) must be refused
        bad_enu = enu.copy()
        bad_enu[:, 0] += rng.normal(0.0, 25.0, size=len(bad_enu))
        bad_enu[:, 1] += rng.normal(0.0, 25.0, size=len(bad_enu))
        bad = ransac_sim3(cam, bad_enu)
        self.assertFalse(bad["ok"])

    def test_enu_and_utm(self):
        zone, epsg = utm_zone_epsg(23.04, 72.54)
        self.assertEqual(zone, "43N")
        self.assertEqual(epsg, 32643)
        p = ecef_to_enu(wgs84_to_ecef(23.04, 72.54, 100.0), 23.04, 72.54, 100.0)
        self.assertLess(np.linalg.norm(p), 1e-6)

    def test_timezone_sync_and_redaction(self):
        import datetime as dt
        # Filename local time 12:58:29 vs GPX first point 07:28:31Z -> IST (+05:30 = 19800s), leftover 2s (<120s)
        gpx_t0 = dt.datetime(2026, 12, 11, 7, 28, 31, tzinfo=dt.timezone.utc).timestamp()
        pts = [GpxPoint(time_utc=gpx_t0, lat=23.0, lon=72.5, ele=78.0)]
        start_utc, how, warn = resolve_clip_start_utc(Path("VID_20261211_125829_088.mp4"), pts)
        self.assertIn("19800", how)
        self.assertIsNone(warn)
        self.assertAlmostEqual(start_utc, gpx_t0 - 2.0, delta=1.0)

        # Leftover > 120s (e.g. 400s off) must emit a warning
        pts_far = [GpxPoint(time_utc=gpx_t0 + 400.0, lat=23.0, lon=72.5, ele=78.0)]
        _, _, warn_far = resolve_clip_start_utc(Path("VID_20261211_125829_088.mp4"), pts_far)
        self.assertIsNotNone(warn_far)
        self.assertIn(">120s", warn_far)

        # Redaction hides origin by default, shows it when show_origin=True
        sample = {"ok": True, "geo": {"origin": {"lat": 23.04, "lon": 72.54, "alt": 80.0}, "scale": 10.0}}
        red = redact_geo_result(sample, show_origin=False)
        self.assertEqual(red["geo"]["origin"]["lat"], "<redacted>")
        self.assertEqual(red["geo"]["origin"]["lon"], "<redacted>")
        shown = redact_geo_result(sample, show_origin=True)
        self.assertEqual(shown["geo"]["origin"]["lat"], 23.04)


if __name__ == "__main__":
    unittest.main()
