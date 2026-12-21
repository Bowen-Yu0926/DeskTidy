#include "cli_ipc.h"

#include "instance_lock.h"
#include "ipc_guard.h"

#include <Windows.h>
#include <string>

bool ForwardCliToRunningInstance(const std::wstring& action, DWORD* out_pid) {
  if (out_pid) {
    *out_pid = 0;
  }
  if (action.empty()) {
    return false;
  }
  HDESK orig_desk = nullptr;
  HDESK input_desk = nullptr;
  bool switched = false;
  HWND hwnd = FindWindowW(kNativeMsgWindowClass, L"DeskTidyNative");
  if (!hwnd) {
    // 仅申请最小桌面权限，并在转发完成后恢复原线程桌面
    input_desk = OpenInputDesktop(
        0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
    if (input_desk) {
      orig_desk = GetThreadDesktop(GetCurrentThreadId());
      if (SetThreadDesktop(input_desk)) {
        switched = true;
        hwnd = FindWindowW(kNativeMsgWindowClass, L"DeskTidyNative");
      }
    }
  }
  bool ok = false;
  const std::wstring wrapped = ipcguard::Wrap(L"main", action);
  if (hwnd && !wrapped.empty()) {
    if (out_pid) {
      DWORD pid = 0;
      GetWindowThreadProcessId(hwnd, &pid);
      *out_pid = pid;
    }
    COPYDATASTRUCT cds{};
    cds.dwData = kCliActionMsg;
    cds.cbData = static_cast<DWORD>((wrapped.size() + 1) * sizeof(wchar_t));
    cds.lpData = const_cast<wchar_t*>(wrapped.c_str());
    DWORD_PTR res = 0;
    ok = SendMessageTimeoutW(hwnd, WM_COPYDATA, 0,
                             reinterpret_cast<LPARAM>(&cds), SMTO_ABORTIFHUNG,
                             3000, &res) != 0;
  }
  if (switched && orig_desk) {
    SetThreadDesktop(orig_desk);
  }
  if (input_desk) {
    CloseDesktop(input_desk);
  }
  return ok;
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
