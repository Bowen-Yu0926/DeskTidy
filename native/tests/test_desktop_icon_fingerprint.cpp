// Icon-content fingerprint (AUDIT4 part5 A5), pure logic.
#include "desktop_icon_fingerprint.h"

#include <cstdio>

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
  using namespace iconfp;

  const uint64_t base = FromStat(133000000000000000ull, 4096, 0x20);
  Expect(base != 0, "fingerprint never zero (0 = unknown sentinel)");
  Expect(FromStat(0, 0, 0) != 0, "zero stat still nonzero fingerprint");
  Expect(base == FromStat(133000000000000000ull, 4096, 0x20),
         "same stat same fingerprint");
  Expect(base != FromStat(133000000000000001ull, 4096, 0x20),
         "mtime change flips fingerprint");
  Expect(base != FromStat(133000000000000000ull, 4097, 0x20),
         "size change flips fingerprint");
  Expect(base != FromStat(133000000000000000ull, 4096, 0x10),
         "attribute change flips fingerprint");

  const uint64_t target = FromStat(133000000100000000ull, 8192, 0x20);
  Expect(Combine(base, target) != base, "target stat mixed in");
  Expect(Combine(base, target) !=
             Combine(base, FromStat(133000000200000000ull, 8192, 0x20)),
         "lnk target update flips combined fingerprint");
  Expect(Combine(base, 0) == base, "unknown target keeps own fingerprint");
  Expect(Combine(0, target) == target, "unknown own keeps target fingerprint");
  Expect(Combine(0, 0) == 0, "both unknown stays unknown");

  Expect(ProvesChange(base, target), "known differing fingerprints prove change");
  Expect(!ProvesChange(base, base), "equal fingerprints no change");
  Expect(!ProvesChange(base, 0), "unknown other side proves nothing");
  Expect(!ProvesChange(0, target), "unknown this side proves nothing");
  Expect(!ProvesChange(0, 0), "both unknown proves nothing");

  if (g_fails) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all passed\n");
  return 0;
}
