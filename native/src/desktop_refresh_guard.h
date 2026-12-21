#pragma once

// Pure-logic guards for the desktop-content refresh pipeline (perf batch
// 2026-12-21): debounce with a max-wait cap, background-scan coalescing
// with stale-result rejection, and allocation-free item identity compare
// for the incremental fence/public apply. No Win32 — also runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_desktop_refresh_guard.cpp

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace desktop_refresh {

// Delay for the next debounced refresh. `first_pending_ms` is when the
// current burst started (0 = no burst yet, treat `now_ms` as the start).
// Plain trailing debounce starves under continuous shell churn (a large
// copy emitting CREATE/UPDATEDIR for tens of seconds never refreshes);
// the max-wait cap bounds how long the first event can be deferred.
inline uint64_t DebounceDelayMs(uint64_t now_ms, uint64_t first_pending_ms,
                                uint64_t debounce_ms, uint64_t max_wait_ms) {
  if (first_pending_ms == 0 || now_ms <= first_pending_ms) {
    return debounce_ms;
  }
  const uint64_t waited = now_ms - first_pending_ms;
  if (waited >= max_wait_ms) {
    return 0;  // cap reached: fire now instead of re-arming the debounce
  }
  const uint64_t remaining = max_wait_ms - waited;
  return remaining < debounce_ms ? remaining : debounce_ms;
}

// Coalesces background desktop scans: at most one in flight, further
// requests collapse into a single rerun, and a synchronous refresh
// (Invalidate) makes any in-flight result stale so it is dropped instead
// of overwriting fresher UI state with an older enumeration.
class ScanCoalescer {
 public:
  // Returns a non-zero token when the caller should start a scan now,
  // or 0 when a scan is already in flight (request queued as rerun).
  uint64_t Request() {
    if (in_flight_) {
      pending_ = true;
      return 0;
    }
    in_flight_ = true;
    in_flight_token_ = ++next_token_;
    in_flight_epoch_ = epoch_;
    return in_flight_token_;
  }

  struct Completion {
    bool apply = false;  // result is current: apply it on the UI thread
    bool rerun = false;  // a request arrived mid-scan: scan once more
  };

  Completion Complete(uint64_t token) {
    Completion out;
    if (!in_flight_ || token != in_flight_token_) {
      return out;  // unknown/duplicate completion: ignore entirely
    }
    in_flight_ = false;
    out.apply = in_flight_epoch_ == epoch_;
    out.rerun = pending_;
    pending_ = false;
    return out;
  }

  // A synchronous refresh just applied current state: any in-flight
  // background result predates it and must be dropped. A queued rerun
  // is kept — it may carry events that landed after the sync scan.
  void Invalidate() { ++epoch_; }

  bool InFlight() const { return in_flight_; }
  bool Pending() const { return pending_; }

 private:
  uint64_t epoch_ = 0;
  uint64_t next_token_ = 0;
  uint64_t in_flight_token_ = 0;
  uint64_t in_flight_epoch_ = 0;
  bool in_flight_ = false;
  bool pending_ = false;
};

// Allocation-free path identity: ASCII case-insensitive, '/' == '\\'.
// Matches DesktopItemIdentityEqual's key normalisation (which allocates
// two normalised copies per comparison) without touching the heap, so
// the incremental apply can compare whole lists on every refresh.
inline bool PathIdentityEqual(std::wstring_view a, std::wstring_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  auto norm = [](wchar_t c) -> wchar_t {
    if (c == L'/') {
      return L'\\';
    }
    if (c >= L'A' && c <= L'Z') {
      return static_cast<wchar_t>(c - L'A' + L'a');
    }
    return c;
  };
  for (size_t i = 0; i < a.size(); ++i) {
    if (norm(a[i]) != norm(b[i])) {
      return false;
    }
  }
  return true;
}

// FNV-1a mixers for apply-cache fingerprints (pin order, placements).
inline uint64_t MixBytes(uint64_t fp, const void* data, size_t len) {
  const auto* p = static_cast<const unsigned char*>(data);
  for (size_t i = 0; i < len; ++i) {
    fp ^= p[i];
    fp *= 1099511628211ull;
  }
  return fp;
}

inline uint64_t MixWide(uint64_t fp, std::wstring_view v) {
  fp = MixBytes(fp, v.data(), v.size() * sizeof(wchar_t));
  const wchar_t sep = L'\n';
  return MixBytes(fp, &sep, sizeof(sep));
}

inline uint64_t MixInt(uint64_t fp, long long v) {
  return MixBytes(fp, &v, sizeof(v));
}

constexpr uint64_t kFnvSeed = 1469598103934665603ull;

}  // namespace desktop_refresh
