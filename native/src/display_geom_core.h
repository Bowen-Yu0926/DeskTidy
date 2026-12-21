#pragma once

// Pure display-geometry logic (AUDIT4 display batch A1/A2/A3/A4): no Win32,
// so it unit-tests on Linux like the other *_model.h / *_guard.h cores:
//   g++ -std=c++17 -I native/src native/tests/test_display_geom_core.cpp
// display_geom.cpp adapts Win32 monitor enumeration onto these types;
// fence_window / layout / screen_record consume the decisions.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace display_core {

struct RectI {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;

  int width() const { return right - left; }
  int height() const { return bottom - top; }
  bool operator==(const RectI& o) const {
    return left == o.left && top == o.top && right == o.right &&
           bottom == o.bottom;
  }
  bool operator!=(const RectI& o) const { return !(*this == o); }
};

struct MonitorGeomI {
  RectI monitor{};
  RectI work{};
  bool primary = false;
};

inline int64_t IntersectionArea(const RectI& a, const RectI& b) {
  const int w = std::min(a.right, b.right) - std::max(a.left, b.left);
  const int h = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
  if (w <= 0 || h <= 0) {
    return 0;
  }
  return static_cast<int64_t>(w) * static_cast<int64_t>(h);
}

// A1: rescue-clamp a stored rect (per-page fence geometry is absolute pixels
// with no fingerprint key) onto a monitor that still exists.
//
// Keep the rect untouched when it is still usable on the current topology:
// its centre sits on an existing monitor (or at least half of it is visible
// across monitors, e.g. an intentional straddle) AND it fits the monitor
// it mostly sits on (its home monitor), or is fully visible across
// monitors. That preserves user intent on an unchanged desktop — page
// switches must not yank fences that merely overlap the taskbar or
// straddle screens. Judging "fits" against the home MONITOR, not any
// work area (AUDIT5 part1): a full-height fence (1080 tall, work 1040
// with the taskbar) fits no work area yet is a normal placement and was
// shrunk on every page switch; conversely an oversize fence centred on
// a small monitor was kept merely because it would fit a different,
// larger monitor's work area, leaving most of it off-screen.
//
// Otherwise (monitor unplugged, resolution shrank, rect in the dead zone of
// an L-shaped layout) clamp fully into the best existing work area: the one
// it overlaps most, else the nearest by centre distance (primary wins
// ties). Size is preserved when it fits, capped to the work area when not.
// The caller must NOT write the clamped result back over the stored
// geometry: when the monitor returns, the original seat must still be
// there (layout.cpp's SyncPageGeometryFromTopLevel enforces that).
inline RectI ClampRectToExistingWorkAreas(
    const RectI& rc_in, const std::vector<MonitorGeomI>& mons) {
  RectI rc = rc_in;
  if (rc.width() < 1) {
    rc.right = rc.left + 1;
  }
  if (rc.height() < 1) {
    rc.bottom = rc.top + 1;
  }
  if (mons.empty()) {
    return rc;
  }
  const int64_t area =
      static_cast<int64_t>(rc.width()) * static_cast<int64_t>(rc.height());
  const int cx = rc.left + rc.width() / 2;
  const int cy = rc.top + rc.height() / 2;
  int64_t visible = 0;
  bool centre_on_monitor = false;
  // Home monitor = the one the rect overlaps most; "fits" is judged
  // against it (see header comment), never against an unrelated screen.
  const MonitorGeomI* home = nullptr;
  int64_t home_overlap = 0;
  for (const auto& m : mons) {
    const int64_t ov = IntersectionArea(rc, m.monitor);
    visible += ov;
    if (ov > home_overlap) {
      home_overlap = ov;
      home = &m;
    }
    if (cx >= m.monitor.left && cx < m.monitor.right && cy >= m.monitor.top &&
        cy < m.monitor.bottom) {
      centre_on_monitor = true;
    }
  }
  if (visible > area) {
    visible = area;  // overlapping monitors (mirror) double-count
  }
  const bool fits_home_monitor =
      home && rc.width() <= home->monitor.width() &&
      rc.height() <= home->monitor.height();
  const bool fully_visible = visible >= area;
  if ((centre_on_monitor || visible * 2 >= area) &&
      (fits_home_monitor || fully_visible)) {
    return rc;
  }

  // Pick the rescue work area.
  const MonitorGeomI* best = nullptr;
  int64_t best_overlap = 0;
  for (const auto& m : mons) {
    const int64_t ov = IntersectionArea(rc, m.work);
    if (ov > best_overlap ||
        (ov == best_overlap && ov > 0 && best && m.primary &&
         !best->primary)) {
      best = &m;
      best_overlap = ov;
    }
  }
  if (!best) {
    int64_t best_dist = -1;
    for (const auto& m : mons) {
      const int wx = m.work.left + m.work.width() / 2;
      const int wy = m.work.top + m.work.height() / 2;
      const int64_t dx = static_cast<int64_t>(cx - wx);
      const int64_t dy = static_cast<int64_t>(cy - wy);
      const int64_t dist = dx * dx + dy * dy;
      if (best_dist < 0 || dist < best_dist ||
          (dist == best_dist && best && m.primary && !best->primary)) {
        best = &m;
        best_dist = dist;
      }
    }
  }
  const RectI& work = best->work;
  const int w = std::min(rc.width(), std::max(1, work.width()));
  const int h = std::min(rc.height(), std::max(1, work.height()));
  int x = rc.left;
  int y = rc.top;
  if (x + w > work.right) {
    x = work.right - w;
  }
  if (y + h > work.bottom) {
    y = work.bottom - h;
  }
  if (x < work.left) {
    x = work.left;
  }
  if (y < work.top) {
    y = work.top;
  }
  return RectI{x, y, x + w, y + h};
}

