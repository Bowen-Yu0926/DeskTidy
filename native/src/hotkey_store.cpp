#include "hotkey_store.h"

#include "display_geom.h"
#include "i18n.h"
#include "log.h"
#include "paths_util.h"
#include "prompt_text.h"

#include <fstream>
#include <sstream>
#include <string>
#include <utility>

namespace {

std::wstring HotkeyFile() { return JoinPath(NativeDataDir(), L"hotkeys.json"); }

std::string Escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '\\' || c == '"') {
      o.push_back('\\');
    }
    o.push_back(c);
  }
  return o;
}

bool FindStringField(const std::string& obj, const char* key, std::string* out) {
  const std::string needle = std::string("\"") + key + "\"";
  size_t p = obj.find(needle);
  if (p == std::string::npos) {
    return false;
  }
  p = obj.find(':', p + needle.size());
  if (p == std::string::npos) {
    return false;
  }
  p = obj.find('"', p + 1);
  if (p == std::string::npos) {
    return false;
  }
  ++p;
  std::string v;
  while (p < obj.size() && obj[p] != '"') {
    if (obj[p] == '\\' && p + 1 < obj.size()) {
      ++p;
    }
    v.push_back(obj[p++]);
  }
  *out = v;
  return true;
}

constexpr wchar_t kCaptureClass[] = L"DeskTidyNativeHotkeyCap";

struct CapState {
  UINT mods = 0;
  UINT vk = 0;
  bool done = false;
};

LRESULT CALLBACK CapProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* st = reinterpret_cast<CapState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  auto close_modal = [hwnd]() {
    HWND owner = GetWindow(hwnd, GW_OWNER);
    if (owner) {
      EnableWindow(owner, TRUE);
    }
    DestroyWindow(hwnd);
  };
  switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      if (!st) {
        break;
      }
      const UINT vk = static_cast<UINT>(wparam);
      if (vk == VK_ESCAPE) {
        close_modal();
        return 0;
      }
      if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN ||
          vk == VK_RWIN) {
        return 0;
      }
      UINT mods = 0;
      if (GetKeyState(VK_CONTROL) & 0x8000) {
        mods |= MOD_CONTROL;
      }
      if (GetKeyState(VK_SHIFT) & 0x8000) {
        mods |= MOD_SHIFT;
      }
      if (GetKeyState(VK_MENU) & 0x8000) {
        mods |= MOD_ALT;
      }
      if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) {
        mods |= MOD_WIN;
      }
      // Reject a bare printable key: RegisterHotKey with no modifiers takes
      // that character away from every application. Function keys may stand
      // alone (F2 is the default screenshot hotkey).
      const bool is_function_key = vk >= VK_F1 && vk <= VK_F24;
      if (mods == 0 && !is_function_key) {
        return 0;
      }
      st->mods = mods;
      st->vk = vk;
      st->done = true;
      close_modal();
      return 0;
    }
    case WM_CLOSE:
      close_modal();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool CaptureChord(HWND owner, UINT* mods, UINT* vk) {
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = CapProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = kCaptureClass;
  RegisterClassExW(&wc);

  CapState st{};
  POINT cursor{};
  GetCursorPos(&cursor);
  int dlg_w = 320;
  int dlg_h = 120;
  ScaleDialogSizeForPoint(cursor, &dlg_w, &dlg_h);
  const int pad = ScalePxForDpi(20, DpiAtPoint(cursor));
  const int label_h = ScalePxForDpi(24, DpiAtPoint(cursor));
  HWND hwnd = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, kCaptureClass,
      Tr("hk_capture_title").c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0,
      dlg_w, dlg_h, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!hwnd) {
    return false;
  }
  SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
  CreateWindowW(L"STATIC", Tr("hk_capture_hint").c_str(),
                WS_CHILD | WS_VISIBLE, pad, ScalePxForDpi(30, DpiAtPoint(cursor)),
                dlg_w - pad * 2, label_h, hwnd, nullptr,
                GetModuleHandleW(nullptr), nullptr);
  const RECT work = WorkAreaAtPoint(cursor);
  SetWindowPos(hwnd, nullptr,
               work.left + ((work.right - work.left) - dlg_w) / 2,
               work.top + ((work.bottom - work.top) - dlg_h) / 3, dlg_w, dlg_h,
               SWP_NOZORDER);
  ShowWindow(hwnd, SW_SHOW);
  SetForegroundWindow(hwnd);
  if (owner) {
    EnableWindow(owner, FALSE);
  }
  MSG msg{};
  while (IsWindow(hwnd)) {
    const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
    if (gm == 0) {
      PostQuitMessage(static_cast<int>(msg.wParam));
      break;
    }
    if (gm < 0) {
      break;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (owner) {
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
  }
  if (IsWindow(hwnd)) {
    DestroyWindow(hwnd);
  }
  if (!st.done) {
    return false;
  }
  *mods = st.mods;
  *vk = st.vk;
  return true;
}

}  // namespace

