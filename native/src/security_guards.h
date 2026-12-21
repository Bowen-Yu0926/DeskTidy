#pragma once

// Header-only, platform-free security guards shared by the three DeskTidy
// processes (AUDIT3 security batch). Everything here is pure logic so it can
// be unit-tested headless on any platform:
//   g++ -std=c++17 -I native/src native/tests/test_security_guards.cpp
// Win32/WebView2 glue lives in ipc_guard.h / webview_guard.h.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace secguard {

// ---------------------------------------------------------------------------
// WM_COPYDATA payload decoding
// ---------------------------------------------------------------------------

// Decode a COPYDATASTRUCT payload strictly by cbData. The sender controls
// cbData/lpData, so the buffer must never be treated as NUL-terminated:
// an odd trailing byte is dropped, trailing NULs are stripped, an embedded
// NUL or an over-long payload rejects the message outright.
inline bool DecodeCopyDataText(const wchar_t* data, size_t cb_bytes,
                               size_t max_chars, std::wstring* out) {
  if (!data || !out) return false;
  const size_t n = cb_bytes / sizeof(wchar_t);
  if (n == 0 || n > max_chars + 1) return false;  // +1: trailing NUL
  std::wstring text(data, n);
  while (!text.empty() && text.back() == L'\0') text.pop_back();
  if (text.empty() || text.size() > max_chars) return false;
  if (text.find(L'\0') != std::wstring::npos) return false;
  *out = std::move(text);
  return true;
}

// ---------------------------------------------------------------------------
// IPC token envelope: "DTIPC1:<64 hex>\n<action>"
// The token is a per-process random secret in a current-user-only file
// (ipc_guard.h). Low-integrity / sandboxed processes cannot read it, so they
// cannot forge a payload even though WM_COPYDATA is UIPI-allowed.
// ---------------------------------------------------------------------------

inline bool IsIpcTokenFormat(const std::wstring& token) {
  if (token.size() != 64) return false;
  for (wchar_t c : token) {
    const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
    if (!hex) return false;
  }
  return true;
}

inline std::wstring WrapIpcPayload(const std::wstring& token,
                                   const std::wstring& action) {
  if (!IsIpcTokenFormat(token) || action.empty()) return {};
  return L"DTIPC1:" + token + L"\n" + action;
}

inline bool ConstantTimeEqual(const std::wstring& a, const std::wstring& b) {
  if (a.size() != b.size()) return false;
  unsigned diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned>(a[i] ^ b[i]);
  }
  return diff == 0;
}

inline bool UnwrapIpcPayload(const std::wstring& payload,
                             const std::wstring& expected_token,
                             std::wstring* action_out) {
  if (!action_out || !IsIpcTokenFormat(expected_token)) return false;
  const std::wstring prefix = L"DTIPC1:";
  if (payload.size() <= prefix.size() + 64 + 1) return false;
  if (payload.compare(0, prefix.size(), prefix) != 0) return false;
  const std::wstring token = payload.substr(prefix.size(), 64);
  if (payload[prefix.size() + 64] != L'\n') return false;
  if (!ConstantTimeEqual(token, expected_token)) return false;
  std::wstring action = payload.substr(prefix.size() + 64 + 1);
  if (action.empty()) return false;
  *action_out = std::move(action);
  return true;
}

// ---------------------------------------------------------------------------
// IPC command whitelists (exact tokens + strictly shaped arguments)
// ---------------------------------------------------------------------------

