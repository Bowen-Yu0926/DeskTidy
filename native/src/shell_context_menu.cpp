#include "shell_context_menu.h"
#include "desktop_dblclick.h"

#include "log.h"
#include "theme_surface.h"

#include <Shellapi.h>
#include <ShlObj.h>
#include <ShObjIdl.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#ifndef CMIC_MASK_UNICODE
#define CMIC_MASK_UNICODE 0x00004000
#endif
#ifndef CMIC_MASK_PTINVOKE
#define CMIC_MASK_PTINVOKE 0x20000000
#endif
#ifndef CMF_EXTENDEDVERBS
#define CMF_EXTENDEDVERBS 0x00000100
#endif

namespace {

constexpr UINT kShellIdFirst = 100;
constexpr UINT kShellIdLast = 0x7FFF;
constexpr UINT kCustomIdFirst = 1;
constexpr UINT kCustomIdLast = 99;
// GCS_VERBW / GCS_VERBA (GetCommandString uType).
constexpr UINT kGcsVerbW = 4;
constexpr UINT kGcsVerbA = 0;

IContextMenu2* g_pcm2 = nullptr;
IContextMenu3* g_pcm3 = nullptr;
HWND g_host = nullptr;
bool g_host_class = false;
HMENU g_desktidy_sub = nullptr;
const std::vector<ShellMenuExtra>* g_pending_extras = nullptr;
bool g_desktidy_extras_injected = false;

bool AppendShellExtras(HMENU menu, const std::vector<ShellMenuExtra>& extras);
void PrependShellExtras(HMENU menu, const std::vector<ShellMenuExtra>& extras);

LRESULT CALLBACK MenuHostProc(HWND hwnd, UINT msg, WPARAM wparam,
                              LPARAM lparam) {
  LRESULT lr = 0;
  bool handled = false;
  const bool is_cm2_msg =
      (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM);
  const bool is_cm3_msg = (is_cm2_msg || msg == WM_MENUCHAR);
  if (g_pcm3 && is_cm3_msg) {
    if (SUCCEEDED(g_pcm3->HandleMenuMsg2(msg, wparam, lparam, &lr))) {
      handled = true;
    }
  } else if (g_pcm2 && is_cm2_msg) {
    if (SUCCEEDED(g_pcm2->HandleMenuMsg(msg, wparam, lparam))) {
      handled = true;
    }
  }
  if (msg == WM_INITMENUPOPUP && g_desktidy_sub &&
      reinterpret_cast<HMENU>(wparam) == g_desktidy_sub &&
      !g_desktidy_extras_injected && g_pending_extras &&
      !g_pending_extras->empty()) {
    g_desktidy_extras_injected = true;
    PrependShellExtras(g_desktidy_sub, *g_pending_extras);
  }
  if (handled) {
    return lr;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

HWND EnsureMenuHost(HINSTANCE instance) {
  if (g_host && IsWindow(g_host)) {
    return g_host;
  }
  if (!g_host_class) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MenuHostProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"DeskTidyNativeShellMenuHost";
    RegisterClassExW(&wc);
    g_host_class = true;
  }
  // WS_EX_TOOLWINDOW so SetForegroundWindow(host) counts as desktop chrome.
  g_host = CreateWindowExW(0x80 /*WS_EX_TOOLWINDOW*/, L"DeskTidyNativeShellMenuHost",
                           L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance,
                           nullptr);
  return g_host;
}

std::wstring ParentDir(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? L"" : path.substr(0, slash);
}

std::wstring BaseName(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool SameParent(const std::vector<std::wstring>& paths) {
  if (paths.size() <= 1) {
    return true;
  }
  const std::wstring parent = ParentDir(paths[0]);
  for (size_t i = 1; i < paths.size(); ++i) {
    if (_wcsicmp(ParentDir(paths[i]).c_str(), parent.c_str()) != 0) {
      return false;
    }
  }
  return true;
}

// Bind a directory path to IShellFolder (via the desktop folder). Caller owns
// the returned reference.
HRESULT BindFolderShellFolder(const std::wstring& folder,
                              IShellFolder** out) {
  *out = nullptr;
  PIDLIST_ABSOLUTE pidl = nullptr;
  SFGAOF attrs = 0;
  HRESULT hr = SHParseDisplayName(folder.c_str(), nullptr, &pidl, 0, &attrs);
  if (FAILED(hr) || !pidl) {
    return FAILED(hr) ? hr : E_FAIL;
  }
  IShellFolder* desktop = nullptr;
  hr = SHGetDesktopFolder(&desktop);
  if (FAILED(hr) || !desktop) {
    CoTaskMemFree(pidl);
    return FAILED(hr) ? hr : E_FAIL;
  }
  hr = desktop->BindToObject(pidl, nullptr, IID_IShellFolder,
                             reinterpret_cast<void**>(out));
  CoTaskMemFree(pidl);
  desktop->Release();
  return hr;
}

HRESULT AcquireContextMenu(HWND host, const std::vector<std::wstring>& paths,
                           IContextMenu** out) {
  *out = nullptr;
  if (paths.empty()) {
    return E_INVALIDARG;
  }

  std::vector<std::wstring> use = paths;
  if (use.size() > 1 && !SameParent(use)) {
    use.resize(1);
  }

  // Single path via SHBindToParent (works for desktop special items too).
  if (use.size() == 1) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    SFGAOF attrs = 0;
    HRESULT hr =
        SHParseDisplayName(use[0].c_str(), nullptr, &pidl, 0, &attrs);
    if (FAILED(hr) || !pidl) {
      return FAILED(hr) ? hr : E_FAIL;
    }
    IShellFolder* psf = nullptr;
    PCUITEMID_CHILD child = nullptr;
    hr = SHBindToParent(pidl, IID_IShellFolder, reinterpret_cast<void**>(&psf),
                        &child);
    if (FAILED(hr) || !psf || !child) {
      if (psf) {
        psf->Release();
      }
      CoTaskMemFree(pidl);
      return FAILED(hr) ? hr : E_FAIL;
    }
    hr = psf->GetUIObjectOf(host, 1, &child, IID_IContextMenu, nullptr,
                            reinterpret_cast<void**>(out));
    psf->Release();
    CoTaskMemFree(pidl);
    return hr;
  }

  const std::wstring parent = ParentDir(use[0]);
  if (parent.empty()) {
    return E_FAIL;
  }

  IShellFolder* folder = nullptr;
  HRESULT hr = BindFolderShellFolder(parent, &folder);
  if (FAILED(hr) || !folder) {
    return FAILED(hr) ? hr : E_FAIL;
  }

  std::vector<PITEMID_CHILD> children;
  children.reserve(use.size());
  for (const auto& p : use) {
    std::wstring name = BaseName(p);
    std::vector<wchar_t> mutable_name(name.begin(), name.end());
    mutable_name.push_back(L'\0');
    PIDLIST_RELATIVE child = nullptr;
    ULONG eaten = 0;
    hr = folder->ParseDisplayName(host, nullptr, mutable_name.data(), &eaten,
                                  &child, nullptr);
    if (FAILED(hr) || !child) {
      for (auto* c : children) {
        CoTaskMemFree(c);
      }
      folder->Release();
      return FAILED(hr) ? hr : E_FAIL;
    }
    children.push_back(child);
  }

  std::vector<PCUITEMID_CHILD> apidl;
  apidl.reserve(children.size());
  for (auto* c : children) {
    apidl.push_back(c);
  }
  hr = folder->GetUIObjectOf(host, static_cast<UINT>(apidl.size()),
                             apidl.data(), IID_IContextMenu, nullptr,
                             reinterpret_cast<void**>(out));
  for (auto* c : children) {
    CoTaskMemFree(c);
  }
  folder->Release();
  return hr;
}

// Explorer folder-background menu: CreateViewObject(IID_IContextMenu) — the
// same source Explorer uses for blank-area RMB (New / Paste / View /
// Personalize / Refresh / Undo ...).
HRESULT AcquireBackgroundContextMenu(HWND host, const std::wstring& folder,
                                     IContextMenu** out) {
  *out = nullptr;
  IShellFolder* f = nullptr;
  HRESULT hr = BindFolderShellFolder(folder, &f);
  if (FAILED(hr) || !f) {
    return FAILED(hr) ? hr : E_FAIL;
  }
  hr = f->CreateViewObject(host, IID_IContextMenu, reinterpret_cast<void**>(out));
  f->Release();
  return hr;
}

std::wstring CanonicalVerb(IContextMenu* pcm, UINT offset) {
  wchar_t buf[512]{};
  if (SUCCEEDED(pcm->GetCommandString(offset, kGcsVerbW, nullptr,
                                      reinterpret_cast<LPSTR>(buf), 511)) &&
      buf[0]) {
    std::wstring v(buf);
    std::transform(v.begin(), v.end(), v.begin(),
                   [](wchar_t c) { return towlower(c); });
    return v;
  }
  char abuf[512]{};
  if (SUCCEEDED(pcm->GetCommandString(offset, kGcsVerbA, nullptr, abuf, 511)) &&
      abuf[0]) {
    std::wstring v(abuf, abuf + strlen(abuf));
    std::transform(v.begin(), v.end(), v.begin(),
                   [](wchar_t c) { return towlower(c); });
    return v;
  }
  return L"";
}

std::wstring EscapeMenuLabel(const std::wstring& s) {
  std::wstring out;
  out.reserve(s.size() + 4);
  for (wchar_t c : s) {
    if (c == L'&') {
      out.push_back(L'&');
    }
    out.push_back(c);
  }
  return out;
}

bool AppendShellExtras(HMENU menu, const std::vector<ShellMenuExtra>& extras) {
  bool any = false;
  for (const auto& ex : extras) {
    if (ex.label.empty()) {
      continue;
    }
    const std::wstring esc = EscapeMenuLabel(ex.label);
    if (!ex.children.empty()) {
      HMENU sub = CreatePopupMenu();
      if (!sub) {
        continue;
      }
      if (!AppendShellExtras(sub, ex.children) ||
          !AppendMenuW(menu, MF_POPUP | (ex.enabled ? 0 : MF_GRAYED),
                       reinterpret_cast<UINT_PTR>(sub), esc.c_str())) {
        DestroyMenu(sub);
        continue;
      }
      any = true;
      continue;
    }
    if (ex.id < static_cast<int>(kCustomIdFirst) ||
        ex.id > static_cast<int>(kCustomIdLast)) {
      continue;
    }
    UINT flags = MF_STRING;
    if (!ex.enabled) {
      flags |= MF_GRAYED;
    }
    if (ex.checked) {
      flags |= MF_CHECKED;
    }
    AppendMenuW(menu, flags, static_cast<UINT>(ex.id), esc.c_str());
    any = true;
  }
  return any;
}

void PrependShellExtras(HMENU menu, const std::vector<ShellMenuExtra>& extras) {
  const bool had_existing = GetMenuItemCount(menu) > 0;
  UINT pos = 0;
  for (const auto& ex : extras) {
    if (ex.label.empty()) {
      continue;
    }
    const std::wstring esc = EscapeMenuLabel(ex.label);
    if (!ex.children.empty()) {
      HMENU sub = CreatePopupMenu();
      if (!sub) {
        continue;
      }
      if (!AppendShellExtras(sub, ex.children) ||
          !InsertMenuW(menu, pos,
                       MF_BYPOSITION | MF_POPUP | (ex.enabled ? 0 : MF_GRAYED),
                       reinterpret_cast<UINT_PTR>(sub), esc.c_str())) {
        DestroyMenu(sub);
        continue;
      }
      ++pos;
      continue;
    }
    if (ex.id < static_cast<int>(kCustomIdFirst) ||
        ex.id > static_cast<int>(kCustomIdLast)) {
      continue;
    }
    UINT flags = MF_BYPOSITION | MF_STRING;
    if (!ex.enabled) {
      flags |= MF_GRAYED;
    }
    if (ex.checked) {
      flags |= MF_CHECKED;
    }
    InsertMenuW(menu, pos++, flags, static_cast<UINT>(ex.id), esc.c_str());
  }
  if (pos > 0 && had_existing) {
    InsertMenuW(menu, pos, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
  }
}

HMENU FindDeskTidySubmenu(HMENU menu) {
  const int count = GetMenuItemCount(menu);
  for (int i = 0; i < count; ++i) {
    HMENU sub = GetSubMenu(menu, i);
    if (!sub) {
      continue;
    }
    wchar_t buf[256] = {};
    if (GetMenuStringW(menu, static_cast<UINT>(i), buf, 255, MF_BYPOSITION) > 0) {
      std::wstring clean;
      for (wchar_t c : std::wstring(buf)) {
        if (c != L'&') {
          clean.push_back(c);
        }
      }
      if (_wcsicmp(clean.c_str(), L"DeskTidy") == 0) {
        return sub;
      }
    }
  }
  return nullptr;
}

int TrackCommon(HWND owner, POINT screen, IContextMenu* pcm, UINT cmf_flags,
                bool can_rename, const std::vector<ShellMenuExtra>& extras,
                const ShellVerbFn& on_verb,
                const ShellBeforeInvokeFn& on_before_invoke,
                const ShellInterceptFn& on_intercept) {
  HMENU menu = CreatePopupMenu();
  if (!menu) {
    return -1;
  }

  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
    cmf_flags |= CMF_EXTENDEDVERBS;
  }

  if (FAILED(pcm->QueryContextMenu(menu, 0, kShellIdFirst, kShellIdLast,
                                   cmf_flags))) {
    DestroyMenu(menu);
    return -1;
  }

  // Remove any stale or broken DeskTidy items brought in by Explorer's registry scan
  // so broken static cascading registry entries never pollute or deadlock the menu.
  for (int i = GetMenuItemCount(menu) - 1; i >= 0; --i) {
    wchar_t buf[256] = {};
    if (GetMenuStringW(menu, static_cast<UINT>(i), buf, 255, MF_BYPOSITION) > 0) {
      std::wstring clean;
      for (wchar_t c : std::wstring(buf)) {
        if (c != L'&') {
          clean.push_back(c);
        }
      }
      if (_wcsicmp(clean.c_str(), L"DeskTidy") == 0 ||
          _wcsicmp(clean.c_str(), L"DeskTidy 选项") == 0) {
        DeleteMenu(menu, static_cast<UINT>(i), MF_BYPOSITION);
      }
    }
  }

  // Group all DeskTidy extras inside our own reliable dynamic "DeskTidy" submenu
  // so the root menu stays clean and all DeskTidy options live under one place.
  g_desktidy_sub = nullptr;
  g_pending_extras = nullptr;
  g_desktidy_extras_injected = false;
  if (!extras.empty()) {
    HMENU sub = CreatePopupMenu();
    if (sub && AppendShellExtras(sub, extras)) {
      const bool had_shell = GetMenuItemCount(menu) > 0;
      if (!InsertMenuW(menu, 0, MF_BYPOSITION | MF_POPUP,
                       reinterpret_cast<UINT_PTR>(sub), L"DeskTidy")) {
        DestroyMenu(sub);
      } else if (had_shell) {
        InsertMenuW(menu, 1, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
      }
    } else if (sub) {
      DestroyMenu(sub);
    }
  }

  IContextMenu2* local_pcm2 = nullptr;
  IContextMenu3* local_pcm3 = nullptr;
  pcm->QueryInterface(IID_IContextMenu2, reinterpret_cast<void**>(&local_pcm2));
  pcm->QueryInterface(IID_IContextMenu3, reinterpret_cast<void**>(&local_pcm3));
  struct ScopedGlobalPcm {
    IContextMenu2* prev2;
    IContextMenu3* prev3;
    IContextMenu2*& cur2;
    IContextMenu3*& cur3;
    bool released = false;
    ScopedGlobalPcm(IContextMenu2*& c2, IContextMenu3*& c3)
        : prev2(g_pcm2), prev3(g_pcm3), cur2(c2), cur3(c3) {
      g_pcm2 = cur2;
      g_pcm3 = cur3;
    }
    void ReleaseNow() {
      if (released) return;
      released = true;
      g_pcm2 = prev2;
      g_pcm3 = prev3;
      if (cur3) { cur3->Release(); cur3 = nullptr; }
      if (cur2) { cur2->Release(); cur2 = nullptr; }
    }
    ~ScopedGlobalPcm() { ReleaseNow(); }
  } pcm_guard(local_pcm2, local_pcm3);

  HWND track = g_host ? g_host : owner;
  if (!track) {
    g_desktidy_sub = nullptr;
    g_pending_extras = nullptr;
    g_desktidy_extras_injected = false;
    DestroyMenu(menu);
    return -1;
  }
  // TrackPopupMenu REQUIRES the owner to be the foreground window. Without it
  // the menu does not receive the click-outside that should dismiss it, and
  // the system can leave the mouse capture with the menu — which is exactly
  // the reported symptom: after a blank-area right-click the desktop icons
  // stop responding until the user right-clicks again (the second menu grabs
  // and then properly releases focus).
  //
  // The host is a 0x0 WS_EX_TOOLWINDOW popup, so making it foreground does not
  // add a taskbar entry or steal visible focus from the user. The standard
  // recipe (Raymond Chen) is SetForegroundWindow before, and a posted WM_NULL
  // after so the menu window can release the foreground cleanly.
  // Desktop overlay / toolwindow invariant: NEVER SetForegroundWindow on the
  // 0x0 hidden host window. Doing so gives the system an invisible foreground,
  // which steals input focus from all other applications and makes mouse clicks
  // fail until another window is activated.
  // 成套主题：菜单体安全染色（字/选中/圆角系统绘制，不联动清单；
  // 本仓无自绘上下文菜单，extras 与 shell 项同为原生渲染，底色是
  // 唯一可同源派生的部分，见 theme_surface::ApplyMenuTint）。
  HBRUSH menu_tint = theme_surface::ApplyMenuTint(menu);
  int cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(track);
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x,
                         screen.y, 0, track, nullptr);
  }
  ReleaseCapture();
  PostMessageW(track, WM_NULL, 0, 0);
  if (owner) {
    PostMessageW(owner, WM_NULL, 0, 0);
  }
  // 菜单关闭后立即恢复并释放 g_pcm2/g_pcm3，避免 InvokeCommand/回调重入泄漏
  pcm_guard.ReleaseNow();

  int result = 0;
  if (cmd >= static_cast<int>(kCustomIdFirst) &&
      cmd <= static_cast<int>(kCustomIdLast)) {
    result = cmd;
  } else if (cmd >= static_cast<int>(kShellIdFirst)) {
    const UINT offset = static_cast<UINT>(cmd - kShellIdFirst);
    const std::wstring verb = CanonicalVerb(pcm, offset);
    // CMF_CANRENAME: the host must present rename UI — never InvokeCommand.
    if (can_rename && verb == L"rename") {
      if (on_verb) {
        on_verb(verb);
      }
      LogLine(L"[menu] shell verb=rename (host handles inline rename)");
      result = 0;
    } else if (on_intercept && on_intercept(verb)) {
      if (on_verb) {
        on_verb(verb);
      }
      LogLine(L"[menu] shell verb=%s (host intercepted)", verb.c_str());
      result = 0;
    } else {
      if (on_before_invoke) {
        on_before_invoke();
      }
      CMINVOKECOMMANDINFOEX info{};
      info.cbSize = sizeof(info);
      info.fMask = CMIC_MASK_PTINVOKE;
      if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
        info.fMask |= CMIC_MASK_SHIFT_DOWN;
      }
      if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
        info.fMask |= CMIC_MASK_CONTROL_DOWN;
      }
      info.hwnd = owner;
      info.lpVerb = MAKEINTRESOURCEA(offset);
      info.nShow = SW_SHOWNORMAL;
      info.ptInvoke = screen;
      pcm->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
      LogLine(L"[menu] shell verb=%s invoked", verb.c_str());
      // After InvokeCommand: paste/newfolder/undo land files first; refreshing
      // beforehand left fences empty until a manual 刷新 (Fences parity).
      if (on_verb) {
        on_verb(verb);
      }
      result = 0;
    }
  }

  pcm_guard.ReleaseNow();
  g_desktidy_sub = nullptr;
  g_pending_extras = nullptr;
  g_desktidy_extras_injected = false;
  DestroyMenu(menu);
  if (menu_tint) {
    DeleteObject(menu_tint);
  }
  return result;
}

}  // namespace

