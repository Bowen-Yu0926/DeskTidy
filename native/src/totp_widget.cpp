#include "totp_widget.h"

#include <objidl.h>
#include <dpapi.h>
#include <gdiplus.h>
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <cstring>
#include <ctime>
#include <thread>

#include "desktop_dblclick.h"
#include "desktop_shell.h"
#include "display_geom.h"
#include "log.h"
#include "mist_msg.h"
#include "paths_util.h"
#include "toast.h"
#include "fence_style.h"
#include "i18n.h"
#include "theme_surface.h"
#include "vault_crypto.h"
#include "vault_http.h"

#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "imm32.lib")

namespace {

// DeskTidyNative* like every other overlay: the desktop-blank mouse hook
// recognizes our chrome by class prefix, and the old DeskTidyTotpCard
// name fell outside it (clicks on the card hid the card).
constexpr wchar_t kTotpClass[] = L"DeskTidyNativeTotpCard";
constexpr UINT_PTR kTimerTick = 0x7A01;
constexpr UINT_PTR kTimerCaret = 0x7A02;
constexpr UINT kMsgRemoteLoaded = WM_APP + 0x51;
constexpr UINT kMsgAddDone = WM_APP + 0x52;
constexpr UINT kMsgExportLoaded = WM_APP + 0x53;

// 本地条目文件锁：后台导入线程的降级落盘（AppendLocal 读-合并-写）
// 与 UI 线程的 SaveLocal/LoadLocal 必须串行，否则两边同时写
// totp_local.json 会互相覆盖丢条目。recursive：AppendLocal 持锁
// 期间还会调同样持锁的 ReadLocalFile/WriteLocalFile。
std::recursive_mutex& LocalFileMutex() {
  static std::recursive_mutex mu;
  return mu;
}

// 导入批次的会话绑定校验：账号规范化口径与 notes_cloud_sync 一致
// （去空白、ASCII 小写）。代次或账号任一变化都视为登出/换号。
std::wstring NormalizeImportAccount(const std::wstring& login) {
  std::wstring out;
  for (wchar_t c : login) {
    if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') continue;
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    out.push_back(c);
  }
  return out;
}

bool ImportSessionMatches(uint64_t session_gen, const std::wstring& account) {
  if (account.empty()) {
    return !VaultHttpLoggedIn();
  }
  return VaultHttpLoggedIn() &&
         VaultHttpSessionGeneration() == session_gen &&
         NormalizeImportAccount(VaultHttpSessionLogin()) == account;
}

constexpr int kBaseW = 480;
constexpr int kRowH = 64;
constexpr int kGroupH = 28;
constexpr int kHeaderH = 64;
constexpr int kSearchH = 48;
constexpr int kFooterH = 34;
constexpr int kEmptyBodyH = 150;
constexpr int kMaxBodyH = 500;

constexpr char kDpapiPrefix[] = "DPAPI:";

void EnsureGdiplus() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}

void AddRoundRectPath(Gdiplus::GraphicsPath* p, float x, float y, float w,
                      float h, float r) {
  p->Reset();
  const float d = r * 2.f;
  p->AddArc(x, y, d, d, 180.f, 90.f);
  p->AddArc(x + w - d, y, d, d, 270.f, 90.f);
  p->AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
  p->AddArc(x, y + h - d, d, d, 90.f, 90.f);
  p->CloseFigure();
}

// GDI+ 直通 alpha → ULW 预乘（主题底 bubble_alpha<255 后必需，
// 与灵动岛/时钟同口径的条件预乘，避免二次压暗）。
void PremultiplyLayer(void* bits, int w, int h) {
  auto* px = static_cast<uint32_t*>(bits);
  const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
  for (size_t i = 0; i < total; ++i) {
    const uint32_t c = px[i];
    const uint32_t a = (c >> 24) & 0xFFu;
    if (a == 0) {
      px[i] = 0;
    } else if (a < 255) {
      uint32_t r = (c >> 16) & 0xFFu;
      uint32_t g = (c >> 8) & 0xFFu;
      uint32_t b = c & 0xFFu;
      if (r > a || g > a || b > a) {
        r = (r * a + 127u) / 255u;
        g = (g * a + 127u) / 255u;
        b = (b * a + 127u) / 255u;
        px[i] = (a << 24) | (r << 16) | (g << 8) | b;
      }
    }
  }
}

// 头像底色：按名称哈希取色，保证同一账号每次颜色一致。
Gdiplus::Color AvatarColor(const std::wstring& name) {
  static const Gdiplus::Color kPalette[] = {
      Gdiplus::Color(255, 26, 115, 232),   // blue
      Gdiplus::Color(255, 30, 142, 62),    // green
      Gdiplus::Color(255, 217, 48, 37),    // red
      Gdiplus::Color(255, 249, 171, 0),    // amber
      Gdiplus::Color(255, 147, 52, 230),   // purple
      Gdiplus::Color(255, 18, 181, 203),   // cyan
  };
  uint32_t h = 0;
  for (wchar_t c : name) h = h * 31u + static_cast<uint32_t>(c);
  return kPalette[h % (sizeof(kPalette) / sizeof(kPalette[0]))];
}

std::wstring LocalDataPath() {
  // 统一遵守 NativeDataDir()：便携模式下落盘到 <ExeDir>\data，避免在宿主机
  // %LOCALAPPDATA% 残留离线 TOTP 密钥文件。
  const std::wstring dir = NativeDataDir();
  if (dir.empty()) return L"";
  CreateDirectoryW(dir.c_str(), nullptr);
  return JoinPath(dir, L"totp_local.json");
}

bool ProtectLocalBytes(const std::string& plain, std::string* out_line) {
  if (!out_line) return false;
  DATA_BLOB in_blob{};
  in_blob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
  in_blob.cbData = static_cast<DWORD>(plain.size());
  DATA_BLOB out_blob{};
  if (!CryptProtectData(&in_blob, L"DeskTidyTotpLocal", nullptr, nullptr,
                        nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    return false;
  }
  std::vector<BYTE> cipher(out_blob.pbData, out_blob.pbData + out_blob.cbData);
  LocalFree(out_blob.pbData);
  *out_line = std::string(kDpapiPrefix) + VaultBytesToB64(cipher);
  return true;
}

bool UnprotectLocalBytes(const std::string& b64, std::string* out_plain) {
  if (!out_plain) return false;
  std::vector<BYTE> cipher = VaultB64ToBytes(b64);
  if (cipher.empty()) return false;
  DATA_BLOB in_blob{};
  in_blob.pbData = cipher.data();
  in_blob.cbData = static_cast<DWORD>(cipher.size());
  DATA_BLOB out_blob{};
  if (!CryptUnprotectData(&in_blob, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    return false;
  }
  out_plain->assign(reinterpret_cast<const char*>(out_blob.pbData),
                    out_blob.cbData);
  SecureZeroMemory(out_blob.pbData, out_blob.cbData);
  LocalFree(out_blob.pbData);
  return true;
}

}  // namespace

// ── 生命周期 ──────────────────────────────────────────────────────────────

RECT TotpWidget::HostWorkArea() const {
  if (hwnd_) {
    RECT rc{};
    if (GetWindowRect(hwnd_, &rc)) {
      return WorkAreaAtPoint({(rc.left + rc.right) / 2,
                              (rc.top + rc.bottom) / 2});
    }
  }
  return has_saved_pos_ ? WorkAreaAtPoint({saved_x_, saved_y_})
                        : PrimaryWorkArea();
}

bool TotpWidget::Create(HINSTANCE instance) {
  EnsureGdiplus();

  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kTotpClass;
    RegisterClassExW(&wc);
    registered = true;
  }

  const RECT work = has_saved_pos_ ? WorkAreaAtPoint({saved_x_, saved_y_})
                                   : PrimaryWorkArea();
  dpi_ = (std::max)(96, DpiAtPoint({(work.left + work.right) / 2,
                                    (work.top + work.bottom) / 2}));

  const int w = S(kBaseW);
  const int h = ContentHeight();
  int x = has_saved_pos_ ? saved_x_ : (work.right - w - S(36));
  // 默认位于屏幕右侧偏中上，避开底部任务栏与灵动岛底边。
  int y = has_saved_pos_ ? saved_y_ : (work.bottom - h - S(96));
  x = (std::max)(static_cast<int>(work.left),
                 (std::min)(x, static_cast<int>(work.right) - w));
  y = (std::max)(static_cast<int>(work.top),
                 (std::min)(y, static_cast<int>(work.bottom) - h));

  // 不加 WS_EX_NOACTIVATE，改为 WM_MOUSEACTIVATE 按点击区域决定：
  // 点击搜索框时允许激活接收键盘/中文输入法，点条目或标题仍返回 MA_NOACTIVATE。
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_LAYERED, kTotpClass,
      L"DeskTidyTotp", WS_POPUP, x, y, w, h, nullptr, nullptr, instance, this);
  if (!hwnd_) return false;

  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  return true;
}

