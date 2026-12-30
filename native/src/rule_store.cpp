#include "rule_store.h"

#include "log.h"
#include "paths_util.h"
#include "pin_store.h"
#include "rule_match_guard.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <vector>

namespace {

StoreLoadedGuard g_rules_guard;
StoreLoadedGuard g_categories_guard;

std::string Narrow(const std::wstring& ws) { return NarrowUtf8(ws); }

std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

std::string EscapeJson(const std::string& s) { return EscapeJsonUtf8(s); }

// Locale-invariant Unicode lowercase (Python str.lower). LCMapStringW covers
// non-ASCII letters that a naive A-Z fold would miss.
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

std::wstring BaseNameOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return path;
  }
  return path.substr(slash + 1);
}

bool ReadQuoted(const std::string& s, size_t* pos, std::string* out) {
  if (*pos >= s.size() || s[*pos] != '"') {
    return false;
  }
  ++(*pos);
  out->clear();
  while (*pos < s.size() && s[*pos] != '"') {
    if (s[*pos] == '\\' && *pos + 1 < s.size()) {
      ++(*pos);
      const char esc = s[*pos];
      switch (esc) {
        case 'n': out->push_back('\n'); ++(*pos); break;
        case 'r': out->push_back('\r'); ++(*pos); break;
        case 't': out->push_back('\t'); ++(*pos); break;
        case 'b': out->push_back('\b'); ++(*pos); break;
        case 'f': out->push_back('\f'); ++(*pos); break;
        case 'u': {
          if (*pos + 4 < s.size()) {
            unsigned cp = 0;
            bool ok = true;
            for (int k = 1; k <= 4; ++k) {
              const char h = s[*pos + k];
              cp <<= 4;
              if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
              else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
              else { ok = false; break; }
            }
            if (ok) {
              *pos += 5;
              if (cp >= 0xD800 && cp <= 0xDBFF && *pos + 6 <= s.size() &&
                  s[*pos] == '\\' && s[*pos + 1] == 'u') {
                unsigned low = 0;
                bool low_ok = true;
                for (int k = 0; k < 4; ++k) {
                  const char h = s[*pos + 2 + k];
                  low <<= 4;
                  if (h >= '0' && h <= '9') low |= static_cast<unsigned>(h - '0');
                  else if (h >= 'a' && h <= 'f') low |= static_cast<unsigned>(h - 'a' + 10);
                  else if (h >= 'A' && h <= 'F') low |= static_cast<unsigned>(h - 'A' + 10);
                  else { low_ok = false; break; }
                }
                if (low_ok && low >= 0xDC00 && low <= 0xDFFF) {
                  cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                  *pos += 6;
                }
              }
              if (cp < 0x80) {
                out->push_back(static_cast<char>(cp));
              } else if (cp < 0x800) {
                out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
              } else if (cp < 0x10000) {
                out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
              } else if (cp <= 0x10FFFF) {
                out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
              }
              break;
            }
          }
          out->push_back('u');
          ++(*pos);
          break;
        }
        default:
          out->push_back(esc);
          ++(*pos);
          break;
      }
    } else {
      out->push_back(s[(*pos)++]);
    }
  }
  if (*pos >= s.size() || s[*pos] != '"') {
    return false;
  }
  ++(*pos);
  return true;
}

// Filename matching (fnmatch + plain-pattern token boundary) lives in
// rule_match_guard.h: plain patterns no longer substring-match inside a
// longer ASCII word, so a short rule like "a" cannot organize nearly every
// file; explicit globs ("*a*") keep true substring behaviour.

// Legacy kind: extension tables (Python PRESET_EXTENSION_GROUPS). Used only to
// expand deprecated `kind:X` keys on load; matching never classifies by kind.
const wchar_t* const* KindExtensions(const std::wstring& kind) {
  static const wchar_t* image[] = {L".jpg", L".jpeg", L".png", L".gif", L".bmp",
                                   L".svg", L".webp", L".ico", L".tiff", nullptr};
  static const wchar_t* doc[] = {L".doc", L".docx", L".pdf", L".txt", L".xls",
                                 L".xlsx", L".ppt", L".pptx", L".md", L".rtf",
                                 nullptr};
  static const wchar_t* video[] = {L".mp4", L".avi", L".mkv", L".mov",
                                   L".wmv", L".flv", L".webm", nullptr};
  static const wchar_t* audio[] = {L".mp3", L".wav", L".flac", L".aac",
                                   L".ogg", L".wma", nullptr};
  static const wchar_t* archive[] = {L".zip", L".rar", L".7z", L".tar",
                                     L".gz", L".bz2", nullptr};
  if (kind == L"image") {
    return image;
  }
  if (kind == L"doc") {
    return doc;
  }
  if (kind == L"video") {
    return video;
  }
  if (kind == L"audio") {
    return audio;
  }
  if (kind == L"archive") {
    return archive;
  }
  return nullptr;
}

// An extension rule key is a leading-dot token with no wildcards (".pdf").
// Everything else is a filename rule (glob / plain name / "*").
bool IsExtensionKey(const std::wstring& key) {
  return !key.empty() && key[0] == L'.' &&
         key.find_first_of(L"*?[") == std::wstring::npos;
}

