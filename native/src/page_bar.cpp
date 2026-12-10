#include "page_bar.h"
#include "desktop_dblclick.h"

#include "desktop_shell.h"
#include "display_geom.h"
#include "i18n.h"
#include "fence_style.h"

#include <CommCtrl.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comctl32.lib")

namespace {
constexpr wchar_t kClassName[] = L"DeskTidyNativePageBar";
// Float (mist card) @ 96 DPI.
constexpr int kFloatChipW = 120;
constexpr int kFloatChipH = 34;
constexpr int kFloatSlot = 38;
constexpr int kFloatPadX = 8;
constexpr int kFloatPadY = 10;
constexpr int kFloatCardMargin = 6;
constexpr int kSepGap = 12;  // page block ↔ tool block (float only)
// Tabs (discrete bookmark chips) @ 96 DPI — Python PageIndicatorWidget.
constexpr int kTabsChipW = 98;
constexpr int kTabsChipH = 34;
constexpr int kTabsSlot = 40;
constexpr int kTabsPadX = 14;  // Reserve room for active tab pop-out animation
constexpr int kTabsPadY = 8;
constexpr int kEdgeMargin = 0;
constexpr int kDragThreshold = 6;
// Collapsed: thin card nose; hover / click slides the full float out.
constexpr int kPeekW = 16;
constexpr int kTabsPeekW = 30;       // Tabs mode collapsed peek width @ 96 DPI
constexpr int kTabsPopMargin = 10;   // Active tab extra pop-out distance on expand
constexpr UINT_PTR kTimerExpand = 77;
constexpr UINT_PTR kTimerCollapseDelay = 78;
constexpr UINT kExpandTickMs = 16;
constexpr UINT kCollapseDelayMs = 320;
constexpr float kExpandStep = 0.14f;

int Scaled(int px, float scale) {
  return (std::max)(1, static_cast<int>(px * scale + 0.5f));
}

BYTE MixChannel(BYTE a, BYTE b, float t) {
  const float v = static_cast<float>(a) * (1.f - t) + static_cast<float>(b) * t;
  return static_cast<BYTE>((std::max)(0, (std::min)(255, static_cast<int>(v + 0.5f))));
}

float EaseOutCubic(float t) {
  t = (std::max)(0.f, (std::min)(1.f, t));
  const float u = 1.f - t;
  return 1.f - u * u * u;
}

bool g_registered = false;

void EnsureGdiplus() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}
}  // namespace

RECT PageBar::HostWorkArea() const {
  if (hwnd_ && IsWindow(hwnd_)) {
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    // Anchor inside the visible peek strip on the left edge so a collapsed
    // bar never crosses into a right-hand secondary monitor.
    POINT c{rc.left + 2, (rc.top + rc.bottom) / 2};
    return WorkAreaAtPoint(c);
  }
  return PrimaryWorkArea();
}

bool PageBar::Create(HINSTANCE instance) {
  if (!g_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PageBar::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_HAND);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);
    g_registered = true;
  }
  RebuildSlots();
  font_scale_ = 1.f;
  ApplyDesignMetrics(96);
  const int vis_w = VisibleWidth();
  const int h = ContentHeight();
  const RECT work = HostWorkArea();
  // Both float and tabs start collapsed at the right edge, strictly inside work area.
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - vis_w - kEdgeMargin);
  const int w = (std::max)(1, (std::min)(vis_w, static_cast<int>(work.right) - x));
  const int y = work.top + (work.bottom - work.top - h) / 2;
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClassName,
      L"Pages", WS_POPUP, x, y, w, h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  // Per-monitor chrome: apply absolute dpi/96 once at create (WM_DPICHANGED
  // alone never fires on a steady HiDPI boot — labels stayed soft/undersized).
  ScaleForDpi(96, SystemDpi());
  return true;
}

void PageBar::Destroy() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerExpand);
    KillTimer(hwnd_, kTimerCollapseDelay);
  }
  if (tip_) {
    DestroyWindow(tip_);
    tip_ = nullptr;
  }
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  delete font_on_;
  delete font_page_;
  delete font_util_;
  delete font_family_;
  delete fmt_;
  font_on_ = font_page_ = font_util_ = nullptr;
  font_family_ = nullptr;
  fmt_ = nullptr;
  fonts_scale_ = -1.f;
  ReleaseLayerBuffer();
}

int PageBar::CardMargin() const {
  return IsFloatStyle() ? Scaled(kFloatCardMargin, font_scale_) : 0;
}

int PageBar::PadX() const {
  return IsFloatStyle() ? Scaled(kFloatPadX, font_scale_)
                        : Scaled(kTabsPadX, font_scale_);
}

int PageBar::PadY() const {
  return IsFloatStyle() ? Scaled(kFloatPadY, font_scale_)
                        : Scaled(kTabsPadY, font_scale_);
}

void PageBar::ApplyDesignMetrics(int dpi) {
  if (dpi <= 0) {
    dpi = 96;
  }
  font_scale_ = static_cast<float>(dpi) / 96.f;
  if (IsFloatStyle()) {
    chip_w_ = (std::max)(1, MulDiv(kFloatChipW, dpi, 96));
    chip_h_ = (std::max)(1, MulDiv(kFloatChipH, dpi, 96));
    slot_h_ = (std::max)(chip_h_, MulDiv(kFloatSlot, dpi, 96));
  } else {
    chip_w_ = (std::max)(1, MulDiv(kTabsChipW, dpi, 96));
    chip_h_ = (std::max)(1, MulDiv(kTabsChipH, dpi, 96));
    slot_h_ = (std::max)(chip_h_, MulDiv(kTabsSlot, dpi, 96));
  }
}

void PageBar::SetChromeStyle(ChromeStyle style) {
  if (chrome_style_ == style) {
    return;
  }
  chrome_style_ = style;
  if (hwnd_) {
    KillTimer(hwnd_, kTimerExpand);
    KillTimer(hwnd_, kTimerCollapseDelay);
  }
  expand_t_ = 0.f;
  expand_target_ = 0.f;
  const RECT work = HostWorkArea();
  const int dpi = DpiAtPoint({(work.left + work.right) / 2,
                              (work.top + work.bottom) / 2});
  ApplyDesignMetrics(dpi > 0 ? dpi : SystemDpi());
  Relayout();
}

int PageBar::PeekWidth() const {
  if (IsFloatStyle()) {
    return (std::max)(10, static_cast<int>(kPeekW * font_scale_ + 0.5f));
  }
  return (std::max)(16, static_cast<int>(kTabsPeekW * font_scale_ + 0.5f));
}

int PageBar::VisibleWidth() const {
  const int peek = PeekWidth();
  const int full = (std::max)(peek, CardMargin() + PadX() * 2 + chip_w_);
  const float e = EaseOutCubic(expand_t_);
  return peek + static_cast<int>((full - peek) * e + 0.5f);
}

void PageBar::ApplyEdgeX() {
  if (!hwnd_) {
    return;
  }
  const RECT work = HostWorkArea();
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int h = rc.bottom - rc.top;
  int y = rc.top;
  y = (std::max)(static_cast<int>(work.top),
                 (std::min)(y, static_cast<int>(work.bottom) - h));
  // 窗口真实宽度随展开进度动态调整，严格保证 x + w <= work.right。
  const int visible = VisibleWidth();
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - visible - kEdgeMargin);
  const int w = (std::max)(1, (std::min)(visible, static_cast<int>(work.right) - x));
  SetOverlayScreenPos(hwnd_, x, y, w, h, SWP_NOZORDER);
}

void PageBar::SetExpandTarget(float target) {
  target = (std::max)(0.f, (std::min)(1.f, target));
  const bool same_target = std::fabs(expand_target_ - target) < 0.001f;
  expand_target_ = target;
  if (!hwnd_) {
    expand_t_ = target;
    return;
  }
  if (target >= 0.99f) {
    KillTimer(hwnd_, kTimerCollapseDelay);
  }
  if (std::fabs(expand_t_ - expand_target_) < 0.001f) {
    if (!same_target) {
      expand_t_ = expand_target_;
      ApplyEdgeX();
    }
    return;
  }
  if (!same_target) {
    SetTimer(hwnd_, kTimerExpand, kExpandTickMs, nullptr);
  }
}

void PageBar::TickExpandAnim() {
  if (!hwnd_) {
    return;
  }
  const float d = expand_target_ - expand_t_;
  if (std::fabs(d) < 0.008f) {
    expand_t_ = expand_target_;
    KillTimer(hwnd_, kTimerExpand);
    ApplyEdgeX();
    Paint(nullptr);
    return;
  }
  // Smooth spring-like easing: responsive launch with gentle deceleration
  float step = d * 0.28f;
  const float min_step = 0.035f;
  if (std::fabs(step) < min_step) {
    step = (d > 0.f ? min_step : -min_step);
  }
  expand_t_ += step;
  if ((d > 0.f && expand_t_ > expand_target_) ||
      (d < 0.f && expand_t_ < expand_target_)) {
    expand_t_ = expand_target_;
  }
  ApplyEdgeX();
  Paint(nullptr);
}

void PageBar::EnsureTooltip() {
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
}

