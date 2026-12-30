#include "desktop_shell.h"

#include "log.h"
#include "pet_tick_guard.h"

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <mutex>

#ifndef GWLP_HWNDPARENT
#define GWLP_HWNDPARENT (-8)
#endif
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

namespace {

constexpr UINT kSwpNoMoveNoSizeNoActivate =
    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;

std::mutex g_cache_mutex;
DefViewHost g_cache{};
ULONGLONG g_cache_tick = 0;
// DefView host 定位结果几乎不随 watch/keepalive 的 2s tick 变化；缓存 TTL
// 提高到 8s，避免每个 tick 都全量 FindWindowW+FindWindowExW 扫描（最多 64 个
// WorkerW）。窗口失效由命中前的 IsWindowAlive 兜底，主动失效由
// InvalidateDefViewCache() 触发（页面切换 / chrome 不健康 / explorer 重建）。
constexpr ULONGLONG kCacheTtlMs = 8000;

HWND g_tracked_defview = nullptr;

bool IsWindowAlive(HWND hwnd) {
  return hwnd && IsWindow(hwnd);
}

HWND OwnerOf(HWND hwnd) {
  return IsWindowAlive(hwnd) ? GetWindow(hwnd, GW_OWNER) : nullptr;
}

HWND ParentOf(HWND hwnd) {
  // GetParent() on a WS_POPUP returns the *owner* — that made SoftSeat think
  // every Progman-owned fence was a child and fail IsAttached forever.
  if (!IsWindowAlive(hwnd)) {
    return nullptr;
  }
  if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) == 0) {
    return nullptr;
  }
  return GetParent(hwnd);
}

bool SetOwner(HWND hwnd, HWND owner) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  SetLastError(0);
  const LONG_PTR prev =
      SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
  if (prev == 0 && GetLastError() != 0 && owner != nullptr) {
    return false;
  }
  return true;
}

void ShowOverlayNoActivate(HWND hwnd) {
  if (!IsWindowAlive(hwnd)) {
    return;
  }
  if (IsIconic(hwnd)) {
    ShowWindow(hwnd, SW_RESTORE);
    return;
  }
  if (!IsWindowVisible(hwnd)) {
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  }
}

void EnsureTopLevelPopupStyle(HWND hwnd) {
  if (!IsWindowAlive(hwnd)) {
    return;
  }
  LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  if ((style & WS_CHILD) || !(style & WS_POPUP)) {
    style = (style & ~static_cast<LONG_PTR>(WS_CHILD)) | WS_POPUP;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
  }
}

// Soft-retarget owner without clearing it first. Detach→null blanks ULW.
bool SoftSeatToOwner(HWND hwnd, HWND owner, bool show) {
  if (!IsWindowAlive(hwnd) || !IsWindowAlive(owner)) {
    return false;
  }
  RECT screen{};
  if (!GetWindowRect(hwnd, &screen)) {
    return false;
  }
  // Migrate off a mistaken DefView-child seat (blank ULW on raised desktop).
  bool need_frame = false;
  if (ParentOf(hwnd)) {
    SetParent(hwnd, nullptr);
    need_frame = true;
  }
  const LONG_PTR style_before = GetWindowLongPtrW(hwnd, GWL_STYLE);
  EnsureTopLevelPopupStyle(hwnd);
  if (GetWindowLongPtrW(hwnd, GWL_STYLE) != style_before) {
    need_frame = true;
  }
  if (OwnerOf(hwnd) != owner) {
    if (!SetOwner(hwnd, owner)) {
      return false;
    }
    need_frame = true;
  }
  // SWP_FRAMECHANGED on every SoftSeat used to wipe UpdateLayeredWindow pixels
  // (attached+visible but fully transparent — page bar still showed). Only
  // reframe when parent/style/owner actually changed.
  if (!need_frame && !show) {
    return OwnerOf(hwnd) == owner && !ParentOf(hwnd);
  }
  const int w = screen.right - screen.left;
  const int h = screen.bottom - screen.top;
  // SWP_NOREDRAW: FRAMECHANGED alone still retargets owner; skipping redraw
  // avoids an extra DWM clear of UpdateLayeredWindow pixels (pet/fence blank
  // after Peek-style Detach→SoftSeat). Caller must Present/RefreshLayer after.
  UINT flags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW;
  if (need_frame) {
    flags |= SWP_FRAMECHANGED;
  }
  if (show) {
    flags |= SWP_SHOWWINDOW;
  }
  SetWindowPos(hwnd, nullptr, screen.left, screen.top, w, h, flags);
  return OwnerOf(hwnd) == owner && !ParentOf(hwnd);
}

}  // namespace

void InvalidateDefViewCache() {
  std::lock_guard<std::mutex> lk(g_cache_mutex);
  g_cache = {};
  g_cache_tick = 0;
}

bool PollExplorerDesktopRebuildFor(HWND* tracked_defview) {
  if (!tracked_defview) {
    return false;
  }
  const DefViewHost host = FindDefViewHost();
  const HWND cur = host.defview;
  if (cur == nullptr) {
    return false;
  }
  if (*tracked_defview == nullptr) {
    *tracked_defview = cur;
    return false;
  }
  if (*tracked_defview != cur) {
    *tracked_defview = cur;
    return true;
  }
  return false;
}

bool PollExplorerDesktopRebuild() {
  const DefViewHost host = FindDefViewHost();
  const HWND cur = host.defview;
  if (cur == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lk(g_cache_mutex);
  if (g_tracked_defview == nullptr) {
    g_tracked_defview = cur;
    return false;
  }
  if (g_tracked_defview != cur) {
    g_tracked_defview = cur;
    return true;
  }
  return false;
}

DefViewHost FindDefViewHost() {
  const ULONGLONG now = GetTickCount64();
  {
    std::lock_guard<std::mutex> lk(g_cache_mutex);
    if (g_cache.host && g_cache.defview && now - g_cache_tick < kCacheTtlMs &&
        IsWindowAlive(g_cache.host) && IsWindowAlive(g_cache.defview)) {
      return g_cache;
    }
  }

  DefViewHost out{};
  HWND progman = FindWindowW(L"Progman", nullptr);
  if (progman) {
    HWND defview = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defview) {
      out.host = progman;
      out.defview = defview;
      std::lock_guard<std::mutex> lk(g_cache_mutex);
      g_cache = out;
      g_cache_tick = now;
      return out;
    }
  }

  HWND worker = nullptr;
  for (int i = 0; i < 64; ++i) {
    worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr);
    if (!worker) {
      break;
    }
    HWND defview = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defview) {
      out.host = worker;
      out.defview = defview;
      std::lock_guard<std::mutex> lk(g_cache_mutex);
      g_cache = out;
      g_cache_tick = now;
      return out;
    }
  }

  {
    std::lock_guard<std::mutex> lk(g_cache_mutex);
    g_cache = {};
    g_cache_tick = now;
  }
  return out;
}

