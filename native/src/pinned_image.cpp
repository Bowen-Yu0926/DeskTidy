#include "pinned_image.h"
#include "gdiplus_encoder.h"

#include "i18n.h"
#include "log.h"
#include "mist_msg.h"
#include "pet_pack_guard.h"
#include "theme_surface.h"

#include <Shellapi.h>
#include <ShlObj.h>
#include <commdlg.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comdlg32.lib")

namespace {
constexpr wchar_t kClass[] = L"DeskTidyNativePinImg";
bool g_reg = false;

// Unified pinned-image caps (AUDIT7 F3): the resident bitmap never
// exceeds 16MP (petguard's single-extraction cap) or 6144px per side —
// the same dimension cap Zoom enforces, so Create and Zoom cannot
// disagree. Sources above the pixel cap are downsampled at load;
// sources above the hard cap are rejected before decode when the
// header probe can see them (decompression-bomb guard: a 200MP decode
// is an ~800MB transient allocation for a desktop sticker).
constexpr int64_t kMaxPinnedPixels = petguard::kMaxExtractPixels;  // 16MP
constexpr int64_t kHardRejectPixels = 128ll * 1024 * 1024;
constexpr int kMaxPinnedDim = 6144;

// Header-only dimension probe for the formats a pin can realistically
// be (screenshot PNG, saved JPG/BMP/GIF/WebP). PNG reuses petguard's
// IHDR parser; the others read their fixed headers. Returns false
// when the format/dimensions cannot be determined from the first
// bytes — the caller then checks the decoder's dimensions instead.
bool ProbeImageHeaderDims(const std::wstring& path, int* w, int* h) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
    return false;
  }
  unsigned char buf[65536];
  const size_t n = fread(buf, 1, sizeof(buf), f);
  fclose(f);
  if (n < 24) {
    return false;
  }
  if (petguard::ParsePngSize(buf, n, w, h)) {
    return true;
  }
  auto le16 = [&](size_t off) -> int {
    return buf[off] | (buf[off + 1] << 8);
  };
  auto le32 = [&](size_t off) -> int32_t {
    return static_cast<int32_t>(
        static_cast<uint32_t>(buf[off]) |
        (static_cast<uint32_t>(buf[off + 1]) << 8) |
        (static_cast<uint32_t>(buf[off + 2]) << 16) |
        (static_cast<uint32_t>(buf[off + 3]) << 24));
  };
  // BMP: "BM" + BITMAPINFOHEADER width/height (height may be negative
  // for top-down bitmaps; promote to int64_t before negation to avoid UB on INT32_MIN).
  if (buf[0] == 'B' && buf[1] == 'M' && n >= 26) {
    const int64_t bw = le32(18);
    const int64_t bh = le32(22);
    const int64_t abs_bh = bh < 0 ? -bh : bh;
    if (bw > 0 && abs_bh > 0 && abs_bh <= INT32_MAX) {
      *w = static_cast<int>(bw);
      *h = static_cast<int>(abs_bh);
      return true;
    }
    return false;
  }
  // GIF: logical screen size, little-endian u16s.
  if (std::memcmp(buf, "GIF8", 4) == 0 && n >= 10) {
    *w = le16(6);
    *h = le16(8);
    return *w > 0 && *h > 0;
  }
  // WebP: RIFF....WEBP + VP8X (24-bit canvas-1) / VP8L (14-bit packed).
  if (std::memcmp(buf, "RIFF", 4) == 0 && std::memcmp(buf + 8, "WEBP", 4) == 0 &&
      n >= 30) {
    if (std::memcmp(buf + 12, "VP8X", 4) == 0) {
      *w = 1 + (buf[24] | (buf[25] << 8) | (buf[26] << 16));
      *h = 1 + (buf[27] | (buf[28] << 8) | (buf[29] << 16));
      return true;
    }
    if (std::memcmp(buf + 12, "VP8L", 4) == 0 && buf[20] == 0x2F) {
      const uint32_t bits = static_cast<uint32_t>(buf[21]) |
                            (static_cast<uint32_t>(buf[22]) << 8) |
                            (static_cast<uint32_t>(buf[23]) << 16) |
                            (static_cast<uint32_t>(buf[24]) << 24);
      *w = static_cast<int>(bits & 0x3FFF) + 1;
      *h = static_cast<int>((bits >> 14) & 0x3FFF) + 1;
      return true;
    }
    return false;  // lossy VP8: fall back to decoder dims
  }
  // JPEG: walk markers to a Start-Of-Frame (C0/C1/C2) segment.
  if (buf[0] == 0xFF && buf[1] == 0xD8) {
    size_t i = 2;
    while (i + 9 < n) {
      if (buf[i] != 0xFF) {
        return false;
      }
      const unsigned char marker = buf[i + 1];
      if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
        *h = (buf[i + 5] << 8) | buf[i + 6];
        *w = (buf[i + 7] << 8) | buf[i + 8];
        return *w > 0 && *h > 0;
      }
      if (marker == 0xD8 || marker == 0x01 ||
          (marker >= 0xD0 && marker <= 0xD9)) {
        i += 2;  // standalone markers carry no length
        continue;
      }
      const size_t seg = (static_cast<size_t>(buf[i + 2]) << 8) | buf[i + 3];
      if (seg < 2) {
        return false;
      }
      i += 2 + seg;
    }
    return false;
  }
  return false;
}

