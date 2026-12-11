#include "dynamic_island.h"

#include "desktop_dblclick.h"
#include "desktop_shell.h"
#include "display_geom.h"
#include "fence_style.h"
#include "theme_surface.h"

#include <Shellapi.h>
#include <Windowsx.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr wchar_t kIslandClass[] = L"DeskTidyNativeDynamicIsland";
constexpr UINT_PTR kTimerIslandAnim = 9401;
constexpr UINT_PTR kTimerIslandClock = 9402;
constexpr UINT_PTR kTimerIslandCollapse = 9403;

constexpr int kPeekW = 24;
constexpr int kExpandW = 140;
constexpr int kEdgeMargin = 6;
constexpr int kHeaderH = 44;
constexpr int kRowH = 30;
constexpr int kRowGap = 4;
constexpr int kPadX = 10;
constexpr int kPadY = 10;
constexpr int kSepGap = 12;

void EnsureGdiplusIsland() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}

// ---- 预设派生小工具（与 pet_window Dock 的 CrColor/BlendCr 同口径） ----
Gdiplus::Color CrColor(COLORREF cr, BYTE alpha) {
  return Gdiplus::Color(alpha, GetRValue(cr), GetGValue(cr), GetBValue(cr));
}

// a 向 b 混合 t（0=a，1=b）。
Gdiplus::Color BlendCr(COLORREF a, COLORREF b, float t, BYTE alpha) {
  auto ch = [t](int x, int y) {
    return static_cast<BYTE>(x + (y - x) * t + 0.5f);
  };
  return Gdiplus::Color(alpha, ch(GetRValue(a), GetRValue(b)),
                        ch(GetGValue(a), GetGValue(b)),
                        ch(GetBValue(a), GetBValue(b)));
}

// ARGB DWORD（预设 plate/shadow 字段）→ Gdiplus::Color，可覆盖 alpha。
Gdiplus::Color ArgbColor(DWORD argb) {
  return Gdiplus::Color(static_cast<BYTE>(argb >> 24),
                        static_cast<BYTE>(argb >> 16),
                        static_cast<BYTE>(argb >> 8),
                        static_cast<BYTE>(argb));
}

// 强调色底上的文字色：按相对亮度在白/深墨间取对比度高者。深色预设的
// accent 普遍是高亮色（曜石 #82ACF9 等），白字压上去只有 ~2:1，必须
// 用深墨；浅色预设 accent 压深过，白字成立。奶油焦糖居中，深墨略胜。
Gdiplus::Color OnAccentInk(COLORREF accent) {
  auto lum = [](int r, int g, int b) {
    auto f = [](int v) {
      const double s = v / 255.0;
      return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * f(r) + 0.7152 * f(g) + 0.0722 * f(b);
  };
  const double la = lum(GetRValue(accent), GetGValue(accent),
                        GetBValue(accent));
  const double white_ratio = 1.05 / (la + 0.05);
  const double dark_ratio = (la + 0.05) / (lum(31, 46, 61) + 0.05);
  return white_ratio >= dark_ratio ? Gdiplus::Color(255, 255, 255, 255)
                                   : Gdiplus::Color(255, 31, 46, 61);
}

void AddRoundRectPath(Gdiplus::GraphicsPath* p, float x, float y, float w,
                      float h, float r) {
  p->Reset();
  const float rad = (std::min)(r, (std::min)(w, h) * 0.5f);
  const float d = rad * 2.f;
  p->AddArc(x, y, d, d, 180.f, 90.f);
  p->AddArc(x + w - d, y, d, d, 270.f, 90.f);
  p->AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
  p->AddArc(x, y + h - d, d, d, 90.f, 90.f);
  p->CloseFigure();
}

}  // namespace

int DynamicIsland::S(int px) const {
  return MulDiv(px, dpi_ > 0 ? dpi_ : 96, 96);
}

int DynamicIsland::ComputeFullHeight() const {
  const int pages = (std::max)(1, static_cast<int>(page_names_.size()));
  const int pages_h = pages * S(kRowH) + (pages - 1) * S(kRowGap);
  const int folders = static_cast<int>(folders_.size());
  const int folders_h =
      folders > 0 ? (folders * S(kRowH) + (folders - 1) * S(kRowGap)) : 0;
  const int folder_sep = folders > 0 ? S(kSepGap) : 0;
  const int tool_rows = (static_cast<int>(tools_.size()) + 1) / 2;
  const int tools_h =
      tool_rows > 0 ? (tool_rows * S(kRowH) + (tool_rows - 1) * S(kRowGap)) : 0;
  const int tool_sep = tool_rows > 0 ? S(kSepGap) : 0;
  const int desired = S(kPadY) * 2 + S(kHeaderH) + pages_h + folder_sep +
                      folders_h + tool_sep + tools_h;
  const RECT work = PrimaryWorkArea();
  const int max_h =
      (std::max)(S(120), static_cast<int>(work.bottom - work.top) - S(16));
  return (std::min)(desired, max_h);
}

bool DynamicIsland::Create(HINSTANCE instance) {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DynamicIsland::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kIslandClass;
    RegisterClassExW(&wc);
    registered = true;
  }
  const RECT work = PrimaryWorkArea();
  dpi_ = (std::max)(96, DpiAtPoint({work.right - 20, (work.top + work.bottom) / 2}));
  const int w = S(kPeekW);
  const int h = ComputeFullHeight();
  const int x = work.right - w - S(kEdgeMargin);
  int y = anchor_y_ >= 0 ? anchor_y_ : (work.top + ((work.bottom - work.top) - h) / 2);
  y = (std::max)(static_cast<int>(work.top) + S(8),
                 (std::min)(y, static_cast<int>(work.bottom) - h - S(8)));

  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kIslandClass,
      L"DeskTidyIsland", WS_POPUP, x, y, w, h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  return true;
}

