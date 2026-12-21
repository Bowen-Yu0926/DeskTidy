#pragma once

#include <Windows.h>

#include <functional>
#include <string>
#include <vector>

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

  // 同步打开模态「添加验证器」对话框（优先 Mist WebView2，缺 Runtime 时降级 Win32）。
  // 返回 true 时 entries 已填充，可能包含多个条目
  //（Google Authenticator 迁移二维码一次可导出全部账号）。
  static bool Show(HWND owner, HINSTANCE instance,
                   std::vector<totp::OtpauthEntry>* entries);

  // 兼容旧调用：只取第一条。
  static bool Show(HWND owner, HINSTANCE instance, totp::OtpauthEntry* entry);

  // 同步打开模态「验证器云同步账号」对话框（登录 / 注册 / 解锁一体化，Mist 现代样式）。
  // unlock_mode=true 且当前已登录时默认进入解锁页（展示当前账号并支持切换账号）；
  // 返回 true 表示登录/注册/解锁成功且主密钥已就绪。
  // local_only 非空时：用户明确点「仅使用本机模式」置 true 并返回
  // false，与取消/关闭（local_only=false）区分，调用方据此决定是
  // 继续本地流程还是中止。解锁页内「退出登录」（统一确认后登出并
  // 关窗）同样返回 false 且不置 local_only；调用方无论返回真假都应
  // 按最新会话刷新账号三态展示。
  static bool ShowAccountDialog(HWND owner, HINSTANCE instance,
                                bool unlock_mode,
                                bool* local_only = nullptr);

  // 底层 Win32 降级密码框（仅在缺少 WebView2 Runtime 时作为兜底）。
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
