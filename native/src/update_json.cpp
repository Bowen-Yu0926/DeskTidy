#include "update_json.h"
#include "paths_util.h"
#include "update_release_guard.h"

#include <Windows.h>

#include <cstdlib>
#include <cstring>

namespace {

std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

size_t FindTopLevelKeyColon(const std::string& json, const char* key) {
  const size_t key_len = std::strlen(key);
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const char c = json[i];
    if (c == '{' || c == '[') {
      ++depth;
    } else if (c == '}' || c == ']') {
      --depth;
    } else if (c == '"') {
      const size_t start = i + 1;
      size_t end = start;
      bool has_escape = false;
      while (end < json.size() && json[end] != '"') {
        if (json[end] == '\\' && end + 1 < json.size()) {
          has_escape = true;
          end += 2;
        } else {
          ++end;
        }
      }
      if (end >= json.size()) {
        break;
      }
      size_t after = end + 1;
      while (after < json.size() &&
             (json[after] == ' ' || json[after] == '\t' ||
              json[after] == '\r' || json[after] == '\n')) {
        ++after;
      }
      if (after < json.size() && json[after] == ':' && depth == 1 &&
          !has_escape && (end - start) == key_len &&
          json.compare(start, key_len, key) == 0) {
        return after;
      }
      i = end;
    }
  }
  return std::string::npos;
}

}  // namespace

std::string JsonStringField(const std::string& json, const char* key) {
  const size_t colon = FindTopLevelKeyColon(json, key);
  if (colon == std::string::npos) {
    return {};
  }
  size_t p = colon + 1;
  while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                             json[p] == '\r' || json[p] == '\n')) {
    ++p;
  }
  if (p >= json.size() || json[p] != '"') {
    return {};
  }
  ++p;
  auto append_utf8_cp = [](std::string& out, unsigned int cp) {
    if (cp <= 0x7F) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  };
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string v;
  while (p < json.size() && json[p] != '"') {
    if (json[p] == '\\' && p + 1 < json.size()) {
      ++p;
      switch (json[p]) {
        case 'n': v.push_back('\n'); ++p; break;
        case 'r': v.push_back('\r'); ++p; break;
        case 't': v.push_back('\t'); ++p; break;
        case 'b': v.push_back('\b'); ++p; break;
        case 'f': v.push_back('\f'); ++p; break;
        case 'u': {
          if (p + 4 < json.size()) {
            int h0 = hex_val(json[p + 1]);
            int h1 = hex_val(json[p + 2]);
            int h2 = hex_val(json[p + 3]);
            int h3 = hex_val(json[p + 4]);
            if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
              unsigned int u1 = static_cast<unsigned int>(
                  (h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
              p += 5;
              if (u1 >= 0xD800 && u1 <= 0xDBFF && p + 5 < json.size() &&
                  json[p] == '\\' && json[p + 1] == 'u') {
                int l0 = hex_val(json[p + 2]);
                int l1 = hex_val(json[p + 3]);
                int l2 = hex_val(json[p + 4]);
                int l3 = hex_val(json[p + 5]);
                if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                  unsigned int u2 = static_cast<unsigned int>(
                      (l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                  if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                    unsigned int cp =
                        0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                    append_utf8_cp(v, cp);
                    p += 6;
                    break;
                  }
                }
              }
              append_utf8_cp(v, u1);
              break;
            }
          }
          v.push_back('u');
          ++p;
          break;
        }
        default: v.push_back(json[p]); ++p; break;
      }
    } else {
      v.push_back(json[p++]);
    }
  }
  return v;
}

std::string JsonNumberField(const std::string& json, const char* key) {
  const size_t p = FindTopLevelKeyColon(json, key);
  if (p == std::string::npos) {
    return {};
  }
  size_t s = p + 1;
  while (s < json.size() && (json[s] == ' ' || json[s] == '\t' ||
                             json[s] == '\r' || json[s] == '\n')) {
    ++s;
  }
  size_t e = s;
  while (e < json.size() && json[e] >= '0' && json[e] <= '9') {
    ++e;
  }
  return json.substr(s, e - s);
}

// Asset objects in a GitHub release response carry a nested "uploader" object,
// so "find the next '}'" stops inside it and the slice never reaches the
// asset's own "browser_download_url" — every asset then looked like it had no
// download URL and the installer refused with「该版本未提供 Windows 安装包」.
size_t JsonObjectEnd(const std::string& json, size_t start) {
  int depth = 0;
  bool in_str = false;
  bool esc = false;
  for (size_t i = start; i < json.size(); ++i) {
    const char c = json[i];
    if (in_str) {
      if (esc) {
        esc = false;
      } else if (c == '\\') {
        esc = true;
      } else if (c == '"') {
        in_str = false;
      }
    } else if (c == '"') {
      in_str = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}') {
      if (--depth == 0) {
        return i;
      }
    }
  }
  return std::string::npos;
}

