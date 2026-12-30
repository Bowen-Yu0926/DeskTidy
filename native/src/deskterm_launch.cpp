#include "deskterm_launch.h"

#include "ipc_guard.h"
#include "paths_util.h"
#include "ssh_core.h"

#include <shellapi.h>

#include <string>
#include <vector>

namespace {

HANDLE g_deskterm_mutex = nullptr;
constexpr wchar_t kDeskTermMutex[] = L"Local\\DeskTidyDeskTermInstance";

// Dynamic-buffer exe dir (paths_util): a fixed MAX_PATH buffer silently
// truncated deep portable installs and sibling lookup then failed.
std::wstring ModuleDir() { return NativeExeDir(); }

// expect_bool: action channels answer TRUE/FALSE and only TRUE counts
// as delivered. The query channel answers a session count (0 is a real
// answer, -1 = rejected), so for it any processed message is a reply.
lifeguard::IpcOutcome SendToDeskTerm(UINT dw_data,
                                     const std::wstring& payload,
                                     DWORD_PTR* result, bool expect_bool) {
  using lifeguard::IpcOutcome;
  if (!lifeguard::IpcActionFits(payload.size())) {
    return IpcOutcome::Oversize;
  }
  std::wstring token;
  HWND hwnd = ipcguard::FindVerifiedReceiverWindow(
      kDeskTermMsgClass, kDeskTermMsgTitle, L"deskterm", L"deskTerm.exe",
      &token);
  if (!hwnd) {
    return IpcOutcome::NoReceiver;
  }
  std::wstring wrapped = secguard::WrapIpcPayload(token, payload);
  if (!token.empty()) {
    SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
    token.clear();
  }
  if (wrapped.empty()) {
    return IpcOutcome::NoReceiver;
  }
  COPYDATASTRUCT cds{};
  cds.dwData = dw_data;
  cds.cbData = static_cast<DWORD>((wrapped.size() + 1) * sizeof(wchar_t));
  cds.lpData = const_cast<wchar_t*>(wrapped.c_str());
  DWORD_PTR res = 0;
  // Receiver queues actions asynchronously; 2s bounds a wedged UI
  // thread. Success requires the receiver's TRUE verdict in `res`
  // (AUDIT4 P1-1: --quit-force used to report success when rejected).
  const LRESULT sent = SendMessageTimeoutW(
      hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
      SMTO_ABORTIFHUNG, 2000, &res);
  SecureZeroMemory(wrapped.data(), wrapped.size() * sizeof(wchar_t));
  if (result) *result = res;
  if (!expect_bool && sent != 0) {
    return IpcOutcome::Accepted;  // a count reply (may be -1 = rejected)
  }
  const DWORD err = sent != 0 ? ERROR_SUCCESS : GetLastError();
  return lifeguard::ClassifyIpcSend(sent != 0, res, err);
}

}  // namespace

std::wstring DeskTermExePath() {
  return JoinPath(ModuleDir(), L"deskTerm.exe");
}

bool DeskTermExeExists() {
  return GetFileAttributesW(LongPathForWin32(DeskTermExePath()).c_str()) !=
         INVALID_FILE_ATTRIBUTES;
}

bool AcquireDeskTermInstanceLock() {
  g_deskterm_mutex = CreateMutexW(nullptr, TRUE, kDeskTermMutex);
  if (!g_deskterm_mutex) {
    return false;
  }
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(g_deskterm_mutex);
    g_deskterm_mutex = nullptr;
    return false;
  }
  return true;
}

void ReleaseDeskTermInstanceLock() {
  if (g_deskterm_mutex) {
    ReleaseMutex(g_deskterm_mutex);
    CloseHandle(g_deskterm_mutex);
    g_deskterm_mutex = nullptr;
  }
}

bool IsDeskTermRunning() {
  HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kDeskTermMutex);
  if (!m) {
    return GetLastError() == ERROR_ACCESS_DENIED;
  }
  CloseHandle(m);
  return true;
}

lifeguard::IpcOutcome ForwardToDeskTermEx(const std::wstring& action) {
  if (action.empty()) {
    return lifeguard::IpcOutcome::Rejected;
  }
  return SendToDeskTerm(kDeskTermCliMsg, action, nullptr,
                        /*expect_bool=*/true);
}

bool ForwardToDeskTerm(const std::wstring& action) {
  return lifeguard::IpcDelivered(ForwardToDeskTermEx(action));
}

int QueryDeskTermSessionCount() {
  if (!IsDeskTermRunning()) {
    return 0;
  }
  DWORD_PTR result = 0;
  if (!lifeguard::IpcDelivered(SendToDeskTerm(
          kDeskTermQueryMsg, L"--query-sessions", &result,
          /*expect_bool=*/false))) {
    return -1;
  }
  return static_cast<int>(result);
}

lifeguard::IpcOutcome RequestDeskTermQuitEx() {
  if (!IsDeskTermRunning()) {
    return lifeguard::IpcOutcome::Accepted;  // already gone
  }
  return SendToDeskTerm(kDeskTermQuitMsg, L"--quit-force", nullptr,
                        /*expect_bool=*/true);
}

bool RequestDeskTermQuit() {
  return lifeguard::IpcDelivered(RequestDeskTermQuitEx());
}

bool LaunchOrFocusDeskTerm(const std::string& theme_id,
                           const std::string& ui_theme) {
  const std::wstring theme_action = L"--theme\n" + WidenUtf8(theme_id) +
                                    L"\n" + WidenUtf8(ui_theme);
  if (IsDeskTermRunning()) {
    lifeguard::IpcOutcome outcome = ForwardToDeskTermEx(L"--focus");
    if (outcome == lifeguard::IpcOutcome::Rejected) {
      Sleep(120);  // token-rotation window; rejected = not executed
      outcome = ForwardToDeskTermEx(L"--focus");
    }
    if (lifeguard::IpcDelivered(outcome)) {
      ForwardToDeskTerm(theme_action);
      return true;
    }
    if (outcome != lifeguard::IpcOutcome::NoReceiver) {
      // Live instance refused/timed out: a second exe would bounce off
      // the instance lock and re-forward; report failure instead.
      return false;
    }
    // NoReceiver: still starting or just exited — launch below.
  }

  const std::wstring exe = DeskTermExePath();
  if (GetFileAttributesW(LongPathForWin32(exe).c_str()) ==
      INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  // 参数只含主题 id（内部枚举值），仍走标准引号算法拼命令行。
  const std::vector<std::wstring> argv = {
      exe, L"--theme-id=" + WidenUtf8(theme_id),
      L"--ui-theme=" + WidenUtf8(ui_theme)};
  const std::wstring params =
      sshcore::JoinWin32CommandLine<wchar_t>(
          std::vector<std::wstring>(argv.begin() + 1, argv.end()));
  const std::wstring work_dir = ModuleDir();
  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpVerb = L"open";
  sei.lpFile = exe.c_str();
  sei.lpParameters = params.c_str();
  sei.lpDirectory = work_dir.c_str();
  sei.nShow = SW_SHOWNORMAL;
  if (!ShellExecuteExW(&sei)) {
    return false;
  }
  if (sei.hProcess) {
    // Wait briefly for the IPC window so a follow-up focus is reliable
    // (same pattern as LaunchOrFocusDeskNote; user-action path only).
    for (int i = 0; i < 50; ++i) {
      if (FindWindowW(kDeskTermMsgClass, kDeskTermMsgTitle)) {
        break;
      }
      if (WaitForSingleObject(sei.hProcess, 40) == WAIT_OBJECT_0) {
        break;
      }
    }
    CloseHandle(sei.hProcess);
  }
  return true;
}