// Map a single loaded key to one or more rule entries. Legacy first-class
// syntax is translated to the current rule model (compat, no data loss):
//   name:=X / name:X -> X (filename rule: glob, or plain token-boundary)
//   kind:other        -> "*"
//   kind:<k>          -> each extension in that kind's group
void InsertNormalizedRule(RuleMap* rules, const std::wstring& key,
                          const std::string& val) {
  if (key.rfind(L"name:=", 0) == 0) {
    const std::wstring rest = key.substr(6);
    if (!rest.empty()) {
      (*rules)[rest] = val;
    }
    return;
  }
  if (key.rfind(L"name:", 0) == 0) {
    const std::wstring rest = key.substr(5);
    if (!rest.empty()) {
      (*rules)[rest] = val;
    }
    return;
  }
  if (key.rfind(L"kind:", 0) == 0) {
    const std::wstring kind = key.substr(5);
    if (kind == L"other") {
      (*rules)[L"*"] = val;
      return;
    }
    const wchar_t* const* exts = KindExtensions(kind);
    if (exts != nullptr) {
      for (int i = 0; exts[i]; ++i) {
        (*rules)[exts[i]] = val;
      }
    }
    return;
  }
  (*rules)[key] = val;
}

// ---------------------------------------------------------------------------
// Attribute rules — Fences 6 matches by more than name/extension.
//
// Kept as prefixed *patterns* rather than a new rule struct so every existing
// rules.json keeps working untouched, and so the RuleMap stays one
// pattern→fence map (insertion order = priority) that all callers already
// understand.
//
//   size:>10mb   size:<500kb   size:1mb..50mb     file size
//   age:>30d     age:<7d       age:1d..30d        mtime age
//   dir:<substr>                                  parent folder path contains
//
// Units: b/kb/mb/gb (case-insensitive); s/m/h/d/w for age.
// ---------------------------------------------------------------------------

// Parse "<number><unit>" → bytes (size) or seconds (age). Returns false on a
// malformed token so the caller can reject the rule at edit time.
bool ParseUnitValue(const std::wstring& token, bool is_age, long long* out) {
  if (!out || token.empty()) {
    return false;
  }
  size_t i = 0;
  bool any_digit = false;
  bool seen_dot = false;
  double number = 0.0;
  double frac_scale = 0.1;
  for (; i < token.size(); ++i) {
    const wchar_t c = token[i];
    if (c >= L'0' && c <= L'9') {
      any_digit = true;
      if (!seen_dot) {
        if (number > 1e12) {
          return false;  // overflow guard
        }
        number = number * 10.0 + static_cast<double>(c - L'0');
      } else {
        number += static_cast<double>(c - L'0') * frac_scale;
        frac_scale *= 0.1;
      }
      continue;
    }
    if (c == L'.' && any_digit && !seen_dot) {
      seen_dot = true;
      continue;
    }
    break;
  }
  if (!any_digit) {
    return false;
  }
  std::wstring unit;
  for (; i < token.size(); ++i) {
    wchar_t c = token[i];
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    unit.push_back(c);
  }
  long long mult = 1;
  if (is_age) {
    if (unit == L"s" || unit.empty()) {
      mult = 1;
    } else if (unit == L"m") {
      mult = 60;
    } else if (unit == L"h") {
      mult = 3600;
    } else if (unit == L"d") {
      mult = 86400;
    } else if (unit == L"w") {
      mult = 604800;
    } else {
      return false;
    }
  } else {
    if (unit == L"b" || unit.empty()) {
      mult = 1;
    } else if (unit == L"kb") {
      mult = 1024;
    } else if (unit == L"mb") {
      mult = 1024 * 1024;
    } else if (unit == L"gb") {
      mult = 1024LL * 1024 * 1024;
    } else {
      return false;
    }
  }
  const double scaled = number * static_cast<double>(mult) + 0.5;
  if (!(scaled >= 0.0) || scaled >= 9223372036854774784.0) {
    return false;
  }
  *out = static_cast<long long>(scaled);
  return true;
}

enum class AttrOp { Greater, Less, Between };

struct AttrRule {
  bool valid = false;
  AttrOp op = AttrOp::Greater;
  long long lo = 0;
  long long hi = 0;
  std::wstring text;  // dir: substring (already folded)
};

// Parse the ">N" / "<N" / "N..M" body shared by size: and age:.
bool ParseRangeBody(const std::wstring& body, bool is_age, AttrRule* rule) {
  if (!rule || body.empty()) {
    return false;
  }
  if (body[0] == L'>') {
    if (!ParseUnitValue(body.substr(1), is_age, &rule->lo)) {
      return false;
    }
    rule->op = AttrOp::Greater;
    return true;
  }
  if (body[0] == L'<') {
    if (!ParseUnitValue(body.substr(1), is_age, &rule->lo)) {
      return false;
    }
    rule->op = AttrOp::Less;
    return true;
  }
  const size_t dots = body.find(L"..");
  if (dots == std::wstring::npos) {
    return false;
  }
  std::wstring lhs = body.substr(0, dots);
  const std::wstring rhs = body.substr(dots + 2);
  // Inherit trailing unit when omitted on lhs (e.g. "1.5..10mb" -> "1.5mb..10mb").
  bool lhs_has_alpha = false;
  for (wchar_t c : lhs) {
    if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')) {
      lhs_has_alpha = true;
      break;
    }
  }
  if (!lhs_has_alpha) {
    size_t u = 0;
    while (u < rhs.size() && ((rhs[u] >= L'0' && rhs[u] <= L'9') || rhs[u] == L'.')) {
      ++u;
    }
    lhs += rhs.substr(u);
  }
  if (!ParseUnitValue(lhs, is_age, &rule->lo) ||
      !ParseUnitValue(rhs, is_age, &rule->hi)) {
    return false;
  }
  if (rule->hi < rule->lo) {
    std::swap(rule->lo, rule->hi);
  }
  rule->op = AttrOp::Between;
  return true;
}

