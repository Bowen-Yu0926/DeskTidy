#!/usr/bin/env python3
"""BATCH7 fixes (2026-12-10) for the issues confirmed by the BATCH7 audit.

Subcommands:
  vw_fit      Rebuild voyage_wait from a motion-rich segment (source frames
              46..69: hand-down -> look -> step-in reach/grab) with the
              compact fit (S_voyage, union + margins, baseline 8px), stage
              to ~/petv3_work/batch7/stage and verify (near-dup steps,
              edge touch). Does NOT install.
  vw_install  Install the staged voyage_wait cels into assets.
  hw_trim     hoodie_wait: drop the ~5 near-still head cels (installed
              0..4) and renumber; loop start lands on the smile build-up.
  trash_props hoodie_trash cel>=37 baked paper-plane removal;
              voyage_trash cel>=41 baked paper-ball removal.
  vt39        voyage_trash cel 39 hat-brim rainbow stain repair from
              cel 38/40 (best-shift aligned backfill).
  xj_bottom   xianjian_enter seated cels: bottom-band near-black env
              residue cleanup (gourd protected by HSV gate);
              xianjian_sleep cel 20 small black speck under the robe hem.

Run with ~/petv3_work/venv/bin/python (onnxruntime needed for u2net cuts).
"""
import glob as g
import json, math, os, sys

sys.path.insert(0, "/home/hatch/petv3_work")
sys.path.insert(0, "/home/hatch/workspace/DeskTidy/native/tools/pet_anim_v3")
import numpy as np
from PIL import Image

WORK = "/home/hatch/petv3_work"
B7 = os.path.join(WORK, "batch7")
ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"
os.makedirs(B7, exist_ok=True)


def _tuned():
    import u2net_lib, onnxruntime as ort
    so = ort.SessionOptions()
    so.intra_op_num_threads = 2
    so.inter_op_num_threads = 1
    u2net_lib._session = ort.InferenceSession(
        u2net_lib.MODEL, sess_options=so, providers=["CPUExecutionProvider"])


def numbered(pose, folder):
    out = []
    for f in g.glob(os.path.join(folder, pose + "_*.png")):
        tail = os.path.basename(f)[len(pose) + 1:-4]
        if tail.isdigit():
            out.append((int(tail), f))
    return sorted(out)


def alpha_box(im, thr=100):
    return im.getchannel("A").point(lambda v: 255 if v > thr else 0).getbbox()


# ---------------------------------------------------------------- vw_fit
VW_START, VW_COUNT, VW_S = 46, 24, 0.3893
BASE_PX, MARGIN_FRAC, MARGIN_MIN = 8, 0.05, 6