void PageBar::UpdateHoverTip(int index) {
  // Expanded chips already show the label — a duplicate tip over the text
  // (see 文档) is noise. Tips only while tucked, so the peek still names pages.
  if (expand_t_ > 0.45f || index < 0 ||
      index >= static_cast<int>(slots_.size())) {
    if (tip_) {
      TOOLINFOW ti{};
      ti.cbSize = sizeof(ti);
      ti.hwnd = hwnd_;
      ti.uId = 1;
      SendMessageW(tip_, TTM_TRACKACTIVATE, FALSE,
                   reinterpret_cast<LPARAM>(&ti));
    }
    return;
  }
  EnsureTooltip();
  if (!tip_) {
    return;
  }
  TOOLINFOW ti{};
  ti.cbSize = sizeof(ti);
  ti.hwnd = hwnd_;
  ti.uId = 1;
  const Slot& s = slots_[static_cast<size_t>(index)];
  std::wstring text = s.label;
  if (s.kind == SlotKind::Tool) {
    if (s.tool_id == L"record") {
      text = Tr("tool_record");
    } else if (s.tool_id == L"note") {
      text = L"记事本";
    } else if (s.tool_id == L"minutes") {
      text = Tr("tool_minutes");
    } else if (s.tool_id == L"calculator") {
      text = Tr("tool_calculator");
    } else if (s.tool_id == L"todo") {
      text = Tr("tool_todo");
    }
  } else if (s.kind == SlotKind::Folder && !s.folder_path.empty()) {
    text = s.folder_path;
  }
  ti.lpszText = const_cast<wchar_t*>(text.c_str());
  SendMessageW(tip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
  POINT pt{};
  GetCursorPos(&pt);
  SendMessageW(tip_, TTM_TRACKPOSITION, 0, MAKELPARAM(pt.x - 12, pt.y + 16));
  SendMessageW(tip_, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&ti));
}

void PageBar::Show() {
  if (!hwnd_) {
    return;
  }
  // Page clicks call Show via ApplyPageVisibility — do not Relayout /
  // PlaceOverlay(HWND_BOTTOM) every time (that flashes the whole desktop).
  const bool need_map = !IsWindowVisible(hwnd_);
  if (need_map) {
    Relayout();
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  if (!IsAttachedToDesktop(hwnd_)) {
    AttachToDesktopLayer();
  }
  if (need_map) {
    Paint(nullptr);
  }
}

void PageBar::Hide() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerExpand);
    KillTimer(hwnd_, kTimerCollapseDelay);
    UpdateHoverTip(-1);
    ShowWindow(hwnd_, SW_HIDE);
  }
}

void PageBar::RefreshLayer() {
  // Re-upload visible page-bar pixels (hybrid-GPU / ULW-loss recovery).
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Paint(nullptr);
  }
}

void PageBar::SetPage(int page) {
  if (page_ == page) {
    return;
  }
  page_ = page;
  if (hwnd_) {
    Paint(nullptr);
  }
}

void PageBar::ApplyStyle(COLORREF background, COLORREF accent,
                          COLORREF title, const std::string& style_id) {
  bg_ = background;
  accent_ = accent;
  title_ = title;
  if (!style_id.empty()) {
    style_id_ = style_id;
  }
  if (hwnd_) {
    Paint(nullptr);
  }
}

int PageBar::FirstUtilityIndex() const {
  for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
    if (slots_[static_cast<size_t>(i)].kind != SlotKind::Page) {
      return i;
    }
  }
  return -1;
}

int PageBar::SeparatorGap() const {
  const int util = FirstUtilityIndex();
  // Only when both a page block and a tool/folder block are present.
  if (util <= 0) {
    return 0;
  }
  return Scaled(IsFloatStyle() ? kSepGap : 8, font_scale_);
}

int PageBar::SlotTop(int index) const {
  const int pad_y = PadY();
  const int util = FirstUtilityIndex();
  const int gap = SeparatorGap();
  int y = pad_y + index * slot_h_;
  if (util > 0 && index >= util) {
    y += gap;
  }
  return y;
}

int PageBar::ContentHeight() const {
  const int n = static_cast<int>(slots_.size());
  const int pad_y = PadY();
  if (n <= 0) {
    return pad_y * 2 + slot_h_;
  }
  return pad_y * 2 + n * slot_h_ + SeparatorGap();
}

void PageBar::RebuildSlots() {
  slots_.clear();
  if (pages_visible_) {
    for (int i = 0; i < page_count_; ++i) {
      Slot s;
      s.kind = SlotKind::Page;
      s.page_index = i;
      s.label = PageLabel(i);
      slots_.push_back(std::move(s));
    }
    // Python: folder peeks between pages and tools (edge bar only).
    for (const auto& f : folders_) {
      if (f.path.empty()) {
        continue;
      }
      Slot s;
      s.kind = SlotKind::Folder;
      s.folder_path = f.path;
      s.label = f.name.empty() ? L"文件夹" : f.name;
      slots_.push_back(std::move(s));
    }
  }
  // Python: record / minutes / calculator / todo (+ optional note).
  auto add_tool = [&](bool on, const wchar_t* id, const wchar_t* label) {
    if (!on) {
      return;
    }
    Slot s;
    s.kind = SlotKind::Tool;
    s.tool_id = id;
    s.label = label;
    slots_.push_back(std::move(s));
  };
  add_tool(tool_record_, L"record", Tr("tool_record").c_str());
  add_tool(tool_note_, L"note", L"记事本");
  add_tool(tool_minutes_, L"minutes", Tr("tool_minutes").c_str());
  add_tool(tool_calculator_, L"calculator", Tr("tool_calculator").c_str());
  add_tool(tool_todo_, L"todo", Tr("tool_todo").c_str());
  add_tool(tool_totp_, L"totp", L"验证器");
}

void PageBar::DockToRightEdge(int preferred_y, bool use_preferred_y) {
  if (!hwnd_) {
    return;
  }
  const RECT work = HostWorkArea();
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int max_h = (std::max)(1, static_cast<int>(work.bottom - work.top));
  const int h = (std::min)(static_cast<int>(rc.bottom - rc.top), max_h);
  int y = use_preferred_y ? preferred_y
                          : (work.top + (work.bottom - work.top - h) / 2);
  y = (std::max)(static_cast<int>(work.top),
                 (std::min)(y, static_cast<int>(work.bottom) - h));
  const int visible = VisibleWidth();
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - visible - kEdgeMargin);
  const int w = (std::max)(1, (std::min)(visible, static_cast<int>(work.right) - x));
  SetOverlayScreenPos(hwnd_, x, y, w, h, SWP_NOZORDER);
  anchor_y_ = y - static_cast<int>(work.top);
  if (on_moved_) {
    on_moved_();
  }
}

void PageBar::Relayout() {
  if (!hwnd_) {
    return;
  }
  RebuildSlots();
  const RECT work = HostWorkArea();
  const int max_h = (std::max)(1, static_cast<int>(work.bottom - work.top));
  const int h = (std::min)(ContentHeight(), max_h);
  int y = static_cast<int>(work.top) +
          (static_cast<int>(work.bottom - work.top) - h) / 2;
  if (anchor_y_ >= 0) {
    y = static_cast<int>(work.top) + anchor_y_;
  }
  y = (std::max)(static_cast<int>(work.top),
                 (std::min)(y, static_cast<int>(work.bottom) - h));
  // 窗口实际宽度受限于当前可见宽度与工作区右边界，绝不侵入任务栏或右侧副屏。
  const int visible = VisibleWidth();
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - visible - kEdgeMargin);
  const int win_w = (std::max)(1, (std::min)(visible, static_cast<int>(work.right) - x));
  SetOverlayScreenPos(hwnd_, x, y, win_w, h, SWP_NOZORDER);
  Paint(nullptr);
}

void PageBar::SetPageCount(int count) {
  if (count < 1) {
    count = 1;
  }
  // Python semantics: the caller prompts on overflow (kMaxPages); the bar only
  // reflects what it is given, never silently truncating the model.
  page_count_ = count;
  while (static_cast<int>(page_names_.size()) < page_count_) {
    page_names_.push_back(L"页" + std::to_wstring(page_names_.size() + 1));
  }
  if (static_cast<int>(page_names_.size()) > page_count_) {
    page_names_.resize(static_cast<size_t>(page_count_));
  }
  Relayout();
}

void PageBar::SetPageNames(const std::vector<std::wstring>& names) {
  page_names_ = names;
  if (!names.empty()) {
    page_count_ = static_cast<int>(names.size());
  }
  Relayout();
}

void PageBar::SetPageLocks(const std::vector<bool>& locks) {
  page_locked_ = locks;
  if (static_cast<int>(page_locked_.size()) < page_count_) {
    page_locked_.resize(static_cast<size_t>(page_count_), false);
  }
  Relayout();
}

bool PageBar::PageLockedAt(int index) const {
  if (index < 0) {
    return false;
  }
  // U7 fallback: pages 0/1 are the system pages (Python SYSTEM_WORK/DOCS page
  // ids) and stay locked unless explicitly unlocked.
  if (index >= static_cast<int>(page_locked_.size())) {
    return index == 0 || index == 1;
  }
  return page_locked_[static_cast<size_t>(index)];
}

void PageBar::SetPagesVisible(bool on) {
  pages_visible_ = on;
  Relayout();
}

void PageBar::SetToolFlags(bool record, bool minutes, bool calculator,
                           bool todo, bool note, bool totp) {
  tool_record_ = record;
  tool_minutes_ = minutes;
  tool_calculator_ = calculator;
  tool_todo_ = todo;
  tool_note_ = note;
  tool_totp_ = totp;
  Relayout();
}

void PageBar::SetFolders(const std::vector<FolderChip>& folders) {
  folders_ = folders;
  Relayout();
}

void PageBar::SetAnchorY(int y) {
  anchor_y_ = y;
  Relayout();
}

