#include "paths_util.h"

#include "log.h"

#include <Windows.h>
#include <ShlObj.h>
#include <Shellapi.h>
#include <aclapi.h>   // SetNamedSecurityInfoW

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

std::wstring ComputeExePath() {
  std::wstring p(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, p.data(),
                                       static_cast<DWORD>(p.size()));
    if (n == 0) {
      return {};
    }
    if (n < p.size()) {
      p.resize(n);
      return p;
    }
    if (p.size() >= 32768) {
      // GetModuleFileNameW truncates without an error at the cap; a
      // truncated exe path would silently break sibling/asset lookup,
      // so report empty (callers already handle it) instead.
      return {};
    }
    p.resize(p.size() * 2);
  }
}

std::wstring ComputeExeDir() {
  std::wstring p = ComputeExePath();
  const size_t slash = p.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    p.resize(slash);
  }
  return p;
}

const std::wstring& ExeDir() {
  static const std::wstring s_exe_dir = ComputeExeDir();
  return s_exe_dir;
}

bool PortableFileExists() {
  return GetFileAttributesW(
             LongPathForWin32(ExeDir() + L"\\portable.txt").c_str()) !=
         INVALID_FILE_ATTRIBUTES;
}

bool PortableFlagOnCommandLine() {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) {
    return false;
  }
  bool found = false;
  for (int i = 0; i < argc; ++i) {
    if (argv[i] && wcscmp(argv[i], L"--portable") == 0) {
      found = true;
      break;
    }
  }
  LocalFree(argv);
  return found;
}

bool FileExistsSimple(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(LongPathForWin32(path).c_str());
  return attr != INVALID_FILE_ATTRIBUTES &&
         !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool DetectDevRuntime() {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argv) {
    int cli_override = -1;
    for (int i = 1; i < argc; ++i) {
      if (!argv[i]) {
        continue;
      }
      if (wcscmp(argv[i], L"--release-mode") == 0) {
        cli_override = 0;
      } else if (wcscmp(argv[i], L"--dev") == 0) {
        cli_override = 1;
      }
    }
    LocalFree(argv);
    if (cli_override >= 0) {
      return cli_override == 1;
    }
  }
  const std::wstring& exe_dir = ExeDir();
  if (exe_dir.empty()) {
    return false;
  }
  // CMake POST_BUILD writes desktidy_dev.marker into the build output dir;
  // Inno Setup never packages it (and deletes any stale copy on install).
  if (FileExistsSimple(exe_dir + L"\\desktidy_dev.marker")) {
    return true;
  }
  // Multi-config (build\Release\*.exe) and single-config (build\*.exe) trees.
  if (FileExistsSimple(exe_dir + L"\\CMakeCache.txt") ||
      FileExistsSimple(exe_dir + L"\\..\\CMakeCache.txt") ||
      FileExistsSimple(exe_dir + L"\\..\\..\\CMakeLists.txt")) {
    return true;
  }
  return false;
}

bool IsDirWritable(const std::wstring& dir) {
  EnsureDirectoryTree(dir);
  const std::wstring probe =
      JoinPath(dir, L".desktidy_write_probe_" +
                        std::to_wstring(GetCurrentProcessId()) + L".tmp");
  HANDLE h = CreateFileW(LongPathForWin32(probe).c_str(), GENERIC_WRITE, 0,
                         nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  CloseHandle(h);
  return true;
}

std::wstring ComputeNativeDataDir() {
  std::wstring dir;
  if (IsPortableMode()) {
    const std::wstring portable_dir = ExeDir() + L"\\data";
    // 若便携目录位于只读位置（如 Program Files），安全回退到 %LOCALAPPDATA%\DeskTidyNative。
    if (IsDirWritable(portable_dir)) {
      return portable_dir;
    }
  }
  wchar_t* appdata = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr,
                                  &appdata)) ||
      !appdata) {
    dir = L".";
  } else {
    dir = appdata;
    CoTaskMemFree(appdata);
    dir += L"\\DeskTidyNative";
  }
  EnsureDirectoryTree(dir);
  return dir;
}

// One-shot log of the resolved data root. Deferred to the second NativeDataDir()
// call: the first call happens inside LogInit() before the logger is ready, so
// LogLine would be a no-op.
std::atomic<int> g_root_call_state{0};

}  // namespace

std::wstring NativeExeDir() { return ExeDir(); }

std::wstring NativeExePath() {
  static const std::wstring s_exe_path = ComputeExePath();
  return s_exe_path;
}