void EnsureGdiplus() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}

void RegisterPinClass(HINSTANCE instance) {
  if (g_reg) return;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = PinnedImage::WndProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.lpszClassName = kClass;
  RegisterClassExW(&wc);
  g_reg = true;
}
}  // namespace

PinnedImage::PinnedImage() = default;

PinnedImage::~PinnedImage() {
  Destroy();
}

bool PinnedImage::Create(HINSTANCE instance, const std::wstring& path,
                         HWND owner) {
  Destroy();
  alive_ = std::make_shared<bool>(true);
  RegisterPinClass(instance);
  path_ = path;
  owner_ = owner;

  // Pre-decode header probe (AUDIT7 F3): reject decompression bombs
  // before GDI+ allocates the full bitmap. Unprobeable formats are
  // checked against the decoder's dimensions below instead.
  int probe_w = 0;
  int probe_h = 0;
  if (ProbeImageHeaderDims(path, &probe_w, &probe_h) &&
      static_cast<int64_t>(probe_w) * probe_h > kHardRejectPixels) {
    LogLine(L"[pin] rejected oversize image %dx%d: %s", probe_w, probe_h,
            path.c_str());
    return false;
  }

  EnsureGdiplus();
  Gdiplus::Bitmap src(path.c_str());
  if (src.GetLastStatus() != Gdiplus::Ok) {
    return false;
  }
  orig_w_ = static_cast<int>(src.GetWidth());
  orig_h_ = static_cast<int>(src.GetHeight());
  if (orig_w_ <= 0 || orig_h_ <= 0 ||
      static_cast<int64_t>(orig_w_) * orig_h_ > kHardRejectPixels) {
    LogLine(L"[pin] rejected oversize image %dx%d: %s", orig_w_, orig_h_,
            path.c_str());
    return false;
  }
  HBITMAP hbmp = nullptr;
  if (static_cast<int64_t>(orig_w_) * orig_h_ > kMaxPinnedPixels ||
      orig_w_ > kMaxPinnedDim || orig_h_ > kMaxPinnedDim) {
    // Downsample to the resident cap; orig_w_/orig_h_ become the
    // downsampled size so zoom percentages stay honest about the
    // bitmap actually held (the source file is untouched).
    int dw = orig_w_;
    int dh = orig_h_;
    petguard::ClampCanvasDims(&dw, &dh, kMaxPinnedDim, kMaxPinnedPixels);
    Gdiplus::Bitmap scaled(dw, dh, PixelFormat32bppPARGB);
    if (scaled.GetLastStatus() != Gdiplus::Ok) {
      return false;
    }
    {
      Gdiplus::Graphics g(&scaled);
      g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
      g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      g.DrawImage(&src, 0, 0, dw, dh);
    }
    if (scaled.GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hbmp) !=
            Gdiplus::Ok ||
        !hbmp) {
      return false;
    }
    LogLine(L"[pin] downsampled %dx%d -> %dx%d: %s", orig_w_, orig_h_, dw,
            dh, path.c_str());
    orig_w_ = dw;
    orig_h_ = dh;
  } else if (src.GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hbmp) !=
                 Gdiplus::Ok ||
             !hbmp) {
    return false;
  }
  bmp_ = hbmp;

  if (!bmp_ || orig_w_ <= 0 || orig_h_ <= 0) {
    if (bmp_) {
      DeleteObject(bmp_);
      bmp_ = nullptr;
    }
    return false;
  }

  zoom_ = 1.0f;
  alpha_ = 255;

  static int g_stack = 0;
  const int stagger = (g_stack++ % 8) * 28;
  RECT work{};
  POINT cur{};
  HMONITOR mon = GetCursorPos(&cur)
                     ? MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST)
                     : nullptr;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon && GetMonitorInfoW(mon, &mi)) {
    work = mi.rcWork;
  } else {
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  }
  const int sw = (std::max)(320, static_cast<int>(work.right - work.left));
  const int sh = (std::max)(240, static_cast<int>(work.bottom - work.top));
  int init_w = orig_w_;
  int init_h = orig_h_;

  // 若图片大于工作区 80%，初次贴图适度等比缩放到 80% 以免遮挡全屏或任务栏
  if (init_w > sw * 0.8f || init_h > sh * 0.8f) {
    const float scale_w = (sw * 0.8f) / init_w;
    const float scale_h = (sh * 0.8f) / init_h;
    zoom_ = (std::min)(scale_w, scale_h);
    init_w = (std::max)(64, static_cast<int>(orig_w_ * zoom_));
    init_h = (std::max)(64, static_cast<int>(orig_h_ * zoom_));
  }
  const int ix = (std::max)(static_cast<int>(work.left),
                            (std::min)(static_cast<int>(work.left) + (sw - init_w) / 2 + stagger,
                                       static_cast<int>(work.right) - init_w));
  const int iy = (std::max)(static_cast<int>(work.top),
                            (std::min)(static_cast<int>(work.top) + (sh - init_h) / 3 + stagger,
                                       static_cast<int>(work.bottom) - init_h));

  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TOPMOST, kClass, L"贴图",
      WS_POPUP, ix, iy,
      init_w, init_h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    DeleteObject(bmp_);
    bmp_ = nullptr;
    return false;
  }
  ApplyAlpha();
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  return true;
}

