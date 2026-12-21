#pragma once

#include "lifecycle_guard.h"

#include <atomic>
#include <cstdint>
#include <string>

std::wstring NativeDataDir();
std::wstring JoinPath(const std::wstring& a, const std::wstring& b);

// Long-path form for Win32 file APIs (AUDIT4 part2 P1-6). The executables
// carry a longPathAware manifest (src/app.manifest), but that only lifts
// MAX_PATH when the system LongPathsEnabled policy is also on — the
// verbatim prefix lifts it unconditionally, so high-risk surfaces (data
// dir, notes, exports, private-key store: everything funnelling through
// AtomicWriteUtf8File / ReadUtf8FileStrict) pass paths through here at the
// API call site. Rules, deliberately conservative because \\?\ disables
// all path normalisation:
//   * already \\?\ or \\.\            -> unchanged
//   * shorter than 240 chars          -> unchanged (MAX_PATH headroom for
//                                        .bak / .tmp suffixes added later)
//   * drive-absolute C:\... / C:/...  -> \\?\C:\... (slashes normalised)
//   * UNC \\server\share\...          -> \\?\UNC\server\share\...
//   * relative, drive-relative, or containing "." / ".." components ->
//     unchanged: \\?\ cannot express them, and rewriting them wrong would
//     be worse than the longPathAware manifest path. Callers that must not
//     silently truncate check length themselves and report.
// Pure logic (no Win32), unit-tested headless: tests/test_long_path.cpp.
inline std::wstring LongPathForWin32(const std::wstring& path) {
  if (path.size() < 240) {
    return path;
  }
  if (path.compare(0, 4, L"\\\\?\\") == 0 ||
      path.compare(0, 4, L"\\\\.\\") == 0) {
    return path;
  }
  // Reject "." / ".." components: verbatim paths do not resolve them.
  for (size_t i = 0; i < path.size();) {
    size_t j = i;
    while (j < path.size() && path[j] != L'\\' && path[j] != L'/') ++j;
    const size_t len = j - i;
    if ((len == 1 && path[i] == L'.') ||
        (len == 2 && path[i] == L'.' && path[i + 1] == L'.')) {
      return path;
    }
    i = j + 1;
  }
  auto verbatim = [](const std::wstring& prefix, const std::wstring& rest) {
    std::wstring out = prefix;
    out.reserve(prefix.size() + rest.size());
    for (wchar_t c : rest) {
      out.push_back(c == L'/' ? L'\\' : c);
    }
    return out;
  };
  const bool drive_letter =
      (path[0] >= L'A' && path[0] <= L'Z') ||
      (path[0] >= L'a' && path[0] <= L'z');
  if (drive_letter && path[1] == L':' &&
      (path[2] == L'\\' || path[2] == L'/')) {
    return verbatim(L"\\\\?\\", path);
  }
  if (path[0] == L'\\' && path[1] == L'\\') {
    return verbatim(L"\\\\?\\UNC\\", path.substr(2));
  }
  return path;
}
std::string NarrowUtf8(const std::wstring& ws);
std::wstring WidenUtf8(const std::string& s);

// Text file encoding for notes (P0-4). Detect on open; write back same codec.
enum class TextFileEncoding {
  Utf8,
  Utf8Bom,
  Acp,    // Windows ANSI (GBK on zh-CN)
  Utf16Le,
  Utf16Be,
};

// BOM-less UTF-16 detection (AUDIT2/3 数据丢失批). A UTF-16LE/BE file with
// no BOM used to "successfully" decode as UTF-8/ACP with NUL bytes mixed in,
// and saving then rewrote the original in the misdetected encoding. Pure
// logic, headless-testable. Deliberately conservative: it only claims
// UTF-16 when NUL bytes sit on one consistent side of every pair *and* the
// resulting code points look like text (ASCII structure chars are the
// strongest signal). Pure-CJK UTF-16 with no ASCII at all is
// indistinguishable from GBK byte pairs, so it is not claimed here.
//   None         — no NUL bytes; not BOM-less UTF-16 (normal UTF-8/ACP path)
//   Le / Be      — confident BOM-less UTF-16
//   AmbiguousNul — NUL bytes present but no confident reading: binary or
//                  corrupt text. Decode must fail so callers refuse to
//                  overwrite the original instead of saving mojibake.
enum class BomlessUtf16 { None, Le, Be, AmbiguousNul };

