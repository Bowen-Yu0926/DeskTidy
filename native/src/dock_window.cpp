#include "dock_window.h"

#include "desktop_shell.h"
#include "display_geom.h"
#include "i18n.h"
#include "icon_actions.h"
#include "paths_util.h"
#include "shell_context_menu.h"
#include "toast.h"
#include "fence_style.h"
#include "theme_surface.h"

#include <CommCtrl.h>
#include <Shellapi.h>
#include <ShlObj.h>
#include <imm.h>
#include <windowsx.h>

#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstdint>   // uint32_t (MSVC pulled it in transitively; be explicit)
#include <cstring>
#include <string>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "imm32.lib")

namespace {
constexpr wchar_t kClassName[] = L"DeskTidyNativeDock";
// Match Python DockWidget design sheet @ 96 DPI.
constexpr int kBtn0 = 44;
constexpr int kIcon0 = 32;
constexpr int kGap0 = 8;
constexpr int kMarginX0 = 10;
constexpr int kMarginY0 = 6;
constexpr int kClear0 = 48;
constexpr int kRadius0 = 16;
bool g_registered = false;

void AddRoundRect(Gdiplus::GraphicsPath* path, int w, int h, int radius) {
  const int rw = (std::max)(1, w - 1);
  const int rh = (std::max)(1, h - 1);
  const int rr = (std::max)(1, (std::min)(radius * 2, (std::min)(rw, rh)));
  path->AddArc(0, 0, rr, rr, 180, 90);
  path->AddArc(rw - rr, 0, rr, rr, 270, 90);
  path->AddArc(rw - rr, rh - rr, rr, rr, 0, 90);
  path->AddArc(0, rh - rr, rr, rr, 90, 90);
  path->CloseFigure();
}

// Straight-alpha -> premultiplied fix-up for ULW, only where a channel
// exceeds alpha (GDI+ output is already premultiplied; re-multiplying
// it would double-darken). Runs once per cached background, not per
// hover-animation frame.
void PremultiplySurface(void* bits, int w, int h) {
  if (!bits || w <= 0 || h <= 0) {
    return;
  }
  auto* px = static_cast<uint32_t*>(bits);
  const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
  for (size_t i = 0; i < total; ++i) {
    const uint32_t c = px[i];
    const uint32_t a = (c >> 24) & 0xFFu;
    if (a == 0) {
      px[i] = 0;
    } else if (a < 255) {
      uint32_t r = (c >> 16) & 0xFFu;
      uint32_t g_ch = (c >> 8) & 0xFFu;
      uint32_t b = c & 0xFFu;
      if (r > a || g_ch > a || b > a) {
        r = (r * a + 127u) / 255u;
        g_ch = (g_ch * a + 127u) / 255u;
        b = (b * a + 127u) / 255u;
        px[i] = (a << 24) | (r << 16) | (g_ch << 8) | b;
      }
    }
  }
}
}  // namespace

std::vector<std::wstring> SplitDockCsv(const std::wstring& csv) {
  std::vector<std::wstring> out;
  size_t start = 0;
  while (start <= csv.size()) {
    size_t comma = csv.find(L',', start);
    if (comma == std::wstring::npos) {
      comma = csv.size();
    }
    std::wstring part = csv.substr(start, comma - start);
    // Trim whitespace (paths may contain spaces but not leading/trailing).
    size_t a = 0;
    while (a < part.size() && (part[a] == L' ' || part[a] == L'\t' ||
                               part[a] == L'\r' || part[a] == L'\n')) {
      ++a;
    }
    size_t b = part.size();
    while (b > a && (part[b - 1] == L' ' || part[b - 1] == L'\t' ||
                     part[b - 1] == L'\r' || part[b - 1] == L'\n')) {
      --b;
    }
    part = part.substr(a, b - a);
    if (!part.empty()) {
      out.push_back(part);
    }
    if (comma >= csv.size()) {
      break;
    }
    start = comma + 1;
  }
  return out;
}

bool DockWindow::Create(HINSTANCE instance) {
  if (!g_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DockWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);
    g_registered = true;
  }

  metrics_ = HostMetrics();
  POINT cursor{};
  GetCursorPos(&cursor);
  const RECT work = WorkAreaAtPoint(cursor);
  const int bar_h = metrics_.my * 2 + metrics_.btn;
  const int w = metrics_.mx * 2 + metrics_.btn;
  const int x = work.left + (work.right - work.left - w) / 2;
  // Match Python DockWidget: clearance above work-area bottom (DPI-scaled).
  const int y = work.bottom - bar_h - metrics_.clear;
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClassName, L"Dock",
      WS_POPUP, x, y, w, bar_h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  return true;
}

void DockWindow::Destroy() {
  FinishInlineRename(false);
  for (auto& s : slots_) {
    if (s.icon) {
      DestroyIcon(s.icon);
      s.icon = nullptr;
    }
  }
  slots_.clear();
  if (tip_) {
    DestroyWindow(tip_);
    tip_ = nullptr;
  }
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseLayerBuffer();
  ReleaseBgBuffer();
}

