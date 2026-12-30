#include "totp.h"

#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <cstring>

#pragma comment(lib, "bcrypt.lib")

namespace totp {
namespace {

// ── Base32 ────────────────────────────────────────────────────────────────

constexpr char kBase32Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

int Base32Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= '2' && c <= '7') return c - '2' + 26;
  return -1;
}

// ── CNG 哈希 ──────────────────────────────────────────────────────────────

// 把 "SHA1"/"SHA256"/"SHA512" 映射为 CNG 算法标识。
LPCWSTR AlgId(const std::wstring& algorithm) {
  if (_wcsicmp(algorithm.c_str(), L"SHA256") == 0) return BCRYPT_SHA256_ALGORITHM;
  if (_wcsicmp(algorithm.c_str(), L"SHA512") == 0) return BCRYPT_SHA512_ALGORITHM;
  return BCRYPT_SHA1_ALGORITHM;
}

// HMAC-<alg>(key, data) -> out。失败返回 false。
bool HmacOnce(LPCWSTR alg_id, const std::vector<BYTE>& key,
              const BYTE* data, size_t data_len, std::vector<BYTE>* out) {
  BCRYPT_ALG_HANDLE h_alg = nullptr;
  if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
          &h_alg, alg_id, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
    return false;
  }

  DWORD hash_len = 0;
  DWORD cb = 0;
  if (!BCRYPT_SUCCESS(BCryptGetProperty(h_alg, BCRYPT_HASH_LENGTH,
                                       reinterpret_cast<PUCHAR>(&hash_len),
                                       sizeof(hash_len), &cb, 0))) {
    BCryptCloseAlgorithmProvider(h_alg, 0);
    return false;
  }

  out->assign(hash_len, 0);
  const NTSTATUS st = BCryptHash(
      h_alg, const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()),
      const_cast<PUCHAR>(data), static_cast<ULONG>(data_len), out->data(),
      hash_len);
  BCryptCloseAlgorithmProvider(h_alg, 0);

  return BCRYPT_SUCCESS(st);
}

// ── URL 编解码（otpauth URI 用）───────────────────────────────────────────

std::string UrlDecode(const std::string& s, bool plus_as_space) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(s[i + 1]);
      const int lo = hex(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back((plus_as_space && s[i] == '+') ? ' ' : s[i]);
  }
  return out;
}

std::string UrlEncode(const std::string& s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0f]);
    }
  }
  return out;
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

}  // namespace

// ── 公开接口 ──────────────────────────────────────────────────────────────

bool Base32Decode(const std::string& in, std::vector<BYTE>* out) {
  if (!out) return false;
  out->clear();

  int bits = 0;
  uint32_t value = 0;
  for (char c : in) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '=') continue;
    const int v = Base32Value(c);
    if (v < 0) return false;  // 非法字符
    value = (value << 5) | static_cast<uint32_t>(v);
    bits += 5;
    if (bits >= 8) {
      out->push_back(static_cast<BYTE>((value >> (bits - 8)) & 0xff));
      bits -= 8;
    }
  }
  return !out->empty();
}

std::string Generate(const std::string& base32_secret, const Params& p,
                     int64_t unix_seconds) {
  struct VecWiper {
    std::vector<BYTE>& v;
    ~VecWiper() {
      if (!v.empty()) SecureZeroMemory(v.data(), v.size());
    }
  };
  std::vector<BYTE> key;
  VecWiper key_wiper{key};
  if (!Base32Decode(base32_secret, &key)) return "";

  const int period = p.period > 0 ? p.period : 30;
  const uint64_t step = static_cast<uint64_t>(unix_seconds / period);

  // 8 字节大端计数器
  BYTE counter[8];
  for (int i = 0; i < 8; ++i) {
    counter[7 - i] = static_cast<BYTE>((step >> (i * 8)) & 0xff);
  }

  std::vector<BYTE> mac;
  VecWiper mac_wiper{mac};
  if (!HmacOnce(AlgId(p.algorithm), key, counter, sizeof(counter), &mac)) {
    return "";
  }

  // 动态截断（RFC 4226 §5.3）
  const size_t offset = mac.back() & 0x0f;
  if (offset + 4 > mac.size()) return "";
  const uint32_t bin =
      ((mac[offset] & 0x7f) << 24) | ((mac[offset + 1] & 0xff) << 16) |
      ((mac[offset + 2] & 0xff) << 8) | (mac[offset + 3] & 0xff);

  const int digits = (p.digits == 8) ? 8 : 6;
  uint32_t mod = 1;
  for (int i = 0; i < digits; ++i) mod *= 10;

  const uint32_t code = bin % mod;
  std::string s = std::to_string(code);
  if (static_cast<int>(s.size()) < digits) {
    s.insert(0, digits - s.size(), '0');
  }
  return s;
}

std::string GenerateNow(const std::string& base32_secret, const Params& p) {
  const int64_t now = static_cast<int64_t>(time(nullptr));
  return Generate(base32_secret, p, now);
}

int SecondsRemaining(const Params& p, int64_t unix_seconds) {
  const int period = p.period > 0 ? p.period : 30;
  return period - static_cast<int>(unix_seconds % period);
}

bool Verify(const std::string& base32_secret, const Params& p,
            const std::string& user_code, int window) {
  if (user_code.empty()) return false;
  const int64_t now = static_cast<int64_t>(time(nullptr));
  const int period = p.period > 0 ? p.period : 30;

  for (int i = -window; i <= window; ++i) {
    const int64_t t = now + static_cast<int64_t>(i) * period;
    const std::string expected = Generate(base32_secret, p, t);
    if (expected.size() == user_code.size() && expected == user_code) {
      return true;
    }
  }
  return false;
}

