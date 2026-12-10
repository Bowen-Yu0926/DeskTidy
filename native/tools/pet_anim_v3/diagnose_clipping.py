#!/usr/bin/env python3
"""Diagnose edge clipping in installed pet cels (native/assets/pets).

For every v3 pose pack, compute each cel's alpha bbox (threshold >100,
same as build_frames' fit) and count cels whose bbox touches the canvas
left / right / top edge. Bottom touches are reported separately: the
ground baseline sits at the canvas bottom by design, so bottom contact
alone is not clipping. Also records the worst (smallest) margin per side
and flags plateaus (many cels sharing the exact same edge coordinate =
content hard-clipped at extraction, not just close to the edge).
"""
import glob, os, re
from collections import Counter
import numpy as np
from PIL import Image

ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"
CHARS = ["hoodie", "voyage", "xianjian"]
POSES = ["fall", "hold", "trash", "enter", "idle", "pet", "wait", "sleep"]


def numbered(pose):
    out = []
    for f in glob.glob(os.path.join(ASSETS, pose + "_*.png")):
        tail = os.path.basename(f)[len(pose) + 1:-4]
        if tail.isdigit():
            out.append((int(tail), f))
    return sorted(out)


def bbox_of(path, thr=100):
    a = np.asarray(Image.open(path).getchannel("A"))
    ys, xs = np.nonzero(a > thr)
    if len(xs) == 0:
        return None, a.shape[1], a.shape[0]
    return (int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1), \
        a.shape[1], a.shape[0]


def main():
    print(f"{'pose':16} {'cels':>4} {'canvas':>9} {'L':>3} {'R':>3} {'T':>3} "
          f"{'B*':>3} {'minL':>4} {'minR':>4} {'minT':>4}  plateau(R/L/T)")
    for char in CHARS:
        for pose in POSES:
            files = numbered(f"{char}_{pose}")
            if not files:
                continue
            nL = nR = nT = nB = 0
            minL = minR = minT = 10 ** 9
            edgeR, edgeL, edgeT = Counter(), Counter(), Counter()
            W = H = None
            for _, f in files:
                bb, W, H = bbox_of(f)
                if bb is None:
                    continue
                x0, y0, x1, y1 = bb
                if x0 == 0:
                    nL += 1
                if x1 == W:
                    nR += 1
                if y0 == 0:
                    nT += 1
                if y1 == H:
                    nB += 1
                minL = min(minL, x0)
                minR = min(minR, W - x1)
                minT = min(minT, y0)
                edgeR[x1] += 1
                edgeL[x0] += 1
                edgeT[y0] += 1
            n = len(files)
            plat = []
            for name, cnt, edge in (("R", edgeR, W), ("L", edgeL, 0), ("T", edgeT, 0)):
                v, c = cnt.most_common(1)[0]
                if v == edge and c >= max(5, n // 3):
                    plat.append(f"{name}@{v}x{c}")
            print(f"{char + '_' + pose:16} {n:>4} {str(W) + 'x' + str(H):>9} "
                  f"{nL:>3} {nR:>3} {nT:>3} {nB:>3} {minL:>4} {minR:>4} {minT:>4}"
                  f"  {' '.join(plat)}")
    print("B* = bottom touches (ground baseline, counted separately)")


if __name__ == "__main__":
    main()
