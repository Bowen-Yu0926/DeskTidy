// Notes cloud-sync pure logic (zero-test module, cross-account surface).
// Header-only logic in notes_cloud_model.h, no Win32 — also runs on
// Linux: g++ -std=c++17 -I native/src native/tests/test_notes_cloud_model.cpp
#include "notes_cloud_model.h"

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
void ExpectEqW(const char* name, const std::wstring& got,
               const std::wstring& want) {
  if (got != want) {
    ++g_failures;
    std::printf("FAIL %s (got len=%zu want len=%zu)\n", name, got.size(),
                want.size());
  }
}
}  // namespace

int main() {
  // Path / uid / account normalisation.
  ExpectEqW("norm path", cloudmodel::NormPath(L"C:/Notes/A.MD "), L"c:\\notes\\a.md");
  ExpectEqW("norm path trailing", cloudmodel::NormPath(L"C:\\Notes\\\\"), L"c:\\notes");
  ExpectEqW("norm uid", cloudmodel::NormUid(L"ABCDEF12-3456"), L"abcdef12-3456");
  ExpectEqW("norm uid strips junk", cloudmodel::NormUid(L"ab cd!ef12"), L"abcdef12");
  ExpectTrue("norm uid too short", cloudmodel::NormUid(L"abc123").empty());
  ExpectTrue("norm uid too long",
             cloudmodel::NormUid(std::wstring(65, L'a')).empty());
  ExpectEqW("norm account", cloudmodel::NoteCloudNormalizeAccount(L"  User@Example.COM\t"),
            L"user@example.com");

  // Body fingerprint: stable, newline-insensitive, trailing-blank-insensitive,
  // content-sensitive, always 16 lowercase hex digits.
  const std::wstring fp = cloudmodel::NoteCloudBodyFingerprint(L"hello\nworld\n");
  ExpectTrue("fp shape", fp.size() == 16 &&
                             fp.find_first_not_of(L"0123456789abcdef") ==
                                 std::wstring::npos);
  ExpectEqW("fp crlf same", cloudmodel::NoteCloudBodyFingerprint(L"hello\r\nworld\r\n"),
            fp);
  ExpectEqW("fp trailing blanks",
            cloudmodel::NoteCloudBodyFingerprint(L"hello\nworld\n\n  \t"), fp);
  ExpectTrue("fp content differs",
             cloudmodel::NoteCloudBodyFingerprint(L"hello\nworle\n") != fp);
  ExpectTrue("fp empty stable",
             cloudmodel::NoteCloudBodyFingerprint(L"") ==
                 cloudmodel::NoteCloudBodyFingerprint(L"\n\n"));

  // Cross-account guard: a legacy link with no owner must never become
  // usable under whoever logs in next; same for pending deletes.
  NoteCloudLink link;
  link.path = L"c:\\notes\\a.md";
  link.note_id = 42;
  link.sync = true;
  link.account = L"alice@example.com";
  ExpectTrue("link owner usable",
             cloudmodel::LinkUsableForAccount(link, L"alice@example.com"));
  ExpectTrue("link other account blocked",
             !cloudmodel::LinkUsableForAccount(link, L"bob@example.com"));
  ExpectTrue("link logged out blocked", !cloudmodel::LinkUsableForAccount(link, L""));
  link.account.clear();  // legacy pre-binding link
  ExpectTrue("link legacy blocked",
             !cloudmodel::LinkUsableForAccount(link, L"alice@example.com"));
  link.account = L"alice@example.com";
  link.sync = false;
  ExpectTrue("link sync off blocked",
             !cloudmodel::LinkUsableForAccount(link, L"alice@example.com"));
  link.sync = true;
  link.note_id = 0;
  ExpectTrue("link no id blocked",
             !cloudmodel::LinkUsableForAccount(link, L"alice@example.com"));

  NoteCloudPendingDelete del;
  del.note_id = 42;
  del.account = L"alice@example.com";
  ExpectTrue("delete owner usable",
             cloudmodel::PendingDeleteUsableForAccount(del, L"alice@example.com"));
  ExpectTrue("delete other blocked",
             !cloudmodel::PendingDeleteUsableForAccount(del, L"bob@example.com"));
  del.account.clear();
  ExpectTrue("delete legacy blocked",
             !cloudmodel::PendingDeleteUsableForAccount(del, L"alice@example.com"));

  if (g_failures == 0) std::printf("test_notes_cloud_model: all passed\n");
  return g_failures == 0 ? 0 : 1;
}
