#include "ssh_terminal_window.h"

#include "brand_mark.h"
#include "i18n.h"
#include "fence_style.h"
#include "log.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "ssh_core.h"
#include "ssh_output_queue.h"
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
// 后台同步进行中时由引擎层暂存补记）。自动同步默认关，关时仅
// 持久化队列不联网。开关/口令/状态/冲突 UI 见 Impl 同步控制器
// 与 terminal.html 同步弹窗；协议见 SYNC_PROTOCOL.md。
void NotifySshSyncChanged() {
  const long long now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  sshsync::SshSyncNotifyLocalChanged(now_ms);
}

long long NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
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
  // Dynamic buffers: a fixed MAX_PATH silently truncated a deep system /
  // PATH location and ssh.exe then "did not exist" (AUDIT4 P1-6).
  std::wstring system_dir(MAX_PATH, L'\0');
  for (;;) {
    const UINT n = GetSystemDirectoryW(
        system_dir.data(), static_cast<UINT>(system_dir.size()));
    if (n == 0) break;
    if (n < system_dir.size()) {
      system_dir.resize(n);
      const std::wstring candidate =
          JoinPath(JoinPath(system_dir, L"OpenSSH"), leaf);
      if (GetFileAttributesW(LongPathForWin32(candidate).c_str()) !=
          INVALID_FILE_ATTRIBUTES) {
        return candidate;
      }
      break;
    }
    system_dir.resize(n + 1);
  }
  std::wstring found(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = SearchPathW(nullptr, leaf, L".exe",
                                static_cast<DWORD>(found.size()), found.data(),
                                nullptr);
    if (n == 0) return {};
    if (n < found.size()) {
      found.resize(n);
      return found;
    }
    found.resize(n + 1);  // n = required size incl. NUL when truncated
  }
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

COLORREF MixColor(COLORREF a, COLORREF b, int pct_b) {
  auto mix = [pct_b](int x, int y) {
    return static_cast<BYTE>((x * (100 - pct_b) + y * pct_b) / 100);
  };
  return RGB(mix(GetRValue(a), GetRValue(b)),
             mix(GetGValue(a), GetGValue(b)),
             mix(GetBValue(a), GetBValue(b)));
}

std::wstring HexColor(COLORREF c) {
  wchar_t buf[8];
  swprintf_s(buf, L"#%02X%02X%02X", GetRValue(c), GetGValue(c),
             GetBValue(c));
  return buf;
}

std::wstring RgbaColor(COLORREF c, double alpha) {
  wchar_t buf[48];
  swprintf_s(buf, L"rgba(%u,%u,%u,%.2f)", GetRValue(c), GetGValue(c),
             GetBValue(c), alpha);
  return buf;
}

bool JsonBoolFieldDefault(const std::wstring& json, const wchar_t* key,
                          bool fallback) {
  const std::wstring needle = std::wstring(L"\"") + key + L"\"";
  if (json.find(needle) == std::wstring::npos) return fallback;
  // fallthrough to strict parse below via lambda-free duplicate check
  const size_t pos = json.find(needle);
  const size_t colon = json.find(L':', pos + needle.size());
  if (colon == std::wstring::npos) return fallback;
  size_t i = colon + 1;
  while (i < json.size() && (json[i] == L' ' || json[i] == L'\t')) ++i;
  if (json.compare(i, 4, L"true") == 0) return true;
  if (json.compare(i, 5, L"false") == 0) return false;
  return fallback;
}

bool JsonBoolField(const std::wstring& json, const wchar_t* key) {
  const std::wstring needle = std::wstring(L"\"") + key + L"\"";
  const size_t pos = json.find(needle);
  if (pos == std::wstring::npos) return false;
  const size_t colon = json.find(L':', pos + needle.size());
  if (colon == std::wstring::npos) return false;
  size_t i = colon + 1;
  while (i < json.size() && (json[i] == L' ' || json[i] == L'\t')) ++i;
  return json.compare(i, 4, L"true") == 0;
}

