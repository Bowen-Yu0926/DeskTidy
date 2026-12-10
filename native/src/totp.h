#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

// TOTP (RFC 6238) —— 与 Google Authenticator / GitHub / Cloudflare 完全兼容。
//
// 算法链路：Base32 解码密钥 → HMAC-SHA1(时间步长) → 动态截断 → 取模取位数。
// 全部本地计算，不联网、不依赖第三方库（SHA1/HMAC 用 Windows CNG）。

namespace totp {

// 标准参数：绝大多数站点（GitHub / Cloudflare / Google）都用这套。
struct Params {
  std::wstring algorithm = L"SHA1";  // SHA1 / SHA256 / SHA512
  int digits = 6;                    // 6 或 8
  int period = 30;                   // 秒
};

// Base32 解码（RFC 4648，忽略空格与填充符，大小写不敏感）。
// 失败返回 false（含非法字符或长度不足）。
bool Base32Decode(const std::string& in, std::vector<BYTE>* out);

// 按指定时间戳（Unix 秒）生成验证码。
// 失败返回空字符串。
std::string Generate(const std::string& base32_secret, const Params& p,
                     int64_t unix_seconds);

// 用当前系统时间生成。
std::string GenerateNow(const std::string& base32_secret, const Params& p);

// 当前时间步长内剩余秒数（用于倒计时环）。
int SecondsRemaining(const Params& p, int64_t unix_seconds);
int SecondsRemainingNow(const Params& p);

// 校验用户输入的验证码（允许前后各一个时间步长的时钟偏差）。
bool Verify(const std::string& base32_secret, const Params& p,
            const std::string& user_code, int window = 1);

// 把 6 位码格式化成 "123 456" 便于阅读。
std::wstring FormatCode(const std::string& code);

// 解析 otpauth://totp/... URI。
struct OtpauthEntry {
  std::wstring title;
  std::wstring issuer;
  std::string secret;
  Params params;
};

// 支持 otpauth://totp/Issuer:account?secret=XXX&issuer=YYY&algorithm=SHA1&digits=6&period=30
// 也接受裸 Base32 密钥（此时 title 留空）。
bool ParseOtpauthUri(const std::string& uri, OtpauthEntry* out);

// 生成 otpauth:// URI（用于导出）。
std::string BuildOtpauthUri(const OtpauthEntry& e);

}  // namespace totp
