#include "elevated_save.h"

#include "desknote_launch.h"
#include "elevated_pending_guard.h"
#include "log.h"
#include "paths_util.h"

#include <Windows.h>
#include <Shellapi.h>
#include <bcrypt.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

namespace {

constexpr wchar_t kPendingName[] = L"elevated_save_pending.json";
constexpr wchar_t kResultName[] = L"elevated_save_result.json";
constexpr wchar_t kHostsName[] = L"hosts";
// Pending 格式版本：v1（无 nonce/digest 绑定）一律拒绝并清除。
constexpr unsigned kPendingVersion = 2;
constexpr int kSeSuccessThreshold = 32;
constexpr INT_PTR kSeCanceled = 1223;  // ERROR_CANCELLED from UAC "No"

DWORD g_last_write_err = 0;

std::string UnescapeJsonUtf8(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      out.push_back(s[i]);
      continue;
    }
    const char n = s[++i];
    switch (n) {
      case '"':
      case '\\':
      case '/':
        out.push_back(n);
        break;
      case 'b':
        out.push_back('\b');
        break;
      case 'f':
        out.push_back('\f');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'u':
        if (i + 4 < s.size()) {
          auto parse_hex4 = [&](size_t pos) -> unsigned {
            unsigned c = 0;
            for (int k = 0; k < 4; ++k) {
              const char h = s[pos + k];
              c <<= 4;
              if (h >= '0' && h <= '9') {
                c |= static_cast<unsigned>(h - '0');
              } else if (h >= 'a' && h <= 'f') {
                c |= static_cast<unsigned>(h - 'a' + 10);
              } else if (h >= 'A' && h <= 'F') {
                c |= static_cast<unsigned>(h - 'A' + 10);
              }
            }
            return c;
          };
          const unsigned code = parse_hex4(i + 1);
          i += 4;
          if (code < 0x80) {
            out.push_back(static_cast<char>(code));
          } else if (code >= 0xD800 && code <= 0xDBFF && i + 6 < s.size() &&
                     s[i + 1] == '\\' && s[i + 2] == 'u') {
            const unsigned low = parse_hex4(i + 3);
            if (low >= 0xDC00 && low <= 0xDFFF) {
              i += 6;
              std::wstring w;
              w.push_back(static_cast<wchar_t>(code));
              w.push_back(static_cast<wchar_t>(low));
              out += NarrowUtf8(w);
            } else {
              out += NarrowUtf8(std::wstring(1, static_cast<wchar_t>(code)));
            }
          } else {
            const std::wstring w(1, static_cast<wchar_t>(code));
            out += NarrowUtf8(w);
          }
        }
        break;
      default:
        out.push_back(n);
        break;
    }
  }
  return out;
}

size_t FindTopLevelKeyColon(const std::string& json, const char* key) {
  const std::string target = key ? key : "";
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const char c = json[i];
    if (c == '{' || c == '[') {
      ++depth;
      continue;
    }
    if (c == '}' || c == ']') {
      if (depth > 0) --depth;
      continue;
    }
    if (c == '"') {
      const size_t start = i + 1;
      ++i;
      while (i < json.size()) {
        if (json[i] == '\\' && i + 1 < json.size()) {
          i += 2;
          continue;
        }
        if (json[i] == '"') {
          break;
        }
        ++i;
      }
      if (i >= json.size()) {
        return std::string::npos;
      }
      if (depth == 1 && (i - start) == target.size() &&
          json.compare(start, target.size(), target) == 0) {
        size_t p = i + 1;
        while (p < json.size() &&
               (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' ||
                json[p] == '\n')) {
          ++p;
        }
        if (p < json.size() && json[p] == ':') {
          return p;
        }
      }
    }
  }
  return std::string::npos;
}

bool ExtractJsonStringField(const std::string& json, const char* key,
                            std::string* value) {
  if (!value) {
    return false;
  }
  size_t pos = FindTopLevelKeyColon(json, key);
  if (pos == std::string::npos) {
    return false;
  }
  ++pos;
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] != '"') {
    return false;
  }
  ++pos;
  std::string raw;
  while (pos < json.size()) {
    if (json[pos] == '\\' && pos + 1 < json.size()) {
      raw.push_back(json[pos++]);
      raw.push_back(json[pos++]);
      continue;
    }
    if (json[pos] == '"') {
      *value = ::UnescapeJsonUtf8(raw);
      return true;
    }
    raw.push_back(json[pos++]);
  }
  return false;
}