int TrackFallbackDesktopMenu(HWND owner, POINT screen,
                             const std::wstring& folder) {
  if (folder.empty()) {
    return 0;
  }
  HMENU menu = CreatePopupMenu();
  if (!menu) {
    return 0;
  }
  // Ids match the shell-verb strings so the caller's on_verb handler works
  // unchanged: it receives the verb name, not an id.
  constexpr int kRefresh = 1;
  constexpr int kPaste = 2;
  constexpr int kPasteLink = 3;
  constexpr int kNewFolder = 4;
  constexpr int kOpenExplorer = 5;
  constexpr int kPersonalize = 6;

  const bool can_paste = IsClipboardFormatAvailable(CF_HDROP) != FALSE ||
                         IsClipboardFormatAvailable(CF_DIB) != FALSE;
  AppendMenuW(menu, MF_STRING | (can_paste ? 0 : MF_GRAYED), kPaste,
              L"粘贴");
  AppendMenuW(menu, MF_STRING | (can_paste ? 0 : MF_GRAYED), kPasteLink,
              L"粘贴快捷方式");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kNewFolder, L"新建文件夹");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kRefresh, L"刷新");
  AppendMenuW(menu, MF_STRING, kOpenExplorer, L"在资源管理器中打开桌面");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kPersonalize, L"个性化");

  HWND track = EnsureMenuHost(GetModuleHandleW(nullptr));
  if (!track) {
    track = owner;
  }
  if (!track) {
    DestroyMenu(menu);
    return 0;
  }
  HBRUSH menu_tint = theme_surface::ApplyMenuTint(menu);
  int cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(track);
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x,
                         screen.y, 0, track, nullptr);
  }
  ReleaseCapture();
  PostMessageW(track, WM_NULL, 0, 0);
  if (owner) {
    PostMessageW(owner, WM_NULL, 0, 0);
  }
  DestroyMenu(menu);
  if (menu_tint) {
    DeleteObject(menu_tint);
  }

  switch (cmd) {
    case kRefresh: {
      // Ask the shell to re-enumerate the desktop. SHCNE_ASSOCCHANGED is the
      // documented "icons/extensions changed, refresh views" notification and
      // does not depend on Explorer's private WM_COMMAND ids.
      SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
      return 0;
    }
    case kPaste:
      InvokeShellFolderVerb(owner, folder, L"paste");
      return 0;
    case kPasteLink:
      InvokeShellFolderVerb(owner, folder, L"pastelink");
      return 0;
    case kNewFolder:
      InvokeShellFolderVerb(owner, folder, L"newfolder");
      return 0;
    case kOpenExplorer:
      ShellExecuteW(owner, L"open", folder.c_str(), nullptr, nullptr,
                    SW_SHOWNORMAL);
      return 0;
    case kPersonalize:
      ShellExecuteW(owner, L"open", L"ms-settings:personalization",
                    nullptr, nullptr, SW_SHOWNORMAL);
      return 0;
    default:
      return 0;
  }
}

