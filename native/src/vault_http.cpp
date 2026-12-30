#include "vault_http.h"

#include "lifecycle_guard.h"
#include "paths_util.h"
#include "update_release_guard.h"
#include "vault_crypto.h"
#include "vault_refresh_guard.h"

#include "log.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <shellapi.h>
#include <winhttp.h>

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

constexpr wchar_t kDefaultBase[] =
    L"https://chromhome.kdns.fr/api/";
constexpr wchar_t kUserAgent[] = L"Mozilla/5.0 DeskTidy-Vault/1";

std::mutex g_session_name_mutex;
std::wstring g_session_filename = L"account_vault_session.json";

std::wstring SessionPath() {
  std::lock_guard<std::mutex> lk(g_session_name_mutex);
  return JoinPath(NativeDataDir(), g_session_filename);
}

std::string EscapeJson(const std::string& s) { return EscapeJsonUtf8(s); }

// RFC 3986 percent-encoding for a path segment (asset filenames may contain
// spaces / non-ASCII). Unreserved bytes survive; everything else becomes %XX.
std::wstring UrlEncodePath(const std::wstring& ws) {
  static const char kHex[] = "0123456789ABCDEF";
  const std::string utf8 = NarrowUtf8(ws);
  std::string out;
  out.reserve(utf8.size());
  for (unsigned char c : utf8) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return WidenUtf8(out);
}

bool ParseHex4(const std::string& s, size_t pos, unsigned* out) {
  if (pos + 4 > s.size()) {
    return false;
  }
  unsigned code = 0;
  for (int k = 0; k < 4; ++k) {
    const char hc = s[pos + k];
    code <<= 4;
    if (hc >= '0' && hc <= '9') {
      code |= static_cast<unsigned>(hc - '0');
    } else if (hc >= 'a' && hc <= 'f') {
      code |= static_cast<unsigned>(hc - 'a' + 10);
    } else if (hc >= 'A' && hc <= 'F') {
      code |= static_cast<unsigned>(hc - 'A' + 10);
    } else {
      return false;
    }
  }
  *out = code;
  return true;
}

void AppendUtf8CodePoint(std::string* v, unsigned cp) {
  if (cp < 0x80) {
    v->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    v->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    v->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    v->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    v->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    v->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    v->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    v->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    v->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    v->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

// Quote- and nesting-aware JSON field finder so `"id":` or `"title":` inside a
// note's markdown body never shadows the real object field.
bool FindJsonFieldValuePos(const std::string& obj, const char* key,
                           size_t* out_pos) {
  const size_t key_len = std::strlen(key);
  const size_t n = obj.size();
  size_t i = 0;
  while (i < n && (obj[i] == ' ' || obj[i] == '\t' || obj[i] == '\r' ||
                   obj[i] == '\n')) {
    ++i;
  }
  const int target_depth = (i < n && obj[i] == '{') ? 1 : 0;
  int depth = 0;
  bool in_str = false;
  for (size_t p = 0; p < n; ++p) {
    const char c = obj[p];
    if (in_str) {
      if (c == '\\' && p + 1 < n) {
        ++p;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '{' || c == '[') {
      ++depth;
      continue;
    }
    if (c == '}' || c == ']') {
      --depth;
      continue;
    }
    if (c == '"') {
      const size_t start = p + 1;
      size_t q = start;
      while (q < n) {
        if (obj[q] == '\\' && q + 1 < n) {
          q += 2;
          continue;
        }
        if (obj[q] == '"') {
          break;
        }
        ++q;
      }
      if (q >= n) {
        break;
      }
      if (depth == target_depth && (q - start) == key_len &&
          obj.compare(start, key_len, key) == 0) {
        size_t colon = q + 1;
        while (colon < n && (obj[colon] == ' ' || obj[colon] == '\t' ||
                             obj[colon] == '\r' || obj[colon] == '\n')) {
          ++colon;
        }
        if (colon < n && obj[colon] == ':') {
          size_t val = colon + 1;
          while (val < n && (obj[val] == ' ' || obj[val] == '\t' ||
                             obj[val] == '\r' || obj[val] == '\n')) {
            ++val;
          }
          if (val < n) {
            *out_pos = val;
            return true;
          }
        }
      }
      p = q;
      continue;
    }
  }
  return false;
}

bool FindStringField(const std::string& obj, const char* key, std::string* out) {
  size_t p = 0;
  if (!FindJsonFieldValuePos(obj, key, &p)) {
    return false;
  }
  if (p >= obj.size() || obj[p] != '"') {
    return false;
  }
  ++p;
  std::string v;
  while (p < obj.size() && obj[p] != '"') {
    if (obj[p] == '\\' && p + 1 < obj.size()) {
      ++p;
      const char e = obj[p++];
      if (e == 'n') {
        v.push_back('\n');
      } else if (e == 'r') {
        v.push_back('\r');
      } else if (e == 't') {
        v.push_back('\t');
      } else if (e == 'b') {
        v.push_back('\b');
      } else if (e == 'f') {
        v.push_back('\f');
      } else if (e == 'u') {
        unsigned code = 0;
        if (ParseHex4(obj, p, &code)) {
          p += 4;
          if (code >= 0xD800 && code <= 0xDBFF && p + 6 <= obj.size() &&
              obj[p] == '\\' && obj[p + 1] == 'u') {
            unsigned low = 0;
            if (ParseHex4(obj, p + 2, &low) && low >= 0xDC00 && low <= 0xDFFF) {
              p += 6;
              code = 0x10000 + (((code - 0xD800) << 10) | (low - 0xDC00));
            }
          }
          AppendUtf8CodePoint(&v, code);
        } else {
          v.push_back('u');
        }
      } else {
        v.push_back(e);
      }
      continue;
    }
    v.push_back(obj[p++]);
  }
  *out = v;
  return true;
}

bool FindBoolField(const std::string& obj, const char* key, bool* out) {
  size_t p = 0;
  if (!FindJsonFieldValuePos(obj, key, &p)) {
    return false;
  }
  const std::string val = obj.substr(p, 5);
  if (val.rfind("true", 0) == 0 || val.rfind('1', 0) == 0) {
    *out = true;
    return true;
  }
  if (val.rfind("false", 0) == 0 || val.rfind('0', 0) == 0) {
    *out = false;
    return true;
  }
  return false;
}

bool FindIntField(const std::string& obj, const char* key, int* out) {
  size_t p = 0;
  if (!FindJsonFieldValuePos(obj, key, &p)) {
    return false;
  }
  char* end = nullptr;
  const long v = std::strtol(obj.c_str() + p, &end, 10);
  if (end == obj.c_str() + p) {
    return false;
  }
  *out = static_cast<int>(v);
  return true;
}

bool JsonOkTrue(const std::string& json) {
  bool ok = false;
  return FindBoolField(json, "ok", &ok) && ok;
}

std::vector<BYTE> HexToBytes(const std::string& hex) {
  std::vector<BYTE> out;
  if (hex.size() % 2 != 0) {
    return out;
  }
  out.reserve(hex.size() / 2);
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
      }
      if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
      }
      return -1;
    };
    const int hi = nibble(hex[i]);
    const int lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) {
      return {};
    }
    out.push_back(static_cast<BYTE>((hi << 4) | lo));
  }
  return out;
}

std::string BytesToHex(const BYTE* data, size_t len) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.resize(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out[i * 2] = kHex[(data[i] >> 4) & 0xF];
    out[i * 2 + 1] = kHex[data[i] & 0xF];
  }
  return out;
}

bool Aes128CbcDecrypt(const std::vector<BYTE>& key, const std::vector<BYTE>& iv,
                      const std::vector<BYTE>& cipher, std::vector<BYTE>* plain) {
  if (key.size() != 16 || iv.size() != 16 || cipher.empty() ||
      (cipher.size() % 16) != 0 || !plain) {
    return false;
  }
  BCRYPT_ALG_HANDLE h_alg = nullptr;
  BCRYPT_KEY_HANDLE h_key = nullptr;
  NTSTATUS st = BCryptOpenAlgorithmProvider(&h_alg, BCRYPT_AES_ALGORITHM, nullptr,
                                            0);
  if (st != 0) {
    return false;
  }
  bool ok = false;
  do {
    wchar_t chain_mode[] = BCRYPT_CHAIN_MODE_CBC;
    st = BCryptSetProperty(h_alg, BCRYPT_CHAINING_MODE,
                           reinterpret_cast<PUCHAR>(chain_mode), sizeof(chain_mode),
                           0);
    if (st != 0) {
      break;
    }
    // Contiguous header+key — a packed struct inserts alignment padding and
    // BCryptImportKey then reads the wrong 16 key bytes (byethost cookie fails).
    std::vector<BYTE> blob(sizeof(BCRYPT_KEY_DATA_BLOB_HEADER) + 16);
    auto* hdr = reinterpret_cast<BCRYPT_KEY_DATA_BLOB_HEADER*>(blob.data());
    hdr->dwMagic = BCRYPT_KEY_DATA_BLOB_MAGIC;
    hdr->dwVersion = BCRYPT_KEY_DATA_BLOB_VERSION1;
    hdr->cbKeyData = 16;
    memcpy(blob.data() + sizeof(BCRYPT_KEY_DATA_BLOB_HEADER), key.data(), 16);
    st = BCryptImportKey(h_alg, nullptr, BCRYPT_KEY_DATA_BLOB, &h_key, nullptr, 0,
                         blob.data(), static_cast<ULONG>(blob.size()), 0);
    if (st != 0) {
      break;
    }
    std::vector<BYTE> iv_copy = iv;
    plain->assign(cipher.size(), 0);
    ULONG out_len = 0;
    st = BCryptDecrypt(h_key, const_cast<PUCHAR>(cipher.data()),
                       static_cast<ULONG>(cipher.size()), nullptr, iv_copy.data(),
                       static_cast<ULONG>(iv_copy.size()), plain->data(),
                       static_cast<ULONG>(plain->size()), &out_len, 0);
    if (st != 0) {
      break;
    }
    plain->resize(out_len);
    ok = true;
  } while (false);
  if (h_key) {
    BCryptDestroyKey(h_key);
  }
  if (h_alg) {
    BCryptCloseAlgorithmProvider(h_alg, 0);
  }
  return ok;
}

std::string SolveByethostTestCookie(const std::string& html) {
  if (html.find("toNumbers(") == std::string::npos ||
      html.find("__test") == std::string::npos) {
    return {};
  }
  std::vector<std::string> nums;
  const std::string marker = "toNumbers(\"";
  size_t pos = 0;
  while (nums.size() < 3) {
    const size_t a = html.find(marker, pos);
    if (a == std::string::npos) {
      break;
    }
    const size_t b = a + marker.size();
    const size_t c = html.find('"', b);
    if (c == std::string::npos) {
      break;
    }
    nums.push_back(html.substr(b, c - b));
    pos = c + 1;
  }
  if (nums.size() < 3) {
    return {};
  }
  const auto key = HexToBytes(nums[0]);
  const auto iv = HexToBytes(nums[1]);
  const auto cipher = HexToBytes(nums[2]);
  std::vector<BYTE> plain;
  if (!Aes128CbcDecrypt(key, iv, cipher, &plain) || plain.empty()) {
    return {};
  }
  return BytesToHex(plain.data(), plain.size());
}

struct UrlParts {
  bool https = true;
  std::wstring host;
  INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
  std::wstring path;  // request target: path + query, begins with /
};

bool CrackUrl(const std::wstring& url, UrlParts* out) {
  if (!out) {
    return false;
  }
  URL_COMPONENTSW uc{};
  uc.dwStructSize = sizeof(uc);
  wchar_t host[256]{};
  wchar_t path[2048]{};
  wchar_t extra[8192]{};
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  // "?query#fragment" lives in lpszExtraInfo, not lpszUrlPath — reading
  // only the path would silently drop any query (same fix as
  // update_check).
  uc.lpszExtraInfo = extra;
  uc.dwExtraInfoLength = 8192;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
    return false;
  }
  out->https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
  out->host.assign(host, uc.dwHostNameLength);
  out->port = uc.nPort;
  out->path = updguard::JoinRequestTarget(
      std::wstring(path, uc.dwUrlPathLength),
      std::wstring(extra, uc.dwExtraInfoLength));
  return !out->host.empty();
}

std::wstring NormalizeBase(const std::wstring& base) {
  std::wstring b = base.empty() ? kDefaultBase : base;
  while (!b.empty() && (b.back() == L' ' || b.back() == L'\t')) {
    b.pop_back();
  }
  if (!b.empty() && b.back() != L'/') {
    b.push_back(L'/');
  }
  if (b.empty()) {
    b = kDefaultBase;
  }
  return b;
}

struct Session {
  std::wstring api_base = kDefaultBase;
  std::wstring login;
  std::wstring token;
  std::wstring kdf_salt;      // base64 (Python wire format)
  int kdf_iterations = 0;
  std::wstring key_check;
  std::wstring kdf_algo;      // "pbkdf2" | "argon2id"
  bool is_admin = false;      // 登录响应里的权限标记，仅用于 UI 显隐
  std::string master_key_dpapi;  // 本机 DPAPI 加密后的 32 字节主密钥（dpapi:...）
  // Server session lifetime metadata (ISO-8601 UTC) for refresh
  // scheduling; empty for sessions saved before refresh support.
  std::string token_expires_at;
  std::string token_refresh_after;
};

std::mutex g_session_mutex;

// Cross-process session-file lock (AUDIT5 P1-1). g_session_mutex only
// serialises threads of THIS process; main / DeskNote / DeskTerm share
// the session file, so every read-compare-write (token refresh, 401
// cleanup, same-login field write-back, logout, login save, api-base
// rewrite, legacy migration) must also hold a named mutex, or a refresh
// in flight in one process can write back a session another process
// just logged out / replaced. Lock order is always g_session_mutex
// first, then this — the cross-process holder never waits on another
// process's in-process mutex, so no cycle. The name is keyed by the
// session path (lifeguard::SessionMutexNameForPath) so portable and
// installed copies do not serialise against each other.
//
// Timeout policy: the section is DPAPI + one flushed atomic write
// (normally well under a second; WAIT_ABANDONED from a crashed holder
// counts as acquired). Conditional saves abort on timeout/failure —
// skipping a refresh/write-back is always safe. Explicit login/logout
// proceed unlocked after the wait rather than hang the UI on a wedged
// sibling; that residual race needs a sibling stuck >10s inside the
// section, and the conditional side still re-reads under the lock.
class SessionFileLock {
 public:
  explicit SessionFileLock(bool required) {
    const std::wstring name =
        lifeguard::SessionMutexNameForPath(SessionPath());
    handle_ = CreateMutexW(nullptr, FALSE, name.c_str());
    if (!handle_) {
      LogLine(L"[vault] session mutex create failed err=%lu",
              static_cast<unsigned long>(GetLastError()));
      ok_ = !required;
      return;
    }
    const DWORD wait = WaitForSingleObject(handle_, kWaitMs);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
      locked_ = true;
      ok_ = true;
      return;
    }
    LogLine(L"[vault] session mutex wait failed result=%lu err=%lu",
            static_cast<unsigned long>(wait),
            static_cast<unsigned long>(GetLastError()));
    ok_ = !required;
  }
  ~SessionFileLock() {
    if (locked_) {
      ReleaseMutex(handle_);
    }
    if (handle_) {
      CloseHandle(handle_);
    }
  }
  SessionFileLock(const SessionFileLock&) = delete;
  SessionFileLock& operator=(const SessionFileLock&) = delete;
  // False only for a required (conditional) section that could not get
  // the lock: the caller must abort without touching the file.
  bool ok() const { return ok_; }

 private:
  static constexpr DWORD kWaitMs = 10000;
  HANDLE handle_ = nullptr;
  bool locked_ = false;
  bool ok_ = false;
};

