#!/usr/bin/env python3
"""Batch 6 fixes (2026-12-10, user real-machine feedback round 2).

Subcommands:
  glasses  - hoodie_fall: u2net lost much of the hand-held glasses in
             cels 17-23 (they render faint/vanish -> visible flicker).
             Restore the glasses alpha from the raw video frames (where
             they are solid black) into the cached cuts, then refit +
             reinstall hoodie_fall with the unchanged compact spec.
  voyage   - voyage_fall: rebuild the pack with a re-picked segment
             (drop the two still no-hat beats, append the designed
             get-up / pick-up / toss / catch / hat-on / thumbs-up
             recovery from later in the same source video).
  xianjian - xianjian_enter (+ sleep scan): remove the environment
             remnant (tree stump + ground litter) that env_remove v8
             left attached to the silhouette in the ground band.

Run with ~/petv3_work/venv/bin/python. Work dir: ~/petv3_work/batch6.
"""
import glob as g
import json, math, os, sys

sys.path.insert(0, "/home/hatch/petv3_work")
sys.path.insert(0, "/home/hatch/workspace/DeskTidy/native/tools/pet_anim_v3")
import numpy as np
from PIL import Image
from scipy import ndimage

WORK = "/home/hatch/petv3_work"
B6 = os.path.join(WORK, "batch6")
ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"
os.makedirs(B6, exist_ok=True)


# ---------------------------------------------------------------- glasses
def cmd_glasses():
    import refit_compact as rc
    job = "hoodie_fall"
    start = rc.PINNED[job][0]  # 16
    frames = rc.frames_of(job)
    cutdir = os.path.join(rc.CUTS, job)
    backup = os.path.join(B6, "glasses_backup")
    os.makedirs(backup, exist_ok=True)
    # idempotency: if a previous run patched the cuts, restore originals first
    for bf in g.glob(os.path.join(backup, "c_*.png")):
        name = os.path.basename(bf)
        with open(bf, "rb") as s, open(os.path.join(cutdir, name), "wb") as d:
            d.write(s.read())
    patched = []
    for i in range(14, 28):
        cpath = os.path.join(cutdir, f"c_{i:03d}.png")
        cut = Image.open(cpath).convert("RGBA")
        raw = np.asarray(Image.open(frames[start + i]).convert("RGB")).astype(int)
        ca = np.asarray(cut).astype(int)
        V = raw.max(axis=2)
        dark = V < 115
        cand = dark & (ca[:, :, 3] < 200)
        lab, n = ndimage.label(cand)
        keep = np.zeros_like(dark)
        if n:
            sizes = ndimage.sum(cand, lab, range(1, n + 1))
            cents = ndimage.center_of_mass(cand, lab, range(1, n + 1))
            for j in range(n):
                cy, cx = cents[j]
                if sizes[j] >= 120 and cx > 430 and 380 <= cy <= 900:
                    keep |= lab == j + 1
        if not keep.any():
            print(f"cel {i}: no lost-glasses component, untouched")
            continue
        # restore: solid core where raw is dark; anti-aliased band V<170
        out = ca.copy()
        core = keep & dark
        out[core, :3] = raw[core]
        out[core, 3] = 255
        band = ndimage.binary_dilation(keep, iterations=5) & (V < 170) & (ca[:, :, 3] < 255)
        tgt = np.clip(((170 - V) / 55.0 * 255), 0, 255).astype(int)
        stronger = band & (tgt > ca[:, :, 3])
        out[stronger, :3] = raw[stronger]
        out[stronger, 3] = tgt[stronger]
        if not os.path.exists(os.path.join(backup, f"c_{i:03d}.png")):
            cut.save(os.path.join(backup, f"c_{i:03d}.png"))
        Image.fromarray(out.astype(np.uint8), "RGBA").save(cpath)
        patched.append((i, int(keep.sum())))
        print(f"cel {i}: restored glasses component {int(keep.sum())} px")
    print("patched cels:", patched)

    # refit hoodie_fall only, exactly like refit_compact.cmd_fit
    cut_boxes = json.load(open(os.path.join(WORK, "refit_cut_boxes.json")))
    boxes = []
    for k in range(rc.PINNED[job][1]):
        c = Image.open(os.path.join(cutdir, f"c_{k:03d}.png"))
        boxes.append(rc.alpha_box(c.getchannel("A")))
    cut_boxes[job] = boxes
    json.dump(cut_boxes, open(os.path.join(WORK, "refit_cut_boxes.json"), "w"), indent=1)
    seg = json.load(open(os.path.join(WORK, "segments_compact.json")))["hoodie_fall"]
    # Use the RECORDED scale of the installed pack family (0.3672). Do NOT
    # re-derive via char_scales(): it anchors on the currently installed
    # idle, which after the BATCH5 install reads 366 (not the original
    # 365), yielding 0.3682 and a mismatched canvas.
    S = seg["scale"]
    U = (min(b[0] for b in boxes if b), min(b[1] for b in boxes if b),
         max(b[2] for b in boxes if b), max(b[3] for b in boxes if b))
    assert list(U) == seg["union"], f"union changed {U} vs {seg['union']}"
    uw, uh = U[2] - U[0], U[3] - U[1]
    mx = max(rc.MARGIN_MIN, round(rc.MARGIN_FRAC * uw * S))
    mt = max(rc.MARGIN_MIN, round(rc.MARGIN_FRAC * uh * S))
    W = math.ceil(uw * S) + 2 * mx
    H = math.ceil(uh * S) + mt + rc.BASE_PX
    assert (W, H) == tuple(seg["canvas_new"]), f"canvas changed {(W, H)}"
    off_x = mx - U[0] * S
    off_y = (H - rc.BASE_PX) - U[3] * S
    stage = os.path.join(WORK, "stage")
    os.makedirs(stage, exist_ok=True)
    for old in os.listdir(stage):
        if old.startswith("hoodie_fall_"):
            os.remove(os.path.join(stage, old))
    for k in range(rc.PINNED[job][1]):
        cut = Image.open(os.path.join(cutdir, f"c_{k:03d}.png"))
        nw, nh = round(cut.width * S), round(cut.height * S)
        r = cut.convert("RGBa").resize((nw, nh), Image.LANCZOS).convert("RGBA")
        canvas = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        canvas.alpha_composite(r, (round(off_x), round(off_y)))
        canvas.save(os.path.join(stage, f"hoodie_fall_{k}.png"))
    print(f"staged hoodie_fall: canvas {(W, H)} S={S} union {U}")


