#include "ssh_terminal_window.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include "i18n.h"
#include "fence_style.h"
#include "log.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "ssh_askpass_pipe.h"
#include "ssh_core.h"
#include "ssh_output_queue.h"
#include "ssh_sftp.h"
#include "ssh_store.h"
#include "ssh_sync.h"  // 私钥同步 UI 挂点（开关/口令/状态 UI 另做）
#include "theme_surface.h"
#include "ui_theme.h"
#include "vault_http.h"  // star-nav 登录态（共享会话）
#include "webview_guard.h"

#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

// 私钥同步：主机保存成功后通知引擎记 dirty + 防抖（非阻塞，
// 后台同步进行中时由引擎层暂存补记）。无同步开关：登录+口令
// 即自动同步，未解锁时仅持久化队列不联网。口令/状态/冲突 UI 见 Impl 同步控制器
// 与 terminal.html 同步弹窗；协议见 SYNC_PROTOCOL.md。
// 墙钟毫秒时间戳：仅用于同步协议对外时间戳与退避时间点持久化。
long long WallNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void NotifySshSyncChanged() {
  sshsync::SshSyncNotifyLocalChanged(WallNowMs());
}

// 单调时钟毫秒：用于所有内部超时、背压巡检、节流、登录缓存与延迟测算，
// 不受 NTP 校时或手动系统时间回拨影响。
long long NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// UTF-8 字符数（码点）：口令下限按字符计，不按字节——4 个汉字
// 是 12 字节但只有 4 个字符，不能蒙混过关。
size_t Utf8CharCount(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80) ++n;
  }
  return n;
}

constexpr wchar_t kClassName[] = L"DeskTermNativeWindow";
constexpr wchar_t kHostClass[] = L"DeskTermNativeWeb";
constexpr UINT kMsgOutput = WM_APP + 101;    // WPARAM = session id
constexpr UINT kMsgExited = WM_APP + 102;    // WPARAM = session id
constexpr UINT kMsgDeferred = WM_APP + 103;  // LPARAM = DeferredAction*
constexpr UINT kMsgSyncDone = WM_APP + 104;  // LPARAM = Impl::SyncDone*
constexpr UINT kMsgSftpDone = WM_APP + 105;  // LPARAM = SftpResult*
constexpr UINT kMsgSftpProgress = WM_APP + 106;  // LPARAM = SftpProgress*
constexpr UINT kMsgBenchDone = WM_APP + 107;  // LPARAM = BenchResult*

// file:// URI → 本机路径（Explorer 拖放经 AllowExternalDrop 以
// file 导航到达，拦截后转 SFTP 上传）。百分号解码按 UTF-8。
std::wstring PathFromFileUri(const std::wstring& uri) {
  if (_wcsnicmp(uri.c_str(), L"file://", 7) != 0) return {};
  std::wstring rest = uri.substr(7);
  if (!rest.empty() && rest[0] != L'/') return {};  // UNC 不接受
  std::string bytes;
  for (size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] == L'%' && i + 2 < rest.size()) {
      auto hex = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
      };
      const int hi = hex(rest[i + 1]), lo = hex(rest[i + 2]);
      if (hi >= 0 && lo >= 0) {
        bytes += static_cast<char>(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    if (rest[i] < 0x80) {
      bytes += static_cast<char>(rest[i]);
    } else {
      bytes += NarrowUtf8(std::wstring(1, rest[i]));
    }
  }
  std::wstring path = WidenUtf8(bytes);
  for (wchar_t& c : path) {
    if (c == L'/') c = L'\\';
  }
  if (path.size() > 2 && path[0] == L'\\' && path[2] == L':') {
    path.erase(0, 1);
  }
  return path;
}
long long NowUnixSec() {
  return static_cast<long long>(std::time(nullptr));
}

// 本机路径 canonicalize（词法展开 . / .. 与相对路径，不要求存在）。
std::wstring CanonicalLocalPath(const std::wstring& path) {
  if (path.empty()) return {};
  std::vector<wchar_t> buf(32768);
  const DWORD n = GetFullPathNameW(path.c_str(),
                                   static_cast<DWORD>(buf.size()),
                                   buf.data(), nullptr);
  if (n == 0 || n >= buf.size()) return {};
  return std::wstring(buf.data(), n);
}

// 最终落盘路径必须在目标目录内（大小写不敏感前缀 + 分隔符界）。
bool IsPathWithinDir(const std::wstring& dir, const std::wstring& file) {
  const std::wstring d = CanonicalLocalPath(dir);
  const std::wstring f = CanonicalLocalPath(file);
  if (d.empty() || f.empty() || f.size() <= d.size()) return false;
  if (_wcsnicmp(f.c_str(), d.c_str(), d.size()) != 0) return false;
  const wchar_t next = f[d.size()];
  return next == L'\\' || next == L'/' ||
         (!d.empty() && (d.back() == L'\\' || d.back() == L'/'));
}

// SFTP 下载落盘目标：远端名净化为单段安全名后拼目录，并
// canonicalize 校验在目录内；失败返回空（调用方明示拒绝）。
// 净化改名（clean != 远端原名）且目标已存在时自动加 " (2)"
// 后缀避让并置 *collision_renamed，调用方 toast 明示实际
// 落盘名——两个远端名净化后撞名时不静默覆盖先下载的那份。
// 净化未改名的同名走既有覆盖确认路径，不自动改名。
std::wstring SanitizedDownloadPath(const std::wstring& dir,
                                   const std::string& remote_path,
                                   bool* collision_renamed = nullptr) {
  if (collision_renamed) *collision_renamed = false;
  const std::string base = sshcore::RemoteBaseName(remote_path);
  const std::string clean = sshcore::SanitizeLocalFileName(base);
  std::wstring target = JoinPath(dir, WidenUtf8(clean));
  if (!IsPathWithinDir(dir, target)) return {};
  target = CanonicalLocalPath(target);
  if (clean != base &&
      GetFileAttributesW(LongPathForWin32(target).c_str()) !=
          INVALID_FILE_ATTRIBUTES) {
    const std::wstring clean_w = WidenUtf8(clean);
    const size_t dot = clean_w.rfind(L'.');
    const bool keep_ext =
        dot != std::wstring::npos && (clean_w.size() - dot) <= 16;
    const std::wstring stem = keep_ext ? clean_w.substr(0, dot) : clean_w;
    const std::wstring ext = keep_ext ? clean_w.substr(dot) : L"";
    for (int n = 2; n < 100; ++n) {
      const std::wstring suffix = L" (" + std::to_wstring(n) + L")";
      // 预留 suffix 长度，确保避让后总长仍 <= 240 UTF-16 单元，且不切断代理对。
      std::wstring trimmed_stem = stem;
      const size_t max_name_units = 240;
      const size_t reserve = suffix.size() + ext.size();
      if (trimmed_stem.size() + reserve > max_name_units &&
          reserve < max_name_units) {
        trimmed_stem.resize(max_name_units - reserve);
        if (!trimmed_stem.empty() && trimmed_stem.back() >= 0xD800 &&
            trimmed_stem.back() <= 0xDBFF) {
          trimmed_stem.pop_back();
        }
        while (!trimmed_stem.empty() &&
               (trimmed_stem.back() == L' ' || trimmed_stem.back() == L'.')) {
          trimmed_stem.pop_back();
        }
        if (trimmed_stem.empty()) trimmed_stem = L"file";
      }
      std::wstring candidate = JoinPath(dir, trimmed_stem + suffix + ext);
      if (!IsPathWithinDir(dir, candidate)) return {};
      candidate = CanonicalLocalPath(candidate);
      if (GetFileAttributesW(LongPathForWin32(candidate).c_str()) ==
          INVALID_FILE_ATTRIBUTES) {
        if (collision_renamed) *collision_renamed = true;
        return candidate;
      }
    }
    return {};  // (2)..(99) 全被占：明示拒绝，不覆盖
  }
  return target;
}

constexpr UINT_PTR kSyncTimerId = 7;         // 1s：Tick + 登录态监听
constexpr UINT_PTR kStartupTimerId = 8;      // 100ms：自动命令就绪判定

// ConPTY 动态加载：可用性检测与降级提示共用（Windows 10 1809+）。
using CreatePseudoConsoleFn = HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD,
                                               void**);
using ResizePseudoConsoleFn = HRESULT(WINAPI*)(void*, COORD);
using ClosePseudoConsoleFn = void(WINAPI*)(void*);

struct ConPtyApi {
  CreatePseudoConsoleFn create = nullptr;
  ResizePseudoConsoleFn resize = nullptr;
  ClosePseudoConsoleFn close = nullptr;
  bool Available() const { return create && resize && close; }
};

const ConPtyApi& ConPty() {
  static ConPtyApi api = [] {
    ConPtyApi a;
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (kernel) {
      a.create = reinterpret_cast<CreatePseudoConsoleFn>(
          GetProcAddress(kernel, "CreatePseudoConsole"));
      a.resize = reinterpret_cast<ResizePseudoConsoleFn>(
          GetProcAddress(kernel, "ResizePseudoConsole"));
      a.close = reinterpret_cast<ClosePseudoConsoleFn>(
          GetProcAddress(kernel, "ClosePseudoConsole"));
    }
    return a;
  }();
  return api;
}

std::wstring FindOpenSshExe(const wchar_t* leaf) {
  // 只认系统 OpenSSH（System32\OpenSSH）：SearchPath 兜底会
  // 先搜当前目录/PATH，植入的 ssh.exe 能冒充系统客户端接管
  // 认证（密码/私钥全经它手）。未安装时返回空，页面引导装
  // Windows 可选功能 OpenSSH 客户端。
  std::wstring system_dir(MAX_PATH, L'\0');
  for (;;) {
    const UINT n = GetSystemDirectoryW(
        system_dir.data(), static_cast<UINT>(system_dir.size()));
    if (n == 0) return {};
    if (n < system_dir.size()) {
      system_dir.resize(n);
      const std::wstring candidate =
          JoinPath(JoinPath(system_dir, L"OpenSSH"), leaf);
      if (GetFileAttributesW(LongPathForWin32(candidate).c_str()) !=
          INVALID_FILE_ATTRIBUTES) {
        return candidate;
      }
      return {};
    }
    system_dir.resize(n + 1);
  }
}

std::wstring UserProfileDir() {
  wchar_t buf[MAX_PATH * 2] = {};
  const DWORD n = GetEnvironmentVariableW(
      L"USERPROFILE", buf,
      static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
  if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return {};
  return buf;
}

std::wstring JsonStr(const std::string& utf8) {
  return L"\"" + EscapeJsonWide(WidenUtf8(utf8)) + L"\"";
}
std::wstring JsonStrW(const std::wstring& wide) {
  return L"\"" + EscapeJsonWide(wide) + L"\"";
}

// ExecuteScript 载荷转义（与 settings_window 同口径）。
std::wstring EscapeJsStringLiteral(const std::wstring& s) {
  std::wstring o;
  o.reserve(s.size() * 2 + 8);
  for (wchar_t c : s) {
    switch (c) {
      case L'\\': o += L"\\\\"; break;
      case L'"': o += L"\\\""; break;
      case L'\n': o += L"\\n"; break;
      case L'\r': o += L"\\r"; break;
      case L'\t': o += L"\\t"; break;
      default:
        if (c < 0x20 || c > 0x7E) {
          wchar_t buf[8];
          swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c & 0xFFFF));
          o += buf;
        } else {
          o.push_back(c);
        }
    }
  }
  return o;
}

bool JsonBoolFieldDefault(const std::wstring& json, const wchar_t* key,
                          bool fallback) {
  // 严格顶层 JSON 词法扫描（depth==1、跳过字符串字面量与转义、
  // 要求闭合引号后紧跟冒号），防止前面字段值恰好等于键名导致误判。
  if (!key || !*key) return fallback;
  const std::wstring want(key);
  int depth = 0;
  const size_t n = json.size();
  for (size_t i = 0; i < n; ++i) {
    const wchar_t c = json[i];
    if (c == L'{' || c == L'[') {
      ++depth;
      continue;
    }
    if (c == L'}' || c == L']') {
      if (depth > 0) --depth;
      continue;
    }
    if (c == L'"') {
      const size_t start = i + 1;
      ++i;
      while (i < n) {
        if (json[i] == L'\\' && i + 1 < n) {
          i += 2;
          continue;
        }
        if (json[i] == L'"') break;
        ++i;
      }
      if (i >= n) return fallback;
      if (depth == 1 && (i - start) == want.size() &&
          json.compare(start, want.size(), want) == 0) {
        size_t q = i + 1;
        while (q < n && (json[q] == L' ' || json[q] == L'\t' ||
                         json[q] == L'\r' || json[q] == L'\n')) {
          ++q;
        }
        if (q < n && json[q] == L':') {
          ++q;
          while (q < n && (json[q] == L' ' || json[q] == L'\t' ||
                           json[q] == L'\r' || json[q] == L'\n')) {
            ++q;
          }
          if (json.compare(q, 4, L"true") == 0) return true;
          if (json.compare(q, 5, L"false") == 0) return false;
          return fallback;
        }
      }
    }
  }
  return fallback;
}

bool JsonBoolField(const std::wstring& json, const wchar_t* key) {
  return JsonBoolFieldDefault(json, key, false);
}

// 严格顶层 JSON 64 位整数字段提取（与 JsonBoolFieldDefault 同口径），
// 防止字符串值中含 "\"size\":" 字面量导致误解析。
long long JsonInt64Field(const std::wstring& json, const wchar_t* key,
                         long long fallback = 0) {
  if (!key || !*key) return fallback;
  const std::wstring want(key);
  int depth = 0;
  const size_t n = json.size();
  for (size_t i = 0; i < n; ++i) {
    const wchar_t c = json[i];
    if (c == L'{' || c == L'[') {
      ++depth;
      continue;
    }
    if (c == L'}' || c == L']') {
      if (depth > 0) --depth;
      continue;
    }
    if (c == L'"') {
      const size_t start = i + 1;
      ++i;
      while (i < n) {
        if (json[i] == L'\\' && i + 1 < n) {
          i += 2;
          continue;
        }
        if (json[i] == L'"') break;
        ++i;
      }
      if (i >= n) return fallback;
      if (depth == 1 && (i - start) == want.size() &&
          json.compare(start, want.size(), want) == 0) {
        size_t q = i + 1;
        while (q < n && (json[q] == L' ' || json[q] == L'\t' ||
                         json[q] == L'\r' || json[q] == L'\n')) {
          ++q;
        }
        if (q < n && json[q] == L':') {
          ++q;
          while (q < n && (json[q] == L' ' || json[q] == L'\t' ||
                           json[q] == L'\r' || json[q] == L'\n')) {
            ++q;
          }
          size_t end = q;
          if (end < n && json[end] == L'-') ++end;
          const size_t digits_start = end;
          while (end < n && json[end] >= L'0' && json[end] <= L'9') ++end;
          if (end == digits_start) return fallback;
          try {
            return std::stoll(json.substr(q, end - q));
          } catch (...) {
            return fallback;
          }
        }
      }
    }
  }
  return fallback;
}

bool IsBlockedChildEnvKey(const std::wstring& name) {
  static const wchar_t* kExact[] = {
      L"SSH_ASKPASS", L"SSH_ASKPASS_REQUIRE", L"DISPLAY",
      L"TERM", L"COLORTERM",
      L"GIT_SSH", L"GIT_SSH_COMMAND",
      L"HTTP_PROXY", L"HTTPS_PROXY", L"ALL_PROXY", L"NO_PROXY", L"FTP_PROXY",
      L"DESKTIDY_ASKPASS_CONTEXT", L"DESKTIDY_ASKPASS_PIPE",
      L"DESKTIDY_ASKPASS_HAS_JUMP",
  };
  for (const wchar_t* k : kExact) {
    if (_wcsicmp(name.c_str(), k) == 0) return true;
  }
  return false;
}

std::vector<wchar_t> BuildChildEnvironment(
    const std::wstring& askpass_context = {},
    const std::wstring& askpass_pipe_name = {},
    bool askpass_has_jump = false) {
  // 保留 Windows 系统环境，黑名单剥离认证改道/代理/终端类型等敏感变量
  // （白名单容易漏掉不同 Windows 环境/ConPTY/Winsock 依赖的系统变量导致子进程
  // 启动即 exit(255)）；仅当主机保存了密码时受控注入指向 deskTerm 自身的
  // SSH_ASKPASS 与单次消费管道名。
  std::vector<std::wstring> entries;
  LPWCH block = GetEnvironmentStringsW();
  if (block) {
    for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
      std::wstring entry = p;
      // 跳过以 '=' 开头的隐藏驱动器当前目录伪变量，避免污染排序。
      if (entry.empty() || entry[0] == L'=') continue;
      const size_t eq = entry.find(L'=');
      const std::wstring name =
          eq == std::wstring::npos ? entry : entry.substr(0, eq);
      if (!IsBlockedChildEnvKey(name)) entries.push_back(std::move(entry));
    }
    FreeEnvironmentStringsW(block);
  }
  entries.push_back(L"TERM=xterm-256color");
  entries.push_back(L"COLORTERM=truecolor");
  if (!askpass_pipe_name.empty()) {
    const std::wstring self = NativeExePath();
    if (!self.empty()) {
      entries.push_back(L"SSH_ASKPASS=" + self);
      entries.push_back(L"SSH_ASKPASS_REQUIRE=force");
      entries.push_back(L"DISPLAY=desktidy");
      entries.push_back(L"DESKTIDY_ASKPASS_CONTEXT=" + askpass_context);
      entries.push_back(L"DESKTIDY_ASKPASS_PIPE=" + askpass_pipe_name);
      if (askpass_has_jump) {
        entries.push_back(L"DESKTIDY_ASKPASS_HAS_JUMP=1");
      }
    }
  }
  // Windows CREATE_UNICODE_ENVIRONMENT 要求环境变量块按变量名不区分大小写升序排序。
  std::sort(entries.begin(), entries.end(),
            [](const std::wstring& a, const std::wstring& b) {
              const size_t ea = a.find(L'=');
              const size_t eb = b.find(L'=');
              const std::wstring ka = ea == std::wstring::npos ? a : a.substr(0, ea);
              const std::wstring kb = eb == std::wstring::npos ? b : b.substr(0, eb);
              return _wcsicmp(ka.c_str(), kb.c_str()) < 0;
            });
  std::vector<wchar_t> out;
  for (const std::wstring& e : entries) {
    out.insert(out.end(), e.begin(), e.end());
    out.push_back(L'\0');
  }
  out.push_back(L'\0');
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// 会话：ConPTY + ssh/scp 子进程 + Job 对象（关窗/崩溃不留孤儿）。
// 读线程批量攒输出、PostMessage 合并通知，UI 线程分片推送页面，
// 大输出（yes / cat 大文件）不逐字节打 IPC、不卡 UI。
// ---------------------------------------------------------------------------
struct SshTerminalWindow::Impl {
  struct Session {
    int id = 0;
    std::string host_id;
    std::string title;
    std::string kind;  // ssh | scp
    sshcore::SshHost host;  // 重连/传输用快照
    void* hpcon = nullptr;
    std::mutex hpcon_mu;
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    std::unique_ptr<AskpassSecretPipe> askpass_pipe;
    HANDLE pipe_in_write = nullptr;   // UI/写线程 → 子进程 stdin
    HANDLE pipe_out_read = nullptr;   // 子进程 stdout → 读线程
    std::thread reader;
    std::thread writer;
    std::thread watcher;  // 等待子进程退出并关闭 ConPTY，避免 ReadFile 永久阻塞
    // Bounded output queue with backpressure (ssh_output_queue.h):
    // a flooding remote blocks the reader (pipe flow control) instead
    // of growing memory without bound; no output is dropped.
    sshout::BoundedOutputQueue out_queue;
    std::atomic<bool> out_posted{false};
    // teardown 丢弃排空：reader 继续读管道丢弃，保证
    // ClosePseudoConsole 不因管道满无人读而死锁（24H2 前）。
    std::atomic<bool> discard_output{false};
    // 输出 ack 背压：已推页面未确认块数（UI 线程访问）。
    int out_in_flight = 0;
    long long out_last_ack_ms = 0;
    long long last_backpressure_notice_ms = 0;  // UI thread only
    std::mutex in_mu;
    std::condition_variable in_cv;
    std::string in_queue;
    bool in_stop = false;  // in_mu 保护
    std::atomic<bool> exited{false};
    std::atomic<int> exit_code{-1};
    // 连接后自动执行：命令队列仅 UI 线程访问；输出尾/时间戳读线程写。
    std::vector<std::string> startup_queue;
    size_t startup_next = 0;
    bool startup_armed = false;
    long long startup_started_ms = 0;
    long long startup_last_send_ms = 0;
    // 后续行等待累计（仅 UI 线程）：非拦截等待与命中交互提示
    // 暂停分开计时（口径见 sshcore::DecideStartupNextLine）；
    // *_since_ms 为当前段起点，0 = 不在该段。暂停 Toast 每行
    // 至多一次，发送下一行时重置。
    long long startup_wait_since_ms = 0;
    long long startup_wait_total_ms = 0;
    long long startup_blocked_since_ms = 0;
    long long startup_blocked_total_ms = 0;
    bool startup_pause_notified = false;
    std::atomic<long long> last_output_ms{0};
    std::atomic<bool> saw_output{false};
    std::mutex tail_mu;
    std::string output_tail;  // 最近 4KB，仅提示符判定，不落日志
    int cols = 100;
    int rows = 30;
  };

  struct DeferredAction {
    enum class Kind { UploadPick, DownloadPick, IdentityPick, AccountLogin,
                    AccountLogoutDone, SftpUploadPick,
                    SftpDownloadPick, SftpLocalPick, LogSave,
                    WindowDrag } kind;
    std::string host_id;
    std::string remote_path;   // SFTP: 远端目录/文件路径
    long long total_size = 0;  // SftpDownloadPick: 远端大小
    bool resume = false;
    std::string remote_mtime;  // SftpDownloadPick: 续传比对
    bool overwrite_confirmed = false;
    std::string text;  // LogSave: 会话日志文本（上限见消息处理）
  };

  // 对标轮后台小任务（测试连接/密钥生成/指纹移除）结果：后台线程
  // 只算不碰 UI，整条 JSON 经 kMsgBenchDone 回 UI 线程 PushJson。
  struct BenchResult {
    std::wstring json;
  };
  // 后台线程只捕获 hwnd + alive 守卫（不捕获 this）：关窗后
  // alive 置 false，迟到结果直接丢弃，不碰已销毁的 Impl。
  static void PostBenchTo(HWND hwnd, const std::shared_ptr<bool>& alive,
                          std::wstring json) {
    if (!hwnd || !alive || !*alive) return;
    auto* heap = new BenchResult{std::move(json)};
    if (!PostMessageW(hwnd, kMsgBenchDone, 0,
                      reinterpret_cast<LPARAM>(heap))) {
      delete heap;
    }
  }

