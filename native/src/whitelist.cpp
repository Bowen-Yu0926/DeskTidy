#include "whitelist.h"

#include "log.h"
#include "mist_msg.h"
#include "toast.h"
#include "mist_webview.h"
#include "paths_util.h"

#include <Windows.h>

#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::wstring WhitelistFile() {
  return JoinPath(NativeDataDir(), L"whitelist.json");
}

std::wstring BaseName(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return path;
  }
  return path.substr(slash + 1);
}

// Locale-invariant Unicode lowercase. Approximates Python str.casefold; Windows
// exposes no full casefold (no ß→ss), so that remains a known residual gap.
std::wstring FoldLower(const std::wstring& s) {
  if (s.empty()) {
    return {};
  }
  const int n = LCMapStringW(LOCALE_INVARIANT, LCMAP_LOWERCASE, s.c_str(),
                             static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) {
    return s;
  }
  std::wstring out(n, L'\0');
  LCMapStringW(LOCALE_INVARIANT, LCMAP_LOWERCASE, s.c_str(),
               static_cast<int>(s.size()), out.data(), n);
  return out;
}

// ---------------------------------------------------------------------------
// Case-sensitive fnmatch (Python fnmatch.fnmatchcase). Supports *, ?, [...],
// ranges (a-z), negation ([!...]) and multiple '*'. Callers pre-fold inputs.
// ---------------------------------------------------------------------------
// 迭代回溯版 fnmatch，消除多 '*' 指数级递归回溯 (ReDoS)
bool FnmatchImpl(const wchar_t* t, const wchar_t* p) {
  const wchar_t* star_p = nullptr;
  const wchar_t* star_t = nullptr;
  auto backtrack = [&]() -> bool {
    if (!star_p) return false;
    p = star_p;
    t = ++star_t;
    return true;
  };
  while (*t) {
    if (*p == L'*') {
      while (*p == L'*') ++p;
      if (!*p) return true;
      star_p = p;
      star_t = t;
      continue;
    }
    if (*p == L'?') {
      ++t;
      ++p;
      continue;
    }
    if (*p == L'[') {
      if (!*t) {
        return false;
      }
      ++p;
      bool negate = false;
      if (*p == L'!' || *p == L'^') {
        negate = true;
        ++p;
      }
      bool matched = false;
      const wchar_t c = *t;
      if (*p == L']') {
        if (c == L']') {
          matched = true;
        }
        ++p;
      }
      while (*p && *p != L']') {
        if (p[1] == L'-' && p[2] && p[2] != L']') {
          const wchar_t lo = *p;
          const wchar_t hi = p[2];
          if (c >= lo && c <= hi) {
            matched = true;
          }
          p += 3;
        } else {
          if (*p == c) {
            matched = true;
          }
          ++p;
        }
      }
      if (*p != L']') {
        if (backtrack()) continue;
        return false;
      }
      ++p;
      if (matched == negate) {
        if (backtrack()) continue;
        return false;
      }
      ++t;
      continue;
    }
    if (*p && *t == *p) {
      ++t;
      ++p;
      continue;
    }
    if (backtrack()) continue;
    return false;
  }
  while (*p == L'*') ++p;
  return *p == 0;
}

bool HasWildcard(const std::wstring& s) {
  return s.find_first_of(L"*?[") != std::wstring::npos;
}

// Absolute, slash-normalized, case-folded path (Python
// Path(p).resolve().as_posix().casefold()) for full-path whitelist equality.
std::wstring CanonicalPosix(const std::wstring& s) {
  wchar_t buf[32768];
  const DWORD n = GetFullPathNameW(s.c_str(), 32768, buf, nullptr);
  if (n == 0 || n >= 32768) {
    return {};
  }
  std::wstring out(buf, n);
  for (auto& ch : out) {
    if (ch == L'\\') {
      ch = L'/';
    }
  }
  return FoldLower(out);
}

// Match one path against one pattern. Mirrors Python is_organize_whitelisted:
//   wildcard (*?[) -> fnmatch against the basename only (no full-path glob)
//   exact          -> basename equality, or resolved full-path equality
// No directory-prefix matching (Python has none).
bool MatchOne(const std::wstring& path, const std::wstring& pattern) {
  if (pattern.empty()) {
    return false;
  }
  const std::wstring name = BaseName(path);
  const std::wstring name_f = FoldLower(name);
  const std::wstring pat_f = FoldLower(pattern);
  if (HasWildcard(pattern)) {
    return FnmatchImpl(name_f.c_str(), pat_f.c_str());
  }
  if (name_f == pat_f) {
    return true;
  }
  const std::wstring path_cf = CanonicalPosix(path);
  const std::wstring pat_cf = CanonicalPosix(pattern);
  return !path_cf.empty() && path_cf == pat_cf;
}

