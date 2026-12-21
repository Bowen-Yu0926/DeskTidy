#include "app.h"
#include "cli_ipc.h"
#include "desknote_launch.h"
#include "hotkey_helper.h"
#include "instance_lock.h"
#include "log.h"
#include "native_cleanup.h"
#include "paths_util.h"
#include "update_check.h"

#include <Windows.h>
#include <ole2.h>

#include <cwctype>
#include <string>

namespace {

// Resolve the running instance's PID from its message window (before it is
// destroyed during shutdown).
DWORD FindInstancePid() {
  HWND hwnd = FindWindowW(kNativeMsgWindowClass, L"DeskTidyNative");
  if (!hwnd) {
    return 0;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  return pid;
}

// Wait for the running instance process to actually exit (B1 --quit-silent),
// bounded by timeout_ms. On success *exit_code carries the real exit code.
bool WaitForInstanceExit(DWORD pid, DWORD timeout_ms, DWORD* exit_code) {
  if (exit_code) {
    *exit_code = 0;
  }
  if (pid) {
    HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, pid);
    if (proc) {
      const DWORD r = WaitForSingleObject(proc, timeout_ms);
      DWORD code = 0;
      if (r == WAIT_OBJECT_0) {
        GetExitCodeProcess(proc, &code);
        if (exit_code) {
          *exit_code = code;
        }
      }
      CloseHandle(proc);
      return r == WAIT_OBJECT_0;
    }
    if (GetLastError() != ERROR_ACCESS_DENIED) {
      return !IsNativeInstanceRunning();
    }
  }
  // 跨桌面或目标提权时回退轮询单实例互斥量，避免误报已退出
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (IsNativeInstanceRunning()) {
    if (GetTickCount64() >= deadline) {
      return false;
    }
    Sleep(50);
  }
  return true;
}

std::vector<std::wstring> CurrentArgv() {
  std::vector<std::wstring> out;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) {
    return out;
  }
  for (int i = 1; i < argc; ++i) {
    if (argv[i]) {
      out.emplace_back(argv[i]);
    }
  }
  LocalFree(argv);
  return out;
}

bool HasCliFlag(const std::vector<std::wstring>& args, const wchar_t* flag) {
  for (const auto& a : args) {
    if (_wcsicmp(a.c_str(), flag) == 0) {
      return true;
    }
  }
  return false;
}

std::wstring FindCliActionFromArgs(const std::vector<std::wstring>& args,
                                   std::wstring* notes_path_out) {
  if (notes_path_out) {
    notes_path_out->clear();
  }
  const wchar_t* keys[] = {
      L"--settings",        L"--options",        L"--refresh-fences", L"--refresh",
      L"--organize",        L"--notes",          L"--notepad",
      L"--desknote",        L"--desk-note",      L"--search",
      L"--shot",            L"--peek",
      L"--new-fence",       L"--show-window",
      L"--quit-silent",     L"--quit",           L"--status"};
  for (size_t i = 0; i < args.size(); ++i) {
    const std::wstring& tok = args[i];
    for (const wchar_t* k : keys) {
      if (_wcsicmp(tok.c_str(), k) == 0) {
        if (wcscmp(k, L"--notes") == 0 || wcscmp(k, L"--notepad") == 0 ||
            wcscmp(k, L"--desknote") == 0 || wcscmp(k, L"--desk-note") == 0) {
          if (notes_path_out && i + 1 < args.size() &&
              args[i + 1].rfind(L"--", 0) != 0) {
            *notes_path_out = args[i + 1];
          }
          return L"--notes";
        }
        if (wcscmp(k, L"--options") == 0) {
          return L"--settings";
        }
        return k;
      }
    }
  }
  return {};
}

// Build "--notes" or "--notes <path>" from the raw command line. The path is
// everything after "--notes" up to the next "--flag" (trimmed of quotes/space).
std::wstring NotesActionFromCmd(const std::wstring& cmd) {
  const size_t pos = cmd.find(L"--notes");
  if (pos == std::wstring::npos) {
    return {};
  }
  size_t start = pos + 7;
  // Only treat "--" as the next flag when it starts a whitespace-delimited
  // token. A path like C:\work--docs\a.md must not be truncated.
  size_t end = cmd.size();
  for (size_t i = start; i + 1 < cmd.size(); ++i) {
    if (cmd[i] == L'-' && cmd[i + 1] == L'-' &&
        (i == 0 || cmd[i - 1] == L' ')) {
      end = i;
      break;
    }
  }
  std::wstring rest = cmd.substr(start, end - start);
  while (!rest.empty() &&
         (rest.front() == L' ' || rest.front() == L'"' || rest.front() == L'\'')) {
    rest.erase(rest.begin());
  }
  while (!rest.empty() &&
         (rest.back() == L' ' || rest.back() == L'"' || rest.back() == L'\'')) {
    rest.pop_back();
  }
  if (rest.empty()) {
    return L"--notes";
  }
  return L"--notes " + rest;
}