bool ExtractJsonNumberField(const std::string& json, const char* key,
                            double* value) {
  if (!value) {
    return false;
  }
  size_t pos = FindTopLevelKeyColon(json, key);
  if (pos == std::string::npos) {
    return false;
  }
  ++pos;
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  char* end = nullptr;
  const double v = std::strtod(json.c_str() + pos, &end);
  if (!end || end == json.c_str() + pos) {
    return false;
  }
  *value = v;
  return true;
}

// Strict unsigned-integer field: digits only, no sign/fraction/exponent,
// no overflow. Pending v2 fields (v/request/written_at_ms) must parse
// exactly; anything looser would let a replaced pending smuggle values
// past the digest/freshness checks in a form we did not commit to.
bool ExtractJsonUnsignedField(const std::string& json, const char* key,
                              unsigned long long* value) {
  if (!value) {
    return false;
  }
  size_t pos = FindTopLevelKeyColon(json, key);
  if (pos == std::string::npos) {
    return false;
  }
  ++pos;
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] < '0' || json[pos] > '9') {
    return false;
  }
  unsigned long long v = 0;
  while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
    const unsigned digit = static_cast<unsigned>(json[pos] - '0');
    if (v > (~0ULL - digit) / 10ULL) {
      return false;
    }
    v = v * 10ULL + digit;
    ++pos;
  }
  if (pos < json.size() && json[pos] != ',' && json[pos] != '}' &&
      json[pos] != ' ' && json[pos] != '\t' && json[pos] != '\r' &&
      json[pos] != '\n') {
    return false;
  }
  *value = v;
  return true;
}

std::wstring NormalizePath(const std::wstring& path) {
  wchar_t buf[MAX_PATH * 4] = {};
  constexpr DWORD kBufChars = static_cast<DWORD>(MAX_PATH * 4);
  const DWORD n = GetFullPathNameW(path.c_str(), kBufChars, buf, nullptr);
  if (n == 0 || n >= kBufChars) {
    return path;
  }
  return buf;
}

bool IsHostsTarget(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  const std::wstring name =
      slash == std::wstring::npos ? path : path.substr(slash + 1);
  return _wcsicmp(name.c_str(), kHostsName) == 0;
}

// RichEdit 可能把 CRLF 规范成 LF/CR；提权写回 hosts 时统一恢复 CRLF。
std::wstring HostsTextForWrite(const std::wstring& text) {
  std::wstring out;
  out.reserve(text.size() + 16);
  for (wchar_t c : text) {
    if (c == L'\r') {
      continue;
    }
    if (c == L'\n') {
      out.push_back(L'\r');
    }
    out.push_back(c);
  }
  return out;
}

bool PathsEqual(const std::wstring& a, const std::wstring& b) {
  return _wcsicmp(NormalizePath(a).c_str(), NormalizePath(b).c_str()) == 0;
}

std::int64_t NowUnixMs() {
  FILETIME ft{};
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER uli{};
  uli.LowPart = ft.dwLowDateTime;
  uli.HighPart = ft.dwHighDateTime;
  constexpr ULONGLONG kEpochDiff = 116444736000000000ULL;
  if (uli.QuadPart < kEpochDiff) {
    return 0;
  }
  return static_cast<std::int64_t>((uli.QuadPart - kEpochDiff) / 10000ULL);
}

std::int64_t FileTimeToUnixMs(const FILETIME& ft) {
  ULARGE_INTEGER uli{};
  uli.LowPart = ft.dwLowDateTime;
  uli.HighPart = ft.dwHighDateTime;
  constexpr ULONGLONG kEpochDiff = 116444736000000000ULL;
  if (uli.QuadPart < kEpochDiff) {
    return 0;
  }
  return static_cast<std::int64_t>((uli.QuadPart - kEpochDiff) / 10000ULL);
}