  SshTerminalWindow* owner = nullptr;
  HWND host = nullptr;
  void* controller = nullptr;  // ICoreWebView2Controller*
  void* webview = nullptr;     // ICoreWebView2*
  bool web_creating = false;
  bool web_ready = false;
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);
  int64_t msg_token = 0;
  int64_t drop_token = 0;

  SshHostStore store;
  std::string theme_id = "obsidian";
  std::string ui_theme = "mica";
  std::wstring ssh_exe;
  std::wstring scp_exe;
  std::wstring sftp_exe;
  // SFTP 文件面板：管理器 + 当前面板主机/目录（拖放上传目标）。
  SftpManager sftp;
  int next_sftp_job_id = 1;
  int latest_sftp_list_job_id = 0;
  std::string sftp_panel_host_id;
  std::string sftp_panel_dir;
  std::map<int, std::shared_ptr<Session>> sessions;
  int next_session_id = 1;
  bool quitting = false;
  bool fullscreen = false;
  WINDOWPLACEMENT pre_fs_wp{sizeof(WINDOWPLACEMENT)};
  LONG_PTR pre_fs_style = 0;

  // --- 页面推送 ---
  void PushJson(const std::wstring& json) {
    if (!webview || !web_ready) return;
    const std::wstring script = L"window.__deskterm&&window.__deskterm("
                                L"JSON.parse(\"" +
                                EscapeJsStringLiteral(json) + L"\"))";
    static_cast<ICoreWebView2*>(webview)->ExecuteScript(script.c_str(),
                                                        nullptr);
  }
  void PushToast(const std::wstring& message) {
    PushJson(L"{\"type\":\"toast\",\"message\":" + JsonStrW(message) + L"}");
  }
  void ToggleFullscreen() {
    if (!owner->hwnd_) return;
    if (!fullscreen) {
      pre_fs_wp.length = sizeof(pre_fs_wp);
      GetWindowPlacement(owner->hwnd_, &pre_fs_wp);
      pre_fs_style = GetWindowLongPtrW(owner->hwnd_, GWL_STYLE);
      HMONITOR mon = MonitorFromWindow(owner->hwnd_, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{sizeof(mi)};
      if (mon && GetMonitorInfoW(mon, &mi)) {
        fullscreen = true;
        // 同步清除 WS_MAXIMIZE，避免全屏态 IsZoomed() 为真导致 WM_NCCALCSIZE
        // 误切边或在退出全屏后保留错误的最大化工作区。
        SetWindowLongPtrW(
            owner->hwnd_, GWL_STYLE,
            (pre_fs_style & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP);
        SetWindowPos(owner->hwnd_, HWND_TOP, mi.rcMonitor.left,
                     mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
      }
    } else {
      fullscreen = false;
      // 先还原不含 WS_MAXIMIZE 的基础窗口样式，再交由 SetWindowPlacement 按
      // pre_fs_wp.showCmd 干净恢复正常/最大化几何。
      SetWindowLongPtrW(owner->hwnd_, GWL_STYLE, pre_fs_style & ~WS_MAXIMIZE);
      SetWindowPlacement(owner->hwnd_, &pre_fs_wp);
      SetWindowPos(owner->hwnd_, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                       SWP_FRAMECHANGED);
    }
    ResizeWebView();
    PushJson(std::wstring(L"{\"type\":\"window_state\",\"maximized\":") +
             ((!fullscreen && IsZoomed(owner->hwnd_)) ? L"true" : L"false") +
             L",\"fullscreen\":" + (fullscreen ? L"true" : L"false") + L"}");
  }

  void PushState() {
    // 固定按主机库顺序推送（用户可自行拖拽排序，绝不按最近连接时间来回跳动）。
    const std::vector<sshcore::SshHost>& hosts = store.data.hosts;
    std::wstring json = L"{\"type\":\"state\",\"lang\":" +
                        JsonStr(CurrentLang()) + L",\"hosts\":[";
    bool first = true;
    for (const sshcore::SshHost& h : hosts) {
      if (!first) json += L",";
      first = false;
      json += L"{\"id\":" + JsonStr(h.id);
      json += L",\"name\":" + JsonStr(h.name);
      json += L",\"host\":" + JsonStr(h.host);
      json += L",\"port\":" + std::to_wstring(h.port);
      json += L",\"user\":" + JsonStr(h.user);
      json += L",\"auth_mode\":" + JsonStr(h.auth_mode);
      json += L",\"password\":" + JsonStr(h.password);
      json += L",\"identity_file\":" + JsonStr(h.identity_file);
      json += L",\"jump\":" + JsonStr(h.jump);
      json += L",\"local_forwards\":" + JsonStr(h.local_forwards);
      json += L",\"remote_forwards\":" + JsonStr(h.remote_forwards);
      json += L",\"group\":" + JsonStr(h.group);
      json += L",\"favorite\":";
      json += h.favorite ? L"true" : L"false";
      json += L",\"tags\":" + JsonStr(h.tags);
      json += L",\"dynamic_forwards\":" + JsonStr(h.dynamic_forwards);
      json += L",\"keepalive\":" + JsonStr(h.keepalive);
      json += L",\"auto_reconnect\":";
      json += h.auto_reconnect ? L"true" : L"false";
      json += L",\"agent_forward\":";
      json += h.agent_forward ? L"true" : L"false";
      json += L",\"upload_dir\":" + JsonStr(h.upload_dir);
      json += L",\"note\":" + JsonStr(h.note);
      json += L",\"startup_commands\":" + JsonStr(h.startup_commands);
      json += L",\"startup_enabled\":";
      json += h.startup_enabled ? L"true" : L"false";
      json += L",\"last_connected\":" + std::to_wstring(h.last_connected);
      json += L"}";
    }
    json += L"],\"commands\":[";
    first = true;
    for (const sshcore::CommonCommand& c : store.data.commands) {
      if (!first) json += L",";
      first = false;
      json += L"{\"id\":" + JsonStr(c.id) +
              L",\"name\":" + JsonStr(c.name) +
              L",\"command\":" + JsonStr(c.command) + L"}";
    }
    json += L"],\"settings\":{\"preset\":";
    json += JsonStr(sshcore::EffectiveTermPreset(store.data.settings));
    json += L",\"font_family\":";
    json += JsonStr(store.data.settings.font_family);
    json += L",\"font_size\":" +
            std::to_wstring(store.data.settings.font_size);
    json += L"},\"env\":{";
    json += L"\"ssh_found\":";
    json += ssh_exe.empty() ? L"false" : L"true";
    json += L",\"conpty_ok\":";
    json += ConPty().Available() ? L"true" : L"false";
    json += L",\"store_ok\":";
    json += store.LoadedOk() ? L"true" : L"false";
    json += L",\"store_recovered\":";
    json += store.RecoveredFromBak() ? L"true" : L"false";
    json += L"}}";
    PushJson(json);
  }

  // --- 私钥同步控制器 ---
  // 长耗时操作（Argon2id 约 1.25s + 网络）全在后台线程串行执行，
  // 结果经 kMsgSyncDone 回 UI 线程更新页面；UI 线程只读引擎快照
  // 缓存（SshSyncUiSnapshot 非阻塞），不卡界面。同步口令仅驻内存
  // （引擎内），锁定/登出/换号/退出清零，不落盘、不进日志。
  struct SyncOp {
    enum class Kind {
      Tick, Unlock, SyncNow, PullNow,
      Resolve, ChangePassphrase, Lock, Recheck, AccountChanged
    } kind = Kind::Tick;
    std::string account;  // 入队时登录账号（空=已登出），执行前对账
    std::string passphrase;  // Unlock/ChangePassphrase 用后清零
    bool pull_after = false;    // Unlock 后拉取恢复
    bool confirmed = false;     // 口令二次确认已填 / 拉取覆盖已确认
    bool manual = false;        // 用户手动触发（结果 toast/弹窗）
    bool key_restore = false;   // 连接前缺失私钥触发的云端恢复
    sshsync::ConflictStrategy strategy = sshsync::ConflictStrategy::Merge;
  };
  struct SyncDone {
    SyncOp::Kind kind = SyncOp::Kind::Tick;
    sshsync::SyncError error = sshsync::SyncError::Ok;
    bool manual = false;
    bool need_confirm = false;  // 首次设置口令需二次确认
    bool pull_after = false;
    bool key_restore = false;
    std::string account;  // 入队时账号（AccountChanged 去重 toast 用）
  };

  std::thread sync_thread;
  std::mutex sync_mu;
  std::condition_variable sync_cv;
  std::deque<SyncOp> sync_queue;
  bool sync_stop = false;   // sync_mu 保护
  bool sync_busy = false;   // sync_mu 保护（后台操作执行中）
  // sync_mu 保护：当前执行中的操作类别（sync_busy 时有效），
  // 供编辑守卫分级（见 SyncBusyBlockingLocalEdit）。
  SyncOp::Kind sync_current_kind = SyncOp::Kind::Tick;
  bool sync_verified = false;  // 本次解锁后已成功与云端核对（UI 线程）
  // 连接时发现私钥文件缺失、已触发云端恢复：恢复成功后自动
  // 重新连接该主机（UI 线程字段，OnSyncDone 消费）。
  std::string pending_restore_host_id;
  int pending_restore_cols = 0;
  int pending_restore_rows = 0;
  bool sync_unlock_prompted = false;  // 同步口令待输入引导只弹一次/会话
  // 被动换号/登录已即时 toast 的账号队列（UI 线程）：其
  // AccountChanged 完成时不再叠一条 reconfirm toast 覆盖账号名，
  // 重新确认引导仍在「账号与同步」状态行呈现。
  std::deque<std::string> sync_account_notice_pending;
  std::string sync_last_pushed_state;  // 避免 Tick 每秒重复推页面
  std::string sync_last_revision;      // 记录已推送的云端版本，防 Tick 重复读盘
  uint64_t sync_last_event_seq = 0;    // 记录已消费的引擎事件序号，防旧 message 刷屏
  uint64_t sync_last_apply_seq = 0;    // 记录已重载的引擎落盘序号，两阶段落盘必重载
  // token 账号绑定：同步进行中主程序换号/登出时，传输层取不到
  // token 而安全失败，绝不把旧账号数据传进新账号。期望账号只在
  // 空闲时更新（RefreshLoginState），与 provider 共享所有权。
  struct ExpectedLogin {
    std::mutex mu;
    std::string login;
  };
  std::shared_ptr<ExpectedLogin> sync_expected_login =
      std::make_shared<ExpectedLogin>();
  bool sync_logged_in = false;
  std::string sync_login;
  std::string sync_api_base;  // 启动定格的 api_base，变化时重配传输
  // 测试连接单飞（shared_ptr：后台线程持有，窗口先关也不 UAF）
  std::shared_ptr<std::atomic<bool>> test_connection_busy =
      std::make_shared<std::atomic<bool>>(false);
  std::string sync_token_hash;  // 只存哈希判登录态变化，不留 token

  bool SyncBusy() {
    std::lock_guard<std::mutex> lock(sync_mu);
    return sync_busy || !sync_queue.empty();
  }

  // 编辑守卫分级：会改本地库（拉取/合并落盘、解锁后核对可能
  // 应用远端、换口令重加密上传、Tick 自动拉取/托管落盘）的
  // 操作拦本地编辑；AccountChanged（账号对账）/Lock（清口令）/
  // Recheck（空操作）不拦。Tick 只在 dirty/待核对时入队且
  // 执行短暂，拦保存防与自动拉取竞态覆盖。排队中的同类操作
  // 同样拦（编辑保存后紧接着被拉取覆盖的风险与执行中相同）。
  bool SyncBusyBlockingLocalEdit() {
    auto blocks = [](SyncOp::Kind kind) {
      switch (kind) {
        case SyncOp::Kind::Unlock:
        case SyncOp::Kind::SyncNow:
        case SyncOp::Kind::PullNow:
        case SyncOp::Kind::Resolve:
        case SyncOp::Kind::ChangePassphrase:
        // Tick 自动拉取/托管落盘与本地编辑竞态：Tick 只在
        // dirty/待核对时入队，执行期拦保存/删除，防内存旧库
        // 覆盖刚应用的远端（或反之）。
        case SyncOp::Kind::Tick:
          return true;
        case SyncOp::Kind::Lock:
        case SyncOp::Kind::Recheck:
        case SyncOp::Kind::AccountChanged:
          return false;
      }
      return false;
    };
    std::lock_guard<std::mutex> lock(sync_mu);
    if (sync_busy && blocks(sync_current_kind)) return true;
    for (const SyncOp& queued : sync_queue) {
      if (blocks(queued.kind)) return true;
    }
    return false;
  }

  // 冲突待选期间禁止编辑：Resolve 用冲突时采集的快照，期间
  // 编辑会被静默覆盖（P0）。先解决冲突再编辑。
  bool SyncConflictPending() {
    return sshsync::SshSyncUiSnapshot().state ==
           sshsync::SyncState::Conflict;
  }

  long long last_login_refresh_ms = 0;
  // 登录态刷新：VaultHttp* 每次读会话文件 + DPAPI 解密，1s tick
  // 全量刷新是空闲 IO/CPU 浪费。tick 路径 4s 缓存（换号检测
  // 延迟 ≤4s，同步防抖本身 5s）；登录/登出/同步消息等显式
  // 调用 force 立即刷新。
  void RefreshLoginState(bool* changed, bool* account_switched,
                         bool* token_changed, bool force = true) {
    const long long now = NowMs();
    if (!force && now - last_login_refresh_ms < 4000) {
      *changed = *account_switched = *token_changed = false;
      return;
    }
    last_login_refresh_ms = now;
    std::wstring snap_login;
    std::string token;
    const bool logged_in = VaultHttpSessionSnapshot(&snap_login, &token);
    const std::string hash =
        token.empty() ? std::string() : sshsync::Sha256Hex(token);
    sshsync::SecureWipe(&token);
    const std::string login =
        logged_in ? NarrowUtf8(snap_login) : std::string();
    if (!SyncBusy()) {
      std::lock_guard<std::mutex> lock(sync_expected_login->mu);
      sync_expected_login->login = login;
    }
    *changed = logged_in != sync_logged_in || login != sync_login;
    *account_switched = sync_logged_in && logged_in &&
                        !sync_login.empty() && login != sync_login;
    *token_changed = logged_in && hash != sync_token_hash;
    sync_logged_in = logged_in;
    sync_login = login;
    sync_token_hash = hash;
  }

  // 进程启动时配置一次：base URL 与登录账号同源（vault 会话），
  // token 每次请求现取，登出/换号自动跟随，不重复 Configure
  // （重建引擎会清驻内存口令）。
  void InitSync() {
    // 先读当前登录账号再配置引擎：持久化状态绑的是旧账号（或
    // 老文件无 account）时启动即重置并要求重新确认。
    bool changed = false, switched = false, token_changed = false;
    RefreshLoginState(&changed, &switched, &token_changed);
    sshsync::UiConfig cfg;
    cfg.base_url = NarrowUtf8(VaultHttpGetApiBase());
    sync_api_base = cfg.base_url;
    cfg.account_known = true;
    cfg.account = sync_login;
    std::shared_ptr<ExpectedLogin> expected = sync_expected_login;
    cfg.token_provider = [expected] {
      std::string login;
      {
        std::lock_guard<std::mutex> lock(expected->mu);
        login = expected->login;
      }
      std::wstring snap_login;
      std::string snap_token;
      if (!VaultHttpSessionSnapshot(&snap_login, &snap_token) ||
          NarrowUtf8(snap_login) != login) {
        sshsync::SecureWipe(&snap_token);
        return std::string();  // 未登录/已换号：宁可失败不串号
      }
      return snap_token;
    };
    sshsync::SshSyncUiConfigure(cfg);
    sync_thread = std::thread([this] { SyncWorkerLoop(); });
    if (sshsync::SshSyncUiSnapshot().needs_reconfirm && sync_logged_in) {
      // 老文件/换号待重新确认：走一遍账号对账完成通知，引导
      // 用户打开同步弹窗确认（页面未就绪时弹窗状态行仍有引导）。
      SyncOp op;
      op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(op));
    }
    if (owner->hwnd_) SetTimer(owner->hwnd_, kSyncTimerId, 1000, nullptr);
  }

  // 退出路径：等后台操作收尾（最长为网络超时量级）后清零口令。
  // 调用方须先经用户确认（关窗确认文案会说明）。
  void StopSync() {
    {
      std::lock_guard<std::mutex> lock(sync_mu);
      if (sync_stop) return;
      sync_stop = true;
      for (SyncOp& op : sync_queue) sshsync::SecureWipe(&op.passphrase);
      sync_queue.clear();
    }
    sync_cv.notify_all();
    if (sync_thread.joinable()) sync_thread.join();
    sshsync::SshSyncUiLock();
  }

  void EnqueueSyncOp(SyncOp op) {
    const bool manual = op.manual;
    op.account = sync_login;  // UI 线程入队，账号以入队时刻为准
    {
      std::lock_guard<std::mutex> lock(sync_mu);
      if (sync_stop) {
        sshsync::SecureWipe(&op.passphrase);
        return;
      }
      if (op.kind == SyncOp::Kind::Tick) {
        for (const SyncOp& queued : sync_queue) {
          if (queued.kind == SyncOp::Kind::Tick) return;  // 合并
        }
      }
      sync_queue.push_back(std::move(op));
    }
    sync_cv.notify_one();
    // 手动操作立即刷新 busy 态；Tick 每秒入队不推页面，
    // 完成时由 OnSyncDone 按状态变化决定是否推送。
    if (manual) PushSyncStatus();
  }

  void SyncWorkerLoop() {
    while (true) {
      SyncOp op;
      {
        std::unique_lock<std::mutex> lock(sync_mu);
        sync_cv.wait(lock, [this] { return sync_stop || !sync_queue.empty(); });
        if (sync_queue.empty()) {
          if (sync_stop) return;
          continue;
        }
        op = std::move(sync_queue.front());
        sync_queue.pop_front();
        sync_busy = true;
        sync_current_kind = op.kind;
      }
      SyncDone* done = new SyncDone{};
      done->kind = op.kind;
      done->manual = op.manual;
      done->pull_after = op.pull_after;
      done->key_restore = op.key_restore;
      done->account = op.account;
      done->error = ExecuteSyncOp(&op, &done->need_confirm);
      sshsync::SecureWipe(&op.passphrase);
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        sync_busy = false;
      }
      if (!owner->hwnd_ ||
          !PostMessageW(owner->hwnd_, kMsgSyncDone, 0,
                        reinterpret_cast<LPARAM>(done))) {
        delete done;  // 窗口已关，结果丢弃（状态已落引擎快照）
      }
    }
  }

  // 后台线程执行：所有 SshSyncUi* 长耗时接口只在这里调用。
  sshsync::SyncError ExecuteSyncOp(SyncOp* op, bool* need_confirm) {
    using Kind = SyncOp::Kind;
    const long long now = WallNowMs();
    // 每个操作前先与入队时账号对账：换号在此重置旧状态、关
    // 自动同步、清口令并置待重新确认，后续操作被引擎门禁拦下，
    // 旧账号的 vv/dirty 绝不带进新账号。登出只清口令。
    sshsync::SshSyncUiSetAccount(op->account);
    switch (op->kind) {
      case Kind::AccountChanged:
        return sshsync::SyncError::Ok;  // 对账已在上方完成
      case Kind::Tick:
        return sshsync::SshSyncUiTick(now);
      case Kind::Unlock: {
        bool remote_exists = false;
        const sshsync::SyncError verify =
            sshsync::SshSyncUiVerifyPassphrase(op->passphrase,
                                               &remote_exists);
        if (verify != sshsync::SyncError::Ok) return verify;
        if (!remote_exists && !op->confirmed) {
          // 云端无数据 = 首次设置新口令，必须二次确认防打错字
          // 把错口令加密的包传上云。
          *need_confirm = true;
          return sshsync::SyncError::Locked;
        }
        const sshsync::SyncError unlock =
            sshsync::SshSyncUiUnlock(op->passphrase);
        if (unlock != sshsync::SyncError::Ok) return unlock;
        // 无同步开关：Unlock 已绑定账号并开启自动同步。
        if (op->pull_after) return sshsync::SshSyncUiPullNow(now);
        if (sshsync::SshSyncUiSnapshot().enabled) {
          return sshsync::SshSyncUiSyncNow(now);
        }
        return sshsync::SyncError::Ok;  // 仅解锁（为拉取恢复做准备）
      }
      case Kind::SyncNow:
        return sshsync::SshSyncUiSyncNow(now);
      case Kind::PullNow:
        return sshsync::SshSyncUiPullNow(now);
      case Kind::Resolve:
        return sshsync::SshSyncUiResolveConflict(op->strategy, now);
      case Kind::ChangePassphrase:
        return sshsync::SshSyncUiChangePassphrase(op->passphrase, now);
      case Kind::Lock:
        sshsync::SshSyncUiLock();
        return sshsync::SyncError::Ok;
      case Kind::Recheck:
        return sshsync::SyncError::Ok;
    }
    return sshsync::SyncError::Ok;
  }

  // 引擎状态机 → 徽标/弹窗状态（不谎报已同步：解锁后未经云端
  // 核对的 Synced 只显示待同步；关闭时徽标隐藏，入口是「同步」钮）。
  std::string SyncUiStateName(const sshsync::UiSnapshot& snap,
                              bool busy) const {
    // 未登录不显示在线状态：曾登录已退出（enabled 持久 true、
    // 口令已清、引擎 Locked）也不亮徽标，本地仅本机。
    if (!sync_logged_in) return "none";
    if (busy) return "syncing";
    if (!snap.enabled) {
      return snap.state == sshsync::SyncState::Conflict ? "conflict"
                                                         : "none";
    }
    switch (snap.state) {
      case sshsync::SyncState::Disabled: return "none";
      case sshsync::SyncState::Locked: return "locked";
      case sshsync::SyncState::Synced:
        return sync_verified ? "synced" : "pending";
      case sshsync::SyncState::Pending: return "pending";
      case sshsync::SyncState::Syncing: return "syncing";
      case sshsync::SyncState::Conflict: return "conflict";
      case sshsync::SyncState::Failed: return "failed";
    }
    return "none";
  }

  void PushSyncStatus(bool need_confirm = false,
                      const std::wstring& message_override = L"") {
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    const bool busy = SyncBusy() || snap.busy;
    // 401 过期（C）：页面据此把登录按钮改「重新登录」并显示，
    // 即使 token 还在（logged_in 仍 true）。
    const bool auth_expired =
        snap.last_error == sshsync::SyncError::Unauthorized &&
        snap.state == sshsync::SyncState::Failed;
    std::wstring message = message_override;
    if (message.empty() && !snap.message.empty()) {
      message = WidenUtf8(snap.message);
    }
    if (auth_expired) {
      message = L"登录已失效，自动重试已停止。请点「登录」重新"
                L"登录账号后，再点「重新检测」。";
    }
    if (!sync_logged_in) {
      // 未登录不带同步 message：同步段整段隐藏，状态行/徽标
      // detail 不出现在线文案（auth_expired 仅驱动重新登录钮）。
      message.clear();
    }
    if (snap.needs_reconfirm && sync_logged_in &&
        message_override.empty()) {
      // 换号/老文件待重新确认：弹窗状态行明确引导，自动同步
      // 开关已关、不会自动上传，确认后才绑定当前账号。
      message = Tr("ssh_sync_reconfirm_msg");
    }
    sync_last_pushed_state = SyncUiStateName(snap, busy);
    std::wstring json = L"{\"type\":\"sync_status\",\"state\":";
    json += JsonStr(sync_last_pushed_state);
    json += L",\"enabled\":";
    json += snap.enabled ? L"true" : L"false";
    json += L",\"unlocked\":";
    json += snap.unlocked ? L"true" : L"false";
    json += L",\"dirty\":";
    json += snap.dirty ? L"true" : L"false";
    json += L",\"busy\":";
    json += busy ? L"true" : L"false";
    json += L",\"verified\":";
    json += sync_verified ? L"true" : L"false";
    json += L",\"logged_in\":";
    json += sync_logged_in ? L"true" : L"false";
    json += L",\"login\":" + JsonStr(sync_login);
    json += L",\"need_confirm\":";
    json += need_confirm ? L"true" : L"false";
    json += L",\"auth_expired\":";
    json += auth_expired ? L"true" : L"false";
    json += L",\"needs_reconfirm\":";
    json += snap.needs_reconfirm ? L"true" : L"false";
    json += L",\"key_backup_count\":" +
            std::to_wstring(snap.key_backup_count);
    json += L",\"migrated_auto_sync\":";
    json += snap.migrated_auto_sync ? L"true" : L"false";
    json += L",\"message\":" + JsonStrW(message);
    json += L"}";
    PushJson(json);
    // 兼容既有徽标挂点消息（setSyncState）。
    PushJson(L"{\"type\":\"sync_state\",\"state\":" +
             JsonStr(sync_last_pushed_state) +
             L",\"detail\":" + JsonStrW(message) + L"}");
  }

  // 登录态观察统一入口：共享会话广播（force 立即刷新）与
  // 1 秒 tick 轮询（4s 缓存兜底）共用。只处理「别处发起」的
  // 变化——本进程登录/登出走各自路径 force 刷新并 toast，广播
  // 按 wParam=PID 在窗口层忽略，不会重复提示。同账号 token
  // 轮换不 toast（仅 401 失败态恢复一次同步，见下）。
  // 返回 true = 本轮已处理登出/换号/恢复同步，tick 不再入队。
  // 广播伪造缓解：会话指纹（login+token 哈希+会话世代+
  // api_base）未变的广播直接 no-op——伪造/重复广播不能反复
  // 触发对账、toast 与状态推送。真实变化必改指纹。
  std::string last_login_fingerprint_;
  bool login_fingerprint_valid_ = false;
  bool ObserveLoginState(bool force) {
    bool changed = false, switched = false, token_changed = false;
    const bool was_logged_in = sync_logged_in;
    const long long refresh_before = last_login_refresh_ms;
    RefreshLoginState(&changed, &switched, &token_changed, force);
    // api_base 启动定格修复：广播/刷新时检测变化，重配传输层
    // 并走换源对账（needs_reconfirm，不静默往新地址同步）。
    // 只在登录态真刷新时读（4s 缓存），不每秒读会话文件。
    std::string api_base = sync_api_base;
    if (force || last_login_refresh_ms != refresh_before) {
      api_base = NarrowUtf8(VaultHttpGetApiBase());
      if (!api_base.empty() && api_base != sync_api_base) {
        sync_api_base = api_base;
        bool deferred = false;
        if (sshsync::SshSyncUiReconfigureBaseUrl(api_base, &deferred)) {
          PushToast(sshsync::SshSyncUiSnapshot().needs_reconfirm
                        ? L"同步服务地址已变更，已暂停自动同步，"  // i18n-exempt: deskterm status, no Tr key in this round
                          L"请在「账号与同步」中重新确认。"  // i18n-exempt: deskterm status, no Tr key in this round
                        : L"同步服务地址已更新，已切换到新地址继续同步。");  // i18n-exempt: deskterm status
          PushSyncStatus();
        } else if (deferred) {
          PushToast(L"同步服务地址已变更，将在当前同步完成后生效，"  // i18n-exempt: deskterm status, no Tr key in this round
                    L"请在「账号与同步」中确认。");  // i18n-exempt: deskterm status, no Tr key in this round
          PushSyncStatus();
        }
      }
    }
    const std::string fingerprint =
        sync_login + "|" + sync_token_hash + "|" +
        std::to_string(VaultHttpSessionGeneration()) + "|" + api_base;
    if (force && login_fingerprint_valid_ &&
        fingerprint == last_login_fingerprint_ && !changed &&
        !switched && !token_changed) {
      return true;  // 文件未变：广播 no-op，不重复对账/推送
    }
    last_login_fingerprint_ = fingerprint;
    login_fingerprint_valid_ = true;
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    if (switched || (was_logged_in && !sync_logged_in)) {
      // 换号：后台对账重置旧账号状态、关自动同步、清口令并置
      // 待重新确认；登出：只清口令，绑定状态保留，同账号再
      // 登录可续传。同步口令未输入也要对账——状态重置与口令
      // 无关。感知登出/换号必 toast 一句：登出区分口令是否
      // 已清除，换号带新账号名。
      sync_verified = false;
      SyncOp op;
      op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(op));
      if (!sync_logged_in) {
        PushToast(Tr(snap.unlocked
                         ? "toast_ssh_logged_out_pass_cleared"
                         : "toast_ssh_logged_out"));
      } else if (!sync_login.empty()) {
        sync_account_notice_pending.push_back(sync_login);
        PushToast(TrFmt("toast_ssh_account_switched_to",
                        WidenUtf8(sync_login)));
      } else {
        sync_account_notice_pending.push_back(sync_login);
        PushToast(Tr("toast_ssh_account_switched"));
      }
      PushSyncStatus();
      return true;
    }
    if (changed) {
      // 别处登录（登出后重新登录，可能是另一个账号）：先对账
      // 再谈恢复，绑的是旧账号时重置并要求重新确认，不自动
      // 上传。账号按钮/账号段经 PushSyncStatus 即时翻转，
      // toast 带账号名。
      SyncOp op;
      op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(op));
      sync_account_notice_pending.push_back(sync_login);
      PushToast(sync_login.empty()
                    ? Tr("toast_ssh_logged_in_plain")
                    : TrFmt("toast_ssh_logged_in_as",
                            WidenUtf8(sync_login)));
      PushSyncStatus();
    }
    if (token_changed && sync_logged_in && snap.enabled && snap.unlocked &&
        snap.state == sshsync::SyncState::Failed &&
        snap.last_error == sshsync::SyncError::Unauthorized) {
      SyncOp op;
      op.kind = SyncOp::Kind::SyncNow;  // 重新登录后自动恢复一次
      EnqueueSyncOp(std::move(op));
      return true;
    }
    return false;
  }

  // 共享会话广播（DeskTidy/DeskNote 登录/登出/换号）：force
  // 刷新 + 对账 + 推状态，不等 tick 轮询。重复投递（消息窗
  // 转发 + 终端窗直达）幂等：第二次 changed=false 只推状态。
  void OnSharedSessionChanged() {
    if (!ObserveLoginState(/*force=*/true)) {
      PushSyncStatus();
    }
  }

  // 1 秒定时器：登录态轮询兜底（广播丢失/发送方完整性级别
  // 更高时最长约 5s 感知）+ 离线队列/防抖 Tick（仅待同步时
  // 入队，失败/冲突不自动重试——401 停重试等重新登录，冲突
  // 等用户选择）。
  void OnSyncTimer() {
    // 1 秒巡检输出背压：若前端 output_ack 丢失导致 out_in_flight>=8 停滞
    // 超 5 秒，主动唤醒 DrainOutput 自愈，防止终端永久卡死。
    const long long now_ms = NowMs();
    for (const auto& kv : sessions) {
      const std::shared_ptr<Session>& s = kv.second;
      if (s && s->out_in_flight >= 8 && !s->out_queue.empty() &&
          now_ms - s->out_last_ack_ms >= 5000) {
        DrainOutput(kv.first);
      }
    }
    if (ObserveLoginState(/*force=*/false)) return;
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    // 自动同步开但同步口令待输入（重启后口令不在内存）：引导
    // 一次输入，输入后引擎先查云端新版再上传，下次打开优先
    // 读云端私钥。
    if (snap.enabled && !snap.unlocked && sync_logged_in &&
        !sync_unlock_prompted) {
      sync_unlock_prompted = true;
      PushJson(L"{\"type\":\"key_sync_notice\",\"action\":\"need_unlock\"}");
    }
    if (snap.unlocked) sync_unlock_prompted = false;
    if (snap.enabled && snap.unlocked &&
        (snap.dirty || snap.cloud_check_pending) &&
        snap.state != sshsync::SyncState::Failed &&
        snap.state != sshsync::SyncState::Conflict) {
      SyncOp op;
      op.kind = SyncOp::Kind::Tick;
      EnqueueSyncOp(std::move(op));
    }
  }

  // 后台操作完成回 UI 线程：更新已核对标记、必要时重载主机库
  // （拉取/合并已写盘，内存旧数据不能再覆盖恢复结果）、反馈。
  void OnSyncDone(SyncDone* done) {
    std::unique_ptr<SyncDone> guard(done);
    if (!SyncBusy()) {
      // 后台任务完成后补刷期望登录账号，防 SyncBusy 期间换号广播滞后导致后续同步误拒。
      std::lock_guard<std::mutex> lock(sync_expected_login->mu);
      sync_expected_login->login = sync_login;
    }
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    using Kind = SyncOp::Kind;
    const bool ok = done->error == sshsync::SyncError::Ok;
    if (ok && (done->kind == Kind::SyncNow || done->kind == Kind::PullNow ||
               done->kind == Kind::Resolve ||
               done->kind == Kind::ChangePassphrase ||
               (done->kind == Kind::Unlock && snap.enabled) ||
               (done->kind == Kind::Tick && !snap.dirty &&
                snap.state == sshsync::SyncState::Synced))) {
      sync_verified = true;
    }
    if (done->kind == Kind::Lock ||
        done->kind == Kind::AccountChanged || snap.needs_reconfirm ||
        !snap.unlocked) {
      sync_verified = false;
    }
    if (done->kind == Kind::AccountChanged) {
      bool announced = false;
      if (!sync_account_notice_pending.empty() &&
          sync_account_notice_pending.front() == done->account) {
        sync_account_notice_pending.pop_front();
        announced = true;
      }
      if (snap.needs_reconfirm && sync_logged_in && !announced) {
        PushToast(Tr("toast_ssh_account_switched"));
      }
      PushSyncStatus();
      return;
    }
    const std::string cur_ui_state = SyncUiStateName(snap, SyncBusy());
    const bool rev_changed = snap.base_revision != sync_last_revision;
    const bool event_changed = snap.event_seq != sync_last_event_seq;
    const bool disk_applied = snap.disk_apply_seq != sync_last_apply_seq;
    const bool has_new_message = event_changed && !snap.message.empty();
    if (done->kind == Kind::Tick && ok &&
        cur_ui_state == sync_last_pushed_state && !rev_changed &&
        !has_new_message && !disk_applied) {
      sync_last_event_seq = snap.event_seq;
      return;  // 防抖/退避未到期且状态与云端版本未变，不每秒重读磁盘或推页面
    }
    sync_last_revision = snap.base_revision;
    sync_last_event_seq = snap.event_seq;
    sync_last_apply_seq = snap.disk_apply_seq;
    const bool may_have_applied =
        done->kind == Kind::PullNow || done->kind == Kind::Resolve ||
        done->kind == Kind::SyncNow ||
        done->kind == Kind::Unlock || done->kind == Kind::ChangePassphrase ||
        (done->kind == Kind::Tick && (rev_changed || has_new_message));
    // 只要引擎实际写过盘（哪怕第二阶段上传失败），就必须无条件重载磁盘库，
    // 防止 UI 旧内存副本后续覆盖刚刚合并/拉取的新数据并抹除云端。
    if (disk_applied ||
        (may_have_applied &&
         (ok || done->error == sshsync::SyncError::Conflict))) {
      store.Load();
      PushState();
    }
    if (!pending_restore_host_id.empty() && done->key_restore) {
      // 连接前预检触发的私钥云端恢复完成：成功自动重连
      // （after_restore 防恢复后仍缺失时无限重试），失败明示。
      const std::string host_id = pending_restore_host_id;
      const int cols = pending_restore_cols;
      const int rows = pending_restore_rows;
      pending_restore_host_id.clear();
      PushSyncStatus();
      if (ok) {
        PushToast(Tr("ssh_key_restored_connecting"));
        ConnectHost(host_id, cols, rows, /*after_restore=*/true);
      } else if (done->error == sshsync::SyncError::Conflict) {
        PushToast(Tr("ssh_key_restore_conflict"));
      } else {
        PushToast(TrFmt("ssh_key_restore_failed",
                        snap.message.empty()
                            ? Tr("ssh_key_restore_retry")
                            : WidenUtf8(snap.message)));
      }
      return;
    }
    if (done->need_confirm) {
      PushSyncStatus(true,
                     L"云端暂无同步数据，这将是首次设置的同步口令。"  // i18n-exempt: deskterm status, no Tr key in this round
                     L"请在「再次输入」里重复一遍确认无误。");  // i18n-exempt: deskterm status, no Tr key in this round
      return;
    }
    if (done->manual) {
      if (done->error == sshsync::SyncError::Conflict) {
        PushToast(L"本地与云端都有修改，已保留两份，请在同步弹窗中"
                  L"选择合并方式。");
      } else if (!ok) {
        PushToast(WidenUtf8(snap.message.empty()
                                ? "同步失败，请稍后重试"
                                : snap.message));
      } else {
        switch (done->kind) {
          case Kind::Unlock:
            PushToast(done->pull_after
                          ? L"已从云端恢复主机与私钥。"
                          : snap.needs_reconfirm
                                ? Tr("toast_ssh_reconfirm_done")
                                : Tr("toast_ssh_unlock_auto"));
            break;
          case Kind::SyncNow:
            PushToast(L"同步完成。");
            break;
          case Kind::PullNow:
            PushToast(L"已从云端恢复主机与私钥。");
            break;
          case Kind::Resolve:
            PushToast(L"冲突已解决并同步。");
            break;
          case Kind::ChangePassphrase:
            PushToast(L"同步口令已更换并重新加密上传。");
            break;
          case Kind::Lock:
            PushToast(L"已锁定，同步口令已从内存清除。");
            break;
          default:
            break;
        }
      }
    } else if (done->error == sshsync::SyncError::Conflict) {
      PushToast(L"同步发现冲突，已保留两份。点侧栏「同步」选择"
                L"合并方式。");
    } else if (done->kind == Kind::Tick && ok &&
               (rev_changed || has_new_message)) {
      // 自动同步完成明示：选私钥后自动加密上传/云端新版拉取
      // 都在这里反馈，不静默。托管失败等细节在 snap.message。
      PushToast(snap.message.empty()
                    ? Tr("toast_ssh_sync_cloud_done")
                    : WidenUtf8(snap.message));
    }
    PushSyncStatus();
  }

  // --- 会话生命周期 ---
  std::shared_ptr<Session> FindSession(int id) {
    auto it = sessions.find(id);
    return it == sessions.end() ? nullptr : it->second;
  }

  int ActiveCount() const {
    int n = 0;
    for (const auto& kv : sessions) {
      if (!kv.second->exited.load()) ++n;
    }
    return n;
  }

  // 启动一个 ConPTY 会话。argv_utf8[0] 为 exe 完整路径。
  // 失败返回 nullptr 并填 *error（中文，可直接展示）。
  std::shared_ptr<Session> StartSession(const sshcore::SshHost& ssh_host,
                                        const std::string& kind,
                                        const std::string& title,
                                        const std::vector<std::string>& argv,
                                        int cols, int rows,
                                        std::wstring* error,
                                        bool replacing_active = false) {
    if (ActiveCount() - (replacing_active ? 1 : 0) >= 32) {
      *error = L"同时打开的会话已达上限（32 个），请先关闭一些页签。";  // i18n-exempt: deskterm status, no Tr key in this round
      return nullptr;
    }
    if (!ConPty().Available()) {
      *error = L"当前 Windows 版本不支持 ConPTY 伪终端"
               L"（需要 Windows 10 1809 或更高版本）。";
      return nullptr;
    }
    if (argv.empty()) {
      *error = L"连接参数不合法，已拒绝启动。";
      return nullptr;
    }
    const std::wstring exe = WidenUtf8(argv[0]);
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
      *error = L"未找到系统 OpenSSH 客户端（ssh.exe）。请在「设置 → "
               L"应用 → 可选功能」中安装「OpenSSH 客户端」后重试。";
      return nullptr;
    }
    cols = std::max(20, std::min(500, cols));
    rows = std::max(5, std::min(200, rows));

    HANDLE in_read = nullptr, in_write = nullptr;
    HANDLE out_read = nullptr, out_write = nullptr;
    if (!CreatePipe(&in_read, &in_write, nullptr, 0) ||
        !CreatePipe(&out_read, &out_write, nullptr, 0)) {
      *error = L"创建终端管道失败。";
      if (in_read) CloseHandle(in_read);
      if (in_write) CloseHandle(in_write);
      if (out_read) CloseHandle(out_read);
      if (out_write) CloseHandle(out_write);
      return nullptr;
    }
    void* hpcon = nullptr;
    const COORD size{static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
    const HRESULT hr = ConPty().create(size, in_read, out_write, 0, &hpcon);
    CloseHandle(in_read);
    CloseHandle(out_write);
    if (FAILED(hr) || !hpcon) {
      *error = L"创建 ConPTY 伪终端失败。";
      CloseHandle(in_write);
      CloseHandle(out_read);
      return nullptr;
    }

    auto session = std::make_shared<Session>();
    session->id = next_session_id++;
    session->host_id = ssh_host.id;
    session->host = ssh_host;
    session->kind = kind;
    session->title = title;
    session->hpcon = hpcon;
    session->pipe_in_write = in_write;
    session->pipe_out_read = out_read;
    session->cols = cols;
    session->rows = rows;

    // Job 对象：KILL_ON_JOB_CLOSE，deskTerm 崩溃/被杀时 ssh 子进程
    // 随 Job 关闭被系统清理，不留孤儿。绑定链任一步失败都拒绝启动
    // 会话并明示（AUDIT4 P1-7）：静默降级会留下一个已认证的孤儿
    // ssh 进程，用户无从知晓也无从清理——宁可这次连不上。
    session->job = CreateJobObjectW(nullptr, nullptr);
    bool job_ok = session->job != nullptr;
    DWORD job_error = job_ok ? 0 : GetLastError();
    if (job_ok) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
      limits.BasicLimitInformation.LimitFlags =
          JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      job_ok = SetInformationJobObject(
                   session->job, JobObjectExtendedLimitInformation, &limits,
                   sizeof(limits)) != FALSE;
      if (!job_ok) job_error = GetLastError();
    }
    if (!job_ok) {
      LogLineA("[ssh] job setup failed error=%lu, refusing session",
               static_cast<unsigned long>(job_error));
      *error = TrFmt("ssh_job_create_failed",
                     std::to_wstring(job_error));
      TeardownSession(session, false);
      return nullptr;
    }

    std::vector<std::wstring> argv_w;
    for (const std::string& a : argv) argv_w.push_back(WidenUtf8(a));
    std::wstring cmdline = sshcore::JoinWin32CommandLine<wchar_t>(argv_w);
    std::wstring askpass_ctx;
    std::wstring askpass_pipe_name;
    const bool askpass_has_jump = !session->host.jump.empty();
    if (sshcore::EffectiveAuthMode(session->host) == "password" &&
        !session->host.password.empty()) {
      const std::string host_disp =
          sshcore::IsIpv6Host(session->host.host)
              ? "[" + session->host.host + "]"
              : session->host.host;
      std::string ctx = session->host.user.empty()
                            ? host_disp
                            : session->host.user + "@" + host_disp;
      ctx += ":" + std::to_string(session->host.port);
      askpass_ctx = WidenUtf8(ctx);
      session->askpass_pipe = std::make_unique<AskpassSecretPipe>();
      askpass_pipe_name = session->askpass_pipe->Start(session->host.password);
    }
    std::vector<wchar_t> env = BuildChildEnvironment(
        askpass_ctx, askpass_pipe_name, askpass_has_jump);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // 挂载 ConPTY 且 bInheritHandles=FALSE 时，绝不能设 STARTF_USESTDHANDLES
    // 并把标准句柄置 INVALID_HANDLE_VALUE：那会覆盖 ConPTY 自动分配给子进程的
    // 伪控制台标准句柄，导致 OpenSSH 9.5p2 w32posix_initialize 拿到无效 stdio
    // 在 30ms 内静默 exit(255) 且无任何输出。
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<BYTE> attr_buf(attr_size);
    si.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    const bool attr_init_ok =
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0,
                                          &attr_size) != FALSE;
    bool attr_ok = attr_init_ok;
    if (attr_ok) {
      attr_ok = UpdateProcThreadAttribute(
                    si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                    hpcon, sizeof(hpcon), nullptr, nullptr) != FALSE;
    }
    PROCESS_INFORMATION pi{};
    BOOL created = FALSE;
    // cwd 钉 USERPROFILE：不继承 deskTerm 启动目录（可能是
    // 下载目录等含植入文件处），ssh 的相对路径/本地命令面
    // 不落在不可信目录。
    const std::wstring cwd = UserProfileDir();
    if (attr_ok) {
      created = CreateProcessW(
          exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
          EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT |
              CREATE_SUSPENDED,
          env.data(), cwd.empty() ? nullptr : cwd.c_str(),
          &si.StartupInfo, &pi);
    }
    if (attr_init_ok && si.lpAttributeList) {
      DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    if (!created) {
      *error = L"启动 ssh 进程失败（错误码 " +
               std::to_wstring(GetLastError()) + L"）。";
      TeardownSession(session, false);
      return nullptr;
    }
    session->process = pi.hProcess;
    // 子进程仍挂起（CREATE_SUSPENDED）：绑定失败就在恢复运行前
    // 终止它，绝不放行一个不受 Job 约束的已认证会话。
    if (!AssignProcessToJobObject(session->job, pi.hProcess)) {
      const DWORD assign_error = GetLastError();
      LogLineA("[ssh] AssignProcessToJobObject failed error=%lu, "
               "terminating session",
               static_cast<unsigned long>(assign_error));
      *error = TrFmt("ssh_job_assign_failed",
                     std::to_wstring(assign_error));
      TerminateProcess(pi.hProcess, 1);
      CloseHandle(pi.hThread);
      TeardownSession(session, false);
      return nullptr;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    const int session_id = session->id;
    const HWND notify = owner->hwnd_;
    session->reader = std::thread([session, notify, session_id] {
      char buf[16384];
      DWORD read = 0;
      auto post_output = [&] {
        if (!session->out_posted.exchange(true)) {
          PostMessageW(notify, kMsgOutput,
                       static_cast<WPARAM>(session_id), 0);
        }
      };
      while (ReadFile(session->pipe_out_read, buf, sizeof(buf), &read,
                      nullptr) &&
             read > 0) {
        session->last_output_ms.store(NowMs());
        session->saw_output.store(true);
        {
          std::lock_guard<std::mutex> lk(session->tail_mu);
          session->output_tail.append(buf, read);
          if (session->output_tail.size() > 4096) {
            session->output_tail.erase(
                0, session->output_tail.size() - 4096);
          }
        }
        // 先通知 UI 来排空，再入队：队列满时 Push 阻塞读线程形成
        // 背压（远端被管道流控暂停，输出不丢，见
        // ssh_output_queue.h）；入队后再通知一次，覆盖 UI 恰在
        // 阻塞期间排空并清掉 posted 标志、余量无人唤醒的竞态。
        if (session->discard_output.load()) continue;
        post_output();
        if (!session->out_queue.Push(buf, read)) {
          // teardown Stop() 唤醒：切丢弃排空继续读到 EOF，
          // 不退出读循环（否则 ClosePseudoConsole 可死锁）。
          if (session->discard_output.load()) continue;
          break;
        }
        post_output();
      }
      // 管道 EOF = 子进程退出或 ConPTY 关闭。若 watcher 尚未写入退出码，
      // 兜底等一次进程退出码（上限 3 秒）。
      int code = session->exit_code.load();
      if (code < 0 && session->process &&
          WaitForSingleObject(session->process, 3000) == WAIT_OBJECT_0) {
        DWORD ec = 0;
        if (GetExitCodeProcess(session->process, &ec)) {
          code = static_cast<int>(ec);
          session->exit_code.store(code);
        }
      }
      session->exited.store(true);
      PostMessageW(notify, kMsgExited, static_cast<WPARAM>(session_id), 0);
    });
    // ConPTY 子进程退出监控：Windows 下子进程退出不会自动关闭 ConPTY 输出
    // 管道，必须由监控线程在进程结束后主动 ClosePseudoConsole，conhost 才会
    // 刷完尾部输出并给 reader 发 EOF，让界面及时切到「已断开」。
    session->watcher = std::thread([session] {
      if (!session->process) return;
      WaitForSingleObject(session->process, INFINITE);
      DWORD ec = 0;
      if (GetExitCodeProcess(session->process, &ec)) {
        session->exit_code.store(static_cast<int>(ec));
      }
      // 给 conhost 短暂窗口把 ssh.exe 退出前的最后一行报错（如超时/拒登/指纹）
      // 刷到输出管道，避免立即 ClosePseudoConsole 丢掉尾行导致终端一片空白。
      Sleep(120);
      void* to_close = nullptr;
      {
        std::lock_guard<std::mutex> lk(session->hpcon_mu);
        to_close = session->hpcon;
        session->hpcon = nullptr;
      }
      if (to_close) ConPty().close(to_close);
    });
    session->writer = std::thread([session] {
      while (true) {
        std::string chunk;
        {
          std::unique_lock<std::mutex> lk(session->in_mu);
          session->in_cv.wait(lk, [&] {
            return session->in_stop || !session->in_queue.empty();
          });
          if (session->in_queue.empty()) {
            if (session->in_stop) return;
            continue;
          }
          chunk.swap(session->in_queue);
        }
        size_t sent = 0;
        bool write_ok = true;
        while (sent < chunk.size()) {
          DWORD written = 0;
          if (!WriteFile(session->pipe_in_write, chunk.data() + sent,
                         static_cast<DWORD>(chunk.size() - sent), &written,
                         nullptr) ||
              written == 0) {
            write_ok = false;
            break;
          }
          sent += written;
        }
        // 写完即擦除输入副本（可能含交互输入的登录密码/sudo 口令）。
        if (!chunk.empty()) SecureZeroMemory(chunk.data(), chunk.size());
        if (!write_ok) return;  // 管道已断（会话结束），写线程退出
      }
    });

    // 自动执行命令仅 ssh 会话（scp 传输不注入）；重连走新会话
    // 重新武装。命令内容不进日志，只记条数。
    if (kind == "ssh" && ssh_host.startup_enabled) {
      session->startup_queue =
          sshcore::SplitStartupCommands(ssh_host.startup_commands);
      session->startup_armed = !session->startup_queue.empty();
      session->startup_started_ms = NowMs();
      if (session->startup_armed && owner->hwnd_) {
        SetTimer(owner->hwnd_, kStartupTimerId, 100, nullptr);
      }
    }
    sessions[session->id] = session;
    LogLineA("[ssh] session %d started kind=%s startup_cmds=%zu",
             session->id, kind.c_str(), session->startup_queue.size());
    return session;
  }

  // 拆除会话：停写线程 → 杀 Job（ssh 及其子进程）→ 关 ConPTY →
  // join 线程 → 关句柄。顺序保证读线程拿到 EOF 且不访问已关句柄。
  void TeardownSession(const std::shared_ptr<Session>& session,
                       bool erase_from_map) {
    if (!session) return;
    // 立即回收密码 askpass 管道与线程，不因失败会话留存 map 而滞留 60s。
    session->askpass_pipe.reset();
    {
      std::lock_guard<std::mutex> lk(session->in_mu);
      session->in_stop = true;
      if (!session->in_queue.empty()) {
        SecureZeroMemory(session->in_queue.data(), session->in_queue.size());
      }
      session->in_queue.clear();  // 待发输入（含可能密码）不滞留
      session->in_queue.shrink_to_fit();
    }
    {
      std::lock_guard<std::mutex> lk(session->tail_mu);
      session->output_tail.clear();
      session->output_tail.shrink_to_fit();
    }
    session->in_cv.notify_all();
    // 先切丢弃排空再唤醒满队列阻塞的读线程：reader 继续读
    // 管道丢弃，ClosePseudoConsole 等 conhost 刷尾时不死锁。
    session->discard_output.store(true);
    session->out_queue.Stop();
    if (session->job) {
      TerminateJobObject(session->job, 1);
    } else if (session->process) {
      TerminateProcess(session->process, 1);
    }
    {
      void* to_close = nullptr;
      {
        std::lock_guard<std::mutex> lk(session->hpcon_mu);
        to_close = session->hpcon;
        session->hpcon = nullptr;
      }
      if (to_close) ConPty().close(to_close);
    }
    if (session->watcher.joinable()) session->watcher.join();
    if (session->reader.joinable()) session->reader.join();
    if (session->writer.joinable()) session->writer.join();
    if (session->pipe_in_write) CloseHandle(session->pipe_in_write);
    if (session->pipe_out_read) CloseHandle(session->pipe_out_read);
    if (session->process) CloseHandle(session->process);
    if (session->job) CloseHandle(session->job);
    session->pipe_in_write = nullptr;
    session->pipe_out_read = nullptr;
    session->process = nullptr;
    session->job = nullptr;
    session->exited.store(true);
    if (erase_from_map) sessions.erase(session->id);
  }

  void TeardownAll() {
    std::vector<std::shared_ptr<Session>> all;
    for (const auto& kv : sessions) all.push_back(kv.second);
    sessions.clear();
    for (const auto& s : all) TeardownSession(s, false);
  }

  // 放弃剩余自动命令并明示：终端内注入一行提示（只进 xterm
  // 显示、不发远端，留在滚动区可回看）+ Toast。日志只记条数
  // 与原因码，命令内容不进日志/提示。
  void AbandonStartupCommands(const std::shared_ptr<Session>& session,
                              const char* reason_code,
                              const std::string& reason_utf8) {
    const size_t remaining =
        session->startup_queue.size() - session->startup_next;
    session->startup_armed = false;
    LogLineA("[ssh] session %d startup commands abandoned "
             "remaining=%zu reason=%s",
             session->id, remaining, reason_code);
    const std::string notice =
        "\r\n[DeskTidy] 自动命令已放弃剩余 " +
        std::to_string(remaining) + " 条（" + reason_utf8 +
        "），未发送。\r\n";
    PushJson(L"{\"type\":\"output\",\"session\":" +
             std::to_wstring(session->id) + L",\"data_b64\":" +
             JsonStr(sshcore::Base64Encode(notice)) + L"}");
    PushToast(WidenUtf8("自动命令已放弃剩余 " +
                        std::to_string(remaining) + " 条（" +
                        session->title + "，" + reason_utf8 +
                        "），未发送。"));
  }

  // 自动执行命令时序（UI 线程 100ms 定时器）：每一行发送前都
  // 查交互提示拦截（sshcore::StartupPromptBlocked），行间静默
  // 口径与首行一致（提示符 + 静默 700ms / 静默 3s 兜底，判定
  // 见 DecideStartupReady / DecideStartupNextLine）。第一行
  // sudo 触发密码提示时第二行暂停，用户答完提示符回来再续发；
  // 暂停/等待超时放弃剩余并明示。发送走与用户输入同一
  // in_queue，终端回显可见。全部发完/放弃/会话退出后停定时器
  // （无待执行会话时零轮询）。
  void OnStartupTimer() {
    const long long now = NowMs();
    bool any_armed = false;
    for (const auto& kv : sessions) {
      const std::shared_ptr<Session>& session = kv.second;
      if (!session->startup_armed) continue;
      if (session->exited.load() ||
          session->startup_next >= session->startup_queue.size()) {
        session->startup_armed = false;
        continue;
      }
      any_armed = true;
      std::string tail;
      {
        std::lock_guard<std::mutex> lk(session->tail_mu);
        tail = session->output_tail;
      }
      const long long last = session->last_output_ms.load();
      const bool blocked = sshcore::StartupPromptBlocked(tail);
      const bool ready = sshcore::StartupPromptReady(tail);
      sshcore::StartupDecision decision;
      if (session->startup_next == 0) {
        decision = sshcore::DecideStartupReady(
            now - session->startup_started_ms,
            last > 0 ? now - last : 0, session->saw_output.load(),
            blocked, ready);
        if (decision == sshcore::StartupDecision::Abandon) {
          AbandonStartupCommands(session, "shell_not_ready",
                                 "shell 长时间未就绪");
          continue;
        }
      } else {
        // 等待段切换：命中提示进入暂停段（Toast 提醒答题，
        // 每行至多一次），提示消失回到等待段；两段分开累计。
        if (blocked && session->startup_blocked_since_ms == 0) {
          session->startup_blocked_since_ms = now;
          if (session->startup_wait_since_ms > 0) {
            session->startup_wait_total_ms +=
                now - session->startup_wait_since_ms;
            session->startup_wait_since_ms = 0;
          }
          if (!session->startup_pause_notified) {
            session->startup_pause_notified = true;
            PushToast(WidenUtf8(
                "自动命令已暂停（" + session->title +
                "）：检测到密码/确认提示，请在终端"
                "答完后自动继续（剩余 " +
                std::to_string(session->startup_queue.size() -
                               session->startup_next) +
                " 条）。"));
          }
        } else if (!blocked &&
                   session->startup_blocked_since_ms > 0) {
          session->startup_blocked_total_ms +=
              now - session->startup_blocked_since_ms;
          session->startup_blocked_since_ms = 0;
          session->startup_wait_since_ms = now;
        }
        const long long wait_elapsed =
            session->startup_wait_total_ms +
            (session->startup_wait_since_ms > 0
                 ? now - session->startup_wait_since_ms
                 : 0);
        const long long blocked_elapsed =
            session->startup_blocked_total_ms +
            (session->startup_blocked_since_ms > 0
                 ? now - session->startup_blocked_since_ms
                 : 0);
        // 静默从上一行发送与最后输出较晚者起算：发送后无新
        // 输出时旧提示符尾巴不能放行下一行。
        const long long quiet_base =
            std::max(last, session->startup_last_send_ms);
        decision = sshcore::DecideStartupNextLine(
            wait_elapsed, std::max(0LL, now - quiet_base),
            last > session->startup_last_send_ms, blocked, ready,
            blocked_elapsed);
        if (decision == sshcore::StartupDecision::Abandon) {
          if (blocked) {
            AbandonStartupCommands(session, "blocked_timeout",
                                   "交互提示长时间未答完");
          } else {
            AbandonStartupCommands(
                session, "line_timeout",
                "上一条命令长时间未结束或输出未静默");
          }
          continue;
        }
      }
      if (decision != sshcore::StartupDecision::Send) continue;
      const std::string line =
          session->startup_queue[session->startup_next++] + "\r";
      LogLineA("[ssh] session %d startup cmd %zu/%zu sent", session->id,
               session->startup_next, session->startup_queue.size());
      {
        std::lock_guard<std::mutex> lk(session->in_mu);
        if (!session->in_stop) session->in_queue += line;
      }
      session->in_cv.notify_one();
      session->startup_last_send_ms = now;
      // 下一行等待重新累计。
      session->startup_wait_since_ms = now;
      session->startup_wait_total_ms = 0;
      session->startup_blocked_since_ms = 0;
      session->startup_blocked_total_ms = 0;
      session->startup_pause_notified = false;
      if (session->startup_next >= session->startup_queue.size()) {
        session->startup_armed = false;
      }
    }
    if (!any_armed && owner->hwnd_) {
      KillTimer(owner->hwnd_, kStartupTimerId);
    }
  }

  // UI 线程：把读线程攒下的输出分片推给页面（单片 192KB 原始字节，
  // 每轮最多 4 片后重新投递，让 UI 有机会处理输入）。
  void DrainOutput(int session_id, bool force = false) {
    std::shared_ptr<Session> session = FindSession(session_id);
    if (!session) return;
    session->out_posted.store(false);
    // 背压提示：队列曾满、读线程被暂停过。恢复排空时明示用户
    // 输出是暂停接收而非丢弃。持续刷屏时背压会反复触发，提示
    // 节流到每会话 15 秒至多一次，避免 toast/日志被刷爆。
    if (session->out_queue.TakeBackpressureNotice() &&
        NowMs() - session->last_backpressure_notice_ms >= 15000) {
      session->last_backpressure_notice_ms = NowMs();
      LogLineA("[ssh] session %d output backpressure engaged "
               "(queue cap %zu bytes, nothing dropped)",
               session_id, session->out_queue.cap());
      PushToast(Tr("toast_ssh_output_backpressure"));
    }
    // ack 背压：在途未确认块 ≥8 时停推（背压传回原生队列/
    // 远端），防 xterm/WebView 侧无界堆积。ack 丢失（页面
    // 重载）5s 后自愈重置。
    if (!force && session->out_in_flight >= 8 &&
        NowMs() - session->out_last_ack_ms < 5000) {
      return;
    }
    if (session->out_in_flight >= 8) session->out_in_flight = 0;
    for (int chunk_no = 0; chunk_no < (force ? 64 : 4); ++chunk_no) {
      std::string chunk = session->out_queue.Take(192 * 1024);
      if (chunk.empty()) return;
      // 首次进入在途态（0→1）时初始化 last_ack_ms，避免初始值 0 令首轮背压失效。
      if (session->out_in_flight == 0) session->out_last_ack_ms = NowMs();
      ++session->out_in_flight;
      PushJson(L"{\"type\":\"output\",\"session\":" +
               std::to_wstring(session_id) + L",\"data_b64\":" +
               JsonStr(sshcore::Base64Encode(chunk)) + L"}");
    }
    if (!session->out_queue.empty() &&
        !session->out_posted.exchange(true)) {
      PostMessageW(owner->hwnd_, kMsgOutput,
                   static_cast<WPARAM>(session_id), 0);
    }
  }

  void AnnounceSession(const std::shared_ptr<Session>& session,
                       int replaced_id = 0) {
    std::wstring json = L"{\"type\":\"session_opened\",\"session\":" +
                        std::to_wstring(session->id) + L",\"host_id\":" +
                        JsonStr(session->host_id) + L",\"title\":" +
                        JsonStr(session->title) + L",\"kind\":" +
                        JsonStr(session->kind);
    if (replaced_id > 0) {
      json += L",\"replaced\":" + std::to_wstring(replaced_id);
    }
    json += L"}";
    PushJson(json);
  }

  const sshcore::SshHost* FindHost(const std::string& id) const {
    for (const sshcore::SshHost& h : store.data.hosts) {
      if (h.id == id) return &h;
    }
    return nullptr;
  }

  void TouchLastConnected(const std::string& host_id) {
    if (host_id.empty() || SyncBusy()) return;
    // 在库锁内重读磁盘最新库只更新单条 last_connected，杜绝旧内存副本整表覆写磁盘。
    std::lock_guard<std::recursive_mutex> lk(SshHostStoreMutex());
    SshHostStore fresh;
    if (!fresh.Load() || !fresh.LoadedOk()) return;
    const long long now_sec = static_cast<long long>(std::time(nullptr));
    bool found = false;
    for (sshcore::SshHost& h : fresh.data.hosts) {
      if (h.id == host_id) {
        h.last_connected = now_sec;
        found = true;
        break;
      }
    }
    if (found && fresh.Save(false)) {
      store.data = std::move(fresh.data);
    }
  }

  // 同步落盘窗口兜底：后台 ApplyBundleToLocal/MaterializeUploadedBundle
  // 写盘并把 busy 置 false 后、UI 尚未消费异步 kMsgSyncDone 前，若用户触发
  // 本地编辑/保存/关窗，先按最新磁盘同步快照重载，防止旧内存整表覆写云同步结果。
  void EnsureStoreFreshFromSync() {
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    if (snap.disk_apply_seq != sync_last_apply_seq) {
      store.Load();
      sync_last_apply_seq = snap.disk_apply_seq;
    }
  }

  // key 模式私钥文件缺失/为空判定（连接前预检）。密码/agent
  // 模式不查：残留 identity 路径本就忽略，回退语义不变。
  bool IdentityKeyFileMissing(const sshcore::SshHost& host) {
    if (sshcore::EffectiveAuthMode(host) != "key" ||
        host.identity_file.empty()) {
      return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(
            LongPathForWin32(WidenUtf8(host.identity_file)).c_str(),
            GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      return true;
    }
    return data.nFileSizeHigh == 0 && data.nFileSizeLow == 0;
  }

  // 私钥缺失时绝不静默拼 -i 让 OpenSSH 回退密码（用户会误以为
  // 服务器拒绝密钥）：已登录解锁且云端有备份则触发恢复、成功
  // 后自动重连；否则明示原因与下一步。返回 true = 已处理、
  // 本次连接中止。
  bool HandleMissingIdentityKey(const sshcore::SshHost& host, int cols,
                                int rows, bool after_restore) {
    if (!IdentityKeyFileMissing(host)) return false;
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    if (!after_restore && snap.enabled && snap.unlocked &&
        !snap.base_revision.empty() && !SyncConflictPending() &&
        FindHost(host.id)) {
      pending_restore_host_id = host.id;
      pending_restore_cols = cols;
      pending_restore_rows = rows;
      SyncOp op;
      op.kind = SyncOp::Kind::SyncNow;
      op.key_restore = true;
      EnqueueSyncOp(std::move(op));
      PushSyncStatus();
      PushToast(Tr("ssh_key_missing_restoring"));
      return true;
    }
    if (snap.enabled && !snap.unlocked) {
      PushToast(Tr("ssh_key_missing_locked"));
    } else if (SyncConflictPending()) {
      PushToast(Tr("ssh_key_missing_conflict"));
    } else {
      PushToast(TrFmt("ssh_key_missing_path",
                      WidenUtf8(host.identity_file)));
    }
    return true;
  }

  void ConnectHost(const std::string& host_id, int cols, int rows,
                   bool after_restore = false) {
    const sshcore::SshHost* found = FindHost(host_id);
    if (!found) {
      PushToast(L"主机不存在（可能已被删除）。");  // i18n-exempt: deskterm status, no Tr key in this round
      return;
    }
    const sshcore::SshHost ssh_host = *found;
    const std::string err = sshcore::ValidateHost(ssh_host);
    if (!err.empty()) {
      PushToast(TrFmt("ssh_err_invalid_host", WidenUtf8(err)));
      return;
    }
    if (HandleMissingIdentityKey(ssh_host, cols, rows, after_restore)) {
      return;
    }
    std::wstring error;
    auto session = StartSession(
        ssh_host, "ssh", ssh_host.name,
        sshcore::BuildSshArgs(NarrowUtf8(ssh_exe), ssh_host), cols, rows, &error);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" + JsonStrW(error) +
               L"}");
      return;
    }
    TouchLastConnected(host_id);
    AnnounceSession(session);
    PushState();  // 最近连接排序刷新
  }

  // 快速连接：[ssh://][user@]host[:port] 一行直连。解析在纯逻辑层
  // 严格校验，结果走与保存主机相同的 ValidateHost + argv 路径；
  // save=true 时先落主机库（分组/收藏等后续在配置页补），否则
  // 临时会话不落盘（页签 host 快照供重连，SFTP 需保存后使用）。
  void ConnectQuick(const std::string& text, bool save, int cols,
                    int rows) {
    sshcore::SshHost ssh_host;
    std::string err;
    if (!sshcore::ParseQuickConnect(text, &ssh_host, &err)) {
      PushToast(WidenUtf8(err));
      return;
    }
    if (save) {
      EnsureStoreFreshFromSync();
      // 已有同址主机：只读命中直接连，不算编辑，冲突/同步中
      // 都不拦。
      for (const sshcore::SshHost& existing : store.data.hosts) {
        if (existing.host == ssh_host.host && existing.port == ssh_host.port &&
            existing.user == ssh_host.user) {
          ConnectHost(existing.id, cols, rows);
          return;
        }
      }
      // 冲突待选/会改本地库的同步进行中：降级为不保存直连，
      // 不阻断连接本身（文案走页面词表 code）。
      if (SyncConflictPending() || SyncBusyBlockingLocalEdit()) {
        PushJson(L"{\"type\":\"toast\",\"code\":" +
                 JsonStr(SyncConflictPending()
                             ? "quick_conflict_unsaved"
                             : "quick_busy_unsaved") +
                 L"}");
        save = false;  // 落到下方临时会话直连
      }
    }
    if (save) {
      if (store.data.hosts.size() >= sshcore::kMaxLocalHosts) {
        PushToast(L"主机数量已达上限（512 台），未保存，仅临时连接。");  // i18n-exempt: deskterm status, no Tr key in this round
        save = false;
      }
    }
    if (save) {
      ssh_host.id = NewSshHostId();
      ssh_host.updated_at = NowUnixSec();
      store.data.hosts.push_back(ssh_host);
      if (!store.Save(false)) {
        store.Load();
        PushToast(Tr("ssh_commands_save_failed"));
        PushState();
        return;
      }
      NotifySshSyncChanged();
      PushSyncStatus();
      PushToast(Tr("ssh_quick_saved"));
      ConnectHost(ssh_host.id, cols, rows);
      return;
    }
    std::wstring error;
    const std::string title =
        ssh_host.user.empty() ? ssh_host.host : ssh_host.user + "@" + ssh_host.host;
    auto session = StartSession(
        ssh_host, "ssh", title,
        sshcore::BuildSshArgs(NarrowUtf8(ssh_exe), ssh_host), cols, rows,
        &error);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" +
               JsonStrW(error) + L"}");
      return;
    }
    AnnounceSession(session);
  }

  // 测试连接（配置页底栏）：仅 TCP 可达 + 延迟，不做 SSH 认证
  // （不经手密码、不触发指纹确认）。后台线程 getaddrinfo + 非阻塞
  // connect + select 5s 超时，结果回 UI 线程 toast + 页面状态。
  void TestConnection(const std::string& host_name, int port) {
    if (!sshcore::ValidateHostField(host_name).empty() || port < 1 ||
        port > 65535) {
      PushJson(L"{\"type\":\"test_result\",\"ok\":false}");
      return;
    }
    if (test_connection_busy->exchange(true)) {
      PushToast(L"连接测试进行中，请稍候。");  // i18n-exempt: deskterm status, no Tr key in this round
      return;
    }
    auto busy_flag = test_connection_busy;
    std::thread([hwnd = owner->hwnd_, alive_guard = alive, host_name, port,
                 busy_flag] {
      struct BusyReset {
        std::shared_ptr<std::atomic<bool>> flag;
        ~BusyReset() { flag->store(false); }
      } busy_reset{busy_flag};
      const long long started = NowMs();
      bool ok = false;
      WSADATA wsa{};
      if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* list = nullptr;
        const std::string port_text = std::to_string(port);
        if (getaddrinfo(host_name.c_str(), port_text.c_str(), &hints,
                        &list) == 0) {
          for (addrinfo* ai = list; ai && !ok; ai = ai->ai_next) {
            SOCKET sock = socket(ai->ai_family, ai->ai_socktype,
                                 ai->ai_protocol);
            if (sock == INVALID_SOCKET) continue;
            u_long nonblock = 1;
            ioctlsocket(sock, FIONBIO, &nonblock);
            const int rc = connect(sock, ai->ai_addr,
                                   static_cast<int>(ai->ai_addrlen));
            if (rc == 0) {
              ok = true;
            } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
              fd_set write_set;
              FD_ZERO(&write_set);
              FD_SET(sock, &write_set);
              timeval tv{5, 0};
              if (select(0, nullptr, &write_set, nullptr, &tv) > 0) {
                int sock_err = 0;
                int len = sizeof(sock_err);
                ok = getsockopt(sock, SOL_SOCKET, SO_ERROR,
                                reinterpret_cast<char*>(&sock_err),
                                &len) == 0 &&
                     sock_err == 0;
              }
            }
            closesocket(sock);
          }
          freeaddrinfo(list);
        }
        WSACleanup();
      }
      const long long ms = NowMs() - started;
      const std::wstring target =
          WidenUtf8(host_name) + L":" + std::to_wstring(port);
      std::wstring json = L"{\"type\":\"test_result\",\"ok\":";
      json += ok ? L"true" : L"false";
      json += L",\"ms\":" + std::to_wstring(ms) + L",\"message\":" +
              JsonStrW(ok ? TrFmt("ssh_test_ok", target,
                                  std::to_wstring(ms))
                          : TrFmt("ssh_test_fail", target)) +
              L"}";
      PostBenchTo(hwnd, alive_guard, std::move(json));
    }).detach();
  }

  // 一键生成 Ed25519 密钥：ssh-keygen 后台运行，私钥落托管目录
  // ssh_keys\（与同步托管同目录，保存主机后随 E2E 同步上云），
  // 文件名带时间戳且生成前确认不存在（ssh-keygen 对已存在文件会
  // 交互询问覆盖，绝不让它挂在后台等输入）。空口令口径见 core。
  void GenerateKey() {
    const std::wstring keygen = FindOpenSshExe(L"ssh-keygen.exe");
    if (keygen.empty()) {
      PushJson(L"{\"type\":\"keygen_failed\",\"message\":" +
               JsonStrW(Tr("ssh_keygen_no_exe")) + L"}");
      return;
    }
    const std::wstring dir = JoinPath(NativeDataDir(), L"ssh_keys");
    EnsureDirectoryTree(dir);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t stamp[32];
    swprintf_s(stamp, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth,
               st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring path =
        JoinPath(dir, std::wstring(L"id_ed25519_desktidy_") + stamp);
    for (int n = 1;
         GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES &&
         n < 100;
         ++n) {
      path = JoinPath(dir, std::wstring(L"id_ed25519_desktidy_") + stamp +
                               L"_" + std::to_wstring(n));
    }
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      PushJson(L"{\"type\":\"keygen_failed\",\"message\":" +
               JsonStrW(Tr("ssh_keygen_fail")) + L"}");
      return;
    }
    std::thread([hwnd = owner->hwnd_, alive_guard = alive, keygen, path] {
      const std::vector<std::string> argv = sshcore::BuildKeygenArgs(
          NarrowUtf8(keygen), NarrowUtf8(path), "desktidy");
      bool ok = false;
      std::string public_key;
      if (!argv.empty()) {
        std::vector<std::wstring> argv_w;
        for (const std::string& a : argv) argv_w.push_back(WidenUtf8(a));
        std::wstring cmdline =
            sshcore::JoinWin32CommandLine<wchar_t>(argv_w);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = INVALID_HANDLE_VALUE;
        si.hStdOutput = INVALID_HANDLE_VALUE;
        si.hStdError = INVALID_HANDLE_VALUE;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> env = BuildChildEnvironment();
        const std::wstring cwd = UserProfileDir();
        if (CreateProcessW(keygen.c_str(), cmdline.data(), nullptr,
                           nullptr, FALSE,
                           CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                           env.data(),
                           cwd.empty() ? nullptr : cwd.c_str(), &si,
                           &pi)) {
          const DWORD waited = WaitForSingleObject(pi.hProcess, 15000);
          DWORD code = 1;
          if (waited == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
          } else {
            GetExitCodeProcess(pi.hProcess, &code);
          }
          CloseHandle(pi.hThread);
          CloseHandle(pi.hProcess);
          ok = waited != WAIT_TIMEOUT && code == 0;
        }
      }
      if (ok) {
        // 显式收紧私钥文件 DACL 仅限当前用户，与托管私钥同口径。
        RestrictFileToCurrentUser(path);
        ok = ReadUtf8FileStrict(path + L".pub", &public_key) &&
             !public_key.empty();
        const size_t nl = public_key.find_first_of("\r\n");
        if (nl != std::string::npos) public_key.resize(nl);
      }
      if (!ok) {
        // 清理超时/异常产生的半成品密钥文件（生成前已确认该路径不存在）。
        DeleteFileW(LongPathForWin32(path).c_str());
        DeleteFileW(LongPathForWin32(path + L".pub").c_str());
        PostBenchTo(hwnd, alive_guard,
                    L"{\"type\":\"keygen_failed\",\"message\":" +
                        JsonStrW(Tr("ssh_keygen_fail")) + L"}");
        return;
      }
      PostBenchTo(hwnd, alive_guard,
                  L"{\"type\":\"key_generated\",\"path\":" +
                      JsonStrW(path) + L",\"public_key\":" +
                      JsonStr(public_key) + L"}");
    }).detach();
  }

  // 复制公钥：读 identity_file + ".pub" 首行回页面写剪贴板。
  void CopyPublicKey(const std::string& identity_file) {
    if (identity_file.empty() ||
        !sshcore::ValidateIdentityFile(identity_file).empty()) {
      PushToast(Tr("ssh_pubkey_missing"));
      return;
    }
    std::string public_key;
    if (!ReadUtf8FileStrict(WidenUtf8(identity_file) + L".pub",
                            &public_key) ||
        public_key.empty()) {
      PushToast(Tr("ssh_pubkey_missing"));
      return;
    }
    const size_t nl = public_key.find_first_of("\r\n");
    if (nl != std::string::npos) public_key.resize(nl);
    PushJson(L"{\"type\":\"public_key\",\"public_key\":" +
             JsonStr(public_key) + L"}");
  }

  // known_hosts 管理：列出可读主机名（哈希行不可读不列），删除走
  // 系统 ssh-keygen -R（它负责备份 .old 与哈希匹配），页面删除前
  // 强警告确认，绝不提供关闭指纹校验的入口。
  std::wstring KnownHostsPath() {
    // Win32-OpenSSH 始终读写 %USERPROFILE%\.ssh\known_hosts（忽略 Git Bash
    // 等设置的 HOME），此处优先 USERPROFILE 与系统 ssh.exe 保持严格一致。
    wchar_t profile[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(
        L"USERPROFILE", profile,
        static_cast<DWORD>(sizeof(profile) / sizeof(profile[0])));
    if (n == 0 || n >= sizeof(profile) / sizeof(profile[0])) {
      n = GetEnvironmentVariableW(
          L"HOME", profile,
          static_cast<DWORD>(sizeof(profile) / sizeof(profile[0])));
    }
    if (n == 0 || n >= sizeof(profile) / sizeof(profile[0])) return {};
    return JoinPath(JoinPath(profile, L".ssh"), L"known_hosts");
  }

  void ListKnownHosts() {
    std::string content;
    std::vector<std::string> names;
    const std::wstring path = KnownHostsPath();
    if (!path.empty() && ReadUtf8FileStrict(path, &content)) {
      names = sshcore::ParseKnownHostsNames(content);
    }
    std::wstring json = L"{\"type\":\"known_hosts\",\"names\":[";
    bool first = true;
    for (const std::string& name : names) {
      if (!first) json += L",";
      first = false;
      json += JsonStr(name);
    }
    json += L"]}";
    PushJson(json);
  }

  void RemoveKnownHost(const std::string& name) {
    if (!sshcore::ValidateKnownHostName(name).empty()) return;
    const std::wstring keygen = FindOpenSshExe(L"ssh-keygen.exe");
    const std::wstring path = KnownHostsPath();
    if (keygen.empty() || path.empty()) {
      PushToast(Tr("ssh_known_hosts_remove_fail"));
      return;
    }
    std::thread([hwnd = owner->hwnd_, alive_guard = alive, keygen, path, name] {
      std::vector<std::wstring> argv_w = {keygen, L"-R", WidenUtf8(name),
                                          L"-f", path};
      std::wstring cmdline =
          sshcore::JoinWin32CommandLine<wchar_t>(argv_w);
      STARTUPINFOW si{};
      si.cb = sizeof(si);
      si.dwFlags = STARTF_USESTDHANDLES;
      si.hStdInput = INVALID_HANDLE_VALUE;
      si.hStdOutput = INVALID_HANDLE_VALUE;
      si.hStdError = INVALID_HANDLE_VALUE;
      PROCESS_INFORMATION pi{};
      bool ok = false;
      std::vector<wchar_t> env = BuildChildEnvironment();
      const std::wstring cwd = UserProfileDir();
      if (CreateProcessW(keygen.c_str(), cmdline.data(), nullptr,
                         nullptr, FALSE,
                         CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                         env.data(),
                         cwd.empty() ? nullptr : cwd.c_str(), &si,
                         &pi)) {
        const DWORD waited = WaitForSingleObject(pi.hProcess, 10000);
        DWORD code = 1;
        if (waited == WAIT_TIMEOUT) {
          TerminateProcess(pi.hProcess, 1);
        } else {
          GetExitCodeProcess(pi.hProcess, &code);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        ok = waited != WAIT_TIMEOUT && code == 0;
        if (ok) {
          // ssh-keygen -R 找不到条目时也返回 0；重读确认该条目确已移除。
          std::string after_content;
          if (ReadUtf8FileStrict(path, &after_content)) {
            const auto remaining =
                sshcore::ParseKnownHostsNames(after_content);
            if (std::find(remaining.begin(), remaining.end(), name) !=
                remaining.end()) {
              ok = false;
            }
          }
        }
      }
      PostBenchTo(
          hwnd, alive_guard,
          L"{\"type\":\"known_host_removed\",\"ok\":" +
          std::wstring(ok ? L"true" : L"false") + L",\"message\":" +
          JsonStrW(ok ? TrFmt("ssh_known_hosts_removed", WidenUtf8(name))
                      : Tr("ssh_known_hosts_remove_fail")) +
          L"}");
    }).detach();
  }

  // 重连/复制按 host_id 回查 store 用最新配置；关键字段已变
  // 明示用新配置，主机已删则明示并保留快照直连（临时会话无 id）。
  sshcore::SshHost FreshHostForSession(const std::shared_ptr<Session>& old) {
    if (!old->host_id.empty()) {
      if (const sshcore::SshHost* found = FindHost(old->host_id)) {
        if (sshcore::HostConnectionFingerprint(*found) !=
            sshcore::HostConnectionFingerprint(old->host)) {
          PushToast(L"主机配置已变更，本次连接使用最新配置。");  // i18n-exempt: deskterm status, no Tr key in this round
        }
        return *found;
      }
      PushToast(L"该主机已被删除，使用页签保存的配置连接。");  // i18n-exempt: deskterm status
    }
    return old->host;
  }

  void ReconnectSession(int session_id, int cols, int rows) {
    std::shared_ptr<Session> old = FindSession(session_id);
    if (!old) return;
    const sshcore::SshHost ssh_host = FreshHostForSession(old);
    const std::string kind = old->kind;
    if (kind != "ssh") {
      PushToast(L"传输页签请重新发起上传/下载。");
      return;
    }
    const std::string verr = sshcore::ValidateHost(ssh_host);
    if (!verr.empty()) {
      PushToast(TrFmt("ssh_err_invalid_host", WidenUtf8(verr)));
      return;
    }
    // 私钥缺失预检在拆旧会话之前：触发云端恢复时旧页签保留，
    // 恢复成功经 ConnectHost 开新会话。
    if (HandleMissingIdentityKey(ssh_host, cols, rows,
                                 /*after_restore=*/false)) {
      return;
    }
    const std::string title =
        old->host_id.empty() ? old->title : ssh_host.name;
    // 先启动新会话、成功后再拆旧会话：允许替换活跃会话时不触 32 上限误拒。
    std::wstring error;
    auto session = StartSession(
        ssh_host, "ssh", title,
        sshcore::BuildSshArgs(NarrowUtf8(ssh_exe), ssh_host), cols, rows,
        &error, /*replacing_active=*/!old->exited);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" + JsonStrW(error) +
               L"}");
      return;
    }
    TeardownSession(old, true);
    // 经 session_opened.replaced 通知前端原位替换旧页签（不强抢后台焦点）。
    TouchLastConnected(ssh_host.id);
    AnnounceSession(session, session_id);
    PushState();
  }

  void StartTransfer(const sshcore::SshHost& ssh_host, const std::string& title,
                     const std::vector<std::string>& argv) {
    std::wstring error;
    auto session = StartSession(ssh_host, "scp", title, argv, 100, 30, &error);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" + JsonStrW(error) +
               L"}");
      return;
    }
    AnnounceSession(session);
  }

  // --- SFTP 文件面板 ---
  void InitSftp() {
    const HWND notify = owner->hwnd_;
    sftp.Start(
        sftp_exe,
        [notify](SftpResult result) {
          auto* heap = new SftpResult(std::move(result));
          if (!PostMessageW(notify, kMsgSftpDone, 0,
                            reinterpret_cast<LPARAM>(heap))) {
            delete heap;
          }
        },
        [notify](SftpProgress progress) {
          auto* heap = new SftpProgress(progress);
          if (!PostMessageW(notify, kMsgSftpProgress, 0,
                            reinterpret_cast<LPARAM>(heap))) {
            delete heap;
          }
        });
  }

  bool EnqueueSftp(SftpJob job) {
    const sshcore::SshHost* found = FindHost(job.host_id);
    if (!found) {
      PushJson(L"{\"type\":\"sftp_error\",\"message\":" +
               JsonStrW(Tr("sftp_host_missing")) + L"}");
      return false;
    }
    job.host = *found;
    job.id = next_sftp_job_id++;
    if (job.kind == SftpJob::Kind::List) {
      latest_sftp_list_job_id = job.id;
    }
    static const char* kKindNames[] = {"list",   "mkdir", "rename",
                                       "remove", "upload", "download"};
    std::wstring json = L"{\"type\":\"sftp_queued\",\"id\":" +
                        std::to_wstring(job.id) + L",\"kind\":" +
                        JsonStr(kKindNames[static_cast<int>(job.kind)]) +
                        L",\"host_id\":" + JsonStr(job.host_id) +
                        L",\"remote_path\":" + JsonStr(job.remote_path) +
                        L",\"local_path\":" + JsonStrW(job.local_path) +
                        L"}";
    sftp.Enqueue(std::move(job));
    PushJson(json);
    return true;
  }

  // 本机文件入队上传（选择器/拖放共用）：目录跳过并明示，
  // 远端已有同名部分文件时由页面传 resume 标记走 reput。
  void EnqueueSftpUploads(const std::string& host_id,
                          const std::string& remote_dir,
                          const std::vector<std::wstring>& files,
                          const std::vector<std::string>& resume_names,
                          bool overwrite_confirmed = false) {
    int skipped_dirs = 0;
    for (const std::wstring& file : files) {
      const DWORD attrs = GetFileAttributesW(LongPathForWin32(file).c_str());
      if (attrs == INVALID_FILE_ATTRIBUTES) continue;
      if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        ++skipped_dirs;
        continue;
      }
      WIN32_FILE_ATTRIBUTE_DATA data{};
      long long size = 0;
      if (GetFileAttributesExW(LongPathForWin32(file).c_str(),
                               GetFileExInfoStandard, &data)) {
        size = (static_cast<long long>(data.nFileSizeHigh) << 32) |
               data.nFileSizeLow;
      }
      const size_t slash = file.find_last_of(L"\\/");
      const std::wstring base =
          slash == std::wstring::npos ? file : file.substr(slash + 1);
      const std::string base_utf8 = NarrowUtf8(base);
      SftpJob job;
      job.kind = SftpJob::Kind::Upload;
      job.host_id = host_id;
      job.local_path = file;
      job.remote_path = sshcore::RemoteJoin(remote_dir, base_utf8);
      job.total_size = size;
      job.resume = std::find(resume_names.begin(), resume_names.end(),
                             base_utf8) != resume_names.end();
      job.overwrite_confirmed = overwrite_confirmed;
      EnqueueSftp(std::move(job));
    }
    if (skipped_dirs > 0) {
      PushToast(TrFmt("sftp_skipped_dirs",
                      std::to_wstring(skipped_dirs)));
    }
  }

  // 本地目录列表（双栏左栏）：同步 FindFirstFile，条目封顶
  // 5000 防超大目录卡 UI；mtime 格式化与远端 ls 风格接近。
  void PushLocalList(const std::wstring& requested) {
    std::wstring dir = requested;
    if (dir.empty()) {
      wchar_t profile[MAX_PATH] = {};
      if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0) {
        dir = profile;
      } else {
        dir = L"C:\\";
      }
    }
    const DWORD attrs = GetFileAttributesW(LongPathForWin32(dir).c_str());
    std::wstring json = L"{\"type\":\"sftp_local_list\",\"dir\":" +
                        JsonStrW(dir) + L",\"entries\":[";
    bool first = true;
    int count = 0;
    bool truncated = false;
    bool list_error =
        (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY));
    if (!list_error) {
      WIN32_FIND_DATAW fd{};
      HANDLE find = FindFirstFileW(
          LongPathForWin32(JoinPath(dir, L"*")).c_str(), &fd);
      if (find != INVALID_HANDLE_VALUE) {
        do {
          const std::wstring name = fd.cFileName;
          if (name == L"." || name == L"..") continue;
          if (++count > 5000) { truncated = true; break; }
          if (!first) json += L",";
          first = false;
          const bool is_dir =
              (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
          const long long size =
              (static_cast<long long>(fd.nFileSizeHigh) << 32) |
              fd.nFileSizeLow;
          SYSTEMTIME st{};
          FileTimeToLocalFileTime(&fd.ftLastWriteTime,
                                  &fd.ftLastWriteTime);
          FileTimeToSystemTime(&fd.ftLastWriteTime, &st);
          wchar_t mtime[32];
          swprintf_s(mtime, L"%04d-%02d-%02d %02d:%02d", st.wYear,
                     st.wMonth, st.wDay, st.wHour, st.wMinute);
          json += L"{\"name\":" + JsonStrW(name) + L",\"is_dir\":";
          json += is_dir ? L"true" : L"false";
          json += L",\"size\":" + std::to_wstring(is_dir ? 0 : size);
          json += L",\"mtime\":" + JsonStrW(mtime) + L"}";
        } while (FindNextFileW(find, &fd));
        FindClose(find);
      } else {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_NO_MORE_FILES) {
          list_error = true;
        }
      }
    }
    json += L"],\"truncated\":";
    json += truncated ? L"true" : L"false";
    json += L",\"error\":";
    json += list_error ? JsonStrW(Tr("sftp_local_dir_missing")) : L"\"\"";
    json += L"}";
    PushJson(json);
  }

  void OnSftpDone(SftpResult* raw) {
    std::unique_ptr<SftpResult> result(raw);
    static const char* kKindNames[] = {"list",   "mkdir", "rename",
                                       "remove", "upload", "download"};
    std::wstring json = L"{\"type\":\"sftp_done\",\"id\":" +
                        std::to_wstring(result->id) + L",\"kind\":" +
                        JsonStr(kKindNames[static_cast<int>(result->kind)]) +
                        L",\"host_id\":" + JsonStr(result->host_id) +
                        L",\"ok\":";
    json += result->ok ? L"true" : L"false";
    json += L",\"cancelled\":";
    json += result->cancelled ? L"true" : L"false";
    json += L",\"error\":" + JsonStr(result->error);
    json += L",\"cwd\":" + JsonStr(result->cwd);
    json += L",\"remote_path\":" + JsonStr(result->remote_path);
    json += L",\"local_path\":" + JsonStrW(result->local_path);
    json += L",\"entries\":[";
    bool first = true;
    for (const sshcore::RemoteEntry& e : result->entries) {
      if (!first) json += L",";
      first = false;
      json += L"{\"name\":" + JsonStr(e.name) + L",\"is_dir\":";
      json += e.is_dir ? L"true" : L"false";
      json += L",\"is_link\":";
      json += e.is_link ? L"true" : L"false";
      json += L",\"link_target\":" + JsonStr(e.link_target);
      json += L",\"size\":" + std::to_wstring(e.size);
      json += L",\"mtime\":" + JsonStr(e.mtime);
      json += L",\"perms\":" + JsonStr(e.perms) + L"}";
    }
    json += L"],\"truncated\":";
    json += result->truncated ? L"true" : L"false";
    json += L"}";
    if (result->kind == SftpJob::Kind::List && result->ok &&
        result->id == latest_sftp_list_job_id) {
      sftp_panel_host_id = result->host_id;
      sftp_panel_dir = result->cwd;
    }
    PushJson(json);
  }

  void OnSftpProgress(SftpProgress* raw) {
    std::unique_ptr<SftpProgress> p(raw);
    PushJson(L"{\"type\":\"sftp_progress\",\"id\":" + std::to_wstring(p->id) +
             L",\"done_bytes\":" + std::to_wstring(p->done_bytes) +
             L",\"total_bytes\":" + std::to_wstring(p->total_bytes) +
             L",\"elapsed_ms\":" + std::to_wstring(p->elapsed_ms) + L"}");
  }

  // Explorer 拖放文件到窗口：面板打开时上传到当前远端目录，
  // 否则明示先打开文件面板（不静默丢弃）。
  void OnExternalFileDrop(const std::wstring& path) {
    if (sftp_panel_host_id.empty() || sftp_panel_dir.empty()) {
      PushToast(Tr("sftp_drop_hint"));
      return;
    }
    // 拖放上传同名确认走页面（页面有远端列表）：原生核查真实文件属性
    // （是否目录 + 字节大小）一并下发，不再由前端按左栏同名条目误猜。
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    bool is_dir = false;
    long long size = 0;
    if (GetFileAttributesExW(LongPathForWin32(path).c_str(),
                             GetFileExInfoStandard, &fad)) {
      is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      size = (static_cast<long long>(fad.nFileSizeHigh) << 32) |
             fad.nFileSizeLow;
    }
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring base =
        slash == std::wstring::npos ? path : path.substr(slash + 1);
    PushJson(L"{\"type\":\"sftp_external_drop\",\"local_path\":" +
             JsonStrW(path) + L",\"name\":" + JsonStrW(base) +
             L",\"is_dir\":" + (is_dir ? L"true" : L"false") +
             L",\"size\":" + std::to_wstring(size) + L"}");
  }

  void SaveWindowPlacement() {
    if (!owner->hwnd_ || IsIconic(owner->hwnd_)) return;
    EnsureStoreFreshFromSync();
    // 普通窗口直接取屏幕坐标；最大化/全屏态取工作区坐标 rcNormalPosition
    // 后换算为屏幕坐标，消除 Win10 顶部/左侧任务栏场景下每次重启窗口漂移。
    RECT rc{};
    if (!fullscreen && !IsZoomed(owner->hwnd_)) {
      if (!GetWindowRect(owner->hwnd_, &rc)) return;
    } else {
      if (fullscreen) {
        rc = pre_fs_wp.rcNormalPosition;
      } else {
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (!GetWindowPlacement(owner->hwnd_, &wp)) return;
        rc = wp.rcNormalPosition;
      }
      HMONITOR mon = MonitorFromWindow(owner->hwnd_, MONITOR_DEFAULTTONEAREST);
      if (!mon) mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{sizeof(mi)};
      if (mon && GetMonitorInfoW(mon, &mi)) {
        OffsetRect(&rc, mi.rcWork.left - mi.rcMonitor.left,
                   mi.rcWork.top - mi.rcMonitor.top);
      }
    }
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;
    store.data.settings.win_x = rc.left;
    store.data.settings.win_y = rc.top;
    store.data.settings.win_w = rc.right - rc.left;
    store.data.settings.win_h = rc.bottom - rc.top;
    store.Save(false);
  }

  // --- WebView2 ---
  bool CreateWebView();
  void ShowAccountLoginDialog();
  void DestroyWebView();
  void ResizeWebView();
  void OnWebMessage(const std::wstring& json);
  void RunDeferred(DeferredAction* action);
  void PickFiles(bool multi, const wchar_t* title,
                 std::vector<std::wstring>* out);
  bool PickFolder(std::wstring* out);
};