std::vector<HotkeyDef> DefaultHotkeys() {
  // Match config/default_settings.json + HOTKEY_LABELS (Python).
  // Extra entries (settings/notes/…) ship unbound so用户可在设置里自行绑定.
  auto H = [](const char* id, const char* tr_key, UINT mods, UINT vk) {
    return HotkeyDef{id, Tr(tr_key), mods, vk};
  };
  return {
      H("organize", "hk_organize", MOD_CONTROL | MOD_SHIFT, 'O'),
      // Show/hide fences removed — keep id for prefs compat, unbound.
      H("toggle_fences", "hk_toggle_fences", 0, 0),
      H("toggle_icons", "hk_toggle_icons", MOD_CONTROL | MOD_SHIFT, 'H'),
      H("peek_fences", "hk_peek_fences", MOD_CONTROL, VK_SPACE),
      H("page_next", "hk_page_next", MOD_CONTROL | MOD_SHIFT, VK_RIGHT),
      H("page_prev", "hk_page_prev", MOD_CONTROL | MOD_SHIFT, VK_LEFT),
      // PRD P0-2 / market: bare F1–F4 collide with Help/Rename/Find — use
      // Ctrl+Alt+N (Fences-class tools also avoid naked F-keys as defaults).
      H("screenshot", "hk_screenshot", MOD_CONTROL | MOD_ALT, '1'),
      H("show_screenshot", "hk_show_screenshot", 0, VK_F2),
      H("screen_record", "hk_screen_record", MOD_CONTROL | MOD_ALT, '3'),
      H("file_search", "hk_file_search", MOD_CONTROL | MOD_ALT, '4'),
      H("calculator", "hk_calculator", MOD_CONTROL | MOD_ALT, 'C'),
      // Keyboard entry to the two NOACTIVATE surfaces (AUDIT5 A2): the
      // Ctrl+Alt+digit tool row continues 1 screenshot / 3 record /
      // 4 search -> 5 island expand+slot keys / 6 authenticator card.
      // Digits avoid the letter chords apps commonly claim (Ctrl+Alt+T
      // terminal, Ctrl+Alt+I devtools) and none of the existing defaults
      // (Ctrl+Shift+O/H/N/arrows, Ctrl+Space, F2) collide. Occupied
      // chords surface through the usual register-failed toast and can
      // be rebound/unbound in Settings like every other action.
      H("island", "hk_island", MOD_CONTROL | MOD_ALT, '5'),
      H("totp", "hk_totp", MOD_CONTROL | MOD_ALT, '6'),
      H("settings", "hk_settings", 0, 0),
      // DeskNote / 记事本 — match docs + Python Ctrl+Shift+N.
      H("notes", "hk_notes", MOD_CONTROL | MOD_SHIFT, 'N'),
  };
}

std::wstring FormatHotkey(UINT modifiers, UINT vk) {
  if (vk == 0) {
    return {};
  }
  std::wstring s;
  if (modifiers & MOD_WIN) {
    s += L"Win+";
  }
  if (modifiers & MOD_CONTROL) {
    s += L"Ctrl+";
  }
  if (modifiers & MOD_ALT) {
    s += L"Alt+";
  }
  if (modifiers & MOD_SHIFT) {
    s += L"Shift+";
  }
  if (vk == VK_SPACE) {
    s += L"Space";
  } else if (vk == VK_LEFT) {
    s += L"Left";
  } else if (vk == VK_RIGHT) {
    s += L"Right";
  } else if (vk == VK_UP) {
    s += L"Up";
  } else if (vk == VK_DOWN) {
    s += L"Down";
  } else if (vk >= VK_F1 && vk <= VK_F24) {
    s += L"F" + std::to_wstring(vk - VK_F1 + 1);
  } else if (vk >= '0' && vk <= '9') {
    s.push_back(static_cast<wchar_t>(vk));
  } else if (vk >= 'A' && vk <= 'Z') {
    s.push_back(static_cast<wchar_t>(vk));
  } else {
    wchar_t buf[16];
    swprintf_s(buf, L"0x%02X", vk);
    s += buf;
  }
  return s;
}