def cmd_vw_fit():
    _tuned()
    import build_frames as bf
    import refit_compact as rc
    video = sorted(g.glob(os.path.join(bf.VID, bf.JOBS["voyage_wait"][0])))[0]
    frames = bf.extract("voyage_wait", video)
    cache_dir = os.path.join(B7, "voyage_wait_cuts")
    os.makedirs(cache_dir, exist_ok=True)
    old_cache = os.path.join(WORK, "refit_cuts", "voyage_wait")
    cuts, boxes = [], []
    for k in range(VW_COUNT):
        idx = VW_START + k
        cp = os.path.join(cache_dir, f"c_{k:03d}.png")
        if os.path.exists(cp):
            cut = Image.open(cp)
        elif 14 <= idx <= 53 and os.path.exists(
                os.path.join(old_cache, f"c_{idx - 14:03d}.png")):
            cut = Image.open(os.path.join(old_cache, f"c_{idx - 14:03d}.png"))
            cut.save(cp)
        else:
            cut = rc.make_cut(frames[idx], False)
            cut.save(cp)
            print("new cut for source frame", idx, flush=True)
        cuts.append(cut)
        boxes.append(alpha_box(cut))
    U = (min(b[0] for b in boxes), min(b[1] for b in boxes),
         max(b[2] for b in boxes), max(b[3] for b in boxes))
    uw, uh = U[2] - U[0], U[3] - U[1]
    mx = max(MARGIN_MIN, round(MARGIN_FRAC * uw * VW_S))
    mt = max(MARGIN_MIN, round(MARGIN_FRAC * uh * VW_S))
    W = math.ceil(uw * VW_S) + 2 * mx
    H = math.ceil(uh * VW_S) + mt + BASE_PX
    off_x = mx - U[0] * VW_S
    off_y = (H - BASE_PX) - U[3] * VW_S
    stage = os.path.join(B7, "stage")
    os.makedirs(stage, exist_ok=True)
    for old in os.listdir(stage):
        if old.startswith("voyage_wait_"):
            os.remove(os.path.join(stage, old))
    med_h = float(np.median([b[3] - b[1] for b in boxes])) * VW_S
    for k, cut in enumerate(cuts):
        nw, nh = round(cut.width * VW_S), round(cut.height * VW_S)
        r = cut.convert("RGBa").resize((nw, nh), Image.LANCZOS).convert("RGBA")
        canvas = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        canvas.alpha_composite(r, (round(off_x), round(off_y)))
        canvas.save(os.path.join(stage, f"voyage_wait_{k}.png"))
    meta = dict(start_frame=VW_START, cels=VW_COUNT, scale=VW_S,
                canvas=[W, H], union=list(U), char_med_h=round(med_h, 1))
    json.dump(meta, open(os.path.join(B7, "voyage_wait_meta.json"), "w"),
              indent=1)
    print("voyage_wait staged:", meta, flush=True)
    verify_pose(stage, "voyage_wait")


def thumb_of(path):
    im = Image.open(path).convert("RGBA")
    bg = Image.new("RGBA", im.size, (40, 40, 40, 255))
    bg.alpha_composite(im)
    return np.asarray(bg.convert("L").resize((84, 168))).astype(np.float32)


def verify_pose(folder, pose):
    fs = numbered(pose, folder)
    th = [thumb_of(f) for _, f in fs]
    d = [float(np.abs(th[i] - th[i - 1]).mean()) for i in range(1, len(fs))]
    nd = sum(1 for x in d if x < 1.0)
    print(f"{pose}: {len(fs)} cels, near-dup steps {nd}/{len(d)} "
          f"(thr 1.0, audit metric)")
    print("  diffs:", " ".join(f"{x:.1f}" for x in d))
    for thr in (10, 100):
        touch = 0
        minm = [999] * 4
        for _, f in fs:
            im = Image.open(f)
            bb = alpha_box(im, thr)
            m = [bb[0], bb[1], im.width - bb[2], im.height - bb[3]]
            minm = [min(a, b) for a, b in zip(minm, m)]
            if min(m[:3]) <= 0:
                touch += 1
        print(f"  alpha>{thr}: L/R/T-touching cels {touch}, "
              f"min margins L{minm[0]} T{minm[1]} R{minm[2]} B{minm[3]}")


def cmd_vw_install():
    stage = os.path.join(B7, "stage")
    staged = numbered("voyage_wait", stage)
    assert staged, "nothing staged"
    for _, f in numbered("voyage_wait", ASSETS):
        os.remove(f)
    for i, (_, f) in enumerate(staged):
        with open(f, "rb") as src, open(
                os.path.join(ASSETS, f"voyage_wait_{i}.png"), "wb") as out:
            out.write(src.read())
    got = numbered("voyage_wait", ASSETS)
    print(f"voyage_wait: installed {len(got)} cels, "
          f"canvas {Image.open(got[0][1]).size}")
    verify_pose(ASSETS, "voyage_wait")


# ---------------------------------------------------------------- hw_trim
HW_DROP = 5  # installed cels 0..4 (source 60..64): near-still head