bool StartsWithIgnoreCaseAscii(const std::wstring& s, const wchar_t* prefix) {
  size_t i = 0;
  for (; prefix[i] != L'\0'; ++i) {
    if (i >= s.size()) return false;
    wchar_t a = s[i];
    wchar_t b = prefix[i];
    if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
    if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
    if (a != b) return false;
  }
  return true;
}

// Classify a rule key. Returns false for plain name/extension rules so the
// hot path can skip attribute handling entirely.
bool ParseAttrRule(const std::wstring& key, AttrRule* rule) {
  if (!rule) {
    return false;
  }
  *rule = AttrRule{};
  if (StartsWithIgnoreCaseAscii(key, L"size:")) {
    rule->valid = ParseRangeBody(key.substr(5), /*is_age=*/false, rule);
    return true;
  }
  if (StartsWithIgnoreCaseAscii(key, L"age:")) {
    rule->valid = ParseRangeBody(key.substr(4), /*is_age=*/true, rule);
    return true;
  }
  if (StartsWithIgnoreCaseAscii(key, L"dir:")) {
    rule->text = FoldLower(key.substr(4));
    rule->valid = !rule->text.empty();
    return true;
  }
  return false;
}

}  // namespace

std::string& RuleMap::operator[](const std::wstring& key) {
  const auto it = index_.find(key);
  if (it != index_.end()) {
    return order_[it->second].second;
  }
  index_[key] = order_.size();
  order_.emplace_back(key, std::string{});
  folded_.push_back(FoldLower(key));
  return order_.back().second;
}

const std::wstring& RuleMap::FoldedKey(size_t i) const {
  static const std::wstring kEmpty;
  return i < folded_.size() ? folded_[i] : kEmpty;
}

std::wstring ExtOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  const size_t dot = path.find_last_of(L'.');
  if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
    return L"";
  }
  std::wstring ext = path.substr(dot);
  for (auto& ch : ext) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  return ext;
}

std::wstring RuleFilePath() {
  // U4 portable + single source of truth: route through NativeDataDir() so
  // rules.json follows the resolved data root (portable.txt / --portable).
  return JoinPath(NativeDataDir(), L"rules.json");
}

RuleMap DefaultRules() {
  // 两页模型：快捷方式 → 软件分区；其余文件（文档/图片等）→ 文档分区。
  // 旧版曾把 .docx/.xlsx 指到 system_common（常用），一键整理后文档会
  // 堆在工作页或看起来像「没进分区」。
  return {
      {L".lnk", "system_software"},
      {L".exe", "system_software"},
      {L".url", "system_software"},
      {L".pdf", "system_docs"},
      {L".docx", "system_docs"},
      {L".doc", "system_docs"},
      {L".xls", "system_docs"},
      {L".xlsx", "system_docs"},
      {L".ppt", "system_docs"},
      {L".pptx", "system_docs"},
      {L".txt", "system_docs"},
      {L".md", "system_docs"},
      {L".rtf", "system_docs"},
      {L".png", "system_docs"},
      {L".jpg", "system_docs"},
      {L".jpeg", "system_docs"},
      {L".zip", "system_docs"},
      {L"*", "system_docs"},
  };
}

namespace {

bool IsSoftwareExtensionKey(const std::wstring& key) {
  const std::wstring lower = FoldLower(key);
  return lower == L".lnk" || lower == L".url" || lower == L".exe";
}

// 把仍指向 system_common 的文档类扩展名 / 通配迁到 system_docs。
int MigrateDocumentRulesLocked(RuleMap* rules) {
  if (!rules) {
    return 0;
  }
  int n = 0;
  for (auto& kv : *rules) {
    if (kv.second != "system_common") {
      continue;
    }
    if (kv.first == L"*") {
      kv.second = "system_docs";
      ++n;
      continue;
    }
    if (IsExtensionKey(kv.first) && !IsSoftwareExtensionKey(kv.first)) {
      kv.second = "system_docs";
      ++n;
    }
  }
  return n;
}

bool ExtractObject(const std::string& json, const char* key, std::string* out);

}  // namespace

