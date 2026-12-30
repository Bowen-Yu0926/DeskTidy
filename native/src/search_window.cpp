#include "search_window.h"

#include "display_geom.h"
#include "i18n.h"
#include "icon_actions.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "shell_context_menu.h"
#include "ui_theme.h"
#include "fence_style.h"
#include "theme_surface.h"
#include "tool_paths.h"
#include "webview_guard.h"

#include <ShlObj.h>
#include <Shellapi.h>
#include <exdisp.h>
#include <shlwapi.h>

#include <objbase.h>
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <thread>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::Callback;

namespace {
constexpr wchar_t kClass[] = L"DeskTidyNativeSearch";
constexpr wchar_t kHostClass[] = L"DeskTidyNativeSearchWeb";
constexpr int kPanelW = 680;
constexpr int kPanelH = 580;
constexpr UINT kMsgSearchUi = WM_APP + 81;
constexpr UINT kTimerDebounce = 1;
constexpr UINT kDebounceMs = 180;

struct SearchUiMsg {
  unsigned gen = 0;
  int pct = 0;
  bool done = false;
  std::wstring status;
  std::vector<std::wstring> items;
  std::vector<SearchWindow::ResultMeta> meta;  // 与 items 等长
};

// 在搜索线程 stat 一条结果（大小/修改时间/目录）。失败返回未知值，
// 前端隐藏对应 meta，不阻塞结果展示。
SearchWindow::ResultMeta StatResultMeta(const std::wstring& path) {
  SearchWindow::ResultMeta m;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    return m;
  }
  m.is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (!m.is_dir) {
    m.size = (static_cast<int64_t>(fad.nFileSizeHigh) << 32) |
             static_cast<int64_t>(fad.nFileSizeLow);
  }
  const int64_t ft = (static_cast<int64_t>(fad.ftLastWriteTime.dwHighDateTime)
                      << 32) |
                     static_cast<int64_t>(fad.ftLastWriteTime.dwLowDateTime);
  if (ft > 116444736000000000LL) {
    m.mtime = (ft - 116444736000000000LL) / 10000000LL;
  }
  return m;
}

// Resolve a clicked result to a path in the CURRENT results list.
// The click carries both index and the path shown at click time; a
// refresh interleaving with the click can shift indices, so index alone
// could open a different file. Accept only if the clicked path is still
// in the current results (at the clicked index or, after a reorder, at
// its new index — open by path); otherwise reject instead of guessing.
// An empty expected path (stale page that only sends index) is rejected.
std::wstring ResolveClickedResult(const std::vector<std::wstring>& results,
                                  int index,
                                  const std::wstring& expected_path) {
  if (expected_path.empty()) {
    return {};
  }
  if (index >= 0 && index < static_cast<int>(results.size()) &&
      _wcsicmp(results[static_cast<size_t>(index)].c_str(),
               expected_path.c_str()) == 0) {
    return results[static_cast<size_t>(index)];
  }
  for (const auto& path : results) {
    if (_wcsicmp(path.c_str(), expected_path.c_str()) == 0) {
      return path;
    }
  }
  return {};
}

// items JSON：[{p,s,m,d}]，meta 缺失时 s=-1/m=0/d=false。
std::wstring ItemsJson(const std::vector<std::wstring>& items,
                       const std::vector<SearchWindow::ResultMeta>& meta);

struct TypeGroup {
  const wchar_t* id;
  const wchar_t* const* exts;
  size_t count;
};

constexpr const wchar_t* kWordExts[] = {L"doc", L"docx"};
constexpr const wchar_t* kExcelExts[] = {L"xls", L"xlsx", L"csv"};
constexpr const wchar_t* kPptExts[] = {L"ppt", L"pptx"};
constexpr const wchar_t* kPdfExts[] = {L"pdf"};
constexpr const wchar_t* kMdExts[] = {L"md", L"markdown"};
constexpr const wchar_t* kImageExts[] = {L"png", L"jpg", L"jpeg", L"gif",
                                         L"webp", L"bmp", L"ico"};
constexpr const wchar_t* kVideoExts[] = {L"mp4", L"mkv", L"avi", L"mov",
                                         L"wmv", L"webm", L"flv", L"m4v"};

constexpr TypeGroup kTypeGroups[] = {
    {L"word", kWordExts, sizeof(kWordExts) / sizeof(kWordExts[0])},
    {L"excel", kExcelExts, sizeof(kExcelExts) / sizeof(kExcelExts[0])},
    {L"ppt", kPptExts, sizeof(kPptExts) / sizeof(kPptExts[0])},
    {L"pdf", kPdfExts, sizeof(kPdfExts) / sizeof(kPdfExts[0])},
    {L"md", kMdExts, sizeof(kMdExts) / sizeof(kMdExts[0])},
    {L"image", kImageExts, sizeof(kImageExts) / sizeof(kImageExts[0])},
    {L"video", kVideoExts, sizeof(kVideoExts) / sizeof(kVideoExts[0])},
};