std::atomic<uint64_t> g_session_gen{1};
std::atomic<int64_t> g_next_refresh_check{0};
std::mutex g_session_clear_cb_mu;
std::function<void()> g_session_clear_cb;
std::function<void()> g_session_expired_cb;

constexpr char kTokenDpapiPrefix[] = "dpapi:";

std::string ProtectTokenForDisk(const std::wstring& token) {
  if (token.empty()) return "";
  std::string utf8 = NarrowUtf8(token);
  DATA_BLOB in_blob{};
  in_blob.pbData = reinterpret_cast<BYTE*>(utf8.data());
  in_blob.cbData = static_cast<DWORD>(utf8.size());
  DATA_BLOB out_blob{};
  const BOOL ok = CryptProtectData(&in_blob, L"DeskTidySessionToken", nullptr,
                                   nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                                   &out_blob);
  SecureZeroMemory(utf8.data(), utf8.size());
  if (!ok) {
    return "";
  }
  std::vector<BYTE> cipher(out_blob.pbData, out_blob.pbData + out_blob.cbData);
  LocalFree(out_blob.pbData);
  return std::string(kTokenDpapiPrefix) + VaultBytesToB64(cipher);
}

std::wstring UnprotectTokenFromDisk(const std::string& raw) {
  if (raw.empty()) return L"";
  if (raw.rfind(kTokenDpapiPrefix, 0) != 0) {
    // 向下兼容旧版明文 token，下一次保存会话时将自动升级为 DPAPI 密文。
    return WidenUtf8(raw);
  }
  std::vector<BYTE> cipher =
      VaultB64ToBytes(raw.substr(sizeof(kTokenDpapiPrefix) - 1));
  if (cipher.empty()) return L"";
  DATA_BLOB in_blob{};
  in_blob.pbData = cipher.data();
  in_blob.cbData = static_cast<DWORD>(cipher.size());
  DATA_BLOB out_blob{};
  if (!CryptUnprotectData(&in_blob, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    return L"";
  }
  std::string plain(reinterpret_cast<const char*>(out_blob.pbData),
                    out_blob.cbData);
  SecureZeroMemory(out_blob.pbData, out_blob.cbData);
  LocalFree(out_blob.pbData);
  std::wstring out = WidenUtf8(plain);
  if (!plain.empty()) SecureZeroMemory(plain.data(), plain.size());
  return out;
}

std::string ProtectMasterKeyForDisk(const std::vector<BYTE>& key) {
  if (key.size() != kVaultKeyLen) return "";
  std::vector<BYTE> copy = key;
  DATA_BLOB in_blob{};
  in_blob.pbData = copy.data();
  in_blob.cbData = static_cast<DWORD>(copy.size());
  DATA_BLOB out_blob{};
  const BOOL ok = CryptProtectData(&in_blob, L"DeskTidyVaultMasterKey", nullptr,
                                   nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                                   &out_blob);
  SecureZeroMemory(copy.data(), copy.size());
  if (!ok || !out_blob.pbData || out_blob.cbData == 0) {
    return "";
  }
  std::vector<BYTE> cipher(out_blob.pbData, out_blob.pbData + out_blob.cbData);
  LocalFree(out_blob.pbData);
  return std::string(kTokenDpapiPrefix) + VaultBytesToB64(cipher);
}

bool UnprotectMasterKeyFromDisk(const std::string& raw, std::vector<BYTE>* out) {
  if (!out) return false;
  out->clear();
  if (raw.rfind(kTokenDpapiPrefix, 0) != 0) {
    return false;  // 主密钥只接受本机 DPAPI 密文，绝不接受明文
  }
  const std::vector<BYTE> cipher =
      VaultB64ToBytes(raw.substr(sizeof(kTokenDpapiPrefix) - 1));
  if (cipher.empty()) return false;
  DATA_BLOB in_blob{};
  in_blob.pbData = const_cast<BYTE*>(cipher.data());
  in_blob.cbData = static_cast<DWORD>(cipher.size());
  DATA_BLOB out_blob{};
  if (!CryptUnprotectData(&in_blob, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    return false;
  }
  const bool valid = (out_blob.cbData == kVaultKeyLen && out_blob.pbData != nullptr);
  if (valid) {
    out->assign(out_blob.pbData, out_blob.pbData + out_blob.cbData);
  }
  if (out_blob.pbData) {
    SecureZeroMemory(out_blob.pbData, out_blob.cbData);
    LocalFree(out_blob.pbData);
  }
  return valid;
}

bool IsAllowedApiUrl(const UrlParts& parts) {
  if (parts.host.empty()) return false;
  if (parts.https) return true;
  // 仅允许本地环回调试使用明文 HTTP，远程地址一律强制 HTTPS。
  return _wcsicmp(parts.host.c_str(), L"localhost") == 0 ||
         parts.host == L"127.0.0.1" || parts.host == L"::1";
}

bool IsSafeHttpHeaderToken(const std::wstring& token) {
  for (wchar_t c : token) {
    if (c < 0x20 || c == 0x7F || c == L'\r' || c == L'\n') return false;
  }
  return true;
}

bool IsValidApiBaseUrl(const std::wstring& raw) {
  if (raw.empty()) return false;
  for (wchar_t c : raw) {
    if (c <= 0x20 || c == 0x7F || c == L'@' || c == L'?' || c == L'#') {
      return false;
    }
  }
  const std::wstring norm = NormalizeBase(raw);
  UrlParts parts;
  return CrackUrl(norm, &parts) && IsAllowedApiUrl(parts);
}

Session ParseSessionFromFile(const std::wstring& path, bool* exists_out = nullptr) {
  Session s;
  std::ifstream in(path);
  if (!in) {
    if (exists_out) *exists_out = false;
    return s;
  }
  if (exists_out) *exists_out = true;
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  std::string api, login, token, salt, check, algo;
  if (FindStringField(json, "api_base", &api) && !api.empty()) {
    const std::wstring wapi = WidenUtf8(api);
    if (IsValidApiBaseUrl(wapi)) {
      s.api_base = NormalizeBase(wapi);
    }
  }
  if (FindStringField(json, "login", &login)) {
    s.login = WidenUtf8(login);
  }
  if (FindStringField(json, "token", &token)) {
    std::wstring tok = UnprotectTokenFromDisk(token);
    if (IsSafeHttpHeaderToken(tok)) {
      s.token = std::move(tok);
    } else if (!tok.empty()) {
      SecureZeroMemory(tok.data(), tok.size() * sizeof(wchar_t));
    }
  }
  if (FindStringField(json, "kdf_salt", &salt)) {
    s.kdf_salt = WidenUtf8(salt);
  }
  int iters = 0;
  if (FindIntField(json, "kdf_iterations", &iters)) {
    s.kdf_iterations = iters;
  }
  if (FindStringField(json, "key_check", &check)) {
    s.key_check = WidenUtf8(check);
  }
  if (FindStringField(json, "kdf_algo", &algo)) {
    s.kdf_algo = WidenUtf8(algo);
  }
  bool admin = false;
  if (FindBoolField(json, "is_admin", &admin)) {
    s.is_admin = admin;
  }
  std::string mk_dpapi;
  if (FindStringField(json, "master_key", &mk_dpapi) &&
      mk_dpapi.rfind(kTokenDpapiPrefix, 0) == 0) {
    s.master_key_dpapi = std::move(mk_dpapi);
  }
  FindStringField(json, "token_expires_at", &s.token_expires_at);
  FindStringField(json, "token_refresh_after", &s.token_refresh_after);
  return s;
}

bool SaveMigratedSessionIfStillAbsent(const Session& migrated);

// Session cache (guarded by g_session_mutex). LoadSession() is called from
// hot UI paths — tab-bar paint (per tab), library-rail push (per file via
// PathIsCloudSynced), menu enable checks — and each miss opens + parses the
// JSON and runs DPAPI CryptUnprotectData on the token. Keyed on the session
// file's path/mtime/size so a login or logout written by the sibling process
// (DeskTidy <-> DeskNote shares this file) is still seen on the next call;
// own-process writes invalidate the entry directly.
struct SessionCache {
  bool valid = false;
  std::wstring path;
  FILETIME mtime{};
  ULONGLONG size = 0;
  bool exists = false;
  Session session;
};
SessionCache g_session_cache;

bool SessionStat(const std::wstring& path, FILETIME* mtime,
                 ULONGLONG* size) {
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    return false;
  }
  if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
    return false;
  }
  *mtime = fad.ftLastWriteTime;
  *size = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
  return true;
}

void InvalidateSessionCacheLocked() {
  if (!g_session_cache.session.token.empty()) {
    SecureZeroMemory(g_session_cache.session.token.data(),
                     g_session_cache.session.token.size() * sizeof(wchar_t));
  }
  g_session_cache.session = Session{};
  g_session_cache.valid = false;
}

void InvalidateSessionCache() {
  std::lock_guard<std::mutex> lock(g_session_mutex);
  InvalidateSessionCacheLocked();
}

// LoadSession 的持锁版：调用方必须已持有 g_session_mutex。需要迁移旧
// 会话文件时置 *should_migrate 并把待迁移会话放进 *migrated_out，
// 由调用方释放锁后 SaveSession（SaveSession 自己也要拿同一把锁），
// 再重新快照——迁移落盘会递增代次，快照必须取迁移后的状态。
Session LoadSessionLocked(bool* should_migrate, Session* migrated_out) {
  *should_migrate = false;
  const std::wstring path = SessionPath();
  FILETIME mtime{};
  ULONGLONG size = 0;
  const bool exists = SessionStat(path, &mtime, &size);
  // Windows 文件时间戳粒度约 15.6ms：若文件修改时间距当前不足 100ms，
  // 跳过 stat 缓存直接重读，避免兄弟进程同 tick 轮换定长 token/换号时命中陈旧缓存。
  bool within_tick_window = false;
  if (exists) {
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER now_u{}, m_u{};
    now_u.LowPart = now_ft.dwLowDateTime;
    now_u.HighPart = now_ft.dwHighDateTime;
    m_u.LowPart = mtime.dwLowDateTime;
    m_u.HighPart = mtime.dwHighDateTime;
    if (now_u.QuadPart >= m_u.QuadPart &&
        (now_u.QuadPart - m_u.QuadPart) < 1000000ULL) {  // 100ms in 100ns units
      within_tick_window = true;
    }
  }
  if (!within_tick_window && g_session_cache.valid &&
      g_session_cache.path == path && g_session_cache.exists == exists &&
      (!exists ||
       (CompareFileTime(&g_session_cache.mtime, &mtime) == 0 &&
        g_session_cache.size == size))) {
    return g_session_cache.session;
  }
  if (exists) {
    bool parsed_exists = false;
    Session s = ParseSessionFromFile(path, &parsed_exists);
    g_session_cache.valid = true;
    g_session_cache.path = path;
    g_session_cache.exists = parsed_exists;
    g_session_cache.mtime = mtime;
    g_session_cache.size = size;
    g_session_cache.session = s;
    return s;
  }
  // 平滑迁移旧版独立验证器会话（desktidy_totp_session.json -> 桌面共享会话）
  const std::wstring legacy_path =
      JoinPath(NativeDataDir(), L"desktidy_totp_session.json");
  bool legacy_exists = false;
  Session legacy = ParseSessionFromFile(legacy_path, &legacy_exists);
  if (legacy_exists && !legacy.token.empty()) {
    *migrated_out = std::move(legacy);
    *should_migrate = true;
    return *migrated_out;
  }
  g_session_cache.valid = true;
  g_session_cache.path = path;
  g_session_cache.exists = false;
  g_session_cache.mtime = FILETIME{};
  g_session_cache.size = 0;
  g_session_cache.session = Session{};
  return Session{};
}

// Defined after VaultClient/RequestRetry below.
void MaybeRefreshSessionAsync(const Session& snapshot);

// 旧会话迁移保存失败后的重读：只读共享文件本身，绝不返回未落盘的
// 迁移快照（B-P1-3 幽灵已登录：保存失败/兄弟进程已登出或换号时，
// 调用方看到的必须是当前真实状态）。失败后节流 30s 再重试迁移，
// LoadSession 是热路径，不能每次都做 DPAPI+写文件尝试。
std::atomic<ULONGLONG> g_migrate_retry_after{0};

Session LoadSharedSessionOnly() {
  std::lock_guard<std::mutex> lock(g_session_mutex);
  return ParseSessionFromFile(SessionPath());
}

bool TryMigrateLegacySession(const Session& migrated) {
  if (GetTickCount64() < g_migrate_retry_after.load(std::memory_order_acquire)) {
    return false;
  }
  if (SaveMigratedSessionIfStillAbsent(migrated)) {
    return true;
  }
  g_migrate_retry_after.store(GetTickCount64() + 30000,
                              std::memory_order_release);
  return false;
}

Session LoadSession() {
  Session migrated;
  bool should_migrate = false;
  Session s;
  {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    s = LoadSessionLocked(&should_migrate, &migrated);
  }
  if (should_migrate) {
    if (TryMigrateLegacySession(migrated)) {
      return migrated;
    }
    return LoadSharedSessionOnly();
  }
  return s;
}

// 会话快照 + 期望校验（P1-2 临界区设计）：在同一把 g_session_mutex 内
// 一次性读出 {代次, login, token} 并校验 expected。SaveSession /
// ClearSessionFile / ClearSessionIfTokenMatches 也都在这把锁内完成
// 「写文件 + 递增代次」，所以本进程内的换号要么整体发生在快照之前
// （校验看到新账号 -> 中止），要么整体发生在快照之后（请求用快照里
// 期望账号自己的 token 发出，至多被服务端 401 拒绝，且 401 清理按
// 旧 token 比对、不会误清新会话）。兄弟进程换号不递增本进程代次，
// 但 LoadSessionLocked 按文件 mtime/size 重读共享会话文件，快照里
// 的 login 已是新账号，账号比对同样中止。校验通过后调用方只准用
// *out 里的 token，绝不重新 LoadSession 取 token。
// expected 为 nullptr 时不做绑定（旧调用方兼容），仍走同一快照路径。
// 返回 false 时请求不得发出；*err 区分 NotLoggedIn / SessionMismatch。
bool AcquireAuthedSession(const VaultExpectedSession* expected, Session* out,
                          VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (!out) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  bool migrate_tried = false;
  for (;;) {
    Session migrated;
    bool should_migrate = false;
    Session s;
    uint64_t generation = 0;
    {
      std::lock_guard<std::mutex> lock(g_session_mutex);
      generation = g_session_gen.load(std::memory_order_acquire);
      s = LoadSessionLocked(&should_migrate, &migrated);
    }
    if (should_migrate && !migrate_tried) {
      migrate_tried = true;
      TryMigrateLegacySession(migrated);  // 落盘后重新快照再校验（失败也不死循环）
      continue;
    }
    if (should_migrate) {
      // 迁移保存失败：快照是未落盘的幽灵会话，重读共享文件当前态
      // 再校验（B-P1-3），绝不拿幽灵 token 发请求。
      s = LoadSharedSessionOnly();
    }
    if (s.token.empty()) {
      if (err) *err = VaultRequestError::NotLoggedIn;
      return false;
    }
    if (expected) {
      const VaultRequestError check = VaultCheckExpectedSession(
          *expected, generation, s.login, /*has_token=*/true);
      if (check != VaultRequestError::None) {
        LogLine(L"%s",
                L"[vault] session changed since caller validation; "
                L"aborting request without sending");
        if (err) *err = check;
        return false;
      }
    }
    MaybeRefreshSessionAsync(s);
    *out = std::move(s);
    return true;
  }
}

void NotifySharedSessionChanged(VaultSessionChangeKind kind) {
  const UINT msg = ::VaultHttpSharedSessionMessage();
  if (msg) {
    PostMessageW(HWND_BROADCAST, msg,
                 static_cast<WPARAM>(GetCurrentProcessId()),
                 static_cast<LPARAM>(kind));
  }
}

