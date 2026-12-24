#include "toast.h"

#include "desktop_shell.h"
#include "display_geom.h"
#include "theme_surface.h"

#include <ole2.h>
#include <UIAutomation.h>
#include <oleauto.h>

#include <algorithm>
#include <functional>
#include <string>

#pragma comment(lib, "Uiautomationcore.lib")

namespace {

constexpr wchar_t kClass[] = L"DeskTidyNativeToast";
constexpr UINT kDefaultMs = 2200;
constexpr UINT kActionMs = 8000;

HWND g_hwnd = nullptr;
UINT_PTR g_timer = 0;
bool g_reg = false;
std::wstring g_text;
HWND g_follow = nullptr;       // optional pet HWND — reposition while visible
HWND g_clear_above = nullptr;  // window the toast must stay clear of
std::function<void()> g_on_click;
bool g_clickable = false;
bool g_hover = false;    // pointer over the toast: dismiss timer paused
bool g_pressed = false;  // clickable toast held down
// Enter/exit fade (round 3): the toast used to pop in/out instantly
// while the bubble cluster fades+rises over 180ms ease-out. Alpha
// only (the window is LWA_ALPHA), timer 3 runs only during the
// 180ms enter / 160ms exit; reduced motion snaps straight to the
// target, as on the island/dock.
BYTE g_alpha_target = 235;
bool g_fade_active = false;
bool g_fading_out = false;
DWORD g_fade_tick = 0;
int g_fade_from = 235;
int g_ww = 280;
int g_hh = 38;
int g_dpi = 96;
int g_rgn_ww = 0;
int g_rgn_hh = 0;
int g_last_x = 0x7fffffff;
int g_last_y = 0x7fffffff;

// Minimal UIA provider for the toast window (AUDIT5 A1, first step):
// name = toast text, control type = text, live setting = assertive, so
// UiaRaiseNotificationEvent can announce operation results (copy done,
// save failed, …) to screen readers. Static singleton: UIA may hold a
// reference past the toast's destruction, and the next toast reuses the
// same provider with fresh text. Full fragment/tree providers for the
// other self-drawn surfaces remain a separate, larger project.
class ToastUiaProvider : public IRawElementProviderSimple {
 public:
  static ToastUiaProvider* Instance() {
    static ToastUiaProvider provider;
    return &provider;
  }
  void SetHwnd(HWND hwnd) { hwnd_ = hwnd; }

