#include "desktop_dblclick.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {

struct MouseHookShared {
  HANDLE ready_event = nullptr;
  HANDLE stop_event = nullptr;
  ~MouseHookShared() {
    if (ready_event) CloseHandle(ready_event);
    if (stop_event) CloseHandle(stop_event);
  }
};

HHOOK g_mouse_hook = nullptr;
HANDLE g_mouse_hook_thread = nullptr;
std::shared_ptr<MouseHookShared> g_mouse_hook_shared;
std::atomic<HWND> g_notify{nullptr};
std::atomic<UINT> g_msg{0};
std::atomic<UINT> g_down_msg{0};
std::atomic<UINT> g_paste_msg{0};
std::atomic<UINT> g_blank_rclick_msg{0};
std::atomic<UINT> g_rubber_move_msg{0};
std::atomic<UINT> g_rubber_up_msg{0};
bool g_rubber_dragging = false;
bool g_rubber_moved = false;
POINT g_rubber_origin{-1, -1};
DWORD g_last_rubber_move_ms = 0;
// Matches PublicHost::kDragThreshold so the hook and the host agree on when a
// press has become a drag.
constexpr int kRubberThreshold = 6;
std::atomic<bool> g_organized_blank_menu{false};
DWORD g_last_fire_ms = 0;
DWORD g_last_down_ms = 0;
DWORD g_last_paste_ms = 0;
DWORD g_last_blank_rclick_ms = 0;
std::atomic<LONG> g_last_rclick_x{-1};
std::atomic<LONG> g_last_rclick_y{-1};
std::atomic<ULONGLONG> g_last_rclick_tick{0};
std::atomic<HWND> g_popup_menu_owner{nullptr};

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
    // 极速快路径：非桌面框选态的 WM_MOUSEMOVE（500~1000Hz 高频事件）直接放行，
    // 绝不触碰 WindowFromPoint / GetClassNameW 等跨进程 USER32 调用，确保光标零发粘。
    if (wparam == WM_MOUSEMOVE && !g_rubber_dragging) {
      return CallNextHookEx(nullptr, code, wparam, lparam);
    }
    const auto* info = reinterpret_cast<MSLLHOOKSTRUCT*>(lparam);
    if (info) {
      HWND popup_owner = g_popup_menu_owner.load(std::memory_order_acquire);
      if (popup_owner && IsWindow(popup_owner)) {
        if (wparam == WM_LBUTTONDOWN || wparam == WM_RBUTTONDOWN ||
            wparam == WM_MBUTTONDOWN || wparam == WM_XBUTTONDOWN) {
          if (!IsPointOnWin32Menu(info->pt)) {
            PostMessageW(popup_owner, WM_CANCELMODE, 0, 0);
            return CallNextHookEx(nullptr, code, wparam, lparam);
          }
        }
      }
      // Record desktop-background right-clicks (for shell-verb new-fence position).
      // Never swallow desktop right-clicks: let Windows Explorer host its full
      // native desktop menu (View / Sort / Refresh / Display / Personalize / New)
      // and manage its dismiss lifecycle naturally.
      if (wparam == WM_RBUTTONUP && IsDesktopBlankPoint(info->pt.x, info->pt.y)) {
        g_last_rclick_x.store(info->pt.x, std::memory_order_relaxed);
        g_last_rclick_y.store(info->pt.y, std::memory_order_relaxed);
        g_last_rclick_tick.store(GetTickCount64(), std::memory_order_release);
      }
      HWND notify = g_notify.load(std::memory_order_acquire);
      // Blank desktop (DefView / Progman). Also used when the transparent
      // listview sits above a fence: click never reaches the fence HWND, so
      // deselection must be driven from this hook (Explorer / Fences parity).
      if (wparam == WM_LBUTTONDOWN && notify && IsWindow(notify) &&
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
        const UINT msg_dbl = g_msg.load(std::memory_order_relaxed);
        const UINT msg_down = g_down_msg.load(std::memory_order_relaxed);
        if (is_dbl && msg_dbl && (now - g_last_fire_ms) >= 400) {
          g_last_fire_ms = now;
          g_last_blank_click_ms = 0;
          g_rubber_dragging = false;
          g_rubber_moved = false;
          PostMessageW(notify, msg_dbl, 0, 0);
        } else {
          g_last_blank_click_ms = now;
          g_last_blank_click_pt = {info->pt.x, info->pt.y};
          if (msg_down && now - g_last_down_ms >= 80) {
            g_last_down_ms = now;
            g_rubber_dragging = true;
            g_rubber_moved = false;
            g_rubber_origin = {info->pt.x, info->pt.y};
            g_last_rubber_move_ms = 0;
            PostMessageW(notify, msg_down, 0,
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
      if (g_rubber_dragging && notify && IsWindow(notify)) {
        const UINT msg_move = g_rubber_move_msg.load(std::memory_order_relaxed);
        const UINT msg_up = g_rubber_up_msg.load(std::memory_order_relaxed);
        if (wparam == WM_MOUSEMOVE && msg_move) {
          if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
            g_rubber_dragging = false;
            g_rubber_moved = false;
            if (msg_up) {
              PostMessageW(notify, msg_up, 0,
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
              PostMessageW(notify, msg_move, 0,
                           MAKELPARAM(static_cast<WORD>(info->pt.x),
                                      static_cast<WORD>(info->pt.y)));
            }
          }
        } else if (wparam == WM_LBUTTONUP && msg_up) {
          g_rubber_dragging = false;
          g_rubber_moved = false;
          // Always notify EndRubberFromScreen so PublicHost::rubber_ resets
          // to false even on a plain click (prevents HTCLIENT hit-test leak).
          PostMessageW(notify, msg_up, 0,
                       MAKELPARAM(static_cast<WORD>(info->pt.x),
                                  static_cast<WORD>(info->pt.y)));
        }
      }
      const UINT msg_dbl = g_msg.load(std::memory_order_relaxed);
      if (wparam == WM_LBUTTONDBLCLK && msg_dbl && notify &&
          IsWindow(notify) && IsDesktopBlankPoint(info->pt.x, info->pt.y)) {
        const DWORD now = GetTickCount();
        if (now - g_last_fire_ms >= 400) {
          g_last_fire_ms = now;
          PostMessageW(notify, msg_dbl, 0, 0);
        }
      }
    }
  }
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

DWORD WINAPI MouseHookThreadProc(LPVOID param) {
  std::unique_ptr<std::shared_ptr<MouseHookShared>> holder(
      static_cast<std::shared_ptr<MouseHookShared>*>(param));
  std::shared_ptr<MouseHookShared> shared = holder ? *holder : nullptr;
  holder.reset();
  // 提升钩子线程优先级，避免被普通 UI 绘制或后台任务抢占导致鼠标微卡顿。
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  MSG msg{};
  PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
  const bool stopping =
      shared && shared->stop_event &&
      WaitForSingleObject(shared->stop_event, 0) == WAIT_OBJECT_0;
  HHOOK local_hook = nullptr;
  if (!stopping) {
    local_hook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc,
                                   GetModuleHandleW(nullptr), 0);
    g_mouse_hook = local_hook;
  }
  if (shared && shared->ready_event) {
    SetEvent(shared->ready_event);
  }
  if (local_hook && shared && shared->stop_event) {
    for (;;) {
      const DWORD wait = MsgWaitForMultipleObjects(
          1, &shared->stop_event, FALSE, INFINITE, QS_ALLINPUT);
      if (wait == WAIT_OBJECT_0) {
        break;
      }
      if (wait == WAIT_OBJECT_0 + 1) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          if (msg.message == WM_QUIT) {
            goto done;
          }
        }
      } else {
        break;
      }
    }
  done:
    UnhookWindowsHookEx(local_hook);
    g_mouse_hook = nullptr;
  }
  g_rubber_dragging = false;
  g_rubber_moved = false;
  g_rubber_origin = {-1, -1};
  g_last_rubber_move_ms = 0;
  return 0;
}

}  // namespace

