// Pin store pure logic (zero-test module, data-loss surface).
// Header-only logic in pin_store_model.h, no Win32 — also runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_pin_store_model.cpp
// The UTF-8 codecs injected here are test doubles; production passes
// NarrowUtf8/WidenUtf8/EscapeJsonUtf8 from paths_util. What is under
// test is key normalisation + pins.json parse/serialise structure.
#include "pin_store_model.h"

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

// Minimal UTF-8 <-> wide codecs (valid input only) as test doubles.
std::wstring Widen(const std::string& s) {
  std::wstring out;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    unsigned cp = 0;
    size_t n = 0;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
    else { cp = c & 0x07; n = 4; }
    for (size_t k = 1; k < n && i + k < s.size(); ++k) {
      cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    }
    out.push_back(static_cast<wchar_t>(cp));
    i += n;
  }
  return out;
}
std::string Narrow(const std::wstring& w) {
  std::string out;
  for (wchar_t wc : w) {
    const unsigned cp =
        static_cast<unsigned>(std::char_traits<wchar_t>::to_int_type(wc));
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}
std::string Escape(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '"' || c == '\\') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}
}  // namespace

int main() {
  // Key normalisation: case, slashes, duplicate separators, trailing slash.
  ExpectEqW("norm case/slash", pinmodel::NormalizePinKey(L"C:/Users/A/File.TXT"),
            L"c:\\users\\a\\file.txt");
  ExpectEqW("norm dup sep", pinmodel::NormalizePinKey(L"C:\\\\a\\\\\\b"), L"c:\\a\\b");
  ExpectEqW("norm trailing", pinmodel::NormalizePinKey(L"C:\\a\\b\\"), L"c:\\a\\b");
  ExpectEqW("norm root kept", pinmodel::NormalizePinKey(L"C:\\"), L"c:\\");
  // \\?\ extended-length prefix must meet the plain form (fence/float twin).
  ExpectEqW("norm extended", pinmodel::NormalizePinKey(L"\\\\?\\D:\\a\\B.txt"),
            pinmodel::NormalizePinKey(L"D:\\a\\b.txt"));
  ExpectEqW("norm extended unc",
            pinmodel::NormalizePinKey(L"\\\\?\\UNC\\Server\\Share\\f.txt"),
            L"\\\\server\\share\\f.txt");
  ExpectEqW("norm unc kept", pinmodel::NormalizePinKey(L"\\\\Server\\Share\\f.txt"),
            L"\\\\server\\share\\f.txt");

  // Set / find / clear meet across spellings of the same path.
  PinMap pins;
  pinmodel::SetPin(&pins, L"C:\\A\\x.lnk", "fence1");
  const std::string* hit = pinmodel::FindPin(pins, L"c:/a/X.LNK");
  ExpectTrue("find across spelling", hit && *hit == "fence1");
  pinmodel::SetPin(&pins, L"", "fence2");
  pinmodel::SetPin(&pins, L"C:\\a\\y.lnk", "");
  ExpectTrue("set rejects empty", pins.size() == 1);
  pinmodel::ClearPin(&pins, L"\\\\?\\C:\\a\\x.lnk");
  ExpectTrue("clear across spelling", pins.empty());
  ExpectTrue("find missing", pinmodel::FindPin(pins, L"C:\\nope") == nullptr);

  // Parse: well-formed table, ok flag, normalised keys.
  {
    bool ok = false;
    const PinMap m = pinmodel::ParsePinsJson(
        "{\"pins\":{\"C:\\\\A\\\\x.lnk\":\"f1\",\"D:\\\\b.txt\":\"f2\"}}",
        Widen, &ok);
    ExpectTrue("parse ok", ok && m.size() == 2);
    ExpectTrue("parse key norm", m.count(L"c:\\a\\x.lnk") == 1);
  }
  // Parse: empty table is a legitimate ok (must not resurrect .bak).
  {
    bool ok = false;
    const PinMap m = pinmodel::ParsePinsJson("{\"pins\":{}}", Widen, &ok);
    ExpectTrue("parse empty ok", ok && m.empty());
  }
  // Parse: truncated file -> not ok (save must be refused by the guard).
  {
    bool ok = true;
    pinmodel::ParsePinsJson("{\"pins\":{\"C:\\\\a\":\"f1\"", Widen, &ok);
    ExpectTrue("parse truncated not ok", !ok);
  }
  // Parse: non-string value -> entry skipped, table marked incomplete.
  {
    bool ok = true;
    const PinMap m = pinmodel::ParsePinsJson(
        "{\"pins\":{\"C:\\\\a\":123,\"D:\\\\b\":\"f2\"}}", Widen, &ok);
    ExpectTrue("parse non-string not ok", !ok);
    ExpectTrue("parse non-string keeps rest", m.size() == 1);
  }
  // Parse: \u surrogate pair in a path combines into one code point
  // (emoji paths must keep their pins).
  {
    bool ok = false;
    const PinMap m = pinmodel::ParsePinsJson(
        "{\"pins\":{\"C:\\\\a\\\\\\ud83d\\ude00.txt\":\"f1\"}}", Widen, &ok);
    ExpectTrue("parse surrogate ok", ok && m.size() == 1);
    // Expected key built through the same widen+normalise path: wchar_t
    // is 16-bit on Windows, 32-bit on Linux, so a literal emoji key
    // would not compare equal on both.
    ExpectTrue("parse surrogate key",
               m.count(pinmodel::NormalizePinKey(
                   Widen("C:\\a\\\xF0\x9F\x98\x80.txt"))) == 1);
  }
  // Parse: JSON escapes in keys/values (\u BMP, \", \\, \t) decode.
  {
    bool ok = false;
    const PinMap m = pinmodel::ParsePinsJson(
        "{\"pins\":{\"C:\\\\a\\\\\\u0042.txt\":\"f\\t1\","
        "\"D:\\\\q\\\"x\":\"f2\"}}",
        Widen, &ok);
    ExpectTrue("parse escapes ok", ok && m.size() == 2);
    ExpectTrue("parse unicode escape key", m.count(L"c:\\a\\b.txt") == 1);
    const auto it = m.find(L"c:\\a\\b.txt");
    ExpectTrue("parse tab escape value",
               it != m.end() && it->second == "f\t1");
  }
  // Parse: unterminated string / missing pins object -> not ok / empty.
  {
    bool ok = true;
    pinmodel::ParsePinsJson("{\"pins\":{\"C:\\\\a\":\"f1}", Widen, &ok);
    ExpectTrue("parse unterminated not ok", !ok);
    const PinMap m = pinmodel::ParsePinsJson("{\"other\":{}}", Widen, &ok);
    ExpectTrue("parse no pins empty", m.empty());
  }

  // Serialise -> parse round-trip.
  {
    PinMap in;
    pinmodel::SetPin(&in, L"C:\\A\\x.lnk", "fence1");
    pinmodel::SetPin(&in, L"D:\\b c.txt", "fence2");
    const std::string json = pinmodel::SerializePinsJson(in, Narrow, Escape);
    bool ok = false;
    const PinMap out = pinmodel::ParsePinsJson(json, Widen, &ok);
    ExpectTrue("roundtrip ok", ok);
    ExpectTrue("roundtrip equal", out == in);
  }

  if (g_failures == 0) std::printf("test_pin_store_model: all passed\n");
  return g_failures == 0 ? 0 : 1;
}
