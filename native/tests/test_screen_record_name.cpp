// Screen-record naming (AUDIT2 同秒覆盖): millisecond stem + existence
// uniquification in screen_record_name.h. Header-only, no Win32 — also
// runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_screen_record_name.cpp
#include "screen_record_name.h"

#include <cstdio>
#include <set>
#include <string>

namespace {

int g_fails = 0;
int g_checks = 0;

void ExpectEq(const std::wstring& got, const std::wstring& want,
              const char* msg) {
  ++g_checks;
  if (got != want) {
    std::fprintf(stderr, "FAIL: %s got=%ls want=%ls\n", msg, got.c_str(),
                 want.c_str());
    ++g_fails;
  }
}

void ExpectTrue(bool cond, const char* msg) {
  ++g_checks;
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  }
}

}  // namespace

int main() {
  // 毫秒 stem 格式：3 位补零，字典序即时间序。
  ExpectEq(RecordStemFromParts(2026, 12, 21, 11, 28, 55, 7),
           L"DeskTidy_20261221_112855_007", "stem zero-pads ms");
  ExpectEq(RecordStemFromParts(2026, 1, 2, 3, 4, 5, 999),
           L"DeskTidy_20260102_030405_999", "stem pads date/time fields");

  // 同秒不同毫秒 → 不同 stem（旧秒级 stem 在此必然撞名）。
  const std::wstring a = RecordStemFromParts(2026, 12, 21, 11, 28, 55, 100);
  const std::wstring b = RecordStemFromParts(2026, 12, 21, 11, 28, 55, 200);
  ExpectTrue(a != b, "same second, different ms -> different stem");

  auto in_set = [](const std::set<std::wstring>& taken) {
    return [&taken](const std::wstring& cand) {
      return taken.count(cand) != 0;
    };
  };

  // 空闲直接用 base，不加后缀（绝大多数录制走这条）。
  ExpectEq(UniqueRecordStem(a, in_set({})), a, "free base used as-is");

  // base 已有产物（同毫秒重录/旧录像同名）→ _2，绝不复用。
  ExpectEq(UniqueRecordStem(a, in_set({a})), a + L"_2",
           "taken base bumps to _2");
  ExpectEq(UniqueRecordStem(a, in_set({a, a + L"_2"})), a + L"_3",
           "taken base and _2 bump to _3");
  // 中间有空位就用空位，不跳号。
  ExpectEq(UniqueRecordStem(a, in_set({a, a + L"_3"})), a + L"_2",
           "first free suffix wins");

  // 合并 final 选名同口径：stem.mp4 已存在时 final 用 stem_2.mp4，
  // 而不是删掉旧成片（谓词在生产代码里查 .mp4 是否存在）。
  const std::set<std::wstring> finals{a};
  ExpectEq(UniqueRecordStem(a, in_set(finals)) + L".mp4", a + L"_2.mp4",
           "existing final bumps instead of being deleted");

  // 全部占用 → 空串，调用方放弃写入而非覆盖。
  ExpectEq(UniqueRecordStem(a, [](const std::wstring&) { return true; }), L"",
           "exhaustion returns empty");
  ExpectEq(UniqueRecordStem(L"", in_set({})), L"", "empty base stays empty");

  if (g_fails != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", g_fails, g_checks);
    return 1;
  }
  std::printf("test_screen_record_name: %d checks passed\n", g_checks);
  return 0;
}
