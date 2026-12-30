#include "desknote_launch.h"
#include "elevated_save.h"
#include "file_assoc.h"
#include "ipc_guard.h"
#include "i18n.h"
#include "log.h"
#include "mist_msg.h"
#include "notes_webview.h"
#include "notes_window.h"
#include "paths_util.h"
#include "save_failure_notice.h"
#include "toast.h"
#include "ui_theme.h"
#include "vault_http.h"

#include <Windows.h>
#include <ole2.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace {

NotesWindow* g_notes = nullptr;
HWND g_msg = nullptr;
// Authenticated actions are queued to this message (LPARAM =
// std::wstring*) instead of executing inside WM_COPYDATA: a slow
// OpenPaths used to block the sender for seconds, its timeout retry
// then delivered the same --open again (AUDIT4 P1-2). TRUE now means
// "authenticated, whitelisted and queued".
constexpr UINT kMsgDeskNoteActionQueued = WM_APP + 95;
// Save-failure toast drain (AUDIT5 part1): AtomicWrite failures recorded
// in this process (tabs/session/notes stores) used to have no drain at
// all — only the main process toasted them, and it never sees this
// process's queue. 2s tick on the message window, same cadence as the
// main process's watch drain; the queue throttles to one toast/minute
// and re-reports throttled failures on a later tick.
constexpr UINT_PTR kTimerSaveFailureDrain = 1;
bool g_end_session_saved = false;

struct CmdParse {
  std::vector<std::wstring> paths;
  std::wstring elev_save_target;
  ElevatedPendingTicket elev_ticket;
  bool elev_reopen = false;
  // --elevated-save[-reopen] 出现过（哪怕参数畸形）即助手模式：
  // 绝不能因参数不全就落回普通窗口打开 target。
  bool elev_save_flag = false;
  bool elev_parse_ok = false;
};

bool ParseElevRequestId(const std::wstring& token, unsigned* value) {
  if (!value || token.empty() || token.size() > 10) {
    return false;
  }
  unsigned long long v = 0;
  for (wchar_t c : token) {
    if (c < L'0' || c > L'9') {
      return false;
    }
    v = v * 10ULL + static_cast<unsigned>(c - L'0');
    if (v > 0xFFFFFFFFULL) {
      return false;
    }
  }
  if (v == 0) {
    return false;
  }
  *value = static_cast<unsigned>(v);
  return true;
}

CmdParse ParseCmd() {
  // Prefer GetCommandLineW (full line) over wWinMain's lpCmdLine: some
  // launchers leave lpCmdLine empty or oddly quoted for GUI subsystems.
  CmdParse out;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) {
    return out;
  }
  // argv[0] is the executable path.
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i] ? argv[i] : L"";
    if (a == L"--elevated-save" || a == L"--elevated-save-reopen") {
      if (out.elev_save_flag) {
        // 重复出现：整条命令不可信，助手模式下直接判失败。
        out.elev_parse_ok = false;
        continue;
      }
      out.elev_save_flag = true;
      out.elev_reopen = (a == L"--elevated-save-reopen");
      // 严格四参数：<target> <request_id> <nonce> <digest>。
      // nonce/digest 的格式与绑定校验在 ConsumeElevatedPending 内做。
      if (i + 4 < argc && argv[i + 1] && argv[i + 2] && argv[i + 3] &&
          argv[i + 4]) {
        out.elev_save_target = argv[i + 1];
        out.elev_ticket.nonce = argv[i + 3];
        out.elev_ticket.digest = argv[i + 4];
        out.elev_parse_ok =
            !out.elev_save_target.empty() &&
            ParseElevRequestId(argv[i + 2], &out.elev_ticket.request_id);
        i += 4;
      }
      continue;
    }
    if (a.empty() || a[0] == L'-') {
      continue;
    }
    out.paths.push_back(a);
  }
  if (out.elev_save_flag && !out.paths.empty()) {
    out.elev_parse_ok = false;
  }
  LocalFree(argv);
  return out;
}