  // IUnknown (static lifetime: refcount is bookkeeping only)
  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  ULONG STDMETHODCALLTYPE Release() override {
    return static_cast<ULONG>(InterlockedDecrement(&refs_));
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (!out) {
      return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IRawElementProviderSimple) {
      *out = static_cast<IRawElementProviderSimple*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

  // IRawElementProviderSimple
  HRESULT STDMETHODCALLTYPE get_ProviderOptions(
      ProviderOptions* options) override {
    if (!options) {
      return E_POINTER;
    }
    *options = ProviderOptions_ServerSideProvider;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown** out)
      override {
    if (!out) {
      return E_POINTER;
    }
    *out = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id,
                                             VARIANT* out) override {
    if (!out) {
      return E_POINTER;
    }
    VariantInit(out);
    if (id == UIA_NamePropertyId) {
      out->vt = VT_BSTR;
      out->bstrVal = SysAllocString(g_text.c_str());
      return out->bstrVal ? S_OK : E_OUTOFMEMORY;
    }
    if (id == UIA_ControlTypePropertyId) {
      out->vt = VT_I4;
      out->lVal = UIA_TextControlTypeId;
      return S_OK;
    }
    if (id == UIA_IsControlElementPropertyId ||
        id == UIA_IsContentElementPropertyId) {
      out->vt = VT_BOOL;
      out->boolVal = VARIANT_TRUE;
      return S_OK;
    }
    if (id == UIA_LiveSettingPropertyId) {
      out->vt = VT_I4;
      out->lVal = Assertive;  // LiveSetting enum: Off/Polite/Assertive
      return S_OK;
    }
    return S_OK;  // VT_EMPTY: not supported, UIA falls back to host
  }
  HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(
      IRawElementProviderSimple** out) override {
    if (!out) {
      return E_POINTER;
    }
    *out = nullptr;
    if (hwnd_ && IsWindow(hwnd_)) {
      return UiaHostProviderFromHwnd(hwnd_, out);
    }
    return S_OK;
  }

 private:
  LONG refs_ = 1;
  HWND hwnd_ = nullptr;
};

void RaiseToastUiaNotification(HWND hwnd, const std::wstring& text) {
  if (!hwnd || text.empty() || !UiaClientsAreListening()) {
    return;
  }
  ToastUiaProvider* provider = ToastUiaProvider::Instance();
  provider->SetHwnd(hwnd);
  BSTR display = SysAllocString(text.c_str());
  BSTR activity = SysAllocString(L"desktidy.toast");
  if (display && activity) {
    UiaRaiseNotificationEvent(provider, NotificationKind_Other,
                              NotificationProcessing_ImportantMostRecent,
                              display, activity);
  }
  if (display) {
    SysFreeString(display);
  }
  if (activity) {
    SysFreeString(activity);
  }
}

int ToastScale(int v) { return MulDiv(v, g_dpi, 96); }

// Corner radius follows the preset morphology (obsidian 14 … cloud /
// liquid_glass clamped to the 38px pill limit 19) instead of a fixed
// 14 on every theme; unthemed (deskNote) keeps the DESIGN 14.
int ToastRadius() {
  theme_surface::Palette pal;
  const int r = theme_surface::CurrentPalette(&pal) ? pal.radius : 14;
  return ToastScale((std::max)(14, (std::min)(19, r)));
}

RECT ResolveToastWorkArea(HWND anchor) {
  if (anchor && IsWindow(anchor)) {
    RECT ar{};
    if (GetWindowRect(anchor, &ar)) {
      return WorkAreaAtPoint(
          {(ar.left + ar.right) / 2, (ar.top + ar.bottom) / 2});
    }
  }
  return PrimaryWorkArea();
}

int ResolveToastDpi(HWND anchor) {
  const RECT work = ResolveToastWorkArea(anchor);
  if (anchor && IsWindow(anchor)) {
    RECT ar{};
    if (GetWindowRect(anchor, &ar)) {
      return static_cast<int>(
          DpiAtPoint({(ar.left + ar.right) / 2, (ar.top + ar.bottom) / 2}));
    }
  }
  return static_cast<int>(
      DpiAtPoint({(work.left + work.right) / 2, (work.top + work.bottom) / 2}));
}

// Toast size. Single-line text keeps the 38px pill (long paths rely
// on DT_PATH_ELLIPSIS to keep the file name). Text with explicit
// newlines (hotkey conflicts, installer path, log export, missing
// deskTerm) used to be drawn DT_SINGLELINE into that pill: the
// newline rendered as a gap/box and everything after it was clipped
// or ellipsized away, losing exactly the actionable half. Those now
// wrap at the width cap and the window grows by lines.
SIZE MeasureToastSize(HDC hdc, const std::wstring& text, bool clickable,
                      const RECT& work) {
  HFONT font = CreateFontW(-ToastScale(13), 0, 0, 0, FW_MEDIUM, FALSE, FALSE,
                           FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
  HGDIOBJ old_f = SelectObject(hdc, font);
  const int pad_x = ToastScale(clickable ? 52 : 36);
  const int max_w = ToastScale(620);
  SIZE out{0, ToastScale(38)};
  if (text.find(L'\n') == std::wstring::npos) {
    RECT m{0, 0, 0, 0};
    DrawTextW(hdc, text.c_str(), -1, &m, DT_CALCRECT | DT_SINGLELINE);
    // 可点击时右侧预留「›」行动暗示的位置，文字不与箭头挤在一起。
    // 上限放宽到 620：长路径靠 DT_PATH_ELLIPSIS 中间省略保住文件名，
    // 宽度太窄时省略点会吃掉过多目录层级、看不出保存位置。
    out.cx = (std::max)(ToastScale(280),
                        (std::min)(static_cast<int>(m.right - m.left) + pad_x, max_w));
  } else {
    RECT m{0, 0, max_w - pad_x, 0};
    DrawTextW(hdc, text.c_str(), -1, &m,
              DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL);
    out.cx = (std::max)(ToastScale(280),
                        (std::min)(static_cast<int>(m.right - m.left) + pad_x, max_w));
    // Re-measure at the chosen width: a narrower box wraps more.
    RECT m2{0, 0, out.cx - pad_x, 0};
    DrawTextW(hdc, text.c_str(), -1, &m2,
              DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL);
    const int work_h = (std::max)(1, static_cast<int>(work.bottom - work.top));
    const int fit_h = (std::max)(ToastScale(38), work_h - ToastScale(8));
    const int max_h = (std::min)(fit_h, (std::max)(ToastScale(120), work_h / 2));
    out.cy = (std::max)(ToastScale(38),
                        (std::min)(static_cast<int>(m2.bottom - m2.top) +
                                       ToastScale(16),
                                   max_h));
  }
  SelectObject(hdc, old_f);
  DeleteObject(font);
  return out;
}

bool ToastIsMultiline() { return g_text.find(L'\n') != std::wstring::npos; }

void PlaceToastWindow(HWND hwnd, HWND anchor, HWND clear_above) {
  if (!hwnd) {
    return;
  }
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
  } else {
    const RECT work = PrimaryWorkArea();
    const int margin = ToastScale(4);
    x = work.left + (work.right - work.left - ww) / 2;
    y = work.top + ToastScale(28);
    x = (std::max)(static_cast<int>(work.left + margin),
                   (std::min)(x, static_cast<int>(work.right - ww - margin)));
    y = (std::max)(static_cast<int>(work.top + margin),
                   (std::min)(y, static_cast<int>(work.bottom - hh - margin)));
  }
  if (x != g_last_x || y != g_last_y || ww != g_rgn_ww || hh != g_rgn_hh) {
    SetWindowPos(hwnd, nullptr, x, y, ww, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    g_last_x = x;
    g_last_y = y;
  }
  if (ww != g_rgn_ww || hh != g_rgn_hh) {
    const int rad = ToastRadius() * 2;  // 直径；圆角见 ToastRadius
    HRGN rgn = CreateRoundRectRgn(0, 0, ww + 1, hh + 1, rad, rad);
    if (rgn && !SetWindowRgn(hwnd, rgn, TRUE)) {
      DeleteObject(rgn);
    }
    g_rgn_ww = ww;
    g_rgn_hh = hh;
  }
}

void ApplyToastAlpha(HWND hwnd, int alpha) {
  alpha = (std::max)(0, (std::min)(255, alpha));
  SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(alpha), LWA_ALPHA);
}

int CurrentToastAlpha() {
  if (!g_fade_active) {
    return g_alpha_target;
  }
  const DWORD dur = g_fading_out ? 160 : 180;
  const DWORD el = GetTickCount() - g_fade_tick;
  if (el >= dur) {
    return g_fading_out ? 0 : g_alpha_target;
  }
  const float t = el / static_cast<float>(dur);
  const float e = 1.f - (1.f - t) * (1.f - t);  // ease-out, bubble口径
  const int to = g_fading_out ? 0 : g_alpha_target;
  return static_cast<int>(g_fade_from + (to - g_fade_from) * e + 0.5f);
}

void StartToastFade(HWND hwnd, bool out) {
  g_fade_from = CurrentToastAlpha();
  g_fading_out = out;
  g_fade_active = true;
  g_fade_tick = GetTickCount();
  SetTimer(hwnd, 3, 16, nullptr);
}

// Hover/click during the exit fade means the user still wants the
// toast: cancel the fade and restore full alpha (the dismiss timer
// stays paused by hover, re-armed on leave as before).
void CancelToastFadeOut(HWND hwnd) {
  if (g_fade_active && g_fading_out) {
    g_fade_active = false;
    g_fading_out = false;
    KillTimer(hwnd, 3);
    ApplyToastAlpha(hwnd, g_alpha_target);
  }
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
  if (msg == WM_GETOBJECT &&
      static_cast<long>(lparam) == UiaRootObjectId) {
    ToastUiaProvider* provider = ToastUiaProvider::Instance();
    provider->SetHwnd(hwnd);
    return UiaReturnRawElementProvider(hwnd, wparam, lparam, provider);
  }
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
    case WM_MOUSEMOVE:
      CancelToastFadeOut(hwnd);
      if (!g_hover) {
        // 悬停暂停消失计时：长文案/可点 toast 读到一半被收走是
        // 最常见的 toast UE 问题；离开后给一段续读/决策时间。
        g_hover = true;
        if (g_timer) {
          KillTimer(hwnd, g_timer);
          g_timer = 0;
        }
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, TRUE);
      }
      return 0;
    case WM_MOUSELEAVE:
      if (g_hover) {
        g_hover = false;
        g_pressed = false;
        ArmDismissTimer(hwnd, g_clickable ? 2500 : 1200);
        InvalidateRect(hwnd, nullptr, TRUE);
      }
      return 0;
    case WM_LBUTTONDOWN:
      CancelToastFadeOut(hwnd);
      if (g_clickable) {
        g_pressed = true;
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
      }
      // 非可点 toast 点击即关闭：窗体本就挡住下方桌面点击，给用户
      // 主动收走的手段，而不是只能等计时（悬停暂停后尤其）。
      DestroyWindow(hwnd);
      return 0;
    case WM_LBUTTONUP:
      // Fire only when the press started on the toast: previously a
      // press begun elsewhere and released over a clickable toast
      // triggered its action with no press visual ever shown.
      if (g_clickable && g_pressed && g_on_click) {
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

      // 成套主题派生：底 = bg_mid（GDI 面取中点色，整窗 alpha =
      // bubble_alpha 见 ShowToastImpl），字 = title，边 = edge 色
      // 合成到中点底。槽为空（deskNote）保持原深色兜底。
      // 可点击态：正文仍用 ink（accent 作文字压 bg_mid 云白仅
      // 3.97:1，低于 4.5），强调只落在边框与右侧「›」上，且经
      // AccentForBase 调整到对底 ≥4.5——行动暗示靠箭头 + 手型
      // 光标，不靠把整行字染成低对比的 accent。
      theme_surface::Palette pal;
      const bool themed = theme_surface::CurrentPalette(&pal);
      const COLORREF bg_c = themed ? pal.bg_mid : RGB(17, 20, 25);
      const COLORREF edge_c =
          themed ? theme_surface::CompositeOver(
                       theme_surface::RgbOf(pal.edge),
                       theme_surface::AlphaOf(pal.edge), bg_c)
                 : RGB(52, 63, 79);
      const COLORREF action_c =
          themed ? theme_surface::AccentForBase(pal.accent, bg_c)
                 : RGB(147, 180, 249);
      // 按压态：底向 accent 混 18% 确认按下（此前可点 toast 只有
      // 手型光标，按下/悬停与静止无视觉区别）。
      const COLORREF fill_c =
          g_pressed ? theme_surface::Blend(bg_c, action_c, 0.18f) : bg_c;
      HBRUSH br = CreateSolidBrush(fill_c);
      // Hover thickens the rim for plain toasts too: hover pauses
      // the dismiss timer and click dismisses, but neither had any
      // visual signal on a non-clickable toast.
      const int pen_w = (std::max)(
          1, ToastScale(g_pressed ? 2 : (g_hover ? 2 : 1)));
      HPEN pen = CreatePen(PS_SOLID, pen_w,
                           g_clickable ? action_c
                           : g_hover   ? theme_surface::Blend(edge_c,
                                                              action_c, 0.45f)
                                       : edge_c);
      HGDIOBJ old_br = SelectObject(hdc, br);
      HGDIOBJ old_pen = SelectObject(hdc, pen);
      const int rad = ToastRadius() * 2;  // 直径，与窗体 region 一致
      RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, rad, rad);
      SelectObject(hdc, old_pen);
      SelectObject(hdc, old_br);
      DeleteObject(pen);
      DeleteObject(br);

      // 顶部内高光：sheen 色合成到中点底（无主题时原辉光色）。
      const COLORREF sheen_c =
          themed ? theme_surface::CompositeOver(
                       theme_surface::RgbOf(pal.sheen),
                       theme_surface::AlphaOf(pal.sheen), fill_c)
                 : RGB(70, 84, 110);
      HPEN glow = CreatePen(PS_SOLID, (std::max)(1, ToastScale(1)),
                            sheen_c);
      HGDIOBJ old_glow = SelectObject(hdc, glow);
      MoveToEx(hdc, rc.left + rad / 2, rc.top + ToastScale(1), nullptr);
      LineTo(hdc, rc.right - rad / 2, rc.top + ToastScale(1));
      SelectObject(hdc, old_glow);
      DeleteObject(glow);

      HFONT font = CreateFontW(-ToastScale(13), 0, 0, 0, FW_MEDIUM, FALSE,
                               FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                               L"Microsoft YaHei UI");
      HGDIOBJ old_f = SelectObject(hdc, font);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, themed ? pal.ink : RGB(238, 242, 247));
      RECT text = rc;
      // Multiline: DT_VCENTER is single-line only, so centre by
      // insetting half the measured slack (window = text + 16).
      InflateRect(&text, -ToastScale(12),
                  -ToastScale(ToastIsMultiline() ? 8 : 4));
      if (g_clickable) {
        text.right -= ToastScale(16);  // 「›」预留位（见测宽）
      }
      // DT_PATH_ELLIPSIS 中间省略：长路径保住末尾文件名，长文案
      // 保住结尾的行动词（如「— 点击更新」），不像尾省略那样
      // 把最关键的信息切掉。
      if (ToastIsMultiline()) {
        DrawTextW(hdc, g_text.c_str(), -1, &text,
                  DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_EDITCONTROL);
      } else {
        DrawTextW(hdc, g_text.c_str(), -1, &text,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
      }
      if (g_clickable) {
        // Vector chevron instead of the › glyph: the font glyph sat
        // on the text baseline (optically high in the 38px pill)
        // and its stroke weight varied with the fallback font.
        const int cx = rc.right - ToastScale(16);
        const int cy = (rc.top + rc.bottom) / 2;
        const int hw = ToastScale(3);
        const int hh = ToastScale(5);
        HPEN chev_pen = CreatePen(
            PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND,
            (std::max)(1, ToastScale(2)), action_c);
        HGDIOBJ old_chev = SelectObject(hdc, chev_pen);
        MoveToEx(hdc, cx - hw, cy - hh, nullptr);
        LineTo(hdc, cx + hw, cy);
        LineTo(hdc, cx - hw, cy + hh);
        SelectObject(hdc, old_chev);
        DeleteObject(chev_pen);
      }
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
        if (g_hover) {
          return 0;
        }
        if (SystemReducedMotion()) {
          DestroyWindow(hwnd);
        } else {
          StartToastFade(hwnd, /*out=*/true);
        }
      } else if (wparam == 3) {
        const DWORD dur = g_fading_out ? 160 : 180;
        if (!g_fade_active || GetTickCount() - g_fade_tick >= dur) {
          const bool out = g_fading_out;
          g_fade_active = false;
          g_fading_out = false;
          KillTimer(hwnd, 3);
          if (out) {
            DestroyWindow(hwnd);
          } else {
            ApplyToastAlpha(hwnd, g_alpha_target);
          }
        } else {
          ApplyToastAlpha(hwnd, CurrentToastAlpha());
        }
      } else if (wparam == 2) {
        if (g_follow && IsWindow(g_follow)) {
          PlaceToastWindow(hwnd, g_follow, g_clear_above);
          // Keep the toast in the desktop band while following its anchor —
          // owner-only popups float in the app Z-order and cover browsers
          // (market: Fences / Rainmeter OnDesktop chrome stays under
          // APPWINDOWs).
          if (!IsAttachedToDesktop(hwnd)) {
            AttachOverlayToDesktop(hwnd, true);
          }
          RaiseOverlayInDesktopBand(hwnd);
        }
      }
      return 0;
    case WM_DESTROY:
      if (hwnd == g_hwnd) {
        ToastUiaProvider::Instance()->SetHwnd(nullptr);
        UiaReturnRawElementProvider(hwnd, 0, 0, nullptr);
        g_hwnd = nullptr;
        g_follow = nullptr;
        g_clear_above = nullptr;
        g_on_click = nullptr;
        g_clickable = false;
        g_hover = false;
        g_pressed = false;
        g_fade_active = false;
        g_fading_out = false;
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

UINT ComputeDefaultToastMs(const std::wstring& text, bool clickable) {
  if (clickable) {
    return kActionMs;
  }
  const int extra = (std::max)(0, static_cast<int>(text.size()) - 14) * 70;
  return static_cast<UINT>(
      (std::min)(5200, static_cast<int>(kDefaultMs) + extra));
}

void ShowToastImpl(HWND anchor, HWND clear_above, const std::wstring& text,
                   UINT duration_ms, std::function<void()> on_click) {
  if (text.empty()) {
    return;
  }
  // Same toast again while it is still up (repeated organize/lock
  // feedback, double hotkey): coalesce into the visible one — cancel
  // any exit fade and re-arm the dismiss timer instead of destroying
  // and re-fading an identical pill (flicker + repeated UIA announce).
  // Clickable toasts only coalesce when the new one is also clickable
  // with the same text; its action replaces the old one.
  if (g_hwnd && IsWindow(g_hwnd) && text == g_text &&
      static_cast<bool>(on_click) == g_clickable) {
    CancelToastFadeOut(g_hwnd);
    if (on_click) {
      g_on_click = std::move(on_click);
    }
    const UINT ms =
        duration_ms == 0 ? ComputeDefaultToastMs(g_text, g_clickable)
                         : duration_ms;
    if (!g_hover) {
      ArmDismissTimer(g_hwnd, ms);
    }
    return;
  }
  // 1. 先安全销毁旧 toast 实例，避免 DestroyWindow 同步触发 WM_DESTROY 冲掉新状态
  if (g_hwnd) {
    HWND old = g_hwnd;
    g_hwnd = nullptr;
    g_rgn_ww = 0;
    g_rgn_hh = 0;
    g_last_x = 0x7fffffff;
    g_last_y = 0x7fffffff;
    if (g_timer) {
      KillTimer(old, g_timer);
      g_timer = 0;
    }
    KillTimer(old, 2);
    KillTimer(old, 3);
    DestroyWindow(old);
  }
  // 2. 赋值本次最新的跟随与显示状态
  g_text = text;
  g_follow = (anchor && IsWindow(anchor)) ? anchor : nullptr;
  g_clear_above =
      (clear_above && IsWindow(clear_above)) ? clear_above : nullptr;
  g_on_click = std::move(on_click);
  g_clickable = static_cast<bool>(g_on_click);
  g_hover = false;
  g_pressed = false;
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
    const RECT work = ResolveToastWorkArea(g_follow);
    HDC screen = GetDC(nullptr);
    const SIZE sz = MeasureToastSize(screen, g_text, g_clickable, work);
    ReleaseDC(nullptr, screen);
    g_ww = sz.cx;
    g_hh = sz.cy;
  }
  // Anchored toasts must SoftSeat to Progman/WorkerW (same as the pet).
  // Creating with the anchor as owner does NOT put the popup in the
  // desktop band — it still rises in the normal APPWINDOW Z-order and
  // covers the browser.
  // Window title carries the toast text: it is the accessible name
  // MSAA/UIA host fallbacks read (the window is never captioned).
  g_hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClass,
      g_text.c_str(), WS_POPUP, 0, 0, g_ww, g_hh, nullptr, nullptr, inst,
      nullptr);
  if (!g_hwnd) {
    return;
  }
  PlaceToastWindow(g_hwnd, g_follow, g_clear_above);
  {
    // 整窗 alpha = bubble_alpha（云白 232 … 琉璃 196 … 曜石 244）；
    // 无主题槽时保持原 235。进场从约 110/235 比例淡入（说话气泡
    // pop-in 同口径），reduced-motion 直达目标 alpha。
    theme_surface::Palette pal;
    g_alpha_target = theme_surface::CurrentPalette(&pal)
                         ? static_cast<BYTE>(pal.bubble_alpha)
                         : static_cast<BYTE>(235);
    g_fade_active = false;
    g_fading_out = false;
    if (SystemReducedMotion()) {
      ApplyToastAlpha(g_hwnd, g_alpha_target);
    } else {
      g_fade_from = g_alpha_target * 110 / 235;
      g_fade_active = true;
      g_fading_out = false;
      g_fade_tick = GetTickCount();
      ApplyToastAlpha(g_hwnd, g_fade_from);
    }
  }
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
  if (g_fade_active) {
    // Enter fade starts at reveal, not at creation.
    g_fade_tick = GetTickCount();
    SetTimer(g_hwnd, 3, 16, nullptr);
  }
  InvalidateRect(g_hwnd, nullptr, TRUE);
  RaiseToastUiaNotification(g_hwnd, g_text);
  // 默认停留按文案长度缩放（显式 duration 不动）：短提示 2.2s，
  // 长路径/长句每多一字 +70ms、上限 5.2s——旧口径长文案与「已复制」
  // 同为 2.2s，读不完。悬停暂停见 WM_MOUSEMOVE。
  const UINT ms =
      duration_ms == 0 ? ComputeDefaultToastMs(g_text, g_clickable)
                       : duration_ms;
  ArmDismissTimer(g_hwnd, ms);
  if (g_follow) {
    SetTimer(g_hwnd, 2, 50, nullptr);
  }
}

}  // namespace

