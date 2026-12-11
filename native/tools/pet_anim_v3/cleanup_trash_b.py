#!/usr/bin/env python3
"""B-class trash-pack frame cleanup (2026-12-11 audit).

Erases small generation artefacts from trash cels and removes
jiaojiao's duplicate cel40 (renumbering 41..46 -> 40..45, 46 cels).
Originals are backed up to trash_b_backup_20261211/ next to this
script (with a README) before anything is touched; restore by copying
them back over native/assets/pets/ and renaming jiaojiao 40..45 back
to 41..46 plus the backed-up cel40.

Operations (coordinates are source-canvas px, audit + connected-
component verified):
  mech_trash_36        white motion-smear left of the torso: pixels
                       with min(RGB)>140 and low saturation inside
                       x115..180,y140..195 (component bbox measured
                       x124..171,y148..185), dilated 1px, cleared.
  philosopher 36,37    right-edge sleeve/arm fragments: x>225 cleared.
  philosopher 44,45,46 right-side fragments: x>212 cleared.
  xianjian 13/34/36    small detached fragments, boxes
                       (224,201)-(242,216) / (12,170)-(24,178) /
                       (67,193)-(89,209) cleared.
  blackcat_trash_24    grey scrap at the foot: largest light-grey
                       component (lum>65, sat<70) in x160..250,
                       y340..403, dilated 1px, cleared.
  jiaojiao_trash_40    near-duplicate of cel39 (ball still in hand);
                       deleted, 41..46 renumbered to 40..45 so the
                       2.40s launch anchor lands on the hand-open cel.

Cleared pixels are set to RGBA(0,0,0,0) so bicubic downscale cannot
bleed their colour. Afterwards a loader simulation (flat
{char}_{pose}_{N}.png scan + numeric sort, mirroring
PetWindow::LoadPosePacks/FrameIndexFromName) re-checks frame counts
and index contiguity for every character/pose.
"""
import os
import re
import shutil
import sys
from collections import deque

import numpy as np
from PIL import Image

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PETS = os.path.join(ROOT, "assets", "pets")
BACKUP = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                      "trash_b_backup_20261211")

TOUCHED = [
    "mech_trash_36.png",
    "philosopher_trash_36.png", "philosopher_trash_37.png",
    "philosopher_trash_44.png", "philosopher_trash_45.png",
    "philosopher_trash_46.png",
    "xianjian_trash_13.png", "xianjian_trash_34.png",
    "xianjian_trash_36.png",
    "blackcat_trash_24.png",
] + [f"jiaojiao_trash_{i}.png" for i in range(40, 47)]


def load(name):
    return np.asarray(Image.open(os.path.join(PETS, name)).convert("RGBA")).copy()


def save(name, arr):
    Image.fromarray(arr, "RGBA").save(os.path.join(PETS, name))


def dilate(mask):
    out = mask.copy()
    out[1:, :] |= mask[:-1, :]
    out[:-1, :] |= mask[1:, :]
    out[:, 1:] |= mask[:, :-1]
    out[:, :-1] |= mask[:, 1:]
    return out


def clear_mask(arr, mask, label):
    n = int((mask & (arr[:, :, 3] > 0)).sum())
    arr[mask] = 0
    print(f"  {label}: cleared {n} px")
    return n


def largest_component(mask):
    h, w = mask.shape
    seen = np.zeros_like(mask)
    best = []
    for y in range(h):
        for x in range(w):
            if mask[y, x] and not seen[y, x]:
                q = deque([(y, x)])
                seen[y, x] = True
                pts = []
                while q:
                    cy, cx = q.popleft()
                    pts.append((cy, cx))
                    for dy in (-1, 0, 1):
                        for dx in (-1, 0, 1):
                            ny, nx = cy + dy, cx + dx
                            if (0 <= ny < h and 0 <= nx < w
                                    and mask[ny, nx] and not seen[ny, nx]):
                                seen[ny, nx] = True
                                q.append((ny, nx))
                if len(pts) > len(best):
                    best = pts
    out = np.zeros_like(mask)
    for y, x in best:
        out[y, x] = True
    return out


def backup():
    os.makedirs(BACKUP, exist_ok=True)
    for name in TOUCHED:
        src = os.path.join(PETS, name)
        dst = os.path.join(BACKUP, name)
        if os.path.exists(src) and not os.path.exists(dst):
            shutil.copy2(src, dst)
    readme = os.path.join(BACKUP, "README.md")
    if not os.path.exists(readme):
        with open(readme, "w", encoding="utf-8") as f:
            f.write(
                "# Trash B-class cleanup backup (2026-12-11)\n\n"
                "Originals of every PNG touched by "
                "`../cleanup_trash_b.py`, copied before modification.\n"
                "Restore: copy these files back over "
                "`native/assets/pets/`; for jiaojiao first rename the "
                "current `jiaojiao_trash_40..45.png` back to "
                "`41..46`, then copy the backed-up "
                "`jiaojiao_trash_40.png` in.\n")
    print(f"backup: {BACKUP}")