inline BomlessUtf16 DetectBomlessUtf16(const std::string& raw) {
  bool has_nul = false;
  for (char c : raw) {
    if (c == '\0') {
      has_nul = true;
      break;
    }
  }
  if (!has_nul) {
    return BomlessUtf16::None;
  }
  if (raw.size() < 2 || (raw.size() % 2) != 0) {
    return BomlessUtf16::AmbiguousNul;
  }
  const size_t pairs = raw.size() / 2;
  auto plausible = [](unsigned cp) {
    return cp == 0x09 || cp == 0x0A || cp == 0x0D ||
           (cp >= 0x20 && cp <= 0x7E) ||          // ASCII printable
           (cp >= 0x2000 && cp <= 0x206F) ||      // general punctuation
           (cp >= 0x3000 && cp <= 0x30FF) ||      // CJK punct / kana
           (cp >= 0x3400 && cp <= 0x9FFF) ||      // CJK unified
           (cp >= 0xAC00 && cp <= 0xD7A3) ||      // Hangul syllables
           (cp >= 0xF900 && cp <= 0xFAFF) ||      // CJK compat ideographs
           (cp >= 0xFF00 && cp <= 0xFF65);        // fullwidth forms
  };
  size_t le_ascii = 0, be_ascii = 0;    // pair decodes to ASCII printable/ws
  size_t le_struct = 0, be_struct = 0;  // pair decodes to \t \r \n
  size_t le_plausible = 0, be_plausible = 0;
  for (size_t i = 0; i < pairs; ++i) {
    const unsigned b0 = static_cast<unsigned char>(raw[i * 2]);
    const unsigned b1 = static_cast<unsigned char>(raw[i * 2 + 1]);
    const unsigned le = b0 | (b1 << 8);
    const unsigned be = (b0 << 8) | b1;
    if (plausible(le)) ++le_plausible;
    if (plausible(be)) ++be_plausible;
    if (b1 == 0 && plausible(b0) && b0 < 0x80) ++le_ascii;
    if (b0 == 0 && plausible(b1) && b1 < 0x80) ++be_ascii;
    if (le == 0x09 || le == 0x0A || le == 0x0D) ++le_struct;
    if (be == 0x09 || be == 0x0A || be == 0x0D) ++be_struct;
  }
  // Surrogate pairs (emoji etc.) count as implausible above; allow a small
  // implausible share so an emoji-bearing note still detects.
  auto mostly_plausible = [pairs](size_t n) {
    return n * 10 >= pairs * 9;  // >= 90%
  };
  // A structural char (\n) on one side is near-conclusive: the byte-swapped
  // reading would need a U+0A00-style code point at every line break.
  if (le_struct >= 1 && be_struct == 0 && mostly_plausible(le_plausible)) {
    return BomlessUtf16::Le;
  }
  if (be_struct >= 1 && le_struct == 0 && mostly_plausible(be_plausible)) {
    return BomlessUtf16::Be;
  }
  // No line breaks (single-line file): require several ASCII pairs all on
  // one side and none on the other (a stray U+xx00 ideograph like 一 can
  // fake one ASCII pair on the wrong side, hence >= 2 and strictly more).
  if (le_ascii >= 2 && le_ascii > be_ascii && mostly_plausible(le_plausible)) {
    return BomlessUtf16::Le;
  }
  if (be_ascii >= 2 && be_ascii > le_ascii && mostly_plausible(be_plausible)) {
    return BomlessUtf16::Be;
  }
  return BomlessUtf16::AmbiguousNul;
}