void NotifySharedSessionChanged(bool identity_changed) {
  NotifySharedSessionChanged(identity_changed ? kVaultSessionChangeIdentity
                                              : kVaultSessionChangeMetadata);
}

// 登出/换号时清理在线笔记的本机残留：在线笔记磁盘缓存（含正文）与可选的
// 待上传队列镜像（手动登出/换号清队列；401 令牌过期保留按账号隔离的待推送队列，
// 以便重新登录原账号后自动续传）。
// 递归删 online_note_cache 下全部账号子目录与旧版平铺文件。
void ClearOnlineNoteLocalFiles(bool clear_push_pending = true) {
  if (clear_push_pending) {
    const std::wstring pending =
        JoinPath(NativeDataDir(), L"notes_push_pending.json");
    DeleteFileW(pending.c_str());
    DeleteFileW((pending + L".bak").c_str());
  }
  const std::wstring cache_dir =
      JoinPath(NativeDataDir(), L"online_note_cache");
  std::vector<std::wstring> dirs{cache_dir};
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
}

// 持锁版保存：调用方已持有 g_session_mutex + SessionFileLock。
// token_rotation=true 表示
// 同账号 refresh 轮换：token 变了但身份没变，不递增代次（否则在途的
// 笔记推送/导入批次会被误判会话已变化整批隔离）。
bool SaveSessionLocked(const Session& s, bool token_rotation = false) {
  const std::string disk_token =
      s.token.empty() ? std::string() : ProtectTokenForDisk(s.token);
  if (!s.token.empty() && disk_token.empty()) {
    return false;  // DPAPI 不可用时拒绝明文落盘 Bearer Token
  }
  std::ostringstream out;
  out << "{\n  \"api_base\": \""
      << EscapeJson(NarrowUtf8(NormalizeBase(s.api_base))) << "\",\n"
      << "  \"login\": \"" << EscapeJson(NarrowUtf8(s.login)) << "\",\n"
      << "  \"token\": \"" << EscapeJson(disk_token) << "\"";
  if (!s.kdf_salt.empty()) {
    out << ",\n  \"kdf_salt\": \"" << EscapeJson(NarrowUtf8(s.kdf_salt)) << "\"";
  }
  if (s.kdf_iterations > 0) {
    out << ",\n  \"kdf_iterations\": " << s.kdf_iterations;
  }
  if (!s.kdf_algo.empty()) {
    out << ",\n  \"kdf_algo\": \"" << EscapeJson(NarrowUtf8(s.kdf_algo)) << "\"";
  }
  if (!s.key_check.empty()) {
    out << ",\n  \"key_check\": \"" << EscapeJson(NarrowUtf8(s.key_check)) << "\"";
  }
  if (s.is_admin) {
    out << ",\n  \"is_admin\": true";
  }
  if (!s.master_key_dpapi.empty()) {
    out << ",\n  \"master_key\": \"" << EscapeJson(s.master_key_dpapi) << "\"";
  }
  if (!s.token_expires_at.empty()) {
    out << ",\n  \"token_expires_at\": \""
        << EscapeJson(s.token_expires_at) << "\"";
  }
  if (!s.token_refresh_after.empty()) {
    out << ",\n  \"token_refresh_after\": \""
        << EscapeJson(s.token_refresh_after) << "\"";
  }
  out << "\n}\n";
  const std::wstring path = SessionPath();
  // 禁用 .bak 并在替换落地前先对临时文件收紧仅当前用户可读 DACL，消除窗口期。
  DeleteFileW((path + L".bak").c_str());
  // 代次只在身份（login/token）变化时递增：SetApiBase、主密钥落盘、
  // key_check 回写这类同会话字段更新若也递增，会把正在推送/导入的
  // 批次整批误判为「会话已变化」隔离掉（且 Unlock 内捕获的期望会在
  // SetMasterKey 落盘后立刻失效）。身份比对在同一把锁内读当前文件，
  // 与写入原子完成。
  const Session prev = ParseSessionFromFile(path);
  const bool identity_changed =
      VaultNormalizeAccount(prev.login) != VaultNormalizeAccount(s.login) ||
      (!token_rotation && prev.token != s.token);
  const bool ok = AtomicWriteUtf8File(path, out.str(), false, true);
  if (ok) {
    InvalidateSessionCacheLocked();
    if (identity_changed) {
      g_session_gen.fetch_add(1, std::memory_order_acq_rel);
      g_next_refresh_check.store(0, std::memory_order_release);
    }
    NotifySharedSessionChanged(identity_changed);
  }
  return ok;
}


// Legacy-session migration save: only when the shared file is still
// absent AND the legacy file still holds the migrated token, all under
// the cross-process lock. An unconditional save here could
// resurrect a session a sibling process just logged out (logout
// deletes both files; the migration snapshot predates it).
bool SaveMigratedSessionIfStillAbsent(const Session& migrated) {
  std::lock_guard<std::mutex> lock(g_session_mutex);
  SessionFileLock file_lock(/*required=*/true);
  if (!file_lock.ok()) {
    return false;
  }
  bool exists = false;
  const Session cur = ParseSessionFromFile(SessionPath(), &exists);
  if (exists && !cur.token.empty()) {
    return false;  // a sibling already has a live session
  }
  const std::wstring legacy_path =
      JoinPath(NativeDataDir(), L"desktidy_totp_session.json");
  const Session legacy = ParseSessionFromFile(legacy_path);
  if (legacy.token.empty() || legacy.token != migrated.token) {
    return false;  // logged out / replaced since the snapshot
  }
  return SaveSessionLocked(migrated);
}

// 条件保存：仅当当前会话仍是 s 所属的那一次登录（login+token 都未
// 变）时才写回。字段回写类路径（主密钥落盘、key_check 回写）先
// LoadSession 再改字段再 Save，中间换号会把旧账号会话整体覆盖回
// 文件、甚至把旧主密钥写进新账号会话；这里在进程内锁+跨进程文件锁
// 内复核+写入（AUDIT5 P1-1：只持进程内锁时兄弟进程的登出/换号可被
// 写回复活）。拿不到跨进程锁就放弃本次回写，绝不无锁写。
bool SaveSessionIfSameLogin(const Session& s) {
  std::lock_guard<std::mutex> lock(g_session_mutex);
  SessionFileLock file_lock(/*required=*/true);
  if (!file_lock.ok()) {
    return false;
  }
  const Session cur = ParseSessionFromFile(SessionPath());
  if (cur.token.empty() || cur.token != s.token ||
      VaultNormalizeAccount(cur.login) != VaultNormalizeAccount(s.login)) {
    return false;
  }
  return SaveSessionLocked(s);
}


// 登录落盘（B-P1-4/P1-5）：登录请求发出前捕获 snapshot，网络/浏览器
// 等待期间兄弟进程可能已登录别的账号或改了 api_base。旧代码拿过期
// 快照无条件 SaveSession，会把新会话整体覆写回去。这里在进程内锁+
// 跨进程锁内重读当前文件合并：
//  - api_base 已变：中止（token 是旧主机签发的，绝不写进新主机配置）；
//  - 当前文件里出现「快照时不存在的、且与本次登录不同的」已登录
//    账号：中止，保留兄弟进程的新会话（本次登录报 SessionChanged）；
//  - 同账号重登录/快照账号仍在/当前未登录：以当前文件为底合并字段，
//    响应缺失的 KDF 等字段同账号保留、换号清空；
//  - 主密钥 DPAPI：密码登录一律先清、解锁成功后重写（同账号改密/
//    换钥后旧 blob 不得与新 token 配对）；浏览器登录无密码可解锁，
//    仅当响应 key_check 与当前文件一致且非空时保留（绑定校验，
//    GetMasterKey 恢复时也会复核 key_check），否则清。
struct LoginSessionFields {
  std::wstring login;
  std::wstring token;
  std::string token_expires_at;
  std::string token_refresh_after;
  bool has_kdf_salt = false;
  std::wstring kdf_salt;
  bool has_kdf_iterations = false;
  int kdf_iterations = 0;
  bool has_kdf_algo = false;
  std::wstring kdf_algo;
  bool has_key_check = false;
  std::wstring key_check;
  bool has_is_admin = false;
  bool is_admin = false;
  bool clear_master_key_always = false;  // 密码登录=true
};

enum class LoginSaveResult { Saved, Superseded, Failed };

LoginSaveResult SaveLoginSessionMerged(const Session& snapshot,
                                       const LoginSessionFields& f,
                                       bool* account_switched) {
  if (account_switched) *account_switched = false;
  std::lock_guard<std::mutex> lock(g_session_mutex);
  // 合并判断依赖锁内读到的当前文件：拿不到跨进程锁时读到的 cur 可能
  // 正被兄弟进程改写，合并结果不可信——中止本次登录落盘并报
  // SessionChanged（Superseded），绝不无锁覆盖（F2-9）。
  SessionFileLock file_lock(/*required=*/true);
  if (!file_lock.ok()) {
    LogLineA("[vault] login superseded: session file lock unavailable");
    return LoginSaveResult::Superseded;
  }
  Session cur = ParseSessionFromFile(SessionPath());
  if (_wcsicmp(NormalizeBase(cur.api_base).c_str(),
               NormalizeBase(snapshot.api_base).c_str()) != 0) {
    LogLineA("[vault] login superseded: api_base changed during login");
    return LoginSaveResult::Superseded;
  }
  const std::wstring next_acct = VaultNormalizeAccount(f.login);
  const std::wstring cur_acct =
      cur.token.empty() ? std::wstring() : VaultNormalizeAccount(cur.login);
  const std::wstring snap_acct = snapshot.token.empty()
                                     ? std::wstring()
                                     : VaultNormalizeAccount(snapshot.login);
  if (!cur_acct.empty() && cur_acct != next_acct && cur_acct != snap_acct) {
    LogLineA("[vault] login superseded: sibling session changed during login");
    return LoginSaveResult::Superseded;
  }
  // token 比对（F2-9）：快照账号与当前账号相同也不能证明会话没变——
  // 兄弟进程在登录等待期间以同账号重新登录（新 token）后，本次异账号
  // 登录若继续落盘会把那次刚完成的登录整体覆盖。当前 token 与快照
  // 不同且当前账号不是本次登录账号时同样中止；同账号重登录
  // （cur_acct == next_acct）是同一身份，允许合并。
  if (!cur.token.empty() && cur.token != snapshot.token &&
      cur_acct != next_acct) {
    LogLineA("[vault] login superseded: sibling token changed during login");
    return LoginSaveResult::Superseded;
  }
  const bool switched = !cur_acct.empty() && cur_acct != next_acct;
  if (account_switched) *account_switched = switched;
  Session out = cur;  // 以当前文件为底，不回写过期快照字段
  if (switched) {
    out.kdf_salt.clear();
    out.kdf_iterations = 0;
    out.kdf_algo.clear();
    out.key_check.clear();
    out.is_admin = false;
    out.master_key_dpapi.clear();
  }
  out.login = f.login;
  out.token = f.token;
  out.token_expires_at = f.token_expires_at;
  out.token_refresh_after = f.token_refresh_after;
  const bool kdf_changed =
      !switched &&
      ((f.has_kdf_salt && f.kdf_salt != cur.kdf_salt) ||
       (f.has_kdf_iterations && f.kdf_iterations != cur.kdf_iterations) ||
       (f.has_kdf_algo && f.kdf_algo != cur.kdf_algo));
  if (f.has_kdf_salt) out.kdf_salt = f.kdf_salt;
  if (f.has_kdf_iterations) out.kdf_iterations = f.kdf_iterations;
  if (f.has_kdf_algo) out.kdf_algo = f.kdf_algo;
  bool key_check_bound =
      !switched && !kdf_changed && f.has_key_check && !f.key_check.empty() &&
      cur.key_check == f.key_check;
  // 登录响应是服务端对当前密钥世代的权威来源：同账号在别处改密或
  // 换钥后 key_check 会变化，此时 key_check_bound=false 已在下方清空
  // 旧 master_key_dpapi，必须同步更新为服务端新 key_check，否则后续
  // Unlock(new_password) 仍拿旧 key_check 校验会永久锁死。
  if (f.has_key_check) {
    // 响应显式带了 key_check 字段：服务端是当前密钥世代的权威来源。
    // 非空就同步更新（换钥/改密后旧值会让 Unlock(新密码) 永久锁死）；
    // 显式为空表示服务端无校验值（如重置密码后），必须清掉旧值，
    // 否则残留的旧世代校验值同样会锁死解锁。
    out.key_check = f.key_check;
  } else if (!switched && !out.key_check.empty()) {
    // 响应省略了 key_check 字段（老服务端）：仅当 KDF 参数未变且旧值
    // 仍能被现存主密钥 blob 验证时保留；KDF 参数已变或验证不通过则清空，
    // 避免残留旧世代校验值与旧主密钥锁死下次解锁。
    if (kdf_changed) {
      out.key_check.clear();
    } else {
      std::vector<BYTE> restored;
      const bool old_check_still_valid =
          !out.master_key_dpapi.empty() &&
          UnprotectMasterKeyFromDisk(out.master_key_dpapi, &restored) &&
          VaultVerifyKeyCheck(out.key_check, restored);
      if (!old_check_still_valid) {
        out.key_check.clear();
      } else {
        key_check_bound = true;  // 旧 key_check 与现存 blob 仍绑定
      }
      if (!restored.empty()) {
        SecureZeroMemory(restored.data(), restored.size());
      }
    }
  }
  if (f.has_is_admin) out.is_admin = f.is_admin;
  if (f.clear_master_key_always || !key_check_bound) {
    out.master_key_dpapi.clear();
  }
  return SaveSessionLocked(out) ? LoginSaveResult::Saved
                                 : LoginSaveResult::Failed;
}

// Refresh 落盘：仅当共享会话文件里仍是轮换前的旧 token 时才写入新
// token（进程内锁+跨进程文件锁内读文件+写，AUDIT5 P1-1）。三进程
// 共用会话文件：兄弟进程已轮换/换号/登出时放弃本次结果，绝不覆盖
// 更新的会话、绝不复活已登出会话。其它字段取文件现值合并，避免
// 快照里的旧 kdf/master_key 回写覆盖兄弟进程更新。拿不到跨进程锁
// 就放弃本次轮换落盘（旧 token 在服务端宽限内仍可用，下轮重试）。
void RebindMasterKeyToken(const std::wstring& old_token,
                          const std::wstring& new_token);

bool SaveRefreshedToken(const std::wstring& old_token,
                        const std::wstring& new_token,
                        const std::string& expires_at,
                        const std::string& refresh_after) {
  bool saved = false;
  {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    SessionFileLock file_lock(/*required=*/true);
    if (!file_lock.ok()) {
      return false;
    }
    Session cur = ParseSessionFromFile(SessionPath());
    if (cur.token.empty() || cur.token != old_token) {
      return false;
    }
    cur.token = new_token;
    cur.token_expires_at = expires_at;
    cur.token_refresh_after = refresh_after;
    saved = SaveSessionLocked(cur, /*token_rotation=*/true);
  }
  if (saved) {
    // 同账号 token 轮换不改身份，同步更新内存主密钥绑定的 token，
    // 避免下次 VaultHttpGetMasterKey 因 token 变化误销毁内存主密钥。
    RebindMasterKeyToken(old_token, new_token);
  }
  return saved;
}

// 同上，但只更新到期元数据（/auth/me 探针学到的），token 不变。
bool SaveSessionExpiryMetadata(const std::wstring& token,
                               const std::string& expires_at) {
  std::lock_guard<std::mutex> lock(g_session_mutex);
  SessionFileLock file_lock(/*required=*/true);
  if (!file_lock.ok()) {
    return false;
  }
  Session cur = ParseSessionFromFile(SessionPath());
  if (cur.token.empty() || cur.token != token) {
    return false;
  }
  cur.token_expires_at = expires_at;
  return SaveSessionLocked(cur, /*token_rotation=*/true);
}