# ---------------------------------------------------------------- voyage
VOYAGE_DROPS = {11, 12, 13, 19, 20, 21}   # still no-hat beats in the tumble
VOYAGE_EXT = (70, 111)                    # raw frame idx range (inclusive):
                                          # get up, hat in hand, toss,
                                          # catch, hat on, thumbs-up lead-in

def cmd_voyage():
    import refit_compact as rc
    job = "voyage_fall"
    start, old_cels = rc.PINNED[job]  # (10, 60)
    cutdir = os.path.join(rc.CUTS, job)
    backup = os.path.join(B6, "voyage_fall_cuts_backup")
    if not os.path.exists(backup):
        os.makedirs(backup)
        for k in range(old_cels):
            src = os.path.join(cutdir, f"c_{k:03d}.png")
            with open(src, "rb") as s, open(os.path.join(backup, f"c_{k:03d}.png"), "wb") as d:
                d.write(s.read())
    cuts = []
    for k in range(old_cels):
        if k in VOYAGE_DROPS:
            continue
        cuts.append(Image.open(os.path.join(backup, f"c_{k:03d}.png")))
    frames = rc.frames_of(job)
    for fi in range(VOYAGE_EXT[0], VOYAGE_EXT[1] + 1):
        cuts.append(rc.make_cut(frames[fi], False))
    print(f"new cel count: {len(cuts)} (kept {old_cels - len(VOYAGE_DROPS)} + ext {VOYAGE_EXT[1] - VOYAGE_EXT[0] + 1})")
    for k, c in enumerate(cuts):
        c.save(os.path.join(cutdir, f"c_{k:03d}.png"))
    for old in g.glob(os.path.join(cutdir, "c_*.png")):
        idx = int(os.path.basename(old).split("_")[-1][:-4])
        if idx >= len(cuts):
            os.remove(old)
    _voyage_fit(rc)


