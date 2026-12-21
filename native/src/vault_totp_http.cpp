#include "vault_totp_http.h"

#include <cstring>
#include <string>

#include "log.h"
#include "vault_crypto.h"

// 桥接函数定义在 vault_http.cpp。那边持有 Session / VaultClient / RequestRetry
// 等编译单元私有符号，这里只暴露四个薄封装，避免把内部结构提到公共头文件。
extern bool VaultHttpTotpBridgeList(std::string* body_out);
extern bool VaultHttpTotpBridgeCreate(const std::string& body);
extern bool VaultHttpTotpBridgeUpdate(int id, const std::string& body);
extern bool VaultHttpTotpBridgeDelete(int id);

namespace {

std::string WideToUtf8(const std::wstring& w) {
  if (w.empty()) return "";
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(),
                                    static_cast<int>(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(),
                      n, nullptr, nullptr);
  return s;
}

std::wstring Utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                    static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(),
                      n);
  return w;
}

std::string EscapeJson(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

// 在 JSON 对象顶层查找指定 key 对应的 value 起始位置（跳过字符串内容与嵌套结构，避免误匹配）。
bool LocateJsonValue(const std::string& obj, const char* key, size_t* val_pos) {
  const std::string target(key);
  size_t i = 0;
  while (i < obj.size() && isspace(static_cast<unsigned char>(obj[i]))) ++i;
  if (i >= obj.size() || obj[i] != '{') return false;
  ++i;

  auto skip_ws = [&]() {
    while (i < obj.size() && isspace(static_cast<unsigned char>(obj[i]))) ++i;
  };
  auto read_raw_string = [&](std::string* out) -> bool {
    if (i >= obj.size() || obj[i] != '"') return false;
    ++i;
    std::string s;
    while (i < obj.size()) {
      const char c = obj[i++];
      if (c == '\\' && i < obj.size()) {
        s.push_back(obj[i++]);
        continue;
      }
      if (c == '"') {
        if (out) *out = std::move(s);
        return true;
      }
      s.push_back(c);
    }
    return false;
  };
  auto skip_value = [&]() {
    skip_ws();
    if (i >= obj.size()) return;
    if (obj[i] == '"') {
      read_raw_string(nullptr);
      return;
    }
    if (obj[i] == '{' || obj[i] == '[') {
      const char open = obj[i];
      const char close = (open == '{') ? '}' : ']';
      int depth = 0;
      bool in_s = false;
      while (i < obj.size()) {
        const char c = obj[i++];
        if (in_s) {
          if (c == '\\' && i < obj.size()) { ++i; continue; }
          if (c == '"') in_s = false;
          continue;
        }
        if (c == '"') { in_s = true; continue; }
        if (c == open) ++depth;
        else if (c == close) {
          --depth;
          if (depth == 0) break;
        }
      }
      return;
    }
    while (i < obj.size() && obj[i] != ',' && obj[i] != '}' &&
           !isspace(static_cast<unsigned char>(obj[i]))) {
      ++i;
    }
  };

  while (i < obj.size()) {
    skip_ws();
    if (i >= obj.size() || obj[i] == '}') return false;
    std::string k;
    if (!read_raw_string(&k)) return false;
    skip_ws();
    if (i >= obj.size() || obj[i] != ':') return false;
    ++i;
    skip_ws();
    if (k == target) {
      *val_pos = i;
      return true;
    }
    skip_value();
    skip_ws();
    if (i < obj.size() && obj[i] == ',') ++i;
  }
  return false;
}

void AppendUtf8CodePoint(std::string* out, uint32_t cp) {
  if (cp <= 0x7F) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out->push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out->push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out->push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool ParseHex4(const std::string& s, size_t pos, uint32_t* out) {
  if (pos + 4 > s.size()) return false;
  uint32_t v = 0;
  for (size_t k = 0; k < 4; ++k) {
    const char c = s[pos + k];
    v <<= 4;
    if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
    else return false;
  }
  *out = v;
  return true;
}

bool FindString(const std::string& obj, const char* key, std::string* out) {
  size_t p = 0;
  if (!LocateJsonValue(obj, key, &p)) return false;
  if (p >= obj.size() || obj[p] != '"') return false;
  ++p;
  std::string v;
  while (p < obj.size()) {
    const char c = obj[p];
    if (c == '\\' && p + 1 < obj.size()) {
      const char n = obj[p + 1];
      if (n == 'u') {
        uint32_t cp = 0;
        if (ParseHex4(obj, p + 2, &cp)) {
          p += 6;
          if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 <= obj.size() &&
              obj[p] == '\\' && obj[p + 1] == 'u') {
            uint32_t low = 0;
            if (ParseHex4(obj, p + 2, &low) && low >= 0xDC00 && low <= 0xDFFF) {
              cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
              p += 6;
            }
          }
          AppendUtf8CodePoint(&v, cp);
          continue;
        }
      }
      switch (n) {
        case 'n': v.push_back('\n'); break;
        case 'r': v.push_back('\r'); break;
        case 't': v.push_back('\t'); break;
        case 'b': v.push_back('\b'); break;
        case 'f': v.push_back('\f'); break;
        case '"': v.push_back('"');  break;
        case '\\': v.push_back('\\'); break;
        case '/': v.push_back('/');  break;
        default: v.push_back(n);
      }
      p += 2;
      continue;
    }
    if (c == '"') { *out = v; return true; }
    v.push_back(c);
    ++p;
  }
  return false;
}

bool FindInt(const std::string& obj, const char* key, int* out) {
  size_t p = 0;
  if (!LocateJsonValue(obj, key, &p)) return false;
  const size_t start = p;
  if (p < obj.size() && (obj[p] == '-' || isdigit(static_cast<unsigned char>(obj[p])))) {
    ++p;
    while (p < obj.size() && isdigit(static_cast<unsigned char>(obj[p]))) ++p;
    *out = atoi(obj.substr(start, p - start).c_str());
    return true;
  }
  return false;
}

bool FindBool(const std::string& obj, const char* key, bool* out) {
  size_t p = 0;
  if (!LocateJsonValue(obj, key, &p)) return false;
  if (obj.compare(p, 4, "true") == 0) { *out = true; return true; }
  if (obj.compare(p, 5, "false") == 0) { *out = false; return true; }
  return false;
}

// 从 {"items":[{...},{...}]} 里逐个取出对象字符串。
std::vector<std::string> ExtractItems(const std::string& json) {
  std::vector<std::string> out;
  const size_t items = json.find("\"items\"");
  size_t pos = std::string::npos;
  if (items != std::string::npos) {
    pos = json.find('[', items);
  } else {
    pos = json.find('[');
  }
  if (pos == std::string::npos) return out;

  size_t i = pos + 1;
  bool in_str = false;
  int depth = 0;
  size_t obj_start = std::string::npos;

  for (; i < json.size(); ++i) {
    const char c = json[i];
    if (in_str) {
      if (c == '\\' && i + 1 < json.size()) { ++i; continue; }
      if (c == '"') in_str = false;
      continue;
    }
    if (c == '"') { in_str = true; continue; }
    if (c == '{') {
      if (depth == 0) obj_start = i;
      ++depth;
    } else if (c == '}') {
      --depth;
      if (depth == 0 && obj_start != std::string::npos) {
        out.push_back(json.substr(obj_start, i - obj_start + 1));
        obj_start = std::string::npos;
      }
    } else if (c == ']' && depth == 0) {
      break;
    }
  }
  return out;
}

}  // namespace