bool ForegroundIsDesktopShell() {
  HWND fg = GetForegroundWindow();
  if (!fg) {
    return false;
  }
  // 高频按键快路径缓存：同一前台窗口句柄 200ms 内无需重复跨进程遍历 GA_PARENT + GetClassNameW。
  static std::atomic<HWND> s_cached_fg{nullptr};
  static std::atomic<ULONGLONG> s_cached_tick{0};
  static std::atomic<bool> s_cached_res{false};
  const ULONGLONG now = GetTickCount64();
  if (fg == s_cached_fg.load(std::memory_order_acquire) &&
      now - s_cached_tick.load(std::memory_order_relaxed) < 200) {
    return s_cached_res.load(std::memory_order_relaxed);
  }
  bool res = false;
  // Never steal Ctrl+V from Explorer folders, editors, or DeskTidy chrome
  // that already handles paste (fences / notes / public host).
  if (!IsOwnOverlay(fg)) {
    wchar_t cls[128]{};
    // GA_PARENT: GetParent of an owned popup yields its owner (Progman for
    // desktop-band overlays), which would misread our own chrome as desktop.
    for (HWND cur = fg; cur; cur = GetAncestor(cur, GA_PARENT)) {
      cls[0] = 0;
      GetClassNameW(cur, cls, 128);
      if (ClassIsDesktop(cls)) {
        res = true;
        break;
      }
    }
    if (!res) {
      HWND root = GetAncestor(fg, GA_ROOT);
      if (root) {
        cls[0] = 0;
        GetClassNameW(root, cls, 128);
        if (ClassIsDesktop(cls)) {
          res = true;
        }
      }
    }
  }
  s_cached_res.store(res, std::memory_order_relaxed);
  s_cached_tick.store(now, std::memory_order_relaxed);
  s_cached_fg.store(fg, std::memory_order_release);
  return res;
}

