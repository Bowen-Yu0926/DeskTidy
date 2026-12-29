#include "app_prefs.h"
#include "deskterm_launch.h"
#include "desknote_launch.h"  // SetProcessAppUserModelId
#include "i18n.h"
#include "ipc_guard.h"
#include "log.h"
#include "paths_util.h"
#include "save_failure_notice.h"
#include "ssh_core.h"
#include "ssh_terminal_window.h"
#include "ui_theme.h"
#include "vault_http.h"  // 共享会话广播消息 id

#include <Windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <tlhelp32.h>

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
  // 共享会话变更广播（DeskTidy/DeskNote 登录/登出/换号，
  // wParam=发起方 PID）：转发终端窗立即 force 刷新登录态+
  // 对账+推状态，不等 1s tick/4s 缓存轮询兜底。本进程发起
  // 的忽略（登录/登出路径已自行刷新并 toast）。终端窗本身
  // 也放行直达一份，处理幂等（第二次只推状态）。
  const UINT shared_session_msg = VaultHttpSharedSessionMessage();
  if (shared_session_msg != 0 && msg == shared_session_msg) {
    if (static_cast<DWORD>(wparam) != GetCurrentProcessId() &&
        g_window && g_window->Hwnd()) {
      PostMessageW(g_window->Hwnd(), msg, wparam, lparam);
    }
    return 0;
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
    // 共享会话广播放行（同主程序 app.cpp 对 message_hwnd_ 的
    // ChangeWindowMessageFilter 口径，此处按窗放行）：发送方
    // 完整性级别更高时 UIPI 默认拦截广播，不放行则被动登出/
    // 换号只能等轮询兜底感知。
    if (const UINT shared_msg = VaultHttpSharedSessionMessage()) {
      ChangeWindowMessageFilterEx(g_msg, shared_msg, MSGFLT_ALLOW,
                                  nullptr);
    }
    SetTimer(g_msg, kTimerSaveFailureDrain, 2000, nullptr);
  }
  return g_msg != nullptr;
}

// ---------------------------------------------------------------------------
// SSH_ASKPASS 模式：deskTerm 自身作 askpass 程序。SFTP 面板走管道
// 无 tty，密码/私钥口令/主机指纹确认经此弹窗输入，口径与终端
// 会话一致（密码不存储、不进日志，用后清零）。ssh 以
// `deskTerm.exe --askpass "<prompt>"` 调用，stdout 回一行答案；
// 取消退出码 1，ssh 随即放弃该认证方式。
// ---------------------------------------------------------------------------
struct AskpassState {
  std::wstring prompt;
  std::wstring context;  // user@host:port（环境注入，非机密）
  std::wstring answer;
  bool accepted = false;
  HWND edit = nullptr;
};

// 仅锚定的主机指纹确认形态不掩码：OpenSSH 固定文案
// "The authenticity of host '...' can't be established.\n
//  <TYPE> key fingerprint is SHA256:...\n
//  Are you sure you want to continue connecting
//  (yes/no/[fingerprint])? "
// 其余一切提示（密码/口令/通用 yes/no）默认掩码——提示文本
// 来自服务器侧，含 "yes/no" 字样不能成为关掩码的开关。
bool IsFingerprintConfirmPrompt(const std::wstring& prompt) {
  if (prompt.rfind(L"The authenticity of host ", 0) != 0) return false;
  if (prompt.find(L"can't be established.") == std::wstring::npos) {
    return false;
  }
  const size_t fp = prompt.find(L" key fingerprint is ");
  if (fp == std::wstring::npos) return false;
  const std::wstring rest = prompt.substr(fp);
  const bool has_hash =
      rest.find(L"SHA256:") != std::wstring::npos ||
      rest.find(L"MD5:") != std::wstring::npos;
  const bool has_question =
      prompt.find(L"Are you sure you want to continue connecting "
                  L"(yes/no/[fingerprint])?") != std::wstring::npos ||
      prompt.find(L"Are you sure you want to continue connecting "
                  L"(yes/no)?") != std::wstring::npos;
  return has_hash && has_question;
}