bool SshTerminalWindow::Impl::CreateWebView() {
  if (webview || web_creating || !owner->hwnd_) return webview != nullptr;
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SshTerminalWindow::HostProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);
    registered = true;
  }
  if (!host) {
    RECT rc{};
    GetClientRect(owner->hwnd_, &rc);
    host = CreateWindowExW(0, kHostClass, L"", WS_CHILD | WS_VISIBLE, 0, 0,
                           std::max<LONG>(rc.right, 200),
                           std::max<LONG>(rc.bottom, 200), owner->hwnd_,
                           nullptr, GetModuleHandleW(nullptr), owner);
    if (!host) return false;
    SetWindowLongPtrW(host, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(owner));
  }
  const std::wstring user_data = JoinPath(NativeDataDir(), L"webview2-deskterm");
  CreateDirectoryW(user_data.c_str(), nullptr);
  const auto alive_flag = alive;
  web_creating = true;
  const HWND expected_host = host;
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, user_data.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, alive_flag, expected_host](
              HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (!*alive_flag) return S_OK;
            if (FAILED(result) || !env || host != expected_host) {
              web_creating = false;
              return S_OK;
            }
            const HRESULT hr2 = env->CreateCoreWebView2Controller(
                host,
                Callback<
                    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [this, alive_flag, expected_host](
                        HRESULT result2,
                        ICoreWebView2Controller* ctrl) -> HRESULT {
                      if (!*alive_flag) {
                        if (ctrl) ctrl->Close();
                        return S_OK;
                      }
                      web_creating = false;
                      if (FAILED(result2) || !ctrl) return S_OK;
                      if (host != expected_host || controller) {
                        ctrl->Close();
                        return S_OK;
                      }
                      controller = ctrl;
                      ctrl->AddRef();
                      ICoreWebView2* web = nullptr;
                      ctrl->get_CoreWebView2(&web);
                      if (!web) {
                        ctrl->Close();
                        ctrl->Release();
                        controller = nullptr;
                        return S_OK;
                      }
                      webview = web;
                      {
                        ComPtr<ICoreWebView2Controller2> c2;
                        if (SUCCEEDED(ctrl->QueryInterface(IID_PPV_ARGS(&c2))) &&
                            c2) {
                          // DeskTerm 固定采用 Tabby 深色工作台配色，不随主程序桌面主题变化
                          COREWEBVIEW2_COLOR bg{};
                          bg.A = 255;
                          bg.R = 0x16;
                          bg.G = 0x19;
                          bg.B = 0x1F;
                          c2->put_DefaultBackgroundColor(bg);
                        }
                        // Explorer 拖放：文件以 file:// 导航到达，
                        // NavigationStarting 拦截转 SFTP 上传
                        // （OLE 在父窗收不到 Chromium 子窗的拖放）。
                        ComPtr<ICoreWebView2Controller4> c4;
                        if (SUCCEEDED(ctrl->QueryInterface(
                                IID_PPV_ARGS(&c4))) &&
                            c4) {
                          c4->put_AllowExternalDrop(TRUE);
                        }
                      }
                      // 关掉浏览器默认右键菜单/状态栏等非终端 UI；
                      // 快捷键口径由页面定死（见帮助）。
                      ComPtr<ICoreWebView2Settings> settings;
                      if (SUCCEEDED(web->get_Settings(&settings)) && settings) {
                        settings->put_AreDefaultContextMenusEnabled(FALSE);
                        settings->put_IsStatusBarEnabled(FALSE);
                        ComPtr<ICoreWebView2Settings3> settings3;
                        if (SUCCEEDED(settings->QueryInterface(
                                IID_PPV_ARGS(&settings3))) &&
                            settings3) {
                          settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
                        }
                      }
                      webguard::HardenSettings(web);
                      webguard::InstallNavigationGuards(
                          web, /*allow_app_desknote=*/false);
                      const std::wstring html_asset =
                          MistFindAssetHtml(L"ssh\\terminal.html");
                      const std::wstring self_path =
                          html_asset.empty() ? std::wstring()
                                             : CanonicalLocalPath(html_asset);
                      {
                        EventRegistrationToken nav_token{};
                        if (SUCCEEDED(web->add_NavigationStarting(
                            Callback<
                                ICoreWebView2NavigationStartingEventHandler>(
                                [this, alive_flag, self_path](
                                    ICoreWebView2*,
                                    ICoreWebView2NavigationStartingEventArgs*
                                        args) -> HRESULT {
                                  if (!*alive_flag || !args) return S_OK;
                                  LPWSTR uri_raw = nullptr;
                                  if (FAILED(args->get_Uri(&uri_raw)) ||
                                      !uri_raw) {
                                    return S_OK;
                                  }
                                  const std::wstring uri(uri_raw);
                                  CoTaskMemFree(uri_raw);
                                  if (_wcsnicmp(uri.c_str(), L"file:", 5) !=
                                      0) {
                                    return S_OK;
                                  }
                                  // 剥离查询/锚点并解码为规范本机路径再比对：
                                  // 兼容含括号路径（如 Program Files (x86)）及
                                  // 相对路径（..\assets），同时拦截外部同名文件。
                                  const size_t qpos = uri.find_first_of(L"?#");
                                  const std::wstring uri_base =
                                      qpos == std::wstring::npos
                                          ? uri
                                          : uri.substr(0, qpos);
                                  const std::wstring path =
                                      PathFromFileUri(uri_base);
                                  const std::wstring canon =
                                      path.empty() ? std::wstring()
                                                   : CanonicalLocalPath(path);
                                  if (!self_path.empty() && !canon.empty() &&
                                      _wcsicmp(canon.c_str(),
                                               self_path.c_str()) == 0) {
                                    return S_OK;
                                  }
                                  args->put_Cancel(TRUE);
                                  if (!path.empty()) {
                                    OnExternalFileDrop(path);
                                  }
                                  return S_OK;
                                })
                                .Get(),
                            &nav_token))) {
                          drop_token = nav_token.value;
                        }
                      }
                      ctrl->put_IsVisible(TRUE);
                      ResizeWebView();
                      EventRegistrationToken token{};
                      if (SUCCEEDED(web->add_WebMessageReceived(
                              Callback<
                                  ICoreWebView2WebMessageReceivedEventHandler>(
                                  [this, alive_flag](
                                      ICoreWebView2*,
                                      ICoreWebView2WebMessageReceivedEventArgs*
                                          args) -> HRESULT {
                                    if (!*alive_flag) return S_OK;
                                    std::wstring message;
                                    if (webguard::AcceptWebMessage(
                                            args,
                                            /*allow_app_desknote=*/false,
                                            /*max_chars=*/8u << 20,
                                            &message)) {
                                      OnWebMessage(message);
                                    }
                                    return S_OK;
                                  })
                                  .Get(),
                              &token))) {
                        msg_token = token.value;
                      }
                      const std::wstring html =
                          MistFindAssetHtml(L"ssh\\terminal.html");
                      if (html.empty()) {
                        web->NavigateToString(
                            L"<!DOCTYPE html><html><head><meta "
                            L"http-equiv=\"Content-Security-Policy\" "
                            L"content=\"default-src 'none'; style-src "
                            L"'unsafe-inline'\"></head><body "
                            L"style='font-family:"
                            L"Microsoft YaHei UI;padding:24px'>"
                            L"<h2>DeskTerm</h2><p>终端页面资产缺失"
                            L"（assets/ssh/terminal.html），请重新安装或"
                            L"重新编译。</p></body></html>");
                      } else {
                        std::wstring url = webguard::FileUrlFromPath(html);
                        WIN32_FILE_ATTRIBUTE_DATA fad{};
                        if (GetFileAttributesExW(
                                LongPathForWin32(html).c_str(),
                                GetFileExInfoStandard, &fad)) {
                          wchar_t q[48];
                          swprintf_s(q, L"?v=%lu",
                                     fad.ftLastWriteTime.dwLowDateTime);
                          url += q;
                        }
                        web->Navigate(url.c_str());
                      }
                      return S_OK;
                    })
                    .Get());
            if (FAILED(hr2)) web_creating = false;
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    web_creating = false;
    return false;
  }
  return true;
}