bool EnsureDirectoryTree(const std::wstring& dir) {
  if (dir.empty()) {
    return false;
  }
  auto is_dir = [](const std::wstring& p) {
    const DWORD a = GetFileAttributesW(LongPathForWin32(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
  };
  if (is_dir(dir)) {
    return true;
  }
  // Find where the root ends so we never try to "create" C:\ or a UNC
  // share. Everything after the root is created component by component
  // (CreateDirectoryW creates one level, and \\?\ paths get no implicit
  // parent creation either).
  size_t root_end = 0;
  auto component_end = [&dir](size_t from) {
    size_t i = from;
    while (i < dir.size() && dir[i] != L'\\' && dir[i] != L'/') ++i;
    return i;
  };
  if (dir.compare(0, 8, L"\\\\?\\UNC\\") == 0) {
    root_end = component_end(component_end(8) + 1);  // server + share
  } else if (dir.compare(0, 4, L"\\\\?\\") == 0) {
    root_end = 7;  // verbatim drive root prefix (7 chars)
  } else if (dir.size() >= 2 && dir[1] == L':') {
    root_end = (dir.size() >= 3 && (dir[2] == L'\\' || dir[2] == L'/'))
                   ? 3
                   : 2;
  } else if (dir.compare(0, 2, L"\\\\") == 0) {
    root_end = component_end(component_end(2) + 1);  // server + share
  }
  for (size_t i = root_end; i < dir.size();) {
    const size_t end = component_end(i + 1);
    const std::wstring part = dir.substr(0, end);
    if (!part.empty() && !is_dir(part)) {
      CreateDirectoryW(LongPathForWin32(part).c_str(), nullptr);
    }
    i = end;
  }
  return is_dir(dir);
}

bool IsPortableMode() {
  static const bool s_portable =
      PortableFlagOnCommandLine() || PortableFileExists();
  return s_portable;
}

bool IsDevRuntime() {
  static const bool s_dev_runtime = DetectDevRuntime();
  return s_dev_runtime;
}

std::wstring NativeDataDir() {
  static const std::wstring s_dir = ComputeNativeDataDir();

  int expected = 0;
  if (!g_root_call_state.compare_exchange_strong(expected, 1)) {
    if (expected == 1 &&
        g_root_call_state.compare_exchange_strong(expected, 2)) {
      LogLine(L"[paths] data root = %s (portable=%s channel=%s)", s_dir.c_str(),
              IsPortableMode() ? L"yes" : L"no",
              IsDevRuntime() ? L"dev" : L"release");
    }
  }
  return s_dir;
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
  if (a.empty()) {
    return b;
  }
  if (a.back() == L'\\' || a.back() == L'/') {
    return a + b;
  }
  return a + L"\\" + b;
}

std::string NarrowUtf8(const std::wstring& ws) {
  if (ws.empty() || ws.size() > static_cast<size_t>(INT_MAX)) {
    return {};
  }
  const int src_len = static_cast<int>(ws.size());
  const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), src_len, nullptr, 0,
                                    nullptr, nullptr);
  if (n <= 0) {
    return std::string();
  }
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws.data(), src_len, out.data(), n, nullptr,
                      nullptr);
  return out;
}

std::wstring WidenUtf8(const std::string& s) {
  if (s.empty() || s.size() > static_cast<size_t>(INT_MAX)) {
    return {};
  }
  const int src_len = static_cast<int>(s.size());
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), src_len, nullptr, 0);
  if (n <= 0) {
    std::wstring fallback;
    fallback.reserve(s.size());
    for (unsigned char c : s) {
      fallback.push_back(static_cast<wchar_t>(c));
    }
    return fallback;
  }
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), src_len, out.data(), n);
  return out;
}

namespace {

bool DecodeCodePage(UINT cp, DWORD flags, const char* data, int len,
                    std::wstring* out) {
  if (!out || len < 0) {
    return false;
  }
  if (len == 0) {
    out->clear();
    return true;
  }
  const int n = MultiByteToWideChar(cp, flags, data, len, nullptr, 0);
  if (n <= 0) {
    return false;
  }
  out->assign(static_cast<size_t>(n), L'\0');
  return MultiByteToWideChar(cp, flags, data, len, out->data(), n) > 0;
}

bool EncodeCodePage(UINT cp, const std::wstring& text, std::string* out) {
  if (!out) {
    return false;
  }
  if (text.empty()) {
    out->clear();
    return true;
  }
  // WC_NO_BEST_FIT_CHARS + usedDefault: a character the code page cannot
  // represent must fail the encode, not silently become '?' (or a best-fit
  // lookalike) in the saved file (AUDIT2/3 ACP 写回变 ?). Both flags are
  // invalid for CP_UTF8, where every wchar is representable anyway.
  const DWORD flags = (cp == CP_UTF8) ? 0 : WC_NO_BEST_FIT_CHARS;
  BOOL used_default = FALSE;
  const int n = WideCharToMultiByte(cp, flags, text.c_str(),
                                    static_cast<int>(text.size()), nullptr, 0,
                                    nullptr,
                                    (cp == CP_UTF8) ? nullptr : &used_default);
  if (n <= 0 || used_default) {
    return false;
  }
  out->assign(static_cast<size_t>(n), '\0');
  used_default = FALSE;
  const int written = WideCharToMultiByte(
      cp, flags, text.c_str(), static_cast<int>(text.size()), out->data(), n,
      nullptr, (cp == CP_UTF8) ? nullptr : &used_default);
  return written > 0 && !used_default;
}

}  // namespace

