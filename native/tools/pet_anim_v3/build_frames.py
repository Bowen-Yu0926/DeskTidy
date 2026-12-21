#!/usr/bin/env python3
"""DeskTidy pet_anim_v3 frame production: video -> aligned transparent cel sequence.

Pipeline: ffmpeg 15fps extract -> u2net alpha -> segment pick (low drift /
low endpoint diff) -> alpha cleanup (curve + largest components + bg color
decontamination) -> ONE global affine per sequence (median alpha bbox) into
the pose's existing canvas size -> staged PNG cels.
"""
import json, math, os, subprocess, sys
import numpy as np
from PIL import Image

sys.path.insert(0, "/home/hatch/petv3_work")
from u2net_lib import alpha_of

WORK = "/home/hatch/petv3_work"
VID = "/home/hatch/workspace/DeskTidy/native/tools/pet_anim_v3/videos"
FPS = 15

JOBS = {
    # REGEN2 (2026-12-21): mech enter/fall, voyage fall, jiaojiao enter,
    # blackcat enter and ALL hoodie packs (slim redesign) were rebuilt
    # OUTSIDE this pipeline from media-generation-*-regen2-*.mp4 sources
    # (see REGEN2.md). Do NOT rerun the old jobs below for those poses —
    # they would overwrite the regen2 packs with the old videos.
    # job: (video glob, out pose name, canvas (w,h), window_s, t_range, mode)
    "hoodie_idle":   ("media-generation-hoodie-idle-0-*.mp4",   "hoodie_idle",   (314, 376), 2.0, (0.7, 7.3), "drift"),
    "voyage_idle":   ("media-generation-voyage-idle-0-*.mp4",   "voyage_idle",   (295, 376), 2.0, (0.7, 7.3), "drift"),
    "xianjian_idle": ("media-generation-xianjian-idle-0-*.mp4", "xianjian_idle", (295, 376), 2.0, (0.7, 7.3), "drift"),
    "hoodie_wait":   ("media-generation-hoodie-wait-phone-0-*.mp4",   "hoodie_wait",   (540, 376), 2.4, (4.0, 7.0), "loop"),
    # WAIT REDO (2026-12-10, user: old version ugly). This v2 source SUPERSEDES
    # the hoodie_wait video above — do NOT reinstall hoodie_wait from the old
    # wait-phone-0 video. Reproduced segment: start_frame 60 (4.0s @15fps),
    # 36 cels, stride 1, mode loop, picked by pick_window with t_range below.
    # See WAIT_REDO.md for diagnosis and full record.
    "hoodie_wait_v2": ("media-generation-hoodie-wait-phone-v2-0-*.mp4", "hoodie_wait", (540, 376), 2.4, (3.9, 4.3), "loop"),
    "voyage_wait":   ("media-generation-voyage-wait-butterfly-0-*.mp4", "voyage_wait",  (430, 360), 2.8, (0.5, 6.5), "loop"),
    "xianjian_sleep": ("media-generation-xianjian-wait-sleep-0-*.mp4", "xianjian_sleep", (249, 400), 2.6, (4.2, 7.0), "drift"),
    # Batch 2: wait/sleep enter transitions (one-shot; exit replays reversed).
    "hoodie_waitin":   ("media-generation-hoodie-waitin-0-*.mp4",   "hoodie_enter",   (540, 376), 1.7, (3.1, 3.3), "oneshot"),
    "xianjian_sleepin": ("media-generation-xianjian-sleepin-0-*.mp4", "xianjian_enter", (249, 400), 2.0, (3.1, 3.3), "oneshot"),
    "voyage_waitin":   ("media-generation-voyage-waitin-0-*.mp4",   "voyage_enter",   (430, 360), 1.6, (3.9, 4.2), "oneshot"),
    # Batch 3: pet (摸摸) reactions, installed into the existing "play" pose.
    "hoodie_pet":   ("media-generation-hoodie-pet-0-*.mp4",   "hoodie_pet",   (314, 376), 3.2, (4.6, 4.9), "oneshot"),
    "voyage_pet":   ("media-generation-voyage-pet-0-*.mp4",   "voyage_pet",   (430, 360), 3.2, (1.2, 1.5), "oneshot"),
    "xianjian_pet": ("media-generation-xianjian-pet-0-*.mp4", "xianjian_pet", (329, 376), 3.2, (0.9, 1.2), "oneshot"),
    # Batch 4: hold (drag) loops — small sway windows once fully airborne,
    # played ping-pong at runtime. Tuple ext: (…, stride, largest_only).
    "hoodie_hold":   ("media-generation-hoodie-hold-0-*.mp4",   "hoodie_hold",   (444, 360), 2.4, (2.9, 3.2), "loop", 1, False),
    "voyage_hold":   ("media-generation-voyage-hold-0-*.mp4",   "voyage_hold",   (257, 360), 2.4, (1.9, 2.2), "loop", 1, False),
    "xianjian_hold": ("media-generation-xianjian-hold-0-*.mp4", "xianjian_hold", (347, 376), 2.4, (3.2, 3.5), "loop", 1, False),
    # Batch 4: fall one-shots (air -> land -> recover), 66ms/cel forward once.
    "hoodie_fall":   ("media-generation-hoodie-fall-0-*.mp4",   "hoodie_fall",   (325, 360), 4.4, (0.95, 1.1), "oneshot", 1, False),
    # voyage_fall: BATCH6 (2026-12-10) rebuilt this pack OUTSIDE the plain
    # JOBS pipeline — do NOT rerun this job expecting the installed pack.
    # Actual build (see fix_batch6.py "voyage"/"voyagehat" and BATCH6.md):
    # start_frame 10, drop source cels [11,12,13,19,20,21] (hat loss in
    # the source video), extension raw frames 70-111 (get-up / hat pickup
    # / toss / catch / hat back on), 96 cels total, compact canvas
    # 288x486 (S=0.3893). The tuple below only keeps the headline numbers
    # (canvas / 96 cels = 6.4s window) roughly in sync.
    "voyage_fall":   ("media-generation-voyage-fall-0-*.mp4",   "voyage_fall",   (288, 486), 6.4, (0.6, 0.75), "oneshot", 1, False),
    "xianjian_fall": ("media-generation-xianjian-fall-0-*.mp4", "xianjian_fall", (377, 376), 3.67, (1.3, 1.45), "oneshot", 1, False),
    # Batch 4: trash one-shots. Source pacing is slow (folding/crumpling
    # takes ~5s), so stride 2 (7.5fps source) -> ~3s at 66ms/cel; the throw
    # moment lands at ~2.3s (hoodie) / ~2.8s (voyage) / slash 0.8-2.0s
    # (xianjian) of playback, matching the runtime prop launch delays.
    # largest_only drops the in-frame plane/ball after release (the runtime
    # prop draws the flying object; a second one in-frame would double it).
    # Batch 8: jiaojiao （蕉蕉）, 4th character. Built OUTSIDE the plain
    # JOBS pipeline by ~/petv3_work/jiaojiao_build.py (+ jiaojiao_fix_
    # enter.py) with ONE anchored scale S=0.5192 (idle source median ->
    # 365px canvas) and compact union canvases — the tuples below are
    # headline records only (canvas = shipped compact canvas); see
    # BATCH8.md and ~/petv3_work/segments_jiaojiao.json for the pinned
    # 15fps segments. Do NOT rerun these through process()/pick_window.
    # jiaojiao_trash built in the BATCH8 follow-up round by
    # ~/petv3_work/jiaojiao_trash_build.py (15fps frames 42..88, release
    # at cel 40 = the 2.40s runtime ball-launch anchor in pet_window.cpp;
    # cels >= 41 largest_only so the runtime prop_ball owns the flight).
    "jiaojiao_idle":  ("media-generation-jiaojiao-idle-0-*.mp4",  "jiaojiao_idle",  (287, 407), 2.0, (4.0, 4.0), "loop"),
    "jiaojiao_enter": ("media-generation-jiaojiao-enter-0-*.mp4", "jiaojiao_enter", (314, 423), 1.73, (4.2, 4.2), "oneshot"),
    "jiaojiao_pet":   ("media-generation-jiaojiao-pet-0-*.mp4",   "jiaojiao_pet",   (324, 411), 3.2, (3.67, 3.67), "oneshot"),
    "jiaojiao_hold":  ("media-generation-jiaojiao-hold-0-*.mp4",  "jiaojiao_hold",  (365, 426), 2.4, (2.93, 2.93), "loop", 1, False),
    "jiaojiao_fall":  ("media-generation-jiaojiao-fall-0-*.mp4",  "jiaojiao_fall",  (563, 427), 4.4, (0.8, 0.8), "oneshot", 1, False),
    "jiaojiao_wait":  ("media-generation-jiaojiao-wait-0-*.mp4",  "jiaojiao_wait",  (331, 403), 2.2, (2.4, 2.4), "loop"),
    "jiaojiao_trash": ("media-generation-jiaojiao-trash-0-*.mp4", "jiaojiao_trash", (310, 395), 2.82, (2.8, 5.93), "oneshot"),
    # Batch 9 (1/3): blackcat （墨墨）, 5th character. Built OUTSIDE the
    # plain JOBS pipeline by ~/petv3_work/blackcat_build.py (+ fix_enter /
    # fix_hold) with anchored scale S=0.3950 (idle median -> 365px) and
    # compact union canvases — tuples below are headline records only.
    # idle cels come from the PET video's ending (115..144): the idle
    # video frames too tight (feet/tail clipped). enter cels rescaled
    # x1.277 (source framing 22% smaller). See BATCH9.md and
    # ~/petv3_work/segments_blackcat.json. Do NOT rerun via process().
    # blackcat_trash built in the BATCH9 follow-up round by
    # ~/petv3_work/blackcat_trash_build.py (spliced 15fps segment,
    # paw-flick release at cel 34 = the 2.04s runtime ball-launch
    # anchor in pet_window.cpp; cels >= 35 largest_only so the
    # runtime prop_ball owns the flight).
    "blackcat_idle":  ("media-generation-blackcat-pet-0-*.mp4",   "blackcat_idle",  (218, 393), 2.0, (7.67, 7.67), "loop"),
    "blackcat_enter": ("media-generation-blackcat-enter-0-*.mp4", "blackcat_enter", (335, 492), 1.73, (1.2, 1.2), "oneshot"),
    "blackcat_pet":   ("media-generation-blackcat-pet-0-*.mp4",   "blackcat_pet",   (279, 388), 3.2, (0.0, 0.0), "oneshot"),
    "blackcat_hold":  ("media-generation-blackcat-hold-0-*.mp4",  "blackcat_hold",  (260, 475), 2.4, (5.6, 5.6), "loop", 1, False),
    "blackcat_fall":  ("media-generation-blackcat-fall-0-*.mp4",  "blackcat_fall",  (279, 453), 4.4, (0.53, 0.53), "oneshot", 1, False),
    "blackcat_wait":  ("media-generation-blackcat-wait-0-*.mp4",  "blackcat_wait",  (279, 410), 2.2, (7.47, 7.47), "loop"),
    "blackcat_trash": ("media-generation-blackcat-trash-0-*.mp4", "blackcat_trash", (279, 403), 2.82, (0.0, 7.0), "oneshot"),
    # Batch 9 (2/3): philosopher （老哲）, 6th character. Built OUTSIDE
    # the plain JOBS pipeline by ~/petv3_work/philosopher_build.py with
    # anchored scale S=0.3275 (idle median 1114.5px -> 365px) and compact
    # union canvases — tuples below are headline records only. idle cels
    # come from the PET video's ending (115..144 beard-stroke settle; 6
    # videos made 7 packs). trash paper-ball release at cel 38 = the
    # 2.28s runtime anchor in pet_window.cpp; cels > 38 largest_only so
    # the runtime prop_ball owns the flight. See BATCH9.md and
    # ~/petv3_work/segments_philosopher.json. Do NOT rerun via process().
    "philosopher_idle":  ("media-generation-philosopher-pet-0-*.mp4",   "philosopher_idle",  (190, 392), 2.0, (7.67, 7.67), "loop"),
    "philosopher_enter": ("media-generation-philosopher-enter-0-*.mp4", "philosopher_enter", (239, 394), 1.73, (1.2, 1.2), "oneshot"),
    "philosopher_pet":   ("media-generation-philosopher-pet-0-*.mp4",   "philosopher_pet",   (247, 412), 3.2, (0.0, 0.0), "oneshot"),
    "philosopher_hold":  ("media-generation-philosopher-hold-0-*.mp4",  "philosopher_hold",  (240, 422), 2.4, (5.6, 5.6), "loop", 1, False),
    "philosopher_fall":  ("media-generation-philosopher-fall-0-*.mp4",  "philosopher_fall",  (255, 432), 4.4, (0.53, 0.53), "oneshot", 1, False),
    "philosopher_wait":  ("media-generation-philosopher-wait-0-*.mp4",  "philosopher_wait",  (192, 388), 2.2, (7.47, 7.47), "loop"),
    "philosopher_trash": ("media-generation-philosopher-trash-0-*.mp4", "philosopher_trash", (255, 390), 2.82, (0.0, 7.0), "oneshot"),
    # Batch 9 (3/3): mech （大铁， green mech), 7th character. Built OUTSIDE
    # the plain JOBS pipeline by ~/petv3_work/mech_build.py (+ mech_fix.py)
    # with hybrid u2net+key matting and per-pose scale = 365 / standing-ref
    # height, compact union canvases — tuples below are headline records
    # only. idle cels come from the ENTER video's tail (82..111 eye-glow
    # breathing; 6 videos made 7 packs). trash paper-ball release at cel 32
    # = the 1.92s runtime anchor in pet_window.cpp; cels > 32 largest_only
    # so the runtime prop_ball owns the flight. See BATCH9.md and
    # ~/petv3_work/segments_mech.json. Do NOT rerun via process().
    "mech_idle":  ("media-generation-mech-enter-0-*.mp4", "mech_idle",  (296, 392), 2.0, (7.67, 7.67), "loop"),
    "mech_enter": ("media-generation-mech-enter-0-*.mp4", "mech_enter", (316, 399), 1.73, (1.2, 1.2), "oneshot"),
    "mech_pet":   ("media-generation-mech-pet-0-*.mp4",   "mech_pet",   (306, 394), 3.2, (0.0, 0.0), "oneshot"),
    "mech_hold":  ("media-generation-mech-hold-0-*.mp4",  "mech_hold",  (305, 393), 2.4, (5.6, 5.6), "loop", 1, False),
    "mech_fall":  ("media-generation-mech-fall-0-*.mp4",  "mech_fall",  (308, 406), 4.4, (0.53, 0.53), "oneshot", 1, False),
    "mech_wait":  ("media-generation-mech-wait-0-*.mp4",  "mech_wait",  (270, 393), 2.2, (7.47, 7.47), "loop"),
    "mech_trash": ("media-generation-mech-trash-0-*.mp4", "mech_trash", (304, 391), 2.82, (0.0, 7.0), "oneshot"),
    "hoodie_trash":   ("media-generation-hoodie-trash-0-*.mp4",   "hoodie_trash",   (960, 752), 6.33, (1.95, 2.1), "oneshot", 2, True),
    "voyage_trash":   ("media-generation-voyage-trash-0-*.mp4",   "voyage_trash",   (430, 347), 5.66, (0.62, 0.75), "oneshot", 2, True),
    "xianjian_trash": ("media-generation-xianjian-trash-0-*.mp4", "xianjian_trash", (396, 376), 5.67, (0.95, 1.1), "oneshot", 2, False),
}