void Dedup(std::vector<std::wstring>* items) {
  std::vector<std::wstring> out;
  std::vector<std::wstring> keys;
  for (const auto& it : *items) {
    const std::wstring key = FoldLower(it);
    bool dup = false;
    for (const auto& k : keys) {
      if (k == key) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      keys.push_back(key);
      out.push_back(it);
    }
  }
  *items = std::move(out);
}

struct Ctx {
  std::vector<std::wstring> names;
  bool saved = false;
};

std::wstring BuildState(Ctx* ctx) {
  std::wstring json = L"{\"type\":\"state\",\"items\":[";
  for (size_t i = 0; i < ctx->names.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += MistJsonEscape(ctx->names[i]);
    json += L'"';
  }
  json += L"]}";
  return json;
}

std::mutex g_wl_cache_mu;
std::vector<std::wstring> g_wl_cached;
FILETIME g_wl_cached_write{};
ULONGLONG g_wl_cached_size = 0;
bool g_wl_have_cache = false;

}  // namespace

namespace {

// loaded_ok 守卫。缓存只存完整加载结果；降级/从 .bak 恢复的结果不入
// 缓存，每次 Load 重读磁盘（损坏文件修复后立即恢复正常保存）。
StoreLoadedGuard g_wl_guard;

// 解析 names 数组。complete=false：结构损坏/截断/元素非字符串，
// out 仅为已读到的部分条目（降级展示/整理保护用，不可落盘覆盖）。
bool ParseWhitelistJson(const std::string& json,
                        std::vector<std::wstring>* out) {
  out->clear();
  bool complete = JsonTextLooksComplete(json);
  const size_t bracket = json.find('[');
  if (bracket == std::string::npos) {
    return false;
  }
  size_t pos = bracket + 1;
  bool closed = false;
  while (pos < json.size()) {
    while (pos < json.size() &&
           (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
            json[pos] == '\n' || json[pos] == ',')) {
      ++pos;
    }
    if (pos >= json.size()) {
      break;
    }
    if (json[pos] == ']') {
      closed = true;
      break;
    }
    if (json[pos] != '"') {
      complete = false;
      break;
    }
    const size_t q1 = pos;
    size_t q2 = q1 + 1;
    while (q2 < json.size() && json[q2] != '"') {
      if (json[q2] == '\\' && q2 + 1 < json.size()) {
        q2 += 2;
      } else {
        ++q2;
      }
    }
    if (q2 >= json.size()) {
      complete = false;
      break;
    }
    pos = q2 + 1;
    if (q2 > q1 + 1) {
      out->push_back(
          WidenUtf8(UnescapeJsonUtf8(json.substr(q1 + 1, q2 - (q1 + 1)))));
    }
  }
  if (!closed) {
    complete = false;
  }
  // Strip whitespace and drop empties (Python get_organize_whitelist), then
  // case-fold dedup.
  std::vector<std::wstring> cleaned;
  for (auto& item : *out) {
    size_t a = 0;
    size_t b = item.size();
    while (a < b && (item[a] == L' ' || item[a] == L'\t' || item[a] == L'\r' ||
                     item[a] == L'\n')) {
      ++a;
    }
    while (b > a && (item[b - 1] == L' ' || item[b - 1] == L'\t' ||
                     item[b - 1] == L'\r' || item[b - 1] == L'\n')) {
      --b;
    }
    if (a < b) {
      cleaned.push_back(item.substr(a, b - a));
    }
  }
  Dedup(&cleaned);
  *out = std::move(cleaned);
  return complete;
}

}  // namespace

std::vector<std::wstring> LoadWhitelist() {
  // Short cache: icon RMB used to re-read+parse JSON every click.
  std::lock_guard<std::mutex> lock(g_wl_cache_mu);
  const std::wstring path = WhitelistFile();
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  FILETIME write{};
  ULONGLONG fsize = 0;
  const bool have_stat =
      GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) != FALSE;
  if (have_stat) {
    write = fad.ftLastWriteTime;
    fsize = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (g_wl_have_cache && CompareFileTime(&write, &g_wl_cached_write) == 0 &&
        fsize == g_wl_cached_size) {
      g_wl_guard.MarkLoaded(true);  // 缓存只存完整结果
      return g_wl_cached;
    }
  } else if (g_wl_have_cache && g_wl_cached_write.dwLowDateTime == 0 &&
             g_wl_cached_write.dwHighDateTime == 0 && g_wl_cached_size == 0) {
    g_wl_guard.MarkLoaded(true);
    return g_wl_cached;
  }

  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    // 主文件不存在：.bak 完整则恢复，否则合法空表。
    std::string bak;
    std::vector<std::wstring> bak_names;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty() &&
        ParseWhitelistJson(bak, &bak_names)) {
      g_wl_guard.MarkLoaded(true);
      LogLine(L"[whitelist] main missing, restored from .bak");
      return bak_names;
    }
    g_wl_cached.clear();
    g_wl_cached_write = {};
    g_wl_cached_size = 0;
    g_wl_have_cache = true;
    g_wl_guard.MarkLoaded(true);
    return {};
  }
  std::vector<std::wstring> names;
  if (read && !json.empty() && ParseWhitelistJson(json, &names)) {
    g_wl_cached = names;
    g_wl_cached_write = write;
    g_wl_cached_size = fsize;
    g_wl_have_cache = true;
    g_wl_guard.MarkLoaded(true);
    return names;
  }
  // 主文件损坏/截断/读不出：完整 .bak 优先恢复（保存即修复主文件）。
  std::string bak;
  std::vector<std::wstring> bak_names;
  if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty() &&
      ParseWhitelistJson(bak, &bak_names)) {
    g_wl_guard.MarkLoaded(true);
    LogLine(L"[whitelist] main corrupt, restored from .bak");
    return bak_names;
  }
  // 降级：已读到的部分条目仍保护图标不被整理钉走，但保存被守卫拒绝，
  // 空表/部分表都不会覆盖磁盘原文。
  if (names.empty() && !bak.empty()) {
    ParseWhitelistJson(bak, &names);
  }
  g_wl_have_cache = false;
  g_wl_guard.MarkLoaded(false);
  LogLine(L"[whitelist] whitelist.json incomplete, refusing overwrite");
  return names;
}

