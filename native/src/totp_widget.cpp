#include "totp_widget.h"

#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <ctime>

#include "desktop_shell.h"
#include "log.h"
#include "vault_http.h"

#pragma comment(lib, "gdiplus.lib")

namespace {

constexpr wchar_t kTotpClass[] = L"DeskTidyTotpCard";
constexpr UINT_PTR kTimerTick = 0x7A01;

constexpr int kBaseW = 320;
constexpr int kRowH = 56;
constexpr int kHeaderH = 44;
constexpr int kFooterH = 8;
constexpr int kMaxRows = 6;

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
  PWSTR path = nullptr;
  std::wstring out;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path))) {
    out = path;
    CoTaskMemFree(path);
  }
  if (out.empty()) return L"";
  out += L"\\DeskTidyNative";
  CreateDirectoryW(out.c_str(), nullptr);
  out += L"\\totp_local.json";
  return out;
}

}  // namespace

// ── 生命周期 ──────────────────────────────────────────────────────────────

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

  const int w = S(kBaseW);
  const int h = S(HeaderHeight() + RowHeight() * 2 + FooterHeight());
  int x = has_saved_pos_ ? saved_x_ : 100;
  int y = has_saved_pos_ ? saved_y_ : 100;

  hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, kTotpClass,
                          L"DeskTidyTotp", WS_POPUP, x, y, w, h, nullptr,
                          nullptr, instance, this);
  if (!hwnd_) return false;

  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  SetTimer(hwnd_, kTimerTick, 1000, nullptr);
  return true;
}

void TotpWidget::Destroy() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerTick);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseLayerBuffer();
}

void TotpWidget::Show() {
  if (!hwnd_) return;
  want_visible_ = true;
  ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  Present();
}

void TotpWidget::Hide() {
  if (!hwnd_) return;
  want_visible_ = false;
  ShowWindow(hwnd_, SW_HIDE);
}

void TotpWidget::SetVisible(bool on) {
  if (on) {
    Show();
  } else {
    Hide();
  }
}

void TotpWidget::SetPosition(int x, int y) {
  if (x == -1 && y == -1) {
    has_saved_pos_ = false;
  } else {
    has_saved_pos_ = true;
    saved_x_ = x;
    saved_y_ = y;
  }
  if (hwnd_) {
    SetWindowPos(hwnd_, nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  }
}

void TotpWidget::SetLightTheme(bool light) {
  light_theme_ = light;
  Present();
}

// ── 数据 ──────────────────────────────────────────────────────────────────

void TotpWidget::Reload(const std::vector<BYTE>& master_key) {
  entries_.clear();

  // 优先云端（已登录且有主密钥时）
  if (!master_key.empty() && VaultHttpLoggedIn()) {
    std::vector<VaultHttpTotp> remote;
    if (VaultHttpTotpList(&remote, master_key)) {
      entries_ = std::move(remote);
      UpdateSizeForContent();
      Present();
      return;
    }
    LogLine(L"%s", L"TOTP: 云端拉取失败，回退本地");
  }

  LoadLocal();
  UpdateSizeForContent();
  Present();
}

bool TotpWidget::AddEntry(const totp::OtpauthEntry& entry,
                          const std::vector<BYTE>& master_key) {
  if (entry.secret.empty()) return false;

  VaultHttpTotp item;
  item.title = entry.title;
  item.issuer = entry.issuer;
  item.secret = entry.secret;
  item.params = entry.params;
  item.sort_order = static_cast<int>(entries_.size());

  // 已登录则同步云端；失败也保留本地，避免丢数据
  if (!master_key.empty() && VaultHttpLoggedIn()) {
    int new_id = 0;
    if (VaultHttpTotpCreate(item, master_key, &new_id)) {
      // 重新拉一次以拿到服务端分配的 id
      std::vector<VaultHttpTotp> remote;
      if (VaultHttpTotpList(&remote, master_key)) {
        entries_ = std::move(remote);
        UpdateSizeForContent();
        Present();
        return true;
      }
    }
    LogLine(L"%s", L"TOTP: 云端保存失败，仅存本地");
  }

  entries_.push_back(item);
  SaveLocal();
  UpdateSizeForContent();
  Present();
  return true;
}

bool TotpWidget::RemoveAt(size_t index) {
  if (index >= entries_.size()) return false;

  const int id = entries_[index].id;
  if (id > 0 && VaultHttpLoggedIn()) {
    if (!VaultHttpTotpDelete(id)) {
      LogLine(L"%s", L"TOTP: 云端删除失败");
      return false;
    }
  }
  entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(index));
  SaveLocal();
  UpdateSizeForContent();
  Present();
  return true;
}

