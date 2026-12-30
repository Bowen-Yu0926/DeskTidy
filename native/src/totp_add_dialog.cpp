#include "totp_add_dialog.h"
#include <chrono>

#include "i18n.h"
#include "paths_util.h"

#include <commctrl.h>

#include <cctype>
#include <memory>
#include <mutex>
#include <thread>

#include <string>

#include "log.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "toast.h"
#include "vault_http.h"

#pragma comment(lib, "comctl32.lib")

namespace {

// 后台解锁/登录线程与 UI 线程之间的共享状态。
struct UnlockState {
  std::mutex mu;
  bool busy = false;
  bool done = false;
  bool ok = false;
  VaultLoginError login_err = VaultLoginError::None;
  std::wstring err_msg;
  // 登录成功 remember 已发、等页面落盘 ack 后关窗（F2-6）。
  bool awaiting_remember_ack = false;
};


constexpr wchar_t kDlgClass[] = L"DeskTidyTotpAddDlg";

constexpr int kBaseW = 460;
constexpr int kBaseH = 340;

// 控件 ID（确定/取消使用标准 IDOK/IDCANCEL，确保 IsDialogMessageW 正确响应回车与 Esc）
constexpr int kIdUri = 1001;
constexpr int kIdTitle = 1002;
constexpr int kIdIssuer = 1003;
constexpr int kIdSecret = 1004;
constexpr int kIdOk = IDOK;
constexpr int kIdCancel = IDCANCEL;

// 计算居中参考矩形：仅当 owner 可见且有有效尺寸时居中于 owner，
// 否则居中于鼠标所在显示器的工作区（避免传入 0x0 隐藏消息窗导致坐标飞到左上角外）。
RECT CalcCenterWorkArea(HWND owner, int w, int h, int* out_x, int* out_y) {
  RECT work{};
  POINT cursor{};
  GetCursorPos(&cursor);
  HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon && GetMonitorInfoW(mon, &mi)) {
    work = mi.rcWork;
  } else {
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  }

  RECT ref = work;
  RECT owner_rc{};
  if (owner && IsWindowVisible(owner) && GetWindowRect(owner, &owner_rc) &&
      (owner_rc.right - owner_rc.left) > 32 &&
      (owner_rc.bottom - owner_rc.top) > 32) {
    ref = owner_rc;
  }
  int x = ref.left + ((ref.right - ref.left) - w) / 2;
  int y = ref.top + ((ref.bottom - ref.top) - h) / 2;
  if (x + w > work.right) x = work.right - w;
  if (y + h > work.bottom) y = work.bottom - h;
  if (x < work.left) x = work.left;
  if (y < work.top) y = work.top;
  *out_x = x;
  *out_y = y;
  return work;
}

std::wstring GetText(HWND edit) {
  if (!edit) return L"";
  const int len = GetWindowTextLengthW(edit);
  if (len <= 0) return L"";
  std::wstring out(len + 1, L'\0');
  GetWindowTextW(edit, out.data(), len + 1);
  out.resize(len);
  return out;
}

std::string WideToUtf8(const std::wstring& w) { return NarrowUtf8(w); }

std::wstring Utf8ToWide(const std::string& s) { return WidenUtf8(s); }

}  // namespace