RuleMap LoadRules() {
  auto parse_rules_json = [](const std::string& raw_json,
                             bool* out_ok) -> RuleMap {
    if (out_ok) {
      *out_ok = false;
    }
    RuleMap rules;
    bool complete = JsonTextLooksComplete(raw_json);
    std::string json;
    if (!ExtractObject(raw_json, "rules", &json) || json.size() < 2 ||
        json.front() != '{') {
      return rules;
    }
    size_t pos = 1;
    bool closed = false;
    while (pos < json.size()) {
      while (pos < json.size() &&
             (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' ||
              json[pos] == '\t' || json[pos] == ',')) {
        ++pos;
      }
      if (pos >= json.size()) {
        break;
      }
      if (json[pos] == '}') {
        closed = true;
        break;
      }
      std::string key;
      if (!ReadQuoted(json, &pos, &key)) {
        complete = false;
        break;
      }
      pos = json.find(':', pos);
      if (pos == std::string::npos) {
        complete = false;
        break;
      }
      ++pos;
      while (pos < json.size() &&
             (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' ||
              json[pos] == '\t')) {
        ++pos;
      }
      if (pos >= json.size()) {
        complete = false;
        break;
      }
      if (json[pos] != '"') {
        // 非字符串值读不出目标分区：跳过展示但标记不完整。
        // 遇到 null 或嵌套对象/数组时按嵌套深度跳过，避免被内层 } 提前截断。
        complete = false;
        int depth = 0;
        bool in_str = false;
        while (pos < json.size()) {
          const char ch = json[pos];
          if (in_str) {
            if (ch == '\\' && pos + 1 < json.size()) {
              pos += 2;
              continue;
            }
            if (ch == '"') {
              in_str = false;
            }
          } else {
            if (ch == '"') {
              in_str = true;
            } else if (ch == '{' || ch == '[') {
              ++depth;
            } else if (ch == '}' || ch == ']') {
              if (depth == 0) {
                break;
              }
              --depth;
            } else if (ch == ',' && depth == 0) {
              break;
            }
          }
          ++pos;
        }
        continue;
      }
      std::string val;
      if (!ReadQuoted(json, &pos, &val)) {
        complete = false;
        break;
      }
      if (!key.empty() && !val.empty()) {
        InsertNormalizedRule(&rules, Widen(key), val);
      }
    }
    if (out_ok) {
      *out_ok = closed && complete;
    }
    return rules;
  };
  const std::wstring path = RuleFilePath();
  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    std::string bak;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty()) {
      bool bak_ok = false;
      RuleMap bak_rules = parse_rules_json(bak, &bak_ok);
      if (bak_ok) {
        g_rules_guard.MarkLoaded(true);
        LogLine(L"[rules] main missing, restored from .bak");
        MigrateDocumentRulesLocked(&bak_rules);
        return bak_rules;
      }
    }
    g_rules_guard.MarkLoaded(true);  // 不存在 = 首次运行默认规则
    return DefaultRules();
  }
  bool parsed_ok = false;
  RuleMap rules;
  if (read && !json.empty()) {
    rules = parse_rules_json(json, &parsed_ok);
    if (parsed_ok) {
      // 合法空规则表 {"rules": {}} 不应复活为 DefaultRules()。
      g_rules_guard.MarkLoaded(true);
      MigrateDocumentRulesLocked(&rules);
      return rules;
    }
  }
  std::string bak;
  if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty()) {
    bool bak_ok = false;
    RuleMap bak_rules = parse_rules_json(bak, &bak_ok);
    if (bak_ok) {
      g_rules_guard.MarkLoaded(true);
      LogLine(L"[rules] main corrupt, restored from .bak");
      MigrateDocumentRulesLocked(&bak_rules);
      return bak_rules;
    }
  }
  // 降级回落默认规则仅供本次整理/展示；保存被守卫拒绝，
  // 默认规则不会覆盖磁盘上的用户规则原文。
  g_rules_guard.MarkLoaded(false);
  LogLine(L"[rules] rules.json incomplete, refusing overwrite");
  return DefaultRules();
}

bool RulesLoadedOk() { return g_rules_guard.loaded_ok(); }

bool SaveRules(const RuleMap& rules, bool force) {
  if (!g_rules_guard.CanSave(force)) {
    LogLine(L"[rules] skip SaveRules: load was degraded");
    return false;
  }
  if (!force && g_rules_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(RuleFilePath())) {
    LogLine(L"[rules] skip SaveRules: disk corrupt, never loaded");
    return false;
  }
  std::ostringstream out;
  out << "{\n  \"rules\": {\n";
  size_t i = 0;
  for (const auto& kv : rules) {
    out << "    \"" << EscapeJson(Narrow(kv.first)) << "\":\""
        << EscapeJson(kv.second) << "\"";
    if (++i < rules.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  }\n}\n";
  const bool ok =
      AtomicWriteUtf8File(RuleFilePath(), out.str(), true, false, true);
  if (ok) {
    g_rules_guard.MarkSaved();
  }
  return ok;
}

std::string ValidateRule(const std::wstring& pattern, const std::string& fence_id) {
  if (fence_id.empty()) {
    return "分区 id 为空";
  }
  if (pattern.empty()) {
    return "规则为空";
  }
  if (pattern == L"*") {
    return "";
  }
  if (pattern.rfind(L"name:=", 0) == 0 || pattern.rfind(L"name:", 0) == 0) {
    return "name:/name:= 已废弃：请直接填写文件名或通配符（如 报告、*.pdf）";
  }
  if (pattern.rfind(L"kind:", 0) == 0) {
    return "kind: 已废弃：请改用扩展名规则（如 .pdf）";
  }
  // Attribute rules (Fences 6 parity): size:/age:/dir:. Validate the syntax
  // here so a typo is rejected at edit time instead of silently never matching.
  {
    AttrRule ar;
    if (ParseAttrRule(pattern, &ar)) {
      if (!ar.valid) {
        return "属性规则格式无效：size:>10mb / size:1mb..50mb / "
               "age:>30d / dir:下载";
      }
      return "";
    }
  }
  // Glob / extension: reject unterminated character classes.
  int depth = 0;
  for (wchar_t ch : pattern) {
    if (ch == L'[') {
      ++depth;
    } else if (ch == L']') {
      --depth;
    }
    if (depth < 0) {
      return "字符类缺少 '['";
    }
  }
  if (depth != 0) {
    return "字符类缺少 ']'";
  }
  return "";
}