// Decode file bytes → UTF-16. Tries utf-8-sig, utf-16 (BOM or BOM-less),
// utf-8, ACP. Returns false when no codec can read the bytes faithfully
// (incl. NUL-bearing bytes with no confident UTF-16 reading); callers must
// refuse to overwrite the original in that case.
bool DecodeTextFileBytes(const std::string& raw, std::wstring* out,
                         TextFileEncoding* detected);
// Encode UTF-16 → bytes using *enc* (ACP uses CP_ACP). Returns false when
// the target encoding cannot represent some character (e.g. emoji into a
// GBK/ACP file) instead of silently substituting '?' (AUDIT2 ACP 变 ?).
bool EncodeTextFileBytes(const std::wstring& text, TextFileEncoding enc,
                         std::string* out);

// U4 portable mode. True when the exe directory contains `portable.txt` or the
// command line carries `--portable`. When portable, NativeDataDir() resolves to
// `<exe dir>\data` instead of %LOCALAPPDATA%\DeskTidyNative (Python semantics).
bool IsPortableMode();
// True when running from the local source/CMake build tree (or `--dev`),
// false when running from an installed release package (or `--release-mode`).
bool IsDevRuntime();
// Directory of the running exe (no trailing slash), resolved once.
std::wstring NativeExeDir();
// Full path of the running exe, resolved once with a dynamically grown
// buffer (a fixed MAX_PATH buffer silently truncated deep portable
// installs, and sibling exe / asset lookup then failed).
std::wstring NativeExePath();
// Create dir and any missing parents, long-path safe. True when the
// directory exists afterwards.
bool EnsureDirectoryTree(const std::wstring& dir);

// Atomic UTF-8 write: unique temp + flush + MoveFileEx replace (optional .bak).
// 当 restrict_owner 为 true 时，在落盘替换前先对临时文件收紧 DACL 仅允许当前用户访问。
// 当 bak_requires_valid_json 为 true 时（JSON store 专用），提升 .bak 前先校验
// 现有主文件结构完整（JsonTextLooksComplete）：主文件已损坏/截断时不提升，
// 避免把损坏内容覆盖掉上一份好 .bak。非 JSON 载荷（笔记正文、DPAPI 包）
// 不传此参，行为不变。
// .bak 提升失败（磁盘将满装不下第二份副本等）只降级为「无新备份发布」并
// 记录 BackupDegraded 通知，绝不拒绝发布新主文件（AUDIT5 P1-3：拒绝发布
// 会把磁盘将满变成永远存不了）；旧 .bak 保持不动。
bool AtomicWriteUtf8File(const std::wstring& path, const std::string& utf8,
                         bool keep_bak = true, bool restrict_owner = false,
                         bool bak_requires_valid_json = false);

// Data-directory writability probe (AUDIT4 P1-5): creates, writes,
// flushes and deletes a unique probe file inside NativeDataDir().
// Portable mode already fell back when its dir was unwritable, but the
// LocalAppData dir was only CreateDirectory'd — a read-only/full data
// dir made every save silently vanish on restart. Callers toast once
// at startup when this returns false. Not cached: disk state changes.
bool NativeDataDirWritable();

// Save-failure notices for paths inside NativeDataDir() (config/state
// stores). Save* callers mostly ignore the bool, so failures are queued
// here (lifeguard::SaveFailureNoticeQueue) and each process drains them
// on a timer for a throttled toast (disk full / read-only). A failure
// inside the throttle window stays pending and is re-reported by a later
// drain instead of being consumed and dropped (AUDIT5 part1). Exports
// and note bodies outside the data dir are not recorded — their callers
// already report.
using AtomicWriteFailure = lifeguard::SaveFailureNotice;
// True when a notice may be shown now (throttle window elapsed); it is
// removed from the queue. False = nothing pending, or throttled with the
// notice retained for re-report.
bool PollAtomicWriteFailureNotice(AtomicWriteFailure* out);
// Record a save failure that did not go through AtomicWriteUtf8File
// (e.g. the prefs degraded-store guard refusing the write) into the same
// queue/throttle, so it shares the re-report behaviour instead of a
// second inconsistent throttle. No-op outside NativeDataDir().
void RecordSaveFailureNotice(const std::wstring& path, unsigned long error,
                             lifeguard::SaveFailureKind kind);

