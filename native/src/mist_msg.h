#pragma once

#include <Windows.h>

#include <string>

// Mist-card message / prompt helpers (WebView2). Falls back to Win32 when
// WebView2 / HTML assets are unavailable.

enum class MistMsgKind {
  Alert,        // OK
  Confirm,      // Yes / No
  YesNoCancel,  // Yes / No / Cancel
};

enum class MistMsgTone {
  Info,
  Warn,
  Danger,
};

enum class MistMsgResult {
  Ok,
  Yes,
  No,
  Cancel,
};

// 自定义按钮文案（nullptr = 默认）：yes 为主按钮（Confirm 的确定/
// 删除、YesNoCancel 的是），no/cancel 同理。Danger 非删除场景传
// yes_label 覆盖默认「删除」（如退出登录、导出密钥二维码）。
struct MistMsgLabels {
  const wchar_t* yes = nullptr;
  const wchar_t* no = nullptr;
  const wchar_t* cancel = nullptr;
};

MistMsgResult MistMessage(HWND owner, const wchar_t* title,
                          const wchar_t* message, MistMsgKind kind,
                          MistMsgTone tone = MistMsgTone::Info,
                          bool topmost = false,
                          const MistMsgLabels& labels = {});

// Convenience wrappers.
inline void MistAlert(HWND owner, const wchar_t* title, const wchar_t* message,
                      MistMsgTone tone = MistMsgTone::Info,
                      bool topmost = false) {
  MistMessage(owner, title, message, MistMsgKind::Alert, tone, topmost);
}

inline bool MistConfirm(HWND owner, const wchar_t* title,
                        const wchar_t* message,
                        MistMsgTone tone = MistMsgTone::Warn,
                        bool topmost = false,
                        const MistMsgLabels& labels = {}) {
  return MistMessage(owner, title, message, MistMsgKind::Confirm, tone,
                     topmost, labels) == MistMsgResult::Yes;
}

// Prefetch WebView2 user-data for mist confirm cards (DeskNote boot).
void MistWarmMessageEnv();

// Mist prompt (prompt.html). Empty string on cancel / failure.
std::wstring MistPromptText(HWND owner, const wchar_t* title,
                            const wchar_t* label, const std::wstring& initial);
