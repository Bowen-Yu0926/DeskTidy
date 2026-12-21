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

// Receiver side: rotate + publish this process's token. Returns false when
// the token could not be generated/persisted; callers must then refuse IPC
// (fail closed) rather than accept unauthenticated payloads.
inline bool PublishToken(const wchar_t* name) {
  const std::wstring token = RandomTokenHex();
  if (!secguard::IsIpcTokenFormat(token)) return false;
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  if (!AtomicWriteUtf8File(TokenPath(name), NarrowUtf8(token),
                           /*keep_bak=*/false, /*restrict_owner=*/true)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(PublishedTokensMutex());
  PublishedTokens()[name] = token;
  return true;
}

inline std::wstring ReadTokenFile(const wchar_t* name) {
  HANDLE h = CreateFileW(TokenPath(name).c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  char buf[128] = {};
  DWORD read = 0;
  const BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
  CloseHandle(h);
  if (!ok) return {};
  std::string text(buf, read);
  while (!text.empty() &&
         (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  std::wstring token = WidenUtf8(text);
  return secguard::IsIpcTokenFormat(token) ? token : std::wstring();
}

// Sender side: envelope `action` for the named receiver, or empty when no
// token is available (receiver not running / not yet published).
inline std::wstring Wrap(const wchar_t* name, const std::wstring& action) {
  // A process forwarding to itself (DeskNote reopen helper) can use the
  // token it published without touching disk.
  {
    std::lock_guard<std::mutex> lock(PublishedTokensMutex());
    auto it = PublishedTokens().find(name);
    if (it != PublishedTokens().end()) {
      return secguard::WrapIpcPayload(it->second, action);
    }
  }
  return secguard::WrapIpcPayload(ReadTokenFile(name), action);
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