bool IsWallpaperWorkerW(HWND hwnd) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  wchar_t cls[64] = {};
  if (GetClassNameW(hwnd, cls, 64) == 0) {
    return false;
  }
  if (wcscmp(cls, L"WorkerW") != 0) {
    return false;
  }
  return FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) == nullptr;
}

bool IsRaisedDesktopShell() {
  // Win11 24H2+ servicing: Progman created with WS_EX_NOREDIRECTIONBITMAP;
  // DefView is a layered child. GDI/ULW children of DefView go blank — seat
  // must stay top-level owned by Progman/WorkerW (never SetParent→DefView).
  HWND progman = FindWindowW(L"Progman", nullptr);
  if (!IsWindowAlive(progman)) {
    return false;
  }
  return (GetWindowLongPtrW(progman, GWL_EXSTYLE) &
          WS_EX_NOREDIRECTIONBITMAP) != 0;
}

void LogDesktopShellCompatProfile() {
  OSVERSIONINFOEXW vi{};
  vi.dwOSVersionInfoSize = sizeof(vi);
  // RtlGetVersion is honest on Win10+ (GetVersionEx is capped / lied).
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  DWORD major = 0;
  DWORD minor = 0;
  DWORD build = 0;
  if (ntdll) {
    auto rtl = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtl && rtl(&vi) == 0) {
      major = vi.dwMajorVersion;
      minor = vi.dwMinorVersion;
      build = vi.dwBuildNumber;
    }
  }
  const DefViewHost host = FindDefViewHost();
  wchar_t host_cls[64] = {};
  if (host.host) {
    GetClassNameW(host.host, host_cls, 64);
  }
  const bool raised = IsRaisedDesktopShell();
  const bool show_desk = IsShowDesktopActive();
  LogLine(L"[compat] os=%u.%u.%u raised_desktop=%d defview_host=%s "
          L"show_desktop=%d strategy=single-binary-runtime-branch",
          major, minor, build, raised ? 1 : 0,
          host_cls[0] ? host_cls : L"(none)", show_desk ? 1 : 0);
}

bool IsAttachedToDesktop(HWND hwnd, const DefViewHost* cached) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  DefViewHost host = cached ? *cached : FindDefViewHost();
  if (!host.host) {
    return false;
  }
  // Must be top-level owned by the DefView host — not a DefView child
  // (children blank under UpdateLayeredWindow on raised desktop).
  if (ParentOf(hwnd)) {
    return false;
  }
  const HWND owner = OwnerOf(hwnd);
  return owner == host.host || owner == host.defview;
}

bool SetOverlayScreenPos(HWND hwnd, int x, int y, int w, int h, UINT flags) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  HWND parent = ParentOf(hwnd);
  int cx = x;
  int cy = y;
  if (parent && !(flags & SWP_NOMOVE)) {
    POINT pt{x, y};
    if (ScreenToClient(parent, &pt)) {
      cx = pt.x;
      cy = pt.y;
    }
  }
  return SetWindowPos(hwnd, nullptr, cx, cy, w, h, flags | SWP_NOACTIVATE) !=
         FALSE;
}

bool MoveOverlayScreen(HWND hwnd, int x, int y) {
  return SetOverlayScreenPos(hwnd, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

bool UpdateOverlayLayered(HWND hwnd, HDC hdc_dst, const POINT* screen_origin,
                          const SIZE* size, HDC hdc_src, const POINT* ppt_src,
                          COLORREF key, BLENDFUNCTION* blend, DWORD flags) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  const POINT* ppt = screen_origin;
  if (ParentOf(hwnd)) {
    ppt = nullptr;
  }
  return UpdateLayeredWindow(hwnd, hdc_dst, const_cast<POINT*>(ppt),
                             const_cast<SIZE*>(size), hdc_src,
                             const_cast<POINT*>(ppt_src), key, blend,
                             flags) != FALSE;
}

bool AttachOverlayToDesktop(HWND hwnd, bool show) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  if (IsWallpaperWorkerW(OwnerOf(hwnd)) || IsWallpaperWorkerW(ParentOf(hwnd))) {
    DetachOverlayFromDesktop(hwnd);
  }

  const DefViewHost host = FindDefViewHost();
  if (!host.host || IsWallpaperWorkerW(host.host)) {
    return false;
  }

  if (IsAttachedToDesktop(hwnd, &host)) {
    // Raised desktop (24H2+): prefer Progman/WorkerW owner, not DefView —
    // DefView-owned seats were a migration leftover and can blank ULW.
    if (IsRaisedDesktopShell() && host.host &&
        OwnerOf(hwnd) == host.defview && host.defview != host.host) {
      SoftSeatToOwner(hwnd, host.host, show);
    }
    // Already seated: do not Raise on every Attach (Fences/Rainmeter keep
    // chrome quiet under open apps). Callers that need a band flip Raise
    // explicitly after show-desktop / burial recovery.
    if (show) {
      ShowOverlayNoActivate(hwnd);
    }
    return IsAttachedToDesktop(hwnd, &host);
  }

  if (!SoftSeatToOwner(hwnd, host.host, show)) {
    return false;
  }
  if (show) {
    RaiseOverlayInDesktopBand(hwnd);
    ShowOverlayNoActivate(hwnd);
  }
  return IsAttachedToDesktop(hwnd, &host);
}

bool ForceAttachOverlayToDesktop(HWND hwnd, bool show) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  InvalidateDefViewCache();
  if (IsWallpaperWorkerW(OwnerOf(hwnd)) || IsWallpaperWorkerW(ParentOf(hwnd)) ||
      ParentOf(hwnd)) {
    DetachOverlayFromDesktop(hwnd);
  }
  if (AttachOverlayToDesktop(hwnd, show)) {
    return true;
  }
  DetachOverlayFromDesktop(hwnd);
  return AttachOverlayToDesktop(hwnd, show);
}