namespace {

// 从 {"items":[{...},{...}]} 里逐个取出对象字符串。
// MistWebDialog 只提供扁平字段提取，这里补一个最小的数组遍历。
std::vector<std::wstring> ExtractJsonObjects(const std::wstring& json) {
  std::vector<std::wstring> out;

  const size_t items_key = json.find(L"\"items\"");
  if (items_key == std::wstring::npos) return out;

  size_t pos = json.find(L'[', items_key);
  if (pos == std::wstring::npos) return out;

  size_t i = pos + 1;
  bool in_str = false;
  int depth = 0;
  size_t obj_start = std::wstring::npos;

  for (; i < json.size(); ++i) {
    const wchar_t c = json[i];
    if (in_str) {
      if (c == L'\\' && i + 1 < json.size()) { ++i; continue; }
      if (c == L'"') in_str = false;
      continue;
    }
    if (c == L'"') { in_str = true; continue; }
    if (c == L'{') {
      if (depth == 0) obj_start = i;
      ++depth;
    } else if (c == L'}') {
      --depth;
      if (depth == 0 && obj_start != std::wstring::npos) {
        out.push_back(json.substr(obj_start, i - obj_start + 1));
        obj_start = std::wstring::npos;
      }
    } else if (c == L']' && depth == 0) {
      break;
    }
  }
  return out;
}

// 把一条 ok 消息里的单个条目解析成 OtpauthEntry。
// 支持两种来源：uri（otpauth 链接）或 secret（手动输入 Base32）。
// 失败时通过 *err 返回给前端展示的提示。
bool ParseOneEntry(const std::wstring& uri, const std::wstring& title,
                   const std::wstring& issuer, const std::wstring& secret,
                   totp::OtpauthEntry* out, std::wstring* err) {
  if (!out) return false;
  *out = totp::OtpauthEntry{};

  if (!uri.empty()) {
    if (!totp::ParseOtpauthUri(WideToUtf8(uri), out)) {
      if (err) *err = L"otpauth 链接无法解析，请检查是否完整复制。";
      return false;
    }
    // 前端可能补充了更友好的名称
    if (!title.empty()) out->title = title;
    if (!issuer.empty()) out->issuer = issuer;
    return true;
  }

  if (secret.empty()) {
    if (err) *err = L"请上传二维码图片、粘贴 otpauth 链接，或填写名称与 Base32 密钥。";
    return false;
  }

  std::string s = WideToUtf8(secret);
  std::string clean;
  for (char c : s) {
    if (c != ' ' && c != '=' && c != '\t' && c != '\r' && c != '\n') {
      clean.push_back(static_cast<char>(toupper(static_cast<unsigned char>(c))));
    }
  }
  std::vector<BYTE> probe;
  const bool valid_b32 = totp::Base32Decode(clean, &probe);
  if (!probe.empty()) SecureZeroMemory(probe.data(), probe.size());
  if (!s.empty()) SecureZeroMemory(s.data(), s.size());
  if (!valid_b32) {
    if (err) *err = L"密钥不是合法的 Base32（只能包含 A-Z 和 2-7）。";
    return false;
  }
  if (title.empty()) {
    if (err) *err = L"请填写名称，便于在列表里区分。";
    return false;
  }
  out->title = title;
  out->issuer = issuer;
  out->secret = clean;
  out->params = totp::Params{};
  return true;
}

}  // namespace

