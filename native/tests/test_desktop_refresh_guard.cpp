// Pure-logic tests for desktop_refresh_guard.h (no Win32):
//   g++ -std=c++17 -I native/src native/tests/test_desktop_refresh_guard.cpp
#include "desktop_refresh_guard.h"

#include <cstdio>

namespace {
int g_failures = 0;
void Check(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    ++g_failures;
  }
}
}  // namespace

int main() {
  using namespace desktop_refresh;

  // Debounce: fresh burst gets the full trailing delay.
  Check(DebounceDelayMs(1000, 0, 750, 2000) == 750, "debounce fresh");
  Check(DebounceDelayMs(1000, 1000, 750, 2000) == 750, "debounce at start");
  // Mid-burst: still the trailing delay while under the cap.
  Check(DebounceDelayMs(1500, 1000, 750, 2000) == 750, "debounce mid");
  // Approaching the cap: delay shrinks so the burst fires by max-wait.
  Check(DebounceDelayMs(2600, 1000, 750, 2000) == 400, "debounce near cap");
  // At/past the cap: fire immediately (no starvation under churn).
  Check(DebounceDelayMs(3000, 1000, 750, 2000) == 0, "debounce at cap");
  Check(DebounceDelayMs(9000, 1000, 750, 2000) == 0, "debounce past cap");

  // Coalescer: single flight, queued rerun, stale drop.
  {
    ScanCoalescer c;
    const uint64_t t1 = c.Request();
    Check(t1 != 0 && c.InFlight(), "coalesce first starts");
    Check(c.Request() == 0 && c.Pending(), "coalesce second queues");
    Check(c.Request() == 0, "coalesce third still queues");
    const auto done = c.Complete(t1);
    Check(done.apply && done.rerun, "coalesce complete apply+rerun");
    Check(!c.InFlight() && !c.Pending(), "coalesce drained");
    const uint64_t t2 = c.Request();
    Check(t2 != 0 && t2 != t1, "coalesce rerun token");
    const auto done2 = c.Complete(t2);
    Check(done2.apply && !done2.rerun, "coalesce rerun completes clean");
  }
  {
    // Sync refresh during a background scan: result is stale, dropped;
    // a queued rerun survives so post-sync events are not lost.
    ScanCoalescer c;
    const uint64_t t1 = c.Request();
    Check(c.Request() == 0, "stale: queue rerun");
    c.Invalidate();
    const auto done = c.Complete(t1);
    Check(!done.apply && done.rerun, "stale: dropped, rerun kept");
    const uint64_t t2 = c.Request();
    Check(t2 != 0, "stale: rerun starts");
    Check(c.Complete(t2).apply, "stale: rerun applies");
  }
  {
    // Unknown / duplicate completions are ignored, state untouched.
    ScanCoalescer c;
    const uint64_t t1 = c.Request();
    const auto bogus = c.Complete(t1 + 99);
    Check(!bogus.apply && !bogus.rerun && c.InFlight(),
          "coalesce bogus token ignored");
    Check(c.Complete(t1).apply, "coalesce real token still applies");
    const auto dup = c.Complete(t1);
    Check(!dup.apply && !dup.rerun, "coalesce duplicate ignored");
  }

  // Path identity: case + slash folding, length, non-ASCII untouched.
  Check(PathIdentityEqual(L"C:\\Users\\A\\x.lnk", L"c:/users/a/X.LNK"),
        "path fold case+slash");
  Check(!PathIdentityEqual(L"C:\\a", L"C:\\ab"), "path length");
  Check(!PathIdentityEqual(L"C:\\a\\b", L"C:\\a\\c"), "path differ");
  Check(PathIdentityEqual(L"", L""), "path empty");
  Check(!PathIdentityEqual(L"\\\\srv\\share", L"\\srv\\share"),
        "path unc length");

  // Fingerprint mixers are order-sensitive and stable.
  const uint64_t a = MixWide(MixInt(kFnvSeed, 1), L"one");
  const uint64_t b = MixWide(MixInt(kFnvSeed, 1), L"one");
  const uint64_t d = MixWide(MixInt(kFnvSeed, 2), L"one");
  Check(a == b && a != d, "mix stable + sensitive");

  if (g_failures == 0) {
    std::printf("all desktop_refresh_guard tests passed\n");
    return 0;
  }
  std::printf("%d failure(s)\n", g_failures);
  return 1;
}
