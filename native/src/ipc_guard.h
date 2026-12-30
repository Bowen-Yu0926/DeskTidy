#pragma once

// WM_COPYDATA IPC authentication (AUDIT3 P1-1). The three processes keep
// their message windows UIPI-allowed so a non-elevated CLI/shell-verb launch
// can still reach an elevated instance, but every payload must carry a
// per-process random token:
//
//   receiver (at startup, before its message window exists):
//     IpcGuardPublishToken("main"|"desknote"|"deskterm") rotates a fresh
//     256-bit token into <NativeDataDir>\ipc_token_<name>.txt with a
//     current-user-only DACL (AtomicWriteUtf8File restrict_owner).
//   sender: IpcGuardWrap(name, action) reads the token file and envelopes
//     the action; without a readable token it refuses to send.
//   receiver: IpcGuardUnwrap(name, payload, &action) verifies the envelope
//     against the token it published (kept in memory).
//
// Low-integrity / sandboxed processes cannot read the token file (profile
// ACL + MIC), so they can no longer trigger --organize / --quit-silent /
// --open / force-quit. A same-user same-integrity process could still read
// it; that tier already has full access to the user's files and is out of
// scope for this channel (see part5 threat model).

#include "paths_util.h"
#include "security_guards.h"

#include <Windows.h>
#include <bcrypt.h>

#include <map>
#include <vector>
#include <mutex>
#include <string>

#pragma comment(lib, "bcrypt.lib")

namespace ipcguard {

inline std::wstring TokenPath(const wchar_t* name) {
  return JoinPath(NativeDataDir(),
                  std::wstring(L"ipc_token_") + name + L".txt");
}

inline std::map<std::wstring, std::wstring>& PublishedTokens() {
  static std::map<std::wstring, std::wstring> tokens;
  return tokens;
}

inline std::mutex& PublishedTokensMutex() {
  static std::mutex m;
  return m;
}

inline std::wstring RandomTokenHex() {
  unsigned char buf[32] = {};
  if (BCryptGenRandom(nullptr, buf, sizeof(buf),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return {};
  }
  static constexpr wchar_t kHex[] = L"0123456789abcdef";
  std::wstring out;
  out.reserve(64);
  for (unsigned char c : buf) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0xF]);
  }
  SecureZeroMemory(buf, sizeof(buf));
  return out;
}