std::vector<std::wstring> PathsFromOpenAction(const std::wstring& action) {
  std::vector<std::wstring> paths;
  if (action.rfind(L"--open", 0) != 0) {
    return paths;
  }
  size_t pos = 0;
  while (true) {
    const size_t nl = action.find(L'\n', pos);
    if (nl == std::wstring::npos) {
      break;
    }
    pos = nl + 1;
    size_t end = action.find(L'\n', pos);
    if (end == std::wstring::npos) {
      end = action.size();
    }
    std::wstring p = action.substr(pos, end - pos);
    if (!p.empty()) {
      paths.push_back(p);
    }
    pos = end;
  }
  return paths;
}

void HandleDeskNoteAction(const std::wstring& action) {
  if (!g_notes) {
    return;
  }
  if (action == L"--focus" || action.empty()) {
    g_notes->Present();
    return;
  }
  if (action.rfind(L"--open", 0) == 0) {
    const auto paths = PathsFromOpenAction(action);
    if (paths.empty()) {
      g_notes->Present();
    } else {
      g_notes->OpenPaths(paths);
    }
    return;
  }
  g_notes->Present();
}

LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_COPYDATA) {
    const auto* cds = reinterpret_cast<COPYDATASTRUCT*>(lparam);
    if (cds && cds->dwData == kDeskNoteCliMsg && cds->lpData) {
      std::wstring action;
      if (ipcguard::DecodeAuthenticatedAction(
              L"desknote", cds->lpData, cds->cbData,
              secguard::IsAllowedDeskNoteAction, &action)) {
        auto* queued = new std::wstring(std::move(action));
        if (PostMessageW(hwnd, kMsgDeskNoteActionQueued, 0,
                         reinterpret_cast<LPARAM>(queued))) {
          return TRUE;
        }
        delete queued;
        LogLineA("[ipc] DeskNote action queue post failed");
        return FALSE;
      }
      LogLineA("[ipc] rejected unauthenticated/invalid DeskNote payload");
    }
    return FALSE;
  }
  if (msg == kMsgDeskNoteActionQueued) {
    auto* action = reinterpret_cast<std::wstring*>(lparam);
    if (action) {
      HandleDeskNoteAction(*action);
      delete action;
    }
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
    // Logoff/shutdown: persist dirty note + tabs synchronously now;
    // the process may be killed before the normal close path runs.
    // Once only — Destroy() after the loop must not re-save over it.
    if (wparam != 0 && g_notes && !g_end_session_saved) {
      g_end_session_saved = true;
      g_notes->SaveForEndSession();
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
  if (!ipcguard::PublishToken(L"desknote")) {
    LogLineA("[ipc] failed to publish DeskNote IPC token; forwarding disabled");
  }
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = MsgWndProc;
  wc.hInstance = instance;
  wc.lpszClassName = kDeskNoteMsgClass;
  RegisterClassExW(&wc);
  g_msg = CreateWindowExW(0, kDeskNoteMsgClass, kDeskNoteMsgTitle, WS_POPUP, 0,
                          0, 0, 0, nullptr, nullptr, instance, nullptr);
  if (g_msg) {
    // 允许低权限/中权限进程向单实例消息窗口转发 WM_COPYDATA（UIPI 兼容）
    ChangeWindowMessageFilterEx(g_msg, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    SetTimer(g_msg, kTimerSaveFailureDrain, 2000, nullptr);
  }
  return g_msg != nullptr;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  LogInit();
  SetProcessAppUserModelId(kDeskNoteAumid);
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
  LogLine(L"[deskNote] boot cmdline=%s", GetCommandLineW());

  // Elevated handoff must run before the single-instance check so a busy
  // forward path cannot silently drop the save the user just confirmed.
  bool elev_save_ok = false;
  const bool elev_save = cmd.elev_save_flag;
  if (elev_save) {
    // 参数畸形/缺票据/非提权都在 Consume 内 fail-closed（畸形时根本
    // 不调用，避免乱调烧掉合法 pending）。
    elev_save_ok = cmd.elev_parse_ok &&
                   ConsumeElevatedPending(cmd.elev_save_target,
                                          cmd.elev_ticket);
    if (cmd.elev_parse_ok && !cmd.elev_save_target.empty()) {
      WriteElevatedResult(cmd.elev_save_target, cmd.elev_ticket.request_id,
                          elev_save_ok);
    }
    LogLine(L"[elevated] consume target=%s req=%u ok=%s",
            cmd.elev_save_target.c_str(), cmd.elev_ticket.request_id,
            elev_save_ok ? L"yes" : L"no");
  } else {
    PurgeOrphanElevatedPending();
    // Never clear a result while another instance's helper save is in flight:
    // the result file is shared and the waiting window needs to read it.
  }

  // 提权助手只写盘：原窗口保持存活并占用单实例锁，助手不能抢锁、
  // 建窗口或转发 --open，否则会干扰原窗口恢复。
  if (elev_save) {
    LogLine(L"[elevated] helper write done ok=%d", elev_save_ok ? 1 : 0);
    // --elevated-save-reopen: write-only helper hands the saved file back to a
    // normal (non-elevated) DeskNote instance before exiting.
    // 严禁在管理员提权助手中直接拉起高权限 WebView2 进程，仅尝试转发给已有普通实例
    if (elev_save_ok && cmd.elev_reopen && !cmd.elev_save_target.empty()) {
      ForwardToDeskNote(L"--open\n" + cmd.elev_save_target);
    }
    LogShutdown();
    return elev_save_ok ? 0 : 1;
  }
  PurgeOrphanElevatedPending();

  bool lock_acquired = AcquireDeskNoteInstanceLock();
  if (!lock_acquired) {
    std::wstring action = L"--focus";
    if (!cmd.paths.empty()) {
      action = L"--open";
      for (const auto& p : cmd.paths) {
        action.push_back(L'\n');
        action += p;
      }
    }
    // 热启动优先直接转发；目标正在启动/刚退出/token 轮换时短重试。
    // 只重试「确定没执行」的结果（Rejected/NoReceiver），总预算 3s：
    // 超时结果可能已被接收端入队，重发会重复打开（AUDIT4 P1-2）。
    bool forwarded = false;
    const ULONGLONG retry_start = GetTickCount64();
    for (;;) {
      const lifeguard::IpcOutcome outcome = ForwardToDeskNoteEx(action);
      if (lifeguard::IpcDelivered(outcome)) {
        forwarded = true;
        break;
      }
      if (!lifeguard::IpcShouldRetry(outcome) ||
          !lifeguard::IpcRetryBudgetLeft(GetTickCount64() - retry_start)) {
        LogLine(L"[ipc] DeskNote forward failed outcome=%d",
                static_cast<int>(outcome));
        break;
      }
      if (AcquireDeskNoteInstanceLock()) {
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
    ReleaseDeskNoteInstanceLock();
    LogShutdown();
    return 1;
  }

  LoadLanguage();
  if (!IsPortableMode()) {
    RegisterNoteFileAssociations();
  }
  // Overlap Edge/WebView2 profile bring-up with window chrome construction.
  NotesWarmWebViewEnv();
  MistWarmMessageEnv();
  if (!CreateMsgWindow(instance)) {
    OleUninitialize();
    ReleaseDeskNoteInstanceLock();
    LogShutdown();
    return 1;
  }

  NotesWindow notes;
  g_notes = &notes;
  notes.SetQuitOnClose(true);
  if (!notes.Create(instance)) {
    g_notes = nullptr;
    DestroyWindow(g_msg);
    OleUninitialize();
    ReleaseDeskNoteInstanceLock();
    LogShutdown();
    return 1;
  }
  // DeskNote 固定浅色（2026-12-13 用户决定），不再跟随 DeskTidy 的主题。
  //
  // 原先这里 LoadAppPrefs() 读共享的 app_prefs.json 并套用 ui_theme，
  // 结果在 DeskTidy 里切深色时写作界面也跟着变黑。DeskNote 需要配置的
  // 其它字段（搜索偏好等）由 NotesWindow 自己按需读取，这里不再加载。
  SetCurrentUiTheme("mica");
  notes.ApplyUiTheme("mica");

  if (cmd.paths.empty()) {
    notes.Present();
  } else {
    notes.OpenPaths(cmd.paths);
  }

  if (!NativeDataDirWritable()) {
    ShowToastTimed(Tr("toast_data_dir_unwritable"), 10000);
  }
  VaultHttpMaybeRefreshSession();

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (notes.TranslateAccel(&msg)) {
      continue;
    }
    if (notes.HandleDialogKey(&msg)) {
      continue;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  g_notes = nullptr;
  notes.Destroy();
  if (g_msg) {
    DestroyWindow(g_msg);
    g_msg = nullptr;
  }
  OleUninitialize();
  ReleaseDeskNoteInstanceLock();
  LogShutdown();
  return 0;
}