def _voyage_fit(rc):
    job = "voyage_fall"
    cutdir = os.path.join(rc.CUTS, job)
    cuts = [Image.open(f) for f in sorted(g.glob(os.path.join(cutdir, "c_*.png")))]
    cut_boxes = json.load(open(os.path.join(WORK, "refit_cut_boxes.json")))
    boxes = [rc.alpha_box(c.getchannel("A")) for c in cuts]
    cut_boxes[job] = boxes
    json.dump(cut_boxes, open(os.path.join(WORK, "refit_cut_boxes.json"), "w"), indent=1)
    segp = os.path.join(WORK, "segments_compact.json")
    seg_all = json.load(open(segp))
    seg = seg_all["voyage_fall"]
    S = seg["scale"]  # recorded family scale 0.3893 (see glasses note)
    U = (min(b[0] for b in boxes if b), min(b[1] for b in boxes if b),
         max(b[2] for b in boxes if b), max(b[3] for b in boxes if b))
    uw, uh = U[2] - U[0], U[3] - U[1]
    mx = max(rc.MARGIN_MIN, round(rc.MARGIN_FRAC * uw * S))
    mt = max(rc.MARGIN_MIN, round(rc.MARGIN_FRAC * uh * S))
    W = math.ceil(uw * S) + 2 * mx
    H = math.ceil(uh * S) + mt + rc.BASE_PX
    off_x = mx - U[0] * S
    off_y = (H - rc.BASE_PX) - U[3] * S
    stage = os.path.join(WORK, "stage")
    os.makedirs(stage, exist_ok=True)
    for old in os.listdir(stage):
        if old.startswith("voyage_fall_"):
            os.remove(os.path.join(stage, old))
    for k, cut in enumerate(cuts):
        nw, nh = round(cut.width * S), round(cut.height * S)
        r = cut.convert("RGBa").resize((nw, nh), Image.LANCZOS).convert("RGBA")
        canvas = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        canvas.alpha_composite(r, (round(off_x), round(off_y)))
        canvas.save(os.path.join(stage, f"voyage_fall_{k}.png"))
    med_h = float(np.median([b[3] - b[1] for b in boxes if b])) * S
    seg_all["voyage_fall"] = dict(pose="voyage_fall", cels=len(cuts), scale=seg["scale"],
                                  canvas_old=seg["canvas_old"], canvas_new=[W, H],
                                  union=list(U), char_med_h=round(med_h, 1))
    json.dump(seg_all, open(segp, "w"), indent=1)
    print(f"staged voyage_fall: cels={len(cuts)} canvas {(W, H)} S={S} union {U}")


def cmd_voyagehat():
    """Restore the airborne hat in the toss frames (new cels 71-78):
    u2net dropped the spinning hat (beige on beige) although it is
    clearly present in the raw frames. Restore from raw by bg distance,
    restricted to components detached from the body."""
    import refit_compact as rc
    job = "voyage_fall"
    cutdir = os.path.join(rc.CUTS, job)
    frames = rc.frames_of(job)
    backup = os.path.join(B6, "voyage_ext_backup")
    os.makedirs(backup, exist_ok=True)
    # idempotency: restore pre-patch cuts first
    for bf in g.glob(os.path.join(backup, "c_*.png")):
        name = os.path.basename(bf)
        with open(bf, "rb") as s, open(os.path.join(cutdir, name), "wb") as d:
            d.write(s.read())
    for k in range(54, 96):
        cpath = os.path.join(cutdir, f"c_{k:03d}.png")
        cut = Image.open(cpath).convert("RGBA")
        raw_im = Image.open(frames[k + 16]).convert("RGB")
        raw = np.asarray(raw_im).astype(int)
        ca = np.asarray(cut).astype(int)
        h, w = raw.shape[:2]
        corners = np.concatenate([
            raw[:8, :8].reshape(-1, 3), raw[:8, -8:].reshape(-1, 3),
            raw[-8:, :8].reshape(-1, 3), raw[-8:, -8:].reshape(-1, 3)])
        bg = np.median(corners, axis=0)
        dist = np.abs(raw - bg).sum(axis=2)
        body_near = ndimage.binary_dilation(ca[:, :, 3] > 100, iterations=6)
        cand = (dist > 60) & (ca[:, :, 3] < 128) & (~body_near)
        lab, n = ndimage.label(cand)
        keep = np.zeros_like(cand)
        if n:
            sizes = ndimage.sum(cand, lab, range(1, n + 1))
            spread = raw.max(axis=2) - raw.min(axis=2)
            for j in range(n):
                if sizes[j] < 800:
                    continue
                # Reject the soft GROUND SHADOW (broad, near-neutral gray:
                # channel spread ~10) — the straw hat is saturated tan
                # (spread ~80). Only hat-like components are restored.
                if spread[lab == j + 1].mean() > 25:
                    keep |= lab == j + 1
        if not keep.any():
            print(f"cel {k}: no missing detached chunk")
            continue
        if not os.path.exists(os.path.join(backup, f"c_{k:03d}.png")):
            cut.save(os.path.join(backup, f"c_{k:03d}.png"))
        out = ca.copy()
        core = keep & (dist > 110)
        out[core, :3] = raw[core]
        out[core, 3] = 255
        band = keep & (dist <= 110)
        tgt = np.clip(((dist - 60) / 50.0 * 255), 0, 255).astype(int)
        stronger = band & (tgt > ca[:, :, 3])
        out[stronger, :3] = raw[stronger]
        out[stronger, 3] = tgt[stronger]
        Image.fromarray(out.astype(np.uint8), "RGBA").save(cpath)
        print(f"cel {k}: restored detached chunk {int(keep.sum())} px")
    _voyage_fit(rc)