bool IsKnownTypeId(const std::wstring& id) {
  for (const auto& g : kTypeGroups) {
    if (_wcsicmp(g.id, id.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

std::wstring ExtOfName(const std::wstring& name) {
  const size_t dot = name.find_last_of(L'.');
  if (dot == std::wstring::npos || dot + 1 >= name.size()) {
    return {};
  }
  std::wstring ext = name.substr(dot + 1);
  for (auto& c : ext) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  return ext;
}

bool ExtAllowed(const std::wstring& name,
                const std::unordered_set<std::wstring>* allowed) {
  if (!allowed || allowed->empty()) {
    return true;
  }
  return allowed->count(ExtOfName(name)) > 0;
}

// Parse JSON top-level string-array field: "types":["word","pdf"] / "drives":["C","D"]
// 跳过字符串字面量，防止搜索关键词本身包含 "drives" / "types" 时误命中。
std::vector<std::wstring> ParseJsonStringArray(const std::wstring& json,
                                               const wchar_t* key,
                                               bool types_only) {
  std::vector<std::wstring> out;
  if (!key) {
    return out;
  }
  const size_t key_len = wcslen(key);
  size_t arr_pos = std::wstring::npos;
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const wchar_t c = json[i];
    if (c == L'{' || c == L'[') {
      ++depth;
    } else if (c == L'}' || c == L']') {
      --depth;
    } else if (c == L'"') {
      const size_t s = i + 1;
      size_t e = s;
      bool esc = false;
      while (e < json.size() && json[e] != L'"') {
        if (json[e] == L'\\' && e + 1 < json.size()) {
          esc = true;
          e += 2;
        } else {
          ++e;
        }
      }
      if (e >= json.size()) break;
      size_t after = e + 1;
      while (after < json.size() &&
             (json[after] == L' ' || json[after] == L'\t' ||
              json[after] == L'\r' || json[after] == L'\n')) {
        ++after;
      }
      if (depth == 1 && !esc && after < json.size() && json[after] == L':' &&
          (e - s) == key_len && json.compare(s, key_len, key) == 0) {
        size_t vp = after + 1;
        while (vp < json.size() &&
               (json[vp] == L' ' || json[vp] == L'\t' ||
                json[vp] == L'\r' || json[vp] == L'\n')) {
          ++vp;
        }
        if (vp < json.size() && json[vp] == L'[') {
          arr_pos = vp;
        }
        break;
      }
      i = e;
    }
  }
  if (arr_pos == std::wstring::npos) {
    return out;
  }
  size_t i = arr_pos + 1;
  while (i < json.size()) {
    while (i < json.size() &&
           (json[i] == L' ' || json[i] == L'\t' || json[i] == L'\r' ||
            json[i] == L'\n' || json[i] == L',')) {
      ++i;
    }
    if (i >= json.size() || json[i] == L']') {
      break;
    }
    if (json[i] != L'"') {
      break;
    }
    ++i;
    std::wstring val;
    while (i < json.size() && json[i] != L'"') {
      if (json[i] == L'\\' && i + 1 < json.size()) {
        ++i;
      }
      val.push_back(json[i++]);
    }
    if (!val.empty() && (!types_only || IsKnownTypeId(val))) {
      out.push_back(val);
    }
    if (i < json.size() && json[i] == L'"') {
      ++i;
    }
  }
  return out;
}

bool NameContainsToken(const std::wstring& name, const std::wstring& token) {
  if (token.empty()) {
    return true;
  }
  for (size_t i = 0; i + token.size() <= name.size(); ++i) {
    bool ok = true;
    for (size_t j = 0; j < token.size(); ++j) {
      wchar_t a = name[i + j];
      wchar_t b = token[j];
      if (a >= L'A' && a <= L'Z') {
        a = static_cast<wchar_t>(a - L'A' + L'a');
      }
      if (b >= L'A' && b <= L'Z') {
        b = static_cast<wchar_t>(b - L'A' + L'a');
      }
      if (a != b) {
        ok = false;
        break;
      }
    }
    if (ok) {
      return true;
    }
  }
  return false;
}

bool NameContains(const std::wstring& name, const std::wstring& needle) {
  // Everything/Windows Search style: whitespace-separated terms are ANDed,
  // order-independent ("报告 2024" matches 2024年度报告). A single term keeps
  // the original substring behaviour.
  size_t pos = 0;
  bool any = false;
  while (pos < needle.size()) {
    while (pos < needle.size() && (needle[pos] == L' ' || needle[pos] == L'\t')) {
      ++pos;
    }
    if (pos >= needle.size()) {
      break;
    }
    size_t end = needle.find_first_of(L" \t", pos);
    if (end == std::wstring::npos) {
      end = needle.size();
    }
    const std::wstring token = needle.substr(pos, end - pos);
    if (!NameContainsToken(name, token)) {
      return false;
    }
    any = true;
    pos = end;
  }
  return any || needle.empty();
}

// Native-walk bookkeeping (AUDIT7 F3): a per-root time budget so a
// whole-drive fallback cannot spin for minutes, plus a count of
// directories skipped for lack of permission so the status line can
// say the result may be incomplete instead of presenting it as full.
struct WalkStats {
  ULONGLONG deadline_tick = 0;  // GetTickCount64 deadline, 0 = none
  int no_access_dirs = 0;
  bool timed_out = false;
};

void SearchRecursive(const std::wstring& dir, const std::wstring& needle,
                     std::vector<std::wstring>* out, int* budget, int depth,
                     int max_depth, bool include_hidden,
                     const std::unordered_set<std::wstring>* allowed_exts,
                     const SearchWindow::SearchSharedState* state,
                     unsigned gen, WalkStats* stats) {
  if (!out || !budget || *budget <= 0 || needle.empty() || depth > max_depth ||
      !state || !state->alive.load() || state->gen.load() != gen) {
    return;
  }
  if (stats && stats->deadline_tick != 0 &&
      GetTickCount64() >= stats->deadline_tick) {
    stats->timed_out = true;
    return;
  }
  const std::wstring pattern = dir + L"\\*";
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    if (stats && GetLastError() == ERROR_ACCESS_DENIED) {
      ++stats->no_access_dirs;
    }
    return;
  }
  do {
    if (!state->alive.load() || state->gen.load() != gen) {
      break;
    }
    if (stats && stats->deadline_tick != 0 &&
        GetTickCount64() >= stats->deadline_tick) {
      stats->timed_out = true;
      break;
    }
    if (fd.cFileName[0] == L'.' &&
        (fd.cFileName[1] == L'\0' ||
         (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
      continue;
    }
    if (!include_hidden && (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) {
      continue;
    }
    const std::wstring name = fd.cFileName;
    const bool has_sep =
        !dir.empty() && (dir.back() == L'\\' || dir.back() == L'/');
    const std::wstring full = has_sep ? (dir + name) : (dir + L"\\" + name);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      // Never descend into reparse points (junctions/symlinks can
      // loop back to an ancestor and walk the same tree until the
      // depth cap, or escape the chosen root entirely) or SYSTEM
      // directories; the well-known system trees are skipped by name
      // at any level, as before (AUDIT7 F3).
      if (fd.dwFileAttributes &
          (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM)) {
        continue;
      }
      if (_wcsicmp(name.c_str(), L"Windows") == 0 ||
          _wcsicmp(name.c_str(), L"$Recycle.Bin") == 0 ||
          _wcsicmp(name.c_str(), L"AppData") == 0 ||
          _wcsicmp(name.c_str(), L"System Volume Information") == 0 ||
          _wcsicmp(name.c_str(), L"Recovery") == 0) {
        continue;
      }
      SearchRecursive(full, needle, out, budget, depth + 1, max_depth,
                      include_hidden, allowed_exts, state, gen, stats);
    } else if (NameContains(name, needle) && ExtAllowed(name, allowed_exts)) {
      out->push_back(full);
      --(*budget);
      if (*budget <= 0) {
        break;
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR path = nullptr;
  if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &path)) || !path) {
    return {};
  }
  std::wstring out = path;
  CoTaskMemFree(path);
  return out;
}

bool IsDriveRootPath(const std::wstring& p) {
  return p.size() == 3 && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
}

// 标准 Windows CommandLineToArgvW / Rust std::env::args 引号转义规则：
// 紧邻双引号或末尾引号前的 N 个连续反斜杠必须翻倍为 2N 个。
std::wstring QuoteCmdArg(const std::wstring& s) {
  std::wstring out = L"\"";
  size_t bs = 0;
  for (wchar_t c : s) {
    if (c == L'\\') {
      ++bs;
    } else if (c == L'"') {
      out.append(bs * 2 + 1, L'\\');
      out.push_back(L'"');
      bs = 0;
    } else {
      if (bs > 0) {
        out.append(bs, L'\\');
        bs = 0;
      }
      out.push_back(c);
    }
  }
  if (bs > 0) {
    out.append(bs * 2, L'\\');
  }
  out.push_back(L'"');
  return out;
}

std::vector<std::wstring> FdSearchRoots(
    const std::wstring& fd, const std::wstring& needle,
    const std::vector<std::wstring>& roots, int max_results, int max_depth,
    int threads, bool include_hidden,
    const std::vector<std::wstring>& exts,
    const SearchWindow::SearchSharedState* state, unsigned gen,
    bool* ran, bool* partial = nullptr) {
  std::vector<std::wstring> hits;
  if (ran) {
    *ran = false;
  }
  if (partial) {
    *partial = false;
  }
  if (fd.empty() || roots.empty() || needle.empty()) {
    return hits;
  }
  if (state && (!state->alive.load() || state->gen.load() != gen)) {
    return hits;
  }
  std::wstring cmd = L"\"" + fd + L"\" -F -i -a --max-results " +
                     std::to_wstring(max_results) + L" --max-depth " +
                     std::to_wstring(max_depth) + L" --threads " +
                     std::to_wstring(threads);
  if (include_hidden) {
    cmd += L" --hidden --no-ignore-vcs";
  }
  for (const auto& e : exts) {
    cmd += L" -e ";
    cmd += e;
  }
  cmd += L" -- ";
  cmd += QuoteCmdArg(needle);
  for (const auto& root : roots) {
    std::wstring path = root;
    if (IsDriveRootPath(path)) {
      path[2] = L'/';
    }
    cmd += L" ";
    cmd += QuoteCmdArg(path);
  }
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) {
    return hits;
  }
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = wr;
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(L'\0');
  if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    CloseHandle(wr);
    CloseHandle(rd);
    return hits;
  }
  if (ran) {
    *ran = true;
  }
  CloseHandle(wr);
  CloseHandle(pi.hThread);
  std::string utf8;
  char chunk[4096];
  bool canceled = false;
  bool timed_out = false;
  // Per-root wait budget (AUDIT7 F3): a hung fd (stuck network drive,
  // pathological tree) used to spin this loop forever, pinning the
  // search thread and leaving the UI in "searching" until the query
  // changed. On timeout the process is terminated; hits already
  // collected are kept and marked partial, and with no hits the
  // caller falls back to the time-budgeted native walk.
  const ULONGLONG deadline = GetTickCount64() + 20000;
  while (true) {
    if (state && (!state->alive.load() || state->gen.load() != gen)) {
      TerminateProcess(pi.hProcess, 0);
      canceled = true;
      break;
    }
    if (GetTickCount64() >= deadline) {
      TerminateProcess(pi.hProcess, 0);
      timed_out = true;
      break;
    }
    DWORD avail = 0;
    if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) {
      break;
    }
    if (avail == 0) {
      if (WaitForSingleObject(pi.hProcess, 15) != WAIT_TIMEOUT) {
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) &&
               avail > 0) {
          DWORD n = 0;
          const DWORD to_read =
              (std::min)(static_cast<DWORD>(sizeof(chunk)), avail);
          if (!ReadFile(rd, chunk, to_read, &n, nullptr) || !n) {
            break;
          }
          utf8.append(chunk, chunk + n);
        }
        break;
      }
      continue;
    }
    DWORD n = 0;
    const DWORD to_read = (std::min)(static_cast<DWORD>(sizeof(chunk)), avail);
    if (!ReadFile(rd, chunk, to_read, &n, nullptr) || !n) {
      break;
    }
    utf8.append(chunk, chunk + n);
  }
  DWORD exit_code = 0;
  bool exit_nonzero = false;
  if (!canceled) {
    WaitForSingleObject(pi.hProcess, 2000);
    if (GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code != 0) {
      exit_nonzero = true;
    }
  }
  CloseHandle(pi.hProcess);
  CloseHandle(rd);
  if (canceled) {
    return hits;
  }
  size_t pos = 0;
  while (pos < utf8.size()) {
    size_t eol = utf8.find('\n', pos);
    if (eol == std::string::npos) {
      eol = utf8.size();
    }
    std::string line = utf8.substr(pos, eol - pos);
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (!line.empty() && line.rfind("[fd ", 0) != 0 &&
        line.rfind("error:", 0) != 0) {
      const int wn =
          MultiByteToWideChar(CP_UTF8, 0, line.c_str(), -1, nullptr, 0);
      std::wstring wide(wn > 0 ? wn - 1 : 0, L'\0');
      if (wn > 1) {
        MultiByteToWideChar(CP_UTF8, 0, line.c_str(), -1, wide.data(), wn);
      }
      hits.push_back(std::move(wide));
    }
    pos = eol + 1;
  }
  // 扫描 C:\ 等根目录时 fd 遇到无权限系统目录会返回非零退出码但已产出全部有效结果；
  // 仅当既非零退出又无任何有效输出时才触发 native 回退。
  // Non-zero exit / timeout with hits already collected: keep them
  // and mark partial so the status line says the result may be
  // incomplete (AUDIT7 F3); with no hits, fall back to native.
  if ((exit_nonzero || timed_out) && hits.empty() && ran) {
    *ran = false;
  } else if ((exit_nonzero || timed_out) && partial) {
    *partial = true;
  }
  return hits;
}