bool DecodeTextFileBytes(const std::string& raw, std::wstring* out,
                         TextFileEncoding* detected) {
  if (!out) {
    return false;
  }
  TextFileEncoding enc = TextFileEncoding::Utf8;
  if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
      static_cast<unsigned char>(raw[1]) == 0xBB &&
      static_cast<unsigned char>(raw[2]) == 0xBF) {
    if (DecodeCodePage(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data() + 3,
                       static_cast<int>(raw.size() - 3), out) ||
        DecodeCodePage(CP_UTF8, 0, raw.data() + 3,
                       static_cast<int>(raw.size() - 3), out)) {
      enc = TextFileEncoding::Utf8Bom;
      if (detected) {
        *detected = enc;
      }
      return true;
    }
  }
  if (raw.size() >= 2 && ((raw.size() - 2) % 2 == 0) &&
      static_cast<unsigned char>(raw[0]) == 0xFF &&
      static_cast<unsigned char>(raw[1]) == 0xFE) {
    const size_t n = (raw.size() - 2) / 2;
    out->resize(n);
    std::memcpy(out->data(), raw.data() + 2, n * sizeof(wchar_t));
    enc = TextFileEncoding::Utf16Le;
    if (detected) {
      *detected = enc;
    }
    return true;
  }
  if (raw.size() >= 2 && ((raw.size() - 2) % 2 == 0) &&
      static_cast<unsigned char>(raw[0]) == 0xFE &&
      static_cast<unsigned char>(raw[1]) == 0xFF) {
    const size_t n = (raw.size() - 2) / 2;
    out->resize(n);
    for (size_t i = 0; i < n; ++i) {
      const unsigned char hi =
          static_cast<unsigned char>(raw[2 + i * 2]);
      const unsigned char lo =
          static_cast<unsigned char>(raw[2 + i * 2 + 1]);
      (*out)[i] = static_cast<wchar_t>((hi << 8) | lo);
    }
    enc = TextFileEncoding::Utf16Be;
    if (detected) {
      *detected = enc;
    }
    return true;
  }
  // BOM-less UTF-16 (AUDIT2/3): must be claimed before UTF-8/ACP, both of
  // which would "succeed" with NUL bytes mixed into the text. Saving then
  // rewrote the file in the misdetected encoding and destroyed the
  // original. Ambiguous NUL-bearing bytes fail the decode outright so the
  // caller's lossy-decode guard refuses to overwrite. Writing back uses
  // Utf16Le/Be, which adds the BOM the file was missing — the text is
  // preserved and the encoding becomes explicit.
  switch (DetectBomlessUtf16(raw)) {
    case BomlessUtf16::Le: {
      const size_t n = raw.size() / 2;
      out->resize(n);
      std::memcpy(out->data(), raw.data(), n * sizeof(wchar_t));
      if (detected) {
        *detected = TextFileEncoding::Utf16Le;
      }
      return true;
    }
    case BomlessUtf16::Be: {
      const size_t n = raw.size() / 2;
      out->resize(n);
      for (size_t i = 0; i < n; ++i) {
        const unsigned char hi = static_cast<unsigned char>(raw[i * 2]);
        const unsigned char lo = static_cast<unsigned char>(raw[i * 2 + 1]);
        (*out)[i] = static_cast<wchar_t>((hi << 8) | lo);
      }
      if (detected) {
        *detected = TextFileEncoding::Utf16Be;
      }
      return true;
    }
    case BomlessUtf16::AmbiguousNul:
      return false;
    case BomlessUtf16::None:
      break;
  }
  if (DecodeCodePage(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(),
                     static_cast<int>(raw.size()), out)) {
    enc = TextFileEncoding::Utf8;
    if (detected) {
      *detected = enc;
    }
    return true;
  }
  if (DecodeCodePage(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()),
                     out)) {
    enc = TextFileEncoding::Acp;
    if (detected) {
      *detected = enc;
    }
    return true;
  }
  return false;
}

