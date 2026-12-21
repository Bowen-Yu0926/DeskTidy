#pragma once

// Pin store pure logic (key normalisation, pins.json parse/serialise,
// set/clear/find), extracted verbatim from pin_store.cpp so the data-loss
// surface (truncated/corrupt pins.json, surrogate-pair paths,
// extended-length prefixes) is headless-testable. Header-only, no Win32.
// Also runs on
// Linux: g++ -std=c++17 -I native/src native/tests/test_pin_store_model.cpp
// UTF-8 widen/narrow/escape are injected by the caller; production passes
// the paths_util codecs, so behaviour is unchanged.

#include "paths_util.h"  // JsonTextLooksComplete (inline)
#include "pin_store.h"   // PinMap

#include <sstream>
#include <string>

namespace pinmodel {

inline bool ReadJsonQuoted(const std::string& s, size_t* pos, std::string* out) {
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
              // A non-BMP character arrives as a UTF-16 \uD800-\uDBFF / \uDC00-\uDFFF
              // pair. Encoding each half as UTF-8 separately yields invalid bytes;
              // WidenUtf8 then produces a different pin key and emoji paths lose
              // their pins. Combine the pair before UTF-8 encoding.
              *pos += 5;  // past 'u' + 4 hex digits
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
                  cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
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
              } else {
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

inline std::wstring NormalizePinKey(const std::wstring& path) {
  std::wstring key = path;
  // OLE / Shell sometimes hands \\?\D:\… while desktop scan uses D:\… —
  // without stripping, SetPin and FindPin miss each other → fence + float twin.
  if (key.size() >= 4 && key[0] == L'\\' && key[1] == L'\\' &&
      key[2] == L'?' && key[3] == L'\\') {
    if (key.size() >= 8 &&
        (key[4] == L'U' || key[4] == L'u') &&
        (key[5] == L'N' || key[5] == L'n') &&
        (key[6] == L'C' || key[6] == L'c') && key[7] == L'\\') {
      // \\?\UNC\server\share\… → \\server\share\…
      key = L"\\\\" + key.substr(8);
    } else {
      key = key.substr(4);
    }
  }
  std::wstring norm;
  norm.reserve(key.size());
  const bool is_unc =
      key.size() >= 2 && (key[0] == L'\\' || key[0] == L'/') &&
      (key[1] == L'\\' || key[1] == L'/');
  for (size_t i = 0; i < key.size(); ++i) {
    wchar_t ch = key[i];
    if (ch == L'/') {
      ch = L'\\';
    } else if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (ch == L'\\' && !norm.empty() && norm.back() == L'\\') {
      if (!(is_unc && norm.size() == 1)) {
        continue;
      }
    }
    norm.push_back(ch);
  }
  while (norm.size() > 3 && norm.back() == L'\\') {
    norm.pop_back();
  }
  return norm;
}

template <typename Widen>
PinMap ParsePinsJson(const std::string& json, Widen&& widen,
                     bool* out_ok = nullptr) {
  if (out_ok) {
    *out_ok = false;
  }
  PinMap pins;
  bool complete = JsonTextLooksComplete(json);
  // Very small parser: "path":"fence_id" pairs inside "pins"
  size_t pos = json.find("\"pins\"");
  if (pos == std::string::npos) {
    return pins;
  }
  pos = json.find('{', pos);
  if (pos == std::string::npos) {
    return pins;
  }
  ++pos;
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
    std::string path;
    if (!ReadJsonQuoted(json, &pos, &path)) {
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
      // 非字符串值读不出归属分区：跳过展示但标记不完整，保存不覆盖原文。
      // （正确跟踪嵌套 {} / [] 与字符串引号，避免被内层 } 提前截断。）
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
    std::string fence;
    if (!ReadJsonQuoted(json, &pos, &fence)) {
      complete = false;
      break;
    }
    if (!path.empty() && !fence.empty()) {
      pins[NormalizePinKey(widen(path))] = fence;
    }
  }
  if (out_ok) {
    *out_ok = closed && complete;
  }
  return pins;
}

// Serialise the pins table exactly as SavePins writes it. Narrow/Escape
// are injected (production: NarrowUtf8 / EscapeJsonUtf8 from paths_util)
// so the format logic is testable without Win32 codecs.
template <typename Narrow, typename Escape>
std::string SerializePinsJson(const PinMap& pins, Narrow&& narrow,
                              Escape&& escape) {
  std::ostringstream out;
  out << "{\n  \"pins\": {\n";
  size_t i = 0;
  for (const auto& kv : pins) {
    out << "    \"" << escape(narrow(kv.first)) << "\":\""
        << escape(kv.second) << "\"";
    if (++i < pins.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  }\n}\n";
  return out.str();
}

inline void SetPin(PinMap* pins, const std::wstring& path, const std::string& fence_id) {
  if (!pins || path.empty() || fence_id.empty()) {
    return;
  }
  (*pins)[NormalizePinKey(path)] = fence_id;
}

inline void ClearPin(PinMap* pins, const std::wstring& path) {
  if (!pins) {
    return;
  }
  pins->erase(NormalizePinKey(path));
}

inline const std::string* FindPin(const PinMap& pins, const std::wstring& path) {
  const auto it = pins.find(NormalizePinKey(path));
  if (it == pins.end()) {
    return nullptr;
  }
  return &it->second;
}
}  // namespace pinmodel