// Parse "--x N"/"--y N" (with optional '=' and sign) from the command line.
bool CoordFromCmd(const std::wstring& cmd, const wchar_t* flag, int* out) {
  const std::wstring f = flag;
  size_t p = cmd.find(f);
  if (p == std::wstring::npos) {
    return false;
  }
  p += f.size();
  while (p < cmd.size() && (cmd[p] == L' ' || cmd[p] == L'=')) {
    ++p;
  }
  int v = 0;
  int sign = 1;
  if (p < cmd.size() && cmd[p] == L'-') {
    sign = -1;
    ++p;
  }
  if (p >= cmd.size() || !iswdigit(cmd[p])) {
    return false;
  }
  while (p < cmd.size() && iswdigit(cmd[p])) {
    v = v * 10 + (cmd[p] - L'0');
    ++p;
  }
  *out = sign * v;
  return true;
}

// Encode optional x/y coordinates onto "--new-fence" as ":x:y" so the running
// instance can place the fence at the shell-verb click point (supports negative
// coordinates on secondary monitors).
std::wstring WithFenceCoords(const std::wstring& action,
                             const std::wstring& cmd) {
  int x = 0;
  int y = 0;
  if (CoordFromCmd(cmd, L"--x", &x) && CoordFromCmd(cmd, L"--y", &y)) {
    return action + L":" + std::to_wstring(x) + L":" + std::to_wstring(y);
  }
  return action;
}