// ── 本地存储 ──────────────────────────────────────────────────────────────

void TotpWidget::LoadLocal() {
  entries_.clear();
  const std::wstring path = LocalDataPath();
  if (path.empty()) return;

  // 极简格式：每行一条 otpauth URI（便于人工查看与备份）
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return;

  char buf[4096];
  while (fgets(buf, sizeof(buf), f)) {
    std::string line(buf);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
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
    }
  }
  fclose(f);
}

void TotpWidget::SaveLocal() {
  const std::wstring path = LocalDataPath();
  if (path.empty()) return;

  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return;

  for (const auto& item : entries_) {
    if (item.id > 0) continue;  // 云端条目不入本地文件
    totp::OtpauthEntry e;
    e.title = item.title;
    e.issuer = item.issuer;
    e.secret = item.secret;
    e.params = item.params;
    const std::string uri = totp::BuildOtpauthUri(e);
    fwrite(uri.data(), 1, uri.size(), f);
    fputc('\n', f);
  }
  fclose(f);
}

// ── 布局与绘制 ────────────────────────────────────────────────────────────

int TotpWidget::S(int px) const {
  return MulDiv(px, dpi_, 96);
}

int TotpWidget::HeaderHeight() const { return S(kHeaderH); }
int TotpWidget::RowHeight() const { return S(kRowH); }
int TotpWidget::FooterHeight() const { return S(kFooterH); }

int TotpWidget::ContentHeight() const {
  const int rows = static_cast<int>(
      (std::min)(entries_.size(), static_cast<size_t>(kMaxRows)));
  const int visible = rows > 0 ? rows : 1;  // 空状态也占一行
  return HeaderHeight() + RowHeight() * visible + FooterHeight();
}