void DockWindow::EnsureTooltip() {
  if (tip_ || !hwnd_) {
    return;
  }
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES};
  InitCommonControlsEx(&icc);
  tip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                         WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
                         hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!tip_) {
    return;
  }
  SetWindowPos(tip_, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  TOOLINFOW ti{};
  ti.cbSize = sizeof(ti);
  ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
  ti.hwnd = hwnd_;
  ti.uId = 1;
  ti.lpszText = const_cast<wchar_t*>(L"");
  SendMessageW(tip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
  // Max width in physical px: scale with the dock's monitor DPI or
  // long names wrap into a narrow column at 150/200%.
  SendMessageW(tip_, TTM_SETMAXTIPWIDTH, 0,
               MulDiv(280, (std::max)(96, metrics_.dpi), 96));
}

void DockWindow::UpdateHoverTip(int index) {
  EnsureTooltip();
  if (!tip_) {
    return;
  }
  TOOLINFOW ti{};
  ti.cbSize = sizeof(ti);
  ti.hwnd = hwnd_;
  ti.uId = 1;
  if (index < 0 || index >= static_cast<int>(slots_.size())) {
    SendMessageW(tip_, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&ti));
    return;
  }
  const auto& item = slots_[static_cast<size_t>(index)].item;
  std::wstring text = item.name.empty() ? item.path : item.name;
  ti.lpszText = const_cast<wchar_t*>(text.c_str());
  SendMessageW(tip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
  POINT pt{};
  GetCursorPos(&pt);
  SendMessageW(tip_, TTM_TRACKPOSITION, 0,
               MAKELPARAM(pt.x + MulDiv(12, (std::max)(96, metrics_.dpi), 96),
                          pt.y + MulDiv(16, (std::max)(96, metrics_.dpi), 96)));
  SendMessageW(tip_, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&ti));
}

void DockWindow::Show() { SetVisible(true); }

void DockWindow::Hide() { SetVisible(false); }

void DockWindow::ApplyVisibility() {
  if (!hwnd_) {
    return;
  }
  if (!want_visible_ || slots_.empty()) {
    KillTimer(hwnd_, 9201);
    hover_index_ = -1;
    press_index_ = -1;
    for (auto& s : slots_) {
      s.anim_t = 0.f;
    }
    FinishInlineRename(false);
    UpdateHoverTip(-1);
    ShowWindow(hwnd_, SW_HIDE);
    return;
  }
  if (!IsWindowVisible(hwnd_)) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();  // no-op when already seated (avoids page flash)
  Present();
}

void DockWindow::SetVisible(bool on) {
  want_visible_ = on;
  ApplyVisibility();
}

void DockWindow::AttachToDesktopLayer() {
  if (!hwnd_) {
    return;
  }
  const bool show = want_visible_ && HasItems();
  if (!AttachOverlayToDesktop(hwnd_, show)) {
    ForceAttachOverlayToDesktop(hwnd_, show);
  }
  if (show) {
    RaiseOverlayInDesktopBand(hwnd_);
  }
}