void SshTerminalWindow::Impl::DestroyWebView() {
  *alive = false;
  alive = std::make_shared<bool>(true);
  if (webview && msg_token != 0) {
    EventRegistrationToken t{msg_token};
    static_cast<ICoreWebView2*>(webview)->remove_WebMessageReceived(t);
    msg_token = 0;
  }
  if (webview && drop_token != 0) {
    EventRegistrationToken t{drop_token};
    static_cast<ICoreWebView2*>(webview)->remove_NavigationStarting(t);
    drop_token = 0;
  }
  if (controller) {
    static_cast<ICoreWebView2Controller*>(controller)->Close();
    static_cast<ICoreWebView2Controller*>(controller)->Release();
    controller = nullptr;
  }
  if (webview) {
    static_cast<ICoreWebView2*>(webview)->Release();
    webview = nullptr;
  }
  if (host) {
    DestroyWindow(host);
    host = nullptr;
  }
  web_creating = false;
  web_ready = false;
}

void SshTerminalWindow::Impl::ResizeWebView() {
  if (!host || !owner->hwnd_) return;
  RECT rc{};
  GetClientRect(owner->hwnd_, &rc);
  // 非最大化时在客户区顶部预留 4px（按 DPI 缩放）与标题栏同色的
  // 顶边缩放区，让顶层 WM_NCHITTEST 能命中 HTTOP/HTTOPLEFT/HTTOPRIGHT；
  // 最大化时归零，标签与窗口按钮贴齐屏幕最顶（Fitts 定律）。
  int top_inset = 0;
  if (!fullscreen && !IsZoomed(owner->hwnd_)) {
    const UINT dpi = GetDpiForWindow(owner->hwnd_);
    top_inset = MulDiv(4, dpi ? dpi : 96, 96);
  }
  const int w = std::max<int>(0, static_cast<int>(rc.right));
  const int h = std::max<int>(0, static_cast<int>(rc.bottom) - top_inset);
  MoveWindow(host, 0, top_inset, w, h, TRUE);
  if (controller) {
    RECT bounds{0, 0, w, h};
    static_cast<ICoreWebView2Controller*>(controller)->put_Bounds(bounds);
  }
}

