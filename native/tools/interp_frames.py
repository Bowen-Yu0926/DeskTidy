#!/usr/bin/env python3
"""Offline optical-flow frame interpolation for desktop-pet cel sequences.

Generates t=0.5 intermediate cels between every pair of adjacent cels of a
`<prefix>_<i>.png` sequence (optionally including the wrap pair last->first
for looping poses), doubling the frame count without inventing new art.

Method: Farneback dense optical flow, bidirectional, warping performed in
premultiplied-alpha space. Warping straight (non-premultiplied) RGBA makes
semi-transparent edge pixels drag black/white halos into the result; in
premultiplied space the colour of a pixel is already weighted by its alpha,
so edges blend cleanly.

Usage (run inside a venv, system Python may be PEP-668 managed):
    python3 -m venv /tmp/pet_interp_venv
    /tmp/pet_interp_venv/bin/pip install opencv-python-headless numpy Pillow
    /tmp/pet_interp_venv/bin/python interp_frames.py \
        --dir ../assets/pets --prefix hoodie_idle --wrap --out-dir /tmp/idle8

The output directory receives the interleaved, renumbered sequence
(orig0, mid01, orig1, mid12, ..., [wrap-mid]) under the same naming scheme.
Review the output (contact sheet) BEFORE copying it over the live assets:
optical flow collapses on large, fast, or occluding motion — interpolated
cels with torn limbs / doubled faces must not ship.

Known limits (hoodie pack, verified 2026-12):
  * Poses whose cels are byte-identical (hoodie_sleep: all 4 cels are the
    same image) have zero flow everywhere; midpoints equal the originals and
    interpolation is a no-op. Animate those at runtime instead.
  * Large-motion poses (hoodie_trash) smear/tear; keep the runtime
    crossfade for them.
  * Pixel-art characters must not be interpolated (destroys the hard
    palette edges).
"""

import argparse
import glob
import os
import sys

import cv2
import numpy as np
from PIL import Image


def load_premult(path):
    """Return (premultiplied float32 RGBA in 0..1, straight float32 RGBA)."""
    img = Image.open(path).convert("RGBA")
    straight = np.asarray(img).astype(np.float32) / 255.0
    premult = straight.copy()
    premult[..., :3] *= straight[..., 3:4]
    return premult, straight


def flow_gray(premult):
    """Grayscale for flow estimation: premultiplied luminance + alpha.

    Adding alpha keeps silhouette motion visible where the character is
    dark against the (transparent, hence black) background.
    """
    lum = (0.299 * premult[..., 0] + 0.587 * premult[..., 1] +
           0.114 * premult[..., 2])
    return ((lum + premult[..., 3]) * 0.5 * 255.0).astype(np.uint8)


def warp(img, flow, t):
    """Sample `img` at positions grid - t*flow (backward warp)."""
    h, w = flow.shape[:2]
    xs, ys = np.meshgrid(np.arange(w, dtype=np.float32),
                         np.arange(h, dtype=np.float32))
    map_x = xs - t * flow[..., 0]
    map_y = ys - t * flow[..., 1]
    return cv2.remap(img, map_x, map_y, interpolation=cv2.INTER_LINEAR,
                     borderMode=cv2.BORDER_CONSTANT, borderValue=0.0)


def midpoint(premult_a, premult_b, t=0.5):
    gray_a = flow_gray(premult_a)
    gray_b = flow_gray(premult_b)
    flow_ab = cv2.calcOpticalFlowFarneback(
        gray_a, gray_b, None, pyr_scale=0.5, levels=3, winsize=21,
        iterations=3, poly_n=5, poly_sigma=1.2, flags=0)
    flow_ba = cv2.calcOpticalFlowFarneback(
        gray_b, gray_a, None, pyr_scale=0.5, levels=3, winsize=21,
        iterations=3, poly_n=5, poly_sigma=1.2, flags=0)
    warped_a = warp(premult_a, flow_ab, t)
    warped_b = warp(premult_b, flow_ba, 1.0 - t)
    mid = 0.5 * (warped_a + warped_b)
    # Back to straight RGBA; guard the alpha==0 division.
    out = np.zeros_like(mid)
    alpha = mid[..., 3:4]
    nz = alpha[..., 0] > 1e-4
    rgb = np.zeros_like(mid[..., :3])
    rgb[nz] = mid[..., :3][nz] / alpha[nz]
    out[..., :3] = np.clip(rgb, 0.0, 1.0)
    out[..., 3:4] = np.clip(alpha, 0.0, 1.0)
    return (out * 255.0 + 0.5).astype(np.uint8)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", required=True, help="directory with the cels")
    ap.add_argument("--prefix", required=True, help="e.g. hoodie_idle")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--wrap", action="store_true",
                    help="also interpolate last->first (looping poses)")
    ap.add_argument("--t", type=float, default=0.5)
    args = ap.parse_args()

    files = sorted(
        glob.glob(os.path.join(args.dir, f"{args.prefix}_*.png")),
        key=lambda p: int(p.rsplit("_", 1)[1].split(".")[0]))
    if len(files) < 2:
        print(f"need >=2 cels for {args.prefix}, found {len(files)}",
              file=sys.stderr)
        return 1
    sizes = {Image.open(f).size for f in files}
    if len(sizes) != 1:
        print(f"cel sizes differ for {args.prefix}: {sizes}", file=sys.stderr)
        return 1

    premults = [load_premult(f)[0] for f in files]
    pairs = [(i, i + 1) for i in range(len(files) - 1)]
    if args.wrap:
        pairs.append((len(files) - 1, 0))

    os.makedirs(args.out_dir, exist_ok=True)
    out_idx = 0

    def emit(arr_rgba, src_name):
        nonlocal out_idx
        name = f"{args.prefix}_{out_idx}.png"
        Image.fromarray(arr_rgba, "RGBA").save(
            os.path.join(args.out_dir, name))
        print(f"  {name}  <- {src_name}")
        out_idx += 1

    for i, j in pairs:
        if j == (i + 1) % len(files) or j == i + 1:
            pass
        orig = np.asarray(Image.open(files[i]).convert("RGBA"))
        emit(orig, os.path.basename(files[i]))
        print(f"interpolating {args.prefix}: {i} -> {j} ...")
        emit(midpoint(premults[i], premults[j], args.t), f"mid {i}->{j}")
    if not args.wrap:
        orig = np.asarray(Image.open(files[-1]).convert("RGBA"))
        emit(orig, os.path.basename(files[-1]))
    print(f"done: {len(files)} cels -> {out_idx} cels in {args.out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
