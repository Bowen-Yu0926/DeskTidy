#pragma once

// deskTerm 私钥端到端加密同步（客户端）。协议规格见
// ~/workspace/desktidy_ssh_mockup/SYNC_PROTOCOL.md。
//
// 安全红线：明文私钥绝不上云。主机配置 + 私钥文件内容在本地打包后，
// 用「同步口令」（与 star-nav 登录密码分离，不上传、不落盘明文）
// 经 Argon2id 派生密钥、AES-256-GCM 加密，上传的只有密文信封。
// 登录 token 只做鉴权（Bearer），同步模块不持久化 token。
//
// 分层（与 ssh_core.h 同口径，纯逻辑可移植测试）：
// - 本头文件：打包/信封/版本向量/冲突合并/离线队列/状态机纯逻辑，
//   不依赖 Win32/OpenSSL，Linux 与 Windows 共用同一份代码。
// - ssh_sync.cpp：平台 crypto（Win BCrypt / Linux OpenSSL，均复用
//   仓库内 argon2 实现）、WinHTTP 传输、私钥落盘 ACL、状态文件、
//   UI 挂点。服务端接口暂缓，传输按规格假设实现，base URL 可配置。

#include "ssh_core.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sshsync {

// ---------------------------------------------------------------------------
// 上限与常量（与协议规格 §5/§7 一致）
// ---------------------------------------------------------------------------
constexpr size_t kMaxHosts = 512;
constexpr size_t kMaxKeyFiles = 64;
constexpr size_t kMaxKeyFileBytes = 256 * 1024;
constexpr size_t kMaxBundleBytes = 4 * 1024 * 1024;
constexpr size_t kMaxEnvelopeBytes = 8 * 1024 * 1024;
constexpr size_t kSaltBytes = 16;
constexpr size_t kNonceBytes = 12;
constexpr size_t kTagBytes = 16;
constexpr size_t kKeyBytes = 32;
constexpr size_t kMinPassphraseChars = 12;
constexpr char kBundleKeyPrefix[] = "bundle://keys/";

// 选私钥保存后的云端化动作判定（纯逻辑，UI 据此提示，绝不
// 静默假装已上传）。无同步开关：已登录+已设/输入同步口令
// （unlocked）即自动同步；未登录或未设口令明确仅本地并引导
// 登录/设口令。enabled 为存量字段，仅迁移判定用，不再是开关。
enum class KeyCloudAction {
  AutoUpload,      // 已登录+已解锁：防抖后自动加密上传
  NeedLogin,       // 未登录：仅本地
  NeedReconfirm,   // 换号待确认账号：输入口令确认后自动同步
  NeedUnlock,      // 已登录未设/未输入口令：仅本地，设口令后自动
};

inline KeyCloudAction EvaluateKeyCloudAction(bool logged_in, bool /*enabled*/,
                                             bool unlocked,
                                             bool needs_reconfirm) {
  if (!logged_in) return KeyCloudAction::NeedLogin;
  if (needs_reconfirm && !unlocked) return KeyCloudAction::NeedReconfirm;
  if (!unlocked) return KeyCloudAction::NeedUnlock;
  return KeyCloudAction::AutoUpload;
}

inline const char* KeyCloudActionName(KeyCloudAction action) {
  switch (action) {
    case KeyCloudAction::AutoUpload: return "auto_upload";
    case KeyCloudAction::NeedLogin: return "need_login";
    case KeyCloudAction::NeedReconfirm: return "need_reconfirm";
    case KeyCloudAction::NeedUnlock: return "need_unlock";
  }
  return "need_unlock";
}

// 敏感内存清零（volatile 写，防编译器优化掉）。
inline void SecureWipe(void* p, size_t n) {
  if (!p || n == 0) return;
  volatile unsigned char* v = static_cast<volatile unsigned char*>(p);
  for (size_t i = 0; i < n; ++i) v[i] = 0;
}
inline void SecureWipe(std::string* s) {
  if (s && !s->empty()) SecureWipe(s->data(), s->size());
  if (s) s->clear();
}
inline void SecureWipe(std::vector<uint8_t>* v) {
  if (v && !v->empty()) SecureWipe(v->data(), v->size());
  if (v) v->clear();
}

// ---------------------------------------------------------------------------
// SHA-256（纯逻辑实现：私钥清单完整性 + 同名判等，不依赖平台 crypto）
// ---------------------------------------------------------------------------
inline std::string Sha256Hex(const std::string& data) {
  static const uint32_t kK[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::string msg = data;
  const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8;
  msg.push_back(static_cast<char>(0x80));
  while (msg.size() % 64 != 56) msg.push_back('\0');
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<char>((bit_len >> (i * 8)) & 0xFF));
  }
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[64] = {};
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(
                  static_cast<unsigned char>(msg[off + i * 4]))
              << 24) |
             (static_cast<uint32_t>(
                  static_cast<unsigned char>(msg[off + i * 4 + 1]))
              << 16) |
             (static_cast<uint32_t>(
                  static_cast<unsigned char>(msg[off + i * 4 + 2]))
              << 8) |
             static_cast<uint32_t>(
                 static_cast<unsigned char>(msg[off + i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^
                          (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^
                          (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5],
             g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const uint32_t ch = (e & f) ^ (~e & g);
      const uint32_t t1 = hh + s1 + ch + kK[i] + w[i];
      const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  SecureWipe(&msg);
  static const char* hex = "0123456789abcdef";
  std::string out;
  for (uint32_t v : h) {
    for (int i = 7; i >= 0; --i) out.push_back(hex[(v >> (i * 4)) & 0xF]);
  }
  return out;
}

// ---------------------------------------------------------------------------
// 错误与状态（日志只记枚举名，绝不记口令/密文/私钥）
// ---------------------------------------------------------------------------
enum class SyncError {
  Ok,
  WrongPassphraseOrTampered,  // 错口令与篡改不可区分（GCM tag 失败）
  InvalidEnvelope,
  UnsupportedVersion,
  KdfTooWeak,
  TooLarge,
  InvalidBundle,
  Network,       // 离线/超时 → 进离线队列退避重试
  Unauthorized,  // token 失效 → 停自动重试，提示重新登录
  Conflict,      // revision 前置条件失败 / 版本向量并发
  ServerError,
  NotConfigured,
  Locked,    // 未输入同步口令
  Disabled,  // 自动同步开关关（默认）
  Permanent,  // 服务端永久 4xx（400/405/410/422 等）：停自动重试，
              // 明示检查服务地址/版本后手动同步，不进离线队列
};

inline const char* SyncErrorName(SyncError e) {
  switch (e) {
    case SyncError::Ok: return "Ok";
    case SyncError::WrongPassphraseOrTampered: return "WrongPassphraseOrTampered";
    case SyncError::InvalidEnvelope: return "InvalidEnvelope";
    case SyncError::UnsupportedVersion: return "UnsupportedVersion";
    case SyncError::KdfTooWeak: return "KdfTooWeak";
    case SyncError::TooLarge: return "TooLarge";
    case SyncError::InvalidBundle: return "InvalidBundle";
    case SyncError::Network: return "Network";
    case SyncError::Unauthorized: return "Unauthorized";
    case SyncError::Conflict: return "Conflict";
    case SyncError::ServerError: return "ServerError";
    case SyncError::NotConfigured: return "NotConfigured";
    case SyncError::Locked: return "Locked";
    case SyncError::Disabled: return "Disabled";
    case SyncError::Permanent: return "Permanent";
  }
  return "Unknown";
}

enum class SyncState {
  Disabled,  // 开关关（默认）
  Locked,    // 开关开但未解锁（无口令驻内存）
  Synced,    // 已同步
  Pending,   // 待同步（含离线队列、防抖等待、退避重试）
  Syncing,   // 同步中
  Conflict,  // 冲突（两份都保留，等用户选）
  Failed,    // 失败（鉴权/口令/超限等需人工处理）
};

inline const char* SyncStateNameZh(SyncState s) {
  switch (s) {
    case SyncState::Disabled: return "未开启";
    case SyncState::Locked: return "待解锁";
    case SyncState::Synced: return "已同步";
    case SyncState::Pending: return "待同步";
    case SyncState::Syncing: return "同步中";
    case SyncState::Conflict: return "冲突";
    case SyncState::Failed: return "失败";
  }
  return "未知";
}

// ---------------------------------------------------------------------------
// 版本向量
// ---------------------------------------------------------------------------
using VersionVector = std::map<std::string, uint64_t>;

inline bool IsValidDeviceId(const std::string& id) {
  if (id.size() != 32) return false;
  for (char c : id) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok) return false;
  }
  return true;
}

inline std::string SerializeVersionVector(const VersionVector& vv) {
  std::string out;
  for (const auto& kv : vv) {  // map 已按 device_id 升序
    if (!out.empty()) out += ",";
    out += kv.first + ":" + std::to_string(kv.second);
  }
  return out;
}

inline bool ParseVersionVector(const std::string& text, VersionVector* out) {
  VersionVector vv;
  if (text.empty()) {
    if (out) *out = vv;
    return true;
  }
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t comma = text.find(',', pos);
    const std::string item = text.substr(
        pos, comma == std::string::npos ? std::string::npos : comma - pos);
    const size_t colon = item.find(':');
    if (colon == std::string::npos) return false;
    const std::string dev = item.substr(0, colon);
    const std::string num = item.substr(colon + 1);
    if (!IsValidDeviceId(dev) || num.empty() || num.size() > 18) return false;
    uint64_t v = 0;
    for (char c : num) {
      if (c < '0' || c > '9') return false;
      v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (vv.count(dev)) return false;  // 重复设备条目
    vv[dev] = v;
    if (comma == std::string::npos) break;
    pos = comma + 1;
    if (pos >= text.size()) return false;  // 尾逗号
  }
  if (vv.size() > 64) return false;
  if (out) *out = std::move(vv);
  return true;
}

enum class VvRelation { Equal, Dominates, Dominated, Concurrent };

// a 相对 b：Dominates = a 逐项 ≥ b 且至少一项 >（a 较新）。
inline VvRelation CompareVersionVectors(const VersionVector& a,
                                        const VersionVector& b) {
  bool a_greater = false, b_greater = false;
  for (const auto& kv : a) {
    const auto it = b.find(kv.first);
    const uint64_t bv = it == b.end() ? 0 : it->second;
    if (kv.second > bv) a_greater = true;
    if (kv.second < bv) b_greater = true;
  }
  for (const auto& kv : b) {
    if (!a.count(kv.first) && kv.second > 0) b_greater = true;
  }
  if (a_greater && b_greater) return VvRelation::Concurrent;
  if (a_greater) return VvRelation::Dominates;
  if (b_greater) return VvRelation::Dominated;
  return VvRelation::Equal;
}

inline VersionVector MergeVersionVectors(const VersionVector& a,
                                         const VersionVector& b) {
  VersionVector out = a;
  for (const auto& kv : b) {
    out[kv.first] = std::max(out[kv.first], kv.second);
  }
  return out;
}

// ---------------------------------------------------------------------------
// 最小 JSON 字段提取（信封/元数据/状态文件专用；输入要么是自己生成的，
// 要么是服务端回的元数据——严格校验在各 Parse 函数里做，不做通用解析器）
// ---------------------------------------------------------------------------
namespace detail {

inline size_t SkipWs(const std::string& s, size_t i) {
  while (i < s.size() &&
         (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) {
    ++i;
  }
  return i;
}

// 词法感知的 JSON 顶层对象字段查找：跳过字符串字面量及其转义，
// 追踪 { / [ 嵌套深度，仅在当前对象顶层（depth == 1）匹配 "key" : value，
// 返回冒号后第一个非空白下标；找不到返回 npos。
inline size_t FindFieldValue(const std::string& json, const std::string& key) {
  size_t i = SkipWs(json, 0);
  if (i >= json.size() || json[i] != '{') return std::string::npos;
  int depth = 0;
  for (; i < json.size(); ++i) {
    const char c = json[i];
    if (c == '"') {
      const size_t str_start = i + 1;
      ++i;
      while (i < json.size()) {
        if (json[i] == '\\') {
          i += 2;
          continue;
        }
        if (json[i] == '"') break;
        ++i;
      }
      if (i >= json.size()) return std::string::npos;
      if (depth == 1 && (i - str_start) == key.size() &&
          json.compare(str_start, key.size(), key) == 0) {
        const size_t colon = SkipWs(json, i + 1);
        if (colon < json.size() && json[colon] == ':') {
          return SkipWs(json, colon + 1);
        }
      }
    } else if (c == '{' || c == '[') {
      ++depth;
    } else if (c == '}' || c == ']') {
      --depth;
      if (depth <= 0) break;
    }
  }
  return std::string::npos;
}

inline bool ExtractStringField(const std::string& json, const std::string& key,
                               std::string* out) {
  const size_t i = FindFieldValue(json, key);
  if (i == std::string::npos || i >= json.size() || json[i] != '"') {
    return false;
  }
  std::string result;
  for (size_t j = i + 1; j < json.size(); ++j) {
    const char c = json[j];
    if (c == '"') {
      if (out) *out = std::move(result);
      return true;
    }
    if (c == '\\') {
      if (j + 1 >= json.size()) return false;
      const char esc = json[++j];
      switch (esc) {
        case '"': result += '"'; break;
        case '\\': result += '\\'; break;
        case '/': result += '/'; break;
        case 'b': result += '\b'; break;
        case 'f': result += '\f'; break;
        case 'n': result += '\n'; break;
        case 'r': result += '\r'; break;
        case 't': result += '\t'; break;
        case 'u': {
          if (j + 4 >= json.size()) return false;
          uint32_t cp = 0;
          for (int k = 1; k <= 4; ++k) {
            const char hch = json[j + k];
            cp <<= 4;
            if (hch >= '0' && hch <= '9') cp += hch - '0';
            else if (hch >= 'a' && hch <= 'f') cp += hch - 'a' + 10;
            else if (hch >= 'A' && hch <= 'F') cp += hch - 'A' + 10;
            else return false;
          }
          j += 4;
          if (cp >= 0xD800 && cp <= 0xDBFF && j + 6 < json.size() &&
              json[j + 1] == '\\' && json[j + 2] == 'u') {
            uint32_t lo = 0;
            bool ok = true;
            for (int k = 3; k <= 6; ++k) {
              const char hch = json[j + k];
              lo <<= 4;
              if (hch >= '0' && hch <= '9') lo += hch - '0';
              else if (hch >= 'a' && hch <= 'f') lo += hch - 'a' + 10;
              else if (hch >= 'A' && hch <= 'F') lo += hch - 'A' + 10;
              else ok = false;
            }
            if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              j += 6;
            }
          }
          if (cp < 0x80) {
            result += static_cast<char>(cp);
          } else if (cp < 0x800) {
            result += static_cast<char>(0xC0 | (cp >> 6));
            result += static_cast<char>(0x80 | (cp & 0x3F));
          } else if (cp < 0x10000) {
            result += static_cast<char>(0xE0 | (cp >> 12));
            result += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (cp & 0x3F));
          } else {
            result += static_cast<char>(0xF0 | (cp >> 18));
            result += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            result += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (cp & 0x3F));
          }
          break;
        }
        default: return false;
      }
      continue;
    }
    if (static_cast<unsigned char>(c) < 0x20) return false;
    result += c;
  }
  return false;  // 未终止
}

inline bool ExtractIntField(const std::string& json, const std::string& key,
                            long long* out) {
  const size_t i = FindFieldValue(json, key);
  if (i == std::string::npos || i >= json.size()) return false;
  size_t j = i;
  bool neg = false;
  if (json[j] == '-') { neg = true; ++j; }
  if (j >= json.size() || json[j] < '0' || json[j] > '9') return false;
  long long v = 0;
  int digits = 0;
  while (j < json.size() && json[j] >= '0' && json[j] <= '9') {
    v = v * 10 + (json[j] - '0');
    ++j;
    if (++digits > 18) return false;
  }
  if (out) *out = neg ? -v : v;
  return true;
}