std::string ResolveFenceId(const std::wstring& path, bool is_link,
                           const std::unordered_map<std::wstring, std::string>& pins,
                           const RuleMap& rules,
                           const std::string& fallback_software,
                           const std::string& fallback_common) {
  const auto pit = pins.find(NormalizePinKey(path));
  if (pit != pins.end()) {
    return pit->second;
  }
  const std::wstring name = BaseNameOf(path);
  std::wstring ext = ExtOf(path);
  if (ext.empty() && is_link) {
    ext = L".lnk";
  }

  // Lazily-filled attributes for the attribute rules. One GetFileAttributesExW
  // per resolve, and only when a size:/age:/dir: rule actually exists.
  bool attrs_loaded = false;
  bool attrs_ok = false;
  bool attrs_is_dir = false;
  long long file_size = 0;
  long long age_seconds = 0;
  bool parent_dir_loaded = false;
  std::wstring parent_dir;
  auto get_parent_dir = [&]() -> const std::wstring& {
    if (!parent_dir_loaded) {
      parent_dir_loaded = true;
      const size_t slash = path.find_last_of(L"\\/");
      if (slash != std::wstring::npos) {
        parent_dir = FoldLower(path.substr(0, slash));
      }
    }
    return parent_dir;
  };
  auto load_attrs = [&]() {
    if (attrs_loaded) {
      return;
    }
    attrs_loaded = true;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
      return;
    }
    attrs_ok = true;
    attrs_is_dir = (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    ULARGE_INTEGER sz{};
    sz.LowPart = fa.nFileSizeLow;
    sz.HighPart = fa.nFileSizeHigh;
    file_size = static_cast<long long>(sz.QuadPart);
    ULARGE_INTEGER mt{};
    mt.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    mt.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    // FILETIME → 100ns since 1601. Convert to "age in seconds" against now.
    const ULONGLONG ft_ticks = mt.QuadPart;
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER now{};
    now.LowPart = now_ft.dwLowDateTime;
    now.HighPart = now_ft.dwHighDateTime;
    if (now.QuadPart > ft_ticks) {
      age_seconds = static_cast<long long>((now.QuadPart - ft_ticks) / 10000000ULL);
    }
  };
  // Pass 0: attribute rules (size / age / dir). Evaluated before extension and
  // name so an explicit size/age/dir condition can win over a broad glob —
  // otherwise "*.zip" would always beat "size:>100mb".
  for (const auto& kv : rules) {
    AttrRule ar;
    if (!ParseAttrRule(kv.first, &ar) || !ar.valid) {
      continue;
    }
    bool hit = false;
    if (!ar.text.empty()) {
      hit = get_parent_dir().find(ar.text) != std::wstring::npos;
    } else {
      load_attrs();
      const bool is_age_rule = StartsWithIgnoreCaseAscii(kv.first, L"age:");
      if (attrs_ok && (is_age_rule || (!attrs_is_dir && !is_link))) {
        const long long v = is_age_rule ? age_seconds : file_size;
        switch (ar.op) {
          case AttrOp::Greater:
            hit = v > ar.lo;
            break;
          case AttrOp::Less:
            hit = v < ar.lo;
            break;
          case AttrOp::Between:
            hit = v >= ar.lo && v <= ar.hi;
            break;
        }
      }
    }
    if (hit) {
      return kv.second;
    }
  }

  // Pass 1: extension exact, case-insensitive (Python match_extension —
  // extension priority; rule extensions are compared after str.lower()).
  {
    const std::wstring want_ext = FoldLower(ext);
    size_t idx = 0;
    for (const auto& kv : rules) {
      if (IsExtensionKey(kv.first) && rules.FoldedKey(idx) == want_ext) {
        return kv.second;
      }
      ++idx;
    }
  }
  // Pass 2: filename rules — glob, or plain pattern on a token boundary
  // (rule_match_guard.h; was fnmatch OR raw substring).
  const std::wstring lower_name = FoldLower(name);
  size_t idx = 0;
  for (const auto& kv : rules) {
    if (IsExtensionKey(kv.first)) {
      ++idx;
      continue;
    }
    // Attribute keys are not name patterns — never fnmatch them.
    AttrRule probe;
    if (ParseAttrRule(kv.first, &probe)) {
      ++idx;
      continue;
    }
    const std::wstring& pat = rules.FoldedKey(idx);
    if (pat.empty()) {
      ++idx;
      continue;
    }
    if (rule_match::NameMatches(lower_name, pat)) {
      return kv.second;
    }
    ++idx;
  }
  return is_link ? fallback_software : fallback_common;
}