// Walk the top-level objects of the array that follows the `"key"` field.
// `fn` receives each element as a slice. This is what makes the scan correct:
// searching for '{' from the start of the document finds the ROOT object
// first, whose matching '}' spans the whole body, so every asset collapsed
// into one "element" and only the first (or none) was ever considered.
template <typename Fn>
void ForEachArrayObjectImpl(const std::string& json, const char* key, Fn fn) {
  const size_t colon = FindTopLevelKeyColon(json, key);
  if (colon == std::string::npos) {
    return;
  }
  size_t i = colon + 1;
  while (i < json.size() && (json[i] == ' ' || json[i] == '\t' ||
                             json[i] == '\r' || json[i] == '\n')) {
    ++i;
  }
  if (i >= json.size() || json[i] != '[') {
    return;
  }
  int depth = 0;
  bool in_str = false;
  bool esc = false;
  for (; i < json.size(); ++i) {
    const char c = json[i];
    if (in_str) {
      if (esc) {
        esc = false;
      } else if (c == '\\') {
        esc = true;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '"') {
      in_str = true;
    } else if (c == '[') {
      ++depth;
    } else if (c == ']') {
      if (--depth == 0) {
        return;  // end of this array
      }
    } else if (c == '{' && depth == 1) {
      const size_t end = JsonObjectEnd(json, i);
      if (end == std::string::npos) {
        return;
      }
      fn(json.substr(i, end - i + 1));
      i = end;
    }
  }
}

void ForEachArrayObject(const std::string& json, const char* key,
                        const std::function<void(const std::string&)>& fn) {
  ForEachArrayObjectImpl(json, key, fn);
}

bool FindExeAsset(const std::string& json, std::string* name,
                  std::wstring* url, long long* size) {
  long long best = -1;
  std::string best_name;
  std::string best_url;
  ForEachArrayObject(json, "assets", [&](const std::string& obj) {
    const std::string nm = JsonStringField(obj, "name");
    const std::string ur = JsonStringField(obj, "browser_download_url");
    if (nm.empty() || ur.empty()) {
      return;
    }
    if (nm.size() < 4 || nm.rfind(".exe") != nm.size() - 4) {
      return;
    }
    if (nm.rfind("DeskTidy_Setup_", 0) != 0) {
      return;
    }
    const std::string szs = JsonNumberField(obj, "size");
    const long long sz = szs.empty() ? 0 : std::atoll(szs.c_str());
    if (sz > best) {
      best = sz;
      best_name = nm;
      best_url = ur;
    }
  });
  if (best < 0) {
    return false;
  }
  if (name) {
    *name = best_name;
  }
  if (url) {
    *url = Widen(best_url);
  }
  if (size) {
    *size = best;
  }
  return true;
}

bool FindExeAssetForTag(const std::string& json, const std::string& tag,
                        std::string* name, std::wstring* url,
                        long long* size) {
  const std::string want = updguard::InstallerAssetNameForTag(tag);
  if (want.empty()) {
    return false;
  }
  std::string found_url;
  long long found_size = 0;
  bool found = false;
  ForEachArrayObject(json, "assets", [&](const std::string& obj) {
    if (found) {
      return;
    }
    if (JsonStringField(obj, "name") != want) {
      return;
    }
    const std::string ur = JsonStringField(obj, "browser_download_url");
    if (ur.empty()) {
      return;
    }
    const std::string szs = JsonNumberField(obj, "size");
    found_size = szs.empty() ? 0 : std::atoll(szs.c_str());
    found_url = ur;
    found = true;
  });
  if (!found) {
    return false;
  }
  if (name) {
    *name = want;
  }
  if (url) {
    *url = Widen(found_url);
  }
  if (size) {
    *size = found_size;
  }
  return true;
}

bool FindAssetByName(const std::string& json, const std::string& want_name,
                     std::wstring* url) {
  std::wstring found;
  ForEachArrayObject(json, "assets", [&](const std::string& obj) {
    if (!found.empty()) {
      return;
    }
    const std::string nm = JsonStringField(obj, "name");
    if (nm != want_name) {
      return;
    }
    const std::string ur = JsonStringField(obj, "browser_download_url");
    if (!ur.empty()) {
      found = Widen(ur);
    }
  });
  if (found.empty()) {
    return false;
  }
  if (url) {
    *url = found;
  }
  return true;
}
