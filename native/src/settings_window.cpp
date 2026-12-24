#include "settings_window.h"

#include "brand_mark.h"
#include "paths_util.h"
#include "rule_store.h"
#include "ui_theme.h"
#include "webview_guard.h"

#include <objbase.h>
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#include <fstream>
#include <string>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {
constexpr wchar_t kClassName[] = L"DeskTidyNativeSettings";
constexpr wchar_t kHostClass[] = L"DeskTidyNativeSettingsWeb";

std::wstring JsonEscape(const std::wstring& s) { return EscapeJsonWide(s); }

// 账号规范化（与 vault 口径一致：去空白+小写），admin 应答绑账号用。
std::wstring NormalizeAccountLocal(std::wstring s) {
  std::wstring out;
  for (wchar_t c : s) {
    if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') continue;
    out += static_cast<wchar_t>(towlower(c));
  }
  return out;
}

// Escape a full JSON document so it can be embedded inside a JS "..." literal
// and recovered with JSON.parse — avoids ExecuteScript choking on raw Unicode
// object literals in some WebView2 builds.
std::wstring EscapeJsStringLiteral(const std::wstring& s) {
  std::wstring o;
  o.reserve(s.size() * 2 + 8);
  for (wchar_t c : s) {
    switch (c) {
      case L'\\':
        o += L"\\\\";
        break;
      case L'"':
        o += L"\\\"";
        break;
      case L'\n':
        o += L"\\n";
        break;
      case L'\r':
        o += L"\\r";
        break;
      case L'\t':
        o += L"\\t";
        break;
      case 0x2028:
        o += L"\\u2028";
        break;
      case 0x2029:
        o += L"\\u2029";
        break;
      default:
        if (c < 0x20 || c > 0x7E) {
          wchar_t buf[8];
          swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c & 0xFFFF));
          o += buf;
        } else {
          o.push_back(c);
        }
        break;
    }
  }
  return o;
}

std::wstring JsonStringField(const std::wstring& json, const wchar_t* key) {
  const size_t key_len = wcslen(key);
  size_t p = std::wstring::npos;
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const wchar_t c = json[i];
    if (c == L'{' || c == L'[') {
      ++depth;
    } else if (c == L'}' || c == L']') {
      --depth;
    } else if (c == L'"') {
      const size_t s = i + 1;
      size_t e = s;
      bool esc = false;
      while (e < json.size() && json[e] != L'"') {
        if (json[e] == L'\\' && e + 1 < json.size()) {
          esc = true;
          e += 2;
        } else {
          ++e;
        }
      }
      if (e >= json.size()) break;
      size_t after = e + 1;
      while (after < json.size() &&
             (json[after] == L' ' || json[after] == L'\t' ||
              json[after] == L'\r' || json[after] == L'\n')) {
        ++after;
      }
      if (depth == 1 && !esc && after < json.size() && json[after] == L':' &&
          (e - s) == key_len && json.compare(s, key_len, key) == 0) {
        p = after + 1;
        break;
      }
      i = e;
    }
  }
  if (p == std::wstring::npos) {
    return {};
  }
  while (p < json.size() && (json[p] == L' ' || json[p] == L'\t' ||
                             json[p] == L'\r' || json[p] == L'\n')) {
    ++p;
  }
  if (p >= json.size() || json[p] != L'"') {
    return {};
  }
  ++p;
  std::wstring v;
  while (p < json.size() && json[p] != L'"') {
    if (json[p] == L'\\' && p + 1 < json.size()) {
      ++p;
      const wchar_t e = json[p++];
      switch (e) {
        case L'n':
          v.push_back(L'\n');
          break;
        case L'r':
          v.push_back(L'\r');
          break;
        case L't':
          v.push_back(L'\t');
          break;
        case L'b':
          v.push_back(L'\b');
          break;
        case L'f':
          v.push_back(L'\f');
          break;
        case L'u':
          if (p + 4 <= json.size()) {
            unsigned code = 0;
            bool ok = true;
            for (int k = 0; k < 4; ++k) {
              const wchar_t hc = json[p + k];
              code <<= 4;
              if (hc >= L'0' && hc <= L'9') {
                code |= static_cast<unsigned>(hc - L'0');
              } else if (hc >= L'a' && hc <= L'f') {
                code |= static_cast<unsigned>(hc - L'a' + 10);
              } else if (hc >= L'A' && hc <= L'F') {
                code |= static_cast<unsigned>(hc - L'A' + 10);
              } else {
                ok = false;
                break;
              }
            }
            if (ok) {
              v.push_back(static_cast<wchar_t>(code));
              p += 4;
            } else {
              v.push_back(L'u');
            }
          } else {
            v.push_back(L'u');
          }
          break;
        default:
          v.push_back(e);
          break;
      }
      continue;
    }
    v.push_back(json[p++]);
  }
  return v;
}

size_t FindSettingsKeyColon(const std::wstring& json, const wchar_t* key) {
  const std::wstring target = key ? key : L"";
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const wchar_t c = json[i];
    if (c == L'{' || c == L'[') {
      ++depth;
      continue;
    }
    if (c == L'}' || c == L']') {
      if (depth > 0) --depth;
      continue;
    }
    if (c == L'"') {
      const size_t s = i + 1;
      ++i;
      while (i < json.size()) {
        if (json[i] == L'\\' && i + 1 < json.size()) {
          i += 2;
          continue;
        }
        if (json[i] == L'"') {
          break;
        }
        ++i;
      }
      if (i >= json.size()) {
        return std::wstring::npos;
      }
      if (depth == 1 && (i - s) == target.size() &&
          json.compare(s, target.size(), target) == 0) {
        size_t q = i + 1;
        while (q < json.size() &&
               (json[q] == L' ' || json[q] == L'\t' || json[q] == L'\r' ||
                json[q] == L'\n')) {
          ++q;
        }
        if (q < json.size() && json[q] == L':') {
          return q;
        }
      }
    }
  }
  return std::wstring::npos;
}

int JsonIntField(const std::wstring& json, const wchar_t* key, int fallback) {
  size_t p = FindSettingsKeyColon(json, key);
  if (p == std::wstring::npos) {
    return fallback;
  }
  ++p;
  while (p < json.size() && (json[p] == L' ' || json[p] == L'\t' ||
                             json[p] == L'\r' || json[p] == L'\n')) {
    ++p;
  }
  if (p >= json.size() ||
      !(json[p] == L'-' || (json[p] >= L'0' && json[p] <= L'9'))) {
    return fallback;
  }
  return _wtoi(json.c_str() + p);
}

bool JsonBoolField(const std::wstring& json, const wchar_t* key, bool fallback) {
  size_t p = FindSettingsKeyColon(json, key);
  if (p == std::wstring::npos) {
    return fallback;
  }
  ++p;
  while (p < json.size() && (json[p] == L' ' || json[p] == L'\t' ||
                             json[p] == L'\r' || json[p] == L'\n')) {
    ++p;
  }
  if (json.compare(p, 4, L"true") == 0) {
    return true;
  }
  if (json.compare(p, 5, L"false") == 0) {
    return false;
  }
  return fallback;
}

bool PathExists(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(path.c_str());
  return attr != INVALID_FILE_ATTRIBUTES;
}

std::wstring FindSettingsHtml() {
  wchar_t mod[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, mod, MAX_PATH);
  std::wstring dir = mod;
  const size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    dir.resize(slash);
  }
  const std::wstring candidates[] = {
      dir + L"\\assets\\settings\\settings.html",
      dir + L"\\..\\assets\\settings\\settings.html",
      dir + L"\\..\\..\\assets\\settings\\settings.html",
      JoinPath(NativeDataDir(), L"settings\\settings.html"),
  };
  for (const auto& c : candidates) {
    if (PathExists(c)) {
      return c;
    }
  }
  return {};
}

std::wstring FileUrlFromPath(const std::wstring& path) {
  return webguard::FileUrlFromPath(path);
}

// 宿主底色随界面主题（深色不再白闪）：窗口/宿主类画刷不写死浅色，
// WM_ERASEBKGND 按当前主题 window/content 色调现画（与 mist 对话框
// 同口径）；WebView2 另设 DefaultBackgroundColor + document-created
// 预注入，页面首帧即主题色。
COLORREF ThemeWindowColor() {
  const UiThemeRgb rgb = CurrentUiThemeWindowRgb();
  return RGB(rgb.r, rgb.g, rgb.b);
}

COLORREF ThemeContentColor() {
  const UiThemeRgb rgb = CurrentUiThemeContentRgb();
  return RGB(rgb.r, rgb.g, rgb.b);
}

void PaintThemeBackground(HWND hwnd, HDC hdc, COLORREF color) {
  RECT rc{};
  GetClientRect(hwnd, &rc);
  HBRUSH brush = CreateSolidBrush(color);
  FillRect(hdc, &rc, brush);
  DeleteObject(brush);
}

// "#RRGGBB"（UiThemeCssVars 的 window/content 值）→ COLORREF；解析
// 失败返回 CLR_INVALID，调用方保持现底色不动。
COLORREF ParseHexColor(const std::string& hex) {
  if (hex.size() != 7 || hex[0] != '#') {
    return CLR_INVALID;
  }
  unsigned v = 0;
  for (size_t i = 1; i < hex.size(); ++i) {
    const char c = hex[i];
    v <<= 4;
    if (c >= '0' && c <= '9') {
      v |= static_cast<unsigned>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      v |= static_cast<unsigned>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      v |= static_cast<unsigned>(c - 'A' + 10);
    } else {
      return CLR_INVALID;
    }
  }
  return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

}  // namespace