// 来源父进程校验：askpass 只应由系统 OpenSSH 的
// ssh/sftp/scp.exe 拉起（deskTerm 只启动 System32\OpenSSH
// 下的二进制）。其它进程伪造 --askpass 弹窗骗密码时拒绝
// 展示输入框。校验失败（取不到父进程信息）同样拒绝——
// 同用户进程 QueryLimitedInformation 本应可读。
bool AskpassParentIsOpenSsh() {
  const DWORD self_pid = GetCurrentProcessId();
  DWORD parent_pid = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snap, &entry)) {
    do {
      if (entry.th32ProcessID == self_pid) {
        parent_pid = entry.th32ParentProcessID;
        break;
      }
    } while (Process32NextW(snap, &entry));
  }
  CloseHandle(snap);
  if (parent_pid == 0) return false;
  HANDLE parent = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                              parent_pid);
  if (!parent) return false;
  wchar_t path[MAX_PATH * 2] = {};
  DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  const bool ok = QueryFullProcessImageNameW(parent, 0, path, &size) != FALSE;
  CloseHandle(parent);
  if (!ok) return false;
  std::wstring image(path, size);
  wchar_t system_dir[MAX_PATH] = {};
  const UINT sys_n = GetSystemDirectoryW(system_dir, MAX_PATH);
  if (sys_n == 0 || sys_n >= MAX_PATH) return false;
  const std::wstring expected_dir =
      std::wstring(system_dir, sys_n) + L"\\OpenSSH\\";
  if (image.size() <= expected_dir.size() ||
      _wcsnicmp(image.c_str(), expected_dir.c_str(),
                expected_dir.size()) != 0) {
    return false;
  }
  const std::wstring leaf = image.substr(expected_dir.size());
  return _wcsicmp(leaf.c_str(), L"ssh.exe") == 0 ||
         _wcsicmp(leaf.c_str(), L"sftp.exe") == 0 ||
         _wcsicmp(leaf.c_str(), L"scp.exe") == 0;
}

LRESULT CALLBACK AskpassProc(HWND hwnd, UINT msg, WPARAM wparam,
                             LPARAM lparam) {
  auto* state = reinterpret_cast<AskpassState*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_CREATE: {
      auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
      state = static_cast<AskpassState*>(cs->lpCreateParams);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(state));
      const bool confirm = IsFingerprintConfirmPrompt(state->prompt);
      int y = 14;
      if (!state->context.empty()) {
        const std::wstring line = L"连接：" + state->context;  // i18n-exempt: askpass dialog, no Tr key in this round
        CreateWindowExW(0, L"STATIC", line.c_str(),
                        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                        16, y, 408, 20, hwnd, nullptr, cs->hInstance,
                        nullptr);
        y += 24;
      }
      // 指纹确认全文展示：静态区加高自动换行，指纹不截断。
      CreateWindowExW(0, L"STATIC", state->prompt.c_str(),
                      WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                      16, y, 408, 96, hwnd, nullptr, cs->hInstance,
                      nullptr);
      y += 102;
      state->edit = CreateWindowExW(
          WS_EX_CLIENTEDGE, L"EDIT", L"",
          WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL |
              (confirm ? 0 : ES_PASSWORD),
          16, y, 408, 26, hwnd, reinterpret_cast<HMENU>(101),
          cs->hInstance, nullptr);
      // 答案上限 4096 字符明示（见下方静态行与 OK 校验），
      // 不再 1024 静默截断把长口令截成错误密码。
      SendMessageW(state->edit, EM_LIMITTEXT, 4096, 0);
      y += 32;
      CreateWindowExW(0, L"STATIC", L"最多输入 4096 个字符。",  // i18n-exempt: askpass dialog, no Tr key in this round
                      WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                      16, y, 200, 18, hwnd, nullptr, cs->hInstance,
                      nullptr);
      CreateWindowExW(0, L"BUTTON", Tr("askpass_ok").c_str(),
                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                      248, y, 84, 30, hwnd,
                      reinterpret_cast<HMENU>(IDOK), cs->hInstance, nullptr);
      CreateWindowExW(0, L"BUTTON", Tr("askpass_cancel").c_str(),
                      WS_CHILD | WS_VISIBLE | WS_TABSTOP, 340, y, 84, 30,
                      hwnd, reinterpret_cast<HMENU>(IDCANCEL),
                      cs->hInstance, nullptr);
      SetFocus(state->edit);
      return 0;
    }
    case WM_COMMAND:
      if (LOWORD(wparam) == IDOK && state) {
        if (GetWindowTextLengthW(state->edit) >= 4096) {
          // 触顶可能已被截断：明示并留在弹窗，不把截断的
          // 口令当完整答案提交。
          MessageBoxW(hwnd,
                      L"输入已达到 4096 个字符上限，超出部分未被"  // i18n-exempt: askpass dialog, no Tr key in this round
                      L"输入。请缩短后重试，或取消。",  // i18n-exempt: askpass dialog, no Tr key in this round
                      Tr("askpass_title").c_str(),
                      MB_OK | MB_ICONWARNING);
          return 0;
        }
        wchar_t buf[4097] = {};
        GetWindowTextW(state->edit, buf, 4097);
        state->answer = buf;
        SecureZeroMemory(buf, sizeof(buf));
        SetWindowTextW(state->edit, L"");
        state->accepted = true;
        DestroyWindow(hwnd);
        return 0;
      }
      if (LOWORD(wparam) == IDCANCEL) {
        if (state && state->edit) SetWindowTextW(state->edit, L"");
        DestroyWindow(hwnd);
        return 0;
      }
      break;
    case WM_CLOSE:
      if (state && state->edit) SetWindowTextW(state->edit, L"");
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool IsPasswordPrompt(const std::wstring& prompt, const std::wstring& context,
                      bool has_jump) {
  return sshcore::IsAskpassPasswordPrompt(NarrowUtf8(prompt),
                                          NarrowUtf8(context), has_jump);
}

