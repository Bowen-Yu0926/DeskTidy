#pragma once

// Pet tick cadence decision (AUDIT5 P1: pet occlusion never throttled).
//
// Header-only pure logic, unit-tested headless on Linux:
// tests/test_audit5_small_fixes.cpp.
//
// The pet lives in the desktop band (not topmost over apps), so when a
// normal application owns the foreground (IsAppsForegroundQuiet) the pet is
// behind that app in the common maximized/fullscreen case and a 33ms tick
// is pure wakeup + layered-window compositing for a surface nobody sees.
// Quiet state therefore drops the regular cel loop to 250ms and a static
// pose to 1000ms. Interactive/transient motion (drag, physics fall, pose
// dissolve, crossfade, hearts) keeps its 16ms cadence even when quiet:
// those are short-lived, user-caused, and StepPhysics clamps its dt, so
// throttling them would visibly slow the motion instead of just sampling
// the QPC animation clock less often. The cel/butterfly clocks integrate
// real elapsed time, so the throttled loop resumes on-phase (no drift, no
// replay of skipped cels) when the desktop comes back.

namespace pettick {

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
  // IsAppsForegroundQuiet(): a normal app owns the foreground.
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
  if (in.animated) {
    return in.apps_foreground_quiet ? 250 : 33;
  }
  // Static single-cel pose: nothing moves between events.
  return in.apps_foreground_quiet ? 1000 : 250;
}

}  // namespace pettick
