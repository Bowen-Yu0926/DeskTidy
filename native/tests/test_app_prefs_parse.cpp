// App-prefs field parsing (zero-test module, hostile-file surface).
// Header-only logic in app_prefs_parse.h, no Win32 — also runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_app_prefs_parse.cpp
#include "app_prefs_parse.h"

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
using namespace prefsparse;
}  // namespace

int main() {
  const std::string json =
      "{\"record_fps\":30,\"record_enabled\":true,\"theme_id\":\"navy\","
      "\"nested\":{\"record_fps\":99},\"neg\":-12,\"big\":99999999999,"
      "\"quoted\":\"record_fps\"}";

  // Top-level key wins; nested same-name key must not shadow it.
  ExpectTrue("int top-level", ParseIntField(json, "record_fps", 7) == 30);
  ExpectTrue("int missing fallback", ParseIntField(json, "nope", 7) == 7);
  ExpectTrue("int negative", ParseIntField(json, "neg", 7) == -12);
  // Overflow token saturates to fallback, never wraps/throws (startup path).
  ExpectTrue("int overflow fallback", ParseIntField(json, "big", 7) == 7);
  ExpectTrue("int64 big ok",
             ParseInt64Field(json, "big", 7) == 99999999999LL);
  ExpectTrue("bool true", ParseBoolField(json, "record_enabled", false));
  ExpectTrue("bool missing fallback",
             ParseBoolField(json, "nope", true) == true);
  ExpectTrue("bool non-bool fallback",
             ParseBoolField(json, "theme_id", true) == true);

  // Malformed tokens: no digits / lone minus / truncated file.
  ExpectTrue("int lone minus",
             ParseIntField("{\"a\":-}", "a", 5) == 5);
  ExpectTrue("int string value",
             ParseIntField("{\"a\":\"30\"}", "a", 5) == 5);
  ExpectTrue("int truncated",
             ParseIntField("{\"a\":3", "a", 5) == 3);
  ExpectTrue("key in string value not matched",
             ParseIntField("{\"x\":\"record_fps\",\"record_fps\":44}",
                           "record_fps", 5) == 44);
  ExpectTrue("escaped quote in key scan",
             ParseIntField("{\"x\":\"a\\\"b\",\"a\":9}", "a", 5) == 9);
  ExpectTrue("find colon missing",
             FindPrefsKeyColon(json, "nope") == std::string::npos);
  ExpectTrue("find colon null key",
             FindPrefsKeyColon(json, nullptr) == std::string::npos);

  // ConsumeIntToken boundary: exactly at limit ok, one past rejected.
  {
    long long v = 0;
    ExpectTrue("token at limit", ConsumeIntToken("100", 0, 100, &v) && v == 100);
    ExpectTrue("token past limit", !ConsumeIntToken("101", 0, 100, &v));
    ExpectTrue("token leading ws", ConsumeIntToken("  -3", 0, 100, &v) && v == -3);
    ExpectTrue("token empty", !ConsumeIntToken("", 0, 100, &v));
  }

  // Record-mic normalisation: legacy literal "" means no device.
  ExpectTrue("mic empty", NormalizeRecordMic(L"").empty());
  ExpectTrue("mic quotes", NormalizeRecordMic(L"\"\"").empty());
  ExpectTrue("mic ws+quotes", NormalizeRecordMic(L"  ' ' ").empty());
  ExpectTrue("mic real trimmed",
             NormalizeRecordMic(L"  Mic Array  ") == L"Mic Array");

  // HealLegacyBrokenThemeQuote: repair missing closing quote on "theme" line
  // without disturbing valid JSON or unrelated broken input.
  {
    ExpectTrue("heal null", !HealLegacyBrokenThemeQuote(nullptr));
    std::string broken =
        "{\n  \"ui_theme\": \"mica\",\n  \"theme\": \"mica,\n"
        "  \"ssh_terminal_enabled\": true\n}\n";
    ExpectTrue("heal broken lf", HealLegacyBrokenThemeQuote(&broken));
    ExpectTrue("heal enables ssh parse",
               ParseBoolField(broken, "ssh_terminal_enabled", false));
    ExpectTrue("heal idempotent", !HealLegacyBrokenThemeQuote(&broken));

    std::string broken_crlf =
        "{\r\n  \"theme\": \"obsidian,\r\n  \"ssh_terminal_enabled\": true\r\n}";
    ExpectTrue("heal broken crlf", HealLegacyBrokenThemeQuote(&broken_crlf));
    ExpectTrue("heal crlf ssh parse",
               ParseBoolField(broken_crlf, "ssh_terminal_enabled", false));

    std::string no_theme = "{\"ssh_terminal_enabled\": true}";
    ExpectTrue("heal no anchor", !HealLegacyBrokenThemeQuote(&no_theme));
    std::string no_nl = "{\n  \"theme\": \"mica,";
    ExpectTrue("heal no newline", !HealLegacyBrokenThemeQuote(&no_nl));
    std::string no_comma = "{\n  \"theme\": \"mica\n}";
    ExpectTrue("heal no comma", !HealLegacyBrokenThemeQuote(&no_comma));
    std::string inner_quote = "{\n  \"theme\": \"mi\"ca,\n}";
    ExpectTrue("heal inner quote rejected",
               !HealLegacyBrokenThemeQuote(&inner_quote));
  }

  if (g_failures == 0) std::printf("test_app_prefs_parse: all passed\n");
  return g_failures == 0 ? 0 : 1;
}
