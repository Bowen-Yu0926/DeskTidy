#!/usr/bin/env python3
"""OBSOLETE — do not run. xianjian_sleep was handed to a separate task
(2026-12-10: shadow / trash readability / sleep length rework), which
finalizes sleep/enter/trash including their compact fit. Kept only as a
record of the recovery approach.

Exact segment recovery for xianjian_sleep only.

The generic recovery in refit_compact.py correlates bg-distance bbox
patterns, which fails for this video: its background is an outdoor scene
(sky / tree trunk / leaf ground), so corner-color distance is meaningless.
Here we compute the true alpha bbox series (u2net + clean_alpha, the same
boxes the original fit used) for all frames and score every candidate
start with the original median-fit prediction against the installed cels.
"""
import json, os, sys

sys.path.insert(0, "/home/hatch/petv3_work")
sys.path.insert(0, "/home/hatch/workspace/DeskTidy/native/tools/pet_anim_v3")
import refit_compact as rc
import build_frames as bf
import numpy as np
from PIL import Image

JOB = "xianjian_sleep"
N = rc.RECOVER[JOB]


def main():
    cache_path = os.path.join(rc.WORK, "recovery_bboxes.json")
    data = {}
    if os.path.exists(cache_path):
        data = json.load(open(cache_path))
    if JOB not in data:
        frames = rc.frames_of(JOB)
        boxes = []
        for i, f in enumerate(frames):
            im = Image.open(f)
            bb = rc.alpha_box(bf.clean_alpha(rc.alpha_of(im), False))
            boxes.append(list(bb) if bb else None)
            if i % 30 == 0:
                print(JOB, i, "/", len(frames), flush=True)
        data[JOB] = boxes
        json.dump(data, open(cache_path, "w"))
    src = data[JOB]
    _, pose, (cw, ch), _, _, _ = bf.JOBS[JOB][:6]
    inst = rc.installed_boxes(pose)
    assert len(inst) == N
    scored = []
    for s in range(0, len(src) - N + 1):
        seg = src[s:s + N]
        if any(b is None for b in seg):
            continue
        med = np.median(np.array(seg, float), axis=0)
        bw, bh = med[2] - med[0], med[3] - med[1]
        scale = min(cw * 0.97 / bw, ch * 0.97 / bh)
        ox = cw / 2 - (med[0] + bw / 2) * scale
        oy = (ch - 3) - med[3] * scale
        err = 0.0
        for b, ib in zip(seg, inst):
            pred = (b[0] * scale + ox, b[1] * scale + oy,
                    b[2] * scale + ox, b[3] * scale + oy)
            err += sum(abs(p - q) for p, q in zip(pred, ib))
        scored.append((err / (N * 4), s))
    scored.sort()
    print("top candidates:", [(round(e, 2), s) for e, s in scored[:5]])
    best_err, best_s = scored[0]
    rec_path = os.path.join(rc.WORK, "segments_recovered.json")
    rec = json.load(open(rec_path))
    rec[JOB] = dict(start_frame=best_s, cels=N,
                    match_err_px=round(best_err, 2),
                    method="exact-alpha-scoring (bg-pattern failed: outdoor scene)")
    json.dump(rec, open(rec_path, "w"), indent=1)
    print("updated segments_recovered.json:", rec[JOB])
    # drop the wrong cuts built from start=0 so the next cuts run rebuilds
    import shutil
    d = os.path.join(rc.CUTS, JOB)
    if os.path.isdir(d):
        shutil.rmtree(d)
        print("cleared wrong cuts:", d)


if __name__ == "__main__":
    main()
