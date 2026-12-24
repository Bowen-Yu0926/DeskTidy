#include "first_run.h"

#include "autostart.h"

#include "app_prefs.h"
#include "display_geom.h"
#include "i18n.h"
#include "log.h"
#include "paths_util.h"
#include "update_check.h"
#include "theme_surface.h"

#include <windowsx.h>

#include <algorithm>
#include <fstream>
#include <string>

namespace {

constexpr wchar_t kTipClass[] = L"DeskTidyNativeFirstRunTip";
bool g_tip_class = false;

struct TipCtx {
  std::wstring body;
  int step = 0;
  int total = 4;
  bool done = false;
  bool next = false;
  bool skip = false;
  bool open_settings = false;
  int dpi = 96;
  int pressed = -1;  // 0 = next, 1 = skip, -1 = none
  RECT btn_next{};
  RECT btn_skip{};
};

int S(const TipCtx* ctx, int v) {
  return MulDiv(v, ctx ? ctx->dpi : 96, 96);
}

HFONT TipFont(int px, int weight) {
  return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                     CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                     L"Microsoft YaHei UI");
}

// 首运行引导仅 accent 联动（底维持中性，DESIGN）：主按钮 accent 底
// + on-accent 字；无预设槽时原 mist 蓝兜底。
void DrawMistButton(HDC hdc, const TipCtx* ctx, const RECT& rc,
                    const std::wstring& text, bool primary, bool pressed) {
  theme_surface::Palette pal;
  const bool themed = theme_surface::CurrentPalette(&pal);
  COLORREF fill = primary ? (themed ? theme_surface::ButtonFill(pal.accent)
                                    : RGB(0x4F, 0x7E, 0xC4))
                          : RGB(0xFF, 0xFF, 0xFF);
  if (pressed) {
    // Pressed wash toward ink (same direction as toast/capture
    // pressed states); previously the card fired on button-up with
    // no press visual at all.
    fill = theme_surface::Blend(fill, RGB(0x22, 0x30, 0x3E), 0.16f);
  }
  const COLORREF border = primary ? fill : RGB(0xDC, 0xE3, 0xE9);
  const COLORREF fg =
      primary ? (themed ? pal.on_accent : RGB(0xFF, 0xFF, 0xFF))
              : RGB(0x22, 0x30, 0x3E);
  HBRUSH br = CreateSolidBrush(fill);
  HPEN pen = CreatePen(PS_SOLID, 1, border);
  HGDIOBJ oldb = SelectObject(hdc, br);
  HGDIOBJ oldp = SelectObject(hdc, pen);
  const int rad = S(ctx, 10);
  RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, rad, rad);
  SelectObject(hdc, oldb);
  SelectObject(hdc, oldp);
  DeleteObject(br);
  DeleteObject(pen);
  SetBkMode(hdc, TRANSPARENT);
  SetTextColor(hdc, fg);
  HFONT font = TipFont(S(ctx, 13), FW_MEDIUM);
  HGDIOBJ oldf = SelectObject(hdc, font);
  RECT tr = rc;
  DrawTextW(hdc, text.c_str(), -1, &tr,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
  SelectObject(hdc, oldf);
  DeleteObject(font);
}

void ActivateNext(HWND hwnd, TipCtx* ctx) {
  ctx->next = true;
  if (ctx->step + 1 >= ctx->total) {
    ctx->open_settings = true;
  }
  DestroyWindow(hwnd);
}

