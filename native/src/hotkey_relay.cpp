#include "hotkey_relay.h"

#include "desktop_shell.h"
#include "log.h"
#include "paths_util.h"

#include <Windows.h>
#include <shellapi.h>
#include <ws2tcpip.h>

#include <fstream>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

bool g_wsa = false;

void EnsureWsa() {
  if (g_wsa) {
    return;
  }
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
    g_wsa = true;
  }
}

bool ProcessIsElevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return false;
  }
  TOKEN_ELEVATION elev{};
  DWORD len = 0;
  const BOOL ok =
      GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &len);
  CloseHandle(token);
  return ok && elev.TokenIsElevated != 0;
}

std::string JsonEscape(const std::string& s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        o += "\\\"";
        break;
      case '\\':
        o += "\\\\";
        break;
      case '\n':
        o += "\\n";
        break;
      case '\r':
        o += "\\r";
        break;
      case '\t':
        o += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          sprintf_s(buf, "\\u%04x", c);
          o += buf;
        } else {
          o.push_back(static_cast<char>(c));
        }
    }
  }
  return o;
}

std::string MappingJson(const std::vector<HotkeyDef>& keys) {
  std::string out = "{";
  bool first = true;
  for (const auto& k : keys) {
    if (k.vk == 0) {
      continue;
    }
    if (!first) {
      out += ",";
    }
    first = false;
    out += "\"" + JsonEscape(k.id) + "\":\"" +
           JsonEscape(NarrowUtf8(FormatHotkey(k.modifiers, k.vk))) + "\"";
  }
  out += "}";
  return out;
}

}  // namespace

bool HotkeyRelay::Running() const {
  if (!state_) return false;
  std::lock_guard<std::mutex> lk(state_->mu);
  return state_->sock != INVALID_SOCKET;
}

DWORD WINAPI HotkeyRelay::ThreadProc(LPVOID param) {
  auto* holder = static_cast<std::shared_ptr<RelayState>*>(param);
  if (holder) {
    std::shared_ptr<RelayState> st = std::move(*holder);
    delete holder;
    if (st) {
      ServeLoop(st);
    }
  }
  return 0;
}

HotkeyRelay::~HotkeyRelay() { Stop(); }

bool HotkeyRelay::Start(HWND notify_hwnd, UINT notify_msg,
                        const std::vector<HotkeyDef>& keys,
                        bool launch_elevated) {
  if (ProcessIsElevated()) {
    LogLineA("[hotkey_relay] main already elevated — skip helper");
    return true;
  }
  if (Running()) {
    UpdateMapping(keys);
    if (launch_elevated && !helper_launched_) {
      EnsureElevatedHelper();
    }
    return true;
  }
  EnsureWsa();
  if (!g_wsa) {
    return false;
  }
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) {
    return false;
  }
  BOOL reuse = TRUE;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
             sizeof(reuse));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    closesocket(s);
    return false;
  }
  if (listen(s, 1) != 0) {
    closesocket(s);
    return false;
  }
  int len = sizeof(addr);
  getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len);
  port_ = ntohs(addr.sin_port);
  if (!WriteMapping(keys)) {
    closesocket(s);
    return false;
  }
  auto st = std::make_shared<RelayState>();
  st->sock = s;
  st->notify_hwnd = notify_hwnd;
  st->notify_msg = notify_msg;
  state_ = st;
  auto* holder = new std::shared_ptr<RelayState>(st);
  thread_ = CreateThread(nullptr, 0, &HotkeyRelay::ThreadProc, holder, 0, nullptr);
  if (!thread_) {
    delete holder;
    {
      std::lock_guard<std::mutex> lk(st->mu);
      if (st->sock != INVALID_SOCKET) {
        closesocket(st->sock);
        st->sock = INVALID_SOCKET;
      }
    }
    state_.reset();
    return false;
  }
  // Default: no UAC. Opt-in covers elevated/fullscreen FG hotkeys (P1-28).
  if (launch_elevated) {
    EnsureElevatedHelper();
  } else {
    LogLineA("[hotkey_relay] relay up — elevated helper skipped (no UAC)");
  }
  return true;
}

void HotkeyRelay::UpdateMapping(const std::vector<HotkeyDef>& keys) {
  if (mapping_path_.empty()) {
    return;
  }
  WriteMapping(keys);
  // Do not retry runas here — that re-prompted UAC on every hotkey save.
}

bool HotkeyRelay::EnsureElevatedHelper() {
  if (helper_launched_ || ProcessIsElevated()) {
    return true;
  }
  if (port_ == 0 || mapping_path_.empty()) {
    return false;
  }
  helper_launched_ = LaunchHelper();
  if (!helper_launched_) {
    LogLineA("[hotkey_relay] elevated helper launch failed (UAC cancel?)");
  } else {
    LogLine(L"[hotkey_relay] helper launched port=%d", port_);
  }
  return helper_launched_;
}

