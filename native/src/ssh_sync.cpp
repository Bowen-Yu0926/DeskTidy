// deskTerm 私钥端到端加密同步：平台层实现。
// - crypto：Windows BCrypt AES-256-GCM/PBKDF2，Linux OpenSSL（测试真跑）；
//   Argon2id 两边都复用仓库内 third_party/argon2（与 vault 同参数口径）。
// - 传输：WinHTTP，base URL 可配置，Bearer token 由 UI 回调提供
//   （复用 star-nav 登录态，本模块不持久化 token）；服务端接口按
//   SYNC_PROTOCOL.md 假设实现，暂缓上线。
// - 私钥落盘：NativeDataDir\ssh_keys\，AtomicWriteUtf8File
//   restrict_owner=true（DACL 仅当前用户）。
// - 日志只记状态/错误枚举，绝不记口令、密文、私钥内容。
#include "ssh_sync.h"

#include "argon2.h"

#include <atomic>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include "log.h"
#include "paths_util.h"
#include "ssh_store.h"
#include "update_release_guard.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <map>
#include <vector>
#else
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

namespace sshsync {
namespace {

#ifdef _WIN32

struct BcryptAuthInfo {
  ULONG cbSize;
  ULONG dwInfoVersion;
  PUCHAR pbNonce;
  ULONG cbNonce;
  PUCHAR pbAuthData;
  ULONG cbAuthData;
  PUCHAR pbTag;
  ULONG cbTag;
  PUCHAR pbMacContext;
  ULONG cbMacContext;
  ULONG cbAAD;
  ULONGLONG cbData;
  ULONG dwFlags;
};

class PlatformCrypto : public ICrypto {
 public:
  bool RandomBytes(size_t n, std::vector<uint8_t>* out) override {
    out->assign(n, 0);
    return BCryptGenRandom(nullptr, out->data(), static_cast<ULONG>(n),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
  }

  bool DeriveKey(const std::string& passphrase,
                 const std::vector<uint8_t>& salt, const KdfParams& kdf,
                 std::vector<uint8_t>* key_out) override {
    if (ValidateKdfParams(kdf) != SyncError::Ok || salt.empty()) return false;
    key_out->assign(kKeyBytes, 0);
    if (kdf.algo == "argon2id") {
      const int rc = argon2id_hash_raw(
          static_cast<uint32_t>(kdf.time_cost),
          static_cast<uint32_t>(kdf.memory_kib),
          static_cast<uint32_t>(kdf.parallelism), passphrase.data(),
          passphrase.size(), salt.data(), salt.size(), key_out->data(),
          kKeyBytes);
      if (rc != ARGON2_OK) SecureWipe(key_out);
      return rc == ARGON2_OK;
    }
    // pbkdf2 解密兼容
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
      SecureWipe(key_out);
      return false;
    }
    const NTSTATUS st = BCryptDeriveKeyPBKDF2(
        alg, reinterpret_cast<PUCHAR>(const_cast<char*>(passphrase.data())),
        static_cast<ULONG>(passphrase.size()),
        const_cast<PUCHAR>(salt.data()), static_cast<ULONG>(salt.size()),
        static_cast<ULONG>(kdf.iterations), key_out->data(),
        static_cast<ULONG>(kKeyBytes), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st != 0) SecureWipe(key_out);
    return st == 0;
  }

  bool AesGcmEncrypt(const std::vector<uint8_t>& key,
                     const std::vector<uint8_t>& nonce,
                     const std::string& plain, const std::string& aad,
                     std::string* cipher_out,
                     std::vector<uint8_t>* tag_out) override {
    tag_out->assign(kTagBytes, 0);
    return GcmCrypt(true, key, nonce, plain, aad, cipher_out, tag_out->data());
  }

  bool AesGcmDecrypt(const std::vector<uint8_t>& key,
                     const std::vector<uint8_t>& nonce,
                     const std::string& cipher,
                     const std::vector<uint8_t>& tag, const std::string& aad,
                     std::string* plain_out) override {
    std::vector<uint8_t> tag_copy = tag;
    const bool ok = GcmCrypt(false, key, nonce, cipher, aad, plain_out,
                             tag_copy.data());
    SecureWipe(&tag_copy);
    if (!ok) SecureWipe(plain_out);
    return ok;
  }

 private:
  bool GcmCrypt(bool encrypt, const std::vector<uint8_t>& key,
                const std::vector<uint8_t>& nonce, const std::string& in,
                const std::string& aad, std::string* out, uint8_t* tag) {
    if (key.size() != kKeyBytes || nonce.size() != kNonceBytes) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) !=
        0) {
      return false;
    }
    const wchar_t* mode = BCRYPT_CHAIN_MODE_GCM;
    bool ok = BCryptSetProperty(
                  alg, BCRYPT_CHAINING_MODE,
                  reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(mode)),
                  static_cast<ULONG>((wcslen(mode) + 1) * sizeof(wchar_t)),
                  0) == 0;
    BCRYPT_KEY_HANDLE hkey = nullptr;
    if (ok) {
      ok = BCryptGenerateSymmetricKey(
               alg, &hkey, nullptr, 0, const_cast<PUCHAR>(key.data()),
               static_cast<ULONG>(key.size()), 0) == 0;
    }
    if (ok) {
      BcryptAuthInfo info{};
      info.cbSize = sizeof(info);
      info.dwInfoVersion = 1;
      info.pbNonce = const_cast<PUCHAR>(nonce.data());
      info.cbNonce = static_cast<ULONG>(nonce.size());
      info.pbAuthData =
          reinterpret_cast<PUCHAR>(const_cast<char*>(aad.data()));
      info.cbAuthData = static_cast<ULONG>(aad.size());
      info.pbTag = tag;
      info.cbTag = static_cast<ULONG>(kTagBytes);
      info.cbData = in.size();
      out->assign(in.empty() ? 1 : in.size(), '\0');
      ULONG out_len = 0;
      const NTSTATUS st =
          encrypt
              ? BCryptEncrypt(hkey,
                              reinterpret_cast<PUCHAR>(
                                  const_cast<char*>(in.data())),
                              static_cast<ULONG>(in.size()), &info, nullptr, 0,
                              reinterpret_cast<PUCHAR>(out->data()),
                              static_cast<ULONG>(out->size()), &out_len, 0)
              : BCryptDecrypt(hkey,
                              reinterpret_cast<PUCHAR>(
                                  const_cast<char*>(in.data())),
                              static_cast<ULONG>(in.size()), &info, nullptr, 0,
                              reinterpret_cast<PUCHAR>(out->data()),
                              static_cast<ULONG>(out->size()), &out_len, 0);
      ok = st == 0;
      if (ok) {
        out->resize(out_len);
      } else {
        SecureWipe(out);
      }
    }
    if (hkey) BCryptDestroyKey(hkey);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
  }
};

#else  // !_WIN32：OpenSSL 实现，供 Linux 测试真跑同一套协议逻辑

class PlatformCrypto : public ICrypto {
 public:
  bool RandomBytes(size_t n, std::vector<uint8_t>* out) override {
    out->assign(n, 0);
    return RAND_bytes(out->data(), static_cast<int>(n)) == 1;
  }

  bool DeriveKey(const std::string& passphrase,
                 const std::vector<uint8_t>& salt, const KdfParams& kdf,
                 std::vector<uint8_t>* key_out) override {
    if (ValidateKdfParams(kdf) != SyncError::Ok || salt.empty()) return false;
    key_out->assign(kKeyBytes, 0);
    if (kdf.algo == "argon2id") {
      const int rc = argon2id_hash_raw(
          static_cast<uint32_t>(kdf.time_cost),
          static_cast<uint32_t>(kdf.memory_kib),
          static_cast<uint32_t>(kdf.parallelism), passphrase.data(),
          passphrase.size(), salt.data(), salt.size(), key_out->data(),
          kKeyBytes);
      if (rc != ARGON2_OK) SecureWipe(key_out);
      return rc == ARGON2_OK;
    }
    const int rc = PKCS5_PBKDF2_HMAC(
        passphrase.data(), static_cast<int>(passphrase.size()), salt.data(),
        static_cast<int>(salt.size()), kdf.iterations, EVP_sha256(),
        static_cast<int>(kKeyBytes), key_out->data());
    if (rc != 1) SecureWipe(key_out);
    return rc == 1;
  }