bool ShellVerbNeedsDesktopRescan(const std::wstring& verb) {
  // Unknown/empty after Invoke: treat as mutating (safer than missing a delete).
  if (verb.empty()) {
    return true;
  }
  if (verb == L"delete" || verb == L"recycle") {
    return true;
  }
  if (verb == L"paste" || verb == L"pastelink" || verb == L"pasteto") {
    return true;
  }
  if (verb == L"undo" || verb == L"redo") {
    return true;
  }
  if (verb == L"refresh") {
    return true;
  }
  if (verb == L"link" || verb == L"createlink") {
    return true;
  }
  if (verb == L"move" || verb == L"moveto" || verb == L"copyto") {
    return true;
  }
  // Shell "New → …" verbs are typically "newfolder" / "new.*" style.
  if (verb == L"new" || verb.rfind(L"new", 0) == 0) {
    return true;
  }
  // open / properties / copy / cut / explore / edit / print → quiet.
  return false;
}

int TrackShellContextMenu(HWND owner, POINT screen,
                          const std::vector<std::wstring>& paths,
                          const std::vector<ShellMenuExtra>& extras,
                          ShellVerbFn on_verb,
                          ShellBeforeInvokeFn on_before_invoke,
                          ShellInterceptFn on_intercept) {
  if (paths.empty()) {
    return -1;
  }
  HINSTANCE instance = GetModuleHandleW(nullptr);
  HWND host = EnsureMenuHost(instance);
  if (!host) {
    host = owner;
  }
  if (!host) {
    return -1;
  }

  IContextMenu* pcm = nullptr;
  if (FAILED(AcquireContextMenu(host, paths, &pcm)) || !pcm) {
    LogLine(L"[menu] file context menu acquire failed n=%zu first=%s",
            paths.size(), paths[0].c_str());
    return -1;
  }

  const bool single = paths.size() == 1 || !SameParent(paths);
  const UINT flags = single ? (CMF_NORMAL | CMF_EXPLORE | CMF_CANRENAME)
                            : (CMF_NORMAL | CMF_EXPLORE);
  const int rc =
      TrackCommon(owner, screen, pcm, flags, single, extras, on_verb,
                  on_before_invoke, on_intercept);
  pcm->Release();
  return rc;
}

