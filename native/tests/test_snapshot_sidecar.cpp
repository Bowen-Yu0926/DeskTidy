// Portable logic test for snapshot sidecar validation (audit P2-2):
// snapshot_sidecar.h is header-only pure logic, builds anywhere:
//   g++ -std=c++17 -I native/src native/tests/test_snapshot_sidecar.cpp -o /tmp/t
#include "snapshot_sidecar.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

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
using snapshot_sidecar::ValidateFloatsSidecar;
using snapshot_sidecar::ValidateIconsSidecar;
using snapshot_sidecar::ValidatePinsSidecar;
}  // namespace

int main() {
  // --- pins: healthy ---
  Expect(ValidatePinsSidecar("{\"pins\":{}}"), "pins empty ok");
  Expect(ValidatePinsSidecar(
             "{\n  \"pins\": {\n    \"c:\\\\a.lnk\":\"f1\",\n"
             "    \"d:\\\\b\":\"f2\"\n  }\n}\n"),
         "pins writer shape ok");
  {
    std::vector<std::pair<std::string, std::string>> pairs;
    Expect(ValidatePinsSidecar(
               "{\"pins\":{\"c:\\u4e2d.lnk\":\"f1\"}}", &pairs) &&
               pairs.size() == 1 && pairs[0].second == "f1" &&
               pairs[0].first.size() == 9,  // c:\ + 3-byte UTF-8 + .lnk
           "pins pairs decoded incl \\u escape");
  }
  Expect(ValidatePinsSidecar("{\"pins\":{},\"future\":[1,2]}"),
         "pins unknown top field tolerated");
  // --- pins: corrupt ---
  Expect(!ValidatePinsSidecar(""), "pins empty file rejected");
  Expect(!ValidatePinsSidecar("{}"), "pins missing key rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":[]}"), "pins array rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{\"c:\\\\a\":1}}"),
         "pins numeric fence rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{\"c:\\\\a\":\"\"}}"),
         "pins empty fence rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{\"\":\"f1\"}}"),
         "pins empty path rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{\"c:\\\\a\":\"f1\"}"),
         "pins truncated rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{}} garbage"),
         "pins trailing garbage rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{\"c:\\\\a\":\"f1\",}}"),
         "pins trailing comma rejected");
  Expect(!ValidatePinsSidecar(std::string("{\"pins\":{}}") + '\0'),
         "pins NUL rejected");
  Expect(!ValidatePinsSidecar("{\"pins\":{\"c:\\ud800\":\"f1\"}}"),
         "pins lone surrogate rejected");

  // --- floats: healthy ---
  Expect(ValidateFloatsSidecar("{\"items\":[]}"), "floats empty ok");
  Expect(ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"c:\\\\a.lnk\",\"page\":0,"
             "\"rx\":0.25,\"ry\":1,\"ox\":-1920,\"oy\":0,"
             "\"page_local\":true}]}"),
         "floats full item ok");
  Expect(ValidateFloatsSidecar("{\"items\":[{\"path\":\"c:\\\\a\"}]}"),
         "floats path-only item ok (optional fields)");
  // --- floats: corrupt ---
  Expect(!ValidateFloatsSidecar("{}"), "floats missing items rejected");
  Expect(!ValidateFloatsSidecar("{\"items\":{}}"),
         "floats items object rejected");
  Expect(!ValidateFloatsSidecar("{\"items\":[{\"page\":0}]}"),
         "floats missing path rejected");
  Expect(!ValidateFloatsSidecar("{\"items\":[{\"path\":123}]}"),
         "floats numeric path rejected");
  Expect(!ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"a\",\"page\":-1}]}"),
         "floats negative page rejected");
  Expect(!ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"a\",\"page\":1.5}]}"),
         "floats fractional page rejected");
  Expect(!ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"a\",\"rx\":\"0.5\"}]}"),
         "floats string rx rejected");
  Expect(!ValidateFloatsSidecar("{\"items\":[{\"path\":\"a\",\"rx\":99}]}"),
         "floats rx out of range rejected");
  Expect(!ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"a\",\"rx\":NaN}]}"),
         "floats NaN rejected");
  Expect(!ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"a\",\"rx\":1e999}]}"),
         "floats overflowing rx rejected");
  Expect(!ValidateFloatsSidecar(
             "{\"items\":[{\"path\":\"a\",\"page_local\":1}]}"),
         "floats numeric page_local rejected");
  Expect(!ValidateFloatsSidecar("{\"items\":[{\"path\":\"a\"}"),
         "floats truncated rejected");

  // --- icons: healthy ---
  Expect(ValidateIconsSidecar("{\"icons\":[]}"), "icons empty ok");
  Expect(ValidateIconsSidecar(
             "{\"icons\":[{\"name\":\"a\",\"x\":-100,\"y\":200}]}"),
         "icons item ok");
  // --- icons: corrupt ---
  Expect(!ValidateIconsSidecar("{}"), "icons missing key rejected");
  Expect(!ValidateIconsSidecar("{\"icons\":[{\"name\":\"a\",\"x\":1}]}"),
         "icons missing y rejected");
  Expect(!ValidateIconsSidecar(
             "{\"icons\":[{\"name\":\"\",\"x\":1,\"y\":2}]}"),
         "icons empty name rejected");
  Expect(!ValidateIconsSidecar(
             "{\"icons\":[{\"name\":\"a\",\"x\":1.5,\"y\":2}]}"),
         "icons fractional x rejected");
  Expect(!ValidateIconsSidecar(
             "{\"icons\":[{\"name\":\"a\",\"x\":99999999,\"y\":2}]}"),
         "icons x out of range rejected");
  Expect(!ValidateIconsSidecar("{\"icons\":[{\"name\":\"a\",\"x\":1,\"y\":2}]"),
         "icons truncated rejected");

  if (g_fails) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all snapshot-sidecar checks passed\n");
  return 0;
}
