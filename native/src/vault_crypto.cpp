#include "vault_crypto.h"

#include "paths_util.h"
#include "log.h"

#include "argon2.h"

#include <Windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {
// Argon2id time_cost 的合理上限。服务端下发值会被钳制到此范围内，
// 防止误配置（如把 PBKDF2 的迭代次数当 time_cost）导致 UI 线程长时间阻塞。
constexpr int kMaxArgon2TimeCost = 20;
}  // namespace

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

namespace {

constexpr char kPrefix[] = "v1:";
constexpr char kKeyCheckPlain[] = "desktidy-vault";

std::string Narrow(const std::wstring& ws) { return NarrowUtf8(ws); }
std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

std::string B64Encode(const BYTE* data, DWORD len) {
  DWORD out_len = 0;
  CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                       nullptr, &out_len);
  std::string out(out_len, '\0');
  CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                       out.data(), &out_len);
  while (!out.empty() && (out.back() == '\0' || out.back() == '\n' ||
                          out.back() == '\r')) {
    out.pop_back();
  }
  return out;
}

std::vector<BYTE> B64Decode(const std::string& s) {
  DWORD out_len = 0;
  CryptStringToBinaryA(s.c_str(), static_cast<DWORD>(s.size()),
                       CRYPT_STRING_BASE64, nullptr, &out_len, nullptr, nullptr);
  std::vector<BYTE> out(out_len);
  CryptStringToBinaryA(s.c_str(), static_cast<DWORD>(s.size()),
                       CRYPT_STRING_BASE64, out.data(), &out_len, nullptr,
                       nullptr);
  out.resize(out_len);
  return out;
}

struct AuthInfo {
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

std::mutex g_gcm_key_mutex;
BCRYPT_KEY_HANDLE g_gcm_hkey = nullptr;
std::vector<BYTE> g_gcm_cached_key;

bool GcmCrypt(bool encrypt, const std::vector<BYTE>& key,
              const BYTE* nonce, ULONG nonce_len, const BYTE* in, ULONG in_len,
              BYTE* tag, ULONG tag_len, std::vector<BYTE>* out) {
  // Process-wide AES-GCM provider (key-independent, immutable). Opening the
  // provider + setting GCM chaining mode per field was the dominant cost of a
  // 4N-field vault sync (N records × 4 fields).
  static BCRYPT_ALG_HANDLE alg = []() -> BCRYPT_ALG_HANDLE {
    BCRYPT_ALG_HANDLE a = nullptr;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) {
      return nullptr;
    }
    const wchar_t* mode = BCRYPT_CHAIN_MODE_GCM;
    if (BCryptSetProperty(
            a, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(mode)),
            static_cast<ULONG>((wcslen(mode) + 1) * sizeof(wchar_t)), 0) != 0) {
      BCryptCloseAlgorithmProvider(a, 0);
      return nullptr;
    }
    return a;
  }();
  if (!alg) {
    return false;
  }

  // Process-wide key-handle cache keyed by the last-used key bytes. Cleared on
  // logout/account switch via VaultCryptoClearKeyCache().
  std::lock_guard<std::mutex> lock(g_gcm_key_mutex);
  if (g_gcm_hkey == nullptr || g_gcm_cached_key != key) {
    if (g_gcm_hkey) {
      BCryptDestroyKey(g_gcm_hkey);
      g_gcm_hkey = nullptr;
    }
    if (!g_gcm_cached_key.empty()) {
      SecureZeroMemory(g_gcm_cached_key.data(), g_gcm_cached_key.size());
      g_gcm_cached_key.clear();
    }
    if (BCryptGenerateSymmetricKey(
            alg, &g_gcm_hkey, nullptr, 0, const_cast<PUCHAR>(key.data()),
            static_cast<ULONG>(key.size()), 0) != 0) {
      g_gcm_hkey = nullptr;
      return false;
    }
    g_gcm_cached_key = key;
  }
  AuthInfo info{};
  info.cbSize = sizeof(info);
  info.dwInfoVersion = 1;
  info.pbNonce = const_cast<PUCHAR>(nonce);
  info.cbNonce = nonce_len;
  info.pbTag = tag;
  info.cbTag = tag_len;
  info.cbData = in_len;
  out->assign(in_len ? in_len : 1, 0);
  ULONG out_len = 0;
  NTSTATUS st = 0;
  if (encrypt) {
    st = BCryptEncrypt(g_gcm_hkey, const_cast<PUCHAR>(in), in_len, &info,
                       nullptr, 0, out->data(),
                       static_cast<ULONG>(out->size()), &out_len, 0);
  } else {
    st = BCryptDecrypt(g_gcm_hkey, const_cast<PUCHAR>(in), in_len, &info,
                       nullptr, 0, out->data(),
                       static_cast<ULONG>(out->size()), &out_len, 0);
  }
  if (st != 0) {
    out->clear();
    return false;
  }
  out->resize(out_len);
  return true;
}

}  // namespace

