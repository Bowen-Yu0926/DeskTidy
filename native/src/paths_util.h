#pragma once

#include <cstdint>
#include <string>

std::wstring NativeDataDir();
std::wstring JoinPath(const std::wstring& a, const std::wstring& b);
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

// Atomic UTF-8 write: unique temp + flush + MoveFileEx replace (optional .bak).
// 当 restrict_owner 为 true 时，在落盘替换前先对临时文件收紧 DACL 仅允许当前用户访问。
// 当 bak_requires_valid_json 为 true 时（JSON store 专用），提升 .bak 前先校验
// 现有主文件结构完整（JsonTextLooksComplete）：主文件已损坏/截断时不提升，
// 避免把损坏内容覆盖掉上一份好 .bak。非 JSON 载荷（笔记正文、DPAPI 包）
// 不传此参，行为不变。
bool AtomicWriteUtf8File(const std::wstring& path, const std::string& utf8,
                         bool keep_bak = true, bool restrict_owner = false,
                         bool bak_requires_valid_json = false);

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
  StoreLoadState state() const { return state_; }
  bool loaded_ok() const { return state_ == StoreLoadState::Ok; }
  void MarkLoaded(bool complete) {
    state_ = complete ? StoreLoadState::Ok : StoreLoadState::Degraded;
  }
  void MarkSaved() { state_ = StoreLoadState::Ok; }
  // saving_empty/disk_nonempty/allow_empty：空表覆盖拦截（验证器口径）。
  // 仅白名单等「变空即丢保护」store 传入 saving_empty；allow_empty
  // 只在用户显式删到空（对话框保存）时传 true。
  bool CanSave(bool force, bool saving_empty = false,
               bool disk_nonempty = false, bool allow_empty = false) const {
    if (force) {
      return true;
    }
    if (state_ == StoreLoadState::Degraded) {
      return false;
    }
    if (saving_empty && disk_nonempty && !allow_empty) {
      return false;
    }
    return true;
  }

 private:
  StoreLoadState state_ = StoreLoadState::Unknown;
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