bool SettingsWindow::Create(HINSTANCE instance) {
  static bool s_class_registered = false;
  if (!s_class_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // No class brush: WM_ERASEBKGND paints the current theme tone
    // (a baked light brush flashed white in dark theme).
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClassName;
    // Brand icons on the class so the taskbar never falls back to a live preview.
    wc.hIcon =
        CreateBrandMarkIcon((std::max)(32, GetSystemMetrics(SM_CXICON)));
    wc.hIconSm =
        CreateBrandMarkIcon((std::max)(16, GetSystemMetrics(SM_CXSMICON)));
    RegisterClassExW(&wc);
    s_class_registered = true;
  }

  // 现代桌面软件后台标准尺寸（1120x740 @96 DPI），按系统 DPI 缩放并自适应当前工作区居中展示
  const UINT sys_dpi = GetDpiForSystem();
  int default_w = MulDiv(1120, sys_dpi ? sys_dpi : 96, 96);
  int default_h = MulDiv(740, sys_dpi ? sys_dpi : 96, 96);
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int work_w = work.right - work.left;
  const int work_h = work.bottom - work.top;
  if (default_w > static_cast<int>(work_w * 0.9f)) {
    default_w = static_cast<int>(work_w * 0.9f);
  }
  if (default_h > static_cast<int>(work_h * 0.9f)) {
    default_h = static_cast<int>(work_h * 0.9f);
  }
  const int pos_x = work.left + (work_w - default_w) / 2;
  const int pos_y = work.top + (work_h - default_h) / 2;

  hwnd_ = CreateWindowExW(
      WS_EX_APPWINDOW, kClassName,
      IsDevRuntime() ? L"DeskTidy 设置 [dev]" : L"DeskTidy 设置",
      WS_OVERLAPPEDWINDOW, pos_x, pos_y, default_w, default_h, nullptr,
      nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  ApplyBrandWindowIcons(hwnd_);
  // Defer WebView2 until Show() so the HWND has a real client size.
  return true;
}

bool SettingsWindow::CreateWebView() {
  if (web_available_ || web_creating_ || controller_ || !hwnd_) {
    return web_available_ || web_creating_;
  }
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWindow::HostProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;  // theme tone via WM_ERASEBKGND
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);
    registered = true;
  }
  if (!host_) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (rc.right < 40 || rc.bottom < 40) {
      rc.right = 900;
      rc.bottom = 600;
    }
    host_ = CreateWindowExW(0, kHostClass, L"", WS_CHILD | WS_VISIBLE, 0, 0,
                            rc.right, rc.bottom, hwnd_, nullptr,
                            GetModuleHandleW(nullptr), this);
    if (!host_) {
      return false;
    }
    SetWindowLongPtrW(host_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  }

  // Dedicated profile — sharing the default folder with Notes WebView2 fails.
  const std::wstring user_data =
      JoinPath(NativeDataDir(), L"webview2-settings");
  CreateDirectoryW(user_data.c_str(), nullptr);

  if (!alive_) {
    alive_ = std::make_shared<bool>(true);
  }
  const auto alive = alive_;
  web_creating_ = true;
  const HWND expected_host = host_;
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, user_data.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, alive, expected_host](HRESULT result,
                                       ICoreWebView2Environment* env) -> HRESULT {
            if (!alive || !*alive) {
              return S_OK;
            }
            if (FAILED(result) || !env || !host_ || host_ != expected_host ||
                !IsWindow(expected_host)) {
              web_creating_ = false;
              return S_OK;
            }
            const HRESULT hr2 = env->CreateCoreWebView2Controller(
                host_,
                Callback<
                    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [this, alive, expected_host](
                        HRESULT result2,
                        ICoreWebView2Controller* controller) -> HRESULT {
                      if (!alive || !*alive) {
                        if (controller) controller->Close();
                        return S_OK;
                      }
                      web_creating_ = false;
                      if (FAILED(result2) || !controller) {
                        return S_OK;
                      }
                      if (!host_ || host_ != expected_host ||
                          !IsWindow(expected_host) || controller_) {
                        controller->Close();
                        return S_OK;
                      }
                      controller_ = controller;
                      controller->AddRef();
                      ICoreWebView2* web = nullptr;
                      controller->get_CoreWebView2(&web);
                      if (!web) {
                        controller->Close();
                        controller->Release();
                        controller_ = nullptr;
                        return S_OK;
                      }
                      webview_ = web;
                      web_available_ = true;
                      // 首帧底色 = 主题 content 色调 + 预注入主题
                      // vars：深色下 WebView2 默认白底与页面浅色
                      // :root 都不会先闪一帧（mist 对话框同做法）。
                      {
                        ComPtr<ICoreWebView2Controller2> c2;
                        if (SUCCEEDED(controller->QueryInterface(
                                IID_PPV_ARGS(&c2))) &&
                            c2) {
                          const UiThemeRgb rgb =
                              CurrentUiThemeContentRgb();
                          COREWEBVIEW2_COLOR bg{};
                          bg.A = 255;
                          bg.R = rgb.r;
                          bg.G = rgb.g;
                          bg.B = rgb.b;
                          c2->put_DefaultBackgroundColor(bg);
                        }
                      }
                      web->AddScriptToExecuteOnDocumentCreated(
                          UiThemeDocumentCreatedScript().c_str(),
                          Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                              [](HRESULT, LPCWSTR) -> HRESULT {
                                return S_OK;
                              })
                              .Get());
                      controller->put_IsVisible(TRUE);
                      ResizeWebView();
                      webguard::HardenSettings(web);
                      webguard::InstallNavigationGuards(
                          web, /*allow_app_desknote=*/false);
                      EventRegistrationToken token{};
                      if (SUCCEEDED(web->add_WebMessageReceived(
                              Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                  [this, alive](ICoreWebView2*,
                                                ICoreWebView2WebMessageReceivedEventArgs*
                                                    args) -> HRESULT {
                                    if (!alive || !*alive) return S_OK;
                                    std::wstring message;
                                    if (webguard::AcceptWebMessage(
                                            args,
                                            /*allow_app_desknote=*/false,
                                            /*max_chars=*/4u << 20,
                                            &message)) {
                                      OnWebMessage(message);
                                    }
                                    return S_OK;
                                  })
                                  .Get(),
                              &token))) {
                        msg_token_ = token.value;
                      }
                      EventRegistrationToken nav_token{};
                      if (SUCCEEDED(web->add_NavigationCompleted(
                              Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                  [this, alive](ICoreWebView2*,
                                                ICoreWebView2NavigationCompletedEventArgs*
                                                    args) -> HRESULT {
                                    if (!alive || !*alive) return S_OK;
                                    BOOL ok = FALSE;
                                    if (args) {
                                      args->get_IsSuccess(&ok);
                                    }
                                    if (!ok) {
                                      NavigateFallback();
                                      return S_OK;
                                    }
                                    HWND host = host_;
                                    if (host && IsWindow(host)) {
                                      SetTimer(host, 7701, 2000, nullptr);
                                    }
                                    return S_OK;
                                  })
                                  .Get(),
                              &nav_token))) {
                        nav_token_ = nav_token.value;
                      }
                      NavigateHome();
                      return S_OK;
                    })
                    .Get());
            if (FAILED(hr2)) {
              web_creating_ = false;
            }
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    web_creating_ = false;
    return false;
  }
  return true;
}

void SettingsWindow::NavigateFallback() {
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web) {
    return;
  }
  const UiThemeRgb rgb = CurrentUiThemeContentRgb();
  wchar_t style[128];
  swprintf_s(style,
             L"font-family:Microsoft YaHei UI;padding:24px;"
             L"background:#%02X%02X%02X;color:%s",
             rgb.r, rgb.g, rgb.b,
             CurrentUiThemeIsDark() ? L"#EEF2F7" : L"#1A2332");
  const std::wstring html =
      L"<!DOCTYPE html><html><head><meta http-equiv=\"Content-Security-"
      L"Policy\" content=\"default-src 'none'; style-src 'unsafe-inline'\">"
      L"</head><body style='" +
      std::wstring(style) +
      L"'>"
      L"<h2>DeskTidy \u8bbe\u7f6e</h2>"
      L"<p>\u8bbe\u7f6e\u9875\u52a0\u8f7d\u5931\u8d25\uff0c\u8bf7\u68c0\u67e5 "
      L"assets/settings/settings.html \u662f\u5426\u5b58\u5728\u3002</p>"
      L"</body></html>";
  web->NavigateToString(html.c_str());
}

void SettingsWindow::NavigateHome() {
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web) {
    return;
  }
  // Drop ready flag so PushState waits until the new document listens.
  web_ready_ = false;
  ready_handling_ = false;
  if (host_) {
    KillTimer(host_, 7701);
    KillTimer(host_, 7702);
  }
  const std::wstring html = FindSettingsHtml();
  if (html.empty()) {
    NavigateFallback();
    return;
  }
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  std::wstring url = FileUrlFromPath(html);
  if (GetFileAttributesExW(html.c_str(), GetFileExInfoStandard, &fad)) {
    wchar_t q[48];
    swprintf_s(q, L"?v=%lu", fad.ftLastWriteTime.dwLowDateTime);
    url += q;
  }
  web->Navigate(url.c_str());
}

