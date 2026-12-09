#!/usr/bin/env python3
"""Install batch4 staged cels (hold/fall/trash x3) into native/assets/pets.

Each pose replaces the same-named old pack outright. The base
<pose>.png fallback is refreshed with the new first cel (same convention
as batch 1's idle). Verifies counts via the loader's flat-prefix rule
(numbered cels only, numeric order).
"""
import glob, os, sys

STAGE = "/home/hatch/petv3_work/stage"
ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"

POSES = ["hoodie_hold", "voyage_hold", "xianjian_hold",
         "hoodie_fall", "voyage_fall", "xianjian_fall",
         "hoodie_trash", "voyage_trash", "xianjian_trash"]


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
        with open(staged[0][1], "rb") as src, \
                open(os.path.join(ASSETS, pose + ".png"), "wb") as out:
            out.write(src.read())
        got = numbered(pose, ASSETS)
        print(f"{pose}: installed {len(got)} cels "
              f"(loader count check: {'OK' if len(got) == len(staged) else 'MISMATCH'})")


if __name__ == "__main__":
    sys.exit(main())
