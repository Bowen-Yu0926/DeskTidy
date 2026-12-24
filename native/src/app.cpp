#include "app.h"
#include "gdiplus_encoder.h"

#include "autostart.h"
#include "desktop_dblclick.h"
#include "desktop_items.h"
#include "desktop_shell.h"
#include "deskterm_launch.h"
#include "display_geom.h"
#include "first_run.h"
#include "hotkey_help.h"
#include "hotkey_store.h"
#include "i18n.h"
#include "icon_actions.h"
#include "lifecycle_guard.h"
#include "log.h"
#include "rule_match_guard.h"
#include "rule_migration_guard.h"
#include "organize.h"
#include "organize_suppress.h"
#include "save_failure_notice.h"
#include "screen_record.h"
#include "toast.h"
#include "totp_add_dialog.h"
#include "totp_qr_export.h"
#include "vault_http.h"
#include "native_cleanup.h"
#include "page_folders.h"
#include "snapshot_ui.h"
#include "whitelist.h"
#include "paths_util.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "prompt_text.h"
#include "cli_ipc.h"
#include "ipc_guard.h"
#include "fence_keys.h"
#include "fence_style.h"
#include "theme_surface.h"
#include "layout_editor.h"
#include "python_layout_sync.h"
#include "shell_clipboard.h"
#include "shell_context_menu.h"
#include "pin_store.h"
#include "brand_mark.h"
#include "namespace_icons.h"
#include "shell_icons.h"
#include "shell_verbs.h"
#include "desknote_launch.h"
#include "file_assoc.h"
#include "float_placements.h"
#include "snapshot.h"
#include "tool_paths.h"
#include "tools_misc.h"
#include "ui_theme.h"
#include "update_check.h"
#include "rules_editor.h"

#include <CommCtrl.h>
#include <commdlg.h>
#include <cstring>
#include <Shellapi.h>
#include <windowsx.h>
#include <ShlObj.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <functional>
#include <memory>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#pragma comment(lib, "gdiplus.lib")

// Defined in layout.cpp — scales the stored layout old work area → new (U4).
// Declared at global scope so it links against the external definition.
bool PrepareDestinationProfileForDisplayChange(const RECT& old_work,
                                               const RECT& new_work);

namespace {
constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT kMsgBandRestore = WM_APP + 40;
constexpr UINT kMsgDesktopDblClick = WM_APP + 41;
constexpr UINT kMsgLlHotkey = WM_APP + 42;
constexpr UINT kMsgRelayHotkey = WM_APP + 43;  // LPARAM = new std::string*
constexpr UINT kHotkeyBase = 100;
// 历史保留的注销槽位数（≥ 默认热键数）。实际注销取 max(此值, hotkeys_.size())。
constexpr size_t kHotkeySlotCount = 32;
constexpr UINT kTimerRestore = 40;
constexpr UINT kTimerPet = 41;
constexpr UINT kTimerWatch = 42;
constexpr UINT kTimerBandSettle = 43;
// Upper bound on how long a Win+D transition may keep the settle timer alive.
// The shell's re-composite settles well inside this; the cap only exists so a
// permanently flapping band probe cannot spin the timer forever.
constexpr ULONGLONG kBandSettleMaxMs = 1500;
constexpr UINT kTimerUpdate = 44;
constexpr UINT kTimerDeferredCapture = 46;
constexpr UINT kTimerOpenSettingsOrg = 47;
constexpr UINT kTimerDisplayChange = 49;
constexpr UINT kTimerIconsRefresh = 50;
constexpr UINT kTimerMemTrim = 51;
constexpr UINT kTimerPersistLayouts = 52;
constexpr UINT kTimerReflowPublic = 53;
// Debounced desktop content refresh after SHChangeNotify / portal watch
// (Fences/Explorer: wait for the FS event to settle, then one scan).
constexpr UINT kTimerDesktopShell = 54;
// Explorer paste is async: SHCNE_CREATE/UPDATEDIR for a multi-file paste land
// seconds after OnDesktopPaste's immediate rescan. Instead of a fixed "ignore
// everything for N ms" window (which swallowed late events until the next
// PollChanged), suppress only while a burst is actually arriving: each
// suppressed notify extends the deadline by this much, and once the burst
// stops the very next notify — even minutes later — goes through.
constexpr UINT kPasteRescanSuppressMs = 400;
// Single-App process (g_app_for_hook is assigned/released per instance), so a
// file-scope deadline is equivalent to an App member here — see app.h note on
// last_manual_refresh_.
ULONGLONG g_paste_rescan_deadline = 0;
// 账号统一口径（三进程一致）：已登录已解锁 / 已登录待解锁 / 未登录·仅本机。
// 上次已知 login 用于跨进程广播区分被动登出 / 换号 / 同账号 token 轮换
// （轮换不 toast 防刷屏）。单 App 进程，file-scope 等价于成员（同上）。
// 只在本进程登录/退出/解锁、广播处理、会话过期清理与 Init 末尾更新，
// 不在 PushExtensionSettings 里顺手更新——否则广播消息排队期间的普通
// 刷新会先把新 login 记下，被动登出/换号 toast 就被吞掉。
std::wstring g_last_known_account_login;
bool g_last_known_account_login_init = false;
// 广播伪造缓解①（F2-14）：上次已处理广播时的会话文件指纹；
// 文件未变的重复/伪造广播 no-op。
uint64_t g_last_session_fingerprint = 0;
bool g_last_session_fingerprint_init = false;

std::wstring CurrentAccountLogin() {
  return VaultHttpLoggedIn() ? VaultHttpSessionLogin() : std::wstring();
}

void RememberCurrentAccountLogin() {
  g_last_known_account_login = CurrentAccountLogin();
  g_last_known_account_login_init = true;
  g_last_session_fingerprint = VaultHttpSessionFileFingerprint();
  g_last_session_fingerprint_init = true;
}

// 托盘菜单文本里的 & 是助记符前缀，账号名含 & 时须双写转义。
std::wstring EscapeMenuText(const std::wstring& text) {
  std::wstring out;
  out.reserve(text.size());
  for (wchar_t c : text) {
    out += c;
    if (c == L'&') out += L'&';
  }
  return out;
}

// 登录成功 toast：带账号名，并按实际解锁态区分（浏览器登录等
// 无主密钥场景是「待解锁」，不能假报云同步已解锁）。
std::wstring AccountSignedInToast() {
  return TrFmt(VaultHttpHasMasterKey()
                   ? "toast_account_signed_in_unlocked"
                   : "toast_account_signed_in_locked",
               CurrentAccountLogin());
}
// Idle warm-paint for soft-parked (off-page) fences — one per tick.
constexpr UINT kTimerWarmFences = 55;
// Work-spreader cadence for kTimerWarmFences. Each tick does one full DWM
// layered blit on the UI thread, so 32ms (31 Hz) hogged the pump and could
// hitch an in-progress fence drag when several fences were parked. 80ms (12.5
// warm-blits/sec) still warms a dozen fences in under a second but leaves the
// UI thread far more headroom.
constexpr UINT kWarmFencesTickMs = 80;
constexpr UINT kTimerWebViewWarm = 56;
// Hybrid-GPU (Optimus) recovery: re-upload visible overlays after boot settles.
constexpr UINT kTimerOverlayRefresh = 57;
// After fence→desktop unpin: Present must run off the OLE stack (see Reveal).
constexpr UINT kTimerRevealPublic = 58;
constexpr UINT kTimerClipboard = 59;
// Deferred non-critical boot tail, fired just after Init returns so the
// first frame (fences/island/pet) paints before autostart COM queries,
// the first-run guide and startup organize run.
constexpr UINT kTimerBootDeferred = 60;
constexpr UINT kMsgOrganizeDone = WM_APP + 49;
constexpr UINT kMsgDesktopBlankDown = WM_APP + 50;
constexpr UINT kMsgDesktopPaste = WM_APP + 51;
constexpr UINT kMsgShellNotify = WM_APP + 52;
constexpr UINT kMsgHideOffPage = WM_APP + 53;
constexpr UINT kMsgRevealPublic = WM_APP + 54;
// Desktop FG with apps still restored: sink band (no Win+D HWND_TOP restore).
// +55 is kDeskTidyMsgIconsPreloaded (desktop_items.h).
constexpr UINT kMsgSeatUnderApps = WM_APP + 56;
// FG hook posts only this — never call Shell/Z-order APIs inside WinEvent.
constexpr UINT kMsgFgChanged = WM_APP + 57;
// Organized blank wallpaper RMB → Desktop background menu (Paste/New/Undo).
constexpr UINT kMsgDesktopBlankRClick = WM_APP + 58;
// Hook-driven desktop marquee (the overlay must not SetCapture).
constexpr UINT kMsgDesktopRubberMove = WM_APP + 59;
constexpr UINT kMsgDesktopRubberUp = WM_APP + 61;
// Background desktop enumeration done (LPARAM = DesktopScanResult*).
// +62 is kMsgPrunePins (pinned_image.h), handled by the same window.
constexpr UINT kMsgDesktopScanDone = WM_APP + 63;
constexpr UINT kMsgTotpShowUnlock = WM_APP + 162;
// Esc closes the TOTP card (it is WS_EX_NOACTIVATE and never gets keys).
constexpr UINT kMsgTotpHide = WM_APP + 164;
// 管理员账号管理：后台线程完成后唤醒主线程
constexpr UINT kMsgAdminDone = WM_APP + 163;
// 会话因 401 过期或外部登出被清空：唤醒主线程刷新设置页与验证器 UI
constexpr UINT kMsgVaultSessionCleared = WM_APP + 165;
// 关闭 SSH 终端开关的异步确认（有活跃会话时先确认断开；脱离
// WebView2 WebMessageReceived 重入上下文弹 Mist 确认框）。
constexpr UINT kMsgSshDisableFlow = WM_APP + 167;
// Authenticated CLI actions queue here (LPARAM = std::wstring*) instead
// of executing inside WM_COPYDATA: sender timeout + retry used to
// double-deliver, and a modal action froze the sender (AUDIT4 P1-2).
constexpr UINT kMsgCliActionQueued = WM_APP + 168;
constexpr WPARAM kAdminKindList = 1;
constexpr WPARAM kAdminKindCreate = 2;
constexpr WPARAM kAdminKindReset = 3;
constexpr WPARAM kAdminKindDelete = 4;
// kDeskTidyMsgIconsPreloaded (desktop_items.h) — STA icon preload done.
constexpr DWORD kTrayOpenDebounceMs = 450;
// Min interval between full DisplayFingerprint() recomputes on the 2s watch
// tick. WM_DISPLAYCHANGE handles real topology changes immediately; this is
// only a fallback, so a 10s cadence keeps EnumDisplayMonitors+GetDeviceCaps
// off the hot path without missing changes.
constexpr ULONGLONG kDisplayFingerprintIntervalMs = 10000;
constexpr wchar_t kMsgClass[] = L"DeskTidyNativeMsg";
std::atomic<bool> g_organize_busy{false};
// Coalesce organize requests while a worker runs (watch + manual + reassign).
std::atomic<bool> g_organize_pending{false};
std::atomic<bool> g_organize_pending_quiet{true};
std::atomic<bool> g_organize_pending_reassign{false};
// Count monitors encoded in a DisplayFingerprint() string ("|"-joined panels).
int CountMonitorsInFingerprint(const std::string& fp) {
  if (fp.empty()) {
    return 0;
  }
  int n = 1;
  for (char c : fp) {
    if (c == '|') {
      ++n;
    }
  }
  return n;
}

std::wstring ParentDirOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

bool PathIsUnderRoot(const std::wstring& path, const std::wstring& root) {
  if (root.empty() || path.size() <= root.size()) {
    return false;
  }
  if (_wcsnicmp(path.c_str(), root.c_str(), root.size()) != 0) {
    return false;
  }
  const wchar_t sep = path[root.size()];
  return sep == L'\\' || sep == L'/';
}

bool PathIsDesktopChild(const std::wstring& path, const std::wstring& desk) {
  return !desk.empty() &&
         _wcsicmp(ParentDirOf(path).c_str(), desk.c_str()) == 0;
}

// Folder Portal → virtual fence: FO onto Desktop first so the same path is not
// dual-listed (portal scan + pin). Explorer off-Desktop pin-only stays intact.
DWORD LandPortalSourcesOnDesktop(
    HWND owner, const std::vector<std::unique_ptr<FenceWindow>>& fences,
    const std::vector<std::wstring>& paths, std::vector<std::wstring>* out) {
  if (!out) {
    return DROPEFFECT_NONE;
  }
  out->clear();
  out->reserve(paths.size());
  PWSTR desk_raw = nullptr;
  std::wstring desk;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
      desk_raw) {
    desk = desk_raw;
    CoTaskMemFree(desk_raw);
  }
  std::vector<std::wstring> portal_roots;
  for (const auto& f : fences) {
    if (!f || f->PortalPath().empty()) {
      continue;
    }
    portal_roots.push_back(f->PortalPath());
  }
  const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  int moved = 0;
  int ok = 0;
  for (const auto& src : paths) {
    if (src.empty()) {
      continue;
    }
    bool from_portal = false;
    for (const auto& root : portal_roots) {
      if (PathIsUnderRoot(src, root)) {
        from_portal = true;
        break;
      }
    }
    if (!from_portal || PathIsDesktopChild(src, desk) || desk.empty()) {
      out->push_back(src);
      ++ok;
      continue;
    }
    bool do_move = SameVolume(src, desk);
    if (ctrl) {
      do_move = false;
    }
    if (shift) {
      do_move = true;
    }
    std::wstring dest;
    if (!MoveOrCopyFileIntoDir(owner, src, desk, do_move, &dest) ||
        dest.empty()) {
      continue;
    }
    SuppressOrganizePath(src);
    SuppressOrganizePath(dest);
    out->push_back(dest);
    ++ok;
    if (do_move) {
      ++moved;
    }
  }
  if (ok <= 0) {
    return DROPEFFECT_NONE;
  }
  if (moved == ok) {
    return DROPEFFECT_MOVE;
  }
  return DROPEFFECT_COPY;
}

App* g_app_for_hook = nullptr;
HWND g_band_hwnd = nullptr;
HHOOK g_kb_hook = nullptr;

// P1-12: floating drop-hint window (layered, rounded, no-activate).
constexpr wchar_t kPinHintClass[] = L"DeskTidyPinHint";
HWND g_pin_hint_hwnd = nullptr;

// Shutdown steps must never let one failing step (SEH access violation or a
// C++ exception) abort the rest. C++ exceptions are caught in InvokeStepBody
// (no __try there) and SEH faults in RunShutdownStep (no C++ objects there) —
// kept in separate functions because MSVC forbids mixing __try with try/catch
// inside one function (/EHsc).
void InvokeStepBody(const std::function<void()>& body) {
  try {
    body();
  } catch (...) {
    LogLineA("[shutdown] step body threw C++ exception");
  }
}

void RunShutdownStep(const char* name, const std::function<void()>& body) {
  LogLineA("[shutdown] %s begin", name);
  __try {
    InvokeStepBody(body);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    LogLineA("[shutdown] %s SEH exception code=0x%08X", name,
             static_cast<unsigned int>(GetExceptionCode()));
  }
  LogLineA("[shutdown] %s end", name);
}

LRESULT CALLBACK PinHintWndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
  if (msg == WM_NCHITTEST) {
    return HTTRANSPARENT;
  }
  return DefWindowProcW(hwnd, msg, w, l);
}

void EnsurePinHintWindow(HINSTANCE inst) {
  if (g_pin_hint_hwnd) {
    return;
  }
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = PinHintWndProc;
  wc.hInstance = inst;
  wc.lpszClassName = kPinHintClass;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    return;
  }
  // 严禁赋予 WS_EX_TOPMOST，且始终启用 WS_EX_TRANSPARENT 避免拦截拖拽/任务栏点击。
  g_pin_hint_hwnd =
      CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                          WS_EX_LAYERED | WS_EX_TRANSPARENT,
                      kPinHintClass, L"", WS_POPUP, 0, 0, 16, 16, nullptr,
                      nullptr, inst, nullptr);
}

void ShowPinHintWindow(HINSTANCE inst, const std::wstring& text, POINT cursor) {
  EnsurePinHintWindow(inst);
  if (!g_pin_hint_hwnd) {
    return;
  }
  auto clamp_hint_pos = [](POINT c, int w, int h, int* ox, int* oy) {
    const RECT work = WorkAreaAtPoint(c);
    int x = c.x + 12;
    int y = c.y + 12;
    if (x + w > work.right) x = c.x - w - 12;
    if (y + h > work.bottom) y = c.y - h - 12;
    *ox = (std::max)(static_cast<int>(work.left),
                     (std::min)(x, static_cast<int>(work.right) - w));
    *oy = (std::max)(static_cast<int>(work.top),
                     (std::min)(y, static_cast<int>(work.bottom) - h));
  };
  static std::wstring s_last_text;
  static int s_last_w = 0;
  static int s_last_h = 0;
  if (text == s_last_text && s_last_w > 0 && s_last_h > 0) {
    int x = 0, y = 0;
    clamp_hint_pos(cursor, s_last_w, s_last_h, &x, &y);
    SetWindowPos(g_pin_hint_hwnd, HWND_TOP, x, y, s_last_w, s_last_h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return;
  }
  static ULONG_PTR gdi_token = 0;
  if (!gdi_token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&gdi_token, &input, nullptr);
  }
  Gdiplus::FontFamily family(L"Microsoft YaHei UI");
  const Gdiplus::FontFamily* face =
      family.IsAvailable() ? &family : Gdiplus::FontFamily::GenericSansSerif();
  Gdiplus::Font font(face, 13.0f, Gdiplus::FontStyleRegular,
                     Gdiplus::UnitPixel);
  Gdiplus::Bitmap tmp(1, 1, PixelFormat32bppARGB);
  Gdiplus::Graphics mg(&tmp);
  Gdiplus::RectF mbox;
  mg.MeasureString(text.c_str(), -1, &font, Gdiplus::PointF(0, 0), &mbox);
  const int pad_x = 14;
  const int pad_y = 7;
  const int w = (std::max)(16, static_cast<int>(mbox.Width + 0.5f) + pad_x * 2);
  const int h = (std::max)(16, static_cast<int>(mbox.Height + 0.5f) + pad_y * 2);

  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return;
  }
  HGDIOBJ old = SelectObject(mem, dib);
  std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  {
    Gdiplus::Graphics g(mem);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    const int radius = 8;
    Gdiplus::GraphicsPath path;
    const int rr = radius * 2;
    if (rr > 2 && rr < w && rr < h) {
      path.AddArc(0, 0, rr, rr, 180, 90);
      path.AddArc(w - rr, 0, rr, rr, 270, 90);
      path.AddArc(w - rr, h - rr, rr, rr, 0, 90);
      path.AddArc(0, h - rr, rr, rr, 90, 90);
      path.CloseFigure();
    } else {
      path.AddRectangle(Gdiplus::Rect(0, 0, w, h));
    }
    Gdiplus::SolidBrush bg(Gdiplus::Color(214, 22, 27, 34));
    g.FillPath(&bg, &path);
    Gdiplus::Pen edge(Gdiplus::Color(120, 120, 170, 255), 1.0f);
    g.DrawPath(&edge, &path);
    Gdiplus::SolidBrush text_br(Gdiplus::Color(255, 255, 255, 255));
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    Gdiplus::RectF box(0.f, 0.f, static_cast<Gdiplus::REAL>(w),
                       static_cast<Gdiplus::REAL>(h));
    g.DrawString(text.c_str(), -1, &font, box, &fmt, &text_br);
  }
  {
    auto* px = static_cast<uint32_t*>(bits);
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < total; ++i) {
      const uint32_t c = px[i];
      const uint32_t a = (c >> 24) & 0xFFu;
      if (a == 0) {
        px[i] = 0;
      } else if (a < 255) {
        const uint32_t r = (((c >> 16) & 0xFFu) * a + 127u) / 255u;
        const uint32_t g_ch = (((c >> 8) & 0xFFu) * a + 127u) / 255u;
        const uint32_t b = ((c & 0xFFu) * a + 127u) / 255u;
        px[i] = (a << 24) | (r << 16) | (g_ch << 8) | b;
      }
    }
  }
  int x = 0, y = 0;
  clamp_hint_pos(cursor, w, h, &x, &y);
  // Win11 分层窗口规范：先 ShowWindow 再 UpdateLayeredWindow，避免首次空白。
  if (!IsWindowVisible(g_pin_hint_hwnd)) {
    SetWindowPos(g_pin_hint_hwnd, HWND_TOP, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
  POINT origin{x, y};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateLayeredWindow(g_pin_hint_hwnd, screen, &origin, &size, mem, &src, 0,
                      &blend, ULW_ALPHA);
  s_last_text = text;
  s_last_w = w;
  s_last_h = h;
  SelectObject(mem, old);
  DeleteObject(dib);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
}

void HidePinHintWindow() {
  if (g_pin_hint_hwnd) {
    ShowWindow(g_pin_hint_hwnd, SW_HIDE);
  }
}

// 配置文件损坏降级（loaded_ok 守卫拦截保存）时的一次性提示：开机
// 保存与退出保存都会走到这里，进程内只提示一次，不刷屏。只查开机
// 必已 Load 的 store（未 Load 的 guard 为 Unknown，LoadedOk 同为
// false，查了会误报）；白名单/分页文件夹/类别在首次使用时才 Load，
// 其降级由各自保存路径的日志兜底。退出时 toast 可能来不及绘制，
// 开机提示是主信号，退出调用只补日志与迟发现的降级。
void NotifyDegradedStoresOnce() {
  static bool notified = false;
  if (notified) {
    return;
  }
  std::wstring names;
  auto add = [&names](bool ok, const wchar_t* label) {
    if (ok) {
      return;
    }
    if (!names.empty()) {
      names += Tr("toast_list_sep");
    }
    names += label;
  };
  add(AppPrefsLoadedOk(), Tr("toast_store_settings").c_str());
  add(LayoutLoadedOk(), Tr("toast_store_layout").c_str());
  add(PinsLoadedOk(), Tr("toast_store_pins").c_str());
  add(FloatPlacementsLoadedOk(), Tr("toast_store_floats").c_str());
  add(HotkeysLoadedOk(), Tr("toast_store_hotkeys").c_str());
  add(RulesLoadedOk(), Tr("toast_store_rules").c_str());
  if (names.empty()) {
    return;
  }
  notified = true;
  LogLine(L"[store] degraded config(s) not saved over: %s", names.c_str());
  ShowToastTimed(TrFmt("toast_config_damaged", names), 8000);
}
}  // namespace

struct OrganizeJobResult {
  PinMap pins;
  PinMap pins_at_start;
  // Scan-order (path, fence_id) for pin_order append — not unordered_map iter.
  std::vector<std::pair<std::wstring, std::string>> neu;
  int n = 0;
  int hosted = 0;
  bool quiet = false;
  bool reassign = false;
  // Reassign replaces the whole map — abort if the user edited pins mid-job.
  unsigned long long pins_epoch = 0;
};

namespace {

LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
  if (code != HC_ACTION) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  // Single WH_KEYBOARD_LL for the process: fence shortcuts + desktop paste +
  // Win+D band restore + configured hotkeys (was three hooks on every key).
  // Win+D band restore must be detected BEFORE any consumer that can swallow
  // the 'D' keydown. HandleFenceKeyDown treats a bare 'D' as typeahead when the
  // cursor is over a fence, and returns 1 from the LL hook — which used to hide
  // Win+D completely (fences never re-seated after the desktop flipped). The
  // Win modifier is not VK_CONTROL/SHIFT/MENU, so the fence path never knew it
  // was a system chord. Post (never swallow) so Explorer still gets Win+D.
  if ((wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) && g_band_hwnd) {
    const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    if (kb && kb->vkCode == 'D') {
      const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                       (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
      if (win) {
        PostMessageW(g_band_hwnd, kMsgBandRestore, 1, 0);
        return CallNextHookEx(nullptr, code, wparam, lparam);
      }
    }
    if (kb && kb->vkCode == 'L') {
      const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                       (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
      if (win) {
        return CallNextHookEx(nullptr, code, wparam, lparam);
      }
    }
  }
  // Esc closes the TOTP card. Post only, never swallow: Esc still
  // belongs to whatever app/fence has focus. The card itself is
  // WS_EX_NOACTIVATE and never receives key messages.
  // ...but not when a higher transient surface owns this Esc: the
  // pet menu / island keyboard mode below swallow Esc to close
  // themselves, and posting the TOTP hide as well closed both
  // layers on one keypress.
  if ((wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) &&
      g_app_for_hook && g_app_for_hook->MessageHwnd() &&
      g_app_for_hook->TotpPanelVisible() &&
      !g_app_for_hook->PetMenuOpen() &&
      !g_app_for_hook->IslandKeyboardModeActive()) {
    const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    if (kb && kb->vkCode == VK_ESCAPE) {
      PostMessageW(g_app_for_hook->MessageHwnd(), kMsgTotpHide, 0, 0);
    }
  }
  // Pet right-click menu keyboard cursor: the panel is NOACTIVATE
  // and never sees keys, so route Esc/Up/Down/Tab/Enter/Space
  // through this same single hook (no second hook, nothing resident
  // beyond the menu_open flag check). Same gates as the island:
  // plain keys only (Shift allowed for reverse Tab) and only while
  // the desktop shell is foreground — an app/game/IME in front
  // keeps its keys untouched and the menu still closes by mouse.
  // Ahead of the island/fence paths: an open menu is the topmost
  // transient surface and owns these keys while it is up.
  if ((wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) &&
      g_app_for_hook && g_app_for_hook->PetMenuOpen() &&
      g_app_for_hook->PetMenuHwnd()) {
    const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    const bool menu_key =
        kb && (kb->vkCode == VK_ESCAPE || kb->vkCode == VK_UP ||
               kb->vkCode == VK_DOWN || kb->vkCode == VK_TAB ||
               kb->vkCode == VK_RETURN || kb->vkCode == VK_SPACE);
    const bool plain = (GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0 &&
                       (GetAsyncKeyState(VK_MENU) & 0x8000) == 0 &&
                       (GetAsyncKeyState(VK_LWIN) & 0x8000) == 0 &&
                       (GetAsyncKeyState(VK_RWIN) & 0x8000) == 0;
    if (menu_key && plain && ForegroundIsDesktopShell()) {
      PostMessageW(g_app_for_hook->PetMenuHwnd(), WM_APP + 64, kb->vkCode,
                   (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 ? 1 : 0);
      return 1;
    }
  }
  // Island keyboard mode (hotkey-pinned open): arrows/Tab/Enter/Esc drive
  // the slot cursor, but only while the desktop shell is foreground —
  // switching to an app hands its keys back untouched (the island stays
  // pinned open visually until Esc on the desktop, mouse takeover, or
  // the hotkey again). Posted, never handled inside the hook.
  if ((wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) &&
      g_app_for_hook && g_app_for_hook->IslandKeyboardModeActive() &&
      g_app_for_hook->IslandHwnd()) {
    const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    const bool island_key =
        kb && (kb->vkCode == VK_UP || kb->vkCode == VK_DOWN ||
               kb->vkCode == VK_LEFT || kb->vkCode == VK_RIGHT ||
               kb->vkCode == VK_TAB || kb->vkCode == VK_RETURN ||
               kb->vkCode == VK_SPACE || kb->vkCode == VK_ESCAPE ||
               kb->vkCode == VK_HOME || kb->vkCode == VK_END);
    const bool plain = (GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0 &&
                       (GetAsyncKeyState(VK_MENU) & 0x8000) == 0 &&
                       (GetAsyncKeyState(VK_LWIN) & 0x8000) == 0 &&
                       (GetAsyncKeyState(VK_RWIN) & 0x8000) == 0;
    if (island_key && plain && ForegroundIsDesktopShell()) {
      PostMessageW(g_app_for_hook->IslandHwnd(), WM_APP + 62, kb->vkCode,
                   (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 ? 1 : 0);
      return 1;
    }
  }
  if (TryHandleFenceLlKey(wparam, lparam)) {
    return 1;
  }
  if (TryHandleDesktopPasteLlKey(wparam, lparam)) {
    return 1;
  }
  if (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) {
    const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    if (kb) {
      // Fast bypass: Win+L is system lock workstation chord, never delay.
      if (kb->vkCode == 'L') {
        const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                         (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
        if (win) {
          return CallNextHookEx(nullptr, code, wparam, lparam);
        }
      }
      // P1-28 Tier A: when exclusive fullscreen swallows RegisterHotKey /
      // WM_HOTKEY, still match configured chords via LL hook.
      if (g_app_for_hook && g_app_for_hook->MessageHwnd()) {
        g_app_for_hook->TryDispatchLlHotkey(kb->vkCode);
      }
    }
  }
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

std::unordered_map<std::string, std::wstring> FenceTitlesOf(
    const std::vector<std::unique_ptr<FenceWindow>>& fences) {
  std::unordered_map<std::string, std::wstring> titles;
  for (const auto& f : fences) {
    if (f) {
      titles[f->Id()] = f->Title();
    }
  }
  return titles;
}

void FillOrgFileTypeAndSize(const DesktopItem& it, std::wstring* out_type,
                            std::wstring* out_size) {
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  const bool has_attr =
      GetFileAttributesExW(it.path.c_str(), GetFileExInfoStandard, &fad) != 0;
  const bool is_dir =
      has_attr && ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
  if (it.is_link) {
    *out_type = L"快捷方式";
  } else if (is_dir) {
    *out_type = L"文件夹";
  } else {
    const size_t dot = it.name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot + 1 < it.name.size()) {
      std::wstring ext = it.name.substr(dot + 1);
      for (auto& c : ext) {
        if (c >= L'a' && c <= L'z') {
          c = static_cast<wchar_t>(c - L'a' + L'A');
        }
      }
      *out_type = ext + L" 文件";
    } else {
      *out_type = L"文件";
    }
  }
  if (!has_attr || is_dir) {
    *out_size = L"—";
    return;
  }
  ULARGE_INTEGER sz{};
  sz.HighPart = fad.nFileSizeHigh;
  sz.LowPart = fad.nFileSizeLow;
  const double bytes = static_cast<double>(sz.QuadPart);
  wchar_t buf[32];
  if (bytes < 1024) {
    swprintf_s(buf, L"%.0f B", bytes);
  } else if (bytes < 1024 * 1024) {
    swprintf_s(buf, L"%.1f KB", bytes / 1024.0);
  } else {
    swprintf_s(buf, L"%.1f MB", bytes / (1024.0 * 1024.0));
  }
  *out_size = buf;
}

void PushOrganizePage(SettingsWindow* settings, const PinMap& pins,
                      const RuleMap& rules,
                      const std::vector<std::unique_ptr<FenceWindow>>& fences,
                      int current_page) {
  if (!settings) {
    return;
  }
  const std::vector<DesktopItem> items = ScanDesktopItems();
  std::vector<FenceLayout> layouts;
  layouts.reserve(fences.size());
  for (const auto& f : fences) {
    if (f) {
      layouts.push_back(f->CurrentLayout());
    }
  }
  // Preview must use the same resolver as the real organize: fence
  // organize_kinds (current page first), then legacy extension rules.
  const auto preview = OrganizePreviewVirtualPins(
      pins, items, rules, FenceTitlesOf(fences), "system_software",
      "system_docs", &layouts, current_page);
  auto lower_name = [](std::wstring s) {
    if (!s.empty()) {
      CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
    }
    return s;
  };
  struct NameBucket {
    std::vector<const DesktopItem*> list;
    size_t cursor = 0;
  };
  std::unordered_map<std::wstring, NameBucket> by_name;
  by_name.reserve(items.size());
  int organized = 0;
  for (const auto& it : items) {
    if (FindPin(pins, it.path)) {
      ++organized;
    } else {
      const std::wstring n = it.name.empty() ? it.path : it.name;
      by_name[lower_name(n)].list.push_back(&it);
    }
  }
  for (const auto& it : items) {
    if (FindPin(pins, it.path)) {
      const std::wstring n = it.name.empty() ? it.path : it.name;
      by_name[lower_name(n)].list.push_back(&it);
    }
  }
  std::vector<SettingsWindow::OrgFileRow> files;
  files.reserve(preview.size());
  for (const auto& line : preview) {
    SettingsWindow::OrgFileRow row;
    const size_t arrow = line.find(L" → ");
    row.name = arrow == std::wstring::npos ? line : line.substr(0, arrow);
    row.type = L"文件";
    row.size = L"—";
    auto bit = by_name.find(lower_name(row.name));
    if (bit != by_name.end() && !bit->second.list.empty()) {
      const size_t idx =
          (std::min)(bit->second.cursor, bit->second.list.size() - 1);
      bit->second.cursor++;
      FillOrgFileTypeAndSize(*bit->second.list[idx], &row.type, &row.size);
    }
    files.push_back(std::move(row));
  }
  settings->SetOrganizePreview(preview, static_cast<int>(preview.size()),
                               organized, static_cast<int>(items.size()),
                               files);
}
}  // namespace

// P1-17: push the pet below any visible fence on the current page so fence fill
// cannot cover the pet's chrome (page chips + crown). Mirrors the fence-rect
// collection in App::SetPage.
static void NudgePetClearOfFences(
    PetWindow& pet, const std::vector<std::unique_ptr<FenceWindow>>& fences,
    int current_page) {
  if (!pet.Hwnd() || !IsWindowVisible(pet.Hwnd())) {
    return;
  }
  std::vector<RECT> rects;
  for (const auto& f : fences) {
    if (!f || !f->Hwnd() || !IsWindowVisible(f->Hwnd())) {
      continue;
    }
    if (!f->VisibleOnPage(current_page)) {
      continue;
    }
    RECT wr{};
    if (GetWindowRect(f->Hwnd(), &wr)) {
      rects.push_back(wr);
    }
  }
  pet.NudgeClearOfFenceBottoms(rects);
}

void App::WireFence(FenceWindow* fence) {
  if (!fence) {
    return;
  }
  // Style / sort / lock / zoom / collapse toggles all land here. They change
  // layout fields, not geometry, so a coalesced write is enough — persisting
  // synchronously made each toggle block the UI thread on a full state build
  // plus four file operations.
  fence->SetOnMoved([this](FenceWindow*) { SchedulePersistLayouts(); });
  fence->SetOnGeometryMoved([this](FenceWindow* moved) {
    if (!moved) {
      return;
    }
    // Snap against fences on the page the user is viewing (pages[] membership).
    const int page = current_page_;
    std::vector<FenceWindow*> list;
    std::vector<LayoutRect> rects;
    for (auto& f : fences_) {
      if (!f || !f->OnPage(page) || f->IsCollapsed() ||
          (!f->TabGroup().empty() && !f->TabActive())) {
        continue;
      }
      RECT r{};
      GetWindowRect(f->Hwnd(), &r);
      list.push_back(f.get());
      rects.push_back({r.left, r.top, r.right - r.left, r.bottom - r.top});
    }
    RECT mr{};
    GetWindowRect(moved->Hwnd(), &mr);
    // Prefer primary when the fence straddles monitors (Python snap_geometry).
    const RECT work = WorkAreaForRect(mr);
    const LayoutRect work_r{work.left, work.top, work.right - work.left,
                            work.bottom - work.top};
    if (moved->IsCollapsed()) {
      // Collapsed chrome height is not a layout rect; snap edges + sync page_geometries_ + tab peers + persist.
      SnapRectToWorkArea(&mr, 0);
      SetWindowPos(moved->Hwnd(), nullptr, mr.left, mr.top, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
      FencePageGeometry geo = moved->GeometryForPage(page);
      geo.x = mr.left;
      geo.y = mr.top;
      geo.w = mr.right - mr.left;
      geo.collapsed = true;
      moved->SetPageGeometry(page, geo);
      if (!moved->TabGroup().empty()) {
        for (auto& peer : fences_) {
          if (peer && peer.get() != moved &&
              peer->TabGroup() == moved->TabGroup()) {
            peer->SetPageGeometry(page, geo);
            peer->ApplyPageGeometry(geo, /*present=*/false);
          }
        }
      }
      PersistLayouts();
      return;
    }
    int moved_i = -1;
    for (size_t i = 0; i < list.size(); ++i) {
      if (list[i] == moved) {
        moved_i = static_cast<int>(i);
        break;
      }
    }
    if (moved_i < 0) {
      PersistLayouts();
      return;
    }
    const std::vector<LayoutRect> before_rects = rects;
    std::vector<LayoutRect> others;
    others.reserve(rects.size() > 1 ? rects.size() - 1 : 0);
    for (size_t i = 0; i < rects.size(); ++i) {
      if (static_cast<int>(i) != moved_i) {
        others.push_back(rects[i]);
      }
    }
    const LayoutPoint snapped =
        SnapFencePosition(rects[moved_i], others, work_r, 24);
    rects[moved_i].x = snapped.x;
    rects[moved_i].y = snapped.y;
    ResolveFenceCollisions(&rects, kFenceMinW, kFenceMinH);
    // Ensure horizontal siblings on the same row seamlessly abut (gap=0) without gap or overlap
    for (size_t i = 0; i < rects.size(); ++i) {
      for (size_t j = i + 1; j < rects.size(); ++j) {
        LayoutRect& a = rects[i];
        LayoutRect& b = rects[j];
        const bool v_overlap =
            (std::max)(a.y, b.y) < (std::min)(a.bottom(), b.bottom()) ||
            std::abs(a.y - b.y) <= 60;
        if (v_overlap) {
          LayoutRect* left_r = a.x <= b.x ? &a : &b;
          LayoutRect* right_r = a.x <= b.x ? &b : &a;
          const int gap_dist = right_r->x - left_r->right();
          // Magnetic seamless snapping when within 24px or overlapping (never force a white gap)
          if (gap_dist <= 24) {
            right_r->x = left_r->right();
            if (right_r->right() > work_r.right()) {
              if (work_r.right() - right_r->x >= kFenceMinW) {
                right_r->w = work_r.right() - right_r->x;
              } else {
                right_r->w = kFenceMinW;
                right_r->x = work_r.right() - kFenceMinW;
                left_r->w = (std::max)(kFenceMinW, right_r->x - left_r->x);
              }
            }
          }
        }
      }
    }
    for (size_t i = 0; i < rects.size(); ++i) {
      RECT rr{rects[i].x, rects[i].y, rects[i].x + rects[i].w,
              rects[i].y + rects[i].h};
      ClampRectToWorkArea(&rr);
      FenceWindow* fw = list[i];
      // A position-locked fence is a snap reference, never a rearrangement
      // target: collision push and the seam pass above both write into `rects`
      // without knowing about locks, so restore its live rect before applying.
      // Otherwise dragging fence A shoves locked fence B off its seat.
      if (fw != moved && fw->IsPositionLocked()) {
        RECT live{};
        GetWindowRect(fw->Hwnd(), &live);
        rr = live;
      }
      const int new_w = rr.right - rr.left;
      const int new_h = rr.bottom - rr.top;
      if (fw != moved &&
          rr.left == before_rects[i].x && rr.top == before_rects[i].y &&
          new_w == before_rects[i].w && new_h == before_rects[i].h) {
        continue;
      }
      FencePageGeometry geo;
      geo.x = rr.left;
      geo.y = rr.top;
      geo.w = new_w;
      geo.h = new_h;
      geo.visible = fw->VisibleOnPage(page);
      geo.collapsed = fw->IsCollapsed();
      // ApplyPageGeometry refreshes expanded_h_ so Present keeps owned size;
      // 同步写入当前页 page_geometries_[page]，防止切页返回时被旧坐标还原。
      fw->SetPageGeometry(page, geo);
      fw->ApplyPageGeometry(geo, /*present=*/true);
      fw->AttachToDesktopLayer();
      if (!fw->TabGroup().empty()) {
        for (auto& peer : fences_) {
          if (peer && peer.get() != fw && peer->TabGroup() == fw->TabGroup()) {
            peer->SetPageGeometry(page, geo);
            peer->ApplyPageGeometry(geo, /*present=*/false);
          }
        }
      }
    }
    PersistLayouts();
    // Reflow only — RebuildPublicItems rescans the desktop, re-sorts every
    // float and rebuilds all slots, which ran on every drag-end / resize-end.
    // ReflowPublicFloats updates blocked rects + layout from current state.
    ReflowPublicFloats();
    NudgePetClearOfFences(pet_, fences_, current_page_);
  });
  fence->SetOnZoomChanged([this](FenceWindow* f, int zoom) {
    (void)f;
    (void)zoom;
    SchedulePersistLayouts();
    NudgePetClearOfFences(pet_, fences_, current_page_);
  });
  fence->SetOnReorder([this](FenceWindow* f,
                             const std::vector<std::wstring>& order) {
    if (f) {
      f->SetPinOrder(order);
    }
    SchedulePersistLayouts();
  });
  fence->SetOnPathsDroppedAt(
      [this](FenceWindow* f, const std::vector<std::wstring>& paths,
             int at, DWORD proposed) -> DWORD {
        LogLine(L"[app] OnPathsDroppedAt fence=%s paths=%zu at=%d",
                f ? WidenUtf8(f->Id()).c_str() : L"(null)", paths.size(), at);
        // Virtual fence: SetPin + insert order. Portal: real import only —
        // pin_order does not apply (Fences Folder Portal).
        // Alt / Ctrl+Shift: land .lnk on Desktop then pin the shortcut at the
        // drop seat (Fences) — never pin the untouched source path.
        if (f && f->PortalPath().empty() && WantDropLinkEffect()) {
          PWSTR desk_raw = nullptr;
          std::wstring desk;
          if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr,
                                             &desk_raw)) &&
              desk_raw) {
            desk = desk_raw;
            CoTaskMemFree(desk_raw);
          }
          if (desk.empty()) {
            return DROPEFFECT_NONE;
          }
          HWND owner = settings_.Hwnd() ? settings_.Hwnd() : message_hwnd_;
          std::vector<std::wstring> landed;
          landed.reserve(paths.size());
          for (const auto& src : paths) {
            std::wstring dest;
            if (!CreateShortcutIntoDir(owner, src, desk, &dest) ||
                dest.empty()) {
              continue;
            }
            SuppressOrganizePath(dest);
            landed.push_back(dest);
          }
          if (landed.empty()) {
            return DROPEFFECT_NONE;
          }
          f->SetSortBy("manual");
          f->InsertPinOrder(landed, at);
          // paste=true skips WantDropLinkEffect inside HandleIncomingPaths
          // (shortcuts already materialized).
          HandleIncomingPaths(f, landed, /*paste=*/true, /*move=*/false);
          SchedulePersistLayouts();
          ShowToast(TrFmt("toast_shortcuts_created",
                          std::to_wstring(landed.size())));
          return DROPEFFECT_LINK;
        }
        if (f && f->PortalPath().empty()) {
          // Portal-folder sources: land on Desktop first (avoid dual-list),
          // then pin the Desktop path at the drop seat.
          HWND owner = settings_.Hwnd() ? settings_.Hwnd() : message_hwnd_;
          std::vector<std::wstring> resolved;
          const DWORD land =
              LandPortalSourcesOnDesktop(owner, fences_, paths, &resolved);
          if (resolved.empty()) {
            return DROPEFFECT_NONE;
          }
          f->SetSortBy("manual");
          f->InsertPinOrder(resolved, at);
          // paste=true: pin only (landing / link already done above).
          HandleIncomingPaths(f, resolved, /*paste=*/true, /*move=*/false);
          SchedulePersistLayouts();
          // Virtual pin is COPY to the OLE source; portal→Desktop FO already
          // ran inside LandPortalSourcesOnDesktop (never ask source to delete).
          (void)land;
          return DROPEFFECT_COPY;
        }
        const DWORD eff = OnPathsDropped(f, paths, proposed);
        SchedulePersistLayouts();
        return eff;
      });
  fence->SetOnPathsDropped(
      [this](FenceWindow* f, const std::vector<std::wstring>& paths,
             DWORD proposed) -> DWORD {
        return OnPathsDropped(f, paths, proposed);
      });
  fence->SetOnDragDone([this](FenceWindow*) { RefreshDesktopIcons(); });
  fence->SetOnPinDrop([this](FenceWindow* f, const std::wstring& src,
                             const std::vector<std::wstring>& paths,
                             bool commit, int at) {
    return OnPinDropped(f, src, paths, commit, at);
  });
  fence->SetOnPinDragEnd([this](FenceWindow*) { HidePinDragHint(); });
  fence->SetOnUnpin(
      [this](FenceWindow* f, const std::wstring& path, const POINT* drop) {
        if (f) {
          f->RemovePinOrder({path});
        }
        UnpinPath(path, drop);
      });
  fence->SetOnUnpinMany(
      [this](FenceWindow* f, const std::vector<std::wstring>& paths,
             const POINT* drop) {
        if (f) {
          f->RemovePinOrder(paths);
        }
        UnpinPaths(paths, drop);
      });
  fence->SetOnPathReplaced(
      [this](const std::wstring& from, const std::wstring& to) {
        RetargetPin(from, to);
      });
  fence->SetOnSetPage([this](FenceWindow* f, int page) {
    if (!f) {
      return;
    }
    if (PageLockedForFences(page) || PageLockedForFences(f->Page())) {
      ShowToast(Tr("toast_page_locked_move_fence"));
      return;
    }
    if (!f->TabGroup().empty()) {
      f->SetTabGroup("");
    }
    f->SetPage(page);
    SyncFenceTabGroups();
    PersistLayouts();
    ApplyPageVisibility();
    RefreshSettingsList();
  });
  // Inline title rename commits inside FenceWindow; this only persists.
  fence->SetOnRename([this](FenceWindow* f) {
    if (!f) {
      return;
    }
    SyncFenceTabGroups();
    PersistLayouts();
    RefreshSettingsList();
  });
  fence->SetOnStyleChanged([this](FenceWindow*) { PersistLayouts(); });
  fence->SetOnPortal([this](FenceWindow* f, const std::wstring&) {
    if (f) {
      f->SetPageNames(page_names_);
    }
    PersistLayouts();
    RefreshDesktopIcons();
  });
  fence->SetOnPasted([this](FenceWindow* f,
                            const std::vector<std::wstring>& paths, bool move,
                            bool as_link) {
    OnPathsPasted(f, paths, move, as_link);
  });
  fence->SetOnCreated([this](FenceWindow* f,
                             const std::vector<std::wstring>& paths) {
    OnPathsCreated(f, paths);
  });
  fence->SetOnUndo([this]() { RepinFromUndoStack(); });
  fence->SetOnRefresh([this](FenceWindow*) {
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
  });
  // Fences / Explorer: only one selection context — activating a fence clears
  // other fences and public floats.
  fence->SetOnActivated([this](FenceWindow* self) {
    for (auto& f : fences_) {
      if (f && f.get() != self) {
        // MA_NOACTIVATE: clicking this fence never steals keyboard focus
        // from a rename EDIT in another fence — commit it explicitly.
        f->FinishInlineRename(true, /*focus_loss=*/true);
        f->ClearSelection();
      }
    }
    public_host_.FinishInlineRename(true, /*focus_loss=*/true);
    public_host_.ClearSelection();
  });
  fence->SetOnDissolve([this](FenceWindow* f) { DissolveFence(f); });
  fence->SetOnMoveToFence(
      [this](FenceWindow*, const std::vector<std::wstring>& paths,
             const std::string& fence_id) {
        MoveDesktopItemsToFence(paths, fence_id);
      });
  fence->SetOnMoveToPage(
      [this](FenceWindow*, const std::vector<std::wstring>& paths, int page) {
        MoveDesktopItemsToPage(paths, page);
      });
  fence->SetOnWhitelist(
      [this](FenceWindow*, const std::vector<std::wstring>& paths, bool add) {
        SetWhitelistForPaths(paths, add);
      });
  fence->SetOnOpenSettings([this]() { OpenSettings(); });
  fence->SetOnOpenNotes(
      [this](FenceWindow*, const std::vector<std::wstring>& paths) {
        OpenPathsInNotes(paths);
      });
  fence->SetQueryFences([this]() {
    std::vector<FenceMoveTarget> out;
    for (const auto& f : fences_) {
      if (!f) {
        continue;
      }
      FenceMoveTarget t;
      t.id = f->Id();
      t.title = f->Title();
      t.pages = f->Pages().empty() ? std::vector<int>{f->Page()} : f->Pages();
      out.push_back(std::move(t));
    }
    return out;
  });
  fence->SetPageNames(page_names_);
  fence->SetOnTabPicked([this](const std::string& id) {
    ActivateFenceTab(id);
  });
  fence->SetOnJoinTabGroup(
      [this](FenceWindow* f) { JoinFenceTabGroup(f); });
  fence->SetOnLeaveTabGroup(
      [this](FenceWindow* f) { LeaveFenceTabGroup(f); });
  fence->SetPageLockedQuery([this](int page) -> bool {
    // System pages 0/1 are always locked.
    if (page == 0 || page == 1) {
      return true;
    }
    if (page < 0 || page >= static_cast<int>(page_locked_.size())) {
      return false;
    }
    return page_locked_[static_cast<size_t>(page)];
  });
}

bool App::SpawnFence(const FenceLayout& layout) {
  auto fence = std::make_unique<FenceWindow>();
  if (!fence->Create(instance_, layout)) {
    return false;
  }
  fence->SetIconZoom(layout.icon_zoom);
  WireFence(fence.get());
  fences_.push_back(std::move(fence));
  return true;
}

bool App::Init(HINSTANCE instance) {
  // 启动耗时埋点：分段记录，定位开机慢的瓶颈。
  const ULONGLONG t_boot0 = GetTickCount64();
  auto boot_lap = [&](const char* stage) {
    LogLine(L"[boot] %S: %llu ms", stage,
            static_cast<unsigned long long>(GetTickCount64() - t_boot0));
  };

  instance_ = instance;
  LoadLanguage();
  boot_lap("LoadLanguage");
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = App::TrayWndProc;
  wc.hInstance = instance;
  wc.lpszClassName = kMsgClass;
  RegisterClassExW(&wc);

  // Rotate the IPC token before the message window exists so no sender can
  // race a stale/planted token; failure leaves IPC fail-closed (Unwrap
  // rejects everything) while the app itself still runs.
  if (!ipcguard::PublishToken(L"main")) {
    LogLineA("[ipc] failed to publish main IPC token; CLI forwarding disabled");
  }
  message_hwnd_ =
      CreateWindowExW(0, kMsgClass, L"DeskTidyNative", WS_POPUP, 0, 0, 0, 0,
                      nullptr, nullptr, instance, this);
  if (!message_hwnd_) {
    return false;
  }
  SetWindowLongPtrW(message_hwnd_, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(this));
  // Manual「检查更新」is triggered from the settings window / help dialog,
  // whose WndProc never handle kMsgUpdateCheckDone. Register the message
  // window so those entry points post results here instead of into the void.
  SetUpdateResultWindow(message_hwnd_);
  // DeskTidy 与 DeskNote 共用同一份本机 DPAPI 加密会话（account_vault_session.json），
  // 一处登录/登出/401 过期，两款桌面端自动同步。
  VaultHttpSetOnSessionCleared([hwnd = message_hwnd_]() {
    if (hwnd) {
      PostMessageW(hwnd, kMsgVaultSessionCleared, 0, 0);
    }
  });
  // 401 证明会话已死（非手动登出）：wparam=1 引导重新登录，不静默断同步。
  VaultHttpSetOnSessionExpired([hwnd = message_hwnd_]() {
    if (hwnd) {
      PostMessageW(hwnd, kMsgVaultSessionCleared, 1, 0);
    }
  });
  // Cut-ghost dimming tracks Explorer Preferred DropEffect changes.
  ChangeWindowMessageFilter(WM_COPYDATA, 1);
  ChangeWindowMessageFilter(kCliActionMsg, 1);
  if (const UINT shared_msg = VaultHttpSharedSessionMessage()) {
    ChangeWindowMessageFilter(shared_msg, 1);
  }
  AddClipboardFormatListener(message_hwnd_);
  WTSRegisterSessionNotification(message_hwnd_, NOTIFY_FOR_THIS_SESSION);
  // P1-12: drive the floating drop hint from the OLE drag loop.
  SetPinDragMoveFn([this](POINT cursor, const PinDragHint& hint) {
    UpdatePinDragHint(cursor, hint);
  });
  SetPinDragEndFn([this]() {
    HidePinDragHint();
  });

  // P1-29/P1-30: migrate Python settings/hotkeys/prefs/first_run BEFORE loading
  // native values, otherwise the first launch loads stale defaults and the
  // migrated values are overwritten by the in-memory copies.
  MigratePythonLayoutOnce();
  // Portable debug builds write to <exe>\data; installed builds use
  // %LocalAppData%\DeskTidyNative. Adopt sparse leftovers (page_folders, …)
  // before the first prefs/hotkey load so switching trees does not look like
  // a factory reset.
  AdoptOrphanPortableSidecarOnce();

  hotkeys_ = LoadHotkeys();
  // Do not SaveHotkeys on every boot — rewriting the file from in-memory
  // defaults/fallbacks was a silent wipe vector for user chords.
  // Retire show/hide-fences chord (feature removed; fences always visible).
  for (auto& h : hotkeys_) {
    if (h.id == "toggle_fences" && (h.vk != 0 || h.modifiers != 0)) {
      h.modifiers = 0;
      h.vk = 0;
      SaveHotkeys(hotkeys_);
      break;
    }
  }
  RebuildLlHotkeyVkIndex();

  boot_lap("before settings.Create");
  if (!settings_.Create(instance)) {
    return false;
  }
  // Do NOT pre-warm the settings WebView here — layout/page_names_/fences_
  // are still empty, and SetOnReady is not wired yet.
  settings_.SetHandlers(
      [this]() { AddFence(); },
      [this](int index) { RemoveFenceAt(index); },
      [this]() {
        settings_.Show();
      },
      [this](int index, const std::wstring& title) {
        RenameFenceAt(index, title);
      },
      [this](int index, int page) { SetFencePageAt(index, page); },
      [this]() { OrganizeVirtual(); },
      [this](bool on) { SetDockVisible(on); },
      [this](bool on) { SetPetVisible(on); }, [this]() { EditRules(); },
      [this](bool on) { SetAutostart(on); },
      [this]() { EditWhitelistDialog(settings_.Hwnd()); },
      [this]() {
        EditPageFoldersDialog(settings_.Hwnd());
        SyncPageChrome();
        PushExtensionSettings();
      },
      [this]() { ShowAppHelp(settings_.Hwnd()); },
      [this](bool on) { SetOrganizeStartup(on); },
      [this]() { ConfigureScreenRecord(settings_.Hwnd()); },
      [this]() { PushOrganizePage(&settings_, pins_, rules_, fences_, current_page_); });
  settings_.SetOnOrganizeReassign([this]() { OrganizeReassign(); });
  settings_.SetExtraHandlers(
      [this]() { SaveLayoutSnapshot(); },
      [this]() { RestoreLayoutSnapshot(); },
      [this]() { OpenLayoutEditor(); }, [this]() { OpenNotes(); },
      [this]() { CycleTheme(); }, [this]() { EditHotkeys(); },
      [this]() { ShowHotkeys(); });
  settings_.SetCommandHandler([this](const std::wstring& id) {
    DispatchSettingsCommand(id);
  });
  settings_.SetOnHotkeyCapture(
      [this](const std::wstring& key) { CaptureHotkey(key); });
  settings_.SetOnHotkeySet(
      [this](const std::wstring& key, const std::wstring& chord) {
        ApplyHotkeyChord(key, chord);
      });
  settings_.SetOnFenceStyle(
      [this](int index, const std::wstring& style) {
        SetFenceStyleAt(index, style);
      });
  settings_.SetOnFenceStyleAll(
      [this](const std::wstring& style) { SetAllFenceStyle(style); });
  settings_.SetOnFenceOpacity(
      [this](int index, int pct) { SetFenceOpacityPctAt(index, pct); });
  settings_.SetOnFenceColors(
      [this](int index, bool enabled, const std::wstring& bg,
             const std::wstring& accent) {
        SetFenceColorsAt(index, enabled, bg, accent);
      });
  settings_.SetOnFencePage(
      [this](int index, int page) { SetFencePageAt(index, page); });
  settings_.SetOnFenceLabels([this](int index, int lines, bool show) {
    if (index < 0 || index >= static_cast<int>(fences_.size()) ||
        !fences_[static_cast<size_t>(index)]) {
      return;
    }
    fences_[static_cast<size_t>(index)]->SetLabelStyle(lines, show);
    PushExtensionSettings();
  });
  settings_.SetOnFenceScale([this](int index, int value) {
    if (index < 0 || index >= static_cast<int>(fences_.size()) ||
        !fences_[static_cast<size_t>(index)]) {
      return;
    }
    fences_[static_cast<size_t>(index)]->SetCellScale(value);
    PushExtensionSettings();
  });
  settings_.SetOnFenceSort(
      [this](int index, const std::wstring& by, bool desc) {
        if (index < 0 || index >= static_cast<int>(fences_.size()) ||
            !fences_[static_cast<size_t>(index)]) {
          return;
        }
        FenceWindow* f = fences_[static_cast<size_t>(index)].get();
        // Order matters: SetSortBy resets the direction to the new key's
        // default, so apply the explicit direction afterwards. Both persist
        // via on_moved_; the final push just refreshes the settings UI.
        f->SetSortBy(NarrowUtf8(by));
        f->SetSortDescending(desc);
        PushExtensionSettings();
      });
  settings_.SetOnFenceRadius([this](int index, int value) {
    if (index < 0 || index >= static_cast<int>(fences_.size()) ||
        !fences_[static_cast<size_t>(index)]) {
      return;
    }
    fences_[static_cast<size_t>(index)]->SetRadius(value);
    PersistLayouts();
    PushExtensionSettings();
  });
  settings_.SetOnFenceTitle([this](int index) {
    if (index < 0 || index >= static_cast<int>(fences_.size()) ||
        !fences_[static_cast<size_t>(index)]) {
      return;
    }
    FenceWindow* f = fences_[static_cast<size_t>(index)].get();
    f->SetShowTitle(!f->ShowTitle());
    PushExtensionSettings();
  });
  settings_.SetOnFenceFade([this](int index) {
    if (index < 0 || index >= static_cast<int>(fences_.size()) ||
        !fences_[static_cast<size_t>(index)]) {
      return;
    }
    FenceWindow* f = fences_[static_cast<size_t>(index)].get();
    f->SetFadeOnIdle(!f->FadeOnIdle());
    PushExtensionSettings();
  });
  settings_.SetOnExtToggle([this](const std::wstring& id, bool value) {
    if (id == L"notepad_enabled") {
      prefs_.notepad_enabled = value;
      SyncDeskNoteShortcuts(value);
    } else if (id == L"elevate_hotkey_helper") {
      prefs_.elevate_hotkey_helper = value;
      // Explicit user toggle: on = start relay (+UAC, retrying a prior
      // cancel), off = stop relay and helper immediately.
      SyncHotkeyRelay(value);
    } else if (id == L"record_enabled") {
      prefs_.record_enabled = value;
      // Feature off ⇒ never keep a page-bar chip (stale on_bar was the bug).
      if (!value) {
        prefs_.record_on_bar = false;
      }
    } else if (id == L"record_on_bar") {
      prefs_.record_on_bar = value;
      // Showing on the bar implies the feature is on.
      if (value) {
        prefs_.record_enabled = true;
      }
    } else if (id == L"calculator_enabled") {
      prefs_.calculator_enabled = value;
      if (!value) {
        prefs_.calculator_on_bar = false;
      }
    } else if (id == L"calculator_on_bar") {
      prefs_.calculator_on_bar = value;
      if (value) {
        prefs_.calculator_enabled = true;
      }
    } else if (id == L"search_desktop") {
      prefs_.search_desktop = value;
    } else if (id == L"search_documents") {
      prefs_.search_documents = value;
    } else if (id == L"search_downloads") {
      prefs_.search_downloads = value;
    } else if (id == L"search_all_drives") {
      prefs_.search_all_drives = value;
    } else if (id == L"search_include_open_folders") {
      prefs_.search_include_open_folders = value;
    } else if (id == L"search_include_hidden") {
      prefs_.search_include_hidden = value;
    } else if (id == L"pet_show_bubbles") {
      // 已由 page_display_mode 取代：这里只做一次归一，
      // 旧布尔值不再决定行为。
      ApplyPageDisplayMode();
    } else if (id == L"auto_snapshot_on_change") {
      // Feature removed — ignore leftover prefs / stale UI.
    } else if (id == L"desktop_right_click_menu") {
      prefs_.desktop_right_click_menu = value;
      SyncNativeShellVerbs(prefs_.desktop_right_click_menu);
    } else if (id == L"show_fences" || id == L"double_click_hide") {
      // Feature removed: fences always visible; desktop dbl-click hide gone.
      prefs_.show_fences = true;
      prefs_.double_click_hide = false;
      fences_hidden_ = false;
      ApplyPageVisibility();
    } else if (id == L"enable_public_desktop") {
      SetPublicVisible(value);
    } else if (id == L"show_page_indicator") {
      // 分页指示器已改为系统默认常驻（仅宠物气泡接管时隐藏），
      // 设置页不再提供开关，这里忽略外部请求。
      prefs_.show_page_indicator = true;
    } else if (id == L"balanced_game_mode") {
      prefs_.balanced_game_mode = value;
      SetBalancedGameModeEnabled(value);
    } else if (id == L"clock_widget_enabled") {
      // 时钟挂件功能已移除，忽略任何开启请求（prefs 字段仅存量兼容）。
      prefs_.clock_widget_enabled = false;
    } else if (id == L"totp_widget_enabled") {
      // 本地功能不被登录拦截：未登录与已登录（含重启后尚未解锁态）
      // 都直接启用；已登录待解锁时点验证器入口再按需解锁。
      if (value) {
        prefs_.totp_widget_enabled = true;
        LogLineA("[totp] enabled=1 reason=settings_toggle");
        // 主密钥可空也要 Reload：已登录待解锁刷新面板头部状态，
        // 未登录则只显示本机条目数，不残留旧账号状态。
        if (totp_widget_.Hwnd()) {
          std::vector<BYTE> key = VaultHttpGetMasterKey();
          totp_widget_.Reload(key);
          if (!key.empty()) SecureZeroMemory(key.data(), key.size());
        }
      } else if (totp_export_in_progress_) {
        ShowToast(Tr("toast_totp_exporting_close"));
        PushExtensionSettings();
      } else if (totp_widget_.Importing()) {
        ShowToast(Tr("toast_totp_importing_close"));
        PushExtensionSettings();
      } else {
        prefs_.totp_widget_enabled = false;
        LogLineA("[totp] enabled=0 reason=settings_toggle");
        totp_widget_.Hide();
        prefs_.totp_panel_open = false;
      }
    } else if (id == L"ssh_terminal_enabled") {
      if (value) {
        prefs_.ssh_terminal_enabled = true;
        LogLineA("[ssh] enabled=1 reason=settings_toggle");
      } else if (IsDeskTermRunning()) {
        // 有终端进程在跑：先异步确认（活跃会话断开提示），确认前
        // 开关保持开启；取消则什么都不变。确认框不能在
        // WebMessageReceived 回调里直接弹，走 PostMessage。
        if (message_hwnd_) {
          PostMessageW(message_hwnd_, kMsgSshDisableFlow, 0, 0);
        }
        PushExtensionSettings();  // 把开关推回开启态等确认结果
        return;
      } else {
        prefs_.ssh_terminal_enabled = false;
        LogLineA("[ssh] enabled=0 reason=settings_toggle");
      }
    } else if (id == L"dynamic_island_enabled") {
      // 灵动岛与宠物气泡二选一互斥，由 page_display_mode 统一决定显隐。
      prefs_.dynamic_island_enabled = true;
      dynamic_island_.SetVisible(IslandShouldShow());
    } else {
      return;
    }
    SavePrefsChecked();
    // Push prefs into settings ext_ first, then refresh the edge bar.
    // (Old order pushed stale ext_ via SetPageNames and could re-check toggles.)
    PushExtensionSettings();
    SyncPageChrome();
  });
  settings_.SetOnExtField([this](const std::wstring& id, const std::wstring& value) {
    if (id == L"notepad_folder") {
      prefs_.notepad_folder = value;
      SavePrefsChecked();
    } else if (id == L"record_dir") {
      prefs_.record_output_dir = value;
      SavePrefsChecked();
    } else if (id == L"record_mic") {
      prefs_.record_mic = value;
      SavePrefsChecked();
    } else if (id == L"screenshot_max_pins") {
      prefs_.screenshot_max_pins = _wtoi(value.c_str());
      if (prefs_.screenshot_max_pins < 1) {
        prefs_.screenshot_max_pins = 1;
      }
      if (prefs_.screenshot_max_pins > 5) {
        prefs_.screenshot_max_pins = 5;
      }
      SavePrefsChecked();
    } else if (id == L"record_quality") {
      prefs_.record_quality = _wtoi(value.c_str());
      if (prefs_.record_quality < 0 || prefs_.record_quality > 2) {
        prefs_.record_quality = 1;
      }
      SavePrefsChecked();
    } else if (id == L"search_max_results") {
      prefs_.search_max_results = _wtoi(value.c_str());
      if (prefs_.search_max_results < 10) {
        prefs_.search_max_results = 10;
      }
      if (prefs_.search_max_results > 500) {
        prefs_.search_max_results = 500;
      }
      SavePrefsChecked();
    } else if (id == L"search_max_depth") {
      prefs_.search_max_depth = _wtoi(value.c_str());
      if (prefs_.search_max_depth < 1) {
        prefs_.search_max_depth = 1;
      }
      if (prefs_.search_max_depth > 32) {
        prefs_.search_max_depth = 32;
      }
      SavePrefsChecked();
    } else if (id == L"search_threads") {
      prefs_.search_threads = _wtoi(value.c_str());
      if (prefs_.search_threads < 1) {
        prefs_.search_threads = 1;
      }
      if (prefs_.search_threads > 64) {
        prefs_.search_threads = 64;
      }
      SavePrefsChecked();
    } else if (id == L"pet_size_scale") {
      pet_.SetSizeScale(static_cast<float>(_wtof(value.c_str())));
    } else if (id == L"pet_character") {
      pet_.ApplyCharacter(value);
    } else if (id == L"dock_edge") {
      prefs_.dock_edge = _wtoi(value.c_str());
      if (prefs_.dock_edge < 0 || prefs_.dock_edge > 2) {
        prefs_.dock_edge = 0;
      }
      SavePrefsChecked();
      ApplyDockPrefs();
    } else if (id == L"dock_opacity") {
      prefs_.dock_opacity = _wtoi(value.c_str());
      if (prefs_.dock_opacity < 50) {
        prefs_.dock_opacity = 50;
      }
      if (prefs_.dock_opacity > 100) {
        prefs_.dock_opacity = 100;
      }
      SavePrefsChecked();
      ApplyDockPrefs();
    } else if (id == L"theme_id") {
      // 分区样式只影响分区/页签/Dock/灵动岛，绝不能写 ui_theme——
      // 那会把「分区主题」和「界面主题」绑死。365b17c 曾把 theme_id
      // 接到 ApplyUiThemeId 上，换分区样式时界面深浅也跟着跳。
      SetAllFenceStyle(value);
      return;
    } else if (id == L"ui_theme") {
      ApplyUiThemeId(NarrowUtf8(value));
      return;
    } else if (id == L"lang") {
      // Explicit language choice from the settings dropdown. SetLanguage is
      // idempotent, so no toggle-vs-set ambiguity (ToggleLanguage would flip
      // back if the UI ever re-sent the current value).
      const std::string lang = (value == L"en") ? "en" : "zh";
      SetLanguage(lang.c_str());
      ShowToast(Tr("toast_language_set"));
      PushHotkeyState();
      PushExtensionSettings();
      return;
    } else if (id == L"page_display_mode") {
      // 分页切换器由谁显示：pet=宠物气泡，edge=右侧页签栏。
      const std::string mode = NarrowUtf8(value);
      prefs_.page_display_mode = (mode == "edge") ? "edge" : "pet";
      SavePrefsChecked();
      ApplyPageDisplayMode();
    } else if (id == L"page_bar_style") {
      SetPageBarStyle(value);
      return;
    } else if (id == L"exclude_patterns") {
      prefs_.exclude_patterns = SplitDockCsv(value);
      if (prefs_.exclude_patterns.empty()) {
        prefs_.exclude_patterns = {L"desktop.ini", L"DeskTidy"};
      }
      SavePrefsChecked();
      InvalidateDesktopScanCache();
      RefreshDesktopIcons();
    } else if (id == L"dock_items") {
      prefs_.dock_items = SplitDockCsv(value);
      if (prefs_.dock_items.size() > 8) {
        prefs_.dock_items.resize(8);
      }
      SavePrefsChecked();
      RebuildDockItems();
    } else if (id == L"glass_radius_override" ||
               id == L"glass_opacity_pct" ||
               id == L"glass_specular_pct") {
      const int v = _wtoi(value.c_str());
      if (id == L"glass_radius_override") {
        prefs_.glass_radius_override = (std::max)(0, (std::min)(28, v));
      } else if (id == L"glass_opacity_pct") {
        prefs_.glass_opacity_pct = (std::max)(0, (std::min)(100, v));
      } else {
        prefs_.glass_specular_pct = (std::max)(0, (std::min)(150, v));
      }
      // 玻璃微调已整合进预设：字段仅为存量兼容而解析保存，不再应用到分区
      // （设置页的三个滑杆已下线，正常不会再收到这三个字段）。
      SavePrefsChecked();
      return;
    } else {
      return;
    }
    PushExtensionSettings();
  });

  boot_lap("before sub windows");
  search_.Create(instance);
  dock_.Create(instance);
  totp_widget_.Create(instance);
  totp_widget_.SetOnMoved([this](int x, int y) {
    prefs_.totp_widget_x = x;
    prefs_.totp_widget_y = y;
    SavePrefsChecked();
  });
  // 刻意不注册 SetOnHideRequested：面板自己已隐藏，无需额外处理。
  // 早期这里会把 prefs_.totp_widget_enabled 置 false，结果右键「隐藏」
  // 等于关掉整个功能，宠物 Dock 上的「验证器」入口随之消失。
  // 功能开关只归设置页的勾选管。
  totp_widget_.SetOnReloadRequested([this]() {
    std::vector<BYTE> key = EnsureTotpMasterKey();
    totp_widget_.Reload(key);
    if (!key.empty()) SecureZeroMemory(key.data(), key.size());
  });
  totp_widget_.SetOnAddRequested([this]() { OpenTotpAddDialog(); });
  totp_widget_.SetOnExportRequested(
      [this]() { ExportTotpQr(totp_widget_.Hwnd()); });
  dynamic_island_.Create(instance);
  dynamic_island_.SetOnSelectPage([this](int page) { SetPage(page); });
  dynamic_island_.SetOnTool([this](const std::wstring& tool_id) {
    if (tool_id == L"search") {
      OpenSearch();
    } else if (tool_id == L"organize") {
      OrganizeVirtual(false, false);
    } else if (tool_id == L"note") {
      OpenNotes();  // 禁用拦截+toast 在 OpenNotes 统一口径（F2-8）
    } else if (tool_id == L"calculator") {
      if (!prefs_.calculator_enabled) {
        ShowToast(Tr("toast_calculator_disabled"));
        return;
      }
      OpenCalculator();
    } else if (tool_id == L"record") {
      if (IsScreenRecording()) {
        StopScreenRecord();
      } else {
        StartScreenRecord(message_hwnd_);
      }
    } else if (tool_id == L"totp") {
      ToggleTotpWidget();
    } else if (tool_id == L"ssh") {
      OpenSshTerminal();
    }
  });
  dynamic_island_.SetOnAnchorChanged([this](int y) {
    prefs_.page_bar_anchor_y = y;
    SavePrefsChecked();
  });
  dynamic_island_.SetOnHideRequested([this]() {
    prefs_.dynamic_island_enabled = false;
    SavePrefsChecked();
    SyncPageChrome();
    PushExtensionSettings();
  });
  pet_.Create(instance);
  pet_.SetOnTrash([this](const std::vector<std::wstring>& paths) -> bool {
    std::vector<std::pair<std::wstring, std::wstring>> ns_entries;
    for (const auto& p : paths) {
      const std::wstring clsid = GetLnkNamespaceClsid(p);
      if (!clsid.empty()) {
        ns_entries.emplace_back(p, clsid);
      }
    }
    const bool ok = SendPathsToRecycleBin(paths, pet_.Hwnd() ? pet_.Hwnd() : message_hwnd_);
    for (const auto& entry : ns_entries) {
      if (ok || GetFileAttributesW(entry.first.c_str()) == INVALID_FILE_ATTRIBUTES) {
        ReturnNamespaceIconToDesktop(entry.second);
      }
    }
    bool float_dirty = false;
    bool pins_dirty = false;
    bool layout_dirty = false;
    for (const auto& p : paths) {
      if (!ok && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      const size_t before_f = float_placements_.size();
      EraseFloatPlacement(&float_placements_, p);
      if (float_placements_.size() != before_f) {
        float_dirty = true;
      }
      if (const std::string* cur = FindPin(pins_, p)) {
        for (auto& f : fences_) {
          if (f && f->Id() == *cur) {
            f->RemovePinOrder({p});
            layout_dirty = true;
            break;
          }
        }
        ClearPin(&pins_, p);
        pins_dirty = true;
      }
    }
    if (float_dirty) {
      SaveFloatPlacements(float_placements_);
    }
    if (layout_dirty) {
      PersistLayouts();
    }
    if (pins_dirty) {
      BumpPinsEpoch();
      SavePins(pins_);
    }
    if (ok || float_dirty || pins_dirty || layout_dirty) {
      RefreshDesktopIcons();
    }
    if (!ok) {
      ShowToast(Tr("toast_recycle_failed"));
    }
    return ok;
  });
  pet_.SetOnPage([this](int page) { SetPage(page); });
  pet_.SetOnCreateFence([this](int page) { CreateFenceOnPage(page); });
  auto activate_float_tool = [this](const std::wstring& id) {
    if (id == L"record") {
      if (!prefs_.record_enabled && !IsScreenRecording()) {
        ShowToast(Tr("toast_record_disabled"));
        return;
      }
      StartScreenRecord(settings_.Hwnd());
    } else if (id == L"calculator") {
      if (!prefs_.calculator_enabled) {
        ShowToast(Tr("toast_calculator_disabled"));
        return;
      }
      OpenCalculator();
    } else if (id == L"note") {
      if (!prefs_.notepad_enabled) {
        ShowToast(Tr("toast_desknote_disabled"));
        return;
      }
      OpenNotes();
    } else if (id == L"totp") {
      // 左侧标签点一下 → 打开（或收起）验证器浮窗
      ToggleTotpWidget();
    } else if (id == L"ssh") {
      OpenSshTerminal();
    }
  };
  pet_.SetOnTool(activate_float_tool);
  auto open_folder = [this](const std::wstring& path) {
    if (path.empty()) {
      return;
    }
    CreateDirectoryW(path.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr,
                  SW_SHOWNORMAL);
  };
  pet_.SetOnFolder(open_folder);
  pet_.SetOnClose([this]() { SetPetVisible(false); });
  dynamic_island_.SetOnFolder(open_folder);
  boot_lap("before public_host");
  public_host_.Create(instance);
  dock_.SetOnPathReplaced(
      [this](const std::wstring& from, const std::wstring& to) {
        RetargetPin(from, to);
      });
  dock_.SetOnRemoved([this](const std::wstring& path) {
    UnpinPath(path, nullptr);  // menu remove → auto-pack float
  });
  public_host_.SetOnPathReplaced(
      [this](const std::wstring& from, const std::wstring& to) {
        RetargetPin(from, to);
      });
  auto remove_public_batch = [this](const std::vector<std::wstring>& paths) {
    if (paths.empty()) {
      return;
    }
    bool float_dirty = false;
    bool pins_dirty = false;
    bool layout_dirty = false;
    for (const auto& path : paths) {
      const size_t before_f = float_placements_.size();
      EraseFloatPlacement(&float_placements_, path);
      if (float_placements_.size() != before_f) {
        float_dirty = true;
      }
      if (const std::string* cur = FindPin(pins_, path)) {
        for (auto& f : fences_) {
          if (f && f->Id() == *cur) {
            f->RemovePinOrder({path});
            layout_dirty = true;
            break;
          }
        }
        ClearPin(&pins_, path);
        pins_dirty = true;
      }
    }
    if (float_dirty) {
      SaveFloatPlacements(float_placements_);
    }
    if (layout_dirty) {
      PersistLayouts();
    }
    if (pins_dirty) {
      BumpPinsEpoch();
      SavePins(pins_);
    }
    RebuildPublicItems();
  };
  public_host_.SetOnRemovedBatch(remove_public_batch);
  public_host_.SetOnRemoved([remove_public_batch](const std::wstring& path) {
    remove_public_batch({path});
  });
  // Same path as fence refresh: drop scan TTL cache then rebuild fences + floats.
  // RebuildPublicItems alone kept a warm ScanDesktopItems cache and skipped
  // portal fences — paste/new via shell menu looked like a no-op until 刷新.
  public_host_.SetOnActivated([this]() {
    for (auto& f : fences_) {
      if (f) {
        f->FinishInlineRename(true, /*focus_loss=*/true);
      }
      if (f && f->VisibleOnPage(current_page_)) {
        f->ClearSelection();
      }
    }
  });
  public_host_.SetOnOpenSettings([this]() { OpenSettings(); });
  public_host_.SetOnNewFence([this](POINT pt) {
    RECT rc{pt.x, pt.y, pt.x + 280, pt.y + 360};
    AddFenceAtRect(rc);
  });
  public_host_.SetOnOrganize([this]() { OrganizeVirtual(true); });
  public_host_.SetOnNotes([this]() { OpenNotes(); });
  public_host_.SetOnRefresh([this]() {
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
  });
  public_host_.SetOnPaste([this](bool as_link) { OnDesktopPaste(as_link); });
  public_host_.SetOnUndo([this]() { RepinFromUndoStack(); });
  public_host_.SetOnPathsDropped(
      [this](const std::vector<std::wstring>& paths) -> DWORD {
        return OnDesktopDropPaths(paths);
      });
  public_host_.SetOnPlacementsChanged([this](const FloatPlacementMap& m) {
    float_placements_ = m;
    SaveFloatPlacements(float_placements_);
  });
  public_host_.SetOnIconZoomChanged([this](int zoom) {
    prefs_.public_icon_zoom = zoom;
    SavePrefsChecked();
  });
  public_host_.SetOnMoveToFence(
      [this](const std::vector<std::wstring>& paths, const std::string& fence_id) {
        MoveDesktopItemsToFence(paths, fence_id);
      });
  public_host_.SetQueryFences([this]() {
    std::vector<MoveFenceMenuTarget> out;
    for (const auto& f : fences_) {
      if (!f) {
        continue;
      }
      MoveFenceMenuTarget t;
      t.id = f->Id();
      t.title = f->Title();
      t.pages = f->Pages().empty() ? std::vector<int>{f->Page()} : f->Pages();
      out.push_back(std::move(t));
    }
    return out;
  });
  search_.SetOnPathReplaced(
      [this](const std::wstring& from, const std::wstring& to) {
        RetargetPin(from, to);
      });
  search_.SetOnRemoved([this](const std::wstring& path) {
    UnpinPath(path, nullptr);
  });
  search_.SetOnAllDrivesChanged([this](bool on) {
    prefs_.search_all_drives = on;
    SavePrefsChecked();
    PushExtensionSettings();
  });

  prefs_ = LoadAppPrefs();
  // Heal stale pairs: chip without enable (e.g. record_on_bar=true while
  // record_enabled=false) left ghost buttons on the page bar.
  if (!prefs_.record_enabled) {
    prefs_.record_on_bar = false;
  }
  if (!prefs_.calculator_enabled) {
    prefs_.calculator_on_bar = false;
  }
  prefs_.ui_theme = NormalizeUiTheme(prefs_.ui_theme);
  prefs_.session_active = true;
  // Product: fences always on; desktop dbl-click hide removed.
  prefs_.show_fences = true;
  prefs_.double_click_hide = false;
  fences_hidden_ = false;
  SavePrefsChecked();
  SetBalancedGameModeEnabled(prefs_.balanced_game_mode);
  // 玻璃微调三字段（glass_*）已整合进预设：prefs 照常解析，加载后忽略。
  SetCurrentUiTheme(prefs_.ui_theme);
  const bool light_ui = (prefs_.ui_theme == "mica");
  totp_widget_.SetLightTheme(light_ui);
  totp_widget_.SetPosition(prefs_.totp_widget_x, prefs_.totp_widget_y);
  dynamic_island_.SetFenceStyle(FenceStyleById(prefs_.theme_id));
  dynamic_island_.SetAnchorY(prefs_.page_bar_anchor_y);
  public_host_.SetIconZoom(prefs_.public_icon_zoom);
  ApplyDockPrefs();
  display_fp_ = DisplayFingerprint();
  display_work_ = PrimaryWorkArea();
  app_dpi_ = SystemDpi();
  // public_visible_ is set inside RefreshDesktopIcons (public toggle | loose).

  // (Migration already ran above, before LoadHotkeys/LoadAppPrefs.)

  boot_lap("before LoadAppState");
  const AppState state = LoadAppState();
  boot_lap("LoadAppState");
  current_page_ = state.current_page;
  page_names_ = state.page_names;
  page_locked_ = state.page_locked;
  NormalizePageNames(&page_names_);
  dock_visible_ = prefs_.dock_visible;
  pet_visible_ = state.pet_visible;
  pins_ = LoadPins();
  float_placements_ = LoadFloatPlacements();
  if (HealPinsFromBakOnce(&pins_) > 0) {
    SavePins(pins_);
  }
  // Remap pins that still point at pre-migration fence ids.
  // 文档类文件曾被钉到 system_common / system_software_side，迁回文档分区。
  bool pins_migrated = false;
  for (auto& kv : pins_) {
    if (kv.second == "system_software") {
      kv.second = "system_software_side";
      pins_migrated = true;
    } else if (kv.second == "system_page2") {
      kv.second = "system_docs";
      pins_migrated = true;
    }
  }
  // Do not HealMisplacedSystemPins here — already-pinned fence icons must stay
  // where the user put them (Fences-class organize / boot).
  if (pins_migrated) {
    SavePins(pins_);
  }
  rules_ = LoadRules();
  // Load only — rewriting rules.json every boot is unnecessary churn.

  for (const auto& layout : state.fences) {
    if (!SpawnFence(layout)) {
      return false;
    }
  }
  // Drop pins aimed at fence ids that no longer exist (deleted partitions /
  // stale category maps) so icons reappear as floats instead of vanishing.
  {
    std::unordered_set<std::string> live;
    for (const auto& f : fences_) {
      if (f && !f->Id().empty()) {
        live.insert(f->Id());
      }
    }
    std::vector<std::wstring> dead;
    for (const auto& kv : pins_) {
      if (kv.second.empty() || live.find(kv.second) != live.end()) {
        continue;
      }
      dead.push_back(kv.first);
    }
    if (!dead.empty()) {
      for (const auto& p : dead) {
        ClearPin(&pins_, p);
      }
      SavePins(pins_);
      LogLine(L"[pin] boot dropped %d stale fence_id pin(s)",
              static_cast<int>(dead.size()));
    }
  }
  // Reconcile pin_order with pins.json: collapse corrupt "\\\\" paths, drop
  // empty/stale seats (Fences packs top-left), and append missing membership.
  for (auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    const std::string& fid = fence->Id();
    std::vector<std::wstring> order = fence->PinOrder();
    for (auto& p : order) {
      p = NormalizeStoredPath(p);
    }
    std::unordered_set<std::wstring> seen;
    std::vector<std::wstring> cleaned;
    cleaned.reserve(order.size() + 8);
    auto norm_key = [](std::wstring s) {
      for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') {
          c = static_cast<wchar_t>(c - L'A' + L'a');
        }
      }
      return s;
    };
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i].empty()) {
        continue;  // strip legacy "" sentinels
      }
      const auto* pin = FindPin(pins_, order[i]);
      if (!pin || *pin != fid) {
        continue;
      }
      const std::wstring key = norm_key(order[i]);
      if (!seen.insert(key).second) {
        continue;
      }
      cleaned.push_back(order[i]);
    }
    for (const auto& kv : pins_) {
      if (kv.second != fid) {
        continue;
      }
      const std::wstring path = NormalizeStoredPath(kv.first);
      if (!seen.insert(norm_key(path)).second) {
        continue;
      }
      cleaned.push_back(path);
    }
    if (cleaned != fence->PinOrder()) {
      fence->SetPinOrder(std::move(cleaned));
    }
  }
  // Reconciled pin_order only needs eventual persistence (recomputed on
  // the next boot if we die first; Shutdown persists regardless) — keep
  // the layout.json write off the first-frame path.
  SchedulePersistLayouts();
  // Match Python: host This PC / Recycle Bin as fence pins before first paint.
  if (EnsureHostedSystemNamespaceIcons(&pins_) > 0) {
    SavePins(pins_);
  }
  // Organized mode is the product default: Explorer icons hidden, fences shown.
  // This must be set BEFORE ApplyPageVisibility(), which skips every fence when
  // icons_visible_intent_ is true (its member initialiser). Booting with that
  // default left the fences unmapped until the first band restore, which is
  // exactly why the very first Win+D looked like "fences don't show".
  // Set it before the first RefreshDesktopIcons too: the refresh then
  // builds fences + dock + public floats in one enumeration, instead of
  // clearing the floats (intent still true) and paying a second
  // RebuildDockItems/RebuildPublicItems pass after flipping the flag.
  icons_visible_intent_ = false;
  RefreshDesktopIcons();
  RefreshSettingsList();
  // Autostart state is a Task Scheduler COM query — deferred with the
  // migration below (RunDeferredBootTasks refreshes the toggle, as does
  // settings OnReady). The placeholder only lives until first frame +
  // ~30ms, before the settings WebView can be interacted with.
  settings_.SetToggles(dock_visible_, pet_visible_, false);
  settings_.SetOrganizePrefs(prefs_.auto_organize_on_startup);
  // 启动时将持久化分页显示模式（宠物气泡 vs 右侧灵动岛）同步到宠物，
  // 防止 pet.json 旧的 show_page_bubbles=true 导致灵动岛与宠物 Dock 同时出现。
  pet_.SetShowPageBubbles(prefs_.page_display_mode == "pet");
  SyncPageChrome();
  SyncFenceTabGroups();
  ApplyPageVisibility();
  InstallFenceKeyHook();
  dock_.SetVisible(dock_visible_);
  // 验证器卡片启动时不自动弹出：上次退出时开着也不恢复，
  // 用户点入口（气泡簇/灵动岛/托盘）时才弹出显示验证码。
  // 功能开关 totp_widget_enabled 不受影响，存量已开启的保持开启。
  if (prefs_.totp_panel_open) {
    prefs_.totp_panel_open = false;
    SavePrefsChecked();
  }
  // 灵动岛为系统默认组件：始终显示，仅当宠物挂件接管分页时让位。
  dynamic_island_.SetVisible(IslandShouldShow());
  pet_.SetVisible(pet_visible_);
  // Dock + public floats were already built by the RefreshDesktopIcons
  // above (intent flipped before it). The old trailing
  // RebuildDockItems/RebuildPublicItems re-enumerated the desktop and
  // rebuilt both surfaces a second time on every boot. What the early
  // refresh could not see is the now-visible pet/island/dock rects for
  // float placement — a blocked-rect reflow (no scan, no SetItems)
  // covers exactly that.
  public_host_.SetVisible(public_visible_ && public_host_.HasItems());
  ReflowPublicFloats();
  desktop_watch_.Reset();
  StartDesktopShellNotify();
  // 文件关联、右键菜单注册表与 DeskNote 快捷方式均为幂等外围集成，移至后台线程执行，
  // 不阻塞主线程首帧分区与灵动岛绘制。
  {
    const bool shell_menu = prefs_.desktop_right_click_menu;
    const bool note_shortcuts = prefs_.notepad_enabled;
    std::thread([shell_menu, note_shortcuts]() {
      const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
      RegisterNoteFileAssociations();
      SyncNativeShellVerbs(shell_menu);
      SyncDeskNoteShortcuts(note_shortcuts);
      if (hr == S_OK || hr == S_FALSE) {
        CoUninitialize();
      }
    }).detach();
  }

  // Win+D settle is driven by the keyboard hook. A tight restore timer
  // re-layered the fences and flashed the desktop.
  restore_tick_ms_ = 4000;
  restore_timer_ = SetTimer(message_hwnd_, kTimerRestore, restore_tick_ms_, nullptr);
  pet_tick_ms_ = 200;
  pet_timer_ = SetTimer(message_hwnd_, kTimerPet, pet_tick_ms_, nullptr);
  watch_tick_ms_ = 2000;
  watch_timer_ = SetTimer(message_hwnd_, kTimerWatch, watch_tick_ms_, nullptr);
  // P2-1: low-frequency background trim (Python ~60s while tray/background).
  SetTimer(message_hwnd_, kTimerMemTrim, 60000, nullptr);
  // Defer WebView2 warm so boot paints fences before browser processes spin up
  // (search stays lazy; settings warms a few seconds later).
  SetTimer(message_hwnd_, kTimerWebViewWarm, 3000, nullptr);
  // Hybrid-GPU (Optimus / AMD switchable) recovery: re-upload visible overlays
  // a few times after boot to cover slow DWM composition across common machines.
  overlay_refresh_left_ = 4;
  SetTimer(message_hwnd_, kTimerOverlayRefresh, 1200, nullptr);

  // 记录启动时账号，供跨进程广播判断被动登出/换号（迁移已完成）。
  RememberCurrentAccountLogin();
  CreateTrayIcon();
  ReregisterHotkeys();
  // Organized mode: Explorer icons off so fence pins are not duplicated.
  ReconcileNamespaceIconsOnStartup(true);
  SetDesktopIconsVisible(false);
  icons_visible_intent_ = false;
  SetDesktopOrganizedBlankMenu(true);
  // Loose floats mirror the intent, not Explorer's (lagging) live state.
  if (message_hwnd_) {
    SetTimer(message_hwnd_, kTimerIconsRefresh, 600, nullptr);
  }
  StartNamespaceIconRebuildGuard();
  // Recover a recording interrupted by a crash: merge leftover segments
  // in the background; completion is reported by toast from the worker
  // (AdoptOrphanScreenRecord always returns false — async contract).
  RecoverInterruptedRecording();
  StartForegroundHook();
  // Compat-profile logging (window enumeration) is deferred past the
  // first frame — see RunDeferredBootTasks.
  StartDesktopDblClickMonitor(message_hwnd_, kMsgDesktopDblClick,
                              kMsgDesktopBlankDown, kMsgDesktopPaste,
                              kMsgDesktopBlankRClick, kMsgDesktopRubberMove,
                              kMsgDesktopRubberUp);
  settings_.SetOnHideToTray([this]() {
    // P2-1: tray balloon (Shell_NotifyIcon NIF_INFO), not the custom toast.
    ShowTrayBalloon(L"DeskTidy", Tr("tray_minimized"));
    TrimMemory();
  });
  settings_.SetOnReady([this]() {
    // Push settings data only — do NOT SyncPageChrome here (that re-seats
    // fences/page bar and flashes the desktop every time settings.html loads).
    RefreshSettingsList();
    settings_.SetToggles(dock_visible_, pet_visible_, IsNativeAutostartEnabled());
    settings_.SetOrganizePrefs(prefs_.auto_organize_on_startup);
    settings_.SetPageNames(page_names_, false);
    settings_.SetCurrentPage(current_page_, false);
    PushExtensionSettings();
    PushHotkeyState();
  });
  settings_.SetOnShown([this]() {
    // Flush anything that changed while the window was hidden (WebView still
    // alive but pushes were deferred by the IsWebReady guard).
    if (settings_ext_dirty_) {
      PushExtensionSettings();
    }
    if (settings_hotkey_dirty_) {
      PushHotkeyState();
    }
  });
  // Settings WebView warm is deferred (kTimerWebViewWarm) so boot paints fences
  // first; the first ready push still carries live pages / fence_cards.
  PushHotkeyState();
  ScheduleDesktopBandRestore();
  // Non-critical boot tail (autostart migration/default + COM query,
  // first-run guide, startup organize, orphan-record reclaim, compat
  // log, degraded-store toast) runs just after the first frame instead
  // of blocking Init. Relative order inside RunDeferredBootTasks is
  // unchanged; quitting within the ~30ms window simply retries the
  // one-shot markers next boot (none are consumed before they run).
  if (message_hwnd_) {
    SetTimer(message_hwnd_, kTimerBootDeferred, 30, nullptr);
  }
  boot_lap("Init done (deferred tail armed)");
  return true;
}

void App::RunDeferredBootTasks() {
  if (boot_deferred_done_) {
    return;
  }
  boot_deferred_done_ = true;
  const ULONGLONG t0 = GetTickCount64();
  // One-binary Win10/Win11 profile (Fences-class runtime branch, not split builds).
  LogDesktopShellCompatProfile();
  MigratePythonAutostartOnce();
  // Product default: start with Windows. One-shot (marker) so the default
  // is applied at most once and never re-forced after the user turns it
  // off in settings. But a fresh installed profile already carries the
  // installer's explicit choice: the Inno "startup" task is checked by
  // default and creates the Startup shortcut (migrated to a logon task
  // above); if the user unchecked it there is deliberately no autostart
  // entry, and force-enabling here would silently override that choice
  // on first launch. So only apply the default when no installer choice
  // exists: an existing profile predating this default (one-shot
  // migration), or a portable first run. Dev builds never touch it.
  bool autostart_enabled = false;
  bool autostart_known = false;
  {
    const std::wstring marker =
        JoinPath(NativeDataDir(), L"autostart_default_on.done");
    if (FileMissingOrTiny(marker, 1)) {
      const bool existing_profile =
          prefs_.first_run_guide_done || prefs_.first_run_organize_done ||
          !prefs_.last_seen_version.empty() ||
          GetFileAttributesW(
              JoinPath(NativeDataDir(), L"firstrun.done").c_str()) !=
              INVALID_FILE_ATTRIBUTES;
      const bool apply_default =
          !IsDevRuntime() && (existing_profile || IsPortableMode());
      // One Task Scheduler query for the whole block (the boot path used
      // to pay it up to three times: initial SetToggles, here, and the
      // trailing SetToggles).
      autostart_enabled = IsNativeAutostartEnabled();
      autostart_known = true;
      if (apply_default && !autostart_enabled) {
        autostart_enabled = SetNativeAutostart(true);
      } else if (!apply_default) {
        LogLine(L"[autostart] first launch: keeping installer-set state "
                L"(enabled=%d)",
                autostart_enabled ? 1 : 0);
      }
      HANDLE h = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h != INVALID_HANDLE_VALUE) {
        const char ok[] = "1\n";
        DWORD w = 0;
        WriteFile(h, ok, 2, &w, nullptr);
        CloseHandle(h);
      }
    }
  }
  if (!autostart_known) {
    autostart_enabled = IsNativeAutostartEnabled();
  }
  // Correct the boot-time placeholder toggle with the real state.
  settings_.SetToggles(dock_visible_, pet_visible_, autostart_enabled);
  MaybeShowFirstRun(settings_.Hwnd());
  // 同步引导写入的标记字段到内存 prefs_，避免后续 SaveAppPrefs 写回旧值导致重复弹窗。
  {
    const AppPrefs after_guide = LoadAppPrefs();
    prefs_.first_run_guide_done = after_guide.first_run_guide_done;
    prefs_.last_seen_version = after_guide.last_seen_version;
  }
  // 监视桌面变化已恒开启、无开关（存量 auto_organize_watch 忽略）；此处
  // 只保留旧默认值迁移的标记文件，不再改写偏好。
  {
    const std::wstring marker =
        JoinPath(NativeDataDir(), L"organize_watch_fences_default.done");
    if (FileMissingOrTiny(marker, 1)) {
      HANDLE h = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h != INVALID_HANDLE_VALUE) {
        const char ok[] = "1\n";
        DWORD w = 0;
        WriteFile(h, ok, 2, &w, nullptr);
        CloseHandle(h);
      }
    }
  }
  // U6: one-time first-run organize (independent of auto_organize_on_startup).
  // 监视桌面变化恒开启；startup auto-organize 只看 auto_organize_on_startup。
  const bool first_organize = !prefs_.first_run_organize_done;
  if (first_organize) {
    OrganizeVirtual(true);
    prefs_.first_run_organize_done = true;
    SavePrefsChecked();
  } else if (prefs_.auto_organize_on_startup) {
    OrganizeVirtual(true);
  }
  // P1-25: reclaim orphan ffmpeg left by a previous crash.
  AdoptOrphanScreenRecord();
  // Deferred quiet update check — always on (no settings toggle).
  if (message_hwnd_) {
    update_timer_ = SetTimer(message_hwnd_, kTimerUpdate, 4000, nullptr);
  }
  // 开机保存若被降级守卫拦截，一次性提示用户（不刷屏）。
  NotifyDegradedStoresOnce();
  CheckDataDirWritableOnce();
  DrainSaveFailureNotice();
  VaultHttpMaybeRefreshSession();
  MaybePromptLegacyRuleMigration();
  LogLine(L"[boot] deferred tail: %llu ms",
          static_cast<unsigned long long>(GetTickCount64() - t0));
}

std::vector<std::wstring> App::ReregisterHotkeys() {
  if (!message_hwnd_) {
    return {};
  }
  // 注销范围必须覆盖「已注册过的全部 id」，否则重新注册时旧钩子残留 →
  // 同一 chord 触发两次。hotkeys_ 可能超过 32（配置里多条/后续扩展），
  // 因此按 max(hotkeys_.size(), 32) 注销。
  const size_t unreg_count = (std::max)(hotkeys_.size(), kHotkeySlotCount);
  for (size_t i = 0; i < unreg_count; ++i) {
    UnregisterHotKey(message_hwnd_, static_cast<int>(kHotkeyBase + i));
  }
  live_hotkeys_ = hotkeys_;
  std::vector<std::wstring> conflicts;
  for (size_t i = 0; i < hotkeys_.size(); ++i) {
    const HotkeyDef& k = hotkeys_[i];
    if (k.vk == 0) {
      continue;  // unbound — shown in settings for user to assign
    }
    // 内部重复检测（F2-16）：与更早动作同 chord 时第二个注册必
    // 失败并误走 fallback，改为直接点名冲突动作、不注册不 fallback。
    bool internal_dup = false;
    for (size_t j = 0; j < i; ++j) {
      if (hotkeys_[j].vk == k.vk && hotkeys_[j].modifiers == k.modifiers) {
        live_hotkeys_[i].modifiers = 0;
        live_hotkeys_[i].vk = 0;
        conflicts.push_back(TrFmt("toast_hotkey_internal_dup", k.label,
                                  hotkeys_[j].label,
                                  FormatHotkey(k.modifiers, k.vk)));
        LogLine(L"[hotkey] internal duplicate %s vs %s (%s)",
                WidenUtf8(k.id).c_str(), WidenUtf8(hotkeys_[j].id).c_str(),
                FormatHotkey(k.modifiers, k.vk).c_str());
        internal_dup = true;
        break;
      }
    }
    if (internal_dup) {
      continue;
    }
    const int hid = static_cast<int>(kHotkeyBase + i);
    bool ok = RegisterHotKey(message_hwnd_, hid, k.modifiers | MOD_NOREPEAT,
                             k.vk);
    if (!ok) {
      ok = RegisterHotKey(message_hwnd_, hid, k.modifiers, k.vk);
    }
    if (ok) {
      LogLine(L"[hotkey] registered %s (%s) id=%d", WidenUtf8(k.id).c_str(),
              FormatHotkey(k.modifiers, k.vk).c_str(), hid);
      continue;
    }
    // Primary occupied: try fallback chords at runtime only. Never rewrite
    // hotkeys.json — persisting fallbacks was wiping user chords (e.g. F1→Ctrl+Alt+1).
    bool fell_back = false;
    std::wstring live_chord;
    UINT live_m = 0, live_v = 0;
    for (const auto& alt : HotkeyFallbacks(k.id)) {
      UINT m = 0, v = 0;
      if (!ParseHotkey(alt, &m, &v) || v == 0) {
        continue;
      }
      if (m == k.modifiers && v == k.vk) {
        continue;  // same chord as the failed primary
      }
      if (RegisterHotKey(message_hwnd_, hid, m | MOD_NOREPEAT, v) ||
          RegisterHotKey(message_hwnd_, hid, m, v)) {
        fell_back = true;
        live_chord = alt;
        live_m = m;
        live_v = v;
        LogLine(L"[hotkey] %s primary occupied -> runtime fallback %s "
                L"(prefs kept %s)",
                WidenUtf8(k.id).c_str(), alt.c_str(),
                FormatHotkey(k.modifiers, k.vk).c_str());
        break;
      }
    }
    if (!fell_back) {
      live_hotkeys_[i].modifiers = 0;
      live_hotkeys_[i].vk = 0;
      conflicts.push_back(k.label + L"（" + FormatHotkey(k.modifiers, k.vk) +
                          L"）");
      LogLine(L"[hotkey] register FAILED %s (%s)", WidenUtf8(k.id).c_str(),
              FormatHotkey(k.modifiers, k.vk).c_str());
    } else if (!live_chord.empty()) {
      live_hotkeys_[i].modifiers = live_m;
      live_hotkeys_[i].vk = live_v;
      conflicts.push_back(TrFmt("toast_hotkey_fallback", k.label,
                                FormatHotkey(k.modifiers, k.vk), live_chord));
    }
  }
  // LL 钩子与提权中继统一使用运行时实际生效的 live_hotkeys_（不抢被占用的主键）。
  RebuildLlHotkeyVkIndex();
  // Do not SaveHotkeys here — registration must not mutate user prefs.
  PushHotkeyState();
  SyncHotkeyRelay();
  if (!conflicts.empty()) {
    std::wstring msg = Tr("toast_hotkey_conflict_head");
    for (const auto& c : conflicts) {
      msg += L"• " + c + L"\n";
    }
    ShowToast(msg);
  }
  return conflicts;
}

void App::SyncHotkeyRelay(bool user_requested) {
  if (!message_hwnd_) {
    return;
  }
  // The relay exists only to receive chords from the elevated helper.
  // With the elevate pref off (the default) there is no sender, so do
  // not run the listener at all — its 200 ms select loop was ~79% of
  // idle wakeups. Turning the pref off also stops a running helper.
  if (!prefs_.elevate_hotkey_helper) {
    if (hotkey_relay_.Running()) {
      hotkey_relay_.Stop();
      LogLineA("[hotkey_relay] stopped (elevate pref off)");
    }
    return;
  }
  const auto& active_keys = live_hotkeys_.empty() ? hotkeys_ : live_hotkeys_;
  if (hotkey_relay_.Running()) {
    hotkey_relay_.UpdateMapping(active_keys);
    if (user_requested) {
      // Explicit toggle-on may retry a cancelled UAC prompt; routine
      // syncs (every hotkey save) must not re-prompt.
      hotkey_relay_.ResetHelperLaunchLatch();
    }
    if (!hotkey_relay_.HelperLaunched()) {
      hotkey_relay_.EnsureElevatedHelper();
    }
    return;
  }
  if (!hotkey_relay_.Start(message_hwnd_, kMsgRelayHotkey, active_keys,
                           /*launch_elevated=*/true)) {
    LogLineA("[hotkey_relay] Start failed");
  }
}

void App::OnRelayHotkeyAction(const std::string& action) {
  if (capturing_hotkey_) {
    return;
  }
  if (action == "show_desktop") {
    MinimizeFullscreenCover();
    ScheduleDesktopBandRestore();
    return;
  }
  const ULONGLONG now = GetTickCount64();
  const auto sit = hotkey_suppress_until_.find(action);
  if (sit != hotkey_suppress_until_.end() && now < sit->second) {
    return;
  }
  const auto lit = hotkey_last_fire_.find(action);
  if (lit != hotkey_last_fire_.end() && now - lit->second < 300) {
    return;
  }
  hotkey_last_fire_[action] = now;
  DispatchHotkey(action);
}

void App::RebuildLlHotkeyVkIndex() {
  std::fill(std::begin(ll_hotkey_vk_), std::end(ll_hotkey_vk_), false);
  const auto& active_keys = live_hotkeys_.empty() ? hotkeys_ : live_hotkeys_;
  for (const auto& k : active_keys) {
    if (k.vk != 0 && k.vk < 256) {
      ll_hotkey_vk_[k.vk] = true;
    }
  }
}

void App::TryDispatchLlHotkey(UINT vk) {
  if (!message_hwnd_ || vk == 0 || session_locked_ || capturing_hotkey_) {
    return;
  }
  // Ignore pure modifier keys.
  if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN ||
      vk == VK_RWIN || vk == VK_LCONTROL || vk == VK_RCONTROL ||
      vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LMENU || vk == VK_RMENU) {
    return;
  }
  // Typing path: skip GetAsyncKeyState + scan unless this vk is bound.
  if (vk >= 256 || !ll_hotkey_vk_[vk]) {
    return;
  }
  UINT mods = 0;
  if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
    mods |= MOD_CONTROL;
  }
  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
    mods |= MOD_SHIFT;
  }
  if (GetAsyncKeyState(VK_MENU) & 0x8000) {
    mods |= MOD_ALT;
  }
  if (GetAsyncKeyState(VK_LWIN) & 0x8000 ||
      GetAsyncKeyState(VK_RWIN) & 0x8000) {
    mods |= MOD_WIN;
  }
  // Win+D is handled separately for band restore — skip here.
  if ((mods & MOD_WIN) && (vk == 'D' || vk == 'L')) {
    return;
  }
  const auto& active_keys = live_hotkeys_.empty() ? hotkeys_ : live_hotkeys_;
  for (size_t i = 0; i < active_keys.size(); ++i) {
    const HotkeyDef& k = active_keys[i];
    if (k.vk == 0) {
      continue;
    }
    if (k.vk == vk && k.modifiers == mods) {
      PostMessageW(message_hwnd_, kMsgLlHotkey, static_cast<WPARAM>(i), 0);
      return;
    }
  }
}

void App::SetIconsVisible(bool visible, bool toast) {
  icons_visible_intent_ = visible;
  SetDesktopIconsVisible(visible);
  // Organized: blank wallpaper RMB is hosted (DefView Paste can't seat floats).
  SetDesktopOrganizedBlankMenu(!visible);
  // Stock vs organized (Fences-class): showing Explorer icons hides fence
  // chrome so pins are not double-painted on DefView. Hiding icons restores
  // the tidy layer. Public floats already follow !icons_visible_intent_.
  if (visible) {
    for (auto& f : fences_) {
      if (f) {
        f->HideTransient();
      }
    }
    public_host_.Hide();
    dynamic_island_.SetVisible(false);
  } else if (!fences_hidden_ && !peek_active_) {
    ApplyPageVisibility();
  }
  // Explorer applies the toggle asynchronously; defer the float refresh.
  if (message_hwnd_) {
    SetTimer(message_hwnd_, kTimerIconsRefresh, 400, nullptr);
  }
  if (toast) {
    ShowToast(Tr(visible ? "toast_icons_shown" : "toast_icons_hidden"));
  }
}

void App::DispatchHotkey(const std::string& id) {
  // 截图模态另存为弹窗期间屏蔽全部热键；普通截图遮罩激活期间屏蔽其他热键。
  if (capture_.IsInModalDialog()) {
    return;
  }
  if (capture_.IsActive() && id != "screenshot" && id != "shot") {
    return;
  }
  if (id == "organize") {
    OrganizeVirtual(true);
  } else if (id == "toggle_fences" || id == "fences") {
    ToggleFencesVisible();
  } else if (id == "toggle_icons") {
    SetIconsVisible(!icons_visible_intent_, true);
  } else if (id == "peek_fences" || id == "peek") {
    TogglePeek();
  } else if (id == "page_next") {
    if (!page_names_.empty()) {
      SetPage((current_page_ + 1) % static_cast<int>(page_names_.size()));
    }
  } else if (id == "page_prev") {
    if (!page_names_.empty()) {
      const int n = static_cast<int>(page_names_.size());
      SetPage((current_page_ + n - 1) % n);
    }
  } else if (id == "screenshot" || id == "shot") {
    StartRegionCapture();
  } else if (id == "show_screenshot" || id == "fullscreen") {
    PruneClosedPins();
    int max_pins = prefs_.screenshot_max_pins;
    if (max_pins < 1) {
      max_pins = 1;
    }
    if (max_pins > 5) {
      max_pins = 5;
    }

    // 1. 若剪贴板有全新的图片内容（来自外部复制），优先贴出剪贴板图片
    bool pinned_one = PinClipboardImage();

    // 2. 若剪贴板无新图，则在历史截图 recent_shots_ 中查找第一张尚未贴出的截图（从最新到较旧）
    if (!pinned_one) {
      for (auto it = recent_shots_.begin(); it != recent_shots_.end();) {
        const std::wstring& path = *it;
        if (path.empty() || IsPathPinned(path)) {
          ++it;
          continue;
        }
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
          if (PinImage(path)) {
            pinned_one = true;
            break;  // 关键：单次仅贴出一张，依序贴出下一张历史截图
          }
          // 不可解码/损坏图片：剔除出历史队列，避免永久堵死后续贴图。
          it = recent_shots_.erase(it);
          continue;
        }
        ++it;
      }
    }

    // 3. 若所有历史截图均已贴出或无可用截图
    if (!pinned_one) {
      if (pins_img_.empty()) {
        ShowToast(Tr("toast_no_clipboard_image"));
        return;
      } else {
        // 桌面已有贴图且历史截图均已在屏幕上：置顶聚焦当前所有贴图并提示
        for (auto& p : pins_img_) {
          if (p) {
            p->Show();
          }
        }
        ShowToast(TrFmt(
            "toast_all_screenshots_pinned",
            std::to_wstring(static_cast<int>(pins_img_.size())),
            std::to_wstring(max_pins)));
        return;
      }
    }

    // 贴出成功：PinImage() 内部已将新贴图 Show() 置顶并激活，无需重复抢焦
    ShowToast(TrFmt("toast_screenshots_pinned",
                    std::to_wstring(static_cast<int>(pins_img_.size())),
                    std::to_wstring(max_pins)));
  } else if (id == "screen_record" || id == "record") {
    if (!prefs_.record_enabled && !IsScreenRecording()) {
      ShowToast(Tr("toast_record_disabled"));
      return;
    }
    StartScreenRecord(settings_.Hwnd());
  } else if (id == "file_search" || id == "search") {
    OpenSearch();
  } else if (id == "calculator") {
    if (!prefs_.calculator_enabled) {
      ShowToast(Tr("toast_calculator_disabled"));
      return;
    }
    OpenCalculator();
  } else if (id == "island") {
    if (!dynamic_island_.ToggleKeyboardExpand()) {
      ShowToast(Tr("toast_island_unavailable"));
    }
  } else if (id == "totp") {
    ToggleTotpWidget(true);
  } else if (id == "settings") {
    OpenSettings();
  } else if (id == "notes") {
    OpenNotes();
  } else if (id == "page1") {
    SetPage(0);
  } else if (id == "page2") {
    SetPage(1);
  }
}

void App::EditHotkeys() {
  OpenSettings();
  settings_.FocusSubpage(L"hotkey");
}

void App::CaptureHotkey(const std::wstring& key_id) {
  const std::string id = NarrowUtf8(key_id);
  int idx = -1;
  for (size_t i = 0; i < hotkeys_.size(); ++i) {
    if (hotkeys_[i].id == id) {
      idx = static_cast<int>(i);
      break;
    }
  }
  if (idx < 0) {
    return;
  }
  HotkeyDef* target = &hotkeys_[static_cast<size_t>(idx)];
  // 录制期间全局屏蔽所有热键（含 LL 钩子与其他动作的 RegisterHotKey），避免中途误触发。
  capturing_hotkey_ = true;
  const size_t unreg_count = (std::max)(hotkeys_.size(), kHotkeySlotCount);
  for (size_t i = 0; i < unreg_count; ++i) {
    UnregisterHotKey(message_hwnd_, static_cast<int>(kHotkeyBase + i));
  }
  UINT mods = 0, vk = 0;
  const bool captured = CaptureHotkeyChord(settings_.Hwnd(), &mods, &vk);
  capturing_hotkey_ = false;
  if (!captured) {
    ReregisterHotkeys();
    return;
  }
  target->modifiers = mods;
  target->vk = vk;
  SaveHotkeys(hotkeys_);
  const auto conflicts = ReregisterHotkeys();
  PushHotkeyState();
  // Suppress the just-bound chord briefly (Python _arm_after_register).
  hotkey_suppress_until_[id] = GetTickCount64() + 550;
  // A conflict toast from ReregisterHotkeys must stay visible; a success
  // toast here would overwrite it and claim the chord took effect.
  if (conflicts.empty()) {
    ShowToast(TrFmt("toast_hotkey_set", target->label, FormatHotkey(mods, vk)));
  }
}

void App::ApplyHotkeyChord(const std::wstring& key_id,
                           const std::wstring& chord) {
  const std::string id = NarrowUtf8(key_id);
  HotkeyDef* target = nullptr;
  for (auto& k : hotkeys_) {
    if (k.id == id) {
      target = &k;
      break;
    }
  }
  if (!target) {
    return;
  }
  UINT mods = 0, vk = 0;
  if (chord.empty()) {
    // Unbind (settings / extensions Delete·Backspace).
    target->modifiers = 0;
    target->vk = 0;
    SaveHotkeys(hotkeys_);
    const auto conflicts = ReregisterHotkeys();
    PushHotkeyState();
    if (conflicts.empty()) {
      ShowToast(TrFmt("toast_hotkey_set", target->label, Tr("hk_unbound")));
    }
    return;
  }
  if (!ParseHotkey(chord, &mods, &vk) || vk == 0) {
    ShowToast(Tr("toast_hotkey_invalid"));
    return;
  }
  target->modifiers = mods;
  target->vk = vk;
  SaveHotkeys(hotkeys_);
  const auto conflicts = ReregisterHotkeys();
  PushHotkeyState();
  hotkey_suppress_until_[id] = GetTickCount64() + 550;
  // See CaptureHotkey: never overwrite the conflict toast with success.
  if (conflicts.empty()) {
    ShowToast(TrFmt("toast_hotkey_set", target->label, FormatHotkey(mods, vk)));
  }
}

int App::Run() {
  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return static_cast<int>(msg.wParam);
}

void App::ReapFinishedWorkers() {
  for (auto it = workers_.begin(); it != workers_.end();) {
    if (!it->joinable()) {
      it = workers_.erase(it);
      continue;
    }
    const HANDLE h = static_cast<HANDLE>(it->native_handle());
    if (h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
      it->join();
      it = workers_.erase(it);
      continue;
    }
    ++it;
  }
}

void App::JoinWorkers() {
  ReapFinishedWorkers();
  // One shared deadline for all workers (AUDIT4 P1-3): per-worker 2s
  // waits used to stack serially behind persist. Persist already ran
  // before this; a timed-out worker is detached and its late result
  // post lands on a dying message window (dropped by the OS).
  const uint64_t deadline =
      GetTickCount64() + lifeguard::kWorkersJoinMs;
  for (auto& t : workers_) {
    if (!t.joinable()) {
      continue;
    }
    const HANDLE h = static_cast<HANDLE>(t.native_handle());
    const uint32_t wait_ms = lifeguard::AllocateWaitMs(
        GetTickCount64(), deadline, lifeguard::kWorkerJoinCapMs);
    const DWORD r = h ? WaitForSingleObject(h, wait_ms) : WAIT_TIMEOUT;
    if (r == WAIT_OBJECT_0) {
      t.join();
    } else {
      LogLineA("[shutdown] worker join timeout");
      t.detach();
    }
  }
  workers_.clear();
}

void App::Shutdown() {
  // 幂等闩（AUDIT4 P0）：WM_ENDSESSION 内同步 Shutdown 销毁消息窗触发
  // PostQuit，Run() 返回后 main 再调一次。第二次直接返回——否则它会
  // 在 fences_ 已清空后 PersistLayouts，把空布局写盘并污染 .bak，
  // 注销/关机后分区全丢。
  if (!shutdown_once_.Claim()) {
    LogLineA("[shutdown] duplicate Shutdown ignored");
    return;
  }
  // 管理员后台线程：先标记失效，之后它们即便跑完也不会再写状态。
  // 必须在销毁 message_hwnd_ 之前做——线程会在 IsWindow 检查后 PostMessage，
  // 窗口没了 PostMessage 本就无害，但标记提前能省掉无谓的写入。
  if (admin_alive_) {
    std::lock_guard<std::mutex> lk(admin_alive_->mu);
    admin_alive_->alive = false;
  }

  // 0) shell notifications before tearing down the message HWND.
  RunShutdownStep("step 0 shell notify", [this]() { StopDesktopShellNotify(); });

  // 1) stop all timers.
  RunShutdownStep("step 1 timers", [this]() {
    if (message_hwnd_) {
      KillTimer(message_hwnd_, kTimerRestore);
      KillTimer(message_hwnd_, kTimerPet);
      KillTimer(message_hwnd_, kTimerWatch);
      KillTimer(message_hwnd_, kTimerBandSettle);
      KillTimer(message_hwnd_, kTimerUpdate);
      KillTimer(message_hwnd_, kTimerOpenSettingsOrg);
      KillTimer(message_hwnd_, kTimerMemTrim);
      KillTimer(message_hwnd_, kTimerDisplayChange);
      KillTimer(message_hwnd_, kTimerIconsRefresh);
      KillTimer(message_hwnd_, kTimerPersistLayouts);
      KillTimer(message_hwnd_, kTimerReflowPublic);
      KillTimer(message_hwnd_, kTimerDesktopShell);
      KillTimer(message_hwnd_, kTimerWarmFences);
      KillTimer(message_hwnd_, kTimerWebViewWarm);
      KillTimer(message_hwnd_, kTimerOverlayRefresh);
      KillTimer(message_hwnd_, kTimerRevealPublic);
      KillTimer(message_hwnd_, kTimerClipboard);
      KillTimer(message_hwnd_, kTimerBootDeferred);
      restore_timer_ = pet_timer_ = watch_timer_ = 0;
    }
  });

  // 2) revoke drop targets.
  RunShutdownStep("step 2 drop targets", [this]() {
    for (auto& fence : fences_) {
      if (fence && fence->Hwnd()) {
        RevokePathDropTarget(fence->Hwnd());
      }
    }
    if (pet_.Hwnd()) {
      RevokePathDropTarget(pet_.Hwnd());
    }
  });

  // 3) unregister hotkeys.（范围与 ReregisterHotkeys 保持一致）
  RunShutdownStep("step 3 hotkeys", [this]() {
    if (message_hwnd_) {
      const size_t unreg_count = (std::max)(hotkeys_.size(), kHotkeySlotCount);
      for (size_t i = 0; i < unreg_count; ++i) {
        UnregisterHotKey(message_hwnd_, static_cast<int>(kHotkeyBase + i));
      }
    }
  });

  // 4) stop hooks.
  RunShutdownStep("step 4 hooks", [this]() {
    RemoveFenceKeyHook();
    StopForegroundHook();
    StopDesktopDblClickMonitor();
    StopNamespaceIconRebuildGuard();
  });

  // 5) save state FIRST (AUDIT4 P1-3): persist used to sit behind the
  // relay/worker joins, so a logoff kill window spent waiting on joins
  // lost the layout/pins entirely. State is final here — timers and
  // hooks are already stopped above.
  RunShutdownStep("step 5 persist", [this]() {
    NotifyDegradedStoresOnce();
    PersistLayouts();
    if (!SavePins(pins_)) {
      LogLineA("[shutdown] SavePins failed");
    }
    if (!SaveRules(rules_)) {
      LogLineA("[shutdown] SaveRules failed");
    }
    SavePrefsChecked();
  });

  // 6) stop hotkey relay + join background workers (bounded joins).
  RunShutdownStep("step 6 relay", [this]() {
    hotkey_relay_.Stop();
    JoinWorkers();
  });

  // 7) restore desktop icons.
  RunShutdownStep("step 7 restore icons", [this]() {
    RestoreDesktopIconsIfHidden();
    icons_visible_intent_ = true;
    if (!AreDesktopIconsVisible()) {
      SetDesktopIconsVisible(true);
    }
    if (!AreDesktopIconsVisible()) {
      SetDesktopIconsVisible(true);
    }
    LogLine(L"[shell] shutdown icons restored visible=%d",
            AreDesktopIconsVisible() ? 1 : 0);
  });

  // 8) reap in-flight recording.
  RunShutdownStep("step 8 record reap", [this]() { ReapScreenRecordOnExit(); });

  // 9) destroy WebView2 windows (settings/search).
  RunShutdownStep("step 9 webview", [this]() {
    settings_.Destroy();
    search_.Destroy();
  });

  // 10) destroy fences.
  RunShutdownStep("step 10 fences", [this]() {
    for (auto& fence : fences_) {
      if (fence) {
        fence->Destroy();
      }
    }
    fences_.clear();
  });

  // 11) destroy panels.
  RunShutdownStep("step 11 panels", [this]() {
    public_host_.Destroy();
    dock_.Destroy();
    totp_widget_.Destroy();
    dynamic_island_.Destroy();
    pet_.Destroy();
  });

  // 12) destroy pinned images.
  RunShutdownStep("step 12 pins", [this]() {
    if (g_pin_hint_hwnd && IsWindow(g_pin_hint_hwnd)) {
      DestroyWindow(g_pin_hint_hwnd);
      g_pin_hint_hwnd = nullptr;
    }
    for (auto& p : pins_img_) {
      if (p) {
        p->Destroy();
      }
    }
    pins_img_.clear();
  });

  // 13) remove tray icon.
  RunShutdownStep("step 13 tray", [this]() { RemoveTrayIcon(); });

  // 14) remove clipboard listener + destroy message window (WM_DESTROY posts
  // the quit message; the loop has already exited by now).
  RunShutdownStep("step 14 msg hwnd", [this]() {
    if (message_hwnd_) {
      RemoveClipboardFormatListener(message_hwnd_);
      WTSUnRegisterSessionNotification(message_hwnd_);
      DestroyWindow(message_hwnd_);
      message_hwnd_ = nullptr;
      SetUpdateResultWindow(nullptr);
    }
  });

  // 15) finalize.
  RunShutdownStep("step 15 done", []() {
    CancelPendingUpdateTasks();
    ShutdownIconPreloadWorker();
    InvalidateDefViewCache();
  });
}

void App::StartRegionCapture() {
  // 由 CaptureOverlay::Begin() 统一接管旧会话销毁与 DwmFlush()，避免提前 Cancel 架空防套娃保护。
  capture_.Begin(
      instance_,
      [this](const std::wstring& path) {
        if (!path.empty()) {
          recent_shots_.insert(recent_shots_.begin(), path);
          if (recent_shots_.size() > 12) {
            recent_shots_.resize(12);
          }
          recent_shot_i_ = 0;
          // Overlay already copied pixels to the clipboard before this cb.
          last_capture_clipboard_seq_ = GetClipboardSequenceNumber();
        }
      });
}

void App::RememberPinClipboardSeq() {
  last_pin_clipboard_seq_ = GetClipboardSequenceNumber();
}

bool App::IsPathPinned(const std::wstring& path) const {
  if (path.empty()) {
    return false;
  }
  for (const auto& p : pins_img_) {
    if (p && p->Hwnd() && !p->Path().empty() &&
        _wcsicmp(p->Path().c_str(), path.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

// Drop entries whose window has already closed. A closed PinnedImage keeps its
// object alive in pins_img_ (Destroy only nulls hwnd_), so without pruning the
// list fills with dead entries: IsPathPinned() reports a pin that can no longer
// be shown, and the max_pins cap evicts live pins while dead ones linger.
void App::PruneClosedPins() {
  pins_img_.erase(
      std::remove_if(pins_img_.begin(), pins_img_.end(),
                     [](const std::unique_ptr<PinnedImage>& p) {
                       return !p || !p->Hwnd();
                     }),
      pins_img_.end());
}

bool App::PinImage(const std::wstring& path) {
  if (path.empty()) {
    return false;
  }
  PruneClosedPins();
  // Same path already open → just raise it (Snipaste: no duplicate sticker).
  if (IsPathPinned(path)) {
    for (auto& p : pins_img_) {
      if (p && _wcsicmp(p->Path().c_str(), path.c_str()) == 0) {
        p->Show();
        break;
      }
    }
    return true;
  }
  int max_pins = prefs_.screenshot_max_pins;
  if (max_pins < 1) {
    max_pins = 1;
  }
  if (max_pins > 5) {
    max_pins = 5;
  }
  while (static_cast<int>(pins_img_.size()) >= max_pins) {
    if (pins_img_.front()) {
      pins_img_.front()->Destroy();
    }
    pins_img_.erase(pins_img_.begin());
  }
  auto img = std::make_unique<PinnedImage>();
  if (!img->Create(instance_, path, message_hwnd_)) {
    return false;
  }
  img->Show();
  pins_img_.push_back(std::move(img));
  return true;
}

void App::CleanStalePinFiles() {
  const std::wstring dir = JoinPath(NativeDataDir(), L"pins");
  WIN32_FIND_DATAW fd{};
  HANDLE hFind = FindFirstFileW(JoinPath(dir, L"clip_pin_*.png").c_str(), &fd);
  if (hFind == INVALID_HANDLE_VALUE) return;

  struct FileItem {
    std::wstring path;
    FILETIME ft;
  };
  std::vector<FileItem> files;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      files.push_back({JoinPath(dir, fd.cFileName), fd.ftLastWriteTime});
    }
  } while (FindNextFileW(hFind, &fd));
  FindClose(hFind);

  // 超过 20 个临时文件时，保留最新 20 个，其余未贴出的删除
  if (files.size() > 20) {
    std::sort(files.begin(), files.end(),
              [](const FileItem& a, const FileItem& b) {
                return CompareFileTime(&a.ft, &b.ft) < 0;  // 旧的在前
              });
    const size_t to_remove = files.size() - 20;
    for (size_t i = 0; i < to_remove; ++i) {
      if (!IsPathPinned(files[i].path)) {
        DeleteFileW(files[i].path.c_str());
      }
    }
  }
}

bool App::PinClipboardImage() {
  // Unchanged clipboard → caller cycles recent_shots_ (multi-pin of different
  // captures). Previously every F2 re-saved CF_BITMAP to a new clip_pin_*.png
  // and stacked identical stickers.
  const DWORD seq = GetClipboardSequenceNumber();
  if (seq != 0 && seq == last_pin_clipboard_seq_) {
    return false;
  }
  if (!OpenClipboard(nullptr)) {
    return false;
  }

  std::wstring file_path;
  HBITMAP clip_bmp = nullptr;

  // 1. 优先检查剪贴板是否复制了图片文件 (CF_HDROP)
  if (IsClipboardFormatAvailable(CF_HDROP)) {
    HDROP hdrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (hdrop) {
      const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < count; ++i) {
        // Query the exact length first: a fixed MAX_PATH buffer silently
        // truncated a deep dropped path into a nonexistent one.
        const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
        if (len == 0) continue;
        std::wstring p(len + 1, L'\0');
        if (DragQueryFileW(hdrop, i, p.data(),
                           static_cast<UINT>(p.size()))) {
          p.resize(len);
          const size_t dot = p.find_last_of(L'.');
          if (dot != std::wstring::npos) {
            std::wstring ext = p.substr(dot);
            for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
            if (ext == L".png" || ext == L".jpg" || ext == L".jpeg" ||
                ext == L".bmp" || ext == L".gif") {
              file_path = p;
              break;
            }
          }
        }
      }
    }
  }

  // 2. 检查剪贴板中直接复制的位图 (CF_BITMAP / CF_DIB)
  if (file_path.empty() && (IsClipboardFormatAvailable(CF_BITMAP) ||
                            IsClipboardFormatAvailable(CF_DIB))) {
    HBITMAP raw = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
    if (raw) {
      clip_bmp = static_cast<HBITMAP>(
          CopyImage(raw, IMAGE_BITMAP, 0, 0, 0));
    }
  }

  CloseClipboard();

  if (!file_path.empty()) {
    if (IsPathPinned(file_path)) {
      RememberPinClipboardSeq();
      return false;
    }
    if (!PinImage(file_path)) {
      RememberPinClipboardSeq();
      return false;
    }
    recent_shots_.insert(recent_shots_.begin(), file_path);
    if (recent_shots_.size() > 12) {
      recent_shots_.resize(12);
    }
    RememberPinClipboardSeq();
    return true;
  }

  // Capture already saved a PNG and filled the clipboard — pin that file
  // instead of writing a twin clip_pin_*.png of the same pixels.
  if (seq != 0 && seq == last_capture_clipboard_seq_ &&
      !recent_shots_.empty() && !IsPathPinned(recent_shots_[0])) {
    if (clip_bmp) {
      DeleteObject(clip_bmp);
      clip_bmp = nullptr;
    }
    PinImage(recent_shots_[0]);
    RememberPinClipboardSeq();
    return true;
  }

  if (clip_bmp) {
    CleanStalePinFiles();
    const std::wstring dir = JoinPath(NativeDataDir(), L"pins");
    CreateDirectoryW(dir.c_str(), nullptr);
    const ULONGLONG tick = GetTickCount64();
    const std::wstring out_path =
        JoinPath(dir, L"clip_pin_" + std::to_wstring(tick) + L".png");

    static ULONG_PTR s_gdip_token = 0;
    static const bool s_gdip_ok = []() {
      Gdiplus::GdiplusStartupInput input;
      return Gdiplus::GdiplusStartup(&s_gdip_token, &input, nullptr) ==
             Gdiplus::Ok;
    }();
    (void)s_gdip_ok;
    {
      Gdiplus::Bitmap gbmp(clip_bmp, nullptr);
      CLSID clsid{};
      if (GetPngEncoderClsid(&clsid) >= 0) {
        gbmp.Save(out_path.c_str(), &clsid, nullptr);
      }
    }
    DeleteObject(clip_bmp);

    if (GetFileAttributesW(out_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      PinImage(out_path);
      recent_shots_.insert(recent_shots_.begin(), out_path);
      if (recent_shots_.size() > 12) {
        recent_shots_.resize(12);
      }
      RememberPinClipboardSeq();
      return true;
    }
  }

  return false;
}

void App::ShowHotkeys() { ShowHotkeyHelp(settings_.Hwnd()); }

void App::ApplyPageDisplayMode() {
  // 宠物气泡与右侧页签栏二选一：
  //   pet  —— 宠物接管分页，右侧栏让位
  //   edge —— 宠物不接管，右侧栏常驻
  // 两个窗口都由 SyncPageChrome / Place* 系列按 PetHostsPageChrome() 决定显隐，
  // 这里改完开关后同步一次即可。
  const bool pet_mode = prefs_.page_display_mode == "pet";
  if (pet_.Hwnd()) {
    pet_.SetShowPageBubbles(pet_mode);
  }
  SyncPageChrome();
  if (pet_mode) {
    // 切回宠物：让气泡按当前分页立刻重排
    pet_.SetPages(page_names_, current_page_);
  }
  // 分页承载者变了（宠物 Dock ↔ 灵动岛），统一走一次可见性刷新。
  ApplyPageVisibility();
}

bool App::PetHostsPageChrome() const {
  // 选「右侧页签」时，宠物无论是否可见都不接管分页。
  if (prefs_.page_display_mode != "pet") return false;
  return pet_visible_ && pet_.ShowPageBubbles();
}

bool App::IslandShouldShow() const {
  // page_display_mode 是唯一权威（dynamic_island_enabled 为存量字段，
  // 设置入口已强制 true）：宠物接管分页或桌面图标意图为显示时，
  // 灵动岛必须让位。启动后桌面层恢复（RestoreDesktopChrome 的
  // reattach 会 ShowWindow 隐藏窗）此前只看 dynamic_island_enabled，
  // 宠物模式下把已隐藏的岛重新拉出，与宠物 Dock 双显。
  return !icons_visible_intent_ && !PetHostsPageChrome();
}

void App::DispatchSettingsCommand(const std::wstring& id) {
  const HWND owner = settings_.Hwnd();

  // ── 管理员账号管理 ──（命令与载荷用第一个冒号分隔）
  // 宿主侧守卫：入口显隐只是 UI，未登录/非管理员的 admin_* 命令
  // 一律不执行（服务端仍会二次校验，这里先拦在本地）。
  if ((id == L"admin_list" || id.rfind(L"admin_create:", 0) == 0 ||
       id.rfind(L"admin_reset:", 0) == 0 ||
       id.rfind(L"admin_delete:", 0) == 0) &&
      (!VaultHttpLoggedIn() || !VaultHttpSessionIsAdmin())) {
    return;
  }
  if (id == L"admin_list") {
    AdminListUsers();
    return;
  }
  if (id.rfind(L"admin_create:", 0) == 0) {
    AdminCreateUser(id.substr(13));
    return;
  }
  if (id.rfind(L"admin_reset:", 0) == 0) {
    AdminResetPassword(id.substr(12));
    return;
  }
  if (id.rfind(L"admin_delete:", 0) == 0) {
    AdminDeleteUser(id.substr(13));
    return;
  }

  if (id == L"whitelist_pick") {
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"All\0*.*\0";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (GetOpenFileNameW(&ofn)) {
      auto names = LoadWhitelist();
      const std::wstring path = file;
      const size_t slash = path.find_last_of(L"\\/");
      const std::wstring name =
          slash == std::wstring::npos ? path : path.substr(slash + 1);
      if (!name.empty()) {
        names.push_back(name);
        SaveWhitelist(names);
        PushExtensionSettings();
      }
    }
    return;
  }
  if (id.rfind(L"whitelist_add:", 0) == 0) {
    const std::wstring value = id.substr(14);
    if (!value.empty()) {
      auto names = LoadWhitelist();
      names.push_back(value);
      SaveWhitelist(names);
      PushExtensionSettings();
    }
    return;
  }
  if (id.rfind(L"whitelist_remove:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 17);
    auto names = LoadWhitelist();
    if (index >= 0 && index < static_cast<int>(names.size())) {
      names.erase(names.begin() + index);
      // 用户显式删除：删到最后一条也允许落盘空表。
      SaveWhitelist(names, /*allow_empty=*/true);
      PushExtensionSettings();
    }
    return;
  }
  if (id == L"snap_refresh") {
    PushExtensionSettings();
    return;
  }
  if (id == L"fences_refresh") {
    // Do NOT SyncPageChrome here — reseating chrome on settings open freezes
    // the desktop. One full PushExtensionSettings (names + fence_cards + pages).
    RefreshSettingsList();
    settings_.SetPageNames(page_names_, false);
    settings_.SetCurrentPage(current_page_, false);
    PushExtensionSettings();
    return;
  }
  if (id == L"collapse_all") {
    ToggleAllFencesCollapsed();
    return;
  }
  if (id == L"hotkeys_refresh") {
    PushHotkeyState();
    return;
  }
  if (id.rfind(L"snap_apply:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 11);
    auto list = ListSnapshots();
    std::stable_sort(list.begin(), list.end(),
                     [](const SnapshotInfo& a, const SnapshotInfo& b) {
                       return SnapshotMtimeQuad(a.path) >
                              SnapshotMtimeQuad(b.path);
                     });
    if (index >= 0 && index < static_cast<int>(list.size())) {
      const auto& item = list[static_cast<size_t>(index)];
      const std::wstring ask =
          std::wstring(L"确定恢复快照「") + item.name +
          L"」？\n恢复将覆盖当前布局；覆盖前会自动把当前布局备份为"
          L"「恢复前」快照，可再恢复回来。";
      if (MistConfirm(owner, L"恢复快照", ask.c_str(), MistMsgTone::Warn)) {
        PersistLayouts();  // 让「恢复前」备份包含最新内存布局
        AppState state;
        std::wstring restore_error;
        if (LoadSnapshotWithIcons(item.path, &state, &restore_error)) {
          ReloadFencesFromState(state, /*heal_geometry=*/false,
                                /*apply_dock_visibility=*/true);
          RestoreSnapshotShellIcons(item.path);
          ShowToast(Tr("toast_snapshot_restored"));
          PushExtensionSettings();
        } else {
          MistAlert(owner, L"布局快照",
                    restore_error.empty() ? L"无法读取该快照。"
                                          : restore_error.c_str(),
                    MistMsgTone::Warn);
        }
      }
    }
    return;
  }
  if (id.rfind(L"snap_delete:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 12);
    auto list = ListSnapshots();
    std::stable_sort(list.begin(), list.end(),
                     [](const SnapshotInfo& a, const SnapshotInfo& b) {
                       return SnapshotMtimeQuad(a.path) >
                              SnapshotMtimeQuad(b.path);
                     });
    if (index >= 0 && index < static_cast<int>(list.size())) {
      const auto& item = list[static_cast<size_t>(index)];
      const std::wstring ask =
          std::wstring(L"确定删除快照「") + item.name + L"」？";
      if (MistConfirm(owner, L"删除快照", ask.c_str(), MistMsgTone::Danger)) {
        if (DeleteSnapshot(item.path) ||
            GetFileAttributesW(item.path.c_str()) == INVALID_FILE_ATTRIBUTES) {
          ShowToast(Tr("toast_snapshot_deleted"));
          PushExtensionSettings();
        } else {
          MistAlert(owner, L"布局快照", L"删除失败。", MistMsgTone::Warn);
        }
      }
    }
    return;
  }
  if (id.rfind(L"goto_page:", 0) == 0) {
    const int page = _wtoi(id.c_str() + 10);
    SetPage(page);
    settings_.SetCurrentPage(current_page_);
    return;
  }
  if (id.rfind(L"toggle_page_lock:", 0) == 0) {
    TogglePageLock(_wtoi(id.c_str() + 17));
    PushExtensionSettings();
    return;
  }
  if (id.rfind(L"fence_toggle_lock:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 18);
    if (index >= 0 && index < static_cast<int>(fences_.size()) &&
        fences_[static_cast<size_t>(index)]) {
      FenceWindow* f = fences_[static_cast<size_t>(index)].get();
      f->SetPositionLocked(!f->IsPositionLocked());
      PersistLayouts();
      PushExtensionSettings();
      ShowToast(Tr(f->IsPositionLocked() ? "toast_fence_pos_locked"
                                        : "toast_fence_pos_unlocked"));
    }
    return;
  }
  if (id.rfind(L"fence_toggle_content_lock:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 26);
    if (index >= 0 && index < static_cast<int>(fences_.size()) &&
        fences_[static_cast<size_t>(index)]) {
      FenceWindow* f = fences_[static_cast<size_t>(index)].get();
      f->SetContentLocked(!f->IsContentLocked());
      PersistLayouts();
      PushExtensionSettings();
      ShowToast(Tr(f->IsContentLocked() ? "toast_fence_content_locked"
                                       : "toast_fence_content_unlocked"));
    }
    return;
  }
  if (id.rfind(L"fence_toggle_visible:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 21);
    if (index >= 0 && index < static_cast<int>(fences_.size()) &&
        fences_[static_cast<size_t>(index)]) {
      FenceWindow* f = fences_[static_cast<size_t>(index)].get();
      const bool now_vis = f->VisibleOnPage(f->Page());
      if (now_vis) {
        f->Hide();
        ShowToast(Tr("toast_fence_hidden"));
      } else {
        // Restore persist flag; ApplyPageVisibility seats HWND only on
        // the current page (other pages stay soft-parked until switch).
        // A tab-group member must not be un-hidden on its own: it shares one
        // seat with its siblings, so showing it would stack two panels.
        if (!f->TabGroup().empty()) {
          ActivateFenceTab(f->Id());
          ShowToast(Tr("toast_tab_switched"));
          PushExtensionSettings();
          return;
        }
        f->Show();
        PersistLayouts();
        ApplyPageVisibility();
        ShowToast(Tr("toast_fence_shown"));
      }
      PushExtensionSettings();
    }
    return;
  }
  if (id.rfind(L"rename_fence:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 13);
    if (index >= 0 && index < static_cast<int>(fences_.size()) &&
        fences_[static_cast<size_t>(index)]) {
      // Prefer on-fence inline title EDIT (Fences); Mist dialog if hidden.
      FenceWindow* f = fences_[static_cast<size_t>(index)].get();
      if (f->Hwnd() && IsWindowVisible(f->Hwnd())) {
        f->BeginTitleInlineRename();
      } else {
        const auto name =
            PromptText(settings_.Hwnd(), Tr("rename_fence").c_str(),
                       Tr("rename_fence_label").c_str(), f->Title());
        if (!name.empty()) {
          f->SetTitle(name);
          PersistLayouts();
          RefreshSettingsList();
          PushExtensionSettings();
        }
      }
    }
    return;
  }
  // edit_fence:INDEX|kinds|title  — kinds = "icon,file" / "icon" / "file" / ""
  if (id.rfind(L"edit_fence:", 0) == 0) {
    const std::wstring rest = id.substr(11);
    const size_t p1 = rest.find(L'|');
    if (p1 == std::wstring::npos) {
      return;
    }
    const int index = _wtoi(rest.substr(0, p1).c_str());
    const size_t p2 = rest.find(L'|', p1 + 1);
    const std::wstring kinds_w =
        p2 == std::wstring::npos ? rest.substr(p1 + 1)
                                 : rest.substr(p1 + 1, p2 - p1 - 1);
    const std::wstring title =
        p2 == std::wstring::npos ? L"" : rest.substr(p2 + 1);
    if (index < 0 || index >= static_cast<int>(fences_.size()) ||
        !fences_[static_cast<size_t>(index)]) {
      return;
    }
    FenceWindow* f = fences_[static_cast<size_t>(index)].get();
    if (!title.empty()) {
      f->SetTitle(title);
    }
    std::vector<std::string> kinds;
    size_t start = 0;
    const std::string kinds_utf8 = NarrowUtf8(kinds_w);
    while (start < kinds_utf8.size()) {
      size_t comma = kinds_utf8.find(',', start);
      if (comma == std::string::npos) {
        comma = kinds_utf8.size();
      }
      std::string part = kinds_utf8.substr(start, comma - start);
      while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) {
        part.erase(part.begin());
      }
      while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) {
        part.pop_back();
      }
      if (part == "icon" || part == "file") {
        if (std::find(kinds.begin(), kinds.end(), part) == kinds.end()) {
          kinds.push_back(part);
        }
      }
      start = comma + 1;
    }
    // Stable order: icon then file.
    std::vector<std::string> ordered;
    for (const char* k : {"icon", "file"}) {
      if (std::find(kinds.begin(), kinds.end(), k) != kinds.end()) {
        ordered.push_back(k);
      }
    }
    f->SetOrganizeKinds(std::move(ordered));
    PersistLayouts();
    RefreshSettingsList();
    PushExtensionSettings();
    return;
  }
  if (id == L"pet_show") {
    SetPetVisible(true);
  } else if (id == L"search") {
    OpenSearch();
  } else if (id == L"shot") {
    StartRegionCapture();
  } else if (id == L"shot_full") {
    CaptureRegionToPng(owner);
  } else if (id == L"totp_add") {
    OpenTotpAddDialog();
  } else if (id == L"totp_export_qr") {
    ExportTotpQr();
  } else if (id == L"totp_account") {
    OpenTotpAccountDialog(VaultHttpLoggedIn() && !VaultHttpHasMasterKey());
  } else if (id == L"ssh_open") {
    OpenSshTerminal();
  } else if (id == L"totp_logout") {
    LogoutTotpAccount();
  } else if (id == L"notepad_browse") {
    const std::wstring path =
        BrowseFolderDialog(owner, L"选择 DeskNote 默认文件夹");
    if (!path.empty()) {
      prefs_.notepad_folder = path;
      SavePrefsChecked();
      PushExtensionSettings();
    }
  // Retired bridge ids (wallpaper feature removed 2026-12-10): wallpaper,
  // wallpaper_browse, wallpaper_random, wallpaper_folder fall through
  // unhandled; stock wallpaper.json / wallpapers cache are ignored.
  } else if (id == L"record_browse") {
    BrowseRecordOutputDir(owner);
    prefs_ = LoadAppPrefs();
    PushExtensionSettings();
  } else if (id == L"record_reset") {
    ResetRecordOutputDir();
    prefs_ = LoadAppPrefs();
    PushExtensionSettings();
  } else if (id == L"record_open") {
    const std::wstring dir = ResolveRecordOutputDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    ShellExecuteW(owner, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  } else if (id == L"record_start") {
    if (IsScreenRecording() && IsScreenRecordPaused()) {
      PauseScreenRecord(false);
    } else {
      StartScreenRecord(owner);
    }
  } else if (id == L"updates") {
    OpenUpdatePage(owner);
  } else if (id == L"export_log") {
    ExportSystemLog(owner);
  } else if (id == L"glass_reset") {
    prefs_.glass_radius_override = 0;
    prefs_.glass_opacity_pct = 0;
    prefs_.glass_specular_pct = 100;
    // 玻璃微调已下线：仅清存量字段，无覆盖需要再下发到分区。
    SavePrefsChecked();
    for (auto& f : fences_) {
      if (f && f->Hwnd() && IsWindowVisible(f->Hwnd())) {
        f->RefreshLayer();
      }
    }
    PushExtensionSettings();
    ShowToast(Tr("toast_glass_reset"));
  } else if (id == L"peek") {
    TogglePeek();
  } else if (id == L"toggle_fences") {
    ToggleFencesVisible();
  } else if (id == L"refresh") {
    rules_ = LoadRules();
    RefreshDesktopIcons();
    PushOrganizePage(&settings_, pins_, rules_, fences_, current_page_);
  } else if (id == L"restore_chrome") {
    RestoreDesktopChrome();
  } else if (id == L"heal") {
    HealLayoutsNow(true);
  } else if (id == L"language") {
    ApplyUiLanguage();
  } else if (id == L"calculator") {
    if (!prefs_.calculator_enabled) {
      ShowToast(Tr("toast_calculator_disabled"));
    } else {
      OpenCalculator();
    }
  } else if (id == L"cleanup") {
    RunNativeCleanup(owner);
  } else if (id == L"copy_data") {
    if (ClipboardSetText(owner, NativeDataDir())) {
      ShowToast(Tr("toast_data_path_copied"));
    }
  } else if (id == L"add_page") {
    AddPage();
  } else if (id == L"remove_page") {
    RemoveCurrentPage();
  } else if (id == L"rename_page") {
    RenameCurrentPage();
  } else if (id == L"folders") {
    EditPageFoldersDialog(owner);
    SyncPageChrome();
    PushExtensionSettings();
  } else if (id.rfind(L"folder_remove:", 0) == 0) {
    const int index = _wtoi(id.c_str() + 14);
    auto items = LoadPageFolders();
    if (index >= 0 && index < static_cast<int>(items.size())) {
      items.erase(items.begin() + index);
      SavePageFolders(items);
      SyncPageChrome();
      PushExtensionSettings();
    }
  } else if (id == L"export_prefs") {
    ExportPrefs();
  } else if (id == L"import_prefs") {
    ImportPrefs();

  }
}

void App::HandleCliAction(const std::wstring& action) {
  // Defense in depth: IPC callers are already authenticated + whitelisted,
  // and the first-launch argv path only produces these shapes.
  if (!secguard::IsAllowedMainCliAction(action)) {
    LogLineA("[ipc] dropped non-whitelisted CLI action");
    return;
  }
  if (action == L"--settings" || action == L"--options") {
    OpenSettings();
  } else if (action == L"--refresh-fences") {
    RefreshDesktopIcons();
    HealLayoutsNow(false);
    NudgePetClearOfFences(pet_, fences_, current_page_);
    RestoreDesktopChrome();
    ShowToast(Tr("toast_fence_refreshed"));
  } else if (action == L"--refresh") {
    RefreshDesktopIcons();
  } else if (action == L"--organize") {
    OrganizeVirtual(true);
  } else if (action == L"--notes") {
    OpenNotes();
  } else if (action.rfind(L"--notes ", 0) == 0) {
    // N11: open a specific file in the (existing or new) notes window and
    // bring it to the foreground maximized.
    const std::wstring path = action.substr(8);
    if (!path.empty()) {
      OpenPathsInNotes({path});
    } else {
      OpenNotes();
    }
  } else if (action == L"--search") {
    OpenSearch();
  } else if (action == L"--shot") {
    StartRegionCapture();
  } else if (action == L"--peek") {
    TogglePeek();
  } else if (action == L"--new-fence" ||
             action.rfind(L"--new-fence:", 0) == 0) {
    POINT pt{};
    // Optional ":x:y" coordinate payload (shell verb parity); else last
    // desktop-background right-click.
    const size_t sep = action.find(L':');
    if (sep != std::wstring::npos) {
      pt.x = _wtoi(action.c_str() + sep + 1);
      const size_t sep2 = action.find(L':', sep + 1);
      if (sep2 != std::wstring::npos) {
        pt.y = _wtoi(action.c_str() + sep2 + 1);
      }
      RECT rc{pt.x, pt.y, pt.x + 280, pt.y + 360};
      AddFenceAtRect(rc);
    } else if (GetLastDesktopRightClick(&pt)) {
      RECT rc{pt.x, pt.y, pt.x + 280, pt.y + 360};
      AddFenceAtRect(rc);
    } else {
      AddFence();
    }
  } else if (action == L"--show-window") {
    // Show/activate fences + main chrome without opening settings.
    RestoreDesktopChrome();
    OpenSettings();
  } else if (action == L"--quit-silent") {
    PostQuitMessage(0);
  } else if (action == L"--quit") {
    RequestQuit();
  } else if (action == L"--focus") {
    // Second-launch focus: 走统一的 OpenSettings() 以清除 Win+D 恢复队列并防止分区盖住设置窗。
    OpenSettings();
  }
}

bool App::EntryAnchorRect(RECT* anchor) {
  if (pet_visible_ && pet_.Hwnd() && IsWindowVisible(pet_.Hwnd()) &&
      GetWindowRect(pet_.Hwnd(), anchor)) {
    RECT pages_rc{};
    if (pet_.PagesHwnd() && IsWindowVisible(pet_.PagesHwnd()) &&
        GetWindowRect(pet_.PagesHwnd(), &pages_rc)) {
      UnionRect(anchor, anchor, &pages_rc);
    }
    return true;
  }
  if (dynamic_island_.Hwnd() && IsWindowVisible(dynamic_island_.Hwnd())) {
    // Visual rect, not the window rect: the island window carries
    // shadow margins, anchoring to them offsets placed windows.
    *anchor = dynamic_island_.VisualRect();
    return true;
  }
  POINT cur{};
  if (GetCursorPos(&cur)) {
    *anchor = {cur.x, cur.y, cur.x, cur.y};
    return true;
  }
  return false;
}

void App::OpenSearch() {
  SearchWindow::Options opt;
  opt.desktop = prefs_.search_desktop;
  opt.documents = prefs_.search_documents;
  opt.downloads = prefs_.search_downloads;
  opt.all_drives = prefs_.search_all_drives;
  opt.max_results = prefs_.search_max_results;
  opt.max_depth = prefs_.search_max_depth;
  opt.include_open_folders = prefs_.search_include_open_folders;
  opt.include_hidden = prefs_.search_include_hidden;
  opt.threads = prefs_.search_threads;
  search_.SetOptions(opt);
  search_.Show();
}
void App::TogglePeek() {
  if (!peek_active_ && (fences_hidden_ || icons_visible_intent_)) {
    return;
  }
  peek_active_ = !peek_active_;
  if (peek_active_) {
    // Peek：仅提升到普通窗口顶层（HWND_TOP，绝不使用 HWND_TOPMOST 争抢任务栏层级）。
    auto raise_peek = [](HWND hwnd) {
      if (!hwnd || !IsWindow(hwnd)) {
        return;
      }
      DetachOverlayFromDesktop(hwnd);
      SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    };
    // 先提 PublicHost，再提分区，保持分区始终在公共浮层之上（与桌面层 Z-Order 一致）。
    if (public_visible_ && public_host_.Hwnd() && public_host_.HasItems()) {
      raise_peek(public_host_.Hwnd());
      public_host_.RefreshLayer();
    }
    for (auto& fence : fences_) {
      if (!fence || !fence->Hwnd() ||
          !fence->VisibleOnPage(current_page_)) {
        continue;
      }
      // Tabbed fences: only the active member occupies the group's seat, so
      // raising every member would stack hidden tabs on top of each other.
      if (!fence->TabGroup().empty() && !fence->TabActive()) {
        continue;
      }
      raise_peek(fence->Hwnd());
      fence->RefreshLayer();
    }
    if (dock_visible_ && dock_.Hwnd() && dock_.HasItems()) {
      raise_peek(dock_.Hwnd());
    }
  } else {
    // 退出 Peek 时强制剥离置顶态并重新落座桌面层，避免 apps_quiet 时卡死在应用之上。
    auto clear_topmost = [](HWND hwnd) {
      if (hwnd && IsWindow(hwnd)) {
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      }
    };
    for (auto& fence : fences_) {
      if (fence && fence->Hwnd()) {
        clear_topmost(fence->Hwnd());
      }
    }
    clear_topmost(public_host_.Hwnd());
    clear_topmost(dock_.Hwnd());
    SeatAllFencesUnderApps();
    ApplyPageVisibility();
  }
}

void App::EnsureFencesVisible() {
  prefs_.show_fences = true;
  prefs_.double_click_hide = false;
  const bool was_hidden = fences_hidden_;
  fences_hidden_ = false;
  if (was_hidden) {
    SavePrefsChecked();
    RefreshDesktopIcons();
    ApplyPageVisibility();
    PushExtensionSettings();
  }
}

void App::ToggleFencesVisible() {
  // Kept for call sites / tray legacy ids; product no longer hides fences.
  EnsureFencesVisible();
}

void App::ToggleAllFencesCollapsed() {
  bool any_expanded = false;
  for (const auto& fence : fences_) {
    if (!fence || !fence->VisibleOnPage(current_page_) || !fence->Hwnd() ||
        !fence->IsCollapsible()) {
      continue;
    }
    if (!fence->IsCollapsed()) {
      any_expanded = true;
      break;
    }
  }
  // If everything is collapsed (or nothing is collapsible) → expand all;
  // otherwise collapse all. Matches the "toggle" expectation of a single
  // toolbar/tray action.
  for (auto& fence : fences_) {
    if (!fence || !fence->VisibleOnPage(current_page_) || !fence->Hwnd() ||
        !fence->IsCollapsible()) {
      continue;
    }
    fence->SetCollapsed(any_expanded, /*persist=*/true);
  }
  SchedulePersistLayouts();
}

void App::SaveLayoutSnapshot() {
  AppState state;
  state.current_page = current_page_;
  state.page_names = page_names_;
  // Page locks are part of "the layout" — without this the snapshot restored
  // every user-locked page as unlocked.
  state.page_locked = page_locked_;
  state.dock_visible = dock_visible_;
  state.pet_visible = pet_visible_;
  for (const auto& f : fences_) {
    if (f) {
      state.fences.push_back(f->CurrentLayout());
    }
  }
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t name[64];
  swprintf_s(name, L"snap_%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  bool overwrite = false;
  if (SnapshotNameExists(name)) {
    const std::wstring ask =
        std::wstring(L"已存在同名快照「") + name +
        L"」，确定覆盖它吗？\n取消则不保存本次快照。";
    if (!MistConfirm(settings_.Hwnd(), L"保存快照", ask.c_str(),
                     MistMsgTone::Warn)) {
      ShowToast(Tr("toast_snapshot_save_cancelled"));
      return;
    }
    overwrite = true;
  }
  if (SaveSnapshotWithIcons(state, name, overwrite)) {
    ShowToast(TrFmt("toast_snapshot_saved", name));
    PushExtensionSettings();
  } else {
    ShowToast(Tr("toast_snapshot_save_failed"));
  }
}

void App::RestoreLayoutSnapshot() {
  PersistLayouts();  // 让恢复时的「恢复前」备份包含最新内存布局
  AppState state;
  std::wstring applied_path;
  if (!ManageSnapshotsDialog(settings_.Hwnd(), &state, &applied_path)) {
    return;
  }
  // A snapshot carries its own Dock visibility — apply it, don't let the live
  // preference silently win (that made "restore layout" not restore).
  ReloadFencesFromState(state, /*heal_geometry=*/false,
                        /*apply_dock_visibility=*/true);
  if (!applied_path.empty()) {
    RestoreSnapshotShellIcons(applied_path);
  }
  ShowToast(Tr("toast_snapshot_restored"));
}

void App::ReloadFencesFromState(const AppState& state, bool heal_geometry,
                                bool apply_dock_visibility) {
  // Fence objects are recreated below; cached membership must not be
  // mistaken for what the new (empty) fences display.
  InvalidateDesktopApplyCaches();
  for (auto& f : fences_) {
    if (f) {
      f->Destroy();
    }
  }
  fences_.clear();
  current_page_ = state.current_page;
  page_names_ = state.page_names;
  page_locked_ = state.page_locked;
  NormalizePageNames(&page_names_);
  // Layout load / display-change keep the live Dock preference; a snapshot
  // restore applies the Dock state captured in the snapshot. The single
  // dock_.SetVisible() at the end of this function consumes the value.
  if (apply_dock_visibility) {
    dock_visible_ = state.dock_visible;
  } else {
    dock_visible_ = prefs_.dock_visible;
  }
  pet_visible_ = state.pet_visible;
  // Snapshot / layout file may have rewritten pins.json — reload or the UI
  // keeps the pre-apply pin map and looks unchanged. Same for float seats.
  pins_ = LoadPins();
  float_placements_ = LoadFloatPlacements();
  AppState healed = state;
  if (heal_geometry) {
    HealFenceLayouts(&healed.fences);
  }
  for (const auto& layout : healed.fences) {
    SpawnFence(layout);
  }
  PersistLayouts();
  SyncPageChrome();
  RefreshDesktopIcons();
  RefreshSettingsList();
  SyncFenceTabGroups();
  ApplyPageVisibility();
  dock_.SetVisible(!icons_visible_intent_ && dock_visible_);
  // Display converge / snapshot restore: re-seat the edge-anchored
  // Dock and pull the pet inside an existing work area (its monitor
  // may be the one that vanished).
  dock_.RelayoutForDpi();
  dynamic_island_.SetVisible(IslandShouldShow());
  pet_.SetVisible(!icons_visible_intent_ && pet_visible_);
  pet_.ClampToWorkArea();
  NudgePetClearOfFences(pet_, fences_, current_page_);
}

void App::HealLayoutsNow(bool toast) {
  std::vector<FenceWindow*> targets;
  std::vector<FenceLayout> layouts;
  targets.reserve(fences_.size());
  layouts.reserve(fences_.size());
  for (auto& f : fences_) {
    if (f) {
      targets.push_back(f.get());
      layouts.push_back(f->CurrentLayout());
    }
  }
  // Explicit repair only: proportion restore + off-screen clamp.
  int n = RestoreSystemFenceProportions(&layouts);
  n += HealFenceLayouts(&layouts);
  if (n <= 0) {
    if (toast) {
      ShowToast(Tr("toast_layout_ok"));
    }
    return;
  }
  for (size_t i = 0; i < targets.size(); ++i) {
    FenceWindow* fw = targets[i];
    const int home = layouts[i].page;
    const FencePageGeometry home_geo = FenceGeometryForPage(layouts[i], home);
    fw->SetPageGeometry(home, home_geo);
    if (fw->OnPage(current_page_)) {
      const FencePageGeometry cur_geo =
          FenceGeometryForPage(layouts[i], current_page_);
      fw->SetPageGeometry(current_page_, cur_geo);
      fw->ApplyPageGeometry(cur_geo, /*present=*/true);
      fw->AttachToDesktopLayer();
    }
  }
  PersistLayouts();
  if (toast) {
    ShowToast(TrFmt("toast_fences_repaired", std::to_wstring(n)));
  }
}

void App::OnDisplayTopologyMaybeChanged() {
  if (session_locked_) {
    return;
  }
  // Called from the 2s watch tick. WM_DISPLAYCHANGE converges real changes
  // right away, so only recompute the full fingerprint (monitor enum + per-
  // monitor DC caps) when the throttle interval has elapsed.
  const ULONGLONG now_ms = GetTickCount64();
  if (now_ms - display_check_last_ms_ < kDisplayFingerprintIntervalMs) {
    return;
  }
  display_check_last_ms_ = now_ms;
  const std::string fp = DisplayFingerprint();
  if (FingerprintIsTransient(fp) || fp == display_fp_) {
    return;
  }
  // Python: persist current geometry under the old fingerprint before switch.
  PersistLayouts();
  display_fp_ = fp;
  display_work_ = PrimaryWorkArea();
  AppState state = LoadAppState();
  HealFenceLayouts(&state.fences);
  ReloadFencesFromState(state);
  ShowToast(Tr("toast_display_restored"));
}

void App::ConvergeDisplayChange() {
  if (session_locked_) {
    return;
  }
  // Persist already ran under the outgoing fingerprint (display_fp_). Load /
  // heal restore via per-monitor donor ratios — not primary sx/sy.
  PrepareDestinationProfileForDisplayChange(display_work_, PrimaryWorkArea());
  ReloadFencesFromState(LoadAppState());
  display_work_ = PrimaryWorkArea();
  display_fp_ = DisplayFingerprint();
  ShowToast(Tr("toast_display_restored"));
}

void App::OnDisplayChangeTimerFired() {
  if (session_locked_) {
    return;
  }
  InvalidateDisplayGeomCache();
  const std::string fp = DisplayFingerprint();
  const bool stage2 = (display_change_stage_ == 2);
  if (FingerprintIsTransient(fp) || (!stage2 && fp == display_fp_)) {
    display_change_stage_ = 0;
    return;
  }
  const int old_count = CountMonitorsInFingerprint(display_fp_);
  const int new_count = static_cast<int>(EnumMonitors().size());
  if (!stage2) {
    PersistLayouts();
    display_fp_ = fp;
  }
  ConvergeDisplayChange();
  LogLine(L"[display] converge display change finished (mon %d->%d, stage %d)",
          old_count, new_count, display_change_stage_);
  if (new_count < old_count && display_change_stage_ == 1) {
    // Removal: two-stage converge (second converge 1000ms later) so taskbar settles
    display_change_stage_ = 2;
    display_change_timer_ =
        SetTimer(message_hwnd_, kTimerDisplayChange, 1000, nullptr);
  } else {
    display_change_stage_ = 0;
  }
}

bool App::PageLockedForFences(int page) const {
  // User-toggled lock only. Pages 0/1 are locked for PAGE delete
  // but still allow fence create (page_bar / Python P0-11).
  if (page < 2 || page >= static_cast<int>(page_locked_.size())) {
    return false;
  }
  return page_locked_[static_cast<size_t>(page)];
}

void App::TogglePageLock(int page) {
  // System pages 0/1 cannot be unlocked (persisted as always locked).
  if (page < 2 || page >= static_cast<int>(page_names_.size())) {
    return;
  }
  if (static_cast<int>(page_locked_.size()) <= page) {
    page_locked_.resize(static_cast<size_t>(page) + 1, false);
  }
  page_locked_[static_cast<size_t>(page)] = !page_locked_[static_cast<size_t>(page)];
  PersistLayouts();
  SyncPageChrome();
  ShowToast(Tr(page_locked_[static_cast<size_t>(page)]
                   ? "toast_page_locked"
                   : "toast_page_unlocked"));
}

void App::RebuildPublicItems(const std::vector<DesktopItem>* pre_scanned) {
  // Floats = desktop items NOT pinned to any fence (Fences-class loose icons).
  // enable_public_desktop ON  → shared across pages unless placement.page_local.
  // enable_public_desktop OFF → always page-local (placement.page == current).
  // 「移动到分页」sets page_local so the icon leaves other pages.
  // Own when we scan here — SaveFloat / SetItems must not leave a Ref dangling
  // if anything refreshes the 2.5s scan cache underneath.
  std::vector<DesktopItem> owned;
  const std::vector<DesktopItem>* items_ptr = pre_scanned;
  if (!items_ptr) {
    owned = ScanDesktopItems();
    items_ptr = &owned;
  }
  const std::vector<DesktopItem>& items = *items_ptr;
  bool placements_dirty = false;
  const bool shared = prefs_.enable_public_desktop;
  // Heal ghosts: OLE post-drag used to write float rows back after SetPin.
  // float map keys are NormalizePinKey'd; path-empty rows use the key itself.
  for (auto it = float_placements_.begin(); it != float_placements_.end();) {
    bool pinned = false;
    if (it->second.path.empty()) {
      const auto pit = pins_.find(it->first);
      pinned = pit != pins_.end() && !pit->second.empty();
    } else {
      const auto* pin = FindPin(pins_, it->second.path);
      pinned = pin && !pin->empty();
    }
    if (pinned) {
      it = float_placements_.erase(it);
      placements_dirty = true;
    } else {
      ++it;
    }
  }
  // Decorate once so sort does not re-NormalizePinKey on every comparison.
  struct PubEntry {
    DesktopItem item;
    bool has_pos = false;
    double rx = 0;
    double ry = 0;
  };
  std::vector<PubEntry> entries;
  entries.reserve(items.size());
  for (const auto& it : items) {
    const std::wstring key = NormalizePinKey(it.path);
    auto pit = pins_.find(key);
    // Match RefreshDesktopIcons: empty fence id is not a live pin.
    if (pit != pins_.end() && !pit->second.empty()) {
      continue;
    }
    auto fit = float_placements_.find(key);
    if (fit == float_placements_.end()) {
      FloatPlacement fp;
      fp.path = it.path;
      fp.page = current_page_;
      fp.has_pos = false;
      fp.page_local = false;  // new loose icons stay shared when public on
      float_placements_[key] = fp;
      placements_dirty = true;
      entries.push_back({it, false, 0, 0});
      continue;
    }
    const bool page_bound = !shared || fit->second.page_local;
    if (page_bound && fit->second.page != current_page_) {
      continue;
    }
    entries.push_back(
        {it, fit->second.has_pos, fit->second.rx, fit->second.ry});
  }
  if (placements_dirty) {
    SaveFloatPlacements(float_placements_);
  }
  // Prefer saved positions (top-left first) then name for unplaced items.
  std::sort(entries.begin(), entries.end(),
            [](const PubEntry& a, const PubEntry& b) {
              if (a.has_pos != b.has_pos) {
                return a.has_pos && !b.has_pos;
              }
              if (a.has_pos && b.has_pos) {
                if (a.ry != b.ry) {
                  return a.ry < b.ry;
                }
                if (a.rx != b.rx) {
                  return a.rx < b.rx;
                }
              }
              return _wcsicmp(a.item.name.c_str(), b.item.name.c_str()) < 0;
            });
  std::vector<DesktopItem> pub;
  pub.reserve(entries.size());
  for (auto& e : entries) {
    pub.push_back(std::move(e.item));
  }
  std::vector<RECT> blocked;
  blocked.reserve(fences_.size() + 4);
  constexpr int kFencePad = 12;
  auto push_hwnd_block = [&](HWND hwnd, int pad) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
      return;
    }
    RECT r{};
    if (!GetWindowRect(hwnd, &r) || r.right <= r.left || r.bottom <= r.top) {
      return;
    }
    if (pad) {
      InflateRect(&r, pad, pad);
    }
    blocked.push_back(r);
  };
  if (!fences_hidden_) {
    for (auto& f : fences_) {
      if (!f || !f->VisibleOnPage(current_page_)) {
        continue;
      }
      RECT r{};
      bool got = false;
      if (f->Hwnd() && IsWindow(f->Hwnd()) && GetWindowRect(f->Hwnd(), &r) &&
          r.right > r.left && r.bottom > r.top) {
        got = true;
      }
      if (!got) {
        const FencePageGeometry geo = f->GeometryForPage(current_page_);
        if (geo.w > 0 && geo.h > 0) {
          r = {geo.x, geo.y, geo.x + geo.w, geo.y + geo.h};
          got = true;
        }
      }
      if (!got) {
        continue;
      }
      InflateRect(&r, kFencePad, kFencePad);
      blocked.push_back(r);
    }
  }
  // AIGC START
  // Work-area float host must not swallow page bar / dock / pet.
  if (dynamic_island_.Hwnd() && IsWindowVisible(dynamic_island_.Hwnd())) {
    push_hwnd_block(dynamic_island_.Hwnd(), 4);
  }
  if (pet_visible_ && pet_.Hwnd()) {
    push_hwnd_block(pet_.Hwnd(), 4);
    if (pet_.PagesHwnd()) {
      push_hwnd_block(pet_.PagesHwnd(), 4);
    }
  }
  if (dock_visible_) {
    push_hwnd_block(dock_.Hwnd(), 4);
  }
  // AIGC END
  const bool no_floats = pub.empty();
  // Incremental apply: identical float list + blocked rects + placement
  // fingerprint (placements, page, sharing, zoom, display topology)
  // means SetPlacements/SetBlockedRects/SetItems would rebuild the
  // same slots — skip them, keep only the visibility sync. Any path
  // that mutates the host outside this function invalidates the cache
  // (ReflowPublicFloats, the icons-visible clear in the refresh body).
  uint64_t fp = desktop_refresh::kFnvSeed;
  fp = desktop_refresh::MixInt(fp, current_page_);
  fp = desktop_refresh::MixInt(fp, shared ? 1 : 0);
  fp = desktop_refresh::MixInt(fp, public_visible_ ? 1 : 0);
  fp = desktop_refresh::MixInt(fp, prefs_.public_icon_zoom);
  {
    const IconGridMetrics grid = QueryIconGridMetrics();
    fp = desktop_refresh::MixInt(fp, grid.cell_w);
    fp = desktop_refresh::MixInt(fp, grid.cell_h);
    fp = desktop_refresh::MixInt(fp, grid.icon_size);
    fp = desktop_refresh::MixInt(fp, grid.caption_lines);
  }
  fp = desktop_refresh::MixBytes(fp, display_fp_.data(), display_fp_.size());
  fp = desktop_refresh::MixInt(
      fp, static_cast<long long>(float_placements_.size()));
  for (const auto& kv : float_placements_) {
    fp = desktop_refresh::MixWide(fp, kv.first);
    fp = desktop_refresh::MixWide(fp, kv.second.path);
    fp = desktop_refresh::MixInt(fp, kv.second.page);
    fp = desktop_refresh::MixInt(fp, kv.second.has_pos ? 1 : 0);
    fp = desktop_refresh::MixInt(fp, kv.second.page_local ? 1 : 0);
    fp = desktop_refresh::MixInt(fp, kv.second.ox);
    fp = desktop_refresh::MixInt(fp, kv.second.oy);
    fp = desktop_refresh::MixInt(fp, kv.second.has_origin ? 1 : 0);
    fp = desktop_refresh::MixBytes(fp, &kv.second.rx, sizeof(kv.second.rx));
    fp = desktop_refresh::MixBytes(fp, &kv.second.ry, sizeof(kv.second.ry));
  }
  bool same = public_apply_cache_valid_ && fp == last_public_fp_ &&
              blocked.size() == last_public_blocked_.size() &&
              pub.size() == last_public_items_.size();
  for (size_t i = 0; same && i < blocked.size(); ++i) {
    same = EqualRect(&blocked[i], &last_public_blocked_[i]) != FALSE;
  }
  for (size_t i = 0; same && i < pub.size(); ++i) {
    same = last_public_items_[i].is_link == pub[i].is_link &&
           last_public_items_[i].name == pub[i].name &&
           !iconfp::ProvesChange(last_public_items_[i].icon_fingerprint,
                                 pub[i].icon_fingerprint) &&
           desktop_refresh::PathIdentityEqual(last_public_items_[i].path,
                                              pub[i].path);
  }
  if (!same) {
    last_public_items_ = pub;
    last_public_blocked_ = blocked;
    last_public_fp_ = fp;
    public_apply_cache_valid_ = true;
    public_host_.SetCurrentPage(current_page_);
    public_host_.SetPlacements(float_placements_);
    public_host_.SetBlockedRects(std::move(blocked));
    public_host_.SetItems(std::move(pub));
  }
  if (no_floats) {
    public_host_.Hide();
  } else if (public_visible_) {
    public_host_.Show();
  }
}

void App::PushHotkeyState() {
  // Hidden/never-opened settings: the full BuildStateJson + ExecuteScript push
  // would be built and thrown away (PushState only sets push_pending_ when no
  // WebView). Mark dirty and flush on Show()/OnReady instead.
  // 隐藏挂起同样只置 dirty（C-P1-1）：IsWebReady 在打开过一次后
  // 恒真，旧守卫挡不住隐藏推送唤醒挂起页。Show 时 OnShown flush。
  if (!settings_.IsWebReady() || !settings_.IsOpen()) {
    settings_hotkey_dirty_ = true;
    return;
  }
  settings_hotkey_dirty_ = false;
  std::vector<SettingsWindow::HotkeyRow> rows;
  rows.reserve(hotkeys_.size());
  // Settings must show what is actually in effect (live_hotkeys_), not
  // just the saved preference: a preferred chord occupied by another
  // program either falls back to a runtime chord or does not fire at
  // all, and showing the preference claimed otherwise. Before the first
  // registration live_hotkeys_ is empty — fall back to the preference.
  const bool have_live = live_hotkeys_.size() == hotkeys_.size();
  for (size_t i = 0; i < hotkeys_.size(); ++i) {
    const HotkeyDef& k = hotkeys_[i];
    SettingsWindow::HotkeyRow row;
    row.id = WidenUtf8(k.id);
    const std::string tr_key = std::string("hk_") + k.id;
    const std::wstring tr = Tr(tr_key.c_str());
    row.label = (!tr.empty() && tr != WidenUtf8(tr_key)) ? tr : k.label;
    row.preferred = FormatHotkey(k.modifiers, k.vk);
    row.chord = row.preferred;
    if (have_live && k.vk != 0) {
      const HotkeyDef& live = live_hotkeys_[i];
      row.chord = FormatHotkey(live.modifiers, live.vk);
      if (live.vk == 0) {
        row.status = L"conflict";  // preferred occupied, nothing fires
      } else if (live.modifiers != k.modifiers || live.vk != k.vk) {
        row.status = L"fallback";  // runtime chord differs from pref
      }
    }
    rows.push_back(std::move(row));
  }
  settings_.SetHotkeyRows(rows);
}

void App::ApplyUiLanguage() {
  ToggleLanguage();
  const char* lang = CurrentLang();
  (void)lang;
  ShowToast(Tr("toast_language_set"));
  PushHotkeyState();
  PushExtensionSettings();
}

void App::PushExtensionSettings() {
  // Hot path guard: callers push on every style/tab/toggle change even while
  // the settings window has never been opened. Building ExtState enumerates
  // audio capture devices (COM), rebuilds snapshot cards (GDI+ PNG encode +
  // base64), reads whitelist/page_folders and serializes the whole state JSON
  // — all to be dropped by PushState when no WebView is ready. Mark dirty;
  // Show()/OnReady flushes the real state.
  if (!settings_.IsWebReady() || !settings_.IsOpen()) {
    // 隐藏时不构建 ExtState（枚举音频设备/快照卡编码等），只置
    // dirty，Show 时 OnShown flush 最新状态（C-P1-1）。
    settings_ext_dirty_ = true;
    return;
  }
  settings_ext_dirty_ = false;
  SettingsWindow::ExtState ext;
  ext.notepad_enabled = prefs_.notepad_enabled;
  ext.elevate_hotkey_helper = prefs_.elevate_hotkey_helper;
  ext.record_enabled = prefs_.record_enabled;
  ext.record_on_bar = prefs_.record_enabled && prefs_.record_on_bar;
  ext.calculator_enabled = prefs_.calculator_enabled;
  ext.calculator_on_bar =
      prefs_.calculator_enabled && prefs_.calculator_on_bar;
  ext.screenshot_max_pins = prefs_.screenshot_max_pins;
  ext.record_quality = prefs_.record_quality;
  ext.notepad_folder = prefs_.notepad_folder;
  ext.record_dir = prefs_.record_output_dir;
  const auto audio_mics = ListAudioCaptureDevices();
  std::wstring norm_mic = NormalizeRecordMic(prefs_.record_mic);
  if (norm_mic.empty() && !audio_mics.empty()) {
    norm_mic = audio_mics.front();
    prefs_.record_mic = norm_mic;
    SavePrefsChecked();
  }
  ext.record_mic = norm_mic;
  ext.record_mics = audio_mics;
  // Always show install-dir defaults in placeholders (not a corrupt override).
  ext.notepad_folder_default = JoinPath(ExeDir(), L"笔记");
  ext.record_dir_default = JoinPath(ExeDir(), L"录屏");
  // 扩展卡摘要探针（F2-11）：有效目录实际存在才显示路径；
  // DeskNote 快捷方式按 SyncDeskNoteShortcuts 的落点实探。
  {
    auto dir_exists = [](const std::wstring& path) {
      const DWORD attrs = GetFileAttributesW(path.c_str());
      return attrs != INVALID_FILE_ATTRIBUTES &&
             (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    };
    auto file_exists = [](const std::wstring& path) {
      return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    ext.notepad_folder_exists = dir_exists(
        ext.notepad_folder.empty() ? ext.notepad_folder_default
                                   : ext.notepad_folder);
    ext.record_dir_exists = dir_exists(ext.record_dir.empty()
                                           ? ext.record_dir_default
                                           : ext.record_dir);
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &raw)) &&
        raw) {
      ext.desknote_shortcut_desktop =
          file_exists(JoinPath(raw, L"DeskNote.lnk"));
      CoTaskMemFree(raw);
      raw = nullptr;
    }
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &raw)) &&
        raw) {
      ext.desknote_shortcut_start_menu = file_exists(
          JoinPath(JoinPath(raw, L"DeskTidy"), L"DeskNote.lnk"));
      CoTaskMemFree(raw);
    }
  }
  ext.page_folders.clear();
  for (const auto& f : LoadPageFolders()) {
    SettingsWindow::ExtState::PageFolder row;
    row.name = f.name;
    row.path = f.path;
    ext.page_folders.push_back(std::move(row));
  }
  ext.whitelist = LoadWhitelist();
  ext.search_desktop = prefs_.search_desktop;
  ext.search_documents = prefs_.search_documents;
  ext.search_downloads = prefs_.search_downloads;
  ext.search_all_drives = prefs_.search_all_drives;
  ext.search_include_open_folders = prefs_.search_include_open_folders;
  ext.search_include_hidden = prefs_.search_include_hidden;
  ext.search_max_results = prefs_.search_max_results;
  ext.search_max_depth = prefs_.search_max_depth;
  ext.search_threads = prefs_.search_threads;
  ext.pet_show_bubbles = pet_.ShowPageBubbles();
  ext.pet_size_scale = pet_.SizeScale();
  ext.pet_character = pet_.Character();
  ext.pet_characters = pet_.Characters();
  ext.dock_edge = prefs_.dock_edge;
  ext.dock_opacity = prefs_.dock_opacity;
  ext.dock_items = prefs_.dock_items;
  ext.exclude_patterns = prefs_.exclude_patterns.empty()
                             ? std::vector<std::wstring>{L"desktop.ini",
                                                         L"DeskTidy"}
                             : prefs_.exclude_patterns;
  ext.desktop_right_click_menu = prefs_.desktop_right_click_menu;
  ext.show_fences = prefs_.show_fences;
  ext.double_click_hide = prefs_.double_click_hide;
  ext.enable_public_desktop = prefs_.enable_public_desktop;
  ext.show_page_indicator = prefs_.show_page_indicator;
  ext.balanced_game_mode = prefs_.balanced_game_mode;
  ext.glass_radius_override = prefs_.glass_radius_override;
  ext.glass_opacity_pct = prefs_.glass_opacity_pct;
  ext.glass_specular_pct = prefs_.glass_specular_pct;
  ext.clock_widget_enabled = false;  // 时钟挂件已移除，恒关
  ext.totp_widget_enabled = prefs_.totp_widget_enabled;
  ext.ssh_terminal_enabled = prefs_.ssh_terminal_enabled;
  ext.totp_account_login =
      VaultHttpLoggedIn() ? VaultHttpSessionLogin() : L"";
  ext.is_admin = VaultHttpLoggedIn() && VaultHttpSessionIsAdmin();
  ext.totp_account_unlocked = VaultHttpHasMasterKey();
  ext.dynamic_island_enabled = prefs_.dynamic_island_enabled;
  ext.page_display_mode = prefs_.page_display_mode == "edge" ? "edge" : "pet";
  ext.lang = CurrentLang() ? CurrentLang() : "zh";
  ext.app_version = NativeDisplayVersion();
  // Normalise so a stored retired id (mica/slate/cream) reaches the
  // settings page as its mapped successor (cloud/obsidian/cloud).
  ext.theme_id = NormalizeFenceStyleId(
      prefs_.theme_id.empty() ? "obsidian" : prefs_.theme_id);
  // Normalise so a stored pre-2026-12 id (aurora/midnight/rose) reaches the
  // settings page as its mapped successor instead of a value with no option.
  ext.page_bar_style = NormalizeFenceStyleId(
      prefs_.page_bar_style.empty() ? "navy" : prefs_.page_bar_style);
  ext.ui_theme = NormalizeUiTheme(prefs_.ui_theme);
  ext.themes.clear();
  for (const auto* s : AllFenceStyles()) {
    if (!s) {
      continue;
    }
    SettingsWindow::ExtState::ThemeOption opt;
    opt.id = s->id;
    opt.name = s->name;
    auto hex = [](COLORREF c) {
      wchar_t buf[8] = {};
      swprintf_s(buf, L"#%02X%02X%02X", GetRValue(c), GetGValue(c),
                 GetBValue(c));
      return std::wstring(buf);
    };
    opt.bg = hex(s->background);
    opt.bg_top = hex(s->bg_top);
    opt.bg_mid = hex(s->bg_mid);
    opt.mid_pos = s->mid_pos;
    opt.accent = hex(s->accent);
    opt.text = hex(s->title);
    auto rgba = [](DWORD argb) {
      wchar_t buf[40] = {};
      swprintf_s(buf, L"rgba(%u,%u,%u,%.3f)",
                 static_cast<unsigned>((argb >> 16) & 0xFF),
                 static_cast<unsigned>((argb >> 8) & 0xFF),
                 static_cast<unsigned>(argb & 0xFF),
                 static_cast<double>((argb >> 24) & 0xFF) / 255.0);
      return std::wstring(buf);
    };
    opt.plate = rgba(s->plate);
    opt.plate_edge = rgba(s->plate_edge);
    opt.plate_radius = s->plate_radius;
    opt.alpha = static_cast<int>(s->alpha);
    opt.alpha_top = s->alpha_top;
    opt.alpha_mid = s->alpha_mid;
    opt.alpha_bottom = s->alpha_bottom;
    opt.radius = s->radius;
    opt.tab_radius = s->tab_radius;
    opt.light = s->light;
    opt.texture = static_cast<int>(s->texture);
    opt.texture_alpha = s->texture_alpha;
    opt.sheen = static_cast<int>(s->sheen);
    opt.sheen_color = rgba(s->sheen_color);
    opt.edge = static_cast<int>(s->edge);
    opt.edge_color = rgba(s->edge_color);
    opt.decor = static_cast<int>(s->decor);
    opt.decor_color = rgba(s->decor_color);
    opt.title_dot = static_cast<int>(s->title_dot);
    opt.ornament = static_cast<int>(s->ornament);
    opt.ornament_id = s->ornament_id ? s->ornament_id : "";
    opt.island_alpha = s->island_alpha;
    opt.dock_alpha = s->dock_alpha;
    opt.bubble_alpha = s->bubble_alpha;
    opt.shadow_blur = s->shadow_blur;
    opt.shadow_dy = s->shadow_dy;
    ext.themes.push_back(std::move(opt));
  }
  ext.ui_themes.clear();
  for (const auto& t : AllUiThemes()) {
    SettingsWindow::ExtState::ThemeOption opt;
    opt.id = t.id;
    opt.name = t.name_zh;
    ext.ui_themes.push_back(std::move(opt));
  }
  ext.fence_cards.clear();
  for (size_t i = 0; i < fences_.size(); ++i) {
    FenceWindow* f = fences_[i].get();
    if (!f) {
      continue;
    }
    SettingsWindow::ExtState::FenceCard card;
    card.index = static_cast<int>(i);
    card.title = f->Title();
    card.page = f->Page();
    card.pages = f->Pages();
    if (card.pages.empty()) {
      card.pages.push_back(card.page);
    }
    card.style_id = f->StyleId();
    card.organize_kinds = f->OrganizeKinds();
    card.system_fence = f->Id().rfind("system_", 0) == 0;
    card.position_locked = f->IsPositionLocked();
    card.content_locked = f->IsContentLocked();
    card.label_lines = f->LabelLines();
    card.show_labels = f->ShowLabels();
    card.cell_scale = f->CellScale();
    card.sort_by = f->SortBy();
    card.sort_desc = f->SortDescending();
    card.radius = f->RadiusOverride();
    card.show_title = f->ShowTitle();
    card.fade_on_idle = f->FadeOnIdle();
    card.visible = f->VisibleOnPage(f->Page());
    card.has_custom_colors = f->HasCustomColors();
    if (card.has_custom_colors) {
      auto hex = [](COLORREF c) {
        wchar_t buf[8] = {};
        swprintf_s(buf, L"#%02X%02X%02X", GetRValue(c), GetGValue(c),
                   GetBValue(c));
        return std::wstring(buf);
      };
      card.custom_bg = hex(f->CustomBg());
      card.custom_accent = hex(f->CustomAccent());
    }
    int alpha = f->Opacity();
    if (alpha < 0) {
      const FenceStylePreset* st = FenceStyleById(f->StyleId());
      alpha = st ? static_cast<int>(st->alpha) : 180;
    }
    card.opacity_pct = (alpha * 100 + 127) / 255;
    if (card.opacity_pct < 35) {
      card.opacity_pct = 35;
    }
    if (card.opacity_pct > 100) {
      card.opacity_pct = 100;
    }
    ext.fence_cards.push_back(std::move(card));
  }
  ext.page_locked = page_locked_;
  if (ext.page_locked.size() < page_names_.size()) {
    ext.page_locked.resize(page_names_.size(), false);
  }
  ext.snapshots.clear();
  const auto snapshots = ListSnapshots();
  // Each thumbnail is an icon extract + GDI+ PNG encode + base64 on this (UI)
  // thread. Rendering full cards for every snapshot while the settings window
  // opens used to stall for seconds. Eagerly render only the most recent
  // snapshots at full fidelity; older ones get geometry + meta with
  // placeholders. Rebuilds reuse the mtime-keyed card cache in snapshot.cpp,
  // so re-opening the window does not re-encode anything unchanged.
  constexpr size_t kFullCards = 6;   // newest N: full thumb budget
  constexpr size_t kEagerCards = 8;  // next M: thinned thumb budget
  std::vector<std::pair<ULONGLONG, size_t>> order;
  order.reserve(snapshots.size());
  for (size_t i = 0; i < snapshots.size(); ++i) {
    order.emplace_back(SnapshotMtimeQuad(snapshots[i].path), i);
  }
  std::stable_sort(order.begin(), order.end(),
                   [](const auto& a, const auto& b) {
                     return a.first > b.first;  // newest first
                   });
  std::vector<size_t> render_order;
  render_order.reserve(order.size());
  for (const auto& kv : order) {
    render_order.push_back(kv.second);
  }
  const size_t eager = (std::min)(kEagerCards, render_order.size());
  for (size_t n = 0; n < render_order.size(); ++n) {
    const SnapshotInfo& s = snapshots[render_order[n]];
    SnapshotCardOptions opts;
    if (n >= eager) {
      // Older than the eager window: geometry/meta only (placeholders).
      opts.render_thumbs = false;
    } else if (n >= kFullCards) {
      // Thinned budget for the tail so a long list stays responsive.
      opts.max_pin_thumbs = 6;
      opts.max_free_thumbs = 8;
    }
    const SnapshotCardData data = BuildSnapshotCardCached(s, opts);
    SettingsWindow::ExtState::SnapCard card;
    card.name = data.name;
    card.meta = data.meta;
    card.focus_page = data.focus_page;
    card.work_w = data.work_w;
    card.work_h = data.work_h;
    card.page_names = data.page_names;
    card.preview.reserve(data.boxes.size());
    for (const auto& b : data.boxes) {
      SettingsWindow::ExtState::SnapPreviewBox box;
      box.title = b.title;
      box.x = b.x;
      box.y = b.y;
      box.w = b.w;
      box.h = b.h;
      box.page = b.page;
      box.style_id = b.style_id;
      box.collapsed = b.collapsed;
      box.icon_count = b.icon_count;
      box.pin_thumbs = b.pin_thumbs;
      card.preview.push_back(std::move(box));
    }
    card.icons.reserve(data.icons.size());
    for (const auto& ic : data.icons) {
      SettingsWindow::ExtState::SnapPreviewIcon out;
      out.x = ic.x;
      out.y = ic.y;
      out.thumb = ic.thumb;
      card.icons.push_back(std::move(out));
    }
    ext.snapshots.push_back(std::move(card));
  }
  // Keep settings WebView page list in sync with live layout (避免仍显示「第 N 页」).
  NormalizePageNames(&page_names_);
  settings_.SetPageNames(page_names_, false);
  settings_.SetCurrentPage(current_page_, false);
  settings_.SetExtensionState(ext);
  settings_.ApplyUiThemeVars(UiThemeCssVars(ext.ui_theme));
  PushHotkeyState();
}

void App::SetFenceStyleAt(int index, const std::wstring& style_id) {
  if (index < 0 || index >= static_cast<int>(fences_.size()) || !fences_[index]) {
    return;
  }
  const std::string id = NormalizeFenceStyleId(NarrowUtf8(style_id));
  fences_[index]->SetStyleId(id);
  PersistLayouts();
  PushExtensionSettings();
  ShowToast(Tr("toast_fence_style_updated"));
}

void App::SetAllFenceStyle(const std::wstring& style_id) {
  const std::string id = NormalizeFenceStyleId(NarrowUtf8(style_id));
  prefs_.theme_id = id;
  // 分页栏样式跟随分区样式主题：切换全局分区样式时一并更新，不再单独配置。
  prefs_.page_bar_style = id;
  SavePrefsChecked();
  for (auto& fence : fences_) {
    if (fence) {
      fence->SetStyleId(id);
    }
  }
  // 页签/Dock/灵动岛一并即时跟随新预设（此前只更新了 page_bar）。
  ApplyChromeTheme();
  PersistLayouts();
  PushExtensionSettings();
  const auto* opt = FenceStyleById(id);
  if (opt) {
    ShowToast(TrFmt("toast_fence_style_applied", opt->name));
  } else {
    ShowToast(Tr("toast_all_fence_style_updated"));
  }
}

void App::SetPageBarStyle(const std::wstring& style_id) {
  const std::string id = NormalizeFenceStyleId(NarrowUtf8(style_id));
  prefs_.page_bar_style = id;
  SavePrefsChecked();
  const auto* opt = FenceStyleById(id);
  if (opt) {
    ShowToast(TrFmt("toast_tab_color_updated_named", opt->name));
  } else {
    ShowToast(Tr("toast_tab_color_updated"));
  }
  PushExtensionSettings();
}

void App::SetFenceOpacityPctAt(int index, int opacity_pct) {
  if (index < 0 || index >= static_cast<int>(fences_.size()) || !fences_[index]) {
    return;
  }
  if (opacity_pct < 35) {
    opacity_pct = 35;
  }
  if (opacity_pct > 100) {
    opacity_pct = 100;
  }
  const int alpha = (opacity_pct * 255 + 50) / 100;
  fences_[index]->SetOpacity(alpha);
  PersistLayouts();
  PushExtensionSettings();
}

void App::SetFenceColorsAt(int index, bool enabled, const std::wstring& bg,
                           const std::wstring& accent) {
  if (index < 0 || index >= static_cast<int>(fences_.size()) ||
      !fences_[index]) {
    return;
  }
  // Colours arrive as "#rrggbb" from the settings page.
  auto parse = [](const std::wstring& s, COLORREF fallback) -> COLORREF {
    if (s.size() != 7 || s[0] != L'#') {
      return fallback;
    }
    auto hex = [&](size_t at) -> int {
      wchar_t buf[3] = {s[at], s[at + 1], 0};
      wchar_t* end = nullptr;
      const long v = wcstol(buf, &end, 16);
      return (end && *end == 0) ? static_cast<int>(v) : -1;
    };
    const int r = hex(1);
    const int g = hex(3);
    const int b = hex(5);
    if (r < 0 || g < 0 || b < 0) {
      return fallback;
    }
    return RGB(r, g, b);
  };
  const FenceStylePreset* preset = FenceStyleById(fences_[index]->StyleId());
  const COLORREF fb = preset ? preset->background : RGB(24, 58, 112);
  const COLORREF fa = preset ? preset->accent : RGB(56, 189, 248);
  fences_[index]->SetCustomColors(enabled, parse(bg, fb), parse(accent, fa));
  PersistLayouts();
  PushExtensionSettings();
  if (enabled) {
    ShowToast(Tr("toast_custom_colors_applied"));
  }
}

bool App::TryConsumeTrayOpen() {
  const DWORD now = GetTickCount();
  if (last_tray_open_tick_ != 0 &&
      (now - last_tray_open_tick_) < kTrayOpenDebounceMs) {
    return false;
  }
  last_tray_open_tick_ = now;
  return true;
}

void App::OpenSettings() {
  // 保持后台纯净打开：立即终止 Win+D 恢复队列与桌面层级重排，确保分区不会盖住设置窗口。
  win_d_restore_deadline_ms_ = 0;
  band_restore_force_ = false;
  if (message_hwnd_ && band_restore_left_ > 0) {
    KillTimer(message_hwnd_, kTimerBandSettle);
    band_restore_left_ = 0;
  }
  band_settle_started_ms_ = 0;
  suppress_band_restore_until_ = GetTickCount64() + 2000;
  // Tray click: show the HWND immediately; fill data on the next timer tick.
  settings_.Show();
  if (settings_.Hwnd()) {
    // 立即将桌面覆盖层归位到设置窗口之下，避免刚从桌面态切换时分区浮在设置窗上方。
    SeatAllFencesUnderApps();
    SetWindowPos(settings_.Hwnd(), HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(settings_.Hwnd());
  }
  if (message_hwnd_) {
    KillTimer(message_hwnd_, kTimerOpenSettingsOrg);
  }
}

void App::OnDesktopBlankDoubleClick() {
  // Double-click hide/show desktop icons removed — keep organized chrome.
}

void App::OnDesktopBlankLeftDown(LPARAM screen_pt) {
  // Defense in depth for the TOTP card: a click that lands on the card
  // itself, or the tail of the click that just opened it, must never be
  // treated as a desktop-blank click. (The hook misclassified card
  // clicks as blank because the card is owned by Progman and its class
  // name broke the DeskTidyNative prefix convention; both are fixed in
  // the hook/widget, this guard keeps any residual race from eating
  // the opening click or a copy-code click.)
  if (totp_widget_.IsVisible()) {
    POINT pt{GET_X_LPARAM(screen_pt), GET_Y_LPARAM(screen_pt)};
    RECT card{};
    if (totp_widget_.RecentlyShown(400) ||
        (totp_widget_.Hwnd() && GetWindowRect(totp_widget_.Hwnd(), &card) &&
         PtInRect(&card, pt))) {
      return;
    }
  }
  // 点击桌面空白处 → 自动收起验证器浮窗（与分区、时钟右键菜单同款习惯）。
  // 只在浮窗可见时处理，避免无谓的重绘。导出进行中不收起：
  // 确认/保存对话框以面板为 owner，面板消失会让对话框失去层级。
  if (totp_widget_.IsVisible() && !totp_export_in_progress_) {
    // 点击桌面空白只收起面板，关闭功能要走设置页开关。
    totp_widget_.Hide();
    prefs_.totp_panel_open = false;
    SavePrefsChecked();
  }

  // Clicking desktop blank must end any inline rename (commit, Explorer
  // parity). It cannot rely on WM_KILLFOCUS: in organized mode SysListView
  // is hidden and the click lands on WorkerW/Progman, which never takes
  // keyboard focus, so the popup EDIT kept focus and hung on screen.
  for (auto& fence : fences_) {
    if (fence) {
      fence->FinishInlineRename(true, /*focus_loss=*/true);
      // Same focus trap: the quick-filter EDIT's WM_KILLFOCUS also never
      // arrives on a desktop-blank click.
      fence->CloseFilterEdit();
    }
  }
  public_host_.FinishInlineRename(true, /*focus_loss=*/true);
  dock_.FinishInlineRename(true);

  // Same as Explorer / Fences: click outside a fence drops icon selection
  // and clears keyboard activation (Ctrl+C… stop targeting that fence).
  ClearFenceKeyTarget();
  // Only current-page visible fences — hidden pages must not PresentLayered.
  for (auto& fence : fences_) {
    if (fence && fence->VisibleOnPage(current_page_)) {
      fence->ClearSelection();
    }
  }
  // AIGC START
  // Organized mode hides SysListView32 — DefView blank clicks never reach the
  // float host. Arm public marquee from the hook (cover expands on drag only).
  if (!icons_visible_intent_ && public_visible_ && public_host_.HasItems()) {
    POINT pt{GET_X_LPARAM(screen_pt), GET_Y_LPARAM(screen_pt)};
    const bool additive = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    public_host_.BeginRubberFromScreen(pt, additive);
  } else if (public_host_.HasSelection()) {
    // Stock desktop / no floats to rubber: still drop float selection like
    // Explorer clears when clicking empty wallpaper.
    public_host_.ClearSelection();
  }
  // Organized: blank wallpaper is the DefView stand-in — keep keyboard on the
  // float host (Ctrl+A / typeahead / Ctrl+Shift+N) like Explorer desktop focus.
  if (!icons_visible_intent_ && public_host_.Hwnd()) {
    SetFenceKeyTarget(public_host_.Hwnd());
  }
  // AIGC END
}

void App::OnDesktopBlankRightClick(LPARAM screen_pt) {
  // Same as blank left-click: end inline rename (focus never moves on its
  // own in organized mode — see OnDesktopBlankLeftDown).
  for (auto& fence : fences_) {
    if (fence) {
      fence->FinishInlineRename(true, /*focus_loss=*/true);
      // Same focus trap: the quick-filter EDIT's WM_KILLFOCUS also never
      // arrives on a desktop-blank click.
      fence->CloseFilterEdit();
    }
  }
  public_host_.FinishInlineRename(true, /*focus_loss=*/true);
  dock_.FinishInlineRename(true);
  // Organized wallpaper blank: host Explorer Desktop background menu so Paste
  // / New / Undo seat floats (DefView listview is hidden — Fences parity).
  if (icons_visible_intent_) {
    return;
  }
  // Blank RMB activates the float layer for subsequent chords (Explorer focus).
  if (public_host_.Hwnd()) {
    SetFenceKeyTarget(public_host_.Hwnd());
  }
  POINT screen{GET_X_LPARAM(screen_pt), GET_Y_LPARAM(screen_pt)};
  PWSTR desk_raw = nullptr;
  std::wstring desk;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
      desk_raw) {
    desk = desk_raw;
    CoTaskMemFree(desk_raw);
  }
  if (desk.empty()) {
    return;
  }
  std::vector<std::wstring> desk_before;
  auto list_desk = [&desk]() {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((desk + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
      return out;
    }
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
        continue;
      }
      out.push_back(desk + L"\\" + fd.cFileName);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return out;
  };
  ShellBeforeInvokeFn on_before = [&]() { desk_before = list_desk(); };
  ShellInterceptFn on_intercept = [this](const std::wstring& verb) {
    if (verb == L"paste" || verb == L"pasteto") {
      OnDesktopPaste(/*as_link=*/false);
      return true;
    }
    if (verb == L"pastelink") {
      OnDesktopPaste(/*as_link=*/true);
      return true;
    }
    return false;
  };
  ShellVerbFn on_verb = [this, &desk_before, &list_desk](const std::wstring& verb) {
    if (verb == L"paste" || verb == L"pastelink" || verb == L"pasteto") {
      return;
    }
    if (verb == L"undo") {
      RepinFromUndoStack();
    }
    if (!ShellVerbNeedsDesktopRescan(verb)) {
      return;
    }
    if (verb == L"newfolder" || verb.rfind(L"new", 0) == 0) {
      const auto after = list_desk();
      for (const auto& p : after) {
        bool was = false;
        for (const auto& b : desk_before) {
          if (_wcsicmp(b.c_str(), p.c_str()) == 0) {
            was = true;
            break;
          }
        }
        if (!was) {
          SuppressOrganizePath(p, 24.0 * 3600.0);
        }
      }
    }
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
  };
  const int rc = TrackShellFolderBackgroundMenu(
      message_hwnd_, screen, desk, {}, on_verb, on_before, on_intercept);
  if (rc < 0) {
    // Explorer's background IContextMenu could not be acquired (shell restart,
    // Explorer crash, non-standard shell). Previously this returned silently
    // and the user got no menu at all — no Refresh / New / Paste — which reads
    // as "the system options disappeared". Show a minimal working menu instead.
    LogLine(L"[menu] desktop background menu unavailable; using fallback");
    TrackFallbackDesktopMenu(message_hwnd_, screen, desk);
  }
}

void App::RememberPinUndo(const std::wstring& path,
                          const std::string& fence_id) {
  if (path.empty() || fence_id.empty()) {
    return;
  }
  const std::wstring key = NormalizePinKey(path);
  const ULONGLONG now = GetTickCount64();
  for (auto& e : pin_undo_) {
    if (NormalizePinKey(e.path) == key) {
      e.fence_id = fence_id;
      e.tick = now;
      return;
    }
  }
  pin_undo_.push_back({path, fence_id, now});
  if (pin_undo_.size() > 32) {
    pin_undo_.erase(pin_undo_.begin());
  }
}

void App::RepinFromUndoStack() {
  const ULONGLONG now = GetTickCount64();
  // Drop stale entries (>90s) — Explorer Undo is only meaningful near the op.
  pin_undo_.erase(
      std::remove_if(pin_undo_.begin(), pin_undo_.end(),
                     [now](const PinUndoEntry& e) {
                       return now - e.tick > 90000ULL;
                     }),
      pin_undo_.end());
  if (pin_undo_.empty()) {
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
    return;
  }
  std::vector<PinUndoEntry> keep;
  bool any = false;
  for (const auto& e : pin_undo_) {
    if (GetFileAttributesW(e.path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      keep.push_back(e);
      continue;
    }
    FenceWindow* fence = nullptr;
    for (auto& f : fences_) {
      if (f && f->Id() == e.fence_id) {
        fence = f.get();
        break;
      }
    }
    if (!fence) {
      keep.push_back(e);
      continue;
    }
    // Undo re-adds a member, which a content-locked fence must refuse. Keep
    // the entry so it still applies once the user unlocks.
    if (fence->IsContentLocked()) {
      keep.push_back(e);
      continue;
    }
    SuppressOrganizePath(e.path, 24.0 * 3600.0);
    SetPin(&pins_, e.path, e.fence_id);
    fence->SetSortBy("manual");
    fence->InsertPinOrder({e.path}, -1);
    any = true;
  }
  pin_undo_ = std::move(keep);
  if (any) {
    BumpPinsEpoch();
    SavePins(pins_);
    PersistLayouts();
  }
  InvalidateDesktopScanCache();
  RefreshDesktopIcons();
}

void App::OnDesktopPaste(bool as_link) {
  // Stock view: Explorer DefView owns paste. Organized view hides the listview,
  // so we land CF_HDROP into the Desktop folder and show floats (Fences).
  if (icons_visible_intent_) {
    return;
  }
  // Read cut/copy before PasteClipboard* (it reopens the clipboard).
  std::vector<std::wstring> clip;
  bool cut = false;
  if (!ClipboardGetFilesWithEffect(&clip, &cut) || clip.empty()) {
    ShowToast(Tr("toast_clipboard_no_files"));
    return;
  }
  // Explorer: single selected float folder → paste into it (not Desktop root).
  const std::wstring into = public_host_.SelectedSingleDirectory();
  std::vector<std::wstring> landed;
  HWND owner = message_hwnd_ ? message_hwnd_ : nullptr;
  int n = 0;
  if (!into.empty()) {
    if (as_link) {
      n = PasteClipboardLinksIntoDir(owner, into, &landed);
    } else {
      for (const auto& src : clip) {
        std::wstring dest;
        if (MoveOrCopyFileIntoDir(owner, src, into, cut, &dest) &&
            !dest.empty()) {
          SuppressOrganizePath(dest);
          landed.push_back(dest);
          ++n;
        }
      }
      if (cut && n > 0) {
        ClipboardConsumeCut();
      }
    }
    if (n <= 0) {
      ShowToast(Tr("toast_paste_folder_failed"));
      return;
    }
    ShowToast(TrFmt("toast_pasted_items", std::to_wstring(n)));
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
    return;
  }
  if (as_link) {
    PWSTR desk_raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
        desk_raw) {
      const std::wstring desk = desk_raw;
      CoTaskMemFree(desk_raw);
      n = PasteClipboardLinksIntoDir(owner, desk, &landed);
    }
  } else {
    n = PasteClipboardToDesktopFolder(owner, &landed);
  }
  if (n <= 0) {
    ShowToast(Tr("toast_clipboard_no_files"));
    return;
  }
  // Explorer / Fences: seat new floats near the cursor (or recent blank RMB).
  POINT seat{};
  GetCursorPos(&seat);
  {
    POINT rclick{};
    ULONGLONG tick = 0;
    if (GetLastDesktopRightClick(&rclick, &tick) &&
        GetTickCount64() - tick < 8000) {
      seat = rclick;
    }
  }
  auto seat_landed_floats = [&]() {
    const IconGridMetrics grid = QueryIconGridMetrics();
    const int step = (std::max)(48, grid.cell_w);
    int cascade = 0;
    for (const auto& p : landed) {
      if (p.empty()) {
        continue;
      }
      POINT pt{seat.x + cascade * step / 4, seat.y + cascade * step / 4};
      UpsertFloatPlacement(&float_placements_, p, current_page_, pt);
      ++cascade;
    }
    if (!landed.empty()) {
      SaveFloatPlacements(float_placements_);
    }
  };
  for (const auto& p : landed) {
    SuppressOrganizePath(p);
    LogLine(L"[paste] landed%s: %s", as_link ? L" link" : L"", p.c_str());
  }
  if (as_link) {
    seat_landed_floats();
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
    public_host_.SelectPaths(landed);
    ShowToast(TrFmt("toast_shortcuts_created", std::to_wstring(n)));
    return;
  }
  if (cut) {
    // Fences: Cut → blank desktop releases the virtual pin (Desktop self-MOVE
    // is a no-op on disk; without Unpin the icon would stay inside the fence).
    std::vector<std::wstring> to_unpin;
    auto add = [&](const std::wstring& p) {
      if (p.empty() || !FindPin(pins_, p)) {
        return;
      }
      const std::wstring key = NormalizePinKey(p);
      for (const auto& u : to_unpin) {
        if (NormalizePinKey(u) == key) {
          return;
        }
      }
      to_unpin.push_back(p);
    };
    for (const auto& p : clip) {
      add(p);
    }
    for (const auto& p : landed) {
      add(p);
    }
    if (!to_unpin.empty()) {
      UnpinPaths(to_unpin, &seat);
      seat_landed_floats();
      ClipboardConsumeCut();
      last_manual_refresh_ = GetTickCount64();
      g_paste_rescan_deadline = last_manual_refresh_ + kPasteRescanSuppressMs;
      ShowToast(TrFmt("toast_pasted_desktop", std::to_wstring(n)));
      return;
    }
  }
  if (cut) {
    ClipboardConsumeCut();
  }
  seat_landed_floats();
  InvalidateDesktopScanCache();
  RefreshDesktopIcons();
  {
    const auto scan = ScanDesktopItems();
    bool found = false;
    for (const auto& it : scan) {
      if (!landed.empty() && it.path == landed[0]) {
        found = true;
        break;
      }
    }
    LogLine(L"[paste] scan=%u found_new=%d public_has=%d public_visible=%d",
            static_cast<unsigned>(scan.size()), found ? 1 : 0,
            public_host_.HasItems() ? 1 : 0, public_visible_ ? 1 : 0);
  }
  last_manual_refresh_ = GetTickCount64();  // mark the immediate manual rescan
  g_paste_rescan_deadline = last_manual_refresh_ + kPasteRescanSuppressMs;
  public_host_.SelectPaths(landed);
  ShowToast(TrFmt("toast_pasted_desktop", std::to_wstring(n)));
}

DWORD App::OnDesktopDropPaths(const std::vector<std::wstring>& paths) {
  if (icons_visible_intent_ || paths.empty()) {
    return DROPEFFECT_NONE;
  }
  PWSTR desk_raw = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) ||
      !desk_raw) {
    return DROPEFFECT_NONE;
  }
  const std::wstring desk = desk_raw;
  CoTaskMemFree(desk_raw);
  HWND owner = message_hwnd_ ? message_hwnd_ : nullptr;
  int ok = 0;
  int moved = 0;
  // Fences/Explorer: ignore Desktop self-drop; Alt/Ctrl+Shift → .lnk;
  // same-volume default MOVE; Ctrl=copy, Shift=move.
  auto parent_of = [](const std::wstring& p) -> std::wstring {
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
  };
  const bool want_link = WantDropLinkEffect();
  const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  for (const auto& src : paths) {
    if (_wcsicmp(parent_of(src).c_str(), desk.c_str()) == 0) {
      continue;
    }
    std::wstring dest;
    if (want_link) {
      if (!CreateShortcutIntoDir(owner, src, desk, &dest)) {
        continue;
      }
      ++ok;
      if (!dest.empty()) {
        SuppressOrganizePath(dest);
      }
      continue;
    }
    bool do_move = SameVolume(src, desk);
    if (ctrl) {
      do_move = false;
    }
    if (shift) {
      do_move = true;
    }
    if (MoveOrCopyFileIntoDir(owner, src, desk, do_move, &dest)) {
      ++ok;
      if (do_move) {
        ++moved;
      }
      if (!dest.empty()) {
        SuppressOrganizePath(dest);
      }
    }
  }
  if (ok <= 0) {
    // Self-drop / no-op: must NOT advertise MOVE or Explorer deletes sources.
    return DROPEFFECT_NONE;
  }
  InvalidateDesktopScanCache();
  RefreshDesktopIcons();
  if (want_link) {
    ShowToast(TrFmt("toast_shortcuts_created", std::to_wstring(ok)));
    return DROPEFFECT_LINK;
  }
  if (moved == ok) {
    ShowToast(TrFmt("toast_moved_desktop", std::to_wstring(ok)));
    return DROPEFFECT_MOVE;
  }
  if (moved == 0) {
    ShowToast(TrFmt("toast_copied_desktop", std::to_wstring(ok)));
  } else {
    ShowToast(TrFmt("toast_placed_desktop", std::to_wstring(ok)));
  }
  return DROPEFFECT_COPY;
}

void App::ApplyLoadedGeneralPrefs() {
  prefs_.show_fences = true;
  prefs_.double_click_hide = false;
  fences_hidden_ = false;
  SetBalancedGameModeEnabled(prefs_.balanced_game_mode);
  // 玻璃微调三字段（glass_*）已整合进预设：prefs 照常解析，加载后忽略。
  dynamic_island_.SetAnchorY(prefs_.page_bar_anchor_y);
  dynamic_island_.SetVisible(IslandShouldShow());
  SyncNativeShellVerbs(prefs_.desktop_right_click_menu);
  // Public/loose visibility is derived in RefreshDesktopIcons (pin-only + floats).
  RefreshDesktopIcons();
  ApplyPageVisibility();
  for (auto& f : fences_) {
    if (f && f->Hwnd() && IsWindowVisible(f->Hwnd())) {
      f->RefreshLayer();
    }
  }
  public_host_.SetIconZoom(prefs_.public_icon_zoom);
  ApplyDockPrefs();
  SyncPageChrome();
  PushExtensionSettings();
}

bool App::SavePrefsChecked() {
  if (SaveAppPrefs(prefs_)) {
    return true;
  }
  // 保存失败如实报错（配置文件损坏守卫拒绝覆盖 / 磁盘不可写等）。
  // 走与原子写失败同一条通知队列/节流（AUDIT5 part1）：守卫拒绝时
  // AtomicWrite 根本没跑、队列里没有记录，这里补记一条
  // SettingsFailed（磁盘失败时与已有 WriteFailed 同路径合并、保留
  // 更严重的文案）；立即 Drain 一次，节流窗内则留待 watch tick 补报，
  // 不再被各自的节流窗吞掉或双报。
  LogLineA("[prefs] SaveAppPrefs failed; change may not survive restart");
  RecordSaveFailureNotice(JoinPath(NativeDataDir(), L"app_prefs.json"),
                          ERROR_WRITE_FAULT,
                          lifeguard::SaveFailureKind::SettingsFailed);
  DrainSaveFailureNotice();
  return false;
}

void App::CheckDataDirWritableOnce() {
  static bool checked = false;
  if (checked) {
    return;
  }
  checked = true;
  if (!NativeDataDirWritable()) {
    // Read-only/full data dir: every save would silently vanish on
    // restart (AUDIT4 P1-5). Say so once, up front.
    ShowToastTimed(Tr("toast_data_dir_unwritable"), 10000);
  }
}

void App::DrainSaveFailureNotice() {
  // Shared queue drain (save_failure_notice.h): throttled notices stay
  // pending and this watch-tick call re-reports them after the window.
  DrainSaveFailureNoticeToast();
}

void App::MaybePromptLegacyRuleMigration() {
  // One-time prompt (marker file): plain patterns like "setup" stopped
  // matching setup64.exe when word boundaries landed (AUDIT4 R6).
  // Never rewrite silently — the user confirms the *setup* migration.
  // Marker semantics (AUDIT5 P1, rule_migration_guard.h): the marker
  // means "the user decided", so it is written only after an explicit
  // confirm-with-save or an explicit decline — never before the toast,
  // never for an empty legacy set (a later import of old rules must
  // still prompt), and never after a failed save (retry next startup).
  const std::wstring marker =
      JoinPath(NativeDataDir(), L"rule_boundary_migration_prompted.done");
  if (!FileMissingOrTiny(marker, 1)) {
    return;
  }
  std::vector<std::wstring> legacy;
  for (const auto& kv : rules_) {
    if (rule_match::IsLegacyBoundaryPattern(kv.first)) {
      legacy.push_back(kv.first);
    }
  }
  const FilenameRulesMap filename_rules = LoadFilenameRules();
  for (const auto& kv : filename_rules) {
    for (const auto& pat : kv.second) {
      if (rule_match::IsLegacyBoundaryPattern(pat)) {
        legacy.push_back(pat);
      }
    }
  }
  legacy = rulemig::DedupPatterns(legacy);
  if (legacy.empty()) {
    return;  // no marker: rules imported later may still need the prompt
  }
  LogLine(L"[rules] %zu legacy plain pattern(s) affected by word boundaries",
          legacy.size());
  ShowActionToast(
      TrFmt("toast_rule_boundary_migration",
            std::to_wstring(legacy.size()), legacy.front()),
      [this, legacy, marker]() {
        auto write_marker = [&marker](rulemig::PromptOutcome outcome) {
          if (rulemig::ShouldWritePromptedMarker(outcome) &&
              !AtomicWriteUtf8File(marker, "1\n", false)) {
            // Migration/decline already took effect; a missing marker
            // only means the prompt may reappear next startup.
            LogLine(L"[rules] migration marker write failed");
          }
        };
        std::wstring list;
        for (size_t i = 0; i < legacy.size() && i < 8; ++i) {
          list += L"\n  " + legacy[i] + L"  \u2192  " +
                  rule_match::LegacySubstringGlob(legacy[i]);
        }
        if (legacy.size() > 8) {
          list += L"\n  \u2026";
        }
        const std::wstring ask =
            Tr("rule_boundary_migration_confirm") + list;
        if (!MistConfirm(settings_.IsOpen() ? settings_.Hwnd()
                                            : message_hwnd_,
                         L"DeskTidy", ask.c_str(), MistMsgTone::Warn)) {
          // Explicit decline: keep boundary semantics (settings hint
          // explains *x*) and do not prompt again.
          write_marker(rulemig::PromptOutcome::Declined);
          return;
        }
        int migrated = 0;
        int skipped = 0;
        RuleMap next;
        for (const auto& kv : rules_) {
          if (!rule_match::IsLegacyBoundaryPattern(kv.first)) {
            next[kv.first] = kv.second;
            continue;
          }
          const std::wstring glob =
              rule_match::LegacySubstringGlob(kv.first);
          bool glob_exists = false;
          for (const auto& existing : rules_) {
            if (existing.first == glob) glob_exists = true;
          }
          if (glob_exists) {
            next[kv.first] = kv.second;  // conflict: leave both, report
            ++skipped;
          } else {
            next[glob] = kv.second;
            ++migrated;
          }
        }
        const rulemig::FilenameMigration fn_migration =
            rulemig::MigrateFilenameRules(LoadFilenameRules());
        migrated += fn_migration.migrated;
        skipped += fn_migration.skipped;
        // Persist first, commit memory only on success (AUDIT5 P1):
        // a failed save must leave this session on the old rules too,
        // matching what a restart would load.
        const RuleMap previous = rules_;
        const bool rules_saved = SaveRules(next);
        const bool filename_saved =
            rules_saved && fn_migration.changed
                ? SaveFilenameRules(fn_migration.rules)
                : false;
        const rulemig::SavePlan plan = rulemig::PlanAfterSaves(
            rules_saved, fn_migration.changed, filename_saved);
        if (plan == rulemig::SavePlan::RollbackFirstFile) {
          // Filename rules failed after the rules file landed: put the
          // rules file back so disk matches the untouched memory.
          if (!SaveRules(previous)) {
            LogLine(L"[rules] migration rollback save also failed");
          }
        }
        const bool saved =
            plan == rulemig::SavePlan::CommitMemoryAndMarker;
        if (saved) {
          rules_ = next;
          write_marker(rulemig::PromptOutcome::Migrated);
        } else {
          write_marker(rulemig::PromptOutcome::SaveFailed);
        }
        if (settings_.IsOpen()) {
          PushOrganizePage(&settings_, pins_, rules_, fences_,
                           current_page_);
        }
        ShowToast(saved ? TrFmt("toast_rule_boundary_migrated",
                                std::to_wstring(migrated),
                                std::to_wstring(skipped))
                        : Tr("toast_settings_save_failed"));
      });
}

namespace {

// ---- 导入配置校验 -------------------------------------------------------
// LoadAppPrefsFromPath 是宽容解析（缺字段回落默认、类型不对也回落），
// 直接拿它导入任意 JSON 会把当前设置冲成默认值还报成功。导入前先做
// 结构校验：合法 JSON、顶层对象、已知字段类型正确、版本不超前、
// 至少包含若干已知 prefs 字段（防把 layout.json 等别的文件导进来）。
// 未知字段忽略（向前兼容）；校验不过一律拒绝且不触碰当前设置。
enum class PrefsJsonType { Null, Bool, Number, String, Array, Object };

struct PrefsJsonField {
  PrefsJsonType type = PrefsJsonType::Null;
  std::string number_token;                    // type == Number
  std::vector<PrefsJsonType> array_elem_types; // type == Array
};

class PrefsJsonValidator {
 public:
  explicit PrefsJsonValidator(const std::string& text) : s_(text) {}

  bool ParseTopObject(std::map<std::string, PrefsJsonField>* fields) {
    SkipWs();
    if (!Consume('{')) return false;
    SkipWs();
    if (Consume('}')) return AtEnd();
    for (;;) {
      SkipWs();
      std::string key;
      if (!ParseString(&key)) return false;
      SkipWs();
      if (!Consume(':')) return false;
      PrefsJsonField field;
      if (!ParseValue(1, &field)) return false;
      if (!fields->emplace(key, std::move(field)).second) {
        return false;  // 重复键：宽容解析取首个、校验取后个会不一致，拒绝
      }
      SkipWs();
      if (Consume(',')) continue;
      if (Consume('}')) break;
      return false;
    }
    return AtEnd();
  }

 private:
  bool AtEnd() {
    SkipWs();
    return pos_ == s_.size();
  }
  void SkipWs() {
    while (pos_ < s_.size() &&
           (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' ||
            s_[pos_] == '\n')) {
      ++pos_;
    }
  }
  bool Consume(char c) {
    if (pos_ < s_.size() && s_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }
  bool ParseLiteral(const char* lit) {
    const size_t n = std::strlen(lit);
    if (s_.compare(pos_, n, lit) != 0) return false;
    pos_ += n;
    return true;
  }
  bool ParseString(std::string* out) {
    if (!Consume('"')) return false;
    out->clear();
    while (pos_ < s_.size()) {
      const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
      if (c == '"') return true;
      if (c < 0x20) return false;  // 控制字符必须转义
      if (c != '\\') {
        out->push_back(static_cast<char>(c));
        continue;
      }
      if (pos_ >= s_.size()) return false;
      const char e = s_[pos_++];
      switch (e) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          unsigned code = 0;
          for (int i = 0; i < 4; ++i) {
            if (pos_ >= s_.size()) return false;
            const char h = s_[pos_++];
            code <<= 4;
            if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
            else return false;
          }
          // 校验只关心 ASCII 键名；非 ASCII 一律占位，不做完整解码。
          out->push_back(code < 0x80 ? static_cast<char>(code) : '?');
          break;
        }
        default: return false;
      }
    }
    return false;
  }
  bool ParseNumber(std::string* token) {
    const size_t begin = pos_;
    Consume('-');
    if (pos_ >= s_.size()) return false;
    if (s_[pos_] == '0') {
      ++pos_;
    } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    } else {
      return false;
    }
    if (Consume('.')) {
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }
    *token = s_.substr(begin, pos_ - begin);
    return true;
  }
  bool ParseValue(int depth, PrefsJsonField* field) {
    if (depth > 32) return false;
    SkipWs();
    if (pos_ >= s_.size()) return false;
    const char c = s_[pos_];
    if (c == '{') {
      ++pos_;
      field->type = PrefsJsonType::Object;
      SkipWs();
      if (Consume('}')) return true;
      for (;;) {
        SkipWs();
        std::string key;
        if (!ParseString(&key)) return false;
        SkipWs();
        if (!Consume(':')) return false;
        PrefsJsonField nested;
        if (!ParseValue(depth + 1, &nested)) return false;
        SkipWs();
        if (Consume(',')) continue;
        return Consume('}');
      }
    }
    if (c == '[') {
      ++pos_;
      field->type = PrefsJsonType::Array;
      SkipWs();
      if (Consume(']')) return true;
      for (;;) {
        PrefsJsonField elem;
        if (!ParseValue(depth + 1, &elem)) return false;
        field->array_elem_types.push_back(elem.type);
        SkipWs();
        if (Consume(',')) continue;
        return Consume(']');
      }
    }
    if (c == '"') {
      std::string v;
      if (!ParseString(&v)) return false;
      field->type = PrefsJsonType::String;
      return true;
    }
    if (c == 't' || c == 'f') {
      if (!ParseLiteral(c == 't' ? "true" : "false")) return false;
      field->type = PrefsJsonType::Bool;
      return true;
    }
    if (c == 'n') {
      if (!ParseLiteral("null")) return false;
      field->type = PrefsJsonType::Null;
      return true;
    }
    if (!ParseNumber(&field->number_token)) return false;
    field->type = PrefsJsonType::Number;
    return true;
  }

  const std::string& s_;
  size_t pos_ = 0;
};

bool ValidateImportedPrefsJson(const std::string& json, std::wstring* error) {
  auto fail = [&](const std::wstring& msg) {
    if (error) *error = msg;
    return false;
  };
  if (json.empty() || json.size() > 1024 * 1024) {
    return fail(L"文件为空或过大，不是有效的 DeskTidy 配置。");
  }
  std::map<std::string, PrefsJsonField> fields;
  if (!PrefsJsonValidator(json).ParseTopObject(&fields)) {
    return fail(L"文件不是合法的 JSON 配置（结构损坏或顶层不是对象）。");
  }
  // 版本：导出文件目前不写版本字段（视为 v1）；带版本字段时必须是
  // 不超过当前支持版本的整数，过新版本拒绝，避免字段语义已变还硬导入。
  for (const char* vkey : {"version", "schema_version", "prefs_version"}) {
    auto it = fields.find(vkey);
    if (it == fields.end()) continue;
    const std::string& tok = it->second.number_token;
    if (it->second.type != PrefsJsonType::Number ||
        tok.find_first_of(".eE") != std::string::npos) {
      return fail(L"配置版本字段类型不正确。");
    }
    const long long ver = std::atoll(tok.c_str());
    if (ver < 1 || ver > 1) {
      return fail(L"配置版本不受支持（可能来自更新版本的 DeskTidy）。");
    }
  }
  // Retired bool keys (minutes_*, clock_widget_*, …) stay listed so
  // exports from older versions still validate; LoadAppPrefs ignores
  // the ones whose feature is gone.
  static const char* kBoolFields[] = {
      "auto_organize_on_startup", "record_enabled", "minutes_on_bar",
      "minutes_enabled", "calculator_enabled", "todos_enabled",
      "notepad_enabled", "record_on_bar", "calculator_on_bar",
      "todos_on_bar", "notes_migrated", "search_desktop",
      "search_documents", "search_downloads", "search_all_drives",
      "search_include_open_folders", "search_include_hidden",
      "dock_visible", "elevate_hotkey_helper", "desktop_right_click_menu",
      "session_active", "show_fences", "double_click_hide",
      "enable_public_desktop", "public_desktop_pref_migrated_v1",
      "show_page_indicator", "first_run_guide_done",
      "first_run_organize_done", "notes_search_case_sensitive",
      "balanced_game_mode", "clock_widget_enabled", "totp_widget_enabled",
      "totp_panel_open", "dynamic_island_enabled", "ssh_terminal_enabled",
  };
  static const char* kIntFields[] = {
      "record_seconds", "record_max_mb", "record_quality", "record_fps",
      "screenshot_max_pins", "page_bar_anchor_y", "search_max_results",
      "search_max_depth", "search_threads", "dock_edge", "dock_opacity",
      "update_notified_at", "public_icon_zoom", "notes_search_max_hits",
      "notes_search_max_file_bytes", "glass_radius_override",
      "glass_opacity_pct", "glass_specular_pct", "clock_widget_x",
      "clock_widget_y", "totp_widget_x", "totp_widget_y",
  };
  static const char* kStringFields[] = {
      "record_output_dir", "record_mic", "theme_id", "fence_style_preset",
      "ui_theme", "theme", "notepad_folder", "update_notified_tag",
      "page_display_mode", "page_bar_style", "last_seen_version",
      "countdown_title", "countdown_date",
  };
  static const char* kStringArrayFields[] = {"exclude_patterns", "dock_items"};
  int known = 0;
  auto widen_key = [](const char* k) {
    return std::wstring(k, k + std::strlen(k));
  };
  for (const char* k : kBoolFields) {
    auto it = fields.find(k);
    if (it == fields.end()) continue;
    ++known;
    if (it->second.type != PrefsJsonType::Bool) {
      return fail(L"字段「" + widen_key(k) + L"」应为布尔值。");
    }
  }
  for (const char* k : kIntFields) {
    auto it = fields.find(k);
    if (it == fields.end()) continue;
    ++known;
    if (it->second.type != PrefsJsonType::Number ||
        it->second.number_token.find_first_of(".eE") != std::string::npos) {
      return fail(L"字段「" + widen_key(k) + L"」应为整数。");
    }
  }
  for (const char* k : kStringFields) {
    auto it = fields.find(k);
    if (it == fields.end()) continue;
    ++known;
    if (it->second.type != PrefsJsonType::String) {
      return fail(L"字段「" + widen_key(k) + L"」应为字符串。");
    }
  }
  for (const char* k : kStringArrayFields) {
    auto it = fields.find(k);
    if (it == fields.end()) continue;
    ++known;
    if (it->second.type != PrefsJsonType::Array) {
      return fail(L"字段「" + widen_key(k) + L"」应为字符串数组。");
    }
    for (PrefsJsonType t : it->second.array_elem_types) {
      if (t != PrefsJsonType::String) {
        return fail(L"字段「" + widen_key(k) + L"」应为字符串数组。");
      }
    }
  }
  if (known < 3) {
    return fail(L"文件中几乎没有 DeskTidy 配置字段，可能选错了文件。");
  }
  return true;
}

}  // namespace

void App::ExportPrefs() {
  wchar_t path[MAX_PATH] = L"desktidy_settings.json";
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = settings_.Hwnd();
  ofn.lpstrFilter = L"JSON (*.json)\0*.json\0All\0*.*\0";
  ofn.lpstrFile = path;
  ofn.nMaxFile = MAX_PATH;
  ofn.lpstrTitle = L"导出配置";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
  ofn.lpstrDefExt = L"json";
  if (!GetSaveFileNameW(&ofn)) {
    return;
  }
  if (!SaveAppPrefsToPath(prefs_, path)) {
    MistAlert(settings_.Hwnd(), L"导出失败",
              L"配置未能写入所选文件（磁盘不可写或路径无权限），"
              L"未生成有效的导出文件。",
              MistMsgTone::Warn);
    return;
  }
  ShowToast(TrFmt("toast_config_exported", path));
}

void App::ImportPrefs() {
  wchar_t path[MAX_PATH]{};
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = settings_.Hwnd();
  ofn.lpstrFilter = L"JSON (*.json)\0*.json\0All\0*.*\0";
  ofn.lpstrFile = path;
  ofn.nMaxFile = MAX_PATH;
  ofn.lpstrTitle = L"导入配置";
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
  if (!GetOpenFileNameW(&ofn)) {
    return;
  }
  // 先校验再确认：非法文件直接拒绝，当前设置原样保留、不被覆盖。
  std::string json;
  // Strict read caps the size before allocating (validator limit is
  // 1 MiB; an unbounded rdbuf read of a huge file would allocate first
  // and reject later).
  if (!ReadUtf8FileStrict(path, &json)) {
    MistAlert(settings_.Hwnd(), L"导入失败",
              L"无法读取所选文件，当前设置未改变。", MistMsgTone::Warn);
    return;
  }
  std::wstring error;
  if (!ValidateImportedPrefsJson(json, &error)) {
    const std::wstring msg = error + L"\n当前设置未改变。";
    MistAlert(settings_.Hwnd(), L"导入失败", msg.c_str(), MistMsgTone::Warn);
    return;
  }
  if (!MistConfirm(settings_.Hwnd(), L"确认导入",
                   L"导入配置将覆盖当前设置，是否继续？", MistMsgTone::Warn)) {
    return;
  }
  AppPrefs candidate = LoadAppPrefsFromPath(path);
  candidate.ui_theme = NormalizeUiTheme(candidate.ui_theme);
  // 显式导入是权威覆盖（force 绕过损坏守卫）；落盘失败则不应用、
  // 不报成功，内存与磁盘都保持导入前设置。
  if (!SaveAppPrefs(candidate, /*force=*/true)) {
    MistAlert(settings_.Hwnd(), L"导入失败",
              L"配置已校验通过，但未能写入本机设置文件，"
              L"当前设置未改变。",
              MistMsgTone::Warn);
    return;
  }
  prefs_ = candidate;
  ApplyLoadedGeneralPrefs();
  ApplyUiThemeId(prefs_.ui_theme);
  settings_.SetOrganizePrefs(prefs_.auto_organize_on_startup);
  MistAlert(settings_.Hwnd(), L"导入完成",
            L"配置已导入，部分选项可能需要重启生效。", MistMsgTone::Info);
}

void App::OpenNotes() {
  // 入口开关统一为功能禁用（F2-8）：热键/CLI/public_host/灵动岛/
  // 围栏/托盘全部经此，禁用时拦截+toast，不再静默打开。
  if (!prefs_.notepad_enabled) {
    ShowToast(Tr("toast_desknote_disabled"));
    return;
  }
  LaunchOrFocusDeskNote();
}

void App::OpenPathsInNotes(const std::vector<std::wstring>& paths) {
  if (!prefs_.notepad_enabled) {
    ShowToast(Tr("toast_desknote_disabled"));
    return;
  }
  LaunchOrFocusDeskNote(paths);
}

void App::RequestQuit() {
  // T4: confirm when a recording is in progress (exit would stop it).
  if (IsScreenRecording()) {
    if (!MistConfirm(
            settings_.Hwnd(), L"退出确认",
            L"正在录屏，退出将停止录制并保存当前片段。\n是否继续退出？",
            MistMsgTone::Warn)) {
      return;
    }
  }
  prefs_.session_active = false;
  SavePrefsChecked();
  PostQuitMessage(0);
}

void App::HideOffPageFences() {
  if (peek_active_) {
    return;
  }
  for (auto& fence : fences_) {
    if (!fence || !fence->Hwnd()) {
      continue;
    }
    const bool want = !fences_hidden_ && !icons_visible_intent_ &&
                      fence->VisibleOnPage(current_page_) &&
                      (fence->TabGroup().empty() || fence->TabActive());
    if (want) {
      continue;
    }
    const HWND hwnd = fence->Hwnd();
    // Soft-park must be a real hide. Visible-but-under-DefView off-page fences
    // look fine on a bare desktop, then both pages ghost when an app covers
    // DefView (Progman-owned layered popups still paint on the wallpaper).
    if (IsWindowVisible(hwnd) || IsIconic(hwnd)) {
      ShowWindow(hwnd, SW_HIDE);
    }
  }
}

void App::SeatAllFencesUnderApps() {
  // Market/Python `_keep_overlays_under_apps`: HWND_BOTTOM sink under APPWINDOWs.
  // Do NOT RaiseOverlay here — Raise after Place was lifting Progman-owned
  // fences over WeChat/VS Code when opening settings / 账号浮窗.
  //
  // Critical: AttachOverlay may ShowWindow when hidden. Only seat chrome that
  // should be visible — otherwise opening Settings resurrects a pet/dock the
  // user just turned off.
  HideOffPageFences();
  // SoftSeat FRAMECHANGED (esp. raised-desktop DefView→Progman retarget) can
  // wipe ULW — re-Present only when we actually healed or the layer is dirty.
  const bool raised = IsRaisedDesktopShell();
  const DefViewHost host = raised ? FindDefViewHost() : DefViewHost{};
  // Resolve the band facts ONCE for this pass: every overlay below is seated
  // against the same snapshot instead of re-walking the window stack per HWND.
  const DesktopBandState band = QueryDesktopBandState();
  if (!band.show_desktop) {
    show_desktop_seated_ = false;
  }
  auto seat = [&host, raised, &band](HWND hwnd) -> bool {
    if (!hwnd || !IsWindow(hwnd)) {
      return false;
    }
    bool healed = false;
    if (!IsAttachedToDesktop(hwnd)) {
      AttachOverlayToDesktop(hwnd, true);
      healed = true;
    } else if (raised && host.defview && host.host &&
               host.defview != host.host &&
               GetWindow(hwnd, GW_OWNER) == host.defview) {
      // IsAttached allows DefView owner; raised desktop must SoftSeat to Progman.
      AttachOverlayToDesktop(hwnd, true);
      healed = true;
    }
    // HWND_BOTTOM alone can slip under DefView (blank fences until page
    // switch). Raise keeps the Fences-class seat: above DefView, under apps.
    RaiseOverlayInDesktopBandWith(hwnd, band);
    return healed;
  };
  // Seat public_host first as the lowest overlay in the desktop band,
  // so that fences, dock, and widgets float safely above public floats.
  if (public_visible_ && public_host_.Hwnd() && public_host_.HasItems()) {
    if (seat(public_host_.Hwnd()) && IsWindowVisible(public_host_.Hwnd()) &&
        !IsIconic(public_host_.Hwnd())) {
      public_host_.RefreshLayer();
    }
  }
  for (auto& fence : fences_) {
    if (!fence || !fence->Hwnd()) {
      continue;
    }
    const bool want = !fences_hidden_ && !icons_visible_intent_ &&
                      !peek_active_ && fence->VisibleOnPage(current_page_) &&
                      (fence->TabGroup().empty() || fence->TabActive());
    if (!want) {
      continue;
    }
    const bool healed = seat(fence->Hwnd());
    if ((healed || fence->LayerDirty()) && IsWindowVisible(fence->Hwnd()) &&
        !IsIconic(fence->Hwnd())) {
      fence->RefreshLayer();
    }
  }
  if (!icons_visible_intent_ && dock_visible_ && dock_.Hwnd() &&
      dock_.HasItems()) {
    if (seat(dock_.Hwnd()) && IsWindowVisible(dock_.Hwnd()) &&
        !IsIconic(dock_.Hwnd())) {
      dock_.RefreshLayer();
    }
  }
  if (IslandShouldShow() && dynamic_island_.Hwnd()) {
    if (seat(dynamic_island_.Hwnd()) &&
        IsWindowVisible(dynamic_island_.Hwnd())) {
      dynamic_island_.RefreshLayer();
    }
  }
  if (!icons_visible_intent_ && pet_visible_ && pet_.Hwnd()) {
    bool healed = seat(pet_.Hwnd());
    if (pet_.PagesHwnd() && IsWindowVisible(pet_.PagesHwnd())) {
      healed = seat(pet_.PagesHwnd()) || healed;
    }
    if (pet_.MenuHwnd() && IsWindowVisible(pet_.MenuHwnd())) {
      healed = seat(pet_.MenuHwnd()) || healed;
    }
    if (healed && IsWindowVisible(pet_.Hwnd()) && !IsIconic(pet_.Hwnd())) {
      pet_.RefreshLayer();
    }
  }
  // 验证器浮窗作为按需交互浮窗位于普通应用层顶层（非 TOPMOST），
  // 不调用 seat() 压回桌面宿主底层；打开态时仅保持置前与刷新。
  if (!icons_visible_intent_ && prefs_.totp_widget_enabled &&
      totp_widget_.IsVisible() && totp_widget_.Hwnd()) {
    totp_widget_.AttachToDesktopLayer();
  }
  // Honor the user's show/hide-icons intent (Ctrl+Shift+H). Do not force
  // Explorer icons off on every seat — that undid the hotkey (Fences: seat
  // restacks chrome; it does not thrash the user's icon visibility).
  SetDesktopIconsVisible(icons_visible_intent_);
  // Do not sink notes into the desktop band — it is a normal app window.
  if (settings_.Hwnd() && settings_.IsOpen()) {
    const HWND sh = settings_.Hwnd();
    // 兜底守卫：若有任何同进程桌面覆盖层（分区/公共浮层/Dock/宠物/页码条）
    // 在 Z-Order 上跑到了设置窗口之上，立即压回设置窗口正下方（不碰 TOPMOST）。
    auto ensure_below_settings = [sh](HWND ov) {
      if (!ov || !IsWindow(ov) || !IsWindowVisible(ov)) {
        return;
      }
      for (HWND cur = GetWindow(sh, GW_HWNDPREV); cur;
           cur = GetWindow(cur, GW_HWNDPREV)) {
        if (cur == ov) {
          SetWindowPos(ov, sh, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                           SWP_NOOWNERZORDER);
          return;
        }
      }
    };
    ensure_below_settings(public_host_.Hwnd());
    for (auto& fence : fences_) {
      if (fence) {
        ensure_below_settings(fence->Hwnd());
      }
    }
    ensure_below_settings(dock_.Hwnd());
    ensure_below_settings(dynamic_island_.Hwnd());
    ensure_below_settings(pet_.Hwnd());
    ensure_below_settings(pet_.PagesHwnd());
    ensure_below_settings(pet_.MenuHwnd());
  }
}

AppState App::BuildAppState() const {
  AppState state;
  state.current_page = current_page_;
  state.page_names = page_names_;
  state.page_locked = page_locked_;
  state.dock_visible = dock_visible_;
  state.pet_visible = pet_visible_;
  state.last_display_fingerprint = display_fp_;
  state.fences.reserve(fences_.size());
  for (const auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    FenceLayout fl = fence->CurrentLayout();
    // 仅当该分区属于当前展示页时，才用实时 HWND 同步当前页的 page_geometries；
    // 绝不用当前页坐标反写其它页（例如跨页分区的 fl.page），避免覆盖独立分页几何。
    if (fence->OnPage(current_page_) && fl.page_geometries.count(current_page_)) {
      SyncPageGeometryFromTopLevel(&fl, current_page_);
    }
    state.fences.push_back(std::move(fl));
  }
  return state;
}

void App::PersistLayouts() {
  if (!SaveAppState(BuildAppState())) {
    // Disk failures are recorded by AtomicWriteUtf8File and surfaced
    // by DrainSaveFailureNotice; guard refusals (degraded/empty) have
    // their own one-time notice. Log here so no path is silent.
    LogLineA("[layout] PersistLayouts failed");
  }
}

void App::SchedulePersistLayouts() {
  if (!message_hwnd_) {
    PersistLayouts();
    return;
  }
  // Coalesce rapid page clicks / geometry tweaks — avoid sync disk on UI path.
  KillTimer(message_hwnd_, kTimerPersistLayouts);
  SetTimer(message_hwnd_, kTimerPersistLayouts, 350, nullptr);
}

void App::ReflowPublicFloats() {
  // Blocked rects are pushed outside RebuildPublicItems here, so its
  // incremental-apply cache no longer describes the host state.
  public_apply_cache_valid_ = false;
  if (!public_visible_) {
    return;
  }
  std::vector<RECT> blocked;
  blocked.reserve(fences_.size() + 4);
  constexpr int kFencePad = 12;
  auto push_hwnd_block = [&](HWND hwnd, int pad) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
      return;
    }
    RECT r{};
    if (!GetWindowRect(hwnd, &r) || r.right <= r.left || r.bottom <= r.top) {
      return;
    }
    if (pad) {
      InflateRect(&r, pad, pad);
    }
    blocked.push_back(r);
  };
  if (!fences_hidden_) {
    for (auto& f : fences_) {
      if (!f || !f->VisibleOnPage(current_page_)) {
        continue;
      }
      RECT r{};
      bool got = false;
      if (f->Hwnd() && IsWindow(f->Hwnd()) && GetWindowRect(f->Hwnd(), &r) &&
          r.right > r.left && r.bottom > r.top) {
        got = true;
      }
      if (!got) {
        const FencePageGeometry geo = f->GeometryForPage(current_page_);
        if (geo.w > 0 && geo.h > 0) {
          r = {geo.x, geo.y, geo.x + geo.w, geo.y + geo.h};
          got = true;
        }
      }
      if (!got) {
        continue;
      }
      InflateRect(&r, kFencePad, kFencePad);
      blocked.push_back(r);
    }
  }
  // AIGC START
  if (dynamic_island_.Hwnd() && IsWindowVisible(dynamic_island_.Hwnd())) {
    push_hwnd_block(dynamic_island_.Hwnd(), 4);
  }
  if (pet_visible_ && pet_.Hwnd()) {
    push_hwnd_block(pet_.Hwnd(), 4);
    if (pet_.PagesHwnd()) {
      push_hwnd_block(pet_.PagesHwnd(), 4);
    }
  }
  if (dock_visible_) {
    push_hwnd_block(dock_.Hwnd(), 4);
  }
  // AIGC END
  public_host_.SetBlockedRects(std::move(blocked));
  public_host_.Reflow();
}

void App::ApplyDockPrefs() {
  static const wchar_t* kEdges[] = {L"bottom", L"left", L"right"};
  int edge = prefs_.dock_edge;
  if (edge < 0 || edge > 2) {
    edge = 0;
  }
  dock_.SetEdge(kEdges[edge]);
  float opacity = static_cast<float>(prefs_.dock_opacity) / 100.f;
  if (opacity < 0.4f) {
    opacity = 0.4f;
  }
  if (opacity > 1.f) {
    opacity = 1.f;
  }
  dock_.SetOpacity(opacity);
}

void App::MaybeStartupUpdateCheck() {
  // Async worker; result lands on kMsgUpdateCheckDone (never blocks startup).
  StartUpdateCheckAsync(message_hwnd_, /*force=*/false, /*interactive=*/false);
}

void App::PromptAvailableUpdate(const std::wstring& latest,
                                const std::wstring& current,
                                const std::wstring& html_url) {
  const std::wstring msg = TrFmt("update_prompt_available", latest, current);
  HWND owner =
      (settings_.Hwnd() && IsWindowVisible(settings_.Hwnd()))
          ? settings_.Hwnd()
          : nullptr;
  const MistMsgResult answer = MistMessage(
      owner, Tr("update_prompt_title").c_str(), msg.c_str(),
      MistMsgKind::YesNoCancel, MistMsgTone::Info, /*topmost=*/true);
  // Update progress lives beside the 检查更新 button in the settings window —
// never as a toast/popup over the desktop fences.
auto updateStatus = [this](const std::wstring& text) {
    settings_.SetUpdateStatus(text);
  };
  if (answer == MistMsgResult::No) {
    const std::wstring safe_url =
        IsAllowedReleasePageUrl(html_url)
            ? html_url
            : std::wstring(
                  L"https://github.com/Bowen-Yu0926/DeskTidy/releases/latest");
    ShellExecuteW(nullptr, L"open", safe_url.c_str(), nullptr, nullptr,
                  SW_SHOWNORMAL);
  } else if (answer == MistMsgResult::Yes) {
    update_progress_last_pct_ = -1;
    updateStatus(Tr("update_status_downloading"));
    // Bind the download to the version confirmed here (AUDIT5 P1): if
    // a newer release lands before the install thread re-reads latest,
    // it refuses instead of silently installing a different version.
    StartUpdateInstallAsync(message_hwnd_, latest);
  }
}

void App::OnUpdateCheckDone(UpdateCheckResult* r) {
  if (!r) {
    return;
  }
  std::unique_ptr<UpdateCheckResult> own(r);
  LogLine(L"[update] check done status=%d latest=%s err=%s", r->status,
          r->latest.c_str(), r->error.c_str());
  if (r->status == 0) {
    if (r->interactive) {
      settings_.SetUpdateStatus(TrFmt(
          "update_status_check_failed",
          r->error.empty() ? Tr("update_network_unavailable") : r->error));
    }
    return;
  }
  if (r->status == 1) {
    if (r->interactive) {
      settings_.SetUpdateStatus(TrFmt("update_status_up_to_date", r->current));
    }
    return;
  }
  const std::wstring tag = L"v" + r->latest;
  const long long now =
      static_cast<long long>(std::time(nullptr));
  constexpr long long kDay = 24LL * 3600LL;
  if (!r->interactive && prefs_.update_notified_tag == tag &&
      prefs_.update_notified_at > 0 &&
      now - prefs_.update_notified_at < kDay) {
    return;  // same tag already soft-reminded within 24h
  }
  prefs_.update_notified_tag = tag;
  prefs_.update_notified_at = now;
  SavePrefsChecked();

  if (r->interactive) {
    PromptAvailableUpdate(r->latest, r->current, r->html_url);
    return;
  }
  // Startup: non-modal soft tip (VS Code / Discord style). Click → confirm.
  const std::wstring latest = r->latest;
  const std::wstring current = r->current;
  const std::wstring html = r->html_url;
  ShowActionToast(TrFmt("toast_update_available", latest),
                  [this, latest, current, html]() {
                    PromptAvailableUpdate(latest, current, html);
                  });
}

void App::OnUpdateInstallDone(UpdateInstallResult* r) {
  if (!r) {
    return;
  }
  std::unique_ptr<UpdateInstallResult> own(r);
  LogLine(L"[update] install done ok=%d verify=%d digest=%d path=%s err=%s",
          r->ok, r->verify_ok, r->has_checksum, r->path.c_str(),
          r->error.c_str());
  update_progress_last_pct_ = -1;
  if (!r->ok) {
    std::wstring msg = r->error.empty() ? Tr("toast_update_install_failed") : r->error;
    if (!r->path.empty()) {
      msg += TrFmt("toast_installer_kept", r->path);
    }
    ShowToast(msg);
    return;
  }
  settings_.SetUpdateStatus(Tr("update_status_downloaded"));
  HWND owner =
      (settings_.Hwnd() && IsWindowVisible(settings_.Hwnd()))
          ? settings_.Hwnd()
          : nullptr;
  // Second confirmation shows the actual version + size that passed
  // verification (AUDIT5 P1), not just "download complete".
  wchar_t size_buf[32] = {};
  if (r->bytes >= 1024 * 1024) {
    swprintf_s(size_buf, L"%.1f MB",
               static_cast<double>(r->bytes) / (1024.0 * 1024.0));
  } else if (r->bytes > 0) {
    swprintf_s(size_buf, L"%.1f KB",
               static_cast<double>(r->bytes) / 1024.0);
  }
  const std::wstring confirm_msg = TrFmt(
      "update_downloaded_confirm",
      r->version.empty() ? NativeProductVersion() : r->version, size_buf);
  if (!MistConfirm(owner, Tr("update_downloaded_title").c_str(),
                   confirm_msg.c_str(), MistMsgTone::Info,
                   /*topmost=*/true)) {
    return;
  }
  settings_.SetUpdateStatus(Tr("update_status_launching"));
  // Launch + WaitForInputIdle run on a worker; completion lands back on
  // kMsgUpdateInstallLaunched (never block the UI thread for 12s+).
  StartInstallerLaunchAsync(message_hwnd_, r->path, r->expected_sha256);
}

void App::OnUpdateInstallLaunched(UpdateInstallResult* r) {
  if (!r) {
    return;
  }
  std::unique_ptr<UpdateInstallResult> own(r);
  if (!r->ok) {
    std::wstring msg = r->error.empty() ? Tr("toast_installer_launch_failed") : r->error;
    ShowToast(msg + TrFmt("toast_installer_path", r->path));
    return;
  }
  settings_.SetUpdateStatus(Tr("update_status_installing"));
  LogLine(L"[update] installer launched, quitting");
  // Brief beat so the Inno progress UI can paint before we tear down.
  Sleep(400);
  PostQuitMessage(0);
}

void App::OnUpdateProgress(int pct) {
  if (pct < 0) {
    pct = 0;
  }
  if (pct > 100) {
    pct = 100;
  }
  // Skip tiny wobbles; still paint every 5% and always 100.
  if (pct < 100 && update_progress_last_pct_ >= 0 &&
      pct - update_progress_last_pct_ < 5) {
    return;
  }
  update_progress_last_pct_ = pct;
  settings_.SetUpdateStatus(
      TrFmt("update_status_downloading_pct", std::to_wstring(pct)));
}

void App::ApplyChromeTheme() {
  // 成套主题联动链（DESIGN 联动盘点）：当前预设一处切换，全部联动面
  // 同源派生即时重绘；隐藏面只存预设指针/读全局槽，显示时读最新，
  // 不留旧色。变色龙壁纸变化也走这里（采样色原地刷新后重推）。
  // 不联动：DeskNote 全窗、正文底、宠物/图标本体、语义色、系统
  // 原生菜单保持系统原色（MIM_BACKGROUND 只染文字区不染图标槽，会割裂）。
  const FenceStylePreset* style = FenceStyleById(prefs_.theme_id);
  if (!style) {
    style = &DefaultFenceStyle();
  }
  const std::string style_id = NormalizeFenceStyleId(
      prefs_.theme_id.empty() ? "obsidian" : prefs_.theme_id);
  // 全局槽先行：模态面（布局编辑器/首运行/截图/快照/对话框）打开时
  // 读槽，CSS accent 注入（UiThemeCssVars）也读槽。
  theme_surface::SetCurrentPreset(style);
  pet_.SetPageBarStyle(style);  // Dock 页签 + 气泡 + 右键菜单
  dynamic_island_.SetFenceStyle(style);
  dock_.SetFenceStyle(style);          // 底部快捷 Dock
  totp_widget_.SetFenceStyle(style);   // TOTP 面板
  search_.ApplyFenceStyle(style);      // 搜索框
  RefreshToastTheme();                 // toast（可见时）
  // Already-open surfaces that read theme_surface in Paint but had no
  // invalidate on switch (AUDIT2/3 P2 主题联动遗漏): pinned images, REC
  // badge/border, layout editor, fence-region overlay. Colours stay
  // palette-derived; this only schedules the repaint.
  for (auto& pin : pins_img_) {
    if (pin) {
      pin->RefreshTheme();
    }
  }
  RefreshScreenRecordTheme();
  RefreshLayoutEditorTheme();
  fence_region_.RefreshTheme();
  settings_.ApplyStyle(style->background, style->accent, style->title);
  // 设置页/对话框 accent 注入：底维持 mist/obsidian，仅 accent 链
  // 跟预设（UiThemeCssVars 读全局槽）；设置窗开着切换时即时生效。
  // SyncPageChrome 高频进入，只在预设指纹/ui 主题变化时推送。
  {
    static uint32_t last_fp = 0;
    static std::string last_ui;
    const uint32_t fp = theme_surface::Fingerprint(*style);
    if (fp != last_fp || last_ui != prefs_.ui_theme) {
      last_fp = fp;
      last_ui = prefs_.ui_theme;
      settings_.ApplyUiThemeVars(UiThemeCssVars(prefs_.ui_theme));
    }
  }
  ApplyTrayThemeIcon();  // 托盘图标 accent 同源
  // SSH 终端独立进程：主题变化时转发（仅此事件探测一次互斥量，
  // 终端未运行时零开销，绝不轮询）。
  if (prefs_.ssh_terminal_enabled && IsDeskTermRunning()) {
    ForwardToDeskTerm(L"--theme\n" + WidenUtf8(style_id) + L"\n" +
                      WidenUtf8(prefs_.ui_theme));
  }
}

void App::SyncPageChrome() {
  NormalizePageNames(&page_names_);
  // 宠物 Dock 的工具位：验证器按「功能是否启用」走，
  // 其余工具项由 pet_.SetToolFlags 直接读 prefs（见下一行）。
  const bool tool_totp = prefs_.totp_widget_enabled;
  // Pet Dock and the right-side island are mutually exclusive pagination
  // chromes. *_on_bar is the island's opt-in display choice; applying it
  // again here made enabled extensions vanish in pet mode (and note had
  // no Dock flag at all). In pet mode, feature-enabled is the gate, same
  // as TOTP. The island list below keeps its *_on_bar choices.
  pet_.SetToolFlags(prefs_.record_enabled, prefs_.calculator_enabled,
                    tool_totp,
                    prefs_.notepad_enabled, prefs_.ssh_terminal_enabled);

  std::vector<PetWindow::FolderChip> pet_folders;
  std::vector<DynamicIsland::FolderEntry> island_folders;
  for (const auto& f : LoadPageFolders()) {
    pet_folders.push_back(PetWindow::FolderChip{f.name, f.path});
    island_folders.push_back(DynamicIsland::FolderEntry{f.name, f.path});
  }
  pet_.SetFolders(pet_folders);
  dynamic_island_.SetFolders(std::move(island_folders));

  // Python: pet visible + show_page_bubbles ⇒ float bar on pet; else edge peeks.
  // show_page_indicator gates the right-edge bar (not pet bubbles).
  // 保证宠物 Dock 开关始终与 page_display_mode 对齐，严格二选一互斥。
  const bool want_pet_dock = (prefs_.page_display_mode == "pet");
  if (pet_.ShowPageBubbles() != want_pet_dock) {
    pet_.SetShowPageBubbles(want_pet_dock);
  }
  pet_.SetPages(page_names_, current_page_);
  public_host_.SetPageNames(page_names_);
  dynamic_island_.SetPages(page_names_, current_page_);
  {
    std::vector<DynamicIsland::ToolEntry> island_tools;
    island_tools.push_back({L"search", L"搜索"});
    island_tools.push_back({L"organize", L"整理"});
    if (prefs_.notepad_enabled) {
      island_tools.push_back({L"note", L"笔记"});
    }
    if (prefs_.calculator_enabled && prefs_.calculator_on_bar) {
      island_tools.push_back({L"calculator", L"计算器"});
    }
    if (prefs_.record_enabled && prefs_.record_on_bar) {
      island_tools.push_back({L"record", L"录屏"});
    }
    if (prefs_.totp_widget_enabled) {
      island_tools.push_back({L"totp", L"验证"});
    }
    if (prefs_.ssh_terminal_enabled) {
      island_tools.push_back({L"ssh", L"终端"});
    }
    dynamic_island_.SetTools(std::move(island_tools));
  }
  // 严格二选一：宠物 Dock 接管时隐藏灵动岛，否则显示灵动岛。
  dynamic_island_.SetVisible(IslandShouldShow());
  if (IslandShouldShow() && dynamic_island_.Hwnd() &&
      IsWindowVisible(dynamic_island_.Hwnd())) {
    dynamic_island_.AttachToDesktopLayer();
  }
  if (!icons_visible_intent_ && totp_widget_.IsVisible() &&
      totp_widget_.Hwnd() && IsWindowVisible(totp_widget_.Hwnd())) {
    totp_widget_.AttachToDesktopLayer();
  }
  for (auto& fence : fences_) {
    if (fence) {
      fence->SetPageNames(page_names_);
    }
  }
  // Quiet: avoid PushState with a half-updated ExtState while toggling tools.
  settings_.SetPageNames(page_names_, false);
  settings_.SetCurrentPage(current_page_, false);
  ApplyChromeTheme();
}

void App::AddPage() {
  if (page_names_.size() >= 12) {
    ShowToast(Tr("toast_max_pages"));
    return;
  }
  page_names_.push_back(NextPageName(page_names_.size() + 1));
  page_locked_.resize(page_names_.size(), false);
  SyncPageChrome();
  SetPage(static_cast<int>(page_names_.size()) - 1);
  ShowToast(Tr("toast_page_added"));
}

void App::RemoveCurrentPage() {
  // Same remapper as page-bar delete (multi-page membership + float pages).
  DeletePageAt(current_page_);
}

void App::RenameCurrentPage() {
  if (page_names_.empty()) {
    page_names_ = DefaultPageNames();
  }
  if (current_page_ < 0 ||
      current_page_ >= static_cast<int>(page_names_.size())) {
    current_page_ = 0;
  }
  RenamePageAt(current_page_);
}

void App::CreateFenceOnPage(int page, bool switch_to_page) {
  const int max_page = (std::max)(0, static_cast<int>(page_names_.size()) - 1);
  if (page < 0 || page > max_page) {
    page = (std::min)(max_page, current_page_);
  }
  if (PageLockedForFences(page)) {
    ShowToast(Tr("toast_page_locked_new_fence"));
    return;
  }
  const RECT work = PrimaryWorkArea();
  // Design default with content_min floor (two icon rows) and work clamp.
  const int gap = 24;
  const int content_min = MinFenceHeightForIconRows(2);
  const int w = (std::max)(
      kFenceMinW,
      (std::min)(kFenceDefaultW + 40,
                 static_cast<int>(work.right - work.left) - gap * 2));
  const int work_h =
      (std::max)(content_min, static_cast<int>(work.bottom - work.top) - gap * 2);
  int h = (std::max)(content_min, kFenceDefaultH);
  if (h > work_h) {
    h = work_h;
  }
  const int step = (static_cast<int>(fences_.size()) % 6) * gap;
  FenceLayout layout;
  layout.id = MakeFenceId();
  const std::wstring page_name =
      (page >= 0 && page < static_cast<int>(page_names_.size()))
          ? page_names_[static_cast<size_t>(page)]
          : L"新建分区";
  layout.title = page_name.empty() ? L"新建分区" : page_name;
  layout.x = work.left + 80 + step;
  layout.y = work.top + 80 + step;
  layout.w = w;
  layout.h = h;
  layout.page = page;
  layout.pages = {page};
  layout.organize_kinds = {"file"};
  layout.style_id = NormalizeFenceStyleId(
      prefs_.theme_id.empty() ? "navy" : prefs_.theme_id); // 跟随当前分区样式，不联动全局主题
  if (!SpawnFence(layout)) {
    return;
  }
  SeatAllFencesUnderApps();
  if (switch_to_page) {
    SetPage(page);
  }
  PersistLayouts();
  RefreshSettingsList();
  LogLine(L"[page_bar] create fence on page %d", page);
}

void App::EnsureOrganizeFencesForEmptyPages() {
  // No-op (market / Fences): deleting a user fence must stay deleted.
  // Previously every OrganizeVirtual (incl. quiet watch) spawned a page-named
  // 「工作」file fence when page 0 had only 常用/其他 — so dissolve → recreate.
  // ResolveFenceByKind already falls back to other pages' file zones
  // (system_docs); leftover icons stay floats until the user creates a zone.
  (void)this;
}

void App::DeletePageAt(int page) {
  if (page == 0 || page == 1) {
    ShowToast(Tr("toast_system_page_no_delete"));
    return;
  }
  if (page < 0 || page >= static_cast<int>(page_names_.size())) {
    return;
  }
  // A locked page must not be deleted — otherwise the lock means nothing.
  if (page < static_cast<int>(page_locked_.size()) &&
      page_locked_[static_cast<size_t>(page)]) {
    ShowToast(Tr("layout_page_locked"));
    return;
  }
  if (page_names_.size() <= 2) {
    ShowToast(Tr("toast_keep_system_page"));
    return;
  }
  int content = 0;
  for (const auto& fence : fences_) {
    // Multi-page membership: count fences that actually show on this page.
    if (fence && fence->OnPage(page)) {
      ++content;
    }
  }
  if (content > 0) {
    const std::wstring msg =
        L"该页有 " + std::to_wstring(content) +
        L" 个分区，删除后这些分区将离开本页（仅属本页的移至工作页）。\n"
        L"确定删除页面「" +
        page_names_[static_cast<size_t>(page)] + L"」？";
    if (!MistConfirm(settings_.Hwnd(), L"删除页面", msg.c_str(),
                     MistMsgTone::Danger)) {
      return;
    }
  }
  if (page < 2 || page >= static_cast<int>(page_names_.size())) {
    return;
  }
  page_names_.erase(page_names_.begin() + page);
  // Keep lock flags aligned with page_names_ (same index space).
  if (page < static_cast<int>(page_locked_.size())) {
    page_locked_.erase(page_locked_.begin() + page);
  }
  for (auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    // Drop deleted index + renumber pages_/page_geometries (SetPage alone
    // appends and leaves stale multi-page membership).
    fence->RemapPagesAfterDelete(page);
  }
  // Float placements share the same page index space.
  for (auto& kv : float_placements_) {
    if (kv.second.page == page) {
      kv.second.page = 0;
    } else if (kv.second.page > page) {
      --kv.second.page;
    }
  }
  SaveFloatPlacements(float_placements_);
  if (current_page_ > page) {
    --current_page_;
  } else if (current_page_ >= static_cast<int>(page_names_.size())) {
    current_page_ = static_cast<int>(page_names_.size()) - 1;
  }
  SyncPageChrome();
  ApplyPageVisibility();
  PersistLayouts();
  RefreshDesktopIcons();
  LogLine(L"[page_bar] delete page %d (remaining=%d)", page,
          static_cast<int>(page_names_.size()));
  ShowToast(Tr("toast_page_deleted"));
}

void App::RenamePageAt(int page) {
  if (page == 0 || page == 1) {
    ShowToast(Tr("toast_system_page_no_rename"));
    return;
  }
  if (page < 0 || page >= static_cast<int>(page_names_.size())) {
    return;
  }
  const std::wstring current = page_names_[static_cast<size_t>(page)];
  const std::wstring name =
      PromptText(settings_.Hwnd(), Tr("rename_page").c_str(),
                 Tr("rename_page_label").c_str(), current);
  if (name.empty() || name == current) {
    return;
  }
  if (page < 2 || page >= static_cast<int>(page_names_.size())) {
    return;
  }
  for (int i = 0; i < static_cast<int>(page_names_.size()); ++i) {
    if (i != page && page_names_[static_cast<size_t>(i)] == name) {
      ShowToast(Tr("toast_page_name_exists"));
      return;
    }
  }
  page_names_[static_cast<size_t>(page)] = name;
  SyncPageChrome();
  PersistLayouts();
  settings_.SetPageNames(page_names_, false);
  PushExtensionSettings();
  LogLine(L"[page_bar] rename page %d -> %s", page, name.c_str());
  ShowToast(Tr("toast_page_renamed"));
}

void App::OpenLayoutEditor() {
  AppState state;
  state.current_page = current_page_;
  state.page_names = page_names_;
  state.page_locked = page_locked_;
  state.dock_visible = dock_visible_;
  state.pet_visible = pet_visible_;
  for (const auto& fence : fences_) {
    if (fence) {
      state.fences.push_back(fence->CurrentLayout());
    }
  }
  if (!ShowLayoutEditor(settings_.Hwnd(), &state)) {
    return;
  }
  page_names_ = state.page_names;
  NormalizePageNames(&page_names_);
  current_page_ = state.current_page;
  // 编辑器只是布局工具，不能因为一次 OK 就把用户设置的页面锁定清空。
  if (!state.page_locked.empty()) {
    page_locked_ = state.page_locked;
  }
  if (static_cast<int>(page_locked_.size()) <
      static_cast<int>(page_names_.size())) {
    page_locked_.resize(page_names_.size(), false);
  }
  for (auto& fence : fences_) {
    if (fence) {
      fence->Destroy();
    }
  }
  fences_.clear();
  // 布局编辑器只修改了 page_geometries，重建前先将对应页几何提升到顶层字段，
  // 避免 SpawnFence 以旧坐标建窗后被 PersistLayouts 反写覆盖。
  for (auto layout : state.fences) {
    const int use_page =
        layout.page_geometries.count(current_page_) ? current_page_ : layout.page;
    const auto it = layout.page_geometries.find(use_page);
    if (it != layout.page_geometries.end()) {
      layout.x = it->second.x;
      layout.y = it->second.y;
      layout.w = it->second.w;
      layout.h = it->second.h;
      layout.visible = it->second.visible;
      layout.collapsed = it->second.collapsed;
    }
    SpawnFence(layout);
  }
  SyncFenceTabGroups();
  PersistLayouts();
  SyncPageChrome();
  RefreshDesktopIcons();
  ApplyPageVisibility();
  RefreshSettingsList();
  ShowToast(Tr("toast_layout_applied"));
}

void App::ApplyUiThemeId(const std::string& ui_theme) {
  const std::string id = NormalizeUiTheme(ui_theme);
  prefs_.ui_theme = id;
  SavePrefsChecked();
  SetCurrentUiTheme(id);
  settings_.ApplyUiThemeVars(UiThemeCssVars(id));
  search_.ApplyUiTheme(id);
  const bool light_ui = (id == "mica");
  totp_widget_.SetLightTheme(light_ui);
  ApplyTrayThemeIcon();
  ApplyChromeTheme();
  PushExtensionSettings();
  ShowToast(Tr("toast_theme_switched"));
}

COLORREF App::TrayAccentColor() const {
  const auto vars = UiThemeCssVars(prefs_.ui_theme);
  auto it = vars.find("accent");
  std::wstring hex = it != vars.end() ? WidenUtf8(it->second) : L"#1D4ED8";
  auto hx = [](wchar_t c) -> int {
    if (c >= L'0' && c <= L'9') {
      return c - L'0';
    }
    if (c >= L'a' && c <= L'f') {
      return c - L'a' + 10;
    }
    if (c >= L'A' && c <= L'F') {
      return c - L'A' + 10;
    }
    return 0;
  };
  if (hex.size() >= 7 && hex[0] == L'#') {
    const int r = hx(hex[1]) * 16 + hx(hex[2]);
    const int g = hx(hex[3]) * 16 + hx(hex[4]);
    const int b = hx(hex[5]) * 16 + hx(hex[6]);
    return RGB(r, g, b);
  }
  return RGB(29, 78, 216);
}

void App::ApplyTrayThemeIcon() {
  if (!tray_added_) {
    return;
  }
  // ApplyChromeTheme 经 SyncPageChrome 高频进入：accent 未变不重建
  // 图标（零每帧/每同步开销）。
  static COLORREF last_accent = CLR_INVALID;
  const COLORREF accent = TrayAccentColor();
  if (accent == last_accent && nid_.hIcon) {
    return;
  }
  last_accent = accent;
  HICON old = nid_.hIcon;
  nid_.hIcon = CreateBrandMarkIcon(
      (std::max)(32, GetSystemMetrics(SM_CXSMICON)), accent);
  if (!nid_.hIcon) {
    nid_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  }
  nid_.uFlags = NIF_ICON;
  Shell_NotifyIconW(NIM_MODIFY, &nid_);
  if (old) {
    DestroyIcon(old);
  }
  LogLine(L"[tray] icon recolored for theme %s",
          WidenUtf8(prefs_.ui_theme).c_str());
}

void App::TrimMemory() {
  // Market/Python memory trim: keep parked-page icon caches warm (page switch
  // must not flash empty fences). Only drop HICONs when fences are hidden.
  // EmptyWorkingSet only when chrome is parked — doing it while fences/pet
  // paint forces page-in stutter every minute.
  if (!fences_hidden_ || settings_.IsOpen()) {
    return;
  }
  LogLine(L"[mem] trim fences_hidden=1 settings_open=0");
  for (auto& f : fences_) {
    if (f) {
      f->ClearIcons();
    }
  }
  SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                           static_cast<SIZE_T>(-1));
}

void App::ShowTrayBalloon(const std::wstring& title,
                          const std::wstring& text) {
  if (!tray_added_) {
    ShowToast(text);
    return;
  }
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof(nid);
  nid.hWnd = message_hwnd_;
  nid.uID = 1;
  nid.uFlags = NIF_INFO;
  nid.dwInfoFlags = NIIF_INFO;
  wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
  wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void App::CycleTheme() {
  const auto& themes = AllUiThemes();
  if (themes.empty()) {
    return;
  }
  const std::string cur = NormalizeUiTheme(prefs_.ui_theme);
  size_t idx = 0;
  for (size_t i = 0; i < themes.size(); ++i) {
    if (themes[i].id == cur) {
      idx = (i + 1) % themes.size();
      break;
    }
  }
  ApplyUiThemeId(themes[idx].id);
}

void App::RefreshSettingsList() {
  std::vector<std::wstring> names;
  names.reserve(fences_.size());
  for (const auto& fence : fences_) {
    if (fence) {
      names.push_back(fence->Title() + L" · p" +
                      std::to_wstring(fence->Page() + 1));
    }
  }
  settings_.SetFenceNames(names);
  // Desktop scan (ScanDesktopItems) is expensive — only when organize page asks.
}

DWORD App::OnPathsDropped(FenceWindow* fence,
                          const std::vector<std::wstring>& paths,
                          DWORD proposed_effect) {
  // Drag: portal → Explorer default (same-drive move / cross-drive copy);
  // plain fence → pin only (no file movement), dedup via SetPin overwrite.
  return HandleIncomingPaths(fence, paths, /*paste=*/false, /*move=*/false,
                             proposed_effect);
}

void App::OnPathsCreated(FenceWindow* fence,
                         const std::vector<std::wstring>& paths) {
  if (!fence || paths.empty() || !fence->PortalPath().empty()) {
    return;
  }
  // Fences New: shell already created the Desktop item — pin that path only.
  // Ctrl-drag / Create-shortcut may have InsertPinOrder'd the drop seat already;
  // only append paths that are not yet listed.
  for (const auto& p : paths) {
    SuppressOrganizePath(p, 24.0 * 3600.0);
  }
  fence->SetSortBy("manual");
  const auto order = fence->PinOrder();
  std::vector<std::wstring> missing;
  missing.reserve(paths.size());
  for (const auto& p : paths) {
    bool listed = false;
    const std::wstring key = NormalizePinKey(p);
    for (const auto& o : order) {
      if (!o.empty() && NormalizePinKey(o) == key) {
        listed = true;
        break;
      }
    }
    if (!listed) {
      missing.push_back(p);
    }
  }
  if (!missing.empty()) {
    fence->InsertPinOrder(missing, -1);
  }
  PersistLayouts();
  // paste=true: paths already on Desktop (New / Ctrl-drag copy / .lnk) —
  // skip WantDropLinkEffect rematerialize while modifiers may still be held.
  HandleIncomingPaths(fence, paths, /*paste=*/true, /*move=*/false);
  fence->SelectPaths(paths);
}

void App::OnPathsPasted(FenceWindow* fence,
                        const std::vector<std::wstring>& paths, bool move,
                        bool as_link) {
  if (!fence || paths.empty()) {
    return;
  }
  HWND owner = settings_.Hwnd() ? settings_.Hwnd() : message_hwnd_;
  // Explorer: exactly one selected folder → paste into that directory.
  const std::wstring into_folder = fence->SelectedSingleDirectory();
  if (!into_folder.empty()) {
    std::vector<std::wstring> landed;
    landed.reserve(paths.size());
    if (as_link) {
      for (const auto& src : paths) {
        std::wstring dest;
        if (!CreateShortcutIntoDir(owner, src, into_folder, &dest) ||
            dest.empty()) {
          continue;
        }
        SuppressOrganizePath(dest);
        landed.push_back(dest);
      }
      if (landed.empty()) {
        ShowToast(Tr("toast_shortcut_failed"));
        return;
      }
      ShowToast(TrFmt("toast_shortcuts_created", std::to_wstring(landed.size())));
    } else {
      for (const auto& src : paths) {
        std::wstring dest;
        if (!MoveOrCopyFileIntoDir(owner, src, into_folder, move, &dest) ||
            dest.empty()) {
          continue;
        }
        SuppressOrganizePath(dest);
        landed.push_back(dest);
      }
      if (landed.empty()) {
        ShowToast(Tr("toast_paste_folder_failed"));
        return;
      }
      if (move) {
        ClipboardConsumeCut();
      }
      ShowToast(TrFmt("toast_pasted_items", std::to_wstring(landed.size())));
    }
    // Contents live inside the folder — do not pin each child into the fence.
    // Portal may be browsing the destination (or its parent) — force rescan.
    InvalidateDesktopScanCache();
    InvalidatePortalScanCache();
    RefreshDesktopIcons();
    return;
  }
  // Explorer 「粘贴快捷方式」: land .lnk then pin (virtual) / into portal cwd.
  if (as_link) {
    std::wstring dest_dir = fence->PortalBrowsePath();
    if (dest_dir.empty()) {
      PWSTR desk_raw = nullptr;
      if (SUCCEEDED(
              SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
          desk_raw) {
        dest_dir = desk_raw;
        CoTaskMemFree(desk_raw);
      }
    }
    if (dest_dir.empty()) {
      ShowToast(Tr("toast_shortcut_failed"));
      return;
    }
    std::vector<std::wstring> landed;
    landed.reserve(paths.size());
    for (const auto& src : paths) {
      std::wstring dest;
      if (!CreateShortcutIntoDir(owner, src, dest_dir, &dest) || dest.empty()) {
        continue;
      }
      SuppressOrganizePath(dest);
      landed.push_back(dest);
    }
    if (landed.empty()) {
      ShowToast(Tr("toast_shortcut_failed"));
      return;
    }
    if (fence->PortalPath().empty()) {
      fence->SetSortBy("manual");
      fence->InsertPinOrder(landed, -1);
      PersistLayouts();
      // paste=true: .lnk already landed — skip WantDropLinkEffect rematerialize.
      HandleIncomingPaths(fence, landed, /*paste=*/true, /*move=*/false);
      fence->SelectPaths(landed);
    } else {
      InvalidateDesktopScanCache();
      RefreshDesktopIcons();
      fence->SelectPaths(landed);
    }
    ShowToast(TrFmt("toast_shortcuts_created", std::to_wstring(landed.size())));
    return;
  }
  // Portal: real import into mirrored folder (HandleIncomingPaths).
  if (!fence->PortalPath().empty()) {
    const DWORD eff =
        HandleIncomingPaths(fence, paths, /*paste=*/true, move);
    if (move && eff != DROPEFFECT_NONE) {
      ClipboardConsumeCut();
    }
    return;
  }
  // Virtual fence paste:
  //  - Cut + already on Desktop → pin-transfer (Desktop self-MOVE is a no-op)
  //  - Copy + already on Desktop → FO_COPY duplicate, then pin the copy
  //  - Off-Desktop → land on Desktop (MOVE/COPY) then pin
  // Same-fence Cut→Paste: Explorer no-op — keep seats, just clear cut mark.
  if (move) {
    bool all_here = true;
    for (const auto& p : paths) {
      const std::string* cur = FindPin(pins_, p);
      if (!cur || *cur != fence->Id()) {
        all_here = false;
        break;
      }
    }
    if (all_here) {
      ClipboardConsumeCut();
      return;
    }
  }
  PWSTR desk_raw = nullptr;
  std::wstring desk;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
      desk_raw) {
    desk = desk_raw;
    CoTaskMemFree(desk_raw);
  }
  std::vector<std::wstring> landed;
  landed.reserve(paths.size());
  for (const auto& src : paths) {
    if (src.empty()) {
      continue;
    }
    const bool on_desk = PathIsDesktopChild(src, desk);
    if (on_desk && move) {
      landed.push_back(src);
      continue;
    }
    if (on_desk && !move) {
      // Fences/Explorer: Copy→Paste duplicates even when already on Desktop.
      std::wstring dest;
      if (!MoveOrCopyFileIntoDir(owner, src, desk, /*move=*/false, &dest) ||
          dest.empty()) {
        continue;
      }
      SuppressOrganizePath(dest);
      landed.push_back(dest);
      continue;
    }
    if (desk.empty()) {
      landed.push_back(src);
      continue;
    }
    std::wstring dest;
    if (!MoveOrCopyFileIntoDir(owner, src, desk, move, &dest) ||
        dest.empty()) {
      continue;
    }
    SuppressOrganizePath(src);
    SuppressOrganizePath(dest);
    // Cut from another virtual fence: clear the old pin before re-pin.
    if (move && NormalizePinKey(src) != NormalizePinKey(dest)) {
      if (const std::string* cur = FindPin(pins_, src)) {
        for (auto& f : fences_) {
          if (f && f->Id() == *cur) {
            f->RemovePinOrder({src});
            break;
          }
        }
        ClearPin(&pins_, src);
      }
    }
    landed.push_back(dest);
  }
  if (landed.empty()) {
    ShowToast(Tr("toast_paste_fence_failed"));
    return;
  }
  // Match New / DropAt: paste appends seats and switches to manual so
  // name/date sort cannot scramble freshly pasted icons (Fences).
  fence->SetSortBy("manual");
  fence->InsertPinOrder(landed, -1);
  PersistLayouts();
  HandleIncomingPaths(fence, landed, /*paste=*/true, /*move=*/false);
  // Explorer: selection follows the items just pasted.
  fence->SelectPaths(landed);
  if (move) {
    ClipboardConsumeCut();
  }
}

DWORD App::HandleIncomingPaths(FenceWindow* fence,
                               const std::vector<std::wstring>& paths,
                               bool paste, bool move, DWORD proposed_effect) {
  if (!fence || paths.empty()) {
    return DROPEFFECT_NONE;
  }
  const std::wstring portal = fence->PortalPath();
  if (portal.empty()) {
    // Plain fence: pin Desktop paths (Explorer→fence pin-only stays).
    // Fallback Alt-drop (no DropAt): materialize .lnk then pin those paths.
    // Portal-folder sources: land on Desktop first (DropAt usually did this).
    std::vector<std::wstring> to_pin = paths;
    DWORD land_eff = DROPEFFECT_COPY;
    const bool want_link = !paste && WantDropLinkEffect();
    if (want_link) {
      PWSTR desk_raw = nullptr;
      std::wstring desk;
      if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr,
                                         &desk_raw)) &&
          desk_raw) {
        desk = desk_raw;
        CoTaskMemFree(desk_raw);
      }
      to_pin.clear();
      if (!desk.empty()) {
        HWND owner = settings_.Hwnd() ? settings_.Hwnd() : message_hwnd_;
        to_pin.reserve(paths.size());
        for (const auto& src : paths) {
          std::wstring dest;
          if (!CreateShortcutIntoDir(owner, src, desk, &dest) || dest.empty()) {
            continue;
          }
          SuppressOrganizePath(dest);
          to_pin.push_back(dest);
        }
      }
      if (to_pin.empty()) {
        return DROPEFFECT_NONE;
      }
      fence->SetSortBy("manual");
      fence->InsertPinOrder(to_pin, -1);
      land_eff = DROPEFFECT_LINK;
    } else if (!paste) {
      HWND owner = settings_.Hwnd() ? settings_.Hwnd() : message_hwnd_;
      std::vector<std::wstring> resolved;
      land_eff =
          LandPortalSourcesOnDesktop(owner, fences_, paths, &resolved);
      if (resolved.empty()) {
        return DROPEFFECT_NONE;
      }
      to_pin = std::move(resolved);
      fence->SetSortBy("manual");
      fence->InsertPinOrder(to_pin, -1);
    }
    const std::string dst_id = fence->Id();
    for (const auto& p : to_pin) {
      SuppressOrganizePath(p);
      // Re-pin from another virtual fence: drop stale pin_order there first.
      if (const std::string* cur = FindPin(pins_, p)) {
        if (*cur != dst_id) {
          for (auto& f : fences_) {
            if (f && f->Id() == *cur) {
              f->RemovePinOrder({p});
              break;
            }
          }
        }
      }
      SetPin(&pins_, p, dst_id);
      EraseFloatPlacement(&float_placements_, p);
    }
    BumpPinsEpoch();
    SavePins(pins_);
    SaveFloatPlacements(float_placements_);
    // Fresh scan so the new pin is not racing a warm 2.5s desktop cache
    // (empty fence flash → later twin with a resurrected float).
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
    if (want_link) {
      PersistLayouts();
      ShowToast(TrFmt("toast_shortcuts_created", std::to_wstring(to_pin.size())));
      return DROPEFFECT_LINK;
    }
    if (land_eff == DROPEFFECT_MOVE || land_eff == DROPEFFECT_COPY) {
      return land_eff;
    }
    return DROPEFFECT_COPY;
  }

  // Portal fence: real file ops into the current browse folder (Fences).
  const std::wstring dest_dir = fence->PortalBrowsePath();
  std::vector<std::wstring> failed;
  std::vector<std::wstring> landed;
  int moved_ok = 0;
  int linked_ok = 0;
  bool pins_cleared = false;
  bool floats_cleared = false;
  const bool want_link = !paste && WantDropLinkEffect();
  const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  for (const auto& src : paths) {
    // Explorer: refuse dropping a folder into itself or its descendant.
    if (src.empty() || _wcsicmp(src.c_str(), dest_dir.c_str()) == 0 ||
        IsStrictPathPrefix(src, dest_dir)) {
      continue;
    }
    std::wstring dest;
    if (want_link) {
      if (CreateShortcutIntoDir(settings_.Hwnd(), src, dest_dir, &dest)) {
        if (!dest.empty()) {
          SuppressOrganizePath(dest);
        }
        landed.push_back(dest.empty() ? src : dest);
        ++linked_ok;
      } else {
        failed.push_back(src);
        LogLine(L"[portal] link failed (%s) -> %s", src.c_str(),
                dest_dir.c_str());
      }
      continue;
    }
    // Drag (non-paste): honor the effect advertised by the drop target
    // (Ctrl/Shift/Alt or same-volume default), then fall back to Explorer
    // same-volume MOVE / cross-volume COPY when no explicit proposal exists.
    bool should_move = paste ? move : SameVolume(src, dest_dir);
    if (!paste) {
      if (proposed_effect == DROPEFFECT_LINK) {
        should_move = false;
      } else if (proposed_effect == DROPEFFECT_COPY) {
        should_move = false;
      } else if (proposed_effect == DROPEFFECT_MOVE) {
        should_move = true;
      }
      if (ctrl && !shift) {
        should_move = false;
      }
      if (shift && !ctrl) {
        should_move = true;
      }
    }
    if (MoveOrCopyFileIntoDir(settings_.Hwnd(), src, dest_dir, should_move,
                              &dest)) {
      if (!dest.empty() && _wcsicmp(dest.c_str(), src.c_str()) != 0) {
        SuppressOrganizePath(src);
        SuppressOrganizePath(dest);
      }
      landed.push_back(dest.empty() ? src : dest);
      if (should_move) {
        ++moved_ok;
        // CF_HDROP / Cut→Paste MOVE into Folder Portal: leave the virtual
        // fence (pin-drag OnPinDropped already did this; Explorer drop did not).
        const std::wstring final_dest = dest.empty() ? src : dest;
        const bool relocated =
            _wcsicmp(final_dest.c_str(), src.c_str()) != 0 ||
            GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES;
        if (relocated) {
          if (const std::string* cur = FindPin(pins_, src)) {
            for (auto& f : fences_) {
              if (f && f->Id() == *cur) {
                f->RemovePinOrder({src});
                break;
              }
            }
            ClearPin(&pins_, src);
            pins_cleared = true;
          }
          // Unpinned floats also leave the desktop — drop their seat now
          // (do not wait for sticky prune ghosts).
          if (float_placements_.find(NormalizePinKey(src)) !=
              float_placements_.end()) {
            EraseFloatPlacement(&float_placements_, src);
            floats_cleared = true;
          }
        }
      }
    } else {
      failed.push_back(src);
      LogLine(L"[portal] %s failed (%s) -> %s", src.c_str(),
              should_move ? L"move" : L"copy", dest_dir.c_str());
    }
  }
  if (pins_cleared) {
    BumpPinsEpoch();
    SavePins(pins_);
    PersistLayouts();
  }
  if (pins_cleared || floats_cleared) {
    SaveFloatPlacements(float_placements_);
  }

  InvalidateDesktopScanCache();
  InvalidatePortalScanCache();
  RefreshDesktopIcons();

  if (failed.empty()) {
    const char* verb_key =
        want_link ? "toast_shortcuts_created"
                  : (paste ? (move ? "toast_moved_items" : "toast_copied_items")
                           : "toast_imported_items");
    ShowToast(TrFmt(verb_key, std::to_wstring(landed.size())));
  } else {
    std::wstring msg = L"成功 " + std::to_wstring(landed.size()) + L" 项，失败 " +
                       std::to_wstring(failed.size()) + L" 项：\n";
    for (size_t i = 0; i < failed.size() && i < 12; ++i) {
      msg += failed[i];
      msg += L"\n";
    }
    if (failed.size() > 12) {
      msg += L"…";
    }
    MistAlert(settings_.Hwnd(), L"导入失败", msg.c_str(), MistMsgTone::Warn);
  }
  if (landed.empty()) {
    return DROPEFFECT_NONE;
  }
  if (want_link && linked_ok == static_cast<int>(landed.size()) &&
      failed.empty()) {
    return DROPEFFECT_LINK;
  }
  if (moved_ok == static_cast<int>(landed.size()) && failed.empty()) {
    return DROPEFFECT_MOVE;
  }
  return DROPEFFECT_COPY;
}

void App::UnpinPath(const std::wstring& path, const POINT* drop) {
  UnpinPaths(std::vector<std::wstring>{path}, drop);
}

void App::ScheduleRevealPublicFloats() {
  if (!message_hwnd_) {
    RevealPublicFloatsNow();
    return;
  }
  // Post-OLE remount once; timer only re-blits (no Hide/layered toggle).
  KillTimer(message_hwnd_, kTimerRevealPublic);
  reveal_public_left_ = 1;
  PostMessageW(message_hwnd_, kMsgRevealPublic, 0, 0);
  SetTimer(message_hwnd_, kTimerRevealPublic, 120, nullptr);
}

void App::RevealPublicFloatsNow() {
  if (icons_visible_intent_) {
    public_host_.EndDeferPresent();
    return;
  }
  public_visible_ = true;
  if (!public_host_.HasItems()) {
    public_host_.EndDeferPresent();
    InvalidateDesktopScanCache();
    RefreshDesktopIcons();
  }
  if (!public_host_.HasItems()) {
    public_host_.EndDeferPresent();
    LogLine(L"[public] reveal: still no float items after refresh");
    return;
  }
  // Hidden layered reset + one Show+Present (see ForceRemapPresent).
  public_host_.ForceRemapPresent();
}

void App::UnpinPaths(const std::vector<std::wstring>& paths,
                     const POINT* drop) {
  if (paths.empty()) {
    return;
  }
  // Fences-class: when `drop` is set, seat floats at the release point
  // (cascade multi-unpin along the icon grid). Menu unpin with drop==null
  // still auto-packs via PublicHost::Layout (has_pos=false).
  // Do NOT Present on this stack: ULW during OLE teardown stays blank.
  //
  // Pin-only model may hold off-Desktop paths (Downloads/…). Floats only
  // render Desktop-scan items — land onto Desktop first (Explorer FO
  // semantics: same-volume MOVE, Ctrl=COPY, Shift=MOVE, Alt=.lnk).
  PWSTR desk_raw = nullptr;
  std::wstring desk;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
      desk_raw) {
    desk = desk_raw;
    CoTaskMemFree(desk_raw);
  }
  const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  const bool want_link = WantDropLinkEffect();
  HWND owner = message_hwnd_ ? message_hwnd_ : settings_.Hwnd();

  bool pins_changed = false;
  bool floats_changed = false;
  bool order_changed = false;
  std::vector<std::pair<std::wstring, int>> icon_jobs;
  icon_jobs.reserve(paths.size());
  const IconGridMetrics grid = QueryIconGridMetrics();
  const int step_x = (std::max)(48, grid.cell_w);
  int cascade = 0;
  for (const auto& path : paths) {
    if (path.empty()) {
      continue;
    }
    // Keep the float out of auto-organize for a long window — 12s was too short
    // and watch ticks re-pinned icons the user just dragged back to the desktop.
    SuppressOrganizePath(path, 24.0 * 3600.0);
    // Centralize pin_order cleanup so dock/search/menu unpin match fence drag.
    if (const std::string* cur = FindPin(pins_, path)) {
      for (auto& f : fences_) {
        if (f && f->Id() == *cur) {
          f->RemovePinOrder({path});
          order_changed = true;
          break;
        }
      }
    }
    ClearPin(&pins_, path);
    pins_changed = true;

    std::wstring float_path = path;
    const bool src_missing =
        GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (src_missing) {
      EraseFloatPlacement(&float_placements_, path);
      floats_changed = true;
      continue;
    }
    if (!desk.empty() && !PathIsDesktopChild(path, desk)) {
      // Namespace / shell pseudo-paths cannot FO onto Desktop.
      const bool shell_ns =
          path.size() >= 3 && path[0] == L':' && path[1] == L':';
      if (shell_ns) {
        EraseFloatPlacement(&float_placements_, path);
        floats_changed = true;
        continue;
      }
      std::wstring dest;
      bool ok = false;
      if (want_link) {
        ok = CreateShortcutIntoDir(owner, path, desk, &dest);
      } else {
        bool do_move = SameVolume(path, desk);
        if (ctrl) {
          do_move = false;
        }
        if (shift) {
          do_move = true;
        }
        ok = MoveOrCopyFileIntoDir(owner, path, desk, do_move, &dest);
        if (ok) {
          SuppressOrganizePath(path);
        }
      }
      if (!ok || dest.empty()) {
        EraseFloatPlacement(&float_placements_, path);
        floats_changed = true;
        LogLine(L"[public] unpin land-failed: %s", path.c_str());
        continue;
      }
      SuppressOrganizePath(dest, 24.0 * 3600.0);
      EraseFloatPlacement(&float_placements_, path);
      float_path = dest;
      LogLine(L"[public] unpin landed off-desk -> %s", float_path.c_str());
    }

    if (drop) {
      POINT seat{*drop};
      seat.x += cascade * step_x;
      UpsertFloatPlacement(&float_placements_, float_path, current_page_, seat);
      auto it = float_placements_.find(NormalizePinKey(float_path));
      if (it != float_placements_.end()) {
        it->second.page_local = false;
        it->second.path = float_path;
      }
      ++cascade;
    } else {
      SetFloatPage(&float_placements_, float_path, current_page_,
                   /*page_local=*/false);
      auto it = float_placements_.find(NormalizePinKey(float_path));
      if (it != float_placements_.end()) {
        it->second.has_pos = false;
        it->second.path = float_path;
      }
    }
    floats_changed = true;
    icon_jobs.emplace_back(float_path, grid.icon_size);
  }
  if (pins_changed) {
    BumpPinsEpoch();
    SavePins(pins_);
  }
  if (order_changed) {
    PersistLayouts();
  }
  if (floats_changed) {
    SaveFloatPlacements(float_placements_);
  }
  HidePinDragHint();
  if (!icon_jobs.empty()) {
    PreloadIconsParallel(icon_jobs);
  }
  public_host_.BeginDeferPresent();
  InvalidateDesktopScanCache();
  RefreshDesktopIcons();
  if (public_host_.HasItems()) {
    public_host_.PersistSlotPlacements();
  }
  LogLine(L"[public] unpin defer-present paths=%d has_items=%d",
          static_cast<int>(paths.size()), public_host_.HasItems() ? 1 : 0);
  ScheduleRevealPublicFloats();
}

void App::MaybeSuppressDesktopShellNew(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  PWSTR desk_raw = nullptr;
  std::wstring desk;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
      desk_raw) {
    desk = desk_raw;
    CoTaskMemFree(desk_raw);
  }
  PWSTR pub_raw = nullptr;
  std::wstring pub;
  if (SUCCEEDED(
          SHGetKnownFolderPath(FOLDERID_PublicDesktop, 0, nullptr, &pub_raw)) &&
      pub_raw) {
    pub = pub_raw;
    CoTaskMemFree(pub_raw);
  }
  if (!PathIsDesktopChild(path, desk) && !PathIsDesktopChild(path, pub)) {
    return;
  }
  ULONGLONG tick = 0;
  POINT pt{};
  const bool recent_rclick =
      GetLastDesktopRightClick(&pt, &tick) && tick != 0 &&
      (GetTickCount64() - tick) < 15000ull;
  // Shell New default names (zh/en) even if RMB was slightly older.
  const size_t slash = path.find_last_of(L"\\/");
  const std::wstring name =
      slash == std::wstring::npos ? path : path.substr(slash + 1);
  const bool looks_new =
      name.rfind(L"新建", 0) == 0 || name.rfind(L"New folder", 0) == 0 ||
      name.rfind(L"New Folder", 0) == 0 ||
      name.rfind(L"New Text Document", 0) == 0 ||
      name.rfind(L"New Microsoft", 0) == 0;
  if (!recent_rclick && !looks_new) {
    return;
  }
  SuppressOrganizePath(path, 24.0 * 3600.0);
  LogLine(L"[organize] suppress DefView New: %s", path.c_str());
}

void App::ForgetDeletedDesktopPath(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  const std::wstring key = NormalizePinKey(path);
  bool pins_changed = false;
  bool order_changed = false;
  bool floats_changed = false;
  if (const std::string* fid = FindPin(pins_, path)) {
    RememberPinUndo(path, *fid);
    for (auto& f : fences_) {
      if (!f) {
        continue;
      }
      const auto before = f->PinOrder();
      f->RemovePinOrder({path});
      if (f->PinOrder() != before) {
        order_changed = true;
      }
    }
    ClearPin(&pins_, path);
    pins_changed = true;
  }
  if (float_placements_.erase(key) > 0) {
    floats_changed = true;
  }
  pin_missing_since_.erase(key);
  if (!pins_changed && !floats_changed) {
    return;
  }
  if (pins_changed) {
    BumpPinsEpoch();
    SavePins(pins_);
  }
  if (order_changed) {
    PersistLayouts();
  }
  if (floats_changed) {
    SaveFloatPlacements(float_placements_);
  }
  LogLine(L"[pin] shell delete forgot: %s", path.c_str());
}

void App::RetargetPin(const std::wstring& from, const std::wstring& to) {
  const std::string* id = FindPin(pins_, from);
  const std::string fence_id = id ? *id : std::string();
  ClearPin(&pins_, from);
  if (!fence_id.empty()) {
    SetPin(&pins_, to, fence_id);
  }
  // Fences: rename keeps the same seat — rewrite pin_order in every fence
  // that still lists `from` (usually the owning fence).
  bool order_changed = false;
  for (auto& f : fences_) {
    if (!f) {
      continue;
    }
    const auto before = f->PinOrder();
    f->RetargetPinOrder(from, to);
    if (f->PinOrder() != before) {
      order_changed = true;
    }
  }
  RetargetFloatPlacement(&float_placements_, from, to);
  SaveFloatPlacements(float_placements_);
  BumpPinsEpoch();
  SavePins(pins_);
  if (order_changed) {
    PersistLayouts();
  }
  RefreshDesktopIcons();
}

bool App::TransferPins(const std::wstring& src, const std::wstring& dst,
                       const std::vector<std::wstring>& paths, int at) {
  if (src.empty() || dst.empty() || src == dst || paths.empty()) {
    return false;
  }
  FenceWindow* src_fence = nullptr;
  FenceWindow* dst_fence = nullptr;
  for (auto& f : fences_) {
    if (!f) {
      continue;
    }
    if (WidenUtf8(f->Id()) == src) {
      src_fence = f.get();
    }
    if (WidenUtf8(f->Id()) == dst) {
      dst_fence = f.get();
    }
  }
  if (!src_fence || !dst_fence) {
    return false;
  }
  // Portal fences mirror a real folder — pins don't apply, reject the transfer.
  if (!dst_fence->PortalPath().empty() || !src_fence->PortalPath().empty()) {
    return false;
  }
  // Dragging icons between fences changes BOTH sets: the source loses members
  // and the target gains them, so either lock must block the transfer.
  if (src_fence->IsContentLocked() || dst_fence->IsContentLocked()) {
    ShowToast(Tr("toast_fence_content_locked_unlock"));
    return false;
  }

  // Only move paths that are actually pinned to src (avoids hijacking a file
  // that lives in two fences). A path not pinned to src is skipped.
  std::vector<std::wstring> move_list;
  move_list.reserve(paths.size());
  for (const auto& p : paths) {
    const std::string* cur = FindPin(pins_, p);
    if (cur && *cur == NarrowUtf8(src)) {
      move_list.push_back(p);
    }
  }
  if (move_list.empty()) {
    return false;
  }

  bool changed = false;
  for (const auto& p : move_list) {
    ClearPin(&pins_, p);
    SetPin(&pins_, p, NarrowUtf8(dst));
    changed = true;
  }
  if (!changed) {
    return false;
  }

  src_fence->RemovePinOrder(move_list);
  // Drop seat → pin_order insert; force manual so SetItems honors the seat.
  dst_fence->SetSortBy("manual");
  dst_fence->InsertPinOrder(move_list, at);

  BumpPinsEpoch();
  SavePins(pins_);
  PersistLayouts();
  RefreshDesktopIcons();
  return true;
}

DWORD App::OnPinDropped(FenceWindow* fence, const std::wstring& src_fence_id,
                        const std::vector<std::wstring>& paths, bool commit,
                        int at) {
  if (!fence) {
    return DROPEFFECT_NONE;
  }
  const std::wstring dst = WidenUtf8(fence->Id());
  if (src_fence_id.empty() || dst.empty() || src_fence_id == dst) {
    return DROPEFFECT_NONE;
  }
  for (const auto& p : paths) {
    if (p.find(L"::") != std::wstring::npos) {
      return DROPEFFECT_NONE;
    }
  }
  // Fences: drop onto a Folder Portal imports into the mirrored folder
  // (real FO), then clears the source virtual pins. Pins alone don't apply.
  if (!fence->PortalPath().empty()) {
    bool src_ok = false;
    for (auto& f : fences_) {
      if (f && WidenUtf8(f->Id()) == src_fence_id && f->PortalPath().empty()) {
        src_ok = true;
        break;
      }
    }
    if (!src_ok) {
      return DROPEFFECT_NONE;
    }
    for (const auto& p : paths) {
      const std::string* cur = FindPin(pins_, p);
      if (!cur || *cur != NarrowUtf8(src_fence_id)) {
        return DROPEFFECT_NONE;
      }
    }
    if (!commit) {
      // Match Explorer/Fences modifiers on Folder Portal import.
      if (WantDropLinkEffect()) {
        return DROPEFFECT_LINK;
      }
      if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        return DROPEFFECT_COPY;
      }
      if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        return DROPEFFECT_MOVE;
      }
      const std::wstring dest = fence->PortalBrowsePath();
      if (!paths.empty() && !dest.empty() && SameVolume(paths.front(), dest)) {
        return DROPEFFECT_MOVE;
      }
      return DROPEFFECT_COPY;
    }
    const DWORD eff =
        HandleIncomingPaths(fence, paths, /*paste=*/false, /*move=*/false);
    if (eff == DROPEFFECT_NONE) {
      return DROPEFFECT_NONE;
    }
    // Only MOVE leaves the virtual fence; COPY/LINK keep the source pin.
    if (eff == DROPEFFECT_MOVE) {
      for (const auto& p : paths) {
        ClearPin(&pins_, p);
        EraseFloatPlacement(&float_placements_, p);
      }
      for (auto& f : fences_) {
        if (f && WidenUtf8(f->Id()) == src_fence_id) {
          f->RemovePinOrder(paths);
          break;
        }
      }
      BumpPinsEpoch();
      SavePins(pins_);
      SaveFloatPlacements(float_placements_);
      PersistLayouts();
      RefreshDesktopIcons();
    }
    return eff;
  }
  if (commit) {
    return TransferPins(src_fence_id, dst, paths, at) ? DROPEFFECT_MOVE
                                                      : DROPEFFECT_NONE;
  }
  // Preview: destination exists and paths are still pinned to src.
  bool src_ok = false;
  for (auto& f : fences_) {
    if (f && WidenUtf8(f->Id()) == src_fence_id && f->PortalPath().empty()) {
      src_ok = true;
      break;
    }
  }
  if (!src_ok) {
    return DROPEFFECT_NONE;
  }
  for (const auto& p : paths) {
    const std::string* cur = FindPin(pins_, p);
    if (!cur || *cur != NarrowUtf8(src_fence_id)) {
      return DROPEFFECT_NONE;
    }
  }
  return DROPEFFECT_MOVE;
}

void App::UpdatePinDragHint(POINT cursor, const PinDragHint& hint) {
  std::wstring text;
  if (hint.invalid) {
    text = L"无法放置";
  } else if (hint.over_target) {
    // Portal import honors modifiers; virtual↔virtual transfer stays MOVE.
    if (WantDropLinkEffect()) {
      text = L"松开创建快捷方式";
    } else if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
      text = L"松开复制到目标";
    } else {
      text = L"松开移到目标分区";
    }
  } else if (hint.over_desktop) {
    text = L"松开移回桌面";
  } else {
    // WeChat / Explorer copy / other app — Fences keeps the pin.
    text = L"松开分享（保留在分区）";
  }
  ShowPinHintWindow(instance_, text, cursor);
}

void App::HidePinDragHint() { HidePinHintWindow(); }

void App::MoveDesktopItemsToFence(const std::vector<std::wstring>& paths,
                                  const std::string& fence_id) {
  if (fence_id.empty()) {
    return;
  }
  FenceWindow* target = nullptr;
  for (auto& f : fences_) {
    if (f && f->Id() == fence_id) {
      target = f.get();
      break;
    }
  }
  if (!target) {
    return;
  }
  // A content-locked fence must not accept new members from any entry point —
  // the menu path is as much a membership change as a drag-drop.
  if (target->IsContentLocked()) {
    ShowToast(Tr("toast_fence_content_locked_unlock"));
    return;
  }
  // Fences Folder Portal: 「移动到分区」= MOVE into the mirrored folder.
  if (!target->PortalPath().empty()) {
    HandleIncomingPaths(target, paths, /*paste=*/true, /*move=*/true);
    return;
  }
  std::vector<std::wstring> moved;
  moved.reserve(paths.size());
  bool skipped_locked = false;
  for (const auto& p : paths) {
    // Skip system namespace paths (not pinnable).
    if (p.find(L"::") != std::wstring::npos) {
      continue;
    }
    // Leave the previous virtual fence's pin_order (menu move ≠ TransferPins).
    bool locked_src = false;
    if (const std::string* cur = FindPin(pins_, p)) {
      if (*cur != fence_id) {
        for (auto& f : fences_) {
          if (f && f->Id() == *cur) {
            if (f->IsContentLocked()) {
              locked_src = true;
            } else {
              f->RemovePinOrder({p});
            }
            break;
          }
        }
      }
    }
    if (locked_src) {
      skipped_locked = true;
      continue;
    }
    SetPin(&pins_, p, fence_id);
    EraseFloatPlacement(&float_placements_, p);
    moved.push_back(p);
  }
  if (skipped_locked) {
    ShowToast(Tr("toast_locked_items_skipped"));
  }
  if (moved.empty()) {
    return;
  }
  // Menu has no drop seat — append; force manual so seat order sticks (Fences).
  target->SetSortBy("manual");
  target->InsertPinOrder(moved, -1);
  BumpPinsEpoch();
  SavePins(pins_);
  SaveFloatPlacements(float_placements_);
  PersistLayouts();
  RefreshDesktopIcons();
}

void App::MoveDesktopItemsToPage(const std::vector<std::wstring>& paths,
                                 int page_index) {
  // Fences-class: unpin and park the float on the target page only (page_local).
  bool pins_changed = false;
  bool order_changed = false;
  bool skipped_locked = false;
  for (const auto& p : paths) {
    bool locked_src = false;
    if (const std::string* cur = FindPin(pins_, p)) {
      for (auto& f : fences_) {
        if (f && f->Id() == *cur) {
          if (f->IsContentLocked()) {
            locked_src = true;
          } else {
            f->RemovePinOrder({p});
            order_changed = true;
          }
          break;
        }
      }
      if (locked_src) {
        skipped_locked = true;
        continue;
      }
      ClearPin(&pins_, p);
      pins_changed = true;
    }
    SuppressOrganizePath(p, 24.0 * 3600.0);
    SetFloatPage(&float_placements_, p, page_index, /*page_local=*/true);
  }
  if (skipped_locked) {
    ShowToast(Tr("toast_locked_items_skipped"));
  }
  if (pins_changed) {
    BumpPinsEpoch();
    SavePins(pins_);
  }
  if (order_changed) {
    PersistLayouts();
  }
  SaveFloatPlacements(float_placements_);
  RefreshDesktopIcons();
}

void App::SetWhitelistForPaths(const std::vector<std::wstring>& paths,
                               bool add) {
  auto base = [](const std::wstring& p) {
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? p : p.substr(slash + 1);
  };
  auto names = LoadWhitelist();
  for (const auto& p : paths) {
    const std::wstring b = base(p);
    if (b.empty()) {
      continue;
    }
    if (add) {
      bool exists = false;
      for (const auto& e : names) {
        if (_wcsicmp(e.c_str(), b.c_str()) == 0) {
          exists = true;
          break;
        }
      }
      if (!exists) {
        names.push_back(b);
      }
    } else {
      names.erase(std::remove_if(names.begin(), names.end(),
                                 [&](const std::wstring& e) {
                                   return _wcsicmp(e.c_str(), b.c_str()) == 0;
                                 }),
                  names.end());
    }
  }
  // 移除路径是用户显式删除，允许删到空；添加路径 names 非空不受影响。
  SaveWhitelist(names, /*allow_empty=*/!add);
}

void App::PruneStickyMissingPins() {
  constexpr ULONGLONG kStickyGraceMs = 45000;  // Python _STICKY_MISSING_S
  const ULONGLONG now = GetTickCount64();
  if (pin_prune_last_ms_ && now - pin_prune_last_ms_ < 30000) {
    return;  // 30s throttle; watch ticks every 2s — avoid full pin GetFileAttributes
  }
  pin_prune_last_ms_ = now;

  auto file_name = [](const std::wstring& path) -> std::wstring {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
  };
  auto link_stem = [](std::wstring name) -> std::wstring {
    if (name.size() > 4) {
      const wchar_t* ext = name.c_str() + name.size() - 4;
      if (_wcsicmp(ext, L".lnk") == 0 || _wcsicmp(ext, L".url") == 0) {
        name.resize(name.size() - 4);
      }
    }
    // Installers often use 「启动 Foo.lnk」 while Public Desktop has Foo.lnk.
    constexpr wchar_t kLaunch[] = L"启动 ";
    if (name.size() > 3 && _wcsnicmp(name.c_str(), kLaunch, 3) == 0) {
      name.erase(0, 3);
    }
    return name;
  };
  // One desktop scan (uses 2.5s cache) — most pins live on Desktop/Public so
  // membership check avoids N× GetFileAttributesW. Off-desktop pins still attr.
  const auto desk_items = ScanDesktopItems();
  std::unordered_set<std::wstring> on_desk;
  on_desk.reserve(desk_items.size() * 2);
  for (const auto& it : desk_items) {
    on_desk.insert(NormalizePinKey(it.path));
  }
  // Index the desktop once instead of rescanning it per missing pin: this runs
  // every 30 s on the UI thread and was O(missing pins x desktop items) with
  // two _wcsicmp per pair.
  std::unordered_map<std::wstring, std::wstring> by_name;
  std::unordered_map<std::wstring, std::wstring> link_stem_first;
  by_name.reserve(desk_items.size() * 2);
  link_stem_first.reserve(desk_items.size() * 2);
  for (const auto& it : desk_items) {
    const std::wstring bn = file_name(it.path);
    std::wstring lower = bn;
    for (auto& ch : lower) {
      ch = towlower(ch);
    }
    by_name.emplace(lower, it.path);
    if (it.is_link) {
      std::wstring stem = link_stem(bn);
      for (auto& ch : stem) {
        ch = towlower(ch);
      }
      link_stem_first.emplace(stem, it.path);
    }
  }
  auto find_desktop_replacement =
      [&](const std::wstring& missing) -> std::wstring {
    const std::wstring want_name = file_name(missing);
    std::wstring want_lower = want_name;
    for (auto& ch : want_lower) {
      ch = towlower(ch);
    }
    std::wstring want_stem = link_stem(want_name);
    if (want_stem.empty()) {
      return {};
    }
    for (auto& ch : want_stem) {
      ch = towlower(ch);
    }
    const auto exact = by_name.find(want_lower);
    if (exact != by_name.end()) {
      return exact->second;
    }
    // Soft fallback for「启动 Foo.lnk」↔ Foo.lnk (links only).
    const auto stem_hit = link_stem_first.find(want_stem);
    if (stem_hit != link_stem_first.end()) {
      return stem_hit->second;
    }
    return {};
  };

  int dropped = 0;
  int retargeted = 0;
  // Two-phase: collect decisions while iterating, mutate after. Earlier code
  // erased then called SetPin on the same unordered_map, which can rehash and
  // invalidate the iterator returned by erase (random crash / heap corruption
  // in this 30s prune tick).
  struct PinPruneAction {
    std::wstring path;
    std::string fence_id;
    std::wstring replacement;  // empty = drop
  };
  std::vector<PinPruneAction> pin_prune_actions;
  for (const auto& kv : pins_) {
    const std::wstring& path = kv.first;
    const std::string& fence_id = kv.second;
    if (path.empty()) continue;
    const bool on_desktop = on_desk.find(path) != on_desk.end();
    if (on_desktop ||
        GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      pin_missing_since_.erase(path);
      continue;
    }
    auto miss = pin_missing_since_.find(path);
    if (miss == pin_missing_since_.end()) {
      pin_missing_since_[path] = now;
      continue;
    }
    if (now - miss->second < kStickyGraceMs) continue;
    pin_missing_since_.erase(miss);

    const std::wstring replacement = find_desktop_replacement(path);
    const std::wstring replacement_key =
        replacement.empty() ? std::wstring{} : NormalizePinKey(replacement);
    if (!replacement.empty() && replacement_key != path &&
        !FindPin(pins_, replacement)) {
      pin_prune_actions.push_back({path, fence_id, replacement});
    } else {
      pin_prune_actions.push_back({path, fence_id, std::wstring()});
    }
  }
  for (const auto& act : pin_prune_actions) {
    const std::wstring& path = act.path;
    const std::string& fence_id = act.fence_id;
    if (!act.replacement.empty()) {
      LogLine(L"[pin] sticky prune retarget: %s -> %s", path.c_str(),
              act.replacement.c_str());
    } else {
      LogLine(L"[pin] sticky prune drop: %s", path.c_str());
    }
    pins_.erase(path);
    if (!act.replacement.empty()) {
      SetPin(&pins_, act.replacement, fence_id);
      RetargetFloatPlacement(&float_placements_, path, act.replacement);
      for (auto& fence : fences_) {
        if (!fence) continue;
        auto order = fence->PinOrder();
        bool changed = false;
        for (auto& p : order) {
          if (NormalizePinKey(p) == path) { p = act.replacement; changed = true; }
        }
        if (changed) fence->SetPinOrder(std::move(order));
      }
      ++retargeted;
    } else {
      EraseFloatPlacement(&float_placements_, path);
      for (auto& fence : fences_) {
        if (fence && fence->Id() == fence_id) {
          fence->RemovePinOrder({path});
          break;
        }
      }
      ++dropped;
    }
  }

  // Same sticky window for orphan floats (e.g. 「启动 Foo.lnk」 after Public
  // reinstall) so a deleted desk icon does not keep a ghost seat forever.
  int float_dropped = 0;
  int float_retargeted = 0;
  int float_reclaimed = 0;
  std::vector<std::wstring> float_keys;
  float_keys.reserve(float_placements_.size());
  for (const auto& kv : float_placements_) {
    float_keys.push_back(kv.first);
  }
  for (const std::wstring& key : float_keys) {
    auto it = float_placements_.find(key);
    if (it == float_placements_.end()) {
      continue;
    }
    const std::wstring path =
        it->second.path.empty() ? it->first : it->second.path;
    const std::wstring path_key =
        it->second.path.empty() ? it->first : NormalizePinKey(path);
    const bool float_alive =
        !path.empty() &&
        (on_desk.find(path_key) != on_desk.end() ||
         GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES);
    if (float_alive) {
      // Delete + re-copy (or Explorer replace) during the grace window used to
      // keep the old page and hide the icon on the page the user is viewing.
      // page_local (「移动到分页」) must stay on its page — do not yank to
      // current_page_ across a brief FS hole (Fences page-bound icons).
      auto miss = pin_missing_since_.find(path);
      if (miss != pin_missing_since_.end()) {
        if (!it->second.page_local && it->second.page != current_page_) {
          it->second.page = current_page_;
          it->second.has_pos = false;
          it->second.path = path;
          ++float_reclaimed;
        }
        pin_missing_since_.erase(miss);
      } else {
        pin_missing_since_.erase(path);
      }
      continue;
    }
    auto miss = pin_missing_since_.find(path);
    if (miss == pin_missing_since_.end()) {
      pin_missing_since_[path] = now;
      continue;
    }
    if (now - miss->second < kStickyGraceMs) {
      continue;
    }
    pin_missing_since_.erase(miss);

    const std::wstring replacement = find_desktop_replacement(path);
    const std::wstring replacement_key =
        replacement.empty() ? std::wstring{} : NormalizePinKey(replacement);
    if (!replacement.empty() && replacement_key != path_key &&
        float_placements_.find(replacement_key) == float_placements_.end() &&
        !FindPin(pins_, replacement)) {
      LogLine(L"[float] sticky prune retarget: %s -> %s", path.c_str(),
              replacement.c_str());
      RetargetFloatPlacement(&float_placements_, path, replacement);
      ++float_retargeted;
      continue;
    }

    LogLine(L"[float] sticky prune drop: %s", path.c_str());
    float_placements_.erase(key);
    ++float_dropped;
  }

  if (dropped > 0 || retargeted > 0 || float_dropped > 0 ||
      float_retargeted > 0 || float_reclaimed > 0) {
    if (dropped > 0 || retargeted > 0) {
      BumpPinsEpoch();
      SavePins(pins_);
    }
    if (retargeted > 0 || float_dropped > 0 || float_retargeted > 0 ||
        float_reclaimed > 0) {
      SaveFloatPlacements(float_placements_);
    }
    if (dropped > 0 || retargeted > 0) {
      PersistLayouts();
    }
    RefreshDesktopIcons();
    LogLine(L"[pin] sticky prune dropped=%d retargeted=%d float_dropped=%d "
            L"float_retargeted=%d float_reclaimed=%d",
            dropped, retargeted, float_dropped, float_retargeted,
            float_reclaimed);
  }
}

void App::RefreshDesktopIcons() {
  // Synchronous entry (explicit user mutations: pin/unpin/paste/delete/
  // organize tail). Any background scan still in flight predates this
  // state — invalidate it so its result cannot overwrite this refresh.
  desktop_scan_coalescer_.Invalidate();
  RefreshDesktopIconsImpl(nullptr, nullptr);
}

void App::InvalidateDesktopApplyCaches() {
  fence_apply_cache_.clear();
  public_apply_cache_valid_ = false;
}

void App::RefreshDesktopIconsImpl(
    std::vector<DesktopItem>* pre_items,
    std::unordered_map<std::wstring, std::vector<DesktopItem>>* pre_portal) {
  // Coalescing (audit #32):
  //  1. Re-entrant calls (a SetItems/Present callback asking for a
  //     refresh mid-refresh) merge into at most 2 reruns after the
  //     current pass instead of nesting full rebuilds.
  //  2. A call whose inputs are identical to the last full pass and
  //     that arrives within 2s of it skips the rebuild entirely
  //     (burst callers: watch tick + shell notify + organize tail).
  //     The fingerprint covers every input the body reads; the only
  //     changes it cannot see are off-desktop pinned files and portal
  //     folder contents changing on disk, and the 2s bound caps how
  //     long those can go unnoticed (the next call after the window
  //     always runs full). A dirty fence layer also forces a full
  //     pass, so skipping can never swallow a needed Present.
  static bool in_refresh = false;
  static bool pending = false;
  static uint64_t last_fingerprint = 0;
  static ULONGLONG last_full_ms = 0;
  if (in_refresh) {
    pending = true;
    return;
  }
  in_refresh = true;
  int reruns = 0;
  // The pre-scanned enumeration (background shell-notify scan) is
  // consumed by the first pass only; a re-entrant rerun rescans
  // synchronously so it cannot apply the same stale snapshot twice.
  bool use_pre_items = pre_items != nullptr;
refresh_body:
  pending = false;
  {
  // Owning snapshot: the organize worker can invalidate the scan cache
  // underneath — a reference would dangle. RebuildDockItems and
  // RebuildPublicItems reuse &items (no 2nd/3rd scan or cache copy).
  std::vector<DesktopItem> items =
      use_pre_items ? std::move(*pre_items) : ScanDesktopItems();
  use_pre_items = false;
  // Keep the synchronous readers' flag correct even on a skipped pass.
  public_visible_ = !icons_visible_intent_;
  {
    uint64_t fp = 1469598103934665603ull;
    auto mix = [&fp](const void* data, size_t len) {
      const auto* p = static_cast<const unsigned char*>(data);
      for (size_t i = 0; i < len; ++i) {
        fp ^= p[i];
        fp *= 1099511628211ull;
      }
    };
    auto mix_w = [&mix](const std::wstring& v) {
      mix(v.data(), v.size() * sizeof(wchar_t));
      const wchar_t sep = L'\n';
      mix(&sep, sizeof(sep));
    };
    auto mix_s = [&mix](const std::string& v) {
      mix(v.data(), v.size());
      const char sep = '\n';
      mix(&sep, sizeof(sep));
    };
    auto mix_i = [&mix](long long v) { mix(&v, sizeof(v)); };
    mix_i(static_cast<long long>(items.size()));
    for (const auto& it : items) {
      mix_w(it.path);
      mix_w(it.name);
      mix_i(it.is_link ? 1 : 0);
    }
    mix_i(static_cast<long long>(pins_.size()));
    for (const auto& kv : pins_) {
      mix_w(kv.first);
      mix_s(kv.second);
    }
    mix_i(static_cast<long long>(fences_.size()));
    bool any_layer_dirty = false;
    for (const auto& f : fences_) {
      if (!f) {
        mix_i(-1);
        continue;
      }
      mix_s(f->Id());
      mix_w(f->PortalPath());
      mix_w(f->PortalBrowsePath());
      mix_i(f->IconSizePx());
      mix_i(f->Page());
      mix_s(f->TabGroup());
      mix_i(f->TabActive() ? 1 : 0);
      if (f->LayerDirty()) {
        any_layer_dirty = true;
      }
    }
    for (const auto& v : prefs_.exclude_patterns) {
      mix_w(v);
    }
    for (const auto& v : prefs_.dock_items) {
      mix_w(v);
    }
    mix_i(prefs_.enable_public_desktop ? 1 : 0);
    mix_i(icons_visible_intent_ ? 1 : 0);
    mix_i(current_page_);
    mix_i(fences_hidden_ ? 1 : 0);
    mix_i(peek_active_ ? 1 : 0);
    mix_i(static_cast<long long>(float_placements_.size()));
    for (const auto& kv : float_placements_) {
      mix_w(kv.first);
      mix_i(kv.second.page);
      mix_i(kv.second.has_pos ? 1 : 0);
      mix_i(kv.second.page_local ? 1 : 0);
      mix(&kv.second.rx, sizeof(kv.second.rx));
      mix(&kv.second.ry, sizeof(kv.second.ry));
    }
    const ULONGLONG now_ms = GetTickCount64();
    if (fp == last_fingerprint && last_full_ms != 0 &&
        now_ms - last_full_ms < 2000 && !any_layer_dirty &&
        (public_visible_ || !public_host_.HasItems())) {
      goto refresh_done;  // inputs unchanged: skip rebuild + Present
    }
    last_fingerprint = fp;
    last_full_ms = now_ms;
  }
  // Pin-only fence membership (Python get_virtual_items_for_fence). Rule
  // matching is for 一键整理 / auto-pin — not live display — so unpinned
  // desktop files can surface as public/loose floats (P0-2/P0-3).
  // One NormalizePinKey per desktop item: build by_fence + scanned + float
  // icon paths together (was 2–3 passes of FindPin/normalize).
  std::unordered_set<std::string> live_fence_ids;
  live_fence_ids.reserve(fences_.size() * 2 + 4);
  for (const auto& f : fences_) {
    if (f && !f->Id().empty()) {
      live_fence_ids.insert(f->Id());
    }
  }
  std::unordered_map<std::string, std::vector<DesktopItem>> by_fence;
  std::unordered_set<std::wstring> scanned;
  scanned.reserve(items.size() * 2 + pins_.size() + 8);
  std::vector<std::wstring> unpinned_paths;
  unpinned_paths.reserve(items.size());
  std::vector<std::wstring> dead_pin_paths;
  for (const auto& it : items) {
    const std::wstring key = NormalizePinKey(it.path);
    scanned.insert(key);
    auto pit = pins_.find(key);
    if (pit == pins_.end() || pit->second.empty()) {
      unpinned_paths.push_back(it.path);
      continue;
    }
    std::string target = pit->second;
    if (target == "system_software") {
      target = "system_software_side";
    }
    // Stale fence_id (partition deleted): drop pin so the icon resurfaces as
    // a public float instead of vanishing from every layer (Fences).
    if (live_fence_ids.find(target) == live_fence_ids.end()) {
      dead_pin_paths.push_back(it.path);
      unpinned_paths.push_back(it.path);
      continue;
    }
    by_fence[target].push_back(it);
  }
  // Python get_virtual_items_for_fence walks the stored pin list directly, so
  // paths outside the desktop folder still render in a fence. Mirror that:
  // append pinned files the desktop scan cannot see (existing, non-namespace).
  for (const auto& kv : pins_) {
    const std::wstring& path = kv.first;
    if (path.empty() || kv.second.empty()) {
      continue;
    }
    if (path.find(L"::") != std::wstring::npos) {
      continue;  // shell namespace item (此电脑 / 回收站), not a file path
    }
    // pins_ keys are already NormalizePinKey'd (SetPin).
    if (scanned.find(path) != scanned.end()) {
      continue;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
      continue;
    }
    DesktopItem extra;
    extra.path = path;
    {
      ULARGE_INTEGER mtime{};
      mtime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
      mtime.HighPart = fad.ftLastWriteTime.dwHighDateTime;
      ULARGE_INTEGER size{};
      size.LowPart = fad.nFileSizeLow;
      size.HighPart = fad.nFileSizeHigh;
      extra.icon_fingerprint = DesktopIconFingerprintFromStat(
          path, mtime.QuadPart, size.QuadPart, fad.dwFileAttributes);
    }
    const size_t slash = path.find_last_of(L"\\/");
    extra.name = (slash != std::wstring::npos && slash + 1 < path.size())
                     ? path.substr(slash + 1)
                     : path;
    const size_t dot = extra.name.rfind(L'.');
    if (dot != std::wstring::npos && dot > 0 &&
        (_wcsicmp(extra.name.c_str() + dot, L".lnk") == 0 ||
         _wcsicmp(extra.name.c_str() + dot, L".url") == 0)) {
      extra.is_link = true;
      extra.name.resize(dot);
    }
    // Cached shell display name (same store as ScanDesktopItems).
    if (extra.is_link) {
      ULARGE_INTEGER mtime{};
      mtime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
      mtime.HighPart = fad.ftLastWriteTime.dwHighDateTime;
      extra.name =
          ResolveCachedLinkDisplayName(path, extra.name, mtime.QuadPart);
    }
    std::string target = kv.second;
    if (target == "system_software") {
      target = "system_software_side";
    }
    if (live_fence_ids.find(target) == live_fence_ids.end()) {
      dead_pin_paths.push_back(path);
      continue;
    }
    by_fence[target].push_back(std::move(extra));
  }
  if (!dead_pin_paths.empty()) {
    for (const auto& p : dead_pin_paths) {
      ClearPin(&pins_, p);
    }
    BumpPinsEpoch();
    SavePins(pins_);
    LogLine(L"[pin] dropped %d stale fence_id pin(s)",
            static_cast<int>(dead_pin_paths.size()));
  }

  // Prefer in-memory prefs — LoadExcludePatterns() re-reads app_prefs.json
  // from disk (portal fence × every RefreshDesktopIcons).
  std::vector<std::wstring> excludes = prefs_.exclude_patterns;
  if (excludes.empty()) {
    excludes = DefaultExcludePatterns();
  }
  std::vector<std::pair<std::wstring, int>> icon_jobs;
  // Prune apply-cache entries for fences that no longer exist.
  for (auto cit = fence_apply_cache_.begin();
       cit != fence_apply_cache_.end();) {
    bool alive = false;
    for (const auto& f : fences_) {
      if (f && f.get() == cit->second.fence_ptr) {
        alive = true;
        break;
      }
    }
    cit = alive ? std::next(cit) : fence_apply_cache_.erase(cit);
  }
  // Incremental fence apply: when the computed membership and every
  // input SetItems' result depends on (icon size, DPI, sort, pin order,
  // portal target) are identical to the last push, skip SetItems — its
  // own early-out still copied all_items_ and an item snapshot per
  // fence per refresh. A dirty layer never skips, so a needed Present
  // cannot be swallowed. Icon jobs are enqueued either way (cold icons
  // may still be filling; the preload worker dedupes cached ones).
  auto apply_fence_items = [this, &icon_jobs](
                               FenceWindow* fence,
                               std::vector<DesktopItem> next,
                               const std::wstring& portal_key) {
    const int sz = fence->IconSizePx();
    for (const auto& item : next) {
      icon_jobs.emplace_back(item.path, sz);
    }
    if (fence->Id().empty()) {
      fence->SetItems(std::move(next));
      return;
    }
    uint64_t pin_hash = desktop_refresh::kFnvSeed;
    for (const auto& p : fence->PinOrder()) {
      pin_hash = desktop_refresh::MixWide(pin_hash, p);
    }
    auto cit = fence_apply_cache_.find(fence->Id());
    if (cit != fence_apply_cache_.end() && !fence->LayerDirty()) {
      const FenceApplyCacheEntry& e = cit->second;
      bool same = e.fence_ptr == fence && e.icon_px == sz &&
                  e.dpi == app_dpi_ && e.pin_order_hash == pin_hash &&
                  e.sort_by == fence->SortBy() &&
                  e.sort_desc == fence->SortDescending() &&
                  e.portal_key == portal_key &&
                  e.items.size() == next.size();
      for (size_t i = 0; same && i < next.size(); ++i) {
        same = e.items[i].is_link == next[i].is_link &&
               e.items[i].name == next[i].name &&
               !iconfp::ProvesChange(e.items[i].icon_fingerprint,
                                     next[i].icon_fingerprint) &&
               desktop_refresh::PathIdentityEqual(e.items[i].path,
                                                  next[i].path);
      }
      if (same) {
        return;  // membership unchanged: no SetItems rebuild
      }
    }
    FenceApplyCacheEntry entry;
    entry.fence_ptr = fence;
    entry.icon_px = sz;
    entry.dpi = app_dpi_;
    entry.pin_order_hash = pin_hash;
    entry.sort_by = fence->SortBy();
    entry.sort_desc = fence->SortDescending();
    entry.portal_key = portal_key;
    entry.items = next;
    fence_apply_cache_[fence->Id()] = std::move(entry);
    fence->SetItems(std::move(next));
  };
  for (auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    // Portal must be a real folder. Page names / titles wrongly saved as
    // "portal" used to empty the fence and skip pin-based icons.
    const std::wstring& portal = fence->PortalPath();
    bool portal_ok = false;
    if (!portal.empty()) {
      const DWORD attr = GetFileAttributesW(portal.c_str());
      portal_ok = attr != INVALID_FILE_ATTRIBUTES &&
                  (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
      if (!portal_ok) {
        fence->SetPortalPath(L"");
      }
    }
    if (portal_ok) {
      // Browse cwd when drilled into a subfolder (Fences Folder Portal).
      const std::wstring browse = fence->PortalBrowsePath();
      const std::wstring& scan_dir = browse.empty() ? portal : browse;
      std::vector<DesktopItem> portal_items;
      auto pit = pre_portal ? pre_portal->find(scan_dir)
                            : std::unordered_map<
                                  std::wstring,
                                  std::vector<DesktopItem>>::iterator{};
      if (pre_portal && pit != pre_portal->end()) {
        portal_items = std::move(pit->second);
        pre_portal->erase(pit);
      } else {
        // No background enumeration for this portal (appeared after the
        // snapshot, or synchronous refresh): scan here as before.
        portal_items = ScanPortalItems(scan_dir, excludes);
      }
      apply_fence_items(fence.get(), std::move(portal_items), scan_dir);
      continue;
    }
    auto it = by_fence.find(fence->Id());
    if (it != by_fence.end()) {
      apply_fence_items(fence.get(), std::move(it->second), L"");
    } else {
      apply_fence_items(fence.get(), {}, L"");
    }
  }
  RebuildDockItems(&items);
  // One icon truth: floats only when Explorer icons are hidden (Fences).
  // enable_public_desktop controls cross-page sharing inside RebuildPublicItems.
  const bool want_floats = !icons_visible_intent_;
  public_visible_ = want_floats;
  if (want_floats) {
    RebuildPublicItems(&items);
    // RebuildPublicItems already hides/shows based on whether any float is
    // left; showing unconditionally resurrected an empty header plate.
    public_host_.SetVisible(public_host_.HasItems());
    // Loose floats share the Explorer icon grid size.
    const int pub_sz = QueryIconGridMetrics().icon_size;
    for (const auto& path : unpinned_paths) {
      icon_jobs.emplace_back(path, pub_sz);
    }
  } else {
    public_host_.SetItems({});
    public_host_.Hide();
    public_apply_cache_valid_ = false;
  }
  // STA worker fills cold icons after fence+public SetItems (UI stays snappy).
  if (message_hwnd_) {
    PreloadIconsAsync(icon_jobs, message_hwnd_, kDeskTidyMsgIconsPreloaded);
  } else {
    PreloadIconsParallel(icon_jobs);
  }
  // Do not WarmLayerOffscreen here — Show/-32000/Hide races SetPage and can
  // leave off-page fences IsWindowVisible (ghost under apps). Hide instead.
  HideOffPageFences();
  }  // refresh body block (see coalescing note at the top)
refresh_done:
  if (pending && ++reruns <= 2) {
    goto refresh_body;
  }
  in_refresh = false;
}

void App::RefreshIconGrids() {
  // P2-17: Explorer icon size / spacing changed — re-read the live grid metrics
  // and push them to every fence (public host re-queries inside SetItems).
  InvalidateIconGridMetricsCache();
  const IconGridMetrics m = QueryIconGridMetrics();
  for (auto& fence : fences_) {
    if (fence) {
      fence->SetIconGrid(m);
    }
  }
}

void App::RefreshOverlays() {
  // Throttle: WM_DWMCOMPOSITIONCHANGED fires in bursts on hybrid-GPU adapter
  // flapping — a full sweep of every overlay per event would peg the UI thread.
  const ULONGLONG now = GetTickCount64();
  if (now - last_overlay_refresh_ < 600) {
    return;
  }
  last_overlay_refresh_ = now;
  // Re-upload every visible layered overlay. Hybrid-GPU (Optimus/AMD switchable)
  // and DWM reconnects (RDP / driver reset) drop previously uploaded pixels
  // while the window stays "visible" — a fresh ULW blit recovers it.
  for (auto& fence : fences_) {
    if (fence) {
      fence->RefreshLayer();
    }
  }
  if (dock_.Hwnd() && IsWindowVisible(dock_.Hwnd())) {
    dock_.RefreshLayer();
  }
  if (dynamic_island_.Hwnd() && IsWindowVisible(dynamic_island_.Hwnd())) {
    dynamic_island_.RefreshLayer();
  }
  if (public_host_.Hwnd() && IsWindowVisible(public_host_.Hwnd())) {
    public_host_.RefreshLayer();
  }
}

void App::RebuildDockItems(const std::vector<DesktopItem>* pre_scanned) {
  std::vector<DesktopItem> dock_items;
  // P1-10: prefer prefs_.dock_items (Python dock.items); legacy pin scan fallback.
  if (!prefs_.dock_items.empty()) {
    for (const auto& path : prefs_.dock_items) {
      if (path.empty() ||
          GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      DesktopItem it;
      it.path = path;
      it.name = path;
      it.icon_fingerprint = DesktopIconFingerprintForPath(path);
      const size_t slash = path.find_last_of(L"\\/");
      if (slash != std::wstring::npos && slash + 1 < path.size()) {
        it.name = path.substr(slash + 1);
      }
      const size_t dot = it.name.rfind(L'.');
      if (dot != std::wstring::npos && dot > 0) {
        const std::wstring ext = it.name.substr(dot);
        if (_wcsicmp(ext.c_str(), L".lnk") == 0 ||
            _wcsicmp(ext.c_str(), L".url") == 0) {
          it.is_link = true;
          it.name.resize(dot);
        }
      }
      if (it.is_link) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        ULONGLONG mtime_q = 0;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
          ULARGE_INTEGER mtime{};
          mtime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
          mtime.HighPart = fad.ftLastWriteTime.dwHighDateTime;
          mtime_q = mtime.QuadPart;
        }
        it.name = ResolveCachedLinkDisplayName(path, it.name, mtime_q);
      }
      dock_items.push_back(std::move(it));
    }
  } else {
    // Reuse the caller's enumeration when present: ScanDesktopItems()
    // here was a warm-cache whole-list copy on every refresh.
    std::vector<DesktopItem> owned;
    const std::vector<DesktopItem>* items_ptr = pre_scanned;
    if (!items_ptr) {
      owned = ScanDesktopItems();
      items_ptr = &owned;
    }
    for (const auto& it : *items_ptr) {
      if (!it.is_link) {
        continue;
      }
      const std::string target =
          ResolveFenceId(it.path, it.is_link, pins_, rules_, "system_software",
                         "system_docs");
      if (target != "system_software" && target != "system_software_side") {
        continue;
      }
      dock_items.push_back(it);
      if (dock_items.size() >= 8) {
        break;
      }
    }
  }
  // Skip SetItems when membership is unchanged (every RefreshDesktopIcons used
  // to re-LoadItemIcon the dock even with identical paths).
  if (DesktopItemListsIdentityEqual(dock_items, last_dock_items_)) {
    return;
  }
  last_dock_items_ = dock_items;
  dock_.SetItems(std::move(dock_items));
}

void App::SyncFenceTabGroups() {
  // Group members by tab_group, preserving layout order so the tab strip is
  // stable across reloads. Empty group = standalone fence (no tab strip).
  std::unordered_map<std::string, std::vector<size_t>> groups;
  for (size_t i = 0; i < fences_.size(); ++i) {
    if (!fences_[i] || fences_[i]->TabGroup().empty()) {
      continue;
    }
    groups[fences_[i]->TabGroup()].push_back(i);
  }
  for (auto& kv : groups) {
    auto& members = kv.second;
    if (members.size() < 2) {
      fences_[members[0]]->SetTabGroup("");
      fences_[members[0]]->SetTabActive(false);
      fences_[members[0]]->SetTabEntries({});
      continue;
    }
    // Exactly one active member; default to the first if the persisted flag is
    // missing or somehow set on several (older / hand-edited layout.json).
    int active_pos = -1;
    for (size_t k = 0; k < members.size(); ++k) {
      if (fences_[members[k]]->TabActive()) {
        active_pos = static_cast<int>(k);
        break;
      }
    }
    if (active_pos < 0) {
      active_pos = 0;
      fences_[members[0]]->SetTabActive(true);
    }
    std::vector<FenceWindow::TabEntry> entries;
    entries.reserve(members.size());
    for (size_t k = 0; k < members.size(); ++k) {
      FenceWindow* f = fences_[members[k]].get();
      // Non-active members must not claim the active flag — reconcile here so a
      // stale layout.json cannot show two panels at once.
      const bool is_active = static_cast<int>(k) == active_pos;
      if (f->TabActive() != is_active) {
        f->SetTabActive(is_active);
      }
      FenceWindow::TabEntry e;
      e.fence_id = f->Id();
      e.label = f->TabTitle().empty() ? f->Title() : f->TabTitle();
      e.active = is_active;
      entries.push_back(std::move(e));
    }
    // Every member gets the same strip so whichever one is visible (only the
    // active one is) still renders the group's tabs.
    for (size_t idx : members) {
      fences_[idx]->SetTabEntries(entries);
    }
  }
}

void App::JoinFenceTabGroup(FenceWindow* fence) {
  if (!fence) {
    return;
  }
  const std::string self_id = fence->Id();
  const std::wstring self_title = fence->Title();
  // Candidates: other fences visible on at least one of this fence's pages.
  // Grouping across pages would make the tab strip appear/disappear as the
  // user switches pages, so membership stays page-compatible.
  std::vector<std::string> candidate_ids;
  std::vector<std::wstring> labels;
  for (auto& f : fences_) {
    if (!f || f.get() == fence) {
      continue;
    }
    bool shared_page = false;
    for (int p : fence->Pages()) {
      if (f->OnPage(p)) {
        shared_page = true;
        break;
      }
    }
    if (!shared_page) {
      continue;
    }
    candidate_ids.push_back(f->Id());
    labels.push_back(f->Title());
  }
  if (candidate_ids.empty()) {
    ShowToast(Tr("toast_no_merge_fence"));
    return;
  }

  std::string picked_id;
  MistWebDialog dlg;
  dlg.owner = settings_.Hwnd();
  dlg.user_data_subdir = L"webview2-tabgroup";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\pick_list.html");
  if (dlg.html_path.empty()) {
    ShowToast(Tr("toast_pick_list_missing"));
    return;
  }
  dlg.build_state = [&]() {
    std::wstring json = L"{\"type\":\"state\",\"title\":\"";
    json += MistJsonEscape(L"合并到标签组");
    json += L"\",\"hint\":\"";
    json += MistJsonEscape(L"选择要与「" + self_title + L"」合并的分区");
    json += L"\",\"open_label\":\"";
    json += MistJsonEscape(L"合并");
    json += L"\",\"allow_new\":false,\"sel\":0,\"items\":[";
    for (size_t i = 0; i < labels.size(); ++i) {
      if (i) {
        json += L',';
      }
      json += L'"';
      json += MistJsonEscape(labels[i]);
      json += L'"';
    }
    json += L"]}";
    return json;
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"open") {
      const int index = MistJsonIntField(json, L"index", -1);
      if (index >= 0 && index < static_cast<int>(candidate_ids.size())) {
        picked_id = candidate_ids[static_cast<size_t>(index)];
        return true;
      }
      return false;
    }
    if (id == L"cancel") {
      return true;
    }
    return false;
  };
  MistWebDialogRun(&dlg, L"合并到标签组", 480, 400);
  if (picked_id.empty()) {
    return;
  }

  // Re-resolve both self and target in case `fences_` was rebuilt while the
  // modal dialog pumped messages (display change / snapshot restore).
  fence = nullptr;
  FenceWindow* target = nullptr;
  for (auto& f : fences_) {
    if (!f) {
      continue;
    }
    if (f->Id() == self_id) {
      fence = f.get();
    } else if (f->Id() == picked_id) {
      target = f.get();
    }
  }
  if (!fence || !target || fence == target) {
    return;
  }
  std::string group = target->TabGroup();
  if (group.empty()) {
    group = target->Id();
    target->SetTabGroup(group);
  }
  fence->SetTabGroup(group);
  // The target stays the visible member; the joining fence becomes a tab.
  fence->SetTabActive(false);
  if (target->TabGroup() == group && !target->TabActive()) {
    target->SetTabActive(true);
  }
  // Align the newcomer's geometry with the target so the group occupies one
  // seat — otherwise the hidden member would keep a stale rectangle.
  FenceLayout tl = target->CurrentLayout();
  FenceLayout fl = fence->CurrentLayout();
  fl.x = tl.x;
  fl.y = tl.y;
  fl.w = tl.w;
  fl.h = tl.h;
  fence->ApplyLayoutGeometry(fl);
  SyncFenceTabGroups();
  ApplyPageVisibility();
  PersistLayouts();
  PushExtensionSettings();
}

void App::LeaveFenceTabGroup(FenceWindow* fence) {
  if (!fence || fence->TabGroup().empty()) {
    return;
  }
  const std::string old_group = fence->TabGroup();
  fence->SetTabGroup("");
  fence->SetTabActive(false);
  // If the leaver was the active member, promote another remaining member so
  // the group never ends up with everything hidden.
  bool group_has_active = false;
  FenceWindow* first_left = nullptr;
  for (auto& f : fences_) {
    if (!f || f->TabGroup() != old_group) {
      continue;
    }
    if (!first_left) {
      first_left = f.get();
    }
    if (f->TabActive()) {
      group_has_active = true;
    }
  }
  if (!group_has_active && first_left) {
    first_left->SetTabActive(true);
  }
  SyncFenceTabGroups();
  ApplyPageVisibility();
  PersistLayouts();
  PushExtensionSettings();
}

void App::ActivateFenceTab(const std::string& fence_id) {
  if (fence_id.empty()) {
    return;
  }
  // Find the group of the clicked fence, then flip active flags within it.
  std::string group;
  FenceWindow* prev_active = nullptr;
  for (auto& f : fences_) {
    if (f && f->Id() == fence_id) {
      group = f->TabGroup();
      break;
    }
  }
  if (group.empty()) {
    return;
  }
  for (auto& f : fences_) {
    if (f && f->TabGroup() == group && f->TabActive()) {
      prev_active = f.get();
      break;
    }
  }
  FencePageGeometry active_geo{};
  const bool have_geo = prev_active != nullptr;
  if (have_geo) {
    active_geo = prev_active->GeometryForPage(current_page_);
  }
  for (auto& f : fences_) {
    if (!f || f->TabGroup() != group) {
      continue;
    }
    const bool now_active = (f->Id() == fence_id);
    f->SetTabActive(now_active);
    if (have_geo && f.get() != prev_active) {
      f->ApplyPageGeometry(active_geo, /*present=*/now_active);
    }
  }
  SyncFenceTabGroups();
  ApplyPageVisibility();
  PersistLayouts();
}

void App::ApplyPageVisibility() {
  if (peek_active_) {
    return;
  }
  // Tabbed fences: only the active member of a group may be shown. Compute the
  // suppressed set once so the Show/Hide loop below stays a single pass.
  std::unordered_set<FenceWindow*> tab_hidden;
  for (auto& fence : fences_) {
    if (fence && !fence->TabGroup().empty() && !fence->TabActive()) {
      tab_hidden.insert(fence.get());
    }
  }
  // Non-page-switch paths (peek end, show_fences toggle): still OK to Show/Hide
  // individually. Page clicks go through SetPage's OverlayWindowBatch.
  for (auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    // icons_visible_intent_: stock desktop — keep fences off DefView.
    if (!fences_hidden_ && !icons_visible_intent_ &&
        fence->VisibleOnPage(current_page_) &&
        tab_hidden.find(fence.get()) == tab_hidden.end()) {
      fence->Show();
    } else {
      fence->HideTransient();
    }
  }
  // 旧版右侧页签栏已整体移除：分页器由宠物 Dock 或右侧灵动岛承载。
  dynamic_island_.SetPages(page_names_, current_page_);
  // 灵动岛为系统默认组件：始终显示，仅当宠物接管分页时让位。
  dynamic_island_.SetVisible(IslandShouldShow());
  if (!icons_visible_intent_ && dock_visible_ && dock_.HasItems() &&
      (!dock_.Hwnd() || !IsWindowVisible(dock_.Hwnd()))) {
    dock_.Show();
  } else if (icons_visible_intent_) {
    dock_.SetVisible(false);
  }
  if (!icons_visible_intent_ && pet_visible_ &&
      (!pet_.Hwnd() || !IsWindowVisible(pet_.Hwnd()))) {
    pet_.Show();
  } else if (icons_visible_intent_) {
    pet_.SetVisible(false);
  }
  if (!icons_visible_intent_ && public_visible_ && public_host_.HasItems() &&
      (!public_host_.Hwnd() || !IsWindowVisible(public_host_.Hwnd()))) {
    public_host_.Show();
  }
}

void App::SetPage(int page) {
  if (page < 0) {
    page = 0;
  }
  const int max_page = (std::max)(0, static_cast<int>(page_names_.size()) - 1);
  if (page > max_page) {
    page = max_page;
  }
  if (page == current_page_) {
    dynamic_island_.SetCurrentPage(current_page_);
    // AIGC START
    // Re-click current page (esp.「文档」): lift fences buried under DefView
    // after organize — same cure as desktop-FG restore after 微信截图.
    if (!DesktopChromeHealthy()) {
      ScheduleDesktopBandRestore();
    }
    // AIGC END
    return;
  }
  current_page_ = page;
  dynamic_island_.SetPages(page_names_, current_page_);
  {
    std::vector<DynamicIsland::ToolEntry> island_tools;
    island_tools.push_back({L"search", L"搜索"});
    island_tools.push_back({L"organize", L"整理"});
    if (prefs_.notepad_enabled) {
      island_tools.push_back({L"note", L"笔记"});
    }
    if (prefs_.calculator_enabled && prefs_.calculator_on_bar) {
      island_tools.push_back({L"calculator", L"计算器"});
    }
    if (prefs_.record_enabled && prefs_.record_on_bar) {
      island_tools.push_back({L"record", L"录屏"});
    }
    if (prefs_.totp_widget_enabled) {
      island_tools.push_back({L"totp", L"验证"});
    }
    if (prefs_.ssh_terminal_enabled) {
      island_tools.push_back({L"ssh", L"终端"});
    }
    dynamic_island_.SetTools(std::move(island_tools));
  }
  if (IslandShouldShow() && dynamic_island_.Hwnd() &&
      IsWindowVisible(dynamic_island_.Hwnd())) {
    dynamic_island_.AttachToDesktopLayer();
  }
  if (!icons_visible_intent_ && totp_widget_.IsVisible() &&
      totp_widget_.Hwnd() && IsWindowVisible(totp_widget_.Hwnd())) {
    totp_widget_.AttachToDesktopLayer();
  }
  pet_.SetPages(page_names_, current_page_);
  settings_.SetCurrentPage(current_page_, settings_.IsOpen());

  if (message_hwnd_) {
    KillTimer(message_hwnd_, kTimerWarmFences);
  }

  // Fences-class 零闪烁切页：先显后隐 + 预先就绪位图 + 同步刷新公共区，杜绝桌面底色裸露与48ms二次重绘跳变
  std::vector<FenceWindow*> leavers;
  std::vector<FenceWindow*> arrivals;
  for (auto& fence : fences_) {
    if (!fence || !fence->Hwnd()) continue;
    const bool want = !fences_hidden_ && !icons_visible_intent_ &&
                      !peek_active_ && fence->VisibleOnPage(current_page_) &&
                      (fence->TabGroup().empty() || fence->TabActive());
    if (want) {
      arrivals.push_back(fence.get());
    } else {
      if (IsWindowVisible(fence->Hwnd()) || IsIconic(fence->Hwnd())) {
        leavers.push_back(fence.get());
      }
    }
  }

  // 1. 预先更新并显示入场分区（Arrivals）：隐藏窗先设几何但不提前 ULW，由 Show() 映射+落座后统一绘制。
  for (FenceWindow* fence : arrivals) {
    const FencePageGeometry geo = fence->GeometryForPage(current_page_);
    const bool already_vis =
        IsWindowVisible(fence->Hwnd()) && !IsIconic(fence->Hwnd());
    fence->ApplyPageGeometry(geo, /*present=*/already_vis);
    if (!fence->Show()) {
      fence->RefreshLayer();
    }
  }

  // 2. 同步更新公共区域浮层（取消48ms延迟计时器，彻底根除切页后的二次突兀闪烁）
  if (public_visible_) {
    RebuildPublicItems();
  }

  // 3. 入场分区全部就位后，再隐藏离场分区（Leavers）：新画面覆盖旧画面，桌面壁纸绝不暴露
  for (FenceWindow* fence : leavers) {
    fence->HideTransient();
  }

  // 4. 辅助控件状态平滑保持（原版桌面模式下不复活覆盖层）
  if (!icons_visible_intent_) {
    if (dock_visible_ && dock_.Hwnd() && dock_.HasItems() &&
        !IsWindowVisible(dock_.Hwnd())) {
      dock_.Show();
    }
    if (pet_visible_ && pet_.Hwnd() && !IsWindowVisible(pet_.Hwnd())) {
      pet_.Show();
    }
  }

  if (message_hwnd_) {
    KillTimer(message_hwnd_, kTimerReflowPublic);
  }

  SchedulePersistLayouts();
}

void App::ScheduleDesktopBandRestore() {
  if (!message_hwnd_) {
    return;
  }
  if (session_locked_ || !DesktopChromeMayRestack()) {
    return;
  }
  // After 账号浮窗 close, ignore desktop-FG restore briefly (avoids Raise).
  if (suppress_band_restore_until_ != 0 &&
      GetTickCount64() < suppress_band_restore_until_) {
    return;
  }
  band_restore_force_ = true;
  // Coalesce like Python/Fences: short settle after WorkerW changes. Keep the
  // budget small — 6×100ms full Raise+ULW under many apps made drags stutter.
  if (band_restore_left_ < 3) {
    band_restore_left_ = 3;
  }
  // Stamp the burst start here, not on the first extension: the budget can be
  // partly spent before ExtendBandSettleIfTransitioning ever runs, and the cap
  // must measure the whole transition.
  if (band_settle_started_ms_ == 0) {
    band_settle_started_ms_ = GetTickCount64();
  }
  SetTimer(message_hwnd_, kTimerBandSettle, 100, nullptr);
}

void App::ExtendBandSettleIfTransitioning() {
  // Win+D is a multi-frame transition: the shell re-composites the desktop and
  // re-orders Z between frames, and IsShowDesktopActive() flaps while the
  // minimise animation is still running. The fixed 3-tick budget can be spent
  // entirely inside that window, after which nothing re-seats the fences until
  // the 4s keepalive — and that keepalive takes the "apps quiet" shortcut when
  // a restored window briefly owns the foreground. Net effect: fences stay
  // hidden until the user touches the desktop again.
  //
  // Keep the settle alive for as long as the band state disagrees with what we
  // last seated. Bounded by kBandSettleMaxMs so a permanently flapping
  // IsShowDesktopActive() cannot spin the timer forever.
  if (!message_hwnd_ || band_restore_left_ <= 0) {
    return;
  }
  if (GetTickCount64() - band_settle_started_ms_ > kBandSettleMaxMs) {
    // Cap reached: stop extending AND clear the burst stamp, so the next Win+D
    // gets a fresh budget instead of inheriting an already-expired stamp.
    band_settle_started_ms_ = 0;
    return;
  }
  const bool show_desktop = QueryDesktopBandState().show_desktop;
  if (show_desktop != show_desktop_seated_) {
    band_restore_left_ = (std::max)(band_restore_left_, 2);
    SetTimer(message_hwnd_, kTimerBandSettle, 100, nullptr);
  }
}

void App::StartForegroundHook() {
  if (fg_hook_) {
    return;
  }
  g_app_for_hook = this;
  g_band_hwnd = message_hwnd_;
  fg_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                             nullptr, &App::ForegroundWinEvent, 0, 0,
                             WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  // Win+D is implemented by minimising every top-level window; Windows exposes
  // no "show desktop" notification, so polling Z-order is a heuristic that
  // misfires mid-animation (a minimising window is still visible and
  // non-zero-sized for a few frames). Watching MINIMIZESTART gives a real
  // edge: a burst of minimises ending with the desktop in front is Win+D.
  min_hook_ = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART,
                              EVENT_SYSTEM_MINIMIZEEND, nullptr,
                              &App::MinimizeWinEvent, 0, 0,
                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  if (!g_kb_hook) {
    g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, nullptr,
                                  0);
  }
}

void CALLBACK App::MinimizeWinEvent(HWINEVENTHOOK, DWORD event, HWND /*hwnd*/,
                                    LONG, LONG, DWORD, DWORD) {
  if (!g_app_for_hook || !g_app_for_hook->message_hwnd_) {
    return;
  }
  // Stay non-blocking: OUTOFCONTEXT callbacks must not touch Z-order or the
  // shell. Just nudge the band restore; it re-evaluates on its own tick.
  if (event == EVENT_SYSTEM_MINIMIZESTART) {
    PostMessageW(g_app_for_hook->message_hwnd_, kMsgBandRestore, 0, 0);
  } else if (event == EVENT_SYSTEM_MINIMIZEEND) {
    PostMessageW(g_app_for_hook->message_hwnd_, kMsgBandRestore, 0, 0);
  }
}

void App::StopForegroundHook() {
  if (fg_hook_) {
    UnhookWinEvent(fg_hook_);
    fg_hook_ = nullptr;
  }
  if (min_hook_) {
    UnhookWinEvent(min_hook_);
    min_hook_ = nullptr;
  }
  if (g_kb_hook) {
    UnhookWindowsHookEx(g_kb_hook);
    g_kb_hook = nullptr;
  }
  if (g_app_for_hook == this) {
    g_app_for_hook = nullptr;
  }
  if (g_band_hwnd == message_hwnd_) {
    g_band_hwnd = nullptr;
  }
}

void App::StartDesktopShellNotify() {
  StopDesktopShellNotify();
  if (!message_hwnd_) {
    return;
  }
  PIDLIST_ABSOLUTE desk = nullptr;
  PIDLIST_ABSOLUTE pub = nullptr;
  if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &desk)) &&
      desk) {
    shell_notify_pidls_[shell_notify_pidl_count_++] = desk;
  }
  if (SUCCEEDED(
          SHGetKnownFolderIDList(FOLDERID_PublicDesktop, 0, nullptr, &pub)) &&
      pub) {
    shell_notify_pidls_[shell_notify_pidl_count_++] = pub;
  }
  if (shell_notify_pidl_count_ <= 0) {
    return;
  }
  SHChangeNotifyEntry entries[2]{};
  for (int i = 0; i < shell_notify_pidl_count_; ++i) {
    entries[i].pidl = shell_notify_pidls_[i];
    entries[i].fRecursive = FALSE;
  }
  // Fences/Explorer model: membership changes arrive as shell notifications,
  // then one debounced rescan. Do NOT subscribe to SHCNE_UPDATEITEM — Explorer
  // copy/drag onto Desktop floods UPDATEITEM as file size grows, and each
  // event used to schedule a full fence/public rebuild (UI hitch).
  shell_notify_id_ = SHChangeNotifyRegister(
      message_hwnd_,
      SHCNRF_ShellLevel | SHCNRF_InterruptLevel | SHCNRF_NewDelivery,
      SHCNE_CREATE | SHCNE_DELETE | SHCNE_MKDIR | SHCNE_RMDIR |
          SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER | SHCNE_UPDATEDIR,
      kMsgShellNotify, shell_notify_pidl_count_, entries);
  if (!shell_notify_id_) {
    LogLine(L"[shell] SHChangeNotifyRegister failed err=%lu", GetLastError());
  }
}

void App::StopDesktopShellNotify() {
  if (shell_notify_id_) {
    SHChangeNotifyDeregister(shell_notify_id_);
    shell_notify_id_ = 0;
  }
  for (int i = 0; i < shell_notify_pidl_count_; ++i) {
    if (shell_notify_pidls_[i]) {
      CoTaskMemFree(shell_notify_pidls_[i]);
      shell_notify_pidls_[i] = nullptr;
    }
  }
  shell_notify_pidl_count_ = 0;
}

void App::ScheduleDesktopContentRefresh() {
  if (!message_hwnd_) {
    return;
  }
  // OnDesktopPaste already did an immediate RefreshDesktopIcons — suppress the
  // trailing SHChangeNotify rescan while Explorer's copy burst is still landing
  // (2-3 redundant full grid rescans made pasted icons flicker in/out). The
  // deadline is EXTENDED per suppressed notify, so it tracks the burst instead
  // of blindly dropping a fixed window: late CREATE/UPDATEDIR from a large
  // multi-file paste still trigger a rescan once the burst settles (they used
  // to be swallowed here and only showed up on the next ~10s PollChanged).
  const ULONGLONG now = GetTickCount64();
  if (now < g_paste_rescan_deadline) {
    g_paste_rescan_deadline = now + kPasteRescanSuppressMs;
    return;
  }
  // Coalesce multi-file CREATE/UPDATEDIR bursts from a folder→Desktop drop
  // (Fences-style: one rescan after the shell settles, not per-item).
  // Max-wait cap: a continuous churn (large copy) must not starve the
  // refresh forever by perpetually re-arming the trailing debounce.
  if (desktop_refresh_first_pending_ms_ == 0) {
    desktop_refresh_first_pending_ms_ = now;
  }
  const uint64_t delay = desktop_refresh::DebounceDelayMs(
      now, desktop_refresh_first_pending_ms_, 750, 2000);
  KillTimer(message_hwnd_, kTimerDesktopShell);
  SetTimer(message_hwnd_, kTimerDesktopShell,
           static_cast<UINT>(delay == 0 ? 1 : delay), nullptr);
}

void App::OnDesktopContentRefresh() {
  desktop_refresh_first_pending_ms_ = 0;
  // Enumeration (desktop + portal FS walks, rules reload) runs on a
  // worker; only the apply touches the UI thread. Previously the whole
  // scan+rebuild ran synchronously here, hitching the UI on every
  // shell-notify burst. Explicit mutations still refresh synchronously
  // via RefreshDesktopIcons(), which also invalidates any in-flight
  // background result so it cannot overwrite fresher state.
  //
  // 这里刻意**不**调用 OrganizeVirtual：规则（分类映射 / 扩展名 / 分区 kind）
  // 只在用户主动点「一键整理」「重新整理」时生效。监视桌面变化只负责让新图标
  // 出现，不替用户决定它属于哪个分区（监视恒开启，但永不自动套规则）。
  StartDesktopContentScan();
}

void App::StartDesktopContentScan() {
  const uint64_t token = desktop_scan_coalescer_.Request();
  if (token == 0) {
    return;  // scan in flight; this request is queued as one rerun
  }
  // Snapshot the enumeration inputs on the UI thread (portal dirs +
  // excludes); the worker only walks the filesystem.
  std::vector<std::wstring> portal_dirs;
  for (const auto& fence : fences_) {
    if (!fence || fence->PortalPath().empty()) {
      continue;
    }
    const std::wstring browse = fence->PortalBrowsePath();
    const std::wstring dir = browse.empty() ? fence->PortalPath() : browse;
    if (std::find(portal_dirs.begin(), portal_dirs.end(), dir) ==
        portal_dirs.end()) {
      portal_dirs.push_back(dir);
    }
  }
  std::vector<std::wstring> excludes = prefs_.exclude_patterns;
  if (excludes.empty()) {
    excludes = DefaultExcludePatterns();
  }
  InvalidateDesktopScanCache();
  InvalidatePortalScanCache();
  auto* result = new DesktopScanResult{};
  result->token = token;
  HWND msg_hwnd = message_hwnd_;
  ReapFinishedWorkers();
  workers_.emplace_back([result, portal_dirs = std::move(portal_dirs),
                         excludes = std::move(excludes), msg_hwnd]() {
    // STA: shell display-name resolution may touch shell extensions.
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    result->rules = LoadRules();
    result->items = ScanDesktopItems();
    for (const auto& dir : portal_dirs) {
      result->portal_items.emplace(dir, ScanPortalItems(dir, excludes));
    }
    if (hr == S_OK || hr == S_FALSE) {
      CoUninitialize();
    }
    if (!msg_hwnd ||
        !PostMessageW(msg_hwnd, kMsgDesktopScanDone, 0,
                      reinterpret_cast<LPARAM>(result))) {
      delete result;
    }
  });
}

void App::ApplyDesktopScanResult(DesktopScanResult* result) {
  if (!result) {
    return;
  }
  const auto done = desktop_scan_coalescer_.Complete(result->token);
  // Rules reload is independent of the scan snapshot: apply it even when
  // the enumeration is dropped as stale, so an external rules edit that
  // triggered this refresh is never lost to a racing sync refresh.
  rules_ = std::move(result->rules);
  if (done.apply) {
    RefreshDesktopIconsImpl(&result->items, &result->portal_items);
  }
  // else: a synchronous refresh already applied newer state; drop this
  // enumeration instead of overwriting it with an older snapshot.
  delete result;
  AfterDesktopContentRefresh();
  if (done.rerun) {
    StartDesktopContentScan();
  }
}

void App::AfterDesktopContentRefresh() {
  // Folder→Desktop copy churn can leave a mapped fence with an empty layered
  // buffer or buried under DefView. Only re-Present when dirty / buried —
  // SetItems already blitted membership changes (same-seat skip is the common
  // watch-refresh path).
  for (auto& fence : fences_) {
    if (!fence || !fence->Hwnd()) {
      continue;
    }
    if (fences_hidden_ || peek_active_ ||
        !fence->VisibleOnPage(current_page_)) {
      continue;
    }
    if (!IsWindowVisible(fence->Hwnd()) || IsIconic(fence->Hwnd())) {
      continue;
    }
    if (fence->LayerDirty() || !IsOverlayAboveDefView(fence->Hwnd())) {
      fence->RefreshLayer();
    }
  }
  // Under normal apps, healthy chrome stays quiet (Fences/Rainmeter). Only
  // re-arm band restore when burial / show-desktop needs a real seat flip.
  //
  // Compare against show_desktop_seated_ using the SAME expression
  // RestoreDesktopChrome() stores there. It stores `show_desktop`, which is
  // QueryDesktopBandState().show_desktop. The old expression here also gated
  // on !HasVisibleFullscreenCover(), so the two could never match and this
  // re-armed the settle timer forever — an endless restore loop.
  if (!DesktopChromeHealthy() ||
      QueryDesktopBandState().show_desktop != show_desktop_seated_) {
    ScheduleDesktopBandRestore();
  }
}

std::atomic<bool> g_fg_saw_desktop_or_own{false};

void CALLBACK App::ForegroundWinEvent(HWINEVENTHOOK, DWORD, HWND hwnd, LONG,
                                      LONG, DWORD, DWORD) {
  if (!g_app_for_hook || !g_app_for_hook->message_hwnd_ ||
      g_app_for_hook->session_locked_) {
    return;
  }
  if (hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) {
      g_fg_saw_desktop_or_own.store(true, std::memory_order_release);
    } else {
      wchar_t cls[32] = {};
      if (GetClassNameW(hwnd, cls, 32) > 0 &&
          (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"SHELLDLL_DefView") == 0)) {
        g_fg_saw_desktop_or_own.store(true, std::memory_order_release);
      }
    }
  }
  // OUTOFCONTEXT WinEvent must stay non-blocking. Calling
  // IsExplorerDesktopForeground / IsShowDesktopActive here walks HWND Z-order
  // and can deadlock when Office/Word spins up (UI freeze → apparent crash).
  PostMessageW(g_app_for_hook->message_hwnd_, kMsgFgChanged, 0, 0);
}

bool App::DesktopChromeMayRestack() const {
  // Market: while any owned modal owns FG chrome, do not raise/seat fences.
  if (settings_.IsOpen()) {
    return false;
  }
  return true;
}

bool App::DesktopChromeHealthy() const {
  // Peek / user-hide / stock-desktop: "healthy" means leave alone (do not resurrect here).
  if (peek_active_ || fences_hidden_ || icons_visible_intent_) {
    return true;
  }
  // The desktop is not showing (app in front, Task View / Alt+Tab switcher):
  // overlays are supposed to be behind it, so "buried" is not a fault and must
  // not trigger a restore loop. This gate belongs here, in the repair decision
  // — IsOverlayAboveDefView() itself reports the real Z order.
  if (!IsShowDesktopActive()) {
    return true;
  }
  // One DefView host lookup per pass — IsAttached/IsOverlayAbove used to each
  // call FindDefViewHost (N overlays × 2s/4s timers).
  const DefViewHost host = FindDefViewHost();
  auto mapped_attached = [&host](HWND hwnd) -> bool {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd) ||
        !IsAttachedToDesktop(hwnd, &host)) {
      return false;
    }
    // Fences/DeskFrame: DefView children ride Win+D with the shell — no
    // self-TOPMOST required (that was the old Progman-owned popup seat).
    return true;
  };
  for (const auto& fence : fences_) {
    if (!fence || !fence->Hwnd() || !fence->VisibleOnPage(current_page_)) {
      continue;
    }
    // Tabbed fences: a non-active member is deliberately hidden and shares its
    // group's seat. Counting it here would report "unhealthy" on every pass,
    // so the settle timer would keep re-raising chrome — which is exactly the
    // kind of Z-order churn that made Win+D restores flaky.
    if (!fence->TabGroup().empty() && !fence->TabActive()) {
      continue;
    }
    if (!mapped_attached(fence->Hwnd())) {
      return false;
    }
    // Attached + visible but under DefView/wallpaper → icons "gone" until
    // SetPage Raises. Treat as unhealthy so band restore can lift them.
    if (!IsOverlayAboveDefView(fence->Hwnd(), &host)) {
      return false;
    }
  }
  if (dock_visible_ && dock_.Hwnd() && dock_.HasItems() &&
      !mapped_attached(dock_.Hwnd())) {
    return false;
  }
  if (IslandShouldShow() && dynamic_island_.Hwnd() &&
      (!mapped_attached(dynamic_island_.Hwnd()) ||
       !IsOverlayAboveDefView(dynamic_island_.Hwnd(), &host))) {
    return false;
  }
  if (pet_visible_ && pet_.Hwnd() && !mapped_attached(pet_.Hwnd())) {
    return false;
  }
  if (pet_visible_ && pet_.ShouldShowPages() && pet_.PagesHwnd() &&
      !mapped_attached(pet_.PagesHwnd())) {
    return false;
  }
  if (public_visible_ && public_host_.Hwnd() && public_host_.HasItems() &&
      !mapped_attached(public_host_.Hwnd())) {
    return false;
  }
  // whole desktop chrome "unhealthy" and trigger a fence Raise over apps.
  return true;
}

void App::RestoreDesktopChrome() {
  // Always re-hide soft-parked pages first (even on the healthy early-out).
  // Off-page fences that stay mapped under DefView ghost when an app is FG.
  HideOffPageFences();

  // While settings is open, do NOT re-seat fences.
  if (session_locked_ || !DesktopChromeMayRestack()) {
    if (settings_.IsOpen() && settings_.Hwnd()) {
      SetWindowPos(settings_.Hwnd(), HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return;
  }

  // Market/Python keepalive raise_band=False: already seated → no Invalidate /
  // Show / Raise (system-dialog dismiss used to schedule 12 settle ticks and
  // flash the desktop on every no-op pass).
  // Rainmeter CheckDesktopState: re-seat only when show-desktop band toggles
  // (DefView TOPMOST on/off) or chrome is unhealthy. Ignore DefView TOPMOST
  // while a fullscreen cover is still live (Win+D over game must not "lift").
  // Apps FG first: skip cover EnumWindows on the common multi-app path.
  const bool apps_quiet = IsAppsForegroundQuiet();
  // Resolve the band facts ONCE for this pass and reuse them for every decision
  // below. Previously `show_desktop` here was computed with its own cover gate
  // while the reattach loop queried again, so the early-out and the raise could
  // disagree about whether Win+D was active.
  DesktopBandState restore_band = QueryDesktopBandState();
  if (IsWinDRestoring()) {
    restore_band.show_desktop = true;
  }
  // IsAppsForegroundQuiet() already returns false whenever IsShowDesktopActive()
  // is true, so combining them with && double-negates and reports "not showing"
  // in exactly the case we care about. Trust the band state alone.
  const bool show_desktop = restore_band.show_desktop;
  // NOTE: no transition guard here. Fences already refuses SC_MINIMIZE
  // (FilterDesktopChromeSysCommand), so Win+D never hides them — they simply
  // stay seated above DefView the whole time. Waiting for the animation to
  // "settle" before re-seating is what produced the visible gap: for those
  // ~200ms the fence was left at its old Z position and the freshly-raised
  // DefView covered it. Keep the seat current instead.
  const bool band_changed = show_desktop != show_desktop_seated_;
  const bool healthy = DesktopChromeHealthy();
  // A normal app owning the foreground means the desktop is deliberately
  // covered — the fences SHOULD be behind it. Nothing to repair, and looping
  // band restores here only burns CPU and thrashes Z-order. This must come
  // before any `settling` logic: a stale force flag or leftover settle tick
  // would otherwise keep re-raising fences under a maximized Chrome window.
  if (apps_quiet && !show_desktop && !IsWinDRestoring()) {
    // A normal app owns the foreground and the desktop is not showing: the
    // fences are supposed to be behind it, so stop re-seating. Do NOT zero
    // band_restore_left_ here — the opening tick of a real show-desktop
    // transition can land in this branch before IsShowDesktopActive() flips,
    // and clearing the budget would leave no ticks to seat the fences.
    band_restore_force_ = false;
    return;
  }
  // 仅在强制恢复（Win+D/Explorer 重建）、状态切换（band_changed）或检测到确实被埋（!healthy）
  // 时才执行重排与重绘；纯桌面静止且已健康就位时直接跳过，避免每 4 秒全覆盖层强制 ULW 重绘风暴。
  const bool settling = band_restore_force_ || band_changed;
  if (!settling && band_restore_left_ <= 0 && healthy) {
    return;
  }
  if (band_restore_left_ <= 1) {
    band_restore_force_ = false;
  }

  // Only drop DefView host cache when the band actually flipped or seating
  // failed — invalidating every settle tick forces WorkerW rescans.
  if (band_changed || !healthy) {
    InvalidateDefViewCache();
  }
  // Do NOT ApplyPageVisibility here — fence->Show Place+Raise+Present on every
  // settle tick flashes chrome (消失几秒又回来). Soft Raise/reattach only.
  // Seat into desktop band (normal: above DefView; show-desktop: TOPMOST with
  // DefView). Chrome refuses minimize — no PresentLayered "Win+D fix".
  // Returns true when SoftSeat/show likely wiped ULW and needs RefreshLayer.
  // 复审修复：使用清零 band_restore_force_ 之前捕获的 settling 与 IsWinDRestoring()，
  // 避免 Win+D 动画最后一跳（band_restore_left_ == 1）误判 force_reupload=false 导致漏传 ULW。
  const bool force_reupload = settling || IsWinDRestoring();
  auto reattach = [force_reupload, &restore_band](HWND hwnd) -> bool {
    if (!hwnd || !IsWindow(hwnd)) {
      return false;
    }
    if (!IsAttachedToDesktop(hwnd)) {
      if (!AttachOverlayToDesktop(hwnd, true)) {
        ForceAttachOverlayToDesktop(hwnd, true);
      }
      RaiseOverlayInDesktopBandWith(hwnd, restore_band);
      return true;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
      ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOWNOACTIVATE);
      RaiseOverlayInDesktopBandWith(hwnd, restore_band);
      return true;
    }
    const bool buried = !IsOverlayAboveDefView(hwnd);
    if (force_reupload || buried) {
      RaiseOverlayInDesktopBandWith(hwnd, restore_band);
      // 仅在 Win+D 过渡期或窗口刚从被埋状态救回时才要求重传 ULW 像素，
      // 避免静止桌面每 4 秒无意义重绘全部覆盖层。
      if (restore_band.show_desktop && (force_reupload || buried)) {
        return true;
      }
    }
    return false;
  };
  if (peek_active_) {
    return;
  }
  // Seat public_host first as the lowest overlay in the desktop band,
  // so that fences, dock, and widgets float safely above public floats.
  if (!icons_visible_intent_ && public_visible_ && public_host_.Hwnd() &&
      public_host_.HasItems()) {
    const bool need_present = reattach(public_host_.Hwnd());
    if (need_present && IsWindowVisible(public_host_.Hwnd()) &&
        !IsIconic(public_host_.Hwnd())) {
      public_host_.RefreshLayer();
    }
  } else if (public_host_.Hwnd() && IsWindowVisible(public_host_.Hwnd())) {
    public_host_.Hide();
  }
  for (auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    if (!fence->Hwnd()) {
      continue;
    }
    if (!fence->VisibleOnPage(current_page_)) {
      continue;
    }
    // Tabbed fences: a non-active member must stay hidden — its group sibling
    // owns the seat.
    if (!fence->TabGroup().empty() && !fence->TabActive()) {
      continue;
    }
    if (fences_hidden_ || peek_active_ || icons_visible_intent_) {
      continue;
    }
    if (!IsWindowVisible(fence->Hwnd()) || IsIconic(fence->Hwnd())) {
      // Show() blits the layered surface BEFORE mapping the window, so the
      // first frame is already painted. Calling ShowWindow directly here left
      // the window visible with an empty ULW surface — the fence only appeared
      // on the next settle tick, which is why the first Win+D looked broken.
      fence->Show();
      RaiseOverlayInDesktopBandWith(fence->Hwnd(), restore_band);
    } else {
      const bool need_present = reattach(fence->Hwnd());
      // SoftSeat FRAMECHANGED can blank ULW; Raise alone must not force a
      // full PresentLayered on every settle tick (N overlays × drag stutter).
      if (need_present || fence->LayerDirty()) {
        fence->RefreshLayer();
      }
    }
  }
  // Same invariant as the float host below: dock_visible_ is the user's
  // preference, not "the dock has icons". A dock whose configured paths all
  // vanished renders nothing, and reattach() would ShowWindow() that empty
  // host on every settle tick after SetItems had hidden it.
  if (!icons_visible_intent_ && dock_visible_ && dock_.Hwnd() &&
      dock_.HasItems()) {
    const bool need_present = reattach(dock_.Hwnd());
    if (need_present && IsWindowVisible(dock_.Hwnd()) &&
        !IsIconic(dock_.Hwnd())) {
      dock_.RefreshLayer();
    }
  } else if (dock_.Hwnd() && IsWindowVisible(dock_.Hwnd())) {
    dock_.Hide();
  }
  if (IslandShouldShow() && dynamic_island_.Hwnd()) {
    const bool need_present = reattach(dynamic_island_.Hwnd());
    if (need_present && IsWindowVisible(dynamic_island_.Hwnd())) {
      dynamic_island_.RefreshLayer();
    }
  } else if (dynamic_island_.Hwnd() && IsWindowVisible(dynamic_island_.Hwnd())) {
    dynamic_island_.SetVisible(false);
  }
  if (!icons_visible_intent_ && pet_visible_ && pet_.Hwnd()) {
    bool need_present = reattach(pet_.Hwnd());
    if (pet_.PagesHwnd() && IsWindowVisible(pet_.PagesHwnd())) {
      need_present = reattach(pet_.PagesHwnd()) || need_present;
    }
    if (pet_.MenuHwnd() && IsWindowVisible(pet_.MenuHwnd())) {
      need_present = reattach(pet_.MenuHwnd()) || need_present;
    }
    if (need_present && IsWindowVisible(pet_.Hwnd()) &&
        !IsIconic(pet_.Hwnd())) {
      pet_.RefreshLayer();
    }
  }
  if (!icons_visible_intent_ && prefs_.totp_widget_enabled &&
      totp_widget_.IsVisible() && totp_widget_.Hwnd()) {
    totp_widget_.AttachToDesktopLayer();
    totp_widget_.RefreshLayer();
  }
  show_desktop_seated_ = show_desktop;
}

void App::OrganizeVirtual(bool quiet, bool reassign) {
  // P2-16: heavy scan + pin resolve off the UI thread (Python organize worker).
  if (g_organize_busy) {
    // Queue the strongest follow-up: reassign > manual > quiet watch.
    g_organize_pending = true;
    if (reassign) {
      g_organize_pending_reassign = true;
      g_organize_pending_quiet = false;
    } else if (!quiet) {
      g_organize_pending_quiet = false;
    }
    if (!quiet) {
      ShowToast(Tr("toast_organizing_wait"));
    }
    return;
  }
  if (!message_hwnd_) {
    return;
  }
  g_organize_busy = true;
  g_organize_pending = false;
  g_organize_pending_quiet = true;
  g_organize_pending_reassign = false;
  if (!quiet) {
    ShowToast(Tr("toast_organizing"));
  }
  // Namespace hosting touches the shell — keep on the UI thread.
  const int hosted = EnsureHostedSystemNamespaceIcons(&pins_);
  auto* job = new OrganizeJobResult{};
  job->pins = pins_;
  job->pins_at_start = pins_;
  job->hosted = hosted;
  job->quiet = quiet;
  job->reassign = reassign;
  job->pins_epoch = pins_epoch_;
  const RuleMap rules = rules_;
  std::vector<FenceLayout> layouts;
  layouts.reserve(fences_.size());
  for (const auto& f : fences_) {
    if (f) {
      layouts.push_back(f->CurrentLayout());
    }
  }
  HWND msg_hwnd = message_hwnd_;
  ReapFinishedWorkers();
  const int current_page = current_page_;
  const bool honor_suppress = quiet && !reassign;
  workers_.emplace_back([job, rules, msg_hwnd, layouts, current_page, reassign,
                         honor_suppress]() {
    const auto items = ScanDesktopItems();
    job->n = OrganizeApplyDefaultPins(&job->pins, items, rules,
                                      "system_software", "system_docs",
                                      &layouts, current_page, reassign,
                                      honor_suppress, &job->neu) +
             job->hosted;
    if (!PostMessageW(msg_hwnd, kMsgOrganizeDone, 0,
                      reinterpret_cast<LPARAM>(job))) {
      delete job;
      g_organize_busy = false;
      // Cannot reach OnOrganizeDone — drop pending rather than spin forever.
      g_organize_pending = false;
      g_organize_pending_quiet = true;
      g_organize_pending_reassign = false;
    }
  });
}

void App::OrganizeReassign() {
  // 与设置页一致：按当前规则重排全部（含已归入），只改钉选归属。
  // Busy → OrganizeVirtual queues a follow-up reassign after the current job.
  const std::wstring tip =
      L"按当前分区规则重新分配桌面上的全部项目？\n\n"
      L"已钉进分区的图标也会按新规则换区。\n"
      L"只改分区归属，不移动、不删除任何文件。";
  if (!MistConfirm(settings_.Hwnd() ? settings_.Hwnd() : message_hwnd_,
                   L"重新整理", tip.c_str(), MistMsgTone::Warn)) {
    return;
  }
  OrganizeVirtual(/*quiet=*/false, /*reassign=*/true);
}

void App::OnOrganizeDone(OrganizeJobResult* job) {
  g_organize_busy = false;
  const bool run_pending = g_organize_pending;
  const bool pending_quiet = g_organize_pending_quiet;
  const bool pending_reassign = g_organize_pending_reassign;
  g_organize_pending = false;
  g_organize_pending_quiet = true;
  g_organize_pending_reassign = false;
  auto drain_pending = [&]() {
    if (!run_pending) {
      return;
    }
    if (pending_reassign) {
      OrganizeVirtual(/*quiet=*/false, /*reassign=*/true);
      return;
    }
    if (!pending_quiet) {
      OrganizeVirtual(/*quiet=*/false, /*reassign=*/false);
      return;
    }
    // quiet 排队只可能来自监视触发的旧调用；新逻辑下监视不再套规则，
    // 直接丢弃，避免排队把规则整理又跑一遍。
  };
  if (!job) {
    drain_pending();
    return;
  }
  const bool quiet = job->quiet;
  const bool reassign = job->reassign;
  int applied = 0;
  // path → previous fence id (reassign 时从旧分区 pin_order 摘掉).
  std::unordered_map<std::wstring, std::string> left_old;
  // Scan-order membership changes (filled by OrganizeApplyDefaultPins).
  std::vector<std::pair<std::wstring, std::string>> neu = std::move(job->neu);
  if (reassign) {
    // Full remap: only apply if pins_ was not edited while the worker ran.
    if (job->pins_epoch != pins_epoch_) {
      LogLine(L"[organize] reassign aborted (pins edited mid-job)");
      delete job;
      RefreshDesktopIcons();
      ShowToast(Tr("toast_organize_pins_changed"));
      drain_pending();
      return;
    }
    for (const auto& kv : neu) {
      const auto it = job->pins_at_start.find(NormalizePinKey(kv.first));
      if (it != job->pins_at_start.end() && !it->second.empty() &&
          it->second != kv.second) {
        left_old[kv.first] = it->second;
      }
    }
    applied = job->n;
    pins_ = std::move(job->pins);
  } else {
    // Virtual organize only pins leftovers (Fences-class). Merge new pins onto
    // the live map — never replace pins_ wholesale, never retarget anything
    // already in a fence (已在分区的不参与整理).
    std::vector<std::pair<std::wstring, std::string>> accepted;
    accepted.reserve(neu.size());
    for (const auto& kv : neu) {
      if (FindPin(pins_, kv.first)) {
        continue;  // already pinned — leave seat alone
      }
      SetPin(&pins_, kv.first, kv.second);
      accepted.push_back(kv);
      ++applied;
    }
    neu = std::move(accepted);
  }
  delete job;
  LogLine(L"[organize] virtual quiet=%d reassign=%d pins_applied=%d",
          quiet ? 1 : 0, reassign ? 1 : 0, applied);
  if (applied > 0 || reassign) {
    SavePins(pins_);
  }
  // Fences-class: newly organized icons append to each fence's pin_order so
  // manual sort / next refresh keeps seat (boot reconcile used to be the only
  // writer — order was lost until restart). Keep scan encounter order.
  if (!neu.empty() || !left_old.empty()) {
    if (!left_old.empty()) {
      std::unordered_map<std::string, std::vector<std::wstring>> leave;
      for (const auto& kv : left_old) {
        leave[kv.second].push_back(kv.first);
      }
      for (auto& f : fences_) {
        if (!f) {
          continue;
        }
        const auto it = leave.find(f->Id());
        if (it != leave.end() && !it->second.empty()) {
          f->RemovePinOrder(it->second);
        }
      }
    }
    std::unordered_map<std::string, std::vector<std::wstring>> by_fence;
    for (const auto& kv : neu) {
      by_fence[kv.second].push_back(kv.first);
    }
    for (auto& f : fences_) {
      if (!f) {
        continue;
      }
      const auto it = by_fence.find(f->Id());
      if (it == by_fence.end() || it->second.empty()) {
        continue;
      }
      f->InsertPinOrder(it->second, -1);
    }
    PersistLayouts();
  }
  EnsureOrganizeFencesForEmptyPages();
  RefreshDesktopIcons();
  // AIGC START
  // Mirror OnDesktopContentRefresh: pin heal / SetItems can leave the current
  // page fence mapped but under DefView (blank until 微信截图 FG restore).
  for (auto& fence : fences_) {
    if (!fence || !fence->Hwnd()) {
      continue;
    }
    if (fences_hidden_ || peek_active_ ||
        !fence->VisibleOnPage(current_page_)) {
      continue;
    }
    if (IsWindowVisible(fence->Hwnd()) && !IsIconic(fence->Hwnd())) {
      fence->RefreshLayer();
      RaiseOverlayInDesktopBand(fence->Hwnd());
    }
  }
  ScheduleDesktopBandRestore();
  // AIGC END
  PushOrganizePage(&settings_, pins_, rules_, fences_, current_page_);
  if (quiet) {
    if (applied > 0) {
      ShowToast(TrFmt("toast_auto_pinned", std::to_wstring(applied)));
    }
  } else {
    ShowToast(TrFmt(reassign ? "toast_reorganize_done"
                             : "toast_virtual_organize_done",
                    std::to_wstring(applied)));
  }
  // Drain coalesced organize requests that arrived while this job ran.
  drain_pending();
}

void App::SetOrganizeStartup(bool on) {
  prefs_.auto_organize_on_startup = on;
  SavePrefsChecked();
}

void App::SetDockVisible(bool on) {
  dock_visible_ = on;
  prefs_.dock_visible = on;
  SavePrefsChecked();
  dock_.SetVisible(on);
  PersistLayouts();
  LogLine(L"[dock] visible=%d", on ? 1 : 0);
}

void App::SetPublicVisible(bool on) {
  prefs_.enable_public_desktop = on;
  SavePrefsChecked();
  // Toggle cross-page sharing; loose floats still need Explorer icons hidden.
  RefreshDesktopIcons();
  LogLine(L"[public] shared=%d floats=%d", on ? 1 : 0,
          public_visible_ ? 1 : 0);
}

void App::SetPetVisible(bool on) {
  pet_visible_ = on;
  pet_.SetVisible(!icons_visible_intent_ && pet_visible_);
  // Keep the Settings 启用桌面宠物 toggle in sync when the pet is
  // closed from its own right-click menu / tray.
  settings_.SetToggles(dock_visible_, pet_visible_,
                       IsNativeAutostartEnabled());
  if (pet_visible_ && !session_locked_ && !pet_timer_ && message_hwnd_) {
    pet_timer_ = SetTimer(message_hwnd_, kTimerPet, pet_tick_ms_, nullptr);
  }
  SyncPageChrome();
  PersistLayouts();
  LogLine(L"[pet] visible=%d", on ? 1 : 0);
}

void App::TogglePet() { SetPetVisible(!pet_visible_); }

void App::SetAutostart(bool on) {
  if (!SetNativeAutostart(on)) {
    MistAlert(settings_.Hwnd(), L"DeskTidy", L"无法更新开机启动快捷方式。",
              MistMsgTone::Warn);
  }
  settings_.SetToggles(dock_visible_, pet_visible_, IsNativeAutostartEnabled());
}

void App::EditRules() {
  std::vector<std::pair<std::string, std::wstring>> hints;
  hints.reserve(fences_.size());
  for (const auto& fence : fences_) {
    if (!fence) {
      continue;
    }
    hints.push_back({fence->Id(), fence->Title()});
  }
  // Always reload from disk: the rules editor can hand the file to Notepad,
  // and a stale in-memory map would otherwise overwrite those external edits
  // at shutdown. LoadRules has a .bak fallback for a torn file.
  const bool saved = EditRulesDialog(settings_.Hwnd(), &rules_, hints);
  rules_ = LoadRules();
  if (saved) {
    ShowToast(Tr("toast_rules_saved"));
  }
}

void App::AddFence() {
  if (PageLockedForFences(current_page_)) {
    ShowToast(Tr("toast_page_locked_new_fence"));
    return;
  }
  if (!fence_region_.Begin(instance_, [this](const RECT& screen) {
        AddFenceAtRect(screen);
      })) {
    // Fallback: place a default-sized fence if overlay fails.
    RECT r{80 + static_cast<int>(fences_.size()) * 28,
           80 + static_cast<int>(fences_.size()) * 28, 0, 0};
    r.right = r.left + 260;
    r.bottom = r.top + 280;
    AddFenceAtRect(r);
  }
}

void App::AddFenceAtRect(const RECT& screen) {
  if (PageLockedForFences(current_page_)) {
    ShowToast(Tr("toast_page_locked_new_fence"));
    return;
  }
  FenceLayout layout;
  layout.id = MakeFenceId();
  layout.title = L"新建分区";
  layout.x = screen.left;
  layout.y = screen.top;
  int drawn_w = static_cast<int>(screen.right - screen.left);
  int drawn_h = static_cast<int>(screen.bottom - screen.top);
  if (drawn_w < 200 || drawn_h < 160) {
    drawn_w = kFenceDefaultW;
    drawn_h = kFenceDefaultH;
  }
  layout.w = (std::max)(kFenceMinW, drawn_w);
  layout.h = (std::max)(kFenceMinH, drawn_h);
  layout.page = current_page_;
  layout.pages = {current_page_};
  // Align with page-bar create: default file landing zone (empty = 不参与整理).
  layout.organize_kinds = {"file"};
  layout.style_id = NormalizeFenceStyleId(
      prefs_.theme_id.empty() ? "navy" : prefs_.theme_id); // 跟随当前分区样式，不联动全局主题
  if (!SpawnFence(layout)) {
    return;
  }
  // Fences: icons whose centers fall in the drawn rect join the new fence.
  auto point_in = [&](POINT pt) {
    return pt.x >= screen.left && pt.x < screen.right && pt.y >= screen.top &&
           pt.y < screen.bottom;
  };
  auto rect_hits = [&](const RECT& r) {
    const POINT c{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    return point_in(c);
  };
  std::unordered_set<std::wstring> scooped;
  // Encounter-order paths for pin_order (avoids N× ScanDesktopItems recovery).
  std::vector<std::wstring> scooped_paths;
  auto try_add = [&](const std::wstring& path) {
    if (path.empty() || FindPin(pins_, path)) {
      return;
    }
    const std::wstring key = NormalizePinKey(path);
    if (!scooped.insert(key).second) {
      return;
    }
    scooped_paths.push_back(path);
    SetPin(&pins_, path, layout.id);
    EraseFloatPlacement(&float_placements_, path);
  };
  std::vector<std::wstring> hit_floats;
  for (const auto& kv : float_placements_) {
    if (!kv.second.has_pos || kv.second.page != current_page_) {
      continue;
    }
    if (point_in(FloatScreenPoint(kv.second))) {
      hit_floats.push_back(kv.second.path);
    }
  }
  for (const auto& p : hit_floats) {
    try_add(p);
  }
  for (const auto& pr : public_host_.SlotScreenRects()) {
    if (rect_hits(pr.second)) {
      try_add(pr.first);
    }
  }
  // When Explorer icons are visible, scoop by DefView positions (name match).
  if (icons_visible_intent_) {
    const auto icons = CaptureShellIconPositions();
    HWND lv = nullptr;
    const DefViewHost host = FindDefViewHost();
    if (host.defview) {
      lv = FindWindowExW(host.defview, nullptr, L"SysListView32", nullptr);
    }
    std::unordered_map<std::wstring, std::wstring> by_name;
    for (const auto& it : ScanDesktopItems()) {
      if (FindPin(pins_, it.path)) {
        continue;
      }
      by_name[it.name] = it.path;
    }
    for (const auto& icon : icons) {
      POINT pt{icon.x, icon.y};
      if (lv) {
        ClientToScreen(lv, &pt);
      }
      pt.x += 24;
      pt.y += 24;
      if (!point_in(pt)) {
        continue;
      }
      auto it = by_name.find(icon.name);
      if (it != by_name.end()) {
        try_add(it->second);
      }
    }
  }
  if (!scooped.empty()) {
    BumpPinsEpoch();
    SavePins(pins_);
    SaveFloatPlacements(float_placements_);
    // Fences: scoop preserves on-screen encounter order as manual seats
    // (default sort_by=name would ignore pin_order and scramble icons).
    if (!fences_.empty() && fences_.back() &&
        fences_.back()->Id() == layout.id) {
      fences_.back()->SetSortBy("manual");
      fences_.back()->InsertPinOrder(scooped_paths, -1);
    }
    RefreshDesktopIcons();
  }
  SeatAllFencesUnderApps();
  PersistLayouts();
  RefreshSettingsList();
  ApplyPageVisibility();
  if (settings_.IsOpen()) {
    settings_.Show();
  }
}

void App::RemoveFenceAt(int index) {
  if (index < 0 || index >= static_cast<int>(fences_.size())) {
    return;
  }
  // Settings ✕ uses the same path as desktop「解散」— confirm, protect system
  // fences, and clear pins (raw erase looked like a no-op when system fences
  // were recreated on refresh).
  DissolveFence(fences_[static_cast<size_t>(index)].get());
}

void App::DissolveFence(FenceWindow* fence) {
  if (!fence) {
    return;
  }
  const std::string id = fence->Id();
  // P2-13: system fences cannot be dissolved (Python protection tip).
  if (id.rfind("system_", 0) == 0) {
    MistAlert(settings_.Hwnd(), Tr("fence_dissolve").c_str(),
              Tr("fence_dissolve_system").c_str(), MistMsgTone::Info);
    return;
  }
  if (PageLockedForFences(fence->Page())) {
    ShowToast(Tr("toast_page_locked_delete_fence"));
    return;
  }
  // Term matches the menu entry （解散分区） that led here; the body
  // still spells out that the fence itself is deleted, files kept.
  const std::wstring tip = TrFmt("fence_dissolve_ask", fence->Title());
  if (!MistConfirm(settings_.Hwnd(), Tr("fence_dissolve").c_str(),
                   tip.c_str(), MistMsgTone::Danger)) {
    return;
  }
  // A recreated fence may reuse this object's address; drop its
  // incremental-apply entry so the new fence cannot inherit a skip.
  fence_apply_cache_.erase(id);
  // Find and remove this fence from the live list by stable id.
  for (size_t i = 0; i < fences_.size(); ++i) {
    if (!fences_[i] || fences_[i]->Id() != id) {
      continue;
    }
    // Snapshot pins before Destroy — icons become public floats.
    std::vector<std::wstring> to_clear;
    for (const auto& kv : pins_) {
      if (kv.second == id) {
        to_clear.push_back(kv.first);
      }
    }
    fences_[i]->Destroy();
    fences_.erase(fences_.begin() + static_cast<ptrdiff_t>(i));
    // Clear pins that pointed at the dissolved fence (icons fall back to the
    // real desktop, matching Python dissolve_fence_to_page). Suppress watch
    // organize so the next tick cannot suck them straight back into a fence.
    for (const auto& p : to_clear) {
      SuppressOrganizePath(p, 24.0 * 3600.0);
      ClearPin(&pins_, p);
      if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
        SetFloatPage(&float_placements_, p, current_page_,
                     /*page_local=*/false);
        auto it = float_placements_.find(NormalizePinKey(p));
        if (it != float_placements_.end()) {
          it->second.has_pos = false;
          it->second.path = p;
        }
      } else {
        EraseFloatPlacement(&float_placements_, p);
      }
    }
    if (!to_clear.empty()) {
      BumpPinsEpoch();
      SavePins(pins_);
      SaveFloatPlacements(float_placements_);
    }
    SyncFenceTabGroups();
    ApplyPageVisibility();
    PersistLayouts();
    RefreshSettingsList();
    RefreshDesktopIcons();
    return;
  }
}

void App::RenameFenceAt(int index, const std::wstring& title) {
  if (index < 0 || index >= static_cast<int>(fences_.size()) || title.empty()) {
    return;
  }
  fences_[static_cast<size_t>(index)]->SetTitle(title);
  SyncFenceTabGroups();
  PersistLayouts();
  RefreshSettingsList();
}

void App::SetFencePageAt(int index, int page) {
  if (index < 0 || index >= static_cast<int>(fences_.size())) {
    return;
  }
  FenceWindow* f = fences_[static_cast<size_t>(index)].get();
  if (!f) {
    return;
  }
  if (PageLockedForFences(page) || PageLockedForFences(f->Page())) {
    ShowToast(Tr("toast_page_locked_move_fence"));
    return;
  }
  if (!f->TabGroup().empty()) {
    f->SetTabGroup("");
    f->SetTabActive(false);
    SyncFenceTabGroups();
  }
  f->SetPage(page);
  PersistLayouts();
  ApplyPageVisibility();
  RefreshSettingsList();
  PushExtensionSettings();
}

void App::CreateTrayIcon() {
  if (nid_.hIcon) {
    DestroyIcon(nid_.hIcon);
    nid_.hIcon = nullptr;
  }
  ZeroMemory(&nid_, sizeof(nid_));
  nid_.cbSize = sizeof(nid_);
  nid_.hWnd = message_hwnd_;
  nid_.uID = 1;
  nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
  nid_.uCallbackMessage = kTrayMsg;
  // Tray small-icon metric (DPI-scaled); 32 floor keeps 100% crisp.
  nid_.hIcon =
      CreateBrandMarkIcon((std::max)(32, GetSystemMetrics(SM_CXSMICON)));
  if (!nid_.hIcon) {
    nid_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  }
  const std::wstring tip =
      IsDevRuntime() ? (L"DeskTidy [dev] v" + NativeDisplayVersion())
                     : (L"DeskTidy v" + NativeProductVersion());
  wcsncpy_s(nid_.szTip, tip.c_str(), _TRUNCATE);
  tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid_) == TRUE;
  if (tray_added_) {
    nid_.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid_);
  }
}

void App::RemoveTrayIcon() {
  if (tray_added_) {
    Shell_NotifyIconW(NIM_DELETE, &nid_);
    tray_added_ = false;
  }
  if (nid_.hIcon) {
    DestroyIcon(nid_.hIcon);
    nid_.hIcon = nullptr;
  }
}

LRESULT CALLBACK App::TrayWndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                  LPARAM lparam) {
  static const UINT s_msg_taskbar_created =
      RegisterWindowMessageW(L"TaskbarCreated");
  App* self =
      reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<App*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (s_msg_taskbar_created != 0 && msg == s_msg_taskbar_created) {
    self->CreateTrayIcon();
    self->ScheduleDesktopBandRestore();
    return 0;
  }
  const UINT s_msg_shared_session = VaultHttpSharedSessionMessage();
  if (s_msg_shared_session != 0 && msg == s_msg_shared_session) {
    if (static_cast<DWORD>(wparam) != GetCurrentProcessId()) {
      // 广播伪造缓解①（F2-14）：会话文件未变（指纹相同）的重复/
      // 伪造广播 no-op；状态以文件现值为准，不信任种类字段。
      const uint64_t fingerprint = VaultHttpSessionFileFingerprint();
      if (g_last_session_fingerprint_init &&
          fingerprint == g_last_session_fingerprint) {
        return 0;
      }
      g_last_session_fingerprint_init = true;
      g_last_session_fingerprint = fingerprint;
      VaultHttpInvalidateSessionCache();
      const std::wstring prev_login =
          g_last_known_account_login_init ? g_last_known_account_login
                                          : std::wstring();
      const std::wstring now_login = CurrentAccountLogin();
      // 真跃迁判定（F2-14）：规范化账号变化才是登出/登录/换号；
      // 同账号 token 轮换/重登录/解锁不是跃迁，不误报、不无谓
      // 清主密钥（GetMasterKey 自带 token 不匹配清理）。
      const bool account_changed =
          VaultNormalizeAccount(prev_login) !=
          VaultNormalizeAccount(now_login);
      if (lparam == kVaultSessionChangeMetadata && !account_changed) {
        // 非身份变更（B-P1-1/F2-5）：轻量刷新 UI——设置页隐藏时
        // PushExtensionSettings 只置 dirty 不唤醒；验证器可见时
        // Reload 反映兄弟进程解锁。绝不清主密钥/队列。
        g_last_known_account_login = now_login;
        g_last_known_account_login_init = true;
        if (self->totp_widget_.Hwnd() && self->prefs_.totp_panel_open) {
          std::vector<BYTE> key = VaultHttpGetMasterKey();
          self->totp_widget_.Reload(key);
          if (!key.empty()) SecureZeroMemory(key.data(), key.size());
        }
        self->PushExtensionSettings();
        return 0;
      }
      if (!account_changed) {
        // identity 广播但账号未变（同账号重登录/token 轮换）：
        // 轻量同步，不 toast、不清主密钥、不隐藏验证器。
        g_last_known_account_login = now_login;
        g_last_known_account_login_init = true;
        if (!now_login.empty() && self->totp_widget_.Hwnd()) {
          std::vector<BYTE> key = VaultHttpGetMasterKey();
          self->totp_widget_.Reload(key);
          if (!key.empty()) SecureZeroMemory(key.data(), key.size());
        }
        self->PushExtensionSettings();
        return 0;
      }
      // 真跃迁：先清旧内存密钥再按最新磁盘会话同步：Clear 会
      // 失效会话缓存，之后 GetMasterKey 只会恢复新会话 DPAPI 里的
      // 主密钥（浏览器登录等无主密钥场景返回空）。
      VaultHttpClearMasterKey();
      // 被动登出 / 换号 toast 一句；同账号 token 轮换或解锁广播
      // （login 不变）不 toast 防刷屏；未登录→登录是对方窗口的
      // 主动操作，那边已有成功提示，这里不重复。
      if (!prev_login.empty() && now_login.empty()) {
        ShowToast(Tr("toast_account_signed_out_elsewhere"));
      } else if (!prev_login.empty() && !now_login.empty() &&
                 VaultNormalizeAccount(now_login) !=
                     VaultNormalizeAccount(prev_login)) {
        // 账号比较规范化：A→a 不报换号。
        ShowToast(TrFmt("toast_account_switched", now_login));
      }
      g_last_known_account_login = now_login;
      g_last_known_account_login_init = true;
      if (!now_login.empty()) {
        // 无主密钥（待解锁）也必须 Reload：旧逻辑先 Clear 再判
        // HasMasterKey，浏览器登录时恒假，面板不刷新、头部停在
        // 旧账号/旧状态。Reload({}) 会显示「已登录待解锁」+ 本机条目。
        if (self->totp_widget_.Hwnd()) {
          std::vector<BYTE> key = VaultHttpGetMasterKey();
          self->totp_widget_.Reload(key);
          if (!key.empty()) SecureZeroMemory(key.data(), key.size());
        }
        self->PushExtensionSettings();
      } else {
        // 跨进程登出/切号广播只隐藏浮窗并清空云端展示，不篡改用户持久功能开关
        // prefs_.totp_widget_enabled，避免 DeskNote 切号或短暂未登录导致验证器入口神秘消失。
        if (self->totp_widget_.Hwnd()) {
          self->totp_widget_.Hide();
          self->totp_widget_.Reload({});
        }
        self->prefs_.totp_panel_open = false;
        self->SavePrefsChecked();
        self->PushExtensionSettings();
      }
    }
    return 0;
  }

  switch (msg) {
    case kMsgBandRestore:
      // wParam=1 from Win+D LL hook (and elevated helper show_desktop): drop
      // fullscreen cover first so we don't TOPMOST-lift fences over a game.
      if (wparam) {
        MinimizeFullscreenCover();
        self->band_restore_force_ = true;
        self->win_d_restore_deadline_ms_ = GetTickCount64() + 1500;
      }
      self->ScheduleDesktopBandRestore();
      return 0;
    case kMsgHideOffPage:
      self->HideOffPageFences();
      return 0;
    case kMsgSeatUnderApps:
      self->SeatAllFencesUnderApps();
      return 0;
    case kMsgFgChanged: {
      // Drain burst (Word/Office can fire many FG events during splash).
      MSG drain{};
      while (PeekMessageW(&drain, hwnd, kMsgFgChanged, kMsgFgChanged,
                          PM_REMOVE)) {
      }
      // Pet occlusion throttle (AUDIT5 P1): re-arm the pet timer at the
      // new cadence right away, so returning to the desktop restores
      // 33ms immediately instead of after the throttled 250/1000ms tick
      // expires (and entering an app throttles without one last burst).
      if (self->pet_timer_ && !self->session_locked_) {
        const UINT want =
            static_cast<UINT>((std::max)(16, self->pet_.WantedTickMs()));
        if (want != self->pet_tick_ms_) {
          if (UINT_PTR tid = SetTimer(hwnd, kTimerPet, want, nullptr)) {
            self->pet_timer_ = tid;
            self->pet_tick_ms_ = want;
          }
        }
      }
      if (IsExplorerDesktopForeground()) {
        if (IsShowDesktopActive() || self->IsWinDRestoring()) {
          self->ScheduleDesktopBandRestore();
        } else if (!self->IsWinDRestoring()) {
          self->SeatAllFencesUnderApps();
        }
      } else {
        // Switching back from Win+D to a normal application window:
        // Clear Win+D restore deadline immediately so a pending burst
        // cannot keep lifting fences above the application!
        const bool was_desktop_seated =
            self->show_desktop_seated_ || self->IsWinDRestoring();
        const bool saw_desktop_or_own =
            g_fg_saw_desktop_or_own.exchange(false, std::memory_order_acq_rel);
        self->win_d_restore_deadline_ms_ = 0;
        self->band_restore_force_ = false;
        self->HideOffPageFences();
        // 仅当刚从纯桌面/Win+D 切回或本次 drain 窗口内经过桌面/本进程窗口时下沉覆盖层；
        // 纯普通应用之间来回切焦点（Alt+Tab/切窗）跳过 O(N×W) 全量重排。
        if ((was_desktop_seated || saw_desktop_or_own) &&
            self->DesktopChromeMayRestack()) {
          self->SeatAllFencesUnderApps();
        }
      }
      return 0;
    }
    case kMsgRevealPublic:
      self->RevealPublicFloatsNow();
      return 0;
    case kMsgPrunePins:
      self->PruneClosedPins();
      return 0;
    case kMsgShellNotify: {
      // SHCNRF_NewDelivery: lock, then debounce a single membership refresh.
      // Defense in depth: ignore UPDATEITEM even if an older register mask
      // still delivers it (copy progress must not rebuild fences).
      long event = 0;
      PIDLIST_ABSOLUTE* pidls = nullptr;
      // SHCNRF_NewDelivery: wParam is the shared-memory handle and lParam is
      // the SENDING PROCESS ID required by SHChangeNotification_Lock.
      HANDLE lock = SHChangeNotification_Lock(
          reinterpret_cast<HANDLE>(wparam), static_cast<DWORD>(lparam), &pidls,
          &event);
      if (lock) {
        std::wstring rename_from;
        std::wstring rename_to;
        std::wstring deleted_path;
        std::wstring created_path;
        if ((event & (SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER)) != 0 && pidls) {
          wchar_t buf[MAX_PATH] = {};
          if (pidls[0] && SHGetPathFromIDListW(pidls[0], buf) && buf[0]) {
            rename_from = buf;
          }
          buf[0] = 0;
          if (pidls[1] && SHGetPathFromIDListW(pidls[1], buf) && buf[0]) {
            rename_to = buf;
          }
        } else if ((event & (SHCNE_DELETE | SHCNE_RMDIR)) != 0 && pidls &&
                   pidls[0]) {
          wchar_t buf[MAX_PATH] = {};
          if (SHGetPathFromIDListW(pidls[0], buf) && buf[0]) {
            deleted_path = buf;
          }
        } else if ((event & (SHCNE_CREATE | SHCNE_MKDIR)) != 0 && pidls &&
                   pidls[0]) {
          wchar_t buf[MAX_PATH] = {};
          if (SHGetPathFromIDListW(pidls[0], buf) && buf[0]) {
            created_path = buf;
          }
        }
        const long membership =
            SHCNE_CREATE | SHCNE_DELETE | SHCNE_MKDIR | SHCNE_RMDIR |
            SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER | SHCNE_UPDATEDIR;
        const bool refresh = (event & membership) != 0;
        SHChangeNotification_Unlock(lock);
        // Fences: external rename keeps the same fence seat immediately.
        if (!rename_from.empty() && !rename_to.empty() &&
            NormalizePinKey(rename_from) != NormalizePinKey(rename_to)) {
          self->RetargetPin(rename_from, rename_to);
        }
        // Explorer Cut/Delete: drop pin now — sticky 45s prune is too late and
        // can retarget a same-name Desktop arrival into the old fence.
        if (!deleted_path.empty()) {
          self->ForgetDeletedDesktopPath(deleted_path);
        }
        // DefView「新建」on blank wallpaper (float host is only a tight bbox):
        // keep as loose float — same SuppressOrganize as PublicHost New.
        if (!created_path.empty()) {
          self->MaybeSuppressDesktopShellNew(created_path);
        }
        if (refresh) {
          self->ScheduleDesktopContentRefresh();
        }
      }
      return 0;
    }
    case kMsgDesktopDblClick:
      self->OnDesktopBlankDoubleClick();
      return 0;
    case kMsgDesktopBlankDown:
      self->OnDesktopBlankLeftDown(lparam);
      return 0;
    case kMsgDesktopRubberMove: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      self->public_host_.UpdateRubberFromScreen(pt);
      return 0;
    }
    case kMsgDesktopRubberUp: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      self->public_host_.EndRubberFromScreen(pt);
      return 0;
    }
    case kMsgAdminDone: {
      // 每次操作携带独立的结果对象，读完全权接管并释放。
      std::unique_ptr<AdminResult> r(
          reinterpret_cast<AdminResult*>(lparam));
      if (!r) return 0;
      if (r->kind == kAdminKindList) {
        self->settings_.PushAdminUsers(r->ok, r->result, r->error);
      } else {
        self->settings_.PushAdminAction(r->ok, r->error);
        // 增删改之后刷新列表
        if (r->ok) self->AdminListUsers();
      }
      return 0;
    }
    case kMsgTotpShowUnlock: {
      if (self->prefs_.totp_widget_enabled && !self->icons_visible_intent_ &&
          self->totp_widget_.Hwnd()) {
        std::vector<BYTE> key = self->EnsureTotpMasterKey();
        self->totp_widget_.Show();
        self->totp_widget_.Reload(key);
        if (!key.empty()) SecureZeroMemory(key.data(), key.size());
        self->prefs_.totp_panel_open = true;
        self->SavePrefsChecked();
        self->PushExtensionSettings();
      }
      return 0;
    }
    case kMsgTotpHide: {
      if (self->totp_export_in_progress_) return 0;
      if (self->totp_widget_.IsVisible()) {
        self->totp_widget_.Hide();
        self->prefs_.totp_panel_open = false;
        self->SavePrefsChecked();
        self->PushExtensionSettings();
      }
      return 0;
    }
    case kMsgVaultSessionCleared: {
      // 会话 401 过期或被清理时仅隐藏面板并刷新本地视图，不关闭持久功能开关
      // prefs_.totp_widget_enabled，防止重启/切网后验证器开关被永久重置为关闭。
      LogLineA("[totp] vault session cleared; keeping totp_widget_enabled preference");
      // 本进程已感知登出/过期：更新上次已知账号，后续广播不再重复 toast。
      RememberCurrentAccountLogin();
      if (wparam != 0) {
        ShowToastTimed(Tr("toast_vault_session_expired"), 8000);
      }
      // 导出中途被登出/401 也要刷新：提前 return 会让面板与设置页
      // 一直停在旧账号状态（导出回调自会因账号变化取消）。
      if (self->totp_widget_.Hwnd()) {
        self->totp_widget_.Hide();
        self->totp_widget_.Reload({});
      }
      self->prefs_.totp_panel_open = false;
      self->SavePrefsChecked();
      self->PushExtensionSettings();
      return 0;
    }
    case kMsgSshDisableFlow: {
      const int sessions = QueryDeskTermSessionCount();
      if (sessions > 0) {
        HWND owner = self->settings_.IsOpen() ? self->settings_.Hwnd()
                                              : nullptr;
        const std::wstring text =
            L"SSH 终端仍有 " + std::to_wstring(sessions) +
            L" 个会话连接中。关闭功能将断开全部会话并退出终端。"
            L"确定关闭吗？";
        if (!MistConfirm(owner, L"SSH 终端", text.c_str(),
                         MistMsgTone::Warn)) {
          return 0;  // 取消：开关保持开启，会话不动
        }
      }
      if (!lifeguard::IpcDelivered(RequestDeskTermQuitEx())) {
        // 被拒/超时：终端可能仍在跑，不能假报已关闭并落盘开关。
        ShowToast(Tr("toast_ssh_quit_failed"));
        self->PushExtensionSettings();
        return 0;
      }
      self->prefs_.ssh_terminal_enabled = false;
      LogLineA("[ssh] enabled=0 reason=settings_toggle_confirmed");
      self->SavePrefsChecked();
      self->PushExtensionSettings();
      self->SyncPageChrome();
      return 0;
    }
    case kMsgDesktopPaste:
      self->OnDesktopPaste(wparam != 0);
      return 0;
    case kMsgDesktopBlankRClick:
      self->OnDesktopBlankRightClick(lparam);
      return 0;
    case kMsgDesktopScanDone:
      self->ApplyDesktopScanResult(
          reinterpret_cast<DesktopScanResult*>(lparam));
      return 0;
    case kDeskTidyMsgIconsPreloaded:
      for (auto& fence : self->fences_) {
        if (fence) {
          fence->FillMissingIcons();
        }
      }
      if (self->public_visible_) {
        self->public_host_.FillMissingIcons();
      }
      if (self->dock_visible_) {
        self->dock_.FillMissingIcons();
      }
      return 0;
    case WM_CLIPBOARDUPDATE:
      // Debounce cut-ghost refreshes: clipboard storms (Office/Explorer) used
      // to N× PresentLayered every visible fence and hitch the UI thread.
      KillTimer(hwnd, kTimerClipboard);
      SetTimer(hwnd, kTimerClipboard, 120, nullptr);
      return 0;
    case WM_TIMER:
      if (wparam == kTimerWebViewWarm) {
        KillTimer(hwnd, kTimerWebViewWarm);
        // Third-party runtime (not OS-version gated): log presence so Win10/Win11
        // support can degrade clearly when Edge WebView2 is missing.
        {
          auto probe_wv2 = [](HKEY root, const wchar_t* path) -> bool {
            HKEY key = nullptr;
            if (RegOpenKeyExW(root, path, 0, KEY_READ, &key) != ERROR_SUCCESS) {
              return false;
            }
            RegCloseKey(key);
            return true;
          };
          const wchar_t* kWv2Wow =
              L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\"
              L"{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
          const wchar_t* kWv2 =
              L"SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\"
              L"{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
          const bool present =
              probe_wv2(HKEY_LOCAL_MACHINE, kWv2Wow) ||
              probe_wv2(HKEY_LOCAL_MACHINE, kWv2) ||
              probe_wv2(HKEY_CURRENT_USER, kWv2);
          LogLine(L"[compat] webview2_runtime=%s (settings need it; "
                  L"fences/dock/pet do not)",
                  present ? L"present" : L"missing");
        }
        // 改为按需懒加载：启动阶段不再预热隐藏的设置页 WebView2，
        // 避免未打开设置页时常驻 6 个 msedgewebview2 进程占用 ~390 MB 内存与 GPU 合成资源。
        return 0;
      }
      if (wparam == kTimerOverlayRefresh) {

        // Re-upload visible overlays a few times after boot so hybrid-GPU
        // (Optimus / AMD switchable) machines that lost the initial layered
        // blit recover without a desktop click.
        self->RefreshOverlays();
        if (--self->overlay_refresh_left_ > 0) {
          SetTimer(hwnd, kTimerOverlayRefresh, 1600, nullptr);
        } else {
          KillTimer(hwnd, kTimerOverlayRefresh);
        }
        return 0;
      }
      if (wparam == kTimerRestore) {
        bool apps_fg_quiet = false;
        if (self->DesktopChromeMayRestack()) {
          // Periodic keepalive (4s): restack when buried. SoftSeat only uses
          // FRAMECHANGED on real owner/style changes now — do NOT re-Present
          // every healthy fence (was N× full ULW blit every 4s).
          // Under open apps: Fences-style quiet — dirty ULW only, no Healthy /
          // Z-order walk (burial is irrelevant under APPWINDOWs; desk FG hook
          // restacks when the user returns to the desktop).
          apps_fg_quiet = IsAppsForegroundQuiet();
          // Show-desktop (Win+D) outranks the "apps quiet" shortcut: while the
          // desktop is what the user is looking at, a hidden/buried fence is
          // visible breakage, not an acceptable idle state. The quiet branch
          // only refreshes dirty ULW and never re-seats Z-order, so taking it
          // here would leave the fences missing until the next user action.
          const bool show_desktop_now = IsShowDesktopActive();
          if (apps_fg_quiet && !show_desktop_now) {
            for (auto& fence : self->fences_) {
              if (!fence || !fence->Hwnd() ||
                  !fence->VisibleOnPage(self->current_page_)) {
                continue;
              }
              if (!IsWindowVisible(fence->Hwnd()) || IsIconic(fence->Hwnd())) {
                continue;
              }
              if (fence->LayerDirty()) {
                fence->RefreshLayer();
              }
            }
          } else {
            const bool unhealthy = !self->DesktopChromeHealthy();
            for (auto& fence : self->fences_) {
              if (!fence || !fence->Hwnd() ||
                  !fence->VisibleOnPage(self->current_page_)) {
                continue;
              }
              // Tabbed fences: hidden group members are not "buried".
              if (!fence->TabGroup().empty() && !fence->TabActive()) {
                continue;
              }
              if (!IsWindowVisible(fence->Hwnd()) || IsIconic(fence->Hwnd())) {
                continue;
              }
              if (fence->LayerDirty() || unhealthy ||
                  !IsOverlayAboveDefView(fence->Hwnd())) {
                fence->RefreshLayer();
              }
            }
            self->RestoreDesktopChrome();
          }
        }
        // Stretch under apps FG (market: idle chrome nearly silent).
        // When settings/modals block restack, keep 4s so we resume promptly.
        const UINT want =
            (self->DesktopChromeMayRestack() && apps_fg_quiet) ? 10000u
                                                              : 4000u;
        if (want != self->restore_tick_ms_) {
          self->restore_tick_ms_ = want;
          SetTimer(hwnd, kTimerRestore, want, nullptr);
        }
        return 0;
      }
      if (wparam == kTimerBandSettle) {
        if (!self->DesktopChromeMayRestack()) {
          KillTimer(hwnd, kTimerBandSettle);
          self->band_restore_left_ = 0;
          self->band_restore_force_ = false;
          self->band_settle_started_ms_ = 0;
          return 0;
        }
        self->RestoreDesktopChrome();
        if (--self->band_restore_left_ <= 0) {
          KillTimer(hwnd, kTimerBandSettle);
          self->band_restore_left_ = 0;
          self->band_restore_force_ = false;
          self->band_settle_started_ms_ = 0;
        } else {
          // Budget still has ticks left — extend it if the band state has not
          // settled yet (the Win+D animation is longer than 3 × 100ms on some
          // systems, and spending the whole budget mid-animation left the
          // fences hidden until the next keepalive).
          self->ExtendBandSettleIfTransitioning();
        }
        return 0;
      }
      if (wparam == kTimerPet) {
        self->pet_.Tick();
        // P2-24: match Python idle throttle (33ms active / ~220ms idle+away).
        const UINT want =
            static_cast<UINT>((std::max)(16, self->pet_.WantedTickMs()));
        if (want != self->pet_tick_ms_) {
          self->pet_tick_ms_ = want;
          SetTimer(hwnd, kTimerPet, want, nullptr);
        }
        // Only poll ffmpeg when a session may be live — merge/prompt is heavy.
        if (ScreenRecordSessionLive()) {
          (void)IsScreenRecording();
        }
        return 0;
      }
      if (wparam == kTimerWatch) {
        if (self->session_locked_) {
          return 0;
        }
        self->OnDisplayTopologyMaybeChanged();
        // Watch portal root + drilled-in cwd (scan uses PortalBrowsePath).
        std::vector<std::wstring> portals;
        for (const auto& fence : self->fences_) {
          if (!fence || fence->PortalPath().empty()) {
            continue;
          }
          portals.push_back(fence->PortalPath());
          const std::wstring browse = fence->PortalBrowsePath();
          if (!browse.empty() &&
              _wcsicmp(browse.c_str(), fence->PortalPath().c_str()) != 0) {
            portals.push_back(browse);
          }
        }
        self->DrainSaveFailureNotice();
        VaultHttpMaybeRefreshSession();  // internally throttled
        self->desktop_watch_.SetExtraFolders(portals);
        // Sticky-prune dead pins (Python prune_missing_virtual_items): runs on
        // the same 2s tick, throttled to 30s, 45s grace for save-then-rewrite.
        self->PruneStickyMissingPins();
        // Desktop/user folder changes come from SHChangeNotify. Poll is the
        // backup for portal folders + OneDrive quirks that skip shell events.
        if (self->desktop_watch_.PollChanged()) {
          self->ScheduleDesktopContentRefresh();
        }
        // Fences/Rainmeter keepalive: Explorer rebuild or burial under DefView.
        // Under open apps, skip Healthy walk (restore timer covers dirty); still
        // react to Explorer rebuild so a shell restart does not leave ghosts.
        const bool apps_fg_quiet = IsAppsForegroundQuiet();
        if (PollExplorerDesktopRebuild() ||
            (!apps_fg_quiet && !self->DesktopChromeHealthy())) {
          self->ScheduleDesktopBandRestore();
        }
        const UINT want = apps_fg_quiet ? 8000u : 2000u;
        if (want != self->watch_tick_ms_) {
          self->watch_tick_ms_ = want;
          SetTimer(hwnd, kTimerWatch, want, nullptr);
        }
        return 0;
      }
      if (wparam == kTimerDesktopShell) {
        KillTimer(hwnd, kTimerDesktopShell);
        self->OnDesktopContentRefresh();
        return 0;
      }
      if (wparam == kTimerBootDeferred) {
        KillTimer(hwnd, kTimerBootDeferred);
        self->RunDeferredBootTasks();
        return 0;
      }
      if (wparam == kTimerUpdate) {
        KillTimer(hwnd, kTimerUpdate);
        self->update_timer_ = 0;
        self->MaybeStartupUpdateCheck();
        return 0;
      }
      if (wparam == kTimerDeferredCapture) {
        KillTimer(hwnd, kTimerDeferredCapture);
        self->StartRegionCapture();
        return 0;
      }
      if (wparam == kTimerOpenSettingsOrg) {
        KillTimer(hwnd, kTimerOpenSettingsOrg);
        if (self->settings_.IsOpen()) {
          PushOrganizePage(&self->settings_, self->pins_, self->rules_,
                           self->fences_, self->current_page_);
        }
        return 0;
      }
      if (wparam == kTimerIconsRefresh) {
        KillTimer(hwnd, kTimerIconsRefresh);
        self->RefreshIconGrids();
        self->RefreshDesktopIcons();
        return 0;
      }
      if (wparam == kTimerMemTrim) {
        // Periodic background trim when settings is not the active UI.
        if (!self->settings_.IsOpen()) {
          self->TrimMemory();
        }
        return 0;
      }
      if (wparam == kTimerPersistLayouts) {
        KillTimer(hwnd, kTimerPersistLayouts);
        self->PersistLayouts();
        return 0;
      }
      if (wparam == kTimerWarmFences) {
        KillTimer(hwnd, kTimerWarmFences);
        return 0;
      }
      if (wparam == kTimerClipboard) {
        KillTimer(hwnd, kTimerClipboard);
        // Only repaint when cut-ghost state may have changed (cut on, or
        // clearing a previous cut). Plain text/Office clipboard noise skips.
        bool cut = false;
        std::vector<std::wstring> files;
        ClipboardGetFilesWithEffect(&files, &cut);
        static bool had_cut_ghost = false;
        if (!cut && !had_cut_ghost) {
          return 0;
        }
        had_cut_ghost = cut;
        for (auto& fence : self->fences_) {
          if (!fence || !fence->Hwnd()) {
            continue;
          }
          if (IsWindowVisible(fence->Hwnd()) && !IsIconic(fence->Hwnd())) {
            fence->RefreshLayer();
          }
        }
        // Public floats share Explorer cut-ghost dimming.
        if (self->public_host_.HasItems()) {
          self->public_host_.RefreshLayer();
        }
        return 0;
      }
      if (wparam == kTimerRevealPublic) {
        KillTimer(hwnd, kTimerRevealPublic);
        // Quiet re-blit only — full ForceRemapPresent here would flash.
        if (!self->icons_visible_intent_ && self->public_host_.HasItems()) {
          self->public_host_.RefreshLayer();
        }
        self->reveal_public_left_ = 0;
        return 0;
      }
      if (wparam == kTimerReflowPublic) {
        KillTimer(hwnd, kTimerReflowPublic);
        // Post-page-switch: pet clear + float reflow (kept off the click path).
        if (self->pet_visible_) {
          std::vector<RECT> fence_rects;
          for (const auto& fence : self->fences_) {
            if (!fence || !fence->Hwnd() || !IsWindowVisible(fence->Hwnd())) {
              continue;
            }
            if (!fence->VisibleOnPage(self->current_page_)) {
              continue;
            }
            RECT wr{};
            if (GetWindowRect(fence->Hwnd(), &wr)) {
              fence_rects.push_back(wr);
            }
          }
          self->pet_.NudgeClearOfFenceBottoms(fence_rects);
        }
        if (self->public_visible_) {
          // Page membership lives in float_placements — rebuild, don't just
          // reflow the previous page's slots.
          self->RebuildPublicItems();
        }
        return 0;
      }
      if (wparam == kTimerDisplayChange) {
        KillTimer(hwnd, kTimerDisplayChange);
        self->display_change_timer_ = 0;
        self->OnDisplayChangeTimerFired();
        return 0;
      }
      break;
    case kMsgOrganizeDone:
      self->OnOrganizeDone(reinterpret_cast<OrganizeJobResult*>(lparam));
      return 0;
    case kMsgUpdateCheckDone:
      self->OnUpdateCheckDone(reinterpret_cast<UpdateCheckResult*>(lparam));
      return 0;
    case kMsgUpdateInstallDone:
      self->OnUpdateInstallDone(reinterpret_cast<UpdateInstallResult*>(lparam));
      return 0;
    case kMsgUpdateInstallLaunched:
      self->OnUpdateInstallLaunched(
          reinterpret_cast<UpdateInstallResult*>(lparam));
      return 0;
    case kMsgUpdateProgress:
      self->OnUpdateProgress(static_cast<int>(wparam));
      return 0;
    case kTrayMsg: {
      // NOTIFYICON_VERSION_4 packs the event in LOWORD(lparam).
      const UINT tray_ev = LOWORD(lparam);
      if (tray_ev == WM_LBUTTONDBLCLK || tray_ev == WM_LBUTTONUP ||
          tray_ev == NIN_SELECT || tray_ev == NIN_KEYSELECT) {
        // Market/tray apps: if settings is already up (or minimized), always
        // raise it — debounce only coalesces closed→open click storms
        // (VERSION_4 NIN_SELECT + WM_LBUTTONUP).
        if (self->settings_.IsOpen() ||
            (self->settings_.Hwnd() && IsIconic(self->settings_.Hwnd()))) {
          self->OpenSettings();
        } else if (self->TryConsumeTrayOpen()) {
          self->OpenSettings();
        }
        return 0;
      }
      if (tray_ev == WM_RBUTTONUP || tray_ev == WM_CONTEXTMENU) {
        // Market/Python tray: short primary list + 扩展/帮助 submenus (not a
        // kitchen-sink of every settings action).
        POINT pt{};
        GetCursorPos(&pt);
        HMENU menu = CreatePopupMenu();
        const std::wstring ver_hdr =
            IsDevRuntime()
                ? (L"DeskTidy v" + NativeDisplayVersion() + L" [" +
                   Tr("tray_dev_build") + L"]")
                : (L"DeskTidy v" + NativeProductVersion());
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, ver_hdr.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 1, Tr("tray_open_settings").c_str());
        AppendMenuW(menu, MF_STRING, 17, Tr("hk_organize").c_str());
        AppendMenuW(menu, MF_STRING, 13, Tr("peek").c_str());
        AppendMenuW(menu, MF_STRING, 18,
                    Tr("tray_collapse_expand_all").c_str());
        AppendMenuW(menu, MF_STRING, 45,
                    Tr(self->pet_visible_ ? "pet_tray_hide" : "pet_tray_show")
                        .c_str());
        AppendMenuW(menu, MF_STRING, 7, Tr("screenshot").c_str());
        if (IsScreenRecording() || self->prefs_.record_enabled) {
          AppendMenuW(
              menu, MF_STRING, 8,
              IsScreenRecording()
                  ? Tr(IsScreenRecordPaused() ? "tray_record_resume"
                                              : "tray_record_stop")
                        .c_str()
                  : Tr("record").c_str());
        }

        HMENU ext = CreatePopupMenu();
        // 托盘入口看扩展开关：DeskNote 禁用时不显示笔记入口。
        if (self->prefs_.notepad_enabled) {
          AppendMenuW(ext, MF_STRING, 2, Tr("notes").c_str());
        }
        if (self->prefs_.calculator_enabled) {
          AppendMenuW(ext, MF_STRING, 32, Tr("calculator").c_str());
        }
        // SSH 终端托盘入口（F2-16）：仅启用时显示。
        if (self->prefs_.ssh_terminal_enabled) {
          AppendMenuW(ext, MF_STRING, 47, Tr("tray_ssh_terminal").c_str());
        }
        AppendMenuW(ext, MF_STRING, 4, Tr("search").c_str());
        AppendMenuW(ext, MF_SEPARATOR, 0, nullptr);
        // 验证器禁用时托盘不显示入口，更不自动启用功能开关。
        if (self->prefs_.totp_widget_enabled) {
          AppendMenuW(ext, MF_STRING, 42, Tr("tray_authenticator").c_str());
          AppendMenuW(ext, MF_STRING, 43,
                      Tr("tray_authenticator_add").c_str());
        }
        // 账号项：未登录只保留克制的「登录云同步…」入口；已登录带
        // 账号名与解锁态（点击仍是解锁/切换账号），并另加
        // 「退出登录…」走 LogoutTotpAccount 的统一确认。菜单 id 46
        // 为本菜单未用号（现有 1/2/4/7/8/10/13/14/17/18/29/32/34/41-45）。
        {
          const std::wstring login = CurrentAccountLogin();
          const std::wstring account_label =
              login.empty()
                  ? Tr("tray_account_signed_out")
                  : TrFmt(VaultHttpHasMasterKey()
                              ? "tray_account_unlocked"
                              : "tray_account_locked",
                          EscapeMenuText(login));
          AppendMenuW(ext, MF_STRING, 44, account_label.c_str());
          if (!login.empty()) {
            AppendMenuW(ext, MF_STRING, 46,
                        Tr("tray_account_logout").c_str());
          }
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(ext),
                    Tr("tray_extensions").c_str());

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        HMENU help = CreatePopupMenu();
        AppendMenuW(help, MF_STRING, 34, Tr("tray_guide").c_str());
        AppendMenuW(help, MF_STRING, 10, Tr("updates").c_str());
        AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(help, MF_STRING, 41, Tr("tray_about").c_str());
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(help),
                    Tr("help").c_str());

        AppendMenuW(menu, MF_STRING, 29, Tr("exit").c_str());
        // Bold default = the tray double-click action （打开设置）,
        // the standard tray-menu convention; previously no item was
        // marked default, so the primary action read like the rest.
        SetMenuDefaultItem(menu, 1, FALSE);
        SetForegroundWindow(hwnd);
        const int cmd =
            TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                           pt.x, pt.y, 0, hwnd, nullptr);
        // Required so the menu dismisses correctly next click.
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
        switch (cmd) {
          case 1:
            self->OpenSettings();
            break;
          case 2:
            self->OpenNotes();
            break;
          case 4:
            self->OpenSearch();
            break;
          case 7:
            // 延后 180ms 启动截图，等待托盘菜单完全淡出并刷新 DWM，防止截进菜单残影。
            SetTimer(hwnd, kTimerDeferredCapture, 180, nullptr);
            break;
          case 8:
            if (IsScreenRecording() && IsScreenRecordPaused()) {
              PauseScreenRecord(false);
            } else {
              StartScreenRecord(self->settings_.Hwnd());
            }
            break;
          case 10:
            OpenUpdatePage(self->settings_.Hwnd());
            break;
          case 13:
            self->TogglePeek();
            break;
          case 18:
            self->ToggleAllFencesCollapsed();
            break;
          case 14:
            self->ToggleFencesVisible();
            break;
          case 17:
            self->OrganizeVirtual();
            break;
          case 32:
            if (!self->prefs_.calculator_enabled) {
              ShowToast(Tr("toast_calculator_disabled"));
            } else {
              OpenCalculator();
            }
            break;
          case 47:
            self->OpenSshTerminal();
            break;
          case 42:
            self->ToggleTotpWidget();
            break;
          case 43:
            self->OpenTotpAddDialog();
            break;
          case 44:
            self->OpenTotpAccountDialog(VaultHttpLoggedIn() &&
                                        !VaultHttpHasMasterKey());
            break;
          case 46:
            self->LogoutTotpAccount();
            break;
          case 34:
            ShowAppHelp(self->settings_.Hwnd());
            break;
          case 41: {
            const std::wstring channel_tag =
                IsDevRuntime() ? L"（源码开发版）" : L"（正式版）";
            const std::wstring about_msg =
                L"DeskTidy 桌面整理" + channel_tag +
                L"\n版本 " + NativeDisplayVersion() +
                L"\n目录 " + NativeExeDir() +
                L"\n\n官网 / 发布页：\ngithub.com/Bowen-Yu0926/DeskTidy\n\n"
                L"「确定」打开发布页\n「取消」打开使用说明";
            if (MistConfirm(hwnd, L"关于 DeskTidy", about_msg.c_str(),
                            MistMsgTone::Info)) {
              ShellExecuteW(
                  nullptr, L"open",
                  L"https://github.com/Bowen-Yu0926/DeskTidy/releases/latest",
                  nullptr, nullptr, SW_SHOWNORMAL);
            } else {
              ShowAppHelp(self->settings_.Hwnd());
            }
            break;
          }
          case 45:
            self->TogglePet();
            break;
          case 29:
            self->RequestQuit();
            break;
          default:
            break;
        }
        return 0;
      }
      return 0;
    }
    case WM_DPICHANGED: {
      const int new_dpi = static_cast<int>(HIWORD(wparam));
      const int old_dpi = self->app_dpi_ > 0 ? self->app_dpi_ : 96;
      if (new_dpi > 0) {
        self->app_dpi_ = new_dpi;
      }
      // Per-monitor DPI / work-area cache holds the previous DPI; a monitor
      // move across a DPI boundary arrives here without WM_DISPLAYCHANGE.
      InvalidateDisplayGeomCache();
      LogLine(L"[dpi] WM_DPICHANGED %d -> %d (chrome refresh, no fence frame scale)",
              old_dpi, new_dpi);
      // Fences-class / PerMonitorV2: fence frames are screen-space; chrome
      // paints via GetDpiForWindow. Globally scaling every fence geometry
      // from the message window's DPI delta mis-scales secondary monitors.
      const IconGridMetrics grid = QueryIconGridMetrics();
      for (auto& fence : self->fences_) {
        if (fence) {
          fence->SetIconGrid(grid);
        }
      }
      auto window_dpi = [](HWND hwnd) -> int {
        if (!hwnd || !IsWindow(hwnd)) {
          return SystemDpi();
        }
        RECT rc{};
        GetWindowRect(hwnd, &rc);
        POINT c{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
        return DpiAtPoint(c);
      };
      // Dock: re-apply design metrics for the monitor it sits on.
      self->dock_.RelayoutForDpi();
      // Pet / public: only rescale geometry when that window's monitor DPI
      // actually matches the notification (avoid cross-monitor stomps).
      auto maybe_rescale = [new_dpi, old_dpi, &window_dpi](HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) {
          return;
        }
        if (window_dpi(hwnd) != new_dpi) {
          return;
        }
        RECT rc{};
        GetWindowRect(hwnd, &rc);
        int x = rc.left;
        int y = rc.top;
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        ScaleRectForDpi(&x, &y, &w, &h, old_dpi, new_dpi);
        RECT rr{x, y, x + w, y + h};
        ClampRectToWorkArea(&rr);
        SetWindowPos(hwnd, nullptr, rr.left, rr.top, rr.right - rr.left,
                     rr.bottom - rr.top, SWP_NOZORDER | SWP_NOACTIVATE);
      };
      // Pet handles its own WM_DPICHANGED (suggested rect + ScaledW/H);
      // rescaling it here too double-scaled size and absolute position
      // depending on message order (AUDIT2/3 P2 双重 DPI 缩放).
      maybe_rescale(self->public_host_.Hwnd());
      // Caption font + icon bitmaps are baked at the old DPI; drop them so the
      // next paint (RebuildPublicItems below) rebuilds at the new one.
      self->public_host_.InvalidateDpiCaches();
      self->RebuildDockItems();
      self->RebuildPublicItems();
      self->pet_.SetPages(self->page_names_, self->current_page_);
      if (self->IslandShouldShow() && self->dynamic_island_.Hwnd()) {
        self->dynamic_island_.SetPages(self->page_names_, self->current_page_);
        self->dynamic_island_.RefreshLayer();
      }
      self->PersistLayouts();
      return 0;
    }
    case WM_DWMCOMPOSITIONCHANGED: {
      // DWM reconnect (Optimus/AMD adapter switch, RDP, driver reset) drops
      // previously uploaded layered pixels while windows stay "visible".
      // Re-upload on a short delay so the compositor finishes re-initializing.
      // Use max() so a DWM event never truncates the boot recovery budget.
      self->overlay_refresh_left_ =
          (std::max)(self->overlay_refresh_left_, 2);
      SetTimer(hwnd, kTimerOverlayRefresh, 400, nullptr);
      return 0;
    }
    case WM_SETTINGCHANGE: {
      if (wparam == SPI_SETWORKAREA) {
        InvalidateDisplayGeomCache();
        if (self->IslandShouldShow() && self->dynamic_island_.Hwnd()) {
          self->dynamic_island_.SetPages(self->page_names_, self->current_page_);
          self->dynamic_island_.RefreshLayer();
        }
        // Taskbar moved/resized: the island re-seats above, but the
        // Dock (edge-anchored) and the pet kept their old seats and
        // could sit under the taskbar until the fingerprint watch
        // reloaded fences (and even then neither was re-seated).
        // Fences deliberately wait for the profile converge so a
        // taskbar toggle-back restores their stored geometry.
        self->dock_.RelayoutForDpi();
        self->pet_.ClampToWorkArea();
        if (self->public_visible_ && self->public_host_.Hwnd()) {
          self->public_host_.Reflow();
        }
      }
      // P2-17: Explorer icon size / spacing changes → refresh fence grids.
      if (wparam == SPI_SETICONMETRICS || wparam == SPI_SETICONS ||
          wparam == SPI_SETNONCLIENTMETRICS ||
          (lparam &&
           (_wcsicmp(reinterpret_cast<LPCWSTR>(lparam), L"WindowMetrics") ==
                0 ||
            _wcsicmp(reinterpret_cast<LPCWSTR>(lparam), L"Environment") ==
                0))) {
        SetTimer(hwnd, kTimerIconsRefresh, 300, nullptr);
      }
      if (wparam == SPI_SETDESKWALLPAPER ||
          (lparam &&
           _wcsicmp(reinterpret_cast<LPCWSTR>(lparam), L"ImmersiveColorSet") ==
               0)) {
        bool chameleon_in_use =
            self->prefs_.page_bar_style == kChameleonStyleId ||
            self->prefs_.theme_id == kChameleonStyleId;
        for (auto& fence : self->fences_) {
          if (fence && fence->StyleId() == kChameleonStyleId) {
            chameleon_in_use = true;
          }
        }
        if (chameleon_in_use) {
          RefreshChameleonPalette();
          for (auto& fence : self->fences_) {
            if (fence && fence->StyleId() == kChameleonStyleId) {
              fence->RefreshStyleFromPreset();
            }
          }
          if (self->prefs_.page_bar_style == kChameleonStyleId ||
              self->prefs_.theme_id == kChameleonStyleId) {
            self->ApplyChromeTheme();
          }
        } else {
          // Nobody shows chameleon: don't decode the wallpaper on the UI
          // thread now; the next chameleon lookup re-samples lazily.
          InvalidateChameleonPalette();
        }
        self->PushExtensionSettings();
      }
      break;
    }
    case WM_WTSSESSION_CHANGE: {
      if (wparam == WTS_SESSION_LOCK) {
        self->session_locked_ = true;
        LogLine(L"[session] locked - pausing animations, watch and display handling");
        if (self->pet_timer_) {
          KillTimer(hwnd, kTimerPet);
          self->pet_timer_ = 0;
        }
        if (self->restore_timer_) {
          KillTimer(hwnd, kTimerRestore);
          self->restore_timer_ = 0;
        }
        self->band_restore_left_ = 0;
        KillTimer(hwnd, kTimerBandSettle);
        if (self->display_change_timer_) {
          KillTimer(hwnd, kTimerDisplayChange);
          self->display_change_timer_ = 0;
        }
        return 0;
      }
      if (wparam == WTS_SESSION_UNLOCK) {
        self->session_locked_ = false;
        LogLine(L"[session] unlocked - resuming");
        if (!self->pet_timer_) {
          self->pet_timer_ =
              SetTimer(hwnd, kTimerPet, self->pet_tick_ms_, nullptr);
        }
        if (!self->restore_timer_) {
          self->restore_timer_ =
              SetTimer(hwnd, kTimerRestore, self->restore_tick_ms_, nullptr);
        }
        InvalidateDisplayGeomCache();
        self->ScheduleDesktopBandRestore();
        // Give the desktop shell 600ms to recover after unlock, then check topology
        if (!self->display_change_timer_) {
          self->display_change_stage_ = 1;
          self->display_change_timer_ =
              SetTimer(hwnd, kTimerDisplayChange, 600, nullptr);
        }
        return 0;
      }
      break;
    }
    case WM_DISPLAYCHANGE: {
      InvalidateDisplayGeomCache();
      if (self->session_locked_) {
        LogLine(L"[display] WM_DISPLAYCHANGE ignored during session lock");
        return 0;
      }
      // Never perform synchronous driver DC probes (CreateDCW) or disk IO inside
      // the broadcast handler. Instead, coalesce all display changes with a debounce timer.
      if (self->display_change_timer_) {
        KillTimer(hwnd, kTimerDisplayChange);
        self->display_change_timer_ = 0;
      }
      self->display_change_stage_ = 1;
      self->display_change_timer_ =
          SetTimer(hwnd, kTimerDisplayChange, 500, nullptr);
      LogLine(L"[display] WM_DISPLAYCHANGE received, debounce timer scheduled");
      return 0;
    }
    case WM_COPYDATA: {
      const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
      if (cds && cds->dwData == kCliActionMsg && cds->lpData) {
        // cbData-bounded decode + token auth + command whitelist. The
        // payload is sender-controlled: never treat it as NUL-terminated.
        std::wstring action;
        if (ipcguard::DecodeAuthenticatedAction(
                L"main", cds->lpData, cds->cbData,
                secguard::IsAllowedMainCliAction, &action)) {
          auto* queued = new std::wstring(std::move(action));
          if (PostMessageW(hwnd, kMsgCliActionQueued, 0,
                           reinterpret_cast<LPARAM>(queued))) {
            return TRUE;  // authenticated, whitelisted and queued
          }
          delete queued;
          LogLineA("[ipc] main CLI action queue post failed");
          return FALSE;
        }
        LogLineA("[ipc] rejected unauthenticated/invalid main CLI payload");
        return FALSE;
      }
      break;
    }
    case kMsgCliActionQueued: {
      auto* action = reinterpret_cast<std::wstring*>(lparam);
      if (action) {
        self->HandleCliAction(*action);
        delete action;
      }
      return 0;
    }
    case kMsgRelayHotkey: {
      auto* action = reinterpret_cast<std::string*>(lparam);
      if (action) {
        self->OnRelayHotkeyAction(*action);
        delete action;
      }
      return 0;
    }
    case kMsgLlHotkey:
    case WM_HOTKEY: {
      if (self->capturing_hotkey_) {
        return 0;
      }
      int idx = -1;
      if (msg == kMsgLlHotkey) {
        idx = static_cast<int>(wparam);
      } else {
        idx = static_cast<int>(wparam) - static_cast<int>(kHotkeyBase);
      }
      if (idx >= 0 && idx < static_cast<int>(self->hotkeys_.size())) {
        const std::string& id = self->hotkeys_[static_cast<size_t>(idx)].id;
        const ULONGLONG now = GetTickCount64();
        const auto sit = self->hotkey_suppress_until_.find(id);
        if (sit != self->hotkey_suppress_until_.end() && now < sit->second) {
          return 0;  // just-bound chord still held — drop
        }
        const auto lit = self->hotkey_last_fire_.find(id);
        if (lit != self->hotkey_last_fire_.end() && now - lit->second < 300) {
          return 0;  // 300ms debounce against double-fire / LL+RegisterHotKey
        }
        self->hotkey_last_fire_[id] = now;
        self->DispatchHotkey(id);
        return 0;
      }
      break;
    }
    case WM_QUERYENDSESSION:
      return TRUE;
    case WM_ENDSESSION:
      if (wparam != 0 && self) {
        self->Shutdown();
      }
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

namespace {

// 本地时间 → "YYYY-MM-DD HH:MM:SS"
std::wstring LogTimestamp(bool for_file) {
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t buf[32] = {};
  if (for_file) {
    swprintf_s(buf, L"%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond);
  } else {
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth,
               st.wDay, st.wHour, st.wMinute, st.wSecond);
  }
  return buf;
}

// Windows 版本字符串（RtlGetVersion 在 Win10+ 才准确）。失败返回 "unknown"。
std::wstring WindowsVersionString() {
  OSVERSIONINFOEXW vi{};
  vi.dwOSVersionInfoSize = sizeof(vi);
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll) {
    auto rtl = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtl && rtl(&vi) == 0) {
      wchar_t buf[64] = {};
      swprintf_s(buf, L"%u.%u.%u", vi.dwMajorVersion, vi.dwMinorVersion,
                 vi.dwBuildNumber);
      return buf;
    }
  }
  return L"unknown";
}

}  // namespace

void App::ExportSystemLog(HWND owner) {
  // 组装：环境画像（同原诊断报告）+ 完整运行日志
  std::wostringstream env;
  env << L"=== DeskTidy 系统日志 ===\r\n";
  env << L"导出时间: " << LogTimestamp(false) << L"\r\n";
  env << L"版本: " << NativeDisplayVersion()
      << (IsDevRuntime() ? L" (dev)" : L" (release)") << L"\r\n";
  env << L"数据目录: " << NativeDataDir()
      << (IsPortableMode() ? L" [便携模式]" : L" [安装模式]") << L"\r\n";
  env << L"系统: Windows " << WindowsVersionString()
      << L", DPI=" << SystemDpi() << L"\r\n";

  const RECT work = PrimaryWorkArea();
  env << L"主屏工作区: (" << work.left << L"," << work.top << L")-("
      << work.right << L"," << work.bottom << L")\r\n";

  env << L"分区与页面: pages=" << page_names_.size()
      << L", current=" << current_page_
      << L", fences=" << fences_.size()
      << L", pins=" << pins_.size() << L"\r\n";
  env << L"挂件: island=" << (prefs_.dynamic_island_enabled ? 1 : 0)
      << L", dock=" << (dock_visible_ ? 1 : 0)
      << L", pet=" << (pet_visible_ ? 1 : 0) << L"\r\n";
  env << L"\r\n--- 完整运行日志 ---\r\n";

  // 读整份日志（桌面端日志通常几 MB，一次性读入可接受）
  const std::wstring log_path =
      JoinPath(JoinPath(NativeDataDir(), L"logs"), L"desktidy.log");
  std::string log_body;
  {
    std::ifstream fin(log_path, std::ios::binary);
    if (fin) {
      std::ostringstream ss;
      ss << fin.rdbuf();
      log_body = ss.str();
      if (!log_body.empty() && log_body.back() != '\n') log_body.push_back('\n');
    } else {
      log_body = "(日志文件不存在或无法读取)\n";
    }
  }

  // 让用户选保存位置
  wchar_t file_buf[MAX_PATH] = {};
  const std::wstring def_name =
      L"desktidy-log-" + LogTimestamp(true) + L".txt";
  wcsncpy_s(file_buf, def_name.c_str(), _TRUNCATE);

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = owner;
  ofn.lpstrFilter = L"文本日志 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0";
  ofn.lpstrFile = file_buf;
  ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
  ofn.lpstrDefExt = L"txt";
  ofn.lpstrTitle = L"导出系统日志";
  if (!GetSaveFileNameW(&ofn)) {
    return;   // 用户取消
  }

  const std::wstring dst = file_buf;
  FILE* f = nullptr;
  if (_wfopen_s(&f, dst.c_str(), L"wb") != 0 || !f) {
    ShowToast(Tr("toast_export_write_failed"));
    return;
  }

  const std::string head = NarrowUtf8(env.str());
  bool ok = fwrite(head.data(), 1, head.size(), f) == head.size();
  if (ok && !log_body.empty()) {
    ok = fwrite(log_body.data(), 1, log_body.size(), f) == log_body.size();
  }
  fclose(f);

  if (ok) {
    ShowToast(TrFmt("toast_log_exported", dst));
    // 顺手用资源管理器定位到文件，省得用户去找
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(dst.c_str());
    if (pidl) {
      SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
      ILFree(pidl);
    }
  } else {
    ShowToast(Tr("toast_export_write_error"));
  }
}

// ============================================================================
// 验证器面板
// ============================================================================

std::vector<BYTE> App::EnsureTotpMasterKey() {
  // 方案 C：能自动就自动，不能就弹窗。
  //
  // 登录时 VaultHttpLoginEx 已经用明文密码派生过主密钥；但「记住登录」
  // 重启后的场景没有密码，此时主密钥为空，云端验证码无法解密。
  // 这里弹出 Mist 现代解锁卡片（展示当前账号，也可直接切换账号或仅用本机）。
  std::vector<BYTE> key = VaultHttpGetMasterKey();
  if (key.empty() && VaultHttpLoggedIn() && !totp_widget_.Importing()) {
    // 解锁弹窗可切换账号；导入在途时不弹，避免中途换号（导入线程
    // 另有会话代次校验兜底）。
    if (TotpAddDialog::ShowAccountDialog(nullptr, instance_, true)) {
      key = VaultHttpGetMasterKey();
    }
    // 解锁窗可换号/退出：同步上次已知账号并刷新验证器与设置页三态。
    RememberCurrentAccountLogin();
    if (totp_widget_.Hwnd()) {
      totp_widget_.Reload(key);
    }
    PushExtensionSettings();
  }
  return key;
}

void App::OpenTotpAccountDialog(bool unlock_mode) {
  if (totp_export_in_progress_) {
    ShowToast(Tr("toast_totp_exporting_switch"));
    return;
  }
  if (totp_widget_.Importing()) {
    ShowToast(Tr("toast_totp_importing_switch"));
    return;
  }
  HWND owner = settings_.IsOpen() ? settings_.Hwnd() : nullptr;
  if (TotpAddDialog::ShowAccountDialog(owner, instance_, unlock_mode)) {
    std::vector<BYTE> key = VaultHttpGetMasterKey();
    if (totp_widget_.Hwnd()) {
      totp_widget_.Reload(key);
    }
    if (!key.empty()) {
      SecureZeroMemory(key.data(), key.size());
    }
    // 带账号名 + 实际解锁态；解锁窗内退出登录后返回 false 不走这里，
    // 其退出 toast 由对话框宿主侧发出（见 totp_add_dialog.cpp）。
    if (VaultHttpLoggedIn()) {
      ShowToast(AccountSignedInToast());
    }
  } else if (totp_widget_.Hwnd()) {
    // 取消/关闭也可能已在窗内退出或换号：按最新会话刷新面板三态。
    std::vector<BYTE> key = VaultHttpGetMasterKey();
    totp_widget_.Reload(key);
    if (!key.empty()) {
      SecureZeroMemory(key.data(), key.size());
    }
  }
  RememberCurrentAccountLogin();
  PushExtensionSettings();
}

void App::LogoutTotpAccount() {
  // 导入/导出守卫先拦：忙时不弹确认，避免用户确认完才被告知不能退。
  if (totp_export_in_progress_) {
    ShowToast(Tr("toast_totp_exporting_logout"));
    return;
  }
  if (totp_widget_.Importing()) {
    ShowToast(Tr("toast_totp_importing_logout"));
    return;
  }
  const std::wstring login = CurrentAccountLogin();
  if (login.empty()) {
    RememberCurrentAccountLogin();
    PushExtensionSettings();
    return;
  }
  // 统一退出确认（三进程同文案要素）。主按钮自定义为「退出登录」
  // （MistMsgLabels），标题同名 + 正文写明当前账号与三处同时退出。
  HWND owner = settings_.IsOpen() ? settings_.Hwnd() : message_hwnd_;
  const std::wstring logout_label = Tr("account_logout_button");
  if (!MistConfirm(owner, Tr("account_logout_confirm_title").c_str(),
                   TrFmt("account_logout_confirm_body", login).c_str(),
                   MistMsgTone::Warn, false, {logout_label.c_str()})) {
    return;  // 取消：不登出，状态不变
  }
  // 确认框模态期间状态可能变化（导入启动 / 其他窗口换号）：复检，
  // 换号时绝不把新账号当旧账号退出。
  if (totp_export_in_progress_) {
    ShowToast(Tr("toast_totp_exporting_logout"));
    return;
  }
  if (totp_widget_.Importing()) {
    ShowToast(Tr("toast_totp_importing_logout"));
    return;
  }
  if (VaultNormalizeAccount(CurrentAccountLogin()) !=
      VaultNormalizeAccount(login)) {  // A→a 不算换号
    RememberCurrentAccountLogin();
    PushExtensionSettings();
    return;
  }
  // 期望账号登出（F2-15）：锁内比对，确认后最后一瞬换号/锁
  // 不可用时不删新会话、不宣称已登出。成功时内部清在线笔记
  // 待上传队列镜像与磁盘缓存正文（ClearOnlineNoteLocalFiles），
  // 运行中的 DeskNote 再经共享会话广播清内存队列/缓存。
  if (!VaultHttpLogoutExpected(login)) {
    RememberCurrentAccountLogin();
    PushExtensionSettings();
    ShowToast(Tr("toast_logout_failed"));
    return;
  }
  VaultHttpClearMasterKey();
  if (totp_widget_.Hwnd()) {
    totp_widget_.Hide();
    totp_widget_.Reload({});
  }
  // 退出云同步账号仅清理云端会话与隐藏浮窗，保留功能开关与入口（本机验证器或重新登录仍可用）。
  prefs_.totp_panel_open = false;
  RememberCurrentAccountLogin();
  SavePrefsChecked();
  PushExtensionSettings();
  ShowToast(Tr("toast_cloud_signed_out"));
}

void App::OpenSshTerminal() {
  if (!prefs_.ssh_terminal_enabled) {
    ShowToast(Tr("toast_ssh_disabled"));
    return;
  }
  if (!LaunchOrFocusDeskTerm(prefs_.theme_id, prefs_.ui_theme)) {
    MistAlert(settings_.IsOpen() ? settings_.Hwnd() : nullptr, L"SSH 终端",
              (DeskTermExeExists() ? Tr("toast_ssh_open_no_response")
                                   : Tr("toast_ssh_exe_missing"))
                  .c_str(),
              MistMsgTone::Warn);
  }
}

void App::ToggleTotpWidget(bool keyboard) {
  if (!totp_widget_.Hwnd()) {
    return;
  }

  // 「启用」与「面板可见」是两件事：
  //   prefs_.totp_widget_enabled —— 功能开关，只由设置页的勾选决定，
  //                                 同时决定 Dock / 右侧栏是否出现入口。
  //   面板可见性                 —— 运行时状态，点入口切换。
  // 早期把两者混成一个字段，导致点一下入口收起面板就等于关掉功能，
  // Dock 上的「验证器」图标也会在下次刷新 chrome 时消失。
  if (!prefs_.totp_widget_enabled) {
    // 功能开关只由设置页勾选决定：托盘/热键等兜底入口不自动启用，
    // 明示已禁用（与录屏/计算器/DeskNote 入口同口径）。
    ShowToast(Tr("toast_totp_disabled"));
    return;
  }

  if (totp_widget_.IsVisible()) {
    if (totp_export_in_progress_) {
      ShowToast(Tr("toast_totp_exporting_hide"));
      return;
    }
    totp_widget_.Hide();
    prefs_.totp_panel_open = false;
    SavePrefsChecked();
    PushExtensionSettings();
    return;
  }

  std::vector<BYTE> key = EnsureTotpMasterKey();
  // Open next to the entry that was clicked — pet + bubble cluster in pet
  // mode, the island in island mode, the cursor (tray menu) otherwise.
  // The card used to appear at its saved/default spot near the top of
  // the screen, far from the 验证器 button at the pet's feet.
  RECT anchor{};
  const bool have_anchor = EntryAnchorRect(&anchor);
  if (have_anchor) {
    totp_widget_.ShowNear(anchor);
  } else {
    totp_widget_.Show();
  }
  totp_widget_.Reload(key);
  if (!key.empty()) {
    SecureZeroMemory(key.data(), key.size());
  }
  prefs_.totp_panel_open = true;
  SavePrefsChecked();
  PushExtensionSettings();
  if (keyboard) {
    totp_widget_.FocusKeyboard();
  }
}

void App::OpenTotpAddDialog() {
  if (!totp_widget_.Hwnd()) {
    return;
  }
  if (totp_export_in_progress_) {
    ShowToast(Tr("toast_totp_exporting_add_later"));
    return;
  }

  // 本地添加不被登录拦截：未登录直接本地导入，不弹登录窗。
  // 已登录但主密钥未派生（重启后待解锁）才先走解锁页，避免导入
  // 到一半才被要求解锁的堆叠弹窗；明确点「仅使用本机模式」则
  // 本地导入，取消/关闭直接中止。
  HWND owner = settings_.IsOpen() ? settings_.Hwnd() : nullptr;
  std::vector<BYTE> key = VaultHttpGetMasterKey();
  if (key.empty() && totp_widget_.Importing()) {
    // 云端导入在途且主密钥已被清（外部登出等）：等导入结束再加，
    // 避免本地同步写入与在途导入互相覆盖。
    ShowToast(Tr("toast_totp_importing_add"));
    return;
  }
  if (key.empty() && VaultHttpLoggedIn()) {
    bool local_only = false;
    const bool ready = TotpAddDialog::ShowAccountDialog(
        owner, instance_, VaultHttpLoggedIn(), &local_only);
    RememberCurrentAccountLogin();
    key = VaultHttpGetMasterKey();
    if (totp_widget_.Hwnd()) {
      totp_widget_.Reload(key);
    }
    PushExtensionSettings();
    if (!ready && !local_only) {
      if (!key.empty()) SecureZeroMemory(key.data(), key.size());
      return;
    }
  }

  std::vector<totp::OtpauthEntry> entries;
  if (!TotpAddDialog::Show(owner, instance_, &entries) || entries.empty()) {
    if (!key.empty()) SecureZeroMemory(key.data(), key.size());
    return;
  }

  const int total = static_cast<int>(entries.size());
  const bool cloud = !key.empty() && VaultHttpLoggedIn();

  // 先显示面板并确保功能处于启用态、刷新分页器——否则第一次添加
  // 的人会看不到刚出现的「验证器」入口。云端导入在后台逐条上传，
  // 面板标题区显示「导入中…」，完成后再回调提示结果；同步导入
  // 时整个程序冻住 N 次网络往返，就是用户说的「卡一下」。
  if (!totp_widget_.IsVisible()) {
    totp_widget_.Show();
  }
  prefs_.totp_widget_enabled = true;
  prefs_.totp_panel_open = true;
  SavePrefsChecked();
  PushExtensionSettings();
  SyncPageChrome();
  if (cloud) {
    ShowToast(TrFmt("toast_totp_importing_n", std::to_wstring(total)));
  }

  totp_widget_.AddEntriesAsync(
      entries, key, [this, total](int saved, int degraded) {
        const int failed = total - saved;
        if (saved == 0) {
          MessageBoxW(nullptr, L"保存失败，请检查网络或稍后重试。",
                      L"添加验证器", MB_ICONWARNING | MB_OK);
          return;
        }
        if (failed > 0 || degraded > 0) {
          std::wstring msg = L"已添加 " + std::to_wstring(saved) + L" 个";
          if (degraded > 0) {
            msg += L"（其中 " + std::to_wstring(degraded) +
                   L" 个因云端同步失败已存本地，重启后仍可用）";
          }
          if (failed > 0) {
            msg += L"，失败 " + std::to_wstring(failed) + L" 个";
          }
          msg += L"。";
          MessageBoxW(nullptr, msg.c_str(), L"添加验证器",
                      MB_ICONINFORMATION | MB_OK);
          return;
        }
        ShowToast(TrFmt("toast_totp_added_n", std::to_wstring(saved)));
      });
  if (!key.empty()) {
    SecureZeroMemory(key.data(), key.size());
  }
}

void App::ExportTotpQr(HWND owner_hint) {
  if (totp_export_in_progress_) {
    ShowToast(Tr("toast_totp_export_busy"));
    return;
  }
  if (!totp_widget_.Hwnd()) return;
  totp_export_in_progress_ = true;
  totp_widget_.SetExporting(true);

  // 与添加一致：未登录直接导出本机条目，不弹登录窗；已登录待
  // 解锁才先走解锁页，取消直接中止，明确选「仅使用本机模式」
  // 才只导出本地，且确认文案会写明不含云端。
  // 面板内入口传面板 hwnd 作 owner（对话框跟随面板层级）；
  // 设置页入口用设置窗口。面板是桌面层 NOACTIVATE，确认框需
  // topmost 才不会被桌面层压住（见下方 dlg_topmost）。
  HWND owner = (owner_hint && IsWindow(owner_hint))
                   ? owner_hint
                   : (settings_.IsOpen() ? settings_.Hwnd() : nullptr);
  const bool dlg_topmost = owner && owner == totp_widget_.Hwnd();
  std::vector<BYTE> key = VaultHttpGetMasterKey();
  bool local_only = !VaultHttpLoggedIn();
  if (key.empty() && totp_widget_.Importing()) {
    ShowToast(Tr("toast_totp_importing_export"));
    totp_export_in_progress_ = false;
    totp_widget_.SetExporting(false);
    return;
  }
  if (key.empty() && VaultHttpLoggedIn()) {
    const bool ready = TotpAddDialog::ShowAccountDialog(
        owner, instance_, VaultHttpLoggedIn(), &local_only);
    RememberCurrentAccountLogin();
    key = VaultHttpGetMasterKey();
    if (totp_widget_.Hwnd()) {
      totp_widget_.Reload(key);
    }
    PushExtensionSettings();
    if (!ready && !local_only) {
      if (!key.empty()) SecureZeroMemory(key.data(), key.size());
      totp_export_in_progress_ = false;
      totp_widget_.SetExporting(false);
      return;
    }
  }
  const bool cloud = !local_only && !key.empty() && VaultHttpLoggedIn();
  if (!cloud && !local_only && VaultHttpLoggedIn()) {
    // 已登录却没拿到主密钥（解锁未完成）：不能静默只导本地冒充全部。
    if (!key.empty()) SecureZeroMemory(key.data(), key.size());
    totp_export_in_progress_ = false;
      totp_widget_.SetExporting(false);
    MistAlert(owner, L"导出验证器二维码",
              L"云端尚未解锁，已取消导出。解锁后再导出可包含云端账号。",
              MistMsgTone::Warn, dlg_topmost);
    return;
  }
  const std::wstring source_label =
      cloud ? L"云端 + 本机"
            : (VaultHttpLoggedIn() ? L"仅本机（不含云端）" : L"仅本机");
  if (cloud) ShowToast(Tr("toast_totp_pulling"));

  // 每次导出都重新拉取合并，后续新增的账号自动包含在内；
  // 云端拉取在后台线程，不冻 UI。
  const bool started = totp_widget_.FetchExportSnapshot(
      key, cloud,
      [this, cloud, source_label, owner, dlg_topmost](
          TotpWidget::ExportSnapshot snap) {
        auto run = [&]() {
          HWND dlg_owner = (owner && IsWindow(owner))
                               ? owner
                               : (settings_.IsOpen() ? settings_.Hwnd()
                                                     : nullptr);
          if (cloud && (!VaultHttpLoggedIn() || !VaultHttpHasMasterKey())) {
            MistAlert(dlg_owner, L"导出验证器二维码",
                      L"账号状态已变化（已退出或锁定），已取消导出。",
                      MistMsgTone::Warn, dlg_topmost);
            return;
          }
          // 来源标注按实际结果生成，云端失败改导本地时图片不能
          // 仍印「云端 + 本机」。
          const std::wstring actual_label =
              (cloud && snap.cloud_ok)
                  ? L"云端 + 本机"
                  : (VaultHttpLoggedIn() ? L"仅本机（不含云端）"
                                         : L"仅本机");
          if (snap.entries.empty()) {
            MistAlert(dlg_owner, L"导出验证器二维码",
                      !snap.local_complete
                          ? L"本机验证器条目读不出（文件损坏或解密失败），"
                            L"没有可导出的条目。"
                          : ((cloud && !snap.cloud_ok)
                                 ? L"云端拉取失败，本机也没有可导出的验证器。"
                                 : L"没有可导出的验证器。先添加账号后再导出。"),
                      MistMsgTone::Info, dlg_topmost);
            return;
          }
          std::wstring msg = L"将导出 " +
                             std::to_wstring(snap.entries.size()) +
                             L" 个账号的二维码（" + actual_label + L"）。\n";
          if (cloud && !snap.cloud_ok) {
            msg += L"注意：云端拉取失败，本次只能导出本机条目，"
                   L"云端账号不在图片里。继续即表示仅导出本机。\n";
          }
          if (cloud && snap.cloud_ok && !snap.cloud_complete) {
            msg += L"注意：云端有条目解密失败未能导出，"
                   L"图片可能不完整。\n";
          }
          if (!snap.local_complete) {
            msg += L"注意：本机有读不出的验证器条目，"
                   L"导出可能不完整。\n";
          }
          msg += L"\n二维码含账号密钥：拿到图片的人就能生成验证码，"
                 L"等同于密码。不要分享，不要上传网盘或聊天软件；"
                 L"导入完成后请妥善保管或删除图片。\n\n是否继续？";
          // Danger + 自定义主按钮文案（非删除不误显「删除」），
          // 默认焦点落在取消，防回车误导出密钥二维码。
          const std::wstring export_label = Tr("totp_export_continue_button");
          if (!MistConfirm(dlg_owner, L"导出验证器二维码", msg.c_str(),
                           MistMsgTone::Danger, dlg_topmost,
                           {export_label.c_str()})) {
            return;
          }

          SYSTEMTIME st{};
          GetLocalTime(&st);
          wchar_t path[MAX_PATH] = {};
          swprintf_s(path, L"desktidy_totp_qr_%04d%02d%02d.png", st.wYear,
                     st.wMonth, st.wDay);
          OPENFILENAMEW ofn{};
          ofn.lStructSize = sizeof(ofn);
          ofn.hwndOwner = dlg_owner;
          ofn.lpstrFilter = L"PNG 图片 (*.png)\0*.png\0";
          ofn.lpstrFile = path;
          ofn.nMaxFile = MAX_PATH;
          ofn.lpstrTitle = L"导出验证器二维码";
          ofn.Flags =
              OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
          ofn.lpstrDefExt = L"png";
          if (!GetSaveFileNameW(&ofn)) return;  // 取消保存不报错

          TotpQrExportResult res;
          const bool ok =
              ExportTotpQrPng(snap.entries, path, actual_label, &res);
          if (!ok) {
            std::wstring err = res.error.empty() ? L"导出失败。" : res.error;
            if (!res.files.empty()) {
              err += L"\n已生成 " + std::to_wstring(res.files.size()) +
                     L" 张图片，请检查后再决定是否保留。";
            }
            MistAlert(dlg_owner, L"导出验证器二维码", err.c_str(),
                      MistMsgTone::Warn, dlg_topmost);
            return;
          }
          if (!res.failed_names.empty()) {
            std::wstring note = L"已导出 " + std::to_wstring(res.exported) +
                                L" 个账号到：\n" + res.files.front() +
                                L"\n\n以下 " +
                                std::to_wstring(res.failed_names.size()) +
                                L" 个账号生成二维码失败（名称或密钥过长），"
                                L"不在图片里：";
            for (const auto& name : res.failed_names) {
              note += L"\n· " + name;
            }
            MistAlert(dlg_owner, L"导出验证器二维码", note.c_str(),
                      MistMsgTone::Warn, dlg_topmost);
            return;
          }
          if (res.files.size() > 1) {
            ShowToast(TrFmt("toast_totp_qr_exported_multi",
                            std::to_wstring(res.exported),
                            std::to_wstring(res.files.size()),
                            res.files.front()));
          } else {
            ShowToast(TrFmt("toast_totp_qr_exported",
                            std::to_wstring(res.exported), res.files.front()));
          }
        };
        run();
        for (auto& e : snap.entries) {
          if (!e.secret.empty()) {
            SecureZeroMemory(e.secret.data(), e.secret.size());
          }
        }
        totp_export_in_progress_ = false;
      totp_widget_.SetExporting(false);
      });
  if (!key.empty()) SecureZeroMemory(key.data(), key.size());
  if (!started) {
    totp_export_in_progress_ = false;
      totp_widget_.SetExporting(false);
    ShowToast(Tr("toast_totp_busy"));
  }
}

// ============================================================================
// 管理员账号管理
//
// 结果写进 AdminAsyncState（shared_ptr 持有），再用固定的 PostMessage
// 唤醒主线程读取。
//
// 两个设计点：
// 1) 不用 new 传指针——那样必须在对端 delete，消息被丢弃就泄漏。
// 2) 线程捕获 shared_ptr 而不是 this——detach 的线程可能在 App 析构后
//    才跑完，直接访问 this 的成员就是野指针。App 退出时把 alive 置 false，
//    线程醒来发现失效就直接返回，连共享状态都不再写。
// ============================================================================

namespace {

std::wstring AdminUsersToJson(const std::vector<VaultAdminUser>& users) {
  std::wstring out = L"[";
  bool first = true;
  for (const auto& u : users) {
    if (!first) out += L",";
    first = false;
    out += L"{\"id\":" + std::to_wstring(u.id);
    out += L",\"login\":\"" + MistJsonEscape(u.login) + L"\"";
    out += L",\"display_name\":\"" + MistJsonEscape(u.display_name) + L"\"";
    out += L",\"is_admin\":" + std::wstring(u.is_admin ? L"true" : L"false");
    out += L",\"has_key_check\":" +
           std::wstring(u.has_key_check ? L"true" : L"false");
    out += L",\"created_at\":\"" + MistJsonEscape(u.created_at) + L"\"}";
  }
  out += L"]";
  return out;
}

// 作用域结束时清零一段敏感内存（如明文密码）。
//
// 比在每个 return 路径手写 SecureZeroMemory 可靠——漏一条路径就漏一次，
// 而析构一定会跑。
struct ZeroWstringOnExit {
  std::wstring* s;
  explicit ZeroWstringOnExit(std::wstring* target) : s(target) {}
  ~ZeroWstringOnExit() {
    if (s && !s->empty()) {
      SecureZeroMemory(s->data(), s->size() * sizeof(wchar_t));
    }
  }
  ZeroWstringOnExit(const ZeroWstringOnExit&) = delete;
  ZeroWstringOnExit& operator=(const ZeroWstringOnExit&) = delete;
};

// 布尔字段。
//
// MistJsonStringField 只读带引号的字符串值，而前端 JSON.stringify 出来的是
// 裸布尔（"is_admin":true，没有引号），所以这里直接找 "key":true。
bool AdminJsonBool(const std::wstring& json, const wchar_t* key) {
  const std::wstring pat = std::wstring(L"\"") + key + L"\":true";
  if (json.find(pat) != std::wstring::npos) return true;
  // 兼容字符串形式（"true"）与数字形式（1）
  return MistJsonStringField(json, key) == L"true" ||
         MistJsonIntField(json, key, 0) != 0;
}

}  // namespace

void App::AdminListUsers() {
  HWND target = message_hwnd_;
  if (!target) return;
  auto alive = admin_alive_;
  // 确认时捕获期望会话：后台线程发请求前换号则中止，不以新管理员
  // 身份执行旧确认（请求内部复核，见 vault_session_guard.h）。
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  std::thread([alive, target, expected]() {
    std::vector<VaultAdminUser> users;
    std::wstring err;
    const bool ok = VaultHttpAdminListUsers(&users, &err, expected, nullptr);
    {
      std::lock_guard<std::mutex> lk(alive->mu);
      if (!alive->alive) return;   // App 已退出
    }
    auto* r = new AdminResult();
    r->ok = ok;
    r->kind = kAdminKindList;
    r->result = ok ? AdminUsersToJson(users) : L"[]";
    r->error = err;
    if (!::IsWindow(target) ||
        !PostMessageW(target, kMsgAdminDone, 0,
                      reinterpret_cast<LPARAM>(r))) {
      // 窗口已销毁或投递失败：这里负责回收，否则泄漏。
      delete r;
    }
  }).detach();
}

void App::AdminCreateUser(const std::wstring& payload) {
  // payload 是 JSON：{login, password, displayName, is_admin}
  const std::wstring login = MistJsonStringField(payload, L"login");
  std::wstring pwd = MistJsonStringField(payload, L"password");
  // 主线程这份副本在处理完（含所有提前返回）后清零。
  // 线程里另有一份按值捕获的副本，由线程自己清。
  ZeroWstringOnExit zero_pwd(&pwd);
  const std::wstring name = MistJsonStringField(payload, L"displayName");
  const bool isAdmin = AdminJsonBool(payload, L"is_admin");
  if (login.empty() || pwd.empty()) return;

  HWND target = message_hwnd_;
  if (!target) return;
  auto alive = admin_alive_;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  std::thread([alive, target, login, pwd, name, isAdmin, expected]() mutable {
    std::wstring err;
    const bool ok = VaultHttpAdminCreateUser(login, pwd, name, isAdmin, &err,
                                             expected, nullptr);
    // 明文密码用完即清（pwd 是按值捕获的副本）。
    if (!pwd.empty()) {
      SecureZeroMemory(pwd.data(), pwd.size() * sizeof(wchar_t));
    }
    {
      std::lock_guard<std::mutex> lk(alive->mu);
      if (!alive->alive) return;
    }
    auto* r = new AdminResult();
    r->ok = ok;
    r->kind = kAdminKindCreate;
    r->error = err;
    if (!::IsWindow(target) ||
        !PostMessageW(target, kMsgAdminDone, 0,
                      reinterpret_cast<LPARAM>(r))) {
      delete r;
    }
  }).detach();
}

void App::AdminResetPassword(const std::wstring& payload) {
  // payload 是 JSON：{id, password}
  const int uid = MistJsonIntField(payload, L"id", 0);
  std::wstring pwd = MistJsonStringField(payload, L"password");
  ZeroWstringOnExit zero_pwd(&pwd);
  if (uid <= 0 || pwd.empty()) return;

  HWND target = message_hwnd_;
  if (!target) return;
  auto alive = admin_alive_;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  std::thread([alive, target, uid, pwd, expected]() mutable {
    std::wstring err;
    const bool ok =
        VaultHttpAdminResetPassword(uid, pwd, &err, expected, nullptr);
    if (!pwd.empty()) {
      SecureZeroMemory(pwd.data(), pwd.size() * sizeof(wchar_t));
    }
    {
      std::lock_guard<std::mutex> lk(alive->mu);
      if (!alive->alive) return;
    }
    auto* r = new AdminResult();
    r->ok = ok;
    r->kind = kAdminKindReset;
    r->error = err;
    if (!::IsWindow(target) ||
        !PostMessageW(target, kMsgAdminDone, 0,
                      reinterpret_cast<LPARAM>(r))) {
      delete r;
    }
  }).detach();
}

void App::AdminDeleteUser(const std::wstring& payload) {
  // payload 是 JSON：{id}
  const int uid = MistJsonIntField(payload, L"id", 0);
  if (uid <= 0) return;

  HWND target = message_hwnd_;
  if (!target) return;
  auto alive = admin_alive_;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  std::thread([alive, target, uid, expected]() {
    std::wstring err;
    const bool ok = VaultHttpAdminDeleteUser(uid, &err, expected, nullptr);
    {
      std::lock_guard<std::mutex> lk(alive->mu);
      if (!alive->alive) return;
    }
    auto* r = new AdminResult();
    r->ok = ok;
    r->kind = kAdminKindDelete;
    r->error = err;
    if (!::IsWindow(target) ||
        !PostMessageW(target, kMsgAdminDone, 0,
                      reinterpret_cast<LPARAM>(r))) {
      delete r;
    }
  }).detach();
}