LRESULT CALLBACK TipProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* ctx =
      reinterpret_cast<TipCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_CREATE: {
      auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
      ctx = static_cast<TipCtx*>(cs->lpCreateParams);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));
      return 0;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      HBRUSH bg = CreateSolidBrush(RGB(0xED, 0xF1, 0xF4));
      FillRect(hdc, &rc, bg);
      DeleteObject(bg);

      const int m = S(ctx, 10);
      RECT card{m, m, rc.right - m, rc.bottom - m};
      HBRUSH card_br = CreateSolidBrush(RGB(0xFF, 0xFF, 0xFF));
      HPEN card_pen = CreatePen(PS_SOLID, 1, RGB(0xDC, 0xE3, 0xE9));
      HGDIOBJ oldb = SelectObject(hdc, card_br);
      HGDIOBJ oldp = SelectObject(hdc, card_pen);
      const int rad = S(ctx, 14);
      RoundRect(hdc, card.left, card.top, card.right, card.bottom, rad, rad);
      SelectObject(hdc, oldb);
      SelectObject(hdc, oldp);
      DeleteObject(card_br);
      DeleteObject(card_pen);

      // left inlay (theme accent)
      theme_surface::Palette pal;
      const bool themed = theme_surface::CurrentPalette(&pal);
      HBRUSH inl =
          CreateSolidBrush(themed ? pal.accent : RGB(0x4F, 0x7E, 0xC4));
      RECT ir{card.left, card.top + S(ctx, 8),
              card.left + (std::max)(2, S(ctx, 3)), card.bottom - S(ctx, 8)};
      FillRect(hdc, &ir, inl);
      DeleteObject(inl);

      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, RGB(0x22, 0x30, 0x3E));
      const std::wstring head = TrFmt(
          "firstrun_title", std::to_wstring(ctx ? ctx->step + 1 : 1),
          std::to_wstring(ctx ? ctx->total : 4));
      RECT hr{card.left + S(ctx, 18), card.top + S(ctx, 14),
              card.right - S(ctx, 18), card.top + S(ctx, 40)};
      HFONT font = TipFont(S(ctx, 16), FW_BOLD);
      HGDIOBJ oldf = SelectObject(hdc, font);
      DrawTextW(hdc, head.c_str(), -1, &hr,
                DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
      SelectObject(hdc, oldf);
      DeleteObject(font);

      SetTextColor(hdc, RGB(0x5C, 0x71, 0x85));
      RECT br{card.left + S(ctx, 18), card.top + S(ctx, 48),
              card.right - S(ctx, 18), card.bottom - S(ctx, 60)};
      if (ctx && !ctx->body.empty()) {
        HFONT body_font = TipFont(S(ctx, 13), FW_NORMAL);
        HGDIOBJ old_body = SelectObject(hdc, body_font);
        DrawTextW(hdc, ctx->body.c_str(), -1, &br, DT_LEFT | DT_WORDBREAK);
        SelectObject(hdc, old_body);
        DeleteObject(body_font);
      }

      if (ctx) {
        // Button widths sized for the longer English labels
        // ("Open Settings" / "Skip"); zh labels centre as before.
        ctx->btn_next = {card.right - S(ctx, 232), card.bottom - S(ctx, 48),
                         card.right - S(ctx, 112), card.bottom - S(ctx, 18)};
        ctx->btn_skip = {card.right - S(ctx, 104), card.bottom - S(ctx, 48),
                         card.right - S(ctx, 18), card.bottom - S(ctx, 18)};
        const std::wstring next_label =
            ctx->step + 1 >= ctx->total ? Tr("firstrun_open_settings")
                                        : Tr("firstrun_next");
        DrawMistButton(hdc, ctx, ctx->btn_next, next_label, true,
                       ctx->pressed == 0);
        DrawMistButton(hdc, ctx, ctx->btn_skip, Tr("firstrun_skip"), false,
                       ctx->pressed == 1);
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_LBUTTONDOWN: {
      if (!ctx) {
        return 0;
      }
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ctx->pressed = PtInRect(&ctx->btn_next, pt)   ? 0
                     : PtInRect(&ctx->btn_skip, pt) ? 1
                                                    : -1;
      if (ctx->pressed >= 0) {
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      if (!ctx) {
        return 0;
      }
      // Fire only the button the press started on (drag-off cancels),
      // matching the bubble/menu/capture pressed semantics.
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const int pressed = ctx->pressed;
      ctx->pressed = -1;
      if (GetCapture() == hwnd) {
        ReleaseCapture();
      }
      if (pressed == 0 && PtInRect(&ctx->btn_next, pt)) {
        ActivateNext(hwnd, ctx);
      } else if (pressed == 1 && PtInRect(&ctx->btn_skip, pt)) {
        ctx->skip = true;
        DestroyWindow(hwnd);
      } else {
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (ctx && ctx->pressed >= 0) {
        ctx->pressed = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_KEYDOWN:
      // Keyboard exit parity with the layout editor: Enter = next,
      // Esc = skip. Previously only Alt+F4 (WM_CLOSE) escaped.
      if (ctx && wparam == VK_RETURN) {
        ActivateNext(hwnd, ctx);
        return 0;
      }
      if (ctx && wparam == VK_ESCAPE) {
        ctx->skip = true;
        DestroyWindow(hwnd);
        return 0;
      }
      break;
    case WM_COMMAND:
      // IsDialogMessage may translate Enter/Esc into IDOK/IDCANCEL
      // before WM_KEYDOWN is seen.
      if (ctx && LOWORD(wparam) == IDOK) {
        ActivateNext(hwnd, ctx);
        return 0;
      }
      if (ctx && LOWORD(wparam) == IDCANCEL) {
        ctx->skip = true;
        DestroyWindow(hwnd);
        return 0;
      }
      break;
    case WM_CLOSE:
      if (ctx) {
        ctx->skip = true;
      }
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      if (ctx) {
        ctx->done = true;
      }
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool ShowTipCard(HWND owner, TipCtx* ctx) {
  if (!g_tip_class) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TipProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0xED, 0xF1, 0xF4));
    wc.lpszClassName = kTipClass;
    RegisterClassExW(&wc);
    g_tip_class = true;
  }
  const RECT work = PrimaryWorkArea();
  // The card used to be a fixed 440x300 device px with fixed fonts:
  // at 150-200% it rendered at half size with tiny text. Scale the
  // whole card by the work-area DPI (paint metrics go through S()).
  ctx->dpi = DpiAtPoint(
      {(work.left + work.right) / 2, (work.top + work.bottom) / 2});
  if (ctx->dpi <= 0) {
    ctx->dpi = 96;
  }
  const int ww = S(ctx, 440);
  const int hh = S(ctx, 300);
  HWND tip = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kTipClass,
      Tr("firstrun_window_title").c_str(), WS_POPUP | WS_CLIPCHILDREN,
      work.left + S(ctx, 48), work.top + S(ctx, 72), ww, hh, owner, nullptr,
      GetModuleHandleW(nullptr), ctx);
  if (!tip) {
    return false;
  }
  ShowWindow(tip, SW_SHOW);
  SetForegroundWindow(tip);
  MSG msg{};
  BOOL gm = 0;
  while (!ctx->done && (gm = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
    if (!IsDialogMessageW(tip, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  if (!ctx->done && gm == 0) {
    PostQuitMessage(static_cast<int>(msg.wParam));
  }
  if (IsWindow(tip)) {
    SetWindowLongPtrW(tip, GWLP_USERDATA, 0);
    DestroyWindow(tip);
  }
  return ctx->next && !ctx->skip;
}

}  // namespace

void MaybeShowFirstRun(HWND owner) {
  AppPrefs prefs = LoadAppPrefs();
  const std::wstring marker = JoinPath(NativeDataDir(), L"firstrun.done");
  const bool legacy_marker =
      GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES;

  // U6 upgrade detection: log a new-features tip when the product version
  // changed since the previous run (Python upgrade path skips the guide for
  // existing profiles and surfaces changes via update notification).
  const std::wstring cur_ver = NativeProductVersion();
  if (!prefs.last_seen_version.empty() && prefs.last_seen_version != cur_ver) {
    LogLine(L"[first_run] upgrade detected %s -> %s",
            prefs.last_seen_version.c_str(), cur_ver.c_str());
  }

  // Legacy firstrun.done (old installs) migrates to the settings field so the
  // guide is not re-shown on upgrade (Python first_run_guide_done).
  if (legacy_marker && !prefs.first_run_guide_done) {
    prefs.first_run_guide_done = true;
    SaveAppPrefs(prefs);
  }

  if (prefs.first_run_guide_done) {
    if (prefs.last_seen_version != cur_ver) {
      prefs.last_seen_version = cur_ver;
      SaveAppPrefs(prefs);
    }
    return;
  }

  // 文案口径与现行实现对齐（hotkey_store 默认值 / 托盘菜单 / 宠物
  // 右键三项 / 气泡簇·灵动岛二选一 / 六主题 / 验证器二维码导出），
  // 中英走 i18n 词典 firstrun_body1..4。首次整理、藏系统图标、默认
  // 开机自启在 app.cpp 启动流程里先于本引导执行，跳过引导不取消
  // 它们——第 2 卡明示且给出关闭路径。
  const char* body_keys[] = {"firstrun_body1", "firstrun_body2",
                             "firstrun_body3", "firstrun_body4"};

  bool open_settings = false;
  for (int i = 0; i < 4; ++i) {
    TipCtx ctx;
    ctx.body = Tr(body_keys[i]);
    ctx.step = i;
    ctx.total = 4;
    const bool cont = ShowTipCard(owner, &ctx);
    if (ctx.open_settings) {
      open_settings = true;
    }
    if (!cont || ctx.skip) {
      break;
    }
  }

  // 重新读取最新磁盘偏好，避免覆盖引导期间用户改过的其他字段；
  // 也不再无条件强开开机自启（尊重用户设置）。
  AppPrefs latest = LoadAppPrefs();
  latest.first_run_guide_done = true;
  latest.last_seen_version = cur_ver;
  SaveAppPrefs(latest);

  std::ofstream out(marker);
  out << "1\n";
  if (open_settings && owner) {
    ShowWindow(owner, SW_SHOW);
    SetForegroundWindow(owner);
  }
}