void DynamicIsland::Destroy() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerIslandAnim);
    KillTimer(hwnd_, kTimerIslandClock);
    KillTimer(hwnd_, kTimerIslandCollapse);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseLayerBuffer();
}

void DynamicIsland::SetPages(const std::vector<std::wstring>& page_names,
                             int current_page) {
  if (page_names.empty()) {
    page_names_ = {L"工作", L"文档"};
  } else {
    page_names_ = page_names;
  }
  current_page_ = (std::max)(
      0, (std::min)(current_page, static_cast<int>(page_names_.size()) - 1));
  if (hwnd_) {
    UpdateGeometry();
    if (IsWindowVisible(hwnd_)) {
      Present();
    }
  }
}

void DynamicIsland::SetFolders(std::vector<FolderEntry> folders) {
  std::vector<FolderEntry> clean;
  clean.reserve(folders.size());
  for (auto& f : folders) {
    if (f.path.empty()) continue;
    if (f.name.empty()) f.name = L"文件夹";
    clean.push_back(std::move(f));
  }
  bool same = (clean.size() == folders_.size());
  if (same) {
    for (size_t i = 0; i < clean.size(); ++i) {
      if (clean[i].name != folders_[i].name ||
          clean[i].path != folders_[i].path) {
        same = false;
        break;
      }
    }
  }
  if (same) return;
  folders_ = std::move(clean);
  hover_slot_ = -1;
  if (hwnd_) {
    UpdateGeometry();
    if (IsWindowVisible(hwnd_)) {
      Present();
    }
  }
}

void DynamicIsland::SetTools(std::vector<ToolEntry> tools) {
  bool same = (tools.size() == tools_.size());
  if (same) {
    for (size_t i = 0; i < tools.size(); ++i) {
      if (tools[i].id != tools_[i].id || tools[i].label != tools_[i].label) {
        same = false;
        break;
      }
    }
  }
  if (same) return;
  tools_ = std::move(tools);
  hover_slot_ = -1;
  if (hwnd_) {
    UpdateGeometry();
    if (IsWindowVisible(hwnd_)) {
      Present();
    }
  }
}

void DynamicIsland::SetCurrentPage(int current_page) {
  const int clamped = (std::max)(
      0, (std::min)(current_page,
                    (std::max)(0, static_cast<int>(page_names_.size()) - 1)));
  if (current_page_ == clamped) return;
  current_page_ = clamped;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void DynamicIsland::SetFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp =
      preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == preset_fp_) {
    return;
  }
  preset_fp_ = fp;
  // 不做同指针早退（变色龙原地刷新指针不变）：指纹守卫在上方，
  // 色值变了指纹必变。隐藏时不画，SetVisible 显示时 Present()
  // 读的是最新 preset_，不会是旧色。
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void DynamicIsland::SetAnchorY(int y) {
  anchor_y_ = y;
  if (hwnd_) {
    UpdateGeometry();
  }
}

void DynamicIsland::Show() { SetVisible(true); }
void DynamicIsland::Hide() { SetVisible(false); }

void DynamicIsland::SetVisible(bool on) {
  want_visible_ = on;
  if (!hwnd_) return;
  if (!want_visible_) {
    dragging_ = false;
    drag_moved_ = false;
    hover_slot_ = -1;
    if (GetCapture() == hwnd_) {
      ReleaseCapture();
    }
    KillTimer(hwnd_, kTimerIslandAnim);
    KillTimer(hwnd_, kTimerIslandClock);
    KillTimer(hwnd_, kTimerIslandCollapse);
    expand_t_ = 0.f;
    expand_target_ = 0.f;
    ShowWindow(hwnd_, SW_HIDE);
    return;
  }
  UpdateGeometry();
  if (!IsWindowVisible(hwnd_)) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();
  SetTimer(hwnd_, kTimerIslandClock, 15000, nullptr);
  Present();
}

void DynamicIsland::AttachToDesktopLayer() {
  if (!hwnd_) return;
  if (!AttachOverlayToDesktop(hwnd_, want_visible_)) {
    ForceAttachOverlayToDesktop(hwnd_, want_visible_);
  }
  if (want_visible_) {
    RaiseOverlayInDesktopBand(hwnd_);
  }
}

void DynamicIsland::RefreshLayer() {
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

void DynamicIsland::UpdateGeometry() {
  if (!hwnd_) return;
  const RECT work = PrimaryWorkArea();
  dpi_ = (std::max)(96, DpiAtPoint({work.right - 20, (work.top + work.bottom) / 2}));
  const int peek_w = S(kPeekW);
  const int full_w = S(kExpandW);
  const float e = 1.f - std::pow(1.f - expand_t_, 3.f);
  const int w = peek_w + static_cast<int>((full_w - peek_w) * e + 0.5f);
  const int h = ComputeFullHeight();
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - w - S(kEdgeMargin));
  const int min_y = static_cast<int>(work.top) + S(8);
  const int max_y = (std::max)(min_y, static_cast<int>(work.bottom) - h - S(8));
  int y = anchor_y_ >= 0 ? anchor_y_ : (work.top + ((work.bottom - work.top) - h) / 2);
  y = (std::max)(min_y, (std::min)(y, max_y));
  SetOverlayScreenPos(hwnd_, x, y, w, h, SWP_NOZORDER);
  RebuildSlots(w, h);
}

