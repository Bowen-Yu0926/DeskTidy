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

int MeasureToastWidth(HDC hdc, const std::wstring& text, bool clickable) {
  RECT m{0, 0, 0, 0};
  HFONT font = CreateFontW(-ToastScale(13), 0, 0, 0, FW_MEDIUM, FALSE, FALSE,
                           FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
  HGDIOBJ old_f = SelectObject(hdc, font);
  DrawTextW(hdc, text.c_str(), -1, &m, DT_CALCRECT | DT_SINGLELINE);
  SelectObject(hdc, old_f);
  DeleteObject(font);
  // 可点击时右侧预留「›」行动暗示的位置，文字不与箭头挤在一起。
  const int need =
      (m.right - m.left) + ToastScale(clickable ? 52 : 36);
  // 上限放宽到 620：长路径靠 DT_PATH_ELLIPSIS 中间省略保住文件名，
  // 宽度太窄时省略点会吃掉过多目录层级、看不出保存位置。
  return (std::max)(ToastScale(280), (std::min)(need, ToastScale(620)));
}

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
    x = work.left + (work.right - work.left - ww) / 2;
    y = work.top + ToastScale(28);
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
      const int pen_w = (std::max)(
          1, ToastScale(g_pressed ? 2 : (g_hover && g_clickable ? 2 : 1)));
      HPEN pen = CreatePen(PS_SOLID, pen_w, g_clickable ? action_c : edge_c);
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
      HPEN glow = CreatePen(PS_SOLID, 1, sheen_c);
      HGDIOBJ old_glow = SelectObject(hdc, glow);
      MoveToEx(hdc, rc.left + rad / 2, rc.top + 1, nullptr);
      LineTo(hdc, rc.right - rad / 2, rc.top + 1);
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
      InflateRect(&text, -ToastScale(12), -ToastScale(4));
      if (g_clickable) {
        text.right -= ToastScale(16);  // 「›」预留位（见测宽）
      }
      // DT_PATH_ELLIPSIS 中间省略：长路径保住末尾文件名，长文案
      // 保住结尾的行动词（如「— 点击更新」），不像尾省略那样
      // 把最关键的信息切掉。
      DrawTextW(hdc, g_text.c_str(), -1, &text,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
      if (g_clickable) {
        SetTextColor(hdc, action_c);
        RECT chev{rc.right - ToastScale(24), rc.top, rc.right - ToastScale(8),
                  rc.bottom};
        DrawTextW(hdc, L"›", -1, &chev,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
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
        DestroyWindow(hwnd);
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
                   UINT duration_ms, std::function<void()> on_click) {
  if (text.empty()) {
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
    g_hh = ToastScale(38);
    HDC screen = GetDC(nullptr);
    g_ww = MeasureToastWidth(screen, g_text, g_clickable);
    ReleaseDC(nullptr, screen);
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
    // 无主题槽时保持原 235。
    theme_surface::Palette pal;
    const BYTE alpha = theme_surface::CurrentPalette(&pal)
                           ? static_cast<BYTE>(pal.bubble_alpha)
                           : static_cast<BYTE>(235);
    SetLayeredWindowAttributes(g_hwnd, 0, alpha, LWA_ALPHA);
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
  InvalidateRect(g_hwnd, nullptr, TRUE);
  RaiseToastUiaNotification(g_hwnd, g_text);
  // 默认停留按文案长度缩放（显式 duration 不动）：短提示 2.2s，
  // 长路径/长句每多一字 +70ms、上限 5.2s——旧口径长文案与「已复制」
  // 同为 2.2s，读不完。悬停暂停见 WM_MOUSEMOVE。
  UINT ms = duration_ms;
  if (ms == 0) {
    if (g_clickable) {
      ms = kActionMs;
    } else {
      const int extra =
          (std::max)(0, static_cast<int>(g_text.size()) - 14) * 70;
      ms = static_cast<UINT>(
          (std::min)(5200, static_cast<int>(kDefaultMs) + extra));
    }
  }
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
      SetLayeredWindowAttributes(g_hwnd, 0,
                                 static_cast<BYTE>(pal.bubble_alpha),
                                 LWA_ALPHA);
    }
    // 圆角随预设形态变化：强制重建窗体 region，否则新绘制圆角与
    // 旧 region 不一致（非跟随 toast 没有 50ms 跟随 tick 兜底）。
    g_rgn_ww = 0;
    g_rgn_hh = 0;
    PlaceToastWindow(g_hwnd, g_follow, g_clear_above);
    InvalidateRect(g_hwnd, nullptr, TRUE);
  }
}