  bool AesGcmEncrypt(const std::vector<uint8_t>& key,
                     const std::vector<uint8_t>& nonce,
                     const std::string& plain, const std::string& aad,
                     std::string* cipher_out,
                     std::vector<uint8_t>* tag_out) override {
    tag_out->assign(kTagBytes, 0);
    return GcmCrypt(true, key, nonce, plain, aad, cipher_out, tag_out->data());
  }

  bool AesGcmDecrypt(const std::vector<uint8_t>& key,
                     const std::vector<uint8_t>& nonce,
                     const std::string& cipher,
                     const std::vector<uint8_t>& tag, const std::string& aad,
                     std::string* plain_out) override {
    std::vector<uint8_t> tag_copy = tag;
    const bool ok = GcmCrypt(false, key, nonce, cipher, aad, plain_out,
                             tag_copy.data());
    SecureWipe(&tag_copy);
    if (!ok) SecureWipe(plain_out);
    return ok;
  }

 private:
  bool GcmCrypt(bool encrypt, const std::vector<uint8_t>& key,
                const std::vector<uint8_t>& nonce, const std::string& in,
                const std::string& aad, std::string* out, uint8_t* tag) {
    if (key.size() != kKeyBytes || nonce.size() != kNonceBytes) return false;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = false;
    out->assign(in.size(), '\0');
    int len = 0;
    do {
      if (encrypt) {
        if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr,
                               nullptr) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(nonce.size()),
                                nullptr) != 1) break;
        if (EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(),
                               nonce.data()) != 1) break;
        if (!aad.empty() &&
            EVP_EncryptUpdate(ctx, nullptr, &len,
                              reinterpret_cast<const unsigned char*>(
                                  aad.data()),
                              static_cast<int>(aad.size())) != 1) break;
        if (EVP_EncryptUpdate(
                ctx, reinterpret_cast<unsigned char*>(out->data()), &len,
                reinterpret_cast<const unsigned char*>(in.data()),
                static_cast<int>(in.size())) != 1) break;
        int final_len = 0;
        if (EVP_EncryptFinal_ex(
                ctx,
                reinterpret_cast<unsigned char*>(out->data()) + len,
                &final_len) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(kTagBytes), tag) != 1) break;
      } else {
        if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr,
                               nullptr) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(nonce.size()),
                                nullptr) != 1) break;
        if (EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(),
                               nonce.data()) != 1) break;
        if (!aad.empty() &&
            EVP_DecryptUpdate(ctx, nullptr, &len,
                              reinterpret_cast<const unsigned char*>(
                                  aad.data()),
                              static_cast<int>(aad.size())) != 1) break;
        if (EVP_DecryptUpdate(
                ctx, reinterpret_cast<unsigned char*>(out->data()), &len,
                reinterpret_cast<const unsigned char*>(in.data()),
                static_cast<int>(in.size())) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG,
                                static_cast<int>(kTagBytes), tag) != 1) break;
        int final_len = 0;
        if (EVP_DecryptFinal_ex(
                ctx,
                reinterpret_cast<unsigned char*>(out->data()) + len,
                &final_len) != 1) break;
      }
      ok = true;
    } while (false);
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) SecureWipe(out);
    return ok;
  }
};

#endif  // _WIN32

}  // namespace

std::unique_ptr<ICrypto> CreatePlatformCrypto() {
  return std::unique_ptr<ICrypto>(new PlatformCrypto());
}

// ---------------------------------------------------------------------------
// HttpTransport：按 SYNC_PROTOCOL.md §2 假设接口实现（服务端暂缓）。
// ---------------------------------------------------------------------------
HttpTransport::HttpTransport(std::string base_url,
                             std::function<std::string()> token_provider)
    : base_url_(std::move(base_url)),
      token_provider_(std::move(token_provider)) {
  while (!base_url_.empty() && base_url_.back() == '/') base_url_.pop_back();
}

#ifdef _WIN32
namespace {

// HTTPS 强制；http 仅 127.0.0.1/::1 字面量（开发联调，
// localhost 可被 hosts/DNS 改道，不放行）。按解析出的主机名
// 精确判断——前缀判断会被 http://127.0.0.1.evil.example
// 这类主机绕过，把 Bearer <redacted> 明文发到外部。userinfo/query/
// fragment 一律拒绝：userinfo 会把凭据形态混进地址、query/
// fragment 会被拼进请求目标改道接口路径，都不是合法 api_base。
bool BaseUrlAllowed(const std::string& base) {
  if (base.find_first_of("?#") != std::string::npos) return false;
  const std::wstring url = WidenUtf8(base);
  URL_COMPONENTS parts{};
  parts.dwStructSize = sizeof(parts);
  wchar_t host[256] = {};
  wchar_t user[256] = {};
  wchar_t pass[256] = {};
  wchar_t extra[64] = {};
  parts.lpszHostName = host;
  parts.dwHostNameLength = 256;
  parts.lpszUserName = user;
  parts.dwUserNameLength = 256;
  parts.lpszPassword = pass;
  parts.dwPasswordLength = 256;
  parts.lpszExtraInfo = extra;
  parts.dwExtraInfoLength = 64;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || host[0] == L'\0') {
    return false;
  }
  if (user[0] != L'\0' || pass[0] != L'\0' || extra[0] != L'\0') {
    return false;
  }
  if (parts.nScheme == INTERNET_SCHEME_HTTPS) return true;
  if (parts.nScheme != INTERNET_SCHEME_HTTP) return false;
  return wcscmp(host, L"127.0.0.1") == 0 || wcscmp(host, L"::1") == 0;
}

SyncError MapHttpStatus(DWORD status) {
  if (status == 401 || status == 403) return SyncError::Unauthorized;
  if (status == 409 || status == 412) return SyncError::Conflict;
  if (status == 413) return SyncError::TooLarge;
  // 408/429 与 5xx 是暂时性，进离线队列退避重试；其余 4xx
  // （400/404/405/410/422 等）重试也不会成功，归 Permanent
  // 停自动重试并明示，不让离线队列无限空转。
  if (status == 408 || status == 429 || status >= 500) {
    return SyncError::ServerError;
  }
  if (status >= 400 && status < 500) return SyncError::Permanent;
  return SyncError::ServerError;
}

struct HttpResult {
  SyncError error = SyncError::Network;
  DWORD status = 0;
  std::string body;
  std::string etag;
};