// 搜索面 CSS 变量：mist/obsidian 骨架 + 预设表面派生（DESIGN 搜索框：
// 窗体底跟主题渐变抬 α 至 ≥232 保可读，输入框 plate 底，选中行
// accent 洗，关键词高亮 accent，结果文字 title/次级弱化）。
// accent 文字压 bg_mid 调整到 ≥4.5（云白 3.97 → 微压暗，其余原样）。
std::unordered_map<std::string, std::string> SearchCssVars(
    const FenceStylePreset* preset) {
  auto vars = UiThemeCssVars(CurrentUiTheme());
  if (!preset) {
    // 无预设回退也要补齐 A 精修变量，否则白字压浅 accent。
    vars["on-accent"] = "#FFFFFF";
    vars["mark-bg"] = "rgba(96, 140, 220, 0.28)";
    vars["tile-mix"] = "100%";
    return vars;
  }
  const theme_surface::Palette pal = theme_surface::Derive(*preset);
  const int alpha = (std::max)(pal.bubble_alpha, 232);
  vars["card"] = theme_surface::Rgba(pal.bg_top, alpha);
  vars["hover"] = theme_surface::Rgba(pal.bg_mid, alpha);
  vars["row-hover"] = vars["hover"];
  vars["bg"] = theme_surface::Rgba(pal.bg_bottom, alpha);
  vars["content"] = theme_surface::Rgba(pal.bg_mid, alpha);
  vars["window"] = theme_surface::Rgba(pal.bg_bottom, alpha);
  const std::string plate = theme_surface::Rgba(
      theme_surface::RgbOf(pal.plate),
      (std::max)(theme_surface::AlphaOf(pal.plate), 70));
  vars["row"] = plate;
  vars["chip"] = plate;
  vars["card-sub"] = plate;
  const std::string border = theme_surface::Rgba(
      theme_surface::RgbOf(pal.edge),
      (std::max)(theme_surface::AlphaOf(pal.edge), 90));
  vars["border"] = border;
  vars["border-strong"] = border;
  vars["border-hover"] = border;
  vars["text"] = theme_surface::Hex(pal.ink);
  vars["muted"] = theme_surface::Hex(pal.muted);
  vars["faint"] = vars["muted"];
  vars["titlebar"] = theme_surface::Rgba(pal.bg_mid, alpha);
  vars["titlebar-text"] = theme_surface::Hex(pal.ink);
  vars["titlebar-muted"] = theme_surface::Hex(pal.muted);
  const COLORREF accent =
      theme_surface::AccentForBase(pal.accent, pal.bg_mid);
  vars["accent"] = theme_surface::Hex(accent);
  vars["accent-deep"] = vars["accent"];
  vars["info"] = vars["accent"];
  vars["nav-active"] = vars["accent"];
  // A 精修新增变量：primary 填充/on-accent 字、选中洗、关键词高亮、
  // 行 hover 与芯片选中——全部由预设 accent/plate 派生，不写死蓝/黄。
  vars["primary"] =
      theme_surface::Hex(theme_surface::ButtonFill(pal.accent));
  vars["primary-hover"] = vars["accent"];
  vars["on-accent"] = theme_surface::Hex(pal.on_accent);
  vars["accent-soft"] = theme_surface::Rgba(pal.accent, 36);
  vars["accent-border"] = theme_surface::Rgba(pal.accent, 115);
  vars["chip-on"] = theme_surface::Rgba(pal.accent, 64);
  vars["chip-on-border"] = theme_surface::Rgba(pal.accent, 107);
  vars["mark-bg"] = theme_surface::Rgba(pal.accent, 56);
  vars["row-hover"] = theme_surface::Rgba(pal.accent, 28);
  // 深色底上类型 tile 语义色向白提亮保对比度，浅色底保持原色。
  vars["tile-mix"] =
      theme_surface::Luminance(pal.bg_mid) < 0.18 ? "45%" : "100%";
  vars["shadow-sm"] = "0 2px 8px " +
                      theme_surface::Rgba(theme_surface::RgbOf(pal.shadow),
                                          theme_surface::AlphaOf(pal.shadow));
  vars["shadow-lg"] = "0 18px 48px " +
                      theme_surface::Rgba(theme_surface::RgbOf(pal.shadow),
                                          theme_surface::AlphaOf(pal.shadow));
  return vars;
}

std::string SearchThemeKey(const FenceStylePreset* preset) {
  std::string key = CurrentUiTheme();
  if (preset) {
    key += ":";
    key += std::to_string(theme_surface::Fingerprint(*preset));
  }
  return key;
}

// Theme-following host brushes, cached per theme+preset fingerprint.
// The old brushes are deleted only on the UI thread between obtaining
// the new pair and the caller's SetClassLongPtrW, so no erase can
// observe a dangling brush.
HBRUSH SearchThemeBrush(bool content, const FenceStylePreset* preset) {
  static HBRUSH window_brush = nullptr;
  static HBRUSH content_brush = nullptr;
  static std::string cached_theme;
  const std::string key = SearchThemeKey(preset);
  if (cached_theme != key) {
    cached_theme = key;
    if (window_brush) {
      DeleteObject(window_brush);
    }
    if (content_brush) {
      DeleteObject(content_brush);
    }
    if (preset) {
      const theme_surface::Palette pal = theme_surface::Derive(*preset);
      window_brush = CreateSolidBrush(pal.bg_bottom);
      content_brush = CreateSolidBrush(pal.bg_mid);
    } else {
      const UiThemeRgb w = CurrentUiThemeWindowRgb();
      const UiThemeRgb c = CurrentUiThemeContentRgb();
      window_brush = CreateSolidBrush(RGB(w.r, w.g, w.b));
      content_brush = CreateSolidBrush(RGB(c.r, c.g, c.b));
    }
  }
  return content ? content_brush : window_brush;
}