bool EncodeTextFileBytes(const std::wstring& text, TextFileEncoding enc,
                         std::string* out) {
  if (!out) {
    return false;
  }
  switch (enc) {
    case TextFileEncoding::Utf8Bom: {
      std::string body;
      if (!EncodeCodePage(CP_UTF8, text, &body)) {
        return false;
      }
      out->assign("\xEF\xBB\xBF");
      out->append(body);
      return true;
    }
    case TextFileEncoding::Utf8:
      return EncodeCodePage(CP_UTF8, text, out);
    case TextFileEncoding::Acp:
      return EncodeCodePage(CP_ACP, text, out);
    case TextFileEncoding::Utf16Le: {
      out->assign("\xFF\xFE", 2);
      out->append(reinterpret_cast<const char*>(text.data()),
                  text.size() * sizeof(wchar_t));
      return true;
    }
    case TextFileEncoding::Utf16Be: {
      out->assign("\xFE\xFF", 2);
      for (wchar_t ch : text) {
        out->push_back(static_cast<char>((ch >> 8) & 0xFF));
        out->push_back(static_cast<char>(ch & 0xFF));
      }
      return true;
    }
  }
  return false;
}

// Per-write scratch name. A fixed "<path>.tmp" is shared state: two writers of
// the same file (UI thread saving while a worker saves, or two processes) both
// CREATE_ALWAYS the same handle target, so one truncates the other's bytes
// mid-write and the loser's MoveFileEx publishes a torn file. PID + a process
// wide counter keeps every in-flight write on its own file.
std::wstring AtomicTempPathFor(const std::wstring& path) {
  static std::atomic<unsigned long> s_seq{0};
  wchar_t suffix[48];
  swprintf_s(suffix, L".%lu.%lu.tmp", GetCurrentProcessId(),
             s_seq.fetch_add(1, std::memory_order_relaxed));
  return path + suffix;
}

namespace {

// Pending save failures for the UI toast drain (see paths_util.h).
// Queued, not single-slot: distinct files failing together each get
// reported (one per throttle window), and a throttled failure stays
// pending for re-report instead of being consumed and dropped.
std::mutex g_write_failure_mu;
lifeguard::SaveFailureNoticeQueue g_write_failures{
    lifeguard::kSaveFailureNoticeIntervalMs};

bool PathInsideDataDir(const std::wstring& path) {
  const std::wstring dir = NativeDataDir();
  if (dir.empty() || path.size() <= dir.size()) return false;
  if (_wcsnicmp(path.c_str(), dir.c_str(), dir.size()) != 0) return false;
  const wchar_t sep = path[dir.size()];
  return sep == L'\\' || sep == L'/';
}

void RecordWriteFailure(
    const std::wstring& path, DWORD error,
    lifeguard::SaveFailureKind kind = lifeguard::SaveFailureKind::WriteFailed) {
  LogLine(L"[paths] atomic write %s err=%lu path=%s",
          kind == lifeguard::SaveFailureKind::BackupDegraded
              ? L"backup degraded"
              : L"failed",
          static_cast<unsigned long>(error), path.c_str());
  if (!PathInsideDataDir(path)) return;
  std::lock_guard<std::mutex> lk(g_write_failure_mu);
  g_write_failures.Record(path, error, kind);
}

// Write all bytes + flush + close, checking every result. A FlushFileBuffers
// failure (disk full / media error / network drop) means the bytes are
// NOT durable even though WriteFile succeeded — publishing then would
// replace the good file with a possibly-empty one (AUDIT4 P1-4).
bool WriteFlushClose(HANDLE h, const std::string& data, DWORD* error_out) {
  size_t offset = 0;
  while (offset < data.size()) {
    const DWORD chunk = static_cast<DWORD>(
        (std::min)(data.size() - offset, size_t{1} << 30));
    DWORD written = 0;
    if (!WriteFile(h, data.data() + offset, chunk, &written, nullptr) ||
        written == 0) {
      *error_out = GetLastError();
      CloseHandle(h);
      return false;
    }
    offset += written;
  }
  if (!FlushFileBuffers(h)) {
    *error_out = GetLastError();
    CloseHandle(h);
    return false;
  }
  if (!CloseHandle(h)) {
    *error_out = GetLastError();
    return false;
  }
  return true;
}

}  // namespace