// ---------------------------------------------------------------------------
// Store loaded_ok 守卫（审计 #2，仿验证器 local_loaded_ 口径）
// ---------------------------------------------------------------------------
// 每个 JSON store 在 Load 时记录内存是否与磁盘完整对齐：
//   Ok       — 文件不存在（合法空/默认）或主文件完整解析，或主文件损坏但
//              已从完整 .bak 恢复（保存即修复主文件，.bak 不被污染）。
//   Degraded — 主文件存在却读不出/部分解析，且 .bak 也救不回完整数据：
//              内存只是降级展示，Save 拒绝全量覆盖主文件（force 除外）。
//   Unknown  — 本进程尚未 Load 过该 store：Save 前由 store 做一次磁盘
//              结构校验（StoreDiskMainLooksCorrupt），主文件损坏则拒绝。
// force 仅供显式权威覆盖：导入配置、快照恢复、Python 迁移、用户确认重置。
enum class StoreLoadState { Unknown, Ok, Degraded };

class StoreLoadedGuard {
 public:
  StoreLoadState state() const {
    return state_.load(std::memory_order_acquire);
  }
  bool loaded_ok() const { return state() == StoreLoadState::Ok; }
  void MarkLoaded(bool complete) {
    state_.store(complete ? StoreLoadState::Ok : StoreLoadState::Degraded,
                 std::memory_order_release);
  }
  void MarkSaved() { state_.store(StoreLoadState::Ok, std::memory_order_release); }
  // saving_empty/disk_nonempty/allow_empty：空表覆盖拦截（验证器口径）。
  // 仅白名单等「变空即丢保护」store 传入 saving_empty；allow_empty
  // 只在用户显式删到空（对话框保存）时传 true。
  bool CanSave(bool force, bool saving_empty = false,
               bool disk_nonempty = false, bool allow_empty = false) const {
    if (force) {
      return true;
    }
    if (state() == StoreLoadState::Degraded) {
      return false;
    }
    if (saving_empty && disk_nonempty && !allow_empty) {
      return false;
    }
    return true;
  }

 private:
  std::atomic<StoreLoadState> state_{StoreLoadState::Unknown};
};

// 结构完整性校验（纯逻辑，可移植测试）：BOM/空白后须为 { 或 [ 起头，
// 括号配平且类型匹配，字符串终止且转义合法，根闭合后只有空白，
// 无 NUL/裸控制字符。截断、半截写入、全 NUL、尾部垃圾均判不完整。
// 不校验字段语义——各 store 在此之上再查自己的必填结构。
inline bool JsonTextLooksComplete(const std::string& s) {
  size_t i = 0;
  if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF &&
      static_cast<unsigned char>(s[1]) == 0xBB &&
      static_cast<unsigned char>(s[2]) == 0xBF) {
    i = 3;
  }
  auto skip_ws = [&]() {
    while (i < s.size() &&
           (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
      ++i;
    }
  };
  skip_ws();
  if (i >= s.size() || (s[i] != '{' && s[i] != '[')) {
    return false;
  }
  // Expected closers, innermost last. Cap depth so a hostile run of
  // brackets cannot grow this without bound.
  char stack[512];
  size_t depth = 0;
  bool root_closed = false;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (root_closed) {
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        return false;  // trailing garbage after the root value
      }
      ++i;
      continue;
    }
    if (c == '"') {
      ++i;
      bool closed = false;
      while (i < s.size()) {
        const unsigned char ch = static_cast<unsigned char>(s[i]);
        if (ch == '"') {
          closed = true;
          ++i;
          break;
        }
        if (ch < 0x20) {
          return false;  // raw control char (incl. NUL) inside a string
        }
        if (ch == '\\') {
          if (i + 1 >= s.size()) {
            return false;
          }
          const char esc = s[i + 1];
          if (esc == 'u') {
            if (i + 5 >= s.size()) {
              return false;
            }
            for (size_t k = i + 2; k <= i + 5; ++k) {
              const char h = s[k];
              const bool hex = (h >= '0' && h <= '9') ||
                               (h >= 'a' && h <= 'f') ||
                               (h >= 'A' && h <= 'F');
              if (!hex) {
                return false;
              }
            }
            i += 6;
            continue;
          }
          if (esc != '"' && esc != '\\' && esc != '/' && esc != 'b' &&
              esc != 'f' && esc != 'n' && esc != 'r' && esc != 't') {
            return false;
          }
          i += 2;
          continue;
        }
        ++i;
      }
      if (!closed) {
        return false;  // unterminated string (truncated write)
      }
      continue;
    }
    if (c == '{' || c == '[') {
      if (depth >= sizeof(stack)) {
        return false;
      }
      stack[depth++] = (c == '{') ? '}' : ']';
      ++i;
      continue;
    }
    if (c == '}' || c == ']') {
      if (depth == 0 || stack[depth - 1] != static_cast<char>(c)) {
        return false;  // mismatched closer
      }
      --depth;
      ++i;
      if (depth == 0) {
        root_closed = true;
      }
      continue;
    }
    if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') {
      return false;  // NUL / control bytes outside strings
    }
    ++i;
  }
  return root_closed;
}