void TotpWidget::Destroy() {
  auto wipe_totp_vec = [](std::vector<VaultHttpTotp>& vec) {
    for (auto& item : vec) {
      if (!item.secret.empty()) {
        SecureZeroMemory(item.secret.data(), item.secret.size());
      }
    }
    vec.clear();
  };
  {
    std::lock_guard<std::mutex> lk(async_state_->mu);
    async_state_->alive = false;
    wipe_totp_vec(async_state_->items);
  }
  {
    std::lock_guard<std::mutex> lk(add_state_->mu);
    add_state_->alive = false;
    wipe_totp_vec(add_state_->fallback);
    if (!add_state_->key.empty()) {
      SecureZeroMemory(add_state_->key.data(), add_state_->key.size());
      add_state_->key.clear();
    }
  }
  for (auto& job : pending_adds_) {
    if (!job.key.empty()) {
      SecureZeroMemory(job.key.data(), job.key.size());
    }
    for (auto& e : job.entries) {
      if (!e.secret.empty()) {
        SecureZeroMemory(e.secret.data(), e.secret.size());
      }
    }
  }
  pending_adds_.clear();
  wipe_totp_vec(entries_);
  add_done_ = nullptr;
  importing_ = false;
  import_session_gen_ = 0;
  import_account_.clear();
  {
    std::lock_guard<std::mutex> lk(export_state_->mu);
    export_state_->alive = false;
    wipe_totp_vec(export_state_->items);
  }
  export_done_ = nullptr;
  export_pending_ = false;
  exporting_ = false;
  if (hwnd_) {
    KillTimer(hwnd_, kTimerTick);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseLayerBuffer();
  ReleaseFonts();
}

void TotpWidget::ReleaseFonts() {
  delete font_search_;
  delete font_title_;
  delete font_cnt_;
  delete font_grp_;
  delete font_name_;
  delete font_code_sm_;
  delete font_code_lg_;
  font_search_ = nullptr;
  font_title_ = nullptr;
  font_cnt_ = nullptr;
  font_grp_ = nullptr;
  font_name_ = nullptr;
  font_code_sm_ = nullptr;
  font_code_lg_ = nullptr;
  delete font_family_;
  font_family_ = nullptr;
  delete fmt_left_;
  delete fmt_center_;
  delete fmt_right_;
  delete fmt_right_nowrap_;
  delete fmt_meas_;
  fmt_left_ = nullptr;
  fmt_center_ = nullptr;
  fmt_right_ = nullptr;
  fmt_right_nowrap_ = nullptr;
  fmt_meas_ = nullptr;
  font_dpi_ = 0;
}

void TotpWidget::EnsureFonts() {
  const int dpi = dpi_ > 0 ? dpi_ : 96;
  if (font_search_ && font_dpi_ == dpi) {
    return;
  }
  ReleaseFonts();
  EnsureGdiplus();
  font_family_ = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
  if (!font_family_->IsAvailable()) {
    delete font_family_;
    font_family_ = nullptr;
  }
  const Gdiplus::FontFamily* face =
      font_family_ ? font_family_ : Gdiplus::FontFamily::GenericSansSerif();
  auto mk = [face, dpi](int base, Gdiplus::FontStyle style) {
    return new Gdiplus::Font(face,
                             static_cast<Gdiplus::REAL>(MulDiv(base, dpi, 96)),
                             style, Gdiplus::UnitPixel);
  };
  font_search_ = mk(13, Gdiplus::FontStyleRegular);
  font_title_ = mk(17, Gdiplus::FontStyleBold);
  font_cnt_ = mk(11, Gdiplus::FontStyleRegular);
  font_grp_ = mk(12, Gdiplus::FontStyleBold);
  font_name_ = mk(15, Gdiplus::FontStyleBold);
  font_code_sm_ = mk(20, Gdiplus::FontStyleBold);
  font_code_lg_ = mk(24, Gdiplus::FontStyleBold);

  fmt_left_ = new Gdiplus::StringFormat();
  fmt_left_->SetAlignment(Gdiplus::StringAlignmentNear);
  fmt_left_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  fmt_left_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  fmt_left_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

  fmt_center_ = new Gdiplus::StringFormat();
  fmt_center_->SetAlignment(Gdiplus::StringAlignmentCenter);
  fmt_center_->SetLineAlignment(Gdiplus::StringAlignmentCenter);

  fmt_right_ = new Gdiplus::StringFormat();
  fmt_right_->SetAlignment(Gdiplus::StringAlignmentFar);
  fmt_right_->SetLineAlignment(Gdiplus::StringAlignmentCenter);

  fmt_right_nowrap_ = new Gdiplus::StringFormat();
  fmt_right_nowrap_->SetAlignment(Gdiplus::StringAlignmentFar);
  fmt_right_nowrap_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  fmt_right_nowrap_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

  fmt_meas_ = new Gdiplus::StringFormat(
      Gdiplus::StringFormat::GenericTypographic());
  fmt_meas_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap |
                            Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
  font_dpi_ = dpi;
}

void TotpWidget::Show() { SetVisible(true); }
void TotpWidget::Hide() { SetVisible(false); }

bool TotpWidget::RecentlyShown(ULONGLONG within_ms) const {
  return want_visible_ && shown_tick_ != 0 &&
         GetTickCount64() - shown_tick_ <= within_ms;
}

void TotpWidget::ShowNear(const RECT& anchor) {
  if (!hwnd_) {
    Show();
    return;
  }
  const POINT anchor_center{(anchor.left + anchor.right) / 2,
                            (anchor.top + anchor.bottom) / 2};
  dpi_ = (std::max)(96, DpiAtPoint(anchor_center));
  const int w = S(kBaseW);
  const int h = ContentHeight();
  const RECT work = WorkAreaAtPoint(anchor_center);
  const int gap = S(14);
  const int margin = S(8);
  // Beside the anchor: right if it fits, else left, else overlap the
  // anchor's right edge (anchor wider than the free space either side).
  int x;
  if (anchor.right + gap + w <= work.right - margin) {
    x = anchor.right + gap;
  } else if (anchor.left - gap - w >= work.left + margin) {
    x = anchor.left - gap - w;
  } else {
    x = anchor.right - w;
  }
  x = (std::max)(static_cast<int>(work.left) + margin,
                 (std::min)(x, static_cast<int>(work.right) - margin - w));
  // 位置相对锚点偏上并远离任务栏底边，视野更居中舒适。
  const int bottom_pad = S(96);
  int y = (anchor.top + anchor.bottom) / 2 - h / 2 - S(40);
  const int max_y = (std::max)(static_cast<int>(work.top) + margin,
                               static_cast<int>(work.bottom) - bottom_pad - h);
  y = (std::max)(static_cast<int>(work.top) + margin, (std::min)(y, max_y));
  // Position while still hidden so the card never flashes at its old
  // (top-of-screen) spot before jumping next to the entry.
  SetOverlayScreenPos(hwnd_, x, y, w, h, SWP_NOZORDER);
  saved_x_ = x;
  saved_y_ = y;
  has_saved_pos_ = true;
  if (on_moved_) on_moved_(x, y);
  SetVisible(true);
}

void TotpWidget::SetVisible(bool on) {
  want_visible_ = on;
  if (!hwnd_) return;
  if (!want_visible_) {
    dragging_ = false;
    tracking_leave_ = false;
    hover_row_ = -1;
    keyboard_row_ = -1;
    hover_delete_row_ = -1;
    hover_copy_row_ = -1;
    hover_add_ = false;
    hover_export_ = false;
    search_focused_ = false;
    search_query_.clear();
    search_caret_ = 0;
    scroll_offset_ = 0;
    if (GetCapture() == hwnd_) {
      ReleaseCapture();
    }
    KillTimer(hwnd_, kTimerTick);
    KillTimer(hwnd_, kTimerCaret);
    ShowWindow(hwnd_, SW_HIDE);
    return;
  }
  if (!IsWindowVisible(hwnd_)) {
    shown_tick_ = GetTickCount64();
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();
  // Align the 1s tick to the wall-clock second boundary: the ring and
  // code repaint from time(nullptr), so a free-running timer started
  // mid-second showed the old code for up to ~1s after rollover.
  {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    SetTimer(hwnd_, kTimerTick, 1000 - st.wMilliseconds, nullptr);
  }
  Present();
}

void TotpWidget::AttachToDesktopLayer() {
  if (!hwnd_) return;
  // 验证器是按需弹出的临时交互浮窗，不归属桌面底层（WorkerW/Progman），
  // 否则会被普通应用窗口遮挡。严守架构规范绝不赋予 WS_EX_TOPMOST（绝不遮挡任务栏），
  // 仅在普通应用层提到最前（HWND_TOP），确保点击打开或交互时位于分区和普通应用之上。
  if (IsAttachedToDesktop(hwnd_)) {
    DetachOverlayFromDesktop(hwnd_);
  }
  const LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
  if ((ex & WS_EX_TOPMOST) != 0) {
    SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (want_visible_) {
    SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
}

void TotpWidget::RefreshLayer() {
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

void TotpWidget::SetPosition(int x, int y) {
  // (-1, -1) 表示未保存，恢复默认位置；其它值（含副屏负坐标）为有效保存位置。
  if (x == -1 && y == -1) {
    has_saved_pos_ = false;
  } else {
    has_saved_pos_ = true;
    saved_x_ = x;
    saved_y_ = y;
  }
  if (!hwnd_) return;

  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  const RECT work = has_saved_pos_ ? WorkAreaAtPoint({saved_x_, saved_y_})
                                   : PrimaryWorkArea();
  int nx = has_saved_pos_ ? saved_x_ : (work.right - w - S(36));
  int ny = has_saved_pos_ ? saved_y_ : (work.bottom - h - S(96));
  nx = (std::max)(static_cast<int>(work.left),
                  (std::min)(nx, static_cast<int>(work.right) - w));
  ny = (std::max)(static_cast<int>(work.top),
                  (std::min)(ny, static_cast<int>(work.bottom) - h));
  SetOverlayScreenPos(hwnd_, nx, ny, w, h, SWP_NOZORDER);
}

void TotpWidget::SetLightTheme(bool light) {
  if (light_theme_ == light) return;
  light_theme_ = light;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void TotpWidget::SetFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp =
      preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == preset_fp_) {
    return;
  }
  preset_fp_ = fp;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

// ── 数据 ──────────────────────────────────────────────────────────────────

void TotpWidget::Reload(const std::vector<BYTE>& master_key) {
  account_logged_in_ = VaultHttpLoggedIn();
  account_unlocked_ = account_logged_in_ && !master_key.empty();
  LogLine(L"[totp] Reload: key_len=%zu logged_in=%d hwnd=%d",
          master_key.size(), account_logged_in_ ? 1 : 0, hwnd_ ? 1 : 0);
  // 已登录且有主密钥：在后台线程拉取云端，避免网络阻塞主 UI 线程。
  if (!master_key.empty() && VaultHttpLoggedIn() && hwnd_) {
    uint64_t req_gen = 0;
    {
      std::lock_guard<std::mutex> lk(async_state_->mu);
      req_gen = ++async_state_->latest_gen;
    }
    loading_remote_ = true;
    cloud_locked_ = false;
    cloud_pull_failed_ = false;
    UpdateSizeForContent();
    Present();

    auto state = async_state_;
    HWND target = hwnd_;
    std::vector<BYTE> key_copy = master_key;
    const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
    std::thread([state, target, req_gen, expected,
                 key = std::move(key_copy)]() mutable {
      std::vector<VaultHttpTotp> remote;
      const bool ok = VaultHttpTotpList(&remote, key, nullptr, expected);
      if (!key.empty()) {
        SecureZeroMemory(key.data(), key.size());
      }
      bool should_post = false;
      {
        std::lock_guard<std::mutex> lk(state->mu);
        if (state->alive && req_gen == state->latest_gen) {
          state->completed_gen = req_gen;
          state->ok = ok;
          state->items = std::move(remote);
          should_post = true;
        }
      }
      if (should_post) {
        PostMessageW(target, kMsgRemoteLoaded, static_cast<WPARAM>(req_gen), 0);
      }
    }).detach();
    return;
  }

  // 已登录但未解锁时云端条目不可见，标记锁定态供空状态提示，
  // 避免用户以为更新后条目丢了（实际登录/解锁后即恢复）。
  cloud_locked_ = VaultHttpLoggedIn() && master_key.empty();
  // 未登录或未解锁：取消任何在途云端回填并直接读本地。
  {
    std::lock_guard<std::mutex> lk(async_state_->mu);
    ++async_state_->latest_gen;
  }
  loading_remote_ = false;
  LoadLocal();
  ClampScrollOffset();
  UpdateSizeForContent();
  Present();
}

namespace {

bool IsExactDuplicateTotp(const VaultHttpTotp& a, const VaultHttpTotp& b) {
  // 参数不同（digits/period/algorithm）生成的验证码不同，不是
  // 重复条目：去重误删会把云端那条真删掉，必须全比对。
  return a.secret == b.secret &&
         _wcsicmp(a.title.c_str(), b.title.c_str()) == 0 &&
         _wcsicmp(a.issuer.c_str(), b.issuer.c_str()) == 0 &&
         a.params.digits == b.params.digits &&
         a.params.period == b.params.period &&
         _wcsicmp(a.params.algorithm.c_str(), b.params.algorithm.c_str()) ==
             0;
}

}  // namespace

void TotpWidget::OnRemoteLoaded(uint64_t gen) {
  bool ok = false;
  std::vector<VaultHttpTotp> remote;
  {
    std::lock_guard<std::mutex> lk(async_state_->mu);
    if (gen != async_state_->latest_gen || gen != async_state_->completed_gen) {
      return;
    }
    ok = async_state_->ok;
    remote = std::move(async_state_->items);
  }
  loading_remote_ = false;
  if (ok) {
    cloud_pull_failed_ = false;
    ApplyRemote(std::move(remote), nullptr);
  } else {
    LogLine(L"%s", L"TOTP: 云端拉取失败，回退本地");
    cloud_pull_failed_ = true;  // 面板明示云端条目缺失
    LoadLocal();
  }
  ClampScrollOffset();
  UpdateSizeForContent();
  Present();
}

void TotpWidget::ApplyRemote(std::vector<VaultHttpTotp> remote,
                             std::vector<VaultHttpTotp>* merged_out) {
  {
    // 云端路径从未读过本地文件：先把磁盘上的本地条目并入 entries_，
    // 下面的合并与 SaveLocal 才不会丢掉离线保存的验证器。
    EnsureLocalLoaded();
    // 对云端返回的完全重复条目（密钥、标题、服务方完全一致）自动去重，
    // 并在后台异步清理云端多余的重复记录，避免因历史重复导入长期显示双份。
    std::vector<VaultHttpTotp> dedup_remote;
    std::vector<int> dup_cloud_ids;
    dedup_remote.reserve(remote.size());
    for (auto& r : remote) {
      auto it = std::find_if(dedup_remote.begin(), dedup_remote.end(),
                             [&](const VaultHttpTotp& kept) {
                               return IsExactDuplicateTotp(kept, r);
                             });
      if (it != dedup_remote.end()) {
        if (r.pinned && !it->pinned) it->pinned = true;
        if (r.id > 0) dup_cloud_ids.push_back(r.id);
      } else {
        dedup_remote.push_back(std::move(r));
      }
    }
    if (!dup_cloud_ids.empty()) {
      LogLine(L"[totp] 检测到 %zu 条完全重复的云端条目，后台自动清理",
              dup_cloud_ids.size());
      // id 来自当前账号的云端列表：捕获期望会话，线程执行前换号则
      // 中止，绝不拿新账号 token 删新账号里同 id 的条目。
      const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
      std::thread([ids = std::move(dup_cloud_ids), expected]() {
        for (int id : ids) {
          VaultRequestError req_err = VaultRequestError::None;
          if (!VaultHttpTotpDelete(id, expected, &req_err) &&
              (req_err == VaultRequestError::SessionMismatch ||
               req_err == VaultRequestError::NotLoggedIn)) {
            break;  // 会话已变化，剩余 id 不属于当前账号，停止清理
          }
        }
      }).detach();
    }
    // 云端结果不能直接整体替换 entries_。
    //
    // 批量导入时若某条上传失败会降级写本地（id == 0），这些条目不在云端
    // 列表里。整体替换会把它们从界面刷掉，看起来像「导入失败但没提示」。
    // 这里把本地条目接在云端结果之后保留下来。
    std::vector<VaultHttpTotp> local_only;
    for (auto& it : entries_) {
      if (it.id <= 0) local_only.push_back(std::move(it));
    }
    entries_ = std::move(dedup_remote);
    for (auto& it : local_only) {
      // 只认完全相同（标题+服务方+密钥）为重复：同名不同密钥是
      // 密钥轮换/同名双账号，丢弃会经 SaveLocal 把本地条目抹掉。
      const bool dup = std::any_of(
          entries_.begin(), entries_.end(), [&](const VaultHttpTotp& e) {
            return IsExactDuplicateTotp(e, it);
          });
      if (!dup) entries_.push_back(std::move(it));
    }
    // 本地条目需重新落盘，否则下次 LoadLocal 会丢失
    SaveLocal();
  }
  if (merged_out) *merged_out = entries_;
}

bool TotpWidget::FetchExportSnapshot(const std::vector<BYTE>& master_key,
                                     bool cloud, ExportSnapshotFn done) {
  if (export_pending_ || importing_ || !done) return false;
  if (!cloud) {
    // 本机模式：只读本地文件做快照，不动面板现有列表/状态
    // （已解锁用户选本机导出后，面板云端列表不应被冲掉）。
    bool complete = false;
    const auto disk = ReadLocalFile(&complete);
    ExportSnapshot snap;
    snap.cloud_ok = false;
    snap.local_complete = complete;
    for (const auto& e : disk) {
      VaultHttpTotp item;
      item.title = e.title;
      item.issuer = e.issuer;
      item.secret = e.secret;
      item.params = e.params;
      snap.entries.push_back(std::move(item));
    }
    done(std::move(snap));
    return true;
  }
  if (master_key.empty() || !hwnd_) return false;
  // 作废在途的面板 Reload 回填，避免它在导出拉取之后用较旧的
  // 云端列表覆盖 entries_（导出快照本身取合并结果，不受影响）。
  {
    std::lock_guard<std::mutex> lk(async_state_->mu);
    ++async_state_->latest_gen;
  }
  loading_remote_ = false;
  account_logged_in_ = true;
  account_unlocked_ = true;
  cloud_locked_ = false;
  export_pending_ = true;
  export_done_ = std::move(done);
  uint64_t req_gen = 0;
  {
    std::lock_guard<std::mutex> lk(export_state_->mu);
    req_gen = ++export_state_->latest_gen;
  }
  auto state = export_state_;
  HWND target = hwnd_;
  std::vector<BYTE> key_copy = master_key;
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  try {
  std::thread([state, target, req_gen, expected,
               key = std::move(key_copy)]() mutable {
    std::vector<VaultHttpTotp> remote;
    bool complete = false;
    const bool ok = VaultHttpTotpList(&remote, key, &complete, expected);
    if (!key.empty()) {
      SecureZeroMemory(key.data(), key.size());
    }
    bool should_post = false;
    {
      std::lock_guard<std::mutex> lk(state->mu);
      if (state->alive && req_gen == state->latest_gen) {
        state->completed_gen = req_gen;
        state->ok = ok;
        state->complete = complete;
        state->items = std::move(remote);
        should_post = true;
      }
    }
    if (should_post &&
        !PostMessageW(target, kMsgExportLoaded,
                      static_cast<WPARAM>(req_gen), 0)) {
      // 投递失败则回调永不到达：清掉完成态，避免状态机卡死在
      // pending（下次导出可重试，面板条目不受影响）。
      std::lock_guard<std::mutex> lk(state->mu);
      if (state->completed_gen == req_gen) {
        state->completed_gen = 0;
        state->items.clear();
      }
    }
  }).detach();
  } catch (...) {
    if (!key_copy.empty()) {
      SecureZeroMemory(key_copy.data(), key_copy.size());
    }
    export_pending_ = false;
    export_done_ = nullptr;
    return false;
  }
  return true;
}

void TotpWidget::OnExportLoaded(uint64_t gen) {
  if (!export_pending_) return;  // 迟到/重复消息不得冲掉现有列表
  bool ok = false;
  bool complete = false;
  std::vector<VaultHttpTotp> remote;
  {
    std::lock_guard<std::mutex> lk(export_state_->mu);
    if (gen != export_state_->latest_gen ||
        gen != export_state_->completed_gen) {
      return;
    }
    ok = export_state_->ok;
    complete = export_state_->complete;
    remote = std::move(export_state_->items);
  }
  ExportSnapshot snap;
  snap.cloud_ok = ok;
  snap.cloud_complete = complete;
  if (ok) {
    ApplyRemote(std::move(remote), &snap.entries);
    snap.local_complete = local_loaded_;
  } else {
    LogLine(L"%s", L"TOTP: 导出前云端拉取失败，仅本地条目可用");
    // 只读本地快照，保留面板现有列表（导出是只读操作）。
    bool local_complete = false;
    const auto disk = ReadLocalFile(&local_complete);
    snap.local_complete = local_complete;
    for (const auto& e : disk) {
      VaultHttpTotp item;
      item.title = e.title;
      item.issuer = e.issuer;
      item.secret = e.secret;
      item.params = e.params;
      snap.entries.push_back(std::move(item));
    }
  }
  ClampScrollOffset();
  UpdateSizeForContent();
  Present();
  ExportSnapshotFn done = std::move(export_done_);
  export_done_ = nullptr;
  export_pending_ = false;
  if (done) done(std::move(snap));
}

int TotpWidget::AddEntries(const std::vector<totp::OtpauthEntry>& entries,
                           const std::vector<BYTE>& master_key,
                           int* degraded_out) {
  if (entries.empty()) return 0;

  const bool cloud = !master_key.empty() && VaultHttpLoggedIn();
  // 批次开始时原子捕获期望会话；逐条请求内部复核，批次中途（兄弟
  // 进程）换号时剩余条目降级本地，不以新账号 token 写入（P1-2）。
  const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
  int ok = 0;
  int degraded = 0;   // 云端失败降级到本地的条数（用于提示用户）
  std::vector<VaultHttpTotp> local_fallback;

  // sort_order 用单调递增基准，而不是每次 entries_.size()。
  //
  // 用 size() 的问题：云端失败降级到本地时 entries_ 会变大，导致后续条目
  // 拿到跳号甚至重复的 sort_order（例：第 1 条失败占位 2，第 2 条云端的
  // 也会算出 2）。虽然服务端还有 id ASC 兜底不至于乱序，但数值重复会让
  // 后续「上移/下移」这类操作难以实现。
  const int base_order = static_cast<int>(entries_.size());

  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& entry = entries[i];
    if (entry.secret.empty()) continue;

    VaultHttpTotp item;
    item.title = entry.title;
    item.issuer = entry.issuer;
    item.secret = entry.secret;
    item.params = entry.params;
    item.sort_order = base_order + static_cast<int>(i);

    // 源头防重：已有完全相同条目时跳过，不重复上传云端或落盘。
    const bool already_exists = std::any_of(
        entries_.begin(), entries_.end(),
        [&](const VaultHttpTotp& e) { return IsExactDuplicateTotp(e, item); });
    if (already_exists) {
      continue;
    }

    if (cloud) {
      int new_id = 0;
      VaultRequestError req_err = VaultRequestError::None;
      if (VaultHttpTotpCreate(item, master_key, &new_id, expected,
                              &req_err)) {
        ++ok;
        continue;   // 云端成功后由循环末尾统一 Reload 拉回列表
      }
      LogLine(L"%s", L"TOTP: 云端保存失败，降级存本地");
      ++degraded;
    }

    // 未登录或云端失败：写本地，保证数据不丢
    entries_.push_back(item);
    ++ok;
    local_fallback.push_back(item);
  }

  if (degraded_out) *degraded_out = degraded;
  if (ok == 0) return 0;

  // 降级条目用 AppendLocal 落盘：读写合并，不覆盖磁盘上已有的本地验证器。
  // 绝不能在这里用 SaveLocal()——那是全量覆盖语义，删除场景专用。
  if (!local_fallback.empty()) {
    AppendLocal(local_fallback);
  }

  ClampScrollOffset();
  UpdateSizeForContent();
  Present();

  // 只在最后刷新一次。逐条 Reload 会让 N 条导入变成 N 次 GET。
  //
  // Reload 成功会用云端列表重建 entries_，降级到本地的条目不在其中，
  // 因此把降级条目暂存起来，Reload 之后补回内存并重新落盘——否则这些
  // 条目会从界面消失，用户以为导入失败。
  if (cloud) {
    Reload(master_key);
    // Reload 是异步的，界面稍后才会拿到云端列表。这里不在这里补回，
    // 而是依赖 OnRemoteLoaded 的合并逻辑（它已经会把 id == 0 的本地条目
    // 保留在 entries_ 里）。local_fallback 只用于写盘，到此已用完。
  }

  return ok;
}

void TotpWidget::AddEntriesAsync(
    const std::vector<totp::OtpauthEntry>& entries,
    const std::vector<BYTE>& master_key, AddDoneFn done) {
  const bool cloud = !master_key.empty() && VaultHttpLoggedIn() && hwnd_;
  if (!cloud) {
    // 纯本地：只有一次 DPAPI 加密写盘，毫秒级，同步完成即可。
    int degraded = 0;
    const int saved = AddEntries(entries, master_key, &degraded);
    if (done) done(saved, degraded);
    return;
  }
  PendingAdd job;
  job.entries = entries;
  job.key = master_key;
  job.done = std::move(done);
  // 代次与账号必须原子捕获：分开读时中间换号会拼出从未共存过的
  // (gen, account)，之后整批被误判或漏判。
  const VaultExpectedSession captured = VaultHttpCaptureExpectedSession();
  job.session_gen = captured.generation;
  job.account = captured.account;
  pending_adds_.push_back(std::move(job));
  if (!importing_) StartNextAdd();
}

void TotpWidget::StartNextAdd() {
  // OnAddDone 的回调可能弹 MessageBox 并泵消息，期间用户新发起的
  // 导入会先启动；这里再被调用时不能把 importing_ 误清掉。
  if (importing_) return;
  if (pending_adds_.empty()) {
    importing_ = false;
    return;
  }
  PendingAdd job = std::move(pending_adds_.front());
  pending_adds_.erase(pending_adds_.begin());
  importing_ = true;
  add_done_ = std::move(job.done);
  import_session_gen_ = job.session_gen;
  import_account_ = job.account;

  // 与同步 AddEntries 同口径组装条目（sort_order 单调基准、空 secret
  // 跳过不计数），组装在 UI 线程做，后台只跑网络上传。
  std::vector<VaultHttpTotp> items;
  const int base_order = static_cast<int>(entries_.size());
  for (size_t i = 0; i < job.entries.size(); ++i) {
    const auto& entry = job.entries[i];
    if (entry.secret.empty()) continue;
    VaultHttpTotp item;
    item.title = entry.title;
    item.issuer = entry.issuer;
    item.secret = entry.secret;
    item.params = entry.params;
    item.sort_order = base_order + static_cast<int>(i);
    const bool dup_existing = std::any_of(
        entries_.begin(), entries_.end(),
        [&](const VaultHttpTotp& e) { return IsExactDuplicateTotp(e, item); });
    const bool dup_batch = std::any_of(
        items.begin(), items.end(),
        [&](const VaultHttpTotp& e) { return IsExactDuplicateTotp(e, item); });
    if (dup_existing || dup_batch) continue;
    items.push_back(std::move(item));
  }

  // 排队期间已登出/换号（外部进程广播等绕过 UI 守卫的路径）：整批只
  // 降级落本地，绝不用新会话 + 旧主密钥写入别的账号。状态恢复与正常
  // 完成一致：清 importing_、回调 done、继续排空队列。
  if (!ImportSessionMatches(job.session_gen, job.account)) {
    LogLine(L"%s", L"TOTP: 导入排队期间会话已变化，条目降级存本地");
    if (!items.empty()) {
      AppendLocal(items);
      for (auto& item : items) {
        const bool dup = std::any_of(
            entries_.begin(), entries_.end(), [&](const VaultHttpTotp& e) {
              return e.id <= 0 && e.title == item.title &&
                     e.issuer == item.issuer && e.secret == item.secret;
            });
        if (!dup) entries_.push_back(item);
      }
    }
    const int saved = static_cast<int>(items.size());
    importing_ = false;
    import_session_gen_ = 0;
    import_account_.clear();
    if (!job.key.empty()) {
      SecureZeroMemory(job.key.data(), job.key.size());
    }
    ClampScrollOffset();
    UpdateSizeForContent();
    Present();
    AddDoneFn done = std::move(add_done_);
    add_done_ = nullptr;
    if (done) done(saved, saved);
    StartNextAdd();
    return;
  }

  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(add_state_->mu);
    gen = ++add_state_->latest_gen;
  }
  Present();  // 标题区显示「导入中…」

  auto state = add_state_;
  HWND target = hwnd_;
  try {
    std::thread([state, target, gen, items = std::move(items),
                 key = std::move(job.key), session_gen = job.session_gen,
                 account = job.account]() mutable {
      auto wipe_all = [&]() {
        if (!key.empty()) {
          SecureZeroMemory(key.data(), key.size());
          key.clear();
        }
        for (auto& it : items) {
          if (!it.secret.empty()) {
            SecureZeroMemory(it.secret.data(), it.secret.size());
          }
        }
      };
      int saved = 0;
      int degraded = 0;
      std::vector<VaultHttpTotp> fallback;
      try {
        for (auto& item : items) {
          // 逐条校验会话代次/账号：导入中途登出/换号后，剩余条目只降级
          // 落本地，不以新账号 token + 旧账号主密钥写入新账号。
          if (!ImportSessionMatches(session_gen, account)) {
            LogLine(L"%s", L"TOTP: 导入中途会话已变化，剩余条目降级存本地");
            ++degraded;
            ++saved;
            fallback.push_back(item);
            continue;
          }
          int new_id = 0;
          // 预检（ImportSessionMatches）只是快速降级；请求内部在取 token
          // 的同一快照上按入队时 gen/account 复核，预检与发请求之间换号
          // 也中止不发，条目走下面的降级落本地（P1-2）。
          VaultExpectedSession expected;
          expected.generation = session_gen;
          expected.account = account;
          expected.enabled = true;
          VaultRequestError req_err = VaultRequestError::None;
          if (VaultHttpTotpCreate(item, key, &new_id, expected, &req_err)) {
            ++saved;
            continue;
          }
          if (req_err == VaultRequestError::SessionMismatch ||
              req_err == VaultRequestError::NotLoggedIn) {
            LogLine(L"%s", L"TOTP: 导入中途会话已变化，条目降级存本地");
          } else {
            LogLine(L"%s", L"TOTP: 云端保存失败，降级存本地");
          }
          ++degraded;
          ++saved;
          fallback.push_back(item);
        }
        // 降级条目在后台直接合并落盘：即使用户随即退出程序、UI 回调
        // 不再执行，这些条目也已在磁盘上，不会丢。AppendLocal 持文件
        // 锁与 UI 线程的 SaveLocal/LoadLocal 串行。
        if (!fallback.empty()) {
          AppendLocal(fallback);
        }
      } catch (...) {
        LogLine(L"[totp] StartNextAdd worker exception");
      }
      bool should_post = false;
      {
        std::lock_guard<std::mutex> lk(state->mu);
        if (state->alive && gen == state->latest_gen) {
          state->completed_gen = gen;
          state->saved = saved;
          state->degraded = degraded;
          state->fallback = std::move(fallback);
          state->key = std::move(key);
          should_post = true;
        }
      }
      wipe_all();
      if (should_post &&
          !PostMessageW(target, kMsgAddDone, static_cast<WPARAM>(gen), 0)) {
        // 投递失败（窗口句柄失效/队列满）：立即擦除滞留的 key 与 fallback。
        std::lock_guard<std::mutex> lk(state->mu);
        if (!state->key.empty()) {
          SecureZeroMemory(state->key.data(), state->key.size());
          state->key.clear();
        }
        for (auto& f : state->fallback) {
          if (!f.secret.empty()) {
            SecureZeroMemory(f.secret.data(), f.secret.size());
          }
        }
        state->fallback.clear();
      }
    }).detach();
  } catch (...) {
    LogLine(L"[totp] StartNextAdd failed to spawn worker thread");
    if (!job.key.empty()) {
      SecureZeroMemory(job.key.data(), job.key.size());
    }
    importing_ = false;
    Present();
  }
}

void TotpWidget::OnAddDone(uint64_t gen) {
  int saved = 0;
  int degraded = 0;
  std::vector<VaultHttpTotp> fallback;
  std::vector<BYTE> key;
  bool mismatch = false;
  {
    std::lock_guard<std::mutex> lk(add_state_->mu);
    if (gen != add_state_->latest_gen || gen != add_state_->completed_gen) {
      mismatch = true;
    } else {
      saved = add_state_->saved;
      degraded = add_state_->degraded;
      fallback = std::move(add_state_->fallback);
      key = std::move(add_state_->key);
    }
  }
  if (mismatch) {
    // Stale/duplicate completion: still release importing_ and drain
    // the queue, or one mismatched callback wedges every later import
    // behind a permanently-set importing_. (Outside the lock:
    // StartNextAdd re-locks add_state_->mu.)
    importing_ = false;
    StartNextAdd();
    return;
  }
  importing_ = false;
  const bool session_same =
      ImportSessionMatches(import_session_gen_, import_account_);
  import_session_gen_ = 0;
  import_account_.clear();

  // 降级条目已落盘；并入内存让 Reload 回来之前也看得到。已在内存
  // 的同条目不重复追加（重复导入同一账号时避免双行）。
  for (auto& item : fallback) {
    const bool dup = std::any_of(
        entries_.begin(), entries_.end(), [&](const VaultHttpTotp& e) {
          return e.id <= 0 && e.title == item.title &&
                 e.issuer == item.issuer && e.secret == item.secret;
        });
    if (!dup) entries_.push_back(std::move(item));
  }
  ClampScrollOffset();
  UpdateSizeForContent();
  Present();

  // 与同步路径一致：最后统一 Reload 一次拉回云端列表（异步，
  // OnRemoteLoaded 合并保留 id==0 的降级条目）。会话已变化时跳过：
  // 不能拿旧账号主密钥去拉/解新账号的列表，面板状态由登出/换号
  // 路径统一刷新；本地降级条目已并入内存并落盘，不丢。
  if (session_same) {
    Reload(key);
  }
  if (!key.empty()) {
    SecureZeroMemory(key.data(), key.size());
  }

  AddDoneFn done = std::move(add_done_);
  add_done_ = nullptr;
  if (done) done(saved, degraded);
  StartNextAdd();
}

bool TotpWidget::RemoveAt(size_t index) {
  if (index >= entries_.size()) return false;
  // 与 ConfirmAndRemoveAt 同口径兜底：导入/导出在途不删，避免与后台
  // 导入的落盘/回填竞态（删除云端条目还会用当前会话 token）。
  if (Importing() || export_pending_ || exporting_) return false;

  const std::wstring title = entries_[index].title;
  const int id = entries_[index].id;
  if (id > 0 && VaultHttpLoggedIn()) {
    const VaultExpectedSession expected = VaultHttpCaptureExpectedSession();
    if (!VaultHttpTotpDelete(id, expected, nullptr)) {
      LogLine(L"%s", L"TOTP: 云端删除失败");
      ShowToast(Tr("totp_delete_failed_network"));
      return false;
    }
    entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(index));
    // 云端条目删除绝不覆写本地文件，避免误清离线保存的本地条目。
  } else {
    const std::wstring target_title = entries_[index].title;
    const std::wstring target_issuer = entries_[index].issuer;
    const std::string target_secret = entries_[index].secret;
    // 确保本地磁盘条目已对齐内存（防止云端登录态下删除本地降级条目时 local_loaded_==false 导致落盘被拦）。
    EnsureLocalLoaded();
    bool removed = false;
    if (index < entries_.size() && entries_[index].id <= 0 &&
        entries_[index].secret == target_secret &&
        entries_[index].title == target_title &&
        entries_[index].issuer == target_issuer) {
      entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(index));
      removed = true;
    } else {
      for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->id <= 0 && it->secret == target_secret &&
            it->title == target_title && it->issuer == target_issuer) {
          entries_.erase(it);
          removed = true;
          break;
        }
      }
    }
    if (!removed) {
      return false;
    }
    SaveLocal(true);  // 显式删除，允许删到空
  }
  hover_row_ = -1;
  hover_delete_row_ = -1;
  hover_copy_row_ = -1;
  copied_row_ = -1;
  ClampScrollOffset();
  UpdateSizeForContent();
  Present();
  ShowToast(TrFmt("totp_deleted",
                  title.empty() ? Tr("tray_authenticator") : title));
  return true;
}