def job_ext(job):
    spec = JOBS[job]
    stride = spec[6] if len(spec) > 6 else 1
    largest_only = spec[7] if len(spec) > 7 else False
    return stride, largest_only

def extract(job, video):
    d = os.path.join(WORK, "frames", job)
    os.makedirs(d, exist_ok=True)
    if not os.listdir(d):
        subprocess.run(["ffmpeg", "-y", "-v", "error", "-i", video,
                        "-vf", f"fps={FPS}", os.path.join(d, "f_%03d.png")], check=True)
    return sorted(os.path.join(d, f) for f in os.listdir(d) if f.endswith(".png"))

def bg_dist_bbox(path):
    """Cheap fg bbox from distance to corner color (plain-bg videos)."""
    im = Image.open(path).convert("RGB")
    small = im.resize((168, 336))
    a = np.asarray(small).astype(np.float32)
    corners = np.concatenate([a[:8, :8].reshape(-1, 3), a[:8, -8:].reshape(-1, 3),
                              a[-8:, :8].reshape(-1, 3), a[-8:, -8:].reshape(-1, 3)])
    bg = np.median(corners, axis=0)
    dist = np.abs(a - bg).sum(axis=2)
    mask = dist > 60
    ys, xs = np.nonzero(mask)
    if len(xs) == 0:
        return None
    s = 4  # small is 1/4 of 672x1344
    return (xs.min() * s, ys.min() * s, xs.max() * s, ys.max() * s)

