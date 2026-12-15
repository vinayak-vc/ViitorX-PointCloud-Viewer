"""Georeference 360 reconstructions from GPX 1.1 tracks (+ optional .insv via exiftool)."""
from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import os
import re
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

MAX_GPX_BYTES = 32 * 1024 * 1024

# WGS84 ellipsoid constants
_WGS84_A = 6378137.0
_WGS84_F = 1.0 / 298.257223563
_WGS84_E2 = _WGS84_F * (2.0 - _WGS84_F)


@dataclass(frozen=True)
class GpxPoint:
    time_utc: float
    lat: float
    lon: float
    ele: float


def _parse_iso_utc(text: str) -> Optional[float]:
    s = text.strip()
    if not s:
        return None
    if s.endswith("Z"):
        s = s[:-1] + "+00:00"
    try:
        d = dt.datetime.fromisoformat(s)
    except ValueError:
        return None
    if d.tzinfo is None:
        d = d.replace(tzinfo=dt.timezone.utc)
    return d.astimezone(dt.timezone.utc).timestamp()


def parse_gpx(path: Path, max_bytes: int = MAX_GPX_BYTES) -> List[GpxPoint]:
    """Parses GPX 1.1 <trkpt> lat/lon/ele/time safely (no network, no DTD/entities, size-capped)."""
    if not path.is_file():
        raise FileNotFoundError(f"GPX file not found: {path}")
    size = path.stat().st_size
    if size > max_bytes:
        raise ValueError(f"GPX file exceeds {max_bytes} byte limit ({size} bytes): {path}")
    raw = path.read_bytes()
    head = raw[:4096].upper()
    if b"<!DOCTYPE" in head or b"<!ENTITY" in head:
        raise ValueError(f"Unsafe XML DTD/ENTITY rejected in GPX: {path}")

    root = ET.fromstring(raw)
    pts: List[GpxPoint] = []
    for elem in root.iter():
        tag = elem.tag.split("}", 1)[-1]
        if tag != "trkpt":
            continue
        lat_s = elem.attrib.get("lat")
        lon_s = elem.attrib.get("lon")
        if lat_s is None or lon_s is None:
            continue
        try:
            lat = float(lat_s)
            lon = float(lon_s)
        except ValueError:
            continue
        if not (-90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
            continue
        ele = 0.0
        t_utc: Optional[float] = None
        for child in elem:
            ctag = child.tag.split("}", 1)[-1]
            if ctag == "ele" and child.text:
                try:
                    ele = float(child.text.strip())
                except ValueError:
                    ele = 0.0
            elif ctag == "time" and child.text:
                t_utc = _parse_iso_utc(child.text)
        if t_utc is not None:
            pts.append(GpxPoint(time_utc=t_utc, lat=lat, lon=lon, ele=ele))

    pts.sort(key=lambda p: p.time_utc)
    return pts


def extract_insv_gpx(insv_path: Path, out_gpx: Path) -> bool:
    """Optional: extract GPX from an .insv file beside the MP4 using exiftool if on PATH."""
    exe = shutil.which("exiftool")
    if not exe or not insv_path.is_file():
        return False
    fmt = (
        "#[HEAD]<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "#[HEAD]<gpx version=\"1.1\" creator=\"exiftool\"><trk><trkseg>\n"
        "#[BODY]<trkpt lat=\"$gpslatitude#\" lon=\"$gpslongitude#\">"
        "<ele>$gpsaltitude#</ele><time>$gpsdatetime</time></trkpt>\n"
        "#[TAIL]</trkseg></trk></gpx>\n"
    )
    with tempfile.NamedTemporaryFile("w", suffix=".fmt", delete=False, encoding="utf-8") as tf:
        tf.write(fmt)
        fmt_path = Path(tf.name)
    try:
        res = subprocess.run(
            [exe, "-ee", "-api", "largefilesupport=1", "-d", "%Y-%m-%dT%H:%M:%SZ", "-p", str(fmt_path), str(insv_path)],
            capture_output=True, text=True, timeout=60, check=False,
        )
        if res.returncode == 0 and "<trkpt" in res.stdout:
            out_gpx.write_text(res.stdout, encoding="utf-8")
            return True
    except Exception:
        pass
    finally:
        fmt_path.unlink(missing_ok=True)
    return False


def find_gpx_for_clip(
    video_path: Path,
    explicit_gpx: Optional[str] = None,
    gpx_dir: Optional[str] = None,
    tmp_dir: Optional[Path] = None,
) -> Tuple[Optional[Path], str]:
    """Lookup order: explicit -> <video_dir>/<stem>.gpx -> gpxDir/<stem>.gpx -> ../GPX/<stem>.gpx -> .insv."""
    if explicit_gpx:
        p = Path(explicit_gpx)
        if p.is_file():
            return p, "gpx"
    stem = video_path.stem
    cands = [video_path.parent / f"{stem}.gpx"]
    if gpx_dir:
        cands.append(Path(gpx_dir) / f"{stem}.gpx")
    cands.append(video_path.parent.parent / "GPX" / f"{stem}.gpx")
    for c in cands:
        if c.is_file():
            return c, "gpx"

    insv = video_path.with_suffix(".insv")
    if insv.is_file() and tmp_dir is not None:
        extracted = tmp_dir / f"{stem}.insv.gpx"
        if extract_insv_gpx(insv, extracted):
            return extracted, "insv"
    return None, "gpx"


def _ffprobe_creation_time(video_path: Path) -> Optional[float]:
    exe = shutil.which("ffprobe")
    if not exe or not video_path.is_file():
        return None
    try:
        res = subprocess.run(
            [exe, "-v", "quiet", "-print_format", "json", "-show_format", str(video_path)],
            capture_output=True, text=True, timeout=15, check=False,
        )
        if res.returncode != 0:
            return None
        data = json.loads(res.stdout or "{}")
        ct = ((data.get("format") or {}).get("tags") or {}).get("creation_time")
        return _parse_iso_utc(ct) if isinstance(ct, str) else None
    except Exception:
        return None


def _filename_timestamp_local(video_path: Path) -> Optional[dt.datetime]:
    m = re.search(r"(\d{4})(\d{2})(\d{2})_(\d{2})(\d{2})(\d{2})", video_path.stem)
    if not m:
        return None
    try:
        return dt.datetime(
            int(m.group(1)), int(m.group(2)), int(m.group(3)),
            int(m.group(4)), int(m.group(5)), int(m.group(6)),
            tzinfo=dt.timezone.utc,
        )
    except ValueError:
        return None


def resolve_clip_start_utc(
    video_path: Path,
    gpx_points: Sequence[GpxPoint],
    offset_seconds: float = 0.0,
) -> Tuple[float, str, Optional[str]]:
    """Determines clip start UTC: ffprobe creation_time -> filename local time aligned to GPX tz -> GPX start."""
    ct = _ffprobe_creation_time(video_path)
    if ct is not None:
        return ct + offset_seconds, "creation_time", None
    fn_dt = _filename_timestamp_local(video_path)
    if fn_dt is not None and gpx_points:
        fn_ts = fn_dt.timestamp()
        # Snap local-vs-UTC difference to nearest 15-minute timezone step (e.g., IST +05:30 = 19800s).
        tz_offset = round((fn_ts - gpx_points[0].time_utc) / 900.0) * 900.0
        est_start = fn_ts - tz_offset
        leftover = abs(est_start - gpx_points[0].time_utc)
        warn = None
        if leftover > 120.0:
            warn = f"{video_path.name}: filename-to-GPX time mismatch after TZ snap is {leftover:.0f}s (>120s)"
        return est_start + offset_seconds, f"filename(tz_offset={int(tz_offset)}s)", warn
    if gpx_points:
        return gpx_points[0].time_utc + offset_seconds, "gpx_start", None
    raise ValueError(f"Cannot determine start UTC for {video_path}")


def interpolate_gpx(pts: Sequence[GpxPoint], utc_t: float, max_extrap_s: float = 3.0) -> Optional[Tuple[float, float, float]]:
    if not pts:
        return None
    if utc_t < pts[0].time_utc - max_extrap_s or utc_t > pts[-1].time_utc + max_extrap_s:
        return None
    if utc_t <= pts[0].time_utc:
        return pts[0].lat, pts[0].lon, pts[0].ele
    if utc_t >= pts[-1].time_utc:
        return pts[-1].lat, pts[-1].lon, pts[-1].ele
    lo, hi = 0, len(pts) - 1
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if pts[mid].time_utc <= utc_t:
            lo = mid
        else:
            hi = mid
    p0, p1 = pts[lo], pts[hi]
    span = p1.time_utc - p0.time_utc
    a = (utc_t - p0.time_utc) / span if span > 1e-6 else 0.0
    return (
        p0.lat + a * (p1.lat - p0.lat),
        p0.lon + a * (p1.lon - p0.lon),
        p0.ele + a * (p1.ele - p0.ele),
    )


def wgs84_to_ecef(lat_deg: float, lon_deg: float, alt_m: float) -> np.ndarray:
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    sin_lat, cos_lat = math.sin(lat), math.cos(lat)
    sin_lon, cos_lon = math.sin(lon), math.cos(lon)
    n = _WGS84_A / math.sqrt(1.0 - _WGS84_E2 * sin_lat * sin_lat)
    x = (n + alt_m) * cos_lat * cos_lon
    y = (n + alt_m) * cos_lat * sin_lon
    z = (n * (1.0 - _WGS84_E2) + alt_m) * sin_lat
    return np.array([x, y, z], dtype=np.float64)


def ecef_to_enu(xyz: np.ndarray, lat0_deg: float, lon0_deg: float, alt0_m: float) -> np.ndarray:
    p0 = wgs84_to_ecef(lat0_deg, lon0_deg, alt0_m)
    lat0 = math.radians(lat0_deg)
    lon0 = math.radians(lon0_deg)
    sin_lat, cos_lat = math.sin(lat0), math.cos(lat0)
    sin_lon, cos_lon = math.sin(lon0), math.cos(lon0)
    r = np.array([
        [-sin_lon, cos_lon, 0.0],
        [-sin_lat * cos_lon, -sin_lat * sin_lon, cos_lat],
        [cos_lat * cos_lon, cos_lat * sin_lon, sin_lat],
    ], dtype=np.float64)
    return (xyz - p0) @ r.T


def utm_zone_epsg(lat_deg: float, lon_deg: float) -> Tuple[str, int]:
    zone = int(math.floor((lon_deg + 180.0) / 6.0)) + 1
    zone = max(1, min(60, zone))
    north = lat_deg >= 0.0
    epsg = (32600 if north else 32700) + zone
    return f"{zone}{'N' if north else 'S'}", epsg


def umeyama_sim3(src: np.ndarray, dst: np.ndarray) -> Tuple[float, np.ndarray, np.ndarray]:
    """Fits dst ~= scale * R @ src + t with det(R) == +1."""
    mu_s = src.mean(axis=0)
    mu_d = dst.mean(axis=0)
    xs = src - mu_s
    yd = dst - mu_d
    var_s = float(np.mean(np.sum(xs * xs, axis=1)))
    if var_s < 1e-12:
        raise ValueError("Degenerate source points for Sim3")
    cov = (yd.T @ xs) / len(src)
    u, s_vals, vt = np.linalg.svd(cov)
    d = np.ones(3, dtype=np.float64)
    if np.linalg.det(u) * np.linalg.det(vt) < 0.0:
        d[2] = -1.0
    r = u @ np.diag(d) @ vt
    scale = float(np.sum(s_vals * d) / var_s)
    t = mu_d - scale * (r @ mu_s)
    return scale, r, t


def ransac_sim3(
    src: np.ndarray,
    dst: np.ndarray,
    iters: int = 500,
    seed: int = 42,
) -> Dict[str, Any]:
    """RANSAC + Umeyama Sim3 fit from src (camera centres) to dst (local ENU metres)."""
    n = len(src)
    if n < 4:
        return {"ok": False, "reason": f"need at least 4 correspondences, got {n}", "inliers": 0}

    diffs = np.diff(dst, axis=0)
    track_len = float(np.sum(np.linalg.norm(diffs, axis=1)))
    extent_m = float(np.linalg.norm(dst.max(axis=0) - dst.min(axis=0)))
    inlier_thresh = max(3.0, 0.05 * extent_m)
    refuse_thresh = max(10.0, 0.05 * extent_m)

    rng = np.random.default_rng(seed)
    best_inliers: Optional[np.ndarray] = None
    best_count = -1
    best_err = float("inf")

    for _ in range(iters):
        idx = rng.choice(n, size=3, replace=False)
        try:
            s, r, t = umeyama_sim3(src[idx], dst[idx])
        except ValueError:
            continue
        if s <= 1e-6 or not math.isfinite(s):
            continue
        pred = s * (src @ r.T) + t
        errs = np.linalg.norm(pred - dst, axis=1)
        mask = errs <= inlier_thresh
        cnt = int(np.sum(mask))
        med = float(np.median(errs[mask])) if cnt > 0 else float("inf")
        if cnt > best_count or (cnt == best_count and med < best_err):
            best_count = cnt
            best_err = med
            best_inliers = mask

    min_inliers = max(4, n // 4)
    if best_inliers is None or best_count < min_inliers:
        return {
            "ok": False,
            "reason": f"RANSAC found only {max(0, best_count)}/{n} inliers (need >= {min_inliers})",
            "inliers": max(0, best_count),
        }

    s, r, t = umeyama_sim3(src[best_inliers], dst[best_inliers])
    pred_in = s * (src[best_inliers] @ r.T) + t
    errs_in = np.linalg.norm(pred_in - dst[best_inliers], axis=1)
    rms_m = float(np.sqrt(np.mean(errs_in * errs_in)))
    median_m = float(np.median(errs_in))

    if rms_m > refuse_thresh:
        return {
            "ok": False,
            "reason": f"Sim3 residual RMS {rms_m:.2f} m exceeds limit {refuse_thresh:.2f} m (track {track_len:.1f} m)",
            "residualM": rms_m,
            "medianM": median_m,
            "scale": s,
            "inliers": best_count,
            "trackLengthM": track_len,
        }

    return {
        "ok": True,
        "scale": float(s),
        "R": r.tolist(),
        "t": t.tolist(),
        "residualM": rms_m,
        "medianM": median_m,
        "inliers": best_count,
        "totalPairs": n,
        "trackLengthM": track_len,
    }


def fit_workspace_geo(
    workspace_dir: Path,
    ply_path: Optional[Path] = None,
    gpx_dir: Optional[str] = None,
    write_sidecar: bool = False,
) -> Dict[str, Any]:
    """Aligns workspace capture-camera centres to GPX/INSV tracks and optionally writes sidecar geo."""
    manifest_path = workspace_dir / "manifest.json"
    clips_path = workspace_dir / "frames" / "clips.json"
    tf_path = workspace_dir / "training" / "lfs_input" / "transforms.json"
    if not manifest_path.is_file() or not clips_path.is_file() or not tf_path.is_file():
        return {"ok": False, "reason": "workspace missing manifest.json, frames/clips.json, or transforms.json"}

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    inp = manifest.get("input") or {}
    eff_gpx_dir = gpx_dir or inp.get("gpxDir")
    clips_meta = (json.loads(clips_path.read_text(encoding="utf-8"))).get("clips") or []
    tf = json.loads(tf_path.read_text(encoding="utf-8"))
    frames = tf.get("frames") or []

    # Map clip index -> (gpx_points, start_utc, source, clip_meta)
    clip_entries = []
    warnings: List[str] = []
    manifest_clips = inp.get("videos") if isinstance(inp.get("videos"), list) else []
    with tempfile.TemporaryDirectory() as td:
        tmp_dir = Path(td)
        for ci, cm in enumerate(clips_meta):
            vpath = Path(cm["path"])
            explicit_gpx = inp.get("gpx") if len(clips_meta) == 1 else None
            offset_s = float(inp.get("gpxOffsetSeconds", 0.0) or 0.0)
            if ci < len(manifest_clips) and isinstance(manifest_clips[ci], dict):
                explicit_gpx = manifest_clips[ci].get("gpx") or explicit_gpx
                offset_s = float(manifest_clips[ci].get("gpxOffsetSeconds", offset_s) or 0.0)
            gpx_path, src_kind = find_gpx_for_clip(vpath, explicit_gpx, eff_gpx_dir, tmp_dir)
            if gpx_path is None:
                clip_entries.append(None)
                continue
            pts = parse_gpx(gpx_path)
            if not pts:
                clip_entries.append(None)
                continue
            start_utc, sync_how, tz_warn = resolve_clip_start_utc(vpath, pts, offset_s)
            if tz_warn:
                warnings.append(tz_warn)
            clip_entries.append({
                "pts": pts,
                "startUtc": start_utc,
                "sync": sync_how,
                "source": src_kind,
                "firstFrame": int(cm["firstFrame"]),
                "frameCount": int(cm["frameCount"]),
                "startSeconds": float(cm.get("startSeconds", 0.0)),
                "endSeconds": float(cm.get("endSeconds", 0.0)),
            })

    views_per_eq = int((manifest.get("processing") or {}).get("imagesPerEquirect", 8) or 8)
    src_pts: List[List[float]] = []
    gps_llh: List[Tuple[float, float, float]] = []
    sources_used = set()

    # Average camera centres per equirectangular frame so every frame has 1 clean correspondence.
    by_eq: Dict[int, List[np.ndarray]] = {}
    for fr in frames:
        m_idx = re.search(r"frame_(\d+)", str(fr.get("file_path", "")))
        mat = fr.get("transform_matrix")
        if not m_idx or mat is None:
            continue
        view_idx = int(m_idx.group(1)) - 1
        eq_idx = (view_idx // views_per_eq) + 1
        c = np.asarray(mat, dtype=np.float64)[:3, 3]
        by_eq.setdefault(eq_idx, []).append(c)

    for eq_idx in sorted(by_eq.keys()):
        cam_c = np.mean(by_eq[eq_idx], axis=0)
        matched_ce = None
        for ce in clip_entries:
            if ce is None:
                continue
            if ce["firstFrame"] <= eq_idx < ce["firstFrame"] + ce["frameCount"]:
                matched_ce = ce
                break
        if matched_ce is None:
            continue
        fc = max(1, matched_ce["frameCount"] - 1)
        frac = (eq_idx - matched_ce["firstFrame"]) / float(fc)
        frame_t = matched_ce["startSeconds"] + frac * (matched_ce["endSeconds"] - matched_ce["startSeconds"])
        llh = interpolate_gpx(matched_ce["pts"], matched_ce["startUtc"] + frame_t)
        if llh is None:
            continue
        src_pts.append(cam_c.tolist())
        gps_llh.append(llh)
        sources_used.add(matched_ce["source"])

    if len(src_pts) < 4:
        return {"ok": False, "reason": f"matched only {len(src_pts)} camera-to-GPS pairs (need >= 4)"}

    lat0 = float(np.mean([p[0] for p in gps_llh]))
    lon0 = float(np.mean([p[1] for p in gps_llh]))
    alt0 = float(np.mean([p[2] for p in gps_llh]))
    enu_pts = np.array([ecef_to_enu(wgs84_to_ecef(la, lo, al), lat0, lon0, alt0) for la, lo, al in gps_llh], dtype=np.float64)
    cam_arr = np.asarray(src_pts, dtype=np.float64)

    fit = ransac_sim3(cam_arr, enu_pts)
    if not fit.get("ok"):
        return fit

    zone_str, epsg = utm_zone_epsg(lat0, lon0)
    geo_block = {
        "version": 1,
        "epsg": epsg,
        "utmZone": zone_str,
        "origin": {"lat": lat0, "lon": lon0, "alt": alt0},
        "R": fit["R"],
        "t": fit["t"],
        "scale": fit["scale"],
        "residualM": round(fit["residualM"], 4),
        "inliers": fit["inliers"],
        "source": "insv" if "insv" in sources_used and "gpx" not in sources_used else "gpx",
    }

    if write_sidecar and ply_path is not None:
        sidecar_path = Path(str(ply_path) + ".pf360.json")
        sidecar = json.loads(sidecar_path.read_text(encoding="utf-8")) if sidecar_path.is_file() else {}
        sidecar["geo"] = geo_block
        tmp = sidecar_path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(sidecar, indent=2), encoding="utf-8")
        os.replace(tmp, sidecar_path)

    return {
        "ok": True,
        "geo": geo_block,
        "totalPairs": fit["totalPairs"],
        "trackLengthM": fit["trackLengthM"],
        "medianM": fit["medianM"],
        "warnings": warnings,
    }


def redact_geo_result(res: Dict[str, Any], show_origin: bool = False) -> Dict[str, Any]:
    if show_origin or not isinstance(res.get("geo"), dict):
        return res
    out = dict(res)
    g = dict(out["geo"])
    g["origin"] = {"lat": "<redacted>", "lon": "<redacted>", "alt": "<redacted>"}
    out["geo"] = g
    return out


def main(argv=None) -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--workspace", required=True, help="pf360 workspace directory")
    ap.add_argument("--ply", help="exported PLY path (for --write sidecar update)")
    ap.add_argument("--gpx-dir", help="optional directory containing <video_stem>.gpx files")
    ap.add_argument("--write", action="store_true", help="write additive geo block into <ply>.pf360.json")
    ap.add_argument("--show-origin", action="store_true", help="include raw origin lat/lon in stdout")
    a = ap.parse_args(argv)
    res = fit_workspace_geo(
        Path(a.workspace),
        Path(a.ply) if a.ply else None,
        a.gpx_dir,
        write_sidecar=a.write,
    )
    print(json.dumps(redact_geo_result(res, show_origin=a.show_origin), indent=2))


if __name__ == "__main__":
    main()
