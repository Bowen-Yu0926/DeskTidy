#include "totp_add_dialog.h"

#include <commctrl.h>

#include <cctype>

#include <string>

#include "log.h"

#pragma comment(lib, "comctl32.lib")

namespace {

constexpr wchar_t kDlgClass[] = L"DeskTidyTotpAddDlg";

constexpr int kBaseW = 460;
constexpr int kBaseH = 340;

// 控件 ID
constexpr int kIdUri = 1001;
constexpr int kIdTitle = 1002;
constexpr int kIdIssuer = 1003;
constexpr int kIdSecret = 1004;
constexpr int kIdOk = 1005;
constexpr int kIdCancel = 1006;

std::wstring GetText(HWND edit) {
  if (!edit) return L"";
  const int len = GetWindowTextLengthW(edit);
  if (len <= 0) return L"";
  std::wstring out(len + 1, L'\0');
  GetWindowTextW(edit, out.data(), len + 1);
  out.resize(len);
  return out;
}

std::string WideToUtf8(const std::wstring& w) {
  if (w.empty()) return "";
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(),
                                    static_cast<int>(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(),
                      n, nullptr, nullptr);
  return s;
}

std::wstring Utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                    static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(),
                      n);
  return w;
}

}  // namespace

// ── 公开入口 ──────────────────────────────────────────────────────────────

bool TotpAddDialog::Show(HWND owner, HINSTANCE instance, totp::OtpauthEntry* entry) {
  if (!entry) return false;

  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kDlgClass;
    RegisterClassExW(&wc);
    registered = true;
  }

  TotpAddDialog dlg;
  dlg.owner_ = owner;

  // 以主窗口 DPI 为准
  HDC screen = GetDC(nullptr);
  dlg.dpi_ = screen ? GetDeviceCaps(screen, LOGPIXELSX) : 96;
  if (screen) ReleaseDC(nullptr, screen);
  if (dlg.dpi_ < 96) dlg.dpi_ = 96;

  auto S = [&](int px) { return MulDiv(px, dlg.dpi_, 96); };

  // 居中于 owner
  RECT owner_rc{};
  if (owner && GetWindowRect(owner, &owner_rc)) {
    // ok
  } else {
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &owner_rc, 0);
  }
  const int w = S(kBaseW);
  const int h = S(kBaseH);
  const int x = owner_rc.left + ((owner_rc.right - owner_rc.left) - w) / 2;
  const int y = owner_rc.top + ((owner_rc.bottom - owner_rc.top) - h) / 2;

  dlg.hwnd_ = CreateWindowExW(
      WS_EX_DLGMODALFRAME, kDlgClass, L"添加验证器",
      WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h, owner, nullptr, instance,
      &dlg);
  if (!dlg.hwnd_) return false;

  SetWindowLongPtrW(dlg.hwnd_, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(&dlg));

  dlg.BuildControls();
  dlg.Layout();

  EnableWindow(owner, FALSE);
  ShowWindow(dlg.hwnd_, SW_SHOW);
  UpdateWindow(dlg.hwnd_);

  MSG msg{};
  while (!dlg.done_ && GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (!IsDialogMessageW(dlg.hwnd_, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  EnableWindow(owner, TRUE);
  SetForegroundWindow(owner);

  dlg.DestroyControls();
  if (dlg.hwnd_) {
    DestroyWindow(dlg.hwnd_);
    dlg.hwnd_ = nullptr;
  }

  if (dlg.ok_) {
    *entry = dlg.result_;
  }
  return dlg.ok_;
}

// ── 控件 ──────────────────────────────────────────────────────────────────

void TotpAddDialog::BuildControls() {
  auto mk_font = [this](int pt, bool bold) -> HFONT {
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(pt, dpi_, 72);
    lf.lfWeight = bold ? FW_SEMIBOLD : FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
    return CreateFontIndirectW(&lf);
  };

  font_ = mk_font(9, false);
  font_bold_ = mk_font(9, true);

  const DWORD edit_style =
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_LEFT;

  label_hint_ = CreateWindowExW(
      0, L"STATIC",
      L"粘贴 otpauth:// 链接，或手动填写下方三项：",
      WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0, hwnd_, nullptr, nullptr,
      nullptr);

  edit_uri_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0,
                              0, 0, hwnd_, reinterpret_cast<HMENU>(kIdUri),
                              nullptr, nullptr);
  SendMessageW(edit_uri_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"otpauth://totp/..."));

  edit_title_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0,
                                0, 0, hwnd_, reinterpret_cast<HMENU>(kIdTitle),
                                nullptr, nullptr);
  SendMessageW(edit_title_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"名称，例如 GitHub"));

  edit_issuer_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(kIdIssuer), nullptr, nullptr);
  SendMessageW(edit_issuer_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"服务方，例如 github.com（可选）"));

  edit_secret_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(kIdSecret), nullptr, nullptr);
  SendMessageW(edit_secret_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"Base32 密钥，例如 JBSWY3DPEHPK3PXP"));

  btn_ok_ = CreateWindowExW(
      0, L"BUTTON", L"确定",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(kIdOk), nullptr, nullptr);

  btn_cancel_ = CreateWindowExW(
      0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
      0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(kIdCancel), nullptr, nullptr);

  for (HWND h : {label_hint_, edit_uri_, edit_title_, edit_issuer_, edit_secret_,
                 btn_ok_, btn_cancel_}) {
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
  }

  SetFocus(edit_uri_);
}