HttpResult HttpRequest(const std::string& base_url, const wchar_t* method,
                       const std::string& path, const std::string& body,
                       const std::string& bearer,
                       const std::string& if_match, bool if_none_match) {
  HttpResult result;
  auto has_ctl = [](const std::string& s) {
    for (unsigned char c : s) {
      if (c == '\r' || c == '\n' || c == '\0') return true;
    }
    return false;
  };
  if (has_ctl(bearer)) {
    result.error = SyncError::Unauthorized;
    return result;
  }
  if (has_ctl(if_match) || if_match.find('"') != std::string::npos) {
    result.error = SyncError::Permanent;
    return result;
  }
  const std::wstring url = WidenUtf8(base_url + path);
  URL_COMPONENTS parts{};
  parts.dwStructSize = sizeof(parts);
  wchar_t host[256] = {};
  wchar_t url_path[2048] = {};
  wchar_t extra[8192] = {};
  parts.lpszHostName = host;
  parts.dwHostNameLength = 256;
  parts.lpszUrlPath = url_path;
  parts.dwUrlPathLength = 2048;
  // "?query#fragment" lives in lpszExtraInfo, not lpszUrlPath — reading
  // only the path would silently drop any query (same fix as
  // update_check).
  parts.lpszExtraInfo = extra;
  parts.dwExtraInfoLength = 8192;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) {
    result.error = SyncError::NotConfigured;
    return result;
  }
  HINTERNET session = WinHttpOpen(L"DeskTidy-deskTerm/1.0",
                                  WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) return result;
  WinHttpSetTimeouts(session, 10000, 10000, 30000, 30000);
  HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
  HINTERNET request = nullptr;
  if (connect) {
    const DWORD flags =
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    const std::wstring target = updguard::JoinRequestTarget(
        std::wstring(url_path, parts.dwUrlPathLength),
        std::wstring(extra, parts.dwExtraInfoLength));
    request = WinHttpOpenRequest(connect, method, target.c_str(), nullptr,
                                 WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  }
  if (request) {
    // 禁止自动跟随重定向，防止 Authorization: Bearer 透传至非预期主机
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY,
                     &redirect_policy, sizeof(redirect_policy));
    std::wstring wide_bearer = WidenUtf8(bearer);
    std::wstring headers = L"Authorization: Bearer " + wide_bearer +
                           L"\r\nContent-Type: application/json\r\n";
    SecureWipe(wide_bearer.data(), wide_bearer.size() * sizeof(wchar_t));
    wide_bearer.clear();
    if (!if_match.empty()) {
      headers += L"If-Match: \"" + WidenUtf8(if_match) + L"\"\r\n";
    }
    if (if_none_match) headers += L"If-None-Match: *\r\n";
    const bool sent = WinHttpSendRequest(
        request, headers.c_str(), static_cast<DWORD>(headers.size()),
        body.empty() ? WINHTTP_NO_REQUEST_DATA
                     : const_cast<char*>(body.data()),
        static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
    SecureWipe(headers.data(), headers.size() * sizeof(wchar_t));
    headers.clear();
    if (sent && WinHttpReceiveResponse(request, nullptr)) {
      DWORD status = 0;
      DWORD status_len = sizeof(status);
      WinHttpQueryHeaders(request,
                          WINHTTP_QUERY_STATUS_CODE |
                              WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_len,
                          WINHTTP_NO_HEADER_INDEX);
      result.status = status;
      wchar_t etag_buf[512] = {};
      DWORD etag_len = sizeof(etag_buf);
      if (WinHttpQueryHeaders(request, WINHTTP_QUERY_ETAG,
                              WINHTTP_HEADER_NAME_BY_INDEX, etag_buf,
                              &etag_len, WINHTTP_NO_HEADER_INDEX)) {
        std::string etag = NarrowUtf8(etag_buf);
        // 去掉引号与弱校验前缀，只保留 revision 本体。
        if (etag.rfind("W/", 0) == 0) etag = etag.substr(2);
        if (etag.size() >= 2 && etag.front() == '"' && etag.back() == '"') {
          etag = etag.substr(1, etag.size() - 2);
        }
        result.etag = etag;
      }
      std::string resp;
      bool too_large = false;
      bool read_error = false;
      while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request, &avail)) {
          read_error = true;
          break;
        }
        if (avail == 0) break;
        if (resp.size() + avail > kMaxEnvelopeBytes + 64 * 1024) {
          too_large = true;
          break;
        }
        const size_t old = resp.size();
        resp.resize(old + avail);
        DWORD read = 0;
        if (!WinHttpReadData(request, resp.data() + old, avail, &read)) {
          read_error = true;
          break;
        }
        resp.resize(old + read);
        if (read == 0) break;
      }
      if (too_large) {
        SecureWipe(&resp);
        result.error = SyncError::TooLarge;
      } else if (read_error) {
        SecureWipe(&resp);
        result.error = SyncError::Network;
      } else {
        result.body = std::move(resp);
        result.error = (status >= 200 && status < 300)
                           ? SyncError::Ok
                           : MapHttpStatus(status);
      }
    }
  }
  if (request) WinHttpCloseHandle(request);
  if (connect) WinHttpCloseHandle(connect);
  WinHttpCloseHandle(session);
  return result;
}

}  // namespace

SyncError HttpTransport::ListMeta(RemoteMeta* meta_out) {
  if (!BaseUrlAllowed(base_url_)) return SyncError::NotConfigured;
  std::string token = token_provider_ ? token_provider_() : "";
  if (token.empty()) return SyncError::Unauthorized;
  HttpResult r = HttpRequest(base_url_, L"GET", "/ssh-sync/meta", "", token,
                             "", false);
  SecureWipe(&token);
  if (r.status == 404) {
    if (meta_out) *meta_out = RemoteMeta{};
    return SyncError::Ok;
  }
  if (r.error != SyncError::Ok) return r.error;
  RemoteMeta meta;
  if (!ParseRemoteMeta(r.body, &meta)) return SyncError::ServerError;
  if (meta_out) *meta_out = std::move(meta);
  return SyncError::Ok;
}

SyncError HttpTransport::Download(std::string* envelope_json_out,
                                  RemoteMeta* meta_out) {
  if (!BaseUrlAllowed(base_url_)) return SyncError::NotConfigured;
  std::string token = token_provider_ ? token_provider_() : "";
  if (token.empty()) return SyncError::Unauthorized;
  HttpResult r = HttpRequest(base_url_, L"GET", "/ssh-sync/blob", "", token,
                             "", false);
  SecureWipe(&token);
  if (r.error != SyncError::Ok) {
    SecureWipe(&r.body);
    return r.error;
  }
  EnvelopeMeta env_meta;
  const SyncError parse_err = ParseEnvelopeMeta(r.body, &env_meta);
  if (parse_err != SyncError::Ok) {
    SecureWipe(&r.body);
    return parse_err;
  }
  if (meta_out) {
    meta_out->exists = true;
    meta_out->revision = IsValidRevision(r.etag) ? r.etag : std::string();
    meta_out->device_id = env_meta.device_id;
    meta_out->vv = env_meta.vv;
    meta_out->updated_at = env_meta.updated_at;
    meta_out->size = static_cast<long long>(r.body.size());
  }
  if (envelope_json_out) *envelope_json_out = std::move(r.body);
  return SyncError::Ok;
}

SyncError HttpTransport::Upload(const std::string& envelope_json,
                                const std::string& base_revision,
                                RemoteMeta* meta_out) {
  if (!BaseUrlAllowed(base_url_)) return SyncError::NotConfigured;
  std::string token = token_provider_ ? token_provider_() : "";
  if (token.empty()) return SyncError::Unauthorized;
  HttpResult r = HttpRequest(base_url_, L"PUT", "/ssh-sync/blob",
                             envelope_json, token, base_revision,
                             base_revision.empty());
  SecureWipe(&token);
  if (r.error != SyncError::Ok) return r.error;
  RemoteMeta meta;
  if (!r.body.empty() && ParseRemoteMeta(r.body, &meta)) {
    if (meta_out) *meta_out = std::move(meta);
  } else if (meta_out) {
    meta_out->exists = true;
    meta_out->revision = IsValidRevision(r.etag) ? r.etag : std::string();
  }
  return SyncError::Ok;
}

SyncError HttpTransport::Delete(const std::string& base_revision) {
  if (!BaseUrlAllowed(base_url_)) return SyncError::NotConfigured;
  std::string token = token_provider_ ? token_provider_() : "";
  if (token.empty()) return SyncError::Unauthorized;
  HttpResult r = HttpRequest(base_url_, L"DELETE", "/ssh-sync/blob", "",
                             token, base_revision, false);
  SecureWipe(&token);
  if (r.status == 404) return SyncError::Ok;  // 本就不存在 = 已删
  return r.error;
}

#else  // !_WIN32：传输仅 Windows 实现，Linux 测试用 fake transport

SyncError HttpTransport::ListMeta(RemoteMeta*) {
  return SyncError::NotConfigured;
}
SyncError HttpTransport::Download(std::string*, RemoteMeta*) {
  return SyncError::NotConfigured;
}
SyncError HttpTransport::Upload(const std::string&, const std::string&,
                                RemoteMeta*) {
  return SyncError::NotConfigured;
}
SyncError HttpTransport::Delete(const std::string&) {
  return SyncError::NotConfigured;
}

#endif  // _WIN32