void SetActiveDesktopPopupMenuOwner(HWND hwnd) {
  g_popup_menu_owner.store(hwnd, std::memory_order_release);
}

bool TryHandleDesktopPasteLlKey(WPARAM wparam, LPARAM lparam) {
  HWND popup_owner = g_popup_menu_owner.load(std::memory_order_acquire);
  if (popup_owner && IsWindow(popup_owner) &&
      (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
    const auto* kinfo = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    if (kinfo && kinfo->vkCode == VK_ESCAPE) {
      PostMessageW(popup_owner, WM_CANCELMODE, 0, 0);
      return true;
    }
  }
  const UINT paste_msg = g_paste_msg.load(std::memory_order_relaxed);
  HWND notify = g_notify.load(std::memory_order_acquire);
  if (!paste_msg || !notify || !IsWindow(notify)) {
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
  PostMessageW(notify, paste_msg, as_link ? 1 : 0, 0);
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
  g_msg.store(notify_msg, std::memory_order_relaxed);
  g_down_msg.store(notify_down_msg, std::memory_order_relaxed);
  g_paste_msg.store(notify_paste_msg, std::memory_order_relaxed);
  g_blank_rclick_msg.store(notify_blank_rclick_msg, std::memory_order_relaxed);
  g_rubber_move_msg.store(notify_rubber_move_msg, std::memory_order_relaxed);
  g_rubber_up_msg.store(notify_rubber_up_msg, std::memory_order_relaxed);
  g_notify.store(notify_hwnd, std::memory_order_release);
  // 将 WH_MOUSE_LL 放入独立专用消息线程，彻底隔离主 UI 线程的 GDI+/桌宠/巡检绘制，
  // 杜绝主线程短暂繁忙时拖累全系统鼠标移动发粘/卡顿。
  if (!g_mouse_hook_thread) {
    auto shared = std::make_shared<MouseHookShared>();
    shared->ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    shared->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (shared->ready_event && shared->stop_event) {
      auto* param = new std::shared_ptr<MouseHookShared>(shared);
      g_mouse_hook_thread =
          CreateThread(nullptr, 0, MouseHookThreadProc, param, 0, nullptr);
      if (g_mouse_hook_thread) {
        g_mouse_hook_shared = shared;
        WaitForSingleObject(shared->ready_event, 2000);
      } else {
        delete param;
      }
    }
  }
  // Keyboard paste rides App's single WH_KEYBOARD_LL (no second key hook).
}

void StopDesktopDblClickMonitor() {
  g_notify.store(nullptr, std::memory_order_release);
  if (g_mouse_hook_shared && g_mouse_hook_shared->stop_event) {
    SetEvent(g_mouse_hook_shared->stop_event);
  }
  if (g_mouse_hook_thread) {
    if (WaitForSingleObject(g_mouse_hook_thread, 2000) == WAIT_OBJECT_0) {
      CloseHandle(g_mouse_hook_thread);
      g_mouse_hook_thread = nullptr;
      g_mouse_hook_shared.reset();
    }
  }
  g_msg.store(0, std::memory_order_relaxed);
  g_down_msg.store(0, std::memory_order_relaxed);
  g_paste_msg.store(0, std::memory_order_relaxed);
  g_blank_rclick_msg.store(0, std::memory_order_relaxed);
  g_rubber_move_msg.store(0, std::memory_order_relaxed);
  g_rubber_up_msg.store(0, std::memory_order_relaxed);
  g_last_rclick_tick.store(0, std::memory_order_release);
  g_organized_blank_menu.store(false, std::memory_order_relaxed);
}

void SetDesktopOrganizedBlankMenu(bool organized) {
  g_organized_blank_menu.store(organized, std::memory_order_relaxed);
}

bool GetLastDesktopRightClick(POINT* out, ULONGLONG* tick_ms) {
  const ULONGLONG t = g_last_rclick_tick.load(std::memory_order_acquire);
  if (t == 0) {
    return false;
  }
  if (out) {
    out->x = g_last_rclick_x.load(std::memory_order_relaxed);
    out->y = g_last_rclick_y.load(std::memory_order_relaxed);
  }
  if (tick_ms) {
    *tick_ms = t;
  }
  return true;
}
