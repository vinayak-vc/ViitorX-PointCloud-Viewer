"""Multi-video input: several clips of ONE location reconstructed into ONE splat (stdlib only).

Frames of all clips are extracted into the same folder with ONE continuous numbering
(clip 1 -> frame_00001..frame_000n1, clip 2 continues at n1+1, ...). Every later stage keeps
working on plain `frame_<N>` names; only the steps that assume "consecutive frame numbers =
consecutive positions on one walk" need to know where a clip ends:

  * the long-range edge filter (maxPanoGap) must keep matches BETWEEN clips - they are what joins
    the clips into one model - and only cap gaps inside a clip;
  * the misplaced-panorama check must not compare the last panorama of one clip with the first
    of the next (they are not neighbours on any walk).

The clip map is written next to the frames as `clips.json` by the frame-extraction stage. A
workspace without it (every job from before multi-video input) is one clip.
"""
from __future__ import annotations

import bisect
import json
import re
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

CLIPS_FILE = "clips.json"
MAX_CLIPS = 64
_FRAME_NUM_RE = re.compile(r"frame_(\d+)")


def split_frames(total: int, windows: Sequence[float], min_per_clip: int = 2) -> List[int]:
    """Shares `total` frames between clips in proportion to their time windows (largest
    remainder), giving every clip at least `min_per_clip` when the total allows it."""
    n = len(windows)
    if n == 0:
        return []
    w = [max(0.0, float(x)) for x in windows]
    s = sum(w)
    if s <= 0:
        w, s = [1.0] * n, float(n)
    floor_min = min_per_clip if total >= min_per_clip * n else max(0, total // n)
    rest = total - floor_min * n
    raw = [rest * x / s for x in w]
    out = [floor_min + int(r) for r in raw]
    left = total - sum(out)
    order = sorted(range(n), key=lambda i: (raw[i] - int(raw[i]), w[i]), reverse=True)
    for i in order[:left]:
        out[i] += 1
    return out


def write_map(frames_dir: Path, clips: List[Dict[str, Any]]) -> None:
    """clips: [{path, startSeconds, endSeconds, firstFrame (1-based), frameCount}, ...]"""
    tmp = frames_dir / (CLIPS_FILE + ".tmp")
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump({"version": 1, "clips": clips}, f, indent=2)
    tmp.replace(frames_dir / CLIPS_FILE)


def load_map(frames_dir: Path) -> List[Dict[str, Any]]:
    p = Path(frames_dir) / CLIPS_FILE
    if not p.is_file():
        return []
    try:
        with open(p, "r", encoding="utf-8") as f:
            data = json.load(f)
        clips = data.get("clips") if isinstance(data, dict) else None
        return [c for c in clips if isinstance(c, dict)] if isinstance(clips, list) else []
    except (OSError, ValueError):
        return []


def clip_starts(frames_dir: Optional[Path]) -> List[int]:
    """0-based panorama indices (frame number - 1) where each clip starts, ascending.
    [] or a single entry = one clip (no boundaries)."""
    if frames_dir is None:
        return []
    starts = []
    for c in load_map(Path(frames_dir)):
        try:
            starts.append(int(c["firstFrame"]) - 1)
        except (KeyError, TypeError, ValueError):
            return []
    return sorted(set(starts))


def clip_of(pano_index: int, starts: Sequence[int]) -> int:
    """Clip number of a 0-based panorama index (0 when there are no boundaries)."""
    if len(starts) < 2:
        return 0
    return max(0, bisect.bisect_right(starts, pano_index) - 1)


def pano_index(name: str) -> Optional[int]:
    """0-based panorama index of 'frame_00012' / 'frame_00012_3.jpg' (None if not a frame name)."""
    m = _FRAME_NUM_RE.search(str(name))
    return int(m.group(1)) - 1 if m else None