void TotpAddDialog::DestroyControls() {
  if (font_) DeleteObject(font_);
  if (font_bold_) DeleteObject(font_bold_);
  font_ = font_bold_ = nullptr;
}

void TotpAddDialog::Layout() {
  if (!hwnd_) return;

  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int w = rc.right - rc.left;
  const int margin = MulDiv(16, dpi_, 96);
  const int row_h = MulDiv(26, dpi_, 96);
  const int gap = MulDiv(8, dpi_, 96);
  const int btn_h = MulDiv(30, dpi_, 96);
  const int btn_w = MulDiv(88, dpi_, 96);

  int y = margin;

  MoveWindow(label_hint_, margin, y, w - margin * 2, MulDiv(20, dpi_, 96),
             TRUE);
  y += MulDiv(24, dpi_, 96);

  MoveWindow(edit_uri_, margin, y, w - margin * 2, row_h, TRUE);
  y += row_h + gap;

  MoveWindow(edit_title_, margin, y, w - margin * 2, row_h, TRUE);
  y += row_h + gap;

  MoveWindow(edit_issuer_, margin, y, w - margin * 2, row_h, TRUE);
  y += row_h + gap;

  MoveWindow(edit_secret_, margin, y, w - margin * 2, row_h, TRUE);
  y += row_h + gap * 2;

  const int btn_y = rc.bottom - margin - btn_h;
  MoveWindow(btn_cancel_, w - margin - btn_w, btn_y, btn_w, btn_h, TRUE);
  MoveWindow(btn_ok_, w - margin - btn_w * 2 - gap, btn_y, btn_w, btn_h, TRUE);
}

// ── 提交 ──────────────────────────────────────────────────────────────────