// ---------------------------------------------------------------------------
// U1 organize categories (filename_rules / category_fence_map). Persisted in a
// dedicated organize_categories.json so the pattern->fence `rules` schema and
// these category maps never clobber each other.
// ---------------------------------------------------------------------------
namespace {

std::wstring CategoryFilePath() {
  return JoinPath(NativeDataDir(), L"organize_categories.json");
}

// Extract the `{...}` object that follows a top-level `"key":` in `json`.
bool ExtractObject(const std::string& json, const char* key, std::string* out) {
  const std::string target_key(key);
  int depth = 0;
  bool in_str = false;
  for (size_t i = 0; i < json.size(); ++i) {
    const char c = json[i];
    if (in_str) {
      if (c == '\\' && i + 1 < json.size()) {
        ++i;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '{') {
      ++depth;
      continue;
    }
    if (c == '}') {
      --depth;
      continue;
    }
    if (c == '"') {
      const size_t str_start = i + 1;
      ++i;
      while (i < json.size()) {
        if (json[i] == '\\' && i + 1 < json.size()) {
          i += 2;
          continue;
        }
        if (json[i] == '"') {
          break;
        }
        ++i;
      }
      if (i >= json.size()) {
        return false;
      }
      if (depth == 1 && (i - str_start) == target_key.size() &&
          json.compare(str_start, target_key.size(), target_key) == 0) {
        size_t p = i + 1;
        while (p < json.size() &&
               (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' ||
                json[p] == '\n')) {
          ++p;
        }
        if (p >= json.size() || json[p] != ':') {
          continue;
        }
        ++p;
        while (p < json.size() &&
               (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' ||
                json[p] == '\n')) {
          ++p;
        }
        if (p >= json.size() || json[p] != '{') {
          return false;
        }
        int obj_depth = 0;
        bool obj_str = false;
        size_t j = p;
        for (; j < json.size(); ++j) {
          const char ch = json[j];
          if (obj_str) {
            if (ch == '\\' && j + 1 < json.size()) {
              ++j;
            } else if (ch == '"') {
              obj_str = false;
            }
            continue;
          }
          if (ch == '"') {
            obj_str = true;
          } else if (ch == '{') {
            ++obj_depth;
          } else if (ch == '}') {
            --obj_depth;
            if (obj_depth == 0) {
              ++j;
              break;
            }
          }
        }
        if (obj_depth != 0) {
          return false;
        }
        out->assign(json, p, j - p);
        return true;
      }
    }
  }
  return false;
}

CategoryFenceMap ParseStrStrObject(const std::string& obj,
                                   bool* out_ok = nullptr) {
  CategoryFenceMap out;
  bool complete = true;
  size_t pos = 0;
  while (true) {
    const size_t kq = obj.find('"', pos);
    if (kq == std::string::npos) {
      break;
    }
    size_t i = kq;
    std::string key;
    if (!ReadQuoted(obj, &i, &key)) {
      complete = false;
      break;
    }
    const size_t colon = obj.find(':', i);
    if (colon == std::string::npos) {
      complete = false;
      break;
    }
    size_t v = colon + 1;
    while (v < obj.size() && (obj[v] == ' ' || obj[v] == '\t' ||
                              obj[v] == '\r' || obj[v] == '\n')) {
      ++v;
    }
    if (v >= obj.size()) {
      complete = false;
      break;
    }
    if (obj[v] != '"') {
      // 非字符串值读不出目标分区：跳过完整 JSON 值（追踪引号与嵌套深度），
      // 避免被内层 '}' 或字符串内 ',' 提前截断，同时标记不完整。
      complete = false;
      int nest = 0;
      bool in_s = false;
      while (v < obj.size()) {
        const char ch = obj[v];
        if (in_s) {
          if (ch == '\\' && v + 1 < obj.size()) {
            v += 2;
            continue;
          }
          if (ch == '"') in_s = false;
          ++v;
          continue;
        }
        if (ch == '"') {
          in_s = true;
        } else if (ch == '{' || ch == '[') {
          ++nest;
        } else if (ch == '}' || ch == ']') {
          if (nest == 0) break;
          --nest;
        } else if (ch == ',' && nest == 0) {
          break;
        }
        ++v;
      }
      pos = (v < obj.size() && obj[v] == ',') ? (v + 1) : v;
      continue;
    }
    i = v;
    std::string val;
    if (!ReadQuoted(obj, &i, &val)) {
      complete = false;
      break;
    }
    if (!key.empty() && !val.empty()) {
      out[key] = val;
    }
    pos = i;
  }
  if (out_ok) {
    *out_ok = complete;
  }
  return out;
}

FilenameRulesMap ParseStrListObject(const std::string& obj,
                                    bool* out_ok = nullptr) {
  FilenameRulesMap out;
  bool complete = true;
  size_t pos = 0;
  while (true) {
    const size_t kq = obj.find('"', pos);
    if (kq == std::string::npos) {
      break;
    }
    size_t i = kq;
    std::string key;
    if (!ReadQuoted(obj, &i, &key)) {
      complete = false;
      break;
    }
    const size_t colon = obj.find(':', i);
    if (colon == std::string::npos) {
      complete = false;
      break;
    }
    // 值必须是紧随冒号的数组；找 '[' 跨过非数组值会把下一条的数组
    // 误认成本条，标记不完整并停。
    size_t lb = colon + 1;
    while (lb < obj.size() && (obj[lb] == ' ' || obj[lb] == '\t' ||
                               obj[lb] == '\r' || obj[lb] == '\n')) {
      ++lb;
    }
    if (lb >= obj.size() || obj[lb] != '[') {
      complete = false;
      break;
    }
    size_t rb = std::string::npos;
    bool in_str = false;
    for (size_t k = lb + 1; k < obj.size(); ++k) {
      const char c = obj[k];
      if (in_str) {
        if (c == '\\' && k + 1 < obj.size()) {
          ++k;
        } else if (c == '"') {
          in_str = false;
        }
        continue;
      }
      if (c == '"') {
        in_str = true;
      } else if (c == ']') {
        rb = k;
        break;
      }
    }
    if (rb == std::string::npos) {
      complete = false;
      break;
    }
    const std::string arr = obj.substr(lb + 1, rb - lb - 1);
    std::vector<std::wstring> pats;
    size_t q = 0;
    while (true) {
      const size_t a = arr.find('"', q);
      if (a == std::string::npos) {
        // 数组尾部只允许空白/逗号；其余（数字/对象等非字符串元素）
        // 读不出模式，标记不完整。
        for (size_t k = q; k < arr.size(); ++k) {
          const char c = arr[k];
          if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != ',') {
            complete = false;
            break;
          }
        }
        break;
      }
      for (size_t k = q; k < a; ++k) {
        const char c = arr[k];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != ',') {
          complete = false;
          break;
        }
      }
      size_t j = a;
      std::string val;
      if (!ReadQuoted(arr, &j, &val)) {
        complete = false;
        break;
      }
      if (!val.empty()) {
        pats.push_back(Widen(val));
      }
      q = j;
    }
    if (!key.empty()) {
      out[key] = pats;
    }
    pos = rb + 1;
  }
  if (out_ok) {
    *out_ok = complete;
  }
  return out;
}

