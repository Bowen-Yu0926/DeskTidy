#!/usr/bin/env python3
"""Install compact-canvas refit cels (refit_compact.py fit output) into
native/assets/pets for all 21 v3 poses.

Each pose pack is replaced outright. The base <pose>.png fallback is
refreshed with the new first cel ONLY where a base file already exists
(idle/hold/fall/trash convention); poses without one stay without.
Verifies counts via the loader's flat-prefix rule (numbered cels only).
"""
import glob, os, sys

STAGE = "/home/hatch/petv3_work/stage"
ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"

# xianjian_sleep / xianjian_enter / xianjian_trash are excluded on purpose:
# a separate task finalizes those three poses (incl. their compact fit).
POSES = ["hoodie_idle", "hoodie_wait", "hoodie_enter", "hoodie_pet",
         "hoodie_hold", "hoodie_fall", "hoodie_trash",
         "voyage_idle", "voyage_wait", "voyage_enter", "voyage_pet",
         "voyage_hold", "voyage_fall", "voyage_trash",
         "xianjian_idle", "xianjian_pet",
         "xianjian_hold", "xianjian_fall"]


def numbered(pose, folder):
    out = []
    for f in glob.glob(os.path.join(folder, pose + "_*.png")):
        tail = os.path.basename(f)[len(pose) + 1:-4]
        if tail.isdigit():
            out.append((int(tail), f))
    return sorted(out)


def main():
    only = sys.argv[1:] or POSES
    for pose in only:
        staged = numbered(pose, STAGE)
        if not staged:
            print(f"SKIP {pose}: nothing staged")
            continue
        for _, f in numbered(pose, ASSETS):
            os.remove(f)
        for i, (_, f) in enumerate(staged):
            dst = os.path.join(ASSETS, f"{pose}_{i}.png")
            with open(f, "rb") as src, open(dst, "wb") as out:
                out.write(src.read())
        base = os.path.join(ASSETS, pose + ".png")
        if os.path.exists(base):
            with open(staged[0][1], "rb") as src, open(base, "wb") as out:
                out.write(src.read())
        got = numbered(pose, ASSETS)
        from PIL import Image
        size = Image.open(got[0][1]).size if got else None
        print(f"{pose}: installed {len(got)} cels, canvas {size} "
              f"(loader count check: {'OK' if len(got) == len(staged) else 'MISMATCH'})")


if __name__ == "__main__":
    sys.exit(main())