// ── 公开接口 ──────────────────────────────────────────────────────────────

bool VaultHttpTotpList(std::vector<VaultHttpTotp>* out,
                       const std::vector<BYTE>& master_key, bool* complete) {
  if (complete) *complete = false;
  if (!out) return false;

  std::string body;
  if (!VaultHttpTotpBridgeList(&body)) {
    LogLine(L"[totp] VaultHttpTotpList: bridge request failed");
    return false;
  }

  out->clear();
  const auto raw_items = ExtractItems(body);
  int decrypt_failed = 0;
  for (const auto& obj : raw_items) {
    VaultHttpTotp t;
    FindInt(obj, "id", &t.id);
    std::string title, issuer, secret_enc, algorithm;
    FindString(obj, "title", &title);
    FindString(obj, "issuer", &issuer);
    FindString(obj, "algorithm", &algorithm);
    t.title = Utf8ToWide(title);
    t.issuer = Utf8ToWide(issuer);
    FindInt(obj, "digits", &t.params.digits);
    FindInt(obj, "period", &t.params.period);
    FindBool(obj, "pinned", &t.pinned);
    FindInt(obj, "sort_order", &t.sort_order);

    if (algorithm.empty()) algorithm = "SHA1";
    t.params.algorithm = Utf8ToWide(algorithm);
    if (t.params.digits != 8) t.params.digits = 6;
    if (t.params.period <= 0) t.params.period = 30;

    // 解密密钥
    if (FindString(obj, "secret_enc", &secret_enc) && !secret_enc.empty()) {
      bool ok = false;
      const std::wstring plain =
          VaultDecryptField(Utf8ToWide(secret_enc), master_key, &ok);
      if (ok) {
        t.secret = WideToUtf8(plain);
        t.enc_ver = 1;
      } else {
        // 解密失败（主密钥不匹配）——跳过该条，避免生成错误验证码
        ++decrypt_failed;
        continue;
      }
    } else if (FindString(obj, "secret", &secret_enc)) {
      t.secret = secret_enc;  // 兼容明文存储
      t.enc_ver = 0;
    } else {
      ++decrypt_failed;
      continue;
    }

    if (t.secret.empty()) {
      ++decrypt_failed;
      continue;
    }
    out->push_back(std::move(t));
  }
  LogLine(L"[totp] VaultHttpTotpList: raw=%zu decoded=%zu decrypt_failed=%d key_len=%zu",
          raw_items.size(), out->size(), decrypt_failed, master_key.size());
  if (complete) *complete = decrypt_failed == 0;
  return true;
}