void TotpWidget::ConfirmAndRemoveAt(size_t index) {
  if (index >= entries_.size()) return;
  if (export_pending_ || exporting_) {
    ShowToast(Tr("totp_exporting_delete_later"));
    return;
  }
  if (Importing()) {
    ShowToast(Tr("totp_importing_delete_later"));
    return;
  }
  // 模态弹窗期间后台刷新/导入/换号可能变化，提前快照稳定标识与当前账号。
  const int target_id = entries_[index].id;
  const std::string target_secret = entries_[index].secret;
  const std::wstring target_title = entries_[index].title;
  const std::wstring target_issuer = entries_[index].issuer;
  const std::wstring login_before =
      target_id > 0 ? VaultHttpSessionLogin() : std::wstring();
  const std::wstring name =
      target_title.empty() ? Tr("tray_authenticator") : target_title;
  const std::wstring msg = TrFmt("totp_delete_ask", name);
  if (!MistConfirm(hwnd_, Tr("totp_delete_title").c_str(), msg.c_str(),
                   MistMsgTone::Danger)) {
    return;
  }
  if (target_id > 0 &&
      VaultNormalizeAccount(VaultHttpSessionLogin()) !=
          VaultNormalizeAccount(login_before)) {
    ShowToast(Tr("totp_delete_account_changed"));
    return;
  }
  size_t resolved = entries_.size();
  for (size_t i = 0; i < entries_.size(); ++i) {
    const auto& e = entries_[i];
    if (target_id > 0 && e.id == target_id) {
      resolved = i;
      break;
    }
    if (target_id <= 0 && e.id <= 0 && e.secret == target_secret &&
        e.title == target_title && e.issuer == target_issuer) {
      resolved = i;
      break;
    }
  }
  if (resolved < entries_.size()) {
    RemoveAt(resolved);
  }
}

