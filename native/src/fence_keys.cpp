#include "fence_keys.h"

#include "desktop_dblclick.h"

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace {

HWND g_key_target = nullptr;

// The fence quick-filter EDIT is marked with this property at creation so the
// key hook can tell it apart from a rename EDIT (which must keep its own keys).
constexpr wchar_t kFilterEditProp[] = L"desktidy_fence_filter";

bool IsFenceFilterEdit(HWND hwnd) {
  return hwnd && GetPropW(hwnd, kFilterEditProp) != nullptr;
}

bool IsFenceOrPublicClass(const wchar_t* cls) {
  return cls && (wcscmp(cls, L"DeskTidyNativeFence") == 0 ||
                 wcscmp(cls, L"DeskTidyNativePublic") == 0);
}

bool IsFenceOrPublicHwnd(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd)) {
    return false;
  }
  wchar_t cls[64] = {};
  GetClassNameW(hwnd, cls, 64);
  return IsFenceOrPublicClass(cls);
}

// Fences keep keyboard while desktop shell OR a fence/public chrome is
// foreground (public host SetFocus; fences stay MA_NOACTIVATE on Progman).
bool ForegroundAllowsFenceKeys() {
  HWND fg = GetForegroundWindow();
  // 同窗口 150ms 缓存：避免在普通应用（浏览器/IDE）中高速打字时每个键都跨进程查类名与属性。
  static HWND s_cached_fg = nullptr;
  static ULONGLONG s_cached_tick = 0;
  static bool s_cached_allow = false;
  const ULONGLONG now = GetTickCount64();
  if (fg == s_cached_fg && now - s_cached_tick < 150) {
    return s_cached_allow;
  }
  bool allow = false;
  if (ForegroundIsDesktopShell()) {
    allow = true;
  } else if (IsFenceFilterEdit(fg)) {
    // The quick-filter box takes the foreground while it is open; its keys must
    // still reach the fence that owns it.
    allow = true;
  } else {
    allow = IsFenceOrPublicHwnd(fg);
  }
  s_cached_fg = fg;
  s_cached_tick = now;
  s_cached_allow = allow;
  return allow;
}

// Keyboard-only entry (AUDIT5 A2): Tab / Shift+Tab and F6 / Shift+F6 cycle
// the keyboard target across the public float host + every visible fence,
// so a pure-keyboard user can reach a fence without a first mouse click.
// Order is spatial and stable: public host (the desktop itself) first,
// then fences top-to-bottom, left-to-right. Landing posts VK_TAB through
// the usual WM_APP+60 channel; the fence/public handlers treat it as
// "keyboard activation" (expand if collapsed, select the first item) so
// the landing spot is visible and arrows/Enter work immediately.
struct CycleEntry {
  HWND hwnd;
  bool is_public;
  int top;
  int left;
};

BOOL CALLBACK CollectCycleEntry(HWND hwnd, LPARAM lparam) {
  auto* out = reinterpret_cast<std::vector<CycleEntry>*>(lparam);
  if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
    return TRUE;
  }
  wchar_t cls[64] = {};
  GetClassNameW(hwnd, cls, 64);
  const bool is_fence = wcscmp(cls, L"DeskTidyNativeFence") == 0;
  const bool is_public = wcscmp(cls, L"DeskTidyNativePublic") == 0;
  if (!is_fence && !is_public) {
    return TRUE;
  }
  RECT rc{};
  GetWindowRect(hwnd, &rc);
  out->push_back(CycleEntry{hwnd, is_public, rc.top, rc.left});
  return TRUE;
}

bool CycleFenceKeyTarget(bool reverse) {
  std::vector<CycleEntry> entries;
  EnumWindows(CollectCycleEntry, reinterpret_cast<LPARAM>(&entries));
  if (entries.empty()) {
    return false;
  }
  std::sort(entries.begin(), entries.end(),
            [](const CycleEntry& a, const CycleEntry& b) {
              if (a.is_public != b.is_public) {
                return a.is_public;  // desktop float host first
              }
              if (a.top != b.top) {
                return a.top < b.top;
              }
              if (a.left != b.left) {
                return a.left < b.left;
              }
              return reinterpret_cast<uintptr_t>(a.hwnd) <
                     reinterpret_cast<uintptr_t>(b.hwnd);
            });
  const int n = static_cast<int>(entries.size());
  int cur = -1;
  for (int i = 0; i < n; ++i) {
    if (entries[static_cast<size_t>(i)].hwnd == g_key_target) {
      cur = i;
      break;
    }
  }
  const int next = cur < 0 ? (reverse ? n - 1 : 0)
                           : (cur + (reverse ? n - 1 : 1)) % n;
  HWND prev = g_key_target;
  g_key_target = entries[static_cast<size_t>(next)].hwnd;
  if (prev && prev != g_key_target && IsWindow(prev)) {
    // 仅清除前一个目标的选中态，不误清其筛选框或拖拽态（lparam bit 3）
    PostMessageW(prev, WM_APP + 60, 0, 8);
  }
  PostMessageW(g_key_target, WM_APP + 60, VK_TAB, 0);
  return true;
}

