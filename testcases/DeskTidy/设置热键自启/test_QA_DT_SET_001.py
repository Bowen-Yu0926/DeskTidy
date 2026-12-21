# -*- coding: utf-8 -*-
"""QA-DT-SET-001: AUDIT2 subset D static regressions.

Covers: installer autostart choice respected on first launch, hotkey
conflict feedback not overwritten by a success toast, settings showing
the live chord, TOC not leaking hidden (admin) pages, and the hotkey
relay running only while the elevate pref is on (with a UAC-cancel
latch). Source-level checks; runtime behaviour needs a Windows box.
"""

from __future__ import annotations

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SRC = ROOT / "native" / "src"
SETTINGS_HTML = ROOT / "native" / "assets" / "settings" / "settings.html"


def _read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="ignore")


def test_first_launch_respects_installer_autostart_choice():
    app = _read(SRC / "app.cpp")
    # The one-shot default must be gated: fresh installed profiles keep
    # the installer-set state instead of being force-enabled.
    assert "existing_profile" in app
    assert "IsPortableMode()" in app
    assert "keeping installer-set state" in app
    gate = app.index("apply_default")
    enable = app.index("SetNativeAutostart(true)", gate)
    assert "if (apply_default" in app[gate:enable]


def test_hotkey_conflict_toast_not_overwritten_by_success():
    app = _read(SRC / "app.cpp")
    # ReregisterHotkeys reports conflicts; rebind paths only toast
    # success when there were none.
    assert "std::vector<std::wstring> App::ReregisterHotkeys()" in app
    assert app.count("const auto conflicts = ReregisterHotkeys();") >= 3
    assert app.count("if (conflicts.empty())") >= 3


def test_settings_shows_live_hotkey_state():
    app = _read(SRC / "app.cpp")
    assert "live_hotkeys_" in app
    assert 'row.status = L"conflict"' in app
    assert 'row.status = L"fallback"' in app
    win = _read(SRC / "settings_window.cpp")
    assert "preferred" in win and "status" in win
    html = _read(SETTINGS_HTML)
    assert "hotkeyStatusText" in html
    assert "被占用" in html


def test_toc_filters_hidden_pages():
    html = _read(SETTINGS_HTML)
    toc = html[html.index("const buildToc"):]
    toc = toc[: toc.index("const gotoSection")]
    assert "navBtn.hidden" in toc
    assert "closest('[hidden]')" in toc


def test_relay_only_runs_when_elevate_enabled():
    app = _read(SRC / "app.cpp")
    sync = app[app.index("void App::SyncHotkeyRelay"):]
    sync = sync[: sync.index("void App::OnRelayHotkeyAction")]
    # Pref off -> stop and return before any Start.
    assert "if (!prefs_.elevate_hotkey_helper)" in sync
    assert sync.index("hotkey_relay_.Stop()") < sync.index("hotkey_relay_.Start")
    # UAC cancel latch + explicit-toggle retry.
    relay = _read(SRC / "hotkey_relay.cpp")
    assert "helper_launch_attempted_" in relay
    assert "ResetHelperLaunchLatch" in relay
    assert "SyncHotkeyRelay(value)" in app