void TotpWidget::UpdateSizeForContent() {
  if (!hwnd_) return;
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = wr.right - wr.left;
  const int h = ContentHeight();
  if (wr.bottom - wr.top != h) {
    SetWindowPos(hwnd_, nullptr, 0, 0, w, h,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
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

  if (!EnsureLayerBuffer(w, h)) return;

  std::memset(layer_bits_, 0, static_cast<size_t>(w) * h * 4u);

  Gdiplus::Graphics g(layer_dc_);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

  // 卡片底板
  const float fw = static_cast<float>(w) - 1.5f;
  const float fh = static_cast<float>(h) - 1.5f;
  const float rad = static_cast<float>(S(16));

  Gdiplus::GraphicsPath card;
  AddRoundRectPath(&card, 0.5f, 0.5f, fw, fh, rad);

  const Gdiplus::Color bg = light_theme_ ? Gdiplus::Color(255, 255, 255, 255)
                                         : Gdiplus::Color(255, 26, 29, 36);
  const Gdiplus::Color border =
      light_theme_ ? Gdiplus::Color(255, 224, 227, 231)
                   : Gdiplus::Color(255, 46, 51, 61);

  Gdiplus::SolidBrush bg_brush(bg);
  g.FillPath(&bg_brush, &card);

  Gdiplus::Pen border_pen(border, 1.f);
  g.DrawPath(&border_pen, &card);

  // 标题
  const Gdiplus::Color text_main =
      light_theme_ ? Gdiplus::Color(255, 32, 33, 36)
                   : Gdiplus::Color(255, 232, 234, 237);
  const Gdiplus::Color text_dim =
      light_theme_ ? Gdiplus::Color(255, 95, 99, 104)
                   : Gdiplus::Color(255, 154, 160, 166);
  const Gdiplus::Color accent = Gdiplus::Color(255, 26, 115, 232);

  Gdiplus::FontFamily ff(L"Microsoft YaHei UI");
  Gdiplus::Font font_title(&ff, static_cast<Gdiplus::REAL>(S(14)),
                           Gdiplus::FontStyleBold);
  Gdiplus::SolidBrush title_brush(text_main);
  Gdiplus::StringFormat sf_left;
  sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
  sf_left.SetLineAlignment(Gdiplus::StringAlignmentCenter);

  g.DrawString(L"验证器", -1, &font_title,
               Gdiplus::RectF(static_cast<float>(S(18)),
                              static_cast<float>(S(4)),
                              static_cast<float>(w - S(36)),
                              static_cast<float>(HeaderHeight())),
               &sf_left, &title_brush);

  // 空状态
  if (entries_.empty()) {
    Gdiplus::Font font_empty(&ff, static_cast<Gdiplus::REAL>(S(12)),
                             Gdiplus::FontStyleRegular);
    Gdiplus::SolidBrush dim_brush(text_dim);
    g.DrawString(L"还没有绑定验证器", -1, &font_empty,
                 Gdiplus::RectF(0.f, static_cast<float>(HeaderHeight()),
                                static_cast<float>(w),
                                static_cast<float>(RowHeight())),
                 &sf_left, &dim_brush);

    // 提交到屏幕
    HDC screen = GetDC(nullptr);
    POINT origin{wr.left, wr.top};
    SIZE sz{w, h};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateOverlayLayered(hwnd_, screen, &origin, &sz, layer_dc_, &src, 0, &blend,
                         ULW_ALPHA);
    ReleaseDC(nullptr, screen);
    return;
  }

  // 行
  const int64_t now = static_cast<int64_t>(time(nullptr));
  const int row_h = RowHeight();

  for (size_t i = 0; i < entries_.size() && i < static_cast<size_t>(kMaxRows);
       ++i) {
    const auto& item = entries_[i];
    const float top = static_cast<float>(HeaderHeight() +
                                         static_cast<int>(i) * row_h);

    // 悬停高亮
    if (static_cast<int>(i) == hover_row_) {
      Gdiplus::GraphicsPath hover;
      AddRoundRectPath(&hover, static_cast<float>(S(8)), top + S(2),
                       static_cast<float>(w - S(16)),
                       static_cast<float>(row_h - S(4)),
                       static_cast<float>(S(8)));
      Gdiplus::SolidBrush hb(light_theme_ ? Gdiplus::Color(255, 242, 246, 252)
                                          : Gdiplus::Color(255, 35, 39, 48));
      g.FillPath(&hb, &hover);
    }

    // 头像圆
    const float av_size = static_cast<float>(S(32));
    const float av_x = static_cast<float>(S(16));
    const float av_y = top + (static_cast<float>(row_h) - av_size) / 2.f;
    Gdiplus::SolidBrush av_brush(AvatarColor(item.title));
    g.FillEllipse(&av_brush, av_x, av_y, av_size, av_size);

    // 头像首字母
    Gdiplus::Font font_av(&ff, static_cast<Gdiplus::REAL>(S(14)),
                          Gdiplus::FontStyleBold);
    Gdiplus::SolidBrush white_brush(Gdiplus::Color(255, 255, 255, 255));
    Gdiplus::StringFormat sf_center;
    sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
    sf_center.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    std::wstring initial = item.title.empty() ? L"?" : item.title.substr(0, 1);
    g.DrawString(initial.c_str(), -1, &font_av,
                 Gdiplus::RectF(av_x, av_y, av_size, av_size), &sf_center,
                 &white_brush);

    // 名称
    Gdiplus::Font font_name(&ff, static_cast<Gdiplus::REAL>(S(13)),
                            Gdiplus::FontStyleRegular);
    Gdiplus::SolidBrush name_brush(text_main);
    const float text_x = av_x + av_size + static_cast<float>(S(12));
    const float text_w = static_cast<float>(w) - text_x - static_cast<float>(S(110));
    g.DrawString(item.title.c_str(), -1, &font_name,
                 Gdiplus::RectF(text_x, top + static_cast<float>(S(10)), text_w,
                                static_cast<float>(S(18))),
                 &sf_left, &name_brush);

    // 服务方
    if (!item.issuer.empty()) {
      Gdiplus::Font font_iss(&ff, static_cast<Gdiplus::REAL>(S(11)),
                             Gdiplus::FontStyleRegular);
      Gdiplus::SolidBrush iss_brush(text_dim);
      g.DrawString(item.issuer.c_str(), -1, &font_iss,
                   Gdiplus::RectF(text_x, top + static_cast<float>(S(28)),
                                  text_w, static_cast<float>(S(16))),
                   &sf_left, &iss_brush);
    }

    // 验证码
    const std::string code = totp::Generate(item.secret, item.params, now);
    const int remain = totp::SecondsRemaining(item.params, now);
    const bool expiring = remain <= 5;

    Gdiplus::Font font_code(&ff, static_cast<Gdiplus::REAL>(S(20)),
                            Gdiplus::FontStyleBold);
    Gdiplus::SolidBrush code_brush(expiring ? Gdiplus::Color(255, 217, 48, 37)
                                            : accent);
    Gdiplus::StringFormat sf_right;
    sf_right.SetAlignment(Gdiplus::StringAlignmentFar);
    sf_right.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    const std::wstring code_text =
        code.empty() ? L"密钥错误" : totp::FormatCode(code);
    g.DrawString(code_text.c_str(), -1, &font_code,
                 Gdiplus::RectF(static_cast<float>(w - S(120)),
                                top, static_cast<float>(S(72)),
                                static_cast<float>(row_h)),
                 &sf_right, &code_brush);

    // 倒计时环
    const float ring_size = static_cast<float>(S(18));
    const float ring_x = static_cast<float>(w - S(42));
    const float ring_y = top + (static_cast<float>(row_h) - ring_size) / 2.f;
    const float period_f =
        static_cast<float>(item.params.period > 0 ? item.params.period : 30);
    const float ratio = static_cast<float>(remain) / period_f;

    Gdiplus::Pen ring_bg(border, static_cast<Gdiplus::REAL>(S(2)));
    g.DrawEllipse(&ring_bg, ring_x, ring_y, ring_size, ring_size);

    Gdiplus::Pen ring_fg(expiring ? Gdiplus::Color(255, 217, 48, 37) : accent,
                         static_cast<Gdiplus::REAL>(S(2)));
    g.DrawArc(&ring_fg, ring_x, ring_y, ring_size, ring_size, -90.f,
              360.f * ratio);
  }

  // 提交
  HDC screen = GetDC(nullptr);
  POINT origin{wr.left, wr.top};
  SIZE sz{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &sz, layer_dc_, &src, 0, &blend,
                       ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

void TotpWidget::Tick() { Present(); }

int TotpWidget::HitTest(POINT client) const {
  if (client.y < HeaderHeight()) return -1;
  const int row = (client.y - HeaderHeight()) / RowHeight();
  if (row < 0 || row >= static_cast<int>(entries_.size())) return -1;
  if (row >= kMaxRows) return -1;
  return row;
}

void TotpWidget::CopyCodeAt(size_t index) {
  if (index >= entries_.size()) return;

  const auto& item = entries_[index];
  const std::string code = totp::GenerateNow(item.secret, item.params);
  if (code.empty()) return;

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
        SetClipboardData(CF_UNICODETEXT, mem);
      }
    }
    CloseClipboard();
  }
}

void TotpWidget::ShowContextMenu(POINT screen) {
  HMENU menu = CreatePopupMenu();
  if (!menu) return;

  AppendMenuW(menu, MF_STRING, 1, L"重新加载");
  AppendMenuW(menu, MF_STRING, 2, L"隐藏");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, 3, L"删除第一个");

  const UINT cmd = TrackPopupMenu(
      menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, hwnd_,
      nullptr);
  DestroyMenu(menu);

  switch (cmd) {
    case 1:
      Reload({});
      break;
    case 2:
      if (on_hide_) on_hide_();
      Hide();
      break;
    case 3:
      if (!entries_.empty()) RemoveAt(0);
      break;
    default:
      break;
  }
}