// Print running state + version to the parent console or a redirected pipe/file.
// WriteConsoleW for a real console (UTF-16); UTF-8 bytes otherwise so `> file`
// and PowerShell pipelines capture readable text.
void PrintStatus() {
  const bool running = IsNativeInstanceRunning();
  const std::wstring ver = NativeDisplayVersion();
  const std::wstring line = L"DeskTidy " + ver + L" " +
                            (running ? L"running" : L"stopped") + L"\r\n";
  // 优先复用已重定向的标准输出（管道/文件），避免无控制台父进程时 AllocConsole
  // 弹出黑窗并覆盖重定向句柄导致输出丢失。
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD ft = (out && out != INVALID_HANDLE_VALUE) ? GetFileType(out)
                                                  : FILE_TYPE_UNKNOWN;
  bool attached = false;
  if (ft != FILE_TYPE_DISK && ft != FILE_TYPE_PIPE && ft != FILE_TYPE_CHAR) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
      attached = true;
      out = GetStdHandle(STD_OUTPUT_HANDLE);
      ft = (out && out != INVALID_HANDLE_VALUE) ? GetFileType(out)
                                                : FILE_TYPE_UNKNOWN;
    }
  }
  if (out && out != INVALID_HANDLE_VALUE && ft != FILE_TYPE_UNKNOWN) {
    DWORD written = 0;
    if (ft == FILE_TYPE_CHAR) {
      WriteConsoleW(out, line.c_str(), static_cast<DWORD>(line.size()),
                    &written, nullptr);
    } else {
      const int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(),
                                        static_cast<int>(line.size()), nullptr,
                                        0, nullptr, nullptr);
      if (n > 0) {
        std::string utf8(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(),
                            static_cast<int>(line.size()), utf8.data(), n,
                            nullptr, nullptr);
        WriteFile(out, utf8.data(), static_cast<DWORD>(utf8.size()), &written,
                  nullptr);
      }
    }
  }
  if (attached) {
    FreeConsole();
  }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmd_line, int) {
  LogInit();
  LogInstallCrashHandler();
  SetProcessAppUserModelId(kDeskTidyAumid);

  const std::wstring full_cmd = cmd_line ? cmd_line : L"";
  LogLine(L"[boot] DeskTidy Native %s (exe=%s) cmdline=%s",
          NativeDisplayVersion().c_str(), NativeExeDir().c_str(),
          full_cmd.c_str());

  const std::vector<std::wstring> cli_args = CurrentArgv();

  // Installer-driven headless cleanup: 按独立参数 token 精确匹配，防止文件路径劫持
  if (HasCliFlag(cli_args, L"--uninstall-cleanup")) {
    LogLineA("[uninstall] handling --uninstall-cleanup");
    const int rc =
        RunUninstallCleanup(HasCliFlag(cli_args, L"--wipe-all-data"));
    LogLine(L"[uninstall] cleanup finished rc=%d", rc);
    LogLine(L"[boot] exit (uninstall-cleanup)");
    LogShutdown();
    return rc;
  }

  // P1-28: elevated hotkey sidecar — separate process, no instance lock / UI.
  if (HasCliFlag(cli_args, L"--hotkey-helper")) {
    LogLineA("[boot] --hotkey-helper");
    const int rc = RunHotkeyHelperFromCmd(full_cmd);
    LogLine(L"[boot] hotkey-helper exit rc=%d", rc);
    LogShutdown();
    return rc;
  }

  // Per-monitor DPI so fence icons are not bitmap-upscaled by the system.
  using SetDpiCtxFn = BOOL(WINAPI*)(void*);
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (user32) {
    auto set_ctx = reinterpret_cast<SetDpiCtxFn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_ctx) {
      // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (DPI_AWARENESS_CONTEXT)-4
      set_ctx(reinterpret_cast<void*>(static_cast<INT_PTR>(-4)));
    } else {
      using SetDpiAwareFn = BOOL(WINAPI*)();
      auto set_aware = reinterpret_cast<SetDpiAwareFn>(
          GetProcAddress(user32, "SetProcessDPIAware"));
      if (set_aware) {
        set_aware();
      }
    }
  }

  std::wstring notes_arg_path;
  const std::wstring action = FindCliActionFromArgs(cli_args, &notes_arg_path);

  // T6: --status reports run state + version without starting or locking.
  if (action == L"--status") {
    PrintStatus();
    LogShutdown();
    return 0;
  }

  // For "--notes <path>", forward/handle the full action so the running
  // instance opens the file (N11) instead of just toggling the notes window.
  std::wstring effective_action = action;
  if (action == L"--notes") {
    if (!notes_arg_path.empty()) {
      effective_action = L"--notes " + notes_arg_path;
    } else {
      const std::wstring notes_action = NotesActionFromCmd(full_cmd);
      if (!notes_action.empty()) {
        effective_action = notes_action;
      }
    }
  }
  // T6: attach optional x/y coordinates onto --new-fence (shell-verb parity).
  if (effective_action == L"--new-fence") {
    effective_action = WithFenceCoords(effective_action, full_cmd);
  }

  if (!AcquireNativeInstanceLock()) {
    const bool implicit_focus = effective_action.empty();
    if (implicit_focus) {
      // T6: second launch focuses the existing instance instead of a dead
      // "already running" dialog.
      effective_action = L"--focus";
    }
    DWORD instance_pid = FindInstancePid();
    DWORD fwd_pid = 0;
    const lifeguard::IpcOutcome fwd_outcome =
        ForwardCliToRunningInstanceEx(effective_action, &fwd_pid);
    if (lifeguard::IpcDelivered(fwd_outcome)) {
      if (fwd_pid != 0) {
        instance_pid = fwd_pid;
      }
      LogLine(L"[boot] forwarded CLI action to running instance: %s",
              effective_action.c_str());
      // B1: --quit-silent / --quit wait for the main process to actually exit
      // (max 10s) and forward its exit code so callers observe a real result.
      if (effective_action == L"--quit-silent" ||
          effective_action == L"--quit") {
        DWORD code = 0;
        const bool exited = WaitForInstanceExit(instance_pid, 10000, &code);
        LogLine(L"[boot] quit: instance %s code=%lu",
                exited ? L"exited" : L"timeout",
                static_cast<unsigned long>(code));
        LogShutdown();
        return exited ? static_cast<int>(code) : 1;
      }
      LogShutdown();
      return 0;
    }
    if (effective_action == L"--quit-silent" ||
        effective_action == L"--quit") {
      const bool still_running = IsNativeInstanceRunning();
      LogLine(L"[boot] quit forward failed (still_running=%d)",
              still_running ? 1 : 0);
      LogShutdown();
      return still_running ? 1 : 0;
    }
    // Rejected / oversize / timeout: the action did NOT provably run.
    // An explicit CLI action reports failure (exit 1) instead of the
    // old silent success; a bare second launch keeps the info dialog.
    LogLine(L"[boot] CLI forward failed outcome=%d action=%s",
            static_cast<int>(fwd_outcome), effective_action.c_str());
    if (implicit_focus || effective_action == L"--focus") {
      MessageBoxW(nullptr, L"DeskTidy Native 已在运行。", L"DeskTidy Native",
                  MB_OK | MB_ICONINFORMATION);
      LogShutdown();
      return implicit_focus ? 0 : 1;
    }
    LogShutdown();
    return 1;
  }

  // No instance was running when --quit / --quit-silent was requested: exit
  // cleanly without booting the full desktop overlay just to tear it down.
  if (effective_action == L"--quit-silent" || effective_action == L"--quit") {
    ReleaseNativeInstanceLock();
    LogLineA("[boot] quit requested while no instance is running, exiting");
    LogShutdown();
    return 0;
  }

  // Retired todos/minutes data cleanup (idempotent, log-only).
  CleanRetiredFeatureData();

  const HRESULT hr = OleInitialize(nullptr);
  if (FAILED(hr) && hr != S_FALSE && hr != OLE_E_WRONGCOMPOBJ) {
    ReleaseNativeInstanceLock();
    LogLineA("[boot] OleInitialize failed");
    LogShutdown();
    return 1;
  }

  App app;
  if (!app.Init(instance)) {
    MessageBoxW(nullptr, L"Failed to initialize DeskTidy Native.",
                L"DeskTidy Native", MB_ICONERROR);
    OleUninitialize();
    ReleaseNativeInstanceLock();
    LogLineA("[boot] App::Init failed");
    LogShutdown();
    return 1;
  }

  if (!effective_action.empty()) {
    app.HandleCliAction(effective_action);
  }

  const int code = app.Run();
  app.Shutdown();
  LogLine(L"[boot] exit code=%d", code);
  OleUninitialize();
  ReleaseNativeInstanceLock();
  LogShutdown();
  return code;
}
