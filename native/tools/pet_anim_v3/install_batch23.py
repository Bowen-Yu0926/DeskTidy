#!/usr/bin/env python3
"""Install batch2/3 staged cels into native/assets/pets.

- enter poses (new): hoodie_enter / voyage_enter / xianjian_enter
- pet reactions replace the old "play" packs outright (play pose is being
  removed in the code-removal stage; the new pose is named "pet").
Run after build_frames.py has staged the jobs. Verifies counts via the
loader's flat-prefix rule (numbered cels only, numeric order).
"""
import glob, os, sys

STAGE = "/home/hatch/petv3_work/stage"
ASSETS = "/home/hatch/workspace/DeskTidy/native/assets/pets"

POSES = ["hoodie_enter", "voyage_enter", "xianjian_enter",
         "hoodie_pet", "voyage_pet", "xianjian_pet"]
REPLACED = {"hoodie_pet": "hoodie_play", "voyage_pet": "voyage_play",
            "xianjian_pet": "xianjian_play"}


def numbered(pose, folder):
    out = []
    for f in glob.glob(os.path.join(folder, pose + "_*.png")):
        tail = os.path.basename(f)[len(pose) + 1:-4]
        if tail.isdigit():
            out.append((int(tail), f))
    return sorted(out)


def main():
    for pose in POSES:
        staged = numbered(pose, STAGE)
        if not staged:
            print(f"SKIP {pose}: nothing staged")
            continue
        old_pose = REPLACED.get(pose, pose)
        for _, f in numbered(old_pose, ASSETS):
            os.remove(f)
        base = os.path.join(ASSETS, old_pose + ".png")
        if old_pose != pose and os.path.exists(base):
            os.remove(base)
        for i, (_, f) in enumerate(staged):
            dst = os.path.join(ASSETS, f"{pose}_{i}.png")
            with open(f, "rb") as src, open(dst, "wb") as out:
                out.write(src.read())
        got = numbered(pose, ASSETS)
        print(f"{pose}: installed {len(got)} cels "
              f"(loader count check: {'OK' if len(got) == len(staged) else 'MISMATCH'})")


if __name__ == "__main__":
    sys.exit(main())