void DockWindow::SetItems(std::vector<DesktopItem> items) {
  if (rename_edit_) {
    FinishInlineRename(false);
  }
  press_index_ = -1;
  hover_index_ = -1;
  for (auto& s : slots_) {
    if (s.icon) {
      DestroyIcon(s.icon);
    }
  }
  slots_.clear();
  slots_.reserve((std::min)(items.size(), size_t{8}));
  const int icon_sz = HostMetrics().icon;
  std::vector<std::pair<std::wstring, int>> cold;
  for (auto& item : items) {
    if (slots_.size() >= 8) {
      break;
    }
    // Match Python: skip paths that no longer exist.
    if (GetFileAttributesW(item.path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      continue;
    }
    Slot s;
    s.item = std::move(item);
    if (ItemIconCached(s.item.path, icon_sz)) {
      s.icon = LoadItemIcon(s.item.path, icon_sz);
    } else if (!s.item.path.empty()) {
      cold.emplace_back(s.item.path, icon_sz);
    }
    slots_.push_back(std::move(s));
  }
  if (!cold.empty()) {
    PreloadIconsNotifyApp(cold);
  }
  LayoutSlots();
  ApplyVisibility();
}

bool DockWindow::FillMissingIcons() {
  const int icon_sz = metrics_.icon > 0 ? metrics_.icon : HostMetrics().icon;
  bool any = false;
  for (auto& s : slots_) {
    if (s.icon || s.item.path.empty()) {
      continue;
    }
    if (!ItemIconCached(s.item.path, icon_sz)) {
      continue;
    }
    s.icon = LoadItemIcon(s.item.path, icon_sz);
    if (s.icon) {
      any = true;
    }
  }
  if (!any) {
    return false;
  }
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
  return true;
}

DockWindow::Metrics DockWindow::HostMetrics() const {
  POINT pt{};
  if (hwnd_ && IsWindow(hwnd_)) {
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    pt = {(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
  } else {
    GetCursorPos(&pt);
  }
  const int dpi = (std::max)(96, DpiAtPoint(pt));
  auto S = [dpi](int v) { return MulDiv(v, dpi, 96); };
  Metrics m;
  m.dpi = dpi;
  m.btn = S(kBtn0);
  m.icon = S(kIcon0);
  m.gap = S(kGap0);
  m.mx = S(kMarginX0);
  m.my = S(kMarginY0);
  m.clear = S(kClear0);
  m.radius = S(kRadius0);
  m.glow = S(4);
  return m;
}

RECT DockWindow::HostWorkArea() const {
  if (hwnd_ && IsWindow(hwnd_)) {
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    POINT c{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    return WorkAreaAtPoint(c);
  }
  POINT cursor{};
  GetCursorPos(&cursor);
  return WorkAreaAtPoint(cursor);
}

void DockWindow::RebuildIcons() {
  const int icon = metrics_.icon > 0 ? metrics_.icon : HostMetrics().icon;
  std::vector<std::pair<std::wstring, int>> cold;
  for (auto& s : slots_) {
    if (s.icon) {
      DestroyIcon(s.icon);
      s.icon = nullptr;
    }
    if (ItemIconCached(s.item.path, icon)) {
      s.icon = LoadItemIcon(s.item.path, icon);
    } else if (!s.item.path.empty()) {
      cold.emplace_back(s.item.path, icon);
    }
  }
  if (!cold.empty()) {
    PreloadIconsNotifyApp(cold);
  }
}

void DockWindow::RelayoutForDpi() {
  LayoutSlots();
}

void DockWindow::SetEdge(const std::wstring& edge) {
  if (edge == L"left" || edge == L"right" || edge == L"bottom") {
    edge_ = edge;
  } else {
    edge_ = L"bottom";
  }
  LayoutSlots();
}

void DockWindow::SetOpacity(float opacity) {
  if (opacity < 0.4f) {
    opacity = 0.4f;
  }
  if (opacity > 1.0f) {
    opacity = 1.0f;
  }
  fill_alpha_ = static_cast<BYTE>(opacity * 255.f + 0.5f);
  bg_valid_ = false;
  Present();
}

void DockWindow::SetFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp = preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == preset_fp_) {
    return;  // SyncPageChrome 重推同一预设不重绘
  }
  preset_fp_ = fp;
  bg_valid_ = false;
  pal_valid_ = false;
  Present();
}

void DockWindow::LayoutSlots() {
  if (!hwnd_) {
    return;
  }
  if (slots_.empty()) {
    ApplyVisibility();
    return;
  }
  const Metrics prev = metrics_;
  metrics_ = HostMetrics();
  if (prev.icon != metrics_.icon) {
    RebuildIcons();
  }
  const int n = static_cast<int>(slots_.size());
  // Prefer the monitor hosting the dock (fall back to cursor).
  const RECT work = HostWorkArea();
  const int btn = metrics_.btn;
  const int icon = metrics_.icon;
  const int gap = metrics_.gap;
  const int mx = metrics_.mx;
  const int my = metrics_.my;
  const int icon_pad = (std::max)(0, (btn - icon) / 2);
  const int edge_pad = MulDiv(12, metrics_.dpi, 96);
  int x = 0, y = 0, w = 0, h = 0;
  const int max_w = (std::max)(1, static_cast<int>(work.right - work.left));
  const int max_h = (std::max)(1, static_cast<int>(work.bottom - work.top));
  if (edge_ == L"left" || edge_ == L"right") {
    w = (std::min)(my * 2 + btn, max_w);
    h = (std::min)(mx * 2 + n * btn + (std::max)(0, n - 1) * gap, max_h);
    y = work.top + ((work.bottom - work.top) - h) / 2;
    y = (std::max)(static_cast<int>(work.top),
                   (std::min)(y, static_cast<int>(work.bottom) - h));
    x = edge_ == L"left" ? work.left + edge_pad : work.right - w - edge_pad;
    x = (std::max)(static_cast<int>(work.left),
                   (std::min)(x, static_cast<int>(work.right) - w));
    SetOverlayScreenPos(hwnd_, x, y, w, h, SWP_NOZORDER);
    int top = mx;
    for (auto& s : slots_) {
      s.bounds = {my + icon_pad, top + icon_pad, my + icon_pad + icon,
                  top + icon_pad + icon};
      top += btn + gap;
    }
  } else {
    w = (std::min)(mx * 2 + n * btn + (std::max)(0, n - 1) * gap, max_w);
    h = (std::min)(my * 2 + btn, max_h);
    x = work.left + ((work.right - work.left) - w) / 2;
    x = (std::max)(static_cast<int>(work.left),
                   (std::min)(x, static_cast<int>(work.right) - w));
    y = work.bottom - h - metrics_.clear;
    y = (std::max)(static_cast<int>(work.top),
                   (std::min)(y, static_cast<int>(work.bottom) - h));
    SetOverlayScreenPos(hwnd_, x, y, w, h, SWP_NOZORDER);
    int left = mx;
    for (auto& s : slots_) {
      s.bounds = {left + icon_pad, my + icon_pad, left + icon_pad + icon,
                  my + icon_pad + icon};
      left += btn + gap;
    }
  }
  Present();
}

namespace {
bool DockRenameEditImeComposing(HWND hwnd) {
  HIMC himc = ImmGetContext(hwnd);
  if (!himc) {
    return false;
  }
  const LONG bytes =
      ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
  ImmReleaseContext(hwnd, himc);
  return bytes > 0;
}

LRESULT CALLBACK DockRenameEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                    LPARAM lparam) {
  auto* self =
      reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_KEYDOWN && (wparam == VK_RETURN || wparam == VK_ESCAPE)) {
    if (wparam == VK_RETURN && DockRenameEditImeComposing(hwnd)) {
      WNDPROC old = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"oldproc"));
      if (old) {
        return CallWindowProcW(old, hwnd, msg, wparam, lparam);
      }
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    if (self) {
      self->FinishInlineRename(wparam == VK_RETURN);
    }
    return 0;
  }
  if (msg == WM_KILLFOCUS) {
    if (self) {
      self->FinishInlineRename(true);
    }
    return 0;
  }
  WNDPROC old = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"oldproc"));
  if (old) {
    return CallWindowProcW(old, hwnd, msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}
}  // namespace