std::wstring ItemsJson(const std::vector<std::wstring>& items,
                       const std::vector<SearchWindow::ResultMeta>& meta) {
  std::wstring json = L"[";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i) {
      json += L',';
    }
    const SearchWindow::ResultMeta m =
        i < meta.size() ? meta[i] : SearchWindow::ResultMeta{};
    json += L"{\"p\":\"";
    json += MistJsonEscape(items[i]);
    json += L"\",\"s\":";
    json += std::to_wstring(m.size);
    json += L",\"m\":";
    json += std::to_wstring(m.mtime);
    json += L",\"d\":";
    json += m.is_dir ? L"true" : L"false";
    json += L'}';
  }
  json += L']';
  return json;
}

}  // namespace

std::vector<std::wstring> SearchWindow::EnumFixedDriveLetters() {
  std::vector<std::wstring> out;
  const DWORD mask = GetLogicalDrives();
  for (int i = 0; i < 26; ++i) {
    if ((mask & (1u << i)) == 0) {
      continue;
    }
    const wchar_t letter = static_cast<wchar_t>(L'A' + i);
    const std::wstring root = std::wstring(1, letter) + L":\\";
    const UINT type = GetDriveTypeW(root.c_str());
    if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) {
      out.push_back(std::wstring(1, letter));
    }
  }
  return out;
}

bool SearchWindow::Create(HINSTANCE instance) {
  if (shared_state_) {
    shared_state_->alive.store(false);
  }
  shared_state_ = std::make_shared<SearchSharedState>();
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SearchWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = SearchThemeBrush(false, preset_);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    registered = true;
  }

  const RECT work = PrimaryWorkArea();
  const int dpi = (std::max)(96, DpiAtPoint({(work.left + work.right) / 2,
                                             (work.top + work.bottom) / 2}));
  const int max_w = (std::max)(320, static_cast<int>(work.right - work.left) - 48);
  const int max_h = (std::max)(320, static_cast<int>(work.bottom - work.top) - 48);
  const int scaled_w = (std::min)(max_w, MulDiv(kPanelW, dpi, 96));
  const int scaled_h = (std::min)(max_h, MulDiv(kPanelH, dpi, 96));
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, Tr("search_title").c_str(),
      WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN,
      work.left + ((work.right - work.left) - scaled_w) / 2,
      work.top + ((work.bottom - work.top) - scaled_h) / 4, scaled_w, scaled_h,
      nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  // WebView2 created lazily on first Show() (boot latency).
  return true;
}

bool SearchWindow::CreateWebView() {
  if (web_available_ || controller_ || web_init_in_flight_ || !hwnd_) {
    return web_available_;
  }
  static bool host_reg = false;
  if (!host_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = SearchThemeBrush(true, preset_);
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);
    host_reg = true;
  }
  // Reuse the host window: a duplicate init (or a failed one) must not orphan
  // another child window.
  if (!host_ || !IsWindow(host_)) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    host_ = CreateWindowExW(0, kHostClass, L"", WS_CHILD | WS_VISIBLE, 0, 0,
                            rc.right, rc.bottom, hwnd_, nullptr,
                            GetModuleHandleW(nullptr), nullptr);
    if (!host_) {
      return false;
    }
  }
  const std::wstring user_data =
      JoinPath(NativeDataDir(), L"webview2-search");
  CreateDirectoryW(user_data.c_str(), nullptr);
  web_init_in_flight_ = true;
  const auto state = shared_state_;
  const HRESULT hr_env = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, user_data.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, state](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (!state || !state->alive.load()) {
              return S_OK;
            }
            if (FAILED(result) || !env || !hwnd_ || !host_ ||
                !IsWindow(host_)) {
              web_init_in_flight_ = false;
              return S_OK;
            }
            const HRESULT hr_ctl = env->CreateCoreWebView2Controller(
                host_,
                Callback<
                    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [this, state](HRESULT result2,
                                  ICoreWebView2Controller* controller) -> HRESULT {
                      if (!state || !state->alive.load()) {
                        if (controller) controller->Close();
                        return S_OK;
                      }
                      web_init_in_flight_ = false;
                      if (FAILED(result2) || !controller) {
                        return S_OK;
                      }
                      if (!hwnd_ || !host_ || !IsWindow(host_) || controller_) {
                        controller->Close();
                        return S_OK;
                      }
                      controller_ = controller;
                      controller->AddRef();
                      ICoreWebView2* web = nullptr;
                      if (FAILED(controller->get_CoreWebView2(&web)) || !web) {
                        controller->Close();
                        controller->Release();
                        controller_ = nullptr;
                        return S_OK;
                      }
                      webview_ = web;
                      web_available_ = true;
                      webguard::HardenSettings(web);
                      webguard::InstallNavigationGuards(
                          web, /*allow_app_desknote=*/false);
                      ApplyHostTheme();
                      RefreshThemePreInject();
                      ResizeWebView();
                      controller->put_IsVisible(TRUE);
                      EventRegistrationToken msg_tok{};
                      if (SUCCEEDED(web->add_WebMessageReceived(
                              Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                  [this, state](ICoreWebView2*,
                                                ICoreWebView2WebMessageReceivedEventArgs*
                                                    args) -> HRESULT {
                                    if (!state || !state->alive.load()) {
                                      return S_OK;
                                    }
                                    std::wstring message;
                                    if (webguard::AcceptWebMessage(
                                            args,
                                            /*allow_app_desknote=*/false,
                                            /*max_chars=*/1u << 20,
                                            &message)) {
                                      OnWebMessage(message);
                                    }
                                    return S_OK;
                                  })
                                  .Get(),
                              &msg_tok))) {
                        msg_token_ = msg_tok.value;
                      }
                      EventRegistrationToken nav_tok{};
                      if (SUCCEEDED(web->add_NavigationCompleted(
                              Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                  [this, state](ICoreWebView2*,
                                                ICoreWebView2NavigationCompletedEventArgs*
                                                    args) -> HRESULT {
                                    if (!state || !state->alive.load()) {
                                      return S_OK;
                                    }
                                    BOOL ok = FALSE;
                                    if (args) {
                                      args->get_IsSuccess(&ok);
                                    }
                                    if (ok) {
                                      web_ready_ = true;
                                      ApplyUiTheme(CurrentUiTheme());
                                      PushState();
                                    }
                                    return S_OK;
                                  })
                                  .Get(),
                              &nav_tok))) {
                        nav_token_ = nav_tok.value;
                      }
                      NavigateHome();
                      return S_OK;
                    })
                    .Get());
            if (FAILED(hr_ctl)) {
              web_init_in_flight_ = false;
            }
            return S_OK;
          })
          .Get());
  if (FAILED(hr_env)) {
    web_init_in_flight_ = false;
    return false;
  }
  return true;
}

void SearchWindow::DestroyWebView() {
  web_init_in_flight_ = false;
  theme_script_id_.clear();
  theme_script_theme_.clear();
  if (webview_) {
    auto* web = static_cast<ICoreWebView2*>(webview_);
    if (msg_token_ != 0) {
      EventRegistrationToken t{msg_token_};
      web->remove_WebMessageReceived(t);
      msg_token_ = 0;
    }
    if (nav_token_ != 0) {
      EventRegistrationToken t{nav_token_};
      web->remove_NavigationCompleted(t);
      nav_token_ = 0;
    }
  }
  if (controller_) {
    static_cast<ICoreWebView2Controller*>(controller_)->Close();
    static_cast<ICoreWebView2Controller*>(controller_)->Release();
    controller_ = nullptr;
  }
  if (webview_) {
    static_cast<ICoreWebView2*>(webview_)->Release();
    webview_ = nullptr;
  }
  if (host_) {
    DestroyWindow(host_);
    host_ = nullptr;
  }
  web_available_ = false;
  web_ready_ = false;
  webguard::ResetSuspendState(suspend_state_);
}

