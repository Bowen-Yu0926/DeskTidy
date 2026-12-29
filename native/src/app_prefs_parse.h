#pragma once

// App-prefs field parsing pure logic, extracted verbatim from
// app_prefs.cpp so the hostile/truncated-prefs surface (nested-key
// shadowing, integer overflow tokens, bool fallbacks) is
// headless-testable. Header-only, no Win32 — also runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_app_prefs_parse.cpp
// String/array fields stay in app_prefs.cpp (they need the paths_util
// UTF-8 codecs); everything here is byte-level JSON scanning.

#include <cstddef>
#include <string>

namespace prefsparse {

inline size_t FindPrefsKeyColon(const std::string& json, const char* key) {
  const std::string target = key ? key : "";
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const char c = json[i];
    if (c == '{' || c == '[') {
      ++depth;
      continue;
    }
    if (c == '}' || c == ']') {
      if (depth > 0) --depth;
      continue;
    }
    if (c == '"') {
      const size_t s = i + 1;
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
        return std::string::npos;
      }
      if (depth == 1 && (i - s) == target.size() &&
          json.compare(s, target.size(), target) == 0) {
        size_t q = i + 1;
        while (q < json.size() &&
               (json[q] == ' ' || json[q] == '\t' || json[q] == '\r' ||
                json[q] == '\n')) {
          ++q;
        }
        if (q < json.size() && json[q] == ':') {
          return q;
        }
      }
    }
  }
  return std::string::npos;
}

inline bool ParseBoolField(const std::string& json, const char* key, bool fallback) {
  size_t p = FindPrefsKeyColon(json, key);
  if (p == std::string::npos) {
    return fallback;
  }
  ++p;
  while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                             json[p] == '\r' || json[p] == '\n')) {
    ++p;
  }
  if (json.compare(p, 4, "true") == 0) {
    return true;
  }
  if (json.compare(p, 5, "false") == 0) {
    return false;
  }
  return fallback;
}

// Consume the numeric token at `p` in place. Returns false when the token is
// not a well-formed integer (no digits, or a value beyond `limit`), in which
// case the caller keeps its fallback. Deliberately non-throwing: this runs on
// the startup path with no top-level catch, so a truncated or hostile prefs
// file ("record_fps": -, "record_fps": 99999999999) must not terminate the app.
inline bool ConsumeIntToken(const std::string& json, size_t p, long long limit,
                     long long* out) {
  while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                             json[p] == '\r' || json[p] == '\n')) {
    ++p;
  }
  bool negative = false;
  if (p < json.size() && json[p] == '-') {
    negative = true;
    ++p;
  }
  const size_t digits_begin = p;
  long long value = 0;
  while (p < json.size() && json[p] >= '0' && json[p] <= '9') {
    const int digit = json[p] - '0';
    // Compare before multiplying so a long digit run cannot overflow.
    if (value > (limit - digit) / 10) {
      return false;  // saturate to the caller's fallback, never wrap
    }
    value = value * 10 + digit;
    ++p;
  }
  if (p == digits_begin) {
    return false;
  }
  *out = negative ? -value : value;
  return true;
}

// Locate the value of "key" and parse it as an integer no larger than limit.
inline bool FindIntField(const std::string& json, const char* key, long long limit,
                  long long* out) {
  const size_t p = FindPrefsKeyColon(json, key);
  if (p == std::string::npos) {
    return false;
  }
  return ConsumeIntToken(json, p + 1, limit, out);
}

inline int ParseIntField(const std::string& json, const char* key, int fallback) {
  long long v = 0;
  if (!FindIntField(json, key, 0x7FFFFFFF, &v)) {
    return fallback;
  }
  return static_cast<int>(v);
}

inline long long ParseInt64Field(const std::string& json, const char* key,
                          long long fallback) {
  long long v = 0;
  if (!FindIntField(json, key, 0x7FFFFFFFFFFFFFFFLL, &v)) {
    return fallback;
  }
  return v;
}

// Normalize the record microphone device string. Python used to persist a
// literal `""` (two quote characters) as the audio device; treat that and any
// other pure-quote / whitespace value as "no device" so ffmpeg never receives
// `audio=""""`.
inline std::wstring NormalizeRecordMic(const std::wstring& mic) {
  const std::wstring ws = L" \t\r\n";
  const size_t b = mic.find_first_not_of(ws);
  if (b == std::wstring::npos) {
    return {};
  }
  const size_t e = mic.find_last_not_of(ws);
  std::wstring t = mic.substr(b, e - b + 1);
  for (wchar_t c : t) {
    if (c != L'"' && c != L'\'' && c != L' ' && c != L'\t' && c != L'\r' &&
        c != L'\n') {
      return t;
    }
  }
  return {};
}

// 修复历史版本 app_prefs.cpp 在 "theme": "<val>, 处漏写闭合引号导致的 JSON 损坏，
// 仅精准匹配该单行形态并在逗号前补回引号，避免回退旧 .bak 丢失用户最新开关设置。
inline bool HealLegacyBrokenThemeQuote(std::string* json) {
  if (!json) return false;
  const std::string anchor = "\n  \"theme\": \"";
  const size_t pos = json->find(anchor);
  if (pos == std::string::npos) return false;
  const size_t val_start = pos + anchor.size();
  const size_t nl = json->find('\n', val_start);
  if (nl == std::string::npos || nl <= val_start) return false;
  size_t line_end = nl;
  if (line_end > val_start && (*json)[line_end - 1] == '\r') --line_end;
  if (line_end <= val_start || (*json)[line_end - 1] != ',') return false;
  if (line_end >= val_start + 2 && (*json)[line_end - 2] == '"') return false;
  if (json->find('"', val_start) < line_end) return false;
  json->insert(line_end - 1, 1, '"');
  return true;
}

}  // namespace prefsparse