bool TotpAddDialog::Show(HWND owner, HINSTANCE instance,
                         std::vector<totp::OtpauthEntry>* entries) {
  if (!entries) return false;
  entries->clear();

  // 优先使用 Mist WebView2 现代卡片弹窗；无 WebView2 时降级为 Win32 原生对话框。
  const std::wstring html = MistFindAssetHtml(L"dialogs\\totp_add.html");
  if (!html.empty()) {
    bool mist_ui_ok = false;
    bool accepted = false;
    std::vector<totp::OtpauthEntry> parsed;

    MistWebDialog dlg;
    dlg.owner = (owner && IsWindowVisible(owner)) ? owner : nullptr;
    dlg.frameless = true;
    dlg.topmost = false;
    dlg.user_data_subdir = L"webview2-mist-msg";
    dlg.html_path = html;
    dlg.build_state = []() { return std::wstring(L"{\"type\":\"state\"}"); };
    dlg.on_message = [&](const std::wstring& json) -> bool {
      if (MistJsonStringField(json, L"type") != L"action") return false;
      const std::wstring id = MistJsonStringField(json, L"id");
      if (id == L"ready") {
        mist_ui_ok = true;
        MistWebDialogPushState(&dlg);
        return false;
      }
      mist_ui_ok = true;
      if (id == L"cancel") {
        return true;
      }
      if (id == L"ok") {
        std::vector<totp::OtpauthEntry> batch;
        std::wstring first_err;

        // 批量导入（扫码得到多个账号，或单条扫码统一走 items）
        const std::vector<std::wstring> objs = ExtractJsonObjects(json);
        if (!objs.empty()) {
          for (const auto& obj : objs) {
            const std::wstring uri = MistJsonStringField(obj, L"uri");
            const std::wstring title = MistJsonStringField(obj, L"title");
            const std::wstring issuer = MistJsonStringField(obj, L"issuer");
            const std::wstring secret = MistJsonStringField(obj, L"secret");

            totp::OtpauthEntry e;
            std::wstring err;
            if (ParseOneEntry(uri, title, issuer, secret, &e, &err)) {
              batch.push_back(std::move(e));
            } else if (first_err.empty()) {
              first_err = err;
            }
          }
          if (batch.empty()) {
            MistWebDialogPostJson(
                &dlg,
                (L"{\"type\":\"error\",\"message\":\"" +
                 MistJsonEscape(first_err.empty() ? L"没有可导入的账号。" : first_err) +
                 L"\"}").c_str());
            return false;
          }
        } else {
          // 兼容旧格式：扁平字段
          const std::wstring uri = MistJsonStringField(json, L"uri");
          const std::wstring title = MistJsonStringField(json, L"title");
          const std::wstring issuer = MistJsonStringField(json, L"issuer");
          const std::wstring secret = MistJsonStringField(json, L"secret");

          totp::OtpauthEntry e;
          std::wstring err;
          if (!ParseOneEntry(uri, title, issuer, secret, &e, &err)) {
            MistWebDialogPostJson(
                &dlg,
                (L"{\"type\":\"error\",\"message\":\"" +
                 MistJsonEscape(err) + L"\"}").c_str());
            return false;
          }
          batch.push_back(std::move(e));
        }

        parsed = std::move(batch);
        accepted = true;
        return true;
      }
      return false;
    };

    // 高度需容纳：标题 + 二维码上传区(68) + 状态栏 + 待导入清单(最高132)
    // + otpauth 输入 + 名称/服务方 + Base32 + 按钮。留足余量避免按钮被裁。
    MistWebDialogRun(&dlg, L"添加身份验证器", 468, 720);
    if (mist_ui_ok) {
      if (accepted) *entries = std::move(parsed);
      return accepted;
    }
  }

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

  const int w = S(kBaseW);
  const int h = S(kBaseH);
  int x = 0;
  int y = 0;
  CalcCenterWorkArea(owner, w, h, &x, &y);

  const bool visible_owner = owner && IsWindowVisible(owner);
  HWND parent_owner = visible_owner ? owner : nullptr;

  dlg.hwnd_ = CreateWindowExW(
      WS_EX_DLGMODALFRAME, kDlgClass, L"添加验证器",
      WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h, parent_owner, nullptr,
      instance, &dlg);
  if (!dlg.hwnd_) return false;

  SetWindowLongPtrW(dlg.hwnd_, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(&dlg));

  dlg.BuildControls();
  dlg.Layout();

  if (visible_owner) EnableWindow(owner, FALSE);
  ShowWindow(dlg.hwnd_, SW_SHOW);
  SetForegroundWindow(dlg.hwnd_);
  UpdateWindow(dlg.hwnd_);

  MSG msg{};
  while (!dlg.done_ && GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (!IsDialogMessageW(dlg.hwnd_, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  if (visible_owner) {
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
  }

  dlg.DestroyControls();
  if (dlg.hwnd_) {
    SetWindowLongPtrW(dlg.hwnd_, GWLP_USERDATA, 0);
    DestroyWindow(dlg.hwnd_);
    dlg.hwnd_ = nullptr;
  }

  if (dlg.ok_) {
    entries->clear();
    entries->push_back(dlg.result_);
  }
  return dlg.ok_;
}

// 兼容旧调用：只取第一条。
bool TotpAddDialog::Show(HWND owner, HINSTANCE instance,
                         totp::OtpauthEntry* entry) {
  if (!entry) return false;
  std::vector<totp::OtpauthEntry> list;
  if (!Show(owner, instance, &list) || list.empty()) return false;
  *entry = std::move(list.front());
  return true;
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

  edit_uri_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdUri)), nullptr, nullptr);
  SendMessageW(edit_uri_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"otpauth://totp/..."));

  edit_title_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdTitle)), nullptr,
      nullptr);
  SendMessageW(edit_title_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"名称，例如 GitHub"));

  edit_issuer_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdIssuer)), nullptr,
      nullptr);
  SendMessageW(edit_issuer_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"服务方，例如 github.com（可选）"));

  edit_secret_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"", edit_style, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdSecret)), nullptr,
      nullptr);
  SendMessageW(edit_secret_, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"Base32 密钥，例如 JBSWY3DPEHPK3PXP"));

  btn_ok_ = CreateWindowExW(
      0, L"BUTTON", L"确定",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdOk)), nullptr, nullptr);

  btn_cancel_ = CreateWindowExW(
      0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
      0, 0, 0, 0, hwnd_,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCancel)), nullptr,
      nullptr);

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
      if (c != ' ' && c != '=' && c != '\t' && c != '\r' && c != '\n') {
        clean.push_back(static_cast<char>(toupper(static_cast<unsigned char>(c))));
      }
    }
    std::vector<BYTE> probe;
    const bool valid_b32 = totp::Base32Decode(clean, &probe);
    if (!probe.empty()) SecureZeroMemory(probe.data(), probe.size());
    if (!s.empty()) SecureZeroMemory(s.data(), s.size());
    if (!valid_b32) {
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
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

// ============================================================================
// 解锁对话框：输入账号密码以派生主密钥
// ============================================================================

namespace {

constexpr wchar_t kUnlockClass[] = L"DeskTidyTotpUnlockDlg";
constexpr int kIdPass = 2001;
constexpr int kIdUnlockOk = IDOK;
constexpr int kIdUnlockCancel = IDCANCEL;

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
  const int h = sc(184);
  int x = 0;
  int y = 0;
  CalcCenterWorkArea(owner, w, h, &x, &y);

  const bool visible_owner = owner && IsWindowVisible(owner);
  HWND parent_owner = visible_owner ? owner : nullptr;

  ctx.hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kUnlockClass,
                             L"解锁验证器", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                             x, y, w, h, parent_owner, nullptr, instance,
                             nullptr);
  if (!ctx.hwnd) return false;

  SetWindowLongPtrW(ctx.hwnd, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(&ctx));

  LOGFONTW lf{};
  lf.lfHeight = -MulDiv(9, ctx.dpi, 72);
  lf.lfCharSet = DEFAULT_CHARSET;
  wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
  ctx.font = CreateFontIndirectW(&lf);

  RECT cli{};
  GetClientRect(ctx.hwnd, &cli);
  const int cw = cli.right - cli.left;
  const int ch = cli.bottom - cli.top;
  const int margin = sc(16);
  const int btn_w = sc(80);
  const int btn_h = sc(30);
  const int btn_y = ch - margin - btn_h;

  HWND label = CreateWindowExW(
      0, L"STATIC",
      L"验证码已加密存储。请输入账号密码以解密（本机不会保存密码）。",
      WS_CHILD | WS_VISIBLE | SS_LEFT, margin, margin, cw - margin * 2, sc(38),
      ctx.hwnd, nullptr, nullptr, nullptr);

  ctx.edit = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL, margin,
      margin + sc(44), cw - margin * 2, sc(28), ctx.hwnd,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdPass)), nullptr, nullptr);

  ctx.cancel = CreateWindowExW(
      0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
      cw - margin - btn_w, btn_y, btn_w, btn_h, ctx.hwnd,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdUnlockCancel)), nullptr,
      nullptr);

  ctx.ok = CreateWindowExW(
      0, L"BUTTON", L"解锁", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                BS_DEFPUSHBUTTON,
      cw - margin - btn_w * 2 - sc(8), btn_y, btn_w, btn_h, ctx.hwnd,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdUnlockOk)), nullptr,
      nullptr);

  for (HWND c : {label, ctx.edit, ctx.ok, ctx.cancel}) {
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(ctx.font), TRUE);
  }

  if (visible_owner) EnableWindow(owner, FALSE);
  ShowWindow(ctx.hwnd, SW_SHOW);
  SetForegroundWindow(ctx.hwnd);
  SetFocus(ctx.edit);
  UpdateWindow(ctx.hwnd);

  MSG msg{};
  while (!ctx.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (!IsDialogMessageW(ctx.hwnd, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  if (visible_owner) {
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
  }

  if (ctx.edit) SetWindowTextW(ctx.edit, L"");
  if (ctx.font) DeleteObject(ctx.font);
  SetWindowLongPtrW(ctx.hwnd, GWLP_USERDATA, 0);
  DestroyWindow(ctx.hwnd);

  if (ctx.ok_result) {
    *password = std::move(ctx.password);
  }
  return ctx.ok_result;
}

bool TotpAddDialog::ShowAccountDialog(HWND owner, HINSTANCE instance,
                                      bool unlock_mode, bool* local_only) {
  if (local_only) *local_only = false;
  const bool logged_in = VaultHttpLoggedIn();
  const std::wstring cur_login = logged_in ? VaultHttpSessionLogin() : L"";
  const bool start_unlock = unlock_mode && logged_in;

  const std::wstring html = MistFindAssetHtml(L"dialogs\\totp_account.html");
  if (!html.empty()) {
    bool mist_ui_ok = false;
    bool succeeded = false;

    // 解锁状态：跨线程共享。Argon2id 派生在后台线程跑完后置 done，
    // 主线程在 on_deferred 里读取并回填 UI。
    auto unlock = std::make_shared<UnlockState>();

    MistWebDialog dlg;
    dlg.owner = (owner && IsWindowVisible(owner)) ? owner : nullptr;
    dlg.frameless = true;
    dlg.topmost = false;
    // 与 DeskNote / DeskTerm 的 account_login.html 宿主共用同一
    // WebView2 profile（notes_window.cpp / ssh_terminal_window.cpp
    // 均为 webview2-mist-account-login），「记住账号」localStorage
    // （同 key desktidy_remember_login）才能三处互通。此前本框用
    // 通用 webview2-mist-msg（confirm/prompt/添加验证器共用），
    // 记住的账号与登录框互不可见。只迁本账号框：添加验证器框与
    // Mist 确认/输入框仍留 mist-msg，影响面最小；代价是旧 profile
    // 里记住的账号不迁移，用户需重输一次。嵌套退出确认走 mist-msg
    // profile，与本框 profile 分离，无同 profile 嵌套问题。
    dlg.user_data_subdir = L"webview2-mist-account-login";
    dlg.html_path = html;
    dlg.build_state = [&]() {
      std::wstring json = L"{\"type\":\"state\",\"mode\":\"";
      json += start_unlock ? L"unlock" : L"login";
      json += L"\",\"login\":\"";
      json += MistJsonEscape(cur_login);
      json += L"\",\"api_base\":\"";
      json += MistJsonEscape(VaultHttpGetApiBase());
      json += L"\",\"allow_local\":";
      json += (local_only != nullptr) ? L"true" : L"false";
      json += L",\"lang\":\"";
      json += MistJsonEscape(WidenUtf8(CurrentLang()));
      json += L"\"}";
      return json;
    };
    dlg.on_message = [&](const std::wstring& json) -> bool {
      if (MistJsonStringField(json, L"type") != L"action") return false;
      const std::wstring id = MistJsonStringField(json, L"id");
      if (id == L"ready") {
        mist_ui_ok = true;
        MistWebDialogPushState(&dlg);
        return false;
      }
      mist_ui_ok = true;
      if (id == L"resize") {
        // 解锁窗比登录窗矮：前端切换账号进登录态时请求长高，
        // 否则登录表单会被裁掉。height 是 @96 DPI 设计值，
        // 按窗口 DPI 缩放并保持中心不动、钳在工作区内。
        const int want = MistJsonIntField(json, L"height", 0);
        if (dlg.hwnd && want >= 300 && want <= 640) {
          const UINT dpi = GetDpiForWindow(dlg.hwnd);
          const int target_h = MulDiv(want, dpi ? dpi : 96, 96);
          RECT rc{};
          if (GetWindowRect(dlg.hwnd, &rc)) {
            const int w = rc.right - rc.left;
            const int center_y = (rc.top + rc.bottom) / 2;
            int y = center_y - target_h / 2;
            HMONITOR mon =
                MonitorFromWindow(dlg.hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
              const int max_y = mi.rcWork.bottom - target_h;
              if (y > max_y) y = max_y;
              if (y < mi.rcWork.top) y = mi.rcWork.top;
            }
            SetWindowPos(dlg.hwnd, nullptr, rc.left, y, w, target_h,
                         SWP_NOZORDER | SWP_NOACTIVATE);
          }
        }
        return false;
      }
      if (id == L"remember_ack") {
        std::lock_guard<std::mutex> lk(unlock->mu);
        if (!unlock->awaiting_remember_ack) return false;
        unlock->awaiting_remember_ack = false;
        return true;
      }
      if (id == L"local") {
        // 明确选择本机模式：关窗并告知调用方继续本地流程，
        // 与取消/关闭（中止）区分。
        std::lock_guard<std::mutex> lk(unlock->mu);
        if (unlock->busy) return false;
        if (local_only) *local_only = true;
        return true;
      }
      if (id == L"cancel") {
        // 后台登录/解锁进行中不关窗：前端 busy 时已禁用取消按钮，
        // 这里挡住 Esc 绕过，避免结果回来时对话框已不存在。
        std::lock_guard<std::mutex> lk(unlock->mu);
        if (unlock->busy) return false;
        return true;
      }
      if (id == L"logout") {
        // 解锁态「退出登录」：统一确认是嵌套 Mist 对话框，不能在
        // WebMessageReceived 栈里直接弹（mist_webview.h 明示会冻），
        // 转 on_deferred op=4 处理。导入/导出守卫在调用方开窗前已
        // 拦（OpenTotpAccountDialog / 启用流程查 Importing、导出
        // 流程退出后按 ready=false 中止），本框内无在途导入/导出
        // 需要再拦；busy（登录/解锁线程在途）时忽略。
        {
          std::lock_guard<std::mutex> lk(unlock->mu);
          if (unlock->busy) return false;
        }
        if (dlg.hwnd) {
          PostMessageW(dlg.hwnd, WM_APP + 81, 4, 0);
        }
        return false;
      }

      std::wstring login = MistJsonStringField(json, L"login");
      std::wstring pass = MistJsonStringField(json, L"password");
      std::wstring api_base = MistJsonStringField(json, L"api_base");

      auto clear_pass = [&]() {
        if (!pass.empty()) {
          SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
          pass.clear();
        }
      };

      auto apply_api_base = [&]() -> bool {
        if (api_base.empty()) return true;
        if (!VaultHttpIsValidApiBase(api_base)) {
          MistWebDialogPostJson(
              &dlg, std::wstring(L"{\"type\":\"error\",\"message\":\"") +
                        MistJsonEscape(Tr("login_err_api_base")) + L"\"}");
          return false;
        }
        VaultHttpSetApiBase(api_base);
        return true;
      };

      if (id == L"unlock") {
        // Argon2id 派生要 64MB 内存 + 3 轮混合运算，在低配机器上
        // 阻塞 UI 线程近一秒，期间整个系统都会卡顿。放后台线程跑，
        // 主线程只负责显示「正在解锁…」并在完成后回填结果。
        {
          std::lock_guard<std::mutex> lk(unlock->mu);
          if (unlock->busy) {
            clear_pass();
            return false;   // 忽略重复提交
          }
          unlock->busy = true;
        }
        MistWebDialogPostJson(
            &dlg, std::wstring(L"{\"type\":\"busy\",\"message\":\"") +
                      MistJsonEscape(Tr("login_busy_unlock")) + L"\"}");

        HWND hwnd = dlg.hwnd;
        std::thread([unlock, pass, hwnd]() mutable {
          const bool ok = VaultHttpUnlock(pass);
          if (!pass.empty()) {
            SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
          }
          {
            std::lock_guard<std::mutex> lk(unlock->mu);
            unlock->busy = false;
            unlock->ok = ok;
            unlock->done = true;
          }
          if (hwnd) {
            // MistWebDialog 内部只在 WM_APP + 81 上派发 on_deferred，
            // 用别的消息号不会被接收。
            PostMessageW(hwnd, WM_APP + 81, 1, 0);
          }
        }).detach();

        clear_pass();
        return false;   // 保持对话框打开，等异步结果
      }

      if (id == L"login") {
        if (!apply_api_base()) {
          clear_pass();
          return false;
        }
        // 登录 = 一次网络往返 + 登录成功后立即派生主密钥
        // （Argon2id 64MiB×3 轮 / PBKDF2 60 万次，见 VaultHttpLoginEx
        // 内的 VaultHttpUnlock）。同步跑在 UI 线程会冻住整个程序
        // 一秒上下、网络差时数秒，前端 setBusy 的「登录中…」都画
        // 不出来。与解锁同口径放后台线程，结果经 on_deferred 回填。
        {
          std::lock_guard<std::mutex> lk(unlock->mu);
          if (unlock->busy) {
            clear_pass();
            return false;   // 忽略重复提交
          }
          unlock->busy = true;
        }
        MistWebDialogPostJson(
            &dlg, std::wstring(L"{\"type\":\"busy\",\"message\":\"") +
                      MistJsonEscape(Tr("login_busy_login")) + L"\"}");

        HWND hwnd = dlg.hwnd;
        std::thread([unlock, login, pass, hwnd]() mutable {
          VaultLoginError err = VaultLoginError::None;
          const bool ok = VaultHttpLoginEx(login, pass, &err);
          if (!pass.empty()) {
            SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
          }
          {
            std::lock_guard<std::mutex> lk(unlock->mu);
            unlock->busy = false;
            unlock->ok = ok;
            unlock->login_err = err;
            unlock->done = true;
          }
          if (hwnd) {
            PostMessageW(hwnd, WM_APP + 81, 2, 0);
          }
        }).detach();

        clear_pass();
        return false;   // 保持对话框打开，等异步结果
      }

      if (id == L"browser_cancel") {
        clear_pass();
        VaultHttpCancelBrowserHandoff();
        return false;
      }
      if (id == L"browser_reopen") {
        clear_pass();
        VaultHttpReopenBrowserHandoff();
        return false;
      }
      if (id == L"browser_login") {
        if (!apply_api_base()) {
          clear_pass();
          return false;
        }
        {
          std::lock_guard<std::mutex> lk(unlock->mu);
          if (unlock->busy) {
            clear_pass();
            return false;
          }
          unlock->busy = true;
        }
        MistWebDialogPostJson(
            &dlg, std::wstring(L"{\"type\":\"busy\",\"message\":\"") +
                      MistJsonEscape(Tr("login_busy_browser")) + L"\"}");

        HWND hwnd = dlg.hwnd;
        std::thread([unlock, hwnd]() mutable {
          std::wstring err_msg;
          const bool ok = VaultHttpBrowserHandoffLogin(&err_msg);
          {
            std::lock_guard<std::mutex> lk(unlock->mu);
            unlock->busy = false;
            unlock->ok = ok;
            unlock->err_msg = std::move(err_msg);
            unlock->done = true;
          }
          if (hwnd) {
            PostMessageW(hwnd, WM_APP + 81, 3, 0);
          }
        }).detach();

        clear_pass();
        return false;
      }

      if (id == L"register") {
        // 注册入口已在 UI 关闭：账号由站长在服务端手动创建。
        // 保留这个分支只为给越界调用一个明确答复，而不是静默失败。
        clear_pass();
        MistWebDialogPostJson(
            &dlg, std::wstring(L"{\"type\":\"error\",\"message\":\"") +
                      MistJsonEscape(Tr("login_register_closed")) + L"\"}");
        return false;
      }

      clear_pass();
      return false;
    };

    // 后台解锁/登录线程完成后回到这里（主线程），把结果回填给 WebView。
    // op=4 是解锁态退出登录（见 on_message 的 logout 分支）。
    dlg.on_deferred = [&, unlock](WPARAM op, LPARAM) {
      if (op == 4) {
        {
          std::lock_guard<std::mutex> lk(unlock->mu);
          if (unlock->busy) return;
        }
        const std::wstring login =
            VaultHttpLoggedIn() ? VaultHttpSessionLogin() : std::wstring();
        if (login.empty()) {
          // 已被其他窗口退出：直接关窗，调用方按最新会话刷新三态。
          MistWebDialogClose(&dlg);
          return;
        }
        // 与主程序 LogoutTotpAccount 同文案统一确认；取消留在解锁态。
        const std::wstring logout_label = Tr("account_logout_button");
        if (!MistConfirm(dlg.hwnd,
                         Tr("account_logout_confirm_title").c_str(),
                         TrFmt("account_logout_confirm_body", login).c_str(),
                         MistMsgTone::Warn, false, {logout_label.c_str()})) {
          return;
        }
        // 确认模态期间其他窗口换号：绝不把新账号当旧账号退出。
        const std::wstring now_login =
            VaultHttpLoggedIn() ? VaultHttpSessionLogin() : std::wstring();
        if (VaultNormalizeAccount(now_login) !=
            VaultNormalizeAccount(login)) {  // A→a 不算换号
          if (!now_login.empty()) {
            ShowToast(TrFmt("toast_account_switched", now_login));
          }
          MistWebDialogClose(&dlg);
          return;
        }
        // 期望账号登出（F2-15）：确认期间换号不删新会话。
        if (!VaultHttpLogoutExpected(login)) {
          const std::wstring now2 =
              VaultHttpLoggedIn() ? VaultHttpSessionLogin() : std::wstring();
          ShowToast(!now2.empty() &&
                            VaultNormalizeAccount(now2) !=
                                VaultNormalizeAccount(login)
                        ? TrFmt("toast_account_switched", now2)
                        : Tr("toast_logout_failed"));
          MistWebDialogClose(&dlg);
          return;
        }
        VaultHttpClearMasterKey();
        ShowToast(Tr("toast_cloud_signed_out"));
        // 关窗返回 false（succeeded 保持 false、local_only 不置位）：
        // 调用方据此中止解锁依赖流程，并刷新设置页/TOTP 面板三态
        // （OpenTotpAccountDialog 的 else 分支 Reload+Push）。
        MistWebDialogClose(&dlg);
        return;
      }
      if (op != 1 && op != 2 && op != 3) return;
      bool ok = false;
      VaultLoginError login_err = VaultLoginError::None;
      std::wstring err_msg;
      {
        std::lock_guard<std::mutex> lk(unlock->mu);
        if (!unlock->done) return;
        ok = unlock->ok;
        login_err = unlock->login_err;
        err_msg = std::move(unlock->err_msg);
        unlock->done = false;
      }
      if (ok) {
        succeeded = true;
        if (op == 2 || op == 3) {
          // 登录成功后才让页面落盘「记住账号」，带实际账号
          // （浏览器授权账号可能与输入框不同）。页面 ack 后关窗
          // （F2-6），800ms 无 ack 兜底关窗，不与落盘竞态。
          MistWebDialogPostJson(
              &dlg,
              std::wstring(L"{\"type\":\"remember\",\"login\":\"") +
                  MistJsonEscape(VaultHttpSessionLogin()) + L"\"}");
          {
            std::lock_guard<std::mutex> lk(unlock->mu);
            unlock->awaiting_remember_ack = true;
          }
          HWND hwnd = dlg.hwnd;
          std::thread([unlock, hwnd]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            bool still_waiting = false;
            {
              std::lock_guard<std::mutex> lk(unlock->mu);
              still_waiting = unlock->awaiting_remember_ack;
              unlock->awaiting_remember_ack = false;
            }
            if (still_waiting && hwnd && IsWindow(hwnd)) {
              PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
          }).detach();
          return;
        }
        MistWebDialogClose(&dlg);
        return;
      }
      if (op == 3) {
        const std::wstring msg =
            err_msg.empty() ? Tr("login_browser_failed") : err_msg;
        MistWebDialogPostJson(
            &dlg, std::wstring(L"{\"type\":\"error\",\"message\":\"") +
                      MistJsonEscape(msg) + L"\"}");
        return;
      }
      if (op == 2) {
        const std::wstring msg = Tr(
            login_err == VaultLoginError::Network
                ? "login_err_network_sync"
                : (login_err == VaultLoginError::SessionChanged
                       ? "login_err_session_changed"
                       : "login_err_credentials_retry"));
        MistWebDialogPostJson(
            &dlg, std::wstring(L"{\"type\":\"error\",\"message\":\"") +
                      MistJsonEscape(msg) + L"\"}");
        return;
      }
      MistWebDialogPostJson(
          &dlg, std::wstring(L"{\"type\":\"error\",\"message\":\"") +
                    MistJsonEscape(Tr("login_err_unlock")) + L"\"}");
    };

    // Alt+F4 / × 走 WM_CLOSE，不经前端 cancel：busy 时同样否决关窗，
    // 与 cancel 分支同口径。成功路径 MistWebDialogClose 时 busy 已清，
    // 不受影响。
    dlg.on_close_request = [unlock]() {
      std::lock_guard<std::mutex> lk(unlock->mu);
      return !unlock->busy;
    };

    const std::wstring account_title =
        Tr(start_unlock ? "login_title_unlock_totp"
                        : "login_title_cloud_account");
    MistWebDialogRun(&dlg, account_title.c_str(), 412,
                     start_unlock ? 368 : 512);
    if (mist_ui_ok) {
      return succeeded;
    }
  }

  // 无 WebView2 时的 Win32 降级兜底（仅支持已登录解锁）
  if (!start_unlock && local_only) {
    // 登录页根本起不来（无 WebView2/资产缺失）不是用户取消：
    // 调用方接受本机模式时按本机继续，导入框自有 Win32 降级，
    // 不能让未登录用户在无 WebView2 的机器上连本地导入都被堵死。
    // 与 Show() 里 mist_ui_ok=false 回退原生框同口径。
    *local_only = true;
    return false;
  }
  if (start_unlock) {
    std::wstring pass;
    if (AskPassword(owner, instance, &pass)) {
      const bool ok = VaultHttpUnlock(pass);
      if (!pass.empty()) {
        SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
      }
      if (!ok) {
        MessageBoxW(nullptr,
                    L"密码不正确，或该账号尚未启用金库加密。\n"
                    L"验证器将只使用本机保存的条目。",
                    L"解锁失败", MB_ICONWARNING | MB_OK);
      }
      return ok;
    }
  }
  return false;
}