void SettingsWindow::DestroyWebView() {
  if (alive_) {
    *alive_ = false;
  }
  alive_ = std::make_shared<bool>(true);
  if (webview_) {
    auto* web = static_cast<ICoreWebView2*>(webview_);
    if (msg_token_ != 0) {
      EventRegistrationToken t{msg_token_};
      web->remove_WebMessageReceived(t);
      msg_token_ = 0;
    }
    if (nav_token_ != 0) {
      EventRegistrationToken t{nav_token_};
      web->remove_NavigationCompleted(t);
      nav_token_ = 0;
    }
  }
  if (controller_) {
    static_cast<ICoreWebView2Controller*>(controller_)->Close();
    static_cast<ICoreWebView2Controller*>(controller_)->Release();
    controller_ = nullptr;
  }
  if (webview_) {
    static_cast<ICoreWebView2*>(webview_)->Release();
    webview_ = nullptr;
  }
  if (host_) {
    DestroyWindow(host_);
    host_ = nullptr;
  }
  web_available_ = false;
  web_creating_ = false;
  web_ready_ = false;
  webguard::ResetSuspendState(suspend_state_);
}

void SettingsWindow::ResizeWebView() {
  if (!host_ || !hwnd_) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  MoveWindow(host_, 0, 0, rc.right, rc.bottom, TRUE);
  if (controller_) {
    RECT bounds{0, 0, rc.right, rc.bottom};
    static_cast<ICoreWebView2Controller*>(controller_)->put_Bounds(bounds);
  }
}