void SshTerminalWindow::Impl::PickFiles(bool multi, const wchar_t* title,
                                        std::vector<std::wstring>* out) {
  ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                              CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) ||
      !dialog) {
    return;
  }
  DWORD options = 0;
  dialog->GetOptions(&options);
  options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST;
  if (multi) options |= FOS_ALLOWMULTISELECT;
  dialog->SetOptions(options);
  dialog->SetTitle(title);
  if (FAILED(dialog->Show(owner->hwnd_))) return;
  ComPtr<IShellItemArray> items;
  if (FAILED(dialog->GetResults(&items)) || !items) return;
  DWORD count = 0;
  items->GetCount(&count);
  for (DWORD i = 0; i < count; ++i) {
    ComPtr<IShellItem> item;
    if (FAILED(items->GetItemAt(i, &item)) || !item) continue;
    PWSTR path = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
      out->push_back(path);
      CoTaskMemFree(path);
    }
  }
}

bool SshTerminalWindow::Impl::PickFolder(std::wstring* out) {
  ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                              CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) ||
      !dialog) {
    return false;
  }
  DWORD options = 0;
  dialog->GetOptions(&options);
  dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
                     FOS_PATHMUSTEXIST);
  dialog->SetTitle(L"选择下载保存文件夹");
  if (FAILED(dialog->Show(owner->hwnd_))) return false;
  ComPtr<IShellItem> item;
  if (FAILED(dialog->GetResult(&item)) || !item) return false;
  PWSTR path = nullptr;
  if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) {
    return false;
  }
  *out = path;
  CoTaskMemFree(path);
  return true;
}