bool WhitelistLoadedOk() { return g_wl_guard.loaded_ok(); }

bool SaveWhitelist(const std::vector<std::wstring>& names, bool allow_empty,
                   bool force) {
  std::vector<std::wstring> dedup = names;
  Dedup(&dedup);
  const std::wstring path = WhitelistFile();
  const bool disk_nonempty = !FileMissingOrTiny(path, 1);
  if (!g_wl_guard.CanSave(force, dedup.empty(), disk_nonempty, allow_empty)) {
    LogLine(L"[whitelist] skip SaveWhitelist: degraded load or empty "
            L"overwrite blocked");
    return false;
  }
  if (!force && g_wl_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(path)) {
    LogLine(L"[whitelist] skip SaveWhitelist: disk corrupt, never loaded");
    return false;
  }
  std::ostringstream out;
  out << "{\n  \"names\": [\n";
  for (size_t i = 0; i < dedup.size(); ++i) {
    out << "    \"" << EscapeJsonUtf8(NarrowUtf8(dedup[i])) << "\"";
    if (i + 1 < dedup.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]\n}\n";
  const bool ok = AtomicWriteUtf8File(path, out.str(), true, false, true);
  if (ok) {
    g_wl_guard.MarkSaved();
    // 写入成功后显式使缓存失效，避免同一时间戳粒度下 LoadWhitelist 命中旧缓存。
    {
      std::lock_guard<std::mutex> lock(g_wl_cache_mu);
      g_wl_have_cache = false;
    }
    LoadWhitelist();
  }
  return ok;
}

bool IsWhitelisted(const std::wstring& path_or_name,
                   const std::vector<std::wstring>& names) {
  for (const auto& p : names) {
    if (MatchOne(path_or_name, p)) {
      return true;
    }
  }
  return false;
}

void EditWhitelistDialog(HWND owner) {
  Ctx ctx;
  ctx.names = LoadWhitelist();

  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.user = &ctx;
  dlg.user_data_subdir = L"webview2-whitelist";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\whitelist.html");
  if (dlg.html_path.empty()) {
    MistAlert(owner, L"整理白名单", L"找不到 whitelist.html", MistMsgTone::Warn);
    return;
  }
  dlg.build_state = [&ctx]() { return BuildState(&ctx); };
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
    if (id == L"add") {
      const std::wstring value = MistJsonStringField(json, L"value");
      if (!value.empty()) {
        ctx.names.push_back(value);
        Dedup(&ctx.names);
        MistWebDialogPushState(&dlg);
      }
      return false;
    }
    if (id == L"edit") {
      const int index = MistJsonIntField(json, L"index", -1);
      const std::wstring value = MistJsonStringField(json, L"value");
      if (index >= 0 && index < static_cast<int>(ctx.names.size()) &&
          !value.empty()) {
        ctx.names[static_cast<size_t>(index)] = value;
        Dedup(&ctx.names);
        MistWebDialogPushState(&dlg);
      }
      return false;
    }
    if (id == L"del") {
      const int index = MistJsonIntField(json, L"index", -1);
      if (index >= 0 && index < static_cast<int>(ctx.names.size())) {
        ctx.names.erase(ctx.names.begin() + index);
        MistWebDialogPushState(&dlg);
      }
      return false;
    }
    if (id == L"save") {
      // 对话框保存是用户显式编辑结果，允许删到空；降级加载时守卫仍拒绝，
      // 保留对话框并提示，避免编辑无声丢失。
      if (!SaveWhitelist(ctx.names, /*allow_empty=*/true)) {
        ShowToast(L"保存失败：白名单文件损坏或磁盘不可写，未覆盖原文件");
        return false;
      }
      ctx.saved = true;
      return true;
    }
    if (id == L"cancel") {
      return true;
    }
    return false;
  };

  MistWebDialogRun(&dlg, L"整理白名单", 640, 500);
}