std::wstring SettingsWindow::BuildStateJson() const {
  std::wstring json = L"{\"type\":\"state\",\"selected\":" +
                      std::to_wstring(selected_) + L",\"dock\":" +
                      (dock_on_ ? L"true" : L"false") + L",\"pet\":" +
                      (pet_on_ ? L"true" : L"false") + L",\"autostart\":" +
                      (autostart_on_ ? L"true" : L"false") +
                      L",\"org_startup\":" +
                      (org_startup_on_ ? L"true" : L"false") +
                      L",\"fences\":[";
  for (size_t i = 0; i < fence_names_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(fence_names_[i]);
    json += L'"';
  }
  json += L"],\"pages\":[";
  for (size_t i = 0; i < page_names_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(page_names_[i]);
    json += L'"';
  }
  json += L"],\"page_locked\":[";
  for (size_t i = 0; i < page_names_.size(); ++i) {
    if (i) {
      json += L',';
    }
    const bool locked =
        i < 2 ||
        (i < ext_.page_locked.size() && ext_.page_locked[i]);
    json += locked ? L"true" : L"false";
  }
  json += L"],\"current_page\":";
  json += std::to_wstring(current_page_);
  json += L",\"preview\":[";
  for (size_t i = 0; i < org_preview_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(org_preview_[i]);
    json += L'"';
  }
  json += L"],\"org_pending\":";
  json += std::to_wstring(org_pending_);
  json += L",\"org_organized\":";
  json += std::to_wstring(org_organized_);
  json += L",\"org_total\":";
  json += std::to_wstring(org_total_);
  json += L",\"org_files\":[";
  for (size_t i = 0; i < org_files_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"{\"name\":\"";
    json += JsonEscape(org_files_[i].name);
    json += L"\",\"type\":\"";
    json += JsonEscape(org_files_[i].type);
    json += L"\",\"size\":\"";
    json += JsonEscape(org_files_[i].size);
    json += L"\"}";
  }
  auto flag = [](bool v) { return v ? L"true" : L"false"; };
  json += L"],\"notepad_enabled\":";
  json += flag(ext_.notepad_enabled);
  json += L",\"elevate_hotkey_helper\":";
  json += flag(ext_.elevate_hotkey_helper);
  json += L",\"record_on_bar\":";
  json += flag(ext_.record_on_bar);
  json += L",\"calculator_on_bar\":";
  json += flag(ext_.calculator_on_bar);
  json += L",\"calculator_enabled\":";
  json += flag(ext_.calculator_enabled);
  json += L",\"record_enabled\":";
  json += flag(ext_.record_enabled);
  json += L",\"screenshot_max_pins\":";
  json += std::to_wstring(ext_.screenshot_max_pins);
  json += L",\"record_quality\":";
  json += std::to_wstring(ext_.record_quality);
  json += L",\"notepad_folder\":\"";
  json += JsonEscape(ext_.notepad_folder);
  json += L"\",\"record_dir\":\"";
  json += JsonEscape(ext_.record_dir);
  json += L"\",\"notepad_folder_exists\":";
  json += ext_.notepad_folder_exists ? L"true" : L"false";
  json += L",\"record_dir_exists\":";
  json += ext_.record_dir_exists ? L"true" : L"false";
  json += L",\"desknote_shortcut_desktop\":";
  json += ext_.desknote_shortcut_desktop ? L"true" : L"false";
  json += L",\"desknote_shortcut_start_menu\":";
  json += ext_.desknote_shortcut_start_menu ? L"true" : L"false";
  json += L",\"record_mic\":\"";
  json += JsonEscape(ext_.record_mic);
  json += L"\",\"record_mics\":[";
  for (size_t i = 0; i < ext_.record_mics.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"\"" + JsonEscape(ext_.record_mics[i]) + L"\"";
  }
  json += L"]";
  json += L",\"notepad_folder_default\":\"";
  json += JsonEscape(ext_.notepad_folder_default);
  json += L"\",\"record_dir_default\":\"";
  json += JsonEscape(ext_.record_dir_default);
  json += L"\",\"page_folders\":[";
  for (size_t i = 0; i < ext_.page_folders.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"{\"name\":\"";
    json += JsonEscape(ext_.page_folders[i].name);
    json += L"\",\"path\":\"";
    json += JsonEscape(ext_.page_folders[i].path);
    json += L"\"}";
  }
  json += L"],\"whitelist\":[";
  for (size_t i = 0; i < ext_.whitelist.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(ext_.whitelist[i]);
    json += L'"';
  }
  json += L"],\"search_desktop\":";
  json += flag(ext_.search_desktop);
  json += L",\"search_documents\":";
  json += flag(ext_.search_documents);
  json += L",\"search_downloads\":";
  json += flag(ext_.search_downloads);
  json += L",\"search_all_drives\":";
  json += flag(ext_.search_all_drives);
  json += L",\"search_max_results\":";
  json += std::to_wstring(ext_.search_max_results);
  json += L",\"search_max_depth\":";
  json += std::to_wstring(ext_.search_max_depth);
  json += L",\"search_include_open_folders\":";
  json += flag(ext_.search_include_open_folders);
  json += L",\"search_include_hidden\":";
  json += flag(ext_.search_include_hidden);
  json += L",\"search_threads\":";
  json += std::to_wstring(ext_.search_threads);
  json += L",\"pet_show_bubbles\":";
  json += flag(ext_.pet_show_bubbles);
  json += L",\"pet_size_scale\":";
  {
    // Invariant decimal point — locale swprintf("%.2f") can emit "1,00" and
    // break JSON.parse / ExecuteScript for the entire state payload.
    float scale = ext_.pet_size_scale;
    if (!(scale > 0.f) || scale > 8.f) {
      scale = 1.f;
    }
    const int centi = static_cast<int>(scale * 100.f + 0.5f);
    json += std::to_wstring(centi / 100);
    json += L'.';
    wchar_t frac[8];
    swprintf_s(frac, L"%02d", centi % 100);
    json += frac;
  }
  json += L",\"pet_character\":\"";
  json += JsonEscape(ext_.pet_character);
  json += L"\",\"pet_characters\":[";
  for (size_t i = 0; i < ext_.pet_characters.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(ext_.pet_characters[i]);
    json += L'"';
  }
  json += L"],\"dock_edge\":";
  json += std::to_wstring(ext_.dock_edge);
  json += L",\"dock_opacity\":";
  json += std::to_wstring(ext_.dock_opacity);
  json += L",\"dock_items\":[";
  for (size_t i = 0; i < ext_.dock_items.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(ext_.dock_items[i]);
    json += L'"';
  }
  json += L"],\"exclude_patterns\":[";
  for (size_t i = 0; i < ext_.exclude_patterns.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L'"';
    json += JsonEscape(ext_.exclude_patterns[i]);
    json += L'"';
  }
  json += L']';
  // U1 organize categories — read fresh from rule_store so the UI always shows
  // the persisted values (not whatever App may have staged in ext_).
  json += L",\"category_fence_map\":\"";
  {
    CategoryFenceMap fence_map;
    FilenameRulesMap filename_rules;
    LoadCategoriesBoth(&fence_map, &filename_rules);  // single file read
    json += JsonEscape(SerializeCategoryFenceMap(fence_map));
    json += L"\",\"filename_rules\":\"";
    json += JsonEscape(SerializeFilenameRules(filename_rules));
  }
  json += L"\"";
  json += L",\"desktop_right_click_menu\":";
  json += flag(ext_.desktop_right_click_menu);
  json += L",\"show_fences\":";
  json += flag(ext_.show_fences);
  json += L",\"double_click_hide\":";
  json += flag(ext_.double_click_hide);
  json += L",\"enable_public_desktop\":";
  json += flag(ext_.enable_public_desktop);
  json += L",\"show_page_indicator\":";
  json += flag(ext_.show_page_indicator);
  json += L",\"balanced_game_mode\":";
  json += flag(ext_.balanced_game_mode);
  json += L",\"glass_radius_override\":";
  json += std::to_wstring(ext_.glass_radius_override);
  json += L",\"glass_opacity_pct\":";
  json += std::to_wstring(ext_.glass_opacity_pct);
  json += L",\"glass_specular_pct\":";
  json += std::to_wstring(ext_.glass_specular_pct);
  json += L",\"clock_widget_enabled\":";
  json += flag(ext_.clock_widget_enabled);
  json += L",\"totp_widget_enabled\":";
  json += flag(ext_.totp_widget_enabled);
  json += L",\"ssh_terminal_enabled\":";
  json += flag(ext_.ssh_terminal_enabled);
  json += L",\"totp_account_unlocked\":";
  json += flag(ext_.totp_account_unlocked);
  json += L",\"totp_account_login\":\"";
  json += JsonEscape(ext_.totp_account_login);
  json += L"\",\"is_admin\":";
  json += ext_.is_admin ? L"true" : L"false";
  json += L",\"dynamic_island_enabled\":";
  json += flag(ext_.dynamic_island_enabled);
  json += L",\"page_display_mode\":\"";
  json += JsonEscape(WidenUtf8(
      ext_.page_display_mode == "edge" ? "edge" : "pet"));
  json += L"\",\"page_bar_style\":\"";
  json += JsonEscape(WidenUtf8(ext_.page_bar_style));
  json += L"\",\"lang\":\"";
  json += JsonEscape(WidenUtf8(ext_.lang.empty() ? "zh" : ext_.lang));
  json += L"\",\"app_version\":\"";
  json += JsonEscape(ext_.app_version);
  json += L"\",\"theme_id\":\"";
  json += JsonEscape(WidenUtf8(ext_.theme_id));
  json += L"\",\"ui_theme\":\"";
  json += JsonEscape(WidenUtf8(ext_.ui_theme));
  json += L"\",\"themes\":[";
  for (size_t i = 0; i < ext_.themes.size(); ++i) {
    if (i) {
      json += L',';
    }
    const auto& t = ext_.themes[i];
    json += L"{\"id\":\"";
    json += JsonEscape(WidenUtf8(t.id));
    json += L"\",\"name\":\"";
    json += JsonEscape(t.name);
    json += L"\"";
    if (!t.bg.empty()) {
      json += L",\"bg\":\"" + JsonEscape(t.bg) + L"\"";
      json += L",\"bg_top\":\"" + JsonEscape(t.bg_top) + L"\"";
      json += L",\"bg_mid\":\"" + JsonEscape(t.bg_mid) + L"\"";
      json += L",\"mid_pos\":" + std::to_wstring(t.mid_pos);
      json += L",\"accent\":\"" + JsonEscape(t.accent) + L"\"";
      json += L",\"text\":\"" + JsonEscape(t.text) + L"\"";
      json += L",\"plate\":\"" + JsonEscape(t.plate) + L"\"";
      json += L",\"plate_edge\":\"" + JsonEscape(t.plate_edge) + L"\"";
      json += L",\"plate_radius\":" + std::to_wstring(t.plate_radius);
      json += L",\"alpha\":" + std::to_wstring(t.alpha);
      json += L",\"alpha_top\":" + std::to_wstring(t.alpha_top);
      json += L",\"alpha_mid\":" + std::to_wstring(t.alpha_mid);
      json += L",\"alpha_bottom\":" + std::to_wstring(t.alpha_bottom);
      json += L",\"radius\":" + std::to_wstring(t.radius);
      json += L",\"tab_radius\":" + std::to_wstring(t.tab_radius);
      json += L",\"light\":" + std::wstring(t.light ? L"true" : L"false");
      json += L",\"texture\":" + std::to_wstring(t.texture);
      json += L",\"texture_alpha\":" + std::to_wstring(t.texture_alpha);
      json += L",\"sheen\":" + std::to_wstring(t.sheen);
      json += L",\"sheen_color\":\"" + JsonEscape(t.sheen_color) + L"\"";
      json += L",\"edge\":" + std::to_wstring(t.edge);
      json += L",\"edge_color\":\"" + JsonEscape(t.edge_color) + L"\"";
      json += L",\"decor\":" + std::to_wstring(t.decor);
      json += L",\"decor_color\":\"" + JsonEscape(t.decor_color) + L"\"";
      json += L",\"title_dot\":" + std::to_wstring(t.title_dot);
      json += L",\"ornament\":" + std::to_wstring(t.ornament);
      json += L",\"ornament_id\":\"" +
              JsonEscape(WidenUtf8(t.ornament_id)) + L"\"";
      json += L",\"island_alpha\":" + std::to_wstring(t.island_alpha);
      json += L",\"dock_alpha\":" + std::to_wstring(t.dock_alpha);
      json += L",\"bubble_alpha\":" + std::to_wstring(t.bubble_alpha);
      json += L",\"shadow_blur\":" + std::to_wstring(t.shadow_blur);
      json += L",\"shadow_dy\":" + std::to_wstring(t.shadow_dy);
    }
    json += L"}";
  }
  json += L"],\"ui_themes\":[";
  for (size_t i = 0; i < ext_.ui_themes.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"{\"id\":\"";
    json += JsonEscape(WidenUtf8(ext_.ui_themes[i].id));
    json += L"\",\"name\":\"";
    json += JsonEscape(ext_.ui_themes[i].name);
    json += L"\"}";
  }
  json += L"],\"fence_cards\":[";
  for (size_t i = 0; i < ext_.fence_cards.size(); ++i) {
    if (i) {
      json += L',';
    }
    const auto& c = ext_.fence_cards[i];
    json += L"{\"index\":";
    json += std::to_wstring(c.index);
    json += L",\"title\":\"";
    json += JsonEscape(c.title);
    json += L"\",\"page\":";
    json += std::to_wstring(c.page);
    json += L",\"pages\":[";
    if (c.pages.empty()) {
      json += std::to_wstring(c.page);
    } else {
      for (size_t pi = 0; pi < c.pages.size(); ++pi) {
        if (pi) {
          json += L',';
        }
        json += std::to_wstring(c.pages[pi]);
      }
    }
    json += L"],\"style_id\":\"";
    json += JsonEscape(WidenUtf8(c.style_id));
    json += L"\",\"opacity_pct\":";
    json += std::to_wstring(c.opacity_pct);
    json += L",\"system\":";
    json += c.system_fence ? L"true" : L"false";
    json += L",\"position_locked\":";
    json += c.position_locked ? L"true" : L"false";
    json += L",\"content_locked\":";
    json += c.content_locked ? L"true" : L"false";
    json += L",\"label_lines\":";
    json += std::to_wstring(c.label_lines);
    json += L",\"show_labels\":";
    json += c.show_labels ? L"true" : L"false";
    json += L",\"cell_scale\":";
    json += std::to_wstring(c.cell_scale);
    json += L",\"sort_by\":\"";
    json += JsonEscape(WidenUtf8(c.sort_by.empty() ? "name" : c.sort_by));
    json += L"\",\"sort_desc\":";
    json += c.sort_desc ? L"true" : L"false";
    json += L",\"radius\":";
    json += std::to_wstring(c.radius);
    json += L",\"show_title\":";
    json += c.show_title ? L"true" : L"false";
    json += L",\"fade_on_idle\":";
    json += c.fade_on_idle ? L"true" : L"false";
    json += L",\"visible\":";
    json += c.visible ? L"true" : L"false";
    json += L",\"has_custom_colors\":";
    json += c.has_custom_colors ? L"true" : L"false";
    json += L",\"custom_bg\":\"";
    json += JsonEscape(c.custom_bg);
    json += L"\",\"custom_accent\":\"";
    json += JsonEscape(c.custom_accent);
    json += L"\",\"organize_kinds\":[";
    for (size_t k = 0; k < c.organize_kinds.size(); ++k) {
      if (k) {
        json += L',';
      }
      json += L'"';
      json += JsonEscape(WidenUtf8(c.organize_kinds[k]));
      json += L'"';
    }
    json += L"]}";
  }
  json += L"],\"snapshots\":[";
  for (size_t i = 0; i < ext_.snapshots.size(); ++i) {
    if (i) {
      json += L',';
    }
    const auto& s = ext_.snapshots[i];
    json += L"{\"name\":\"";
    json += JsonEscape(s.name);
    json += L"\",\"meta\":\"";
    json += JsonEscape(s.meta);
    json += L"\",\"focus_page\":";
    json += std::to_wstring(s.focus_page);
    json += L",\"work_w\":";
    json += std::to_wstring(s.work_w);
    json += L",\"work_h\":";
    json += std::to_wstring(s.work_h);
    json += L",\"page_names\":[";
    for (size_t p = 0; p < s.page_names.size(); ++p) {
      if (p) {
        json += L',';
      }
      json += L'"';
      json += JsonEscape(s.page_names[p]);
      json += L'"';
    }
    json += L"],\"preview\":[";
    for (size_t j = 0; j < s.preview.size(); ++j) {
      if (j) {
        json += L',';
      }
      const auto& b = s.preview[j];
      json += L"{\"title\":\"";
      json += JsonEscape(b.title);
      json += L"\",\"x\":";
      json += std::to_wstring(b.x);
      json += L",\"y\":";
      json += std::to_wstring(b.y);
      json += L",\"w\":";
      json += std::to_wstring(b.w);
      json += L",\"h\":";
      json += std::to_wstring(b.h);
      json += L",\"page\":";
      json += std::to_wstring(b.page);
      json += L",\"style_id\":\"";
      json += JsonEscape(WidenUtf8(b.style_id));
      json += L"\",\"collapsed\":";
      json += b.collapsed ? L"true" : L"false";
      json += L",\"icon_count\":";
      json += std::to_wstring(b.icon_count);
      json += L",\"pin_thumbs\":[";
      for (size_t t = 0; t < b.pin_thumbs.size(); ++t) {
        if (t) {
          json += L',';
        }
        json += L'"';
        json += JsonEscape(WidenUtf8(b.pin_thumbs[t]));
        json += L'"';
      }
      json += L"]}";
    }
    json += L"],\"icons\":[";
    for (size_t k = 0; k < s.icons.size(); ++k) {
      if (k) {
        json += L',';
      }
      json += L"{\"x\":";
      json += std::to_wstring(s.icons[k].x);
      json += L",\"y\":";
      json += std::to_wstring(s.icons[k].y);
      if (!s.icons[k].thumb.empty()) {
        json += L",\"thumb\":\"";
        json += JsonEscape(WidenUtf8(s.icons[k].thumb));
        json += L'"';
      }
      json += L'}';
    }
    json += L"]}";
  }
  json += L"],\"hotkeys\":[";
  for (size_t i = 0; i < hotkey_rows_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"{\"id\":\"";
    json += JsonEscape(hotkey_rows_[i].id);
    json += L"\",\"label\":\"";
    json += JsonEscape(hotkey_rows_[i].label);
    json += L"\",\"chord\":\"";
    json += JsonEscape(hotkey_rows_[i].chord);
    json += L"\",\"preferred\":\"";
    json += JsonEscape(hotkey_rows_[i].preferred);
    json += L"\",\"status\":\"";
    json += JsonEscape(hotkey_rows_[i].status);
    json += L"\"}";
  }
  json += L"],\"focus_sub\":\"";
  json += JsonEscape(focus_sub_);
  json += L"\"}";
  return json;
}

