"""Generate deskTerm icon assets/deskterm_icon.ico (multi-size).

Design: user-selected icon A — teal ``>_`` prompt with a small node
graph on a dark-navy rounded square. Distinct from the DeskTidy main
icon (assets/app_icon.ico) and DeskNote (assets/desknote_icon.ico).

Usage:
    # Rebuild the .ico from the committed source PNG:
    python scripts/generate_deskterm_icon.py

    # Re-derive the source PNG from the original generated artwork
    # (1600x1600, opaque): the rounded tile occupies the centre
    # 1440x1440 (5% inset, corner radius 15% of width); cropping to it
    # and applying a rounded-rectangle alpha mask makes the area
    # outside the corners transparent.
    python scripts/generate_deskterm_icon.py <original.webp>
"""

from __future__ import annotations

import io
import struct
import sys
from pathlib import Path

try:
    from PIL import Image, ImageDraw
except ImportError:
    raise SystemExit("Pillow is required: pip install pillow")

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "assets" / "deskterm_icon.ico"
SOURCE = ROOT / "assets" / "deskterm_icon_source.png"

ICON_SIZES = (16, 24, 32, 48, 64, 128, 256)
SOURCE_SIZE = 512


def derive_source(original: Path) -> Image.Image:
    """Crop the rounded tile out of the opaque artwork + alpha mask."""
    img = Image.open(original).convert("RGB")
    w, h = img.size
    if w != h:
        raise SystemExit(f"expected square artwork, got {w}x{h}")
    inset = round(w * 0.05)  # 80 at 1600
    tile = w - 2 * inset  # 1440 at 1600
    radius = round(w * 0.15)  # 240 at 1600, matches the tile corners
    img = img.crop((inset, inset, inset + tile, inset + tile)).convert("RGBA")

    # Supersampled rounded-rectangle mask for clean corner anti-aliasing.
    scale = 4
    mask = Image.new("L", (tile * scale, tile * scale), 0)
    ImageDraw.Draw(mask).rounded_rectangle(
        [0, 0, tile * scale - 1, tile * scale - 1],
        radius=radius * scale,
        fill=255,
    )
    img.putalpha(mask.resize((tile, tile), Image.LANCZOS))
    return img.resize((SOURCE_SIZE, SOURCE_SIZE), Image.LANCZOS)


def _png_bytes(img: Image.Image) -> bytes:
    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True)
    return buf.getvalue()


def _bmp_icon_bytes(img: Image.Image) -> bytes:
    img = img.convert("RGBA")
    w, h = img.size
    xor = bytearray()
    pixels = img.load()
    for y in range(h - 1, -1, -1):
        for x in range(w):
            r, g, b, a = pixels[x, y]
            xor.extend((b, g, r, a))
    row_bytes = ((w + 31) // 32) * 4
    and_mask = bytearray(row_bytes * h)
    header = struct.pack(
        "<IiiHHIIiiII", 40, w, h * 2, 1, 32, 0, len(xor), 0, 0, 0, 0
    )
    return bytes(header) + bytes(xor) + bytes(and_mask)


def save_multisize_ico(path: Path, images: list[Image.Image]) -> None:
    """BMP payloads for <=32 (tray/title), PNG for larger (HiDPI)."""
    entries: list[tuple[int, int, bytes]] = []
    for img in images:
        if img.mode != "RGBA":
            img = img.convert("RGBA")
        w, h = img.size
        payload = _bmp_icon_bytes(img) if max(w, h) <= 32 else _png_bytes(img)
        entries.append((w, h, payload))

    count = len(entries)
    offset = 6 + 16 * count
    chunks: list[bytes] = [struct.pack("<HHH", 0, 1, count)]
    data_blobs: list[bytes] = []
    for w, h, blob in entries:
        wb = 0 if w >= 256 else w
        hb = 0 if h >= 256 else h
        chunks.append(
            struct.pack(
                "<BBBBHHII", wb, hb, 0, 0, 1, 32, len(blob), offset
            )
        )
        data_blobs.append(blob)
        offset += len(blob)

    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"".join(chunks) + b"".join(data_blobs))


def main() -> None:
    if len(sys.argv) > 1:
        source = derive_source(Path(sys.argv[1]))
        source.save(SOURCE, format="PNG", optimize=True)
        print(f"{SOURCE} ({SOURCE.stat().st_size} bytes, derived)")
    else:
        source = Image.open(SOURCE).convert("RGBA")
        print(f"source: {SOURCE} {source.size}")

    images = [
        source.resize((size, size), Image.LANCZOS) for size in ICON_SIZES
    ]
    save_multisize_ico(OUT, images)
    print(f"{OUT} ({OUT.stat().st_size} bytes, sizes={list(ICON_SIZES)})")


if __name__ == "__main__":
    main()