namespace {

// loaded_ok 守卫 + 未知 id 条目暂存（未来版本/已下线动作的绑定保存时
// 原样回写，不被全量覆盖抹掉）。
StoreLoadedGuard g_hotkey_guard;
std::vector<std::pair<std::string, std::string>> g_hotkey_unknown;

// 把 json 里的条目套到 defs 上。complete=false 表示结构损坏/截断或有
// 条目缺字段/组合键不可解析：已读到的条目照常生效，未读到的 id 一律
// 置未绑定（绝不回落默认值——截断尾部可能正是用户已解绑的键，
// 默认复活会把键抢回来）。complete=true 时缺失 id 保留默认值（老文件
// 早于新动作的合法兼容）。
bool ParseHotkeysJson(const std::string& json, std::vector<HotkeyDef>* defs,
                      std::vector<std::pair<std::string, std::string>>* unknown) {
  bool complete = JsonTextLooksComplete(json);
  std::vector<std::string> seen;
  size_t pos = 0;
  while (true) {
    const size_t start = json.find('{', pos);
    if (start == std::string::npos) {
      break;
    }
    const size_t end = json.find('}', start);
    if (end == std::string::npos) {
      complete = false;  // 半截对象（截断写入）
      break;
    }
    const std::string obj = json.substr(start, end - start + 1);
    pos = end + 1;
    std::string id, chord;
    if (!FindStringField(obj, "id", &id)) {
      if (FindStringField(obj, "chord", &chord)) {
        complete = false;  // 有 chord 无 id 的条目读不出归属
      }
      continue;  // 根对象等非条目对象
    }
    if (!FindStringField(obj, "chord", &chord)) {
      complete = false;
      continue;
    }
    seen.push_back(id);
    HotkeyDef* target = nullptr;
    for (auto& d : *defs) {
      if (d.id == id) {
        target = &d;
        break;
      }
    }
    if (!target) {
      bool replaced = false;
      for (auto& kv : *unknown) {
        if (kv.first == id) {
          kv.second = chord;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        unknown->push_back({id, chord});
      }
      continue;
    }
    if (chord.empty()) {
      // Explicit unbind from settings (Delete/Backspace) must persist;
      // otherwise the default hotkey silently returns on every restart.
      target->modifiers = 0;
      target->vk = 0;
      continue;
    }
    UINT mods = 0, vk = 0;
    if (ParseHotkey(WidenUtf8(chord), &mods, &vk) && vk != 0) {
      target->modifiers = mods;
      target->vk = vk;
    } else {
      // 不可解析的组合键（损坏/未来格式）：置未绑定且标记降级，
      // 保存被守卫拦住，磁盘原文保留待修复/升级。
      target->modifiers = 0;
      target->vk = 0;
      complete = false;
    }
  }
  if (!complete) {
    for (auto& d : *defs) {
      bool found = false;
      for (const auto& id : seen) {
        if (id == d.id) {
          found = true;
          break;
        }
      }
      if (!found) {
        d.modifiers = 0;
        d.vk = 0;  // 未读到 ≠ 未绑定过：不复活
      }
    }
  }
  return complete;
}

}  // namespace

std::vector<HotkeyDef> LoadHotkeys() {
  const std::wstring path = HotkeyFile();
  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    // 主文件不存在：.bak 完整则恢复（与其它 store 同口径），否则合法默认。
    std::string bak;
    bool bak_exists = false;
    if (ReadUtf8FileStrict(path + L".bak", &bak, &bak_exists) && bak_exists &&
        !bak.empty()) {
      auto defs = DefaultHotkeys();
      std::vector<std::pair<std::string, std::string>> unknown;
      if (ParseHotkeysJson(bak, &defs, &unknown)) {
        g_hotkey_unknown = std::move(unknown);
        g_hotkey_guard.MarkLoaded(true);
        LogLine(L"[hotkeys] main missing, restored from .bak");
        return defs;
      }
    }
    g_hotkey_unknown.clear();
    g_hotkey_guard.MarkLoaded(true);
    return DefaultHotkeys();
  }
  if (read && !json.empty()) {
    auto defs = DefaultHotkeys();
    std::vector<std::pair<std::string, std::string>> unknown;
    if (ParseHotkeysJson(json, &defs, &unknown)) {
      g_hotkey_unknown = std::move(unknown);
      g_hotkey_guard.MarkLoaded(true);
      return defs;
    }
    // 主文件损坏/部分解析：先试完整 .bak 恢复。
    std::string bak;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty()) {
      auto bak_defs = DefaultHotkeys();
      std::vector<std::pair<std::string, std::string>> bak_unknown;
      if (ParseHotkeysJson(bak, &bak_defs, &bak_unknown)) {
        g_hotkey_unknown = std::move(bak_unknown);
        g_hotkey_guard.MarkLoaded(true);
        LogLine(L"[hotkeys] main corrupt, restored from .bak");
        return bak_defs;
      }
    }
    // 降级展示已读到的条目；保存被守卫拒绝，磁盘原文保留。
    g_hotkey_unknown = std::move(unknown);
    g_hotkey_guard.MarkLoaded(false);
    LogLine(L"[hotkeys] hotkeys.json incomplete, refusing overwrite");
    return defs;
  }
  // 存在却读不出/为空（截断）：试 .bak，救不回则全部未绑定 + 降级。
  std::string bak;
  if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty()) {
    auto bak_defs = DefaultHotkeys();
    std::vector<std::pair<std::string, std::string>> bak_unknown;
    if (ParseHotkeysJson(bak, &bak_defs, &bak_unknown)) {
      g_hotkey_unknown = std::move(bak_unknown);
      g_hotkey_guard.MarkLoaded(true);
      LogLine(L"[hotkeys] main unreadable/empty, restored from .bak");
      return bak_defs;
    }
  }
  auto defs = DefaultHotkeys();
  for (auto& d : defs) {
    d.modifiers = 0;
    d.vk = 0;
  }
  g_hotkey_unknown.clear();
  g_hotkey_guard.MarkLoaded(false);
  LogLine(L"[hotkeys] hotkeys.json unreadable, refusing overwrite");
  return defs;
}