void DockWindow::BeginInlineRename(int index) {
  if (!hwnd_ || index < 0 || index >= static_cast<int>(slots_.size())) {
    return;
  }
  if (rename_edit_) {
    FinishInlineRename(false);
  }
  rename_index_ = index;
  const RECT& b = slots_[static_cast<size_t>(index)].bounds;
  UINT dpi = GetDpiForWindow(hwnd_);
  if (!dpi) {
    dpi = 96;
  }
  const int gap = MulDiv(2, static_cast<int>(dpi), 96);
  POINT origin{b.left, b.bottom + gap};
  ClientToScreen(hwnd_, &origin);
  const int edit_w = (std::max)(static_cast<int>(96 * dpi / 96),
                                static_cast<int>(b.right - b.left) +
                                    static_cast<int>(40 * dpi / 96));
  const int edit_h = (std::max)(22, static_cast<int>(24 * dpi / 96));
  const RECT work = HostWorkArea();
  int ex = (std::max)(static_cast<int>(work.left),
                      (std::min)(static_cast<int>(origin.x),
                                 static_cast<int>(work.right) - edit_w));
  int ey = origin.y;
  if (ey + edit_h > work.bottom) {
    POINT top_pt{b.left, b.top - edit_h - gap};
    ClientToScreen(hwnd_, &top_pt);
    ey = top_pt.y;
  }
  ey = (std::max)(static_cast<int>(work.top),
                  (std::min)(ey, static_cast<int>(work.bottom) - edit_h));
  rename_edit_ = CreateWindowExW(
      WS_EX_TOOLWINDOW, L"EDIT",
      slots_[static_cast<size_t>(index)].item.name.c_str(),
      WS_POPUP | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, ex, ey,
      edit_w, edit_h, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!rename_edit_) {
    rename_index_ = -1;
    return;
  }
  // Same face/size as the fence captions (YaHei UI 12 @96dpi) instead
  // of DEFAULT_GUI_FONT, so renaming from the dock does not switch
  // typeface mid-task. Owned here, freed in FinishInlineRename.
  if (rename_font_) {
    DeleteObject(rename_font_);
    rename_font_ = nullptr;
  }
  rename_font_ = CreateFontW(
      -MulDiv(12, static_cast<int>(dpi), 96), 0, 0, 0, FW_NORMAL, FALSE,
      FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
      CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
      L"Microsoft YaHei UI");
  SendMessageW(rename_edit_, WM_SETFONT,
               reinterpret_cast<WPARAM>(
                   rename_font_ ? rename_font_
                                : GetStockObject(DEFAULT_GUI_FONT)),
               TRUE);
  rename_proc_ = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(rename_edit_, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(DockRenameEditProc)));
  SetPropW(rename_edit_, L"oldproc", reinterpret_cast<HANDLE>(rename_proc_));
  SetWindowLongPtrW(rename_edit_, GWLP_USERDATA,
                     reinterpret_cast<LONG_PTR>(this));
  const std::wstring& name = slots_[static_cast<size_t>(index)].item.name;
  const std::wstring& path = slots_[static_cast<size_t>(index)].item.path;
  const DWORD attr = GetFileAttributesW(path.c_str());
  const bool is_dir =
      attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
  int sel_end = -1;
  if (!is_dir) {
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
      sel_end = static_cast<int>(dot);
    }
  }
  SendMessageW(rename_edit_, EM_SETSEL, 0, sel_end);
  SetFocus(rename_edit_);
}

void DockWindow::FinishInlineRename(bool commit) {
  if (!rename_edit_) {
    return;
  }
  HWND edit = rename_edit_;
  rename_edit_ = nullptr;
  wchar_t buf[260] = {};
  GetWindowTextW(edit, buf, 260);
  const int index = rename_index_;
  rename_index_ = -1;
  if (auto old = reinterpret_cast<WNDPROC>(RemovePropW(edit, L"oldproc"))) {
    SetWindowLongPtrW(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old));
  }
  DestroyWindow(edit);
  if (rename_font_) {
    DeleteObject(rename_font_);
    rename_font_ = nullptr;
  }
  if (!commit || index < 0 || index >= static_cast<int>(slots_.size())) {
    return;
  }
  const std::wstring old_path = slots_[static_cast<size_t>(index)].item.path;
  const RenamePlan plan = PlanRename(old_path, buf);
  // Unchanged name: close silently (Explorer, same as fence). The edit
  // box is already destroyed above; without this, clicking away with
  // the name untouched fell into the invalid branch and toasted
  // 「名称未改变」.
  if (plan.unchanged) {
    return;
  }
  if (!plan.valid) {
    if (buf[0]) {
      ShowToast(plan.error);
    }
    return;
  }
  if (_wcsicmp(old_path.c_str(), plan.dest.c_str()) != 0 &&
      GetFileAttributesW(LongPathForWin32(plan.dest).c_str()) !=
          INVALID_FILE_ATTRIBUTES) {
    ShowToast(Tr("rename_name_exists"));
    return;
  }
  if (!MoveFileW(LongPathForWin32(old_path).c_str(),
                 LongPathForWin32(plan.dest).c_str())) {
    ShowToast(Tr("rename_failed_in_use"));
    return;
  }
  SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW, old_path.c_str(),
                 plan.dest.c_str());
  if (on_path_replaced_) {
    on_path_replaced_(old_path, plan.dest);
  }
}

void DockWindow::ShowSlotMenu(int index, POINT screen) {
  if (index < 0 || index >= static_cast<int>(slots_.size())) {
    return;
  }
  const std::wstring path = slots_[static_cast<size_t>(index)].item.path;
  // Explorer/Fences: full IContextMenu; rename is host inline EDIT.
  bool rename_picked = false;
  bool verb_ran = false;
  ShellVerbFn on_verb = [&](const std::wstring& verb) {
    if (verb == L"rename") {
      rename_picked = true;
      return;
    }
    verb_ran = true;
  };
  const int shell_cmd =
      TrackShellContextMenu(hwnd_, screen, {path}, {}, on_verb, nullptr);
  if (shell_cmd == 0) {
    if (rename_picked) {
      BeginInlineRename(index);
      return;
    }
    if (!verb_ran) {
      return;
    }
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES &&
        on_removed_) {
      on_removed_(path);
    }
    return;
  }
  if (shell_cmd < 0) {
    const int cmd = TrackIconShellMenu(hwnd_, screen, false);
    if (cmd == 1) {
      OpenShellPath(path);
    } else if (cmd == 2) {
      RevealShellPath(path);
    } else if (cmd == 4 || cmd == 5) {
      CopyOrCutShellPath(hwnd_, path, cmd == 5);
    } else if (cmd == 6) {
      CopyShellPathText(hwnd_, path);
    } else if (cmd == 7) {
      BeginInlineRename(index);
    } else if (cmd == 8) {
      ShowShellPathProperties(hwnd_, path);
    } else if (cmd == 9) {
      if (RecycleShellPath(hwnd_, path) == IconFsResult::Ok && on_removed_) {
        on_removed_(path);
      }
    }
  }
}