bool IsExplorerDesktopForeground() {
  HWND fg = GetForegroundWindow();
  if (!IsWindowAlive(fg)) {
    return false;
  }
  // 若前台窗口属于本进程（如 DeskTidy 设置后台、提示框等），绝不是桌面
  DWORD fg_pid = 0;
  GetWindowThreadProcessId(fg, &fg_pid);
  if (fg_pid == GetCurrentProcessId()) {
    return false;
  }

  HWND cur = fg;
  for (int hop = 0; hop < 8 && IsWindowAlive(cur); ++hop) {
    wchar_t cls[64] = {};
    if (GetClassNameW(cur, cls, 64) > 0) {
      // Taskbar / XAML islands are never the desktop (Win10 tray + Win11
      // centered taskbar / Start).
      if (wcscmp(cls, L"Shell_TrayWnd") == 0 ||
          wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
          wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
          wcscmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") ==
              0) {
        return false;
      }
      // Only Progman / WorkerW / DefView count as desktop shell hosts.
      // SysListView32 / DirectUIHWND also appear inside Explorer folder
      // windows (Win10 + Win11) — requiring an ancestor host avoids treating
      // "open Folder" as show-desktop / band-lift.
      if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
          wcscmp(cls, L"SHELLDLL_DefView") == 0) {
        return true;
      }
    }
    // Climb real parent first (child SysListView32/DirectUI → DefView), then
    // owner. Avoid GetParent()'s owner-for-popup quirk via ParentOf().
    HWND parent = ParentOf(cur);
    if (!parent) {
      // WS_CHILD under DefView: ParentOf uses style bit; some shell children
      // still need GetAncestor when style is atypical.
      parent = GetAncestor(cur, GA_PARENT);
      if (parent == GetDesktopWindow()) {
        parent = nullptr;
      }
    }
    if (!parent) {
      parent = OwnerOf(cur);
    }
    cur = parent;
  }
  return false;
}

bool DetachOverlayFromDesktop(HWND hwnd) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  RECT rect{};
  GetWindowRect(hwnd, &rect);
  if (ParentOf(hwnd)) {
    SetParent(hwnd, nullptr);
  }
  EnsureTopLevelPopupStyle(hwnd);
  SetOwner(hwnd, nullptr);
  if (rect.right > rect.left && rect.bottom > rect.top) {
    SetWindowPos(hwnd, nullptr, rect.left, rect.top, rect.right - rect.left,
                 rect.bottom - rect.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  }
  return true;
}

void RaiseOverlayInDesktopBand(HWND hwnd, bool bring_above_peers);

void PlaceOverlayInDesktopBand(HWND hwnd, bool /*force*/) {
  RaiseOverlayInDesktopBand(hwnd);
}

// QueryDesktopBandState / IsShowDesktopActive / IsAppsForegroundQuiet
// are defined after IsShowDesktopActiveRaw below: all three read one
// 250ms-TTL sampled snapshot (AUDIT7 F3 guard/watch double-check).

namespace {

// A window can be WS_VISIBLE and still not be on screen: DWM "cloaks" windows
// it is not compositing (other virtual desktops, suspended UWP hosts, the
// TextInputHost overlay). IsWindowVisible() reports true for those, so any
// occlusion test that trusts it will see phantom full-screen covers.
bool IsWindowDwmCloaked(HWND hwnd) {
  using Fn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
  static Fn get_attr = reinterpret_cast<Fn>(
      GetProcAddress(GetModuleHandleW(L"dwmapi.dll"), "DwmGetWindowAttribute"));
  if (!get_attr || !hwnd) {
    return false;
  }
  DWORD cloaked = 0;
  // DWMWA_CLOAKED = 14
  if (FAILED(get_attr(hwnd, 14, &cloaked, sizeof(cloaked)))) {
    return false;
  }
  return cloaked != 0;
}

}  // namespace