inline bool ExtractBoolField(const std::string& json, const std::string& key,
                             bool* out) {
  const size_t i = FindFieldValue(json, key);
  if (i == std::string::npos) return false;
  if (json.compare(i, 4, "true") == 0) {
    if (out) *out = true;
    return true;
  }
  if (json.compare(i, 5, "false") == 0) {
    if (out) *out = false;
    return true;
  }
  return false;
}

// 提取 "key":{...} 的对象原文（括号配平，尊重字符串与转义）。
inline bool ExtractObjectField(const std::string& json, const std::string& key,
                               std::string* out) {
  const size_t i = FindFieldValue(json, key);
  if (i == std::string::npos || i >= json.size() || json[i] != '{') {
    return false;
  }
  int depth = 0;
  bool in_str = false;
  for (size_t j = i; j < json.size(); ++j) {
    const char c = json[j];
    if (in_str) {
      if (c == '\\') ++j;
      else if (c == '"') in_str = false;
      continue;
    }
    if (c == '"') in_str = true;
    else if (c == '{') ++depth;
    else if (c == '}') {
      if (--depth == 0) {
        if (out) *out = json.substr(i, j - i + 1);
        return true;
      }
    }
  }
  return false;
}

// 提取 "key":[{...},{...}] 里每个对象原文。
inline bool ExtractArrayObjects(const std::string& json,
                                const std::string& key,
                                std::vector<std::string>* out,
                                size_t search_from = 0) {
  // search_from：跳过前面字段值里可能出现的同名字面量（如主机备注）。
  size_t i = std::string::npos;
  {
    const std::string needle = "\"" + key + "\"";
    size_t pos = search_from;
    while (true) {
      pos = json.find(needle, pos);
      if (pos == std::string::npos) break;
      const size_t colon = SkipWs(json, pos + needle.size());
      if (colon < json.size() && json[colon] == ':') {
        i = SkipWs(json, colon + 1);
        break;
      }
      pos += needle.size();
    }
  }
  if (i == std::string::npos || i >= json.size() || json[i] != '[') {
    return false;
  }
  std::vector<std::string> items;
  size_t j = SkipWs(json, i + 1);
  if (j < json.size() && json[j] == ']') {
    if (out) *out = items;
    return true;
  }
  while (j < json.size()) {
    if (json[j] != '{') return false;
    int depth = 0;
    bool in_str = false;
    size_t k = j;
    for (; k < json.size(); ++k) {
      const char c = json[k];
      if (in_str) {
        if (c == '\\') ++k;
        else if (c == '"') in_str = false;
        continue;
      }
      if (c == '"') in_str = true;
      else if (c == '{') ++depth;
      else if (c == '}') {
        if (--depth == 0) break;
      }
    }
    if (k >= json.size()) return false;
    items.push_back(json.substr(j, k - j + 1));
    j = SkipWs(json, k + 1);
    if (j < json.size() && json[j] == ',') {
      j = SkipWs(json, j + 1);
      continue;
    }
    if (j < json.size() && json[j] == ']') {
      if (out) *out = std::move(items);
      return true;
    }
    return false;
  }
  return false;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// 明文包（加密前仅存在于内存）：主机配置 + 私钥文件内容清单
// ---------------------------------------------------------------------------
struct KeyFile {
  std::string name;     // 包内相对名（清洗后，见 IsValidKeyName）
  std::string content;  // 私钥文件原始字节（敏感，用后清零）
};

struct Bundle {
  // store.hosts[].identity_file 为 "bundle://keys/<name>" 标记或空串，
  // 不携带源设备绝对路径。
  sshcore::StoreData store;
  std::vector<KeyFile> keys;
  // 入站包 store 无 tombstones 字段 = 旧版本设备上传：删除
  // 记录缺失，已删条目可能被旧包复活，引擎据此提示升级
  // 旧设备（本地采集/新包恒 false）。
  bool missing_tombstones = false;
};

inline void WipeBundle(Bundle* b) {
  if (!b) return;
  for (KeyFile& k : b->keys) SecureWipe(&k.content);
  b->keys.clear();
  b->store = sshcore::StoreData{};
}

// 包内私钥名：防路径穿越，只允许单段安全文件名。
inline bool IsValidKeyName(const std::string& name) {
  if (name.empty() || name.size() > 96) return false;
  if (name == "." || name == "..") return false;
  if (name.front() == '.' || name.front() == '-') return false;
  if (name.find("..") != std::string::npos) return false;
  for (unsigned char c : name) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                    c == '-';
    if (!ok) return false;
  }
  return true;
}

// 源文件名 → 包内名：取 basename、清洗非法字符、加内容哈希后缀防同名
// 不同钥互相覆盖。同一把钥在不同设备上得到同名（合并判等友好）。
inline std::string MakeBundleKeyName(const std::string& source_path,
                                     const std::string& content) {
  size_t slash = source_path.find_last_of("/\\");
  std::string base = slash == std::string::npos
                         ? source_path
                         : source_path.substr(slash + 1);
  std::string clean;
  for (unsigned char c : base) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                    c == '-';
    char ch = ok ? static_cast<char>(c) : '_';
    if (ch == '.' && !clean.empty() && clean.back() == '.') {
      ch = '_';  // 禁止出现 ".."，与 IsValidKeyName 校验一致
    }
    clean += ch;
  }
  while (!clean.empty() && (clean.front() == '.' || clean.front() == '-')) {
    clean.erase(clean.begin());
  }
  if (clean.empty()) clean = "key";
  const std::string sha8 = Sha256Hex(content).substr(0, 8);
  // 幂等剥离已有的托管后缀 "-<sha8>"，防止每次同步上传重复追加哈希导致
  // 文件名无限膨胀、破坏跨设备 HostContentEqual 判等并诱发虚假冲突。
  const std::string suffix = "-" + sha8;
  while (clean.size() > suffix.size() &&
         clean.compare(clean.size() - suffix.size(), suffix.size(), suffix) ==
             0) {
    clean.resize(clean.size() - suffix.size());
  }
  if (clean.empty()) clean = "key";
  if (clean.size() > 64) clean.resize(64);
  return clean + suffix;
}

// 入站包规范化（ParseBundle 解密后、ValidateBundle 前）：
// - 非 key 模式主机残留的 identity 标记清掉不拒包（旧设备/
//   换认证残留，argv 本就忽略它；拒整包会让同步永久卡死）；
// - 墓碑去重（同 kind+id 取 deleted_at 最大），重复墓碑
//   不再整包拒绝。
// id 字符集等硬校验仍在 ValidateBundle 整包拒绝。
inline void NormalizeBundle(Bundle* b) {
  for (sshcore::SshHost& h : b->store.hosts) {
    if (sshcore::EffectiveAuthMode(h) != "key") {
      h.identity_file.clear();
    }
  }
  // now=0：只去重+超限丢最旧，不按墙钟丢过期（过期裁决在
  // 合并/落盘 prune 按墙钟做，入站不擅自丢删除记录）。
  sshcore::PruneTombstones(&b->store.tombstones, 0);
}

inline bool ValidateBundle(const Bundle& b, std::string* err) {
  auto fail = [&](const char* msg) {
    if (err) *err = msg;
    return false;
  };
  if (b.store.hosts.size() > kMaxHosts) return fail("主机数量超上限");
  if (!sshcore::ValidateCommonCommands(b.store.commands).empty()) {
    return fail("常用命令不合法");  // i18n-exempt: pure engine status
  }
  if (b.keys.size() > kMaxKeyFiles) return fail("私钥文件数量超上限");
  if (b.store.tombstones.size() > sshcore::kMaxTombstones) {
    return fail("删除墓碑数量超上限");  // i18n-exempt: pure engine status
  }
  if (b.store.settings.preset.size() > 32 ||
      b.store.settings.font_family.size() > 128) {
    return fail("终端设置不合法");  // i18n-exempt: pure engine status
  }
  std::map<std::string, bool> names;
  size_t total = 0;
  for (const KeyFile& k : b.keys) {
    if (!IsValidKeyName(k.name)) return fail("私钥文件名不合法");  // i18n-exempt: pure engine status
    if (names.count(k.name)) return fail("私钥文件名重复");
    names[k.name] = true;
    if (k.content.empty() || k.content.size() > kMaxKeyFileBytes) {
      return fail("私钥文件大小不合法");
    }
    if (!sshcore::LooksLikePrivateKey(k.content)) {
      return fail("私钥文件内容不是私钥格式");  // i18n-exempt: pure engine status
    }
    total += k.content.size();
    if (total > kMaxBundleBytes) return fail("同步包超上限");
  }
  const std::string prefix = kBundleKeyPrefix;
  std::map<std::string, bool> host_ids;
  for (const sshcore::SshHost& h : b.store.hosts) {
    // 入站整机校验：id 非空唯一 + ValidateHost 全字段（auth/jump/
    // 转发/长度上限）。identity 是包内标记时以占位路径过校验，
    // 真实引用存在性在下方单独查。
    if (!sshcore::IsValidSyncId(h.id)) {
      return fail("主机 id 不合法");  // i18n-exempt: pure engine status
    }
    if (host_ids.count(h.id)) return fail("主机 id 重复");  // i18n-exempt: pure engine status
    host_ids[h.id] = true;
    if (h.local_forwards.size() > 2048 ||
        h.remote_forwards.size() > 2048 ||
        h.dynamic_forwards.size() > 2048 || h.jump.size() > 512) {
      return fail("主机转发/跳板配置过长");  // i18n-exempt: pure engine status
    }
    sshcore::SshHost probe = h;
    if (probe.identity_file.rfind(prefix, 0) == 0) {
      probe.identity_file = "bundle-key";
    }
    if (!sshcore::ValidateHost(probe).empty()) {
      return fail("主机配置不合法");  // i18n-exempt: pure engine status
    }
    if (h.identity_file.empty()) continue;
    if (h.identity_file.rfind(prefix, 0) != 0) {
      return fail("主机私钥引用不是包内标记");
    }
    if (!names.count(h.identity_file.substr(prefix.size()))) {
      return fail("主机引用的私钥不在包内");
    }
  }
  for (const sshcore::CommonCommand& c : b.store.commands) {
    if (!sshcore::IsValidSyncId(c.id)) {
      return fail("常用命令 id 不合法");  // i18n-exempt: pure engine status
    }
  }
  std::map<std::string, bool> tomb_keys;
  for (const sshcore::Tombstone& t : b.store.tombstones) {
    if (!sshcore::IsValidSyncId(t.id) || t.deleted_at < 0 ||
        (t.kind != "host" && t.kind != "command" && !t.kind.empty())) {
      return fail("删除墓碑不合法");  // i18n-exempt: pure engine status
    }
    const std::string key =
        (t.kind.empty() ? "host" : t.kind) + "\n" + t.id;
    if (tomb_keys.count(key)) {
      return fail("删除墓碑重复");  // i18n-exempt: pure engine status
    }
    tomb_keys[key] = true;
  }
  return true;
}

inline std::string SerializeBundle(const Bundle& b) {
  std::string out = "{\"magic\":\"desktidy-ssh-sync-bundle\",\"version\":1,";
  out += "\"store\":" + sshcore::SerializeStore(b.store) + ",\"keys\":[";
  bool first = true;
  for (const KeyFile& k : b.keys) {
    if (!first) out += ",";
    first = false;
    out += "{\"name\":\"" + sshcore::JsonEscapeUtf8(k.name) +
           "\",\"sha256\":\"" + Sha256Hex(k.content) +
           "\",\"content_b64\":\"" + sshcore::Base64Encode(k.content) +
           "\"}";
  }
  out += "]}";
  return out;
}

inline bool ParseBundle(const std::string& json, Bundle* out,
                        std::string* err) {
  auto fail = [&](const char* msg) {
    if (err) *err = msg;
    return false;
  };
  if (json.size() > kMaxBundleBytes + 1024 * 1024) return fail("同步包超上限");
  std::string magic;
  long long version = 0;
  if (!detail::ExtractStringField(json, "magic", &magic) ||
      magic != "desktidy-ssh-sync-bundle") {
    return fail("同步包标识不正确");
  }
  if (!detail::ExtractIntField(json, "version", &version) || version != 1) {
    return fail("同步包版本不支持");
  }
  std::string store_json;
  if (!detail::ExtractObjectField(json, "store", &store_json)) {
    return fail("同步包缺少主机配置");
  }
  Bundle b;
  bool had_tombstones = false;
  if (!sshcore::ParseStore(store_json, &b.store, 0, &had_tombstones)) {
    return fail("主机配置解析失败");
  }
  b.missing_tombstones = !had_tombstones;
  const size_t store_json_len = store_json.size();
  SecureWipe(&store_json);
  std::vector<std::string> key_objs;
  const size_t store_value_at = detail::FindFieldValue(json, "store");
  const size_t keys_search_from =
      store_value_at == std::string::npos
          ? 0
          : store_value_at + store_json_len;
  if (!detail::ExtractArrayObjects(json, "keys", &key_objs,
                                   keys_search_from)) {
    return fail("同步包缺少私钥清单");
  }
  for (std::string& obj : key_objs) {
    KeyFile k;
    std::string sha, b64;
    const bool ok = detail::ExtractStringField(obj, "name", &k.name) &&
                    detail::ExtractStringField(obj, "sha256", &sha) &&
                    detail::ExtractStringField(obj, "content_b64", &b64) &&
                    sshcore::Base64Decode(b64, &k.content);
    SecureWipe(&b64);
    SecureWipe(&obj);
    if (!ok) {
      WipeBundle(&b);
      return fail("私钥清单解析失败");
    }
    if (Sha256Hex(k.content) != sha) {
      SecureWipe(&k.content);
      WipeBundle(&b);
      return fail("私钥完整性校验失败");
    }
    b.keys.push_back(std::move(k));
  }
  NormalizeBundle(&b);
  if (!ValidateBundle(b, err)) {
    WipeBundle(&b);
    return false;
  }
  if (out) *out = std::move(b);
  return true;
}

// 主机内容判等（忽略 last_connected/updated_at 两个时间戳）。
inline bool HostContentEqual(const sshcore::SshHost& a,
                             const sshcore::SshHost& b) {
  return a.name == b.name && a.host == b.host && a.port == b.port &&
         a.user == b.user && a.auth_mode == b.auth_mode &&
         a.password == b.password &&
         a.identity_file == b.identity_file && a.jump == b.jump &&
         a.local_forwards == b.local_forwards &&
         a.remote_forwards == b.remote_forwards && a.group == b.group &&
         a.favorite == b.favorite && a.tags == b.tags &&
         a.dynamic_forwards == b.dynamic_forwards &&
         a.keepalive == b.keepalive &&
         a.auto_reconnect == b.auto_reconnect &&
         a.agent_forward == b.agent_forward &&
         a.upload_dir == b.upload_dir && a.note == b.note &&
         a.startup_commands == b.startup_commands &&
         a.startup_enabled == b.startup_enabled;
}

// 内容判等忽略名称（(cloud) 副本去重用：副本名 = 原名 +
// " (cloud)"，其余字段全同即同一份内容）。
inline bool HostContentEqualExceptName(const sshcore::SshHost& a,
                                       const sshcore::SshHost& b) {
  sshcore::SshHost copy = b;
  copy.name = a.name;
  return HostContentEqual(a, copy);
}
// UTF-8 码点数（字符数）：同步口令下限按字符计，防 4 个汉字（12 字节）绕过 12 字符要求。
inline size_t Utf8CodepointCount(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80) ++n;
  }
  return n;
}