void SearchWindow::ResizeWebView() {
  if (!host_ || !hwnd_) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  MoveWindow(host_, 0, 0, rc.right, rc.bottom, TRUE);
  if (controller_) {
    RECT bounds{0, 0, rc.right, rc.bottom};
    static_cast<ICoreWebView2Controller*>(controller_)->put_Bounds(bounds);
  }
}

void SearchWindow::NavigateHome() {
  if (!webview_) {
    return;
  }
  const std::wstring html = MistFindAssetHtml(L"overlays\\search.html");
  if (html.empty()) {
    return;
  }
  static_cast<ICoreWebView2*>(webview_)
      ->Navigate(webguard::FileUrlFromPath(html).c_str());
}

void SearchWindow::ParseTypesFromJson(const std::wstring& json) {
  type_filters_ = ParseJsonStringArray(json, L"types", /*types_only=*/true);
}

std::vector<std::wstring> SearchWindow::ResolvedExtensions() const {
  std::vector<std::wstring> out;
  if (type_filters_.empty()) {
    return out;
  }
  std::unordered_set<std::wstring> seen;
  for (const auto& id : type_filters_) {
    for (const auto& g : kTypeGroups) {
      if (_wcsicmp(g.id, id.c_str()) != 0) {
        continue;
      }
      for (size_t i = 0; i < g.count; ++i) {
        const std::wstring e = g.exts[i];
        if (seen.insert(e).second) {
          out.push_back(e);
        }
      }
      break;
    }
  }
  return out;
}

void SearchWindow::NotifyAllDrivesPref() {
  // No chip picked = settings scope; it must not flip the persisted
  // all-drives preference on (that made turning 「全部磁盘」 off in
  // settings ineffective — the next search silently re-enabled it).
  if (selected_drives_.empty()) {
    return;
  }
  const auto all = EnumFixedDriveLetters();
  bool every = !all.empty();
  for (const auto& a : all) {
    bool found = false;
    for (const auto& s : selected_drives_) {
      if (_wcsicmp(a.c_str(), s.c_str()) == 0) {
        found = true;
        break;
      }
    }
    if (!found) {
      every = false;
      break;
    }
  }
  options_.all_drives = every;
  if (on_all_drives_) {
    on_all_drives_(options_.all_drives);
  }
}

void SearchWindow::ApplyHostTheme() {
  if (hwnd_) {
    SetClassLongPtrW(hwnd_, GCLP_HBRBACKGROUND,
                     reinterpret_cast<LONG_PTR>(SearchThemeBrush(false, preset_)));
  }
  if (host_) {
    SetClassLongPtrW(host_, GCLP_HBRBACKGROUND,
                     reinterpret_cast<LONG_PTR>(SearchThemeBrush(true, preset_)));
  }
  if (controller_) {
    Microsoft::WRL::ComPtr<ICoreWebView2Controller2> c2;
    if (SUCCEEDED(static_cast<ICoreWebView2Controller*>(controller_)
                      ->QueryInterface(IID_PPV_ARGS(&c2))) &&
        c2) {
      COREWEBVIEW2_COLOR bg{};
      if (preset_) {
        const theme_surface::Palette pal =
            theme_surface::Derive(*preset_);
        bg.A = static_cast<BYTE>((std::max)(pal.bubble_alpha, 232));
        bg.R = GetRValue(pal.bg_mid);
        bg.G = GetGValue(pal.bg_mid);
        bg.B = GetBValue(pal.bg_mid);
      } else {
        const UiThemeRgb rgb = CurrentUiThemeContentRgb();
        bg.A = 255;
        bg.R = rgb.r;
        bg.G = rgb.g;
        bg.B = rgb.b;
      }
      c2->put_DefaultBackgroundColor(bg);
    }
  }
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    InvalidateRect(hwnd_, nullptr, TRUE);
  }
}

void SearchWindow::RefreshThemePreInject() {
  if (!webview_) {
    return;
  }
  auto* web = static_cast<ICoreWebView2*>(webview_);
  const std::string key = SearchThemeKey(preset_);
  if (!theme_script_id_.empty() && theme_script_theme_ == key) {
    return;  // already registered for this theme+preset
  }
  if (!theme_script_id_.empty()) {
    web->RemoveScriptToExecuteOnDocumentCreated(theme_script_id_.c_str());
    theme_script_id_.clear();
  }
  theme_script_theme_ = key;
  const auto state = shared_state_;
  web->AddScriptToExecuteOnDocumentCreated(
      UiThemeDocumentCreatedScriptFor(SearchCssVars(preset_),
                                      CurrentUiTheme())
          .c_str(),
      Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
          [this, state](HRESULT result, LPCWSTR id) -> HRESULT {
            if (state && state->alive.load() && SUCCEEDED(result) && id) {
              theme_script_id_ = id;
            }
            return S_OK;
          })
          .Get());
}

void SearchWindow::ApplyUiTheme(const std::string& ui_theme) {
  SetCurrentUiTheme(ui_theme);
  ApplyHostTheme();
  RefreshThemePreInject();
  if (!webview_ || !web_ready_) {
    return;
  }
  webguard::ResumeForHostCall(suspend_state_,
                              static_cast<ICoreWebView2*>(webview_));
  static_cast<ICoreWebView2*>(webview_)
      ->ExecuteScript(UiThemePushScriptFor(SearchCssVars(preset_),
                                           CurrentUiTheme())
                          .c_str(),
                      nullptr);
}

void SearchWindow::ApplyFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp = preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp != preset_fp_) {
    preset_fp_ = fp;
    preset_pushed_ = false;
  } else if (preset_pushed_) {
    return;  // 同预设且已推送：不重复 ExecuteScript
  }
  ApplyHostTheme();
  RefreshThemePreInject();
  if (!webview_ || !web_ready_) {
    return;
  }
  preset_pushed_ = true;
  webguard::ResumeForHostCall(suspend_state_,
                              static_cast<ICoreWebView2*>(webview_));
  static_cast<ICoreWebView2*>(webview_)
      ->ExecuteScript(UiThemePushScriptFor(SearchCssVars(preset_),
                                           CurrentUiTheme())
                          .c_str(),
                      nullptr);
}