void SettingsWindow::PushAdminUsers(bool ok, const std::wstring& rows_json,
                                    const std::wstring& error) {
  // 应答绑账号（F2-3）：捕获当前身份，flush/页面双校验，换号后
  // 旧管理员列表绝不回放到新账号页面。
  const std::wstring account = NormalizeAccountLocal(ext_.totp_account_login);
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !web_ready_ || !IsOpen()) {
    // 隐藏/未就绪：暂存待 Show flush，绝不 Resume 挂起页（C-P1-1）。
    admin_users_pending_ = true;
    admin_users_ok_ = ok;
    admin_users_rows_ = rows_json;
    admin_users_error_ = error;
    admin_users_account_ = account;
    return;
  }
  webguard::ResumeForHostCall(suspend_state_, web);

  const std::wstring script =
      L"(function(){try{"
      L"if(typeof window.applyAdminUsers==='function'){"
      L"window.applyAdminUsers(" + std::wstring(ok ? L"true" : L"false") +
      L",\"" + EscapeJsStringLiteral(rows_json) + L"\",\"" +
      EscapeJsStringLiteral(error) + L"\",\"" +
      EscapeJsStringLiteral(account) + L"\");"
      L"}else{window.__adminUsersPending={ok:" +
      std::wstring(ok ? L"true" : L"false") + L",rows:\"" +
      EscapeJsStringLiteral(rows_json) + L"\",error:\"" +
      EscapeJsStringLiteral(error) + L"\",account:\"" +
      EscapeJsStringLiteral(account) + L"\"};}"
      L"}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SettingsWindow::PushAdminAction(bool ok, const std::wstring& error) {
  const std::wstring account = NormalizeAccountLocal(ext_.totp_account_login);
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !web_ready_ || !IsOpen()) {
    admin_action_pending_ = true;
    admin_action_ok_ = ok;
    admin_action_error_ = error;
    admin_action_account_ = account;
    return;
  }
  webguard::ResumeForHostCall(suspend_state_, web);

  const std::wstring script =
      L"(function(){try{"
      L"if(typeof window.applyAdminAction==='function'){"
      L"window.applyAdminAction(" + std::wstring(ok ? L"true" : L"false") +
      L",\"" + EscapeJsStringLiteral(error) + L"\",\"" +
      EscapeJsStringLiteral(account) + L"\");"
      L"}else{window.__adminActionPending={ok:" +
      std::wstring(ok ? L"true" : L"false") + L",error:\"" +
      EscapeJsStringLiteral(error) + L"\",account:\"" +
      EscapeJsStringLiteral(account) + L"\"};}"
      L"}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SettingsWindow::PushState() {
  auto* web = static_cast<ICoreWebView2*>(webview_);
  // 隐藏挂起时只置 pending（C-P1-1）：旧逻辑任意宿主推送都
  // ResumeForHostCall 唤醒页面且永不重睡，设置页常驻 ~390MB。
  // 状态已存在成员里，Show() flush 时 BuildStateJson 取最新值。
  if (!web || !web_ready_ || !IsOpen()) {
    push_pending_ = true;
    return;
  }
  // Coalesce: while OnWebReady fills pages/fence_cards/snapshots, skip
  // intermediate posts so the page does not paint empty then miss the real one.
  if (ready_handling_) {
    push_pending_ = true;
    return;
  }
  push_pending_ = false;
  webguard::ResumeForHostCall(suspend_state_, web);
  std::wstring json = BuildStateJson();
  focus_sub_.clear();  // one-shot navigation hint

  // Single channel: ExecuteScript(applyState) is the reliable path.
  // PostWebMessageAsString is dropped when nested inside WebMessageReceived,
  // which left the fence/page list empty on some machines.
  const std::wstring script =
      L"(function(){try{var s=\"" + EscapeJsStringLiteral(json) +
      L"\";var m=JSON.parse(s);"
      L"if(typeof window.applyState==='function'){window.applyState(m);}"
      L"else{window.__desktidyPendingState=m;}}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SettingsWindow::SetUpdateStatus(const std::wstring& text) {
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !web_ready_ || !IsOpen()) {
    update_status_pending_ = true;
    update_status_text_ = text;
    return;
  }
  webguard::ResumeForHostCall(suspend_state_, web);
  const std::wstring script =
      L"(function(){try{if(typeof window.applyUpdateStatus==='function'){"
      L"window.applyUpdateStatus(\"" +
      EscapeJsStringLiteral(text) + L"\");}}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SettingsWindow::SetExtensionState(const ExtState& ext) {
  // 身份变化（登出/换号/失去管理员）清 admin pending（F2-3），
  // 旧应答不回放到新身份页面。
  if (NormalizeAccountLocal(ext_.totp_account_login) !=
          NormalizeAccountLocal(ext.totp_account_login) ||
      (ext_.is_admin && !ext.is_admin)) {
    admin_users_pending_ = false;
    admin_users_rows_.clear();
    admin_users_error_.clear();
    admin_users_account_.clear();
    admin_action_pending_ = false;
    admin_action_error_.clear();
    admin_action_account_.clear();
  }
  ext_ = ext;
  PushState();
}

void SettingsWindow::ApplyUiThemeVars(
    const std::unordered_map<std::string, std::string>& vars) {
  // 宿主底色先行同步（页面未 ready 也不能丢：下一次打开/导航的
  // 首帧就靠它）；vars 里的 window/content 即新主题色调。
  {
    const auto wit = vars.find("window");
    const auto cit = vars.find("content");
    const COLORREF win =
        wit != vars.end() ? ParseHexColor(wit->second) : CLR_INVALID;
    const COLORREF content =
        cit != vars.end() ? ParseHexColor(cit->second) : CLR_INVALID;
    if (hwnd_ && IsWindow(hwnd_) && win != CLR_INVALID) {
      HDC hdc = GetDC(hwnd_);
      if (hdc) {
        PaintThemeBackground(hwnd_, hdc, win);
        ReleaseDC(hwnd_, hdc);
      }
    }
    if (host_ && IsWindow(host_) && content != CLR_INVALID) {
      HDC hdc = GetDC(host_);
      if (hdc) {
        PaintThemeBackground(host_, hdc, content);
        ReleaseDC(host_, hdc);
      }
    }
    if (controller_ && content != CLR_INVALID) {
      ComPtr<ICoreWebView2Controller2> c2;
      if (SUCCEEDED(static_cast<ICoreWebView2Controller*>(controller_)
                        ->QueryInterface(IID_PPV_ARGS(&c2))) &&
          c2) {
        COREWEBVIEW2_COLOR bg{};
        bg.A = 255;
        bg.R = GetRValue(content);
        bg.G = GetGValue(content);
        bg.B = GetBValue(content);
        c2->put_DefaultBackgroundColor(bg);
      }
    }
  }
  if (!webview_ || !web_ready_ || !IsOpen()) {
    // 宿主底色上面已同步；页面变量暂存待 Show flush，不唤醒挂起页。
    theme_vars_pending_ = true;
    theme_vars_ = vars;
    return;
  }
  std::wstring json = L"{\"type\":\"ui_theme\",\"vars\":{";
  bool first = true;
  for (const auto& kv : vars) {
    if (!first) {
      json += L',';
    }
    first = false;
    json += L'"';
    json += JsonEscape(WidenUtf8(kv.first));
    json += L"\":\"";
    json += JsonEscape(WidenUtf8(kv.second));
    json += L'"';
  }
  json += L"}}";
  auto* web = static_cast<ICoreWebView2*>(webview_);
  webguard::ResumeForHostCall(suspend_state_, web);
  std::wstring script =
      L"(function(){try{var m=" + json +
      L";if(typeof window.applyUiTheme==='function'){window.applyUiTheme(m);}"
      L"}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
}

