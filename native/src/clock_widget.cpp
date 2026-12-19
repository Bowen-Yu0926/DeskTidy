#include "clock_widget.h"

#include "desktop_dblclick.h"
#include "desktop_shell.h"
#include "display_geom.h"
#include "prompt_text.h"
#include "fence_style.h"
#include "theme_surface.h"

#include <Windowsx.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace {

constexpr wchar_t kClockClass[] = L"DeskTidyNativeClockWidget";
constexpr UINT_PTR kTimerClockTick = 9301;
constexpr int kBaseW = 248;
constexpr int kBaseH = 104;
constexpr int kCountdownExtraH = 38;

void EnsureGdiplusClock() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}

void AddRoundRectPath(Gdiplus::GraphicsPath* p, float x, float y, float w,
                      float h, float r) {
  p->Reset();
  const float d = r * 2.f;
  p->AddArc(x, y, d, d, 180.f, 90.f);
  p->AddArc(x + w - d, y, d, d, 270.f, 90.f);
  p->AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
  p->AddArc(x, y + h - d, d, d, 90.f, 90.f);
  p->CloseFigure();
}

// 解析 YYYY-MM-DD 并计算距今剩余天数（负数表示已过去）。
bool CalcCountdownDays(const std::wstring& ymd, int* out_days) {
  int y = 0, m = 0, d = 0;
  if (swscanf_s(ymd.c_str(), L"%d-%d-%d", &y, &m, &d) != 3) {
    return false;
  }
  if (y < 1970 || y > 2199 || m < 1 || m > 12 || d < 1 || d > 31) {
    return false;
  }
  SYSTEMTIME now_st{};
  GetLocalTime(&now_st);
  std::tm t_now{};
  t_now.tm_year = now_st.wYear - 1900;
  t_now.tm_mon = now_st.wMonth - 1;
  t_now.tm_mday = now_st.wDay;
  t_now.tm_hour = 12;
  std::tm t_dst{};
  t_dst.tm_year = y - 1900;
  t_dst.tm_mon = m - 1;
  t_dst.tm_mday = d;
  t_dst.tm_hour = 12;
  const time_t a = std::mktime(&t_now);
  const time_t b = std::mktime(&t_dst);
  if (a == static_cast<time_t>(-1) || b == static_cast<time_t>(-1)) {
    return false;
  }
  const double diff = std::difftime(b, a) / 86400.0;
  if (out_days) {
    *out_days = static_cast<int>(diff >= 0 ? (diff + 0.5) : (diff - 0.5));
  }
  return true;
}

}  // namespace

int ClockWidget::S(int px) const {
  return MulDiv(px, dpi_ > 0 ? dpi_ : 96, 96);
}

RECT ClockWidget::HostWorkArea() const {
  if (hwnd_ && IsWindow(hwnd_)) {
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    return WorkAreaAtPoint({(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2});
  }
  return PrimaryWorkArea();
}

bool ClockWidget::Create(HINSTANCE instance) {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ClockWidget::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClockClass;
    RegisterClassExW(&wc);
    registered = true;
  }
  const RECT work = has_saved_pos_ ? WorkAreaAtPoint({saved_x_, saved_y_})
                                   : PrimaryWorkArea();
  dpi_ = (std::max)(96, DpiAtPoint({(work.left + work.right) / 2,
                                    (work.top + work.bottom) / 2}));
  const int w = S(kBaseW);
  const int h = S(kBaseH + (!countdown_date_.empty() ? kCountdownExtraH : 0));
  int x = has_saved_pos_ ? saved_x_ : (work.right - w - S(36));
  int y = has_saved_pos_ ? saved_y_ : (work.top + S(24));
  x = (std::max)(static_cast<int>(work.left),
                 (std::min)(x, static_cast<int>(work.right) - w));
  y = (std::max)(static_cast<int>(work.top),
                 (std::min)(y, static_cast<int>(work.bottom) - h));

  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClockClass,
      L"DeskTidyClock", WS_POPUP, x, y, w, h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  return true;
}

void ClockWidget::Destroy() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerClockTick);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseLayerBuffer();
  ReleaseFonts();
}

void ClockWidget::ReleaseFonts() {
  delete font_time_;
  delete font_sec_;
  delete font_date_;
  delete font_countdown_;
  font_time_ = nullptr;
  font_sec_ = nullptr;
  font_date_ = nullptr;
  font_countdown_ = nullptr;
  delete font_family_;
  font_family_ = nullptr;
  delete fmt_left_;
  fmt_left_ = nullptr;
  font_dpi_ = 0;
}