// Cryptographic randomness for nonce / claim suffix. Failure is fatal to
// the request: a predictable nonce would weaken the binding, so callers
// must abort rather than fall back to tick/pid-derived values.
bool RandomHex(size_t byte_count, std::string* hex) {
  if (!hex || byte_count == 0 || byte_count > 64) {
    return false;
  }
  unsigned char buf[64] = {};
  if (BCryptGenRandom(nullptr, buf, static_cast<ULONG>(byte_count),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return false;
  }
  static const char* kHex = "0123456789abcdef";
  hex->clear();
  hex->reserve(byte_count * 2);
  for (size_t i = 0; i < byte_count; ++i) {
    hex->push_back(kHex[(buf[i] >> 4) & 0xF]);
    hex->push_back(kHex[buf[i] & 0xF]);
  }
  SecureZeroMemory(buf, sizeof(buf));
  return true;
}

const char* PendingRejectName(elevated_guard::PendingReject reject) {
  switch (reject) {
    case elevated_guard::PendingReject::None:
      return "none";
    case elevated_guard::PendingReject::BadRequestId:
      return "bad-request-id";
    case elevated_guard::PendingReject::BadNonce:
      return "bad-nonce";
    case elevated_guard::PendingReject::BadDigestFormat:
      return "bad-digest-format";
    case elevated_guard::PendingReject::Stale:
      return "stale";
    case elevated_guard::PendingReject::FutureTimestamp:
      return "future-timestamp";
    case elevated_guard::PendingReject::DigestMismatch:
      return "digest-mismatch";
  }
  return "unknown";
}

bool ReadFileUtf8(const std::wstring& path, std::string* json) {
  if (!json) {
    return false;
  }
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return false;
  }
  // pending/result 都在用户可写目录，提权助手读取前先限大小，
  // 避免被预置的超大文件撑爆内存（合法笔记远小于此上限）。
  const std::streamoff size = in.tellg();
  constexpr std::streamoff kMaxBytes = 64 * 1024 * 1024;
  if (size <= 0 || size > kMaxBytes) {
    return false;
  }
  in.seekg(0, std::ios::beg);
  json->assign(std::istreambuf_iterator<char>(in),
               std::istreambuf_iterator<char>());
  return !json->empty();
}

bool ReadPendingFile(std::string* json) { return ReadFileUtf8(ElevatedPendingPath(), json); }

bool ReadPendingFileEx(const std::wstring& path, std::string* json) {
  return ReadFileUtf8(path, json);
}

bool WriteAllBytes(HANDLE h, const void* data, size_t size, DWORD* out_err) {
  const auto* p = static_cast<const unsigned char*>(data);
  size_t off = 0;
  while (off < size) {
    const size_t rem = size - off;
    const DWORD chunk =
        rem > (16u * 1024u * 1024u) ? (16u * 1024u * 1024u) : static_cast<DWORD>(rem);
    DWORD written = 0;
    if (!WriteFile(h, p + off, chunk, &written, nullptr) || written == 0) {
      if (out_err) *out_err = GetLastError();
      return false;
    }
    off += written;
  }
  if (out_err) *out_err = 0;
  return true;
}

bool HasReparsePointInPathChain(const std::wstring& path) {
  std::wstring cur = path;
  for (;;) {
    const DWORD attrs = GetFileAttributesW(cur.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
      return true;
    }
    const size_t sep = cur.find_last_of(L"\\/");
    if (sep == std::wstring::npos || sep <= 2) {
      break;
    }
    cur.resize(sep);
  }
  return false;
}

// In-place direct write fallback for system-protected paths (like hosts)
// or read-only files where MoveFileExW(REPLACE_EXISTING) is blocked by security filter drivers.
bool DirectWriteFileBytes(const std::wstring& path, const void* data, size_t size) {
  DWORD orig_attrs = GetFileAttributesW(path.c_str());
  bool was_readonly = false;
  if (orig_attrs != INVALID_FILE_ATTRIBUTES && (orig_attrs & FILE_ATTRIBUTE_READONLY)) {
    SetFileAttributesW(path.c_str(), orig_attrs & ~FILE_ATTRIBUTE_READONLY);
    was_readonly = true;
  }

  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                             FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) {
    h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                    nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                        FILE_FLAG_OPEN_REPARSE_POINT,
                    nullptr);
  }

  if (h == INVALID_HANDLE_VALUE) {
    g_last_write_err = GetLastError();
    if (was_readonly) {
      SetFileAttributesW(path.c_str(), orig_attrs);
    }
    return false;
  }

  // Snapshot the current contents first. This is the in-place fallback used for
  // protected files (hosts) where the temp+MoveFileEx path was blocked — a
  // partial WriteFile (e.g. disk full) would otherwise truncate/mix the live
  // file with no way back. Keep the original so we can restore it on failure.
  std::string backup;
  bool backup_ok = true;
  {
    LARGE_INTEGER zero{};
    SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    char buf[65536];
    DWORD got = 0;
    for (;;) {
      if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
        g_last_write_err = GetLastError();
        backup_ok = false;
        break;
      }
      if (got == 0) {
        break;
      }
      backup.append(buf, got);
      if (backup.size() > (64u * 1024u * 1024u)) {
        g_last_write_err = ERROR_FILE_TOO_LARGE;
        backup_ok = false;
        break;  // 拒绝在不完整备份下原地覆写超大文件
      }
    }
  }
  if (!backup_ok) {
    CloseHandle(h);
    if (was_readonly) {
      SetFileAttributesW(path.c_str(), orig_attrs);
    }
    return false;
  }

  LARGE_INTEGER zero_pos{};
  SetFilePointerEx(h, zero_pos, nullptr, FILE_BEGIN);
  DWORD write_err = 0;
  const bool ok = WriteAllBytes(h, data, size, &write_err);
  if (ok) {
    SetEndOfFile(h);
    FlushFileBuffers(h);
  } else {
    // Roll back to the pre-write contents so a failed direct write cannot
    // leave hosts (or any protected file) truncated or half-updated.
    SetFilePointerEx(h, zero_pos, nullptr, FILE_BEGIN);
    if (WriteAllBytes(h, backup.data(), backup.size(), nullptr)) {
      SetEndOfFile(h);
      FlushFileBuffers(h);
    }
  }
  CloseHandle(h);

  if (was_readonly) {
    SetFileAttributesW(path.c_str(), orig_attrs);
  }

  if (!ok) {
    g_last_write_err = write_err ? write_err : ERROR_WRITE_FAULT;
    return false;
  }
  g_last_write_err = 0;
  return true;
}

}  // namespace

