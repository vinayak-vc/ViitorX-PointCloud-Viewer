"""Job orchestration: manifest -> stages -> validated 3DGS PLY.

Exit codes: 0 completed, 2 failed (user-facing reason in job_failed),
3 cancelled, 4 invalid manifest, 1 unexpected internal error.
"""
from __future__ import annotations

import json
import os
import shutil
import sys
import threading
import time
import traceback
from pathlib import Path
from typing import Any, Dict, List, Optional

from . import __version__, clips as clips_mod, environment, manifest as manifest_mod, ply_validate, procrun, splat_clean, video_probe
from .backend import StageContext, StageFailed
from .nerfstudio_backend import NerfstudioBackend
from .protocol import Emitter
from .workspace import Workspace, fingerprint, video_identity, write_report

EXIT_OK, EXIT_INTERNAL, EXIT_FAILED, EXIT_CANCELLED, EXIT_MANIFEST = 0, 1, 2, 3, 4
PKG_PARENT = str(Path(__file__).resolve().parent.parent)


def _stderr(msg: str) -> None:
    try:
        sys.stderr.write(msg.rstrip() + "\n")
        sys.stderr.flush()
    except (OSError, ValueError):
        pass


def estimate_disk_bytes(width: int, height: int, target_frames: int, stop_after: Optional[str],
                        done: "set[str]", training: Dict[str, Any]) -> float:
    """Rough free space the stages that still have to run need (JPEG ~0.35 B/px).

    `done` = stages a previous run completed whose outputs are on disk (a resumed job). Counting the
    existing frame / projection / image folders again made a resume impossible on a nearly full disk
    (BT-45). Per frame-set size f: equirect frames f, perspective views 0.9 f, processed images +
    downscaled copies 1.0 f (sums to the earlier whole-pipeline 2.9 f). The COLMAP database is not
    counted (it is ~1.5 MB per image on real footage; a pre-existing gap, not made worse here).
    Training output: ~1.5 GB baseline. LichtFeld writes a project snapshot next to the PLY (final
    dir ~6.3 GB at 4M gaussians) but its final save pre-flights free space for the whole snapshot on
    top of the partial snapshot + PLY already written: measured peak ~11.9 GB at 4M gaussians
    (BT-45: a run started with 10.3 GB free trained all 100k steps, then LichtFeld exited 1 because
    the snapshot did not fit), i.e. ~3 KB per gaussian. The pf360 export copy adds ~1 GB afterwards.
    """
    f = target_frames * width * height * 0.35
    if stop_after == "frame_extraction":
        return f
    est = 0.0
    if "frame_extraction" not in done:
        est += f
    if "panorama_projection" not in done:
        est += 0.9 * f
    if "camera_reconstruction" not in done:
        est += 1.0 * f
    if stop_after == "camera_reconstruction":
        return est                       # no training in this run
    if "training" in done:
        return est + 1.2e9               # only the export copy of the finished PLY (+ sidecar/report)
    train = 1.5e9
    if training.get("engine") == "lichtfeld":
        train = max(train, float(training.get("maxGaussians") or 0) * 3.0e3 + 0.5e9)
    return est + train


def start_stdin_listener(cancel: procrun.CancelToken, emitter: Emitter) -> None:
    """Host control channel: a line 'cancel' on stdin requests cancellation."""
    def loop() -> None:
        try:
            for line in sys.stdin:
                if line.strip().lower() == "cancel":
                    emitter.emit("cancellation_requested", message="cancel requested by host")
                    cancel.cancel()
                    return
        except (OSError, ValueError):
            pass
    threading.Thread(target=loop, daemon=True, name="pf360-stdin").start()