std::vector<BYTE> VaultNewSalt(size_t n) {
  std::vector<BYTE> salt(n);
  if (n > 0 && BCryptGenRandom(nullptr, salt.data(), static_cast<ULONG>(n),
                               BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return {};
  }
  return salt;
}

std::string VaultBytesToHex(const std::vector<BYTE>& b) {
  static const char* hex = "0123456789abcdef";
  std::string o;
  o.reserve(b.size() * 2);
  for (BYTE c : b) {
    o.push_back(hex[c >> 4]);
    o.push_back(hex[c & 0xf]);
  }
  return o;
}

std::vector<BYTE> VaultHexToBytes(const std::string& hex) {
  std::vector<BYTE> out;
  if (hex.size() % 2) {
    return out;
  }
  auto nib = [](char c) -> int {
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
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    const int hi = nib(hex[i]);
    const int lo = nib(hex[i + 1]);
    if (hi < 0 || lo < 0) {
      return {};
    }
    out.push_back(static_cast<BYTE>((hi << 4) | lo));
  }
  return out;
}

bool VaultDeriveKey(const std::wstring& master_password,
                    const std::vector<BYTE>& salt, std::vector<BYTE>* key_out) {
  return VaultDeriveKeyEx(master_password, salt, kVaultKdfIterations, key_out);
}

bool VaultDeriveKeyEx(const std::wstring& master_password,
                      const std::vector<BYTE>& salt, int iterations,
                      std::vector<BYTE>* key_out) {
  return VaultDeriveKeyForAlgo(master_password, salt, iterations, L"pbkdf2",
                               key_out);
}

bool VaultDeriveKeyForAlgo(const std::wstring& master_password,
                           const std::vector<BYTE>& salt, int iterations,
                           const std::wstring& algo,
                           std::vector<BYTE>* key_out) {
  if (!key_out || salt.empty()) {
    return false;
  }
  std::string pw = Narrow(master_password);
  auto wipe_pw = [&]() {
    if (!pw.empty()) {
      SecureZeroMemory(pw.data(), pw.size());
      pw.clear();
    }
  };
  key_out->assign(kVaultKeyLen, 0);

  std::wstring a = algo;
  for (wchar_t& c : a) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  if (a.empty() || a == L"pbkdf2") {
    if (iterations <= 0) {
      iterations = kVaultKdfIterations;
    } else if (iterations < kVaultMinPbkdf2Iterations) {
      // 拒绝异常偏低的 PBKDF2 迭代次数，防止降级削弱派生强度。
      wipe_pw();
      key_out->clear();
      return false;
    }
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
      wipe_pw();
      return false;
    }
    const NTSTATUS st = BCryptDeriveKeyPBKDF2(
        alg, reinterpret_cast<PUCHAR>(pw.data()),
        static_cast<ULONG>(pw.size()), const_cast<PUCHAR>(salt.data()),
        static_cast<ULONG>(salt.size()), static_cast<ULONG>(iterations),
        key_out->data(), kVaultKeyLen, 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    wipe_pw();
    return st == 0;
  }
  if (a == L"argon2id") {
    // 必须使用调用方传入的 timeCost，而不是硬编码常量。
    //
    // 服务端在 vault_users.kdf_iterations 里下发 timeCost（见 star-nav 的
    // generateVaultKdfParams）。如果这里写死 kVaultArgon2TimeCost，一旦服务端
    // 调整参数，所有用户派生出的主密钥都会变，云端密文将永久无法解开。
    //
    // memory / parallelism 暂未随参数下发，沿用常量；将来若要一并下发，
    // 需同时扩展 Session 与 kdf 参数字段。
    // 上限保护：time_cost 直接来自服务端，若误下发 PBKDF2 级别的值
    // （如 600000），Argon2 会在 UI 线程跑上几分钟甚至卡死。
    // 合理范围取 1..20：低于 1 无意义，高于 20 已远超正常调参区间。
    uint32_t time_cost = static_cast<uint32_t>(kVaultArgon2TimeCost);
    if (iterations > 0) {
      time_cost = static_cast<uint32_t>(iterations);
      if (time_cost > kMaxArgon2TimeCost) {
        LogLine(L"Argon2id time_cost=%u 超出上限 %d，已钳制",
                iterations, kMaxArgon2TimeCost);
        time_cost = kMaxArgon2TimeCost;
      }
    }
    const int rc = argon2id_hash_raw(
        time_cost, static_cast<uint32_t>(kVaultArgon2MemoryKiB),
        static_cast<uint32_t>(kVaultArgon2Parallelism), pw.data(), pw.size(),
        salt.data(), salt.size(), key_out->data(), kVaultKeyLen);
    wipe_pw();
    return rc == ARGON2_OK;
  }
  wipe_pw();
  return false;
}

void VaultCryptoClearKeyCache() {
  std::lock_guard<std::mutex> lock(g_gcm_key_mutex);
  if (g_gcm_hkey) {
    BCryptDestroyKey(g_gcm_hkey);
    g_gcm_hkey = nullptr;
  }
  if (!g_gcm_cached_key.empty()) {
    SecureZeroMemory(g_gcm_cached_key.data(), g_gcm_cached_key.size());
    g_gcm_cached_key.clear();
  }
}

std::wstring VaultEncryptField(const std::wstring& plain,
                               const std::vector<BYTE>& key) {
  if (key.size() != kVaultKeyLen) {
    return {};
  }
  std::string utf8 = Narrow(plain);
  BYTE nonce[kVaultNonceLen] = {};
  if (BCryptGenRandom(nullptr, nonce, kVaultNonceLen,
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    if (!utf8.empty()) SecureZeroMemory(utf8.data(), utf8.size());
    return {};
  }
  BYTE tag[kVaultTagLen] = {};
  std::vector<BYTE> cipher;
  const bool ok = GcmCrypt(true, key, nonce, kVaultNonceLen,
                           reinterpret_cast<const BYTE*>(utf8.data()),
                           static_cast<ULONG>(utf8.size()), tag, kVaultTagLen,
                           &cipher);
  if (!utf8.empty()) SecureZeroMemory(utf8.data(), utf8.size());
  if (!ok) {
    return {};
  }
  std::vector<BYTE> packed;
  packed.insert(packed.end(), nonce, nonce + kVaultNonceLen);
  packed.insert(packed.end(), tag, tag + kVaultTagLen);
  packed.insert(packed.end(), cipher.begin(), cipher.end());
  return Widen(std::string(kPrefix) +
               B64Encode(packed.data(), static_cast<DWORD>(packed.size())));
}

std::wstring VaultDecryptField(const std::wstring& token,
                               const std::vector<BYTE>& key, bool* ok) {
  if (ok) *ok = false;
  if (key.size() != kVaultKeyLen) {
    return {};
  }
  const std::string t = Narrow(token);
  if (t.rfind(kPrefix, 0) != 0) {
    if (ok) *ok = true;
    return token;  // plaintext / enc_ver 0
  }
  const auto packed = B64Decode(t.substr(strlen(kPrefix)));
  if (packed.size() < kVaultNonceLen + kVaultTagLen) {
    return {};
  }
  const BYTE* nonce = packed.data();
  BYTE tag[kVaultTagLen];
  memcpy(tag, packed.data() + kVaultNonceLen, kVaultTagLen);
  const BYTE* cipher = packed.data() + kVaultNonceLen + kVaultTagLen;
  const ULONG cipher_len = static_cast<ULONG>(
      packed.size() - kVaultNonceLen - kVaultTagLen);
  std::vector<BYTE> plain;
  if (!GcmCrypt(false, key, nonce, kVaultNonceLen, cipher, cipher_len, tag,
                kVaultTagLen, &plain)) {
    return {};
  }
  if (ok) *ok = true;
  std::wstring res =
      Widen(std::string(reinterpret_cast<char*>(plain.data()), plain.size()));
  if (!plain.empty()) SecureZeroMemory(plain.data(), plain.size());
  return res;
}

std::wstring VaultMakeKeyCheck(const std::vector<BYTE>& key) {
  return VaultEncryptField(Widen(kKeyCheckPlain), key);
}

bool VaultVerifyKeyCheck(const std::wstring& key_check,
                         const std::vector<BYTE>& key) {
  // 必须为 "v1:" 密文，禁止明文 key_check 绕过主密码校验
  if (Narrow(key_check).rfind(kPrefix, 0) != 0) {
    return false;
  }
  const std::wstring plain = VaultDecryptField(key_check, key);
  return Narrow(plain) == kKeyCheckPlain;
}

std::string VaultBytesToB64(const std::vector<BYTE>& b) {
  return B64Encode(b.data(), static_cast<DWORD>(b.size()));
}

std::vector<BYTE> VaultB64ToBytes(const std::string& b64) {
  if (b64.empty()) {
    return {};
  }
  return B64Decode(b64);
}

std::vector<BYTE> VaultDecodeSalt(const std::string& s) {
  if (s.empty()) {
    return {};
  }
  // Base64 salt always carries '=' padding (16 bytes → 24 chars, ends "==");
  // legacy hex salt is pure [0-9a-f] of even length with no padding.
  if (s.find('=') == std::string::npos && (s.size() % 2) == 0) {
    const std::vector<BYTE> hex = VaultHexToBytes(s);
    if (!hex.empty() && hex.size() * 2 == s.size()) {
      return hex;
    }
  }
  return VaultB64ToBytes(s);
}
