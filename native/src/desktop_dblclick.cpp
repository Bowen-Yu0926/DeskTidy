#include "desktop_dblclick.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace {

HHOOK g_mouse_hook = nullptr;
HHOOK g_key_hook = nullptr;
HWND g_notify = nullptr;
UINT g_msg = 0;
UINT g_down_msg = 0;
UINT g_paste_msg = 0;
UINT g_blank_rclick_msg = 0;
UINT g_rubber_move_msg = 0;
UINT g_rubber_up_msg = 0;
bool g_rubber_dragging = false;
bool g_rubber_moved = false;
POINT g_rubber_origin{-1, -1};
DWORD g_last_rubber_move_ms = 0;
// Matches PublicHost::kDragThreshold so the hook and the host agree on when a
// press has become a drag.
constexpr int kRubberThreshold = 6;
bool g_organized_blank_menu = false;
DWORD g_last_fire_ms = 0;
DWORD g_last_down_ms = 0;
DWORD g_last_paste_ms = 0;
DWORD g_last_blank_rclick_ms = 0;
POINT g_last_rclick{-1, -1};
ULONGLONG g_last_rclick_tick = 0;
HWND g_popup_menu_owner = nullptr;

bool IsPointOnWin32Menu(POINT pt) {
  HWND hit = WindowFromPoint(pt);
  wchar_t cls[64]{};
  for (HWND cur = hit; cur; cur = GetParent(cur)) {
    cls[0] = 0;
    GetClassNameW(cur, cls, 64);
    if (wcscmp(cls, L"#32768") == 0) {
      return true;
    }
  }
  return false;
}

bool IsOwnOverlay(HWND hwnd) {
  wchar_t cls[128]{};
  // GA_PARENT, not GetParent: for a top-level popup GetParent returns the
  // OWNER. Our desktop-band overlays are owned by Progman/WorkerW, so
  // walking GetParent from e.g. the TOTP card reaches Progman and the
  // click gets misread as a desktop-blank click (which hid the card the
  // moment it was clicked). The class prefix is "DeskTidy", not
  // "DeskTidyNative": DeskTidyTotpCard broke the narrower convention.
  for (HWND cur = hwnd; cur; cur = GetAncestor(cur, GA_PARENT)) {
    cls[0] = 0;
    GetClassNameW(cur, cls, 128);
    if (wcsncmp(cls, L"DeskTidy", 8) == 0) {
      return true;
    }
  }
  return false;
}

bool ClassIsTaskbarHost(const wchar_t* cls) {
  return wcscmp(cls, L"Shell_TrayWnd") == 0 ||
         wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
         wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0;
}

bool ClassIsDesktop(const wchar_t* cls) {
  return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
         wcscmp(cls, L"SHELLDLL_DefView") == 0;
}

DWORD g_last_blank_click_ms = 0;
POINT g_last_blank_click_pt = {0, 0};

LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wparam, LPARAM lparam) {
  if (code == HC_ACTION) {
    const auto* info = reinterpret_cast<MSLLHOOKSTRUCT*>(lparam);
    if (info) {
      if (g_popup_menu_owner && IsWindow(g_popup_menu_owner)) {
        if (wparam == WM_LBUTTONDOWN || wparam == WM_RBUTTONDOWN ||
            wparam == WM_MBUTTONDOWN || wparam == WM_XBUTTONDOWN) {
          if (!IsPointOnWin32Menu(info->pt)) {
            PostMessageW(g_popup_menu_owner, WM_CANCELMODE, 0, 0);
            return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
          }
        }
      }
      // Record desktop-background right-clicks (for shell-verb new-fence position).
      // Never swallow desktop right-clicks: let Windows Explorer host its full
      // native desktop menu (View / Sort / Refresh / Display / Personalize / New)
      // and manage its dismiss lifecycle naturally.
      if (wparam == WM_RBUTTONUP && IsDesktopBlankPoint(info->pt.x, info->pt.y)) {
        g_last_rclick = info->pt;
        g_last_rclick_tick = GetTickCount64();
      }
      // Blank desktop (DefView / Progman). Also used when the transparent
      // listview sits above a fence: click never reaches the fence HWND, so
      // deselection must be driven from this hook (Explorer / Fences parity).
      if (wparam == WM_LBUTTONDOWN && g_notify && IsWindow(g_notify) &&
          IsDesktopBlankPoint(info->pt.x, info->pt.y)) {
        const DWORD now = GetTickCount();
        // WH_MOUSE_LL never delivers WM_LBUTTONDBLCLK; synthesize double-click
        // from two consecutive blank-desktop WM_LBUTTONDOWN events.
        const UINT dbl_ms = GetDoubleClickTime();
        const int dbl_dx = (std::max)(4, GetSystemMetrics(SM_CXDOUBLECLK));
        const int dbl_dy = (std::max)(4, GetSystemMetrics(SM_CYDOUBLECLK));
        const bool is_dbl =
            g_last_blank_click_ms != 0 &&
            (now - g_last_blank_click_ms) <= dbl_ms &&
            abs(info->pt.x - g_last_blank_click_pt.x) <= dbl_dx &&
            abs(info->pt.y - g_last_blank_click_pt.y) <= dbl_dy;
        if (is_dbl && g_msg && (now - g_last_fire_ms) >= 400) {
          g_last_fire_ms = now;
          g_last_blank_click_ms = 0;
          g_rubber_dragging = false;
          g_rubber_moved = false;
          PostMessageW(g_notify, g_msg, 0, 0);
        } else {
          g_last_blank_click_ms = now;
          g_last_blank_click_pt = {info->pt.x, info->pt.y};
          if (g_down_msg && now - g_last_down_ms >= 80) {
            g_last_down_ms = now;
            g_rubber_dragging = true;
            g_rubber_moved = false;
            g_rubber_origin = {info->pt.x, info->pt.y};
            g_last_rubber_move_ms = 0;
            PostMessageW(g_notify, g_down_msg, 0,
                         MAKELPARAM(static_cast<WORD>(info->pt.x),
                                    static_cast<WORD>(info->pt.y)));
          }
        }
      }
      // Feed the desktop marquee from the hook — but only after the press has
      // actually become a drag. Forwarding every WM_MOUSEMOVE floods the UI
      // thread's message queue (mouse moves arrive at several hundred Hz),
      // which starves it of everything else and makes the whole desktop feel
      // frozen. Threshold + throttle keep the hook cheap.
      if (g_rubber_dragging && g_notify && IsWindow(g_notify)) {
        if (wparam == WM_MOUSEMOVE && g_rubber_move_msg) {
          if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
            g_rubber_dragging = false;
            g_rubber_moved = false;
            if (g_rubber_up_msg) {
              PostMessageW(g_notify, g_rubber_up_msg, 0,
                           MAKELPARAM(static_cast<WORD>(info->pt.x),
                                      static_cast<WORD>(info->pt.y)));
            }
          } else {
            if (!g_rubber_moved &&
                (abs(info->pt.x - g_rubber_origin.x) >= kRubberThreshold ||
                 abs(info->pt.y - g_rubber_origin.y) >= kRubberThreshold)) {
              g_rubber_moved = true;
            }
            const DWORD now = GetTickCount();
            if (g_rubber_moved && now - g_last_rubber_move_ms >= 16) {
              g_last_rubber_move_ms = now;
              PostMessageW(g_notify, g_rubber_move_msg, 0,
                           MAKELPARAM(static_cast<WORD>(info->pt.x),
                                      static_cast<WORD>(info->pt.y)));
            }
          }
        } else if (wparam == WM_LBUTTONUP && g_rubber_up_msg) {
          g_rubber_dragging = false;
          g_rubber_moved = false;
          // Always notify EndRubberFromScreen so PublicHost::rubber_ resets
          // to false even on a plain click (prevents HTCLIENT hit-test leak).
          PostMessageW(g_notify, g_rubber_up_msg, 0,
                       MAKELPARAM(static_cast<WORD>(info->pt.x),
                                  static_cast<WORD>(info->pt.y)));
        }
      }
      if (wparam == WM_LBUTTONDBLCLK && g_msg && g_notify &&
          IsWindow(g_notify) && IsDesktopBlankPoint(info->pt.x, info->pt.y)) {
        const DWORD now = GetTickCount();
        if (now - g_last_fire_ms >= 400) {
          g_last_fire_ms = now;
          PostMessageW(g_notify, g_msg, 0, 0);
        }
      }
    }
  }
  return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
}

}  // namespace

bool ForegroundIsDesktopShell() {
  HWND fg = GetForegroundWindow();
  if (!fg) {
    return false;
  }
  // Never steal Ctrl+V from Explorer folders, editors, or DeskTidy chrome
  // that already handles paste (fences / notes / public host).
  if (IsOwnOverlay(fg)) {
    return false;
  }
  wchar_t cls[128]{};
  // GA_PARENT: GetParent of an owned popup yields its owner (Progman for
  // desktop-band overlays), which would misread our own chrome as desktop.
  for (HWND cur = fg; cur; cur = GetAncestor(cur, GA_PARENT)) {
    cls[0] = 0;
    GetClassNameW(cur, cls, 128);
    if (ClassIsDesktop(cls)) {
      return true;
    }
  }
  HWND root = GetAncestor(fg, GA_ROOT);
  if (root) {
    cls[0] = 0;
    GetClassNameW(root, cls, 128);
    if (ClassIsDesktop(cls)) {
      return true;
    }
  }
  return false;
}