void PinnedImage::FreeDoubleBuffer() {
  if (mem_dc_) {
    if (old_mem_bmp_) {
      SelectObject(mem_dc_, old_mem_bmp_);
      old_mem_bmp_ = nullptr;
    }
    DeleteDC(mem_dc_);
    mem_dc_ = nullptr;
  }
  if (mem_bmp_) {
    DeleteObject(mem_bmp_);
    mem_bmp_ = nullptr;
  }
  mem_w_ = 0;
  mem_h_ = 0;
}

void PinnedImage::Destroy() {
  if (hwnd_) {
    HWND h = hwnd_;
    hwnd_ = nullptr;
    DestroyWindow(h);
  }
  FreeDoubleBuffer();
  if (scaled_bmp_) {
    DeleteObject(scaled_bmp_);
    scaled_bmp_ = nullptr;
  }
  cache_w_ = 0;
  cache_h_ = 0;
  if (bmp_) {
    DeleteObject(bmp_);
    bmp_ = nullptr;
  }
  if (owner_ && IsWindow(owner_)) {
    PostMessageW(owner_, kMsgPrunePins, 0, 0);
  }
}

void PinnedImage::ApplyAlpha() {
  if (hwnd_) {
    SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
  }
}

void PinnedImage::Show() {
  if (!hwnd_) {
    return;
  }
  ShowWindow(hwnd_, SW_SHOW);
  SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  SetForegroundWindow(hwnd_);
  SetFocus(hwnd_);
}