bool PollAtomicWriteFailureNotice(AtomicWriteFailure* out) {
  std::lock_guard<std::mutex> lk(g_write_failure_mu);
  return g_write_failures.Poll(GetTickCount64(), out);
}

void RecordSaveFailureNotice(const std::wstring& path, unsigned long error,
                             lifeguard::SaveFailureKind kind) {
  RecordWriteFailure(path, static_cast<DWORD>(error), kind);
}

bool NativeDataDirWritable() {
  const std::wstring dir = NativeDataDir();
  EnsureDirectoryTree(dir);
  const std::wstring probe = AtomicTempPathFor(
      JoinPath(dir, L".desktidy_write_probe"));
  HANDLE h = CreateFileW(LongPathForWin32(probe).c_str(), GENERIC_WRITE, 0,
                         nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY |
                             FILE_FLAG_DELETE_ON_CLOSE |
                             FILE_FLAG_WRITE_THROUGH,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    LogLine(L"[paths] data dir not writable err=%lu dir=%s",
            static_cast<unsigned long>(GetLastError()), dir.c_str());
    return false;
  }
  DWORD error = ERROR_SUCCESS;
  const bool ok = WriteFlushClose(h, "probe\n", &error);
  if (!ok) {
    LogLine(L"[paths] data dir probe write failed err=%lu dir=%s",
            static_cast<unsigned long>(error), dir.c_str());
  }
  return ok;
}

bool AtomicWriteUtf8File(const std::wstring& path, const std::string& utf8,
                         bool keep_bak, bool restrict_owner,
                         bool bak_requires_valid_json) {
  if (path.empty()) {
    return false;
  }
  const std::wstring tmp = AtomicTempPathFor(path);
  HANDLE h = CreateFileW(LongPathForWin32(tmp).c_str(), GENERIC_WRITE, 0,
                         nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    RecordWriteFailure(path, GetLastError());
    return false;
  }
  DWORD error = ERROR_SUCCESS;
  if (!WriteFlushClose(h, utf8, &error)) {
    DeleteFileW(LongPathForWin32(tmp).c_str());
    RecordWriteFailure(path, error);
    return false;
  }
  if (restrict_owner && !RestrictFileToCurrentUser(tmp)) {
    // Callers passing restrict_owner write secrets (private keys, session
    // token, DPAPI bundles): never publish them with a default ACL.
    LogLine(L"[paths] restrict-owner failed, refusing write: %s",
            path.c_str());
    DeleteFileW(LongPathForWin32(tmp).c_str());
    RecordWriteFailure(path, ERROR_ACCESS_DENIED);
    return false;
  }
  if (keep_bak) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(LongPathForWin32(path).c_str(),
                             GetFileExInfoStandard, &fad) &&
        !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        (fad.nFileSizeHigh != 0 || fad.nFileSizeLow != 0)) {
      bool promote = true;
      if (bak_requires_valid_json) {
        // 提升前校验：现有主文件已损坏/截断时不提升，保住上一份好 .bak。
        // 读不出（锁定/超限）同样不提升——宁可 .bak 旧一版，不可被污染。
        std::string current;
        promote = ReadUtf8FileStrict(path, &current) &&
                  JsonTextLooksComplete(current);
        if (!promote) {
          LogLine(L"[paths] skip .bak promotion, main file not valid JSON: %s",
                  path.c_str());
        }
      }
      if (promote) {
        // Copy to a unique temp, flush it, then rename over .bak: a
        // failed/torn copy (disk full, second writer racing the same
        // .bak, power loss) must not destroy the previous good .bak.
        // But a promotion failure must not block publishing the new
        // main file either (AUDIT5 P1-3): when the disk has room for
        // the new file but not a second copy of the old one, refusing
        // to publish makes every save fail forever. Degrade to
        // publish-without-fresh-backup, keep the old .bak, and record
        // a BackupDegraded notice so the user hears about it distinctly
        // from a save failure.
        const std::wstring bak = path + L".bak";
        const std::wstring bak_tmp = AtomicTempPathFor(bak);
        DWORD bak_error = ERROR_SUCCESS;
        bool bak_ok = CopyFileW(LongPathForWin32(path).c_str(),
                                LongPathForWin32(bak_tmp).c_str(), FALSE) !=
                      FALSE;
        if (!bak_ok) {
          bak_error = GetLastError();
        }
        if (bak_ok) {
          // 剥离可能从源文件继承的只读属性，确保后续 GENERIC_WRITE 刷盘与失败清理 DeleteFileW 可用
          SetFileAttributesW(LongPathForWin32(bak_tmp).c_str(),
                             FILE_ATTRIBUTE_NORMAL);
          // CopyFile does not flush: without FlushFileBuffers the
          // renamed .bak can be torn by a crash/power loss even though
          // the main file's temp was flushed (AUDIT5 P1-3). Reopen for
          // write access (FlushFileBuffers requires it) and flush.
          HANDLE bh = CreateFileW(LongPathForWin32(bak_tmp).c_str(),
                                  GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE |
                                      FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
          if (bh == INVALID_HANDLE_VALUE) {
            bak_ok = false;
            bak_error = GetLastError();
          } else {
            if (!FlushFileBuffers(bh)) {
              bak_ok = false;
              bak_error = GetLastError();
            }
            CloseHandle(bh);
          }
        }
        if (bak_ok && restrict_owner &&
            !RestrictFileToCurrentUser(bak_tmp)) {
          // A secret's backup must be as tight as the main file. The
          // loose-ACL temp is deleted below; the old tight .bak stays.
          bak_ok = false;
          bak_error = ERROR_ACCESS_DENIED;
        }
        if (bak_ok &&
            !MoveFileExW(LongPathForWin32(bak_tmp).c_str(),
                         LongPathForWin32(bak).c_str(),
                         MOVEFILE_REPLACE_EXISTING |
                             MOVEFILE_WRITE_THROUGH)) {
          bak_ok = false;
          bak_error = GetLastError();
        }
        if (!bak_ok) {
          DeleteFileW(LongPathForWin32(bak_tmp).c_str());
          LogLine(L"[paths] .bak promotion failed err=%lu, publishing "
                  L"without fresh backup: %s",
                  static_cast<unsigned long>(bak_error), path.c_str());
          RecordWriteFailure(path, bak_error,
                             lifeguard::SaveFailureKind::BackupDegraded);
          // Fall through: publish the new main file.
        }
      }
    }
  }
  if (!MoveFileExW(LongPathForWin32(tmp).c_str(),
                   LongPathForWin32(path).c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    const DWORD move_error = GetLastError();
    DeleteFileW(LongPathForWin32(tmp).c_str());
    RecordWriteFailure(path, move_error);
    return false;
  }
  return true;
}