int DockWindow::HitTest(int x, int y) const {
  const int icon_pad = (std::max)(0, (metrics_.btn - metrics_.icon) / 2);
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& b = slots_[i].bounds;
    if (x >= b.left - icon_pad && x < b.right + icon_pad &&
        y >= b.top - icon_pad && y < b.bottom + icon_pad) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

LRESULT CALLBACK DockWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  DockWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<DockWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_NCDESTROY) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    self->hwnd_ = nullptr;
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT DockWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = HostWorkArea();
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    return HTCLIENT;
  }
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd_, &ps);
      EndPaint(hwnd_, &ps);
      Present();
      return 0;
    }
    case WM_TIMER:
      if (wparam == 9201) {
        TickHoverAnim();
        return 0;
      }
      break;
    case WM_MOUSEMOVE: {
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd_;
      TrackMouseEvent(&tme);
      const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit != hover_index_) {
        hover_index_ = hit;
        KickHoverAnim();
        UpdateHoverTip(hit);
      } else if (hit >= 0 && tip_) {
        POINT pt{};
        GetCursorPos(&pt);
        SendMessageW(tip_, TTM_TRACKPOSITION, 0,
                     MAKELPARAM(pt.x + MulDiv(12, (std::max)(96, metrics_.dpi), 96),
                                pt.y + MulDiv(16, (std::max)(96, metrics_.dpi), 96)));
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (hover_index_ >= 0) {
        hover_index_ = -1;
        KickHoverAnim();
        UpdateHoverTip(-1);
      }
      return 0;
    case WM_LBUTTONDOWN: {
      press_index_ = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (press_index_ >= 0) {
        SetCapture(hwnd_);
        hover_index_ = press_index_;  // 按压视觉与 hover 同槽判定
        Present();
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      const int pressed = press_index_;
      press_index_ = -1;
      if (GetCapture() == hwnd_) {
        ReleaseCapture();
      }
      if (pressed >= 0) {
        Present();  // 清除按压视觉，再打开目标
      }
      const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit >= 0 && hit == pressed &&
          static_cast<size_t>(hit) < slots_.size()) {
        OpenShellPath(slots_[static_cast<size_t>(hit)].item.path);
      }
      return 0;
    }
    case WM_RBUTTONUP: {
      const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit >= 0) {
        POINT pt{};
        GetCursorPos(&pt);
        ShowSlotMenu(hit, pt);
      }
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (press_index_ >= 0) {
        press_index_ = -1;
        Present();
      }
      if (hover_index_ >= 0) {
        hover_index_ = -1;
        KickHoverAnim();
        UpdateHoverTip(-1);
      }
      return 0;
    case WM_DPICHANGED: {
      InvalidateDisplayGeomCache();
      const RECT* prc = reinterpret_cast<const RECT*>(lparam);
      if (prc && hwnd_) {
        SetOverlayScreenPos(hwnd_, prc->left, prc->top, prc->right - prc->left,
                            prc->bottom - prc->top, SWP_NOZORDER);
      }
      RelayoutForDpi();
      return 0;
    }
    case WM_DESTROY:
      KillTimer(hwnd_, 9201);
      FinishInlineRename(false);
      for (auto& s : slots_) {
        if (s.icon) {
          DestroyIcon(s.icon);
          s.icon = nullptr;
        }
      }
      slots_.clear();
      ReleaseLayerBuffer();
      ReleaseBgBuffer();
      tip_ = nullptr;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

const theme_surface::Palette& DockWindow::Palette() {
  if (!pal_valid_ || pal_fp_ != preset_fp_) {
    pal_ = preset_ ? theme_surface::Derive(*preset_)
                   : theme_surface::Palette{};
    pal_fp_ = preset_fp_;
    pal_valid_ = true;
  }
  return pal_;
}

void DockWindow::PaintBackground(HDC hdc, int w, int h) {
  const int radius = (std::max)(4, metrics_.radius);
  const int pill_rad = (std::min)(
      (std::max)(radius, (std::min)(w - 1, h - 1) / 2),
      (std::min)(w - 1, h - 1) / 2);
  {
    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::GraphicsPath path;
    AddRoundRect(&path, w, h, pill_rad);
    // 成套主题派生：三停靠渐变，alpha = dock_alpha × 用户不透明度
    // （fill_alpha_/255）；边 edge_color + 内 plate_edge，光
    // sheen_color。无预设时回退原深色玻璃。
    const theme_surface::Palette& pal = Palette();
    const bool themed = preset_ != nullptr;
    auto cr = [](COLORREF c, int a) {
      return Gdiplus::Color(
          static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
          GetRValue(c), GetGValue(c), GetBValue(c));
    };
    auto argb = [](DWORD v) {
      return Gdiplus::Color(static_cast<BYTE>(v >> 24),
                            static_cast<BYTE>(v >> 16),
                            static_cast<BYTE>(v >> 8), static_cast<BYTE>(v));
    };
    if (themed) {
      const int scale = fill_alpha_;
      auto scaled = [scale](int a) { return a * scale / 255; };
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
          cr(pal.bg_top, scaled(pal.AlphaTop(pal.dock_alpha))),
          cr(pal.bg_bottom, scaled(pal.AlphaBottom(pal.dock_alpha))));
      Gdiplus::Color stops[3] = {
          cr(pal.bg_top, scaled(pal.AlphaTop(pal.dock_alpha))),
          cr(pal.bg_mid, scaled(pal.AlphaMid(pal.dock_alpha))),
          cr(pal.bg_bottom, scaled(pal.AlphaBottom(pal.dock_alpha)))};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &path);
    } else {
      const BYTE base_a = static_cast<BYTE>((std::max)(
          72, (std::min)(210, static_cast<int>(fill_alpha_) * 78 / 100)));
      const BYTE top_a =
          static_cast<BYTE>((std::min)(225, static_cast<int>(base_a) + 14));
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
          Gdiplus::Color(top_a, 26, 31, 38),
          Gdiplus::Color(base_a, 17, 20, 25));
      g.FillPath(&fill, &path);
    }

    // 顶部微光泽漫射（裁切在胶囊内）
    const Gdiplus::GraphicsState clip_state = g.Save();
    g.SetClip(&path, Gdiplus::CombineModeIntersect);
    const int sheen_h = (std::max)(8, h / 2);
    {
      const Gdiplus::Color sc =
          themed ? argb(pal.sheen) : Gdiplus::Color(34, 255, 255, 255);
      Gdiplus::LinearGradientBrush sheen(
          Gdiplus::Point(0, 0), Gdiplus::Point(0, sheen_h), sc,
          Gdiplus::Color(0, sc.GetR(), sc.GetG(), sc.GetB()));
      g.FillRectangle(&sheen, 0, 0, w, sheen_h);
    }
    g.Restore(clip_state);

    const float dpi_u = (std::max)(96, metrics_.dpi) / 96.f;
    if (themed) {
      Gdiplus::Pen edge(argb(pal.edge), 1.15f * dpi_u);
      g.DrawPath(&edge, &path);
    } else {
      Gdiplus::LinearGradientBrush rim_b(
          Gdiplus::PointF(0.f, 0.f),
          Gdiplus::PointF(static_cast<float>(w), static_cast<float>(h)),
          Gdiplus::Color(150, 255, 255, 255),
          Gdiplus::Color(86, 255, 255, 255));
      Gdiplus::Color rim_colors[4] = {
          Gdiplus::Color(155, 255, 255, 255),
          Gdiplus::Color(50, 255, 255, 255),
          Gdiplus::Color(30, 255, 255, 255),
          Gdiplus::Color(88, 255, 255, 255),
      };
      Gdiplus::REAL rim_pos[4] = {0.0f, 0.35f, 0.72f, 1.0f};
      rim_b.SetInterpolationColors(rim_colors, rim_pos, 4);
      Gdiplus::Pen edge(&rim_b, 1.15f * dpi_u);
      g.DrawPath(&edge, &path);
    }

    // 内折射边：内缩随 DPI（旧裸 1px 在 150/200% 下贴边过近，
    // 与已缩放的描边宽不一致）。
    const float inset = dpi_u;
    if (w > 4 * inset && h > 4 * inset) {
      Gdiplus::GraphicsPath inner;
      const int ir = (std::max)(2, pill_rad - static_cast<int>(inset + 0.5f));
      const int id = ir * 2;
      const float iw = static_cast<float>(w) - 2.f * inset;
      const float ih = static_cast<float>(h) - 2.f * inset;
      inner.AddArc(inset, inset, static_cast<float>(id), static_cast<float>(id), 180.f, 90.f);
      inner.AddArc(inset + iw - id, inset, static_cast<float>(id), static_cast<float>(id), 270.f, 90.f);
      inner.AddArc(inset + iw - id, inset + ih - id, static_cast<float>(id), static_cast<float>(id), 0.f, 90.f);
      inner.AddArc(inset, inset + ih - id, static_cast<float>(id), static_cast<float>(id), 90.f, 90.f);
      inner.CloseFigure();
      if (themed) {
        Gdiplus::Pen inner_pen(argb(pal.plate_edge), 1.0f * dpi_u);
        g.DrawPath(&inner_pen, &inner);
      } else {
        Gdiplus::LinearGradientBrush inner_b(
            Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, static_cast<float>(h)),
            Gdiplus::Color(40, 255, 255, 255),
            Gdiplus::Color(10, 255, 255, 255));
        Gdiplus::Pen inner_pen(&inner_b, 1.0f * dpi_u);
        g.DrawPath(&inner_pen, &inner);
      }
    }

  }
}