bool AtomicWriteCategories(const std::string& json) {
  return AtomicWriteUtf8File(CategoryFilePath(), json, true, false, true);
}

// 解析类别文件全文。complete=false：结构损坏/截断/任一半字段畸形；
// 两半已读到的部分仍填入（降级展示/整理用）。
bool ParseCategoriesJson(const std::string& json, CategoryFenceMap* fence_map,
                         FilenameRulesMap* filename_rules) {
  fence_map->clear();
  filename_rules->clear();
  bool complete = JsonTextLooksComplete(json);
  std::string obj;
  if (json.find("\"category_fence_map\"") != std::string::npos) {
    bool ok = false;
    if (ExtractObject(json, "category_fence_map", &obj)) {
      *fence_map = ParseStrStrObject(obj, &ok);
    }
    complete = complete && ok;
  }
  if (json.find("\"filename_rules\"") != std::string::npos) {
    bool ok = false;
    if (ExtractObject(json, "filename_rules", &obj)) {
      *filename_rules = ParseStrListObject(obj, &ok);
    }
    complete = complete && ok;
  }
  return complete;
}

void LoadCategories(CategoryFenceMap* fence_map,
                    FilenameRulesMap* filename_rules) {
  fence_map->clear();
  filename_rules->clear();
  const std::wstring path = CategoryFilePath();
  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    std::string bak;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty() &&
        ParseCategoriesJson(bak, fence_map, filename_rules)) {
      g_categories_guard.MarkLoaded(true);
      LogLine(L"[categories] main missing, restored from .bak");
      return;
    }
    fence_map->clear();
    filename_rules->clear();
    g_categories_guard.MarkLoaded(true);  // 不存在 = 合法空
    return;
  }
  if (read && !json.empty() &&
      ParseCategoriesJson(json, fence_map, filename_rules)) {
    g_categories_guard.MarkLoaded(true);
    return;
  }
  std::string bak;
  CategoryFenceMap bak_fence;
  FilenameRulesMap bak_rules;
  if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty() &&
      ParseCategoriesJson(bak, &bak_fence, &bak_rules)) {
    *fence_map = std::move(bak_fence);
    *filename_rules = std::move(bak_rules);
    g_categories_guard.MarkLoaded(true);
    LogLine(L"[categories] main corrupt, restored from .bak");
    return;
  }
  // 降级：保留已读到的部分（ParseCategoriesJson 已填），保存被拒绝。
  g_categories_guard.MarkLoaded(false);
  LogLine(L"[categories] organize_categories.json incomplete, refusing "
          L"overwrite");
}

bool SaveCategories(const CategoryFenceMap& fence_map,
                    const FilenameRulesMap& filename_rules, bool force) {
  if (!g_categories_guard.CanSave(force)) {
    LogLine(L"[categories] skip SaveCategories: load was degraded");
    return false;
  }
  if (!force && g_categories_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(CategoryFilePath())) {
    LogLine(L"[categories] skip SaveCategories: disk corrupt, never loaded");
    return false;
  }
  std::ostringstream out;
  out << "{\n  \"category_fence_map\": {\n";
  size_t i = 0;
  for (const auto& kv : fence_map) {
    out << "    \"" << EscapeJson(kv.first) << "\":\"" << EscapeJson(kv.second)
        << "\"";
    if (++i < fence_map.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  },\n  \"filename_rules\": {\n";
  i = 0;
  for (const auto& kv : filename_rules) {
    out << "    \"" << EscapeJson(kv.first) << "\":[";
    for (size_t j = 0; j < kv.second.size(); ++j) {
      if (j) {
        out << ",";
      }
      out << "\"" << EscapeJson(Narrow(kv.second[j])) << "\"";
    }
    out << "]";
    if (++i < filename_rules.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  }\n}\n";
  const bool ok = AtomicWriteCategories(out.str());
  if (ok) {
    g_categories_guard.MarkSaved();
  }
  return ok;
}

}  // namespace

