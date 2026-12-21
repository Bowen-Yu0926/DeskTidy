"""Sync release version across every version surface (no auto-bump).

Packaging keeps the current version. Pass --bump only when the user
explicitly asks to raise the version number.

Surfaces kept in sync (AUDIT3 P1-6 — deskterm_version.rc and the
README/intro-page badges used to be manual and drifted):
  VERSION, installer/DeskTidy.iss (the only installer),
  native/src/{version,desknote_version,deskterm_version}.rc,
  README.md (badge + footer), docs/desktidy.html (header comment,
  eyebrow, download chip/link/filename, footer),
  docs/desknote.html (header comment, badge, footer),
  update_check.cpp compile-time fallbacks.
A missing pattern is a hard error, not a silent skip: if a surface
moves, this script must be updated in the same commit.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION_FILE = ROOT / "VERSION"
ISS_FILE = ROOT / "installer" / "DeskTidy.iss"
VERSION_RCS = [
    ROOT / "native" / "src" / "version.rc",
    ROOT / "native" / "src" / "desknote_version.rc",
    ROOT / "native" / "src" / "deskterm_version.rc",
]
README_FILE = ROOT / "README.md"
DESKTIDY_HTML = ROOT / "docs" / "desktidy.html"
DESKNOTE_HTML = ROOT / "docs" / "desknote.html"

VER = r"\d+\.\d+\.\d+"


def parse_version(raw: str) -> tuple[int, int, int]:
    parts = raw.strip().split(".")
    nums = [int(part) for part in parts[:3]]
    while len(nums) < 3:
        nums.append(0)
    return nums[0], nums[1], nums[2]


def format_version(major: int, minor: int, patch: int) -> str:
    return f"{major}.{minor}.{patch}"


def bump_version(raw: str) -> str:
    major, minor, patch = parse_version(raw)
    if major < 4:
        return "4.0.0"
    return format_version(major, minor, patch + 1)


def read_current() -> str:
    if VERSION_FILE.exists():
        return VERSION_FILE.read_text(encoding="utf-8").strip() or "1.0.0"
    return "1.0.0"


def sub_required(text: str, pattern: str, repl: str, where: str,
                 count: int = 0) -> str:
    updated, n = re.subn(pattern, repl, text, count=count)
    if n == 0:
        raise SystemExit(
            f"bump_version: pattern not found in {where}: {pattern!r} "
            "(version surface moved? update scripts/bump_version.py)")
    return updated


def sync_file(path: Path, subs: list[tuple[str, str]]) -> None:
    if not path.exists():
        raise SystemExit(f"bump_version: missing version surface {path}")
    text = path.read_text(encoding="utf-8")
    for pattern, repl in subs:
        text = sub_required(text, pattern, repl, str(path.relative_to(ROOT)))
    path.write_text(text, encoding="utf-8")


def sync_iss(path: Path, version: str) -> None:
    sync_file(path, [(r'#define MyAppVersion "[^"]+"',
                      f'#define MyAppVersion "{version}"')])


def sync_version_rc(path: Path, version: str) -> None:
    major, minor, patch = parse_version(version)
    sync_file(path, [
        (r"FILEVERSION\s+\d+\s*,\s*\d+\s*,\s*\d+\s*,\s*\d+",
         f"FILEVERSION {major},{minor},{patch},0"),
        (r"PRODUCTVERSION\s+\d+\s*,\s*\d+\s*,\s*\d+\s*,\s*\d+",
         f"PRODUCTVERSION {major},{minor},{patch},0"),
        (r'VALUE "FileVersion", "[^"]*"',
         f'VALUE "FileVersion", "{version}"'),
        (r'VALUE "ProductVersion", "[^"]*"',
         f'VALUE "ProductVersion", "{version}"'),
    ])


def sync_readme(version: str) -> None:
    sync_file(README_FILE, [
        (rf"badge/version-{VER}-blue", f"badge/version-{version}-blue"),
        (rf"当前版本 \*\*{VER}\*\*", f"当前版本 **{version}**"),
    ])


def sync_desktidy_html(version: str) -> None:
    sync_file(DESKTIDY_HTML, [
        (rf"当前 {VER}。", f"当前 {version}。"),
        (rf'(<p class="eyebrow">[^<]*· v){VER}(</p>)',
         rf"\g<1>{version}\g<2>"),
        (rf'(<span class="chip">v){VER}(</span>)',
         rf"\g<1>{version}\g<2>"),
        (rf"releases/download/v{VER}/DeskTidy_Setup_{VER}\.exe",
         f"releases/download/v{version}/DeskTidy_Setup_{version}.exe"),
        (rf"DeskTidy_Setup_{VER}\.exe", f"DeskTidy_Setup_{version}.exe"),
        (rf"(Windows 桌面整理助手 · v){VER}(</div>)",
         rf"\g<1>{version}\g<2>"),
    ])


def sync_desknote_html(version: str) -> None:
    sync_file(DESKNOTE_HTML, [
        (rf"当前 {VER}。", f"当前 {version}。"),
        (rf'(<span class="version-badge">v){VER}(</span>)',
         rf"\g<1>{version}\g<2>"),
        (rf"(与 DeskTidy 手册分开）· v){VER}(</div>)",
         rf"\g<1>{version}\g<2>"),
    ])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Sync or bump DeskTidy version")
    parser.add_argument(
        "--bump",
        action="store_true",
        help="Increment patch (or jump 3.x→4.0.0). Default is keep current.",
    )
    parser.add_argument(
        "--version",
        dest="explicit_version",
        default="",
        help="Explicitly set version (e.g. 4.0.52).",
    )
    args = parser.parse_args(argv)

    current = read_current()
    if args.explicit_version:
        version = args.explicit_version.strip().lstrip("vV")
    elif args.bump:
        version = bump_version(current)
    else:
        version = current
    # Normalize & keep files in sync even when not bumping.
    major, minor, patch = parse_version(version)
    version = format_version(major, minor, patch)
    VERSION_FILE.write_text(f"{version}\n", encoding="utf-8")
    sync_iss(ISS_FILE, version)
    for rc in VERSION_RCS:
        sync_version_rc(rc, version)
    sync_readme(version)
    sync_desktidy_html(version)
    sync_desknote_html(version)
    # Keep update_check.cpp compile-time fallbacks aligned (not 0.0.0).
    uc = ROOT / "native" / "src" / "update_check.cpp"
    if uc.exists():
        ut = uc.read_text(encoding="utf-8")

        def _repl(m: re.Match[str]) -> str:
            if m.group(1) == "0.0.0":
                return m.group(0)
            return f'return L"{version}";'

        ut2 = re.sub(r'return L"(\d+\.\d+\.\d+)";', _repl, ut)
        if ut2 != ut:
            uc.write_text(ut2, encoding="utf-8")
    print(version)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