void DockWindow::PaintForeground(HDC hdc, int w, int h) {
  const int btn = (std::max)(24, metrics_.btn);
  const int icon = (std::max)(16, metrics_.icon);
  bool any_glow = press_index_ >= 0;
  for (const auto& s : slots_) {
    if (s.anim_t > 0.02f || !s.icon) {
      any_glow = true;
      break;
    }
  }
  if (any_glow) {
    // Glow composites over the cached premultiplied background — GDI+'s
    // native PARGB source-over, same result as the old draw-then-scan.
    const theme_surface::Palette& pal = Palette();
    const bool themed = preset_ != nullptr;
    auto cr = [](COLORREF c, int a) {
      return Gdiplus::Color(
          static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
          GetRValue(c), GetGValue(c), GetBValue(c));
    };
    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    for (size_t i = 0; i < slots_.size(); ++i) {
      const float t = slots_[i].anim_t;
      // 按压态（此前 press_index_ 从不绘制）：与 hover 同槽时晕色
      // 再深一档；拖出槽位 hover 离开即撤销。
      const bool pressed = static_cast<int>(i) == press_index_ &&
                           static_cast<int>(i) == hover_index_;
      if (t > 0.02f || pressed) {
        const auto& s = slots_[i];
        const int icon_pad = (std::max)(0, (btn - icon) / 2);
        const int hx = s.bounds.left - icon_pad;
        const int hy = s.bounds.top - icon_pad;
        // 槽位圆角跟随预设 plate_radius（8–16），不再恒 btn/3：
        // 曜石方正、琉璃圆润的形态差异在 Dock 槽位上也要成立。
        const int hr =
            themed ? (std::max)(
                         8, (std::min)(MulDiv(pal.plate_radius,
                                              (std::max)(96, metrics_.dpi), 96),
                                       btn / 2))
                   : (std::max)(10, btn / 3);
        const int hrr = (std::min)(hr * 2, btn);
        Gdiplus::GraphicsPath hpath;
        hpath.AddArc(hx, hy, hrr, hrr, 180, 90);
        hpath.AddArc(hx + btn - hrr, hy, hrr, hrr, 270, 90);
        hpath.AddArc(hx + btn - hrr, hy + btn - hrr, hrr, hrr, 0, 90);
        hpath.AddArc(hx, hy + btn - hrr, hrr, hrr, 90, 90);
        hpath.CloseFigure();
        // 满格 hover 顶 alpha 70（plate 下限口径），随 anim_t 线性
        // 淡入。旧写法 max(68t, 70) 把下限误用到动画中间帧：t 刚
        // 过 0.02 晕色就跳到满格 70，淡入动画实际是弹出。
        const float k = pressed ? 1.f : t;
        const BYTE a_top =
            static_cast<BYTE>((pressed ? 104.f : 70.f) * k + 0.5f);
        const BYTE a_bot =
            static_cast<BYTE>((pressed ? 44.f : 28.f) * k + 0.5f);
        const BYTE a_rim =
            static_cast<BYTE>((pressed ? 200.f : 125.f) * k + 0.5f);
        // 悬停晕 = plate 色，描边 = accent（无主题时原白晕）。
        const COLORREF plate_rgb = theme_surface::RgbOf(pal.plate);
        const Gdiplus::Color glow_top =
            themed ? cr(plate_rgb, a_top)
                   : Gdiplus::Color(a_top, 255, 255, 255);
        const Gdiplus::Color glow_bot =
            themed ? cr(plate_rgb, a_bot)
                   : Gdiplus::Color(a_bot, 255, 255, 255);
        Gdiplus::LinearGradientBrush glow_br(
            Gdiplus::Point(hx, hy), Gdiplus::Point(hx, hy + btn), glow_top,
            glow_bot);
        g.FillPath(&glow_br, &hpath);
        Gdiplus::Pen hrim(
            themed ? cr(pal.accent, a_rim)
                   : Gdiplus::Color(a_rim, 255, 255, 255),
            (pressed ? 1.5f : 1.0f) *
                ((std::max)(96, metrics_.dpi) / 96.f));
        g.DrawPath(&hrim, &hpath);
      }
    }
    // 图标冷加载占位：槽位可点但图标未到时画 plate 弱底 + accent
    // 点，不留一块看似空槽/坏掉的空白。图标到达 FillMissingIcons
    // 重绘即被真图标覆盖。
    for (const auto& s : slots_) {
      if (s.icon) {
        continue;
      }
      const int inset = (std::max)(2, icon / 8);
      const int px = s.bounds.left + inset;
      const int py = s.bounds.top + inset;
      const int pw = (std::max)(4, icon - inset * 2);
      const int pr = themed ? (std::max)(
                                  4, (std::min)(MulDiv(pal.plate_radius,
                                                       (std::max)(96, metrics_.dpi),
                                                       96),
                                                pw / 2))
                            : pw / 3;
      Gdiplus::GraphicsPath ppath;
      const int pd = (std::min)(pr * 2, pw);
      ppath.AddArc(px, py, pd, pd, 180, 90);
      ppath.AddArc(px + pw - pd, py, pd, pd, 270, 90);
      ppath.AddArc(px + pw - pd, py + pw - pd, pd, pd, 0, 90);
      ppath.AddArc(px, py + pw - pd, pd, pd, 90, 90);
      ppath.CloseFigure();
      const DWORD plate_argb = pal.PlateArgbAtMost(70);
      Gdiplus::SolidBrush pfill(
          themed ? cr(theme_surface::RgbOf(plate_argb),
                      theme_surface::AlphaOf(plate_argb))
                 : Gdiplus::Color(48, 255, 255, 255));
      g.FillPath(&pfill, &ppath);
      const int dot = (std::max)(4, icon / 6);
      Gdiplus::SolidBrush pdot(themed ? cr(pal.accent, 200)
                                      : Gdiplus::Color(200, 255, 255, 255));
      g.FillEllipse(&pdot, px + (pw - dot) / 2, py + (pw - dot) / 2, dot,
                    dot);
    }
  }
  for (size_t i = 0; i < slots_.size(); ++i) {
    const auto& s = slots_[i];
    if (s.icon) {
      // 悬停弹性微动效：图标平滑放大最多 16% 并轻柔上浮 2-3px
      const float t = s.anim_t;
      const int draw_sz =
          icon + static_cast<int>(static_cast<float>(icon) * 0.16f * t + 0.5f);
      const int lift = static_cast<int>(
          3.f * (std::max)(96, metrics_.dpi) / 96.f * t + 0.5f);
      const int dx = s.bounds.left - (draw_sz - icon) / 2;
      const int dy = (std::max)(1, static_cast<int>(s.bounds.top) - (draw_sz - icon) / 2 - lift);
      DrawIconEx(hdc, dx, dy, s.icon, draw_sz, draw_sz, 0, nullptr, DI_NORMAL);
      if (layer_bits_ && layer_buf_w_ == w && layer_buf_h_ == h) {
        auto* px = static_cast<uint32_t*>(layer_bits_);
        const int x0 = (std::max)(0, dx);
        const int y0 = (std::max)(0, dy);
        const int x1 = (std::min)(w, dx + draw_sz);
        const int y1 = (std::min)(h, dy + draw_sz);
        for (int py = y0; py < y1; ++py) {
          uint32_t* row = px + static_cast<size_t>(py) * static_cast<size_t>(w);
          for (int px_x = x0; px_x < x1; ++px_x) {
            if ((row[px_x] & 0xFF000000u) == 0 &&
                (row[px_x] & 0x00FFFFFFu) != 0) {
              row[px_x] |= 0xFF000000u;
            }
          }
        }
      }
    }
  }
}

