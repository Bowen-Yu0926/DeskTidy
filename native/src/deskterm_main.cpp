#include "app_prefs.h"
#include "deskterm_launch.h"
#include "desknote_launch.h"  // SetProcessAppUserModelId
#include "i18n.h"
#include "ipc_guard.h"
#include "log.h"
#include "paths_util.h"
#include "save_failure_notice.h"
#include "ssh_terminal_window.h"
#include "ui_theme.h"

#include <Windows.h>
#include <ole2.h>
#include <shellapi.h>

#include <string>

// DeskTerm（SSH 终端）独立进程入口，仿 desknote_main：
// 单实例互斥量 + 隐藏 IPC 消息窗口（WM_COPYDATA 转发 --focus /
// --theme / 会话数查询 / 强制退出）。关终端窗即退出进程，释放全部
// 内存与 ssh 子进程，不后台常驻；主程序未拉起时零开销。

namespace {

SshTerminalWindow* g_window = nullptr;
HWND g_msg = nullptr;
// Authenticated actions queue to these messages instead of executing
// inside WM_COPYDATA (sender timeout + retry used to double-deliver;
// AUDIT4 P1-2). TRUE = authenticated, whitelisted and queued. The
// session-count query stays synchronous: its return value is the data.
constexpr UINT kMsgDeskTermActionQueued = WM_APP + 96;
constexpr UINT kMsgDeskTermQuitQueued = WM_APP + 97;
// Save-failure toast drain (AUDIT5 part1): ssh store/sync AtomicWrite
// failures recorded in this process used to have no drain. 2s tick on
// the message window; the queue throttles and re-reports.
constexpr UINT_PTR kTimerSaveFailureDrain = 1;
bool g_end_session_quit = false;

struct CmdParse {
  std::string theme_id;
  std::string ui_theme;
};

CmdParse ParseCmd() {
  CmdParse out;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return out;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i] ? argv[i] : L"";
    const std::wstring theme_prefix = L"--theme-id=";
    const std::wstring ui_prefix = L"--ui-theme=";
    if (a.rfind(theme_prefix, 0) == 0) {
      out.theme_id = NarrowUtf8(a.substr(theme_prefix.size()));
    } else if (a.rfind(ui_prefix, 0) == 0) {
      out.ui_theme = NarrowUtf8(a.substr(ui_prefix.size()));
    }
  }
  LocalFree(argv);
  return out;
}

void HandleAction(const std::wstring& action) {
  if (!g_window) return;
  if (action == L"--focus" || action.empty()) {
    g_window->Present();
    return;
  }
  if (action.rfind(L"--theme", 0) == 0) {
    // --theme\n<theme_id>\n<ui_theme>
    std::string theme_id;
    std::string ui_theme;
    size_t pos = action.find(L'\n');
    if (pos != std::wstring::npos) {
      const size_t next = action.find(L'\n', pos + 1);
      theme_id = NarrowUtf8(action.substr(
          pos + 1, next == std::wstring::npos ? std::wstring::npos
                                              : next - pos - 1));
      if (next != std::wstring::npos) {
        ui_theme = NarrowUtf8(action.substr(next + 1));
      }
    }
    g_window->SetTheme(theme_id, ui_theme);
    return;
  }
  g_window->Present();
}

LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wparam,
                            LPARAM lparam) {
  if (msg == WM_COPYDATA) {
    const auto* cds = reinterpret_cast<COPYDATASTRUCT*>(lparam);
    if (cds && cds->lpData) {
      std::wstring action;
      if (cds->dwData == kDeskTermCliMsg &&
          ipcguard::DecodeAuthenticatedAction(
              L"deskterm", cds->lpData, cds->cbData,
              secguard::IsAllowedDeskTermCliAction, &action)) {
        auto* queued = new std::wstring(std::move(action));
        if (PostMessageW(hwnd, kMsgDeskTermActionQueued, 0,
                         reinterpret_cast<LPARAM>(queued))) {
          return TRUE;
        }
        delete queued;
        return FALSE;
      }
      if (cds->dwData == kDeskTermQueryMsg &&
          ipcguard::DecodeAuthenticatedAction(
              L"deskterm", cds->lpData, cds->cbData,
              [](const std::wstring& a) { return a == L"--query-sessions"; },
              &action)) {
        // 返回值即活跃会话数（主程序关开关两段式确认用）。
        return g_window ? g_window->ActiveSessionCount() : 0;
      }
      if (cds->dwData == kDeskTermQuitMsg &&
          ipcguard::DecodeAuthenticatedAction(
              L"deskterm", cds->lpData, cds->cbData,
              [](const std::wstring& a) { return a == L"--quit-force"; },
              &action)) {
        // Queued: ForceQuit waits on sync teardown, which must not run
        // inside the sender's SendMessageTimeout.
        if (PostMessageW(hwnd, kMsgDeskTermQuitQueued, 0, 0)) {
          return TRUE;
        }
        return FALSE;
      }
      LogLineA("[ipc] rejected unauthenticated/invalid DeskTerm payload");
      // Query channel: -1 = no trustworthy answer (never fake "0 sessions",
      // which would skip the disconnect confirmation).
      if (cds->dwData == kDeskTermQueryMsg) return -1;
    }
    return FALSE;
  }
  if (msg == kMsgDeskTermActionQueued) {
    auto* action = reinterpret_cast<std::wstring*>(lparam);
    if (action) {
      HandleAction(*action);
      delete action;
    }
    return 0;
  }
  if (msg == kMsgDeskTermQuitQueued) {
    if (g_window) g_window->ForceQuit();
    return 0;
  }
  if (msg == WM_TIMER && wparam == kTimerSaveFailureDrain) {
    DrainSaveFailureNoticeToast();
    return 0;
  }
  if (msg == WM_QUERYENDSESSION) {
    return TRUE;
  }
  if (msg == WM_ENDSESSION) {
    // Logoff/shutdown: save window placement + stop sync via the same
    // force-quit path (once only; Destroy() after the loop is then a
    // no-op teardown). Sync teardown wait remains bounded by the
    // network timeouts inside StopSync.
    if (wparam != 0 && g_window && !g_end_session_quit) {
      g_end_session_quit = true;
      g_window->ForceQuit();
    }
    return 0;
  }
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool CreateMsgWindow(HINSTANCE instance) {
  if (!ipcguard::PublishToken(L"deskterm")) {
    LogLineA("[ipc] failed to publish DeskTerm IPC token; forwarding disabled");
  }
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = MsgWndProc;
  wc.hInstance = instance;
  wc.lpszClassName = kDeskTermMsgClass;
  RegisterClassExW(&wc);
  g_msg = CreateWindowExW(0, kDeskTermMsgClass, kDeskTermMsgTitle, WS_POPUP,
                          0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
  if (g_msg) {
    ChangeWindowMessageFilterEx(g_msg, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    SetTimer(g_msg, kTimerSaveFailureDrain, 2000, nullptr);
  }
  return g_msg != nullptr;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  LogInit();
  SetProcessAppUserModelId(kDeskTermAumid);
  using SetDpiCtxFn = BOOL(WINAPI*)(void*);
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (user32) {
    auto set_ctx = reinterpret_cast<SetDpiCtxFn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_ctx) {
      set_ctx(reinterpret_cast<void*>(static_cast<INT_PTR>(-4)));
    }
  }

  const CmdParse cmd = ParseCmd();
  LogLineA("[deskTerm] boot");

  bool lock_acquired = AcquireDeskTermInstanceLock();
  if (!lock_acquired) {
    // 已有实例：转发聚焦（含主题）后退出，不开第二个终端进程。
    bool forwarded = false;
    const ULONGLONG retry_start = GetTickCount64();
    for (;;) {
      const lifeguard::IpcOutcome outcome = ForwardToDeskTermEx(L"--focus");
      if (lifeguard::IpcDelivered(outcome)) {
        forwarded = true;
        break;
      }
      // Only provably-not-executed outcomes retry, within 3s total;
      // a timeout may already be queued and must not re-deliver.
      if (!lifeguard::IpcShouldRetry(outcome) ||
          !lifeguard::IpcRetryBudgetLeft(GetTickCount64() - retry_start)) {
        LogLine(L"[ipc] DeskTerm forward failed outcome=%d",
                static_cast<int>(outcome));
        break;
      }
      if (AcquireDeskTermInstanceLock()) {
        lock_acquired = true;
        break;
      }
      Sleep(50);
    }
    if (!lock_acquired) {
      LogShutdown();
      return forwarded ? 0 : 1;
    }
  }

  const HRESULT hr = OleInitialize(nullptr);
  if (FAILED(hr) && hr != S_FALSE && hr != OLE_E_WRONGCOMPOBJ) {
    ReleaseDeskTermInstanceLock();
    LogShutdown();
    return 1;
  }

  LoadLanguage();
  if (!CreateMsgWindow(instance)) {
    OleUninitialize();
    ReleaseDeskTermInstanceLock();
    LogShutdown();
    return 1;
  }

  SshTerminalWindow window;
  g_window = &window;
  window.SetOnClosed([] {
    if (g_msg) DestroyWindow(g_msg);
  });
  // 主题：拉起参数优先；缺省读共享 prefs 兜底（只读，不写回——
  // 主程序是 prefs 的唯一写者，避免双进程覆盖）。
  std::string theme_id = cmd.theme_id;
  std::string ui_theme = cmd.ui_theme;
  if (theme_id.empty() || ui_theme.empty()) {
    const AppPrefs prefs = LoadAppPrefs();
    if (theme_id.empty()) theme_id = prefs.theme_id;
    if (ui_theme.empty()) ui_theme = prefs.ui_theme;
  }
  SetCurrentUiTheme(NormalizeUiTheme(ui_theme));
  if (!window.Create(instance)) {
    g_window = nullptr;
    DestroyWindow(g_msg);
    OleUninitialize();
    ReleaseDeskTermInstanceLock();
    LogShutdown();
    return 1;
  }
  window.SetTheme(theme_id, ui_theme);
  window.Present();

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  g_window = nullptr;
  window.Destroy();
  if (g_msg) {
    DestroyWindow(g_msg);
    g_msg = nullptr;
  }
  OleUninitialize();
  ReleaseDeskTermInstanceLock();
  LogLineA("[deskTerm] exit");
  LogShutdown();
  return 0;
}