int TrackShellFolderBackgroundMenu(HWND owner, POINT screen,
                                   const std::wstring& folder,
                                   const std::vector<ShellMenuExtra>& extras,
                                   ShellVerbFn on_verb,
                                   ShellBeforeInvokeFn on_before_invoke,
                                   ShellInterceptFn on_intercept) {
  if (folder.empty()) {
    return -1;
  }
  HINSTANCE instance = GetModuleHandleW(nullptr);
  HWND host = EnsureMenuHost(instance);
  if (!host) {
    host = owner;
  }
  if (!host) {
    return -1;
  }

  IContextMenu* pcm = nullptr;
  if (FAILED(AcquireBackgroundContextMenu(host, folder, &pcm)) || !pcm) {
    LogLine(L"[menu] folder background menu acquire failed folder=%s",
            folder.c_str());
    return -1;
  }

  const int rc = TrackCommon(owner, screen, pcm, CMF_NORMAL | CMF_EXPLORE,
                             /*can_rename=*/false, extras, on_verb,
                             on_before_invoke, on_intercept);
  pcm->Release();
  return rc;
}

bool InvokeShellFolderVerb(HWND owner, const std::wstring& folder,
                           const wchar_t* verb) {
  if (folder.empty() || !verb || !verb[0]) {
    return false;
  }
  HINSTANCE instance = GetModuleHandleW(nullptr);
  HWND host = EnsureMenuHost(instance);
  if (!host) {
    host = owner;
  }
  if (!host) {
    return false;
  }
  IContextMenu* pcm = nullptr;
  if (FAILED(AcquireBackgroundContextMenu(host, folder, &pcm)) || !pcm) {
    return false;
  }
  // CDefFolderMenu 需先 QueryContextMenu 初始化命令映射与背景扩展处理器
  HMENU tmp_menu = CreatePopupMenu();
  if (tmp_menu) {
    pcm->QueryContextMenu(tmp_menu, 0, 1, 0x7FFF, CMF_NORMAL);
  }
  char verb_a[64] = {};
  WideCharToMultiByte(CP_ACP, 0, verb, -1, verb_a, 63, nullptr, nullptr);
  CMINVOKECOMMANDINFOEX info{};
  info.cbSize = sizeof(info);
  info.fMask = CMIC_MASK_UNICODE;
  info.hwnd = owner ? owner : host;
  info.lpVerb = verb_a;
  info.lpVerbW = verb;
  info.nShow = SW_SHOWNORMAL;
  const HRESULT hr =
      pcm->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
  if (tmp_menu) {
    DestroyMenu(tmp_menu);
  }
  pcm->Release();
  if (FAILED(hr)) {
    LogLine(L"[menu] InvokeShellFolderVerb(%s) failed hr=0x%08lx", verb,
            static_cast<unsigned long>(hr));
    return false;
  }
  LogLine(L"[menu] InvokeShellFolderVerb(%s) ok", verb);
  return true;
}