// ---------------------------------------------------------------------------
// UI 挂点（全局引擎）。UI 子任务负责开关/口令/状态/冲突选择/定时器；
// 本轮 Notify 只记 dirty 队列（开关默认关，不联网）。
// 注意：collect/apply 每次从磁盘新鲜 Load 主机库；UI 拉取/解决冲突后
// 必须让终端窗口重新 Load 并 PushState，避免内存旧数据覆盖恢复结果。
// ---------------------------------------------------------------------------
#ifdef _WIN32
namespace {

std::wstring SyncStatePath() {
  return JoinPath(NativeDataDir(), L"ssh_sync_state.json");
}
std::wstring ConflictCopyPath() {
  return JoinPath(NativeDataDir(), L"ssh_sync_conflict_remote.json");
}
std::wstring SshKeysDir() { return JoinPath(NativeDataDir(), L"ssh_keys"); }

bool ReadKeyFileBytes(const std::wstring& path, std::string* out) {
  const std::wstring lp = LongPathForWin32(path);
  FILE* f = nullptr;
  if (_wfopen_s(&f, lp.c_str(), L"rb") != 0 || !f) return false;
  std::string content;
  char buf[8192];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    content.append(buf, n);
    if (content.size() > kMaxKeyFileBytes) {
      fclose(f);
      SecureWipe(buf, sizeof(buf));
      SecureWipe(&content);
      return false;
    }
  }
  fclose(f);
  SecureWipe(buf, sizeof(buf));
  if (content.empty()) return false;
  *out = std::move(content);
  return true;
}

// 采集：主机库（DPAPI 解密后内存态）+ identity_file 私钥内容。
// 私钥缺失/读不出整包失败，绝不静默同步缺钥配置覆盖云端。
bool CollectLocalBundle(Bundle* out, std::string* err) {
  SshHostStore store;
  if (!store.Load() || !store.LoadedOk()) {
    if (err) *err = "主机库处于保护模式，无法同步";
    return false;
  }
  Bundle bundle;
  bundle.store = store.data;
  std::map<std::string, std::string> path_to_name;
  std::map<std::string, std::string> name_to_sha;  // 只存哈希，不留明文副本
  for (sshcore::SshHost& host : bundle.store.hosts) {
    if (sshcore::EffectiveAuthMode(host) != "key") {
      // 密码/agent 模式残留私钥路径不采集上云（argv 本就忽略
      // 它），包内清掉引用，避免用户以为已停用的私钥长期留云端。
      host.identity_file.clear();
      continue;
    }
    if (host.identity_file.empty()) continue;
    const std::string source_path = host.identity_file;
    auto seen = path_to_name.find(source_path);
    if (seen != path_to_name.end()) {
      host.identity_file = std::string(kBundleKeyPrefix) + seen->second;
      continue;
    }
    std::string content;
    if (!ReadKeyFileBytes(WidenUtf8(source_path), &content)) {
      WipeBundle(&bundle);
      if (err) {
        *err = "主机「" + host.name + "」的私钥文件读不出，已取消同步";
      }
      return false;
    }
    if (!sshcore::LooksLikePrivateKey(content)) {
      // identity_file 误指普通文件：拒绝当私钥上云/托管。
      SecureWipe(&content);
      WipeBundle(&bundle);
      if (err) {
        *err = "主机「" + host.name +  // i18n-exempt: engine status, same class as baseline sync errors
               "」的私钥文件不是私钥格式，已取消同步";  // i18n-exempt: engine status
      }
      return false;
    }
    const std::string name = MakeBundleKeyName(source_path, content);
    const auto dup = name_to_sha.find(name);
    if (dup == name_to_sha.end()) {
      name_to_sha[name] = Sha256Hex(content);
      bundle.keys.push_back(KeyFile{name, content});
    } else if (dup->second != Sha256Hex(content)) {
      // 托管名哈希后缀碰撞：绝不把第二把钥静默映射成第一把。
      SecureWipe(&content);
      WipeBundle(&bundle);
      if (err) *err = "私钥托管名冲突，已取消同步，请改名后重试";  // i18n-exempt: engine status, same class as baseline sync errors
      return false;
    }
    SecureWipe(&content);
    path_to_name[source_path] = name;
    host.identity_file = std::string(kBundleKeyPrefix) + name;
  }
  if (!ValidateBundle(bundle, err)) {
    WipeBundle(&bundle);
    return false;
  }
  *out = std::move(bundle);
  return true;
}

void PruneManagedKeys(const sshcore::StoreData& data);
void PruneKeyBackups();

// 应用：私钥写 ssh_keys\（ACL 仅当前用户），被覆盖的旧钥先备份
// <name>.conflict-<unix>（同样收紧 ACL）；主机库经 DPAPI 落盘。
bool ApplyBundleToLocal(const Bundle& bundle, bool keep_both_backup,
                        std::string* err) {
  SshHostStore store;
  if (!store.Load() || !store.LoadedOk()) {
    if (err) *err = "主机库处于保护模式，无法恢复";
    return false;
  }
  // 空主机包：引擎已按 vv 支配/用户明确选择判定合法性（删光
  // 主机须能传播）；本地托管钥由下方 Prune 移入备份区保留，
  // 不无备份删除。
  const std::wstring keys_dir = SshKeysDir();
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  CreateDirectoryW(keys_dir.c_str(), nullptr);
  std::map<std::string, std::wstring> name_to_path;
  struct WrittenKey {
    std::wstring path;
    std::wstring backup;  // 空 = 原先不存在
  };
  std::vector<WrittenKey> written;
  auto rollback_keys = [&written] {
    for (const WrittenKey& w : written) {
      if (!w.backup.empty()) {
        MoveFileExW(w.backup.c_str(), w.path.c_str(),
                    MOVEFILE_REPLACE_EXISTING);
      } else {
        DeleteFileW(w.path.c_str());
      }
    }
  };
  for (const KeyFile& key : bundle.keys) {
    if (!IsValidKeyName(key.name)) {
      if (err) *err = "私钥文件名不合法，已取消恢复";
      return false;
    }
    const std::wstring path = JoinPath(keys_dir, WidenUtf8(key.name));
    std::string existing;
    const bool existed = ReadKeyFileBytes(path, &existing);
    std::wstring backup;
    if (existed && existing != key.content) {
      backup = path + L".conflict-" +
               std::to_wstring(static_cast<long long>(std::time(nullptr))) +
               L"-" + WidenUtf8(NewSshHostId().substr(0, 6));
      // 备份失败则中止：保留两份是冲突处理的前提，不能先覆盖再说。
      // keep_both_backup=false 时备份仅作事务回滚，成功后删除。
      if (!AtomicWriteUtf8File(backup, existing, /*keep_bak=*/false,
                               /*restrict_owner=*/true)) {
        SecureWipe(&existing);
        rollback_keys();
        if (err) *err = "备份本地私钥失败，已取消恢复";
        return false;
      }
    }
    SecureWipe(&existing);
    if (!AtomicWriteUtf8File(path, key.content, /*keep_bak=*/false,
                             /*restrict_owner=*/true)) {
      if (!backup.empty()) {
        MoveFileExW(backup.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING);
      }
      rollback_keys();
      if (err) *err = "私钥写入失败";
      return false;
    }
    written.push_back(WrittenKey{path, backup});
    name_to_path[key.name] = path;
  }
  sshcore::StoreData restored = bundle.store;
  const std::string prefix = kBundleKeyPrefix;
  for (sshcore::SshHost& host : restored.hosts) {
    if (host.identity_file.rfind(prefix, 0) == 0) {
      const std::string name = host.identity_file.substr(prefix.size());
      const auto it = name_to_path.find(name);
      if (it == name_to_path.end()) {
        rollback_keys();
        if (err) *err = "恢复包缺少主机引用的私钥";
        return false;
      }
      host.identity_file = NarrowUtf8(it->second);
    }
  }
  // 写完托管私钥后在主机库锁内重读最新窗口几何、原子落盘并剪枝孤儿私钥，
  // 防止释放锁后再剪枝时误删 UI 线程刚新增的托管私钥（TOCTOU）。
  {
    std::lock_guard<std::recursive_mutex> lk(SshHostStoreMutex());
    if (!store.Load() || !store.LoadedOk()) {
      rollback_keys();
      if (err) *err = "主机库处于保护模式，无法恢复";  // i18n-exempt: pure engine status
      return false;
    }
    // 窗口几何不跨设备：保留本机，只采纳字体。
    restored.settings.win_x = store.data.settings.win_x;
    restored.settings.win_y = store.data.settings.win_y;
    restored.settings.win_w = store.data.settings.win_w;
    restored.settings.win_h = store.data.settings.win_h;
    store.data = std::move(restored);
    if (!store.Save(/*allow_empty=*/bundle.store.hosts.empty())) {
      rollback_keys();
      if (err) *err = "主机库保存失败";
      return false;
    }
    PruneManagedKeys(store.data);
  }
  if (!keep_both_backup) {
    for (const WrittenKey& w : written) {
      if (!w.backup.empty()) DeleteFileW(w.backup.c_str());
    }
  }
  PruneKeyBackups();
  return true;
}