HWND ResolveFenceKeyTarget(POINT pt) {
  HWND under = WindowFromPoint(pt);
  wchar_t cls[64] = {};
  if (under) {
    GetClassNameW(under, cls, 64);
  }
  if (under && wcscmp(cls, L"EDIT") == 0 && !IsFenceFilterEdit(under)) {
    // Inline rename owns keys — do not steal. The fence quick-filter box is
    // the exception: it cannot receive keys itself, so the hook drives it.
    return nullptr;
  }
  // Settings / notes / Explorer folders own the keyboard — never steal.
  if (!ForegroundAllowsFenceKeys()) {
    return nullptr;
  }
  // Prefer last-activated fence/public (Fences activation model).
  if (IsFenceOrPublicHwnd(g_key_target)) {
    return g_key_target;
  }
  // Filter box has the foreground: route its keys to the owning fence.
  if (IsFenceFilterEdit(GetForegroundWindow())) {
    HWND owner = GetWindow(GetForegroundWindow(), GW_OWNER);
    if (IsFenceOrPublicHwnd(owner)) {
      return owner;
    }
  }
  // Fallback: cursor directly over fence/public chrome.
  if (IsFenceOrPublicClass(cls)) {
    return under;
  }
  // Organized desktop: DefView has no focus — float host owns Explorer chords
  // (Ctrl+A/C/X/Z) even before the first blank click sets g_key_target.
  HWND pub = FindWindowW(L"DeskTidyNativePublic", nullptr);
  if (pub && IsWindow(pub)) {
    return pub;
  }
  return nullptr;
}

// Translate VK → Unicode when possible (Explorer typeahead / IME Latin).
bool TryTypeAheadChar(DWORD vk, wchar_t* out_ch) {
  if (!out_ch) {
    return false;
  }
  *out_ch = 0;
  BYTE state[256] = {};
  if (!GetKeyboardState(state)) {
    return false;
  }
  // 同步当前 Shift / CapsLock 状态，并用 wFlags=4 保留系统死键状态
  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) state[VK_SHIFT] |= 0x80;
  else state[VK_SHIFT] &= ~0x80;
  if (GetKeyState(VK_CAPITAL) & 0x0001) state[VK_CAPITAL] |= 0x01;
  else state[VK_CAPITAL] &= ~0x01;
  WCHAR buf[8] = {};
  const int n = ToUnicodeEx(vk, MapVirtualKeyW(vk, MAPVK_VK_TO_VSC), state, buf,
                            8, 4, GetKeyboardLayout(0));
  if (n < 1) {
    return false;
  }
  const wchar_t ch = buf[0];
  // Printable (BMP): letters, digits, CJK — skip controls / space (Space selects).
  if (ch < 0x20 || ch == 0x7F || ch == L' ') {
    return false;
  }
  *out_ch = ch;
  return true;
}