bool TryReadAskpassPipeSecret(std::string* out) {
  wchar_t pipe_name[256] = {};
  const DWORD n = GetEnvironmentVariableW(
      L"DESKTIDY_ASKPASS_PIPE", pipe_name,
      static_cast<DWORD>(sizeof(pipe_name) / sizeof(pipe_name[0])));
  if (n == 0 || n >= sizeof(pipe_name) / sizeof(pipe_name[0])) return false;
  if (wcsncmp(pipe_name, L"\\\\.\\pipe\\desktidy_ap_", 21) != 0) return false;
  HANDLE h = CreateFileW(pipe_name, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  std::string buf;
  char chunk[256] = {};
  DWORD got = 0;
  while (ReadFile(h, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
    buf.append(chunk, got);
    if (buf.size() > 512) break;
  }
  SecureZeroMemory(chunk, sizeof(chunk));
  CloseHandle(h);
  if (buf.empty() || buf.size() > 512) {
    if (!buf.empty()) SecureZeroMemory(buf.data(), buf.size());
    return false;
  }
  *out = std::move(buf);
  return true;
}

int RunAskpass(HINSTANCE instance, const std::wstring& prompt) {
  if (!AskpassParentIsOpenSsh()) {
    MessageBoxW(nullptr,
                L"已拒绝显示密码输入框：调用来源不是系统 OpenSSH"  // i18n-exempt: askpass dialog, no Tr key in this round
                L"（ssh/sftp/scp）。如非本人操作，请勿输入密码。",  // i18n-exempt: askpass dialog, no Tr key in this round
                Tr("askpass_title").c_str(), MB_OK | MB_ICONWARNING);
    return 1;
  }
  std::wstring askpass_ctx;
  {
    wchar_t ctx[256] = {};
    const DWORD n = GetEnvironmentVariableW(
        L"DESKTIDY_ASKPASS_CONTEXT", ctx,
        static_cast<DWORD>(sizeof(ctx) / sizeof(ctx[0])));
    if (n > 0 && n < sizeof(ctx) / sizeof(ctx[0])) {
      askpass_ctx.assign(ctx, n);
      for (wchar_t& c : askpass_ctx) {
        if (c < 0x20 || c == 0x7F) c = L' ';
      }
    }
  }
  bool has_jump = false;
  {
    wchar_t jf[8] = {};
    const DWORD jn = GetEnvironmentVariableW(
        L"DESKTIDY_ASKPASS_HAS_JUMP", jf,
        static_cast<DWORD>(sizeof(jf) / sizeof(jf[0])));
    has_jump = jn == 1 && jf[0] == L'1';
  }
  // 已保存密码自动填充：仅针对目标主机密码提示（绝不自动确认指纹、
  // 跳板机密码、私钥 passphrase 或 2FA），经本机单次消费 Named Pipe 读取；
  // 管道已消费则降级到下方的手动密码弹窗。
  if (IsPasswordPrompt(prompt, askpass_ctx, has_jump)) {
    std::string secret;
    if (TryReadAskpassPipeSecret(&secret)) {
      secret += "\n";
      HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
      DWORD written = 0;
      const bool ok = out && out != INVALID_HANDLE_VALUE &&
                      WriteFile(out, secret.data(),
                                static_cast<DWORD>(secret.size()), &written,
                                nullptr) &&
                      written == secret.size();
      SecureZeroMemory(secret.data(), secret.size());
      return ok ? 0 : 1;
    }
  }
  AskpassState state;
  state.prompt = prompt;
  state.context = std::move(askpass_ctx);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = AskpassProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = L"DeskTermAskpass";
  RegisterClassExW(&wc);
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int w = 456, h = 268;
  HWND hwnd = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, wc.lpszClassName,
      Tr("askpass_title").c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU,
      work.left + ((work.right - work.left) - w) / 2,
      work.top + ((work.bottom - work.top) - h) / 2, w, h, nullptr,
      nullptr, instance, &state);
  if (!hwnd) return 1;
  ShowWindow(hwnd, SW_SHOW);
  SetForegroundWindow(hwnd);
  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (!IsDialogMessageW(hwnd, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  if (!state.accepted) return 1;
  std::string answer = NarrowUtf8(state.answer);
  if (!state.answer.empty()) {
    SecureZeroMemory(state.answer.data(),
                     state.answer.size() * sizeof(wchar_t));
  }
  answer += "\n";
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD written = 0;
  const bool ok = out && out != INVALID_HANDLE_VALUE &&
                  WriteFile(out, answer.data(),
                            static_cast<DWORD>(answer.size()), &written,
                            nullptr) &&
                  written == answer.size();
  SecureZeroMemory(answer.data(), answer.size());
  return ok ? 0 : 1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  // 尽早启用 Per-Monitor DPI Aware V2 并加载语言，使 askpass 弹窗同样支持
  // 高 DPI 与英文界面。
  using SetDpiCtxFn = BOOL(WINAPI*)(void*);
  if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
    auto set_ctx = reinterpret_cast<SetDpiCtxFn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_ctx) {
      set_ctx(reinterpret_cast<void*>(static_cast<INT_PTR>(-4)));
    }
  }
  LoadLanguage();
  // askpass 子进程模式必须在单实例锁之前分流（SFTP 认证时主
  // 实例正运行，绝不能被当作第二实例转发聚焦）。
  // OpenSSH 启动 SSH_ASKPASS 时仅传 prompt 作为 argv[1]、不传 --askpass，
  // 因此同时支持 DESKTIDY_ASKPASS_CONTEXT 环境变量（BuildEnvBlock 注入）
  // 与 --askpass 参数；RunAskpass 内部仍强制校验父进程为 OpenSSH。
  {
    wchar_t ctx_env[8] = {};
    const bool env_askpass =
        GetEnvironmentVariableW(L"DESKTIDY_ASKPASS_CONTEXT", ctx_env, 8) > 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
      std::wstring prompt;
      bool askpass = env_askpass;
      if (env_askpass && argc >= 2) {
        prompt = argv[1];
      }
      for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--askpass") {
          askpass = true;
          if (i + 1 < argc) prompt = argv[i + 1];
          break;
        }
      }
      LocalFree(argv);
      if (askpass) return RunAskpass(instance, prompt);
    }
  }
  LogInit();
  SetProcessAppUserModelId(kDeskTermAumid);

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