// expected_login 非空时为期望账号清理（F2-15）：跨进程锁必须拿到、
// 且锁内重读的当前 login 与期望规范化一致才删；不一致/未登录/锁
// 不可用一律不删并返回 false（不递增代次、不广播、不清本地残留）。
// expected_login 为空是旧无条件清理（显式登出兜底）：兄弟进程卡死
// 持锁超过等待时仍继续删，避免 UI 挂死。
bool ClearSessionFileImpl(const std::wstring& expected_login) {
  {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    // Same cross-process lock as the conditional saves: a refresh
    // holding it finishes (and is then deleted) or starts after the
    // delete and re-reads an absent file and aborts — either way the
    // logged-out session cannot be written back.
    SessionFileLock file_lock(/*required=*/!expected_login.empty());
    if (!file_lock.ok()) {
      return false;
    }
    const std::wstring path = SessionPath();
    if (!expected_login.empty()) {
      const Session cur = ParseSessionFromFile(path);
      if (cur.token.empty() ||
          VaultNormalizeAccount(cur.login) !=
              VaultNormalizeAccount(expected_login)) {
        return false;
      }
    }
    DeleteFileW(path.c_str());
    DeleteFileW((path + L".bak").c_str());
    // 一并清理历史独立会话文件，防止下次 LoadSession 重新迁回失效 token
    const std::wstring legacy =
        JoinPath(NativeDataDir(), L"desktidy_totp_session.json");
    if (_wcsicmp(legacy.c_str(), path.c_str()) != 0) {
      DeleteFileW(legacy.c_str());
      DeleteFileW((legacy + L".bak").c_str());
    }
    InvalidateSessionCacheLocked();
    g_session_gen.fetch_add(1, std::memory_order_acq_rel);
    g_next_refresh_check.store(0, std::memory_order_release);
  }
  // 登出即清在线笔记队列镜像与磁盘缓存正文，不等 DeskNote 是否在运行。
  ClearOnlineNoteLocalFiles();
  NotifySharedSessionChanged(true);
  std::function<void()> cb;
  {
    std::lock_guard<std::mutex> lk(g_session_clear_cb_mu);
    cb = g_session_clear_cb;
  }
  if (cb) {
    cb();
  }
  return true;
}

void ClearSessionFile() { ClearSessionFileImpl(L""); }

// 统一 401 自动登出（防 TOCTOU）：在进程内锁+跨进程文件锁内完成 token
// 比对与会话文件删除/缓存失效，避免并发慢请求（本进程或兄弟进程）
// 把用户刚刚重新登录的新会话误删。拿不到跨进程锁就放弃本次清理：
// 过期 token 留在文件里只会让下个请求再 401 一次，无锁删则可能误删
// 兄弟进程刚写入的新会话。
void ClearSessionIfTokenMatches(const std::wstring& expired_token) {
  if (expired_token.empty()) return;
  bool matched = false;
  {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    SessionFileLock file_lock(/*required=*/true);
    if (!file_lock.ok()) {
      return;
    }
    const std::wstring path = SessionPath();
    Session cur = ParseSessionFromFile(path);
    if (!cur.token.empty() && cur.token == expired_token) {
      matched = true;
      DeleteFileW(path.c_str());
      DeleteFileW((path + L".bak").c_str());
      const std::wstring legacy =
          JoinPath(NativeDataDir(), L"desktidy_totp_session.json");
      if (_wcsicmp(legacy.c_str(), path.c_str()) != 0) {
        DeleteFileW(legacy.c_str());
        DeleteFileW((legacy + L".bak").c_str());
      }
      InvalidateSessionCacheLocked();
      g_session_gen.fetch_add(1, std::memory_order_acq_rel);
      g_next_refresh_check.store(0, std::memory_order_release);
    }
  }
  if (!matched) return;
  LogLine(L"[vault] HTTP 401 detected on authed request; clearing expired session");
  VaultHttpClearMasterKey();
  // 401 仅清在线正文磁盘缓存，保留按账号隔离的 notes_push_pending.json 以便续传。
  ClearOnlineNoteLocalFiles(/*clear_push_pending=*/false);
  NotifySharedSessionChanged(kVaultSessionChangeExpired);
  std::function<void()> cb;
  {
    std::lock_guard<std::mutex> lk(g_session_clear_cb_mu);
    cb = g_session_clear_cb;
  }
  if (cb) {
    cb();
  }
  std::function<void()> expired_cb;
  {
    std::lock_guard<std::mutex> lk(g_session_clear_cb_mu);
    expired_cb = g_session_expired_cb;
  }
  if (expired_cb) {
    expired_cb();  // guide re-login; manual logout never reaches here
  }
}

bool IsPasswordCheckEndpoint(const std::wstring& rel_path) {
  return rel_path.find(L"auth/verify-password") != std::wstring::npos ||
         rel_path.find(L"auth/change-password") != std::wstring::npos ||
         rel_path.find(L"auth/login") != std::wstring::npos ||
         rel_path.find(L"auth/register") != std::wstring::npos;
}

struct HttpResponse {
  DWORD status = 0;
  std::string body;
};

// WinHTTP session 句柄（WinHttpOpen）可跨线程共享，提升为进程级单例，
// 各 VaultClient 调用复用同一连接池，避免每次 Open/Close 重新握手。
// request/connect 句柄仍每次新建（WinHTTP 文档：request handle 不可跨线程）。
HINTERNET SharedWinHttpSession() {
  static HINTERNET session = [] {
    HINTERNET h = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) {
      h = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (h) {
      // resolve / connect / send / receive. The old 15/15/20/20 allowed a
      // single request to block ~70s, and RequestRetry runs it up to 3 times —
      // ~210s. Several callers still run on the UI thread (new/rename/delete
      // online note, convert-to-local), so a dead server froze the editor for
      // minutes. Tightened so the worst case stays measurable; retries below
      // still cover transient failures.
      WinHttpSetTimeouts(h, 5000, 5000, 8000, 12000);
    }
    return h;
  }();
  return session;
}

// byethost __test cookie 进程级缓存：跨 VaultClient 复用，避免每次重新挑战。
// 仅在尚未解出或服务端再次返回挑战页（Request 重试路径）时更新，保留过期重试语义。
std::mutex g_cookie_mutex;
std::string g_byethost_cookie;

std::string CachedByethostCookie() {
  std::lock_guard<std::mutex> lk(g_cookie_mutex);
  return g_byethost_cookie;
}

void CacheByethostCookie(const std::string& v) {
  if (v.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lk(g_cookie_mutex);
  g_byethost_cookie = v;
}
class VaultClient {
 public:
  explicit VaultClient(const std::wstring& api_base)
      : base_(NormalizeBase(api_base)) {}
  ~VaultClient() {
    if (!token_.empty()) {
      SecureZeroMemory(token_.data(), token_.size() * sizeof(wchar_t));
    }
  }

  // session 为进程级单例，析构不再关闭（进程退出时由系统回收）。
  bool EnsureSession() { return SharedWinHttpSession() != nullptr; }

  void SetToken(const std::wstring& token) {
    if (!token_.empty()) {
      SecureZeroMemory(token_.data(), token_.size() * sizeof(wchar_t));
      token_.clear();
    }
    if (IsSafeHttpHeaderToken(token)) {
      token_ = token;
    }
  }

  bool EnsureByethost() {
    if (!CachedByethostCookie().empty()) {
      return true;
    }
    HttpResponse resp;
    if (!RawRequest(L"GET", base_, nullptr, false, &resp, false)) {
      return false;
    }
    const std::string tok = SolveByethostTestCookie(resp.body);
    if (!tok.empty()) {
      CacheByethostCookie(tok);
    }
    return true;
  }

  bool Request(const wchar_t* method, const std::wstring& rel_path,
               const std::string* body_utf8, bool auth, HttpResponse* out) {
    if (!EnsureSession()) {
      return false;
    }
    EnsureByethost();
    std::wstring url = base_;
    if (!rel_path.empty()) {
      if (rel_path.front() == L'/') {
        url += rel_path.substr(1);
      } else {
        url += rel_path;
      }
    }
    if (!RawRequest(method, url, body_utf8, auth, out, true)) {
      return false;
    }
    const std::string tok = SolveByethostTestCookie(out->body);
    if (!tok.empty()) {
      CacheByethostCookie(tok);
      // Retry once after solving challenge page.
      if (out->body.find("aes.js") != std::string::npos ||
          out->body.find("This site requires Javascript") != std::string::npos ||
          !JsonOkTrue(out->body)) {
        if (!RawRequest(method, url, body_utf8, auth, out, true)) {
          return false;
        }
      }
    }
    if (auth && out && out->status == 401 && !token_.empty() &&
        !IsPasswordCheckEndpoint(rel_path)) {
      ClearSessionIfTokenMatches(token_);
    }
    return true;
  }

  // Like Request(), but without the JSON parse heuristic — binary asset
  // responses must be returned byte-for-byte, while still solving byethost
  // HTML challenge pages when the cookie expires.
  bool RequestRaw(const wchar_t* method, const std::wstring& rel_path,
                  const std::string* body_utf8, bool auth, HttpResponse* out) {
    if (!EnsureSession() || !out) {
      return false;
    }
    EnsureByethost();
    std::wstring url = base_;
    if (!rel_path.empty()) {
      if (rel_path.front() == L'/') {
        url += rel_path.substr(1);
      } else {
        url += rel_path;
      }
    }
    if (!RawRequest(method, url, body_utf8, auth, out, true)) {
      return false;
    }
    if (out->body.size() < 8192 &&
        out->body.find("toNumbers(") != std::string::npos) {
      const std::string solved = SolveByethostTestCookie(out->body);
      if (!solved.empty()) {
        CacheByethostCookie(solved);
        if (!RawRequest(method, url, body_utf8, auth, out, true)) {
          return false;
        }
      }
    }
    if (auth && out && out->status == 401 && !token_.empty() &&
        !IsPasswordCheckEndpoint(rel_path)) {
      ClearSessionIfTokenMatches(token_);
    }
    return true;
  }

 private:
  bool RawRequest(const wchar_t* method, const std::wstring& url,
                  const std::string* body_utf8, bool auth, HttpResponse* out,
                  bool send_cookie) {
    if (!out || !EnsureSession()) {
      return false;
    }
    UrlParts parts;
    if (!CrackUrl(url, &parts) || !IsAllowedApiUrl(parts)) {
      return false;
    }
    HINTERNET conn =
        WinHttpConnect(SharedWinHttpSession(), parts.host.c_str(), parts.port, 0);
    if (!conn) {
      return false;
    }
    DWORD flags = parts.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req =
        WinHttpOpenRequest(conn, method, parts.path.c_str(), nullptr,
                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!req) {
      WinHttpCloseHandle(conn);
      return false;
    }
    // API 请求禁止自动跟随 30x 重定向，防止降级到 HTTP 或跨站泄露 Authorization/Token 头。
    DWORD redir_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir_policy,
                     sizeof(redir_policy));
    // 站点防护（byethost/ifastnet 的 openresty 层）把"不带 Accept-Encoding
    // 的请求"视为脚本流量：即使携带解出的 __test cookie 也持续下发挑战页，
    // 所有 vault 请求因此全部失败。启用 WinHTTP 自动压缩后，WinHTTP 会
    // 自动附上 "Accept-Encoding: gzip, deflate" 并透明解压响应体；
    // 挑战页检测（body 含 aes.js）在解压后的明文上依然有效。
    DWORD decompression =
        WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
    WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &decompression,
                     sizeof(decompression));

    std::wstring headers = L"Accept: application/json\r\n";
    if (body_utf8) {
      headers += L"Content-Type: application/json; charset=utf-8\r\n";
    }
    if (auth && !token_.empty()) {
      if (!IsSafeHttpHeaderToken(token_)) {
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        return false;
      }
      headers += L"Authorization: Bearer ";
      headers += token_;
      headers += L"\r\nX-Vault-Token: ";
      headers += token_;
      headers += L"\r\n";
    }
    if (send_cookie) {
      const std::string cookie = CachedByethostCookie();
      if (!cookie.empty()) {
        headers += L"Cookie: __test=";
        headers += WidenUtf8(cookie);
        headers += L"\r\n";
      }
    }
    WinHttpAddRequestHeaders(req, headers.c_str(), static_cast<DWORD>(-1),
                             WINHTTP_ADDREQ_FLAG_ADD);
    if (!headers.empty()) {
      SecureZeroMemory(headers.data(), headers.size() * sizeof(wchar_t));
      headers.clear();
    }

    const void* body_ptr = body_utf8 ? body_utf8->data() : nullptr;
    const DWORD body_len =
        body_utf8 ? static_cast<DWORD>(body_utf8->size()) : 0;
    BOOL sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   const_cast<void*>(body_ptr), body_len, body_len,
                                   0);
    if (!sent || !WinHttpReceiveResponse(req, nullptr)) {
      WinHttpCloseHandle(req);
      WinHttpCloseHandle(conn);
      return false;
    }
    DWORD status = 0;
    DWORD status_len = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_len,
                        WINHTTP_NO_HEADER_INDEX);
    out->status = status;
    out->body.clear();
    // Cap the response size. The body is read into memory wholesale; without a
    // limit a hostile/compromised server (or a challenge page) could stream
    // gigabytes and OOM the process. 64 MiB is far above any real JSON / asset
    // payload this client handles (note assets are capped at 2 MB server-side).
    constexpr size_t kMaxResponseBytes = 64u * 1024u * 1024u;
    for (;;) {
      DWORD avail = 0;
      if (!WinHttpQueryDataAvailable(req, &avail)) {
        out->body.clear();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        return false;
      }
      if (avail == 0) {
        break;
      }
      if (out->body.size() + avail > kMaxResponseBytes) {
        LogLineA("[vault] response exceeds %zu bytes — aborting read",
                 kMaxResponseBytes);
        out->body.clear();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        return false;
      }
      std::string chunk(avail, '\0');
      DWORD read = 0;
      if (!WinHttpReadData(req, chunk.data(), avail, &read)) {
        out->body.clear();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        return false;
      }
      chunk.resize(read);
      out->body.append(chunk);
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return true;
  }

  std::wstring base_;
  std::wstring token_;
};

}  // namespace

UINT VaultHttpSharedSessionMessage() {
  static const UINT msg =
      RegisterWindowMessageW(L"DeskTidySharedVaultSessionChanged");
  return msg;
}

void VaultHttpInvalidateSessionCache() { InvalidateSessionCache(); }

uint64_t VaultHttpSessionFileFingerprint() {
  std::ifstream in(SessionPath(), std::ios::binary);
  if (!in) {
    return 0;
  }
  uint64_t hash = 1469598103934665603ULL;
  char buf[4096];
  bool any = false;
  while (in) {
    in.read(buf, sizeof(buf));
    const std::streamsize n = in.gcount();
    for (std::streamsize i = 0; i < n; ++i) {
      hash ^= static_cast<uint64_t>(static_cast<unsigned char>(buf[i]));
      hash *= 1099511628211ULL;
      any = true;
    }
  }
  if (!any) {
    return 0;
  }
  return hash == 0 ? 1 : hash;
}

bool VaultHttpIsValidApiBase(const std::wstring& api_base) {
  return IsValidApiBaseUrl(api_base);
}