// 托管私钥名形如 <base>-<8 位 hex>（MakeBundleKeyName）；只清
// 这种名字的文件，用户自放进 ssh_keys 的其他文件不动，冲突
// 备份（.conflict-<unix>）保留。
bool IsManagedKeyFileName(const std::string& name) {
  if (name.size() < 10 || name[name.size() - 9] != '-') return false;
  for (size_t i = name.size() - 8; i < name.size(); ++i) {
    const char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return IsValidKeyName(name);
}

// 删除主机/换认证/换新私钥后，托管目录里不再被任何主机引用
// 的旧钥清理（云端包只含被引用私钥，下次上传即同步清理；
// 本地托管副本同步清，不留孤儿私钥）。
void PruneManagedKeys(const sshcore::StoreData& data) {
  const std::wstring keys_dir = SshKeysDir();
  auto to_lower_ascii = [](std::string s) {
    for (char& c : s) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
  };
  std::map<std::string, bool> referenced;
  for (const sshcore::SshHost& host : data.hosts) {
    if (sshcore::EffectiveAuthMode(host) != "key") continue;
    const std::string& path = host.identity_file;
    const size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos) {
      referenced[to_lower_ascii(path.substr(slash + 1))] = true;
    }
  }
  WIN32_FIND_DATAW fd{};
  HANDLE find = FindFirstFileW(JoinPath(keys_dir, L"*").c_str(), &fd);
  if (find == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    const std::string name = NarrowUtf8(fd.cFileName);
    if (!IsManagedKeyFileName(name) ||
        referenced.count(to_lower_ascii(name))) {
      continue;
    }
    // 不无备份删除唯一私钥副本（冲突保留钥/本地独有钥可能
    // 无主机引用）：移入 pruned-backup 保留，清理入口见 P2。
    const std::wstring backup_dir = JoinPath(keys_dir, L"pruned-backup");
    CreateDirectoryW(backup_dir.c_str(), nullptr);
    const std::wstring dest =
        JoinPath(backup_dir,
                 std::wstring(fd.cFileName) + L"." +
                     std::to_wstring(
                         static_cast<long long>(std::time(nullptr))) +
                     L"-" + WidenUtf8(NewSshHostId().substr(0, 6)));
    MoveFileExW(JoinPath(keys_dir, fd.cFileName).c_str(), dest.c_str(),
                MOVEFILE_REPLACE_EXISTING);
  } while (FindNextFileW(find, &fd));
  FindClose(find);
}

// 私钥备份保留策略：.conflict-* 与 pruned-backup 明文备份只增
// 不删会长期滞留。按原钥名分组，每钥只留最近 1 份且不超过
// 30 天，其余删除；冲突信封副本在冲突解决后由回调删除。
// CountKeyBackups 供同步弹窗明示数量，CleanupKeyBackups 为
// 用户确认后的全量清理入口。
struct KeyBackupFile {
  std::wstring path;
  std::string group;      // 原钥名
  long long mtime = 0;    // unix 秒
};
std::vector<KeyBackupFile> ListKeyBackups() {
  std::vector<KeyBackupFile> out;
  auto scan = [&out](const std::wstring& dir, bool pruned) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      const std::string name = NarrowUtf8(fd.cFileName);
      std::string group;
      if (pruned) {
        // <原名>.<unix>-<6hex>
        const size_t dot = name.rfind('.');
        if (dot == std::string::npos) continue;
        group = name.substr(0, dot);
      } else {
        const size_t at = name.find(".conflict-");
        if (at == std::string::npos) continue;
        group = name.substr(0, at);
      }
      ULARGE_INTEGER ticks;
      ticks.LowPart = fd.ftLastWriteTime.dwLowDateTime;
      ticks.HighPart = fd.ftLastWriteTime.dwHighDateTime;
      const long long mtime = static_cast<long long>(
          ticks.QuadPart / 10000000ULL - 11644473600ULL);
      out.push_back(KeyBackupFile{JoinPath(dir, fd.cFileName), group,
                                  mtime});
    } while (FindNextFileW(find, &fd));
    FindClose(find);
  };
  scan(SshKeysDir(), false);
  scan(JoinPath(SshKeysDir(), L"pruned-backup"), true);
  return out;
}
int CountKeyBackups() {
  int n = static_cast<int>(ListKeyBackups().size());
  if (GetFileAttributesW(ConflictCopyPath().c_str()) !=
      INVALID_FILE_ATTRIBUTES) {
    ++n;
  }
  return n;
}
void PruneKeyBackups() {
  const long long now = static_cast<long long>(std::time(nullptr));
  std::map<std::string, std::vector<KeyBackupFile>> by_group;
  for (const KeyBackupFile& f : ListKeyBackups()) {
    by_group[f.group].push_back(f);
  }
  for (auto& kv : by_group) {
    std::vector<KeyBackupFile>& files = kv.second;
    std::sort(files.begin(), files.end(),
              [](const KeyBackupFile& a, const KeyBackupFile& b) {
                return a.mtime > b.mtime;
              });
    for (size_t i = 0; i < files.size(); ++i) {
      const bool keep = i == 0 && now - files[i].mtime <= 30LL * 24 * 3600;
      if (!keep) DeleteFileW(files[i].path.c_str());
    }
  }
}
int CleanupKeyBackups() {
  int deleted = 0;
  for (const KeyBackupFile& f : ListKeyBackups()) {
    if (DeleteFileW(f.path.c_str())) ++deleted;
  }
  if (DeleteFileW(ConflictCopyPath().c_str())) ++deleted;
  DeleteFileW((ConflictCopyPath() + L".bak").c_str());
  return deleted;
}
void DeleteConflictCopy() {
  DeleteFileW(ConflictCopyPath().c_str());
  DeleteFileW((ConflictCopyPath() + L".bak").c_str());
}

// 上传成功后托管：包内私钥写 ssh_keys\（ACL 仅当前用户），
// 主机 identity_file 改指托管副本。之后连接读托管副本（云端
// 同步的同一把），用户原选本地文件移动/删除不影响；本地新
// 选私钥保存后走同一路径替换云端与托管副本。
bool MaterializeUploadedBundle(const Bundle& bundle, std::string* err) {
  {
    SshHostStore probe;
    if (!probe.Load() || !probe.LoadedOk()) {
      if (err) *err = "主机库处于保护模式";  // i18n-exempt: pure engine status
      return false;
    }
  }
  const std::wstring keys_dir = SshKeysDir();
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  CreateDirectoryW(keys_dir.c_str(), nullptr);
  std::map<std::string, std::wstring> name_to_path;
  for (const KeyFile& key : bundle.keys) {
    if (!IsValidKeyName(key.name)) {
      if (err) *err = "私钥文件名不合法";  // i18n-exempt: pure engine status
      return false;
    }
    const std::wstring path = JoinPath(keys_dir, WidenUtf8(key.name));
    if (!AtomicWriteUtf8File(path, key.content, /*keep_bak=*/false,
                             /*restrict_owner=*/true)) {
      if (err) *err = "托管私钥写入失败";  // i18n-exempt: pure engine status
      return false;
    }
    name_to_path[key.name] = path;
  }
  const std::string prefix = kBundleKeyPrefix;
  std::map<std::string, const std::string*> name_to_content;
  for (const KeyFile& key : bundle.keys) {
    name_to_content[key.name] = &key.content;  // 指针不复制私钥明文
  }
  // 托管私钥写盘完成后再加锁重读最新 ssh_hosts.json、仅更新匹配的
  // identity_file 并在同一临界区内剪枝孤儿私钥，绝不误删 UI 新建主机私钥。
  {
    std::lock_guard<std::recursive_mutex> lk(SshHostStoreMutex());
    SshHostStore store;
    if (!store.Load() || !store.LoadedOk()) {
      if (err) *err = "主机库处于保护模式";  // i18n-exempt: pure engine status
      return false;
    }
    bool changed = false;
    for (const sshcore::SshHost& bundled : bundle.store.hosts) {
      if (bundled.identity_file.rfind(prefix, 0) != 0) continue;
      const std::string key_name =
          bundled.identity_file.substr(prefix.size());
      const auto it = name_to_path.find(key_name);
      if (it == name_to_path.end()) continue;
      for (sshcore::SshHost& host : store.data.hosts) {
        if (host.id != bundled.id ||
            host.identity_file == NarrowUtf8(it->second)) {
          continue;
        }
        // 改指前比对当前磁盘文件真实内容：若上传期间用户已换选另一目录的
        // 同名私钥或原地替换了私钥文件，内容不相等时绝不改指回旧托管副本。
        const auto content = name_to_content.find(key_name);
        if (content == name_to_content.end()) continue;
        std::string current_disk_key;
        const bool disk_ok =
            ReadKeyFileBytes(WidenUtf8(host.identity_file), &current_disk_key);
        const bool same_key =
            disk_ok && current_disk_key == *content->second &&
            MakeBundleKeyName(host.identity_file, current_disk_key) ==
                key_name;
        if (!current_disk_key.empty()) {
          SecureZeroMemory(current_disk_key.data(), current_disk_key.size());
        }
        if (!same_key) continue;
        host.identity_file = NarrowUtf8(it->second);
        changed = true;
      }
    }
    if (changed && !store.Save(/*allow_empty=*/false)) {
      if (err) *err = "主机库保存失败";  // i18n-exempt: pure engine status
      return false;
    }
    PruneManagedKeys(store.data);
  }
  PruneKeyBackups();
  return true;
}

