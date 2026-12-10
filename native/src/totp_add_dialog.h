#pragma once

#include <Windows.h>

#include <functional>
#include <string>

#include "totp.h"

// 「添加验证器」对话框。
//
// 支持三种录入方式，任意一种填好后点确定即可：
//   1. 粘贴 otpauth:// 链接（GitHub/Cloudflare 绑定页可直接复制）
//   2. 粘贴 Google Authenticator 迁移二维码解出的 otpauth 链接
//   3. 手动输入：名称 + 服务方 + Base32 密钥
//
// 对话框是模态的，返回 true 表示用户确认且内容有效。
class TotpAddDialog {
 public:
  using DoneFn = std::function<void(bool ok, const totp::OtpauthEntry& entry)>;

  // 同步打开模态对话框。返回 true 时 entry 已填充。
  static bool Show(HWND owner, HINSTANCE instance, totp::OtpauthEntry* entry);

  // 「输入账号密码解锁验证器」对话框。
  // 返回 true 时 *password 已填充（调用方用完应立即清零）。
  static bool AskPassword(HWND owner, HINSTANCE instance,
                          std::wstring* password);

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void BuildControls();
  void DestroyControls();
  void Layout();
  bool Commit();

  HWND hwnd_ = nullptr;
  HWND owner_ = nullptr;
  HWND edit_uri_ = nullptr;
  HWND edit_title_ = nullptr;
  HWND edit_issuer_ = nullptr;
  HWND edit_secret_ = nullptr;
  HWND label_hint_ = nullptr;
  HWND btn_ok_ = nullptr;
  HWND btn_cancel_ = nullptr;

  bool done_ = false;
  bool ok_ = false;
  totp::OtpauthEntry result_;
  HFONT font_ = nullptr;
  HFONT font_bold_ = nullptr;
  int dpi_ = 96;
};
