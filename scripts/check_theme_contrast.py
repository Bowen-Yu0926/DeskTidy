#!/usr/bin/env python3
"""Six-theme contrast recalculation (AUDIT5 A7).

Parses the real preset table in native/src/fence_style.cpp and the muted
blend factor in native/src/theme_surface.h, then composites each surface
over pure-black and pure-white wallpapers (the two extremes a translucent
panel can sit on) and reports WCAG contrast ratios:

  fence title  title ink vs bg_mid at alpha_mid (panel only), plus the
               halo-neighbourhood ratio for the high-transparency light
               themes (white halo ring alpha 128 for alpha_mid<=60,
               90 for alpha_mid<=170, composited over the panel; this
               models the glyph surround, not a WCAG panel ratio)
  island ink   title vs bg_mid at island_alpha
  island muted muted (title blended toward bg_mid) vs the same island
               surface -- the date line is permanent island content

Gates (exit 1 on failure):
  * island muted worst-case (black/white wallpaper) >= 4.5 for all six
  * island ink worst-case >= 4.5 for all six
  * fence title panel-only >= 4.5, except liquid_glass whose extreme
    transparency is a settled design identity; there the halo
    neighbourhood must reach >= 4.5 instead
  * primary button fill (white text) >= 4.5: every preset accent run
    through PrimaryAccent, both ui_theme palette accents (no-preset
    branch), and the login dialogs' :root --primary fallback

    python3 scripts/check_theme_contrast.py
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
STYLE_CPP = ROOT / "native" / "src" / "fence_style.cpp"
SURFACE_H = ROOT / "native" / "src" / "theme_surface.h"

RGB_RE = r"RGB\(0x([0-9A-Fa-f]{2}), 0x([0-9A-Fa-f]{2}), 0x([0-9A-Fa-f]{2})\)"


def parse_presets():
    text = STYLE_CPP.read_text(encoding="utf-8")
    table = text.split("constexpr FenceStylePreset kPresets[] = {", 1)[1]
    table = table.split("\n};", 1)[0]
    presets = []
    # Each entry starts with {"id", L"name", ... and ends with "},".
    for block in re.split(r"\n    \{", table):
        m = re.search(r'"(\w+)", L"[^"]+",\s*' + RGB_RE + r",\s*" + RGB_RE,
                      block)
        if not m:
            continue
        pid = m.group(1)
        bg_bottom = tuple(int(m.group(i), 16) for i in (2, 3, 4))
        bg_top = tuple(int(m.group(i), 16) for i in (5, 6, 7))
        rest = block[m.end():]
        rgbs = re.findall(RGB_RE, rest)
        # accent, title, then bg_mid further down the entry.
        accent = tuple(int(v, 16) for v in rgbs[0])
        title = tuple(int(v, 16) for v in rgbs[1])
        bg_mid = tuple(int(v, 16) for v in rgbs[2])
        # alpha (representative) right after title RGB.
        alpha = int(re.search(r"RGB\([^)]*\),\s*(\d+),", rest).group(1))
        # mid_pos + per-stop alphas: "RGB(...), 50, 158, 156, 140,"
        stops = re.search(r"RGB\([^)]*\),\s*\d+,\s*(\d+),\s*(\d+),\s*(\d+),",
                          rest)
        alpha_top, alpha_mid, alpha_bottom = (int(stops.group(i))
                                              for i in (1, 2, 3))
        assert alpha == alpha_mid, (pid, alpha, alpha_mid)
        # island/dock/bubble alphas + shadow_blur/dy + tab_radius tail.
        tail = re.search(r"(\d+),\s*(\d+),\s*(\d+),\s*\d+,\s*\d+,\s*\d+\}",
                         block)
        island_alpha = int(tail.group(1))
        presets.append(dict(id=pid, bg_top=bg_top, bg_mid=bg_mid,
                            bg_bottom=bg_bottom, accent=accent, title=title,
                            alpha_top=alpha_top, alpha_mid=alpha_mid,
                            alpha_bottom=alpha_bottom,
                            island_alpha=island_alpha))
    return presets


def muted_blend():
    text = SURFACE_H.read_text(encoding="utf-8")
    m = re.search(r"out\.muted = Blend\(p\.title, p\.bg_mid, ([\d.]+)f\)",
                  text)
    return float(m.group(1))


def luminance(c):
    def f(v):
        s = v / 255.0
        return s / 12.92 if s <= 0.03928 else ((s + 0.055) / 1.055) ** 2.4
    return 0.2126 * f(c[0]) + 0.7152 * f(c[1]) + 0.0722 * f(c[2])


def contrast(a, b):
    la, lb = luminance(a), luminance(b)
    hi, lo = max(la, lb), min(la, lb)
    return (hi + 0.05) / (lo + 0.05)


def composite(fg, alpha, bg):
    return tuple(round(bg[i] + (fg[i] - bg[i]) * alpha / 255.0)
                 for i in range(3))


def blend(a, b, t):
    return tuple(round(a[i] + (b[i] - a[i]) * t) for i in range(3))


def primary_accent(accent):
    # Mirror of theme_surface::PrimaryAccent (step 2..90 blend to black).
    white = (255, 255, 255)
    if contrast(white, accent) >= 4.5:
        return accent
    for step in range(2, 92, 2):
        c = blend(accent, (0, 0, 0), step / 100.0)
        if contrast(white, c) >= 4.5:
            return c
    return blend(accent, (0, 0, 0), 0.9)


def hex_rgb(h):
    return tuple(int(h[i:i + 2], 16) for i in (0, 2, 4))


def primary_failures(presets):
    failures = []
    white = (255, 255, 255)
    for p in presets:
        fill = primary_accent(p["accent"])
        ratio = contrast(white, fill)
        print(f"primary {p['id']:<14} fill #{fill[0]:02X}{fill[1]:02X}"
              f"{fill[2]:02X} white {ratio:.2f}")
        if ratio < 4.5:
            failures.append(f"{p['id']} primary white {ratio:.2f} < 4.5")
    # ui_theme no-preset branch must derive primary via PrimaryAccent,
    # never assign the raw palette primary (obsidian/mica accents).
    ui = (ROOT / "native" / "src" / "ui_theme.cpp").read_text(
        encoding="utf-8")
    if 'out["primary"] = p.primary' in ui:
        failures.append("ui_theme no-preset primary uses raw palette colour")
    for name, accent in (("obsidian", "7AA2F7"), ("mica", "4F7EC4")):
        fill = primary_accent(hex_rgb(accent))
        ratio = contrast(white, fill)
        print(f"primary ui-{name:<11} fill #{fill[0]:02X}{fill[1]:02X}"
              f"{fill[2]:02X} white {ratio:.2f}")
        if ratio < 4.5:
            failures.append(f"ui_theme {name} primary white {ratio:.2f} < 4.5")
    for rel in ("native/assets/dialogs/account_login.html",
                "native/assets/dialogs/totp_account.html"):
        html = (ROOT / rel).read_text(encoding="utf-8")
        m = re.search(r"--primary:\s*#([0-9A-Fa-f]{6})", html)
        if not m:
            failures.append(f"{rel}: no :root --primary fallback found")
            continue
        ratio = contrast(white, hex_rgb(m.group(1)))
        print(f"primary {rel.split('/')[-1]:<22} fallback "
              f"#{m.group(1).upper()} white {ratio:.2f}")
        if ratio < 4.5:
            failures.append(f"{rel} --primary white {ratio:.2f} < 4.5")
    return failures


def halo_alpha(alpha_mid):
    if alpha_mid <= 60:
        return 128
    if alpha_mid <= 170:
        return 90
    return 0


def main():
    presets = parse_presets()
    if len(presets) != 6:
        print(f"FAIL: parsed {len(presets)} presets, expected 6")
        return 1
    blend_t = muted_blend()
    print(f"muted blend factor: {blend_t}")
    print(f"{'theme':<14}{'fenceTitle':>11}{'haloNbhd':>10}"
          f"{'islandInk':>11}{'islandMuted':>13}  (worst of black/white wp)")
    failures = []
    for p in presets:
        muted = blend(p["title"], p["bg_mid"], blend_t)
        fence = min(contrast(p["title"],
                             composite(p["bg_mid"], p["alpha_mid"], wp))
                    for wp in ((0, 0, 0), (255, 255, 255)))
        ha = halo_alpha(p["alpha_mid"])
        if ha:
            halo = min(
                contrast(p["title"],
                         composite((255, 255, 255), ha,
                                   composite(p["bg_mid"], p["alpha_mid"], wp)))
                for wp in ((0, 0, 0), (255, 255, 255)))
        else:
            halo = fence
        island_ink = min(
            contrast(p["title"],
                     composite(p["bg_mid"], p["island_alpha"], wp))
            for wp in ((0, 0, 0), (255, 255, 255)))
        island_muted = min(
            contrast(muted, composite(p["bg_mid"], p["island_alpha"], wp))
            for wp in ((0, 0, 0), (255, 255, 255)))
        print(f"{p['id']:<14}{fence:>11.2f}{halo:>10.2f}"
              f"{island_ink:>11.2f}{island_muted:>13.2f}")
        if island_muted < 4.5:
            failures.append(f"{p['id']} island muted {island_muted:.2f} < 4.5")
        if island_ink < 4.5:
            failures.append(f"{p['id']} island ink {island_ink:.2f} < 4.5")
        if p["id"] == "liquid_glass":
            if halo < 4.5:
                failures.append(
                    f"liquid_glass halo neighbourhood {halo:.2f} < 4.5")
        elif fence < 4.5:
            failures.append(f"{p['id']} fence title {fence:.2f} < 4.5")
    failures.extend(primary_failures(presets))
    if failures:
        for f in failures:
            print("FAIL:", f)
        return 1
    print("contrast gates OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