bool TotpAddDialog::Commit() {
  const std::wstring uri = GetText(edit_uri_);
  const std::wstring title = GetText(edit_title_);
  const std::wstring issuer = GetText(edit_issuer_);
  const std::wstring secret = GetText(edit_secret_);

  totp::OtpauthEntry entry;

  if (!uri.empty()) {
    // 优先用 otpauth URI（信息最完整）
    if (!totp::ParseOtpauthUri(WideToUtf8(uri), &entry)) {
      MessageBoxW(hwnd_, L"otpauth 链接无法解析，请检查是否完整复制。",
                  L"格式错误", MB_ICONWARNING | MB_OK);
      SetFocus(edit_uri_);
      return false;
    }
  } else if (!secret.empty()) {
    // 手动填写
    std::string s = WideToUtf8(secret);
    std::string clean;
    for (char c : s) {
      if (c != ' ' && c != '=' && c != '\t') {
        clean.push_back(static_cast<char>(toupper(static_cast<unsigned char>(c))));
      }
    }
    std::vector<BYTE> probe;
    if (!totp::Base32Decode(clean, &probe)) {
      MessageBoxW(hwnd_,
                  L"密钥不是合法的 Base32（只能包含 A-Z 和 2-7）。",
                  L"格式错误", MB_ICONWARNING | MB_OK);
      SetFocus(edit_secret_);
      return false;
    }
    if (title.empty()) {
      MessageBoxW(hwnd_, L"请填写名称，便于在列表里区分。", L"缺少信息",
                  MB_ICONWARNING | MB_OK);
      SetFocus(edit_title_);
      return false;
    }
    entry.title = title;
    entry.issuer = issuer;
    entry.secret = clean;
    entry.params = totp::Params{};
  } else {
    MessageBoxW(hwnd_, L"请粘贴 otpauth 链接，或填写名称与 Base32 密钥。",
                L"缺少信息", MB_ICONWARNING | MB_OK);
    SetFocus(edit_uri_);
    return false;
  }

  result_ = entry;
  return true;
}

// ── 消息处理 ──────────────────────────────────────────────────────────────