std::wstring ElevatedPendingPath() {
  return JoinPath(NativeDataDir(), kPendingName);
}

std::wstring ElevatedResultPath() {
  return JoinPath(NativeDataDir(), kResultName);
}

bool WriteElevatedResult(const std::wstring& target, unsigned request_id,
                         bool ok) {
  if (HasReparsePointInPathChain(ElevatedResultPath())) {
    LogLine(L"[elevated] refuse write result under reparse path");
    return false;
  }
  const std::string target_u8 = NarrowUtf8(NormalizePath(target));
  std::string json = "{\n  \"target\": \"";
  json += EscapeJsonUtf8(target_u8);
  json += "\",\n  \"request\": ";
  json += std::to_string(request_id);
  json += ",\n  \"ok\": ";
  json += ok ? "true" : "false";
  json += "\n}\n";
  return AtomicWriteUtf8File(ElevatedResultPath(), json, false);
}

bool ReadElevatedResult(const std::wstring& target, unsigned request_id,
                        bool* ok) {
  std::string json;
  if (!ReadPendingFileEx(ElevatedResultPath(), &json)) {
    return false;
  }
  std::string result_target;
  if (!ExtractJsonStringField(json, "target", &result_target) ||
      !PathsEqual(WidenUtf8(result_target), target)) {
    return false;
  }
  if (request_id != 0) {
    double found_id = 0;
    if (!ExtractJsonNumberField(json, "request", &found_id) ||
        static_cast<unsigned>(found_id) != request_id) {
      return false;
    }
  }
  size_t pos = json.find("\"ok\"");
  if (pos == std::string::npos) {
    return false;
  }
  pos = json.find(':', pos + 4);
  if (pos == std::string::npos) {
    return false;
  }
  const size_t t = json.find("true", pos + 1);
  const size_t f = json.find("false", pos + 1);
  if (t == std::string::npos && f == std::string::npos) {
    return false;
  }
  if (ok) {
    *ok = t != std::string::npos && (f == std::string::npos || t < f);
  }
  return true;
}

bool ClearElevatedResult() {
  return DeleteFileW(ElevatedResultPath().c_str()) != 0 ||
         GetLastError() == ERROR_FILE_NOT_FOUND;
}

bool IsCurrentProcessElevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return false;
  }
  TOKEN_ELEVATION elev{};
  DWORD len = 0;
  const BOOL ok =
      GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &len);
  CloseHandle(token);
  return ok && elev.TokenIsElevated != 0;
}

bool LastWriteWasAccessDenied() {
  return g_last_write_err == ERROR_ACCESS_DENIED ||
         g_last_write_err == ERROR_SHARING_VIOLATION ||
         g_last_write_err == ERROR_WRITE_PROTECT;
}

