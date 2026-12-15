"""Job manifest: loading, preset resolution and validation.

The manifest is written by the host (PointForge) or by hand, and is the ONLY
input of `python -m pf360 run`. It never carries commands: executables are
resolved by `environment.py` from explicit paths (validated to be existing
files) or from PATH, and arguments are built from typed, range-checked fields.
"""
from __future__ import annotations

import copy
import json
import math
import os
import re
from pathlib import Path
from typing import Any, Dict, List, Optional

from . import MANIFEST_SCHEMA_VERSION
from .clips import MAX_CLIPS
from .views import views_per_frame

PRESETS_PATH = Path(__file__).with_name("presets.json")
SUPPORTED_CONTAINERS = (".mp4", ".mov", ".mkv")
JOB_ID_RE = re.compile(r"^[A-Za-z0-9_.-]{1,80}$")
PLY_NAME_RE = re.compile(r"^[^<>:\"/\\|?*\x00-\x1f]{1,120}\.ply$", re.IGNORECASE)
STOP_AFTER = ("frame_extraction", "panorama_projection", "masking", "camera_reconstruction", "training", "export")


class ManifestError(ValueError):
    """Raised with a list of human-readable problems."""

    def __init__(self, problems: List[str]):
        super().__init__("; ".join(problems))
        self.problems = problems


def load_presets() -> Dict[str, Any]:
    with open(PRESETS_PATH, "r", encoding="utf-8") as f:
        return json.load(f)


def frames_for_window(fps_target: float, window_seconds: float, lo: int, hi: int) -> int:
    """Target frame count for a preset: framesPerSecond * window, clamped."""
    if window_seconds <= 0:
        return lo
    return int(max(lo, min(hi, round(fps_target * window_seconds))))


