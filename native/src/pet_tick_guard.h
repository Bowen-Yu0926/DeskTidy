#pragma once

// Pet tick cadence decision (AUDIT5 P1: pet occlusion never throttled;
// AUDIT7 F3: real occlusion ratio instead of the foreground proxy).
//
// Header-only pure logic, unit-tested headless on Linux:
// tests/test_audit5_small_fixes.cpp.
//
// The pet lives in the desktop band (not topmost over apps). The old
// proxy — IsAppsForegroundQuiet, "a normal app owns the foreground" —
// throttled the pet to 250ms even when that app was a small window in
// the opposite corner and the pet was fully visible, and never
// deep-throttled when the pet was in fact completely covered. The
// real measurement (desktop_shell QueryPetOcclusionRatio) walks the Z-order
// above the pet, collects visible non-cloaked non-shell foreign
// window rects, and measures what fraction of the pet∪cluster union
// area they cover (CoveredRatio below). Bands:
//   >= 98% covered (after hysteresis): deep throttle, 1000ms, and
//          Tick skips Present/Predecode entirely;
//   50-98%: 250ms (the old quiet cadence);
//   < 50%:  33ms (fully/mostly visible — even if an app has focus).
// Static poses keep their slower cadence in every band (nothing moves
// between events): 1000ms deep/partial, 250ms visible.
// Interactive/transient motion (drag, physics fall, pose dissolve,
// crossfade, hearts, bubble/dock animation) keeps its fast cadence in
// every band: those are short-lived, user-caused, and StepPhysics
// clamps its dt, so throttling them would visibly slow the motion
// instead of just sampling the QPC animation clock less often. The
// cel/butterfly clocks integrate real elapsed time, so the throttled
// loop resumes on-phase (no drift, no replay of skipped cels).
//
// When the occlusion sample is unavailable (Z-walk API failure /
// window-count over the cap / internal kill switch), Inputs falls
// back to the old apps_foreground_quiet proxy unchanged.

#include <algorithm>
#include <cstdint>
#include <vector>

namespace pettick {

// ---- Occlusion geometry (pure) -------------------------------------
struct Rect {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
  bool Empty() const { return right <= left || bottom <= top; }
};

// Fraction of the union area of `targets` (pet window + dock cluster
// + menu) covered by the union of `occluders`. Coordinate compression
// over the clipped rect edges: exact for axis-aligned rects, no
// double-counting where occluders (or targets) overlap each other.
// Returns 0 when the targets have no area. Caller caps rect counts
// (targets <= ~4, occluders <= 64), so the O((2n)^2 * (t+o)) grid
// walk stays trivial.
inline double CoveredRatio(const std::vector<Rect>& targets,
                           const std::vector<Rect>& occluders) {
  std::vector<Rect> tgt;
  for (const Rect& r : targets) {
    if (!r.Empty()) tgt.push_back(r);
  }
  if (tgt.empty()) return 0.0;
  // Clip occluders to the targets' bounding box first; anything that
  // cannot intersect a target drops out before the grid is built.
  Rect bbox = tgt[0];
  for (const Rect& r : tgt) {
    bbox.left = (std::min)(bbox.left, r.left);
    bbox.top = (std::min)(bbox.top, r.top);
    bbox.right = (std::max)(bbox.right, r.right);
    bbox.bottom = (std::max)(bbox.bottom, r.bottom);
  }
  std::vector<Rect> occ;
  for (const Rect& r : occluders) {
    Rect c{(std::max)(r.left, bbox.left), (std::max)(r.top, bbox.top),
           (std::min)(r.right, bbox.right),
           (std::min)(r.bottom, bbox.bottom)};
    if (!c.Empty()) occ.push_back(c);
  }
  std::vector<int> xs;
  std::vector<int> ys;
  for (const Rect& r : tgt) {
    xs.push_back(r.left);
    xs.push_back(r.right);
    ys.push_back(r.top);
    ys.push_back(r.bottom);
  }
  for (const Rect& r : occ) {
    xs.push_back(r.left);
    xs.push_back(r.right);
    ys.push_back(r.top);
    ys.push_back(r.bottom);
  }
  auto uniq = [](std::vector<int>* v) {
    std::sort(v->begin(), v->end());
    v->erase(std::unique(v->begin(), v->end()), v->end());
  };
  uniq(&xs);
  uniq(&ys);
  auto contains = [](const std::vector<Rect>& rs, int x, int y) {
    for (const Rect& r : rs) {
      if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
        return true;
      }
    }
    return false;
  };
  int64_t target_area = 0;
  int64_t covered_area = 0;
  for (size_t xi = 0; xi + 1 < xs.size(); ++xi) {
    for (size_t yi = 0; yi + 1 < ys.size(); ++yi) {
      // Cell [xs[xi],xs[xi+1]) x [ys[yi],ys[yi+1]) is uniform: every
      // rect edge is a grid line, so the corner test decides the cell.
      if (!contains(tgt, xs[xi], ys[yi])) continue;
      const int64_t cell = static_cast<int64_t>(xs[xi + 1] - xs[xi]) *
                           (ys[yi + 1] - ys[yi]);
      target_area += cell;
      if (contains(occ, xs[xi], ys[yi])) covered_area += cell;
    }
  }
  if (target_area <= 0) return 0.0;
  return static_cast<double>(covered_area) /
         static_cast<double>(target_area);
}