void VaultHttpSetApiBase(const std::wstring& api_base) {
  if (!IsValidApiBaseUrl(api_base)) {
    return;
  }
  // 持锁内读-改-写（进程内+跨进程，AUDIT5 P1-1）：分开 Load/Save 时
  // 中间换号/登出会把旧账号会话写回文件。拿不到跨进程锁就放弃本次
  // 改写，绝不无锁把快照写回。
  bool host_changed = false;
  {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    SessionFileLock file_lock(/*required=*/true);
    if (!file_lock.ok()) {
      return;
    }
    Session s = ParseSessionFromFile(SessionPath());
    const std::wstring norm_base = NormalizeBase(api_base);
    if (_wcsicmp(NormalizeBase(s.api_base).c_str(), norm_base.c_str()) != 0) {
      host_changed = true;
      // 切换后端主机时清空旧主机会话令牌、账号名与 KDF/主密钥缓存，严禁将旧身份带到新主机
      s.login.clear();
      s.token.clear();
      s.kdf_salt.clear();
      s.kdf_iterations = 0;
      s.kdf_algo.clear();
      s.key_check.clear();
      s.master_key_dpapi.clear();
      s.token_expires_at.clear();
      s.token_refresh_after.clear();
      s.is_admin = false;
    }
    s.api_base = norm_base;
    SaveSessionLocked(s);
  }
  if (host_changed) {
    // 释放 g_session_mutex 后再清内存主密钥、AES-GCM 句柄缓存与旧主机在线笔记本地残留
    VaultHttpClearMasterKey();
    ClearOnlineNoteLocalFiles();
  }
}

std::wstring VaultHttpGetApiBase() {
  return NormalizeBase(LoadSession().api_base);
}

bool VaultHttpLoggedIn() {
  return !LoadSession().token.empty();
}

std::wstring VaultHttpSessionLogin() {
  const Session s = LoadSession();
  return s.token.empty() ? std::wstring() : s.login;
}

std::string VaultHttpBearerTokenUtf8() {
  Session s = LoadSession();
  MaybeRefreshSessionAsync(s);  // DeskTerm sync path bypasses Acquire*
  std::string token = NarrowUtf8(s.token);
  if (!s.token.empty()) {
    SecureZeroMemory(s.token.data(), s.token.size() * sizeof(wchar_t));
  }
  return token;
}

bool VaultHttpSessionSnapshot(std::wstring* login, std::string* token) {
  Session s = LoadSession();
  MaybeRefreshSessionAsync(s);
  if (login) *login = s.login;
  if (token) *token = NarrowUtf8(s.token);
  if (!s.token.empty()) {
    SecureZeroMemory(s.token.data(), s.token.size() * sizeof(wchar_t));
  }
  return !s.login.empty() && token && !token->empty();
}

bool VaultHttpSessionIsAdmin() {
  return LoadSession().is_admin;
}

bool VaultHttpLoginEx(const std::wstring& login, const std::wstring& password,
                      VaultLoginError* err) {
  if (err) {
    *err = VaultLoginError::None;
  }
  if (login.empty() || password.empty()) {
    if (err) {
      *err = VaultLoginError::Empty;
    }
    return false;
  }
  Session s = LoadSession();
  VaultClient client(s.api_base);
  std::string pw_u8 = NarrowUtf8(password);
  std::string pw_esc = EscapeJson(pw_u8);
  std::string payload = "{\"login\":\"" + EscapeJson(NarrowUtf8(login)) +
                        "\",\"password\":\"" + pw_esc + "\"}";
  if (!pw_u8.empty()) SecureZeroMemory(pw_u8.data(), pw_u8.size());
  if (!pw_esc.empty()) SecureZeroMemory(pw_esc.data(), pw_esc.size());
  HttpResponse resp;
  const bool req_ok = client.Request(L"POST", L"auth/login", &payload, false, &resp);
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());
  if (!req_ok) {
    if (err) {
      *err = VaultLoginError::Network;  // could not reach / parse the server
    }
    return false;
  }
  if (!JsonOkTrue(resp.body)) {
    if (err) {
      *err = VaultLoginError::Rejected;  // the server answered and said no
    }
    return false;
  }
  std::string token;
  if (!FindStringField(resp.body, "token", &token) || token.empty()) {
    if (err) {
      *err = VaultLoginError::Rejected;  // 200 but no session token
    }
    return false;
  }
  std::string login_echo;
  FindStringField(resp.body, "login", &login_echo);
  LoginSessionFields f;
  f.login = login_echo.empty() ? login : WidenUtf8(login_echo);
  f.token = WidenUtf8(token);
  FindStringField(resp.body, "tokenExpiresAt", &f.token_expires_at);
  FindStringField(resp.body, "refreshAfter", &f.token_refresh_after);
  // Adopt server KDF params — never overwrite with local fixed values.
  // 响应缺失的字段由合并保存按同账号保留/换号清空（B-P1-4）。
  std::string salt, check, algo;
  if (FindStringField(resp.body, "kdf_salt", &salt) && !salt.empty()) {
    f.has_kdf_salt = true;
    f.kdf_salt = WidenUtf8(salt);
  }
  int iters = 0;
  if (FindIntField(resp.body, "kdf_iterations", &iters) && iters > 0) {
    f.has_kdf_iterations = true;
    f.kdf_iterations = iters;
  }
  if (FindStringField(resp.body, "key_check", &check)) {
    f.has_key_check = true;
    f.key_check = WidenUtf8(check);
  }
  if (FindStringField(resp.body, "kdf_algo", &algo)) {
    f.has_kdf_algo = true;
    f.kdf_algo = WidenUtf8(algo);
  }
  f.has_is_admin = true;  // 登录响应为权限标记的权威来源，缺失即非管理员
  bool isAdmin = false;
  if (FindBoolField(resp.body, "is_admin", &isAdmin)) {
    f.is_admin = isAdmin;
  }
  // 密码登录先清旧主密钥 DPAPI（B-P1-5），下面 Unlock 成功后重写。
  f.clear_master_key_always = true;
  bool account_switched = false;
  const LoginSaveResult save_result =
      SaveLoginSessionMerged(s, f, &account_switched);
  if (save_result == LoginSaveResult::Superseded) {
    if (err) {
      *err = VaultLoginError::SessionChanged;
    }
    return false;
  }
  const bool saved = save_result == LoginSaveResult::Saved;
  if (saved) {
    VaultHttpClearMasterKey();
    if (account_switched) {
      // 直接换号（未经登出）：旧账号的待上传正文与磁盘缓存不得被新账号
      // 会话继承/唤醒。队列条目另有账号绑定，这里清文件层残留。
      ClearOnlineNoteLocalFiles();
    }
  }

  // 登录成功后立即派生主密钥（方案 C 的「能自动就自动」分支）。
  //
  // 这里拿到的是明文密码，是唯一能零成本解锁的时机。派生失败不视为登录失败：
  // 服务端可能尚未下发 kdf 参数（老账号），此时退化为「打开验证器时弹窗解锁」。
  if (saved) {
    VaultHttpUnlock(password);
  }
  return saved;
}

bool VaultHttpLogin(const std::wstring& login, const std::wstring& password) {
  return VaultHttpLoginEx(login, password, nullptr);
}

bool VaultHttpRegister(const std::wstring& login, const std::wstring& password,
                       const std::wstring& display_name,
                       std::wstring* error_msg) {
  Session s = LoadSession();
  VaultClient client(s.api_base);
  std::string pw_u8 = NarrowUtf8(password);
  std::string pw_esc = EscapeJson(pw_u8);
  std::string payload = "{\"login\":\"" + EscapeJson(NarrowUtf8(login)) +
                        "\",\"password\":\"" + pw_esc +
                        "\",\"display_name\":\"" +
                        EscapeJson(NarrowUtf8(display_name)) + "\"}";
  if (!pw_u8.empty()) SecureZeroMemory(pw_u8.data(), pw_u8.size());
  if (!pw_esc.empty()) SecureZeroMemory(pw_esc.data(), pw_esc.size());
  HttpResponse resp;
  const bool req_ok =
      client.Request(L"POST", L"auth/register", &payload, false, &resp);
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());
  if (!req_ok) {
    if (error_msg) {
      *error_msg = L"无法连接服务器";
    }
    return false;
  }
  if (!JsonOkTrue(resp.body)) {
    if (error_msg) {
      std::string err;
      if (FindStringField(resp.body, "error", &err) && !err.empty()) {
        *error_msg = WidenUtf8(err);
      } else if (FindStringField(resp.body, "message", &err) && !err.empty()) {
        *error_msg = WidenUtf8(err);
      } else {
        *error_msg = L"注册失败（HTTP " + std::to_wstring(resp.status) + L"）";
      }
    }
    return false;
  }
  return true;
}

bool VaultHttpLogoutExpected(const std::wstring& expected_login) {
  if (VaultNormalizeAccount(expected_login).empty()) {
    return false;
  }
  // 只在当前会话确属期望账号时才捕获其 token 供吊销；捕获后、删除前
  // 换号由 ClearSessionFileImpl 锁内复核拦截，届时不删新会话、也
  // 不吊销（旧 token 随其会话被替换自然失效路径处理）。
  Session s = LoadSession();
  if (s.token.empty() ||
      VaultNormalizeAccount(s.login) !=
          VaultNormalizeAccount(expected_login)) {
    return false;
  }
  if (!ClearSessionFileImpl(expected_login)) {
    return false;  // 未删会话：内存主密钥也保留，状态与文件一致
  }
  VaultHttpClearMasterKey();
  // 本地会话已原子清除；服务端吊销走后台线程，绝不阻塞 UI 线程。
  std::wstring api_base = std::move(s.api_base);
  std::wstring token = std::move(s.token);
  std::thread([api_base = std::move(api_base),
               token = std::move(token)]() mutable {
    VaultClient client(api_base);
    client.SetToken(token);
    const std::string empty = "{}";
    HttpResponse resp;
    client.Request(L"POST", L"auth/logout", &empty, true, &resp);
    if (!token.empty()) {
      SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
    }
  }).detach();
  return true;
}

bool VaultHttpLogout() {
  Session s = LoadSession();
  // 先清本地凭据再异步发网络吊销：避免后台 401 登出在网络慢时返回后，
  // 把期间用户刚重新登录的新账号 Session 误删（TOCTOU 竞态），也不卡 UI。
  VaultHttpClearMasterKey();
  ClearSessionFile();
  if (!s.token.empty()) {
    std::wstring api_base = std::move(s.api_base);
    std::wstring token = std::move(s.token);
    std::thread([api_base = std::move(api_base),
                 token = std::move(token)]() mutable {
      VaultClient client(api_base);
      client.SetToken(token);
      const std::string empty = "{}";
      HttpResponse resp;
      client.Request(L"POST", L"auth/logout", &empty, true, &resp);
      if (!token.empty()) {
        SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
      }
    }).detach();
  }
  return true;
}

uint64_t VaultHttpSessionGeneration() {
  return g_session_gen.load(std::memory_order_acquire);
}

VaultExpectedSession VaultHttpCaptureExpectedSession() {
  bool migrate_tried = false;
  for (;;) {
    Session migrated;
    bool should_migrate = false;
    Session s;
    uint64_t generation = 0;
    {
      std::lock_guard<std::mutex> lock(g_session_mutex);
      generation = g_session_gen.load(std::memory_order_acquire);
      s = LoadSessionLocked(&should_migrate, &migrated);
    }
    if (should_migrate && !migrate_tried) {
      migrate_tried = true;
      TryMigrateLegacySession(migrated);
      continue;
    }
    if (should_migrate) {
      s = LoadSharedSessionOnly();  // 迁移失败不捕获幽灵会话（B-P1-3）
    }
    VaultExpectedSession expected;
    expected.generation = generation;
    // 未登录时 account 为空：enabled 恒 true，带它发请求必然中止，
    // 不会因为捕获时没账号就放行给之后登录的账号。
    expected.account =
        s.token.empty() ? std::wstring() : VaultNormalizeAccount(s.login);
    expected.enabled = true;
    return expected;
  }
}

void VaultHttpSetOnSessionCleared(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(g_session_clear_cb_mu);
  g_session_clear_cb = std::move(cb);
}

bool RequestRetry(VaultClient* client, const wchar_t* method,
                  const std::wstring& rel_path, const std::string* body,
                  bool auth, HttpResponse* out) {
  // Two attempts, not three: combined with the per-request timeouts this keeps
  // the worst case roughly half of what three attempts allowed, which matters
  // for the callers that still block the UI thread.
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (client->Request(method, rel_path, body, auth, out)) {
      return true;
    }
    if (attempt == 0) {
      Sleep(400u);
    }
  }
  return false;
}

// --- Session token refresh (AUDIT4 R7) ---
namespace {
std::atomic<bool> g_refresh_in_flight{false};

void RefreshSessionWorker(Session snapshot,
                          vaultrefresh::RefreshDecision decision) {
  struct InFlightGuard {
    ~InFlightGuard() { g_refresh_in_flight.store(false); }
  } guard;
  const uint64_t start_gen = g_session_gen.load(std::memory_order_acquire);
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  auto set_next_check = [start_gen](int64_t ts) {
    // 仅当会话代次未变时更新下次检查时间，防止旧账号在途刷新晚返回
    // 覆写新登录账号的 g_next_refresh_check。
    if (g_session_gen.load(std::memory_order_acquire) == start_gen) {
      g_next_refresh_check.store(ts, std::memory_order_release);
    }
  };
  auto schedule_retry = [&](const std::string& expires_at) {
    set_next_check(
        now + vaultrefresh::RefreshRetryDelaySec(now, expires_at));
  };
  VaultClient client(snapshot.api_base);
  client.SetToken(snapshot.token);

  if (decision == vaultrefresh::RefreshDecision::ProbeMe) {
    // Legacy session without stored metadata: learn expiry from /me.
    // A 401 here already cleared the session + fired the expired
    // callback inside VaultClient::Request.
    HttpResponse me;
    if (!RequestRetry(&client, L"GET", L"auth/me", nullptr, true, &me)) {
      LogLineA("[vault] session probe failed (network); will retry");
      schedule_retry(snapshot.token_expires_at);
      return;
    }
    if (me.status == 401) {
      LogLineA("[vault] session expired; re-login required");
      set_next_check(now + 86400);
      return;
    }
    if (me.status != 200) {
      LogLine(L"[vault] session probe HTTP %lu; will retry",
              static_cast<unsigned long>(me.status));
      schedule_retry(snapshot.token_expires_at);
      return;
    }
    std::string expires_at;
    FindStringField(me.body, "expiresAt", &expires_at);
    bool recommended = false;
    FindBoolField(me.body, "refreshRecommended", &recommended);
    if (!expires_at.empty()) {
      SaveSessionExpiryMetadata(snapshot.token, expires_at);
      snapshot.token_expires_at = expires_at;
    }
    if (!recommended &&
        vaultrefresh::DecideRefresh(true, now, snapshot.token_expires_at,
                                    snapshot.token_refresh_after) !=
            vaultrefresh::RefreshDecision::Due) {
      // Comfortably valid: re-probe in 6h (metadata now stored, so the
      // next check is local until the refresh window approaches).
      set_next_check(now + 6 * 3600);
      return;
    }
  }

  const std::string empty = "{}";
  HttpResponse resp;
  if (!RequestRetry(&client, L"POST", L"auth/refresh", &empty, true,
                    &resp)) {
    LogLineA("[vault] token refresh failed (network); session kept, will retry");
    schedule_retry(snapshot.token_expires_at);
    return;
  }
  if (resp.status == 401) {
    // Truly expired/revoked: VaultClient already cleared the session
    // and fired the re-login guidance callback.
    LogLineA("[vault] token refresh rejected (401); re-login required");
    set_next_check(now + 86400);
    return;
  }
  std::string token;
  if (resp.status != 200 || !JsonOkTrue(resp.body) ||
      !FindStringField(resp.body, "token", &token) || token.empty()) {
    LogLine(L"[vault] token refresh HTTP %lu; session kept, will retry",
            static_cast<unsigned long>(resp.status));
    schedule_retry(snapshot.token_expires_at);
    return;
  }
  std::string expires_at;
  std::string refresh_after;
  FindStringField(resp.body, "tokenExpiresAt", &expires_at);
  FindStringField(resp.body, "refreshAfter", &refresh_after);
  const std::wstring new_token = WidenUtf8(token);
  if (!SaveRefreshedToken(snapshot.token, new_token, expires_at,
                          refresh_after)) {
    // A sibling process already rotated / re-logged-in / logged out:
    // its session wins; our freshly issued token is simply orphaned.
    LogLineA("[vault] token refresh superseded by sibling session change");
    set_next_check(now + 3600);
    return;
  }
  const int64_t refresh_after_epoch =
      vaultrefresh::ParseIso8601Utc(refresh_after);
  set_next_check(refresh_after_epoch > now
                     ? refresh_after_epoch
                     : now + 23 * 24 * 3600);
  LogLineA("[vault] session token refreshed");
}

void MaybeRefreshSessionAsync(const Session& snapshot) {
  if (snapshot.token.empty() || g_refresh_in_flight.load()) {
    return;
  }
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  if (now < g_next_refresh_check.load()) {
    return;
  }
  const vaultrefresh::RefreshDecision decision = vaultrefresh::DecideRefresh(
      true, now, snapshot.token_expires_at, snapshot.token_refresh_after);
  if (decision == vaultrefresh::RefreshDecision::NotDue) {
    // Wake up at refreshAfter, or when the 7-day window opens, but
    // re-check at least every 6h (clock changes, sibling rotation).
    int64_t wake = now + 6 * 3600;
    const int64_t refresh_after =
        vaultrefresh::ParseIso8601Utc(snapshot.token_refresh_after);
    const int64_t expires =
        vaultrefresh::ParseIso8601Utc(snapshot.token_expires_at);
    if (refresh_after > now && refresh_after < wake) wake = refresh_after;
    if (expires > now) {
      const int64_t window_open = expires - vaultrefresh::kRefreshWindowSec;
      if (window_open > now && window_open < wake) wake = window_open;
    }
    g_next_refresh_check.store(wake);
    return;
  }
  bool expected = false;
  if (!g_refresh_in_flight.compare_exchange_strong(expected, true)) {
    return;
  }
  try {
    std::thread(RefreshSessionWorker, snapshot, decision).detach();
  } catch (...) {
    g_refresh_in_flight.store(false);
    g_next_refresh_check.store(now + 3600);
  }
}
}  // namespace

