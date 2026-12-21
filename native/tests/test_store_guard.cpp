// Portable logic test for the store loaded_ok guard (audit #2):
// JsonTextLooksComplete + StoreLoadedGuard in paths_util.h are header-only
// pure logic, so this file builds on any platform:
//   g++ -std=c++17 -I native/src native/tests/test_store_guard.cpp -o /tmp/t
// (Windows: register alongside the other native/tests in CMakeLists.)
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

  if (g_fails) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all store-guard checks passed\n");
  return 0;
}