bool HandleFenceKeyDown(DWORD vk) {
  // Never swallow system Win+<key> chords (Win+D, Win+L, Win+E, Win+R, ...).
  if ((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
      (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0) {
    return false;
  }
  const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
  const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

  const bool is_base_key =
      (vk == VK_DELETE || vk == VK_F2 || vk == VK_F3 || vk == VK_F5 ||
       vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_BACK ||
       vk == VK_BROWSER_BACK || vk == VK_BROWSER_FORWARD || vk == VK_SPACE ||
       vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
       vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
       vk == VK_APPS);
  // Explorer / Fences: Ctrl+/- (main + numpad) zoom; Ctrl+0 resets to 100%.
  const bool is_zoom_chord =
      ctrl && !shift && !alt &&
      (vk == VK_OEM_PLUS || vk == VK_ADD || vk == VK_OEM_MINUS ||
       vk == VK_SUBTRACT || vk == '0' || vk == VK_NUMPAD0);
  // Include Ctrl+Shift+V (paste shortcut) — shift must not drop the chord.
  const bool is_clip_chord =
      ctrl && !alt &&
      (vk == 'A' || vk == 'C' || vk == 'V' || vk == 'X' || vk == 'Z' ||
       vk == 'Y');
  // Explorer: Ctrl+Insert = copy; Shift+Insert = paste (+Ctrl = pastelink).
  const bool is_insert_clip =
      !alt && vk == VK_INSERT && (ctrl || shift);
  // Ctrl+F opens the fence's quick filter box.
  const bool is_filter_chord = ctrl && !shift && !alt && vk == 'F';
  // Explorer: Ctrl+Shift+N new folder. Swallow only when a fence/public target
  // resolves — otherwise DeskNote's RegisterHotKey(Ctrl+Shift+N) keeps it.
  const bool is_new_folder = ctrl && shift && !alt && vk == 'N';
  // Explorer: Shift+F10 → context menu (same as Apps key).
  const bool is_shift_f10 = shift && !ctrl && !alt && vk == VK_F10;
  // Default Peek chord is Ctrl+Space — never swallow it over fence/public.
  if (vk == VK_SPACE && ctrl) {
    return false;
  }
  // 先校验前台窗口与跨线程真实焦点（如桌面 F2 重命名 EDIT），绝不破坏其他应用键盘/死键状态
  if (!ForegroundAllowsFenceKeys()) {
    return false;
  }
  HWND focus = GetFocus();
  if (!focus) {
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    const DWORD fg_tid = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    if (fg_tid && GetGUIThreadInfo(fg_tid, &gti)) {
      focus = gti.hwndFocus;
    }
  }
  wchar_t focus_cls[32] = {};
  if (focus) {
    GetClassNameW(focus, focus_cls, 32);
  }
  if (wcscmp(focus_cls, L"EDIT") == 0 && !IsFenceFilterEdit(focus)) {
    return false;
  }

  // Tab / F6 rotation (Shift reverses). Only on the desktop foreground
  // (checked above) and never with Ctrl/Alt, so app Tab/F6 keep working
  // everywhere else; on the desktop this replaces Explorer's own Tab
  // cycle (desktop -> taskbar -> tray) while fences are up — F6 remains
  // available as the Explorer-style pane-cycle key either way.
  if (!ctrl && !alt && (vk == VK_TAB || vk == VK_F6) &&
      !IsFenceFilterEdit(focus)) {
    return CycleFenceKeyTarget(shift);
  }

  wchar_t type_ch = 0;
  // Shift+letter still typeahead (case-insensitive match); Ctrl/Alt do not.
  const bool is_typeahead =
      !ctrl && !alt && !is_shift_f10 && !is_insert_clip &&
      TryTypeAheadChar(vk, &type_ch);

  if (!is_base_key && !is_clip_chord && !is_typeahead && !is_new_folder &&
      !is_shift_f10 && !is_insert_clip && !is_zoom_chord &&
      !is_filter_chord) {
    return false;
  }

  POINT pt{};
  GetCursorPos(&pt);
  HWND target = ResolveFenceKeyTarget(pt);
  if (!target) {
    return false;
  }
  // lParam: bit0=ctrl, bit1=shift, bit2=typeahead (wParam = Unicode char)
  LPARAM flags = (ctrl ? 1 : 0) | (shift ? 2 : 0);
  if (is_typeahead) {
    flags |= 4;
    PostMessageW(target, WM_APP + 60, static_cast<WPARAM>(type_ch), flags);
    return true;
  }
  PostMessageW(target, WM_APP + 60, vk, flags);
  return true;
}

}  // namespace

void SetFenceKeyTarget(HWND hwnd) {
  if (IsFenceOrPublicHwnd(hwnd)) {
    g_key_target = hwnd;
  }
}

void ClearFenceKeyTarget() { g_key_target = nullptr; }

HWND GetFenceKeyTarget() {
  return IsFenceOrPublicHwnd(g_key_target) ? g_key_target : nullptr;
}

bool TryHandleFenceLlKey(WPARAM wparam, LPARAM lparam) {
  if (wparam != WM_KEYDOWN && wparam != WM_SYSKEYDOWN) {
    return false;
  }
  const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
  if (!kb) {
    return false;
  }
  return HandleFenceKeyDown(kb->vkCode);
}

void InstallFenceKeyHook() {
  // No separate WH_KEYBOARD_LL — App owns the single LL keyboard hook.
}

void RemoveFenceKeyHook() {}
