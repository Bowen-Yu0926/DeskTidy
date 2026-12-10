#include "toast.h"

#include "desktop_shell.h"
#include "display_geom.h"

#include <algorithm>
#include <functional>
#include <string>

namespace {

constexpr wchar_t kClass[] = L"DeskTidyNativeToast";
constexpr UINT kDefaultMs = 2200;
constexpr UINT kActionMs = 8000;

HWND g_hwnd = nullptr;
UINT_PTR g_timer = 0;
bool g_reg = false;
std::wstring g_text;
HWND g_follow = nullptr;       // optional pet HWND — reposition while visible
HWND g_clear_above = nullptr;  // page-chip cloud etc. — keep speech above it
std::function<void()> g_on_click;
bool g_clickable = false;
bool g_speech = false;  // pet speech: white comic bubble with tail (ShowToastNear)
int g_tail_x = -1;      // tail tip x in window coords (speech only)
int g_rgn_tail = -1;
DWORD g_show_tick = 0;  // speech pop-in animation start
bool g_anim_alpha = false;
int g_ww = 280;
int g_hh = 38;
int g_dpi = 96;
int g_rgn_ww = 0;
int g_rgn_hh = 0;
int g_last_x = 0x7fffffff;
int g_last_y = 0x7fffffff;

int ToastScale(int v) { return MulDiv(v, g_dpi, 96); }

// Speech bubble geometry: white rounded body + small tail below, with a
// few px of margin around the body so a soft shadow can be painted.
int SpeechMargin() { return ToastScale(3); }
int SpeechBodyH() { return ToastScale(36); }
int SpeechTailH() { return ToastScale(10); }
int SpeechWindowH() {
  return SpeechMargin() + SpeechBodyH() + SpeechTailH() + ToastScale(3);
}

int ResolveToastDpi(HWND anchor) {
  if (anchor && IsWindow(anchor)) {
    RECT ar{};
    if (GetWindowRect(anchor, &ar)) {
      return static_cast<int>(
          DpiAtPoint({(ar.left + ar.right) / 2, (ar.top + ar.bottom) / 2}));
    }
  }
  const RECT work = PrimaryWorkArea();
  return static_cast<int>(
      DpiAtPoint({(work.left + work.right) / 2, (work.top + work.bottom) / 2}));
}

int MeasureToastWidth(HDC hdc, const std::wstring& text) {
  RECT m{0, 0, 0, 0};
  HFONT font = CreateFontW(-ToastScale(13), 0, 0, 0, FW_MEDIUM, FALSE, FALSE,
                           FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
  HGDIOBJ old_f = SelectObject(hdc, font);
  DrawTextW(hdc, text.c_str(), -1, &m, DT_CALCRECT | DT_SINGLELINE);
  SelectObject(hdc, old_f);
  DeleteObject(font);
  if (g_speech) {
    // Comic bubble hugs the text: short lines stay a small bubble instead
    // of being stretched into the 280px system bar, with a minimum floor so
    // the rounded corners and tail never crowd/invert.
    const int need = (m.right - m.left) + ToastScale(28) + SpeechMargin() * 2;
    return (std::max)(ToastScale(64), (std::min)(need, ToastScale(540)));
  }
  const int need = (m.right - m.left) + ToastScale(36);
  return (std::max)(ToastScale(280), (std::min)(need, ToastScale(540)));
}

bool PlaceToastWindow(HWND hwnd, HWND anchor, HWND clear_above) {
  if (!hwnd) {
    return false;
  }
  const int prev_tail = g_tail_x;
  const int ww = g_ww;
  const int hh = g_hh;
  int x = 0;
  int y = 0;
  if (anchor && IsWindow(anchor)) {
    RECT ar{};
    GetWindowRect(anchor, &ar);
    const RECT work = WorkAreaAtPoint(
        {(ar.left + ar.right) / 2, (ar.top + ar.bottom) / 2});
    x = (ar.left + ar.right) / 2 - ww / 2;
    int stack_top = ar.top;
    if (clear_above && IsWindow(clear_above) && IsWindowVisible(clear_above)) {
      RECT cr{};
      if (GetWindowRect(clear_above, &cr)) {
        if (cr.bottom >= ar.top - ToastScale(200) && cr.top < ar.top) {
          stack_top = (std::min)(stack_top, static_cast<int>(cr.top));
        }
      }
    }
    const int margin = ToastScale(4);
    y = stack_top - hh - ToastScale(10);
    if (y < work.top + margin) {
      y = ar.bottom + ToastScale(8);
    }
    x = (std::max)(static_cast<int>(work.left + margin),
                   (std::min)(x, static_cast<int>(work.right - ww - margin)));
    y = (std::max)(static_cast<int>(work.top + margin),
                   (std::min)(y, static_cast<int>(work.bottom - hh - margin)));
    if (g_speech) {
      // Tail keeps pointing at the pet's crown even after the bubble was
      // shifted inward to stay on screen. If the bubble had to flip below
      // the pet (pet at the very top), drop the tail (g_tail_x = -2).
      const int cx = (ar.left + ar.right) / 2;
      const int lo = SpeechMargin() + ToastScale(20);
      const int hi = (std::max)(lo, ww - SpeechMargin() - ToastScale(20));
      g_tail_x = (std::max)(lo, (std::min)(cx - x, hi));
      if (y + hh / 2 > (ar.top + ar.bottom) / 2) {
        g_tail_x = -2;
      }
    }
  } else {
    const RECT work = PrimaryWorkArea();
    x = work.left + (work.right - work.left - ww) / 2;
    y = work.top + ToastScale(28);
    if (g_speech) {
      g_tail_x = ww / 2;
    }
  }
  // Speech pop-in: ~180ms ease-out, rises a few px while fading in. Driven
  // by the existing 30ms follow timer re-calling this while visible.
  if (g_speech && g_show_tick) {
    const DWORD el = GetTickCount() - g_show_tick;
    if (el < 180) {
      const float t = el / 180.f;
      const float e = 1.f - (1.f - t) * (1.f - t);
      y += static_cast<int>((1.f - e) * ToastScale(5));
      SetLayeredWindowAttributes(
          hwnd, 0, static_cast<BYTE>(110 + (235 - 110) * e), LWA_ALPHA);
      g_anim_alpha = true;
    } else if (g_anim_alpha) {
      SetLayeredWindowAttributes(hwnd, 0, 235, LWA_ALPHA);
      g_anim_alpha = false;
    }
  }
  if (x != g_last_x || y != g_last_y) {
    SetWindowPos(hwnd, nullptr, x, y, ww, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    g_last_x = x;
    g_last_y = y;
  }
  if (g_speech) {
    if (ww != g_rgn_ww || hh != g_rgn_hh || g_tail_x != g_rgn_tail) {
      const int mx = SpeechMargin();
      const int my = SpeechMargin();
      const int rad = ToastScale(14);
      HRGN body = CreateRoundRectRgn(mx, my, ww - mx + 1,
                                     my + SpeechBodyH() + 1, rad, rad);
      // Include the 1px/2px drop shadow offset so the soft shadow isn't clipped.
      HRGN shadow = CreateRoundRectRgn(
          mx + ToastScale(1), my + ToastScale(2),
          ww - mx + ToastScale(1) + 1, my + SpeechBodyH() + ToastScale(2) + 1,
          rad, rad);
      HRGN rgn = body;
      if (shadow) {
        HRGN uni = CreateRectRgn(0, 0, 0, 0);
        if (uni && CombineRgn(uni, rgn, shadow, RGN_OR)) {
          DeleteObject(rgn);
          rgn = uni;
        } else if (uni) {
          DeleteObject(uni);
        }
        DeleteObject(shadow);
      }
      HRGN tail = nullptr;
      if (g_tail_x >= 0) {
        const POINT pts[3] = {
            {g_tail_x - ToastScale(7), my + SpeechBodyH() - 1},
            {g_tail_x + ToastScale(7), my + SpeechBodyH() - 1},
            {g_tail_x, my + SpeechBodyH() + SpeechTailH()}};
        tail = CreatePolygonRgn(pts, 3, WINDING);
      }
      if (tail) {
        HRGN uni = CreateRectRgn(0, 0, 0, 0);
        if (uni && CombineRgn(uni, rgn, tail, RGN_OR)) {
          DeleteObject(rgn);
          rgn = uni;
        } else {
          if (uni) DeleteObject(uni);
        }
        DeleteObject(tail);
      }
      if (rgn && !SetWindowRgn(hwnd, rgn, TRUE)) {
        DeleteObject(rgn);
      }
      g_rgn_ww = ww;
      g_rgn_hh = hh;
      g_rgn_tail = g_tail_x;
    }
    return g_tail_x != prev_tail;
  }
  if (ww != g_rgn_ww || hh != g_rgn_hh) {
    const int rad = ToastScale(16);
    HRGN rgn = CreateRoundRectRgn(0, 0, ww + 1, hh + 1, rad, rad);
    if (rgn && !SetWindowRgn(hwnd, rgn, TRUE)) {
      DeleteObject(rgn);
    }
    g_rgn_ww = ww;
    g_rgn_hh = hh;
  }
  return false;
}

void ArmDismissTimer(HWND hwnd, UINT ms) {
  if (g_timer) {
    KillTimer(hwnd, g_timer);
    g_timer = 0;
  }
  if (ms == 0) {
    ms = kDefaultMs;
  }
  g_timer = SetTimer(hwnd, 1, ms, nullptr);
}

LRESULT CALLBACK ToastProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_SETCURSOR:
      if (g_clickable) {
        SetCursor(LoadCursor(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_LBUTTONUP:
      if (g_clickable && g_on_click) {
        auto fn = std::move(g_on_click);
        g_on_click = nullptr;
        g_clickable = false;
        if (g_timer) {
          KillTimer(hwnd, g_timer);
          g_timer = 0;
        }
        DestroyWindow(hwnd);
        fn();
        return 0;
      }
      break;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);

      if (g_speech) {
        // White comic bubble: soft shadow, warm light border, tail down
        // toward the pet, dark text. Matches the 3D vinyl-toy look.
        const int mx = SpeechMargin();
        const int my = SpeechMargin();
        const int rad = ToastScale(14);
        RECT body{mx, my, rc.right - mx, my + SpeechBodyH()};
        const bool has_tail = g_tail_x >= 0;
        const int tail_x = has_tail ? g_tail_x : (rc.right / 2);
        HGDIOBJ null_pen = GetStockObject(NULL_PEN);
        HBRUSH sh_br = CreateSolidBrush(RGB(197, 203, 213));
        HGDIOBJ old = SelectObject(hdc, sh_br);
        HGDIOBJ old_sh_pen = SelectObject(hdc, null_pen);
        RoundRect(hdc, body.left + ToastScale(1), body.top + ToastScale(2),
                  body.right + ToastScale(1), body.bottom + ToastScale(2),
                  rad, rad);
        SelectObject(hdc, old_sh_pen);
        SelectObject(hdc, old);
        DeleteObject(sh_br);

        HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(206, 199, 190));
        HGDIOBJ old_br = SelectObject(hdc, br);
        HGDIOBJ old_pen = SelectObject(hdc, pen);
        RoundRect(hdc, body.left, body.top, body.right, body.bottom, rad,
                  rad);
        if (has_tail) {
          const POINT pts[3] = {
              {tail_x - ToastScale(7), body.bottom - 1},
              {tail_x + ToastScale(7), body.bottom - 1},
              {tail_x, body.bottom + SpeechTailH()}};
          Polygon(hdc, pts, 3);
        }
        SelectObject(hdc, old_pen);
        SelectObject(hdc, old_br);
        DeleteObject(pen);
        DeleteObject(br);
        if (has_tail) {
          // Erase the border segment across the tail base so body and tail
          // read as one bubble.
          HPEN seam = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
          HGDIOBJ old_seam = SelectObject(hdc, seam);
          MoveToEx(hdc, tail_x - ToastScale(6), body.bottom - 1, nullptr);
          LineTo(hdc, tail_x + ToastScale(6), body.bottom - 1);
          SelectObject(hdc, old_seam);
          DeleteObject(seam);
        }

        HFONT font = CreateFontW(-ToastScale(13), 0, 0, 0, FW_MEDIUM, FALSE,
                                 FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                 L"Microsoft YaHei UI");
        HGDIOBJ old_f = SelectObject(hdc, font);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(46, 48, 54));
        RECT text = body;
        InflateRect(&text, -ToastScale(14), 0);
        DrawTextW(hdc, g_text.c_str(), -1, &text,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(hdc, old_f);
        DeleteObject(font);
        EndPaint(hwnd, &ps);
        return 0;
      }

      // Deep space acrylic capsule background with glow border
      HBRUSH br = CreateSolidBrush(RGB(20, 25, 36));
      HPEN pen = CreatePen(PS_SOLID, 1,
                           g_clickable ? RGB(59, 130, 246) : RGB(62, 76, 106));
      HGDIOBJ old_br = SelectObject(hdc, br);
      HGDIOBJ old_pen = SelectObject(hdc, pen);
      const int rad = ToastScale(16);
      RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, rad, rad);
      SelectObject(hdc, old_pen);
      SelectObject(hdc, old_br);
      DeleteObject(pen);
      DeleteObject(br);

      // Subtle top inner specular rim
      HPEN glow = CreatePen(PS_SOLID, 1, RGB(78, 96, 132));
      HGDIOBJ old_glow = SelectObject(hdc, glow);
      MoveToEx(hdc, rc.left + rad, rc.top + 1, nullptr);
      LineTo(hdc, rc.right - rad, rc.top + 1);
      SelectObject(hdc, old_glow);
      DeleteObject(glow);

      HFONT font = CreateFontW(-ToastScale(13), 0, 0, 0, FW_MEDIUM, FALSE,
                               FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                               L"Microsoft YaHei UI");
      HGDIOBJ old_f = SelectObject(hdc, font);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, g_clickable ? RGB(96, 165, 250) : RGB(241, 245, 255));
      RECT text = rc;
      InflateRect(&text, -ToastScale(12), -ToastScale(4));
      DrawTextW(hdc, g_text.c_str(), -1, &text,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
      SelectObject(hdc, old_f);
      DeleteObject(font);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_TIMER:
      if (wparam == 1) {
        if (g_timer) {
          KillTimer(hwnd, g_timer);
          g_timer = 0;
        }
        DestroyWindow(hwnd);
      } else if (wparam == 2) {
        if (g_follow && IsWindow(g_follow)) {
          const bool tail_changed =
              PlaceToastWindow(hwnd, g_follow, g_clear_above);
          if (g_speech && tail_changed) {
            InvalidateRect(hwnd, nullptr, FALSE);
          }
          // Keep speech in the desktop band while following the pet — owner-only
          // popups float in the app Z-order and cover browsers (market: Fences /
          // Rainmeter OnDesktop chrome stays under APPWINDOWs).
          if (!IsAttachedToDesktop(hwnd)) {
            AttachOverlayToDesktop(hwnd, true);
          }
          RaiseOverlayInDesktopBand(hwnd);
        } else if (g_speech && g_anim_alpha) {
          SetLayeredWindowAttributes(hwnd, 0, 235, LWA_ALPHA);
          g_anim_alpha = false;
        }
      }
      return 0;
    case WM_DESTROY:
      if (hwnd == g_hwnd) {
        g_hwnd = nullptr;
        g_follow = nullptr;
        g_clear_above = nullptr;
        g_on_click = nullptr;
        g_clickable = false;
        g_speech = false;
        g_tail_x = -1;
        g_rgn_tail = -1;
        g_show_tick = 0;
        g_anim_alpha = false;
        g_rgn_ww = 0;
        g_rgn_hh = 0;
        g_last_x = 0x7fffffff;
        g_last_y = 0x7fffffff;
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void ShowToastImpl(HWND anchor, HWND clear_above, const std::wstring& text,
                   UINT duration_ms, std::function<void()> on_click,
                   bool speech = false) {
  if (text.empty()) {
    return;
  }
  // 1. 先安全销毁旧 toast 实例，避免 DestroyWindow 同步触发 WM_DESTROY 冲掉新状态
  if (g_hwnd) {
    HWND old = g_hwnd;
    g_hwnd = nullptr;
    g_rgn_ww = 0;
    g_rgn_hh = 0;
    g_rgn_tail = -1;
    g_last_x = 0x7fffffff;
    g_last_y = 0x7fffffff;
    if (g_timer) {
      KillTimer(old, g_timer);
      g_timer = 0;
    }
    KillTimer(old, 2);
    DestroyWindow(old);
  }
  // 2. 赋值本次最新的跟随与显示状态
  g_text = text;
  g_follow = (anchor && IsWindow(anchor)) ? anchor : nullptr;
  g_clear_above =
      (clear_above && IsWindow(clear_above)) ? clear_above : nullptr;
  g_on_click = std::move(on_click);
  g_clickable = static_cast<bool>(g_on_click);
  g_speech = speech;
  g_tail_x = -1;
  g_show_tick = GetTickCount();
  g_anim_alpha = false;
  HINSTANCE inst = GetModuleHandleW(nullptr);
  if (!g_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ToastProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    g_reg = true;
  }
  {
    g_dpi = ResolveToastDpi(g_follow);
    g_hh = g_speech ? SpeechWindowH() : ToastScale(38);
    HDC screen = GetDC(nullptr);
    g_ww = MeasureToastWidth(screen, g_text);
    ReleaseDC(nullptr, screen);
  }
  // Pet speech must SoftSeat to Progman/WorkerW (same as the pet). Creating
  // with pet as owner does NOT put the popup in the desktop band — it still
  // rises in the normal APPWINDOW Z-order and covers the browser.
  g_hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClass, L"",
      WS_POPUP, 0, 0, g_ww, g_hh, nullptr, nullptr, inst, nullptr);
  if (!g_hwnd) {
    return;
  }
  PlaceToastWindow(g_hwnd, g_follow, g_clear_above);
  SetLayeredWindowAttributes(g_hwnd, 0, (g_speech && g_follow) ? 110 : 235,
                             LWA_ALPHA);
  if (g_follow) {
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    AttachOverlayToDesktop(g_hwnd, true);
    RaiseOverlayInDesktopBand(g_hwnd);
  } else {
    // 桌面覆盖层规范：非跟随 Toast 不得抢占 HWND_TOPMOST，置于桌面层即可
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    AttachOverlayToDesktop(g_hwnd, true);
    RaiseOverlayInDesktopBand(g_hwnd);
  }
  InvalidateRect(g_hwnd, nullptr, TRUE);
  ArmDismissTimer(g_hwnd, duration_ms ? duration_ms
                                      : (g_clickable ? kActionMs : kDefaultMs));
  if (g_follow) {
    // Speech follows at 30ms so the pop-in and the tail track smoothly.
    SetTimer(g_hwnd, 2, g_speech ? 30 : 50, nullptr);
  }
}

void UpdateToastTextImpl(const std::wstring& text, UINT duration_ms) {
  if (text.empty()) {
    return;
  }
  if (!g_hwnd || !IsWindow(g_hwnd)) {
    ShowToastImpl(nullptr, nullptr, text, duration_ms ? duration_ms : 4000,
                  nullptr);
    return;
  }
  g_text = text;
  g_on_click = nullptr;
  g_clickable = false;
  HDC screen = GetDC(nullptr);
  const int nw = MeasureToastWidth(screen, g_text);
  ReleaseDC(nullptr, screen);
  if (nw != g_ww) {
    g_ww = nw;
    PlaceToastWindow(g_hwnd, g_follow, g_clear_above);
  }
  InvalidateRect(g_hwnd, nullptr, TRUE);
  ArmDismissTimer(g_hwnd, duration_ms ? duration_ms : 4000);
}

}  // namespace

void ShowToast(const std::wstring& text) {
  ShowToastImpl(nullptr, nullptr, text, kDefaultMs, nullptr);
}

void ShowToastNear(HWND anchor, const std::wstring& text, HWND clear_above) {
  ShowToastImpl(anchor, clear_above, text, kDefaultMs, nullptr, true);
}

void ShowToastTimed(const std::wstring& text, UINT duration_ms) {
  ShowToastImpl(nullptr, nullptr, text, duration_ms, nullptr);
}

void ShowActionToast(const std::wstring& text, std::function<void()> on_click) {
  ShowToastImpl(nullptr, nullptr, text, kActionMs, std::move(on_click));
}

void UpdateToastText(const std::wstring& text, UINT duration_ms) {
  UpdateToastTextImpl(text, duration_ms);
}
