# -*- coding: utf-8 -*-
"""QA-DT-SEARCH-001: audit2 subset C regressions.

- Pet physics dt clamped to 50ms (modal/sleep gap must not explode velocity).
- Fence hosted context menu re-arms the auto-hide timer on every exit.
- Search result open/reveal/context validate the clicked path, not just
  the index (a results refresh can shift indices under the click).
- Search scope: 「全部磁盘」 off really searches only the selected scope
  (picked drive chips, else enabled Desktop/Documents/Downloads).
"""

from __future__ import annotations

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
NATIVE = ROOT / "native" / "src"
SEARCH_HTML = ROOT / "native" / "assets" / "overlays" / "search.html"


def _read(name: str) -> str:
    return (NATIVE / name).read_text(encoding="utf-8", errors="ignore")


def _fn(src: str, sig: str, span: int = 3000) -> str:
    i = src.find(sig)
    assert i >= 0, sig
    return src[i : i + span]


def test_pet_physics_dt_clamped_to_50ms():
    body = _fn(_read("pet_window.cpp"), "void PetWindow::StepPhysics", 600)
    assert "0.05f" in body
    assert "(std::min)(0.05f" in body


def test_fence_menu_rearms_auto_hide_on_all_exits():
    src = _read("fence_window.cpp")
    body = _fn(src, "void FenceWindow::ShowFenceMenu", 26000)
    # Timer is killed for the modal menu, then re-armed via the helper.
    assert "KillTimer(hwnd_, kTimerAutoHide)" in body
    assert "rearm_auto_hide" in body
    # Hosted-menu exit, fallback cancel exit, and fallback picked exit.
    assert body.count("rearm_auto_hide();") >= 3
    hosted = body[body.find("TrackShellFolderBackgroundMenu") :]
    assert "rearm_auto_hide();" in hosted[: hosted.find("Hosted menu unavailable")]
    # Re-arm must not fire for a hidden/collapsed/locked fence.
    helper = _fn(body, "auto rearm_auto_hide", 900)
    assert "visible_" in helper
    assert "collapsed_" in helper
    assert "position_locked_" in helper
    assert "SetTimer(hwnd_, kTimerAutoHide, 350" in helper


def test_search_open_validates_clicked_path():
    cpp = _read("search_window.cpp")
    hdr = _read("search_window.h")
    html = SEARCH_HTML.read_text(encoding="utf-8", errors="ignore")
    # Frontend sends the clicked path with every result action.
    assert "function postResult" in html
    assert "path: items[sel].p" in html
    assert "id: 'open', index: sel" not in html
    assert "id: 'reveal', index: sel" not in html
    assert "id: 'context', index: sel" not in html
    # Host resolves index+path against current results and rejects stale.
    assert "ResolveClickedResult" in cpp
    assert "expected_path.empty()" in cpp
    for sig in (
        "void SearchWindow::OpenAt(int index, const std::wstring& expected_path)",
        "void SearchWindow::RevealAt(int index, const std::wstring& expected_path)",
        "void SearchWindow::ContextAt(int index, const std::wstring& expected_path",
    ):
        assert sig in cpp, sig
        assert "ResolveClickedResult(results_, index, expected_path)" in _fn(
            cpp, sig, 400
        )
    assert "pending_ctx_path_" in hdr
    assert 'MistJsonStringField(json, L"path")' in cpp


def test_search_scope_all_drives_off_searches_only_selected():
    cpp = _read("search_window.cpp")
    roots = _fn(cpp, "std::vector<std::wstring> SearchWindow::BuildRoots", 2600)
    # Picked chips or all-drives setting -> drive roots; otherwise only
    # the enabled user folders. No empty-selection -> all-drives fallback
    # and no desktop fallback widening the scope.
    assert "selected_drives_.empty() ? EnumFixedDriveLetters()" in roots
    assert "options_.all_drives" in roots
    assert "options_.desktop" in roots
    assert "FOLDERID_Desktop" in roots
    assert "options_.documents" in roots
    assert "FOLDERID_Documents" in roots
    assert "options_.downloads" in roots
    assert "FOLDERID_Downloads" in roots
    # Empty selected scope is surfaced, not silently widened.
    run = _fn(cpp, "void SearchWindow::RunSearch", 1600)
    assert "roots.empty()" in run
    assert "未选择搜索范围" in run
    # Empty chips must not flip the persisted all-drives preference on.
    notify = _fn(cpp, "void SearchWindow::NotifyAllDrivesPref", 1200)
    assert "selected_drives_.empty()" in notify
    assert "return;" in notify[: notify.find("EnumFixedDriveLetters")]
    # Frontend copy/actions match the scope semantics.
    html = SEARCH_HTML.read_text(encoding="utf-8", errors="ignore")
    assert "未选磁盘时默认搜索全部磁盘" not in html
    assert "id: 'all_drives', value: false" in html
