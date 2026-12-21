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

std::wstring ModuleDir() {
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring p = exe;
  const size_t slash = p.find_last_of(L'\\');
  if (slash != std::wstring::npos) {
    p.resize(slash);
  }
  return p;
}

bool SendToDeskTerm(UINT dw_data, const std::wstring& payload,
                    DWORD_PTR* result) {
  HWND hwnd = FindWindowW(kDeskTermMsgClass, kDeskTermMsgTitle);
  if (!hwnd) {
    return false;
  }
  const std::wstring wrapped = ipcguard::Wrap(L"deskterm", payload);
  if (wrapped.empty()) {
    return false;
  }
  COPYDATASTRUCT cds{};
  cds.dwData = dw_data;
  cds.cbData = static_cast<DWORD>((wrapped.size() + 1) * sizeof(wchar_t));
  cds.lpData = const_cast<wchar_t*>(wrapped.c_str());
  DWORD_PTR res = 0;
  const LRESULT ok = SendMessageTimeoutW(
      hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
      SMTO_ABORTIFHUNG, 4000, &res);
  if (result) *result = res;
  return ok != 0;
}

}  // namespace

std::wstring DeskTermExePath() {
  return JoinPath(ModuleDir(), L"deskTerm.exe");
}

bool DeskTermExeExists() {
  return GetFileAttributesW(DeskTermExePath().c_str()) !=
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

bool ForwardToDeskTerm(const std::wstring& action) {
  if (action.empty()) {
    return false;
  }
  return SendToDeskTerm(kDeskTermCliMsg, action, nullptr);
}

int QueryDeskTermSessionCount() {
  if (!IsDeskTermRunning()) {
    return 0;
  }
  DWORD_PTR result = 0;
  if (!SendToDeskTerm(kDeskTermQueryMsg, L"--query-sessions", &result)) {
    return -1;
  }
  return static_cast<int>(result);
}

bool RequestDeskTermQuit() {
  if (!IsDeskTermRunning()) {
    return true;
  }
  return SendToDeskTerm(kDeskTermQuitMsg, L"--quit-force", nullptr);
}

bool LaunchOrFocusDeskTerm(const std::string& theme_id,
                           const std::string& ui_theme) {
  const std::wstring theme_action = L"--theme\n" + WidenUtf8(theme_id) +
                                    L"\n" + WidenUtf8(ui_theme);
  if (IsDeskTermRunning() && ForwardToDeskTerm(L"--focus")) {
    ForwardToDeskTerm(theme_action);
    return true;
  }

  const std::wstring exe = DeskTermExePath();
  if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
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
