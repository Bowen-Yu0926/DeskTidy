#pragma once

// 提权保存 pending 请求的纯逻辑校验（无 Win32 依赖，Linux 可测：
//   g++ -std=c++17 -I native/src native/tests/test_elevated_pending_guard.cpp ）。
//
// 绑定方式（AUDIT3 P0-2）：发起进程为每次请求生成 128 位随机 nonce，
// 把 request_id + nonce + 规范化 target + text + written_at_ms 做
// SHA-256 承诺（digest），digest 只经 runas 命令行传给提权助手，
// 不写入 pending 文件。UAC 同意后命令行参数已固定，同用户进程竞态
// 替换 pending 的 target/text/nonce/时间戳都会使重算 digest 与命令行
// digest 不一致而被拒绝。digest 本身可公开（日志/命令行可见也无妨）：
// 伪造不同内容需要 SHA-256 原像，这正是它优于「把 HMAC 密钥放进
// 命令行」之处——密钥一旦可见即可任意伪造，承诺值可见却不可伪造。
// 注意它防的是「替换用户已同意的内容」；攻击者自己发起 runas 仍会
// 弹 UAC，靠用户不批准来历不明的提权提示 + 高危目标拒绝兜底。

#include <cstdint>
#include <string>

namespace elevated_guard {

// pending 时效：UAC 提示到助手启动通常数秒内完成，120s 足够且远小于
// 旧的 3600s 窗口。未来时间戳只容忍小幅时钟偏差。
constexpr std::int64_t kPendingMaxAgeMs = 120000;
constexpr std::int64_t kPendingMaxFutureSkewMs = 30000;
constexpr size_t kNonceHexLen = 32;   // 128 位随机数
constexpr size_t kDigestHexLen = 64;  // SHA-256

// SHA-256（纯逻辑实现，与 ssh_sync.h 同口径，不依赖平台 crypto）。
inline std::string Sha256Hex(const std::string& data) {
  static const std::uint32_t kK[64] = {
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
  std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::string msg = data;
  const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8;
  msg.push_back(static_cast<char>(0x80));
  while (msg.size() % 64 != 56) msg.push_back('\0');
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<char>((bit_len >> (i * 8)) & 0xFF));
  }
  auto rotr = [](std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  for (size_t off = 0; off < msg.size(); off += 64) {
    std::uint32_t w[64] = {};
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(
                  static_cast<unsigned char>(msg[off + i * 4]))
              << 24) |
             (static_cast<std::uint32_t>(
                  static_cast<unsigned char>(msg[off + i * 4 + 1]))
              << 16) |
             (static_cast<std::uint32_t>(
                  static_cast<unsigned char>(msg[off + i * 4 + 2]))
              << 8) |
             static_cast<std::uint32_t>(
                 static_cast<unsigned char>(msg[off + i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^
                               (w[i - 15] >> 3);
      const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^
                               (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5],
                  g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ (~e & g);
      const std::uint32_t t1 = hh + s1 + ch + kK[i] + w[i];
      const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t t2 = s0 + maj;
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  // msg 含 text 副本，擦除后再返回（与 ssh_sync 口径一致）。
  for (size_t i = 0; i < msg.size(); ++i) {
    volatile char* v = &msg[i];
    *v = 0;
  }
  static const char* hex = "0123456789abcdef";
  std::string out;
  out.reserve(kDigestHexLen);
  for (std::uint32_t v : h) {
    for (int i = 7; i >= 0; --i) out.push_back(hex[(v >> (i * 4)) & 0xF]);
  }
  return out;
}

inline bool IsLowerHex(const std::string& s, size_t expected_len) {
  if (s.size() != expected_len) return false;
  for (char c : s) {
    const bool digit = c >= '0' && c <= '9';
    const bool lower = c >= 'a' && c <= 'f';
    if (!digit && !lower) return false;
  }
  return true;
}

inline bool ConstantTimeEqual(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i]) ^
            static_cast<unsigned char>(b[i]);
  }
  return diff == 0;
}

// 规范化承诺输入：域分隔串 + 每字段长度前缀，杜绝字段边界歧义
// （target="ab",text="c" 与 target="a",text="bc" 摘要必不同）。
inline std::string ComputePendingDigest(unsigned request_id,
                                        const std::string& nonce_hex,
                                        const std::string& target_utf8,
                                        const std::string& text_utf8,
                                        std::int64_t written_at_ms) {
  std::string canon = "desktidy-elevated-save-v2";
  auto add_field = [&canon](const std::string& field) {
    canon.push_back('\n');
    canon += std::to_string(field.size());
    canon.push_back(':');
    canon += field;
  };
  add_field(std::to_string(request_id));
  add_field(nonce_hex);
  add_field(target_utf8);
  add_field(text_utf8);
  add_field(std::to_string(written_at_ms));
  const std::string digest = Sha256Hex(canon);
  for (size_t i = 0; i < canon.size(); ++i) {
    volatile char* v = &canon[i];
    *v = 0;
  }
  return digest;
}

enum class PendingReject {
  None,
  BadRequestId,
  BadNonce,
  BadDigestFormat,
  Stale,
  FutureTimestamp,
  DigestMismatch,
};

// 校验 pending 内容与命令行票据（request/nonce/digest）的绑定及时效。
// target 与命令行 target 的路径相等校验由 Win32 侧做（需路径规范化），
// 这里保证 pending 内的 target/text 本身未被替换。
inline PendingReject ValidatePendingBinding(
    unsigned pending_request_id, const std::string& pending_nonce_hex,
    const std::string& pending_target_utf8,
    const std::string& pending_text_utf8, std::int64_t written_at_ms,
    unsigned expected_request_id, const std::string& expected_nonce_hex,
    const std::string& expected_digest_hex, std::int64_t now_ms) {
  if (pending_request_id == 0 || expected_request_id == 0 ||
      pending_request_id != expected_request_id) {
    return PendingReject::BadRequestId;
  }
  if (!IsLowerHex(pending_nonce_hex, kNonceHexLen) ||
      !IsLowerHex(expected_nonce_hex, kNonceHexLen) ||
      pending_nonce_hex != expected_nonce_hex) {
    return PendingReject::BadNonce;
  }
  if (!IsLowerHex(expected_digest_hex, kDigestHexLen)) {
    return PendingReject::BadDigestFormat;
  }
  if (written_at_ms <= 0 || now_ms - written_at_ms > kPendingMaxAgeMs) {
    return PendingReject::Stale;
  }
  if (written_at_ms - now_ms > kPendingMaxFutureSkewMs) {
    return PendingReject::FutureTimestamp;
  }
  const std::string actual = ComputePendingDigest(
      pending_request_id, pending_nonce_hex, pending_target_utf8,
      pending_text_utf8, written_at_ms);
  if (!ConstantTimeEqual(actual, expected_digest_hex)) {
    return PendingReject::DigestMismatch;
  }
  return PendingReject::None;
}

// 高危目标拒绝：提权助手绝不覆盖可执行文件/脚本/注册表 hive 等。
// target_utf8 为完整路径（/ 与 \ 均可）；只看最终分量。
// hosts 等无扩展名系统文本、.txt/.md/.ini/.conf/.json 等正常放行。
inline bool IsDangerousTargetUtf8(const std::string& target_utf8) {
  const size_t slash = target_utf8.find_last_of("\\/");
  const std::string name = slash == std::string::npos
                               ? target_utf8
                               : target_utf8.substr(slash + 1);
  if (name.empty() || name == "." || name == "..") return true;
  // 尾随点/空格会被 Win32 规范化剥离（"evil.exe " 实际写 evil.exe），
  // 最终分量含 ':' 是 ADS（hosts:stream），两者一律拒绝。
  if (name.back() == '.' || name.back() == ' ') return true;
  if (name.find(':') != std::string::npos) return true;
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos || dot + 1 >= name.size()) return false;
  std::string ext = name.substr(dot + 1);
  for (char& c : ext) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  static const char* kDangerousExts[] = {
      "exe", "dll", "sys", "drv", "ocx", "cpl", "scr", "com", "msi", "msp",
      "bat", "cmd", "ps1", "psm1", "vbs", "vbe", "js", "jse", "wsf", "wsh",
      "hta", "reg", "lnk", "url", "scf", "inf", "jar", "msc", "application",
      "gadget", "xbap", "pif", "csh", "ins", "isp", "jnlp", "lib", "mde",
      "msu", "nsh", "sfx", "shb", "shs", "u3p", "vb", "vxd", "wsc", "ws",
  };
  for (const char* bad : kDangerousExts) {
    if (ext == bad) return true;
  }
  return false;
}

}  // namespace elevated_guard