inline std::string StripCloudSuffix(const std::string& name) {
  const std::string suffix = " (cloud)";
  if (name.size() > suffix.size() &&
      name.compare(name.size() - suffix.size(), suffix.size(),
                   suffix) == 0) {
    return name.substr(0, name.size() - suffix.size());
  }
  return name;
}
// 构造 "(cloud)" 冲突副本名：先按 UTF-8 码点边界截断原名留出后缀空间，
// 再拼接 " (cloud)"，避免超长原名被截碎后缀导致多轮合并去重失效。
inline std::string MakeCloudCopyName(const std::string& name,
                                     size_t max_bytes) {
  const std::string suffix = " (cloud)";
  if (max_bytes <= suffix.size()) return suffix.substr(0, max_bytes);
  std::string base = name;
  const size_t limit = max_bytes - suffix.size();
  if (base.size() > limit) {
    size_t cut = limit;
    while (cut > 0 &&
           (static_cast<unsigned char>(base[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    base.resize(cut);
  }
  return base + suffix;
}

// 冲突合并（保留两份的合并策略）：
// - 主机/命令按 id 并集，同 id 按 updated_at 编辑打戳裁决（绝不
//   用 last_connected，连接记录不能覆盖编辑）；打戳相同、或
//   相差 <120s（两设备时钟偏差内无法判定先后）且内容不同 =
//   保留两份（远端份换 id 标 (cloud)），不静默覆盖。旧数据
//   updated_at=0 同理走保留两份。(cloud) 副本按内容去重，
//   多轮合并/混跑不再增殖副本。入站未来戳先钳到 now+300s。
// - 删除墓碑按 deleted_at 裁决：新于对方 updated_at 才删，防
//   复活；墓碑并集合并、保留 180 天后清理。
// - 私钥按 name 并集，同名不同内容远端钥改名并修正引用。
// - 合并超限（主机/命令/私钥数）不静默丢弃：全量保留并经
//   merge_note 明示，ValidateBundle 随后拒绝，UI 引导先删减
//   再合并或改选保留本地/远端（Merge 不再永久不可用无提示）。
inline Bundle MergeBundles(const Bundle& local, const Bundle& remote_in,
                           const std::string& remote_device_id,
                           std::string* merge_note = nullptr,
                           long long now_sec = 0) {
  Bundle remote = remote_in;
  Bundle out = local;
  if (now_sec > 0) {
    for (sshcore::SshHost& h : out.store.hosts) {
      h.updated_at = sshcore::ClampFutureTimestamp(h.updated_at, now_sec);
    }
    for (sshcore::SshHost& h : remote.store.hosts) {
      h.updated_at = sshcore::ClampFutureTimestamp(h.updated_at, now_sec);
    }
    for (sshcore::CommonCommand& c : out.store.commands) {
      c.updated_at = sshcore::ClampFutureTimestamp(c.updated_at, now_sec);
    }
    for (sshcore::CommonCommand& c : remote.store.commands) {
      c.updated_at = sshcore::ClampFutureTimestamp(c.updated_at, now_sec);
    }
    for (sshcore::Tombstone& t : out.store.tombstones) {
      t.deleted_at = sshcore::ClampFutureTimestamp(t.deleted_at, now_sec);
    }
    for (sshcore::Tombstone& t : remote.store.tombstones) {
      t.deleted_at = sshcore::ClampFutureTimestamp(t.deleted_at, now_sec);
    }
  }
  std::map<std::string, size_t> key_index;  // name -> out.keys 下标
  for (size_t i = 0; i < out.keys.size(); ++i) key_index[out.keys[i].name] = i;
  std::map<std::string, std::string> remote_rename;  // 旧名 -> 合并后名
  for (const KeyFile& rk : remote.keys) {
    const auto it = key_index.find(rk.name);
    if (it == key_index.end()) {
      key_index[rk.name] = out.keys.size();
      out.keys.push_back(rk);
      remote_rename[rk.name] = rk.name;
    } else if (out.keys[it->second].content == rk.content) {
      remote_rename[rk.name] = rk.name;  // 同一把钥
    } else {
      const std::string tag = "-conflict-" + remote_device_id.substr(0, 8);
      auto make_name = [&](const std::string& extra) {
        const size_t max_base =
            (96 > tag.size() + extra.size()) ? (96 - tag.size() - extra.size())
                                             : 1;
        std::string stem = rk.name.substr(0, max_base);
        while (!stem.empty() && (stem.back() == '.' || stem.back() == '-')) {
          stem.pop_back();
        }
        if (stem.empty()) stem = "key";
        return stem + tag + extra;
      };
      int suffix = 2;
      std::string candidate = make_name("");
      while (key_index.count(candidate)) {
        candidate = make_name("-" + std::to_string(suffix++));
      }
      KeyFile copy = rk;
      copy.name = candidate;
      key_index[candidate] = out.keys.size();
      out.keys.push_back(std::move(copy));
      remote_rename[rk.name] = candidate;
    }
  }
  const std::string prefix = kBundleKeyPrefix;
  std::map<std::string, size_t> host_index;
  for (size_t i = 0; i < out.store.hosts.size(); ++i) {
    host_index[out.store.hosts[i].id] = i;
  }
  for (sshcore::SshHost rh : remote.store.hosts) {
    if (rh.identity_file.rfind(prefix, 0) == 0) {
      const std::string old = rh.identity_file.substr(prefix.size());
      const auto rn = remote_rename.find(old);
      if (rn != remote_rename.end()) rh.identity_file = prefix + rn->second;
    }
    const auto it = host_index.find(rh.id);
    if (it == host_index.end()) {
      // (cloud) 副本内容去重：远端带来的副本与本地已有条目
      // （原名或同名副本）内容全同则不重复添加，只并时间戳，
      // 防多轮合并副本增殖。
      bool deduped = false;
      if (StripCloudSuffix(rh.name) != rh.name) {
        for (sshcore::SshHost& eh : out.store.hosts) {
          if ((eh.name == rh.name ||
               eh.name == StripCloudSuffix(rh.name)) &&
              HostContentEqualExceptName(eh, rh)) {
            eh.last_connected =
                std::max(eh.last_connected, rh.last_connected);
            eh.updated_at = std::max(eh.updated_at, rh.updated_at);
            deduped = true;
            break;
          }
        }
      }
      if (deduped) continue;
      host_index[rh.id] = out.store.hosts.size();
      out.store.hosts.push_back(std::move(rh));
      continue;
    }
    sshcore::SshHost& lh = out.store.hosts[it->second];
    const long long host_diff = rh.updated_at > lh.updated_at
                                    ? rh.updated_at - lh.updated_at
                                    : lh.updated_at - rh.updated_at;
    const bool host_tie = lh.updated_at > 0 && rh.updated_at > 0 &&
                          host_diff < 120;
    if (HostContentEqual(lh, rh)) {
      lh.last_connected = std::max(lh.last_connected, rh.last_connected);
      lh.updated_at = std::max(lh.updated_at, rh.updated_at);
    } else if (rh.updated_at > lh.updated_at && !host_tie) {
      const long long last = std::max(lh.last_connected, rh.last_connected);
      lh = std::move(rh);
      lh.last_connected = last;
    } else if (rh.updated_at == lh.updated_at || host_tie) {
      const std::string cloud_name = MakeCloudCopyName(rh.name, 128);
      // 已有同内容 (cloud) 副本则不增殖（上轮合并已保留过）。
      bool has_copy = false;
      for (const sshcore::SshHost& eh : out.store.hosts) {
        if (eh.id != lh.id && eh.name == cloud_name &&
            HostContentEqualExceptName(eh, rh)) {
          has_copy = true;
          break;
        }
      }
      if (has_copy) continue;
      // 无法判定新旧：保留两份，远端份换 id 并标注来源。
      const std::string base_id =
          rh.id.substr(0, 40) + "-r" + remote_device_id.substr(0, 8);
      rh.id = base_id;
      for (int n = 2; host_index.count(rh.id); ++n) {
        rh.id = base_id + "-" + std::to_string(n);
      }
      rh.name = cloud_name;
      host_index[rh.id] = out.store.hosts.size();
      out.store.hosts.push_back(std::move(rh));
    }
    // rh.updated_at < lh.updated_at：本地编辑较新，远端旧份丢弃。
  }
  // 常用命令同口径：updated_at 裁决，平局内容不同保留两份。
  std::map<std::string, size_t> cmd_index;
  for (size_t i = 0; i < out.store.commands.size(); ++i) {
    cmd_index[out.store.commands[i].id] = i;
  }
  for (sshcore::CommonCommand rc : remote.store.commands) {
    const auto it = cmd_index.find(rc.id);
    if (it == cmd_index.end()) {
      bool deduped = false;
      if (StripCloudSuffix(rc.name) != rc.name) {
        for (sshcore::CommonCommand& ec : out.store.commands) {
          if ((ec.name == rc.name ||
               ec.name == StripCloudSuffix(rc.name)) &&
              ec.command == rc.command) {
            ec.updated_at = std::max(ec.updated_at, rc.updated_at);
            deduped = true;
            break;
          }
        }
      }
      if (deduped) continue;
      cmd_index[rc.id] = out.store.commands.size();
      out.store.commands.push_back(std::move(rc));
      continue;
    }
    sshcore::CommonCommand& lc = out.store.commands[it->second];
    const long long cmd_diff = rc.updated_at > lc.updated_at
                                   ? rc.updated_at - lc.updated_at
                                   : lc.updated_at - rc.updated_at;
    const bool cmd_tie =
        lc.updated_at > 0 && rc.updated_at > 0 && cmd_diff < 120;
    if (lc.name == rc.name && lc.command == rc.command) {
      lc.updated_at = std::max(lc.updated_at, rc.updated_at);
    } else if (rc.updated_at > lc.updated_at && !cmd_tie) {
      lc = std::move(rc);
    } else if (rc.updated_at == lc.updated_at || cmd_tie) {
      const std::string cloud_name =
          MakeCloudCopyName(rc.name, sshcore::kMaxCommonCommandNameBytes);
      bool has_copy = false;
      for (const sshcore::CommonCommand& ec : out.store.commands) {
        if (ec.id != lc.id && ec.name == cloud_name &&
            ec.command == rc.command) {
          has_copy = true;
          break;
        }
      }
      if (has_copy) continue;
      const std::string base_id =
          rc.id.substr(0, 40) + "-r" + remote_device_id.substr(0, 8);
      rc.id = base_id;
      for (int n = 2; cmd_index.count(rc.id); ++n) {
        rc.id = base_id + "-" + std::to_string(n);
      }
      rc.name = cloud_name;
      cmd_index[rc.id] = out.store.commands.size();
      out.store.commands.push_back(std::move(rc));
    }
  }
  // 墓碑并集（同 kind+id 取 deleted_at 最大），再按时间裁决
  // 删除并清理过期/已被更新编辑 supersede 的墓碑。
  std::map<std::string, sshcore::Tombstone> tombs;
  // 墓碑保留期以墙钟 now 为准，不被入站未来戳推后；now_sec=0
  // （旧调用/测试）才回退到包内最大时间戳。
  long long newest = now_sec;
  const bool wall_clock = now_sec > 0;
  auto add_tomb = [&](const sshcore::Tombstone& t) {
    if (t.id.empty()) return;
    const std::string kind = t.kind.empty() ? "host" : t.kind;
    const std::string key = kind + "\n" + t.id;
    const auto it = tombs.find(key);
    if (it == tombs.end() || t.deleted_at > it->second.deleted_at) {
      sshcore::Tombstone copy = t;
      copy.kind = kind;
      tombs[key] = copy;
    }
    if (!wall_clock) newest = std::max(newest, t.deleted_at);
  };
  for (const auto& t : local.store.tombstones) add_tomb(t);
  for (const auto& t : remote.store.tombstones) add_tomb(t);
  if (!wall_clock) {
    for (const auto& h : out.store.hosts) {
      newest = std::max(newest, h.updated_at);
    }
    for (const auto& c : out.store.commands) {
      newest = std::max(newest, c.updated_at);
    }
  }
  out.store.hosts.erase(
      std::remove_if(out.store.hosts.begin(), out.store.hosts.end(),
                     [&](const sshcore::SshHost& h) {
                       const auto it = tombs.find("host\n" + h.id);
                       return it != tombs.end() &&
                              it->second.deleted_at > h.updated_at;
                     }),
      out.store.hosts.end());
  // 墓碑删除主机后裁剪已无任何存活主机引用的孤儿私钥，防残留上传或撑爆上限。
  {
    std::map<std::string, bool> referenced_keys;
    const std::string key_prefix = kBundleKeyPrefix;
    for (const sshcore::SshHost& h : out.store.hosts) {
      if (h.identity_file.rfind(key_prefix, 0) == 0) {
        referenced_keys[h.identity_file.substr(key_prefix.size())] = true;
      }
    }
    std::vector<KeyFile> live_keys;
    live_keys.reserve(out.keys.size());
    for (KeyFile& k : out.keys) {
      if (referenced_keys.count(k.name)) {
        live_keys.push_back(std::move(k));
      } else {
        SecureWipe(&k.content);
      }
    }
    out.keys = std::move(live_keys);
  }
  out.store.commands.erase(
      std::remove_if(out.store.commands.begin(), out.store.commands.end(),
                     [&](const sshcore::CommonCommand& c) {
                       const auto it = tombs.find("command\n" + c.id);
                       return it != tombs.end() &&
                              it->second.deleted_at > c.updated_at;
                     }),
      out.store.commands.end());
  out.store.tombstones.clear();
  for (const auto& kv : tombs) {
    const sshcore::Tombstone& t = kv.second;
    if (newest > 0 &&
        t.deleted_at < newest - sshcore::kTombstoneRetentionSec) {
      continue;  // 超 180 天清理
    }
    // 条目仍在且编辑不旧于删除：墓碑已被 supersede，丢弃防误杀
    // 后续同 id 新建（id 随机生成，实际极罕见）。
    bool superseded = false;
    if (t.kind == "host") {
      for (const auto& h : out.store.hosts) {
        if (h.id == t.id && h.updated_at >= t.deleted_at) superseded = true;
      }
    } else {
      for (const auto& c : out.store.commands) {
        if (c.id == t.id && c.updated_at >= t.deleted_at) superseded = true;
      }
    }
    if (!superseded) out.store.tombstones.push_back(t);
  }
  // 合并后墓碑超限：丢最旧并经 merge_note 明示，不让合并
  // 因墓碑数整包失败自锁。
  const sshcore::TombstonePruneResult tomb_prune =
      sshcore::PruneTombstones(&out.store.tombstones, newest);
  if (merge_note) {
    std::string note;
    if (tomb_prune.dropped_oldest > 0) {
      note += "删除记录超过上限，已丢弃最旧的 " +  // i18n-exempt: pure engine status
              std::to_string(tomb_prune.dropped_oldest) +
              " 条（极旧的删除可能被旧设备复活，请升级旧设备）；";  // i18n-exempt: pure engine status
    }
    if (out.store.hosts.size() > kMaxHosts) {
      note += "合并后主机 " + std::to_string(out.store.hosts.size()) +  // i18n-exempt: pure engine status
              " 台，超过上限 " + std::to_string(kMaxHosts) + " 台；";  // i18n-exempt: pure engine status
    }
    if (out.store.commands.size() > sshcore::kMaxCommonCommands) {
      note += "合并后常用命令 " +  // i18n-exempt: pure engine status
              std::to_string(out.store.commands.size()) +
              " 条，超过上限 " +  // i18n-exempt: pure engine status
              std::to_string(sshcore::kMaxCommonCommands) + " 条；";  // i18n-exempt: pure engine status
    }
    if (out.keys.size() > kMaxKeyFiles) {
      note += "合并后私钥 " + std::to_string(out.keys.size()) +  // i18n-exempt: pure engine status
              " 把，超过上限 " + std::to_string(kMaxKeyFiles) + " 把；";  // i18n-exempt: pure engine status
    }
    if (out.store.hosts.size() > kMaxHosts ||
        out.store.commands.size() > sshcore::kMaxCommonCommands ||
        out.keys.size() > kMaxKeyFiles) {
      note += "请先删减后再合并，或改选保留本地/保留远端。";  // i18n-exempt: pure engine status
    }
    *merge_note = note;
  }
  return out;
}

// ---------------------------------------------------------------------------
// KDF 参数与信封
// ---------------------------------------------------------------------------
struct KdfParams {
  std::string algo = "argon2id";  // 本客户端恒写 argon2id
  int time_cost = 3;
  int memory_kib = 65536;  // 64 MiB，与 vault 现有参数同口径
  int parallelism = 2;
  int iterations = 600000;  // 仅 pbkdf2 解密兼容
};

// 接受下限防降级、上限防恶意参数耗尽资源（协议 §5）。
inline SyncError ValidateKdfParams(const KdfParams& k) {
  if (k.algo == "argon2id") {
    if (k.memory_kib < 19456 || k.time_cost < 2 || k.parallelism < 1) {
      return SyncError::KdfTooWeak;
    }
    if (k.memory_kib > 131072 || k.time_cost > 4 || k.parallelism > 4) {
      return SyncError::InvalidEnvelope;
    }
    return SyncError::Ok;
  }
  if (k.algo == "pbkdf2") {
    if (k.iterations < 600000) return SyncError::KdfTooWeak;
    if (k.iterations > 1200000) return SyncError::InvalidEnvelope;
    return SyncError::Ok;
  }
  return SyncError::UnsupportedVersion;
}

inline std::string KdfCanonical(const KdfParams& k) {
  if (k.algo == "pbkdf2") {
    return "pbkdf2:i=" + std::to_string(k.iterations);
  }
  return "argon2id:t=" + std::to_string(k.time_cost) +
         ",m=" + std::to_string(k.memory_kib) +
         ",p=" + std::to_string(k.parallelism);
}

struct EnvelopeMeta {
  KdfParams kdf;
  std::string device_id;
  VersionVector vv;
  long long updated_at = 0;  // unix 秒
};

// AAD 绑定全部明文字段：篡改任一字段 → GCM tag 失败（协议 §4.3）。
inline std::string EnvelopeAad(const EnvelopeMeta& meta,
                               const std::string& salt_b64,
                               const std::string& nonce_b64) {
  return "desktidy-ssh-sync/v1|kdf=" + KdfCanonical(meta.kdf) +
         "|salt=" + salt_b64 + "|nonce=" + nonce_b64 +
         "|device=" + meta.device_id +
         "|vv=" + SerializeVersionVector(meta.vv) +
         "|updated=" + std::to_string(meta.updated_at);
}

// 平台 crypto 接口（实现见 ssh_sync.cpp：Win BCrypt / Linux OpenSSL，
// Argon2id 均复用仓库内 third_party/argon2）。
struct ICrypto {
  virtual ~ICrypto() = default;
  virtual bool RandomBytes(size_t n, std::vector<uint8_t>* out) = 0;
  virtual bool DeriveKey(const std::string& passphrase,
                         const std::vector<uint8_t>& salt,
                         const KdfParams& kdf,
                         std::vector<uint8_t>* key_out) = 0;
  virtual bool AesGcmEncrypt(const std::vector<uint8_t>& key,
                             const std::vector<uint8_t>& nonce,
                             const std::string& plain, const std::string& aad,
                             std::string* cipher_out,
                             std::vector<uint8_t>* tag_out) = 0;
  virtual bool AesGcmDecrypt(const std::vector<uint8_t>& key,
                             const std::vector<uint8_t>& nonce,
                             const std::string& cipher,
                             const std::vector<uint8_t>& tag,
                             const std::string& aad,
                             std::string* plain_out) = 0;
};

std::unique_ptr<ICrypto> CreatePlatformCrypto();

inline std::string BytesToB64(const std::vector<uint8_t>& b) {
  return sshcore::Base64Encode(
      std::string(reinterpret_cast<const char*>(b.data()), b.size()));
}
inline bool B64ToBytes(const std::string& b64, std::vector<uint8_t>* out) {
  std::string raw;
  if (!sshcore::Base64Decode(b64, &raw)) return false;
  out->assign(raw.begin(), raw.end());
  SecureWipe(&raw);
  return true;
}

// 打包 + 加密 → 信封 JSON。passphrase 只进 KDF，不落盘不上传。
inline SyncError EncryptBundle(const Bundle& bundle,
                               const std::string& passphrase,
                               const EnvelopeMeta& meta, ICrypto* crypto,
                               std::string* envelope_json_out,
                               std::string* err) {
  auto fail = [&](SyncError e, const char* msg) {
    if (err) *err = msg;
    return e;
  };
  if (!crypto || !envelope_json_out) {
    return fail(SyncError::NotConfigured, "crypto 未就绪");
  }
  if (passphrase.size() < kMinPassphraseChars) {
    return fail(SyncError::Locked, "同步口令至少 12 个字符");
  }
  if (!IsValidDeviceId(meta.device_id)) {
    return fail(SyncError::NotConfigured, "device_id 不合法");
  }
  const SyncError kdf_err = ValidateKdfParams(meta.kdf);
  if (kdf_err != SyncError::Ok) return fail(kdf_err, "KDF 参数不合规");
  if (!ValidateBundle(bundle, err)) return SyncError::InvalidBundle;

  std::string plain = SerializeBundle(bundle);
  if (plain.size() > kMaxBundleBytes) {
    SecureWipe(&plain);
    return fail(SyncError::TooLarge, "同步包超上限");
  }
  std::vector<uint8_t> salt, nonce, key, tag;
  std::string cipher;
  SyncError result = SyncError::ServerError;
  if (crypto->RandomBytes(kSaltBytes, &salt) &&
      crypto->RandomBytes(kNonceBytes, &nonce) &&
      crypto->DeriveKey(passphrase, salt, meta.kdf, &key)) {
    const std::string salt_b64 = BytesToB64(salt);
    const std::string nonce_b64 = BytesToB64(nonce);
    const std::string aad = EnvelopeAad(meta, salt_b64, nonce_b64);
    if (crypto->AesGcmEncrypt(key, nonce, plain, aad, &cipher, &tag) &&
        tag.size() == kTagBytes) {
      std::string out = "{\"magic\":\"desktidy-ssh-sync\",\"version\":1,";
      out += "\"kdf\":{\"algo\":\"" + meta.kdf.algo + "\"";
      if (meta.kdf.algo == "pbkdf2") {
        out += ",\"iterations\":" + std::to_string(meta.kdf.iterations);
      } else {
        out += ",\"time\":" + std::to_string(meta.kdf.time_cost) +
               ",\"memory_kib\":" + std::to_string(meta.kdf.memory_kib) +
               ",\"parallelism\":" + std::to_string(meta.kdf.parallelism);
      }
      out += "},\"salt\":\"" + salt_b64 + "\",\"nonce\":\"" + nonce_b64 +
             "\",\"tag\":\"" + BytesToB64(tag) + "\",\"ciphertext\":\"" +
             sshcore::Base64Encode(cipher) + "\",\"device_id\":\"" +
             meta.device_id + "\",\"vv\":\"" +
             SerializeVersionVector(meta.vv) +
             "\",\"updated_at\":" + std::to_string(meta.updated_at) + "}";
      if (out.size() > kMaxEnvelopeBytes) {
        result = fail(SyncError::TooLarge, "信封超上限");
      } else {
        *envelope_json_out = std::move(out);
        result = SyncError::Ok;
      }
    }
  }
  SecureWipe(&plain);
  SecureWipe(&cipher);
  SecureWipe(&key);
  SecureWipe(&salt);
  SecureWipe(&nonce);
  SecureWipe(&tag);
  if (result != SyncError::Ok && err && err->empty()) *err = "加密失败";
  return result;
}

// 解析信封头（不解密）：供冲突判定先看 vv/device。
inline SyncError ParseEnvelopeMeta(const std::string& json,
                                   EnvelopeMeta* meta_out) {
  if (json.size() > kMaxEnvelopeBytes) return SyncError::TooLarge;
  std::string magic;
  long long version = 0;
  if (!detail::ExtractStringField(json, "magic", &magic) ||
      magic != "desktidy-ssh-sync") {
    return SyncError::InvalidEnvelope;
  }
  if (!detail::ExtractIntField(json, "version", &version)) {
    return SyncError::InvalidEnvelope;
  }
  if (version != 1) return SyncError::UnsupportedVersion;
  EnvelopeMeta meta;
  std::string kdf_obj;
  if (!detail::ExtractObjectField(json, "kdf", &kdf_obj) ||
      !detail::ExtractStringField(kdf_obj, "algo", &meta.kdf.algo)) {
    return SyncError::InvalidEnvelope;
  }
  long long v = 0;
  if (detail::ExtractIntField(kdf_obj, "time", &v)) {
    meta.kdf.time_cost = static_cast<int>(v);
  }
  if (detail::ExtractIntField(kdf_obj, "memory_kib", &v)) {
    meta.kdf.memory_kib = static_cast<int>(v);
  }
  if (detail::ExtractIntField(kdf_obj, "parallelism", &v)) {
    meta.kdf.parallelism = static_cast<int>(v);
  }
  if (detail::ExtractIntField(kdf_obj, "iterations", &v)) {
    meta.kdf.iterations = static_cast<int>(v);
  }
  const SyncError kdf_err = ValidateKdfParams(meta.kdf);
  if (kdf_err != SyncError::Ok) return kdf_err;
  std::string vv_text;
  if (!detail::ExtractStringField(json, "device_id", &meta.device_id) ||
      !IsValidDeviceId(meta.device_id) ||
      !detail::ExtractStringField(json, "vv", &vv_text) ||
      !ParseVersionVector(vv_text, &meta.vv) ||
      !detail::ExtractIntField(json, "updated_at", &meta.updated_at) ||
      meta.updated_at < 0) {
    return SyncError::InvalidEnvelope;
  }
  if (meta_out) *meta_out = std::move(meta);
  return SyncError::Ok;
}

// 解密信封 → 明文包。错口令/篡改统一 WrongPassphraseOrTampered。
inline SyncError DecryptEnvelope(const std::string& json,
                                 const std::string& passphrase,
                                 ICrypto* crypto, Bundle* bundle_out,
                                 EnvelopeMeta* meta_out, std::string* err) {
  auto fail = [&](SyncError e, const char* msg) {
    if (err) *err = msg;
    return e;
  };
  if (!crypto || !bundle_out) return fail(SyncError::NotConfigured, "crypto 未就绪");
  EnvelopeMeta meta;
  const SyncError meta_err = ParseEnvelopeMeta(json, &meta);
  if (meta_err != SyncError::Ok) return fail(meta_err, "信封头不合法");
  std::string salt_b64, nonce_b64, tag_b64, cipher_b64;
  if (!detail::ExtractStringField(json, "salt", &salt_b64) ||
      !detail::ExtractStringField(json, "nonce", &nonce_b64) ||
      !detail::ExtractStringField(json, "tag", &tag_b64) ||
      !detail::ExtractStringField(json, "ciphertext", &cipher_b64)) {
    return fail(SyncError::InvalidEnvelope, "信封字段缺失");
  }
  std::vector<uint8_t> salt, nonce, tag, key;
  std::string cipher, plain;
  SyncError result = SyncError::InvalidEnvelope;
  if (B64ToBytes(salt_b64, &salt) && B64ToBytes(nonce_b64, &nonce) &&
      B64ToBytes(tag_b64, &tag) && sshcore::Base64Decode(cipher_b64, &cipher)) {
    if (salt.size() < kSaltBytes || salt.size() > 32 ||
        nonce.size() != kNonceBytes || tag.size() != kTagBytes ||
        cipher.size() > kMaxBundleBytes) {
      result = fail(SyncError::InvalidEnvelope, "信封字段长度不合法");
    } else if (!crypto->DeriveKey(passphrase, salt, meta.kdf, &key)) {
      result = fail(SyncError::ServerError, "密钥派生失败");
    } else {
      const std::string aad = EnvelopeAad(meta, salt_b64, nonce_b64);
      if (!crypto->AesGcmDecrypt(key, nonce, cipher, tag, aad, &plain)) {
        result = fail(SyncError::WrongPassphraseOrTampered,
                      "同步口令不正确或云端数据已损坏");
      } else if (!ParseBundle(plain, bundle_out, err)) {
        result = SyncError::InvalidBundle;
      } else {
        if (meta_out) *meta_out = meta;
        result = SyncError::Ok;
      }
    }
  }
  SecureWipe(&cipher);
  SecureWipe(&plain);
  SecureWipe(&key);
  SecureWipe(&salt);
  SecureWipe(&nonce);
  SecureWipe(&tag);
  SecureWipe(&cipher_b64);
  return result;
}

// ---------------------------------------------------------------------------
// 传输层（服务端按规格假设；实现见 ssh_sync.cpp HttpTransport）
// ---------------------------------------------------------------------------
struct RemoteMeta {
  bool exists = false;
  std::string revision;  // 服务端不透明标识，If-Match 回传
  std::string device_id;
  VersionVector vv;
  long long updated_at = 0;
  long long size = 0;
};

struct ITransport {
  virtual ~ITransport() = default;
  // GET /ssh-sync/meta。无数据时 Ok 且 meta.exists=false。
  virtual SyncError ListMeta(RemoteMeta* meta_out) = 0;
  // GET /ssh-sync/blob。
  virtual SyncError Download(std::string* envelope_json_out,
                             RemoteMeta* meta_out) = 0;
  // PUT /ssh-sync/blob，base_revision 为空 = 首次上传（If-None-Match: *）。
  // 前置条件失败返回 Conflict。
  virtual SyncError Upload(const std::string& envelope_json,
                           const std::string& base_revision,
                           RemoteMeta* meta_out) = 0;
  // DELETE /ssh-sync/blob。
  virtual SyncError Delete(const std::string& base_revision) = 0;
};

// revision 字符集白名单：防拼入 If-Match 头时发生 CRLF/引号注入
// （服务端 revision 为 UUID/数字/短标识，JSON 与 ETag 回退共用本校验）。
inline bool IsValidRevision(const std::string& rev) {
  if (rev.empty() || rev.size() > 128) return false;
  for (char c : rev) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                    c == '.';
    if (!ok) return false;
  }
  return true;
}

// 解析服务端元数据 JSON（§3）。revision 可为字符串或数字，统一成字符串。
inline bool ParseRemoteMeta(const std::string& json, RemoteMeta* out) {
  RemoteMeta meta;
  meta.exists = true;
  if (!detail::ExtractStringField(json, "revision", &meta.revision)) {
    long long rev = 0;
    if (!detail::ExtractIntField(json, "revision", &rev)) return false;
    meta.revision = std::to_string(rev);
  }
  if (!IsValidRevision(meta.revision)) return false;
  std::string vv_text;
  // device_id/vv 必填：缺失即空 vv 会绕过冲突判定静默覆盖。
  if (!detail::ExtractStringField(json, "device_id", &meta.device_id) ||
      meta.device_id.empty() ||
      !detail::ExtractStringField(json, "vv", &vv_text) ||
      !ParseVersionVector(vv_text, &meta.vv) || meta.vv.empty()) {
    return false;
  }
  detail::ExtractIntField(json, "updated_at", &meta.updated_at);
  detail::ExtractIntField(json, "size", &meta.size);
  if (out) *out = std::move(meta);
  return true;
}

// ---------------------------------------------------------------------------
// 持久化状态（磁盘只存元数据：无口令、无明文包、无 token）
// ---------------------------------------------------------------------------
struct PersistedState {
  bool enabled = false;  // 自动同步开关，默认关
  std::string base_url = "https://chromhome.kdns.fr/api";
  std::string device_id;
  // 状态绑定的登录账号（star-nav login 原样保存、精确比较）。
  // vv/base_revision/dirty 只对这个账号有意义：换号后沿用会把旧
  // 账号的冲突判定与离线队列带进新账号，故换号必须重置（见
  // SyncEngine::SetCurrentAccount）。空 = 尚未绑定（全新状态，
  // 或换号/老文件待重新确认期间）。
  std::string account;
  // 待重新确认：换号或老状态文件无 account 时置位。置位期间
  // enabled 恒为 false、不自动上传；用户确认账号并输入口令
  // （或明确拉取恢复）后才绑定当前账号并清位。
  bool needs_reconfirm = false;
  VersionVector vv;               // 本地已知向量（含未上传的本地计数）
  std::string base_revision;      // 最后所知服务端 revision
  bool dirty = false;             // 离线队列：有未同步变更
  // 改同步口令已发起但结果未确认（上传响应可能丢失）：下次同步
  // 先核对云端 revision/试解密确认现行口令，绝不用旧口令直接
  // 覆盖云端新口令信封。持久化防进程重启丢失这个事实。
  bool passphrase_change_pending = false;
  // 改口令上传信封的 vv（上传前持久化）：reconcile 时只有云端
  // 信封 vv 与它完全相等才认定「我那次上传已落云」并采纳
  // 合并；不等 = 他端在改口令期间上传过，转冲突保留两份，
  // 绝不把他端更新合并进本地 vv 后静默覆盖。空 = 旧状态
  // 文件无此字段，按无法证明处理（revision 已变即转冲突）。
  VersionVector pending_upload_vv;
  long long queued_at_ms = 0;
  int attempts = 0;
  long long next_retry_ms = 0;
};

// 是否已有同步历史（老文件无 account 时据此判保守处理；全新
// 状态 enabled/dirty/vv/base_revision 皆空，无需重新确认）。
inline bool PersistedStateHasSyncHistory(const PersistedState& s) {
  return s.enabled || s.dirty || !s.vv.empty() || !s.base_revision.empty();
}

// 换号/来源不明状态重置：清掉只对旧账号有意义的向量、revision
// 与离线队列，关自动同步并要求重新确认。device_id/base_url 是
// 本机属性，保留。本地主机/私钥数据本身不动。
inline void ResetPersistedStateForAccountChange(PersistedState* s) {
  s->enabled = false;
  s->account.clear();
  s->needs_reconfirm = true;
  s->vv.clear();
  s->base_revision.clear();
  s->dirty = false;
  s->passphrase_change_pending = false;
  s->pending_upload_vv.clear();
  s->queued_at_ms = 0;
  s->attempts = 0;
  s->next_retry_ms = 0;
}

inline std::string SerializePersistedState(const PersistedState& s) {
  std::string out = "{\"version\":1,\"enabled\":";
  out += s.enabled ? "true" : "false";
  out += ",\"base_url\":\"" + sshcore::JsonEscapeUtf8(s.base_url) +
         "\",\"device_id\":\"" + s.device_id + "\",\"account\":\"" +
         sshcore::JsonEscapeUtf8(s.account) + "\",\"needs_reconfirm\":";
  out += s.needs_reconfirm ? "true" : "false";
  out += ",\"vv\":\"" + SerializeVersionVector(s.vv) +
         "\",\"base_revision\":\"" +
         sshcore::JsonEscapeUtf8(s.base_revision) + "\",\"dirty\":";
  out += s.dirty ? "true" : "false";
  out += ",\"passphrase_change_pending\":";
  out += s.passphrase_change_pending ? "true" : "false";
  out += ",\"pending_upload_vv\":\"" +
         SerializeVersionVector(s.pending_upload_vv) + "\"";
  out += ",\"queued_at_ms\":" + std::to_string(s.queued_at_ms) +
         ",\"attempts\":" + std::to_string(s.attempts) +
         ",\"next_retry_ms\":" + std::to_string(s.next_retry_ms) + "}";
  return out;
}

inline bool ParsePersistedState(const std::string& json, PersistedState* out) {
  PersistedState s;
  std::string vv_text;
  long long v = 0;
  detail::ExtractBoolField(json, "enabled", &s.enabled);
  detail::ExtractStringField(json, "base_url", &s.base_url);
  detail::ExtractStringField(json, "device_id", &s.device_id);
  const bool has_account_field =
      detail::ExtractStringField(json, "account", &s.account);
  detail::ExtractBoolField(json, "needs_reconfirm", &s.needs_reconfirm);
  if (detail::ExtractStringField(json, "vv", &vv_text) &&
      !ParseVersionVector(vv_text, &s.vv)) {
    return false;
  }
  detail::ExtractStringField(json, "base_revision", &s.base_revision);
  detail::ExtractBoolField(json, "dirty", &s.dirty);
  detail::ExtractBoolField(json, "passphrase_change_pending",
                           &s.passphrase_change_pending);
  {
    std::string pending_vv_text;
    if (detail::ExtractStringField(json, "pending_upload_vv",
                                   &pending_vv_text) &&
        !ParseVersionVector(pending_vv_text, &s.pending_upload_vv)) {
      return false;
    }
  }
  if (detail::ExtractIntField(json, "queued_at_ms", &v)) s.queued_at_ms = v;
  if (detail::ExtractIntField(json, "attempts", &v)) {
    s.attempts = static_cast<int>(std::max<long long>(0, std::min<long long>(v, 1000)));
  }
  if (detail::ExtractIntField(json, "next_retry_ms", &v)) s.next_retry_ms = v;
  if (!has_account_field && PersistedStateHasSyncHistory(s)) {
    // 老状态文件（无 account 字段）已有同步历史：无法证明这份
    // vv/base_revision/dirty 属于当前登录账号，保守重置并要求
    // 重新确认，确认后才绑定当前账号。无历史的老文件等同全新
    // 状态，不打扰用户。
    ResetPersistedStateForAccountChange(&s);
  } else if (s.needs_reconfirm) {
    // 待确认期间的不变量：自动同步关、旧向量/revision 不得复活
    // （dirty 可保留——那是换号后本地新变更的队列，确认开启时
    // 会走冲突保留两份/上传，不会静默覆盖云端）。
    s.enabled = false;
    s.vv.clear();
    s.base_revision.clear();
  }
  if (out) *out = std::move(s);
  return true;
}

// ---------------------------------------------------------------------------
// 同步引擎：状态机 + 防抖 + 离线队列 + 冲突保留两份。
// 时间由调用方注入（毫秒），便于测试与 UI 定时器驱动。
// ---------------------------------------------------------------------------
enum class ConflictStrategy { Merge, KeepLocal, KeepRemote };

class SyncEngine {
 public:
  struct Config {
    long long debounce_ms = 5000;      // 变更防抖 5 秒
    long long backoff_base_ms = 5000;  // 离线退避起点
    long long backoff_cap_ms = 5 * 60 * 1000;
    KdfParams kdf;                     // 上传用 KDF（恒 argon2id）
  };
  // 采集本地包（平台层读私钥文件）；失败 err 给可展示原因（不含私钥内容）。
  using CollectFn = std::function<bool(Bundle* out, std::string* err)>;
  // 应用远端/合并包到本地（平台层写私钥 + ACL + 主机库）。
  // keep_both_backup=true 时平台层先备份将被覆盖的本地私钥文件。
  using ApplyFn =
      std::function<bool(const Bundle& bundle, bool keep_both_backup,
                         std::string* err)>;
  using PersistFn = std::function<void(const PersistedState& state)>;
  // 上传成功后把包内私钥落本地托管目录（受限 ACL）并把主机
  // identity_file 改指托管副本：之后连接不再依赖用户原选的
  // 本地路径（原文件移动/删除也不影响），下次打开优先云端。
  using MaterializeFn =
      std::function<bool(const Bundle& bundle, std::string* err)>;
  // 本地被主机引用的私钥文件是否齐全（存在/非空/可读/私钥格式）。
  // vv 与云端相等且本地干净时核对：托管副本被删（或整个
  // ssh_keys\ 被清）时版本向量看不出缺失，不查就会误报
  // 「已同步」且连接静默回退密码。缺失返回 false，err 给
  // 可展示原因（主机名，不含私钥内容），引擎自动拉取重建。
  using LocalKeysPresentFn = std::function<bool(std::string* err)>;
  // 冲突副本落盘（远端密文信封原样存，平台层加仅当前用户 ACL）。
  using ConflictCopyFn = std::function<void(const std::string& envelope_json)>;

  SyncEngine(ICrypto* crypto, ITransport* transport, CollectFn collect,
             ApplyFn apply, PersistFn persist,
             ConflictCopyFn conflict_copy = nullptr)
      : crypto_(crypto),
        transport_(transport),
        collect_(std::move(collect)),
        apply_(std::move(apply)),
        persist_(std::move(persist)),
        conflict_copy_(std::move(conflict_copy)) {}

  ~SyncEngine() { Lock(); }

  void SetConfig(const Config& cfg) { cfg_ = cfg; }
  // api_base 变化时换传输层（保留驻内存口令与状态，不重建引擎）。
  void SetTransport(ITransport* transport) { transport_ = transport; }
  // 同步服务地址变化 = 换源：旧源的 vv/base_revision 对新源
  // 无意义，沿用可能把本地包静默覆盖新源云端数据。已有同步
  // 历史时置 needs_reconfirm、关自动同步、清 base_revision
  // 与 vv（与换号同口径），用户确认账号+口令后走冲突核对；
  // 全新状态只更新地址不打扰。
  void UpdateBaseUrl(const std::string& base_url) {
    if (state_.base_url == base_url) return;
    state_.base_url = base_url;
    if (PersistedStateHasSyncHistory(state_) || !state_.account.empty()) {
      state_.enabled = false;
      state_.needs_reconfirm = true;
      state_.base_revision.clear();
      state_.vv.clear();
      state_.passphrase_change_pending = false;
      state_.pending_upload_vv.clear();
      last_message_ =
          "同步服务地址已变更，已暂停自动同步。请确认账号无误后"  // i18n-exempt: pure engine status
          "输入同步口令重新确认，确认后将与新地址云端核对"  // i18n-exempt: pure engine status
          "（有差异会保留两份供选择，不会静默覆盖）。";  // i18n-exempt: pure engine status
    }
    Persist();
    RefreshState();
  }
  void SetMaterializeFn(MaterializeFn fn) {
    materialize_ = std::move(fn);
  }
  void SetLocalKeysPresentFn(LocalKeysPresentFn fn) {
    local_keys_present_ = std::move(fn);
  }
  // 冲突解决成功后清理平台层冲突副本（密文信封 + .bak），
  // 不让冲突副本无限滞留磁盘。
  using ConflictResolvedFn = std::function<void()>;
  void SetConflictResolvedFn(ConflictResolvedFn fn) {
    conflict_resolved_ = std::move(fn);
  }
  // 启动/解锁后待与云端核对一次（本地干净也要查：其他设备
  // 可能已上传新私钥，下次打开优先读云端新版）。
  bool cloud_check_pending() const { return cloud_check_pending_; }
  // 存量迁移：旧版关过开关但已设过口令（有同步历史/已绑账号）
  // 者本次启动视为自动同步开启，UI 一次性提示；从未设口令
  // （无历史无绑定）不自动开启，等用户设口令。
  bool migrated_auto_sync() const { return migrated_auto_sync_; }
  void RestoreState(const PersistedState& s) {
    state_ = s;
    if (state_.needs_reconfirm) {
      state_.enabled = false;  // 待确认期间不自动上传
      last_message_ = kReconfirmMessage;
    } else if (!state_.enabled &&
               (!state_.vv.empty() || !state_.base_revision.empty() ||
                !state_.account.empty())) {
      state_.enabled = true;
      migrated_auto_sync_ = true;
      Persist();
    }
    cloud_check_pending_ = state_.enabled;
    RefreshState();
  }
  const PersistedState& persisted() const { return state_; }
  SyncState state() const { return sync_state_; }
  SyncError last_error() const { return last_error_; }
  const std::string& last_error_message() const { return last_message_; }
  uint64_t event_seq() const { return event_seq_; }
  uint64_t disk_apply_seq() const { return disk_apply_seq_; }
  bool unlocked() const { return !passphrase_.empty(); }
  bool HasConflict() const { return sync_state_ == SyncState::Conflict; }
  bool needs_reconfirm() const { return state_.needs_reconfirm; }

  static constexpr const char* kReconfirmMessage =
      "同步状态尚未绑定当前账号，不会自动上传。"  // i18n-exempt: pure engine status
      "请确认账号无误后输入同步口令，确认后即自动同步；"  // i18n-exempt: pure engine status
      "或从云端拉取恢复。";

  // 登录账号对账（UI 层在启动/登录/登出/换号及每个同步操作前
  // 调用；account 为空 = 已登出）。返回是否处于待重新确认。
  // - 同一账号：不重置，vv/base_revision/dirty/开关原样保留。
  // - 换号，或未绑定状态已有同步历史（老文件）：重置
  //   vv/base_revision/dirty/离线队列、关自动同步、清驻内存口令
  //   与冲突明文包，置 needs_reconfirm 等用户重新确认。
  // - 登出：保留绑定状态（同账号再登录可续传），只清口令与
  //   冲突明文包（既有口径）。
  // - 全新未绑定且无历史：不打扰，首次开启时绑定。
  bool SetCurrentAccount(const std::string& account) {
    const bool account_changed = current_account_known_ &&
                                 !current_account_.empty() &&
                                 current_account_ != account;
    current_account_ = account;
    current_account_known_ = true;
    if (account.empty()) {
      Lock();
      return state_.needs_reconfirm;
    }
    if (account_changed) {
      // 即使状态尚无历史，驻内存口令也是为旧账号输入的，先清掉。
      Lock();
    }
    if (state_.needs_reconfirm) {
      // 已在待确认（可能在待确认期间又换号）：状态早已重置，
      // 只更新当前账号，等用户对这个账号确认。
      state_.enabled = false;
      last_message_ = kReconfirmMessage;
      RefreshState();
      return true;
    }
    if (state_.account == account) return false;  // 同一账号不重置
    if (state_.account.empty() && !PersistedStateHasSyncHistory(state_)) {
      return false;  // 全新状态，首次开启/拉取时绑定
    }
    ResetPersistedStateForAccountChange(&state_);
    due_ms_ = 0;
    pending_bind_on_resolve_ = false;
    Lock();  // 清旧账号口令与冲突明文包，防串号解决冲突
    last_error_ = SyncError::Disabled;
    last_message_ = kReconfirmMessage;
    Persist();
    RefreshState();
    return true;
  }

  // 开关自动同步。开启即用户对当前账号的明确确认：待重新确认
  // 时绑定当前账号并清位；全新状态首次开启同样绑定。返回是否
  // 生效——未登录、或账号已变但尚未对账重置时拒绝开启（先走
  // SetCurrentAccount 重置并让 UI 提示，再由用户重新确认），
  // 绝不在一次点击里静默把旧状态带进新账号。
  bool SetEnabled(bool enabled) {
    if (!enabled) {
      // 关开关不清 dirty/needs_reconfirm/绑定：重新开启后仍能补传。
      state_.enabled = false;
      Persist();
      RefreshState();
      return true;
    }
    if (current_account_known_ && current_account_.empty()) {
      last_error_ = SyncError::Unauthorized;
      last_message_ = "请先登录账号，再设置同步口令";  // i18n-exempt: pure engine status
      RefreshState();
      return false;
    }
    if (!state_.needs_reconfirm && !state_.account.empty() &&
        current_account_known_ && state_.account != current_account_) {
      SetCurrentAccount(current_account_);  // 先重置并提示重新确认
      return false;
    }
    if (state_.needs_reconfirm) {
      if (!current_account_known_ || current_account_.empty()) {
        last_error_ = SyncError::Disabled;
        last_message_ = kReconfirmMessage;
        RefreshState();
        return false;
      }
      state_.account = current_account_;
      state_.needs_reconfirm = false;
      // 本地数据来源账号不明：标 dirty 强制与云端核对——云端有
      // 数据走冲突保留两份等用户选，云端无数据才上传本地，
      // 既不静默覆盖云端，也不因 dirty 被重置而漏传本地。
      if (!state_.dirty) state_.queued_at_ms = 0;
      state_.dirty = true;
      due_ms_ = 0;
    } else if (state_.account.empty() && current_account_known_ &&
               !current_account_.empty()) {
      state_.account = current_account_;  // 首次开启绑定当前账号
    }
    state_.enabled = true;
    cloud_check_pending_ = true;  // 开启后先与云端核对再谈已同步
    Persist();
    RefreshState();
    return true;
  }

  // 输入同步口令解锁（仅驻内存）。无同步开关：已登录+输入
  // 口令即自动同步——绑定当前账号、开启、待查云端。待重新
  // 确认时这次输入即用户对当前账号的确认（账号页已明示账号），
  // 本地标 dirty 强制与云端核对走冲突保护，不静默覆盖。
  // 不校验对错——校验发生在解密远端信封时；云端无数据时
  // 口令即新口令（UI 已二次确认）。
  SyncError Unlock(const std::string& passphrase) {
    if (Utf8CodepointCount(passphrase) < kMinPassphraseChars) {
      return Fail(SyncError::Locked, "同步口令至少 12 个字符");
    }
    if (current_account_known_ && current_account_.empty()) {
      return Fail(SyncError::Unauthorized, "请先登录账号，再设置同步口令");  // i18n-exempt: pure engine status
    }
    if (!state_.needs_reconfirm && current_account_known_ &&
        !current_account_.empty() && state_.account != current_account_ &&
        (!state_.account.empty() ||
         PersistedStateHasSyncHistory(state_))) {
      // 账号已变但尚未对账：先重置旧状态并提示重新确认，口令
      // 不驻留，用户看清当前账号后重新输入。
      SetCurrentAccount(current_account_);
      return Fail(SyncError::Disabled, kReconfirmMessage);
    }
    SecureWipe(&passphrase_);
    passphrase_ = passphrase;
    if (current_account_known_ && !current_account_.empty()) {
      if (state_.needs_reconfirm) {
        state_.needs_reconfirm = false;
        if (!state_.dirty) state_.queued_at_ms = 0;
        state_.dirty = true;  // 来源不明：先核对/冲突，不静默覆盖
        reconfirm_dirty_ = true;  // 但不挡用户明确拉取恢复
        due_ms_ = 0;
      }
      if (state_.vv.empty() && state_.base_revision.empty() &&
          !state_.dirty && collect_) {
        // 首次绑定且本地已有数据（同步上线前的主机/命令等）：
        // 标 dirty 走冲突核对，云端已有数据时不静默覆盖本地。
        Bundle local;
        std::string collect_err;
        if (collect_(&local, &collect_err) &&
            (!local.store.hosts.empty() ||
             !local.store.commands.empty())) {
          state_.dirty = true;
          reconfirm_dirty_ = true;  // 不挡用户明确拉取恢复
        }
        WipeBundle(&local);
      }
      state_.account = current_account_;
      state_.enabled = true;  // 登录+口令即自动同步，无开关
      cloud_check_pending_ = true;
      Persist();
    }
    if (sync_state_ != SyncState::Failed &&
        sync_state_ != SyncState::Conflict) {
      last_error_ = SyncError::Ok;
      last_message_.clear();
    }
    RefreshState();
    return SyncError::Ok;
  }

  void Lock() {
    SecureWipe(&passphrase_);
    WipeBundle(&conflict_local_);
    WipeBundle(&conflict_remote_);
    SecureWipe(&conflict_envelope_);
    has_conflict_bundles_ = false;
    RefreshState();
  }

  // 本地主机/私钥变更通知：标记 dirty + 防抖到期时间，持久化队列。
  void NotifyLocalChanged(long long now_ms) {
    if (!state_.needs_reconfirm && current_account_known_ &&
        !current_account_.empty() && state_.account != current_account_ &&
        (!state_.account.empty() ||
         PersistedStateHasSyncHistory(state_))) {
      // 换号后首个本地变更：先重置旧账号状态，再把这次变更记
      // 进待确认队列（确认开启时走冲突/上传，不自动上传）。
      SetCurrentAccount(current_account_);
    }
    if (!state_.dirty) state_.queued_at_ms = now_ms;
    state_.dirty = true;
    reconfirm_dirty_ = false;  // 真实本地变更，拉取须走冲突
    due_ms_ = now_ms + cfg_.debounce_ms;
    Persist();
    RefreshState();
  }

  // UI 定时器周期调用：防抖到期 / 退避到期时自动同步。
  SyncError Tick(long long now_ms) {
    if (!state_.enabled) return SyncError::Disabled;
    std::string gate_message;
    const SyncError gate = CheckAccountGate(false, &gate_message);
    if (gate != SyncError::Ok) {
      last_error_ = gate;
      last_message_ = gate_message;
      RefreshState();
      return gate;  // 账号已变/已登出：绝不自动上传
    }
    if (!unlocked()) return SyncError::Locked;
    if (sync_state_ == SyncState::Conflict) return SyncError::Conflict;
    if (sync_state_ == SyncState::Failed) return last_error_;
    // 本地干净但启动/解锁后尚未查云端：也要核对一次，远端
    // 较新（其他设备换了私钥）自动拉取，本地不静默用旧钥。
    if (!state_.dirty && !cloud_check_pending_) return SyncError::Ok;
    if (now_ms < due_ms_ || now_ms < state_.next_retry_ms) {
      return SyncError::Ok;  // 防抖/退避未到期
    }
    const SyncError e = SyncNow(now_ms);
    if (e == SyncError::Ok || e == SyncError::Conflict) {
      cloud_check_pending_ = false;
    }
    return e;
  }

  // 立即同步：先看远端元数据，按版本向量决定上传/拉取/冲突。
  SyncError SyncNow(long long now_ms) {
    std::string gate_message;
    const SyncError gate = CheckAccountGate(false, &gate_message);
    if (gate != SyncError::Ok) return Fail(gate, gate_message);
    if (!state_.enabled) return Fail(SyncError::Disabled, "自动同步未开启");
    if (!unlocked()) return Fail(SyncError::Locked, "请先输入同步口令");
    if (!transport_ || !crypto_) {
      return Fail(SyncError::NotConfigured, "同步未配置");
    }
    sync_state_ = SyncState::Syncing;
    RemoteMeta remote;
    const SyncError meta_err = transport_->ListMeta(&remote);
    if (meta_err != SyncError::Ok) return HandleTransportError(meta_err, now_ms);

    if (state_.passphrase_change_pending) {
      // 改口令结果未确认：先确认现行口令再谈上传，绝不用旧口令
      // 覆盖可能已落云的新口令信封（反之亦然）。
      const SyncError rec = ReconcilePassphraseChange(remote, now_ms);
      if (rec != SyncError::Ok) return rec;
      // 核对后远端元数据可能已变（采纳新 revision），重新取。
      const SyncError meta2 = transport_->ListMeta(&remote);
      if (meta2 != SyncError::Ok) {
        return HandleTransportError(meta2, now_ms);
      }
    }
    if (remote.exists) {
      const VvRelation rel = CompareVersionVectors(state_.vv, remote.vv);
      if (rel == VvRelation::Concurrent ||
          (rel == VvRelation::Dominated && state_.dirty) ||
          (rel == VvRelation::Equal && state_.dirty &&
           !state_.base_revision.empty() &&
           remote.revision != state_.base_revision)) {
        // vv 相等但云端 revision 已变：上次上传响应丢失或他端
        // 同向量覆盖，内容可能不同——走冲突保留两份，不静默覆盖。
        return EnterConflict(remote, now_ms);
      }
      if (rel == VvRelation::Dominated) {
        return PullRemote(remote, now_ms);  // 远端较新且本地干净
      }
      if (rel == VvRelation::Equal && !state_.dirty) {
        state_.base_revision = remote.revision;
        Persist();
        // 版本相等只证明云端包没变，证明不了本地托管私钥还在：
        // 删 ssh_keys\ 托管副本后 vv 仍相等，不查就误报已同步、
        // 连接静默回退密码。缺失则自动拉取重建（本地干净无
        // 未同步变更，Apply 带 keep_both_backup，不覆盖本地
        // 更新的钥；dirty/冲突路径不走这里，既有逻辑不变）。
        std::string key_err;
        if (local_keys_present_ && !local_keys_present_(&key_err)) {
          const SyncError pull = PullRemote(remote, now_ms);
          if (pull == SyncError::Ok) {
            last_message_ =
                "本地托管私钥缺失，已从云端恢复重建。";  // i18n-exempt: pure engine status
            return pull;
          }
          if (state_.dirty) {
            // 传输层失败把 clean 标成了 dirty 待上传：本地并无
            // 变更要上传，保留 dirty 会让下一轮走上传并在采集
            // 时因钥缺失整包失败。还原 clean + 保持待核对，
            // 退避到期后 Tick 重新走本分支拉取重建；徽标
            // Pending 而非已同步，原因明示不静默。
            state_.dirty = false;
            cloud_check_pending_ = true;
            Persist();
            sync_state_ = SyncState::Pending;
            last_message_ =
                "本地托管私钥缺失，从云端恢复失败，将自动重试" +  // i18n-exempt: pure engine status
                (key_err.empty() ? std::string() : "（" + key_err + "）") +
                "。也可点「从云端拉取恢复」手动恢复。";  // i18n-exempt: pure engine status
          }
          return pull;
        }
        return MarkSynced();
      }
      // 本地支配，或相等但有未同步变更（计数未递增的本地修改）→ 上传。
    }
    if (!state_.dirty && remote.exists &&
        CompareVersionVectors(state_.vv, remote.vv) == VvRelation::Dominates) {
      // 服务端回滚到旧版本：拒绝当新数据，重新上传本地。
      state_.dirty = true;
    }
    if (!state_.dirty && !remote.exists) {
      // 首次设口令/启动核对且云端为空：本地已有主机私钥也要
      // 加密上传（否则选好的私钥永远不上云）。非核对期无变更
      // 无远端才无事可做。
      if (!cloud_check_pending_) return MarkSynced();
      state_.dirty = true;
    }
    return UploadLocal(remote.exists ? remote.revision : std::string(),
                       now_ms);
  }

  // 新设备恢复 / 手动拉取：无条件以远端为准（本地非空冲突由平台层
  // Apply 的 keep_both_backup 与空包守卫兜底；引擎层若本地 dirty
  // 则转冲突流程保留两份）。
  SyncError PullNow(long long now_ms) {
    if (!unlocked()) return Fail(SyncError::Locked, "请先输入同步口令");
    // 手动拉取是用户对当前账号的明确确认（UI 另有覆盖确认）：
    // 待重新确认时允许拉取，成功后绑定当前账号（见 PullRemote；
    // 本地 dirty 转冲突时在 ResolveConflict 成功后绑定）。
    std::string gate_message;
    const SyncError gate = CheckAccountGate(true, &gate_message);
    if (gate != SyncError::Ok) return Fail(gate, gate_message);
    if (!transport_ || !crypto_) {
      return Fail(SyncError::NotConfigured, "同步未配置");
    }
    sync_state_ = SyncState::Syncing;
    RemoteMeta remote;
    const SyncError meta_err = transport_->ListMeta(&remote);
    if (meta_err != SyncError::Ok) return HandleTransportError(meta_err, now_ms);
    if (state_.passphrase_change_pending) {
      // 上次改口令结果未确认：先核对远端现行口令，避免跳过核对直接覆盖云端。
      const SyncError rec = ReconcilePassphraseChange(remote, now_ms);
      if (rec != SyncError::Ok) return rec;
      const SyncError meta2 = transport_->ListMeta(&remote);
      if (meta2 != SyncError::Ok) {
        return HandleTransportError(meta2, now_ms);
      }
    }
    if (!remote.exists) {
      return Fail(SyncError::ServerError, "云端暂无同步数据");
    }
    if (state_.dirty && !reconfirm_dirty_) {
      // 本地有未同步修改：拉取不得静默覆盖，走冲突保留两份。
      // reconfirm_dirty 只是待确认解锁的保护标记，用户明确
      // 拉取即以云端为准（apply 仍备份被覆盖私钥）。
      return EnterConflict(remote, now_ms);
    }
    reconfirm_dirty_ = false;
    return PullRemote(remote, now_ms);
  }

  // 原子修改同步口令：若远端有并发更新则先用旧口令拉取/冲突，绝不用新口令解旧包；
  // 若新口令加密上传失败，立即回滚内存旧口令与 dirty 状态，避免失败后静默覆盖云端。
  SyncError ChangePassphrase(const std::string& new_passphrase,
                             long long now_ms) {
    if (Utf8CodepointCount(new_passphrase) < kMinPassphraseChars) {
      return Fail(SyncError::Locked, "同步口令至少 12 个字符");  // i18n-exempt: pure header engine status
    }
    if (!unlocked()) return Fail(SyncError::Locked, "请先输入当前同步口令");  // i18n-exempt: pure header engine status
    std::string gate_message;
    const SyncError gate = CheckAccountGate(false, &gate_message);
    if (gate != SyncError::Ok) return Fail(gate, gate_message);
    if (!transport_ || !crypto_) {
      return Fail(SyncError::NotConfigured, "同步未配置");  // i18n-exempt: pure header engine status
    }
    sync_state_ = SyncState::Syncing;
    RemoteMeta remote;
    const SyncError meta_err = transport_->ListMeta(&remote);
    if (meta_err != SyncError::Ok) return HandleTransportError(meta_err, now_ms);
    if (state_.passphrase_change_pending) {
      // 上次改口令结果未确认：先核对远端现行口令，避免跳过核对直接覆盖云端。
      const SyncError rec = ReconcilePassphraseChange(remote, now_ms);
      if (rec != SyncError::Ok) return rec;
      const SyncError meta2 = transport_->ListMeta(&remote);
      if (meta2 != SyncError::Ok) {
        return HandleTransportError(meta2, now_ms);
      }
    }
    std::string base_rev = remote.exists ? remote.revision : std::string();
    if (remote.exists) {
      const VvRelation rel = CompareVersionVectors(state_.vv, remote.vv);
      if (rel == VvRelation::Concurrent ||
          (rel == VvRelation::Dominated && state_.dirty) ||
          (rel == VvRelation::Equal && state_.dirty &&
           !state_.base_revision.empty() &&
           remote.revision != state_.base_revision)) {
        return EnterConflict(remote, now_ms);
      }
      if (rel == VvRelation::Dominated) {
        const SyncError pull_err = PullRemote(remote, now_ms);
        if (pull_err != SyncError::Ok) return pull_err;
        if (!state_.base_revision.empty()) base_rev = state_.base_revision;
      }
    }
    std::string old_passphrase = passphrase_;
    const PersistedState old_state = state_;
    SecureWipe(&passphrase_);
    passphrase_ = new_passphrase;
    state_.dirty = true;
    // 先持久化「改口令未确认」+ 本次上传信封的 vv 再上传：
    // UploadBundle 会把本机计数 +1 进信封 vv，这里预先算好
    // 同一向量落盘。响应丢失/进程退出后 reconcile 只认
    // vv 完全相等的信封是自己那次上传，他端更新转冲突。
    state_.passphrase_change_pending = true;
    state_.pending_upload_vv = state_.vv;
    state_.pending_upload_vv[state_.device_id] += 1;
    Persist();
    const SyncError up_err = UploadLocal(base_rev, now_ms);
    if (up_err == SyncError::Ok) {
      state_.passphrase_change_pending = false;
      state_.pending_upload_vv.clear();
      Persist();
    }
    if (up_err != SyncError::Ok) {
      SecureWipe(&passphrase_);
      passphrase_ = old_passphrase;
      // 上传可能已被服务端接受但响应丢失：保持 dirty 待核对，
      // 绝不回滚成「已同步」让新旧口令分叉无声。
      state_.dirty = true;
      state_.queued_at_ms = old_state.queued_at_ms;
      (void)old_state;
      Persist();
      // 保留 UploadLocal 已经设置的 Failed 熔断态或带退避的 Pending 态，
      // 避免 RefreshState() 覆写 Failed 触发 Tick 无退避高频死循环。
      if (sync_state_ != SyncState::Failed &&
          sync_state_ != SyncState::Pending) {
        RefreshState();
      }
    }
    SecureWipe(&old_passphrase);
    return up_err;
  }

  // 解锁前校验候选口令：云端已有数据时下载信封试解密（只校验、
  // 不应用、不改状态机），防「记错口令解锁后上传把云端好数据用
  // 错口令重加密覆盖」。云端无数据时 *remote_exists=false 且返回
  // Ok——此时候选口令即首次设置的新口令，UI 必须要求二次确认。
  // 校验在后台线程调用（KDF 约 1.25s + 网络），结果回 UI 线程。
  SyncError VerifyRemotePassphrase(const std::string& candidate,
                                   bool* remote_exists) {
    if (remote_exists) *remote_exists = false;
    if (Utf8CodepointCount(candidate) < kMinPassphraseChars) {
      last_error_ = SyncError::Locked;
      last_message_ = "同步口令至少 12 个字符";
      return last_error_;
    }
    // 只读校验当前账号云端数据：待重新确认时允许（确认流程的
    // 一步），账号已变未对账/已登出时拒绝，先对账再校验。
    {
      std::string gate_message;
      const SyncError gate = CheckAccountGate(true, &gate_message);
      if (gate != SyncError::Ok) {
        last_error_ = gate;
        last_message_ = gate_message;
        return gate;
      }
    }
    if (!transport_ || !crypto_) {
      last_error_ = SyncError::NotConfigured;
      last_message_ = "同步未配置";
      return last_error_;
    }
    RemoteMeta remote;
    const SyncError meta_err = transport_->ListMeta(&remote);
    if (meta_err != SyncError::Ok) {
      last_error_ = meta_err;
      last_message_ = meta_err == SyncError::Unauthorized
                          ? "登录已失效，请重新登录后再同步"
                          : "无法连接云端，请检查网络后重试";
      return meta_err;
    }
    if (!remote.exists) return SyncError::Ok;
    if (remote_exists) *remote_exists = true;
    std::string envelope;
    RemoteMeta dl_meta;
    const SyncError dl_err = transport_->Download(&envelope, &dl_meta);
    if (dl_err != SyncError::Ok) {
      SecureWipe(&envelope);
      last_error_ = dl_err;
      last_message_ = dl_err == SyncError::Unauthorized
                          ? "登录已失效，请重新登录后再同步"
                          : "无法下载云端数据，请检查网络后重试";
      return dl_err;
    }
    Bundle bundle;
    EnvelopeMeta meta;
    std::string err;
    const SyncError dec_err =
        DecryptEnvelope(envelope, candidate, crypto_, &bundle, &meta, &err);
    SecureWipe(&envelope);
    WipeBundle(&bundle);  // 只校验口令，明文包立即清零不留存
    if (dec_err != SyncError::Ok) {
      last_error_ = dec_err;
      last_message_ = err.empty() ? "同步口令不正确或云端数据已损坏" : err;
      return dec_err;
    }
    last_error_ = SyncError::Ok;
    last_message_ = state_.needs_reconfirm ? kReconfirmMessage : "";
    return SyncError::Ok;
  }


  // 冲突解决（两份都已保留：本地原地不动 + 远端信封冲突副本）。
  SyncError ResolveConflict(ConflictStrategy strategy, long long now_ms) {
    if (!has_conflict_bundles_) {
      return Fail(SyncError::Conflict, "当前无冲突可解决");
    }
    if (!unlocked()) return Fail(SyncError::Locked, "请先输入同步口令");
    // 待重新确认期间的冲突只可能来自用户明确拉取（换号对账会
    // 清掉旧冲突包），解决它即确认绑定当前账号；账号已变未
    // 对账时门禁先重置并拒绝，旧冲突绝不解决进新账号。
    {
      std::string gate_message;
      const SyncError gate = CheckAccountGate(true, &gate_message);
      if (gate != SyncError::Ok) return Fail(gate, gate_message);
    }
    std::string err;
    if (strategy == ConflictStrategy::KeepRemote) {
      if (!apply_ || !apply_(conflict_remote_, /*keep_both_backup=*/true,
                             &err)) {
        return Fail(SyncError::ServerError,
                    err.empty() ? "应用远端数据失败" : err);
      }
      ++disk_apply_seq_;
      state_.vv = MergeVersionVectors(state_.vv, conflict_remote_vv_);
      state_.base_revision = conflict_revision_;
      state_.passphrase_change_pending = false;
      state_.pending_upload_vv.clear();
      state_.dirty = false;
      state_.attempts = 0;
      state_.next_retry_ms = 0;
      ClearConflict();
      if (conflict_resolved_) conflict_resolved_();
      BindCurrentAccountIfPending();
      Persist();
      return MarkSynced();
    }
    Bundle merged;
    std::string merge_note;
    if (strategy == ConflictStrategy::Merge) {
      merged = MergeBundles(conflict_local_, conflict_remote_,
                            conflict_remote_device_, &merge_note,
                            now_ms / 1000);
      if (!ValidateBundle(merged, &err)) {
        WipeBundle(&merged);
        return Fail(SyncError::InvalidBundle,
                    merge_note.empty()
                        ? (err.empty() ? "合并结果不合法" : err)
                        : merge_note);
      }
      if (!apply_ || !apply_(merged, /*keep_both_backup=*/true, &err)) {
        WipeBundle(&merged);
        return Fail(SyncError::ServerError,
                    err.empty() ? "应用合并结果失败" : err);
      }
      ++disk_apply_seq_;
    } else {  // KeepLocal
      merged = conflict_local_;
    }
    state_.vv = MergeVersionVectors(state_.vv, conflict_remote_vv_);
    const std::string base_revision = conflict_revision_;
    ClearConflict();
    // 合并/保留本地后上传覆盖远端（以冲突时远端 revision 为前置条件）。
    SyncError e = UploadBundle(merged, base_revision, now_ms);
    WipeBundle(&merged);
    if (e == SyncError::Ok && conflict_resolved_) conflict_resolved_();
    if (e == SyncError::Ok && !merge_note.empty()) {
      // 合并成功但有明示事项（如墓碑超限丢最旧）：不吞掉。
      last_message_ = merge_note;
    }
    return e;
  }

 private:
  // 账号门禁：同步/拉取/删除/解决冲突/校验口令前统一检查。
  // allow_reconfirm=true 的是用户明确动作（手动拉取/解决其冲突/
  // 只读校验口令），待重新确认时放行且成功后绑定；自动同步与
  // 立即同步永远不放行。账号已变但 UI 漏对账时这里兜底重置
  // 并拒绝本次操作，绝不把旧状态用进新账号。
  SyncError CheckAccountGate(bool allow_reconfirm, std::string* message) {
    if (current_account_known_ && current_account_.empty()) {
      if (message) *message = "请先登录账号，再同步";
      return SyncError::Unauthorized;
    }
    if (state_.needs_reconfirm) {
      if (allow_reconfirm && current_account_known_ &&
          !current_account_.empty()) {
        return SyncError::Ok;
      }
      if (message) *message = kReconfirmMessage;
      return SyncError::Disabled;
    }
    if (current_account_known_ && !current_account_.empty() &&
        state_.account != current_account_ &&
        (!state_.account.empty() ||
         PersistedStateHasSyncHistory(state_))) {
      SetCurrentAccount(current_account_);
      if (message) *message = kReconfirmMessage;
      return SyncError::Disabled;
    }
    return SyncError::Ok;
  }

  // 明确确认动作成功后绑定当前账号（拉取/解决冲突/上传成功）。
  void BindCurrentAccountIfPending() {
    if (!current_account_known_ || current_account_.empty()) return;
    if (state_.needs_reconfirm || state_.account.empty()) {
      state_.account = current_account_;
      state_.needs_reconfirm = false;
      pending_bind_on_resolve_ = false;
    }
  }

  void Persist() {
    if (persist_) persist_(state_);
  }

  void RefreshState() {
    if (sync_state_ == SyncState::Conflict && has_conflict_bundles_) return;
    if (!state_.enabled) {
      sync_state_ = SyncState::Disabled;
    } else if (!unlocked()) {
      sync_state_ = SyncState::Locked;
    } else if (sync_state_ == SyncState::Failed) {
      // 永久/鉴权失败态保持熔断，绝不被 dirty 静默覆回 Pending 引发高频空转。
      return;
    } else if (state_.dirty) {
      sync_state_ = SyncState::Pending;
    } else {
      sync_state_ = SyncState::Synced;
    }
  }

  SyncError Fail(SyncError e, const std::string& message) {
    last_error_ = e;
    last_message_ = message;
    ++event_seq_;
    if (e != SyncError::Disabled && e != SyncError::Locked &&
        sync_state_ != SyncState::Conflict) {
      sync_state_ = SyncState::Failed;
    } else {
      RefreshState();
    }
    return e;
  }

  SyncError MarkSynced() {
    cloud_check_pending_ = false;  // 已与云端核对一致
    last_error_ = SyncError::Ok;
    last_message_.clear();
    ++event_seq_;
    sync_state_ = state_.enabled ? SyncState::Synced : SyncState::Disabled;
    return SyncError::Ok;
  }

  // 网络错误进离线队列退避；鉴权错误停自动重试等人工处理。
  SyncError HandleTransportError(SyncError e, long long now_ms) {
    if (e == SyncError::Network || e == SyncError::ServerError) {
      // 本地干净但托管私钥缺失时，待办是拉取重建不是上传：
      // 标 dirty 会让重试走上传并在采集时因钥缺失整包失败，
      // 永远重建不了。保持 clean + 待核对，退避后 Tick 重新
      // 核对（Equal 分支自动拉取）。本地已有真实变更（dirty）
      // 时维持原离线上传队列语义。
      std::string key_err;
      const bool rebuild_pending =
          !state_.dirty && local_keys_present_ &&
          !local_keys_present_(&key_err);
      if (!rebuild_pending) state_.dirty = true;
      if (rebuild_pending) cloud_check_pending_ = true;
      if (state_.queued_at_ms == 0) state_.queued_at_ms = now_ms;
      ++state_.attempts;
      long long backoff = cfg_.backoff_base_ms;
      for (int i = 1; i < state_.attempts && backoff < cfg_.backoff_cap_ms;
           ++i) {
        backoff = std::min(backoff * 2, cfg_.backoff_cap_ms);
      }
      state_.next_retry_ms = now_ms + backoff;
      due_ms_ = state_.next_retry_ms;
      Persist();
      last_error_ = e;
      last_message_ =
          rebuild_pending
              ? "本地托管私钥缺失，网络不可用，恢复后将自动从"  // i18n-exempt: pure engine status
                "云端重建。也可点「从云端拉取恢复」手动恢复。"  // i18n-exempt: pure engine status
              : "网络不可用，已加入待同步队列";
      sync_state_ = SyncState::Pending;
      ++event_seq_;
      return e;
    }
    if (e == SyncError::Unauthorized) {
      return Fail(e, "登录已失效，请重新登录后再同步");
    }
    if (e == SyncError::Permanent) {
      // 永久 4xx：重试也不会成功，停自动重试（Failed 态
      // Tick 不再入队）并明示，dirty 队列保留待手动同步。
      return Fail(e,
                  "同步服务拒绝了请求（永久错误），已停止自动重试。"  // i18n-exempt: pure engine status
                  "请检查同步服务地址与版本，或升级应用后手动同步。");  // i18n-exempt: pure engine status
    }
    if (e == SyncError::Conflict) {
      // revision 前置条件失败：下一轮 SyncNow 会拉元数据走冲突判定。
      state_.dirty = true;
      Persist();
      last_error_ = e;
      last_message_ = "云端数据已被其他设备更新";
      sync_state_ = SyncState::Pending;
      ++event_seq_;
      return e;
    }
    return Fail(e, "同步失败");
  }

  // 改口令未确认核对：云端 revision 未变 = 上传没落云，云端仍是
  // 旧口令信封，当前口令试解密通过即现行口令，清 pending 继续；
  // revision 已变 = 新信封可能已落云，当前口令能解开才清 pending
  // 并采纳 revision，解不开停同步明示用新口令解锁，绝不上传覆盖。
  SyncError ReconcilePassphraseChange(const RemoteMeta& remote,
                                      long long now_ms) {
    if (!remote.exists) {
      state_.passphrase_change_pending = false;
      state_.pending_upload_vv.clear();
      Persist();
      return SyncError::Ok;
    }
    std::string envelope;
    RemoteMeta dl_meta;
    const SyncError dl_err = transport_->Download(&envelope, &dl_meta);
    if (dl_err != SyncError::Ok) {
      SecureWipe(&envelope);
      return HandleTransportError(dl_err, now_ms);
    }
    Bundle bundle;
    EnvelopeMeta meta;
    std::string err;
    const SyncError dec_err =
        DecryptEnvelope(envelope, passphrase_, crypto_, &bundle, &meta,
                        &err);
    SecureWipe(&envelope);
    WipeBundle(&bundle);
    if (dec_err != SyncError::Ok) {
      // 旧口令已无法解开云端新信封：立即清除驻内存旧口令落入 Locked 态，
      // 停止 Tick 循环并让 UI 引导用户输入更换后的新口令。
      Lock();
      return Fail(SyncError::Locked,
                  "上次更换同步口令的结果未确认，云端信封无法用当前"  // i18n-exempt: pure engine status
                  "口令解开，已暂停自动同步以免覆盖云端。请用更换后的"  // i18n-exempt: pure engine status
                  "新口令解锁后再同步。");  // i18n-exempt: pure engine status
    }
    if (remote.revision != state_.base_revision &&
        meta.vv != state_.pending_upload_vv) {
      // 云端已变但信封 vv 不是我改口令那次上传的向量：他端
      // 在改口令期间上传过。绝不合并采纳后静默覆盖他端——
      // 转冲突保留两份等用户选（当前口令已能解开，冲突流程
      // 可正常解密远端包）。pending 保留，冲突解决/上传成功
      // 后由正常路径清（见 ResolveConflict/UploadBundle）。
      return EnterConflict(remote, now_ms);
    }
    state_.passphrase_change_pending = false;
    state_.pending_upload_vv.clear();
    if (remote.revision != state_.base_revision) {
      // 自己改口令的新信封已落云（vv 完全相等）且当前口令
      // 可解：采纳云端向量/revision，本地 dirty 保留走
      // 正常裁决。
      state_.vv = MergeVersionVectors(state_.vv, meta.vv);
      state_.base_revision = remote.revision;
    }
    Persist();
    return SyncError::Ok;
  }

  SyncError UploadLocal(const std::string& base_revision, long long now_ms) {
    Bundle bundle;
    std::string err;
    if (!collect_ || !collect_(&bundle, &err)) {
      WipeBundle(&bundle);
      return Fail(SyncError::InvalidBundle,
                  err.empty() ? "采集本地主机与私钥失败" : err);
    }
    SyncError e = UploadBundle(bundle, base_revision, now_ms);
    WipeBundle(&bundle);
    return e;
  }

  SyncError UploadBundle(const Bundle& bundle,
                         const std::string& base_revision, long long now_ms) {
    // 本地计数先递增进信封 vv；上传失败时计数保留（单调递增无害，
    // 下次上传 vv 只会更大，不会与已发布版本冲突）。
    state_.vv[state_.device_id] += 1;
    EnvelopeMeta meta;
    meta.kdf = cfg_.kdf;
    meta.device_id = state_.device_id;
    meta.vv = state_.vv;
    meta.updated_at = now_ms / 1000;
    std::string envelope, err;
    const SyncError enc_err =
        EncryptBundle(bundle, passphrase_, meta, crypto_, &envelope, &err);
    if (enc_err != SyncError::Ok) {
      Persist();
      return Fail(enc_err, err.empty() ? "加密失败" : err);
    }
    RemoteMeta remote;
    const SyncError up_err = transport_->Upload(envelope, base_revision,
                                                &remote);
    SecureWipe(&envelope);
    if (up_err != SyncError::Ok) {
      Persist();
      return HandleTransportError(up_err, now_ms);
    }
    state_.base_revision = remote.revision;
    state_.dirty = false;
    state_.attempts = 0;
    state_.next_retry_ms = 0;
    state_.queued_at_ms = 0;
    // 上传成功即现行口令已确认落云，改口令待确认状态解除
    // （含 reconcile 转冲突后经 Resolve 上传的路径）。
    state_.passphrase_change_pending = false;
    state_.pending_upload_vv.clear();
    BindCurrentAccountIfPending();
    Persist();
    const SyncError synced = MarkSynced();
    // 已加密上传成功：把私钥落托管目录并改指，之后不再依赖
    // 用户原选本地路径。托管失败不回滚云端（云端已是新版），
    // 明示下次打开仍可从云端恢复，不静默假装本地已切换。
    if (materialize_) {
      std::string mat_err;
      if (!materialize_(bundle, &mat_err)) {
        last_message_ =
            "私钥已加密上传到云端，但本地托管副本写入失败" +  // i18n-exempt: pure engine status
            (mat_err.empty() ? std::string() : "：" + mat_err) +
            "。下次打开解锁后会从云端读取。";  // i18n-exempt: pure engine status
      } else {
        ++disk_apply_seq_;
      }
    }
    return synced;
  }

  SyncError PullRemote(const RemoteMeta& remote, long long now_ms) {
    std::string envelope;
    RemoteMeta dl_meta;
    const SyncError dl_err = transport_->Download(&envelope, &dl_meta);
    if (dl_err != SyncError::Ok) {
      SecureWipe(&envelope);
      return HandleTransportError(dl_err, now_ms);
    }
    Bundle bundle;
    EnvelopeMeta meta;
    std::string err;
    const SyncError dec_err =
        DecryptEnvelope(envelope, passphrase_, crypto_, &bundle, &meta, &err);
    SecureWipe(&envelope);
    if (dec_err != SyncError::Ok) {
      WipeBundle(&bundle);
      // 错口令不进离线队列重试（重试也不会对），等用户改口令。
      return Fail(dec_err, err.empty() ? "解密云端数据失败" : err);
    }
    if (!remote.vv.empty() && meta.vv != remote.vv) {
      WipeBundle(&bundle);
      return Fail(SyncError::InvalidEnvelope,
                  "云端元数据与信封版本不一致，已拒绝恢复");  // i18n-exempt: pure engine status
    }
    const bool legacy_remote = bundle.missing_tombstones;
    const bool ok = apply_ && apply_(bundle, /*keep_both_backup=*/true, &err);
    WipeBundle(&bundle);
    if (!ok) {
      return Fail(SyncError::ServerError,
                  err.empty() ? "恢复到本地失败" : err);
    }
    ++disk_apply_seq_;
    state_.vv = MergeVersionVectors(state_.vv, meta.vv);
    state_.base_revision =
        dl_meta.revision.empty() ? remote.revision : dl_meta.revision;
    state_.dirty = false;
    state_.attempts = 0;
    state_.next_retry_ms = 0;
    // 拉取成功即状态已与当前账号云端对齐：绑定当前账号
    // （待重新确认时这是用户明确确认的绑定路径，enabled 不变）。
    BindCurrentAccountIfPending();
    Persist();
    const SyncError synced = MarkSynced();
    if (legacy_remote) {
      last_message_ =
          "检测到另一台设备仍是旧版本（同步包无删除记录），"  // i18n-exempt: pure engine status
          "请尽快升级该设备，否则已删除的主机/命令可能重新出现。";  // i18n-exempt: pure engine status
    }
    return synced;
  }

  // 进入冲突：下载远端信封解密留存 + 采集本地包留存，两份都保留，
  // 本地数据原地不动，等用户 ResolveConflict。
  SyncError EnterConflict(const RemoteMeta& remote, long long now_ms) {
    std::string envelope;
    RemoteMeta dl_meta;
    const SyncError dl_err = transport_->Download(&envelope, &dl_meta);
    if (dl_err != SyncError::Ok) {
      SecureWipe(&envelope);
      return HandleTransportError(dl_err, now_ms);
    }
    if (conflict_copy_) conflict_copy_(envelope);  // 密文副本落盘
    Bundle remote_bundle;
    EnvelopeMeta meta;
    std::string err;
    const SyncError dec_err = DecryptEnvelope(envelope, passphrase_, crypto_,
                                              &remote_bundle, &meta, &err);
    if (dec_err != SyncError::Ok) {
      SecureWipe(&envelope);
      WipeBundle(&remote_bundle);
      return Fail(dec_err, err.empty() ? "解密云端数据失败" : err);
    }
    if (!remote.vv.empty() && meta.vv != remote.vv) {
      SecureWipe(&envelope);
      WipeBundle(&remote_bundle);
      return Fail(SyncError::InvalidEnvelope,
                  "云端元数据与信封版本不一致，已拒绝合并");  // i18n-exempt: pure engine status
    }
    const bool legacy_remote = remote_bundle.missing_tombstones;
    Bundle local_bundle;
    if (!collect_ || !collect_(&local_bundle, &err)) {
      SecureWipe(&envelope);
      WipeBundle(&remote_bundle);
      WipeBundle(&local_bundle);
      return Fail(SyncError::InvalidBundle,
                  err.empty() ? "采集本地主机与私钥失败" : err);
    }
    ClearConflict();
    conflict_local_ = std::move(local_bundle);
    conflict_remote_ = std::move(remote_bundle);
    conflict_envelope_ = std::move(envelope);
    conflict_remote_vv_ = meta.vv;
    conflict_remote_device_ = meta.device_id;
    conflict_revision_ =
        dl_meta.revision.empty() ? remote.revision : dl_meta.revision;
    has_conflict_bundles_ = true;
    cloud_check_pending_ = false;  // 已查云端，冲突等用户选择
    pending_bind_on_resolve_ = state_.needs_reconfirm;
    last_error_ = SyncError::Conflict;
    last_message_ = "本地与云端都有修改，已保留两份，请选择合并方式";
    if (legacy_remote && !conflict_local_.store.tombstones.empty()) {
      last_message_ +=
          "。注意：另一台设备仍是旧版本（无删除记录），请尽快"  // i18n-exempt: pure engine status
          "升级该设备，否则已删除的主机/命令可能重新出现";  // i18n-exempt: pure engine status
    }
    sync_state_ = SyncState::Conflict;
    ++event_seq_;
    Persist();
    return SyncError::Conflict;
  }

  void ClearConflict() {
    WipeBundle(&conflict_local_);
    WipeBundle(&conflict_remote_);
    SecureWipe(&conflict_envelope_);
    conflict_remote_vv_.clear();
    conflict_remote_device_.clear();
    conflict_revision_.clear();
    has_conflict_bundles_ = false;
    pending_bind_on_resolve_ = false;
  }

  ICrypto* crypto_;
  ITransport* transport_;
  CollectFn collect_;
  ApplyFn apply_;
  PersistFn persist_;
  ConflictCopyFn conflict_copy_;
  MaterializeFn materialize_;
  LocalKeysPresentFn local_keys_present_;
  ConflictResolvedFn conflict_resolved_;
  bool cloud_check_pending_ = false;
  bool migrated_auto_sync_ = false;
  bool reconfirm_dirty_ = false;
  Config cfg_;
  PersistedState state_;
  SyncState sync_state_ = SyncState::Disabled;
  SyncError last_error_ = SyncError::Ok;
  std::string last_message_;
  uint64_t event_seq_ = 0;  // 实际执行同步/状态变更单调序号（防抖/退避跳过不递增）
  uint64_t disk_apply_seq_ = 0;  // 每次成功写盘（apply/materialize）单调递增，供 UI 必重载
  std::string passphrase_;  // 仅驻内存，Lock/析构清零
  long long due_ms_ = 0;
  // 当前登录账号（UI 层经 SetCurrentAccount 告知；known=false
  // 表示调用方尚未告知，引擎不做账号门禁——生产 UI 必须告知）。
  std::string current_account_;
  bool current_account_known_ = false;
  bool pending_bind_on_resolve_ = false;
  // 冲突保留两份（内存明文包 + 远端密文信封；信封另经 conflict_copy 落盘）
  Bundle conflict_local_;
  Bundle conflict_remote_;
  std::string conflict_envelope_;
  VersionVector conflict_remote_vv_;
  std::string conflict_remote_device_;
  std::string conflict_revision_;
  bool has_conflict_bundles_ = false;
};

}  // namespace sshsync

// ---------------------------------------------------------------------------
// 平台层接口（ssh_sync.cpp）：UI 挂点。另一子任务做 UI（开关/口令输入/
// 状态展示/冲突选择/定时器 Tick），本轮只留接口 + 最小调用点。
// ---------------------------------------------------------------------------
namespace sshsync {

// HTTP 传输：base_url 可配置，token 由回调提供（复用 star-nav 登录态，
// 本模块不持久化 token）。HTTPS 强制，loopback http 仅供开发联调。
class HttpTransport : public ITransport {
 public:
  HttpTransport(std::string base_url,
                std::function<std::string()> token_provider);
  SyncError ListMeta(RemoteMeta* meta_out) override;
  SyncError Download(std::string* envelope_json_out,
                     RemoteMeta* meta_out) override;
  SyncError Upload(const std::string& envelope_json,
                   const std::string& base_revision,
                   RemoteMeta* meta_out) override;
  SyncError Delete(const std::string& base_revision) override;

 private:
  std::string base_url_;
  std::function<std::string()> token_provider_;
};

struct UiConfig {
  std::string base_url = "https://chromhome.kdns.fr/api";
  std::function<std::string()> token_provider;  // 返回 Bearer token
  // 启动时当前登录账号（account_known=true 且 account 为空 =
  // 已登出）；引擎据此与持久化状态绑定的账号对账，换号/老文件
  // 在启动即重置并要求重新确认，不等首次同步才发现。
  bool account_known = false;
  std::string account;
};

// UI 状态快照：UI 线程可随时读取的缓存副本（后台同步进行中也
// 不阻塞；KDF/网络都在调用方后台线程经 SshSyncUi* 长耗时接口跑）。
// state 为真实状态机，UI 徽标映射不得谎报：Disabled→隐藏、
// Locked→待解锁、Synced→已同步、Pending→待同步、Syncing→同步中、
// Conflict→冲突、Failed→失败。
struct UiSnapshot {
  SyncState state = SyncState::Disabled;
  SyncError last_error = SyncError::Ok;
  std::string message;
  uint64_t event_seq = 0;  // 仅实际同步/状态变更递增，区分新结果与旧 message
  uint64_t disk_apply_seq = 0;  // 凡引擎成功写盘即递增，无论后续上传成败
  bool enabled = false;
  bool unlocked = false;
  bool dirty = false;  // 离线队列/防抖待上传
  bool busy = false;   // 后台操作进行中（快照为操作前状态 + busy）
  // 换号/老文件待重新确认：enabled 恒 false、不自动上传，UI
  // 须引导用户确认当前账号后输入口令自动同步或拉取恢复。
  bool needs_reconfirm = false;
  bool cloud_check_pending = false;  // 启动/解锁后待查云端新版
  bool migrated_auto_sync = false;   // 存量迁移开启，UI 一次性提示
  std::string base_revision;
  // 本地私钥备份滞留数（.conflict-*/pruned-backup/冲突信封），
  // 同步弹窗明示并提供清理入口；-1 = 未统计。
  int key_backup_count = -1;
};

// UI 配置入口（进程启动时调用一次；重建引擎会清驻内存口令，
// 登录态变化不要重复调用——token 由回调每次现取）。
void SshSyncUiConfigure(const UiConfig& cfg);
UiSnapshot SshSyncUiSnapshot();
// 登录账号对账（启动后登录/登出/换号、及每个同步操作前由后台
// 线程调用；account 为空 = 已登出）。换号重置旧状态并关自动
// 同步，返回是否待用户重新确认。后台操作进行中调用不阻塞：
// 先记待对账账号，操作前后由持锁线程补对账（期间 token 账号
// 绑定保证不串号上传）。
bool SshSyncUiSetAccount(const std::string& account);
// 主机增删改保存成功后调用（ssh_terminal_window 最小挂点）：
// 开关关时仅记 dirty 队列，不联网。
void SshSyncNotifyLocalChanged(long long now_ms);
// UI 定时器周期调用（防抖/退避到期自动上传）。
SyncError SshSyncUiTick(long long now_ms);
SyncState SshSyncUiState();
SyncError SshSyncUiSetEnabled(bool enabled);
SyncError SshSyncUiUnlock(const std::string& passphrase);
// 解锁前校验（后台线程）：云端无数据时 *remote_exists=false，
// UI 须要求二次确认口令后再 Unlock（首次设置）。
SyncError SshSyncUiVerifyPassphrase(const std::string& candidate,
                                    bool* remote_exists);
void SshSyncUiLock();
SyncError SshSyncUiSyncNow(long long now_ms);
SyncError SshSyncUiChangePassphrase(const std::string& new_passphrase,
                                    long long now_ms);
SyncError SshSyncUiPullNow(long long now_ms);
SyncError SshSyncUiResolveConflict(ConflictStrategy strategy, long long now_ms);
std::string SshSyncUiLastMessage();
// 清理本地私钥备份（保留策略外的 .conflict-*/pruned-backup 与
// 冲突信封副本），返回删除数量；同步弹窗入口调用，用户确认后。
// 非阻塞：后台操作持锁时记待办（由持锁线程补做），立即返回 -1；
// 完成后经状态刷新通知 UI。
int SshSyncUiCleanupKeyBackups();
// api_base 变化时重配传输（保留口令/状态）；返回是否已立即重配。
// 非阻塞：后台操作持锁时记待办（由持锁线程补做），立即返回 false，
// 并在 out_deferred（可空）中置 true 以便 UI 仍给出提示。
bool SshSyncUiReconfigureBaseUrl(const std::string& base_url,
                                 bool* out_deferred = nullptr);

}  // namespace sshsync