void SearchWindow::PushProgress(int pct, const std::wstring& status,
                                const std::vector<std::wstring>* live_items) {
  if (!webview_ || !web_ready_) {
    return;
  }
  progress_pct_ = pct;
  std::wstring json = L"{\"type\":\"progress\",\"pct\":";
  json += std::to_wstring(pct);
  json += L",\"status\":\"";
  json += MistJsonEscape(status);
  json += L"\"";
  if (live_items) {
    json += L",\"items\":";
    json += ItemsJson(*live_items, results_meta_);
  }
  json += L'}';
  auto* web = static_cast<ICoreWebView2*>(webview_);
  webguard::ResumeForHostCall(suspend_state_, web);
  // Single channel (ExecuteScript) — PostWebMessage drops under nested callbacks.
  std::wstring script =
      L"(function(){try{var m=" + json +
      L";if(typeof window.applyState==='function'){window.applyState(m);}"
      L"}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SearchWindow::PushState(const std::wstring& status) {
  if (!webview_ || !web_ready_) {
    return;
  }
  const auto drives = EnumFixedDriveLetters();
  std::wstring json = L"{\"type\":\"state\",\"searching\":";
  json += searching_ ? L"true" : L"false";
  json += L",\"progress\":";
  json += std::to_wstring(progress_pct_);
  json += L",\"all_drives\":";
  json += options_.all_drives ? L"true" : L"false";
  json += L",\"drives\":[";
  for (size_t i = 0; i < drives.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += MistJsonEscape(drives[i]);
    json += L'"';
  }
  json += L"],\"selected_drives\":[";
  for (size_t i = 0; i < selected_drives_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += MistJsonEscape(selected_drives_[i]);
    json += L'"';
  }
  json += L"],\"types\":[";
  for (size_t i = 0; i < type_filters_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += MistJsonEscape(type_filters_[i]);
    json += L'"';
  }
  json += L"],\"query\":\"";
  json += MistJsonEscape(query_);
  json += L"\",\"status\":\"";
  json += MistJsonEscape(status.empty()
                             ? (results_.empty() ? Tr("search_hint")
                                                 : (std::to_wstring(results_.size()) +
                                                    L" 项"))
                             : status);
  json += L"\",\"items\":";
  json += ItemsJson(results_, results_meta_);
  json += L"}";
  auto* web = static_cast<ICoreWebView2*>(webview_);
  webguard::ResumeForHostCall(suspend_state_, web);
  // Single channel (ExecuteScript) — PostWebMessage drops under nested callbacks.
  std::wstring script =
      L"(function(){try{var m=" + json +
      L";if(typeof window.applyState==='function'){window.applyState(m);}"
      L"}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SearchWindow::OnWebMessage(const std::wstring& json) {
  const std::wstring type = MistJsonStringField(json, L"type");
  if (type != L"action") {
    return;
  }
  const std::wstring id = MistJsonStringField(json, L"id");
  if (id == L"ready") {
    PushState();
  } else if (id == L"hide") {
    Hide();
  } else if (id == L"search") {
    query_ = MistJsonStringField(json, L"value");
    if (query_.empty()) {
      query_ = MistJsonStringField(json, L"query");
    }
    if (json.find(L"\"drives\"") != std::wstring::npos) {
      selected_drives_ = ParseJsonStringArray(json, L"drives", false);
      for (auto& d : selected_drives_) {
        if (d.size() > 1 && d[1] == L':') {
          d.resize(1);
        }
        if (!d.empty() && d[0] >= L'a' && d[0] <= L'z') {
          d[0] = static_cast<wchar_t>(d[0] - L'a' + L'A');
        }
      }
      NotifyAllDrivesPref();
    }
    if (json.find(L"\"types\"") != std::wstring::npos) {
      ParseTypesFromJson(json);
    }
    // Debounce rapid keystrokes: cancel the pending timer and reschedule so the
    // last query always runs; an empty query clears immediately (no scan cost).
    KillTimer(hwnd_, kTimerDebounce);
    if (query_.empty()) {
      RunSearch(query_);
    } else {
      SetTimer(hwnd_, kTimerDebounce, kDebounceMs, nullptr);
    }
  } else if (id == L"drives") {
    selected_drives_ = ParseJsonStringArray(json, L"drives", false);
    for (auto& d : selected_drives_) {
      if (d.size() > 1 && d[1] == L':') {
        d.resize(1);
      }
      if (!d.empty() && d[0] >= L'a' && d[0] <= L'z') {
        d[0] = static_cast<wchar_t>(d[0] - L'a' + L'A');
      }
    }
    NotifyAllDrivesPref();
  } else if (id == L"all_drives") {
    options_.all_drives =
        json.find(L"\"value\":true") != std::wstring::npos;
    if (options_.all_drives) {
      selected_drives_ = EnumFixedDriveLetters();
    } else {
      selected_drives_.clear();
    }
    if (on_all_drives_) {
      on_all_drives_(options_.all_drives);
    }
    PushState();
  } else if (id == L"types") {
    ParseTypesFromJson(json);
  } else if (id == L"open") {
    OpenAt(MistJsonIntField(json, L"index", -1),
           MistJsonStringField(json, L"path"));
  } else if (id == L"reveal") {
    RevealAt(MistJsonIntField(json, L"index", -1),
             MistJsonStringField(json, L"path"));
  } else if (id == L"context") {
    pending_ctx_index_ = MistJsonIntField(json, L"index", -1);
    pending_ctx_path_ = MistJsonStringField(json, L"path");
    // 使用物理屏幕坐标，避免 WebView2 CSS 逻辑坐标在高 DPI 下导致菜单偏移。
    GetCursorPos(&pending_ctx_pt_);
    if (hwnd_) {
      PostMessageW(hwnd_, WM_APP + 82, 0, 0);
    }
  } else if (id == L"drag_start") {
    dragging_ = true;
    GetCursorPos(&drag_origin_);
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    win_origin_ = {wr.left, wr.top};
  } else if (id == L"drag_move" && dragging_) {
    POINT pt{};
    GetCursorPos(&pt);
    SetWindowPos(hwnd_, HWND_TOPMOST,
                 win_origin_.x + (pt.x - drag_origin_.x),
                 win_origin_.y + (pt.y - drag_origin_.y), 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
  } else if (id == L"drag_end") {
    dragging_ = false;
  }
}

void SearchWindow::OpenAt(int index, const std::wstring& expected_path) {
  const std::wstring path =
      ResolveClickedResult(results_, index, expected_path);
  if (path.empty()) {
    return;
  }
  ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr,
                SW_SHOWNORMAL);
}

void SearchWindow::RevealAt(int index, const std::wstring& expected_path) {
  const std::wstring path =
      ResolveClickedResult(results_, index, expected_path);
  if (path.empty()) {
    return;
  }
  const std::wstring arg = L"/select,\"" + path + L"\"";
  ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr,
                SW_SHOWNORMAL);
}

void SearchWindow::ContextAt(int index, const std::wstring& expected_path,
                             int screen_x, int screen_y) {
  const std::wstring path =
      ResolveClickedResult(results_, index, expected_path);
  if (path.empty()) {
    return;
  }
  POINT pt{screen_x, screen_y};
  // Explorer/Fences: full IContextMenu. Search is APPWINDOW (not desktop band)
  // so rename can use the shell dialog.
  bool rename_picked = false;
  bool verb_ran = false;
  ShellVerbFn on_verb = [&](const std::wstring& verb) {
    if (verb == L"rename") {
      rename_picked = true;
      return;
    }
    verb_ran = true;
  };
  auto find_path_idx = [&]() -> int {
    for (size_t i = 0; i < results_.size(); ++i) {
      if (results_[i] == path) return static_cast<int>(i);
    }
    return -1;
  };
  const int shell_cmd =
      TrackShellContextMenu(hwnd_, pt, {path}, {}, on_verb, nullptr);
  if (shell_cmd == 0) {
    if (rename_picked) {
      std::wstring dest;
      if (RenameShellPath(hwnd_, path, &dest) == IconFsResult::Ok) {
        const int cur = find_path_idx();
        if (cur >= 0) {
          results_[static_cast<size_t>(cur)] = dest;
          if (cur < static_cast<int>(results_meta_.size())) {
            results_meta_[static_cast<size_t>(cur)] = StatResultMeta(dest);
          }
        }
        if (on_path_replaced_) {
          on_path_replaced_(path, dest);
        }
        PushState();
      }
      return;
    }
    if (!verb_ran) {
      return;
    }
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      const int cur = find_path_idx();
      if (cur >= 0) {
        results_.erase(results_.begin() + cur);
        if (cur < static_cast<int>(results_meta_.size())) {
          results_meta_.erase(results_meta_.begin() + cur);
        }
      }
      if (on_removed_) {
        on_removed_(path);
      }
      PushState();
    } else {
      // Path may have been renamed by a shell extension — refresh label.
      PushState();
    }
    return;
  }
  if (shell_cmd < 0) {
    const int cmd = TrackIconShellMenu(hwnd_, pt, false);
    const int cur = find_path_idx();
    if (cmd == 1) {
      if (cur >= 0) OpenAt(cur, path);
    } else if (cmd == 2) {
      if (cur >= 0) RevealAt(cur, path);
    } else if (cmd == 4 || cmd == 5) {
      CopyOrCutShellPath(hwnd_, path, cmd == 5);
    } else if (cmd == 6) {
      CopyShellPathText(hwnd_, path);
    } else if (cmd == 7) {
      std::wstring dest;
      if (RenameShellPath(hwnd_, path, &dest) == IconFsResult::Ok) {
        const int cur2 = find_path_idx();
        if (cur2 >= 0) {
          results_[static_cast<size_t>(cur2)] = dest;
          if (cur2 < static_cast<int>(results_meta_.size())) {
            results_meta_[static_cast<size_t>(cur2)] = StatResultMeta(dest);
          }
        }
        if (on_path_replaced_) {
          on_path_replaced_(path, dest);
        }
        PushState();
      }
    } else if (cmd == 8) {
      ShowShellPathProperties(hwnd_, path);
    } else if (cmd == 9) {
      if (RecycleShellPath(hwnd_, path) == IconFsResult::Ok) {
        const int cur2 = find_path_idx();
        if (cur2 >= 0) {
          results_.erase(results_.begin() + cur2);
          if (cur2 < static_cast<int>(results_meta_.size())) {
            results_meta_.erase(results_meta_.begin() + cur2);
          }
        }
        if (on_removed_) {
          on_removed_(path);
        }
        PushState();
      }
    }
  }
}