void SettingsWindow::SetHotkeyRows(const std::vector<HotkeyRow>& rows) {
  hotkey_rows_ = rows;
  PushState();
}

void SettingsWindow::FocusSubpage(const std::wstring& sub) {
  focus_sub_ = sub;
  PushState();
}

void SettingsWindow::OnWebReady() {
  if (ready_handling_) {
    return;
  }
  ready_handling_ = true;
  if (host_) {
    KillTimer(host_, 7701);
    KillTimer(host_, 7702);
  }
  web_ready_ = true;
  // Prefer App-driven full refresh (snapshots / fence_cards) when wired.
  // PushState is suppressed while ready_handling_ so we emit one full payload.
  push_pending_ = true;
  if (on_ready_) {
    on_ready_();
  }
  ready_handling_ = false;
  FlushPendingPushes();  // 隐藏时内部判 IsOpen 只保留 pending
}

void SettingsWindow::OnWebMessage(const std::wstring& json) {
  const std::wstring type = JsonStringField(json, L"type");
  if (type == L"ready") {
    // Defer out of WebMessageReceived — nested PostWebMessage is flaky.
    if (host_) {
      SetTimer(host_, 7702, 1, nullptr);
    } else {
      OnWebReady();
    }
    return;
  }
  if (type == L"toggle") {
    const std::wstring id = JsonStringField(json, L"id");
    const bool value = JsonBoolField(json, L"value", false);
    // Keep ext_ in sync before App callbacks trigger SyncPageChrome/PushState.
    ApplyExtToggleLocal(id, value);
    if (id == L"dock" && on_dock_) {
      dock_on_ = value;
      on_dock_(value);
    } else if (id == L"pet" && on_pet_) {
      pet_on_ = value;
      on_pet_(value);
    } else if (id == L"autostart" && on_autostart_) {
      autostart_on_ = value;
      on_autostart_(value);
    } else if (id == L"org_startup" && on_org_startup_) {
      org_startup_on_ = value;
      on_org_startup_(value);
    } else if (on_ext_toggle_) {
      on_ext_toggle_(id, value);
    }
    return;
  }
  if (type == L"field") {
    const std::wstring id = JsonStringField(json, L"id");
    // Detect the value's form from its first character, not from
    // JsonStringField() returning empty: an emptied text field is a legitimate
    // `"value":""`, and treating that as "unquoted" stored the two literal
    // quote characters as the folder path.
    std::wstring value;
    {
      const std::wstring needle = L"\"value\"";
      size_t p = json.find(needle);
      if (p != std::wstring::npos) {
        p = json.find(L':', p + needle.size());
        if (p != std::wstring::npos) {
          ++p;
          while (p < json.size() && (json[p] == L' ' || json[p] == L'\t')) {
            ++p;
          }
          if (p < json.size() && json[p] == L'"') {
            value = JsonStringField(json, L"value");
          } else {
            while (p < json.size() && json[p] != L',' && json[p] != L'}') {
              value.push_back(json[p++]);
            }
            while (!value.empty() &&
                   (value.back() == L' ' || value.back() == L'\t' ||
                    value.back() == L'\r' || value.back() == L'\n')) {
              value.pop_back();
            }
          }
        }
      }
    }
    // U1 organize categories: persist locally (rule_store) instead of the
    // generic app_prefs field path.
    if (id == L"category_fence_map") {
      ext_.category_fence_map_text = value;
      SaveCategoryFenceMap(ParseCategoryFenceMapText(value));
      return;
    }
    if (id == L"filename_rules") {
      ext_.filename_rules_text = value;
      SaveFilenameRules(ParseFilenameRulesText(value));
      return;
    }
    if (id == L"glass_radius_override") {
      ext_.glass_radius_override =
          (std::max)(0, (std::min)(28, _wtoi(value.c_str())));
    } else if (id == L"glass_opacity_pct") {
      ext_.glass_opacity_pct =
          (std::max)(0, (std::min)(100, _wtoi(value.c_str())));
    } else if (id == L"glass_specular_pct") {
      ext_.glass_specular_pct =
          (std::max)(0, (std::min)(150, _wtoi(value.c_str())));
    }
    if (on_ext_field_) {
      on_ext_field_(id, value);
    }
    return;
  }
  if (type != L"action") {
    return;
  }
  // Leave WebMessageReceived before any host work. Nested MistWebDialog /
  // MessageBox / PromptText from this stack caused blank freezes (rename page).
  if (hwnd_) {
    pending_action_jsons_.push_back(json);
    PostMessageW(hwnd_, WM_APP + 70, 0, 0);
  } else {
    DispatchAction(json);
  }
}

void SettingsWindow::DispatchAction(const std::wstring& json) {
  const std::wstring id = JsonStringField(json, L"id");
  if (id == L"add" && on_add_) {
    on_add_();
  } else if (id == L"remove" && on_remove_) {
    selected_ = JsonIntField(json, L"index", selected_);
    on_remove_(selected_);
  } else if (id == L"seat" && on_seat_) {
    on_seat_();
  } else if (id == L"apply") {
    selected_ = JsonIntField(json, L"index", selected_);
    const std::wstring title = JsonStringField(json, L"title");
    const int page = JsonIntField(json, L"page", 0);
    if (on_rename_ && !title.empty()) {
      on_rename_(selected_, title);
    }
    if (on_page_) {
      on_page_(selected_, page);
    }
  } else if (id == L"org_virtual" && on_org_virtual_) {
    on_org_virtual_();
  } else if (id == L"rules" && on_edit_rules_) {
    on_edit_rules_();
  } else if (id == L"whitelist" && on_whitelist_) {
    on_whitelist_();
  } else if (id == L"admin_list" && on_command_) {
    on_command_(L"admin_list");
  } else if (id == L"admin_create" && on_command_) {
    // 载荷用竖线分隔，避免在 C++ 里解析 JSON。
    on_command_(L"admin_create:" + JsonStringField(json, L"payload"));
  } else if (id == L"admin_reset" && on_command_) {
    on_command_(L"admin_reset:" + JsonStringField(json, L"payload"));
  } else if (id == L"admin_delete" && on_command_) {
    on_command_(L"admin_delete:" + JsonStringField(json, L"payload"));
  } else if (id == L"whitelist_pick" && on_command_) {
    on_command_(L"whitelist_pick");
  } else if (id == L"whitelist_add" && on_command_) {
    on_command_(L"whitelist_add:" + JsonStringField(json, L"value"));
  } else if (id == L"whitelist_remove" && on_command_) {
    on_command_(L"whitelist_remove:" +
                std::to_wstring(JsonIntField(json, L"index", -1)));
  } else if (id == L"org_preview" && on_org_preview_) {
    on_org_preview_();
  } else if (id == L"org_reassign" && on_org_reassign_) {
    on_org_reassign_();
  } else if (id == L"folders" && on_page_folders_) {
    on_page_folders_();
  } else if (id == L"folder_remove" && on_command_) {
    on_command_(L"folder_remove:" +
                std::to_wstring(JsonIntField(json, L"index", 0)));
  } else if (id == L"record" && on_record_cfg_) {
    on_record_cfg_();
  } else if (id == L"help" && on_help_) {
    on_help_();
  } else if (id == L"snap_save" && on_snap_save_) {
    on_snap_save_();
  } else if (id == L"snap_manage" && on_snap_manage_) {
    on_snap_manage_();
  } else if (id == L"snap_refresh" && on_command_) {
    on_command_(L"snap_refresh");
  } else if (id == L"snap_apply" && on_command_) {
    on_command_(L"snap_apply:" +
                std::to_wstring(JsonIntField(json, L"index", 0)));
  } else if (id == L"snap_delete" && on_command_) {
    on_command_(L"snap_delete:" +
                std::to_wstring(JsonIntField(json, L"index", 0)));
  } else if (id == L"layout" && on_layout_) {
    on_layout_();
  } else if (id == L"notes" && on_notes_) {
    on_notes_();
  } else if (id == L"theme" && on_theme_) {
    on_theme_();
  } else if (id == L"hotkeys" && on_hotkeys_) {
    on_hotkeys_();
  } else if (id == L"hotkeys_refresh") {
    if (on_command_) {
      on_command_(id);
    } else {
      PushState();
    }
  } else if (id == L"hotkey_help" && on_hotkey_help_) {
    on_hotkey_help_();
  } else if (id == L"hotkey_capture" && on_hotkey_capture_) {
    on_hotkey_capture_(JsonStringField(json, L"key"));
  } else if (id == L"hotkey_set" && on_hotkey_set_) {
    on_hotkey_set_(JsonStringField(json, L"key"),
                   JsonStringField(json, L"chord"));
  } else if (id == L"fence_set_style" && on_fence_style_) {
    on_fence_style_(JsonIntField(json, L"index", 0),
                    JsonStringField(json, L"value"));
  } else if (id == L"fence_set_style_all" && on_fence_style_all_) {
    on_fence_style_all_(JsonStringField(json, L"value"));
  } else if (id == L"fence_set_opacity" && on_fence_opacity_) {
    on_fence_opacity_(JsonIntField(json, L"index", 0),
                      JsonIntField(json, L"value", 70));
  } else if (id == L"fence_set_colors" && on_fence_colors_) {
    on_fence_colors_(JsonIntField(json, L"index", 0),
                     JsonIntField(json, L"enabled", 0) != 0,
                     JsonStringField(json, L"bg"),
                     JsonStringField(json, L"accent"));
  } else if (id == L"fence_set_page" && on_fence_page_card_) {
    on_fence_page_card_(JsonIntField(json, L"index", 0),
                        JsonIntField(json, L"page", 0));
  } else if (id == L"fence_set_labels" && on_fence_labels_) {
    on_fence_labels_(JsonIntField(json, L"index", 0),
                     JsonIntField(json, L"lines", 2),
                     JsonIntField(json, L"show", 1) != 0);
  } else if (id == L"fence_set_scale" && on_fence_scale_) {
    on_fence_scale_(JsonIntField(json, L"index", 0),
                    JsonIntField(json, L"value", 100));
  } else if (id == L"fence_set_sort" && on_fence_sort_) {
    on_fence_sort_(JsonIntField(json, L"index", 0),
                   JsonStringField(json, L"by"),
                   JsonIntField(json, L"desc", 0) != 0);
  } else if (id == L"fence_set_radius" && on_fence_radius_) {
    on_fence_radius_(JsonIntField(json, L"index", 0),
                     JsonIntField(json, L"value", -1));
  } else if (id == L"fence_toggle_title" && on_fence_title_) {
    on_fence_title_(JsonIntField(json, L"index", 0));
  } else if (id == L"fence_toggle_fade" && on_fence_fade_) {
    on_fence_fade_(JsonIntField(json, L"index", 0));
  } else if (id == L"goto_page" && on_command_) {
    current_page_ = JsonIntField(json, L"page", current_page_);
    on_command_(L"goto_page:" + std::to_wstring(current_page_));
  } else if (id == L"rename_fence") {
    selected_ = JsonIntField(json, L"index", selected_);
    if (on_command_) {
      on_command_(L"rename_fence:" + std::to_wstring(selected_));
    }
  } else if (id == L"edit_fence" && on_command_) {
    selected_ = JsonIntField(json, L"index", selected_);
    // edit_fence:INDEX|kinds|title — title last so it may contain '|' rarely;
    // UI escapes '|' out of the name field.
    const std::wstring kinds = JsonStringField(json, L"kinds");
    std::wstring title = JsonStringField(json, L"title");
    for (auto& ch : title) {
      if (ch == L'|') {
        ch = L'/';
      }
    }
    on_command_(L"edit_fence:" + std::to_wstring(selected_) + L"|" + kinds +
                L"|" + title);
  } else if (id == L"fence_toggle_lock" && on_command_) {
    on_command_(L"fence_toggle_lock:" +
                std::to_wstring(JsonIntField(json, L"index", 0)));
  } else if (id == L"fence_toggle_content_lock" && on_command_) {
    on_command_(L"fence_toggle_content_lock:" +
                std::to_wstring(JsonIntField(json, L"index", 0)));
  } else if (id == L"fence_toggle_visible" && on_command_) {
    on_command_(L"fence_toggle_visible:" +
                std::to_wstring(JsonIntField(json, L"index", 0)));
  } else if (id == L"toggle_page_lock" && on_command_) {
    on_command_(L"toggle_page_lock:" +
                std::to_wstring(JsonIntField(json, L"page", 0)));
  } else if (id == L"fence_apply_all" && on_ext_field_) {
    // Reuse theme_id path → SetAllFenceStyle (all fences + default preset).
    // 只改分区配色，不碰界面深浅。
    const std::wstring style = JsonStringField(json, L"value");
    on_ext_field_(L"theme_id",
                  style.empty() ? WidenUtf8("navy") : style);
  } else if (on_command_) {
    on_command_(id);
  }
}

