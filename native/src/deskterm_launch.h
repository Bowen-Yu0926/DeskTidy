#pragma once

#include <Windows.h>

#include <string>

#include "lifecycle_guard.h"

// deskTerm.exe（SSH 终端）独立进程的拉起/聚焦/单实例口径，仿
// DeskNote（desknote_launch）。主程序只链接本文件：设置开关 + 气泡/
// 灵动岛入口 + 拉起聚焦；xterm.js / ConPTY / ssh.exe / 主机存储全在
// deskTerm 进程内，终端未启动时主程序零线程、零 WebView、零轮询。
//
// IPC（WM_COPYDATA 到单实例消息窗口，dwData 区分）：
//   kDeskTermCliMsg    文本动作："--focus" / "--theme\n<theme_id>\n<ui_theme>"
//                      / "--quit"（有关闭确认时 deskTerm 自行弹确认，
//                      仅供 deskTerm 内部/快捷方式路径；主程序关开关走
//                      下面的 query+force 两段式，避免在 SendMessage
//                      里嵌模态框）
//   kDeskTermQueryMsg  查询活跃会话数，返回值 = 会话数（-1 = 无响应）
//   kDeskTermQuitMsg   强制退出（调用方已确认断开）；deskTerm 清理全部
//                      ssh 子进程后退出，不再弹确认。

constexpr wchar_t kDeskTermMsgClass[] = L"DeskTermNativeMsg";
constexpr wchar_t kDeskTermMsgTitle[] = L"DeskTermNative";
constexpr UINT kDeskTermCliMsg = WM_APP + 92;
constexpr UINT kDeskTermQueryMsg = WM_APP + 93;
constexpr UINT kDeskTermQuitMsg = WM_APP + 94;

constexpr wchar_t kDeskTermAumid[] = L"DeskTidy.DeskTerm";

// Sibling deskTerm.exe next to the calling module.
std::wstring DeskTermExePath();
bool DeskTermExeExists();

// Single-instance mutex for deskTerm.exe (deskTerm 进程内调用).
bool AcquireDeskTermInstanceLock();
void ReleaseDeskTermInstanceLock();
// 主程序侧探测：仅打开命名互斥量，不启动任何东西。只在用户动作
// （点入口/关开关/切主题）时调用，绝不轮询。
bool IsDeskTermRunning();

// Forward a text action to a running deskTerm. The Ex form reports the
// receiver's real verdict (accepted/rejected/oversize/timeout), the bool
// form is Accepted-only.
lifeguard::IpcOutcome ForwardToDeskTermEx(const std::wstring& action);
bool ForwardToDeskTerm(const std::wstring& action);
// 活跃会话数；deskTerm 未运行返回 0，无响应返回 -1。
int QueryDeskTermSessionCount();
// 已确认断开后强制退出 deskTerm（清理 ssh 子进程树后进程退出）。
// 未运行时视为已退出（Accepted）；被拒/超时如实返回，调用方不得
// 据此假定终端已停。
lifeguard::IpcOutcome RequestDeskTermQuitEx();
bool RequestDeskTermQuit();

// Launch deskTerm.exe if needed, else focus its window. theme_id /
// ui_theme 随拉起参数与 --theme 转发传递（deskTerm 启动时也会读共享
// prefs 兜底）。失败返回 false，提示文案由调用方出（本文件不依赖
// mist 对话框，保持主程序侧零 WebView 依赖）。
bool LaunchOrFocusDeskTerm(const std::string& theme_id,
                           const std::string& ui_theme);
