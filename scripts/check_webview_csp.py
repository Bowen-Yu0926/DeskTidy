#!/usr/bin/env python3
"""Generate / verify the Content-Security-Policy <meta> of every WebView
asset page (native/assets/**/*.html).

Policy shape (AUDIT3 P1-2, CSP landing):
  default-src 'none'
  script-src 'self' file: 'sha256-<hash of each inline script>' ...
      - 'self' covers the notes virtual host (https://app.desknote);
        file: covers the file:// shell pages and the notes file://
        fallback, where Chromium does not match 'self' for file origins.
      - Inline scripts are pinned by hash, never 'unsafe-inline', and
        eval/new Function stay blocked (no 'unsafe-eval' anywhere).
  style-src 'self' file: 'unsafe-inline'
      - Pages use <style> blocks, style attributes and JS-driven inline
        styles throughout; hashing style blocks would not cover the
        attributes, so style keeps 'unsafe-inline' (script does not).
  img/font/media: local assets + data:/blob: (host-pushed icons, QR
      previews, editor fonts). The two DeskNote content faces
      (viewer/wysiwyg) additionally allow http:/https: images and media
      because user markdown may reference remote pictures, and
      connect-src https://note.assets for note-local assets.
  connect-src 'none' everywhere else: pages talk to the host over the
      WebView2 message bridge, never the network.
  frame/object/base/form: 'none'.

Usage:
  python3 scripts/check_webview_csp.py           # verify, exit 1 on drift
  python3 scripts/check_webview_csp.py --write   # insert/refresh the meta

Run --write after editing any inline script in an asset page, otherwise
the stale hash blocks that script at runtime. The check also fails on
static inline event-handler attributes (onclick=...), which script
hashes do not cover -- use addEventListener/delegation instead.

Excluded: dialogs/help_manual_chapters.html is not a WebView page; it is
a fragment injected into docs/desktidy.html and opened in the system
browser, where an innerHTML shell activates it via inline handlers +
new Function by design. It carries no bridge and no host privileges.
"""

import base64
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ASSETS = ROOT / "native" / "assets"
EXCLUDED = {"dialogs/help_manual_chapters.html"}
# DeskNote faces that render user markdown (remote images/media allowed).
CONTENT_PAGES = {"md_preview/viewer_native.html",
                 "md_preview/wysiwyg_native.html"}
LIBRARY_PAGE = "online_notes/notes_library.html"

SCRIPT_RE = re.compile(r"<script\b([^>]*)>(.*?)</script\s*>", re.S | re.I)
ATTR_RE = re.compile(r"""(\w[\w-]*)\s*=\s*(?:"([^"]*)"|'([^']*)')""")
EXECUTABLE_TYPES = {"", "text/javascript", "application/javascript",
                    "module", "importmap"}
CSP_META_RE = re.compile(
    r"[ \t]*<meta\s+http-equiv=\"Content-Security-Policy\"[^>]*>\n?", re.I)
CHARSET_RE = re.compile(r"([ \t]*<meta\s+charset=[^>]*>\n)", re.I)
HANDLER_RE = re.compile(r"\son(?:click|error|load|input|change|submit|"
                        r"keydown|keyup|focus|blur|mouseover)\s*=", re.I)


def inline_script_hashes(html):
    hashes = []
    for attrs, body in SCRIPT_RE.findall(html):
        attr = {k.lower(): (v or v2) for k, v, v2 in ATTR_RE.findall(attrs)}
        if "src" in attr:
            continue
        if attr.get("type", "").strip().lower() not in EXECUTABLE_TYPES:
            continue
        digest = hashlib.sha256(body.encode("utf-8")).digest()
        hashes.append("'sha256-" + base64.b64encode(digest).decode() + "'")
    return hashes


def policy_for(rel, html):
    hashes = inline_script_hashes(html)
    script = "script-src 'self' file:" + (
        " " + " ".join(hashes) if hashes else "")
    style = "style-src 'self' file: 'unsafe-inline'"
    font = "font-src 'self' file: data:"
    worker = "worker-src 'self' file: blob:"
    tail = "frame-src 'none'; object-src 'none'; base-uri 'none'; " \
           "form-action 'none'"
    if rel in CONTENT_PAGES:
        img = "img-src 'self' file: data: blob: https: http:"
        media = "media-src 'self' file: data: blob: https: http:"
        connect = "connect-src 'self' https://note.assets"
    elif rel == LIBRARY_PAGE:
        img = "img-src 'self' file: data: blob: https://note.assets"
        media = "media-src 'self' file: data: blob:"
        connect = "connect-src 'none'"
    else:
        img = "img-src 'self' file: data: blob:"
        media = "media-src 'self' file: data: blob:"
        connect = "connect-src 'none'"
    return "; ".join(["default-src 'none'", script, style, img, font,
                      media, connect, worker, tail])


def expected_html(rel, html):
    meta = ('<meta http-equiv="Content-Security-Policy" content="'
            + policy_for(rel, html) + '" />')
    stripped = CSP_META_RE.sub("", html)
    m = CHARSET_RE.search(stripped)
    if m:
        indent = re.match(r"[ \t]*", m.group(1)).group(0)
        return (stripped[:m.end()] + indent + meta + "\n"
                + stripped[m.end():])
    m = re.search(r"<head[^>]*>\n", stripped, re.I)
    if not m:
        raise ValueError("no <head> to inject CSP meta into")
    return stripped[:m.end()] + "  " + meta + "\n" + stripped[m.end():]


def main():
    write = "--write" in sys.argv[1:]
    failures = []
    for path in sorted(ASSETS.rglob("*.html")):
        rel = path.relative_to(ASSETS).as_posix()
        if rel in EXCLUDED:
            continue
        html = path.read_text(encoding="utf-8")
        if HANDLER_RE.search(CSP_META_RE.sub("", html)):
            failures.append(
                f"{rel}: inline event-handler attribute (CSP script "
                "hashes do not cover handlers; use addEventListener)")
        try:
            want = expected_html(rel, html)
        except ValueError as e:
            failures.append(f"{rel}: {e}")
            continue
        if want != html:
            if write:
                path.write_text(want, encoding="utf-8")
                print(f"updated {rel}")
            else:
                failures.append(
                    f"{rel}: CSP meta missing/stale "
                    "(run scripts/check_webview_csp.py --write)")
    if failures:
        print("\n".join(failures))
        return 1
    print("webview CSP: all asset pages OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