// 文件选择器等模态操作必须跳出 WebMessageReceived 回调执行
// （与 mist 对话框 on_deferred 同口径）。
void SshTerminalWindow::Impl::RunDeferred(DeferredAction* action) {
  std::unique_ptr<DeferredAction> guard(action);
  const sshcore::SshHost* found = FindHost(action->host_id);
  switch (action->kind) {
    case DeferredAction::Kind::WindowDrag: {
      // 跳出 WebMessageReceived COM 回调后再进系统拖拽模态循环，
      // 避免可重入卡死及吞掉标题栏双击最大化；兼容左手鼠标换键。
      const int primary_vk =
          GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
      if (owner->hwnd_ && (GetAsyncKeyState(primary_vk) & 0x8000) != 0) {
        ReleaseCapture();
        SendMessageW(owner->hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
      }
      return;
    }
    case DeferredAction::Kind::LogSave: {
      ComPtr<IFileSaveDialog> dialog;
      if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dialog))) ||
          !dialog) {
        return;
      }
      DWORD options = 0;
      dialog->GetOptions(&options);
      dialog->SetOptions(options | FOS_FORCEFILESYSTEM |
                         FOS_PATHMUSTEXIST | FOS_OVERWRITEPROMPT);
      dialog->SetTitle(Tr("ssh_log_pick_title").c_str());
      dialog->SetFileName(L"desktidy_session.log");
      dialog->SetDefaultExtension(L"log");
      if (FAILED(dialog->Show(owner->hwnd_))) return;
      ComPtr<IShellItem> item;
      if (FAILED(dialog->GetResult(&item)) || !item) return;
      PWSTR path = nullptr;
      if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) ||
          !path) {
        return;
      }
      const std::wstring target = path;
      CoTaskMemFree(path);
      PushToast(AtomicWriteUtf8File(target, action->text,
                                    /*keep_bak=*/false)
                    ? TrFmt("ssh_log_saved", target)
                    : Tr("ssh_log_save_fail"));
      return;
    }
    case DeferredAction::Kind::IdentityPick: {
      std::vector<std::wstring> files;
      PickFiles(false, L"选择 SSH 私钥文件", &files);
      if (!files.empty()) {
        PushJson(L"{\"type\":\"identity_picked\",\"path\":" +
                 JsonStrW(files.front()) + L"}");
      }
      return;
    }
    case DeferredAction::Kind::UploadPick: {
      if (!found) return;
      const sshcore::SshHost ssh_host = *found;
      std::vector<std::wstring> files;
      PickFiles(true, L"选择要上传的文件", &files);
      if (files.empty()) return;
      // scp 上传同名覆盖确认：无法预先列远端目录，列出文件名
      // 与目标目录明示「远端同名将被覆盖」后才发起。
      {
        std::wstring names;
        for (const std::wstring& f : files) {
          const size_t slash = f.find_last_of(L"\\/");
          if (!names.empty()) names += L"、";
          names += slash == std::wstring::npos ? f : f.substr(slash + 1);
        }
        const std::wstring target_dir =
            ssh_host.upload_dir.empty()
                ? L"远端 home 目录"  // i18n-exempt: deskterm status, no Tr key in this round
                : WidenUtf8(ssh_host.upload_dir);
        if (!MistConfirm(
                owner->hwnd_, Tr("sftp_overwrite_title").c_str(),
                (L"将上传 " + names + L" 到 " + target_dir +  // i18n-exempt: deskterm status, no Tr key in this round
                 L"。远端如有同名文件将被覆盖，确定继续吗？")  // i18n-exempt: deskterm status, no Tr key in this round
                    .c_str(),
                MistMsgTone::Warn)) {
          return;
        }
      }
      std::vector<std::string> local;
      for (const std::wstring& f : files) local.push_back(NarrowUtf8(f));
      StartTransfer(ssh_host, "上传 → " + ssh_host.name,
                    sshcore::BuildScpUploadArgs(NarrowUtf8(scp_exe), ssh_host,
                                                local, ssh_host.upload_dir));
      return;
    }
    case DeferredAction::Kind::AccountLogin: {
      ShowAccountLoginDialog();
      return;
    }
    case DeferredAction::Kind::AccountLogoutDone: {
      bool changed = false, switched = false, token_changed = false;
      RefreshLoginState(&changed, &switched, &token_changed);
      sync_verified = false;
      // 登出对账：清同步口令，绑定状态保留（同账号再登录续传）。
      SyncOp op;
      op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(op));
      PushSyncStatus();
      if (action->text == "fail") {
        // 期望账号已不是当前会话：没退成，按现值刷新不宣称登出。
        PushToast(L"当前账号已变化，未退出登录，请重新确认。");  // i18n-exempt: deskterm status
      } else {
        PushToast(L"已退出登录。本地主机与私钥保留，自动同步已停止；"
                  L"云端密文不受影响。");
      }
      return;
    }
    case DeferredAction::Kind::SftpUploadPick: {
      if (!found) return;
      std::vector<std::wstring> files;
      PickFiles(true, Tr("sftp_pick_upload_title").c_str(), &files);
      if (files.empty()) return;
      // 选择器上传同名确认：页面以 remote_names（换行分隔）带
      // 当前远端文件名，命中同名先确认覆盖，未确认不入队。
      std::vector<std::string> remote_names;
      {
        size_t pos = 0;
        while (pos <= action->text.size()) {
          const size_t nl = action->text.find('\n', pos);
          const std::string name = action->text.substr(
              pos, nl == std::string::npos ? std::string::npos
                                           : nl - pos);
          if (!name.empty()) remote_names.push_back(name);
          if (nl == std::string::npos) break;
          pos = nl + 1;
        }
      }
      std::wstring same_names;
      for (const std::wstring& file : files) {
        const size_t slash = file.find_last_of(L"\\/");
        const std::wstring base =
            slash == std::wstring::npos ? file : file.substr(slash + 1);
        if (std::find(remote_names.begin(), remote_names.end(),
                      NarrowUtf8(base)) != remote_names.end()) {
          if (!same_names.empty()) same_names += L"、";
          same_names += base;
        }
      }
      bool confirmed = same_names.empty();
      if (!confirmed) {
        confirmed = MistConfirm(
            owner->hwnd_, Tr("sftp_overwrite_title").c_str(),
            (L"远端已存在同名文件：" + same_names +  // i18n-exempt: deskterm status, no Tr key in this round
             L"，上传将覆盖。确定继续吗？")  // i18n-exempt: deskterm status
                .c_str(),
            MistMsgTone::Warn);
        if (!confirmed) return;
      }
      EnqueueSftpUploads(action->host_id, action->remote_path, files, {},
                         confirmed);
      return;
    }
    case DeferredAction::Kind::SftpLocalPick: {
      std::wstring folder;
      if (PickFolder(&folder) && !folder.empty()) {
        PushLocalList(folder);
      }
      return;
    }
    case DeferredAction::Kind::SftpDownloadPick: {
      if (!found) return;
      std::wstring folder;
      if (!PickFolder(&folder)) return;
      SftpJob job;
      job.kind = SftpJob::Kind::Download;
      job.host_id = action->host_id;
      job.remote_path = action->remote_path;
      // 落盘名净化 + canonicalize 在所选目录内；覆盖确认按
      // 最终路径（净化后），穿越目标无确认覆盖不再发生。
      bool collision_renamed = false;
      job.local_path = SanitizedDownloadPath(folder, action->remote_path,
                                             &collision_renamed);
      if (job.local_path.empty()) {
        PushToast(L"下载落盘路径不合法，已拒绝。");  // i18n-exempt: deskterm status, no Tr key in this round
        return;
      }
      if (collision_renamed) {
        PushToast(L"文件名净化后与已有文件重名，已改存为：" +  // i18n-exempt: deskterm status, no Tr key in this round
                  job.local_path);  // i18n-exempt: deskterm status
      }
      const bool final_exists =
          GetFileAttributesW(LongPathForWin32(job.local_path).c_str()) !=
          INVALID_FILE_ATTRIBUTES;
      const std::wstring part = job.local_path + L".part";
      const bool part_exists =
          GetFileAttributesW(LongPathForWin32(part).c_str()) !=
          INVALID_FILE_ATTRIBUTES;
      if ((final_exists || part_exists) && !action->overwrite_confirmed &&
          !MistConfirm(owner->hwnd_, Tr("sftp_overwrite_title").c_str(),
                       TrFmt("sftp_overwrite_body", job.local_path).c_str(),
                       MistMsgTone::Warn)) {
        return;
      }
      job.overwrite_confirmed =
          action->overwrite_confirmed || final_exists || part_exists;
      job.total_size = action->total_size;
      job.remote_mtime = action->remote_mtime;
      // 本机已有 .part → 请求续传，元数据比对在 SftpManager。
      WIN32_FILE_ATTRIBUTE_DATA data{};
      if (GetFileAttributesExW(LongPathForWin32(part).c_str(),
                               GetFileExInfoStandard, &data)) {
        const long long have =
            (static_cast<long long>(data.nFileSizeHigh) << 32) |
            data.nFileSizeLow;
        job.resume = have > 0 && action->total_size > 0 &&
                     have < action->total_size;
      }
      EnqueueSftp(std::move(job));
      return;
    }
    case DeferredAction::Kind::DownloadPick: {
      if (!found) return;
      const sshcore::SshHost ssh_host = *found;
      std::wstring folder;
      if (!PickFolder(&folder)) return;
      // scp 下载同名覆盖确认：按远端 basename 拼本地目标，
      // 已存在先确认（scp 直接覆盖，无 .part 保护）。
      {
        const std::string base =
            sshcore::RemoteBaseName(action->remote_path);
        const std::wstring target =
            JoinPath(folder, WidenUtf8(base));
        if (!base.empty() &&
            GetFileAttributesW(LongPathForWin32(target).c_str()) !=
                INVALID_FILE_ATTRIBUTES &&
            !MistConfirm(owner->hwnd_,
                         Tr("sftp_overwrite_title").c_str(),
                         TrFmt("sftp_overwrite_body", target).c_str(),
                         MistMsgTone::Warn)) {
          return;
        }
      }
      StartTransfer(ssh_host, "下载 ← " + ssh_host.name,
                    sshcore::BuildScpDownloadArgs(
                        NarrowUtf8(scp_exe), ssh_host, action->remote_path,
                        NarrowUtf8(folder)));
      return;
    }
  }
}

// 账号登录框：与 DeskNote ShowAccountLoginDialog 同款资产与接口
// （dialogs/account_login.html + VaultHttpLoginEx / 浏览器一键
// 登录，共享会话文件）。未登录时主机/私钥纯本地 DPAPI 存储、
// 功能完整；登录只解锁同步到账号，自动同步仍默认关、首次开启
// 需用户明确确认（页面侧），登录本身不上传任何私钥。
void SshTerminalWindow::Impl::ShowAccountLoginDialog() {
  const std::wstring html =
      MistFindAssetHtml(L"dialogs\\account_login.html");
  if (html.empty()) {
    PushToast(Tr("login_asset_missing"));
    return;
  }
  struct AuthState {
    std::mutex mu;
    bool busy = false;
    std::wstring reply;
    bool close = false;
    bool ok = false;
    // 成功 reply 已发、等页面落盘记住账号后 ack 再关窗
    // （与 DeskNote/验证器同口径）；ack 不来时兜底超时关窗。
    bool awaiting_remember_ack = false;
  };
  auto auth = std::make_shared<AuthState>();
  MistWebDialog dlg;
  dlg.owner = owner->hwnd_;
  dlg.frameless = true;
  dlg.user_data_subdir = L"webview2-mist-account-login";
  dlg.html_path = html;
  dlg.build_state = []() -> std::wstring {
    return std::wstring(
               L"{\"type\":\"state\",\"mode\":\"login\",\"lang\":\"") +
           MistJsonEscape(WidenUtf8(CurrentLang())) + L"\"}";
  };
  dlg.on_message = [&, auth](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") return false;
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"resize") {
      // 登录页新骨架高度 544、横幅出现时 588，页面以
      // {id:'resize', height} 请求宿主长高（验证器框同款协议）。
      // height 是 @96 DPI 设计值：钳制 400–640 后按窗口 DPI
      // 缩放，保持中心不动并钳在工作区内。
      const int want = MistJsonIntField(json, L"height", 0);
      if (dlg.hwnd && want > 0) {
        const int clamped = std::max(400, std::min(640, want));
        const UINT dpi = GetDpiForWindow(dlg.hwnd);
        const int target_h = MulDiv(clamped, dpi ? dpi : 96, 96);
        RECT rc{};
        if (GetWindowRect(dlg.hwnd, &rc)) {
          const int w = rc.right - rc.left;
          const int center_y = (rc.top + rc.bottom) / 2;
          int y = center_y - target_h / 2;
          HMONITOR mon =
              MonitorFromWindow(dlg.hwnd, MONITOR_DEFAULTTONEAREST);
          MONITORINFO mi{};
          mi.cbSize = sizeof(mi);
          if (GetMonitorInfoW(mon, &mi)) {
            const int max_y = mi.rcWork.bottom - target_h;
            if (y > max_y) y = max_y;
            if (y < mi.rcWork.top) y = mi.rcWork.top;
          }
          SetWindowPos(dlg.hwnd, nullptr, rc.left, y, w, target_h,
                       SWP_NOZORDER | SWP_NOACTIVATE);
        }
      }
      return false;
    }
    if (id == L"remember_ack") {
      std::lock_guard<std::mutex> lk(auth->mu);
      if (!auth->awaiting_remember_ack) return false;  // 陈旧 ack 不关窗
      auth->awaiting_remember_ack = false;
      return true;
    }
    if (id == L"cancel") {
      std::lock_guard<std::mutex> lk(auth->mu);
      return !auth->busy;
    }
    if (id == L"register") {
      MistWebDialogPostJson(
          &dlg,
          std::wstring(L"{\"type\":\"result\",\"ok\":false,\"error\":\"") +
              MistJsonEscape(Tr("login_register_closed")) + L"\"}");
      return false;
    }
    if (id == L"browser_cancel") {
      VaultHttpCancelBrowserHandoff();
      return false;
    }
    if (id == L"browser_reopen") {
      VaultHttpReopenBrowserHandoff();
      return false;
    }
    if (id != L"login" && id != L"browser_login") return false;
    {
      std::lock_guard<std::mutex> lk(auth->mu);
      if (auth->busy) return false;
      auth->busy = true;
    }
    const std::wstring login = MistJsonStringField(json, L"login");
    std::wstring pass = MistJsonStringField(json, L"pass");
    const bool browser = id == L"browser_login";
    const HWND hwnd = dlg.hwnd;
    std::thread([auth, login, pass = std::move(pass), browser, hwnd]() mutable {
      std::wstring reply;
      bool ok = false;
      if (browser) {
        std::wstring err;
        ok = VaultHttpBrowserHandoffLogin(&err);
        if (!ok) {
          reply = L"{\"type\":\"result\",\"ok\":false,\"error\":\"" +
                  MistJsonEscape(err.empty()
                                     ? Tr("login_browser_failed_cancel")
                                     : err) +
                  L"\"}";
        }
      } else {
        VaultLoginError lerr = VaultLoginError::None;
        ok = VaultHttpLoginEx(login, pass, &lerr);
        if (!ok) {
          const char* err_key = "login_err_credentials";
          if (lerr == VaultLoginError::Network) {
            err_key = "login_err_network";
          } else if (lerr == VaultLoginError::Empty) {
            err_key = "login_err_empty";
          } else if (lerr == VaultLoginError::SessionChanged) {
            err_key = "login_err_session_changed";
          }
          reply = L"{\"type\":\"result\",\"ok\":false,\"error\":\"" +
                  MistJsonEscape(Tr(err_key)) + L"\"}";
        }
      }
      if (!pass.empty()) {
        SecureZeroMemory(pass.data(), pass.size() * sizeof(wchar_t));
        pass.clear();
      }
      if (ok) {
        // 带实际登录账号，页面记住账号记授权账号而非输入框旧值。
        reply = L"{\"type\":\"result\",\"ok\":true,\"login\":" +
                JsonStrW(VaultHttpSessionLogin()) + L"}";
      }
      {
        std::lock_guard<std::mutex> lk(auth->mu);
        auth->busy = false;
        auth->reply = std::move(reply);
        auth->ok = ok;
        auth->close = ok;
      }
      if (hwnd) PostMessageW(hwnd, WM_APP + 81, 1, 0);
    }).detach();
    return false;
  };
  dlg.on_deferred = [&, auth](WPARAM op, LPARAM) {
    if (op != 1) return;
    std::wstring reply;
    bool close_after = false;
    {
      std::lock_guard<std::mutex> lk(auth->mu);
      reply.swap(auth->reply);
      close_after = auth->close;
    }
    if (!reply.empty()) MistWebDialogPostJson(&dlg, reply);
    if (close_after) {
      // 页面 ack 后关窗：立即关窗会与页面 localStorage 落盘
      // 竞态，记住账号可能丢失。800ms 无 ack 兜底关窗。
      {
        std::lock_guard<std::mutex> lk(auth->mu);
        auth->awaiting_remember_ack = true;
      }
      const HWND hwnd = dlg.hwnd;
      std::thread([auth, hwnd] {
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        bool still_waiting = false;
        {
          std::lock_guard<std::mutex> lk(auth->mu);
          still_waiting = auth->awaiting_remember_ack;
          auth->awaiting_remember_ack = false;
        }
        if (still_waiting && hwnd && IsWindow(hwnd)) {
          PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
      }).detach();
    }
  };
  const std::wstring login_title = Tr("login_title_account");
  MistWebDialogRun(&dlg, login_title.c_str(), 400, 544);
  bool login_ok = false;
  {
    bool still_busy = false;
    {
      std::lock_guard<std::mutex> lk(auth->mu);
      still_busy = auth->busy;
      login_ok = auth->ok;
    }
    // 对话框关闭时若后台浏览器授权仍在监听，立即取消回环等待。
    if (still_busy) VaultHttpCancelBrowserHandoff();
  }
  bool changed = false, switched = false, token_changed = false;
  RefreshLoginState(&changed, &switched, &token_changed);
  const bool newly_signed_in =
      sync_logged_in && (login_ok || changed || token_changed);
  if (newly_signed_in) {
    // 登录后先与绑定账号对账：换了账号则重置旧状态并要求重新
    // 确认，绝不沿用旧账号 vv/dirty 自动上传到新账号。
    SyncOp op;
    op.kind = SyncOp::Kind::AccountChanged;
    EnqueueSyncOp(std::move(op));
  }
  PushSyncStatus();
  if (newly_signed_in) {
    // 首次登录本地已有数据：不静默上传/覆盖，引导到同步弹窗
    // 明确选择开启同步（核对/冲突保留两份）或拉取恢复。
    // login 随消息带给页面，toast/引导标题带账号名（全名）。
    PushJson(L"{\"type\":\"account_logged_in\",\"login\":" +
             JsonStr(sync_login) + L"}");
  }
}