void ShowToast(const std::wstring& text) {
  // 0 = 默认停留（按文案长度缩放，见 ShowToastImpl）。
  ShowToastImpl(nullptr, nullptr, text, 0, nullptr);
}

void ShowToastTimed(const std::wstring& text, UINT duration_ms) {
  ShowToastImpl(nullptr, nullptr, text, duration_ms, nullptr);
}

void ShowActionToast(const std::wstring& text, std::function<void()> on_click) {
  ShowToastImpl(nullptr, nullptr, text, kActionMs, std::move(on_click));
}

void RefreshToastTheme() {
  if (g_hwnd && IsWindow(g_hwnd)) {
    theme_surface::Palette pal;
    if (theme_surface::CurrentPalette(&pal)) {
      g_alpha_target = static_cast<BYTE>(pal.bubble_alpha);
      if (!g_fade_active) {
        ApplyToastAlpha(g_hwnd, g_alpha_target);
      }
      // Mid-fade: CurrentToastAlpha already targets the new alpha.
    }
    // 圆角随预设形态变化：强制重建窗体 region，否则新绘制圆角与
    // 旧 region 不一致（非跟随 toast 没有 50ms 跟随 tick 兜底）。
    g_rgn_ww = 0;
    g_rgn_hh = 0;
    PlaceToastWindow(g_hwnd, g_follow, g_clear_above);
    InvalidateRect(g_hwnd, nullptr, TRUE);
  }
}