// ── 本地存储 ──────────────────────────────────────────────────────────────

void TotpWidget::LoadLocal() {
  // 与后台导入线程的降级落盘串行，避免读到写一半的文件。
  std::lock_guard<std::recursive_mutex> file_lk(LocalFileMutex());
  entries_.clear();
  const std::wstring path = LocalDataPath();
  if (path.empty()) {
    local_loaded_ = false;
    return;
  }

  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
    // 文件不存在 = 磁盘上没有本地条目，内存（空）与磁盘一致，可视为
    // 已加载；文件存在却打不开时不置标志，继续让 SaveLocal 的守卫
    // 挡住全量覆写，保护磁盘内容。
    local_loaded_ =
        GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    return;
  }

  std::string content;
  char buf[4096];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    content.append(buf, n);
  }
  fclose(f);

  while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
    content.pop_back();
  }
  if (content.empty()) {
    local_loaded_ = true;   // 文件读到了且为空，内存与磁盘一致
    return;
  }

  // 优先解析 DPAPI 加密整包；向下兼容旧版逐行明文 otpauth:// 格式。
  std::string plain;
  if (content.rfind(kDpapiPrefix, 0) == 0) {
    if (!UnprotectLocalBytes(content.substr(sizeof(kDpapiPrefix) - 1), &plain)) {
      LogLine(L"%s", L"TOTP: 本地加密文件解密失败");
      // 磁盘上有读不出的条目：明确保持未加载状态，SaveLocal 不得覆写。
      local_loaded_ = false;
      return;
    }
  } else {
    plain = std::move(content);
  }

  size_t pos = 0;
  int parse_failed = 0;
  while (pos < plain.size()) {
    size_t nl = plain.find('\n', pos);
    std::string line = (nl == std::string::npos) ? plain.substr(pos)
                                                 : plain.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? plain.size() : (nl + 1);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
      line.pop_back();
    }
    if (line.empty()) continue;

    totp::OtpauthEntry e;
    if (totp::ParseOtpauthUri(line, &e)) {
      VaultHttpTotp item;
      item.title = e.title;
      item.issuer = e.issuer;
      item.secret = e.secret;
      item.params = e.params;
      item.sort_order = static_cast<int>(entries_.size());
      entries_.push_back(std::move(item));
    } else {
      ++parse_failed;
    }
  }
  if (!plain.empty()) {
    SecureZeroMemory(plain.data(), plain.size());
  }
  // 任一非空行解析不出来（格式损坏/未来版本格式）都保持未加载：
  // 只挡「全军覆没」不够，部分解析成功时 SaveLocal 全量覆写同样会
  // 把读不出的那几条从磁盘抹掉。已解析的条目照常展示。
  local_loaded_ = parse_failed == 0;
  if (!local_loaded_) {
    LogLine(L"TOTP: 本地文件有 %d 行无法解析，拒绝覆写", parse_failed);
  }
}

// 云端路径（Reload → OnRemoteLoaded）不读本地文件，冷启动时 entries_
// 里可能一条本地条目都没有。在任何全量落盘之前先把磁盘条目并入内存，
// 否则 SaveLocal 的全量覆盖会把离线保存的验证器清空。
void TotpWidget::EnsureLocalLoaded() {
  if (local_loaded_) return;
  bool complete = false;
  const std::vector<totp::OtpauthEntry> disk = ReadLocalFile(&complete);
  if (disk.empty()) {
    // 读不到条目时要区分「本来就没有」与「文件在却读不全」：后者
    // （DPAPI 解密失败/格式损坏等）不置标志，让 SaveLocal 继续拒绝覆写。
    if (complete) local_loaded_ = true;
    return;
  }
  auto key_of = [](const totp::OtpauthEntry& e) {
    return e.title + L"\n" + e.issuer + L"\n" +
           std::wstring(e.secret.begin(), e.secret.end());
  };
  std::set<std::wstring> seen;
  for (const auto& item : entries_) {
    if (item.id > 0) continue;   // 只比对本地条目
    totp::OtpauthEntry e;
    e.title = item.title;
    e.issuer = item.issuer;
    e.secret = item.secret;
    e.params = item.params;
    seen.insert(key_of(e));
  }
  for (const auto& e : disk) {
    if (!seen.insert(key_of(e)).second) continue;
    VaultHttpTotp item;
    item.title = e.title;
    item.issuer = e.issuer;
    item.secret = e.secret;
    item.params = e.params;
    item.sort_order = static_cast<int>(entries_.size());
    entries_.push_back(std::move(item));
  }
  // 部分行读不出时已解析的照常并入展示，但不置标志：内存与磁盘
  // 并不对齐，SaveLocal 全量覆写会抹掉读不出的条目。
  local_loaded_ = complete;
}

// 把内存中的本地条目（id == 0）落盘。
//
// 全量覆盖语义：磁盘内容完全以 entries_ 为准。
// 删除、重命名、排序都必须走这个函数，否则删掉的条目会在下次合并时复活。
// 前提：entries_ 的本地部分必须已与磁盘对齐（local_loaded_）。未加载
// 完成时内存里的本地条目可能不全（如冷启动直接走云端路径），覆写会
// 把磁盘上离线保存的验证器清空——宁可这次不落盘，也不能丢数据。
void TotpWidget::SaveLocal(bool allow_empty) {
  std::lock_guard<std::recursive_mutex> file_lk(LocalFileMutex());
  if (!local_loaded_) {
    LogLine(L"%s", L"TOTP: 本地条目尚未加载完成，跳过 SaveLocal 全量覆写");
    return;
  }
  WriteLocalFile(CollectLocalFromMemory(), allow_empty);
}

// 仅用于「云端上传失败、降级写本地」的场景。
//
// 此时 entries_ 里可能只有云端条目，磁盘上却已有用户此前存的本地验证器，
// 直接覆盖会丢失。所以先读出磁盘内容，与要追加的条目合并去重后再写。
// 注意：这个函数不能用于删除，否则被删条目会从磁盘读回来。
void TotpWidget::AppendLocal(const std::vector<VaultHttpTotp>& extra) {
  // 读-合并-写全程持锁：后台导入线程与 UI 线程并发调用时不丢条目。
  std::lock_guard<std::recursive_mutex> file_lk(LocalFileMutex());
  // 入参是内存条目类型，先转成本地文件的条目类型（字段一一对应，
  // 与 CollectLocalFromMemory 的转换口径一致）。
  std::vector<totp::OtpauthEntry> extra_local;
  extra_local.reserve(extra.size());
  for (const auto& item : extra) {
    totp::OtpauthEntry e;
    e.title = item.title;
    e.issuer = item.issuer;
    e.secret = item.secret;
    e.params = item.params;
    extra_local.push_back(std::move(e));
  }
  bool complete = false;
  std::vector<totp::OtpauthEntry> merged = ReadLocalFile(&complete);
  if (!complete) {
    // 磁盘文件读不全（DPAPI 暂时失败/部分行格式损坏）时，合并结果
    // 缺了读不出的旧条目，写下去等于把它们抹掉。宁可这次降级不
    // 落盘（条目仍在内存/云端重试路径），也不能覆盖。
    LogLine(L"%s", L"TOTP: 本地文件未能完整读出，跳过 AppendLocal 覆盖");
    return;
  }
  auto key_of = [](const totp::OtpauthEntry& e) {
    return e.title + L"\n" + e.issuer + L"\n" +
           std::wstring(e.secret.begin(), e.secret.end());
  };
  std::set<std::wstring> seen;
  for (const auto& e : merged) seen.insert(key_of(e));
  for (const auto& e : extra_local) {
    if (seen.insert(key_of(e)).second) merged.push_back(e);
  }
  WriteLocalFile(merged);
}

// ── 本地文件的读写基元 ────────────────────────────────────────────────────

std::vector<totp::OtpauthEntry> TotpWidget::CollectLocalFromMemory() const {
  std::vector<totp::OtpauthEntry> out;
  std::set<std::wstring> seen;
  auto key_of = [](const totp::OtpauthEntry& e) {
    return e.title + L"\n" + e.issuer + L"\n" +
           std::wstring(e.secret.begin(), e.secret.end());
  };
  for (const auto& item : entries_) {
    if (item.id > 0) continue;   // 云端条目不写本地
    totp::OtpauthEntry e;
    e.title = item.title;
    e.issuer = item.issuer;
    e.secret = item.secret;
    e.params = item.params;
    if (seen.insert(key_of(e)).second) out.push_back(std::move(e));
  }
  return out;
}

std::vector<totp::OtpauthEntry> TotpWidget::ReadLocalFile(bool* complete) {
  if (complete) *complete = false;
  std::lock_guard<std::recursive_mutex> file_lk(LocalFileMutex());
  std::vector<totp::OtpauthEntry> out;
  const std::wstring path = LocalDataPath();
  if (path.empty()) return out;

  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
    // 文件不存在 = 磁盘上没有本地条目，算完整读出；存在却打不开
    // 则不完整，调用方不得覆写。
    if (complete &&
        GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      *complete = true;
    }
    return out;
  }

  std::string raw;
  char buf[4096];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) raw.append(buf, n);
  fclose(f);

  // 与 LoadLocal 一致：优先按 DPAPI 前缀解密，兼容旧版明文格式
  std::string plain;
  bool ok = false;
  if (raw.rfind(kDpapiPrefix, 0) == 0) {
    ok = UnprotectLocalBytes(raw.substr(sizeof(kDpapiPrefix) - 1), &plain);
  } else {
    plain = raw;
    ok = true;
  }
  if (!raw.empty()) SecureZeroMemory(raw.data(), raw.size());
  if (!ok) return out;

  size_t pos = 0;
  int parse_failed = 0;
  while (pos < plain.size()) {
    size_t nl = plain.find('\n', pos);
    if (nl == std::string::npos) nl = plain.size();
    std::string line = plain.substr(pos, nl - pos);
    pos = nl + 1;
    // 与 LoadLocal 同口径剥 CRLF，旧版明文文件可能是 \r\n 行尾。
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
      line.pop_back();
    }
    if (line.empty()) continue;
    totp::OtpauthEntry e;
    if (totp::ParseOtpauthUri(line, &e)) {
      out.push_back(std::move(e));
    } else {
      ++parse_failed;
    }
  }
  if (!plain.empty()) SecureZeroMemory(plain.data(), plain.size());
  if (complete) *complete = parse_failed == 0;
  return out;
}

void TotpWidget::WriteLocalFile(
    const std::vector<totp::OtpauthEntry>& items, bool allow_empty) {
  std::lock_guard<std::recursive_mutex> file_lk(LocalFileMutex());
  const std::wstring path = LocalDataPath();
  if (path.empty()) return;

  if (items.empty() && !allow_empty) {
    // 空覆盖拦截：合并/去重等非删除路径算出空表时，绝不把磁盘上
    // 已有的本地条目清掉（更新后条目消失的最后一道防线）。
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
        (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0)) {
      LogLine(L"%s", L"TOTP: 拦截空表覆盖非空本地文件");
      return;
    }
  }

  std::string plain;
  for (const auto& e : items) {
    plain += totp::BuildOtpauthUri(e);
    plain.push_back('\n');
  }

  std::string encoded;
  if (!plain.empty()) {
    if (!ProtectLocalBytes(plain, &encoded)) {
      LogLine(L"%s", L"TOTP: 本地 DPAPI 加密失败，拒绝明文落盘");
      SecureZeroMemory(plain.data(), plain.size());
      return;
    }
    SecureZeroMemory(plain.data(), plain.size());
  }

  // 原子写（临时文件+替换）并保留 .bak：写一半崩溃/断电不再把
  // 文件截成空，覆写前的上一版始终可从 totp_local.json.bak 恢复。
  std::string payload = encoded;
  if (!payload.empty()) payload.push_back('\n');
  if (!AtomicWriteUtf8File(path, payload, true, true)) {
    LogLine(L"%s", L"TOTP: 本地文件写入失败");
  }
  if (!encoded.empty()) SecureZeroMemory(encoded.data(), encoded.size());
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());
}

// ── 布局与绘制 ────────────────────────────────────────────────────────────

int TotpWidget::S(int px) const {
  return MulDiv(px, dpi_, 96);
}

int TotpWidget::HeaderHeight() const { return S(kHeaderH); }
int TotpWidget::SearchBarHeight() const { return S(kSearchH); }
int TotpWidget::ListTop() const {
  return HeaderHeight() + (entries_.empty() ? 0 : SearchBarHeight());
}
int TotpWidget::RowHeight() const { return S(kRowH); }
int TotpWidget::GroupHeight() const { return S(kGroupH); }
int TotpWidget::FooterHeight() const { return S(kFooterH); }

RECT TotpWidget::SearchBoxRect(int w) const {
  const int top = HeaderHeight() + S(4);
  const int h = SearchBarHeight() - S(10);
  return RECT{S(16), top, w - S(16), top + h};
}

RECT TotpWidget::SearchClearRect(int w) const {
  const RECT box = SearchBoxRect(w);
  const int btn = S(24);
  return RECT{box.right - btn - S(4), box.top, box.right - S(2), box.bottom};
}

void TotpWidget::ClearSearch() {
  if (search_query_.empty()) return;
  search_query_.clear();
  search_caret_ = 0;
  scroll_offset_ = 0;
  hover_row_ = -1;
  UpdateSizeForContent();
  Present();
}

size_t TotpWidget::HitTestSearchCaret(int client_x, int w) {
  if (search_query_.empty()) return 0;
  const RECT sb = SearchBoxRect(w);
  const float ic_d = static_cast<float>(S(11));
  const float ic_x = static_cast<float>(sb.left) + static_cast<float>(S(14));
  const float tx = ic_x + ic_d + static_cast<float>(S(10));
  const float rel_x = static_cast<float>(client_x) - tx;
  if (rel_x <= 0.f) return 0;

  HDC dc = layer_dc_;
  HDC tmp_dc = nullptr;
  if (!dc) {
    tmp_dc = GetDC(nullptr);
    dc = tmp_dc;
  }
  if (!dc) return search_query_.size();

  Gdiplus::Graphics g(dc);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
  EnsureFonts();

  size_t best_idx = 0;
  float best_dist = rel_x;
  for (size_t i = 1; i <= search_query_.size(); ++i) {
    Gdiplus::RectF bounds{};
    g.MeasureString(search_query_.c_str(), static_cast<INT>(i), font_search_,
                    Gdiplus::PointF(0.f, 0.f), fmt_meas_, &bounds);
    const float d = std::fabs(bounds.Width - rel_x);
    if (d < best_dist) {
      best_dist = d;
      best_idx = i;
    }
  }
  if (tmp_dc) ReleaseDC(nullptr, tmp_dc);
  return best_idx;
}