std::string EscapeJsonUtf8(const std::string& s) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          out += "\\u00";
          out.push_back(kHex[(c >> 4) & 0x0F]);
          out.push_back(kHex[c & 0x0F]);
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

std::wstring EscapeJsonWide(const std::wstring& s) {
  static constexpr wchar_t kHex[] = L"0123456789abcdef";
  std::wstring out;
  out.reserve(s.size() + 8);
  for (wchar_t c : s) {
    switch (c) {
      case L'\\':
        out += L"\\\\";
        break;
      case L'"':
        out += L"\\\"";
        break;
      case L'\b':
        out += L"\\b";
        break;
      case L'\f':
        out += L"\\f";
        break;
      case L'\n':
        out += L"\\n";
        break;
      case L'\r':
        out += L"\\r";
        break;
      case L'\t':
        out += L"\\t";
        break;
      default:
        if (c < 0x20 || c == 0x2028 || c == 0x2029) {
          out += L"\\u";
          out.push_back(kHex[(c >> 12) & 0x0F]);
          out.push_back(kHex[(c >> 8) & 0x0F]);
          out.push_back(kHex[(c >> 4) & 0x0F]);
          out.push_back(kHex[c & 0x0F]);
        } else {
          out.push_back(c);
        }
        break;
    }
  }
  return out;
}

std::string UnescapeJsonUtf8(const std::string& body) {
  std::string out;
  out.reserve(body.size());
  size_t i = 0;
  while (i < body.size()) {
    const char c = body[i];
    if (c != '\\' || i + 1 >= body.size()) {
      out.push_back(c);
      ++i;
      continue;
    }
    const char esc = body[i + 1];
    i += 2;
    switch (esc) {
      case '"':
        out.push_back('"');
        break;
      case '\\':
        out.push_back('\\');
        break;
      case '/':
        out.push_back('/');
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
      case 'u': {
        // \uXXXX, possibly the high half of a surrogate pair.
        auto hex4 = [&](size_t at, unsigned* v) {
          if (at + 4 > body.size()) {
            return false;
          }
          unsigned code = 0;
          for (size_t k = 0; k < 4; ++k) {
            const char h = body[at + k];
            code <<= 4;
            if (h >= '0' && h <= '9') {
              code |= static_cast<unsigned>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
              code |= static_cast<unsigned>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
              code |= static_cast<unsigned>(h - 'A' + 10);
            } else {
              return false;
            }
          }
          *v = code;
          return true;
        };
        unsigned code = 0;
        if (!hex4(i, &code)) {
          out.push_back('u');  // malformed: keep it literal, never drop text
          break;
        }
        i += 4;
        if (code >= 0xD800 && code <= 0xDBFF && i + 6 <= body.size() &&
            body[i] == '\\' && body[i + 1] == 'u') {
          unsigned low = 0;
          if (hex4(i + 2, &low) && low >= 0xDC00 && low <= 0xDFFF) {
            code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
            i += 6;
          }
        }
        // wchar_t is UTF-16 on Windows, so a code point above the BMP must be
        // written as a surrogate PAIR — casting it to a single wchar_t
        // truncates it (emoji came out as garbage).
        std::wstring wide;
        if (code <= 0xFFFF) {
          wide.push_back(static_cast<wchar_t>(code));
        } else {
          const unsigned v = code - 0x10000;
          wide.push_back(static_cast<wchar_t>(0xD800 + (v >> 10)));
          wide.push_back(static_cast<wchar_t>(0xDC00 + (v & 0x3FF)));
        }
        out += NarrowUtf8(wide);
        break;
      }
      default:
        out.push_back(esc);
        break;
    }
  }
  return out;
}