void PinnedImage::Zoom(float factor, POINT anchor_screen) {
  if (!hwnd_ || orig_w_ <= 0 || orig_h_ <= 0) return;
  float next_zoom = zoom_ * factor;
  if (next_zoom < 0.15f) next_zoom = 0.15f;
  if (next_zoom > 6.0f) next_zoom = 6.0f;
  if (std::abs(next_zoom - zoom_) < 0.002f) return;

  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int old_w = (std::max)(1, static_cast<int>(rc.right - rc.left));
  const int old_h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

  int new_w = (std::max)(40, static_cast<int>(orig_w_ * next_zoom));
  int new_h = (std::max)(40, static_cast<int>(orig_h_ * next_zoom));
  if (new_w > kMaxPinnedDim || new_h > kMaxPinnedDim) {
    const float cap = (std::min)(static_cast<float>(kMaxPinnedDim) / orig_w_,
                                 static_cast<float>(kMaxPinnedDim) / orig_h_);
    if (cap < next_zoom) {
      next_zoom = cap;
      new_w = (std::max)(40, static_cast<int>(orig_w_ * next_zoom));
      new_h = (std::max)(40, static_cast<int>(orig_h_ * next_zoom));
    }
  }

  // 以鼠标在屏幕上的物理坐标为不动点锚点进行缩放，视觉体验极其平滑自然
  const float rx = static_cast<float>(anchor_screen.x - rc.left) / old_w;
  const float ry = static_cast<float>(anchor_screen.y - rc.top) / old_h;

  const int new_x = anchor_screen.x - static_cast<int>(new_w * rx);
  const int new_y = anchor_screen.y - static_cast<int>(new_h * ry);

  zoom_ = next_zoom;
  SetWindowPos(hwnd_, HWND_TOPMOST, new_x, new_y, new_w, new_h,
               SWP_NOACTIVATE);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void PinnedImage::ResetZoom() {
  if (!hwnd_ || orig_w_ <= 0 || orig_h_ <= 0) return;
  if (zoom_ <= 0.0001f) {
    zoom_ = 1.0f;
  }
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  POINT center{rc.left + (rc.right - rc.left) / 2, rc.top + (rc.bottom - rc.top) / 2};
  const float factor = 1.0f / zoom_;
  Zoom(factor, center);
}

void PinnedImage::SaveAs() {
  wchar_t file[MAX_PATH] = L"贴图_截图.png";
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd_;
  ofn.lpstrFile = file;
  ofn.nMaxFile = MAX_PATH;
  ofn.lpstrFilter = L"PNG 图片\0*.png\0JPEG 图片\0*.jpg;*.jpeg\0BMP 图片\0*.bmp\0";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  ofn.lpstrDefExt = L"png";

  const auto alive = alive_;
  SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  const BOOL ok = GetSaveFileNameW(&ofn);
  if (!alive || !*alive) return;
  if (hwnd_ && IsWindow(hwnd_)) {
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (!ok) return;

  const std::wstring dest = file;
  const size_t dot = dest.find_last_of(L'.');
  std::wstring ext = (dot != std::wstring::npos) ? dest.substr(dot) : L"";
  for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
  const wchar_t* mime = L"image/png";
  if (ext == L".jpg" || ext == L".jpeg") {
    mime = L"image/jpeg";
  } else if (ext == L".bmp") {
    mime = L"image/bmp";
  }

  EnsureGdiplus();
  CLSID clsid{};
  bool saved = false;
  if (GetGdiplusEncoderClsid(mime, &clsid) >= 0 && bmp_) {
    Gdiplus::Bitmap gbmp(bmp_, nullptr);
    saved = gbmp.Save(dest.c_str(), &clsid, nullptr) == Gdiplus::Ok;
  }
  if (!saved && alive && *alive) {
    MistAlert(hwnd_, L"贴图", L"另存失败，请检查路径或磁盘空间。",
              MistMsgTone::Danger);
  }
}

void PinnedImage::RefreshTheme() {
  if (hwnd_ && IsWindow(hwnd_)) {
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
}

void PinnedImage::CopyToClipboard() {
  // Copy the bitmap BEFORE opening/emptying the clipboard, so a failure
  // leaves the previous clipboard content intact; report failure instead
  // of silently keeping stale content (AUDIT2/3 P2 剪贴板先清空).
  HBITMAP copy = bmp_ ? static_cast<HBITMAP>(CopyImage(
                            bmp_, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION))
                      : nullptr;
  bool opened = false;
  for (int i = 0; copy && i < 5 && !opened; ++i) {
    opened = OpenClipboard(hwnd_) != FALSE;
    if (!opened) {
      Sleep(20);
    }
  }
  bool ok = false;
  if (opened) {
    EmptyClipboard();
    ok = SetClipboardData(CF_BITMAP, copy) != nullptr;
    CloseClipboard();
  }
  if (!ok) {
    if (copy) {
      DeleteObject(copy);
    }
    MistAlert(hwnd_, L"贴图",
              L"复制到剪贴板失败（剪贴板可能被其他程序占用）。",
              MistMsgTone::Warn);
  }
}

void PinnedImage::ShowContextMenu(POINT screen) {
  HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING, 1, L"另存为... (Ctrl+S)");
  AppendMenuW(menu, MF_STRING, 2, L"复制图片 (Ctrl+C)");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, 3, L"100% 原始大小 (Ctrl+0)");
  AppendMenuW(menu, MF_STRING, 4, L"放大 (滚轮向上)");
  AppendMenuW(menu, MF_STRING, 5, L"缩小 (滚轮向下)");

  HMENU opa = CreatePopupMenu();
  AppendMenuW(opa, MF_STRING | (alpha_ == 255 ? MF_CHECKED : 0), 10, L"100% (不透明)");
  AppendMenuW(opa, MF_STRING | (alpha_ == 200 ? MF_CHECKED : 0), 11, L"80%");
  AppendMenuW(opa, MF_STRING | (alpha_ == 150 ? MF_CHECKED : 0), 12, L"60%");
  AppendMenuW(opa, MF_STRING | (alpha_ == 100 ? MF_CHECKED : 0), 13, L"40%");
  if (!AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(opa),
                   L"透明度 (Ctrl+滚轮)")) {
    DestroyMenu(opa);
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, 9, L"关闭贴图 (双击 / Esc)");

  const auto alive = alive_;
  SetForegroundWindow(hwnd_);
  const int cmd =
      TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y,
                     0, hwnd_, nullptr);
  DestroyMenu(menu);
  if (!alive || !*alive) {
    return;
  }
  if (hwnd_ && IsWindow(hwnd_)) {
    PostMessageW(hwnd_, WM_NULL, 0, 0);
  }

  if (cmd == 1) {
    SaveAs();
  } else if (cmd == 2) {
    CopyToClipboard();
  } else if (cmd == 3) {
    ResetZoom();
  } else if (cmd == 4) {
    Zoom(1.15f, screen);
  } else if (cmd == 5) {
    Zoom(0.85f, screen);
  } else if (cmd == 10) {
    alpha_ = 255;
    ApplyAlpha();
  } else if (cmd == 11) {
    alpha_ = 200;
    ApplyAlpha();
  } else if (cmd == 12) {
    alpha_ = 150;
    ApplyAlpha();
  } else if (cmd == 13) {
    alpha_ = 100;
    ApplyAlpha();
  } else if (cmd == 9) {
    Destroy();
  }
}