void TotpWidget::PositionImeWindow() const {
  if (!hwnd_) return;
  HIMC imc = ImmGetContext(hwnd_);
  if (!imc) return;
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const RECT box = SearchBoxRect(wr.right - wr.left);
  COMPOSITIONFORM cf{};
  cf.dwStyle = CFS_POINT;
  cf.ptCurrentPos.x = box.left + S(35);
  cf.ptCurrentPos.y = box.bottom + S(2);
  ImmSetCompositionWindow(imc, &cf);
  ImmReleaseContext(hwnd_, imc);
}

int TotpWidget::MaxBodyHeight() const {
  const RECT work = HostWorkArea();
  const int work_h = static_cast<int>(work.bottom - work.top);
  const int avail =
      work_h - ListTop() - FooterHeight() - S(64);
  const int capped = (std::max)(RowHeight(), avail);
  return (std::min)(S(kMaxBodyH), capped);
}

namespace {

std::wstring TrimGroupText(const std::wstring& s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) {
    ++a;
  }
  size_t b = s.size();
  while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) {
    --b;
  }
  return s.substr(a, b - a);
}

std::wstring LowerGroupKey(const std::wstring& s) {
  std::wstring out = s;
  for (wchar_t& c : out) {
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  return out;
}

std::wstring ResolveGroupName(const VaultHttpTotp& item) {
  std::wstring g = TrimGroupText(item.issuer);
  if (!g.empty()) return g;
  const size_t colon = item.title.find_first_of(L":：");
  if (colon != std::wstring::npos && colon > 0) {
    g = TrimGroupText(item.title.substr(0, colon));
    if (!g.empty()) return g;
  }
  return Tr("totp_group_other");
}

}  // namespace

void TotpWidget::BuildDisplayRows(std::vector<DisplayRow>* out,
                                  int* total_h) const {
  if (out) out->clear();
  if (total_h) *total_h = 0;
  if (entries_.empty()) return;

  struct GroupBucket {
    std::wstring key;
    std::wstring label;
    bool has_pinned = false;
    bool is_other = false;
    std::vector<size_t> indices;
  };
  std::vector<GroupBucket> groups;

  const std::wstring q = LowerGroupKey(TrimGroupText(search_query_));

  for (size_t i = 0; i < entries_.size(); ++i) {
    const std::wstring label = ResolveGroupName(entries_[i]);
    if (!q.empty()) {
      const std::wstring title_l = LowerGroupKey(entries_[i].title);
      const std::wstring issuer_l = LowerGroupKey(entries_[i].issuer);
      const std::wstring label_l = LowerGroupKey(label);
      if (title_l.find(q) == std::wstring::npos &&
          issuer_l.find(q) == std::wstring::npos &&
          label_l.find(q) == std::wstring::npos) {
        continue;
      }
    }
    const std::wstring key = LowerGroupKey(label);
    size_t found = groups.size();
    for (size_t g = 0; g < groups.size(); ++g) {
      if (groups[g].key == key) {
        found = g;
        break;
      }
    }
    if (found == groups.size()) {
      GroupBucket b;
      b.key = key;
      b.label = label;
      b.is_other = (label == Tr("totp_group_other"));
      groups.push_back(std::move(b));
    }
    if (entries_[i].pinned) groups[found].has_pinned = true;
    groups[found].indices.push_back(i);
  }

  // 有置顶项的应用组靠前，“其他”始终排在最后，其余保持原顺序。
  std::stable_sort(groups.begin(), groups.end(),
                   [](const GroupBucket& a, const GroupBucket& b) {
                     if (a.is_other != b.is_other) return !a.is_other;
                     if (a.has_pinned != b.has_pinned) return a.has_pinned;
                     return false;
                   });

  int y = 0;
  const int gh = GroupHeight();
  const int rh = RowHeight();
  for (size_t gi = 0; gi < groups.size(); ++gi) {
    const auto& grp = groups[gi];
    if (gi > 0) y += S(6);
    DisplayRow hdr;
    hdr.is_group = true;
    hdr.group_name = grp.label;
    hdr.group_count = static_cast<int>(grp.indices.size());
    hdr.y = y;
    hdr.h = gh;
    if (out) out->push_back(std::move(hdr));
    y += gh;

    for (size_t idx : grp.indices) {
      DisplayRow row;
      row.is_group = false;
      row.entry_index = idx;
      row.y = y;
      row.h = rh;
      if (out) out->push_back(std::move(row));
      y += rh;
    }
  }
  if (total_h) *total_h = y;
}

int TotpWidget::ContentHeight() const {
  if (entries_.empty()) {
    return HeaderHeight() + S(kEmptyBodyH) + FooterHeight();
  }
  int total_h = 0;
  BuildDisplayRows(nullptr, &total_h);
  if (total_h == 0) {  // 搜索无匹配：给居中空状态留足高度
    return ListTop() + S(kEmptyBodyH) + FooterHeight();
  }
  const int body_h = (std::min)(total_h, MaxBodyHeight());
  return ListTop() + (std::max)(RowHeight(), body_h) + FooterHeight();
}

void TotpWidget::ClampScrollOffset() {
  int total_h = 0;
  BuildDisplayRows(nullptr, &total_h);
  const int max_scroll = (std::max)(0, total_h - MaxBodyHeight());
  scroll_offset_ = (std::max)(0, (std::min)(scroll_offset_, max_scroll));
}

void TotpWidget::UpdateSizeForContent() {
  if (!hwnd_) return;
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = S(kBaseW);
  const int h = ContentHeight();
  const RECT work = HostWorkArea();
  int nx = (std::max)(static_cast<int>(work.left),
                      (std::min)(static_cast<int>(wr.left),
                                 static_cast<int>(work.right) - w));
  int ny = (std::max)(static_cast<int>(work.top),
                      (std::min)(static_cast<int>(wr.top),
                                 static_cast<int>(work.bottom) - h));
  if (wr.right - wr.left != w || wr.bottom - wr.top != h ||
      wr.left != nx || wr.top != ny) {
    SetOverlayScreenPos(hwnd_, nx, ny, w, h, SWP_NOZORDER);
  }
}

bool TotpWidget::EnsureLayerBuffer(int w, int h) {
  if (w <= 0 || h <= 0) return false;
  if (layer_dc_ && layer_dib_ && layer_bits_ && layer_w_ == w && layer_h_ == h) {
    return true;
  }
  ReleaseLayerBuffer();

  HDC screen = GetDC(nullptr);
  if (!screen) return false;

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
  ReleaseDC(nullptr, screen);

  if (!mem || !dib || !bits) {
    if (dib) DeleteObject(dib);
    if (mem) DeleteDC(mem);
    return false;
  }

  layer_old_ = SelectObject(mem, dib);
  layer_dc_ = mem;
  layer_dib_ = dib;
  layer_bits_ = bits;
  layer_w_ = w;
  layer_h_ = h;
  return true;
}

void TotpWidget::ReleaseLayerBuffer() {
  if (layer_dc_ && layer_old_) {
    SelectObject(layer_dc_, layer_old_);
    layer_old_ = nullptr;
  }
  if (layer_dib_) {
    DeleteObject(layer_dib_);
    layer_dib_ = nullptr;
  }
  if (layer_dc_) {
    DeleteDC(layer_dc_);
    layer_dc_ = nullptr;
  }
  layer_bits_ = nullptr;
  layer_w_ = 0;
  layer_h_ = 0;
}