void VaultHttpMaybeRefreshSession() {
  MaybeRefreshSessionAsync(LoadSession());
}

void VaultHttpSetOnSessionExpired(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(g_session_clear_cb_mu);
  g_session_expired_cb = std::move(cb);
}

// --- Master key (in process memory only) ---
namespace {
std::mutex g_master_mutex;
std::vector<BYTE> g_master_key;
std::wstring g_master_key_token;

void RebindMasterKeyToken(const std::wstring& old_token,
                          const std::wstring& new_token) {
  std::lock_guard<std::mutex> mk_lock(g_master_mutex);
  if (g_master_key.size() == kVaultKeyLen && g_master_key_token == old_token) {
    g_master_key_token = new_token;
  }
}
}  // namespace

void VaultHttpSetMasterKey(const std::vector<BYTE>& key) {
  Session s = LoadSession();
  {
    std::lock_guard<std::mutex> lk(g_master_mutex);
    if (!g_master_key.empty()) {
      SecureZeroMemory(g_master_key.data(), g_master_key.size());
    }
    if (!g_master_key_token.empty()) {
      SecureZeroMemory(g_master_key_token.data(),
                       g_master_key_token.size() * sizeof(wchar_t));
    }
    g_master_key = key;
    g_master_key_token = s.token;
  }
  if (key.size() == kVaultKeyLen) {
    // 死 blob 防护（F2-9）：无 key_check 或与本密钥不绑定的 blob
    // 恢复时必被 GetMasterKey 拒绝，落盘只是留一份永远用不了的
    // 密文；仅当 key_check 存在且校验通过才持久化。
    if (!s.token.empty() && !s.key_check.empty() &&
        VaultVerifyKeyCheck(s.key_check, key)) {
      const std::string protected_mk = ProtectMasterKeyForDisk(key);
      if (!protected_mk.empty() && s.master_key_dpapi != protected_mk) {
        s.master_key_dpapi = protected_mk;
        // 期间换号则放弃落盘，绝不把旧主密钥写进新账号会话。
        SaveSessionIfSameLogin(s);
      }
    }
  }
}

void VaultHttpClearMasterKey() {
  {
    std::lock_guard<std::mutex> lk(g_master_mutex);
    if (!g_master_key.empty()) {
      SecureZeroMemory(g_master_key.data(), g_master_key.size());
      g_master_key.clear();
    }
    if (!g_master_key_token.empty()) {
      SecureZeroMemory(g_master_key_token.data(),
                       g_master_key_token.size() * sizeof(wchar_t));
      g_master_key_token.clear();
    }
  }
  // 同步销毁进程内 AES-GCM 静态密钥句柄与密钥缓存，并失效会话缓存，退出/跨进程切号不留旧状态。
  VaultCryptoClearKeyCache();
  InvalidateSessionCache();
}

bool VaultHttpHasMasterKey() {
  return VaultHttpGetMasterKey().size() == kVaultKeyLen;
}

namespace {
// 统一擦除内存主密钥、绑定 token 及进程级 AES-GCM 静态密钥句柄缓存。
void ClearInMemoryMasterKeyAndCryptoCache() {
  bool had_key = false;
  {
    std::lock_guard<std::mutex> lk(g_master_mutex);
    if (!g_master_key.empty()) {
      SecureZeroMemory(g_master_key.data(), g_master_key.size());
      g_master_key.clear();
      had_key = true;
    }
    if (!g_master_key_token.empty()) {
      SecureZeroMemory(g_master_key_token.data(),
                       g_master_key_token.size() * sizeof(wchar_t));
      g_master_key_token.clear();
      had_key = true;
    }
  }
  if (had_key) {
    VaultCryptoClearKeyCache();
  }
}
}  // namespace

std::vector<BYTE> VaultHttpGetMasterKey() {
  // 读会话快照后与内存绑定 token 比对：快照读完之后同账号 token 可能
  // 刚轮换（RebindMasterKeyToken 已把绑定改到新 token），拿过期快照
  // 直接销毁会误杀仍有效的主密钥。token 不一致时重读会话：读到的
  // token 变了就按新 token 再判一次；仍不一致才判定身份已换并清空。
  // DPAPI 恢复同样以「最新会话」为准：恢复期间会话若已换成另一账号，
  // 丢弃恢复结果重试，绝不把旧账号主密钥装进新账号内存态。
  Session s = LoadSession();
  if (s.token.empty()) {
    // 跨进程已登出：绝不早退漏清，立即擦除滞留内存主密钥与 AES-GCM 缓存。
    ClearInMemoryMasterKeyAndCryptoCache();
    return {};
  }
  for (int round = 0; round < 2; ++round) {
    bool stale = false;
    {
      std::lock_guard<std::mutex> lk(g_master_mutex);
      if (g_master_key.size() == kVaultKeyLen) {
        if (g_master_key_token == s.token) {
          return g_master_key;
        }
        stale = true;
      }
    }
    if (stale) {
      const Session fresh = LoadSession();
      if (fresh.token.empty()) {
        ClearInMemoryMasterKeyAndCryptoCache();
        return {};
      }
      if (fresh.token != s.token) {
        s = fresh;  // token 轮换/换号刚落地：按新快照再判一次
        continue;
      }
      bool cleared_mismatch = false;
      {
        std::lock_guard<std::mutex> lk(g_master_mutex);
        if (g_master_key.size() == kVaultKeyLen &&
            g_master_key_token == s.token) {
          return g_master_key;
        }
        if (!g_master_key.empty() && g_master_key_token != s.token) {
          SecureZeroMemory(g_master_key.data(), g_master_key.size());
          g_master_key.clear();
          if (!g_master_key_token.empty()) {
            SecureZeroMemory(g_master_key_token.data(),
                             g_master_key_token.size() * sizeof(wchar_t));
            g_master_key_token.clear();
          }
          cleared_mismatch = true;
        }
      }
      if (cleared_mismatch) {
        VaultCryptoClearKeyCache();
      }
    }
    // 内存无主密钥时，尝试从本机 DPAPI 加密会话自动恢复（同机重启免重复输密码）。
    if (s.master_key_dpapi.empty()) {
      return {};
    }
    std::vector<BYTE> restored;
    if (!UnprotectMasterKeyFromDisk(s.master_key_dpapi, &restored)) {
      return {};
    }
    // DPAPI blob 必须与当前 key_check 绑定才恢复（B-P1-5）：无
    // key_check 时无法证明 blob 属于当前密码/密钥世代，宁可要求
    // 重新解锁（解锁会上传 key_check 并重写 blob），绝不把旧主密钥
    // 与新 token 配对使用。
    if (s.key_check.empty() || !VaultVerifyKeyCheck(s.key_check, restored)) {
      SecureZeroMemory(restored.data(), restored.size());
      return {};
    }
    // 恢复期间会话可能已换号/换 token：以磁盘最新会话为准，
    // 不一致就丢弃本次恢复结果按新快照重来。
    const Session after = LoadSession();
    if (after.token.empty()) {
      SecureZeroMemory(restored.data(), restored.size());
      ClearInMemoryMasterKeyAndCryptoCache();
      return {};
    }
    if (after.token != s.token) {
      SecureZeroMemory(restored.data(), restored.size());
      s = after;
      continue;
    }
    bool replaced_old = false;
    {
      std::lock_guard<std::mutex> lk(g_master_mutex);
      if (g_master_key.size() == kVaultKeyLen) {
        if (g_master_key_token == s.token) {
          SecureZeroMemory(restored.data(), restored.size());
          return g_master_key;
        }
        // 恢复期间另一线程装入的密钥与当前会话不一致：先清零旧缓冲再替换。
        SecureZeroMemory(g_master_key.data(), g_master_key.size());
        replaced_old = true;
      }
      g_master_key = restored;
      if (!g_master_key_token.empty()) {
        SecureZeroMemory(g_master_key_token.data(),
                         g_master_key_token.size() * sizeof(wchar_t));
      }
      g_master_key_token = s.token;
    }
    if (replaced_old) {
      VaultCryptoClearKeyCache();
    }
    return restored;
  }
  return {};
}

namespace {

// 把客户端生成的 key_check 上传到服务端。
//
// key_check = 用主密钥加密固定串 "desktidy-vault" 的结果。
// 服务端只存不解析；客户端下次解锁时拿它验证密码是否正确。
// 失败不阻断解锁——key_check 只是便利性校验，缺了它下次会重新上传。
bool UploadKeyCheck(const std::wstring& check,
                    const VaultExpectedSession& expected,
                    bool* out_skipped = nullptr) {
  if (out_skipped) *out_skipped = false;
  if (check.empty()) return false;

  // key_check 由期望账号的主密钥生成：解锁期间换号时绝不上传到新账号。
  Session s;
  if (!AcquireAuthedSession(&expected, &s, nullptr)) return false;

  VaultClient client(s.api_base);
  client.SetToken(s.token);

  std::ostringstream body;
  body << "{\"key_check\":\"" << EscapeJson(NarrowUtf8(check)) << "\"}";
  const std::string payload = body.str();

  HttpResponse resp;
  const bool ok =
      RequestRetry(&client, L"POST", L"auth/key-check", &payload, true, &resp) &&
      JsonOkTrue(resp.body);

  if (ok && out_skipped) {
    bool skipped = false;
    if (FindBoolField(resp.body, "skipped", &skipped) && skipped) {
      *out_skipped = true;
    }
  }
  if (!ok) {
    LogLine(L"%s", L"key_check 上传失败（不影响本次解锁）");
  }
  return ok;
}

}  // namespace

bool VaultHttpUnlock(const std::wstring& password) {
  if (password.empty()) {
    return false;
  }
  // 派生参数/主密钥/key_check 都属于捕获时的账号；后续 key-check
  // 上传与本地回写都按这份期望绑定，解锁期间换号不串写新账号。
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();

  // 派生参数来自会话文件（登录时从服务端响应写入）。
  // 跨设备登录同一账号会拿到相同的 salt/iterations/algo，从而派生出相同密钥。
  std::wstring salt_b64, key_check, algo;
  int iterations = 0;
  if (!VaultHttpGetKdfParams(&salt_b64, &iterations, &key_check, &algo)) {
    return false;
  }

  const std::vector<BYTE> salt = VaultDecodeSalt(NarrowUtf8(salt_b64));
  if (salt.empty()) {
    return false;
  }

  std::vector<BYTE> key;
  if (!VaultDeriveKeyForAlgo(password, salt, iterations, algo, &key)) {
    return false;
  }
  if (key.size() != kVaultKeyLen) {
    return false;
  }

  // 有 key_check 就校验，防止密码错误时把错误密钥写进内存
  if (!key_check.empty() && !VaultVerifyKeyCheck(key_check, key)) {
    SecureZeroMemory(key.data(), key.size());
    return false;
  }

  // Argon2id 派生耗时较长：落盘前复核会话仍属于 expected，绝不把旧账号主密钥写进新账号
  Session authed;
  if (!AcquireAuthedSession(&expected, &authed, nullptr)) {
    SecureZeroMemory(key.data(), key.size());
    return false;
  }

  // 首次解锁（或老账号刚补生成 KDF 参数）时还没有 key_check。
  // 此时用刚派生出的密钥生成一个上传；若服务端返回 skipped=true 说明云端已有真实
  // key_check，说明本次密码可能与云端不一致，拒绝写回并中止解锁。
  bool have_bound_key_check = !key_check.empty();
  if (key_check.empty()) {
    const std::wstring check = VaultMakeKeyCheck(key);
    if (!check.empty()) {
      bool skipped = false;
      const bool uploaded = UploadKeyCheck(check, expected, &skipped);
      if (skipped) {
        SecureZeroMemory(key.data(), key.size());
        return false;
      }
      // 仅在服务端明确接受 key_check 后才本地落盘并绑定 master_key_dpapi：
      // 弱网/断网上传失败时不写死未经云端核验的 key_check，本次仅内存解锁，
      // 下次解锁再重新安全核验并上传。
      if (uploaded) {
        Session s2;
        if (AcquireAuthedSession(&expected, &s2, nullptr)) {
          s2.key_check = check;
          have_bound_key_check = SaveSessionIfSameLogin(s2);
        }
      }
    }
  }

  // UploadKeyCheck 同步网络返回后再次核对会话未切换，绝不把旧账号主密钥写入新账号
  Session final_authed;
  if (!AcquireAuthedSession(&expected, &final_authed, nullptr)) {
    SecureZeroMemory(key.data(), key.size());
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(g_master_mutex);
    if (!g_master_key.empty()) {
      SecureZeroMemory(g_master_key.data(), g_master_key.size());
    }
    if (!g_master_key_token.empty()) {
      SecureZeroMemory(g_master_key_token.data(),
                       g_master_key_token.size() * sizeof(wchar_t));
    }
    g_master_key = key;
    g_master_key_token = final_authed.token;
  }
  const std::string protected_mk =
      have_bound_key_check ? ProtectMasterKeyForDisk(key) : std::string();
  if (!protected_mk.empty() && final_authed.master_key_dpapi != protected_mk) {
    final_authed.master_key_dpapi = protected_mk;
    SaveSessionIfSameLogin(final_authed);
  }
  SecureZeroMemory(key.data(), key.size());
  return true;
}