// 本地私钥齐全性核对（引擎 Equal 分支用）：key 模式主机引用的
// 私钥文件须存在、非空、可读且为私钥格式。托管副本被删/截断
// 时返回 false，引擎自动从云端拉取重建。主机库保护模式时
// 返回 true 不触发拉取（Apply 同样会失败，保护模式另有明示）。
bool LocalManagedKeysPresent(std::string* err) {
  SshHostStore store;
  if (!store.Load() || !store.LoadedOk()) return true;
  for (const sshcore::SshHost& host : store.data.hosts) {
    if (sshcore::EffectiveAuthMode(host) != "key" ||
        host.identity_file.empty()) {
      continue;
    }
    std::string content;
    const bool ok =
        ReadKeyFileBytes(WidenUtf8(host.identity_file), &content) &&
        sshcore::LooksLikePrivateKey(content);
    SecureWipe(&content);
    if (!ok) {
      if (err) {
        *err = "主机「" + host.name + "」的私钥文件缺失或损坏";  // i18n-exempt: engine status, same class as baseline sync errors
      }
      return false;
    }
  }
  return true;
}

struct GlobalSync {
  // mutex 串行化引擎操作：长耗时接口（Tick/Sync/Pull/Resolve/
  // Verify，含 Argon2id 约 1.25s + 网络）只允许后台线程调用，
  // 全程持锁；UI 线程只读 snapshot 缓存与非阻塞 Notify，永不卡。
  std::mutex mutex;
  std::unique_ptr<ICrypto> crypto = CreatePlatformCrypto();
  std::unique_ptr<HttpTransport> transport;
  std::unique_ptr<SyncEngine> engine;
  UiConfig ui_cfg;
  bool ui_configured = false;
  // UI 快照缓存（snap_mutex 保护，UI 线程随时读）。
  std::mutex snap_mutex;
  UiSnapshot snapshot;
  // 同步进行中 UI 线程的主机变更通知：先记时间戳，操作前后由
  // 持锁线程补记 dirty（防抖从变更时刻算），不阻塞 UI、不丢队列。
  std::atomic<long long> pending_notify_ms{0};
  // 同步进行中得知的登录账号变化：先记待对账账号，操作前后由
  // 持锁线程补对账（换号重置/登出清口令），调用方不阻塞。
  std::mutex account_mu;
  bool has_pending_account = false;
  std::string pending_account;
  // 同步进行中 UI 线程要求的 api_base 变更：先记下，由持锁线程
  // 在操作前后补做（不阻塞 UI，避免等网络/KDF 的长锁）。
  std::mutex base_url_mu;
  bool has_pending_base_url = false;
  std::string pending_base_url;
  // 同步进行中 UI 线程要求的备份清理：同上，记待办，操作前后补做。
  std::atomic<bool> pending_cleanup_backups{false};

  // 调用方须持 mutex 且 engine 已建。
  void RefreshSnapshotLocked() {
    UiSnapshot snap;
    snap.state = engine->state();
    snap.last_error = engine->last_error();
    snap.message = engine->last_error_message();
    snap.event_seq = engine->event_seq();
    snap.disk_apply_seq = engine->disk_apply_seq();
    snap.enabled = engine->persisted().enabled;
    snap.unlocked = engine->unlocked();
    snap.dirty = engine->persisted().dirty ||
                 pending_notify_ms.load() != 0;
    snap.needs_reconfirm = engine->needs_reconfirm();
    snap.cloud_check_pending = engine->cloud_check_pending();
    snap.migrated_auto_sync = engine->migrated_auto_sync();
    snap.base_revision = engine->persisted().base_revision;
    snap.key_backup_count = CountKeyBackups();
    std::lock_guard<std::mutex> lock(snap_mutex);
    snap.busy = snapshot.busy;
    snapshot = std::move(snap);
  }
  void SetBusy(bool busy) {
    std::lock_guard<std::mutex> lock(snap_mutex);
    snapshot.busy = busy;
  }
  // 调用方须持 mutex。
  void DrainPendingNotifyLocked() {
    const long long pending = pending_notify_ms.exchange(0);
    if (pending != 0 && engine) engine->NotifyLocalChanged(pending);
  }
  // 调用方须持 mutex 且 engine 已建。账号对账须在补记 dirty
  // 之前：换号先重置旧队列，这次本地变更再记进待确认队列。
  void DrainPendingAccountLocked() {
    std::string account;
    {
      std::lock_guard<std::mutex> lock(account_mu);
      if (!has_pending_account) return;
      has_pending_account = false;
      account = pending_account;
      pending_account.clear();
    }
    if (engine) engine->SetCurrentAccount(account);
  }
  // 调用方须持 mutex 且 engine 已建。换源：换传输层并 UpdateBaseUrl
  // （保留驻内存口令/状态）。返回是否实际重配。
  bool ApplyBaseUrlLocked(const std::string& base_url) {
    if (base_url.empty()) return false;
    if (ui_configured && ui_cfg.base_url == base_url && engine) {
      return false;
    }
    ui_cfg.base_url = base_url;
    ui_configured = true;
    EnsureEngine();
    // 换传输不重建引擎：驻内存口令、vv、dirty 全部保留。
    auto transport = std::unique_ptr<HttpTransport>(
        new HttpTransport(base_url, ui_cfg.token_provider));
    engine->SetTransport(transport.get());
    this->transport = std::move(transport);
    engine->UpdateBaseUrl(base_url);
    RefreshSnapshotLocked();
    LogLineA("[ssh-sync] base_url reconfigured");
    return true;
  }
  // 调用方须持 mutex。排空 UI 线程攒下的换源/备份清理请求：
  // UI 线程在后台持锁期间只记待办，绝不阻塞等网络/KDF。
  void DrainPendingBaseUrlLocked() {
    std::string base_url;
    {
      std::lock_guard<std::mutex> lock(base_url_mu);
      if (!has_pending_base_url) return;
      has_pending_base_url = false;
      base_url = std::move(pending_base_url);
      pending_base_url.clear();
    }
    if (engine) ApplyBaseUrlLocked(base_url);
  }
  void DrainPendingCleanupLocked() {
    if (!pending_cleanup_backups.exchange(false)) return;
    const int deleted = CleanupKeyBackups();
    LogLineA("[ssh-sync] key backups cleaned=%d", deleted);
    if (engine) RefreshSnapshotLocked();
  }
  // 统一排空所有因 try_to_lock 延后的待办，避免非 RunEngineOp 入口
  // 短暂持锁导致待办滞留内存不执行。
  void DrainAllPendingLocked() {
    DrainPendingAccountLocked();
    DrainPendingBaseUrlLocked();
    DrainPendingCleanupLocked();
    DrainPendingNotifyLocked();
  }
  bool HasAnyPending() {
    if (pending_notify_ms.load() != 0 || pending_cleanup_backups.load()) {
      return true;
    }
    {
      std::lock_guard<std::mutex> lk(account_mu);
      if (has_pending_account) return true;
    }
    {
      std::lock_guard<std::mutex> lk(base_url_mu);
      if (has_pending_base_url) return true;
    }
    return false;
  }
  // 解锁后双检查兜底（对称于写入方写入后二次 try_lock）：
  // 彻底消灭「排空后、解锁前」窗口内新增 pending 被遗漏（如登出后口令滞留）。
  void UnlockAndCatchup(std::unique_lock<std::mutex>& lock) {
    for (int pass = 0; pass < 4; ++pass) {
      if (engine) RefreshSnapshotLocked();
      lock.unlock();
      if (!HasAnyPending() || !lock.try_lock()) return;
      if (engine) DrainAllPendingLocked();
    }
    if (lock.owns_lock()) {
      if (engine) RefreshSnapshotLocked();
      lock.unlock();
    }
  }

