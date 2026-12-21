#pragma once

#include <Windows.h>

#include <string>
#include <vector>

struct MonitorInfo {
  HMONITOR handle = nullptr;
  RECT monitor{};
  RECT work{};
  bool primary = false;
  wchar_t device[CCHDEVICENAME]{};
};

std::vector<MonitorInfo> EnumMonitors();
// Short-TTL cached copy of EnumMonitors() for layout/hit-test paths that run
// many times per second. Invalidated by InvalidateDisplayGeomCache() and when
// the monitor count changes.
std::vector<MonitorInfo> CachedMonitorList();
RECT VirtualScreenRect();
RECT PrimaryWorkArea();
// Monitor containing pt (or nearest).
RECT WorkAreaAtPoint(POINT pt);
// Work area for a window rect (Python snap_geometry screen pick): largest
// overlap with any monitor; if overlapping 2+ screens prefer primary.
RECT WorkAreaForRect(const RECT& rc);
// Clamp window rect into nearest monitor work area (keeps size if possible).
void ClampRectToWorkArea(RECT* rc);
// A1 rescue clamp for stored absolute geometry (per-page fence seats): if
// the rect is still usable on an existing monitor it is returned untouched
// (straddles / taskbar overlap keep user intent); if its monitor is gone
// (or it sits in an L-shaped dead zone / outgrew every work area) it is
// clamped fully into the best existing work area. `changed` (optional)
// reports whether the rect moved — callers must not persist a changed
// result over the stored geometry, or the seat is lost when the monitor
// returns. Pure logic in display_geom_core.h.
RECT ClampRectToExistingWorkAreas(const RECT& rc, bool* changed = nullptr);
// Magnetic snap to work-area edges then clamp (Python snap_geometry).
// threshold<=0 uses 24 px @ 96 DPI, scaled by monitor DPI (min 24).
void SnapRectToWorkArea(RECT* rc, int threshold = 0);

// Stable key: sorted monitors as
// `{x},{y},{w}x{h}@{mmW}x{mmH}mm@{dpr}~{wx},{wy},{ww}x{wh}[P]` joined by
// `|` (A3: work area + primary included, so taskbar move/resize/autohide
// and primary-display switches change the key and trigger convergence).
std::string DisplayFingerprint();
// True for plug/unplug intermediates and tiny/square fake panels (~800x800).
bool FingerprintIsTransient(const std::string& fp);
// 显示器拓扑、DPI 或工作区变化时立即清空显示器列表与物理尺寸缓存
void InvalidateDisplayGeomCache();

// ---------------------------------------------------------------------------
// G6 — runtime DPI change recalc.
// ---------------------------------------------------------------------------
// Effective DPI of the monitor containing pt (nearest), else system DPI.
int DpiAtPoint(POINT pt);
int SystemDpi();
// Scale a fence rect from one DPI to another (ratio round). No-op when equal.
void ScaleRectForDpi(int* x, int* y, int* w, int* h, int old_dpi, int new_dpi);

// ---------------------------------------------------------------------------
// G7 — Explorer icon grid metrics (Python desktop_icon_metrics.py).
// ---------------------------------------------------------------------------
struct IconGridMetrics {
  int cell_w = 96;  // grid pitch, physical px at source_dpi
  int cell_h = 102;
  int icon_size = 40;
  int caption_lines = 2;
  // A2: DPI cell_w/cell_h/icon_size were measured at (system/primary DPI
  // for Explorer-derived metrics, 96 for the design-value fallback).
  // Consumers on another monitor scale via ScaleIconGridMetricsForDpi.
  int source_dpi = 96;
};
// Scale grid metrics from their source_dpi to target_dpi (A2 per-fence
// DPI). No-op when equal or target_dpi <= 0.
IconGridMetrics ScaleIconGridMetricsForDpi(const IconGridMetrics& m,
                                           int target_dpi);
// Explorer DefView LVM spacing → SPI icon spacing → safe fallback, with
// DPI/font-scaled comfort padding. Falls back to the legacy fixed values.
// Hot-path cached (~750ms); call InvalidateIconGridMetricsCache before a
// forced re-read (Explorer icon-size change / RefreshIconGrids).
IconGridMetrics QueryIconGridMetrics();
void InvalidateIconGridMetricsCache();
// Scale metrics from one DPI to another (ratio round). No-op when equal.
// Minimum fence frame height for `rows` icon rows + header/pad chrome
// (display-adaptivity: max(ratio, content_min)). Uses Explorer grid metrics.
int MinFenceHeightForIconRows(int rows, const IconGridMetrics* metrics = nullptr);
// Design-px → monitor px (96-DPI sheet). dpi<=0 uses SystemDpi().
int ScalePxForDpi(int px, int dpi = 0);
// Scale a dialog design size for the monitor under `at`, then clamp to ~90% work.
void ScaleDialogSizeForPoint(POINT at, int* width, int* height);

// ---------------------------------------------------------------------------
// Aspect-preserving fit (pet cels must never stretch to fill a rect).
// ---------------------------------------------------------------------------
// Largest rect with the source's aspect ratio that fits inside a
// dst_w x dst_h box, horizontally centred and bottom-aligned (feet stay
// planted), in destination coordinates (origin 0,0). One dimension touches
// the box; the other is lround'ed, so aspect error stays within half a
// pixel. With allow_upscale=false a source that already fits keeps its own
// size (letterboxed, never enlarged) and only shrinks when it overflows —
// for cels whose on-screen size is already decided (mixed-canvas pose
// frames, the outgoing dissolve ghost). Any non-positive dimension yields
// an empty rect {0,0,0,0}.
RECT FitContainBottomCenter(int src_w, int src_h, int dst_w, int dst_h,
                            bool allow_upscale = true);