void TotpWidget::Present() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) return;

  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));

  EnsureFonts();
  if (!EnsureLayerBuffer(w, h)) return;

  std::memset(layer_bits_, 0, static_cast<size_t>(w) * h * 4u);

  Gdiplus::Graphics g(layer_dc_);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

  // 卡片底板：成套主题派生（bubble_alpha 面；无预设回退明暗二分）。
  const float fw = static_cast<float>(w) - 1.5f;
  const float fh = static_cast<float>(h) - 1.5f;
  theme_surface::Palette pal;
  const bool themed = preset_ != nullptr;
  if (themed) {
    pal = theme_surface::Derive(*preset_);
  }
  const bool light = themed ? pal.light : light_theme_;
  const float rad =
      static_cast<float>(S(themed ? pal.radius : 16));
  auto cr = [](COLORREF c, int a) {
    return Gdiplus::Color(
        static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
        GetRValue(c), GetGValue(c), GetBValue(c));
  };
  auto argb = [](DWORD v) {
    return Gdiplus::Color(static_cast<BYTE>(v >> 24),
                          static_cast<BYTE>(v >> 16),
                          static_cast<BYTE>(v >> 8), static_cast<BYTE>(v));
  };

  Gdiplus::GraphicsPath card;
  AddRoundRectPath(&card, 0.5f, 0.5f, fw, fh, rad);

  const Gdiplus::Color border =
      themed ? argb(pal.plate_edge)
             : (light ? Gdiplus::Color(255, 220, 227, 233)
                      : Gdiplus::Color(255, 38, 45, 55));
  if (themed) {
    Gdiplus::LinearGradientBrush fill(
        Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, fh),
        cr(pal.bg_top, pal.AlphaTop(pal.bubble_alpha)),
        cr(pal.bg_bottom, pal.AlphaBottom(pal.bubble_alpha)));
    Gdiplus::Color stops[3] = {
        cr(pal.bg_top, pal.AlphaTop(pal.bubble_alpha)),
        cr(pal.bg_mid, pal.AlphaMid(pal.bubble_alpha)),
        cr(pal.bg_bottom, pal.AlphaBottom(pal.bubble_alpha))};
    Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
    fill.SetInterpolationColors(stops, pos, 3);
    g.FillPath(&fill, &card);
    Gdiplus::Pen edge_pen(argb(pal.edge), 1.f);
    g.DrawPath(&edge_pen, &card);
  } else {
    Gdiplus::SolidBrush bg_brush(light
                                     ? Gdiplus::Color(255, 255, 255, 255)
                                     : Gdiplus::Color(255, 26, 31, 38));
    g.FillPath(&bg_brush, &card);
    Gdiplus::Pen border_pen(border, 1.f);
    g.DrawPath(&border_pen, &card);
  }

  // 标题 / 数字 = ink，次级 = muted，强调 = accent（六主题派生）。
  const Gdiplus::Color text_main =
      themed ? cr(pal.ink, 255)
             : (light ? Gdiplus::Color(255, 34, 48, 62)
                      : Gdiplus::Color(255, 238, 242, 247));
  const Gdiplus::Color text_dim =
      themed ? cr(pal.muted, 255)
             : (light ? Gdiplus::Color(255, 92, 113, 133)
                      : Gdiplus::Color(255, 154, 167, 181));
  const Gdiplus::Color accent =
      themed ? cr(pal.accent, 255) : Gdiplus::Color(255, 79, 126, 196);
  const Gdiplus::Color on_accent =
      themed ? cr(pal.on_accent, 255) : Gdiplus::Color(255, 255, 255, 255);
  const Gdiplus::Color danger(255, 217, 48, 37);
  auto plate = [&](int min_alpha) {
    return themed ? argb(pal.PlateArgb(min_alpha))
                  : (light ? Gdiplus::Color(255, 237, 241, 244)
                           : Gdiplus::Color(255, 36, 43, 54));
  };

  const Gdiplus::Font& font_title = *font_title_;
  const Gdiplus::Font& font_cnt = *font_cnt_;
  const Gdiplus::Font& font_search = *font_search_;
  const Gdiplus::StringFormat& sf_left = *fmt_left_;
  const Gdiplus::StringFormat& sf_center = *fmt_center_;
  const Gdiplus::StringFormat& sf_meas = *fmt_meas_;

  auto submit = [&]() {
    PremultiplyLayer(layer_bits_, w, h);
    HDC screen = GetDC(nullptr);
    POINT origin{wr.left, wr.top};
    SIZE sz{w, h};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateOverlayLayered(hwnd_, screen, &origin, &sz, layer_dc_, &src, 0,
                         &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
  };
  auto draw_footer = [&](const wchar_t* hint) {
    Gdiplus::SolidBrush dim_brush(text_dim);
    g.DrawString(hint, -1, &font_cnt,
                 Gdiplus::RectF(static_cast<float>(S(16)),
                                static_cast<float>(h - FooterHeight()),
                                static_cast<float>(w - S(32)),
                                static_cast<float>(FooterHeight() - S(6))),
                 &sf_center, &dim_brush);
  };

  // 预先构建分组行，供状态副行与列表绘制复用。
  std::vector<DisplayRow> display_rows;
  int total_content_h = 0;
  BuildDisplayRows(&display_rows, &total_content_h);
  int matched_count = 0;
  for (const auto& dr : display_rows) {
    if (!dr.is_group) ++matched_count;
  }

  // ── 头部：钥匙徽标 + 标题/状态副行 + 导出/新增胶囊 ──
  {
    const float badge = static_cast<float>(S(36));
    const float bx = static_cast<float>(S(16));
    const float by = (static_cast<float>(HeaderHeight()) - badge) / 2.f;
    Gdiplus::GraphicsPath badge_path;
    AddRoundRectPath(&badge_path, bx, by, badge, badge,
                     static_cast<float>(S(10)));
    Gdiplus::SolidBrush badge_brush(accent);
    g.FillPath(&badge_brush, &badge_path);
    Gdiplus::SolidBrush badge_text(on_accent);
    g.DrawString(L"钥", -1, &font_title,
                 Gdiplus::RectF(bx, by, badge, badge), &sf_center,
                 &badge_text);

    const float tx = bx + badge + static_cast<float>(S(10));
    Gdiplus::SolidBrush title_brush(text_main);
    g.DrawString(Tr("tray_authenticator").c_str(), -1, &font_title,
                 Gdiplus::RectF(
                     tx, static_cast<float>(S(9)),
                     static_cast<float>(ExportButtonRect(w).left) - tx -
                         static_cast<float>(S(10)),
                     static_cast<float>(S(26))),
                 &sf_left, &title_brush);

    // 状态词带账号名（过程态优先）；未登录不显示账号状态，
    // 头部只剩条目数。login 现读会话：Reload 已刷新
    // logged_in/unlocked 标记，名字无需另存成员；竞态下读到
    // 空名按未登录口径，只显示条目数。
    std::wstring status;
    if (importing_) {
      status = Tr("totp_status_importing");
    } else if (export_pending_) {
      status = Tr("totp_status_exporting");
    } else if (loading_remote_) {
      status = Tr("totp_status_syncing");
    } else if (cloud_pull_failed_) {
      status = Tr("totp_status_cloud_failed");
    } else {
      const std::wstring login =
          account_logged_in_ ? VaultHttpSessionLogin() : std::wstring();
      if (!login.empty()) {
        status = TrFmt((cloud_locked_ || !account_unlocked_)
                           ? "account_status_locked"
                           : "account_status_unlocked",
                       login);
      }
    }
    const std::wstring count_text =
        (!TrimGroupText(search_query_).empty() && !entries_.empty())
            ? TrFmt("totp_status_matching",
                    std::to_wstring(matched_count),
                    std::to_wstring(entries_.size()))
            : TrFmt("totp_status_items",
                    std::to_wstring(entries_.size()));
    status = status.empty() ? count_text : status + L" · " + count_text;
    // 导出二维码：描边胶囊；+ 新增：accent 胶囊。状态行宽度延到
    // 导出按钮左侧（原 S(150) 装不下账号名+三态），长名由
    // fmt_left_ 的省略号截断兜底。
    const RECT exp_rc = ExportButtonRect(w);
    Gdiplus::SolidBrush dim_brush(text_dim);
    g.DrawString(status.c_str(), -1, &font_cnt,
                 Gdiplus::RectF(
                     tx, static_cast<float>(S(36)),
                     static_cast<float>(exp_rc.left) - tx -
                         static_cast<float>(S(10)),
                     static_cast<float>(S(18))),
                 &sf_left, &dim_brush);
    {
      Gdiplus::GraphicsPath p;
      AddRoundRectPath(&p, static_cast<float>(exp_rc.left),
                       static_cast<float>(exp_rc.top),
                       static_cast<float>(exp_rc.right - exp_rc.left),
                       static_cast<float>(exp_rc.bottom - exp_rc.top),
                       static_cast<float>(S(16)));
      Gdiplus::SolidBrush fill(plate(hover_export_ ? 96 : 56));
      g.FillPath(&fill, &p);
      Gdiplus::Pen pen(hover_export_ ? accent : border, 1.f);
      g.DrawPath(&pen, &p);
      Gdiplus::SolidBrush text_brush(text_main);
      g.DrawString(Tr("totp_export_qr").c_str(), -1, font_grp_,
                   Gdiplus::RectF(static_cast<float>(exp_rc.left),
                                  static_cast<float>(exp_rc.top),
                                  static_cast<float>(exp_rc.right - exp_rc.left),
                                  static_cast<float>(exp_rc.bottom - exp_rc.top)),
                   &sf_center, &text_brush);
    }
    const RECT add_rc = AddButtonRect(w);
    {
      Gdiplus::GraphicsPath p;
      AddRoundRectPath(&p, static_cast<float>(add_rc.left),
                       static_cast<float>(add_rc.top),
                       static_cast<float>(add_rc.right - add_rc.left),
                       static_cast<float>(add_rc.bottom - add_rc.top),
                       static_cast<float>(S(16)));
      Gdiplus::SolidBrush fill(
          Gdiplus::Color(hover_add_ ? 255 : 235, accent.GetR(), accent.GetG(),
                         accent.GetB()));
      g.FillPath(&fill, &p);
      Gdiplus::SolidBrush text_brush(on_accent);
      g.DrawString(Tr("totp_add").c_str(), -1, font_grp_,
                   Gdiplus::RectF(static_cast<float>(add_rc.left),
                                  static_cast<float>(add_rc.top),
                                  static_cast<float>(add_rc.right - add_rc.left),
                                  static_cast<float>(add_rc.bottom - add_rc.top)),
                   &sf_center, &text_brush);
    }
  }

  // 居中空状态：图标圆 + 主文案 + 次文案。
  auto draw_empty_state = [&](const wchar_t* glyph, const wchar_t* main_text,
                              const wchar_t* sub_text, int top, int height) {
    const float icon = static_cast<float>(S(56));
    const float ix = (static_cast<float>(w) - icon) / 2.f;
    const float iy = static_cast<float>(top) +
                     (std::max)(0.f, (static_cast<float>(height) -
                                      static_cast<float>(S(128))) /
                                         2.f);
    Gdiplus::SolidBrush icon_bg(plate(64));
    g.FillEllipse(&icon_bg, ix, iy, icon, icon);
    Gdiplus::SolidBrush icon_text(accent);
    g.DrawString(glyph, -1, &font_title, Gdiplus::RectF(ix, iy, icon, icon),
                 &sf_center, &icon_text);
    Gdiplus::SolidBrush main_brush(text_main);
    g.DrawString(main_text, -1, font_name_,
                 Gdiplus::RectF(static_cast<float>(S(24)), iy + icon + S(12),
                                static_cast<float>(w - S(48)),
                                static_cast<float>(S(24))),
                 &sf_center, &main_brush);
    Gdiplus::SolidBrush sub_brush(text_dim);
    g.DrawString(sub_text, -1, &font_cnt,
                 Gdiplus::RectF(static_cast<float>(S(24)),
                                iy + icon + S(40),
                                static_cast<float>(w - S(48)),
                                static_cast<float>(S(20))),
                 &sf_center, &sub_brush);
  };

  if (entries_.empty()) {
    const int body_top = HeaderHeight();
    const int body_h = h - body_top - FooterHeight();
    if (importing_) {
      draw_empty_state(L"…", Tr("totp_empty_importing").c_str(),
                       Tr("totp_empty_importing_hint").c_str(), body_top,
                       body_h);
    } else if (loading_remote_) {
      draw_empty_state(L"…", Tr("totp_empty_syncing").c_str(),
                       Tr("totp_empty_syncing_hint").c_str(), body_top,
                       body_h);
    } else if (cloud_locked_) {
      draw_empty_state(L"锁", Tr("totp_empty_locked").c_str(),
                       Tr("totp_empty_locked_hint").c_str(), body_top,
                       body_h);
    } else if (cloud_pull_failed_) {
      draw_empty_state(L"!", Tr("totp_cloud_failed_title").c_str(),
                       Tr("totp_cloud_failed_hint").c_str(),
                       body_top, body_h);
    } else {
      draw_empty_state(L"钥", Tr("totp_empty_none").c_str(),
                       Tr("totp_empty_none_hint").c_str(), body_top, body_h);
    }
    draw_footer(cloud_locked_ ? Tr("totp_footer_locked").c_str()
                : cloud_pull_failed_
                    ? Tr("totp_cloud_failed_footer").c_str()
                    : Tr("totp_footer_add_copy").c_str());
    submit();
    return;
  }

  // ── 搜索胶囊 ──
  {
    const RECT sb = SearchBoxRect(w);
    const float sx = static_cast<float>(sb.left);
    const float sy = static_cast<float>(sb.top);
    const float sw = static_cast<float>(sb.right - sb.left);
    const float sh = static_cast<float>(sb.bottom - sb.top);
    Gdiplus::GraphicsPath sbox;
    AddRoundRectPath(&sbox, sx, sy, sw, sh, sh * 0.5f);
    Gdiplus::SolidBrush sbg(plate(search_focused_ ? 88 : 56));
    g.FillPath(&sbg, &sbox);
    Gdiplus::Pen sborder(search_focused_ ? accent : border,
                         search_focused_ ? 1.4f : 1.f);
    g.DrawPath(&sborder, &sbox);

    const float ic_d = static_cast<float>(S(11));
    const float ic_x = sx + static_cast<float>(S(14));
    const float ic_y = sy + (sh - ic_d) / 2.f - static_cast<float>(S(1));
    Gdiplus::Pen ic_pen(search_focused_ ? accent : text_dim, 1.4f);
    g.DrawEllipse(&ic_pen, ic_x, ic_y, ic_d, ic_d);
    g.DrawLine(&ic_pen, ic_x + ic_d * 0.8f, ic_y + ic_d * 0.8f,
               ic_x + ic_d + static_cast<float>(S(3)),
               ic_y + ic_d + static_cast<float>(S(3)));

    const float tx = ic_x + ic_d + static_cast<float>(S(10));
    const float right_pad =
        search_query_.empty() ? static_cast<float>(S(14))
                              : static_cast<float>(S(30));
    const float tw =
        (std::max)(static_cast<float>(S(40)), sx + sw - tx - right_pad);
    const Gdiplus::RectF trect(tx, sy, tw, sh);
    if (search_query_.empty()) {
      Gdiplus::SolidBrush ph_brush(
          Gdiplus::Color(170, text_dim.GetR(), text_dim.GetG(),
                         text_dim.GetB()));
      g.DrawString(Tr("totp_search_placeholder").c_str(), -1, &font_search,
                     trect, &sf_left,
                   &ph_brush);
    } else {
      Gdiplus::SolidBrush q_brush(text_main);
      g.DrawString(search_query_.c_str(), -1, &font_search, trect, &sf_left,
                   &q_brush);
    }

    if (search_focused_ && caret_visible_) {
      const size_t caret = (std::min)(search_caret_, search_query_.size());
      float cx = tx;
      if (caret > 0) {
        Gdiplus::RectF bounds{};
        g.MeasureString(search_query_.c_str(), static_cast<INT>(caret),
                        &font_search, Gdiplus::PointF(0.f, 0.f), &sf_meas,
                        &bounds);
        cx = (std::min)(tx + tw - 1.f, tx + bounds.Width + 1.f);
      }
      Gdiplus::Pen caret_pen(text_main, 1.5f);
      g.DrawLine(&caret_pen, cx, sy + static_cast<float>(S(8)), cx,
                 sy + sh - static_cast<float>(S(8)));
    }

    if (!search_query_.empty()) {
      const RECT cr_btn = SearchClearRect(w);
      const float bx = static_cast<float>(cr_btn.left + cr_btn.right) * 0.5f;
      const float by = static_cast<float>(cr_btn.top + cr_btn.bottom) * 0.5f;
      const float hr = static_cast<float>(S(4));
      Gdiplus::Pen x_pen(text_dim, 1.5f);
      g.DrawLine(&x_pen, bx - hr, by - hr, bx + hr, by + hr);
      g.DrawLine(&x_pen, bx + hr, by - hr, bx - hr, by + hr);
    }
  }

  // ── 分组 + 条目（裁剪在主体视口内，滚轮滚动）──
  const int64_t now = static_cast<int64_t>(time(nullptr));
  const int list_top = ListTop();
  const int footer_h = FooterHeight();
  const int body_h = (std::max)(RowHeight(), h - list_top - footer_h);
  const int row_h = RowHeight();
  ClampScrollOffset();

  if (display_rows.empty()) {
    draw_empty_state(L"搜", Tr("totp_no_match").c_str(),
                     Tr("totp_no_match_hint").c_str(), list_top, body_h);
    draw_footer(Tr("totp_footer_click_copy").c_str());
    submit();
    return;
  }

  const bool has_scroll = total_content_h > body_h;
  const int scroll_pad_r = has_scroll ? S(8) : 0;

  const Gdiplus::GraphicsState body_state = g.Save();
  g.SetClip(Gdiplus::RectF(0.f, static_cast<float>(list_top),
                           static_cast<float>(w), static_cast<float>(body_h)));

  const bool copied_fresh =
      copied_row_ >= 0 && GetTickCount64() - copied_tick_ <= 1600;

  for (size_t di = 0; di < display_rows.size(); ++di) {
    const auto& dr = display_rows[di];
    const float top = static_cast<float>(list_top + dr.y - scroll_offset_);
    if (top + static_cast<float>(dr.h) < static_cast<float>(list_top) ||
        top > static_cast<float>(list_top + body_h)) {
      continue;
    }

    if (dr.is_group) {
      // 分组标题：小号 muted 纯文字 + 右侧计数，无底条/色条。
      Gdiplus::SolidBrush grp_brush(text_dim);
      g.DrawString(dr.group_name.c_str(), -1, font_grp_,
                   Gdiplus::RectF(static_cast<float>(S(18)), top,
                                  static_cast<float>(w - S(110) - scroll_pad_r),
                                  static_cast<float>(dr.h)),
                   &sf_left, &grp_brush);
      const std::wstring cnt_str =
          TrFmt("totp_group_items", std::to_wstring(dr.group_count));
      g.DrawString(cnt_str.c_str(), -1, &font_cnt,
                   Gdiplus::RectF(static_cast<float>(w - S(70) - scroll_pad_r),
                                  top, static_cast<float>(S(52)),
                                  static_cast<float>(dr.h)),
                   fmt_right_, &grp_brush);
      continue;
    }

    const size_t i = dr.entry_index;
    const auto& item = entries_[i];
    const bool row_hovered = (static_cast<int>(i) == hover_row_);

    if (row_hovered) {
      Gdiplus::GraphicsPath hover;
      AddRoundRectPath(&hover, static_cast<float>(S(8)), top + S(2),
                       static_cast<float>(w - S(16) - scroll_pad_r),
                       static_cast<float>(row_h - S(4)),
                       static_cast<float>(S(themed ? pal.plate_radius : 12)));
      Gdiplus::SolidBrush hb(plate(70));
      g.FillPath(&hb, &hover);
    }
    if (static_cast<int>(i) == keyboard_row_) {
      // Keyboard selection ring: accent outline, distinct from hover
      // wash so mouse and keyboard positions never read as one state.
      Gdiplus::GraphicsPath ring;
      AddRoundRectPath(&ring, static_cast<float>(S(8)) + 1.f, top + S(2) + 1.f,
                       static_cast<float>(w - S(16) - scroll_pad_r) - 2.f,
                       static_cast<float>(row_h - S(4)) - 2.f,
                       static_cast<float>(S(themed ? pal.plate_radius : 12)));
      Gdiplus::Pen ring_pen(accent, 2.f);
      g.DrawPath(&ring_pen, &ring);
    }

    // 头像：哈希色低 alpha 底 + 同色首字（浅色主题下压暗保对比）。
    const float av_size = static_cast<float>(S(40));
    const float av_x = static_cast<float>(S(18));
    const float av_y = top + (static_cast<float>(row_h) - av_size) / 2.f;
    const Gdiplus::Color av_color = AvatarColor(item.title);
    Gdiplus::SolidBrush av_brush(Gdiplus::Color(
        46, av_color.GetR(), av_color.GetG(), av_color.GetB()));
    g.FillEllipse(&av_brush, av_x, av_y, av_size, av_size);
    auto dim_channel = [light](BYTE v) {
      return static_cast<BYTE>(light ? v * 3 / 4 : v);
    };
    Gdiplus::SolidBrush av_text(Gdiplus::Color(
        255, dim_channel(av_color.GetR()), dim_channel(av_color.GetG()),
        dim_channel(av_color.GetB())));
    const std::wstring initial =
        item.title.empty() ? L"?" : item.title.substr(0, 1);
    g.DrawString(initial.c_str(), -1, font_name_,
                 Gdiplus::RectF(av_x, av_y, av_size, av_size), &sf_center,
                 &av_text);

    // 右侧固定布局：图标预留位 / 验证码 / 倒计时环，悬停不移位。
    const float ring_size = static_cast<float>(S(34));
    const float ring_x =
        static_cast<float>(w - S(18) - scroll_pad_r) - ring_size;
    const float code_w = static_cast<float>(S(132));
    const float code_x = ring_x - static_cast<float>(S(12)) - code_w;
    const float icons_x = code_x - static_cast<float>(S(8)) - S(48);

    const float text_x = av_x + av_size + static_cast<float>(S(12));
    const float text_w =
        (std::max)(static_cast<float>(S(50)), icons_x - text_x - S(8));
    Gdiplus::SolidBrush name_brush(text_main);
    const float name_y = item.issuer.empty()
                             ? top + static_cast<float>(S(20))
                             : top + static_cast<float>(S(10));
    g.DrawString(item.title.c_str(), -1, font_name_,
                 Gdiplus::RectF(text_x, name_y, text_w,
                                static_cast<float>(S(24))),
                 &sf_left, &name_brush);
    if (!item.issuer.empty()) {
      Gdiplus::SolidBrush iss_brush(text_dim);
      g.DrawString(item.issuer.c_str(), -1, &font_cnt,
                   Gdiplus::RectF(text_x, top + static_cast<float>(S(36)),
                                  text_w, static_cast<float>(S(18))),
                   &sf_left, &iss_brush);
    }

    // 验证码：视觉主角，6 位 24px / 8 位 20px。
    const std::string code = totp::Generate(item.secret, item.params, now);
    const int remain = totp::SecondsRemaining(item.params, now);
    const bool expiring = remain <= 5;
    const Gdiplus::Font& font_code =
        (code.size() >= 8) ? *font_code_sm_ : *font_code_lg_;
    Gdiplus::SolidBrush code_brush(expiring ? danger : text_main);
    const std::wstring code_text =
        code.empty() ? Tr("totp_secret_error") : totp::FormatCode(code);
    g.DrawString(code_text.c_str(), -1, &font_code,
                 Gdiplus::RectF(code_x, top, code_w,
                                static_cast<float>(row_h)),
                 fmt_right_nowrap_, &code_brush);

    // 倒计时环：加大，环内剩余秒数，≤5s 红。
    const float ring_y = top + (static_cast<float>(row_h) - ring_size) / 2.f;
    const float period_f =
        static_cast<float>(item.params.period > 0 ? item.params.period : 30);
    const float ratio = static_cast<float>(remain) / period_f;
    const float ring_pen_w = static_cast<float>((std::max)(2, S(3)));
    Gdiplus::Pen ring_bg(
        Gdiplus::Color(110, border.GetR(), border.GetG(), border.GetB()),
        ring_pen_w);
    g.DrawEllipse(&ring_bg, ring_x + ring_pen_w / 2.f,
                  ring_y + ring_pen_w / 2.f, ring_size - ring_pen_w,
                  ring_size - ring_pen_w);
    Gdiplus::Pen ring_fg(expiring ? danger : accent, ring_pen_w);
    ring_fg.SetStartCap(Gdiplus::LineCapRound);
    ring_fg.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&ring_fg, ring_x + ring_pen_w / 2.f, ring_y + ring_pen_w / 2.f,
              ring_size - ring_pen_w, ring_size - ring_pen_w, -90.f,
              360.f * ratio);
    Gdiplus::SolidBrush remain_brush(expiring ? danger : accent);
    g.DrawString(std::to_wstring(remain).c_str(), -1, font_grp_,
                 Gdiplus::RectF(ring_x, ring_y, ring_size, ring_size),
                 &sf_center, &remain_brush);

    // 悬停图标（复制/删除）在预留位显形；刚复制的行显示对勾。
    const bool show_check = copied_fresh && copied_row_ == static_cast<int>(i);
    if (row_hovered || show_check) {
      const RECT crc = RowCopyRect(static_cast<int>(top), w, scroll_pad_r);
      if (row_hovered || show_check) {
        const bool copy_hot = hover_copy_row_ == static_cast<int>(i);
        if (row_hovered) {
          Gdiplus::GraphicsPath cbg;
          AddRoundRectPath(&cbg, static_cast<float>(crc.left),
                           static_cast<float>(crc.top),
                           static_cast<float>(crc.right - crc.left),
                           static_cast<float>(crc.bottom - crc.top),
                           static_cast<float>(S(5)));
          Gdiplus::SolidBrush cbr(plate(copy_hot ? 110 : 72));
          g.FillPath(&cbr, &cbg);
        }
        const float cx = static_cast<float>(crc.left + crc.right) * 0.5f;
        const float cy = static_cast<float>(crc.top + crc.bottom) * 0.5f;
        if (show_check) {
          Gdiplus::Pen check_pen(accent, 2.f);
          check_pen.SetStartCap(Gdiplus::LineCapRound);
          check_pen.SetEndCap(Gdiplus::LineCapRound);
          const float u = static_cast<float>(S(4));
          g.DrawLine(&check_pen, cx - u, cy, cx - u * 0.3f, cy + u * 0.8f);
          g.DrawLine(&check_pen, cx - u * 0.3f, cy + u * 0.8f, cx + u,
                     cy - u * 0.8f);
        } else {
          // 双页复制图标。
          Gdiplus::Pen copy_pen(copy_hot ? text_main : text_dim, 1.4f);
          const float pw = static_cast<float>(S(8));
          const float ph = static_cast<float>(S(10));
          const float off = static_cast<float>(S(3));
          Gdiplus::GraphicsPath back;
          AddRoundRectPath(&back, cx - pw / 2.f + off, cy - ph / 2.f - off,
                           pw, ph, static_cast<float>(S(2)));
          g.DrawPath(&copy_pen, &back);
          Gdiplus::GraphicsPath front;
          AddRoundRectPath(&front, cx - pw / 2.f - off, cy - ph / 2.f + off,
                           pw, ph, static_cast<float>(S(2)));
          Gdiplus::SolidBrush front_fill(plate(110));
          g.FillPath(&front_fill, &front);
          g.DrawPath(&copy_pen, &front);
        }
      }
      if (row_hovered) {
        const RECT drc = RowDeleteRect(static_cast<int>(top), w, scroll_pad_r);
        const bool del_hot = (hover_delete_row_ == static_cast<int>(i));
        Gdiplus::GraphicsPath dbg;
        AddRoundRectPath(&dbg, static_cast<float>(drc.left),
                         static_cast<float>(drc.top),
                         static_cast<float>(drc.right - drc.left),
                         static_cast<float>(drc.bottom - drc.top),
                         static_cast<float>(S(5)));
        Gdiplus::SolidBrush dbr(del_hot ? danger : plate(72));
        g.FillPath(&dbr, &dbg);
        const float cx = static_cast<float>(drc.left + drc.right) * 0.5f;
        const float cy = static_cast<float>(drc.top + drc.bottom) * 0.5f;
        const float hr = static_cast<float>(S(3));
        Gdiplus::Pen x_pen(
            del_hot ? Gdiplus::Color(255, 255, 255, 255) : text_dim, 1.5f);
        g.DrawLine(&x_pen, cx - hr, cy - hr, cx + hr, cy + hr);
        g.DrawLine(&x_pen, cx + hr, cy - hr, cx - hr, cy + hr);
      }
    }

    // 行间发丝分隔线（内缩对齐文字区；下一行是分组或末行时不画）。
    const bool next_is_entry =
        di + 1 < display_rows.size() && !display_rows[di + 1].is_group;
    if (next_is_entry && !row_hovered) {
      Gdiplus::Pen hair(
          Gdiplus::Color(90, border.GetR(), border.GetG(), border.GetB()),
          1.f);
      const float ly = top + static_cast<float>(row_h) - 0.5f;
      g.DrawLine(&hair, text_x,
                 ly, static_cast<float>(w - S(18) - scroll_pad_r), ly);
    }
  }

  g.Restore(body_state);

  // 右侧极细滚动条
  if (has_scroll) {
    const float track_x = static_cast<float>(w - S(8));
    const float track_y = static_cast<float>(list_top + S(4));
    const float track_w = static_cast<float>(S(4));
    const float track_h =
        static_cast<float>((std::max)(S(20), body_h - S(8)));
    const float thumb_h = (std::max)(
        static_cast<float>(S(24)),
        track_h * (static_cast<float>(body_h) /
                   static_cast<float>(total_content_h)));
    const int max_scroll = (std::max)(1, total_content_h - body_h);
    const float scroll_ratio =
        static_cast<float>(scroll_offset_) / static_cast<float>(max_scroll);
    const float thumb_y = track_y + (track_h - thumb_h) * scroll_ratio;
    Gdiplus::GraphicsPath thumb;
    AddRoundRectPath(&thumb, track_x, thumb_y, track_w, thumb_h,
                     track_w * 0.5f);
    Gdiplus::SolidBrush tb(Gdiplus::Color(110, text_dim.GetR(),
                                          text_dim.GetG(), text_dim.GetB()));
    g.FillPath(&tb, &thumb);
  }

  draw_footer(keyboard_row_ >= 0
                  ? Tr("totp_footer_keys").c_str()
                  : Tr("totp_footer_click_copy").c_str());
  submit();
}