bool VaultHttpGetKdfParams(std::wstring* salt_b64, int* iterations,
                           std::wstring* key_check, std::wstring* algo) {
  const Session s = LoadSession();
  if (!s.kdf_salt.empty() && s.kdf_iterations > 0) {
    if (salt_b64) {
      *salt_b64 = s.kdf_salt;
    }
    if (iterations) {
      *iterations = s.kdf_iterations;
    }
    if (key_check) {
      *key_check = s.key_check;
    }
    if (algo) {
      *algo = s.kdf_algo;
    }
    return true;
  }
  return false;
}

namespace {

VaultHttpNote ParseNoteObj(const std::string& obj) {
  VaultHttpNote n;
  FindIntField(obj, "id", &n.id);
  FindIntField(obj, "enc_ver", &n.enc_ver);
  std::string title, body, updated, created;
  if (FindStringField(obj, "title", &title)) {
    n.title = WidenUtf8(title);
  }
  if (FindStringField(obj, "body", &body)) {
    n.body = WidenUtf8(body);
  }
  if (FindStringField(obj, "updated_at", &updated)) {
    n.updated_at = WidenUtf8(updated);
  }
  std::string client_uid;
  if (FindStringField(obj, "client_uid", &client_uid)) {
    n.client_uid = WidenUtf8(client_uid);
  }
  if (FindStringField(obj, "created_at", &created)) {
    n.created_at = WidenUtf8(created);
  }
  return n;
}

std::vector<VaultHttpNote> ParseNoteItems(const std::string& json) {
  std::vector<VaultHttpNote> out;
  const size_t items = json.find("\"items\"");
  if (items == std::string::npos) {
    return out;
  }
  size_t pos = json.find('[', items);
  if (pos == std::string::npos) {
    return out;
  }
  ++pos;
  while (pos < json.size()) {
    while (pos < json.size() && json[pos] != '{' && json[pos] != ']') {
      ++pos;
    }
    if (pos >= json.size() || json[pos] == ']') {
      break;
    }
    // Quote-aware brace-balanced object scan.
    int depth = 0;
    bool in_str = false;
    size_t start = pos;
    for (; pos < json.size(); ++pos) {
      const char c = json[pos];
      if (in_str) {
        if (c == '\\' && pos + 1 < json.size()) {
          ++pos;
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
        --depth;
        if (depth == 0) {
          out.push_back(ParseNoteObj(json.substr(start, pos - start + 1)));
          ++pos;
          break;
        }
      }
    }
  }
  return out;
}

std::string MakeNoteBody(const std::wstring& title, const std::wstring& body,
                         const std::wstring& client_uid = {}) {
  std::ostringstream ss;
  ss << "{\"title\":\"" << EscapeJson(NarrowUtf8(title)) << "\","
     << "\"body\":\"" << EscapeJson(NarrowUtf8(body)) << "\",";
  if (!client_uid.empty()) {
    ss << "\"client_uid\":\"" << EscapeJson(NarrowUtf8(client_uid)) << "\",";
  }
  ss << "\"enc_ver\":0}";
  return ss.str();
}

}  // namespace

bool VaultHttpListNotes(std::vector<VaultHttpNote>* out,
                        const VaultExpectedSession& expected,
                        VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (!out) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  out->clear();
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  HttpResponse resp;
  if (!RequestRetry(&client, L"GET", L"notes", nullptr, true, &resp) ||
      !JsonOkTrue(resp.body)) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  *out = ParseNoteItems(resp.body);
  return true;
}

bool VaultHttpListNotes(std::vector<VaultHttpNote>* out) {
  VaultExpectedSession unbound;
  return VaultHttpListNotes(out, unbound, nullptr);
}

bool VaultHttpGetNote(int id, VaultHttpNote* out,
                      const VaultExpectedSession& expected,
                      VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (id <= 0 || !out) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  HttpResponse resp;
  const std::wstring path = L"notes/" + std::to_wstring(id);
  if (!RequestRetry(&client, L"GET", path, nullptr, true, &resp) ||
      !JsonOkTrue(resp.body)) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  *out = ParseNoteObj(resp.body);
  if (out->id <= 0 && err) *err = VaultRequestError::Failed;
  return out->id > 0;
}

bool VaultHttpGetNote(int id, VaultHttpNote* out) {
  VaultExpectedSession unbound;
  return VaultHttpGetNote(id, out, unbound, nullptr);
}

bool VaultHttpCreateNote(const std::wstring& title, const std::wstring& body,
                         VaultHttpNote* created,
                         const VaultExpectedSession& expected,
                         VaultRequestError* err,
                         const std::wstring& client_uid) {
  if (err) *err = VaultRequestError::None;
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  const std::string payload = MakeNoteBody(title, body, client_uid);
  HttpResponse resp;
  if (!RequestRetry(&client, L"POST", L"notes", &payload, true, &resp) ||
      !JsonOkTrue(resp.body)) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  if (created) {
    *created = ParseNoteObj(resp.body);
  }
  return true;
}

bool VaultHttpCreateNote(const std::wstring& title, const std::wstring& body,
                         VaultHttpNote* created,
                         const std::wstring& client_uid) {
  VaultExpectedSession unbound;
  return VaultHttpCreateNote(title, body, created, unbound, nullptr,
                             client_uid);
}

bool VaultHttpUpdateNote(int id, const std::wstring& title,
                         const std::wstring& body, VaultHttpNote* updated,
                         const VaultExpectedSession& expected,
                         VaultRequestError* err, int* out_status,
                         const std::wstring& client_uid) {
  if (err) *err = VaultRequestError::None;
  if (out_status) {
    *out_status = 0;
  }
  if (id <= 0) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  const std::string payload = MakeNoteBody(title, body, client_uid);
  HttpResponse resp;
  const std::wstring path = L"notes/" + std::to_wstring(id);
  const bool transport_ok =
      RequestRetry(&client, L"PUT", path, &payload, true, &resp);
  if (out_status) {
    *out_status = static_cast<int>(resp.status);
  }
  if (!transport_ok || !JsonOkTrue(resp.body)) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  if (updated) {
    *updated = ParseNoteObj(resp.body);
  }
  return true;
}

bool VaultHttpUpdateNote(int id, const std::wstring& title,
                         const std::wstring& body, VaultHttpNote* updated,
                         int* out_status, const std::wstring& client_uid) {
  VaultExpectedSession unbound;
  return VaultHttpUpdateNote(id, title, body, updated, unbound, nullptr,
                             out_status, client_uid);
}

bool VaultHttpDeleteNote(int id, const VaultExpectedSession& expected,
                         VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (id <= 0) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  HttpResponse resp;
  const std::wstring path = L"notes/" + std::to_wstring(id);
  if (!RequestRetry(&client, L"DELETE", path, nullptr, true, &resp) ||
      !JsonOkTrue(resp.body)) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  return true;
}

bool VaultHttpDeleteNote(int id) {
  VaultExpectedSession unbound;
  return VaultHttpDeleteNote(id, unbound, nullptr);
}

bool VaultHttpPutNoteAsset(int note_id, const std::wstring& name,
                           const std::wstring& mime,
                           const std::string& data_b64,
                           const VaultExpectedSession& expected,
                           VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (note_id <= 0 || name.empty() || data_b64.empty()) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  HttpResponse resp;
  const std::wstring path =
      L"notes/" + std::to_wstring(note_id) + L"/assets/" + UrlEncodePath(name);
  const std::string payload = "{\"data\":\"" + data_b64 + "\",\"mime\":\"" +
                              EscapeJson(NarrowUtf8(mime)) + "\"}";
  const bool ok = client.Request(L"PUT", path, &payload, true, &resp) &&
                  JsonOkTrue(resp.body);
  if (!ok && err) *err = VaultRequestError::Failed;
  return ok;
}

bool VaultHttpPutNoteAsset(int note_id, const std::wstring& name,
                           const std::wstring& mime,
                           const std::string& data_b64) {
  VaultExpectedSession unbound;
  return VaultHttpPutNoteAsset(note_id, name, mime, data_b64, unbound,
                               nullptr);
}

bool VaultHttpGetNoteAsset(int note_id, const std::wstring& name,
                           std::vector<BYTE>* out_bytes,
                           const VaultExpectedSession& expected,
                           VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (note_id <= 0 || name.empty() || !out_bytes) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);
  HttpResponse resp;
  const std::wstring path =
      L"notes/" + std::to_wstring(note_id) + L"/assets/" + UrlEncodePath(name);
  // The asset endpoint answers with image bytes, not JSON; only trust a 200
  // and reject HTML challenge/error pages so broken HTML is never persisted.
  if (!client.RequestRaw(L"GET", path, nullptr, true, &resp) ||
      resp.status != 200 || resp.body.empty()) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  {
    size_t p = 0;
    while (p < resp.body.size() &&
           (resp.body[p] == ' ' || resp.body[p] == '\t' ||
            resp.body[p] == '\r' || resp.body[p] == '\n')) {
      ++p;
    }
    if (p + 5 < resp.body.size()) {
      std::string head = resp.body.substr(p, 16);
      for (auto& ch : head) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
      }
      if (head.rfind("<!doctype", 0) == 0 || head.rfind("<html", 0) == 0 ||
          head.rfind("<script", 0) == 0) {
        if (err) *err = VaultRequestError::Failed;
        return false;
      }
    }
  }
  out_bytes->resize(resp.body.size());
  memcpy(out_bytes->data(), resp.body.data(), resp.body.size());
  return true;
}

bool VaultHttpGetNoteAsset(int note_id, const std::wstring& name,
                           std::vector<BYTE>* out_bytes) {
  VaultExpectedSession unbound;
  return VaultHttpGetNoteAsset(note_id, name, out_bytes, unbound, nullptr);
}

// ============================================================================
// TOTP 验证器同步桥接
//
// vault_totp_http.cpp 需要复用本文件的会话加载与 HTTP 客户端，但那些符号
// （Session / VaultClient / RequestRetry / LoadSession）都是本编译单元私有的。
// 与其把内部结构暴露到公共头文件，不如在这里提供三个薄封装，把 HTTP 细节
// 留在 vault_http.cpp 内，TOTP 模块只关心 JSON 编解码。
// ============================================================================

bool VaultHttpTotpBridgeList(std::string* body_out,
                             const VaultExpectedSession& expected,
                             VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (!body_out) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) return false;
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  HttpResponse resp;
  if (!RequestRetry(&client, L"GET", L"totp", nullptr, true, &resp) ||
      !JsonOkTrue(resp.body)) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  *body_out = resp.body;
  return true;
}

bool VaultHttpTotpBridgeCreate(const std::string& body,
                               const VaultExpectedSession& expected,
                               VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) return false;
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  HttpResponse resp;
  const bool ok = RequestRetry(&client, L"POST", L"totp", &body, true,
                               &resp) &&
                  JsonOkTrue(resp.body);
  if (!ok && err) *err = VaultRequestError::Failed;
  return ok;
}

bool VaultHttpTotpBridgeDelete(int id, const VaultExpectedSession& expected,
                               VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (id <= 0) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!AcquireAuthedSession(&expected, &s, err)) return false;
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  const std::wstring path = L"totp/" + std::to_wstring(id);
  HttpResponse resp;
  const bool ok = RequestRetry(&client, L"DELETE", path, nullptr, true,
                               &resp) &&
                  JsonOkTrue(resp.body);
  if (!ok && err) *err = VaultRequestError::Failed;
  return ok;
}

// ============================================================================
// 管理员账号管理
//
// 这些接口只在 is_admin=1 的账号下可用，服务端会二次校验。
// 客户端不做权限判断——即使 UI 隐藏了入口，也不应该由前端决定权限。
// ============================================================================