LRESULT CALLBACK TotpAddDialog::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                        LPARAM lparam) {
  TotpAddDialog* self =
      reinterpret_cast<TotpAddDialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (self) {
    return self->HandleMessage(msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT TotpAddDialog::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_COMMAND: {
      const int id = LOWORD(wparam);
      if (id == kIdOk) {
        if (Commit()) {
          ok_ = true;
          done_ = true;
        }
        return 0;
      }
      if (id == kIdCancel) {
        ok_ = false;
        done_ = true;
        return 0;
      }
      break;
    }

    case WM_KEYDOWN:
      if (wparam == VK_ESCAPE) {
        ok_ = false;
        done_ = true;
        return 0;
      }
      break;

    case WM_CLOSE:
      ok_ = false;
      done_ = true;
      return 0;

    case WM_SIZE:
      Layout();
      return 0;

    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// ============================================================================
// 解锁对话框：输入账号密码以派生主密钥
// ============================================================================

namespace {

constexpr wchar_t kUnlockClass[] = L"DeskTidyTotpUnlockDlg";
constexpr int kIdPass = 2001;
constexpr int kIdUnlockOk = 2002;
constexpr int kIdUnlockCancel = 2003;

struct UnlockCtx {
  HWND hwnd = nullptr;
  HWND edit = nullptr;
  HWND ok = nullptr;
  HWND cancel = nullptr;
  bool done = false;
  bool ok_result = false;
  std::wstring password;
  HFONT font = nullptr;
  int dpi = 96;
};

LRESULT CALLBACK UnlockProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  UnlockCtx* ctx =
      reinterpret_cast<UnlockCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

  switch (msg) {
    case WM_COMMAND: {
      if (!ctx) break;
      const int id = LOWORD(wparam);
      if (id == kIdUnlockOk) {
        const int len = GetWindowTextLengthW(ctx->edit);
        std::wstring text(len + 1, L'\0');
        GetWindowTextW(ctx->edit, text.data(), len + 1);
        text.resize(len);
        if (text.empty()) {
          MessageBoxW(hwnd, L"请输入账号密码。", L"解锁验证器",
                      MB_ICONWARNING | MB_OK);
          SetFocus(ctx->edit);
          return 0;
        }
        ctx->password = std::move(text);
        ctx->ok_result = true;
        ctx->done = true;
        return 0;
      }
      if (id == kIdUnlockCancel) {
        ctx->ok_result = false;
        ctx->done = true;
        return 0;
      }
      break;
    }

    case WM_KEYDOWN:
      if (!ctx) break;
      if (wparam == VK_ESCAPE) {
        ctx->ok_result = false;
        ctx->done = true;
        return 0;
      }
      break;

    case WM_CLOSE:
      if (ctx) {
        ctx->ok_result = false;
        ctx->done = true;
      }
      return 0;

    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

bool TotpAddDialog::AskPassword(HWND owner, HINSTANCE instance,
                                std::wstring* password) {
  if (!password) return false;

  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = UnlockProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kUnlockClass;
    RegisterClassExW(&wc);
    registered = true;
  }

  UnlockCtx ctx;
  HDC screen = GetDC(nullptr);
  ctx.dpi = screen ? GetDeviceCaps(screen, LOGPIXELSX) : 96;
  if (screen) ReleaseDC(nullptr, screen);
  if (ctx.dpi < 96) ctx.dpi = 96;

  auto sc = [&ctx](int px) { return MulDiv(px, ctx.dpi, 96); };

  const int w = sc(380);
  const int h = sc(180);

  RECT owner_rc{};
  if (owner && GetWindowRect(owner, &owner_rc)) {
    // ok
  } else {
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &owner_rc, 0);
  }
  const int x = owner_rc.left + ((owner_rc.right - owner_rc.left) - w) / 2;
  const int y = owner_rc.top + ((owner_rc.bottom - owner_rc.top) - h) / 2;

  ctx.hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kUnlockClass,
                             L"解锁验证器", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                             x, y, w, h, owner, nullptr, instance, nullptr);
  if (!ctx.hwnd) return false;

  SetWindowLongPtrW(ctx.hwnd, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(&ctx));

  LOGFONTW lf{};
  lf.lfHeight = -MulDiv(9, ctx.dpi, 72);
  lf.lfCharSet = DEFAULT_CHARSET;
  wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
  ctx.font = CreateFontIndirectW(&lf);

  const int margin = sc(16);

  HWND label = CreateWindowExW(
      0, L"STATIC",
      L"验证码已加密存储。请输入账号密码以解密（本机不会保存密码）。",
      WS_CHILD | WS_VISIBLE | SS_LEFT, margin, margin, w - margin * 2, sc(40),
      ctx.hwnd, nullptr, nullptr, nullptr);

  ctx.edit = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL, margin,
      margin + sc(46), w - margin * 2, sc(28), ctx.hwnd,
      reinterpret_cast<HMENU>(kIdPass), nullptr, nullptr);

  ctx.cancel = CreateWindowExW(
      0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
      w - margin - sc(80) * 2 - sc(8), h - margin - sc(30) - sc(30), sc(80),
      sc(30), ctx.hwnd, reinterpret_cast<HMENU>(kIdUnlockCancel), nullptr,
      nullptr);

  ctx.ok = CreateWindowExW(
      0, L"BUTTON", L"解锁", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                BS_DEFPUSHBUTTON,
      w - margin - sc(80), h - margin - sc(30) - sc(30), sc(80), sc(30),
      ctx.hwnd, reinterpret_cast<HMENU>(kIdUnlockOk), nullptr, nullptr);

  for (HWND c : {label, ctx.edit, ctx.ok, ctx.cancel}) {
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(ctx.font), TRUE);
  }

  SetFocus(ctx.edit);
  EnableWindow(owner, FALSE);
  ShowWindow(ctx.hwnd, SW_SHOW);
  UpdateWindow(ctx.hwnd);

  MSG msg{};
  while (!ctx.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (!IsDialogMessageW(ctx.hwnd, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  EnableWindow(owner, TRUE);
  SetForegroundWindow(owner);

  if (ctx.font) DeleteObject(ctx.font);
  DestroyWindow(ctx.hwnd);

  if (ctx.ok_result) {
    *password = std::move(ctx.password);
  }
  return ctx.ok_result;
}