enum class OcclusionBand {
  kVisible,  // < 50% covered
  kPartial,  // 50-98% covered (or first >=98% sample, pre-hysteresis)
  kDeep,     // >= 98% covered, confirmed
};

inline constexpr double kDeepCoverRatio = 0.98;
inline constexpr double kPartialCoverRatio = 0.50;

// Hysteresis: entering deep throttle needs 2 consecutive >=98%
// samples (a window flashing over the pet during Alt+Tab must not
// drop it to 1000ms), leaving needs only 1 sample below 98% (the
// user uncovering the pet gets the fast cadence back immediately).
struct OcclusionTracker {
  int deep_streak = 0;
  bool deep = false;
  OcclusionBand band = OcclusionBand::kVisible;

  OcclusionBand Update(double ratio) {
    if (ratio >= kDeepCoverRatio) {
      ++deep_streak;
      if (deep_streak >= 2) deep = true;
    } else {
      deep_streak = 0;
      deep = false;
    }
    if (deep) {
      band = OcclusionBand::kDeep;
    } else if (ratio >= kPartialCoverRatio) {
      band = OcclusionBand::kPartial;
    } else {
      band = OcclusionBand::kVisible;
    }
    return band;
  }
  void Reset() {
    deep_streak = 0;
    deep = false;
    band = OcclusionBand::kVisible;
  }
};

// ---- Tick cadence ---------------------------------------------------
struct Inputs {
  bool visible = false;
  bool dragging = false;
  bool game_suspended = false;
  // Physics fall / pose dissolve / crossfade / heart particles.
  bool high_rate_motion = false;
  // Multi-cel loop, live-paint pose or overlay animation.
  bool animated = false;
  // Speech bubble / dock-cluster animation: user-facing interaction with
  // the pet itself, which can be visible beside a non-maximized app.
  // Keeps the regular 33ms cadence; never occlusion-throttled.
  bool interactive_animation = false;
  // Real occlusion band, when a sample was available.
  bool occlusion_known = false;
  OcclusionBand occlusion = OcclusionBand::kVisible;
  // Fallback proxy when occlusion_known is false:
  // IsAppsForegroundQuiet() — a normal app owns the foreground.
  bool apps_foreground_quiet = false;
};

inline int WantedTickMs(const Inputs& in) {
  if (!in.visible) {
    return 1000;
  }
  if (in.dragging) {
    return 16;
  }
  if (in.game_suspended) {
    return 1000;
  }
  if (in.high_rate_motion) {
    return 16;
  }
  if (in.interactive_animation) {
    return 33;
  }
  if (in.occlusion_known) {
    switch (in.occlusion) {
      case OcclusionBand::kDeep:
        return 1000;
      case OcclusionBand::kPartial:
        return in.animated ? 250 : 1000;
      case OcclusionBand::kVisible:
        return in.animated ? 33 : 250;
    }
  }
  if (in.animated) {
    return in.apps_foreground_quiet ? 250 : 33;
  }
  // Static single-cel pose: nothing moves between events.
  return in.apps_foreground_quiet ? 1000 : 250;
}

}  // namespace pettick