namespace {
// Raw show-desktop walk. `explorer_fg` is passed in so the band
// sampler computes IsExplorerDesktopForeground once for both
// show_desktop and apps_quiet instead of once per question.
bool IsShowDesktopActiveRaw(bool explorer_fg) {
  const DefViewHost host = FindDefViewHost();
  if (!host.defview || !IsWindowAlive(host.defview)) {
    return false;
  }
  // Classic Win+D: shell marks DefView / Progman TOPMOST.
  if ((GetWindowLongPtrW(host.defview, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
    return true;
  }
  if (host.host &&
      (GetWindowLongPtrW(host.host, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
    return true;
  }
  // Modern Win10/11 often skips DefView TOPMOST. Do NOT equate Explorer FG
  // with show-desktop: clicking blank wallpaper focuses Progman while
  // APPWINDOWs stay above the band — Fences keeps overlays under those apps.
  // Only treat desktop FG as show-desktop when no restored non-shell window
  // sits above the DefView host (apps minimized / covered by Win+D).
  if (!explorer_fg) {
    HWND fg = GetForegroundWindow();
    if (fg && IsWindowAlive(fg)) {
      DWORD fg_pid = 0;
      GetWindowThreadProcessId(fg, &fg_pid);
      const bool own_desktop_overlay =
          (fg_pid == GetCurrentProcessId() && IsAttachedToDesktop(fg, &host));
      if (!own_desktop_overlay && !IsWindowDwmCloaked(fg) && !IsIconic(fg)) {
        wchar_t fg_cls[64] = {};
        GetClassNameW(fg, fg_cls, 64);
        if (wcscmp(fg_cls, L"Shell_TrayWnd") != 0 &&
            wcscmp(fg_cls, L"Shell_SecondaryTrayWnd") != 0) {
          return false;
        }
      }
    }
  }
  HWND anchor = host.host ? host.host : host.defview;
  if (!anchor || !IsWindowAlive(anchor)) {
    return false;
  }
  HWND cur = anchor;
  bool reached_top = false;
  for (int i = 0; i < 4096; ++i) {
    HWND prev = GetWindow(cur, GW_HWNDPREV);
    if (!prev || prev == cur) {
      reached_top = true;
      break;
    }
    cur = prev;
    // Skip windows that cannot be on screen. A *minimising* window is still
    // visible and non-zero for a few frames, so the zero-area check below
    // matters: without it the walk answers "the desktop is showing" while an
    // app is still on its way out, and the fence gets raised over that app.
    if (!IsWindowVisible(cur) || IsIconic(cur)) {
      continue;
    }
    RECT rc{};
    if (GetWindowRect(cur, &rc) &&
        (rc.right <= rc.left || rc.bottom <= rc.top)) {
      continue;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == GetCurrentProcessId() && IsAttachedToDesktop(cur, &host)) {
      continue;
    }
    wchar_t cls[64] = {};
    GetClassNameW(cur, cls, 64);
    if (wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Progman") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 ||
        wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
      continue;
    }
    // Visible per Win32 but not composited by DWM (other virtual desktop,
    // suspended UWP) — it cannot be covering the desktop.
    if (IsWindowDwmCloaked(cur)) {
      continue;
    }
    return false;
  }
  return reached_top;
}

// ---- Band-state sampling cache (AUDIT7 F3) --------------------------
// The restore/watch/guard passes asked show_desktop, apps_quiet and
// healthy (which itself asks show_desktop) as three separate Z-order
// walks in the same tick — and could get three different answers
// mid-transition, seating/skipping inconsistently. One sampling now
// feeds all of them for 250ms. Invalidation: foreground-window
// change, or a DefView/host TOPMOST flip (the classic Win+D signal,
// checked cheaply on every read), or InvalidateFullscreenCoverCache.
// The seat is still derived from actual Z-order per overlay; this
// cache only shares the band facts, it does not debounce the seat.
struct BandCache {
  bool valid = false;
  ULONGLONG tick = 0;
  HWND fg = nullptr;
  LONG_PTR defview_ex = 0;
  LONG_PTR host_ex = 0;
  DesktopBandState state;
};
BandCache g_band_cache;
constexpr ULONGLONG kBandCacheTtlMs = 250;

DesktopBandState SampleBandState() {
  const ULONGLONG now = GetTickCount64();
  const HWND fg = GetForegroundWindow();
  const DefViewHost host = FindDefViewHost();
  const LONG_PTR defview_ex =
      host.defview ? GetWindowLongPtrW(host.defview, GWL_EXSTYLE) : 0;
  const LONG_PTR host_ex =
      host.host ? GetWindowLongPtrW(host.host, GWL_EXSTYLE) : 0;
  if (g_band_cache.valid && now - g_band_cache.tick < kBandCacheTtlMs &&
      fg == g_band_cache.fg && defview_ex == g_band_cache.defview_ex &&
      host_ex == g_band_cache.host_ex) {
    return g_band_cache.state;
  }
  DesktopBandState state;
  // Both facts are queried independently: a cover must not mask
  // show-desktop, otherwise Win+D over a (dismissing) cover reports
  // "neither" and the overlays get sunk instead of lifted. The raise
  // branch checks the cover first, so an actual cover still wins.
  state.fullscreen_cover = HasVisibleFullscreenCover();
  const bool explorer_fg = IsExplorerDesktopForeground();
  state.show_desktop = IsShowDesktopActiveRaw(explorer_fg);
  // True when a normal application owns the foreground, i.e. the
  // desktop is NOT what the user is looking at. Derived from the
  // same sampling as show_desktop so the two can never disagree.
  // Win10 does not set DefView WS_EX_TOPMOST on Win+D (only some
  // Win11 builds do), so that flag alone cannot decide this — the
  // raw walk above is the real show-desktop question.
  state.apps_quiet = !explorer_fg && !state.show_desktop;
  g_band_cache.valid = true;
  g_band_cache.tick = now;
  g_band_cache.fg = fg;
  g_band_cache.defview_ex = defview_ex;
  g_band_cache.host_ex = host_ex;
  g_band_cache.state = state;
  return state;
}

void InvalidateBandCache() { g_band_cache.valid = false; }

}  // namespace

DesktopBandState QueryDesktopBandState() { return SampleBandState(); }

bool IsShowDesktopActive() { return SampleBandState().show_desktop; }

bool IsAppsForegroundQuiet() { return SampleBandState().apps_quiet; }

namespace {
bool IsShellFullscreenClass(HWND hwnd);

// Visible frame rect: DWM extended frame bounds exclude the invisible
// resize borders GetWindowRect includes on Win10/11, which would
// overstate coverage by ~7px per side. Fall back to GetWindowRect.
bool WindowFrameRect(HWND hwnd, RECT* out) {
  using Fn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
  static Fn get_attr = reinterpret_cast<Fn>(
      GetProcAddress(GetModuleHandleW(L"dwmapi.dll"),
                     "DwmGetWindowAttribute"));
  if (get_attr) {
    RECT rc{};
    // DWMWA_EXTENDED_FRAME_BOUNDS = 9
    if (SUCCEEDED(get_attr(hwnd, 9, &rc, sizeof(rc))) &&
        rc.right > rc.left && rc.bottom > rc.top) {
      *out = rc;
      return true;
    }
  }
  return GetWindowRect(hwnd, out) != FALSE;
}
}  // namespace

bool QueryPetOcclusionRatio(HWND self, const std::vector<RECT>& targets,
                            double* ratio_out) {
  if (!ratio_out || !IsWindowAlive(self) || targets.empty()) {
    return false;
  }
  std::vector<pettick::Rect> tgt;
  RECT bbox{};
  bool have_bbox = false;
  for (const RECT& r : targets) {
    if (r.right <= r.left || r.bottom <= r.top) continue;
    tgt.push_back({static_cast<int>(r.left), static_cast<int>(r.top),
                   static_cast<int>(r.right), static_cast<int>(r.bottom)});
    if (!have_bbox) {
      bbox = r;
      have_bbox = true;
    } else {
      bbox.left = (std::min)(bbox.left, r.left);
      bbox.top = (std::min)(bbox.top, r.top);
      bbox.right = (std::max)(bbox.right, r.right);
      bbox.bottom = (std::max)(bbox.bottom, r.bottom);
    }
  }
  if (tgt.empty()) {
    return false;
  }
  const DWORD own_pid = GetCurrentProcessId();
  std::vector<pettick::Rect> occluders;
  int walked = 0;
  for (HWND cur = GetWindow(self, GW_HWNDPREV); cur;
       cur = GetWindow(cur, GW_HWNDPREV)) {
    if (++walked > 512) {
      return false;  // pathological desktop: fall back to the proxy
    }
    if (!IsWindowVisible(cur) || IsIconic(cur)) {
      continue;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == own_pid) {
      continue;  // our own fences/dock/cluster never occlude the pet
    }
    RECT rc{};
    if (!WindowFrameRect(cur, &rc) || rc.right <= rc.left ||
        rc.bottom <= rc.top) {
      continue;
    }
    if (rc.right <= bbox.left || rc.left >= bbox.right ||
        rc.bottom <= bbox.top || rc.top >= bbox.bottom) {
      continue;  // cannot cover any target pixel
    }
    if (IsShellFullscreenClass(cur) || IsWindowDwmCloaked(cur)) {
      continue;
    }
    // 跳过点击穿透或透明/半透明分层覆盖窗（游戏覆层、字幕、输入法透明窗等），
    // 避免肉眼可见的宠物被误判为 100% 遮挡而停绘。
    const LONG_PTR ex = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((ex & WS_EX_TRANSPARENT) != 0) {
      continue;
    }
    if ((ex & WS_EX_LAYERED) != 0) {
      BYTE alpha = 255;
      DWORD lwa_flags = 0;
      if (GetLayeredWindowAttributes(cur, nullptr, &alpha, &lwa_flags)) {
        if ((lwa_flags & LWA_ALPHA) != 0 && alpha < 240) {
          continue;
        }
      }
    }
    occluders.push_back({static_cast<int>(rc.left),
                         static_cast<int>(rc.top),
                         static_cast<int>(rc.right),
                         static_cast<int>(rc.bottom)});
    if (occluders.size() > 64) {
      return false;
    }
  }
  *ratio_out = pettick::CoveredRatio(tgt, occluders);
  return true;
}

namespace {

// One restore pass raises N overlays; reuse the same "window above DefView"
// answer for ~80ms so we do not walk Z-order once per fence/pet/page-bar.
HWND g_above_cache = nullptr;
HWND g_above_host = nullptr;
ULONGLONG g_above_tick = 0;
constexpr ULONGLONG kAboveCacheTtlMs = 80;

struct MonitorCoverCacheEntry {
  HMONITOR mon = nullptr;
  HWND hwnd = nullptr;
  ULONGLONG tick = 0;
};
std::vector<MonitorCoverCacheEntry> g_cover_mon_cache;
HWND g_cover_cache = nullptr;
HWND g_cover_fg_cache = nullptr;
ULONGLONG g_cover_tick = 0;
bool g_cover_valid = false;
constexpr ULONGLONG kCoverCacheTtlMs = 1500;
// Window we just asked to minimize (Win+D over a cover). Ignored as a cover
// until the animation lands, bounded by kCoverDismissGraceMs.
HWND g_cover_dismissing = nullptr;
ULONGLONG g_cover_dismiss_tick = 0;
constexpr ULONGLONG kCoverDismissGraceMs = 1500;

bool IsShellFullscreenClass(HWND hwnd);

bool AlreadyStackedAfter(HWND hwnd, HWND insert_after,
                         bool allow_peers_above = true) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  if (insert_after == HWND_TOP) {
    // 必须同时确认当前窗口确实在桌面宿主之上（否则被埋在 Progman 下方时会误判为已就位）。
    if (!IsOverlayAboveDefView(hwnd)) {
      return false;
    }
    const DWORD own_pid = GetCurrentProcessId();
    const DefViewHost dv = FindDefViewHost();
    for (HWND cur = GetWindow(hwnd, GW_HWNDPREV); cur;
         cur = GetWindow(cur, GW_HWNDPREV)) {
      if (!IsWindowVisible(cur) || IsIconic(cur) || IsWindowDwmCloaked(cur) ||
          IsShellFullscreenClass(cur)) {
        continue;
      }
      const LONG_PTR ex = GetWindowLongPtrW(cur, GWL_EXSTYLE);
      if ((ex & WS_EX_TOPMOST) != 0) {
        continue;  // taskbar band — above us by design
      }
      DWORD cur_pid = 0;
      GetWindowThreadProcessId(cur, &cur_pid);
      if (allow_peers_above && cur_pid == own_pid &&
          IsAttachedToDesktop(cur, &dv)) {
        continue;  // 同进程桌面覆盖层彼此在桌面带内共存，避免互相抢栈重排
      }
      return false;  // a normal window (or peer overlay when bring_above_peers) is in front
    }
    return true;
  }
  if (insert_after == HWND_BOTTOM) {
    return GetWindow(hwnd, GW_HWNDNEXT) == nullptr;
  }
  if (!insert_after || !IsWindow(insert_after)) {
    return false;
  }
  if (!IsWindowVisible(hwnd)) {
    return false;
  }
  // SetWindowPos(hwnd, X) places hwnd AFTER (behind) X, so X is immediately
  // above hwnd (GW_HWNDPREV). Allow other same-process desktop overlays
  // between hwnd and X so N overlays don't thrash each other — unless the
  // caller explicitly requires sitting above peer overlays (e.g. TOTP popup).
  const DWORD own_pid = GetCurrentProcessId();
  auto is_peer_overlay = [own_pid](HWND w) -> bool {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == own_pid && IsAttachedToDesktop(w);
  };
  {
    HWND cur = GetWindow(hwnd, GW_HWNDPREV);
    for (int hops = 0; cur && hops < 32; ++hops) {
      if (cur == insert_after) {
        return true;
      }
      if (!allow_peers_above || !is_peer_overlay(cur)) {
        break;
      }
      cur = GetWindow(cur, GW_HWNDPREV);
    }
  }
  if (insert_after == OwnerOf(hwnd)) {
    HWND cur = GetWindow(hwnd, GW_HWNDNEXT);
    for (int hops = 0; cur && hops < 32; ++hops) {
      if (cur == insert_after) {
        return true;
      }
      if (!allow_peers_above || !is_peer_overlay(cur)) {
        break;
      }
      cur = GetWindow(cur, GW_HWNDNEXT);
    }
  }
  return false;
}

bool CoversMonitorRect(HWND hwnd, const RECT& mon) {
  RECT wr{};
  if (!GetWindowRect(hwnd, &wr)) {
    return false;
  }
  constexpr int kTol = 8;
  return (wr.right - wr.left) > 0 && (wr.bottom - wr.top) > 0 &&
         wr.left <= mon.left + kTol && wr.top <= mon.top + kTol &&
         wr.right >= mon.right - kTol && wr.bottom >= mon.bottom - kTol;
}

bool IsShellFullscreenClass(HWND hwnd) {
  wchar_t cls[128]{};
  GetClassNameW(hwnd, cls, 128);
  return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
         wcscmp(cls, L"SHELLDLL_DefView") == 0 ||
         wcscmp(cls, L"SysListView32") == 0 ||
         wcscmp(cls, L"DirectUIHWND") == 0 ||
         wcscmp(cls, L"Shell_TrayWnd") == 0 ||
         wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
         wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
         wcscmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") == 0 ||
         wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0;
}

struct CoverEnumCtx {
  RECT mon{};
  DWORD own_pid = 0;
  HWND found = nullptr;
};

BOOL CALLBACK EnumFullscreenCoverProc(HWND hwnd, LPARAM lp) {
  auto* ctx = reinterpret_cast<CoverEnumCtx*>(lp);
  if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
    return TRUE;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == ctx->own_pid) {
    return TRUE;
  }
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if (ex & WS_EX_TOOLWINDOW) {
    return TRUE;
  }
  // 先做极快的本地矩形覆盖判断，仅对真正铺满屏幕的极少数窗口再查类名和跨进程 DWM Cloaked。
  if (!CoversMonitorRect(hwnd, ctx->mon)) {
    return TRUE;
  }
  if (IsShellFullscreenClass(hwnd) || IsWindowDwmCloaked(hwnd)) {
    return TRUE;
  }
  ctx->found = hwnd;
  return FALSE;
}

}  // namespace

namespace {

HWND FindFullscreenCoverForMonitor(HMONITOR mon) {
  if (!mon) {
    return nullptr;
  }
  const ULONGLONG now = GetTickCount64();
  const HWND fg = GetForegroundWindow();
  // 前台窗口变化时失效旧缓存，避免双屏切换应用后 1.5s 内失明/误冻结。
  if (fg != g_cover_fg_cache) {
    g_cover_mon_cache.clear();
    g_cover_valid = false;
    g_cover_fg_cache = fg;
  }
  for (const auto& entry : g_cover_mon_cache) {
    if (entry.mon == mon && now - entry.tick < kCoverCacheTtlMs &&
        (!entry.hwnd ||
         (IsWindow(entry.hwnd) && IsWindowVisible(entry.hwnd) &&
          !IsIconic(entry.hwnd)))) {
      return entry.hwnd;
    }
  }
  MONITORINFO mi{sizeof(mi)};
  if (!GetMonitorInfoW(mon, &mi)) {
    return nullptr;
  }
  HWND found = nullptr;
  const DWORD own_pid = GetCurrentProcessId();
  if (fg && IsWindowVisible(fg) && !IsIconic(fg) &&
      MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) == mon) {
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    const LONG_PTR fg_ex = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (fg_pid != own_pid && (fg_ex & WS_EX_TOOLWINDOW) == 0 &&
        CoversMonitorRect(fg, mi.rcMonitor) && !IsShellFullscreenClass(fg) &&
        !IsWindowDwmCloaked(fg)) {
      found = fg;
    }
  }
  if (!found) {
    CoverEnumCtx ctx;
    ctx.mon = mi.rcMonitor;
    ctx.own_pid = own_pid;
    EnumWindows(EnumFullscreenCoverProc, reinterpret_cast<LPARAM>(&ctx));
    found = ctx.found;
  }
  bool updated = false;
  for (auto& entry : g_cover_mon_cache) {
    if (entry.mon == mon) {
      entry.hwnd = found;
      entry.tick = now;
      updated = true;
      break;
    }
  }
  if (!updated) {
    g_cover_mon_cache.push_back(MonitorCoverCacheEntry{mon, found, now});
  }
  return found;
}

}  // namespace

HWND FindFullscreenCoverWindow() {
  HWND fg = GetForegroundWindow();
  HMONITOR mon = MonitorFromWindow(fg ? fg : GetDesktopWindow(),
                                   MONITOR_DEFAULTTONEAREST);
  HWND cover = FindFullscreenCoverForMonitor(mon);
  g_cover_cache = cover;
  g_cover_valid = true;
  g_cover_tick = GetTickCount64();
  return cover;
}

bool HasVisibleFullscreenCover() {
  if (IsCoverBeingDismissed()) {
    return false;
  }
  HWND cover = FindFullscreenCoverWindow();
  return cover != nullptr && IsWindowVisible(cover) && !IsIconic(cover);
}

namespace {
bool g_balanced_game_mode = true;
}

void SetBalancedGameModeEnabled(bool enabled) {
  g_balanced_game_mode = enabled;
}

bool IsBalancedGameModeSuspended() {
  if (!g_balanced_game_mode) {
    return false;
  }
  return HasVisibleFullscreenCover();
}

bool SystemReducedMotion() {
  static bool cached_reduced = false;
  static ULONGLONG cached_tick = 0;
  const ULONGLONG now = GetTickCount64();
  if (cached_tick != 0 && now - cached_tick < 1000) {
    return cached_reduced;
  }
  BOOL animations = TRUE;
  if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0)) {
    cached_reduced = animations == FALSE;
  } else {
    cached_reduced = false;  // unknown: keep the designed motion
  }
  cached_tick = now;
  return cached_reduced;
}

