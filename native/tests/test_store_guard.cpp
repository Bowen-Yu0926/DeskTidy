// Portable logic test for the store loaded_ok guard (audit #2):
// JsonTextLooksComplete + StoreLoadedGuard in paths_util.h are header-only
// pure logic, so this file builds on any platform:
//   g++ -std=c++17 -I native/src native/tests/test_store_guard.cpp -o /tmp/t
// (Windows: register alongside the other native/tests in CMakeLists.)
// Also covers the AUDIT2/3 data-loss batch's other header-only guards
// (DetectBomlessUtf16 in paths_util.h, notes_find_guard.h) so they run in
// the existing CI test list without a new target.
#include "notes_find_guard.h"
#include "rule_match_guard.h"
#include "paths_util.h"

#include <cstdio>
#include <string>

namespace {
int g_fails = 0;
void Expect(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  } else {
    std::printf("OK: %s\n", msg);
  }
}
}  // namespace

int main() {
  // --- JsonTextLooksComplete: healthy store files ---
  Expect(JsonTextLooksComplete("{\"pins\": {\"c:\\\\a.lnk\": \"f1\"}}\n"),
         "pins object complete");
  Expect(JsonTextLooksComplete("{\"names\": []}"), "empty whitelist complete");
  Expect(JsonTextLooksComplete("  [{\"name\":\"x\",\"path\":\"D:\\\\y\"}]  "),
         "array root with ws complete");
  Expect(JsonTextLooksComplete("{\"a\":\"} ] \\\" {\"}"),
         "brackets inside string ignored");
  Expect(JsonTextLooksComplete("{\"a\":\"\\u4e2d\\u6587\"}"),
         "unicode escape complete");
  Expect(JsonTextLooksComplete("\xEF\xBB\xBF{\"a\":1}"), "BOM tolerated");
  Expect(JsonTextLooksComplete("{\"hotkeys\":[{\"id\":\"organize\","
                               "\"chord\":\"\"}]}"),
         "explicit unbind chord complete");

  // --- JsonTextLooksComplete: corrupt / truncated ---
  Expect(!JsonTextLooksComplete(""), "empty is incomplete");
  Expect(!JsonTextLooksComplete("{\"pins\": {\"c:\\\\a.lnk\": \"f1\"}"),
         "truncated object incomplete");
  Expect(!JsonTextLooksComplete("{\"hotkeys\":[{\"id\":\"organize\","
                                "\"chord\":\"Ctrl+Shift+O\"},{\"id\":\"tog"),
         "truncated hotkeys incomplete (no unbind resurrection)");
  Expect(!JsonTextLooksComplete("{\"names\": [\"a.exe\", \"b.ex"),
         "truncated whitelist incomplete");
  Expect(!JsonTextLooksComplete(std::string(64, '\0')),
         "all-NUL incomplete");
  Expect(!JsonTextLooksComplete("{\"a\":1} garbage"), "trailing garbage");
  Expect(!JsonTextLooksComplete("{\"a\": [1, 2}"), "mismatched closer");
  Expect(!JsonTextLooksComplete("{\"a\": \"unterminated}"),
         "unterminated string");
  Expect(!JsonTextLooksComplete("{\"a\": \"bad\\xescape\"}"),
         "invalid escape");
  Expect(!JsonTextLooksComplete("{\"a\": \"bad\\u12xz\"}"),
         "invalid unicode escape");
  Expect(!JsonTextLooksComplete("not json"), "plain text incomplete");
  Expect(!JsonTextLooksComplete("{\"a\":1}}"), "extra closer incomplete");

  // --- StoreLoadedGuard state machine ---
  {
    StoreLoadedGuard g;
    Expect(g.state() == StoreLoadState::Unknown, "starts Unknown");
    Expect(!g.loaded_ok(), "Unknown is not loaded_ok");
    Expect(g.CanSave(false), "Unknown may save (disk check is caller's)");
    g.MarkLoaded(false);
    Expect(!g.CanSave(false), "Degraded refuses full overwrite");
    Expect(g.CanSave(true), "Degraded allows explicit force");
    g.MarkSaved();
    Expect(g.loaded_ok() && g.CanSave(false), "after save: Ok");
    g.MarkLoaded(true);
    Expect(g.CanSave(false), "Ok may save");
    g.MarkLoaded(false);
    Expect(!g.CanSave(false), "later degraded load re-arms guard");
  }
  // --- Empty-table overwrite block (whitelist 口径) ---
  {
    StoreLoadedGuard g;
    g.MarkLoaded(true);
    Expect(!g.CanSave(false, /*saving_empty=*/true, /*disk_nonempty=*/true),
           "empty over nonempty disk blocked");
    Expect(g.CanSave(false, true, true, /*allow_empty=*/true),
           "explicit delete-to-empty allowed");
    Expect(g.CanSave(false, true, /*disk_nonempty=*/false),
           "empty over empty/missing disk allowed");
    Expect(g.CanSave(false, /*saving_empty=*/false, true),
           "nonempty save unaffected");
    Expect(g.CanSave(true, true, true), "force bypasses empty block");
  }

  // --- DetectBomlessUtf16 (AUDIT2/3 无 BOM UTF-16 误判) ---
  {
    auto le = [](const std::wstring& s) {
      std::string raw;
      for (wchar_t c : s) {
        raw.push_back(static_cast<char>(c & 0xFF));
        raw.push_back(static_cast<char>((c >> 8) & 0xFF));
      }
      return raw;
    };
    auto be = [](const std::wstring& s) {
      std::string raw;
      for (wchar_t c : s) {
        raw.push_back(static_cast<char>((c >> 8) & 0xFF));
        raw.push_back(static_cast<char>(c & 0xFF));
      }
      return raw;
    };
    Expect(DetectBomlessUtf16("plain utf8 text\n") == BomlessUtf16::None,
           "utf8/ascii has no NUL: None");
    Expect(DetectBomlessUtf16("\xE4\xB8\xAD\xE6\x96\x87\n") ==
               BomlessUtf16::None,
           "utf8 CJK: None");
    Expect(DetectBomlessUtf16("\xD6\xD0\xCE\xC4\x0A") == BomlessUtf16::None,
           "GBK CJK (no NUL): None, ACP path unchanged");
    Expect(DetectBomlessUtf16(le(L"hello world\nsecond line\n")) ==
               BomlessUtf16::Le,
           "bomless utf16le english detected");
    Expect(DetectBomlessUtf16(be(L"hello world\nsecond line\n")) ==
               BomlessUtf16::Be,
           "bomless utf16be english detected");
    Expect(DetectBomlessUtf16(le(L"中文标题\n正文内容，包含标点。\n")) ==
               BomlessUtf16::Le,
           "bomless utf16le CJK+newlines detected");
    Expect(DetectBomlessUtf16(be(L"中文标题\n正文内容，包含标点。\n")) ==
               BomlessUtf16::Be,
           "bomless utf16be CJK+newlines detected");
    Expect(DetectBomlessUtf16(le(L"single line no newline")) ==
               BomlessUtf16::Le,
           "bomless utf16le single line detected");
    Expect(DetectBomlessUtf16(le(L"一")) == BomlessUtf16::AmbiguousNul,
           "single U+4E00 is ambiguous, not claimed");
    Expect(DetectBomlessUtf16(std::string("a\0b", 3)) ==
               BomlessUtf16::AmbiguousNul,
           "odd-length NUL bytes ambiguous");
    Expect(DetectBomlessUtf16(std::string("\0\0\0\0", 4)) ==
               BomlessUtf16::AmbiguousNul,
           "all-NUL ambiguous");
    Expect(DetectBomlessUtf16(std::string("PK\0\0\x01\x02\x03\x04", 8)) ==
               BomlessUtf16::AmbiguousNul,
           "binary with NULs ambiguous (decode must fail, no overwrite)");
    Expect(DetectBomlessUtf16("") == BomlessUtf16::None, "empty: None");
  }

  // --- notes_find_guard (AUDIT2/3 查找截断/正则守卫/全词中文) ---
  {
    using namespace findguard;
    Expect(RegexLooksCatastrophic(L"(a+)+$"), "(a+)+ catastrophic");
    Expect(RegexLooksCatastrophic(L"(.*)*"), "(.*)* catastrophic");
    Expect(RegexLooksCatastrophic(L"(\\w+\\s?)*$"), "(\\w+\\s?)* catastrophic");
    Expect(RegexLooksCatastrophic(L"(a|aa)+$"), "(a|aa)+ catastrophic");
    Expect(RegexLooksCatastrophic(L"((a)+)+"), "nested ((a)+)+ catastrophic");
    Expect(RegexLooksCatastrophic(L"(a+){2,}"), "(a+){2,} catastrophic");
    Expect(!RegexLooksCatastrophic(L"\\d{4}-\\d{2}-\\d{2}"),
           "date pattern ok");
    Expect(!RegexLooksCatastrophic(L"(\\d{4}-\\d{2})+"),
           "bounded inner quantifiers ok");
    Expect(!RegexLooksCatastrophic(L"[(+)]+"), "class/escape not quantifiers");
    Expect(!RegexLooksCatastrophic(L"(?:https?://)?\\S+"),
           "optional group ok");
    Expect(!RegexLooksCatastrophic(L"^#{1,6} "), "heading pattern ok");
    Expect(!RegexLooksCatastrophic(L"中文+"), "plain CJK quantifier ok");
    Expect(RegexGuardReason(L"a+", 100) == nullptr, "guard passes normal");
    Expect(RegexGuardReason(std::wstring(kMaxRegexChars + 1, L'a'), 100) !=
               nullptr,
           "guard refuses over-long pattern");
    Expect(RegexGuardReason(L"a+", kMaxRegexHaystackChars + 1) != nullptr,
           "guard refuses huge haystack");
    // Whole-word boundaries with CJK as word chars.
    Expect(WholeWordBoundariesOk(L"中文 词 中文", 3, 4),
           "CJK whole word between spaces");
    Expect(!WholeWordBoundariesOk(L"中文词中文", 2, 3),
           "CJK whole word inside run rejected");
    Expect(WholeWordBoundariesOk(L"hello world", 0, 5),
           "ascii whole word at start");
    Expect(!WholeWordBoundariesOk(L"helloworld", 0, 5),
           "ascii whole word prefix rejected");
    Expect(WholeWordBoundariesOk(L"a 词", 2, 3), "CJK whole word at end");
  }

  // --- rule_match: organize filename-rule boundary (AUDIT2/3 P2) ---
  {
    using rule_match::NameMatches;
    // Short plain pattern no longer matches inside longer ASCII words.
    Expect(!NameMatches(L"cat.txt", L"a"), "rule 'a' does not match cat.txt");
    Expect(!NameMatches(L"data.bin", L"a"), "rule 'a' does not match data");
    Expect(NameMatches(L"a.txt", L"a"), "rule 'a' matches a.txt");
    Expect(NameMatches(L"my a file.txt", L"a"), "rule 'a' token match");
    Expect(!NameMatches(L"setup64.exe", L"setup"),
           "plain setup does not match setup64");
    Expect(NameMatches(L"setup.exe", L"setup"), "plain setup matches");
    Expect(NameMatches(L"my-setup_v2.exe", L"setup"),
           "setup between separators matches");
    // Explicit glob keeps true substring behaviour.
    Expect(NameMatches(L"setup64.exe", L"*setup*"), "glob substring setup");
    Expect(NameMatches(L"cat.txt", L"*a*"), "glob substring a");
    Expect(NameMatches(L"report2024.pdf", L"report*.pdf"), "glob report");
    Expect(!NameMatches(L"report2024.pdf", L"*.docx"), "glob ext miss");
    Expect(NameMatches(L"file1.txt", L"file?.txt"), "glob ? match");
    Expect(NameMatches(L"b.txt", L"[a-c].txt"), "glob class match");
    Expect(!NameMatches(L"z.txt", L"[a-c].txt"), "glob class miss");
    // CJK plain pattern keeps substring (no word boundaries in CJK names).
    Expect(NameMatches(L"季度报告.pdf", L"报告"), "CJK substring match");
    Expect(!NameMatches(L"季度报表.pdf", L"报告"), "CJK substring miss");
    // Punctuation-edged patterns anchor themselves.
    Expect(NameMatches(L"notes.pdf", L".pdf"), "dot-ext pattern match");
    Expect(NameMatches(L"db_backup.sql", L"_backup"), "underscore pattern");
    Expect(!NameMatches(L"", L"a"), "empty name no match");
    Expect(!NameMatches(L"a.txt", L""), "empty pattern no match");
    // Legacy plain patterns affected by word boundaries (AUDIT4 R6):
    // detection drives the one-time *setup* migration prompt.
    using rule_match::IsLegacyBoundaryPattern;
    using rule_match::LegacySubstringGlob;
    Expect(IsLegacyBoundaryPattern(L"setup"), "legacy setup detected");
    Expect(IsLegacyBoundaryPattern(L"QQ"), "legacy QQ detected");
    Expect(IsLegacyBoundaryPattern(L"2024"), "legacy year detected");
    Expect(IsLegacyBoundaryPattern(L"v2"), "legacy v2 detected");
    Expect(!IsLegacyBoundaryPattern(L"*setup*"), "glob not legacy");
    Expect(!IsLegacyBoundaryPattern(L".pdf"), "extension rule not legacy");
    Expect(!IsLegacyBoundaryPattern(L"size:>10mb"), "size rule not legacy");
    Expect(!IsLegacyBoundaryPattern(L"AGE:>30d"), "age rule not legacy (ci)");
    Expect(!IsLegacyBoundaryPattern(L"dir:下载"), "dir rule not legacy");
    Expect(!IsLegacyBoundaryPattern(L"报告"), "CJK substring unchanged");
    Expect(IsLegacyBoundaryPattern(L"_backup"),
           "right alnum edge affected (_backup2 no longer hits)");
    Expect(!IsLegacyBoundaryPattern(L"_backup_"), "punct both edges unchanged");
    Expect(!IsLegacyBoundaryPattern(L""), "empty not legacy");
    Expect(LegacySubstringGlob(L"setup") == L"*setup*",
          "migration glob restores substring");
    Expect(NameMatches(L"setup64.exe", LegacySubstringGlob(L"setup")),
           "migrated glob matches setup64 again");
  }

  if (g_fails) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all store-guard checks passed\n");
  return 0;
}