void SettingsWindow::ApplyStyle(COLORREF, COLORREF, COLORREF) {}

void SettingsWindow::Destroy() {
  DestroyWebView();
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
}

void SettingsWindow::Show() {
  if (!hwnd_) {
    return;
  }
  ApplyBrandWindowIcons(hwnd_);
  // Theme may have changed while hidden: repaint host tones on show
  // instead of revealing the previous theme's background.
  InvalidateRect(hwnd_, nullptr, TRUE);
  if (host_) {
    InvalidateRect(host_, nullptr, TRUE);
  }
  // Tray re-open: restore if minimized; SW_SHOW alone leaves iconic windows
  // stuck and looks like "no reaction".
  if (IsIconic(hwnd_)) {
    ShowWindow(hwnd_, SW_RESTORE);
  } else {
    ShowWindow(hwnd_, SW_SHOW);
  }
  // 市面标准规范：干净拉起前台，绝不在 TOPMOST 与 NOTOPMOST 间震荡。
  // 从托盘（Shell_TrayWnd）或桌面（Progman）触发时绕过跨进程前台锁，确保稳稳盖在分区上方。
  const HWND fg = GetForegroundWindow();
  const DWORD cur_tid = GetCurrentThreadId();
  const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
  const bool attached =
      (fg_tid != 0 && fg_tid != cur_tid)
          ? (AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE)
          : false;
  SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  BringWindowToTop(hwnd_);
  SetForegroundWindow(hwnd_);
  SetActiveWindow(hwnd_);
  if (attached) {
    AttachThreadInput(cur_tid, fg_tid, FALSE);
  }
  if (!web_available_) {
    CreateWebView();
  }
  ResizeWebView();
  // Resume a hide/minimize-suspended page before revealing it; JS
  // state (inputs, scroll, subpage) survives the round trip.
  webguard::ResumeOnShow(suspend_state_,
                         static_cast<ICoreWebView2*>(webview_));
  if (controller_) {
    static_cast<ICoreWebView2Controller*>(controller_)->put_IsVisible(TRUE);
  }
  // Reload only when the document is not ready yet. Re-navigating on every
  // tray open triggered ready→push storms and desktop fence flashing.
  if (webview_ && !web_ready_) {
    NavigateHome();
  }
  if (on_shown_) {
    on_shown_();
  }
  FlushPendingPushes();
}

void SettingsWindow::FlushPendingPushes() {
  if (!IsOpen() || !webview_ || !web_ready_) {
    return;  // 页面未就绪时保留 pending，ready 后 Show/OnWebReady 再 flush
  }
  if (theme_vars_pending_) {
    theme_vars_pending_ = false;
    ApplyUiThemeVars(theme_vars_);
  }
  if (push_pending_) {
    PushState();
  }
  if (admin_users_pending_) {
    admin_users_pending_ = false;
    if (admin_users_account_ ==
        NormalizeAccountLocal(ext_.totp_account_login)) {
      PushAdminUsers(admin_users_ok_, admin_users_rows_, admin_users_error_);
    } else {
      admin_users_rows_.clear();
      admin_users_error_.clear();
    }
    admin_users_account_.clear();
  }
  if (admin_action_pending_) {
    admin_action_pending_ = false;
    if (admin_action_account_ ==
        NormalizeAccountLocal(ext_.totp_account_login)) {
      PushAdminAction(admin_action_ok_, admin_action_error_);
    } else {
      admin_action_error_.clear();
    }
    admin_action_account_.clear();
  }
  if (update_status_pending_) {
    update_status_pending_ = false;
    SetUpdateStatus(update_status_text_);
  }
}

void SettingsWindow::Hide() {
  if (hwnd_) {
    ShowWindow(hwnd_, SW_HIDE);
  }
  // Tray-resident window: suspend the page while hidden (state kept,
  // timers/rendering paused); Show() resumes. A failed suspend just
  // leaves it running hidden, as before.
  webguard::SuspendOnHide(
      suspend_state_,
      static_cast<ICoreWebView2Controller*>(controller_),
      static_cast<ICoreWebView2*>(webview_), web_ready_);
}

bool SettingsWindow::IsOpen() const {
  return hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
}

void SettingsWindow::SetPageNames(const std::vector<std::wstring>& names,
                                  bool push) {
  page_names_ = names;
  if (page_names_.empty()) {
    page_names_ = {L"工作", L"文档"};
  }
  if (current_page_ >= static_cast<int>(page_names_.size())) {
    current_page_ = page_names_.empty()
                        ? 0
                        : static_cast<int>(page_names_.size()) - 1;
  }
  if (push) {
    PushState();
  }
}

void SettingsWindow::SetCurrentPage(int page, bool push) {
  current_page_ = page < 0 ? 0 : page;
  if (current_page_ >= static_cast<int>(page_names_.size()) &&
      !page_names_.empty()) {
    current_page_ = static_cast<int>(page_names_.size()) - 1;
  }
  if (push) {
    PushState();
  }
}