def thumb_gray(path):
    im = Image.open(path).convert("L").resize((84, 168))
    return np.asarray(im).astype(np.float32)

def analyze(job, frames):
    n = len(frames)
    bboxes, thumbs = [], []
    for i, f in enumerate(frames):
        if i % 2 == 0:
            bboxes.append(bg_dist_bbox(f))
            thumbs.append(thumb_gray(f))
    return bboxes, thumbs  # at 7.5fps

def pick_window(job, bboxes, thumbs):
    _, _, _, win_s, (t0, t1), mode = JOBS[job][:6]
    step = 2  # frames per analysis sample (15fps -> 7.5fps)
    win = int(round(win_s * FPS / step))
    best = None
    for si in range(len(bboxes) - win):
        t_start = si * step / FPS
        if t_start < t0 or t_start > t1:
            continue
        seg = [b for b in bboxes[si:si + win + 1] if b]
        if len(seg) < win // 2:
            continue
        hs = np.array([b[3] - b[1] for b in seg], float)
        cxs = np.array([(b[0] + b[2]) / 2 for b in seg], float)
        bys = np.array([b[3] for b in seg], float)
        drift = hs.std() / hs.mean() * 3 + cxs.std() / 60.0 + bys.std() / 60.0
        if mode == "oneshot":
            # One-shot actions (transitions / reactions): take the FIRST
            # valid window in range — the action starts there by design.
            return (float(drift), si * step, win * step)
        score = drift
        if mode == "loop":
            d = np.abs(thumbs[si] - thumbs[si + win]).mean() / 255.0
            score = drift + d * 2.0
        if best is None or score < best[0]:
            best = (score, si * step, win * step)  # in 15fps frame indices
    return best