void DynamicIsland::RebuildSlots(int w, int h) {
  slots_.clear();
  const int pad_x = S(kPadX);
  const int pages = (std::max)(1, static_cast<int>(page_names_.size()));
  const int folders = static_cast<int>(folders_.size());
  const int tool_rows = (static_cast<int>(tools_.size()) + 1) / 2;
  const int folder_sep = folders > 0 ? S(kSepGap) : 0;
  const int tool_sep = tool_rows > 0 ? S(kSepGap) : 0;
  const int avail =
      (std::max)(S(60), h - S(kPadY) * 2 - S(kHeaderH) - folder_sep - tool_sep);
  const int total_rows = pages + folders + tool_rows;
  int gap = S(kRowGap);
  int row_h = S(kRowH);
  if (total_rows * row_h + (std::max)(0, total_rows - 1) * gap > avail) {
    gap = (std::max)(2, S(2));
    row_h = (std::max)(S(18),
                       (avail - (std::max)(0, total_rows - 1) * gap) /
                           (std::max)(1, total_rows));
  }
  int y = S(kPadY) + S(kHeaderH);
  const int full_inner_w = (std::max)(1, w - pad_x * 2);

  for (int i = 0; i < static_cast<int>(page_names_.size()); ++i) {
    HitSlot hs;
    hs.kind = SlotKind::Page;
    hs.index = i;
    hs.rc = {pad_x, y, pad_x + full_inner_w, y + row_h};
    slots_.push_back(hs);
    y += row_h + gap;
  }
  if (folders > 0) {
    y += folder_sep - gap;
    for (int f = 0; f < folders; ++f) {
      HitSlot hs;
      hs.kind = SlotKind::Folder;
      hs.index = f;
      hs.rc = {pad_x, y, pad_x + full_inner_w, y + row_h};
      slots_.push_back(hs);
      y += row_h + gap;
    }
  }
  if (tool_rows > 0) {
    y += tool_sep - gap;
    const int col_gap = S(6);
    const int col_w = (std::max)(1, (full_inner_w - col_gap) / 2);
    const int n_tools = static_cast<int>(tools_.size());
    for (int t = 0; t < n_tools; ++t) {
      const int row = t / 2;
      const int col = t % 2;
      const bool solo_last = (t == n_tools - 1) && (col == 0);
      HitSlot hs;
      hs.kind = SlotKind::Tool;
      hs.index = t;
      const int bx = pad_x + col * (col_w + col_gap);
      const int by = y + row * (row_h + gap);
      const int bw = solo_last ? full_inner_w : col_w;
      hs.rc = {bx, by, bx + bw, by + row_h};
      slots_.push_back(hs);
    }
  }
}

void DynamicIsland::KickAnim(float target) {
  expand_target_ = (std::max)(0.f, (std::min)(1.f, target));
  if (!hwnd_) return;
  if (expand_target_ > 0.5f) {
    KillTimer(hwnd_, kTimerIslandCollapse);
  }
  if (IsBalancedGameModeSuspended()) {
    expand_t_ = expand_target_;
    KillTimer(hwnd_, kTimerIslandAnim);
    UpdateGeometry();
    Present();
    return;
  }
  SetTimer(hwnd_, kTimerIslandAnim, 16, nullptr);
  TickAnim();
}

void DynamicIsland::TickAnim() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    if (hwnd_) KillTimer(hwnd_, kTimerIslandAnim);
    return;
  }
  const float d = expand_target_ - expand_t_;
  if (std::fabs(d) < 0.015f) {
    expand_t_ = expand_target_;
    KillTimer(hwnd_, kTimerIslandAnim);
  } else {
    expand_t_ += d * 0.28f;
  }
  UpdateGeometry();
  Present();
}

int DynamicIsland::HitTestSlot(int x, int y) const {
  if (expand_t_ < 0.55f) {
    return -1;
  }
  for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
    const RECT& r = slots_[static_cast<size_t>(i)].rc;
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
      return i;
    }
  }
  return -1;
}

