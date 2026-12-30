#include "notes_window.h"

#include "app_prefs.h"
#include "desknote_help.h"
#include "desknote_launch.h"
#include "desktop_shell.h"
#include "display_geom.h"
#include "docx_export.h"
#include "elevated_save.h"
#include "i18n.h"
#include "ipc_guard.h"
#include "log.h"
#include "markdown_preview.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "notes_cloud_sync.h"
#include "notes_find_guard.h"
#include "notes_library.h"
#include "notes_text_model.h"
#include "notes_title_model.h"
#include "paths_util.h"
#include "prompt_text.h"
#include "tool_paths.h"
#include "toast.h"
#include "ui_theme.h"
#include "vault_crypto.h"
#include "vault_http.h"

#include <CommCtrl.h>
#include <commdlg.h>
#include <Richedit.h>
#include <Shellapi.h>
#include <ShlObj.h>
#include <ShObjIdl.h>
#include <Uxtheme.h>
#include <windowsx.h>
#include <gdiplus.h>
#include <bcrypt.h>

#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "gdiplus.lib")

#pragma comment(lib, "comctl32.lib")

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#pragma comment(lib, "comdlg32.lib")

namespace {
// The DeskTidy account vault (账号库) was removed, so no note path is a vault
// mirror any more. Kept as a named predicate rather than deleting all ~20
// call sites: they encode "is this the special managed note", and the answer
// is now always no.
bool IsVaultAccountsNotePath(const std::wstring&) { return false; }

constexpr wchar_t kClassName[] = L"DeskTidyNativeNotes";

// Notification HWND for the detached cloud-push worker (defined early: it is
// cleared in NotesWindow::Destroy, which appears far above the push code).
std::atomic<HWND> g_cloud_push_notify_hwnd{nullptr};
// 提权写盘完成后，由原普通权限窗口恢复并重新加载目标文件。
constexpr UINT kMsgElevatedSaveDone = WM_APP + 90;
// 401 会话过期回调（任意请求线程触发）投递到 UI 线程统一 toast/刷新三态。
constexpr UINT kMsgAccountSessionExpired = WM_APP + 98;
// 后台 pandoc 导出完成回 UI 线程通知。
constexpr UINT kMsgPandocExportDone = WM_APP + 109;
struct PandocExportDone {
  std::wstring dst;
  bool started = false;
  bool timed_out = false;
  DWORD exit_code = 1;
};

// 标准 Win32 CRT 命令行参数转义：正确处理内嵌引号与尾随反斜杠（如盘符根目录 C:\）。
std::wstring QuoteWin32Arg(const std::wstring& arg) {
  std::wstring out;
  out.reserve(arg.size() + 4);
  out.push_back(L'"');
  size_t backslashes = 0;
  for (wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      if (backslashes > 0) {
        out.append(backslashes, L'\\');
        backslashes = 0;
      }
      out.push_back(ch);
    }
  }
  if (backslashes > 0) {
    out.append(backslashes * 2, L'\\');
  }
  out.push_back(L'"');
  return out;
}

// 仅从可信安装目录或 PATH 中的绝对目录查找 pandoc.exe，严禁搜索当前笔记目录（防二进制劫持）。
std::wstring FindTrustedPandocExe() {
  auto is_existing_file = [](const std::wstring& p) -> bool {
    const DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES &&
           (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
  };
  auto env_var = [](const wchar_t* name) -> std::wstring {
    const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need == 0) return {};
    std::wstring buf(need, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, buf.data(), need);
    if (got == 0 || got >= need) return {};
    buf.resize(got);
    return buf;
  };
  for (const wchar_t* root_env :
       {L"LOCALAPPDATA", L"ProgramFiles", L"ProgramFiles(x86)"}) {
    const std::wstring base = env_var(root_env);
    if (!base.empty()) {
      const std::wstring cand = JoinPath(JoinPath(base, L"Pandoc"), L"pandoc.exe");
      if (is_existing_file(cand)) return cand;
    }
  }
  const std::wstring path_env = env_var(L"PATH");
  size_t pos = 0;
  while (pos < path_env.size()) {
    size_t semi = path_env.find(L';', pos);
    if (semi == std::wstring::npos) semi = path_env.size();
    std::wstring dir = path_env.substr(pos, semi - pos);
    pos = semi + 1;
    while (!dir.empty() && (dir.front() == L' ' || dir.front() == L'"')) {
      dir.erase(dir.begin());
    }
    while (!dir.empty() && (dir.back() == L' ' || dir.back() == L'"')) {
      dir.pop_back();
    }
    // 跳过空项与相对路径（如 "."），仅接受带盘符绝对路径。
    if (dir.size() < 3 || !std::iswalpha(dir[0]) || dir[1] != L':' ||
        (dir[2] != L'\\' && dir[2] != L'/')) {
      continue;
    }
    const std::wstring cand = JoinPath(dir, L"pandoc.exe");
    if (is_existing_file(cand)) return cand;
  }
  return {};
}
struct ElevatedSaveDone {
  std::wstring target;
  unsigned request_id = 0;
  bool ok = false;
  int target_tab = -1;
  LONG caret = 0;
  int first_visible_line = 0;
  bool typed_text_mode = false;
};
constexpr int kEditId = 2001;
constexpr int kTitleEditId = 2012;
constexpr int kFontFaceId = 2020;
constexpr int kFontSizeId = 2021;
constexpr int kMenuSave = 2101;
constexpr int kMenuSaveAs = 2102;
constexpr int kMenuBigger = 2103;
constexpr int kMenuSmaller = 2104;
constexpr int kMenuTpl = 2105;
constexpr int kMenuBold = 2106;
constexpr int kMenuItalic = 2107;
constexpr int kMenuUnder = 2108;
constexpr int kMenuLibrary = 2109;
constexpr int kMenuPreview = 2110;
constexpr int kMenuFind = 2111;
constexpr int kMenuReplace = 2112;
constexpr int kMenuSearchLib = 2113;
constexpr int kMenuExportMd = 2114;
constexpr int kMenuPandoc = 2115;
constexpr int kMenuExportWord = 2174;
constexpr int kMenuOpenWith = 2116;
constexpr int kMenuPasteHtml = 2117;
constexpr int kMenuToast = 2118;
constexpr int kMenuWysiwyg = 2119;
constexpr int kMenuFindNext = 2120;
constexpr int kMenuFindPrev = 2121;
constexpr int kMenuExportHtml = 2122;
constexpr int kMenuOutline = 2123;
constexpr int kMenuFocus = 2124;
constexpr int kMenuTypewriter = 2125;
constexpr int kMenuNewTab = 2126;
constexpr int kMenuNewOnline = 2176;
constexpr int kMenuCloseTab = 2127;
constexpr int kMenuOpen = 2128;
constexpr int kMenuCleanOrphanAssets = 2175;
constexpr int kMenuHelp = 2129;
constexpr int kMenuOpenFolder = 2130;
constexpr int kMenuSidebar = 2131;
constexpr int kMenuPreviewPane = 2132;
constexpr int kMenuExportPdf = 2133;
constexpr int kMenuWrap = 2134;
constexpr int kMenuEditMode = 2135;
constexpr int kMenuSyncScroll = 2136;
constexpr int kMenuUndo = 2137;
constexpr int kMenuCut = 2138;
constexpr int kMenuCopy = 2139;
constexpr int kMenuPaste = 2140;
constexpr int kMenuSelectAll = 2141;
constexpr int kMenuReload = 2142;
constexpr int kMenuGotoLine = 2143;
constexpr int kMenuCloseWindow = 2144;
constexpr int kMenuRedo = 2145;
constexpr int kMenuNextTab = 2146;
constexpr int kMenuPrevTab = 2147;
constexpr int kMenuAlwaysOnTop = 2148;
constexpr int kMenuInsertLink = 2149;
constexpr int kMenuInsertCode = 2150;
constexpr int kMenuHeading1 = 2151;
constexpr int kMenuHeading2 = 2152;
constexpr int kMenuHeading3 = 2153;
constexpr int kMenuInsertImage = 2154;
constexpr int kMenuEncUtf8 = 2155;
constexpr int kMenuEncUtf8Bom = 2156;
constexpr int kMenuEncAcp = 2157;
constexpr int kMenuCopyPath = 2158;
constexpr int kMenuStrike = 2159;
constexpr int kMenuBullet = 2160;
constexpr int kMenuQuote = 2161;
constexpr int kMenuHRule = 2162;
constexpr int kMenuDateTime = 2163;
constexpr int kMenuDupLine = 2164;
constexpr int kMenuMoveLineUp = 2165;
constexpr int kMenuMoveLineDown = 2166;
constexpr int kMenuToggleBookmark = 2167;
constexpr int kMenuNextBookmark = 2168;
constexpr int kMenuPrevBookmark = 2169;
constexpr int kMenuOpenHosts = 2170;
constexpr int kMenuOnlineNotes = 2171;
constexpr int kMenuToOnline = 2172;
constexpr int kMenuNewOnlineNote = 2173;
constexpr int kMenuDeleteFile = 2177;
constexpr int kMenuRestoreDeleted = 2178;
// 未登录时文件菜单唯一保留的账号入口（在线三项整体摘除后插入此项）。
constexpr int kMenuLoginCloud = 2179;

// PathLooksCloudNotes / IsOnlineNotePath moved to notes_text_model.h
// (split step 1).
using notestext::IsOnlineNotePath;
using notestext::PathLooksCloudNotes;

int OnlineNoteIdFromPath(const std::wstring& path) {
  if (!IsOnlineNotePath(path)) {
    return 0;
  }
  return _wtoi(path.c_str() + 9);
}

std::wstring OnlineNotePathFromId(int id) {
  return L"online://" + std::to_wstring(id);
}

// 账号三态统一口径（侧栏账号条；资料库 WebView 用同一文案的 JS 词条）：
// 已登录已解锁「{login} · 已登录已解锁」、已登录待解锁
// 「{login} · 已登录待解锁」、未登录「未登录 · 仅本机」。
// 解锁态现读主密钥（含 DPAPI 缓存自动恢复，与主程序同口径）。
std::wstring AccountStatusLabel() {
  if (!VaultHttpLoggedIn()) {
    return Tr("account_status_signed_out");
  }
  return TrFmt(VaultHttpHasMasterKey() ? "account_status_unlocked"
                                       : "account_status_locked",
               VaultHttpSessionLogin());
}

// online:// 页签归属复合键（F2-10）：同一 login 在不同 api_base
// （自建/测试后端）下是不同账号体系，online id 更是各算各的，
// 只按 account 恢复会把 A 主机的页签在 B 主机同名账号下打开。
// 旧格式 owner 只有 account（无 '|'）：兼容为「任意主机同账号」，
// 恢复/Persist 时升级为复合键，异主时原样保留不洗白。
std::wstring OnlineOwnerKeyFor(const std::wstring& account) {
  const std::wstring acct = NoteCloudNormalizeAccount(account);
  if (acct.empty()) {
    return {};
  }
  std::wstring base = VaultHttpGetApiBase();
  for (auto& c : base) {
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  return base + L"|" + acct;
}

std::wstring CurrentOnlineOwnerKey() {
  return OnlineOwnerKeyFor(NoteCloudCurrentAccount());
}

bool OnlineOwnerMatchesCurrent(const std::wstring& owner) {
  if (owner.empty()) {
    return false;
  }
  const std::wstring current = CurrentOnlineOwnerKey();
  if (current.empty()) {
    return false;
  }
  if (owner.find(L'|') != std::wstring::npos) {
    return owner == current;
  }
  return NoteCloudNormalizeAccount(owner) == NoteCloudCurrentAccount();
}

// 账号子目录名：规范化登录名 FNV-1a 哈希（不落明文账号名）。
std::wstring AccountHashLeaf(const std::wstring& account) {
  const std::wstring acct = NoteCloudNormalizeAccount(account);
  if (acct.empty()) {
    return {};
  }
  uint64_t hash = 1469598103934665603ULL;
  for (wchar_t c : acct) {
    hash ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
    hash *= 1099511628211ULL;
    hash ^= static_cast<uint64_t>(static_cast<uint16_t>(c) >> 8);
    hash *= 1099511628211ULL;
  }
  wchar_t leaf[40];
  swprintf_s(leaf, L"acct_%016llx", static_cast<unsigned long long>(hash));
  return leaf;
}

std::wstring JsonEscLib(const std::wstring& s) {
  std::wstring o;
  o.reserve(s.size() + 8);
  for (wchar_t c : s) {
    if (c == L'\\' || c == L'"') {
      o.push_back(L'\\');
      o.push_back(c);
    } else if (c == L'\n') {
      o += L"\\n";
    } else if (c == L'\r') {
      o += L"\\r";
    } else if (c == L'\t') {
      o += L"\\t";
    } else if (c < 0x20 || c == 0x2028 || c == 0x2029) {
      wchar_t buf[8];
      swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
      o += buf;
    } else {
      o.push_back(c);
    }
  }
  return o;
}

// Locate the value start position for a top-level JSON object key, skipping
// string literal contents and nested structures so values containing `"key":`
// cannot shadow actual object fields.
size_t LibJsonFindValue(const std::wstring& json, const wchar_t* key) {
  const std::wstring want(key);
  size_t p = 0;
  const size_t n = json.size();
  auto skip_ws = [&]() {
    while (p < n && (json[p] == L' ' || json[p] == L'\t' || json[p] == L'\r' ||
                     json[p] == L'\n')) {
      ++p;
    }
  };
  auto skip_string = [&]() {
    if (p >= n || json[p] != L'"') return;
    ++p;
    while (p < n && json[p] != L'"') {
      if (json[p] == L'\\' && p + 1 < n) {
        p += 2;
      } else {
        ++p;
      }
    }
    if (p < n && json[p] == L'"') ++p;
  };
  auto skip_value = [&]() {
    skip_ws();
    if (p >= n) return;
    if (json[p] == L'"') {
      skip_string();
      return;
    }
    if (json[p] == L'{' || json[p] == L'[') {
      int depth = 0;
      while (p < n) {
        if (json[p] == L'"') {
          skip_string();
          continue;
        }
        if (json[p] == L'{' || json[p] == L'[') {
          ++depth;
        } else if (json[p] == L'}' || json[p] == L']') {
          --depth;
          ++p;
          if (depth <= 0) return;
          continue;
        }
        ++p;
      }
      return;
    }
    while (p < n && json[p] != L',' && json[p] != L'}' && json[p] != L']') {
      ++p;
    }
  };

  skip_ws();
  if (p >= n || json[p] != L'{') return std::wstring::npos;
  ++p;
  while (p < n) {
    skip_ws();
    if (p >= n || json[p] == L'}') break;
    if (json[p] == L',') {
      ++p;
      continue;
    }
    if (json[p] != L'"') break;
    const size_t key_start = p + 1;
    skip_string();
    const size_t key_end = (p > 0 && json[p - 1] == L'"') ? (p - 1) : p;
    skip_ws();
    if (p >= n || json[p] != L':') break;
    ++p;
    skip_ws();
    if (key_end >= key_start &&
        json.compare(key_start, key_end - key_start, want) == 0) {
      return p;
    }
    skip_value();
  }
  return std::wstring::npos;
}

// Minimal JSON string field extract (library rail actions).
std::wstring LibJsonString(const std::wstring& json, const wchar_t* key) {
  size_t p = LibJsonFindValue(json, key);
  if (p == std::wstring::npos || p >= json.size() || json[p] != L'"') {
    return {};
  }
  ++p;
  std::wstring v;
  while (p < json.size() && json[p] != L'"') {
    if (json[p] == L'\\' && p + 1 < json.size()) {
      ++p;
      const wchar_t e = json[p++];
      if (e == L'n') {
        v.push_back(L'\n');
      } else if (e == L'r') {
        v.push_back(L'\r');
      } else if (e == L't') {
        v.push_back(L'\t');
      } else if (e == L'b') {
        v.push_back(L'\b');
      } else if (e == L'f') {
        v.push_back(L'\f');
      } else if (e == L'u' && p + 4 <= json.size()) {
        unsigned code = 0;
        bool ok = true;
        for (int k = 0; k < 4; ++k) {
          const wchar_t hc = json[p + k];
          code <<= 4;
          if (hc >= L'0' && hc <= L'9') {
            code |= static_cast<unsigned>(hc - L'0');
          } else if (hc >= L'a' && hc <= L'f') {
            code |= static_cast<unsigned>(hc - L'a' + 10);
          } else if (hc >= L'A' && hc <= L'F') {
            code |= static_cast<unsigned>(hc - L'A' + 10);
          } else {
            ok = false;
            break;
          }
        }
        if (ok) {
          p += 4;
          v.push_back(static_cast<wchar_t>(code));
        } else {
          v.push_back(L'u');
        }
      } else {
        v.push_back(e);
      }
      continue;
    }
    v.push_back(json[p++]);
  }
  return v;
}

int LibJsonInt(const std::wstring& json, const wchar_t* key) {
  const size_t p = LibJsonFindValue(json, key);
  if (p == std::wstring::npos || p >= json.size()) {
    return 0;
  }
  return _wtoi(json.c_str() + p);
}

// Parse a JSON string array for `key`, e.g. {"order":["a","b","c"]}. Returns
// the decoded strings in order. A missing key or a non-array value yields an
// empty vector. Only string elements are read; anything else is skipped.
std::vector<std::wstring> LibJsonStringArray(const std::wstring& json,
                                             const wchar_t* key) {
  std::vector<std::wstring> out;
  size_t p = LibJsonFindValue(json, key);
  if (p == std::wstring::npos || p >= json.size() || json[p] != L'[') {
    return out;
  }
  ++p;
  while (p < json.size() && json[p] != L']') {
    if (json[p] == L',') {
      ++p;
      continue;
    }
    if (json[p] != L'"') {
      // Unexpected token inside the array — skip one char to make progress.
      ++p;
      continue;
    }
    ++p;
    std::wstring v;
    while (p < json.size() && json[p] != L'"') {
      if (json[p] == L'\\' && p + 1 < json.size()) {
        ++p;
        const wchar_t e = json[p++];
        if (e == L'n') {
          v.push_back(L'\n');
        } else if (e == L'r') {
          v.push_back(L'\r');
        } else if (e == L't') {
          v.push_back(L'\t');
        } else if (e == L'u' && p + 4 <= json.size()) {
          unsigned code = 0;
          for (int k = 0; k < 4; ++k) {
            const wchar_t hc = json[p + k];
            code <<= 4;
            if (hc >= L'0' && hc <= L'9') {
              code |= static_cast<unsigned>(hc - L'0');
            } else if (hc >= L'a' && hc <= L'f') {
              code |= static_cast<unsigned>(hc - L'a' + 10);
            } else if (hc >= L'A' && hc <= L'F') {
              code |= static_cast<unsigned>(hc - L'A' + 10);
            }
          }
          p += 4;
          v.push_back(static_cast<wchar_t>(code));
        } else {
          v.push_back(e);
        }
        continue;
      }
      v.push_back(json[p++]);
    }
    if (p < json.size() && json[p] == L'"') {
      ++p;  // closing quote
    }
    out.push_back(std::move(v));
  }
  return out;
}
constexpr int kEditCtxUndo = 3201;
constexpr int kEditCtxRedo = 3202;
constexpr int kEditCtxCut = 3203;
constexpr int kEditCtxCopy = 3204;
constexpr int kEditCtxPaste = 3205;
constexpr int kEditCtxSelectAll = 3206;
constexpr int kEditCtxFind = 3207;
constexpr int kEditCtxGoto = 3208;
constexpr int kOutlineId = 2002;
constexpr int kSidebarRefreshId = 2009;
constexpr int kModeStripId = 2010;
// Compact top-right preview/edit chip (not a full-height strip).
constexpr int kModeBtnW = 64;
constexpr int kModeBtnH = 28;
constexpr int kModeBtnPad = 10;
constexpr int kOutlineStripId = 2011;
constexpr int kGutterId = 2014;
constexpr int kOutlineStripW = 28;
constexpr int kOutlineExpandedW = 150;
constexpr wchar_t kGutterClass[] = L"DeskNoteGutter";
constexpr int kTabsId = 2003;
constexpr int kSidebarId = 2004;
constexpr int kSidebarSearchId = 2005;
constexpr int kSidebarNewId = 2006;
// Must not collide with kTitleEditId (2012) / kGutterId — shared IDs made
// BN_CLICKED / DRAWITEM hit the wrong control and could tear down the app.
constexpr int kSidebarAccountId = 2015;  // bottom login/username strip
constexpr int kSidebarResultsId = 2007;
constexpr int kStatusId = 2008;
constexpr int kTabRename = 3101;
constexpr int kTabPin = 3102;
constexpr int kTabReveal = 3103;
constexpr int kTabDelete = 3104;
constexpr int kTabClose = 3105;
constexpr int kTabCloseOthers = 3106;
constexpr int kTabCloseRight = 3107;
constexpr int kTabLock = 3108;
constexpr int kTabCopyPath = 3109;
constexpr int kTabExport = 3110;
constexpr int kTabExportWord = 3111;
constexpr int kTabExportPdf = 3112;
constexpr int kTabExportHtml = 3113;
constexpr int kTabExportMd = 3114;
constexpr UINT_PTR kPreviewTimer = 1;
constexpr UINT_PTR kScrollTimer = 2;
constexpr UINT_PTR kSidebarSearchTimer = 3;
constexpr UINT_PTR kOutlineTimer = 4;
constexpr UINT_PTR kStatusTimer = 5;
constexpr UINT_PTR kPersistTabsTimer = 6;
constexpr UINT_PTR kGutterTimer = 7;
constexpr UINT_PTR kSyncFilenameTimer = 8;
constexpr UINT_PTR kTitleSyncTimer = 9;
// View settings (font size/face, toggles) are persisted on a short debounce:
// Ctrl+wheel zoom used to do a blocking write+flush+rename per wheel notch.
constexpr UINT_PTR kPersistViewTimer = 10;
// Autosave: re-armed on every edit, fires after a short idle gap. A crash or
// power loss otherwise loses everything since the last tab switch / close.
constexpr UINT_PTR kAutoSaveTimer = 11;
// Library rail full-state push debounce: PushLibraryRailState enumerates
// the whole library + stats every file, so a burst of tab closes used to
// run it once per close on the UI thread and the rail froze black.
constexpr UINT_PTR kLibraryRailPushTimer = 12;
constexpr UINT kAutoSaveIdleMs = 5000;
// Hard cap: continuous typing re-arms the idle timer forever, so also save
// at least this often after the first unsaved edit (audit #7).
constexpr UINT kAutoSaveMaxMs = 30000;
constexpr UINT kPersistViewDebounceMs = 400;
constexpr int kStatusBarH = 26;

// P2-30: follow Windows app light/dark preference for MD preview chrome.
bool SystemAppsUseLightTheme() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
          0, KEY_READ, &key) != ERROR_SUCCESS) {
    return true;
  }
  DWORD val = 1;
  DWORD size = sizeof(val);
  const LONG rc =
      RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr,
                       reinterpret_cast<LPBYTE>(&val), &size);
  RegCloseKey(key);
  if (rc != ERROR_SUCCESS) {
    return true;
  }
  return val != 0;
}

// LooksLikeEmptyMarkdownSeed / CountTextStats / IsImageDropSuffix moved to
// notes_text_model.h (split step 1; unit-tested headless).
using notestext::CountTextStats;
using notestext::IsImageDropSuffix;
using notestext::LooksLikeEmptyMarkdownSeed;

// Sidebar context-menu command ids (kept distinct from window menu ids).
constexpr int kSideRename = 3002;
constexpr int kSideDelete = 3003;
constexpr int kSideReveal = 3004;
constexpr int kSidePin = 3006;
constexpr int kSideExport = 3007;
constexpr int kSideExportWord = 3008;
constexpr int kSideExportPdf = 3009;
constexpr int kSideExportHtml = 3010;
constexpr int kSideExportMd = 3011;

// IsOpenableSuffix / LowerSuffix / FileBaseName / IsHostsPath /
// NormalizeNewlinesForCompare / HostsTextForWrite / PathIsMarkdownFile /
// IsOpenablePath moved to notes_text_model.h (split step 1).
using notestext::FileBaseName;
using notestext::HostsTextForWrite;
using notestext::IsHostsPath;
using notestext::IsOpenablePath;
using notestext::IsOpenableSuffix;
using notestext::LowerSuffix;
using notestext::NormalizeNewlinesForCompare;
using notestext::PathIsMarkdownFile;

std::wstring SystemHostsPath() {
  wchar_t windir[MAX_PATH] = {};
  if (!GetWindowsDirectoryW(windir, MAX_PATH) || !windir[0]) {
    return L"C:\\Windows\\System32\\drivers\\etc\\hosts";
  }
  return JoinPath(JoinPath(windir, L"System32\\drivers\\etc"), L"hosts");
}


struct StreamCookie {
  std::string data;
  size_t pos = 0;
};

DWORD CALLBACK StreamInCb(DWORD_PTR cookie, LPBYTE buf, LONG cb, LONG* pcb) {
  auto* c = reinterpret_cast<StreamCookie*>(cookie);
  const size_t left = c->data.size() - c->pos;
  const LONG n = static_cast<LONG>((std::min)(left, static_cast<size_t>(cb)));
  if (n > 0) {
    memcpy(buf, c->data.data() + c->pos, static_cast<size_t>(n));
  }
  c->pos += static_cast<size_t>(n);
  *pcb = n;
  return 0;
}

DWORD CALLBACK StreamOutCb(DWORD_PTR cookie, LPBYTE buf, LONG cb, LONG* pcb) {
  auto* c = reinterpret_cast<StreamCookie*>(cookie);
  c->data.append(reinterpret_cast<char*>(buf), reinterpret_cast<char*>(buf) + cb);
  *pcb = cb;
  return 0;
}

COLORREF ColorFromCssHex(const std::string& hex) {
  unsigned r = 0, g = 0, b = 0;
  if (hex.size() >= 7 && hex[0] == '#') {
    sscanf_s(hex.c_str() + 1, "%02x%02x%02x", &r, &g, &b);
  }
  return RGB(r, g, b);
}

bool RecyclePathsViaShellOp(HWND owner, const std::vector<std::wstring>& paths) {
  std::wstring from;
  for (const auto& p : paths) {
    if (p.empty()) {
      continue;
    }
    from.append(p);
    from.push_back(L'\0');
  }
  if (from.empty()) {
    return false;
  }
  from.push_back(L'\0');
  SHFILEOPSTRUCTW op{};
  op.hwnd = owner;
  op.wFunc = FO_DELETE;
  op.pFrom = from.c_str();
  op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
  return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

bool RecyclePathsQuiet(HWND owner, const std::vector<std::wstring>& paths) {
  if (paths.empty()) {
    return false;
  }
  // IFileOperation is Explorer-class and much snappier than SHFileOperation
  // for recycle-bin deletes (no progress UI / shell copy engine stall).
  IFileOperation* op = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&op));
  if (SUCCEEDED(hr) && op) {
    if (owner && IsWindow(owner)) {
      op->SetOwnerWindow(owner);
    }
    op->SetOperationFlags(FOF_ALLOWUNDO | FOF_NO_UI | FOF_NOCONFIRMMKDIR);
    int queued = 0;
    for (const auto& p : paths) {
      if (p.empty()) {
        continue;
      }
      IShellItem* item = nullptr;
      if (SUCCEEDED(SHCreateItemFromParsingName(p.c_str(), nullptr,
                                                IID_PPV_ARGS(&item))) &&
          item) {
        if (SUCCEEDED(op->DeleteItem(item, nullptr))) {
          ++queued;
        }
        item->Release();
      }
    }
    if (queued > 0) {
      hr = op->PerformOperations();
      BOOL aborted = FALSE;
      op->GetAnyOperationsAborted(&aborted);
      op->Release();
      if (SUCCEEDED(hr) && !aborted) {
        InvalidateNotesFileCache();
        return true;
      }
    } else {
      op->Release();
    }
  }
  const bool ok = RecyclePathsViaShellOp(owner, paths);
  if (ok) {
    InvalidateNotesFileCache();
  }
  return ok;
}

bool RecyclePathQuiet(HWND owner, const std::wstring& path) {
  if (path.empty()) {
    return false;
  }
  return RecyclePathsQuiet(owner, std::vector<std::wstring>{path});
}


void ApplyCharEffect(HWND edit, DWORD mask, DWORD effect, bool on) {
  CHARFORMAT2W cf{};
  cf.cbSize = sizeof(cf);
  cf.dwMask = mask;
  cf.dwEffects = on ? effect : 0;
  SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));
}

std::string EscapeJson(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '\\' || c == '"') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c < 0x20) {
      char buf[8];
      sprintf_s(buf, "\\u%04x", c);
      out += buf;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

int GetEncoderClsid(const wchar_t* format, CLSID* clsid) {
  UINT num = 0, size = 0;
  Gdiplus::GetImageEncodersSize(&num, &size);
  if (!size) {
    return -1;
  }
  auto* info = static_cast<Gdiplus::ImageCodecInfo*>(malloc(size));
  if (!info) {
    return -1;
  }
  Gdiplus::GetImageEncoders(num, size, info);
  int found = -1;
  for (UINT i = 0; i < num; ++i) {
    if (wcscmp(info[i].MimeType, format) == 0) {
      *clsid = info[i].Clsid;
      found = static_cast<int>(i);
      break;
    }
  }
  free(info);
  return found;
}

struct GdiOnce {
  ULONG_PTR token = 0;
  GdiOnce() {
    Gdiplus::GdiplusStartupInput in;
    Gdiplus::GdiplusStartup(&token, &in, nullptr);
  }
};
void EnsureGdiplus() {
  static GdiOnce once;
  (void)once;
}

// Save an HBITMAP as PNG via GDI+; returns false on failure.
bool SaveBitmapAsPng(HBITMAP bmp, const std::wstring& path) {
  if (!bmp) {
    return false;
  }
  EnsureGdiplus();
  CLSID clsid{};
  if (GetEncoderClsid(L"image/png", &clsid) < 0) {
    return false;
  }
  Gdiplus::Bitmap bitmap(bmp, nullptr);
  return bitmap.Save(path.c_str(), &clsid, nullptr) == Gdiplus::Ok;
}

// Make a unique assets image path mirroring Python md_assets.py
// (_unique_asset_path): img_YYYYMMDD_HHMMSS.png (img_…_NN.png on collision).
std::wstring MakeAssetImagePath(const std::wstring& assets_dir,
                                const std::wstring& ext = L".png") {
  const std::wstring suffix_ext = ext.empty() ? L".png" : ext;
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t stem[32];
  swprintf_s(stem, L"img_%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  auto exists = [](const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
  };
  std::wstring path = JoinPath(assets_dir, std::wstring(stem) + suffix_ext);
  for (int n = 1; exists(path) && n < 100; ++n) {
    wchar_t suffix[8];
    swprintf_s(suffix, L"_%02d", n);
    path = JoinPath(assets_dir, std::wstring(stem) + suffix + suffix_ext);
  }
  return path;
}

bool DecodeBase64Bytes(const std::wstring& b64, std::vector<uint8_t>* out) {
  if (!out) {
    return false;
  }
  out->clear();
  out->reserve((b64.size() * 3) / 4);
  auto val_of = [](wchar_t c) -> int {
    if (c >= L'A' && c <= L'Z') return c - L'A';
    if (c >= L'a' && c <= L'z') return c - L'a' + 26;
    if (c >= L'0' && c <= L'9') return c - L'0' + 52;
    if (c == L'+' || c == L'-') return 62;
    if (c == L'/' || c == L'_') return 63;
    return -1;
  };
  uint32_t acc = 0;
  int bits = 0;
  for (wchar_t c : b64) {
    if (c == L'=') {
      break;
    }
    const int v = val_of(c);
    if (v < 0) {
      continue;
    }
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out->push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
    }
  }
  return !out->empty();
}

std::wstring ImageExtFromMimeOrName(const std::wstring& mime,
                                    const std::wstring& name) {
  std::wstring m = mime;
  for (auto& ch : m) {
    if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
  }
  if (m.find(L"jpeg") != std::wstring::npos ||
      m.find(L"jpg") != std::wstring::npos) {
    return L".jpg";
  }
  if (m.find(L"gif") != std::wstring::npos) return L".gif";
  if (m.find(L"webp") != std::wstring::npos) return L".webp";
  if (m.find(L"bmp") != std::wstring::npos) return L".bmp";
  if (m.find(L"svg") != std::wstring::npos) return L".svg";
  if (m.find(L"png") != std::wstring::npos) return L".png";
  const size_t dot = name.find_last_of(L'.');
  if (dot != std::wstring::npos) {
    std::wstring ext = name.substr(dot);
    for (auto& ch : ext) {
      if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".gif" ||
        ext == L".webp" || ext == L".bmp" || ext == L".svg") {
      return ext;
    }
  }
  return L".png";
}

std::wstring SaveDataUrlToAssets(const std::wstring& assets_dir,
                                 const std::wstring& name,
                                 const std::wstring& mime,
                                 const std::wstring& data_url) {
  const size_t comma = data_url.find(L',');
  const std::wstring b64 =
      comma == std::wstring::npos ? data_url : data_url.substr(comma + 1);
  std::vector<uint8_t> bytes;
  if (!DecodeBase64Bytes(b64, &bytes)) {
    return {};
  }
  // Guard the same limit the editor enforces: an oversized paste would create
  // a multi-megabyte .md that is slow to save and cannot be synced sanely.
  constexpr size_t kMaxImageBytes = 8u * 1024u * 1024u;
  if (bytes.size() > kMaxImageBytes) {
    LogLineA("[notes] image rejected: %d bytes > cap",
             static_cast<int>(bytes.size()));
    return {};
  }
  const std::wstring ext = ImageExtFromMimeOrName(mime, name);
  const std::wstring dest = MakeAssetImagePath(assets_dir, ext);
  std::ofstream out(dest, std::ios::binary);
  if (!out) {
    return {};
  }
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out) {
    return {};
  }
  const size_t slash = dest.find_last_of(L"\\/");
  const std::wstring leaf =
      slash == std::wstring::npos ? dest : dest.substr(slash + 1);
  return L"assets/" + leaf;
}

bool ReadBinaryFile(const std::wstring& path, std::string* out) {
  if (!out) return false;
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  in.seekg(0, std::ios::end);
  const std::streamoff len = in.tellg();
  if (len < 0) return false;
  in.seekg(0, std::ios::beg);
  out->resize(static_cast<size_t>(len));
  if (len > 0) in.read(out->data(), len);
  return true;
}


// ---------------------------------------------------------------------------
// AUDIT2 P0-2 / P0-4 guards: export-destination identity, replace-all
// baselines, unpredictable exclusive temp/backup creation.
// ---------------------------------------------------------------------------

// FNV-1a 64 over raw file bytes (baseline identity, not a security hash).
unsigned long long HashFileBytes(const std::string& bytes) {
  unsigned long long h = 1469598103934665603ull;
  for (unsigned char c : bytes) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

// Note file types cross-tab replace-all may write straight to disk. Tabs can
// hold hosts / source / config files (IsOpenableSuffix is deliberately
// broad); batch-rewriting those without an editor undo stack is exactly the
// P0-4 hazard, so anything else is skipped and reported.
bool PathIsReplaceableNoteFile(const std::wstring& path) {
  const std::wstring sfx = LowerSuffix(path);
  return sfx == L".md" || sfx == L".markdown" || sfx == L".txt" ||
         sfx == L".text";
}

// Strict whole-file read: false on any short read (ReadBinaryFile above
// trusts tellg). Used where the bytes feed a hash / backup / rewrite.
bool ReadFileBytesStrict(const std::wstring& path, std::string* out) {
  if (!out) {
    return false;
  }
  out->clear();
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    return false;
  }
  *out = ss.str();
  return true;
}

// Canonical form for path comparison: absolute, backslashes, no \\?\ prefix,
// no trailing slash, and no trailing '.'/' ' on the final component (Win32
// strips those, so "note.md." and "note.md " open the same file).
std::wstring CanonicalPathForCompare(const std::wstring& path) {
  if (path.empty()) {
    return {};
  }
  std::wstring in = path;
  for (auto& c : in) {
    if (c == L'/') {
      c = L'\\';
    }
  }
  wchar_t buf[MAX_PATH * 4] = {};
  constexpr DWORD kBuf = static_cast<DWORD>(MAX_PATH * 4);
  const DWORD n = GetFullPathNameW(in.c_str(), kBuf, buf, nullptr);
  std::wstring out = (n != 0 && n < kBuf) ? std::wstring(buf) : in;
  if (out.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    out = L"\\\\" + out.substr(8);
  } else if (out.rfind(L"\\\\?\\", 0) == 0) {
    out = out.substr(4);
  }
  while (out.size() > 3 && out.back() == L'\\') {
    out.pop_back();
  }
  const size_t slash = out.find_last_of(L'\\');
  const size_t leaf = (slash == std::wstring::npos) ? 0 : slash + 1;
  while (out.size() > leaf &&
         (out.back() == L'.' || out.back() == L' ')) {
    out.pop_back();
  }
  return out;
}

struct FileIdentity {
  unsigned long long volume = 0;
  unsigned char id[16] = {};
  bool ok = false;
};

// Volume + file-id of an existing file: catches hard links, 8.3 names,
// symlinks/junctions and alternate-data-stream spellings that string
// comparison misses.
FileIdentity IdentityOfExistingFile(const std::wstring& path) {
  FileIdentity out;
  HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return out;
  }
  BY_HANDLE_FILE_INFORMATION bh{};
  if (GetFileInformationByHandle(h, &bh)) {
    out.volume = bh.dwVolumeSerialNumber;
    const unsigned long long index =
        (static_cast<unsigned long long>(bh.nFileIndexHigh) << 32) |
        bh.nFileIndexLow;
    memcpy(out.id, &index, sizeof(index));
    out.ok = true;
  }
  CloseHandle(h);
  return out;
}

// True when both paths name the same on-disk file. A destination that does
// not exist yet can only collide through its canonical path; an existing
// destination is also matched by file identity and by final (link-resolved)
// path, so picking the source note through a junction, short name or hard
// link is still caught.
bool SameFileOnDisk(const std::wstring& a, const std::wstring& b) {
  if (a.empty() || b.empty() || IsOnlineNotePath(a) || IsOnlineNotePath(b)) {
    return false;
  }
  if (_wcsicmp(CanonicalPathForCompare(a).c_str(),
               CanonicalPathForCompare(b).c_str()) == 0) {
    return true;
  }
  const FileIdentity ia = IdentityOfExistingFile(a);
  const FileIdentity ib = IdentityOfExistingFile(b);
  if (ia.ok && ib.ok && ia.volume == ib.volume &&
      memcmp(ia.id, ib.id, sizeof(ia.id)) == 0) {
    return true;
  }
  return false;
}

// Cryptographic random hex token; empty on RNG failure (callers fail
// closed rather than falling back to a predictable PID/tick name).
std::wstring RandomHexToken(size_t num_bytes) {
  std::vector<unsigned char> buf(num_bytes);
  if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return {};
  }
  static constexpr wchar_t kHex[] = L"0123456789abcdef";
  std::wstring out;
  out.reserve(num_bytes * 2);
  for (unsigned char c : buf) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0xF]);
  }
  return out;
}

// Create parent\<prefix><128-bit random> exclusively: CreateDirectoryW
// fails when anything (directory, junction, symlink) already sits at the
// name, so a pre-planted link is never adopted; retry with a fresh name.
bool CreateExclusiveRandomDir(const std::wstring& parent,
                              const std::wstring& prefix,
                              std::wstring* out_dir) {
  if (!out_dir || parent.empty()) {
    return false;
  }
  for (int attempt = 0; attempt < 16; ++attempt) {
    const std::wstring token = RandomHexToken(16);
    if (token.empty()) {
      return false;
    }
    const std::wstring dir = JoinPath(parent, prefix + token);
    if (CreateDirectoryW(dir.c_str(), nullptr)) {
      const DWORD attr = GetFileAttributesW(dir.c_str());
      if (attr != INVALID_FILE_ATTRIBUTES &&
          (attr & FILE_ATTRIBUTE_DIRECTORY) &&
          !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        *out_dir = dir;
        return true;
      }
      // Something swapped our fresh directory for a link: remove the link
      // itself (RemoveDirectoryW never follows it) and fail closed.
      RemoveDirectoryW(dir.c_str());
      return false;
    }
    if (GetLastError() != ERROR_ALREADY_EXISTS) {
      return false;
    }
  }
  return false;
}

// CREATE_NEW write: refuses to truncate or follow a pre-planted file/link.
bool WriteFileExclusiveNew(const std::wstring& path, const std::string& bytes) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool ok = true;
  size_t done = 0;
  while (done < bytes.size()) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(
        (std::min)(bytes.size() - done, static_cast<size_t>(1u << 20)));
    if (!WriteFile(h, bytes.data() + done, chunk, &written, nullptr) ||
        written == 0) {
      ok = false;
      break;
    }
    done += written;
  }
  if (ok) {
    ok = FlushFileBuffers(h) != FALSE;
  }
  CloseHandle(h);
  if (!ok) {
    DeleteFileW(path.c_str());
  }
  return ok;
}

std::wstring EncodeBase64(const std::string& bytes) {
  static const char b64_table[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string res;
  res.reserve(((bytes.size() + 2) / 3) * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    uint32_t b = (static_cast<uint8_t>(bytes[i]) << 16);
    if (i + 1 < bytes.size()) b |= (static_cast<uint8_t>(bytes[i + 1]) << 8);
    if (i + 2 < bytes.size()) b |= static_cast<uint8_t>(bytes[i + 2]);
    res.push_back(b64_table[(b >> 18) & 0x3F]);
    res.push_back(b64_table[(b >> 12) & 0x3F]);
    res.push_back((i + 1 < bytes.size()) ? b64_table[(b >> 6) & 0x3F] : '=');
    res.push_back((i + 2 < bytes.size()) ? b64_table[b & 0x3F] : '=');
  }
  return WidenUtf8(res);
}

std::wstring GetImageMimeType(const std::wstring& filename) {
  size_t dot = filename.find_last_of(L'.');
  if (dot == std::wstring::npos) return L"image/png";
  std::wstring ext = filename.substr(dot);
  for (auto& c : ext) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  if (ext == L".jpg" || ext == L".jpeg") return L"image/jpeg";
  if (ext == L".gif") return L"image/gif";
  if (ext == L".webp") return L"image/webp";
  if (ext == L".svg") return L"image/svg+xml";
  if (ext == L".bmp") return L"image/bmp";
  return L"image/png";
}

// Returns the directory of a file path (or "." for a bare name).
std::wstring DirOfPath(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return L".";
  }
  return path.substr(0, slash);
}

// Try to read a bitmap from the clipboard; returns null on failure.
HBITMAP ClipboardBitmap(HWND owner) {
  if (!OpenClipboard(owner)) {
    return nullptr;
  }
  HBITMAP out = nullptr;
  if (IsClipboardFormatAvailable(CF_DIB)) {
    HANDLE h = GetClipboardData(CF_DIB);
    if (h) {
      // CF_DIB gives a packed BITMAPINFO + pixels.
      const BYTE* dib = static_cast<const BYTE*>(GlobalLock(h));
      if (dib) {
        const auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(dib);
        DWORD extra = 0;
        if (bih->biSize == sizeof(BITMAPINFOHEADER)) {
          if (bih->biCompression == BI_BITFIELDS) {
            extra += 12;
          } else if (bih->biCompression == 6 /* BI_ALPHABITFIELDS */) {
            extra += 16;
          }
        }
        if (bih->biClrUsed > 0) {
          extra += bih->biClrUsed * 4;
        } else if (bih->biBitCount > 0 && bih->biBitCount <= 8) {
          extra += (1u << bih->biBitCount) * 4;
        }
        void* bits = const_cast<BYTE*>(dib + bih->biSize + extra);
        HDC dc = GetDC(nullptr);
        out = CreateDIBitmap(dc, bih, CBM_INIT, bits,
                             reinterpret_cast<const BITMAPINFO*>(dib),
                             DIB_RGB_COLORS);
        ReleaseDC(nullptr, dc);
        GlobalUnlock(h);
      }
    }
  }
  if (!out && IsClipboardFormatAvailable(CF_BITMAP)) {
    HANDLE h = GetClipboardData(CF_BITMAP);
    if (h) {
      HBITMAP src = static_cast<HBITMAP>(h);
      BITMAP bm{};
      if (GetObjectW(src, sizeof(bm), &bm)) {
        HDC dc = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(dc);
        HDC mem2 = CreateCompatibleDC(dc);
        HBITMAP copy = CreateCompatibleBitmap(dc, bm.bmWidth, bm.bmHeight);
        HGDIOBJ old = SelectObject(mem, src);
        HGDIOBJ old2 = SelectObject(mem2, copy);
        BitBlt(mem2, 0, 0, bm.bmWidth, bm.bmHeight, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        SelectObject(mem2, old2);
        DeleteDC(mem);
        DeleteDC(mem2);
        ReleaseDC(nullptr, dc);
        out = copy;
      }
    }
  }
  CloseClipboard();
  return out;
}

}  // namespace

bool NotesWindow::Create(HINSTANCE instance) {
  path_ = JoinPath(NotesLibraryDir(true), L"notes.rtf");
  LoadLibraryW(L"Msftedit.dll");
  {
    static ULONG_PTR gdi_token = 0;
    if (!gdi_token) {
      Gdiplus::GdiplusStartupInput in;
      Gdiplus::GdiplusStartup(&gdi_token, &in, nullptr);
    }
  }
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_TREEVIEW_CLASSES};
  InitCommonControlsEx(&icc);

  // Clean white stage + cool gray library rail.
  content_bg_ = RGB(255, 255, 255);
  card_bg_ = RGB(255, 255, 255);
  rail_bg_ = RGB(243, 246, 248);
  text_color_ = RGB(34, 48, 62);
  muted_color_ = RGB(92, 113, 133);
  border_color_ = RGB(220, 227, 233);
  if (bg_brush_) {
    DeleteObject(bg_brush_);
  }
  if (card_brush_) {
    DeleteObject(card_brush_);
  }
  if (rail_brush_) {
    DeleteObject(rail_brush_);
  }
  bg_brush_ = CreateSolidBrush(content_bg_);
  card_brush_ = CreateSolidBrush(card_bg_);
  rail_brush_ = CreateSolidBrush(rail_bg_);
  toast_ = false;

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = NotesWindow::WndProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = bg_brush_;
  wc.lpszClassName = kClassName;
  RegisterClassExW(&wc);

  const RECT work = PrimaryWorkArea();
  POINT mid{(work.left + work.right) / 2, (work.top + work.bottom) / 2};
  const int dpi = DpiAtPoint(mid);
  const int max_w = (std::max)(480, static_cast<int>(work.right - work.left) * 92 / 100);
  const int max_h = (std::max)(360, static_cast<int>(work.bottom - work.top) * 92 / 100);
  int ww = (std::min)(max_w, ScalePxForDpi(960, dpi));
  int wh = (std::min)(max_h, ScalePxForDpi(640, dpi));
  ww = (std::max)((std::min)(640, max_w), ww);
  wh = (std::max)((std::min)(420, max_h), wh);
  const int x = work.left + (std::max)(0, static_cast<int>(work.right - work.left - ww) / 2);
  const int y = work.top + (std::max)(0, static_cast<int>(work.bottom - work.top - wh) / 2);
  hwnd_ = CreateWindowExW(
      WS_EX_APPWINDOW, kClassName,
      IsDevRuntime() ? L"DeskNote [dev]" : L"DeskNote",
      WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, ww, wh,
      nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

  // 跨进程广播的「上次会话」基线：启动时即记录，否则 DeskNote 启动后
  // 第一次收到别处登出/换号广播时无从区分被动登出与同账号轮换，
  // 也就无法给被动登出/换号 toast。
  last_session_init_ = true;
  last_session_logged_in_ = VaultHttpLoggedIn();
  last_session_login_ =
      last_session_logged_in_ ? VaultHttpSessionLogin() : std::wstring();
  // 401 过期统一提示：DeskNote 是独立进程，此回调槽与主程序
  // app.cpp 的注册互不冲突（各进程一份）。回调在请求线程触发，
  // 只投递消息，toast/刷新在 UI 线程做。Destroy 时注销。
  VaultHttpSetOnSessionExpired([hwnd = hwnd_]() {
    if (hwnd) {
      PostMessageW(hwnd, kMsgAccountSessionExpired, 0, 0);
    }
  });

  HMENU menu = CreateMenu();
  HMENU file = CreatePopupMenu();
  AppendMenuW(file, MF_STRING, kMenuNewTab, L"新建本地文档\tCtrl+N");
  AppendMenuW(file, MF_STRING, kMenuNewOnline, Tr("notes_menu_new_online").c_str());
  AppendMenuW(file, MF_STRING, kMenuOpen, L"打开…\tCtrl+O");
  AppendMenuW(file, MF_STRING, kMenuCloseTab, L"关闭页签\tCtrl+W");
  AppendMenuW(file, MF_STRING, kMenuDeleteFile, L"删除文件并关闭…");
  AppendMenuW(file, MF_STRING, kMenuRestoreDeleted, Tr("notes_menu_restore_deleted").c_str());
  AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(file, MF_STRING, kMenuSave, L"保存\tCtrl+S");
  AppendMenuW(file, MF_STRING, kMenuSaveAs, L"另存为…\tCtrl+Shift+S");
  AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(file, MF_STRING, kMenuExportWord, L"导出为 Word (.docx)…");
  AppendMenuW(file, MF_STRING, kMenuExportPdf, L"导出为 PDF (.pdf)…");
  AppendMenuW(file, MF_STRING, kMenuExportHtml, L"导出为 HTML 网页…");
  AppendMenuW(file, MF_STRING, kMenuExportMd, L"导出为 Markdown (含图片)…");
  AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
  // 当前本地笔记一键转云（同一文件继续编辑，同时开启云端同步）。
  // kMenuToOnline 的处理分支早就写好了，但一直没有菜单入口，用户只能靠侧边栏。
  AppendMenuW(file, MF_STRING, kMenuToOnline, Tr("notes_menu_to_online").c_str());
  AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(file, MF_STRING, kMenuPasteHtml, Tr("notes_paste_html").c_str());
  AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(file, MF_STRING, kMenuTpl, Tr("notes_template").c_str());
  AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(file, MF_STRING, kMenuCloseWindow, L"关闭窗口");
  file_menu_ = file;  // RefreshAccountChrome 按登录态增删在线入口
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(file), Tr("file").c_str());
  HMENU editm = CreatePopupMenu();
  AppendMenuW(editm, MF_STRING, kMenuUndo, L"撤销\tCtrl+Z");
  AppendMenuW(editm, MF_STRING, kMenuRedo, L"重做\tCtrl+Y");
  AppendMenuW(editm, MF_STRING, kMenuCut, L"剪切\tCtrl+X");
  AppendMenuW(editm, MF_STRING, kMenuCopy, L"复制\tCtrl+C");
  AppendMenuW(editm, MF_STRING, kMenuPaste, L"粘贴\tCtrl+V");
  AppendMenuW(editm, MF_STRING, kMenuSelectAll, L"全选\tCtrl+A");
  AppendMenuW(editm, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(editm, MF_STRING, kMenuFind, L"查找…\tCtrl+F");
  AppendMenuW(editm, MF_STRING, kMenuFindNext, L"查找下一个\tF3");
  AppendMenuW(editm, MF_STRING, kMenuFindPrev, L"查找上一个\tShift+F3");
  AppendMenuW(editm, MF_STRING, kMenuReplace, L"替换…\tCtrl+H");
  AppendMenuW(editm, MF_STRING, kMenuGotoLine, L"转到行…\tCtrl+G");
  AppendMenuW(editm, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(editm, MF_STRING, kMenuDupLine, L"复制当前行\tCtrl+D");
  AppendMenuW(editm, MF_STRING, kMenuMoveLineUp, L"上移当前行\tCtrl+Shift+↑");
  AppendMenuW(editm, MF_STRING, kMenuMoveLineDown,
              L"下移当前行\tCtrl+Shift+↓");
  AppendMenuW(editm, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(editm, MF_STRING, kMenuToggleBookmark,
              L"切换书签\tCtrl+F2");
  AppendMenuW(editm, MF_STRING, kMenuNextBookmark, L"下一书签\tF2");
  AppendMenuW(editm, MF_STRING, kMenuPrevBookmark, L"上一书签\tShift+F2");
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(editm),
              Tr("edit").c_str());
  HMENU view = CreatePopupMenu();
  AppendMenuW(view, MF_STRING, kMenuEditMode, L"编辑 / 源码视图\tCtrl+E");
  AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(view, MF_STRING, kMenuBigger, L"放大字体\tCtrl++");
  AppendMenuW(view, MF_STRING, kMenuSmaller, L"缩小字体\tCtrl+-");
  AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(view, MF_STRING | MF_CHECKED, kMenuWrap, L"自动换行(&W)");
  AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(view, MF_STRING, kMenuSidebar, L"侧边栏\tCtrl+Shift+E");
  AppendMenuW(view, MF_STRING, kMenuOutline, L"大纲（浮层）\tCtrl+Shift+O");
  AppendMenuW(view, MF_STRING, kMenuFocus, L"专注模式\tF11");
  AppendMenuW(view, MF_STRING, kMenuTypewriter, L"打字机模式\tCtrl+Shift+T");
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(view),
              Tr("view").c_str());
  // Format menu removed — toolbar + Ctrl+B/I/U/K (and Shift+Enter soft break).
  HMENU help = CreatePopupMenu();
  AppendMenuW(help, MF_STRING, kMenuHelp, L"DeskNote 使用说明\tF1");
  AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(help, MF_STRING, kMenuCleanOrphanAssets,
              L"清理未引用的图片…");
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(help), Tr("help").c_str());
  menu_ = menu;
  SetMenu(hwnd_, menu);
  BuildAccelerators();

  {
    static bool tab_class_once = false;
    if (!tab_class_once) {
      WNDCLASSEXW tc{};
      tc.cbSize = sizeof(tc);
      tc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
      tc.lpfnWndProc = NotesWindow::TabsProc;
      tc.hInstance = instance;
      tc.hCursor = LoadCursor(nullptr, IDC_ARROW);
      tc.hbrBackground = nullptr;
      tc.lpszClassName = L"DeskNoteTabBar";
      RegisterClassExW(&tc);
      tab_class_once = true;
    }
  }
  tabs_ = CreateWindowExW(
      0, L"DeskNoteTabBar", Tr("a11y_notes_tabs").c_str(),
      WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP, 0, 0,
      300, 40, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTabsId)),
      instance, nullptr);
  tabs_proc_ = nullptr;

  edit_ = CreateWindowExW(
      0, MSFTEDIT_CLASS, L"",
      WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL |
          ES_WANTRETURN | ES_SAVESEL,
      6, 6, 300, 220, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditId)), instance, nullptr);
  if (!edit_) {
    edit_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL |
            ES_WANTRETURN,
        6, 6, 300, 220, hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditId)), instance,
        nullptr);
  }
  if (!edit_) {
    return false;
  }
  edit_proc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
      edit_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(NotesWindow::EditProc)));
  SendMessageW(edit_, EM_SETBKGNDCOLOR, 0, card_bg_);
  SendMessageW(edit_, EM_SETEVENTMASK, 0,
               ENM_CHANGE | ENM_SELCHANGE | ENM_SCROLL);
  SetFontSize(font_pt_);
  ApplyWordWrap();
  ApplyChrome();
  EnsureTitleEdit();
  EnsureGutter();
  // Right outline strip/list removed.
  sidebar_search_ = CreateWindowExW(
      0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL, 6, 6, 120, 22,
      hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSidebarSearchId)), instance,
      nullptr);
  // Owner-draw quiet chrome (no native 3D / system blue).
  sidebar_new_ = CreateWindowExW(
      0, L"BUTTON", Tr("a11y_notes_new").c_str(), WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 130, 6,
      28, 28, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSidebarNewId)), instance,
      nullptr);
  sidebar_refresh_ = CreateWindowExW(
      0, L"BUTTON", Tr("a11y_notes_refresh").c_str(), WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
      186, 6, 28, 28, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSidebarRefreshId)), instance,
      nullptr);
  sidebar_account_ = CreateWindowExW(
      0, L"BUTTON", Tr("a11y_notes_account").c_str(), WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 240,
      36, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSidebarAccountId)), instance,
      nullptr);
  // 账号条全文 tooltip（F2-13）：长账号名被 DT_END_ELLIPSIS 截断
  // 时悬停看全；文本在 RefreshAccountChrome 按三态更新。
  if (sidebar_account_) {
    account_tooltip_ = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr,
        instance, nullptr);
    if (account_tooltip_) {
      TOOLINFOW ti{};
      ti.cbSize = sizeof(ti);
      ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
      ti.hwnd = hwnd_;
      ti.uId = reinterpret_cast<UINT_PTR>(sidebar_account_);
      ti.lpszText = const_cast<wchar_t*>(L"");
      SendMessageW(account_tooltip_, TTM_ADDTOOLW, 0,
                   reinterpret_cast<LPARAM>(&ti));
      SendMessageW(account_tooltip_, TTM_SETMAXTIPWIDTH, 0, 420);
    }
  }
  sidebar_ = CreateWindowExW(
      0, WC_TREEVIEWW, Tr("a11y_notes_list").c_str(),
      // Fallback rail (WebView unavailable): guide lines so hierarchy reads
      // as a tree, matching the WebView rail's folder guide lines.
      WS_CHILD | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT |
          TVS_SHOWSELALWAYS | TVS_EDITLABELS | TVS_FULLROWSELECT |
          TVS_NOHSCROLL | TVS_TRACKSELECT,
      6, 30, 150, 200, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSidebarId)), instance,
      nullptr);
  if (sidebar_) {
    SetWindowTheme(sidebar_, L"", L"");
    TreeView_SetItemHeight(sidebar_, 24);
    TreeView_SetIndent(sidebar_, 16);
    sidebar_proc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
        sidebar_, GWLP_WNDPROC,
        reinterpret_cast<LONG_PTR>(NotesWindow::SidebarProc)));
    // Restore the user's drag order before the first tree build.
    LoadSidebarOrder();
  }
  if (sidebar_new_) {
    SetWindowTheme(sidebar_new_, L"", L"");
  }
  if (sidebar_refresh_) {
    SetWindowTheme(sidebar_refresh_, L"", L"");
  }
  // Top-right preview/edit chip removed.
  // Hover invalidate for owner-draw quiet buttons.
  auto hook_btn = [](HWND btn) {
    if (!btn) {
      return;
    }
    struct BtnSubclass {
      static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                   UINT_PTR id, DWORD_PTR) {
        if (msg == WM_NCDESTROY) {
          RemoveWindowSubclass(hwnd, &BtnSubclass::Proc, id);
        } else if (msg == WM_MOUSEMOVE) {
          TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
          TrackMouseEvent(&tme);
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (msg == WM_MOUSELEAVE || msg == WM_LBUTTONDOWN ||
                   msg == WM_LBUTTONUP || msg == WM_SETFOCUS ||
                   msg == WM_KILLFOCUS) {
          // Focus changes repaint too: owner-draw draws the keyboard
          // focus ring from ODS_FOCUS (AUDIT5 A4).
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
      }
    };
    SetWindowSubclass(btn, &BtnSubclass::Proc, 1, 0);
  };
  hook_btn(sidebar_new_);
  hook_btn(sidebar_refresh_);
  hook_btn(sidebar_account_);
  sidebar_results_ = CreateWindowExW(
      0, L"LISTBOX", Tr("a11y_notes_results").c_str(),
      WS_CHILD | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
      6, 30, 150, 200,
      hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSidebarResultsId)),
      instance, nullptr);
  if (sidebar_results_) {
    SetWindowTheme(sidebar_results_, L"", L"");
  }
  if (sidebar_) {
    ShowWindow(sidebar_, SW_HIDE);
  }
  if (sidebar_search_) {
    ShowWindow(sidebar_search_, SW_HIDE);
    SetWindowTheme(sidebar_search_, L"", L"");
    SendMessageW(sidebar_search_, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"搜索笔记…"));
    SendMessageW(sidebar_search_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                 MAKELPARAM(8, 8));
  }
  if (sidebar_new_) {
    ShowWindow(sidebar_new_, SW_HIDE);
  }
  if (sidebar_refresh_) {
    ShowWindow(sidebar_refresh_, SW_HIDE);
  }
  if (sidebar_results_) {
    ShowWindow(sidebar_results_, SW_HIDE);
  }
  status_ = CreateWindowExW(
      0, L"STATIC", L"",
      WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | SS_NOTIFY, 0, 0, 200,
      kStatusBarH, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kStatusId)),
      instance, nullptr);
  if (status_) {
    if (font_) {
      SendMessageW(status_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    }
    status_proc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
        status_, GWLP_WNDPROC,
        reinterpret_cast<LONG_PTR>(NotesWindow::StatusProc)));
  }
  DragAcceptFiles(hwnd_, TRUE);
  NotesWarmWebViewEnv();
  web_.Create(hwnd_);
  MistWarmMessageEnv();  // Prefetch mist confirm card (delete / alerts).
  EnsureDropTarget();
  RegisterDropOnHwnd(edit_);
  RegisterDropOnHwnd(tabs_);
  RegisterDropOnHwnd(sidebar_);
  // WebView surface: AllowExternalDrop + NavigationStarting; host margins OLE.
  RegisterDropOnSubtree(web_.Host());
  auto on_drop = [this](const std::vector<std::wstring>& paths) {
    HandleDroppedPaths(paths);
  };
  web_.on_external_drop = on_drop;
  preview_web_.on_external_drop = on_drop;
  web_.on_upload_image = [this](const std::wstring& name,
                                const std::wstring& mime,
                                const std::wstring& data_url) -> std::wstring {
    const std::wstring base_dir = NoteBaseDir();
    const std::wstring assets_dir = JoinPath(base_dir, L"assets");
    CreateDirectoryW(assets_dir.c_str(), nullptr);
    web_.SetAssetBaseDir(base_dir);
    const std::wstring rel =
        SaveDataUrlToAssets(assets_dir, name, mime, data_url);
    if (rel.empty()) {
      return rel;
    }
    MarkDirty();
    // Attach the binary to the cloud note as well; otherwise the Markdown
    // reference is dead on any other device. Determine the note id for both
    // online tabs and locally-synced files.
    int asset_note_id = 0;
    if (IsOnlineNotePath(path_)) {
      asset_note_id = OnlineNoteIdFromPath(path_);
    } else if (!path_.empty()) {
      if (const auto* link = FindNoteCloudLink(cloud_sync_, path_)) {
        // Foreign/legacy link: its note_id may collide with another note
        // in the current account — never upload assets onto it.
        if (NoteCloudLinkUsableForCurrent(*link)) {
          asset_note_id = link->note_id;
        }
      }
    }
    if (asset_note_id > 0 && VaultHttpLoggedIn()) {
      const size_t slash = rel.find_last_of(L'/');
      const std::wstring leaf =
          slash == std::wstring::npos ? rel : rel.substr(slash + 1);
      const size_t comma = data_url.find(L',');
      const std::wstring b64 =
          comma == std::wstring::npos ? data_url : data_url.substr(comma + 1);
      // 对齐服务端 worker.js 配额：单图上限 1,400,000 字节（1,900,000 base64 字符）
      constexpr size_t kServerAssetCapB64 = 1900000u;
      if (b64.size() > kServerAssetCapB64) {
        LogLineA("[notes] asset '%ls' too large for cloud (%d b64 bytes) — "
                 "kept locally only",
                 leaf.c_str(), static_cast<int>(b64.size()));
        if (status_) {
          SetWindowTextW(status_, Tr("notes_asset_cap_status").c_str());
        }
        ShowToast(Tr("notes_asset_cap_toast"));
      } else {
        // note_id 归属校验在 UI 线程做、上传在后台线程：捕获期望会话
        // 传进请求，线程执行前换号则中止，不把图片传到新账号同 id 笔记。
        const VaultExpectedSession expected =
            VaultHttpCaptureExpectedSession();
        std::thread([asset_note_id, leaf, mime, b64, expected]() {
          if (!VaultHttpPutNoteAsset(asset_note_id, leaf, mime,
                                     NarrowUtf8(b64), expected, nullptr)) {
            LogLineA("[notes] asset upload failed for '%ls' (note %d) — will "
                     "be missing on other devices",
                     leaf.c_str(), asset_note_id);
          }
        }).detach();
      }
    }
    return rel;
  };
  web_.on_pick_image = [this]() {
    if (hwnd_ && IsWindow(hwnd_)) {
      PostMessageW(hwnd_, WM_APP + 96, 0, 0);
    }
  };
  web_.on_dirty = [this](bool real_input) {
    // Immediate (no markdown body) — covers the 150ms changed debounce window.
    // Real source-view input is not a Toast echo and must survive the
    // post-Save quiet window (otherwise typing right after Ctrl+S is lost).
    MarkDirty(/*toast_echo=*/!real_input);
  };
  web_.on_changed = [this]() {
    // Cache already updated in OnWebMessage. Mirror to RichEdit only on
    // Save / SyncFromWysiwyg / tab switch — not every keystroke.
    MarkDirty(/*toast_echo=*/true);
    SyncCurrentTabTitleHint();
  };
  web_.on_save = [this]() { SaveAsync(true); };
  web_.on_caret = [this](int line, int col) {
    if (line > 0 && (line != web_caret_line_ || col != web_caret_col_)) {
      web_caret_line_ = line;
      web_caret_col_ = col;
      UpdateStatusBar();
    }
  };
  web_.on_context_menu = [this](POINT pt, bool has_sel) {
    HandleWysiwygContextMenu(pt, has_sel);
  };
  web_.on_font_prefs = [this](const std::wstring& face, int pt) {
    // Toolbar owns the live style; only persist host prefs (avoid re-Eval loop).
    std::wstring next = face;
    if (_wcsicmp(next.c_str(), L"SimSun") == 0 || next == L"宋体") {
      next = L"SimSun";
    } else {
      next = L"Microsoft YaHei";
    }
    bool changed = false;
    if (_wcsicmp(font_face_.c_str(), next.c_str()) != 0) {
      font_face_ = std::move(next);
      changed = true;
    }
    if (pt >= 8 && pt <= 48 && font_pt_ != pt) {
      font_pt_ = pt;
      changed = true;
    }
    if (changed) {
      if (font_) {
        DeleteObject(font_);
        font_ = nullptr;
      }
      HDC hdc = GetDC(nullptr);
      const int height = -MulDiv(font_pt_, GetDeviceCaps(hdc, LOGPIXELSY), 72);
      ReleaseDC(nullptr, hdc);
      font_ = CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          VARIABLE_PITCH | FF_SWISS, font_face_.c_str());
      if (edit_) {
        SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
      }
      SyncFontControls();
      PersistViewSettings();
    }
  };
  web_.on_document_ready = [this]() {
    // Toast applied a (re)set document: run a deferred search-hit jump now
    // that the new content is actually in the page. The source-mode re-assert
    // is queued just before this callback, so our ExecuteScript lands after it.
    if (!wysiwyg_ || toast_) {
      return;
    }
    if (pending_goto_line_ >= 0 && MarkdownSourceActive()) {
      const int line = pending_goto_line_;
      pending_goto_line_ = -1;
      web_.SourceCommand(L"gotoLineSelect",
                         std::wstring(L"{\"line\":") +
                             std::to_wstring(line) + L"}");
    }
  };
  web_.on_content_ready = [this]() {
    // WebView2 + Toast cold-start can take seconds — keep RichEdit staging
    // until the first painted set, then reveal WYSIWYG (Typora-class open).
    if (!wysiwyg_ || toast_) {
      return;
    }
    // 仅在冷启动或从隐藏/RichEdit 态切回可见时才重排整窗并推送字体；
    // 常规 WYSIWYG 切页中宿主已就位可见且 RichEdit 已隐藏，避免重复触发整窗 MoveWindow 与双 WebView2 IPC。
    const bool edit_hidden = !edit_ || !IsWindowVisible(edit_);
    if (web_.Host() && IsWindowVisible(web_.Host()) && edit_hidden &&
        layout_wysiwyg_ && layout_w_ > 0) {
      return;
    }
    layout_w_ = -1;  // bust LayoutClient early-out (wysiwyg_ already true)
    ApplyWysiwygVisibility();
    LayoutClient();
    PushEditorFontToWeb();
    FocusActiveEditor(false);
  };
  web_.on_source_mode_changed = [this](bool on) {
    EnsureTabStates();
    if (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_states_.size())) {
      tab_states_[static_cast<size_t>(tab_index_)].source_view = on;
    }
    UpdateModeStrip();
    RefreshTitle();
  };
  web_.on_title_from_source = [this](const std::wstring& title, int level) {
    // Title line edited in the full-document source view. Mirror it into
    // the native title field (SetNativeTitleText suppresses EN_CHANGE,
    // so no PushNativeTitleToWeb echo back into the textarea) and run
    // the same label/filename sync a title-strip edit would. Without
    // this, save-compose would revert the source title edit.
    if (loading_ || !wysiwyg_) {
      return;
    }
    const int target_level =
        title.find_first_not_of(L" \t\r\n") == std::wstring::npos ? 1 : level;
    EnsureTabStates();
    const bool same_title = (NativeTitleText() == title);
    const bool same_level =
        tab_index_ < 0 || tab_index_ >= static_cast<int>(tab_states_.size()) ||
        tab_states_[static_cast<size_t>(tab_index_)].title_level == target_level;
    if (same_title && same_level) {
      return;
    }
    if (!same_title) {
      SetNativeTitleText(title);
    }
    MarkDirty();
    if (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_states_.size())) {
      auto& st = tab_states_[static_cast<size_t>(tab_index_)];
      st.title_hint = title;
      st.title_level = target_level;
    }
    RefreshCurrentTabLabel();
    RefreshTitle();
    RefreshSidebarLabelForPath(path_);
    if (library_web_.Host() && IsWindowVisible(library_web_.Host())) {
      UpdateLibraryRailTitleOnly(path_);
    }
    SchedulePersistTabs();
    ScheduleSyncFilenameToTitle();
  };
  web_.on_find = [this](bool replace) { ShowFind(replace); };
  web_.on_find_again = [this](bool down) { FindAgain(down); };
  web_.on_need_content = [this]() {
    // Boot race: prefer RichEdit load buffer, then cache. Do not go through
    // CurrentPlainText() — in WYSIWYG that reads cache and can re-push "".
    std::wstring md;
    if (edit_) {
      const int len = GetWindowTextLengthW(edit_);
      if (len > 0) {
        md.assign(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(edit_, md.data(), len + 1);
        md.resize(static_cast<size_t>(len));
      }
    }
    if (md.empty()) {
      md = web_.CachedMarkdown();
    }
    // Body-only staging → rejoin native title before pushing Toast.
    if (!md.empty()) {
      md = ComposeMarkdownWithNativeTitle(md);
    }
    if (!LooksLikeEmptyMarkdownSeed(md) || web_.CachedMarkdown().empty()) {
      web_.SetMarkdown(md, NoteBaseDir());
    }
  };
  {
    // 跟随 DeskTidy UI 主题；ApplyUiTheme() 在 Create 后会再推一次校准。
    const std::wstring theme =
        ui_theme_ == "obsidian" ? L"dark" : L"light";
    web_.SetTheme(theme);
    preview_web_.SetTheme(theme);
  }
  LoadTabSession();
  // Same for the pin/lock lists: entries for files that are gone only ever add
  // noise (they are persisted back out every save) and would silently apply
  // again if a file with that exact path ever reappeared.
  auto drop_missing = [](std::vector<std::wstring>* list) {
    if (!list) {
      return;
    }
    list->erase(std::remove_if(list->begin(), list->end(),
                               [](const std::wstring& p) {
                                 if (p.empty() || IsOnlineNotePath(p)) {
                                   return false;
                                 }
                                 return GetFileAttributesW(p.c_str()) ==
                                        INVALID_FILE_ATTRIBUTES;
                               }),
                list->end());
  };
  drop_missing(&pinned_paths_);
  drop_missing(&locked_paths_);
  // Drop tabs whose file no longer exists (deleted between runs, moved outside
  // DeskNote, or removed by another tab action). Restoring them produced a tab
  // that looks fine but cannot be saved, and the editor then wrote a brand-new
  // file at a path the user thought was gone. online:// entries are virtual and
  // always kept.
  if (!tab_paths_.empty()) {
    std::vector<std::wstring> kept;
    std::vector<TabState> kept_states;
    int new_index = 0;
    const int old_index =
        (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_paths_.size()))
            ? tab_index_
            : 0;
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      const std::wstring& tp = tab_paths_[i];
      const bool ok = tp.empty() || IsOnlineNotePath(tp) ||
                      GetFileAttributesW(tp.c_str()) != INVALID_FILE_ATTRIBUTES;
      if (!ok) {
        continue;
      }
      if (static_cast<int>(i) == old_index) {
        new_index = static_cast<int>(kept.size());
      }
      kept.push_back(tp);
      kept_states.push_back(i < tab_states_.size() ? tab_states_[i]
                                                   : TabState{});
    }
    if (kept.size() != tab_paths_.size()) {
      tab_paths_ = std::move(kept);
      tab_states_ = std::move(kept_states);
      tab_index_ = new_index;
    }
  }
  // online:// 页签仅在归属账号登录时恢复（B-P1-7）：未登录、异账号
  // 登录、或旧格式无归属时都不渲染占位/旧标题、不给云标，页签本体
  // 延期保留（PersistTabs 并回会话含 owner、同账号登录后插回），
  // 本地页签照常。同 id 在异账号下是另一篇笔记，绝不串号恢复。
  EnsureTabStates();
  auto online_tab_restorable = [&](size_t i) {
    return IsOnlineNotePath(tab_paths_[i]) && i < tab_states_.size() &&
           OnlineOwnerMatchesCurrent(tab_states_[i].online_owner);
  };
  bool has_deferred_online = false;
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (IsOnlineNotePath(tab_paths_[i]) && !online_tab_restorable(i)) {
      has_deferred_online = true;
      break;
    }
  }
  if (has_deferred_online) {
    EnsureTabStates();
    std::vector<std::wstring> kept_paths;
    std::vector<TabState> kept_states;
    int kept_index = 0;
    bool current_kept = false;
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      if (IsOnlineNotePath(tab_paths_[i]) && !online_tab_restorable(i)) {
        DeferredOnlineTab deferred;
        deferred.path = tab_paths_[i];
        deferred.state = i < tab_states_.size() ? tab_states_[i] : TabState{};
        deferred.index = i;
        deferred.owner = deferred.state.online_owner;
        deferred.deferred_since = deferred.state.deferred_since;
        if (deferred.deferred_since <= 0) {
          deferred.deferred_since = NoteCloudUnixNow();
        }
        deferred_online_tabs_.push_back(std::move(deferred));
        continue;
      }
      if (static_cast<int>(i) == tab_index_) {
        kept_index = static_cast<int>(kept_paths.size());
        current_kept = true;
      }
      kept_paths.push_back(tab_paths_[i]);
      kept_states.push_back(i < tab_states_.size() ? tab_states_[i]
                                                   : TabState{});
    }
    if (!deferred_online_tabs_.empty()) {
      tab_paths_ = std::move(kept_paths);
      tab_states_ = std::move(kept_states);
      // 当前页是被延期的在线页：落到相邻本地页（同序号或最后一页），
      // 全部延期时 tab_paths_ 为空，下面会种子本地默认页。
      tab_index_ = current_kept
                       ? kept_index
                       : (std::min)(tab_index_,
                                    static_cast<int>(tab_paths_.size()) - 1);
      if (tab_index_ < 0) {
        tab_index_ = 0;
      }
    }
  }
  PruneDeferredOnlineTabs();
  LoadAndSweepCloudSync();
  // Recover online-note bodies that were queued for upload but never sent
  // before the previous run exited (offline / not logged in). The queue is
  // process-scoped in notes_cloud_sync; re-arming the worker here means the
  // edit still reaches the cloud once a session is available.
  if (NoteCloudPushRecoverPending()) {
    g_cloud_push_notify_hwnd.store(hwnd_, std::memory_order_release);
    EnsureCloudPushWorker();
  }
  LoadViewSettings();
  EnsureFontControls();
  ApplyEditorFont();
  SyncFontControls();
  ApplyUiFonts();
  if (tab_paths_.empty()) {
    tab_paths_.push_back(path_);
    tab_index_ = 0;
  }
  if (tab_index_ < 0 || tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = 0;
  }
  path_ = tab_paths_[static_cast<size_t>(tab_index_)];
  RebuildTabControl();
  Load();
  ApplyWordWrap();
  ApplyViewMenuChecks();
  if (sidebar_visible_) {
    RebuildSidebar();
  }
  outline_ = false;
  preview_ = false;
  if (always_on_top_ && !toast_) {
    CheckMenuItem(menu_, kMenuAlwaysOnTop, MF_BYCOMMAND | MF_CHECKED);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
  }
  UpdateModeStrip();
  LayoutClient();
  EnsureMarkdownEditor(true);
  RefreshTitle();
  UpdateStatusBar();
  PersistViewSettings();
  // Status chrome; word-count is cached so a modest interval is enough.
  SetTimer(hwnd_, kStatusTimer, 800, nullptr);
  // 首帧前按登录态收口文件菜单/↻/云标（未登录摘除在线入口）。
  RefreshAccountChrome();
  return true;
}

void NotesWindow::SetFontSize(int pt) {
  if (pt < 8) {
    pt = 8;
  }
  if (pt > 48) {
    pt = 48;
  }
  if (font_pt_ == pt) {
    SyncFontControls();
    return;
  }
  font_pt_ = pt;
  ApplyEditorFont();
  SyncFontControls();
  SchedulePersistViewSettings();
}

void NotesWindow::SetFontFace(const std::wstring& face) {
  std::wstring next = face;
  if (_wcsicmp(next.c_str(), L"SimSun") == 0 ||
      next == L"宋体") {
    next = L"SimSun";
  } else {
    next = L"Microsoft YaHei";
  }
  if (_wcsicmp(font_face_.c_str(), next.c_str()) == 0) {
    SyncFontControls();
    return;
  }
  font_face_ = std::move(next);
  if (font_) {
    DeleteObject(font_);
    font_ = nullptr;
  }
  ApplyEditorFont();
  SyncFontControls();
  PersistViewSettings();
}

void NotesWindow::EnsureFontControls() {
  if (!hwnd_ || (font_face_combo_ && font_size_combo_ && font_smaller_btn_ &&
                 font_bigger_btn_)) {
    return;
  }
  HINSTANCE inst = GetModuleHandleW(nullptr);
  if (!font_face_combo_) {
    font_face_combo_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP |
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL,
        0, 0, 120, 200, hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kFontFaceId)), inst,
        nullptr);
    if (font_face_combo_) {
      SendMessageW(font_face_combo_, CB_ADDSTRING, 0,
                   reinterpret_cast<LPARAM>(L"微软雅黑"));
      SendMessageW(font_face_combo_, CB_ADDSTRING, 0,
                   reinterpret_cast<LPARAM>(L"宋体"));
      // Default face: 微软雅黑 (index 0).
      SendMessageW(font_face_combo_, CB_SETCURSEL, 0, 0);
    }
  }
  if (!font_size_combo_) {
    font_size_combo_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP |
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL,
        0, 0, 64, 280, hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kFontSizeId)), inst,
        nullptr);
    if (font_size_combo_) {
      static const int kPts[] = {10, 11, 12, 14, 16, 18, 20, 22, 24, 28, 32};
      for (int pt : kPts) {
        wchar_t buf[8];
        swprintf_s(buf, L"%d", pt);
        SendMessageW(font_size_combo_, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(buf));
      }
    }
  }
  // Same command IDs as View · 放大/缩小 — BN_CLICKED hits kMenuBigger/Smaller.
  if (!font_smaller_btn_) {
    font_smaller_btn_ = CreateWindowExW(
        0, L"BUTTON", L"A-",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | BS_PUSHBUTTON |
            BS_CENTER,
        0, 0, 28, 24, hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kMenuSmaller)), inst,
        nullptr);
  }
  if (!font_bigger_btn_) {
    font_bigger_btn_ = CreateWindowExW(
        0, L"BUTTON", L"A+",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | BS_PUSHBUTTON |
            BS_CENTER,
        0, 0, 28, 24, hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kMenuBigger)), inst,
        nullptr);
  }
  if (ui_font_) {
    const WPARAM font = reinterpret_cast<WPARAM>(ui_font_);
    if (font_face_combo_) {
      SendMessageW(font_face_combo_, WM_SETFONT, font, TRUE);
    }
    if (font_size_combo_) {
      SendMessageW(font_size_combo_, WM_SETFONT, font, TRUE);
    }
    if (font_smaller_btn_) {
      SendMessageW(font_smaller_btn_, WM_SETFONT, font, TRUE);
    }
    if (font_bigger_btn_) {
      SendMessageW(font_bigger_btn_, WM_SETFONT, font, TRUE);
    }
  }
  SyncFontControls();
}

void NotesWindow::SyncFontControls() {
  if (font_face_combo_) {
    const int want =
        (_wcsicmp(font_face_.c_str(), L"SimSun") == 0) ? 1 : 0;
    if (SendMessageW(font_face_combo_, CB_GETCURSEL, 0, 0) != want) {
      SendMessageW(font_face_combo_, CB_SETCURSEL, want, 0);
    }
  }
  if (font_size_combo_) {
    wchar_t buf[8];
    swprintf_s(buf, L"%d", font_pt_);
    int idx = static_cast<int>(
        SendMessageW(font_size_combo_, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                     reinterpret_cast<LPARAM>(buf)));
    if (idx == CB_ERR) {
      // CBS_DROPDOWNLIST cannot display values absent from the list (A± / Ctrl+/-).
      idx = static_cast<int>(SendMessageW(font_size_combo_, CB_ADDSTRING, 0,
                                          reinterpret_cast<LPARAM>(buf)));
    }
    if (idx != CB_ERR &&
        SendMessageW(font_size_combo_, CB_GETCURSEL, 0, 0) != idx) {
      SendMessageW(font_size_combo_, CB_SETCURSEL, idx, 0);
    }
  }
}

void NotesWindow::PushEditorFontToWeb() {
  if (!web_.Ready()) {
    return;
  }
  const wchar_t* face = font_face_.c_str();
  if (!face || !*face) {
    face = L"Microsoft YaHei";
  }
  wchar_t script[384];
  swprintf_s(script,
             L"try{if(window.__desknoteSetEditorFont)"
             L"__desknoteSetEditorFont(\"%s\",%d);}catch(e){}",
             face, font_pt_);
  web_.EvalScript(script);
}

void NotesWindow::ApplyEditorFont() {
  if (font_) {
    DeleteObject(font_);
    font_ = nullptr;
  }
  HDC hdc = GetDC(nullptr);
  const int height = -MulDiv(font_pt_, GetDeviceCaps(hdc, LOGPIXELSY), 72);
  ReleaseDC(nullptr, hdc);
  // Chinese writing surface: 微软雅黑 / 宋体 (Typora-class body fonts).
  const wchar_t* face = font_face_.c_str();
  if (!face || !*face) {
    face = L"Microsoft YaHei";
  }
  font_ = CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                      CLEARTYPE_QUALITY, VARIABLE_PITCH | FF_SWISS, face);
  // RichEdit: Word-class — restyle selection only; bare caret updates typing
  // defaults. Never WM_SETFONT here (that rewrote the whole buffer).
  if (edit_ && !wysiwyg_) {
    CHARFORMAT2W cf{};
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_FACE | CFM_SIZE | CFM_CHARSET;
    cf.yHeight = font_pt_ * 20;  // twips
    cf.bCharSet = DEFAULT_CHARSET;
    wcsncpy_s(cf.szFaceName, face, _TRUNCATE);
    CHARRANGE cr{};
    SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    const WPARAM how = (cr.cpMin != cr.cpMax)
                           ? SCF_SELECTION
                           : (SCF_SELECTION | SCF_DEFAULT);
    SendMessageW(edit_, EM_SETCHARFORMAT, how,
                 reinterpret_cast<LPARAM>(&cf));
  } else if (edit_ && font_ && !IsWindowVisible(edit_)) {
    // Staging surface before WW paints — seed control default once.
    SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
  }
  // WW: host only restores the soft document default; toolbar applies marks
  // to the current selection inside the page.
  PushEditorFontToWeb();
}

void NotesWindow::ApplyUiFonts() {
  if (ui_font_) {
    DeleteObject(ui_font_);
    ui_font_ = nullptr;
  }
  if (ui_font_bold_) {
    DeleteObject(ui_font_bold_);
    ui_font_bold_ = nullptr;
  }
  // Match the menubar (工具栏) — NONCLIENTMETRICS lfMenuFont, not a larger
  // display size. Sidebar / tabs previously used 13pt and looked oversized.
  NONCLIENTMETRICS ncm{};
  ncm.cbSize = sizeof(ncm);
  HFONT menu_font = nullptr;
  if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
    menu_font = CreateFontIndirectW(&ncm.lfMenuFont);
    LOGFONTW bold = ncm.lfMenuFont;
    bold.lfWeight = FW_SEMIBOLD;
    ui_font_bold_ = CreateFontIndirectW(&bold);
  }
  if (!menu_font) {
    if (ui_font_bold_) {
      DeleteObject(ui_font_bold_);
      ui_font_bold_ = nullptr;
    }
    HDC hdc = GetDC(nullptr);
    const int height = -MulDiv(9, GetDeviceCaps(hdc, LOGPIXELSY), 72);
    ReleaseDC(nullptr, hdc);
    menu_font = CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
    ui_font_bold_ = CreateFontW(height, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE,
                                FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
  }
  ui_font_ = menu_font;
  if (!ui_font_) {
    return;
  }
  // Row height tracks menu font (≈9pt → ~22px @96dpi); floor for touch.
  HDC hdc_m = GetDC(nullptr);
  HFONT old_m = static_cast<HFONT>(SelectObject(hdc_m, ui_font_));
  TEXTMETRICW tm{};
  GetTextMetricsW(hdc_m, &tm);
  SelectObject(hdc_m, old_m);
  ReleaseDC(nullptr, hdc_m);
  const int row_h =
      (std::max)(22, static_cast<int>(tm.tmHeight) + 8);
  const WPARAM font = reinterpret_cast<WPARAM>(ui_font_);
  if (tabs_) {
    SendMessageW(tabs_, WM_SETFONT, font, TRUE);
  }
  if (status_) {
    SendMessageW(status_, WM_SETFONT, font, TRUE);
  }
  if (sidebar_) {
    SendMessageW(sidebar_, WM_SETFONT, font, TRUE);
    TreeView_SetItemHeight(sidebar_, row_h);
    TreeView_SetIndent(sidebar_, 16);
  }
  if (sidebar_search_) {
    SendMessageW(sidebar_search_, WM_SETFONT, font, TRUE);
  }
  if (sidebar_results_) {
    SendMessageW(sidebar_results_, WM_SETFONT, font, TRUE);
  }
  if (outline_list_) {
    SendMessageW(outline_list_, WM_SETFONT, font, TRUE);
  }
  if (outline_strip_) {
    SendMessageW(outline_strip_, WM_SETFONT, font, TRUE);
  }
  if (mode_strip_) {
    SendMessageW(mode_strip_, WM_SETFONT, font, TRUE);
  }
  if (font_face_combo_) {
    SendMessageW(font_face_combo_, WM_SETFONT, font, TRUE);
  }
  if (font_size_combo_) {
    SendMessageW(font_size_combo_, WM_SETFONT, font, TRUE);
  }
  if (font_smaller_btn_) {
    SendMessageW(font_smaller_btn_, WM_SETFONT, font, TRUE);
  }
  if (font_bigger_btn_) {
    SendMessageW(font_bigger_btn_, WM_SETFONT, font, TRUE);
  }
  ApplyTitleFont();
}

void NotesWindow::ApplyChrome() {
  if (!hwnd_) {
    return;
  }
  const COLORREF frame = toast_ ? RGB(255, 248, 220) : content_bg_;
  const COLORREF edit_bg = toast_ ? frame : card_bg_;
  HBRUSH old = bg_brush_;
  bg_brush_ = CreateSolidBrush(frame);
  SetClassLongPtrW(hwnd_, GCLP_HBRBACKGROUND,
                   reinterpret_cast<LONG_PTR>(bg_brush_));
  if (old && old != bg_brush_) {
    DeleteObject(old);
  }
  HBRUSH old_card = card_brush_;
  card_brush_ = CreateSolidBrush(edit_bg);
  if (old_card && old_card != card_brush_) {
    DeleteObject(old_card);
  }
  HBRUSH old_rail = rail_brush_;
  rail_brush_ = CreateSolidBrush(rail_bg_);
  if (old_rail && old_rail != rail_brush_) {
    DeleteObject(old_rail);
  }
  if (edit_) {
    SendMessageW(edit_, EM_SETBKGNDCOLOR, 0, edit_bg);
    // Default ink for new text only — do not rewrite existing RTF runs.
    CHARFORMAT2W cf{};
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_COLOR;
    cf.crTextColor = text_color_;
    SendMessageW(edit_, EM_SETCHARFORMAT, SCF_DEFAULT,
                 reinterpret_cast<LPARAM>(&cf));
  }
  if (sidebar_) {
    TreeView_SetBkColor(sidebar_, rail_bg_);
    TreeView_SetTextColor(sidebar_, text_color_);
    TreeView_SetLineColor(sidebar_, border_color_);
  }
  if (outline_list_) {
    InvalidateRect(outline_list_, nullptr, TRUE);
  }
  if (sidebar_results_) {
    InvalidateRect(sidebar_results_, nullptr, TRUE);
  }
  if (tabs_) {
    InvalidateRect(tabs_, nullptr, TRUE);
  }
  InvalidateRect(hwnd_, nullptr, TRUE);
  if (edit_) {
    InvalidateRect(edit_, nullptr, TRUE);
  }
  if (status_) {
    InvalidateRect(status_, nullptr, TRUE);
  }
  if (gutter_) {
    InvalidateRect(gutter_, nullptr, TRUE);
  }
  ApplyUiFonts();
}

void NotesWindow::ApplyUiTheme(const std::string& ui_theme) {
  // DeskNote 固定浅色（2026-12-13 用户决定），不再跟随 DeskTidy 的主题。
  //
  // 早先的行为是「DeskNote follows the DeskTidy UI theme」（2026-12-10
  // 的决定），但它读的是共享的 app_prefs.json —— 用户在 DeskTidy 里
  // 切深色，写作界面也跟着变黑，这与「便签是纸」的直觉相反。
  //
  // 参数保留是为了不改调用方（desknote_main.cpp 仍传 prefs.ui_theme），
  // 这里直接忽略它的值。SetCurrentUiTheme("mica") 同样作用于 DeskNote
  // 进程内的 mist 对话框与帮助窗口，保证整体一致。
  (void)ui_theme;
  ui_theme_ = "mica";
  SetCurrentUiTheme(ui_theme_);
  const auto vars = UiThemeCssVars(ui_theme_);
  auto pick = [&](const char* key, COLORREF fallback) -> COLORREF {
    const auto it = vars.find(key);
    if (it == vars.end()) {
      return fallback;
    }
    return ColorFromCssHex(it->second);
  };
  // DeskNote follows the DeskTidy UI theme (user decision 2026-12-10):
  // mica keeps the classic white writing stage + cool gray file rail;
  // obsidian switches native chrome to the palette tones.
  if (ui_theme_ == "obsidian") {
    content_bg_ = pick("content", RGB(22, 26, 32));
    card_bg_ = pick("card", RGB(26, 31, 38));
    rail_bg_ = pick("sidebar", RGB(12, 15, 18));
    border_color_ = pick("border", RGB(38, 45, 55));
    text_color_ = pick("text", RGB(238, 242, 247));
    muted_color_ = pick("muted", RGB(154, 167, 181));
  } else {
    content_bg_ = RGB(255, 255, 255);
    card_bg_ = RGB(255, 255, 255);
    rail_bg_ = RGB(243, 246, 248);
    border_color_ = RGB(220, 227, 233);
    text_color_ = RGB(34, 48, 62);
    muted_color_ = RGB(92, 113, 133);
  }
  ApplyChrome();
  // Preview/WYSIWYG follow the product theme: obsidian activates the
  // body.theme-dark sections already shipped in wysiwyg/viewer pages.
  // Paper is fixed light (2026-12-13 decision; H1 stays avoided): the
  // editor/preview never switch to the dark sections.
  const std::wstring web_theme = L"light";
  web_.SetTheme(web_theme);
  preview_web_.SetTheme(web_theme);
  if (preview_ && PathLooksMarkdown()) {
    SchedulePreviewRefresh();
  }
  if (wysiwyg_) {
    web_.SetMarkdown(CurrentPlainText(), NoteBaseDir());
  }
}

void NotesWindow::RefreshTitle() {
  if (!hwnd_) {
    return;
  }
  // Match Python: always "{*}{name} — DeskNote" (mode as suffix only).
  std::wstring title;
  if (dirty_) {
    title += L"*";
  }
  title += TabLabel(path_);
  title += L" — DeskNote";
  if (IsCurrentProcessElevated()) {
    title += L" [管理员]";
  }
  if (IsDevRuntime()) {
    title += L" [dev]";
  }
  if (toast_) {
    title += L" · 便签条";
  } else if (wysiwyg_) {
  }
  SetWindowTextW(hwnd_, title.c_str());
}

NotesWindow::~NotesWindow() {
  Destroy();
  if (font_) {
    DeleteObject(font_);
    font_ = nullptr;
  }
  if (ui_font_) {
    DeleteObject(ui_font_);
    ui_font_ = nullptr;
  }
  if (ui_font_bold_) {
    DeleteObject(ui_font_bold_);
    ui_font_bold_ = nullptr;
  }
  if (title_font_) {
    DeleteObject(title_font_);
    title_font_ = nullptr;
  }
  if (accel_) {
    DestroyAcceleratorTable(accel_);
    accel_ = nullptr;
  }
  if (bg_brush_) {
    DeleteObject(bg_brush_);
    bg_brush_ = nullptr;
  }
  if (card_brush_) {
    DeleteObject(card_brush_);
    card_brush_ = nullptr;
  }
  if (rail_brush_) {
    DeleteObject(rail_brush_);
    rail_brush_ = nullptr;
  }
}

void NotesWindow::SaveForEndSession() {
  if (!hwnd_) {
    return;
  }
  if (!in_elevated_save_ && dirty_) {
    Save(true, true, /*silent=*/true);
  }
  PersistTabs();
  PersistViewSettings();
}

void NotesWindow::Destroy() {
  // 过期回调捕获的是本窗 HWND，关窗即注销，避免投递到已销毁/被复用的句柄。
  VaultHttpSetOnSessionExpired(nullptr);
  ++save_async_gen_;
  if (hwnd_) {
    if (!in_elevated_save_ && dirty_) {
      Save(true);
    }
    PersistTabs();
    PersistViewSettings();
    KillTimer(hwnd_, kStatusTimer);
    KillTimer(hwnd_, kPersistTabsTimer);
    KillTimer(hwnd_, kAutoSaveTimer);
    KillTimer(hwnd_, kGutterTimer);
  }
  if (web_.Host()) {
    RevokeDropOnSubtree(web_.Host());
  }
  if (preview_web_.Host()) {
    RevokeDropOnSubtree(preview_web_.Host());
  }
  if (edit_) {
    RevokePathDropTarget(edit_);
  }
  if (tabs_) {
    RevokePathDropTarget(tabs_);
  }
  if (sidebar_) {
    RevokePathDropTarget(sidebar_);
  }
  if (hwnd_) {
    RevokePathDropTarget(hwnd_);
  }
  if (drop_target_) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
  web_.Destroy();
  preview_web_.Destroy();
  library_web_.Destroy();
  if (accel_) {
    DestroyAcceleratorTable(accel_);
    accel_ = nullptr;
  }
  if (hwnd_) {
    SetClassLongPtrW(hwnd_, GCLP_HBRBACKGROUND,
                     reinterpret_cast<LONG_PTR>(GetStockObject(WHITE_BRUSH)));
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  if (font_) {
    DeleteObject(font_);
    font_ = nullptr;
  }
  if (ui_font_) {
    DeleteObject(ui_font_);
    ui_font_ = nullptr;
  }
  if (ui_font_bold_) {
    DeleteObject(ui_font_bold_);
    ui_font_bold_ = nullptr;
  }
  if (title_font_) {
    DeleteObject(title_font_);
    title_font_ = nullptr;
  }
  // Clear AFTER the final Save() above: saving an online/synced note enqueues a
  // cloud push, and that path re-registers hwnd_. Clearing earlier would be
  // undone. The (process-scoped, detached) push worker must not post into a
  // window that no longer exists — worse, the HWND may be recycled for an
  // unrelated window, where IsWindow() still passes.
  g_cloud_push_notify_hwnd.store(nullptr, std::memory_order_release);
  if (bg_brush_) {
    DeleteObject(bg_brush_);
    bg_brush_ = nullptr;
  }
  if (card_brush_) {
    DeleteObject(card_brush_);
    card_brush_ = nullptr;
  }
  if (rail_brush_) {
    DeleteObject(rail_brush_);
    rail_brush_ = nullptr;
  }
}

bool NotesWindow::TranslateAccel(MSG* msg) const {
  return accel_ && hwnd_ && msg &&
         TranslateAcceleratorW(hwnd_, accel_, msg) != 0;
}

bool NotesWindow::HandleDialogKey(MSG* msg) {
  if (!hwnd_ || !msg) {
    return false;
  }
  if (msg->message == WM_KEYDOWN &&
      (msg->wParam == VK_TAB || msg->wParam == VK_RETURN ||
       msg->wParam == VK_ESCAPE || msg->wParam == VK_LEFT ||
       msg->wParam == VK_RIGHT || msg->wParam == VK_UP ||
       msg->wParam == VK_DOWN)) {
    HWND focus = GetFocus();
    auto in_surface = [focus](HWND root) {
      return root && focus && (focus == root || IsChild(root, focus));
    };
    if ((edit_ && focus == edit_) || in_surface(web_.Host()) ||
        in_surface(preview_web_.Host()) || in_surface(library_web_.Host())) {
      return false;  // editor owns these keys (indent, caret, IME…)
    }
  }
  return IsDialogMessageW(hwnd_, msg) != FALSE;
}

void NotesWindow::BuildAccelerators() {
  if (accel_) {
    DestroyAcceleratorTable(accel_);
    accel_ = nullptr;
  }
  // FVIRTKEY | FCONTROL [| FSHIFT] — matches Python DeskNote shortcuts.
  ACCEL table[] = {
      {FVIRTKEY | FCONTROL, 'N', static_cast<WORD>(kMenuNewTab)},
      {FVIRTKEY | FCONTROL, 'O', static_cast<WORD>(kMenuOpen)},
      {FVIRTKEY | FCONTROL, 'S', static_cast<WORD>(kMenuSave)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'S', static_cast<WORD>(kMenuSaveAs)},
      {FVIRTKEY | FCONTROL, 'W', static_cast<WORD>(kMenuCloseTab)},
      {FVIRTKEY | FCONTROL, 'F', static_cast<WORD>(kMenuFind)},
      {FVIRTKEY | FCONTROL, 'H', static_cast<WORD>(kMenuReplace)},
      {FVIRTKEY | FCONTROL, 'E', static_cast<WORD>(kMenuEditMode)},
      {FVIRTKEY | FCONTROL, 'B', static_cast<WORD>(kMenuBold)},
      {FVIRTKEY | FCONTROL, 'I', static_cast<WORD>(kMenuItalic)},
      {FVIRTKEY | FCONTROL, 'U', static_cast<WORD>(kMenuUnder)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'E', static_cast<WORD>(kMenuSidebar)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'F', static_cast<WORD>(kMenuSearchLib)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'O', static_cast<WORD>(kMenuOutline)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'T', static_cast<WORD>(kMenuTypewriter)},
      {FVIRTKEY | FCONTROL, 'G', static_cast<WORD>(kMenuGotoLine)},
      {FVIRTKEY | FCONTROL, 'Y', static_cast<WORD>(kMenuRedo)},
      {FVIRTKEY | FCONTROL, 'K', static_cast<WORD>(kMenuInsertLink)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'C', static_cast<WORD>(kMenuCopyPath)},
      {FVIRTKEY | FCONTROL | FSHIFT, 'D', static_cast<WORD>(kMenuDateTime)},
      {FVIRTKEY | FCONTROL, VK_TAB, static_cast<WORD>(kMenuNextTab)},
      {FVIRTKEY | FCONTROL | FSHIFT, VK_TAB, static_cast<WORD>(kMenuPrevTab)},
      {FVIRTKEY | FCONTROL, VK_OEM_PLUS, static_cast<WORD>(kMenuBigger)},
      {FVIRTKEY | FCONTROL, VK_ADD, static_cast<WORD>(kMenuBigger)},
      {FVIRTKEY | FCONTROL, VK_OEM_MINUS, static_cast<WORD>(kMenuSmaller)},
      {FVIRTKEY | FCONTROL, VK_SUBTRACT, static_cast<WORD>(kMenuSmaller)},
      {FVIRTKEY, VK_F1, static_cast<WORD>(kMenuHelp)},
      {FVIRTKEY, VK_F3, static_cast<WORD>(kMenuFindNext)},
      {FVIRTKEY | FSHIFT, VK_F3, static_cast<WORD>(kMenuFindPrev)},
      {FVIRTKEY, VK_F5, static_cast<WORD>(kMenuReload)},
      {FVIRTKEY, VK_F11, static_cast<WORD>(kMenuFocus)},
      {FVIRTKEY | FCONTROL, 'D', static_cast<WORD>(kMenuDupLine)},
      {FVIRTKEY | FCONTROL | FSHIFT, VK_UP, static_cast<WORD>(kMenuMoveLineUp)},
      {FVIRTKEY | FCONTROL | FSHIFT, VK_DOWN,
       static_cast<WORD>(kMenuMoveLineDown)},
      {FVIRTKEY | FCONTROL, VK_F2, static_cast<WORD>(kMenuToggleBookmark)},
      {FVIRTKEY, VK_F2, static_cast<WORD>(kMenuNextBookmark)},
      {FVIRTKEY | FSHIFT, VK_F2, static_cast<WORD>(kMenuPrevBookmark)},
  };
  accel_ = CreateAcceleratorTableW(
      table, static_cast<int>(sizeof(table) / sizeof(table[0])));
}

bool NotesWindow::PathLooksMarkdown() const {
  return PathIsMarkdownFile(path_);
}

bool NotesWindow::PathLooksTextish() const {
  if (path_.empty()) {
    return false;
  }
  if (IsOnlineNotePath(path_)) {
    return true;
  }
  if (IsHostsPath(path_)) {
    return true;
  }
  const std::wstring sfx = LowerSuffix(path_);
  // Extensionless (hosts / LICENSE / Dockerfile): always plain text — never
  // EM_STREAMOUT RTF. Saving hosts as RTF after a mistaken rename left the
  // system file unusable.
  if (sfx.empty()) {
    return true;
  }
  if (sfx == L".rtf") {
    return false;
  }
  return IsOpenableSuffix(sfx);
}

void NotesWindow::OpenHostsFile() {
  OpenOrActivatePath(SystemHostsPath());
}

void NotesWindow::WrapSelectionMarkdown(const wchar_t* left,
                                        const wchar_t* right) {
  if (!edit_ || !left || !right) {
    return;
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(std::wstring(L"wrap"), std::wstring(L"{\"left\":\"") +
                                                 JsonEscLib(left) +
                                                 L"\",\"right\":\"" +
                                                 JsonEscLib(right) + L"\"}");
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  std::wstring selected;
  if (cr.cpMin != cr.cpMax) {
    const int sel_len = static_cast<int>(cr.cpMax - cr.cpMin);
    selected.assign(static_cast<size_t>(sel_len) + 1, L'\0');
    TEXTRANGEW tr{};
    tr.chrg = cr;
    tr.lpstrText = selected.data();
    SendMessageW(edit_, EM_GETTEXTRANGE, 0, reinterpret_cast<LPARAM>(&tr));
    selected.resize(static_cast<size_t>(sel_len));
  }
  std::wstring wrapped = left;
  wrapped += selected;
  wrapped += right;
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(wrapped.c_str()));
  const LONG left_len = static_cast<LONG>(wcslen(left));
  CHARRANGE next{};
  if (selected.empty()) {
    next.cpMin = cr.cpMin + left_len;
    next.cpMax = next.cpMin;
  } else {
    next.cpMin = cr.cpMin + left_len;
    next.cpMax = next.cpMin + static_cast<LONG>(selected.size());
  }
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&next));
  MarkDirty();
}

void NotesWindow::EnsureSourceEditForFormat() {
  // Format / insert commands act on the Markdown source text. In the unified
  // Markdown surface that text lives in the page's source view (same document
  // as the visual view), so stay in WYSIWYG when it is active; only leave
  // preview mode first. For non-Markdown files this is a no-op.
  if (preview_) {
    ShowEditMode();
  }
}

bool NotesWindow::MarkdownSourceActive() const {
  return PathLooksMarkdown() && wysiwyg_ && web_.IsSourceMode();
}

int NotesWindow::SourceViewCurrentLine() {
  if (!MarkdownSourceActive()) {
    return -1;
  }
  const std::wstring res = web_.SourceFind(L"{\"get_line\":true}", 200);
  const size_t p = res.find(L"\"line\":");
  if (p == std::wstring::npos) {
    return -1;
  }
  return _wtoi(res.c_str() + p + 7);
}

void NotesWindow::SetMarkdownSourceView(bool on) {
  if (!PathLooksMarkdown() || !wysiwyg_) {
    return;
  }
  EnsureTabStates();
  if (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_states_.size())) {
    tab_states_[static_cast<size_t>(tab_index_)].source_view = on;
  }
  web_.SetSourceMode(on);
  if (on) {
    if (title_edit_) {
      ShowWindow(title_edit_, SW_SHOW);
      RaiseTitleEdit();
    }
  } else {
    PushEditorFontToWeb();
  }
  LayoutClient();
}

void NotesWindow::ApplyBold() {
  EnsureSourceEditForFormat();
  if (PathLooksMarkdown()) {
    if (MarkdownSourceActive()) {
      web_.SourceCommand(L"wrap", L"{\"left\":\"**\",\"right\":\"**\"}");
    } else if (wysiwyg_) {
      web_.EvalScript(
          L"try{if(window.__desknoteInsertMark)__desknoteInsertMark(\"strong\")}"
          L"catch(e){}");
    } else {
      WrapSelectionMarkdown(L"**", L"**");
    }
  } else {
    ApplyCharEffect(edit_, CFM_BOLD, CFE_BOLD, true);
  }
}

void NotesWindow::ApplyItalic() {
  EnsureSourceEditForFormat();
  if (PathLooksMarkdown()) {
    if (MarkdownSourceActive()) {
      web_.SourceCommand(L"wrap", L"{\"left\":\"*\",\"right\":\"*\"}");
    } else if (wysiwyg_) {
      web_.EvalScript(
          L"try{if(window.__desknoteInsertMark)__desknoteInsertMark(\"emphasis\")}"
          L"catch(e){}");
    } else {
      WrapSelectionMarkdown(L"*", L"*");
    }
  } else {
    ApplyCharEffect(edit_, CFM_ITALIC, CFE_ITALIC, true);
  }
}

void NotesWindow::ApplyUnderline() {
  EnsureSourceEditForFormat();
  if (PathLooksMarkdown()) {
    if (MarkdownSourceActive()) {
      web_.SourceCommand(L"wrap", L"{\"left\":\"<u>\",\"right\":\"</u>\"}");
    } else if (wysiwyg_) {
      // Visual view: no underline button on the Crepe toolbar; wrap the
      // selected text in place through the editor API (not the hidden
      // RichEdit staging buffer).
      web_.EvalScript(
          L"try{if(!window.__desknoteWrapSelection||"
          L"!window.__desknoteWrapSelection(\"<u>\",\"</u>\")){"
          L"if(window.__desknoteSourceMode)window.__desknoteSourceMode(true);"
          L"if(window.__desknoteSourceCommand)window.__desknoteSourceCommand("
          L"\"wrap\",{left:\"<u>\",right:\"</u>\"});}}catch(e){}");
    } else {
      WrapSelectionMarkdown(L"<u>", L"</u>");
    }
  } else {
    ApplyCharEffect(edit_, CFM_UNDERLINE, CFE_UNDERLINE, true);
  }
}

void NotesWindow::InsertMdLink() {
  EnsureSourceEditForFormat();
  if (!edit_) {
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown()) {
    std::wstring selected;
    if (web_.IsSourceMode()) {
      const std::wstring sel_json = web_.SourceFind(L"{\"get_sel\":true}", 200);
      const size_t tp = sel_json.find(L"\"text\":\"");
      if (tp != std::wstring::npos) {
        // Minimal extraction of the already JSON-escaped selection.
        size_t i = tp + 8;
        std::wstring raw;
        while (i < sel_json.size() && sel_json[i] != L'"') {
          if (sel_json[i] == L'\\' && i + 1 < sel_json.size()) {
            const wchar_t e = sel_json[++i];
            if (e == L'n') raw.push_back(L'\n');
            else if (e == L'r') raw.push_back(L'\r');
            else if (e == L't') raw.push_back(L'\t');
            else raw.push_back(e);
            ++i;
          } else {
            raw.push_back(sel_json[i++]);
          }
        }
        selected = raw;
      }
    }
    const std::wstring url =
        PromptText(hwnd_, L"插入链接", L"链接地址：", L"https://");
    if (url.empty()) {
      return;
    }
    std::wstring text = selected;
    if (text.empty()) {
      text = PromptText(hwnd_, L"插入链接", L"显示文字：", url);
      if (text.empty()) {
        text = url;
      }
    }
    const std::wstring md = L"[" + text + L"](" + url + L")";
    if (web_.IsSourceMode()) {
      web_.SourceCommand(L"insert", std::wstring(L"{\"text\":\"") +
                                       JsonEscLib(md) + L"\"}");
    } else {
      web_.EvalScript(
          std::wstring(L"try{var api=window.__desknoteGetEditorApi&&window.__desknoteGetEditorApi();"
                       L"if(api)api.insertText(\"") + JsonEscLib(md) +
          L"\");}catch(e){}");
    }
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  std::wstring selected;
  if (cr.cpMin != cr.cpMax) {
    const int sel_len = static_cast<int>(cr.cpMax - cr.cpMin);
    selected.assign(static_cast<size_t>(sel_len) + 1, L'\0');
    TEXTRANGEW tr{};
    tr.chrg = cr;
    tr.lpstrText = selected.data();
    SendMessageW(edit_, EM_GETTEXTRANGE, 0, reinterpret_cast<LPARAM>(&tr));
    selected.resize(static_cast<size_t>(sel_len));
  }
  const std::wstring url =
      PromptText(hwnd_, L"插入链接", L"链接地址：", L"https://");
  if (url.empty()) {
    return;
  }
  std::wstring text = selected;
  if (text.empty()) {
    text = PromptText(hwnd_, L"插入链接", L"显示文字：", url);
    if (text.empty()) {
      text = url;
    }
  }
  const std::wstring md = L"[" + text + L"](" + url + L")";
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(md.c_str()));
  MarkDirty();
}

void NotesWindow::InsertMdCodeFence() {
  EnsureSourceEditForFormat();
  if (!edit_) {
    return;
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"wrap", L"{\"left\":\"```\\n\",\"right\":\"\\n```\"}");
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown()) {
    web_.EvalScript(
        L"try{if(!window.__desknoteToolbarCommand||!window.__desknoteToolbarCommand(\"代码块\"))"
        L"{if(window.__desknoteInsertMark)window.__desknoteInsertMark(\"code\");}}"
        L"catch(e){}");
    return;
  }
  WrapSelectionMarkdown(L"```\r\n", L"\r\n```");
}

void NotesWindow::InsertMdHeading(int level) {
  EnsureSourceEditForFormat();
  if (!edit_ || level < 1 || level > 6) {
    return;
  }
  std::wstring prefix(static_cast<size_t>(level), L'#');
  prefix += L" ";
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"prefixLine", std::wstring(L"{\"prefix\":\"") +
                                         JsonEscLib(prefix) + L"\"}");
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown()) {
    // Visual view: the heading command is a line prefix, so operate on the
    // page's source view (same document) after switching to it.
    SetMarkdownSourceView(true);
    web_.SourceCommand(L"prefixLine", std::wstring(L"{\"prefix\":\"") +
                                         JsonEscLib(prefix) + L"\"}");
    return;
  }
  // Prefix the current line.
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  const int line =
      static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const LONG start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line, 0));
  CHARRANGE at{start, start};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&at));
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(prefix.c_str()));
  MarkDirty();
}

void NotesWindow::RefreshCurrentTabLabel() {
  if (tabs_) {
    tab_chips_dirty_ = true;
    InvalidateRect(tabs_, nullptr, FALSE);
  }
}

bool NotesWindow::InsertImageFile(const std::wstring& src_path) {
  if (preview_) {
    ShowEditMode();
  }
  if (!edit_ || src_path.empty() || !PathLooksMarkdown()) {
    return false;
  }
  const size_t dot = src_path.find_last_of(L'.');
  std::wstring lower =
      dot == std::wstring::npos ? L"" : src_path.substr(dot);
  for (auto& ch : lower) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  if (!IsImageDropSuffix(lower)) {
    return false;
  }
  // Same cap as the paste/upload path (SaveDataUrlToAssets). Dragging a file
  // in bypassed the editor's limit entirely, so a large photo could still end
  // up in the library and make the note body impractical to sync.
  {
    constexpr ULONGLONG kMaxImageBytes = 8ull * 1024ull * 1024ull;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(src_path.c_str(), GetFileExInfoStandard, &fad)) {
      const ULONGLONG sz =
          (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
      if (sz > kMaxImageBytes) {
        MistAlert(hwnd_, L"插入图片",
                  L"图片过大（超过 8 MB），请压缩后再插入。",
                  MistMsgTone::Warn);
        return false;
      }
    }
  }
  const std::wstring base_dir = NoteBaseDir();
  const std::wstring assets_dir = JoinPath(base_dir, L"assets");
  CreateDirectoryW(assets_dir.c_str(), nullptr);
  const size_t slash = src_path.find_last_of(L"\\/");
  const std::wstring orig_base =
      slash == std::wstring::npos ? src_path : src_path.substr(slash + 1);
  const size_t orig_dot = orig_base.find_last_of(L'.');
  const std::wstring alt =
      orig_dot == std::wstring::npos ? orig_base : orig_base.substr(0, orig_dot);
  // 统一使用无空格纯 ASCII 安全文件名（避免 Windows 截图名含空格、中文、括号导致
  // Markdown 链接断裂或虚拟主机 https://note.assets/ 加载 404）。
  const std::wstring dest =
      MakeAssetImagePath(assets_dir, lower.empty() ? L".png" : lower);
  if (!CopyFileW(src_path.c_str(), dest.c_str(), FALSE)) {
    MistAlert(hwnd_, L"插入图片", L"无法导入图片。", MistMsgTone::Warn);
    return false;
  }
  const size_t dslash = dest.find_last_of(L"\\/");
  const std::wstring name =
      dslash == std::wstring::npos ? dest : dest.substr(dslash + 1);
  const std::wstring rel = L"assets/" + name;
  // 若当前笔记已关联云笔记，异步将图片同步至云端（与粘贴上传保持一致）。
  int asset_note_id = 0;
  if (IsOnlineNotePath(path_)) {
    asset_note_id = OnlineNoteIdFromPath(path_);
  } else if (!path_.empty()) {
    if (const auto* link = FindNoteCloudLink(cloud_sync_, path_)) {
      if (NoteCloudLinkUsableForCurrent(*link)) {
        asset_note_id = link->note_id;
      }
    }
  }
  if (asset_note_id > 0 && VaultHttpLoggedIn()) {
    WIN32_FILE_ATTRIBUTE_DATA fad2{};
    if (GetFileAttributesExW(dest.c_str(), GetFileExInfoStandard, &fad2)) {
      const ULONGLONG sz2 =
          (static_cast<ULONGLONG>(fad2.nFileSizeHigh) << 32) |
          fad2.nFileSizeLow;
      if (sz2 > 1400000ull) {
        MistAlert(hwnd_, L"插入图片", Tr("notes_asset_cap_alert").c_str(),
                  MistMsgTone::Warn);
      }
    }
    std::wstring mime = L"image/png";
    bool cloud_mime_ok = true;
    if (lower == L".jpg" || lower == L".jpeg") {
      mime = L"image/jpeg";
    } else if (lower == L".gif") {
      mime = L"image/gif";
    } else if (lower == L".webp") {
      mime = L"image/webp";
    } else if (lower == L".bmp") {
      mime = L"image/bmp";
      cloud_mime_ok = false;
    } else if (lower == L".svg") {
      mime = L"image/svg+xml";
      cloud_mime_ok = false;
    }
    if (!cloud_mime_ok) {
      ShowToast(Tr("notes_asset_mime_toast"));
    } else {
      const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
      std::thread([asset_note_id, name, mime, dest, expected]() {
        std::ifstream in(dest, std::ios::binary);
        if (!in) return;
        std::string raw((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
        constexpr size_t kServerAssetCapBytes = 1400000u;
        if (raw.empty() || raw.size() > kServerAssetCapBytes) {
          return;
        }
        const std::string b64 = NarrowUtf8(EncodeBase64(raw));
        if (!VaultHttpPutNoteAsset(asset_note_id, name, mime, b64, expected,
                                   nullptr)) {
          LogLineA("[notes] dropped asset upload failed for '%ls' (note %d)",
                   name.c_str(), asset_note_id);
        }
      }).detach();
    }
  }
  // WYSIWYG stage is the visible editor — RichEdit is only the staging buffer,
  // so the node has to be inserted in Toast (the markdown stays relative).
  if (wysiwyg_ && web_.Ready()) {
    const std::wstring base_url = web_.SetAssetBaseDir(base_dir);
    if (preview_) {
      preview_web_.SetAssetBaseDir(base_dir);
    }
    web_.InsertImage(rel, alt, base_url);
    MarkDirty();
    return true;
  }
  const std::wstring md = L"![" + alt + L"](" + rel + L")\n";
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(md.c_str()));
  MarkDirty();
  if (preview_) {
    preview_web_.SetAssetBaseDir(base_dir);
    SchedulePreviewRefresh();
  }
  return true;
}

void NotesWindow::InsertImageFromFile() {
  if (preview_) {
    ShowEditMode();
  }
  if (!edit_) {
    return;
  }
  if (!PathLooksMarkdown()) {
    MistAlert(hwnd_, L"插入图片", L"请先打开或保存一个 Markdown（.md）文档。");
    return;
  }
  std::vector<wchar_t> file(32768, L'\0');
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFilter =
      L"图片\0*.png;*.jpg;*.jpeg;*.gif;*.webp;*.bmp;*.svg\0所有文件\0*.*\0";
  ofn.lpstrFile = file.data();
  ofn.nMaxFile = static_cast<DWORD>(file.size());
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT |
              OFN_EXPLORER | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&ofn)) {
    return;
  }
  std::vector<std::wstring> paths;
  const wchar_t* p = file.data();
  const std::wstring first(p);
  p += first.size() + 1;
  if (*p == L'\0') {
    paths.push_back(first);
  } else {
    while (*p != L'\0') {
      std::wstring name(p);
      p += name.size() + 1;
      paths.push_back(first + L"\\" + name);
    }
  }
  int n = 0;
  for (const auto& img_path : paths) {
    if (InsertImageFile(img_path)) {
      ++n;
    }
  }
  if (n == 0 && !paths.empty()) {
    MistAlert(hwnd_, L"插入图片", L"未插入任何图片（格式不受支持或复制失败）。",
              MistMsgTone::Warn);
  }
}

void NotesWindow::ToggleAlwaysOnTop() {
  always_on_top_ = !always_on_top_;
  if (menu_) {
    CheckMenuItem(menu_, kMenuAlwaysOnTop,
                  MF_BYCOMMAND | (always_on_top_ ? MF_CHECKED : MF_UNCHECKED));
  }
  if (hwnd_ && !toast_) {
    SetWindowPos(hwnd_, always_on_top_ ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0,
                 0, SWP_NOMOVE | SWP_NOSIZE);
  }
  PersistViewSettings();
}

void NotesWindow::ToggleSyncScroll() {
  sync_scroll_ = !sync_scroll_;
  if (menu_) {
    CheckMenuItem(menu_, kMenuSyncScroll,
                  MF_BYCOMMAND | (sync_scroll_ ? MF_CHECKED : MF_UNCHECKED));
  }
  PersistViewSettings();
}

void NotesWindow::ApplyViewMenuChecks() {
  if (!menu_) {
    return;
  }
  CheckMenuItem(menu_, kMenuSyncScroll,
                MF_BYCOMMAND | (sync_scroll_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuWrap,
                MF_BYCOMMAND | (word_wrap_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuOutline,
                MF_BYCOMMAND | (outline_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuSidebar,
                MF_BYCOMMAND | (sidebar_visible_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuTypewriter,
                MF_BYCOMMAND | (typewriter_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuPreviewPane,
                MF_BYCOMMAND | (preview_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuFocus,
                MF_BYCOMMAND | (focus_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuAlwaysOnTop,
                MF_BYCOMMAND | (always_on_top_ ? MF_CHECKED : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuEncUtf8,
                MF_BYCOMMAND | (text_enc_ == TextFileEncoding::Utf8
                                    ? MF_CHECKED
                                    : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuEncUtf8Bom,
                MF_BYCOMMAND | (text_enc_ == TextFileEncoding::Utf8Bom
                                    ? MF_CHECKED
                                    : MF_UNCHECKED));
  CheckMenuItem(menu_, kMenuEncAcp,
                MF_BYCOMMAND | (text_enc_ == TextFileEncoding::Acp
                                    ? MF_CHECKED
                                    : MF_UNCHECKED));
  SyncMdMenuState();
}

void NotesWindow::SyncMdMenuState() {
  if (!menu_) {
    return;
  }
  const bool md = PathLooksMarkdown();
  const UINT flag = MF_BYCOMMAND | (md ? MF_ENABLED : MF_GRAYED);
  EnableMenuItem(menu_, kMenuExportWord, flag);
  EnableMenuItem(menu_, kMenuExportPdf, flag);
  EnableMenuItem(menu_, kMenuExportHtml, flag);
  EnableMenuItem(menu_, kMenuExportMd, flag);
  EnableMenuItem(menu_, kMenuPandoc, flag);
  EnableMenuItem(menu_, kMenuEditMode, flag);
  // 只有本地笔记能转云：在线笔记已同步、账号库永久锁定。
  const bool can_to_online =
      md && !path_.empty() && !IsOnlineNotePath(path_) &&
      !IsVaultAccountsNotePath(path_) && VaultHttpLoggedIn();
  EnableMenuItem(menu_, kMenuToOnline,
                 MF_BYCOMMAND | (can_to_online ? MF_ENABLED : MF_GRAYED));
}

void NotesWindow::RefreshAccountChrome() {
  const bool logged_in = VaultHttpLoggedIn();
  if (account_tooltip_ && sidebar_account_) {
    account_tooltip_text_ = AccountStatusLabel();
    TOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND;
    ti.hwnd = hwnd_;
    ti.uId = reinterpret_cast<UINT_PTR>(sidebar_account_);
    ti.lpszText = account_tooltip_text_.data();
    SendMessageW(account_tooltip_, TTM_UPDATETIPTEXTW, 0,
                 reinterpret_cast<LPARAM>(&ti));
  }
  const bool changed =
      !account_chrome_init_ || account_chrome_logged_in_ != logged_in;
  account_chrome_init_ = true;
  account_chrome_logged_in_ = logged_in;
  if (file_menu_) {
    auto menu_pos_of = [this](UINT id) {
      const int count = GetMenuItemCount(file_menu_);
      for (int i = 0; i < count; ++i) {
        if (GetMenuItemID(file_menu_, i) == id) {
          return i;
        }
      }
      return -1;
    };
    if (logged_in && !file_menu_online_shown_) {
      // 登录：摘掉「登录云账号…」，三项在线入口按原位置/顺序恢复。
      if (file_menu_login_shown_) {
        DeleteMenu(file_menu_, kMenuLoginCloud, MF_BYCOMMAND);
        file_menu_login_shown_ = false;
      }
      // 新建云文档：紧跟新建本地文档（原序号 1）。
      InsertMenuW(file_menu_, 1, MF_BYPOSITION | MF_STRING, kMenuNewOnline,
                  Tr("notes_menu_new_online").c_str());
      // 恢复刚删除的云笔记：紧跟删除文件并关闭（其后原有分隔线保留）。
      const int delete_pos = menu_pos_of(kMenuDeleteFile);
      if (delete_pos >= 0) {
        InsertMenuW(file_menu_, delete_pos + 1, MF_BYPOSITION | MF_STRING,
                    kMenuRestoreDeleted, Tr("notes_menu_restore_deleted").c_str());
      }
      // 转为在线笔记：导出组分隔线之后，并补回其后配对分隔线。
      const int export_pos = menu_pos_of(kMenuExportMd);
      if (export_pos >= 0) {
        InsertMenuW(file_menu_, export_pos + 2, MF_BYPOSITION | MF_STRING,
                    kMenuToOnline, Tr("notes_menu_to_online").c_str());
        InsertMenuW(file_menu_, export_pos + 3, MF_BYPOSITION | MF_SEPARATOR,
                    0, nullptr);
      }
      file_menu_online_shown_ = true;
    } else if (!logged_in && file_menu_online_shown_) {
      // 未登录：三项在线入口整体摘除（不置灰、不留点后报错的入口），
      // 转在线的配对分隔线成对摘掉，只留一项克制的登录入口。
      DeleteMenu(file_menu_, kMenuNewOnline, MF_BYCOMMAND);
      DeleteMenu(file_menu_, kMenuRestoreDeleted, MF_BYCOMMAND);
      const int to_online_pos = menu_pos_of(kMenuToOnline);
      if (to_online_pos >= 0) {
        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_FTYPE;
        if (GetMenuItemInfoW(file_menu_, to_online_pos + 1, TRUE, &mii) &&
            (mii.fType & MFT_SEPARATOR)) {
          DeleteMenu(file_menu_, to_online_pos + 1, MF_BYPOSITION);
        }
        DeleteMenu(file_menu_, kMenuToOnline, MF_BYCOMMAND);
      }
      file_menu_online_shown_ = false;
      if (!file_menu_login_shown_) {
        InsertMenuW(file_menu_, 1, MF_BYPOSITION | MF_STRING, kMenuLoginCloud,
                    Tr("notes_menu_login_cloud").c_str());
        file_menu_login_shown_ = true;
      }
    }
    if (hwnd_) {
      DrawMenuBar(hwnd_);
    }
  }
  // 转在线刚插回时按当前文档重算可用态；已摘除时 EnableMenuItem 无操作。
  SyncMdMenuState();
  if (!changed) {
    return;
  }
  // ↻ 显隐与搜索框宽度在 LayoutClient 里按登录态算；指纹已含登录态，
  // 这里再置 -1 双保险，确保同尺寸下也重排。
  layout_w_ = -1;
  LayoutClient();
  if (tabs_) {
    InvalidateRect(tabs_, nullptr, FALSE);  // 标签云标随登录态重绘
  }
  UpdateStatusBar();
}

void NotesWindow::PruneDeferredOnlineTabs() {
  // 延期不是无限期保留（F2-10）：30 天未等到归属账号登录的页签
  // 丢弃（正文在云端，页签只是入口）；总量上限 24，超限丢最旧。
  constexpr long long kDeferredMaxAgeSec = 30LL * 24 * 3600;
  constexpr size_t kDeferredMaxCount = 24;
  const long long now = NoteCloudUnixNow();
  size_t dropped = 0;
  deferred_online_tabs_.erase(
      std::remove_if(deferred_online_tabs_.begin(),
                     deferred_online_tabs_.end(),
                     [&](const DeferredOnlineTab& d) {
                       const bool expired =
                           d.deferred_since > 0 &&
                           now - d.deferred_since > kDeferredMaxAgeSec;
                       if (expired) ++dropped;
                       return expired;
                     }),
      deferred_online_tabs_.end());
  if (deferred_online_tabs_.size() > kDeferredMaxCount) {
    std::stable_sort(deferred_online_tabs_.begin(),
                     deferred_online_tabs_.end(),
                     [](const DeferredOnlineTab& a,
                        const DeferredOnlineTab& b) {
                       return a.deferred_since < b.deferred_since;
                     });
    dropped += deferred_online_tabs_.size() - kDeferredMaxCount;
    deferred_online_tabs_.erase(
        deferred_online_tabs_.begin(),
        deferred_online_tabs_.begin() +
            static_cast<ptrdiff_t>(deferred_online_tabs_.size() -
                                   kDeferredMaxCount));
    std::stable_sort(deferred_online_tabs_.begin(),
                     deferred_online_tabs_.end(),
                     [](const DeferredOnlineTab& a,
                        const DeferredOnlineTab& b) {
                       return a.index < b.index;
                     });
  }
  if (dropped > 0) {
    LogLineA("[notes] pruned %zu expired/overflow deferred online tab(s)",
             dropped);
    if (hwnd_) {
      SchedulePersistTabs();  // 无窗时 PersistTabs 自身会写出清理后状态
    }
  }
}

void NotesWindow::RestoreDeferredOnlineTabs() {
  PruneDeferredOnlineTabs();
  if (deferred_online_tabs_.empty() || !VaultHttpLoggedIn()) {
    return;
  }
  EnsureTabStates();
  std::vector<DeferredOnlineTab> remaining;
  bool restored = false;
  for (auto& deferred : deferred_online_tabs_) {
    // 仅同主机同账号恢复（B-P1-7/F2-10）：异主/无归属延期页签
    // 继续保留，等归属账号登录；绝不把 A 的 online id 在 B 会话
    // （或同名账号的另一主机）下打开。
    if (!OnlineOwnerMatchesCurrent(deferred.owner)) {
      remaining.push_back(std::move(deferred));
      continue;
    }
    const std::wstring key = NormalizePathKey(deferred.path);
    bool already_open = false;
    for (const auto& tp : tab_paths_) {
      if (_wcsicmp(NormalizePathKey(tp).c_str(), key.c_str()) == 0) {
        already_open = true;
        break;
      }
    }
    if (already_open) {
      continue;  // 登录后已手动打开同一篇：延期副本作废，不重复开页
    }
    if (tab_paths_.size() >= 12) {
      // 页签上限与新建一致：超出的继续延期，下次登录/重启再恢复，
      // PersistTabs 仍会把它们并回会话，不丢。
      remaining.push_back(std::move(deferred));
      continue;
    }
    deferred.state.online_owner = CurrentOnlineOwnerKey();
    deferred.state.deferred_since = 0;
    const size_t at = (std::min)(deferred.index, tab_paths_.size());
    tab_paths_.insert(tab_paths_.begin() + static_cast<ptrdiff_t>(at),
                      deferred.path);
    tab_states_.insert(tab_states_.begin() + static_cast<ptrdiff_t>(at),
                       deferred.state);
    if (static_cast<int>(at) <= tab_index_) {
      ++tab_index_;  // 当前本地页不被抢焦点，只顺移序号
    }
    restored = true;
  }
  deferred_online_tabs_ = std::move(remaining);
  if (restored) {
    RebuildTabControl();
    SchedulePersistTabs();
  }
}

void NotesWindow::SetSaveEncoding(TextFileEncoding enc) {
  if (text_enc_ == enc) {
    ApplyViewMenuChecks();
    return;
  }
  text_enc_ = enc;
  MarkDirty();
  ApplyViewMenuChecks();
  UpdateStatusBar();
}

void NotesWindow::CopyPathToClipboard(const std::wstring& path) {
  if (path.empty() || !hwnd_) {
    return;
  }
  if (!OpenClipboard(hwnd_)) {
    return;
  }
  EmptyClipboard();
  const size_t bytes = (path.size() + 1) * sizeof(wchar_t);
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (mem) {
    void* p = GlobalLock(mem);
    if (p) {
      memcpy(p, path.c_str(), bytes);
      GlobalUnlock(mem);
      SetClipboardData(CF_UNICODETEXT, mem);
    } else {
      GlobalFree(mem);
    }
  }
  CloseClipboard();
}

void NotesWindow::SchedulePersistViewSettings() {
  if (hwnd_) {
    SetTimer(hwnd_, kPersistViewTimer, kPersistViewDebounceMs, nullptr);
  } else {
    PersistViewSettings();
  }
}

namespace {
// loaded_ok classification shared by notes_ui / notes_tabs / sidebar_order:
// missing = legal empty; main complete = ok; main bad + .bak complete =
// restored; otherwise degraded (partial text for display, save refused).
bool ReadWindowJsonStore(const std::wstring& file, StoreLoadedGuard* guard,
                         std::string* out, const char* tag) {
  out->clear();
  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(file, &json, &exists);
  if (!exists) {
    std::string bak;
    if (ReadUtf8FileStrict(file + L".bak", &bak) && !bak.empty() &&
        JsonTextLooksComplete(bak)) {
      guard->MarkLoaded(true);
      LogLineA("[notes] %s main missing, restored from .bak", tag);
      *out = std::move(bak);
      return true;
    }
    guard->MarkLoaded(true);
    return false;
  }
  if (read && !json.empty() && JsonTextLooksComplete(json)) {
    guard->MarkLoaded(true);
    *out = std::move(json);
    return true;
  }
  std::string bak;
  if (ReadUtf8FileStrict(file + L".bak", &bak) && !bak.empty() &&
      JsonTextLooksComplete(bak)) {
    guard->MarkLoaded(true);
    LogLineA("[notes] %s main corrupt, restored from .bak", tag);
    *out = std::move(bak);
    return true;
  }
  guard->MarkLoaded(false);
  LogLineA("[notes] %s incomplete and .bak unusable; refusing overwrite", tag);
  if (read && !json.empty()) {
    *out = std::move(json);
    return true;
  }
  if (!bak.empty()) {
    *out = std::move(bak);
    return true;
  }
  return false;
}

bool WindowJsonStoreCanSave(const std::wstring& file,
                            StoreLoadedGuard* guard, const char* tag) {
  if (!guard->CanSave(false)) {
    LogLineA("[notes] skip save %s: load was degraded", tag);
    return false;
  }
  if (guard->state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(file)) {
    LogLineA("[notes] skip save %s: disk corrupt, never loaded", tag);
    return false;
  }
  return true;
}
}  // namespace

void NotesWindow::PersistViewSettings() {
  const std::wstring file = JoinPath(NativeDataDir(), L"notes_ui.json");
  if (!WindowJsonStoreCanSave(file, &notes_ui_guard_, "notes_ui.json")) {
    return;
  }
  const char* face_json = "Microsoft YaHei";
  if (_wcsicmp(font_face_.c_str(), L"SimSun") == 0) {
    face_json = "SimSun";
  }
  std::ostringstream out;
  out << "{\n"
      << "  \"sidebar\": " << (sidebar_visible_ ? "true" : "false") << ",\n"
      << "  \"outline\": " << (outline_ ? "true" : "false") << ",\n"
      << "  \"sync_scroll\": " << (sync_scroll_ ? "true" : "false") << ",\n"
      << "  \"word_wrap\": " << (word_wrap_ ? "true" : "false") << ",\n"
      << "  \"typewriter\": " << (typewriter_ ? "true" : "false") << ",\n"
      << "  \"preview\": " << (preview_ ? "true" : "false") << ",\n"
      << "  \"always_on_top\": " << (always_on_top_ ? "true" : "false") << ",\n"
      << "  \"font_pt\": " << font_pt_ << ",\n"
      << "  \"font_face\": \"" << face_json << "\",\n"
      << "  \"last_template\": \"" << NarrowUtf8(last_template_id_)
      << "\",\n  \"template_recent\": \"";
  bool first_recent = true;
  for (const auto& id : template_recent_) {
    if (!first_recent) out << ",";
    first_recent = false;
    out << NarrowUtf8(id);
  }
  out << "\"\n}\n";
  if (AtomicWriteUtf8File(file, out.str(), true, false,
                          /*bak_requires_valid_json=*/true)) {
    notes_ui_guard_.MarkSaved();
  }
}

void NotesWindow::LoadViewSettings() {
  const std::wstring file = JoinPath(NativeDataDir(), L"notes_ui.json");
  std::string json;
  if (!ReadWindowJsonStore(file, &notes_ui_guard_, &json, "notes_ui.json")) {
    return;
  }
  auto flag = [&](const char* key, bool* dest) {
    const std::string needle = std::string("\"") + key + "\"";
    const size_t pos = json.find(needle);
    if (pos == std::string::npos) {
      return;
    }
    const size_t colon = json.find(':', pos + needle.size());
    if (colon == std::string::npos) {
      return;
    }
    const size_t t = json.find("true", colon);
    const size_t f = json.find("false", colon);
    if (t != std::string::npos && (f == std::string::npos || t < f)) {
      *dest = true;
    } else if (f != std::string::npos) {
      *dest = false;
    }
  };
  flag("sidebar", &sidebar_visible_);
  flag("outline", &outline_);
  flag("sync_scroll", &sync_scroll_);
  flag("word_wrap", &word_wrap_);
  flag("typewriter", &typewriter_);
  flag("preview", &preview_);
  flag("always_on_top", &always_on_top_);
  // Right-side preview / outline chrome removed — never restore those modes.
  outline_ = false;
  preview_ = false;
  {
    const std::string needle = "\"font_pt\"";
    const size_t pos = json.find(needle);
    if (pos != std::string::npos) {
      const size_t colon = json.find(':', pos + needle.size());
      if (colon != std::string::npos) {
        const int pt = atoi(json.c_str() + colon + 1);
        if (pt >= 8 && pt <= 48) {
          font_pt_ = pt;
        }
      }
    }
  }
  {
    const std::string needle = "\"font_face\"";
    const size_t pos = json.find(needle);
    if (pos != std::string::npos) {
      const size_t colon = json.find(':', pos + needle.size());
      const size_t q1 = colon == std::string::npos
                            ? std::string::npos
                            : json.find('"', colon + 1);
      const size_t q2 =
          q1 == std::string::npos ? std::string::npos : json.find('"', q1 + 1);
      if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
        const std::string face = json.substr(q1 + 1, q2 - q1 - 1);
        if (face == "SimSun") {
          font_face_ = L"SimSun";
        } else {
          font_face_ = L"Microsoft YaHei";
        }
      }
    }
  }
  {
    const std::string needle = "\"last_template\"";
    const size_t pos = json.find(needle);
    if (pos != std::string::npos) {
      const size_t colon = json.find(':', pos + needle.size());
      const size_t q1 = colon == std::string::npos
                            ? std::string::npos
                            : json.find('"', colon + 1);
      const size_t q2 =
          q1 == std::string::npos ? std::string::npos : json.find('"', q1 + 1);
      if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
        const std::wstring id =
            WidenUtf8(json.substr(q1 + 1, q2 - q1 - 1));
        if (!id.empty() && id.size() <= 32) {
          last_template_id_ = id;
        }
      }
    }
  }
  {
    const std::string needle = "\"template_recent\"";
    const size_t pos = json.find(needle);
    if (pos != std::string::npos) {
      const size_t colon = json.find(':', pos + needle.size());
      const size_t q1 = colon == std::string::npos
                            ? std::string::npos
                            : json.find('"', colon + 1);
      const size_t q2 =
          q1 == std::string::npos ? std::string::npos : json.find('"', q1 + 1);
      if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
        template_recent_.clear();
        std::string rest = json.substr(q1 + 1, q2 - q1 - 1);
        size_t at = 0;
        while (at <= rest.size() && template_recent_.size() < 4) {
          const size_t comma = rest.find(',', at);
          const std::string one = rest.substr(
              at, comma == std::string::npos ? std::string::npos
                                             : comma - at);
          if (!one.empty() && one.size() <= 32) {
            template_recent_.push_back(WidenUtf8(one));
          }
          if (comma == std::string::npos) break;
          at = comma + 1;
        }
      }
    }
  }
}

bool NotesWindow::SmartPaste() {
  if (PasteImageToMarkdown()) {
    return true;
  }
  if (!PathLooksMarkdown() || !edit_) {
    return false;
  }
  const UINT fmt = RegisterClipboardFormatW(L"HTML Format");
  if (!fmt || !IsClipboardFormatAvailable(fmt) || !OpenClipboard(hwnd_)) {
    return false;
  }
  HANDLE data = GetClipboardData(fmt);
  std::string html;
  if (data) {
    const char* text = static_cast<const char*>(GlobalLock(data));
    if (text) {
      html = text;
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  if (html.empty()) {
    return false;
  }
  // CF_HTML often has a header before the fragment; HtmlToMarkdown tolerates
  // extra chrome, but prefer StartFragment when present.
  const size_t frag = html.find("<!--StartFragment-->");
  if (frag != std::string::npos) {
    const size_t end = html.find("<!--EndFragment-->", frag);
    if (end != std::string::npos) {
      html = html.substr(frag + 20, end - (frag + 20));
    }
  }
  const std::wstring md = HtmlToMarkdown(WidenUtf8(html));
  if (md.empty()) {
    return false;
  }
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(md.c_str()));
  MarkDirty();
  return true;
}

void NotesWindow::Show() {
  if (!hwnd_) {
    return;
  }
  if (toast_) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    AttachOverlayToDesktop(hwnd_, true);
    PlaceOverlayInDesktopBand(hwnd_, true);
    RaiseOverlayInDesktopBand(hwnd_);
    return;
  }
  DetachOverlayFromDesktop(hwnd_);
  ShowWindow(hwnd_, SW_SHOW);
  UpdateStatusBar();
}

void NotesWindow::OpenPaths(const std::vector<std::wstring>& paths) {
  if (paths.empty()) {
    Present();
    return;
  }
  Present();
  for (const auto& p : paths) {
    OpenOrActivatePath(p);
  }
  // Loading a file re-lays out the editor and can leave the window behind the
  // foreground app again; re-raise after the document is in place.
  Present();
}

namespace {
bool IsOfficeDocPath(const std::wstring& path);
}  // namespace

void NotesWindow::HandleDroppedPaths(const std::vector<std::wstring>& paths) {
  std::vector<std::wstring> notes;
  for (const auto& p : paths) {
    if (p.empty()) {
      continue;
    }
    const DWORD attr = GetFileAttributesW(p.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
      continue;
    }
    const std::wstring lower = LowerSuffix(p);
    if (IsImageDropSuffix(lower)) {
      InsertImageFile(p);
    } else if (IsOpenablePath(p) || IsOfficeDocPath(p)) {
      notes.push_back(p);
    }
  }
  if (!notes.empty()) {
    OpenPaths(notes);
  }
}

void NotesWindow::RegisterDropOnHwnd(HWND hwnd) {
  if (!hwnd || !drop_target_) {
    return;
  }
  // Same IDropTarget on chrome + WebView host (SetWindow only for highlight).
  const HRESULT hr = RegisterDragDrop(hwnd, drop_target_);
  if (FAILED(hr) && hr != DRAGDROP_E_ALREADYREGISTERED) {
    return;
  }
  DragAcceptFiles(hwnd, TRUE);
}

void NotesWindow::RegisterDropOnSubtree(HWND root) {
  if (!root || !drop_target_) {
    return;
  }
  RegisterDropOnHwnd(root);
  EnumChildWindows(
      root,
      [](HWND child, LPARAM lp) -> BOOL {
        reinterpret_cast<NotesWindow*>(lp)->RegisterDropOnHwnd(child);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(this));
}

void NotesWindow::RevokeDropOnSubtree(HWND root) {
  if (!root) {
    return;
  }
  EnumChildWindows(
      root,
      [](HWND child, LPARAM) -> BOOL {
        RevokePathDropTarget(child);
        return TRUE;
      },
      0);
  RevokePathDropTarget(root);
}

void NotesWindow::EnsureDropTarget() {
  if (!hwnd_ || drop_target_) {
    return;
  }
  drop_target_ =
      new PathDropTarget([this](const std::vector<std::wstring>& paths,
                                DWORD proposed) -> DWORD {
        HandleDroppedPaths(paths);
        return proposed;
      });
  // AIGC START
  // Opening/attaching must not MOVE the source out of Explorer.
  drop_target_->SetFileDropSemantics(FileDropSemantics::VirtualPin);
  // AIGC END
  if (!RegisterPathDropTarget(hwnd_, drop_target_)) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
}

void NotesWindow::OpenOrActivatePath(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  // 账号库 is DeskTidy-only; refuse opening the mirror note in DeskNote.
  if (IsVaultAccountsNotePath(path)) {
    return;
  }
  if (IsOfficeDocPath(path)) {
    // .docx/.xlsx/.pptx are binary OOXML — opening one as text would show
    // garbage and a save would corrupt it. System association + rail
    // highlight instead, from every entry (rail click, drop, menu).
    if (sidebar_visible_) {
      HighlightSidebarPath(path);
    }
    const HINSTANCE rc = ShellExecuteW(hwnd_, L"open", path.c_str(), nullptr,
                                       nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(rc) <= 32) {
      MistAlert(hwnd_, L"打开",
                (L"没有找到能打开该文件的程序：\n" + path).c_str(),
                MistMsgTone::Warn);
    } else if (status_) {
      SetWindowTextW(status_,
                     (L"已用系统关联程序打开 " + FileBaseName(path)).c_str());
    }
    return;
  }
  const std::wstring norm = NormalizePathKey(path);
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), norm.c_str()) == 0) {
      SwitchToTab(static_cast<int>(i), true);
      return;
    }
  }
  if (!FlushDirtyBeforeLeave()) {
    return;
  }
  EvictOneTabForLimit();
  tab_paths_.push_back(norm);
  EnsureTabStates();
  // Opened .md defaults to editable preview (matches Typora / DeskNote product).
  tab_states_.back().wysiwyg = PathIsMarkdownFile(norm);
  RebuildTabControl();
  SwitchToTab(static_cast<int>(tab_paths_.size()) - 1, false);
  if (sidebar_visible_) {
    PushLibraryRailState(false);
    HighlightSidebarPath(path_);
  }
}

void NotesWindow::Hide() {
  if (dirty_) {
    Save(wysiwyg_, /*push_cloud=*/true);
  }
  PersistTabs();
  if (hwnd_) {
    ShowWindow(hwnd_, SW_HIDE);
  }
}

std::wstring NotesWindow::NormalizePathKey(const std::wstring& path) {
  if (path.empty() || IsOnlineNotePath(path)) {
    return path;
  }
  // GetFullPathNameW is a syscall, and this runs inside per-item loops (library
  // rail rebuild compares every file against every open tab, and per keystroke).
  // Paths repeat heavily within a session, so memoise the mapping. Keys are
  // immutable per path, so a cache entry never goes stale.
  static std::mutex s_mu;
  static std::unordered_map<std::wstring, std::wstring> s_cache;
  {
    std::lock_guard<std::mutex> lk(s_mu);
    const auto it = s_cache.find(path);
    if (it != s_cache.end()) {
      return it->second;
    }
  }
  std::wstring key = path;
  wchar_t buf[MAX_PATH * 4] = {};
  constexpr DWORD kBuf = static_cast<DWORD>(MAX_PATH * 4);
  const DWORD n = GetFullPathNameW(path.c_str(), kBuf, buf, nullptr);
  if (n != 0 && n < kBuf) {
    key = buf;
  }
  {
    std::lock_guard<std::mutex> lk(s_mu);
    if (s_cache.size() >= 8192) {
      s_cache.clear();
    }
    s_cache.emplace(path, key);
  }
  return key;
}

namespace {
std::wstring TrimWsLocal(std::wstring s) {
  while (!s.empty() && iswspace(s.front())) {
    s.erase(s.begin());
  }
  while (!s.empty() && iswspace(s.back())) {
    s.pop_back();
  }
  return s;
}

// Pull timeout scaled by document size: a visual edit in a large note
// pays Crepe getMarkdown + the block splice + full-document IPC, which
// a flat 250ms cannot cover past ~1MB — the save then aborts (safe,
// dirty retained) and autosave retries into the same wall. Small notes
// keep the snappy base timeout.
DWORD PullTimeoutMsForDoc(size_t doc_chars, DWORD base_ms) {
  if (doc_chars > 4000000) return 3000;
  if (doc_chars > 1000000) return 1500;
  if (doc_chars > 200000) return 600;
  return base_ms;
}

// English drafts (untitled.md / Untitled-1.md) → 未命名… (Typora CN / product).
std::wstring LocalizeUntitledStem(const std::wstring& stem) {
  if (stem.size() < 8 || _wcsnicmp(stem.c_str(), L"untitled", 8) != 0) {
    return stem;
  }
  const wchar_t* rest = stem.c_str() + 8;
  if (*rest == L'\0') {
    return L"未命名";
  }
  if (*rest == L'_' || *rest == L'-' || *rest == L' ') {
    return std::wstring(L"未命名") + rest;
  }
  return stem;
}

bool PathIsEnglishUntitledNote(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  std::wstring base =
      slash == std::wstring::npos ? path : path.substr(slash + 1);
  const size_t dot = base.find_last_of(L'.');
  if (dot != std::wstring::npos && dot > 0) {
    base = base.substr(0, dot);
  }
  return LocalizeUntitledStem(base) != base;
}

// Split leading ATX heading <-> title / body: pure logic in
// notes_title_model.h (mirrors wysiwyg_native.html; unit-tested headless).
// The title field holds only the document's real heading — display
// fallbacks (filename/session hint) must never be composed back into the
// document (AUDIT2/3 标题强插/清空复活).
using MdTitleBody = titlemodel::Parts;
using titlemodel::JoinMarkdownTitleBody;
using titlemodel::SplitMarkdownTitleBody;

bool IsGenericUntitledTitle(const std::wstring& s) {
  const std::wstring t = TrimWsLocal(s);
  return t.empty() || t == L"未命名" || t == L"在线笔记";
}

// 统一云端 title 与 Markdown 正文 H1：当云端标题有效（非空且非「未命名」）时，
// 若正文为空、无 H1，或现有 H1 为空/「未命名」，用云端标题对齐，避免出现
// 左侧列表显示真实名（如 vpn）而顶部标签与标题栏显示「未命名」的双源分裂。
std::wstring ReconcileOnlineMarkdownTitle(const std::wstring& body,
                                          const std::wstring& server_title) {
  const std::wstring st = TrimWsLocal(server_title);
  if (body.empty()) {
    return L"# " + st + L"\n\n";
  }
  if (IsGenericUntitledTitle(st)) {
    return body;
  }
  const MdTitleBody parts = SplitMarkdownTitleBody(body);
  if (!parts.emit_title_line || IsGenericUntitledTitle(parts.title)) {
    return JoinMarkdownTitleBody(st, parts.body, true);
  }
  return body;
}

// 重命名在线笔记时强制同步正文 H1（保留原正文与 YAML frontmatter）。
std::wstring ReplaceOnlineMarkdownTitle(const std::wstring& body,
                                        const std::wstring& new_title) {
  const std::wstring nt = TrimWsLocal(new_title);
  if (nt.empty()) {
    return body;
  }
  const MdTitleBody parts = SplitMarkdownTitleBody(body);
  return JoinMarkdownTitleBody(nt, parts.body, true);
}

// First ATX heading (# … ######); empty heading text → empty (use filename).
std::wstring ExtractMarkdownTitle(const std::wstring& md) {
  size_t pos = 0;
  const size_t n = md.size();
  if (n > 0 && md[0] == L'\xFEFF') {
    pos = 1;
  }
  auto read_line = [&](std::wstring* out) -> bool {
    if (pos >= n) {
      return false;
    }
    const size_t start = pos;
    while (pos < n && md[pos] != L'\n') {
      ++pos;
    }
    *out = md.substr(start, pos - start);
    if (!out->empty() && out->back() == L'\r') {
      out->pop_back();
    }
    if (pos < n) {
      ++pos;
    }
    return true;
  };

  std::wstring line;
  const size_t save = pos;
  if (!read_line(&line)) {
    return L"";
  }
  if (TrimWsLocal(line) == L"---") {
    while (read_line(&line)) {
      if (TrimWsLocal(line) == L"---") {
        break;
      }
    }
  } else {
    pos = save;
  }

  while (read_line(&line)) {
    const std::wstring t = TrimWsLocal(line);
    if (t.empty()) {
      continue;
    }
    size_t hashes = 0;
    while (hashes < t.size() && t[hashes] == L'#') {
      ++hashes;
    }
    if (hashes >= 1 && hashes <= 6 && hashes < t.size() &&
        (t[hashes] == L' ' || t[hashes] == L'\t')) {
      std::wstring title = TrimWsLocal(t.substr(hashes + 1));
      while (!title.empty() && title.back() == L'#') {
        title.pop_back();
      }
      return TrimWsLocal(title);
    }
    break;
  }
  return L"";
}

// Library tree: cheap first-heading peek so closed notes match tab titles.
// Disk peek is called once per file on every sidebar rebuild, so it must not
// hit the disk repeatedly. Cached by (path → mtime,size) — same scheme as the
// note-text cache in notes_library.cpp, so edits still show up immediately.
std::wstring PeekMarkdownTitleFromDisk(const std::wstring& path) {
  struct PeekEntry {
    FILETIME mtime{};
    ULONGLONG size = 0;
    std::wstring title;
  };
  static std::mutex s_mu;
  static std::unordered_map<std::wstring, PeekEntry> s_cache;
  static unsigned long long s_generation = 0;
  // A flush elsewhere (delete/rename/external invalidation) must drop our copy
  // too — mtime+size cannot see a same-length rewrite within one second.
  {
    const unsigned long long gen = NotesFileCacheGeneration();
    std::lock_guard<std::mutex> lk(s_mu);
    if (gen != s_generation) {
      s_cache.clear();
      s_generation = gen;
    }
  }
  FILETIME mt{};
  ULONGLONG sz = 0;
  {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
      mt = fad.ftLastWriteTime;
      sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }
    std::lock_guard<std::mutex> lk(s_mu);
    const auto it = s_cache.find(path);
    if (it != s_cache.end() && CompareFileTime(&it->second.mtime, &mt) == 0 &&
        it->second.size == sz) {
      return it->second.title;
    }
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::string raw(4096, '\0');
  in.read(raw.data(), static_cast<std::streamsize>(raw.size()));
  const std::streamsize got = in.gcount();
  if (got <= 0) {
    return {};
  }
  raw.resize(static_cast<size_t>(got));
  std::wstring wide;
  TextFileEncoding enc = TextFileEncoding::Utf8;
  if (!DecodeTextFileBytes(raw, &wide, &enc)) {
    wide = WidenUtf8(raw);
  }
  std::wstring title = ExtractMarkdownTitle(wide);
  {
    std::lock_guard<std::mutex> lk(s_mu);
    if (s_cache.size() >= 4096) {
      s_cache.clear();
    }
    PeekEntry e;
    e.mtime = mt;
    e.size = sz;
    e.title = title;
    s_cache[path] = std::move(e);
  }
  return title;
}
}  // namespace

std::wstring NotesWindow::NoteDisplayName(const std::wstring& path,
                                          bool peek_disk) const {
  std::wstring name;
  std::wstring ext;
  if (IsOnlineNotePath(path)) {
    // 优先使用非占位的 title_hint；若 title_hint 为空或仅为「未命名/在线笔记」，
    // 先查云端列表缓存中的真实标题，避免旧的占位 hint 反向覆盖标签与侧栏显示。
    std::wstring fallback_hint;
    const std::wstring key = NormalizePathKey(path);
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), key.c_str()) != 0) {
        continue;
      }
      if (i < tab_states_.size() && !tab_states_[i].title_hint.empty()) {
        std::wstring h = tab_states_[i].title_hint;
        if (h.rfind(L"☁ ", 0) == 0) h = h.substr(2);
        if (!IsGenericUntitledTitle(h)) {
          return h;
        }
        fallback_hint = std::move(h);
      }
      break;
    }
    const int id = OnlineNoteIdFromPath(path);
    for (const auto& it : library_online_cache_) {
      if (it.id == id && !it.title.empty()) {
        std::wstring t = it.title;
        if (t.rfind(L"☁ ", 0) == 0) t = t.substr(2);
        if (!IsGenericUntitledTitle(t)) {
          return t;
        }
        if (fallback_hint.empty()) {
          fallback_hint = std::move(t);
        }
        break;
      }
    }
    return fallback_hint.empty() ? std::wstring(L"在线笔记") : fallback_hint;
  }
  {
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring leaf =
        slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = leaf.find_last_of(L'.');
    // VS Code / Explorer: keep type suffix on tabs and the library tree.
    if (dot != std::wstring::npos && dot > 0 &&
        dot + 1 < leaf.size()) {
      ext = leaf.substr(dot);  // includes '.'
    }
  }
  // Managed vault mirror — never inherit a stale title_hint from another tab.
  if (IsVaultAccountsNotePath(path)) {
    name = L"账号库";
  }
  const bool md = PathIsMarkdownFile(path);
  const std::wstring key = NormalizePathKey(path);
  // Title-as-name is Markdown-only (Typora). Plain files keep Explorer names.
  if (name.empty() && md) {
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), key.c_str()) !=
          0) {
        continue;
      }
      // Only trust the synced title_hint — never Toast cache here. After
      // delete→seed 未命名, cache still holds the recycled note's H1 and would
      // paint「测试」on the new draft in the file tree (tab stem stayed 未命名).
      if (i < tab_states_.size() && !tab_states_[i].title_hint.empty()) {
        name = tab_states_[i].title_hint;
      }
      break;
    }
    if (name.empty() && peek_disk && !path.empty()) {
      name = PeekMarkdownTitleFromDisk(path);
    }
  }
  if (name.empty()) {
    const size_t slash = path.find_last_of(L"\\/");
    name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (name.empty()) {
      name = L"未命名";
    }
    // Prefer stem (notes.md → notes) then re-attach ext below.
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
      name = name.substr(0, dot);
    }
    name = LocalizeUntitledStem(name);
  }
  // Leave room for ".md" / ".txt" after ellipsis.
  const size_t max_base = ext.empty() ? 22u : 18u;
  if (name.size() > max_base) {
    name = name.substr(0, max_base > 2 ? max_base - 2 : max_base) + L"…";
  }
  if (!ext.empty()) {
    name += ext;
  }
  return name;
}

std::wstring NotesWindow::TabLabel(const std::wstring& path) const {
  // Dirty/saved glyph is painted beside the close plate (VS Code / Chrome
  // tab disk) — keep the text label clean of " ·".
  return NoteDisplayName(path, false);
}

void NotesWindow::SyncCurrentTabTitleHint() {
  if (loading_) {
    return;
  }
  EnsureTabStates();
  if (tab_index_ < 0 ||
      tab_index_ >= static_cast<int>(tab_states_.size())) {
    return;
  }
  auto& st = tab_states_[static_cast<size_t>(tab_index_)];
  // Non-Markdown: Explorer/Notepad — tab/tree show real filename, never H1.
  if (!PathLooksMarkdown()) {
    if (st.title_hint.empty()) {
      return;
    }
    st.title_hint.clear();
    RefreshCurrentTabLabel();
    RefreshTitle();
    RefreshSidebarLabelForPath(path_);
    SchedulePersistTabs();
    return;
  }
  std::wstring hint;
  if (wysiwyg_ && title_edit_) {
    // Native title is authoritative in WW — parsing body-only RichEdit after
    // H1 strip was clearing title_hint and left the title field empty on open.
    hint = NativeTitleText();
  } else {
    // Dirty WYSIWYG: Toast cache. Otherwise RichEdit (post-Load).
    std::wstring md;
    if (wysiwyg_ && web_.Ready() && dirty_) {
      md = web_.CachedMarkdown();
    } else if (edit_) {
      const int len = GetWindowTextLengthW(edit_);
      md.assign(static_cast<size_t>(len) + 1, L'\0');
      GetWindowTextW(edit_, md.data(), len + 1);
      md.resize(static_cast<size_t>(len));
    } else if (wysiwyg_) {
      md = web_.CachedMarkdown();
    }
    hint = ExtractMarkdownTitle(md);
  }
  if (st.title_hint == hint) {
    return;
  }
  st.title_hint = std::move(hint);
  RefreshCurrentTabLabel();
  RefreshTitle();
  RefreshSidebarLabelForPath(path_);
  // WebView library rail (TreeView is hidden) — keep titles in sync with H1.
  // Use the targeted single-row patch: the old PushLibraryRailState(false)
  // here re-enumerated the whole library + full innerHTML rebuild on every
  // H1 change (the title sync timer fires repeatedly while editing).
  if (library_web_.Host() && IsWindowVisible(library_web_.Host())) {
    UpdateLibraryRailTitleOnly(path_);
  }
  SchedulePersistTabs();
  // Debounced — syncing on every keystroke blocked the UI and made the
  // title field feel late (MoveFile + SHChangeNotify on the UI thread).
  ScheduleSyncFilenameToTitle();
}

void NotesWindow::RefreshSidebarLabelForPath(const std::wstring& path) {
  if (!sidebar_ || !sidebar_visible_ || path.empty()) {
    return;
  }
  const std::wstring key = NormalizePathKey(path);
  auto label_for = [&]() {
    std::wstring label = NoteDisplayName(path, false);
    if (PathIsPinned(path)) {
      label = L"   " + label;
    }
    return label;
  };
  auto set_label = [&](HTREEITEM h) {
    std::wstring label = label_for();
    TVITEMW set{};
    set.mask = TVIF_HANDLE | TVIF_TEXT;
    set.hItem = h;
    set.pszText = label.data();
    TreeView_SetItem(sidebar_, &set);
  };
  // Title typing calls this on every keystroke. Reuse the last tree item if
  // it is still alive and still points at this path (validated through
  // lParam, so a sidebar rebuild that recycled the handle is caught).
  auto item_points_at = [&](HTREEITEM h) -> bool {
    if (!h) {
      return false;
    }
    TVITEMW ti{};
    ti.mask = TVIF_HANDLE | TVIF_PARAM;
    ti.hItem = h;
    if (!TreeView_GetItem(sidebar_, &ti) || ti.lParam <= 0) {
      return false;
    }
    const size_t idx = static_cast<size_t>(ti.lParam) - 1;
    return idx < sidebar_paths_.size() &&
           _wcsicmp(NormalizePathKey(sidebar_paths_[idx]).c_str(),
                    key.c_str()) == 0;
  };
  if (item_points_at(sidebar_label_item_)) {
    set_label(sidebar_label_item_);
    return;
  }
  sidebar_label_item_ = nullptr;
  std::function<bool(HTREEITEM)> walk = [&](HTREEITEM item) -> bool {
    while (item) {
      if (item_points_at(item)) {
        sidebar_label_item_ = item;
        set_label(item);
        return true;
      }
      if (HTREEITEM child = TreeView_GetChild(sidebar_, item)) {
        if (walk(child)) {
          return true;
        }
      }
      item = TreeView_GetNextSibling(sidebar_, item);
    }
    return false;
  };
  walk(TreeView_GetRoot(sidebar_));
}

namespace {
void GpAddRoundRect(Gdiplus::GraphicsPath* path, float x, float y, float w,
                    float h, float radius) {
  if (!path || w <= 0.f || h <= 0.f) {
    return;
  }
  const float r = (std::min)(radius, (std::min)(w, h) * 0.5f);
  const float d = r * 2.f;
  path->AddArc(x, y, d, d, 180.f, 90.f);
  path->AddArc(x + w - d, y, d, d, 270.f, 90.f);
  path->AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
  path->AddArc(x, y + h - d, d, d, 90.f, 90.f);
  path->CloseFigure();
}

// Small pushpin (no ★): round head + short neck + needle tip.
void DrawTabPushPin(Gdiplus::Graphics& g, float cx, float cy, bool pinned,
                    bool hot) {
  const BYTE a = 255;
  Gdiplus::Color ink;
  if (pinned) {
    ink = hot ? Gdiplus::Color(a, 51, 65, 85) : Gdiplus::Color(a, 71, 85, 105);
  } else {
    ink = hot ? Gdiplus::Color(a, 100, 116, 139)
              : Gdiplus::Color(a, 168, 174, 184);
  }
  Gdiplus::SolidBrush br(ink);
  Gdiplus::Pen pen(ink, 1.25f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                 Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);

  // Tilt ~18° so it reads as a thumbtack, not a bullet.
  const float ang = -0.32f;
  const float ca = std::cos(ang);
  const float sa = std::sin(ang);
  auto xf = [&](float x, float y) {
    return Gdiplus::PointF(cx + x * ca - y * sa, cy + x * sa + y * ca);
  };

  // Head.
  const float hr = pinned ? 3.6f : 3.3f;
  const Gdiplus::PointF hc = xf(0.f, -3.2f);
  if (pinned) {
    g.FillEllipse(&br, hc.X - hr, hc.Y - hr, hr * 2.f, hr * 2.f);
  } else {
    g.DrawEllipse(&pen, hc.X - hr, hc.Y - hr, hr * 2.f, hr * 2.f);
  }
  // Collar under the head.
  const Gdiplus::PointF c0 = xf(-2.4f, -0.2f);
  const Gdiplus::PointF c1 = xf(2.4f, -0.2f);
  g.DrawLine(&pen, c0, c1);
  // Needle.
  const Gdiplus::PointF n0 = xf(0.f, -0.2f);
  const Gdiplus::PointF n1 = xf(0.f, 6.2f);
  g.DrawLine(&pen, n0, n1);
  if (pinned) {
    Gdiplus::PointF tip[3] = {xf(-1.8f, 4.2f), xf(1.8f, 4.2f), xf(0.f, 6.4f)};
    g.FillPolygon(&br, tip, 3);
  }
}

// 优化后的现代高质感云朵矢量图标 (天蓝色调，饱满圆润)
void DrawTabCloudGlyph(Gdiplus::Graphics& g, float cx, float cy, bool on) {
  Gdiplus::Color pen_color = on ? Gdiplus::Color(255, 79, 126, 196)
                                : Gdiplus::Color(255, 143, 176, 227);
  Gdiplus::Color fill_color = on ? Gdiplus::Color(200, 231, 238, 247)
                                 : Gdiplus::Color(140, 231, 238, 247);
  Gdiplus::Pen pen(pen_color, 1.25f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush fill(fill_color);

  Gdiplus::GraphicsPath path;
  path.AddArc(cx + 0.9f, cy - 1.5f, 4.6f, 4.6f, 270.f, 180.f);
  path.AddArc(cx - 3.6f, cy - 4.6f, 6.8f, 6.8f, 200.f, 150.f);
  path.AddArc(cx - 5.7f, cy - 2.0f, 5.0f, 5.0f, 90.f, 180.f);
  path.CloseFigure();

  g.FillPath(&fill, &path);
  g.DrawPath(&pen, &path);
}

// 本地文档/便签折角小纸张矢量图标 (极简现代，中性灰/石板蓝)
void DrawTabDocumentGlyph(Gdiplus::Graphics& g, float cx, float cy, bool on) {
  Gdiplus::Color pen_color = on ? Gdiplus::Color(255, 92, 113, 133)
                                : Gdiplus::Color(255, 132, 148, 163);
  Gdiplus::Color fill_color = on ? Gdiplus::Color(255, 255, 255, 255)
                                 : Gdiplus::Color(220, 237, 241, 244);
  Gdiplus::Pen pen(pen_color, 1.15f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush fill(fill_color);

  const float l = cx - 4.3f;
  const float r = cx + 4.3f;
  const float t = cy - 5.5f;
  const float b = cy + 5.5f;
  const float fold = 2.8f;

  Gdiplus::GraphicsPath doc;
  Gdiplus::PointF pts[5] = {
      {l, t},
      {r - fold, t},
      {r, t + fold},
      {r, b},
      {l, b}
  };
  doc.AddPolygon(pts, 5);
  g.FillPath(&fill, &doc);
  g.DrawPath(&pen, &doc);

  Gdiplus::PointF fold_pts[3] = {
      {r - fold, t},
      {r - fold, t + fold},
      {r, t + fold}
  };
  g.DrawLines(&pen, fold_pts, 3);

  Gdiplus::Pen line_pen(pen_color, 0.85f);
  g.DrawLine(&line_pen, l + 2.0f, cy + 0.6f, r - 2.0f, cy + 0.6f);
  g.DrawLine(&line_pen, l + 2.0f, cy + 3.0f, r - 3.0f, cy + 3.0f);
}

// System sticky tab (账号库): padlock where × would be.
void DrawTabLockGlyph(Gdiplus::Graphics& g, float cx, float cy) {
  Gdiplus::Pen pen(Gdiplus::Color(255, 92, 113, 133), 1.5f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                 Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  // Shackle
  g.DrawArc(&pen, cx - 3.4f, cy - 6.2f, 6.8f, 6.8f, 200.f, 140.f);
  // Body
  Gdiplus::SolidBrush body(Gdiplus::Color(255, 92, 113, 133));
  Gdiplus::GraphicsPath box;
  GpAddRoundRect(&box, cx - 4.2f, cy - 1.2f, 8.4f, 6.6f, 1.6f);
  g.FillPath(&body, &box);
  // Keyhole
  Gdiplus::SolidBrush hole(Gdiplus::Color(255, 255, 255, 255));
  g.FillEllipse(&hole, cx - 1.1f, cy + 0.2f, 2.2f, 2.2f);
  g.FillRectangle(&hole, cx - 0.55f, cy + 1.6f, 1.1f, 2.2f);
}

// VS Code / Chrome-class tab dirty: filled disc = unsaved; check = saved.
void DrawTabSaveGlyph(Gdiplus::Graphics& g, float cx, float cy, bool dirty) {
  if (dirty) {
    Gdiplus::SolidBrush disc(Gdiplus::Color(255, 34, 48, 62));
    const float r = 3.4f;
    g.FillEllipse(&disc, cx - r, cy - r, r * 2.f, r * 2.f);
    return;
  }
  // Saved: small check in muted ink (always visible so both states read).
  Gdiplus::Pen pen(Gdiplus::Color(255, 14, 124, 107), 1.6f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                 Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  g.DrawLine(&pen, cx - 3.2f, cy + 0.4f, cx - 0.6f, cy + 3.0f);
  g.DrawLine(&pen, cx - 0.6f, cy + 3.0f, cx + 3.6f, cy - 2.8f);
}
}  // namespace

void NotesWindow::RelayoutTabChips() {
  tab_chip_rects_.clear();
  tab_new_btn_rect_ = {};
  tab_scroll_left_rect_ = {};
  tab_scroll_right_rect_ = {};
  tab_all_rect_ = {};
  chrome_sidebar_rect_ = {};
  chrome_source_rect_ = {};
  chrome_outline_rect_ = {};
  tab_chips_dirty_ = false;
  if (!tabs_) {
    return;
  }
  HDC hdc = GetDC(tabs_);
  HFONT old = nullptr;
  if (ui_font_) {
    old = static_cast<HFONT>(SelectObject(hdc, ui_font_));
  }
  RECT rc{};
  GetClientRect(tabs_, &rc);
  const int W = rc.right - rc.left;
  const int h = 26;
  const int y = (std::max)(4, static_cast<int>((rc.bottom - h) / 2));
  // Right-hand chrome: visible toggles + 全部页签. Narrow windows keep only
  // 侧栏 + 全部页签 so chips keep usable width.
  const bool narrow = W < 720;
  struct ChromeBtn { RECT* rect; int w; };
  ChromeBtn chrome[] = {{&chrome_sidebar_rect_, 46},
                        {&chrome_source_rect_, narrow ? 0 : 46},
                        {&chrome_outline_rect_, narrow ? 0 : 46},
                        {&tab_all_rect_, 64}};
  int chrome_w = 8;
  for (const auto& b : chrome) {
    if (b.w > 0) chrome_w += b.w + 4;
  }
  int cx = W - chrome_w;
  for (auto& b : chrome) {
    if (b.w <= 0) continue;
    *b.rect = RECT{cx, y, cx + b.w, y + h};
    cx += b.w + 4;
  }
  const int chips_right = W - chrome_w - 40;  // room for + button
  const int avail = (std::max)(80, chips_right - 12);
  std::vector<int> widths;
  int total = 0;
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    const std::wstring label = TabLabel(tab_paths_[i]);
    SIZE sz{};
    GetTextExtentPoint32W(hdc, label.c_str(), static_cast<int>(label.size()),
                          &sz);
    int w = sz.cx + 30 + 16 + 16 + 26 + 8;
    w = (std::max)(148, (std::min)(280, w));
    widths.push_back(w);
    total += w + 8;
  }
  if (!widths.empty()) total -= 8;
  // Compress first (floor 96px), scroll only when compression is not enough.
  if (total > avail && !widths.empty()) {
    const int gaps = static_cast<int>(widths.size() - 1) * 8;
    const int each = (std::max)(96, (avail - gaps) /
                                        static_cast<int>(widths.size()));
    total = 0;
    for (auto& w : widths) {
      w = (std::min)(w, each);
      total += w + 8;
    }
    total -= 8;
  }
  tab_strip_content_w_ = total;
  const int max_scroll = (std::max)(0, total - avail);
  tab_scroll_x_ = (std::max)(0, (std::min)(tab_scroll_x_, max_scroll));
  // Keep the active chip visible after switches/resizes.
  if (tab_index_ >= 0 && tab_index_ < static_cast<int>(widths.size())) {
    int ax = 0;
    for (int i = 0; i < tab_index_; ++i) ax += widths[static_cast<size_t>(i)] + 8;
    const int aw = widths[static_cast<size_t>(tab_index_)];
    if (ax < tab_scroll_x_) tab_scroll_x_ = ax;
    if (ax + aw > tab_scroll_x_ + avail) {
      tab_scroll_x_ = (std::max)(0, ax + aw - avail);
    }
    tab_scroll_x_ = (std::min)(tab_scroll_x_, max_scroll);
  }
  int x = 12 - tab_scroll_x_;
  for (size_t i = 0; i < widths.size(); ++i) {
    tab_chip_rects_.push_back(RECT{x, y, x + widths[i], y + h});
    x += widths[i] + 8;
  }
  const int new_x = (std::min)(12 + total - tab_scroll_x_ + 4, chips_right + 4);
  tab_new_btn_rect_ = RECT{new_x, y + 2, new_x + 26, y + h - 2};
  if (max_scroll > 0) {
    tab_scroll_left_rect_ = RECT{0, y, 18, y + h};
    tab_scroll_right_rect_ = RECT{chips_right - 18, y, chips_right, y + h};
  }
  if (old) {
    SelectObject(hdc, old);
  }
  ReleaseDC(tabs_, hdc);
}

void NotesWindow::ShowAllTabsMenu() {
  if (tab_paths_.empty() || !hwnd_) {
    return;
  }
  HMENU m = CreatePopupMenu();
  if (!m) {
    return;
  }
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    std::wstring label = TabLabel(tab_paths_[i]);
    if (static_cast<int>(i) == tab_index_) {
      label = L"✓ " + label;
    }
    AppendMenuW(m, MF_STRING, static_cast<UINT>(1000 + i), label.c_str());
  }
  POINT sp{tab_all_rect_.left, tab_all_rect_.bottom + 2};
  if (tabs_) {
    ClientToScreen(tabs_, &sp);
  }
  SetForegroundWindow(hwnd_);
  const UINT cmd = TrackPopupMenu(
      m, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
      sp.x, sp.y, 0, hwnd_, nullptr);
  DestroyMenu(m);
  if (cmd >= 1000 && cmd < 1000 + tab_paths_.size()) {
    SwitchToTab(static_cast<int>(cmd - 1000), true);
  }
}

void NotesWindow::PaintTabBar(HDC hdc) {
  if (!tabs_ || !hdc) {
    return;
  }
  // Measure chips only when labels/count/size change — not every WM_PAINT.
  if (tab_chips_dirty_ || tab_chip_rects_.size() != tab_paths_.size()) {
    RelayoutTabChips();
  }
  RECT rc{};
  GetClientRect(tabs_, &rc);
  const int rw = rc.right - rc.left;
  const int rh = rc.bottom - rc.top;
  if (rw <= 0 || rh <= 0) {
    return;
  }
  // Double-buffer: GDI FillRect + Gdiplus on the same screen DC flickers on
  // every hover invalidate.
  HDC mem = CreateCompatibleDC(hdc);
  HBITMAP bmp = CreateCompatibleBitmap(hdc, rw, rh);
  HGDIOBJ old_bmp = SelectObject(mem, bmp);
  // Cool rail under chips so white idle/active pills separate (Chrome-like).
  const COLORREF desk = toast_ ? RGB(255, 248, 220) : rail_bg_;
  HBRUSH desk_br = CreateSolidBrush(desk);
  FillRect(mem, &rc, desk_br);
  DeleteObject(desk_br);
  HDC screen = hdc;
  hdc = mem;

  // Soft separator — rail gray, not heavy black.
  HPEN pen = CreatePen(PS_SOLID, 1, border_color_);
  HPEN old_pen = static_cast<HPEN>(SelectObject(hdc, pen));
  MoveToEx(hdc, 0, rc.bottom - 1, nullptr);
  LineTo(hdc, rc.right, rc.bottom - 1);
  SelectObject(hdc, old_pen);
  DeleteObject(pen);

  SetBkMode(hdc, TRANSPARENT);
  {
  Gdiplus::Graphics g(hdc);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
  g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

  const int chips_clip_right =
      tab_all_rect_.left > 0 ? tab_all_rect_.left - 44 : rw;
  SaveDC(hdc);
  IntersectClipRect(hdc, 0, 0, chips_clip_right, rh);
  const bool logged_in_for_cloud_badge = VaultHttpLoggedIn();
  for (size_t i = 0; i < tab_chip_rects_.size(); ++i) {
    const RECT& chip = tab_chip_rects_[i];
    const bool on = static_cast<int>(i) == tab_index_;
    const bool hover = tab_hover_index_ == static_cast<int>(i);
    const std::wstring& path_s = tab_paths_[i];
    const bool pinned = PathIsPinned(path_s);
    const float x = static_cast<float>(chip.left);
    const float y = static_cast<float>(chip.top);
    const float w = static_cast<float>(chip.right - chip.left);
    const float h = static_cast<float>(chip.bottom - chip.top);

    {
      Gdiplus::GraphicsPath path;
      GpAddRoundRect(&path, x + 1.f, y + 1.f, w - 2.f, h - 2.f, 9.f);
      // Cloud-import tabs (…\云笔记\…) use a blue shell to contrast local tabs.
      const bool cloud = PathLooksCloudNotes(path_s);
      if (cloud) {
        Gdiplus::SolidBrush fill(on ? Gdiplus::Color(255, 231, 238, 247)
                                    : hover ? Gdiplus::Color(255, 242, 246, 250)
                                            : Gdiplus::Color(255, 255, 255, 255));
        g.FillPath(&fill, &path);
        Gdiplus::Pen ring(Gdiplus::Color(255, 79, 126, 196), on ? 1.6f : 1.2f);
        g.DrawPath(&ring, &path);
        Gdiplus::SolidBrush bar(Gdiplus::Color(255, 79, 126, 196));
        g.FillRectangle(&bar, x + 2.f, y + 4.f, 3.f, h - 8.f);
      } else if (on) {
        Gdiplus::SolidBrush fill(Gdiplus::Color(255, 255, 255, 255));
        g.FillPath(&fill, &path);
        Gdiplus::Pen ring(Gdiplus::Color(255, 79, 126, 196), 1.25f);
        g.DrawPath(&ring, &path);
      } else if (hover) {
        Gdiplus::SolidBrush fill(Gdiplus::Color(255, 255, 255, 255));
        g.FillPath(&fill, &path);
        Gdiplus::Pen ring(Gdiplus::Color(255, 195, 207, 218), 1.f);
        g.DrawPath(&ring, &path);
      } else {
        Gdiplus::SolidBrush fill(Gdiplus::Color(255, 255, 255, 255));
        g.FillPath(&fill, &path);
        Gdiplus::Pen ring(Gdiplus::Color(255, 217, 225, 232), 1.f);
        g.DrawPath(&ring, &path);
      }
    }

    HFONT use = on && ui_font_bold_ ? ui_font_bold_ : ui_font_;
    HFONT old_f =
        use ? static_cast<HFONT>(SelectObject(hdc, use)) : nullptr;
    // Idle text a touch stronger so labels don't wash into the bar.
    SetTextColor(hdc, on ? text_color_ : RGB(92, 113, 133));

    // Thumbtack control (not ★): click = pin / unpin.
    const bool pin_hot = hover && tab_hover_zone_ == 1;
    RECT pin_hit{chip.left + 4, chip.top + 3, chip.left + 24, chip.bottom - 3};
    if (pin_hot) {
      Gdiplus::GraphicsPath pp;
      GpAddRoundRect(&pp, static_cast<float>(pin_hit.left),
                     static_cast<float>(pin_hit.top),
                     static_cast<float>(pin_hit.right - pin_hit.left),
                     static_cast<float>(pin_hit.bottom - pin_hit.top), 5.f);
      Gdiplus::SolidBrush pbg(Gdiplus::Color(255, 231, 238, 247));
      g.FillPath(&pbg, &pp);
    }
    DrawTabPushPin(g,
                   (static_cast<float>(pin_hit.left + pin_hit.right)) * 0.5f,
                   (static_cast<float>(pin_hit.top + pin_hit.bottom)) * 0.5f +
                       0.5f,
                   pinned, pin_hot);
    SetTextColor(hdc, on ? text_color_ : RGB(92, 113, 133));
    const int text_left = chip.left + 26;
    // Locked tabs (账号库 always; user lock): padlock instead of ×.
    const bool locked = PathIsLocked(path_s);
    const bool vault_locked = IsVaultAccountsNotePath(path_s);
    // Layout on right side (from right to left):
    // [close/lock ×: right-24..right-6] [save glyph: right-34] [cloud/doc glyph: right-50]
    const int save_cx = chip.right - 34;
    const int type_cx = chip.right - 50;
    const bool tab_dirty = on && dirty_;

    std::wstring label = TabLabel(path_s);
    if (label.rfind(L"☁ ", 0) == 0) {
      label = label.substr(2);
    }
    RECT text_rc{text_left, chip.top, chip.right - 60, chip.bottom};
    DrawTextW(hdc, label.c_str(), -1, &text_rc,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    const float cy_mid = (static_cast<float>(chip.top + chip.bottom)) * 0.5f;
    // 未登录不画云标（本地文件照常显示文档标）；已登录口径不变。
    const bool is_cloud =
        logged_in_for_cloud_badge &&
        (IsOnlineNotePath(path_s) || PathLooksCloudNotes(path_s) ||
         PathIsCloudSynced(path_s));
    if (is_cloud) {
      DrawTabCloudGlyph(g, static_cast<float>(type_cx), cy_mid, on);
    } else {
      DrawTabDocumentGlyph(g, static_cast<float>(type_cx), cy_mid, on);
    }

    const int tab_oid =
        IsOnlineNotePath(path_s) ? OnlineNoteIdFromPath(path_s) : 0;
    const bool tab_online_pending_or_failed =
        tab_oid > 0 && (pending_online_load_ids_.count(tab_oid) != 0 ||
                        online_load_failed_ids_.count(tab_oid) != 0);
    if (!tab_online_pending_or_failed) {
      DrawTabSaveGlyph(g, static_cast<float>(save_cx), cy_mid, tab_dirty);
    }

    if (locked) {
      // Padlock: vault cannot unlock; user-locked → click unlocks.
      const bool lock_hot = hover && tab_hover_zone_ == 2 && !vault_locked;
      RECT lock_rc{chip.right - 26, chip.top + 6, chip.right - 6,
                   chip.bottom - 6};
      if (lock_hot) {
        Gdiplus::GraphicsPath lp;
        GpAddRoundRect(&lp, static_cast<float>(lock_rc.left),
                       static_cast<float>(lock_rc.top),
                       static_cast<float>(lock_rc.right - lock_rc.left),
                       static_cast<float>(lock_rc.bottom - lock_rc.top), 6.f);
        Gdiplus::SolidBrush lbg(Gdiplus::Color(255, 231, 238, 247));
        g.FillPath(&lbg, &lp);
      }
      DrawTabLockGlyph(
          g, static_cast<float>(chip.right - 14),
          (static_cast<float>(chip.top + chip.bottom)) * 0.5f);
    } else {
      // Close always visible (faint); hot plate on hover.
      const bool close_hot = hover && tab_hover_zone_ == 2;
      RECT close_rc{chip.right - 26, chip.top + 6, chip.right - 6,
                    chip.bottom - 6};
      if (close_hot) {
        Gdiplus::GraphicsPath cp;
        GpAddRoundRect(&cp, static_cast<float>(close_rc.left),
                       static_cast<float>(close_rc.top),
                       static_cast<float>(close_rc.right - close_rc.left),
                       static_cast<float>(close_rc.bottom - close_rc.top), 6.f);
        Gdiplus::SolidBrush cbg(Gdiplus::Color(255, 231, 238, 247));
        g.FillPath(&cbg, &cp);
      }
      SetTextColor(hdc,
                   close_hot ? text_color_
                             : (on ? RGB(92, 113, 133) : RGB(132, 148, 163)));
      DrawTextW(hdc, L"×", -1, &close_rc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (old_f) {
      SelectObject(hdc, old_f);
    }
  }

  RestoreDC(hdc, -1);
  // Chrome toggle buttons + scroll arrows (visible entries, audit #14).
  {
    struct Btn { const RECT* r; const wchar_t* label; bool on; };
    const Btn btns[] = {
        {&chrome_sidebar_rect_, L"侧栏", sidebar_visible_},
        {&chrome_source_rect_, L"源码",
         wysiwyg_ && web_.IsSourceMode()},
        {&chrome_outline_rect_, L"大纲", outline_},
        {&tab_all_rect_, L"全部页签", false},
        {&tab_scroll_left_rect_, L"‹", tab_scroll_x_ > 0},
        {&tab_scroll_right_rect_, L"›",
         tab_scroll_x_ < tab_strip_content_w_},
    };
    for (const auto& b : btns) {
      if (b.r->right <= b.r->left) continue;
      Gdiplus::GraphicsPath bp;
      GpAddRoundRect(&bp, static_cast<float>(b.r->left),
                     static_cast<float>(b.r->top),
                     static_cast<float>(b.r->right - b.r->left),
                     static_cast<float>(b.r->bottom - b.r->top), 6.f);
      Gdiplus::SolidBrush bf(b.on ? Gdiplus::Color(255, 231, 238, 247)
                                  : Gdiplus::Color(255, 255, 255, 255));
      g.FillPath(&bf, &bp);
      Gdiplus::Pen bring(b.on ? Gdiplus::Color(255, 79, 126, 196)
                              : Gdiplus::Color(255, 217, 225, 232),
                         1.f);
      g.DrawPath(&bring, &bp);
      if (ui_font_) SelectObject(hdc, ui_font_);
      SetTextColor(hdc, b.on ? RGB(61, 104, 172) : muted_color_);
      RECT tr = *b.r;
      DrawTextW(hdc, b.label, -1, &tr,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
  }
  if (tab_new_btn_rect_.right > tab_new_btn_rect_.left) {
    const RECT& nb = tab_new_btn_rect_;
    const bool hot = tab_hover_index_ == -2;
    Gdiplus::GraphicsPath np;
    GpAddRoundRect(&np, static_cast<float>(nb.left),
                   static_cast<float>(nb.top),
                   static_cast<float>(nb.right - nb.left),
                   static_cast<float>(nb.bottom - nb.top), 6.f);
    Gdiplus::SolidBrush nfill(Gdiplus::Color(
        255, hot ? 231 : 243, hot ? 238 : 246, hot ? 247 : 248));
    g.FillPath(&nfill, &np);
    Gdiplus::Pen nring(Gdiplus::Color(255, 217, 225, 232), 1.f);
    g.DrawPath(&nring, &np);
    if (ui_font_) {
      SelectObject(hdc, ui_font_);
    }
    SetTextColor(hdc, hot ? text_color_ : muted_color_);
    RECT tr = nb;
    DrawTextW(hdc, L"+", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  }
  }  // Gdiplus::Graphics scope — flush before BitBlt

  BitBlt(screen, 0, 0, rw, rh, mem, 0, 0, SRCCOPY);
  SelectObject(mem, old_bmp);
  DeleteObject(bmp);
  DeleteDC(mem);
}

int NotesWindow::HitTestTabBar(POINT client, int* out_zone) const {
  if (out_zone) {
    *out_zone = 0;
  }
  // Chrome buttons first (zones 4..9), they overlay the chip strip tail.
  const struct { const RECT* r; int zone; } chrome[] = {
      {&tab_scroll_left_rect_, 4}, {&tab_scroll_right_rect_, 5},
      {&tab_all_rect_, 6},         {&chrome_sidebar_rect_, 7},
      {&chrome_source_rect_, 8},   {&chrome_outline_rect_, 9},
  };
  for (const auto& b : chrome) {
    if (b.r->right > b.r->left && PtInRect(b.r, client)) {
      if (out_zone) *out_zone = b.zone;
      return -1;
    }
  }
  if (tab_new_btn_rect_.right > tab_new_btn_rect_.left &&
      PtInRect(&tab_new_btn_rect_, client)) {
    if (out_zone) {
      *out_zone = 3;
    }
    return -1;
  }
  for (size_t i = 0; i < tab_chip_rects_.size(); ++i) {
    const RECT& chip = tab_chip_rects_[i];
    if (!PtInRect(&chip, client)) {
      continue;
    }
    if (out_zone) {
      // Hysteresis on pin/close edges so cursor hotspot changes don't oscillate
      // zone → Invalidate → flicker while the mouse is still.
      constexpr int kPinIn = 24;
      constexpr int kPinOut = 28;
      constexpr int kCloseIn = 26;
      constexpr int kCloseOut = 30;
      int zone = 0;
      if (tab_hover_index_ == static_cast<int>(i) && tab_hover_zone_ == 1) {
        zone = (client.x <= chip.left + kPinOut) ? 1 : 0;
      } else if (tab_hover_index_ == static_cast<int>(i) &&
                 tab_hover_zone_ == 2) {
        zone = (client.x >= chip.right - kCloseOut) ? 2 : 0;
      } else if (client.x <= chip.left + kPinIn) {
        zone = 1;
      } else if (client.x >= chip.right - kCloseIn) {
        zone = 2;
      }
      // Vault lock: no click target. User-locked: zone 2 = unlock (not close).
      if (zone == 2 && i < tab_paths_.size() &&
          IsVaultAccountsNotePath(tab_paths_[i])) {
        zone = 0;
      }
      *out_zone = zone;
    }
    return static_cast<int>(i);
  }
  return -1;
}

void NotesWindow::RebuildTabControl() {
  if (tab_paths_.empty()) {
    tab_index_ = 0;
  } else if (tab_index_ < 0 ||
             tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
  }
  if (tabs_) {
    RelayoutTabChips();
    InvalidateRect(tabs_, nullptr, FALSE);
  }
}

void NotesWindow::ScheduleLibraryRailPush() {
  if (!hwnd_) {
    PushLibraryRailState(false);
    return;
  }
  // Re-arming the same timer coalesces a burst (batch tab close) into one
  // full rail push after the burst settles.
  SetTimer(hwnd_, kLibraryRailPushTimer, 150, nullptr);
}

void NotesWindow::SchedulePersistTabs() {
  if (!hwnd_) {
    PersistTabs();
    return;
  }
  SetTimer(hwnd_, kPersistTabsTimer, 400, nullptr);
}

void NotesWindow::PersistTabs() {
  if (hwnd_) {
    KillTimer(hwnd_, kPersistTabsTimer);
  }
  EnsureTabStates();
  const std::wstring file = JoinPath(NativeDataDir(), L"notes_tabs.json");
  // 未登录启动被延期的 online:// 页签并回持久化会话（原位置），否则一次
  // 本地编辑触发的 PersistTabs 就会把在线页签从会话里抹掉。当前页序号
  // 按合并后的位置写，重启已登录时焦点仍落回同一本地页。
  PruneDeferredOnlineTabs();
  std::vector<std::wstring> merged_paths = tab_paths_;
  std::vector<std::wstring> merged_titles;
  std::vector<std::wstring> merged_owners;
  std::vector<long long> merged_since;
  merged_titles.reserve(tab_paths_.size());
  merged_owners.reserve(tab_paths_.size());
  merged_since.reserve(tab_paths_.size());
  // owner 不洗白（F2-10）：已记录归属的在线页签只在归属与当前
  // 会话一致时升级为复合键；异主原样保留，绝不因当前登录账号
  // 不同就改记为当前账号。无归属的在线页签（本会话新建/打开）
  // 才记当前复合键。
  const std::wstring current_owner = CurrentOnlineOwnerKey();
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    merged_titles.push_back(i < tab_states_.size()
                                ? tab_states_[i].title_hint
                                : std::wstring());
    std::wstring owner =
        i < tab_states_.size() ? tab_states_[i].online_owner : std::wstring();
    if (IsOnlineNotePath(tab_paths_[i]) && !current_owner.empty() &&
        (owner.empty() || OnlineOwnerMatchesCurrent(owner))) {
      owner = current_owner;
    }
    merged_owners.push_back(owner);
    merged_since.push_back(0);
  }
  int merged_current = tab_index_;
  for (const auto& deferred : deferred_online_tabs_) {
    const std::wstring key = NormalizePathKey(deferred.path);
    bool already = false;
    for (size_t j = 0; j < merged_paths.size(); ++j) {
      if (_wcsicmp(NormalizePathKey(merged_paths[j]).c_str(), key.c_str()) == 0) {
        // 异账号可能拥有相同 online://<id>，必须同时校验归属，防覆盖丢失原账号延期页签。
        if (!IsOnlineNotePath(deferred.path) ||
            merged_owners[j] == deferred.owner) {
          already = true;
          break;
        }
      }
    }
    if (already) {
      continue;
    }
    const size_t at = (std::min)(deferred.index, merged_paths.size());
    merged_paths.insert(merged_paths.begin() + static_cast<ptrdiff_t>(at),
                        deferred.path);
    merged_titles.insert(merged_titles.begin() + static_cast<ptrdiff_t>(at),
                         deferred.state.title_hint);
    merged_owners.insert(merged_owners.begin() + static_cast<ptrdiff_t>(at),
                         deferred.owner);
    merged_since.insert(merged_since.begin() + static_cast<ptrdiff_t>(at),
                        deferred.deferred_since);
    if (static_cast<int>(at) <= merged_current) {
      ++merged_current;
    }
  }
  // Objects carry optional title so cold-start tab chips match last-known heading
  // (Typora / VS Code: reopen session shows document titles, not only filenames).
  std::ostringstream out;
  out << "{\n  \"current\": " << merged_current << ",\n  \"tabs\": [\n";
  for (size_t i = 0; i < merged_paths.size(); ++i) {
    out << "    {\"path\": \"" << EscapeJson(NarrowUtf8(merged_paths[i]))
        << "\"";
    // Always emit title (even "") so clearing a heading drops the stale hint.
    out << ", \"title\": \""
        << EscapeJson(NarrowUtf8(merged_titles[i])) << "\"";
    if (IsOnlineNotePath(merged_paths[i]) && i < merged_owners.size() &&
        !merged_owners[i].empty()) {
      out << ", \"owner\": \""
          << EscapeJson(NarrowUtf8(merged_owners[i])) << "\"";
    }
    if (IsOnlineNotePath(merged_paths[i]) && i < merged_since.size() &&
        merged_since[i] > 0) {
      out << ", \"deferred_since\": " << merged_since[i];
    }
    out << "}";
    if (i + 1 < merged_paths.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ],\n  \"pinned\": [\n";
  for (size_t i = 0; i < pinned_paths_.size(); ++i) {
    out << "    \"" << EscapeJson(NarrowUtf8(pinned_paths_[i])) << "\"";
    if (i + 1 < pinned_paths_.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ],\n  \"locked\": [\n";
  for (size_t i = 0; i < locked_paths_.size(); ++i) {
    out << "    \"" << EscapeJson(NarrowUtf8(locked_paths_[i])) << "\"";
    if (i + 1 < locked_paths_.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]\n}\n";
  // Atomic replace: the old in-place ofstream truncated notes_tabs.json first,
  // so a crash mid-write (timer fires every 400ms of typing) corrupted the
  // whole session file.
  if (!WindowJsonStoreCanSave(file, &notes_tabs_guard_, "notes_tabs.json")) {
    return;
  }
  if (!AtomicWriteUtf8File(file, out.str(), true, false,
                           /*bak_requires_valid_json=*/true)) {
    // Metadata only — the note contents are safe — but losing the session file
    // silently means the user's tabs/pins vanish on next start with no clue
    // why. Warn once per session (full disk / read-only profile).
    static bool s_warned = false;
    if (!s_warned && status_) {
      s_warned = true;
      LogLineA("[notes] notes_tabs.json write failed (disk full / read-only?)");
      SetWindowTextW(status_, L"无法保存会话（标签/置顶）：请检查磁盘空间");
    }
  } else {
    notes_tabs_guard_.MarkSaved();
  }
}

void NotesWindow::LoadTabSession() {
  tab_paths_.clear();
  pinned_paths_.clear();
  locked_paths_.clear();
  tab_states_.clear();
  tab_index_ = 0;
  const std::wstring file = JoinPath(NativeDataDir(), L"notes_tabs.json");
  std::string json;
  if (!ReadWindowJsonStore(file, &notes_tabs_guard_, &json,
                           "notes_tabs.json")) {
    return;
  }
  auto append_utf8 = [](std::string* out, uint32_t cp) {
    if (cp <= 0x7F) {
      out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
      out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
      out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
      out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  };
  auto parse_hex4 = [](const std::string& s, size_t idx, uint32_t* out_val) {
    if (idx + 4 > s.size()) {
      return false;
    }
    uint32_t v = 0;
    for (size_t k = 0; k < 4; ++k) {
      const char c = s[idx + k];
      v <<= 4;
      if (c >= '0' && c <= '9') {
        v |= static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        v |= static_cast<uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        v |= static_cast<uint32_t>(c - 'A' + 10);
      } else {
        return false;
      }
    }
    *out_val = v;
    return true;
  };
  auto unescape_json = [&](const std::string& raw) {
    std::string unescaped;
    unescaped.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '\\' && i + 1 < raw.size()) {
        const char e = raw[++i];
        switch (e) {
          case 'n':
            unescaped.push_back('\n');
            break;
          case 'r':
            unescaped.push_back('\r');
            break;
          case 't':
            unescaped.push_back('\t');
            break;
          case 'b':
            unescaped.push_back('\b');
            break;
          case 'f':
            unescaped.push_back('\f');
            break;
          case '"':
          case '\\':
          case '/':
            unescaped.push_back(e);
            break;
          case 'u': {
            uint32_t cp = 0;
            if (parse_hex4(raw, i + 1, &cp)) {
              i += 4;
              if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < raw.size() &&
                  raw[i + 1] == '\\' && raw[i + 2] == 'u') {
                uint32_t low = 0;
                if (parse_hex4(raw, i + 3, &low) && low >= 0xDC00 &&
                    low <= 0xDFFF) {
                  cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                  i += 6;
                }
              }
              append_utf8(&unescaped, cp);
            } else {
              unescaped.push_back('u');
            }
            break;
          }
          default:
            unescaped.push_back(e);
            break;
        }
      } else {
        unescaped.push_back(raw[i]);
      }
    }
    return unescaped;
  };
  auto find_closing_quote = [](const std::string& s, size_t start_after_open) {
    size_t i = start_after_open;
    while (i < s.size()) {
      if (s[i] == '\\') {
        i += 2;
        continue;
      }
      if (s[i] == '"') {
        return i;
      }
      ++i;
    }
    return std::string::npos;
  };
  auto find_closing_brace = [&](const std::string& s, size_t open_brace) {
    size_t i = open_brace + 1;
    while (i < s.size()) {
      if (s[i] == '"') {
        const size_t q2 = find_closing_quote(s, i + 1);
        if (q2 == std::string::npos) {
          return std::string::npos;
        }
        i = q2 + 1;
        continue;
      }
      if (s[i] == '}') {
        return i;
      }
      ++i;
    }
    return std::string::npos;
  };
  auto looks_like_path = [](const std::string& unescaped) {
    if (unescaped.rfind("online://", 0) == 0) {
      return true;
    }
    return unescaped.size() >= 3 &&
           ((unescaped[1] == ':' &&
             (unescaped[2] == '\\' || unescaped[2] == '/')) ||
            unescaped[0] == '\\');
  };
  auto collect_paths = [&](const char* key, std::vector<std::wstring>* out) {
    const std::string needle = std::string("\"") + key + "\"";
    const size_t key_pos = json.find(needle);
    if (key_pos == std::string::npos) {
      return;
    }
    const size_t arr = json.find('[', key_pos);
    if (arr == std::string::npos) {
      return;
    }
    size_t pos = arr + 1;
    while (pos < json.size() && json[pos] != ']') {
      while (pos < json.size() &&
             (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' ||
              json[pos] == '\t' || json[pos] == ',')) {
        ++pos;
      }
      if (pos >= json.size() || json[pos] == ']') {
        break;
      }
      if (json[pos] != '"') {
        break;
      }
      const size_t q1 = pos;
      const size_t q2 = find_closing_quote(json, q1 + 1);
      if (q2 == std::string::npos) {
        break;
      }
      const std::string unescaped =
          unescape_json(json.substr(q1 + 1, q2 - q1 - 1));
      pos = q2 + 1;
      if (looks_like_path(unescaped)) {
        out->push_back(WidenUtf8(unescaped));
      }
    }
  };
  // Tabs: accept legacy string entries or {"path","title"} objects.
  std::vector<std::wstring> session_titles;
  std::vector<std::wstring> session_owners;  // online:// 归属（B-P1-7）
  std::vector<long long> session_since;
  {
    const size_t key_pos = json.find("\"tabs\"");
    if (key_pos != std::string::npos) {
      const size_t arr = json.find('[', key_pos);
      if (arr != std::string::npos) {
        size_t pos = arr + 1;
        while (pos < json.size() && json[pos] != ']') {
          while (pos < json.size() &&
                 (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' ||
                  json[pos] == '\t' || json[pos] == ',')) {
            ++pos;
          }
          if (pos >= json.size() || json[pos] == ']') {
            break;
          }
          if (json[pos] == '{') {
            const size_t end = find_closing_brace(json, pos);
            if (end == std::string::npos) {
              break;
            }
            const std::string obj = json.substr(pos, end - pos + 1);
            pos = end + 1;
            std::string path_u8;
            std::string title_u8;
            std::string owner_u8;
            auto field = [&](const char* name, std::string* dest) {
              const std::string needle = std::string("\"") + name + "\"";
              const size_t kp = obj.find(needle);
              if (kp == std::string::npos) {
                return;
              }
              const size_t colon = obj.find(':', kp + needle.size());
              if (colon == std::string::npos) {
                return;
              }
              const size_t q1 = obj.find('"', colon + 1);
              if (q1 == std::string::npos) {
                return;
              }
              const size_t q2 = find_closing_quote(obj, q1 + 1);
              if (q2 == std::string::npos) {
                return;
              }
              *dest = unescape_json(obj.substr(q1 + 1, q2 - q1 - 1));
            };
            field("path", &path_u8);
            field("title", &title_u8);
            field("owner", &owner_u8);
            long long since = 0;
            {
              const std::string needle = "\"deferred_since\"";
              const size_t kp = obj.find(needle);
              if (kp != std::string::npos) {
                const size_t colon = obj.find(':', kp + needle.size());
                if (colon != std::string::npos) {
                  since = atoll(obj.c_str() + colon + 1);
                }
              }
            }
            if (looks_like_path(path_u8)) {
              tab_paths_.push_back(WidenUtf8(path_u8));
              session_titles.push_back(WidenUtf8(title_u8));
              // owner 复合键含 api_base：只做小写/去空白规范化，
              // 与 OnlineOwnerKeyFor 的口径一致。
              session_owners.push_back(
                  NoteCloudNormalizeAccount(WidenUtf8(owner_u8)));
              session_since.push_back(since);
            }
          } else if (json[pos] == '"') {
            const size_t q1 = pos;
            const size_t q2 = find_closing_quote(json, q1 + 1);
            if (q2 == std::string::npos) {
              break;
            }
            const std::string unescaped =
                unescape_json(json.substr(q1 + 1, q2 - q1 - 1));
            pos = q2 + 1;
            if (looks_like_path(unescaped)) {
              tab_paths_.push_back(WidenUtf8(unescaped));
              session_titles.push_back(L"");
              session_owners.push_back(L"");  // 旧格式无归属
              session_since.push_back(0);
            }
          } else {
            break;
          }
        }
      }
    }
  }
  collect_paths("pinned", &pinned_paths_);
  collect_paths("locked", &locked_paths_);
  const size_t cur_key = json.find("\"current\"");
  if (cur_key != std::string::npos) {
    const size_t colon = json.find(':', cur_key);
    if (colon != std::string::npos) {
      tab_index_ = atoi(json.c_str() + colon + 1);
    }
  }
  // Drop session paths that no longer exist on disk (keep online:// tabs & align tab_index_).
  {
    std::vector<std::wstring> alive;
    std::vector<std::wstring> alive_titles;
    std::vector<std::wstring> alive_owners;
    std::vector<long long> alive_since;
    alive.reserve(tab_paths_.size());
    alive_titles.reserve(tab_paths_.size());
    int new_tab_index = 0;
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      const bool keep = IsOnlineNotePath(tab_paths_[i]) ||
                        GetFileAttributesW(tab_paths_[i].c_str()) !=
                            INVALID_FILE_ATTRIBUTES;
      if (keep) {
        if (static_cast<int>(i) == tab_index_) {
          new_tab_index = static_cast<int>(alive.size());
        }
        alive.push_back(tab_paths_[i]);
        alive_titles.push_back(i < session_titles.size() ? session_titles[i]
                                                         : L"");
        alive_owners.push_back(i < session_owners.size() ? session_owners[i]
                                                         : L"");
        alive_since.push_back(i < session_since.size() ? session_since[i]
                                                       : 0);
      }
    }
    tab_paths_ = std::move(alive);
    session_titles = std::move(alive_titles);
    session_owners = std::move(alive_owners);
    session_since = std::move(alive_since);
    tab_index_ = new_tab_index;
  }
  // Match Python _restore_session: merge recent library notes so files saved
  // outside the last tab list still reopen (capped at NewTab max of 12).
  constexpr int kMaxTabs = 12;
  if (static_cast<int>(tab_paths_.size()) < kMaxTabs) {
    const std::wstring dir = NotesLibraryDir(false);
    struct Recent {
      std::wstring path;
      ULONGLONG mtime = 0;
    };
    std::vector<Recent> recent;
    if (!dir.empty()) {
      WIN32_FIND_DATAW fd{};
      HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
      if (h != INVALID_HANDLE_VALUE) {
        do {
          if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
          }
          const std::wstring name = fd.cFileName;
          if (name.empty() || name[0] == L'.' ||
              name.rfind(L"_sess_", 0) == 0) {
            continue;
          }
          if (!IsOpenablePath(name)) {
            continue;
          }
          Recent r;
          r.path = dir + L"\\" + name;
          ULARGE_INTEGER u{};
          u.LowPart = fd.ftLastWriteTime.dwLowDateTime;
          u.HighPart = fd.ftLastWriteTime.dwHighDateTime;
          r.mtime = u.QuadPart;
          recent.push_back(std::move(r));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
      }
    }
    std::sort(recent.begin(), recent.end(),
              [](const Recent& a, const Recent& b) { return a.mtime > b.mtime; });
    auto already = [&](const std::wstring& p) {
      const std::wstring key = NormalizePathKey(p);
      for (const auto& t : tab_paths_) {
        if (_wcsicmp(NormalizePathKey(t).c_str(), key.c_str()) == 0) {
          return true;
        }
      }
      return false;
    };
    for (const auto& r : recent) {
      if (static_cast<int>(tab_paths_.size()) >= kMaxTabs) {
        break;
      }
      if (!already(r.path)) {
        tab_paths_.push_back(r.path);
        session_titles.push_back(L"");
        session_owners.push_back(L"");
        session_since.push_back(0);
      }
    }
  }
  if (tab_paths_.empty()) {
    tab_index_ = 0;
  } else if (tab_index_ < 0 ||
             tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = 0;
  }
  // Migrate leftover English drafts (untitled.md) → 未命名.md on disk + tabs.
  HealUntitledDraftsOnDisk();
  bool healed = false;
  for (auto& p : tab_paths_) {
    if (HealEnglishUntitledPath(&p)) {
      healed = true;
    }
  }
  for (auto& p : pinned_paths_) {
    if (HealEnglishUntitledPath(&p)) {
      healed = true;
    }
  }
  for (auto& p : locked_paths_) {
    if (HealEnglishUntitledPath(&p)) {
      healed = true;
    }
  }
  EnsureTabStates();
  for (size_t i = 0; i < tab_states_.size(); ++i) {
    if (i < session_titles.size() && !session_titles[i].empty()) {
      tab_states_[i].title_hint = session_titles[i];
    }
    if (i < session_owners.size()) {
      tab_states_[i].online_owner = session_owners[i];
    }
    if (i < session_since.size()) {
      tab_states_[i].deferred_since = session_since[i];
    }
  }
  if (healed) {
    SchedulePersistTabs();
  }
}

void NotesWindow::SwitchToTab(int index, bool save_current) {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size())) {
    return;
  }
  // Drop any pending debounced title sync: the outgoing tab is flushed by the
  // immediate SyncCurrentTabTitleHint() below, and a stray timer firing after
  // tab_index_/edit_ repoint would read the wrong tab's body.
  if (hwnd_) {
    KillTimer(hwnd_, kTitleSyncTimer);
    // The pending autosave belongs to the outgoing tab; Save() below runs
    // synchronously before the tab repoints, so dropping the timer here is
    // enough (the incoming tab re-arms on its first edit).
    KillTimer(hwnd_, kAutoSaveTimer);
  }
  const std::wstring incoming = tab_paths_[static_cast<size_t>(index)];
  const bool same_path =
      !path_.empty() &&
      _wcsicmp(NormalizePathKey(path_).c_str(),
               NormalizePathKey(incoming).c_str()) == 0;
  if (save_current) {
    // Only flush when dirty — Save() on a clean tab still rewrote the file
    // (and could push cloud), which made tab switches feel stuck.
    if (dirty_) {
      // Local write must not block the switch (no network), but the cloud push
      // still has to happen: skipping it here meant an edit made just before
      // switching tabs never reached the server once the user stopped editing
      // that note. Enqueue is async, so this stays off the UI thread's back.
      if (!FlushDirtyBeforeLeave()) {
        return;
      }
    }
    SyncCurrentTabTitleHint();
  } else if (!same_path) {
    // delete→seed / open another file: do NOT SyncFromWysiwyg — that copies
    // the previous Toast body into RichEdit and lets title sync rename the
    // new 未命名 draft back to the deleted note's name.
  } else {
    SyncFromWysiwyg();
    SyncCurrentTabTitleHint();
  }
  // Remember the outgoing tab's WYSIWYG / wrap / caret / scroll (M8).
  EnsureTabStates();
  if (save_current && tab_index_ >= 0 &&
      tab_index_ < static_cast<int>(tab_states_.size()) &&
      tab_index_ < static_cast<int>(tab_paths_.size())) {
    tab_states_[static_cast<size_t>(tab_index_)].wysiwyg = wysiwyg_;
    tab_states_[static_cast<size_t>(tab_index_)].source_view =
        wysiwyg_ && web_.IsSourceMode();
    tab_states_[static_cast<size_t>(tab_index_)].wrap = word_wrap_;
    if (edit_) {
      CHARRANGE cr{};
      SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
      tab_states_[static_cast<size_t>(tab_index_)].caret = cr.cpMin;
      tab_states_[static_cast<size_t>(tab_index_)].first_visible_line =
          static_cast<int>(
              SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0));
    }
  }
  tab_index_ = index;
  path_ = incoming;
  DismissLibraryMenu();
  HealRetargetPath(&path_);
  if (tabs_) {
    InvalidateRect(tabs_, nullptr, FALSE);
  }
  Load();
  EnsureTabStates();
  word_wrap_ = tab_states_[static_cast<size_t>(tab_index_)].wrap;
  ApplyWordWrap();
  if (menu_) {
    CheckMenuItem(menu_, kMenuWrap,
                  MF_BYCOMMAND | (word_wrap_ ? MF_CHECKED : MF_UNCHECKED));
  }
  // Read-only preview pane is opt-in; never inherit across tabs.
  if (preview_) {
    preview_ = false;
    if (menu_) {
      CheckMenuItem(menu_, kMenuPreviewPane, MF_BYCOMMAND | MF_UNCHECKED);
    }
    if (preview_web_.Host()) {
      preview_web_.Hide();
    }
    PersistViewSettings();
  }
  // Markdown → Typora-class editable preview (Toast WYSIWYG). Do not restore
  // tab_states_.wysiwyg=false from OpenPaths / session defaults — that left a
  // blank RichEdit stage after 「用 DeskNote 打开」 / 拖入 .md.
  if (PathLooksMarkdown() && !toast_) {
    EnsureMarkdownEditor(true);
    SyncCurrentTabTitleHint();
  } else {
    wysiwyg_ = false;
    tab_states_[static_cast<size_t>(tab_index_)].wysiwyg = false;
    ApplyWysiwygVisibility();
    if (edit_) {
      const int vis =
          tab_states_[static_cast<size_t>(tab_index_)].first_visible_line;
      if (vis > 0) {
        const int cur = static_cast<int>(
            SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0));
        SendMessageW(edit_, EM_LINESCROLL, 0, vis - cur);
      }
      const LONG caret = tab_states_[static_cast<size_t>(tab_index_)].caret;
      if (caret > 0) {
        CHARRANGE cr{caret, caret};
        SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
        SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
      }
      ShowWindow(edit_, SW_SHOW);
      SetFocus(edit_);
    }
  }
  RefreshTitle();
  if (outline_) {
    // Always arm — list may be hidden under WYSIWYG; rebuild before it shows.
    SetTimer(hwnd_, kOutlineTimer, 120, nullptr);
  }
  if (sidebar_visible_) {
    // Unified WebView rail owns selection highlight — skip TreeView walk.
    if (library_web_.Host() && IsWindowVisible(library_web_.Host())) {
      UpdateLibraryRailActiveOnly();
    } else {
      HighlightSidebarPath(path_);
    }
  }
  SchedulePersistTabs();
  UpdateStatusBar();
  UpdateModeStrip();
  // EnsureMarkdownEditor already LayoutClient'd for markdown; still needed
  // for non-md so chrome sizes catch up.
  if (!PathLooksMarkdown()) {
    LayoutClient();
  }
  FocusActiveEditor(true);
}

std::wstring NotesWindow::MakeNewNotePath() {
  // Match Python new_markdown_in_library: 未命名.md / 未命名_01.md …
  const std::wstring dir = NotesLibraryDir(true);
  CreateDirectoryW(dir.c_str(), nullptr);
  std::wstring path = JoinPath(dir, L"未命名.md");
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return path;
  }
  for (int n = 1; n < 1000; ++n) {
    wchar_t name[64];
    swprintf_s(name, L"未命名_%02d.md", n);
    path = JoinPath(dir, name);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      return path;
    }
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t fallback[64];
  swprintf_s(fallback, L"未命名_%04d%02d%02d_%02d%02d%02d.md", st.wYear,
             st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  return JoinPath(dir, fallback);
}

bool NotesWindow::SeedBlankDraftTab() {
  // Reuse an existing empty 未命名 draft before creating another one. Closing
  // the last tab (or deleting the last note) always seeds a blank draft, so
  // without this every such gesture left another empty 未命名_N.md behind and
  // the library filled up with them.
  const std::wstring dir = NotesLibraryDir(true);
  std::wstring path;
  {
    for (int i = 0; i < 1000; ++i) {
      wchar_t name[64];
      if (i == 0) {
        swprintf_s(name, L"未命名.md");
      } else {
        swprintf_s(name, L"未命名_%02d.md", i);
      }
      const std::wstring cand = JoinPath(dir, name);
      if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      // Only reuse a placeholder that carries no content the user could lose.
      std::ifstream in(cand, std::ios::binary);
      if (!in) {
        continue;
      }
      std::string raw((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
      const std::wstring txt = WidenUtf8(raw);
      std::wstring trimmed = txt;
      while (!trimmed.empty() && iswspace(trimmed.back())) {
        trimmed.pop_back();
      }
      while (!trimmed.empty() && iswspace(trimmed.front())) {
        trimmed.erase(trimmed.begin());
      }
      if (trimmed == L"#" || trimmed.empty()) {
        path = cand;
        break;
      }
    }
  }
  if (path.empty()) {
    path = MakeNewNotePath();
  }
  bool wrote = true;
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    std::ofstream out(path, std::ios::binary);
    out << u8"# \n\n";
    wrote = static_cast<bool>(out);
  }
  if (!wrote) {
    // Do not point the editor at a file that does not exist: the tab would look
    // fine but every later Save/rename would fail against a phantom path.
    MistAlert(hwnd_, L"新建笔记",
              L"无法在笔记库创建文件，请检查目录权限或磁盘空间。",
              MistMsgTone::Danger);
    return false;
  }
  InvalidateNotesFileCache();
  tab_paths_.assign(1, path);
  tab_states_.assign(1, TabState{});
  tab_index_ = 0;
  path_ = path;
  // New .md draft → editable preview (same as NewTab).
  tab_states_[0].wysiwyg = PathLooksMarkdown();
  dirty_ = false;
  // Drop the recycled note's Toast body immediately so tree/tab/title sync
  // cannot re-read「测试」and rename this 未命名 draft.
  if (web_.Available()) {
    web_.SetMarkdown(L"# \n\n", NoteBaseDir());
  }
  if (edit_) {
    loading_ = true;
    SetWindowTextW(edit_, L"# \n\n");
    loading_ = false;
  }
  SetNativeTitleText(L"");
  return true;
}

void NotesWindow::ActivateSeededBlankDraft(const std::wstring& removed_path) {
  dirty_ = false;
  // SeedBlank already wrote disk + cleared Toast/RichEdit — skip Load and a
  // second force SetMarkdown (those made delete-last feel multi-second).
  if (PathLooksMarkdown() && !toast_) {
    EnsureMarkdownEditor(false);
  } else {
    wysiwyg_ = false;
    ApplyWysiwygVisibility();
  }
  tab_chips_dirty_ = true;
  RebuildTabControl();
  RefreshTitle();
  UpdateStatusBar();
  UpdateModeStrip();
  SyncMdMenuState();
  ApplyViewMenuChecks();
  LayoutClient();
  if (sidebar_visible_ && sidebar_) {
    if (!removed_path.empty()) {
      SidebarRemovePaths({removed_path});
    }
    SidebarUpsertFile(path_);
  }
  SchedulePersistTabs();
  if (outline_) {
    SetTimer(hwnd_, kOutlineTimer, 120, nullptr);
  }
}

void NotesWindow::SyncTabsAndSidebar(bool reload_editor, bool rebuild_tree) {
  tab_chips_dirty_ = true;
  if (reload_editor) {
    if (tab_index_ < 0 ||
        tab_index_ >= static_cast<int>(tab_paths_.size())) {
      tab_index_ = tab_paths_.empty() ? 0
                                      : static_cast<int>(tab_paths_.size()) - 1;
    }
    if (!tab_paths_.empty()) {
      SwitchToTab(tab_index_, false);
    }
  }
  RebuildTabControl();
  if (rebuild_tree && sidebar_visible_) {
    RebuildSidebar();
  } else if (sidebar_visible_) {
    // Debounced: batch closes call this per tab; one coalesced push after
    // the burst is enough (tab_order/active are read at push time).
    ScheduleLibraryRailPush();
  }
  SchedulePersistTabs();
}

bool NotesWindow::HealRetargetPath(std::wstring* path_inout) {
  if (!path_inout || path_inout->empty()) {
    return false;
  }
  if (IsOnlineNotePath(*path_inout)) {
    return false;
  }
  const std::wstring old = *path_inout;
  if (!HealEnglishUntitledPath(path_inout)) {
    return false;
  }
  RetargetNotePath(old, *path_inout);
  RefreshSidebarLabelForPath(*path_inout);
  RefreshCurrentTabLabel();
  RefreshTitle();
  if (tabs_) {
    InvalidateRect(tabs_, nullptr, FALSE);
  }
  return true;
}

namespace {
std::wstring SanitizeNoteFileStem(const std::wstring& title) {
  std::wstring s;
  s.reserve(title.size());
  for (wchar_t c : title) {
    if (c < 32) {
      continue;
    }
    if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
        c == L'"' || c == L'<' || c == L'>' || c == L'|') {
      c = L'_';
    }
    s.push_back(c);
  }
  while (!s.empty() && iswspace(s.front())) {
    s.erase(s.begin());
  }
  while (!s.empty() && iswspace(s.back())) {
    s.pop_back();
  }
  // Trim trailing dots/spaces (Windows forbids).
  while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) {
    s.pop_back();
  }
  if (s.size() > 60) {
    s.resize(60);
    while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) {
      s.pop_back();
    }
  }
  return s;
}

}  // namespace

bool NotesWindow::RescueDirtyOnlineTab(const std::wstring& old_account) {
  // B-P1-8：被动登出/换号（或本地登出）关在线页签前，当前页未保存
  // 编辑另存本地恢复副本并明示，绝不静默丢弃。后台页签切换时已
  // Save 入队（SwitchToTab），dirty 只可能在当前页。
  // 恢复副本落在笔记库「云笔记恢复」目录（用户可见的本地文件），
  // 不进推送队列——显式登出会清队列，副本不受影响；正文归属靠
  // 文件名、副本头部注明与 toast 明示，不会被任何账号自动上传。
  if (!dirty_ || !IsOnlineNotePath(path_)) {
    return false;
  }
  const int note_id = OnlineNoteIdFromPath(path_);
  if (note_id <= 0 || pending_online_load_ids_.count(note_id) != 0 ||
      online_load_failed_ids_.count(note_id) != 0) {
    return false;  // 占位正文不是用户编辑，不救
  }
  // WYSIWYG 最后输入可能还在页面里：先拉回缓存再取正文；拉取失败
  // 退回缓存正文（至多缺最后几字，仍优于整篇丢弃）。
  SyncFromWysiwyg();
  const std::wstring body = CurrentPlainText();
  std::wstring title = NativeTitleText();
  if (title.empty()) {
    title = Tr("note_untitled");
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t stamp[32];
  swprintf_s(stamp, L"%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  // 副本头部注明来源账号 + note_id + 保留策略（F2-4）；空正文
  // （用户删光）也留说明副本（F2-2），不静默当无事发生。
  const std::wstring account_label =
      old_account.empty() ? Tr("account_status_signed_out") : old_account;
  std::wstring content = TrFmt("note_recovery_header", account_label,
                               std::to_wstring(note_id), stamp);
  content += body.empty() ? Tr("note_recovery_empty_body") : body;
  std::wstring stem = SanitizeNoteFileStem(title);
  if (stem.empty()) {
    stem = Tr("note_untitled");
  }
  auto unique_path = [&](const std::wstring& dir) {
    for (int n = 0; n < 1000; ++n) {
      std::wstring name = stem + Tr("note_recovery_suffix") + stamp;
      if (n > 0) {
        name += L"-" + std::to_wstring(n);
      }
      name += Tr("note_recovery_suffix_close") + L".md";
      const std::wstring candidate = JoinPath(dir, name);
      if (GetFileAttributesW(candidate.c_str()) ==
          INVALID_FILE_ATTRIBUTES) {
        return candidate;
      }
    }
    return std::wstring();
  };
  const std::wstring dir =
      JoinPath(NotesLibraryDir(true), Tr("note_recovery_dir"));
  CreateDirectoryW(dir.c_str(), nullptr);
  const std::wstring path = unique_path(dir);
  if (!path.empty() &&
      AtomicWriteUtf8File(path, NarrowUtf8(content), false)) {
    LogLineA("[notes] dirty online tab rescued to local recovery copy "
             "(note %d, account %s)",
             note_id, old_account.empty() ? "unknown" : "bound");
    ShowToast(TrFmt("toast_online_dirty_rescued", FileBaseName(path)));
    return true;
  }
  // 主目录写失败不静默（F2-2）：兜底写 NativeDataDir 下
  // restrict-owner 临时副本并 toast 明示完整路径；两处都失败
  // 同样 toast 明示，绝不只留一行日志。
  LogLineA("[notes] dirty online tab rescue to library failed (note %d), "
           "trying data-dir fallback",
           note_id);
  const std::wstring fallback_dir =
      JoinPath(NativeDataDir(), L"note_recovery_fallback");
  CreateDirectoryW(fallback_dir.c_str(), nullptr);
  const std::wstring fallback_path = unique_path(fallback_dir);
  if (!fallback_path.empty() &&
      AtomicWriteUtf8File(fallback_path, NarrowUtf8(content), false,
                          /*restrict_owner=*/true)) {
    ShowToast(TrFmt("toast_online_dirty_rescue_fallback", fallback_path));
    return true;
  }
  LogLineA("[notes] dirty online tab rescue failed everywhere (note %d)",
           note_id);
  ShowToast(Tr("toast_online_dirty_rescue_failed"));
  return false;
}


void NotesWindow::ScheduleSyncFilenameToTitle() {
  if (!hwnd_) {
    SyncFilenameToTitle();
    return;
  }
  SetTimer(hwnd_, kSyncFilenameTimer, 450, nullptr);
}

bool NotesWindow::SyncFilenameToTitle() {
  if (hwnd_) {
    KillTimer(hwnd_, kSyncFilenameTimer);
  }
  if (loading_ || path_.empty()) {
    return false;
  }
  // Cloud notes have no local filename to rename.
  if (IsOnlineNotePath(path_)) {
    return false;
  }
  // Title ↔ filename is Markdown / Typora behavior only — never for hosts,
  // .txt, or other Explorer-opened plain files.
  if (!PathLooksMarkdown()) {
    return false;
  }
  // Typora only auto-renames notes you own — never system/external files.
  if (IsHostsPath(path_)) {
    return false;
  }
  {
    const std::wstring key = NormalizePathKey(path_);
    auto under = [&](const std::wstring& root) {
      if (root.empty()) {
        return false;
      }
      const std::wstring r = NormalizePathKey(root);
      if (key.size() < r.size() ||
          _wcsnicmp(key.c_str(), r.c_str(), r.size()) != 0) {
        return false;
      }
      return key.size() == r.size() || key[r.size()] == L'\\';
    };
    if (!under(NotesLibraryDir(false)) &&
        !under(DocumentsDeskTidyNotesDir())) {
      return false;
    }
  }
  EnsureTabStates();
  if (tab_index_ < 0 ||
      tab_index_ >= static_cast<int>(tab_states_.size())) {
    return false;
  }
  const std::wstring& hint = tab_states_[static_cast<size_t>(tab_index_)].title_hint;
  if (hint.empty()) {
    return false;
  }
  const std::wstring want = SanitizeNoteFileStem(hint);
  if (want.empty()) {
    return false;
  }
  const size_t slash = path_.find_last_of(L"\\/");
  std::wstring name =
      slash == std::wstring::npos ? path_ : path_.substr(slash + 1);
  const size_t dot = name.find_last_of(L'.');
  const std::wstring stem =
      (dot == std::wstring::npos || dot == 0) ? name : name.substr(0, dot);
  if (_wcsicmp(stem.c_str(), want.c_str()) == 0) {
    return false;
  }
  // Typora-class: filename keeps following the title on every edit — not only
  // the first 未命名→标题 rename (Explorer stayed stale after that).
  return ApplySidebarRename(path_, want, true);
}

void NotesWindow::HealUntitledDraftsOnDisk() {
  auto scan = [this](const std::wstring& dir) {
    if (dir.empty()) {
      return;
    }
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      return;
    }
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        continue;
      }
      std::wstring full = dir + L"\\" + fd.cFileName;
      const std::wstring before = full;
      if (HealEnglishUntitledPath(&full)) {
        RetargetNotePath(before, full);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  };
  scan(NotesLibraryDir(true));
  const std::wstring docs = DocumentsDeskTidyNotesDir();
  if (!docs.empty() &&
      _wcsicmp(NormalizePathKey(docs).c_str(),
               NormalizePathKey(NotesLibraryDir(false)).c_str()) != 0) {
    scan(docs);
  }
}

namespace {
// The vault API syncs note bodies only — image binaries are never uploaded.
// An online note's `assets/foo.png` therefore resolves against 云笔记/assets,
// but the file usually still lives under whichever local note inserted it.
// Gather referenced files into the shared folder so online notes (and their
// preview tab) can display images that already exist somewhere in the library.
// Directory list under the notes library, cached briefly. MaterializeOnline-
// NoteAssets runs on the UI thread every time an online note is opened and only
// needs this list to locate assets/; a full walk is hundreds of FindFirstFile
// calls. The set changes at most when the user creates a note folder, so a
// few seconds of staleness is invisible (a miss simply re-walks next time).
std::vector<std::wstring> CachedNoteLibraryDirs() {
  static std::mutex mu;
  static std::vector<std::wstring> cache;
  static std::wstring cache_root;
  static ULONGLONG cache_tick = 0;
  constexpr ULONGLONG kTtlMs = 5000;

  const std::wstring root = NotesLibraryDir(false);
  if (root.empty()) {
    return {};
  }
  const ULONGLONG now = GetTickCount64();
  {
    std::lock_guard<std::mutex> lk(mu);
    if (!cache.empty() && cache_root == root && now - cache_tick < kTtlMs) {
      return cache;
    }
  }
  std::vector<std::wstring> dirs{root};
  for (size_t i = 0; i < dirs.size() && dirs.size() < 512; ++i) {
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((dirs[i] + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }
    do {
      const std::wstring name = fd.cFileName;
      if (name == L"." || name == L".." || (!name.empty() && name[0] == L'.')) {
        continue;
      }
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        dirs.push_back(JoinPath(dirs[i], name));
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  {
    std::lock_guard<std::mutex> lk(mu);
    cache = dirs;
    cache_root = root;
    cache_tick = now;
  }
  return dirs;
}

// 云笔记本地磁盘快照缓存（UTF-8）：首次重启/点击云笔记时毫秒级渲染，
// 同时后台静默校验云端最新版本，消除网络往返导致的白屏等待。
std::mutex g_online_cache_mu;
std::map<int, uint64_t> g_online_note_local_ver;

uint64_t GetOnlineNoteLocalVer(int note_id) {
  std::lock_guard<std::mutex> lk(g_online_cache_mu);
  auto it = g_online_note_local_ver.find(note_id);
  return it != g_online_note_local_ver.end() ? it->second : 0;
}

void BumpOnlineNoteLocalVer(int note_id) {
  if (note_id <= 0) return;
  std::lock_guard<std::mutex> lk(g_online_cache_mu);
  g_online_note_local_ver[note_id] += 1;
}

// 清理旧版本残留在笔记库「云笔记\.cache」下的磁盘快照缓存，避免污染用户笔记库目录。
void PurgeLegacyOnlineCacheInLibrary() {
  const std::wstring root = NotesLibraryDir(false);
  if (root.empty()) {
    return;
  }
  const std::wstring legacy_dir = JoinPath(JoinPath(root, L"云笔记"), L".cache");
  const DWORD attr = GetFileAttributesW(legacy_dir.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
    return;
  }
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(JoinPath(legacy_dir, L"*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        DeleteFileW(JoinPath(legacy_dir, fd.cFileName).c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(legacy_dir.c_str());
}

std::wstring OnlineDiskCacheDir() {
  static std::once_flag s_purge_legacy;
  std::call_once(s_purge_legacy, []() {
    PurgeLegacyOnlineCacheInLibrary();
    // 旧版平铺缓存（online_note_cache/note_<id>.md）没有账号归属：换号后
    // 会被当成新账号的正文直接渲染。一次性清除，之后只写账号子目录。
    const std::wstring root =
        JoinPath(NativeDataDir(), L"online_note_cache");
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(root, L"note_*.md").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
          DeleteFileW(JoinPath(root, fd.cFileName).c_str());
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  });
  const std::wstring cache_dir = JoinPath(NativeDataDir(), L"online_note_cache");
  CreateDirectoryW(cache_dir.c_str(), nullptr);
  return cache_dir;
}

// 磁盘缓存按账号隔离：子目录名是规范化登录名的 FNV-1a 哈希（不落明文
// 账号名、不用担心登录名里的路径字符）。未登录返回空 → 读写一律拒绝，
// 登出后打开 DeskNote 看不到旧缓存正文，换号也读不到上一账号的缓存。
std::wstring OnlineDiskCacheAccountDirFor(const std::wstring& account) {
  const std::wstring leaf = AccountHashLeaf(account);
  if (leaf.empty()) {
    return {};
  }
  const std::wstring dir = JoinPath(OnlineDiskCacheDir(), leaf);
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

std::wstring OnlineDiskCacheAccountDir() {
  return OnlineDiskCacheAccountDirFor(NoteCloudCurrentAccount());
}

std::wstring OnlineDiskCachePathFor(int note_id,
                                    const std::wstring& account) {
  const std::wstring dir = OnlineDiskCacheAccountDirFor(account);
  if (dir.empty()) {
    return {};
  }
  return JoinPath(dir, L"note_" + std::to_wstring(note_id) + L".md");
}

std::wstring OnlineDiskCachePath(int note_id) {
  return OnlineDiskCachePathFor(note_id, NoteCloudCurrentAccount());
}

// 在线笔记图片分账号目录（F2-14）：云笔记/<acct_hash>/ 为该账号
// 在线页签的 NoteBaseDir，assets/ 落其下；旧共享 云笔记/assets
// 只读兜底（Materialize 时拷入账号目录，永不向旧目录写/删）。
// 未登录返回旧云笔记根（占位正文无图可渲，Materialize 亦被登录
// 态拦截），不新建无主目录。
std::wstring OnlineAssetsBaseDirFor(const std::wstring& account) {
  const std::wstring cloud_dir =
      JoinPath(NotesLibraryDir(true), L"云笔记");
  CreateDirectoryW(cloud_dir.c_str(), nullptr);
  const std::wstring leaf = AccountHashLeaf(account);
  if (leaf.empty()) {
    return cloud_dir;
  }
  const std::wstring dir = JoinPath(cloud_dir, leaf);
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

bool ReadOnlineDiskCache(int note_id, std::wstring* out_body) {
  if (note_id <= 0 || !out_body || !VaultHttpLoggedIn()) {
    return false;
  }
  std::lock_guard<std::mutex> lk(g_online_cache_mu);
  const std::wstring path = OnlineDiskCachePath(note_id);
  if (path.empty()) {
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::string raw((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  if (raw.empty()) {
    return false;
  }
  *out_body = WidenUtf8(raw);
  return !out_body->empty();
}

void WriteOnlineDiskCache(int note_id, const std::wstring& body,
                          bool only_if_missing = false,
                          const std::wstring& expected_account = {}) {
  if (note_id <= 0 || body.empty() || !VaultHttpLoggedIn()) {
    return;
  }
  // 后台预取等异步正文必须绑归属账号（B-P1-2/F2-10）：先核当前
  // 账号仍是期望账号（登出/换号后不复活已清理的缓存），目录再按
  // 期望账号算——校验与算路径之间换号也不会落进新账号目录。
  if (!expected_account.empty() &&
      NoteCloudCurrentAccount() !=
          NoteCloudNormalizeAccount(expected_account)) {
    return;
  }
  std::lock_guard<std::mutex> lk(g_online_cache_mu);
  const std::wstring path =
      expected_account.empty()
          ? OnlineDiskCachePath(note_id)
          : OnlineDiskCachePathFor(note_id, expected_account);
  if (path.empty()) {
    return;
  }
  if (only_if_missing &&
      GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return;
  }
  const std::wstring tmp =
      path + L".tmp." + std::to_wstring(GetCurrentThreadId());
  const std::string utf8 = NarrowUtf8(body);
  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
  if (!out) {
    return;
  }
  out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
  out.close();
  if (out) {
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
  } else {
    DeleteFileW(tmp.c_str());
  }
}

void DeleteOnlineDiskCache(int note_id) {
  if (note_id <= 0) {
    return;
  }
  std::lock_guard<std::mutex> lk(g_online_cache_mu);
  const std::wstring path = OnlineDiskCachePath(note_id);
  if (!path.empty()) {
    DeleteFileW(path.c_str());
  }
}

void ClearAllOnlineDiskCache() {
  std::lock_guard<std::mutex> lk(g_online_cache_mu);
  g_online_note_local_ver.clear();
  // 递归清全部账号子目录 + 旧版平铺文件（登出/换号后不留任何正文）。
  std::vector<std::wstring> dirs{OnlineDiskCacheDir()};
  for (size_t i = 0; i < dirs.size(); ++i) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(dirs[i], L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }
    do {
      const std::wstring name = fd.cFileName;
      if (name == L"." || name == L"..") {
        continue;
      }
      const std::wstring child = JoinPath(dirs[i], name);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        dirs.push_back(child);
      } else {
        DeleteFileW(child.c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  for (size_t i = dirs.size(); i-- > 1;) {
    RemoveDirectoryW(dirs[i].c_str());
  }
  PurgeLegacyOnlineCacheInLibrary();
}

// WM_APP+89 载荷：正文 + 发起时的期望会话，UI 应用前双校验。
struct OnlineLoadResult {
  VaultHttpNote note;
  VaultExpectedSession expected;
};

void MaterializeOnlineNoteAssets(HWND hwnd, int note_id,
                                 const std::wstring& body,
                                 const VaultExpectedSession& expected) {
  if (body.empty()) {
    return;
  }
  // 图片拉取绑期望会话（F2-1）：正文属于哪个账号，图片就只在该
  // 账号会话下取、只落该账号目录；入口时已换号直接放弃。
  if (!expected.enabled || expected.account.empty() ||
      NoteCloudCurrentAccount() !=
          NoteCloudNormalizeAccount(expected.account)) {
    return;
  }
  const std::wstring dest_assets = JoinPath(
      OnlineAssetsBaseDirFor(expected.account), L"assets");
  const std::wstring legacy_assets = JoinPath(
      JoinPath(NotesLibraryDir(true), L"云笔记"), L"assets");
  // Collect referenced asset filenames (assets/<name>, deduplicated, ?/# stripped).
  std::vector<std::wstring> wanted;
  std::set<std::wstring> seen_leaf;
  size_t pos = 0;
  const std::wstring needle = L"assets/";
  while ((pos = body.find(needle, pos)) != std::string::npos) {
    size_t begin = pos + needle.size();
    size_t end = begin;
    while (end < body.size() && body[end] != L'"' && body[end] != L'\'' &&
           body[end] != L')' && body[end] != L' ' && body[end] != L'\n' &&
           body[end] != L'\r' && body[end] != L'>' && body[end] != L'?' &&
           body[end] != L'#') {
      ++end;
    }
    std::wstring leaf = body.substr(begin, end - begin);
    if (!leaf.empty() && leaf.find(L'/') == std::wstring::npos &&
        leaf.find(L'\\') == std::wstring::npos &&
        seen_leaf.insert(leaf).second) {
      wanted.push_back(leaf);
    }
    pos = end;
  }
  if (wanted.empty()) {
    return;
  }
  CreateDirectoryW(dest_assets.c_str(), nullptr);

  const std::wstring root = NotesLibraryDir(false);
  if (root.empty()) {
    return;
  }
  // Bounded, cached walk (max depth mirrors notes_library.cpp's WalkOpenable).
  const std::vector<std::wstring> dirs = CachedNoteLibraryDirs();

  // Collect images that are missing locally so they can be fetched from the
  // cloud on ONE background thread. Previously each missing image spawned its
  // own detached thread — a note referencing dozens of not-yet-present images
  // opened dozens of concurrent WinHTTP requests at once.
  std::vector<std::pair<std::wstring, std::wstring>> to_fetch;  // leaf,dest
  for (const std::wstring& leaf : wanted) {
    const std::wstring dest = JoinPath(dest_assets, leaf);
    if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
      continue;  // already present
    }
    // 旧共享目录只读兜底（F2-14）：命中只拷入账号目录，不写不删
    // 旧目录；云端拉取的新图一律只进账号目录。
    if (_wcsicmp(legacy_assets.c_str(), dest_assets.c_str()) != 0) {
      const std::wstring legacy = JoinPath(legacy_assets, leaf);
      if (GetFileAttributesW(legacy.c_str()) != INVALID_FILE_ATTRIBUTES &&
          CopyFileW(legacy.c_str(), dest.c_str(), FALSE)) {
        continue;
      }
    }
    bool found_local = false;
    for (const std::wstring& dir : dirs) {
      if (_wcsicmp(dir.c_str(), dest_assets.c_str()) == 0) {
        continue;
      }
      // Images are stored under each note's own <folder>/assets/<name>,
      // not at the folder root.
      const std::wstring candidate =
          JoinPath(JoinPath(dir, L"assets"), leaf);
      if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      CopyFileW(candidate.c_str(), dest.c_str(), FALSE);
      found_local = true;
      break;
    }
    if (!found_local && note_id > 0) {
      to_fetch.emplace_back(leaf, dest);
    }
  }
  // 多图并发拉取（最多 3 路并发），显著缩短含多张图片的云笔记首次渲染耗时。
  if (!to_fetch.empty() && hwnd && VaultHttpLoggedIn()) {
    std::thread([hwnd, note_id, expected,
                 to_fetch = std::move(to_fetch)]() {
      const size_t total = to_fetch.size();
      const size_t workers = (std::min)(static_cast<size_t>(3), total);
      std::atomic<size_t> next_idx{0};
      std::atomic<int> wrote_any{0};
      auto run_worker = [&]() {
        for (;;) {
          const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
          if (idx >= total) {
            break;
          }
          const auto& lf = to_fetch[idx];
          std::vector<BYTE> bytes;
          // 带 expected 发请求：取 token 同一快照复核，换号不发。
          if (!VaultHttpGetNoteAsset(note_id, lf.first, &bytes, expected,
                                     nullptr) ||
              bytes.empty()) {
            continue;
          }
          // 写盘前复核（F2-1）：在途期间登出/换号则丢弃，不把旧
          // 账号图片落进任何目录（目标虽已按期望账号算，登出清理
          // 后复活账号目录同样不允许）。
          if (VaultHttpSessionGeneration() != expected.generation ||
              NoteCloudCurrentAccount() !=
                  NoteCloudNormalizeAccount(expected.account)) {
            continue;
          }
          const std::wstring part =
              lf.second + L".part." + std::to_wstring(GetCurrentThreadId());
          std::ofstream out(part, std::ios::binary | std::ios::trunc);
          const bool wrote = static_cast<bool>(out);
          if (wrote) {
            out.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            out.close();
          }
          if (wrote && out &&
              MoveFileExW(part.c_str(), lf.second.c_str(),
                          MOVEFILE_REPLACE_EXISTING)) {
            wrote_any.fetch_add(1, std::memory_order_relaxed);
          } else {
            DeleteFileW(part.c_str());
          }
        }
      };
      if (workers <= 1) {
        run_worker();
      } else {
        std::vector<std::thread> pool;
        pool.reserve(workers);
        for (size_t i = 0; i < workers; ++i) {
          pool.emplace_back(run_worker);
        }
        for (auto& t : pool) {
          if (t.joinable()) {
            t.join();
          }
        }
      }
      if (wrote_any.load(std::memory_order_relaxed) > 0 && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP + 95, static_cast<WPARAM>(note_id), 0);
      }
    }).detach();
  }
}
bool TryRenameNoteFile(const std::wstring& src, const std::wstring& dest) {
  if (src.empty() || dest.empty() ||
      _wcsicmp(src.c_str(), dest.c_str()) == 0) {
    return false;
  }
  // Preserve a user-set read-only flag. Clearing it outright told the OS the
  // file is freely modifiable from then on — read-only is how a user says
  // "don't touch this", and silently stripping it defeats that protection.
  const DWORD orig_attrs = GetFileAttributesW(src.c_str());
  const bool was_readonly =
      orig_attrs != INVALID_FILE_ATTRIBUTES &&
      (orig_attrs & FILE_ATTRIBUTE_READONLY) != 0;
  if (was_readonly) {
    SetFileAttributesW(src.c_str(), orig_attrs & ~FILE_ATTRIBUTE_READONLY);
  } else {
    SetFileAttributesW(src.c_str(), FILE_ATTRIBUTE_NORMAL);
  }
  // Re-apply the read-only flag on the renamed file (its new path).
  auto restore_readonly = [was_readonly](const std::wstring& p) {
    if (!was_readonly || p.empty()) {
      return;
    }
    const DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) {
      SetFileAttributesW(p.c_str(), a | FILE_ATTRIBUTE_READONLY);
    }
  };
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (attempt > 0) {
      Sleep(50u * static_cast<DWORD>(attempt));
    }
    if (MoveFileW(src.c_str(), dest.c_str())) {
      restore_readonly(dest);
      return true;
    }
    if (MoveFileExW(src.c_str(), dest.c_str(),
                    MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING |
                        MOVEFILE_WRITE_THROUGH)) {
      restore_readonly(dest);
      return true;
    }
  }
  // Shell rename (OneDrive / Explorer locks often honor this when MoveFile fails).
  {
    std::vector<wchar_t> from(src.begin(), src.end());
    from.push_back(L'\0');
    from.push_back(L'\0');
    std::vector<wchar_t> to(dest.begin(), dest.end());
    to.push_back(L'\0');
    to.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_RENAME;
    op.pFrom = from.data();
    op.pTo = to.data();
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOF_NORECURSION;
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted &&
        GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
      restore_readonly(dest);
      return true;
    }
  }
  // Byte-copy then delete source — last resort so Explorer never keeps untitled.md
  // while the UI already says 未命名.
  {
    std::ifstream in(src, std::ios::binary);
    if (in) {
      std::string data;
      in.seekg(0, std::ios::end);
      const std::streamoff len = in.tellg();
      in.seekg(0, std::ios::beg);
      if (len > 0) {
        data.resize(static_cast<size_t>(len));
        in.read(data.data(), len);
      }
      in.close();
      std::ofstream out(dest, std::ios::binary | std::ios::trunc);
      if (out) {
        if (!data.empty()) {
          out.write(data.data(), static_cast<std::streamsize>(data.size()));
        }
        out.close();
        if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
          // src is read-only by now if the user protected it; clear just for
          // the delete, then re-apply the flag to the new file.
          SetFileAttributesW(src.c_str(), FILE_ATTRIBUTE_NORMAL);
          if (DeleteFileW(src.c_str())) {
            restore_readonly(dest);
            return true;
          }
          SHFILEOPSTRUCTW del{};
          std::vector<wchar_t> doomed(src.begin(), src.end());
          doomed.push_back(L'\0');
          doomed.push_back(L'\0');
          del.wFunc = FO_DELETE;
          del.pFrom = doomed.data();
          del.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT |
                       FOF_ALLOWUNDO | FOF_NORECURSION;
          if (SHFileOperationW(&del) == 0 && !del.fAnyOperationsAborted &&
              GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
            restore_readonly(dest);
            return true;
          }
          // 原文件删不掉（被占用）：绝不能留下两份文件！回滚删掉刚复制出的 dest 并返回失败。
          DeleteFileW(dest.c_str());
          LogLine(L"[notes] rename copy aborted because source is locked %lu: %s",
                  GetLastError(), src.c_str());
          restore_readonly(src);
          return false;
        }
      }
    }
  }
  // Rename failed — the original file is untouched, so put its protection back.
  restore_readonly(src);
  LogLine(L"[notes] rename failed %lu: %s -> %s", GetLastError(), src.c_str(),
          dest.c_str());
  return false;
}

// Next free 未命名[_NN].ext beside `dir` (same folder as the English draft).
std::wstring NextLocalizedUntitledPath(const std::wstring& dir,
                                       const std::wstring& sfx) {
  std::wstring path = JoinPath(dir, std::wstring(L"未命名") + sfx);
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return path;
  }
  for (int n = 1; n < 1000; ++n) {
    wchar_t name[80];
    swprintf_s(name, L"未命名_%02d", n);
    path = JoinPath(dir, std::wstring(name) + sfx);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      return path;
    }
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t fallback[96];
  swprintf_s(fallback, L"未命名_%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  return JoinPath(dir, std::wstring(fallback) + sfx);
}

void NotifyShellFileRenamed(const std::wstring& old_path,
                            const std::wstring& new_path) {
  if (old_path.empty() || new_path.empty()) {
    return;
  }
  // Flush asynchronously so an already-open Explorer window drops the stale
  // "untitled.md" row without blocking the UI thread.
  SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT,
                 old_path.c_str(), new_path.c_str());
  const size_t slash = new_path.find_last_of(L"\\/");
  if (slash != std::wstring::npos && slash > 0) {
    const std::wstring dir = new_path.substr(0, slash);
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT,
                   dir.c_str(), nullptr);
  }
}

bool SelectPathInExplorer(const std::wstring& path) {
  if (path.empty()) {
    return false;
  }
  PIDLIST_ABSOLUTE pidl = nullptr;
  if (FAILED(SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr)) ||
      !pidl) {
    return false;
  }
  const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
  CoTaskMemFree(pidl);
  return SUCCEEDED(hr);
}
}  // namespace

bool NotesWindow::HealEnglishUntitledPath(std::wstring* path_inout) {
  if (!path_inout || path_inout->empty() ||
      !PathIsEnglishUntitledNote(*path_inout)) {
    return false;
  }
  const std::wstring old_path = *path_inout;
  const std::wstring old_key = NormalizePathKey(old_path);
  const size_t slash = old_path.find_last_of(L"\\/");
  const std::wstring base =
      slash == std::wstring::npos ? old_path : old_path.substr(slash + 1);
  const size_t dot = base.find_last_of(L'.');
  const std::wstring stem =
      (dot == std::wstring::npos || dot == 0) ? base : base.substr(0, dot);
  const std::wstring sfx =
      (dot == std::wstring::npos || dot == 0) ? L".md" : base.substr(dot);
  const std::wstring new_stem = LocalizeUntitledStem(stem);
  if (new_stem == stem) {
    return false;
  }
  // Same folder as the draft (Documents\DeskTidy\notes, exe\笔记, …) —
  // do not require NotesLibraryDir: empty notepad_folder still left legacy
  // untitled.md under 文档\DeskTidy\notes while UI already said 未命名.
  std::wstring dir =
      slash == std::wstring::npos ? NotesLibraryDir(true) : old_path.substr(0, slash);
  std::wstring dest = JoinPath(dir, new_stem + sfx);
  if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
    dest = NextLocalizedUntitledPath(dir, sfx);
  }
  if (_wcsicmp(NormalizePathKey(dest).c_str(), old_key.c_str()) == 0) {
    return false;
  }
  if (GetFileAttributesW(old_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    // Only retarget when dest already exists (prior rename). Never invent a
    // path and leave untitled.md orphaned on disk.
    if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
      *path_inout = dest;
      return true;
    }
    return false;
  }
  if (!TryRenameNoteFile(old_path, dest)) {
    return false;
  }
  InvalidateNotesFileCache();
  NotifyShellFileRenamed(old_path, dest);
  *path_inout = dest;
  return true;
}

void NotesWindow::RetargetNotePath(const std::wstring& old_path,
                                   const std::wstring& new_path) {
  if (old_path.empty() || new_path.empty()) {
    return;
  }
  const std::wstring old_key = NormalizePathKey(old_path);
  const std::wstring new_key = NormalizePathKey(new_path);
  if (_wcsicmp(old_key.c_str(), new_key.c_str()) == 0) {
    return;
  }
  for (auto& t : tab_paths_) {
    if (_wcsicmp(NormalizePathKey(t).c_str(), old_key.c_str()) == 0) {
      t = new_path;
    }
  }
  for (auto& p : pinned_paths_) {
    if (_wcsicmp(NormalizePathKey(p).c_str(), old_key.c_str()) == 0) {
      p = new_path;
    }
  }
  for (auto& p : locked_paths_) {
    if (_wcsicmp(NormalizePathKey(p).c_str(), old_key.c_str()) == 0) {
      p = new_path;
    }
  }
  for (auto& s : sidebar_paths_) {
    if (!s.empty() &&
        _wcsicmp(NormalizePathKey(s).c_str(), old_key.c_str()) == 0) {
      s = new_path;
    }
  }
  bool order_changed = false;
  for (auto& kv : sidebar_order_) {
    for (auto& item_key : kv.second) {
      if (_wcsicmp(NormalizePathKey(item_key).c_str(), old_key.c_str()) == 0) {
        item_key = new_key;
        order_changed = true;
      }
    }
  }
  if (order_changed) {
    PersistSidebarOrder();
  }
  if (_wcsicmp(NormalizePathKey(path_).c_str(), old_key.c_str()) == 0) {
    path_ = new_path;
  }
  // Cloud link must follow the file, or a renamed synced note silently stops
  // syncing and the cloud copy becomes an orphan.
  if (NoteCloudRetargetLink(&cloud_sync_, old_path, new_path)) {
    SaveNoteCloudSync(cloud_sync_);
    SaveLibraryUidIndex(NotesLibraryDir(true), cloud_sync_);
  }
  SchedulePersistTabs();
}

void NotesWindow::RevealPathInExplorer(std::wstring path) {
  if (path.empty()) {
    return;
  }
  HealUntitledDraftsOnDisk();
  HealRetargetPath(&path);
  // Flush title→filename before selecting so Explorer never stays on 未命名.md.
  if (!path_.empty() &&
      _wcsicmp(NormalizePathKey(path).c_str(),
               NormalizePathKey(path_).c_str()) == 0) {
    SyncCurrentTabTitleHint();
    SyncFilenameToTitle();
    path = path_;
  }
  // If still English on disk, force one more heal after flush.
  if (PathIsEnglishUntitledNote(path)) {
    Save(true);
    HealRetargetPath(&path);
  }
  // Stale sidebar/tab path may still say untitled while path_ is already 未命名.
  if (PathIsEnglishUntitledNote(path) && !path_.empty() &&
      !PathIsEnglishUntitledNote(path_)) {
    path = path_;
  }
  const DWORD attr = GetFileAttributesW(path.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES) {
    OpenNotesFolder();
    return;
  }
  // Unicode-safe select; explorer.exe /select often fails on 未命名.md and
  // leaves a stale untitled.md Explorer window open.
  if (!SelectPathInExplorer(path)) {
    const std::wstring arg = L"/select,\"" + path + L"\"";
    ShellExecuteW(hwnd_, L"open", L"explorer.exe", arg.c_str(), nullptr,
                  SW_SHOWNORMAL);
  }
  if (status_) {
    SetWindowTextW(status_, L"已在资源管理器中选中");
  }
}

void NotesWindow::ShowNewNoteMenu(POINT screen_pt) {
  if (!VaultHttpLoggedIn()) {
    // 未登录不弹二选一菜单（云文档入口不显示），＋ 直接新建本地文档。
    NewTab();
    if (sidebar_visible_) {
      RebuildSidebar();
    }
    return;
  }
  HMENU m = CreatePopupMenu();
  if (!m) {
    NewTab();
    return;
  }
  AppendMenuW(m, MF_STRING, 1, L"新建本地文档（选择模板）…");
  AppendMenuW(m, MF_STRING, 2, Tr("notes_menu_new_online").c_str());
  SetForegroundWindow(hwnd_);
  const UINT cmd = TrackPopupMenu(
      m, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
      screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
  DestroyMenu(m);
  if (cmd == 1) {
    NewTab();
    if (sidebar_visible_) {
      RebuildSidebar();
    }
  } else if (cmd == 2) {
    NewOnlineNoteInEditor();
  }
}

namespace {
// New-note templates are real file types (Office-style picker), not Markdown
// in disguise: .docx/.xlsx/.pptx are genuine OOXML packages written by the
// stored-zip writer below; md/txt/csv/rtf open in DeskNote, Office formats
// open with the system association (DeskNote cannot edit them).
struct NoteTemplateDef {
  const wchar_t* id;
  const wchar_t* file_stem;  // filename stem before -YYYYMMDD
  const wchar_t* ext;        // including dot
  bool open_in_desknote;
};
constexpr NoteTemplateDef kNoteTemplates[] = {
    {L"blank", L"空白笔记", L".md", true},
    {L"word", L"文档", L".docx", false},
    {L"excel", L"表格", L".xlsx", false},
    {L"ppt", L"演示文稿", L".pptx", false},
    {L"markdown", L"Markdown文档", L".md", true},
    {L"text", L"纯文本", L".txt", true},
    {L"csv", L"数据表", L".csv", true},
    {L"rtf", L"富文本", L".rtf", true},
    {L"todo", L"待办清单", L".md", true},
    {L"journal", L"日记", L".md", true},
};

// Ids from the previous Markdown-only picker map onto the real formats.
std::wstring NormalizeTemplateId(const std::wstring& id) {
  if (id == L"table") return L"excel";
  if (id == L"reading" || id == L"project") return L"blank";
  return id;
}

uint32_t ZipCrc32(const std::string& data) {
  static uint32_t table[256];
  static bool ready = false;
  if (!ready) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      table[i] = c;
    }
    ready = true;
  }
  uint32_t crc = 0xFFFFFFFFu;
  for (unsigned char ch : data) {
    crc = table[(crc ^ ch) & 0xFF] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

void ZipAppend16(std::string* out, uint32_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}
void ZipAppend32(std::string* out, uint32_t v) {
  ZipAppend16(out, v & 0xFFFF);
  ZipAppend16(out, (v >> 16) & 0xFFFF);
}

// Minimal stored (uncompressed) zip: enough for OOXML parts, deterministic,
// no tar/PowerShell dependency. Entry names use forward slashes per OOXML.
std::string BuildStoredZip(
    const std::vector<std::pair<std::string, std::string>>& parts) {
  std::string out;
  std::string central;
  for (const auto& part : parts) {
    const uint32_t crc = ZipCrc32(part.second);
    const uint32_t size = static_cast<uint32_t>(part.second.size());
    const uint32_t offset = static_cast<uint32_t>(out.size());
    ZipAppend32(&out, 0x04034b50);  // local file header
    ZipAppend16(&out, 20);          // version needed
    ZipAppend16(&out, 0x0800);      // UTF-8 names
    ZipAppend16(&out, 0);           // stored
    ZipAppend16(&out, 0);           // time
    ZipAppend16(&out, 0x21);        // date 1980-01-01
    ZipAppend32(&out, crc);
    ZipAppend32(&out, size);
    ZipAppend32(&out, size);
    ZipAppend16(&out, static_cast<uint32_t>(part.first.size()));
    ZipAppend16(&out, 0);
    out += part.first;
    out += part.second;

    ZipAppend32(&central, 0x02014b50);  // central directory
    ZipAppend16(&central, 20);
    ZipAppend16(&central, 20);
    ZipAppend16(&central, 0x0800);
    ZipAppend16(&central, 0);
    ZipAppend16(&central, 0);
    ZipAppend16(&central, 0x21);
    ZipAppend32(&central, crc);
    ZipAppend32(&central, size);
    ZipAppend32(&central, size);
    ZipAppend16(&central, static_cast<uint32_t>(part.first.size()));
    ZipAppend16(&central, 0);  // extra
    ZipAppend16(&central, 0);  // comment
    ZipAppend16(&central, 0);  // disk
    ZipAppend16(&central, 0);  // internal attrs
    ZipAppend32(&central, 0);  // external attrs
    ZipAppend32(&central, offset);
    central += part.first;
  }
  const uint32_t central_offset = static_cast<uint32_t>(out.size());
  out += central;
  ZipAppend32(&out, 0x06054b50);  // end of central directory
  ZipAppend16(&out, 0);
  ZipAppend16(&out, 0);
  ZipAppend16(&out, static_cast<uint32_t>(parts.size()));
  ZipAppend16(&out, static_cast<uint32_t>(parts.size()));
  ZipAppend32(&out, static_cast<uint32_t>(central.size()));
  ZipAppend32(&out, central_offset);
  ZipAppend16(&out, 0);
  return out;
}

std::string RtfEscape(const std::wstring& text) {
  std::string out;
  for (wchar_t ch : text) {
    if (ch == L'\\' || ch == L'{' || ch == L'}') {
      out.push_back('\\');
      out.push_back(static_cast<char>(ch));
    } else if (ch >= 0x20 && ch < 0x7F) {
      out.push_back(static_cast<char>(ch));
    } else {
      // RTF \u takes a signed 16-bit value.
      const int v = static_cast<int16_t>(static_cast<uint16_t>(ch));
      out += "\\u" + std::to_string(v) + "?";
    }
  }
  return out;
}

// File bytes for one template. Examples are fictional placeholders.
std::string TemplateFileBytes(const std::wstring& id,
                              const std::wstring& date,
                              const std::wstring& weekday) {
  if (id == L"word") {
  const std::vector<std::pair<std::string, std::string>> parts = {
      {"[Content_Types].xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/><Override PartName="/word/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.styles+xml"/></Types>)XML"},
      {"_rels/.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>)XML"},
      {"word/document.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body><w:p><w:pPr><w:pStyle w:val="Title"/></w:pPr><w:r><w:t xml:space="preserve">文档标题</w:t></w:r></w:p><w:p><w:r><w:t xml:space="preserve">在这里写正文。可以先用一句话概括这篇文档要解决的问题。</w:t></w:r></w:p><w:p><w:pPr><w:pStyle w:val="Heading1"/></w:pPr><w:r><w:t xml:space="preserve">背景</w:t></w:r></w:p><w:p><w:r><w:t xml:space="preserve">补充背景信息与现状。</w:t></w:r></w:p><w:p><w:pPr><w:pStyle w:val="Heading1"/></w:pPr><w:r><w:t xml:space="preserve">要点</w:t></w:r></w:p><w:p><w:r><w:t xml:space="preserve">• 要点一</w:t></w:r></w:p><w:p><w:r><w:t xml:space="preserve">• 要点二</w:t></w:r></w:p><w:p><w:r><w:t xml:space="preserve">• 要点三</w:t></w:r></w:p><w:p><w:pPr><w:pStyle w:val="Heading1"/></w:pPr><w:r><w:t xml:space="preserve">结论</w:t></w:r></w:p><w:p><w:r><w:t xml:space="preserve">写下结论与下一步。</w:t></w:r></w:p><w:sectPr><w:pgSz w:w="11906" w:h="16838"/><w:pgMar w:top="1440" w:right="1440" w:bottom="1440" w:left="1440"/></w:sectPr></w:body></w:document>)XML"},
      {"word/styles.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:styles xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
<w:docDefaults><w:rPrDefault><w:rPr><w:rFonts w:ascii="Calibri" w:eastAsia="Microsoft YaHei" w:hAnsi="Calibri"/><w:sz w:val="22"/></w:rPr></w:rPrDefault></w:docDefaults>
<w:style w:type="paragraph" w:default="1" w:styleId="Normal"><w:name w:val="Normal"/></w:style>
<w:style w:type="paragraph" w:styleId="Title"><w:name w:val="Title"/><w:basedOn w:val="Normal"/><w:pPr><w:spacing w:after="240"/></w:pPr><w:rPr><w:b/><w:sz w:val="44"/><w:color w:val="22303E"/></w:rPr></w:style>
<w:style w:type="paragraph" w:styleId="Heading1"><w:name w:val="heading 1"/><w:basedOn w:val="Normal"/><w:pPr><w:keepNext/><w:spacing w:before="360" w:after="120"/></w:pPr><w:rPr><w:b/><w:sz w:val="32"/><w:color w:val="22303E"/></w:rPr></w:style>
</w:styles>)XML"},
  };
    return BuildStoredZip(parts);
  }
  if (id == L"excel") {
  const std::vector<std::pair<std::string, std::string>> parts = {
      {"[Content_Types].xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/></Types>)XML"},
      {"_rels/.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)XML"},
      {"xl/workbook.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="表格" sheetId="1" r:id="rId1"/></sheets></workbook>)XML"},
      {"xl/_rels/workbook.xml.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/></Relationships>)XML"},
      {"xl/worksheets/sheet1.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetViews><sheetView workbookViewId="0"/></sheetViews><sheetFormatPr defaultRowHeight="15"/><cols><col min="1" max="1" width="22" customWidth="1"/><col min="2" max="4" width="12" customWidth="1"/><col min="5" max="5" width="26" customWidth="1"/></cols><sheetData><row r="1"><c r="A1" t="inlineStr" s="1"><is><t>项目</t></is></c><c r="B1" t="inlineStr" s="1"><is><t>数量</t></is></c><c r="C1" t="inlineStr" s="1"><is><t>单价</t></is></c><c r="D1" t="inlineStr" s="1"><is><t>金额</t></is></c><c r="E1" t="inlineStr" s="1"><is><t>备注</t></is></c></row><row r="2"><c r="A2" t="inlineStr"><is><t>示例项目甲</t></is></c><c r="B2"><v>2</v></c><c r="C2"><v>10</v></c><c r="D2"><f>B2*C2</f></c><c r="E2" t="inlineStr"><is><t>可直接改</t></is></c></row><row r="3"><c r="A3" t="inlineStr"><is><t>示例项目乙</t></is></c><c r="B3"><v>1</v></c><c r="C3"><v>25</v></c><c r="D3"><f>B3*C3</f></c><c r="E3" t="inlineStr"><is><t></t></is></c></row><row r="4"><c r="A4" t="inlineStr"><is><t>示例项目丙</t></is></c><c r="B4"><v>3</v></c><c r="C4"><v>8</v></c><c r="D4"><f>B4*C4</f></c><c r="E4" t="inlineStr"><is><t></t></is></c></row><row r="5"><c r="A5" t="inlineStr"><is><t>合计</t></is></c><c r="B5" t="inlineStr"><is><t></t></is></c><c r="C5" t="inlineStr"><is><t></t></is></c><c r="D5"><f>SUM(D2:D4)</f></c><c r="E5" t="inlineStr"><is><t></t></is></c></row></sheetData></worksheet>)XML"},
      {"xl/styles.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><fonts count="2"><font><sz val="11"/><name val="Calibri"/></font><font><b/><sz val="11"/><color rgb="FFFFFFFF"/><name val="Calibri"/></font></fonts><fills count="3"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill><fill><patternFill patternType="solid"><fgColor rgb="FF4F7EC4"/></patternFill></fill></fills><borders count="1"><border/></borders><cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs><cellXfs count="2"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/><xf numFmtId="0" fontId="1" fillId="2" borderId="0" xfId="0" applyFont="1" applyFill="1"/></cellXfs></styleSheet>)XML"},
  };
    return BuildStoredZip(parts);
  }
  if (id == L"ppt") {
  const std::vector<std::pair<std::string, std::string>> parts = {
      {"[Content_Types].xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/ppt/presentation.xml" ContentType="application/vnd.openxmlformats-officedocument.presentationml.presentation.main+xml"/><Override PartName="/ppt/slides/slide1.xml" ContentType="application/vnd.openxmlformats-officedocument.presentationml.slide+xml"/><Override PartName="/ppt/slides/slide2.xml" ContentType="application/vnd.openxmlformats-officedocument.presentationml.slide+xml"/><Override PartName="/ppt/slideLayouts/slideLayout1.xml" ContentType="application/vnd.openxmlformats-officedocument.presentationml.slideLayout+xml"/><Override PartName="/ppt/slideMasters/slideMaster1.xml" ContentType="application/vnd.openxmlformats-officedocument.presentationml.slideMaster+xml"/><Override PartName="/ppt/theme/theme1.xml" ContentType="application/vnd.openxmlformats-officedocument.theme+xml"/></Types>)XML"},
      {"_rels/.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="ppt/presentation.xml"/></Relationships>)XML"},
      {"ppt/presentation.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<p:presentation xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"><p:sldMasterIdLst><p:sldMasterId id="2147483648" r:id="rId1"/></p:sldMasterIdLst><p:sldIdLst><p:sldId id="256" r:id="rId2"/><p:sldId id="257" r:id="rId3"/></p:sldIdLst><p:sldSz cx="12192000" cy="6858000" type="screen16x9"/><p:notesSz cx="6858000" cy="9144000"/></p:presentation>)XML"},
      {"ppt/_rels/presentation.xml.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideMaster" Target="slideMasters/slideMaster1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide" Target="slides/slide1.xml"/><Relationship Id="rId3" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide" Target="slides/slide2.xml"/></Relationships>)XML"},
      {"ppt/slides/slide1.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<p:sld xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"><p:cSld><p:spTree><p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr><a:xfrm><a:off x="0" y="0"/><a:ext cx="0" cy="0"/><a:chOff x="0" y="0"/><a:chExt cx="0" cy="0"/></a:xfrm></p:grpSpPr><p:sp><p:nvSpPr><p:cNvPr id="2" name="Title"/><p:cNvSpPr txBox="1"/><p:nvPr/></p:nvSpPr><p:spPr><a:xfrm><a:off x="838200" y="1828800"/><a:ext cx="10515600" cy="1371600"/></a:xfrm><a:prstGeom prst="rect"><a:avLst/></a:prstGeom></p:spPr><p:txBody><a:bodyPr wrap="square"><a:normAutofit/></a:bodyPr><a:lstStyle/><a:p><a:r><a:rPr lang="zh-CN" sz="4400" b="1"><a:solidFill><a:srgbClr val="22303E"/></a:solidFill><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/></a:rPr><a:t>演示标题</a:t></a:r></a:p></p:txBody></p:sp><p:sp><p:nvSpPr><p:cNvPr id="3" name="Subtitle"/><p:cNvSpPr txBox="1"/><p:nvPr/></p:nvSpPr><p:spPr><a:xfrm><a:off x="838200" y="3200400"/><a:ext cx="10515600" cy="914400"/></a:xfrm><a:prstGeom prst="rect"><a:avLst/></a:prstGeom></p:spPr><p:txBody><a:bodyPr wrap="square"><a:normAutofit/></a:bodyPr><a:lstStyle/><a:p><a:r><a:rPr lang="zh-CN" sz="2000"><a:solidFill><a:srgbClr val="5C7185"/></a:solidFill><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/></a:rPr><a:t>副标题 · 示例内容，可直接修改</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld><p:clrMapOvr><a:masterClrMapping/></p:clrMapOvr></p:sld>)XML"},
      {"ppt/slides/slide2.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<p:sld xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"><p:cSld><p:spTree><p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr><a:xfrm><a:off x="0" y="0"/><a:ext cx="0" cy="0"/><a:chOff x="0" y="0"/><a:chExt cx="0" cy="0"/></a:xfrm></p:grpSpPr><p:sp><p:nvSpPr><p:cNvPr id="2" name="Title"/><p:cNvSpPr txBox="1"/><p:nvPr/></p:nvSpPr><p:spPr><a:xfrm><a:off x="838200" y="685800"/><a:ext cx="10515600" cy="914400"/></a:xfrm><a:prstGeom prst="rect"><a:avLst/></a:prstGeom></p:spPr><p:txBody><a:bodyPr wrap="square"><a:normAutofit/></a:bodyPr><a:lstStyle/><a:p><a:r><a:rPr lang="zh-CN" sz="3200" b="1"><a:solidFill><a:srgbClr val="22303E"/></a:solidFill><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/></a:rPr><a:t>这一页讲什么</a:t></a:r></a:p></p:txBody></p:sp><p:sp><p:nvSpPr><p:cNvPr id="3" name="Body"/><p:cNvSpPr txBox="1"/><p:nvPr/></p:nvSpPr><p:spPr><a:xfrm><a:off x="838200" y="1828800"/><a:ext cx="10515600" cy="3657600"/></a:xfrm><a:prstGeom prst="rect"><a:avLst/></a:prstGeom></p:spPr><p:txBody><a:bodyPr wrap="square"><a:normAutofit/></a:bodyPr><a:lstStyle/><a:p><a:r><a:rPr lang="zh-CN" sz="2000"><a:solidFill><a:srgbClr val="22303E"/></a:solidFill><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/></a:rPr><a:t>• 要点一</a:t></a:r></a:p><a:p><a:r><a:rPr lang="zh-CN" sz="2000"><a:solidFill><a:srgbClr val="22303E"/></a:solidFill><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/></a:rPr><a:t>• 要点二</a:t></a:r></a:p><a:p><a:r><a:rPr lang="zh-CN" sz="2000"><a:solidFill><a:srgbClr val="22303E"/></a:solidFill><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/></a:rPr><a:t>• 要点三</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld><p:clrMapOvr><a:masterClrMapping/></p:clrMapOvr></p:sld>)XML"},
      {"ppt/slides/_rels/slide1.xml.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideLayout" Target="../slideLayouts/slideLayout1.xml"/></Relationships>)XML"},
      {"ppt/slides/_rels/slide2.xml.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideLayout" Target="../slideLayouts/slideLayout1.xml"/></Relationships>)XML"},
      {"ppt/slideLayouts/slideLayout1.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<p:sldLayout xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main" type="blank" preserve="1"><p:cSld name="Blank"><p:spTree><p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr><a:xfrm><a:off x="0" y="0"/><a:ext cx="0" cy="0"/><a:chOff x="0" y="0"/><a:chExt cx="0" cy="0"/></a:xfrm></p:grpSpPr></p:spTree></p:cSld><p:clrMapOvr><a:masterClrMapping/></p:clrMapOvr></p:sldLayout>)XML"},
      {"ppt/slideLayouts/_rels/slideLayout1.xml.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideMaster" Target="../slideMasters/slideMaster1.xml"/></Relationships>)XML"},
      {"ppt/slideMasters/slideMaster1.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<p:sldMaster xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"><p:cSld><p:spTree><p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr><a:xfrm><a:off x="0" y="0"/><a:ext cx="0" cy="0"/><a:chOff x="0" y="0"/><a:chExt cx="0" cy="0"/></a:xfrm></p:grpSpPr></p:spTree></p:cSld><p:clrMap bg1="lt1" tx1="dk1" bg2="lt2" tx2="dk2" accent1="accent1" accent2="accent2" accent3="accent3" accent4="accent4" accent5="accent5" accent6="accent6" hlink="hlink" folHlink="folHlink"/><p:sldLayoutIdLst><p:sldLayoutId id="2147483649" r:id="rId1"/></p:sldLayoutIdLst><p:txStyles><p:titleStyle/><p:bodyStyle/><p:otherStyle/></p:txStyles></p:sldMaster>)XML"},
      {"ppt/slideMasters/_rels/slideMaster1.xml.rels", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideLayout" Target="../slideLayouts/slideLayout1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/theme" Target="../theme/theme1.xml"/></Relationships>)XML"},
      {"ppt/theme/theme1.xml", R"XML(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<a:theme xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" name="DeskNote"><a:themeElements><a:clrScheme name="DeskNote"><a:dk1><a:sysClr val="windowText" lastClr="22303E"/></a:dk1><a:lt1><a:sysClr val="window" lastClr="FFFFFF"/></a:lt1><a:dk2><a:srgbClr val="5C7185"/></a:dk2><a:lt2><a:srgbClr val="F3F6F8"/></a:lt2><a:accent1><a:srgbClr val="4F7EC4"/></a:accent1><a:accent2><a:srgbClr val="7AA2F7"/></a:accent2><a:accent3><a:srgbClr val="8494A3"/></a:accent3><a:accent4><a:srgbClr val="A9C3E8"/></a:accent4><a:accent5><a:srgbClr val="3D68AC"/></a:accent5><a:accent6><a:srgbClr val="DCE3E9"/></a:accent6><a:hlink><a:srgbClr val="4F7EC4"/></a:hlink><a:folHlink><a:srgbClr val="3D68AC"/></a:folHlink></a:clrScheme><a:fontScheme name="DeskNote"><a:majorFont><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/><a:cs typeface=""/></a:majorFont><a:minorFont><a:latin typeface="Microsoft YaHei"/><a:ea typeface="Microsoft YaHei"/><a:cs typeface=""/></a:minorFont></a:fontScheme><a:fmtScheme name="DeskNote"><a:fillStyleLst><a:solidFill><a:schemeClr val="phClr"/></a:solidFill><a:solidFill><a:schemeClr val="phClr"/></a:solidFill><a:solidFill><a:schemeClr val="phClr"/></a:solidFill></a:fillStyleLst><a:lnStyleLst><a:ln w="9525"><a:solidFill><a:schemeClr val="phClr"/></a:solidFill></a:ln><a:ln w="9525"><a:solidFill><a:schemeClr val="phClr"/></a:solidFill></a:ln><a:ln w="9525"><a:solidFill><a:schemeClr val="phClr"/></a:solidFill></a:ln></a:lnStyleLst><a:effectStyleLst><a:effectStyle><a:effectLst/></a:effectStyle><a:effectStyle><a:effectLst/></a:effectStyle><a:effectStyle><a:effectLst/></a:effectStyle></a:effectStyleLst><a:bgFillStyleLst><a:solidFill><a:schemeClr val="phClr"/></a:solidFill><a:solidFill><a:schemeClr val="phClr"/></a:solidFill><a:solidFill><a:schemeClr val="phClr"/></a:solidFill></a:bgFillStyleLst></a:fmtScheme></a:themeElements></a:theme>)XML"},
  };
    return BuildStoredZip(parts);
  }
  if (id == L"text") {
    return NarrowUtf8(L"标题\n\n在这里写纯文本。\n日期：" + date + L"\n");
  }
  if (id == L"csv") {
    // UTF-8 BOM so Excel/WPS detect the encoding; DeskNote strips it.
    return std::string("\xEF\xBB\xBF") +
           NarrowUtf8(L"项目,数量,单价,金额,备注\n"
                      L"示例项目甲,2,10,20,可直接改\n"
                      L"示例项目乙,1,25,25,\n"
                      L"示例项目丙,3,8,24,\n");
  }
  if (id == L"rtf") {
    // All non-ASCII goes through \uNNNN (RtfEscape), so ansicpg only
    // governs the single-byte '?' fallback — but declare the real ACP
    // instead of hard-coded 936 so the header is truthful on
    // non-Chinese systems (AUDIT5 part2 B7). \uc1 states the fallback
    // length explicitly rather than relying on the reader default.
    std::string out = "{\\rtf1\\ansi\\ansicpg" +
                      std::to_string(GetACP()) +
                      "\\deff0\\uc1"
                      "{\\fonttbl{\\f0 Microsoft YaHei;}}"
                      "\\f0\\fs22\n";
    out += "\\b\\fs36 " + RtfEscape(L"富文本标题") + "\\b0\\fs22\\par\n";
    out += RtfEscape(L"在这里写正文，可用工具栏加粗、改字号。") + "\\par\n";
    out += RtfEscape(L"日期：" + date) + "\\par\n}";
    return out;
  }
  if (id == L"markdown") {
    return NarrowUtf8(
        L"# Markdown 文档\n\n"
        L"正文段落，支持 **粗体**、*斜体*、`代码` 与 "
        L"[链接](https://example.com)。\n\n"
        L"## 列表\n\n- 第一项\n- 第二项\n\n"
        L"## 代码\n\n```\n示例代码写在这里\n```\n\n"
        L"> 引用写在这里。\n");
  }
  if (id == L"todo") {
    return NarrowUtf8(L"# 待办清单 · " + date +
                      L"\n\n## 今天\n\n- [ ] 第一件事\n- [ ] 第二件事\n"
                      L"- [x] 已完成示例\n\n## 稍后\n\n"
                      L"- [ ] 不紧急但要记下的事\n");
  }
  if (id == L"journal") {
    return NarrowUtf8(L"# " + date + L" " + weekday +
                      L"\n\n## 今天发生了什么\n\n\n## 想法\n\n\n"
                      L"## 明天\n\n- [ ] \n");
  }
  return NarrowUtf8(L"# \n\n");  // blank
}

bool IsOfficeDocPath(const std::wstring& path) {
  const std::wstring sfx = LowerSuffix(path);
  return sfx == L".docx" || sfx == L".xlsx" || sfx == L".pptx";
}
}  // namespace

std::wstring NotesWindow::PickNewNoteTemplate() {
  const std::wstring html =
      MistFindAssetHtml(L"dialogs\\desknote_templates.html");
  if (html.empty()) {
    // Asset not copied next to the exe yet (CMake copy entry pending):
    // never block creating a note — fall back to the old blank behaviour.
    LogLineA("[notes] desknote_templates.html missing; blank template");
    return L"blank";
  }
  std::wstring picked;
  MistWebDialog dlg;
  dlg.owner = hwnd_;
  dlg.frameless = true;
  dlg.user_data_subdir = L"webview2-mist-desknote-templates";
  dlg.html_path = html;
  const std::wstring last = NormalizeTemplateId(last_template_id_);
  std::wstring recent_json = L"[";
  bool first_recent = true;
  for (const auto& id : template_recent_) {
    if (!first_recent) recent_json += L",";
    first_recent = false;
    recent_json += L"\"" + MistJsonEscape(NormalizeTemplateId(id)) + L"\"";
  }
  recent_json += L"]";
  dlg.build_state = [last, recent_json]() -> std::wstring {
    return L"{\"type\":\"state\",\"last_template\":\"" +
           MistJsonEscape(last) + L"\",\"recent\":" + recent_json + L"}";
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    if (MistJsonStringField(json, L"type") != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"cancel") {
      return true;  // picked stays empty = create nothing
    }
    if (id == L"pick") {
      picked = MistJsonStringField(json, L"template");
      return true;
    }
    return false;
  };
  MistWebDialogRun(&dlg, L"新建", 820, 600);
  bool known = false;
  for (const auto& t : kNoteTemplates) {
    if (picked == t.id) {
      known = true;
      break;
    }
  }
  return known ? picked : std::wstring();
}

bool NotesWindow::NewTabFromTemplate(const std::wstring& template_id) {
  const NoteTemplateDef* def = nullptr;
  for (const auto& t : kNoteTemplates) {
    if (template_id == t.id) {
      def = &t;
      break;
    }
  }
  if (!def) {
    return false;
  }
  if (!FlushDirtyBeforeLeave()) {
    return false;
  }
  // Blank notes reuse an existing empty draft instead of piling up files.
  if (template_id == L"blank") {
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      std::string raw;
      if (!IsOnlineNotePath(tab_paths_[i]) &&
          ReadBinaryFile(tab_paths_[i], &raw) &&
          LooksLikeEmptyMarkdownSeed(WidenUtf8(raw))) {
        SwitchToTab(static_cast<int>(i), false);
        last_template_id_ = template_id;
        PersistViewSettings();
        return true;
      }
    }
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t date_buf[32];
  swprintf_s(date_buf, L"%04d%02d%02d", st.wYear, st.wMonth, st.wDay);
  wchar_t date_cn[32];
  swprintf_s(date_cn, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
  static const wchar_t* kWeekday[] = {L"星期日", L"星期一", L"星期二",
                                      L"星期三", L"星期四", L"星期五",
                                      L"星期六"};
  const std::wstring dir = NotesLibraryDir(true);
  CreateDirectoryW(dir.c_str(), nullptr);
  // Filename = 模板名-日期; collisions get -2, -3, … and never overwrite.
  std::wstring path;
  for (int n = 1; n < 1000; ++n) {
    std::wstring name = std::wstring(def->file_stem) + L"-" + date_buf;
    if (n > 1) {
      name += L"-" + std::to_wstring(n);
    }
    name += def->ext;
    path = JoinPath(dir, name);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      break;
    }
    path.clear();
  }
  if (path.empty()) {
    MistAlert(hwnd_, L"新建笔记", L"同名文件过多，无法新建。",
              MistMsgTone::Warn);
    return false;
  }
  const std::string bytes =
      TemplateFileBytes(template_id, date_cn, kWeekday[st.wDayOfWeek % 7]);
  // CREATE_NEW semantics via AtomicWrite to a verified-absent path; check
  // the write so a failure never opens a phantom tab (audit #26).
  if (!AtomicWriteUtf8File(path, bytes, false)) {
    MistAlert(hwnd_, L"新建笔记",
              L"无法在笔记库创建文件，请检查目录权限或磁盘空间。",
              MistMsgTone::Danger);
    return false;
  }
  last_template_id_ = template_id;
  template_recent_.erase(
      std::remove(template_recent_.begin(), template_recent_.end(),
                  template_id),
      template_recent_.end());
  template_recent_.insert(template_recent_.begin(), template_id);
  if (template_recent_.size() > 4) {
    template_recent_.resize(4);
  }
  PersistViewSettings();
  InvalidateNotesFileCache();
  if (!def->open_in_desknote) {
    // Office formats: DeskNote cannot edit them, so hand off to the system
    // association and highlight the new file in the rail (文案 in picker).
    if (sidebar_visible_) {
      RebuildSidebar();
      HighlightSidebarPath(path);
    }
    const HINSTANCE rc = ShellExecuteW(hwnd_, L"open", path.c_str(), nullptr,
                                       nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(rc) <= 32) {
      MistAlert(hwnd_, L"新建",
                (L"文件已创建，但没有找到能打开它的程序：\n" + path).c_str(),
                MistMsgTone::Warn);
    } else if (status_) {
      SetWindowTextW(status_,
                     (L"已创建 " + FileBaseName(path) +
                      L"，已用系统关联程序打开")
                         .c_str());
    }
    return true;
  }
  EvictOneTabForLimit();
  tab_paths_.push_back(path);
  EnsureTabStates();
  tab_states_.back() = TabState{};
  tab_states_.back().wrap = word_wrap_;
  tab_states_.back().wysiwyg = PathIsMarkdownFile(path);
  RebuildTabControl();
  SwitchToTab(static_cast<int>(tab_paths_.size()) - 1, false);
  SyncCurrentTabTitleHint();
  if (sidebar_visible_) {
    RebuildSidebar();
  }
  return true;
}

void NotesWindow::NewTab() {
  // Every local new-note entry (menu / Ctrl+N / Ctrl+T / tab + / sidebar +)
  // goes through the template picker; cancel creates no file at all.
  const std::wstring picked = PickNewNoteTemplate();
  if (picked.empty()) {
    return;
  }
  NewTabFromTemplate(picked);
}

bool NotesWindow::IsLockedAccountsTab(int index) const {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size())) {
    return false;
  }
  return IsVaultAccountsNotePath(tab_paths_[static_cast<size_t>(index)]);
}

void NotesWindow::NotifyAccountsTabLocked() {
  if (status_) {
    SetWindowTextW(status_, L"账号库为固定页签，不可关闭、删除或解锁");
  }
}

void NotesWindow::NotifyTabDeleteLocked() {
  if (status_) {
    SetWindowTextW(status_, L"页签已锁定，请先解锁再删除");
  }
}

void NotesWindow::CloseTabOnly() {
  if (IsLockedAccountsTab(tab_index_)) {
    NotifyAccountsTabLocked();
    return;
  }
  // Silent autosave (Notepad++ / Fences-class: closing a tab does not discard).
  // 仅当有未保存改动时才写盘，保存失败时弹窗挽留，避免静默销毁未保存正文。
  if (!path_.empty() && !FlushDirtyBeforeLeave()) {
    return;
  }
  const std::wstring closing_path = path_;
  EnsureTabStates();
  if (tab_paths_.size() <= 1) {
    // 关掉最后一个页签：新草稿替换，原文件仍在库里（Notepad++ new 1）。
    if (SeedBlankDraftTab()) {
      ActivateSeededBlankDraft(L"");  // keep old file row; only add 未命名
    }
    ReleaseFolderMappingIfUnused(closing_path);
    return;
  }
  tab_paths_.erase(tab_paths_.begin() + tab_index_);
  if (tab_index_ < static_cast<int>(tab_states_.size())) {
    tab_states_.erase(tab_states_.begin() + tab_index_);
  }
  if (tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
  }
  // File stays on disk — only reload editor + chips (no full tree rescan).
  SyncTabsAndSidebar(true, false);
  ReleaseFolderMappingIfUnused(closing_path);
}

// Release the https://note.assets/ folder mapping once no remaining tab lives in
// `closed_path`'s folder.
//
// Why: the mapping is what keeps WebView2 holding read access to the folder, so
// a closed note stayed locked (rename/delete in Explorer failed) until DeskNote
// exited. Only unmapping when nothing else needs the folder keeps images in the
// other open notes working.
void NotesWindow::ReleaseFolderMappingIfUnused(
    const std::wstring& closed_path) {
  if (closed_path.empty()) {
    return;
  }
  const size_t slash = closed_path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return;
  }
  const std::wstring closed_dir = NormalizePathKey(closed_path.substr(0, slash));
  if (closed_dir.empty()) {
    return;
  }
  for (const auto& other : tab_paths_) {
    if (other.empty() || IsOnlineNotePath(other)) {
      continue;
    }
    const size_t s = other.find_last_of(L"\\/");
    if (s == std::wstring::npos) {
      continue;
    }
    if (_wcsicmp(NormalizePathKey(other.substr(0, s)).c_str(),
                 closed_dir.c_str()) == 0) {
      return;  // another tab still renders images from this folder
    }
  }
  // 仅当当前 WebView 映射的正是已关闭目录时才解除映射，避免把刚切过去的新标签
  // 的 https://note.assets/ 映射误清掉导致新标签图片全 404。
  const std::wstring active_mapped = NormalizePathKey(web_.AssetBaseDir());
  if (active_mapped.empty() ||
      _wcsicmp(active_mapped.c_str(), closed_dir.c_str()) != 0) {
    return;
  }
  web_.ClearAssetBaseDir();
}

void NotesWindow::CloseTabOnlyAt(int index) {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size())) {
    return;
  }
  if (IsLockedAccountsTab(index)) {
    NotifyAccountsTabLocked();
    return;
  }
  if (index == tab_index_) {
    CloseTabOnly();
    return;
  }
  // Closing a background tab must not switch into it first: the old path ran
  // SwitchToTab(index) (full editor Load + WYSIWYG ensure) and then
  // CloseTabOnly -> SwitchToTab(neighbour) (another full Load) plus a full
  // library-rail push, per tab. Rapidly closing many tabs therefore froze
  // the window and left the rail unpainted. Background tabs were saved when
  // last switched away from, so erasing the entry is enough.
  EnsureTabStates();
  const std::wstring closing_path = tab_paths_[static_cast<size_t>(index)];
  tab_paths_.erase(tab_paths_.begin() + index);
  if (index < static_cast<int>(tab_states_.size())) {
    tab_states_.erase(tab_states_.begin() + index);
  }
  if (index < tab_index_) {
    --tab_index_;
  }
  tab_chips_dirty_ = true;
  RebuildTabControl();
  SchedulePersistTabs();
  ScheduleLibraryRailPush();
  ReleaseFolderMappingIfUnused(closing_path);
}

void NotesWindow::EvictOneTabForLimit() {
  constexpr size_t kMaxTabs = 12;
  EnsureTabStates();
  while (tab_paths_.size() >= kMaxTabs) {
    int victim = -1;
    // 1. 优先关闭最靠前的「非当前、未置顶、非锁定账号库」页签。
    for (int i = 0; i < static_cast<int>(tab_paths_.size()); ++i) {
      if (i != tab_index_ && !IsLockedAccountsTab(i) &&
          !PathIsPinned(tab_paths_[static_cast<size_t>(i)])) {
        victim = i;
        break;
      }
    }
    // 2. 若其余均为置顶页签，则关闭最靠前的「非当前且非锁定」页签。
    if (victim < 0) {
      for (int i = 0; i < static_cast<int>(tab_paths_.size()); ++i) {
        if (i != tab_index_ && !IsLockedAccountsTab(i)) {
          victim = i;
          break;
        }
      }
    }
    if (victim < 0) {
      victim = 0;
    }
    const size_t idx = static_cast<size_t>(victim);
    tab_paths_.erase(tab_paths_.begin() + static_cast<ptrdiff_t>(idx));
    if (idx < tab_states_.size()) {
      tab_states_.erase(tab_states_.begin() + static_cast<ptrdiff_t>(idx));
    }
    if (victim < tab_index_) {
      --tab_index_;
    } else if (victim == tab_index_) {
      tab_index_ = -1;
    }
  }
}

void NotesWindow::DeleteAndCloseTabAt(int index, bool ask_confirm) {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size())) {
    return;
  }
  if (IsLockedAccountsTab(index)) {
    NotifyAccountsTabLocked();
    return;
  }
  EnsureTabStates();
  const bool deleting_current = (index == tab_index_);
  const std::wstring path = tab_paths_[static_cast<size_t>(index)];
  if (IsOnlineNotePath(path)) {
    DeleteOnlineNote(OnlineNoteIdFromPath(path), NoteDisplayName(path, false));
    return;
  }
  if (PathIsLocked(path)) {
    NotifyTabDeleteLocked();
    return;
  }
  const size_t slash = path.find_last_of(L"\\/");
  const std::wstring name =
      slash == std::wstring::npos ? path : path.substr(slash + 1);
  if (ask_confirm) {
    std::wstring msg = L"确定删除「" + name + L"」？\n将移入回收站。";
    // This note is bound to a cloud copy that survives the local delete (the
    // rail keeps showing it as an online row). Say so, or the user reasonably
    // expects a cloud delete as well.
    if (PathIsCloudSynced(path)) {
      msg += L"\n\n注意：该笔记已云同步，云端副本会保留（可在「在线笔记」中删除）。";
    }
    if (!MistConfirm(hwnd_, L"删除", msg.c_str(), MistMsgTone::Danger)) {
      return;
    }
  }
  if (!path.empty() &&
      GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
    if (!RecyclePathQuiet(hwnd_, path)) {
      MistAlert(hwnd_, L"删除", L"无法删除。", MistMsgTone::Warn);
      return;
    }
  }
  for (size_t i = 0; i < pinned_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(pinned_paths_[i]).c_str(),
                 NormalizePathKey(path).c_str()) == 0) {
      pinned_paths_.erase(pinned_paths_.begin() +
                          static_cast<ptrdiff_t>(i));
      break;
    }
  }
  for (size_t i = 0; i < locked_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(locked_paths_[i]).c_str(),
                 NormalizePathKey(path).c_str()) == 0) {
      locked_paths_.erase(locked_paths_.begin() +
                          static_cast<ptrdiff_t>(i));
      break;
    }
  }
  // Deleting the local file must not orphan its cloud copy. The link is left
  // exactly as-is on purpose: the rail treats a missing bound file as a pure
  // online row (see linked_ids / path_exists in PushLibraryRailState), so the
  // note stays reachable and can still be「转本地」again. Clearing the path
  // here would instead hide it, because empty paths are filtered out.
  // 删文件即丢弃未保存改动，不再走保存确认。
  if (deleting_current) {
    dirty_ = false;
  }
  tab_paths_.erase(tab_paths_.begin() + index);
  if (index < static_cast<int>(tab_states_.size())) {
    tab_states_.erase(tab_states_.begin() + index);
  }
  if (tab_index_ > index) {
    --tab_index_;
  } else if (tab_index_ == index &&
             tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
  }
  if (tab_paths_.empty()) {
    // Last tab deleted with the file — seed blank draft; swap one tree row
    // without Load + HealUntitledDraftsOnDisk full walk.
    if (SeedBlankDraftTab()) {
      ActivateSeededBlankDraft(path);
    }
    ReleaseFolderMappingIfUnused(path);
    return;
  }
  if (deleting_current) {
    if (tab_index_ < 0) {
      tab_index_ = 0;
    }
    SidebarRemovePaths({path});
    SyncTabsAndSidebar(true, false);
    ReleaseFolderMappingIfUnused(path);
    return;
  }
    // Other tab deleted — keep the live editor; drop one tree row + chips.
  if (tab_index_ < 0) {
    tab_index_ = 0;
  }
  SidebarRemovePaths({path});
  tab_chips_dirty_ = true;
  RebuildTabControl();
  SchedulePersistTabs();
  ReleaseFolderMappingIfUnused(path);
}

void NotesWindow::CloseTab() {
  // Ctrl+W closes the tab only (help has always said so); the file stays.
  // Deleting is DeleteCurrentTabFile / tab & rail context menus, confirmed.
  CloseTabOnly();
}

void NotesWindow::DeleteCurrentTabFile() {
  DeleteAndCloseTabAt(tab_index_, true);
}

void NotesWindow::AdoptPath(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  const std::wstring norm = NormalizePathKey(path);
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), norm.c_str()) == 0) {
      SwitchToTab(static_cast<int>(i), true);
      return;
    }
  }
  Save();
  if (tab_paths_.empty()) {
    tab_paths_.push_back(norm);
  } else if (tab_index_ >= 0 &&
             tab_index_ < static_cast<int>(tab_paths_.size())) {
    tab_paths_[static_cast<size_t>(tab_index_)] = norm;
  } else {
    tab_paths_.push_back(norm);
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
  }
  path_ = norm;
  RebuildTabControl();
  Load();
  RefreshTitle();
  PersistTabs();
}

bool NotesWindow::IsOpen() const {
  return hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
}

void NotesWindow::ReloadFromDisk() {
  if (path_.empty()) {
    return;
  }
  if (GetFileAttributesW(path_.c_str()) == INVALID_FILE_ATTRIBUTES) {
    MistAlert(hwnd_, L"重新加载", L"文件不存在或无法访问。", MistMsgTone::Warn);
    return;
  }
  if (dirty_) {
    if (!MistConfirm(hwnd_, L"重新加载",
                     L"当前有未保存的修改。重新加载将丢弃这些修改，继续？",
                     MistMsgTone::Warn)) {
      return;
    }
  }
  Load();
  if (wysiwyg_ && PathLooksMarkdown() && !toast_) {
    // The visible editor is Toast; re-push the reloaded document so F5 shows
    // the disk copy and a later Save cannot pull the pre-reload body back out
    // of the WebView cache.
    EnsureMarkdownEditor(true);
  }
  RefreshTitle();
  if (preview_) {
    UpdatePreview();
  }
  if (outline_) {
    RebuildOutline();
  }
  UpdateStatusBar();
}

void NotesWindow::PromptGotoLine() {
  if (!edit_) {
    return;
  }
  EnsureSourceEditForFormat();
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    // Markdown line numbers live in the page's source view; switch to it
    // first so the prompt reflects the real document.
    SetMarkdownSourceView(true);
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  int cur = 1;
  if (MarkdownSourceActive()) {
    const int l = SourceViewCurrentLine();
    cur = (l < 0 ? 0 : l) + 1;
  } else {
    cur = static_cast<int>(
              SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin)) +
          1;
  }
  const int total =
      MarkdownSourceActive()
          ? [&] {
              const std::wstring n = web_.SourceFind(
                  L"{\"line_count\":true}", 200);
              const size_t p = n.find(L"\"count\":");
              return p == std::wstring::npos ? 1
                                             : (std::max)(1, _wtoi(n.c_str() + p + 8));
            }()
          : static_cast<int>(SendMessageW(edit_, EM_GETLINECOUNT, 0, 0));
  wchar_t hint[64];
  swprintf_s(hint, L"行号（1–%d）：", (std::max)(1, total));
  wchar_t initial[16];
  swprintf_s(initial, L"%d", (std::max)(1, cur));
  const std::wstring typed = PromptText(hwnd_, L"转到行", hint, initial);
  if (typed.empty()) {
    return;
  }
  int line = _wtoi(typed.c_str());
  if (line < 1) {
    line = 1;
  }
  if (total > 0 && line > total) {
    line = total;
  }
  GotoLine(line - 1);
}

void NotesWindow::RefreshTabDiskBaseline(const std::wstring& path) {
  if (path.empty() || IsOnlineNotePath(path)) {
    return;
  }
  const std::wstring key = NormalizePathKey(path);
  bool valid = false;
  unsigned long long size = 0;
  unsigned long long mtime = 0;
  unsigned long long hash = 0;
  // Cap the hashed read: a note file beyond this is not batch-rewritten by
  // replace-all anyway (it is skipped for lack of a baseline, and reported).
  constexpr unsigned long long kBaselineMaxBytes = 32ull * 1024 * 1024;
  if (PathIsReplaceableNoteFile(path)) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
        !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      size = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) |
             fad.nFileSizeLow;
      mtime =
          (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime)
           << 32) |
          fad.ftLastWriteTime.dwLowDateTime;
      std::string bytes;
      if (size <= kBaselineMaxBytes && ReadFileBytesStrict(path, &bytes) &&
          bytes.size() == size) {
        hash = HashFileBytes(bytes);
        valid = true;
      }
    }
  }
  const size_t n = (std::min)(tab_paths_.size(), tab_states_.size());
  for (size_t i = 0; i < n; ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), key.c_str()) != 0) {
      continue;
    }
    TabState& st = tab_states_[i];
    st.disk_baseline_tab_path = tab_paths_[i];
    st.disk_baseline_path_key = key;
    st.disk_baseline_size = size;
    st.disk_baseline_mtime = mtime;
    st.disk_baseline_hash = hash;
    st.disk_baseline_valid = valid;
    st.disk_baseline_attempted = true;
  }
}

void NotesWindow::RememberDiskFingerprint(const std::wstring& path) {
  disk_fp_valid_ = false;
  disk_fp_path_ = path;
  if (path.empty() || IsOnlineNotePath(path)) {
    return;
  }
  // Our own load/save just made disk and editor agree: re-baseline the tab
  // so cross-tab replace-all does not mistake our write for an external edit.
  RefreshTabDiskBaseline(path);
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
      (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    return;
  }
  disk_fp_size_ = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) |
                  fad.nFileSizeLow;
  disk_fp_mtime_ =
      (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime)
       << 32) |
      fad.ftLastWriteTime.dwLowDateTime;
  disk_fp_valid_ = true;
}

bool NotesWindow::DiskUnchangedSinceLoad(const std::wstring& path) const {
  if (!disk_fp_valid_ ||
      _wcsicmp(NormalizePathKey(disk_fp_path_).c_str(),
               NormalizePathKey(path).c_str()) != 0) {
    return true;  // no baseline (new file / other tab): nothing to compare
  }
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    return false;  // deleted/renamed externally
  }
  const unsigned long long size =
      (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) |
      fad.nFileSizeLow;
  const unsigned long long mtime =
      (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime)
       << 32) |
      fad.ftLastWriteTime.dwLowDateTime;
  return size == disk_fp_size_ && mtime == disk_fp_mtime_;
}

namespace {
// Throttled local version snapshot (audit #4): before an autosave/manual
// save overwrites a note, keep the previous on-disk body under
// <data>\note_snapshots\<stem>-<yyyymmdd-hhmmss>.md, at most one per note
// per 10 minutes and only for library .md files. Recovery is manual
// (open the snapshot file); nothing here ever overwrites the note itself.
void MaybeSnapshotNote(const std::wstring& path) {
  static std::map<std::wstring, ULONGLONG> s_last;
  if (path.empty() || IsOnlineNotePath(path) || IsHostsPath(path)) {
    return;
  }
  const std::wstring key = path;
  const ULONGLONG now = GetTickCount64();
  auto it = s_last.find(key);
  if (it != s_last.end() && now - it->second < 10ull * 60ull * 1000ull) {
    return;
  }
  std::string raw;
  if (!ReadBinaryFile(path, &raw) || raw.empty() ||
      raw.size() > 4u * 1024u * 1024u) {
    return;
  }
  s_last[key] = now;
  const std::wstring dir = JoinPath(NativeDataDir(), L"note_snapshots");
  CreateDirectoryW(dir.c_str(), nullptr);
  std::wstring stem = FileBaseName(path);
  const size_t dot = stem.find_last_of(L'.');
  if (dot != std::wstring::npos) {
    stem.resize(dot);
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t name[320];
  swprintf_s(name, L"%s-%04d%02d%02d-%02d%02d%02d.md", stem.c_str(), st.wYear,
             st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  AtomicWriteUtf8File(JoinPath(dir, name), raw, false);
}
}  // namespace

void NotesWindow::Load() {
  if (!edit_) {
    return;
  }
  // A pending SaveAsync callback belongs to the previous document.
  ++save_async_gen_;
  bookmarks_.clear();
  // A deferred search-hit jump belongs to the outgoing document; callers that
  // want a jump in the incoming tab record it after loading (OpenPaths →
  // SwitchToTab → Load returns first).
  pending_goto_line_ = -1;
  loading_ = true;
  dirty_ = false;
  lossy_decode_ = false;
  // 上一页签的独立标题框文本属于旧文档。若新文档是「无 # 标题」的纯正文
  // 文件，ApplyNativeTitleFromMarkdown 会看到非空标题框而提前返回，导致
  // 旧标题被当成本文档标题，进而进入 title_hint / 重命名文件名 / 保存时
  // 拼成 "# 旧标题"。切换文档时先清空，再按新文档重新解析。
  if (title_edit_) {
    SetNativeTitleText(L"");
  }
  // 全文统计缓存按文档失效：否则切到长度/哈希相同的另一篇（尤其是两个
  // 空草稿）后会一直显示上一篇的字数。
  status_full_text_dirty_ = true;
  status_stats_hash_ = 0;
  status_stats_len_ = 0;
  // 提权实例启动时临时持有 hosts 文件；其它标签的标题提示位不代表它们
  // 有未保存内容，不要因为这种残留状态把非 Markdown 文件误判为 dirty。
  if (IsHostsPath(path_) && !IsCurrentProcessElevated()) {
    for (auto& st : tab_states_) {
      st.title_hint.clear();
    }
    SchedulePersistTabs();
  }
  if (IsOnlineNotePath(path_)) {
    const int id = OnlineNoteIdFromPath(path_);
    std::wstring wide = L"# \n\n";
    std::wstring title;
    if (id > 0) {
      for (const auto& ln : library_online_cache_) {
        if (ln.id == id && !ln.title.empty()) {
          title = ln.title;
          break;
        }
      }
    }
    bool has_local_body = false;
    bool fetching_cloud = false;
    // 登出后（含主程序登出、DeskNote 未运行期间登出）恢复的在线页签不得
    // 渲染旧账号的内存/磁盘缓存正文：未登录只给占位并阻止保存。
    const bool cache_visible = VaultHttpLoggedIn();
    auto it = online_body_cache_.find(id);
    if (id > 0 && cache_visible && it != online_body_cache_.end()) {
      // Tab switch: use memory cache — do not re-fetch over the network.
      if (!IsGenericUntitledTitle(it->second.title)) {
        title = it->second.title;
      }
      wide = ReconcileOnlineMarkdownTitle(it->second.body, title);
      has_local_body = true;
    } else if (id > 0) {
      // 优先命中本地磁盘快照缓存，1ms 内瞬间渲染，同时后台静默刷新最新版。
      // ReadOnlineDiskCache 本身也拒绝未登录/跨账号读取，这里双保险。
      std::wstring disk_body;
      if (cache_visible && ReadOnlineDiskCache(id, &disk_body)) {
        wide = ReconcileOnlineMarkdownTitle(disk_body, title);
        has_local_body = true;
        online_body_cache_[id] = OnlineBodyCache{title, wide};
      }
      if (VaultHttpLoggedIn()) {
        // 确保无论从何处登出（含独立在线笔记窗与后台 401）都会同步清空 .cache。
        static std::once_flag s_reg_clear_cb;
        std::call_once(s_reg_clear_cb, []() {
          VaultHttpSetOnSessionCleared([]() { ClearAllOnlineDiskCache(); });
        });
        online_load_failed_ids_.erase(id);
        pending_online_load_ids_.erase(id);
        // 仅在本地无缓存（空白占位）时标记 pending，避免阻塞已有缓存内容的编辑。
        if (!has_local_body) {
          pending_online_load_ids_.insert(id);
        }
        fetching_cloud = true;
        // 单篇加载绑期望会话（F2-1）：代次+账号原子捕获，请求内部
        // 在取 token 的同一快照复核；结果经 WM_APP+89 回 UI 时再
        // 双校验（代次+账号），在途换号的正文绝不应用。
        const VaultExpectedSession expected =
            VaultHttpCaptureExpectedSession();
        const uint64_t req_local_ver = GetOnlineNoteLocalVer(id);
        std::thread([hwnd = hwnd_, id, expected, req_local_ver]() {
          auto* res = new OnlineLoadResult;
          res->expected = expected;
          const bool ok =
              VaultHttpGetNote(id, &res->note, expected, nullptr);
          if (res->note.id <= 0) {
            res->note.id = id;
          }
          if (VaultHttpSessionGeneration() != expected.generation ||
              NoteCloudCurrentAccount() !=
                  NoteCloudNormalizeAccount(expected.account)) {
            delete res;
            if (hwnd && IsWindow(hwnd)) {
              PostMessageW(hwnd, WM_APP + 89, 2,
                           static_cast<LPARAM>(id));
            }
            return;
          }
          if (GetOnlineNoteLocalVer(id) != req_local_ver) {
            // Newer local body arrived while fetching (e.g. sync refresh):
            // drop this response but still tell the UI to release the pending
            // guard, otherwise the note stays "loading" and can never be saved.
            delete res;
            if (hwnd && IsWindow(hwnd)) {
              PostMessageW(hwnd, WM_APP + 89, 2,
                           static_cast<LPARAM>(id));
            }
            return;
          }
          if (!PostMessageW(hwnd, WM_APP + 89, ok ? 1 : 0,
                            reinterpret_cast<LPARAM>(res))) {
            delete res;
          }
        }).detach();
      } else if (!has_local_body) {
        // Logged out / session expired and no disk snapshot: the editor only
        // holds the "# \n\n" placeholder. Block saving so the placeholder can
        // never overwrite the real cloud body (the guard lifts once a reload
        // with a valid session succeeds).
        online_load_failed_ids_.insert(id);
      }
    }
    wide = ReconcileOnlineMarkdownTitle(wide, title);
    // 仅在已有正文时解析图片资产，避免空占位符白跑一次目录扫描。
    if (has_local_body && VaultHttpLoggedIn()) {
      const int online_id = OnlineNoteIdFromPath(path_);
      MaterializeOnlineNoteAssets(hwnd_, online_id, wide,
                                  VaultHttpCaptureExpectedSession());
    }
    text_enc_ = TextFileEncoding::Utf8;
    SetWindowTextW(edit_, wide.c_str());
    ApplyNativeTitleFromMarkdown(wide);
    loading_ = false;
    dirty_ = false;
    SyncCurrentTabTitleHint();
    UpdateStatusBar();
    if (fetching_cloud && !has_local_body && status_) {
      SetWindowTextW(status_, L"正在加载云端笔记…");
    }
    RefreshGutter();
    return;
  }
  std::ifstream in(path_, std::ios::binary);
  if (!in) {
    const std::wstring default_note =
        NormalizePathKey(JoinPath(NativeDataDir(), L"notes.md"));
    const bool is_default_note =
        _wcsicmp(NormalizePathKey(path_).c_str(), default_note.c_str()) == 0;
    std::ifstream legacy;
    if (is_default_note) {
      legacy.open(JoinPath(NativeDataDir(), L"notes.txt"), std::ios::binary);
    }
    if (!legacy) {
      // The tab points at a file that is gone (deleted/renamed in Explorer).
      // Leaving the previous tab's body in the editor would let the next
      // keystroke mark it dirty and Save() would write that body into this
      // path — silently copying one note over another. Clear it instead.
      SetWindowTextW(edit_, L"");
      ApplyNativeTitleFromMarkdown(L"");
      loading_ = false;
      dirty_ = false;
      SyncCurrentTabTitleHint();
      UpdateStatusBar();
      RefreshGutter();
      return;
    }
    std::ostringstream ss;
    ss << legacy.rdbuf();
    const std::wstring legacy_wide = WidenUtf8(ss.str());
    SetWindowTextW(edit_, legacy_wide.c_str());
    loading_ = false;
    ApplyNativeTitleFromMarkdown(legacy_wide);
    SyncCurrentTabTitleHint();
    UpdateStatusBar();
    RefreshGutter();
    return;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string data = ss.str();
  if (data.rfind("{\\rtf", 0) == 0) {
    text_enc_ = TextFileEncoding::Utf8;
    StreamCookie cookie;
    cookie.data = data;
    EDITSTREAM es{};
    es.dwCookie = reinterpret_cast<DWORD_PTR>(&cookie);
    es.pfnCallback = StreamInCb;
    SendMessageW(edit_, EM_STREAMIN, SF_RTF, reinterpret_cast<LPARAM>(&es));
  } else {
    std::wstring wide;
    TextFileEncoding enc = TextFileEncoding::Utf8;
    if (!DecodeTextFileBytes(data, &wide, &enc)) {
      // Last resort: lossy UTF-8 so the user can still read; do not save
      // until they Save As (refuse overwrite of undecodable originals).
      lossy_decode_ = true;
      wide = WidenUtf8(data);
      text_enc_ = TextFileEncoding::Utf8;
      SetWindowTextW(edit_, wide.c_str());
      ApplyNativeTitleFromMarkdown(wide);
      loading_ = false;
      SyncCurrentTabTitleHint();
      UpdateStatusBar();
      RefreshGutter();
      if (status_) {
        SetWindowTextW(status_, L"文件编码有损解码，已禁止直接覆盖，请使用「另存为」");
      }
      return;
    }
    text_enc_ = enc;
    // Empty markdown file loads as empty (no "# \n\n" seed): the title
    // field placeholder shows instead of an invented empty heading.
    SetWindowTextW(edit_, wide.c_str());
    ApplyNativeTitleFromMarkdown(wide);
  }
  loading_ = false;
  dirty_ = false;
  RememberDiskFingerprint(path_);
  // 打开 hosts 不再弹提示：保存时的提权确认已说明后续行为，避免同一流程弹两次。
  SyncCurrentTabTitleHint();
  UpdateStatusBar();
  RefreshGutter();
}

bool NotesWindow::OfferElevatedSave(const std::wstring& path,
                                    const std::wstring& text) {
  if (in_elevated_save_) {
    return true;
  }
  static std::atomic<unsigned> s_request_id{0};
  // 混入 PID 低位，避免重启后 request_id 从 1 重新计数误读前次残留的结果文件。
  const unsigned seq = ++s_request_id;
  unsigned request_id =
      ((GetCurrentProcessId() & 0xFFFFu) << 16) | (seq & 0xFFFFu);
  if (request_id == 0) {
    request_id = 1;  // pending 绑定要求 request_id 非零
  }
  if (IsCurrentProcessElevated()) {
    MistAlert(hwnd_, L"保存",
              (L"当前已处于管理员权限，但仍无法写入文件：\n" + path +
               L"\n\n请检查文件是否被其它程序独占或安全软件拦截。")
                  .c_str(),
              MistMsgTone::Warn);
    return true;
  }
  if (IsDangerousElevatedTarget(path)) {
    MistAlert(hwnd_, L"保存",
              (L"出于安全原因，提权保存不允许覆盖可执行文件、脚本等"
               L"高危类型文件：\n" +
               path +
               L"\n\n如确需修改，请手动以管理员身份运行 DeskNote 后保存。")
                  .c_str(),
              MistMsgTone::Warn);
    return true;
  }
  in_elevated_save_ = true;
  // 启动提权助手前清理历史残留结果文件，避免监听线程立即读到旧结果。
  ClearElevatedResult();
  // UAC 授权框本身就是明确确认，不再额外弹应用内确认框，避免保存时出现两次提示。
  // 用户在 UAC 里点“否”时，RelaunchDeskNoteElevated 会返回 false 并走取消分支。
  // ticket 的 nonce/digest 绑定本次 pending 内容，助手校验不一致即拒绝。
  ElevatedPendingTicket ticket;
  if (!WriteElevatedPending(path, text, request_id, &ticket)) {
    in_elevated_save_ = false;
    MistAlert(hwnd_, L"笔记", L"无法准备提权保存的暂存内容。",
              MistMsgTone::Warn);
    return true;
  }
  // 保存本次会话，UAC 确认成功后再收敛标签；取消时原样恢复。
  const std::vector<std::wstring> saved_tab_paths = tab_paths_;
  const std::vector<TabState> saved_tab_states = tab_states_;
  const int saved_tab_index = tab_index_;
  const std::wstring saved_path = path_;
  PersistTabs();
  PersistViewSettings();
  // 写 pending 后启动提权助手；原普通权限窗口保持存活，由下面的监听线程
  // 等待结果文件出现后再自行恢复。不让提权进程启动新的 DeskNote，
  // 避免子进程继承管理员令牌并抢占单实例。
  if (!RelaunchDeskNoteElevated(path, ticket, /*reopen=*/false)) {
    ClearElevatedPending();
    ClearElevatedResult();
    tab_paths_ = saved_tab_paths;
    tab_states_ = saved_tab_states;
    tab_index_ = saved_tab_index;
    path_ = saved_path;
    RebuildTabControl();
    PersistTabs();
    in_elevated_save_ = false;
    MistAlert(hwnd_, L"保存",
              L"已取消提权保存（UAC 未确认）。\n"
              L"文件未被修改，可重试或手动以管理员身份运行 DeskNote。",
              MistMsgTone::Warn);
    return true;
  }
  // 提权实例只写盘；若保留其它标签，其自动保存可能把旧内容覆盖回刚写好的
  // 系统文件。这里把会话收敛到目标文件，其它标签仍留在磁盘上，用户可再次打开。
  tab_paths_.assign(1, NormalizePathKey(path));
  tab_index_ = 0;
  path_ = tab_paths_.front();
  EnsureTabStates();
  RebuildTabControl();
  PersistTabs();
  const HWND notify_hwnd = hwnd_;
  const std::wstring notify_target = NormalizePathKey(path);
  const int notify_tab = tab_index_;
  // 先记下当前插入点和首可见行；提权助手写完后只恢复视图，不做整文件重载，
  // 否则光标会跳回文档开头。
  LONG caret = 0;
  int first_visible_line = 0;
  if (edit_) {
    CHARRANGE cr{};
    SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    caret = cr.cpMin;
    first_visible_line = static_cast<int>(
        SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0));
  }
  const bool typed_text_mode = !wysiwyg_;
  std::thread([notify_hwnd, notify_target, request_id, notify_tab, caret,
               first_visible_line, typed_text_mode]() {
    const ULONGLONG deadline = GetTickCount64() + 30000;
    bool ok = false;
    while (GetTickCount64() < deadline) {
      if (ReadElevatedResult(notify_target, request_id, &ok)) {
        break;
      }
      Sleep(100);
    }
    auto* payload = new ElevatedSaveDone{notify_target, request_id, ok,
                                         notify_tab, caret,
                                         first_visible_line, typed_text_mode};
    if (!notify_hwnd || !IsWindow(notify_hwnd) ||
        !PostMessageW(notify_hwnd, kMsgElevatedSaveDone, 0,
                      reinterpret_cast<LPARAM>(payload))) {
      delete payload;
    }
    // 只清理与本次请求完全匹配的结果文件：重试同一目标时不能误删新结果。
    bool current_ok = false;
    if (ReadElevatedResult(notify_target, request_id, &current_ok)) {
      ClearElevatedResult();
    }
  }).detach();
  dirty_ = false;
  return true;
}

void NotesWindow::UpdateModeStrip() {
  // Visibility is owned exclusively by LayoutClient (show_mode_chip).
}

void NotesWindow::ShowPreviewMode() {
  // In-window / right-rail preview removed — stay in the source editor.
  // Optional separate window: File · Markdown 预览窗口…
  preview_ = false;
  ShowEditMode();
}

void NotesWindow::ToggleMdViewMode() {
  EnsureMarkdownEditor(true);
}

void NotesWindow::ShowEditMode() {
  if (PathLooksMarkdown() && !toast_) {
    // Already editing this document: keep the live editor (and its undo
    // history / caret) instead of re-pushing the body.
    EnsureMarkdownEditor(false);
    return;
  }
  if (wysiwyg_) {
    SyncFromWysiwyg();
    wysiwyg_ = false;
    ApplyWysiwygVisibility();
  }
  if (preview_) {
    preview_ = false;
    if (menu_) {
      CheckMenuItem(menu_, kMenuPreviewPane, MF_BYCOMMAND | MF_UNCHECKED);
    }
    if (preview_web_.Host()) {
      preview_web_.Hide();
    }
    PersistViewSettings();
  }
  if (edit_) {
    ShowWindow(edit_, SW_SHOW);
    SetFocus(edit_);
  }
  RefreshTitle();
  UpdateModeStrip();
  LayoutClient();
}

void NotesWindow::ReportPullSaveFailure() {
  // The page did not answer the save pull (AUDIT2/3): the host cache may
  // be missing the last input, so the save was aborted and dirty_ stays
  // set — the tab must not flip to ✓. Undo the post-save quiet window so
  // the next `changed` post is honoured, and re-arm autosave to retry.
  ignore_dirty_until_ = 0;
  if (status_) {
    SetWindowTextW(status_,
                   L"保存未完成：编辑器未响应，未标记已保存，将自动重试");
  }
  if (dirty_ && hwnd_) {
    SetTimer(hwnd_, kAutoSaveTimer, kAutoSaveIdleMs, nullptr);
    const ULONGLONG now = GetTickCount64();
    if (pull_fail_toast_at_ == 0 || now - pull_fail_toast_at_ > 30000) {
      pull_fail_toast_at_ = now;
      ShowToast(L"保存未完成：编辑器未响应，修改尚未保存");
    }
  }
  RefreshCurrentTabLabel();
}

void NotesWindow::Save(bool authoritative_pull, bool push_cloud, bool silent) {
  if (in_elevated_save_) {
    return;
  }
  if (lossy_decode_) {
    if (status_) {
      SetWindowTextW(status_, L"文件编码有损解码，已禁止直接覆盖，请使用「另存为」");
    }
    return;
  }
  // Arm before Pull/SetWindowText — EN_CHANGE + Toast posts during Save must
  // not keep the tab disc after a successful write (Typora / VS Code).
  ignore_dirty_until_ = GetTickCount64() + 600;
  bool intentional_empty = false;
  if (wysiwyg_) {
    std::wstring from_toast;
    const bool cache_warm = !web_.CachedMarkdown().empty();
    const bool web_doc_ready =
        web_.Ready() && !has_pending_tab_markdown_ && !web_.IsApplyingSet();
    const bool need_pull =
        web_doc_ready &&
        (authoritative_pull || dirty_ || !cache_warm);
    if (need_pull) {
      // Short pull: cache is kept warm by Toast `changed`. Long 1500ms waits
      // made Ctrl+S feel stuck before the tab could flip to ✓.
      // Pass the host cache as the expected body: if the WebView is still
      // rendering a different (previous) note, the pull is rejected instead
      // of cross-writing that note's body under this tab's cloud id.
      const NotesWebView::PullResult pulled = web_.PullMarkdownChecked(
          PullTimeoutMsForDoc(web_.CachedMarkdown().size(),
                              cache_warm ? 250 : 500),
          web_.CachedMarkdown());
      if (!pulled.ok) {
        // Timeout/failure: writing the old cache would lose the last
        // input and mark the note saved. Abort, keep dirty_, retry via
        // autosave (AUDIT2/3 pull 超时丢输入).
        ReportPullSaveFailure();
        return;
      }
      from_toast = pulled.md;
      // Intentional clear vs boot-seed race: a content-ready page that
      // answers the (token-checked) pull with an empty document while the
      // tab is dirty and the title field is empty means the user cleared
      // title+body. That empty result is authoritative — falling back to
      // the host cache or the staging buffer would resurrect the old
      // content, and the empty-seed guard in SaveWithToastBody would
      // refuse the write (AUDIT2/3 清空无法清空).
      intentional_empty = LooksLikeEmptyMarkdownSeed(from_toast) && dirty_ &&
                          web_.ContentReady() &&
                          TrimWsLocal(NativeTitleText()).empty();
    }
    if (intentional_empty) {
      web_.SetCachedMarkdown(L"");
      if (edit_) {
        loading_ = true;
        SetWindowTextW(edit_, L"");
        loading_ = false;
      }
    } else {
      if (from_toast.empty()) {
        from_toast = web_.CachedMarkdown();
      }
      if (from_toast.empty()) {
        if (!SyncFromWysiwyg()) {
          ReportPullSaveFailure();
          return;
        }
      } else if (edit_) {
        const std::wstring full = ComposeMarkdownWithNativeTitle(from_toast);
        web_.SetCachedMarkdown(full);
        loading_ = true;
        SetWindowTextW(edit_, full.c_str());
        loading_ = false;
      }
    }
  } else {
    SyncFromWysiwyg();
  }
  SaveWithToastBody(authoritative_pull, push_cloud, intentional_empty, silent);
}

void NotesWindow::SaveAsync(bool authoritative_pull, bool push_cloud) {
  if (!wysiwyg_) {
    Save(authoritative_pull, push_cloud);
    return;
  }
  if (in_elevated_save_) {
    return;
  }
  if (lossy_decode_) {
    Save(authoritative_pull, push_cloud);  // shows the encoding warning
    return;
  }
  const bool cache_warm = !web_.CachedMarkdown().empty();
  const bool web_doc_ready =
      web_.Ready() && !has_pending_tab_markdown_ && !web_.IsApplyingSet();
  const bool need_pull =
      web_doc_ready && (authoritative_pull || dirty_ || !cache_warm);
  if (!need_pull) {
    Save(authoritative_pull, push_cloud);
    return;
  }
  // Non-blocking path: ask Toast for the live markdown and finish the save
  // from the reply instead of Sleep-polling the host's message pump. Guard
  // every piece of state the continuation touches against tab switch/close.
  const HWND hw = hwnd_;
  const unsigned gen = save_async_gen_;
  const std::wstring path_at_start = path_;
  const unsigned tab_at_start =
      (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_paths_.size()))
          ? tab_index_
          : 0xFFFFFFFFu;
  // Pass the host cache as the expected body: if the WebView is still
  // rendering a different (previous) note, the pull is rejected instead of
  // cross-writing that note's body under this tab's cloud id.
  web_.PullMarkdownAsync(
      PullTimeoutMsForDoc(web_.CachedMarkdown().size(),
                          cache_warm ? 250 : 500),
      web_.CachedMarkdown(),
      [this, hw, gen, path_at_start, tab_at_start, authoritative_pull,
       push_cloud](bool pull_ok, const std::wstring& pulled) {
        if (gen != save_async_gen_ || !hw || !IsWindow(hw) || hw != hwnd_) {
          return;
        }
        const unsigned tab_now =
            (tab_index_ >= 0 &&
             tab_index_ < static_cast<int>(tab_paths_.size()))
                ? tab_index_
                : 0xFFFFFFFFu;
        if (tab_now != tab_at_start || path_ != path_at_start) {
          return;  // tab switched while Toast was answering
        }
        if (!pull_ok) {
          // Pull timed out: abort instead of saving the old cache and
          // marking the note clean (AUDIT2/3). dirty_ stays, autosave
          // retries.
          ReportPullSaveFailure();
          return;
        }
        ignore_dirty_until_ = GetTickCount64() + 600;
        std::wstring from_toast = pulled;
        // Same intentional-clear detection as Save() (see there).
        const bool intentional_empty =
            LooksLikeEmptyMarkdownSeed(from_toast) && dirty_ &&
            web_.ContentReady() && TrimWsLocal(NativeTitleText()).empty();
        if (intentional_empty) {
          web_.SetCachedMarkdown(L"");
          if (edit_) {
            loading_ = true;
            SetWindowTextW(edit_, L"");
            loading_ = false;
          }
        } else {
          if (from_toast.empty()) {
            from_toast = web_.CachedMarkdown();
          }
          if (from_toast.empty()) {
            if (!SyncFromWysiwyg()) {
              ReportPullSaveFailure();
              return;
            }
          } else if (edit_) {
            const std::wstring full =
                ComposeMarkdownWithNativeTitle(from_toast);
            web_.SetCachedMarkdown(full);
            loading_ = true;
            SetWindowTextW(edit_, full.c_str());
            loading_ = false;
          }
        }
        SaveWithToastBody(authoritative_pull, push_cloud, intentional_empty);
      });
}

void NotesWindow::SaveWithToastBody(bool authoritative_pull, bool push_cloud,
                                    bool intentional_empty, bool silent) {
  if (!edit_) {
    return;
  }
  if (path_.empty()) {
    if (!silent) {
      SaveAs();
    }
    return;
  }
  HealRetargetPath(&path_);
  const bool writing_hosts = IsHostsPath(path_) && !IsOnlineNotePath(path_);
  // hosts 不是 Markdown：RichEdit 中保存的是正文，不能再拼上标题栏文本。
  const std::wstring plain =
      writing_hosts && edit_
          ? [&] {
              const int len = GetWindowTextLengthW(edit_);
              std::wstring wide(static_cast<size_t>(len) + 1, L'\0');
              GetWindowTextW(edit_, wide.data(), len + 1);
              wide.resize(static_cast<size_t>(len));
              return wide;
            }()
          : CurrentPlainText();
  if (IsOnlineNotePath(path_)) {
    const int id = OnlineNoteIdFromPath(path_);
    if (id <= 0) {
      if (!silent) {
        MistAlert(hwnd_, L"保存", L"无效的在线笔记。", MistMsgTone::Warn);
      }
      return;
    }
    // 正文还在后台拉取时：用户还没看到真实内容，不能把占位符 "# \n\n"
    // 当成编辑上传，也不能把占位符写进缓存挡住随后到达的真实正文。
    if (pending_online_load_ids_.count(id) != 0) {
      if (!silent) {
        MistAlert(hwnd_, L"保存", L"云端正文仍在加载，请稍候再保存。",
                  MistMsgTone::Info);
      }
      return;
    }
    if (online_load_failed_ids_.count(id) != 0) {
      // Refuse: the editor only has the placeholder. Uploading now would
      // replace the real note with '# '. The guard lifts after a reload
      // succeeds (reopen the note once the network is back).
      if (!silent) {
        MistAlert(hwnd_, L"保存",
                  L"云端正文未能加载，已阻止保存以免覆盖云端内容。\n"
                  L"请检查网络或登录状态后重新打开该笔记。",
                  MistMsgTone::Danger);
      }
      return;
    }
    std::wstring title = NativeTitleText();
    if (title.empty()) {
      title = TabLabel(path_);
      if (title.rfind(L"☁ ", 0) == 0) {
        title = title.substr(2);
      }
    }
    if (title.empty()) {
      title = L"未命名";
    }
    if (!VaultHttpLoggedIn()) {
      // 未登录/401 态保存纯在线笔记：禁止误标“已保存”或把正文送入无账号黑洞。
      // 若页签记录了归属账号，按该账号隔离入队落盘；否则保持 dirty_=true。
      EnsureTabStates();
      std::wstring owner_acct;
      if (tab_index_ >= 0 &&
          tab_index_ < static_cast<int>(tab_states_.size())) {
        owner_acct = tab_states_[static_cast<size_t>(tab_index_)].online_owner;
      }
      if (push_cloud && !owner_acct.empty()) {
        std::wstring base_hash;
        if (auto it = online_body_cache_.find(id);
            it != online_body_cache_.end() && it->second.body != plain) {
          base_hash = NoteCloudBodyFingerprint(it->second.body);
        }
        QueueCloudNotePush(id, title, plain, owner_acct, base_hash);
        dirty_ = false;
        ignore_dirty_until_ = GetTickCount64() + 600;
        if (wysiwyg_) {
          web_.AckClean();
        }
        RefreshTitle();
        RefreshCurrentTabLabel();
        UpdateStatusBar();
      }
      if (status_) {
        SetWindowTextW(status_,
                       L"未登录：修改未排队上传，登录后请重新保存");
      }
      return;
    }
    // Explicit Save: enqueue cloud push — never block the UI thread on WinHTTP.
    // 注意：先调用 QueueCloudNotePush 计算 base_hash（读取旧 online_body_cache_），
    // 再更新缓存，避免前置 RememberOnlineBody 置空冲突基线。
    if (push_cloud) {
      for (auto& row : library_online_cache_) {
        if (row.id == id) {
          row.title = title;
          break;
        }
      }
      QueueCloudNotePush(id, title, plain);
    } else {
      RememberOnlineBody(id, title, plain);
    }
    dirty_ = false;
    ignore_dirty_until_ = GetTickCount64() + 600;
    if (wysiwyg_) {
      web_.AckClean();
    }
    EnsureTabStates();
    if (tab_index_ >= 0 &&
        tab_index_ < static_cast<int>(tab_states_.size())) {
      tab_states_[static_cast<size_t>(tab_index_)].title_hint = title;
    }
    RefreshTitle();
    RefreshCurrentTabLabel();
    UpdateStatusBar();
    return;
  }
  // Plain text for md/txt/code/hosts；.rtf 仍走 RTF（对标 Notepad++ 文本保存）。
  if (PathLooksTextish()) {
    // Never clobber a real note with the empty WW boot seed ("# \n\n") or "".
    // (A soft-save race used to wipe 12131.md / similar files this way.)
    // intentional_empty is the proven user clear from Save()/SaveAsync():
    // writing the empty document is exactly what was asked for.
    if (!intentional_empty && LooksLikeEmptyMarkdownSeed(plain)) {
      WIN32_FILE_ATTRIBUTE_DATA fad{};
      if (GetFileAttributesExW(path_.c_str(), GetFileExInfoStandard, &fad)) {
        const ULONGLONG sz =
            (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        if (sz > static_cast<ULONGLONG>(plain.size() * 3 + 4)) {
          return;
        }
      }
      if (!authoritative_pull) {
        return;
      }
      if (dirty_ && wysiwyg_ && !web_.ContentReady()) {
        return;
      }
    }
    std::string bytes;
    // hosts 等非笔记文本文件按原字节回写：RichEdit 会把 CRLF 规范成 LF，
    // 把解码后的文本再编码一次会悄悄改变系统文件的换行和 BOM。
    // 先比较规范化内容，只有确有修改时才写入。
    bool content_changed = true;
    std::string original_bytes;
    if (writing_hosts && ReadBinaryFile(path_, &original_bytes)) {
      // hosts 固定无 BOM UTF-8 + CRLF（与提权写回路径一致，BOM 会破坏解析）。
      text_enc_ = TextFileEncoding::Utf8;
      const std::wstring desired = HostsTextForWrite(plain);
      std::wstring original_text;
      if (DecodeTextFileBytes(original_bytes, &original_text, nullptr) &&
          NormalizeNewlinesForCompare(original_text) ==
              NormalizeNewlinesForCompare(desired)) {
        content_changed = false;  // 仅换行差异：RichEdit 规范化，不是用户修改。
      } else {
        // 确有修改时按无 BOM UTF-8 写回。
        if (!EncodeTextFileBytes(desired, TextFileEncoding::Utf8, &bytes)) {
          if (!silent) {
            MistAlert(hwnd_, L"保存失败", L"无法按 UTF-8 编码写回 hosts 文件。",
                      MistMsgTone::Warn);
          }
          return;
        }
      }
    }
    if (content_changed && bytes.empty() &&
        !EncodeTextFileBytes(plain, text_enc_, &bytes)) {
      // Encode now fails instead of substituting '?' (AUDIT2/3 ACP 变 ?):
      // the file is untouched and dirty_ stays set. Tell the user the way
      // out — switch the save encoding to UTF-8 or Save As.
      if (!silent) {
        MistAlert(hwnd_, L"保存失败",
                  L"当前内容含有原编码（ANSI/GBK）无法表示的字符，已拒绝保存，"
                  L"文件未被修改。\n请通过菜单切换保存编码为 UTF-8 后再保存，"
                  L"或使用「另存为」。",
                  MistMsgTone::Warn);
      }
      return;
    }
    if (content_changed && !writing_hosts &&
        !DiskUnchangedSinceLoad(path_)) {
      if (!dirty_) {
        // No local edits to protect: just take the external version.
        Load();
        if (status_) {
          SetWindowTextW(status_, L"文件已在外部更新，已重新加载");
        }
        return;
      }
      // Another program edited (or deleted) this file since we loaded it.
      // Never silently clobber that edit: keep our version as a conflict
      // copy beside it, reload the external version, and say so.
      const size_t slash = path_.find_last_of(L"\\/");
      const std::wstring dir =
          slash == std::wstring::npos ? L"." : path_.substr(0, slash);
      std::wstring stem = FileBaseName(path_);
      const size_t dot = stem.find_last_of(L'.');
      const std::wstring ext =
          dot == std::wstring::npos ? L".md" : stem.substr(dot);
      if (dot != std::wstring::npos) {
        stem.resize(dot);
      }
      std::wstring copy_path;
      for (int n = 1; n < 1000; ++n) {
        wchar_t suf[64];
        if (n == 1) {
          swprintf_s(suf, L"（冲突副本）%s", ext.c_str());
        } else {
          swprintf_s(suf, L"（冲突副本 %d）%s", n, ext.c_str());
        }
        copy_path = JoinPath(dir, stem + suf);
        if (GetFileAttributesW(copy_path.c_str()) ==
            INVALID_FILE_ATTRIBUTES) {
          break;
        }
      }
      const bool copy_ok =
          WriteFileBytes(copy_path, bytes.data(), bytes.size());
      dirty_ = false;
      dirty_since_ = 0;
      Load();
      const std::wstring conflict_msg =
          copy_ok ? (L"文件已被其他程序修改，已保留外部版本；\n"
                     L"你的修改另存为：\n" +
                     FileBaseName(copy_path))
                  : std::wstring(L"文件已被其他程序修改，已重新加载外部版本；"
                                 L"你的修改未能另存。");
      if (!silent) {
        MistAlert(hwnd_, L"外部修改", conflict_msg.c_str(), MistMsgTone::Warn);
      }
      return;
    }
    // 凡已开启云同步的本地文件（含当前登录态与未登录/异账号态），落盘前统一
    // 捕获磁盘原文指纹作冲突基线：进程重启后首次编辑本地已同步笔记时，
    // online_body_cache_ 中无记录，靠该磁盘指纹守住多端并发冲突检测。
    std::wstring disk_base_hash;
    if (content_changed && push_cloud && !IsOnlineNotePath(path_) &&
        !IsVaultAccountsNotePath(path_)) {
      if (const auto* link = FindNoteCloudLink(cloud_sync_, path_);
          link && link->sync && link->note_id > 0 &&
          (NoteCloudLinkUsableForCurrent(*link) || !link->account.empty())) {
        std::string raw_before;
        std::wstring text_before;
        if (ReadBinaryFile(path_, &raw_before) &&
            DecodeTextFileBytes(raw_before, &text_before, nullptr) &&
            text_before != plain) {
          disk_base_hash = NoteCloudBodyFingerprint(text_before);
        }
      }
    }
    if (content_changed) {
      MaybeSnapshotNote(path_);
      if (!WriteFileBytes(path_, bytes.data(), bytes.size())) {
        if (!silent) {
          if (LastWriteWasAccessDenied() && OfferElevatedSave(path_, plain)) {
            return;
          }
          MistAlert(hwnd_, L"笔记", L"保存失败。", MistMsgTone::Warn);
        }
        return;
      }
    }
    RememberDiskFingerprint(path_);
    // Synced attribute: local write done; cloud push is async. Logged in as
    // the link owner this queues under the current account as before.
    // Logged out / foreign account: queue isolated under the LINK's account
    // so the edit uploads only when that account signs back in, and the
    // pending entry blocks the next sync pull from clobbering the local
    // edit with the older cloud copy. Legacy ownerless links stay
    // unqueued (no account to isolate under — existing isolation rule).
    if (push_cloud && !IsOnlineNotePath(path_) &&
        !IsVaultAccountsNotePath(path_)) {
      if (const auto* L = FindNoteCloudLink(cloud_sync_, path_);
          L && L->sync && L->note_id > 0) {
        std::wstring title = NativeTitleText();
        if (title.empty()) {
          title = NoteDisplayName(path_, false);
          if (title.size() > 3 &&
              _wcsicmp(title.c_str() + title.size() - 3, L".md") == 0) {
            title.resize(title.size() - 3);
          }
        }
        if (NoteCloudLinkUsableForCurrent(*L)) {
          QueueCloudNotePush(L->note_id, title, plain, L"", disk_base_hash);
        } else if (!L->account.empty()) {
          QueueCloudNotePush(L->note_id, title, plain, L->account,
                             disk_base_hash);
        }
      }
    }
    dirty_ = false;
    ignore_dirty_until_ = GetTickCount64() + 600;
    if (wysiwyg_) {
      web_.AckClean();
    }
    // Flip disc→✓ before title→filename rename (shell notify can hitch ~1s).
    RefreshTitle();
    RefreshCurrentTabLabel();
    UpdateStatusBar();
    if (tabs_) {
      UpdateWindow(tabs_);
    }
    SyncCurrentTabTitleHint();
    ScheduleSyncFilenameToTitle();
    return;
  }
  StreamCookie cookie;
  EDITSTREAM es{};
  es.dwCookie = reinterpret_cast<DWORD_PTR>(&cookie);
  es.pfnCallback = StreamOutCb;
  const LRESULT streamed =
      SendMessageW(edit_, EM_STREAMOUT, SF_RTF, reinterpret_cast<LPARAM>(&es));
  std::string payload;
  if (streamed && !cookie.data.empty()) {
    payload = cookie.data;
  } else {
    payload = NarrowUtf8(plain);
    // NarrowUtf8 can only come back empty for a non-empty body if the UTF-16
    // conversion failed outright (lone surrogates). Writing the zero-length
    // buffer would truncate the note to nothing — refuse and keep the file.
    if (payload.empty() && !plain.empty()) {
      if (!silent) {
        MistAlert(hwnd_, L"笔记",
                  L"内容包含无法编码的字符，已取消保存（原文件未改动）。",
                  MistMsgTone::Danger);
      }
      return;
    }
  }
  MaybeSnapshotNote(path_);
  if (!WriteFileBytes(path_, payload.data(), payload.size())) {
    if (!silent) {
      const std::wstring elevated_text =
          (streamed && !cookie.data.empty()) ? WidenUtf8(payload) : plain;
      if (LastWriteWasAccessDenied() &&
          OfferElevatedSave(path_, elevated_text)) {
        return;
      }
      MistAlert(hwnd_, L"笔记", L"保存失败。", MistMsgTone::Warn);
    }
    return;
  }
  dirty_ = false;
  RememberDiskFingerprint(path_);
  ignore_dirty_until_ = GetTickCount64() + 600;
  if (wysiwyg_) {
    web_.AckClean();
  }
  RefreshTitle();
  RefreshCurrentTabLabel();
  UpdateStatusBar();
  if (tabs_) {
    UpdateWindow(tabs_);
  }
  SyncCurrentTabTitleHint();
  ScheduleSyncFilenameToTitle();
}

void NotesWindow::MarkDirty(bool toast_echo) {
  if (loading_) {
    return;
  }
  // Only Toast's debounced dirty/changed echoes are swallowed after a Save.
  // Real input (RichEdit EN_CHANGE, title edit, menu actions) must still set
  // dirty_ and arm autosave even inside the 600ms window — otherwise typing
  // right after Ctrl+S is silently lost on close.
  if (toast_echo && ignore_dirty_until_ != 0 &&
      GetTickCount64() < ignore_dirty_until_) {
    return;
  }
  // Already dirty: skip title/status churn on every Toast change post, but
  // still poke the tab bar so the save glyph cannot stick on「✓».
  // Arm (or re-arm) the idle autosave on EVERY edit, including the ones that
  // take the "already dirty" fast path below — otherwise a long editing
  // session would save once, then never again. Re-arming on each keystroke
  // means it only fires after the user pauses, so it never competes.
  if (hwnd_) {
    const ULONGLONG now = GetTickCount64();
    if (!dirty_ || dirty_since_ == 0) {
      dirty_since_ = now;
    }
    // Idle 5s, but never later than kAutoSaveMaxMs after the first edit:
    // continuous typing must still land on disk periodically.
    const ULONGLONG elapsed = now - dirty_since_;
    const UINT wait =
        elapsed >= kAutoSaveMaxMs
            ? 1u
            : (std::min)(kAutoSaveIdleMs,
                         static_cast<UINT>(kAutoSaveMaxMs - elapsed));
    SetTimer(hwnd_, kAutoSaveTimer, wait, nullptr);
  }
  if (dirty_) {
    if (tabs_) {
      InvalidateRect(tabs_, nullptr, FALSE);
    }
    return;
  }
  dirty_ = true;
  RefreshCurrentTabLabel();
  UpdateStatusBar();
}

void NotesWindow::ToggleWordWrap() {
  word_wrap_ = !word_wrap_;
  EnsureTabStates();
  if (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_states_.size())) {
    tab_states_[static_cast<size_t>(tab_index_)].wrap = word_wrap_;
  }
  ApplyWordWrap();
  if (menu_) {
    CheckMenuItem(menu_, kMenuWrap,
                  MF_BYCOMMAND | (word_wrap_ ? MF_CHECKED : MF_UNCHECKED));
  }
  PersistViewSettings();
}

void NotesWindow::ApplyWordWrap() {
  if (!edit_) {
    return;
  }
  const int want = word_wrap_ ? 1 : 0;
  if (applied_word_wrap_ == want) {
    return;
  }
  applied_word_wrap_ = want;
  // RichEdit: target width 0 wraps to window; large width disables wrap.
  if (word_wrap_) {
    SendMessageW(edit_, EM_SETTARGETDEVICE, 0, 0);
    LONG style = GetWindowLongW(edit_, GWL_STYLE);
    style &= ~WS_HSCROLL;
    SetWindowLongW(edit_, GWL_STYLE, style);
  } else {
    SendMessageW(edit_, EM_SETTARGETDEVICE, 0, 0x7fffffff);
    LONG style = GetWindowLongW(edit_, GWL_STYLE);
    style |= WS_HSCROLL;
    SetWindowLongW(edit_, GWL_STYLE, style);
  }
  SetWindowPos(edit_, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
  InvalidateRect(edit_, nullptr, TRUE);
}

void NotesWindow::UpdateStatusBar() {
  if (!dirty_) {
    dirty_since_ = 0;
  }
  if (!status_) {
    return;
  }
  int line = 1;
  int col = 1;
  int chars = 0;
  int words = 0;
  std::wstring scope = L"全文";
  std::wstring stats_src;
  bool stats_done = false;
  if (wysiwyg_) {
    // RichEdit is hidden/stale in Toast mode — count from host markdown cache,
    // but only when the cache actually changed since the last stats pass.
    // The 800ms status tick used to copy + hash the whole document every time.
    if (status_full_text_dirty_ ||
        web_.MarkdownRevision() != status_md_rev_) {
      CountTextStats(web_.CachedMarkdown(), &status_full_chars_,
                     &status_full_words_);
      status_md_rev_ = web_.MarkdownRevision();
      status_full_text_dirty_ = false;
    }
    chars = status_full_chars_;
    words = status_full_words_;
    stats_done = true;
  } else if (edit_) {
    CHARRANGE cr{};
    SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    const LONG caret = cr.cpMax;
    line = static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, caret)) + 1;
    const LONG line_start =
        static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line - 1, 0));
    col = static_cast<int>(caret - line_start) + 1;
    if (cr.cpMin != cr.cpMax) {
      scope = L"选区";
      const int sel_len = static_cast<int>(cr.cpMax - cr.cpMin);
      std::wstring buf(static_cast<size_t>(sel_len) + 1, L'\0');
      TEXTRANGEW tr{};
      tr.chrg = cr;
      tr.lpstrText = buf.data();
      SendMessageW(edit_, EM_GETTEXTRANGE, 0, reinterpret_cast<LPARAM>(&tr));
      buf.resize(static_cast<size_t>(sel_len));
      stats_src = std::move(buf);
    } else {
      // Full-document stats: cache separately from selection stats and re-read
      // the whole text only when EN_CHANGE marked it dirty. Caret moves alone
      // (the common 800ms no-op tick) reuse cached counts without GetWindowTextW.
      if (status_full_text_dirty_) {
        CountTextStats(CurrentPlainText(), &status_full_chars_,
                       &status_full_words_);
        status_full_text_dirty_ = false;
      }
      chars = status_full_chars_;
      words = status_full_words_;
      stats_done = true;
    }
  }
  if (!stats_done && (!stats_src.empty() || wysiwyg_ || edit_)) {
    const size_t h = std::hash<std::wstring>{}(stats_src);
    if (h == status_stats_hash_ && stats_src.size() == status_stats_len_) {
      chars = status_chars_;
      words = status_words_;
    } else {
      CountTextStats(stats_src, &chars, &words);
      status_stats_hash_ = h;
      status_stats_len_ = stats_src.size();
      status_chars_ = chars;
      status_words_ = words;
    }
  }
  if (wysiwyg_ && web_caret_line_ > 0) {
    line = web_caret_line_;
    col = web_caret_col_ > 0 ? web_caret_col_ : 1;
  }
  // Tri-state: 已修改 / 已保存·待同步 / 已保存·已同步 / 已保存 (local only).
  // 已保存 must never imply the cloud copy is current while a push is queued.
  bool status_volatile = dirty_ || !pending_online_load_ids_.empty();
  std::wstring state = dirty_ ? L"已修改" : L"已保存";
  if (!dirty_) {
    int sync_id = 0;
    if (IsOnlineNotePath(path_) && VaultHttpLoggedIn()) {
      // 未登录不显示在线同步态（已同步/待同步），只报本地保存状态。
      sync_id = OnlineNoteIdFromPath(path_);
    } else if (const auto* L = FindNoteCloudLink(cloud_sync_, path_);
               L && NoteCloudLinkUsableForCurrent(*L)) {
      sync_id = L->note_id;
    }
    if (sync_id > 0) {
      const bool pending = NoteCloudPushHasPendingForCurrent(sync_id);
      status_volatile = status_volatile || pending;
      state += pending ? L" · 待同步" : L" · 已同步";
    } else if (!path_.empty() && !IsOnlineNotePath(path_)) {
      if (const auto* L = FindNoteCloudLink(cloud_sync_, path_);
          L && L->sync && L->note_id > 0 && !L->account.empty() &&
          VaultHttpLoggedIn()) {
        state += L" · 云链接属其他账号，未同步";
      }
    }
  }
  const wchar_t* enc = L"UTF-8";
  switch (text_enc_) {
    case TextFileEncoding::Utf8Bom:
      enc = L"UTF-8 BOM";
      break;
    case TextFileEncoding::Acp:
      enc = L"ANSI";
      break;
    case TextFileEncoding::Utf16Le:
      enc = L"UTF-16 LE";
      break;
    case TextFileEncoding::Utf16Be:
      enc = L"UTF-16 BE";
      break;
    case TextFileEncoding::Utf8:
    default:
      enc = L"UTF-8";
      break;
  }
  // Short path (parent\name) so state + counts are never truncated away;
  // the full path stays on the tab tooltip / copy-path command.
  std::wstring path_part = path_.empty() ? L"未命名" : path_;
  if (IsOnlineNotePath(path_part)) {
    path_part = L"云笔记";
  } else {
    const size_t s1 = path_part.find_last_of(L"\\/");
    if (s1 != std::wstring::npos && s1 > 0) {
      const size_t s0 = path_part.find_last_of(L"\\/", s1 - 1);
      if (s0 != std::wstring::npos) {
        path_part = path_part.substr(s0 + 1);
      }
    }
  }
  wchar_t line_buf[640]{};
  swprintf_s(line_buf,
             L"%s  ·  %s  ·  %s  |  行 %d, 列 %d  ·  %s %d 字 / %d 词",
             path_part.c_str(), state.c_str(), enc, line, col,
             scope.c_str(), chars, words);
  wchar_t prev[640] = {};
  GetWindowTextW(status_, prev, 640);
  if (wcscmp(prev, line_buf) != 0) {
    SetWindowTextW(status_, line_buf);
  }
  // 事件驱动停表（F2-16）：仅状态会自行变化的窗口期（dirty 待
  // 自动保存 / 在线加载中 / 推送待同步）保留 800ms 周期复核，
  // 其余 KillTimer；光标/选区/编辑/保存/推送完成/会话广播都有
  // 事件路径调用本函数或重设定时器。漏更新风险：无事件的外部
  // 变化（如文件被外部改名）状态栏路径不刷新，下一次交互即恢复。
  if (hwnd_) {
    if (status_volatile && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
      SetTimer(hwnd_, kStatusTimer, 800, nullptr);
    } else if (!status_volatile) {
      KillTimer(hwnd_, kStatusTimer);
    }
  }
}

int NotesWindow::TabIndexFromPoint(POINT client) const {
  return HitTestTabBar(client, nullptr);
}

void NotesWindow::CloseTabAt(int index) {
  CloseTabOnlyAt(index);
}

bool NotesWindow::FlushDirtyBeforeLeave() {
  if (!dirty_) {
    return true;
  }
  Save(wysiwyg_, /*push_cloud=*/true);
  if (!dirty_) {
    return true;
  }
  if (!MistConfirm(hwnd_, L"未保存的修改",
                   L"当前笔记未能保存（见状态栏/提示）。\n"
                   L"仍要切换页签并丢弃未保存的修改吗？",
                   MistMsgTone::Warn)) {
    if (hwnd_) {
      SetTimer(hwnd_, kAutoSaveTimer, kAutoSaveIdleMs, nullptr);
    }
    SyncCurrentTabTitleHint();
    return false;
  }
  dirty_ = false;
  dirty_since_ = 0;
  return true;
}

void NotesWindow::CloseOtherTabs(int keep_index) {
  if (keep_index < 0 ||
      keep_index >= static_cast<int>(tab_paths_.size()) ||
      tab_paths_.size() <= 1) {
    return;
  }
  // Autosave active tab; other tabs were saved on last switch. Only when
  // dirty — Save() on a clean tab rewrites + may push cloud for nothing.
  if (!FlushDirtyBeforeLeave()) {
    return;
  }
  EnsureTabStates();
  const std::wstring keep = tab_paths_[static_cast<size_t>(keep_index)];
  const bool keep_is_active = keep_index == tab_index_;
  // Keep the requested tab + locked tabs (账号库 / user lock).
  std::vector<std::wstring> next_paths;
  std::vector<TabState> next_states;
  std::vector<std::wstring> closed_paths;
  next_paths.reserve(tab_paths_.size());
  next_states.reserve(tab_paths_.size());
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (static_cast<int>(i) != keep_index && !PathIsLocked(tab_paths_[i])) {
      closed_paths.push_back(tab_paths_[i]);
      continue;
    }
    next_paths.push_back(tab_paths_[i]);
    if (i < tab_states_.size()) {
      next_states.push_back(tab_states_[i]);
    } else {
      next_states.push_back({});
    }
  }
  if (next_paths.empty()) {
    return;
  }
  tab_paths_ = std::move(next_paths);
  tab_states_ = std::move(next_states);
  tab_index_ = 0;
  const std::wstring keep_key = NormalizePathKey(keep);
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), keep_key.c_str()) ==
        0) {
      tab_index_ = static_cast<int>(i);
      break;
    }
  }
  // path_ 暂不改成 keep：SwitchToTab 用 path_ 与 incoming 比较判定 same_path，
  // 先改会让它误以为没换文件而调用 SyncFromWysiwyg（把旧正文推进 keep 的编辑
  // 区，若旧页签是脏的还会连带污染 keep）。SwitchToTab 内部会在保存旧页签后
  // 再更新 path_。
  if (!keep_is_active) {
    SwitchToTab(tab_index_, false);
  } else {
    path_ = tab_paths_[static_cast<size_t>(tab_index_)];
    // Editor already shows the kept tab; a full Load + WYSIWYG re-ensure
    // here was pure freeze time during batch close.
    UpdateLibraryRailActiveOnly();
  }
  // Repaint/re-measure chips: tab_paths_ shrank above, and the kept-active
  // branch never calls SwitchToTab (which is what normally invalidates).
  RebuildTabControl();
  PersistTabs();
  ScheduleLibraryRailPush();
  for (const auto& cp : closed_paths) {
    ReleaseFolderMappingIfUnused(cp);
  }
}

void NotesWindow::CloseTabsToTheRight(int index) {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size()) - 1) {
    return;
  }
  if (!FlushDirtyBeforeLeave()) {
    return;
  }
  const bool active_survives = tab_index_ <= index;
  EnsureTabStates();
  std::vector<std::wstring> next_paths;
  std::vector<TabState> next_states;
  std::vector<std::wstring> closed_paths;
  next_paths.reserve(tab_paths_.size());
  next_states.reserve(tab_paths_.size());
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (static_cast<int>(i) > index && !PathIsLocked(tab_paths_[i])) {
      closed_paths.push_back(tab_paths_[i]);
      continue;
    }
    next_paths.push_back(tab_paths_[i]);
    if (i < tab_states_.size()) {
      next_states.push_back(tab_states_[i]);
    } else {
      next_states.push_back({});
    }
  }
  tab_paths_ = std::move(next_paths);
  tab_states_ = std::move(next_states);
  if (tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
  }
  if (tab_index_ < 0) {
    tab_index_ = 0;
  }
  // 同上：path_ 由 SwitchToTab 处理（active_survives 时才在这里回填）。
  if (active_survives && !tab_paths_.empty()) {
    path_ = tab_paths_[static_cast<size_t>(tab_index_)];
  }
  RebuildTabControl();
  if (!active_survives) {
    SwitchToTab(tab_index_, false);
  } else {
    UpdateLibraryRailActiveOnly();
  }
  PersistTabs();
  ScheduleLibraryRailPush();
  for (const auto& cp : closed_paths) {
    ReleaseFolderMappingIfUnused(cp);
  }
}

void NotesWindow::InsertMdStrike() {
  EnsureSourceEditForFormat();
  if (PathLooksMarkdown()) {
    if (MarkdownSourceActive()) {
      web_.SourceCommand(L"wrap", L"{\"left\":\"~~\",\"right\":\"~~\"}");
    } else if (wysiwyg_) {
      web_.EvalScript(
          L"try{if(window.__desknoteInsertMark)__desknoteInsertMark(\"strike\")}"
          L"catch(e){}");
    } else {
      WrapSelectionMarkdown(L"~~", L"~~");
    }
  }
}

void NotesWindow::InsertMdBullet() {
  EnsureSourceEditForFormat();
  if (!edit_ || !PathLooksMarkdown()) {
    return;
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"prefixLine", L"{\"prefix\":\"- \"}");
    return;
  }
  if (wysiwyg_) {
    web_.EvalScript(
        L"try{if(!window.__desknoteToolbarCommand||!window.__desknoteToolbarCommand(\"无序列表\")){"
        L"if(window.__desknoteSourceMode&&window.__desknoteSourceMode(true))"
        L"window.__desknoteSourceCommand(\"prefixLine\",{\"prefix\":\"- \"});}}"
        L"catch(e){}");
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  const int line =
      static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const LONG start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line, 0));
  CHARRANGE at{start, start};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&at));
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(L"- "));
  MarkDirty();
}

void NotesWindow::InsertMdQuote() {
  EnsureSourceEditForFormat();
  if (!edit_ || !PathLooksMarkdown()) {
    return;
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"prefixLine", L"{\"prefix\":\"> \"}");
    return;
  }
  if (wysiwyg_) {
    web_.EvalScript(
        L"try{if(!window.__desknoteToolbarCommand||!window.__desknoteToolbarCommand(\"引用\")){"
        L"if(window.__desknoteSourceMode&&window.__desknoteSourceMode(true))"
        L"window.__desknoteSourceCommand(\"prefixLine\",{\"prefix\":\"> \"});}}"
        L"catch(e){}");
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  const int line =
      static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const LONG start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line, 0));
  CHARRANGE at{start, start};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&at));
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(L"> "));
  MarkDirty();
}

void NotesWindow::InsertMdHorizontalRule() {
  EnsureSourceEditForFormat();
  if (!edit_ || !PathLooksMarkdown()) {
    return;
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"insert", L"{\"text\":\"\\n---\\n\"}");
    return;
  }
  if (wysiwyg_) {
    web_.EvalScript(
        L"try{if(!window.__desknoteToolbarCommand||!window.__desknoteToolbarCommand(\"分割线\")){"
        L"var api=window.__desknoteGetEditorApi&&window.__desknoteGetEditorApi();"
        L"if(api)api.insertText(\"\\n---\\n\");}}catch(e){}");
    return;
  }
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(L"\r\n---\r\n"));
  MarkDirty();
}

void NotesWindow::InsertDateTime() {
  EnsureSourceEditForFormat();
  if (!edit_) {
    return;
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t buf[64];
  swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"insert", std::wstring(L"{\"text\":\"") +
                                     JsonEscLib(buf) + L"\"}");
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown()) {
    web_.EvalScript(
        std::wstring(L"try{var api=window.__desknoteGetEditorApi&&window.__desknoteGetEditorApi();"
                     L"if(api)api.insertText(\"") + JsonEscLib(buf) +
        L"\");}catch(e){}");
    return;
  }
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(buf));
  MarkDirty();
}

bool NotesWindow::TryContinueMarkdownList() {
  if (!edit_ || !PathLooksMarkdown()) {
    return false;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  if (cr.cpMin != cr.cpMax) {
    return false;  // Selection: let default replace with newline.
  }
  const int line =
      static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const LONG line_start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line, 0));
  const int line_len =
      static_cast<int>(SendMessageW(edit_, EM_LINELENGTH, line_start, 0));
  if (line_len <= 0 || line_len > 512) {
    return false;
  }
  // EM_GETLINE: first WORD of buffer = capacity in TCHARs.
  std::wstring raw(static_cast<size_t>(line_len) + 2, L'\0');
  *reinterpret_cast<WORD*>(raw.data()) = static_cast<WORD>(line_len + 1);
  const int got = static_cast<int>(
      SendMessageW(edit_, EM_GETLINE, line, reinterpret_cast<LPARAM>(raw.data())));
  if (got <= 0) {
    return false;
  }
  raw.resize(static_cast<size_t>(got));
  // Trim CR/LF if present.
  while (!raw.empty() && (raw.back() == L'\r' || raw.back() == L'\n')) {
    raw.pop_back();
  }
  // Match leading indent + list marker: -, *, +, 1. / - [ ] / - [x]
  size_t i = 0;
  while (i < raw.size() && (raw[i] == L' ' || raw[i] == L'\t')) {
    ++i;
  }
  const std::wstring indent = raw.substr(0, i);
  std::wstring marker;
  if (i < raw.size() &&
      (raw[i] == L'-' || raw[i] == L'*' || raw[i] == L'+')) {
    marker.push_back(raw[i++]);
    if (i + 4 <= raw.size() && raw[i] == L' ' && raw[i + 1] == L'[' &&
        (raw[i + 2] == L' ' || raw[i + 2] == L'x' || raw[i + 2] == L'X') &&
        raw[i + 3] == L']') {
      marker += L" [ ]";  // New checkbox always unchecked.
      i += 4;
    }
    if (i < raw.size() && raw[i] == L' ') {
      ++i;
    } else if (marker.size() == 1) {
      return false;
    }
  } else if (i < raw.size() && raw[i] >= L'0' && raw[i] <= L'9') {
    size_t j = i;
    while (j < raw.size() && raw[j] >= L'0' && raw[j] <= L'9') {
      ++j;
    }
    if (j < raw.size() && raw[j] == L'.') {
      // Continue with next number.
      int n = 0;
      for (size_t k = i; k < j; ++k) {
        n = n * 10 + (raw[k] - L'0');
      }
      marker = std::to_wstring(n + 1) + L".";
      i = j + 1;
      if (i < raw.size() && raw[i] == L' ') {
        ++i;
      } else {
        return false;
      }
    } else {
      return false;
    }
  } else {
    return false;
  }
  const std::wstring content = raw.substr(i);
  // Empty item → exit list (delete marker on this line).
  bool only_ws = true;
  for (wchar_t ch : content) {
    if (ch != L' ' && ch != L'\t') {
      only_ws = false;
      break;
    }
  }
  if (only_ws) {
    CHARRANGE whole{line_start, cr.cpMin};
    SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&whole));
    SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
    MarkDirty();
    return true;
  }
  std::wstring insert = L"\r\n";
  insert += indent;
  insert += marker;
  insert += L" ";
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(insert.c_str()));
  MarkDirty();
  return true;
}

void NotesWindow::InsertSoftLineBreak() {
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"insert", L"{\"text\":\"\\n\"}");
    return;
  }
  // WYSIWYG: Toast maps Shift-Enter→Enter; host steals key and runs JS.
  if (wysiwyg_ && web_.Available()) {
    web_.EvalScript(
        L"try{window.__desknoteSoftBreak&&window.__desknoteSoftBreak()}"
        L"catch(e){}");
    MarkDirty();
    return;
  }
  if (!edit_) {
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  // Notepad-class: leave text after the caret on this line. Open a blank line
  // below and park the caret at the same *visual* X (YaHei / CJK — char
  // count spaces do not line up).
  const LONG line =
      static_cast<LONG>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const LONG line_start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line, 0));
  const LRESULT caret_lr =
      SendMessageW(edit_, EM_POSFROMCHAR, static_cast<WPARAM>(cr.cpMin), 0);
  const int target_x = static_cast<short>(LOWORD(caret_lr));
  LONG line_len = static_cast<LONG>(
      SendMessageW(edit_, EM_LINELENGTH, static_cast<WPARAM>(line_start), 0));
  if (line_len < 0) {
    line_len = 0;
  }
  LONG insert_at = line_start + line_len;
  const LONG next_line =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line + 1, 0));
  if (next_line > line_start && insert_at > next_line) {
    insert_at = next_line;
  }
  if (next_line < 0) {
    GETTEXTLENGTHEX gtl{};
    gtl.flags = GTL_DEFAULT | GTL_PRECISE | GTL_NUMCHARS;
    gtl.codepage = 1200;
    const LONG total = static_cast<LONG>(SendMessageW(
        edit_, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&gtl), 0));
    if (total > insert_at) {
      insert_at = total;
    }
  }
  CHARRANGE at{insert_at, insert_at};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&at));
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"\r\n"));
  CHARRANGE now{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&now));
  const LRESULT line_lr =
      SendMessageW(edit_, EM_POSFROMCHAR, static_cast<WPARAM>(now.cpMin), 0);
  const int start_x = static_cast<short>(LOWORD(line_lr));
  int space_cx = 8;
  if (HDC hdc = GetDC(edit_)) {
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(edit_, WM_GETFONT, 0, 0));
    HGDIOBJ old = font ? SelectObject(hdc, font) : nullptr;
    SIZE sz{};
    if (GetTextExtentPoint32W(hdc, L" ", 1, &sz) && sz.cx > 0) {
      space_cx = sz.cx;
    }
    if (old) {
      SelectObject(hdc, old);
    }
    ReleaseDC(edit_, hdc);
  }
  int n = 0;
  if (space_cx > 0 && target_x > start_x) {
    n = (target_x - start_x + space_cx / 2) / space_cx;
  }
  if (n > 200) {
    n = 200;
  }
  if (n > 0) {
    const std::wstring pad(static_cast<size_t>(n), L' ');
    SendMessageW(edit_, EM_REPLACESEL, TRUE,
                 reinterpret_cast<LPARAM>(pad.c_str()));
  }
  SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
  SetFocus(edit_);
  MarkDirty();
}

void NotesWindow::HandleEditContextMenu(POINT screen_pt) {
  if (!edit_) {
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  const bool has_sel = cr.cpMin != cr.cpMax;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, kEditCtxUndo, L"撤销\tCtrl+Z");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (has_sel ? MF_ENABLED : MF_GRAYED), kEditCtxCut,
              L"剪切\tCtrl+X");
  AppendMenuW(m, MF_STRING | (has_sel ? MF_ENABLED : MF_GRAYED), kEditCtxCopy,
              L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING, kEditCtxPaste, L"粘贴\tCtrl+V");
  AppendMenuW(m, MF_STRING, kEditCtxSelectAll, L"全选\tCtrl+A");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

  HMENU exp = CreatePopupMenu();
  AppendMenuW(exp, MF_STRING, kTabExportWord, L"Word 文档 (*.docx)…");
  AppendMenuW(exp, MF_STRING, kTabExportPdf, L"PDF 文档 (*.pdf)…");
  AppendMenuW(exp, MF_STRING, kTabExportHtml, L"HTML 网页 (*.html)…");
  AppendMenuW(exp, MF_STRING, kTabExportMd, L"Markdown (含图片) (*.md)…");
  AppendMenuW(exp, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(exp, MF_STRING, kTabExport, L"更多导出选项…");
  AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(exp), L"导出");

  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, kEditCtxFind, L"查找…\tCtrl+F");
  AppendMenuW(m, MF_STRING, kEditCtxGoto, L"转到行…\tCtrl+G");
  const int cmd =
      TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, screen_pt.x, screen_pt.y,
                     0, hwnd_, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case kEditCtxUndo:
      SendMessageW(edit_, EM_UNDO, 0, 0);
      break;
    case kEditCtxCut:
      SendMessageW(edit_, WM_CUT, 0, 0);
      MarkDirty();
      break;
    case kEditCtxCopy:
      SendMessageW(edit_, WM_COPY, 0, 0);
      break;
    case kEditCtxPaste:
      if (!SmartPaste()) {
        SendMessageW(edit_, WM_PASTE, 0, 0);
      }
      break;
    case kEditCtxSelectAll:
      SendMessageW(edit_, EM_SETSEL, 0, -1);
      break;
    case kTabExportWord:
      ExportWord(path_);
      break;
    case kTabExportPdf:
      ExportPdf(path_);
      break;
    case kTabExportHtml:
      ExportHtml(path_);
      break;
    case kTabExportMd:
      ExportMarkdown(path_);
      break;
    case kTabExport:
      ExportNoteWithAssets(path_);
      break;
    case kEditCtxFind:
      ShowFind(false);
      break;
    case kEditCtxGoto:
      PromptGotoLine();
      break;
    default:
      break;
  }
}

void NotesWindow::HandleWysiwygContextMenu(POINT screen_pt, bool has_sel) {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, kEditCtxUndo, L"撤销\tCtrl+Z");
  AppendMenuW(m, MF_STRING, kEditCtxRedo, L"重做\tCtrl+Y");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (has_sel ? MF_ENABLED : MF_GRAYED), kEditCtxCut,
              L"剪切\tCtrl+X");
  AppendMenuW(m, MF_STRING | (has_sel ? MF_ENABLED : MF_GRAYED), kEditCtxCopy,
              L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING, kEditCtxPaste, L"粘贴\tCtrl+V");
  AppendMenuW(m, MF_STRING, kEditCtxSelectAll, L"全选\tCtrl+A");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

  HMENU exp = CreatePopupMenu();
  AppendMenuW(exp, MF_STRING, kTabExportWord, L"Word 文档 (*.docx)…");
  AppendMenuW(exp, MF_STRING, kTabExportPdf, L"PDF 文档 (*.pdf)…");
  AppendMenuW(exp, MF_STRING, kTabExportHtml, L"HTML 网页 (*.html)…");
  AppendMenuW(exp, MF_STRING, kTabExportMd, L"Markdown (含图片) (*.md)…");
  AppendMenuW(exp, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(exp, MF_STRING, kTabExport, L"更多导出选项…");
  AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(exp), L"导出");

  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, kEditCtxFind, L"查找与替换…\tCtrl+F");

  const int cmd =
      TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, screen_pt.x, screen_pt.y,
                     0, hwnd_, nullptr);
  DestroyMenu(m);

  switch (cmd) {
    case kEditCtxUndo:
      web_.ExecCommand(L"undo");
      break;
    case kEditCtxRedo:
      web_.ExecCommand(L"redo");
      break;
    case kEditCtxCut:
      web_.ExecCommand(L"cut");
      break;
    case kEditCtxCopy:
      web_.ExecCommand(L"copy");
      break;
    case kEditCtxPaste:
      web_.ExecCommand(L"paste");
      break;
    case kEditCtxSelectAll:
      web_.ExecCommand(L"selectAll");
      break;
    case kTabExportWord:
      ExportWord(path_);
      break;
    case kTabExportPdf:
      ExportPdf(path_);
      break;
    case kTabExportHtml:
      ExportHtml(path_);
      break;
    case kTabExportMd:
      ExportMarkdown(path_);
      break;
    case kTabExport:
      ExportNoteWithAssets(path_);
      break;
    case kEditCtxFind:
      ShowFind(false);
      break;
    default:
      break;
  }
}

void NotesWindow::ReorderTab(int from, int to) {
  if (from < 0 || to < 0 || from == to ||
      from >= static_cast<int>(tab_paths_.size()) ||
      to >= static_cast<int>(tab_paths_.size())) {
    return;
  }
  EnsureTabStates();
  const std::wstring path = tab_paths_[static_cast<size_t>(from)];
  tab_paths_.erase(tab_paths_.begin() + from);
  tab_paths_.insert(tab_paths_.begin() + to, path);
  if (from < static_cast<int>(tab_states_.size()) &&
      to <= static_cast<int>(tab_states_.size())) {
    TabState st = tab_states_[static_cast<size_t>(from)];
    tab_states_.erase(tab_states_.begin() + from);
    tab_states_.insert(tab_states_.begin() + to, st);
  }
  if (tab_index_ == from) {
    tab_index_ = to;
  } else if (from < tab_index_ && to >= tab_index_) {
    --tab_index_;
  } else if (from > tab_index_ && to <= tab_index_) {
    ++tab_index_;
  }
  RebuildTabControl();
  // Keep pinned tabs left after drag (Python _normalize_pin_order).
  ApplyPinnedTabOrder();
  // 顶部页签拖拽后同步左侧栏自定义顺序，保持两边顺序一致。
  {
    std::vector<std::wstring> online_ord;
    std::vector<std::wstring> local_ord;
    for (const auto& tp : tab_paths_) {
      if (tp.empty() || IsVaultAccountsNotePath(tp)) {
        continue;
      }
      const std::wstring key = NormalizePathKey(tp);
      if (IsOnlineNotePath(tp) || PathIsCloudSynced(tp)) {
        online_ord.push_back(key);
      } else {
        local_ord.push_back(key);
      }
    }
    auto merge_drag_order = [&](const std::wstring& sec_key,
                                const std::vector<std::wstring>& open_seq) {
      if (open_seq.empty()) return;
      std::vector<std::wstring> next = open_seq;
      auto it = sidebar_order_.find(sec_key);
      if (it != sidebar_order_.end()) {
        for (const auto& old_k : it->second) {
          const std::wstring nk = NormalizePathKey(old_k);
          bool exists = false;
          for (const auto& x : next) {
            if (_wcsicmp(x.c_str(), nk.c_str()) == 0) {
              exists = true;
              break;
            }
          }
          if (!exists) {
            next.push_back(nk);
          }
        }
      }
      sidebar_order_[sec_key] = std::move(next);
    };
    merge_drag_order(L"__rail:online__", online_ord);
    merge_drag_order(L"__rail:local__", local_ord);
    PersistSidebarOrder();
  }
  PersistTabs();
  PushLibraryRailState(false);
}

void NotesWindow::HandleTabContextMenu(int index, POINT screen_pt) {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size())) {
    return;
  }
  const std::wstring path = tab_paths_[static_cast<size_t>(index)];
  const bool vault = IsVaultAccountsNotePath(path);
  const bool locked = PathIsLocked(path);
  HMENU m = CreatePopupMenu();
  if (!vault) {
    AppendMenuW(m, MF_STRING, kTabClose, L"关闭");
  }
  AppendMenuW(m, MF_STRING, kTabCloseOthers, L"关闭其他页签");
  AppendMenuW(m, MF_STRING, kTabCloseRight, L"关闭右侧页签");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  if (!vault) {
    AppendMenuW(m, MF_STRING, kTabRename, L"重命名");
    HMENU exp = CreatePopupMenu();
    AppendMenuW(exp, MF_STRING, kTabExportWord, L"Word 文档 (*.docx)…");
    AppendMenuW(exp, MF_STRING, kTabExportPdf, L"PDF 文档 (*.pdf)…");
    AppendMenuW(exp, MF_STRING, kTabExportHtml, L"HTML 网页 (*.html)…");
    AppendMenuW(exp, MF_STRING, kTabExportMd, L"Markdown (含图片) (*.md)…");
    AppendMenuW(exp, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(exp, MF_STRING, kTabExport, L"更多导出选项…");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(exp), L"导出");

    AppendMenuW(m, MF_STRING, kTabPin,
                PathIsPinned(path) ? L"取消置顶" : L"置顶");
    AppendMenuW(m, MF_STRING, kTabLock, locked ? L"解锁" : L"锁定");
  }
  AppendMenuW(m, MF_STRING, kTabReveal, L"打开文件所在目录");
  AppendMenuW(m, MF_STRING, kTabCopyPath, L"复制路径");
  // Locked (含账号库): 不显示「删除」.
  if (!locked) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kTabDelete, L"删除");
  }
  const int cmd =
      TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, screen_pt.x, screen_pt.y,
                     0, hwnd_, nullptr);
  DestroyMenu(m);
  if (cmd == kTabClose) {
    CloseTabOnlyAt(index);
  } else if (cmd == kTabCloseOthers) {
    CloseOtherTabs(index);
  } else if (cmd == kTabCloseRight) {
    CloseTabsToTheRight(index);
  } else if (cmd == kTabPin) {
    TogglePinPath(path);  // RebuildTabControl inside TogglePinPath
  } else if (cmd == kTabLock) {
    ToggleLockPath(path);
  } else if (cmd == kTabReveal) {
    RevealPathInExplorer(path);
  } else if (cmd == kTabCopyPath) {
    std::wstring copy = path;
    HealRetargetPath(&copy);
    CopyPathToClipboard(copy);
  } else if (cmd == kTabRename) {
    RenameTabAt(index);
  } else if (cmd == kTabExportWord) {
    ExportWord(path);
  } else if (cmd == kTabExportPdf) {
    ExportPdf(path);
  } else if (cmd == kTabExportHtml) {
    ExportHtml(path);
  } else if (cmd == kTabExportMd) {
    ExportMarkdown(path);
  } else if (cmd == kTabExport) {
    ExportNoteWithAssets(path);
  } else if (cmd == kTabDelete) {
    DeleteAndCloseTabAt(index, true);
  }
}

void NotesWindow::RenameTabAt(int index) {
  if (index < 0 || index >= static_cast<int>(tab_paths_.size())) {
    return;
  }
  if (IsLockedAccountsTab(index)) {
    NotifyAccountsTabLocked();
    return;
  }
  const std::wstring path = tab_paths_[static_cast<size_t>(index)];
  if (path.empty()) {
    return;
  }
  if (IsOnlineNotePath(path)) {
    RenameOnlineNote(OnlineNoteIdFromPath(path), NoteDisplayName(path, false));
    return;
  }
  std::wstring name = path;
  const size_t slash = path.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    name = path.substr(slash + 1);
  }
  const size_t dot = name.find_last_of(L'.');
  const std::wstring stem =
      dot == std::wstring::npos ? name : name.substr(0, dot);
  const std::wstring new_stem =
      PromptText(hwnd_, L"重命名", L"新名称：", stem);
  if (!new_stem.empty()) {
    ApplySidebarRename(path, new_stem);
  }
}

std::wstring NotesWindow::EditTextCpAligned() const {
  if (!edit_) {
    return {};
  }
  GETTEXTLENGTHEX tl{};
  tl.flags = GTL_DEFAULT | GTL_NUMCHARS;
  tl.codepage = 1200;
  const LRESULT n =
      SendMessageW(edit_, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&tl), 0);
  if (n <= 0) {
    return {};
  }
  std::wstring wide(static_cast<size_t>(n) + 1, L'\0');
  GETTEXTEX gt{};
  gt.cb = static_cast<DWORD>((n + 1) * sizeof(wchar_t));
  gt.flags = GT_DEFAULT;
  gt.codepage = 1200;
  SendMessageW(edit_, EM_GETTEXTEX, reinterpret_cast<WPARAM>(&gt),
               reinterpret_cast<LPARAM>(wide.data()));
  wide.resize(static_cast<size_t>(n));
  return wide;
}

std::wstring NotesWindow::CurrentPlainText() const {
  // Toast body + native title compose the on-disk markdown in WYSIWYG.
  if (wysiwyg_ && web_.Ready()) {
    std::wstring composed =
        ComposeMarkdownWithNativeTitle(web_.CachedMarkdown());
    // Prefer RichEdit when Toast cache is still the empty boot seed.
    // Only before any user edit: once dirty, an empty composed document
    // is the user's intentional clear and the stale staging buffer must
    // not resurrect the old content (export/word-count paths read here).
    if (!dirty_ && LooksLikeEmptyMarkdownSeed(composed) && edit_) {
      const int len = GetWindowTextLengthW(edit_);
      if (len > 0) {
        std::wstring wide(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(edit_, wide.data(), len + 1);
        wide.resize(static_cast<size_t>(len));
        if (!LooksLikeEmptyMarkdownSeed(wide)) {
          return ComposeMarkdownWithNativeTitle(wide);
        }
      }
    }
    return composed;
  }
  if (!edit_) {
    return {};
  }
  const int len = GetWindowTextLengthW(edit_);
  std::wstring wide(static_cast<size_t>(len) + 1, L'\0');
  GetWindowTextW(edit_, wide.data(), len + 1);
  wide.resize(static_cast<size_t>(len));
  if (wysiwyg_) {
    return ComposeMarkdownWithNativeTitle(wide);
  }
  return wide;
}

void NotesWindow::PreviewMarkdown() {
  Save();
  const bool is_md =
      (path_.size() >= 3 &&
       _wcsicmp(path_.c_str() + path_.size() - 3, L".md") == 0) ||
      (path_.size() >= 4 &&
       _wcsicmp(path_.c_str() + path_.size() - 4, L".txt") == 0) ||
      (path_.size() >= 9 &&
       _wcsicmp(path_.c_str() + path_.size() - 9, L".markdown") == 0);
  if (is_md && path_.find(L".rtf") == std::wstring::npos) {
    if (PreviewMarkdownFile(hwnd_, path_)) {
      return;
    }
  }
  PreviewMarkdownText(hwnd_, CurrentPlainText(), L"便签预览", NoteBaseDir());
}

bool NotesWindow::ExportDestinationBlocked(const std::wstring& dst,
                                           const std::wstring& note_path) {
  // AUDIT2 P0-2: the save dialog happily lets the user pick the source
  // note itself (e.g. export Word, choose the original .md via "all
  // files"); every export path then truncates/replaces that file with
  // binary or rewritten content. Refuse when the destination is the
  // source note or any other open tab's file — identity, not spelling,
  // so hard links / junctions / 8.3 names are caught too.
  std::vector<std::wstring> candidates;
  if (!note_path.empty() && !IsOnlineNotePath(note_path)) {
    candidates.push_back(note_path);
  }
  if (!path_.empty() && !IsOnlineNotePath(path_)) {
    candidates.push_back(path_);
  }
  for (const auto& tab : tab_paths_) {
    if (!tab.empty() && !IsOnlineNotePath(tab)) {
      candidates.push_back(tab);
    }
  }
  for (const auto& cand : candidates) {
    if (SameFileOnDisk(dst, cand)) {
      MistAlert(hwnd_, L"导出",
                (L"导出目标与源笔记（或已打开的笔记）是同一文件，"
                 L"已取消导出，以免覆盖原笔记。\n\n目标：\n" +
                 dst + L"\n\n请选择其他文件名或位置。")
                    .c_str(),
                MistMsgTone::Warn);
      return true;
    }
  }
  return false;
}

bool NotesWindow::ExportNoteWithAssets(const std::wstring& note_path,
                                      const std::wstring& default_ext) {
  if (note_path.empty()) {
    return false;
  }
  std::wstring title = NoteDisplayName(note_path, false);
  if (title.empty()) {
    title = L"未命名笔记";
  }
  std::wstring base_dir;
  if (IsOnlineNotePath(note_path)) {
    base_dir = OnlineAssetsBaseDirFor(NoteCloudCurrentAccount());
  } else {
    base_dir = DirOfPath(note_path);
    if (base_dir.empty() || base_dir == L".") {
      base_dir = NoteBaseDir();
    }
  }
  if (base_dir.empty()) {
    base_dir = NotesLibraryDir(true);
  }

  std::wstring md_text;
  const bool is_current = (!path_.empty() && _wcsicmp(NormalizePathKey(path_).c_str(),
                                                      NormalizePathKey(note_path).c_str()) == 0);
  if (is_current) {
    if (wysiwyg_ && web_.Ready() && !SyncFromWysiwyg()) {
      // Pull timed out: exporting the staging/cache copy would silently
      // export an older version than the page shows (AUDIT2/3).
      MistAlert(hwnd_, L"导出",
                L"编辑器未响应，导出已取消，以免导出旧版内容。\n"
                L"请稍候重试，或先保存笔记再导出。",
                MistMsgTone::Warn);
      return false;
    }
    md_text = CurrentPlainText();
  } else {
    // Non-current tab / library file: the disk copy is the saved version
    // (tab switch saves the outgoing tab, and a failed save now blocks
    // the switch unless the user discards). A read/decode failure must
    // abort instead of exporting a blank document as success.
    if (IsOnlineNotePath(note_path)) {
      const int id = OnlineNoteIdFromPath(note_path);
      auto it = online_body_cache_.find(id);
      if (it != online_body_cache_.end()) {
        md_text = it->second.body;
      } else {
        // Do not block the UI thread on a network fetch here: VaultHttpGetNote
        // retries with blocking sleeps (worst case tens of seconds) and export
        // runs synchronously on the UI thread. If the body is not cached yet,
        // ask the user to open the note first (opening fills the cache in the
        // background). Exporting an empty body would silently produce a blank
        // document.
        MistAlert(hwnd_, L"导出", L"云端笔记正文尚未加载。请先打开该笔记，稍候再导出。",
                  MistMsgTone::Info);
        return false;
      }
    } else {
      std::string bytes;
      TextFileEncoding enc = TextFileEncoding::Utf8;
      if (!ReadBinaryFile(note_path, &bytes) ||
          !DecodeTextFileBytes(bytes, &md_text, &enc)) {
        MistAlert(hwnd_, L"导出失败",
                  (L"无法读取笔记文件，导出已取消：\n" + note_path).c_str(),
                  MistMsgTone::Danger);
        return false;
      }
    }
  }

  std::wstring safe_name = title;
  for (auto& ch : safe_name) {
    if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
        ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
      ch = L'_';
    }
  }
  if (safe_name.size() >= 3 && _wcsicmp(safe_name.c_str() + safe_name.size() - 3, L".md") == 0) {
    safe_name.resize(safe_name.size() - 3);
  } else if (safe_name.size() >= 9 && _wcsicmp(safe_name.c_str() + safe_name.size() - 9, L".markdown") == 0) {
    safe_name.resize(safe_name.size() - 9);
  } else if (safe_name.size() >= 4 && _wcsicmp(safe_name.c_str() + safe_name.size() - 4, L".txt") == 0) {
    safe_name.resize(safe_name.size() - 4);
  }
  if (safe_name.empty()) {
    safe_name = L"未命名笔记";
  }

  std::wstring def_ext = default_ext.empty() ? L"docx" : default_ext;
  if (!def_ext.empty() && def_ext[0] == L'.') {
    def_ext = def_ext.substr(1);
  }

  DWORD filter_index = 1;
  if (_wcsicmp(def_ext.c_str(), L"pdf") == 0) {
    filter_index = 2;
  } else if (_wcsicmp(def_ext.c_str(), L"md") == 0) {
    filter_index = 3;
  } else if (_wcsicmp(def_ext.c_str(), L"html") == 0 || _wcsicmp(def_ext.c_str(), L"htm") == 0) {
    filter_index = 4;
  } else if (_wcsicmp(def_ext.c_str(), L"txt") == 0) {
    filter_index = 5;
  }

  // 32768: a deep export directory must not be silently truncated by
  // the dialog buffer (AUDIT4 P1-6; same size as the open dialog).
  std::vector<wchar_t> file_buf(32768, L'\0');
  wcsncpy_s(file_buf.data(), file_buf.size(),
            (safe_name + L"." + def_ext).c_str(), _TRUNCATE);

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFilter =
      L"Word 文档 (*.docx)\0*.docx\0"
      L"PDF 文档 (*.pdf)\0*.pdf\0"
      L"Markdown 文档 (包含图片资源) (*.md)\0*.md\0"
      L"单文件网页 (含内嵌图片) (*.html)\0*.html\0"
      L"纯文本 (*.txt)\0*.txt\0"
      L"所有文件 (*.*)\0*.*\0";
  ofn.lpstrFile = file_buf.data();
  ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
  ofn.nFilterIndex = filter_index;
  ofn.lpstrDefExt = def_ext.c_str();
  if (!GetSaveFileNameW(&ofn)) {
    return false;
  }

  const std::wstring dst_file = file_buf.data();
  if (ExportDestinationBlocked(dst_file, note_path)) {
    return false;
  }
  const std::wstring dst_dir = DirOfPath(dst_file);

  struct ImgEntry {
    std::wstring original_src;
    std::wstring disk_path;
    std::wstring leaf_name;
    bool exists = false;
  };
  std::vector<ImgEntry> images;

  auto probe_disk_path = [&](const std::wstring& src) -> std::wstring {
    if (src.empty() || src.rfind(L"http://", 0) == 0 || src.rfind(L"https://", 0) == 0 ||
        src.rfind(L"data:", 0) == 0 || src[0] == L'#') {
      return L"";
    }
    std::wstring s = src;
    if (s.rfind(L"file:///", 0) == 0) {
      s = s.substr(8);
      for (auto& c : s) if (c == L'/') c = L'\\';
    }
    std::wstring norm = s;
    for (auto& c : norm) if (c == L'/') c = L'\\';

    // Containment (AUDIT3 P1-4): only images inside the note's directory
    // or the library assets dir may be embedded/copied into an export.
    // Absolute paths, ../ escapes and file:/// references elsewhere are
    // dropped, so an untrusted note cannot exfiltrate local files through
    // a shared export.
    const std::wstring lib_assets =
        JoinPath(NotesLibraryDir(false), L"assets");
    const std::vector<std::wstring> allowed_dirs = {base_dir, lib_assets};
    auto accept = [&](const std::wstring& cand) {
      return ipcguard::ExistingImageWithinDirs(cand, allowed_dirs);
    };
    if (norm.size() >= 2 && norm[1] == L':') {
      if (accept(norm)) {
        return norm;
      }
    }
    std::wstring p1 = JoinPath(base_dir, norm);
    if (accept(p1)) {
      return p1;
    }
    size_t sl = norm.find_last_of(L"\\/");
    std::wstring leaf = (sl == std::wstring::npos) ? norm : norm.substr(sl + 1);
    std::wstring p2 = JoinPath(JoinPath(base_dir, L"assets"), leaf);
    if (accept(p2)) {
      return p2;
    }
    std::wstring p3 = JoinPath(lib_assets, leaf);
    if (accept(p3)) {
      return p3;
    }
    return L"";
  };

  size_t pos = 0;
  while ((pos = md_text.find(L"![", pos)) != std::wstring::npos) {
    size_t alt_end = md_text.find(L"]", pos + 2);
    if (alt_end != std::wstring::npos && alt_end + 1 < md_text.size() && md_text[alt_end + 1] == L'(') {
      size_t src_end = md_text.find(L")", alt_end + 2);
      if (src_end != std::wstring::npos) {
        std::wstring raw_src = md_text.substr(alt_end + 2, src_end - (alt_end + 2));
        size_t sp = raw_src.find(L' ');
        if (sp != std::wstring::npos) {
          raw_src = raw_src.substr(0, sp);
        }
        while (!raw_src.empty() && (raw_src.front() == L' ' || raw_src.front() == L'<' || raw_src.front() == L'"')) {
          raw_src.erase(raw_src.begin());
        }
        while (!raw_src.empty() && (raw_src.back() == L' ' || raw_src.back() == L'>' || raw_src.back() == L'"')) {
          raw_src.pop_back();
        }
        if (!raw_src.empty()) {
          bool already = false;
          for (const auto& im : images) {
            if (im.original_src == raw_src) { already = true; break; }
          }
          if (!already) {
            ImgEntry e;
            e.original_src = raw_src;
            e.disk_path = probe_disk_path(raw_src);
            if (!e.disk_path.empty()) {
              e.exists = true;
              size_t sl = e.disk_path.find_last_of(L"\\/");
              e.leaf_name = (sl == std::wstring::npos) ? e.disk_path : e.disk_path.substr(sl + 1);
            }
            images.push_back(e);
          }
        }
        pos = src_end + 1;
        continue;
      }
    }
    pos += 2;
  }

  pos = 0;
  while ((pos = md_text.find(L"<img", pos)) != std::wstring::npos) {
    size_t tag_end = md_text.find(L">", pos + 4);
    if (tag_end == std::wstring::npos) break;
    size_t src_pos = md_text.find(L"src=", pos);
    if (src_pos != std::wstring::npos && src_pos < tag_end) {
      wchar_t q = md_text[src_pos + 4];
      if (q == L'"' || q == L'\'') {
        size_t val_end = md_text.find(q, src_pos + 5);
        if (val_end != std::wstring::npos && val_end < tag_end) {
          std::wstring raw_src = md_text.substr(src_pos + 5, val_end - (src_pos + 5));
          if (!raw_src.empty()) {
            bool already = false;
            for (const auto& im : images) {
              if (im.original_src == raw_src) { already = true; break; }
            }
            if (!already) {
              ImgEntry e;
              e.original_src = raw_src;
              e.disk_path = probe_disk_path(raw_src);
              if (!e.disk_path.empty()) {
                e.exists = true;
                size_t sl = e.disk_path.find_last_of(L"\\/");
                e.leaf_name = (sl == std::wstring::npos) ? e.disk_path : e.disk_path.substr(sl + 1);
              }
              images.push_back(e);
            }
          }
        }
      }
    }
    pos = tag_end + 1;
  }

  const bool is_docx = (dst_file.size() >= 5 && _wcsicmp(dst_file.c_str() + dst_file.size() - 5, L".docx") == 0) ||
                       (dst_file.size() >= 4 && _wcsicmp(dst_file.c_str() + dst_file.size() - 4, L".doc") == 0);
  const bool is_pdf = (dst_file.size() >= 4 && _wcsicmp(dst_file.c_str() + dst_file.size() - 4, L".pdf") == 0);
  const bool is_html = (dst_file.size() >= 5 && _wcsicmp(dst_file.c_str() + dst_file.size() - 5, L".html") == 0) ||
                       (dst_file.size() >= 4 && _wcsicmp(dst_file.c_str() + dst_file.size() - 4, L".htm") == 0);

  int images_copied = 0;
  // Export honesty (AUDIT2/3 导出谎报): every local image reference ends
  // up either counted in images_copied or listed here with a reason; the
  // completion report is a warning naming them, never a bare 导出成功.
  // Remote/data: references stay valid as-is in md/html/pdf exports, so
  // they are neither copied nor failures there.
  std::vector<std::wstring> image_failures;
  auto note_image_failure = [&](const std::wstring& src,
                                const wchar_t* reason) {
    image_failures.push_back(src + L"（" + reason + L"）");
  };
  auto is_remote_or_data = [](const std::wstring& src) {
    return src.rfind(L"http://", 0) == 0 || src.rfind(L"https://", 0) == 0 ||
           src.rfind(L"data:", 0) == 0;
  };
  auto failures_text = [&]() {
    std::wstring out;
    const size_t cap = 10;
    for (size_t i = 0; i < image_failures.size() && i < cap; ++i) {
      out += L"\n· " + image_failures[i];
    }
    if (image_failures.size() > cap) {
      out += L"\n· 等共 " + std::to_wstring(image_failures.size()) + L" 张";
    }
    return out;
  };

  if (is_docx) {
    std::wstring err;
    int docx_embedded = 0;
    int docx_missing = 0;
    if (!ExportMarkdownToDocx(md_text, safe_name, base_dir, dst_file, &err,
                              &docx_embedded, &docx_missing)) {
      MistAlert(hwnd_, L"导出失败", (L"导出 Word 文档失败：" + (err.empty() ? L"未知错误" : err)).c_str(), MistMsgTone::Danger);
      return false;
    }
    if (docx_missing > 0) {
      MistAlert(hwnd_, L"导出完成（有图片缺失）",
                (L"已导出「" + safe_name + L"」为 Word 文档，内嵌 " +
                 std::to_wstring(docx_embedded) + L" 张图片；另有 " +
                 std::to_wstring(docx_missing) +
                 L" 张图片未能内嵌（文件缺失、远程图片或不在笔记目录内），"
                 L"文档中保留为原文引用。\n\n保存位置：\n" + dst_file)
                    .c_str(),
                MistMsgTone::Warn);
    } else {
      ShowToast(L"导出成功");
    }
    ShellExecuteW(nullptr, L"open", dst_file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return true;
  } else if (is_pdf) {
    // Light-for-print on every path; guard restores + re-pushes preview.
    PdfExportThemeGuard pdf_theme_guard(*this);
    if (!preview_web_.Available()) {
      preview_web_.SetKind(NotesWebView::Kind::kViewer);
      if (!preview_web_.Create(hwnd_)) {
        MistAlert(hwnd_, L"导出失败", L"无法启动 PDF 导出（WebView2 不可用）。", MistMsgTone::Warn);
        return false;
      }
      RegisterDropOnSubtree(preview_web_.Host());
    }
    auto hide_temp_preview = [&]() {
      if (!preview_ && preview_web_.Host()) {
        preview_web_.Hide();
      }
    };
    if (!preview_web_.Ready()) {
      preview_web_.Show();
      const DWORD start = GetTickCount();
      MSG msg{};
      while (!preview_web_.Ready() && GetTickCount() - start < 5000) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            hide_temp_preview();
            return false;
          }
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
        if (!hwnd_ || !IsWindow(hwnd_)) {
          return false;
        }
        Sleep(15);
      }
    }
    if (!preview_web_.Ready()) {
      hide_temp_preview();
      MistAlert(hwnd_, L"导出失败", L"PDF 预览引擎初始化超时，请稍后重试。",
                MistMsgTone::Warn);
      return false;
    }
    preview_web_.SetPreview(md_text, base_dir);
    // 等预览真正渲染完成（mermaid 图表与图片都是异步的），超时再退回固定延时。
    // 超时仍打印，但完成报告必须明说可能缺图（AUDIT2/3 PDF 超时仍打印缺图）。
    bool render_timed_out = false;
    if (!preview_web_.WaitRendered(5000)) {
      render_timed_out = true;
      const DWORD wait_start = GetTickCount();
      MSG msg{};
      while (GetTickCount() - wait_start < 450) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            hide_temp_preview();
            return false;
          }
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
        if (!hwnd_ || !IsWindow(hwnd_)) {
          return false;
        }
        Sleep(15);
      }
    }
    std::wstring err;
    const bool printed = preview_web_.PrintToPdf(dst_file, &err);
    hide_temp_preview();
    if (!printed) {
      MistAlert(hwnd_, L"导出失败", (L"PDF 导出失败：" + (err.empty() ? L"未知错误" : err)).c_str(), MistMsgTone::Danger);
      return false;
    }
    for (const auto& im : images) {
      if (!im.exists && !is_remote_or_data(im.original_src)) {
        note_image_failure(im.original_src, L"未找到或不在笔记目录内");
      }
    }
    if (render_timed_out || !image_failures.empty()) {
      std::wstring msg = L"已导出「" + title + L"」为 PDF 文档。";
      if (render_timed_out) {
        msg += L"\n预览渲染超时，PDF 可能缺图或图表未渲染完成。";
      }
      if (!image_failures.empty()) {
        msg += L"\n以下图片未能加载：" + failures_text();
      }
      msg += L"\n\n保存位置：\n" + dst_file;
      MistAlert(hwnd_, L"导出完成（请检查）", msg.c_str(), MistMsgTone::Warn);
    } else {
      ShowToast(L"导出成功");
    }
    ShellExecuteW(nullptr, L"open", dst_file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return true;
  } else if (is_html) {
    std::wstring html_content = MarkdownToHtmlDocument(md_text, title, base_dir);
    // Replace only inside src="…" attributes: a global replace also
    // rewrote the same string appearing as ordinary body text, and
    // counted the image embedded even when nothing matched (AUDIT2/3).
    auto replace_src_attr = [](std::string& html, const std::string& uri,
                               const std::string& data_uri) -> int {
      if (uri.empty()) return 0;
      int n = 0;
      for (const char quote : {'"', '\''}) {
        const std::string from =
            std::string("src=") + quote + uri + quote;
        const std::string to =
            std::string("src=") + quote + data_uri + quote;
        size_t p = 0;
        while ((p = html.find(from, p)) != std::string::npos) {
          html.replace(p, from.size(), to);
          p += to.size();
          ++n;
        }
      }
      return n;
    };
    for (const auto& im : images) {
      if (is_remote_or_data(im.original_src)) {
        continue;  // stays a remote/data reference in the HTML
      }
      if (!im.exists || im.disk_path.empty()) {
        note_image_failure(im.original_src, L"未找到或不在笔记目录内");
        continue;
      }
      std::string bytes;
      if (!ReadBinaryFile(im.disk_path, &bytes) || bytes.empty()) {
        note_image_failure(im.original_src, L"读取失败");
        continue;
      }
      const std::wstring data_uri = L"data:" + GetImageMimeType(im.leaf_name) +
                                    L";base64," + EncodeBase64(bytes);
      const std::string raw_u8 = NarrowUtf8(im.original_src);
      const std::string data_u8 = NarrowUtf8(data_uri);
      std::string html_u8 = NarrowUtf8(html_content);
      const std::string file_uri = ResolveImageSrc(raw_u8, base_dir);
      int replaced = replace_src_attr(html_u8, file_uri, data_u8);
      replaced += replace_src_attr(html_u8, raw_u8, data_u8);
      if (replaced == 0) {
        // Converter escaped the attribute (& → &amp;): try that form too
        // before declaring the image unembedded.
        std::string esc = file_uri;
        for (size_t p = 0; (p = esc.find('&', p)) != std::string::npos;
             p += 5) {
          esc.replace(p, 1, "&amp;");
        }
        replaced = replace_src_attr(html_u8, esc, data_u8);
      }
      if (replaced == 0) {
        note_image_failure(im.original_src, L"未能内嵌到 HTML");
        continue;
      }
      html_content = WidenUtf8(html_u8);
      images_copied++;
    }

    if (!AtomicWriteUtf8File(dst_file, NarrowUtf8(html_content), false)) {
      MistAlert(hwnd_, L"导出失败", (L"写入文件失败（磁盘满或被占用）：\n" + dst_file).c_str(), MistMsgTone::Danger);
      return false;
    }
  } else {
    std::wstring target_assets_dir = JoinPath(dst_dir, L"assets");
    const bool has_local_images = [&] {
      for (const auto& im : images) {
        if (im.exists && !is_remote_or_data(im.original_src)) return true;
      }
      return false;
    }();
    if (has_local_images) {
      CreateDirectoryW(target_assets_dir.c_str(), nullptr);
    }

    std::wstring final_md = md_text;
    // leaf name → source path already placed there, so two different
    // images sharing a leaf name no longer overwrite each other.
    std::vector<std::pair<std::wstring, std::wstring>> placed;
    auto file_bytes_equal = [](const std::wstring& a,
                               const std::wstring& b) {
      std::string ba, bb;
      return ReadBinaryFile(a, &ba) && ReadBinaryFile(b, &bb) && ba == bb;
    };
    for (const auto& im : images) {
      if (is_remote_or_data(im.original_src)) {
        continue;  // remote/data reference stays valid in exported md
      }
      if (!im.exists || im.disk_path.empty()) {
        note_image_failure(im.original_src, L"未找到或不在笔记目录内");
        continue;
      }
      // Pick a target leaf that does not clobber a different image
      // (from this export or a previous one in the same folder).
      std::wstring leaf = im.leaf_name;
      std::wstring target_img = JoinPath(target_assets_dir, leaf);
      for (int n = 2;; ++n) {
        bool clash = false;
        for (const auto& [used_leaf, used_src] : placed) {
          if (_wcsicmp(used_leaf.c_str(), leaf.c_str()) == 0 &&
              _wcsicmp(NormalizePathKey(used_src).c_str(),
                       NormalizePathKey(im.disk_path).c_str()) != 0) {
            clash = true;
            break;
          }
        }
        if (!clash && GetFileAttributesW(target_img.c_str()) !=
                           INVALID_FILE_ATTRIBUTES &&
            _wcsicmp(NormalizePathKey(im.disk_path).c_str(),
                     NormalizePathKey(target_img).c_str()) != 0 &&
            !file_bytes_equal(im.disk_path, target_img)) {
          clash = true;  // existing different file with this name
        }
        if (!clash) break;
        const size_t dot = im.leaf_name.find_last_of(L'.');
        leaf = (dot == std::wstring::npos)
                   ? im.leaf_name + L"-" + std::to_wstring(n)
                   : im.leaf_name.substr(0, dot) + L"-" +
                         std::to_wstring(n) + im.leaf_name.substr(dot);
        target_img = JoinPath(target_assets_dir, leaf);
      }
      bool copied = false;
      if (SameFileOnDisk(target_img, note_path)) {
        note_image_failure(im.original_src, L"目标与源笔记同名，未复制");
        continue;
      }
      if (_wcsicmp(NormalizePathKey(im.disk_path).c_str(),
                   NormalizePathKey(target_img).c_str()) == 0 ||
          file_bytes_equal(im.disk_path, target_img)) {
        copied = true;  // already in place with identical bytes
      } else if (CopyFileW(im.disk_path.c_str(), target_img.c_str(),
                           FALSE)) {
        copied = true;
      }
      if (!copied) {
        note_image_failure(im.original_src, L"复制到 assets 失败");
        continue;
      }
      placed.emplace_back(leaf, im.disk_path);

      // Rewrite only image-reference occurrences, not every occurrence of
      // the same string in body text (AUDIT2/3 全局替换改正文).
      const std::wstring norm_ref = L"assets/" + leaf;
      int replaced = 0;
      if (im.original_src != norm_ref) {
        const std::pair<std::wstring, std::wstring> forms[] = {
            {L"](" + im.original_src + L")", L"](" + norm_ref + L")"},
            {L"](" + im.original_src + L" ", L"](" + norm_ref + L" "},
            {L"](<" + im.original_src + L">", L"](<" + norm_ref + L">"},
            {L"src=\"" + im.original_src + L"\"",
             L"src=\"" + norm_ref + L"\""},
            {L"src='" + im.original_src + L"'",
             L"src='" + norm_ref + L"'"},
        };
        for (const auto& [from, to] : forms) {
          size_t p = 0;
          while ((p = final_md.find(from, p)) != std::wstring::npos) {
            final_md.replace(p, from.size(), to);
            p += to.size();
            ++replaced;
          }
        }
        if (replaced == 0) {
          note_image_failure(im.original_src, L"引用未能改写到打包路径");
          continue;
        }
      }
      images_copied++;
    }

    if (!AtomicWriteUtf8File(dst_file, NarrowUtf8(final_md), false)) {
      MistAlert(hwnd_, L"导出失败", (L"写入文件失败（磁盘满或被占用）：\n" + dst_file).c_str(), MistMsgTone::Danger);
      return false;
    }
  }

  if (!image_failures.empty()) {
    MistAlert(hwnd_, L"导出完成（有图片缺失）",
              (L"已导出「" + title + L"」，打包/内嵌 " +
               std::to_wstring(images_copied) + L" 张图片；以下 " +
               std::to_wstring(image_failures.size()) +
               L" 张未能打包，导出物中仍指向原引用：" + failures_text() +
               L"\n\n保存位置：\n" + dst_file)
                  .c_str(),
              MistMsgTone::Warn);
  } else {
    ShowToast(L"导出成功");
  }
  return true;
}

void NotesWindow::ExportHtml(const std::wstring& target_path) {
  const std::wstring note_path = target_path.empty() ? path_ : target_path;
  ExportNoteWithAssets(note_path, L"html");
}

void NotesWindow::ExportMarkdown(const std::wstring& target_path) {
  const std::wstring note_path = target_path.empty() ? path_ : target_path;
  ExportNoteWithAssets(note_path, L"md");
}

void NotesWindow::ExportWithPandoc() {
  // Choose an output path first (M7: explicit path, verified result).
  std::vector<wchar_t> file(32768, L'\0');
  wcsncpy_s(file.data(), file.size(), L"note.docx", _TRUNCATE);
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFilter = L"Word 文档\0*.docx\0Markdown\0*.md\0";
  ofn.lpstrFile = file.data();
  ofn.nMaxFile = static_cast<DWORD>(file.size());
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
  ofn.lpstrDefExt = L"docx";
  if (!GetSaveFileNameW(&ofn)) {
    return;
  }
  const std::wstring dst = file.data();
  if (ExportDestinationBlocked(dst, path_)) {
    return;
  }

  std::wstring temp(MAX_PATH, L'\0');
  DWORD temp_len = GetTempPathW(static_cast<DWORD>(temp.size()), temp.data());
  if (temp_len >= temp.size()) {
    temp.resize(temp_len + 1);
    temp_len = GetTempPathW(static_cast<DWORD>(temp.size()), temp.data());
  }
  if (temp_len == 0 || temp_len >= temp.size()) {
    MistAlert(hwnd_, L"导出", L"无法定位临时目录。", MistMsgTone::Danger);
    return;
  }
  temp.resize(temp_len);
  if (wysiwyg_) {
    SyncFromWysiwyg();
  }
  // Unpredictable name + CREATE_NEW: the old fixed %TEMP%\desktidy_note.md
  // could be pre-planted as a symlink so the export truncated its target.
  std::wstring src;
  {
    const std::string body = NarrowUtf8(CurrentPlainText());
    for (int attempt = 0; attempt < 16 && src.empty(); ++attempt) {
      const std::wstring token = RandomHexToken(16);
      if (token.empty()) {
        break;
      }
      const std::wstring cand =
          std::wstring(temp) + L"desktidy_note_" + token + L".md";
      if (WriteFileExclusiveNew(cand, body)) {
        src = cand;
      } else if (GetLastError() != ERROR_FILE_EXISTS &&
                 GetLastError() != ERROR_ALREADY_EXISTS) {
        break;
      }
    }
    if (src.empty()) {
      MistAlert(hwnd_, L"导出", L"无法写入临时文件。", MistMsgTone::Danger);
      return;
    }
  }

  // P1-20: --resource-path + cwd = note directory so relative images resolve
  // (Python pandoc_export resource_dir).
  // 先从可信目录解析 pandoc.exe 绝对路径（严禁从当前笔记目录搜相对可执行名），
  // 未安装时立即走纯 Markdown 降级；找到则放后台线程执行，绝不卡死 UI 60 秒。
  const std::wstring pandoc_exe = FindTrustedPandocExe();
  if (pandoc_exe.empty()) {
    std::wstring md_dst = dst;
    const bool had_docx =
        md_dst.size() >= 5 &&
        _wcsicmp(md_dst.c_str() + md_dst.size() - 5, L".docx") == 0;
    if (had_docx) {
      md_dst.resize(md_dst.size() - 5);
    }
    md_dst += L".md";
    if (ExportDestinationBlocked(md_dst, path_)) {
      DeleteFileW(src.c_str());
      return;
    }
    if (MistConfirm(
            hwnd_, L"导出",
            (L"未找到 pandoc。是否改为导出纯 Markdown？\n\n目标：\n" + md_dst)
                .c_str(),
            MistMsgTone::Warn)) {
      if (CopyFileW(src.c_str(), md_dst.c_str(), FALSE)) {
        ShellExecuteW(nullptr, L"open", md_dst.c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
      }
    }
    DeleteFileW(src.c_str());
    return;
  }
  const std::wstring resource_dir = NoteBaseDir();
  std::wstring cmd =
      QuoteWin32Arg(pandoc_exe) + L" " + QuoteWin32Arg(src) + L" -o " +
      QuoteWin32Arg(dst);
  if (!resource_dir.empty()) {
    cmd += L" --resource-path " + QuoteWin32Arg(resource_dir);
  }
  if (status_) {
    SetWindowTextW(status_, Tr("notes_pandoc_exporting").c_str());
  }
  ShowToast(Tr("notes_pandoc_exporting"));
  const HWND notify_hwnd = hwnd_;
  std::thread([notify_hwnd, pandoc_exe, cmd = std::move(cmd), src, dst,
               resource_dir]() mutable {
    auto* res = new PandocExportDone;
    res->dst = dst;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(
        pandoc_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr,
        resource_dir.empty() ? nullptr : resource_dir.c_str(), &si, &pi);
    res->started = started != FALSE;
    if (started) {
      const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 60000);
      if (wait_rc == WAIT_TIMEOUT) {
        res->timed_out = true;
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
      } else {
        GetExitCodeProcess(pi.hProcess, &res->exit_code);
      }
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    }
    DeleteFileW(src.c_str());
    if (!notify_hwnd || !IsWindow(notify_hwnd) ||
        !PostMessageW(notify_hwnd, kMsgPandocExportDone, 0,
                      reinterpret_cast<LPARAM>(res))) {
      delete res;
    }
  }).detach();
}

void NotesWindow::OpenWithShell() {
  Save();
  if (path_.empty()) {
    return;
  }
  const std::wstring cmd =
      L"rundll32.exe shell32.dll,OpenAs_RunDLL " + path_;
  ShellExecuteW(hwnd_, L"open", L"rundll32.exe",
                (L"shell32.dll,OpenAs_RunDLL \"" + path_ + L"\"").c_str(),
                nullptr, SW_SHOWNORMAL);
  (void)cmd;
}

void NotesWindow::PasteHtmlAsMarkdown() {
  const UINT fmt = RegisterClipboardFormatW(L"HTML Format");
  if (!fmt || !OpenClipboard(hwnd_)) {
    return;
  }
  HANDLE data = GetClipboardData(fmt);
  std::string html;
  if (data) {
    const char* text = static_cast<const char*>(GlobalLock(data));
    if (text) {
      html = text;
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  if (html.empty()) {
    MistAlert(hwnd_, L"便签", L"剪贴板里没有 HTML。", MistMsgTone::Info);
    return;
  }
  const std::wstring wide = HtmlToMarkdown(WidenUtf8(html));
  EnsureSourceEditForFormat();
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"insert", std::wstring(L"{\"text\":\"") +
                                     JsonEscLib(wide) + L"\"}");
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown()) {
    web_.EvalScript(
        std::wstring(L"try{var api=window.__desknoteGetEditorApi&&window.__desknoteGetEditorApi();"
                     L"if(api)api.insertText(\"") + JsonEscLib(wide) +
        L"\");}catch(e){}");
    return;
  }
  if (edit_) {
    SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(wide.c_str()));
    MarkDirty();
  }
}

void NotesWindow::ToggleToast() {
  toast_ = !toast_;
  LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
  LONG_PTR style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
  if (toast_) {
    // 桌面便签覆盖层严格归属桌面层，严禁 WS_EX_TOPMOST / HWND_TOPMOST。
    ex |= WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    ex &= ~(WS_EX_APPWINDOW | WS_EX_TOPMOST);
    style = (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP | WS_CAPTION |
            WS_SYSMENU | WS_THICKFRAME;
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
    SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
    SetLayeredWindowAttributes(hwnd_, 0, 245, LWA_ALPHA);
    {
      POINT pt{};
      GetCursorPos(&pt);
      const RECT work = WorkAreaAtPoint(pt);
      const int dpi = DpiAtPoint(pt);
      const int w = ScalePxForDpi(280, dpi);
      const int h = ScalePxForDpi(140, dpi);
      const int pad = ScalePxForDpi(40, dpi);
      int x = work.left + pad;
      int y = work.top + pad;
      x = (std::max)(static_cast<int>(work.left),
                     (std::min)(x, static_cast<int>(work.right) - w));
      y = (std::max)(static_cast<int>(work.top),
                     (std::min)(y, static_cast<int>(work.bottom) - h));
      SetWindowPos(hwnd_, HWND_NOTOPMOST, x, y, w, h,
                   SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    AttachOverlayToDesktop(hwnd_, true);
    PlaceOverlayInDesktopBand(hwnd_, true);
  } else {
    ex &= ~(WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TOPMOST);
    ex |= WS_EX_APPWINDOW;
    style = (style & ~(WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME)) |
            WS_OVERLAPPEDWINDOW;
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
    SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
    DetachOverlayFromDesktop(hwnd_);
    {
      const RECT work = PrimaryWorkArea();
      POINT mid{(work.left + work.right) / 2, (work.top + work.bottom) / 2};
      const int dpi = DpiAtPoint(mid);
      const int max_w =
          (std::max)(480, static_cast<int>(work.right - work.left) * 92 / 100);
      const int max_h =
          (std::max)(360, static_cast<int>(work.bottom - work.top) * 92 / 100);
      int ww = (std::min)(max_w, ScalePxForDpi(960, dpi));
      int wh = (std::min)(max_h, ScalePxForDpi(640, dpi));
      const int x =
          work.left + (std::max)(0, static_cast<int>(work.right - work.left - ww) / 2);
      const int y =
          work.top + (std::max)(0, static_cast<int>(work.bottom - work.top - wh) / 2);
      SetWindowPos(hwnd_, HWND_NOTOPMOST, x, y, ww, wh,
                   SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    ShowWindow(hwnd_, SW_MAXIMIZE);
  }
  ApplyChrome();
  RefreshTitle();
}

bool NotesWindow::SyncFromWysiwyg() {
  if (!wysiwyg_) {
    return true;
  }
  std::wstring md = web_.CachedMarkdown();
  // Prefer cache (updated by debounced changed / PullMarkdown). Pull from the
  // page when the cache is empty, when there are unsaved edits (changed posts
  // are debounced by 150ms — an export right after typing would otherwise
  // miss the last keystrokes), or while the source view is active (the
  // textarea value is the live document). PullMarkdown handles WM_QUIT /
  // WM_CLOSE safely without swallowing quit messages. The expected first line
  // accounts for a title edited in the native title box (typing it rebuilds
  // the composed heading before the debounced push reaches the cache).
  if ((md.empty() || dirty_ || web_.IsSourceMode()) && web_.Ready()) {
    const std::wstring expected =
        md.empty() ? std::wstring() : ComposeMarkdownWithNativeTitle(md);
    const NotesWebView::PullResult pulled =
        web_.PullMarkdownChecked(PullTimeoutMsForDoc(md.size(), 250), expected);
    if (!pulled.ok) {
      // Page did not answer: staging must not be overwritten with the old
      // cache, and save/export callers must abort (AUDIT2/3). The adopted
      // stash (if any) already refreshed the cache for the retry.
      return false;
    }
    md = pulled.md;
  }
  if (md.empty()) {
    // Proven intentional clear (dirty + content-ready + empty title):
    // staging must not keep resurrecting the old document for
    // export/replace paths that read it. Otherwise an empty cache may
    // just be the boot race — leave staging alone.
    if (dirty_ && web_.ContentReady() &&
        TrimWsLocal(NativeTitleText()).empty() && edit_) {
      loading_ = true;
      SetWindowTextW(edit_, L"");
      loading_ = false;
    }
    return true;
  }
  // Mirror full document into RichEdit staging (used as fallback / for
  // non-Markdown views). Do not re-derive the native title here: in WYSIWYG
  // the title field is authoritative, and a body-only note whose title the
  // user deliberately cleared would otherwise get the filename stem back.
  const std::wstring full = ComposeMarkdownWithNativeTitle(md);
  if (!edit_) {
    return true;
  }
  const int len = GetWindowTextLengthW(edit_);
  std::wstring edit_text(static_cast<size_t>(len) + 1, L'\0');
  GetWindowTextW(edit_, edit_text.data(), len + 1);
  edit_text.resize(static_cast<size_t>(len));
  if (full != edit_text) {
    loading_ = true;
    SetWindowTextW(edit_, full.c_str());
    loading_ = false;
  }
  return true;
}










































void NotesWindow::EnsureMarkdownEditor(bool force_reload) {
  if (toast_) {
    return;
  }
  if (!PathLooksMarkdown()) {
    has_pending_tab_markdown_ = false;
    if (wysiwyg_) {
      SyncFromWysiwyg();
      wysiwyg_ = false;
      ApplyWysiwygVisibility();
    }
    if (preview_) {
      preview_ = false;
      if (preview_web_.Host()) {
        preview_web_.Hide();
      }
    }
    if (edit_) {
      ShowWindow(edit_, SW_SHOW);
    }
    UpdateModeStrip();
    LayoutClient();
    return;
  }
  if (preview_) {
    preview_ = false;
    if (preview_web_.Host()) {
      preview_web_.Hide();
    }
  }
  if (!web_.Host() && !web_.Available()) {
    MistAlert(hwnd_, L"DeskNote",
              L"无法启动所见即所得编辑器。请安装 Microsoft Edge WebView2 Runtime。",
              MistMsgTone::Warn);
    return;
  }
  const bool entering = !wysiwyg_;
  const bool web_was_visible = web_.Host() && IsWindowVisible(web_.Host());
  wysiwyg_ = true;
  EnsureTitleEdit();
  // Layout host first, then push markdown (empty notes still boot Toast).
  if (entering) {
    ApplyWysiwygVisibility();
  } else if (web_.ContentReady()) {
    web_.Show();
  }
  LayoutClient();
  // RichEdit is authoritative after Load/NewTab. CurrentPlainText() would
  // return the previous tab's Toast cache once wysiwyg_ is already true —
  // that leaked the old # title into a freshly opened draft.
  std::wstring md;
  if (edit_) {
    const int len = GetWindowTextLengthW(edit_);
    md.assign(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(edit_, md.data(), len + 1);
    md.resize(static_cast<size_t>(len));
  }
  // Staging may already be body-only — rejoin with native title.
  if (!NativeTitleText().empty() ||
      (edit_ && !md.empty() && md[0] != L'#')) {
    md = ComposeMarkdownWithNativeTitle(md);
  }
  // An empty document stays empty — no "# \n\n" seed is invented here
  // (it made a cleared note save back as an empty heading). Apply below
  // also owns the title field: no session-hint refill for local files.
  {
    const MdTitleBody parts = SplitMarkdownTitleBody(md);
    ApplyNativeTitleFromMarkdown(md);
    if (edit_) {
      loading_ = true;
      SetWindowTextW(edit_, parts.body.c_str());
      loading_ = false;
    }
  }
  if (entering || force_reload) {
    // Invalidate the outgoing document's token immediately before deferring
    // SetMarkdown via WM_APP+83 so in-flight `changed`/`dirty` or PullMarkdown
    // from the previous tab can never cross-write into this tab.
    web_.BeginDocumentSwitch(md, NoteBaseDir());
    pending_tab_markdown_ = md;
    has_pending_tab_markdown_ = true;
    if (hwnd_) {
      PostMessageW(hwnd_, WM_APP + 83, 0, 0);
    } else {
      has_pending_tab_markdown_ = false;
      web_.SetMarkdown(md, NoteBaseDir());
    }
  }
  EnsureTabStates();
  if (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_states_.size())) {
    tab_states_[static_cast<size_t>(tab_index_)].wysiwyg = true;
    const bool want_source =
        tab_states_[static_cast<size_t>(tab_index_)].source_view;
    if (has_pending_tab_markdown_) {
      // 新文档即将由 WM_APP+83 携 source 字段原子下发，切勿抢先对旧文档执行视图切换。
      web_.SetSourceModeLocal(want_source);
    } else {
      web_.SetSourceMode(want_source);
    }
  }
  UpdateModeStrip();
  RefreshTitle();
  if (entering || !web_was_visible) {
    RaiseTitleEdit();
  }
  if (title_edit_) {
    InvalidateRect(title_edit_, nullptr, TRUE);
  }
}

void NotesWindow::ToggleWysiwyg() {
  EnsureMarkdownEditor(true);
}

std::wstring NotesWindow::NoteBaseDir() const {
  // Online notes ("online://<id>") are virtual paths with no real folder.
  // Images they embed live in the library's 云笔记 folder, so map the asset
  // base there instead of "online:/" (which does not exist → every relative
  // image 404s and silently fails to display).
  if (IsOnlineNotePath(path_)) {
    // 分账号目录（F2-14）：assets/ 相对引用只解析到当前账号子
    // 目录，换号后旧账号图片不再被新账号同名引用命中。
    return OnlineAssetsBaseDirFor(NoteCloudCurrentAccount());
  }
  const std::wstring d = DirOfPath(path_);
  if (d.empty() || d == L".") {
    return NotesLibraryDir(true);
  }
  return d;
}

void NotesWindow::EnsureTabStates() {
  const size_t old = tab_states_.size();
  if (tab_states_.size() != tab_paths_.size()) {
    tab_states_.resize(tab_paths_.size());
  }
  // New slots inherit the current global wrap default.
  for (size_t i = old; i < tab_states_.size(); ++i) {
    tab_states_[i].wrap = word_wrap_;
  }
  // Capture each tab's replace-all baseline the first time we see its path
  // (tab opened / session restored). This is the "as opened" fingerprint
  // RunReplaceAllTabs compares against before writing a non-current tab
  // straight to disk; afterwards only our own load/save refreshes it.
  for (size_t i = 0; i < tab_paths_.size() && i < tab_states_.size(); ++i) {
    TabState& st = tab_states_[i];
    if (st.disk_baseline_attempted &&
        st.disk_baseline_tab_path == tab_paths_[i]) {
      continue;
    }
    if (IsOnlineNotePath(tab_paths_[i]) ||
        !PathIsReplaceableNoteFile(tab_paths_[i])) {
      st.disk_baseline_tab_path = tab_paths_[i];
      st.disk_baseline_path_key.clear();
      st.disk_baseline_valid = false;
      st.disk_baseline_attempted = true;
      continue;
    }
    RefreshTabDiskBaseline(tab_paths_[i]);
  }
}

void NotesWindow::ApplyWysiwygVisibility() {
  if (!edit_) {
    return;
  }
  // Non-Markdown must never keep WW / title chrome (Explorer/Notepad parity).
  if (wysiwyg_ && !PathLooksMarkdown()) {
    wysiwyg_ = false;
  }
  if (wysiwyg_) {
    EnsureTitleEdit();
    if (title_edit_) {
      ShowWindow(title_edit_, SW_SHOW);
    }
    // Body: Toast when ready; else RichEdit staging (body-only).
    if (web_.ContentReady()) {
      web_.Show();
      web_.Resize();
      ShowWindow(edit_, SW_HIDE);
      if (gutter_) {
        ShowWindow(gutter_, SW_HIDE);
      }
      RaiseTitleEdit();
    } else {
      web_.Hide();
      ShowWindow(edit_, SW_SHOW);
      RaiseTitleEdit();
    }
  } else {
    web_.Hide();
    if (title_edit_) {
      ShowWindow(title_edit_, SW_HIDE);
    }
    ShowWindow(edit_, SW_SHOW);
  }
  // Caller owns LayoutClient (SwitchToTab / EnsureMarkdownEditor layout once).
}

void NotesWindow::FocusActiveEditor(bool force) {
  if (!hwnd_ || !IsWindow(hwnd_) || !IsWindowVisible(hwnd_) ||
      IsIconic(hwnd_)) {
    return;
  }
  if (!force) {
    const HWND cur = GetFocus();
    if (cur && cur != hwnd_ && cur != tabs_ && cur != status_ &&
        cur != mode_strip_) {
      if (cur == title_edit_ || cur == sidebar_search_ ||
          cur == font_face_combo_ || cur == font_size_combo_ ||
          cur == outline_list_ ||
          (cur == sidebar_ && IsWindowVisible(sidebar_)) ||
          (cur == sidebar_results_ && IsWindowVisible(sidebar_results_)) ||
          (font_face_combo_ && IsChild(font_face_combo_, cur)) ||
          (font_size_combo_ && IsChild(font_size_combo_, cur)) ||
          (library_web_.Host() &&
           (cur == library_web_.Host() || IsChild(library_web_.Host(), cur)))) {
        return;
      }
    }
  }
  const bool want_wysiwyg =
      wysiwyg_ && web_.Available() && PathLooksMarkdown() && !toast_;
  DismissLibraryMenu();
  if (want_wysiwyg && web_.ContentReady()) {
    web_.FocusEditor();
  } else if (edit_ && IsWindow(edit_) && IsWindowVisible(edit_)) {
    SetFocus(edit_);
  } else if (want_wysiwyg) {
    web_.FocusEditor();
  }
}

void NotesWindow::EnsureTitleEdit() {
  if (title_edit_ || !hwnd_) {
    return;
  }
  // CLIPSIBLINGS: WebView2 host must not paint over this strip.
  title_edit_ = CreateWindowExW(
      0, L"EDIT", L"",
      WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | ES_AUTOHSCROLL |
          ES_LEFT,
      0, 0, 100, 32, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTitleEditId)),
      GetModuleHandleW(nullptr), nullptr);
  if (!title_edit_) {
    return;
  }
  // Cue banner: 「标题」 (Typora placeholder).
  SendMessageW(title_edit_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"标题"));
  title_edit_proc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
      title_edit_, GWLP_WNDPROC,
      reinterpret_cast<LONG_PTR>(NotesWindow::TitleEditProc)));
  ApplyTitleFont();
  ApplyChrome();
}

void NotesWindow::RaiseTitleEdit() {
  if (title_edit_ && IsWindowVisible(title_edit_)) {
    // WebView2 ShowWindow often stacks above prior HWND_TOP siblings.
    SetWindowPos(title_edit_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
  if (font_face_combo_ && IsWindowVisible(font_face_combo_)) {
    SetWindowPos(font_face_combo_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (font_size_combo_ && IsWindowVisible(font_size_combo_)) {
    SetWindowPos(font_size_combo_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (font_smaller_btn_ && IsWindowVisible(font_smaller_btn_)) {
    SetWindowPos(font_smaller_btn_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (font_bigger_btn_ && IsWindowVisible(font_bigger_btn_)) {
    SetWindowPos(font_bigger_btn_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
}

void NotesWindow::ApplyTitleFont() {
  if (!title_edit_) {
    return;
  }
  if (title_font_) {
    DeleteObject(title_font_);
    title_font_ = nullptr;
  }
  HDC hdc = GetDC(hwnd_ ? hwnd_ : nullptr);
  const int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSY) : 96;
  if (hdc) {
    ReleaseDC(hwnd_ ? hwnd_ : nullptr, hdc);
  }
  // ~20pt at 96dpi; clamp feel via display-adaptivity (not a poster on 200%).
  int pt = 20;
  if (dpi >= 192) {
    pt = 16;
  } else if (dpi >= 144) {
    pt = 18;
  }
  const int height = -MulDiv(pt, dpi, 72);
  title_font_ = CreateFontW(height, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            VARIABLE_PITCH | FF_SWISS, L"Microsoft YaHei");
  if (title_font_) {
    SendMessageW(title_edit_, WM_SETFONT, reinterpret_cast<WPARAM>(title_font_),
                 TRUE);
  }
}

int NotesWindow::TitleChromeHeight() const {
  HDC hdc = GetDC(hwnd_ ? hwnd_ : nullptr);
  const int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSY) : 96;
  if (hdc) {
    ReleaseDC(hwnd_ ? hwnd_ : nullptr, hdc);
  }
  // Title field + vertical padding; floor so HiDPI / small work areas stay tappable.
  const int pad = MulDiv(18, dpi, 96);
  int font_px = MulDiv(20, dpi, 72);
  if (dpi >= 192) {
    font_px = MulDiv(16, dpi, 72);
  } else if (dpi >= 144) {
    font_px = MulDiv(18, dpi, 72);
  }
  return (std::max)(MulDiv(48, dpi, 96), font_px + pad);
}

std::wstring NotesWindow::NativeTitleText() const {
  if (!title_edit_) {
    return {};
  }
  const int len = GetWindowTextLengthW(title_edit_);
  std::wstring t(static_cast<size_t>(len) + 1, L'\0');
  GetWindowTextW(title_edit_, t.data(), len + 1);
  t.resize(static_cast<size_t>(len));
  return t;
}

void NotesWindow::SetNativeTitleText(const std::wstring& title) {
  EnsureTitleEdit();
  if (!title_edit_) {
    return;
  }
  title_applying_ = true;
  SetWindowTextW(title_edit_, title.c_str());
  title_applying_ = false;
  // SetWindowTextW leaves the whole text selected when the EDIT holds focus,
  // which paints a system-blue band under the title. Collapse to a caret.
  if (GetFocus() == title_edit_) {
    const int len = GetWindowTextLengthW(title_edit_);
    SendMessageW(title_edit_, EM_SETSEL, len, len);
  } else {
    SendMessageW(title_edit_, EM_SETSEL, 0, 0);
  }
}

void NotesWindow::ApplyNativeTitleFromMarkdown(const std::wstring& md) {
  const MdTitleBody parts = SplitMarkdownTitleBody(md);
  EnsureTabStates();
  const bool have_tab = tab_index_ >= 0 &&
                        tab_index_ < static_cast<int>(tab_states_.size());
  if (parts.emit_title_line) {
    // Real ATX heading line (title text may be empty: "# \n\n" draft seed).
    SetNativeTitleText(parts.title);
    if (have_tab) {
      auto& st = tab_states_[static_cast<size_t>(tab_index_)];
      st.title_hint = parts.title;
      st.title_level = parts.title_level;
    }
    return;
  }
  if (IsOnlineNotePath(path_)) {
    // Online notes: the cloud title is a separate authoritative field and
    // the save path reads it from the title field, so keep the session
    // hint as the field value when the body carries no heading (the
    // ReconcileOnlineMarkdownTitle alignment policy is unchanged).
    // Local files must NOT do this — see below.
    std::wstring hint;
    if (have_tab) {
      hint = tab_states_[static_cast<size_t>(tab_index_)].title_hint;
    }
    SetNativeTitleText(hint);  // empty clears any previous tab's title
    return;
  }
  // Body-only local file: the title field stays empty (placeholder
  // "标题") and the hint is cleared. The tab/sidebar label falls back to
  // the filename in NoteDisplayName — display only, never composed back
  // into the document. Filling the field with the filename stem here was
  // the AUDIT2/3 forced "# filename" insertion, and refilling it on
  // reopen is what resurrected a deliberately cleared title.
  SetNativeTitleText(L"");
  if (have_tab) {
    auto& st = tab_states_[static_cast<size_t>(tab_index_)];
    st.title_hint.clear();
    st.title_level = 1;
  }
}

std::wstring NotesWindow::ComposeMarkdownWithNativeTitle(
    const std::wstring& body_or_full) const {
  if (!title_edit_) {
    // Title field not created yet (load race): the document text is the
    // only authority — never strip its heading against an empty field.
    return body_or_full;
  }
  // Native title field wins over any heading still in body_or_full; an
  // empty field means "no title line" (cleared or never had one), so
  // nothing is emitted. Level comes from the document's own heading when
  // present, else this tab's recorded level (body-only staging).
  int fallback_level = 1;
  if (tab_index_ >= 0 && tab_index_ < static_cast<int>(tab_states_.size())) {
    fallback_level = tab_states_[static_cast<size_t>(tab_index_)].title_level;
  }
  return titlemodel::ComposeWithNativeTitle(body_or_full, NativeTitleText(),
                                            fallback_level);
}

void NotesWindow::PushNativeTitleToWeb() {
  if (!wysiwyg_) {
    return;
  }
  // Keep host cache coherent immediately (Save / tab label before Toast ack).
  // In source view the textarea is the live body; refresh the cache from the
  // page first so typing a title cannot rebuild the cached markdown from a
  // stale (debounced) body.
  if (web_.IsSourceMode() && web_.Ready() && !web_.IsApplyingSet()) {
    const std::wstring cached = web_.CachedMarkdown();
    const std::wstring expected =
        cached.empty() ? std::wstring() : ComposeMarkdownWithNativeTitle(cached);
    const NotesWebView::PullResult pulled =
        web_.PullMarkdownChecked(
        PullTimeoutMsForDoc(cached.size(), 250), expected);
    if (pulled.ok && !pulled.md.empty()) {
      web_.SetCachedMarkdown(ComposeMarkdownWithNativeTitle(pulled.md));
    }
    // Pull failed: leave the cache alone — rebuilding it from the stale
    // copy would overwrite newer input (AUDIT2/3). The title still goes
    // to the page below; the next successful pull/save reconciles.
  } else {
    web_.SetCachedMarkdown(
        ComposeMarkdownWithNativeTitle(web_.CachedMarkdown()));
  }
  if (!web_.Ready()) {
    return;
  }
  const std::wstring title = NativeTitleText();
  std::wstring js =
      L"try{if(window.__desknoteSetHostTitle)__desknoteSetHostTitle(\"";
  for (wchar_t c : title) {
    if (c == L'\\' || c == L'"') {
      js += L'\\';
      js += c;
    } else if (c == L'\n' || c == L'\r') {
      js += L' ';
    } else if (c < 0x20 || c == 0x2028 || c == 0x2029) {
      wchar_t buf[8];
      swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
      js += buf;
    } else {
      js += c;
    }
  }
  js += L"\")}catch(e){}";
  web_.EvalScript(js);
}

double NotesWindow::EditScrollRatio() {
  if (!edit_) {
    return 0.0;
  }
  const LRESULT first = SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0);
  const LRESULT line_count = SendMessageW(edit_, EM_GETLINECOUNT, 0, 0);
  RECT rc{};
  GetClientRect(edit_, &rc);
  TEXTMETRICW tm{};
  HDC hdc = GetDC(edit_);
  HFONT old = nullptr;
  if (font_) {
    old = static_cast<HFONT>(SelectObject(hdc, font_));
  }
  GetTextMetricsW(hdc, &tm);
  if (old) {
    SelectObject(hdc, old);
  }
  ReleaseDC(edit_, hdc);
  const int visible =
      (std::max)(1, (static_cast<int>(rc.bottom - rc.top)) /
                        (std::max)(1, static_cast<int>(tm.tmHeight)));
  const int max_first = (std::max)(0, static_cast<int>(line_count) - visible);
  if (max_first <= 0) {
    return 0.0;
  }
  return static_cast<double>(first) / static_cast<double>(max_first);
}

void NotesWindow::SetEditScrollRatio(double ratio) {
  if (!edit_ || syncing_scroll_) {
    return;
  }
  const LRESULT first = SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0);
  const LRESULT line_count = SendMessageW(edit_, EM_GETLINECOUNT, 0, 0);
  RECT rc{};
  GetClientRect(edit_, &rc);
  TEXTMETRICW tm{};
  HDC hdc = GetDC(edit_);
  HFONT old = nullptr;
  if (font_) {
    old = static_cast<HFONT>(SelectObject(hdc, font_));
  }
  GetTextMetricsW(hdc, &tm);
  if (old) {
    SelectObject(hdc, old);
  }
  ReleaseDC(edit_, hdc);
  const int visible =
      (std::max)(1, (static_cast<int>(rc.bottom - rc.top)) /
                        (std::max)(1, static_cast<int>(tm.tmHeight)));
  const int max_first = (std::max)(0, static_cast<int>(line_count) - visible);
  const int target = static_cast<int>(ratio * max_first);
  const int delta = target - static_cast<int>(first);
  if (delta != 0) {
    syncing_scroll_ = true;
    SendMessageW(edit_, EM_LINESCROLL, 0, delta);
    syncing_scroll_ = false;
  }
}

void NotesWindow::SyncEditToPreview() {
  if (!sync_scroll_ || !preview_ || !preview_web_.Ready()) {
    return;
  }
  if (syncing_scroll_) {
    return;
  }
  syncing_scroll_ = true;
  preview_web_.SetScrollRatio(EditScrollRatio());
  syncing_scroll_ = false;
}

void NotesWindow::SyncPreviewToEdit(double ratio) {
  if (!sync_scroll_ || syncing_scroll_) {
    return;
  }
  syncing_scroll_ = true;
  SetEditScrollRatio(ratio);
  syncing_scroll_ = false;
}

void NotesWindow::UpdatePreview() {
  if (!preview_ || !preview_web_.Ready()) {
    return;
  }
  if (wysiwyg_) {
    SyncFromWysiwyg();
  }
  preview_web_.SetPreview(CurrentPlainText(), NoteBaseDir());
}

void NotesWindow::SchedulePreviewRefresh() {
  if (!hwnd_) {
    return;
  }
  KillTimer(hwnd_, kPreviewTimer);
  SetTimer(hwnd_, kPreviewTimer, 200, nullptr);
}

void NotesWindow::TogglePreview() {
  // Right-side / full-stage preview chrome removed.
  preview_ = false;
  if (preview_web_.Host()) {
    preview_web_.Hide();
  }
  ShowEditMode();
  PersistViewSettings();
}

void NotesWindow::ExportWord(const std::wstring& target_path) {
  const std::wstring note_path = target_path.empty() ? path_ : target_path;
  if (note_path.empty()) {
    return;
  }
  std::wstring title = NoteDisplayName(note_path, false);
  if (title.empty()) title = L"未命名笔记";

  std::wstring safe_name = title;
  for (auto& ch : safe_name) {
    if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
        ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
      ch = L'_';
    }
  }
  if (safe_name.size() >= 3 && _wcsicmp(safe_name.c_str() + safe_name.size() - 3, L".md") == 0) {
    safe_name.resize(safe_name.size() - 3);
  } else if (safe_name.size() >= 9 && _wcsicmp(safe_name.c_str() + safe_name.size() - 9, L".markdown") == 0) {
    safe_name.resize(safe_name.size() - 9);
  } else if (safe_name.size() >= 4 && _wcsicmp(safe_name.c_str() + safe_name.size() - 4, L".txt") == 0) {
    safe_name.resize(safe_name.size() - 4);
  }
  if (safe_name.empty()) {
    safe_name = L"未命名笔记";
  }

  std::vector<wchar_t> file(32768, L'\0');
  wcsncpy_s(file.data(), file.size(), (safe_name + L".docx").c_str(),
            _TRUNCATE);

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFilter = L"Word 文档 (*.docx)\0*.docx\0所有文件 (*.*)\0*.*\0";
  ofn.lpstrFile = file.data();
  ofn.nMaxFile = static_cast<DWORD>(file.size());
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
  ofn.lpstrDefExt = L"docx";
  if (!GetSaveFileNameW(&ofn)) {
    return;
  }
  if (ExportDestinationBlocked(file.data(), note_path)) {
    return;
  }

  std::wstring md_text;
  const bool is_current = (!path_.empty() && _wcsicmp(NormalizePathKey(path_).c_str(),
                                                      NormalizePathKey(note_path).c_str()) == 0);
  if (is_current) {
    if (wysiwyg_ && web_.Ready() && !SyncFromWysiwyg()) {
      // Pull timed out: do not export the stale staging copy (AUDIT2/3).
      MistAlert(hwnd_, L"导出",
                L"编辑器未响应，导出已取消，以免导出旧版内容。\n"
                L"请稍候重试，或先保存笔记再导出。",
                MistMsgTone::Warn);
      return;
    }
    md_text = CurrentPlainText();
  } else {
    if (IsOnlineNotePath(note_path)) {
      const int id = OnlineNoteIdFromPath(note_path);
      auto it = online_body_cache_.find(id);
      if (it != online_body_cache_.end()) {
        md_text = it->second.body;
      } else {
        // Do not block the UI thread on a network fetch here: VaultHttpGetNote
        // retries with blocking sleeps (worst case tens of seconds) and export
        // runs synchronously on the UI thread. If the body is not cached yet,
        // ask the user to open the note first (opening fills the cache in the
        // background). Exporting an empty body would silently produce a blank
        // document.
        MistAlert(hwnd_, L"导出", L"云端笔记正文尚未加载。请先打开该笔记，稍候再导出。",
                  MistMsgTone::Info);
        return;
      }
    } else {
      std::string bytes;
      TextFileEncoding enc = TextFileEncoding::Utf8;
      if (!ReadBinaryFile(note_path, &bytes) ||
          !DecodeTextFileBytes(bytes, &md_text, &enc)) {
        MistAlert(hwnd_, L"导出失败",
                  (L"无法读取笔记文件，导出已取消：\n" + note_path).c_str(),
                  MistMsgTone::Danger);
        return;
      }
    }
  }

  std::wstring base_dir;
  if (IsOnlineNotePath(note_path)) {
    base_dir = OnlineAssetsBaseDirFor(NoteCloudCurrentAccount());
  } else {
    base_dir = DirOfPath(note_path);
    if (base_dir.empty() || base_dir == L".") base_dir = NoteBaseDir();
  }

  std::wstring err;
  int docx_embedded = 0;
  int docx_missing = 0;
  if (!ExportMarkdownToDocx(md_text, title, base_dir, file.data(), &err,
                            &docx_embedded, &docx_missing)) {
    MistAlert(hwnd_, L"导出 Word 失败",
              (L"导出 Word 文档失败：" + (err.empty() ? L"未知错误" : err)).c_str(),
              MistMsgTone::Danger);
    return;
  }

  if (docx_missing > 0) {
    MistAlert(hwnd_, L"导出完成（有图片缺失）",
              (L"已导出 Word 文档，内嵌 " + std::to_wstring(docx_embedded) +
               L" 张图片；另有 " + std::to_wstring(docx_missing) +
               L" 张图片未能内嵌（文件缺失、远程图片或不在笔记目录内），"
               L"文档中保留为原文引用。\n\n保存位置：\n" +
               std::wstring(file.data()))
                  .c_str(),
              MistMsgTone::Warn);
  } else {
    ShowToast(L"导出成功");
  }
  ShellExecuteW(nullptr, L"open", file.data(), nullptr, nullptr,
                SW_SHOWNORMAL);
}

NotesWindow::PdfExportThemeGuard::PdfExportThemeGuard(NotesWindow& owner)
    : owner_(owner), saved_theme_(owner.preview_web_.Theme()) {
  // Unconditional: an already-open dark preview must print light too,
  // not only a freshly created export-only preview.
  owner_.preview_web_.SetTheme(L"light");
}

NotesWindow::PdfExportThemeGuard::~PdfExportThemeGuard() {
  owner_.preview_web_.SetTheme(saved_theme_);
  // The export SetPreview() clobbered the visible preview's content and
  // theme; re-push the current note so it repaints restored. Hidden
  // temp previews need nothing (next open re-pushes anyway).
  if (owner_.preview_ && owner_.PathLooksMarkdown()) {
    owner_.SchedulePreviewRefresh();
  }
}

void NotesWindow::ExportPdf(const std::wstring& target_path) {
  const std::wstring note_path = target_path.empty() ? path_ : target_path;
  if (note_path.empty()) {
    return;
  }
  std::wstring title = NoteDisplayName(note_path, false);
  if (title.empty()) title = L"未命名笔记";

  std::wstring safe_name = title;
  for (auto& ch : safe_name) {
    if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
        ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
      ch = L'_';
    }
  }
  if (safe_name.size() >= 3 && _wcsicmp(safe_name.c_str() + safe_name.size() - 3, L".md") == 0) {
    safe_name.resize(safe_name.size() - 3);
  } else if (safe_name.size() >= 9 && _wcsicmp(safe_name.c_str() + safe_name.size() - 9, L".markdown") == 0) {
    safe_name.resize(safe_name.size() - 9);
  } else if (safe_name.size() >= 4 && _wcsicmp(safe_name.c_str() + safe_name.size() - 4, L".txt") == 0) {
    safe_name.resize(safe_name.size() - 4);
  }
  if (safe_name.empty()) {
    safe_name = L"未命名笔记";
  }

  std::vector<wchar_t> file(32768, L'\0');
  wcsncpy_s(file.data(), file.size(), (safe_name + L".pdf").c_str(),
            _TRUNCATE);

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFilter = L"PDF 文档 (*.pdf)\0*.pdf\0所有文件 (*.*)\0*.*\0";
  ofn.lpstrFile = file.data();
  ofn.nMaxFile = static_cast<DWORD>(file.size());
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
  ofn.lpstrDefExt = L"pdf";
  if (!GetSaveFileNameW(&ofn)) {
    return;
  }
  if (ExportDestinationBlocked(file.data(), note_path)) {
    return;
  }

  // Light-for-print on every path; guard restores + re-pushes preview.
  PdfExportThemeGuard pdf_theme_guard(*this);
  if (!preview_web_.Available()) {
    preview_web_.SetKind(NotesWebView::Kind::kViewer);
    if (!preview_web_.Create(hwnd_)) {
      MistAlert(hwnd_, L"导出 PDF", L"无法启动 PDF 导出（WebView2 不可用）。",
                MistMsgTone::Warn);
      return;
    }
    RegisterDropOnSubtree(preview_web_.Host());
  }

  auto hide_temp_preview = [&]() {
    if (!preview_ && preview_web_.Host()) {
      preview_web_.Hide();
    }
  };
  if (!preview_web_.Ready()) {
    preview_web_.Show();
    const DWORD start = GetTickCount();
    MSG msg{};
    while (!preview_web_.Ready() && GetTickCount() - start < 5000) {
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
          PostQuitMessage(static_cast<int>(msg.wParam));
          hide_temp_preview();
          return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      if (!hwnd_ || !IsWindow(hwnd_)) {
        return;
      }
      Sleep(15);
    }
  }
  if (!preview_web_.Ready()) {
    hide_temp_preview();
    MistAlert(hwnd_, L"导出 PDF", L"PDF 预览引擎初始化超时，请稍后重试。",
              MistMsgTone::Warn);
    return;
  }

  std::wstring md_text;
  const bool is_current = (!path_.empty() && _wcsicmp(NormalizePathKey(path_).c_str(),
                                                      NormalizePathKey(note_path).c_str()) == 0);
  if (is_current) {
    if (wysiwyg_ && web_.Ready() && !SyncFromWysiwyg()) {
      // Pull timed out: do not export the stale staging copy (AUDIT2/3).
      hide_temp_preview();
      MistAlert(hwnd_, L"导出",
                L"编辑器未响应，导出已取消，以免导出旧版内容。\n"
                L"请稍候重试，或先保存笔记再导出。",
                MistMsgTone::Warn);
      return;
    }
    md_text = CurrentPlainText();
  } else {
    if (IsOnlineNotePath(note_path)) {
      const int id = OnlineNoteIdFromPath(note_path);
      auto it = online_body_cache_.find(id);
      if (it != online_body_cache_.end()) {
        md_text = it->second.body;
      } else {
        hide_temp_preview();
        MistAlert(hwnd_, L"导出", L"云端笔记正文尚未加载。请先打开该笔记，稍候再导出。",
                  MistMsgTone::Info);
        return;
      }
    } else {
      std::string bytes;
      TextFileEncoding enc = TextFileEncoding::Utf8;
      if (!ReadBinaryFile(note_path, &bytes) ||
          !DecodeTextFileBytes(bytes, &md_text, &enc)) {
        hide_temp_preview();
        MistAlert(hwnd_, L"导出失败",
                  (L"无法读取笔记文件，导出已取消：\n" + note_path).c_str(),
                  MistMsgTone::Danger);
        return;
      }
    }
  }

  std::wstring base_dir;
  if (IsOnlineNotePath(note_path)) {
    base_dir = OnlineAssetsBaseDirFor(NoteCloudCurrentAccount());
  } else {
    base_dir = DirOfPath(note_path);
    if (base_dir.empty() || base_dir == L".") base_dir = NoteBaseDir();
  }

  preview_web_.SetPreview(md_text, base_dir);
  // Wait for the preview to actually finish painting (mermaid diagrams are
  // rendered async, images load async). A fixed delay made large notes export
  // blank / missing images.
  bool render_timed_out = false;
  if (!preview_web_.WaitRendered(5000)) {
    render_timed_out = true;
    // Timed out — keep the old fixed delay as a fallback so the export still
    // goes through with whatever the page managed to paint, but the
    // completion report must say it may be missing images (AUDIT2/3).
    const DWORD wait_start = GetTickCount();
    MSG msg{};
    while (GetTickCount() - wait_start < 450) {
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
          PostQuitMessage(static_cast<int>(msg.wParam));
          hide_temp_preview();
          return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      if (!hwnd_ || !IsWindow(hwnd_)) {
        return;
      }
      Sleep(15);
    }
  }

  std::wstring err;
  const bool printed = preview_web_.PrintToPdf(file.data(), &err);
  hide_temp_preview();
  if (!printed) {
    MistAlert(hwnd_, L"导出 PDF",
              (L"PDF 导出失败：" + (err.empty() ? L"未知错误" : err)).c_str(),
              MistMsgTone::Danger);
    return;
  }

  if (render_timed_out) {
    MistAlert(hwnd_, L"导出完成（请检查）",
              (L"已导出 PDF，但预览渲染超时，PDF 可能缺图或图表未渲染完成。\n\n"
               L"保存位置：\n" +
               std::wstring(file.data()))
                  .c_str(),
              MistMsgTone::Warn);
  } else {
    ShowToast(L"导出成功");
  }
  ShellExecuteW(nullptr, L"open", file.data(), nullptr, nullptr,
                SW_SHOWNORMAL);
}

bool NotesWindow::PasteImageToMarkdown() {
  HBITMAP bmp = ClipboardBitmap(hwnd_);
  if (!bmp) {
    return false;
  }
  const std::wstring base_dir = NoteBaseDir();
  const std::wstring assets_dir = JoinPath(base_dir, L"assets");
  CreateDirectoryW(assets_dir.c_str(), nullptr);
  const std::wstring dest = MakeAssetImagePath(assets_dir);
  if (!SaveBitmapAsPng(bmp, dest)) {
    DeleteObject(bmp);
    return false;
  }
  DeleteObject(bmp);
  const size_t slash = dest.find_last_of(L"\\/");
  const std::wstring name =
      slash == std::wstring::npos ? dest : dest.substr(slash + 1);
  const std::wstring rel = L"assets/" + name;
  // 与 InsertImageFile / on_upload_image 对齐：若当前笔记已关联云笔记，异步上传图片。
  int asset_note_id = 0;
  if (IsOnlineNotePath(path_)) {
    asset_note_id = OnlineNoteIdFromPath(path_);
  } else if (!path_.empty()) {
    if (const auto* link = FindNoteCloudLink(cloud_sync_, path_)) {
      if (NoteCloudLinkUsableForCurrent(*link)) {
        asset_note_id = link->note_id;
      }
    }
  }
  if (asset_note_id > 0 && VaultHttpLoggedIn()) {
    WIN32_FILE_ATTRIBUTE_DATA fad3{};
    if (GetFileAttributesExW(dest.c_str(), GetFileExInfoStandard, &fad3)) {
      const ULONGLONG sz3 =
          (static_cast<ULONGLONG>(fad3.nFileSizeHigh) << 32) |
          fad3.nFileSizeLow;
      if (sz3 > 1400000ull) {
        if (status_) {
          SetWindowTextW(status_, Tr("notes_asset_cap_alert").c_str());
        }
        ShowToast(Tr("notes_asset_cap_alert"));
      }
    }
    const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
    std::thread([asset_note_id, name, dest, expected]() {
      std::ifstream in(dest, std::ios::binary);
      if (!in) return;
      std::string raw((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
      constexpr size_t kServerAssetCapBytes = 1400000u;
      if (raw.empty() || raw.size() > kServerAssetCapBytes) return;
      const std::string b64 = NarrowUtf8(EncodeBase64(raw));
      if (!VaultHttpPutNoteAsset(asset_note_id, name, L"image/png", b64,
                                 expected, nullptr)) {
        LogLineA("[notes] pasted bitmap asset upload failed for '%ls' (note %d)",
                 name.c_str(), asset_note_id);
      }
    }).detach();
  }
  if (wysiwyg_ && web_.Ready()) {
    const std::wstring base_url = web_.SetAssetBaseDir(base_dir);
    web_.InsertImage(rel, name.substr(0, name.find_last_of(L'.')), base_url);
    MarkDirty();
    return true;
  }
  const std::wstring md = L"![](" + rel + L")";
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(md.c_str()));
  MarkDirty();
  if (preview_) {
    SchedulePreviewRefresh();
  }
  return true;
}

void NotesWindow::GotoLine(int line0) {
  if (!edit_ || line0 < 0) {
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    SetMarkdownSourceView(true);
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"setLine", std::wstring(L"{\"line\":") +
                                      std::to_wstring(line0) + L",\"col\":0}");
    return;
  }
  const LRESULT index =
      SendMessageW(edit_, EM_LINEINDEX, static_cast<WPARAM>(line0), 0);
  if (index < 0) {
    return;
  }
  CHARRANGE cr{};
  cr.cpMin = static_cast<LONG>(index);
  cr.cpMax = static_cast<LONG>(index);
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
  if (typewriter_) {
    CenterCaret();
  }
  SetFocus(edit_);
}

void NotesWindow::SearchLibrary() {
  // Match Python focus_library_search: Ctrl+Shift+F focuses the sidebar
  // search field (live results), not a modal dialog.
  if (!sidebar_visible_) {
    ToggleSidebar();
  }
  if (!sidebar_search_) {
    return;
  }
  SetFocus(sidebar_search_);
  SendMessageW(sidebar_search_, EM_SETSEL, 0, -1);
}

void NotesWindow::OpenLibrary() {
  const std::wstring picked = PickNoteFromLibrary(hwnd_);
  if (picked.empty()) {
    return;
  }
  if (GetFileAttributesW(picked.c_str()) == INVALID_FILE_ATTRIBUTES) {
    std::ofstream out(picked, std::ios::binary);
    out << "";
    InvalidateNotesFileCache();
  }
  OpenOrActivatePath(picked);
}

void NotesWindow::SaveAs() {
  std::vector<wchar_t> file(32768, L'\0');
  if (!IsOnlineNotePath(path_)) {
    if (path_.size() >= file.size()) {
      MistAlert(hwnd_, Tr("notes_save_as_title").c_str(),
                Tr("notes_save_as_path_too_long").c_str(),
                MistMsgTone::Danger);
      return;
    }
    wcsncpy_s(file.data(), file.size(), path_.c_str(), _TRUNCATE);
  }
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFile = file.data();
  ofn.nMaxFile = static_cast<DWORD>(file.size());
  ofn.lpstrFilter = L"Text\0*.txt;*.md\0All\0*.*\0";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetSaveFileNameW(&ofn)) {
    return;
  }
  const std::wstring dest = NormalizePathKey(file.data());
  if (dest.empty()) {
    return;
  }
  // 不调用 AdoptPath（其会先 Save 原文件再 Load 新文件清空编辑区）；
  // 直接将当前编辑内容绑定到目标路径并写盘。
  EnsureTabStates();
  const bool keep_locked_tab =
      IsLockedAccountsTab(tab_index_) || IsOnlineNotePath(path_);
  if (keep_locked_tab || tab_paths_.empty() || tab_index_ < 0 ||
      tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_paths_.push_back(dest);
    tab_states_.push_back(TabState{});
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
  } else {
    tab_paths_[static_cast<size_t>(tab_index_)] = dest;
    if (tab_index_ < static_cast<int>(tab_states_.size())) {
      tab_states_[static_cast<size_t>(tab_index_)].title_hint.clear();
    }
  }
  path_ = dest;
  lossy_decode_ = false;
  Save(true);
  RebuildTabControl();
  RefreshTitle();
  PersistTabs();
}

void NotesWindow::FindAgain(bool down) {
  if (!edit_ || find_what_[0] == 0) {
    ShowFind(false);
    return;
  }
  std::wstring status;
  if (!RunFindOnce(down, find_wrap_, find_match_case_, find_whole_word_,
                   &status)) {
    MistAlert(hwnd_, L"查找", status.empty() ? L"未找到。" : status.c_str(),
              MistMsgTone::Info);
  }
}

void NotesWindow::LayoutClient() {
  if (!hwnd_ || !edit_) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const bool md_preview_flag =
      preview_ && PathLooksMarkdown() && !wysiwyg_ && !focus_;
  const bool looks_md = PathLooksMarkdown();
  wchar_t search_probe[4] = {};
  if (sidebar_search_) {
    GetWindowTextW(sidebar_search_, search_probe, 2);
  }
  const bool searching = search_probe[0] != 0;
  const bool logged_in = VaultHttpLoggedIn();
  // Mode chip / WW host / search results swap — include in fingerprint.
  // 登录态也进指纹：↻ 显隐与搜索框宽度随之变化，同尺寸切换也要重排。
  if (rc.right == layout_w_ && rc.bottom == layout_h_ &&
      wysiwyg_ == layout_wysiwyg_ && sidebar_visible_ == layout_sidebar_ &&
      outline_ == layout_outline_ && md_preview_flag == layout_preview_ &&
      toast_ == layout_toast_ && focus_ == layout_focus_ &&
      looks_md == layout_looks_md_ && searching == layout_searching_ &&
      logged_in == layout_logged_in_) {
    return;
  }
  layout_w_ = rc.right;
  layout_h_ = rc.bottom;
  layout_wysiwyg_ = wysiwyg_;
  layout_sidebar_ = sidebar_visible_;
  layout_outline_ = outline_;
  layout_preview_ = md_preview_flag;
  layout_toast_ = toast_;
  layout_focus_ = focus_;
  layout_looks_md_ = looks_md;
  layout_searching_ = searching;
  layout_logged_in_ = logged_in;
  // Tab strip (+ top-right preview/edit chip for Markdown).
  int top = 0;
  if (tabs_ && !toast_) {
    const int tabs_w = static_cast<int>(rc.right);
    MoveWindow(tabs_, 0, 0, tabs_w, 40, TRUE);  // thinner top band (A)
    ShowWindow(tabs_, SW_SHOW);
    SetWindowPos(tabs_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    top = 40;
  } else if (tabs_) {
    ShowWindow(tabs_, SW_HIDE);
  }
  // Status
  int bottom = rc.bottom;
  if (status_ && !toast_) {
    bottom = rc.bottom - kStatusBarH;
    MoveWindow(status_, 0, bottom, rc.right, kStatusBarH, TRUE);
    ShowWindow(status_, SW_SHOW);
  } else if (status_) {
    ShowWindow(status_, SW_HIDE);
  }
  int left = 0;
  int right = rc.right;

  // Left library rail (cool gray) — full height under tabs.
  if (sidebar_visible_ && sidebar_ && !toast_) {
    // Rail width follows DPI and shrinks on narrow windows instead of
    // squeezing the editor to nothing (audit #13).
    HDC hdc_dpi = GetDC(hwnd_);
    const int dpi_side = hdc_dpi ? GetDeviceCaps(hdc_dpi, LOGPIXELSX) : 96;
    if (hdc_dpi) ReleaseDC(hwnd_, hdc_dpi);
    int side = MulDiv(240, dpi_side, 96);
    const int editor_min = MulDiv(320, dpi_side, 96);
    if (rc.right - side < editor_min) {
      side = (std::max)(MulDiv(160, dpi_side, 96),
                        static_cast<int>(rc.right) - editor_min);
    }
    sidebar_w_ = side;
    const int chrome_h = 44;
    const int pad = 12;
    const int btn_w = 30;
    // 未登录隐藏 ↻ 同步刷新（在线入口不显示），搜索框按可见按钮数算宽，
    // ＋ 顺移到最右槽位，不留空洞。已登录几何与原先完全一致。
    const int visible_btns = logged_in ? 2 : 1;
    if (sidebar_search_) {
      MoveWindow(sidebar_search_, pad + 4, top + 10,
                 side - (btn_w * visible_btns + pad * 2 + 12), chrome_h - 18,
                 TRUE);
      ShowWindow(sidebar_search_, SW_SHOW);
    }
    if (sidebar_new_) {
      MoveWindow(sidebar_new_, side - (btn_w * visible_btns + pad + 2),
                 top + 8, btn_w, btn_w, TRUE);
      ShowWindow(sidebar_new_, SW_SHOW);
    }
    if (sidebar_refresh_) {
      if (logged_in) {
        MoveWindow(sidebar_refresh_, side - (btn_w + pad), top + 8, btn_w,
                   btn_w, TRUE);
        ShowWindow(sidebar_refresh_, SW_SHOW);
      } else {
        ShowWindow(sidebar_refresh_, SW_HIDE);
      }
    }
    const int account_h = 36;
    const int body_top = top + chrome_h + 4;
    const int body_h = (std::max)(40, bottom - body_top - account_h);
    if (sidebar_account_) {
      MoveWindow(sidebar_account_, 0, bottom - account_h, side, account_h, TRUE);
      ShowWindow(sidebar_account_, SW_SHOW);
    }
    EnsureLibraryRail();
    if (sidebar_results_) {
      ShowWindow(sidebar_results_, SW_HIDE);
    }
    // Unified online+local WebView rail (search box filters titles in HTML).
    if (library_web_.Host()) {
      MoveWindow(library_web_.Host(), 0, body_top, side, body_h, TRUE);
      library_web_.Show();
      library_web_.Resize();
      ShowWindow(sidebar_, SW_HIDE);
    } else {
      MoveWindow(sidebar_, 0, body_top, side, body_h, TRUE);
      ShowWindow(sidebar_, SW_SHOW);
    }
    (void)searching;
    left = side + 1;  // +1 for divider line painted in WM_PAINT
  } else {
    if (sidebar_) {
      ShowWindow(sidebar_, SW_HIDE);
    }
    if (library_web_.Host()) {
      library_web_.Hide();
    }
    if (sidebar_account_) {
      ShowWindow(sidebar_account_, SW_HIDE);
    }
    if (sidebar_search_) {
      ShowWindow(sidebar_search_, SW_HIDE);
    }
    if (sidebar_new_) {
      ShowWindow(sidebar_new_, SW_HIDE);
    }
    if (sidebar_refresh_) {
      ShowWindow(sidebar_refresh_, SW_HIDE);
    }
    if (sidebar_results_) {
      ShowWindow(sidebar_results_, SW_HIDE);
    }
  }

  if (focus_ && !wysiwyg_) {
    const int pad_x =
        (std::max)(48, (static_cast<int>(rc.right) - 720) / 2);
    left = (std::max)(left, pad_x);
    right = static_cast<int>(rc.right) - pad_x;
  }

  // Right preview chip + outline rail removed — editor uses full width.

  const int stage_l = left + (sidebar_visible_ && !toast_ ? 12 : 8);
  const int stage_r = right - 8;
  const int stage_t = top + 8;
  const int stage_b = bottom - 8;
  const int stage_w = (std::max)(40, stage_r - stage_l);
  const int stage_h = (std::max)(40, stage_b - stage_t);

  const bool md_preview =
      preview_ && looks_md && !wysiwyg_ && !focus_;
  // Native title is immediate; Toast ContentReady only gates the body surface.
  const bool wysiwyg_live = wysiwyg_ && looks_md && web_.ContentReady();
  const bool show_native_title = wysiwyg_ && looks_md && !toast_;
  HDC hdc_pad = GetDC(hwnd_);
  const int dpi_pad = hdc_pad ? GetDeviceCaps(hdc_pad, LOGPIXELSY) : 96;
  if (hdc_pad) {
    ReleaseDC(hwnd_, hdc_pad);
  }
  const int title_pad_x = MulDiv(24, dpi_pad, 96);
  const int font_gap = MulDiv(8, dpi_pad, 96);
  const int face_w = MulDiv(108, dpi_pad, 96);
  const int size_w = MulDiv(56, dpi_pad, 96);
  const int combo_h = MulDiv(24, dpi_pad, 96);
  // Style chrome is Markdown-only. WW uses Toast toolbar; MD source keeps
  // native face/size. Plain files (hosts/.txt) match Notepad — no strip.
  const bool show_font_bar = looks_md && !toast_ && !wysiwyg_;
  if (show_font_bar) {
    EnsureFontControls();
  }
  const int btn_w = MulDiv(26, dpi_pad, 96);
  const int btn_gap = MulDiv(4, dpi_pad, 96);
  const int step_w = btn_w * 2 + btn_gap;
  const int font_tools_w =
      show_font_bar ? (face_w + font_gap + size_w + font_gap + step_w) : 0;
  auto place_font_tools = [&](int combo_y) {
    if (!font_face_combo_ || !font_size_combo_) {
      return;
    }
    const int bigger_x = stage_l + stage_w - title_pad_x - btn_w;
    const int smaller_x = bigger_x - btn_gap - btn_w;
    const int size_x = smaller_x - font_gap - size_w;
    const int face_x = size_x - font_gap - face_w;
    MoveWindow(font_face_combo_, face_x, combo_y, face_w, combo_h + 180, TRUE);
    MoveWindow(font_size_combo_, size_x, combo_y, size_w, combo_h + 220, TRUE);
    ShowWindow(font_face_combo_, SW_SHOW);
    ShowWindow(font_size_combo_, SW_SHOW);
    if (font_smaller_btn_) {
      MoveWindow(font_smaller_btn_, smaller_x, combo_y, btn_w, combo_h, TRUE);
      ShowWindow(font_smaller_btn_, SW_SHOW);
      SetWindowPos(font_smaller_btn_, HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (font_bigger_btn_) {
      MoveWindow(font_bigger_btn_, bigger_x, combo_y, btn_w, combo_h, TRUE);
      ShowWindow(font_bigger_btn_, SW_SHOW);
      SetWindowPos(font_bigger_btn_, HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    SetWindowPos(font_face_combo_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(font_size_combo_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  };
  auto hide_font_tools = [&]() {
    if (font_face_combo_) {
      ShowWindow(font_face_combo_, SW_HIDE);
    }
    if (font_size_combo_) {
      ShowWindow(font_size_combo_, SW_HIDE);
    }
    if (font_smaller_btn_) {
      ShowWindow(font_smaller_btn_, SW_HIDE);
    }
    if (font_bigger_btn_) {
      ShowWindow(font_bigger_btn_, SW_HIDE);
    }
  };
  int body_t = stage_t;
  int body_h = stage_h;
  if (show_native_title) {
    EnsureTitleEdit();
    const int title_h = TitleChromeHeight();
    const int title_w =
        (std::max)(40, stage_w - title_pad_x * 2 - font_tools_w -
                           (font_tools_w ? font_gap : 0));
    if (title_edit_) {
      MoveWindow(title_edit_, stage_l + title_pad_x, stage_t, title_w, title_h,
                 TRUE);
      ShowWindow(title_edit_, SW_SHOW);
    }
    if (show_font_bar) {
      place_font_tools(stage_t + (std::max)(0, (title_h - combo_h) / 2));
    }
    // Gap under title for a 1px rule (painted in WM_PAINT).
    body_t = stage_t + title_h + MulDiv(6, dpi_pad, 96);
    body_h = (std::max)(40, stage_b - body_t);
  } else {
    if (title_edit_) {
      ShowWindow(title_edit_, SW_HIDE);
    }
    // MD source: font strip above the body. Non-md: full-bleed editor.
    if (show_font_bar) {
      const int bar_h = combo_h + MulDiv(8, dpi_pad, 96);
      place_font_tools(stage_t + MulDiv(4, dpi_pad, 96));
      body_t = stage_t + bar_h;
      body_h = (std::max)(40, stage_b - body_t);
    } else {
      hide_font_tools();
    }
  }
  if (!show_font_bar) {
    hide_font_tools();
  }
  if (wysiwyg_live) {
    if (edit_) {
      ShowWindow(edit_, SW_HIDE);
    }
    if (preview_web_.Host()) {
      preview_web_.Hide();
    }
    if (gutter_) {
      ShowWindow(gutter_, SW_HIDE);
    }
    if (web_.Host()) {
      // CLIPSIBLINGS on host so it cannot cover the title strip.
      SetWindowLongPtrW(web_.Host(), GWL_STYLE,
                        GetWindowLongPtrW(web_.Host(), GWL_STYLE) |
                            WS_CLIPSIBLINGS);
      MoveWindow(web_.Host(), stage_l, body_t, stage_w, body_h, TRUE);
      web_.Show();
      web_.Resize();
    }
    RaiseTitleEdit();
  } else if (wysiwyg_ && looks_md) {
    // Body staging only — title already in title_edit_.
    if (preview_web_.Host()) {
      preview_web_.Hide();
    }
    if (web_.Host()) {
      MoveWindow(web_.Host(), stage_l, body_t, stage_w, body_h, TRUE);
      web_.Hide();
    }
    if (edit_) {
      // No gutter for body-only staging (cleaner Typora-like interim).
      if (gutter_) {
        ShowWindow(gutter_, SW_HIDE);
      }
      ShowWindow(edit_, SW_SHOW);
      MoveWindow(edit_, stage_l, body_t, stage_w, body_h, TRUE);
    }
    RaiseTitleEdit();
  } else if (md_preview) {
    if (edit_) {
      ShowWindow(edit_, SW_HIDE);
    }
    if (gutter_) {
      ShowWindow(gutter_, SW_HIDE);
    }
    if (preview_web_.Host()) {
      MoveWindow(preview_web_.Host(), stage_l, stage_t, stage_w, stage_h, TRUE);
      preview_web_.Show();
      preview_web_.Resize();
    }
  } else {
    if (preview_web_.Host()) {
      preview_web_.Hide();
    }
    if (edit_) {
      EnsureGutter();
      // Respect font-bar offset for MD source; plain files use full stage.
      LayoutGutter(stage_l, body_t, body_h);
      const int edit_left = stage_l + (gutter_ ? gutter_width_ : 0);
      ShowWindow(edit_, SW_SHOW);
      MoveWindow(edit_, edit_left, body_t,
                 (std::max)(40, stage_l + stage_w - edit_left), body_h, TRUE);
      RefreshGutter();
    } else if (gutter_) {
      ShowWindow(gutter_, SW_HIDE);
    }
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NotesWindow::EnsureGutter() {
  if (gutter_ || !hwnd_) {
    return;
  }
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  if (!GetClassInfoExW(GetModuleHandleW(nullptr), kGutterClass, &wc)) {
    wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = NotesWindow::GutterProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kGutterClass;
    RegisterClassExW(&wc);
  }
  gutter_ = CreateWindowExW(
      0, kGutterClass, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, gutter_width_, 100,
      hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kGutterId)),
      GetModuleHandleW(nullptr), this);
  if (gutter_) {
    SetWindowLongPtrW(gutter_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  }
}

void NotesWindow::LayoutGutter(int left, int top, int height) {
  if (!gutter_) {
    return;
  }
  int lines = 1;
  if (edit_) {
    lines = (std::max)(
        1, static_cast<int>(SendMessageW(edit_, EM_GETLINECOUNT, 0, 0)));
  }
  int digits = 1;
  for (int n = lines; n >= 10; n /= 10) {
    ++digits;
  }
  gutter_width_ = (std::max)(36, 12 + digits * 9 + 10);
  MoveWindow(gutter_, left, top, gutter_width_, height, TRUE);
  ShowWindow(gutter_, SW_SHOW);
}

void NotesWindow::RefreshGutter() {
  if (gutter_ && IsWindowVisible(gutter_)) {
    InvalidateRect(gutter_, nullptr, TRUE);
  }
}

LRESULT CALLBACK NotesWindow::GutterProc(HWND hwnd, UINT msg, WPARAM wparam,
                                         LPARAM lparam) {
  auto* self =
      reinterpret_cast<NotesWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<NotesWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  }
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      const COLORREF bg = self ? self->content_bg_ : RGB(255, 255, 255);
      const COLORREF fg = self ? self->muted_color_ : RGB(132, 148, 163);
      const COLORREF edge =
          self ? self->border_color_ : RGB(220, 227, 233);
      HBRUSH brush = CreateSolidBrush(bg);
      FillRect(hdc, &rc, brush);
      DeleteObject(brush);
      HPEN pen = CreatePen(PS_SOLID, 1, edge);
      HPEN old_pen = static_cast<HPEN>(SelectObject(hdc, pen));
      MoveToEx(hdc, rc.right - 1, 0, nullptr);
      LineTo(hdc, rc.right - 1, rc.bottom);
      SelectObject(hdc, old_pen);
      DeleteObject(pen);
      if (self && self->edit_) {
        const int first = static_cast<int>(
            SendMessageW(self->edit_, EM_GETFIRSTVISIBLELINE, 0, 0));
        const int total = static_cast<int>(
            SendMessageW(self->edit_, EM_GETLINECOUNT, 0, 0));
        HFONT old = nullptr;
        if (self->font_) {
          old = static_cast<HFONT>(SelectObject(hdc, self->font_));
        }
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, fg);
        const LONG first_cp = static_cast<LONG>(
            SendMessageW(self->edit_, EM_LINEINDEX, first, 0));
        POINTL pt0{};
        SendMessageW(self->edit_, EM_POSFROMCHAR,
                     reinterpret_cast<WPARAM>(&pt0), first_cp);
        int line_h = 16;
        if (first + 1 < total) {
          const LONG next_cp = static_cast<LONG>(
              SendMessageW(self->edit_, EM_LINEINDEX, first + 1, 0));
          POINTL pt1{};
          SendMessageW(self->edit_, EM_POSFROMCHAR,
                       reinterpret_cast<WPARAM>(&pt1), next_cp);
          if (pt1.y > pt0.y) {
            line_h = static_cast<int>(pt1.y - pt0.y);
          }
        } else {
          TEXTMETRICW tm{};
          GetTextMetricsW(hdc, &tm);
          line_h = tm.tmHeight + tm.tmExternalLeading;
        }
        const int visible =
            (std::max)(1, static_cast<int>(rc.bottom - rc.top) /
                                  (std::max)(1, line_h) +
                              2);
        for (int i = 0; i < visible; ++i) {
          const int line = first + i;
          if (line >= total) {
            break;
          }
          const int y = static_cast<int>(pt0.y) + i * line_h;
          if (y > rc.bottom) {
            break;
          }
          const bool marked =
              self->bookmarks_.find(line) != self->bookmarks_.end();
          if (marked) {
            Gdiplus::Graphics gg(hdc);
            gg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            Gdiplus::SolidBrush mark(Gdiplus::Color(255, 34, 48, 62));
            gg.FillEllipse(&mark, 5.f, static_cast<Gdiplus::REAL>(y) + 5.f, 6.f,
                           6.f);
          }
          wchar_t buf[16];
          swprintf_s(buf, L"%d", line + 1);
          RECT tr{14, y, rc.right - 2, y + line_h};
          DrawTextW(hdc, buf, -1, &tr, DT_RIGHT | DT_TOP | DT_SINGLELINE);
        }
        if (old) {
          SelectObject(hdc, old);
        }
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_LBUTTONDBLCLK:
      if (self) {
        self->ToggleBookmarkAtCaret();
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void NotesWindow::ToggleBookmarkAtCaret() {
  if (!edit_) {
    return;
  }
  EnsureSourceEditForFormat();
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    // Source line numbers live in the page's source view; switch first so the
    // bookmark applies to the visible document.
    SetMarkdownSourceView(true);
  }
  int line = -1;
  if (MarkdownSourceActive()) {
    // Read the caret line from the page — the RichEdit hidden buffer's line
    // numbers do not correspond to the visible document.
    line = SourceViewCurrentLine();
  } else {
    CHARRANGE cr{};
    SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    line = static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  }
  if (line < 0) {
    return;
  }
  if (bookmarks_.count(line)) {
    bookmarks_.erase(line);
  } else {
    bookmarks_.insert(line);
  }
  RefreshGutter();
}

void NotesWindow::GotoBookmark(bool next) {
  if (!edit_ || bookmarks_.empty()) {
    return;
  }
  EnsureSourceEditForFormat();
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    SetMarkdownSourceView(true);
  }
  int cur = 0;
  if (MarkdownSourceActive()) {
    const int l = SourceViewCurrentLine();
    cur = l < 0 ? 0 : l;
  } else {
    CHARRANGE cr{};
    SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    cur = static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  }
  int target = -1;
  if (next) {
    auto it = bookmarks_.upper_bound(cur);
    target = (it != bookmarks_.end()) ? *it : *bookmarks_.begin();
  } else {
    auto it = bookmarks_.lower_bound(cur);
    if (it == bookmarks_.begin()) {
      target = *bookmarks_.rbegin();
    } else {
      --it;
      target = *it;
    }
  }
  if (target >= 0) {
    GotoLine(target);
  }
}

void NotesWindow::DuplicateCurrentLine() {
  if (!edit_) {
    return;
  }
  EnsureSourceEditForFormat();
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    SetMarkdownSourceView(true);
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"duplicateLine");
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  const int line =
      static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const LONG start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line, 0));
  const int total =
      static_cast<int>(SendMessageW(edit_, EM_GETLINECOUNT, 0, 0));
  LONG end = 0;
  if (line + 1 < total) {
    end = static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, line + 1, 0));
  } else {
    GETTEXTLENGTHEX tl{};
    tl.flags = GTL_DEFAULT | GTL_NUMCHARS;
    tl.codepage = 1200;
    end = static_cast<LONG>(
        SendMessageW(edit_, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&tl),
                     0));
  }
  if (end < start) {
    return;
  }
  std::wstring chunk(static_cast<size_t>(end - start) + 1, L'\0');
  TEXTRANGEW tr{};
  tr.chrg.cpMin = start;
  tr.chrg.cpMax = end;
  tr.lpstrText = chunk.data();
  SendMessageW(edit_, EM_GETTEXTRANGE, 0, reinterpret_cast<LPARAM>(&tr));
  chunk.resize(static_cast<size_t>(end - start));
  if (line + 1 >= total &&
      (chunk.empty() || (chunk.back() != L'\r' && chunk.back() != L'\n'))) {
    chunk.push_back(L'\r');
  }
  CHARRANGE ins{end, end};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&ins));
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(chunk.c_str()));
  MarkDirty();
  RefreshGutter();
}

void NotesWindow::MoveCurrentLine(int delta) {
  if (!edit_ || delta == 0) {
    return;
  }
  EnsureSourceEditForFormat();
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    SetMarkdownSourceView(true);
  }
  if (MarkdownSourceActive()) {
    web_.SourceCommand(delta < 0 ? L"moveLineUp" : L"moveLineDown");
    return;
  }
  CHARRANGE cr{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
  const int line =
      static_cast<int>(SendMessageW(edit_, EM_EXLINEFROMCHAR, 0, cr.cpMin));
  const int total =
      static_cast<int>(SendMessageW(edit_, EM_GETLINECOUNT, 0, 0));
  const int other = line + delta;
  if (other < 0 || other >= total) {
    return;
  }
  auto line_range = [&](int ln, LONG* a, LONG* b) {
    *a = static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, ln, 0));
    if (ln + 1 < total) {
      *b = static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, ln + 1, 0));
    } else {
      GETTEXTLENGTHEX tl{};
      tl.flags = GTL_DEFAULT | GTL_NUMCHARS;
      tl.codepage = 1200;
      *b = static_cast<LONG>(SendMessageW(
          edit_, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&tl), 0));
    }
  };
  LONG a0 = 0, a1 = 0, b0 = 0, b1 = 0;
  if (delta < 0) {
    line_range(other, &a0, &a1);
    line_range(line, &b0, &b1);
  } else {
    line_range(line, &a0, &a1);
    line_range(other, &b0, &b1);
  }
  auto grab = [&](LONG s, LONG e) {
    std::wstring out(static_cast<size_t>(e - s) + 1, L'\0');
    TEXTRANGEW tr{};
    tr.chrg.cpMin = s;
    tr.chrg.cpMax = e;
    tr.lpstrText = out.data();
    SendMessageW(edit_, EM_GETTEXTRANGE, 0, reinterpret_cast<LPARAM>(&tr));
    out.resize(static_cast<size_t>(e - s));
    return out;
  };
  std::wstring first = grab(a0, a1);
  std::wstring second = grab(b0, b1);
  const bool first_cr = !first.empty() && first.back() == L'\r';
  const bool second_cr = !second.empty() && second.back() == L'\r';
  if (first_cr && !second_cr) {
    first.pop_back();
    second.push_back(L'\r');
  }
  std::wstring swapped = second + first;
  CHARRANGE sel{a0, b1};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&sel));
  SendMessageW(edit_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(swapped.c_str()));
  // Restore caret on the moved line.
  const int new_line = other;
  const LONG new_start =
      static_cast<LONG>(SendMessageW(edit_, EM_LINEINDEX, new_line, 0));
  CHARRANGE caret{new_start, new_start};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&caret));
  // Keep bookmarks attached to content lines when swapping neighbors.
  const bool mark_a = bookmarks_.count(line) != 0;
  const bool mark_b = bookmarks_.count(other) != 0;
  if (mark_a) {
    bookmarks_.erase(line);
  }
  if (mark_b) {
    bookmarks_.erase(other);
  }
  if (mark_a) {
    bookmarks_.insert(other);
  }
  if (mark_b) {
    bookmarks_.insert(line);
  }
  MarkDirty();
  RefreshGutter();
}

void NotesWindow::RebuildOutline() {
  outline_lines_.clear();
  if (!outline_overlay_ ||
      (!IsWindowVisible(outline_overlay_) && !outline_)) {
    return;
  }
  SendMessageW(outline_overlay_, LB_RESETCONTENT, 0, 0);
  if (wysiwyg_) {
    SyncFromWysiwyg();
  }
  const std::wstring text = CurrentPlainText();
  int line = 0;
  size_t i = 0;
  bool in_fence = false;
  while (i <= text.size()) {
    size_t end = text.find(L'\n', i);
    if (end == std::wstring::npos) {
      end = text.size();
    }
    std::wstring raw = text.substr(i, end - i);
    while (!raw.empty() && raw.back() == L'\r') {
      raw.pop_back();
    }
    if (raw.rfind(L"```", 0) == 0 || raw.rfind(L"~~~", 0) == 0) {
      in_fence = !in_fence;
    } else if (!in_fence) {
      int level = 0;
      while (level < 6 && level < static_cast<int>(raw.size()) &&
             raw[static_cast<size_t>(level)] == L'#') {
        ++level;
      }
      if (level > 0 && static_cast<size_t>(level) < raw.size() &&
          raw[static_cast<size_t>(level)] == L' ') {
        std::wstring title(static_cast<size_t>(level - 1) * 2, L' ');
        title += raw.substr(static_cast<size_t>(level + 1));
        const int idx = static_cast<int>(SendMessageW(
            outline_overlay_, LB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(title.c_str())));
        if (idx >= 0) {
          outline_lines_.push_back(line);
        }
      }
    }
    ++line;
    if (end >= text.size()) {
      break;
    }
    i = end + 1;
  }
  if (outline_lines_.empty()) {
    SendMessageW(outline_overlay_, LB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"（暂无标题）"));
  }
}

void NotesWindow::JumpToOutline() {
  if (!outline_overlay_) {
    return;
  }
  const int sel =
      static_cast<int>(SendMessageW(outline_overlay_, LB_GETCURSEL, 0, 0));
  if (sel < 0 || sel >= static_cast<int>(outline_lines_.size())) {
    return;
  }
  const int line = outline_lines_[static_cast<size_t>(sel)];
  HideOutlineOverlay();
  if (PathLooksMarkdown() && wysiwyg_) {
    // Jump in source view so the line target is exact.
    if (!web_.IsSourceMode()) {
      SetMarkdownSourceView(true);
    }
    pending_goto_line_ = line;
    PostMessageW(hwnd_, WM_APP + 60, 0, 0);
    return;
  }
  GotoLine(line);
}

void NotesWindow::ShowOutlineOverlay() {
  if (!hwnd_) {
    return;
  }
  if (!outline_overlay_) {
    outline_overlay_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 0, 0, 260,
        320, hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOutlineId)),
        GetModuleHandleW(nullptr), nullptr);
    if (!outline_overlay_) {
      return;
    }
    SetWindowLongPtrW(outline_overlay_, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(NotesWindow::OutlineProc));
    if (ui_font_) {
      SendMessageW(outline_overlay_, WM_SETFONT,
                   reinterpret_cast<WPARAM>(ui_font_), TRUE);
    }
  }
  outline_ = true;
  RebuildOutline();
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int w = (std::min)(300, (std::max)(200, static_cast<int>(rc.right) / 3));
  const int count = static_cast<int>(
      SendMessageW(outline_overlay_, LB_GETCOUNT, 0, 0));
  const int h = (std::min)(420, (std::max)(72, count * 22 + 12));
  MoveWindow(outline_overlay_, rc.right - w - 16, 48, w, h, TRUE);
  ShowWindow(outline_overlay_, SW_SHOW);
  SetWindowPos(outline_overlay_, HWND_TOP, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  outline_ = true;
  if (count > 0) {
    SendMessageW(outline_overlay_, LB_SETCURSEL, 0, 0);
  }
  SetFocus(outline_overlay_);
}

void NotesWindow::HideOutlineOverlay() {
  outline_ = false;
  if (outline_overlay_) {
    ShowWindow(outline_overlay_, SW_HIDE);
  }
  if (menu_) {
    CheckMenuItem(menu_, kMenuOutline, MF_BYCOMMAND | MF_UNCHECKED);
  }
  if (tabs_) {
    InvalidateRect(tabs_, nullptr, FALSE);
  }
}

void NotesWindow::ToggleOutline() {
  // Floating overlay, not a resident rail (audit #22 / A案).
  if (outline_ && outline_overlay_ && IsWindowVisible(outline_overlay_)) {
    HideOutlineOverlay();
    FocusActiveEditor(false);
    return;
  }
  ShowOutlineOverlay();
  if (menu_) {
    CheckMenuItem(menu_, kMenuOutline, MF_BYCOMMAND | MF_CHECKED);
  }
  if (tabs_) {
    InvalidateRect(tabs_, nullptr, FALSE);
  }
}

LRESULT CALLBACK NotesWindow::OutlineProc(HWND hwnd, UINT msg, WPARAM wparam,
                                          LPARAM lparam) {
  auto* self = reinterpret_cast<NotesWindow*>(
      GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
  if (self && msg == WM_KEYDOWN) {
    if (wparam == VK_ESCAPE) {
      self->HideOutlineOverlay();
      self->FocusActiveEditor(false);
      return 0;
    }
    if (wparam == VK_RETURN) {
      self->JumpToOutline();
      return 0;
    }
  }
  if (self && msg == WM_LBUTTONDBLCLK) {
    self->JumpToOutline();
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void NotesWindow::ToggleFocus() {
  focus_ = !focus_;
  if (menu_) {
    CheckMenuItem(menu_, kMenuFocus,
                  MF_BYCOMMAND | (focus_ ? MF_CHECKED : MF_UNCHECKED));
  }
  LayoutClient();
}

void NotesWindow::ToggleTypewriter() {
  typewriter_ = !typewriter_;
  if (menu_) {
    CheckMenuItem(menu_, kMenuTypewriter,
                  MF_BYCOMMAND | (typewriter_ ? MF_CHECKED : MF_UNCHECKED));
  }
  if (typewriter_) {
    CenterCaret();
  }
  PersistViewSettings();
}

void NotesWindow::CenterCaret() {
  if (!edit_) {
    return;
  }
  CHARRANGE sel{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&sel));
  const LRESULT line =
      SendMessageW(edit_, EM_LINEFROMCHAR, static_cast<WPARAM>(sel.cpMin), 0);
  RECT rc{};
  GetClientRect(edit_, &rc);
  TEXTMETRICW tm{};
  HDC hdc = GetDC(edit_);
  HFONT old = nullptr;
  if (font_) {
    old = static_cast<HFONT>(SelectObject(hdc, font_));
  }
  GetTextMetricsW(hdc, &tm);
  if (old) {
    SelectObject(hdc, old);
  }
  ReleaseDC(edit_, hdc);
  const int visible =
      (std::max)(1, (static_cast<int>(rc.bottom - rc.top)) /
                        (std::max)(1, static_cast<int>(tm.tmHeight)));
  const int first = static_cast<int>(
      SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0));
  const int target = static_cast<int>(line) - visible / 2;
  const int delta = target - first;
  if (delta != 0) {
    SendMessageW(edit_, EM_LINESCROLL, 0, delta);
  }
}

namespace {

// Compile a user find regex under the AUDIT2/3 guards: pattern/haystack
// size caps and the catastrophic-backtracking heuristic (std::wregex has
// no timeout and runs on the UI thread). Whole-word is NOT baked into the
// pattern as \b — that only knows ASCII word chars, so Chinese whole-word
// search never matched; callers post-filter with
// findguard::WholeWordBoundariesOk instead.
bool CompileFindRegex(const std::wstring& pat, bool match_case,
                      size_t haystack_chars, std::wregex* out,
                      std::wstring* status_out) {
  if (const wchar_t* reason =
          findguard::RegexGuardReason(pat, haystack_chars)) {
    if (status_out) {
      *status_out = reason;
    }
    return false;
  }
  std::wregex::flag_type flags = std::regex_constants::ECMAScript;
  if (!match_case) {
    flags |= std::regex_constants::icase;
  }
  try {
    *out = std::wregex(pat, flags);
  } catch (const std::regex_error&) {
    if (status_out) {
      *status_out = L"正则表达式无效";
    }
    return false;
  }
  return true;
}

// Count regex matches honouring whole-word boundaries (dialog 共 N 处 must
// agree with what find/replace actually do). Caps at 10000 like the
// literal counter.
int CountRegexMatches(const std::wstring& hay, const std::wregex& re,
                      bool whole) {
  int n = 0;
  size_t pos = 0;
  while (pos <= hay.size()) {
    std::wsmatch m;
    if (!std::regex_search(hay.cbegin() + static_cast<ptrdiff_t>(pos),
                           hay.cend(), m, re)) {
      break;
    }
    const size_t start = pos + static_cast<size_t>(m.position(0));
    const size_t len = static_cast<size_t>(m.length(0));
    if (!whole || findguard::WholeWordBoundariesOk(hay, start, start + len)) {
      ++n;
      if (n >= 10000) break;
    }
    pos = start + (len == 0 ? 1 : len);
  }
  return n;
}

// Replace all regex matches in *text honouring whole-word boundaries.
// Returns the number actually replaced, or -1 when the guard/compile
// refused the pattern (status_out explains). Count and effect agree by
// construction — the old count-then-regex_replace could report a capped
// or whole-word-blind number.
int ReplaceRegexMatches(std::wstring* text, const std::wstring& pat,
                        const std::wstring& repl, bool match_case,
                        bool whole, std::wstring* status_out) {
  if (!text) {
    return -1;
  }
  std::wregex re;
  if (!CompileFindRegex(pat, match_case, text->size(), &re, status_out)) {
    return -1;
  }
  const std::wstring hay = *text;
  std::wstring out;
  out.reserve(hay.size());
  int n = 0;
  size_t pos = 0;
  while (pos <= hay.size()) {
    std::wsmatch m;
    if (!std::regex_search(hay.cbegin() + static_cast<ptrdiff_t>(pos),
                           hay.cend(), m, re)) {
      break;
    }
    const size_t start = pos + static_cast<size_t>(m.position(0));
    const size_t len = static_cast<size_t>(m.length(0));
    if (whole && !findguard::WholeWordBoundariesOk(hay, start, start + len)) {
      // Not a whole-word match: copy through the first char and retry
      // from the next position so an overlapping candidate can still hit.
      out.append(hay, pos, start - pos + 1);
      pos = start + 1;
      continue;
    }
    out.append(hay, pos, start - pos);
    out += m.format(repl);
    ++n;
    if (n >= 100000) {
      pos = start + len;
      break;
    }
    if (len == 0) {
      if (start < hay.size()) {
        out.push_back(hay[start]);
        pos = start + 1;
      } else {
        pos = start + 1;
      }
    } else {
      pos = start + len;
    }
  }
  if (pos < hay.size()) {
    out.append(hay, pos, std::wstring::npos);
  }
  if (n > 0) {
    *text = std::move(out);
  }
  return n;
}

}  // namespace

bool NotesWindow::RunFindOnce(bool down, bool wrap, bool match_case, bool whole,
                              std::wstring* status_out, bool sync_wysiwyg) {
  if (!edit_ || find_what_[0] == 0) {
    if (status_out) {
      *status_out = L"请输入查找内容";
    }
    return false;
  }
  if (find_regex_) {
    // Guard before dispatching to any engine (native std::wregex or the
    // source-view JS RegExp): neither has a timeout (AUDIT2/3 正则无超时).
    const size_t hay_chars =
        wysiwyg_ ? web_.CachedMarkdown().size()
                 : static_cast<size_t>((std::max)(
                       0, GetWindowTextLengthW(edit_)));
    if (const wchar_t* reason =
            findguard::RegexGuardReason(find_what_, hay_chars)) {
      if (status_out) {
        *status_out = reason;
      }
      return false;
    }
  }
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode() &&
      sync_wysiwyg && (find_regex_ || whole)) {
    // window.find is literal-only (no regex, no whole-word); run those searches
    // on the page's source text instead of falling back to a hidden buffer.
    SetMarkdownSourceView(true);
  }
  if (wysiwyg_ && web_.IsSourceMode() && sync_wysiwyg) {
    const std::wstring opts =
        std::wstring(L"{\"what\":\"") + JsonEscLib(find_what_) +
        L"\",\"match_case\":" + (match_case ? L"true" : L"false") +
        L",\"whole\":" + (whole ? L"true" : L"false") +
        L",\"regex\":" + (find_regex_ ? L"true" : L"false") +
        L",\"wrap\":" + (wrap ? L"true" : L"false") +
        L",\"direction\":\"" + (down ? L"next" : L"prev") + L"\"}";
    const std::wstring res = web_.SourceFind(opts, 400);
    const bool ok = res.find(L"\"ok\":true") != std::wstring::npos;
    if (status_out) {
      *status_out = ok ? L"" : L"未找到";
    }
    return ok;
  }
  if (wysiwyg_ && !web_.IsSourceMode() && sync_wysiwyg) {
    const bool found = web_.VisualFind(find_what_, match_case, !down, wrap);
    if (status_out) {
      *status_out = found ? L"" : L"未找到";
    }
    return found;
  }
  if (wysiwyg_ && sync_wysiwyg) {
    SyncFromWysiwyg();
  }

  auto select_range = [&](LONG a, LONG b) {
    CHARRANGE cr{a, b};
    SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
  };

  if (find_regex_) {
    const std::wstring hay = EditTextCpAligned();
    std::wregex re;
    if (!CompileFindRegex(find_what_, match_case, hay.size(), &re,
                          status_out)) {
      return false;
    }
    CHARRANGE sel{};
    SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&sel));
    auto try_forward = [&](size_t from) -> bool {
      // Loop (not a single search) so whole-word post-filtering and
      // zero-width matches can skip ahead to the next candidate.
      const size_t initial_from = from;
      bool first_candidate = true;
      while (from <= hay.size()) {
        std::wsmatch m;
        // Search a sub-range instead of copying hay.substr(from): the copy
        // is O(n) and the backward loop below runs it once per match.
        if (!std::regex_search(hay.cbegin() + static_cast<ptrdiff_t>(from),
                               hay.cend(), m, re) ||
            m.empty()) {
          return false;
        }
        const size_t abs_start = from + static_cast<size_t>(m.position(0));
        const size_t len = static_cast<size_t>(m.length(0));
        // 零宽匹配原地命中时前进 1 字符，防止重复查找死锁。
        if (first_candidate && len == 0 && abs_start == initial_from &&
            from < hay.size()) {
          first_candidate = false;
          ++from;
          continue;
        }
        first_candidate = false;
        if (whole &&
            !findguard::WholeWordBoundariesOk(hay, abs_start,
                                              abs_start + len)) {
          from = abs_start + (len == 0 ? 1 : len);
          continue;
        }
        const LONG start = static_cast<LONG>(abs_start);
        const LONG end = start + static_cast<LONG>(len);
        select_range(start, end);
        return true;
      }
      return false;
    };
    auto try_backward = [&](size_t until) -> bool {
      bool found = false;
      LONG best_s = 0;
      LONG best_e = 0;
      size_t pos = 0;
      while (pos < until) {
        std::wsmatch m;
        // Sub-range search on a copy-free view of hay; m.position(0) is
        // relative to the start iterator (pos), so abs still adds pos.
        if (!std::regex_search(hay.cbegin() + static_cast<ptrdiff_t>(pos),
                               hay.cend(), m, re) ||
            m.empty()) {
          break;
        }
        const size_t abs = pos + static_cast<size_t>(m.position(0));
        const size_t abs_end = abs + static_cast<size_t>(m.length(0));
        if (abs_end > until) {
          break;
        }
        if (whole && !findguard::WholeWordBoundariesOk(hay, abs, abs_end)) {
          pos = abs + (m.length(0) == 0 ? 1 : static_cast<size_t>(m.length(0)));
          continue;
        }
        found = true;
        best_s = static_cast<LONG>(abs);
        best_e = static_cast<LONG>(abs_end);
        pos = abs + (m.length(0) == 0 ? 1 : static_cast<size_t>(m.length(0)));
        if (pos >= until) {
          break;
        }
      }
      if (found) {
        select_range(best_s, best_e);
      }
      return found;
    };
    bool found = false;
    if (down) {
      const size_t from =
          (std::min)(hay.size(), static_cast<size_t>((std::max)(0L, sel.cpMax)));
      found = try_forward(from);
      if (!found && wrap) {
        found = try_forward(0);
      }
    } else {
      const size_t until =
          (std::min)(hay.size(), static_cast<size_t>((std::max)(0L, sel.cpMin)));
      found = try_backward(until);
      if (!found && wrap) {
        found = try_backward(hay.size());
      }
    }
    if (status_out) {
      *status_out = found ? L"" : L"未找到";
    }
    return found;
  }

  DWORD flags = 0;
  if (match_case) {
    flags |= FR_MATCHCASE;
  }
  if (whole) {
    flags |= FR_WHOLEWORD;
  }
  auto try_find = [&](LONG cp_min, LONG cp_max, bool search_down) -> bool {
    FINDTEXTEXW ft{};
    ft.chrg.cpMin = cp_min;
    ft.chrg.cpMax = cp_max;
    ft.lpstrText = find_what_;
    const LRESULT hit = SendMessageW(
        edit_, EM_FINDTEXTEXW, flags | (search_down ? FR_DOWN : 0),
        reinterpret_cast<LPARAM>(&ft));
    if (hit < 0) {
      return false;
    }
    SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&ft.chrgText));
    SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
    return true;
  };

  CHARRANGE sel{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&sel));
  bool found = false;
  if (down) {
    found = try_find(sel.cpMax, -1, true);
    if (!found && wrap) {
      found = try_find(0, -1, true);
    }
  } else {
    found = try_find(sel.cpMin, 0, false);
    if (!found && wrap) {
      const LONG doc_len = GetWindowTextLengthW(edit_);
      found = try_find(doc_len, 0, false);
    }
  }
  if (status_out) {
    *status_out = found ? L"" : L"未找到";
  }
  return found;
}

bool NotesWindow::RunReplaceOnce(bool match_case, bool whole, bool wrap,
                                 std::wstring* status_out) {
  if (!edit_) {
    return false;
  }
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    // Replacement works on source text; switch the Markdown page to its
    // source view first (same document) instead of editing a hidden buffer.
    SetMarkdownSourceView(true);
  }
  if (wysiwyg_ && web_.IsSourceMode()) {
    const std::wstring opts =
        std::wstring(L"{\"what\":\"") + JsonEscLib(find_what_) +
        L"\",\"replacement\":\"" + JsonEscLib(replace_with_) +
        L"\",\"match_case\":" + (match_case ? L"true" : L"false") +
        L",\"whole\":" + (whole ? L"true" : L"false") +
        L",\"regex\":" + (find_regex_ ? L"true" : L"false") +
        L",\"wrap\":" + (wrap ? L"true" : L"false") +
        L",\"direction\":\"next\",\"replace_current\":true}";
    const std::wstring res = web_.SourceFind(opts, 400);
    const bool replaced =
        res.find(L"\"replaced\":1") != std::wstring::npos;
    if (replaced) {
      // Selection moved past the replacement: advance to the next match.
      RunFindOnce(true, wrap, match_case, whole, status_out, true);
      return true;
    }
    // Nothing at the caret matched. The page already selected the next match;
    // calling RunFindOnce here too would skip it (it would search from the end
    // of the just-selected match) — report that selected match instead.
    const bool ok = res.find(L"\"ok\":true") != std::wstring::npos;
    if (status_out) {
      *status_out = ok ? L"" : L"未找到";
    }
    return ok;
  }
  if (wysiwyg_) {
    SyncFromWysiwyg();
  }
  bool replaced = false;
  CHARRANGE sel{};
  SendMessageW(edit_, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&sel));
  if (sel.cpMax > sel.cpMin) {
    if (find_regex_) {
      const std::wstring hay = EditTextCpAligned();
      if (sel.cpMin >= 0 &&
          static_cast<size_t>(sel.cpMax) <= hay.size()) {
        const std::wstring matched =
            hay.substr(static_cast<size_t>(sel.cpMin),
                       static_cast<size_t>(sel.cpMax - sel.cpMin));
        std::wregex re;
        if (!CompileFindRegex(find_what_, match_case, hay.size(), &re,
                              status_out)) {
          return false;
        }
        // Only replace when the selection is exactly a match (and, for
        // whole-word, sits on word boundaries incl. CJK neighbours).
        if ((!whole ||
             findguard::WholeWordBoundariesOk(
                 hay, static_cast<size_t>(sel.cpMin),
                 static_cast<size_t>(sel.cpMax))) &&
            std::regex_match(matched, re)) {
          const std::wstring repl =
              std::regex_replace(matched, re, std::wstring(replace_with_));
          SendMessageW(edit_, EM_REPLACESEL, TRUE,
                       reinterpret_cast<LPARAM>(repl.c_str()));
          replaced = true;
        }
      }
    } else {
      const std::wstring hay = EditTextCpAligned();
      if (sel.cpMin >= 0 && static_cast<size_t>(sel.cpMax) <= hay.size()) {
        const std::wstring selected =
            hay.substr(static_cast<size_t>(sel.cpMin),
                       static_cast<size_t>(sel.cpMax - sel.cpMin));
        const std::wstring target = find_what_;
        const bool same = match_case
                              ? (selected == target)
                              : (_wcsicmp(selected.c_str(), target.c_str()) == 0);
        if (same) {
          SendMessageW(edit_, EM_REPLACESEL, TRUE,
                       reinterpret_cast<LPARAM>(replace_with_));
          replaced = true;
        }
      }
    }
  }
  if (replaced && wysiwyg_) {
    int len = GetWindowTextLengthW(edit_);
    std::wstring updated(static_cast<size_t>(len) + 1, L'\0');
    if (len > 0) {
      GetWindowTextW(edit_, updated.data(), len + 1);
    }
    updated.resize(static_cast<size_t>(len));
    ApplyNativeTitleFromMarkdown(updated);
    web_.SetCachedMarkdown(updated);
    web_.SetMarkdown(updated, NoteBaseDir());
    MarkDirty();
  }
  return RunFindOnce(true, wrap, match_case, whole, status_out);
}

int NotesWindow::RunReplaceAll(bool match_case, bool whole) {
  if (!edit_ || find_what_[0] == 0) {
    return 0;
  }
  if (wysiwyg_ && PathLooksMarkdown() && !web_.IsSourceMode()) {
    SetMarkdownSourceView(true);
  }
  if (wysiwyg_ && web_.IsSourceMode()) {
    const std::wstring opts =
        std::wstring(L"{\"what\":\"") + JsonEscLib(find_what_) +
        L"\",\"replacement\":\"" + JsonEscLib(replace_with_) +
        L"\",\"match_case\":" + (match_case ? L"true" : L"false") +
        L",\"whole\":" + (whole ? L"true" : L"false") +
        L",\"regex\":" + (find_regex_ ? L"true" : L"false") +
        L",\"replace_all\":true}";
    const std::wstring res = web_.SourceFind(opts, 800);
    // Parse "count":N from the result JSON.
    int count = 0;
    const size_t cp = res.find(L"\"count\":");
    if (cp != std::wstring::npos) {
      count = _wtoi(res.c_str() + cp + 8);
    }
    return count;
  }
  if (wysiwyg_) {
    SyncFromWysiwyg();
  }
  if (find_regex_) {
    std::wstring out = EditTextCpAligned();
    const int n = ReplaceRegexMatches(&out, find_what_, replace_with_,
                                      match_case, whole, nullptr);
    if (n <= 0) {
      return 0;  // no match, or guard refused (dialog pre-check reports)
    }
    {
      SETTEXTEX st{};
      st.flags = ST_DEFAULT;
      st.codepage = 1200;
      SendMessageW(edit_, EM_SETTEXTEX, reinterpret_cast<WPARAM>(&st),
                   reinterpret_cast<LPARAM>(out.c_str()));
      if (wysiwyg_) {
        // 正则替换可能改到首行 H1：先回填原生标题框，否则随后保存会用
        // 旧标题重新拼回 "# 旧标题" 覆盖替换结果。
        ApplyNativeTitleFromMarkdown(out);
        web_.SetCachedMarkdown(out);
        web_.SetMarkdown(out, NoteBaseDir());
      }
      MarkDirty();
      RefreshGutter();
      return n;
    }
  }
  int n = 0;
  const LRESULT old_mask = SendMessageW(edit_, EM_GETEVENTMASK, 0, 0);
  SendMessageW(
      edit_, EM_SETEVENTMASK, 0,
      old_mask & ~static_cast<LRESULT>(ENM_CHANGE | ENM_SELCHANGE | ENM_SCROLL));
  SendMessageW(edit_, WM_SETREDRAW, FALSE, 0);
  CHARRANGE top{};
  top.cpMin = 0;
  top.cpMax = 0;
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&top));
  while (RunFindOnce(true, false, match_case, whole, nullptr, false)) {
    SendMessageW(edit_, EM_REPLACESEL, TRUE,
                 reinterpret_cast<LPARAM>(replace_with_));
    ++n;
    if (n > 100000) {
      break;
    }
  }
  SendMessageW(edit_, WM_SETREDRAW, TRUE, 0);
  SendMessageW(edit_, EM_SETEVENTMASK, 0, old_mask);
  InvalidateRect(edit_, nullptr, TRUE);
  if (n > 0) {
    if (wysiwyg_) {
      int len = GetWindowTextLengthW(edit_);
      std::wstring updated(static_cast<size_t>(len) + 1, L'\0');
      if (len > 0) {
        GetWindowTextW(edit_, updated.data(), len + 1);
      }
      updated.resize(static_cast<size_t>(len));
      ApplyNativeTitleFromMarkdown(updated);
      web_.SetCachedMarkdown(updated);
      web_.SetMarkdown(updated, NoteBaseDir());
    }
    status_full_text_dirty_ = true;
    MarkDirty();
    RefreshGutter();
    SchedulePreviewRefresh();
    UpdateStatusBar();
  }
  return n;
}

namespace {
bool TextEqualsMatch(const std::wstring& hay, size_t pos, const std::wstring& needle,
                     bool match_case, bool whole) {
  if (pos + needle.size() > hay.size()) {
    return false;
  }
  for (size_t i = 0; i < needle.size(); ++i) {
    wchar_t a = hay[pos + i];
    wchar_t b = needle[i];
    if (!match_case) {
      a = towlower(a);
      b = towlower(b);
    }
    if (a != b) {
      return false;
    }
  }
  if (whole) {
    // Same word-char definition as the regex/source-view paths (ASCII +
    // CJK ideographs), so whole-word means one thing everywhere.
    if (!findguard::WholeWordBoundariesOk(hay, pos, pos + needle.size())) {
      return false;
    }
  }
  return true;
}

int ReplaceAllInWideString(std::wstring* text, const std::wstring& find,
                           const std::wstring& repl, bool match_case,
                           bool whole) {
  if (!text || find.empty()) {
    return 0;
  }
  int n = 0;
  size_t pos = 0;
  while (pos < text->size()) {
    if (TextEqualsMatch(*text, pos, find, match_case, whole)) {
      text->replace(pos, find.size(), repl);
      pos += repl.size();
      ++n;
      if (n > 100000) {
        break;
      }
    } else {
      ++pos;
    }
  }
  return n;
}

int ReplaceAllRegexInWideString(std::wstring* text, const std::wstring& find,
                                const std::wstring& repl, bool match_case,
                                bool whole) {
  if (!text || find.empty()) {
    return 0;
  }
  // -1 = guard/compile refused; caller reports the tab as skipped.
  return ReplaceRegexMatches(text, find, repl, match_case, whole, nullptr);
}
}  // namespace

int NotesWindow::RunReplaceAllTabs(bool match_case, bool whole) {
  // AUDIT2 P0-4: non-current tabs used to be rewritten straight on disk —
  // no external-modification check, no note-type restriction, no undo, and
  // every failure was silent. Now: plan + validate every tab first, back
  // the whole batch up before touching anything (including the current
  // tab), skip-and-report anything unsafe, and roll the batch back if a
  // write fails midway. Undo for the batch = restore from the backup
  // directory named in the completion alert (manifest.txt maps each
  // backup file back to its original path).
  if (find_what_[0] == 0) {
    return 0;
  }
  EnsureTabStates();
  const std::wstring find = find_what_;
  const std::wstring repl = replace_with_;
  const bool use_regex = find_regex_;
  const int cur = tab_index_;

  struct Planned {
    size_t index = 0;
    std::wstring path;
    std::string original;
    std::string updated;
    std::wstring wide_updated;
    int n = 0;
  };
  std::vector<Planned> planned;
  std::vector<std::wstring> skipped;
  int skipped_safety = 0;  // skips the user must hear about even if nothing wrote
  auto skip = [&](const std::wstring& path, const wchar_t* reason,
                  bool safety) {
    skipped.push_back(FileBaseName(path) + L"（" + reason + L"）");
    if (safety) {
      ++skipped_safety;
    }
  };
  auto skipped_text = [&]() {
    std::wstring out;
    const size_t cap = 20;
    for (size_t i = 0; i < skipped.size() && i < cap; ++i) {
      out += L"\n· " + skipped[i];
    }
    if (skipped.size() > cap) {
      out += L"\n· 等共 " + std::to_wstring(skipped.size()) + L" 个页签";
    }
    return out;
  };

  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (static_cast<int>(i) == cur) {
      continue;
    }
    const std::wstring path = tab_paths_[i];
    if (PathIsLocked(path) || IsOnlineNotePath(path) ||
        IsVaultAccountsNotePath(path)) {
      skip(path, L"锁定/云端页签，不直接写盘", false);
      continue;
    }
    if (!PathIsReplaceableNoteFile(path)) {
      skip(path, L"非笔记文件类型", true);
      continue;
    }
    // Same file open twice (or hard-linked to the current/another planned
    // tab): writing it here would fight the editor / double-replace.
    bool duplicate = SameFileOnDisk(path, path_);
    for (const auto& pl : planned) {
      duplicate = duplicate || SameFileOnDisk(path, pl.path);
    }
    if (duplicate) {
      skip(path, L"与当前或另一页签是同一文件", true);
      continue;
    }
    const TabState* st =
        i < tab_states_.size() ? &tab_states_[i] : nullptr;
    if (!st || !st->disk_baseline_valid ||
        _wcsicmp(st->disk_baseline_path_key.c_str(),
                 NormalizePathKey(path).c_str()) != 0) {
      skip(path, L"缺少打开时版本基线，无法确认未被外部修改", true);
      continue;
    }
    std::string data;
    if (!ReadFileBytesStrict(path, &data)) {
      skip(path, L"无法读取文件", true);
      continue;
    }
    if (data.size() != st->disk_baseline_size ||
        HashFileBytes(data) != st->disk_baseline_hash) {
      // Content differs from what we last opened/saved: another program
      // (or a cloud pull we did not baseline) changed it. Never overwrite
      // that silently; the user can open the tab to adopt the new version.
      skip(path, L"打开后已被外部修改", true);
      continue;
    }
    if (data.empty()) {
      continue;  // nothing to match in an empty note
    }
    if (data.rfind("{\\rtf", 0) == 0) {
      skip(path, L"RTF 文件", true);
      continue;
    }
    std::wstring wide;
    TextFileEncoding enc = TextFileEncoding::Utf8;
    if (!DecodeTextFileBytes(data, &wide, &enc)) {
      skip(path, L"编码无法解码", true);
      continue;
    }
    // Lossy-decode guard: if decode->encode does not reproduce the exact
    // original bytes (ACP substitution, invalid UTF-8 under a BOM, ...),
    // rewriting the file would destroy characters outside the match.
    std::string roundtrip;
    if (!EncodeTextFileBytes(wide, enc, &roundtrip) || roundtrip != data) {
      skip(path, L"编码往返不一致，写入会丢字", true);
      continue;
    }
    const int n =
        use_regex
            ? ReplaceAllRegexInWideString(&wide, find, repl, match_case, whole)
            : ReplaceAllInWideString(&wide, find, repl, match_case, whole);
    if (n < 0) {
      skip(path, L"正则被守卫拒绝（过长/文档过大/可能灾难性回溯）", true);
      continue;
    }
    if (n == 0) {
      continue;
    }
    std::string bytes;
    if (!EncodeTextFileBytes(wide, enc, &bytes)) {
      skip(path, L"替换结果无法按原编码写入", true);
      continue;
    }
    // Replacement text the file's encoding cannot represent (e.g. emoji
    // into a GBK note) would be silently substituted by the encoder.
    std::wstring back;
    TextFileEncoding enc_back = TextFileEncoding::Utf8;
    if (!DecodeTextFileBytes(bytes, &back, &enc_back) || back != wide) {
      skip(path, L"替换文本含该文件编码无法表示的字符", true);
      continue;
    }
    Planned pl;
    pl.index = i;
    pl.path = path;
    pl.original = data;
    pl.updated = bytes;
    pl.wide_updated = wide;
    pl.n = n;
    planned.push_back(std::move(pl));
  }

  // Whole-batch backup before any write. If the backup cannot be made,
  // abort everything — a batch rewrite with no way back is the P0.
  std::wstring backup_dir;
  if (!planned.empty()) {
    const std::wstring parent = JoinPath(NativeDataDir(), L"replace_backups");
    CreateDirectoryW(parent.c_str(), nullptr);
    const DWORD parent_attr = GetFileAttributesW(parent.c_str());
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[32];
    swprintf_s(stamp, L"%04d%02d%02d-%02d%02d%02d-", now.wYear, now.wMonth,
               now.wDay, now.wHour, now.wMinute, now.wSecond);
    bool backup_ok =
        parent_attr != INVALID_FILE_ATTRIBUTES &&
        (parent_attr & FILE_ATTRIBUTE_DIRECTORY) &&
        !(parent_attr & FILE_ATTRIBUTE_REPARSE_POINT) &&
        CreateExclusiveRandomDir(parent, stamp, &backup_dir);
    std::wstring manifest;
    if (backup_ok) {
      for (size_t k = 0; k < planned.size() && backup_ok; ++k) {
        const std::wstring name =
            std::to_wstring(k + 1) + L"-" + FileBaseName(planned[k].path);
        backup_ok = WriteFileExclusiveNew(JoinPath(backup_dir, name),
                                          planned[k].original);
        manifest += planned[k].path + L"\t" + name + L"\r\n";
      }
      if (backup_ok) {
        backup_ok = WriteFileExclusiveNew(JoinPath(backup_dir, L"manifest.txt"),
                                          NarrowUtf8(manifest));
      }
    }
    if (!backup_ok) {
      MistAlert(hwnd_, L"全部替换",
                (L"无法创建替换前备份，已中止，未修改任何文件。" +
                 (backup_dir.empty()
                      ? std::wstring()
                      : L"\n\n备份目录：\n" + backup_dir))
                    .c_str(),
                MistMsgTone::Danger);
      return 0;
    }
  }

  int total = RunReplaceAll(match_case, whole);

  std::vector<const Planned*> written;
  const Planned* failed = nullptr;
  for (const auto& pl : planned) {
    // Re-verify immediately before writing: the file must still be the
    // exact bytes we planned against and backed up.
    std::string now_bytes;
    if (!ReadFileBytesStrict(pl.path, &now_bytes) ||
        now_bytes != pl.original ||
        !AtomicWriteUtf8File(pl.path, pl.updated, false)) {
      failed = &pl;
      break;
    }
    written.push_back(&pl);
    RefreshTabDiskBaseline(pl.path);
  }

  if (failed) {
    int rolled_back = 0;
    std::vector<std::wstring> rollback_failed;
    for (auto it = written.rbegin(); it != written.rend(); ++it) {
      if (AtomicWriteUtf8File((*it)->path, (*it)->original, false)) {
        ++rolled_back;
        RefreshTabDiskBaseline((*it)->path);
      } else {
        rollback_failed.push_back(FileBaseName((*it)->path));
        total += (*it)->n;  // still replaced on disk; count it honestly
      }
    }
    std::wstring msg = L"写入「" + FileBaseName(failed->path) +
                       L"」失败（文件可能刚被外部修改或占用），已回滚 " +
                       std::to_wstring(rolled_back) + L" 个文件。";
    if (!rollback_failed.empty()) {
      msg += L"\n以下文件回滚失败，仍为替换后内容：";
      for (const auto& name : rollback_failed) {
        msg += L"\n· " + name;
      }
    }
    msg += L"\n\n替换前备份：\n" + backup_dir +
           L"\n当前页签的替换保留在编辑器中，可用撤销恢复。";
    if (!skipped.empty()) {
      msg += L"\n\n跳过：" + skipped_text();
    }
    MistAlert(hwnd_, L"全部替换", msg.c_str(), MistMsgTone::Danger);
    return total;
  }

  int other_n = 0;
  for (const auto& pl : planned) {
    other_n += pl.n;
    if (PathIsCloudSynced(pl.path)) {
      if (const auto* L = FindNoteCloudLink(cloud_sync_, pl.path)) {
        std::wstring title = NoteDisplayName(pl.path, false);
        if (title.size() > 3 &&
            _wcsicmp(title.c_str() + title.size() - 3, L".md") == 0) {
          title.resize(title.size() - 3);
        }
        std::wstring orig_wide;
        std::wstring base_hash;
        if (DecodeTextFileBytes(pl.original, &orig_wide, nullptr) &&
            orig_wide != pl.wide_updated) {
          base_hash = NoteCloudBodyFingerprint(orig_wide);
        }
        QueueCloudNotePush(L->note_id, title, pl.wide_updated, L"", base_hash);
      }
    }
  }
  total += other_n;

  if (!planned.empty() || skipped_safety > 0) {
    std::wstring msg;
    if (!planned.empty()) {
      msg += L"已在 " + std::to_wstring(planned.size()) +
             L" 个其他页签文件中替换 " + std::to_wstring(other_n) +
             L" 处。\n\n替换前备份：\n" + backup_dir +
             L"\n如需撤销，将备份文件复制回原位置"
             L"（manifest.txt 记录对应关系）。";
    }
    if (!skipped.empty()) {
      if (!msg.empty()) {
        msg += L"\n\n";
      }
      msg += L"跳过以下页签（未修改）：" + skipped_text();
    }
    MistAlert(hwnd_, L"全部替换", msg.c_str(),
              skipped_safety > 0 ? MistMsgTone::Warn : MistMsgTone::Info);
  }
  return total;
}

void NotesWindow::ShowFind(bool replace) {
  MistWebDialog dlg;
  dlg.owner = hwnd_;
  dlg.frameless = true;
  dlg.topmost = false;  // Keep DeskTidy desktop band stable (no TOPMOST FG steal).
  dlg.disable_owner = false;  // Modeless-like: keep editor usable (Python).
  dlg.owner_accel = accel_;
  dlg.user_data_subdir = L"webview2-notes-find";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\notes_find.html");
  if (dlg.html_path.empty()) {
    MistAlert(hwnd_, L"查找", L"找不到 notes_find.html", MistMsgTone::Warn);
    return;
  }
  std::wstring status;
  dlg.build_state = [&]() {
    std::wstring json = L"{\"type\":\"state\",\"replace_mode\":";
    json += replace ? L"true" : L"false";
    json += L",\"find\":\"";
    json += MistJsonEscape(find_what_);
    json += L"\",\"replace\":\"";
    json += MistJsonEscape(replace_with_);
    json += L"\",\"match_case\":";
    json += find_match_case_ ? L"true" : L"false";
    json += L",\"whole_word\":";
    json += find_whole_word_ ? L"true" : L"false";
    json += L",\"regex\":";
    json += find_regex_ ? L"true" : L"false";
    json += L",\"wrap\":";
    json += find_wrap_ ? L"true" : L"false";
    json += L",\"all_tabs\":";
    json += find_all_tabs_ ? L"true" : L"false";
    json += L",\"status\":\"";
    json += MistJsonEscape(status);
    json += L"\"}";
    return json;
  };
  // Returns an error status when input exceeds the buffer cap: the old
  // _TRUNCATE silently searched/replaced for a 255-char prefix of what
  // the user typed (AUDIT2/3 查找串静默截断扩大误伤).
  auto sync_from_json = [&](const std::wstring& json) -> std::wstring {
    const std::wstring find_in = MistJsonStringField(json, L"find");
    const std::wstring repl_in = MistJsonStringField(json, L"replace");
    if (find_in.size() > findguard::kMaxFindChars ||
        repl_in.size() > findguard::kMaxFindChars) {
      return L"查找/替换内容过长（上限 " +
             std::to_wstring(findguard::kMaxFindChars) +
             L" 字符），未执行";
    }
    wcsncpy_s(find_what_, find_in.c_str(), _TRUNCATE);
    wcsncpy_s(replace_with_, repl_in.c_str(), _TRUNCATE);
    find_match_case_ = json.find(L"\"match_case\":true") != std::wstring::npos;
    find_whole_word_ = json.find(L"\"whole_word\":true") != std::wstring::npos;
    find_regex_ = json.find(L"\"regex\":true") != std::wstring::npos;
    find_wrap_ = json.find(L"\"wrap\":false") == std::wstring::npos;
    find_all_tabs_ = json.find(L"\"all_tabs\":true") != std::wstring::npos;
    return std::wstring();
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"close") {
      return true;
    }
    if (const std::wstring sync_err = sync_from_json(json);
        !sync_err.empty()) {
      status = sync_err;
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (find_regex_) {
      // Pre-check so replace/replace-all/source-view paths report the
      // guard refusal instead of a bare "已替换 0 处".
      const size_t hay_chars =
          wysiwyg_ ? web_.CachedMarkdown().size() : CurrentPlainText().size();
      if (const wchar_t* reason =
              findguard::RegexGuardReason(find_what_, hay_chars)) {
        status = reason;
        MistWebDialogPushState(&dlg);
        return false;
      }
    }
    auto match_count = [&]() -> int {
      // Count in the current document so the dialog can show 共 N 处
      // instead of a bare found/not-found (audit #18).
      if (find_what_[0] == 0) return 0;
      std::wstring hay = wysiwyg_ ? web_.CachedMarkdown()
                                  : CurrentPlainText();
      if (find_regex_) {
        // Count with the same semantics find/replace use (regex +
        // whole-word boundaries), not a literal substring count.
        std::wregex re;
        if (!CompileFindRegex(find_what_, find_match_case_, hay.size(),
                              &re, nullptr)) {
          return 0;
        }
        return CountRegexMatches(hay, re, find_whole_word_);
      }
      std::wstring needle = find_what_;
      if (!find_match_case_) {
        for (auto& ch : hay) ch = towlower(ch);
        for (auto& ch : needle) ch = towlower(ch);
      }
      int n = 0;
      size_t pos = 0;
      while ((pos = hay.find(needle, pos)) != std::wstring::npos) {
        if (!find_whole_word_ ||
            findguard::WholeWordBoundariesOk(hay, pos, pos + needle.size())) {
          ++n;
          if (n >= 10000) break;
        }
        pos += needle.size() ? needle.size() : 1;
      }
      return n;
    };
    if (id == L"find_next" || id == L"find_prev") {
      const bool found = RunFindOnce(id == L"find_next", find_wrap_,
                                     find_match_case_, find_whole_word_,
                                     &status);
      if (found) {
        status = L"共 " + std::to_wstring(match_count()) + L" 处匹配";
      }
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"replace") {
      RunReplaceOnce(find_match_case_, find_whole_word_, find_wrap_, &status);
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"replace_all") {
      if (find_all_tabs_ &&
          !MistConfirm(hwnd_, L"全部替换",
                       L"将在所有已打开的笔记页签中替换并写入文件。"
                       L"写入前会整批备份；被外部修改、非笔记文件、"
                       L"锁定/云端页签将被跳过并报告。确定继续？",
                       MistMsgTone::Warn)) {
        status = L"已取消";
        MistWebDialogPushState(&dlg);
        return false;
      }
      const int n =
          find_all_tabs_
              ? RunReplaceAllTabs(find_match_case_, find_whole_word_)
              : RunReplaceAll(find_match_case_, find_whole_word_);
      status = L"已替换 " + std::to_wstring(n) + L" 处";
      MistWebDialogPushState(&dlg);
      return false;
    }
    return false;
  };
  MistWebDialogRun(&dlg, replace ? L"替换" : L"查找", 460,
                   replace ? 330 : 280);
}

bool NotesWindow::ShowAccountLoginDialog() {
  const std::wstring html = MistFindAssetHtml(L"dialogs\\account_login.html");
  if (html.empty()) {
    return false;
  }
  bool logged_in = false;
  MistWebDialog dlg;
  dlg.owner = hwnd_;
  dlg.frameless = true;
  dlg.user_data_subdir = L"webview2-mist-account-login";
  dlg.html_path = html;
  dlg.build_state = []() -> std::wstring {
    return std::wstring(
               L"{\"type\":\"state\",\"mode\":\"login\",\"lang\":\"") +
           MistJsonEscape(WidenUtf8(CurrentLang())) + L"\"}";
  };
  // Login/register do blocking network I/O (up to ~60 s with a dead server).
  // Running them inside on_message froze the dialog: WebView2 delivers that
  // callback on the UI thread, so the spinner could not even paint. Keep
  // on_message non-blocking and hand the work to a worker thread; the result
  // comes back through on_deferred (WM_APP+81), which runs off the callback
  // stack. State shared with the worker lives in a shared_ptr so it cannot
  // dangle if the dialog closes early.
  struct AuthState {
    std::mutex mu;
    bool busy = false;
    std::wstring reply;  // pending reply JSON for the UI thread
    bool close = false;
    bool ok = false;
    // 成功 reply 已发、等页面落盘记住账号后 ack 再关窗（F2-6）；
    // ack 不来时兜底线程超时关窗，不挂死对话框。
    bool awaiting_remember_ack = false;
  };
  auto auth = std::make_shared<AuthState>();
  // Deferred op id for this dialog only — each dialog owns its on_deferred.
  constexpr WPARAM kDeferAuthResult = 1;
  dlg.on_message = [&, auth](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") return false;
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"resize") {
      // 新骨架高度 544（带横幅 588）：前端按 totp 同款协议请求长高。
      // height 是 @96 DPI 设计值，按窗口 DPI 缩放、保持中心不动、
      // 钳在工作区内；钳制范围 400–640 防异常值撑爆/压扁对话框。
      const int want = MistJsonIntField(json, L"height", 0);
      if (dlg.hwnd && want >= 400 && want <= 640) {
        const UINT dpi = GetDpiForWindow(dlg.hwnd);
        const int target_h = MulDiv(want, dpi ? static_cast<int>(dpi) : 96, 96);
        RECT rc{};
        if (GetWindowRect(dlg.hwnd, &rc)) {
          const int w = rc.right - rc.left;
          const int center_y = (rc.top + rc.bottom) / 2;
          int y = center_y - target_h / 2;
          HMONITOR mon =
              MonitorFromWindow(dlg.hwnd, MONITOR_DEFAULTTONEAREST);
          MONITORINFO mi{};
          mi.cbSize = sizeof(mi);
          if (GetMonitorInfoW(mon, &mi)) {
            const int max_y = mi.rcWork.bottom - target_h;
            if (y > max_y) y = max_y;
            if (y < mi.rcWork.top) y = mi.rcWork.top;
          }
          SetWindowPos(dlg.hwnd, nullptr, rc.left, y, w, target_h,
                       SWP_NOZORDER | SWP_NOACTIVATE);
        }
      }
      return false;
    }
    if (id == L"remember_ack") {
      std::lock_guard<std::mutex> lk(auth->mu);
      if (!auth->awaiting_remember_ack) {
        return false;  // 陈旧 ack 不关窗
      }
      auth->awaiting_remember_ack = false;
      return true;
    }
    if (id == L"cancel") {
      // Busy (login in flight): closing now would strand the worker result
      // and leave the session state ambiguous — veto like WM_CLOSE below.
      std::lock_guard<std::mutex> lk(auth->mu);
      if (auth->busy) {
        return false;
      }
      return true;
    }

    if (id == L"register") {
      // 注册入口已在 UI 关闭：账号由站长在服务端手动创建。
      // 保留明确答复，避免越界调用得到模糊的失败提示。
      MistWebDialogPostJson(
          &dlg,
          std::wstring(L"{\"type\":\"result\",\"ok\":false,\"error\":\"") +
              MistJsonEscape(Tr("login_register_closed")) + L"\"}");
      return false;
    }
    if (id == L"login") {
      // 注册已关闭，此分支只处理登录。
      const bool is_register = false;
      const std::wstring login = MistJsonStringField(json, L"login");
      std::wstring pass = MistJsonStringField(json, L"pass");
      const std::wstring display = MistJsonStringField(json, L"display");
      // 密码副本清零（P3，与 totp 登录框同口径）：本地副本 move 进
      // worker（不留第二份），worker 用完 SecureZeroMemory；重复提交
      // 被拒时本地副本就地清零。json 原文由 WebView 桥持有，不在此处。
      auto clear_pass = [&]() {
        if (!pass.empty()) {
          SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
          pass.clear();
        }
      };
      {
        std::lock_guard<std::mutex> lk(auth->mu);
        if (auth->busy) {
          clear_pass();
          return false;  // ignore double submit
        }
        auth->busy = true;
      }
      HWND hwnd = dlg.hwnd;
      std::thread([auth, is_register, login, pass = std::move(pass), display,
                   hwnd]() mutable {
        std::wstring reply;
        bool ok = false;
        bool close_after = false;
        if (!is_register) {
          VaultLoginError lerr = VaultLoginError::None;
          ok = VaultHttpLoginEx(login, pass, &lerr);
          if (ok) {
            // VaultHttpLoginEx 内部已尝试解锁主密钥；仅当仍未就绪时补一次，
            // 避免重复执行同步 Argon2id 派生拖慢登录。
            if (!VaultHttpHasMasterKey()) {
              VaultHttpUnlock(pass);
            }
          } else {
            const std::wstring reason = Tr(
                lerr == VaultLoginError::Network
                    ? "login_err_network"
                    : (lerr == VaultLoginError::Empty
                           ? "login_err_empty"
                           : (lerr == VaultLoginError::SessionChanged
                                  ? "login_err_session_changed"
                                  : "login_err_credentials")));
            reply = std::wstring(L"{\"type\":\"result\",\"ok\":false,"
                                 L"\"error\":\"") +
                    MistJsonEscape(reason) + L"\"}";
          }
        } else {
          std::wstring err;
          if (!VaultHttpRegister(login, pass, display, &err)) {
            const std::wstring msg =
                err.empty() ? L"注册失败，请稍后重试。" : err;
            reply = std::wstring(L"{\"type\":\"result\",\"ok\":false,"
                                 L"\"error\":\"") +
                    MistJsonEscape(msg) + L"\"}";
          } else if (!VaultHttpLogin(login, pass)) {
            reply = L"{\"type\":\"result\",\"ok\":false,"
                    L"\"error\":\"注册成功，但自动登录失败，请手动登录。\"}";
          } else {
            ok = true;
          }
        }
        if (!pass.empty()) {
          SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
          pass.clear();
        }
        if (ok) {
          // 回填实际登录账号：页面成功后才落盘「记住账号」，
          // 浏览器登录记授权账号而非输入框旧值。
          reply = std::wstring(L"{\"type\":\"result\",\"ok\":true,\"login\":\"") +
                  MistJsonEscape(VaultHttpSessionLogin()) + L"\"}";
          close_after = true;
        }
        {
          std::lock_guard<std::mutex> lk(auth->mu);
          auth->busy = false;
          auth->reply = std::move(reply);
          auth->ok = ok;
          auth->close = close_after;
        }
        if (hwnd) {
          PostMessageW(hwnd, WM_APP + 81, 1 /* auth result */, 0);
        }
      }).detach();
      return false;
    }
    if (id == L"browser_cancel") {
      VaultHttpCancelBrowserHandoff();
      return false;
    }
    if (id == L"browser_reopen") {
      VaultHttpReopenBrowserHandoff();
      return false;
    }
    if (id == L"browser_login") {
      {
        std::lock_guard<std::mutex> lk(auth->mu);
        if (auth->busy) {
          return false;
        }
        auth->busy = true;
      }
      HWND hwnd = dlg.hwnd;
      std::thread([auth, hwnd] {
        std::wstring err;
        const bool ok = VaultHttpBrowserHandoffLogin(&err);
        std::wstring reply;
        if (ok) {
          // 浏览器登录 reply 带实际授权账号（F2-6）：页面据此落盘
          // 记住账号，空 login 时页面不落盘也不清旧值。
          reply = std::wstring(
                      L"{\"type\":\"result\",\"ok\":true,\"login\":\"") +
                  MistJsonEscape(VaultHttpSessionLogin()) + L"\"}";
        } else {
          const std::wstring msg =
              err.empty() ? Tr("login_browser_failed_cancel") : err;
          reply = std::wstring(L"{\"type\":\"result\",\"ok\":false,"
                               L"\"error\":\"") +
                  MistJsonEscape(msg) + L"\"}";
        }
        {
          std::lock_guard<std::mutex> lk(auth->mu);
          auth->busy = false;
          auth->reply = std::move(reply);
          auth->ok = ok;
          auth->close = ok;
        }
        if (hwnd) {
          PostMessageW(hwnd, WM_APP + 81, 1 /* auth result */, 0);
        }
      }).detach();
      return false;
    }
    return false;
  };

  dlg.on_deferred = [&, auth](WPARAM op, LPARAM) {
    if (op != kDeferAuthResult) {
      return;
    }
    std::wstring reply;
    bool close_after = false;
    {
      std::lock_guard<std::mutex> lk(auth->mu);
      reply.swap(auth->reply);
      close_after = auth->close;
      if (auth->ok) {
        logged_in = true;
      }
    }
    if (!reply.empty()) {
      MistWebDialogPostJson(&dlg, reply);
    }
    if (close_after) {
      // 页面 ack 后关窗（F2-6）：立即关窗会与页面 localStorage
      // 落盘竞态，记住账号可能丢失。800ms 无 ack 兜底关窗。
      {
        std::lock_guard<std::mutex> lk(auth->mu);
        auth->awaiting_remember_ack = true;
      }
      HWND hwnd = dlg.hwnd;
      std::thread([auth, hwnd]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        bool still_waiting = false;
        {
          std::lock_guard<std::mutex> lk(auth->mu);
          still_waiting = auth->awaiting_remember_ack;
          auth->awaiting_remember_ack = false;
        }
        if (still_waiting && hwnd && IsWindow(hwnd)) {
          PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
      }).detach();
    }
  };

  dlg.on_close_request = [auth]() {
    std::lock_guard<std::mutex> lk(auth->mu);
    return !auth->busy;  // busy login: veto close until it settles
  };
  const std::wstring login_title = Tr("login_title_online_notes");
  // 初始高度同步新骨架 544；带横幅时前端 resize 请求 588。
  MistWebDialogRun(&dlg, login_title.c_str(), 400, 544);
  return logged_in;
}

void NotesWindow::EnsureLibraryCloudLogin() {
  if (VaultHttpLoggedIn()) return;
  if (ShowAccountLoginDialog()) {
    // 启动未登录时恢复的隔离队列可能从未起过 worker：先确保 worker 在，
    // 再唤醒它上传本账号的待推正文（异账号条目仍隔离）。
    EnsureCloudPushWorker();
    NoteCloudNotifyPushWorker();
    if (VaultHttpLoggedIn()) {
      // 登录成功统一 toast（密码登录与浏览器一键登录都收口到这里）：
      // 带账号名，并按主密钥现读结果区分已解锁/待解锁
      // （密码登录顺带解锁；浏览器登录无密码，多为待解锁，
      // 本机有 DPAPI 缓存主密钥时则已解锁）。
      last_session_init_ = true;
      last_session_logged_in_ = true;
      last_session_login_ = VaultHttpSessionLogin();
      last_session_fingerprint_init_ = true;
      last_session_fingerprint_ = VaultHttpSessionFileFingerprint();
      ++session_epoch_;  // 本地登录同样作废在途旧结果（B-P1-2）
      ShowToast(TrFmt(VaultHttpHasMasterKey()
                          ? "toast_account_signed_in_unlocked"
                          : "toast_account_signed_in_locked",
                      last_session_login_));
      if (sidebar_account_) {
        InvalidateRect(sidebar_account_, nullptr, TRUE);
      }
      // 登录成功收口：恢复文件菜单在线入口/↻，并插回启动时延期的
      // online:// 页签（不抢当前本地页焦点）。
      RestoreDeferredOnlineTabs();
      RefreshAccountChrome();
    }
  }
}

namespace {
// 24h 延迟删除在途取消表：防止 LoadAndSweepCloudSync 后台删云端笔记时，
// 用户刚把同一本地文件重新「转云」（复用同 note_id）被在途 DELETE 误删。
std::mutex g_cloud_delete_cancel_mu;
std::set<std::pair<std::wstring, int>> g_cloud_delete_cancelled;

void CancelPendingCloudDelete(const std::wstring& account, int note_id) {
  if (account.empty() || note_id <= 0) return;
  std::lock_guard<std::mutex> lk(g_cloud_delete_cancel_mu);
  g_cloud_delete_cancelled.insert({NoteCloudNormalizeAccount(account), note_id});
}

void ClearPendingCloudDeleteCancel(const std::wstring& account, int note_id) {
  if (account.empty() || note_id <= 0) return;
  std::lock_guard<std::mutex> lk(g_cloud_delete_cancel_mu);
  g_cloud_delete_cancelled.erase({NoteCloudNormalizeAccount(account), note_id});
}

bool IsPendingCloudDeleteCancelled(const std::wstring& account, int note_id) {
  if (account.empty() || note_id <= 0) return false;
  std::lock_guard<std::mutex> lk(g_cloud_delete_cancel_mu);
  return g_cloud_delete_cancelled.count(
             {NoteCloudNormalizeAccount(account), note_id}) > 0;
}
}  // namespace

void NotesWindow::LoadAndSweepCloudSync() {
  cloud_sync_ = LoadNoteCloudSync();
  const long long now = NoteCloudUnixNow();
  std::vector<int> due_ids;
  std::vector<int> abandoned_ids;
  for (const auto& d : cloud_sync_.pending_deletes) {
    if (d.note_id <= 0 || d.delete_after <= 0 || now < d.delete_after) {
      continue;
    }
    if (!NoteCloudPendingDeleteUsableForCurrent(d)) {
      // Foreign / legacy ownerless delete: never execute under this login.
      // It stays queued for its own account (explicit logout clears state
      // through the session path, not by deleting another account's note).
      continue;
    }
    //「转本地」schedules this delete as the tail of a copy-then-remove dance.
    // If the local file is gone by now the user did not end up with a local
    // copy either (deleted it, or the write was rolled back) — deleting the
    // cloud note here would erase the only remaining copy. Keep it instead.
    const NoteCloudLink* link = nullptr;
    for (const auto& L : cloud_sync_.links) {
      if (L.note_id == d.note_id &&
          L.account == NoteCloudCurrentAccount()) {
        link = &L;
        break;
      }
    }
    const bool has_local = link && !link->path.empty() &&
                           GetFileAttributesW(link->path.c_str()) !=
                               INVALID_FILE_ATTRIBUTES;
    if (has_local) {
      due_ids.push_back(d.note_id);
    } else {
      abandoned_ids.push_back(d.note_id);
    }
  }
  if (!abandoned_ids.empty()) {
    // Stop scheduling deletes that can never become safe.
    std::set<int> drop(abandoned_ids.begin(), abandoned_ids.end());
    cloud_sync_.pending_deletes.erase(
        std::remove_if(cloud_sync_.pending_deletes.begin(),
                       cloud_sync_.pending_deletes.end(),
                       [&drop](const NoteCloudPendingDelete& d) {
                         return drop.count(d.note_id) > 0 &&
                                NoteCloudPendingDeleteUsableForCurrent(d);
                       }),
        cloud_sync_.pending_deletes.end());
    SaveNoteCloudSync(cloud_sync_);
    LogLineA("[cloud] kept %d note(s) whose local copy is gone",
             static_cast<int>(abandoned_ids.size()));
  }
  if (!due_ids.empty()) {
    const std::wstring sweep_account = NoteCloudCurrentAccount();
    for (int id : due_ids) {
      ClearPendingCloudDeleteCancel(sweep_account, id);
    }
    const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
    std::thread([hwnd = hwnd_, due_ids = std::move(due_ids), sweep_account,
                 expected]() {
      if (!VaultHttpLoggedIn() ||
          NoteCloudCurrentAccount() != sweep_account) {
        return;
      }
      auto* deleted_ids = new std::vector<int>();
      for (int id : due_ids) {
        if (NoteCloudCurrentAccount() != sweep_account) {
          break;  // switched account mid-sweep: stop, keep the rest queued
        }
        if (IsPendingCloudDeleteCancelled(sweep_account, id)) {
          continue;  // 已重新转云：跳过删除，避免误删刚恢复同步的云端笔记
        }
        // 预检与发请求之间换号由请求内部复核中止（P1-2），不误删
        // 新账号里同 id 的笔记；中止后整批剩余条目保持排队。
        VaultRequestError req_err = VaultRequestError::None;
        if (VaultHttpDeleteNote(id, expected, &req_err)) {
          deleted_ids->push_back(id);
        } else if (req_err == VaultRequestError::SessionMismatch ||
                   req_err == VaultRequestError::NotLoggedIn) {
          break;
        }
      }
      if (deleted_ids->empty() || !hwnd || !IsWindow(hwnd) ||
          !PostMessageW(hwnd, WM_APP + 88, 0,
                        reinterpret_cast<LPARAM>(deleted_ids))) {
        delete deleted_ids;
      }
    }).detach();
  }
}

bool NotesWindow::PathIsCloudSynced(const std::wstring& path) const {
  if (path.empty() || IsVaultAccountsNotePath(path)) {
    return false;
  }
  if (IsOnlineNotePath(path)) {
    return true;
  }
  if (!VaultHttpLoggedIn()) {
    return false;
  }
  const auto* L = FindNoteCloudLink(cloud_sync_, path);
  return L && NoteCloudLinkUsableForCurrent(*L);
}

void NotesWindow::ReconcileCloudLinksWithRemote(
    const std::vector<VaultHttpNote>& remote_list) {
  const std::wstring root = NotesLibraryDir(true);
  auto norm_lower = [](std::wstring s) {
    for (auto& c : s) {
      if (c == L'/') c = L'\\';
      if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    while (!s.empty() && (s.back() == L'\\' || s.back() == L' ')) {
      s.pop_back();
    }
    return s;
  };
  auto file_exists = [](const std::wstring& p) {
    if (p.empty()) return false;
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
  };

  std::set<int> pending_delete_ids;
  for (const auto& d : cloud_sync_.pending_deletes) {
    if (d.note_id > 0 && NoteCloudPendingDeleteUsableForCurrent(d)) {
      pending_delete_ids.insert(d.note_id);
    }
  }

  // 构建 client_uid -> 真实存在的本地路径 索引（合并 notes_cloud_sync.json 与笔记库内的 .desknote_index.json）
  std::map<std::wstring, std::wstring> uid_to_local;
  for (const auto& L : cloud_sync_.links) {
    if (!L.client_uid.empty() && file_exists(L.path) &&
        (L.account.empty() || L.account == NoteCloudCurrentAccount())) {
      uid_to_local[norm_lower(L.client_uid)] = L.path;
    }
  }
  if (!root.empty()) {
    const auto idx = LoadLibraryUidIndex(root);
    for (const auto& kv : idx) {
      const std::wstring full = JoinPath(root, kv.first);
      if (!kv.second.empty() && file_exists(full)) {
        const std::wstring uk = norm_lower(kv.second);
        if (uid_to_local.find(uk) == uid_to_local.end()) {
          uid_to_local[uk] = full;
        }
      }
    }
  }

  bool changed = false;
  for (const auto& n : remote_list) {
    if (n.id <= 0 || pending_delete_ids.count(n.id)) {
      continue;
    }
    // 1. 已有 note_id 绑定且本地文件仍在：同步补齐 client_uid 并保持合并态
    bool matched_by_id = false;
    for (auto& L : cloud_sync_.links) {
      // A link owned by another account with a colliding note_id is a
      // different cloud note — never merge it into this account.
      // Legacy 无主链接必须同时满足 client_uid 兼容，且不把用户主动「转本地」
      // （L.sync == false）的条目静默拉回云同步。
      const bool uid_compat =
          L.client_uid.empty() || n.client_uid.empty() ||
          _wcsicmp(L.client_uid.c_str(), n.client_uid.c_str()) == 0;
      if (L.note_id == n.id && L.sync && file_exists(L.path) && uid_compat &&
          (L.account.empty() ||
           L.account == NoteCloudCurrentAccount())) {
        matched_by_id = true;
        if (L.client_uid.empty() && !n.client_uid.empty()) {
          L.client_uid = n.client_uid;
          changed = true;
        }
        if (L.account.empty()) {
          // Legacy link matched by note_id+uid against this account's own
          // remote list: stamp the owner now that identity is proven.
          L.account = NoteCloudCurrentAccount();
          changed = true;
        }
        break;
      }
    }
    if (matched_by_id) {
      continue;
    }
    // 2. 通过稳定唯一标识 client_uid 精准匹配（不受改名、改正文、重装影响）
    if (!n.client_uid.empty()) {
      const auto it = uid_to_local.find(norm_lower(n.client_uid));
      if (it != uid_to_local.end() && file_exists(it->second)) {
        NoteCloudUpsertLink(&cloud_sync_, it->second, n.id, true, n.client_uid);
        changed = true;
      }
    }
  }

  if (changed) {
    SaveNoteCloudSync(cloud_sync_);
    SaveLibraryUidIndex(root, cloud_sync_);
  }
}

namespace {
// Worker→UI notification (WM_APP+87): the push outcome, so a failed upload is
// visible instead of silently leaving local and cloud diverged.
constexpr UINT kMsgCloudPushFailed = WM_APP + 87;
// Cloud delete failed after the local row/tab was already removed.
constexpr UINT kMsgCloudDeleteFailed = WM_APP + 94;
// Push batch committed: status 待同步→已同步 event refresh (F2-16).
constexpr UINT kMsgCloudPushDone = WM_APP + 99;

// 冲突副本确定性 client_uid（F2-14）：同一账号/笔记/标题/冲突
// 基线/本地正文恒定同一 uid。服务端 CreateNote 是否按 client_uid
// 去重在代码内无协议注释可证，故不单靠它：创建前先 ListNotes
// 按 uid 查重（见 worker），uid 只是查重键 + 服务端若去重的双保险。
std::wstring ConflictCopyClientUid(const std::wstring& account, int note_id,
                                   const std::wstring& title,
                                   const std::wstring& base_hash,
                                   const std::wstring& ours_fp) {
  const std::wstring seed = account + L"|" + std::to_wstring(note_id) +
                            L"|" + title + L"|" + base_hash + L"|" +
                            ours_fp;
  auto fnv = [&seed](uint64_t hash) {
    for (wchar_t c : seed) {
      hash ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
      hash *= 1099511628211ULL;
      hash ^= static_cast<uint64_t>(static_cast<uint16_t>(c) >> 8);
      hash *= 1099511628211ULL;
    }
    return hash;
  };
  const uint64_t h1 = fnv(1469598103934665603ULL);
  const uint64_t h2 = fnv(1099511628211ULL ^ 0x9e3779b97f4a7c15ULL);
  wchar_t buf[40];
  swprintf_s(buf, L"%08llx-%04llx-5%03llx-%04llx-%012llx",
             static_cast<unsigned long long>(h1 >> 32),
             static_cast<unsigned long long>((h1 >> 16) & 0xffff),
             static_cast<unsigned long long>(h1 & 0xfff),
             static_cast<unsigned long long>(0x8000 | ((h2 >> 48) & 0x3fff)),
             static_cast<unsigned long long>(h2 & 0xffffffffffffULL));
  return buf;
}
// Backoff before retrying a failed batch. The queue keeps the latest body per
// note, so a retry never resurrects stale content.
constexpr unsigned kCloudPushRetryMs = 5000;
// Exponential backoff for repeated failures: a long offline stretch otherwise
// retries every 5s forever (thread wakeups + WinHTTP session churn). Capped so
// reconnecting still uploads within a minute.
constexpr unsigned kCloudPushRetryMaxMs = 60000;
}  // namespace

// Cap the in-memory body cache. Every opened online note stays here for the
// whole session otherwise; a long-running window walking a large library could
// hold hundreds of full note bodies. The current tab and any note whose push is
// still queued must survive, so eviction skips those and drops the oldest
// others (std::map keeps ids ascending, not LRU, but the working set is tiny).
void NotesWindow::RememberOnlineBody(int note_id, const std::wstring& title,
                                    const std::wstring& body,
                                    const std::wstring& expected_account) {
  if (note_id <= 0) {
    return;
  }
  online_body_cache_[note_id] = OnlineBodyCache{title, body};
  BumpOnlineNoteLocalVer(note_id);
  WriteOnlineDiskCache(note_id, body, false, expected_account);
  constexpr size_t kMaxBodies = 24;
  if (online_body_cache_.size() <= kMaxBodies) {
    return;
  }
  // Evict the least-recently written entry rather than the lowest note id.
  // std::map orders by id, so erasing from the front kept a stale low-id note
  // and dropped a just-used high-id one. A monotonic stamp per entry makes the
  // scan pick the actual oldest.
  static std::atomic<unsigned long long> s_seq{0};
  static std::mutex s_seq_mu;
  static std::map<int, unsigned long long> s_stamp;
  {
    std::lock_guard<std::mutex> lk(s_seq_mu);
    s_stamp[note_id] = ++s_seq;
    // Drop stamps for entries no longer cached (deleted/erased elsewhere).
    for (auto it = s_stamp.begin(); it != s_stamp.end();) {
      if (online_body_cache_.count(it->first) == 0) {
        it = s_stamp.erase(it);
      } else {
        ++it;
      }
    }
    const int keep_current =
        IsOnlineNotePath(path_) ? OnlineNoteIdFromPath(path_) : 0;
    while (online_body_cache_.size() > kMaxBodies && s_stamp.size() > 1) {
      int victim = 0;
      unsigned long long oldest = ~0ull;
      for (const auto& kv : s_stamp) {
        if (kv.first == keep_current || kv.first == note_id) {
          continue;
        }
        if (kv.second < oldest) {
          oldest = kv.second;
          victim = kv.first;
        }
      }
      if (victim == 0) {
        break;  // only protected entries left
      }
      online_body_cache_.erase(victim);
      s_stamp.erase(victim);
    }
  }
}

void NotesWindow::QueueCloudNotePush(int note_id, std::wstring title,
                                     std::wstring body,
                                     const std::wstring& account_override,
                                     const std::wstring& base_override) {
  if (note_id <= 0) {
    return;
  }
  if (title.empty()) {
    title = L"未命名";
  }
  const bool attributed =
      !account_override.empty() &&
      NoteCloudNormalizeAccount(account_override) !=
          NoteCloudCurrentAccount();
  // Conflict base = cloud body this edit chain started from (the cache
  // still holds it; RememberOnlineBody below replaces it with the new
  // body). Enqueue preserves the first base across the chain. An explicit
  // base (pre-save disk body, logged-out path) wins over the cache guess.
  std::wstring base_hash = base_override;
  if (base_hash.empty() && !attributed) {
    if (auto it = online_body_cache_.find(note_id);
        it != online_body_cache_.end() && it->second.body != body) {
      base_hash = NoteCloudBodyFingerprint(it->second.body);
    }
  }
  if (!attributed) {
    RememberOnlineBody(note_id, title, body);
  }
  // Attributed (logged-out / foreign-account) bodies must not enter the
  // current session's memory/disk body cache: the disk cache is keyed by
  // the signed-in account, so remembering here would file another
  // account's body under this account's note id.
  g_cloud_push_notify_hwnd.store(hwnd_, std::memory_order_release);
  if (account_override.empty()) {
    NoteCloudPushEnqueue(note_id, title, body, base_hash);
  } else {
    NoteCloudPushEnqueueForAccount(note_id, title, body, base_hash,
                                   account_override);
  }
  EnsureCloudPushWorker();
}

void NotesWindow::EnsureCloudPushWorker() {
  // One worker thread + latest-wins queue (state lives in notes_cloud_sync so
  // it survives this window). The old detached-thread-per-save spawned
  // unbounded threads and let an older request finish after a newer one.
  if (!NoteCloudPushMarkWorkerStarted()) {
    return;
  }
  // The push outcome goes back via PostMessage to the latest active window.
  std::thread([]() {
    unsigned backoff_ms = kCloudPushRetryMs;
    for (;;) {
      // TakeAll only hands out entries owned by the current session account;
      // foreign/ownerless entries stay queued in isolation and never wake
      // an upload under another account (empty batch → park until notify).
      auto batch = NoteCloudPushTakeAll();
      if (batch.empty()) {
        // Sleep only when nothing is queued; backoff waits below loop straight
        // back to TakeAll() instead of falling into a second 1-hour sleep.
        NoteCloudPushWaitForRetry(1000u * 60u * 60u);
        continue;
      }
      // Logged out between TakeAll and here (concurrent logout): keep the
      // batch queued instead of dropping it. If the logout already cleared
      // the queue, Requeue is a no-op and nothing is resurrected.
      if (!VaultHttpLoggedIn()) {
        NoteCloudPushRequeue(batch);
        NoteCloudPushWaitForRetry(backoff_ms);
        backoff_ms = (std::min)(backoff_ms * 2, kCloudPushRetryMaxMs);
        continue;
      }
      const uint64_t batch_gen = VaultHttpSessionGeneration();
      NoteCloudPushBatch failed_batch;
      NoteCloudPushBatch ok_batch;
      NoteCloudPushBatch deferred_batch;  // session changed mid-batch
      // Drop permanently rejected pushes: 413 (body exceeds cap) and 404 (note
      // deleted on server) will never succeed on retry.
      std::vector<int> permanent_fail;
      bool auth_expired = false;
      for (const auto& kv : batch) {
        // 上传前逐条校验：当前会话账号必须与入队账号一致且会话代次未变。
        // 并发登出/换号时剩余条目整批隔离回队，绝不用新会话上传旧正文；
        // 已在途的那一条用的是旧账号自己的 token，不构成串号。
        if (VaultHttpSessionGeneration() != batch_gen ||
            NoteCloudCurrentAccount() != kv.second.account ||
            kv.second.account.empty()) {
          deferred_batch.emplace(kv.first, kv.second);
          continue;
        }
        // 上面的预检只是快速隔离；真正的防串号在请求内部：把校验时的
        // 代次+入队账号作为 expected 传进去，请求在取 token 的同一
        // 快照上复核，预检与发请求之间换号也中止不发（P1-2）。
        VaultExpectedSession expected;
        expected.generation = batch_gen;
        expected.account = kv.second.account;
        expected.enabled = true;
        // Conflict gate: if the cloud body moved since this edit chain's
        // base (another device / session), never silently overwrite it.
        // Keep the remote note as-is and save our body as a clearly named
        // conflict copy, then tell the user. Unknown base (legacy queue)
        // skips the gate rather than guessing.
        VaultRequestError get_err = VaultRequestError::None;
        if (!kv.second.base_hash.empty()) {
          VaultHttpNote remote;
          if (!VaultHttpGetNote(kv.first.note_id, &remote, expected, &get_err) ||
              remote.id != kv.first.note_id) {
            // 冲突预检失败绝不穿透 PUT 覆写远端：按会话异常隔离回队，其余进失败退避重试
            if (get_err == VaultRequestError::SessionMismatch ||
                get_err == VaultRequestError::NotLoggedIn) {
              deferred_batch.emplace(kv.first, kv.second);
            } else {
              failed_batch.emplace(kv.first, kv.second);
            }
            continue;
          }
          if (remote.id == kv.first.note_id) {
            const std::wstring remote_fp =
                NoteCloudBodyFingerprint(remote.body);
            const std::wstring ours_fp =
                NoteCloudBodyFingerprint(kv.second.body);
            if (remote_fp != kv.second.base_hash && remote_fp != ours_fp) {
              VaultHttpNote copy;
              const std::wstring copy_title =
                  kv.second.title + L"（冲突副本）";
              const std::wstring copy_uid = ConflictCopyClientUid(
                  kv.second.account, kv.first.note_id, kv.second.title,
                  kv.second.base_hash, ours_fp);
              VaultRequestError copy_err = VaultRequestError::None;
              // 幂等（F2-14）：上次 CreateNote 可能已在服务端成功
              // 但响应丢失/进程退出，重试前按确定性 uid 查重，
              // 已有副本直接视为完成，绝不重复制造。查重失败
              // （含会话变化）不盲创，按 copy_err 分类回队。
              bool copy_done = false;
              {
                std::vector<VaultHttpNote> existing;
                if (VaultHttpListNotes(&existing, expected, &copy_err)) {
                  for (const auto& e : existing) {
                    if (!e.client_uid.empty() &&
                        _wcsicmp(e.client_uid.c_str(), copy_uid.c_str()) ==
                            0) {
                      copy = e;
                      copy_done = copy.id > 0;
                      break;
                    }
                  }
                } else {
                  if (copy_err == VaultRequestError::SessionMismatch ||
                      copy_err == VaultRequestError::NotLoggedIn) {
                    deferred_batch.emplace(kv.first, kv.second);
                  } else {
                    failed_batch.emplace(kv.first, kv.second);
                  }
                  continue;
                }
              }
              if (copy_done ||
                  (VaultHttpCreateNote(copy_title, kv.second.body, &copy,
                                       expected, &copy_err, copy_uid) &&
                   copy.id > 0)) {
                ok_batch.emplace(kv.first, kv.second);
                LogLineA("[notes] cloud conflict on note %d: remote kept, "
                         "local saved as conflict copy %d",
                         kv.first.note_id, copy.id);
                HWND hwnd =
                    g_cloud_push_notify_hwnd.load(std::memory_order_acquire);
                if (hwnd && IsWindow(hwnd)) {
                  PostMessageW(hwnd, WM_APP + 97, 0, 0);
                }
                continue;
              }
              // Copy failed: keep queued and retry, do not overwrite.
              // 会话已变化（未发请求）走隔离回队，不计失败退避。
              if (copy_err == VaultRequestError::SessionMismatch ||
                  copy_err == VaultRequestError::NotLoggedIn) {
                deferred_batch.emplace(kv.first, kv.second);
              } else {
                failed_batch.emplace(kv.first, kv.second);
              }
              continue;
            }
          }
        }
        VaultHttpNote updated;
        int status = 0;
        VaultRequestError upd_err = VaultRequestError::None;
        if (VaultHttpUpdateNote(kv.first.note_id, kv.second.title, kv.second.body,
                                &updated, expected, &upd_err, &status)) {
          ok_batch.emplace(kv.first, kv.second);
        } else if (upd_err == VaultRequestError::SessionMismatch ||
                   upd_err == VaultRequestError::NotLoggedIn) {
          // 预检后、发请求前换号：请求未发出，整条隔离回队等原账号，
          // 不计失败、不进永久失败、不触发 401 清理。
          deferred_batch.emplace(kv.first, kv.second);
        } else if (status == 413 || status == 404) {
          permanent_fail.push_back(kv.first.note_id);
        } else {
          if (status == 401) {
            auth_expired = true;
          }
          failed_batch.emplace(kv.first, kv.second);
        }
      }
      if (!deferred_batch.empty()) {
        LogLineA("[notes] push deferred for %zu note(s): session account "
                 "changed mid-batch; entries kept isolated",
                 deferred_batch.size());
        NoteCloudPushRequeue(deferred_batch);
      }
      if (auth_expired) {
        // VaultClient::Request 遇到 401 已通过 ClearSessionIfTokenMatches 按旧 token
        // 原子清理了过期会话。待推队列已按账号隔离（account 字段），保留失败批次
        // 供用户重新登录原账号后自动续传，不再销毁未上传的纯在线笔记编辑。
        if (!failed_batch.empty()) {
          NoteCloudPushRequeue(failed_batch);
          failed_batch.clear();
        }
      }
      if (!ok_batch.empty()) {
        // Drop the committed bodies from the on-disk pending mirror so a later
        // crash recovery does not re-upload them.
        NoteCloudPushCommitBatch(ok_batch);
        HWND hwnd = g_cloud_push_notify_hwnd.load(std::memory_order_acquire);
        if (hwnd && IsWindow(hwnd)) {
          PostMessageW(hwnd, kMsgCloudPushDone, 0, 0);
        }
      }
      if (!permanent_fail.empty()) {
        // Drop permanently-rejected bodies from the disk mirror too.
        NoteCloudPushBatch perm;
        for (int id : permanent_fail) {
          for (const auto& kv : batch) {
            if (kv.first.note_id == id) {
              perm.emplace(kv.first, kv.second);
              break;
            }
          }
        }
        NoteCloudPushCommitBatch(perm);  // erases inflight; drops from snapshot
        LogLineA("[notes] dropped %zu cloud push(es) rejected with 413 "
                 "(note body exceeds server cap)",
                 permanent_fail.size());
        HWND hwnd = g_cloud_push_notify_hwnd.load(std::memory_order_acquire);
        if (hwnd && IsWindow(hwnd)) {
          PostMessageW(hwnd, kMsgCloudPushFailed,
                       static_cast<WPARAM>(permanent_fail.size()), 0);
        }
      }
      if (!failed_batch.empty()) {
        // Re-queue only what failed so succeeded notes are not re-uploaded.
        const int failed = static_cast<int>(failed_batch.size());
        NoteCloudPushRequeue(failed_batch);
        HWND hwnd = g_cloud_push_notify_hwnd.load(std::memory_order_acquire);
        if (hwnd && IsWindow(hwnd)) {
          PostMessageW(hwnd, kMsgCloudPushFailed,
                       static_cast<WPARAM>(failed), 0);
        }
        NoteCloudPushWaitForRetry(backoff_ms);
        backoff_ms = (std::min)(backoff_ms * 2, kCloudPushRetryMaxMs);
      } else {
        backoff_ms = kCloudPushRetryMs;  // healthy again — reset the ramp
      }
    }
  }).detach();
}

void NotesWindow::EnsureLibraryRail() {
  if (library_web_.Host()) {
    return;
  }
  library_web_.SetKind(NotesWebView::Kind::kLibrary);
  if (!library_web_.Create(hwnd_)) {
    return;
  }
  library_web_.on_library_action = [this](const std::wstring& json) {
    // Nested MistConfirm / PromptText inside WebMessageReceived freezes the
    // host (same pattern as settings / notes_library / snapshot_ui).
    pending_library_actions_.push_back(json);
    if (hwnd_) {
      PostMessageW(hwnd_, WM_APP + 84, 0, 0);
    }
  };
  library_web_.ShowLibrary(L"{\"logged_in\":false,\"online\":[],\"local\":[]}");
}

void NotesWindow::UpdateLibraryRailActiveOnly() {
  if (!library_web_.Host() || !library_web_.Ready()) {
    return;
  }
  // Selection highlight only — no disk peek, no cloud list round-trip.
  // applyActive only flips .on classes. The old applyState(window.__lib)
  // re-rendered the whole list on every tab switch (innerHTML rebuild → scroll
  // jump, hover loss) just to move the highlight.
  std::wstring script =
      L"(function(){try{if(typeof window.applyActive!=='function'){"
      L"return;}window.applyActive(\"";
  script += JsonEscLib(path_);
  script += L"\");}catch(e){}})();";
  library_web_.EvalScript(script);
}

void NotesWindow::DismissLibraryMenu() {
  if (library_web_.Host() && library_web_.Ready()) {
    library_web_.EvalScript(
        L"if(typeof window.hideMenu==='function')window.hideMenu();");
  }
}

// Patch a single rail row's title in place. Used on title edits so typing does
// not re-enumerate the whole library and rebuild the rail's innerHTML on every
// input burst (PushLibraryRailState is O(files) + one stat per file).
void NotesWindow::UpdateLibraryRailTitleOnly(const std::wstring& path) {
  if (path.empty() || !library_web_.Host() || !library_web_.Ready()) {
    return;
  }
  const std::wstring title = NoteDisplayName(path, false);
  std::wstring script =
      L"(function(){try{if(typeof window.patchRowTitle!=='function'){"
      L"return;}window.patchRowTitle(\"";
  script += JsonEscLib(path);
  script += L"\",\"";
  script += JsonEscLib(title);
  script += L"\");}catch(e){}})();";
  library_web_.EvalScript(script);
}

namespace {
// 资料库列表 worker→UI 载荷（WM_APP+85）：结果绑定期望会话与本地
// 代次，应用前双校验（B-P1-2）。
struct LibraryListResult {
  bool ok = false;
  std::vector<VaultHttpNote> notes;
  VaultExpectedSession expected;
  uint64_t epoch = 0;
};
}  // namespace

void NotesWindow::EnsureLibraryListFetch() {
  if (!VaultHttpLoggedIn()) {
    return;  // 未登录不拉云端列表，省空转线程
  }
  // A worker whose PostMessageW failed (window mid-teardown) never clears the
  // busy flag, and then the online list can never refresh again for the life of
  // the session. Treat a "busy" state older than the request budget as stale.
  if (library_list_busy_) {
    constexpr ULONGLONG kStaleMs = 120000;  // 2 min >> worst-case retry budget
    if (GetTickCount64() - library_list_busy_since_ < kStaleMs) {
      library_list_refresh_pending_ = true;
      return;
    }
    library_list_busy_ = false;  // stale marker — fall through and retry
  }
  library_list_busy_ = true;
  library_list_busy_since_ = GetTickCount64();
  // 捕获期望会话（代次+账号原子快照）与本地代次：请求内部按期望
  // 复核 token，兄弟进程换号不递增本进程代次、靠账号比对中止；
  // 结果应用前再核本地代次+账号（B-P1-2）。Only hwnd is captured
  // (no `this`): if the window dies before completion, PostMessage
  // fails and the payload is freed here.
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  const uint64_t epoch = session_epoch_;
  std::thread([hwnd = hwnd_, expected, epoch]() {
    auto* res = new LibraryListResult();
    res->expected = expected;
    res->epoch = epoch;
    VaultRequestError err = VaultRequestError::None;
    res->ok = VaultHttpListNotes(&res->notes, expected, &err);
    std::vector<int> prefetch_ids;
    if (res->ok && !res->notes.empty() &&
        NoteCloudCurrentAccount() == expected.account) {
      // 收集最近 6 篇尚未命中本地磁盘缓存的云笔记，在列表返回后低优先级静默预取。
      for (const auto& item : res->notes) {
        if (item.id <= 0) continue;
        const std::wstring cache_p = OnlineDiskCachePath(item.id);
        if (GetFileAttributesW(cache_p.c_str()) == INVALID_FILE_ATTRIBUTES) {
          prefetch_ids.push_back(item.id);
          if (prefetch_ids.size() >= 6) break;
        }
      }
    }
    if (!PostMessageW(hwnd, WM_APP + 85, 0,
                      reinterpret_cast<LPARAM>(res))) {
      delete res;
      return;
    }
    // 后台低优先级预取热点云笔记正文落盘，让后续点击瞬间打开。
    // 请求与落盘都绑定期望账号，换号即停、绝不串号落盘。
    if (!prefetch_ids.empty() && IsWindow(hwnd)) {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      for (int pid : prefetch_ids) {
        if (!IsWindow(hwnd) ||
            NoteCloudCurrentAccount() != expected.account) {
          break;
        }
        VaultHttpNote n{};
        if (VaultHttpGetNote(pid, &n, expected, nullptr) && n.id > 0) {
          const std::wstring wide =
              ReconcileOnlineMarkdownTitle(n.body, n.title);
          WriteOnlineDiskCache(n.id, wide, true, expected.account);
        }
      }
    }
  }).detach();
}

void NotesWindow::PushLibraryRailState(bool refresh_online) {
  if (!library_web_.Host()) {
    return;
  }
  if (!VaultHttpLoggedIn()) {
    library_online_cache_.clear();
    library_online_stale_ = true;
    library_list_loaded_once_ = false;
  } else if (refresh_online || library_online_stale_ ||
             !library_list_loaded_once_) {
    // Async fetch — see EnsureLibraryListFetch. The rail renders whatever the
    // cache holds (possibly empty) and refreshes when WM_APP+85 lands.
    //
    // The old `cache.empty()` condition re-fetched on every push once the
    // account genuinely had no online notes: WM_APP+85 clears the cache, then
    // PushLibraryRailState sees it empty and starts another request, forever.
    // `library_list_loaded_once_` marks "we have an answer"; staleness alone
    // drives refresh after that.
    EnsureLibraryListFetch();
  }
  wchar_t qbuf[256]{};
  if (sidebar_search_) {
    GetWindowTextW(sidebar_search_, qbuf, 256);
  }
  const std::wstring query = qbuf;
  // One prefs read per push — NotesLibraryDir loads the prefs JSON each call.
  const std::wstring root = NotesLibraryDir(false);
  // Per-push existence cache. This function stats every cloud link and every
  // matched file, and ran several times per user action (title keystroke,
  // save, sidebar rebuild). One map lookup per path instead of repeated disk
  // round-trips; invalidated on every push so it never goes stale.
  std::map<std::wstring, bool> exists_cache;
  auto path_exists = [&](const std::wstring& p) -> bool {
    if (p.empty()) {
      return false;
    }
    const auto it = exists_cache.find(p);
    if (it != exists_cache.end()) {
      return it->second;
    }
    const bool ok = GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
    exists_cache.emplace(p, ok);
    return ok;
  };
  std::vector<NoteSearchHit> body_hits;
  const bool local_matched = !query.empty();
  if (local_matched) {
    // Load search prefs once per window — LoadAppPrefs() re-reads the JSON
    // from disk on every debounced keystroke otherwise.
    if (!sidebar_search_prefs_loaded_) {
      const AppPrefs prefs = LoadAppPrefs();
      notes_search_case_sensitive_ = prefs.notes_search_case_sensitive;
      notes_search_max_hits_ = prefs.notes_search_max_hits;
      notes_search_max_file_bytes_ = prefs.notes_search_max_file_bytes;
      sidebar_search_prefs_loaded_ = true;
    }
    // Full-text (file name + body) match on the host side. The WebView rail
    // only holds titles, so body hits must be computed here — the rail shows
    // exactly the hit set, line + preview included.
    body_hits = SearchNotesLibrary(root, query,
                                   notes_search_case_sensitive_,
                                   notes_search_max_hits_,
                                   notes_search_max_file_bytes_);
  }
  std::wstring json = L"{\"query\":\"";
  json += JsonEscLib(query);
  json += L"\",\"active\":\"";
  json += JsonEscLib(path_);
  json += L"\",\"logged_in\":";
  const bool account_logged_in = VaultHttpLoggedIn();
  json += account_logged_in ? L"true" : L"false";
  // 账号三态展示（保持 logged_in 兼容旧逻辑）：login + unlocked
  // 供资料库区头显示「{login} · 已登录已解锁/待解锁」。
  json += L",\"login\":\"";
  json += JsonEscLib(account_logged_in ? VaultHttpSessionLogin()
                                       : std::wstring());
  json += L"\",\"unlocked\":";
  json += (account_logged_in && VaultHttpHasMasterKey()) ? L"true"
                                                         : L"false";
  json += L",\"local_matched\":";
  json += local_matched ? L"true" : L"false";
  json += L",\"online\":[";
  bool first_online = true;
  std::set<std::wstring> pinned_set;
  for (const auto& p : pinned_paths_) {
    pinned_set.insert(NormalizePathKey(p));
  }
  std::set<std::wstring> locked_set;
  for (const auto& p : locked_paths_) {
    locked_set.insert(NormalizePathKey(p));
  }
  auto fast_is_pinned = [&](const std::wstring& p) -> bool {
    return !pinned_set.empty() && pinned_set.count(NormalizePathKey(p)) > 0;
  };
  auto fast_is_locked = [&](const std::wstring& p) -> bool {
    if (p.empty()) return false;
    if (IsVaultAccountsNotePath(p)) return true;
    return !locked_set.empty() && locked_set.count(NormalizePathKey(p)) > 0;
  };

  std::map<std::wstring, const NoteSearchHit*> hit_map;
  if (local_matched) {
    for (const auto& hit : body_hits) {
      std::wstring k = hit.path;
      for (auto& c : k) {
        if (c == L'/') c = L'\\';
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
      }
      hit_map[k] = &hit;
    }
  }

  // Synced local files (same path, sync attribute). Keys are normalized the
  // same way as the `key` lookups below (lowercase + backslash), otherwise a
  // link stored with forward slashes / different case silently misses.
  std::set<std::wstring> synced_keys;
  const bool logged_in_now = VaultHttpLoggedIn();
  for (const auto& L : cloud_sync_.links) {
    // Foreign/legacy links render as plain local rows, never as the current
    // account's synced rows (account isolation).
    if (!logged_in_now || !NoteCloudLinkUsableForCurrent(L) ||
        L.path.empty()) {
      continue;
    }
    if (!path_exists(L.path)) {
      continue;
    }
    std::wstring nkey = L.path;
    for (auto& c : nkey) {
      if (c == L'/') {
        c = L'\\';
      }
      if (c >= L'A' && c <= L'Z') {
        c = static_cast<wchar_t>(c - L'A' + L'a');
      }
    }
    synced_keys.insert(nkey);

    const NoteSearchHit* hit_ptr = nullptr;
    if (local_matched) {
      auto it_hit = hit_map.find(nkey);
      if (it_hit != hit_map.end()) {
        hit_ptr = it_hit->second;
      } else {
        // 在搜索模式下，如果该已同步文件未命中文件名或正文，则不列出
        continue;
      }
    }

    if (!first_online) {
      json += L',';
    }
    first_online = false;
    json += L"{\"kind\":\"synced\",\"id\":";
    json += std::to_wstring(L.note_id);
    json += L",\"path\":\"";
    json += JsonEscLib(L.path);
    json += L"\",\"title\":\"";
    json += JsonEscLib(NoteDisplayName(L.path, false));
    json += NoteCloudPushHasPendingForCurrent(L.note_id)
                ? L"\",\"updated_at\":\"待同步\""
                : L"\",\"updated_at\":\"已同步\"";
    if (hit_ptr) {
      std::wstring sub;
      if (hit_ptr->line >= 0) {
        sub = L"行 " + std::to_wstring(hit_ptr->line + 1) + L"：";
      } else {
        sub = L"文件名匹配";
      }
      if (!hit_ptr->preview.empty()) {
        sub += hit_ptr->preview;
      }
      json += L",\"folder\":\"";
      json += JsonEscLib(sub);
      json += L"\",\"line\":";
      json += std::to_wstring(hit_ptr->line);
    }
    json += L",\"pinned\":";
    json += fast_is_pinned(L.path) ? L"true" : L"false";
    json += L",\"locked\":";
    json += fast_is_locked(L.path) ? L"true" : L"false";
    json += L"}";
  }
  // Pure remote rows only when never bound locally. After「转本地」sync=false
  // + pending_deletes must NOT reappear here (was leaking as online:// ghosts).
  // If a bound local file was deleted on disk, do not suppress the online item.
  // Set-based: the old per-item nested scans were O(online × links).
  std::set<int> linked_ids;
  for (const auto& L : cloud_sync_.links) {
    if (NoteCloudLinkUsableForCurrent(L) && !L.path.empty() &&
        path_exists(L.path)) {
      linked_ids.insert(L.note_id);
    }
  }
  std::set<int> pending_delete_ids;
  for (const auto& d : cloud_sync_.pending_deletes) {
    if (NoteCloudPendingDeleteUsableForCurrent(d)) {
      pending_delete_ids.insert(d.note_id);
    }
  }
  for (const auto& n : library_online_cache_) {
    if (linked_ids.count(n.id) || pending_delete_ids.count(n.id)) {
      continue;
    }
    std::wstring cloud_preview;
    if (!query.empty()) {
      auto lower = [](std::wstring s) {
        for (auto& ch : s) ch = towlower(ch);
        return s;
      };
      const std::wstring q = lower(query);
      bool matched = lower(n.title).find(q) != std::wstring::npos;
      if (!matched && VaultHttpLoggedIn()) {
        std::wstring body;
        auto cit = online_body_cache_.find(n.id);
        if (cit != online_body_cache_.end()) {
          body = cit->second.body;
        } else {
          ReadOnlineDiskCache(n.id, &body);
        }
        const size_t pos = lower(body).find(q);
        if (pos != std::wstring::npos) {
          matched = true;
          const size_t begin = pos > 24 ? pos - 24 : 0;
          cloud_preview = L"正文：" + body.substr(begin, 72);
          for (auto& ch : cloud_preview) {
            if (ch == L'\n' || ch == L'\r') ch = L' ';
          }
        }
      }
      if (!matched) {
        continue;  // full-text search: neither title nor cached body hit
      }
    }
    if (!first_online) {
      json += L',';
    }
    first_online = false;
    const std::wstring online_path = OnlineNotePathFromId(n.id);
    json += L"{\"kind\":\"online\",\"id\":";
    json += std::to_wstring(n.id);
    json += L",\"path\":\"";
    json += JsonEscLib(online_path);
    json += L"\",\"title\":\"";
    json += JsonEscLib(n.title);
    json += L"\",\"updated_at\":\"";
    json += JsonEscLib(NoteCloudPushHasPendingForCurrent(n.id)
                           ? std::wstring(L"待同步")
                           : n.updated_at);
    json += L"\"";
    if (!cloud_preview.empty()) {
      json += L",\"folder\":\"";
      json += JsonEscLib(cloud_preview);
      json += L"\"";
    }
    json += L",\"pinned\":";
    json += fast_is_pinned(online_path) ? L"true" : L"false";
    json += L",\"locked\":";
    json += fast_is_locked(online_path) ? L"true" : L"false";
    json += L"}";
  }
  json += L"],\"local\":[";
  bool first_local = true;
  if (local_matched) {
    // Search mode: list only full-text hits (file name + body). Each hit
    // carries the match line and a body preview so the rail explains why the
    // file matched (file-name hits have line == -1 and no preview).
    for (const auto& hit : body_hits) {
      const std::wstring& full = hit.path;
      if (full.empty() || IsOnlineNotePath(full) ||
          IsVaultAccountsNotePath(full)) {
        continue;
      }
      if (!path_exists(full)) {
        continue;
      }
      std::wstring key = full;
      for (auto& c : key) {
        if (c == L'/') {
          c = L'\\';
        }
        if (c >= L'A' && c <= L'Z') {
          c = static_cast<wchar_t>(c - L'A' + L'a');
        }
      }
      if (synced_keys.count(key) || (logged_in_now && PathIsCloudSynced(full))) {
        continue;
      }
      if (!first_local) {
        json += L',';
      }
      first_local = false;
      std::wstring sub;
      if (hit.line >= 0) {
        sub = L"行 " + std::to_wstring(hit.line + 1) + L"：";
      } else {
        sub = L"文件名匹配";
      }
      if (!hit.preview.empty()) {
        sub += hit.preview;
      }
      json += L"{\"kind\":\"local\",\"path\":\"";
      json += JsonEscLib(full);
      json += L"\",\"title\":\"";
      json += JsonEscLib(NoteDisplayName(full, false));
      json += L"\",\"folder\":\"";
      json += JsonEscLib(sub);
      json += L"\",\"pinned\":";
      json += fast_is_pinned(full) ? L"true" : L"false";
      json += L",\"locked\":";
      json += fast_is_locked(full) ? L"true" : L"false";
      json += L",\"line\":";
      json += std::to_wstring(hit.line);
      json += L"}";
    }
  } else {
    // Enumerate the library on disk, not sidebar_paths_. That array is only
    // filled by RebuildSidebar (the legacy TreeView rail); the WebView rail never
    // calls it, so anything that lands a file without a TreeView rebuild — most
    // visibly「转本地」— stayed missing from the tree. ListNoteFiles is
    // mtime-cached, so the per-push cost is one FindFirstFile per directory.
    std::set<std::wstring> emitted_local_keys;
    // known_exists: entries from ListNoteFiles() were enumerated from disk
    // (cache validated by directory mtime) — skip the redundant per-file
    // GetFileAttributesW that path_exists would issue for every note.
    auto emit_local_row = [&](const std::wstring& full, bool known_exists) {
      if (full.empty() || IsOnlineNotePath(full) ||
          IsVaultAccountsNotePath(full)) {
        return;
      }
      if (!known_exists && !path_exists(full)) {
        return;
      }
      std::wstring key = full;
      for (auto& c : key) {
        if (c == L'/') {
          c = L'\\';
        }
        if (c >= L'A' && c <= L'Z') {
          c = static_cast<wchar_t>(c - L'A' + L'a');
        }
      }
      if (synced_keys.count(key) || (logged_in_now && PathIsCloudSynced(full)) ||
          emitted_local_keys.count(key)) {
        return;
      }
      emitted_local_keys.insert(key);
      if (!first_local) {
        json += L',';
      }
      first_local = false;
      std::wstring folder = L"本地库";
      if (!root.empty() && full.size() > root.size() + 1 &&
          _wcsnicmp(full.c_str(), root.c_str(), root.size()) == 0) {
        std::wstring rel = full.substr(root.size() + 1);
        const size_t slash = rel.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
          folder = rel.substr(0, slash);
        }
      } else {
        // 笔记库之外已打开在顶部页签中的本地文件，显示其所在目录名，确保两侧页签完全同步。
        const size_t slash = full.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash > 0) {
          const std::wstring parent = full.substr(0, slash);
          const size_t pslash = parent.find_last_of(L"\\/");
          folder = (pslash == std::wstring::npos) ? parent
                                                  : parent.substr(pslash + 1);
        }
      }
      json += L"{\"kind\":\"local\",\"path\":\"";
      json += JsonEscLib(full);
      json += L"\",\"title\":\"";
      json += JsonEscLib(NoteDisplayName(full, false));
      json += L"\",\"folder\":\"";
      json += JsonEscLib(folder);
      json += L"\",\"pinned\":";
      json += fast_is_pinned(full) ? L"true" : L"false";
      json += L",\"locked\":";
      json += fast_is_locked(full) ? L"true" : L"false";
      json += L"}";
    };
    // 先按打开顺序纳入顶部页签中的本地文件，再补齐笔记库中尚未打开的文件。
    for (const auto& tp : tab_paths_) {
      emit_local_row(tp, /*known_exists=*/false);
    }
    for (const auto& full : ListNoteFiles(root)) {
      emit_local_row(full, /*known_exists=*/true);
    }
  }
  // Ship the persisted rail order (notes_sidebar_order.json, keyed under
  // "__rail:<section>__") so the page can restore ordering after its own
  // localStorage was cleared (fresh WebView profile / data wipe). The page only
  // uses this when its local order is empty, so an in-session drag — which is
  // already reflected here — never fights it.
  {
    // Close the `local` array opened above ("local":[ ... ).
    json += L"]";
    const std::wstring on_key = L"__rail:online__";
    const std::wstring lo_key = L"__rail:local__";
    auto emit_order = [&](const std::wstring& key) {
      json += L"[";
      auto it = sidebar_order_.find(key);
      if (it != sidebar_order_.end()) {
        bool first = true;
        for (const auto& k : it->second) {
          if (!first) {
            json += L",";
          }
          first = false;
          json += L"\"";
          json += JsonEscLib(k);
          json += L"\"";
        }
      }
      json += L"]";
    };
    json += L",\"saved_order\":{\"online\":";
    emit_order(on_key);
    json += L",\"local\":";
    emit_order(lo_key);
    json += L"},\"tab_order\":[";
    {
      bool first_tab = true;
      for (const auto& tp : tab_paths_) {
        if (tp.empty() || IsVaultAccountsNotePath(tp)) {
          continue;
        }
        if (!first_tab) {
          json += L",";
        }
        first_tab = false;
        json += L"\"";
        json += JsonEscLib(NormalizePathKey(tp));
        json += L"\"";
      }
    }
    json += L"]";
  }
  json += L"}";
  // Identical state → skip EvalScript + the page's full innerHTML rebuild.
  // Pushes fire from many paths (tab switches, title ticks, actions); without
  // this gate every one of them re-rendered the rail for nothing.
  if (json != last_library_json_) {
    last_library_json_ = json;
    library_web_.PushLibraryState(json);
  }
}

void NotesWindow::HandleLibraryRailAction(const std::wstring& json) {
  const std::wstring id = LibJsonString(json, L"id");
  // Bridge path whitelist (AUDIT3 P1-3): the page may only act on paths the
  // host itself put on the rail — open tabs plus the library listing —
  // never on an arbitrary local path it invents. Mirrors the search
  // window's ResolveClickedResult回查范式.
  auto is_known_rail_path = [this](const std::wstring& path) {
    if (path.empty() || IsVaultAccountsNotePath(path)) return false;
    if (IsOnlineNotePath(path)) return true;
    const std::wstring key = NormalizePathKey(path);
    for (const auto& tp : tab_paths_) {
      if (_wcsicmp(NormalizePathKey(tp).c_str(), key.c_str()) == 0) {
        return true;
      }
    }
    for (const auto& full : ListNoteFiles(NotesLibraryDir(false))) {
      if (_wcsicmp(NormalizePathKey(full).c_str(), key.c_str()) == 0) {
        return true;
      }
    }
    return false;
  };
  auto reject_unknown = [](const wchar_t* what) {
    LogLine(L"[library] rejected %s for path not on rail", what);
  };
  if (id == L"login") {
    EnsureLibraryCloudLogin();
    if (VaultHttpLoggedIn()) {
      library_online_stale_ = true;
      PushLibraryRailState(true);
    } else {
      PushLibraryRailState(false);
    }
    return;
  }
  if (id == L"open_online") {
    if (!VaultHttpLoggedIn()) return;  // 纵深防御：未登录在线动作不执行
    OpenOnlineNoteInEditor(LibJsonInt(json, L"note_id"));
    return;
  }
  if (id == L"close_tab") {
    std::wstring target = LibJsonString(json, L"path");
    const int note_id = LibJsonInt(json, L"note_id");
    if (target.empty() && note_id > 0) {
      target = OnlineNotePathFromId(note_id);
    }
    if (!target.empty()) {
      const std::wstring target_key = NormalizePathKey(target);
      for (size_t i = 0; i < tab_paths_.size(); ++i) {
        if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(),
                     target_key.c_str()) == 0) {
          CloseTabOnlyAt(static_cast<int>(i));
          PushLibraryRailState(false);
          break;
        }
      }
    }
    return;
  }
  if (id == L"open_local") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path) || IsOnlineNotePath(path)) {
      reject_unknown(L"open_local");
      return;
    }
    if (!path.empty()) {
      OpenPaths({path});
      // Search hits carry the match line — jump there once the tab loads.
      const std::wstring line_key = L"line";
      const std::wstring needle = std::wstring(L"\"") + line_key + L"\"";
      if (json.find(needle) != std::wstring::npos) {
        const int line = LibJsonInt(json, L"line");
        if (line >= 0) {
          if (PathLooksMarkdown() && wysiwyg_) {
            // Markdown lines live in the page's source view; switch to it so
            // the jump targets the real document (same view SyncFromWysiwyg
            // uses, no second editor involved).
            SetMarkdownSourceView(true);
          }
          if (preview_ && preview_web_.Host()) {
            preview_web_.Hide();
          }
          pending_goto_line_ = line;
          PostMessageW(hwnd_, WM_APP + 60, 0, 0);
        }
      }
    }
    return;
  }
  if (id == L"to_cloud") {
    if (!VaultHttpLoggedIn()) return;
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path) || IsOnlineNotePath(path)) {
      reject_unknown(L"to_cloud");
      return;
    }
    ConvertPathToCloud(path);
    return;
  }
  if (id == L"to_local") {
    if (!VaultHttpLoggedIn()) return;
    const std::wstring path = LibJsonString(json, L"path");
    if (!path.empty() && !is_known_rail_path(path)) {
      reject_unknown(L"to_local");
      return;
    }
    ConvertPathToLocal(path, LibJsonInt(json, L"note_id"));
    return;
  }
  if (id == L"reorder") {
    // The visible rail is the WebView (notes_library.html), which re-orders
    // rows in its own DOM and localStorage. Persist that order to disk here so
    // it survives a WebView data wipe and is kept in notes_sidebar_order.json
    // like the Win32 fallback. `section` is "online" or "local"; the ordered
    // keys are the same normalized row keys the page uses.
    const std::wstring section = LibJsonString(json, L"section");
    std::vector<std::wstring> order = LibJsonStringArray(json, L"order");
    if (order.size() > 4096) order.resize(4096);
    bool order_sane = (section == L"online" || section == L"local");
    for (const auto& k : order) {
      if (k.empty() || k.size() > 4096 ||
          secguard::HasControlChars(k, false)) {
        order_sane = false;
        break;
      }
    }
    if (order_sane && !order.empty()) {
      // Key by a synthetic dir under the section so it cannot collide with a
      // real library directory, and so online/local stay separate.
      const std::wstring key =
          std::wstring(L"__rail:") + section + L"__";
      sidebar_order_[key] = order;
      PersistSidebarOrder();
      // 同步按新拖动顺序重排顶部已打开页签（保持另一区段槽位不动，置顶优先）。
      if (!tab_paths_.empty()) {
        EnsureTabStates();
        auto fold_key = [](std::wstring s) {
          for (auto& c : s) {
            if (c >= L'A' && c <= L'Z') {
              c = static_cast<wchar_t>(c - L'A' + L'a');
            }
          }
          return s;
        };
        std::map<std::wstring, size_t> rank;
        for (size_t i = 0; i < order.size(); ++i) {
          rank[fold_key(NormalizePathKey(order[i]))] = i;
        }
        const bool is_online_sec = (section == L"online");
        std::vector<size_t> slots;
        std::vector<std::pair<std::wstring, TabState>> entries;
        for (size_t i = 0; i < tab_paths_.size(); ++i) {
          const std::wstring& tp = tab_paths_[i];
          if (tp.empty() || IsVaultAccountsNotePath(tp)) continue;
          const bool tp_online = IsOnlineNotePath(tp) || PathIsCloudSynced(tp);
          if (tp_online == is_online_sec) {
            slots.push_back(i);
            entries.push_back({tp, tab_states_[i]});
          }
        }
        if (slots.size() > 1) {
          const std::wstring active_key =
              (tab_index_ >= 0 &&
               tab_index_ < static_cast<int>(tab_paths_.size()))
                  ? NormalizePathKey(tab_paths_[static_cast<size_t>(tab_index_)])
                  : L"";
          std::stable_sort(
              entries.begin(), entries.end(),
              [&](const auto& a, const auto& b) {
                const auto ia = rank.find(fold_key(NormalizePathKey(a.first)));
                const auto ib = rank.find(fold_key(NormalizePathKey(b.first)));
                const size_t ra =
                    (ia != rank.end()) ? ia->second : static_cast<size_t>(-1);
                const size_t rb =
                    (ib != rank.end()) ? ib->second : static_cast<size_t>(-1);
                return ra < rb;
              });
          for (size_t k = 0; k < slots.size(); ++k) {
            tab_paths_[slots[k]] = std::move(entries[k].first);
            tab_states_[slots[k]] = std::move(entries[k].second);
          }
          if (!active_key.empty()) {
            for (size_t i = 0; i < tab_paths_.size(); ++i) {
              if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(),
                           active_key.c_str()) == 0) {
                tab_index_ = static_cast<int>(i);
                break;
              }
            }
          }
          ApplyPinnedTabOrder();
          RebuildTabControl();
          PersistTabs();
        }
      }
      PushLibraryRailState(false);
    }
    return;
  }
  if (id == L"pin") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"pin");
      return;
    }
    if (!path.empty()) {
      TogglePinPath(path);
      PushLibraryRailState(false);
    }
    return;
  }
  if (id == L"lock") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"lock");
      return;
    }
    if (!path.empty()) {
      ToggleLockPath(path);
      PushLibraryRailState(false);
    }
    return;
  }
  if (id == L"rename") {
    const std::wstring path = LibJsonString(json, L"path");
    const int note_id = LibJsonInt(json, L"note_id");
    if (note_id > 0 && (path.empty() || IsOnlineNotePath(path))) {
      if (!VaultHttpLoggedIn()) return;
      RenameOnlineNote(note_id, LibJsonString(json, L"title"));
      return;
    }
    if (path.empty() || IsVaultAccountsNotePath(path) ||
        !is_known_rail_path(path) || IsOnlineNotePath(path)) {
      reject_unknown(L"rename");
      return;
    }
    std::wstring name = path;
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      name = path.substr(slash + 1);
    }
    const size_t dot = name.find_last_of(L'.');
    const std::wstring stem =
        dot == std::wstring::npos ? name : name.substr(0, dot);
    const std::wstring new_stem =
        PromptText(hwnd_, L"重命名", L"新名称：", stem);
    if (!new_stem.empty()) {
      ApplySidebarRename(path, new_stem);
      PushLibraryRailState(false);
    }
    return;
  }
  if (id == L"delete") {
    const std::wstring path = LibJsonString(json, L"path");
    const int note_id = LibJsonInt(json, L"note_id");
    if (note_id > 0 && (path.empty() || IsOnlineNotePath(path))) {
      if (!VaultHttpLoggedIn()) return;
      DeleteOnlineNote(note_id, LibJsonString(json, L"title"));
      return;
    }
    if (path.empty() || !is_known_rail_path(path) ||
        IsOnlineNotePath(path)) {
      reject_unknown(L"delete");
      return;
    }
    sidebar_multi_.clear();
    sidebar_multi_.push_back(path);
    sidebar_anchor_path_ = path;
    // DeleteSidebarSelected → RebuildSidebar refreshes the WebView list.
    DeleteSidebarSelected();
    return;
  }
  if (id == L"batch_delete") {
    // Rail multi-select (Ctrl/Shift). Local paths go through the existing
    // DeleteSidebarSelected (recycle bin + locked/vault guards + confirm);
    // pure-cloud ids get one confirm, then delete without per-note prompts.
    std::vector<std::wstring> paths;
    for (const auto& candidate : LibJsonStringArray(json, L"paths")) {
      if (paths.size() >= 512) break;
      if (is_known_rail_path(candidate) && !IsOnlineNotePath(candidate)) {
        paths.push_back(candidate);
      } else {
        reject_unknown(L"batch_delete");
      }
    }
    std::vector<int> online_ids;
    {
      const size_t at = json.find(L"\"online_ids\"");
      if (at != std::wstring::npos) {
        const size_t open = json.find(L'[', at);
        const size_t close = json.find(L']', open);
        if (open != std::wstring::npos && close != std::wstring::npos) {
          std::wstring num;
          for (size_t i = open; i <= close; ++i) {
            const wchar_t ch = json[i];
            if (ch >= L'0' && ch <= L'9') {
              num += ch;
            } else if (!num.empty()) {
              online_ids.push_back(_wtoi(num.c_str()));
              num.clear();
            }
          }
        }
      }
    }
    if (online_ids.size() > 512) online_ids.resize(512);
    if (!VaultHttpLoggedIn()) {
      online_ids.clear();  // 未登录只删本地，云端 id 一律不执行
    }
    if (!online_ids.empty() &&
        !MistConfirm(hwnd_, L"批量删除",
                     (L"确定从云端删除所选 " +
                      std::to_wstring(online_ids.size()) +
                      L" 篇在线笔记吗？最后一篇可通过菜单恢复（本次运行内）。")
                         .c_str(),
                     MistMsgTone::Danger)) {
      online_ids.clear();
    }
    for (int nid : online_ids) {
      DeleteOnlineNote(nid, L"", false);
    }
    if (!paths.empty()) {
      sidebar_multi_ = paths;
      sidebar_anchor_path_ = paths.front();
      DeleteSidebarSelected();
    }
    PushLibraryRailState(false);
    return;
  }
  if (id == L"reveal") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"reveal");
      return;
    }
    if (!path.empty()) {
      RevealPathInExplorer(path);
    }
    return;
  }
  if (id == L"export_docx") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"export_docx");
      return;
    }
    if (!path.empty()) {
      ExportWord(path);
    }
    return;
  }
  if (id == L"export_pdf") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"export_pdf");
      return;
    }
    if (!path.empty()) {
      ExportPdf(path);
    }
    return;
  }
  if (id == L"export_md") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"export_md");
      return;
    }
    if (!path.empty()) {
      ExportMarkdown(path);
    }
    return;
  }
  if (id == L"export_html") {
    const std::wstring path = LibJsonString(json, L"path");
    if (!is_known_rail_path(path)) {
      reject_unknown(L"export_html");
      return;
    }
    if (!path.empty()) {
      ExportHtml(path);
    }
    return;
  }
}

void NotesWindow::ConvertPathToCloud(const std::wstring& path) {
  if (path.empty() || IsVaultAccountsNotePath(path) || IsOnlineNotePath(path)) {
    return;
  }
  // 转云 reads the file and uploads it: only library notes, note-like
  // extensions, bounded size — never an arbitrary local file (AUDIT3 P1-3).
  {
    const std::wstring lib_root = NotesLibraryDir(false);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool stat_ok =
        GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
        !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    const unsigned long long size =
        stat_ok ? (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) |
                      fad.nFileSizeLow
                : 0;
    static const wchar_t* kNoteExts[] = {L".md",   L".markdown", L".txt",
                                         L".text", L".rtf",      L".log",
                                         L".csv",  L".json",     L".xml",
                                         L".yml",  L".yaml",     L".toml",
                                         L".ini",  L".rst",      L".tex"};
    bool ext_ok = false;
    for (const wchar_t* e : kNoteExts) {
      if (secguard::PathExtensionLower(path) == e) ext_ok = true;
    }
    if (!stat_ok || !ext_ok || size > 16ull * 1024 * 1024 ||
        !ipcguard::ExistingPathWithinDir(path, lib_root)) {
      MistAlert(hwnd_, L"转云",
                L"只能把笔记库内的笔记文件转到云端（库外文件请先移入笔记库）。",
                MistMsgTone::Warn);
      return;
    }
  }
  if (!VaultHttpLoggedIn()) {
    EnsureLibraryCloudLogin();
    if (!VaultHttpLoggedIn()) {
      return;
    }
  }
  if (_wcsicmp(NormalizePathKey(path).c_str(),
               NormalizePathKey(path_).c_str()) == 0 &&
      dirty_) {
    Save(true, false);
  }
  std::wstring body;
  {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      MistAlert(hwnd_, L"转云", L"无法读取本地文件。", MistMsgTone::Warn);
      return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string raw = ss.str();
    TextFileEncoding enc = TextFileEncoding::Utf8;
    if (!DecodeTextFileBytes(raw, &body, &enc)) {
      body = WidenUtf8(raw);
    }
  }
  std::wstring title = NoteDisplayName(path, true);
  if (title.empty()) {
    title = L"未命名";
  }
  // Strip .md suffix from display name for cloud title.
  if (title.size() > 3 && _wcsicmp(title.c_str() + title.size() - 3, L".md") == 0) {
    title.resize(title.size() - 3);
  }
  int note_id = 0;
  const std::wstring lib_root = NotesLibraryDir(true);
  std::wstring client_uid = EnsureLocalNoteUid(&cloud_sync_, lib_root, path);
  if (const auto* existing = FindNoteCloudLink(cloud_sync_, path)) {
    // Reuse the cloud id only when it belongs to this account. A legacy /
    // foreign id may collide with a different note in this account, and
    // updating it would overwrite that note; create fresh instead.
    if (existing->account == NoteCloudCurrentAccount()) {
      note_id = existing->note_id;
    }
    if (!existing->client_uid.empty()) {
      client_uid = existing->client_uid;
    }
  }
  // Uploading blocks the UI thread; show progress so the click does not look
  // ignored while the request is in flight.
  if (status_) {
    SetWindowTextW(status_, L"正在上传到云端…");
    UpdateWindow(status_);
  }
  VaultHttpNote remote;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  if (note_id > 0) {
    int st = 0;
    if (!VaultHttpUpdateNote(note_id, title, body, &remote, expected, nullptr,
                             &st, client_uid)) {
      if (st == 404 &&
          VaultHttpCreateNote(title, body, &remote, expected, nullptr,
                              client_uid) &&
          remote.id > 0) {
        // Cloud copy was purged after an earlier "转本地" 24h sweep; recreate.
        note_id = remote.id;
      } else {
        if (status_) {
          SetWindowTextW(status_, L"");
        }
        MistAlert(hwnd_, L"转云",
                  L"上传失败。可能是登录已过期或网络不可达，"
                  L"请点击侧边栏底部的账号条重新登录后重试。",
                  MistMsgTone::Danger);
        return;
      }
    }
  } else {
    if (!VaultHttpCreateNote(title, body, &remote, expected, nullptr,
                             client_uid) ||
        remote.id <= 0) {
      if (status_) {
        SetWindowTextW(status_, L"");
      }
      MistAlert(hwnd_, L"转云",
                L"上传失败。可能是登录已过期或网络不可达，"
                L"请点击侧边栏底部的账号条重新登录后重试。",
                MistMsgTone::Danger);
      return;
    }
    note_id = remote.id;
  }
  if (!remote.client_uid.empty()) {
    client_uid = remote.client_uid;
  }
  // 登记取消在途 24h 定时删除，避免重新转云同 note_id 时被后台 sweep 线程误删。
  CancelPendingCloudDelete(NoteCloudCurrentAccount(), note_id);
  NoteCloudUpsertLink(&cloud_sync_, path, note_id, true, client_uid);
  // Cancel pending delete if re-clouded.
  cloud_sync_.pending_deletes.erase(
      std::remove_if(cloud_sync_.pending_deletes.begin(),
                     cloud_sync_.pending_deletes.end(),
                     [note_id](const NoteCloudPendingDelete& d) {
                       return d.note_id == note_id &&
                              NoteCloudPendingDeleteUsableForCurrent(d);
                     }),
      cloud_sync_.pending_deletes.end());
  SaveNoteCloudSync(cloud_sync_);
  SaveLibraryUidIndex(lib_root, cloud_sync_);
  RememberOnlineBody(note_id, title, body);
  // 同步后台上传正文引用的本地 assets/* 图片，确保其他设备打开转云笔记不裂图。
  {
    const std::wstring note_dir = DirOfPath(path);
    std::vector<std::wstring> leaves;
    std::set<std::wstring> seen;
    size_t pos = 0;
    const std::wstring needle = L"assets/";
    while ((pos = body.find(needle, pos)) != std::wstring::npos) {
      size_t b = pos + needle.size();
      size_t e = b;
      while (e < body.size() && body[e] != L'"' && body[e] != L'\'' &&
             body[e] != L')' && body[e] != L' ' && body[e] != L'\n' &&
             body[e] != L'\r' && body[e] != L'>' && body[e] != L'?' &&
             body[e] != L'#') {
        ++e;
      }
      std::wstring leaf = body.substr(b, e - b);
      if (!leaf.empty() && leaf.find(L'/') == std::wstring::npos &&
          leaf.find(L'\\') == std::wstring::npos && seen.insert(leaf).second) {
        leaves.push_back(leaf);
      }
      pos = e;
    }
    if (!leaves.empty() && !note_dir.empty()) {
      std::thread([note_id, note_dir, leaves = std::move(leaves), expected]() {
        constexpr size_t kMaxRawBytes = 1400000u;
        for (const auto& leaf : leaves) {
          const std::wstring full = JoinPath(JoinPath(note_dir, L"assets"), leaf);
          if (!ipcguard::ExistingImageWithinDirs(full, {note_dir}, kMaxRawBytes)) {
            continue;
          }
          std::string raw;
          if (!ReadBinaryFile(full, &raw) || raw.empty() ||
              raw.size() > kMaxRawBytes) {
            continue;
          }
          const std::vector<BYTE> vec(raw.begin(), raw.end());
          const std::string b64 = VaultBytesToB64(vec);
          const std::wstring ext = secguard::PathExtensionLower(leaf);
          std::wstring mime = L"image/png";
          if (ext == L".jpg" || ext == L".jpeg") mime = L"image/jpeg";
          else if (ext == L".gif") mime = L"image/gif";
          else if (ext == L".webp") mime = L"image/webp";
          else if (ext == L".svg") mime = L"image/svg+xml";
          else if (ext == L".bmp") mime = L"image/bmp";
          VaultRequestError req_err = VaultRequestError::None;
          if (!VaultHttpPutNoteAsset(note_id, leaf, mime, b64, expected,
                                     &req_err)) {
            if (req_err == VaultRequestError::SessionMismatch ||
                req_err == VaultRequestError::NotLoggedIn) {
              break;
            }
          }
        }
      }).detach();
    }
  }
  if (status_) {
    SetWindowTextW(status_, L"已转云（同一文件，已开启同步）");
  }
  PushLibraryRailState(false);
}

void NotesWindow::ConvertPathToLocal(const std::wstring& path, int note_id) {
  if (IsVaultAccountsNotePath(path)) {
    return;
  }
  int id = note_id;
  std::wstring local_path = path;
  if (IsOnlineNotePath(path) || (path.empty() && id > 0)) {
    if (IsOnlineNotePath(path)) {
      id = OnlineNoteIdFromPath(path);
    }
    // If this is the note currently open with unsaved edits, flush the live
    // editor into the cache first — otherwise the copy below uses the stale
    // cached body and the edit is lost when the online tab is replaced.
    {
      const std::wstring online_key = OnlineNotePathFromId(id);
      const bool active = id > 0 && !path_.empty() && dirty_ &&
                          _wcsicmp(NormalizePathKey(path_).c_str(),
                                   NormalizePathKey(online_key).c_str()) == 0;
      if (active) {
        if (wysiwyg_) {
          SyncFromWysiwyg();
        }
        const std::wstring live = CurrentPlainText();
        if (!live.empty()) {
          std::wstring live_title = NativeTitleText();
          if (live_title.empty()) live_title = L"未命名";
          RememberOnlineBody(id, live_title, live);
        }
      }
    }
    // Materialize online:// into a library file, then mark unsynced.
    VaultHttpNote n;
    std::wstring body;
    std::wstring title = L"未命名";
    bool have_body = false;
    auto cit = online_body_cache_.find(id);
    if (cit != online_body_cache_.end() && !cit->second.body.empty()) {
      body = cit->second.body;
      title = cit->second.title.empty() ? title : cit->second.title;
      have_body = true;
    } else if (id > 0 && VaultHttpLoggedIn() &&
               VaultHttpGetNote(id, &n, VaultHttpCaptureExpectedSession(),
                                nullptr) &&
               !n.body.empty()) {
      title = n.title.empty() ? title : n.title;
      body = n.body;
      have_body = true;
    }
    // The cloud copy is deleted after this conversion, so a stub body would
    // replace the user's note with an empty file. Refuse instead.
    if (!have_body) {
      MistAlert(hwnd_, L"转本地",
                L"未能取到云端内容（可能已离线或登录过期）。\n"
                L"为避免云端笔记被删除后内容丢失，本次未执行转换，请联网后重试。",
                MistMsgTone::Danger);
      return;
    }
    const std::wstring dir = JoinPath(NotesLibraryDir(true), L"云笔记");
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring stem = title;
    for (wchar_t& c : stem) {
      if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
          c == L'"' || c == L'<' || c == L'>' || c == L'|') {
        c = L'_';
      }
    }
    if (stem.empty()) {
      stem = L"未命名";
    }
    local_path = JoinPath(dir, stem + L".md");
    if (GetFileAttributesW(local_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      for (int i = 1; i < 1000; ++i) {
        wchar_t suf[32];
        swprintf_s(suf, L"_%02d.md", i);
        local_path = JoinPath(dir, stem + suf);
        if (GetFileAttributesW(local_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
          break;
        }
      }
    }
    // 将当前账号隔离目录（云笔记/<acct_hash>/assets/）中引用的图片迁移至
    // 本地笔记同级目录（云笔记/assets/），防止转本地后裂图、24h 后云端删除丢图。
    {
      const std::wstring acct_base =
          OnlineAssetsBaseDirFor(NoteCloudCurrentAccount());
      const std::wstring src_assets = JoinPath(acct_base, L"assets");
      const std::wstring dst_assets = JoinPath(dir, L"assets");
      if (_wcsicmp(NormalizePathKey(src_assets).c_str(),
                   NormalizePathKey(dst_assets).c_str()) != 0) {
        std::vector<std::wstring> leaves;
        std::set<std::wstring> seen;
        size_t pos = 0;
        const std::wstring needle = L"assets/";
        while ((pos = body.find(needle, pos)) != std::wstring::npos) {
          size_t b = pos + needle.size();
          size_t e = b;
          while (e < body.size() && body[e] != L'"' && body[e] != L'\'' &&
                 body[e] != L')' && body[e] != L' ' && body[e] != L'\n' &&
                 body[e] != L'\r' && body[e] != L'>' && body[e] != L'?' &&
                 body[e] != L'#') {
            ++e;
          }
          std::wstring leaf = body.substr(b, e - b);
          if (!leaf.empty() && leaf.find(L'/') == std::wstring::npos &&
              leaf.find(L'\\') == std::wstring::npos &&
              seen.insert(leaf).second) {
            leaves.push_back(leaf);
          }
          pos = e;
        }
        if (!leaves.empty()) {
          CreateDirectoryW(dst_assets.c_str(), nullptr);
          for (const auto& leaf : leaves) {
            const std::wstring src_img = JoinPath(src_assets, leaf);
            if (!ipcguard::ExistingImageWithinDirs(src_img, {acct_base})) {
              continue;
            }
            std::wstring target_leaf = leaf;
            std::wstring dst_img = JoinPath(dst_assets, target_leaf);
            std::string src_bytes;
            ReadBinaryFile(src_img, &src_bytes);
            for (int suf_idx = 2;
                 GetFileAttributesW(dst_img.c_str()) !=
                     INVALID_FILE_ATTRIBUTES;
                 ++suf_idx) {
              std::string dst_bytes;
              if (ReadBinaryFile(dst_img, &dst_bytes) &&
                  dst_bytes == src_bytes) {
                break;  // 内容一致直接复用
              }
              const size_t dot = leaf.find_last_of(L'.');
              target_leaf = (dot == std::wstring::npos)
                                ? leaf + L"-" + std::to_wstring(suf_idx)
                                : leaf.substr(0, dot) + L"-" +
                                      std::to_wstring(suf_idx) + leaf.substr(dot);
              dst_img = JoinPath(dst_assets, target_leaf);
            }
            if (GetFileAttributesW(dst_img.c_str()) ==
                INVALID_FILE_ATTRIBUTES) {
              CopyFileW(LongPathForWin32(src_img).c_str(),
                        LongPathForWin32(dst_img).c_str(), FALSE);
            }
            if (target_leaf != leaf) {
              const std::wstring old_ref = L"assets/" + leaf;
              const std::wstring new_ref = L"assets/" + target_leaf;
              size_t p = 0;
              while ((p = body.find(old_ref, p)) != std::wstring::npos) {
                body.replace(p, old_ref.size(), new_ref);
                p += new_ref.size();
              }
            }
          }
        }
      }
    }
    if (!AtomicWriteUtf8File(local_path, NarrowUtf8(body), false)) {
      MistAlert(hwnd_, L"转本地", L"写入本地文件失败，云端笔记未删除。",
                MistMsgTone::Danger);
      return;
    }
    // Retarget every place that may hold the online:// key. Missing pin/lock
    // here left entries pointing at a path that no longer exists, so the
    // converted note silently lost its pinned/locked state.
    const std::wstring old_key =
        IsOnlineNotePath(path) ? path : OnlineNotePathFromId(id);
    for (auto& tp : tab_paths_) {
      if (_wcsicmp(tp.c_str(), old_key.c_str()) == 0) {
        tp = local_path;
      }
    }
    for (auto& pp : pinned_paths_) {
      if (_wcsicmp(pp.c_str(), old_key.c_str()) == 0) {
        pp = local_path;
      }
    }
    for (auto& lp : locked_paths_) {
      if (_wcsicmp(lp.c_str(), old_key.c_str()) == 0) {
        lp = local_path;
      }
    }
    if (_wcsicmp(path_.c_str(), old_key.c_str()) == 0) {
      path_ = local_path;
    }
    std::wstring preserved_uid = n.client_uid;
    if (preserved_uid.empty()) {
      for (const auto& cached : library_online_cache_) {
        if (cached.id == id && !cached.client_uid.empty()) {
          preserved_uid = cached.client_uid;
          break;
        }
      }
    }
    NoteCloudUpsertLink(&cloud_sync_, local_path, id, false, preserved_uid);
  } else {
    if (const auto* L = FindNoteCloudLink(cloud_sync_, path)) {
      // A foreign/legacy link's note_id must not schedule a delete against
      // the current account (colliding id = a different note).
      if (!NoteCloudLinkUsableForCurrent(*L)) {
        MistAlert(hwnd_, L"转本地",
                  L"该文件的云链接属于其他账号，未做任何更改。",
                  MistMsgTone::Info);
        return;
      }
      if (id <= 0) {
        id = L->note_id;
      }
    }
    if (id <= 0) {
      MistAlert(hwnd_, L"转本地", L"该文件尚未关联云笔记。", MistMsgTone::Info);
      return;
    }
    // The library rail's online rows carry only an id, so `path` can be empty
    // here. Without a real local file there is nothing to convert *to*, and
    // scheduling the cloud delete would destroy the note outright.
    if (local_path.empty() ||
        GetFileAttributesW(local_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      MistAlert(hwnd_, L"转本地",
                L"找不到对应的本地文件，云端笔记未删除。", MistMsgTone::Danger);
      return;
    }
    NoteCloudUpsertLink(&cloud_sync_, path, id, false);
  }
  if (id > 0) {
    NoteCloudScheduleDelete(&cloud_sync_, id, NoteCloudUnixAfterHours(24));
    // Drop from online list cache immediately (cloud file still lives 24h).
    library_online_cache_.erase(
        std::remove_if(library_online_cache_.begin(),
                       library_online_cache_.end(),
                       [id](const LibraryOnlineItem& it) {
                         return it.id == id;
                       }),
        library_online_cache_.end());
  }
  SaveNoteCloudSync(cloud_sync_);
  SaveLibraryUidIndex(NotesLibraryDir(true), cloud_sync_);
  RebuildSidebar();
  RebuildTabControl();
  if (status_) {
    SetWindowTextW(status_, L"已转本地；云端副本将在 24 小时后删除");
  }
}

void NotesWindow::RenameOnlineNote(int note_id,
                                   const std::wstring& fallback_title) {
  if (note_id <= 0) {
    return;
  }
  std::wstring cur_title = fallback_title;
  if (cur_title.empty()) {
    for (const auto& n : library_online_cache_) {
      if (n.id == note_id) {
        cur_title = n.title;
        break;
      }
    }
  }
  const std::wstring online_path = OnlineNotePathFromId(note_id);
  if (cur_title.empty()) {
    cur_title = NoteDisplayName(online_path, false);
  }
  const std::wstring new_title =
      PromptText(hwnd_, L"重命名云端笔记", L"新名称：", cur_title);
  if (new_title.empty() || new_title == cur_title) {
    return;
  }

  for (auto& n : library_online_cache_) {
    if (n.id == note_id) {
      n.title = new_title;
      break;
    }
  }
  auto it_b = online_body_cache_.find(note_id);
  std::wstring body;
  if (it_b != online_body_cache_.end()) {
    it_b->second.title = new_title;
    body = it_b->second.body;
  }

  const bool is_active =
      !path_.empty() && _wcsicmp(NormalizePathKey(path_).c_str(),
                                 NormalizePathKey(online_path).c_str()) == 0;
  if (is_active) {
    // 若重命名目标就是当前打开的云笔记，先拉取当前编辑器最新正文，避免用旧缓存覆写未保存编辑。
    if (dirty_) {
      if (wysiwyg_) {
        SyncFromWysiwyg();
      }
      const std::wstring live_plain = CurrentPlainText();
      if (!live_plain.empty()) {
        body = live_plain;
      }
    }
  }
  // Capture the conflict baseline before overwriting the cache.
  std::wstring rename_base;
  if (it_b != online_body_cache_.end() && !it_b->second.body.empty()) {
    rename_base = NoteCloudBodyFingerprint(it_b->second.body);
  }
  // 同步替换正文开头 H1 标题行，并落盘本地缓存，杜绝 title 与正文 H1 双源分裂。
  if (!body.empty()) {
    body = ReplaceOnlineMarkdownTitle(body, new_title);
    RememberOnlineBody(note_id, new_title, body);
  } else if (it_b != online_body_cache_.end()) {
    it_b->second.title = new_title;
  }
  // 同步更新对应已打开标签的 title_hint，避免顶部标签栏仍显示旧标题。
  const std::wstring norm_online = NormalizePathKey(online_path);
  for (size_t i = 0; i < tab_paths_.size() && i < tab_states_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), norm_online.c_str()) ==
        0) {
      tab_states_[i].title_hint = new_title;
    }
  }
  if (is_active) {
    SetNativeTitleText(new_title);
    if (!body.empty() && edit_) {
      const MdTitleBody parts = SplitMarkdownTitleBody(body);
      const std::wstring& edit_text =
          (wysiwyg_ && title_edit_) ? parts.body : body;
      loading_ = true;
      SetWindowTextW(edit_, edit_text.c_str());
      loading_ = false;
      if (wysiwyg_) {
        has_pending_tab_markdown_ = false;
        pending_tab_markdown_.clear();
        web_.SetMarkdown(body, NoteBaseDir());
      }
    }
    SyncCurrentTabTitleHint();
    RefreshTitle();
    SchedulePersistTabs();
  }
  RebuildTabControl();
  PushLibraryRailState(false);

  // 已有正文时直接走串行云推送队列，避免另起线程并发 VaultHttpUpdateNote 覆写队列中的新正文。
  if (!body.empty()) {
    NoteCloudPushEnqueue(note_id, new_title, body, rename_base);
    EnsureCloudPushWorker();
    return;
  }
  // 无本地缓存但队列中已有离线/待同步编辑时，直接原地更新待推条目的标题与正文 H1。
  if (NoteCloudPushUpdatePendingTitle(note_id, new_title,
                                      ReplaceOnlineMarkdownTitle)) {
    EnsureCloudPushWorker();
    return;
  }

  const std::wstring rename_account = NoteCloudCurrentAccount();
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  std::thread([hwnd = hwnd_, note_id, new_title, body, rename_account,
               expected]() {
    if (!VaultHttpLoggedIn() ||
        NoteCloudCurrentAccount() != rename_account) {
      return;  // account switched mid-rename: never write under the new one
    }
    std::wstring send_body = body;
    bool have_body = false;
    if (!NoteCloudPushHasPendingForCurrent(note_id)) {
      VaultHttpNote cur;
      if (VaultHttpGetNote(note_id, &cur, expected, nullptr)) {
        send_body = ReplaceOnlineMarkdownTitle(cur.body, new_title);
        have_body = true;
      }
    }
    // 若拉取期间用户已产生新编辑入队，原地更新新编辑的标题，严禁用远端旧正文覆盖！
    if (NoteCloudPushUpdatePendingTitle(note_id, new_title,
                                        ReplaceOnlineMarkdownTitle)) {
      return;
    }
    if (!have_body && !send_body.empty()) {
      have_body = true;
    }
    if (!have_body) {
      if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, kMsgCloudPushFailed, 0, 0);
      }
      return;
    }
    VaultHttpNote updated;
    VaultRequestError req_err = VaultRequestError::None;
    if (!VaultHttpUpdateNote(note_id, new_title, send_body, &updated,
                             expected, &req_err)) {
      // 会话已变化时请求未发出：绝不能 NoteCloudPushEnqueue——入队按
      // 当前（新）账号绑定，正文会被新账号队列唤醒上传。只报失败，
      // 本地标题已改，原账号下次同步时以本地为准。
      const bool session_changed =
          req_err == VaultRequestError::SessionMismatch ||
          req_err == VaultRequestError::NotLoggedIn;
      if (!session_changed &&
          !NoteCloudPushUpdatePendingTitle(note_id, new_title,
                                           ReplaceOnlineMarkdownTitle)) {
        NoteCloudPushEnqueue(note_id, new_title, send_body);
      }
      if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, kMsgCloudPushFailed, 0, 0);
      }
    }
  }).detach();
}

void NotesWindow::RestoreLastDeletedCloudNote() {
  if (last_deleted_cloud_.body.empty() &&
      last_deleted_cloud_.title.empty()) {
    MistAlert(hwnd_, L"恢复云笔记", L"本次运行内没有可恢复的已删除云笔记。",
              MistMsgTone::Info);
    return;
  }
  if (!VaultHttpLoggedIn()) {
    EnsureLibraryCloudLogin();
    if (!VaultHttpLoggedIn()) {
      return;
    }
  }
  if (!last_deleted_cloud_.account.empty() &&
      last_deleted_cloud_.account != NoteCloudCurrentAccount()) {
    MistAlert(hwnd_, L"恢复云笔记",
              L"这篇笔记属于其他账号，已隔离，不会恢复到当前账号。",
              MistMsgTone::Warn);
    return;
  }
  const std::wstring title = last_deleted_cloud_.title.empty()
                                 ? L"未命名"
                                 : last_deleted_cloud_.title;
  const std::wstring body = last_deleted_cloud_.body.empty()
                                ? (L"# " + title + L"\n\n")
                                : last_deleted_cloud_.body;
  VaultHttpNote created;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  if (!VaultHttpCreateNote(title, body, &created, expected, nullptr) ||
      created.id <= 0) {
    MistAlert(hwnd_, L"恢复云笔记", L"恢复失败，请稍后重试。",
              MistMsgTone::Danger);
    return;
  }
  LibraryOnlineItem row;
  row.id = created.id;
  row.client_uid = created.client_uid;
  row.title = title;
  row.updated_at = created.updated_at;
  library_online_cache_.insert(library_online_cache_.begin(), std::move(row));
  RememberOnlineBody(created.id, title, body);
  last_deleted_cloud_ = DeletedCloudNote{};
  library_online_stale_ = false;
  PushLibraryRailState(false);
  if (status_) {
    SetWindowTextW(status_, L"已恢复云笔记");
  }
  ShowToast(L"已恢复刚删除的云笔记");
}

void NotesWindow::DeleteOnlineNote(int note_id,
                                   const std::wstring& fallback_title,
                                   bool confirm) {
  if (note_id <= 0) {
    return;
  }
  const std::wstring online_path = OnlineNotePathFromId(note_id);
  if (PathIsLocked(online_path)) {
    NotifyTabDeleteLocked();
    return;
  }
  std::wstring title = fallback_title;
  if (title.empty()) {
    for (const auto& n : library_online_cache_) {
      if (n.id == note_id) {
        title = n.title;
        break;
      }
    }
  }
  if (title.empty()) {
    title = NoteDisplayName(online_path, false);
  }
  if (title.empty()) {
    title = L"在线笔记";
  }

  const std::wstring prompt =
      L"确定要从云端删除笔记「" + title +
      L"」吗？\n删除后可通过菜单「恢复刚删除的云笔记」恢复（本次运行内）。";
  if (confirm &&
      !MistConfirm(hwnd_, L"删除云端笔记", prompt.c_str(), MistMsgTone::Danger)) {
    return;
  }

  const std::wstring norm_target = NormalizePathKey(online_path);
  const std::wstring cur_key = NormalizePathKey(path_);
  bool current_gone = false;
  if (!cur_key.empty() && _wcsicmp(norm_target.c_str(), cur_key.c_str()) == 0) {
    current_gone = true;
    dirty_ = false;
  }

  auto erase_path = [](std::vector<std::wstring>* list, const std::wstring& p) {
    const std::wstring key = NormalizePathKey(p);
    for (size_t i = 0; i < list->size(); ++i) {
      if (_wcsicmp(NormalizePathKey((*list)[i]).c_str(), key.c_str()) == 0) {
        list->erase(list->begin() + static_cast<ptrdiff_t>(i));
        return true;
      }
    }
    return false;
  };
  erase_path(&pinned_paths_, online_path);
  erase_path(&locked_paths_, online_path);

  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), norm_target.c_str()) == 0) {
      if (i < tab_states_.size()) {
        tab_states_.erase(tab_states_.begin() + static_cast<ptrdiff_t>(i));
      }
      tab_paths_.erase(tab_paths_.begin() + static_cast<ptrdiff_t>(i));
      if (tab_index_ >= static_cast<int>(i) && tab_index_ > 0) {
        --tab_index_;
      }
      break;
    }
  }

  // Keep one restore copy (title+body+owner) so a mistaken cloud delete is
  // recoverable in-session via 文件 → 恢复刚删除的云笔记. Only the latest
  // delete is kept, and only for the account that owned it.
  {
    std::wstring body;
    if (auto it = online_body_cache_.find(note_id);
        it != online_body_cache_.end()) {
      body = it->second.body;
    }
    if (body.empty()) {
      ReadOnlineDiskCache(note_id, &body);
    }
    last_deleted_cloud_.note_id = note_id;
    last_deleted_cloud_.title = title;
    last_deleted_cloud_.body = body;
    last_deleted_cloud_.account = NoteCloudCurrentAccount();
  }
  online_body_cache_.erase(note_id);
  DeleteOnlineDiskCache(note_id);
  cloud_sync_.links.erase(
      std::remove_if(cloud_sync_.links.begin(), cloud_sync_.links.end(),
                     [note_id](const auto& L) {
                       return L.note_id == note_id &&
                              L.account == NoteCloudCurrentAccount();
                     }),
      cloud_sync_.links.end());
  SaveNoteCloudSync(cloud_sync_);

  library_online_cache_.erase(
      std::remove_if(library_online_cache_.begin(), library_online_cache_.end(),
                     [note_id](const auto& it) { return it.id == note_id; }),
      library_online_cache_.end());

  if (current_gone) {
    if (!tab_paths_.empty()) {
      if (tab_index_ >= static_cast<int>(tab_paths_.size())) {
        tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
      }
      SwitchToTab(tab_index_, false);
    } else {
      path_.clear();
      if (edit_) {
        loading_ = true;
        SetWindowTextW(edit_, L"");
        loading_ = false;
      }
      SetNativeTitleText(L"");
      RefreshTitle();
      UpdatePreview();
    }
  }
  NoteCloudPushDrop(note_id);
  RebuildTabControl();
  PersistTabs();
  PushLibraryRailState(false);

  const std::wstring delete_account = NoteCloudCurrentAccount();
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  std::thread([hwnd = hwnd_, note_id, delete_account, expected]() {
    if (!VaultHttpLoggedIn() ||
        NoteCloudCurrentAccount() != delete_account) {
      if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, kMsgCloudDeleteFailed, 0, 0);
      }
      return;
    }
    // Retry: RequestRetry already handles transport-level retries, but a single
    // non-"ok" JSON body (CF 5xx page, empty body, expired session) used to
    // leave the note on the server while the local row was already gone — the
    // user saw "deleted" then the note came back on the next list refresh.
    // Bounded outer retry so a transient blip does not resurrect the note.
    bool ok = false;
    for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
      if (attempt > 0) {
        Sleep(400 * static_cast<DWORD>(attempt));
      }
      if (NoteCloudCurrentAccount() != delete_account) {
        break;  // switched account mid-retry: do not delete under it
      }
      // 请求内部按捕获的 gen/account 复核：预检后换号中止不发，
      // 不误删新账号同 id 笔记（P1-2）。
      VaultRequestError req_err = VaultRequestError::None;
      ok = VaultHttpDeleteNote(note_id, expected, &req_err);
      if (!ok && (req_err == VaultRequestError::SessionMismatch ||
                  req_err == VaultRequestError::NotLoggedIn)) {
        break;
      }
    }
    if (ok) {
      // Local row/tab already removed; nothing to update on success. (Sending
      // WM_APP+86 here used to reset sync_cloud_busy_ for an unrelated sync.)
      return;
    }
    if (hwnd && IsWindow(hwnd)) {
      // The local row/tab was already removed optimistically; the cloud copy
      // still exists, so surface the divergence and re-pull the list, otherwise
      // the note silently reappears on the next refresh.
      PostMessageW(hwnd, kMsgCloudDeleteFailed, 0, 0);
    }
  }).detach();
}

namespace {
// Worker→UI payload for「同步」(WM_APP+86). Bodies are fetched off-thread and
// applied (file writes + editor reload) on the UI thread, so a slow server
// never blocks typing and edits made while the fetch runs are respected.
struct SyncCloudBody {
  std::wstring path;
  int note_id = 0;
  std::wstring title;
  std::wstring body;
  // File identity at fetch start: if the local copy changed while the cloud
  // request was in flight, the user's edit wins and the cloud body is skipped.
  ULONGLONG local_size = 0;
  ULONGLONG local_mtime = 0;
};
struct SyncCloudResult {
  bool list_ok = false;
  std::vector<VaultHttpNote> list;
  std::vector<SyncCloudBody> bodies;
  // 结果绑定期望会话与本地代次，应用前双校验（B-P1-2）：换号后
  // 旧账号正文绝不落盘覆盖新账号同 id 本地文件/在线页签。
  VaultExpectedSession expected;
  uint64_t epoch = 0;
};
}  // namespace

void NotesWindow::SyncRefreshFromCloud() {
  if (!VaultHttpLoggedIn()) {
    EnsureLibraryCloudLogin();
    if (!VaultHttpLoggedIn()) {
      return;
    }
  }
  if (sync_cloud_busy_) {
    // Same latch risk as library_list_busy_: WM_APP+86 clears it, and if that
    // post is lost the button stays dead for the session.
    constexpr ULONGLONG kStaleMs = 180000;  // 3 min >> worst-case retry budget
    if (GetTickCount64() - sync_cloud_busy_since_ < kStaleMs) {
      if (status_) {
        SetWindowTextW(status_, L"同步正在进行…");
      }
      return;
    }
    sync_cloud_busy_ = false;  // stale marker — allow a fresh attempt
  }
  library_online_stale_ = true;
  // Snapshot the links: cloud_sync_ may mutate while the fetch is in flight.
  std::vector<NoteCloudLink> links;
  for (const auto& L : cloud_sync_.links) {
    if (NoteCloudLinkUsableForCurrent(L) && !L.path.empty() &&
        GetFileAttributesW(L.path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      links.push_back(L);
    }
  }
  std::vector<int> online_ids;
  for (const auto& tp : tab_paths_) {
    if (IsOnlineNotePath(tp)) {
      const int oid = OnlineNoteIdFromPath(tp);
      if (oid > 0 && std::find(online_ids.begin(), online_ids.end(), oid) == online_ids.end()) {
        online_ids.push_back(oid);
      }
    }
  }
  sync_cloud_busy_ = true;
  sync_cloud_busy_since_ = GetTickCount64();
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  const uint64_t epoch = session_epoch_;
  // Only hwnd captured (no `this`); result marshalled via WM_APP+86.
  std::thread([hwnd = hwnd_, expected, epoch, links = std::move(links), online_ids = std::move(online_ids)]() {
    auto* res = new SyncCloudResult();
    res->expected = expected;
    res->epoch = epoch;
    // 请求绑定期望会话：校验与取 token 之间换号也不发旧请求（B-P1-2）。
    res->list_ok = VaultHttpListNotes(&res->list, expected, nullptr);
    if (res->list_ok) {
      for (const auto& L : links) {
        VaultHttpNote n;
        if (VaultHttpGetNote(L.note_id, &n, expected, nullptr) &&
            n.id == L.note_id) {
          SyncCloudBody b;
          b.path = L.path;
          b.note_id = L.note_id;
          b.title = n.title;
          WIN32_FILE_ATTRIBUTE_DATA fad{};
          if (GetFileAttributesExW(L.path.c_str(), GetFileExInfoStandard,
                                   &fad)) {
            b.local_size = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) |
                           fad.nFileSizeLow;
            b.local_mtime =
                (static_cast<ULONGLONG>(fad.ftLastWriteTime.dwHighDateTime)
                 << 32) |
                fad.ftLastWriteTime.dwLowDateTime;
          }
          b.body = n.body.empty()
                       ? (L"# " + (n.title.empty() ? std::wstring(L"未命名")
                                                   : n.title) +
                          L"\n\n")
                       : n.body;
          res->bodies.push_back(std::move(b));
        }
      }
      for (int oid : online_ids) {
        VaultHttpNote n;
        if (VaultHttpGetNote(oid, &n, expected, nullptr)) {
          SyncCloudBody b;
          b.path = OnlineNotePathFromId(oid);
          b.note_id = oid;
          b.title = n.title;
          b.body = ReconcileOnlineMarkdownTitle(
              n.body, n.title.empty() ? std::wstring(L"未命名") : n.title);
          res->bodies.push_back(std::move(b));
        }
      }
    }
    // 即使期间会话已切换，也必须投递 WM_APP+86 让 UI 线程复位 sync_cloud_busy_；
    // WM_APP+86 内部核对期望账号+本地代次丢弃过期数据（B-P1-2）。
    if (!PostMessageW(hwnd, WM_APP + 86, 0,
                      reinterpret_cast<LPARAM>(res))) {
      delete res;
    }
  }).detach();
}

void NotesWindow::OpenOnlineNoteInEditor(int note_id) {
  if (note_id <= 0) {
    return;
  }
  if (!VaultHttpLoggedIn()) {
    EnsureLibraryCloudLogin();
    if (!VaultHttpLoggedIn()) {
      return;
    }
  }
  // Fetch body only on cache miss (first open). Tab switches reuse cache.
  // The fetch itself runs on the worker inside Load() (WM_APP+89), so opening
  // an online note never blocks the UI thread on a retrying HTTPS call.
  const std::wstring opath = OnlineNotePathFromId(note_id);
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (_wcsicmp(tab_paths_[i].c_str(), opath.c_str()) == 0) {
      SwitchToTab(static_cast<int>(i), true);
      return;
    }
  }
  if (!FlushDirtyBeforeLeave()) {
    return;
  }
  EvictOneTabForLimit();
  tab_paths_.push_back(opath);
  EnsureTabStates();
  tab_states_.back() = TabState{};
  tab_states_.back().wrap = word_wrap_;
  tab_states_.back().wysiwyg = true;
  auto cit = online_body_cache_.find(note_id);
  if (cit != online_body_cache_.end() && !cit->second.title.empty()) {
    tab_states_.back().title_hint = cit->second.title;
  }
  RebuildTabControl();
  SwitchToTab(static_cast<int>(tab_paths_.size()) - 1, false);
}

void NotesWindow::NewOnlineNoteInEditor() {
  if (!VaultHttpLoggedIn()) {
    EnsureLibraryCloudLogin();
    if (!VaultHttpLoggedIn()) {
      return;
    }
  }
  const std::wstring seed = L"# 未命名\n\n";
  // This call blocks the UI thread on the network (bounded now by the tightened
  // WinHTTP timeouts). Say what is happening instead of leaving the editor
  // looking hung for up to a minute.
  const std::wstring prev_status =
      status_ ? [&] {
        const int n = GetWindowTextLengthW(status_);
        std::wstring t(static_cast<size_t>(n) + 1, L'\0');
        GetWindowTextW(status_, t.data(), n + 1);
        t.resize(static_cast<size_t>(n));
        return t;
      }()
              : std::wstring();
  if (status_) {
    SetWindowTextW(status_, L"正在创建在线笔记…");
    UpdateWindow(status_);
  }
  const std::wstring new_uid = NoteCloudGenerateUid();
  VaultHttpNote created;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  const bool created_ok = VaultHttpCreateNote(L"未命名", seed, &created,
                                              expected, nullptr, new_uid);
  if (status_) {
    SetWindowTextW(status_, prev_status.c_str());
  }
  if (!created_ok || created.id <= 0) {
    MistAlert(hwnd_, L"在线笔记", L"新建失败，请稍后重试。",
              MistMsgTone::Danger);
    return;
  }
  // Same-file model: local .md + sync attribute.
  const std::wstring dir = JoinPath(NotesLibraryDir(true), L"云笔记");
  CreateDirectoryW(dir.c_str(), nullptr);
  std::wstring path = JoinPath(dir, L"未命名.md");
  if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
    for (int i = 1; i < 1000; ++i) {
      wchar_t suf[32];
      swprintf_s(suf, L"未命名_%02d.md", i);
      path = JoinPath(dir, suf);
      if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        break;
      }
    }
  }
  if (!AtomicWriteUtf8File(path, NarrowUtf8(seed), false)) {
    // The cloud note already exists but nothing landed on disk. Delete it again
    // rather than leaving an orphan the user can never open from the library.
    if (VaultHttpDeleteNote(created.id, expected, nullptr)) {
      MistAlert(hwnd_, L"在线笔记",
                L"写入本地文件失败，已撤销本次新建。请检查笔记库目录权限。",
                MistMsgTone::Danger);
    } else {
      MistAlert(hwnd_, L"在线笔记",
                L"写入本地文件失败，且未能撤销云端笔记，请稍后在「在线笔记」中手动删除",
                MistMsgTone::Danger);
      // Keep it visible so the user can remove it deliberately.
      LibraryOnlineItem orphan;
      orphan.id = created.id;
      orphan.title = L"未命名";
      orphan.updated_at = created.updated_at;
      library_online_cache_.insert(library_online_cache_.begin(),
                                   std::move(orphan));
      PushLibraryRailState(false);
    }
    return;
  }
  const std::wstring final_uid =
      created.client_uid.empty() ? new_uid : created.client_uid;
  NoteCloudUpsertLink(&cloud_sync_, path, created.id, true, final_uid);
  SaveNoteCloudSync(cloud_sync_);
  SaveLibraryUidIndex(NotesLibraryDir(true), cloud_sync_);
  RememberOnlineBody(created.id, L"未命名", seed);
  LibraryOnlineItem row;
  row.id = created.id;
  row.client_uid = final_uid;
  row.title = L"未命名";
  row.updated_at = created.updated_at;
  library_online_cache_.insert(library_online_cache_.begin(), std::move(row));
  library_online_stale_ = false;
  OpenPaths({path});
  PushLibraryRailState(false);
}

void NotesWindow::OpenOnlineNotes(bool create_new) {
  // Unified rail: no separate list popup. Create or just show the sidebar.
  if (!sidebar_visible_) {
    ToggleSidebar();  // calls LayoutClient()
  }
  EnsureLibraryRail();
  LayoutClient();  // position/show library WebView even if sidebar was already open
  if (create_new) {
    NewOnlineNoteInEditor();
  } else {
    // Pull the online list and refresh the WebView rail.
    PushLibraryRailState(true);
  }
}

std::wstring NotesWindow::SidebarPathFromItem(HTREEITEM item) const {
  if (!sidebar_ || !item) {
    return {};
  }
  TVITEMW it{};
  it.hItem = item;
  it.mask = TVIF_PARAM;
  if (!TreeView_GetItem(sidebar_, &it) || it.lParam == 0) {
    return {};
  }
  const size_t idx = static_cast<size_t>(it.lParam) - 1;
  if (idx >= sidebar_paths_.size()) {
    return {};
  }
  return sidebar_paths_[idx];
}

std::wstring NotesWindow::SidebarSelectedPath() {
  if (!sidebar_multi_.empty()) {
    return sidebar_multi_.back();
  }
  return SidebarPathFromItem(TreeView_GetSelection(sidebar_));
}

bool NotesWindow::SidebarPathInMulti(const std::wstring& path) const {
  if (path.empty()) {
    return false;
  }
  const std::wstring key = NormalizePathKey(path);
  for (const auto& p : sidebar_multi_) {
    if (_wcsicmp(NormalizePathKey(p).c_str(), key.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

void NotesWindow::SidebarClearMultiSelect() {
  if (sidebar_multi_.empty() && sidebar_anchor_path_.empty()) {
    return;
  }
  sidebar_multi_.clear();
  sidebar_anchor_path_.clear();
  if (sidebar_) {
    InvalidateRect(sidebar_, nullptr, FALSE);
  }
}

std::vector<std::wstring> NotesWindow::SidebarSelectedPaths() const {
  if (!sidebar_multi_.empty()) {
    return sidebar_multi_;
  }
  std::vector<std::wstring> one;
  // const_cast-free: duplicate GetSelection path
  if (!sidebar_) {
    return one;
  }
  HTREEITEM sel = TreeView_GetSelection(sidebar_);
  if (!sel) {
    return one;
  }
  TVITEMW it{};
  it.hItem = sel;
  it.mask = TVIF_PARAM;
  if (!TreeView_GetItem(sidebar_, &it) || it.lParam == 0) {
    return one;
  }
  const size_t idx = static_cast<size_t>(it.lParam) - 1;
  if (idx < sidebar_paths_.size()) {
    one.push_back(sidebar_paths_[idx]);
  }
  return one;
}

void NotesWindow::SidebarApplyClickSelect(HTREEITEM item, bool ctrl,
                                          bool shift) {
  if (!sidebar_ || !item) {
    return;
  }
  const std::wstring path = SidebarPathFromItem(item);
  if (path.empty()) {
    // Folder / root — clear multi, keep default tree focus.
    SidebarClearMultiSelect();
    TreeView_SelectItem(sidebar_, item);
    return;
  }
  if (shift && !sidebar_anchor_path_.empty()) {
    // Range select like Explorer: file items from anchor → click (visible order).
    std::vector<std::wstring> files;
    int ia = -1;
    int ib = -1;
    for (HTREEITEM cur = TreeView_GetRoot(sidebar_); cur;
         cur = TreeView_GetNextVisible(sidebar_, cur)) {
      const std::wstring p = SidebarPathFromItem(cur);
      if (p.empty()) {
        continue;
      }
      if (_wcsicmp(NormalizePathKey(p).c_str(),
                   NormalizePathKey(sidebar_anchor_path_).c_str()) == 0) {
        ia = static_cast<int>(files.size());
      }
      if (cur == item) {
        ib = static_cast<int>(files.size());
      }
      files.push_back(p);
    }
    if (ib < 0) {
      ib = ia >= 0 ? ia : 0;
    }
    if (ia < 0) {
      ia = ib;
    }
    const int lo = (std::min)(ia, ib);
    const int hi = (std::max)(ia, ib);
    sidebar_multi_.clear();
    for (int i = lo; i <= hi && i < static_cast<int>(files.size()); ++i) {
      sidebar_multi_.push_back(files[static_cast<size_t>(i)]);
    }
    TreeView_SelectItem(sidebar_, item);
    InvalidateRect(sidebar_, nullptr, FALSE);
    return;
  }
  if (ctrl) {
    // Toggle membership (Explorer / VS Code library).
    if (SidebarPathInMulti(path)) {
      const std::wstring key = NormalizePathKey(path);
      sidebar_multi_.erase(
          std::remove_if(sidebar_multi_.begin(), sidebar_multi_.end(),
                         [&](const std::wstring& p) {
                           return _wcsicmp(NormalizePathKey(p).c_str(),
                                           key.c_str()) == 0;
                         }),
          sidebar_multi_.end());
    } else {
      sidebar_multi_.push_back(path);
    }
    if (sidebar_anchor_path_.empty()) {
      sidebar_anchor_path_ = path;
    }
    TreeView_SelectItem(sidebar_, item);
    InvalidateRect(sidebar_, nullptr, FALSE);
    return;
  }
  sidebar_multi_.clear();
  sidebar_multi_.push_back(path);
  sidebar_anchor_path_ = path;
  TreeView_SelectItem(sidebar_, item);
  InvalidateRect(sidebar_, nullptr, FALSE);
}

void NotesWindow::OpenSelectedSidebarItem() {
  const std::wstring path = SidebarSelectedPath();
  if (path.empty()) {
    return;
  }
  OpenOrActivatePath(path);
}

bool NotesWindow::PathIsPinned(const std::wstring& path) const {
  const std::wstring key = NormalizePathKey(path);
  for (const auto& p : pinned_paths_) {
    if (_wcsicmp(NormalizePathKey(p).c_str(), key.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

bool NotesWindow::PathIsLocked(const std::wstring& path) const {
  if (path.empty()) {
    return false;
  }
  // 账号库 is permanently locked (cannot unlock).
  if (IsVaultAccountsNotePath(path)) {
    return true;
  }
  const std::wstring key = NormalizePathKey(path);
  for (const auto& p : locked_paths_) {
    if (_wcsicmp(NormalizePathKey(p).c_str(), key.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

void NotesWindow::ToggleLockPath(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  // 账号库不准解锁（也不需要再锁一次）。
  if (IsVaultAccountsNotePath(path)) {
    NotifyAccountsTabLocked();
    return;
  }
  const std::wstring norm = NormalizePathKey(path);
  for (size_t i = 0; i < locked_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(locked_paths_[i]).c_str(), norm.c_str()) ==
        0) {
      locked_paths_.erase(locked_paths_.begin() + static_cast<ptrdiff_t>(i));
      PersistTabs();
      RebuildTabControl();
      if (status_) {
        SetWindowTextW(status_, L"页签已解锁，可以删除");
      }
      return;
    }
  }
  locked_paths_.push_back(norm);
  PersistTabs();
  RebuildTabControl();
  if (status_) {
    SetWindowTextW(status_, L"页签已锁定，不可删除");
  }
}

void NotesWindow::ApplyPinnedTabOrder() {
  if (tab_paths_.empty()) {
    return;
  }
  EnsureTabStates();
  const std::wstring current = path_;
  std::vector<std::wstring> ordered;
  std::vector<TabState> ordered_states;
  ordered.reserve(tab_paths_.size());
  ordered_states.reserve(tab_paths_.size());
  auto take = [&](size_t i) {
    ordered.push_back(tab_paths_[i]);
    if (i < tab_states_.size()) {
      ordered_states.push_back(tab_states_[i]);
    } else {
      ordered_states.push_back(TabState{});
    }
  };
  for (const auto& pin : pinned_paths_) {
    const std::wstring pin_key = NormalizePathKey(pin);
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), pin_key.c_str()) ==
          0) {
        take(i);
        break;
      }
    }
  }
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (!PathIsPinned(tab_paths_[i])) {
      take(i);
    }
  }
  if (ordered.size() != tab_paths_.size()) {
    return;
  }
  tab_paths_ = std::move(ordered);
  tab_states_ = std::move(ordered_states);
  tab_index_ = 0;
  for (size_t i = 0; i < tab_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(),
                 NormalizePathKey(current).c_str()) == 0) {
      tab_index_ = static_cast<int>(i);
      break;
    }
  }
  path_ = tab_paths_[static_cast<size_t>(tab_index_)];
  RebuildTabControl();
}

void NotesWindow::TogglePinPath(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  // 账号库 stays pinned like a system sticky tab.
  if (IsVaultAccountsNotePath(path)) {
    NotifyAccountsTabLocked();
    return;
  }
  const std::wstring norm = NormalizePathKey(path);
  for (size_t i = 0; i < pinned_paths_.size(); ++i) {
    if (_wcsicmp(NormalizePathKey(pinned_paths_[i]).c_str(), norm.c_str()) ==
        0) {
      pinned_paths_.erase(pinned_paths_.begin() + static_cast<ptrdiff_t>(i));
      PersistTabs();
      ApplyPinnedTabOrder();
      RebuildSidebar();
      RebuildTabControl();
      PushLibraryRailState(false);
      return;
    }
  }
  pinned_paths_.push_back(norm);
  PersistTabs();
  ApplyPinnedTabOrder();
  RebuildSidebar();
  RebuildTabControl();
  PushLibraryRailState(false);
}

void NotesWindow::RunSidebarSearch() {
  if (!sidebar_results_ || !sidebar_search_) {
    return;
  }
  wchar_t buf[256] = {};
  GetWindowTextW(sidebar_search_, buf, 256);
  const std::wstring query = buf;
  SendMessageW(sidebar_results_, LB_RESETCONTENT, 0, 0);
  sidebar_hits_.clear();
  if (query.empty()) {
    LayoutClient();
    return;
  }
  // Load search prefs once per window — LoadAppPrefs() re-reads the JSON from
  // disk on every debounced keystroke otherwise.
  if (!sidebar_search_prefs_loaded_) {
    const AppPrefs prefs = LoadAppPrefs();
    notes_search_case_sensitive_ = prefs.notes_search_case_sensitive;
    notes_search_max_hits_ = prefs.notes_search_max_hits;
    notes_search_max_file_bytes_ = prefs.notes_search_max_file_bytes;
    sidebar_search_prefs_loaded_ = true;
  }
  sidebar_hits_ =
      SearchNotesLibrary(NotesLibraryDir(true), query,
                         notes_search_case_sensitive_,
                         notes_search_max_hits_,
                         notes_search_max_file_bytes_);
  for (const auto& hit : sidebar_hits_) {
    std::wstring label = NoteDisplayName(hit.path, true);
    if (hit.line >= 0) {
      label += L"  · 行 " + std::to_wstring(hit.line + 1);
    }
    SendMessageW(sidebar_results_, LB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(label.c_str()));
  }
  LayoutClient();
}

void NotesWindow::OpenSidebarResult(int index) {
  if (index < 0 || index >= static_cast<int>(sidebar_hits_.size())) {
    return;
  }
  const NoteSearchHit& hit = sidebar_hits_[static_cast<size_t>(index)];
  OpenOrActivatePath(hit.path);
  if (hit.line < 0) {
    return;
  }
  if (PathLooksMarkdown() && wysiwyg_) {
    SetMarkdownSourceView(true);
  } else if (!PathLooksMarkdown()) {
    has_pending_tab_markdown_ = false;
    if (wysiwyg_) {
      wysiwyg_ = false;
      ApplyWysiwygVisibility();
    }
  }
  if (preview_ && preview_web_.Host()) {
    preview_web_.Hide();
  }
  pending_goto_line_ = hit.line;
  PostMessageW(hwnd_, WM_APP + 60, 0, 0);
}

void NotesWindow::RebuildSidebar() {
  if (!sidebar_) {
    return;
  }
  // Ensure Explorer-visible names match UI before we rebuild labels.
  HealUntitledDraftsOnDisk();
  // Freeze paint while wiping/rebuilding — TreeView per-item redraw is the
  // main hitch after delete / pin / rename (Explorer-class notes rails).
  SendMessageW(sidebar_, WM_SETREDRAW, FALSE, 0);
  // DeleteAllItems invalidates every HTREEITEM; a drag still holding one would
  // use freed handles. Drop the gesture outright here (rather than finishing it)
  // because finishing would call ApplySidebarDrop → RebuildSidebar again.
  if (sidebar_drag_item_ || sidebar_drag_target_) {
    sidebar_drag_item_ = nullptr;
    sidebar_drag_target_ = nullptr;
    if (GetCapture() == hwnd_) {
      ReleaseCapture();
    }
  }
  TreeView_DeleteAllItems(sidebar_);
  sidebar_paths_.clear();
  sidebar_label_item_ = nullptr;
  sidebar_multi_.clear();
  sidebar_anchor_path_.clear();
  const std::wstring root = NotesLibraryDir(true);
  CreateDirectoryW(root.c_str(), nullptr);

  // Precompute the pinned set once: PathIsPinned() re-normalizes every pinned
  // path per call, and the walk below asks once per file. Rebuilding a tree of
  // N notes with P pins cost N×P mutex-guarded path normalizations.
  std::set<std::wstring> pinned_keys;
  for (const auto& p : pinned_paths_) {
    pinned_keys.insert(NormalizePathKey(p));
  }
  auto is_pinned_fast = [&pinned_keys](const std::wstring& full) {
    return !pinned_keys.empty() &&
           pinned_keys.count(NormalizePathKey(full)) != 0;
  };

  bool sidebar_healed = false;
  auto retarget_after_heal = [&](const std::wstring& old_path,
                                 const std::wstring& new_path) {
    if (old_path.empty() || new_path.empty() ||
        _wcsicmp(NormalizePathKey(old_path).c_str(),
                 NormalizePathKey(new_path).c_str()) == 0) {
      return;
    }
    RetargetNotePath(old_path, new_path);
    sidebar_healed = true;
  };

  auto insert = [&](HTREEITEM parent, const std::wstring& full, bool is_dir,
                    const std::wstring& display) {
    TVINSERTSTRUCTW ins{};
    ins.hParent = parent;
    ins.hInsertAfter = TVI_LAST;
    ins.item.mask = TVIF_TEXT | TVIF_PARAM;
    std::wstring label = display;
    if (label.empty()) {
      const size_t slash = full.find_last_of(L"\\/");
      label = slash == std::wstring::npos ? full : full.substr(slash + 1);
    }
    ins.item.pszText = label.data();
    ins.item.lParam = 0;
    if (!is_dir) {
      sidebar_paths_.push_back(full);
      ins.item.lParam = static_cast<LPARAM>(sidebar_paths_.size());
    }
    return TreeView_InsertItem(sidebar_, &ins);
  };

  std::function<void(const std::wstring&, HTREEITEM, int)> walk =
      [&](const std::wstring& dir, HTREEITEM parent, int depth) {
        WIN32_FIND_DATAW fd{};
        const std::wstring pat = dir + L"\\*";
        HANDLE h = FindFirstFileW(pat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) {
          return;
        }
        struct Entry {
          std::wstring name;
          std::wstring full;
          bool dir = false;
          bool pinned = false;
          ULONGLONG ctime = 0;
        };
        std::vector<Entry> entries;
        do {
          if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") ||
                fd.cFileName[0] == L'.') {
              continue;
            }
            Entry e{fd.cFileName, dir + L"\\" + fd.cFileName, true, false, 0};
            ULARGE_INTEGER u{};
            u.LowPart = fd.ftCreationTime.dwLowDateTime;
            u.HighPart = fd.ftCreationTime.dwHighDateTime;
            e.ctime = u.QuadPart;
            entries.push_back(std::move(e));
          } else if (IsOpenablePath(fd.cFileName)) {
            std::wstring full = dir + L"\\" + fd.cFileName;
            // DeskNote does not list 账号库.md (DeskTidy vault UI owns it).
            if (IsVaultAccountsNotePath(full)) {
              continue;
            }
            const std::wstring old_full = full;
            if (HealEnglishUntitledPath(&full)) {
              retarget_after_heal(old_full, full);
            }
            // Match window title / tab: document title → localized stem.
            Entry e{NoteDisplayName(full, true), full, false, false, 0};
            e.pinned = is_pinned_fast(e.full);
            ULARGE_INTEGER u{};
            u.LowPart = fd.ftCreationTime.dwLowDateTime;
            u.HighPart = fd.ftCreationTime.dwHighDateTime;
            e.ctime = u.QuadPart;
            // Lead pad for thumbtack paint (same glyph as tab chips — no ★).
            if (e.pinned) {
              e.name = L"   " + e.name;
            }
            entries.push_back(std::move(e));
          }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        // Dirs first; then files honour the user's drag order (sidebar_order_),
        // with any unlisted file falling back to pinned → newest → name.
        const auto ord_it = sidebar_order_.find(NormalizePathKey(dir));
        const std::vector<std::wstring>* order =
            (ord_it == sidebar_order_.end()) ? nullptr : &ord_it->second;
        auto rank_of = [order](const std::wstring& full) -> size_t {
          if (!order) {
            return (std::numeric_limits<size_t>::max)();
          }
          const std::wstring key = NormalizePathKey(full);
          for (size_t i = 0; i < order->size(); ++i) {
            if (_wcsicmp((*order)[i].c_str(), key.c_str()) == 0) {
              return i;
            }
          }
          return (std::numeric_limits<size_t>::max)();
        };
        std::sort(entries.begin(), entries.end(),
                  [&](const Entry& a, const Entry& b) {
                    if (a.dir != b.dir) {
                      return a.dir;
                    }
                    if (order) {
                      const size_t ra = rank_of(a.full);
                      const size_t rb = rank_of(b.full);
                      if (ra != rb) {
                        return ra < rb;
                      }
                    }
                    if (a.pinned != b.pinned) {
                      return a.pinned && !b.pinned;
                    }
                    if (a.ctime != b.ctime) {
                      return a.ctime > b.ctime;
                    }
                    return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
                  });
        for (const auto& e : entries) {
          HTREEITEM it = insert(parent, e.full, e.dir, e.name);
          if (e.dir && depth < 2) {
            walk(e.full, it, depth + 1);
          }
        }
      };

  HTREEITEM root_item = insert(TVI_ROOT, root, true, L"");
  if (root_item) {
    // Product label — avoid raw folder name 「笔记」looking like OS Explorer.
    TVITEMW item{};
    item.mask = TVIF_HANDLE | TVIF_TEXT;
    item.hItem = root_item;
    wchar_t label[] = L"全部笔记";
    item.pszText = label;
    TreeView_SetItem(sidebar_, &item);
  }
  walk(root, root_item, 0);
  TreeView_Expand(sidebar_, root_item, TVE_EXPAND);
  // Keep root visible — EnsureVisible on a deep child used to scroll「全部笔记」
  // half off the top of the rail.
  if (root_item) {
    TreeView_EnsureVisible(sidebar_, root_item);
  }
  SendMessageW(sidebar_, WM_SETREDRAW, TRUE, 0);
  RedrawWindow(sidebar_, nullptr, nullptr,
               RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
  if (sidebar_healed) {
    SchedulePersistTabs();
    RebuildTabControl();
    RefreshTitle();
  }
  if (!path_.empty()) {
    HighlightSidebarPath(path_);
  }
  EnsureLibraryRail();
  // Local tree changed; keep online cache unless marked stale (refresh/login).
  PushLibraryRailState(false);
}

// --- Library tree drag-to-order (FALLBACK PATH ONLY) -----------------------
// When WebView2 is available the note list is rendered by notes_library.html and
// this TreeView is hidden (see LayoutClient: `ShowWindow(sidebar_, SW_HIDE)`),
// so the drag users actually interact with lives in that page. This Win32
// implementation only runs on the fallback path where the WebView failed to
// create — it is kept so that mode is not feature-less.
//
// TVN_BEGINDRAG starts a modal-ish drag: we own the loop with SetCapture and
// move the dragged item to the hovered sibling on each WM_MOUSEMOVE. Order is
// persisted per parent folder in sidebar_order_ so it survives rebuilds.

void NotesWindow::StartSidebarDrag(HTREEITEM item) {
  if (!item || !sidebar_) {
    return;
  }
  // Only files reorder — moving a folder under a file would break the tree.
  TVITEMW ti{};
  ti.mask = TVIF_HANDLE | TVIF_PARAM;
  ti.hItem = item;
  if (!TreeView_GetItem(sidebar_, &ti) || ti.lParam == 0) {
    return;
  }
  sidebar_drag_item_ = item;
  SetCapture(hwnd_);
  SetCursor(LoadCursor(nullptr, IDC_SIZENS));
}

void NotesWindow::MoveSidebarItem(HTREEITEM drag_item, HTREEITEM target_item,
                                  bool after) {
  if (!sidebar_ || !drag_item || !target_item || drag_item == target_item) {
    return;
  }
  // Siblings only — the order list is keyed by the parent folder, and moving a
  // file into another folder is a file-system operation we do not do here.
  if (TreeView_GetParent(sidebar_, drag_item) !=
      TreeView_GetParent(sidebar_, target_item)) {
    return;
  }
  TVITEMW dt{};
  dt.mask = TVIF_HANDLE | TVIF_PARAM;
  dt.hItem = drag_item;
  if (!TreeView_GetItem(sidebar_, &dt) || dt.lParam == 0) {
    return;
  }
  TVITEMW tt{};
  tt.mask = TVIF_HANDLE | TVIF_PARAM;
  tt.hItem = target_item;
  if (!TreeView_GetItem(sidebar_, &tt) || tt.lParam == 0) {
    return;
  }
  // Only record the intent here. Re-inserting the item on every WM_MOUSEMOVE
  // destroyed and recreated the node under the cursor (flicker, and the drag
  // item handle went stale mid-gesture). The reorder is applied once on drop.
  sidebar_drag_target_ = target_item;
  sidebar_drag_after_ = after;
}

// Apply the recorded drop: rebuild the sibling ordering list for that folder,
// persist it, then rebuild the tree once so the new order shows. A single
// rebuild on drop is fine (and reuses the peek/title caches); it is the
// per-mousemove re-insert that was removed from MoveSidebarItem().
void NotesWindow::ApplySidebarDrop() {
  HTREEITEM drag_item = sidebar_drag_item_;
  HTREEITEM target_item = sidebar_drag_target_;
  const bool after = sidebar_drag_after_;
  sidebar_drag_item_ = nullptr;
  sidebar_drag_target_ = nullptr;
  if (!sidebar_ || !drag_item || !target_item || drag_item == target_item) {
    return;
  }
  const HTREEITEM drag_parent = TreeView_GetParent(sidebar_, drag_item);
  if (drag_parent != TreeView_GetParent(sidebar_, target_item)) {
    return;
  }
  TVITEMW dt{};
  dt.mask = TVIF_HANDLE | TVIF_PARAM;
  dt.hItem = drag_item;
  if (!TreeView_GetItem(sidebar_, &dt) || dt.lParam == 0) {
    return;
  }
  const size_t drag_idx = static_cast<size_t>(dt.lParam) - 1;
  if (drag_idx >= sidebar_paths_.size()) {
    return;
  }
  const std::wstring drag_path = sidebar_paths_[drag_idx];
  const size_t ds = drag_path.find_last_of(L"\\/");
  const std::wstring parent_dir = ds == std::wstring::npos
                                      ? NotesLibraryDir(true)
                                      : drag_path.substr(0, ds);

  // Rebuild the ordering list from what is on screen, then move the drag entry
  // next to the drop target.
  std::vector<std::wstring> keys;
  for (HTREEITEM c = TreeView_GetChild(sidebar_, drag_parent); c;
       c = TreeView_GetNextSibling(sidebar_, c)) {
    TVITEMW ct{};
    ct.mask = TVIF_HANDLE | TVIF_PARAM;
    ct.hItem = c;
    if (TreeView_GetItem(sidebar_, &ct) && ct.lParam > 0) {
      const size_t idx = static_cast<size_t>(ct.lParam) - 1;
      if (idx < sidebar_paths_.size()) {
        keys.push_back(NormalizePathKey(sidebar_paths_[idx]));
      }
    }
  }
  const std::wstring drag_key = NormalizePathKey(drag_path);
  keys.erase(std::remove(keys.begin(), keys.end(), drag_key), keys.end());

  TVITEMW tt{};
  tt.mask = TVIF_HANDLE | TVIF_PARAM;
  tt.hItem = target_item;
  if (TreeView_GetItem(sidebar_, &tt) && tt.lParam > 0) {
    const size_t ti = static_cast<size_t>(tt.lParam) - 1;
    if (ti < sidebar_paths_.size()) {
      const std::wstring tgt_key = NormalizePathKey(sidebar_paths_[ti]);
      auto pos = std::find(keys.begin(), keys.end(), tgt_key);
      if (pos == keys.end()) {
        keys.push_back(drag_key);
      } else {
        keys.insert(after ? std::next(pos) : pos, drag_key);
      }
    }
  }
  sidebar_order_[NormalizePathKey(parent_dir)] = keys;
  PersistSidebarOrder();
  // Re-sort the tree once; cheap because it reuses the already-built rows.
  RebuildSidebar();
}

void NotesWindow::EndSidebarDrag() {
  if (GetCapture() == hwnd_) {
    ReleaseCapture();
  }
  // Pending drop is applied only if the gesture actually moved somewhere.
  if (sidebar_drag_item_ && sidebar_drag_target_) {
    ApplySidebarDrop();
  }
  sidebar_drag_item_ = nullptr;
  sidebar_drag_target_ = nullptr;
}

void NotesWindow::PersistSidebarOrder() {
  const std::wstring file = JoinPath(NativeDataDir(), L"notes_sidebar_order.json");
  std::ostringstream out;
  out << "{\"dirs\":{";
  bool first_dir = true;
  for (const auto& kv : sidebar_order_) {
    if (kv.second.empty()) {
      continue;
    }
    out << (first_dir ? "\n  " : ",\n  ");
    out << "\"" << EscapeJson(NarrowUtf8(kv.first)) << "\":[";
    bool first_item = true;
    for (const auto& p : kv.second) {
      out << (first_item ? "\n    " : ",\n    ");
      out << "\"" << EscapeJson(NarrowUtf8(p)) << "\"";
      first_item = false;
    }
    out << "\n  ]";
    first_dir = false;
  }
  out << "\n}}\n";
  if (!WindowJsonStoreCanSave(file, &sidebar_order_guard_,
                              "notes_sidebar_order.json")) {
    return;
  }
  if (AtomicWriteUtf8File(file, out.str(), true, false,
                          /*bak_requires_valid_json=*/true)) {
    sidebar_order_guard_.MarkSaved();
  }
}

void NotesWindow::LoadSidebarOrder() {
  sidebar_order_.clear();
  const std::wstring file = JoinPath(NativeDataDir(), L"notes_sidebar_order.json");
  std::string raw;
  if (!ReadWindowJsonStore(file, &sidebar_order_guard_, &raw,
                           "notes_sidebar_order.json")) {
    return;
  }
  // Minimal parser: {"dirs":{"<dir>":["<file>",...], ...}}
  size_t pos = raw.find("\"dirs\"");
  if (pos == std::string::npos) {
    return;
  }
  pos = raw.find('{', pos);
  if (pos == std::string::npos) {
    return;
  }
  // Match the closing brace by depth: a plain find('}') stops at the first
  // nested object's brace and truncates the parse. String literals are
  // skipped so a '}' inside a path cannot unbalance the count.
  size_t end = std::string::npos;
  {
    int depth = 0;
    bool in_str = false;
    for (size_t k = pos; k < raw.size(); ++k) {
      const char c = raw[k];
      if (in_str) {
        if (c == '\\') {
          ++k;  // skip escaped char
        } else if (c == '"') {
          in_str = false;
        }
        continue;
      }
      if (c == '"') {
        in_str = true;
      } else if (c == '{') {
        ++depth;
      } else if (c == '}') {
        if (--depth == 0) {
          end = k;
          break;
        }
      }
    }
  }
  if (end == std::string::npos) {
    return;
  }
  auto find_closing_quote = [&](size_t open_q, size_t limit) -> size_t {
    for (size_t p = open_q + 1; p < limit; ++p) {
      if (raw[p] == '\\' && p + 1 < limit) {
        ++p;
      } else if (raw[p] == '"') {
        return p;
      }
    }
    return std::string::npos;
  };
  size_t i = pos + 1;
  while (i < end) {
    const size_t kq = raw.find('"', i);
    if (kq == std::string::npos || kq >= end) {
      break;
    }
    const size_t kq2 = find_closing_quote(kq, end);
    if (kq2 == std::string::npos) {
      break;
    }
    const std::wstring dir_key_raw =
        WidenUtf8(UnescapeJsonUtf8(raw.substr(kq + 1, kq2 - kq - 1)));
    const bool is_rail_key = dir_key_raw.rfind(L"__rail:", 0) == 0;
    const bool is_online_rail = (dir_key_raw == L"__rail:online__");
    const size_t arr_open = raw.find('[', kq2);
    if (arr_open == std::string::npos || arr_open > end) {
      break;  // no array for this key — stop rather than search past the end
    }
    const size_t arr_close = raw.find(']', arr_open);
    if (arr_close == std::string::npos || arr_close > end) {
      break;
    }
    std::vector<std::wstring> items;
    size_t j = arr_open + 1;
    while (j < arr_close) {
      const size_t q1 = raw.find('"', j);
      if (q1 == std::string::npos || q1 >= arr_close) {
        break;
      }
      const size_t q2 = find_closing_quote(q1, arr_close);
      if (q2 == std::string::npos) {
        break;
      }
      const std::wstring item_raw =
          WidenUtf8(UnescapeJsonUtf8(raw.substr(q1 + 1, q2 - q1 - 1)));
      items.push_back(is_online_rail ? item_raw : NormalizePathKey(item_raw));
      j = q2 + 1;
    }
    if (!items.empty()) {
      const std::wstring map_key =
          is_rail_key ? dir_key_raw : NormalizePathKey(dir_key_raw);
      sidebar_order_[map_key] = std::move(items);
    }
    i = arr_close + 1;
  }
}

// Move images in <note folder>/assets that no note body references to the
// Recycle Bin (recoverable). Deliberately conservative — it would rather miss
// an orphan than delete a live image:
//   * only the local library is scanned, and the 云笔记 subtree is skipped —
//     an online-only note has no local body, so its images would look orphaned;
//   * references are matched by bare FILENAME across the whole library, so a
//     same-named file in another note's assets/ also counts as referenced
//     (under-deletes rather than risk a false positive);
//   * the user has to invoke it explicitly from the menu and confirm the list.
namespace {
// Last path component ("…\\assets" -> "assets").
std::wstring LeafOfPath(const std::wstring& p) {
  const size_t slash = p.find_last_of(L"\\/");
  return slash == std::wstring::npos ? p : p.substr(slash + 1);
}

// Case-folded bare filename, used as the reference-set key. NormalizePathKey
// must NOT be used here: it resolves through GetFullPathNameW, so a bare name
// like "x.png" becomes "<cwd>\\x.png" and can never match a real file —
// every image would then look unreferenced and be deleted.
std::wstring AssetKey(const std::wstring& name) {
  std::wstring k = LeafOfPath(name);
  for (auto& c : k) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  return k;
}
}  // namespace

void NotesWindow::CleanOrphanNoteAssets() {
  const std::wstring root = NotesLibraryDir(false);
  if (root.empty()) {
    return;
  }
  // 1) Collect every referenced asset filename from all note bodies.
  std::set<std::wstring> referenced;
  const std::wstring cloud_dir = NormalizePathKey(JoinPath(root, L"云笔记"));
  // If any note body cannot be scanned, we cannot prove that the images it
  // references are unreferenced — and deleting them would be data loss. The
  // reference set is global across the library, so one skipped note is enough
  // to make the whole diff unsound. Abort instead of deleting.
  std::wstring unscannable;
  for (const auto& note : ListNoteFiles(root)) {
    if (NormalizePathKey(note).rfind(cloud_dir, 0) == 0) {
      continue;  // online-note mirror — see the header comment
    }
    // Skip anything implausibly large for a note. Reading a stray multi-GB
    // file into memory here would hang the UI thread; such a file is not a
    // note body we could meaningfully scan for asset references anyway.
    // Because we cannot scan it, bail out of the whole cleanup (below) rather
    // than treat its images as orphans.
    {
      WIN32_FILE_ATTRIBUTE_DATA fad{};
      constexpr unsigned long long kMaxScanBytes = 16ull * 1024ull * 1024ull;
      if (!GetFileAttributesExW(note.c_str(), GetFileExInfoStandard, &fad)) {
        continue;
      }
      const ULONGLONG sz =
          (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
      if (sz > kMaxScanBytes) {
        if (unscannable.empty()) {
          unscannable = note;
        }
        continue;
      }
    }
    std::ifstream in(note, std::ios::binary);
    if (!in) {
      // Unreadable for another reason (lock, permission) — same hazard as the
      // oversize skip: its references are unknown.
      if (unscannable.empty()) {
        unscannable = note;
      }
      continue;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string raw = ss.str();
    std::wstring body;
    TextFileEncoding enc = TextFileEncoding::Utf8;
    if (!DecodeTextFileBytes(raw, &body, &enc)) {
      body = WidenUtf8(raw);
    }
    auto scan_asset_refs = [&](const std::wstring& body) {
      auto hex_nibble = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
      };
      auto url_decode_leaf = [&](const std::wstring& raw_ref) -> std::wstring {
        std::string utf8;
        utf8.reserve(raw_ref.size());
        for (size_t k = 0; k < raw_ref.size(); ++k) {
          if (raw_ref[k] == L'%' && k + 2 < raw_ref.size()) {
            const int hi = hex_nibble(raw_ref[k + 1]);
            const int lo = hex_nibble(raw_ref[k + 2]);
            if (hi >= 0 && lo >= 0) {
              utf8.push_back(static_cast<char>((hi << 4) | lo));
              k += 2;
              continue;
            }
          }
          if (raw_ref[k] <= 0x7F) {
            utf8.push_back(static_cast<char>(raw_ref[k]));
          } else {
            utf8 += NarrowUtf8(std::wstring(1, raw_ref[k]));
          }
        }
        return WidenUtf8(utf8);
      };
      for (const wchar_t* needle : {L"assets/", L"assets\\"}) {
        const size_t nlen = wcslen(needle);
        size_t pos = 0;
        while ((pos = body.find(needle, pos)) != std::wstring::npos) {
          size_t begin = pos + nlen;
          size_t end = begin;
          while (end < body.size() && body[end] != L'"' && body[end] != L'\'' &&
                 body[end] != L')' && body[end] != L' ' && body[end] != L'\n' &&
                 body[end] != L'\r' && body[end] != L'>' && body[end] != L'#' &&
                 body[end] != L'?') {
            ++end;
          }
          if (end > begin) {
            const std::wstring ref = body.substr(begin, end - begin);
            referenced.insert(AssetKey(ref));
            const std::wstring decoded = url_decode_leaf(ref);
            if (!decoded.empty()) {
              referenced.insert(AssetKey(decoded));
            }
          }
          pos = end;
        }
      }
    };
    scan_asset_refs(body);
  }
  // 将当前尚未落盘的脏编辑正文也纳入引用集合，避免刚插入图片未保存就被清理误删。
  if (dirty_) {
    if (wysiwyg_) {
      SyncFromWysiwyg();
    }
    const std::wstring live_body =
        wysiwyg_ ? web_.CachedMarkdown() : CurrentPlainText();
    if (!live_body.empty()) {
      for (const wchar_t* needle : {L"assets/", L"assets\\"}) {
        const size_t nlen = wcslen(needle);
        size_t pos = 0;
        while ((pos = live_body.find(needle, pos)) != std::wstring::npos) {
          size_t begin = pos + nlen;
          size_t end = begin;
          while (end < live_body.size() && live_body[end] != L'"' &&
                 live_body[end] != L'\'' && live_body[end] != L')' &&
                 live_body[end] != L' ' && live_body[end] != L'\n' &&
                 live_body[end] != L'\r' && live_body[end] != L'>' &&
                 live_body[end] != L'#' && live_body[end] != L'?') {
            ++end;
          }
          if (end > begin) {
            referenced.insert(AssetKey(live_body.substr(begin, end - begin)));
          }
          pos = end;
        }
      }
    }
  }

  // If any note body could not be scanned, its references are unknown and the
  // orphan set would be unsound — refuse to delete anything. Better to leave a
  // few orphans than to delete a live image referenced only from that note.
  if (!unscannable.empty()) {
    LogLine(L"[notes] orphan cleanup skipped: unscannable note %s",
            unscannable.c_str());
    MistAlert(hwnd_, L"清理图片",
              (L"有笔记无法读取（可能过大或被占用），无法确认图片是否仍在引用，"
               L"已取消清理以免误删。\n\n" +
               unscannable)
                  .c_str(),
              MistMsgTone::Warn);
    return;
  }

  // 2) Walk every assets/ directory in the local library (skipping 云笔记)
  //    and diff against the reference set.
  std::vector<std::wstring> orphans;
  std::vector<std::wstring> dirs{root};
  for (size_t i = 0; i < dirs.size() && dirs.size() < 512; ++i) {
    const std::wstring dir = dirs[i];
    if (NormalizePathKey(dir).rfind(cloud_dir, 0) == 0) {
      continue;
    }
    const bool is_assets =
        _wcsicmp(LeafOfPath(dir).c_str(), L"assets") == 0;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }
    do {
      const std::wstring name = fd.cFileName;
      if (name == L"." || name == L"..") {
        continue;
      }
      const std::wstring full = JoinPath(dir, name);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        dirs.push_back(full);
        continue;
      }
      if (!is_assets) {
        continue;
      }
      // Never touch system/hidden files (desktop.ini, thumbnails) or anything
      // that is not an image this editor knows how to insert — the reference
      // scan only collects "assets/<name>" strings, so an unreferenced .txt or
      // .json sitting in assets/ is not an orphan image, it is just a file.
      if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
        continue;
      }
      {
        const size_t dot = name.find_last_of(L'.');
        std::wstring ext = dot == std::wstring::npos ? L"" : name.substr(dot);
        for (auto& c : ext) {
          if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
          }
        }
        if (!IsImageDropSuffix(ext)) {
          continue;
        }
      }
      if (referenced.count(AssetKey(name)) != 0) {
        continue;
      }
      orphans.push_back(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }

  if (orphans.empty()) {
    MistAlert(hwnd_, L"清理图片", L"没有发现未被引用的图片。",
              MistMsgTone::Info);
    return;
  }
  std::wstring msg = L"发现 " + std::to_wstring(orphans.size()) +
                     L" 个未被任何笔记引用的图片：\n\n";
  const size_t kPreview = 8;
  for (size_t i = 0; i < orphans.size() && i < kPreview; ++i) {
    msg += L"  " + LeafOfPath(orphans[i]) + L"\n";
  }
  if (orphans.size() > kPreview) {
    msg += L"  …\n";
  }
  msg += L"\n将移入回收站（可恢复）。确定继续？";
  if (!MistConfirm(hwnd_, L"清理未引用的图片", msg.c_str(), MistMsgTone::Warn)) {
    return;
  }
  int moved = 0;
  for (const auto& p : orphans) {
    if (RecyclePathQuiet(hwnd_, p)) {
      ++moved;
    }
  }
  InvalidateNotesFileCache();
  if (status_) {
    SetWindowTextW(status_,
                   (L"已清理 " + std::to_wstring(moved) + L" 个未引用的图片")
                       .c_str());
  }
}

void NotesWindow::SidebarUpsertFile(const std::wstring& path) {
  if (!sidebar_ || path.empty()) {
    return;
  }
  const std::wstring key = NormalizePathKey(path);
  // Already present → refresh label + select (common after close-last).
  HTREEITEM found = nullptr;
  std::function<void(HTREEITEM)> walk = [&](HTREEITEM item) {
    while (item && !found) {
      TVITEMW ti{};
      ti.mask = TVIF_HANDLE | TVIF_PARAM;
      ti.hItem = item;
      if (TreeView_GetItem(sidebar_, &ti) && ti.lParam > 0) {
        const size_t idx = static_cast<size_t>(ti.lParam) - 1;
        if (idx < sidebar_paths_.size() &&
            _wcsicmp(NormalizePathKey(sidebar_paths_[idx]).c_str(),
                     key.c_str()) == 0) {
          found = item;
          return;
        }
      }
      if (HTREEITEM child = TreeView_GetChild(sidebar_, item)) {
        walk(child);
      }
      item = TreeView_GetNextSibling(sidebar_, item);
    }
  };
  walk(TreeView_GetRoot(sidebar_));
  std::wstring label = NoteDisplayName(path, false);
  if (PathIsPinned(path)) {
    label = L"   " + label;
  }
  if (found) {
    TVITEMW set{};
    set.mask = TVIF_HANDLE | TVIF_TEXT;
    set.hItem = found;
    set.pszText = label.data();
    TreeView_SetItem(sidebar_, &set);
    HighlightSidebarPath(path);
    return;
  }
  HTREEITEM root = TreeView_GetRoot(sidebar_);
  if (!root) {
    return;
  }
  sidebar_paths_.push_back(path);
  TVINSERTSTRUCTW ins{};
  ins.hParent = root;
  ins.hInsertAfter = TVI_FIRST;  // newest draft on top (ctime sort parity)
  ins.item.mask = TVIF_TEXT | TVIF_PARAM;
  ins.item.pszText = label.data();
  ins.item.lParam = static_cast<LPARAM>(sidebar_paths_.size());
  HTREEITEM it = TreeView_InsertItem(sidebar_, &ins);
  if (it) {
    TreeView_Expand(sidebar_, root, TVE_EXPAND);
    HighlightSidebarPath(path);
  }
}

void NotesWindow::SidebarRemovePaths(const std::vector<std::wstring>& paths) {
  if (paths.empty()) {
    return;
  }
  std::vector<std::wstring> keys;
  keys.reserve(paths.size());
  for (const auto& p : paths) {
    if (!p.empty()) {
      keys.push_back(NormalizePathKey(p));
    }
  }
  if (keys.empty()) {
    return;
  }
  auto matches = [&](const std::wstring& full) {
    if (full.empty()) {
      return false;
    }
    const std::wstring key = NormalizePathKey(full);
    for (const auto& k : keys) {
      if (_wcsicmp(key.c_str(), k.c_str()) == 0) {
        return true;
      }
    }
    return false;
  };
  // Always clear path slots first — WebView rail may leave the TreeView stale
  // or hidden; early-return on empty doomed used to keep deleted rows visible.
  for (auto& slot : sidebar_paths_) {
    if (!slot.empty() && matches(slot)) {
      slot.clear();
    }
  }
  for (auto it = sidebar_multi_.begin(); it != sidebar_multi_.end();) {
    if (matches(*it)) {
      it = sidebar_multi_.erase(it);
    } else {
      ++it;
    }
  }
  if (!sidebar_anchor_path_.empty() && matches(sidebar_anchor_path_)) {
    sidebar_anchor_path_.clear();
  }
  if (!sidebar_) {
    return;
  }
  std::vector<HTREEITEM> doomed;
  std::function<void(HTREEITEM)> walk = [&](HTREEITEM item) {
    while (item) {
      const HTREEITEM next = TreeView_GetNextSibling(sidebar_, item);
      if (HTREEITEM child = TreeView_GetChild(sidebar_, item)) {
        walk(child);
      }
      TVITEMW ti{};
      ti.mask = TVIF_HANDLE | TVIF_PARAM;
      ti.hItem = item;
      if (TreeView_GetItem(sidebar_, &ti) && ti.lParam > 0) {
        const size_t idx = static_cast<size_t>(ti.lParam) - 1;
        if (idx < sidebar_paths_.size() &&
            (sidebar_paths_[idx].empty() || matches(sidebar_paths_[idx]))) {
          doomed.push_back(item);
        }
      }
      item = next;
    }
  };
  walk(TreeView_GetRoot(sidebar_));
  if (doomed.empty()) {
    return;
  }
  SendMessageW(sidebar_, WM_SETREDRAW, FALSE, 0);
  for (HTREEITEM it : doomed) {
    TreeView_DeleteItem(sidebar_, it);
  }
  SendMessageW(sidebar_, WM_SETREDRAW, TRUE, 0);
  RedrawWindow(sidebar_, nullptr, nullptr,
               RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void NotesWindow::HighlightSidebarPath(const std::wstring& path) {
  if (!sidebar_ || path.empty()) {
    return;
  }
  const std::wstring want = NormalizePathKey(path);
  HTREEITEM found = nullptr;
  std::function<void(HTREEITEM)> walk = [&](HTREEITEM item) {
    while (item && !found) {
      TVITEMW ti{};
      ti.mask = TVIF_HANDLE | TVIF_PARAM | TVIF_CHILDREN;
      ti.hItem = item;
      if (TreeView_GetItem(sidebar_, &ti) && ti.lParam > 0) {
        const size_t idx = static_cast<size_t>(ti.lParam) - 1;
        if (idx < sidebar_paths_.size() &&
            _wcsicmp(NormalizePathKey(sidebar_paths_[idx]).c_str(),
                     want.c_str()) == 0) {
          found = item;
          return;
        }
      }
      HTREEITEM child = TreeView_GetChild(sidebar_, item);
      if (child) {
        walk(child);
      }
      item = TreeView_GetNextSibling(sidebar_, item);
    }
  };
  walk(TreeView_GetRoot(sidebar_));
  if (!found) {
    return;
  }
  // Expand ancestors so the item is visible, then select + ensure visible.
  for (HTREEITEM p = TreeView_GetParent(sidebar_, found); p;
       p = TreeView_GetParent(sidebar_, p)) {
    TreeView_Expand(sidebar_, p, TVE_EXPAND);
  }
  TreeView_SelectItem(sidebar_, found);
  TreeView_EnsureVisible(sidebar_, found);
}

void NotesWindow::RenameSidebarSelected() {
  // Match Python Explorer-style inline F2 (stem only; suffix locked on commit).
  if (!sidebar_) {
    return;
  }
  HTREEITEM sel = TreeView_GetSelection(sidebar_);
  if (!sel || SidebarSelectedPath().empty()) {
    return;
  }
  TreeView_EditLabel(sidebar_, sel);
}

bool NotesWindow::ApplySidebarRename(const std::wstring& path,
                                     const std::wstring& new_stem_raw,
                                     bool quiet) {
  if (path.empty()) {
    return false;
  }
  // Never rename the system hosts file (or any hosts basename) — content lines
  // must not become the filename.
  if (IsHostsPath(path)) {
    if (!quiet) {
      MistAlert(hwnd_, L"重命名", L"系统 hosts 文件不能改名。", MistMsgTone::Warn);
    }
    return false;
  }
  std::wstring new_stem = new_stem_raw;
  // Strip accidental extension / pin star if the user typed them.
  while (!new_stem.empty() &&
         (new_stem.front() == L'*' || new_stem.front() == L'★' ||
          new_stem.front() == L' ')) {
    new_stem.erase(new_stem.begin());
  }
  const size_t slash = path.find_last_of(L"\\/");
  const std::wstring dir =
      slash == std::wstring::npos ? L"." : path.substr(0, slash);
  std::wstring name =
      slash == std::wstring::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of(L'.');
  const std::wstring suffix =
      dot == std::wstring::npos ? L"" : name.substr(dot);
  const std::wstring stem =
      dot == std::wstring::npos ? name : name.substr(0, dot);
  // If the edit control still has the extension, drop it so suffix stays locked.
  if (!suffix.empty() && new_stem.size() > suffix.size() &&
      _wcsicmp(new_stem.c_str() + (new_stem.size() - suffix.size()),
               suffix.c_str()) == 0) {
    new_stem.resize(new_stem.size() - suffix.size());
  }
  // Sanitize like SyncFilenameToTitle (inline rename can paste illegal chars).
  {
    std::wstring clean = SanitizeNoteFileStem(new_stem);
    if (!clean.empty()) {
      new_stem = std::move(clean);
    }
  }
  if (new_stem.empty() || new_stem == stem) {
    return false;
  }
  // Disallow path separators in the stem.
  if (new_stem.find_first_of(L"\\/") != std::wstring::npos) {
    if (!quiet) {
      MistAlert(hwnd_, L"重命名", L"名称不能包含路径分隔符。", MistMsgTone::Warn);
    }
    return false;
  }
  const std::wstring new_path = dir + L"\\" + new_stem + suffix;
  if (GetFileAttributesW(new_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
    if (!quiet) {
      MistAlert(hwnd_, L"重命名", L"该名称已存在。", MistMsgTone::Warn);
    }
    return false;
  }
  if (!TryRenameNoteFile(path, new_path)) {
    if (!quiet) {
      MistAlert(hwnd_, L"重命名", L"无法重命名。", MistMsgTone::Warn);
    }
    return false;
  }
  InvalidateNotesFileCache();
  NotifyShellFileRenamed(path, new_path);
  RetargetNotePath(path, new_path);
  // 若该文件已开启云同步，重命名后立即同步更新云端标题与列表缓存：
  // 严格校验账号归属（NoteCloudLinkUsableForCurrent），且不得在
  // QueueCloudNotePush 之前调 RememberOnlineBody，以免置空 base_hash 绕过冲突检测。
  if (const auto* L = FindNoteCloudLink(cloud_sync_, new_path)) {
    if (L->sync && L->note_id > 0) {
      std::wstring body;
      if (_wcsicmp(NormalizePathKey(path_).c_str(),
                   NormalizePathKey(new_path).c_str()) == 0) {
        if (wysiwyg_) {
          SyncFromWysiwyg();
        }
        body = CurrentPlainText();
      } else {
        std::string raw;
        if (ReadBinaryFile(new_path, &raw)) {
          DecodeTextFileBytes(raw, &body, nullptr);
        }
      }
      if (!body.empty()) {
        if (NoteCloudLinkUsableForCurrent(*L)) {
          for (auto& row : library_online_cache_) {
            if (row.id == L->note_id) {
              row.title = new_stem;
              break;
            }
          }
          QueueCloudNotePush(L->note_id, new_stem, body);
        } else if (!L->account.empty()) {
          QueueCloudNotePush(L->note_id, new_stem, body, L->account);
        }
      }
    }
  }
  if (quiet) {
    // Keep focus in title field while typing (no full tree/tab rebuild).
    RefreshSidebarLabelForPath(new_path);
    RefreshCurrentTabLabel();
    RefreshTitle();
    UpdateStatusBar();
    if (tabs_) {
      InvalidateRect(tabs_, nullptr, FALSE);
    }
    // Filename changed — refresh left rail titles/paths (TreeView is hidden).
    if (library_web_.Host() && IsWindowVisible(library_web_.Host())) {
      PushLibraryRailState(false);
    }
    return true;
  }
  RebuildSidebar();
  RebuildTabControl();
  PersistTabs();
  UpdateStatusBar();
  RefreshTitle();
  return true;
}

void NotesWindow::DeleteSidebarSelected() {
  std::vector<std::wstring> paths = SidebarSelectedPaths();
  if (paths.empty()) {
    return;
  }
  // Dedupe (Ctrl toggle can leave duplicates if paths differ only by slash).
  {
    std::vector<std::wstring> uniq;
    for (const auto& p : paths) {
      bool seen = false;
      for (const auto& u : uniq) {
        if (_wcsicmp(NormalizePathKey(u).c_str(),
                     NormalizePathKey(p).c_str()) == 0) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        uniq.push_back(p);
      }
    }
    paths = std::move(uniq);
  }
  // 账号库 / user-locked notes cannot be recycled from the library rail.
  {
    std::vector<std::wstring> allowed;
    allowed.reserve(paths.size());
    bool blocked_vault = false;
    bool blocked_lock = false;
    for (const auto& p : paths) {
      if (IsVaultAccountsNotePath(p)) {
        blocked_vault = true;
        continue;
      }
      if (PathIsLocked(p)) {
        blocked_lock = true;
        continue;
      }
      allowed.push_back(p);
    }
    if (blocked_vault && allowed.empty()) {
      NotifyAccountsTabLocked();
      return;
    }
    if (blocked_lock && allowed.empty()) {
      NotifyTabDeleteLocked();
      return;
    }
    if (blocked_vault) {
      NotifyAccountsTabLocked();
    } else if (blocked_lock) {
      NotifyTabDeleteLocked();
    }
    paths = std::move(allowed);
  }
  if (paths.empty()) {
    return;
  }
  std::wstring prompt;
  if (paths.size() == 1) {
    prompt = L"删除此文件？将移入回收站。";
  } else {
    prompt = L"删除选中的 " + std::to_wstring(paths.size()) +
             L" 个文件？将移入回收站。";
  }
  if (!MistConfirm(hwnd_, L"删除", prompt.c_str(), MistMsgTone::Danger) ||
      !RecyclePathsQuiet(hwnd_, paths)) {
    return;
  }
  const std::wstring cur_key = NormalizePathKey(path_);
  bool current_gone = false;
  auto erase_path = [](std::vector<std::wstring>* list, const std::wstring& path) {
    const std::wstring key = NormalizePathKey(path);
    for (size_t i = 0; i < list->size(); ++i) {
      if (_wcsicmp(NormalizePathKey((*list)[i]).c_str(), key.c_str()) == 0) {
        list->erase(list->begin() + static_cast<ptrdiff_t>(i));
        return true;
      }
    }
    return false;
  };
  for (const auto& path : paths) {
    const std::wstring key = NormalizePathKey(path);
    if (!cur_key.empty() && _wcsicmp(key.c_str(), cur_key.c_str()) == 0) {
      current_gone = true;
      dirty_ = false;
    }
    erase_path(&pinned_paths_, path);
    erase_path(&locked_paths_, path);
    for (size_t i = 0; i < tab_paths_.size(); ++i) {
      if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(), key.c_str()) == 0) {
        if (i < tab_states_.size()) {
          tab_states_.erase(tab_states_.begin() + static_cast<ptrdiff_t>(i));
        }
        tab_paths_.erase(tab_paths_.begin() + static_cast<ptrdiff_t>(i));
        if (tab_index_ >= static_cast<int>(i) && tab_index_ > 0) {
          --tab_index_;
        }
        break;
      }
    }
  }
  bool need_switch = current_gone;
  const bool seeded_blank = tab_paths_.empty();
  if (seeded_blank) {
    if (!SeedBlankDraftTab()) {
      return;  // nothing valid to switch to; the alert already explained why
    }
    need_switch = true;
  } else if (tab_index_ >= static_cast<int>(tab_paths_.size())) {
    tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
    need_switch = true;
  }
  SidebarClearMultiSelect();
  if (seeded_blank) {
    ActivateSeededBlankDraft(paths.size() == 1 ? paths.front() : L"");
    if (paths.size() > 1) {
      // Multi-delete emptied tabs: drop remaining recycled rows then upsert.
      SidebarRemovePaths(paths);
      SidebarUpsertFile(path_);
    }
    // Rescan disk so WebView rail does not keep cleared "" ghost rows.
    if (sidebar_visible_) {
      RebuildSidebar();
    }
  } else if (need_switch) {
    SidebarRemovePaths(paths);
    // rebuild_tree: library WebView reads sidebar_paths_ — must rescan disk.
    SyncTabsAndSidebar(true, sidebar_visible_);
  } else {
    SidebarRemovePaths(paths);
    tab_chips_dirty_ = true;
    RebuildTabControl();
    if (sidebar_visible_) {
      RebuildSidebar();
    } else if (!path_.empty()) {
      HighlightSidebarPath(path_);
    }
    SchedulePersistTabs();
  }
}

void NotesWindow::HandleSidebarContextMenu(const POINT& pt) {
  if (!sidebar_) {
    return;
  }
  TVHITTESTINFO ht{};
  ht.pt = pt;
  ScreenToClient(sidebar_, &ht.pt);
  HTREEITEM hit = TreeView_HitTest(sidebar_, &ht);
  if (hit) {
    const std::wstring hit_path = SidebarPathFromItem(hit);
    // Right-click outside the multi-set replaces selection (Explorer-like).
    if (!hit_path.empty() && !SidebarPathInMulti(hit_path)) {
      sidebar_multi_.clear();
      sidebar_multi_.push_back(hit_path);
      sidebar_anchor_path_ = hit_path;
    }
    TreeView_SelectItem(sidebar_, hit);
    InvalidateRect(sidebar_, nullptr, FALSE);
  }
  const auto paths = SidebarSelectedPaths();
  const std::wstring path = paths.empty() ? L"" : paths.front();
  const bool is_file = !path.empty();
  const bool multi = paths.size() > 1;

  // Keep pin / rename / delete / reveal only — open / new / copy path / refresh
  // duplicate the sidebar + toolbar (Typora / VS Code file-tree menus).
  const bool vault_locked =
      is_file && !multi && IsVaultAccountsNotePath(path);
  bool any_deletable = false;
  for (const auto& p : paths) {
    if (!PathIsLocked(p)) {
      any_deletable = true;
      break;
    }
  }
  HMENU m = CreatePopupMenu();
  if (is_file && !multi && !vault_locked) {
    AppendMenuW(m, MF_STRING, kSidePin,
                PathIsPinned(path) ? L"取消置顶" : L"置顶");
    AppendMenuW(m, MF_STRING, kTabLock,
                PathIsLocked(path) ? L"解锁" : L"锁定");
  }
  AppendMenuW(m, MF_STRING | (is_file && !multi && !vault_locked ? MF_ENABLED
                                                                : MF_GRAYED),
              kSideRename, L"重命名\tF2");
  if (is_file && !multi) {
    HMENU exp = CreatePopupMenu();
    AppendMenuW(exp, MF_STRING, kSideExportWord, L"Word 文档 (*.docx)…");
    AppendMenuW(exp, MF_STRING, kSideExportPdf, L"PDF 文档 (*.pdf)…");
    AppendMenuW(exp, MF_STRING, kSideExportHtml, L"HTML 网页 (*.html)…");
    AppendMenuW(exp, MF_STRING, kSideExportMd, L"Markdown (含图片) (*.md)…");
    AppendMenuW(exp, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(exp, MF_STRING, kSideExport, L"更多导出选项…");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(exp), L"导出");
  }
  // 锁定/账号库不出现「删除」；多选里若还有可删项则保留入口。
  if (is_file && any_deletable) {
    std::wstring del_label = L"删除\tDelete";
    if (multi) {
      del_label = L"删除 " + std::to_wstring(paths.size()) + L" 项\tDelete";
    }
    AppendMenuW(m, MF_STRING, kSideDelete, del_label.c_str());
  }
  AppendMenuW(m, MF_STRING | (is_file && !multi ? MF_ENABLED : MF_GRAYED),
              kSideReveal, L"在资源管理器中显示");
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0,
                                 hwnd_, nullptr);
  DestroyMenu(m);

  if (cmd == kSidePin) {
    TogglePinPath(path);
  } else if (cmd == kTabLock) {
    ToggleLockPath(path);
  } else if (cmd == kSideRename) {
    RenameSidebarSelected();
  } else if (cmd == kSideExportWord) {
    ExportWord(path);
  } else if (cmd == kSideExportPdf) {
    ExportPdf(path);
  } else if (cmd == kSideExportHtml) {
    ExportHtml(path);
  } else if (cmd == kSideExportMd) {
    ExportMarkdown(path);
  } else if (cmd == kSideExport) {
    ExportNoteWithAssets(path);
  } else if (cmd == kSideDelete) {
    DeleteSidebarSelected();
  } else if (cmd == kSideReveal) {
    RevealPathInExplorer(path);
  }
}

LRESULT CALLBACK NotesWindow::SidebarProc(HWND hwnd, UINT msg, WPARAM wparam,
                                          LPARAM lparam) {
  auto* self = reinterpret_cast<NotesWindow*>(
      GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
  if (self && msg == WM_DROPFILES) {
    return SendMessageW(self->hwnd_, WM_DROPFILES, wparam, lparam);
  }
  if (self && msg == WM_LBUTTONDOWN) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    if (ctrl || shift) {
      TVHITTESTINFO ht{};
      ht.pt.x = GET_X_LPARAM(lparam);
      ht.pt.y = GET_Y_LPARAM(lparam);
      HTREEITEM hit = TreeView_HitTest(hwnd, &ht);
      if (hit && (ht.flags & (TVHT_ONITEM | TVHT_ONITEMLABEL |
                              TVHT_ONITEMICON | TVHT_ONITEMSTATEICON |
                              TVHT_ONITEMINDENT | TVHT_ONITEMBUTTON))) {
        // Still expand/collapse on the +/- glyph without multi-select churn.
        if (ht.flags & TVHT_ONITEMBUTTON) {
          /* fall through to default */
        } else {
          self->SidebarApplyClickSelect(hit, ctrl, shift);
          SetFocus(hwnd);
          return 0;
        }
      }
    } else {
      TVHITTESTINFO ht{};
      ht.pt.x = GET_X_LPARAM(lparam);
      ht.pt.y = GET_Y_LPARAM(lparam);
      HTREEITEM hit = TreeView_HitTest(hwnd, &ht);
      if (hit && !(ht.flags & TVHT_ONITEMBUTTON)) {
        self->SidebarApplyClickSelect(hit, false, false);
        // Single-click file → switch/open tab (Notepad++ / Typora file tree).
        // Folders keep expand/collapse via default proc; multi-select skips open.
        const std::wstring path = self->SidebarPathFromItem(hit);
        if (!path.empty()) {
          self->OpenOrActivatePath(path);
        }
      } else if (!hit) {
        self->SidebarClearMultiSelect();
      }
    }
  }
  if (self && msg == WM_KEYDOWN) {
    if (wparam == VK_F2) {
      self->RenameSidebarSelected();
      return 0;
    }
    if (wparam == VK_DELETE) {
      self->DeleteSidebarSelected();
      return 0;
    }
    if (wparam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
      // Ctrl+A — select all files under the library root.
      self->sidebar_multi_.clear();
      for (const auto& p : self->sidebar_paths_) {
        self->sidebar_multi_.push_back(p);
      }
      if (!self->sidebar_multi_.empty()) {
        self->sidebar_anchor_path_ = self->sidebar_multi_.front();
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
  }
  if (self && self->sidebar_proc_) {
    return CallWindowProcW(self->sidebar_proc_, hwnd, msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK NotesWindow::StatusProc(HWND hwnd, UINT msg, WPARAM wparam,
                                         LPARAM lparam) {
  auto* self = reinterpret_cast<NotesWindow*>(
      GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
  if (msg == WM_ERASEBKGND) {
    return 1;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const COLORREF bg =
        self ? (self->toast_ ? RGB(255, 248, 220) : self->content_bg_)
             : RGB(255, 255, 255);
    const COLORREF fg = self ? self->muted_color_ : RGB(92, 113, 133);
    const COLORREF edge = self ? self->border_color_ : RGB(220, 227, 233);
    HBRUSH brush = CreateSolidBrush(bg);
    FillRect(hdc, &rc, brush);
    DeleteObject(brush);
    HPEN pen = CreatePen(PS_SOLID, 1, edge);
    HPEN old_pen = static_cast<HPEN>(SelectObject(hdc, pen));
    MoveToEx(hdc, 0, 0, nullptr);
    LineTo(hdc, rc.right, 0);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
    wchar_t text[512] = {};
    GetWindowTextW(hwnd, text, 512);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, fg);
    HFONT old = nullptr;
    if (self && self->ui_font_) {
      old = static_cast<HFONT>(SelectObject(hdc, self->ui_font_));
    }
    RECT tr = rc;
    InflateRect(&tr, -12, 0);
    DrawTextW(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                                       DT_END_ELLIPSIS | DT_NOPREFIX);
    if (old) {
      SelectObject(hdc, old);
    }
    EndPaint(hwnd, &ps);
    return 0;
  }
  if (msg == WM_SETTEXT) {
    LRESULT r = self && self->status_proc_
                    ? CallWindowProcW(self->status_proc_, hwnd, msg, wparam,
                                      lparam)
                    : DefWindowProcW(hwnd, msg, wparam, lparam);
    InvalidateRect(hwnd, nullptr, FALSE);
    return r;
  }
  if (self && msg == WM_LBUTTONDBLCLK) {
    self->PromptGotoLine();
    return 0;
  }
  if (self && (msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU)) {
    if (!self->path_.empty()) {
      self->CopyPathToClipboard(self->path_);
    }
    return 0;
  }
  if (self && self->status_proc_) {
    return CallWindowProcW(self->status_proc_, hwnd, msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK NotesWindow::TabsProc(HWND hwnd, UINT msg, WPARAM wparam,
                                       LPARAM lparam) {
  auto* self = reinterpret_cast<NotesWindow*>(
      GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  switch (msg) {
    case WM_DROPFILES:
      return SendMessageW(self->hwnd_, WM_DROPFILES, wparam, lparam);
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      self->PaintTabBar(hdc);
      if (GetFocus() == hwnd) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        InflateRect(&rc, -2, -2);
        DrawFocusRect(hdc, &rc);
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case WM_GETDLGCODE: {
      // 放行 Tab 维持对话框切焦，截留方向键/Home/End/回车给标签栏键盘导航
      if (wparam == VK_TAB) {
        return 0;
      }
      if (wparam == VK_LEFT || wparam == VK_RIGHT || wparam == VK_HOME ||
          wparam == VK_END || wparam == VK_RETURN) {
        return DLGC_WANTARROWS | DLGC_WANTALLKEYS;
      }
      return DLGC_WANTARROWS;
    }
    case WM_KEYDOWN: {
      // Tab bar keyboard path (AUDIT5 A4): Left/Right/Home/End switch
      // tabs (Ctrl+Tab already existed), Enter drops into the editor.
      const int n = static_cast<int>(self->tab_paths_.size());
      if (n == 0) {
        return 0;
      }
      int next = self->tab_index_;
      if (wparam == VK_LEFT) {
        next = (self->tab_index_ + n - 1) % n;
      } else if (wparam == VK_RIGHT) {
        next = (self->tab_index_ + 1) % n;
      } else if (wparam == VK_HOME) {
        next = 0;
      } else if (wparam == VK_END) {
        next = n - 1;
      } else if (wparam == VK_RETURN) {
        self->FocusActiveEditor(true);
        return 0;
      } else {
        break;
      }
      if (next != self->tab_index_) {
        self->SwitchToTab(next, true);
        SetFocus(hwnd);  // SwitchToTab focuses the editor; stay on tabs
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_SIZE:
      self->RelayoutTabChips();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case WM_LBUTTONDOWN: {
      self->DismissLibraryMenu();
      self->RelayoutTabChips();
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      int zone = 0;
      const int hit = self->HitTestTabBar(pt, &zone);
      if (zone == 3) {
        POINT sp{self->tab_new_btn_rect_.left, self->tab_new_btn_rect_.bottom + 2};
        ClientToScreen(hwnd, &sp);
        self->ShowNewNoteMenu(sp);
        return 0;
      }
      if (zone == 4 || zone == 5) {
        self->tab_scroll_x_ += (zone == 4 ? -160 : 160);
        if (self->tab_scroll_x_ < 0) self->tab_scroll_x_ = 0;
        self->RelayoutTabChips();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (zone == 6) {
        self->ShowAllTabsMenu();
        return 0;
      }
      if (zone == 7) {
        self->ToggleSidebar();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (zone == 8) {
        if (self->PathLooksMarkdown() && self->wysiwyg_) {
          self->SetMarkdownSourceView(!self->web_.IsSourceMode());
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (zone == 9) {
        self->ToggleOutline();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (hit >= 0) {
        if (zone == 2) {
          const std::wstring& tp =
              self->tab_paths_[static_cast<size_t>(hit)];
          if (self->PathIsLocked(tp)) {
            // Lock glyph: unlock (账号库 refuses inside ToggleLockPath).
            self->ToggleLockPath(tp);
          } else {
            self->CloseTabAt(hit);
          }
          self->tab_drag_from_ = -1;
          self->tab_dragging_ = false;
          return 0;
        }
        if (zone == 1) {
          self->TogglePinPath(self->tab_paths_[static_cast<size_t>(hit)]);
          self->tab_drag_from_ = -1;
          self->tab_dragging_ = false;
          return 0;
        }
        if (hit != self->tab_index_) {
          self->SwitchToTab(hit, true);
        } else {
          self->FocusActiveEditor(true);
        }
      }
      self->tab_drag_from_ = hit;
      self->tab_dragging_ = false;
      self->tab_drag_origin_ = pt;
      return 0;
    }
    case WM_MOUSEWHEEL: {
      const short delta = GET_WHEEL_DELTA_WPARAM(wparam);
      self->tab_scroll_x_ += (delta > 0 ? -120 : 120);
      if (self->tab_scroll_x_ < 0) self->tab_scroll_x_ = 0;
      self->RelayoutTabChips();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (self->sidebar_drag_item_ && (wparam & MK_LBUTTON)) {
        // Screen coords (we hold capture): hit-test the tree under the cursor.
        POINT sp = pt;
        ClientToScreen(hwnd, &sp);
        POINT cp = sp;
        ScreenToClient(self->sidebar_, &cp);
        TVHITTESTINFO ht{};
        ht.pt = cp;
        TreeView_HitTest(self->sidebar_, &ht);
        if (ht.hItem && (ht.flags & TVHT_ONITEM) &&
            ht.hItem != self->sidebar_drag_item_) {
          RECT ir{};
          TreeView_GetItemRect(self->sidebar_, ht.hItem, &ir, TRUE);
          const bool after = cp.y > (ir.top + ir.bottom) / 2;
          self->MoveSidebarItem(self->sidebar_drag_item_, ht.hItem, after);
        }
        return 0;
      }
      if ((wparam & MK_LBUTTON) && self->tab_drag_from_ >= 0) {
        const int dx = pt.x - self->tab_drag_origin_.x;
        const int dy = pt.y - self->tab_drag_origin_.y;
        if (!self->tab_dragging_ && dx * dx + dy * dy >= 36) {
          self->tab_dragging_ = true;
          SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
        }
        if (self->tab_dragging_) {
          const int to = self->TabIndexFromPoint(pt);
          if (to >= 0 && to != self->tab_drag_from_) {
            self->ReorderTab(self->tab_drag_from_, to);
            self->tab_drag_from_ = to;
            self->tab_drag_origin_ = pt;
          }
        }
        return 0;
      }
      TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
      TrackMouseEvent(&tme);
      int zone = 0;
      const int hit = self->HitTestTabBar(pt, &zone);
      const int hover_idx = (zone == 3) ? -2 : hit;
      if (hover_idx != self->tab_hover_index_ ||
          zone != self->tab_hover_zone_) {
        self->tab_hover_index_ = hover_idx;
        self->tab_hover_zone_ = zone;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT) {
        // Set once here — doing HAND/ARROW in WM_MOUSEMOVE shifts the hotspot
        // and can bounce hit-test zones forever (tab flicker).
        const bool hand = self->tab_hover_zone_ == 1 ||
                          self->tab_hover_zone_ == 2 ||
                          self->tab_hover_index_ == -2;
        SetCursor(LoadCursor(nullptr, hand ? IDC_HAND : IDC_ARROW));
        return TRUE;
      }
      break;
    case WM_MOUSELEAVE:
      if (self->tab_hover_index_ != -1 || self->tab_hover_zone_ != 0) {
        self->tab_hover_index_ = -1;
        self->tab_hover_zone_ = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONUP:
      if (self->sidebar_drag_item_) {
        self->EndSidebarDrag();
      }
      self->tab_drag_from_ = -1;
      self->tab_dragging_ = false;
      return 0;
    case WM_CAPTURECHANGED:
      // Capture lost mid-drag (Alt+Tab, focus steal) — never leave the tree
      // stuck in drag state.
      if (self->sidebar_drag_item_) {
        self->EndSidebarDrag();
      }
      break;
    case WM_MBUTTONUP: {
      self->RelayoutTabChips();
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const int idx = self->TabIndexFromPoint(pt);
      if (idx >= 0) {
        self->CloseTabAt(idx);
      }
      return 0;
    }
    case WM_LBUTTONDBLCLK: {
      self->RelayoutTabChips();
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      int zone = 0;
      int hit = self->HitTestTabBar(pt, &zone);
      if (zone == 3) {
        POINT sp{self->tab_new_btn_rect_.left, self->tab_new_btn_rect_.bottom + 2};
        ClientToScreen(hwnd, &sp);
        self->ShowNewNoteMenu(sp);
        return 0;
      }
      // Empty bar: new tab. Chip body: rename (× / middle-click still close).
      // Pin/close hit plates: ignore dblclk (single-click already handles them).
      if (hit < 0) {
        self->NewTab();
      } else if (zone == 0) {
        self->RenameTabAt(hit);
      }
      return 0;
    }
    case WM_RBUTTONUP:
    case WM_CONTEXTMENU: {
      POINT pt{};
      if (msg == WM_CONTEXTMENU) {
        pt.x = GET_X_LPARAM(lparam);
        pt.y = GET_Y_LPARAM(lparam);
        if (pt.x == -1 && pt.y == -1) {
          GetCursorPos(&pt);
        }
      } else {
        pt.x = GET_X_LPARAM(lparam);
        pt.y = GET_Y_LPARAM(lparam);
        ClientToScreen(hwnd, &pt);
      }
      POINT client = pt;
      ScreenToClient(hwnd, &client);
      self->RelayoutTabChips();
      const int idx = self->TabIndexFromPoint(client);
      if (idx >= 0) {
        self->HandleTabContextMenu(idx, pt);
      }
      return 0;
    }
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK NotesWindow::TitleEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                            LPARAM lparam) {
  auto* self = reinterpret_cast<NotesWindow*>(
      GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
  if (self && (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
               msg == WM_SETFOCUS)) {
    self->DismissLibraryMenu();
  }
  if (self && msg == WM_KEYDOWN &&
      (wparam == VK_RETURN || wparam == VK_DOWN)) {
    // Typora: Enter / Down from title → body.
    if (self->wysiwyg_ && self->web_.ContentReady() && self->web_.Host()) {
      SetFocus(self->web_.Host());
      self->web_.EvalScript(
          L"try{if(window.__desknoteFocusEditor)window.__desknoteFocusEditor();"
          L"else{var e=document.querySelector('.ProseMirror');"
          L"if(e)e.focus()}}catch(ex){}");
    } else if (self->edit_) {
      SetFocus(self->edit_);
    }
    return 0;
  }
  // Cue banner is flaky under WebView2 sibling paint — draw placeholder ourselves.
  if (self && msg == WM_PAINT) {
    const LRESULT r =
        self->title_edit_proc_
            ? CallWindowProcW(self->title_edit_proc_, hwnd, msg, wparam, lparam)
            : DefWindowProcW(hwnd, msg, wparam, lparam);
    if (GetWindowTextLengthW(hwnd) == 0 && GetFocus() != hwnd) {
      HDC hdc = GetDC(hwnd);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, self->muted_color_);
      HFONT old = nullptr;
      if (self->title_font_) {
        old = static_cast<HFONT>(SelectObject(hdc, self->title_font_));
      }
      DrawTextW(hdc, L"标题", -1, &rc,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
      if (old) {
        SelectObject(hdc, old);
      }
      // Bottom rule so the strip reads as chrome even when empty.
      HPEN pen = CreatePen(PS_SOLID, 1, self->border_color_);
      HPEN old_pen = static_cast<HPEN>(SelectObject(hdc, pen));
      MoveToEx(hdc, 0, rc.bottom - 1, nullptr);
      LineTo(hdc, rc.right, rc.bottom - 1);
      SelectObject(hdc, old_pen);
      DeleteObject(pen);
      ReleaseDC(hwnd, hdc);
    }
    return r;
  }
  if (self && self->title_edit_proc_) {
    return CallWindowProcW(self->title_edit_proc_, hwnd, msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK NotesWindow::EditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                        LPARAM lparam) {
  auto* self = reinterpret_cast<NotesWindow*>(
      GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA));
  if (self && (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
               msg == WM_SETFOCUS)) {
    self->DismissLibraryMenu();
  }
  if (self && msg == WM_DROPFILES) {
    return SendMessageW(self->hwnd_, WM_DROPFILES, wparam, lparam);
  }
  if (self && msg == WM_MOUSEWHEEL &&
      (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
    const short delta = GET_WHEEL_DELTA_WPARAM(wparam);
    if (delta > 0) {
      self->SetFontSize(self->font_pt_ + 1);
    } else if (delta < 0 && self->font_pt_ > 8) {
      self->SetFontSize(self->font_pt_ - 1);
    }
    return 0;
  }
  if (self && msg == WM_PASTE && self->SmartPaste()) {
    return 0;
  }
  if (self && (msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU)) {
    POINT pt{};
    if (msg == WM_CONTEXTMENU) {
      pt.x = GET_X_LPARAM(lparam);
      pt.y = GET_Y_LPARAM(lparam);
      if (pt.x == -1 && pt.y == -1) {
        GetCursorPos(&pt);
      }
    } else {
      pt.x = GET_X_LPARAM(lparam);
      pt.y = GET_Y_LPARAM(lparam);
      ClientToScreen(hwnd, &pt);
    }
    self->HandleEditContextMenu(pt);
    return 0;
  }
  if (self && msg == WM_KEYDOWN) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    // Shift+Enter: soft break at caret (Typora) — newline without list continue.
    if (wparam == VK_RETURN && shift && !ctrl) {
      self->InsertSoftLineBreak();
      return 0;
    }
    if (wparam == VK_RETURN && !ctrl && !shift &&
        self->TryContinueMarkdownList()) {
      return 0;
    }
    if (wparam == VK_F1) {
      self->ShowHelp();
      return 0;
    }
    if (wparam == VK_F11) {
      self->ToggleFocus();
      return 0;
    }
    if (wparam == VK_F5) {
      self->ReloadFromDisk();
      return 0;
    }
    if (wparam == VK_F3) {
      self->FindAgain(!shift);
      return 0;
    }
    if (wparam == VK_F2) {
      if (ctrl) {
        self->ToggleBookmarkAtCaret();
      } else {
        self->GotoBookmark(!shift);
      }
      return 0;
    }
    if (ctrl && !shift && (wparam == 'D' || wparam == 'd')) {
      self->DuplicateCurrentLine();
      return 0;
    }
    if (ctrl && shift && wparam == VK_UP) {
      self->MoveCurrentLine(-1);
      return 0;
    }
    if (ctrl && shift && wparam == VK_DOWN) {
      self->MoveCurrentLine(1);
      return 0;
    }
    if (ctrl && !shift && (wparam == 'G' || wparam == 'g')) {
      self->PromptGotoLine();
      return 0;
    }
    if (ctrl && !shift &&
        (wparam == VK_OEM_PLUS || wparam == VK_ADD || wparam == '=')) {
      self->SetFontSize(self->font_pt_ + 1);
      return 0;
    }
    if (ctrl && !shift &&
        (wparam == VK_OEM_MINUS || wparam == VK_SUBTRACT)) {
      self->SetFontSize(self->font_pt_ - 1);
      return 0;
    }
    if (ctrl && !shift && (wparam == 'F' || wparam == 'f')) {
      self->ShowFind(false);
      return 0;
    }
    if (ctrl && !shift && (wparam == 'H' || wparam == 'h')) {
      self->ShowFind(true);
      return 0;
    }
    if (ctrl && (wparam == 'T' || wparam == 't')) {
      self->NewTab();
      return 0;
    }
    if (ctrl && (wparam == 'W' || wparam == 'w')) {
      self->CloseTab();
      return 0;
    }
    if (ctrl && !shift && (wparam == 'B' || wparam == 'b')) {
      self->ApplyBold();
      return 0;
    }
    if (ctrl && !shift && (wparam == 'I' || wparam == 'i')) {
      self->ApplyItalic();
      return 0;
    }
    if (ctrl && !shift && (wparam == 'U' || wparam == 'u')) {
      self->ApplyUnderline();
      return 0;
    }
    if (ctrl && !shift && (wparam == 'K' || wparam == 'k')) {
      self->InsertMdLink();
      return 0;
    }
    if (ctrl && shift && (wparam == 'E' || wparam == 'e')) {
      self->ToggleSidebar();
      return 0;
    }
    if (ctrl && !shift && (wparam == 'E' || wparam == 'e')) {
      if (self->PathLooksMarkdown() && self->wysiwyg_ && !self->toast_) {
        self->SetMarkdownSourceView(!self->web_.IsSourceMode());
      } else {
        self->ShowEditMode();
      }
      return 0;
    }
    if (ctrl && shift && (wparam == 'F' || wparam == 'f')) {
      self->SearchLibrary();
      return 0;
    }
    if (ctrl && (wparam == 'N' || wparam == 'n')) {
      self->NewTab();
      return 0;
    }
    if (ctrl && (wparam == 'O' || wparam == 'o')) {
      self->OpenFileDialog();
      return 0;
    }
    if (ctrl && (wparam == 'S' || wparam == 's')) {
      if (shift) {
        self->SaveAs();
      } else {
        self->SaveAsync(true);
      }
      return 0;
    }
  }
  LRESULT result = 0;
  if (self && self->edit_proc_) {
    result = CallWindowProcW(self->edit_proc_, hwnd, msg, wparam, lparam);
  } else {
    result = DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (self && self->typewriter_ &&
      (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP)) {
    self->CenterCaret();
  }
  return result;
}

LRESULT CALLBACK NotesWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                      LPARAM lparam) {
  NotesWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<NotesWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
    if (const UINT shared_msg = VaultHttpSharedSessionMessage()) {
      ChangeWindowMessageFilterEx(hwnd, shared_msg, MSGFLT_ALLOW, nullptr);
    }
  } else {
    self =
        reinterpret_cast<NotesWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT NotesWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  // 登出/换号统一关闭全部旧账号 online:// 标签页（含后台标签页），
  // 防止私密正文滞留屏幕或换号后自动保存串号上传。跨进程广播与
  // 本地退出共用同一逻辑；关前先救援当前页 dirty 正文（B-P1-8），
  // 再清 dirty 使关闭不触发保存。
  auto close_online_tabs = [this](const std::wstring& old_account) {
    RescueDirtyOnlineTab(old_account);
    for (int i = static_cast<int>(tab_paths_.size()) - 1; i >= 0; --i) {
      if (IsOnlineNotePath(tab_paths_[static_cast<size_t>(i)])) {
        if (i == tab_index_) {
          dirty_ = false;
          dirty_since_ = 0;
        }
        CloseTabOnlyAt(i);
      }
    }
    if (IsOnlineNotePath(path_)) {
      dirty_ = false;
      dirty_since_ = 0;
      CloseTabOnly();
    }
  };
  const UINT shared_session_msg = VaultHttpSharedSessionMessage();
  if (shared_session_msg != 0 && msg == shared_session_msg) {
    if (static_cast<DWORD>(wparam) != GetCurrentProcessId()) {
      // 广播伪造缓解①（F2-14）：会话文件指纹与上次已处理广播相同
      // = 文件未变，重复/伪造广播直接 no-op；状态一律以文件现值
      // 为准，不信任广播的种类字段。
      const uint64_t fingerprint = VaultHttpSessionFileFingerprint();
      if (last_session_fingerprint_init_ &&
          fingerprint == last_session_fingerprint_) {
        return 0;
      }
      last_session_fingerprint_init_ = true;
      last_session_fingerprint_ = fingerprint;
      VaultHttpInvalidateSessionCache();
      // 以本地已知状态判真跃迁，重复广播（已登出时再收到登出）
      // 不重复清队列/关页签。
      const bool now_logged_in = VaultHttpLoggedIn();
      const std::wstring now_login =
          now_logged_in ? VaultHttpSessionLogin() : std::wstring();
      const bool was_logged_in = last_session_init_ && last_session_logged_in_;
      const std::wstring prev_account =
          was_logged_in ? NoteCloudNormalizeAccount(last_session_login_)
                        : std::wstring();
      const std::wstring now_account =
          now_logged_in ? NoteCloudNormalizeAccount(now_login)
                        : std::wstring();
      // 账号比较规范化（大小写不敏感）：A→a 不是换号。
      const bool account_changed =
          (was_logged_in != now_logged_in) ||
          (was_logged_in && now_logged_in && prev_account != now_account);
      // 非身份变更（主密钥落盘/key_check 回写/token 轮换等，B-P1-1）：
      // 轻量刷新 UI（账号条/文件菜单/状态栏/侧栏账号），绝不关
      // 页签、清隔离队列、清主密钥（F2-5）。但种类字段不可信：
      // 文件现值显示账号已变时按身份变更处理，不被 metadata 短路。
      if (lparam == kVaultSessionChangeMetadata && !account_changed) {
        last_session_init_ = true;
        last_session_logged_in_ = now_logged_in;
        last_session_login_ = now_login;
        RefreshAccountChrome();
        if (sidebar_account_) {
          InvalidateRect(sidebar_account_, nullptr, TRUE);
        }
        if (sidebar_visible_) {
          ScheduleLibraryRailPush();
        }
        UpdateStatusBar();
        return 0;
      }
      last_session_init_ = true;
      last_session_logged_in_ = now_logged_in;
      last_session_login_ = now_login;
      if (account_changed) {
        ++session_epoch_;  // 在途列表/同步结果作废（B-P1-2）
      }
      // 同账号重登录（新 token/可能新密码）也要清内存主密钥；
      // 元数据广播已在上面短路，不会走到这里。
      VaultHttpClearMasterKey();
      if (account_changed && was_logged_in) {
        // 旧账号刚删除云笔记的正文不跨登出/换号保留。
        last_deleted_cloud_ = DeletedCloudNote{};
        close_online_tabs(prev_account);
        ShowToast(now_logged_in
                      ? TrFmt("toast_account_switched", now_login)
                      : Tr("toast_account_signed_out_elsewhere"));
      }
      if (now_logged_in) {
        if (account_changed) {
          library_online_cache_.clear();
          online_body_cache_.clear();
          pending_online_load_ids_.clear();
          online_load_failed_ids_.clear();
          library_list_loaded_once_ = false;
          library_online_stale_ = true;
          if (sidebar_account_) {
            InvalidateRect(sidebar_account_, nullptr, TRUE);
          }
          PushLibraryRailState(true);
        }
        EnsureCloudPushWorker();
        NoteCloudNotifyPushWorker();
        // 别处登录同样恢复启动时延期的 online:// 页签（仅同账号）。
        RestoreDeferredOnlineTabs();
      } else if (account_changed) {
        // 只有已登录→未登录真跃迁才清磁盘缓存（B-P1-1）；
        // 401 会话过期广播保留按账号隔离的待推送队列，仅手动退出清空。
        if (lparam != kVaultSessionChangeExpired) {
          NoteCloudPushClearAll();
        }
        ClearAllOnlineDiskCache();
        library_online_cache_.clear();
        online_body_cache_.clear();
        pending_online_load_ids_.clear();
        online_load_failed_ids_.clear();
        library_online_stale_ = true;
        library_list_loaded_once_ = false;
        if (sidebar_account_) {
          InvalidateRect(sidebar_account_, nullptr, TRUE);
        }
        PushLibraryRailState(false);
      }
      // 跨进程登录/登出/换号统一收口文件菜单/↻/云标/状态栏。
      RefreshAccountChrome();
    }
    return 0;
  }
  switch (msg) {
    case WM_DRAWITEM: {
      const auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lparam);
      if (!dis || dis->CtlType != ODT_BUTTON) {
        break;
      }
      const UINT id = dis->CtlID;
      const bool is_new = id == static_cast<UINT>(kSidebarNewId);
      const bool is_ref = id == static_cast<UINT>(kSidebarRefreshId);
      const bool is_mode = id == static_cast<UINT>(kModeStripId);
      const bool is_outline = id == static_cast<UINT>(kOutlineStripId);
      const bool is_account = id == static_cast<UINT>(kSidebarAccountId);
      if (!is_new && !is_ref && !is_mode && !is_outline && !is_account) {
        break;
      }
      // --- Account strip (bottom of sidebar) --------------------------------
      if (is_account) {
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        const bool logged_in = VaultHttpLoggedIn();
        HBRUSH back = CreateSolidBrush(rail_bg_);
        FillRect(hdc, &rc, back);
        DeleteObject(back);
        // top divider line
        HPEN pen = CreatePen(PS_SOLID, 1, border_color_);
        HPEN old_pen = static_cast<HPEN>(SelectObject(hdc, pen));
        MoveToEx(hdc, rc.left, rc.top, nullptr);
        LineTo(hdc, rc.right, rc.top);
        SelectObject(hdc, old_pen);
        DeleteObject(pen);
        SetBkMode(hdc, TRANSPARENT);
        if (ui_font_) SelectObject(hdc, ui_font_);
        // 三态统一文案；过长由 DT_END_ELLIPSIS 截断，全文见 tooltip。
        const bool unlocked = logged_in && VaultHttpHasMasterKey();
        const std::wstring label =
            (logged_in ? L"● " : L"○ ") + AccountStatusLabel();
        SetTextColor(hdc, unlocked ? RGB(79, 126, 196)
                                   : (logged_in ? RGB(176, 116, 32)
                                                : muted_color_));
        RECT text_rc = rc;
        text_rc.left += 14;
        DrawTextW(hdc, label.c_str(), -1, &text_rc,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX |
                      DT_END_ELLIPSIS);
        if (dis->itemState & ODS_FOCUS) {
          RECT fr = rc;
          InflateRect(&fr, -2, -2);
          DrawFocusRect(hdc, &fr);
        }
        return TRUE;
      }
      HDC hdc = dis->hDC;
      RECT rc = dis->rcItem;
      const bool press = (dis->itemState & ODS_SELECTED) != 0;
      POINT cur{};
      GetCursorPos(&cur);
      RECT wr{};
      GetWindowRect(dis->hwndItem, &wr);
      const bool hot = !press && PtInRect(&wr, cur);
      const bool strip = is_outline;
      const bool chip = is_mode || is_new || is_ref;
      // Outline rail on white stage; mode chip on tab chrome; sidebar on rail.
      const COLORREF plate =
          strip ? content_bg_ : (is_mode ? content_bg_ : rail_bg_);
      HBRUSH back = CreateSolidBrush(plate);
      FillRect(hdc, &rc, back);
      DeleteObject(back);
      Gdiplus::Graphics g(hdc);
      g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      const float pad = strip ? 3.f : 1.f;
      const float x = static_cast<float>(rc.left) + pad;
      const float y = static_cast<float>(rc.top) + pad;
      const float w = static_cast<float>(rc.right - rc.left) - pad * 2.f;
      const float h = static_cast<float>(rc.bottom - rc.top) - pad * 2.f;
      Gdiplus::GraphicsPath path;
      GpAddRoundRect(&path, x, y, w, h, strip ? 8.f : 6.f);
      BYTE br = 255, bg_g = 255, bb = 255;
      if (press) {
        br = 220;
        bg_g = 227;
        bb = 233;
      } else if (hot) {
        br = 237;
        bg_g = 241;
        bb = 244;
      } else if (strip || is_mode) {
        br = 248;
        bg_g = 250;
        bb = 251;
      }
      Gdiplus::SolidBrush bg(Gdiplus::Color(255, br, bg_g, bb));
      g.FillPath(&bg, &path);
      Gdiplus::Pen ring(Gdiplus::Color(255, 217, 225, 232), 1.f);
      g.DrawPath(&ring, &path);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, press || hot ? text_color_ : muted_color_);
      if (ui_font_) {
        SelectObject(hdc, ui_font_);
      }
      wchar_t label[32] = {};
      if (is_new) {
        wcscpy_s(label, L"+");
      } else if (is_ref) {
        wcscpy_s(label, L"↻");
      } else {
        GetWindowTextW(dis->hwndItem, label, 32);
      }
      const UINT dt = chip ? (DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX)
                           : (DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
      DrawTextW(hdc, label, -1, &rc, dt);
      if (dis->itemState & ODS_FOCUS) {
        // Keyboard focus ring (Tab navigation, AUDIT5 A4).
        RECT fr = rc;
        InflateRect(&fr, -2, -2);
        DrawFocusRect(hdc, &fr);
      }
      return TRUE;
    }
    case WM_NOTIFY: {
      const auto* hdr = reinterpret_cast<LPNMHDR>(lparam);
      if (hdr && hdr->idFrom == kSidebarId && hdr->code == NM_CUSTOMDRAW) {
        // Family accent-soft selection — avoid system blue highlight.
        auto* cd = reinterpret_cast<NMTVCUSTOMDRAW*>(lparam);
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) {
          return CDRF_NOTIFYITEMDRAW;
        }
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
          const auto hItem =
              reinterpret_cast<HTREEITEM>(cd->nmcd.dwItemSpec);
          const UINT state =
              TreeView_GetItemState(sidebar_, hItem, TVIS_SELECTED);
          bool multi_on = false;
          {
            TVITEMW ti{};
            ti.mask = TVIF_HANDLE | TVIF_PARAM;
            ti.hItem = hItem;
            if (TreeView_GetItem(sidebar_, &ti) && ti.lParam > 0) {
              const size_t idx = static_cast<size_t>(ti.lParam) - 1;
              if (idx < sidebar_paths_.size()) {
                multi_on = SidebarPathInMulti(sidebar_paths_[idx]);
              }
            }
          }
          if ((state & TVIS_SELECTED) || multi_on) {
            cd->clrText = text_color_;
            cd->clrTextBk = RGB(231, 238, 247);
          } else if (cd->nmcd.uItemState & CDIS_HOT) {
            cd->clrText = text_color_;
            cd->clrTextBk = RGB(237, 241, 244);
          } else {
            cd->clrText = text_color_;
            cd->clrTextBk = rail_bg_;
          }
          // Prefer UI chrome font over Tiny TreeView default.
          if (ui_font_) {
            SelectObject(cd->nmcd.hdc, ui_font_);
          }
          return CDRF_NEWFONT | CDRF_NOTIFYPOSTPAINT;
        }
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT) {
          const auto hItem =
              reinterpret_cast<HTREEITEM>(cd->nmcd.dwItemSpec);
          TVITEMW ti{};
          ti.mask = TVIF_HANDLE | TVIF_PARAM;
          ti.hItem = hItem;
          if (TreeView_GetItem(sidebar_, &ti) && ti.lParam > 0) {
            const size_t idx = static_cast<size_t>(ti.lParam) - 1;
            if (idx < sidebar_paths_.size()) {
              const std::wstring& sp = sidebar_paths_[idx];
              RECT tr{};
              if (TreeView_GetItemRect(sidebar_, hItem, &tr, TRUE)) {
                Gdiplus::Graphics g(cd->nmcd.hdc);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                if (PathIsPinned(sp)) {
                  DrawTabPushPin(
                      g, static_cast<float>(tr.left) + 6.f,
                      static_cast<float>(tr.top + tr.bottom) * 0.5f, true,
                      false);
                }
                if (PathIsCloudSynced(sp)) {
                  const float cx = static_cast<float>(tr.right) + 6.f;
                  const float cy = static_cast<float>(tr.top + tr.bottom) * 0.5f;
                  Gdiplus::Pen cpen(Gdiplus::Color(255, 79, 126, 196), 1.4f);
                  cpen.SetLineJoin(Gdiplus::LineJoinRound);
                  cpen.SetStartCap(Gdiplus::LineCapRound);
                  cpen.SetEndCap(Gdiplus::LineCapRound);
                  Gdiplus::GraphicsPath cp;
                  cp.AddArc(cx + 0.f, cy - 1.f, 5.f, 5.f, 90.f, 180.f);
                  cp.AddArc(cx + 2.f, cy - 5.f, 6.5f, 6.5f, 195.f, 160.f);
                  cp.AddArc(cx + 7.f, cy - 2.f, 5.f, 6.f, 260.f, 190.f);
                  cp.CloseFigure();
                  g.DrawPath(&cpen, &cp);
                }
              }
            }
          }
          return CDRF_DODEFAULT;
        }
        return CDRF_DODEFAULT;
      }
      // Single-click already opens/switches tabs (SidebarProc) — no NM_DBLCLK.
      if (hdr && hdr->idFrom == kSidebarId &&
          hdr->code == TVN_BEGINLABELEDITW) {
        // Prefill stem only (no ★ / extension) — Python keep_filename_suffix.
        const auto* disp =
            reinterpret_cast<NMTVDISPINFOW*>(lparam);
        if (!disp || !disp->item.hItem) {
          return TRUE;
        }
        TVITEMW ti{};
        ti.mask = TVIF_HANDLE | TVIF_PARAM;
        ti.hItem = disp->item.hItem;
        if (!TreeView_GetItem(sidebar_, &ti) || ti.lParam <= 0) {
          return TRUE;  // Cancel edit on folders / invalid.
        }
        const size_t idx = static_cast<size_t>(ti.lParam) - 1;
        if (idx >= sidebar_paths_.size()) {
          return TRUE;
        }
        const std::wstring& full = sidebar_paths_[idx];
        const size_t slash = full.find_last_of(L"\\/");
        std::wstring name =
            slash == std::wstring::npos ? full : full.substr(slash + 1);
        const size_t dot = name.find_last_of(L'.');
        const std::wstring stem =
            dot == std::wstring::npos ? name : name.substr(0, dot);
        if (HWND edit = TreeView_GetEditControl(sidebar_)) {
          SetWindowTextW(edit, stem.c_str());
        }
        return FALSE;  // Allow edit.
      }
      if (hdr && hdr->idFrom == kSidebarId &&
          hdr->code == TVN_ENDLABELEDITW) {
        const auto* disp =
            reinterpret_cast<NMTVDISPINFOW*>(lparam);
        if (!disp || !disp->item.pszText) {
          return FALSE;  // Cancel / Escape — keep old label.
        }
        TVITEMW ti{};
        ti.mask = TVIF_HANDLE | TVIF_PARAM;
        ti.hItem = disp->item.hItem;
        if (!TreeView_GetItem(sidebar_, &ti) || ti.lParam <= 0) {
          return FALSE;
        }
        const size_t idx = static_cast<size_t>(ti.lParam) - 1;
        if (idx >= sidebar_paths_.size()) {
          return FALSE;
        }
        const std::wstring old_path = sidebar_paths_[idx];
        ApplySidebarRename(old_path, disp->item.pszText);
        return FALSE;  // We rebuild the tree ourselves.
      }
      if (hdr && hdr->idFrom == kSidebarId && hdr->code == TVN_BEGINDRAG) {
        auto* tv = reinterpret_cast<NMTREEVIEWW*>(lparam);
        StartSidebarDrag(tv->itemNew.hItem);
        return 0;
      }
      if (hdr && hdr->hwndFrom == edit_ && hdr->code == EN_SELCHANGE) {
        // Word-count is timer/cached; avoid O(n) on every caret move.
        if (!wysiwyg_) {
          SetTimer(hwnd_, kStatusTimer, 120, nullptr);
        }
        return 0;
      }
      break;
    }
    case WM_COMMAND:
      switch (LOWORD(wparam)) {
        case kMenuNewTab:
          NewTab();
          return 0;
        case kMenuNewOnline:
          NewOnlineNoteInEditor();
          return 0;
        case kMenuLoginCloud:
          // 未登录文件菜单唯一账号入口；成功后 Ensure 内已恢复在线
          // 入口与延期页签，这里再拉一次资料库云端列表。
          EnsureLibraryCloudLogin();
          if (VaultHttpLoggedIn()) {
            PushLibraryRailState(true);
          }
          return 0;
        case kMenuOpen:
          OpenFileDialog();
          return 0;
        case kMenuOpenHosts:
          OpenHostsFile();
          return 0;
        case kMenuCloseTab:
          CloseTab();
          return 0;
        case kMenuDeleteFile:
          DeleteCurrentTabFile();
          return 0;
        case kMenuRestoreDeleted:
          RestoreLastDeletedCloudNote();
          return 0;
        case kMenuOutline:
          ToggleOutline();
          return 0;
        case kMenuSave:
          SaveAsync(true);
          return 0;
        case kMenuSaveAs:
          SaveAs();
          return 0;
        case kMenuReload:
          ReloadFromDisk();
          return 0;
        case kMenuGotoLine:
          PromptGotoLine();
          return 0;
        case kMenuDupLine:
          DuplicateCurrentLine();
          return 0;
        case kMenuMoveLineUp:
          MoveCurrentLine(-1);
          return 0;
        case kMenuMoveLineDown:
          MoveCurrentLine(1);
          return 0;
        case kMenuToggleBookmark:
          ToggleBookmarkAtCaret();
          return 0;
        case kMenuNextBookmark:
          GotoBookmark(true);
          return 0;
        case kMenuPrevBookmark:
          GotoBookmark(false);
          return 0;
        case kMenuOnlineNotes:
          OpenOnlineNotes(false);
          return 0;
        case kMenuNewOnlineNote:
          OpenOnlineNotes(true);
          return 0;
        case kMenuToOnline: {
          // Push current local note to cloud online notes (reuse ConvertPathToCloud
          // for saved local files so cloud_sync_ link dedupes instead of duplicating).
          Save(true);
          if (dirty_) {
            // Save aborted (e.g. pull timeout): converting now would
            // upload the stale on-disk/cache version (AUDIT2/3).
            MistAlert(hwnd_, L"转在线",
                      L"当前笔记未能保存，已取消转在线，以免上传旧版内容。",
                      MistMsgTone::Warn);
            break;
          }
          if (!path_.empty() && !IsOnlineNotePath(path_)) {
            ConvertPathToCloud(path_);
            break;
          }
          std::wstring title = TabLabel(path_);
          if (title.rfind(L"☁ ", 0) == 0) {
            title = title.substr(2);
          }
          if (title.empty()) {
            title = L"未命名";
          }
          // WYSIWYG 之外 web_ 里可能留着上一篇笔记的缓存；只有当前确实处于
          // WYSIWYG 模式时才用它，否则一律读 RichEdit 正文。
          std::wstring body = wysiwyg_ && web_.Ready()
                                  ? web_.PullMarkdown(
                                      PullTimeoutMsForDoc(
                                          web_.CachedMarkdown().size(), 300),
                                      web_.CachedMarkdown())
                                  : std::wstring();
          if (body.empty() && edit_) {
            const int len = GetWindowTextLengthW(edit_);
            if (len > 0) {
              body.assign(static_cast<size_t>(len) + 1, L'\0');
              GetWindowTextW(edit_, body.data(), len + 1);
              body.resize(wcslen(body.c_str()));
            }
          }
          if (!VaultHttpLoggedIn()) {
            EnsureLibraryCloudLogin();
            if (!VaultHttpLoggedIn()) {
              MistAlert(hwnd_, L"转在线", L"请先登录云账号，再点一次「转在线」。",
                        MistMsgTone::Warn);
              break;
            }
          }
          VaultHttpNote created;
          const VaultExpectedSession expected =
              VaultHttpCaptureExpectedSession();
          if (!VaultHttpCreateNote(title, body, &created, expected,
                                   nullptr) ||
              created.id <= 0) {
            MistAlert(hwnd_, L"转在线", L"上传失败，请稍后重试。",
                      MistMsgTone::Danger);
            break;
          }
          // Local list patch after create — no ListNotes.
          {
            LibraryOnlineItem row;
            row.id = created.id;
            row.title = title;
            row.updated_at = created.updated_at;
            library_online_cache_.insert(library_online_cache_.begin(),
                                        std::move(row));
            RememberOnlineBody(created.id, title, body);
            library_online_stale_ = false;
          }
          OpenOnlineNoteInEditor(created.id);
          PushLibraryRailState(false);
          break;
        }
        case kMenuCloseWindow:
          PostMessageW(hwnd_, WM_CLOSE, 0, 0);
          return 0;
        case kMenuOpenFolder:
          OpenNotesFolder();
          return 0;
        case kMenuCleanOrphanAssets:
          CleanOrphanNoteAssets();
          return 0;
        case kMenuHelp:
          ShowHelp();
          return 0;
        case kMenuSidebar:
          ToggleSidebar();
          return 0;
        case kMenuLibrary:
          OpenLibrary();
          return 0;
        case kMenuSearchLib:
          SearchLibrary();
          return 0;
        case kMenuEditMode:
          if (PathLooksMarkdown() && wysiwyg_ && !toast_) {
            SetMarkdownSourceView(!web_.IsSourceMode());
          } else {
            ShowEditMode();
          }
          return 0;
        case kMenuPreview:
          PreviewMarkdown();
          return 0;
        case kMenuExportMd:
          ExportMarkdown();
          return 0;
        case kMenuExportHtml:
          ExportHtml();
          return 0;
        case kMenuPandoc:
        case kMenuExportWord:
          ExportWord();
          return 0;
        case kMenuOpenWith:
          OpenWithShell();
          return 0;
        case kMenuPasteHtml:
          PasteHtmlAsMarkdown();
          return 0;
        case kMenuToast:
          ToggleToast();
          return 0;
        case kMenuWysiwyg:
          ToggleWysiwyg();
          return 0;
        case kMenuExportPdf:
          ExportPdf();
          return 0;
        case kMenuUndo:
          if (wysiwyg_ && web_.Ready()) {
            web_.ExecCommand(L"undo");
          } else if (edit_) {
            SendMessageW(edit_, EM_UNDO, 0, 0);
          }
          return 0;
        case kMenuRedo:
          if (wysiwyg_ && web_.Ready()) {
            web_.ExecCommand(L"redo");
          } else if (edit_) {
            SendMessageW(edit_, EM_REDO, 0, 0);
          }
          return 0;
        case kMenuNextTab:
          if (!tab_paths_.empty()) {
            const int n = static_cast<int>(tab_paths_.size());
            SwitchToTab((tab_index_ + 1) % n, true);
          }
          return 0;
        case kMenuPrevTab:
          if (!tab_paths_.empty()) {
            const int n = static_cast<int>(tab_paths_.size());
            SwitchToTab((tab_index_ - 1 + n) % n, true);
          }
          return 0;
        case kMenuCut:
          if (wysiwyg_ && web_.Ready()) {
            web_.ExecCommand(L"cut");
          } else if (edit_) {
            SendMessageW(edit_, WM_CUT, 0, 0);
          }
          return 0;
        case kMenuCopy:
          if (wysiwyg_ && web_.Ready()) {
            web_.ExecCommand(L"copy");
          } else if (edit_) {
            SendMessageW(edit_, WM_COPY, 0, 0);
          }
          return 0;
        case kMenuPaste:
          if (wysiwyg_ && web_.Ready()) {
            web_.ExecCommand(L"paste");
          } else if (edit_) {
            if (!SmartPaste()) {
              SendMessageW(edit_, WM_PASTE, 0, 0);
            }
          }
          return 0;
        case kMenuSelectAll:
          if (wysiwyg_ && web_.Ready()) {
            web_.ExecCommand(L"selectAll");
          } else if (edit_) {
            SendMessageW(edit_, EM_SETSEL, 0, -1);
          }
          return 0;
        case kMenuFind:
          ShowFind(false);
          return 0;
        case kMenuFindNext:
          FindAgain(true);
          return 0;
        case kMenuFindPrev:
          FindAgain(false);
          return 0;
        case kMenuReplace:
          ShowFind(true);
          return 0;
        case kMenuBigger:
          SetFontSize(font_pt_ + 1);
          return 0;
        case kMenuSmaller:
          if (font_pt_ > 8) {
            SetFontSize(font_pt_ - 1);
          }
          return 0;
        case kFontFaceId:
          if (HIWORD(wparam) == CBN_SELCHANGE && font_face_combo_) {
            const int sel = static_cast<int>(
                SendMessageW(font_face_combo_, CB_GETCURSEL, 0, 0));
            SetFontFace(sel == 1 ? L"SimSun" : L"Microsoft YaHei");
            return 0;
          }
          break;
        case kFontSizeId:
          if (HIWORD(wparam) == CBN_SELCHANGE && font_size_combo_) {
            const int sel = static_cast<int>(
                SendMessageW(font_size_combo_, CB_GETCURSEL, 0, 0));
            if (sel >= 0) {
              wchar_t buf[16] = {};
              SendMessageW(font_size_combo_, CB_GETLBTEXT, sel,
                           reinterpret_cast<LPARAM>(buf));
              const int pt = _wtoi(buf);
              if (pt >= 8) {
                SetFontSize(pt);
              }
            }
            return 0;
          }
          break;
        case kMenuFocus:
          ToggleFocus();
          return 0;
        case kMenuTypewriter:
          ToggleTypewriter();
          return 0;
        case kMenuWrap:
          ToggleWordWrap();
          return 0;
        case kMenuTpl:
          InsertTemplate();
          return 0;
        case kMenuBold:
          ApplyBold();
          return 0;
        case kMenuItalic:
          ApplyItalic();
          return 0;
        case kMenuUnder:
          ApplyUnderline();
          return 0;
        case kMenuInsertLink:
          InsertMdLink();
          return 0;
        case kMenuInsertCode:
          InsertMdCodeFence();
          return 0;
        case kMenuInsertImage:
          InsertImageFromFile();
          return 0;
        case kMenuStrike:
          InsertMdStrike();
          return 0;
        case kMenuBullet:
          InsertMdBullet();
          return 0;
        case kMenuQuote:
          InsertMdQuote();
          return 0;
        case kMenuHRule:
          InsertMdHorizontalRule();
          return 0;
        case kMenuDateTime:
          InsertDateTime();
          return 0;
        case kMenuHeading1:
          InsertMdHeading(1);
          return 0;
        case kMenuHeading2:
          InsertMdHeading(2);
          return 0;
        case kMenuHeading3:
          InsertMdHeading(3);
          return 0;
        case kMenuAlwaysOnTop:
          ToggleAlwaysOnTop();
          return 0;
        case kMenuSyncScroll:
          ToggleSyncScroll();
          return 0;
        case kMenuEncUtf8:
          SetSaveEncoding(TextFileEncoding::Utf8);
          return 0;
        case kMenuEncUtf8Bom:
          SetSaveEncoding(TextFileEncoding::Utf8Bom);
          return 0;
        case kMenuEncAcp:
          SetSaveEncoding(TextFileEncoding::Acp);
          return 0;
        case kMenuCopyPath:
          CopyPathToClipboard(path_);
          return 0;
        default:
          break;
      }
      if (LOWORD(wparam) == kOutlineId && HIWORD(wparam) == LBN_SELCHANGE) {
        JumpToOutline();
        return 0;
      }
      if (LOWORD(wparam) == kSidebarNewId && HIWORD(wparam) == BN_CLICKED) {
        POINT sp{};
        if (sidebar_new_) {
          RECT rc{};
          GetWindowRect(sidebar_new_, &rc);
          sp.x = rc.left;
          sp.y = rc.bottom + 2;
        } else {
          GetCursorPos(&sp);
        }
        ShowNewNoteMenu(sp);
        return 0;
      }
      if (LOWORD(wparam) == kSidebarAccountId && HIWORD(wparam) == BN_CLICKED) {
        if (!VaultHttpLoggedIn()) {
          EnsureLibraryCloudLogin();
          if (sidebar_account_) {
            InvalidateRect(sidebar_account_, nullptr, TRUE);
          }
          if (VaultHttpLoggedIn()) {
            OpenOnlineNotes(false);
          }
        } else {
          // 已登录 — 询问是否退出（统一口径：共享会话同时退出、
          // 本地数据保留、云端密文不受影响）
          const std::wstring name = VaultHttpSessionLogin();
          const std::wstring account_msg =
              TrFmt("account_logout_confirm_body", name);
          const std::wstring logout_label = Tr("account_logout_button");
          if (MistConfirm(hwnd_, Tr("account_logout_confirm_title").c_str(),
                          account_msg.c_str(), MistMsgTone::Warn, false,
                          {logout_label.c_str()})) {
            // 模态确认期间可能已收到跨进程换号/登出广播：先复检当前会话仍为
            // 确认前的账号，再执行关页签与救援，防误关新账号页签或错标归属。
            const bool cur_in = VaultHttpLoggedIn();
            const std::wstring cur_name =
                cur_in ? VaultHttpSessionLogin() : std::wstring();
            if (!cur_in || NoteCloudNormalizeAccount(cur_name) !=
                               NoteCloudNormalizeAccount(name)) {
              last_session_init_ = true;
              last_session_logged_in_ = cur_in;
              last_session_login_ = cur_name;
              last_session_fingerprint_init_ = true;
              last_session_fingerprint_ = VaultHttpSessionFileFingerprint();
              if (sidebar_account_) {
                InvalidateRect(sidebar_account_, nullptr, TRUE);
              }
              PushLibraryRailState(cur_in);
              RefreshAccountChrome();
              if (cur_in) {
                ShowToast(TrFmt("toast_account_switched", cur_name));
              }
              return 0;
            }
            // 关页签（含 dirty 救援 B-P1-8）先于登出：救援副本与
            // 页签 owner 都按旧账号落盘，再清共享会话。
            close_online_tabs(NoteCloudNormalizeAccount(name));
            ++session_epoch_;
            // 期望账号登出（F2-15）：确认期间换号/锁不可用时不删
            // 新会话，也不清新账号队列/缓存，只按现值刷新。
            if (!VaultHttpLogoutExpected(name)) {
              const bool now_in = VaultHttpLoggedIn();
              const std::wstring now_name =
                  now_in ? VaultHttpSessionLogin() : std::wstring();
              last_session_init_ = true;
              last_session_logged_in_ = now_in;
              last_session_login_ = now_name;
              last_session_fingerprint_init_ = true;
              last_session_fingerprint_ = VaultHttpSessionFileFingerprint();
              if (sidebar_account_) {
                InvalidateRect(sidebar_account_, nullptr, TRUE);
              }
              PushLibraryRailState(now_in);
              RefreshAccountChrome();
              ShowToast(now_in && NoteCloudNormalizeAccount(now_name) !=
                                          NoteCloudNormalizeAccount(name)
                            ? TrFmt("toast_account_switched", now_name)
                            : Tr("toast_logout_failed"));
              return 0;
            }
            last_deleted_cloud_ = DeletedCloudNote{};
            last_session_init_ = true;
            last_session_logged_in_ = false;
            last_session_login_.clear();
            last_session_fingerprint_init_ = true;
            last_session_fingerprint_ = VaultHttpSessionFileFingerprint();
            // 手动退出仍清推送队列（与 401 过期保留队列相区别）。
            NoteCloudPushClearAll();
            ClearAllOnlineDiskCache();
            // Drop everything tied to the previous session. Without this the
            // rail kept listing the signed-out account's online notes and the
            // body cache still short-circuited later fetches.
            library_online_cache_.clear();
            online_body_cache_.clear();
            pending_online_load_ids_.clear();
            online_load_failed_ids_.clear();
            library_online_stale_ = true;
            library_list_loaded_once_ = false;
            if (sidebar_account_) {
              InvalidateRect(sidebar_account_, nullptr, TRUE);
            }
            PushLibraryRailState(false);
            RefreshAccountChrome();
            ShowToast(Tr("toast_cloud_signed_out"));
          }
        }
        return 0;
      }
      if (LOWORD(wparam) == kSidebarRefreshId &&
          HIWORD(wparam) == BN_CLICKED) {
        SyncRefreshFromCloud();
        return 0;
      }
      if (LOWORD(wparam) == kSidebarSearchId && HIWORD(wparam) == EN_CHANGE) {
        SetTimer(hwnd_, kSidebarSearchTimer, 280, nullptr);
        return 0;
      }
      if (LOWORD(wparam) == kSidebarResultsId && HIWORD(wparam) == LBN_DBLCLK) {
        const int sel = static_cast<int>(
            SendMessageW(sidebar_results_, LB_GETCURSEL, 0, 0));
        OpenSidebarResult(sel);
        return 0;
      }
      if (LOWORD(wparam) == kTitleEditId && HIWORD(wparam) == EN_CHANGE) {
        if (title_applying_ || loading_) {
          return 0;
        }
        MarkDirty();
        EnsureTabStates();
        if (tab_index_ >= 0 &&
            tab_index_ < static_cast<int>(tab_states_.size())) {
          auto& st = tab_states_[static_cast<size_t>(tab_index_)];
          st.title_hint = NativeTitleText();
          if (TrimWsLocal(st.title_hint).empty()) {
            // Title line deleted: a title typed next is a fresh H1, not
            // a resurrected "##" from the cleared heading.
            st.title_level = 1;
          }
        }
        RefreshCurrentTabLabel();
        RefreshTitle();
        RefreshSidebarLabelForPath(path_);
        SchedulePersistTabs();
        ScheduleSyncFilenameToTitle();
        // Debounce the WYSIWYG host-title push (O(doc) ComposeMarkdown + JS) —
        // run once per input burst instead of on every keystroke.
        SetTimer(hwnd_, kTitleSyncTimer, 200, nullptr);
        return 0;
      }
      if (LOWORD(wparam) == kEditId && HIWORD(wparam) == EN_CHANGE) {
        status_full_text_dirty_ = true;
        MarkDirty();
        // In WYSIWYG, title lives in title_edit_ — don't re-parse # from body.
        // Debounce title sync: SetTimer replaces any pending timer, so the
        // full-text GetWindowTextW + ExtractMarkdownTitle runs once per input
        // burst instead of on every keystroke.
        if (!wysiwyg_) {
          SetTimer(hwnd_, kTitleSyncTimer, 200, nullptr);
        }
        SetTimer(hwnd_, kGutterTimer, 60, nullptr);
        if (preview_) {
          SchedulePreviewRefresh();
        }
        // P2-33: keep outline in sync while editing (debounced).
        if (outline_) {
          SetTimer(hwnd_, kOutlineTimer, 400, nullptr);
        }
        return 0;
      }
      if (LOWORD(wparam) == kEditId &&
          (HIWORD(wparam) == EN_VSCROLL || HIWORD(wparam) == EN_SELCHANGE)) {
        if (HIWORD(wparam) == EN_SELCHANGE && !wysiwyg_) {
          SetTimer(hwnd_, kStatusTimer, 120, nullptr);
        }
        SetTimer(hwnd_, kGutterTimer, 60, nullptr);
        if (preview_ && !syncing_scroll_) {
          SetTimer(hwnd_, kScrollTimer, 60, nullptr);
        }
        return 0;
      }
      break;
    case WM_DROPFILES: {
      HDROP drop = reinterpret_cast<HDROP>(wparam);
      const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
      std::vector<std::wstring> paths;
      paths.reserve(count);
      for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring p(len + 1, L'\0');
        DragQueryFileW(drop, i, p.data(), len + 1);
        p.resize(len);
        paths.push_back(std::move(p));
      }
      DragFinish(drop);
      HandleDroppedPaths(paths);
      return 0;
    }
    case WM_CONTEXTMENU: {
      if (reinterpret_cast<HWND>(wparam) == sidebar_) {
        POINT pt{};
        GetCursorPos(&pt);
        HandleSidebarContextMenu(pt);
        return 0;
      }
      break;
    }
    case WM_ERASEBKGND: {
      HDC hdc = reinterpret_cast<HDC>(wparam);
      RECT rc{};
      GetClientRect(hwnd_, &rc);
      FillRect(hdc, &rc, bg_brush_ ? bg_brush_
                                   : reinterpret_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
      if (sidebar_visible_ && !toast_ && rail_brush_) {
        const int tab_h = (tabs_ && IsWindowVisible(tabs_)) ? 40 : 0;
        const int status_h =
            (status_ && IsWindowVisible(status_)) ? kStatusBarH : 0;
        RECT rail{0, tab_h, sidebar_w_, rc.bottom - status_h};
        FillRect(hdc, &rail, rail_brush_);
        HPEN pen = CreatePen(PS_SOLID, 1, border_color_);
        HPEN old = static_cast<HPEN>(SelectObject(hdc, pen));
        MoveToEx(hdc, sidebar_w_, rail.top, nullptr);
        LineTo(hdc, sidebar_w_, rail.bottom);
        SelectObject(hdc, old);
        DeleteObject(pen);
        // Soft search field plate behind the edit control (keep inside chrome).
        if (sidebar_search_ && IsWindowVisible(sidebar_search_)) {
          RECT sr{};
          GetWindowRect(sidebar_search_, &sr);
          MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&sr), 2);
          InflateRect(&sr, 10, 4);
          if (sr.bottom > tab_h + 44) {
            sr.bottom = tab_h + 44;
          }
          Gdiplus::Graphics gg(hdc);
          gg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
          gg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
          Gdiplus::GraphicsPath path;
          GpAddRoundRect(&path, static_cast<float>(sr.left),
                         static_cast<float>(sr.top),
                         static_cast<float>(sr.right - sr.left),
                         static_cast<float>(sr.bottom - sr.top), 8.f);
          // Plate follows the theme card tone — hardcoded white left
          // near-white dark-theme text on a white field (white-on-white).
          Gdiplus::SolidBrush plate(Gdiplus::Color(
              255, GetRValue(card_bg_), GetGValue(card_bg_),
              GetBValue(card_bg_)));
          gg.FillPath(&plate, &path);
          Gdiplus::Pen edge(Gdiplus::Color(255, GetRValue(border_color_),
                                           GetGValue(border_color_),
                                           GetBValue(border_color_)),
                            1.f);
          gg.DrawPath(&edge, &path);
        }
      }
      return 1;
    }
    case WM_CTLCOLORSTATIC: {
      HDC hdc = reinterpret_cast<HDC>(wparam);
      SetTextColor(hdc, muted_color_);
      SetBkColor(hdc, toast_ ? RGB(255, 248, 220) : content_bg_);
      return reinterpret_cast<LRESULT>(bg_brush_);
    }
    case WM_CTLCOLORLISTBOX: {
      HDC hdc = reinterpret_cast<HDC>(wparam);
      SetTextColor(hdc, text_color_);
      SetBkColor(hdc, rail_bg_);
      return reinterpret_cast<LRESULT>(rail_brush_ ? rail_brush_ : bg_brush_);
    }
    case WM_CTLCOLOREDIT: {
      HDC hdc = reinterpret_cast<HDC>(wparam);
      // Sidebar search sits on the rail; editor uses white card.
      HWND ctl = reinterpret_cast<HWND>(lparam);
      if (ctl == sidebar_search_) {
        SetTextColor(hdc, text_color_);
        SetBkColor(hdc, card_bg_);
        return reinterpret_cast<LRESULT>(card_brush_ ? card_brush_ : bg_brush_);
      }
      if (ctl == title_edit_) {
        SetTextColor(hdc, text_color_);
        SetBkColor(hdc, toast_ ? RGB(255, 248, 220) : content_bg_);
        return reinterpret_cast<LRESULT>(bg_brush_ ? bg_brush_ : card_brush_);
      }
      SetTextColor(hdc, text_color_);
      SetBkColor(hdc, card_bg_);
      return reinterpret_cast<LRESULT>(card_brush_ ? card_brush_ : bg_brush_);
    }
    case WM_CTLCOLORBTN: {
      HDC hdc = reinterpret_cast<HDC>(wparam);
      SetTextColor(hdc, text_color_);
      SetBkColor(hdc, rail_bg_);
      return reinterpret_cast<LRESULT>(rail_brush_ ? rail_brush_ : bg_brush_);
    }
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_NCLBUTTONDOWN:
    case WM_NCRBUTTONDOWN:
      DismissLibraryMenu();
      break;
    case WM_ACTIVATE:
      DismissLibraryMenu();
      if (LOWORD(wparam) != WA_INACTIVE && !IsIconic(hwnd_)) {
        FocusActiveEditor(false);
        return 0;
      }
      break;
    case WM_SETFOCUS:
      DismissLibraryMenu();
      FocusActiveEditor(false);
      return 0;
    case WM_SIZE:
      LayoutClient();
      if (wparam != SIZE_MINIMIZED) {
        UpdateStatusBar();  // 停表后恢复显示的刷新入口（F2-16）
      }
      return 0;
    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
      HDC hdc = GetDC(hwnd_);
      const int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
      if (hdc) ReleaseDC(hwnd_, hdc);
      mmi->ptMinTrackSize.x = MulDiv(560, dpi, 96);
      mmi->ptMinTrackSize.y = MulDiv(420, dpi, 96);
      return 0;
    }
    case WM_DPICHANGED: {
      const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
      if (suggested) {
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
      }
      layout_w_ = -1;  // force full relayout at the new DPI
      ApplyUiFonts();
      LayoutClient();
      RelayoutTabChips();
      if (tabs_) InvalidateRect(tabs_, nullptr, FALSE);
      return 0;
    }
    case WM_APP + 83:
      if (has_pending_tab_markdown_) {
        has_pending_tab_markdown_ = false;
        web_.SetMarkdown(pending_tab_markdown_, NoteBaseDir());
      }
      return 0;
    case WM_APP + 84: {
      if (!pending_library_actions_.empty()) {
        std::wstring json = std::move(pending_library_actions_.front());
        pending_library_actions_.pop_front();
        if (!json.empty()) {
          HandleLibraryRailAction(json);
        }
        if (!pending_library_actions_.empty() && hwnd_) {
          PostMessageW(hwnd_, WM_APP + 84, 0, 0);
        }
      }
      return 0;
    }
    case WM_APP + 85: {
      // Cloud list fetch done (EnsureLibraryListFetch). Apply on UI thread.
      auto* res = reinterpret_cast<LibraryListResult*>(lparam);
      library_list_busy_ = false;
      bool refreshed = false;
      const std::wstring list_expected_account =
          res ? res->expected.account : std::wstring();
      if (res) {
        // 应用前双校验（B-P1-2）：本地代次（广播账号变化递增）+
        // 期望账号与当前会话一致，旧账号列表绝不应用到新账号。
        const bool session_stale =
            res->epoch != session_epoch_ || !VaultHttpLoggedIn() ||
            NoteCloudCurrentAccount() != res->expected.account;
        if (session_stale) {
          delete res;
          res = nullptr;
          library_list_refresh_pending_ = VaultHttpLoggedIn();
        }
      }
      if (res) {
        if (res->ok) {
          library_online_cache_.clear();
          library_online_cache_.reserve(res->notes.size());
          for (const auto& n : res->notes) {
            LibraryOnlineItem it;
            it.id = n.id;
            it.client_uid = n.client_uid;
            it.title = n.title.empty() ? L"未命名" : n.title;
            it.updated_at = n.updated_at;
            library_online_cache_.push_back(std::move(it));
          }
          ReconcileCloudLinksWithRemote(res->notes);
          library_online_stale_ = false;
          library_list_loaded_once_ = true;
          refreshed = true;
        } else {
          // Keep showing the stale cache; the next explicit action retries.
          library_online_stale_ = true;
        }
        delete res;
      }
      if (library_list_refresh_pending_) {
        library_list_refresh_pending_ = false;
        if (VaultHttpLoggedIn()) {
          EnsureLibraryListFetch();
        }
      }
      if (refreshed) {
        // 用云端列表返回的有效标题补齐仍为占位（空/「未命名」）的已开标签与缓存，
        // 避免启动时先恢复了旧的 notes_tabs.json 或空缓存而把标题/侧栏锁死在「未命名」。
        bool tabs_dirty = false;
        const int active_oid =
            IsOnlineNotePath(path_) ? OnlineNoteIdFromPath(path_) : 0;
        EnsureTabStates();
        for (const auto& item : library_online_cache_) {
          if (item.id <= 0 || IsGenericUntitledTitle(item.title)) {
            continue;
          }
          auto it_b = online_body_cache_.find(item.id);
          if (it_b != online_body_cache_.end() &&
              IsGenericUntitledTitle(it_b->second.title)) {
            it_b->second.title = item.title;
            const std::wstring fixed =
                ReconcileOnlineMarkdownTitle(it_b->second.body, item.title);
            if (fixed != it_b->second.body) {
              it_b->second.body = fixed;
              WriteOnlineDiskCache(item.id, fixed, false,
                                   list_expected_account);
            }
          }
          const std::wstring norm_p =
              NormalizePathKey(OnlineNotePathFromId(item.id));
          for (size_t i = 0; i < tab_paths_.size() && i < tab_states_.size();
               ++i) {
            if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(),
                         norm_p.c_str()) == 0 &&
                IsGenericUntitledTitle(tab_states_[i].title_hint)) {
              tab_states_[i].title_hint = item.title;
              tabs_dirty = true;
            }
          }
          if (item.id == active_oid && !dirty_ &&
              IsGenericUntitledTitle(NativeTitleText())) {
            const std::wstring cur =
                (it_b != online_body_cache_.end()) ? it_b->second.body
                                                   : CurrentPlainText();
            const std::wstring fixed =
                ReconcileOnlineMarkdownTitle(cur, item.title);
            RememberOnlineBody(item.id, item.title, fixed);
            const MdTitleBody parts = SplitMarkdownTitleBody(fixed);
            loading_ = true;
            ApplyNativeTitleFromMarkdown(fixed);
            if (edit_) {
              const std::wstring& edit_text =
                  (wysiwyg_ && title_edit_) ? parts.body : fixed;
              SetWindowTextW(edit_, edit_text.c_str());
            }
            loading_ = false;
            if (wysiwyg_) {
              has_pending_tab_markdown_ = false;
              pending_tab_markdown_.clear();
              web_.SetMarkdown(fixed, NoteBaseDir());
            }
            SyncCurrentTabTitleHint();
            RefreshTitle();
            tabs_dirty = true;
          }
        }
        if (tabs_dirty) {
          SchedulePersistTabs();
        }
        PushLibraryRailState(false);
        RebuildTabControl();
      }
      return 0;
    }
    case kMsgElevatedSaveDone: {
      // 提权助手已经写完目标文件：恢复原窗口，只把焦点/视图还给用户，
      // 不重新读取文件（那会把光标重置到开头，也可能把刚保存的内容覆盖）。
      auto* payload = reinterpret_cast<ElevatedSaveDone*>(lparam);
      if (!payload) {
        return 0;
      }
      std::unique_ptr<ElevatedSaveDone> done(payload);
      in_elevated_save_ = false;
      if (hwnd_) {
        ShowWindow(hwnd_, SW_SHOWMAXIMIZED);
      }
      // 等待期间用户可能切换了标签：只给目标标签恢复光标/滚动，
      // 但全局提权状态总要解除，否则之后所有保存都被挡住。
      const bool target_current =
          _wcsicmp(NormalizePathKey(path_).c_str(), done->target.c_str()) == 0;
      if (!done->ok) {
        // 等待期间可能已经切换标签：必须恢复目标标签自己的 dirty 状态，
        // 否则切回去会按“已保存”从磁盘重载旧内容，吞掉用户编辑。
        const int n = static_cast<int>(tab_paths_.size());
        bool target_restored = false;
        if (done->target_tab >= 0 && done->target_tab < n &&
            _wcsicmp(NormalizePathKey(
                         tab_paths_[static_cast<size_t>(done->target_tab)])
                         .c_str(),
                     done->target.c_str()) == 0) {
          // dirty_ is per-active-tab; switch back so the edited buffer is the
          // live one again, then mark it unsaved. Otherwise returning to this
          // tab later would reload the old on-disk body and lose the edit.
          if (done->target_tab != tab_index_) {
            SwitchToTab(done->target_tab, /*save_current=*/false);
          }
          dirty_ = true;
          EnsureTabStates();
          TabState& st = tab_states_[static_cast<size_t>(done->target_tab)];
          st.caret = done->caret;
          st.first_visible_line = done->first_visible_line;
          target_restored = true;
        }
        if (!target_restored) {
          dirty_ = true;
        }
        RefreshCurrentTabLabel();
        RefreshTitle();
        MistAlert(hwnd_, L"保存失败",
                  L"提权写入未完成，文件未被修改。请检查权限或安全软件后重试。",
                  MistMsgTone::Warn);
        UpdateStatusBar();
        return 0;
      }
      if (target_current && edit_) {
        const int total = static_cast<int>(
            SendMessageW(edit_, EM_GETLINECOUNT, 0, 0));
        GETTEXTLENGTHEX tl{};
        tl.flags = GTL_DEFAULT | GTL_NUMCHARS;
        tl.codepage = 1200;
        const LRESULT len = SendMessageW(
            edit_, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&tl), 0);
        const LONG caret = len > 0 ? (std::min)(done->caret,
                                               static_cast<LONG>(len))
                                   : done->caret;
        CHARRANGE cr{caret, caret};
        SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
        const int first = (std::min)(done->first_visible_line,
                                     (std::max)(0, total - 1));
        const int cur = static_cast<int>(
            SendMessageW(edit_, EM_GETFIRSTVISIBLELINE, 0, 0));
        if (first != cur) {
          SendMessageW(edit_, EM_LINESCROLL, 0, first - cur);
        }
        SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
        if (done->typed_text_mode) {
          SetFocus(edit_);
        }
      }
      RefreshTitle();
      UpdateStatusBar();
      return 0;
    }
    case WM_APP + 86: {
      // 「同步」fetch done (SyncRefreshFromCloud). Apply on UI thread.
      auto* res = reinterpret_cast<SyncCloudResult*>(lparam);
      sync_cloud_busy_ = false;
      if (!res) {
        return 0;
      }
      // 应用前双校验（B-P1-2）：代次+账号不一致整批丢弃，旧账号
      // 正文绝不落盘覆盖新账号同 id 文件/页签，也不误报同步失败。
      if (res->epoch != session_epoch_ || !VaultHttpLoggedIn() ||
          NoteCloudCurrentAccount() != res->expected.account) {
        delete res;
        return 0;
      }
      if (!res->list_ok) {
        library_online_stale_ = true;
        MistAlert(hwnd_, L"同步", L"拉取云端列表失败。", MistMsgTone::Warn);
        delete res;
        return 0;
      }
      library_online_cache_.clear();
      library_online_cache_.reserve(res->list.size());
      std::set<int> remote_ids;
      for (const auto& n : res->list) {
        remote_ids.insert(n.id);
        LibraryOnlineItem it;
        it.id = n.id;
        it.client_uid = n.client_uid;
        it.title = n.title.empty() ? L"未命名" : n.title;
        it.updated_at = n.updated_at;
        library_online_cache_.push_back(std::move(it));
      }
      ReconcileCloudLinksWithRemote(res->list);
      // Demote local synced links whose cloud note no longer exists on server.
      for (auto& L : cloud_sync_.links) {
        if (NoteCloudLinkUsableForCurrent(L) &&
            !remote_ids.count(L.note_id) &&
            !NoteCloudPushHasPendingForCurrent(L.note_id)) {
          L.sync = false;
        }
      }
      library_online_stale_ = false;
      int updated = 0;
      int skipped_conflict = 0;
      for (auto& b : res->bodies) {
        // Never clobber local edits that are still queued/in-flight for upload
        // under the current account (foreign account queues must not block sync).
        if (NoteCloudPushHasPendingForCurrent(b.note_id)) {
          NoteCloudNotifyPushWorker();
          continue;
        }
        if (IsOnlineNotePath(b.path)) {
          // Online notes have no disk file to fingerprint, but the active tab's
          // unsaved edits must still never be clobbered by the cloud copy.
          const bool active_dirty =
              _wcsicmp(path_.c_str(), b.path.c_str()) == 0 && dirty_;
          if (active_dirty) {
            continue;
          }
          RememberOnlineBody(b.note_id, b.title, b.body);
          if (_wcsicmp(path_.c_str(), b.path.c_str()) == 0) {
            const MdTitleBody parts = SplitMarkdownTitleBody(b.body);
            loading_ = true;
            ApplyNativeTitleFromMarkdown(b.body);
            if (edit_) {
              const std::wstring& edit_text =
                  (wysiwyg_ && title_edit_) ? parts.body : b.body;
              SetWindowTextW(edit_, edit_text.c_str());
            }
            loading_ = false;
            dirty_ = false;
            SyncCurrentTabTitleHint();
            UpdateStatusBar();
            RefreshGutter();
            if (wysiwyg_) {
              has_pending_tab_markdown_ = false;
              pending_tab_markdown_.clear();
              web_.SetMarkdown(b.body, NoteBaseDir());
            }
            RebuildTabControl();
          }
          ++updated;
          continue;
        }
        // Edited since the fetch started — keep the user's version instead of
        // clobbering it with the cloud copy. Two independent guards:
        //   1) file fingerprint taken at fetch start (covers edits made in a
        //      different, now-inactive tab that were autosaved meanwhile);
        //   2) active tab's dirty flag (covers unsaved edits not yet on disk).
        const bool active_dirty =
            _wcsicmp(path_.c_str(), b.path.c_str()) == 0 && dirty_;
        bool local_changed = (b.local_mtime == 0);
        if (!b.path.empty() && b.local_mtime != 0) {
          WIN32_FILE_ATTRIBUTE_DATA now{};
          if (!GetFileAttributesExW(b.path.c_str(), GetFileExInfoStandard,
                                    &now)) {
            local_changed = true;  // deleted / renamed while fetching
          } else {
            const ULONGLONG size =
                (static_cast<ULONGLONG>(now.nFileSizeHigh) << 32) |
                now.nFileSizeLow;
            const ULONGLONG mtime =
                (static_cast<ULONGLONG>(now.ftLastWriteTime.dwHighDateTime)
                 << 32) |
                now.ftLastWriteTime.dwLowDateTime;
            local_changed = size != b.local_size || mtime != b.local_mtime;
          }
        }
        if (active_dirty || local_changed) {
          ++skipped_conflict;  // local version kept; cloud not overwritten
          continue;
        }
        if (AtomicWriteUtf8File(b.path, NarrowUtf8(b.body), false)) {
          if (_wcsicmp(path_.c_str(), b.path.c_str()) == 0) {
            RememberDiskFingerprint(b.path);
          } else {
            RefreshTabDiskBaseline(b.path);
          }
          RememberOnlineBody(b.note_id, b.title, b.body);
          ++updated;
          if (_wcsicmp(path_.c_str(), b.path.c_str()) == 0) {
            const MdTitleBody parts = SplitMarkdownTitleBody(b.body);
            loading_ = true;
            ApplyNativeTitleFromMarkdown(b.body);
            if (edit_) {
              const std::wstring& edit_text =
                  (wysiwyg_ && title_edit_) ? parts.body : b.body;
              SetWindowTextW(edit_, edit_text.c_str());
            }
            loading_ = false;
            dirty_ = false;
            SyncCurrentTabTitleHint();
            if (wysiwyg_) {
              has_pending_tab_markdown_ = false;
              pending_tab_markdown_.clear();
              web_.SetMarkdown(b.body, NoteBaseDir());
            }
            RebuildTabControl();
          }
        }
      }
      delete res;
      SaveNoteCloudSync(cloud_sync_);
      RebuildSidebar();
      PushLibraryRailState(false);
      if (status_) {
        std::wstring status_msg =
            L"已从云端同步 " + std::to_wstring(updated) + L" 个文件";
        if (skipped_conflict > 0) {
          status_msg += L"；" + std::to_wstring(skipped_conflict) +
                        L" 个因本地有未同步修改而保留本地版本";
        }
        SetWindowTextW(status_, status_msg.c_str());
      }
      return 0;
    }
    case kMsgPandocExportDone: {
      std::unique_ptr<PandocExportDone> res(
          reinterpret_cast<PandocExportDone*>(lparam));
      UpdateStatusBar();
      if (!res) return 0;
      const DWORD attr = GetFileAttributesW(res->dst.c_str());
      if (!res->started || res->timed_out || res->exit_code != 0 ||
          attr == INVALID_FILE_ATTRIBUTES ||
          (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        const std::wstring err_msg =
            res->timed_out ? Tr("notes_pandoc_timeout")
                           : Tr("notes_pandoc_failed");
        MistAlert(hwnd_, L"导出", err_msg.c_str(), MistMsgTone::Danger);
        return 0;
      }
      WIN32_FILE_ATTRIBUTE_DATA fad{};
      GetFileAttributesExW(res->dst.c_str(), GetFileExInfoStandard, &fad);
      const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) |
                           fad.nFileSizeLow;
      if (sz == 0) {
        MistAlert(hwnd_, L"导出", Tr("notes_pandoc_empty").c_str(),
                  MistMsgTone::Danger);
        return 0;
      }
      ShellExecuteW(nullptr, L"open", res->dst.c_str(), nullptr, nullptr,
                    SW_SHOWNORMAL);
      return 0;
    }
    case kMsgAccountSessionExpired: {
      // 401 已证明会话失效并清本地凭据（手动登出不会走到这里）：
      // 统一 toast 引导重新登录，并把三态展示刷回未登录。
      // 若期间已重新登录（过期回调与新登录竞态），不误报。
      if (!VaultHttpLoggedIn()) {
        const std::wstring prev_account =
            last_session_logged_in_
                ? NoteCloudNormalizeAccount(last_session_login_)
                : std::wstring();
        last_session_init_ = true;
        last_session_logged_in_ = false;
        last_session_login_.clear();
        ++session_epoch_;
        // 与跨进程登出同口径：关在线页签（dirty 先救援）、清在线
        // 缓存，不留旧账号正文（本进程触发的 401 广播会被自身 PID
        // 过滤，不会走广播路径）。
        close_online_tabs(prev_account);
        last_deleted_cloud_ = DeletedCloudNote{};
        // 401 不清推送队列（与 worker 注释统一）：条目已按账号隔离，
        // 重新登录原账号后自动续传；手动退出才清队列。
        ClearAllOnlineDiskCache();
        library_online_cache_.clear();
        online_body_cache_.clear();
        pending_online_load_ids_.clear();
        online_load_failed_ids_.clear();
        library_online_stale_ = true;
        library_list_loaded_once_ = false;
        if (sidebar_account_) {
          InvalidateRect(sidebar_account_, nullptr, TRUE);
        }
        PushLibraryRailState(false);
        RefreshAccountChrome();
        ShowToast(Tr("toast_account_session_expired"));
      }
      return 0;
    }
    case kMsgCloudPushDone: {
      UpdateStatusBar();  // 待同步→已同步，事件驱动不再靠周期 tick
      return 0;
    }
    case kMsgCloudPushFailed: {
      // A cloud push attempt failed (network / expired session). The worker
      // already re-queued the batch and will retry; this only makes the
      // divergence visible so the user is not told everything synced.
      if (status_) {
        SetWindowTextW(status_, L"云端同步失败，稍后自动重试…");
      }
      ShowToast(L"云笔记上传失败，将在稍后自动重试");
      return 0;
    }
    case WM_APP + 97: {
      // Cloud conflict: remote kept, our edit saved as「（冲突副本）」.
      if (status_) {
        SetWindowTextW(status_,
                       L"云端已有更新版本：你的修改已另存为冲突副本");
      }
      ShowToast(L"检测到云端冲突：已保留云端版本，你的修改另存为冲突副本");
      library_online_stale_ = true;
      PushLibraryRailState(true);
      if (VaultHttpLoggedIn()) {
        // 拉取云端最新正文刷新本地缓存与 base_hash，避免后续每次保存重复制造冲突副本。
        SyncRefreshFromCloud();
      }
      return 0;
    }
    case kMsgCloudDeleteFailed: {
      // Cloud delete failed after the row/tab was removed locally. Tell the
      // user and re-pull the cloud list so the still-existing note reappears
      // instead of vanishing then silently coming back on the next refresh.
      // 说清楚是"没删掉"而不是"正在刷新"，否则用户会以为刷新能把它去掉。
      ShowToast(L"云端删除失败：笔记仍在云端，已刷新列表");
      if (VaultHttpLoggedIn()) {
        SyncRefreshFromCloud();
      }
      return 0;
    }
    case WM_APP + 95: {
      // A cloud note image finished downloading; only refresh if this note is
      // still active, and reload broken <img> elements in-place without wiping
      // unsaved WYSIWYG keystrokes or jumping the caret.
      const int loaded_note_id = static_cast<int>(wparam);
      if (loaded_note_id > 0) {
        int active_note_id = 0;
        if (IsOnlineNotePath(path_)) {
          active_note_id = OnlineNoteIdFromPath(path_);
        } else if (const NoteCloudLink* lnk =
                       FindNoteCloudLink(cloud_sync_, path_);
                   lnk && lnk->sync && lnk->note_id > 0) {
          active_note_id = lnk->note_id;
        }
        if (active_note_id != loaded_note_id) {
          return 0;
        }
      }
      if (preview_) {
        UpdatePreview();
      }
      if (wysiwyg_ && web_.Ready()) {
        web_.SetAssetBaseDir(NoteBaseDir());
        web_.ReloadBrokenImages();
      }
      return 0;
    }
    case WM_APP + 96: {
      // WYSIWYG 图片插件请求打开原生本地图片选择框。
      InsertImageFromFile();
      return 0;
    }
    case WM_APP + 88: {
      auto* deleted_ids = reinterpret_cast<std::vector<int>*>(lparam);
      if (deleted_ids) {
        if (!deleted_ids->empty()) {
          std::set<int> del_set(deleted_ids->begin(), deleted_ids->end());
          cloud_sync_.pending_deletes.erase(
              std::remove_if(cloud_sync_.pending_deletes.begin(),
                             cloud_sync_.pending_deletes.end(),
                             [&del_set](const NoteCloudPendingDelete& d) {
                               return del_set.count(d.note_id) > 0 &&
                                      NoteCloudPendingDeleteUsableForCurrent(d);
                             }),
              cloud_sync_.pending_deletes.end());
          cloud_sync_.links.erase(
              std::remove_if(cloud_sync_.links.begin(),
                             cloud_sync_.links.end(),
                             [&del_set](const NoteCloudLink& L) {
                               return !L.sync && del_set.count(L.note_id) > 0 &&
                                      L.account == NoteCloudCurrentAccount();
                             }),
              cloud_sync_.links.end());
          SaveNoteCloudSync(cloud_sync_);
        }
        delete deleted_ids;
      }
      return 0;
    }
    case WM_APP + 89: {
      // Online note body fetched on a worker (see Load()).
      if (wparam == 2) {
        // Stale-for-local-version: lparam 是整数 note_id 而非堆指针，必须在 unique_ptr 之前处理。
        const int note_id = static_cast<int>(lparam);
        if (note_id > 0) {
          pending_online_load_ids_.erase(note_id);
        }
        return 0;
      }
      std::unique_ptr<OnlineLoadResult> res(
          reinterpret_cast<OnlineLoadResult*>(lparam));
      if (!res || res->note.id <= 0) {
        return 0;
      }
      VaultHttpNote* n = &res->note;
      pending_online_load_ids_.erase(n->id);
      // 应用前双校验（F2-1）：worker 已查过一次，投递到 UI 处理
      // 之间仍可能登出/换号；代次或账号任一不一致整篇丢弃，
      // 不写缓存、不渲染、不拉图片。
      if (!VaultHttpLoggedIn() ||
          VaultHttpSessionGeneration() != res->expected.generation ||
          NoteCloudCurrentAccount() !=
              NoteCloudNormalizeAccount(res->expected.account)) {
        return 0;
      }
      if (wparam == 0) {
        // 若已有本地磁盘缓存则不阻止保存，仅轻提示当前为离线缓存。
        const bool has_cached = online_body_cache_.count(n->id) > 0;
        if (!has_cached) {
          online_load_failed_ids_.insert(n->id);
        }
        if (status_ && IsOnlineNotePath(path_) && OnlineNoteIdFromPath(path_) == n->id) {
          SetWindowTextW(
              status_,
              has_cached
                  ? L"云端同步暂时不可用，当前显示本地缓存"
                  : L"云端笔记加载失败，请检查网络或登录状态（已禁止保存以免覆盖云端正文）");
        }
        return 0;
      }
      online_load_failed_ids_.erase(n->id);
      std::wstring effective_title = n->title;
      if (IsGenericUntitledTitle(effective_title)) {
        for (const auto& ln : library_online_cache_) {
          if (ln.id == n->id && !IsGenericUntitledTitle(ln.title)) {
            effective_title = ln.title;
            break;
          }
        }
      } else {
        for (auto& ln : library_online_cache_) {
          if (ln.id == n->id) {
            ln.title = effective_title;
            break;
          }
        }
      }
      std::wstring wide =
          ReconcileOnlineMarkdownTitle(n->body, effective_title);
      if (!IsGenericUntitledTitle(effective_title)) {
        const std::wstring norm_p =
            NormalizePathKey(OnlineNotePathFromId(n->id));
        EnsureTabStates();
        bool hint_updated = false;
        for (size_t i = 0; i < tab_paths_.size() && i < tab_states_.size();
             ++i) {
          if (_wcsicmp(NormalizePathKey(tab_paths_[i]).c_str(),
                       norm_p.c_str()) == 0 &&
              IsGenericUntitledTitle(tab_states_[i].title_hint)) {
            tab_states_[i].title_hint = effective_title;
            hint_updated = true;
          }
        }
        if (hint_updated) {
          SchedulePersistTabs();
          RebuildTabControl();
        }
      }
      const bool is_active_note =
          IsOnlineNotePath(path_) && OnlineNoteIdFromPath(path_) == n->id;
      std::wstring cur_plain = is_active_note ? CurrentPlainText() : L"";
      bool is_placeholder =
          LooksLikeEmptyMarkdownSeed(cur_plain) || cur_plain.empty();
      if (is_active_note && !is_placeholder) {
        std::wstring trimmed = cur_plain;
        while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();
        while (!trimmed.empty() && iswspace(trimmed.front())) trimmed.erase(trimmed.begin());
        if (trimmed == L"#" || trimmed == (L"# " + n->title) || trimmed == (L"#" + n->title)) {
          is_placeholder = true;
        }
      }
      if (is_active_note && dirty_ && !is_placeholder) {
        // 用户已在本地缓存基础上做了编辑，不覆盖内存/磁盘缓存与编辑器。
        return 0;
      }
      RememberOnlineBody(n->id, effective_title, wide, res->expected.account);
      // Cloud bodies reference assets/... but the binaries never left the
      // local library. Gather them before the WebView renders this body.
      MaterializeOnlineNoteAssets(hwnd_, n->id, wide, res->expected);
      if (!is_active_note) {
        return 0;
      }
      // 若磁盘缓存与云端最新版本完全一致，直接跳过重绘（零闪烁、不跳光标）。
      if (cur_plain == wide) {
        UpdateStatusBar();
        return 0;
      }
      const MdTitleBody parts = SplitMarkdownTitleBody(wide);
      text_enc_ = TextFileEncoding::Utf8;
      loading_ = true;
      ApplyNativeTitleFromMarkdown(wide);
      if (edit_) {
        const std::wstring& edit_text =
            (wysiwyg_ && title_edit_) ? parts.body : wide;
        SetWindowTextW(edit_, edit_text.c_str());
      }
      loading_ = false;
      dirty_ = false;
      SyncCurrentTabTitleHint();
      UpdateStatusBar();
      RefreshGutter();
      if (wysiwyg_) {
        has_pending_tab_markdown_ = false;
        pending_tab_markdown_.clear();
        web_.SetMarkdown(wide, NoteBaseDir());
      }
      RebuildTabControl();
      return 0;
    }
    case WM_APP + 60:
      if (pending_goto_line_ >= 0) {
        if (MarkdownSourceActive() &&
            (has_pending_tab_markdown_ || web_.IsApplyingSet())) {
          // The page is still applying the new document (set is deferred via
          // WM_APP+83): keep the target line and jump from on_document_ready so
          // it lands on the new doc instead of the outgoing one.
          return 0;
        }
        const int line = pending_goto_line_;
        pending_goto_line_ = -1;
        if (MarkdownSourceActive()) {
          web_.SourceCommand(L"gotoLineSelect", std::wstring(L"{\"line\":") +
                                                    std::to_wstring(line) + L"}");
        } else {
          GotoLine(line);
          if (edit_) {
            const LRESULT start =
                SendMessageW(edit_, EM_LINEINDEX, static_cast<WPARAM>(line), 0);
            if (start >= 0) {
              const LRESULT len = SendMessageW(
                  edit_, EM_LINELENGTH, static_cast<WPARAM>(start), 0);
              CHARRANGE cr{};
              cr.cpMin = static_cast<LONG>(start);
              cr.cpMax = static_cast<LONG>(start + (std::max)(LRESULT{0}, len));
              SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
              SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
            }
          }
        }
      }
      return 0;
    case WM_TIMER:
      if (wparam == kPreviewTimer) {
        KillTimer(hwnd_, kPreviewTimer);
        UpdatePreview();
        return 0;
      }
      if (wparam == kScrollTimer) {
        KillTimer(hwnd_, kScrollTimer);
        SyncEditToPreview();
        return 0;
      }
      if (wparam == kSidebarSearchTimer) {
        KillTimer(hwnd_, kSidebarSearchTimer);
        // Title filter only — reuse online cache, no network.
        PushLibraryRailState(false);
        return 0;
      }
      if (wparam == kOutlineTimer) {
        KillTimer(hwnd_, kOutlineTimer);
        RebuildOutline();
        return 0;
      }
      if (wparam == kStatusTimer) {
        // 事件驱动（F2-16）：UpdateStatusBar 末尾按 volatile 窗口
        // 自行重设 800ms 或 KillTimer，这里不再无条件续表。隐藏/
        // 最小化时不更新也不续表，恢复显示的事件路径会刷新。
        if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
          UpdateStatusBar();
        } else {
          KillTimer(hwnd_, kStatusTimer);
        }
        return 0;
      }
      if (wparam == kPersistTabsTimer) {
        PersistTabs();
        return 0;
      }
      if (wparam == kLibraryRailPushTimer) {
        KillTimer(hwnd_, kLibraryRailPushTimer);
        PushLibraryRailState(false);
        return 0;
      }
      if (wparam == kAutoSaveTimer) {
        KillTimer(hwnd_, kAutoSaveTimer);
        // Idle autosave. Only touch the cloud when the tab is actually dirty
        // and fully loaded — an online note whose body is still in flight (or
        // failed to load) must not be written back, which Save() already
        // guards via pending_online_load_ids_ / online_load_failed_ids_.
        if (dirty_ && !loading_ && !path_.empty()) {
          SaveAsync(wysiwyg_, /*push_cloud=*/true);
        }
        return 0;
      }
      if (wparam == kPersistViewTimer) {
        KillTimer(hwnd_, kPersistViewTimer);
        PersistViewSettings();
        return 0;
      }
      if (wparam == kSyncFilenameTimer) {
        KillTimer(hwnd_, kSyncFilenameTimer);
        SyncFilenameToTitle();
        return 0;
      }
      if (wparam == kGutterTimer) {
        KillTimer(hwnd_, kGutterTimer);
        RefreshGutter();
        return 0;
      }
      if (wparam == kTitleSyncTimer) {
        KillTimer(hwnd_, kTitleSyncTimer);
        SyncCurrentTabTitleHint();
        PushNativeTitleToWeb();  // WYSIWYG host title (no-op in markdown mode)
        // Update only this tab's rail row label. A full PushLibraryRailState
        // re-enumerates the library + stats every file + rebuilds the whole
        // rail innerHTML — far too heavy to run on every title keystroke burst.
        if (library_web_.Host() && IsWindowVisible(library_web_.Host())) {
          UpdateLibraryRailTitleOnly(path_);
        }
        return 0;
      }
      return 0;
    case WM_CLOSE:
      if (!ConfirmCloseAll()) {
        return 0;  // unsaved edits kept; window stays open
      }
      if (hwnd_ && IsWindowVisible(hwnd_)) {
        ShowWindow(hwnd_, SW_HIDE);
      }
      if (quit_on_close_) {
        DestroyWindow(hwnd_);
      }
      return 0;
    case WM_DESTROY:
      if (hwnd_) {
        RevokePathDropTarget(hwnd_);
        SetClassLongPtrW(hwnd_, GCLP_HBRBACKGROUND,
                         reinterpret_cast<LONG_PTR>(GetStockObject(WHITE_BRUSH)));
      }
      hwnd_ = nullptr;
      Destroy();
      if (quit_on_close_) {
        PostQuitMessage(0);
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}


// --- restored: these definitions were accidentally dropped when the login
// dialog was rewritten; see the commit message for details. ---
void NotesWindow::Present() {
  if (!hwnd_) {
    return;
  }
  if (toast_) {
    Show();
    return;
  }
  ShowWindow(hwnd_, SW_SHOWMAXIMIZED);
  BringWindowToTop(hwnd_);
  // Windows foreground lock: a background process (file association / shell
  // "Open with") calling SetForegroundWindow directly is often ignored. Attach
  // to the foreground thread briefly so the window actually pops up.
  HWND fg = GetForegroundWindow();
  DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
  DWORD my_tid = GetCurrentThreadId();
  const bool attached = fg_tid && fg_tid != my_tid &&
                        AttachThreadInput(my_tid, fg_tid, TRUE);
  SetForegroundWindow(hwnd_);
  if (attached) {
    AttachThreadInput(my_tid, fg_tid, FALSE);
  }
  SetFocus(hwnd_);
  LayoutClient();
  // Do NOT force a reload here: Present() runs on every activation (tray click,
  // --focus), and force_reload re-pushes the whole document through
  // setMarkdown() → replaceAll(), which drops ProseMirror undo history,
  // selection and scroll position. Only a tab/path change needs the reload.
  EnsureMarkdownEditor(false);
  UpdateWindow(hwnd_);
  FocusActiveEditor(true);
}

bool NotesWindow::ConfirmCloseAll() {
  if (in_elevated_save_) {
    PersistTabs();
    PersistViewSettings();
    return true;
  }
  // Notepad++ style: close autosaves unsaved edits; clean tabs stay untouched.
  if (dirty_) {
    if (!path_.empty()) {
      Save(true);
    } else if (edit_) {
      path_ = MakeNewNotePath();
      if (tab_index_ >= 0 &&
          tab_index_ < static_cast<int>(tab_paths_.size())) {
        tab_paths_[static_cast<size_t>(tab_index_)] = path_;
      } else {
        tab_paths_.push_back(path_);
        tab_index_ = static_cast<int>(tab_paths_.size()) - 1;
      }
      Save(true);
    }
  }
  if (dirty_) {
    // Save did not complete (pull timeout, encode/write failure): closing
    // would discard the edits. Only proceed on explicit discard; the
    // caller keeps the window open when this returns false (AUDIT2/3).
    if (!MistConfirm(hwnd_, L"未保存的修改",
                     L"当前笔记未能保存（见状态栏/提示）。\n"
                     L"仍要关闭并丢弃未保存的修改吗？",
                     MistMsgTone::Warn)) {
      PersistTabs();
      PersistViewSettings();
      return false;
    }
    dirty_ = false;
    dirty_since_ = 0;
  }
  PersistTabs();
  PersistViewSettings();
  return true;
}

void NotesWindow::InsertTemplate() {
  EnsureSourceEditForFormat();
  if (!edit_) {
    return;
  }
  const wchar_t* tpl =
      L"\r\n---\r\n# 笔记\r\n\r\n- 要点：\r\n- 待办：\r\n- 链接：\r\n";
  if (MarkdownSourceActive()) {
    web_.SourceCommand(L"insert",
                       std::wstring(L"{\"text\":\"\\n---\\n# 笔记\\n\\n- 要点：\\n- 待办：\\n- 链接：\\n\"}"));
    return;
  }
  if (wysiwyg_ && PathLooksMarkdown()) {
    web_.EvalScript(
        L"try{var api=window.__desknoteGetEditorApi&&window.__desknoteGetEditorApi();"
        L"if(api)api.insertText(\"\\n---\\n# 笔记\\n\\n- 要点：\\n- 待办：\\n- 链接：\\n\");}"
        L"catch(e){}");
    return;
  }
  SendMessageW(edit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(tpl));
  MarkDirty();
}

void NotesWindow::OpenFileDialog() {
  const size_t kCap = 32768;
  std::vector<wchar_t> buf(kCap, L'\0');
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFilter =
      L"文本与代码\0*.md;*.txt;*.markdown;*.log;*.json;*.xml;*.yml;*.yaml;*.csv;"
      L"*.py;*.js;*.ts;*.tsx;*.css;*.html;*.htm;*.c;*.cpp;*.h;*.hpp;*.java;"
      L"*.cs;*.go;*.rs;*.rb;*.php;*.sql;*.sh;*.bash;*.ps1;*.bat;*.cmd;*.ini;"
      L"*.toml;*.cfg;*.conf;*.env;*.properties\0"
      L"所有文件\0*.*\0";
  ofn.lpstrFile = buf.data();
  ofn.nMaxFile = static_cast<DWORD>(kCap);
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT |
              OFN_EXPLORER | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&ofn)) {
    return;
  }
  std::vector<std::wstring> paths;
  if (ofn.nFileOffset > 0 && buf[ofn.nFileOffset - 1] == L'\0') {
    const std::wstring dir = buf.data();
    const wchar_t* q = buf.data() + ofn.nFileOffset;
    while (*q) {
      const std::wstring name = q;
      paths.push_back(dir + L"\\" + name);
      q += name.size() + 1;
    }
  } else {
    paths.push_back(buf.data());
  }
  if (!paths.empty()) {
    OpenPaths(paths);
  }
}

void NotesWindow::OpenNotesFolder() {
  // Prefer folder of the active tab (Python resolve_openable_notes_folder).
  std::wstring dir;
  if (!path_.empty()) {
    const DWORD attr = GetFileAttributesW(path_.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
      const size_t slash = path_.find_last_of(L"\\/");
      if (slash != std::wstring::npos) {
        dir = path_.substr(0, slash);
      }
    } else if (attr != INVALID_FILE_ATTRIBUTES) {
      dir = path_;
    }
  }
  if (dir.empty()) {
    dir = NotesLibraryDir(true);
  }
  CreateDirectoryW(dir.c_str(), nullptr);
  ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void NotesWindow::ShowHelp() { ShowDeskNoteHelp(hwnd_); }

void NotesWindow::ToggleSidebar() {
  sidebar_visible_ = !sidebar_visible_;
  if (menu_) {
    CheckMenuItem(menu_, kMenuSidebar,
                  MF_BYCOMMAND | (sidebar_visible_ ? MF_CHECKED : MF_UNCHECKED));
  }
  if (sidebar_visible_) {
    RebuildSidebar();
  }
  LayoutClient();
  PersistViewSettings();
}