def cmd_hw_trim():
    fs = numbered("hoodie_wait", ASSETS)
    assert len(fs) == 36, len(fs)
    keep = fs[HW_DROP:]
    tmp = []
    for j, (_, f) in enumerate(keep):
        t = os.path.join(B7, f"hw_{j:02d}.png")
        with open(f, "rb") as src, open(t, "wb") as out:
            out.write(src.read())
        tmp.append(t)
    for _, f in fs:
        os.remove(f)
    for j, t in enumerate(tmp):
        os.replace(t, os.path.join(ASSETS, f"hoodie_wait_{j}.png"))
    got = numbered("hoodie_wait", ASSETS)
    print(f"hoodie_wait: {len(fs)} -> {len(got)} cels after head trim")
    verify_pose(ASSETS, "hoodie_wait")


# ------------------------------------------------------- pixel repairs
import shutil
from collections import deque


def backup(name):
    d = os.path.join(B7, "backup")
    os.makedirs(d, exist_ok=True)
    dst = os.path.join(d, name)
    if not os.path.exists(dst):
        shutil.copy(os.path.join(ASSETS, name), dst)


def label(mask):
    lab = np.zeros(mask.shape, np.int32)
    cur = 0
    info = {}
    H, W = mask.shape
    for y in range(H):
        for x in range(W):
            if mask[y, x] and lab[y, x] == 0:
                cur += 1
                q = deque([(y, x)])
                lab[y, x] = cur
                cnt = 0
                ymin, ymax, xmin, xmax = H, 0, W, 0
                while q:
                    cy, cx = q.popleft()
                    cnt += 1
                    ymin = min(ymin, cy); ymax = max(ymax, cy)
                    xmin = min(xmin, cx); xmax = max(xmax, cx)
                    for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                        ny, nx = cy + dy, cx + dx
                        if 0 <= ny < H and 0 <= nx < W and mask[ny, nx] \
                                and lab[ny, nx] == 0:
                            lab[ny, nx] = cur
                            q.append((ny, nx))
                info[cur] = (cnt, ymin, ymax, xmin, xmax)
    return lab, info


def dilate(mask, r):
    out = mask.copy()
    for _ in range(r):
        m = out.copy()
        m[1:, :] |= out[:-1, :]; m[:-1, :] |= out[1:, :]
        m[:, 1:] |= out[:, :-1]; m[:, :-1] |= out[:, 1:]
        out = m
    return out


def erode(mask, r):
    out = mask.copy()
    for _ in range(r):
        m = out.copy()
        m[1:, :] &= out[:-1, :]; m[:-1, :] &= out[1:, :]
        m[:, 1:] &= out[:, :-1]; m[:, :-1] &= out[:, 1:]
        out = m
    return out


def hsv_of(arr):
    """arr: int32 RGBA. Returns H(deg), S(0..1), V(0..255) float arrays."""
    rgb = arr[:, :, :3].astype(np.float32) / 255.0
    mx = rgb.max(axis=2); mn = rgb.min(axis=2)
    df = mx - mn
    S = np.where(mx > 0, df / np.maximum(mx, 1e-6), 0)
    H = np.zeros_like(mx)
    idx = (mx == rgb[:, :, 0]) & (df > 0)
    H[idx] = (60 * ((rgb[:, :, 1] - rgb[:, :, 2])[idx] / df[idx]) + 360) % 360
    idx = (mx == rgb[:, :, 1]) & (df > 0)
    H[idx] = 60 * ((rgb[:, :, 2] - rgb[:, :, 0])[idx] / df[idx]) + 120
    idx = (mx == rgb[:, :, 2]) & (df > 0)
    H[idx] = 60 * ((rgb[:, :, 0] - rgb[:, :, 1])[idx] / df[idx]) + 240
    return H, S, mx * 255.0


