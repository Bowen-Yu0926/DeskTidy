#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <Windows.h>

#include "hotkey_store.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Main-app side of P1-28: localhost listener + ShellExecuteW("runas") helper.
// On each relayed action, posts ``notify_msg`` to ``notify_hwnd`` with
// LPARAM = new std::string* (action id); caller must delete it.
class HotkeyRelay {
 public:
  HotkeyRelay() = default;
  ~HotkeyRelay();

  HotkeyRelay(const HotkeyRelay&) = delete;
  HotkeyRelay& operator=(const HotkeyRelay&) = delete;

  // Bind listener + write mapping. Elevated helper is opt-in (UAC) via
  // ``launch_elevated`` — never prompt on every cold start by default.
  // Returns true when the localhost relay is up (helper may be skipped).
  bool Start(HWND notify_hwnd, UINT notify_msg,
             const std::vector<HotkeyDef>& keys, bool launch_elevated = false);
  // Rewrite mapping JSON; helper reloads on mtime change when already running.
  void UpdateMapping(const std::vector<HotkeyDef>& keys);
  // Explicit UAC launch (settings / user request). False if cancelled.
  // Latched: at most one prompt per Start() session, so a cancelled UAC
  // is not re-prompted by routine syncs (e.g. every hotkey save).
  bool EnsureElevatedHelper();
  // Clear the cancel latch for an explicit user re-enable.
  void ResetHelperLaunchLatch();
  void Stop();
  bool Running() const;
  bool HelperLaunched() const { return helper_launched_; }

 private:
  struct RelayState {
    std::atomic<bool> stop{false};
    std::mutex mu;
    SOCKET sock = INVALID_SOCKET;
    HWND notify_hwnd = nullptr;
    UINT notify_msg = 0;
    std::string token;
  };
  bool WriteMapping(const std::vector<HotkeyDef>& keys);
  bool LaunchHelper();
  static void ServeLoop(const std::shared_ptr<RelayState>& state);
  static DWORD WINAPI ThreadProc(LPVOID param);

  std::shared_ptr<RelayState> state_;
  HANDLE thread_ = nullptr;
  int port_ = 0;
  std::string auth_token_;
  std::wstring mapping_path_;
  bool helper_launched_ = false;
  bool helper_launch_attempted_ = false;
  HANDLE helper_process_ = nullptr;
};

// Fences-class Win+D: minimize monitor-covering APPWINDOW (game/fullscreen)
// so show-desktop can reveal the desktop band instead of only lifting fences.
bool MinimizeFullscreenCover();