def clean_alpha(alpha: Image.Image, largest_only: bool = False) -> Image.Image:
    a = np.asarray(alpha).astype(np.float32)
    a = np.clip((a - 14) * 255.0 / (255 - 28), 0, 255)
    # largest-components filter on 1/4 grid (kills specks / floating dots)
    small = Image.fromarray(a.astype(np.uint8)).resize(
        (alpha.width // 4, alpha.height // 4), Image.BILINEAR)
    sm = np.asarray(small) > 60
    lab = np.zeros(sm.shape, np.int32)
    cur = 0
    sizes = {}
    from collections import deque
    for y in range(sm.shape[0]):
        for x in range(sm.shape[1]):
            if sm[y, x] and lab[y, x] == 0:
                cur += 1
                q = deque([(y, x)]); lab[y, x] = cur; cnt = 0
                while q:
                    cy, cx = q.popleft(); cnt += 1
                    for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                        ny, nx = cy + dy, cx + dx
                        if 0 <= ny < sm.shape[0] and 0 <= nx < sm.shape[1] \
                                and sm[ny, nx] and lab[ny, nx] == 0:
                            lab[ny, nx] = cur; q.append((ny, nx))
                sizes[cur] = cnt
    if sizes:
        biggest = max(sizes.values())
        if largest_only:
            keep = {k for k, v in sizes.items() if v == biggest}
        else:
            keep = {k for k, v in sizes.items() if v >= 0.02 * biggest}
        keepmask = np.isin(lab, list(keep))
        keepmask = np.asarray(Image.fromarray((keepmask * 255).astype(np.uint8)).resize(
            (alpha.width, alpha.height), Image.NEAREST)) > 0
        a = np.where(keepmask, a, 0)
    return Image.fromarray(a.astype(np.uint8), "L")

def decontaminate(rgb: Image.Image, alpha: Image.Image) -> Image.Image:
    arr = np.asarray(rgb).astype(np.float32)
    al = np.asarray(alpha).astype(np.float32) / 255.0
    h, w = al.shape
    corners = np.concatenate([
        arr[:12, :12].reshape(-1, 3), arr[:12, -12:].reshape(-1, 3),
        arr[-12:, :12].reshape(-1, 3), arr[-12:, -12:].reshape(-1, 3)])
    bg = np.median(corners, axis=0)
    a3 = al[..., None]
    fg = (arr - (1 - a3) * bg) / np.maximum(a3, 1e-4)
    out = np.where(a3 > 0.02, np.clip(fg, 0, 255), arr)
    return Image.fromarray(out.astype(np.uint8), "RGB")

def process(job, frames, start, count):
    _, pose, (cw, ch), _, _, _ = JOBS[job][:6]
    stride, largest_only = job_ext(job)
    sel = frames[start:start + count:stride]
    cuts = []
    for f in sel:
        im = Image.open(f)
        al = clean_alpha(alpha_of(im), largest_only)
        rgb = decontaminate(im, al)
        rgba = rgb.convert("RGBA"); rgba.putalpha(al)
        cuts.append(rgba)
    boxes = []
    for c in cuts:
        bb = c.getchannel("A").point(lambda v: 255 if v > 100 else 0).getbbox()
        boxes.append(bb)
    med = np.median(np.array(boxes, float), axis=0)
    bw, bh = med[2] - med[0], med[3] - med[1]
    scale = min(cw * 0.97 / bw, ch * 0.97 / bh)
    off_x = cw / 2 - (med[0] + bw / 2) * scale
    off_y = (ch - 3) - med[3] * scale
    stage = os.path.join(WORK, "stage")
    os.makedirs(stage, exist_ok=True)
    for old in os.listdir(stage):
        if old.startswith(pose + "_"):
            os.remove(os.path.join(stage, old))
    for i, c in enumerate(cuts):
        nw, nh = round(c.width * scale), round(c.height * scale)
        r = c.convert("RGBa").resize((nw, nh), Image.LANCZOS).convert("RGBA")
        canvas = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        canvas.alpha_composite(r, (round(off_x), round(off_y)))
        canvas.save(os.path.join(stage, f"{pose}_{i}.png"))
    return len(cuts), scale, [tuple(int(v) for v in b) for b in boxes]

def process_union(job, frames, start, count, scale, base_px=8,
                  margin_frac=0.05, margin_min=6):
    """Compact-canvas fit (added 2026-12-10, BATCH5) — the alternative to
    process()'s legacy median fit, which framed every pose from the median
    bbox and hard-cropped outlier frames (fall poses lost hands/glasses/
    hats at the canvas edge).

    Differences vs process():
    * canvas = UNION of all selected frames' alpha bboxes (thr>100),
      scaled by an explicit `scale`, plus ~margin_frac margins on
      left/right/top — every frame lands fully inside the canvas;
    * `scale` is supplied by the caller so all poses of one character
      share ONE scale (refit_compact.py anchors it to the character's
      idle: S = installed idle char height / idle source median height),
      instead of each pose stretching to fill its own canvas;
    * the union's bottom edge sits exactly `base_px` above the canvas
      bottom for every pose, so the ground baseline / landing point does
      not jump between poses;
    * the JOBS canvas size (cw, ch) is NOT used (kept in JOBS only as the
      legacy-fit record). Segment choice (start/count/stride) is the
      caller's, identical to process().
    Returns (n, scale, boxes, (W, H)). Driven end-to-end by
    refit_compact.py (cached cuts + per-character anchored scales);
    process() above remains the untouched legacy fit.
    """
    _, pose, _, _, _, _ = JOBS[job][:6]
    stride, largest_only = job_ext(job)
    sel = frames[start:start + count:stride]
    cuts = []
    for f in sel:
        im = Image.open(f)
        al = clean_alpha(alpha_of(im), largest_only)
        rgb = decontaminate(im, al)
        rgba = rgb.convert("RGBA"); rgba.putalpha(al)
        cuts.append(rgba)
    boxes = []
    for c in cuts:
        bb = c.getchannel("A").point(lambda v: 255 if v > 100 else 0).getbbox()
        boxes.append(bb)
    ux0 = min(b[0] for b in boxes); uy0 = min(b[1] for b in boxes)
    ux1 = max(b[2] for b in boxes); uy1 = max(b[3] for b in boxes)
    uw, uh = ux1 - ux0, uy1 - uy0
    mx = max(margin_min, round(uw * scale * margin_frac))
    mt = max(margin_min, round(uh * scale * margin_frac))
    W = int(np.ceil(uw * scale)) + 2 * mx
    H = int(np.ceil(uh * scale)) + mt + base_px
    off_x = mx - ux0 * scale
    off_y = (H - base_px) - uy1 * scale
    stage = os.path.join(WORK, "stage")
    os.makedirs(stage, exist_ok=True)
    for old in os.listdir(stage):
        if old.startswith(pose + "_"):
            os.remove(os.path.join(stage, old))
    for i, c in enumerate(cuts):
        nw, nh = round(c.width * scale), round(c.height * scale)
        r = c.convert("RGBa").resize((nw, nh), Image.LANCZOS).convert("RGBA")
        canvas = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        canvas.alpha_composite(r, (round(off_x), round(off_y)))
        canvas.save(os.path.join(stage, f"{pose}_{i}.png"))
    return len(cuts), scale, [tuple(int(v) for v in b) for b in boxes], (W, H)

def main():
    only = sys.argv[1:] or list(JOBS)
    report = {}
    for job in only:
        import glob as g
        video = sorted(g.glob(os.path.join(VID, JOBS[job][0])))[0]
        frames = extract(job, video)
        bboxes, thumbs = analyze(job, frames)
        score, start, count = pick_window(job, bboxes, thumbs)
        n, scale, boxes = process(job, frames, start, count)
        report[job] = dict(start_frame=start, start_s=round(start / FPS, 2),
                           cels=n, scale=round(scale, 3), score=round(float(score), 4),
                           bbox_first=boxes[0], bbox_last=boxes[-1])
        print(job, report[job], flush=True)
    with open(os.path.join(WORK, "segments.json"), "w") as fh:
        json.dump(report, fh, indent=1)

if __name__ == "__main__":
    main()