void SearchWindow::Destroy() {
  if (shared_state_) {
    shared_state_->alive.store(false);
    ++shared_state_->gen;
  }
  DestroyWebView();
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
}

void SearchWindow::Show() {
  if (!hwnd_) {
    return;
  }
  if (!web_available_) {
    CreateWebView();
  }
  ApplyHostTheme();
  // Scope comes from Options (SetOptions, called by App::OpenSearch):
  // picked chips, else all_drives, else the enabled user folders.
  // Do not clear a preselected drive set here.
  ShowWindow(hwnd_, SW_SHOW);
  SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  SetForegroundWindow(hwnd_);
  // Resume a hide-suspended page (query/results state kept) and make
  // the controller visible again — Hide() set it invisible to suspend.
  webguard::ResumeOnShow(suspend_state_,
                         static_cast<ICoreWebView2*>(webview_));
  if (controller_) {
    static_cast<ICoreWebView2Controller*>(controller_)->put_IsVisible(TRUE);
  }
  PushState();
}

void SearchWindow::Hide() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerDebounce);
    ShowWindow(hwnd_, SW_HIDE);
  }
  // 取消在途搜索并同步复位 UI 状态机，避免再次打开窗口时残留 searching_=true 永久死锁。
  if (shared_state_) {
    ++shared_state_->gen;
  }
  searching_ = false;
  progress_pct_ = 0;
  // Suspend the page while hidden; Show() resumes with the query and
  // last results intact. Failed suspend = keeps running hidden.
  webguard::SuspendOnHide(
      suspend_state_,
      static_cast<ICoreWebView2Controller*>(controller_),
      static_cast<ICoreWebView2*>(webview_), web_ready_);
}

std::vector<std::wstring> SearchWindow::BuildRoots() const {
  std::vector<std::wstring> roots;
  auto add_root = [&roots](const std::wstring& root) {
    if (root.empty()) {
      return;
    }
    for (const auto& existing : roots) {
      if (_wcsicmp(existing.c_str(), root.c_str()) == 0) {
        return;
      }
    }
    roots.push_back(root);
  };
  // 搜索范围只认选定项，不做兜底扩围：
  // 1) 勾选了磁盘芯片 → 仅这些磁盘；
  // 2) 未勾选且设置「全部磁盘」开 → 全部固定磁盘；
  // 3) 未勾选且「全部磁盘」关 → 仅设置里启用的桌面/文档/下载目录。
  // 选定范围为空（目录全关、所选磁盘不可用）就返回空，RunSearch 提示，
  // 绝不回退到搜全部或默认桌面。
  if (!selected_drives_.empty() || options_.all_drives) {
    const std::vector<std::wstring> target_drives =
        selected_drives_.empty() ? EnumFixedDriveLetters() : selected_drives_;
    for (const auto& letter : target_drives) {
      if (letter.empty()) {
        continue;
      }
      wchar_t drive = letter[0];
      if (drive >= L'a' && drive <= L'z') {
        drive = static_cast<wchar_t>(drive - L'a' + L'A');
      }
      if (drive < L'A' || drive > L'Z') {
        continue;
      }
      const std::wstring root = std::wstring(1, drive) + L":\\";
      const UINT type = GetDriveTypeW(root.c_str());
      if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE ||
          type == DRIVE_REMOTE) {
        add_root(root);
      }
    }
    return roots;
  }
  if (options_.desktop) {
    add_root(KnownFolder(FOLDERID_Desktop));
  }
  if (options_.documents) {
    add_root(KnownFolder(FOLDERID_Documents));
  }
  if (options_.downloads) {
    add_root(KnownFolder(FOLDERID_Downloads));
  }
  if (options_.include_open_folders) {
    // 通过 IShellWindows 枚举当前已打开的 Explorer 文件夹路径加入搜索根。
    IShellWindows* psw = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                   IID_PPV_ARGS(&psw))) &&
        psw) {
      long count = 0;
      if (SUCCEEDED(psw->get_Count(&count))) {
        for (long i = 0; i < count; ++i) {
          VARIANT vi{};
          vi.vt = VT_I4;
          vi.lVal = i;
          IDispatch* disp = nullptr;
          if (FAILED(psw->Item(vi, &disp)) || !disp) continue;
          IWebBrowserApp* wba = nullptr;
          if (SUCCEEDED(disp->QueryInterface(IID_PPV_ARGS(&wba))) && wba) {
            IServiceProvider* sp = nullptr;
            if (SUCCEEDED(wba->QueryInterface(IID_PPV_ARGS(&sp))) && sp) {
              IShellBrowser* sb = nullptr;
              if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser,
                                             IID_PPV_ARGS(&sb))) &&
                  sb) {
                IShellView* sv = nullptr;
                if (SUCCEEDED(sb->QueryActiveShellView(&sv)) && sv) {
                  IFolderView* fv = nullptr;
                  if (SUCCEEDED(sv->QueryInterface(IID_PPV_ARGS(&fv))) && fv) {
                    IPersistFolder2* pf = nullptr;
                    if (SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&pf))) && pf) {
                      PIDLIST_ABSOLUTE pidl = nullptr;
                      if (SUCCEEDED(pf->GetCurFolder(&pidl)) && pidl) {
                        wchar_t fpath[MAX_PATH * 4] = {};
                        if (SHGetPathFromIDListW(pidl, fpath) && fpath[0]) {
                          add_root(fpath);
                        }
                        CoTaskMemFree(pidl);
                      }
                      pf->Release();
                    }
                    fv->Release();
                  }
                  sv->Release();
                }
                sb->Release();
              }
              sp->Release();
            }
            wba->Release();
          }
          disp->Release();
        }
      }
      psw->Release();
    }
  }
  return roots;
}

