#!/usr/bin/env python3
"""Linux pure-logic gate: build+run the headless test set, enforce coverage.

The native app is Windows-only, but the header-only pure-logic modules
(guards/models) compile anywhere. This gate is what CI runs on Ubuntu
(.github/workflows/linux-pure-logic.yml) and what developers can run
locally on Linux/WSL:

    python3 scripts/check_linux_pure_logic.py [--coverage-only]

Every test is built with -Wall -Wextra -Werror and ASan+UBSan (the
warning level the MSVC /W4 build cannot enforce as errors yet).
Coverage is enforced per extracted model header below; add a header
here in the same change that extracts it.
"""

import argparse
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "native" / "src"
TESTS = ROOT / "native" / "tests"

# Tests that need no Win32 and no extra translation units.
PURE_TESTS = [
    "test_elevated_pending_guard",
    "test_notes_title_model",
    "test_screen_record_name",
    "test_security_guards",
    "test_snapshot_sidecar",
    "test_ssh_core",
    "test_store_guard",
    "test_vault_session_guard",
    "test_notes_text_model",
    "test_pin_store_model",
    "test_app_prefs_parse",
    "test_notes_cloud_model",
    "test_ssh_output_queue",
    "test_long_path",
    "test_desktop_icon_fingerprint",
    "test_display_geom_core",
    "test_audit5_small_fixes",
    "test_pet_pack_guard",
    "test_lifecycle_guard",
]

# Extracted model headers with a per-header line-coverage floor (%).
# Floors sit a few points under the measured value at extraction time;
# raise them as tests grow, never lower them to make a change pass.
COVERAGE_FLOORS = {
    "notes_text_model.h": 90.0,
    "pin_store_model.h": 80.0,
    "app_prefs_parse.h": 85.0,
    "notes_cloud_model.h": 85.0,
}
COVERAGE_TESTS = [
    "test_notes_text_model",
    "test_pin_store_model",
    "test_app_prefs_parse",
    "test_notes_cloud_model",
    "test_pet_pack_guard",
    "test_lifecycle_guard",
]

CXX = shutil.which("g++") or shutil.which("c++")
CC = shutil.which("gcc") or shutil.which("cc")


def run(cmd, cwd=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, cwd=cwd).returncode


def build_and_run(name, work, extra_cpp=(), extra_c=()):
    exe = work / name
    objs = []
    for c in extra_c:
        obj = work / (pathlib.Path(c).stem + ".o")
        # Third-party C: warnings shown, not errors.
        if run([CC, "-std=c11", "-Wall", "-Wextra", "-c", str(c),
                "-o", str(obj)]) != 0:
            return False
        objs.append(str(obj))
    cmd = [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror",
           "-fsanitize=address,undefined", "-I", str(SRC),
           str(TESTS / f"{name}.cpp")]
    cmd += [str(p) for p in extra_cpp] + objs + ["-o", str(exe)]
    if run(cmd) != 0:
        return False
    return run([str(exe)]) == 0


def coverage(work):
    for name in COVERAGE_TESTS:
        exe = work / f"{name}_cov"
        if run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "--coverage", "-I", str(SRC),
                str(TESTS / f"{name}.cpp"), "-o", str(exe)]) != 0:
            return False
        if run([str(exe)], cwd=work) != 0:
            return False
    gcov = shutil.which("gcov")
    if not gcov:
        print("gcov not found; coverage gate cannot run", file=sys.stderr)
        return False
    out = subprocess.run([gcov, "-b", "-c"] +
                         [str(p) for p in sorted(work.glob("*.gcno"))],
                         cwd=work, capture_output=True, text=True).stdout
    measured = {}
    current = None
    for line in out.splitlines():
        m = re.match(r"File '.*/(native/src/[^']+)'", line)
        if m:
            current = pathlib.Path(m.group(1)).name
            continue
        m = re.match(r"Lines executed:([\d.]+)% of (\d+)", line)
        if m and current:
            measured[current] = float(m.group(1))
            current = None
    ok = True
    for header, floor in COVERAGE_FLOORS.items():
        pct = measured.get(header)
        if pct is None:
            print(f"coverage {header}: NOT MEASURED (floor {floor}%)")
            ok = False
        elif pct < floor:
            print(f"coverage {header}: {pct:.2f}% < floor {floor}%  FAIL")
            ok = False
        else:
            print(f"coverage {header}: {pct:.2f}% >= floor {floor}%  ok")
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--coverage-only", action="store_true")
    args = ap.parse_args()
    if not CXX:
        print("no C++ compiler found", file=sys.stderr)
        return 2
    ok = True
    with tempfile.TemporaryDirectory(prefix="desktidy-pure-") as td:
        work = pathlib.Path(td)
        if not args.coverage_only:
            for name in PURE_TESTS:
                if not build_and_run(name, work):
                    print(f"FAIL {name}")
                    ok = False
                else:
                    print(f"PASS {name}")
            # Ed25519 update verification is portable too; it just needs
            # its .cpp + the vendored TweetNaCl C sources.
            tweet = ROOT / "native" / "third_party" / "tweetnacl"
            if not build_and_run(
                    "test_update_verify", work,
                    extra_cpp=[SRC / "update_verify.cpp"],
                    extra_c=[tweet / "tweetnacl.c",
                             tweet / "tweetnacl_no_random.c"]):
                print("FAIL test_update_verify")
                ok = False
            else:
                print("PASS test_update_verify")
        if not coverage(work):
            ok = False
    print("linux pure-logic gate:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