# ---------------------------------------------------------------- xianjian
def _xj_cleaned_cuts(pose):
    """Reproduce stage_c's env-removed cuts for enter / sleep."""
    sys.path.insert(0, os.path.join(WORK, "xj_fix"))
    import env_remove as er
    if pose == "enter":
        src = sorted(g.glob(os.path.join(WORK, "refit_cuts", "xianjian_sleepin", "c_*.png")))
        kind = "enter"
    else:
        src = sorted(g.glob(os.path.join(WORK, "xj_fix", "sleep_cuts", "c_*.png")))
        kind = "sleep"
    out = []
    for f in src:
        cleaned, _info = er.remove_env(Image.open(f), kind)
        out.append(cleaned)
    return out


def _dark_clusters(ca):
    """Label dark (V<135, alpha>60) clusters; yield dicts with stats."""
    r, gg, b, a = ca[:, :, 0], ca[:, :, 1], ca[:, :, 2], ca[:, :, 3]
    V = np.maximum(np.maximum(r, gg), b)
    dark = (V < 135) & (a > 60)
    lab, n = ndimage.label(dark)
    res = []
    for j in range(1, n + 1):
        m = lab == j
        sz = int(m.sum())
        if sz < 60:
            continue
        ys, xs = np.nonzero(m)
        px = ca[m][:, :3].astype(float)
        mx = px.max(axis=1); mn = px.min(axis=1)
        res.append(dict(id=j, size=sz, x0=int(xs.min()), x1=int(xs.max()),
                        y0=int(ys.min()), y1=int(ys.max()),
                        meanV=float(mx.mean()),
                        meanS=float(((mx - mn) / np.maximum(mx, 1)).mean()),
                        mask=m))
    return res


def cmd_xjscan():
    for pose in ["enter", "sleep"]:
        cuts = _xj_cleaned_cuts(pose)
        print(f"===== {pose}: dark clusters (size>=400 or detached edge) =====")
        for i, c in enumerate(cuts):
            ca = np.asarray(c.convert("RGBA")).astype(int)
            for cl in _dark_clusters(ca):
                if cl["size"] >= 400:
                    print(f" {pose} f{i}: sz{cl['size']} x[{cl['x0']},{cl['x1']}] "
                          f"y[{cl['y0']},{cl['y1']}] V{cl['meanV']:.0f} S{cl['meanS']:.2f}")


def _erase_with_fringe(ca, erase_mask):
    """Zero alpha on erase_mask plus its faint dark fringe (<=3px out)."""
    if not erase_mask.any():
        return ca
    out = ca.copy()
    out[erase_mask, 3] = 0
    V = ca[:, :, :3].max(axis=2)
    fringe_zone = ndimage.binary_dilation(erase_mask, iterations=3)
    fringe = fringe_zone & (~erase_mask) & (ca[:, :, 3] > 0) & (ca[:, :, 3] < 170) & (V < 160)
    out[fringe, 3] = 0
    return out