void SshTerminalWindow::Impl::OnWebMessage(const std::wstring& json) {
  const std::wstring type = MistJsonStringField(json, L"type");
  auto defer = [this](DeferredAction::Kind kind, const std::string& host_id,
                      const std::string& remote_path = "") {
    auto* action = new DeferredAction{kind, host_id, remote_path};
    if (!PostMessageW(owner->hwnd_, kMsgDeferred, 0,
                      reinterpret_cast<LPARAM>(action))) {
      delete action;
    }
  };

  if (type == L"window_drag") {
    // 页面标题栏空白区拖拽：延后到消息循环执行系统标题栏拖拽
    // （绝不在 WebMessageReceived 回调内同步进入模态拖拽循环）。
    defer(DeferredAction::Kind::WindowDrag, "");
  } else if (type == L"window_min") {
    ShowWindow(owner->hwnd_, SW_MINIMIZE);
  } else if (type == L"window_toggle_max") {
    if (fullscreen) {
      ToggleFullscreen();
    } else {
      ShowWindow(owner->hwnd_,
                 IsZoomed(owner->hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
    }
  } else if (type == L"window_toggle_fullscreen") {
    ToggleFullscreen();
  } else if (type == L"window_close") {
    PostMessageW(owner->hwnd_, WM_CLOSE, 0, 0);
  } else if (type == L"ready") {
    web_ready = true;
    PushState();
    PushSyncStatus();
  } else if (type == L"connect") {
    ConnectHost(NarrowUtf8(MistJsonStringField(json, L"host_id")),
                MistJsonIntField(json, L"cols", 100),
                MistJsonIntField(json, L"rows", 30));
  } else if (type == L"connect_quick") {
    ConnectQuick(NarrowUtf8(MistJsonStringField(json, L"text")),
                 JsonBoolField(json, L"save"),
                 MistJsonIntField(json, L"cols", 100),
                 MistJsonIntField(json, L"rows", 30));
  } else if (type == L"test_connection") {
    TestConnection(NarrowUtf8(MistJsonStringField(json, L"host")),
                   MistJsonIntField(json, L"port", 22));
  } else if (type == L"generate_key") {
    GenerateKey();
  } else if (type == L"copy_public_key") {
    CopyPublicKey(NarrowUtf8(MistJsonStringField(json, L"identity_file")));
  } else if (type == L"known_hosts_list") {
    ListKnownHosts();
  } else if (type == L"known_hosts_remove") {
    RemoveKnownHost(NarrowUtf8(MistJsonStringField(json, L"name")));
  } else if (type == L"save_session_log") {
    // 手动导出当前回滚（默认不记录、不落盘）：文本上限 4MiB，
    // 截断时回退到完整 UTF-8 字符边界避免末尾出现非法多字节残片。
    std::string text = NarrowUtf8(MistJsonStringField(json, L"text"));
    constexpr size_t kMaxLogBytes = 4 * 1024 * 1024;
    if (text.size() > kMaxLogBytes) {
      size_t cut = kMaxLogBytes;
      while (cut > 0 &&
             (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
      }
      text.resize(cut);
    }
    auto* action = new DeferredAction{DeferredAction::Kind::LogSave, "",
                                      ""};
    action->text = std::move(text);
    if (!PostMessageW(owner->hwnd_, kMsgDeferred, 0,
                      reinterpret_cast<LPARAM>(action))) {
      delete action;
    }
  } else if (type == L"reconnect") {
    ReconnectSession(MistJsonIntField(json, L"session", -1),
                     MistJsonIntField(json, L"cols", 100),
                     MistJsonIntField(json, L"rows", 30));
  } else if (type == L"duplicate_session") {
    // 复制会话：以原会话 host 快照新开一页，补齐主机校验与私钥缺失预检。
    std::shared_ptr<Session> old =
        FindSession(MistJsonIntField(json, L"session", -1));
    if (old && old->kind == "ssh") {
      const sshcore::SshHost fresh = FreshHostForSession(old);
      const std::string verr = sshcore::ValidateHost(fresh);
      if (!verr.empty()) {
        PushToast(TrFmt("ssh_err_invalid_host", WidenUtf8(verr)));
        return;
      }
      const int cols = MistJsonIntField(json, L"cols", 100);
      const int rows = MistJsonIntField(json, L"rows", 30);
      if (HandleMissingIdentityKey(fresh, cols, rows,
                                   /*after_restore=*/false)) {
        return;
      }
      std::wstring error;
      auto session = StartSession(
          fresh, "ssh", old->title,
          sshcore::BuildSshArgs(NarrowUtf8(ssh_exe), fresh),
          cols, rows, &error);
      if (!session) {
        PushJson(L"{\"type\":\"session_error\",\"message\":" +
                 JsonStrW(error) + L"}");
      } else {
        AnnounceSession(session);
      }
    }
  } else if (type == L"command_fill") {
    // 常用命令填入守卫：终端停在密码/确认提示时拒绝（命令会
    // 被当密码/答案提交）；填入前 Ctrl-U 清当前输入行，避免
    // 与半行拼接误执行。命令文本仍按常用命令校验（单行无
    // 控制字符），页面传来的任意文本不直达终端。
    std::shared_ptr<Session> session =
        FindSession(MistJsonIntField(json, L"session", -1));
    if (!session || session->exited.load()) return;
    const std::string text =
        NarrowUtf8(MistJsonStringField(json, L"text"));
    const bool run = JsonBoolField(json, L"run");
    sshcore::CommonCommand probe{"probe", "probe", text};
    if (!sshcore::ValidateCommonCommands({probe}).empty()) return;
    {
      std::lock_guard<std::mutex> lk(session->tail_mu);
      if (sshcore::StartupPromptBlocked(session->output_tail)) {
        PushToast(Tr("ssh_command_blocked_prompt"));
        return;
      }
    }
    if (session->startup_armed && session->startup_next == 0) {
      session->startup_armed = false;
      PushToast(Tr("ssh_startup_disarmed_manual"));
    }
    std::lock_guard<std::mutex> lk(session->in_mu);
    if (session->in_queue.size() > 4 * 1024 * 1024) return;
    session->in_queue += "\x15";  // Ctrl-U 清行
    session->in_queue += text;
    if (run) session->in_queue += "\r";
    session->in_cv.notify_one();
  } else if (type == L"output_ack") {
    std::shared_ptr<Session> session =
        FindSession(MistJsonIntField(json, L"session", -1));
    if (!session) return;
    if (session->out_in_flight > 0) --session->out_in_flight;
    session->out_last_ack_ms = NowMs();
    if (!session->out_queue.empty()) DrainOutput(session->id);
  } else if (type == L"input") {
    std::shared_ptr<Session> session =
        FindSession(MistJsonIntField(json, L"session", -1));
    if (!session || session->exited.load()) return;
    std::string bytes;
    if (!sshcore::Base64Decode(
            NarrowUtf8(MistJsonStringField(json, L"data_b64")), &bytes) ||
        bytes.empty()) {
      return;
    }
    // 单块上限 1MiB（大粘贴明示拒绝，不静默丢/不冻结 UI）。
    if (bytes.size() > 1024 * 1024) {
      PushToast(Tr("ssh_paste_too_large"));
      return;
    }
    // 广播副本守卫：目标会话停在密码/确认提示时暂停接收广播
    // 输入（防密码广播进 sudo/yes-no 提示），页签标示由页面做。
    if (JsonBoolField(json, L"broadcast")) {
      std::lock_guard<std::mutex> lk(session->tail_mu);
      if (sshcore::StartupPromptBlocked(session->output_tail)) {
        PushJson(L"{\"type\":\"session_broadcast_blocked\",\"session\":" +
                 std::to_wstring(session->id) + L"}");
        return;
      }
    }
    // 手动输入解除启动命令武装：防启动命令拼到用户半行后
    // 一起执行或打进 vim。仅首行未发时（已开始发送不打断）。
    // 例外 1：xterm.js 响应 ConPTY/远端查询自动回送的终端协议应答
    // （如 CPR ESC[1;1R、DA1 ESC[?1;2c、Focus ESC[I/O、OSC/DCS 应答）
    // 不是用户手动输入，绝不解除自动命令。
    // 例外 2：停在交互提示（密码/口令/确认/验证码）时，用户敲的
    // 正是在答提示，不解除武装；首行判定会等提示符回来再发。
    const bool is_proto_reply = sshcore::IsTerminalProtocolReply(bytes);
    bool at_interactive_prompt = false;
    if (!is_proto_reply) {
      std::lock_guard<std::mutex> lk(session->tail_mu);
      at_interactive_prompt =
          sshcore::StartupPromptBlocked(session->output_tail);
    }
    if (session->startup_armed && session->startup_next == 0 &&
        !is_proto_reply && !at_interactive_prompt) {
      session->startup_armed = false;
      PushToast(Tr("ssh_startup_disarmed_manual"));
    }
    // 输入不落日志（可能含密码）。队列封顶防页面异常灌爆。
    {
      std::lock_guard<std::mutex> lk(session->in_mu);
      if (session->in_queue.size() + bytes.size() > 4 * 1024 * 1024) {
        PushToast(Tr("ssh_paste_too_large"));
        return;
      }
      session->in_queue += bytes;
    }
    session->in_cv.notify_one();
  } else if (type == L"resize") {
    std::shared_ptr<Session> session =
        FindSession(MistJsonIntField(json, L"session", -1));
    if (!session) return;
    const int cols = std::max(20, std::min(500, MistJsonIntField(json, L"cols", session->cols)));
    const int rows = std::max(5, std::min(200, MistJsonIntField(json, L"rows", session->rows)));
    if (cols != session->cols || rows != session->rows) {
      session->cols = cols;
      session->rows = rows;
      const COORD size{static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
      std::lock_guard<std::mutex> lk(session->hpcon_mu);
      if (session->hpcon) ConPty().resize(session->hpcon, size);
    }
  } else if (type == L"close_session") {
    std::shared_ptr<Session> session =
        FindSession(MistJsonIntField(json, L"session", -1));
    if (session) TeardownSession(session, true);
  } else if (type == L"save_host") {
    if (SyncConflictPending()) {
      PushJson(L"{\"type\":\"form_error\",\"conflict_blocked\":true,"
               L"\"message\":" +
               JsonStrW(Tr("ssh_conflict_edit_blocked")) + L"}");
      return;
    }
    if (SyncBusyBlockingLocalEdit()) {
      PushJson(L"{\"type\":\"form_error\",\"message\":\"同步进行中，"
               L"请稍候再保存主机。\"}");
      return;
    }
    EnsureStoreFreshFromSync();
    sshcore::SshHost ssh_host;
    ssh_host.id = NarrowUtf8(MistJsonStringField(json, L"id"));
    ssh_host.name = NarrowUtf8(MistJsonStringField(json, L"name"));
    ssh_host.host = NarrowUtf8(MistJsonStringField(json, L"host"));
    ssh_host.port = MistJsonIntField(json, L"port", 0);
    ssh_host.user = NarrowUtf8(MistJsonStringField(json, L"user"));
    ssh_host.auth_mode = NarrowUtf8(MistJsonStringField(json, L"auth_mode"));
    ssh_host.password = ssh_host.auth_mode == "password"
                            ? NarrowUtf8(MistJsonStringField(json, L"password"))
                            : std::string();
    ssh_host.identity_file = NarrowUtf8(MistJsonStringField(json, L"identity_file"));
    ssh_host.jump = NarrowUtf8(MistJsonStringField(json, L"jump"));
    ssh_host.local_forwards = NarrowUtf8(MistJsonStringField(json, L"local_forwards"));
    ssh_host.remote_forwards = NarrowUtf8(MistJsonStringField(json, L"remote_forwards"));
    ssh_host.group = NarrowUtf8(MistJsonStringField(json, L"group"));
    ssh_host.favorite = JsonBoolField(json, L"favorite");
    ssh_host.tags = NarrowUtf8(MistJsonStringField(json, L"tags"));
    ssh_host.dynamic_forwards =
        NarrowUtf8(MistJsonStringField(json, L"dynamic_forwards"));
    ssh_host.keepalive = NarrowUtf8(MistJsonStringField(json, L"keepalive"));
    ssh_host.auto_reconnect = JsonBoolField(json, L"auto_reconnect");
    ssh_host.agent_forward = JsonBoolField(json, L"agent_forward");
    ssh_host.upload_dir = NarrowUtf8(MistJsonStringField(json, L"upload_dir"));
    ssh_host.note = NarrowUtf8(MistJsonStringField(json, L"note"));
    ssh_host.startup_commands =
        NarrowUtf8(MistJsonStringField(json, L"startup_commands"));
    ssh_host.startup_enabled =
        JsonBoolFieldDefault(json, L"startup_enabled", true);
    const std::string err = sshcore::ValidateHost(ssh_host);
    if (!err.empty()) {
      PushJson(L"{\"type\":\"form_error\",\"message\":" +
               JsonStrW(WidenUtf8(err)) + L"}");
      return;
    }
    bool replaced = false;
    bool content_changed = true;
    bool fingerprint_changed = false;
    std::string old_identity;
    for (sshcore::SshHost& existing : store.data.hosts) {
      if (!ssh_host.id.empty() && existing.id == ssh_host.id) {
        ssh_host.last_connected = existing.last_connected;
        old_identity = existing.identity_file;
        // 无变化保存不打戳（与命令同口径）：原样保存不能在
        // 合并裁决里压过另一设备的真实编辑。
        content_changed = !sshsync::HostContentEqual(existing, ssh_host);
        fingerprint_changed =
            sshcore::HostConnectionFingerprint(existing) !=
            sshcore::HostConnectionFingerprint(ssh_host);
        ssh_host.updated_at =
            content_changed ? NowUnixSec() : existing.updated_at;
        existing = ssh_host;
        replaced = true;
        break;
      }
    }
    if (!replaced) ssh_host.updated_at = NowUnixSec();
    if (!replaced) {
      if (store.data.hosts.size() >= sshcore::kMaxLocalHosts) {
        PushJson(L"{\"type\":\"form_error\",\"message\":\"主机数量已达上限（512 台），请先删除不用的主机。\"}");  // i18n-exempt: deskterm status, no Tr key in this round
        return;
      }
      ssh_host.id = NewSshHostId();
      store.data.hosts.push_back(ssh_host);
    }
    if (!store.Save(false)) {
      PushJson(L"{\"type\":\"form_error\",\"message\":\"保存失败：主机库"
               L"处于保护模式或 DPAPI 加密失败，未写入磁盘。\"}");
      store.Load();  // 回滚内存到磁盘状态，避免假保存
      PushState();
      return;
    }
    if (fingerprint_changed && sftp.HasPendingForHost(ssh_host.id)) {
      // 连接指纹已变：排队/执行中的 SFTP 任务按旧指纹操作
      // 旧服务器，保守全取消并明示（跨线程回查 store 锁口径
      // 复杂，取消+提示是安全侧）。
      sftp.CancelAll();
      PushToast(L"主机连接配置已变更，已取消排队中的文件传输任务，"  // i18n-exempt: deskterm status, no Tr key in this round
                L"请重新发起。");  // i18n-exempt: deskterm status
    }
    NotifySshSyncChanged();
    PushSyncStatus();
    PushJson(L"{\"type\":\"host_saved\",\"id\":" + JsonStr(ssh_host.id) + L"}");
    // 新选/更换私钥：按同步状态明示去向——已开同步自动加密
    // 上传替换云端，未登录/未开启/未解锁明确仅本地并给入口，
    // 不静默假装已上云。判定口径见 EvaluateKeyCloudAction。
    if (!ssh_host.identity_file.empty() &&
        ssh_host.identity_file != old_identity) {
      const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
      const sshsync::KeyCloudAction action =
          sshsync::EvaluateKeyCloudAction(sync_logged_in, snap.enabled,
                                          snap.unlocked,
                                          snap.needs_reconfirm);
      if (action == sshsync::KeyCloudAction::NeedLogin) {
        // 未登录不弹登录模态：只中性提示私钥已保存在本机
        // （文案走页面词表 code）。
        PushJson(L"{\"type\":\"toast\",\"code\":\"key_saved_local\"}");
      } else {
        PushJson(L"{\"type\":\"key_sync_notice\",\"action\":" +
                 JsonStr(sshsync::KeyCloudActionName(action)) + L"}");
      }
    }
    PushState();
  } else if (type == L"delete_host") {
    if (SyncConflictPending()) {
      PushJson(L"{\"type\":\"toast\",\"conflict_blocked\":true,"
               L"\"message\":" +
               JsonStrW(Tr("ssh_conflict_edit_blocked")) + L"}");
      return;
    }
    if (SyncBusyBlockingLocalEdit()) {
      PushToast(L"同步进行中，请稍候再删除主机。");
      return;
    }
    EnsureStoreFreshFromSync();
    const std::string id = NarrowUtf8(MistJsonStringField(json, L"id"));
    auto& hosts = store.data.hosts;
    const size_t before = hosts.size();
    hosts.erase(std::remove_if(hosts.begin(), hosts.end(),
                               [&](const sshcore::SshHost& h) {
                                 return h.id == id;
                               }),
                hosts.end());
    sshcore::TombstonePruneResult tomb_prune;
    if (hosts.size() != before && !id.empty()) {
      // 删除墓碑随同步包传播，防另一设备旧包复活已删主机。
      // 统一入口去重+过期清理+超限丢最旧。
      const long long now = NowUnixSec();
      tomb_prune = sshcore::AddTombstone(&store.data.tombstones,
                                         "host", id, now, now);
      if (sftp.HasPendingForHost(id)) {
        sftp.CancelAll();
        PushToast(L"主机已删除，已取消排队中的文件传输任务。");  // i18n-exempt: deskterm status
      }
    }
    if (!store.Save(true)) {  // 用户显式删除，允许删到空
      PushToast(L"删除失败：主机库处于保护模式，未写入磁盘。");
      store.Load();
    } else {
      if (tomb_prune.dropped_oldest > 0) {
        PushToast(L"删除记录超过上限，已丢弃最旧的 " +  // i18n-exempt: deskterm status, no Tr key in this round
                  std::to_wstring(tomb_prune.dropped_oldest) +
                  L" 条，极旧的删除可能被旧设备复活，请升级旧设备。");  // i18n-exempt: deskterm status
      }
      NotifySshSyncChanged();
      PushSyncStatus();
    }
    PushState();
  } else if (type == L"save_commands") {
    // 常用命令整表保存（增删改排序都在页面完成，顺序即数组
    // 顺序）；随主机库落盘并通知同步（登录+口令后自动上云，
    // 未登录本地保存、登录后合并口径与主机一致）。
    if (SyncConflictPending()) {
      PushJson(L"{\"type\":\"commands_error\","
               L"\"conflict_blocked\":true,\"message\":" +
               JsonStrW(Tr("ssh_conflict_edit_blocked")) + L"}");
      return;
    }
    if (SyncBusyBlockingLocalEdit()) {
      PushJson(L"{\"type\":\"commands_error\",\"message\":" +
               JsonStrW(Tr("ssh_commands_sync_busy")) + L"}");
      return;
    }
    EnsureStoreFreshFromSync();
    std::vector<sshcore::CommonCommand> commands;
    std::string err;
    const std::string raw =
        NarrowUtf8(MistJsonStringField(json, L"commands_json"));
    if (!sshcore::ParseCommonCommandsJson(raw, &commands, &err,
                                          /*allow_empty_id=*/true)) {
      PushJson(L"{\"type\":\"commands_error\",\"message\":" +
               JsonStrW(WidenUtf8(err)) + L"}");
      return;
    }
    for (sshcore::CommonCommand& c : commands) {
      if (c.id.empty()) c.id = NewSshHostId();
    }
    err = sshcore::ValidateCommonCommands(commands);
    if (!err.empty()) {
      PushJson(L"{\"type\":\"commands_error\",\"message\":" +
               JsonStrW(WidenUtf8(err)) + L"}");
      return;
    }
    {
      // 编辑打戳：新命令/内容变化打戳，未变保留原戳；被删命令
      // 留墓碑随同步传播。
      const long long now = NowUnixSec();
      for (sshcore::CommonCommand& c : commands) {
        bool unchanged = false;
        for (const sshcore::CommonCommand& old : store.data.commands) {
          if (old.id == c.id && old.name == c.name &&
              old.command == c.command) {
            c.updated_at = old.updated_at;
            unchanged = true;
            break;
          }
        }
        if (!unchanged) c.updated_at = now;
      }
      for (const sshcore::CommonCommand& old : store.data.commands) {
        bool still = false;
        for (const sshcore::CommonCommand& c : commands) {
          if (c.id == old.id) still = true;
        }
        if (!still && !old.id.empty()) {
          // 统一入口：命令墓碑同样去重+prune，不重复堆积。
          sshcore::AddTombstone(&store.data.tombstones, "command",
                                old.id, now, now);
        }
      }
    }
    store.data.commands = std::move(commands);
    if (!store.Save(/*allow_empty=*/true)) {
      PushJson(L"{\"type\":\"commands_error\",\"message\":" +
               JsonStrW(Tr("ssh_commands_save_failed")) + L"}");
      store.Load();
      PushState();
      return;
    }
    NotifySshSyncChanged();
    PushSyncStatus();
    PushJson(L"{\"type\":\"commands_saved\"}");
    PushState();
  } else if (type == L"save_settings") {
    if (SyncConflictPending()) {
      PushToast(L"当前有待解决的同步冲突，请先选择合并方式再改设置。");  // i18n-exempt: deskterm status, no Tr key in this round
      PushState();
      return;
    }
    if (SyncBusyBlockingLocalEdit()) {
      PushToast(L"同步进行中，请稍候再改设置。");
      PushState();
      return;
    }
    EnsureStoreFreshFromSync();
    const std::string preset =
        NarrowUtf8(MistJsonStringField(json, L"preset"));
    if (preset == "classic" || preset == "soft") {
      store.data.settings.preset = preset;
      // 同步维护旧 font/size 字段供旧版本回读（见 ssh_core.h）。
      store.data.settings.font_family.clear();
      store.data.settings.font_size = preset == "soft" ? 15 : 14;
    } else if (preset.empty()) {
      // 旧页面只发 font_family/font_size：照旧接收，预设由
      // EffectiveTermPreset 按字号映射。
      store.data.settings.font_family =
          NarrowUtf8(MistJsonStringField(json, L"font_family"));
      store.data.settings.font_size = std::max(
          10, std::min(24, MistJsonIntField(json, L"font_size", 14)));
    } else {
      PushToast(Tr("ssh_preset_invalid"));
      return;
    }
    if (!store.Save(false)) {
      store.Load();
      PushState();
      PushToast(Tr("ssh_settings_save_failed"));
    } else {
      NotifySshSyncChanged();  // 终端预设随同步包跨设备
      PushSyncStatus();
    }
  } else if (type == L"reorder_hosts") {
    // 左侧主机列表拖拽排序持久化：按前端传入 id 顺序重排 store.data.hosts，
    // 未出现在列表里的主机（防并发新增遗漏）追加在末尾，不丢失任何主机。
    const std::string ids_csv = NarrowUtf8(MistJsonStringField(json, L"ids"));
    if (ids_csv.empty()) return;
    if (SyncConflictPending() || SyncBusyBlockingLocalEdit()) {
      PushState();  // 同步忙/冲突时回推真实顺序，防止前后端漂移
      return;
    }
    EnsureStoreFreshFromSync();
    std::vector<std::string> order;
    size_t pos = 0;
    while (pos <= ids_csv.size()) {
      const size_t comma = ids_csv.find(',', pos);
      const std::string id = ids_csv.substr(
          pos, comma == std::string::npos ? std::string::npos : comma - pos);
      if (!id.empty()) order.push_back(id);
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
    std::vector<sshcore::SshHost> reordered;
    reordered.reserve(store.data.hosts.size());
    std::vector<bool> used(store.data.hosts.size(), false);
    for (const std::string& id : order) {
      for (size_t i = 0; i < store.data.hosts.size(); ++i) {
        if (!used[i] && store.data.hosts[i].id == id) {
          used[i] = true;
          reordered.push_back(store.data.hosts[i]);
          break;
        }
      }
    }
    for (size_t i = 0; i < store.data.hosts.size(); ++i) {
      if (!used[i]) reordered.push_back(store.data.hosts[i]);
    }
    if (reordered.size() == store.data.hosts.size()) {
      store.data.hosts = std::move(reordered);
      if (store.Save(false)) {
        NotifySshSyncChanged();
        PushSyncStatus();
      } else {
        store.Load();
      }
      PushState();
    }
  } else if (type.rfind(L"sftp_", 0) == 0) {
    // --- SFTP 文件面板消息 ---
    const std::string host_id =
        NarrowUtf8(MistJsonStringField(json, L"host_id"));
    const std::string remote =
        NarrowUtf8(MistJsonStringField(json, L"remote_path"));
    auto sftp_error = [this](const std::string& message) {
      PushJson(L"{\"type\":\"sftp_error\",\"message\":" +
               JsonStrW(WidenUtf8(message)) + L"}");
    };
    if (type == L"sftp_list") {
      const std::string err = sshcore::ValidateSftpPath(remote, true);
      if (!err.empty()) { sftp_error(err); return; }
      sftp_panel_host_id = host_id;
      SftpJob job;
      job.kind = SftpJob::Kind::List;
      job.host_id = host_id;
      job.remote_path = remote;
      // 刷新按钮强制绕过目录缓存；普通导航允许缓存命中。
      job.force_refresh = JsonBoolField(json, L"force");
      EnqueueSftp(std::move(job));
    } else if (type == L"sftp_mkdir" || type == L"sftp_remove") {
      const std::string err = sshcore::ValidateSftpPath(remote, false);
      if (!err.empty()) { sftp_error(err); return; }
      SftpJob job;
      job.kind = type == L"sftp_mkdir" ? SftpJob::Kind::Mkdir
                                       : SftpJob::Kind::Remove;
      job.host_id = host_id;
      job.remote_path = remote;
      job.is_dir = JsonBoolField(json, L"is_dir");
      EnqueueSftp(std::move(job));
    } else if (type == L"sftp_rename") {
      const std::string to =
          NarrowUtf8(MistJsonStringField(json, L"remote_path2"));
      const std::string err = sshcore::ValidateSftpPath(remote, false);
      const std::string err2 = sshcore::ValidateSftpPath(to, false);
      if (!err.empty() || !err2.empty()) {
        sftp_error(err.empty() ? err2 : err);
        return;
      }
      SftpJob job;
      job.kind = SftpJob::Kind::Rename;
      job.host_id = host_id;
      job.remote_path = remote;
      job.remote_path2 = to;
      EnqueueSftp(std::move(job));
    } else if (type == L"sftp_upload_pick") {
      const std::string err = sshcore::ValidateSftpPath(remote, false);
      if (!err.empty()) { sftp_error(err); return; }
      auto* action = new DeferredAction{
          DeferredAction::Kind::SftpUploadPick, host_id, remote};
      action->text =
          NarrowUtf8(MistJsonStringField(json, L"remote_names"));
      if (!PostMessageW(owner->hwnd_, kMsgDeferred, 0,
                        reinterpret_cast<LPARAM>(action))) {
        delete action;
      }
    } else if (type == L"sftp_download") {
      const std::string err = sshcore::ValidateSftpPath(remote, false);
      if (!err.empty()) { sftp_error(err); return; }
      const long long remote_size =
          std::max<long long>(0, JsonInt64Field(json, L"size", 0));
      auto* action = new DeferredAction{
          DeferredAction::Kind::SftpDownloadPick, host_id, remote,
          remote_size, false};
      action->remote_mtime =
          NarrowUtf8(MistJsonStringField(json, L"mtime"));
      action->overwrite_confirmed =
          JsonBoolField(json, L"confirmed_overwrite");
      if (!PostMessageW(owner->hwnd_, kMsgDeferred, 0,
                        reinterpret_cast<LPARAM>(action))) {
        delete action;
      }
    } else if (type == L"sftp_retry_upload") {
      // 失败重试（断点续传）：本机路径由页面回传（源自先前
      // sftp_done 的 local_path），校验存在且为文件。
      const std::wstring local = MistJsonStringField(json, L"local_path");
      if (!sshcore::ValidateSftpPath(remote, false).empty() ||
          !sshcore::ValidateSftpPath(NarrowUtf8(local), false).empty()) {
        sftp_error(NarrowUtf8(Tr("sftp_err_invalid_path")));
        return;
      }
      const std::wstring lp_local = LongPathForWin32(local);
      const DWORD attrs = GetFileAttributesW(lp_local.c_str());
      if (attrs == INVALID_FILE_ATTRIBUTES ||
          (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        sftp_error(NarrowUtf8(Tr("sftp_retry_source_missing")));
        return;
      }
      WIN32_FILE_ATTRIBUTE_DATA data{};
      long long size = 0;
      if (GetFileAttributesExW(lp_local.c_str(), GetFileExInfoStandard, &data)) {
        size = (static_cast<long long>(data.nFileSizeHigh) << 32) |
               data.nFileSizeLow;
      }
      SftpJob job;
      job.kind = SftpJob::Kind::Upload;
      job.host_id = host_id;
      job.local_path = local;
      job.remote_path = remote;
      job.total_size = size;
      job.resume = true;
      job.overwrite_confirmed = true;  // 用户点重试即确认覆盖部分文件
      EnqueueSftp(std::move(job));
    } else if (type == L"sftp_local_list") {
      PushLocalList(MistJsonStringField(json, L"dir"));
    } else if (type == L"sftp_local_pick") {
      auto* action = new DeferredAction{DeferredAction::Kind::SftpLocalPick};
      if (!PostMessageW(owner->hwnd_, kMsgDeferred, 0,
                        reinterpret_cast<LPARAM>(action))) {
        delete action;
      }
    } else if (type == L"sftp_upload_local") {
      // 双栏左→右：选中本地文件上传到当前远端目录。
      const std::wstring local = MistJsonStringField(json, L"local_path");
      const std::string remote_dir = remote;
      const std::wstring lp_local = LongPathForWin32(local);
      const DWORD attrs = GetFileAttributesW(lp_local.c_str());
      if (attrs == INVALID_FILE_ATTRIBUTES ||
          (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        sftp_error(NarrowUtf8(Tr("sftp_retry_source_missing")));
        return;
      }
      const size_t slash = local.find_last_of(L"\\/");
      const std::string base = NarrowUtf8(
          slash == std::wstring::npos ? local : local.substr(slash + 1));
      const std::string remote_target = sshcore::RemoteJoin(remote_dir, base);
      if (!sshcore::ValidateSftpPath(remote_target, false).empty() ||
          !sshcore::ValidateSftpPath(NarrowUtf8(local), false).empty()) {
        sftp_error(NarrowUtf8(Tr("sftp_err_invalid_path")));
        return;
      }
      WIN32_FILE_ATTRIBUTE_DATA data{};
      long long size = 0;
      if (GetFileAttributesExW(lp_local.c_str(), GetFileExInfoStandard,
                               &data)) {
        size = (static_cast<long long>(data.nFileSizeHigh) << 32) |
               data.nFileSizeLow;
      }
      SftpJob job;
      job.kind = SftpJob::Kind::Upload;
      job.host_id = host_id;
      job.local_path = local;
      job.remote_path = remote_target;
      job.total_size = size;
      job.resume = JsonBoolField(json, L"resume");
      job.overwrite_confirmed =
          JsonBoolField(json, L"confirmed_overwrite");
      EnqueueSftp(std::move(job));
    } else if (type == L"sftp_download_to") {
      // 双栏右→左：落盘名净化 + canonicalize 在本地目录内；
      // 覆盖确认按最终路径，未确认且最终文件/.part 已存在时
      // 回页面确认后再投（页面按左栏同名判断会漏掉净化后
      // 改名/穿越目标）。
      if (!sshcore::ValidateSftpPath(remote, false).empty()) {
        sftp_error(NarrowUtf8(Tr("sftp_err_invalid_path")));
        return;
      }
      const std::wstring local_dir = MistJsonStringField(json, L"local_dir");
      SftpJob job;
      job.kind = SftpJob::Kind::Download;
      job.host_id = host_id;
      job.remote_path = remote;
      bool collision_renamed = false;
      job.local_path =
          SanitizedDownloadPath(local_dir, remote, &collision_renamed);
      if (job.local_path.empty()) {
        sftp_error("下载落盘路径不合法，已拒绝");  // i18n-exempt: deskterm status, no Tr key in this round
        return;
      }
      if (collision_renamed) {
        PushToast(L"文件名净化后与已有文件重名，已改存为：" +  // i18n-exempt: deskterm status, no Tr key in this round
                  job.local_path);  // i18n-exempt: deskterm status
      }
      const long long remote_size =
          std::max<long long>(0, JsonInt64Field(json, L"size", 0));
      job.total_size = remote_size;
      job.remote_mtime = NarrowUtf8(MistJsonStringField(json, L"mtime"));
      job.overwrite_confirmed =
          JsonBoolField(json, L"confirmed_overwrite");
      const std::wstring part = job.local_path + L".part";
      const bool final_exists =
          GetFileAttributesW(LongPathForWin32(job.local_path).c_str()) !=
          INVALID_FILE_ATTRIBUTES;
      const bool part_exists =
          GetFileAttributesW(LongPathForWin32(part).c_str()) !=
          INVALID_FILE_ATTRIBUTES;
      if ((final_exists || part_exists) && !job.overwrite_confirmed) {
        PushJson(L"{\"type\":\"sftp_overwrite_confirm\",\"host_id\":" +
                 JsonStr(host_id) + L",\"remote_path\":" + JsonStr(remote) +
                 L",\"local_dir\":" + JsonStrW(local_dir) +
                 L",\"local_path\":" + JsonStrW(job.local_path) +
                 L",\"size\":" + std::to_wstring(remote_size) +
                 L",\"mtime\":" + JsonStr(job.remote_mtime) + L"}");
        return;
      }
      WIN32_FILE_ATTRIBUTE_DATA data{};
      if (GetFileAttributesExW(LongPathForWin32(part).c_str(),
                               GetFileExInfoStandard, &data)) {
        const long long have =
            (static_cast<long long>(data.nFileSizeHigh) << 32) |
            data.nFileSizeLow;
        job.resume = have > 0 && remote_size > 0 && have < remote_size;
      }
      EnqueueSftp(std::move(job));
    } else if (type == L"sftp_cancel") {
      sftp.CancelAll();
    } else if (type == L"sftp_panel_closed") {
      sftp_panel_host_id.clear();
      sftp_panel_dir.clear();
    }
  } else if (type == L"upload") {
    defer(DeferredAction::Kind::UploadPick,
          NarrowUtf8(MistJsonStringField(json, L"host_id")));
  } else if (type == L"download") {
    const std::string remote =
        NarrowUtf8(MistJsonStringField(json, L"remote_path"));
    const std::string err = sshcore::ValidateRemotePath(remote, false);
    if (!err.empty()) {
      PushToast(WidenUtf8(err));
      return;
    }
    defer(DeferredAction::Kind::DownloadPick,
          NarrowUtf8(MistJsonStringField(json, L"host_id")), remote);
  } else if (type == L"pick_identity") {
    defer(DeferredAction::Kind::IdentityPick, "");
  } else if (type == L"clipboard_write") {
    const std::wstring text = MistJsonStringField(json, L"text");
    if (text.empty() || !OpenClipboard(owner->hwnd_)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
      void* dst = GlobalLock(mem);
      if (dst) {
        memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
      } else {
        GlobalFree(mem);
      }
    }
    // 排除剪贴板历史/云同步与监视处理：终端复制可能含密码/
    // 令牌，不进 Win+V 历史。
    for (const wchar_t* format_name :
         {L"CanIncludeInClipboardHistory",
          L"ExcludeClipboardContentFromMonitorProcessing"}) {
      const UINT format = RegisterClipboardFormatW(format_name);
      if (!format) continue;
      HGLOBAL flag = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
      if (!flag) continue;
      void* dst = GlobalLock(flag);
      if (dst) {
        *static_cast<DWORD*>(dst) = 0;
        GlobalUnlock(flag);
        if (!SetClipboardData(format, flag)) GlobalFree(flag);
      } else {
        GlobalFree(flag);
      }
    }
    CloseClipboard();
  } else if (type == L"clipboard_read") {
    const int session_id = MistJsonIntField(json, L"session", -1);
    std::wstring text;
    if (OpenClipboard(owner->hwnd_)) {
      HANDLE data = GetClipboardData(CF_UNICODETEXT);
      if (data) {
        const wchar_t* locked =
            static_cast<const wchar_t*>(GlobalLock(data));
        if (locked) {
          text = locked;
          GlobalUnlock(data);
        }
      }
      CloseClipboard();
    }
    if (!text.empty()) {
      PushJson(L"{\"type\":\"clipboard_text\",\"session\":" +
               std::to_wstring(session_id) + L",\"text\":" + JsonStrW(text) +
               L"}");
    }
  } else if (type == L"account_login") {
    // 与 DeskNote 同原理：共享会话文件 + 同一账号接口
    // （VaultHttpLoginEx / 浏览器一键登录），不新造账号系统。
    // 模态框跳出 WebMessage 回调执行。
    defer(DeferredAction::Kind::AccountLogin, "");
  } else if (type == L"account_logout") {
    if (SyncBusy()) {
      PushToast(L"同步进行中，请稍候再退出登录。");
      return;
    }
    // 登出复核：前端确认框展示的账号与宿主当前会话规范化
    // 比对（去空白+ASCII 小写），不一致中止——确认期间账号
    // 已被换掉时，不能把新账号登出。vault 层 LogoutExpected
    // 就绪后在此基础上再加一层。
    {
      bool changed = false, switched = false, token_changed = false;
      RefreshLoginState(&changed, &switched, &token_changed);
      auto normalize = [](std::string v) {
        const size_t b = v.find_first_not_of(" \t\r\n");
        const size_t e = v.find_last_not_of(" \t\r\n");
        v = b == std::string::npos ? std::string()
                                   : v.substr(b, e - b + 1);
        for (char& c : v) {
          if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return v;
      };
      const std::string expected = normalize(
          NarrowUtf8(MistJsonStringField(json, L"login")));
      if (expected.empty() || normalize(sync_login) != expected) {
        PushToast(L"当前账号已变化，已取消退出登录，请重新确认。");  // i18n-exempt: deskterm status
        PushSyncStatus();
        return;
      }
    }
    // 先清同步口令停自动同步，再后台吊销会话（网络不卡 UI）；
    // token 账号绑定保证登出途中不串号上传。本地数据保留。
    SyncOp lock_op;
    lock_op.kind = SyncOp::Kind::Lock;
    EnqueueSyncOp(std::move(lock_op));
    const HWND notify = owner->hwnd_;
    const std::wstring expected_login =
        MistJsonStringField(json, L"login");
    std::thread([notify, expected_login] {
      // vault 层锁内复核账号才删：确认期间换号不误退新账号。
      const bool logged_out = VaultHttpLogoutExpected(expected_login);
      auto* done = new DeferredAction{
          DeferredAction::Kind::AccountLogoutDone, "", ""};
      done->text = logged_out ? "ok" : "fail";
      if (!PostMessageW(notify, kMsgDeferred, 0,
                        reinterpret_cast<LPARAM>(done))) {
        delete done;
      }
    }).detach();
  } else if (type.rfind(L"sync_", 0) == 0) {
    // --- 私钥同步 UI 消息（口令不落盘不进日志，提取副本用后清零）---
    bool login_changed = false, switched = false, token_changed = false;
    RefreshLoginState(&login_changed, &switched, &token_changed);
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    auto require_login = [this]() {
      if (sync_logged_in) return true;
      PushToast(L"请先点侧栏「登录」登录账号，再开启同步。");
      PushSyncStatus();
      return false;
    };
    // 读口令字段并校验：≥12 字符（按码点）、确认一致（填了才比，
    // 首次设置由引擎校验后 need_confirm 回提示）。失败已反馈。
    auto read_passphrase = [this, &json](std::string* out,
                                         bool* confirmed) {
      std::wstring pass_w = MistJsonStringField(json, L"passphrase");
      std::wstring confirm_w = MistJsonStringField(json, L"confirm");
      std::string pass = NarrowUtf8(pass_w);
      std::string confirm = NarrowUtf8(confirm_w);
      if (!pass_w.empty()) {
        SecureZeroMemory(pass_w.data(), pass_w.size() * sizeof(wchar_t));
      }
      if (!confirm_w.empty()) {
        SecureZeroMemory(confirm_w.data(),
                         confirm_w.size() * sizeof(wchar_t));
      }
      *confirmed = !confirm.empty();
      bool ok = true;
      if (Utf8CharCount(pass) < sshsync::kMinPassphraseChars ||
          Utf8CharCount(pass) > 1024) {
        PushSyncStatus(false, L"同步口令至少 12 个字符，建议用长口令"
                              L"短语，且不要与登录密码相同。");
        ok = false;
      } else if (*confirmed && confirm != pass) {
        PushSyncStatus(false, L"两次输入的同步口令不一致。");
        ok = false;
      }
      sshsync::SecureWipe(&confirm);
      if (ok) {
        *out = std::move(pass);
      } else {
        sshsync::SecureWipe(&pass);
      }
      return ok;
    };

    if (type == L"sync_recheck") {
      // 重新检测先对账账号（可能已在主程序换号），再决定恢复。
      SyncOp account_op;
      account_op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(account_op));
      PushSyncStatus();
      if (sync_logged_in && snap.enabled && snap.unlocked &&
          snap.state == sshsync::SyncState::Failed &&
          snap.last_error == sshsync::SyncError::Unauthorized) {
        SyncOp op;
        op.kind = SyncOp::Kind::SyncNow;
        op.manual = true;
        EnqueueSyncOp(std::move(op));
      }
    } else if (type == L"sync_unlock") {
      if (!require_login()) return;
      const std::wstring intent = MistJsonStringField(json, L"intent");
      if (intent == L"pull" && !store.data.hosts.empty() &&
          !JsonBoolField(json, L"confirmed_overwrite")) {
        PushToast(L"本地已有主机，拉取恢复前请先确认。");
        PushSyncStatus();
        return;
      }
      std::string pass;
      bool confirmed = false;
      if (!read_passphrase(&pass, &confirmed)) return;
      SyncOp op;
      op.kind = SyncOp::Kind::Unlock;
      op.passphrase = std::move(pass);
      op.pull_after = intent == L"pull";
      op.confirmed = confirmed;
      op.manual = true;
      EnqueueSyncOp(std::move(op));
    } else if (type == L"sync_now") {
      if (!require_login()) return;
      if (!snap.enabled || !snap.unlocked) {
        PushSyncStatus(false, Tr("toast_ssh_sync_need_pass"));
        return;
      }
      SyncOp op;
      op.kind = SyncOp::Kind::SyncNow;
      op.manual = true;
      EnqueueSyncOp(std::move(op));
    } else if (type == L"sync_pull") {
      if (!require_login()) return;
      if (!snap.unlocked) {
        PushSyncStatus(false, L"拉取恢复前请先输入同步口令解锁。");
        return;
      }
      if (!store.data.hosts.empty() &&
          !JsonBoolField(json, L"confirmed_overwrite")) {
        PushToast(L"本地已有主机，拉取恢复前请先确认。");
        PushSyncStatus();
        return;
      }
      SyncOp op;
      op.kind = SyncOp::Kind::PullNow;
      op.manual = true;
      EnqueueSyncOp(std::move(op));
    } else if (type == L"sync_resolve") {
      const std::wstring strategy = MistJsonStringField(json, L"strategy");
      SyncOp op;
      op.kind = SyncOp::Kind::Resolve;
      op.manual = true;
      if (strategy == L"local") {
        op.strategy = sshsync::ConflictStrategy::KeepLocal;
      } else if (strategy == L"remote") {
        op.strategy = sshsync::ConflictStrategy::KeepRemote;
      } else {
        op.strategy = sshsync::ConflictStrategy::Merge;
      }
      EnqueueSyncOp(std::move(op));
    } else if (type == L"sync_change_passphrase") {
      if (!require_login()) return;
      if (!snap.enabled || !snap.unlocked) {
        PushSyncStatus(false, L"更换口令前请先开启同步并解锁。");
        return;
      }
      if (snap.state == sshsync::SyncState::Conflict) {
        PushSyncStatus(false, L"请先解决同步冲突，再更换口令。");
        return;
      }
      std::string pass;
      bool confirmed = false;
      if (!read_passphrase(&pass, &confirmed)) return;
      if (!confirmed) {
        sshsync::SecureWipe(&pass);
        PushSyncStatus(false, L"更换同步口令必须在「再次输入」里"
                              L"重复一遍确认。");
        return;
      }
      SyncOp op;
      op.kind = SyncOp::Kind::ChangePassphrase;
      op.passphrase = std::move(pass);
      op.confirmed = true;
      op.manual = true;
      EnqueueSyncOp(std::move(op));
    } else if (type == L"sync_cleanup_backups") {
      const int deleted = sshsync::SshSyncUiCleanupKeyBackups();
      if (deleted >= 0) {
        PushToast(L"已清理 " + std::to_wstring(deleted) +  // i18n-exempt: deskterm status, no Tr key in this round
                  L" 份本地私钥备份。");  // i18n-exempt: deskterm status
      } else {
        // 后台同步持锁：已延后，持锁线程补做后刷新状态。
        PushToast(L"已排队清理本地私钥备份，将在当前同步完成后执行。");  // i18n-exempt: deskterm status, no Tr key in this round
      }
      PushSyncStatus();
    } else if (type == L"sync_lock") {
      SyncOp op;
      op.kind = SyncOp::Kind::Lock;
      op.manual = true;
      EnqueueSyncOp(std::move(op));
    }
  } else if (type == L"open_url") {
    const std::wstring url = MistJsonStringField(json, L"url");
    // 终端输出里的链接不可信：只放行 http/https，杜绝 file:/自定义协议。
    if (url.rfind(L"https://", 0) == 0 || url.rfind(L"http://", 0) == 0) {
      ShellExecuteW(owner->hwnd_, L"open", url.c_str(), nullptr, nullptr,
                    SW_SHOWNORMAL);
    }
  } else if (type == L"open_optional_features") {
    ShellExecuteW(owner->hwnd_, L"open", L"ms-settings:optionalfeatures",
                  nullptr, nullptr, SW_SHOWNORMAL);
  }
}

// ---------------------------------------------------------------------------
// 窗口本体
// ---------------------------------------------------------------------------

SshTerminalWindow::SshTerminalWindow() : impl_(std::make_unique<Impl>()) {
  impl_->owner = this;
}

SshTerminalWindow::~SshTerminalWindow() { Destroy(); }

bool SshTerminalWindow::Create(HINSTANCE instance) {
  impl_->store.Load();
  impl_->ssh_exe = FindOpenSshExe(L"ssh.exe");
  impl_->scp_exe = FindOpenSshExe(L"scp.exe");
  impl_->sftp_exe = FindOpenSshExe(L"sftp.exe");
  if (impl_->scp_exe.empty() && !impl_->ssh_exe.empty()) {
    const size_t slash = impl_->ssh_exe.find_last_of(L'\\');
    if (slash != std::wstring::npos) {
      const std::wstring sibling =
          impl_->ssh_exe.substr(0, slash + 1) + L"scp.exe";
      if (GetFileAttributesW(sibling.c_str()) != INVALID_FILE_ATTRIBUTES) {
        impl_->scp_exe = sibling;
      }
    }
  }

  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SshTerminalWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0x16, 0x19, 0x1F));
    // DeskTerm's own icon (resource id 1 in deskterm_icon.rc), not
    // the DeskTidy brand mark — title bar / taskbar /
    // Alt-Tab must match deskTerm.exe's PE icon. Class icons are
    // shared by the system; do not DestroyIcon them.
    wc.hIcon = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);
    registered = true;
  }
  const sshcore::TermSettings& s = impl_->store.data.settings;
  int width = s.win_w > 0 ? s.win_w : 1180;
  int height = s.win_h > 0 ? s.win_h : 760;
  width = std::max(760, std::min(3840, width));
  height = std::max(480, std::min(2160, height));
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const bool has_saved_pos =
      s.win_w > 0 && s.win_h > 0 && !(s.win_x == -1 && s.win_y == -1);
  int x = has_saved_pos ? s.win_x
                        : work.left + (work.right - work.left - width) / 2;
  int y = has_saved_pos ? s.win_y
                        : work.top + (work.bottom - work.top - height) / 2;
  // 支持副屏与负坐标：定位保存矩形所在显示器工作区；若该显示器已拔掉
  // 则自动落回最近在线显示器工作区可见范围。
  RECT target_work = work;
  if (has_saved_pos) {
    RECT saved_rc{x, y, x + width, y + height};
    HMONITOR mon = MonitorFromRect(&saved_rc, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (mon && GetMonitorInfoW(mon, &mi)) {
      target_work = mi.rcWork;
    }
  }
  x = std::max(static_cast<int>(target_work.left) - width + 160,
               std::min(x, static_cast<int>(target_work.right) - 160));
  y = std::max(static_cast<int>(target_work.top),
               std::min(y, static_cast<int>(target_work.bottom) - 80));
  // Tabby 式自绘标题栏：保留完整 WS_OVERLAPPEDWINDOW 样式并由
  // WM_NCCALCSIZE 吃掉顶部标题栏，确保 Win10/11 均保有原生
  // 缩放边框、圆角阴影、Snap 贴靠与自动隐藏任务栏最大化适配。
  hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, kClassName, L"DeskTerm SSH 终端",
                          WS_OVERLAPPEDWINDOW, x, y, width,
                          height, nullptr,
                          nullptr, instance, this);
  if (!hwnd_) return false;
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  // 共享会话广播直达终端窗（deskterm_main 的消息窗另放行并
  // 转发一份，处理幂等）：发送方完整性级别更高时 UIPI 默认
  // 拦截广播，须显式放行（同 DeskNote notes_window 口径）。
  if (const UINT shared_msg = VaultHttpSharedSessionMessage()) {
    ChangeWindowMessageFilterEx(hwnd_, shared_msg, MSGFLT_ALLOW,
                                nullptr);
  }
  // 窗口图标走窗口类 hIcon/hIconSm（deskTerm 自有图标，见上）。
  // 强制启用沉浸式深色标题栏（兼容 Win10 1809+ 与 Win11），与 Tabby 深色外观保持一致
  {
    const BOOL dark = TRUE;
    constexpr DWORD kDwmUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmUseImmersiveDarkModeBefore20H1 = 19;
    constexpr DWORD kDwmCaptionColor = 35;
    constexpr DWORD kDwmTextColor = 36;
    if (FAILED(DwmSetWindowAttribute(hwnd_, kDwmUseImmersiveDarkMode, &dark,
                                     sizeof(dark)))) {
      DwmSetWindowAttribute(hwnd_, kDwmUseImmersiveDarkModeBefore20H1, &dark,
                            sizeof(dark));
    }
    const COLORREF caption_bg = RGB(0x16, 0x19, 0x1F);
    const COLORREF caption_fg = RGB(0xE6, 0xED, 0xF3);
    DwmSetWindowAttribute(hwnd_, kDwmCaptionColor, &caption_bg,
                          sizeof(caption_bg));
    DwmSetWindowAttribute(hwnd_, kDwmTextColor, &caption_fg,
                          sizeof(caption_fg));
    constexpr DWORD kDwmBorderColor = 34;
    DwmSetWindowAttribute(hwnd_, kDwmBorderColor, &caption_bg,
                          sizeof(caption_bg));
    // 保留 1px DWM 阴影框架（Win10/Win11 均稳定）并触发首次 WM_NCCALCSIZE。
    const MARGINS margins{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(hwnd_, &margins);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
  }
  impl_->InitSync();
  impl_->InitSftp();
  impl_->CreateWebView();
  return true;
}

void SshTerminalWindow::Destroy() {
  impl_->sftp.Shutdown();
  impl_->StopSync();
  impl_->TeardownAll();
  impl_->DestroyWebView();
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
}

void SshTerminalWindow::Present() {
  if (!hwnd_) return;
  if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
  ShowWindow(hwnd_, SW_SHOW);
  SetForegroundWindow(hwnd_);
  if (impl_->controller) {
    static_cast<ICoreWebView2Controller*>(impl_->controller)
        ->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  }
}

void SshTerminalWindow::SetTheme(const std::string& /*theme_id*/,
                                 const std::string& /*ui_theme*/) {
  // DeskTerm 固定采用独立 Tabby 深色风格，不随主程序桌面主题切换颜色；
  // 原生弹窗等联动面统一锁定深色预设 obsidian。
  impl_->theme_id = "obsidian";
  if (const FenceStylePreset* preset = FenceStyleById("obsidian")) {
    theme_surface::SetCurrentPreset(preset);
  }
}

int SshTerminalWindow::ActiveSessionCount() const {
  return impl_->ActiveCount();
}

void SshTerminalWindow::ForceQuit() {
  impl_->quitting = true;
  impl_->sftp.Shutdown();
  impl_->StopSync();  // 等同步收尾并清口令，再落盘窗口位置
  impl_->store.Load();
  impl_->SaveWindowPlacement();
  impl_->TeardownAll();
  impl_->DestroyWebView();
  if (hwnd_) DestroyWindow(hwnd_);
}

LRESULT CALLBACK SshTerminalWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                            LPARAM lparam) {
  SshTerminalWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<SshTerminalWindow*>(cs->lpCreateParams);
    if (self) {
      self->hwnd_ = hwnd;
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  } else {
    self = reinterpret_cast<SshTerminalWindow*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (self) return self->HandleMessage(msg, wparam, lparam);
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK SshTerminalWindow::HostProc(HWND hwnd, UINT msg,
                                             WPARAM wparam, LPARAM lparam) {
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT SshTerminalWindow::HandleMessage(UINT msg, WPARAM wparam,
                                         LPARAM lparam) {
  // 共享会话变更广播（注册消息，非编译期常量）：wParam 为发起
  // 方 PID，本进程发起的登录/登出已在各自路径 force 刷新并
  // toast，忽略防重复；别处发起的立即 force 刷新+对账+推状态。
  const UINT shared_session_msg = VaultHttpSharedSessionMessage();
  if (shared_session_msg != 0 && msg == shared_session_msg) {
    if (static_cast<DWORD>(wparam) != GetCurrentProcessId()) {
      impl_->OnSharedSessionChanged();
    }
    return 0;
  }
  switch (msg) {
    case WM_NCCALCSIZE: {
      if (wparam == TRUE) {
        if (impl_->fullscreen) return 0;
        auto* nc = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
        const LONG orig_top = nc->rgrc[0].top;
        const LONG orig_bottom = nc->rgrc[0].bottom;
        DefWindowProcW(hwnd_, msg, wparam, lparam);
        // DefWindowProcW 对 WS_OVERLAPPEDWINDOW 计算出左/右/下缩放边框；
        // 最大化时窗口外扩一个边框厚度，顶部按同一边框厚度内缩以严丝合缝
        // 贴齐工作区；非最大化时顶部贴齐窗口上沿，由页面自绘标题栏接管。
        if (IsZoomed(hwnd_)) {
          const LONG frame_y = std::max<LONG>(0, orig_bottom - nc->rgrc[0].bottom);
          nc->rgrc[0].top = orig_top + frame_y;
          // 自定义 WM_NCCALCSIZE 最大化时为自动隐藏任务栏留出 2px 唤出边。
          APPBARDATA abd{};
          abd.cbSize = sizeof(abd);
          if ((SHAppBarMessage(ABM_GETSTATE, &abd) & ABS_AUTOHIDE) != 0 &&
              SHAppBarMessage(ABM_GETTASKBARPOS, &abd)) {
            HMONITOR win_mon =
                MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
            HMONITOR bar_mon =
                MonitorFromRect(&abd.rc, MONITOR_DEFAULTTONEAREST);
            if (win_mon && win_mon == bar_mon) {
              constexpr LONG kAutoHideInset = 2;
              switch (abd.uEdge) {
                case ABE_TOP:    nc->rgrc[0].top += kAutoHideInset; break;
                case ABE_BOTTOM: nc->rgrc[0].bottom -= kAutoHideInset; break;
                case ABE_LEFT:   nc->rgrc[0].left += kAutoHideInset; break;
                case ABE_RIGHT:  nc->rgrc[0].right -= kAutoHideInset; break;
                default: break;
              }
            }
          }
        } else {
          nc->rgrc[0].top = orig_top;
        }
        return 0;
      }
      return DefWindowProcW(hwnd_, msg, wparam, lparam);
    }
    case WM_NCHITTEST: {
      const LRESULT hit = DefWindowProcW(hwnd_, msg, wparam, lparam);
      if (hit == HTCLIENT && !impl_->fullscreen && !IsZoomed(hwnd_)) {
        POINT pt{static_cast<short>(LOWORD(lparam)),
                 static_cast<short>(HIWORD(lparam))};
        ScreenToClient(hwnd_, &pt);
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const UINT dpi = GetDpiForWindow(hwnd_);
        const UINT eff_dpi = dpi ? dpi : 96;
        const int top_inset = MulDiv(4, eff_dpi, 96);
        const int corner = MulDiv(10, eff_dpi, 96);
        if (pt.y >= 0 && pt.y < top_inset) {
          if (pt.x < corner) return HTTOPLEFT;
          if (pt.x >= rc.right - corner) return HTTOPRIGHT;
          return HTTOP;
        }
      }
      return hit;
    }
    case WM_DPICHANGED: {
      if (const RECT* prc = reinterpret_cast<const RECT*>(lparam)) {
        SetWindowPos(hwnd_, nullptr, prc->left, prc->top,
                     prc->right - prc->left, prc->bottom - prc->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
      }
      impl_->ResizeWebView();
      return 0;
    }
    case WM_SIZE:
      impl_->ResizeWebView();
      if (wparam == SIZE_MAXIMIZED || wparam == SIZE_RESTORED) {
        impl_->PushJson(
            std::wstring(L"{\"type\":\"window_state\",\"maximized\":") +
            (!impl_->fullscreen && IsZoomed(hwnd_) ? L"true" : L"false") +
            L",\"fullscreen\":" +
            (impl_->fullscreen ? L"true" : L"false") + L"}");
      }
      return 0;
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      const UINT dpi = hwnd_ ? GetDpiForWindow(hwnd_) : 96;
      const UINT eff_dpi = dpi ? dpi : 96;
      info->ptMinTrackSize = {MulDiv(760, eff_dpi, 96),
                              MulDiv(480, eff_dpi, 96)};
      return 0;
    }
    case kMsgOutput:
      impl_->DrainOutput(static_cast<int>(wparam));
      return 0;
    case kMsgExited: {
      const int session_id = static_cast<int>(wparam);
      impl_->DrainOutput(session_id, /*force=*/true);  // 尾部推完再报断开
      std::shared_ptr<Impl::Session> session = impl_->FindSession(session_id);
      if (session) {
        impl_->PushJson(L"{\"type\":\"session_exited\",\"session\":" +
                        std::to_wstring(session_id) +
                        L",\"exit_code\":" +
                        std::to_wstring(session->exit_code.load()) + L"}");
        LogLineA("[ssh] session %d exited code=%d", session_id,
                 session->exit_code.load());
        // 立即释放线程/句柄/队列（页签保留 host 快照供重连），
        // 长驻反复断开不累积 writer 线程与句柄。
        impl_->TeardownSession(session, /*erase_from_map=*/false);
      }
      return 0;
    }
    case kMsgDeferred:
      impl_->RunDeferred(reinterpret_cast<Impl::DeferredAction*>(lparam));
      return 0;
    case kMsgSyncDone:
      impl_->OnSyncDone(reinterpret_cast<Impl::SyncDone*>(lparam));
      return 0;
    case kMsgSftpDone:
      impl_->OnSftpDone(reinterpret_cast<SftpResult*>(lparam));
      return 0;
    case kMsgSftpProgress:
      impl_->OnSftpProgress(reinterpret_cast<SftpProgress*>(lparam));
      return 0;
    case kMsgBenchDone: {
      std::unique_ptr<Impl::BenchResult> result(
          reinterpret_cast<Impl::BenchResult*>(lparam));
      if (result) impl_->PushJson(result->json);
      return 0;
    }
    case WM_TIMER:
      if (wparam == kSyncTimerId) impl_->OnSyncTimer();
      if (wparam == kStartupTimerId) impl_->OnStartupTimer();
      return 0;
    case WM_CLOSE: {
      const int active = impl_->ActiveCount();
      if (!impl_->quitting &&
          (active > 0 || impl_->SyncBusy() || impl_->sftp.Busy())) {
        std::wstring text;
        if (active > 0) {
          text += L"仍有 " + std::to_wstring(active) +
                  L" 个 SSH 会话连接中。";
        }
        if (impl_->SyncBusy()) {
          text += L"主机与私钥同步正在进行，关闭将等待其完成"
                  L"（网络慢时可能需要一会儿）。";
        }
        if (impl_->sftp.Busy()) {
          text += Tr("sftp_close_busy");
        }
        text += L"关闭窗口将断开全部会话并退出 DeskTerm。确定关闭吗？";
        if (!MistConfirm(hwnd_, L"DeskTerm SSH 终端", text.c_str(),
                         MistMsgTone::Warn)) {
          return 0;  // 取消：窗口与会话保持
        }
      }
      KillTimer(hwnd_, kSyncTimerId);
      KillTimer(hwnd_, kStartupTimerId);
      impl_->sftp.Shutdown();
      impl_->StopSync();  // 同步收尾+清口令后才落盘，避免覆盖恢复结果
      impl_->store.Load();
      impl_->SaveWindowPlacement();
      impl_->TeardownAll();
      impl_->DestroyWebView();
      DestroyWindow(hwnd_);
      return 0;
    }
    case WM_DESTROY:
      if (impl_) impl_->StopSync();
      hwnd_ = nullptr;
      if (on_closed_) on_closed_();
      return 0;
    default:
      return DefWindowProcW(hwnd_, msg, wparam, lparam);
  }
}
