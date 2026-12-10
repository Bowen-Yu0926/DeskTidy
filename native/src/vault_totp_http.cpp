#include "vault_totp_http.h"

#include <cstring>
#include <string>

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

// 极简 JSON 字段提取（与 vault_http.cpp 同思路，避免依赖第三方库）。
bool FindString(const std::string& obj, const char* key, std::string* out) {
  const std::string pat = std::string("\"") + key + "\"";
  size_t p = obj.find(pat);
  if (p == std::string::npos) return false;
  p = obj.find(':', p + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < obj.size() && isspace(static_cast<unsigned char>(obj[p]))) ++p;
  if (p >= obj.size() || obj[p] != '"') return false;
  ++p;
  std::string v;
  while (p < obj.size()) {
    const char c = obj[p];
    if (c == '\\' && p + 1 < obj.size()) {
      const char n = obj[p + 1];
      switch (n) {
        case 'n': v.push_back('\n'); break;
        case 'r': v.push_back('\r'); break;
        case 't': v.push_back('\t'); break;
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
  const std::string pat = std::string("\"") + key + "\"";
  size_t p = obj.find(pat);
  if (p == std::string::npos) return false;
  p = obj.find(':', p + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < obj.size() && isspace(static_cast<unsigned char>(obj[p]))) ++p;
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
  const std::string pat = std::string("\"") + key + "\"";
  size_t p = obj.find(pat);
  if (p == std::string::npos) return false;
  p = obj.find(':', p + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < obj.size() && isspace(static_cast<unsigned char>(obj[p]))) ++p;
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
                       const std::vector<BYTE>& master_key) {
  if (!out) return false;

  std::string body;
  if (!VaultHttpTotpBridgeList(&body)) return false;

  out->clear();
  for (const auto& obj : ExtractItems(body)) {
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
        continue;
      }
    } else if (FindString(obj, "secret", &secret_enc)) {
      t.secret = secret_enc;  // 兼容明文存储
      t.enc_ver = 0;
    } else {
      continue;
    }

    if (t.secret.empty()) continue;
    out->push_back(std::move(t));
  }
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