def cmd_xianjian():
    sys.path.insert(0, os.path.join(WORK, "xj_fix"))
    import stage_c as sc

    # ---- enter: ground litter / splatter dark clusters (rule E) ----
    cuts = _xj_cleaned_cuts("enter")
    outdir = os.path.join(B6, "enter_cuts_clean")
    os.makedirs(outdir, exist_ok=True)
    cleaned = []
    for i, c in enumerate(cuts):
        ca = np.asarray(c.convert("RGBA")).astype(int)
        kill = np.zeros(ca.shape[:2], dtype=bool)
        for cl in _dark_clusters(ca):
            if (cl["x1"] <= 235 and cl["y0"] >= 1040 and cl["meanV"] <= 95
                    and cl["meanS"] <= 0.13 and cl["size"] >= 100):
                kill |= cl["mask"]
        ca2 = _erase_with_fringe(ca, kill)
        im = Image.fromarray(ca2.astype(np.uint8), "RGBA")
        im.save(os.path.join(outdir, f"c_{i:03d}.png"))
        cleaned.append(im)
        if kill.any():
            print(f"enter f{i}: erased {int(kill.sum())} px")
    info_e = sc.fit("xianjian_enter", cleaned)
    print("enter fit:", info_e)

    # ---- sleep: detached specks left of the figure + region rule ----
    cuts = _xj_cleaned_cuts("sleep")
    outdir = os.path.join(B6, "sleep_cuts_clean")
    os.makedirs(outdir, exist_ok=True)
    cleaned = []
    for i, c in enumerate(cuts):
        ca = np.asarray(c.convert("RGBA")).astype(int)
        a = ca[:, :, 3]
        lab, n = ndimage.label(a > 60)
        kill = np.zeros(ca.shape[:2], dtype=bool)
        if n > 1:
            sizes = ndimage.sum(a > 60, lab, range(1, n + 1))
            main = int(np.argmax(sizes)) + 1
            for j in range(1, n + 1):
                if j == main or not (150 <= sizes[j - 1] <= 4000):
                    continue
                ys, xs = np.nonzero(lab == j)
                if xs.max() < 300:  # detached speck left of the figure
                    kill |= lab == j
        # region rule: dark matter in the left mid band not on the main body
        V = ca[:, :, :3].max(axis=2)
        region = np.zeros(ca.shape[:2], dtype=bool)
        region[660:840, 140:270] = True
        kill |= region & (V < 170) & (lab != (int(np.argmax(
            ndimage.sum(a > 60, lab, range(1, n + 1)))) + 1 if n else 0))
        ca2 = _erase_with_fringe(ca, kill)
        im = Image.fromarray(ca2.astype(np.uint8), "RGBA")
        im.save(os.path.join(outdir, f"c_{i:03d}.png"))
        cleaned.append(im)
        if kill.any():
            print(f"sleep f{i}: erased {int(kill.sum())} px")
    info_s = sc.fit("xianjian_sleep", cleaned)
    print("sleep fit:", info_s)

    # ---- post-fit speck cleanup on staged enter frames: any tiny
    # detached island (<60 px at alpha>30) in the bottom-left region is
    # litter fringe; nothing legitimate lives there detached. ----
    import stage_d as sd
    for _, f in sd.numbered("xianjian_enter", sd.STAGE):
        im = Image.open(f).convert("RGBA")
        arr = np.asarray(im).copy()
        a = arr[:, :, 3]
        lab, n = ndimage.label(a > 30)
        if n <= 1:
            continue
        sizes = ndimage.sum(a > 30, lab, range(1, n + 1))
        main = int(np.argmax(sizes)) + 1
        killed = 0
        for j in range(1, n + 1):
            if j == main or sizes[j - 1] >= 60:
                continue
            ys, xs = np.nonzero(lab == j)
            if xs.max() < 100 and ys.min() > 330:
                arr[lab == j, 3] = 0
                killed += int(sizes[j - 1])
        if killed:
            Image.fromarray(arr, "RGBA").save(f)
            print(f"stage speck cleanup {os.path.basename(f)}: {killed} px")

    # ---- install enter + sleep only (stage_d.install logic) ----
    for pose in ["xianjian_enter", "xianjian_sleep"]:
        staged = sd.numbered(pose, sd.STAGE)
        assert staged, pose
        for _, f in sd.numbered(pose, sd.ASSETS):
            os.remove(f)
        for k, (_, f) in enumerate(staged):
            dst = os.path.join(sd.ASSETS, f"{pose}_{k}.png")
            with open(f, "rb") as s, open(dst, "wb") as d:
                d.write(s.read())
        base = os.path.join(sd.ASSETS, pose + ".png")
        if os.path.exists(base):
            with open(staged[0][1], "rb") as s, open(base, "wb") as d:
                d.write(s.read())
        got = sd.numbered(pose, sd.ASSETS)
        print(f"{pose}: installed {len(got)} cels, canvas "
              f"{Image.open(got[0][1]).size}")


if __name__ == "__main__":
    {"glasses": cmd_glasses, "voyage": cmd_voyage,
     "voyagehat": cmd_voyagehat, "xjscan": cmd_xjscan,
     "xianjian": cmd_xianjian}[sys.argv[1]]()