void DockWindow::KickHoverAnim() {
  if (!hwnd_) {
    return;
  }
  if (IsBalancedGameModeSuspended() || SystemReducedMotion()) {
    // Reduced motion: hover state still shows, it just snaps instead of
    // tweening the icon scale/lift (AUDIT5 B1).
    for (size_t i = 0; i < slots_.size(); ++i) {
      slots_[i].anim_t = (static_cast<int>(i) == hover_index_) ? 1.f : 0.f;
    }
    KillTimer(hwnd_, 9201);
    Present();
    return;
  }
  SetTimer(hwnd_, 9201, 16, nullptr);
  TickHoverAnim();
}

void DockWindow::TickHoverAnim() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    if (hwnd_) KillTimer(hwnd_, 9201);
    return;
  }
  bool any_moving = false;
  for (size_t i = 0; i < slots_.size(); ++i) {
    const float target = (static_cast<int>(i) == hover_index_) ? 1.f : 0.f;
    const float diff = target - slots_[i].anim_t;
    if (diff > 0.015f || diff < -0.015f) {
      slots_[i].anim_t += diff * 0.30f;
      any_moving = true;
    } else {
      slots_[i].anim_t = target;
    }
  }
  Present();
  if (!any_moving) {
    KillTimer(hwnd_, 9201);
  }
}