bool WriteFileBytes(const std::wstring& path, const void* data, size_t size) {
  g_last_write_err = 0;
  // Write to a unique temp file and replace: CREATE_ALWAYS on the destination
  // truncated the user's note first, so a crash or power loss mid-write left a
  // partial file with the previous content already gone.
  const std::wstring tmp = AtomicTempPathFor(path);
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                             FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD err = 0;
    const bool ok = WriteAllBytes(h, data, size, &err);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (ok) {
      if (MoveFileExW(tmp.c_str(), path.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        g_last_write_err = 0;
        return true;
      }
      g_last_write_err = GetLastError();
      DeleteFileW(tmp.c_str());
      // MoveFileEx blocked (e.g. system hosts file or readonly target).
      // Fallback to in-place direct write.
      if (DirectWriteFileBytes(path, data, size)) {
        return true;
      }
      return false;
    } else {
      g_last_write_err = err ? err : ERROR_WRITE_FAULT;
      DeleteFileW(tmp.c_str());
      return false;
    }
  } else {
    g_last_write_err = GetLastError();
  }

  // If temp creation failed (e.g. non-elevated or protected folder), try direct write
  // which will record genuine target error (e.g. ERROR_ACCESS_DENIED).
  if (DirectWriteFileBytes(path, data, size)) {
    return true;
  }
  return false;
}

bool IsDangerousElevatedTarget(const std::wstring& target) {
  if (target.empty() || target.find(L'"') != std::wstring::npos) {
    return true;
  }
  // 设备路径 / 扩展长度前缀绕过常规规范化与扩展名判断，一律拒绝。
  if (target.rfind(L"\\\\?\\", 0) == 0 || target.rfind(L"\\\\.\\", 0) == 0) {
    return true;
  }
  return elevated_guard::IsDangerousTargetUtf8(NarrowUtf8(target));
}

bool WriteElevatedPending(const std::wstring& target,
                          const std::wstring& text, unsigned request_id,
                          ElevatedPendingTicket* ticket) {
  if (!ticket || request_id == 0) {
    return false;
  }
  *ticket = ElevatedPendingTicket{};
  const std::wstring norm = NormalizePath(target);
  if (IsDangerousElevatedTarget(norm)) {
    LogLine(L"[elevated] refuse pending for dangerous target=%s",
            norm.c_str());
    return false;
  }
  std::string nonce;
  if (!RandomHex(16, &nonce)) {
    LogLine(L"[elevated] nonce generation failed");
    return false;
  }
  const std::string target_u8 = NarrowUtf8(norm);
  const std::string text_u8 = NarrowUtf8(text);
  const std::int64_t written_at_ms = NowUnixMs();
  if (written_at_ms <= 0) {
    return false;
  }
  // digest 只进票据（经 runas 命令行传给助手），绝不写进 pending 文件：
  // 写进去的话替换 pending 的人重算 digest 一并替换即可绕过绑定。
  const std::string digest = elevated_guard::ComputePendingDigest(
      request_id, nonce, target_u8, text_u8, written_at_ms);
  std::string json = "{\n  \"v\": ";
  json += std::to_string(kPendingVersion);
  json += ",\n  \"request\": ";
  json += std::to_string(request_id);
  json += ",\n  \"nonce\": \"";
  json += nonce;
  json += "\",\n  \"target\": \"";
  json += EscapeJsonUtf8(target_u8);
  json += "\",\n  \"text\": \"";
  json += EscapeJsonUtf8(text_u8);
  json += "\",\n  \"written_at_ms\": ";
  json += std::to_string(written_at_ms);
  json += "\n}\n";
  if (!AtomicWriteUtf8File(ElevatedPendingPath(), json, false)) {
    return false;
  }
  ticket->request_id = request_id;
  ticket->nonce = WidenUtf8(nonce);
  ticket->digest = WidenUtf8(digest);
  return true;
}

bool ClearElevatedPending() {
  return DeleteFileW(ElevatedPendingPath().c_str()) != 0 ||
         GetLastError() == ERROR_FILE_NOT_FOUND;
}

void PurgeOrphanElevatedPending() {
  std::string json;
  if (ReadPendingFile(&json)) {
    unsigned long long version = 0;
    unsigned long long written_at_ms = 0;
    const std::int64_t now_ms = NowUnixMs();
    const bool fresh =
        ExtractJsonUnsignedField(json, "v", &version) &&
        version == kPendingVersion &&
        ExtractJsonUnsignedField(json, "written_at_ms", &written_at_ms) &&
        written_at_ms > 0 &&
        now_ms - static_cast<std::int64_t>(written_at_ms) <=
            elevated_guard::kPendingMaxAgeMs &&
        static_cast<std::int64_t>(written_at_ms) - now_ms <=
            elevated_guard::kPendingMaxFutureSkewMs;
    if (!fresh) {
      ClearElevatedPending();
    }
  }
  // 清理助手崩溃遗留的 claimed 文件；只删超过时效的，避免误删另一个
  // 正在消费的助手刚 claim、尚未读完的文件。
  const std::wstring pattern =
      JoinPath(NativeDataDir(),
               std::wstring(kPendingName) + L".claimed.*");
  WIN32_FIND_DATAW fd{};
  HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
  if (find == INVALID_HANDLE_VALUE) {
    return;
  }
  const std::int64_t now_ms = NowUnixMs();
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      continue;
    }
    if (now_ms - FileTimeToUnixMs(fd.ftLastWriteTime) <=
        elevated_guard::kPendingMaxAgeMs) {
      continue;
    }
    DeleteFileW(JoinPath(NativeDataDir(), fd.cFileName).c_str());
  } while (FindNextFileW(find, &fd));
  FindClose(find);
}