bool FileMissingOrTiny(const std::wstring& path, std::uint32_t min_bytes) {
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(LongPathForWin32(path).c_str(),
                            GetFileExInfoStandard, &fad) ||
      (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    return true;
  }
  if (fad.nFileSizeHigh != 0) {
    return false;
  }
  return fad.nFileSizeLow < min_bytes;
}

bool ReadUtf8FileStrict(const std::wstring& path, std::string* out,
                        bool* exists) {
  if (exists) {
    *exists = false;
  }
  if (!out) {
    return false;
  }
  out->clear();
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(LongPathForWin32(path).c_str(),
                            GetFileExInfoStandard, &fad) ||
      (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    return false;  // 不存在（或不是文件）
  }
  if (exists) {
    *exists = true;
  }
  HANDLE h = CreateFileW(
      LongPathForWin32(path).c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;  // 存在却打不开（锁定/权限）
  }
  LARGE_INTEGER sz{};
  if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 ||
      sz.QuadPart > 8 * 1024 * 1024) {
    CloseHandle(h);
    return false;
  }
  if (sz.QuadPart == 0) {
    CloseHandle(h);
    return true;  // 空文件：读到了，内容为空（由调用方判损坏/合法）
  }
  std::string buf(static_cast<size_t>(sz.QuadPart), '\0');
  DWORD read = 0;
  const BOOL ok =
      ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr);
  CloseHandle(h);
  if (!ok || read != buf.size()) {
    return false;  // 短读：内容不可信
  }
  *out = std::move(buf);
  return true;
}

bool StoreDiskMainLooksCorrupt(const std::wstring& path) {
  std::string current;
  bool exists = false;
  if (!ReadUtf8FileStrict(path, &current, &exists)) {
    return exists;  // 存在却读不出 → 损坏口径；不存在 → 可写
  }
  if (current.empty()) {
    return false;
  }
  return !JsonTextLooksComplete(current);
}

