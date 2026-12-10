#pragma once

#include <Windows.h>

#include <map>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Geometry primitives shared with fence_window / layout_editor (G1/G2).
// ---------------------------------------------------------------------------
struct LayoutPoint {
  int x = 0;
  int y = 0;
};

struct LayoutRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;

  int right() const { return x + w; }
  int bottom() const { return y + h; }
  int center_x() const { return x + w / 2; }
  int center_y() const { return y + h / 2; }

  bool Overlaps(const LayoutRect& o) const {
    return x < o.right() && o.x < right() && y < o.bottom() && o.y < bottom();
  }
};

// Per-page fence geometry / visibility (G3). Empty map on a FenceLayout means
// the top-level x/y/w/h applies to every page (old-format compatibility).
struct FencePageGeometry {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  bool visible = true;
  bool collapsed = false;
};

// Shared fence size floors (resize / heal / editor / collisions).
// Content-fit height still uses MinFenceHeightForIconRows on top of these.
constexpr int kFenceMinW = 160;
constexpr int kFenceMinH = 120;
constexpr int kFenceExpandedFloor = 180;
constexpr int kFenceDefaultW = 320;
constexpr int kFenceDefaultH = 400;

struct FenceLayout {
  std::string id;
  std::wstring title;
  int x = 100;
  int y = 40;
  int w = kFenceDefaultW;
  int h = kFenceDefaultH;
  int page = 0;
  // P2-11: multi-page membership (Python fence["pages"]). Empty → {page}.
  std::vector<int> pages;
  std::string style_id = "navy";
  std::wstring portal_path;
  // When true, window height is collapsed chrome; h still stores expanded height.
  bool collapsed = false;
  // Fences Auto-hide: collapse when pointer leaves; expand on hover.
  bool auto_hide = false;
  // User lock: drag/resize off (not system locked fences).
  bool position_locked = false;
  // Freezes icon set + order (no reorder / drop in-out / delete / rename).
  bool content_locked = false;
  // name | date | size | type | manual
  std::string sort_by = "name";
  // Sort direction for sort_by. Default false matches the pre-toggle render
  // (name/type ascending), and is overridden per key on load so date/size
  // keep their "newest/largest first" default for existing layouts.
  bool sort_desc = false;
  // grid | list
  std::string view_mode = "grid";
  // 【已下线，仅存量兼容】单分区样式覆盖：opacity / radius /
  // has_custom_colors+custom_bg+custom_accent 继续解析与回写，但渲染一律
  // 取样式预设值（预设即唯一真相），这些字段不再被 ApplyStyle/Present 咨询。
  int opacity = -1;
  int radius = -1;
  bool show_title = true;
  bool collapsible = true;
  bool has_custom_colors = false;
  COLORREF custom_bg = 0;
  COLORREF custom_accent = 0;
  // Fence shown on its page(s) (Python fence["visible"]).
  bool visible = true;
  // Per-fence organize kinds (G4): "icon" (.lnk/.url/.exe) / "file" (文档).
  // Empty = legacy extension-rule resolution (Python get_fence_organize_kinds).
  std::vector<std::string> organize_kinds;
  // Per-page geometry/visibility (G3). Key = 0-based page id.
  std::map<int, FencePageGeometry> page_geometries;
  // Per-fence icon zoom percent (70..160). Persisted (H1).
  int icon_zoom = 100;
  // Fences-style caption controls: how many lines an idle (unselected) label
  // shows, and whether captions are drawn at all. Selected items always show
  // the full name regardless of label_lines.
  int label_lines = 2;
  bool show_labels = true;
  // Grid pitch as a percent of the desktop's own cell metrics (100 = follow).
  int cell_scale = 100;
  // Dim the panel while the pointer is away (Fences "fade when not in use").
  bool fade_on_idle = false;
  // Manual icon order (paths) when sort_by == "manual" (H1).
  std::vector<std::wstring> pin_order;
  // ---------------------------------------------------------------------
  // Tabbed fences (Fences 6 parity). Fences sharing a non-empty tab_group id
  // are stacked into ONE visible panel: the title bar paints a tab per member
  // and only the active member's icons are shown. Switching tabs swaps which
  // member renders — the group keeps a single seat on the desktop.
  //
  // Empty tab_group = an ordinary standalone fence, so every existing
  // layout.json is unaffected.
  // ---------------------------------------------------------------------
  std::string tab_group;
  // Per-fence label inside its group. Empty → falls back to `title`.
  std::wstring tab_title;
  // True for the member whose content is currently shown in the group panel.
  // Exactly one member of a group should carry it; App reconciles on load.
  bool tab_active = false;
};

