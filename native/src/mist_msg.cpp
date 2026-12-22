#include "mist_msg.h"

#include "i18n.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "prompt_text.h"

#include <objbase.h>
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#include <string>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

const wchar_t* ToneClass(MistMsgTone tone) {
  switch (tone) {
    case MistMsgTone::Warn:
      return L"warn";
    case MistMsgTone::Danger:
      return L"danger";
    case MistMsgTone::Info:
    default:
      return L"";
  }
}

const wchar_t* ModeName(MistMsgKind kind) {
  switch (kind) {
    case MistMsgKind::Confirm:
      return L"confirm";
    case MistMsgKind::YesNoCancel:
      return L"ync";
    case MistMsgKind::Alert:
    default:
      return L"alert";
  }
}

MistMsgResult Win32Fallback(HWND owner, const wchar_t* title,
                            const wchar_t* message, MistMsgKind kind,
                            MistMsgTone tone, bool topmost,
                            const MistMsgLabels& labels = {}) {
  UINT type = MB_OK;
  switch (kind) {
    case MistMsgKind::Confirm:
      type = MB_YESNO;
      break;
    case MistMsgKind::YesNoCancel:
      type = MB_YESNOCANCEL;
      break;
    case MistMsgKind::Alert:
    default:
      type = MB_OK;
      break;
  }
  switch (tone) {
    case MistMsgTone::Danger:
      type |= MB_ICONERROR;
      break;
    case MistMsgTone::Warn:
      type |= MB_ICONWARNING;
      break;
    case MistMsgTone::Info:
    default:
      type |= MB_ICONINFORMATION;
      break;
  }
  // Danger 确认默认按钮必须是「否」（F2-7）：Win32 回退的 Yes/No
  // 丢了自定义动作名，Enter 误触默认 Yes 即执行危险动作。
  if (tone == MistMsgTone::Danger && kind != MistMsgKind::Alert) {
    type |= MB_DEFBUTTON2;
  }
  if (topmost) {
    type |= MB_TOPMOST | MB_SETFOREGROUND;
  }
  // 正文首行补动作名（F2-7）：回退按钮只有 是/否，自定义主按钮
  // 文案（删除/退出登录/导出…）不在正文里点明，用户无从知道
  // 「是」执行什么。无自定义文案的普通确认不加（动作即标题）。
  std::wstring body = message ? message : L"";
  if (kind != MistMsgKind::Alert) {
    const std::wstring action =
        labels.yes ? std::wstring(labels.yes)
                   : (tone == MistMsgTone::Danger ? Tr("delete")
                                                  : std::wstring());
    if (!action.empty() &&
        body.rfind(action, 0) != 0) {
      body = TrFmt("msg_fallback_action", action) + L"\n\n" + body;
    }
  }
  const int r = MessageBoxW(owner, body.c_str(),
                            title ? title : L"DeskNote", type);
  if (r == IDYES) {
    return MistMsgResult::Yes;
  }
  if (r == IDNO) {
    return MistMsgResult::No;
  }
  if (r == IDOK) {
    return MistMsgResult::Ok;
  }
  return MistMsgResult::Cancel;
}

}  // namespace

void MistWarmMessageEnv() {
  // Fire-and-forget: keep a process-wide env so the first Mist confirm card
  // does not pay a multi-second WebView2 cold start (Typora/VS Code feel).
  static bool started = false;
  if (started) {
    return;
  }
  started = true;
  static ComPtr<ICoreWebView2Environment> env_keep;
  const std::wstring udir = JoinPath(NativeDataDir(), L"webview2-mist-msg");
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  CreateDirectoryW(udir.c_str(), nullptr);
  CreateCoreWebView2EnvironmentWithOptions(
      nullptr, udir.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (SUCCEEDED(result) && env) {
              env_keep = env;
            }
            return S_OK;
          })
          .Get());
}

