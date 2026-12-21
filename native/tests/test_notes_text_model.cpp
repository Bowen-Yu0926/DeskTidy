// DeskNote text/path classification model (notes_window split step 1).
// Header-only pure logic in notes_text_model.h, no Win32 — also runs on
// Linux: g++ -std=c++17 -I native/src native/tests/test_notes_text_model.cpp
#include "notes_text_model.h"

#include <cstdio>
#include <string>

namespace {
int g_failures = 0;

void ExpectTrue(const char* name, bool cond) {
  if (!cond) {
    ++g_failures;
    std::printf("FAIL %s\n", name);
  }
}

void ExpectEq(const char* name, const std::wstring& got,
              const std::wstring& want) {
  if (got != want) {
    ++g_failures;
    std::printf("FAIL %s (got len=%zu want len=%zu)\n", name, got.size(),
                want.size());
  }
}

using namespace notestext;
}  // namespace

int main() {
  // Empty-markdown seed detection (WW boot seed must not become content).
  ExpectTrue("seed empty", LooksLikeEmptyMarkdownSeed(L""));
  ExpectTrue("seed hash", LooksLikeEmptyMarkdownSeed(L"# \n\n"));
  ExpectTrue("seed bom+ws", LooksLikeEmptyMarkdownSeed(L"\xFEFF \t\r\n"));
  ExpectTrue("seed hash only", LooksLikeEmptyMarkdownSeed(L"#"));
  ExpectTrue("seed real text", !LooksLikeEmptyMarkdownSeed(L"# Title\n"));
  ExpectTrue("seed body", !LooksLikeEmptyMarkdownSeed(L"hello"));
  ExpectTrue("seed hash-body", !LooksLikeEmptyMarkdownSeed(L"#tag\n"));

  // Text stats: CR not counted, ideographic space / paragraph sep split words.
  {
    int chars = -1, words = -1;
    CountTextStats(L"ab cd\r\nef", &chars, &words);
    ExpectTrue("stats chars", chars == 8);  // CR not counted
    ExpectTrue("stats words", words == 3);
    CountTextStats(L"a\x3000" L"b\x2029" L"c", &chars, &words);
    ExpectTrue("stats cjk space words", words == 3);
    CountTextStats(L"", &chars, &words);
    ExpectTrue("stats empty", chars == 0 && words == 0);
    CountTextStats(L"x", nullptr, nullptr);  // must not crash
  }

  // Suffix classification.
  ExpectTrue("img png", IsImageDropSuffix(L".png"));
  ExpectTrue("img tiff", IsImageDropSuffix(L".tiff"));
  ExpectTrue("img md no", !IsImageDropSuffix(L".md"));
  ExpectTrue("open md", IsOpenableSuffix(L".md"));
  ExpectTrue("open env", IsOpenableSuffix(L".env"));
  ExpectTrue("open exe no", !IsOpenableSuffix(L".exe"));
  ExpectTrue("open empty no", !IsOpenableSuffix(L""));
  ExpectEq("lower suffix", LowerSuffix(L"C:\\a\\B.MD"), L".md");
  ExpectEq("lower suffix dotfile", LowerSuffix(L"C:\\a\\.gitignore"),
           L".gitignore");
  ExpectEq("lower suffix none", LowerSuffix(L"C:\\a\\hosts"), L"");
  ExpectEq("lower suffix dir dot", LowerSuffix(L"C:\\a.b\\hosts"), L"");
  ExpectEq("basename", FileBaseName(L"C:\\a\\b.txt"), L"b.txt");
  ExpectEq("basename slash", FileBaseName(L"a/b.txt"), L"b.txt");
  ExpectEq("basename plain", FileBaseName(L"b.txt"), L"b.txt");

  // hosts special-casing (ASCII-fold compare replacing _wcsicmp).
  ExpectTrue("hosts plain", IsHostsPath(L"hosts"));
  ExpectTrue("hosts path", IsHostsPath(
               L"C:\\Windows\\System32\\drivers\\etc\\HOSTS"));
  ExpectTrue("hosts bak no", !IsHostsPath(L"C:\\etc\\hosts.bak"));
  ExpectTrue("hosts prefix no", !IsHostsPath(L"C:\\etc\\myhosts"));

  // Newline normalisation round-trip for hosts write-back.
  ExpectEq("norm nl", NormalizeNewlinesForCompare(L"a\r\nb\rc\n"), L"a\nbc\n");
  ExpectEq("hosts write", HostsTextForWrite(L"a\nb\r\nc"), L"a\r\nb\r\nc");
  ExpectEq("hosts write idempotent",
           HostsTextForWrite(HostsTextForWrite(L"a\nb")), L"a\r\nb");

  // Markdown / openable path predicates.
  ExpectTrue("md file", PathIsMarkdownFile(L"C:\\a\\n.MD"));
  ExpectTrue("markdown file", PathIsMarkdownFile(L"C:\\a\\n.markdown"));
  ExpectTrue("md online", PathIsMarkdownFile(L"online://42"));
  ExpectTrue("md txt no", !PathIsMarkdownFile(L"C:\\a\\n.txt"));
  ExpectTrue("md suffix trap", !PathIsMarkdownFile(L"C:\\a\\n.md.bak"));
  ExpectTrue("openable txt", IsOpenablePath(L"C:\\a\\n.txt"));
  ExpectTrue("openable hosts", IsOpenablePath(L"C:\\etc\\hosts"));
  ExpectTrue("openable online", IsOpenablePath(L"online://7"));
  ExpectTrue("openable exe no", !IsOpenablePath(L"C:\\a\\x.exe"));

  // Online / cloud-notes path predicates.
  ExpectTrue("online yes", IsOnlineNotePath(L"online://1"));
  ExpectTrue("online no", !IsOnlineNotePath(L"C:\\online://1"));
  ExpectTrue("cloud yes", PathLooksCloudNotes(L"D:\\云笔记\\a.md"));
  ExpectTrue("cloud slash", PathLooksCloudNotes(L"D:/云笔记/a.md"));
  ExpectTrue("cloud no", !PathLooksCloudNotes(L"D:\\云笔记x\\a.md"));

  if (g_failures == 0) std::printf("test_notes_text_model: all passed\n");
  return g_failures == 0 ? 0 : 1;
}