void HotkeyRelay::Stop() {
  if (state_) {
    state_->stop.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(state_->mu);
    if (state_->sock != INVALID_SOCKET) {
      closesocket(state_->sock);
      state_->sock = INVALID_SOCKET;
    }
  }
  if (thread_) {
    // closesocket() does not reliably unblock select/recv on another thread.
    // The worker uses only an atomic stop flag and its own local socket copy
    // after Start(), so a late wake cannot touch this object's members. Wait
    // briefly for a clean exit, then close the handle.
    WaitForSingleObject(thread_, 5000);
    CloseHandle(thread_);
    thread_ = nullptr;
  }
  if (!mapping_path_.empty()) {
    DeleteFileW(mapping_path_.c_str());
    mapping_path_.clear();
  }
  if (helper_process_) {
    TerminateProcess(helper_process_, 0);
    CloseHandle(helper_process_);
    helper_process_ = nullptr;
  }
  state_.reset();
  port_ = 0;
  helper_launched_ = false;
}

bool HotkeyRelay::WriteMapping(const std::vector<HotkeyDef>& keys) {
  if (mapping_path_.empty()) {
    wchar_t tmp[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tmp) == 0) {
      return false;
    }
    wchar_t file[MAX_PATH]{};
    if (GetTempFileNameW(tmp, L"dthk", 0, file) == 0) {
      return false;
    }
    // Remove the empty placeholder created by GetTempFileNameW and use .json.
    DeleteFileW(file);
    mapping_path_ = std::wstring(file) + L".json";
  }
  const std::string body = MappingJson(keys);
  return AtomicWriteUtf8File(mapping_path_, body, false);
}

bool HotkeyRelay::LaunchHelper() {
  wchar_t exe[MAX_PATH]{};
  if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) {
    return false;
  }
  std::wstring params = L"--hotkey-helper --port ";
  params += std::to_wstring(port_);
  params += L" --mapping \"";
  params += mapping_path_;
  params += L"\"";
  if (helper_process_) {
    TerminateProcess(helper_process_, 0);
    CloseHandle(helper_process_);
    helper_process_ = nullptr;
  }
  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpVerb = L"runas";
  sei.lpFile = exe;
  sei.lpParameters = params.c_str();
  sei.nShow = SW_HIDE;
  if (!ShellExecuteExW(&sei)) {
    return false;
  }
  helper_process_ = sei.hProcess;
  return true;
}

void HotkeyRelay::ServeLoop(const std::shared_ptr<RelayState>& state) {
  const HWND notify_hwnd = state->notify_hwnd;
  const UINT notify_msg = state->notify_msg;
  while (!state->stop.load(std::memory_order_acquire)) {
    SOCKET s = INVALID_SOCKET;
    {
      std::lock_guard<std::mutex> lk(state->mu);
      s = state->sock;
    }
    if (s == INVALID_SOCKET) {
      break;
    }
    fd_set rd{};
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    const int sel = select(0, &rd, nullptr, nullptr, &tv);
    if (sel <= 0) {
      continue;
    }
    SOCKET client = accept(s, nullptr, nullptr);
    if (client == INVALID_SOCKET) {
      break;
    }
    // Bounded receive: a local client that connects and sends nothing must not
    // park the thread here forever. Stop() only waits 2 s, after which it
    // closes the thread handle and the object may be destroyed while this
    // thread is still inside recv().
    DWORD rcv_timeout = 200;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&rcv_timeout),
               sizeof(rcv_timeout));
    char buf[256]{};
    const int n = recv(client, buf, sizeof(buf) - 1, 0);
    closesocket(client);
    if (n <= 0 || !notify_hwnd || !notify_msg) {
      continue;
    }
    buf[n] = 0;
    std::string action(buf);
    while (!action.empty() &&
           (action.back() == '\n' || action.back() == '\r' ||
            action.back() == ' ')) {
      action.pop_back();
    }
    if (action.empty()) {
      continue;
    }
    auto* heap = new std::string(std::move(action));
    if (!PostMessageW(notify_hwnd, notify_msg, 0,
                      reinterpret_cast<LPARAM>(heap))) {
      delete heap;
    }
  }
}

bool MinimizeFullscreenCover() {
  // Fences-class Win+D over borderless/fullscreen: drop the cover so Explorer
  // show-desktop (and our DefView TOPMOST band) can actually reveal chrome.
  HWND target = FindFullscreenCoverWindow();
  if (!target || IsIconic(target)) {
    return false;
  }
  // FORCEMINIMIZE: SC_MINIMIZE alone is often ignored by borderless games.
  ShowWindow(target, SW_FORCEMINIMIZE);
  if (!IsIconic(target)) {
    PostMessageW(target, WM_SYSCOMMAND, SC_MINIMIZE, 0);
  }
  // The minimize is asynchronous — mark it so the band restore that follows
  // does not read this window as a still-live cover and sink the overlays.
  InvalidateFullscreenCoverCache();
  return true;
}