MistMsgResult MistMessage(HWND owner, const wchar_t* title,
                          const wchar_t* message, MistMsgKind kind,
                          MistMsgTone tone, bool topmost,
                          const MistMsgLabels& labels) {
  const std::wstring html = MistFindAssetHtml(L"dialogs\\confirm.html");
  if (html.empty()) {
    return Win32Fallback(owner, title, message, kind, tone, topmost, labels);
  }

  MistMsgResult result = MistMsgResult::Cancel;
  bool answered = false;
  bool mist_ui_ok = false;

  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.frameless = true;
  dlg.topmost = topmost;  // Default false keeps DeskTidy desktop band stable.
  dlg.user_data_subdir = L"webview2-mist-msg";
  dlg.html_path = html;
  dlg.build_state = [&]() {
    const bool danger = (tone == MistMsgTone::Danger);
    std::wstring json = L"{\"type\":\"state\",\"mode\":\"";
    json += ModeName(kind);
    json += L"\",\"tone\":\"";
    json += ToneClass(tone);
    json += L"\",\"title\":\"";
    json += MistJsonEscape(title ? title : Tr("msg_default_title"));
    json += L"\",\"message\":\"";
    json += MistJsonEscape(message ? message : L"");
    json += L"\",\"danger\":";
    json += danger ? L"true" : L"false";
    json += L",\"yes_label\":\"";
    // 自定义文案优先；默认 Alert/Confirm 主按钮 确定/OK，Danger
    // Confirm 为 删除/Delete（现有 Danger Confirm 均为删除类，
    // 非删除场景由调用方传 labels.yes 覆盖）。
    json += MistJsonEscape(
        labels.yes ? std::wstring(labels.yes)
                   : Tr(kind != MistMsgKind::Alert && danger ? "delete"
                                                             : "ok"));
    json += L"\",\"no_label\":\"";
    json += MistJsonEscape(labels.no ? std::wstring(labels.no) : Tr("no"));
    json += L"\",\"cancel_label\":\"";
    json += MistJsonEscape(labels.cancel ? std::wstring(labels.cancel)
                                         : Tr("cancel"));
    json += L"\",\"close_label\":\"";
    json += MistJsonEscape(Tr("dlg_close"));
    json += L"\",\"lang\":\"";
    json += MistJsonEscape(WidenUtf8(CurrentLang()));
    json += L"\"}";
    return json;
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      mist_ui_ok = true;
      MistWebDialogPushState(&dlg);
      return false;
    }
    mist_ui_ok = true;
    answered = true;
    if (id == L"ok") {
      result = MistMsgResult::Ok;
    } else if (id == L"yes") {
      result = MistMsgResult::Yes;
    } else if (id == L"no") {
      result = MistMsgResult::No;
    } else {
      result = MistMsgResult::Cancel;
    }
    return true;
  };

  const std::wstring default_title = Tr("msg_default_title");
  MistWebDialogRun(&dlg, title ? title : default_title.c_str(), 480, 280);
  // DestroyWeb clears web_available — do NOT re-check it after Run returns,
  // or every successful Mist click would also open the Win32 MessageBox.
  if (answered) {
    return result;
  }
  if (!mist_ui_ok) {
    return Win32Fallback(owner, title, message, kind, tone, topmost, labels);
  }
  return MistMsgResult::Cancel;
}

std::wstring MistPromptText(HWND owner, const wchar_t* title,
                            const wchar_t* label,
                            const std::wstring& initial) {
  const std::wstring html = MistFindAssetHtml(L"dialogs\\prompt.html");
  if (html.empty()) {
    return PromptTextWin32(owner, title, label, initial);
  }

  std::wstring result;
  bool accepted = false;
  bool answered = false;
  bool mist_ui_ok = false;

  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.frameless = true;
  dlg.topmost = false;
  dlg.user_data_subdir = L"webview2-mist-msg";
  dlg.html_path = html;
  dlg.build_state = [&]() {
    std::wstring json = L"{\"type\":\"state\",\"title\":\"";
    json += MistJsonEscape(title ? title : Tr("prompt_default_title"));
    json += L"\",\"label\":\"";
    json += MistJsonEscape(label ? label : L"");
    json += L"\",\"value\":\"";
    json += MistJsonEscape(initial);
    json += L"\",\"ok_label\":\"";
    json += MistJsonEscape(Tr("ok"));
    json += L"\",\"cancel_label\":\"";
    json += MistJsonEscape(Tr("cancel"));
    json += L"\",\"close_label\":\"";
    json += MistJsonEscape(Tr("dlg_close"));
    json += L"\",\"lang\":\"";
    json += MistJsonEscape(WidenUtf8(CurrentLang()));
    json += L"\"}";
    return json;
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      mist_ui_ok = true;
      MistWebDialogPushState(&dlg);
      return false;
    }
    mist_ui_ok = true;
    answered = true;
    if (id == L"ok") {
      result = MistJsonStringField(json, L"value");
      // Trim ends.
      while (!result.empty() &&
             (result.back() == L' ' || result.back() == L'\t')) {
        result.pop_back();
      }
      size_t i = 0;
      while (i < result.size() &&
             (result[i] == L' ' || result[i] == L'\t')) {
        ++i;
      }
      if (i) {
        result.erase(0, i);
      }
      if (result.empty()) {
        answered = false;
        // Empty OK / premature Enter during IME — restore caret so the user
        // can keep typing (otherwise only number-key candidate pick works).
        MistWebDialogFocus(&dlg);
        return false;  // Keep open — empty not allowed.
      }
      accepted = true;
      return true;
    }
    accepted = false;
    result.clear();
    return true;
  };

  const std::wstring default_title = Tr("prompt_default_title");
  MistWebDialogRun(&dlg, title ? title : default_title.c_str(), 480, 260);
  if (answered) {
    return accepted ? result : std::wstring{};
  }
  if (!mist_ui_ok) {
    return PromptTextWin32(owner, title, label, initial);
  }
  return {};
}
