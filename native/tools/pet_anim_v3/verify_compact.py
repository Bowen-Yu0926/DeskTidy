#!/usr/bin/env python3
"""Verify compact-canvas packs in native/assets/pets after install.

Per pose: cel count (loader flat-prefix rule), canvas size, alpha-bbox
edge touches at thr>100 (solid) for L/R/T (bottom reported separately —
the ground baseline sits BASE_PX above the bottom by design), worst
margins per side, and the character's median cel height + its share of
the canvas height (cross-pose size-consistency check).
"""
import glob, os
import numpy as np
from PIL import Image

ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"
# xianjian_sleep / xianjian_enter / xianjian_trash excluded: finalized by
# a separate task.
POSES = ["hoodie_idle", "hoodie_wait", "hoodie_enter", "hoodie_pet",
         "hoodie_hold", "hoodie_fall", "hoodie_trash",
         "voyage_idle", "voyage_wait", "voyage_enter", "voyage_pet",
         "voyage_hold", "voyage_fall", "voyage_trash",
         "xianjian_idle", "xianjian_pet",
         "xianjian_hold", "xianjian_fall"]


def numbered(pose):
    out = []
    for f in glob.glob(os.path.join(ASSETS, pose + "_*.png")):
        tail = os.path.basename(f)[len(pose) + 1:-4]
        if tail.isdigit():
            out.append((int(tail), f))
    return sorted(out)


def main():
    print(f"{'pose':16} {'cels':>4} {'canvas':>10} {'L':>2} {'R':>2} {'T':>2} "
          f"{'minL':>4} {'minR':>4} {'minT':>4} {'minB':>4} {'charH':>6} {'charH/H':>7}")
    bad = 0
    for pose in POSES:
        files = numbered(pose)
        nL = nR = nT = 0
        minL = minR = minT = minB = 10 ** 9
        hs = []
        W = H = None
        for _, f in files:
            im = Image.open(f)
            W, H = im.size
            a = np.asarray(im.getchannel("A"))
            ys, xs = np.nonzero(a > 100)
            if len(xs) == 0:
                continue
            x0, y0, x1, y1 = xs.min(), ys.min(), xs.max() + 1, ys.max() + 1
            nL += x0 == 0
            nR += x1 == W
            nT += y0 == 0
            minL = min(minL, int(x0))
            minR = min(minR, int(W - x1))
            minT = min(minT, int(y0))
            minB = min(minB, int(H - y1))
            hs.append(y1 - y0)
        med_h = float(np.median(hs)) if hs else 0.0
        if nL or nR or nT:
            bad += 1
        print(f"{pose:16} {len(files):>4} {str(W) + 'x' + str(H):>10} "
              f"{nL:>2} {nR:>2} {nT:>2} {minL:>4} {minR:>4} {minT:>4} "
              f"{minB:>4} {med_h:>6.0f} {med_h / H:>7.2f}")
    print("poses with L/R/T touches:", bad)


if __name__ == "__main__":
    main()