  void EnsureEngine() {
    if (engine) return;
    PersistedState state;
    std::string text;
    bool exists = false;
    if (ReadUtf8FileStrict(SyncStatePath(), &text, &exists) && exists) {
      if (!ParsePersistedState(text, &state)) {
        // 状态文件损坏不得退化为全新状态静默拉取覆盖本地：
        // 置待重新确认，解锁时走冲突核对。
        state = PersistedState{};
        state.needs_reconfirm = true;
        LogLineA("[ssh-sync] persisted state parse failed, reconfirm");
      }
    }
    if (!IsValidDeviceId(state.device_id)) {
      state.device_id = NewSshHostId();
    }
    // 启动时 api_base 与持久化 base_url 不一致 = 换源：先按
    // 持久化状态建引擎，Restore 后经 UpdateBaseUrl 走
    // needs_reconfirm 对账，不静默沿用旧源 vv/revision。
    const std::string persisted_base_url = state.base_url;
    const std::string effective_base_url =
        (ui_configured && !ui_cfg.base_url.empty()) ? ui_cfg.base_url
                                                    : state.base_url;
    transport.reset(
        new HttpTransport(effective_base_url, ui_cfg.token_provider));
    engine.reset(new SyncEngine(
        crypto.get(), transport.get(), CollectLocalBundle,
        ApplyBundleToLocal,
        [](const PersistedState& s) {
          AtomicWriteUtf8File(SyncStatePath(), SerializePersistedState(s),
                              /*keep_bak=*/true, /*restrict_owner=*/true);
        },
        [](const std::string& envelope_json) {
          // 远端冲突副本：密文信封原样落盘 + 仅当前用户 ACL。
          AtomicWriteUtf8File(ConflictCopyPath(), envelope_json,
                              /*keep_bak=*/true, /*restrict_owner=*/true);
        }));
    engine->SetMaterializeFn(MaterializeUploadedBundle);
    engine->SetLocalKeysPresentFn(LocalManagedKeysPresent);
    engine->SetConflictResolvedFn([] { DeleteConflictCopy(); });
    engine->RestoreState(state);
    if (effective_base_url != persisted_base_url) {
      engine->UpdateBaseUrl(effective_base_url);
    }
    // 启动即与当前登录账号对账：状态绑的是旧账号（或老文件无
    // account）时当场重置并要求重新确认，不等首次同步。
    if (ui_configured && ui_cfg.account_known) {
      engine->SetCurrentAccount(ui_cfg.account);
    }
    DrainPendingAccountLocked();
    RefreshSnapshotLocked();
    LogLineA("[ssh-sync] engine ready state=%s enabled=%d reconfirm=%d",
             SyncStateNameZh(engine->state()),
             engine->persisted().enabled ? 1 : 0,
             engine->needs_reconfirm() ? 1 : 0);
  }
};

GlobalSync& Global() {
  static GlobalSync g;
  return g;
}

}  // namespace

void SshSyncUiConfigure(const UiConfig& cfg) {
  GlobalSync& g = Global();
  std::lock_guard<std::mutex> lock(g.mutex);
  g.ui_cfg = cfg;
  g.ui_configured = true;
  // 重建引擎会清掉驻内存口令（析构 Lock）：仅进程启动时调用一次，
  // 登录态变化靠 token_provider 每次现取，不重复 Configure。
  g.engine.reset();
  g.transport.reset();
  g.pending_notify_ms.store(0);
  {
    std::lock_guard<std::mutex> account_lock(g.account_mu);
    g.has_pending_account = false;
    g.pending_account.clear();
  }
  {
    std::lock_guard<std::mutex> base_lock(g.base_url_mu);
    g.has_pending_base_url = false;
    g.pending_base_url.clear();
  }
  g.pending_cleanup_backups.store(false);
  g.EnsureEngine();
}

UiSnapshot SshSyncUiSnapshot() {
  GlobalSync& g = Global();
  std::lock_guard<std::mutex> lock(g.snap_mutex);
  return g.snapshot;
}

bool SshSyncUiSetAccount(const std::string& account) {
  GlobalSync& g = Global();
  std::unique_lock<std::mutex> lock(g.mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 后台同步进行中：记待对账账号；写完后二次 try_lock 闭合解锁临界窗口。
    {
      std::lock_guard<std::mutex> account_lock(g.account_mu);
      g.has_pending_account = true;
      g.pending_account = account;
    }
    if (lock.try_lock()) {
      g.EnsureEngine();
      g.DrainAllPendingLocked();
      g.UnlockAndCatchup(lock);
    }
    return SshSyncUiSnapshot().needs_reconfirm;
  }
  g.EnsureEngine();
  // 先丢弃队列里更早的旧 pending_account，禁止旧值倒流覆盖本次最新账号。
  {
    std::lock_guard<std::mutex> account_lock(g.account_mu);
    g.has_pending_account = false;
    g.pending_account.clear();
  }
  const bool needs_reconfirm = g.engine->SetCurrentAccount(account);
  g.DrainAllPendingLocked();
  g.UnlockAndCatchup(lock);
  if (needs_reconfirm) {
    LogLineA("[ssh-sync] account changed, sync needs reconfirm");
  }
  return needs_reconfirm;
}

void SshSyncNotifyLocalChanged(long long now_ms) {
  GlobalSync& g = Global();
  std::unique_lock<std::mutex> lock(g.mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 后台同步进行中：记待补通知（快照先标 dirty），写完后二次 try_lock。
    g.pending_notify_ms.store(now_ms);
    {
      std::lock_guard<std::mutex> snap_lock(g.snap_mutex);
      g.snapshot.dirty = true;
    }
    if (lock.try_lock()) {
      g.EnsureEngine();
      g.DrainAllPendingLocked();
      g.UnlockAndCatchup(lock);
    }
    return;
  }
  g.EnsureEngine();
  // 先清旧时间戳，防止更早的 pending_notify_ms 倒流覆写最新防抖截止时间。
  g.pending_notify_ms.store(0);
  g.DrainPendingAccountLocked();
  g.DrainPendingBaseUrlLocked();
  g.engine->NotifyLocalChanged(now_ms);
  g.DrainPendingCleanupLocked();
  g.UnlockAndCatchup(lock);
}

namespace {
// 长耗时引擎操作的统一包装（后台线程调用）：busy 标记进快照，
// 操作前后补记 UI 线程攒下的变更通知，结束后刷新快照并兜底补排。
template <typename Fn>
SyncError RunEngineOp(Fn&& fn) {
  GlobalSync& g = Global();
  std::unique_lock<std::mutex> lock(g.mutex);
  g.EnsureEngine();
  g.DrainAllPendingLocked();
  g.SetBusy(true);
  g.RefreshSnapshotLocked();
  const SyncError e = fn(g.engine.get());
  g.DrainAllPendingLocked();
  g.SetBusy(false);
  g.UnlockAndCatchup(lock);
  return e;
}
}  // namespace