bool SettingsWindow::ApplyExtToggleLocal(const std::wstring& id, bool value) {
  if (id == L"calculator_enabled") {
    ext_.calculator_enabled = value;
  } else if (id == L"record_enabled") {
    ext_.record_enabled = value;
  } else if (id == L"notepad_enabled") {
    ext_.notepad_enabled = value;
  } else if (id == L"elevate_hotkey_helper") {
    ext_.elevate_hotkey_helper = value;
  } else if (id == L"record_on_bar") {
    ext_.record_on_bar = value;
  } else if (id == L"calculator_on_bar") {
    ext_.calculator_on_bar = value;
  } else if (id == L"search_desktop") {
    ext_.search_desktop = value;
  } else if (id == L"search_documents") {
    ext_.search_documents = value;
  } else if (id == L"search_downloads") {
    ext_.search_downloads = value;
  } else if (id == L"search_all_drives") {
    ext_.search_all_drives = value;
  } else if (id == L"search_include_open_folders") {
    ext_.search_include_open_folders = value;
  } else if (id == L"search_include_hidden") {
    ext_.search_include_hidden = value;
  } else if (id == L"pet_show_bubbles") {
    ext_.pet_show_bubbles = value;
  } else if (id == L"desktop_right_click_menu") {
    ext_.desktop_right_click_menu = value;
  } else if (id == L"show_fences") {
    ext_.show_fences = value;
  } else if (id == L"double_click_hide") {
    ext_.double_click_hide = value;
  } else if (id == L"enable_public_desktop") {
    ext_.enable_public_desktop = value;
  } else if (id == L"show_page_indicator") {
    ext_.show_page_indicator = value;
  } else if (id == L"balanced_game_mode") {
    ext_.balanced_game_mode = value;
  } else if (id == L"clock_widget_enabled") {
    ext_.clock_widget_enabled = value;
  } else if (id == L"totp_widget_enabled") {
    ext_.totp_widget_enabled = value;
  } else if (id == L"ssh_terminal_enabled") {
    ext_.ssh_terminal_enabled = value;
  } else if (id == L"dynamic_island_enabled") {
    ext_.dynamic_island_enabled = value;
  } else {
    return false;
  }
  return true;
}

void SettingsWindow::SetFenceNames(const std::vector<std::wstring>& names) {
  fence_names_ = names;
  if (selected_ >= static_cast<int>(fence_names_.size())) {
    selected_ = fence_names_.empty() ? 0
                                     : static_cast<int>(fence_names_.size()) - 1;
  }
  // Do not PushState here — callers (RefreshSettingsList / OnReady) follow with
  // PushExtensionSettings so pages + fence_cards arrive in one payload. An early
  // push with empty page_names_ painted a blank 桌面分区 page.
}

void SettingsWindow::SetToggles(bool dock_on, bool pet_on, bool autostart_on) {
  dock_on_ = dock_on;
  pet_on_ = pet_on;
  autostart_on_ = autostart_on;
  PushState();
}

void SettingsWindow::SetOrganizePrefs(bool startup_on) {
  org_startup_on_ = startup_on;
  PushState();
}

void SettingsWindow::SetOrganizePreview(
    const std::vector<std::wstring>& preview_lines, int pending, int organized,
    int total, const std::vector<OrgFileRow>& files) {
  org_preview_ = preview_lines;
  if (pending >= 0) {
    org_pending_ = pending;
  } else {
    org_pending_ = static_cast<int>(preview_lines.size());
  }
  if (organized >= 0) {
    org_organized_ = organized;
  }
  if (total >= 0) {
    org_total_ = total;
  }
  org_files_ = files;
  if (org_files_.empty() && !preview_lines.empty()) {
    for (const auto& line : preview_lines) {
      OrgFileRow row;
      const size_t arrow = line.find(L" → ");
      row.name = arrow == std::wstring::npos ? line : line.substr(0, arrow);
      row.type = L"文件";
      row.size = L"—";
      org_files_.push_back(std::move(row));
    }
  }
  PushState();
}

void SettingsWindow::SetHandlers(VoidFn on_add, IndexFn on_remove, VoidFn on_seat,
                                 RenameFn on_rename, PageFn on_page,
                                 VoidFn on_org_virtual, BoolFn on_dock,
                                 BoolFn on_pet, VoidFn on_edit_rules,
                                 BoolFn on_autostart, VoidFn on_whitelist,
                                 VoidFn on_page_folders, VoidFn on_help,
                                 BoolFn on_org_startup,
                                 VoidFn on_record_cfg, VoidFn on_org_preview) {
  on_add_ = std::move(on_add);
  on_remove_ = std::move(on_remove);
  on_seat_ = std::move(on_seat);
  on_rename_ = std::move(on_rename);
  on_page_ = std::move(on_page);
  on_org_virtual_ = std::move(on_org_virtual);
  on_dock_ = std::move(on_dock);
  on_pet_ = std::move(on_pet);
  on_edit_rules_ = std::move(on_edit_rules);
  on_autostart_ = std::move(on_autostart);
  on_whitelist_ = std::move(on_whitelist);
  on_page_folders_ = std::move(on_page_folders);
  on_help_ = std::move(on_help);
  on_org_startup_ = std::move(on_org_startup);
  on_record_cfg_ = std::move(on_record_cfg);
  on_org_preview_ = std::move(on_org_preview);
}

void SettingsWindow::SetExtraHandlers(
    VoidFn on_snap_save, VoidFn on_snap_manage, VoidFn on_layout,
    VoidFn on_notes, VoidFn on_theme, VoidFn on_hotkeys,
    VoidFn on_hotkey_help) {
  on_snap_save_ = std::move(on_snap_save);
  on_snap_manage_ = std::move(on_snap_manage);
  on_layout_ = std::move(on_layout);
  on_notes_ = std::move(on_notes);
  on_theme_ = std::move(on_theme);
  on_hotkeys_ = std::move(on_hotkeys);
  on_hotkey_help_ = std::move(on_hotkey_help);
}

void SettingsWindow::SetCommandHandler(
    std::function<void(const std::wstring&)> on_command) {
  on_command_ = std::move(on_command);
}

LRESULT CALLBACK SettingsWindow::HostProc(HWND hwnd, UINT msg, WPARAM wparam,
                                          LPARAM lparam) {
  auto* self =
      reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  if (msg == WM_ERASEBKGND) {
    PaintThemeBackground(hwnd, reinterpret_cast<HDC>(wparam),
                         ThemeContentColor());
    return 1;
  }
  if (self && msg == WM_SIZE) {
    self->ResizeWebView();
  }
  if (self && msg == WM_TIMER && wparam == 7701) {
    KillTimer(hwnd, 7701);
    // settings.html never posted ready — still try to push so UI is not empty.
    if (!self->web_ready_) {
      self->OnWebReady();
    }
    return 0;
  }
  if (self && msg == WM_TIMER && wparam == 7702) {
    KillTimer(hwnd, 7702);
    self->OnWebReady();
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                         LPARAM lparam) {
  SettingsWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<SettingsWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self =
        reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT SettingsWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_APP + 70: {
      // 防模态重入 + 生命周期守卫：规则/布局/快照等子模态循环期间禁止重入叠开，
      // 且若期间窗口被托盘退出销毁，返回后立刻中止避免 UAF。
      if (action_busy_) {
        return 0;
      }
      const auto alive = alive_;
      action_busy_ = true;
      while (*alive && !pending_action_jsons_.empty()) {
        const std::wstring json = std::move(pending_action_jsons_.front());
        pending_action_jsons_.erase(pending_action_jsons_.begin());
        if (!json.empty()) {
          DispatchAction(json);
        }
      }
      if (*alive) {
        action_busy_ = false;
      }
      return 0;
    }
    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
      const UINT dpi = GetDpiForWindow(hwnd_);
      int min_w = MulDiv(820, dpi, 96);
      int min_h = MulDiv(560, dpi, 96);
      RECT work{};
      HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      if (mon && GetMonitorInfoW(mon, &mi)) {
        work = mi.rcWork;
      } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
      }
      const int max_min_w = static_cast<int>((work.right - work.left) * 0.9f);
      const int max_min_h = static_cast<int>((work.bottom - work.top) * 0.9f);
      if (max_min_w > 0 && min_w > max_min_w) min_w = max_min_w;
      if (max_min_h > 0 && min_h > max_min_h) min_h = max_min_h;
      mmi->ptMinTrackSize.x = min_w;
      mmi->ptMinTrackSize.y = min_h;
      return 0;
    }
    case WM_DPICHANGED: {
      const auto* suggested = reinterpret_cast<const RECT*>(lparam);
      if (suggested) {
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        ResizeWebView();
      }
      return 0;
    }
    case WM_ERASEBKGND:
      PaintThemeBackground(hwnd_, reinterpret_cast<HDC>(wparam),
                           ThemeWindowColor());
      return 1;
    case WM_SIZE:
      ResizeWebView();
      if (wparam == SIZE_MINIMIZED) {
        webguard::SuspendOnHide(
            suspend_state_,
            static_cast<ICoreWebView2Controller*>(controller_),
            static_cast<ICoreWebView2*>(webview_), web_ready_);
      } else if (IsWindowVisible(hwnd_)) {
        webguard::ResumeOnShow(suspend_state_,
                               static_cast<ICoreWebView2*>(webview_));
        if (controller_) {
          static_cast<ICoreWebView2Controller*>(controller_)
              ->put_IsVisible(TRUE);
        }
        // 最小化恢复同样 flush 隐藏期间 pending（C-P1-1）；宿主侧
        // dirty 由 on_shown_ 补推（与 Show 同口径）。
        if (wparam == SIZE_RESTORED) {
          if (on_shown_) {
            on_shown_();
          }
          FlushPendingPushes();
        }
      }
      return 0;
    case WM_CLOSE:
      // 关闭设置窗恒驻留系统托盘（无开关）；真正退出走托盘菜单「退出」。
      Hide();
      if (on_hide_to_tray_) {
        on_hide_to_tray_();
      }
      return 0;
    case WM_DESTROY:
      if (alive_) {
        *alive_ = false;
      }
      alive_ = std::make_shared<bool>(true);
      DestroyWebView();
      hwnd_ = nullptr;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}