std::wstring FormatCode(const std::string& code) {
  if (code.size() == 6) {
    return Utf8ToWide(code.substr(0, 3) + " " + code.substr(3));
  }
  if (code.size() == 8) {
    return Utf8ToWide(code.substr(0, 4) + " " + code.substr(4));
  }
  return Utf8ToWide(code);
}

bool ParseOtpauthUri(const std::string& uri, OtpauthEntry* out) {
  if (!out) return false;
  *out = OtpauthEntry{};

  // 裸 Base32 密钥
  if (uri.find("://") == std::string::npos) {
    std::vector<BYTE> tmp;
    const bool valid = Base32Decode(uri, &tmp);
    if (!tmp.empty()) SecureZeroMemory(tmp.data(), tmp.size());
    if (!valid) return false;
    std::string clean;
    for (char c : uri) {
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '=') {
        clean.push_back(static_cast<char>(toupper(static_cast<unsigned char>(c))));
      }
    }
    out->secret = clean;
    return true;
  }

  if (uri.rfind("otpauth://", 0) != 0) return false;

  // otpauth://totp/LABEL?query
  const size_t type_end = uri.find('/', 10);
  if (type_end == std::string::npos) return false;
  const std::string type = uri.substr(10, type_end - 10);
  if (type != "totp") return false;  // 只支持 TOTP，不处理 HOTP

  const size_t q = uri.find('?', type_end);
  const std::string label_enc =
      q == std::string::npos ? uri.substr(type_end + 1)
                             : uri.substr(type_end + 1, q - type_end - 1);
  // 兼容 Google Authenticator / Python quote_plus 导出的 '+' 空格编码。
  const std::string label = UrlDecode(label_enc, /*plus_as_space=*/true);

  // label 形如 "Issuer:account"
  std::string issuer_part;
  std::string account_part = label;
  const size_t colon = label.find(':');
  if (colon != std::string::npos) {
    issuer_part = label.substr(0, colon);
    account_part = label.substr(colon + 1);
    // 去掉前导空格
    while (!account_part.empty() && account_part.front() == ' ') {
      account_part.erase(account_part.begin());
    }
  }

  // 解析查询串
  std::string secret;
  std::string issuer_q;
  std::string algorithm = "SHA1";
  int digits = 6;
  int period = 30;

  if (q != std::string::npos) {
    std::string query = uri.substr(q + 1);
    size_t pos = 0;
    while (pos <= query.size()) {
      const size_t amp = query.find('&', pos);
      const std::string pair =
          query.substr(pos, amp == std::string::npos ? std::string::npos
                                                     : amp - pos);
      const size_t eq = pair.find('=');
      if (eq != std::string::npos) {
        const std::string k = UrlDecode(pair.substr(0, eq), true);
        const std::string v = UrlDecode(pair.substr(eq + 1), true);
        if (k == "secret") {
          secret = v;
        } else if (k == "issuer") {
          issuer_q = v;
        } else if (k == "algorithm") {
          algorithm = v;
        } else if (k == "digits") {
          digits = atoi(v.c_str());
        } else if (k == "period") {
          period = atoi(v.c_str());
        }
      }
      if (amp == std::string::npos) break;
      pos = amp + 1;
    }
  }

  if (secret.empty()) return false;

  // 规范化密钥：大写、去掉空白（含换行/制表）与填充
  std::string clean;
  for (char c : secret) {
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '=') {
      clean.push_back(static_cast<char>(toupper(static_cast<unsigned char>(c))));
    }
  }
  std::vector<BYTE> tmp;
  const bool valid = Base32Decode(clean, &tmp);
  if (!tmp.empty()) SecureZeroMemory(tmp.data(), tmp.size());
  if (!valid) return false;

  out->secret = clean;
  out->issuer = Utf8ToWide(!issuer_q.empty() ? issuer_q : issuer_part);
  out->title = Utf8ToWide(account_part.empty() ? issuer_q : account_part);
  if (out->title.empty()) out->title = L"未命名";

  std::transform(algorithm.begin(), algorithm.end(), algorithm.begin(),
                 [](unsigned char c) { return static_cast<char>(toupper(c)); });
  if (algorithm != "SHA256" && algorithm != "SHA512") algorithm = "SHA1";

  out->params.algorithm = Utf8ToWide(algorithm);
  out->params.digits = (digits == 8) ? 8 : 6;
  out->params.period = period > 0 ? period : 30;
  return true;
}

std::string BuildOtpauthUri(const OtpauthEntry& e) {
  std::string label;
  if (!e.issuer.empty()) {
    label = WideToUtf8(e.issuer) + ":";
  }
  label += WideToUtf8(e.title);

  // 清洗空白、换行与 '=' 填充并统一大写，防止导出的二维码或本地行式存储损坏。
  std::string clean_secret;
  clean_secret.reserve(e.secret.size());
  for (unsigned char c : e.secret) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '=') {
      continue;
    }
    if (c >= 'a' && c <= 'z') {
      c = static_cast<unsigned char>(c - 'a' + 'A');
    }
    clean_secret.push_back(static_cast<char>(c));
  }
  std::string uri = "otpauth://totp/" + UrlEncode(label);
  uri += "?secret=" + clean_secret;
  if (!e.issuer.empty()) {
    uri += "&issuer=" + UrlEncode(WideToUtf8(e.issuer));
  }
  if (_wcsicmp(e.params.algorithm.c_str(), L"SHA1") != 0) {
    uri += "&algorithm=" + WideToUtf8(e.params.algorithm);
  }
  if (e.params.digits != 6) {
    uri += "&digits=" + std::to_string(e.params.digits);
  }
  if (e.params.period != 30) {
    uri += "&period=" + std::to_string(e.params.period);
  }
  return uri;
}

}  // namespace totp
