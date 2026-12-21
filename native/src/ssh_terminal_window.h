#pragma once

#include <Windows.h>

#include <functional>
#include <memory>
#include <string>

// DeskTerm SSH 终端主窗口（仅 deskTerm.exe 进程）：WebView2 承载
// assets/ssh/terminal.html（xterm.js 多页签 + 主机管理），原生侧管
// ConPTY 会话与 ssh.exe/scp.exe 子进程。关窗 = 退出进程：活跃会话
// 先确认，确认后清理全部子进程树，不后台常驻。
// 主机与私钥同步状态（引擎状态机 Disabled/Locked/Synced/Pending/
// Syncing/Conflict/Failed 的 UI 映射，见 ssh_sync.h 与
// SYNC_PROTOCOL.md）：原生侧经 PushJson 推 sync_status（弹窗全量）
// 与 sync_state（徽标兼容），state 取值 none（未开启，徽标隐藏）/
// locked（待解锁）/ synced（已同步）/ pending（待同步）/
// syncing（同步中）/ conflict（冲突）/ failed（失败）。
// 解锁后未经云端核对不显示已同步，不谎报状态。
enum class SshSyncUiState {
  None, Locked, Synced, Pending, Syncing, Conflict, Failed
};

class SshTerminalWindow {
 public:
  SshTerminalWindow();
  ~SshTerminalWindow();

  bool Create(HINSTANCE instance);
  void Destroy();
  void Present();  // 显示并聚焦（单实例转发 --focus）
  HWND Hwnd() const { return hwnd_; }

  // 主题随 DeskTidy 六主题派生：theme_id 为 fence 预设 id，
  // ui_theme 为界面明暗（mica/obsidian）。启动参数或 --theme 转发。
  void SetTheme(const std::string& theme_id, const std::string& ui_theme);

  int ActiveSessionCount() const;
  // 主程序关开关路径：调用方已确认断开，直接清理并退出。
  void ForceQuit();
  // 窗口关闭后回调（deskTerm main 据此结束消息循环）。
  void SetOnClosed(std::function<void()> fn) { on_closed_ = std::move(fn); }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  HWND hwnd_ = nullptr;
  std::function<void()> on_closed_;

  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK HostProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  friend struct Impl;
};