std::vector<wchar_t> BuildChildEnvironment() {
  // 继承当前环境，覆盖 TERM / COLORTERM，让远端按 xterm-256color 渲染。
  std::vector<std::wstring> entries;
  LPWCH block = GetEnvironmentStringsW();
  if (block) {
    for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
      std::wstring entry = p;
      const size_t eq = entry.find(L'=');
      const std::wstring name =
          eq == std::wstring::npos ? entry : entry.substr(0, eq);
      if (_wcsicmp(name.c_str(), L"TERM") == 0 ||
          _wcsicmp(name.c_str(), L"COLORTERM") == 0) {
        continue;
      }
      entries.push_back(std::move(entry));
    }
    FreeEnvironmentStringsW(block);
  }
  entries.push_back(L"TERM=xterm-256color");
  entries.push_back(L"COLORTERM=truecolor");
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
                    AccountLogoutDone } kind;
    std::string host_id;
    std::string remote_path;
  };

  SshTerminalWindow* owner = nullptr;
  HWND host = nullptr;
  void* controller = nullptr;  // ICoreWebView2Controller*
  void* webview = nullptr;     // ICoreWebView2*
  bool web_creating = false;
  bool web_ready = false;
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);
  int64_t msg_token = 0;
  int64_t nav_token = 0;

  SshHostStore store;
  std::string theme_id = "obsidian";
  std::string ui_theme = "mica";
  std::wstring ssh_exe;
  std::wstring scp_exe;
  std::map<int, std::shared_ptr<Session>> sessions;
  int next_session_id = 1;
  bool quitting = false;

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

  // 六主题派生（theme_surface 同源口径，页面不写死色）：底/字/accent
  // 取预设，槽位 plate/plate_edge、阴影、圆角取派生色板；主按钮底走
  // ButtonFill + OnAccentInk（深色预设 accent 高亮，白字只有 ~2:1，
  // 必须深墨）；accent 作文字走 AccentForBase 保 ≥4.5。ok/warn/danger
  // 是语义色，只分明/暗两套并同样过 AccentForBase 可读调整。
  std::wstring ThemeJson() {
    const FenceStylePreset* preset = FenceStyleById(theme_id);
    if (!preset) preset = &DefaultFenceStyle();
    const theme_surface::Palette pal = theme_surface::Derive(*preset);
    const bool light = preset->light;
    const COLORREF bg = preset->background;
    const COLORREF ink = preset->title;
    const COLORREF accent = preset->accent;
    const COLORREF toward = light ? RGB(255, 255, 255) : RGB(0, 0, 0);
    const COLORREF panel = MixColor(bg, toward, 5);
    const COLORREF panel2 = MixColor(bg, toward, 11);
    const COLORREF muted = pal.muted;
    const COLORREF accent_fill = theme_surface::ButtonFill(accent);
    const COLORREF accent_ink = theme_surface::OnAccentInk(accent_fill);
    const COLORREF accent_text =
        theme_surface::AccentForBase(accent, panel);
    auto semantic = [&](COLORREF dark, COLORREF light_v) {
      return theme_surface::AccentForBase(light ? light_v : dark, panel);
    };
    const COLORREF ok = semantic(RGB(0x3F, 0xB6, 0x8B), RGB(0x1F, 0x7A, 0x4D));
    const COLORREF warn =
        semantic(RGB(0xD8, 0xA1, 0x3A), RGB(0x9A, 0x67, 0x00));
    const COLORREF danger =
        semantic(RGB(0xE5, 0x53, 0x4B), RGB(0xCF, 0x22, 0x2E));
    auto argb_rgba = [](DWORD argb) {
      return RgbaColor(theme_surface::RgbOf(argb),
                       theme_surface::AlphaOf(argb) / 255.0);
    };
    // hover 槽位 = plate 降 alpha（静止 < hover < 选中三档，选中用
    // PlateArgb 下限 70 全量，hover 取其约半）。
    const DWORD plate = pal.PlateArgb();
    const DWORD plate_soft = theme_surface::WithAlpha(
        plate, (std::max)(28, theme_surface::AlphaOf(plate) / 2));
    // 终端底色比面板再沉一档，保证 ANSI 色与文字对比。
    const COLORREF term_bg = MixColor(bg, toward, light ? 55 : 38);
    // ANSI 调色板：深/浅两套，蓝/青借主题 accent 派生。
    const COLORREF ansi_blue = MixColor(accent, RGB(70, 130, 240), 45);
    auto ansi = [&](const wchar_t* dark, const wchar_t* light_v) {
      return JsonStrW(light ? light_v : dark);
    };
    std::wstring json = L"{\"css\":{";
    json += L"\"bg\":" + JsonStrW(HexColor(bg));
    json += L",\"panel\":" + JsonStrW(HexColor(panel));
    json += L",\"panel2\":" + JsonStrW(HexColor(panel2));
    json += L",\"ink\":" + JsonStrW(HexColor(ink));
    json += L",\"muted\":" + JsonStrW(HexColor(muted));
    json += L",\"accent\":" + JsonStrW(HexColor(accent));
    json += L",\"accent-fill\":" + JsonStrW(HexColor(accent_fill));
    json += L",\"accent-ink\":" + JsonStrW(HexColor(accent_ink));
    json += L",\"accent-text\":" + JsonStrW(HexColor(accent_text));
    json += L",\"plate\":" + JsonStrW(argb_rgba(plate));
    json += L",\"plate-soft\":" + JsonStrW(argb_rgba(plate_soft));
    json += L",\"plate-edge\":" + JsonStrW(argb_rgba(pal.plate_edge));
    json += L",\"ok\":" + JsonStrW(HexColor(ok));
    json += L",\"warn\":" + JsonStrW(HexColor(warn));
    json += L",\"danger\":" + JsonStrW(HexColor(danger));
    json += L",\"shadow\":" + JsonStrW(argb_rgba(pal.shadow));
    json += L",\"radius-plate\":" +
            JsonStrW(std::to_wstring(pal.plate_radius) + L"px");
    json += L",\"radius-tab\":" +
            JsonStrW(std::to_wstring(pal.tab_radius) + L"px");
    json += L",\"border\":" + JsonStrW(RgbaColor(ink, 0.14));
    json += L",\"term-bg\":" + JsonStrW(HexColor(term_bg));
    json += L"},\"xterm\":{";
    json += L"\"background\":" + JsonStrW(HexColor(term_bg));
    json += L",\"foreground\":" + JsonStrW(HexColor(ink));
    json += L",\"cursor\":" + JsonStrW(HexColor(accent));
    json += L",\"cursorAccent\":" + JsonStrW(HexColor(term_bg));
    json += L",\"selectionBackground\":" + JsonStrW(RgbaColor(accent, 0.35));
    json += L",\"black\":" + ansi(L"#3A3F4B", L"#24292F");
    json += L",\"red\":" + ansi(L"#E5534B", L"#CF222E");
    json += L",\"green\":" + ansi(L"#3FB68B", L"#116329");
    json += L",\"yellow\":" + ansi(L"#D8A13A", L"#9A6700");
    json += L",\"blue\":" + JsonStrW(HexColor(ansi_blue));
    json += L",\"magenta\":" + ansi(L"#B083F0", L"#8250DF");
    json += L",\"cyan\":" + ansi(L"#39C5CF", L"#0969DA");
    json += L",\"white\":" + ansi(L"#D6DEE8", L"#6E7781");
    json += L",\"brightBlack\":" + ansi(L"#6E7A8A", L"#57606A");
    json += L",\"brightRed\":" + ansi(L"#FF7B72", L"#A40E26");
    json += L",\"brightGreen\":" + ansi(L"#56D364", L"#1A7F37");
    json += L",\"brightYellow\":" + ansi(L"#E3B341", L"#BF8700");
    json += L",\"brightBlue\":" + ansi(L"#79B8FF", L"#218BFF");
    json += L",\"brightMagenta\":" + ansi(L"#D2A8FF", L"#A475F9");
    json += L",\"brightCyan\":" + ansi(L"#56D4DD", L"#3192AA");
    json += L",\"brightWhite\":" + ansi(L"#F0F6FC", L"#8C959F");
    json += L"}}";
    return json;
  }

  void PushState() {
    std::vector<sshcore::SshHost> hosts = store.data.hosts;
    sshcore::SortHostsRecentFirst(&hosts);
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
      json += L",\"identity_file\":" + JsonStr(h.identity_file);
      json += L",\"jump\":" + JsonStr(h.jump);
      json += L",\"local_forwards\":" + JsonStr(h.local_forwards);
      json += L",\"remote_forwards\":" + JsonStr(h.remote_forwards);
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
    json += L"],\"settings\":{\"font_family\":";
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
    json += L"},\"theme\":";
    json += ThemeJson();
    json += L"}";
    PushJson(json);
  }

  // --- 私钥同步控制器 ---
  // 长耗时操作（Argon2id 约 1.25s + 网络）全在后台线程串行执行，
  // 结果经 kMsgSyncDone 回 UI 线程更新页面；UI 线程只读引擎快照
  // 缓存（SshSyncUiSnapshot 非阻塞），不卡界面。同步口令仅驻内存
  // （引擎内），锁定/登出/换号/退出清零，不落盘、不进日志。
  struct SyncOp {
    enum class Kind {
      Tick, Enable, Disable, Unlock, SyncNow, PullNow,
      Resolve, ChangePassphrase, Lock, Recheck, AccountChanged
    } kind = Kind::Tick;
    std::string account;  // 入队时登录账号（空=已登出），执行前对账
    std::string passphrase;  // Unlock/ChangePassphrase 用后清零
    bool enable_after = false;  // Unlock 后开启自动同步
    bool pull_after = false;    // Unlock 后拉取恢复
    bool confirmed = false;     // 口令二次确认已填 / 拉取覆盖已确认
    bool manual = false;        // 用户手动触发（结果 toast/弹窗）
    sshsync::ConflictStrategy strategy = sshsync::ConflictStrategy::Merge;
  };
  struct SyncDone {
    SyncOp::Kind kind = SyncOp::Kind::Tick;
    sshsync::SyncError error = sshsync::SyncError::Ok;
    bool manual = false;
    bool need_confirm = false;  // 首次设置口令需二次确认
    bool pull_after = false;
  };

  std::thread sync_thread;
  std::mutex sync_mu;
  std::condition_variable sync_cv;
  std::deque<SyncOp> sync_queue;
  bool sync_stop = false;   // sync_mu 保护
  bool sync_busy = false;   // sync_mu 保护（后台操作执行中）
  bool sync_verified = false;  // 本次解锁后已成功与云端核对（UI 线程）
  std::string sync_last_pushed_state;  // 避免 Tick 每秒重复推页面
  std::string sync_last_revision;      // 记录已推送的云端版本，防 Tick 重复读盘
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
  std::string sync_token_hash;  // 只存哈希判登录态变化，不留 token

  bool SyncBusy() {
    std::lock_guard<std::mutex> lock(sync_mu);
    return sync_busy || !sync_queue.empty();
  }

  void RefreshLoginState(bool* changed, bool* account_switched,
                         bool* token_changed) {
    std::string token = VaultHttpBearerTokenUtf8();
    const std::string hash =
        token.empty() ? std::string() : sshsync::Sha256Hex(token);
    sshsync::SecureWipe(&token);
    const bool logged_in = !hash.empty();
    const std::string login =
        logged_in ? NarrowUtf8(VaultHttpSessionLogin()) : std::string();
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
    cfg.account_known = true;
    cfg.account = sync_login;
    std::shared_ptr<ExpectedLogin> expected = sync_expected_login;
    cfg.token_provider = [expected] {
      std::string login;
      {
        std::lock_guard<std::mutex> lock(expected->mu);
        login = expected->login;
      }
      const std::string current = NarrowUtf8(VaultHttpSessionLogin());
      if (current != login) {
        return std::string();  // 未登录/已换号：宁可失败不串号
      }
      return VaultHttpBearerTokenUtf8();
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
      }
      SyncDone* done = new SyncDone{};
      done->kind = op.kind;
      done->manual = op.manual;
      done->pull_after = op.pull_after;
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
    const long long now = NowMs();
    // 每个操作前先与入队时账号对账：换号在此重置旧状态、关
    // 自动同步、清口令并置待重新确认，后续操作被引擎门禁拦下，
    // 旧账号的 vv/dirty 绝不带进新账号。登出只清口令。
    sshsync::SshSyncUiSetAccount(op->account);
    switch (op->kind) {
      case Kind::AccountChanged:
        return sshsync::SyncError::Ok;  // 对账已在上方完成
      case Kind::Tick:
        return sshsync::SshSyncUiTick(now);
      case Kind::Enable: {
        const sshsync::SyncError enable =
            sshsync::SshSyncUiSetEnabled(true);
        if (enable != sshsync::SyncError::Ok) return enable;
        return sshsync::SshSyncUiSyncNow(now);  // 开启即与云端核对
      }
      case Kind::Disable:
        sshsync::SshSyncUiSetEnabled(false);
        sshsync::SshSyncUiLock();  // 关闭即清内存口令（UI 已明示）
        return sshsync::SyncError::Ok;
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
        if (op->enable_after) {
          // 开启即确认绑定当前账号；被拒（账号未明）不假装成功。
          const sshsync::SyncError enable =
              sshsync::SshSyncUiSetEnabled(true);
          if (enable != sshsync::SyncError::Ok) return enable;
        }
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
    std::wstring message = message_override;
    if (message.empty() && !snap.message.empty()) {
      message = WidenUtf8(snap.message);
    }
    if (snap.last_error == sshsync::SyncError::Unauthorized &&
        snap.state == sshsync::SyncState::Failed) {
      message = L"登录已失效，自动重试已停止。请点「登录」重新"
                L"登录账号后，再点「重新检测」。";
    }
    if (snap.needs_reconfirm && sync_logged_in &&
        message_override.empty()) {
      // 换号/老文件待重新确认：弹窗状态行明确引导，自动同步
      // 开关已关、不会自动上传，确认后才绑定当前账号。
      message = L"同步状态尚未绑定当前账号，自动同步已关闭、"
                L"不会自动上传。请确认上方账号无误后，输入同步"
                L"口令并重新开启自动同步；或从云端拉取恢复。";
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
    json += L",\"needs_reconfirm\":";
    json += snap.needs_reconfirm ? L"true" : L"false";
    json += L",\"message\":" + JsonStrW(message);
    json += L"}";
    PushJson(json);
    // 兼容既有徽标挂点消息（setSyncState）。
    PushJson(L"{\"type\":\"sync_state\",\"state\":" +
             JsonStr(sync_last_pushed_state) +
             L",\"detail\":" + JsonStrW(message) + L"}");
  }

  // 1 秒定时器：离线队列/防抖 Tick（仅待同步时入队，失败/冲突
  // 不自动重试——401 停重试等重新登录，冲突等用户选择）+
  // 登录态监听（登出/换号清口令，重新登录后恢复同步）。
  void OnSyncTimer() {
    bool changed = false, switched = false, token_changed = false;
    const bool was_logged_in = sync_logged_in;
    RefreshLoginState(&changed, &switched, &token_changed);
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    if (switched || (was_logged_in && !sync_logged_in)) {
      // 换号：后台对账重置旧账号状态、关自动同步、清口令并置
      // 待重新确认（完成通知里引导用户重新确认）；登出：只清
      // 口令，绑定状态保留，同账号再登录可续传。未解锁也要
      // 对账——状态重置与口令无关。
      sync_verified = false;
      SyncOp op;
      op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(op));
      if (!sync_logged_in && snap.unlocked) {
        PushToast(L"登录已退出，同步口令已清除。");
      }
      PushSyncStatus();
      return;
    }
    if (changed) {
      // 登出后重新登录（可能是另一个账号）：先对账再谈恢复，
      // 绑的是旧账号时重置并要求重新确认，不自动上传。
      SyncOp op;
      op.kind = SyncOp::Kind::AccountChanged;
      EnqueueSyncOp(std::move(op));
      PushSyncStatus();
    }
    if (token_changed && sync_logged_in && snap.enabled && snap.unlocked &&
        snap.state == sshsync::SyncState::Failed &&
        snap.last_error == sshsync::SyncError::Unauthorized) {
      SyncOp op;
      op.kind = SyncOp::Kind::SyncNow;  // 重新登录后自动恢复一次
      EnqueueSyncOp(std::move(op));
      return;
    }
    if (snap.enabled && snap.unlocked && snap.dirty &&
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
    const sshsync::UiSnapshot snap = sshsync::SshSyncUiSnapshot();
    using Kind = SyncOp::Kind;
    const bool ok = done->error == sshsync::SyncError::Ok;
    if (ok && (done->kind == Kind::SyncNow || done->kind == Kind::PullNow ||
               done->kind == Kind::Resolve || done->kind == Kind::Enable ||
               done->kind == Kind::ChangePassphrase ||
               (done->kind == Kind::Unlock && snap.enabled) ||
               (done->kind == Kind::Tick && !snap.dirty &&
                snap.state == sshsync::SyncState::Synced))) {
      sync_verified = true;
    }
    if (done->kind == Kind::Disable || done->kind == Kind::Lock ||
        done->kind == Kind::AccountChanged || snap.needs_reconfirm ||
        !snap.unlocked) {
      sync_verified = false;
    }
    if (done->kind == Kind::AccountChanged) {
      if (snap.needs_reconfirm && sync_logged_in) {
        PushToast(L"账号已切换或同步状态未绑定当前账号，自动同步"
                  L"已关闭、不会自动上传。点侧栏「同步」确认账号"
                  L"后，重新开启自动同步或拉取恢复。");
      }
      PushSyncStatus();
      return;
    }
    const std::string cur_ui_state = SyncUiStateName(snap, SyncBusy());
    const bool rev_changed = snap.base_revision != sync_last_revision;
    if (done->kind == Kind::Tick && ok &&
        cur_ui_state == sync_last_pushed_state && !rev_changed) {
      return;  // 防抖/退避未到期且状态与云端版本未变，不每秒重读磁盘或推页面
    }
    sync_last_revision = snap.base_revision;
    const bool may_have_applied =
        done->kind == Kind::PullNow || done->kind == Kind::Resolve ||
        done->kind == Kind::SyncNow || done->kind == Kind::Enable ||
        done->kind == Kind::Unlock || done->kind == Kind::ChangePassphrase ||
        (done->kind == Kind::Tick && rev_changed);
    if (may_have_applied &&
        (ok || done->error == sshsync::SyncError::Conflict)) {
      store.Load();
      PushState();
    }
    if (done->need_confirm) {
      PushSyncStatus(true,
                     L"云端暂无同步数据，这将是首次设置的同步口令。"
                     L"请在「再次输入」里重复一遍确认无误。");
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
          case Kind::Enable:
            PushToast(L"同步已开启并与云端核对完成。");
            break;
          case Kind::Unlock:
            PushToast(done->pull_after
                          ? L"已从云端恢复主机与私钥。"
                          : snap.needs_reconfirm
                                ? L"已解锁。请重新开启自动同步以绑定"
                                  L"当前账号，或从云端拉取恢复。"
                                : (snap.enabled
                                       ? L"已解锁并与云端核对完成。"
                                       : L"已解锁，可从云端拉取恢复。"));
            break;
          case Kind::Disable:
            PushToast(L"自动同步已关闭，内存中的同步口令已清除。");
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
  std::shared_ptr<Session> StartSession(const sshcore::SshHost& host,
                                        const std::string& kind,
                                        const std::string& title,
                                        const std::vector<std::string>& argv,
                                        int cols, int rows,
                                        std::wstring* error) {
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
    session->host_id = host.id;
    session->host = host;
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
    std::vector<wchar_t> env = BuildChildEnvironment();

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // 关键：挂载 ConPTY 时必须置 STARTF_USESTDHANDLES 且标准句柄置空，
    // 防止子进程继承父进程（尤其是 GUI / 后台拉起进程）的无效或重定向
    // 标准句柄，否则 OpenSSH 会判定 "stdin is not a terminal" 导致指纹
    // 确认与密码输入直接读到 EOF 失败。
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nullptr;
    si.StartupInfo.hStdOutput = nullptr;
    si.StartupInfo.hStdError = nullptr;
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
    if (attr_ok) {
      created = CreateProcessW(
          exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
          EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT |
              CREATE_SUSPENDED,
          env.data(), nullptr, &si.StartupInfo, &pi);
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
        post_output();
        if (!session->out_queue.Push(buf, read)) {
          break;  // teardown Stop()：会话销毁中，余量无处可去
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
        while (sent < chunk.size()) {
          DWORD written = 0;
          if (!WriteFile(session->pipe_in_write, chunk.data() + sent,
                         static_cast<DWORD>(chunk.size() - sent), &written,
                         nullptr) ||
              written == 0) {
            return;  // 管道已断（会话结束），写线程退出
          }
          sent += written;
        }
      }
    });

    // 自动执行命令仅 ssh 会话（scp 传输不注入）；重连走新会话
    // 重新武装。命令内容不进日志，只记条数。
    if (kind == "ssh" && host.startup_enabled) {
      session->startup_queue =
          sshcore::SplitStartupCommands(host.startup_commands);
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
    {
      std::lock_guard<std::mutex> lk(session->in_mu);
      session->in_stop = true;
    }
    session->in_cv.notify_all();
    // 唤醒可能因输出队列满而阻塞的读线程，否则下面 join 死锁。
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
  void DrainOutput(int session_id) {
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
    for (int chunk_no = 0; chunk_no < 4; ++chunk_no) {
      std::string chunk = session->out_queue.Take(192 * 1024);
      if (chunk.empty()) return;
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

  void AnnounceSession(const std::shared_ptr<Session>& session) {
    PushJson(L"{\"type\":\"session_opened\",\"session\":" +
             std::to_wstring(session->id) + L",\"host_id\":" +
             JsonStr(session->host_id) + L",\"title\":" +
             JsonStr(session->title) + L",\"kind\":" + JsonStr(session->kind) +
             L"}");
  }

  const sshcore::SshHost* FindHost(const std::string& id) const {
    for (const sshcore::SshHost& h : store.data.hosts) {
      if (h.id == id) return &h;
    }
    return nullptr;
  }

  void TouchLastConnected(const std::string& host_id) {
    if (SyncBusy()) return;  // 同步恢复落盘中，避免内存旧库覆盖
    for (sshcore::SshHost& h : store.data.hosts) {
      if (h.id == host_id) {
        h.last_connected = static_cast<long long>(std::time(nullptr));
        store.Save(false);
        return;
      }
    }
  }

  void ConnectHost(const std::string& host_id, int cols, int rows) {
    const sshcore::SshHost* found = FindHost(host_id);
    if (!found) {
      PushToast(L"主机不存在（可能已被删除）。");
      return;
    }
    const sshcore::SshHost host = *found;
    const std::string err = sshcore::ValidateHost(host);
    if (!err.empty()) {
      PushToast(WidenUtf8("主机配置不合法：" + err));
      return;
    }
    std::wstring error;
    auto session = StartSession(
        host, "ssh", host.name,
        sshcore::BuildSshArgs(NarrowUtf8(ssh_exe), host), cols, rows, &error);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" + JsonStrW(error) +
               L"}");
      return;
    }
    TouchLastConnected(host_id);
    AnnounceSession(session);
    PushState();  // 最近连接排序刷新
  }

  void ReconnectSession(int session_id, int cols, int rows) {
    std::shared_ptr<Session> old = FindSession(session_id);
    if (!old) return;
    const sshcore::SshHost host = old->host;
    const std::string kind = old->kind;
    if (kind != "ssh") {
      PushToast(L"传输页签请重新发起上传/下载。");
      return;
    }
    TeardownSession(old, true);
    std::wstring error;
    auto session = StartSession(
        host, "ssh", host.name,
        sshcore::BuildSshArgs(NarrowUtf8(ssh_exe), host), cols, rows, &error);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" + JsonStrW(error) +
               L"}");
      return;
    }
    // 新会话新页签，页面随后关闭旧的已断开页签（id 不复用，
    // 避免读线程投递的旧 id 消息串话）。
    TouchLastConnected(host.id);
    AnnounceSession(session);
    PushJson(L"{\"type\":\"session_replaced\",\"old\":" +
             std::to_wstring(session_id) + L"}");
    PushState();
  }

  void StartTransfer(const sshcore::SshHost& host, const std::string& title,
                     const std::vector<std::string>& argv) {
    std::wstring error;
    auto session = StartSession(host, "scp", title, argv, 100, 30, &error);
    if (!session) {
      PushJson(L"{\"type\":\"session_error\",\"message\":" + JsonStrW(error) +
               L"}");
      return;
    }
    AnnounceSession(session);
  }

  void SaveWindowPlacement() {
    if (!owner->hwnd_ || IsIconic(owner->hwnd_)) return;
    RECT rc{};
    if (!GetWindowRect(owner->hwnd_, &rc)) return;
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
                        if (GetFileAttributesExW(html.c_str(),
                                                GetFileExInfoStandard,
                                                &fad)) {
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
  MoveWindow(host, 0, 0, rc.right, rc.bottom, TRUE);
  if (controller) {
    RECT bounds{0, 0, rc.right, rc.bottom};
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
      const sshcore::SshHost host = *found;
      std::vector<std::wstring> files;
      PickFiles(true, L"选择要上传的文件", &files);
      if (files.empty()) return;
      std::vector<std::string> local;
      for (const std::wstring& f : files) local.push_back(NarrowUtf8(f));
      StartTransfer(host, "上传 → " + host.name,
                    sshcore::BuildScpUploadArgs(NarrowUtf8(scp_exe), host,
                                                local, host.upload_dir));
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
      PushToast(L"已退出登录。本地主机与私钥保留，自动同步已停止；"
                L"云端密文不受影响。");
      return;
    }
    case DeferredAction::Kind::DownloadPick: {
      if (!found) return;
      const sshcore::SshHost host = *found;
      std::wstring folder;
      if (!PickFolder(&folder)) return;
      StartTransfer(host, "下载 ← " + host.name,
                    sshcore::BuildScpDownloadArgs(
                        NarrowUtf8(scp_exe), host, action->remote_path,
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
    if (id != L"login" && id != L"browser_login") return false;
    {
      std::lock_guard<std::mutex> lk(auth->mu);
      if (auth->busy) return false;
      auth->busy = true;
    }
    const std::wstring login = MistJsonStringField(json, L"login");
    const std::wstring pass = MistJsonStringField(json, L"pass");
    const bool browser = id == L"browser_login";
    const HWND hwnd = dlg.hwnd;
    std::thread([auth, login, pass, browser, hwnd] {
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
        if (ok) {
          VaultHttpUnlock(pass);  // 与 DeskNote 同口径派生主密钥
        } else {
          const std::wstring reason = Tr(
              lerr == VaultLoginError::Network
                  ? "login_err_network"
                  : (lerr == VaultLoginError::Empty
                         ? "login_err_empty"
                         : "login_err_credentials"));
          reply = L"{\"type\":\"result\",\"ok\":false,\"error\":\"" +
                  MistJsonEscape(reason) + L"\"}";
        }
      }
      if (ok) reply = L"{\"type\":\"result\",\"ok\":true}";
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
    if (close_after) MistWebDialogClose(&dlg);
  };
  const std::wstring login_title = Tr("login_title_account");
  MistWebDialogRun(&dlg, login_title.c_str(), 400, 425);
  bool changed = false, switched = false, token_changed = false;
  RefreshLoginState(&changed, &switched, &token_changed);
  if (sync_logged_in) {
    // 登录后先与绑定账号对账：换了账号则重置旧状态并要求重新
    // 确认，绝不沿用旧账号 vv/dirty 自动上传到新账号。
    SyncOp op;
    op.kind = SyncOp::Kind::AccountChanged;
    EnqueueSyncOp(std::move(op));
  }
  PushSyncStatus();
  if (sync_logged_in) {
    // 首次登录本地已有数据：不静默上传/覆盖，引导到同步弹窗
    // 明确选择开启同步（核对/冲突保留两份）或拉取恢复。
    PushJson(L"{\"type\":\"account_logged_in\"}");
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

  if (type == L"ready") {
    web_ready = true;
    PushState();
    PushSyncStatus();
  } else if (type == L"connect") {
    ConnectHost(NarrowUtf8(MistJsonStringField(json, L"host_id")),
                MistJsonIntField(json, L"cols", 100),
                MistJsonIntField(json, L"rows", 30));
  } else if (type == L"reconnect") {
    ReconnectSession(MistJsonIntField(json, L"session", -1),
                     MistJsonIntField(json, L"cols", 100),
                     MistJsonIntField(json, L"rows", 30));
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
    // 输入不落日志（可能含密码）。队列封顶防页面异常灌爆。
    {
      std::lock_guard<std::mutex> lk(session->in_mu);
      if (session->in_queue.size() > 4 * 1024 * 1024) return;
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
    if (SyncBusy()) {
      PushJson(L"{\"type\":\"form_error\",\"message\":\"同步进行中，"
               L"请稍候再保存主机。\"}");
      return;
    }
    sshcore::SshHost host;
    host.id = NarrowUtf8(MistJsonStringField(json, L"id"));
    host.name = NarrowUtf8(MistJsonStringField(json, L"name"));
    host.host = NarrowUtf8(MistJsonStringField(json, L"host"));
    host.port = MistJsonIntField(json, L"port", 0);
    host.user = NarrowUtf8(MistJsonStringField(json, L"user"));
    host.identity_file = NarrowUtf8(MistJsonStringField(json, L"identity_file"));
    host.jump = NarrowUtf8(MistJsonStringField(json, L"jump"));
    host.local_forwards = NarrowUtf8(MistJsonStringField(json, L"local_forwards"));
    host.remote_forwards = NarrowUtf8(MistJsonStringField(json, L"remote_forwards"));
    host.agent_forward = JsonBoolField(json, L"agent_forward");
    host.upload_dir = NarrowUtf8(MistJsonStringField(json, L"upload_dir"));
    host.note = NarrowUtf8(MistJsonStringField(json, L"note"));
    host.startup_commands =
        NarrowUtf8(MistJsonStringField(json, L"startup_commands"));
    host.startup_enabled =
        JsonBoolFieldDefault(json, L"startup_enabled", true);
    const std::string err = sshcore::ValidateHost(host);
    if (!err.empty()) {
      PushJson(L"{\"type\":\"form_error\",\"message\":" +
               JsonStrW(WidenUtf8(err)) + L"}");
      return;
    }
    bool replaced = false;
    for (sshcore::SshHost& existing : store.data.hosts) {
      if (!host.id.empty() && existing.id == host.id) {
        host.last_connected = existing.last_connected;
        existing = host;
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      host.id = NewSshHostId();
      store.data.hosts.push_back(host);
    }
    if (!store.Save(false)) {
      PushJson(L"{\"type\":\"form_error\",\"message\":\"保存失败：主机库"
               L"处于保护模式或 DPAPI 加密失败，未写入磁盘。\"}");
      store.Load();  // 回滚内存到磁盘状态，避免假保存
      PushState();
      return;
    }
    NotifySshSyncChanged();
    PushSyncStatus();
    PushJson(L"{\"type\":\"host_saved\",\"id\":" + JsonStr(host.id) + L"}");
    PushState();
  } else if (type == L"delete_host") {
    if (SyncBusy()) {
      PushToast(L"同步进行中，请稍候再删除主机。");
      return;
    }
    const std::string id = NarrowUtf8(MistJsonStringField(json, L"id"));
    auto& hosts = store.data.hosts;
    hosts.erase(std::remove_if(hosts.begin(), hosts.end(),
                               [&](const sshcore::SshHost& h) {
                                 return h.id == id;
                               }),
                hosts.end());
    if (!store.Save(true)) {  // 用户显式删除，允许删到空
      PushToast(L"删除失败：主机库处于保护模式，未写入磁盘。");
      store.Load();
    } else {
      NotifySshSyncChanged();
      PushSyncStatus();
    }
    PushState();
  } else if (type == L"save_settings") {
    if (SyncBusy()) {
      PushToast(L"同步进行中，请稍候再改设置。");
      return;
    }
    store.data.settings.font_family =
        NarrowUtf8(MistJsonStringField(json, L"font_family"));
    store.data.settings.font_size =
        std::max(10, std::min(24, MistJsonIntField(json, L"font_size", 14)));
    if (!store.Save(false)) {
      PushToast(L"字体设置保存失败（主机库保护模式）。");
    } else {
      NotifySshSyncChanged();  // 字体设置随同步包跨设备
      PushSyncStatus();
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
    // 先清同步口令停自动同步，再后台吊销会话（网络不卡 UI）；
    // token 账号绑定保证登出途中不串号上传。本地数据保留。
    SyncOp lock_op;
    lock_op.kind = SyncOp::Kind::Lock;
    EnqueueSyncOp(std::move(lock_op));
    const HWND notify = owner->hwnd_;
    std::thread([notify] {
      VaultHttpLogout();
      auto* done = new DeferredAction{
          DeferredAction::Kind::AccountLogoutDone, "", ""};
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
    } else if (type == L"sync_enable") {
      if (JsonBoolField(json, L"enabled")) {
        if (!require_login()) return;
        if (!snap.unlocked) {
          PushSyncStatus(false, L"开启自动同步前请先设置/输入同步口令。");
          return;
        }
        SyncOp op;
        op.kind = SyncOp::Kind::Enable;
        op.manual = true;
        EnqueueSyncOp(std::move(op));
      } else {
        SyncOp op;
        op.kind = SyncOp::Kind::Disable;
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
      op.enable_after = intent == L"enable";
      op.pull_after = intent == L"pull";
      op.confirmed = confirmed;
      op.manual = true;
      EnqueueSyncOp(std::move(op));
    } else if (type == L"sync_now") {
      if (!require_login()) return;
      if (!snap.enabled || !snap.unlocked) {
        PushSyncStatus(false, L"请先开启自动同步并解锁。");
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
  int x = s.win_x >= 0 ? s.win_x
                       : work.left + (work.right - work.left - width) / 2;
  int y = s.win_y >= 0 ? s.win_y
                       : work.top + (work.bottom - work.top - height) / 2;
  // 存量位置可能落在已拔掉的显示器上：夹回主工作区可见范围。
  x = std::max(static_cast<int>(work.left) - width + 160,
               std::min(x, static_cast<int>(work.right) - 160));
  y = std::max(static_cast<int>(work.top),
               std::min(y, static_cast<int>(work.bottom) - 80));
  hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, kClassName, L"DeskTerm SSH 终端",
                          WS_OVERLAPPEDWINDOW, x, y, width, height, nullptr,
                          nullptr, instance, this);
  if (!hwnd_) return false;
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  ApplyBrandWindowIcons(hwnd_);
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
  }
  impl_->InitSync();
  impl_->CreateWebView();
  return true;
}

void SshTerminalWindow::Destroy() {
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
  switch (msg) {
    case WM_SIZE:
      impl_->ResizeWebView();
      return 0;
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      info->ptMinTrackSize = {760, 480};
      return 0;
    }
    case kMsgOutput:
      impl_->DrainOutput(static_cast<int>(wparam));
      return 0;
    case kMsgExited: {
      const int session_id = static_cast<int>(wparam);
      impl_->DrainOutput(session_id);  // 先把尾部输出推完再报断开
      std::shared_ptr<Impl::Session> session = impl_->FindSession(session_id);
      if (session) {
        impl_->PushJson(L"{\"type\":\"session_exited\",\"session\":" +
                        std::to_wstring(session_id) +
                        L",\"exit_code\":" +
                        std::to_wstring(session->exit_code.load()) + L"}");
        LogLineA("[ssh] session %d exited code=%d", session_id,
                 session->exit_code.load());
      }
      return 0;
    }
    case kMsgDeferred:
      impl_->RunDeferred(reinterpret_cast<Impl::DeferredAction*>(lparam));
      return 0;
    case kMsgSyncDone:
      impl_->OnSyncDone(reinterpret_cast<Impl::SyncDone*>(lparam));
      return 0;
    case WM_TIMER:
      if (wparam == kSyncTimerId) impl_->OnSyncTimer();
      if (wparam == kStartupTimerId) impl_->OnStartupTimer();
      return 0;
    case WM_CLOSE: {
      const int active = impl_->ActiveCount();
      if (!impl_->quitting && (active > 0 || impl_->SyncBusy())) {
        std::wstring text;
        if (active > 0) {
          text += L"仍有 " + std::to_wstring(active) +
                  L" 个 SSH 会话连接中。";
        }
        if (impl_->SyncBusy()) {
          text += L"主机与私钥同步正在进行，关闭将等待其完成"
                  L"（网络慢时可能需要一会儿）。";
        }
        text += L"关闭窗口将断开全部会话并退出 DeskTerm。确定关闭吗？";
        if (!MistConfirm(hwnd_, L"DeskTerm SSH 终端", text.c_str(),
                         MistMsgTone::Warn)) {
          return 0;  // 取消：窗口与会话保持
        }
      }
      KillTimer(hwnd_, kSyncTimerId);
      KillTimer(hwnd_, kStartupTimerId);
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