void SearchWindow::RunSearch(const std::wstring& raw_needle) {
  results_.clear();
  results_meta_.clear();
  const unsigned gen = ++shared_state_->gen;
  const size_t first = raw_needle.find_first_not_of(L" \t\r\n");
  if (first == std::wstring::npos) {
    searching_ = false;
    progress_pct_ = 0;
    PushState(Tr("search_hint"));
    return;
  }
  const size_t last = raw_needle.find_last_not_of(L" \t\r\n");
  const std::wstring needle = raw_needle.substr(first, last - first + 1);
  const auto roots = BuildRoots();
  if (roots.empty()) {
    searching_ = false;
    progress_pct_ = 0;
    PushState(L"未选择搜索范围，请勾选磁盘或在设置中开启搜索目录");
    return;
  }
  searching_ = true;
  progress_pct_ = 0;
  PushState(L"搜索中…");
  PushProgress(0, L"准备搜索…");

  const int max_results =
      options_.max_results > 0 ? options_.max_results : 50;
  const int max_depth = options_.max_depth > 0 ? options_.max_depth : 12;
  const int threads = options_.threads < 1 ? 1
                      : (options_.threads > 64 ? 64 : options_.threads);
  const std::vector<std::wstring> exts = ResolvedExtensions();
  const bool include_hidden = options_.include_hidden;
  const std::wstring fd = FindFdExe();
  HWND hwnd = hwnd_;
  auto state = shared_state_;

  std::thread([state, hwnd, gen, needle, roots, max_results, max_depth, threads,
               exts, include_hidden, fd]() {
    std::vector<std::wstring> hits;
    hits.reserve(static_cast<size_t>(max_results));
    // meta 在搜索线程 stat 并缓存：进度推送重复携带已 stat 的条目
    // 不再重复 stat，UI 线程零 stat。
    std::unordered_map<std::wstring, SearchWindow::ResultMeta> meta_cache;
    auto meta_for = [&meta_cache](const std::vector<std::wstring>& paths) {
      std::vector<SearchWindow::ResultMeta> out;
      out.reserve(paths.size());
      for (const auto& p : paths) {
        auto it = meta_cache.find(p);
        if (it == meta_cache.end()) {
          it = meta_cache.emplace(p, StatResultMeta(p)).first;
        }
        out.push_back(it->second);
      }
      return out;
    };
    std::unordered_set<std::wstring> allowed;
    for (const auto& e : exts) {
      allowed.insert(e);
    }
    const std::unordered_set<std::wstring>* allowed_ptr =
        allowed.empty() ? nullptr : &allowed;

    const int n = static_cast<int>(roots.size());
    bool partial_any = false;
    bool timed_out_any = false;
    int no_access_total = 0;
    for (int i = 0; i < n; ++i) {
      if (!state->alive.load() || state->gen.load() != gen) {
        return;
      }
      const std::wstring& root = roots[static_cast<size_t>(i)];
      std::wstring label = root;
      if (IsDriveRootPath(root)) {
        label = std::wstring(1, root[0]) + L":";
      } else {
        const size_t slash = root.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash + 1 < root.size()) {
          label = root.substr(slash + 1);
        }
      }
      const int pct = static_cast<int>((i * 100) / (std::max)(n, 1));
      auto* prog = new SearchUiMsg;
      prog->gen = gen;
      prog->pct = pct;
      prog->done = false;
      prog->status = L"正在搜索 " + label + L"…";
      prog->items = hits;
      prog->meta = meta_for(hits);
      if (!PostMessageW(hwnd, kMsgSearchUi, 0,
                        reinterpret_cast<LPARAM>(prog))) {
        delete prog;
        return;
      }

      const int remain =
          max_results - static_cast<int>(hits.size());
      if (remain <= 0) {
        break;
      }
      std::vector<std::wstring> batch;
      bool fd_ran = false;
      // fd treats the query as one regex; whitespace-separated AND terms cannot
      // be expressed in Rust regex (no lookahead). Use the native walk for
      // multi-term queries so both paths honour the same AND semantics.
      const bool multi_term =
          needle.find_first_of(L" \t") != std::wstring::npos;
      if (!fd.empty() && !multi_term) {
        bool fd_partial = false;
        batch = FdSearchRoots(fd, needle, {root}, remain, max_depth, threads,
                              include_hidden, exts, state.get(), gen, &fd_ran,
                              &fd_partial);
        partial_any = partial_any || fd_partial;
      }
      // Fall back to the native walk only when fd could not run. Empty results
      // from a successful fd run are a real "no match", and re-walking the same
      // root there doubled the work of every miss — the common case while
      // typing.
      if (!fd_ran && state->alive.load() && state->gen.load() == gen) {
        batch.clear();
        int budget = remain;
        // Single-root time budget for the native walk (AUDIT7 F3):
        // 15s per root bounds a whole-drive fallback; expiry and
        // permission skips surface in the final status line.
        WalkStats stats;
        stats.deadline_tick = GetTickCount64() + 15000;
        SearchRecursive(root, needle, &batch, &budget, 0, max_depth,
                        include_hidden, allowed_ptr, state.get(), gen,
                        &stats);
        timed_out_any = timed_out_any || stats.timed_out;
        no_access_total += stats.no_access_dirs;
        if (stats.timed_out || stats.no_access_dirs > 0) {
          partial_any = true;
        }
      }
      for (auto& p : batch) {
        if (hits.size() >= static_cast<size_t>(max_results)) {
          break;
        }
        bool dup = false;
        for (const auto& existing : hits) {
          if (_wcsicmp(existing.c_str(), p.c_str()) == 0) {
            dup = true;
            break;
          }
        }
        if (!dup) {
          hits.push_back(std::move(p));
        }
      }
    }

    if (!state->alive.load() || state->gen.load() != gen) {
      return;
    }
    auto* done = new SearchUiMsg;
    done->gen = gen;
    done->pct = 100;
    done->done = true;
    done->status = hits.empty() ? L"无结果" : (std::to_wstring(hits.size()) + L" 项");
    if (partial_any) {
      // Partial-permission / timeout honesty (AUDIT7 F3): never
      // present a truncated walk as a complete result.
      done->status += Tr(no_access_total > 0 && timed_out_any
                             ? "search_partial_both"
                             : no_access_total > 0
                                   ? "search_partial_no_access"
                                   : timed_out_any
                                         ? "search_partial_timeout"
                                         : "search_partial_generic");
    }
    done->meta = meta_for(hits);
    done->items = std::move(hits);
    if (!PostMessageW(hwnd, kMsgSearchUi, 0, reinterpret_cast<LPARAM>(done))) {
      delete done;
    }
  }).detach();
}

LRESULT CALLBACK SearchWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                       LPARAM lparam) {
  SearchWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<SearchWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self =
        reinterpret_cast<SearchWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(hwnd, msg, wparam, lparam);
}

LRESULT SearchWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wparam,
                                    LPARAM lparam) {
  switch (msg) {
    case WM_APP + 82:
      if (pending_ctx_index_ >= 0) {
        const int idx = pending_ctx_index_;
        const std::wstring path = pending_ctx_path_;
        const POINT pt = pending_ctx_pt_;
        pending_ctx_index_ = -1;
        pending_ctx_path_.clear();
        ContextAt(idx, path, pt.x, pt.y);
      }
      return 0;
    case kMsgSearchUi: {
      auto* m = reinterpret_cast<SearchUiMsg*>(lparam);
      if (!m) {
        return 0;
      }
      std::unique_ptr<SearchUiMsg> own(m);
      if (!shared_state_ || own->gen != shared_state_->gen.load()) {
        return 0;
      }
      if (own->done) {
        results_ = std::move(own->items);
        results_meta_ = std::move(own->meta);
        searching_ = false;
        progress_pct_ = 100;
        PushState(own->status);
      } else {
        results_ = own->items;
        results_meta_ = own->meta;
        progress_pct_ = own->pct;
        PushProgress(own->pct, own->status, &results_);
      }
      return 0;
    }
    case WM_TIMER:
      if (wparam == kTimerDebounce) {
        KillTimer(hwnd_, kTimerDebounce);
        RunSearch(query_);
        return 0;
      }
      break;
    case WM_DPICHANGED: {
      const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
      if (suggested) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        ResizeWebView();
      }
      return 0;
    }
    case WM_SIZE:
      ResizeWebView();
      if (wparam == SIZE_MINIMIZED) {
        webguard::SuspendOnHide(
            suspend_state_,
            static_cast<ICoreWebView2Controller*>(controller_),
            static_cast<ICoreWebView2*>(webview_), web_ready_);
      } else if (IsWindowVisible(hwnd_)) {
        webguard::ResumeOnShow(suspend_state_,
                               static_cast<ICoreWebView2*>(webview_));
        if (controller_) {
          static_cast<ICoreWebView2Controller*>(controller_)
              ->put_IsVisible(TRUE);
        }
      }
      return 0;
    case WM_KEYDOWN:
      if (wparam == VK_ESCAPE) {
        Hide();
        return 0;
      }
      break;
    case WM_CLOSE:
      Hide();
      return 0;
    case WM_DESTROY:
      KillTimer(hwnd_, kTimerDebounce);
      if (shared_state_) {
        shared_state_->alive.store(false);
        ++shared_state_->gen;
      }
      {
        MSG m{};
        while (PeekMessageW(&m, hwnd_, kMsgSearchUi, kMsgSearchUi, PM_REMOVE)) {
          delete reinterpret_cast<SearchUiMsg*>(m.lParam);
        }
      }
      DestroyWebView();
      hwnd_ = nullptr;
      return 0;
    case WM_NCDESTROY:
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}
