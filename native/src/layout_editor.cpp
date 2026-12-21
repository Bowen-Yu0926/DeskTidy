#include "layout_editor.h"

#include "display_geom.h"
#include "fence_style.h"
#include "i18n.h"
#include "mist_msg.h"
#include "prompt_text.h"
#include "toast.h"
#include "theme_surface.h"

#include <ShlObj.h>
#include <windowsx.h>

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr wchar_t kClass[] = L"DeskTidyNativeLayoutEditor";
constexpr int kHandle = 8;
constexpr int kMinW = kFenceMinW;
constexpr int kMinH = kFenceMinH;
constexpr int kGridPx = 40;   // grid snap pitch
constexpr int kSnapPx = 24;   // edge snap (Python EDGE_SNAP_THRESHOLD)
constexpr int kMaxPages = 12; // Python 分页上限

AppState* g_state = nullptr;
int g_edit_page = 0;
std::vector<int> g_sel;                  // selected fence indices (into fences)
int g_drag = -1;                         // primary drag fence index
int g_resize = -1;
bool g_grid_on = false;
bool g_snap_on = true;
std::vector<std::pair<int, POINT>> g_drag_origins;
POINT g_grab{};
SIZE g_start_size{};
bool g_ok = false;
HWND g_hwnd = nullptr;

RECT g_footer_btns[7]{};
RECT g_toggle_btns[3]{};
RECT g_new_page_tab{};
std::vector<RECT> g_page_tabs;
std::vector<RECT> g_style_chips;

// Hover target (chrome first, then canvas fence); index is tab/chip/
// toggle/footer position, or the fence index for HoverFence.
enum HoverKind {
  HoverNone,
  HoverPageTab,
  HoverNewPage,
  HoverToggle,
  HoverChip,
  HoverFooter,
  HoverFence,
};
int g_hover_kind = HoverNone;
int g_hover_idx = -1;
bool g_tracking_leave = false;

// Unified UI font (Microsoft YaHei UI, as the rest of the app), cached
// per DPI and released on WM_DESTROY.
HFONT g_font = nullptr;
HFONT g_font_bold = nullptr;
int g_font_dpi = 0;

// Drop hover without repainting (callers invalidate anyway); used when
// fence indices shift so a stale index cannot highlight the wrong fence.
void ResetHover() {
  g_hover_kind = HoverNone;
  g_hover_idx = -1;
}

// ---------------------------------------------------------------------------
// Page membership / geometry (G3 model from layout.h).
// ---------------------------------------------------------------------------
bool FenceOnPage(const FenceLayout& f, int page) {
  // Align FenceWindow::OnPage / organize: pages[] wins when set.
  if (page < 0) {
    return false;
  }
  if (!f.pages.empty()) {
    for (int p : f.pages) {
      if (p == page) {
        return true;
      }
    }
    return false;
  }
  if (f.page_geometries.count(page)) {
    return true;
  }
  return f.page == page;
}

std::vector<int> PageFenceIndices() {
  std::vector<int> out;
  if (!g_state) {
    return out;
  }
  for (int i = 0; i < static_cast<int>(g_state->fences.size()); ++i) {
    if (FenceOnPage(g_state->fences[static_cast<size_t>(i)], g_edit_page)) {
      out.push_back(i);
    }
  }
  return out;
}

FencePageGeometry GeomOf(int idx) {
  return FenceGeometryForPage(g_state->fences[static_cast<size_t>(idx)],
                              g_edit_page);
}

void SetGeom(int idx, const FencePageGeometry& geo) {
  SetFenceGeometryForPage(&g_state->fences[static_cast<size_t>(idx)],
                          g_edit_page, geo);
}

bool HasSelection() {
  for (int idx : g_sel) {
    if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
      return true;
    }
  }
  return false;
}

bool IsSelected(int idx) {
  return std::find(g_sel.begin(), g_sel.end(), idx) != g_sel.end();
}

int PrimarySelected() {
  return g_sel.empty() ? -1 : g_sel.front();
}

// ---------------------------------------------------------------------------
// DPI / font / palette helpers. All chrome metrics below are 96-DPI design
// px scaled through Sx(); hit rects are stored already scaled, so painting
// and hit-testing share one geometry at any DPI.
// ---------------------------------------------------------------------------
int EditorDpi(HWND hwnd) {
  const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
  if (dpi > 0) {
    return static_cast<int>(dpi);
  }
  const int sys = SystemDpi();
  return sys > 0 ? sys : 96;
}

int Sx(HWND hwnd, int px96) {
  return MulDiv(px96, EditorDpi(hwnd), 96);
}