namespace {

// 原子 claim：把 pending rename 成随机 claimed 名。rename 成功者是唯一
// 消费者，第二个助手（重放/并发）rename 必失败；claimed 文件在消费
// 结束时无条件删除，校验失败也一样——请求一次性，失败靠用户重试
// 重新生成，不给竞态替换者留二次试探机会。
struct ClaimedPending {
  std::wstring path;
  ~ClaimedPending() {
    if (!path.empty()) {
      DeleteFileW(path.c_str());
    }
  }
};

bool ClaimElevatedPending(ClaimedPending* claimed) {
  if (!claimed) {
    return false;
  }
  for (int attempt = 0; attempt < 4; ++attempt) {
    std::string suffix;
    if (!RandomHex(8, &suffix)) {
      return false;
    }
    std::wstring dest = ElevatedPendingPath();
    dest += L".claimed.";
    dest += std::to_wstring(GetCurrentProcessId());
    dest += L".";
    dest += WidenUtf8(suffix);
    if (MoveFileW(ElevatedPendingPath().c_str(), dest.c_str())) {
      claimed->path = dest;
      return true;
    }
    const DWORD err = GetLastError();
    if (err != ERROR_ALREADY_EXISTS && err != ERROR_FILE_EXISTS) {
      return false;
    }
  }
  return false;
}

}  // namespace