void PageBar::ScaleForDpi(int old_dpi, int new_dpi) {
  if (old_dpi <= 0) {
    old_dpi = 96;
  }
  if (new_dpi <= 0) {
    new_dpi = 96;
  }
  // The bar tracks its own scale in font_scale_, so derive the previous DPI
  // from it rather than trusting the caller. Callers pass 96 unconditionally,
  // which made a second WM_DPICHANGED (96→144→120) scale anchor_y_ from 96
  // again and drift the bar upward on every DPI toggle.
  if (font_scale_ > 0.f) {
    const int tracked_dpi = static_cast<int>(std::lround(font_scale_ * 96.f));
    if (tracked_dpi > 0) {
      old_dpi = tracked_dpi;
    }
  }
  const float next_scale = static_cast<float>(new_dpi) / 96.f;
  if (old_dpi == new_dpi && std::fabs(font_scale_ - next_scale) < 0.001f) {
    return;
  }
  if (anchor_y_ >= 0 && old_dpi != new_dpi) {
    anchor_y_ = MulDiv(anchor_y_, new_dpi, old_dpi);
  }
  ApplyDesignMetrics(new_dpi);
  Relayout();
}

std::wstring PageBar::PageLabel(int index) const {
  if (index >= 0 && index < static_cast<int>(page_names_.size())) {
    const std::wstring& name = page_names_[static_cast<size_t>(index)];
    if (!name.empty()) {
      return name;  // Elide in Paint to match Python fontMetrics.elidedText.
    }
  }
  if (index == 0) {
    return L"工作";
  }
  if (index == 1) {
    return L"文档";
  }
  return L"页" + std::to_wstring(index + 1);
}

void PageBar::AttachToDesktopLayer() {
  if (!hwnd_) {
    return;
  }
  // Keepalive Raise is SWP_NOREDRAW and skips no-op restacks.
  if (!AttachOverlayToDesktop(hwnd_, true)) {
    ForceAttachOverlayToDesktop(hwnd_, true);
  }
  RaiseOverlayInDesktopBand(hwnd_);
}

int PageBar::HitTest(int x, int y) const {
  const int card_m = CardMargin();
  const int pad_x = PadX();
  const int full_w = card_m + pad_x * 2 + chip_w_;
  if (x < 0 || x >= full_w) {
    return -1;
  }
  for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
    const int top = SlotTop(i) + (slot_h_ - chip_h_) / 2;
    if (y >= top && y < top + chip_h_) {
      int min_x = card_m;
      if (chrome_style_ == ChromeStyle::Tabs) {
        const int pop = Scaled(kTabsPopMargin, font_scale_);
        min_x = (std::max)(0, card_m + pad_x - pop);
      }
      if (x >= min_x) {
        return i;
      }
      return -1;
    }
  }
  return -1;
}

void PageBar::ReleaseCaptureSelf() {
  if (!hwnd_ || GetCapture() != hwnd_) {
    return;
  }
  self_releasing_capture_ = true;
  ReleaseCapture();
  self_releasing_capture_ = false;
}

void PageBar::ActivateSlot(int index) {
  if (index < 0 || index >= static_cast<int>(slots_.size())) {
    return;
  }
  const Slot& s = slots_[static_cast<size_t>(index)];
  if (s.kind == SlotKind::Page) {
    if (on_page_) {
      on_page_(s.page_index);
    }
    return;
  }
  if (s.kind == SlotKind::Folder) {
    if (on_folder_) {
      on_folder_(s.folder_path);
    }
    return;
  }
  if (on_tool_) {
    on_tool_(s.tool_id);
  }
}

// R5: page-bar right-click menu. Pages 0/1 are the locked system pages
// (Python is_locked_page_id: page_id in {SYSTEM_WORK_PAGE_ID=0,
// SYSTEM_DOCS_PAGE_ID=1}) — delete/rename are disabled for them.
void PageBar::ShowPageContextMenu(int page_index) {
  if (page_index < 0) {
    return;
  }
  const bool locked = PageLockedAt(page_index);
  enum { CmdCreateFence = 1, CmdRename, CmdDelete, CmdNote, CmdToggleLock,
         CmdMoveBase = 100 };
  HMENU menu = CreatePopupMenu();
  // P0-11: locked system pages still allow create / rename / move — only the
  // page delete is gated (Python is_locked_page_id).
  AppendMenuW(menu, MF_STRING, CmdCreateFence, L"新建分区");
  AppendMenuW(menu, MF_STRING, CmdRename, L"重命名页面");
  // P1-16: "移动分区到该页" — list every fence, move the chosen one here.
  HMENU move_menu = CreatePopupMenu();
  int move_count = 0;
  for (size_t i = 0; i < fence_titles_.size(); ++i) {
    std::wstring label = fence_titles_[i];
    if (label.empty()) {
      label = L"分区 " + std::to_wstring(i + 1);
    }
    AppendMenuW(move_menu, MF_STRING, CmdMoveBase + static_cast<int>(i),
                label.c_str());
    ++move_count;
  }
  if (move_count > 0) {
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(move_menu),
                L"移动分区到该页");
  } else {
    DestroyMenu(move_menu);
  }
  AppendMenuW(menu, MF_STRING | (locked ? MF_GRAYED : 0), CmdDelete,
              L"删除页面");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, CmdToggleLock, locked ? L"解锁页面" : L"锁定页面");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, CmdNote, L"打开记事本");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  HMENU color_menu = CreatePopupMenu();
  enum { CmdColorBase = 300 };
  const auto all_styles = AllFenceStyles();
  for (size_t i = 0; i < all_styles.size(); ++i) {
    AppendMenuW(color_menu, MF_STRING, static_cast<UINT_PTR>(CmdColorBase + i),
                all_styles[i]->name);
  }
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(color_menu), L"页签颜色");
  POINT pt{};
  GetCursorPos(&pt);
  KillTimer(hwnd_, kTimerCollapseDelay);
  // Desktop-band chrome: no SetForegroundWindow — keeps page bar under apps.
  int cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(hwnd_);
    cmd = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0,
        hwnd_, nullptr);
  }
  DestroyMenu(menu);
  PostMessageW(hwnd_, WM_NULL, 0, 0);
  if (hwnd_ && IsWindow(hwnd_)) {
    POINT cur{};
    RECT wrc{};
    if (GetCursorPos(&cur) && GetWindowRect(hwnd_, &wrc) &&
        !PtInRect(&wrc, cur)) {
      SetTimer(hwnd_, kTimerCollapseDelay, kCollapseDelayMs, nullptr);
    }
  }
  if (cmd >= CmdColorBase && cmd < CmdColorBase + static_cast<int>(all_styles.size())) {
    const size_t idx = static_cast<size_t>(cmd - CmdColorBase);
    if (on_set_style_) {
      on_set_style_(all_styles[idx]->id);
    }
    return;
  }
  if (cmd >= CmdMoveBase) {
    const int fence = cmd - CmdMoveBase;
    if (on_move_fence_to_page_ && fence >= 0 &&
        fence < static_cast<int>(fence_titles_.size())) {
      on_move_fence_to_page_(page_index, fence);
    }
    return;
  }
  if (cmd == CmdCreateFence) {
    if (on_create_fence_) {
      on_create_fence_(page_index);
    }
  } else if (cmd == CmdRename) {
    if (on_rename_page_at_) {
      on_rename_page_at_(page_index);
    } else if (on_rename_page_) {
      on_rename_page_();
    }
  } else if (cmd == CmdDelete && !locked) {
    if (on_delete_page_) {
      on_delete_page_(page_index);
    }
  } else if (cmd == CmdToggleLock) {
    if (on_toggle_page_lock_) {
      on_toggle_page_lock_(page_index);
    }
  } else if (cmd == CmdNote) {
    if (on_tool_) {
      on_tool_(L"note");
    }
  }
}