namespace {

bool DirExistsW(const std::wstring& path) {
  const DWORD a = GetFileAttributesW(LongPathForWin32(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring MirrorDesktidyTree(const std::wstring& exe_dir) {
  // E:\Desktidy\native\build\Release ↔ E:\Desktidy-cpp\native\build\Release
  const std::wstring a = L"\\Desktidy\\";
  const std::wstring b = L"\\Desktidy-cpp\\";
  size_t p = exe_dir.find(a);
  if (p != std::wstring::npos) {
    std::wstring out = exe_dir;
    out.replace(p, a.size(), b);
    return out;
  }
  p = exe_dir.find(b);
  if (p != std::wstring::npos) {
    std::wstring out = exe_dir;
    out.replace(p, b.size(), a);
    return out;
  }
  // Case-insensitive fallback for mixed casing on Windows paths.
  std::wstring lower = exe_dir;
  for (auto& ch : lower) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  const std::wstring la = L"\\desktidy\\";
  const std::wstring lb = L"\\desktidy-cpp\\";
  p = lower.find(la);
  if (p != std::wstring::npos && lower.find(lb) == std::wstring::npos) {
    std::wstring out = exe_dir;
    out.replace(p, la.size(), L"\\Desktidy-cpp\\");
    return out;
  }
  p = lower.find(lb);
  if (p != std::wstring::npos) {
    std::wstring out = exe_dir;
    out.replace(p, lb.size(), L"\\Desktidy\\");
    return out;
  }
  return {};
}

bool CopyIfDestSparse(const std::wstring& src_file, const std::wstring& dst_file,
                      std::uint32_t min_bytes) {
  if (FileMissingOrTiny(src_file, min_bytes)) {
    return false;
  }
  if (!FileMissingOrTiny(dst_file, min_bytes)) {
    return false;
  }
  if (!CopyFileW(LongPathForWin32(src_file).c_str(),
                 LongPathForWin32(dst_file).c_str(), FALSE)) {
    return false;
  }
  LogLine(L"[paths] adopted orphan %s -> %s", src_file.c_str(),
          dst_file.c_str());
  return true;
}

}  // namespace

bool AdoptOrphanPortableSidecarOnce() {
  if (IsPortableMode()) {
    return false;
  }
  const std::wstring dest_root = NativeDataDir();
  const std::wstring marker =
      JoinPath(dest_root, L"adopted_portable_sidecar.done");
  if (!FileMissingOrTiny(marker, 1)) {
    return false;
  }

  std::vector<std::wstring> sources;
  const std::wstring exe_data = JoinPath(NativeExeDir(), L"data");
  if (DirExistsW(exe_data)) {
    sources.push_back(exe_data);
  }
  const std::wstring mirror = MirrorDesktidyTree(NativeExeDir());
  if (!mirror.empty()) {
    const std::wstring mirror_data = JoinPath(mirror, L"data");
    if (DirExistsW(mirror_data) && mirror_data != exe_data &&
        mirror_data != dest_root) {
      sources.push_back(mirror_data);
    }
  }

  // Sparse-only adopt: never clobber a non-empty LocalAppData file.
  static const wchar_t* kSparseFiles[] = {
      L"page_folders.json",
      L"whitelist.json",
      L"dock_items.json",
  };
  bool any = false;
  for (const auto& src_root : sources) {
    for (const wchar_t* name : kSparseFiles) {
      if (CopyIfDestSparse(JoinPath(src_root, name), JoinPath(dest_root, name),
                           24)) {
        any = true;
      }
    }
  }

  HANDLE h = CreateFileW(LongPathForWin32(marker).c_str(), GENERIC_WRITE, 0,
                         nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    const char ok[] = "1\n";
    DWORD w = 0;
    WriteFile(h, ok, 2, &w, nullptr);
    CloseHandle(h);
  }
  return any;
}

// --- file ACL hardening -----------------------------------------------------
// The default ACL on %LOCALAPPDATA%\DeskTidy\*.json inherits whatever the
// parent grants, which on shared machines can include other local users. The
// vault session file holds a bearer token plus the KDF salt and key_check —
// enough to grind the master password offline — so it gets an explicit,
// owner-only DACL.
//
// Built with SetEntriesInAclW (advapi32) rather than an SDDL string: the
// SDDL helper lives in sddl.lib, which is not present on every build image and
// broke CI with LNK1181. This path needs nothing beyond advapi32.
bool RestrictFileToCurrentUser(const std::wstring& path) {
  if (path.empty()) {
    return false;
  }
  // Current user's SID.
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return false;
  }
  std::vector<BYTE> sid_buf;
  DWORD need = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &need);
  if (need == 0) {
    CloseHandle(token);
    return false;
  }
  sid_buf.resize(need);
  const BOOL got = GetTokenInformation(token, TokenUser, sid_buf.data(), need,
                                       &need);
  CloseHandle(token);
  if (!got) {
    return false;
  }
  auto* user = reinterpret_cast<TOKEN_USER*>(sid_buf.data());

  // EXPLICIT_ACCESS: full control for the current user, nothing else. Setting
  // it with SET_ACCESS (not GRANT) plus PROTECTED_DACL below drops the
  // inherited entries, so "everyone else" ends up with no access at all.
  EXPLICIT_ACCESSW ea{};
  ea.grfAccessPermissions = GENERIC_ALL;
  ea.grfAccessMode = SET_ACCESS;
  ea.grfInheritance = NO_INHERITANCE;
  ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
  ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(user->User.Sid);

  PACL acl = nullptr;
  if (SetEntriesInAclW(1, &ea, nullptr, &acl) != ERROR_SUCCESS || !acl) {
    return false;
  }
  const std::wstring lp_path = LongPathForWin32(path);
  LPWSTR p = const_cast<LPWSTR>(lp_path.c_str());
  // PROTECTED_DACL_SECURITY_INFORMATION stops inheritance from the parent.
  const DWORD rc = SetNamedSecurityInfoW(
      p, SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
      nullptr, acl, nullptr);
  LocalFree(acl);
  return rc == ERROR_SUCCESS;
}