bool VaultHttpTotpCreate(const VaultHttpTotp& item,
                         const std::vector<BYTE>& master_key,
                         int* created_id) {
  if (item.secret.empty()) return false;

  const std::wstring enc = VaultEncryptField(Utf8ToWide(item.secret), master_key);
  if (enc.empty()) return false;

  std::string body = "{";
  body += "\"title\":\"" + EscapeJson(WideToUtf8(item.title)) + "\"";
  body += ",\"issuer\":\"" + EscapeJson(WideToUtf8(item.issuer)) + "\"";
  body += ",\"secret_enc\":\"" + EscapeJson(WideToUtf8(enc)) + "\"";
  body += ",\"algorithm\":\"" + EscapeJson(WideToUtf8(item.params.algorithm)) + "\"";
  body += ",\"digits\":" + std::to_string(item.params.digits);
  body += ",\"period\":" + std::to_string(item.params.period);
  body += ",\"pinned\":" + std::string(item.pinned ? "true" : "false");
  body += ",\"sort_order\":" + std::to_string(item.sort_order);
  body += "}";

  if (!VaultHttpTotpBridgeCreate(body)) return false;

  if (created_id) *created_id = 0;  // 由调用方随后 List 一次拿 id
  return true;
}

bool VaultHttpTotpUpdate(int id, const VaultHttpTotp& item,
                         const std::vector<BYTE>& master_key) {
  if (id <= 0 || item.secret.empty()) return false;

  const std::wstring enc = VaultEncryptField(Utf8ToWide(item.secret), master_key);
  if (enc.empty()) return false;

  std::string body = "{";
  body += "\"title\":\"" + EscapeJson(WideToUtf8(item.title)) + "\"";
  body += ",\"issuer\":\"" + EscapeJson(WideToUtf8(item.issuer)) + "\"";
  body += ",\"secret_enc\":\"" + EscapeJson(WideToUtf8(enc)) + "\"";
  body += ",\"algorithm\":\"" + EscapeJson(WideToUtf8(item.params.algorithm)) + "\"";
  body += ",\"digits\":" + std::to_string(item.params.digits);
  body += ",\"period\":" + std::to_string(item.params.period);
  body += ",\"pinned\":" + std::string(item.pinned ? "true" : "false");
  body += ",\"sort_order\":" + std::to_string(item.sort_order);
  body += "}";

  return VaultHttpTotpBridgeUpdate(id, body);
}

bool VaultHttpTotpDelete(int id) {
  if (id <= 0) return false;
  return VaultHttpTotpBridgeDelete(id);
}