LRESULT CALLBACK PageBar::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                  LPARAM lparam) {
  PageBar* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<PageBar*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<PageBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT PageBar::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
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
    if (!IsFloatStyle()) {
      POINT client = pt;
      ScreenToClient(hwnd_, &client);
      if (HitTest(client.x, client.y) < 0) {
        return HTTRANSPARENT;
      }
    }
    return HTCLIENT;
  }
  if (msg == WM_DPICHANGED) {
    if (dragging_) {
      return 0;
    }
    const int dpi = HIWORD(wparam);
    ScaleForDpi(0, dpi > 0 ? dpi : SystemDpi());
    return 0;
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd_, &ps);
      EndPaint(hwnd_, &ps);
      Paint(nullptr);
      return 0;
    }
    case WM_TIMER:
      if (wparam == kTimerExpand) {
        TickExpandAnim();
        return 0;
      }
      if (wparam == kTimerCollapseDelay) {
        KillTimer(hwnd_, kTimerCollapseDelay);
        if (!dragging_) {
          SetExpandTarget(0.f);
        }
        return 0;
      }
      break;
    case WM_LBUTTONDOWN: {
      press_pt_ = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      POINT screen = press_pt_;
      ClientToScreen(hwnd_, &screen);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      drag_grab_.x = screen.x - rc.left;
      drag_grab_.y = screen.y - rc.top;
      dragging_ = true;
      drag_moved_ = false;
      SetExpandTarget(1.f);
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE: {
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      if (!(wparam & MK_LBUTTON) || !dragging_) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd_;
        TrackMouseEvent(&tme);
        KillTimer(hwnd_, kTimerCollapseDelay);
        SetExpandTarget(1.f);
        const int hit = HitTest(x, y);
        if (hit != hover_index_) {
          hover_index_ = hit;
          Paint(nullptr);
          UpdateHoverTip(hit);
        } else if (hit >= 0 && tip_ && expand_t_ <= 0.45f) {
          POINT pt{};
          GetCursorPos(&pt);
          SendMessageW(tip_, TTM_TRACKPOSITION, 0,
                       MAKELPARAM(pt.x - 12, pt.y + 16));
        }
        return 0;
      }
      if (!drag_moved_ &&
          abs(x - press_pt_.x) < kDragThreshold &&
          abs(y - press_pt_.y) < kDragThreshold) {
        return 0;
      }
      drag_moved_ = true;
      POINT screen{};
      GetCursorPos(&screen);
      // Follow the monitor under the pointer while dragging (multi-display).
      const RECT work = WorkAreaAtPoint(screen);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      const int h = rc.bottom - rc.top;
      int ny = screen.y - drag_grab_.y;
      ny = (std::max)(static_cast<int>(work.top),
                     (std::min)(ny, static_cast<int>(work.bottom) - h));
      // Keep X locked to the (expanded) right-edge seat while dragging.
      const int nx =
          static_cast<int>(work.right) - VisibleWidth() - kEdgeMargin;
      MoveOverlayScreen(hwnd_, nx, ny);
      return 0;
    }
    case WM_MOUSELEAVE:
      if (hover_index_ >= 0) {
        hover_index_ = -1;
        Paint(nullptr);
        UpdateHoverTip(-1);
      }
      if (!dragging_) {
        SetTimer(hwnd_, kTimerCollapseDelay, kCollapseDelayMs, nullptr);
      }
      return 0;
    case WM_LBUTTONUP: {
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      const bool was_dragging = dragging_;
      const bool was_moved = drag_moved_;
      dragging_ = false;
      drag_moved_ = false;
      if (was_dragging && was_moved) {
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        DockToRightEdge(rc.top);
        AttachToDesktopLayer();
        SetTimer(hwnd_, kTimerCollapseDelay, kCollapseDelayMs, nullptr);
        ReleaseCaptureSelf();
        return 0;
      }
      const int hit = HitTest(x, y);
      ActivateSlot(hit);
      ReleaseCaptureSelf();
      return 0;
    }
    case WM_RBUTTONUP: {
      SetExpandTarget(1.f);
      const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit >= 0 && hit < static_cast<int>(slots_.size()) &&
          slots_[static_cast<size_t>(hit)].kind == SlotKind::Page) {
        ShowPageContextMenu(slots_[static_cast<size_t>(hit)].page_index);
      }
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (!self_releasing_capture_ && reinterpret_cast<HWND>(lparam) != hwnd_ &&
          dragging_) {
        dragging_ = false;
        drag_moved_ = false;
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        DockToRightEdge(rc.top);
        AttachToDesktopLayer();
        SetTimer(hwnd_, kTimerCollapseDelay, kCollapseDelayMs, nullptr);
      }
      return 0;
    case WM_DESTROY:
      KillTimer(hwnd_, kTimerExpand);
      KillTimer(hwnd_, kTimerCollapseDelay);
      tip_ = nullptr;
      ReleaseLayerBuffer();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void PageBar::EnsureFonts() {
  // Fonts depend only on font_scale_ (not the per-frame expand ease), so keep
  // them across animation frames and rebuild only when the scale changes.
  if (font_on_ && std::fabs(fonts_scale_ - font_scale_) < 0.001f) {
    return;
  }
  delete font_on_;
  delete font_page_;
  delete font_util_;
  delete font_family_;
  font_on_ = font_page_ = font_util_ = nullptr;
  font_family_ = nullptr;

  Gdiplus::FontFamily family(L"Microsoft YaHei UI");
  const Gdiplus::FontFamily* face =
      family.IsAvailable() ? &family : Gdiplus::FontFamily::GenericSansSerif();
  font_family_ = face->Clone();
  const float em_on = std::round(13.f * font_scale_);
  const float em_page = std::round(12.5f * font_scale_);
  const float em_util = std::round(12.f * font_scale_);
  font_on_ = new Gdiplus::Font(font_family_, em_on, Gdiplus::FontStyleBold,
                               Gdiplus::UnitPixel);
  font_page_ = new Gdiplus::Font(font_family_, em_page, Gdiplus::FontStyleRegular,
                                 Gdiplus::UnitPixel);
  font_util_ = new Gdiplus::Font(font_family_, em_util,
                                 Gdiplus::FontStyleRegular,
                                 Gdiplus::UnitPixel);
  fonts_scale_ = font_scale_;
}