void ClockWidget::EnsureFonts() {
  const int dpi = dpi_ > 0 ? dpi_ : 96;
  if (font_time_ && font_dpi_ == dpi) {
    return;
  }
  ReleaseFonts();
  EnsureGdiplusClock();
  font_family_ = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
  if (!font_family_->IsAvailable()) {
    delete font_family_;
    font_family_ = nullptr;
  }
  const Gdiplus::FontFamily* face =
      font_family_ ? font_family_ : Gdiplus::FontFamily::GenericSansSerif();
  auto px = [dpi](int base) {
    return static_cast<float>(MulDiv(base, dpi, 96));
  };
  font_time_ = new Gdiplus::Font(face, px(40), Gdiplus::FontStyleBold,
                                 Gdiplus::UnitPixel);
  font_sec_ = new Gdiplus::Font(face, px(16), Gdiplus::FontStyleRegular,
                                Gdiplus::UnitPixel);
  font_date_ = new Gdiplus::Font(face, px(13), Gdiplus::FontStyleRegular,
                                 Gdiplus::UnitPixel);
  font_countdown_ = new Gdiplus::Font(face, px(12), Gdiplus::FontStyleBold,
                                      Gdiplus::UnitPixel);
  fmt_left_ = new Gdiplus::StringFormat();
  fmt_left_->SetAlignment(Gdiplus::StringAlignmentNear);
  fmt_left_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  font_dpi_ = dpi;
}

void ClockWidget::SetPosition(int x, int y) {
  // 历史默认 (-1, -1) 表示未保存；其它值（含左/上方副屏的合法负坐标）均为已保存位置。
  if (x == -1 && y == -1) {
    has_saved_pos_ = false;
  } else {
    has_saved_pos_ = true;
    saved_x_ = x;
    saved_y_ = y;
  }
  if (!hwnd_) return;
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  const RECT work = has_saved_pos_ ? WorkAreaAtPoint({saved_x_, saved_y_})
                                   : PrimaryWorkArea();
  int nx = has_saved_pos_ ? saved_x_ : (work.right - w - S(36));
  int ny = has_saved_pos_ ? saved_y_ : (work.top + S(24));
  nx = (std::max)(static_cast<int>(work.left),
                  (std::min)(nx, static_cast<int>(work.right) - w));
  ny = (std::max)(static_cast<int>(work.top),
                  (std::min)(ny, static_cast<int>(work.bottom) - h));
  SetOverlayScreenPos(hwnd_, nx, ny, w, h, SWP_NOZORDER);
}

void ClockWidget::UpdateSizeForContent() {
  if (!hwnd_) return;
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int w = S(kBaseW);
  const int h = S(kBaseH + (!countdown_date_.empty() ? kCountdownExtraH : 0));
  const RECT work = HostWorkArea();
  int nx = (std::max)(static_cast<int>(work.left),
                      (std::min)(static_cast<int>(rc.left),
                                 static_cast<int>(work.right) - w));
  int ny = (std::max)(static_cast<int>(work.top),
                      (std::min)(static_cast<int>(rc.top),
                                 static_cast<int>(work.bottom) - h));
  SetOverlayScreenPos(hwnd_, nx, ny, w, h, SWP_NOZORDER);
}