bool HotkeysLoadedOk() { return g_hotkey_guard.loaded_ok(); }

bool SaveHotkeys(const std::vector<HotkeyDef>& keys, bool force) {
  if (!g_hotkey_guard.CanSave(force)) {
    LogLine(L"[hotkeys] skip SaveHotkeys: load was degraded");
    return false;
  }
  if (!force && g_hotkey_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(HotkeyFile())) {
    LogLine(L"[hotkeys] skip SaveHotkeys: disk file corrupt, never loaded");
    return false;
  }
  std::ostringstream out;
  out << "{\n  \"hotkeys\": [\n";
  bool first = true;
  auto emit = [&](const std::string& id, const std::string& chord) {
    if (!first) {
      out << ",\n";
    }
    first = false;
    out << "    {\"id\":\"" << Escape(id) << "\",\"chord\":\""
        << Escape(chord) << "\"}";
  };
  for (const auto& k : keys) {
    emit(k.id, NarrowUtf8(FormatHotkey(k.modifiers, k.vk)));
  }
  for (const auto& kv : g_hotkey_unknown) {
    bool shadowed = false;
    for (const auto& k : keys) {
      if (k.id == kv.first) {
        shadowed = true;
        break;
      }
    }
    if (!shadowed) {
      emit(kv.first, kv.second);
    }
  }
  out << "\n  ]\n}\n";
  const bool ok =
      AtomicWriteUtf8File(HotkeyFile(), out.str(), true, false, true);
  if (ok) {
    g_hotkey_guard.MarkSaved();
  }
  return ok;
}