void PageBar::Paint(HDC) {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  if (slots_.empty()) {
    RebuildSlots();
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  EnsureGdiplus();
  if (!EnsureLayerBuffer(w, h)) {
    return;
  }
  HDC mem = layer_dc_;
  void* bits = layer_bits_;
  std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4);

  {
    Gdiplus::Graphics g(mem);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetTextContrast(4);

    EnsureFonts();
    if (!fmt_) {
      fmt_ = new Gdiplus::StringFormat();
      // Slightly centered in the chip (WeChat/dock feel); lock/rail keep side insets.
      fmt_->SetAlignment(Gdiplus::StringAlignmentCenter);
      fmt_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
      fmt_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
      fmt_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    }

    const BYTE ar = GetRValue(accent_);
    const BYTE ag = GetGValue(accent_);
    const BYTE ab = GetBValue(accent_);
    const BYTE br = GetRValue(bg_);
    const BYTE bg = GetGValue(bg_);
    const BYTE bb = GetBValue(bg_);
    const bool is_light = (br * 299 + bg * 587 + bb * 114) / 1000 > 180;
    // Clip off-workarea overhang to transparent (alpha=0) so collapsed state
    // never intrudes into a right-docked taskbar or right secondary monitor.
    const int clip_w = (std::min)(w, VisibleWidth() + kEdgeMargin);
    g.SetClip(Gdiplus::Rect(0, 0, (std::max)(1, clip_w), h));
    const int pad_x = PadX();
    const int card_m = CardMargin();
    const bool float_style = IsFloatStyle();

    auto add_round_rect = [](Gdiplus::GraphicsPath* p, float x, float y,
                             float rw, float rh, float rad) {
      if (!p) {
        return;
      }
      p->Reset();
      const float d = rad * 2.f;
      p->AddArc(x, y, d, d, 180, 90);
      p->AddArc(x + rw - d, y, d, d, 270, 90);
      p->AddArc(x + rw - d, y + rh - d, d, d, 0, 90);
      p->AddArc(x, y + rh - d, d, d, 90, 90);
      p->CloseFigure();
    };

    if (float_style) {
      const int full_w = (std::max)(w, CardMargin() + PadX() * 2 + chip_w_);
      const float card_x = static_cast<float>(card_m);
      const float card_y = 1.f;
      const float card_w = static_cast<float>(full_w - card_m - 1);
      const float card_h = static_cast<float>((std::max)(2, h - 2));
      const float card_rad =
          (std::min)(16.5f * font_scale_, (std::min)(card_w, card_h) * 0.28f);

      if (!IsLiquidGlass()) {
        Gdiplus::GraphicsPath shade;
        for (int s = 3; s >= 1; --s) {
          const float o = static_cast<float>(s) * 1.4f;
          add_round_rect(&shade, card_x - o * 0.2f, card_y + o * 0.55f,
                         card_w + o * 0.35f, card_h + o * 0.25f,
                         card_rad + o * 0.15f);
          Gdiplus::SolidBrush brush(
              Gdiplus::Color(static_cast<BYTE>(10 + s * 8), 34, 48, 62));
          g.FillPath(&brush, &shade);
        }
      } else {
        // Pure Liquid Glass: subtle ambient white outer glow (zero dark shade)
        Gdiplus::GraphicsPath glow_path;
        add_round_rect(&glow_path, card_x - 1.f, card_y - 0.5f,
                       card_w + 2.f, card_h + 1.f, card_rad + 1.f);
        Gdiplus::SolidBrush glow_b(Gdiplus::Color(16, 255, 255, 255));
        g.FillPath(&glow_b, &glow_path);
      }

      Gdiplus::GraphicsPath card;
      add_round_rect(&card, card_x, card_y, card_w, card_h, card_rad);
      auto clamp_b = [](int v) -> BYTE { return static_cast<BYTE>((std::max)(0, (std::min)(255, v))); };

      if (IsLiquidGlass()) {
        // Pure Crystal Liquid Glass: completely transparent (100% shows wallpaper without dark tint)
        Gdiplus::Color card_top(16, 255, 255, 255);
        Gdiplus::Color card_bot(5, 255, 255, 255);
        Gdiplus::LinearGradientBrush fill(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x, card_y + card_h),
            card_top, card_bot);
        g.FillPath(&fill, &card);

        // Specular gloss sheen across the top-left curve
        const float sheen_h = (std::min)(card_h * 0.38f, 95.f * font_scale_);
        const Gdiplus::GraphicsState clip_state = g.Save();
        g.SetClip(&card, Gdiplus::CombineModeIntersect);
        Gdiplus::LinearGradientBrush sheen(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x + card_w * 0.35f, card_y + sheen_h),
            Gdiplus::Color(42, 255, 255, 255),
            Gdiplus::Color(0, 255, 255, 255));
        g.FillRectangle(&sheen, card_x, card_y, card_w, sheen_h);
        g.Restore(clip_state);

        // 4 段对角线双镜面高光描边（左上主高光 + 右下二次反光）
        Gdiplus::LinearGradientBrush rim_b(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x + card_w, card_y + card_h),
            Gdiplus::Color(220, 255, 255, 255),
            Gdiplus::Color(115, 255, 255, 255));
        Gdiplus::Color rim_colors[4] = {
            Gdiplus::Color(225, 255, 255, 255),
            Gdiplus::Color(68, 255, 255, 255),
            Gdiplus::Color(42, 255, 255, 255),
            Gdiplus::Color(125, 255, 255, 255),
        };
        Gdiplus::REAL rim_pos[4] = {0.0f, 0.36f, 0.72f, 1.0f};
        rim_b.SetInterpolationColors(rim_colors, rim_pos, 4);
        Gdiplus::Pen rim(&rim_b, 1.25f);
        g.DrawPath(&rim, &card);

        // 1px 内折射高光边
        Gdiplus::GraphicsPath inner_card;
        add_round_rect(&inner_card, card_x + 1.f, card_y + 1.f, card_w - 2.f, card_h - 2.f,
                       (std::max)(1.f, card_rad - 1.f));
        Gdiplus::LinearGradientBrush inner_b(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x, card_y + card_h),
            Gdiplus::Color(48, 255, 255, 255),
            Gdiplus::Color(14, 255, 255, 255));
        Gdiplus::Pen inner_rim(&inner_b, 1.0f);
        g.DrawPath(&inner_rim, &inner_card);
      } else {
        // 液态磨砂玻璃浮卡：轻盈通透底色 + 顶部光泽 + 4 段双镜面高光描边
        Gdiplus::Color card_top = is_light
            ? Gdiplus::Color(218, 252, 253, 255)
            : Gdiplus::Color(186, clamp_b(br + 12), clamp_b(bg + 12), clamp_b(bb + 16));
        Gdiplus::Color card_bot = is_light
            ? Gdiplus::Color(232, 240, 244, 250)
            : Gdiplus::Color(204, clamp_b(br - 2), clamp_b(bg - 2), clamp_b(bb));
        Gdiplus::LinearGradientBrush fill(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x, card_y + card_h),
            card_top, card_bot);
        g.FillPath(&fill, &card);

        const float sheen_h = (std::min)(card_h * 0.32f, 84.f * font_scale_);
        const Gdiplus::GraphicsState clip_state = g.Save();
        g.SetClip(&card, Gdiplus::CombineModeIntersect);
        Gdiplus::LinearGradientBrush sheen(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x + card_w * 0.3f, card_y + sheen_h),
            Gdiplus::Color(is_light ? 42 : 24, 255, 255, 255),
            Gdiplus::Color(0, 255, 255, 255));
        g.FillRectangle(&sheen, card_x, card_y, card_w, sheen_h);
        g.Restore(clip_state);

        Gdiplus::LinearGradientBrush rim_b(
            Gdiplus::PointF(card_x, card_y),
            Gdiplus::PointF(card_x + card_w, card_y + card_h),
            is_light ? Gdiplus::Color(92, 255, 255, 255)
                     : Gdiplus::Color(112, 255, 255, 255),
            is_light ? Gdiplus::Color(48, 34, 48, 62)
                     : Gdiplus::Color(58, 255, 255, 255));
        Gdiplus::Color rim_colors[4] = {
            is_light ? Gdiplus::Color(120, 255, 255, 255) : Gdiplus::Color(122, 255, 255, 255),
            is_light ? Gdiplus::Color(42, 34, 48, 62)     : Gdiplus::Color(36, 255, 255, 255),
            is_light ? Gdiplus::Color(28, 34, 48, 62)     : Gdiplus::Color(22, 255, 255, 255),
            is_light ? Gdiplus::Color(62, 34, 48, 62)     : Gdiplus::Color(66, 255, 255, 255),
        };
        Gdiplus::REAL rim_pos[4] = {0.0f, 0.38f, 0.74f, 1.0f};
        rim_b.SetInterpolationColors(rim_colors, rim_pos, 4);
        Gdiplus::Pen rim(&rim_b, 1.05f);
        g.DrawPath(&rim, &card);
      }
      if (expand_t_ < 0.50f) {
        // Refined slim rounded handle along the collapsed edge
        const float handle_fade = 1.f - expand_t_ / 0.50f;
        const float hw = (std::max)(2.5f, 2.8f * font_scale_);
        const float hh = (std::min)(card_h * 0.42f, 36.f * font_scale_);
        const float hx = card_x + 2.5f * font_scale_;
        const float hy = card_y + (card_h - hh) * 0.5f;
        Gdiplus::GraphicsPath hp;
        add_round_rect(&hp, hx, hy, hw, hh, hw * 0.5f);
        const BYTE ha = static_cast<BYTE>((IsLiquidGlass() ? 185.f : 155.f) * handle_fade);
        Gdiplus::SolidBrush hb(
            IsLiquidGlass() ? Gdiplus::Color(ha, 255, 255, 255)
                            : Gdiplus::Color(ha, ar, ag, ab));
        g.FillPath(&hb, &hp);
      }



      const int first_util = FirstUtilityIndex();
      if (first_util > 0 && expand_t_ > 0.35f) {
        const float dy =
            static_cast<float>(SlotTop(first_util)) - SeparatorGap() * 0.5f;
        Gdiplus::Pen sep(
            IsLiquidGlass() ? Gdiplus::Color(45, 255, 255, 255)
                            : (is_light ? Gdiplus::Color(48, 100, 116, 139)
                                        : Gdiplus::Color(55, 148, 163, 184)),
            1.f);
        g.DrawLine(&sep, card_x + pad_x * 0.7f, dy,
                   card_x + card_w - pad_x * 0.7f, dy);
      }
    }

    auto draw_slot_icon = [&](const Slot& s, float ix, float iy, float isz,
                              const Gdiplus::Color& ic, bool active_slot) {
      const float sw = (std::max)(1.15f, 1.25f * font_scale_);
      Gdiplus::Pen pen(ic, sw);
      pen.SetLineJoin(Gdiplus::LineJoinRound);
      pen.SetStartCap(Gdiplus::LineCapRound);
      pen.SetEndCap(Gdiplus::LineCapRound);
      Gdiplus::SolidBrush fill_b(ic);

      if (s.kind == SlotKind::Page) {
        // Layered page glyph with subtle accent fill when active
        const float r = 2.2f * font_scale_;
        Gdiplus::GraphicsPath p;
        add_round_rect(&p, ix + 0.8f * font_scale_, iy + 0.8f * font_scale_,
                       isz - 1.6f * font_scale_, isz - 1.6f * font_scale_, r);
        if (active_slot) {
          Gdiplus::SolidBrush soft_b(
              Gdiplus::Color(static_cast<BYTE>(ic.GetA() / 5), ic.GetR(),
                             ic.GetG(), ic.GetB()));
          g.FillPath(&soft_b, &p);
        }
        g.DrawPath(&pen, &p);
        const float mid_y = iy + isz * 0.38f;
        g.DrawLine(&pen, ix + 1.2f * font_scale_, mid_y,
                   ix + isz - 1.2f * font_scale_, mid_y);
      } else if (s.kind == SlotKind::Folder) {
        // Folder tab + body outline
        const float x0 = ix + 0.5f * font_scale_;
        const float y0 = iy + 1.8f * font_scale_;
        const float fw = isz - 1.0f * font_scale_;
        const float fh = isz - 3.0f * font_scale_;
        Gdiplus::GraphicsPath fp;
        fp.AddLine(x0, y0 + 1.8f * font_scale_, x0, y0 + fh);
        fp.AddLine(x0, y0 + fh, x0 + fw, y0 + fh);
        fp.AddLine(x0 + fw, y0 + fh, x0 + fw, y0 + 1.8f * font_scale_);
        fp.AddLine(x0 + fw, y0 + 1.8f * font_scale_, x0 + fw * 0.48f,
                   y0 + 1.8f * font_scale_);
        fp.AddLine(x0 + fw * 0.48f, y0 + 1.8f * font_scale_, x0 + fw * 0.36f,
                   y0);
        fp.AddLine(x0 + fw * 0.36f, y0, x0, y0);
        fp.CloseFigure();
        g.DrawPath(&pen, &fp);
      } else if (s.tool_id == L"todo") {
        // Rounded checkbox with check mark
        Gdiplus::GraphicsPath box;
        add_round_rect(&box, ix + 0.8f * font_scale_, iy + 0.8f * font_scale_,
                       isz - 1.6f * font_scale_, isz - 1.6f * font_scale_,
                       2.2f * font_scale_);
        g.DrawPath(&pen, &box);
        Gdiplus::PointF pts[3] = {
            {ix + isz * 0.27f, iy + isz * 0.52f},
            {ix + isz * 0.45f, iy + isz * 0.70f},
            {ix + isz * 0.74f, iy + isz * 0.33f},
        };
        g.DrawLines(&pen, pts, 3);
      } else if (s.tool_id == L"calculator") {
        Gdiplus::GraphicsPath box;
        add_round_rect(&box, ix + 1.0f * font_scale_, iy + 0.6f * font_scale_,
                       isz - 2.0f * font_scale_, isz - 1.2f * font_scale_,
                       2.0f * font_scale_);
        g.DrawPath(&pen, &box);
        g.DrawLine(&pen, ix + 2.6f * font_scale_, iy + isz * 0.38f,
                   ix + isz - 2.6f * font_scale_, iy + isz * 0.38f);
        const float dot = (std::max)(1.3f, 1.4f * font_scale_);
        g.FillEllipse(&fill_b, ix + isz * 0.30f, iy + isz * 0.55f, dot, dot);
        g.FillEllipse(&fill_b, ix + isz * 0.60f, iy + isz * 0.55f, dot, dot);
        g.FillEllipse(&fill_b, ix + isz * 0.30f, iy + isz * 0.75f, dot, dot);
        g.FillEllipse(&fill_b, ix + isz * 0.60f, iy + isz * 0.75f, dot, dot);
      } else if (s.tool_id == L"totp") {
        // 盾牌轮廓 + 对勾：表示身份验证器
        Gdiplus::GraphicsPath shield;
        const float cx = ix + isz * 0.5f;
        const float top = iy + 0.9f * font_scale_;
        const float bot = iy + isz - 0.5f * font_scale_;
        const float half = isz * 0.34f;
        shield.StartFigure();
        shield.AddLine(cx, top, cx + half, top + isz * 0.18f);
        shield.AddLine(cx + half, top + isz * 0.18f, cx + half, iy + isz * 0.58f);
        shield.AddBezier(cx + half, iy + isz * 0.58f, cx + half,
                         iy + isz * 0.78f, cx + half * 0.4f, bot, cx, bot);
        shield.AddBezier(cx, bot, cx - half * 0.4f, bot, cx - half,
                         iy + isz * 0.78f, cx - half, iy + isz * 0.58f);
        shield.AddLine(cx - half, iy + isz * 0.58f, cx - half,
                       top + isz * 0.18f);
        shield.CloseFigure();
        g.DrawPath(&pen, &shield);
        Gdiplus::PointF check[3] = {
            {cx - isz * 0.16f, iy + isz * 0.50f},
            {cx - isz * 0.03f, iy + isz * 0.63f},
            {cx + isz * 0.18f, iy + isz * 0.38f},
        };
        g.DrawLines(&pen, check, 3);
      } else if (s.tool_id == L"record") {
        // Microphone capsule + stand
        Gdiplus::GraphicsPath cap;
        const float mw = isz * 0.42f;
        const float mh = isz * 0.56f;
        const float mx = ix + (isz - mw) * 0.5f;
        const float my = iy + 0.6f * font_scale_;
        add_round_rect(&cap, mx, my, mw, mh, mw * 0.5f);
        g.DrawPath(&pen, &cap);
        g.DrawArc(&pen,
                  Gdiplus::RectF(ix + isz * 0.18f, iy + isz * 0.25f,
                                 isz * 0.64f, isz * 0.54f),
                  0.f, 180.f);
        g.DrawLine(&pen, ix + isz * 0.5f, iy + isz * 0.79f, ix + isz * 0.5f,
                   iy + isz - 0.6f * font_scale_);
      } else {
        // Note / Minutes: document card with two ruled lines
        Gdiplus::GraphicsPath doc;
        add_round_rect(&doc, ix + 1.0f * font_scale_, iy + 0.6f * font_scale_,
                       isz - 2.0f * font_scale_, isz - 1.2f * font_scale_,
                       2.0f * font_scale_);
        g.DrawPath(&pen, &doc);
        g.DrawLine(&pen, ix + 2.8f * font_scale_, iy + isz * 0.38f,
                   ix + isz - 2.8f * font_scale_, iy + isz * 0.38f);
        g.DrawLine(&pen, ix + 2.8f * font_scale_, iy + isz * 0.64f,
                   ix + isz * 0.65f, iy + isz * 0.64f);
      }
    };

    Gdiplus::StringFormat cfmt;
    cfmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    cfmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    cfmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
      const Slot& s = slots_[static_cast<size_t>(i)];
      const bool on = s.kind == SlotKind::Page && s.page_index == page_;
      const bool hover = (i == hover_index_);
      const bool utility =
          s.kind == SlotKind::Folder || s.kind == SlotKind::Tool;
      const bool locked =
          s.kind == SlotKind::Page && PageLockedAt(s.page_index);

      const float cx = static_cast<float>(card_m + pad_x);
      const float cy = static_cast<float>(
          SlotTop(i) + (slot_h_ - chip_h_) / 2);
      const float bw = static_cast<float>(chip_w_);
      const float bh = static_cast<float>(chip_h_);

      if (float_style) {
        // Collapsed peek dots along the left nose so current page & total pages are always clear
        if (expand_t_ < 0.38f && s.kind == SlotKind::Page) {
          const float peek_alpha = (1.f - expand_t_ / 0.38f);
          const float dot_w = (std::max)(3.f, 3.2f * font_scale_);
          const float dot_h = on ? (std::max)(10.f, 12.f * font_scale_)
                                 : (std::max)(3.5f, 4.f * font_scale_);
          const float dot_x = static_cast<float>(card_m) + 5.5f * font_scale_;
          const float dot_y = cy + (bh - dot_h) * 0.5f;
          Gdiplus::GraphicsPath dp;
          add_round_rect(&dp, dot_x, dot_y, dot_w, dot_h, dot_w * 0.5f);
          const BYTE da = static_cast<BYTE>((on ? 245.f : 115.f) * peek_alpha);
          Gdiplus::SolidBrush db(
              IsLiquidGlass()
                  ? (on ? Gdiplus::Color(da, 255, 255, 255)
                        : Gdiplus::Color(static_cast<BYTE>(da * 0.65f), 255, 255, 255))
                  : (on ? Gdiplus::Color(da, ar, ag, ab)
                        : (is_light ? Gdiplus::Color(da, 100, 116, 139)
                                    : Gdiplus::Color(da, 148, 163, 184))));
          g.FillPath(&db, &dp);
        }

        const float rad = (std::min)(11.f * font_scale_, bh * 0.48f);
        Gdiplus::Color fill_c;
        if (IsLiquidGlass()) {
          if (on) {
            // Active: luminous semi-transparent frosted pill
            fill_c = Gdiplus::Color(52, 255, 255, 255);
          } else if (hover) {
            // Hover: frosted white glass pill (100% matches user reference image!)
            fill_c = Gdiplus::Color(36, 255, 255, 255);
          } else {
            // Normal: 100% transparent! No background color at all
            fill_c = Gdiplus::Color(0, 0, 0, 0);
          }
        } else if (on) {
          fill_c = is_light
                       ? Gdiplus::Color(245, MixChannel(238, ar, 0.14f),
                                        MixChannel(244, ag, 0.14f),
                                        MixChannel(255, ab, 0.16f))
                       : Gdiplus::Color(168, MixChannel(40, ar, 0.34f),
                                        MixChannel(50, ag, 0.34f),
                                        MixChannel(68, ab, 0.36f));
        } else if (hover) {
          fill_c = is_light
                       ? Gdiplus::Color(22, 34, 48, 62)
                       : Gdiplus::Color(32, 255, 255, 255);
        } else {
          fill_c = Gdiplus::Color(0, 0, 0, 0);
        }
        Gdiplus::GraphicsPath row;
        add_round_rect(&row, cx, cy, bw, bh, rad);
        if (fill_c.GetA() > 0) {
          Gdiplus::SolidBrush body(fill_c);
          g.FillPath(&body, &row);
        }
        if (IsLiquidGlass()) {
          if (on) {
            Gdiplus::Pen rim(Gdiplus::Color(160, 255, 255, 255), 1.0f);
            g.DrawPath(&rim, &row);
          } else if (hover) {
            Gdiplus::Pen rim(Gdiplus::Color(95, 255, 255, 255), 1.0f);
            g.DrawPath(&rim, &row);
          }
        } else if (on) {
          Gdiplus::Pen rim(
              is_light ? Gdiplus::Color(55, ar, ag, ab)
                       : Gdiplus::Color(52, 255, 255, 255),
              1.f);
          g.DrawPath(&rim, &row);
        }
        if (on) {
          const float rail_w = (std::max)(2.5f, std::round(3.f * font_scale_));
          const float rail_h = (std::max)(11.f, std::round(15.f * font_scale_));
          Gdiplus::GraphicsPath rail_p;
          add_round_rect(&rail_p, cx + 4.f * font_scale_,
                         cy + (bh - rail_h) * 0.5f, rail_w, rail_h,
                         rail_w * 0.5f);
          Gdiplus::SolidBrush rail(
              IsLiquidGlass() ? Gdiplus::Color(245, 255, 255, 255)
                              : Gdiplus::Color(245, ar, ag, ab));
          g.FillPath(&rail, &rail_p);
        }
        const float icon_sz = std::round(12.5f * font_scale_);
        const float rail_reserve =
            on ? std::round(9.f * font_scale_) : std::round(6.f * font_scale_);
        const float icon_x = cx + rail_reserve;
        const float icon_y = cy + (bh - icon_sz) * 0.5f;
        const float lock_reserve =
            locked ? std::round(14.f * font_scale_) : 0.f;
        const float side = std::round(6.f * font_scale_);
        const float text_x = icon_x + icon_sz + std::round(5.f * font_scale_);
        const float text_w =
            (cx + bw) - text_x - side - lock_reserve;
        const Gdiplus::Color ink_c = IsLiquidGlass()
            ? (on ? Gdiplus::Color(255, 255, 255, 255)
                  : (utility ? Gdiplus::Color(220, 215, 230, 245)
                             : Gdiplus::Color(255, 255, 255, 255)))
            : (is_light ? (on ? Gdiplus::Color(255, MixChannel(15, ar, 0.55f),
                                            MixChannel(23, ag, 0.55f),
                                            MixChannel(42, ab, 0.55f))
                           : (utility ? Gdiplus::Color(220, 71, 85, 105)
                                      : Gdiplus::Color(255, 26, 35, 50)))
                     : (on ? Gdiplus::Color(255, 255, 255, 255)
                           : (utility ? Gdiplus::Color(210, 148, 163, 184)
                                      : Gdiplus::Color(245, 241, 245, 249))));
        const Gdiplus::Color icon_c = IsLiquidGlass()
            ? Gdiplus::Color(255, 255, 255, 255)
            : (on ? Gdiplus::Color(245, ar, ag, ab)
               : Gdiplus::Color(static_cast<BYTE>(ink_c.GetA() * 0.82f),
                                ink_c.GetR(), ink_c.GetG(), ink_c.GetB()));
        Gdiplus::SolidBrush ink(ink_c);
        const Gdiplus::Font& font =
            on ? *font_on_ : (utility ? *font_util_ : *font_page_);
        if (expand_t_ > 0.32f && text_w > 8.f) {
          draw_slot_icon(s, icon_x, icon_y, icon_sz, icon_c, on);
          if (IsLiquidGlass()) {
            // Subtle ambient text drop shadow to stay super crisp across light/busy wallpapers
            Gdiplus::SolidBrush shadow_ink(Gdiplus::Color(105, 0, 0, 0));
            g.DrawString(s.label.c_str(), -1, &font,
                         Gdiplus::RectF(text_x, cy + 1.f, text_w, bh), fmt_, &shadow_ink);
          }
          g.DrawString(s.label.c_str(), -1, &font,
                       Gdiplus::RectF(text_x, cy, text_w, bh), fmt_, &ink);
        }
        if (locked && expand_t_ > 0.45f) {
          const float lw = std::round(5.5f * font_scale_);
          const float lx = cx + bw - std::round(12.f * font_scale_);
          const float ly = cy + std::round((bh - 8.5f * font_scale_) * 0.5f);
          const Gdiplus::Color lock_c =
              IsLiquidGlass()
                  ? Gdiplus::Color(225, 255, 255, 255)
                  : (is_light ? Gdiplus::Color(180, 71, 85, 105)
                              : Gdiplus::Color(190, 148, 163, 184));
          Gdiplus::Pen shackle(lock_c, (std::max)(1.f, font_scale_));
          g.DrawArc(&shackle,
                    Gdiplus::RectF(lx + font_scale_, ly, lw - 2.f * font_scale_,
                                   3.2f * font_scale_),
                    180.f, 180.f);
          Gdiplus::SolidBrush lock_body(lock_c);
          g.FillRectangle(&lock_body,
                          Gdiplus::RectF(lx, ly + 2.6f * font_scale_, lw,
                                         4.8f * font_scale_));
        }
      } else {
        // Discrete bookmark tabs (flush right edge) — Clean Frosted Pill Tabs
        const float pop_max = static_cast<float>(Scaled(kTabsPopMargin, font_scale_));
        const float e = EaseOutCubic(expand_t_);
        const float pop = on ? (pop_max * (0.38f + 0.62f * e))
                             : (hover ? (std::min)(pop_max * 0.45f, 5.f * font_scale_ * e) : 0.f);
        const float tab_cx = static_cast<float>(card_m + pad_x) - pop;
        const float tab_cy = static_cast<float>(SlotTop(i) + (slot_h_ - chip_h_) / 2);
        const float tab_bw = static_cast<float>(chip_w_) + pop;
        const float tab_bh = static_cast<float>(chip_h_);
        const float rad = (std::min)(12.f * font_scale_, tab_bh * 0.48f);

        auto make_tab_path = [](Gdiplus::GraphicsPath* p, float x, float y,
                                float rw, float rh, float r, bool close_right) {
          p->Reset();
          const float d = r * 2.f;
          p->AddLine(x + rw, y, x + r, y);
          p->AddArc(x, y, d, d, 270.f, -90.f);
          p->AddLine(x, y + r, x, y + rh - r);
          p->AddArc(x, y + rh - d, d, d, 180.f, -90.f);
          p->AddLine(x + r, y + rh, x + rw, y + rh);
          if (close_right) {
            p->CloseFigure();
          }
        };

        // Multi-layer soft ambient drop shadow (disabled for pure liquid glass)
        if (!IsLiquidGlass()) {
          for (int layer = 2; layer >= 1; --layer) {
            const float ox = static_cast<float>(layer) * 0.9f * font_scale_;
            const float oy = static_cast<float>(layer) * 1.1f * font_scale_;
            Gdiplus::GraphicsPath shadow;
            make_tab_path(&shadow, tab_cx - ox * 0.6f, tab_cy + oy,
                          tab_bw + ox * 0.6f, tab_bh, rad + ox * 0.2f, true);
            const BYTE sa = static_cast<BYTE>((on ? 15 : 9) * (3 - layer));
            Gdiplus::SolidBrush shade(Gdiplus::Color(sa, 34, 48, 62));
            g.FillPath(&shade, &shadow);
          }
        } else {
          // Pure white ambient rim glow
          Gdiplus::GraphicsPath glow_path;
          make_tab_path(&glow_path, tab_cx - 0.8f, tab_cy - 0.5f,
                        tab_bw + 0.8f, tab_bh + 1.f, rad + 0.5f, true);
          Gdiplus::SolidBrush glow_b(Gdiplus::Color(14, 255, 255, 255));
          g.FillPath(&glow_b, &glow_path);
        }

        Gdiplus::GraphicsPath path;
        make_tab_path(&path, tab_cx, tab_cy, tab_bw, tab_bh, rad, true);

        Gdiplus::Color top;
        Gdiplus::Color bottom;
        auto clamp_b = [](int v) -> BYTE {
          return static_cast<BYTE>((std::max)(0, (std::min)(255, v)));
        };
        if (IsLiquidGlass()) {
          if (on) {
            // Active tab: semi-transparent crystal white highlight (NO blue solid block)
            top = Gdiplus::Color(52, 255, 255, 255);
            bottom = Gdiplus::Color(28, 255, 255, 255);
          } else if (hover) {
            // Hover tab: frosted white glass pill
            top = Gdiplus::Color(38, 255, 255, 255);
            bottom = Gdiplus::Color(18, 255, 255, 255);
          } else {
            // Normal tab: 100% transparent! Zero background color
            top = Gdiplus::Color(0, 0, 0, 0);
            bottom = Gdiplus::Color(0, 0, 0, 0);
          }
        } else if (is_light) {
          if (on) {
            top = Gdiplus::Color(248, 255, 255, 255);
            bottom = Gdiplus::Color(244, MixChannel(246, ar, 0.10f),
                                    MixChannel(249, ag, 0.10f),
                                    MixChannel(255, ab, 0.12f));
          } else if (hover) {
            top = Gdiplus::Color(228, 255, 255, 255);
            bottom = Gdiplus::Color(220, 246, 249, 254);
          } else {
            top = Gdiplus::Color(186, 250, 252, 255);
            bottom = Gdiplus::Color(176, 242, 246, 252);
          }
        } else {
          if (on) {
            top = Gdiplus::Color(238, MixChannel(clamp_b(br + 24), ar, 0.24f),
                                 MixChannel(clamp_b(bg + 24), ag, 0.24f),
                                 MixChannel(clamp_b(bb + 28), ab, 0.24f));
            bottom = Gdiplus::Color(234, MixChannel(clamp_b(br + 10), ar, 0.16f),
                                    MixChannel(clamp_b(bg + 10), ag, 0.16f),
                                    MixChannel(clamp_b(bb + 14), ab, 0.16f));
          } else if (hover) {
            top = Gdiplus::Color(210, clamp_b(br + 16), clamp_b(bg + 16), clamp_b(bb + 20));
            bottom = Gdiplus::Color(202, clamp_b(br + 6), clamp_b(bg + 6), clamp_b(bb + 10));
          } else {
            top = Gdiplus::Color(168, clamp_b(br + 4), clamp_b(bg + 4), clamp_b(bb + 6));
            bottom = Gdiplus::Color(160, clamp_b(br - 2), clamp_b(bg - 2), clamp_b(bb));
          }
        }
        if (top.GetA() > 0 || bottom.GetA() > 0) {
          Gdiplus::LinearGradientBrush body(
              Gdiplus::PointF(tab_cx, tab_cy),
              Gdiplus::PointF(tab_cx, tab_cy + tab_bh), top, bottom);
          g.FillPath(&body, &path);
        }

        // Open-right border path (no vertical seam along the screen edge)
        Gdiplus::GraphicsPath border_path;
        make_tab_path(&border_path, tab_cx, tab_cy, tab_bw, tab_bh, rad, false);
        if (IsLiquidGlass()) {
          Gdiplus::LinearGradientBrush rim_b(
              Gdiplus::PointF(tab_cx, tab_cy),
              Gdiplus::PointF(tab_cx + tab_bw, tab_cy + tab_bh),
              Gdiplus::Color(on ? 195 : (hover ? 140 : 85), 255, 255, 255),
              Gdiplus::Color(on ? 70 : (hover ? 45 : 25), 255, 255, 255));
          Gdiplus::Pen rim(&rim_b, 1.2f);
          g.DrawPath(&rim, &border_path);
        } else if (on) {
          Gdiplus::Pen rim(
              is_light ? Gdiplus::Color(88, ar, ag, ab)
                       : Gdiplus::Color(86, 255, 255, 255),
              1.05f);
          g.DrawPath(&rim, &border_path);
        } else if (hover) {
          Gdiplus::Pen rim(
              is_light ? Gdiplus::Color(52, 34, 48, 62)
                       : Gdiplus::Color(68, 255, 255, 255),
              1.0f);
          g.DrawPath(&rim, &border_path);
        } else {
          Gdiplus::Pen rim(
              is_light ? Gdiplus::Color(28, 34, 48, 62)
                       : Gdiplus::Color(32, 255, 255, 255),
              1.0f);
          g.DrawPath(&rim, &border_path);
        }

        // Crisp rounded pill indicator on the left of the active tab
        if (on) {
          const float pill_w = (std::max)(2.5f, std::round(3.f * font_scale_));
          const float pill_h = (std::max)(10.f, std::round(14.f * font_scale_));
          const float pill_x = tab_cx + std::round(5.5f * font_scale_);
          const float pill_y = tab_cy + (tab_bh - pill_h) * 0.5f;
          Gdiplus::GraphicsPath pill;
          add_round_rect(&pill, pill_x, pill_y, pill_w, pill_h, pill_w * 0.5f);
          Gdiplus::SolidBrush pill_brush(
              IsLiquidGlass() ? Gdiplus::Color(250, 255, 255, 255)
                              : Gdiplus::Color(250, ar, ag, ab));
          g.FillPath(&pill_brush, &pill);
        }

        // Collapsed peek badge: show page index number or utility mini-icon in the exposed peek tab
        const float peek_fade =
            (std::min)(1.f, (std::max)(0.f, (0.32f - expand_t_) / 0.26f));
        if (peek_fade > 0.05f) {
          const BYTE pa = static_cast<BYTE>((on ? 245.f : 175.f) * peek_fade);
          const Gdiplus::Color peek_c = IsLiquidGlass()
              ? Gdiplus::Color(pa, 255, 255, 255)
              : (on ? Gdiplus::Color(pa, ar, ag, ab)
                    : (is_light ? Gdiplus::Color(pa, 51, 65, 85)
                                : Gdiplus::Color(pa, 203, 213, 225)));
          const float peek_zone_x =
              tab_cx + (on ? std::round(9.f * font_scale_)
                           : std::round(4.f * font_scale_));
          const float peek_zone_w = std::round(14.f * font_scale_);
          if (s.kind == SlotKind::Page) {
            const std::wstring num = std::to_wstring(s.page_index + 1);
            Gdiplus::SolidBrush pb(peek_c);
            const Gdiplus::Font& pfont = on ? *font_on_ : *font_util_;
            g.DrawString(num.c_str(), -1, &pfont,
                         Gdiplus::RectF(peek_zone_x, tab_cy, peek_zone_w, tab_bh),
                         &cfmt, &pb);
          } else {
            const float isz = std::round(10.f * font_scale_);
            draw_slot_icon(s, peek_zone_x + (peek_zone_w - isz) * 0.5f,
                           tab_cy + (tab_bh - isz) * 0.5f, isz, peek_c, on);
          }
        }

        // Expanded state: mini-icon + label + optional lock
        const bool show_lock = locked && expand_t_ > 0.45f && (hover || on);
        const float icon_sz = std::round(12.f * font_scale_);
        const float rail_reserve =
            on ? std::round(11.f * font_scale_) : std::round(7.f * font_scale_);
        const float icon_x = tab_cx + rail_reserve;
        const float icon_y = tab_cy + (tab_bh - icon_sz) * 0.5f;
        const float lock_reserve = show_lock ? std::round(13.f * font_scale_) : 0.f;
        const float side = std::round(6.f * font_scale_);
        const float text_x = icon_x + icon_sz + std::round(4.5f * font_scale_);
        const float text_w = (tab_cx + tab_bw) - text_x - side - lock_reserve;

        const float text_fade = (std::min)(1.f, (std::max)(0.f, (expand_t_ - 0.18f) / 0.62f));
        if (text_w > 8.f && text_fade > 0.05f) {
          const Gdiplus::Font& font =
              on ? *font_on_ : (utility ? *font_util_ : *font_page_);
          const BYTE ink_a = static_cast<BYTE>(255.f * text_fade);
          Gdiplus::Color ink_c;
          if (IsLiquidGlass()) {
            ink_c = Gdiplus::Color(ink_a, 255, 255, 255);
          } else if (is_light) {
            if (on) {
              ink_c = Gdiplus::Color(ink_a, MixChannel(15, ar, 0.55f),
                                     MixChannel(23, ag, 0.55f),
                                     MixChannel(42, ab, 0.55f));
            } else if (hover) {
              ink_c = Gdiplus::Color(ink_a, 34, 48, 62);
            } else if (utility) {
              ink_c = Gdiplus::Color(static_cast<BYTE>(215.f * text_fade), 71, 85, 105);
            } else {
              ink_c = Gdiplus::Color(static_cast<BYTE>(235.f * text_fade), 45, 55, 72);
            }
          } else {
            if (on) {
              ink_c = Gdiplus::Color(ink_a, 255, 255, 255);
            } else if (hover) {
              ink_c = Gdiplus::Color(ink_a, 241, 245, 249);
            } else if (utility) {
              ink_c = Gdiplus::Color(static_cast<BYTE>(200.f * text_fade), 165, 180, 202);
            } else {
              ink_c = Gdiplus::Color(static_cast<BYTE>(225.f * text_fade), 214, 224, 238);
            }
          }
          const Gdiplus::Color icon_c = IsLiquidGlass()
              ? Gdiplus::Color(ink_a, 255, 255, 255)
              : (on ? Gdiplus::Color(ink_a, ar, ag, ab)
                    : Gdiplus::Color(static_cast<BYTE>(ink_c.GetA() * 0.85f),
                                     ink_c.GetR(), ink_c.GetG(), ink_c.GetB()));
          draw_slot_icon(s, icon_x, icon_y, icon_sz, icon_c, on);
          if (IsLiquidGlass()) {
            // Subtle ambient text drop shadow to stay ultra sharp
            Gdiplus::SolidBrush shadow_ink(Gdiplus::Color(static_cast<BYTE>(105.f * text_fade), 0, 0, 0));
            g.DrawString(s.label.c_str(), -1, &font,
                         Gdiplus::RectF(text_x, tab_cy + 1.f, text_w, tab_bh), fmt_, &shadow_ink);
          }
          Gdiplus::SolidBrush ink(ink_c);
          g.DrawString(s.label.c_str(), -1, &font,
                       Gdiplus::RectF(text_x, tab_cy, text_w, tab_bh), fmt_, &ink);
        }

        if (show_lock) {
          const float lw = std::round(6.f * font_scale_);
          const float lh = std::round(4.6f * font_scale_);
          const float lx = tab_cx + tab_bw - std::round(12.f * font_scale_);
          const float ly = tab_cy + (tab_bh - (lh + 3.2f * font_scale_)) * 0.5f;
          const Gdiplus::Color lock_c = IsLiquidGlass()
              ? Gdiplus::Color(static_cast<BYTE>(190.f * text_fade), 255, 255, 255)
              : (on ? Gdiplus::Color(200, ar, ag, ab)
                    : (is_light ? Gdiplus::Color(150, 100, 116, 139)
                                : Gdiplus::Color(160, 165, 180, 202)));
          Gdiplus::Pen shackle(lock_c, (std::max)(1.f, 1.1f * font_scale_));
          g.DrawArc(&shackle,
                    Gdiplus::RectF(lx + 1.f * font_scale_, ly,
                                   lw - 2.f * font_scale_, 3.6f * font_scale_),
                    180.f, 180.f);
          Gdiplus::GraphicsPath body_p;
          add_round_rect(&body_p, lx, ly + 2.8f * font_scale_, lw, lh,
                         1.2f * font_scale_);
          Gdiplus::SolidBrush lock_body(lock_c);
          g.FillPath(&lock_body, &body_p);
        }
      }
    }
  }

  // GDI+ writes straight alpha; ULW needs premultiplied — avoid dark fringes
  // on the mist card rim / soft shadow (same pass as pet Present).
  {
    auto* px = static_cast<BYTE*>(bits);
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < n; ++i) {
      BYTE* p = px + i * 4;
      const unsigned a = p[3];
      if (a == 0) {
        p[0] = p[1] = p[2] = 0;
      } else if (a < 255) {
        if (p[0] > a || p[1] > a || p[2] > a) {
          p[0] = static_cast<BYTE>((p[0] * a) / 255);
          p[1] = static_cast<BYTE>((p[1] * a) / 255);
          p[2] = static_cast<BYTE>((p[2] * a) / 255);
        }
      }
    }
  }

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

void PageBar::ReleaseLayerBuffer() {
  if (layer_dc_ && layer_old_) {
    SelectObject(layer_dc_, layer_old_);
    layer_old_ = nullptr;
  }
  if (layer_dib_) {
    DeleteObject(layer_dib_);
    layer_dib_ = nullptr;
  }
  if (layer_dc_) {
    DeleteDC(layer_dc_);
    layer_dc_ = nullptr;
  }
  layer_bits_ = nullptr;
  layer_buf_w_ = 0;
  layer_buf_h_ = 0;
}

bool PageBar::EnsureLayerBuffer(int w, int h) {
  if (w <= 0 || h <= 0) {
    return false;
  }
  if (layer_dc_ && layer_dib_ && layer_bits_ && layer_buf_w_ == w &&
      layer_buf_h_ == h) {
    return true;
  }
  ReleaseLayerBuffer();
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
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!mem || !dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    if (mem) {
      DeleteDC(mem);
    }
    return false;
  }
  layer_old_ = SelectObject(mem, dib);
  layer_dc_ = mem;
  layer_dib_ = dib;
  layer_bits_ = bits;
  layer_buf_w_ = w;
  layer_buf_h_ = h;
  return true;
}