// ---------------------------------------------------------------------------
// A3: display fingerprint. Panel prefix keeps the legacy
// `{x},{y},{w}x{h}@{mmW}x{mmH}mm@{dpr}` shape (FingerprintIsTransient and
// the monitor counter parse it), and appends `~{wx},{wy},{ww}x{wh}` plus
// `P` on the primary. Work area + primary in the key means taskbar
// move/resize/autohide and primary-display switches change the fingerprint
// and trigger the existing converge path instead of being invisible.
// Sort is by monitor origin with a device-name tiebreak (stacked monitors
// sharing an origin used to flip order between enumerations).
// ---------------------------------------------------------------------------
struct FingerprintPanel {
  RectI monitor{};
  RectI work{};
  bool primary = false;
  int mm_w = 520;
  int mm_h = 290;
  std::string dpr = "1";
  std::string device;  // sort tiebreak only, never serialised
};

inline std::string FormatDisplayFingerprint(
    std::vector<FingerprintPanel> panels) {
  std::sort(panels.begin(), panels.end(),
            [](const FingerprintPanel& a, const FingerprintPanel& b) {
              if (a.monitor.left != b.monitor.left) {
                return a.monitor.left < b.monitor.left;
              }
              if (a.monitor.top != b.monitor.top) {
                return a.monitor.top < b.monitor.top;
              }
              return a.device < b.device;
            });
  std::string out;
  for (size_t i = 0; i < panels.size(); ++i) {
    const auto& p = panels[i];
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%d,%d,%dx%d@%dx%dmm@%s~%d,%d,%dx%d%s",
                  p.monitor.left, p.monitor.top, p.monitor.width(),
                  p.monitor.height(), p.mm_w, p.mm_h, p.dpr.c_str(),
                  p.work.left, p.work.top, p.work.width(), p.work.height(),
                  p.primary ? "P" : "");
    if (i > 0) {
      out.push_back('|');
    }
    out += buf;
  }
  return out;
}

// ---------------------------------------------------------------------------
// A2: icon-grid metrics are physical pixels measured at one DPI (the
// primary/system DPI the Explorer desktop pitch was queried at). A fence on
// a different-DPI monitor must scale the cell by fence_dpi/source_dpi, or
// its caption font (already per-fence DPI) outgrows the cell and labels
// truncate on a 200% secondary next to a 100% primary (and vice versa).
// ---------------------------------------------------------------------------
struct GridMetricsI {
  int cell_w = 96;
  int cell_h = 102;
  int icon_size = 40;
  int caption_lines = 2;
  int source_dpi = 96;  // DPI cell_w/cell_h/icon_size are physical at
};

inline int ScaleForDpiRatio(int v, int target_dpi, int source_dpi) {
  if (source_dpi <= 0) {
    source_dpi = 96;
  }
  if (target_dpi <= 0) {
    target_dpi = source_dpi;
  }
  if (target_dpi == source_dpi) {
    return v;
  }
  // MulDiv rounding for the positive sizes used here.
  const int64_t num = static_cast<int64_t>(v) * target_dpi;
  const int64_t half = source_dpi / 2;
  return static_cast<int>((num >= 0 ? num + half : num - half) / source_dpi);
}

inline GridMetricsI ScaleGridMetricsForDpi(GridMetricsI m, int target_dpi) {
  if (target_dpi <= 0) {
    return m;
  }
  const int source = m.source_dpi > 0 ? m.source_dpi : 96;
  if (target_dpi == source) {
    m.source_dpi = target_dpi;
    return m;
  }
  m.cell_w = std::max(48, ScaleForDpiRatio(m.cell_w, target_dpi, source));
  m.cell_h = std::max(48, ScaleForDpiRatio(m.cell_h, target_dpi, source));
  m.icon_size =
      std::max(16, ScaleForDpiRatio(m.icon_size, target_dpi, source));
  m.source_dpi = target_dpi;
  return m;
}

// ---------------------------------------------------------------------------
// A4: screen-record session/power decision. Lock/suspend must pause a live
// recording (ffmpeg would otherwise keep capturing the lock screen and the
// microphone); unlock/resume only *offers* resume for a pause we caused —
// a manual pause stays paused with no prompt, and we never auto-resume
// into a desktop the user may not be looking at yet.
// ---------------------------------------------------------------------------
enum class RecordSessionEvent { Lock, Unlock, Suspend, Resume };
enum class RecordSessionAction { None, AutoPause, OfferResume };

inline RecordSessionAction DecideRecordSessionAction(
    RecordSessionEvent ev, bool recording, bool paused, bool auto_paused) {
  switch (ev) {
    case RecordSessionEvent::Lock:
    case RecordSessionEvent::Suspend:
      return (recording && !paused) ? RecordSessionAction::AutoPause
                                     : RecordSessionAction::None;
    case RecordSessionEvent::Unlock:
    case RecordSessionEvent::Resume:
      return (recording && paused && auto_paused)
                 ? RecordSessionAction::OfferResume
                 : RecordSessionAction::None;
  }
  return RecordSessionAction::None;
}

}  // namespace display_core