LRESULT CALLBACK DynamicIsland::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                        LPARAM lparam) {
  DynamicIsland* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<DynamicIsland*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<DynamicIsland*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT DynamicIsland::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = PrimaryWorkArea();
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    return HTCLIENT;
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_TIMER:
      if (wparam == kTimerIslandAnim) {
        TickAnim();
        return 0;
      }
      if (wparam == kTimerIslandClock) {
        if (!IsBalancedGameModeSuspended() && IsWindowVisible(hwnd_)) {
          Present();
        }
        return 0;
      }
      if (wparam == kTimerIslandCollapse) {
        KillTimer(hwnd_, kTimerIslandCollapse);
        if (!dragging_) {
          hover_slot_ = -1;
          KickAnim(0.f);
        }
        return 0;
      }
      break;
    case WM_LBUTTONDOWN: {
      POINT pt{};
      GetCursorPos(&pt);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      pressed_collapsed_ = (expand_t_ < 0.55f);
      pressed_slot_ = pressed_collapsed_
                          ? -1
                          : HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      dragging_ = true;
      drag_moved_ = false;
      drag_start_y_ = pt.y;
      drag_origin_top_ = rc.top;
      KillTimer(hwnd_, kTimerIslandCollapse);
      if (expand_target_ < 0.99f) {
        KickAnim(1.f);
      }
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (dragging_ && (wparam & MK_LBUTTON)) {
        POINT pt{};
        GetCursorPos(&pt);
        if (std::abs(pt.y - drag_start_y_) >= 5) {
          drag_moved_ = true;
        }
        if (drag_moved_) {
          const RECT work = PrimaryWorkArea();
          const int h = ComputeFullHeight();
          int ny = drag_origin_top_ + (pt.y - drag_start_y_);
          ny = (std::max)(static_cast<int>(work.top) + S(8),
                          (std::min)(ny, static_cast<int>(work.bottom) - h - S(8)));
          anchor_y_ = ny;
          UpdateGeometry();
        }
        return 0;
      }
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd_;
      TrackMouseEvent(&tme);
      KillTimer(hwnd_, kTimerIslandCollapse);
      if (expand_target_ < 0.99f) {
        KickAnim(1.f);
      }
      const int hit = HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit != hover_slot_) {
        hover_slot_ = hit;
        Present();
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (!dragging_) {
        hover_slot_ = -1;
        Present();
        SetTimer(hwnd_, kTimerIslandCollapse, 260, nullptr);
      }
      return 0;
    case WM_LBUTTONUP: {
      const bool moved = drag_moved_;
      const bool was_collapsed = pressed_collapsed_;
      const int orig_slot = pressed_slot_;
      dragging_ = false;
      drag_moved_ = false;
      pressed_collapsed_ = false;
      pressed_slot_ = -1;
      if (GetCapture() == hwnd_) {
        ReleaseCapture();
      }
      auto finish_hover_check = [&]() {
        if (!hwnd_ || !IsWindow(hwnd_)) return;
        POINT cur{};
        RECT wrc{};
        if (GetCursorPos(&cur) && GetWindowRect(hwnd_, &wrc) &&
            !PtInRect(&wrc, cur)) {
          hover_slot_ = -1;
          KickAnim(0.f);
        } else {
          TRACKMOUSEEVENT tme{};
          tme.cbSize = sizeof(tme);
          tme.dwFlags = TME_LEAVE;
          tme.hwndTrack = hwnd_;
          TrackMouseEvent(&tme);
        }
      };
      if (moved) {
        AttachToDesktopLayer();
        if (on_anchor_changed_) {
          on_anchor_changed_(anchor_y_);
        }
        finish_hover_check();
        return 0;
      }
      // 收起态点击仅触发展开，不误触下方分页或工具按钮；展开态需按下/抬起在同一槽位。
      if (!was_collapsed) {
        const int hit = HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        if (hit >= 0 && hit == orig_slot && hit < static_cast<int>(slots_.size())) {
          const HitSlot& hs = slots_[static_cast<size_t>(hit)];
          if (hs.kind == SlotKind::Page) {
            if (on_select_page_) on_select_page_(hs.index);
          } else if (hs.kind == SlotKind::Folder) {
            if (hs.index >= 0 && hs.index < static_cast<int>(folders_.size()) &&
                on_folder_) {
              on_folder_(folders_[static_cast<size_t>(hs.index)].path);
            }
          } else if (hs.index >= 0 &&
                     hs.index < static_cast<int>(tools_.size()) && on_tool_) {
            on_tool_(tools_[static_cast<size_t>(hs.index)].id);
          }
        }
      }
      finish_hover_check();
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (dragging_) {
        dragging_ = false;
        drag_moved_ = false;
        AttachToDesktopLayer();
        POINT cur{};
        RECT wrc{};
        if (GetCursorPos(&cur) && GetWindowRect(hwnd_, &wrc) &&
            !PtInRect(&wrc, cur)) {
          hover_slot_ = -1;
          KickAnim(0.f);
        }
      }
      return 0;
    case WM_RBUTTONUP: {
      POINT pt{};
      GetCursorPos(&pt);
      const int hit = HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      std::wstring folder_path;
      if (hit >= 0 && hit < static_cast<int>(slots_.size()) &&
          slots_[static_cast<size_t>(hit)].kind == SlotKind::Folder) {
        const int idx = slots_[static_cast<size_t>(hit)].index;
        if (idx >= 0 && idx < static_cast<int>(folders_.size())) {
          folder_path = folders_[static_cast<size_t>(idx)].path;
        }
      }
      HMENU menu = CreatePopupMenu();
      if (!folder_path.empty()) {
        AppendMenuW(menu, MF_STRING, 2, L"打开文件夹");
        AppendMenuW(menu, MF_STRING, 3, L"在资源管理器中定位");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
      }
      AppendMenuW(menu, MF_STRING, 1, L"隐藏右侧灵动岛");
      int cmd = 0;
      {
        ScopedDesktopPopupMenuGuard menu_guard(hwnd_);
        cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                             pt.x, pt.y, 0, hwnd_, nullptr);
      }
      DestroyMenu(menu);
      PostMessageW(hwnd_, WM_NULL, 0, 0);
      if (cmd == 1) {
        Hide();
        if (on_hide_) on_hide_();
      } else if (cmd == 2 && !folder_path.empty()) {
        if (on_folder_) on_folder_(folder_path);
      } else if (cmd == 3 && !folder_path.empty()) {
        const std::wstring args = L"/select,\"" + folder_path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr,
                      SW_SHOWNORMAL);
      } else if (hwnd_ && IsWindow(hwnd_)) {
        POINT cur{};
        RECT wrc{};
        if (GetCursorPos(&cur) && GetWindowRect(hwnd_, &wrc) &&
            !PtInRect(&wrc, cur)) {
          hover_slot_ = -1;
          KickAnim(0.f);
        }
      }
      return 0;
    }
    case WM_DPICHANGED:
      dpi_ = HIWORD(wparam) > 0 ? HIWORD(wparam) : 96;
      UpdateGeometry();
      Present();
      return 0;
    case WM_DESTROY:
      KillTimer(hwnd_, kTimerIslandAnim);
      KillTimer(hwnd_, kTimerIslandClock);
      KillTimer(hwnd_, kTimerIslandCollapse);
      ReleaseLayerBuffer();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void DynamicIsland::Present() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  RebuildSlots(w, h);
  EnsureGdiplusIsland();
  if (!EnsureLayerBuffer(w, h)) {
    return;
  }
  std::memset(layer_bits_, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

  {
    Gdiplus::Graphics g(layer_dc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetTextContrast(4);

    const float fw = static_cast<float>(w) - 1.5f;
    const float fh = static_cast<float>(h) - 1.5f;

    // ---- Palette derived from the fence preset (theme_surface 同源派生) ----
    // 底 = 三停靠渐变抬到 island_alpha（下止点 −14，DESIGN 岛派生；
    // 琉璃 176 为可读下限、曜石 242 近实，逐套不同不共用一档）；
    // 字 = title，次级字弱化 32%；槽位 = plate（α 下限 70）+
    // plate_edge；边 = edge_color 材质边；光影 = sheen_color 按
    // sheen 类型落位；圆角 = radius（收起胶囊恒半宽）。
    const FenceStylePreset& st =
        preset_ ? *preset_ : DefaultFenceStyle();
    const theme_surface::Palette pal = theme_surface::Derive(st);
    const bool light = st.light;
    const float rad = expand_t_ < 0.35f
                          ? (fw * 0.5f)
                          : static_cast<float>(S(st.radius));

    Gdiplus::GraphicsPath card;
    AddRoundRectPath(&card, 0.5f, 0.5f, fw, fh, rad);

    {
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, fh),
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.island_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.island_alpha))));
      Gdiplus::Color stops[3] = {
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.island_alpha))),
          CrColor(pal.bg_mid,
                  static_cast<BYTE>(pal.AlphaMid(pal.island_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.island_alpha)))};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &card);
    }

    const Gdiplus::GraphicsState st_clip = g.Save();
    g.SetClip(&card, Gdiplus::CombineModeIntersect);
    {
      // sheen 材质光：强度/色取 sheen_color 原值，落位按类型
      // （刃光斜带 / 底辉光 / 其余顶部漫射），与分区同语言。
      const Gdiplus::Color sc = ArgbColor(st.sheen_color);
      const Gdiplus::Color sc0(0, sc.GetR(), sc.GetG(), sc.GetB());
      if (st.sheen == FenceSheen::kBlade) {
        Gdiplus::LinearGradientBrush blade(
            Gdiplus::PointF(0.f, 0.f),
            Gdiplus::PointF((std::max)(fw * 0.9f, static_cast<float>(S(90))),
                            fh * 0.55f),
            sc0, sc0);
        Gdiplus::Color cols[4] = {sc0, sc,
                                  Gdiplus::Color(
                                      static_cast<BYTE>(sc.GetA() / 3),
                                      sc.GetR(), sc.GetG(), sc.GetB()),
                                  sc0};
        Gdiplus::REAL pos[4] = {0.f, 0.32f, 0.45f, 0.75f};
        blade.SetInterpolationColors(cols, pos, 4);
        g.FillRectangle(&blade, 0.f, 0.f, fw + 1.f, fh + 1.f);
      } else if (st.sheen == FenceSheen::kBottomGlow) {
        const float glow_h = fh * 0.45f;
        Gdiplus::LinearGradientBrush glow(
            Gdiplus::PointF(0.f, fh - glow_h), Gdiplus::PointF(0.f, fh), sc0,
            sc);
        g.FillRectangle(&glow, 0.f, fh - glow_h, fw + 1.f, glow_h + 1.f);
      } else if (st.sheen != FenceSheen::kNone) {
        Gdiplus::LinearGradientBrush wash(
            Gdiplus::PointF(0.f, 0.f),
            Gdiplus::PointF(fw * 0.35f, fh * 0.38f), sc, sc0);
        g.FillRectangle(&wash, 0.f, 0.f, fw + 1.f, fh * 0.38f);
      }
    }
    g.Restore(st_clip);

    // 材质边：edge_color 原值描边；辉光边加外晕、折射/釉边加内发丝，
    // 与分区 edge 语言一致（岛无外投影面，不另开阴影窗）。
    {
      if (st.edge == FenceEdge::kGlow) {
        Gdiplus::Pen halo(ArgbColor(theme_surface::WithAlpha(st.edge_color, 44)),
                          2.5f);
        g.DrawPath(&halo, &card);
      }
      Gdiplus::Pen rim(ArgbColor(st.edge_color), 1.15f);
      g.DrawPath(&rim, &card);
      if (st.edge == FenceEdge::kRefract || st.edge == FenceEdge::kGlaze) {
        Gdiplus::GraphicsPath inner;
        AddRoundRectPath(&inner, 2.f, 2.f, fw - 3.f, fh - 3.f,
                         (std::max)(1.f, rad - 1.5f));
        Gdiplus::Pen inner_pen(
            ArgbColor(theme_surface::WithAlpha(
                st.edge_color, theme_surface::AlphaOf(st.edge_color) / 3)),
            1.f);
        g.DrawPath(&inner_pen, &inner);
      }
    }

    Gdiplus::SolidBrush accent_br(CrColor(st.accent, 248));
    Gdiplus::SolidBrush ink_main(CrColor(pal.ink, 255));
    Gdiplus::SolidBrush ink_muted(CrColor(pal.muted, 255));
    // 强调色底（选中页胶囊/悬停工具）上的文字，按 accent 亮度选白/深墨。
    Gdiplus::SolidBrush on_accent_ink(CrColor(pal.on_accent, 255));
    const Gdiplus::Color plate_c = ArgbColor(pal.PlateArgb(70));
    const Gdiplus::Color hover_c =
        CrColor(st.accent, light ? 36 : 52);  // 悬停淡强调色晕

    if (expand_t_ < 0.45f) {
      // 收起态：右侧纤薄胶囊，显示顶部蓝点 + 各页指示胶囊点（当前页拉长高亮）
      const float cx = fw * 0.5f + 0.5f;
      const float dot_w = static_cast<float>(S(5));
      const int n = (std::max)(1, static_cast<int>(page_names_.size()));
      const float step_y = static_cast<float>(S(16));
      const float total_h = (n - 1) * step_y + static_cast<float>(S(18));
      float py = (fh - total_h) * 0.5f;
      for (int i = 0; i < n; ++i) {
        const bool on = (i == current_page_);
        const float dh = on ? static_cast<float>(S(18)) : dot_w;
        Gdiplus::GraphicsPath dp;
        AddRoundRectPath(&dp, cx - dot_w * 0.5f, py, dot_w, dh, dot_w * 0.5f);
        if (on) {
          g.FillPath(&accent_br, &dp);
        } else {
          Gdiplus::SolidBrush dim(CrColor(st.title, light ? 96 : 115));
          g.FillPath(&dim, &dp);
        }
        py += dh + static_cast<float>(S(8));
      }
    } else {
      // 展开态：时间/日期顶栏 + 全部分页胶囊 + 分隔线 + 2x2 快捷工具按钮
      SYSTEMTIME lt{};
      GetLocalTime(&lt);
      wchar_t time_buf[16]{};
      swprintf_s(time_buf, L"%02u:%02u", lt.wHour, lt.wMinute);
      static constexpr const wchar_t* kWeekdays[7] = {
          L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
      wchar_t date_buf[32]{};
      swprintf_s(date_buf, L"%u/%u %s", lt.wMonth, lt.wDay,
                 kWeekdays[lt.wDayOfWeek % 7]);

      Gdiplus::FontFamily ff(L"Microsoft YaHei UI");
      const Gdiplus::FontFamily* face =
          ff.IsAvailable() ? &ff : Gdiplus::FontFamily::GenericSansSerif();
      Gdiplus::Font f_time(face, static_cast<float>(S(16)), Gdiplus::FontStyleBold,
                           Gdiplus::UnitPixel);
      Gdiplus::Font f_date(face, static_cast<float>(S(11)), Gdiplus::FontStyleRegular,
                           Gdiplus::UnitPixel);
      Gdiplus::Font f_page(face, static_cast<float>(S(12)), Gdiplus::FontStyleBold,
                           Gdiplus::UnitPixel);
      Gdiplus::Font f_tool(face, static_cast<float>(S(11)), Gdiplus::FontStyleBold,
                           Gdiplus::UnitPixel);

      Gdiplus::StringFormat fmt_c;
      fmt_c.SetAlignment(Gdiplus::StringAlignmentCenter);
      fmt_c.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      fmt_c.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
      fmt_c.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

      const float pad_x = static_cast<float>(S(kPadX));
      const float pad_y = static_cast<float>(S(kPadY));
      {
        // 母题呼应（岛头徽记位）：青瓷「瓷」印章 / 云白·琉璃环点 /
        // 曜石角刻度 / 暮金铆钉 / 深海小波纹，与分区 decor 同源；
        // 饰品 PNG 微缩可选不强求，此处用 title_dot/decor 矢量徽记。
        const float mx = pad_x;
        const float my = pad_y + static_cast<float>(S(3));
        const float ms = static_cast<float>(S(14));
        const Gdiplus::Color dc = ArgbColor(st.decor_color);
        if (st.title_dot == FenceTitleDot::kSeal) {
          Gdiplus::SolidBrush seal(CrColor(st.accent, 255));
          Gdiplus::GraphicsPath sp;
          AddRoundRectPath(&sp, mx, my, ms, ms, 3.f);
          g.FillPath(&seal, &sp);
          Gdiplus::Font f_seal(face, static_cast<float>(S(10)),
                               Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
          Gdiplus::SolidBrush seal_ink(CrColor(pal.on_accent, 255));
          g.DrawString(L"瓷", -1, &f_seal,
                       Gdiplus::RectF(mx, my, ms, ms), &fmt_c, &seal_ink);
        } else if (st.title_dot == FenceTitleDot::kRing) {
          Gdiplus::Pen ring(CrColor(st.accent, 220), 1.6f);
          g.DrawEllipse(&ring, mx + 1.f, my + 1.f, ms - 2.f, ms - 2.f);
          Gdiplus::SolidBrush dot(CrColor(st.accent, 255));
          const float dr = static_cast<float>(S(2));
          g.FillEllipse(&dot, mx + ms * 0.5f - dr, my + ms * 0.5f - dr,
                        dr * 2.f, dr * 2.f);
        } else if (st.decor == FenceDecor::kCornerTicks) {
          Gdiplus::Pen tick(dc, 2.f);
          tick.SetStartCap(Gdiplus::LineCapRound);
          tick.SetEndCap(Gdiplus::LineCapRound);
          g.DrawLine(&tick, mx, my, mx + ms, my);
          g.DrawLine(&tick, mx, my, mx, my + ms);
        } else if (st.decor == FenceDecor::kRivetsGoldLine) {
          Gdiplus::SolidBrush rivet(dc);
          g.FillEllipse(&rivet, mx + ms * 0.22f, my + ms * 0.22f,
                        ms * 0.56f, ms * 0.56f);
          Gdiplus::SolidBrush glint(Gdiplus::Color(255, 255, 240, 205));
          g.FillEllipse(&glint, mx + ms * 0.36f, my + ms * 0.30f,
                        ms * 0.20f, ms * 0.20f);
        } else if (st.decor == FenceDecor::kWave) {
          Gdiplus::Pen wave(dc, 1.8f);
          wave.SetStartCap(Gdiplus::LineCapRound);
          wave.SetEndCap(Gdiplus::LineCapRound);
          Gdiplus::PointF pts[9];
          for (int i = 0; i < 9; ++i) {
            const float x = mx + ms * i / 8.f;
            const float y = my + ms * 0.5f +
                            static_cast<float>(S(2)) *
                                std::sin(i / 8.f * 6.28318f);
            pts[i] = Gdiplus::PointF(x, y);
          }
          g.DrawLines(&wave, pts, 9);
        }
      }
      g.DrawString(time_buf, -1, &f_time,
                   Gdiplus::RectF(pad_x, pad_y, fw - pad_x * 2.f,
                                  static_cast<float>(S(22))),
                   &fmt_c, &ink_main);
      g.DrawString(date_buf, -1, &f_date,
                   Gdiplus::RectF(pad_x, pad_y + S(21), fw - pad_x * 2.f,
                                  static_cast<float>(S(16))),
                   &fmt_c, &ink_muted);

      // 绘制分页、文件夹快捷方式与动态工具胶囊
      int last_page_bottom = 0;
      int last_folder_bottom = 0;
      Gdiplus::StringFormat fmt_l;
      fmt_l.SetAlignment(Gdiplus::StringAlignmentNear);
      fmt_l.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      fmt_l.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
      fmt_l.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

      for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
        const HitSlot& hs = slots_[static_cast<size_t>(i)];
        const bool hov = (i == hover_slot_);
        const RECT& r = hs.rc;
        const float rx = static_cast<float>(r.left);
        const float ry = static_cast<float>(r.top);
        const float rw = static_cast<float>(r.right - r.left);
        const float rh = static_cast<float>(r.bottom - r.top);
        Gdiplus::GraphicsPath bp;
        AddRoundRectPath(
            &bp, rx, ry, rw, rh,
            (std::min)(static_cast<float>(S(pal.tab_radius)), rh * 0.5f));

        if (hs.kind == SlotKind::Page) {
          last_page_bottom = r.bottom;
          const bool on = (hs.index == current_page_);
          if (on) {
            g.FillPath(&accent_br, &bp);
          } else {
            // 常态 = 预设 plate 底衬（同分区图标格），悬停 = 淡强调色晕；
            // 发丝边保证琉璃等近白底衬在近白岛面上仍有轮廓。
            Gdiplus::SolidBrush nb(hov ? hover_c : plate_c);
            g.FillPath(&nb, &bp);
            Gdiplus::Pen np(ArgbColor(pal.plate_edge), 0.9f);
            g.DrawPath(&np, &bp);
          }
          const std::wstring& lbl =
              hs.index < static_cast<int>(page_names_.size())
                  ? page_names_[static_cast<size_t>(hs.index)]
                  : L"页";
          g.DrawString(lbl.c_str(), -1, &f_page,
                       Gdiplus::RectF(rx, ry, rw, rh), &fmt_c,
                       on ? &on_accent_ink : &ink_main);
        } else if (hs.kind == SlotKind::Folder && hs.index >= 0 &&
                   hs.index < static_cast<int>(folders_.size())) {
          last_folder_bottom = r.bottom;
          Gdiplus::SolidBrush fb(hov ? CrColor(st.accent, 235) : plate_c);
          g.FillPath(&fb, &bp);
          if (!hov) {
            Gdiplus::Pen fp(ArgbColor(pal.plate_edge), 0.9f);
            g.DrawPath(&fp, &bp);
          }
          // 绘制简洁文件夹线框图标
          const float isz = static_cast<float>(S(12));
          const float ix = rx + static_cast<float>(S(10));
          const float iy = ry + (rh - isz) * 0.5f;
          Gdiplus::Pen fpen(hov ? OnAccentInk(st.accent)
                                : CrColor(st.accent, 220),
                            1.35f);
          fpen.SetLineJoin(Gdiplus::LineJoinRound);
          Gdiplus::PointF fpts[6] = {
              {ix, iy + isz * 0.22f},
              {ix + isz * 0.38f, iy + isz * 0.22f},
              {ix + isz * 0.50f, iy + isz * 0.36f},
              {ix + isz, iy + isz * 0.36f},
              {ix + isz, iy + isz * 0.88f},
              {ix, iy + isz * 0.88f},
          };
          g.DrawPolygon(&fpen, fpts, 6);
          const float text_x = ix + isz + static_cast<float>(S(6));
          const float text_w = (std::max)(1.f, rx + rw - text_x - static_cast<float>(S(6)));
          g.DrawString(folders_[static_cast<size_t>(hs.index)].name.c_str(), -1,
                       &f_tool, Gdiplus::RectF(text_x, ry, text_w, rh), &fmt_l,
                       hov ? &on_accent_ink : &ink_main);
        } else if (hs.kind == SlotKind::Tool && hs.index >= 0 &&
                   hs.index < static_cast<int>(tools_.size())) {
          Gdiplus::SolidBrush tb(hov ? CrColor(st.accent, 235) : plate_c);
          g.FillPath(&tb, &bp);
          Gdiplus::Pen tp(hov ? Gdiplus::Color(180, 255, 255, 255)
                              : ArgbColor(pal.plate_edge),
                          0.9f);
          g.DrawPath(&tp, &bp);
          g.DrawString(tools_[static_cast<size_t>(hs.index)].label.c_str(), -1,
                       &f_tool, Gdiplus::RectF(rx, ry, rw, rh), &fmt_c,
                       hov ? &on_accent_ink : &ink_main);
        }
      }

      // 分隔母题：暮金金线渐隐 / 深海波纹 / 青瓷印章点 / 云白·琉璃
      // 环点居中，其余发丝线（与分区 decor 同语言）。
      auto draw_sep = [&](float sep_y) {
        const float x0 = pad_x + static_cast<float>(S(6));
        const float x1 = fw - pad_x - static_cast<float>(S(6));
        const Gdiplus::Color dc = ArgbColor(st.decor_color);
        if (st.decor == FenceDecor::kRivetsGoldLine) {
          const Gdiplus::Color trans(0, dc.GetR(), dc.GetG(), dc.GetB());
          Gdiplus::LinearGradientBrush line(Gdiplus::PointF(x0, sep_y),
                                            Gdiplus::PointF(x1, sep_y),
                                            trans, trans);
          Gdiplus::Color cols[3] = {
              trans,
              Gdiplus::Color(170, dc.GetR(), dc.GetG(), dc.GetB()), trans};
          Gdiplus::REAL pos[3] = {0.f, 0.5f, 1.f};
          line.SetInterpolationColors(cols, pos, 3);
          Gdiplus::Pen pen(&line, 1.f);
          g.DrawLine(&pen, x0, sep_y, x1, sep_y);
        } else if (st.decor == FenceDecor::kWave) {
          Gdiplus::Pen pen(dc, 1.4f);
          pen.SetStartCap(Gdiplus::LineCapRound);
          pen.SetEndCap(Gdiplus::LineCapRound);
          const int steps =
              (std::max)(8, static_cast<int>((x1 - x0) / 4.f));
          std::vector<Gdiplus::PointF> pts;
          pts.reserve(static_cast<size_t>(steps) + 1);
          for (int i = 0; i <= steps; ++i) {
            const float x = x0 + (x1 - x0) * i / steps;
            const float y = sep_y + static_cast<float>(S(2)) *
                                        std::sin((x - x0) /
                                                 static_cast<float>(S(16)) *
                                                 6.28318f);
            pts.push_back(Gdiplus::PointF(x, y));
          }
          g.DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
        } else {
          Gdiplus::Pen sep(CrColor(st.title, light ? 32 : 42), 1.f);
          g.DrawLine(&sep, x0, sep_y, x1, sep_y);
          const float cx = (x0 + x1) * 0.5f;
          if (st.title_dot == FenceTitleDot::kSeal) {
            Gdiplus::SolidBrush seal(CrColor(st.accent, 235));
            const float ss = static_cast<float>(S(7));
            Gdiplus::GraphicsPath sp;
            AddRoundRectPath(&sp, cx - ss * 0.5f, sep_y - ss * 0.5f, ss, ss,
                             2.f);
            g.FillPath(&seal, &sp);
          } else if (st.title_dot == FenceTitleDot::kRing) {
            Gdiplus::Pen ring(CrColor(st.accent, 200), 1.3f);
            const float ss = static_cast<float>(S(8));
            g.DrawEllipse(&ring, cx - ss * 0.5f, sep_y - ss * 0.5f, ss, ss);
            Gdiplus::SolidBrush dot(CrColor(st.accent, 235));
            g.FillEllipse(&dot, cx - 1.5f, sep_y - 1.5f, 3.f, 3.f);
          }
        }
      };
      if (last_page_bottom > 0 && (!folders_.empty() || !tools_.empty())) {
        draw_sep(static_cast<float>(last_page_bottom + S(kSepGap) / 2));
      }
      if (last_folder_bottom > 0 && !tools_.empty()) {
        draw_sep(static_cast<float>(last_folder_bottom + S(kSepGap) / 2));
      }
    }
  }

  // 32bpp ULW_ALPHA 条件预乘 Alpha 修正
  {
    auto* px = static_cast<uint32_t*>(layer_bits_);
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

  HDC screen = GetDC(nullptr);
  if (!screen) return;
  POINT origin{wr.left, wr.top};
  SIZE sz{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &sz, layer_dc_, &src, 0, &blend,
                       ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

void DynamicIsland::ReleaseLayerBuffer() {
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
  layer_w_ = 0;
  layer_h_ = 0;
}

bool DynamicIsland::EnsureLayerBuffer(int w, int h) {
  if (w <= 0 || h <= 0) return false;
  if (layer_dc_ && layer_dib_ && layer_bits_ && layer_w_ == w && layer_h_ == h) {
    return true;
  }
  ReleaseLayerBuffer();
  HDC screen = GetDC(nullptr);
  if (!screen) return false;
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
    if (dib) DeleteObject(dib);
    if (mem) DeleteDC(mem);
    return false;
  }
  layer_old_ = SelectObject(mem, dib);
  layer_dc_ = mem;
  layer_dib_ = dib;
  layer_bits_ = bits;
  layer_w_ = w;
  layer_h_ = h;
  return true;
}
