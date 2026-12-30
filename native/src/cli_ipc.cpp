#include "cli_ipc.h"

#include "instance_lock.h"
#include "ipc_guard.h"

#include <Windows.h>
#include <string>

lifeguard::IpcOutcome ForwardCliToRunningInstanceEx(
    const std::wstring& action, DWORD* out_pid) {
  using lifeguard::IpcOutcome;
  if (out_pid) {
    *out_pid = 0;
  }
  if (action.empty()) {
    return IpcOutcome::Rejected;
  }
  if (!lifeguard::IpcActionFits(action.size())) {
    return IpcOutcome::Oversize;  // receiver would reject it; don't send
  }
  HDESK orig_desk = nullptr;
  HDESK input_desk = nullptr;
  bool switched = false;
  std::wstring token;
  DWORD win_pid = 0;
  HWND hwnd = ipcguard::FindVerifiedReceiverWindow(
      kNativeMsgWindowClass, L"DeskTidyNative", L"main",
      L"desktidy_native.exe", &token, &win_pid);
  if (!hwnd) {
    // 仅申请最小桌面权限，并在转发完成后恢复原线程桌面
    input_desk = OpenInputDesktop(
        0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
    if (input_desk) {
      orig_desk = GetThreadDesktop(GetCurrentThreadId());
      if (SetThreadDesktop(input_desk)) {
        switched = true;
        hwnd = ipcguard::FindVerifiedReceiverWindow(
            kNativeMsgWindowClass, L"DeskTidyNative", L"main",
            L"desktidy_native.exe", &token, &win_pid);
      }
    }
  }
  IpcOutcome outcome = IpcOutcome::NoReceiver;
  std::wstring wrapped =
      hwnd ? secguard::WrapIpcPayload(token, action) : std::wstring();
  if (!token.empty()) {
    SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
    token.clear();
  }
  if (hwnd && !wrapped.empty()) {
    if (out_pid) {
      *out_pid = win_pid;
    }
    COPYDATASTRUCT cds{};
    cds.dwData = kCliActionMsg;
    cds.cbData = static_cast<DWORD>((wrapped.size() + 1) * sizeof(wchar_t));
    cds.lpData = const_cast<wchar_t*>(wrapped.c_str());
    DWORD_PTR res = 0;
    // The receiver only authenticates + queues now, so this returns
    // quickly; 3s bounds a wedged UI thread. Non-zero alone is NOT
    // success — the receiver's TRUE/FALSE verdict is in `res`.
    const LRESULT sent = SendMessageTimeoutW(
        hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG, 3000, &res);
    const DWORD err = sent != 0 ? ERROR_SUCCESS : GetLastError();
    outcome = lifeguard::ClassifyIpcSend(sent != 0, res, err);
  }
  if (!wrapped.empty()) {
    SecureZeroMemory(wrapped.data(), wrapped.size() * sizeof(wchar_t));
  }
  if (switched && orig_desk) {
    SetThreadDesktop(orig_desk);
  }
  if (input_desk) {
    CloseDesktop(input_desk);
  }
  return outcome;
}

bool ForwardCliToRunningInstance(const std::wstring& action, DWORD* out_pid) {
  return lifeguard::IpcDelivered(
      ForwardCliToRunningInstanceEx(action, out_pid));
}

bool IsNativeInstanceRunning() {
  HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kNativeInstanceMutexName);
  if (!m) {
    // 若主进程以管理员权限运行，普通权限进程访问高完整性互斥量会返回
    // ERROR_ACCESS_DENIED，说明互斥量真实存在（主进程正在运行）。
    return GetLastError() == ERROR_ACCESS_DENIED;
  }
  CloseHandle(m);
  return true;
}