void DockWindow::Present() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  if (!EnsureLayerBuffer(w, h) || !EnsureBgBuffer(w, h)) {
    return;
  }
  HDC mem = layer_dc_;
  // Static background cache: re-render only when size/theme/opacity/
  // radius change. Hover frames then cost one memcpy + glow + icons
  // instead of the full GDI+ capsule + whole-surface premultiply scan.
  uint64_t bg_key = 1469598103934665603ull;
  auto mix = [&bg_key](uint64_t v) {
    bg_key ^= v + 0x9e3779b97f4a7c15ull + (bg_key << 6) + (bg_key >> 2);
  };
  mix(static_cast<uint64_t>(w));
  mix(static_cast<uint64_t>(h));
  mix(preset_fp_);
  mix(fill_alpha_);
  mix(static_cast<uint64_t>(metrics_.radius));
  mix(preset_ ? 1 : 0);
  const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
  if (!bg_valid_ || bg_key != bg_key_) {
    std::memset(bg_bits_, 0, bytes);
    PaintBackground(bg_dc_, w, h);
    PremultiplySurface(bg_bits_, w, h);
    bg_key_ = bg_key;
    bg_valid_ = true;
  }
  std::memcpy(layer_bits_, bg_bits_, bytes);
  PaintForeground(mem, w, h);
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  POINT origin{wr.left, wr.top};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0, &blend,
                      ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

void DockWindow::RefreshLayer() {
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

namespace {
void ReleaseDibBuffer(HDC* dc, HBITMAP* dib, HGDIOBJ* old, void** bits,
                      int* buf_w, int* buf_h) {
  if (*dc && *old) {
    SelectObject(*dc, *old);
    *old = nullptr;
  }
  if (*dib) {
    DeleteObject(*dib);
    *dib = nullptr;
  }
  if (*dc) {
    DeleteDC(*dc);
    *dc = nullptr;
  }
  *bits = nullptr;
  *buf_w = 0;
  *buf_h = 0;
}

bool EnsureDibBuffer(HDC* dc, HBITMAP* dib, HGDIOBJ* old, void** bits,
                     int* buf_w, int* buf_h, int w, int h) {
  if (w <= 0 || h <= 0) {
    return false;
  }
  if (*dc && *dib && *bits && *buf_w == w && *buf_h == h) {
    return true;
  }
  ReleaseDibBuffer(dc, dib, old, bits, buf_w, buf_h);
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* new_bits = nullptr;
  HBITMAP new_dib =
      CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &new_bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!mem || !new_dib || !new_bits) {
    if (new_dib) {
      DeleteObject(new_dib);
    }
    if (mem) {
      DeleteDC(mem);
    }
    return false;
  }
  *old = SelectObject(mem, new_dib);
  *dc = mem;
  *dib = new_dib;
  *bits = new_bits;
  *buf_w = w;
  *buf_h = h;
  return true;
}
}  // namespace

void DockWindow::ReleaseLayerBuffer() {
  ReleaseDibBuffer(&layer_dc_, &layer_dib_, &layer_old_, &layer_bits_,
                   &layer_buf_w_, &layer_buf_h_);
}

bool DockWindow::EnsureLayerBuffer(int w, int h) {
  return EnsureDibBuffer(&layer_dc_, &layer_dib_, &layer_old_, &layer_bits_,
                         &layer_buf_w_, &layer_buf_h_, w, h);
}

void DockWindow::ReleaseBgBuffer() {
  ReleaseDibBuffer(&bg_dc_, &bg_dib_, &bg_old_, &bg_bits_, &bg_buf_w_,
                   &bg_buf_h_);
  bg_valid_ = false;
}

bool DockWindow::EnsureBgBuffer(int w, int h) {
  if (bg_buf_w_ != w || bg_buf_h_ != h) {
    bg_valid_ = false;
  }
  return EnsureDibBuffer(&bg_dc_, &bg_dib_, &bg_old_, &bg_bits_, &bg_buf_w_,
                         &bg_buf_h_, w, h);
}