void TotpWidget::Tick() {
  if (!IsBalancedGameModeSuspended() && IsWindowVisible(hwnd_)) {
    Present();
  }
}

RECT TotpWidget::AddButtonRect(int w) const {
  const int bw = S(76);
  const int bh = S(32);
  const int right = w - S(16);
  const int top = (HeaderHeight() - bh) / 2;
  return {right - bw, top, right, top + bh};
}

RECT TotpWidget::ExportButtonRect(int w) const {
  const RECT add = AddButtonRect(w);
  const int bw = S(96);
  return {add.left - S(8) - bw, add.top, add.left - S(8), add.bottom};
}

// 行右侧布局（绘制与命中共用同一口径）：环 34 + 间距 12 +
// 验证码区 132 + 间距 8 + 复制/删除预留位 48。图标只在悬停时
// 显形，位置恒定，验证码与环不随悬停移动。
RECT TotpWidget::RowCopyRect(int row_top, int w, int scroll_pad_r) const {
  const int sz = S(20);
  const int ring_left = w - S(18) - scroll_pad_r - S(34);
  const int icons_left = ring_left - S(12) - S(132) - S(8) - S(48);
  const int top = row_top + (RowHeight() - sz) / 2;
  return {icons_left, top, icons_left + sz, top + sz};
}

RECT TotpWidget::RowDeleteRect(int row_top, int w, int scroll_pad_r) const {
  RECT rc = RowCopyRect(row_top, w, scroll_pad_r);
  const int shift = S(28);
  rc.left += shift;
  rc.right += shift;
  return rc;
}

int TotpWidget::HitTestDeleteButton(POINT client) const {
  return HitTestHoverButton(client, false);
}

int TotpWidget::HitTestCopyButton(POINT client) const {
  return HitTestHoverButton(client, true);
}

int TotpWidget::HitTestHoverButton(POINT client, bool copy) const {
  if (entries_.empty() || !hwnd_) return -1;
  const int list_top = ListTop();
  const int body_h =
      (std::max)(RowHeight(), ContentHeight() - list_top - FooterHeight());
  if (client.y < list_top || client.y >= list_top + body_h) return -1;

  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = wr.right - wr.left;
  std::vector<DisplayRow> rows;
  int total_h = 0;
  BuildDisplayRows(&rows, &total_h);
  const int scroll_pad_r = (total_h > body_h) ? S(8) : 0;
  for (const auto& dr : rows) {
    if (dr.is_group) continue;
    const int row_top = list_top + dr.y - scroll_offset_;
    if (client.y < row_top || client.y >= row_top + dr.h) continue;
    if (static_cast<int>(dr.entry_index) != hover_row_) return -1;
    const RECT drc = copy ? RowCopyRect(row_top, w, scroll_pad_r)
                          : RowDeleteRect(row_top, w, scroll_pad_r);
    if (PtInRect(&drc, client)) {
      return static_cast<int>(dr.entry_index);
    }
    return -1;
  }
  return -1;
}

int TotpWidget::HitTest(POINT client) const {
  if (entries_.empty()) return -1;
  const int list_top = ListTop();
  const int body_h = (std::max)(RowHeight(), ContentHeight() - list_top - FooterHeight());
  if (client.y < list_top || client.y >= list_top + body_h) return -1;

  std::vector<DisplayRow> rows;
  int total_h = 0;
  BuildDisplayRows(&rows, &total_h);
  const int content_y = client.y - list_top + scroll_offset_;
  for (const auto& dr : rows) {
    if (content_y >= dr.y && content_y < dr.y + dr.h) {
      return dr.is_group ? -1 : static_cast<int>(dr.entry_index);
    }
  }
  return -1;
}

void TotpWidget::FocusKeyboard() {
  if (!hwnd_ || !want_visible_) {
    return;
  }
  // Search box owns typing (filter as you type); arrows/Enter are
  // handled in WM_KEYDOWN before the search-edit keys.
  search_focused_ = true;
  caret_visible_ = true;
  SetForegroundWindow(hwnd_);
  SetFocus(hwnd_);
  SetTimer(hwnd_, kTimerCaret, 530, nullptr);
  PositionImeWindow();
  MoveKeyboardSelection(0);
  Present();
}

void TotpWidget::MoveKeyboardSelection(int delta) {
  std::vector<DisplayRow> rows;
  BuildDisplayRows(&rows, nullptr);
  std::vector<int> entries;
  for (const auto& dr : rows) {
    if (!dr.is_group) {
      entries.push_back(static_cast<int>(dr.entry_index));
    }
  }
  if (entries.empty()) {
    keyboard_row_ = -1;
    return;
  }
  int pos = -1;
  for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
    if (entries[static_cast<size_t>(i)] == keyboard_row_) {
      pos = i;
      break;
    }
  }
  if (pos < 0) {
    pos = delta < 0 ? static_cast<int>(entries.size()) - 1 : 0;
  } else {
    pos = (std::max)(0, (std::min)(static_cast<int>(entries.size()) - 1,
                                   pos + delta));
  }
  keyboard_row_ = entries[static_cast<size_t>(pos)];
  EnsureKeyboardRowVisible();
}

void TotpWidget::EnsureKeyboardRowVisible() {
  if (keyboard_row_ < 0) {
    return;
  }
  std::vector<DisplayRow> rows;
  BuildDisplayRows(&rows, nullptr);
  for (const auto& dr : rows) {
    if (dr.is_group ||
        static_cast<int>(dr.entry_index) != keyboard_row_) {
      continue;
    }
    const int body_h = MaxBodyHeight();
    if (dr.y < scroll_offset_) {
      scroll_offset_ = dr.y;
    } else if (dr.y + dr.h > scroll_offset_ + body_h) {
      scroll_offset_ = dr.y + dr.h - body_h;
    }
    ClampScrollOffset();
    return;
  }
}

void TotpWidget::CopyCodeAt(size_t index) {
  if (index >= entries_.size()) return;

  const auto& item = entries_[index];
  const std::string code = totp::GenerateNow(item.secret, item.params);
  if (code.empty()) return;

  bool copied = false;
  if (OpenClipboard(hwnd_)) {
    EmptyClipboard();
    const std::wstring text(code.begin(), code.end());
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
      void* dst = GlobalLock(mem);
      if (dst) {
        memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (SetClipboardData(CF_UNICODETEXT, mem)) {
          copied = true;
          mem = nullptr;  // 剪贴板已接管所有权
          // 写入 Windows 隐私剪贴板标记，禁止 Win+V 剪贴板历史、云同步及监听器记录验证码
          auto put_dword_fmt = [](const wchar_t* fmt_name, DWORD val) {
            const UINT fmt = RegisterClipboardFormatW(fmt_name);
            if (!fmt) return;
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (!h) return;
            if (void* p = GlobalLock(h)) {
              *static_cast<DWORD*>(p) = val;
              GlobalUnlock(h);
              if (!SetClipboardData(fmt, h)) GlobalFree(h);
            } else {
              GlobalFree(h);
            }
          };
          put_dword_fmt(L"ExcludeClipboardContentFromMonitorProcessing", 0);
          put_dword_fmt(L"CanIncludeInClipboardHistory", 0);
          put_dword_fmt(L"CanUploadToCloudClipboard", 0);
        }
      }
      if (mem) {
        GlobalFree(mem);
      }
    }
    CloseClipboard();
  }
  if (copied) {
    copied_row_ = static_cast<int>(index);
    copied_tick_ = GetTickCount64();
    Present();
    ShowToast(TrFmt("totp_copied", totp::FormatCode(code)));
  }
}