bool ParseHotkey(const std::wstring& text, UINT* modifiers, UINT* vk) {
  if (!modifiers || !vk) {
    return false;
  }
  *modifiers = 0;
  *vk = 0;
  std::wstring t = text;
  auto eat = [&](const wchar_t* token, UINT mod) {
    const size_t n = wcslen(token);
    if (t.size() >= n && _wcsnicmp(t.c_str(), token, n) == 0) {
      *modifiers |= mod;
      t.erase(0, n);
      return true;
    }
    return false;
  };
  while (eat(L"Win+", MOD_WIN) || eat(L"Windows+", MOD_WIN) ||
         eat(L"Meta+", MOD_WIN) || eat(L"Super+", MOD_WIN) ||
         eat(L"Ctrl+", MOD_CONTROL) || eat(L"Control+", MOD_CONTROL) ||
         eat(L"Alt+", MOD_ALT) || eat(L"Shift+", MOD_SHIFT)) {
  }
  if (t.empty()) {
    return false;
  }
  if (_wcsicmp(t.c_str(), L"Space") == 0) {
    if (*modifiers == 0) return false;
    *vk = VK_SPACE;
    return true;
  }
  if (_wcsicmp(t.c_str(), L"Left") == 0) {
    if (*modifiers == 0) return false;
    *vk = VK_LEFT;
    return true;
  }
  if (_wcsicmp(t.c_str(), L"Right") == 0) {
    if (*modifiers == 0) return false;
    *vk = VK_RIGHT;
    return true;
  }
  if (_wcsicmp(t.c_str(), L"Up") == 0) {
    if (*modifiers == 0) return false;
    *vk = VK_UP;
    return true;
  }
  if (_wcsicmp(t.c_str(), L"Down") == 0) {
    if (*modifiers == 0) return false;
    *vk = VK_DOWN;
    return true;
  }
  if (t.size() >= 2 && (t[0] == L'F' || t[0] == L'f')) {
    const int n = _wtoi(t.c_str() + 1);
    if (n >= 1 && n <= 24) {
      *vk = static_cast<UINT>(VK_F1 + n - 1);
      return true;
    }
  }
  if (t.size() >= 3 && t[0] == L'0' && (t[1] == L'x' || t[1] == L'X')) {
    wchar_t* endp = nullptr;
    const unsigned long code = wcstoul(t.c_str() + 2, &endp, 16);
    if (endp && *endp == L'\0' && code > 0 && code <= 0xFF) {
      const bool is_fkey = (code >= VK_F1 && code <= VK_F24);
      if (!is_fkey && *modifiers == 0) {
        return false;
      }
      *vk = static_cast<UINT>(code);
      return true;
    }
  }
  if (t.size() == 1) {
    wchar_t c = t[0];
    if (c >= L'a' && c <= L'z') {
      c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    // 严格白名单校验：仅允许 A-Z / 0-9（与 Win32 VK 码一一对应），
    // 拒绝将标点 ASCII（如 '!'=0x21=VK_PRIOR、'%'=0x25=VK_LEFT、'.'=0x2E=VK_DELETE）
    // 当作错误虚拟键码注册全局热键。
    const bool is_alnum =
        (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9');
    if (!is_alnum) {
      return false;
    }
    // A bare printable key would be registered machine-wide with no modifiers,
    // which swallows that character in every application. Only function keys
    // may stand alone (F2 is the default screenshot hotkey).
    if (*modifiers == 0) {
      return false;
    }
    *vk = static_cast<UINT>(c);
    return true;
  }
  return false;
}

bool CaptureHotkeyChord(HWND owner, UINT* mods, UINT* vk) {
  return CaptureChord(owner, mods, vk);
}

std::vector<std::wstring> HotkeyFallbacks(const std::string& id) {
  // Mirror Python HOTKEY_FALLBACKS (hotkey_manager.py). Only actions whose
  // binding commonly collides get alternates; the rest return empty.
  if (id == "screenshot") {
    return {L"Ctrl+Alt+1", L"Ctrl+Shift+S", L"Ctrl+Alt+S"};
  }
  if (id == "show_screenshot") {
    return {L"F2", L"Ctrl+Alt+2", L"Ctrl+Shift+P", L"Ctrl+Alt+P"};
  }
  if (id == "screen_record") {
    return {L"Ctrl+Alt+3", L"Ctrl+Shift+R"};
  }
  if (id == "file_search") {
    return {L"Ctrl+Alt+4", L"Ctrl+Alt+F", L"Ctrl+Alt+Space"};
  }
  if (id == "calculator") {
    return {L"Ctrl+Alt+C"};
  }
  return {};
}