bool ConsumeElevatedPending(const std::wstring& target,
                            const ElevatedPendingTicket& ticket) {
  // 非提权进程直接拒绝且不动 pending：任意本地进程调用
  // --elevated-save 不能借已提权的 DeskNote 实例写任意路径（新进程
  // 继承的是调用方令牌），也不能靠乱调烧掉合法请求。
  if (!IsCurrentProcessElevated()) {
    LogLine(L"[elevated] reject --elevated-save from non-elevated process");
    return false;
  }
  const std::string expected_nonce = NarrowUtf8(ticket.nonce);
  const std::string expected_digest = NarrowUtf8(ticket.digest);
  if (ticket.request_id == 0 ||
      !elevated_guard::IsLowerHex(expected_nonce,
                                  elevated_guard::kNonceHexLen) ||
      !elevated_guard::IsLowerHex(expected_digest,
                                  elevated_guard::kDigestHexLen)) {
    LogLine(L"[elevated] reject malformed ticket");
    return false;
  }
  ClaimedPending claimed;
  if (!ClaimElevatedPending(&claimed)) {
    LogLine(L"[elevated] no pending request to consume");
    return false;
  }
  std::string json;
  if (!ReadFileUtf8(claimed.path, &json)) {
    return false;
  }
  unsigned long long version = 0;
  unsigned long long request_id = 0;
  unsigned long long written_at_ms = 0;
  std::string nonce;
  std::string target_u8;
  std::string text_u8;
  if (!ExtractJsonUnsignedField(json, "v", &version) ||
      version != kPendingVersion ||
      !ExtractJsonUnsignedField(json, "request", &request_id) ||
      request_id > 0xFFFFFFFFULL ||
      !ExtractJsonUnsignedField(json, "written_at_ms", &written_at_ms) ||
      !ExtractJsonStringField(json, "nonce", &nonce) ||
      !ExtractJsonStringField(json, "target", &target_u8) ||
      !ExtractJsonStringField(json, "text", &text_u8)) {
    LogLine(L"[elevated] reject malformed pending file");
    return false;
  }
  const elevated_guard::PendingReject reject =
      elevated_guard::ValidatePendingBinding(
          static_cast<unsigned>(request_id), nonce, target_u8, text_u8,
          static_cast<std::int64_t>(written_at_ms), ticket.request_id,
          expected_nonce, expected_digest, NowUnixMs());
  if (reject != elevated_guard::PendingReject::None) {
    LogLine(L"[elevated] reject pending binding: %hs",
            PendingRejectName(reject));
    return false;
  }
  const std::wstring pending_target = WidenUtf8(target_u8);
  if (!PathsEqual(pending_target, target)) {
    LogLine(L"[elevated] pending target mismatch");
    return false;
  }
  const std::wstring dest = NormalizePath(target);
  if (IsDangerousElevatedTarget(dest) ||
      PathsEqual(dest, ElevatedPendingPath()) ||
      PathsEqual(dest, ElevatedResultPath())) {
    LogLine(L"[elevated] refuse dangerous target=%s", dest.c_str());
    return false;
  }
  const DWORD dest_attrs = GetFileAttributesW(dest.c_str());
  if ((dest_attrs != INVALID_FILE_ATTRIBUTES &&
       (dest_attrs & FILE_ATTRIBUTE_DIRECTORY)) ||
      HasReparsePointInPathChain(dest)) {
    // 目录不是可保存文件；目标或其任意父目录的 reparse point（symlink/junction）
    // 会把提权写入重定向到用户在编辑器里没看到的位置。
    LogLine(L"[elevated] refuse directory/reparse target=%s", dest.c_str());
    return false;
  }
  std::wstring text = WidenUtf8(text_u8);

  // hosts 必须保持系统友好的无 BOM UTF-8/ASCII 文本：带 BOM 的 hosts 首行
  // 会被部分 Windows 网络解析组件视为无效并导致后续打开/解析异常。
  // 换行统一为 CRLF。
  const bool hosts = IsHostsTarget(dest);
  if (hosts) {
    text = HostsTextForWrite(text);
  }

  // 句柄闭环写入：一次打开目标句柄（FILE_FLAG_OPEN_REPARSE_POINT），
  // 用 GetFileInformationByHandle + GetFinalPathNameByHandleW 验证非重解析点且
  // 真实路径严格等于预期规范路径，再从同一句柄有上限读取编码与回写，
  // 彻底封死父目录 Junction TOCTOU 窗口与大文件 OOM。
  DWORD orig_attrs = GetFileAttributesW(dest.c_str());
  bool was_readonly = false;
  if (orig_attrs != INVALID_FILE_ATTRIBUTES &&
      (orig_attrs & FILE_ATTRIBUTE_READONLY)) {
    if (!HasReparsePointInPathChain(dest)) {
      SetFileAttributesW(dest.c_str(), orig_attrs & ~FILE_ATTRIBUTE_READONLY);
      was_readonly = true;
    }
  }
  auto restore_readonly = [&]() {
    if (was_readonly) {
      SetFileAttributesW(dest.c_str(), orig_attrs);
    }
  };

  bool created_new = false;
  HANDLE h = CreateFileW(dest.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                             FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) {
    h = CreateFileW(dest.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                    nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                        FILE_FLAG_OPEN_REPARSE_POINT,
                    nullptr);
    created_new = (h != INVALID_HANDLE_VALUE);
  }
  if (h == INVALID_HANDLE_VALUE) {
    g_last_write_err = GetLastError();
    restore_readonly();
    LogLine(L"[elevated] open target failed err=%lu", g_last_write_err);
    return false;
  }

  auto abort_handle = [&]() {
    CloseHandle(h);
    if (created_new) {
      DeleteFileW(dest.c_str());
    }
    restore_readonly();
  };

  BY_HANDLE_FILE_INFORMATION bhfi{};
  if (!GetFileInformationByHandle(h, &bhfi) ||
      (bhfi.dwFileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
    LogLine(L"[elevated] refuse handle dir/reparse target=%s", dest.c_str());
    abort_handle();
    return false;
  }
  wchar_t final_buf[MAX_PATH * 4] = {};
  const DWORD final_n = GetFinalPathNameByHandleW(
      h, final_buf, static_cast<DWORD>(MAX_PATH * 4), FILE_NAME_NORMALIZED);
  if (final_n == 0 || final_n >= MAX_PATH * 4) {
    LogLine(L"[elevated] final path query failed err=%lu", GetLastError());
    abort_handle();
    return false;
  }
  std::wstring final_path(final_buf, final_n);
  if (final_path.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    final_path = L"\\\\" + final_path.substr(8);
  } else if (final_path.rfind(L"\\\\?\\", 0) == 0) {
    final_path = final_path.substr(4);
  }
  if (!PathsEqual(final_path, dest)) {
    LogLine(L"[elevated] refuse junction/redirected handle final=%s expected=%s",
            final_path.c_str(), dest.c_str());
    abort_handle();
    return false;
  }

  // 有上限读取原文件内容（既用于保留原编码，又用于写入失败时原地回滚）。
  std::string raw;
  {
    LARGE_INTEGER zero{};
    SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    char buf[65536];
    DWORD got = 0;
    for (;;) {
      if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
        g_last_write_err = GetLastError();
        LogLine(L"[elevated] read target failed err=%lu", g_last_write_err);
        abort_handle();
        return false;
      }
      if (got == 0) break;
      raw.append(buf, got);
      if (raw.size() > (64u * 1024u * 1024u)) {
        g_last_write_err = ERROR_FILE_TOO_LARGE;
        LogLine(L"[elevated] refuse oversized target (>64MB)");
        abort_handle();
        return false;
      }
    }
  }

  TextFileEncoding enc = TextFileEncoding::Utf8;
  if (!raw.empty()) {
    std::wstring decoded;
    if (!DecodeTextFileBytes(raw, &decoded, &enc)) {
      LogLine(L"[elevated] refuse rewrite: unknown encoding");
      abort_handle();
      return false;
    }
    if (hosts) {
      enc = TextFileEncoding::Utf8;
    }
  }

  std::string bytes;
  if (!EncodeTextFileBytes(text, enc, &bytes)) {
    LogLine(L"[elevated] encode failed for target encoding");
    abort_handle();
    return false;
  }

  LARGE_INTEGER zero_pos{};
  SetFilePointerEx(h, zero_pos, nullptr, FILE_BEGIN);
  DWORD write_err = 0;
  const bool ok = WriteAllBytes(h, bytes.data(), bytes.size(), &write_err);
  if (ok) {
    SetEndOfFile(h);
    FlushFileBuffers(h);
    CloseHandle(h);
    restore_readonly();
    g_last_write_err = 0;
  } else {
    SetFilePointerEx(h, zero_pos, nullptr, FILE_BEGIN);
    if (WriteAllBytes(h, raw.data(), raw.size(), nullptr)) {
      SetEndOfFile(h);
      FlushFileBuffers(h);
    }
    CloseHandle(h);
    if (created_new) {
      DeleteFileW(dest.c_str());
    }
    restore_readonly();
    g_last_write_err = write_err ? write_err : ERROR_WRITE_FAULT;
    LogLine(L"[elevated] write failed err=%lu", g_last_write_err);
    return false;
  }
  // claimed 文件由 ClaimedPending 析构删除；pending 已被 rename 走，
  // 这里绝不能再 ClearElevatedPending()，以免误删期间新写入的请求。
  return true;
}