CategoryFenceMap LoadCategoryFenceMap() {
  CategoryFenceMap fence_map;
  FilenameRulesMap filename_rules;
  LoadCategories(&fence_map, &filename_rules);
  return fence_map;
}

FilenameRulesMap LoadFilenameRules() {
  CategoryFenceMap fence_map;
  FilenameRulesMap filename_rules;
  LoadCategories(&fence_map, &filename_rules);
  return filename_rules;
}

void LoadCategoriesBoth(CategoryFenceMap* fence_map,
                        FilenameRulesMap* filename_rules) {
  LoadCategories(fence_map, filename_rules);
}

std::string ResolveCategoryFenceId(const std::wstring& path,
                                   const CategoryFenceMap& cat_map,
                                   const FilenameRulesMap& filename_rules) {
  if (path.empty() || cat_map.empty() || filename_rules.empty()) {
    return {};
  }
  const std::wstring lower_name = FoldLower(BaseNameOf(path));
  if (lower_name.empty()) {
    return {};
  }
  for (const auto& kv : filename_rules) {
    if (kv.first.empty() || kv.second.empty()) {
      continue;
    }
    bool hit = false;
    for (const auto& pat_raw : kv.second) {
      const std::wstring pat = FoldLower(pat_raw);
      if (pat.empty()) {
        continue;
      }
      if (rule_match::NameMatches(lower_name, pat)) {
        hit = true;
        break;
      }
    }
    if (!hit) {
      continue;
    }
    const auto fit = cat_map.find(kv.first);
    if (fit != cat_map.end() && !fit->second.empty()) {
      return fit->second;
    }
  }
  return {};
}

bool CategoriesLoadedOk() { return g_categories_guard.loaded_ok(); }

bool SaveCategoryFenceMap(const CategoryFenceMap& map, bool force) {
  CategoryFenceMap fence_map = map;
  FilenameRulesMap filename_rules = LoadFilenameRules();
  // 单侧保存依赖磁盘读回另一半：若磁盘已降级（loaded_ok=false），即使 force=true
  // 也不得盲写空另一半抹除用户规则。
  if (force && !g_categories_guard.loaded_ok()) {
    LogLine(L"[categories] refuse forced single-side SaveCategoryFenceMap on degraded disk");
    return false;
  }
  return SaveCategories(fence_map, filename_rules, force);
}

bool SaveFilenameRules(const FilenameRulesMap& map, bool force) {
  CategoryFenceMap fence_map = LoadCategoryFenceMap();
  FilenameRulesMap filename_rules = map;
  if (force && !g_categories_guard.loaded_ok()) {
    LogLine(L"[categories] refuse forced single-side SaveFilenameRules on degraded disk");
    return false;
  }
  return SaveCategories(fence_map, filename_rules, force);
}

// ---------------------------------------------------------------------------
// U1 editable single-line forms for the settings UI.
// ---------------------------------------------------------------------------
namespace {
std::vector<std::wstring> SplitBy(const std::wstring& s, wchar_t sep) {
  std::vector<std::wstring> out;
  size_t start = 0;
  while (start <= s.size()) {
    const size_t pos = s.find(sep, start);
    const size_t end = pos == std::wstring::npos ? s.size() : pos;
    std::wstring part = s.substr(start, end - start);
    size_t a = part.find_first_not_of(L" \t");
    size_t b = part.find_last_not_of(L" \t");
    if (a != std::wstring::npos) {
      part = part.substr(a, b - a + 1);
    } else {
      part.clear();
    }
    if (!part.empty()) {
      out.push_back(part);
    }
    if (pos == std::wstring::npos) {
      break;
    }
    start = pos + 1;
  }
  return out;
}
}  // namespace

std::wstring SerializeCategoryFenceMap(const CategoryFenceMap& map) {
  std::wstring out;
  for (const auto& kv : map) {
    if (!out.empty()) {
      out += L"; ";
    }
    out += Widen(kv.first) + L"=" + Widen(kv.second);
  }
  return out;
}

CategoryFenceMap ParseCategoryFenceMapText(const std::wstring& text) {
  CategoryFenceMap out;
  for (const auto& part : SplitBy(text, L';')) {
    const size_t eq = part.find(L'=');
    if (eq == std::wstring::npos) {
      continue;
    }
    const std::wstring cat = part.substr(0, eq);
    const std::wstring fence = part.substr(eq + 1);
    if (!cat.empty() && !fence.empty()) {
      out[Narrow(cat)] = Narrow(fence);
    }
  }
  return out;
}

std::wstring SerializeFilenameRules(const FilenameRulesMap& map) {
  std::wstring out;
  for (const auto& kv : map) {
    if (!out.empty()) {
      out += L"; ";
    }
    out += Widen(kv.first) + L"=";
    for (size_t i = 0; i < kv.second.size(); ++i) {
      if (i) {
        out += L",";
      }
      out += kv.second[i];
    }
  }
  return out;
}

FilenameRulesMap ParseFilenameRulesText(const std::wstring& text) {
  FilenameRulesMap out;
  for (const auto& part : SplitBy(text, L';')) {
    const size_t eq = part.find(L'=');
    if (eq == std::wstring::npos) {
      continue;
    }
    const std::wstring cat = part.substr(0, eq);
    std::vector<std::wstring> pats = SplitBy(part.substr(eq + 1), L',');
    if (!cat.empty() && !pats.empty()) {
      out[Narrow(cat)] = pats;
    }
  }
  return out;
}
