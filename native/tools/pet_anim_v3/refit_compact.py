#!/usr/bin/env python3
"""Compact-canvas refit for pet_anim_v3 (2026-12-10).

Rebuilds every v3 pose pack with:
  * ONE scale per character, anchored on idle: S_char = (median cel height
    of the currently installed idle pack) / (median source bbox height of
    the idle segment) — i.e. idle's on-canvas character size is preserved
    exactly and every other pose inherits the same source->canvas scale,
    so relative character sizes match the source videos.
  * Canvas = whole-segment UNION alpha bbox * S_char + margins
    (left/right/top ~5% of content, min 6px; bottom = BASE_PX for every
    pose, so the ground baseline sits the same distance above the canvas
    bottom in all poses and the union's lowest point lands exactly on it).
  * Same videos, same segments, same cel counts/strides as the original
    installs (pinned from segments.json / WAIT_REDO.md; batch-1 segments
    whose records were overwritten are recovered by bbox matching).

Subcommands: bboxes -> recover -> cuts -> fit.  Run with the venv python
that has onnxruntime.  Cuts are cached under WORK/refit_cuts so the fit
step can be re-run without repeating u2net inference.
"""
import glob as g
import json, math, os, sys

sys.path.insert(0, "/home/hatch/petv3_work")
sys.path.insert(0, "/home/hatch/workspace/DeskTidy/native/tools/pet_anim_v3")
import build_frames as bf
import u2net_lib
from u2net_lib import alpha_of
from PIL import Image
import numpy as np

# u2net_lib's default session asks onnxruntime for 4 intra-op threads,
# which thrashes on this 1.5-CPU cell (~17s/frame). A tuned 2-thread
# session measures ~2.7s/inference. Pre-seed the module's cached session.
def _tuned_session():
    import onnxruntime as ort
    so = ort.SessionOptions()
    so.intra_op_num_threads = 2
    so.inter_op_num_threads = 1
    return ort.InferenceSession(u2net_lib.MODEL, sess_options=so,
                                providers=["CPUExecutionProvider"])

u2net_lib._session = _tuned_session()

WORK = bf.WORK
CUTS = os.path.join(WORK, "refit_cuts")

# job -> (start_frame, cels) pinned from segments.json (batch 2/3/4) and
# WAIT_REDO.md (hoodie_wait_v2 supersedes the old hoodie_wait job).
PINNED = {
    "hoodie_waitin": (48, 26), "xianjian_sleepin": (48, 30),
    "voyage_waitin": (60, 24),
    "hoodie_pet": (70, 48), "voyage_pet": (18, 48), "xianjian_pet": (14, 48),
    "hoodie_hold": (44, 36), "voyage_hold": (30, 36), "xianjian_hold": (52, 36),
    # voyage_fall: BATCH6 rebuilt it to 96 cels (start 10, drop
    # [11,12,13,19,20,21], extension raw 70-111) — the (10, 96) pin is a
    # count guard only; do NOT refit it from a plain (start, cels) slice,
    # see fix_batch6.py and BATCH6.md.
    "hoodie_fall": (16, 66), "voyage_fall": (10, 96), "xianjian_fall": (20, 56),
    "hoodie_trash": (30, 47), "voyage_trash": (10, 42),
    "xianjian_trash": (16, 43),
    # hoodie_wait_v2: BATCH7 trimmed the 5 near-still head cels off the
    # (60, 36) pack -> effective start 65, 31 cels.
    "hoodie_wait_v2": (65, 31),
    # voyage_wait: BATCH7 rebuilt from source frames 46-69 (24 cels);
    # supersedes the old RECOVER entry (start 14, 40 cels).
    "voyage_wait": (46, 24),
}
# Batch-1 jobs whose segment records were overwritten; recovered by matching.
RECOVER = {"hoodie_idle": 30, "voyage_idle": 30, "xianjian_idle": 30,
           "xianjian_sleep": 40}
CHAR_OF = {}
for _c in ("hoodie", "voyage", "xianjian"):
    for _j in list(PINNED) + list(RECOVER):
        if _j.startswith(_c):
            CHAR_OF[_j] = _c

BASE_PX = 8          # ground baseline: union bottom sits this far above canvas bottom, all poses
MARGIN_FRAC = 0.05   # L/R/T margins as a fraction of content size
MARGIN_MIN = 6


def video_of(job):
    return sorted(g.glob(os.path.join(bf.VID, bf.JOBS[job][0])))[0]


def frames_of(job):
    return bf.extract(job, video_of(job))


def alpha_box(rgba_alpha_img):
    return rgba_alpha_img.point(lambda v: 255 if v > 100 else 0).getbbox()