bool RelaunchDeskNoteElevated(const std::wstring& target,
                              const ElevatedPendingTicket& ticket,
                              bool reopen) {
  if (ticket.request_id == 0 ||
      !elevated_guard::IsLowerHex(NarrowUtf8(ticket.nonce),
                                  elevated_guard::kNonceHexLen) ||
      !elevated_guard::IsLowerHex(NarrowUtf8(ticket.digest),
                                  elevated_guard::kDigestHexLen)) {
    return false;
  }
  const std::wstring exe = DeskNoteExePath();
  if (exe.empty() ||
      GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  const std::wstring norm = NormalizePath(target);
  if (IsDangerousElevatedTarget(norm)) {
    return false;
  }
  std::wstring params = reopen ? L"--elevated-save-reopen \""
                               : L"--elevated-save \"";
  params += norm;
  params += L"\" ";
  params += std::to_wstring(ticket.request_id);
  params += L" ";
  params += ticket.nonce;
  params += L" ";
  params += ticket.digest;

  const size_t slash = exe.find_last_of(L"\\/");
  const std::wstring cwd =
      slash == std::wstring::npos ? L"." : exe.substr(0, slash);

  // 日志不记 nonce/digest（虽非秘密，也没必要扩散）。
  LogLine(L"[elevated] relaunch runas exe=%s target=%s req=%u", exe.c_str(),
          norm.c_str(), ticket.request_id);
  const INT_PTR rc = reinterpret_cast<INT_PTR>(
      ShellExecuteW(nullptr, L"runas", exe.c_str(), params.c_str(), cwd.c_str(),
                    SW_HIDE));
  LogLine(L"[elevated] ShellExecuteW rc=%lld", static_cast<long long>(rc));
  // ShellExecuteW returns >32 even for ERROR_CANCELLED (1223). Treat user
  // denial as a launch failure so the caller restores its original state.
  if (rc == kSeCanceled) {
    return false;
  }
  return rc > kSeSuccessThreshold;
}
