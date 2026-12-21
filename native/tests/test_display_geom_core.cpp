// AUDIT4 display batch (A1/A2/A3/A4) pure-logic tests. Header-only core,
// no Win32 — also runs on Linux:
//   g++ -std=c++17 -Wall -Wextra -I native/src
//       native/tests/test_display_geom_core.cpp -o /tmp/test_display_geom_core
#include "display_geom_core.h"

#include <cstdio>
#include <string>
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

using display_core::ClampRectToExistingWorkAreas;
using display_core::MonitorGeomI;
using display_core::RectI;

bool RectEq(const RectI& r, int l, int t, int rr, int b) {
  return r.left == l && r.top == t && r.right == rr && r.bottom == b;
}

// Primary 1920x1080 (taskbar 40) + secondary to the right.
std::vector<MonitorGeomI> Dual() {
  return {
      {{0, 0, 1920, 1080}, {0, 0, 1920, 1040}, true},
      {{1920, 0, 3840, 1080}, {1920, 0, 3840, 1040}, false},
  };
}
std::vector<MonitorGeomI> PrimaryOnly() {
  return {{{0, 0, 1920, 1080}, {0, 0, 1920, 1040}, true}};
}

}  // namespace

int main() {
  // ---- A1: rescue clamp ----
  {
    // Seat on the unplugged secondary: clamped into the remaining work
    // area, size preserved, right/bottom aligned to the work edge.
    const RectI out = ClampRectToExistingWorkAreas(
        RectI{2400, 100, 3200, 700}, PrimaryOnly());
    Expect(RectEq(out, 1120, 100, 1920, 700),
           "A1 unplugged seat clamps into remaining work area");
  }
  {
    // Same seat while the secondary exists: untouched.
    const RectI seat{2400, 100, 3200, 700};
    Expect(ClampRectToExistingWorkAreas(seat, Dual()) == seat,
           "A1 on-monitor seat untouched");
  }
  {
    // Intentional straddle across both monitors: untouched.
    const RectI seat{1700, 100, 2300, 700};
    Expect(ClampRectToExistingWorkAreas(seat, Dual()) == seat,
           "A1 straddling seat untouched");
  }
  {
    // Overlapping the taskbar (centre on monitor): untouched — page
    // switches must not yank user placement on an unchanged desktop.
    const RectI seat{100, 700, 900, 1100};
    Expect(ClampRectToExistingWorkAreas(seat, PrimaryOnly()) == seat,
           "A1 taskbar-overlap seat untouched");
  }
  {
    // L-shaped layout dead zone: inside the virtual-screen bounding box
    // but on no monitor (secondary above-right, seat below it).
    const std::vector<MonitorGeomI> ell = {
        {{0, 0, 1920, 1080}, {0, 0, 1920, 1040}, true},
        {{1920, -1080, 3840, 0}, {1920, -1080, 3840, -40}, false},
    };
    const RectI out =
        ClampRectToExistingWorkAreas(RectI{2400, 200, 3200, 800}, ell);
    const bool in_primary = out.left >= 0 && out.top >= 0 &&
                            out.right <= 1920 && out.bottom <= 1040;
    const bool in_secondary = out.left >= 1920 && out.top >= -1080 &&
                              out.right <= 3840 && out.bottom <= -40;
    Expect(in_primary || in_secondary,
           "A1 dead-zone seat rescued onto a real monitor");
  }
  {
    // Oversize after a resolution shrink: capped to the work area.
    const RectI out = ClampRectToExistingWorkAreas(
        RectI{0, 0, 2560, 1400}, PrimaryOnly());
    Expect(RectEq(out, 0, 0, 1920, 1040), "A1 oversize seat capped to work");
  }
  {
    // Mostly off the right edge (centre off-monitor, <50% visible).
    const RectI out = ClampRectToExistingWorkAreas(
        RectI{1800, 100, 2600, 700}, PrimaryOnly());
    Expect(RectEq(out, 1120, 100, 1920, 700),
           "A1 mostly-off seat clamped fully in");
  }
  {
    // Nearest remaining monitor wins when two remain.
    const std::vector<MonitorGeomI> two = {
        {{0, 0, 1920, 1080}, {0, 0, 1920, 1040}, true},
        {{3840, 0, 5760, 1080}, {3840, 0, 5760, 1040}, false},
    };
    const RectI out =
        ClampRectToExistingWorkAreas(RectI{2600, 100, 3400, 700}, two);
    Expect(out.left >= 3840, "A1 rescue picks nearest work area");
  }
  {
    // No monitors (shouldn't happen): rect passes through normalised.
    const RectI out = ClampRectToExistingWorkAreas(RectI{10, 10, 5, 5}, {});
    Expect(RectEq(out, 10, 10, 11, 11), "A1 empty topology normalises");
  }
  {
    // AUDIT5: full-height fence (1080 tall, work 1040) is a normal
    // placement — it fits no work area but fits its home monitor, so
    // page switches must not shrink it to 1040.
    const RectI seat{100, 0, 700, 1080};
    Expect(ClampRectToExistingWorkAreas(seat, PrimaryOnly()) == seat,
           "AUDIT5 full-height fence not shrunk to work height");
  }
  {
    // AUDIT5: full-width fence with a left taskbar (work starts x=64).
    const std::vector<MonitorGeomI> side = {
        {{0, 0, 1920, 1080}, {64, 0, 1920, 1080}, true},
    };
    const RectI seat{0, 100, 1920, 700};
    Expect(ClampRectToExistingWorkAreas(seat, side) == seat,
           "AUDIT5 full-width fence not shrunk by side taskbar");
  }
  {
    // AUDIT5 leak: oversize fence centred on a small monitor must
    // clamp to that monitor even though it would fit the big one's
    // work area (fits-some-work used to keep it mostly off-screen).
    const std::vector<MonitorGeomI> big_small = {
        {{0, 0, 3840, 2160}, {0, 0, 3840, 2120}, true},
        {{3840, 0, 5120, 720}, {3840, 0, 5120, 680}, false},
    };
    const RectI out =
        ClampRectToExistingWorkAreas(RectI{4000, 0, 6000, 1000}, big_small);
    Expect(RectEq(out, 3840, 0, 5120, 680),
           "AUDIT5 oversize fence on small monitor clamps to it");
  }
  {
    // Intentional span wider than either monitor but fully visible
    // across both: untouched.
    const RectI seat{500, 100, 3500, 700};
    Expect(ClampRectToExistingWorkAreas(seat, Dual()) == seat,
           "AUDIT5 fully-visible span across monitors untouched");
  }
  {
    // Taller than the home monitor and not fully visible: still
    // rescue-clamped (the full-height exemption is not a blank cheque).
    const RectI out =
        ClampRectToExistingWorkAreas(RectI{100, 0, 700, 1600}, PrimaryOnly());
    Expect(RectEq(out, 100, 0, 700, 1040),
           "AUDIT5 over-tall fence still capped to work");
  }

  // ---- A3: fingerprint carries work area + primary ----
  {
    using display_core::FingerprintPanel;
    using display_core::FormatDisplayFingerprint;
    FingerprintPanel a;
    a.monitor = {0, 0, 1920, 1080};
    a.work = {0, 0, 1920, 1040};
    a.primary = true;
    a.dpr = "1";
    a.device = "\\\\.\\DISPLAY1";
    FingerprintPanel b;
    b.monitor = {1920, 0, 3840, 1080};
    b.work = {1920, 0, 3840, 1080};
    b.primary = false;
    b.dpr = "2";
    b.device = "\\\\.\\DISPLAY2";
    const std::string fp = FormatDisplayFingerprint({b, a});
    Expect(fp == "0,0,1920x1080@520x290mm@1~0,0,1920x1040P|"
                 "1920,0,1920x1080@520x290mm@2~1920,0,1920x1080",
           "A3 fingerprint format (sorted, work+primary)");
    // Taskbar taller -> different key.
    FingerprintPanel a2 = a;
    a2.work.bottom = 1000;
    Expect(FormatDisplayFingerprint({a2, b}) != fp,
           "A3 taskbar height change changes fingerprint");
    // Taskbar to the left edge -> different key.
    FingerprintPanel a3 = a;
    a3.work = {64, 0, 1920, 1080};
    Expect(FormatDisplayFingerprint({a3, b}) != fp,
           "A3 taskbar edge change changes fingerprint");
    // Primary switch (geometry identical) -> different key.
    FingerprintPanel a4 = a;
    a4.primary = false;
    FingerprintPanel b4 = b;
    b4.primary = true;
    Expect(FormatDisplayFingerprint({a4, b4}) != fp,
           "A3 primary switch changes fingerprint");
    // Enumeration order must not matter, incl. stacked same-origin panels.
    FingerprintPanel c = a;
    c.device = "\\\\.\\DISPLAY9";
    c.dpr = "1.5";
    Expect(FormatDisplayFingerprint({a, c}) ==
               FormatDisplayFingerprint({c, a}),
           "A3 same-origin sort is enumeration-order stable");
  }

  // ---- A2: per-fence DPI grid scaling ----
  {
    using display_core::GridMetricsI;
    using display_core::ScaleGridMetricsForDpi;
    GridMetricsI primary100{116, 120, 48, 2, 96};
    const GridMetricsI on200 = ScaleGridMetricsForDpi(primary100, 192);
    Expect(on200.cell_w == 232 && on200.icon_size == 96 &&
               on200.source_dpi == 192,
           "A2 100% primary metrics double on 200% secondary");
    GridMetricsI primary200{232, 240, 96, 2, 192};
    const GridMetricsI on100 = ScaleGridMetricsForDpi(primary200, 96);
    Expect(on100.cell_w == 116 && on100.icon_size == 48,
           "A2 200% primary metrics halve on 100% secondary");
    const GridMetricsI same = ScaleGridMetricsForDpi(primary100, 96);
    Expect(same.cell_w == 116 && same.icon_size == 48,
           "A2 same-DPI metrics unchanged");
    const GridMetricsI at150 = ScaleGridMetricsForDpi(primary100, 144);
    Expect(at150.cell_w == 174, "A2 150% scaling rounds like MulDiv");
    // Round-trip stability.
    const GridMetricsI back = ScaleGridMetricsForDpi(on200, 96);
    Expect(back.cell_w == 116 && back.icon_size == 48,
           "A2 scaling round-trips");
  }

  // ---- A4: record session decision ----
  {
    using display_core::DecideRecordSessionAction;
    using display_core::RecordSessionAction;
    using display_core::RecordSessionEvent;
    Expect(DecideRecordSessionAction(RecordSessionEvent::Lock, true, false,
                                     false) ==
               RecordSessionAction::AutoPause,
           "A4 lock pauses live recording");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Suspend, true,
                                     false, false) ==
               RecordSessionAction::AutoPause,
           "A4 suspend pauses live recording");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Lock, true, true,
                                     false) == RecordSessionAction::None,
           "A4 lock leaves manual pause alone");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Lock, false, false,
                                     false) == RecordSessionAction::None,
           "A4 lock with no recording is a no-op");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Unlock, true, true,
                                     true) ==
               RecordSessionAction::OfferResume,
           "A4 unlock offers resume after auto-pause");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Resume, true, true,
                                     true) ==
               RecordSessionAction::OfferResume,
           "A4 wake offers resume after auto-pause");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Unlock, true, true,
                                     false) == RecordSessionAction::None,
           "A4 unlock does not prompt after manual pause");
    Expect(DecideRecordSessionAction(RecordSessionEvent::Unlock, true, false,
                                     false) == RecordSessionAction::None,
           "A4 unlock while recording is a no-op");
  }

  if (g_fails) {
    std::fprintf(stderr, "%d assertion(s) failed\n", g_fails);
    return 1;
  }
  std::printf("all display geom core tests passed\n");
  return 0;
}