// 严格读单个文件（不回退 .bak）：区分「不存在」与「存在却读不出」。
// 返回 true 表示完整读到（空文件也算读到，out 为空）；exists（可空）
// 表示文件存在（目录不算）。超 8MiB 视为读不出（exists=true）。
bool ReadUtf8FileStrict(const std::wstring& path, std::string* out,
                        bool* exists = nullptr);

// Save 前磁盘校验（guard 为 Unknown 时用）：主文件存在、非空，且读不出
// 或结构不完整 → true（拒绝覆盖）。不存在/为空/完整 → false。
// 注意空文件在此不算损坏（Unknown 路径无法区分合法空与截断空，
// 正常路径都先 Load，由 Load 的 Degraded 判定兜住截断空）。
bool StoreDiskMainLooksCorrupt(const std::wstring& path);

// Unique scratch path for a manual temp-write-then-replace sequence, e.g. a
// caller that needs extra checks before promoting the file. Every call returns
// a different name, so concurrent writers of the same target never share a
// scratch file.
std::wstring AtomicTempPathFor(const std::wstring& path);

// Escape a UTF-8 string for embedding inside a JSON "..." value.
std::string EscapeJsonUtf8(const std::string& s);

// Wide twin of EscapeJsonUtf8 (same escapes, plus U+2028/U+2029 so the
// result is also safe inside a JS string literal in WebView messages).
std::wstring EscapeJsonWide(const std::wstring& s);

// Decode a JSON string body (the text between the quotes, escapes still
// present) into UTF-8. Handles \" \\ \/ \b \f \n \r \t and \uXXXX (including
// surrogate pairs). Python's json.dump defaults to ensure_ascii=True, so every
// non-ASCII title/path arrives as \uXXXX — decoders that only unescape \\ and
// \" turn those into literal "u5DE5" text.
std::string UnescapeJsonUtf8(const std::string& body);

// True when path is missing or its size is below min_bytes (treat as empty).
bool FileMissingOrTiny(const std::wstring& path, std::uint32_t min_bytes = 8);

// Restrict a file to the current user (remove inherited ACEs, grant only the
// owner full control). Used for files that carry credentials material: the
// session token and the KDF salt + key_check, which together allow an offline
// dictionary attack on the master password. Best-effort: returns false when
// the ACL could not be applied, and callers must still write the file.
bool RestrictFileToCurrentUser(const std::wstring& path);

// One-shot: when running non-portable, copy sparse user files (e.g.
// page_folders.json) from orphan portable sidecars (<exe>\data and the
// Desktidy ↔ Desktidy-cpp mirror build tree). Prevents "settings vanished"
// after switching portable debug builds → installed LocalAppData.
bool AdoptOrphanPortableSidecarOnce();