void TotpWidget::ShowContextMenu(POINT screen, int hit_row) {
  HMENU menu = CreatePopupMenu();
  if (!menu) return;

  enum { kCmdCopy = 1, kCmdAdd = 2, kCmdReload = 3, kCmdHide = 4, kCmdDelete = 5, kCmdExport = 6 };
  const bool has_row =
      hit_row >= 0 && static_cast<size_t>(hit_row) < entries_.size();
  if (has_row) {
    AppendMenuW(menu, MF_STRING, kCmdCopy, Tr("totp_menu_copy").c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(menu, MF_STRING, kCmdAdd, Tr("totp_menu_add").c_str());
  AppendMenuW(menu, MF_STRING, kCmdExport, Tr("totp_menu_export").c_str());
  AppendMenuW(menu, MF_STRING, kCmdReload, Tr("totp_menu_reload").c_str());
  AppendMenuW(menu, MF_STRING, kCmdHide, Tr("totp_menu_hide").c_str());
  if (has_row) {
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const std::wstring label =
        TrFmt("totp_menu_delete", entries_[hit_row].title);
    AppendMenuW(menu, MF_STRING, kCmdDelete, label.c_str());
  }

  UINT cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(hwnd_);
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                         screen.x, screen.y, 0, hwnd_, nullptr);
  }
  DestroyMenu(menu);
  PostMessageW(hwnd_, WM_NULL, 0, 0);

  switch (cmd) {
    case kCmdCopy:
      if (has_row) CopyCodeAt(static_cast<size_t>(hit_row));
      break;
    case kCmdAdd:
      if (on_add_) on_add_();
      break;
    case kCmdExport:
      if (on_export_) on_export_();
      break;
    case kCmdReload:
      if (exporting_) {
        ShowToast(Tr("totp_exporting_reload_later"));
        break;
      }
      if (on_reload_) {
        on_reload_();
      } else {
        std::vector<BYTE> key = VaultHttpGetMasterKey();
        Reload(key);
        if (!key.empty()) SecureZeroMemory(key.data(), key.size());
      }
      break;
    case kCmdHide:
      if (exporting_) {
        ShowToast(Tr("toast_totp_exporting_hide"));
        break;
      }
      Hide();
      if (on_hide_) on_hide_();
      break;
    case kCmdDelete:
      if (has_row) ConfirmAndRemoveAt(static_cast<size_t>(hit_row));
      break;
    default:
      break;
  }
}

// ── 消息处理 ──────────────────────────────────────────────────────────────

LRESULT CALLBACK TotpWidget::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  TotpWidget* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<TotpWidget*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = hwnd;
  } else {
    self =
        reinterpret_cast<TotpWidget*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_NCDESTROY) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    self->hwnd_ = nullptr;
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT TotpWidget::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = HostWorkArea();
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    return HTCLIENT;
  }
  if (msg == kMsgRemoteLoaded) {
    OnRemoteLoaded(static_cast<uint64_t>(wparam));
    return 0;
  }
  if (msg == kMsgAddDone) {
    OnAddDone(static_cast<uint64_t>(wparam));
    return 0;
  }
  if (msg == kMsgExportLoaded) {
    OnExportLoaded(static_cast<uint64_t>(wparam));
    return 0;
  }

  switch (msg) {
    case WM_MOUSEACTIVATE: {
      if (!entries_.empty()) {
        POINT cur{};
        GetCursorPos(&cur);
        ScreenToClient(hwnd_, &cur);
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const RECT sbox = SearchBoxRect(wr.right - wr.left);
        if (PtInRect(&sbox, cur)) {
          return MA_ACTIVATE;
        }
      }
      return MA_NOACTIVATE;
    }

    case WM_SETCURSOR: {
      if (LOWORD(lparam) == HTCLIENT) {
        POINT cur{};
        GetCursorPos(&cur);
        ScreenToClient(hwnd_, &cur);
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const int w = wr.right - wr.left;
        if (!entries_.empty()) {
          const RECT sbox = SearchBoxRect(w);
          const RECT cbtn = SearchClearRect(w);
          if (PtInRect(&sbox, cur) &&
              (search_query_.empty() || !PtInRect(&cbtn, cur))) {
            SetCursor(LoadCursor(nullptr, IDC_IBEAM));
            return TRUE;
          }
        }
        const RECT add_rc = AddButtonRect(w);
        const RECT exp_rc = ExportButtonRect(w);
        if (PtInRect(&add_rc, cur) || PtInRect(&exp_rc, cur) ||
            HitTest(cur) >= 0) {
          SetCursor(LoadCursor(nullptr, IDC_HAND));
          return TRUE;
        }
      }
      break;
    }

    case WM_TIMER:
      if (wparam == kTimerTick) {
        // Re-arm on the boundary (first tick may have been partial;
        // timer drift otherwise accumulates off-phase again).
        SYSTEMTIME st{};
        GetLocalTime(&st);
        const UINT ms = st.wMilliseconds < 1000 ? st.wMilliseconds : 0;
        SetTimer(hwnd_, kTimerTick, (std::max)(50u, 1000u - ms), nullptr);
        Tick();
      } else if (wparam == kTimerCaret) {
        if (search_focused_ && IsWindowVisible(hwnd_)) {
          caret_visible_ = !caret_visible_;
          Present();
        }
      }
      return 0;

    case WM_KILLFOCUS:
      if (search_focused_) {
        search_focused_ = false;
        KillTimer(hwnd_, kTimerCaret);
        Present();
      }
      return 0;

    case WM_IME_STARTCOMPOSITION:
      PositionImeWindow();
      break;

    case WM_KEYDOWN: {
      if (wparam == VK_ESCAPE) {
        if (!search_query_.empty()) {
          ClearSearch();
        } else if (exporting_) {
          ShowToast(Tr("toast_totp_exporting_hide"));
        } else {
          Hide();
          if (on_hide_) on_hide_();
        }
        return 0;
      }
      // Keyboard selection (AUDIT5 A2): Up/Down walk the filtered rows,
      // Enter copies the selected code — the card's core action without
      // a mouse. Works while the search box has typing focus.
      if (wparam == VK_DOWN || wparam == VK_UP || wparam == VK_NEXT ||
          wparam == VK_PRIOR) {
        const int step = (wparam == VK_NEXT || wparam == VK_PRIOR) ? 5 : 1;
        MoveKeyboardSelection((wparam == VK_DOWN || wparam == VK_NEXT)
                                  ? step
                                  : -step);
        Present();
        return 0;
      }
      if (wparam == VK_RETURN) {
        if (keyboard_row_ < 0) {
          MoveKeyboardSelection(0);
        }
        if (keyboard_row_ >= 0 &&
            keyboard_row_ < static_cast<int>(entries_.size())) {
          CopyCodeAt(static_cast<size_t>(keyboard_row_));
        }
        return 0;
      }
      if (!search_focused_) return 0;
      search_caret_ = (std::min)(search_caret_, search_query_.size());
      if (wparam == VK_LEFT) {
        if (search_caret_ > 0) {
          --search_caret_;
          caret_visible_ = true;
          Present();
        }
        return 0;
      }
      if (wparam == VK_RIGHT) {
        if (search_caret_ < search_query_.size()) {
          ++search_caret_;
          caret_visible_ = true;
          Present();
        }
        return 0;
      }
      if (wparam == VK_HOME) {
        if (search_caret_ != 0) {
          search_caret_ = 0;
          caret_visible_ = true;
          Present();
        }
        return 0;
      }
      if (wparam == VK_END) {
        if (search_caret_ != search_query_.size()) {
          search_caret_ = search_query_.size();
          caret_visible_ = true;
          Present();
        }
        return 0;
      }
      if (wparam == VK_DELETE) {
        if (search_caret_ < search_query_.size()) {
          search_query_.erase(search_caret_, 1);
          caret_visible_ = true;
          scroll_offset_ = 0;
          hover_row_ = -1;
          MoveKeyboardSelection(0);
          UpdateSizeForContent();
          Present();
        }
        return 0;
      }
      return 0;
    }

    case WM_CHAR: {
      if (!search_focused_ || entries_.empty()) return 0;
      search_caret_ = (std::min)(search_caret_, search_query_.size());
      const wchar_t ch = static_cast<wchar_t>(wparam);
      bool changed = false;
      if (ch == L'\b') {
        if (search_caret_ > 0) {
          search_query_.erase(search_caret_ - 1, 1);
          --search_caret_;
          changed = true;
        }
      } else if (ch == 0x16) {
        // Ctrl+V 粘贴到当前光标处
        if (OpenClipboard(hwnd_)) {
          HANDLE h = GetClipboardData(CF_UNICODETEXT);
          if (h) {
            const wchar_t* txt = static_cast<const wchar_t*>(GlobalLock(h));
            if (txt) {
              for (const wchar_t* p = txt; *p && search_query_.size() < 64; ++p) {
                if (*p >= 0x20 && *p != L'\r' && *p != L'\n') {
                  search_query_.insert(search_caret_, 1, *p);
                  ++search_caret_;
                  changed = true;
                }
              }
              GlobalUnlock(h);
            }
          }
          CloseClipboard();
        }
      } else if (ch == 0x01 || ch == 0x15) {
        // Ctrl+A / Ctrl+U 清空
        if (!search_query_.empty()) {
          search_query_.clear();
          search_caret_ = 0;
          changed = true;
        }
      } else if (ch >= 0x20 && search_query_.size() < 64) {
        search_query_.insert(search_caret_, 1, ch);
        ++search_caret_;
        changed = true;
      }
      if (changed) {
        caret_visible_ = true;
        scroll_offset_ = 0;
        hover_row_ = -1;
        MoveKeyboardSelection(0);  // keep selection inside the filter
        UpdateSizeForContent();
        Present();
      }
      return 0;
    }

    case WM_LBUTTONDOWN: {
      AttachToDesktopLayer();
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      RECT wr{};
      GetWindowRect(hwnd_, &wr);
      const int w = wr.right - wr.left;
      const RECT add_rc = AddButtonRect(w);
      if (PtInRect(&add_rc, pt)) {
        if (on_add_) on_add_();
        return 0;
      }
      const RECT exp_rc = ExportButtonRect(w);
      if (PtInRect(&exp_rc, pt)) {
        if (on_export_) on_export_();
        return 0;
      }
      if (!entries_.empty()) {
        const RECT cbtn = SearchClearRect(w);
        const RECT sbox = SearchBoxRect(w);
        if (!search_query_.empty() && PtInRect(&cbtn, pt)) {
          ClearSearch();
          return 0;
        }
        if (PtInRect(&sbox, pt)) {
          search_focused_ = true;
          search_caret_ = HitTestSearchCaret(pt.x, w);
          caret_visible_ = true;
          SetForegroundWindow(hwnd_);
          SetFocus(hwnd_);
          PositionImeWindow();
          SetTimer(hwnd_, kTimerCaret, 530, nullptr);
          Present();
          return 0;
        }
      }
      if (search_focused_) {
        search_focused_ = false;
        KillTimer(hwnd_, kTimerCaret);
        Present();
      }
      const int del_row = HitTestDeleteButton(pt);
      if (del_row >= 0) {
        ConfirmAndRemoveAt(static_cast<size_t>(del_row));
        return 0;
      }
      const int copy_row = HitTestCopyButton(pt);
      if (copy_row >= 0) {
        CopyCodeAt(static_cast<size_t>(copy_row));
        return 0;
      }
      const int row = HitTest(pt);
      if (row >= 0) {
        CopyCodeAt(static_cast<size_t>(row));
      } else if (entries_.empty() && pt.y > HeaderHeight()) {
        if (cloud_locked_ && on_reload_) {
          // 锁定态点空状态区直接走解锁（标题区仍可拖动）。
          on_reload_();
        } else if (!loading_remote_ && !importing_ && on_add_) {
          on_add_();
        }
      } else {
        POINT cur{};
        GetCursorPos(&cur);
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        drag_offset_ = {cur.x - rc.left, cur.y - rc.top};
        dragging_ = true;
        SetCapture(hwnd_);
      }
      return 0;
    }

    case WM_MOUSEMOVE: {
      if (dragging_ && (wparam & MK_LBUTTON)) {
        POINT cur{};
        GetCursorPos(&cur);
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        const RECT work = WorkAreaAtPoint(cur);
        int nx = cur.x - drag_offset_.x;
        int ny = cur.y - drag_offset_.y;
        nx = (std::max)(static_cast<int>(work.left),
                        (std::min)(nx, static_cast<int>(work.right) - w));
        ny = (std::max)(static_cast<int>(work.top),
                        (std::min)(ny, static_cast<int>(work.bottom) - h));
        MoveOverlayScreen(hwnd_, nx, ny);
      } else {
        if (!tracking_leave_) {
          TRACKMOUSEEVENT tme{};
          tme.cbSize = sizeof(tme);
          tme.dwFlags = TME_LEAVE;
          tme.hwndTrack = hwnd_;
          if (TrackMouseEvent(&tme)) {
            tracking_leave_ = true;
          }
        }
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const int w = wr.right - wr.left;
        const RECT add_rc = AddButtonRect(w);
        const bool next_add = PtInRect(&add_rc, pt) != FALSE;
        const RECT exp_rc = ExportButtonRect(w);
        const bool next_export = PtInRect(&exp_rc, pt) != FALSE;
        const int row = HitTest(pt);
        const int prev_row = hover_row_;
        hover_row_ = row;
        const int next_del = HitTestDeleteButton(pt);
        const int next_copy = HitTestCopyButton(pt);
        if (row != prev_row || next_add != hover_add_ ||
            next_export != hover_export_ ||
            next_del != hover_delete_row_ ||
            next_copy != hover_copy_row_) {
          hover_add_ = next_add;
          hover_export_ = next_export;
          hover_delete_row_ = next_del;
          hover_copy_row_ = next_copy;
          Present();
        }
      }
      return 0;
    }

    case WM_LBUTTONUP:
      if (dragging_) {
        dragging_ = false;
        if (GetCapture() == hwnd_) {
          ReleaseCapture();
        }
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        saved_x_ = wr.left;
        saved_y_ = wr.top;
        has_saved_pos_ = true;
        AttachToDesktopLayer();
        if (on_moved_) on_moved_(saved_x_, saved_y_);
      }
      return 0;

    case WM_CAPTURECHANGED:
      if (dragging_) {
        dragging_ = false;
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        saved_x_ = wr.left;
        saved_y_ = wr.top;
        has_saved_pos_ = true;
        AttachToDesktopLayer();
      }
      return 0;

    case WM_MOUSEWHEEL: {
      int total_h = 0;
      BuildDisplayRows(nullptr, &total_h);
      if (total_h > MaxBodyHeight()) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        // Proportional to delta with remainder accumulation: a full notch
        // (120) still steps S(48), sub-notch deltas add up instead of each
        // jumping a full step (AUDIT2/3 P2 滚轮无累积).
        const int total = wheel_rem_ - delta * S(48);
        const int step = total / WHEEL_DELTA;
        wheel_rem_ = total - step * WHEEL_DELTA;
        const int prev = scroll_offset_;
        scroll_offset_ += step;
        ClampScrollOffset();
        if (scroll_offset_ != prev) {
          POINT pt{};
          GetCursorPos(&pt);
          ScreenToClient(hwnd_, &pt);
          hover_row_ = HitTest(pt);
          Present();
        }
      }
      return 0;
    }

    case WM_RBUTTONUP: {
      AttachToDesktopLayer();
      POINT client{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const int hit_row = HitTest(client);
      POINT screen{};
      GetCursorPos(&screen);
      ShowContextMenu(screen, hit_row);
      return 0;
    }

    case WM_MOUSELEAVE:
      tracking_leave_ = false;
      if (hover_row_ != -1 || hover_add_ || hover_export_ ||
          hover_delete_row_ != -1 || hover_copy_row_ != -1) {
        hover_row_ = -1;
        hover_delete_row_ = -1;
        hover_copy_row_ = -1;
        hover_add_ = false;
        hover_export_ = false;
        Present();
      }
      return 0;

    case WM_DPICHANGED: {
      dpi_ = HIWORD(wparam) > 0 ? HIWORD(wparam) : 96;
      UpdateSizeForContent();
      Present();
      return 0;
    }

    case WM_DESTROY:
      KillTimer(hwnd_, kTimerTick);
      KillTimer(hwnd_, kTimerCaret);
      ReleaseLayerBuffer();
      ReleaseFonts();
      return 0;

    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}