namespace {

// 从响应体里提取 error / message 文本，供调用方展示。
std::wstring ExtractError(const std::string& body, const wchar_t* fallback) {
  std::string err;
  if (FindStringField(body, "error", &err) && !err.empty()) {
    return WidenUtf8(err);
  }
  if (FindStringField(body, "message", &err) && !err.empty()) {
    return WidenUtf8(err);
  }
  return fallback;
}

// 按期望会话读取已登录快照（校验与 token 同一临界区，见
// AcquireAuthedSession）。失败时 *error 写明未登录/会话已变化。
bool LoadAdminSession(Session* s, const VaultExpectedSession& expected,
                      std::wstring* error, VaultRequestError* err) {
  if (AcquireAuthedSession(&expected, s, err)) return true;
  if (error) {
    *error = (err && *err == VaultRequestError::SessionMismatch)
                 ? L"会话已变化，已取消操作，请重新确认"
                 : L"未登录";
  }
  return false;
}

// 在 vault_http.cpp 内部解析 {"items":[{...},...]}。
// 参数是 UTF-8 std::string（HTTP 响应体），与 totp_add_dialog.cpp 里
// 那个处理 wstring 的同名函数不是一回事。
std::vector<std::string> ParseJsonItems(const std::string& json) {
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

bool VaultHttpAdminListUsers(std::vector<VaultAdminUser>* out,
                             std::wstring* error,
                             const VaultExpectedSession& expected,
                             VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (!out) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  out->clear();

  Session s;
  if (!LoadAdminSession(&s, expected, error, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  HttpResponse resp;
  if (!RequestRetry(&client, L"GET", L"admin/users", nullptr, true, &resp)) {
    if (error) *error = L"无法连接服务器";
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  if (!JsonOkTrue(resp.body)) {
    if (error) *error = ExtractError(resp.body, L"获取账号列表失败");
    if (err) *err = VaultRequestError::Failed;
    return false;
  }

  // 逐个解析 items 数组里的对象。
  for (const auto& obj : ParseJsonItems(resp.body)) {
    VaultAdminUser u;
    FindIntField(obj, "id", &u.id);
    std::string login, name, created;
    if (FindStringField(obj, "login", &login)) u.login = WidenUtf8(login);
    if (FindStringField(obj, "display_name", &name)) u.display_name = WidenUtf8(name);
    if (FindStringField(obj, "created_at", &created)) u.created_at = WidenUtf8(created);
    bool admin = false;
    if (FindBoolField(obj, "is_admin", &admin)) u.is_admin = admin;
    bool kc = false;
    if (FindBoolField(obj, "has_key_check", &kc)) u.has_key_check = kc;
    out->push_back(std::move(u));
  }
  return true;
}

bool VaultHttpAdminCreateUser(const std::wstring& login,
                              const std::wstring& password,
                              const std::wstring& display_name, bool is_admin,
                              std::wstring* error,
                              const VaultExpectedSession& expected,
                              VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  Session s;
  if (!LoadAdminSession(&s, expected, error, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  std::string pw_u8 = NarrowUtf8(password);
  std::string pw_esc = EscapeJson(pw_u8);
  std::string payload = "{\"login\":\"" + EscapeJson(NarrowUtf8(login)) +
                        "\",\"password\":\"" + pw_esc +
                        "\",\"displayName\":\"" +
                        EscapeJson(NarrowUtf8(display_name)) +
                        "\",\"is_admin\":" + (is_admin ? "true" : "false") +
                        "}";
  if (!pw_u8.empty()) SecureZeroMemory(pw_u8.data(), pw_u8.size());
  if (!pw_esc.empty()) SecureZeroMemory(pw_esc.data(), pw_esc.size());

  HttpResponse resp;
  const bool req_ok =
      RequestRetry(&client, L"POST", L"admin/users", &payload, true, &resp);
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());

  if (!req_ok) {
    if (error) *error = L"无法连接服务器";
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  if (!JsonOkTrue(resp.body)) {
    if (error) *error = ExtractError(resp.body, L"创建失败");
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  return true;
}

bool VaultHttpAdminResetPassword(int user_id, const std::wstring& password,
                                 std::wstring* error,
                                 const VaultExpectedSession& expected,
                                 VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (user_id <= 0) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!LoadAdminSession(&s, expected, error, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  std::string pw_u8 = NarrowUtf8(password);
  std::string pw_esc = EscapeJson(pw_u8);
  std::string payload = "{\"password\":\"" + pw_esc + "\"}";
  if (!pw_u8.empty()) SecureZeroMemory(pw_u8.data(), pw_u8.size());
  if (!pw_esc.empty()) SecureZeroMemory(pw_esc.data(), pw_esc.size());

  const std::wstring path = L"admin/users/" + std::to_wstring(user_id);
  HttpResponse resp;
  const bool req_ok = RequestRetry(&client, L"PUT", path, &payload, true, &resp);
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());

  if (!req_ok) {
    if (error) *error = L"无法连接服务器";
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  if (!JsonOkTrue(resp.body)) {
    if (error) *error = ExtractError(resp.body, L"重置密码失败");
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  return true;
}

bool VaultHttpAdminDeleteUser(int user_id, std::wstring* error,
                              const VaultExpectedSession& expected,
                              VaultRequestError* err) {
  if (err) *err = VaultRequestError::None;
  if (user_id <= 0) {
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  Session s;
  if (!LoadAdminSession(&s, expected, error, err)) {
    return false;
  }
  VaultClient client(s.api_base);
  client.SetToken(s.token);

  const std::wstring path = L"admin/users/" + std::to_wstring(user_id);
  HttpResponse resp;
  if (!RequestRetry(&client, L"DELETE", path, nullptr, true, &resp)) {
    if (error) *error = L"无法连接服务器";
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  if (!JsonOkTrue(resp.body)) {
    if (error) *error = ExtractError(resp.body, L"删除失败");
    if (err) *err = VaultRequestError::Failed;
    return false;
  }
  return true;
}

// 未绑定版管理员接口（兼容旧调用方；新链路应传 expected）。
bool VaultHttpAdminListUsers(std::vector<VaultAdminUser>* out,
                             std::wstring* error) {
  VaultExpectedSession unbound;
  return VaultHttpAdminListUsers(out, error, unbound, nullptr);
}

bool VaultHttpAdminCreateUser(const std::wstring& login,
                              const std::wstring& password,
                              const std::wstring& display_name, bool is_admin,
                              std::wstring* error) {
  VaultExpectedSession unbound;
  return VaultHttpAdminCreateUser(login, password, display_name, is_admin,
                                  error, unbound, nullptr);
}

bool VaultHttpAdminResetPassword(int user_id, const std::wstring& password,
                                 std::wstring* error) {
  VaultExpectedSession unbound;
  return VaultHttpAdminResetPassword(user_id, password, error, unbound,
                                     nullptr);
}

bool VaultHttpAdminDeleteUser(int user_id, std::wstring* error) {
  VaultExpectedSession unbound;
  return VaultHttpAdminDeleteUser(user_id, error, unbound, nullptr);
}

namespace {

std::wstring WebOriginFromApiBase(const std::wstring& api_base) {
  std::wstring base = NormalizeBase(api_base);
  // 去掉末尾的 "api/" 得到前端站点根地址
  if (base.size() >= 4) {
    const std::wstring tail = base.substr(base.size() - 4);
    if (_wcsicmp(tail.c_str(), L"api/") == 0) {
      base.resize(base.size() - 4);
    }
  }
  if (base.empty()) {
    return L"https://chromhome.kdns.fr/";
  }
  if (base.back() != L'/') base.push_back(L'/');
  return base;
}

std::string RandomHex16() {
  BYTE buf[16]{};
  if (BCryptGenRandom(nullptr, buf, sizeof(buf),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return {};
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (BYTE b : buf) {
    out.push_back(kHex[(b >> 4) & 0xF]);
    out.push_back(kHex[b & 0xF]);
  }
  return out;
}

std::string UrlDecodeParam(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      int hi = hex(in[i + 1]);
      int lo = hex(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    } else if (in[i] == '+') {
      out.push_back(' ');
      continue;
    }
    out.push_back(in[i]);
  }
  return out;
}

std::string QueryParam(const std::string& qs, const std::string& key) {
  const std::string prefix = key + "=";
  size_t pos = 0;
  while (pos < qs.size()) {
    size_t amp = qs.find('&', pos);
    if (amp == std::string::npos) amp = qs.size();
    if (amp - pos >= prefix.size() &&
        qs.compare(pos, prefix.size(), prefix) == 0) {
      return UrlDecodeParam(qs.substr(pos + prefix.size(), amp - pos - prefix.size()));
    }
    pos = amp + 1;
  }
  return {};
}

}  // namespace

namespace {
// 浏览器授权等待的取消标志与当前授权页 URL（供等待态取消/重开按钮）。
// 同一进程同时只会有一个登录框在等待，单槽足够；URL 仅含回环端口与
// 一次性 state，不含凭据。
std::atomic<bool> g_handoff_cancel{false};
std::mutex g_handoff_url_mutex;
std::wstring g_handoff_auth_url;
}  // namespace

void VaultHttpCancelBrowserHandoff() { g_handoff_cancel.store(true); }

bool VaultHttpReopenBrowserHandoff() {
  std::wstring url;
  {
    std::lock_guard<std::mutex> lock(g_handoff_url_mutex);
    url = g_handoff_auth_url;
  }
  UrlParts parts;
  if (url.empty() || !CrackUrl(url, &parts) || !IsAllowedApiUrl(parts)) {
    return false;
  }
  HINSTANCE open_res =
      ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  return reinterpret_cast<INT_PTR>(open_res) > 32;
}

bool VaultHttpBrowserHandoffLogin(std::wstring* error_msg) {
  g_handoff_cancel.store(false);
  struct HandoffUrlGuard {
    ~HandoffUrlGuard() {
      std::lock_guard<std::mutex> lock(g_handoff_url_mutex);
      g_handoff_auth_url.clear();
    }
  } handoff_url_guard;
  auto set_err = [&](const std::wstring& m) {
    if (error_msg) *error_msg = m;
  };
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    set_err(L"无法初始化本地网络组件");
    return false;
  }
  struct WsaGuard {
    ~WsaGuard() { WSACleanup(); }
  } wsa_guard;

  SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listen_sock == INVALID_SOCKET) {
    set_err(L"无法创建本地回环监听");
    return false;
  }
  struct SockGuard {
    SOCKET s;
    ~SockGuard() {
      if (s != INVALID_SOCKET) closesocket(s);
    }
  } listen_guard{listen_sock};

  const int exclusive = 1;
  setsockopt(listen_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
             reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;  // 系统分配随机空闲端口
  if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(listen_sock, 4) != 0) {
    set_err(L"无法绑定本地授权回调端口");
    return false;
  }
  int addr_len = sizeof(addr);
  if (getsockname(listen_sock, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
    set_err(L"无法获取回调端口");
    return false;
  }
  const int port = ntohs(addr.sin_port);
  const std::string state = RandomHex16();
  if (state.empty()) {
    set_err(L"随机数生成失败");
    return false;
  }

  Session s = LoadSession();
  const std::wstring safe_base =
      IsValidApiBaseUrl(s.api_base) ? s.api_base : std::wstring(kDefaultBase);
  const std::wstring web_origin = WebOriginFromApiBase(safe_base);
  const std::wstring auth_url = web_origin + L"?desktop_auth_port=" +
                                std::to_wstring(port) + L"&state=" +
                                WidenUtf8(state);
  UrlParts auth_parts;
  bool open_ok = false;
  if (CrackUrl(auth_url, &auth_parts) && IsAllowedApiUrl(auth_parts)) {
    {
      std::lock_guard<std::mutex> lock(g_handoff_url_mutex);
      g_handoff_auth_url = auth_url;
    }
    HINSTANCE open_res =
        ShellExecuteW(nullptr, L"open", auth_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    open_ok = reinterpret_cast<INT_PTR>(open_res) > 32;
  }
  if (!open_ok) {
    set_err(L"无法打开系统浏览器");
    return false;
  }

  // 等待浏览器回跳（最长 90 秒），跳过浏览器发出的 favicon 等无关请求
  std::string code;
  const ULONGLONG deadline = GetTickCount64() + 90000ULL;
  while (GetTickCount64() < deadline) {
    if (g_handoff_cancel.load()) {
      set_err(L"已取消浏览器授权");  // i18n-exempt: engine status, dialog suppresses on user cancel
      return false;
    }
    const ULONGLONG left_ms = deadline - GetTickCount64();
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(listen_sock, &rfds);
    timeval tv{};
    tv.tv_sec = static_cast<long>((std::min)(left_ms / 1000ULL, 1ULL));
    tv.tv_usec = static_cast<long>((left_ms % 1000ULL) * 1000ULL);
    int ready = select(0, &rfds, nullptr, nullptr, &tv);
    if (ready <= 0) continue;

    SOCKET cli = accept(listen_sock, nullptr, nullptr);
    if (cli == INVALID_SOCKET) continue;
    SockGuard cli_guard{cli};

    DWORD rcv_timeout = 3000;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&rcv_timeout), sizeof(rcv_timeout));
    std::string req;
    req.reserve(2048);
    char buf[2048]{};
    while (req.size() < 8192 && req.find("\r\n\r\n") == std::string::npos) {
      const int n = recv(cli, buf, sizeof(buf), 0);
      if (n <= 0) break;
      req.append(buf, static_cast<size_t>(n));
    }
    if (req.empty()) continue;

    size_t sp1 = req.find(' ');
    size_t sp2 = (sp1 != std::string::npos) ? req.find(' ', sp1 + 1) : std::string::npos;
    std::string method = (sp1 != std::string::npos) ? req.substr(0, sp1) : std::string();
    std::string target =
        (sp1 != std::string::npos && sp2 != std::string::npos)
            ? req.substr(sp1 + 1, sp2 - sp1 - 1)
            : std::string();

    // 校验 HTTP 方法为 GET 且 Host 头严格指向当前回环监听端口。
    bool host_ok = false;
    const std::string expect_h1 = "127.0.0.1:" + std::to_string(port);
    const std::string expect_h2 = "localhost:" + std::to_string(port);
    size_t line_pos = req.find("\r\n");
    while (line_pos != std::string::npos) {
      line_pos += 2;
      size_t line_end = req.find("\r\n", line_pos);
      if (line_end == std::string::npos || line_end == line_pos) break;
      std::string hdr = req.substr(line_pos, line_end - line_pos);
      if (hdr.size() >= 5 && _strnicmp(hdr.c_str(), "Host:", 5) == 0) {
        size_t vs = 5;
        while (vs < hdr.size() && (hdr[vs] == ' ' || hdr[vs] == '\t')) ++vs;
        size_t ve = hdr.size();
        while (ve > vs && (hdr[ve - 1] == ' ' || hdr[ve - 1] == '\t')) --ve;
        const std::string hv = hdr.substr(vs, ve - vs);
        host_ok = (_stricmp(hv.c_str(), expect_h1.c_str()) == 0 ||
                   _stricmp(hv.c_str(), expect_h2.c_str()) == 0);
        break;
      }
      line_pos = line_end;
    }

    if (method != "GET" || !host_ok || target.rfind("/callback?", 0) != 0) {
      const char* not_found =
          "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      send(cli, not_found, static_cast<int>(std::strlen(not_found)), 0);
      continue;
    }

    const std::string qs = target.substr(10);
    const std::string got_state = QueryParam(qs, "state");
    const std::string got_code = QueryParam(qs, "code");
    const bool valid = (!got_code.empty() && got_state == state);
    const char* html_ok =
        "<!doctype html><meta charset=\"utf-8\"><title>授权成功</title>"
        "<body style=\"font-family:system-ui,sans-serif;background:#0b1120;color:#e2e8f0;"
        "display:flex;align-items:center;justify-content:center;height:100vh;margin:0;\">"
        "<div style=\"text-align:center;padding:28px 36px;border-radius:14px;"
        "background:#1e293b;border:1px solid rgba(56,189,248,.35);\">"
        "<h2 style=\"margin:0 0 8px;color:#38bdf8;\">桌面端授权成功</h2>"
        "<p style=\"margin:0;color:#94a3b8;font-size:14px;\">DeskTidy、DeskNote 与 DeskTerm 已自动登录，可以关闭此页面。</p>"  // i18n-exempt: browser callback page, same class as baseline literals here
        "</div></body>";
    const char* html_bad =
        "<!doctype html><meta charset=\"utf-8\"><title>授权失败</title>"
        "<body style=\"font-family:system-ui,sans-serif;background:#0b1120;color:#f87171;"
        "display:flex;align-items:center;justify-content:center;height:100vh;margin:0;\">"
        "<p>授权校验失败，请回到软件重新发起。</p></body>";
    const char* body = valid ? html_ok : html_bad;
    std::ostringstream resp;
    resp << "HTTP/1.1 " << (valid ? "200 OK" : "400 Bad Request")
         << "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
         << std::strlen(body) << "\r\nConnection: close\r\n\r\n"
         << body;
    const std::string resp_s = resp.str();
    send(cli, resp_s.c_str(), static_cast<int>(resp_s.size()), 0);
    if (valid) {
      code = got_code;
      break;
    }
  }

  if (code.empty()) {
    set_err(L"浏览器授权超时或已取消");
    return false;
  }

  VaultClient client(s.api_base);
  std::string payload = "{\"code\":\"" + EscapeJson(code) + "\"}";
  HttpResponse resp;
  const bool req_ok =
      client.Request(L"POST", L"auth/handoff/exchange", &payload, false, &resp);
  SecureZeroMemory(payload.data(), payload.size());
  if (!req_ok) {
    set_err(L"无法连接同步服务器");
    return false;
  }
  std::string token;
  if (!JsonOkTrue(resp.body) || !FindStringField(resp.body, "token", &token) ||
      token.empty()) {
    set_err(ExtractError(resp.body, L"授权码兑换失败，请重试"));
    return false;
  }
  std::string login_u8;
  FindStringField(resp.body, "login", &login_u8);
  LoginSessionFields f;
  f.login = WidenUtf8(login_u8);
  f.token = WidenUtf8(token);
  FindStringField(resp.body, "tokenExpiresAt", &f.token_expires_at);
  FindStringField(resp.body, "refreshAfter", &f.token_refresh_after);
  std::string salt, check, algo;
  int iters = 0;
  if (FindStringField(resp.body, "kdf_salt", &salt)) {
    f.has_kdf_salt = true;
    f.kdf_salt = WidenUtf8(salt);
  }
  if (FindIntField(resp.body, "kdf_iterations", &iters)) {
    f.has_kdf_iterations = true;
    f.kdf_iterations = iters;
  }
  if (FindStringField(resp.body, "kdf_algo", &algo)) {
    f.has_kdf_algo = true;
    f.kdf_algo = WidenUtf8(algo);
  }
  if (FindStringField(resp.body, "key_check", &check)) {
    f.has_key_check = true;
    f.key_check = WidenUtf8(check);
  }
  bool is_admin = false;
  if (FindBoolField(resp.body, "is_admin", &is_admin)) {
    f.has_is_admin = true;
    f.is_admin = is_admin;
  }
  // 等待授权最长 90 秒：合并保存防过期快照覆写兄弟进程新会话
  // （B-P1-4）；主密钥 DPAPI 仅 key_check 绑定一致时保留（B-P1-5）。
  bool account_switched = false;
  const LoginSaveResult save_result =
      SaveLoginSessionMerged(s, f, &account_switched);
  if (save_result == LoginSaveResult::Superseded) {
    set_err(L"登录状态已在其他窗口变化，已保留当前账号，请重试");  // i18n-exempt: engine status, same class as handoff errors above
    return false;
  }
  if (save_result != LoginSaveResult::Saved) {
    set_err(L"保存本地加密会话失败");
    return false;
  }
  VaultHttpClearMasterKey();
  if (account_switched) {
    ClearOnlineNoteLocalFiles();  // 换号：清旧账号在线笔记残留（同 LoginEx）
  }
  return true;
}