void InvalidateFullscreenCoverCache() {
  InvalidateBandCache();
  const HWND prev = g_cover_cache;
  g_cover_mon_cache.clear();
  g_cover_valid = false;
  g_cover_tick = 0;
  g_cover_cache = nullptr;
  if (prev && IsWindow(prev)) {
    g_cover_dismissing = prev;
    g_cover_dismiss_tick = GetTickCount64();
  }
}

bool IsCoverBeingDismissed() {
  if (!g_cover_dismissing) {
    return false;
  }
  const ULONGLONG now = GetTickCount64();
  // Bounded: a window that refuses to minimize must not stay ignored forever.
  if (now - g_cover_dismiss_tick > kCoverDismissGraceMs ||
      !IsWindowAlive(g_cover_dismissing) || IsIconic(g_cover_dismissing)) {
    g_cover_dismissing = nullptr;
    return false;
  }
  return true;
}

bool FilterDesktopChromeSysCommand(WPARAM wparam) {
  return (wparam & 0xFFF0) == SC_MINIMIZE;
}

bool FilterDesktopChromeWindowPosChanging(WINDOWPOS* wp) {
  if (!wp) {
    return false;
  }
  if (!(wp->flags & SWP_NOMOVE) && (wp->x <= -16000 || wp->y <= -16000)) {
    // Block the off-screen park (Win+D minimize) — and strip SWP_SHOWWINDOW
    // with it (AUDIT2/3 A1): WarmLayerOffscreen shows a hidden fence at
    // -32000 to warm its layered surface, and with the move blocked the
    // show landed at the real seat, making a hidden fence visible. The
    // warm-up's own "still off-screen ⇒ hide again" rollback then never
    // fired because the position had not changed.
    wp->flags |= SWP_NOMOVE | SWP_NOSIZE;
    wp->flags &= ~static_cast<UINT>(SWP_SHOWWINDOW);
    return true;
  }
  return false;
}