std::string TrackMoveToPageThenFenceMenu(
    HWND owner, POINT screen, const std::vector<std::wstring>& page_names,
    const std::vector<MoveFenceMenuTarget>& fences,
    const std::string& exclude_fence_id) {
  std::vector<std::wstring> names = page_names;
  if (names.empty()) {
    names = {L"工作", L"文档"};
  }
  if (names.size() > 12) {
    names.resize(12);
  }

  // cmd id → fence id (1-based TrackPopupMenu ids).
  std::vector<std::string> cmd_ids;
  cmd_ids.emplace_back();  // slot 0 unused

  HMENU root = CreatePopupMenu();
  if (!root) {
    return {};
  }
  for (size_t pi = 0; pi < names.size(); ++pi) {
    HMENU sub = CreatePopupMenu();
    if (!sub) {
      continue;
    }
    int added = 0;
    for (const auto& f : fences) {
      if (f.id.empty()) {
        continue;
      }
      if (!exclude_fence_id.empty() && f.id == exclude_fence_id) {
        continue;
      }
      bool on_page = false;
      if (f.pages.empty()) {
        on_page = (pi == 0);
      } else {
        for (int p : f.pages) {
          if (p == static_cast<int>(pi)) {
            on_page = true;
            break;
          }
        }
      }
      if (!on_page) {
        continue;
      }
      const UINT id = static_cast<UINT>(cmd_ids.size());
      if (id > 0x0FFF) {
        break;
      }
      cmd_ids.push_back(f.id);
      const std::wstring label = EscapeMenuLabel(
          f.title.empty() ? std::wstring(L"(未命名)") : f.title);
      AppendMenuW(sub, MF_STRING, id, label.c_str());
      ++added;
    }
    if (added == 0) {
      AppendMenuW(sub, MF_STRING | MF_GRAYED, 0, L"该页无分区");
    }
    const std::wstring page_label = EscapeMenuLabel(names[pi]);
    if (!AppendMenuW(root, MF_POPUP, reinterpret_cast<UINT_PTR>(sub),
                     page_label.c_str())) {
      DestroyMenu(sub);
    }
  }

  // Same rule as TrackCommon: never put the foreground on the hidden host.
  HWND track = EnsureMenuHost(GetModuleHandleW(nullptr));
  if (!track) {
    track = owner ? owner : GetDesktopWindow();
  }
  HBRUSH menu_tint = theme_surface::ApplyMenuTint(root);
  int cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(track);
    cmd = TrackPopupMenu(root, TPM_RETURNCMD | TPM_NONOTIFY, screen.x,
                         screen.y, 0, track, nullptr);
  }
  ReleaseCapture();
  DestroyMenu(root);
  if (menu_tint) {
    DeleteObject(menu_tint);
  }
  if (cmd <= 0 || cmd >= static_cast<int>(cmd_ids.size())) {
    return {};
  }
  return cmd_ids[static_cast<size_t>(cmd)];
}