void ClockWidget::SetLightTheme(bool light) {
  if (light_theme_ == light) return;
  light_theme_ = light;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void ClockWidget::SetFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp =
      preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == preset_fp_) {
    return;
  }
  preset_fp_ = fp;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void ClockWidget::SetCountdown(const std::wstring& title,
                               const std::wstring& date_ymd) {
  countdown_title_ = title;
  countdown_date_ = date_ymd;
  UpdateSizeForContent();
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void ClockWidget::Show() { SetVisible(true); }
void ClockWidget::Hide() { SetVisible(false); }

void ClockWidget::SetVisible(bool on) {
  want_visible_ = on;
  if (!hwnd_) return;
  if (!want_visible_) {
    dragging_ = false;
    if (GetCapture() == hwnd_) {
      ReleaseCapture();
    }
    KillTimer(hwnd_, kTimerClockTick);
    ShowWindow(hwnd_, SW_HIDE);
    return;
  }
  if (!IsWindowVisible(hwnd_)) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();
  SetTimer(hwnd_, kTimerClockTick, 1000, nullptr);
  Present();
}

void ClockWidget::AttachToDesktopLayer() {
  if (!hwnd_) return;
  if (!AttachOverlayToDesktop(hwnd_, want_visible_)) {
    ForceAttachOverlayToDesktop(hwnd_, want_visible_);
  }
  if (want_visible_) {
    RaiseOverlayInDesktopBand(hwnd_);
  }
}

void ClockWidget::RefreshLayer() {
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

void ClockWidget::ShowContextMenu(POINT screen) {
  HMENU menu = CreatePopupMenu();
  enum { kCmdCountdown = 1, kCmdClearCountdown = 2, kCmdHide = 3 };
  AppendMenuW(menu, MF_STRING, kCmdCountdown, L"设置倒数日…");
  if (!countdown_date_.empty()) {
    AppendMenuW(menu, MF_STRING, kCmdClearCountdown, L"清除倒数日");
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCmdHide, L"隐藏时钟挂件");
  int cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(hwnd_);
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                         screen.x, screen.y, 0, hwnd_, nullptr);
  }
  DestroyMenu(menu);
  PostMessageW(hwnd_, WM_NULL, 0, 0);
  if (cmd == kCmdCountdown) {
    const std::wstring title = PromptTextWin32(
        hwnd_, L"设置倒数日", L"事件名称（如：春节 / 项目交付）：",
        countdown_title_.empty() ? L"目标日" : countdown_title_);
    if (title.empty()) return;
    const std::wstring date = PromptTextWin32(
        hwnd_, L"设置倒数日", L"目标日期（格式 YYYY-MM-DD）：",
        countdown_date_.empty() ? L"2026-12-31" : countdown_date_);
    int days = 0;
    if (!CalcCountdownDays(date, &days)) {
      return;
    }
    SetCountdown(title, date);
    if (on_countdown_changed_) {
      on_countdown_changed_(title, date);
    }
  } else if (cmd == kCmdClearCountdown) {
    SetCountdown(L"", L"");
    if (on_countdown_changed_) {
      on_countdown_changed_(L"", L"");
    }
  } else if (cmd == kCmdHide) {
    Hide();
    if (on_hide_) {
      on_hide_();
    }
  }
}