struct AppState {
  std::vector<FenceLayout> fences;
  std::vector<std::wstring> page_names;
  // U7 page.locked: per-page lock flag (index = page id). System pages 0/1 are
  // always locked regardless (Python is_locked_page_id); this vector controls
  // pages >= 2 (Python desktop_pages[].locked). Empty/missing entries = false.
  std::vector<bool> page_locked;
  int current_page = 0;
  bool dock_visible = true;
  bool pet_visible = true;
  std::string last_display_fingerprint;
};

// U7: a page is locked when it is a system page (0/1) or its `locked` flag is
// set. Mirrors Python system_defaults.is_locked_page_id / is_locked_page.
bool IsPageLocked(const AppState& state, int page);

std::wstring LayoutFilePath();
std::vector<FenceLayout> DefaultLayouts();
// Product defaults match Python system_defaults: 工作 / 文档.
std::vector<std::wstring> DefaultPageNames();
// Extra pages use 页N (Python pet chrome fallback).
std::wstring NextPageName(size_t one_based_index);
// Migrate legacy「第 N 页」defaults → 工作/文档; pad to at least 2 names.
void NormalizePageNames(std::vector<std::wstring>* names);
// Remap old ids system_software / system_page2 → system_software_side / system_docs.
void MigrateLegacySystemFences(std::vector<FenceLayout>* fences);
AppState LoadAppState();
// Load any layout JSON (snapshots). When inject_defaults is false, missing /
// empty files stay empty — no synthetic page-2 fence.
AppState LoadAppStateFromPath(const std::wstring& path, bool inject_defaults = true);
bool SaveAppState(const AppState& state);
// Back-compat helpers
std::vector<FenceLayout> LoadLayouts();
bool SaveLayouts(const std::vector<FenceLayout>& layouts);
std::string MakeFenceId();
// Clamp / rescue fences that are off-screen or tiny. Does NOT rewrite user
// proportions (market: Fences keeps resized sizes across reboot). Returns how
// many changed.
int HealFenceLayouts(std::vector<FenceLayout>* fences);
// Collapse runaway "\\\\" sequences from corrupt pin_order JSON (keep UNC \\).
std::wstring NormalizeStoredPath(const std::wstring& path);
// Page-0 常用/其他 row back to ~6:1 when badly stretched; docs fills work area
// floor. Keeps fence ids / titles / pins. Returns how many fences moved/resized.
// Explicit "修复布局" only — never call from automatic load/heal.
int RestoreSystemFenceProportions(std::vector<FenceLayout>* fences);
// When G3 page_geometries has an entry for fence.page, lift it to top-level
// x/y/w/h so SpawnFence / profiles cannot hide the user's last resize.
void PromoteHomePageGeometries(std::vector<FenceLayout>* fences);
// Keep page_geometries[page] aligned with top-level x/y/w/h (after heal/move).
void SyncPageGeometryFromTopLevel(FenceLayout* fence, int page);

// ---------------------------------------------------------------------------
// G1 — snap a moving fence to screen work-area edges (Python snap_geometry,
// EDGE_SNAP_THRESHOLD = 24) then to sibling edges/abuts (Fences-class align).
// `others` = same-page sibling rects. Pure; result clamped inside `work`.
// ---------------------------------------------------------------------------
LayoutPoint SnapFencePosition(const LayoutRect& moving,
                              const std::vector<LayoutRect>& others,
                              const LayoutRect& work, int snap_px);

// ---------------------------------------------------------------------------
// G2 — resolve same-page overlaps by dominant-axis push (Python
// apply_siblings_rejection "move" mode). Each rect is clamped to min_w/min_h
// first; rects processed in order push later rects off earlier ones. Pure.
// ---------------------------------------------------------------------------
void ResolveFenceCollisions(std::vector<LayoutRect>* rects, int min_w, int min_h);

// ---------------------------------------------------------------------------
// G3 — per-page fence geometry accessors.
// ---------------------------------------------------------------------------
// Geometry/visibility for `fence` on `page`; falls back to top-level x/y/w/h
// (visible=true, collapsed from the fence) when no per-page entry exists.
FencePageGeometry FenceGeometryForPage(const FenceLayout& fence, int page);
void SetFenceGeometryForPage(FenceLayout* fence, int page,
                             const FencePageGeometry& geo);
