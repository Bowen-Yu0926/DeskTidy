// Pure-logic tests for security_guards.h (AUDIT3 security batch):
// WM_COPYDATA decoding, IPC token envelope + command whitelists, path
// containment, zip-entry validation, WebView URI allowlists, trash
// protection, terminal paste confirmation, SHA-256 hex compare.
// No Win32 dependency, runs on Linux and Windows CI:
//   g++ -std=c++17 -I native/src native/tests/test_security_guards.cpp -o /tmp/t && /tmp/t
#include "security_guards.h"

#include <cstdio>
#include <string>
#include <cstdint>
#include <vector>

namespace {
int g_failures = 0;
int g_checks = 0;
void Check(bool cond, const char* what) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}
using namespace secguard;
}  // namespace

int main() {
  // --- DecodeCopyDataText: strictly cbData-bounded ---
  {
    std::wstring out;
    const wchar_t buf[] = L"--organize";  // includes NUL
    Check(DecodeCopyDataText(buf, sizeof(buf), 4096, &out) &&
              out == L"--organize",
          "copydata with NUL");
    // No NUL inside cbData: must not read past it.
    const wchar_t raw[] = {L'-', L'-', L'q', L'u', L'i', L't'};
    Check(DecodeCopyDataText(raw, sizeof(raw), 4096, &out) &&
              out == L"--quit",
          "copydata without NUL truncated by cbData");
    // Odd cbData: trailing half wchar dropped.
    Check(DecodeCopyDataText(raw, sizeof(raw) - 1, 4096, &out) &&
              out == L"--qui",
          "copydata odd cbData");
    const wchar_t embedded[] = {L'a', L'\0', L'b', L'\0'};
    Check(!DecodeCopyDataText(embedded, sizeof(embedded), 4096, &out),
          "copydata embedded NUL rejected");
    Check(!DecodeCopyDataText(buf, 0, 4096, &out), "copydata empty rejected");
    Check(!DecodeCopyDataText(nullptr, 4, 4096, &out),
          "copydata null rejected");
    Check(!DecodeCopyDataText(buf, sizeof(buf), 4, &out),
          "copydata over cap rejected");
  }

  // --- IPC token envelope ---
  {
    const std::wstring token(64, L'a');
    const std::wstring wrapped = WrapIpcPayload(token, L"--organize");
    std::wstring action;
    Check(UnwrapIpcPayload(wrapped, token, &action) &&
              action == L"--organize",
          "ipc wrap/unwrap roundtrip");
    Check(!UnwrapIpcPayload(L"--organize", token, &action),
          "ipc bare action rejected");
    Check(!UnwrapIpcPayload(wrapped, std::wstring(64, L'b'), &action),
          "ipc wrong token rejected");
    Check(!UnwrapIpcPayload(wrapped, L"", &action),
          "ipc empty expected token rejected");
    Check(WrapIpcPayload(L"short", L"--quit").empty(),
          "ipc bad token format not wrapped");
    std::wstring tampered = wrapped;
    tampered[10] = L'b';
    Check(!UnwrapIpcPayload(tampered, token, &action),
          "ipc tampered token rejected");
  }

  // --- Main CLI whitelist ---
  Check(IsAllowedMainCliAction(L"--organize"), "main --organize");
  Check(IsAllowedMainCliAction(L"--quit-silent"), "main --quit-silent");
  Check(IsAllowedMainCliAction(L"--notes"), "main --notes");
  Check(IsAllowedMainCliAction(L"--notes C:\\docs\\a.md"), "main --notes path");
  Check(!IsAllowedMainCliAction(L"--notes --quit-silent"),
        "main --notes flag smuggling rejected");
  Check(!IsAllowedMainCliAction(L"--notes C:\\a.md\n--quit"),
        "main --notes newline rejected");
  Check(IsAllowedMainCliAction(L"--new-fence:-1920:100"), "main fence coords");
  Check(!IsAllowedMainCliAction(L"--new-fence:999999999:1"),
        "main fence coord overflow rejected");
  Check(!IsAllowedMainCliAction(L"--new-fence:1"), "main fence one coord");
  Check(!IsAllowedMainCliAction(L"--elevated-save"), "main unknown rejected");
  Check(!IsAllowedMainCliAction(L"--organize extra"),
        "main trailing junk rejected");
  Check(!IsAllowedMainCliAction(L""), "main empty rejected");

  // --- DeskNote / DeskTerm whitelists ---
  Check(IsAllowedDeskNoteAction(L"--focus"), "note focus");
  Check(IsAllowedDeskNoteAction(L"--open\nC:\\a.md\nD:\\b.txt"), "note open");
  Check(!IsAllowedDeskNoteAction(L"--open"), "note open no paths");
  Check(!IsAllowedDeskNoteAction(L"--open\n"), "note open empty path");
  Check(!IsAllowedDeskNoteAction(L"--elevated-save\nC:\\x"), "note unknown");
  Check(IsAllowedDeskTermCliAction(L"--focus"), "term focus");
  Check(IsAllowedDeskTermCliAction(L"--theme\nobsidian\nmica"), "term theme");
  Check(!IsAllowedDeskTermCliAction(L"--theme\n../evil\nmica"),
        "term theme traversal rejected");
  Check(!IsAllowedDeskTermCliAction(L"--quit-force"),
        "term force quit not on cli channel");

  // --- Path normalization / containment ---
  Check(NormalizeWinPath(L"C:\\Notes\\Sub\\..\\a.md") == L"c:\\notes\\a.md",
        "normalize dotdot");
  Check(NormalizeWinPath(L"c:/notes//a.md") == L"c:\\notes\\a.md",
        "normalize slashes");
  Check(NormalizeWinPath(L"\\\\?\\C:\\Notes\\a.md") == L"c:\\notes\\a.md",
        "normalize long prefix");
  Check(NormalizeWinPath(L"C:\\Notes\\a.md. ") == L"c:\\notes\\a.md",
        "normalize trailing dot/space");
  Check(NormalizeWinPath(L"C:\\..\\a.md").empty(), "normalize escape root");
  Check(NormalizeWinPath(L"relative\\a.md").empty(), "normalize relative");
  Check(NormalizeWinPath(L"C:relative").empty(), "normalize drive-relative");
  Check(NormalizeWinPath(L"C:\\a.md:hidden").empty(), "normalize ADS");
  Check(IsPathWithinDir(L"C:\\notes\\assets\\x.png", L"C:\\notes"),
        "within dir");
  Check(!IsPathWithinDir(L"C:\\notes2\\x.png", L"C:\\notes"),
        "prefix sibling not within");
  Check(!IsPathWithinDir(L"C:\\notes\\..\\secret.txt", L"C:\\notes"),
        "dotdot escape not within");
  Check(!IsPathWithinDir(L"C:\\notes", L"C:\\notes"), "equal not within");
  Check(IsPathWithinDir(L"C:\\notes", L"C:\\notes", true), "equal allowed");
  Check(IsPathWithinDir(L"\\\\srv\\share\\a\\b.png", L"\\\\srv\\share\\a"),
        "unc within");
  Check(IsDriveOrShareRoot(L"C:\\"), "drive root");
  Check(!IsDriveOrShareRoot(L"D:"),
        "bare drive-relative is not a root (trash guard rejects it anyway)");
  Check(IsDriveOrShareRoot(L"\\\\srv\\share"), "share root");
  Check(!IsDriveOrShareRoot(L"C:\\Users"), "not root");

  // --- Image extensions ---
  Check(HasImageExtension(L"x.PNG"), "ext png");
  Check(HasImageExtension(L"a\\b.jpeg"), "ext jpeg");
  Check(!HasImageExtension(L"secret.txt"), "ext txt rejected");
  Check(!HasImageExtension(L"x.png.txt"), "ext double rejected");
  Check(!HasImageExtension(L"noext"), "ext none rejected");

  // --- Zip entries ---
  Check(IsSafeZipEntryName("ffmpeg/bin/ffmpeg.exe"), "zip normal");
  Check(IsSafeZipEntryName("ffmpeg/bin/"), "zip dir entry");
  Check(!IsSafeZipEntryName("../evil.exe"), "zip dotdot");
  Check(!IsSafeZipEntryName("a/../../evil"), "zip nested dotdot");
  Check(!IsSafeZipEntryName("/abs/path"), "zip absolute");
  Check(!IsSafeZipEntryName("C:/evil"), "zip drive");
  Check(!IsSafeZipEntryName("a\\b"), "zip backslash");
  Check(!IsSafeZipEntryName("a//b"), "zip empty component");
  Check(!IsSafeZipEntryName("a /b"), "zip trailing space component");
  Check(!IsSafeZipEntryName(""), "zip empty");
  Check(ZipEntryIsSymlink(0xA1FFu << 16, 3 << 8), "zip symlink unix");
  Check(!ZipEntryIsSymlink(0x81FFu << 16, 3 << 8), "zip regular unix");
  Check(!ZipEntryIsSymlink(0xA1FFu << 16, 0), "zip symlink non-unix host");

  // --- Zip central directory ---
  {
    auto put16 = [](std::vector<uint8_t>& v, uint16_t x) {
      v.push_back(static_cast<uint8_t>(x));
      v.push_back(static_cast<uint8_t>(x >> 8));
    };
    auto put32 = [&](std::vector<uint8_t>& v, uint32_t x) {
      put16(v, static_cast<uint16_t>(x));
      put16(v, static_cast<uint16_t>(x >> 16));
    };
    auto entry = [&](const char* name, uint32_t uncomp, uint32_t ext_attr,
                     uint16_t made_by) {
      std::vector<uint8_t> v;
      put32(v, 0x02014b50u);
      put16(v, made_by); put16(v, 20); put16(v, 0); put16(v, 8);
      put16(v, 0); put16(v, 0); put32(v, 0);
      put32(v, uncomp / 2); put32(v, uncomp);
      put16(v, static_cast<uint16_t>(std::string(name).size()));
      put16(v, 0); put16(v, 0); put16(v, 0); put16(v, 0);
      put32(v, ext_attr); put32(v, 0);
      for (const char* c = name; *c; ++c) v.push_back(*c);
      return v;
    };
    std::vector<uint8_t> cd;
    auto e1 = entry("ffmpeg/bin/ffmpeg.exe", 1000, 0, 0);
    auto e2 = entry("ffmpeg/bin/avcodec.dll", 2000, 0, 0);
    cd.insert(cd.end(), e1.begin(), e1.end());
    cd.insert(cd.end(), e2.begin(), e2.end());
    std::vector<ZipEntryInfo> entries;
    Check(ParseZipCentralDirectory(cd.data(), cd.size(), 2, &entries) &&
              entries.size() == 2 &&
              entries[0].name == "ffmpeg/bin/ffmpeg.exe",
          "zip cd parse");
    Check(ValidateZipEntries(entries, 4096, 1u << 30, 1u << 29),
          "zip entries valid");
    Check(!ValidateZipEntries(entries, 4096, 2500, 1u << 29),
          "zip total size cap");
    // EOCD roundtrip
    std::vector<uint8_t> tail = cd;
    put32(tail, 0x06054b50u);
    put16(tail, 0); put16(tail, 0); put16(tail, 2); put16(tail, 2);
    put32(tail, static_cast<uint32_t>(cd.size()));
    put32(tail, 100);
    put16(tail, 0);
    uint64_t off = 0, sz = 0;
    size_t count = 0;
    Check(FindZipCentralDirectory(tail.data(), tail.size(),
                                  100 + tail.size(), &off, &sz, &count) &&
              off == 100 && sz == cd.size() && count == 2,
          "zip eocd find");
    // Hostile entries
    std::vector<uint8_t> bad = entry("../evil.exe", 10, 0, 0);
    Check(ParseZipCentralDirectory(bad.data(), bad.size(), 1, &entries) &&
              !ValidateZipEntries(entries, 4096, 1u << 30, 1u << 29),
          "zip slip entry rejected");
    bad = entry("link", 10, 0xA1FFu << 16, 3 << 8);
    Check(ParseZipCentralDirectory(bad.data(), bad.size(), 1, &entries) &&
              !ValidateZipEntries(entries, 4096, 1u << 30, 1u << 29),
          "zip symlink entry rejected");
    bad = entry("big.bin", 0xFFFFFFFFu, 0, 0);
    Check(!ParseZipCentralDirectory(bad.data(), bad.size(), 1, &entries),
          "zip64 entry rejected");
  }

  // --- WebView URI allowlists ---
  Check(IsAllowedWebViewNavigation(L"file:///C:/app/assets/settings.html",
                                   false),
        "nav file asset");
  Check(IsAllowedWebViewNavigation(L"about:blank", false), "nav about blank");
  Check(!IsAllowedWebViewNavigation(L"https://evil.example/", false),
        "nav https rejected");
  Check(IsAllowedWebViewNavigation(L"https://app.desknote/viewer.html", true),
        "nav app.desknote for notes");
  Check(!IsAllowedWebViewNavigation(L"https://app.desknote/viewer.html",
                                    false),
        "nav app.desknote rejected elsewhere");
  Check(!IsAllowedWebViewNavigation(L"file://server/share/x.html", false),
        "nav unc file rejected");
  Check(!IsAllowedWebViewNavigation(L"javascript:alert(1)", false),
        "nav javascript rejected");
  Check(IsAllowedWebMessageSource(L"file:///C:/app/assets/x.html?v=1", false),
        "source file asset");
  Check(!IsAllowedWebMessageSource(L"https://evil.example/", false),
        "source https rejected");
  Check(!IsAllowedWebMessageSource(L"about:blank", false),
        "source about blank rejected");
  Check(IsAllowedWebMessageSource(L"https://app.desknote/x.html", true),
        "source app.desknote");

  // --- WebView suspend state machine ---
  {
    WebSuspendState s;
    Check(!SuspendOnHide(s, /*page_ready=*/false),
          "suspend: unready page not suspended");
    Check(SuspendOnHide(s, /*page_ready=*/true), "suspend: hide suspends");
    Check(!SuspendOnHide(s, true), "suspend: no double suspend");
    Check(SuspendCompleted(s, true) == false &&
              s.phase == SuspendPhase::kSuspended,
          "suspend: completion while hidden stays suspended");
    Check(ResumeOnShow(s) && s.phase == SuspendPhase::kNone,
          "suspend: show resumes");
    Check(!ResumeOnShow(s), "suspend: show without suspend is no-op");
    // Suspend completes after re-show: must resume, never freeze visible.
    Check(SuspendOnHide(s, true), "suspend: hide again");
    Check(ResumeOnShow(s), "suspend: show while pending resumes");
    Check(SuspendCompleted(s, true) && s.phase == SuspendPhase::kNone,
          "suspend: late completion resumes visible page");
    // Host call while suspended resumes; next hide re-suspends.
    Check(SuspendOnHide(s, true), "suspend: hide for host call");
    Check(SuspendCompleted(s, true) == false, "suspend: hidden suspended");
    Check(ResumeForHostCall(s) && s.phase == SuspendPhase::kNone,
          "suspend: host call resumes");
    Check(SuspendOnHide(s, true), "suspend: re-hide re-suspends");
    // Host call while pending: completion resumes for the waiting call.
    Check(ResumeForHostCall(s), "suspend: host call while pending");
    Check(SuspendCompleted(s, true) && s.phase == SuspendPhase::kNone,
          "suspend: completion resumes for host call");
    // Failed suspend degrades to running hidden, show still fine.
    Check(SuspendOnHide(s, true), "suspend: hide before failure");
    Check(!SuspendCompleted(s, false) && s.phase == SuspendPhase::kNone,
          "suspend: failure clears phase");
    Check(!ResumeOnShow(s), "suspend: show after failure no-op");
    // Destroyed: late completion ignored, no further suspends.
    Check(SuspendOnHide(s, true), "suspend: hide before destroy");
    SuspendDestroyed(s);
    Check(!SuspendCompleted(s, true), "suspend: dead completion ignored");
    Check(!SuspendOnHide(s, true), "suspend: dead never suspends");
  }

  // --- Trash protection ---
  {
    const std::vector<std::wstring> sys = {L"C:\\Windows",
                                           L"C:\\Program Files"};
    const std::vector<std::wstring> prot = {
        L"C:\\Users\\me\\AppData\\Local\\DeskTidyNative", L"C:\\Apps\\DeskTidy"};
    Check(IsProtectedTrashPath(L"C:\\", sys, prot), "trash drive root");
    Check(IsProtectedTrashPath(L"C:\\Windows\\System32\\x.dll", sys, prot),
          "trash system file");
    Check(IsProtectedTrashPath(L"C:\\Windows", sys, prot), "trash system dir");
    Check(IsProtectedTrashPath(
              L"C:\\Users\\me\\AppData\\Local\\DeskTidyNative\\vault.json", sys,
              prot),
          "trash data file");
    Check(IsProtectedTrashPath(L"C:\\Users\\me\\AppData\\Local", sys, prot),
          "trash ancestor of data dir");
    Check(IsProtectedTrashPath(L"C:\\Apps\\DeskTidy\\deskNote.exe", sys, prot),
          "trash program file");
    Check(!IsProtectedTrashPath(L"C:\\Users\\me\\Desktop\\junk.txt", sys, prot),
          "trash desktop file allowed");
    Check(!IsProtectedTrashPath(L"D:\\photos\\a.jpg", sys, prot),
          "trash other drive allowed");
  }

  // --- Terminal paste ---
  Check(!PasteNeedsConfirm(std::wstring(L"ls -la")), "paste plain");
  Check(!PasteNeedsConfirm(std::wstring(L"echo a\tb")), "paste tab ok");
  Check(PasteNeedsConfirm(std::wstring(L"cmd\r")), "paste trailing CR");
  Check(PasteNeedsConfirm(std::wstring(L"cmd\n")), "paste trailing LF");
  Check(PasteNeedsConfirm(std::wstring(L"a\rb")), "paste embedded CR");
  Check(PasteNeedsConfirm(std::string("a\x1b[200~b")), "paste ESC sequence");

  // --- SHA-256 hex ---
  Check(Sha256HexEqual(std::string(64, 'a'), std::string(64, 'A')),
        "sha hex case-insensitive");
  Check(!Sha256HexEqual(std::string(64, 'a'), std::string(64, 'b')),
        "sha hex mismatch");
  Check(!Sha256HexEqual("abc", std::string(64, 'a')), "sha hex length");

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