// ── 消息处理 ──────────────────────────────────────────────────────────────

LRESULT CALLBACK TotpWidget::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  TotpWidget* self =
      reinterpret_cast<TotpWidget*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (self) {
    return self->HandleMessage(msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT TotpWidget::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_TIMER:
      if (wparam == kTimerTick) Tick();
      return 0;

    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const int row = HitTest(pt);
      if (row >= 0) {
        CopyCodeAt(static_cast<size_t>(row));
      } else {
        dragging_ = true;
        drag_offset_ = pt;
        SetCapture(hwnd_);
      }
      return 0;
    }

    case WM_MOUSEMOVE: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (dragging_) {
        POINT screen{pt.x, pt.y};
        ClientToScreen(hwnd_, &screen);
        const int nx = screen.x - drag_offset_.x;
        const int ny = screen.y - drag_offset_.y;
        SetWindowPos(hwnd_, nullptr, nx, ny, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (on_moved_) on_moved_(nx, ny);
      } else {
        const int row = HitTest(pt);
        if (row != hover_row_) {
          hover_row_ = row;
          Present();
        }
      }
      return 0;
    }

    case WM_LBUTTONUP:
      if (dragging_) {
        dragging_ = false;
        ReleaseCapture();
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        saved_x_ = wr.left;
        saved_y_ = wr.top;
        has_saved_pos_ = true;
      }
      return 0;

    case WM_RBUTTONUP: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ClientToScreen(hwnd_, &pt);
      ShowContextMenu(pt);
      return 0;
    }

    case WM_MOUSELEAVE:
      if (hover_row_ != -1) {
        hover_row_ = -1;
        Present();
      }
      return 0;

    case WM_DESTROY:
      ReleaseLayerBuffer();
      return 0;

    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}