def gourd_protect(arr):
    """Dilated mask of the wine gourd (orange-brown, S~0.52) + its bbox."""
    H, S, V = hsv_of(arr)
    gm = (arr[:, :, 3] > 80) & (H >= 12) & (H <= 48) & (S > 0.28) & (V > 65)
    gm[:, :arr.shape[1] // 2] = False  # gourd lives in the right half
    lab, info = label(gm)
    if not info:
        return gm
    big = max(info, key=lambda c: info[c][0])
    keep = lab == big
    _, ymin, ymax, xmin, xmax = info[big]
    keep[ymin:ymax + 1, xmin:xmax + 1] = True  # bbox interior (the 酒 strokes)
    return dilate(keep, 5)


def cmd_xj_bottom():
    total = {}
    for k in range(18, 30):
        name = f"xianjian_enter_{k}.png"
        backup(name)
        im = Image.open(os.path.join(ASSETS, name)).convert("RGBA")
        arr = np.asarray(im).astype(np.int32)
        Hh, Ww = arr.shape[:2]
        _, _, V = hsv_of(arr)
        prot = gourd_protect(arr)
        alpha = arr[:, :, 3]
        cand = (alpha > 60) & (V < 85) & ~prot
        zone = np.zeros_like(cand)
        zr = np.zeros_like(cand); zr[312:, 198:] = True       # right streak
        zone |= zr & cand
        if k >= 20:
            zh = np.zeros_like(cand); zh[352:, :200] = True   # hem fringe
            interior = erode(alpha > 100, 7)
            zone |= zh & cand & ~interior
        else:
            zs = np.zeros_like(cand); zs[380:, :70] = True    # splatter L of boot
            zone |= zs & cand
        n = int(zone.sum())
        arr[zone, 3] = 0
        Image.fromarray(arr.astype(np.uint8), "RGBA").save(
            os.path.join(ASSETS, name))
        total[k] = n
        print(f"enter cel {k}: removed {n} px")
    # sleep cel 20 speck: small near-black components in the bottom band
    name = "xianjian_sleep_20.png"
    backup(name)
    im = Image.open(os.path.join(ASSETS, name)).convert("RGBA")
    arr = np.asarray(im).astype(np.int32)
    Hh, Ww = arr.shape[:2]
    _, _, V = hsv_of(arr)
    prot = gourd_protect(arr)
    band = np.zeros_like(V, bool); band[int(Hh * 0.80):, :] = True
    cand = band & (arr[:, :, 3] > 60) & (V < 85) & ~prot
    lab, info = label(cand)
    removed = 0
    main = np.zeros_like(cand)
    # main silhouette mass: alpha component that owns the cel (largest)
    alab, ainfo = label(arr[:, :, 3] > 100)
    big = max(ainfo, key=lambda c: ainfo[c][0])
    for c, (cnt, ymin, ymax, xmin, xmax) in info.items():
        # a speck = near-black cluster NOT 4-connected to the main mass
        touch = dilate(lab == c, 1) & (alab == big) & ~cand
        if cnt <= 400 and not touch.any():
            arr[lab == c, 3] = 0
            removed += cnt
            print(f"sleep20: removed speck comp {c} area {cnt} "
                  f"at x{xmin}-{xmax} y{ymin}-{ymax}")
    Image.fromarray(arr.astype(np.uint8), "RGBA").save(
        os.path.join(ASSETS, name))
    print("sleep20 total removed:", removed)


def best_shift(ref, tgt, zone, mask_out):
    """Integer shift of ref minimizing RGB diff vs tgt inside zone minus mask."""
    best = (1e18, 0, 0)
    Hz, Wz = zone.shape
    for dy in range(-3, 4):
        for dx in range(-3, 4):
            r = np.roll(np.roll(ref, dy, axis=0), dx, axis=1)
            d = np.abs(r[:, :, :3].astype(np.int32) -
                       tgt[:, :, :3].astype(np.int32)).sum(axis=2)
            m = zone & ~mask_out & (ref[:, :, 3] > 100) & (tgt[:, :, 3] > 100)
            v = d[m].mean() if m.any() else 1e18
            if v < best[0]:
                best = (v, dy, dx)
    return best[1], best[2]


def cmd_vt39():
    name = "voyage_trash_39.png"
    backup(name)
    t = np.asarray(Image.open(os.path.join(ASSETS, name)).convert("RGBA")).astype(np.int32)
    d38 = np.asarray(Image.open(os.path.join(ASSETS, "voyage_trash_38.png")).convert("RGBA")).astype(np.int32)
    d40 = np.asarray(Image.open(os.path.join(ASSETS, "voyage_trash_40.png")).convert("RGBA")).astype(np.int32)
    Hh, Ww = t.shape[:2]
    zone = np.zeros((Hh, Ww), bool); zone[70:185, 0:85] = True
    # stain: iridescent patch — blue/purple cast where straw should be tan:
    # B unusually close to/above R, or hue pushed magenta (R and B both >> G)
    R, G, B = t[:, :, 0], t[:, :, 1], t[:, :, 2]
    stain = zone & (t[:, :, 3] > 100) & ((B > R - 12) | ((R - G > 28) & (B - G > 18)))
    dy, dx = best_shift(d38, t, zone, stain)
    donor = np.roll(np.roll(d38, dy, axis=0), dx, axis=1)
    print(f"vt39: stain px {int(stain.sum())}, donor38 shift dy={dy} dx={dx}")
    soft = dilate(stain, 1) & ~stain
    t[stain, :3] = donor[stain, :3]
    t[soft, :3] = ((t[soft, :3].astype(np.int32) +
                    donor[soft, :3].astype(np.int32)) // 2)
    Image.fromarray(t.astype(np.uint8), "RGBA").save(os.path.join(ASSETS, name))
    print("vt39 done")


def cmd_trash_props():
    # hoodie_trash: verify cels >= 37 carry no baked plane (production's
    # largest-only filter already dropped it once it left his hand);
    # report only, nothing to clean if the check passes.
    for k in range(37, 47):
        im = Image.open(os.path.join(ASSETS, f"hoodie_trash_{k}.png"))
        arr = np.asarray(im).astype(np.int32)
        # plane gray: low saturation, mid-high value, right of his hand zone
        R, G, B = arr[:, :, 0], arr[:, :, 1], arr[:, :, 2]
        sat = arr[:, :, :3].max(axis=2) - arr[:, :, :3].min(axis=2)
        m = (arr[:, :, 3] > 100) & (sat < 42) & (R > 165) & (R < 245)
        m[:, :150] = False; m[200:, :] = False; m[:110, :] = False
        print(f"hoodie_trash cel {k}: plane-like px in launch zone: {int(m.sum())}")
    # voyage_trash cel 41: motion-blurred ball right of her face/hand.
    name = "voyage_trash_41.png"
    backup(name)
    t = np.asarray(Image.open(os.path.join(ASSETS, name)).convert("RGBA")).astype(np.int32)
    d40 = np.asarray(Image.open(os.path.join(ASSETS, "voyage_trash_40.png")).convert("RGBA")).astype(np.int32)
    Hh, Ww = t.shape[:2]
    zone = np.zeros((Hh, Ww), bool); zone[110:180, 190:288] = True
    R, G, B = t[:, :, 0], t[:, :, 1], t[:, :, 2]
    sat = t[:, :, :3].max(axis=2) - t[:, :, :3].min(axis=2)
    blob = zone & (t[:, :, 3] > 15) & (B >= R - 6) & (sat < 75) & (R > 80)
    dy, dx = best_shift(d40, t, zone, blob)
    donor = np.roll(np.roll(d40, dy, axis=0), dx, axis=1)
    print(f"vt41: blob px {int(blob.sum())}, donor40 shift dy={dy} dx={dx}")
    out_bg = blob & (donor[:, :, 3] < 30)
    over = blob & (donor[:, :, 3] >= 30)
    t[out_bg, 3] = 0
    t[over, :4] = donor[over, :4]
    print(f"vt41: cleared {int(out_bg.sum())} px, backfilled {int(over.sum())} px")
    Image.fromarray(t.astype(np.uint8), "RGBA").save(os.path.join(ASSETS, name))


if __name__ == "__main__":
    {"vw_fit": cmd_vw_fit, "vw_install": cmd_vw_install,
     "hw_trim": cmd_hw_trim, "xj_bottom": cmd_xj_bottom,
     "vt39": cmd_vt39, "trash_props": cmd_trash_props}[sys.argv[1]]()