// Receiver side: rotate + publish this process's token + PID. Returns false
// when the token could not be generated/persisted; callers must then refuse IPC
// (fail closed) rather than accept unauthenticated payloads.
inline bool PublishToken(const wchar_t* name) {
  const std::wstring token = RandomTokenHex();
  if (!secguard::IsIpcTokenFormat(token)) return false;
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  const std::string content =
      NarrowUtf8(token) + "\n" + std::to_string(GetCurrentProcessId()) + "\n";
  if (!AtomicWriteUtf8File(TokenPath(name), content,
                           /*keep_bak=*/false, /*restrict_owner=*/true)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(PublishedTokensMutex());
  PublishedTokens()[name] = token;
  return true;
}

inline bool ReadTokenAndPid(const wchar_t* name, std::wstring* token_out,
                            DWORD* pid_out) {
  if (token_out) token_out->clear();
  if (pid_out) *pid_out = 0;
  {
    std::lock_guard<std::mutex> lock(PublishedTokensMutex());
    auto it = PublishedTokens().find(name);
    if (it != PublishedTokens().end()) {
      if (token_out) *token_out = it->second;
      if (pid_out) *pid_out = GetCurrentProcessId();
      return true;
    }
  }
  HANDLE h = CreateFileW(TokenPath(name).c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  char buf[160] = {};
  DWORD read = 0;
  const BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
  CloseHandle(h);
  if (!ok || read == 0) return false;
  std::string text(buf, read);
  SecureZeroMemory(buf, sizeof(buf));
  std::string line1 = text;
  std::string line2;
  const size_t nl = text.find('\n');
  if (nl != std::string::npos) {
    line1 = text.substr(0, nl);
    line2 = text.substr(nl + 1);
  }
  auto trim_tail = [](std::string& s) {
    while (!s.empty() &&
           (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
      s.pop_back();
    }
  };
  trim_tail(line1);
  trim_tail(line2);
  std::wstring token = WidenUtf8(line1);
  SecureZeroMemory(text.data(), text.size());
  SecureZeroMemory(line1.data(), line1.size());
  if (!secguard::IsIpcTokenFormat(token)) return false;
  DWORD parsed_pid = 0;
  if (!line2.empty()) {
    bool all_digits = true;
    unsigned long long val = 0;
    for (char c : line2) {
      if (c < '0' || c > '9') {
        all_digits = false;
        break;
      }
      val = val * 10 + static_cast<unsigned long long>(c - '0');
      if (val > 0xFFFFFFFFULL) {
        all_digits = false;
        break;
      }
    }
    if (all_digits && val > 0) parsed_pid = static_cast<DWORD>(val);
  }
  if (token_out) *token_out = std::move(token);
  if (pid_out) *pid_out = parsed_pid;
  return true;
}

inline std::wstring ReadTokenFile(const wchar_t* name) {
  std::wstring token;
  if (!ReadTokenAndPid(name, &token, nullptr)) return {};
  return token;
}

// 校验 WM_COPYDATA 接收窗口归属：
// 1. 若令牌文件绑定了接收端 PID，目标窗口 PID 必须严格一致；
// 2. 若可打开目标进程（同/低完整性级别），进一步核对可执行文件名与预期一致，
//    并拒绝低完整性沙箱进程抢注的伪造窗口；
// 3. 若因 UIPI（目标为高完整性提权实例）返回 ERROR_ACCESS_DENIED，则依赖受
//    当前用户 DACL 保护的令牌文件 PID 精确绑定放行，未绑定 PID 时拒绝发送。
inline bool VerifyReceiverWindow(HWND hwnd, DWORD expected_pid,
                                 const wchar_t* expected_exe_name) {
  if (!hwnd || !IsWindow(hwnd)) return false;
  DWORD win_pid = 0;
  GetWindowThreadProcessId(hwnd, &win_pid);
  if (win_pid == 0) return false;
  if (expected_pid != 0 && win_pid != expected_pid) return false;

  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, win_pid);
  if (!proc) {
    // 非提权进程无法打开高完整性目标进程（ERROR_ACCESS_DENIED）：仅当受 ACL
    // 保护的令牌文件明确绑定了该 PID 时允许跨 UIPI 发送。
    return GetLastError() == ERROR_ACCESS_DENIED && expected_pid != 0 &&
           win_pid == expected_pid;
  }
  bool ok = true;
  if (expected_exe_name && expected_exe_name[0] != L'\0') {
    wchar_t img[MAX_PATH * 4] = {};
    DWORD len = static_cast<DWORD>(MAX_PATH * 4);
    if (!QueryFullProcessImageNameW(proc, 0, img, &len) || len == 0) {
      ok = false;
    } else {
      const std::wstring full(img, len);
      const size_t slash = full.find_last_of(L"\\/");
      const std::wstring base =
          slash == std::wstring::npos ? full : full.substr(slash + 1);
      if (_wcsicmp(base.c_str(), expected_exe_name) != 0) {
        ok = false;
      }
    }
  }
  if (ok) {
    HANDLE tok = nullptr;
    if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
      DWORD il_len = 0;
      GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &il_len);
      if (il_len > 0) {
        std::vector<unsigned char> buf(il_len);
        if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), il_len,
                                &il_len)) {
          auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
          const PUCHAR cnt = GetSidSubAuthorityCount(tml->Label.Sid);
          if (cnt && *cnt > 0) {
            const DWORD rid = *GetSidSubAuthority(tml->Label.Sid, *cnt - 1);
            if (rid < SECURITY_MANDATORY_MEDIUM_RID) {
              ok = false;  // 拒绝向低完整性/沙箱进程发送 IPC 令牌
            }
          }
        }
      }
      CloseHandle(tok);
    }
  }
  CloseHandle(proc);
  return ok;
}