inline bool HasControlChars(const std::wstring& s, bool allow_newline) {
  for (wchar_t c : s) {
    if (c == L'\n' && allow_newline) continue;
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

inline bool IsPlausiblePathArg(const std::wstring& path) {
  return !path.empty() && path.size() <= 4096 &&
         !HasControlChars(path, /*allow_newline=*/false);
}

inline bool ParseBoundedInt(const std::wstring& s, int limit, int* out) {
  if (s.empty() || s.size() > 7) return false;
  size_t i = 0;
  bool neg = false;
  if (s[0] == L'-') {
    neg = true;
    i = 1;
    if (s.size() == 1) return false;
  }
  long v = 0;
  for (; i < s.size(); ++i) {
    if (s[i] < L'0' || s[i] > L'9') return false;
    v = v * 10 + (s[i] - L'0');
    if (v > limit) return false;
  }
  if (out) *out = static_cast<int>(neg ? -v : v);
  return true;
}

// DeskTidy main process CLI actions (mirrors App::HandleCliAction).
inline bool IsAllowedMainCliAction(const std::wstring& action) {
  static const wchar_t* kExact[] = {
      L"--settings", L"--options",   L"--refresh-fences", L"--refresh",
      L"--organize", L"--notes",     L"--search",         L"--shot",
      L"--peek",     L"--new-fence", L"--show-window",    L"--quit-silent",
      L"--quit",     L"--focus",
  };
  for (const wchar_t* k : kExact) {
    if (action == k) return true;
  }
  if (action.rfind(L"--notes ", 0) == 0) {
    const std::wstring path = action.substr(8);
    // A path argument, never another flag smuggled after --notes.
    return IsPlausiblePathArg(path) && path.rfind(L"--", 0) != 0;
  }
  if (action.rfind(L"--new-fence:", 0) == 0) {
    const std::wstring rest = action.substr(12);
    const size_t sep = rest.find(L':');
    if (sep == std::wstring::npos) return false;
    int x = 0, y = 0;
    return ParseBoundedInt(rest.substr(0, sep), 100000, &x) &&
           ParseBoundedInt(rest.substr(sep + 1), 100000, &y);
  }
  return false;
}

// DeskNote actions: "--focus" or "--open" + newline-separated paths.
inline bool IsAllowedDeskNoteAction(const std::wstring& action) {
  if (action == L"--focus") return true;
  if (action.rfind(L"--open\n", 0) != 0) return false;
  size_t pos = 7;
  size_t count = 0;
  while (pos < action.size()) {
    size_t end = action.find(L'\n', pos);
    if (end == std::wstring::npos) end = action.size();
    if (!IsPlausiblePathArg(action.substr(pos, end - pos))) return false;
    if (++count > 32) return false;
    pos = end + 1;
  }
  return count >= 1;
}

inline bool IsThemeIdToken(const std::wstring& s) {
  if (s.empty() || s.size() > 64) return false;
  for (wchar_t c : s) {
    const bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                    (c >= L'0' && c <= L'9') || c == L'-' || c == L'_';
    if (!ok) return false;
  }
  return true;
}

// DeskTerm CLI channel: "--focus" / "--quit" / "--theme\n<id>\n<ui>".
inline bool IsAllowedDeskTermCliAction(const std::wstring& action) {
  if (action == L"--focus" || action == L"--quit") return true;
  if (action.rfind(L"--theme\n", 0) != 0) return false;
  const std::wstring rest = action.substr(8);
  const size_t sep = rest.find(L'\n');
  if (sep == std::wstring::npos) return IsThemeIdToken(rest);
  return IsThemeIdToken(rest.substr(0, sep)) &&
         IsThemeIdToken(rest.substr(sep + 1));
}

// ---------------------------------------------------------------------------
// Windows path containment (lexical; callers canonicalize on disk first when
// the file exists — see FinalPathWithinDir in ipc_guard.h)
// ---------------------------------------------------------------------------

inline wchar_t LowerAsciiW(wchar_t c) {
  return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

// Normalize for comparison: backslashes, "." / ".." resolved lexically,
// \\?\ prefix stripped, trailing dots/spaces per component stripped (Win32
// strips them when opening), ASCII-lowercased, no trailing slash (except a
// bare drive root "c:\"). Returns empty for a relative path that escapes
// above its start or is otherwise unusable as an absolute path.
inline std::wstring NormalizeWinPath(const std::wstring& path) {
  if (path.empty() || HasControlChars(path, false)) return {};
  std::wstring p = path;
  for (auto& c : p) {
    if (c == L'/') c = L'\\';
  }
  if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    p = L"\\\\" + p.substr(8);
  } else if (p.rfind(L"\\\\?\\", 0) == 0) {
    p = p.substr(4);
  }
  std::wstring prefix;
  size_t pos = 0;
  if (p.size() >= 2 && p[1] == L':' &&
      ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z'))) {
    if (p.size() < 3 || p[2] != L'\\') return {};  // drive-relative "C:foo"
    prefix = std::wstring(1, LowerAsciiW(p[0])) + L":\\";
    pos = 3;
  } else if (p.rfind(L"\\\\", 0) == 0) {
    // UNC: \\server\share\...
    const size_t s1 = p.find(L'\\', 2);
    if (s1 == std::wstring::npos || s1 == 2) return {};
    const size_t s2 = p.find(L'\\', s1 + 1);
    const std::wstring share =
        (s2 == std::wstring::npos) ? p.substr(s1 + 1)
                                   : p.substr(s1 + 1, s2 - s1 - 1);
    if (share.empty()) return {};
    prefix = L"\\\\";
    for (wchar_t c : p.substr(2, s1 - 2)) prefix.push_back(LowerAsciiW(c));
    prefix += L'\\';
    for (wchar_t c : share) prefix.push_back(LowerAsciiW(c));
    prefix += L'\\';
    pos = (s2 == std::wstring::npos) ? p.size() : s2 + 1;
  } else {
    return {};  // not absolute
  }
  std::vector<std::wstring> parts;
  while (pos <= p.size()) {
    size_t end = p.find(L'\\', pos);
    if (end == std::wstring::npos) end = p.size();
    std::wstring comp = p.substr(pos, end - pos);
    // Alternate data streams / device syntax never belong in these paths.
    if (comp.find(L':') != std::wstring::npos) return {};
    while (!comp.empty() && (comp.back() == L'.' || comp.back() == L' ')) {
      // ".." / "." are navigation, handled below before stripping would
      // turn them into "" — check first.
      if (comp == L"." || comp == L"..") break;
      comp.pop_back();
    }
    if (comp.empty() || comp == L".") {
      // skip
    } else if (comp == L"..") {
      if (parts.empty()) return {};  // escapes the root
      parts.pop_back();
    } else {
      for (auto& c : comp) c = LowerAsciiW(c);
      parts.push_back(std::move(comp));
    }
    if (end == p.size()) break;
    pos = end + 1;
  }
  std::wstring out = prefix;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += L'\\';
    out += parts[i];
  }
  return out;
}

// True when `path` is strictly inside `dir` (or equal when allow_equal).
inline bool IsPathWithinDir(const std::wstring& path, const std::wstring& dir,
                            bool allow_equal = false) {
  const std::wstring p = NormalizeWinPath(path);
  const std::wstring d = NormalizeWinPath(dir);
  if (p.empty() || d.empty()) return false;
  if (p == d) return allow_equal;
  if (p.size() <= d.size() || p.compare(0, d.size(), d) != 0) return false;
  // d ends with '\' only for a root ("c:\" / "\\srv\share\").
  return d.back() == L'\\' || p[d.size()] == L'\\';
}

inline bool IsPathEqualOrAncestorOf(const std::wstring& maybe_ancestor,
                                    const std::wstring& path) {
  return IsPathWithinDir(path, maybe_ancestor, /*allow_equal=*/true);
}

inline bool IsDriveOrShareRoot(const std::wstring& path) {
  const std::wstring p = NormalizeWinPath(path);
  if (p.empty()) return false;
  if (p.size() == 3 && p[1] == L':' && p[2] == L'\\') return true;
  // UNC root normalizes to "\\server\share\" (trailing slash kept).
  return p.rfind(L"\\\\", 0) == 0 && p.back() == L'\\';
}

inline std::wstring PathExtensionLower(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  const size_t dot = path.find_last_of(L'.');
  if (dot == std::wstring::npos ||
      (slash != std::wstring::npos && dot < slash) ||
      dot + 1 >= path.size()) {
    return {};
  }
  std::wstring ext = path.substr(dot);
  // Win32 strips trailing dots/spaces from the final component.
  while (ext.size() > 1 && (ext.back() == L'.' || ext.back() == L' ')) {
    ext.pop_back();
  }
  for (auto& c : ext) c = LowerAsciiW(c);
  return ext;
}

inline bool HasImageExtension(const std::wstring& path) {
  static const wchar_t* kExts[] = {L".png", L".jpg", L".jpeg", L".gif",
                                   L".bmp", L".webp", L".svg",  L".ico",
                                   L".tif", L".tiff", L".avif"};
  const std::wstring ext = PathExtensionLower(path);
  for (const wchar_t* e : kExts) {
    if (ext == e) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Zip entry names (pre-extraction validation)
// ---------------------------------------------------------------------------

// A zip entry may only be a plain relative path: no absolute/drive/UNC
// forms, no ".." or "." components, no backslashes or colons (ADS), no
// trailing dot/space components (Win32 normalization tricks), no controls.
inline bool IsSafeZipEntryName(const std::string& name) {
  if (name.empty() || name.size() > 1024) return false;
  if (name.front() == '/' || name.front() == '\\') return false;
  size_t pos = 0;
  size_t components = 0;
  while (pos < name.size()) {
    size_t end = name.find('/', pos);
    if (end == std::string::npos) end = name.size();
    const std::string comp = name.substr(pos, end - pos);
    const bool is_last = (end == name.size());
    if (comp.empty()) {
      // Only a single trailing slash (directory entry) is tolerated.
      if (!is_last || components == 0) return false;
    } else {
      if (comp == "." || comp == "..") return false;
      if (comp.back() == '.' || comp.back() == ' ') return false;
      for (unsigned char c : comp) {
        if (c < 0x20 || c == 0x7f || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
          return false;
        }
      }
      ++components;
    }
    pos = end + 1;
  }
  return components >= 1;
}

// Unix symlink entries carry file-type 0xA000 in the high external attrs.
inline bool ZipEntryIsSymlink(uint32_t external_attrs, uint16_t version_made_by) {
  const uint16_t host = static_cast<uint16_t>(version_made_by >> 8);
  if (host != 3) return false;  // 3 = Unix
  const uint32_t mode = external_attrs >> 16;
  return (mode & 0xF000) == 0xA000;
}

// Zip central-directory parsing/validation (pre-extraction). Pure logic:
// the caller reads the EOCD tail + central directory bytes from disk.
struct ZipEntryInfo {
  std::string name;
  uint64_t uncompressed_size = 0;
  uint32_t external_attrs = 0;
  uint16_t method = 0;
  uint16_t flags = 0;
  uint16_t version_made_by = 0;
};

inline uint16_t ReadLe16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t ReadLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

// Locate the End Of Central Directory record in the file tail. Rejects
// multi-disk archives and ZIP64 sentinels (the pinned FFmpeg zip needs
// neither; failing closed beats parsing a format we do not validate).
inline bool FindZipCentralDirectory(const uint8_t* tail, size_t tail_size,
                                    uint64_t file_size, uint64_t* cd_offset,
                                    uint64_t* cd_size, size_t* entry_count) {
  if (!tail || tail_size < 22 || !cd_offset || !cd_size || !entry_count) {
    return false;
  }
  for (size_t i = tail_size - 22 + 1; i-- > 0;) {
    if (ReadLe32(tail + i) != 0x06054b50u) continue;
    const uint16_t comment_len = ReadLe16(tail + i + 20);
    if (i + 22 + comment_len != tail_size) continue;
    const uint16_t disk = ReadLe16(tail + i + 4);
    const uint16_t cd_disk = ReadLe16(tail + i + 6);
    const uint16_t count_disk = ReadLe16(tail + i + 8);
    const uint16_t count = ReadLe16(tail + i + 10);
    const uint32_t size = ReadLe32(tail + i + 12);
    const uint32_t offset = ReadLe32(tail + i + 16);
    if (disk != 0 || cd_disk != 0 || count_disk != count) return false;
    if (count == 0xFFFF || size == 0xFFFFFFFFu || offset == 0xFFFFFFFFu) {
      return false;  // ZIP64
    }
    if (static_cast<uint64_t>(offset) + size > file_size) return false;
    *cd_offset = offset;
    *cd_size = size;
    *entry_count = count;
    return true;
  }
  return false;
}

inline bool ParseZipCentralDirectory(const uint8_t* data, size_t size,
                                     size_t expected_count,
                                     std::vector<ZipEntryInfo>* out) {
  if (!data || !out) return false;
  out->clear();
  size_t pos = 0;
  for (size_t n = 0; n < expected_count; ++n) {
    if (pos + 46 > size || ReadLe32(data + pos) != 0x02014b50u) return false;
    ZipEntryInfo e;
    e.version_made_by = ReadLe16(data + pos + 4);
    e.flags = ReadLe16(data + pos + 8);
    e.method = ReadLe16(data + pos + 10);
    const uint32_t compressed = ReadLe32(data + pos + 20);
    const uint32_t uncompressed = ReadLe32(data + pos + 24);
    const uint16_t name_len = ReadLe16(data + pos + 28);
    const uint16_t extra_len = ReadLe16(data + pos + 30);
    const uint16_t comment_len = ReadLe16(data + pos + 32);
    e.external_attrs = ReadLe32(data + pos + 38);
    const uint32_t local_offset = ReadLe32(data + pos + 42);
    if (compressed == 0xFFFFFFFFu || uncompressed == 0xFFFFFFFFu ||
        local_offset == 0xFFFFFFFFu) {
      return false;  // ZIP64
    }
    e.uncompressed_size = uncompressed;
    const size_t record_len =
        46u + name_len + extra_len + comment_len;
    if (pos + record_len > size) return false;
    e.name.assign(reinterpret_cast<const char*>(data + pos + 46), name_len);
    out->push_back(std::move(e));
    pos += record_len;
  }
  return pos == size;
}

inline bool ValidateZipEntries(const std::vector<ZipEntryInfo>& entries,
                               size_t max_entries, uint64_t max_total_bytes,
                               uint64_t max_entry_bytes) {
  if (entries.empty() || entries.size() > max_entries) return false;
  uint64_t total = 0;
  for (const auto& e : entries) {
    if (!IsSafeZipEntryName(e.name)) return false;
    if (e.flags & 0x1) return false;            // encrypted
    if (e.method != 0 && e.method != 8) return false;  // store / deflate
    if (ZipEntryIsSymlink(e.external_attrs, e.version_made_by)) return false;
    if (e.uncompressed_size > max_entry_bytes) return false;
    total += e.uncompressed_size;
    if (total > max_total_bytes) return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// WebView navigation / message-source allowlists
// ---------------------------------------------------------------------------

inline bool StartsWithNoCase(const std::wstring& s, const wchar_t* prefix) {
  const size_t n = std::char_traits<wchar_t>::length(prefix);
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; ++i) {
    if (LowerAsciiW(s[i]) != LowerAsciiW(prefix[i])) return false;
  }
  return true;
}

// Top-level navigation may only stay on the app's own shell pages: local
// asset files, about:blank (NavigateToString fallback), and — for the notes
// hosts — the app.desknote virtual host. Everything else (http/https,
// file: on a UNC host, javascript:, data:, custom schemes) is cancelled;
// external links go through the host's explicit openExternal bridge.
inline bool IsAllowedWebViewNavigation(const std::wstring& uri,
                                       bool allow_app_desknote) {
  if (uri.empty() || uri.size() > 8192) return false;
  if (StartsWithNoCase(uri, L"about:blank")) {
    return uri.size() == 11 || uri[11] == L'#' || uri[11] == L'?';
  }
  if (allow_app_desknote &&
      StartsWithNoCase(uri, L"https://app.desknote/")) {
    return true;
  }
  // Local files only: file:///C:/... — file://server/share is a network
  // location and never a shell page.
  return StartsWithNoCase(uri, L"file:///");
}

// Bridge messages are only trusted from the shell pages themselves. A page
// that somehow navigated away (or an about:blank NavigateToString fallback,
// which has no bridge script) must not reach the host command handlers.
inline bool IsAllowedWebMessageSource(const std::wstring& source,
                                      bool allow_app_desknote) {
  if (source.empty() || source.size() > 8192) return false;
  if (allow_app_desknote &&
      StartsWithNoCase(source, L"https://app.desknote/")) {
    return true;
  }
  return StartsWithNoCase(source, L"file:///");
}

// ---------------------------------------------------------------------------
// WebView hide/show suspension state machine (TrySuspend/Resume)
// ---------------------------------------------------------------------------
//
// TrySuspend is asynchronous: the completion can land after the window was
// shown again, and a host call (ExecuteScript / PostWebMessage / pull) can
// arrive while the page is suspended — a suspended page does not run
// script, so such calls must resume it first or they time out. This pure
// state machine decides, per event, whether the caller should issue
// TrySuspend / Resume; webview_guard.h performs the COM calls. A failed
// suspend degrades to "page keeps running hidden" (pre-suspension
// behaviour), never to a frozen visible page.
enum class SuspendPhase { kNone, kPending, kSuspended };

struct WebSuspendState {
  SuspendPhase phase = SuspendPhase::kNone;
  bool want_visible = true;
  bool resume_requested = false;  // host call arrived while pending
  bool dead = false;              // WebView destroyed; ignore completions
};

// Hide: suspend only a ready page (suspending mid-navigation can stall
// init watchdogs). Returns true when the caller should call TrySuspend.
inline bool SuspendOnHide(WebSuspendState& s, bool page_ready) {
  s.want_visible = false;
  s.resume_requested = false;
  if (s.dead || !page_ready || s.phase != SuspendPhase::kNone) return false;
  s.phase = SuspendPhase::kPending;
  return true;
}

// Show: resume a suspended page; while a suspend is still pending, resume
// anyway (may cancel it) and let the completion handler finish the job.
inline bool ResumeOnShow(WebSuspendState& s) {
  s.want_visible = true;
  s.resume_requested = false;
  if (s.phase == SuspendPhase::kSuspended) {
    s.phase = SuspendPhase::kNone;
    return true;
  }
  return s.phase == SuspendPhase::kPending;
}

// Host is about to talk to the page (possibly while hidden): resume so
// the script/message actually runs. The page then stays resumed until
// the next hide — correctness over the memory saving.
inline bool ResumeForHostCall(WebSuspendState& s) {
  if (s.phase == SuspendPhase::kSuspended) {
    s.phase = SuspendPhase::kNone;
    return true;
  }
  if (s.phase == SuspendPhase::kPending) {
    s.resume_requested = true;
    return true;
  }
  return false;
}

// TrySuspend completion. Returns true when the caller should Resume
// immediately (the window came back, or a host call is waiting, while
// the suspend was in flight).
inline bool SuspendCompleted(WebSuspendState& s, bool success) {
  if (s.dead || !success) {
    s.phase = SuspendPhase::kNone;
    s.resume_requested = false;
    return false;
  }
  if (s.want_visible || s.resume_requested) {
    s.phase = SuspendPhase::kNone;
    s.resume_requested = false;
    return true;
  }
  s.phase = SuspendPhase::kSuspended;
  return false;
}

inline void SuspendDestroyed(WebSuspendState& s) {
  s.dead = true;
  s.phase = SuspendPhase::kNone;
  s.resume_requested = false;
}

// ---------------------------------------------------------------------------
// Pet drag-to-trash protection
// ---------------------------------------------------------------------------

// A path must never be trash-dropped when it is a drive/share root, inside
// a system directory, or equal to / an ancestor of / inside a protected
// directory (DeskTidy data + program dirs). `system_dirs` are containment
// roots; `protected_dirs` additionally block ancestors (deleting the parent
// of the data dir deletes the data dir).
inline bool IsProtectedTrashPath(
    const std::wstring& path, const std::vector<std::wstring>& system_dirs,
    const std::vector<std::wstring>& protected_dirs) {
  if (path.empty() || IsDriveOrShareRoot(path)) return true;
  if (NormalizeWinPath(path).empty()) return true;
  for (const auto& dir : system_dirs) {
    if (!dir.empty() &&
        IsPathWithinDir(path, dir, /*allow_equal=*/true)) {
      return true;
    }
  }
  for (const auto& dir : protected_dirs) {
    if (dir.empty()) continue;
    if (IsPathWithinDir(path, dir, /*allow_equal=*/true) ||
        IsPathEqualOrAncestorOf(path, dir)) {
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// Terminal paste
// ---------------------------------------------------------------------------

// Any CR/LF in pasted text executes on the remote (a single trailing "\r"
// is enough), and ESC/C0 controls can drive the terminal itself. Such
// pastes need explicit confirmation; plain single-line text does not.
template <typename CharT>
inline bool PasteNeedsConfirm(const std::basic_string<CharT>& text) {
  for (CharT c : text) {
    if (c == static_cast<CharT>('\t')) continue;
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// SHA-256 hex comparison (FFmpeg pinned download)
// ---------------------------------------------------------------------------

inline bool Sha256HexEqual(const std::string& a, const std::string& b) {
  if (a.size() != 64 || b.size() != 64) return false;
  unsigned diff = 0;
  for (size_t i = 0; i < 64; ++i) {
    auto lower = [](char c) {
      return (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    const char ca = lower(a[i]);
    const char cb = lower(b[i]);
    const bool hex_a = (ca >= '0' && ca <= '9') || (ca >= 'a' && ca <= 'f');
    const bool hex_b = (cb >= '0' && cb <= '9') || (cb >= 'a' && cb <= 'f');
    if (!hex_a || !hex_b) return false;
    diff |= static_cast<unsigned>(ca ^ cb);
  }
  return diff == 0;
}

}  // namespace secguard