void EnsureFonts(HWND hwnd) {
  const int dpi = EditorDpi(hwnd);
  if (g_font && g_font_bold && g_font_dpi == dpi) {
    return;
  }
  if (g_font) {
    DeleteObject(g_font);
    g_font = nullptr;
  }
  if (g_font_bold) {
    DeleteObject(g_font_bold);
    g_font_bold = nullptr;
  }
  const int height = -MulDiv(13, dpi, 96);
  g_font = CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  g_font_bold = CreateFontW(height, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  g_font_dpi = dpi;
}

void ReleaseFonts() {
  if (g_font) {
    DeleteObject(g_font);
    g_font = nullptr;
  }
  if (g_font_bold) {
    DeleteObject(g_font_bold);
    g_font_bold = nullptr;
  }
  g_font_dpi = 0;
}

// Current six-theme derived palette; when the global slot is empty
// (very early / foreign process) derive from the default preset instead
// of hard-coding colours, so every surface stays theme-derived.
theme_surface::Palette EditorPalette() {
  theme_surface::Palette pal;
  if (theme_surface::CurrentPalette(&pal)) {
    return pal;
  }
  return theme_surface::Derive(DefaultFenceStyle());
}

// Real visibility state of the selection (the 显示/隐藏 switch must show
// this, not whether something happens to be selected).
enum VisState { VisNone, VisAllShown, VisAllHidden, VisMixed };

VisState SelectionVisibility() {
  if (!g_state) {
    return VisNone;
  }
  bool any = false;
  bool any_shown = false;
  bool any_hidden = false;
  for (int idx : g_sel) {
    if (idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
      continue;
    }
    any = true;
    if (GeomOf(idx).visible) {
      any_shown = true;
    } else {
      any_hidden = true;
    }
  }
  if (!any) {
    return VisNone;
  }
  if (any_shown && any_hidden) {
    return VisMixed;
  }
  return any_shown ? VisAllShown : VisAllHidden;
}

// Style id shared by the whole selection, or "" when nothing is selected
// or the selection mixes styles (then no chip may claim to be current).
std::string UniformSelectedStyleId() {
  if (!g_state) {
    return std::string();
  }
  std::string id;
  for (int idx : g_sel) {
    if (idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
      continue;
    }
    const std::string& cur =
        g_state->fences[static_cast<size_t>(idx)].style_id;
    if (id.empty()) {
      id = cur;
    } else if (id != cur) {
      return std::string();
    }
  }
  return id;
}

// ---------------------------------------------------------------------------
// Chrome layout (tabs / chips / slider / toggles / footer).
// ---------------------------------------------------------------------------
int TextWidth(HDC hdc, const std::wstring& s) {
  SIZE sz{};
  GetTextExtentPoint32W(hdc, s.c_str(), static_cast<int>(s.size()), &sz);
  return sz.cx;
}

RECT CanvasRect(HWND hwnd) {
  RECT rc{};
  GetClientRect(hwnd, &rc);
  rc.left = Sx(hwnd, 12);
  rc.top = Sx(hwnd, 58);
  rc.right -= Sx(hwnd, 12);
  rc.bottom -= Sx(hwnd, 112);
  return rc;
}

void LayoutChrome(HWND hwnd) {
  RECT rc{};
  GetClientRect(hwnd, &rc);
  EnsureFonts(hwnd);
  HDC hdc = GetDC(hwnd);
  // Measure tabs with the semibold face: the current tab is drawn bold,
  // so its rect must fit the widest rendering (paint/hit stay in sync).
  HGDIOBJ old_font = g_font_bold ? SelectObject(hdc, g_font_bold) : nullptr;

  // Page tabs. Current page is shown by the accent fill alone (no ●
  // prefix), resting tabs stay plate — resting never looks selected.
  g_page_tabs.clear();
  int tx = Sx(hwnd, 12);
  const int ty = Sx(hwnd, 30);
  const int th = Sx(hwnd, 22);
  if (g_state) {
    for (size_t i = 0; i < g_state->page_names.size(); ++i) {
      const int w = TextWidth(hdc, g_state->page_names[i]) + Sx(hwnd, 24);
      g_page_tabs.push_back({tx, ty, tx + w, ty + th});
      tx += w + Sx(hwnd, 4);
    }
  }
  g_new_page_tab = {tx, ty, tx + Sx(hwnd, 24), ty + th};
  if (old_font) {
    SelectObject(hdc, old_font);
  }
  ReleaseDC(hwnd, hdc);

  // Upper footer row: style chips + toggles. Chip width fits the widest
  // label with its current-style check (✓跟随壁纸); the visibility
  // toggle fits its longest state label (部分隐藏).
  // (The per-fence opacity slider was retired: fence appearance is fully
  // preset-driven, so the editor no longer writes FenceLayout.opacity.)
  const int cy = rc.bottom - Sx(hwnd, 96);
  const int chh = Sx(hwnd, 26);
  g_style_chips.clear();
  int cx = Sx(hwnd, 12);
  const auto styles = AllFenceStyles();
  for (size_t i = 0; i < styles.size(); ++i) {
    g_style_chips.push_back({cx, cy, cx + Sx(hwnd, 72), cy + chh});
    cx += Sx(hwnd, 72) + Sx(hwnd, 6);
  }
  // Footer buttons (+ P1-4 整理规则).
  const int by = rc.bottom - Sx(hwnd, 56);
  const int bh = Sx(hwnd, 30);
  int bx = Sx(hwnd, 12);
  const int bw[7] = {72, 64, 64, 64, 72, 72, 88};
  for (int i = 0; i < 7; ++i) {
    g_footer_btns[i] = {bx, by, bx + Sx(hwnd, bw[i]), by + bh};
    bx += Sx(hwnd, bw[i]) + Sx(hwnd, 8);
  }
  const int footer_end = bx - Sx(hwnd, 8);

  // Toggles normally sit right of the chips; when the window was
  // clamped to a small work area at high DPI that row would overflow,
  // so they drop to the footer's free right side instead. Either way
  // the stored rects are what painting and hit-testing both use.
  const int toggle_w = Sx(hwnd, 96) + Sx(hwnd, 6) + Sx(hwnd, 54) +
                       Sx(hwnd, 6) + Sx(hwnd, 54);
  int toggle_x = cx + Sx(hwnd, 12);
  int toggle_y = cy;
  if (toggle_x + toggle_w > rc.right - Sx(hwnd, 12)) {
    toggle_x = (std::max)(footer_end + Sx(hwnd, 12),
                          static_cast<int>(rc.right) - Sx(hwnd, 12) - toggle_w);
    toggle_y = by + (bh - chh) / 2;
  }
  g_toggle_btns[0] = {toggle_x, toggle_y, toggle_x + Sx(hwnd, 96),
                      toggle_y + chh};
  toggle_x += Sx(hwnd, 96) + Sx(hwnd, 6);
  g_toggle_btns[1] = {toggle_x, toggle_y, toggle_x + Sx(hwnd, 54),
                      toggle_y + chh};
  toggle_x += Sx(hwnd, 54) + Sx(hwnd, 6);
  g_toggle_btns[2] = {toggle_x, toggle_y, toggle_x + Sx(hwnd, 54),
                      toggle_y + chh};
}

int HitPageTab(POINT pt) {
  if (PtInRect(&g_new_page_tab, pt)) {
    return -2;  // new page
  }
  for (size_t i = 0; i < g_page_tabs.size(); ++i) {
    if (PtInRect(&g_page_tabs[i], pt)) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int HitToggle(POINT pt) {
  for (int i = 0; i < 3; ++i) {
    if (PtInRect(&g_toggle_btns[i], pt)) {
      return i;
    }
  }
  return -1;
}

int HitStyleChip(POINT pt) {
  for (size_t i = 0; i < g_style_chips.size(); ++i) {
    if (PtInRect(&g_style_chips[i], pt)) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int HitFooter(POINT pt) {
  for (int i = 0; i < 7; ++i) {
    if (PtInRect(&g_footer_btns[i], pt)) {
      return i + 1;
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Canvas coordinate mapping (virtual screen <-> canvas).
// ---------------------------------------------------------------------------
void RectToCanvas(HWND hwnd, int x, int y, int w, int h, RECT* out) {
  const RECT canvas = CanvasRect(hwnd);
  const RECT work = VirtualScreenRect();
  const int vw = (std::max)(1, static_cast<int>(work.right - work.left));
  const int vh = (std::max)(1, static_cast<int>(work.bottom - work.top));
  const int cw = (std::max)(1, static_cast<int>(canvas.right - canvas.left));
  const int ch = (std::max)(1, static_cast<int>(canvas.bottom - canvas.top));
  out->left = canvas.left + (x - work.left) * cw / vw;
  out->top = canvas.top + (y - work.top) * ch / vh;
  out->right = canvas.left + (x + w - work.left) * cw / vw;
  out->bottom = canvas.top + (y + h - work.top) * ch / vh;
}

bool HitSEHandle(const RECT& r, int x, int y, int handle_px) {
  return x >= r.right - handle_px && x <= r.right + 2 &&
         y >= r.bottom - handle_px && y <= r.bottom + 2;
}

int HitFence(HWND hwnd, int x, int y, bool* on_se) {
  if (on_se) {
    *on_se = false;
  }
  const auto idxs = PageFenceIndices();
  for (auto it = idxs.rbegin(); it != idxs.rend(); ++it) {
    FencePageGeometry geo = GeomOf(*it);
    RECT r{};
    RectToCanvas(hwnd, geo.x, geo.y, geo.w, geo.h, &r);
    if (HitSEHandle(r, x, y, Sx(hwnd, kHandle))) {
      if (on_se) {
        *on_se = true;
      }
      return *it;
    }
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
      return *it;
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Mutations.
// ---------------------------------------------------------------------------
void SwitchPage(int page) {
  if (!g_state) {
    return;
  }
  if (page < 0 || page >= static_cast<int>(g_state->page_names.size())) {
    return;
  }
  g_edit_page = page;
  ResetHover();
  g_sel.clear();
  g_drag = -1;
  g_resize = -1;
}

void SetFencePos(int idx, int x, int y) {
  FencePageGeometry geo = GeomOf(idx);
  geo.x = x;
  geo.y = y;
  SetGeom(idx, geo);
}

int SnapGrid(int v, int origin) {
  if (!g_grid_on) {
    return v;
  }
  const int off = v - origin;
  return origin + (off / kGridPx) * kGridPx;
}

void ApplyEdgeSnap(int idx) {
  if (!g_snap_on || !g_state) {
    return;
  }
  FencePageGeometry geo = GeomOf(idx);
  LayoutRect moving{geo.x, geo.y, geo.w, geo.h};
  std::vector<LayoutRect> others;
  for (int j : PageFenceIndices()) {
    if (j == idx) {
      continue;
    }
    FencePageGeometry g = GeomOf(j);
    others.push_back({g.x, g.y, g.w, g.h});
  }
  const RECT work = VirtualScreenRect();
  const LayoutRect wr{work.left, work.top, work.right - work.left,
                      work.bottom - work.top};
  const LayoutPoint p = SnapFencePosition(moving, others, wr, kSnapPx);
  geo.x = p.x;
  geo.y = p.y;
  SetGeom(idx, geo);
}

void ApplyStyleToSelection(int chip) {
  const auto styles = AllFenceStyles();
  if (chip < 0 || chip >= static_cast<int>(styles.size()) || !g_state) {
    return;
  }
  for (int idx : g_sel) {
    if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
      g_state->fences[static_cast<size_t>(idx)].style_id = styles[chip]->id;
    }
  }
}

void CycleSelectedStyle() {
  if (!g_state || g_sel.empty()) {
    return;
  }
  const auto styles = AllFenceStyles();
  if (styles.empty()) {
    return;
  }
  const int idx = PrimarySelected();
  if (idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
    return;
  }
  auto& f = g_state->fences[static_cast<size_t>(idx)];
  size_t cur = 0;
  for (size_t i = 0; i < styles.size(); ++i) {
    if (styles[i]->id == f.style_id) {
      cur = (i + 1) % styles.size();
      break;
    }
  }
  f.style_id = styles[cur]->id;
}

void ToggleVisible() {
  if (!g_state || g_sel.empty()) {
    return;
  }
  for (int idx : g_sel) {
    if (idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
      continue;
    }
    FencePageGeometry geo = GeomOf(idx);
    geo.visible = !geo.visible;
    SetGeom(idx, geo);
  }
}

void AddFence() {
  if (!g_state) {
    return;
  }
  FenceLayout fl;
  fl.id = MakeFenceId();
  fl.title = L"新分区";
  const RECT work = PrimaryWorkArea();
  const int count = static_cast<int>(PageFenceIndices().size());
  fl.x = work.left + 80 + count * 24;
  fl.y = work.top + 60 + count * 24;
  fl.w = kFenceDefaultW;
  fl.h = (std::max)(kFenceDefaultH, MinFenceHeightForIconRows(2));
  fl.page = g_edit_page;
  // New fences follow the current theme (default preset when the slot
  // is empty) instead of a hard-coded style.
  const FenceStylePreset* cur_preset = theme_surface::CurrentPreset();
  fl.style_id = cur_preset ? cur_preset->id : DefaultFenceStyle().id;
  g_state->fences.push_back(fl);
  g_sel = {static_cast<int>(g_state->fences.size()) - 1};
}

void DeleteSelected() {
  if (!g_state || g_sel.empty()) {
    return;
  }
  // Keep at least one fence per page (including multi-select Ctrl+A).
  const auto page_indices = PageFenceIndices();
  size_t sel_on_page = 0;
  for (int idx : g_sel) {
    if (std::find(page_indices.begin(), page_indices.end(), idx) !=
        page_indices.end()) {
      ++sel_on_page;
    }
  }
  if (page_indices.size() <= 1 || page_indices.size() <= sel_on_page) {
    ShowToast(Tr("layout_keep_one"));
    return;
  }
  for (int idx : g_sel) {
    if (idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
      continue;
    }
    if (g_state->fences[static_cast<size_t>(idx)].id.rfind("system_", 0) == 0) {
      ShowToast(Tr("layout_no_system"));
      return;
    }
  }
  // Erase from high to low so indices stay valid.
  std::sort(g_sel.begin(), g_sel.end(), std::greater<int>());
  g_sel.erase(std::unique(g_sel.begin(), g_sel.end()), g_sel.end());
  for (int idx : g_sel) {
    if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
      g_state->fences.erase(g_state->fences.begin() + idx);
    }
  }
  g_sel.clear();
  ResetHover();
  g_drag = -1;
  g_resize = -1;
}

void BrowsePortal() {
  if (!g_state || g_sel.empty()) {
    return;
  }
  // P2-15: if any selected fence is already a portal, offer clear / replace.
  bool any_portal = false;
  for (int idx : g_sel) {
    if (idx >= 0 && idx < static_cast<int>(g_state->fences.size()) &&
        !g_state->fences[static_cast<size_t>(idx)].portal_path.empty()) {
      any_portal = true;
      break;
    }
  }
  if (any_portal) {
    const MistMsgResult r = MistMessage(
        g_hwnd, L"门户文件夹",
        L"所选分区已是门户。\n\n是 = 更换门户文件夹\n否 = 取消门户（转回普通分区）\n取消 = 返回",
        MistMsgKind::YesNoCancel, MistMsgTone::Warn);
    if (!g_state || r == MistMsgResult::Cancel) {
      return;
    }
    if (r == MistMsgResult::No) {
      for (int idx : g_sel) {
        if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
          g_state->fences[static_cast<size_t>(idx)].portal_path.clear();
        }
      }
      return;
    }
  }
  BROWSEINFOW bi{};
  bi.hwndOwner = g_hwnd;
  bi.lpszTitle = L"门户文件夹";
  bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
  PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
  if (!pidl) {
    return;
  }
  wchar_t path[MAX_PATH] = {};
  if (g_state && SHGetPathFromIDListW(pidl, path)) {
    for (int idx : g_sel) {
      if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
        g_state->fences[static_cast<size_t>(idx)].portal_path = path;
      }
    }
  }
  CoTaskMemFree(pidl);
}

void MoveFenceToPage(int idx, int from, int to) {
  FencePageGeometry geo = FenceGeometryForPage(
      g_state->fences[static_cast<size_t>(idx)], from);
  auto& f = g_state->fences[static_cast<size_t>(idx)];
  f.page_geometries.erase(from);
  f.page_geometries[to] = geo;
  f.page = to;
  // Keep multi-page membership in sync (runtime TogglePageMembership model):
  // move from → to, seeding from the singleton page when pages[] was unset.
  if (f.pages.empty()) {
    f.pages = {to};
    return;
  }
  bool has_to = false;
  for (int p : f.pages) {
    if (p == to) {
      has_to = true;
      break;
    }
  }
  f.pages.erase(std::remove(f.pages.begin(), f.pages.end(), from), f.pages.end());
  if (!has_to) {
    f.pages.push_back(to);
  }
}

void EditOrganizeKindsMenu(HWND hwnd) {
  if (!g_state || g_sel.empty()) {
    return;
  }
  // Seed from first selection.
  bool has_icon = false;
  bool has_file = false;
  for (int idx : g_sel) {
    if (idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
      continue;
    }
    const auto& kinds =
        g_state->fences[static_cast<size_t>(idx)].organize_kinds;
    for (const auto& k : kinds) {
      if (k == "icon") {
        has_icon = true;
      }
      if (k == "file") {
        has_file = true;
      }
    }
    break;
  }
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (has_icon ? MF_CHECKED : 0), 1, L"图标（.lnk/.exe）");
  AppendMenuW(m, MF_STRING | (has_file ? MF_CHECKED : 0), 2, L"文档（其他文件）");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 3, L"两者皆可");
  AppendMenuW(m, MF_STRING, 4, L"清除（沿用扩展名规则）");
  POINT pt{};
  GetCursorPos(&pt);
  SetForegroundWindow(hwnd);
  const int cmd =
      TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x,
                     pt.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  if (cmd < 1) {
    return;
  }
  std::vector<std::string> kinds;
  if (cmd == 1) {
    kinds = {"icon"};
  } else if (cmd == 2) {
    kinds = {"file"};
  } else if (cmd == 3) {
    kinds = {"icon", "file"};
  }  // cmd == 4 → empty
  for (int idx : g_sel) {
    if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
      g_state->fences[static_cast<size_t>(idx)].organize_kinds = kinds;
    }
  }
}

void MoveToPageMenu(HWND hwnd) {
  if (!g_state || g_sel.empty()) {
    return;
  }
  HMENU m = CreatePopupMenu();
  for (size_t i = 0; i < g_state->page_names.size(); ++i) {
    AppendMenuW(m, MF_STRING, static_cast<UINT_PTR>(i + 1),
                g_state->page_names[i].c_str());
  }
  POINT pt{};
  GetCursorPos(&pt);
  SetForegroundWindow(hwnd);
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                 pt.x, pt.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  if (cmd < 1) {
    return;
  }
  const int target = cmd - 1;
  if (target == g_edit_page) {
    return;
  }
  for (int idx : g_sel) {
    if (idx >= 0 && idx < static_cast<int>(g_state->fences.size())) {
      MoveFenceToPage(idx, g_edit_page, target);
    }
  }
  g_sel.clear();
  g_drag = -1;
  g_resize = -1;
}

void AddPage() {
  if (!g_state) {
    return;
  }
  if (g_state->page_names.size() >= static_cast<size_t>(kMaxPages)) {
    ShowToast(L"最多 12 页。");
    return;
  }
  g_state->page_names.push_back(
      NextPageName(g_state->page_names.size() + 1));
  if (g_state->page_locked.size() + 1 < g_state->page_names.size()) {
    g_state->page_locked.resize(g_state->page_names.size() - 1, false);
  }
  g_state->page_locked.push_back(false);
  SwitchPage(static_cast<int>(g_state->page_names.size()) - 1);
}

void RenamePage(int page) {
  if (!g_state || page <= 1 ||
      page >= static_cast<int>(g_state->page_names.size())) {
    return;
  }
  const std::wstring cur_name = g_state->page_names[static_cast<size_t>(page)];
  const std::wstring name =
      PromptText(g_hwnd, Tr("rename_page").c_str(), L"页面名称", cur_name);
  if (!name.empty() && g_state && page >= 0 &&
      page < static_cast<int>(g_state->page_names.size())) {
    g_state->page_names[static_cast<size_t>(page)] = name;
  }
}

void DeletePage(int page) {
  if (!g_state || page <= 1 ||
      page >= static_cast<int>(g_state->page_names.size())) {
    if (g_state && page <= 1) {
      ShowToast(Tr("layout_no_system"));
    }
    return;
  }
  // A locked page must not be deletable — the lock would mean nothing otherwise.
  // App::DeletePageAt guards this; the editor's own delete path used to skip it
  // and silently removed locked pages (lock flags were then helpfully reindexed,
  // which hid the fact that a protected page had just been destroyed).
  if (page >= 0 && page < static_cast<int>(g_state->page_locked.size()) &&
      g_state->page_locked[static_cast<size_t>(page)]) {
    ShowToast(Tr("layout_page_locked"));
    return;
  }
  // Reindex per-page geometry after removing the page; fences only on `page`
  // move to page 0.
  for (auto& f : g_state->fences) {
    std::map<int, FencePageGeometry> remap;
    for (const auto& kv : f.page_geometries) {
      if (kv.first == page) {
        if (f.page_geometries.size() == 1) {
          remap[0] = kv.second;
        }
      } else if (kv.first > page) {
        remap[kv.first - 1] = kv.second;
      } else {
        remap[kv.first] = kv.second;
      }
    }
    f.page_geometries = std::move(remap);
    if (f.page == page) {
      f.page = 0;
    } else if (f.page > page) {
      f.page -= 1;
    }
    if (!f.pages.empty()) {
      std::vector<int> remapped;
      for (int p : f.pages) {
        if (p == page) continue;
        const int np = (p > page) ? (p - 1) : p;
        if (std::find(remapped.begin(), remapped.end(), np) == remapped.end()) {
          remapped.push_back(np);
        }
      }
      if (remapped.empty()) {
        remapped.push_back(0);
      }
      f.pages = std::move(remapped);
    }
  }
  g_state->page_names.erase(g_state->page_names.begin() + page);
  // Page indices shift after deletion — page_locked must be reindexed too,
  // otherwise a lock from the deleted page sticks to an unrelated page.
  if (page < static_cast<int>(g_state->page_locked.size())) {
    g_state->page_locked.erase(g_state->page_locked.begin() + page);
  }
  if (g_state->page_locked.size() < g_state->page_names.size()) {
    g_state->page_locked.resize(g_state->page_names.size(), false);
  }
  if (g_state->current_page == page) {
    g_state->current_page = 0;
  } else if (g_state->current_page > page) {
    g_state->current_page -= 1;
  }
  g_edit_page = (std::min)(g_edit_page,
                           static_cast<int>(g_state->page_names.size()) - 1);
  g_sel.clear();
  g_drag = -1;
  g_resize = -1;
}

void PageTabContextMenu(HWND hwnd, int page) {
  if (!g_state) {
    return;
  }
  const bool locked = (page == 0 || page == 1);
  enum { CmdNew = 1, CmdRename, CmdDelete };
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, CmdNew, L"在此新建分区");
  AppendMenuW(m, MF_STRING | (locked ? MF_GRAYED : 0), CmdRename, L"重命名页面");
  AppendMenuW(m, MF_STRING | (locked ? MF_GRAYED : 0), CmdDelete, L"删除页面");
  POINT pt{};
  GetCursorPos(&pt);
  SetForegroundWindow(hwnd);
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                 pt.x, pt.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  if (cmd == CmdNew) {
    SwitchPage(page);
    AddFence();
  } else if (cmd == CmdRename && !locked) {
    RenamePage(page);
  } else if (cmd == CmdDelete && !locked) {
    DeletePage(page);
  }
  InvalidateRect(hwnd, nullptr, FALSE);
}

void RenameFence(int idx) {
  if (!g_state || idx < 0 || idx >= static_cast<int>(g_state->fences.size())) {
    return;
  }
  const std::wstring cur_title = g_state->fences[static_cast<size_t>(idx)].title;
  const std::wstring name =
      PromptText(g_hwnd, Tr("rename_fence").c_str(),
                 Tr("rename_fence_label").c_str(), cur_title);
  if (!name.empty() && g_state && idx >= 0 &&
      idx < static_cast<int>(g_state->fences.size())) {
    g_state->fences[static_cast<size_t>(idx)].title = name;
  }
}

// ---------------------------------------------------------------------------
// Painting.
// ---------------------------------------------------------------------------
// 按钮状态层级：Active（开关开 / 当前项）accent 实底 + on-accent 字；
// Resting plate 合成底 + ink 字 + plate_edge 边，静止绝不冒充选中；
// Mixed（部分隐藏）resting 底 + accent 边；Disabled plate 弱化 + muted
// 字。hover 只抬升 resting/mixed 的 plate 与边、微调 active 底，
// disabled 无 hover。全部颜色由六主题派生色板给出。
enum BtnState { BtnResting, BtnActive, BtnMixed, BtnDisabled };

void DrawMistBtn(HWND hwnd, HDC hdc, const RECT& rc, const wchar_t* text,
                 BtnState state, bool hover,
                 const theme_surface::Palette& pal, int radius96 = -1) {
  const bool active = state == BtnActive;
  const bool disabled = state == BtnDisabled;
  COLORREF fill;
  COLORREF border;
  COLORREF fg;
  if (active) {
    fill = theme_surface::ButtonFill(pal.accent);
    if (hover) {
      // 向 ink 微调：浅主题压暗（白字更稳）、深主题提亮（深墨更稳）。
      fill = theme_surface::Blend(fill, pal.ink, 0.14f);
    }
    border = fill;
    fg = pal.on_accent;
  } else {
    const int plate_alpha =
        disabled ? (std::max)(theme_surface::AlphaOf(pal.plate), 36)
                 : (std::max)(theme_surface::AlphaOf(pal.plate), 70) +
                       (hover ? 42 : 0);
    fill = theme_surface::CompositeOver(theme_surface::RgbOf(pal.plate),
                                        plate_alpha, pal.bg_mid);
    border = theme_surface::CompositeOver(
        theme_surface::RgbOf(pal.plate_edge),
        theme_surface::AlphaOf(pal.plate_edge), pal.bg_mid);
    if (state == BtnMixed) {
      border = theme_surface::Blend(border, pal.accent, 0.75f);
    } else if (hover && !disabled) {
      border = theme_surface::Blend(border, pal.accent, 0.55f);
    }
    fg = disabled ? pal.muted : pal.ink;
  }
  const int radius = (std::min)(
      Sx(hwnd, radius96 >= 0 ? radius96 : pal.plate_radius),
      static_cast<int>(rc.bottom - rc.top) / 2);
  HBRUSH br = CreateSolidBrush(fill);
  HPEN pen = CreatePen(PS_SOLID, (std::max)(1, Sx(hwnd, 1)), border);
  HGDIOBJ oldb = SelectObject(hdc, br);
  HGDIOBJ oldp = SelectObject(hdc, pen);
  RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius * 2,
            radius * 2);
  SelectObject(hdc, oldb);
  SelectObject(hdc, oldp);
  DeleteObject(br);
  DeleteObject(pen);
  SetBkMode(hdc, TRANSPARENT);
  SetTextColor(hdc, fg);
  HGDIOBJ old_font = nullptr;
  if (active && g_font_bold) {
    old_font = SelectObject(hdc, g_font_bold);
  }
  RECT tr = rc;
  DrawTextW(hdc, text, -1, &tr,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
  if (old_font) {
    SelectObject(hdc, old_font);
  }
}

bool IsHover(int kind, int idx) {
  return g_hover_kind == kind && g_hover_idx == idx;
}

void PaintEditor(HWND hwnd, HDC hdc) {
  RECT rc{};
  GetClientRect(hwnd, &rc);
  // 工具栏底 = 当前预设 bg_mid、字 ink；画布底由 bg_mid→bg_bottom
  // 派生，分区预览在其上按自身预设 alpha 合成，所见即所得。
  const theme_surface::Palette pal = EditorPalette();
  EnsureFonts(hwnd);
  HGDIOBJ old_font = g_font ? SelectObject(hdc, g_font) : nullptr;
  HBRUSH bg = CreateSolidBrush(pal.bg_mid);
  FillRect(hdc, &rc, bg);
  DeleteObject(bg);
  SetBkMode(hdc, TRANSPARENT);
  SetTextColor(hdc, pal.muted);
  RECT title{Sx(hwnd, 12), Sx(hwnd, 6), rc.right - Sx(hwnd, 12),
             Sx(hwnd, 26)};
  DrawTextW(hdc, L"拖动移动 · 右下角缩放 · 双击改名 · Ctrl点选多选 · 页签右键分页管理",
            -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

  LayoutChrome(hwnd);
  const bool has_sel = HasSelection();

  // Page tabs: current = accent 实底，resting = plate，hover 抬升。
  for (size_t i = 0; i < g_page_tabs.size(); ++i) {
    const bool cur = static_cast<int>(i) == g_edit_page;
    DrawMistBtn(hwnd, hdc, g_page_tabs[i], g_state->page_names[i].c_str(),
                cur ? BtnActive : BtnResting,
                IsHover(HoverPageTab, static_cast<int>(i)), pal,
                pal.tab_radius);
  }
  DrawMistBtn(hwnd, hdc, g_new_page_tab, L"+", BtnResting,
              g_hover_kind == HoverNewPage, pal, pal.tab_radius);

  // Canvas background (rounded, theme-derived desk colour).
  const RECT canvas = CanvasRect(hwnd);
  const COLORREF desk_c =
      theme_surface::Blend(pal.bg_mid, pal.bg_bottom, 0.55f);
  const int canvas_radius = Sx(hwnd, 10);
  {
    HBRUSH desk = CreateSolidBrush(desk_c);
    HPEN border = CreatePen(
        PS_SOLID, (std::max)(1, Sx(hwnd, 1)),
        theme_surface::CompositeOver(
            theme_surface::RgbOf(pal.plate_edge),
            (std::max)(theme_surface::AlphaOf(pal.plate_edge), 90), desk_c));
    HGDIOBJ oldb = SelectObject(hdc, desk);
    HGDIOBJ oldp = SelectObject(hdc, border);
    RoundRect(hdc, canvas.left, canvas.top, canvas.right, canvas.bottom,
              canvas_radius * 2, canvas_radius * 2);
    SelectObject(hdc, oldb);
    SelectObject(hdc, oldp);
    DeleteObject(desk);
    DeleteObject(border);
  }
  // Clip grid + fence previews to the rounded canvas so nothing leaks
  // past the corners.
  HRGN canvas_clip = CreateRoundRectRgn(
      canvas.left, canvas.top, canvas.right + 1, canvas.bottom + 1,
      canvas_radius * 2, canvas_radius * 2);
  SelectClipRgn(hdc, canvas_clip);

  // Grid lines.
  if (g_grid_on && g_state) {
    const RECT work = VirtualScreenRect();
    const int vw = (std::max)(1, static_cast<int>(work.right - work.left));
    const int cw = (std::max)(1, static_cast<int>(canvas.right - canvas.left));
    HPEN gp = CreatePen(PS_DOT, 1,
                        theme_surface::Blend(desk_c, pal.ink, 0.16f));
    HGDIOBJ oldg = SelectObject(hdc, gp);
    for (int vx = work.left; vx <= work.right; vx += kGridPx) {
      const int x = canvas.left + (vx - work.left) * cw / vw;
      MoveToEx(hdc, x, canvas.top, nullptr);
      LineTo(hdc, x, canvas.bottom);
    }
    const int vh = (std::max)(1, static_cast<int>(work.bottom - work.top));
    const int ch = (std::max)(1, static_cast<int>(canvas.bottom - canvas.top));
    for (int vy = work.top; vy <= work.bottom; vy += kGridPx) {
      const int y = canvas.top + (vy - work.top) * ch / vh;
      MoveToEx(hdc, canvas.left, y, nullptr);
      LineTo(hdc, canvas.right, y);
    }
    SelectObject(hdc, oldg);
    DeleteObject(gp);
  }

  // Fences on the current page: 预览即主题渲染——每分区按自身预设
  // 三停靠渐变以面板 alpha 合成到画布底上（琉璃极透、曜石近实一眼
  // 可辨），圆角 radius、边 edge_color、标题 title 墨 + accent 圆徽记。
  // 渐变带先裁到分区圆角内，方角不再漏边；隐藏分区整体降 alpha
  // 融入画布。选中框/手柄/hover 框用当前主题 accent。
  if (g_state) {
    for (int idx : PageFenceIndices()) {
      const auto& f = g_state->fences[static_cast<size_t>(idx)];
      FencePageGeometry geo = GeomOf(idx);
      RECT r{};
      RectToCanvas(hwnd, geo.x, geo.y, geo.w, geo.h, &r);
      const FenceStylePreset* fp = FenceStyleById(f.style_id);
      const FenceStylePreset& fst = fp ? *fp : DefaultFenceStyle();
      const theme_surface::Palette fpal = theme_surface::Derive(fst);
      const int fw_px = (std::max)(1, static_cast<int>(r.right - r.left));
      const int fh_px = (std::max)(1, static_cast<int>(r.bottom - r.top));
      const int rr =
          (std::min)(Sx(hwnd, fst.radius), (std::min)(fw_px, fh_px) / 2);
      const int mid_y = r.top + fh_px * fst.mid_pos / 100;
      // Hidden fences fade toward the canvas (real state, not a label
      // alone); shown fences keep full preset alpha.
      const float alpha_scale = geo.visible ? 1.0f : 0.38f;
      HRGN fence_clip = CreateRoundRectRgn(r.left, r.top, r.right + 1,
                                           r.bottom + 1, rr * 2, rr * 2);
      // Intersect with the canvas clip, restore it afterwards.
      HRGN combined = CreateRectRgn(0, 0, 0, 0);
      CombineRgn(combined, canvas_clip, fence_clip, RGN_AND);
      SelectClipRgn(hdc, combined);
      auto band = [&](int y0, int y1, COLORREF c0, int a0, COLORREF c1,
                      int a1) {
        // 8 条横带近似渐变（GDI 无三停靠 alpha 渐变，预览足够）。
        const int steps = 8;
        for (int i = 0; i < steps; ++i) {
          const int yy0 = y0 + (y1 - y0) * i / steps;
          const int yy1 = y0 + (y1 - y0) * (i + 1) / steps;
          if (yy1 <= yy0) continue;
          const float t = (i + 0.5f) / steps;
          const COLORREF c = theme_surface::CompositeOver(
              theme_surface::Blend(c0, c1, t),
              static_cast<int>((a0 + (a1 - a0) * t) * alpha_scale + 0.5f),
              desk_c);
          RECT br2{r.left, yy0, r.right, yy1};
          HBRUSH br = CreateSolidBrush(c);
          FillRect(hdc, &br2, br);
          DeleteObject(br);
        }
      };
      band(r.top, mid_y, fst.bg_top, fst.alpha_top, fst.bg_mid,
           fst.alpha_mid);
      band(mid_y, r.bottom, fst.bg_mid, fst.alpha_mid, fst.background,
           fst.alpha_bottom);
      SelectClipRgn(hdc, canvas_clip);
      DeleteObject(combined);
      DeleteObject(fence_clip);
      {
        HPEN pen = CreatePen(
            PS_SOLID, (std::max)(1, Sx(hwnd, 1)),
            theme_surface::CompositeOver(
                theme_surface::RgbOf(fpal.edge),
                static_cast<int>(
                    (std::max)(theme_surface::AlphaOf(fpal.edge), 90) *
                    alpha_scale),
                desk_c));
        HGDIOBJ old = SelectObject(hdc, pen);
        SelectObject(hdc, GetStockObject(NULL_BRUSH));
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, rr * 2, rr * 2);
        SelectObject(hdc, old);
        DeleteObject(pen);
      }
      if (IsSelected(idx)) {
        HPEN pen = CreatePen(PS_SOLID, (std::max)(2, Sx(hwnd, 2)), pal.accent);
        HGDIOBJ old = SelectObject(hdc, pen);
        SelectObject(hdc, GetStockObject(NULL_BRUSH));
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, rr * 2, rr * 2);
        SelectObject(hdc, old);
        DeleteObject(pen);
        const int handle = Sx(hwnd, kHandle);
        RECT hnd{r.right - handle, r.bottom - handle, r.right, r.bottom};
        HBRUSH hb = CreateSolidBrush(pal.accent);
        HPEN hp = CreatePen(PS_SOLID, 1, pal.accent);
        HGDIOBJ oldb = SelectObject(hdc, hb);
        HGDIOBJ oldp = SelectObject(hdc, hp);
        Ellipse(hdc, hnd.left, hnd.top, hnd.right, hnd.bottom);
        SelectObject(hdc, oldb);
        SelectObject(hdc, oldp);
        DeleteObject(hb);
        DeleteObject(hp);
      } else if (IsHover(HoverFence, idx) && g_drag < 0 && g_resize < 0) {
        HPEN pen = CreatePen(
            PS_SOLID, (std::max)(1, Sx(hwnd, 1)),
            theme_surface::Blend(desk_c, pal.accent, 0.65f));
        HGDIOBJ old = SelectObject(hdc, pen);
        SelectObject(hdc, GetStockObject(NULL_BRUSH));
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, rr * 2, rr * 2);
        SelectObject(hdc, old);
        DeleteObject(pen);
      }
      std::wstring label = f.title;
      if (!geo.visible) {
        label += L" (隐藏)";
      }
      // 标题圆徽记点（accent）+ title 墨，与分区标题同语言。
      {
        const int dot = Sx(hwnd, 6);
        const int inset = Sx(hwnd, 6);
        HBRUSH dot_br = CreateSolidBrush(
            geo.visible ? fst.accent
                        : theme_surface::Blend(fst.accent, desk_c, 0.55f));
        HPEN dot_pen = CreatePen(PS_SOLID, 1,
                                 geo.visible ? fst.accent
                                             : theme_surface::Blend(
                                                   fst.accent, desk_c, 0.55f));
        HGDIOBJ oldb = SelectObject(hdc, dot_br);
        HGDIOBJ oldp = SelectObject(hdc, dot_pen);
        Ellipse(hdc, r.left + inset, r.top + inset, r.left + inset + dot,
                r.top + inset + dot);
        SelectObject(hdc, oldb);
        SelectObject(hdc, oldp);
        DeleteObject(dot_br);
        DeleteObject(dot_pen);
      }
      SetTextColor(hdc, geo.visible
                            ? fst.title
                            : theme_surface::Blend(fst.title, desk_c, 0.4f));
      DrawTextW(hdc, label.c_str(), -1, &r,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
  }
  SelectClipRgn(hdc, nullptr);
  DeleteObject(canvas_clip);

  // Style chips: each chip is a swatch of its own preset. The style the
  // whole selection currently uses is marked ✓ + accent 实底；resting
  // chips keep their preset edge (never accent, so none looks current);
  // with no selection chips are disabled-muted (clicking does nothing).
  const auto styles = AllFenceStyles();
  const std::string current_style = UniformSelectedStyleId();
  for (size_t i = 0; i < g_style_chips.size() && i < styles.size(); ++i) {
    const RECT& r = g_style_chips[i];
    const auto* st = styles[i];
    const theme_surface::Palette spal = theme_surface::Derive(*st);
    const bool current = has_sel && !current_style.empty() &&
                         current_style == st->id;
    const bool hover = IsHover(HoverChip, static_cast<int>(i));
    COLORREF fill;
    COLORREF border;
    COLORREF fg;
    if (current) {
      fill = theme_surface::ButtonFill(st->accent);
      if (hover) {
        fill = theme_surface::Blend(fill, spal.ink, 0.14f);
      }
      border = fill;
      fg = spal.on_accent;
    } else if (!has_sel) {
      fill = theme_surface::Blend(st->bg_mid, pal.bg_mid, 0.45f);
      border = theme_surface::CompositeOver(
          theme_surface::RgbOf(spal.plate_edge),
          theme_surface::AlphaOf(spal.plate_edge), pal.bg_mid);
      fg = theme_surface::Blend(st->title, pal.bg_mid, 0.35f);
    } else {
      fill = hover ? theme_surface::Blend(st->bg_mid, st->accent, 0.16f)
                   : st->bg_mid;
      border = hover ? st->accent
                     : theme_surface::CompositeOver(
                           theme_surface::RgbOf(spal.plate_edge),
                           (std::max)(theme_surface::AlphaOf(spal.plate_edge),
                                      90),
                           pal.bg_mid);
      fg = st->title;
    }
    const int radius =
        (std::min)(Sx(hwnd, pal.plate_radius),
                   static_cast<int>(r.bottom - r.top) / 2);
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, (std::max)(1, Sx(hwnd, 1)), border);
    HGDIOBJ oldb = SelectObject(hdc, br);
    HGDIOBJ oldp = SelectObject(hdc, pen);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius * 2, radius * 2);
    SelectObject(hdc, oldb);
    SelectObject(hdc, oldp);
    DeleteObject(br);
    DeleteObject(pen);
    SetTextColor(hdc, fg);
    HGDIOBJ old_chip_font = nullptr;
    if (current && g_font_bold) {
      old_chip_font = SelectObject(hdc, g_font_bold);
    }
    const std::wstring label =
        (current ? std::wstring(L"✓ ") : std::wstring()) + st->name;
    RECT tr = r;
    DrawTextW(hdc, label.c_str(), -1, &tr,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (old_chip_font) {
      SelectObject(hdc, old_chip_font);
    }
  }

  // Toggle buttons. 显示/隐藏 is a true switch: it shows the selection's
  // actual visibility （显示中 = on, 已隐藏 = off, 部分隐藏 = mixed,
  // no selection = disabled), never merely "something is selected".
  const VisState vis = SelectionVisibility();
  const wchar_t* vis_label = vis == VisAllShown    ? L"显示中"
                             : vis == VisAllHidden ? L"已隐藏"
                             : vis == VisMixed     ? L"部分隐藏"
                                                   : L"显示/隐藏";
  const BtnState vis_state = vis == VisAllShown    ? BtnActive
                             : vis == VisAllHidden ? BtnResting
                             : vis == VisMixed     ? BtnMixed
                                                   : BtnDisabled;
  DrawMistBtn(hwnd, hdc, g_toggle_btns[0], vis_label, vis_state,
              IsHover(HoverToggle, 0), pal);
  DrawMistBtn(hwnd, hdc, g_toggle_btns[1], L"网格",
              g_grid_on ? BtnActive : BtnResting, IsHover(HoverToggle, 1),
              pal);
  DrawMistBtn(hwnd, hdc, g_toggle_btns[2], L"吸附",
              g_snap_on ? BtnActive : BtnResting, IsHover(HoverToggle, 2),
              pal);

  // Footer buttons. Selection-scoped actions are disabled-muted with
  // no selection instead of looking clickable and doing nothing.
  const BtnState sel_state = has_sel ? BtnResting : BtnDisabled;
  DrawMistBtn(hwnd, hdc, g_footer_btns[0], Tr("layout_apply").c_str(),
              BtnActive, IsHover(HoverFooter, 0), pal);
  DrawMistBtn(hwnd, hdc, g_footer_btns[1], Tr("cancel").c_str(), BtnResting,
              IsHover(HoverFooter, 1), pal);
  DrawMistBtn(hwnd, hdc, g_footer_btns[2], Tr("layout_add").c_str(),
              BtnResting, IsHover(HoverFooter, 2), pal);
  DrawMistBtn(hwnd, hdc, g_footer_btns[3], Tr("layout_delete").c_str(),
              sel_state, IsHover(HoverFooter, 3), pal);
  DrawMistBtn(hwnd, hdc, g_footer_btns[4], L"门户…", sel_state,
              IsHover(HoverFooter, 4), pal);
  DrawMistBtn(hwnd, hdc, g_footer_btns[5], L"移到页…", sel_state,
              IsHover(HoverFooter, 5), pal);
  DrawMistBtn(hwnd, hdc, g_footer_btns[6], L"整理规则…", sel_state,
              IsHover(HoverFooter, 6), pal);

  if (old_font) {
    SelectObject(hdc, old_font);
  }
}

// Hover tracking: same priority as click hit-testing (tabs > toggles >
// chips > footer > canvas fence), repainting only when the target changes.
void UpdateHover(HWND hwnd, POINT pt) {
  int kind = HoverNone;
  int idx = -1;
  const int tab = HitPageTab(pt);
  const int tg = HitToggle(pt);
  const int chip = HitStyleChip(pt);
  const int btn = HitFooter(pt);
  if (tab == -2) {
    kind = HoverNewPage;
  } else if (tab >= 0) {
    kind = HoverPageTab;
    idx = tab;
  } else if (tg >= 0) {
    kind = HoverToggle;
    idx = tg;
  } else if (chip >= 0) {
    kind = HoverChip;
    idx = chip;
  } else if (btn >= 1) {
    kind = HoverFooter;
    idx = btn - 1;
  } else if (g_state) {
    const int hit = HitFence(hwnd, pt.x, pt.y, nullptr);
    if (hit >= 0) {
      kind = HoverFence;
      idx = hit;
    }
  }
  if (kind != g_hover_kind || idx != g_hover_idx) {
    g_hover_kind = kind;
    g_hover_idx = idx;
    InvalidateRect(hwnd, nullptr, FALSE);
  }
  if (!g_tracking_leave) {
    TRACKMOUSEEVENT tme{};
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_LEAVE;
    tme.hwndTrack = hwnd;
    g_tracking_leave = TrackMouseEvent(&tme) != FALSE;
  }
}

void ClearHover(HWND hwnd) {
  if (g_hover_kind != HoverNone) {
    g_hover_kind = HoverNone;
    g_hover_idx = -1;
    InvalidateRect(hwnd, nullptr, FALSE);
  }
}

// ---------------------------------------------------------------------------
// Window proc.
// ---------------------------------------------------------------------------
LRESULT CALLBACK EditorProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      PaintEditor(hwnd, hdc);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_SETCURSOR: {
      if (LOWORD(lparam) == HTCLIENT && g_state) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        bool on_se = false;
        HitFence(hwnd, pt.x, pt.y, &on_se);
        SetCursor(LoadCursor(nullptr, on_se ? IDC_SIZENWSE : IDC_ARROW));
        return TRUE;
      }
      break;
    }
    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      // Chrome hit-testing (priority: tabs > toggles > chips > slider > footer).
      const int tab = HitPageTab(pt);
      if (tab == -2) {
        AddPage();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (tab >= 0) {
        SwitchPage(tab);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      const int tg = HitToggle(pt);
      if (tg == 0 && HasSelection()) {
        ToggleVisible();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (tg == 1) {
        g_grid_on = !g_grid_on;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (tg == 2) {
        g_snap_on = !g_snap_on;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      const int chip = HitStyleChip(pt);
      if (chip >= 0 && HasSelection()) {
        ApplyStyleToSelection(chip);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      const int btn = HitFooter(pt);
      if (btn == 1) {
        g_ok = true;
        if (HWND ow = GetWindow(hwnd, GW_OWNER); ow && IsWindow(ow)) {
          EnableWindow(ow, TRUE);
        }
        DestroyWindow(hwnd);
        return 0;
      }
      if (btn == 2) {
        g_ok = false;
        if (HWND ow = GetWindow(hwnd, GW_OWNER); ow && IsWindow(ow)) {
          EnableWindow(ow, TRUE);
        }
        DestroyWindow(hwnd);
        return 0;
      }
      if (btn == 3) {
        AddFence();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (btn == 4) {
        DeleteSelected();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (btn == 5) {
        BrowsePortal();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (btn == 6) {
        MoveToPageMenu(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (btn == 7) {
        EditOrganizeKindsMenu(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      // Canvas fence selection / drag.
      bool on_se = false;
      const int hit = HitFence(hwnd, pt.x, pt.y, &on_se);
      if (hit >= 0 && g_state) {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (ctrl) {
          auto it = std::find(g_sel.begin(), g_sel.end(), hit);
          if (it != g_sel.end()) {
            g_sel.erase(it);
          } else {
            g_sel.push_back(hit);
          }
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (!IsSelected(hit)) {
          g_sel = {hit};
        }
        g_grab = pt;
        if (on_se) {
          g_resize = hit;
          g_drag = -1;
          FencePageGeometry geo = GeomOf(hit);
          g_start_size = {geo.w, geo.h};
        } else {
          g_drag = hit;
          g_resize = -1;
          g_drag_origins.clear();
          for (int s : g_sel) {
            FencePageGeometry geo = GeomOf(s);
            g_drag_origins.push_back({s, {geo.x, geo.y}});
          }
        }
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      // Click on empty canvas clears selection.
      g_sel.clear();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if ((wparam & MK_LBUTTON) && g_state) {
        const RECT canvas = CanvasRect(hwnd);
        const RECT work = VirtualScreenRect();
        const int cw =
            (std::max)(1, static_cast<int>(canvas.right - canvas.left));
        const int ch =
            (std::max)(1, static_cast<int>(canvas.bottom - canvas.top));
        const int vw = (std::max)(1, static_cast<int>(work.right - work.left));
        const int vh = (std::max)(1, static_cast<int>(work.bottom - work.top));
        const int dx = GET_X_LPARAM(lparam) - g_grab.x;
        const int dy = GET_Y_LPARAM(lparam) - g_grab.y;
        if (g_resize >= 0) {
          const int w =
              (std::max)(kMinW, static_cast<int>(g_start_size.cx) + dx * vw / cw);
          const int h =
              (std::max)(kMinH, static_cast<int>(g_start_size.cy) + dy * vh / ch);
          FencePageGeometry geo = GeomOf(g_resize);
          geo.w = g_grid_on ? SnapGrid(w, 0) : w;
          geo.h = g_grid_on ? SnapGrid(h, 0) : h;
          if (geo.w < kMinW) {
            geo.w = kMinW;
          }
          if (geo.h < kMinH) {
            geo.h = kMinH;
          }
          SetGeom(g_resize, geo);
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (g_drag >= 0) {
          const int vdx = dx * vw / cw;
          const int vdy = dy * vh / ch;
          for (const auto& o : g_drag_origins) {
            SetFencePos(o.first, SnapGrid(o.second.x + vdx, work.left),
                        SnapGrid(o.second.y + vdy, work.top));
          }
          // 仅单选拖拽时启用边缘吸附，避免多选拖拽时首项把同组选中项当作障碍物导致错位。
          if (g_drag_origins.size() == 1) {
            ApplyEdgeSnap(g_drag_origins.front().first);
          }
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      } else {
        UpdateHover(hwnd, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
      }
      return 0;
    }
    case WM_MOUSELEAVE: {
      g_tracking_leave = false;
      ClearHover(hwnd);
      return 0;
    }
    case WM_ERASEBKGND:
      // PaintEditor fills the whole client with the derived bg_mid.
      return TRUE;
    case WM_DPICHANGED: {
      // Adopt the suggested rect; chrome metrics/fonts re-derive from
      // GetDpiForWindow on the next paint, hit rects with them.
      const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
      if (suggested) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_LBUTTONUP: {
      g_drag = -1;
      g_resize = -1;
      g_drag_origins.clear();
      ReleaseCapture();
      return 0;
    }
    case WM_CAPTURECHANGED: {
      g_drag = -1;
      g_resize = -1;
      g_drag_origins.clear();
      return 0;
    }
    case WM_LBUTTONDBLCLK: {
      const int hit =
          HitFence(hwnd, GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam), nullptr);
      if (hit >= 0 && g_state) {
        RenameFence(hit);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_RBUTTONUP: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const int tab = HitPageTab(pt);
      if (tab >= 0) {
        PageTabContextMenu(hwnd, tab);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      const int hit = HitFence(hwnd, pt.x, pt.y, nullptr);
      if (hit >= 0) {
        if (!IsSelected(hit)) {
          g_sel = {hit};
        }
        CycleSelectedStyle();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_CLOSE:
      if (HWND ow = GetWindow(hwnd, GW_OWNER); ow && IsWindow(ow)) {
        EnableWindow(ow, TRUE);
      }
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      g_hwnd = nullptr;
      g_hover_kind = HoverNone;
      g_hover_idx = -1;
      g_tracking_leave = false;
      ReleaseFonts();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

void RefreshLayoutEditorTheme() {
  if (g_hwnd && IsWindow(g_hwnd)) {
    InvalidateRect(g_hwnd, nullptr, TRUE);
  }
}

bool ShowLayoutEditor(HWND owner, AppState* state) {
  if (g_hwnd && IsWindow(g_hwnd)) {
    SetForegroundWindow(g_hwnd);
    return false;
  }
  g_state = state;
  g_ok = false;
  g_drag = -1;
  g_resize = -1;
  g_grid_on = false;
  g_snap_on = true;
  g_hover_kind = HoverNone;
  g_hover_idx = -1;
  g_tracking_leave = false;
  g_sel.clear();
  g_edit_page = g_state ? g_state->current_page : 0;
  if (g_state && !g_state->page_names.empty()) {
    g_edit_page = (std::min)(g_edit_page,
                             static_cast<int>(g_state->page_names.size()) - 1);
  }
  static bool s_registered = false;
  HINSTANCE hinst = GetModuleHandleW(nullptr);
  if (!s_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = EditorProc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // No class brush: PaintEditor fills the client with the current
    // theme's derived bg_mid (a fixed brush would flash the wrong
    // colour under five of the six themes).
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    s_registered = true;
  }
  // Design size 920x620 at 96 DPI, scaled for the target monitor and
  // clamped to its work area; chrome metrics scale with the same DPI.
  int win_w = 920;
  int win_h = 620;
  POINT anchor{80, 80};
  if (owner && IsWindow(owner)) {
    RECT ow{};
    GetWindowRect(owner, &ow);
    anchor = {(ow.left + ow.right) / 2, (ow.top + ow.bottom) / 2};
  }
  ScaleDialogSizeForPoint(anchor, &win_w, &win_h);
  g_hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kClass,
                           Tr("layout_editor").c_str(),
                           WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, 80, 80,
                           win_w, win_h, owner, nullptr, hinst, nullptr);
  if (!g_hwnd) {
    return false;
  }
  LayoutChrome(g_hwnd);
  ShowWindow(g_hwnd, SW_SHOW);
  if (owner && IsWindow(owner)) {
    EnableWindow(owner, FALSE);
  }
  MSG msg{};
  while (IsWindow(g_hwnd)) {
    const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
    if (got == 0) {
      PostQuitMessage(static_cast<int>(msg.wParam));
      break;
    }
    if (got < 0) {
      break;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (owner && IsWindow(owner)) {
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
  }
  if (g_hwnd && IsWindow(g_hwnd)) {
    DestroyWindow(g_hwnd);
    g_hwnd = nullptr;
  }
  g_state = nullptr;
  return g_ok;
}