// 枚举顶层窗口查找经身份核验的真实接收窗，防止低完整性进程以更高 Z-Order
// 抢注同名类/标题窗口截获 256 位 IPC 密钥。
inline HWND FindVerifiedReceiverWindow(const wchar_t* cls, const wchar_t* title,
                                       const wchar_t* channel,
                                       const wchar_t* expected_exe_name,
                                       std::wstring* token_out,
                                       DWORD* pid_out = nullptr) {
  std::wstring token;
  DWORD expected_pid = 0;
  if (!ReadTokenAndPid(channel, &token, &expected_pid)) {
    return nullptr;
  }
  struct SearchCtx {
    const wchar_t* cls;
    const wchar_t* title;
    DWORD expected_pid;
    const wchar_t* expected_exe_name;
    HWND found;
  } ctx{cls, title, expected_pid, expected_exe_name, nullptr};

  EnumWindows(
      [](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<SearchCtx*>(lp);
        wchar_t cname[128] = {};
        if (GetClassNameW(h, cname, 128) <= 0 ||
            _wcsicmp(cname, c->cls) != 0) {
          return TRUE;
        }
        wchar_t wtitle[128] = {};
        GetWindowTextW(h, wtitle, 128);
        if (wcscmp(wtitle, c->title) != 0) {
          return TRUE;
        }
        if (VerifyReceiverWindow(h, c->expected_pid, c->expected_exe_name)) {
          c->found = h;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&ctx));

  if (!ctx.found) {
    if (!token.empty()) {
      SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
    }
    return nullptr;
  }
  if (pid_out) {
    DWORD wp = 0;
    GetWindowThreadProcessId(ctx.found, &wp);
    *pid_out = wp;
  }
  if (token_out) {
    *token_out = std::move(token);
  } else if (!token.empty()) {
    SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
  }
  return ctx.found;
}

// Sender side: envelope `action` for the named receiver, or empty when no
// token is available (receiver not running / not yet published).
inline std::wstring Wrap(const wchar_t* name, const std::wstring& action) {
  std::wstring token;
  if (!ReadTokenAndPid(name, &token, nullptr)) return {};
  std::wstring out = secguard::WrapIpcPayload(token, action);
  if (!token.empty()) {
    SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
  }
  return out;
}

// Receiver side: verify + strip the envelope. Only tokens this process
// published are accepted, so a stale token file from a previous run (or a
// token planted by another process before startup) never authenticates.
inline bool Unwrap(const wchar_t* name, const std::wstring& payload,
                   std::wstring* action_out) {
  std::wstring expected;
  {
    std::lock_guard<std::mutex> lock(PublishedTokensMutex());
    auto it = PublishedTokens().find(name);
    if (it == PublishedTokens().end()) return false;
    expected = it->second;
  }
  return secguard::UnwrapIpcPayload(payload, expected, action_out);
}

// Decode + authenticate + whitelist one WM_COPYDATA payload in one step.
// `validate` is the channel's secguard whitelist function.
template <typename ValidateFn>
inline bool DecodeAuthenticatedAction(const wchar_t* channel,
                                      const void* lp_data, size_t cb_bytes,
                                      ValidateFn validate,
                                      std::wstring* action_out) {
  std::wstring payload;
  if (!secguard::DecodeCopyDataText(
          static_cast<const wchar_t*>(lp_data), cb_bytes,
          /*max_chars=*/16384, &payload)) {
    return false;
  }
  std::wstring action;
  if (!Unwrap(channel, payload, &action)) return false;
  if (!validate(action)) return false;
  if (action_out) *action_out = std::move(action);
  return true;
}

// Final-path containment for an existing file: resolves symlinks/junctions
// and 8.3 names via GetFinalPathNameByHandle, then applies the lexical
// containment check. Used where a bridge/export path must stay inside a
// directory even if a link inside it points out.
inline std::wstring FinalPathOf(const std::wstring& path) {
  HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  wchar_t buf[MAX_PATH * 4] = {};
  const DWORD n = GetFinalPathNameByHandleW(
      h, buf, static_cast<DWORD>(MAX_PATH * 4), FILE_NAME_NORMALIZED);
  CloseHandle(h);
  if (n == 0 || n >= MAX_PATH * 4) return {};
  return std::wstring(buf, n);
}

inline bool ExistingPathWithinDir(const std::wstring& path,
                                  const std::wstring& dir,
                                  bool allow_equal = false) {
  const std::wstring final_path = FinalPathOf(path);
  const std::wstring final_dir = FinalPathOf(dir);
  if (final_path.empty() || final_dir.empty()) return false;
  return secguard::IsPathWithinDir(final_path, final_dir, allow_equal);
}

// Export/preview image gate: an existing regular file with an image
// extension, bounded size, whose final (link-resolved) path stays inside
// one of `dirs`. Absolute paths, ../ escapes and file:/// references to
// anywhere else are refused so sharing an export cannot leak local files.
inline bool ExistingImageWithinDirs(
    const std::wstring& path, const std::vector<std::wstring>& dirs,
    unsigned long long max_bytes = 24ull * 1024 * 1024) {
  if (!secguard::HasImageExtension(path)) return false;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
      (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    return false;
  }
  const unsigned long long size =
      (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) |
      fad.nFileSizeLow;
  if (size == 0 || size > max_bytes) return false;
  for (const auto& dir : dirs) {
    if (!dir.empty() && ExistingPathWithinDir(path, dir)) return true;
  }
  return false;
}

}  // namespace ipcguard