def _num(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(float(v))


def _in(problems: List[str], name: str, v: Any, lo: float, hi: float, integer: bool = False) -> None:
    if not _num(v) or (integer and float(v) != int(v)):
        problems.append("%s must be a%s number" % (name, "n integer" if integer else ""))
    elif not (lo <= float(v) <= hi):
        problems.append("%s must be in [%s, %s] (got %s)" % (name, lo, hi, v))


def input_clips(inp: Dict[str, Any]) -> List[Dict[str, Any]]:
    """The job's source clips as [{path, start, end}] (end None = end of that video).

    `input.videos` (list of paths or {path, startTimeSeconds?, endTimeSeconds?}) is several clips
    of ONE location reconstructed into one splat; it wins over `input.videoPath`, whose top-level
    start/end then do not apply. Without it, `input.videoPath` + start/end is the single clip."""
    vids = inp.get("videos")
    if isinstance(vids, list) and vids:
        out = []
        for v in vids:
            if isinstance(v, str):
                out.append({"path": v, "start": 0.0, "end": None, "gpx": None, "gpxOffsetSeconds": 0.0})
            elif isinstance(v, dict):
                out.append({"path": v.get("path"), "start": v.get("startTimeSeconds", 0) or 0,
                            "end": v.get("endTimeSeconds"),
                            "gpx": v.get("gpx"),
                            "gpxOffsetSeconds": v.get("gpxOffsetSeconds", 0.0) or 0.0})
            else:
                out.append({"path": None, "start": 0.0, "end": None, "gpx": None, "gpxOffsetSeconds": 0.0})
        return out
    return [{"path": inp.get("videoPath"), "start": inp.get("startTimeSeconds", 0) or 0,
             "end": inp.get("endTimeSeconds"),
             "gpx": inp.get("gpx"),
             "gpxOffsetSeconds": inp.get("gpxOffsetSeconds", 0.0) or 0.0}]


def is_multi_clip(m: Dict[str, Any]) -> bool:
    return len(input_clips(m.get("input") or {})) > 1


def resolve(raw: Dict[str, Any], video_duration: Optional[float] = None,
            total_window: Optional[float] = None) -> Dict[str, Any]:
    """Fills defaults from the chosen quality preset. Explicit fields win.

    `training.qualityPreset` = preview|balanced|high selects defaults;
    "custom" takes defaults from "balanced" and expects explicit overrides.
    """
    m = copy.deepcopy(raw)
    presets = load_presets()["presets"]
    tr = m.setdefault("training", {})
    pr = m.setdefault("processing", {})
    m.setdefault("input", {})
    m.setdefault("output", {})
    m.setdefault("environment", {})
    m.setdefault("options", {})
    multi = is_multi_clip(m)
    preset_name = tr.get("qualityPreset", "balanced")
    base = presets.get(preset_name if preset_name in presets else "balanced", presets["balanced"])

    tr.setdefault("method", base["method"])
    tr.setdefault("iterations", base["iterations"])
    # Training engine (nerfstudio | lichtfeld) and LichtFeld-specific settings
    tr.setdefault("engine", "nerfstudio")
    tr.setdefault("lfsStrategy", "mrnf")
    tr.setdefault("maxGaussians", 2_000_000)
    tr.setdefault("tiles", 1)
    tr.setdefault("tileOverlap", 0.15)

    # Resolution downscale factor: LichtFeld Balanced/High default to 1 (-r 1), Preview to 2 (-r 2).
    # Nerfstudio presets remain unchanged (Preview: 4, Balanced: 2, High: 1).
    if tr.get("engine") == "lichtfeld" and "downscaleFactor" not in tr:
        if preset_name in ("balanced", "high"):
            tr["downscaleFactor"] = 1
        elif preset_name == "preview":
            tr["downscaleFactor"] = 2
        else:
            tr["downscaleFactor"] = base["downscaleFactor"]
    tr.setdefault("downscaleFactor", base["downscaleFactor"])
    tr.setdefault("shDegree", base["shDegree"])
    tr.setdefault("useScaleRegularization", base["useScaleRegularization"])
    tr.setdefault("randomSeed", 42)
    # Training-data clean-up (training_prep): 0 = no cap.
    tr.setdefault("seedPointCap", 500_000)
    tr.setdefault("dropMisplacedPanoramas", True)
    tr.setdefault("maxTrainingViews", 0)          # 0 = auto: as many as fit in RAM
    tr.setdefault("longSchedule", False)          # stretch densify + LR decay over all iterations
    if "fallbackMethod" in base:
        tr.setdefault("fallbackMethod", base["fallbackMethod"])
    pr.setdefault("imagesPerEquirect", base["imagesPerEquirect"])
    pr.setdefault("matchingMethod", base["matchingMethod"])
    for k in ("cropTop", "cropBottom", "cropLeft", "cropRight"):
        pr.setdefault(k, 0.0)
    # Camera solve (COLMAP stage). Defaults = the proven incremental COLMAP path; GLOMAP and loop
    # detection need their optional engine packs.
    pr.setdefault("cameraSolver", "colmap")
    # Several clips: sequential matching alone only links frames close in time, i.e. never two
    # different clips. Loop detection (vocabulary-tree retrieval) finds the shared places.
    pr.setdefault("loopDetection", multi and pr.get("matchingMethod") == "sequential")
    pr.setdefault("globalRefinement", "balanced")
    pr.setdefault("gpuBundleAdjustment", False)
    # Walk videos suffer GLOMAP scale/offset breaks from false long-range loop edges; cap verified
    # edges at 30 panoramas by default (0 / null disables filtering for videos that revisit places).
    pr.setdefault("maxPanoGap", 30)
    pr.setdefault("objectLabels", False)
    mk = pr.setdefault("masking", {})
    if isinstance(mk, dict):
        mk.setdefault("enabled", False)
        mk.setdefault("groups", ["people"])
        mk.setdefault("dilatePx", 8)
    if "targetFrames" not in pr and total_window is not None:
        # Multi-clip: the preset's rate over the summed windows; the cap grows with the clip count
        # (each clip needs enough frames of its own to form a walk), up to the hard limit.
        hard = load_presets()["limits"]["targetFrames"][1]
        cap = min(hard, base["maxFrames"] * max(1, len(input_clips(m["input"])))) if multi else base["maxFrames"]
        pr["targetFrames"] = frames_for_window(base["framesPerSecond"], total_window, base["minFrames"], cap)
    elif "targetFrames" not in pr and video_duration:
        start = float(m["input"].get("startTimeSeconds") or 0.0)
        end = m["input"].get("endTimeSeconds")
        end = float(end) if end is not None else float(video_duration)
        pr["targetFrames"] = frames_for_window(base["framesPerSecond"], end - start, base["minFrames"], base["maxFrames"])
    m["output"].setdefault("format", "ply")
    m["output"].setdefault("keepIntermediate", True)
    m["environment"].setdefault("backend", "native")
    m["options"].setdefault("allowCache", True)
    m["options"].setdefault("autoClean", False)
    return m


def _check_clip(problems: List[str], tag: str, c: Dict[str, Any], check_files: bool) -> None:
    path = c.get("path")
    if not isinstance(path, str) or not path:
        problems.append("%s.path is required" % tag)
        return
    if Path(path).suffix.lower() not in SUPPORTED_CONTAINERS:
        problems.append("%s must be one of %s" % (tag, ", ".join(SUPPORTED_CONTAINERS)))
    if check_files and not os.path.isfile(path):
        problems.append("%s does not exist: %s" % (tag, path))
    start, end = c.get("start", 0) or 0, c.get("end")
    if not _num(start) or float(start) < 0:
        problems.append("%s.startTimeSeconds must be >= 0" % tag)
    if end is not None and (not _num(end) or float(end) <= float(start if _num(start) else 0)):
        problems.append("%s.endTimeSeconds must be > startTimeSeconds (or null for end of video)" % tag)


def validate(m: Dict[str, Any], check_files: bool = True) -> Dict[str, Any]:
    """Validates a resolved manifest; raises ManifestError listing every problem."""
    problems: List[str] = []
    limits = load_presets()["limits"]

    if m.get("schemaVersion") != MANIFEST_SCHEMA_VERSION:
        problems.append("schemaVersion must be %d" % MANIFEST_SCHEMA_VERSION)
    if m.get("jobType", "360_video_to_gaussian_splat") != "360_video_to_gaussian_splat":
        problems.append("jobType must be 360_video_to_gaussian_splat")
    job_id = m.get("jobId")
    if not isinstance(job_id, str) or not JOB_ID_RE.match(job_id):
        problems.append("jobId must be 1-80 chars of [A-Za-z0-9_.-]")

    inp = m.get("input") or {}
    vids = inp.get("videos")
    if vids is not None and (not isinstance(vids, list) or (vids and len(vids) > MAX_CLIPS)):
        problems.append("input.videos must be a list of at most %d videos" % MAX_CLIPS)
    elif isinstance(vids, list) and vids:
        seen = set()
        for i, c in enumerate(input_clips(inp)):
            tag = "input.videos[%d]" % i
            _check_clip(problems, tag, c, check_files)
            key = os.path.normcase(os.path.abspath(c["path"])) if isinstance(c["path"], str) and c["path"] else None
            if key and key in seen:
                problems.append("%s is listed twice: %s" % (tag, c["path"]))
            seen.add(key)
    else:
        video = inp.get("videoPath")
        if not isinstance(video, str) or not video:
            problems.append("input.videoPath is required")
        else:
            if Path(video).suffix.lower() not in SUPPORTED_CONTAINERS:
                problems.append("input.videoPath must be one of %s" % ", ".join(SUPPORTED_CONTAINERS))
            if check_files and not os.path.isfile(video):
                problems.append("input.videoPath does not exist: %s" % video)
    if inp.get("projection", "equirectangular") != "equirectangular":
        problems.append("input.projection: only 'equirectangular' (stitched) video is supported in this version")
    start = inp.get("startTimeSeconds", 0) or 0
    end = inp.get("endTimeSeconds")
    if not _num(start) or float(start) < 0:
        problems.append("input.startTimeSeconds must be >= 0")
    if end is not None and (not _num(end) or float(end) <= float(start if _num(start) else 0)):
        problems.append("input.endTimeSeconds must be > startTimeSeconds (or null for end of video)")
    gpx_dir = inp.get("gpxDir")
    if gpx_dir is not None and (not isinstance(gpx_dir, str) or (check_files and not os.path.isdir(gpx_dir))):
        problems.append("input.gpxDir must be an existing directory")
    gpx_file = inp.get("gpx")
    if gpx_file is not None and (not isinstance(gpx_file, str) or (check_files and not os.path.isfile(gpx_file))):
        problems.append("input.gpx must be an existing file")

    pr = m.get("processing") or {}
    lo, hi = limits["targetFrames"]
    _in(problems, "processing.targetFrames", pr.get("targetFrames"), lo, hi, integer=True)
    if pr.get("imagesPerEquirect") not in limits["imagesPerEquirect"]:
        problems.append("processing.imagesPerEquirect must be 8 or 14")
    clo, chi = limits["crop"]
    for k in ("cropTop", "cropBottom", "cropLeft", "cropRight"):
        _in(problems, "processing." + k, pr.get(k, 0.0), clo, chi)
    if pr.get("matchingMethod") not in limits["matchingMethod"]:
        problems.append("processing.matchingMethod must be one of %s" % limits["matchingMethod"])
    if pr.get("cameraSolver", "colmap") not in limits["cameraSolver"]:
        problems.append("processing.cameraSolver must be one of %s" % limits["cameraSolver"])
    if pr.get("globalRefinement", "balanced") not in limits["globalRefinement"]:
        problems.append("processing.globalRefinement must be one of %s" % limits["globalRefinement"])
    for k in ("loopDetection", "gpuBundleAdjustment"):
        if not isinstance(pr.get(k, False), bool):
            problems.append("processing.%s must be true/false" % k)
    if pr.get("loopDetection") and pr.get("matchingMethod") != "sequential":
        problems.append("processing.loopDetection only applies to sequential matching")
    gap = pr.get("maxPanoGap", 30)
    if gap is not None:
        glo, ghi = limits["maxPanoGap"]
        _in(problems, "processing.maxPanoGap", gap, glo, ghi, integer=True)
    if pr.get("imagesPerEquirect") in (8, 14) and all(_num(pr.get(k, 0.0)) for k in ("cropTop", "cropBottom", "cropLeft", "cropRight")):
        try:
            n = views_per_frame(pr["imagesPerEquirect"], (pr.get("cropTop", 0.0), pr.get("cropBottom", 0.0),
                                                          pr.get("cropLeft", 0.0), pr.get("cropRight", 0.0)))
            if n == 0:
                problems.append("crop settings remove every perspective view")
        except ValueError as e:
            problems.append(str(e))

    mk = pr.get("masking", {})
    if not isinstance(mk, dict):
        problems.append("processing.masking must be an object")
    else:
        if not isinstance(mk.get("enabled", False), bool):
            problems.append("processing.masking.enabled must be true/false")
        groups = mk.get("groups", [])
        if not isinstance(groups, list) or any(g not in limits["maskGroups"] for g in groups) \
                or len(set(groups)) != len(groups):
            problems.append("processing.masking.groups must be a list of distinct values from %s"
                            % limits["maskGroups"])
        elif mk.get("enabled") and not groups:
            problems.append("processing.masking.groups must not be empty when masking is enabled")
        _in(problems, "processing.masking.dilatePx", mk.get("dilatePx", 8), *limits["maskDilatePx"], integer=True)

    tr = m.get("training") or {}
    engine = tr.get("engine", "nerfstudio")
    if engine not in ("nerfstudio", "lichtfeld"):
        problems.append("training.engine must be 'nerfstudio' or 'lichtfeld'")
    if tr.get("lfsStrategy", "mrnf") not in ("mrnf", "mcmc"):
        problems.append("training.lfsStrategy must be 'mrnf' or 'mcmc'")
    mg = tr.get("maxGaussians", 2_000_000)
    _in(problems, "training.maxGaussians", mg, 1000, 50_000_000, integer=True)
    _in(problems, "training.tiles", tr.get("tiles", 1), 1, 64, integer=True)
    _in(problems, "training.tileOverlap", tr.get("tileOverlap", 0.15), 0.05, 0.5)
    if tr.get("method") not in limits["method"]:
        problems.append("training.method must be one of %s" % limits["method"])
    _in(problems, "training.iterations", tr.get("iterations"), *limits["iterations"], integer=True)
    if tr.get("downscaleFactor") not in limits["downscaleFactor"]:
        problems.append("training.downscaleFactor must be one of %s" % limits["downscaleFactor"])
    _in(problems, "training.shDegree", tr.get("shDegree"), *limits["shDegree"], integer=True)
    _in(problems, "training.randomSeed", tr.get("randomSeed"), 0, 2 ** 31 - 1, integer=True)
    for k in ("cullAlphaThresh", "densifyGradThresh", "cullScaleThresh"):
        if tr.get(k) is not None:
            _in(problems, "training." + k, tr.get(k), *limits[k])
    if not isinstance(tr.get("useScaleRegularization", False), bool):
        problems.append("training.useScaleRegularization must be true/false")
    if not isinstance(tr.get("longSchedule", False), bool):
        problems.append("training.longSchedule must be true/false")
    if not isinstance(tr.get("dropMisplacedPanoramas", True), bool):
        problems.append("training.dropMisplacedPanoramas must be true/false")
    cap = tr.get("seedPointCap", 500_000)
    if isinstance(cap, bool) or not isinstance(cap, int) or not (cap == 0 or 10_000 <= cap <= 20_000_000):
        problems.append("training.seedPointCap must be 0 (no cap) or an integer from 10000 to 20000000")
    mv = tr.get("maxTrainingViews", 0)
    if isinstance(mv, bool) or not isinstance(mv, int) or not (mv == 0 or 50 <= mv <= 1_000_000):
        problems.append("training.maxTrainingViews must be 0 (auto, fit in RAM) or an integer from 50 to 1000000")

    out = m.get("output") or {}
    d = out.get("directory")
    if not isinstance(d, str) or not d:
        problems.append("output.directory is required")
    elif check_files:
        p = Path(d)
        parent = p if p.exists() else p.parent
        if p.exists() and not p.is_dir():
            problems.append("output.directory exists and is not a directory")
        elif not parent.exists():
            problems.append("output.directory parent does not exist: %s" % parent)
    name = out.get("plyFileName")
    if name is not None and (not isinstance(name, str) or not PLY_NAME_RE.match(name)):
        problems.append("output.plyFileName must be a plain file name ending in .ply")
    if out.get("format", "ply") != "ply":
        problems.append("output.format must be 'ply'")

    env = m.get("environment") or {}
    if env.get("backend", "native") != "native":
        problems.append("environment.backend: only 'native' is implemented in this version")
    for k in ("nerfstudioPython", "colmapExe", "ffmpegExe", "ffprobeExe", "lichtfeldExe"):
        v = env.get(k)
        if v not in (None, "") and (not isinstance(v, str) or (check_files and not os.path.isfile(v))):
            problems.append("environment.%s is not an existing file: %s" % (k, v))
    v = env.get("maskModelDir")
    if v not in (None, "") and (not isinstance(v, str) or (check_files and not os.path.isdir(v))):
        problems.append("environment.maskModelDir is not an existing directory: %s" % v)

    opts = m.get("options") or {}
    sa = opts.get("stopAfter")
    if sa is not None and sa not in STOP_AFTER:
        problems.append("options.stopAfter must be one of %s" % (STOP_AFTER,))

    if problems:
        raise ManifestError(problems)
    return m


def load(path: str, video_duration: Optional[float] = None, check_files: bool = True) -> Dict[str, Any]:
    with open(path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    if not isinstance(raw, dict):
        raise ManifestError(["manifest root must be a JSON object"])
    return validate(resolve(raw, video_duration), check_files=check_files)