class Job:
    def __init__(self, raw: Dict[str, Any], emitter: Emitter, cancel: procrun.CancelToken):
        self.raw = raw
        self.em = emitter
        self.cancel = cancel
        self.backend = NerfstudioBackend()
        self.m: Dict[str, Any] = {}
        self.warnings: List[str] = []
        self.timings: Dict[str, float] = {}
        self.results: Dict[str, Dict[str, Any]] = {}
        self.ws: Optional[Workspace] = None
        self.info: Dict[str, Any] = {}
        # Source clips after probing: [{path, start, end, duration, fps, info}]; one entry for a
        # single-video job (see manifest.input_clips).
        self.clips: List[Dict[str, Any]] = []

    # ----------------------------------------------------------------------
    def warn(self, msg: str, stage: Optional[str] = None) -> None:
        self.warnings.append(msg)
        self.em.warning(msg, stage=stage)

    def run(self) -> int:
        job_id = str(self.raw.get("jobId", ""))
        self.em.job_id = job_id
        self.em.emit("job_started", message="pf360 %s" % __version__)
        status, err, code = "completed", None, EXIT_OK
        try:
            self._run_stages()
        except procrun.Cancelled:
            status, code = "cancelled", EXIT_CANCELLED
        except manifest_mod.ManifestError as e:
            status, err, code = "failed", "Invalid job settings: " + "; ".join(e.problems), EXIT_MANIFEST
        except StageFailed as e:
            status, err, code = "failed", str(e), EXIT_FAILED
        except Exception as e:  # noqa: BLE001 - report anything, never hang the host
            status, err, code = "failed", "Internal error: %s" % e, EXIT_INTERNAL
            _stderr(traceback.format_exc())
        report = self._report(status, err)
        if self.ws is not None:
            try:
                write_report(self.ws, report)
            except OSError as e:
                _stderr("could not write report: %s" % e)
        if status == "completed":
            self.em.emit("job_completed", outputPath=report["output"].get("path"), data=report,
                         message="Reconstruction complete" if report["output"].get("path") else "Stopped as requested")
        elif status == "cancelled":
            self.em.emit("job_cancelled", message="Cancelled - intermediate data kept in the workspace", data=report)
        else:
            self.em.emit("job_failed", message=err, data=report)
        if self.em.log_file is not None:
            self.em.log_file.close()
            self.em.log_file = None
        return code

    # ----------------------------------------------------------------------
    def _stage(self, stage: str, fn, fp: Optional[str] = None) -> Dict[str, Any]:
        """Runs (or reuses) one stage with events, timing and cache bookkeeping."""
        if self.cancel.cancelled:
            raise procrun.Cancelled()
        allow = bool(self.m.get("options", {}).get("allowCache", True)) if self.m else False
        if fp and self.ws is not None and allow:
            hit = self.ws.cached(stage, fp)
            if hit is not None and self._outputs_exist(stage):
                self.em.emit("stage_skipped", stage=stage, message="reusing cached result (settings unchanged)", data=hit)
                self.results[stage] = hit
                return hit
        # Restore point: an interrupted run of this stage with the same settings is continued
        # (stages keep their partial output); "running" is recorded first so a crash or power
        # loss also counts as interrupted.
        resume = bool(fp and self.ws is not None and allow and self.ws.resumable(stage, fp))
        self.results["_resume_" + stage] = resume
        if fp and self.ws is not None:
            self.ws.record(stage, fp, "running", {}, 0.0)
        if resume:
            self.em.emit("stage_started", stage=stage, data={"resume": True})
            self.em.log("continuing %s from its restore point" % stage, stage=stage)
        else:
            self.em.emit("stage_started", stage=stage)
        t0 = time.time()
        try:
            data = fn()
        except procrun.Cancelled:
            if fp and self.ws:
                self.ws.record(stage, fp, "cancelled", {}, time.time() - t0)
            raise
        except StageFailed as e:
            if fp and self.ws:
                self.ws.record(stage, fp, "failed", e.data, time.time() - t0)
            self.results[stage] = e.data
            self.em.emit("error", stage=stage, message=str(e))
            raise
        dt = time.time() - t0
        self.timings[stage] = round(dt, 2)
        self.results[stage] = data
        if fp and self.ws:
            self.ws.record(stage, fp, "completed", data, dt)
        self.em.emit("stage_completed", stage=stage, data=data)
        return data

    def _outputs_exist(self, stage: str) -> bool:
        if stage == "frame_extraction":
            if self.ws is None or not any(self.ws.frames_dir.glob("frame_*.jpg")):
                return False
            # A multi-clip workspace is only reusable with its clip map (the later stages need it).
            return len(self.clips) <= 1 or (self.ws.frames_dir / clips_mod.CLIPS_FILE).is_file()
        return self.backend.stage_outputs_exist(stage, self._ctx())

    def _ctx(self) -> StageContext:
        return StageContext(manifest=self.m, tools=self.tools, workspace=self.ws, emitter=self.em,
                            cancel=self.cancel, video_info=self.info, results=self.results)

    def _stop_after(self, stage: str) -> bool:
        return self.m.get("options", {}).get("stopAfter") == stage

    # ----------------------------------------------------------------------
    def _run_stages(self) -> None:
        self.tools = environment.resolve_tools(self.raw.get("environment") or {})
        self._stage("video_validation", self._validate_input)
        ws = self.ws
        assert ws is not None
        inp, pr = self.m["input"], self.m["processing"]
        if len(self.clips) <= 1:
            # Single video: exactly the fingerprint of earlier versions, so old workspaces resume.
            vid = video_identity(self.clips[0]["path"])
            ref: Any = vid
            fp = fingerprint(None, {"video": vid, "start": inp.get("startTimeSeconds", 0),
                                    "end": inp.get("endTimeSeconds"), "targetFrames": pr["targetFrames"]})
        else:
            ids = [video_identity(c["path"]) for c in self.clips]
            ref = {"videos": ids}
            fp = fingerprint(None, {"videos": [{"video": v, "start": c["start"], "end": c["end"]}
                                               for v, c in zip(ids, self.clips)],
                                    "targetFrames": pr["targetFrames"], "clipLayout": "continuous-v1"})
        with open(ws.root / "source_reference.json", "w", encoding="utf-8") as f:
            json.dump(ref, f, indent=2)
        self._stage("frame_extraction", self._extract_frames, fp)
        if self._stop_after("frame_extraction"):
            return
        problems = self.backend.check_environment(self.tools, self.m)
        if problems:
            raise StageFailed("Reconstruction environment incomplete: " + " ".join(problems) +
                              " Run `python -m pf360 doctor` for details.")
        for stage in self.backend.stages():
            fp = fingerprint(fp, self.backend.stage_inputs(stage, self._ctx()))
            if not self.backend.stage_enabled(stage, self._ctx()):
                self.results[stage] = {"enabled": False}
                self.em.emit("stage_skipped", stage=stage, message="not enabled for this job", data={"enabled": False})
                continue
            self._stage(stage, lambda s=stage: self.backend.run_stage(s, self._ctx()), fp)
            if self._stop_after(stage):
                return
        self._stage("validation", self._validate_output)
        if self.m.get("options", {}).get("autoClean"):
            self._stage("post_cleanup", self._clean_output)
        if (self.m.get("processing") or {}).get("objectLabels"):
            self._stage("object_labeling", self._label_output)
        self._stage("georeference", self._geo_output)

    # ------------------------------------------------------------ stage: input
    def _validate_input(self) -> Dict[str, Any]:
        st = "video_validation"
        raw_in = self.raw.get("input") or {}
        wanted = manifest_mod.input_clips(raw_in)
        if len(wanted) > clips_mod.MAX_CLIPS:
            raise StageFailed("At most %d videos can be combined into one splat." % clips_mod.MAX_CLIPS)
        for c in wanted:
            if not isinstance(c["path"], str) or not os.path.isfile(c["path"]):
                raise StageFailed("Source video not found: %s" % c["path"])
        if not self.tools.ffprobe:
            raise StageFailed("FFprobe not found - install FFmpeg (winget install Gyan.FFmpeg).")
        multi = len(wanted) > 1
        self.clips = []
        info: Dict[str, Any] = {}
        for i, c in enumerate(wanted):
            name = os.path.basename(c["path"])
            self.em.progress(st, 5 + 60.0 * i / len(wanted),
                             "reading metadata" + (" (%d / %d: %s)" % (i + 1, len(wanted), name) if multi else ""))
            try:
                start = float(c["start"] or 0.0)
                end = float(c["end"]) if c["end"] is not None else None
            except (TypeError, ValueError):
                raise StageFailed("Invalid start/end time for %s." % name)
            ci = video_probe.probe(self.tools.ffprobe, self.tools.ffmpeg, c["path"], quality=True, start=start, end=end)
            pre = (name + ": ") if multi else ""
            if ci.get("errors"):
                raise StageFailed(pre + " ".join(ci["errors"]), ci)
            cls = ci["classification"]
            if not cls["supported"]:
                raise StageFailed(pre + " ".join(cls["reasons"]), ci)
            if cls["requiresConfirmation"] and not raw_in.get("projectionConfirmed"):
                raise StageFailed(pre + "The projection could not be verified from the file (no spherical metadata). "
                                  "Confirm that this is a stitched equirectangular video "
                                  "(input.projectionConfirmed = true).", ci)
            for w in ci.get("warnings", []):
                self.warn(pre + w, st)
            dur = ci.get("durationSeconds")
            if not dur:
                raise StageFailed(pre + "Video duration could not be determined.", ci)
            if start >= dur:
                raise StageFailed(pre + "Start time %.1fs is beyond the end of the video (%.1fs)." % (start, dur), ci)
            if i == 0:
                info = ci
            elif (ci.get("width"), ci.get("height")) != (info.get("width"), info.get("height")):
                # One fixed pinhole camera is solved for every view: all clips must share a resolution.
                raise StageFailed("%s is %sx%s but %s is %sx%s - videos combined into one splat must have the same "
                                  "resolution." % (name, ci.get("width"), ci.get("height"), info.get("fileName"),
                                                   info.get("width"), info.get("height")), ci)
            end_eff = min(end, dur) if end is not None else dur
            self.clips.append({"path": c["path"], "start": start, "end": end, "endEffective": end_eff,
                               "duration": dur, "fps": ci.get("fps"), "window": end_eff - start,
                               "fileName": name, "info": ci})
        self.info = info
        self.em.progress(st, 70, "checking projection")
        cls = info["classification"]
        total_window = sum(c["window"] for c in self.clips)
        if multi:
            self.m = manifest_mod.validate(manifest_mod.resolve(self.raw, info["durationSeconds"], total_window))
        else:
            self.m = manifest_mod.validate(manifest_mod.resolve(self.raw, info["durationSeconds"]))
        tf = self.m["processing"]["targetFrames"]
        shares = clips_mod.split_frames(tf, [c["window"] for c in self.clips])
        for c, n in zip(self.clips, shares):
            c["targetFrames"] = n
            avail = int(c["window"] * c["fps"]) if c.get("fps") else None
            if avail is not None and n > avail:
                self.warn("Requested %d frames%s but the selected range only contains ~%d; all of them will be used."
                          % (n, (" from " + c["fileName"]) if multi else "", avail), st)
        if multi:
            pr = self.m["processing"]
            self.em.log("combining %d videos (%.0f s in total) into one reconstruction: %s frames %s"
                        % (len(self.clips), total_window, tf, " + ".join(str(n) for n in shares)), stage=st)
            if pr.get("matchingMethod") == "sequential" and not pr.get("loopDetection"):
                self.warn("Several videos with sequential matching but no loop detection: the videos are only "
                          "matched where one ends and the next starts, so they will most likely be "
                          "reconstructed as separate pieces. Turn on loop detection (vocabulary tree) or use "
                          "vocab_tree / exhaustive matching.", st)
            elif pr.get("loopDetection") and not self.tools.vocab_tree:
                self.warn("Several videos need loop detection to be joined, but the vocabulary tree engine pack is "
                          "not installed - the videos will most likely be reconstructed as separate pieces.", st)
        ws = Workspace(self.m["output"]["directory"], self._ply_name())
        try:
            ws.init()
        except RuntimeError as e:
            raise StageFailed(str(e), info)
        self.ws = ws
        try:
            self.em.log_file = open(ws.logs_dir / "worker.log", "a", encoding="utf-8")
        except OSError:
            self.em.log_file = None
        with open(self.ws.root / "manifest.json", "w", encoding="utf-8") as f:
            json.dump(self.m, f, indent=2)
        self.em.log("workspace: %s" % self.ws.root, stage=st)
        self._check_gpu_and_disk(info)
        self.em.progress(st, 100, "ready")
        out = {k: info.get(k) for k in ("fileName", "width", "height", "fps", "durationSeconds", "frameCount", "codec",
                                        "pixelFormat", "hasAudio", "fileSizeBytes")}
        out.update(projection=cls["projection"], projectionConfidence=cls["confidence"], quality=info.get("quality"))
        if multi:
            out["videos"] = [{"fileName": c["fileName"], "durationSeconds": c["duration"], "fps": c["fps"],
                              "windowSeconds": round(c["window"], 3), "targetFrames": c["targetFrames"]}
                             for c in self.clips]
        return out

    def _ply_name(self) -> str:
        name = self.m["output"].get("plyFileName")
        if name:
            return name
        paths = [c["path"] for c in self.clips] or [self.m["input"].get("videoPath") or "scene"]
        stem = Path(paths[0]).stem
        if len(paths) > 1:
            parents = {str(Path(p).resolve().parent).lower() for p in paths}
            stem = Path(paths[0]).resolve().parent.name if len(parents) == 1 else stem + "_combined"
        safe = "".join(c if c.isalnum() or c in "-_" else "_" for c in stem)[:80] or "scene"
        return safe + "_splat.ply"

    def _check_gpu_and_disk(self, info: Dict[str, Any]) -> None:
        st = "video_validation"
        stop = self.m["options"].get("stopAfter")
        needs_cuda = stop != "frame_extraction"
        env: Dict[str, Any] = {"cuda": None, "methods": []}
        if needs_cuda and self.tools.ns_python:
            self.em.progress(st, 80, "checking GPU / PyTorch")
            t = environment.query_torch(self.tools.ns_python)
            env.update(cuda=bool(t.get("cuda")), device=t.get("device"), totalMB=t.get("totalMB"),
                       freeMB=t.get("freeMB"), torch=t.get("torch"), nerfstudio=t.get("nerfstudio"))
            env["methods"] = environment.list_methods(self.tools)
            if not env["cuda"]:
                raise StageFailed("CUDA is not available to the Nerfstudio PyTorch (%s). Gaussian training and "
                                  "Nerfstudio's 360 projection need an NVIDIA CUDA GPU; CPU training is not "
                                  "attempted. You can still run frame extraction only." %
                                  (t.get("torchError") or t.get("probeError") or "torch.cuda.is_available() is False"))
            free = env.get("freeMB")
            tr = self.m["training"]
            if free is not None:
                need = 6000 if tr["method"] == "splatfacto-big" else 4000
                need = int(need * {1: 1.6, 2: 1.0, 4: 0.6, 8: 0.5}[tr["downscaleFactor"]])
                if free < need:
                    self.warn("Only %d MB of GPU memory is free; this configuration may need roughly %d MB or more "
                              "(rough guide, not a guarantee). Consider a higher downscale factor, fewer frames, "
                              "standard Splatfacto, or closing other GPU applications." % (free, need), st)
        self.results["_env"] = env
        # Disk estimate of what the REMAINING stages still need (see estimate_disk_bytes).
        w, h = info.get("width") or 0, info.get("height") or 0
        pr = self.m["processing"]
        est = estimate_disk_bytes(w, h, pr["targetFrames"], stop, self._stages_on_disk(), self.m["training"])
        free_b = self.ws.free_bytes() if self.ws else -1
        if free_b >= 0:
            if free_b < est:
                raise StageFailed("Not enough disk space in the output folder: ~%.1f GB estimated, %.1f GB free." %
                                  (est / 1e9, free_b / 1e9))
            if free_b < est * 2:
                self.warn("Disk space is tight: ~%.1f GB estimated, %.1f GB free." % (est / 1e9, free_b / 1e9), st)

    def _stages_on_disk(self) -> "set[str]":
        """Leading stages a previous run of this workspace completed and whose outputs are still present
        (cache allowed). Resuming then needs no space for them again; a changed setting would clear and
        rewrite those stage folders in place, so their space is not additionally needed either way."""
        ws = self.ws
        done: "set[str]" = set()
        if ws is None or not bool(self.m.get("options", {}).get("allowCache", True)):
            return done
        stages = ws.state.get("stages", {})
        for s in ("frame_extraction", "panorama_projection", "camera_reconstruction", "training"):
            if (stages.get(s) or {}).get("status") != "completed":
                break
            try:
                present = self._outputs_exist(s)
            except (OSError, KeyError, ValueError):
                present = False
            if not present:
                break
            done.add(s)
        return done

    # ----------------------------------------------------------- stage: frames
    def _extract_frames(self) -> Dict[str, Any]:
        """FFmpeg frames of every clip into one folder with ONE continuous numbering
        (frame_00001..), plus the clip map frames/clips.json (see clips.py)."""
        st = "frame_extraction"
        ws = self.ws
        assert ws is not None
        if not self.tools.ffmpeg:
            raise StageFailed("FFmpeg not found.")
        ws.reset_dir(ws.frames_dir)
        n_total = int(self.m["processing"]["targetFrames"])
        multi = len(self.clips) > 1
        done_before = 0          # frames written by earlier clips (progress)
        next_num = 1
        clip_map: List[Dict[str, Any]] = []
        rates: List[float] = []
        for ci, c in enumerate(self.clips):
            n = int(c["targetFrames"])
            if n <= 0:
                continue
            start, end = float(c["start"]), float(c["endEffective"])
            window = max(0.001, end - start)
            rate = n / window
            rates.append(rate)
            args = [self.tools.ffmpeg, "-nostdin", "-hide_banner", "-y", "-ss", "%.3f" % start, "-t", "%.3f" % window,
                    "-i", c["path"], "-vf", "fps=%.6f" % rate, "-frames:v", str(n), "-q:v", "2",
                    "-start_number", str(next_num),
                    "-progress", "pipe:1", "-nostats", str(ws.frames_dir / "frame_%05d.jpg")]
            label = (" (%d / %d: %s)" % (ci + 1, len(self.clips), c["fileName"])) if multi else ""

            def on_line(l: str, base=done_before, label=label) -> None:
                if l.startswith("frame="):
                    try:
                        k = int(l.split("=", 1)[1])
                        self.em.progress(st, 100.0 * (base + k) / n_total, "%d / %d frames%s" % (base + k, n_total, label))
                    except ValueError:
                        pass
            with ws.open_log("ffmpeg.log") as log:
                if multi:
                    log.write("pf360: clip %d/%d %s -> frames from %05d\n" % (ci + 1, len(self.clips), c["path"], next_num))
                rc = procrun.run(args, cancel=self.cancel, on_line=on_line, log=log)
            got = sum(1 for _ in ws.frames_dir.glob("frame_*.jpg")) - (next_num - 1)
            if rc != 0 or got <= 0:
                raise StageFailed("FFmpeg frame extraction failed%s (exit %d) - see logs/ffmpeg.log" %
                                  ((" for " + c["fileName"]) if multi else "", rc))
            if got < 0.9 * n:
                self.warn("Extracted %d frames%s (requested %d)." % (got, (" from " + c["fileName"]) if multi else "", n), st)
            clip_map.append({"path": c["path"], "fileName": c["fileName"], "startSeconds": start, "endSeconds": end,
                             "firstFrame": next_num, "frameCount": got, "samplingRateFps": round(rate, 4)})
            next_num += got
            done_before += got
        clips_mod.write_map(ws.frames_dir, clip_map)
        total = next_num - 1
        if total < 10:
            self.warn("Only %d frames - reconstruction quality will be very limited." % total, st)
        out: Dict[str, Any] = {"framesSelected": total, "framesRequested": n_total,
                               "startSeconds": clip_map[0]["startSeconds"] if clip_map else 0.0,
                               "endSeconds": clip_map[-1]["endSeconds"] if clip_map else 0.0,
                               "samplingRateFps": round(rates[0], 4) if rates else 0.0}
        if multi:
            out["clips"] = [{k: c[k] for k in ("fileName", "firstFrame", "frameCount", "samplingRateFps")}
                            for c in clip_map]
        return out

    # --------------------------------------------------------- stage: validate
    def _validate_output(self) -> Dict[str, Any]:
        st = "validation"
        ply = self.backend.result_ply(self._ctx())
        if ply is None:
            raise StageFailed("No exported PLY to validate.")
        self.em.progress(st, None, "checking PLY header and values")
        rep = None
        if self.tools.ns_python:     # numpy lives there -> full numeric scan
            try:
                env = procrun.child_env(extra={"PYTHONPATH": PKG_PARENT})
                cp = procrun.capture([self.tools.ns_python, "-m", "pf360", "validate-ply", str(ply), "--json"],
                                     timeout=1800, env=env)
                rep = json.loads(cp.stdout.decode("utf-8", "replace"))
            except Exception as e:  # noqa: BLE001
                _stderr("validate-ply in Nerfstudio env failed (%s); falling back to sampled check" % e)
        if rep is None:
            rep = ply_validate.validate(str(ply))
        for w in rep.get("warnings", []):
            self.warn(w, st)
        if not rep.get("ok"):
            raise StageFailed("Exported PLY failed validation: " + "; ".join(rep.get("errors", [])), rep)
        return rep

    def _clean_output(self) -> Dict[str, Any]:
        st = "post_cleanup"
        ply = self.backend.result_ply(self._ctx())
        if ply is None or not ply.is_file():
            return {"enabled": False, "reason": "no_ply"}
        out_ply = ply.with_name(ply.stem + "_clean.ply")
        tf: Optional[Path] = None
        if self.ws is not None:
            for cand in (self.ws.training_dir / "lfs_input" / "transforms.json",
                         self.ws.processed_dir / "transforms.json"):
                if cand.is_file():
                    tf = cand
                    break
        self.em.progress(st, 10, "cleaning floaters and noise")
        try:
            stats = splat_clean.clean_splat_ply(ply, out_ply, transforms_json=tf)
        except Exception as e:  # noqa: BLE001
            self.warn("Post-train cleanup skipped (%s); keeping original PLY." % e, st)
            return {"enabled": True, "skipped": True, "error": str(e)}
        for w in stats.get("warnings") or []:
            self.warn(w, st)
        stats["enabled"] = True
        stats["cleanPath"] = str(out_ply)
        self.em.progress(st, 100, "kept %d / %d splats" % (stats["kept"], stats["total"]))
        return stats

    def _label_output(self) -> Dict[str, Any]:
        st = "object_labeling"
        ply = self.backend.result_ply(self._ctx())
        if ply is None or not ply.is_file():
            return {"enabled": False, "reason": "no_ply"}
        if not (self.tools.ns_python and self.tools.mask_model):
            self.warn("Object labeling skipped: masking add-on is not installed.", st)
            return {"enabled": False, "ok": False, "reason": "mask_model_missing"}
        if self.ws is None:
            return {"enabled": False, "reason": "no_workspace"}
        tf = self.ws.training_dir / "lfs_input" / "transforms.json"
        if not tf.is_file():
            tf = self.ws.processed_dir / "transforms.json"
        if not tf.is_file():
            self.warn("Object labeling skipped: transforms.json not found.", st)
            return {"enabled": False, "ok": False, "reason": "no_transforms"}
        labels_dir = self.ws.processed_dir / "semantic_labels"
        tmp_masks = self.ws.processed_dir / "_label_tmp_masks"
        try:
            if not (labels_dir / "id2label.json").is_file():
                self.em.progress(st, 15, "segmenting views for object labels")
                helper = Path(__file__).with_name("ns_helpers") / "mask.py"
                img_dir = self.ws.processed_dir / "images"
                cp = procrun.capture([self.tools.ns_python, str(helper), "--model", self.tools.mask_model,
                                      "--images", str(img_dir), "--out", str(tmp_masks),
                                      "--labels-out", str(labels_dir), "--groups", "people"],
                                     timeout=1800, env=procrun.child_env(extra=self.tools.ns_env()))
                if cp.returncode != 0:
                    msg = cp.stderr.decode("utf-8", "replace")[-400:]
                    self.warn("Object labeling skipped (segmentation failed: %s)" % msg, st)
                    return {"enabled": True, "ok": False, "reason": "segmentation_failed"}
            self.em.progress(st, 60, "lifting 2D labels to 3D splats")
            from . import splat_label
            stats = splat_label.lift_labels_from_views(ply, tf, labels_dir)
            stats["enabled"] = True
            stats["ok"] = True
            self.em.progress(st, 100, "labeled %d / %d splats" % (stats["labeledSplats"], stats["splats"]))
            return stats
        except procrun.Cancelled:
            raise
        except Exception as e:  # noqa: BLE001
            self.warn("Object labeling skipped (%s)." % e, st)
            return {"enabled": True, "ok": False, "reason": str(e)}
        finally:
            shutil.rmtree(tmp_masks, ignore_errors=True)

    def _geo_output(self) -> Dict[str, Any]:
        st = "georeference"
        ply = self.backend.result_ply(self._ctx())
        if ply is None or not ply.is_file() or self.ws is None:
            return {"enabled": False, "reason": "no_ply"}
        from . import geo
        inp = (self.m or {}).get("input") or {}
        try:
            res = geo.fit_workspace_geo(self.ws.root, ply_path=ply, gpx_dir=inp.get("gpxDir"), write_sidecar=True)
        except procrun.Cancelled:
            raise
        except Exception as e:  # noqa: BLE001
            self.warn("Georeferencing skipped: %s" % e, st)
            return {"enabled": False, "ok": False, "reason": str(e)}
        for w in res.get("warnings") or []:
            self.warn(w, st)
        if not res.get("ok"):
            reason = res.get("reason") or "no GPX/INSV match"
            if "matched only 0" not in reason:
                self.warn("Georeferencing skipped: " + reason, st)
            return {"enabled": False, "ok": False, "reason": reason}
        g = res["geo"]
        self.em.progress(st, 100, "UTM %s (EPSG:%d), res %.2f m" % (g["utmZone"], g["epsg"], g["residualM"]))
        return geo.redact_geo_result(res)

    # ------------------------------------------------------------------ report
    def _report(self, status: str, err: Optional[str]) -> Dict[str, Any]:
        r = self.results
        vv, fe = r.get("video_validation", {}), r.get("frame_extraction", {})
        pp, cr = r.get("panorama_projection", {}), r.get("camera_reconstruction", {})
        tr, ex, va = r.get("training", {}), r.get("export", {}), r.get("validation", {})
        mt = self.m.get("training", {}) if self.m else {}
        t = self.timings
        def s(*keys: str) -> Optional[float]:
            vals = [t[k] for k in keys if k in t]
            return round(sum(vals), 2) if vals else None
        return {
            "jobId": self.em.job_id, "status": status, "error": err, "workerVersion": __version__,
            "workspace": str(self.ws.root) if self.ws else None,
            "input": {"filename": vv.get("fileName") or self.info.get("fileName"),
                      "durationSeconds": (round(sum(c["window"] for c in self.clips), 3) if len(self.clips) > 1
                                          else vv.get("durationSeconds")),
                      "videos": [c["fileName"] for c in self.clips] if len(self.clips) > 1 else None,
                      "resolution": [vv["width"], vv["height"]] if vv.get("width") else None,
                      "fps": vv.get("fps"), "codec": vv.get("codec"), "projection": vv.get("projection")},
            "processing": {"framesSelected": fe.get("framesSelected"), "viewsPerFrame": pp.get("viewsPerFrame"),
                           "generatedImages": pp.get("perspectiveImages"),
                           "perspectiveSize": pp.get("perspectiveSize"),
                           "registeredImages": cr.get("registeredImages"),
                           "registrationRatio": cr.get("registrationRatio"),
                           "distinctCameraPositions": cr.get("distinctCameraPositions"),
                           "sparsePointCloud": cr.get("sparsePointCloud"),
                           "masking": r.get("masking") or {"enabled": False}},
            "training": {"engine": tr.get("engine") or mt.get("engine", "nerfstudio"),
                         "method": tr.get("method") or mt.get("method"), "iterations": tr.get("iterations"),
                         "strategy": tr.get("strategy") or mt.get("lfsStrategy"),
                         "qualityPreset": mt.get("qualityPreset"), "downscaleFactor": mt.get("downscaleFactor"),
                         "gpu": (r.get("_env") or {}).get("device"),
                         "lfsCommit": tr.get("lfsCommit"), "lfsExeSha256": ex.get("lfsExeSha256")},
            "output": {"format": "3dgs-ply", "path": ex.get("path") if va.get("ok") else None,
                       "gaussianCount": va.get("gaussianCount"), "fileSizeBytes": va.get("fileSizeBytes"),
                       "shDegree": va.get("shDegree"), "numericCheck": va.get("numericCheck"),
                       "upAxis": "z_up" if va.get("ok") else None,
                       "cleanup": r.get("post_cleanup")},
            "timings": {"validationSeconds": s("video_validation"),
                        "preprocessingSeconds": s("frame_extraction", "panorama_projection", "masking"),
                        "reconstructionSeconds": s("camera_reconstruction"), "trainingSeconds": s("training"),
                        "exportSeconds": s("export", "validation")},
            "warnings": self.warnings,
        }


def run_manifest(path: str, stdin_control: bool = False) -> int:
    em = Emitter()
    cancel = procrun.CancelToken()
    em.emit("worker_ready", message="pf360 %s, Python %s" % (__version__, sys.version.split()[0]))
    try:
        with open(path, "r", encoding="utf-8") as f:
            raw = json.load(f)
        if not isinstance(raw, dict):
            raise ValueError("manifest root must be an object")
    except (OSError, ValueError) as e:
        em.emit("job_failed", message="Cannot read manifest: %s" % e)
        return EXIT_MANIFEST
    if stdin_control:
        start_stdin_listener(cancel, em)
    job = Job(raw, em, cancel)
    try:
        return job.run()
    except KeyboardInterrupt:
        cancel.cancel()
        em.emit("job_cancelled", message="interrupted")
        return EXIT_CANCELLED
    finally:
        if em.log_file is not None:
            em.log_file.close()