LRESULT CALLBACK ClockWidget::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                      LPARAM lparam) {
  ClockWidget* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<ClockWidget*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<ClockWidget*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT ClockWidget::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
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
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_TIMER:
      if (wparam == kTimerClockTick) {
        if (!IsBalancedGameModeSuspended() && IsWindowVisible(hwnd_)) {
          Present();
        }
        return 0;
      }
      break;
    case WM_LBUTTONDOWN: {
      POINT pt{};
      GetCursorPos(&pt);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      drag_offset_ = {pt.x - rc.left, pt.y - rc.top};
      dragging_ = true;
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE:
      if (dragging_ && (wparam & MK_LBUTTON)) {
        POINT pt{};
        GetCursorPos(&pt);
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        const RECT work = WorkAreaAtPoint(pt);
        int nx = pt.x - drag_offset_.x;
        int ny = pt.y - drag_offset_.y;
        nx = (std::max)(static_cast<int>(work.left),
                        (std::min)(nx, static_cast<int>(work.right) - w));
        ny = (std::max)(static_cast<int>(work.top),
                        (std::min)(ny, static_cast<int>(work.bottom) - h));
        MoveOverlayScreen(hwnd_, nx, ny);
        return 0;
      }
      break;
    case WM_LBUTTONUP:
      if (dragging_) {
        dragging_ = false;
        if (GetCapture() == hwnd_) {
          ReleaseCapture();
        }
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        has_saved_pos_ = true;
        saved_x_ = rc.left;
        saved_y_ = rc.top;
        AttachToDesktopLayer();
        if (on_moved_) {
          on_moved_(saved_x_, saved_y_);
        }
        return 0;
      }
      break;
    case WM_CAPTURECHANGED:
      if (dragging_) {
        dragging_ = false;
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        has_saved_pos_ = true;
        saved_x_ = rc.left;
        saved_y_ = rc.top;
        AttachToDesktopLayer();
      }
      return 0;
    case WM_RBUTTONUP: {
      POINT pt{};
      GetCursorPos(&pt);
      ShowContextMenu(pt);
      return 0;
    }
    case WM_DPICHANGED: {
      dpi_ = HIWORD(wparam) > 0 ? HIWORD(wparam) : 96;
      UpdateSizeForContent();
      Present();
      return 0;
    }
    case WM_DESTROY:
      KillTimer(hwnd_, kTimerClockTick);
      ReleaseLayerBuffer();
      ReleaseFonts();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void ClockWidget::Present() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  EnsureGdiplusClock();
  EnsureFonts();
  if (!EnsureLayerBuffer(w, h)) {
    return;
  }
  const size_t nbytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  std::memset(layer_bits_, 0, nbytes);

  {
    Gdiplus::Graphics g(layer_dc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetTextContrast(4);

    const float fw = static_cast<float>(w) - 1.5f;
    const float fh = static_cast<float>(h) - 1.5f;
    // 成套主题派生：三停靠渐变抬到 island_alpha（常驻面口径），
    // 圆角 = 预设 radius，边 edge_color，光 sheen_color；
    // 无预设时回退原明暗二分（极早期/未接线）。
    const FenceStylePreset* preset = preset_;
    theme_surface::Palette pal;
    const bool themed = preset != nullptr;
    if (themed) {
      pal = theme_surface::Derive(*preset);
    }
    const float rad = themed ? static_cast<float>(S(pal.radius))
                             : static_cast<float>(S(20));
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

    Gdiplus::GraphicsPath card;
    AddRoundRectPath(&card, 0.5f, 0.5f, fw, fh, rad);

    if (themed) {
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, fh),
          cr(pal.bg_top, pal.AlphaTop(pal.island_alpha)),
          cr(pal.bg_bottom, pal.AlphaBottom(pal.island_alpha)));
      Gdiplus::Color stops[3] = {
          cr(pal.bg_top, pal.AlphaTop(pal.island_alpha)),
          cr(pal.bg_mid, pal.AlphaMid(pal.island_alpha)),
          cr(pal.bg_bottom, pal.AlphaBottom(pal.island_alpha))};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &card);
    } else {
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, fh),
          light_theme_ ? Gdiplus::Color(224, 255, 255, 255)
                       : Gdiplus::Color(186, 26, 31, 38),
          light_theme_ ? Gdiplus::Color(204, 244, 247, 252)
                       : Gdiplus::Color(168, 17, 20, 25));
      g.FillPath(&fill, &card);
    }

    const Gdiplus::GraphicsState st = g.Save();
    g.SetClip(&card, Gdiplus::CombineModeIntersect);
    {
      const Gdiplus::Color sc =
          themed ? argb(pal.sheen)
                 : Gdiplus::Color(light_theme_ ? 110 : 46, 255, 255, 255);
      Gdiplus::LinearGradientBrush sheen(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(fw * 0.3f, fh * 0.45f),
          sc, Gdiplus::Color(0, sc.GetR(), sc.GetG(), sc.GetB()));
      g.FillRectangle(&sheen, 0.f, 0.f, fw + 1.f, fh * 0.45f);
    }
    g.Restore(st);

    if (themed) {
      Gdiplus::Pen rim(argb(pal.edge), 1.15f);
      g.DrawPath(&rim, &card);
      Gdiplus::GraphicsPath inner;
      AddRoundRectPath(&inner, 2.f, 2.f, fw - 3.f, fh - 3.f,
                       (std::max)(1.f, rad - 1.5f));
      Gdiplus::Pen inner_pen(argb(pal.plate_edge), 1.f);
      g.DrawPath(&inner_pen, &inner);
    } else {
      Gdiplus::LinearGradientBrush rim_b(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(fw, fh),
          light_theme_ ? Gdiplus::Color(230, 255, 255, 255)
                       : Gdiplus::Color(200, 255, 255, 255),
          light_theme_ ? Gdiplus::Color(85, 34, 48, 62)
                       : Gdiplus::Color(120, 255, 255, 255));
      Gdiplus::Color rim_cols[4] = {
          light_theme_ ? Gdiplus::Color(240, 255, 255, 255) : Gdiplus::Color(205, 255, 255, 255),
          light_theme_ ? Gdiplus::Color(55, 34, 48, 62)     : Gdiplus::Color(48, 255, 255, 255),
          light_theme_ ? Gdiplus::Color(42, 34, 48, 62)     : Gdiplus::Color(36, 255, 255, 255),
          light_theme_ ? Gdiplus::Color(78, 34, 48, 62)     : Gdiplus::Color(130, 255, 255, 255),
      };
      Gdiplus::REAL rim_pos[4] = {0.f, 0.36f, 0.72f, 1.f};
      rim_b.SetInterpolationColors(rim_cols, rim_pos, 4);
      Gdiplus::Pen rim(&rim_b, 1.15f);
      g.DrawPath(&rim, &card);
    }

    SYSTEMTIME lt{};
    GetLocalTime(&lt);
    wchar_t time_buf[16]{};
    swprintf_s(time_buf, L"%02u:%02u", lt.wHour, lt.wMinute);
    wchar_t sec_buf[8]{};
    swprintf_s(sec_buf, L":%02u", lt.wSecond);
    static constexpr const wchar_t* kWeekdays[7] = {
        L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
    wchar_t date_buf[48]{};
    swprintf_s(date_buf, L"%u月%u日 · %s", lt.wMonth, lt.wDay,
               kWeekdays[lt.wDayOfWeek % 7]);

    const Gdiplus::Font& f_time = *font_time_;
    const Gdiplus::Font& f_sec = *font_sec_;
    const Gdiplus::Font& f_date = *font_date_;
    // 数字 = title，次级 = muted，秒/倒计时强调 = accent。
    Gdiplus::SolidBrush ink_main(
        themed ? cr(pal.ink, 255)
               : (light_theme_ ? Gdiplus::Color(255, 34, 48, 62)
                               : Gdiplus::Color(248, 255, 255, 255)));
    Gdiplus::SolidBrush ink_muted(
        themed ? cr(pal.muted, 255)
               : (light_theme_ ? Gdiplus::Color(225, 92, 113, 133)
                               : Gdiplus::Color(196, 226, 232, 240)));
    Gdiplus::SolidBrush accent(
        themed ? cr(pal.accent, 255)
               : (light_theme_ ? Gdiplus::Color(255, 79, 126, 196)
                               : Gdiplus::Color(245, 122, 162, 247)));

    Gdiplus::StringFormat& fmt_left = *fmt_left_;

    g.DrawString(time_buf, -1, &f_time,
                 Gdiplus::RectF(static_cast<float>(S(18)), static_cast<float>(S(12)),
                                static_cast<float>(S(142)), static_cast<float>(S(52))),
                 &fmt_left, &ink_main);
    g.DrawString(sec_buf, -1, &f_sec,
                 Gdiplus::RectF(static_cast<float>(S(154)), static_cast<float>(S(28)),
                                static_cast<float>(S(64)), static_cast<float>(S(28))),
                 &fmt_left, &ink_muted);
    g.DrawString(date_buf, -1, &f_date,
                 Gdiplus::RectF(static_cast<float>(S(20)), static_cast<float>(S(66)),
                                fw - S(36), static_cast<float>(S(24))),
                 &fmt_left, &ink_muted);

    int days = 0;
    if (!countdown_date_.empty() && CalcCountdownDays(countdown_date_, &days)) {
      const float sep_y = static_cast<float>(S(kBaseH - 4));
      Gdiplus::Pen sep(
          themed ? cr(pal.ink, pal.light ? 36 : 48)
                 : (light_theme_ ? Gdiplus::Color(36, 34, 48, 62)
                                 : Gdiplus::Color(42, 255, 255, 255)),
          1.f);
      g.DrawLine(&sep, static_cast<float>(S(18)), sep_y, fw - S(18), sep_y);

      std::wstring cd_text;
      const std::wstring name =
          countdown_title_.empty() ? L"目标日" : countdown_title_;
      if (days > 0) {
        cd_text = L"距离 " + name + L" 还有 " + std::to_wstring(days) + L" 天";
      } else if (days == 0) {
        cd_text = L"今天就是 " + name;
      } else {
        cd_text = name + L" 已过去 " + std::to_wstring(-days) + L" 天";
      }
      const Gdiplus::Font& f_cd = *font_countdown_;
      g.DrawString(cd_text.c_str(), -1, &f_cd,
                   Gdiplus::RectF(static_cast<float>(S(20)), sep_y + S(6),
                                  fw - S(36), static_cast<float>(S(26))),
                   &fmt_left, &accent);
    }
  }

  // 32bpp ULW_ALPHA 条件预乘 Alpha 修正，防止 GDI+ 边缘出现黑边/伪影。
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

void ClockWidget::ReleaseLayerBuffer() {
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

bool ClockWidget::EnsureLayerBuffer(int w, int h) {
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