SyncError SshSyncUiTick(long long now_ms) {
  const SyncError e =
      RunEngineOp([now_ms](SyncEngine* engine) { return engine->Tick(now_ms); });
  if (e != SyncError::Ok && e != SyncError::Disabled &&
      e != SyncError::Locked) {
    LogLineA("[ssh-sync] tick result=%s state=%s", SyncErrorName(e),
             SyncStateNameZh(SshSyncUiSnapshot().state));
  }
  return e;
}

SyncState SshSyncUiState() { return SshSyncUiSnapshot().state; }

SyncError SshSyncUiSetEnabled(bool enabled) {
  const SyncError e = RunEngineOp([enabled](SyncEngine* engine) {
    // 开启即确认绑定当前账号；待重新确认但账号未明/已变未对账
    // 时引擎拒绝开启，UI 据此提示重新确认而不是假装已开启。
    return engine->SetEnabled(enabled) ? SyncError::Ok
                                       : SyncError::Disabled;
  });
  LogLineA("[ssh-sync] enabled=%d result=%s", enabled ? 1 : 0,
           SyncErrorName(e));
  return e;
}

SyncError SshSyncUiUnlock(const std::string& passphrase) {
  return RunEngineOp([&passphrase](SyncEngine* engine) {
    return engine->Unlock(passphrase);
  });
}

SyncError SshSyncUiVerifyPassphrase(const std::string& candidate,
                                    bool* remote_exists) {
  const SyncError e = RunEngineOp([&candidate, remote_exists](
                                      SyncEngine* engine) {
    return engine->VerifyRemotePassphrase(candidate, remote_exists);
  });
  LogLineA("[ssh-sync] verify result=%s remote=%d", SyncErrorName(e),
           (remote_exists && *remote_exists) ? 1 : 0);
  return e;
}

void SshSyncUiLock() {
  GlobalSync& g = Global();
  std::unique_lock<std::mutex> lock(g.mutex);
  if (g.engine) {
    g.engine->Lock();  // 口令与冲突明文包清零
    g.DrainAllPendingLocked();
  }
  g.UnlockAndCatchup(lock);
  LogLineA("[ssh-sync] locked");
}

SyncError SshSyncUiSyncNow(long long now_ms) {
  const SyncError e = RunEngineOp(
      [now_ms](SyncEngine* engine) { return engine->SyncNow(now_ms); });
  LogLineA("[ssh-sync] sync result=%s state=%s", SyncErrorName(e),
           SyncStateNameZh(SshSyncUiSnapshot().state));
  return e;
}

SyncError SshSyncUiChangePassphrase(const std::string& new_passphrase,
                                    long long now_ms) {
  const SyncError e = RunEngineOp(
      [&new_passphrase, now_ms](SyncEngine* engine) {
        return engine->ChangePassphrase(new_passphrase, now_ms);
      });
  LogLineA("[ssh-sync] change_passphrase result=%s state=%s", SyncErrorName(e),
           SyncStateNameZh(SshSyncUiSnapshot().state));
  return e;
}

SyncError SshSyncUiPullNow(long long now_ms) {
  const SyncError e = RunEngineOp(
      [now_ms](SyncEngine* engine) { return engine->PullNow(now_ms); });
  LogLineA("[ssh-sync] pull result=%s state=%s", SyncErrorName(e),
           SyncStateNameZh(SshSyncUiSnapshot().state));
  return e;
}

SyncError SshSyncUiResolveConflict(ConflictStrategy strategy,
                                   long long now_ms) {
  const SyncError e = RunEngineOp([strategy, now_ms](SyncEngine* engine) {
    return engine->ResolveConflict(strategy, now_ms);
  });
  LogLineA("[ssh-sync] resolve result=%s state=%s", SyncErrorName(e),
           SyncStateNameZh(SshSyncUiSnapshot().state));
  return e;
}

std::string SshSyncUiLastMessage() { return SshSyncUiSnapshot().message; }

int SshSyncUiCleanupKeyBackups() {
  GlobalSync& g = Global();
  std::unique_lock<std::mutex> lock(g.mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 后台同步持锁（网络/KDF）：记待办由持锁线程补做；二次 try_lock 防漏排。
    g.pending_cleanup_backups.store(true);
    if (lock.try_lock()) {
      g.pending_cleanup_backups.store(false);
      const int deleted = CleanupKeyBackups();
      if (g.engine) g.DrainAllPendingLocked();
      g.UnlockAndCatchup(lock);
      LogLineA("[ssh-sync] key backups cleaned=%d", deleted);
      return deleted;
    }
    return -1;  // 已延后，由持锁线程补做
  }
  g.pending_cleanup_backups.store(false);
  const int deleted = CleanupKeyBackups();
  if (g.engine) g.DrainAllPendingLocked();
  g.UnlockAndCatchup(lock);
  LogLineA("[ssh-sync] key backups cleaned=%d", deleted);
  return deleted;
}

bool SshSyncUiReconfigureBaseUrl(const std::string& base_url,
                                 bool* out_deferred) {
  if (out_deferred) *out_deferred = false;
  if (base_url.empty()) return false;
  GlobalSync& g = Global();
  std::unique_lock<std::mutex> lock(g.mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 后台同步持锁（网络/KDF）：记待办由持锁线程补做；二次 try_lock 防漏排。
    {
      std::lock_guard<std::mutex> base_lock(g.base_url_mu);
      g.has_pending_base_url = true;
      g.pending_base_url = base_url;
    }
    if (lock.try_lock()) {
      std::string effective_url;
      {
        std::lock_guard<std::mutex> base_lock(g.base_url_mu);
        if (g.has_pending_base_url) {
          effective_url = std::move(g.pending_base_url);
          g.has_pending_base_url = false;
          g.pending_base_url.clear();
        }
      }
      const bool applied =
          !effective_url.empty() && g.ApplyBaseUrlLocked(effective_url);
      if (g.engine) g.DrainAllPendingLocked();
      g.UnlockAndCatchup(lock);
      return applied;
    }
    if (out_deferred) *out_deferred = true;
    return false;
  }
  // 先清旧 pending_base_url，禁止更早地址倒流覆盖本次最新地址。
  {
    std::lock_guard<std::mutex> base_lock(g.base_url_mu);
    g.has_pending_base_url = false;
    g.pending_base_url.clear();
  }
  const bool applied = g.ApplyBaseUrlLocked(base_url);
  if (g.engine) g.DrainAllPendingLocked();
  g.UnlockAndCatchup(lock);
  return applied;
}

#else  // !_WIN32：UI 挂点仅 Windows，Linux 测试直接用 SyncEngine

void SshSyncUiConfigure(const UiConfig&) {}
UiSnapshot SshSyncUiSnapshot() { return UiSnapshot{}; }
bool SshSyncUiSetAccount(const std::string&) { return false; }
void SshSyncNotifyLocalChanged(long long) {}
SyncError SshSyncUiTick(long long) { return SyncError::Disabled; }
SyncState SshSyncUiState() { return SyncState::Disabled; }
SyncError SshSyncUiSetEnabled(bool) { return SyncError::NotConfigured; }
SyncError SshSyncUiUnlock(const std::string&) {
  return SyncError::NotConfigured;
}
SyncError SshSyncUiVerifyPassphrase(const std::string&, bool* remote_exists) {
  if (remote_exists) *remote_exists = false;
  return SyncError::NotConfigured;
}
void SshSyncUiLock() {}
SyncError SshSyncUiSyncNow(long long) { return SyncError::NotConfigured; }
SyncError SshSyncUiChangePassphrase(const std::string&, long long) {
  return SyncError::NotConfigured;
}
SyncError SshSyncUiPullNow(long long) { return SyncError::NotConfigured; }
SyncError SshSyncUiResolveConflict(ConflictStrategy, long long) {
  return SyncError::NotConfigured;
}
std::string SshSyncUiLastMessage() { return {}; }
int SshSyncUiCleanupKeyBackups() { return 0; }
bool SshSyncUiReconfigureBaseUrl(const std::string&, bool* out_deferred) {
  if (out_deferred) *out_deferred = false;
  return false;
}

#endif  // _WIN32

}  // namespace sshsync