def make_cut(frame_path, largest_only):
    im = Image.open(frame_path)
    al = bf.clean_alpha(alpha_of(im), largest_only)
    rgb = bf.decontaminate(im, al)
    rgba = rgb.convert("RGBA")
    rgba.putalpha(al)
    return rgba


# ---------------------------------------------------------------- bboxes
def cmd_bboxes():
    """Fast segment recovery for batch-1 jobs (no u2net needed):
    correlate the installed cels' bbox *pattern* (de-meaned w/h/center
    series) against the cheap bg-distance bbox series of every source
    frame, then verify the winning start with exact alpha bboxes on a
    sample of frames (old median-fit prediction vs installed, <=3px)."""
    result = {}
    for job, n in RECOVER.items():
        _, pose, (cw, ch), _, _, _ = bf.JOBS[job][:6]
        frames = frames_of(job)
        bg = [bf.bg_dist_bbox(f) for f in frames]
        inst = installed_boxes(pose)
        assert len(inst) == n, (job, len(inst), n)
        inst_a = np.array(inst, float)
        inst_pat = np.stack([
            inst_a[:, 2] - inst_a[:, 0],
            inst_a[:, 3] - inst_a[:, 1],
            (inst_a[:, 0] + inst_a[:, 2]) / 2,
            (inst_a[:, 1] + inst_a[:, 3]) / 2], axis=1)
        inst_pat -= inst_pat.mean(axis=0)
        scored = []
        for s in range(0, len(bg) - n + 1):
            seg = bg[s:s + n]
            if sum(b is None for b in seg) > n // 5:
                continue
            seg_a = np.array([b if b else [np.nan] * 4 for b in seg], float)
            med = np.nanmedian(seg_a, axis=0)
            for i in range(n):
                if seg[i] is None:
                    seg_a[i] = med
            pat = np.stack([
                seg_a[:, 2] - seg_a[:, 0],
                seg_a[:, 3] - seg_a[:, 1],
                (seg_a[:, 0] + seg_a[:, 2]) / 2,
                (seg_a[:, 1] + seg_a[:, 3]) / 2], axis=1)
            pat -= pat.mean(axis=0)
            # source px -> canvas px is a uniform scale; de-meaned pattern
            # error is minimized over that scale in closed form per axis
            err = 0.0
            for ax in range(4):
                denom = float((pat[:, ax] ** 2).sum())
                k = float((pat[:, ax] * inst_pat[:, ax]).sum() / denom) \
                    if denom > 0 else 0.0
                err += float(np.abs(pat[:, ax] * k - inst_pat[:, ax]).mean())
            scored.append((err, s))
        scored.sort()
        best_err, best_s = scored[0]
        # exact verification on 8 sampled frames of the winning segment
        seg = []
        for k in range(n):
            im = Image.open(frames[best_s + k])
            seg.append(alpha_box(bf.clean_alpha(alpha_of(im), False)))
        med = np.median(np.array(seg, float), axis=0)
        bw, bh = med[2] - med[0], med[3] - med[1]
        scale = min(cw * 0.97 / bw, ch * 0.97 / bh)
        ox = cw / 2 - (med[0] + bw / 2) * scale
        oy = (ch - 3) - med[3] * scale
        errs = []
        for k in range(0, n, max(1, n // 8))[:8]:
            b, ib = seg[k], inst[k]
            pred = (b[0] * scale + ox, b[1] * scale + oy,
                    b[2] * scale + ox, b[3] * scale + oy)
            errs.append(sum(abs(p - q) for p, q in zip(pred, ib)) / 4)
        result[job] = dict(start_frame=best_s, cels=n,
                           pattern_err=round(best_err, 2),
                           runner_up=[(round(e, 2), s) for e, s in scored[1:3]],
                           verify_err_px=round(float(np.mean(errs)), 2))
        print(job, result[job], flush=True)
    json.dump(result, open(os.path.join(WORK, "segments_recovered.json"), "w"),
              indent=1)


# ---------------------------------------------------------------- recover
def installed_boxes(pose):
    assets = "/home/hatch/workspace/DeskTidy/native/assets/pets"
    files = []
    for f in g.glob(os.path.join(assets, pose + "_*.png")):
        tail = os.path.basename(f)[len(pose) + 1:-4]
        if tail.isdigit():
            files.append((int(tail), f))
    boxes = []
    for _, f in sorted(files):
        bb = Image.open(f).getchannel("A").point(
            lambda v: 255 if v > 100 else 0).getbbox()
        boxes.append(list(bb) if bb else None)
    return boxes


def cmd_recover():
    print("recovery is integrated into the bboxes step (segments_recovered.json)")


# ---------------------------------------------------------------- cuts
def all_segments():
    segs = {j: dict(start_frame=s, cels=c) for j, (s, c) in PINNED.items()}
    rec_path = os.path.join(WORK, "segments_recovered.json")
    if os.path.exists(rec_path):
        for j, v in json.load(open(rec_path)).items():
            segs[j] = dict(start_frame=v["start_frame"], cels=v["cels"])
    return segs


def cmd_cuts():
    segs = all_segments()
    meta = {}
    for job, seg in segs.items():
        stride, largest_only = bf.job_ext(job)
        frames = frames_of(job)
        d = os.path.join(CUTS, job)
        os.makedirs(d, exist_ok=True)
        boxes = []
        for k in range(seg["cels"]):
            idx = seg["start_frame"] + k * stride
            cache = os.path.join(d, f"c_{k:03d}.png")
            if os.path.exists(cache):
                cut = Image.open(cache)
            else:
                cut = make_cut(frames[idx], largest_only)
                cut.save(cache)
            bb = alpha_box(cut.getchannel("A"))
            boxes.append(list(bb) if bb else None)
            if k % 20 == 0:
                print(job, k, "/", seg["cels"], flush=True)
        meta[job] = boxes
        print("done", job, seg["cels"], flush=True)
    json.dump(meta, open(os.path.join(WORK, "refit_cut_boxes.json"), "w"))


# ---------------------------------------------------------------- fit
def char_scales(cut_boxes):
    """S_char from idle: installed idle median cel height / source median."""
    assets = "/home/hatch/workspace/DeskTidy/native/assets/pets"
    scales = {}
    for char in ("hoodie", "voyage", "xianjian"):
        job = f"{char}_idle"
        src_boxes = [b for b in cut_boxes[job] if b]
        mh_src = float(np.median([b[3] - b[1] for b in src_boxes]))
        inst = installed_boxes(f"{char}_idle")
        mh_old = float(np.median([b[3] - b[1] for b in inst if b]))
        scales[char] = mh_old / mh_src
        print(f"{char}: S={scales[char]:.4f} (idle src median h {mh_src:.0f} "
              f"-> canvas {mh_old:.0f})", flush=True)
    return scales


# Jobs owned by a separate follow-up task (xianjian sleep/enter/trash are
# being reworked for shadow/readability/length issues and will get their
# final compact fit there). Never fit or install them from this script.
EXCLUDE_JOBS = {"xianjian_sleep", "xianjian_sleepin", "xianjian_trash"}


def cmd_fit():
    cut_boxes = json.load(open(os.path.join(WORK, "refit_cut_boxes.json")))
    segs = {j: s for j, s in all_segments().items() if j not in EXCLUDE_JOBS}
    scales = char_scales(cut_boxes)
    stage = os.path.join(WORK, "stage")
    os.makedirs(stage, exist_ok=True)
    report = {}
    for job, seg in segs.items():
        _, pose, (ocw, och), _, _, _ = bf.JOBS[job][:6]
        S = scales[CHAR_OF[job]]
        boxes = cut_boxes[job]
        U = (min(b[0] for b in boxes if b), min(b[1] for b in boxes if b),
             max(b[2] for b in boxes if b), max(b[3] for b in boxes if b))
        uw, uh = U[2] - U[0], U[3] - U[1]
        mx = max(MARGIN_MIN, round(MARGIN_FRAC * uw * S))
        mt = max(MARGIN_MIN, round(MARGIN_FRAC * uh * S))
        W = math.ceil(uw * S) + 2 * mx
        H = math.ceil(uh * S) + mt + BASE_PX
        off_x = mx - U[0] * S
        off_y = (H - BASE_PX) - U[3] * S
        for old in os.listdir(stage):
            if old.startswith(pose + "_"):
                os.remove(os.path.join(stage, old))
        med_h = float(np.median([b[3] - b[1] for b in boxes if b])) * S
        for k in range(seg["cels"]):
            cut = Image.open(os.path.join(CUTS, job, f"c_{k:03d}.png"))
            nw, nh = round(cut.width * S), round(cut.height * S)
            r = cut.convert("RGBa").resize((nw, nh), Image.LANCZOS).convert("RGBA")
            canvas = Image.new("RGBA", (W, H), (0, 0, 0, 0))
            canvas.alpha_composite(r, (round(off_x), round(off_y)))
            canvas.save(os.path.join(stage, f"{pose}_{k}.png"))
        report[job] = dict(pose=pose, cels=seg["cels"], scale=round(S, 4),
                           canvas_old=[ocw, och], canvas_new=[W, H],
                           union=list(U), char_med_h=round(med_h, 1))
        print(job, report[job], flush=True)
    json.dump(report, open(os.path.join(WORK, "segments_compact.json"), "w"),
              indent=1)


if __name__ == "__main__":
    {"bboxes": cmd_bboxes, "recover": cmd_recover,
     "cuts": cmd_cuts, "fit": cmd_fit}[sys.argv[1]]()