void RaiseOverlayInDesktopBand(HWND hwnd, bool bring_above_peers) {
  RaiseOverlayInDesktopBandWith(hwnd, QueryDesktopBandState(),
                                bring_above_peers);
}

void RaiseOverlayInDesktopBandWith(HWND hwnd, const DesktopBandState& state,
                                   bool bring_above_peers) {
  if (!IsWindowAlive(hwnd)) {
    return;
  }
  DefViewHost host = FindDefViewHost();
  if (IsWallpaperWorkerW(OwnerOf(hwnd)) || IsWallpaperWorkerW(ParentOf(hwnd)) ||
      ParentOf(hwnd)) {
    DetachOverlayFromDesktop(hwnd);
    InvalidateDefViewCache();
    host = FindDefViewHost();
  }
  if (!host.host || IsWallpaperWorkerW(host.host)) {
    InvalidateDefViewCache();
    host = FindDefViewHost();
    if (!host.host || IsWallpaperWorkerW(host.host)) {
      return;
    }
  }

  const bool want_show =
      IsWindowVisible(hwnd) != FALSE && IsIconic(hwnd) == FALSE;
  if (!IsAttachedToDesktop(hwnd, &host)) {
    if (!SoftSeatToOwner(hwnd, host.host, want_show)) {
      return;
    }
  }

  const UINT flags = kSwpNoMoveNoSizeNoActivate | SWP_NOREDRAW;
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  const bool self_topmost = (ex & WS_EX_TOPMOST) != 0;

  // Root architectural invariant: Desktop overlays MUST NEVER be WS_EX_TOPMOST.
  // The Taskbar (Shell_TrayWnd) is WS_EX_TOPMOST; elevating desktop overlays to TOPMOST
  // causes them to sit above the taskbar and swallow mouse events.
  if (self_topmost) {
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
  }
  // A visible fullscreen cover (game / video / fullscreen browser) owns its
  // own monitor: only overlays on that same monitor sink directly behind the
  // cover window (never behind host.host, which buries them behind wallpaper
  // on Win11 24H2, and never sinking overlays sitting on other monitors).
  HWND insert_after = HWND_BOTTOM;
  HWND same_mon_cover = nullptr;
  if (state.fullscreen_cover) {
    // 按覆盖层自身所在显示器独立查询全屏覆盖窗，避免双屏点击副屏时主屏全屏检测失明。
    HMONITOR self_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    HWND cover = FindFullscreenCoverForMonitor(self_mon);
    if (cover && IsWindow(cover)) {
      same_mon_cover = cover;
    }
  }
  if (same_mon_cover) {
    insert_after = same_mon_cover;
  } else {
    // One rule for the desktop band, regardless of show-desktop state:
    //
    //   1. Stay ABOVE DefView — otherwise the desktop surface (wallpaper +
    //      icons) covers the overlay and it is invisible.
    //   2. Stay BELOW a real foreground app — fences belong under APPWINDOWs.
    //
    // Both used to be separate branches keyed on IsShowDesktopActive(), which
    // is a lagging heuristic: it only turns true after the Win+D animation
    // finishes. During that gap the code took the "apps in front" branch and
    // re-seated the overlay behind the app, so the fence visibly vanished and
    // then reappeared. Deriving the seat from the actual Z-order removes the
    // dependency on that timing entirely.
    //
    // SetWindowPos(hwnd, X) places hwnd IN FRONT OF X in Z order (verified by
    // experiment: after SetWindowPos(fence, progman) the fence's GW_HWNDNEXT is
    // progman's own NEXT, i.e. the fence went directly above progman). So X is
    // the window that ends up directly BELOW the overlay.
    //
    // The seat must be "just above the desktop host". Anchor on the TOP-LEVEL
    // host (Progman / WorkerW), never DefView: DefView is a CHILD of the host,
    // so GetWindow(defview, GW_HWNDPREV) walks the host's child list instead of
    // the top-level Z order.
    //
    // The host itself is NOT a usable anchor — it is a full-screen opaque
    // surface. Seating the overlay directly in front of it still leaves the
    // overlay covered by any window between them, and after Win+D the host is a
    // WorkerW that Explorer has just raised over Progman. What we need is the
    // host's front neighbour: the window that sits directly above the desktop.
    //
    // When nothing is above the host (apps minimised by Win+D), that neighbour
    // is null. Overlays belong directly above the desktop host (Progman/WorkerW),
    // NEVER global HWND_TOP — elevating to HWND_TOP puts the overlays above all
    // normal application windows, so switching back from Win+D to an app leaves
    // fences covering the app!
    HWND host_top = host.host ? host.host : (host.defview ? host.defview : nullptr);
    HWND cur = host_top ? GetWindow(host_top, GW_HWNDPREV) : nullptr;
    HWND found = nullptr;
    const DWORD own_pid = GetCurrentProcessId();
    // Skip shell UI, invisible/minimized/cloaked ghost windows, WS_EX_TOPMOST
    // windows (inserting a non-topmost window after a topmost one lifts it to
    // HWND_TOP!) and same-process desktop overlays.
    for (int hops = 0; cur && hops < 4096; ++hops) {
      if (cur == hwnd || !IsWindowVisible(cur) || IsIconic(cur)) {
        cur = GetWindow(cur, GW_HWNDPREV);
        continue;
      }
      const LONG_PTR cur_ex = GetWindowLongPtrW(cur, GWL_EXSTYLE);
      if ((cur_ex & WS_EX_TOPMOST) != 0) {
        cur = GetWindow(cur, GW_HWNDPREV);
        continue;
      }
      DWORD cur_pid = 0;
      GetWindowThreadProcessId(cur, &cur_pid);
      if (cur_pid == own_pid && IsAttachedToDesktop(cur, &host)) {
        cur = GetWindow(cur, GW_HWNDPREV);
        continue;
      }
      if (IsShellFullscreenClass(cur) || IsWindowDwmCloaked(cur)) {
        cur = GetWindow(cur, GW_HWNDPREV);
        continue;
      }
      wchar_t fc[64] = {};
      GetClassNameW(cur, fc, 64);
      if (wcscmp(fc, L"tooltips_class32") == 0 ||
          wcscmp(fc, L"MultitaskingViewFrame") == 0) {
        cur = GetWindow(cur, GW_HWNDPREV);
        continue;
      }
      found = cur;
      break;
    }
    // 关键 Z-Order 不变量：
    // - 当桌面宿主上方存在可见普通应用窗口（found != nullptr）时，插入到 found 之后，
    //   保证分区严格位于所有应用窗口下方、桌面宿主上方。
    // - 当桌面宿主上方不存在任何可见普通应用窗口（found == nullptr，纯桌面 / Win+D）时，
    //   不能传 host_top（SetWindowPos(hwnd, Progman) 语义是把窗口放到 Progman 后面，
    //   在 Win11 24H2 raised desktop 下会导致刚切出的分页分区被埋到壁纸后面不可见！），
    //   此时应使用 HWND_TOP（仅在非置顶层顶部，严格位于 WS_EX_TOPMOST 任务栏之下、
    //   Progman 之上，且已证明当前无普通应用窗口可遮挡）。
    insert_after = found ? found : HWND_TOP;
    // Deliberately NO "foreground app wins" override here.
    //
    // The overlay lives in the desktop band; a normal app window is above that
    // whole band by construction, so the fence is already hidden behind it
    // without any help. Chasing the foreground window made the seat MOVE every
    // time focus changed: at boot Chrome was foreground so the fence sat behind
    // Chrome, and the first Win+D then had to move it to the desktop band — a
    // Z-order change that forces DWM to re-composite the layered surface, which
    // is the flicker the user sees only on the FIRST Win+D (later presses find
    // the seat already correct and do nothing).
  }
  // Skip no-op restacks: many open apps + N overlays × settle ticks used to
  // thrash DWM and make window drags feel stuck.
  if (!AlreadyStackedAfter(hwnd, insert_after,
                           /*allow_peers_above=*/!bring_above_peers)) {
    SetWindowPos(hwnd, insert_after, 0, 0, 0, 0, flags);
  }
  if (want_show) {
    ShowOverlayNoActivate(hwnd);
  }
}