LRESULT CALLBACK PinnedImage::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                      LPARAM lparam) {
  PinnedImage* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<PinnedImage*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<PinnedImage*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT PinnedImage::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd_, &ps);
      Paint(hdc);
      EndPaint(hwnd_, &ps);
      return 0;
    }
    case WM_MOUSEWHEEL: {
      const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
      if (GetKeyState(VK_CONTROL) & 0x8000) {
        // Ctrl + 滚轮：无级调节透明度 (30 ~ 255)，按 delta 比例并累积
        // 高精度滚轮的小步进（整格 120 = ±25，与旧手感一致）。
        const int total = wheel_alpha_rem_ + delta * 25;
        const int step = total / WHEEL_DELTA;
        wheel_alpha_rem_ = total - step * WHEEL_DELTA;
        if (step != 0) {
          int na = static_cast<int>(alpha_) + step;
          if (na < 35) na = 35;
          if (na > 255) na = 255;
          alpha_ = static_cast<BYTE>(na);
          ApplyAlpha();
        }
      } else {
        // 滚轮：自由无级平滑缩放，按 delta 比例（整格 = ×1.12，旧手感；
        // 高精度小 delta 不再整格跳变）。
        POINT pt{};
        GetCursorPos(&pt);
        const float factor = static_cast<float>(
            std::pow(1.12, delta / static_cast<double>(WHEEL_DELTA)));
        Zoom(factor, pt);
      }
      return 0;
    }
    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (InCloseButton(pt)) {
        Destroy();
        return 0;
      }
      dragging_ = true;
      ClientToScreen(hwnd_, &pt);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      drag_offset_ = {pt.x - rc.left, pt.y - rc.top};
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE: {
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd_;
      TrackMouseEvent(&tme);
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const bool hover = InCloseButton(pt);
      if (hover != close_hover_) {
        close_hover_ = hover;
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      if (dragging_ && (wparam & MK_LBUTTON)) {
        POINT cur{};
        GetCursorPos(&cur);
        SetWindowPos(hwnd_, HWND_TOPMOST, cur.x - drag_offset_.x,
                     cur.y - drag_offset_.y, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (close_hover_) {
        close_hover_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONUP:
      dragging_ = false;
      ReleaseCapture();
      return 0;
    case WM_CAPTURECHANGED:
      dragging_ = false;
      return 0;
    case WM_LBUTTONDBLCLK: {
      dragging_ = false;
      ReleaseCapture();
      Destroy();
      return 0;
    }
    case WM_RBUTTONUP: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ClientToScreen(hwnd_, &pt);
      ShowContextMenu(pt);
      return 0;
    }
    case WM_KEYDOWN: {
      if (wparam == VK_ESCAPE || wparam == VK_DELETE) {
        Destroy();
        return 0;
      }
      const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrl && wparam == 'C') {
        CopyToClipboard();
        return 0;
      }
      if (ctrl && wparam == 'S') {
        SaveAs();
        return 0;
      }
      if (ctrl && (wparam == '0' || wparam == VK_NUMPAD0)) {
        ResetZoom();
        return 0;
      }
      break;
    }
    case WM_DESTROY:
      if (alive_) {
        *alive_ = false;
      }
      FreeDoubleBuffer();
      if (scaled_bmp_) {
        DeleteObject(scaled_bmp_);
        scaled_bmp_ = nullptr;
        cache_w_ = cache_h_ = 0;
      }
      if (bmp_) {
        DeleteObject(bmp_);
        bmp_ = nullptr;
      }
      if (owner_ && IsWindow(owner_)) {
        PostMessageW(owner_, kMsgPrunePins, 0, 0);
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

int PinnedImage::GetCloseBtnSize(int* out_margin) const {
  UINT dpi = 96;
  if (hwnd_) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
      using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
      auto fn = reinterpret_cast<GetDpiForWindowFn>(
          GetProcAddress(user32, "GetDpiForWindow"));
      if (fn) {
        dpi = fn(hwnd_);
      }
    }
  }
  if (dpi == 0) dpi = 96;
  if (out_margin) {
    *out_margin = MulDiv(4, static_cast<int>(dpi), 96);
  }
  return MulDiv(24, static_cast<int>(dpi), 96);
}

void PinnedImage::Paint(HDC hdc) {
  if (!bmp_ || orig_w_ <= 0 || orig_h_ <= 0) {
    return;
  }
  RECT client{};
  GetClientRect(hwnd_, &client);
  const int w = client.right - client.left;
  const int h = client.bottom - client.top;
  if (w <= 0 || h <= 0) return;

  EnsureGdiplus();
  if (!scaled_bmp_ || cache_w_ != w || cache_h_ != h) {
    if (scaled_bmp_) {
      DeleteObject(scaled_bmp_);
      scaled_bmp_ = nullptr;
    }
    Gdiplus::Bitmap scaled(w, h, PixelFormat32bppPARGB);
    {
      Gdiplus::Graphics gs(&scaled);
      gs.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      gs.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
      gs.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      Gdiplus::Bitmap gbmp(bmp_, nullptr);
      gs.DrawImage(&gbmp, 0, 0, w, h);
    }
    scaled.GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &scaled_bmp_);
    cache_w_ = w;
    cache_h_ = h;
  }

  // 复用双缓冲 DC 和位图，避免重绘或鼠标滑动关闭按钮时反复申请/销毁 GDI 资源
  if (!mem_dc_ || !mem_bmp_ || mem_w_ != w || mem_h_ != h) {
    FreeDoubleBuffer();
    HDC dc = CreateCompatibleDC(hdc);
    HBITMAP bm = dc ? CreateCompatibleBitmap(hdc, w, h) : nullptr;
    if (dc && bm) {
      mem_dc_ = dc;
      mem_bmp_ = bm;
      old_mem_bmp_ = SelectObject(mem_dc_, mem_bmp_);
      mem_w_ = w;
      mem_h_ = h;
    } else {
      if (bm) DeleteObject(bm);
      if (dc) DeleteDC(dc);
      // 分配失败时直接降级 StretchBlt 到目标 DC，避免黑屏
      HDC src_dc = CreateCompatibleDC(hdc);
      if (src_dc) {
        HGDIOBJ old_src = SelectObject(src_dc, bmp_);
        SetStretchBltMode(hdc, HALFTONE);
        StretchBlt(hdc, 0, 0, w, h, src_dc, 0, 0, orig_w_, orig_h_, SRCCOPY);
        SelectObject(src_dc, old_src);
        DeleteDC(src_dc);
      }
      return;
    }
  }

  if (scaled_bmp_) {
    HDC src_dc = CreateCompatibleDC(hdc);
    if (src_dc) {
      HGDIOBJ old_src = SelectObject(src_dc, scaled_bmp_);
      BitBlt(mem_dc_, 0, 0, w, h, src_dc, 0, 0, SRCCOPY);
      SelectObject(src_dc, old_src);
      DeleteDC(src_dc);
    }
  } else {
    HDC src_dc = CreateCompatibleDC(hdc);
    if (src_dc) {
      HGDIOBJ old_src = SelectObject(src_dc, bmp_);
      SetStretchBltMode(mem_dc_, HALFTONE);
      StretchBlt(mem_dc_, 0, 0, w, h, src_dc, 0, 0, orig_w_, orig_h_, SRCCOPY);
      SelectObject(src_dc, old_src);
      DeleteDC(src_dc);
    }
  }

  {
    Gdiplus::Graphics g(mem_dc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

    // A 精修：边框走主题派生（edge 外圈+accent 内微光），
    // 无预设回退原黑白微光。
    theme_surface::Palette pal;
    const bool themed = theme_surface::CurrentPalette(&pal);
    Gdiplus::Pen outer_pen(
        themed ? Gdiplus::Color(static_cast<BYTE>(pal.edge >> 24),
                                static_cast<BYTE>(pal.edge >> 16),
                                static_cast<BYTE>(pal.edge >> 8),
                                static_cast<BYTE>(pal.edge))
               : Gdiplus::Color(55, 0, 0, 0),
        1.0f);
    g.DrawRectangle(&outer_pen, 0, 0, w - 1, h - 1);
    Gdiplus::Pen inner_pen(
        themed ? Gdiplus::Color(90, GetRValue(pal.accent),
                                GetGValue(pal.accent), GetBValue(pal.accent))
               : Gdiplus::Color(80, 255, 255, 255),
        1.0f);
    g.DrawRectangle(&inner_pen, 1, 1, w - 3, h - 3);

    // 右上角现代悬浮毛玻璃关闭按钮（根据 DPI 动态缩放）
    int margin = 4;
    const int btn_sz = GetCloseBtnSize(&margin);
    const float btn_w = static_cast<float>(btn_sz);
    const float btn_h = static_cast<float>(btn_sz);
    const float bx = static_cast<float>(w - btn_sz - margin);
    const float by = static_cast<float>(margin);

    // 关闭钮平时主题底（bg_mid 半透明+ink ×），hover 语义红（跨主题恒定）。
    Gdiplus::SolidBrush btn_bg(
        close_hover_
            ? Gdiplus::Color(220, 220, 53, 53)
            : (themed ? Gdiplus::Color(205, GetRValue(pal.bg_mid),
                                       GetGValue(pal.bg_mid),
                                       GetBValue(pal.bg_mid))
                      : Gdiplus::Color(140, 15, 23, 42)));
    g.FillEllipse(&btn_bg, bx, by, btn_w, btn_h);
    if (!close_hover_) {
      Gdiplus::Pen btn_edge(
          themed ? Gdiplus::Color(static_cast<BYTE>(pal.edge >> 24),
                                  static_cast<BYTE>(pal.edge >> 16),
                                  static_cast<BYTE>(pal.edge >> 8),
                                  static_cast<BYTE>(pal.edge))
                 : Gdiplus::Color(90, 255, 255, 255),
          1.0f);
      g.DrawEllipse(&btn_edge, bx, by, btn_w, btn_h);
    }

    const float pen_thick = (std::max)(1.4f, btn_w * 0.07f);
    Gdiplus::Pen cross_pen(
        close_hover_ || !themed
            ? Gdiplus::Color(240, 255, 255, 255)
            : Gdiplus::Color(240, GetRValue(pal.ink), GetGValue(pal.ink),
                             GetBValue(pal.ink)),
        pen_thick);
    cross_pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
    const float cx = bx + btn_w * 0.5f;
    const float cy = by + btn_h * 0.5f;
    const float s = btn_w * 0.20f;
    g.DrawLine(&cross_pen, cx - s, cy - s, cx + s, cy + s);
    g.DrawLine(&cross_pen, cx + s, cy - s, cx - s, cy + s);
  }

  BitBlt(hdc, 0, 0, w, h, mem_dc_, 0, 0, SRCCOPY);
}

bool PinnedImage::InCloseButton(POINT client) const {
  if (!hwnd_) return false;
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int w = rc.right - rc.left;
  int margin = 4;
  const int btn_sz = GetCloseBtnSize(&margin);
  const int bx = w - btn_sz - margin;
  const int by = margin;
  return client.x >= bx && client.x <= bx + btn_sz &&
         client.y >= by && client.y <= by + btn_sz;
}