def main():
    backup()

    # mech cel36 white smear (connected component, not the audit box:
    # measured component is x124..171,y148..185).
    arr = load("mech_trash_36.png").astype(int)
    sub = arr[140:196, 115:181]
    mn = sub[:, :, :3].min(axis=2)
    mx = sub[:, :, :3].max(axis=2)
    mask = np.zeros(arr.shape[:2], bool)
    mask[140:196, 115:181] = (mn > 140) & (mx - mn < 50) & (sub[:, :, 3] > 30)
    arr = arr.astype(np.uint8)
    clear_mask(arr, dilate(mask), "mech_trash_36 white smear")
    save("mech_trash_36.png", arr)

    # philosopher right-edge fragments.
    for cel, x0 in [(36, 225), (37, 225), (44, 212), (45, 212), (46, 212)]:
        name = f"philosopher_trash_{cel}.png"
        arr = load(name)
        mask = np.zeros(arr.shape[:2], bool)
        mask[:, x0 + 1:] = True
        clear_mask(arr, mask, f"{name} x>{x0}")
        save(name, arr)

    # xianjian small fragments (inclusive boxes).
    for cel, (x0, y0, x1, y1) in [(13, (224, 201, 242, 216)),
                                  (34, (12, 170, 24, 178)),
                                  (36, (67, 193, 89, 209))]:
        name = f"xianjian_trash_{cel}.png"
        arr = load(name)
        mask = np.zeros(arr.shape[:2], bool)
        mask[y0:y1 + 1, x0:x1 + 1] = True
        clear_mask(arr, mask, f"{name} box {(x0, y0, x1, y1)}")
        save(name, arr)

    # blackcat cel24 grey scrap at the foot.
    arr = load("blackcat_trash_24.png").astype(int)
    sub = arr[340:403, 160:250]
    lum = sub[:, :, :3].mean(axis=2)
    sat = sub[:, :, :3].max(axis=2) - sub[:, :, :3].min(axis=2)
    comp = largest_component((lum > 65) & (sat < 70) & (sub[:, :, 3] > 10))
    # Rerun guard: the scrap component measured 368px; once cleared the
    # next-largest component in the box is legitimate art (~22px), so a
    # second run must not eat it.
    if int(comp.sum()) < 100:
        comp = np.zeros_like(comp)
        print("  blackcat_trash_24: scrap already gone, skipped")
    mask = np.zeros(arr.shape[:2], bool)
    mask[340:403, 160:250] = comp
    arr = arr.astype(np.uint8)
    clear_mask(arr, dilate(mask), "blackcat_trash_24 foot scrap")
    save("blackcat_trash_24.png", arr)

    # jiaojiao duplicate cel40 removal + renumber.
    idx = sorted(int(m.group(1)) for f in os.listdir(PETS)
                 if (m := re.fullmatch(r"jiaojiao_trash_(\d+)\.png", f)))
    if idx == list(range(47)):
        os.remove(os.path.join(PETS, "jiaojiao_trash_40.png"))
        for i in range(41, 47):
            os.rename(os.path.join(PETS, f"jiaojiao_trash_{i}.png"),
                      os.path.join(PETS, f"jiaojiao_trash_{i - 1}.png"))
        print("  jiaojiao: cel40 deleted, 41..46 -> 40..45 (46 cels)")
    elif idx == list(range(46)):
        print("  jiaojiao: already 46 cels, renumber skipped")
    else:
        sys.exit(f"jiaojiao trash indices unexpected: {idx}")

    loader_sim()


def frame_index(name):
    m = re.search(r"_(\d+)\.png$", name)
    return int(m.group(1)) if m else -1


def loader_sim():
    """Mirror LoadPosePacks flat scan: {char}_{pose}_*.png, numbered
    cels sorted numerically, base {char}_{pose}.png excluded."""
    print("loader simulation:")
    ok = True
    chars = ["hoodie", "voyage", "xianjian", "jiaojiao", "blackcat",
             "philosopher", "mech"]
    poses = ["idle", "sleep", "wait", "pet", "fall", "hold", "trash",
             "enter"]
    for c in chars:
        for pose in poses:
            if pose == "sleep" and c != "xianjian":
                continue
            files = [f for f in os.listdir(PETS)
                     if f.startswith(f"{c}_{pose}") and f.endswith(".png")]
            numbered = sorted((f for f in files if frame_index(f) >= 0),
                              key=frame_index)
            if not numbered:
                continue
            idx = [frame_index(f) for f in numbered]
            contig = idx == list(range(idx[0], idx[-1] + 1))
            dims = {Image.open(os.path.join(PETS, f)).size
                    for f in numbered}
            if pose == "trash" or not contig or len(dims) != 1:
                print(f"  {c} {pose}: n={len(idx)} idx {idx[0]}..{idx[-1]}"
                      f" contig={contig} dims={sorted(dims)}")
            ok &= contig and len(dims) == 1 and idx[0] == 0
    print("  ALL OK" if ok else "  PROBLEMS FOUND")
    if not ok:
        sys.exit(1)


if __name__ == "__main__":
    main()