bool IsOverlayAboveDefView(HWND hwnd, const DefViewHost* cached) {
  if (!IsWindowAlive(hwnd)) {
    return false;
  }
  const DefViewHost host = cached ? *cached : FindDefViewHost();
  if (!host.defview || !host.host) {
    return true;
  }
  if (!IsAttachedToDesktop(hwnd, &host)) {
    return false;
  }
  if (IsWallpaperWorkerW(OwnerOf(hwnd)) || IsWallpaperWorkerW(ParentOf(hwnd))) {
    return false;
  }
  if (IsIconic(hwnd)) {
    return false;
  }
  // Does a window actually cover this overlay?
  //
  // Do NOT decide by class-name blacklist. The shell spawns an endless supply
  // of helper windows (DummyDWMListenerWindow, MSCTFIME, TextInputHost, …)
  // that are top-level and "visible" yet render nothing; enumerating them by
  // name is unwinnable and made this check report "buried" forever, so the
  // band restore looped without ever reaching a healthy state.
  //
  // Judge by what occlusion means: a visible window, from another process,
  // with a real rectangle that intersects the overlay. DefView itself and the
  // taskbar are expected neighbours, not occluders.
  RECT self_rc{};
  if (!GetWindowRect(hwnd, &self_rc)) {
    return false;
  }
  // NOTE: this predicate deliberately does NOT special-case "desktop not
  // showing". It answers exactly one question — is this overlay's Z order above
  // DefView right now. Returning healthy while a fullscreen switcher covered
  // the desktop made the health check report success without looking at Z order
  // at all, which is the failure mode that hid buried fences. Callers that must
  // not repair during a switcher gate on QueryDesktopBandState() themselves.
  // 1) Walk DOWN (GW_HWNDNEXT) to verify the desktop host sits behind us.
  // If we reach the bottom without seeing host.defview / host.host, the
  // overlay is buried behind the desktop surface.
  bool above_desktop = false;
  for (HWND cur = GetWindow(hwnd, GW_HWNDNEXT); cur;
       cur = GetWindow(cur, GW_HWNDNEXT)) {
    if (cur == host.defview || cur == host.host) {
      above_desktop = true;
      break;
    }
  }
  if (!above_desktop) {
    return false;
  }
  // 2) Walk UP (GW_HWNDPREV) to check whether a real desktop-surface sibling
  // (e.g. another WorkerW or stray shell host) is covering the overlay.
  const DWORD own_pid = GetCurrentProcessId();
  for (HWND cur = GetWindow(hwnd, GW_HWNDPREV); cur;
       cur = GetWindow(cur, GW_HWNDPREV)) {
    if (cur == host.defview || cur == host.host) {
      return false;  // desktop host sits above us
    }
    if (!IsWindowVisible(cur) || IsIconic(cur)) {
      continue;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == own_pid) {
      continue;
    }
    wchar_t cls[64] = {};
    GetClassNameW(cur, cls, 64);
    // Only consider WorkerW/Progman desktop shells as burial occluders; normal
    // user application windows are supposed to sit above desktop overlays.
    if (wcscmp(cls, L"WorkerW") != 0 && wcscmp(cls, L"Progman") != 0) {
      continue;
    }
    RECT rc{};
    if (!GetWindowRect(cur, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
      continue;
    }
    if (rc.right <= self_rc.left || rc.left >= self_rc.right ||
        rc.bottom <= self_rc.top || rc.top >= self_rc.bottom) {
      continue;
    }
    if (IsWindowDwmCloaked(cur)) {
      continue;
    }
    return false;  // a desktop WorkerW/Progman covers the overlay
  }
  return true;
}

void OverlayWindowBatch::Hide(HWND hwnd) {
  if (!IsWindowAlive(hwnd)) {
    return;
  }
  items_.push_back(Item{kHide, hwnd, 0, 0, 0, 0});
}

void OverlayWindowBatch::Show(HWND hwnd) {
  if (!IsWindowAlive(hwnd)) {
    return;
  }
  items_.push_back(Item{kShow, hwnd, 0, 0, 0, 0});
}

void OverlayWindowBatch::Commit() {
  std::vector<Item> items = std::move(items_);
  items_.clear();
  if (items.empty()) {
    return;
  }
  // Fences-class 无闪烁切换：Show 优先于 Move，Hide 最后执行，避免新窗口出现前露出桌面底色
  std::stable_sort(items.begin(), items.end(),
                   [](const Item& a, const Item& b) {
                     const int oa = a.op == kShow ? 0 : (a.op == kMove ? 1 : 2);
                     const int ob = b.op == kShow ? 0 : (b.op == kMove ? 1 : 2);
                     if (oa != ob) {
                       return oa < ob;
                     }
                     return reinterpret_cast<uintptr_t>(a.hwnd) <
                            reinterpret_cast<uintptr_t>(b.hwnd);
                   });

  for (auto& it : items) {
    if (it.op != kMove) {
      continue;
    }
    HWND parent = ParentOf(it.hwnd);
    if (parent) {
      POINT pt{it.x, it.y};
      if (ScreenToClient(parent, &pt)) {
        it.x = pt.x;
        it.y = pt.y;
      }
    }
  }

  auto flags_for = [](Op op) -> UINT {
    const UINT base = SWP_NOZORDER | SWP_NOACTIVATE;
    if (op == kHide) {
      // Soft-park: keep UpdateLayeredWindow pixels. SWP_NOCOPYBITS used to
      // discard the buffer so every page switch cold-painted every fence.
      return base | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW | SWP_NOREDRAW;
    }
    if (op == kShow) {
      return base | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW;
    }
    return base | SWP_NOREDRAW | SWP_NOCOPYBITS;
  };

  auto apply_one = [&](const Item& it) {
    SetWindowPos(it.hwnd, nullptr, it.x, it.y, it.w, it.h, flags_for(it.op));
  };

  HDWP hdwp = BeginDeferWindowPos(static_cast<int>(items.size()));
  if (!hdwp) {
    for (const auto& it : items) {
      apply_one(it);
    }
    return;
  }
  for (const auto& it : items) {
    hdwp = DeferWindowPos(hdwp, it.hwnd, nullptr, it.x, it.y, it.w, it.h,
                          flags_for(it.op));
    if (!hdwp) {
      for (const auto& it2 : items) {
        apply_one(it2);
      }
      return;
    }
  }
  EndDeferWindowPos(hdwp);
}