void SetActiveDesktopPopupMenuOwner(HWND hwnd) { g_popup_menu_owner = hwnd; }

bool TryHandleDesktopPasteLlKey(WPARAM wparam, LPARAM lparam) {
  if (g_popup_menu_owner && IsWindow(g_popup_menu_owner) &&
      (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
    const auto* kinfo = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    if (kinfo && kinfo->vkCode == VK_ESCAPE) {
      PostMessageW(g_popup_menu_owner, WM_CANCELMODE, 0, 0);
      return true;
    }
  }
  if (!g_paste_msg || !g_notify || !IsWindow(g_notify)) {
    return false;
  }
  if (wparam != WM_KEYDOWN && wparam != WM_SYSKEYDOWN) {
    return false;
  }
  const auto* info = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
  if (!info || info->vkCode != 'V') {
    return false;
  }
  if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0 ||
      (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
      !ForegroundIsDesktopShell()) {
    return false;
  }
  // Explorer / Fences: Ctrl+Shift+V → 粘贴快捷方式 (wParam=1).
  const bool as_link = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
  const DWORD now = GetTickCount();
  if (now - g_last_paste_ms < 200) {
    return false;
  }
  g_last_paste_ms = now;
  PostMessageW(g_notify, g_paste_msg, as_link ? 1 : 0, 0);
  // Swallow so a half-hidden DefView does not also try (and fail) paste.
  return true;
}

bool IsDesktopBlankPoint(int screen_x, int screen_y) {
  POINT pt{screen_x, screen_y};
  HWND hwnd = WindowFromPoint(pt);
  if (!hwnd) {
    return false;
  }
  if (IsOwnOverlay(hwnd)) {
    return false;
  }
  wchar_t cls[128]{};
  // GA_PARENT, not GetParent: an owned popup's GetParent is its owner.
  // Desktop-band overlays are owned by Progman/WorkerW, so a click on one
  // (e.g. the TOTP card) used to walk straight into Progman and count as
  // a desktop-blank click, hiding the card on the click meant for it.
  for (HWND cur = hwnd; cur; cur = GetAncestor(cur, GA_PARENT)) {
    cls[0] = 0;
    GetClassNameW(cur, cls, 128);
    if (ClassIsTaskbarHost(cls)) {
      return false;
    }
    if (ClassIsDesktop(cls)) {
      return true;
    }
  }
  HWND root = GetAncestor(hwnd, GA_ROOT);
  if (root) {
    cls[0] = 0;
    GetClassNameW(root, cls, 128);
    if (ClassIsTaskbarHost(cls)) {
      return false;
    }
    if (ClassIsDesktop(cls)) {
      return true;
    }
  }
  return false;
}

void StartDesktopDblClickMonitor(HWND notify_hwnd, UINT notify_msg,
                                 UINT notify_down_msg, UINT notify_paste_msg,
                                 UINT notify_blank_rclick_msg,
                                 UINT notify_rubber_move_msg,
                                 UINT notify_rubber_up_msg) {
  g_notify = notify_hwnd;
  g_msg = notify_msg;
  g_down_msg = notify_down_msg;
  g_paste_msg = notify_paste_msg;
  g_blank_rclick_msg = notify_blank_rclick_msg;
  g_rubber_move_msg = notify_rubber_move_msg;
  g_rubber_up_msg = notify_rubber_up_msg;
  if (!g_mouse_hook) {
    g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc,
                                     GetModuleHandleW(nullptr), 0);
  }
  // Keyboard paste rides App's single WH_KEYBOARD_LL (no second key hook).
}

void StopDesktopDblClickMonitor() {
  if (g_mouse_hook) {
    UnhookWindowsHookEx(g_mouse_hook);
    g_mouse_hook = nullptr;
  }
  if (g_key_hook) {
    UnhookWindowsHookEx(g_key_hook);
    g_key_hook = nullptr;
  }
  g_notify = nullptr;
  g_msg = 0;
  g_down_msg = 0;
  g_paste_msg = 0;
  g_blank_rclick_msg = 0;
  g_rubber_move_msg = 0;
  g_rubber_up_msg = 0;
  g_rubber_dragging = false;
  g_rubber_moved = false;
  g_rubber_origin = {-1, -1};
  g_last_rubber_move_ms = 0;
  g_last_rclick_tick = 0;
  g_organized_blank_menu = false;
}

void SetDesktopOrganizedBlankMenu(bool organized) {
  g_organized_blank_menu = organized;
}

bool GetLastDesktopRightClick(POINT* out, ULONGLONG* tick_ms) {
  if (g_last_rclick_tick == 0) {
    return false;
  }
  if (out) {
    *out = g_last_rclick;
  }
  if (tick_ms) {
    *tick_ms = g_last_rclick_tick;
  }
  return true;
}
