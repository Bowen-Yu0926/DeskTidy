#include "capture_overlay.h"
#include "gdiplus_encoder.h"

#include "display_geom.h"
#include "i18n.h"
#include "log.h"
#include "mist_msg.h"
#include "paths_util.h"
#include "theme_surface.h"
#include "toast.h"

#include <ShlObj.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")

namespace {
constexpr wchar_t kClass[] = L"DeskTidyNativeCapture";
constexpr wchar_t kTbClass[] = L"DeskTidyNativeCaptureTb";
constexpr wchar_t kTipClass[] = L"DeskTidyNativeCaptureTip";
bool g_reg = false;
bool g_tb_reg = false;
bool g_tip_reg = false;

// WeChat / Snipaste parity: Esc must cancel even when toolbar stole focus or
// the overlay lost keyboard focus after ReleaseCapture.
CaptureOverlay* g_active_capture = nullptr;
HHOOK g_capture_esc_hook = nullptr;

LRESULT CALLBACK CaptureEscHookProc(int code, WPARAM wparam, LPARAM lparam) {
  if (code == HC_ACTION &&
      (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) && g_active_capture) {
    const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
    if (kb && kb->vkCode == VK_ESCAPE) {
      // 文字标注编辑框激活时放行 Esc，让中文输入法（IME）优先取消候选词，
      // 非组合态再由 TextEditProc 自身关闭编辑框。
      if (g_active_capture->HasInlineText()) {
        return CallNextHookEx(g_capture_esc_hook, code, wparam, lparam);
      }
      HWND target = g_active_capture->Hwnd();
      if (target && IsWindow(target)) {
        PostMessageW(target, WM_KEYDOWN, VK_ESCAPE, 0);
        return 1;  // swallow — overlay owns Esc while capturing
      }
    }
  }
  return CallNextHookEx(g_capture_esc_hook, code, wparam, lparam);
}

void InstallCaptureEscHook(CaptureOverlay* self) {
  g_active_capture = self;
  if (!g_capture_esc_hook) {
    g_capture_esc_hook =
        SetWindowsHookExW(WH_KEYBOARD_LL, CaptureEscHookProc, nullptr, 0);
  }
}

void UninstallCaptureEscHook(CaptureOverlay* self) {
  if (g_active_capture == self) {
    g_active_capture = nullptr;
  }
  if (g_capture_esc_hook && !g_active_capture) {
    UnhookWindowsHookEx(g_capture_esc_hook);
    g_capture_esc_hook = nullptr;
  }
}

constexpr COLORREF kColors[] = {
    RGB(250, 81, 81),   // red
    RGB(250, 157, 59),  // orange
    RGB(20, 133, 238),  // blue
    RGB(7, 193, 96),    // green
    RGB(25, 25, 25),    // black
    RGB(255, 255, 255), // white
};
constexpr int kWidths[] = {2, 4, 7};
constexpr int kHandle = 8;
constexpr int kMinSel = 8;
constexpr int kEdgeHit = 6;

enum TbId {
  TbRect = 1,
  TbEllipse,
  TbArrow,
  TbBrush,
  TbMosaic,
  TbText,
  TbUndo,
  TbColor,
  TbWidth,
  TbCopy,
  TbSave,
  TbCancel,
  TbCount = TbCancel
};

// WeChat-style toolbar metrics @96 DPI (larger hit targets + glyphs).
constexpr int kTbBtn96 = 40;
constexpr int kTbPad96 = 8;
constexpr int kTbGap96 = 4;
constexpr int kTbSep96 = 8;
constexpr int kTbIconStroke96 = 2;
constexpr int kTbTipFont96 = 13;

// Toolbar metrics follow the DPI of the monitor the selection is on, not the
// primary monitor's: the overlay spans the whole virtual screen, so on a 150 %
// secondary display the buttons were drawn at two-thirds their intended size.
int g_tb_dpi = 0;

int TbDpi() {
  if (g_tb_dpi > 0) {
    return g_tb_dpi;
  }
  const int d = SystemDpi();
  return d > 0 ? d : 96;
}

int TbSx(int px96) { return MulDiv(px96, TbDpi(), 96); }
int TbBtn() { return TbSx(kTbBtn96); }
int TbPad() { return TbSx(kTbPad96); }
int TbGap() { return TbSx(kTbGap96); }
int TbSep() { return TbSx(kTbSep96); }

LRESULT CALLBACK CaptureTipProc(HWND hwnd, UINT msg, WPARAM wparam,
                                LPARAM lparam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      theme_surface::Palette pal;
      const bool themed = theme_surface::CurrentPalette(&pal);
      HBRUSH bg = CreateSolidBrush(themed ? pal.bg_mid : RGB(45, 45, 45));
      FillRect(hdc, &rc, bg);
      DeleteObject(bg);
      wchar_t text[64]{};
      GetWindowTextW(hwnd, text, 64);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, themed ? pal.ink : RGB(255, 255, 255));
      HFONT tip_font = CreateFontW(
          -TbSx(kTbTipFont96), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
      HGDIOBJ oldf = SelectObject(hdc, tip_font);
      DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
      SelectObject(hdc, oldf);
      DeleteObject(tip_font);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

struct GdiOnce {
  ULONG_PTR token = 0;
  GdiOnce() {
    Gdiplus::GdiplusStartupInput in;
    Gdiplus::GdiplusStartup(&token, &in, nullptr);
  }
};
GdiOnce& Gdi() {
  static GdiOnce g;
  return g;
}

bool IsCloaked(HWND hwnd) {
  BOOL cloaked = FALSE;
  HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                     sizeof(cloaked));
  return SUCCEEDED(hr) && cloaked;
}

bool GetVisibleFrame(HWND hwnd, RECT* out) {
  if (!hwnd || !out) {
    return false;
  }
  // Top-level: DWM visible frame (excludes drop shadow). Children: GetWindowRect.
  HWND root = GetAncestor(hwnd, GA_ROOT);
  if (hwnd == root) {
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, out,
                                       sizeof(*out));
    if (SUCCEEDED(hr) && out->right > out->left && out->bottom > out->top) {
      return true;
    }
  }
  return GetWindowRect(hwnd, out) != FALSE;
}

bool IsDesktopShell(HWND hwnd) {
  wchar_t cls[64] = {};
  if (!GetClassNameW(hwnd, cls, 64)) {
    return false;
  }
  return _wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
         _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
         _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
         _wcsicmp(cls, L"NotifyIconOverflowWindow") == 0;
}

bool RectEqual(const RECT& a, const RECT& b) {
  return a.left == b.left && a.top == b.top && a.right == b.right &&
         a.bottom == b.bottom;
}

void InflatePaintRect(RECT* r) {
  if (!r) {
    return;
  }
  // 覆盖选框、8 方向拖拽手柄及上方/内部尺寸标签（即使选区很窄也不留残影）。
  // 尺寸徽标字号/内边距随 DPI 缩放，脏矩形扩边必须同口径，
  // 否则 175%+ 徽标超出脏区残影/截断。
  const int pad = TbSx(12);
  InflateRect(r, pad, pad);
  r->top -= TbSx(36);
  if (r->right < r->left + TbSx(190)) {
    r->right = r->left + TbSx(190);
  }
  if (r->left > r->right - TbSx(190)) {
    r->left = r->right - TbSx(190);
  }
  if (r->bottom < r->top + TbSx(80)) {
    r->bottom = r->top + TbSx(80);
  }
}

HWND DeepestVisibleChild(HWND root, POINT screen) {
  if (!root) {
    return nullptr;
  }
  HWND cur = root;
  POINT pt = screen;
  ScreenToClient(cur, &pt);
  for (int guard = 0; guard < 32; ++guard) {
    HWND child = ChildWindowFromPointEx(
        cur, pt, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
    if (!child || child == cur) {
      break;
    }
    MapWindowPoints(cur, child, &pt, 1);
    cur = child;
  }
  return cur;
}

HWND PickHighlightWindow(HWND leaf) {
  if (!leaf) {
    return nullptr;
  }
  HWND root = GetAncestor(leaf, GA_ROOT);
  HWND cur = leaf;
  // Prefer the deepest window with a usable size (WeChat control snap). Walk
  // up past tiny chrome fragments.
  while (cur) {
    RECT r{};
    if (GetVisibleFrame(cur, &r)) {
      const int w = r.right - r.left;
      const int h = r.bottom - r.top;
      if (w >= 20 && h >= 16) {
        return cur;
      }
    }
    if (cur == root) {
      break;
    }
    HWND parent = GetParent(cur);
    if (!parent) {
      break;
    }
    cur = parent;
  }
  return root ? root : leaf;
}

// Returns false on any failure WITHOUT having emptied the clipboard first:
// the HGLOBAL is allocated and filled before Open/EmptyClipboard, so an
// allocation or lock failure leaves the user's previous clipboard intact
// (AUDIT2/3 P2 剪贴板失败静默且先清空). Caller surfaces the failure.
bool CopyBitmapToClipboardDib(HBITMAP bmp) {
  if (!bmp) {
    return false;
  }
  BITMAP bm{};
  if (!GetObjectW(bmp, sizeof(bm), &bm) || bm.bmWidth <= 0 ||
      bm.bmHeight <= 0) {
    return false;
  }
  const int width = bm.bmWidth;
  const int height = bm.bmHeight;
  const int bpp = 32;
  const int stride = ((width * bpp + 31) / 32) * 4;
  const DWORD img_size = static_cast<DWORD>(stride) * height;

  BITMAPINFOHEADER bi{};
  bi.biSize = sizeof(bi);
  bi.biWidth = width;
  bi.biHeight = height;
  bi.biPlanes = 1;
  bi.biBitCount = static_cast<WORD>(bpp);
  bi.biCompression = BI_RGB;
  bi.biSizeImage = img_size;

  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  std::vector<BYTE> bits(img_size);
  const int got =
      GetDIBits(screen, bmp, 0, height, bits.data(),
                reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);
  ReleaseDC(nullptr, screen);
  if (!got) {
    return false;
  }
  // Allocate + fill BEFORE touching the clipboard.
  const DWORD total = sizeof(bi) + img_size;
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, total);
  if (!h) {
    return false;
  }
  void* dst = GlobalLock(h);
  if (!dst) {
    GlobalFree(h);
    return false;
  }
  memcpy(dst, &bi, sizeof(bi));
  memcpy(reinterpret_cast<BYTE*>(dst) + sizeof(bi), bits.data(), img_size);
  GlobalUnlock(h);
  // Another app may hold the clipboard briefly; retry instead of failing
  // the whole copy on first contention.
  bool opened = false;
  for (int i = 0; i < 5 && !opened; ++i) {
    opened = OpenClipboard(nullptr) != FALSE;
    if (!opened) {
      Sleep(20);
    }
  }
  if (!opened) {
    GlobalFree(h);
    return false;
  }
  EmptyClipboard();
  // Once SetClipboardData succeeds the system owns the HGLOBAL; on failure
  // nobody frees it, so free it here.
  const bool ok = SetClipboardData(CF_DIB, h) != nullptr;
  if (!ok) {
    GlobalFree(h);
  }
  CloseClipboard();
  return ok;
}

bool SaveBitmapToFile(HBITMAP bmp, const std::wstring& path) {
  if (!bmp || path.empty()) {
    return false;
  }
  const size_t dot = path.find_last_of(L'.');
  std::wstring ext = (dot != std::wstring::npos) ? path.substr(dot) : L"";
  for (auto& c : ext) {
    c = static_cast<wchar_t>(towlower(c));
  }
  const wchar_t* mime = L"image/png";
  if (ext == L".jpg" || ext == L".jpeg" || ext == L".jfif") {
    mime = L"image/jpeg";
  } else if (ext == L".bmp") {
    mime = L"image/bmp";
  }
  CLSID clsid{};
  if (GetGdiplusEncoderClsid(mime, &clsid) < 0) {
    return false;
  }
  Gdiplus::Bitmap bitmap(bmp, nullptr);
  if (mime == std::wstring(L"image/jpeg")) {
    Gdiplus::EncoderParameters params;
    params.Count = 1;
    params.Parameter[0].Guid = Gdiplus::EncoderQuality;
    params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    params.Parameter[0].NumberOfValues = 1;
    LONG quality = 85;
    params.Parameter[0].Value = &quality;
    return bitmap.Save(path.c_str(), &clsid, &params) == Gdiplus::Ok;
  }
  return bitmap.Save(path.c_str(), &clsid, nullptr) == Gdiplus::Ok;
}

std::wstring ShowSaveAsDialog(HWND owner) {
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t name[64];
  swprintf_s(name, L"截图_%04d%02d%02d_%02d%02d%02d.png", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  wchar_t file[MAX_PATH] = {};
  wcscpy_s(file, name);
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = owner;
  ofn.lpstrFile = file;
  ofn.nMaxFile = MAX_PATH;
  ofn.lpstrFilter = L"PNG 图片\0*.png\0JPEG 图片\0*.jpg;*.jpeg;*.jfif\0位图\0*.bmp\0";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  ofn.lpstrDefExt = L"png";
  if (GetSaveFileNameW(&ofn)) {
    return file;
  }
  return {};
}

void DimRegion(HDC hdc, HRGN dim, int cw, int ch) {
  if (!dim) {
    return;
  }
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = 1;
  bi.bmiHeader.biHeight = 1;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC mem = CreateCompatibleDC(hdc);
  HBITMAP bmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!mem || !bmp || !bits) {
    if (bmp) {
      DeleteObject(bmp);
    }
    if (mem) {
      DeleteDC(mem);
    }
    return;
  }
  *static_cast<DWORD*>(bits) = 0xFF000000;
  HGDIOBJ old = SelectObject(mem, bmp);
  SelectClipRgn(hdc, dim);
  BLENDFUNCTION bf{};
  bf.BlendOp = AC_SRC_OVER;
  bf.SourceConstantAlpha = 120;
  bf.AlphaFormat = 0;
  AlphaBlend(hdc, 0, 0, cw, ch, mem, 0, 0, 1, 1, bf);
  SelectClipRgn(hdc, nullptr);
  SelectObject(mem, old);
  DeleteObject(bmp);
  DeleteDC(mem);
}

RECT TbButtonRect(int id) {
  // WeChat order: tools | undo color width | ✓ save ✕
  const int order[] = {TbRect,  TbEllipse, TbArrow, TbBrush, TbMosaic,
                       TbText,  TbUndo,    TbColor, TbWidth, TbCopy,
                       TbSave,  TbCancel};
  int slot = 0;
  for (int i = 0; i < 12; ++i) {
    if (order[i] == id) {
      slot = i;
      break;
    }
  }
  const int btn = TbBtn();
  const int pad = TbPad();
  const int gap = TbGap();
  const int sep = TbSep();
  int x = pad + slot * (btn + gap);
  if (slot >= 6) {
    x += sep;
  }
  if (slot >= 9) {
    x += sep;
  }
  return {x, pad, x + btn, pad + btn};
}

int ToolbarWidth() {
  RECT last = TbButtonRect(TbCancel);
  return last.right + TbPad();
}

int ToolbarHeight() { return TbPad() * 2 + TbBtn(); }

Gdiplus::Color GpColor(COLORREF c, BYTE a = 255) {
  return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
}

std::wstring TbTipText(int id) {
  switch (id) {
    case TbRect: return Tr("cap_tip_rect");
    case TbEllipse: return Tr("cap_tip_ellipse");
    case TbArrow: return Tr("cap_tip_arrow");
    case TbBrush: return Tr("cap_tip_brush");
    case TbMosaic: return Tr("cap_tip_mosaic");
    case TbText: return Tr("cap_tip_text");
    case TbUndo: return Tr("cap_tip_undo");
    case TbColor: return Tr("cap_tip_color");
    case TbWidth: return Tr("cap_tip_width");
    case TbCopy: return Tr("cap_tip_done");
    case TbSave: return Tr("cap_tip_save_as");
    case TbCancel: return Tr("cap_tip_exit");
    default: return L"";
  }
}

namespace {
// Text glyphs ("A" / stroke width) are drawn on every toolbar repaint (each
// hover move). Cache the two fonts per cell size instead of rebuilding a
// FontFamily + Font per button per frame.
struct TbGlyphFontCache {
  float cell = -1.f;
  Gdiplus::FontFamily* fam = nullptr;
  Gdiplus::Font* a = nullptr;
  Gdiplus::Font* width = nullptr;
};
TbGlyphFontCache& TbGlyphFonts(float cell) {
  static TbGlyphFontCache cache;
  if (cache.fam && cache.cell == cell) {
    return cache;
  }
  delete cache.a;
  delete cache.width;
  delete cache.fam;
  cache.fam = new Gdiplus::FontFamily(L"Segoe UI");
  const Gdiplus::FontFamily* face = cache.fam->IsAvailable()
                                        ? cache.fam
                                        : Gdiplus::FontFamily::GenericSansSerif();
  cache.a = new Gdiplus::Font(face, cell * 0.42f, Gdiplus::FontStyleBold,
                              Gdiplus::UnitPixel);
  cache.width = new Gdiplus::Font(face, cell * 0.38f, Gdiplus::FontStyleBold,
                                  Gdiplus::UnitPixel);
  cache.cell = cell;
  return cache;
}
}  // namespace

void DrawTbGlyph(Gdiplus::Graphics& g, int id, const RECT& r, bool active,
                 COLORREF swatch, int width_value, bool disabled = false,
                 bool filled = false) {
  const Gdiplus::REAL cx =
      static_cast<Gdiplus::REAL>(r.left + r.right) * 0.5f;
  const Gdiplus::REAL cy =
      static_cast<Gdiplus::REAL>(r.top + r.bottom) * 0.5f;
  const Gdiplus::REAL cell =
      static_cast<Gdiplus::REAL>((std::min)(r.right - r.left, r.bottom - r.top));
  // WeChat icons fill ~55% of the cell (was ~unicode 11px in 32px → too small).
  const Gdiplus::REAL s = cell * 0.28f;
  const Gdiplus::REAL stroke =
      static_cast<Gdiplus::REAL>((std::max)(2, TbSx(kTbIconStroke96)));
  // A 精修：选中工具/完成钮 accent 填充，字形走 on_accent；
  // 禁用（无标注撤销）muted 低 alpha；其余 ink（标注色板本身不染）。
  theme_surface::Palette pal;
  const bool themed = theme_surface::CurrentPalette(&pal);
  auto gp = [](COLORREF c, BYTE a = 255) {
    return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
  };
  const Gdiplus::Color ink =
      disabled ? (themed ? gp(pal.muted, 110)
                         : Gdiplus::Color(110, 120, 120, 120))
      : filled ? (themed ? gp(pal.on_accent)
                         : Gdiplus::Color(255, 255, 255, 255))
      : active ? (themed ? gp(pal.accent) : Gdiplus::Color(255, 7, 193, 96))
               : (themed ? gp(pal.ink) : Gdiplus::Color(255, 45, 45, 45));
  Gdiplus::Pen pen(ink, stroke);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                 Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush br(ink);

  switch (id) {
    case TbRect:
      g.DrawRectangle(&pen, cx - s, cy - s * 0.75f, s * 2.f, s * 1.5f);
      break;
    case TbEllipse:
      g.DrawEllipse(&pen, cx - s, cy - s * 0.75f, s * 2.f, s * 1.5f);
      break;
    case TbArrow: {
      g.DrawLine(&pen, cx - s, cy + s * 0.55f, cx + s * 0.35f, cy - s * 0.55f);
      Gdiplus::PointF head[3] = {
          {cx + s, cy - s * 0.75f},
          {cx + s * 0.15f, cy - s * 0.55f},
          {cx + s * 0.55f, cy - s * 0.05f},
      };
      g.FillPolygon(&br, head, 3);
      break;
    }
    case TbBrush: {
      // Pen tip + barrel (WeChat-like).
      g.DrawLine(&pen, cx - s * 0.75f, cy + s * 0.75f, cx + s * 0.35f,
                 cy - s * 0.45f);
      Gdiplus::PointF tip[3] = {
          {cx + s * 0.85f, cy - s * 0.85f},
          {cx + s * 0.15f, cy - s * 0.55f},
          {cx + s * 0.55f, cy - s * 0.15f},
      };
      g.FillPolygon(&br, tip, 3);
      break;
    }
    case TbMosaic: {
      const Gdiplus::REAL step = s * 0.7f;
      for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
          if ((row + col) & 1) {
            continue;
          }
          g.FillRectangle(&br, cx - s + col * step, cy - s + row * step,
                          step * 0.85f, step * 0.85f);
        }
      }
      break;
    }
    case TbText: {
      const Gdiplus::Font* font = TbGlyphFonts(cell).a;
      Gdiplus::StringFormat fmt;
      fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
      fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      Gdiplus::RectF box(static_cast<Gdiplus::REAL>(r.left),
                         static_cast<Gdiplus::REAL>(r.top),
                         static_cast<Gdiplus::REAL>(r.right - r.left),
                         static_cast<Gdiplus::REAL>(r.bottom - r.top));
      g.DrawString(L"A", -1, font, box, &fmt, &br);
      break;
    }
    case TbUndo: {
      Gdiplus::REAL rad = s * 0.95f;
      g.DrawArc(&pen, cx - rad, cy - rad * 0.85f, rad * 2.f, rad * 2.f, 210.f,
                240.f);
      Gdiplus::PointF arrow[3] = {
          {cx - rad * 0.95f, cy - rad * 0.15f},
          {cx - rad * 0.25f, cy - rad * 0.85f},
          {cx - rad * 0.15f, cy - rad * 0.05f},
      };
      g.FillPolygon(&br, arrow, 3);
      break;
    }
    case TbColor: {
      // 当前色所见即所得：色点+双环（内环底色间隔、外环 ink），
      // 黑/白在同色工具条上也分得清；点击仍循环切换（A 案不展开色板）。
      const Gdiplus::REAL d = s * 1.5f;
      Gdiplus::SolidBrush fill(GpColor(swatch));
      g.FillEllipse(&fill, cx - d * 0.5f, cy - d * 0.5f, d, d);
      Gdiplus::Pen gap(themed ? gp(pal.bg_mid)
                              : Gdiplus::Color(255, 250, 250, 250),
                       2.f);
      g.DrawEllipse(&gap, cx - d * 0.5f - 1.5f, cy - d * 0.5f - 1.5f,
                    d + 3.f, d + 3.f);
      Gdiplus::Pen ring(themed ? gp(pal.ink, 200)
                               : Gdiplus::Color(200, 90, 90, 90),
                        1.6f);
      g.DrawEllipse(&ring, cx - d * 0.5f - 3.5f, cy - d * 0.5f - 3.5f,
                    d + 7.f, d + 7.f);
      break;
    }
    case TbWidth: {
      // 线宽预览代替数字：横线粗细即当前标注粗细（按 DPI 缩放，
      // 上限钳在格内），颜色用当前标注色，所见即所得。
      const Gdiplus::REAL lw = (std::min)(
          cell * 0.30f,
          static_cast<Gdiplus::REAL>((std::max)(2, TbSx(width_value))));
      Gdiplus::Pen line(GpColor(swatch), lw);
      line.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                      Gdiplus::DashCapRound);
      g.DrawLine(&line, cx - s * 0.95f, cy, cx + s * 0.95f, cy);
      break;
    }
    case TbCopy: {
      Gdiplus::PointF chk[3] = {{cx - s * 0.85f, cy},
                                {cx - s * 0.15f, cy + s * 0.7f},
                                {cx + s * 0.95f, cy - s * 0.75f}};
      g.DrawLines(&pen, chk, 3);
      break;
    }
    case TbSave: {
      // Floppy / save glyph.
      g.DrawRectangle(&pen, cx - s, cy - s, s * 2.f, s * 2.f);
      g.FillRectangle(&br, cx - s * 0.55f, cy - s, s * 1.1f, s * 0.7f);
      Gdiplus::SolidBrush hole(
          themed ? Gdiplus::Color(255, GetRValue(pal.bg_mid),
                                  GetGValue(pal.bg_mid),
                                  GetBValue(pal.bg_mid))
                 : Gdiplus::Color(255, 245, 245, 245));
      g.FillRectangle(&hole, cx - s * 0.55f, cy + s * 0.15f, s * 1.1f, s * 0.7f);
      break;
    }
    case TbCancel: {
      g.DrawLine(&pen, cx - s * 0.75f, cy - s * 0.75f, cx + s * 0.75f,
                 cy + s * 0.75f);
      g.DrawLine(&pen, cx + s * 0.75f, cy - s * 0.75f, cx - s * 0.75f,
                 cy + s * 0.75f);
      break;
    }
    default:
      break;
  }
}

}  // namespace

bool CaptureOverlay::BuildDimmedBackground() {
  if (dim_bmp_) {
    DeleteObject(dim_bmp_);
    dim_bmp_ = nullptr;
  }
  if (!bkg_bmp_ || bkg_w_ <= 0 || bkg_h_ <= 0) {
    return false;
  }
  HDC screen = GetDC(nullptr);
  HDC src = CreateCompatibleDC(screen);
  HDC dst = CreateCompatibleDC(screen);
  HBITMAP dim = CreateCompatibleBitmap(screen, bkg_w_, bkg_h_);
  if (!src || !dst || !dim) {
    if (dim) {
      DeleteObject(dim);
    }
    if (src) {
      DeleteDC(src);
    }
    if (dst) {
      DeleteDC(dst);
    }
    ReleaseDC(nullptr, screen);
    return false;
  }
  HGDIOBJ os = SelectObject(src, bkg_bmp_);
  HGDIOBJ od = SelectObject(dst, dim);
  BitBlt(dst, 0, 0, bkg_w_, bkg_h_, src, 0, 0, SRCCOPY);
  // One-shot full dim — hover paints reuse this instead of AlphaBlend every move.
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = 1;
  bi.bmiHeader.biHeight = 1;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC pixel_dc = CreateCompatibleDC(screen);
  HBITMAP pixel =
      CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (pixel_dc && pixel && bits) {
    *static_cast<DWORD*>(bits) = 0xFF000000;
    HGDIOBJ op = SelectObject(pixel_dc, pixel);
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 120;
    bf.AlphaFormat = 0;
    AlphaBlend(dst, 0, 0, bkg_w_, bkg_h_, pixel_dc, 0, 0, 1, 1, bf);
    SelectObject(pixel_dc, op);
  }
  if (pixel) {
    DeleteObject(pixel);
  }
  if (pixel_dc) {
    DeleteDC(pixel_dc);
  }
  SelectObject(src, os);
  SelectObject(dst, od);
  DeleteDC(src);
  DeleteDC(dst);
  ReleaseDC(nullptr, screen);
  dim_bmp_ = dim;
  return true;
}

bool CaptureOverlay::FreezeVirtualDesktop() {
  ReleaseFrozenFrame();
  const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (width <= 0 || height <= 0) {
    return false;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP bmp = CreateCompatibleBitmap(screen, width, height);
  if (!mem || !bmp) {
    // GDI object exhaustion (huge virtual desktop / leaked handles
    // elsewhere): fail cleanly instead of SelectObject-ing nulls and
    // BitBlt-ing into the void (AUDIT7 F3).
    if (bmp) {
      DeleteObject(bmp);
    }
    if (mem) {
      DeleteDC(mem);
    }
    ReleaseDC(nullptr, screen);
    LogLineA("[capture] freeze: CreateCompatibleDC/Bitmap failed %dx%d",
             width, height);
    return false;
  }
  HGDIOBJ old = SelectObject(mem, bmp);
  const BOOL ok = BitBlt(mem, 0, 0, width, height, screen, left, top, SRCCOPY);
  SelectObject(mem, old);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  if (!ok) {
    DeleteObject(bmp);
    LogLineA("[capture] freeze: BitBlt failed err=%lu",
             static_cast<unsigned long>(GetLastError()));
    return false;
  }
  bkg_bmp_ = bmp;
  bkg_w_ = width;
  bkg_h_ = height;
  BuildDimmedBackground();
  return true;
}

void CaptureOverlay::ReleaseFrozenFrame() {
  if (back_dc_) {
    if (back_old_) {
      SelectObject(back_dc_, back_old_);
      back_old_ = nullptr;
    }
    DeleteDC(back_dc_);
    back_dc_ = nullptr;
  }
  if (src_dc_) {
    DeleteDC(src_dc_);
    src_dc_ = nullptr;
  }
  if (bkg_bmp_) {
    DeleteObject(bkg_bmp_);
    bkg_bmp_ = nullptr;
  }
  if (dim_bmp_) {
    DeleteObject(dim_bmp_);
    dim_bmp_ = nullptr;
  }
  if (back_bmp_) {
    DeleteObject(back_bmp_);
    back_bmp_ = nullptr;
  }
  bkg_w_ = bkg_h_ = 0;
  back_w_ = back_h_ = 0;
  cached_wins_.clear();
  cached_client_rects_.clear();
}

HBITMAP CaptureOverlay::CropSelectionBitmap(const RECT& sel) const {
  if (!bkg_bmp_ || bkg_w_ <= 0 || bkg_h_ <= 0) {
    return nullptr;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int cw = (rc.right - rc.left) > 0 ? (rc.right - rc.left) : bkg_w_;
  const int ch = (rc.bottom - rc.top) > 0 ? (rc.bottom - rc.top) : bkg_h_;
  const double sx = static_cast<double>(bkg_w_) / cw;
  const double sy = static_cast<double>(bkg_h_) / ch;
  int fx = static_cast<int>(std::lround(sel.left * sx));
  int fy = static_cast<int>(std::lround(sel.top * sy));
  int fw = static_cast<int>(std::lround((sel.right - sel.left) * sx));
  int fh = static_cast<int>(std::lround((sel.bottom - sel.top) * sy));
  if (fx < 0) {
    fw += fx;
    fx = 0;
  }
  if (fy < 0) {
    fh += fy;
    fy = 0;
  }
  if (fx + fw > bkg_w_) {
    fw = bkg_w_ - fx;
  }
  if (fy + fh > bkg_h_) {
    fh = bkg_h_ - fy;
  }
  if (fw < 1 || fh < 1) {
    return nullptr;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return nullptr;
  }
  HDC src = CreateCompatibleDC(screen);
  HDC dst = CreateCompatibleDC(screen);
  HBITMAP out = (src && dst) ? CreateCompatibleBitmap(screen, fw, fh) : nullptr;
  if (src && dst && out) {
    HGDIOBJ os = SelectObject(src, bkg_bmp_);
    HGDIOBJ od = SelectObject(dst, out);
    BitBlt(dst, 0, 0, fw, fh, src, fx, fy, SRCCOPY);
    SelectObject(src, os);
    SelectObject(dst, od);
  }
  if (src) DeleteDC(src);
  if (dst) DeleteDC(dst);
  ReleaseDC(nullptr, screen);
  return out;
}

COLORREF CaptureOverlay::SampleFrozen(HDC mem, int client_x, int client_y) const {
  if (!mem || !bkg_bmp_ || bkg_w_ <= 0) {
    return RGB(128, 128, 128);
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int cw = (std::max)(1, static_cast<int>(rc.right - rc.left));
  const int ch = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
  const int fx = client_x * bkg_w_ / cw;
  const int fy = client_y * bkg_h_ / ch;
  const COLORREF c = GetPixel(mem, fx, fy);
  return c == CLR_INVALID ? RGB(128, 128, 128) : c;
}

void CaptureOverlay::RequestRepaint() {
  if (hwnd_) {
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
}

void CaptureOverlay::RequestRepaintRects(const RECT* a, const RECT* b) {
  if (!hwnd_) {
    return;
  }
  RECT u{};
  bool have = false;
  if (a && a->right > a->left && a->bottom > a->top) {
    u = *a;
    InflatePaintRect(&u);
    have = true;
  }
  if (b && b->right > b->left && b->bottom > b->top) {
    RECT bb = *b;
    InflatePaintRect(&bb);
    if (have) {
      UnionRect(&u, &u, &bb);
    } else {
      u = bb;
      have = true;
    }
  }
  if (!have) {
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  InvalidateRect(hwnd_, &u, FALSE);
}

void CaptureOverlay::SnapshotWindowTargets() {
  cached_wins_.clear();
  cached_client_rects_.clear();
  // 冻结桌面时一次性采集可见顶层窗口及 DWM 可见外框，避免鼠标每移动 1px
  // 都在 WM_MOUSEMOVE 中全量 EnumWindows + 上百次跨进程 DwmGetWindowAttribute IPC。
  struct Pack {
    HWND skip1;
    HWND skip2;
    int vw;
    int vh;
    std::vector<CachedTopWin>* out;
  } pack{hwnd_, toolbar_, GetSystemMetrics(SM_CXVIRTUALSCREEN),
         GetSystemMetrics(SM_CYVIRTUALSCREEN), &cached_wins_};

  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* p = reinterpret_cast<Pack*>(lp);
        if (hwnd == p->skip1 || hwnd == p->skip2 || !IsWindowVisible(hwnd) ||
            IsIconic(hwnd)) {
          return TRUE;
        }
        if (IsCloaked(hwnd) || IsDesktopShell(hwnd)) {
          return TRUE;
        }
        LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
        if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) {
          return TRUE;
        }
        if (ex & WS_EX_TRANSPARENT) {
          return TRUE;
        }
        RECT r{};
        if (!GetVisibleFrame(hwnd, &r)) {
          return TRUE;
        }
        // Full-screen invisible click-through shells (no caption, no frame).
        LONG style = GetWindowLongW(hwnd, GWL_STYLE);
        if (!(style & WS_CAPTION) && (ex & WS_EX_NOACTIVATE) &&
            (ex & WS_EX_LAYERED)) {
          if ((r.right - r.left) >= p->vw - 2 &&
              (r.bottom - r.top) >= p->vh - 2) {
            return TRUE;
          }
        }
        p->out->push_back(CachedTopWin{hwnd, r});
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&pack));
}

HWND CaptureOverlay::HitCaptureTarget(POINT screen) const {
  HWND best = nullptr;
  for (const auto& w : cached_wins_) {
    if (screen.x >= w.screen_rect.left && screen.x < w.screen_rect.right &&
        screen.y >= w.screen_rect.top && screen.y < w.screen_rect.bottom) {
      best = w.hwnd;
      break;
    }
  }
  if (!best) {
    return nullptr;
  }
  HWND leaf = DeepestVisibleChild(best, screen);
  return PickHighlightWindow(leaf ? leaf : best);
}

bool CaptureOverlay::ClientRectOfWindow(HWND target, RECT* out_client) const {
  if (!target || !out_client || !hwnd_) {
    return false;
  }
  auto it = cached_client_rects_.find(target);
  if (it != cached_client_rects_.end()) {
    *out_client = it->second;
    return out_client->right > out_client->left &&
           out_client->bottom > out_client->top;
  }
  RECT wr{};
  bool have_wr = false;
  for (const auto& w : cached_wins_) {
    if (w.hwnd == target) {
      wr = w.screen_rect;
      have_wr = true;
      break;
    }
  }
  if (!have_wr && !GetVisibleFrame(target, &wr)) {
    return false;
  }
  POINT tl{wr.left, wr.top};
  POINT br{wr.right, wr.bottom};
  ScreenToClient(hwnd_, &tl);
  ScreenToClient(hwnd_, &br);
  *out_client = {tl.x, tl.y, br.x, br.y};
  if (out_client->right > out_client->left &&
      out_client->bottom > out_client->top) {
    cached_client_rects_[target] = *out_client;
    return true;
  }
  return false;
}

bool CaptureOverlay::Begin(HINSTANCE instance, DoneFn on_done) {
  if (in_save_dialog_) {
    return false;
  }
  const bool had_active = (hwnd_ != nullptr);
  Cancel();
  Gdi();
  instance_ = instance;
  on_done_ = std::move(on_done);
  mode_ = Mode::Selecting;
  tool_ = Tool::None;
  sel_ok_ = false;
  annotations_.clear();
  has_draft_ = false;
  drawing_ = false;
  resizing_ = false;
  resize_edge_ = ResizeEdge::None;
  hover_ok_ = false;
  hover_hwnd_ = nullptr;
  in_save_dialog_ = false;
  frozen_stale_ = false;
  DestroyInlineText();
  // 启动截图前先结束本进程可能残留的弹出菜单并释放鼠标捕获，避免菜单吞事件或锁焦。
  EndMenu();
  ReleaseCapture();
  // 若刚刚销毁了旧遮罩窗口，等待 DWM 刷新合成帧再抓屏，避免二次变暗套娃。
  if (had_active) {
    DwmFlush();
  }
  if (!FreezeVirtualDesktop()) {
    // One retry after a DWM flush (a display-mode switch or driver
    // reset can fail the first BitBlt transiently). Still failing:
    // abort with a toast instead of opening a blank overlay whose
    // crop would silently produce nothing (AUDIT7 F3). No degraded
    // live-draw mode: selection/annotation geometry is defined
    // against the frozen frame, so a live background would misalign
    // every annotation the moment anything moved.
    DwmFlush();
    if (!FreezeVirtualDesktop()) {
      ReleaseFrozenFrame();
      ShowToast(Tr("cap_freeze_failed"));
      return false;
    }
  }
  SnapshotWindowTargets();
  if (!g_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = CaptureOverlay::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    g_reg = true;
  }
  const RECT vs = VirtualScreenRect();
  hwnd_ = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kClass, L"Capture", WS_POPUP, vs.left,
      vs.top, vs.right - vs.left, vs.bottom - vs.top, nullptr, nullptr,
      instance, this);
  if (!hwnd_) {
    ReleaseFrozenFrame();
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  // A4: session lock notifications land on HandleMessage so the frozen
  // pre-lock frame is dropped instead of resurfacing after unlock.
  WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION);
  // 强制置顶到 Z-Order 最顶层，压过一切现有弹出菜单/弹窗/贴图/浮层。
  SetWindowPos(hwnd_, HWND_TOPMOST, vs.left, vs.top, vs.right - vs.left,
               vs.bottom - vs.top, SWP_SHOWWINDOW);
  ShowWindow(hwnd_, SW_SHOW);
  // 绕过跨进程前台锁：当其他应用弹窗或菜单持有前台时，AttachThreadInput 确保
  // 截图遮罩可靠获得前台焦点与鼠标捕获。
  const HWND fg = GetForegroundWindow();
  const DWORD cur_tid = GetCurrentThreadId();
  const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
  const bool attached =
      (fg_tid != 0 && fg_tid != cur_tid)
          ? (AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE)
          : false;
  BringWindowToTop(hwnd_);
  SetForegroundWindow(hwnd_);
  SetActiveWindow(hwnd_);
  SetFocus(hwnd_);
  if (attached) {
    AttachThreadInput(cur_tid, fg_tid, FALSE);
  }
  SetCapture(hwnd_);
  InstallCaptureEscHook(this);
  return true;
}

void CaptureOverlay::Cancel() {
  if (in_save_dialog_) {
    return;
  }
  frozen_stale_ = false;
  UninstallCaptureEscHook(this);
  DestroyInlineText();
  LeaveAnnotateMode();
  if (hwnd_) {
    ReleaseCapture();
    WTSUnRegisterSessionNotification(hwnd_);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseFrozenFrame();
  for (auto& kv : anno_text_fonts_) {
    delete kv.second;
  }
  anno_text_fonts_.clear();
  delete anno_family_;
  anno_family_ = nullptr;
}

void CaptureOverlay::CreateToolbar() {
  if (toolbar_ || !hwnd_) {
    return;
  }
  if (!g_tb_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DROPSHADOW;  // A 精修：工具条浮起阴影（系统绘制）
    wc.lpfnWndProc = CaptureOverlay::ToolbarProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kTbClass;
    RegisterClassExW(&wc);
    g_tb_reg = true;
  }
  toolbar_ = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kTbClass, L"",
      WS_POPUP, 0, 0, ToolbarWidth(), ToolbarHeight(), hwnd_, nullptr,
      instance_, this);
  if (toolbar_) {
    SetWindowLongPtrW(toolbar_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    // 圆角 16 区域：四角不再露方角底，阴影沿区域走。
    const int r = (std::max)(8, TbSx(16));
    HRGN rgn = CreateRoundRectRgn(0, 0, ToolbarWidth() + 1,
                                  ToolbarHeight() + 1, r * 2, r * 2);
    if (rgn) {
      SetWindowRgn(toolbar_, rgn, FALSE);  // 系统接管 rgn
    }
  }
}

void CaptureOverlay::DestroyToolbar() {
  HideToolbarTip();
  tb_hover_id_ = 0;
  tb_tracking_leave_ = false;
  if (toolbar_) {
    DestroyWindow(toolbar_);
    toolbar_ = nullptr;
  }
}

void CaptureOverlay::HideToolbarTip() {
  if (tip_hwnd_) {
    DestroyWindow(tip_hwnd_);
    tip_hwnd_ = nullptr;
  }
}

void CaptureOverlay::ShowToolbarTip(int id) {
  const std::wstring tip = TbTipText(id);
  const wchar_t* text = tip.c_str();
  if (!text[0] || !toolbar_) {
    HideToolbarTip();
    return;
  }
  RECT btn = TbButtonRect(id);
  POINT origin{btn.left + (btn.right - btn.left) / 2, btn.bottom};
  ClientToScreen(toolbar_, &origin);

  HDC screen = GetDC(nullptr);
  HFONT font = CreateFontW(-TbSx(kTbTipFont96), 0, 0, 0, FW_SEMIBOLD, FALSE,
                           FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  HGDIOBJ old = SelectObject(screen, font);
  SIZE sz{};
  GetTextExtentPoint32W(screen, text, static_cast<int>(wcslen(text)), &sz);
  SelectObject(screen, old);
  ReleaseDC(nullptr, screen);
  DeleteObject(font);

  const int pad_x = TbSx(10);
  const int pad_y = TbSx(6);
  const int tw = sz.cx + pad_x * 2;
  const int th = sz.cy + pad_y * 2;
  int x = origin.x - tw / 2;
  int y = origin.y + TbSx(6);
  RECT mon_rc = VirtualScreenRect();
  if (HMONITOR hmon = MonitorFromPoint(origin, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, &mi)) {
      mon_rc = mi.rcMonitor;
    }
  }
  if (x < mon_rc.left) {
    x = mon_rc.left;
  }
  if (x + tw > mon_rc.right) {
    x = mon_rc.right - tw;
  }
  if (y + th > mon_rc.bottom) {
    POINT above{btn.left + (btn.right - btn.left) / 2, btn.top};
    ClientToScreen(toolbar_, &above);
    y = above.y - th - TbSx(6);
  }

  if (!g_tip_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = CaptureTipProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kTipClass;
    RegisterClassExW(&wc);
    g_tip_reg = true;
  }
  if (!tip_hwnd_) {
    tip_hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED |
            WS_EX_TRANSPARENT,
        kTipClass, text, WS_POPUP, x, y, tw, th, toolbar_, nullptr, instance_,
        nullptr);
    if (tip_hwnd_) {
      SetLayeredWindowAttributes(tip_hwnd_, 0, 235, LWA_ALPHA);
    }
  } else {
    SetWindowTextW(tip_hwnd_, text);
    SetWindowPos(tip_hwnd_, HWND_TOPMOST, x, y, tw, th,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(tip_hwnd_, nullptr, FALSE);
  }
  if (tip_hwnd_) {
    // 胶囊圆角区域（尺寸随文案变，每次显示重设）。
    HRGN rgn = CreateRoundRectRgn(0, 0, tw + 1, th + 1, th, th);
    if (rgn) {
      SetWindowRgn(tip_hwnd_, rgn, TRUE);
    }
    ShowWindow(tip_hwnd_, SW_SHOWNOACTIVATE);
  }
}

void CaptureOverlay::UpdateToolbarHover(int id) {
  if (id == tb_hover_id_) {
    return;
  }
  tb_hover_id_ = id;
  if (toolbar_) {
    InvalidateRect(toolbar_, nullptr, FALSE);
  }
  if (id) {
    ShowToolbarTip(id);
  } else {
    HideToolbarTip();
  }
}

void CaptureOverlay::PlaceToolbar() {
  if (!toolbar_ || !sel_ok_) {
    return;
  }
  POINT origin{};
  ClientToScreen(hwnd_, &origin);
  // Resolve the toolbar scale from the monitor the selection sits on.
  {
    POINT mid{origin.x + (sel_.left + sel_.right) / 2,
              origin.y + (sel_.top + sel_.bottom) / 2};
    const int dpi = DpiAtPoint(mid);
    if (dpi != g_tb_dpi) {
      g_tb_dpi = dpi;
      DestroyToolbar();
      CreateToolbar();
      if (!toolbar_) {
        return;
      }
    }
  }
  const int tw = ToolbarWidth();
  const int th = ToolbarHeight();
  int x = origin.x + sel_.left + (sel_.right - sel_.left - tw) / 2;
  int y = origin.y + sel_.bottom + TbSx(10);
  // 按选区所在物理显示器矩形裁剪，避免异构多屏下工具栏掉入较矮屏幕下方的死区。
  POINT mid{origin.x + (sel_.left + sel_.right) / 2,
            origin.y + (sel_.top + sel_.bottom) / 2};
  RECT mon_rc = VirtualScreenRect();
  if (HMONITOR hmon = MonitorFromPoint(mid, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, &mi)) {
      mon_rc = mi.rcMonitor;
    }
  }
  if (x + tw > mon_rc.right) {
    x = mon_rc.right - tw;
  }
  if (x < mon_rc.left) {
    x = mon_rc.left;
  }
  if (y + th > mon_rc.bottom) {
    y = origin.y + sel_.top - th - TbSx(10);
  }
  if (y < mon_rc.top) {
    y = mon_rc.top;
  }
  SetWindowPos(toolbar_, HWND_TOPMOST, x, y, tw, th,
               SWP_SHOWWINDOW | SWP_NOACTIVATE);
  InvalidateRect(toolbar_, nullptr, FALSE);
}

void CaptureOverlay::EnterAnnotateMode() {
  mode_ = Mode::Annotating;
  tool_ = Tool::Rect;
  ReleaseCapture();
  CreateToolbar();
  PlaceToolbar();
  // Keep keyboard on the overlay so Esc / Ctrl+Z / Ctrl+C keep working
  // (toolbar is WS_EX_NOACTIVATE; hook is the fallback).
  if (hwnd_) {
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
  }
  RequestRepaint();
}

void CaptureOverlay::LeaveAnnotateMode() {
  DestroyInlineText();
  DestroyToolbar();
  mode_ = Mode::Selecting;
  tool_ = Tool::None;
  has_draft_ = false;
  drawing_ = false;
  resizing_ = false;
  resize_edge_ = ResizeEdge::None;
  annotations_.clear();
  sel_ok_ = false;
  hover_hwnd_ = nullptr;
}

void CaptureOverlay::CommitSelection() {
  RECT sel = CurrentSelectionRect();
  if (sel.right - sel.left < 4 || sel.bottom - sel.top < 4) {
    return;
  }
  sel_ = sel;
  sel_ok_ = true;
  start_ = {sel.left, sel.top};
  end_ = {sel.right, sel.bottom};
  EnterAnnotateMode();
}

RECT CaptureOverlay::CurrentSelectionRect() const {
  if (sel_ok_) {
    return sel_;
  }
  RECT sel{(std::min)(start_.x, end_.x), (std::min)(start_.y, end_.y),
           (std::max)(start_.x, end_.x), (std::max)(start_.y, end_.y)};
  const int drag_w = sel.right - sel.left;
  const int drag_h = sel.bottom - sel.top;
  if (drag_w < 8 && drag_h < 8 && hover_ok_) {
    sel = hover_;
  }
  return sel;
}

void CaptureOverlay::UndoAnnotation() {
  if (!annotations_.empty()) {
    annotations_.pop_back();
    RequestRepaint();
    if (toolbar_) {
      InvalidateRect(toolbar_, nullptr, FALSE);  // 撤销禁用态刷新
    }
  }
}

void CaptureOverlay::BeginDraft(Tool tool, POINT pt) {
  draft_ = {};
  draft_.color = stroke_color_;
  draft_.width = stroke_width_;
  draft_.start = draft_.end = pt;
  draft_.points = {pt};
  switch (tool) {
    case Tool::Rect:
      draft_.kind = Annotation::kRect;
      break;
    case Tool::Ellipse:
      draft_.kind = Annotation::kEllipse;
      break;
    case Tool::Arrow:
      draft_.kind = Annotation::kArrow;
      break;
    case Tool::Brush:
      draft_.kind = Annotation::kBrush;
      break;
    case Tool::Mosaic:
      draft_.kind = Annotation::kMosaic;
      break;
    default:
      return;
  }
  has_draft_ = true;
  drawing_ = true;
}

bool CaptureOverlay::UpdateDraft(POINT pt) {
  if (!has_draft_) {
    return false;
  }
  bool changed = (draft_.end.x != pt.x || draft_.end.y != pt.y);
  draft_.end = pt;
  if (draft_.kind == Annotation::kBrush || draft_.kind == Annotation::kMosaic) {
    if (draft_.points.empty() ||
        abs(pt.x - draft_.points.back().x) + abs(pt.y - draft_.points.back().y) >=
            (draft_.kind == Annotation::kMosaic ? 8 : 2)) {
      draft_.points.push_back(pt);
      changed = true;
    }
  }
  return changed;
}

void CaptureOverlay::CommitDraft() {
  if (!has_draft_) {
    return;
  }
  bool valid = true;
  if (draft_.kind == Annotation::kRect ||
      draft_.kind == Annotation::kEllipse ||
      draft_.kind == Annotation::kArrow) {
    const int dx = abs(draft_.end.x - draft_.start.x);
    const int dy = abs(draft_.end.y - draft_.start.y);
    if (dx < 3 && dy < 3) {
      valid = false;
    }
  } else if (draft_.kind == Annotation::kBrush ||
             draft_.kind == Annotation::kMosaic) {
    if (draft_.points.size() < 2) {
      valid = false;
    }
  }
  if (valid) {
    annotations_.push_back(std::move(draft_));
    if (toolbar_) {
      InvalidateRect(toolbar_, nullptr, FALSE);  // 撤销禁用态刷新
    }
  }
  has_draft_ = false;
  drawing_ = false;
  RequestRepaint();
}

CaptureOverlay::ResizeEdge CaptureOverlay::HitResizeEdge(POINT pt) const {
  if (!sel_ok_) {
    return ResizeEdge::None;
  }
  const RECT& r = sel_;
  const bool near_l = abs(pt.x - r.left) <= kEdgeHit;
  const bool near_r = abs(pt.x - r.right) <= kEdgeHit;
  const bool near_t = abs(pt.y - r.top) <= kEdgeHit;
  const bool near_b = abs(pt.y - r.bottom) <= kEdgeHit;
  const bool in_x = pt.x >= r.left - kEdgeHit && pt.x <= r.right + kEdgeHit;
  const bool in_y = pt.y >= r.top - kEdgeHit && pt.y <= r.bottom + kEdgeHit;
  if (!in_x || !in_y) {
    return ResizeEdge::None;
  }
  if (near_t && near_l) {
    return ResizeEdge::NW;
  }
  if (near_t && near_r) {
    return ResizeEdge::NE;
  }
  if (near_b && near_l) {
    return ResizeEdge::SW;
  }
  if (near_b && near_r) {
    return ResizeEdge::SE;
  }
  if (near_t) {
    return ResizeEdge::N;
  }
  if (near_b) {
    return ResizeEdge::S;
  }
  if (near_l) {
    return ResizeEdge::W;
  }
  if (near_r) {
    return ResizeEdge::E;
  }
  return ResizeEdge::None;
}

void CaptureOverlay::BeginResize(ResizeEdge edge, POINT pt) {
  resizing_ = true;
  resize_edge_ = edge;
  resize_grab_ = pt;
  resize_origin_ = sel_;
  SetCapture(hwnd_);
}

bool CaptureOverlay::ApplyResize(POINT pt) {
  if (!resizing_ || resize_edge_ == ResizeEdge::None) {
    return false;
  }
  RECT r = resize_origin_;
  const int dx = pt.x - resize_grab_.x;
  const int dy = pt.y - resize_grab_.y;
  switch (resize_edge_) {
    case ResizeEdge::N:
      r.top += dy;
      break;
    case ResizeEdge::S:
      r.bottom += dy;
      break;
    case ResizeEdge::E:
      r.right += dx;
      break;
    case ResizeEdge::W:
      r.left += dx;
      break;
    case ResizeEdge::NE:
      r.top += dy;
      r.right += dx;
      break;
    case ResizeEdge::NW:
      r.top += dy;
      r.left += dx;
      break;
    case ResizeEdge::SE:
      r.bottom += dy;
      r.right += dx;
      break;
    case ResizeEdge::SW:
      r.bottom += dy;
      r.left += dx;
      break;
    default:
      break;
  }
  if (r.left > r.right) {
    std::swap(r.left, r.right);
  }
  if (r.top > r.bottom) {
    std::swap(r.top, r.bottom);
  }
  if (r.right - r.left < kMinSel) {
    if (resize_edge_ == ResizeEdge::W || resize_edge_ == ResizeEdge::NW ||
        resize_edge_ == ResizeEdge::SW) {
      r.left = r.right - kMinSel;
    } else {
      r.right = r.left + kMinSel;
    }
  }
  if (r.bottom - r.top < kMinSel) {
    if (resize_edge_ == ResizeEdge::N || resize_edge_ == ResizeEdge::NE ||
        resize_edge_ == ResizeEdge::NW) {
      r.top = r.bottom - kMinSel;
    } else {
      r.bottom = r.top + kMinSel;
    }
  }
  RECT client{};
  GetClientRect(hwnd_, &client);
  r.left = (std::max)(client.left, (std::min)(r.left, client.right - kMinSel));
  r.top = (std::max)(client.top, (std::min)(r.top, client.bottom - kMinSel));
  r.right = (std::max)(r.left + kMinSel, (std::min)(r.right, client.right));
  r.bottom = (std::max)(r.top + kMinSel, (std::min)(r.bottom, client.bottom));
  if (RectEqual(r, sel_)) {
    return false;
  }
  sel_ = r;
  start_ = {sel_.left, sel_.top};
  end_ = {sel_.right, sel_.bottom};
  return true;
}

void CaptureOverlay::EndResize() {
  resizing_ = false;
  resize_edge_ = ResizeEdge::None;
  ReleaseCapture();
  PlaceToolbar();
}

void CaptureOverlay::UpdateResizeCursor(POINT pt) const {
  if (mode_ != Mode::Annotating || !sel_ok_) {
    return;
  }
  LPCWSTR idc = IDC_ARROW;
  switch (HitResizeEdge(pt)) {
    case ResizeEdge::N:
    case ResizeEdge::S:
      idc = IDC_SIZENS;
      break;
    case ResizeEdge::E:
    case ResizeEdge::W:
      idc = IDC_SIZEWE;
      break;
    case ResizeEdge::NE:
    case ResizeEdge::SW:
      idc = IDC_SIZENESW;
      break;
    case ResizeEdge::NW:
    case ResizeEdge::SE:
      idc = IDC_SIZENWSE;
      break;
    default:
      idc = IDC_ARROW;
      break;
  }
  SetCursor(LoadCursor(nullptr, idc));
}

void CaptureOverlay::DestroyInlineText() {
  if (text_edit_) {
    // Take the font back BEFORE restoring the original wndproc: once the proc
    // is restored, DestroyWindow dispatches WM_DESTROY to the *original* EDIT
    // procedure, so TextEditProc's WM_DESTROY handler never runs. Relying on it
    // to free the font leaked one HFONT per inline-text annotation (GDI handle
    // leak that eventually exhausts the per-process GDI quota). Delete it here.
    HFONT font =
        reinterpret_cast<HFONT>(RemovePropW(text_edit_, L"DeskTidyTextFont"));
    if (text_edit_prev_) {
      SetWindowLongPtrW(text_edit_, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(text_edit_prev_));
      text_edit_prev_ = nullptr;
    }
    DestroyWindow(text_edit_);
    text_edit_ = nullptr;
    if (font) {
      DeleteObject(font);  // control is gone; the font is no longer in use
    }
  }
}

void CaptureOverlay::BeginInlineText(POINT pt) {
  DestroyInlineText();
  text_anchor_ = pt;
  const int w = 200;
  const int h = 28;
  text_edit_ = CreateWindowExW(
      0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, pt.x,
      pt.y, w, h, hwnd_, nullptr, instance_, nullptr);
  if (!text_edit_) {
    return;
  }
  SetWindowLongPtrW(text_edit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  text_edit_prev_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
      text_edit_, GWLP_WNDPROC,
      reinterpret_cast<LONG_PTR>(CaptureOverlay::TextEditProc)));
  HFONT font = CreateFontW(
      16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
      DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
  if (font) {
    SendMessageW(text_edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    // Font owned by edit for its life; delete on destroy via GWLP.
    SetPropW(text_edit_, L"DeskTidyTextFont", font);
  }
  SetFocus(text_edit_);
}

void CaptureOverlay::CommitInlineText() {
  if (!text_edit_) {
    return;
  }
  const int n = GetWindowTextLengthW(text_edit_);
  std::wstring text;
  if (n > 0) {
    text.resize(static_cast<size_t>(n) + 1);
    GetWindowTextW(text_edit_, text.data(), n + 1);
    text.resize(static_cast<size_t>(n));
  }
  DestroyInlineText();
  if (text.empty()) {
    return;
  }
  Annotation a;
  a.kind = Annotation::kText;
  a.start = a.end = text_anchor_;
  a.color = stroke_color_;
  a.width = stroke_width_;
  a.text = std::move(text);
  annotations_.push_back(std::move(a));
  if (toolbar_) {
    InvalidateRect(toolbar_, nullptr, FALSE);  // 撤销禁用态刷新
  }
  RequestRepaint();
}

void CaptureOverlay::CancelInlineText() { DestroyInlineText(); }

LRESULT CALLBACK CaptureOverlay::TextEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                              LPARAM lparam) {
  auto* self =
      reinterpret_cast<CaptureOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  WNDPROC prev = self ? self->text_edit_prev_ : nullptr;
  if (msg == WM_KEYDOWN) {
    if (wparam == VK_RETURN) {
      if (self) {
        self->CommitInlineText();
      }
      return 0;
    }
    if (wparam == VK_ESCAPE) {
      if (self) {
        self->CancelInlineText();
      }
      return 0;
    }
  }
  if (msg == WM_DESTROY) {
    HFONT font = reinterpret_cast<HFONT>(RemovePropW(hwnd, L"DeskTidyTextFont"));
    if (font) {
      DeleteObject(font);
    }
  }
  if (prev) {
    return CallWindowProcW(prev, hwnd, msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

int CaptureOverlay::HitToolbar(int x, int y) const {
  for (int id = TbRect; id <= TbCancel; ++id) {
    RECT r = TbButtonRect(id);
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
      return id;
    }
  }
  return 0;
}

void CaptureOverlay::OnToolbarCommand(int id) {
  if (text_edit_) {
    CommitInlineText();
  }
  switch (id) {
    case TbRect:
      tool_ = Tool::Rect;
      break;
    case TbEllipse:
      tool_ = Tool::Ellipse;
      break;
    case TbArrow:
      tool_ = Tool::Arrow;
      break;
    case TbBrush:
      tool_ = Tool::Brush;
      break;
    case TbMosaic:
      tool_ = Tool::Mosaic;
      break;
    case TbText:
      tool_ = Tool::Text;
      break;
    case TbUndo:
      UndoAnnotation();
      break;
    case TbColor:
      color_index_ = (color_index_ + 1) %
                     static_cast<int>(sizeof(kColors) / sizeof(kColors[0]));
      stroke_color_ = kColors[color_index_];
      break;
    case TbWidth:
      width_index_ = (width_index_ + 1) % 3;
      stroke_width_ = kWidths[width_index_];
      break;
    case TbCopy:
      if (FinishSelection(FinishAction::Copy)) {
        Cancel();
      }
      return;
    case TbSave:
      if (FinishSelection(FinishAction::Save)) {
        Cancel();
      }
      return;
    case TbCancel:
      Cancel();
      return;
    default:
      break;
  }
  if (toolbar_) {
    InvalidateRect(toolbar_, nullptr, FALSE);
  }
}

void CaptureOverlay::DrawOneAnnotation(HDC hdc, const Annotation& a,
                                       bool /*draft*/) {
  Gdiplus::Graphics g(hdc);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  Gdiplus::Pen pen(GpColor(a.color), static_cast<Gdiplus::REAL>(a.width));
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                 Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);

  if (a.kind == Annotation::kRect) {
    const int l = (std::min)(a.start.x, a.end.x);
    const int t = (std::min)(a.start.y, a.end.y);
    const int w = abs(a.end.x - a.start.x);
    const int h = abs(a.end.y - a.start.y);
    g.DrawRectangle(&pen, l, t, w, h);
  } else if (a.kind == Annotation::kEllipse) {
    const int l = (std::min)(a.start.x, a.end.x);
    const int t = (std::min)(a.start.y, a.end.y);
    const int w = abs(a.end.x - a.start.x);
    const int h = abs(a.end.y - a.start.y);
    g.DrawEllipse(&pen, l, t, w, h);
  } else if (a.kind == Annotation::kArrow) {
    g.DrawLine(&pen, static_cast<INT>(a.start.x), static_cast<INT>(a.start.y),
               static_cast<INT>(a.end.x), static_cast<INT>(a.end.y));
    const double angle =
        atan2(static_cast<double>(a.end.y - a.start.y),
              static_cast<double>(a.end.x - a.start.x));
    const double alen = 10.0 + a.width * 2.0;
    const POINT left{
        static_cast<LONG>(a.end.x - alen * cos(angle - 3.14159265 / 6)),
        static_cast<LONG>(a.end.y - alen * sin(angle - 3.14159265 / 6))};
    const POINT right{
        static_cast<LONG>(a.end.x - alen * cos(angle + 3.14159265 / 6)),
        static_cast<LONG>(a.end.y - alen * sin(angle + 3.14159265 / 6))};
    Gdiplus::SolidBrush br(GpColor(a.color));
    Gdiplus::Point pts[3] = {{a.end.x, a.end.y},
                             {left.x, left.y},
                             {right.x, right.y}};
    g.FillPolygon(&br, pts, 3);
  } else if (a.kind == Annotation::kBrush) {
    for (size_t i = 1; i < a.points.size(); ++i) {
      g.DrawLine(&pen, static_cast<INT>(a.points[i - 1].x),
                 static_cast<INT>(a.points[i - 1].y),
                 static_cast<INT>(a.points[i].x),
                 static_cast<INT>(a.points[i].y));
    }
  } else if (a.kind == Annotation::kMosaic) {
    const int block = (std::max)(6, a.width * 3);
    // Sample the frozen frame from a single reusable DC (GetPixel only).
    HDC screen = GetDC(nullptr);
    HDC mem = bkg_bmp_ ? CreateCompatibleDC(screen) : nullptr;
    HGDIOBJ old = mem ? SelectObject(mem, bkg_bmp_) : nullptr;
    // Dragged mosaic points cluster on the same block — dedup so each block is
    // sampled (slow GetPixel) and painted exactly once per repaint.
    std::unordered_set<ULONGLONG> painted;
    painted.reserve(a.points.size());
    auto snap_grid = [block](int v) -> int {
      return (v >= 0 ? (v / block) : ((v - block + 1) / block)) * block;
    };
    for (const auto& pt : a.points) {
      const int gx = snap_grid(pt.x);
      const int gy = snap_grid(pt.y);
      const ULONGLONG key = (static_cast<ULONGLONG>(static_cast<DWORD>(gx))
                             << 32) |
                            static_cast<DWORD>(gy);
      if (!painted.insert(key).second) {
        continue;
      }
      const COLORREF c = SampleFrozen(mem, gx + block / 2, gy + block / 2);
      Gdiplus::SolidBrush br(GpColor(c));
      g.FillRectangle(&br, gx, gy, block, block);
    }
    if (mem) {
      SelectObject(mem, old);
      DeleteDC(mem);
    }
    if (screen) {
      ReleaseDC(nullptr, screen);
    }
  } else if (a.kind == Annotation::kText) {
    const Gdiplus::Font* font = AnnotationTextFont(12 + a.width);
    Gdiplus::SolidBrush br(GpColor(a.color));
    g.DrawString(a.text.c_str(), -1, font,
                 Gdiplus::PointF(static_cast<Gdiplus::REAL>(a.start.x),
                                 static_cast<Gdiplus::REAL>(a.start.y)),
                 &br);
  }
}

const Gdiplus::Font* CaptureOverlay::AnnotationTextFont(int px) const {
  const auto it = anno_text_fonts_.find(px);
  if (it != anno_text_fonts_.end()) {
    return it->second;
  }
  if (!anno_family_) {
    anno_family_ = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
    if (!anno_family_->IsAvailable()) {
      delete anno_family_;
      anno_family_ = nullptr;
    }
  }
  const Gdiplus::FontFamily* face =
      anno_family_ ? anno_family_ : Gdiplus::FontFamily::GenericSansSerif();
  auto* f = new Gdiplus::Font(face, static_cast<Gdiplus::REAL>(px),
                              Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  anno_text_fonts_.emplace(px, f);
  return f;
}

void CaptureOverlay::DrawAnnotations(HDC hdc) {
  for (const auto& a : annotations_) {
    DrawOneAnnotation(hdc, a, false);
  }
  if (has_draft_) {
    DrawOneAnnotation(hdc, draft_, true);
  }
}

HBITMAP CaptureOverlay::CompositeAnnotatedCrop(const RECT& raw_sel) const {
  // 将选区严格裁剪至遮罩客户区 [0, ov_w] x [0, ov_h]，确保当目标窗口伸出
  // 虚拟屏左/上边界（left/top < 0）时，位图裁剪与标注/马赛克共享完全一致的原点。
  RECT ov_rc{};
  GetClientRect(hwnd_, &ov_rc);
  const LONG ov_w = (ov_rc.right - ov_rc.left) > 0 ? (ov_rc.right - ov_rc.left) : bkg_w_;
  const LONG ov_h = (ov_rc.bottom - ov_rc.top) > 0 ? (ov_rc.bottom - ov_rc.top) : bkg_h_;
  RECT sel = raw_sel;
  if (sel.left < 0) sel.left = 0;
  if (sel.top < 0) sel.top = 0;
  if (sel.right > ov_w) sel.right = ov_w;
  if (sel.bottom > ov_h) sel.bottom = ov_h;
  if (sel.right <= sel.left || sel.bottom <= sel.top) {
    return nullptr;
  }
  HBITMAP base = CropSelectionBitmap(sel);
  if (!base) {
    return nullptr;
  }
  if (annotations_.empty()) {
    return base;
  }
  BITMAP bm{};
  GetObjectW(base, sizeof(bm), &bm);
  const int cw = bm.bmWidth;
  const int ch = bm.bmHeight;
  const int sw = (std::max)(1, static_cast<int>(sel.right - sel.left));
  const int sh = (std::max)(1, static_cast<int>(sel.bottom - sel.top));

  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HGDIOBJ old = SelectObject(mem, base);
  {
    // 独立作用域确保 Gdiplus::Graphics 在 SelectObject/DeleteDC 之前析构并 flush。
    Gdiplus::Graphics g(mem);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.ScaleTransform(static_cast<Gdiplus::REAL>(cw) / sw,
                     static_cast<Gdiplus::REAL>(ch) / sh);
    g.TranslateTransform(static_cast<Gdiplus::REAL>(-sel.left),
                         static_cast<Gdiplus::REAL>(-sel.top));

    for (const auto& a : annotations_) {
      Gdiplus::Pen pen(GpColor(a.color), static_cast<Gdiplus::REAL>(a.width));
      pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                     Gdiplus::DashCapRound);
      if (a.kind == Annotation::kRect) {
        const int l = (std::min)(a.start.x, a.end.x);
        const int t = (std::min)(a.start.y, a.end.y);
        g.DrawRectangle(&pen, l, t, abs(a.end.x - a.start.x),
                        abs(a.end.y - a.start.y));
      } else if (a.kind == Annotation::kEllipse) {
        const int l = (std::min)(a.start.x, a.end.x);
        const int t = (std::min)(a.start.y, a.end.y);
        g.DrawEllipse(&pen, l, t, abs(a.end.x - a.start.x),
                      abs(a.end.y - a.start.y));
      } else if (a.kind == Annotation::kArrow) {
        g.DrawLine(&pen, static_cast<INT>(a.start.x), static_cast<INT>(a.start.y),
                   static_cast<INT>(a.end.x), static_cast<INT>(a.end.y));
        const double angle =
            atan2(static_cast<double>(a.end.y - a.start.y),
                  static_cast<double>(a.end.x - a.start.x));
        const double alen = 10.0 + a.width * 2.0;
        Gdiplus::SolidBrush br(GpColor(a.color));
        Gdiplus::Point pts[3] = {
            {a.end.x, a.end.y},
            {static_cast<INT>(a.end.x - alen * cos(angle - 3.14159265 / 6)),
             static_cast<INT>(a.end.y - alen * sin(angle - 3.14159265 / 6))},
            {static_cast<INT>(a.end.x - alen * cos(angle + 3.14159265 / 6)),
             static_cast<INT>(a.end.y - alen * sin(angle + 3.14159265 / 6))}};
        g.FillPolygon(&br, pts, 3);
      } else if (a.kind == Annotation::kBrush) {
        for (size_t i = 1; i < a.points.size(); ++i) {
          g.DrawLine(&pen, static_cast<INT>(a.points[i - 1].x),
                     static_cast<INT>(a.points[i - 1].y),
                     static_cast<INT>(a.points[i].x),
                     static_cast<INT>(a.points[i].y));
        }
      } else if (a.kind == Annotation::kMosaic) {
        const int block = (std::max)(6, a.width * 3);
        // Reuse the existing screen DC; sample the frozen frame from one DC.
        HDC sample = bkg_bmp_ ? CreateCompatibleDC(screen) : nullptr;
        HGDIOBJ olds = sample ? SelectObject(sample, bkg_bmp_) : nullptr;
        std::unordered_set<ULONGLONG> painted;
        painted.reserve(a.points.size());
        auto snap_grid = [block](int v) -> int {
          return (v >= 0 ? (v / block) : ((v - block + 1) / block)) * block;
        };
        for (const auto& pt : a.points) {
          const int gx = snap_grid(pt.x);
          const int gy = snap_grid(pt.y);
          const ULONGLONG key = (static_cast<ULONGLONG>(static_cast<DWORD>(gx))
                                 << 32) |
                                static_cast<DWORD>(gy);
          if (!painted.insert(key).second) {
            continue;
          }
          const COLORREF c = SampleFrozen(sample, gx + block / 2, gy + block / 2);
          Gdiplus::SolidBrush br(GpColor(c));
          g.FillRectangle(&br, gx, gy, block, block);
        }
        if (sample) {
          SelectObject(sample, olds);
          DeleteDC(sample);
        }
      } else if (a.kind == Annotation::kText) {
        const Gdiplus::Font* font = AnnotationTextFont(12 + a.width);
        Gdiplus::SolidBrush br(GpColor(a.color));
        g.DrawString(a.text.c_str(), -1, font,
                     Gdiplus::PointF(static_cast<Gdiplus::REAL>(a.start.x),
                                     static_cast<Gdiplus::REAL>(a.start.y)),
                     &br);
      }
    }
  }

  SelectObject(mem, old);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return base;
}

bool CaptureOverlay::FinishSelection(FinishAction action) {
  CommitInlineText();
  const RECT sel = CurrentSelectionRect();
  if (sel.right - sel.left < 4 || sel.bottom - sel.top < 4) {
    return false;
  }
  HBITMAP bmp = CompositeAnnotatedCrop(sel);
  if (!bmp) {
    LogLineA("[shot] crop failed");
    return false;
  }

  // Always persist a unique file so recent-shot / multi-pin history works
  // (Copy-only used to leave path empty → F2 could only re-pin clipboard once).
  auto default_shot_path = []() -> std::wstring {
    PWSTR pics = nullptr;
    std::wstring dir = NativeDataDir();
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics)) &&
        pics) {
      dir = JoinPath(pics, L"DeskTidyNative");
      CoTaskMemFree(pics);
      CreateDirectoryW(dir.c_str(), nullptr);
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[80];
    // Include ms + tick so rapid captures never overwrite the same PNG.
    swprintf_s(name, L"shot_%04d%02d%02d_%02d%02d%02d_%03d_%llu.png", st.wYear,
               st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               st.wMilliseconds, static_cast<unsigned long long>(GetTickCount64()));
    return JoinPath(dir, name);
  };

  std::wstring path;
  if (action == FinishAction::Save) {
    if (in_save_dialog_) {
      DeleteObject(bmp);
      return false;
    }
    in_save_dialog_ = true;
    // 模态另存为期间临时卸载 Esc 钩子、禁用工具栏并降级全屏遮罩，防止重入销毁或遮挡对话框。
    UninstallCaptureEscHook(this);
    if (hwnd_) {
      SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (toolbar_) {
      EnableWindow(toolbar_, FALSE);
      SetWindowPos(toolbar_, HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    auto restore_topmost = [&]() {
      in_save_dialog_ = false;
      if (frozen_stale_) {
        // A4: locked/slept/reconfigured under the save dialog — the frozen
        // frame is stale; drop the overlay instead of restoring it.
        Cancel();
        return;
      }
      if (hwnd_ && IsWindow(hwnd_)) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (toolbar_ && IsWindow(toolbar_)) {
          EnableWindow(toolbar_, TRUE);
          SetWindowPos(toolbar_, HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        InstallCaptureEscHook(this);
      }
    };
    path = ShowSaveAsDialog(hwnd_);
    if (path.empty()) {
      DeleteObject(bmp);
      restore_topmost();
      return false;
    }
    if (!SaveBitmapToFile(bmp, path)) {
      DeleteObject(bmp);
      MistAlert(hwnd_, L"区域截图", L"截图保存失败，请检查路径或磁盘空间。",
                MistMsgTone::Danger);
      restore_topmost();
      return false;
    }
    // 保存成功即将退出截图遮罩，不再无谓恢复 TOPMOST 与全局 Esc 钩子。
    in_save_dialog_ = false;
  } else {
    // Copy / toolbar complete: always land a file for the recent-shot stack
    // (F2 re-pins from history; capturing itself no longer pins anything).
    path = default_shot_path();
    if (!SaveBitmapToFile(bmp, path)) {
      DeleteObject(bmp);
      // 先关闭全屏 TOPMOST 遮罩与 Esc 钩子再弹错误提示，避免遮罩盖死弹窗形成假死。
      Cancel();
      MistAlert(nullptr, L"区域截图", L"截图保存失败，请检查路径或磁盘空间。",
                MistMsgTone::Danger);
      return false;
    }
  }
  const bool copied = CopyBitmapToClipboardDib(bmp);
  DeleteObject(bmp);
  // 必须在弹出任何 Toast/MistAlert 或触发回调前先销毁全屏 TOPMOST 遮罩与全局
  // Esc 钩子，防止剪贴板复制失败弹模态框时被置顶遮罩遮挡或 Esc 被钩子吞掉。
  auto done_cb = on_done_;
  Cancel();
  if (done_cb) {
    done_cb(path);
  }
  if (copied) {
    // Success feedback parity with recording (toast/dialog): the
    // overlay vanishing was the only signal, and nothing taught the
    // F2 pin/history entry. Clipboard-failure keeps its alert below.
    ShowToast(Tr(action == FinishAction::Save ? "cap_done_saved"
                                               : "cap_done_copied"));
  }
  if (!copied) {
    // The file is saved (recent-shot stack / chosen path); only the
    // clipboard copy failed — say so instead of silently leaving the
    // previous clipboard content to be pasted by mistake.
    MistAlert(nullptr, L"区域截图",
              L"截图已保存，但复制到剪贴板失败（剪贴板可能被其他程序占用）。"
              L"可从截图历史重新复制。",
              MistMsgTone::Warn);
  }
  return true;
}

bool CaptureOverlay::UpdateHover(POINT client) {
  POINT screen = client;
  ClientToScreen(hwnd_, &screen);
  HWND target = HitCaptureTarget(screen);

  if (!target) {
    if (!hover_ok_) {
      return false;
    }
    hover_ok_ = false;
    hover_hwnd_ = nullptr;
    hover_ = {};
    return true;
  }
  // Same HWND → keep rect (avoids DWM bounds jitter flicker while moving).
  if (hover_ok_ && target == hover_hwnd_) {
    return false;
  }
  RECT next{};
  if (!ClientRectOfWindow(target, &next)) {
    if (!hover_ok_) {
      return false;
    }
    hover_ok_ = false;
    hover_hwnd_ = nullptr;
    hover_ = {};
    return true;
  }
  if (hover_ok_ && RectEqual(hover_, next)) {
    hover_hwnd_ = target;
    return false;
  }
  hover_ = next;
  hover_ok_ = true;
  hover_hwnd_ = target;
  return true;
}

void CaptureOverlay::PaintToolbar(HDC hdc) {
  RECT rc{};
  GetClientRect(toolbar_, &rc);
  const int iw = (std::max)(1, static_cast<int>(rc.right - rc.left));
  const int ih = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

  // 离屏双缓冲绘制，彻底消除鼠标划过按钮时逐层绘制的闪烁与半透明叠加变暗。
  HDC mem = CreateCompatibleDC(hdc);
  HBITMAP bmp = mem ? CreateCompatibleBitmap(hdc, iw, ih) : nullptr;
  HGDIOBJ old_bmp = (mem && bmp) ? SelectObject(mem, bmp) : nullptr;
  HDC target_dc = (mem && bmp) ? mem : hdc;
  {
    Gdiplus::Graphics g(target_dc);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

  // A 精修：圆角 16 与岛/面板一致；窗体圆角区域+类阴影在
  // CreateToolbar/PlaceToolbar 处理，几何与命中不变。
  const Gdiplus::REAL radius =
      static_cast<Gdiplus::REAL>((std::max)(8, TbSx(16)));
  Gdiplus::GraphicsPath path;
  const Gdiplus::REAL w = static_cast<Gdiplus::REAL>(iw);
  const Gdiplus::REAL h = static_cast<Gdiplus::REAL>(ih);
  path.AddArc(0.f, 0.f, radius * 2, radius * 2, 180.f, 90.f);
  path.AddArc(w - radius * 2, 0.f, radius * 2, radius * 2, 270.f, 90.f);
  path.AddArc(w - radius * 2, h - radius * 2, radius * 2, radius * 2, 0.f,
              90.f);
  path.AddArc(0.f, h - radius * 2, radius * 2, radius * 2, 90.f, 90.f);
  path.CloseFigure();
  // 浮条底 = 预设渐变（窗体不透明，使用 255 不透明合成色，避免离屏底色或叠加变暗）。
  theme_surface::Palette pal;
  const bool themed = theme_surface::CurrentPalette(&pal);
  if (themed) {
    auto cr = [](COLORREF c) {
      return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c));
    };
    g.Clear(cr(pal.bg_mid));
    Gdiplus::LinearGradientBrush fill(Gdiplus::PointF(0.f, 0.f),
                                      Gdiplus::PointF(0.f, h), cr(pal.bg_top),
                                      cr(pal.bg_bottom));
    Gdiplus::Color stops[3] = {cr(pal.bg_top), cr(pal.bg_mid),
                               cr(pal.bg_bottom)};
    Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
    fill.SetInterpolationColors(stops, pos, 3);
    g.FillPath(&fill, &path);
    Gdiplus::Pen edge(Gdiplus::Color(
                          static_cast<BYTE>(pal.edge >> 24),
                          static_cast<BYTE>(pal.edge >> 16),
                          static_cast<BYTE>(pal.edge >> 8),
                          static_cast<BYTE>(pal.edge)),
                      1.f);
    g.DrawPath(&edge, &path);
  } else {
    g.Clear(Gdiplus::Color(255, 250, 250, 250));
    Gdiplus::SolidBrush bg(Gdiplus::Color(255, 250, 250, 250));
    g.FillPath(&bg, &path);
    Gdiplus::Pen edge(Gdiplus::Color(255, 200, 200, 200), 1.f);
    g.DrawPath(&edge, &path);
  }

  // 分组发丝分隔（工具 | 撤销/颜色/粗细 | 完成/另存/退出），
  // 画在既有 sep 间距中央，不动几何。
  {
    auto sep_line = [&](int left_id, int right_id) {
      const RECT a = TbButtonRect(left_id);
      const RECT b = TbButtonRect(right_id);
      const Gdiplus::REAL x =
          static_cast<Gdiplus::REAL>(a.right + b.left) * 0.5f;
      const Gdiplus::REAL y0 = static_cast<Gdiplus::REAL>(TbPad() + TbSx(6));
      const Gdiplus::REAL y1 =
          static_cast<Gdiplus::REAL>(TbPad() + TbBtn() - TbSx(6));
      Gdiplus::Pen pen(
          themed ? Gdiplus::Color(static_cast<BYTE>(pal.edge >> 24),
                                  static_cast<BYTE>(pal.edge >> 16),
                                  static_cast<BYTE>(pal.edge >> 8),
                                  static_cast<BYTE>(pal.edge))
                 : Gdiplus::Color(255, 210, 210, 210),
          1.f);
      g.DrawLine(&pen, x, y0, x, y1);
    };
    sep_line(TbText, TbUndo);
    sep_line(TbWidth, TbCopy);
  }

  const bool can_undo = !annotations_.empty();
  auto paint_btn = [&](int id, bool active) {
    RECT r = TbButtonRect(id);
    const bool hover = (tb_hover_id_ == id);
    const bool pressed = (tb_press_id_ == id);
    const bool disabled = (id == TbUndo && !can_undo);
    // 选中工具与完成钮 accent 填充（层级最强），hover 淡洗一档，
    // pressed 再深一档（与气泡/菜单药丸同口径）。
    const bool filled = active || id == TbCopy;
    if (filled || ((hover || pressed) && !disabled)) {
      auto gp = [](COLORREF c, BYTE a = 255) {
        return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
      };
      Gdiplus::SolidBrush hi(
          filled ? (themed ? gp(theme_surface::ButtonFill(pal.accent))
                           : Gdiplus::Color(255, 7, 193, 96))
                 : (themed ? gp(pal.accent, pressed ? 96 : 40)
                           : Gdiplus::Color(pressed ? 72 : 40, 0, 0, 0)));
      Gdiplus::GraphicsPath cell;
      const Gdiplus::REAL x = static_cast<Gdiplus::REAL>(r.left);
      const Gdiplus::REAL y = static_cast<Gdiplus::REAL>(r.top);
      const Gdiplus::REAL bw =
          static_cast<Gdiplus::REAL>(r.right - r.left);
      const Gdiplus::REAL bh =
          static_cast<Gdiplus::REAL>(r.bottom - r.top);
      const Gdiplus::REAL rad =
          static_cast<Gdiplus::REAL>((std::max)(6, TbSx(10)));
      cell.AddArc(x, y, rad * 2, rad * 2, 180.f, 90.f);
      cell.AddArc(x + bw - rad * 2, y, rad * 2, rad * 2, 270.f, 90.f);
      cell.AddArc(x + bw - rad * 2, y + bh - rad * 2, rad * 2, rad * 2, 0.f,
                  90.f);
      cell.AddArc(x, y + bh - rad * 2, rad * 2, rad * 2, 90.f, 90.f);
      cell.CloseFigure();
      g.FillPath(&hi, &cell);
    }
    DrawTbGlyph(g, id, r, active, stroke_color_, stroke_width_, disabled,
                filled);
  };

  paint_btn(TbRect, tool_ == Tool::Rect);
  paint_btn(TbEllipse, tool_ == Tool::Ellipse);
  paint_btn(TbArrow, tool_ == Tool::Arrow);
  paint_btn(TbBrush, tool_ == Tool::Brush);
  paint_btn(TbMosaic, tool_ == Tool::Mosaic);
  paint_btn(TbText, tool_ == Tool::Text);
  paint_btn(TbUndo, false);
  paint_btn(TbColor, false);
  paint_btn(TbWidth, false);
  paint_btn(TbCopy, false);
  paint_btn(TbSave, false);
  paint_btn(TbCancel, false);
  }  // 释放 Gdiplus::Graphics，确保先于 DeleteDC / DeleteObject 完成 flush。

  if (mem && bmp) {
    BitBlt(hdc, 0, 0, iw, ih, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
  } else if (mem) {
    DeleteDC(mem);
  }
}

LRESULT CALLBACK CaptureOverlay::ToolbarProc(HWND hwnd, UINT msg, WPARAM wparam,
                                             LPARAM lparam) {
  CaptureOverlay* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<CaptureOverlay*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->toolbar_ = hwnd;
  } else {
    self =
        reinterpret_cast<CaptureOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleToolbar(msg, wparam, lparam);
}

LRESULT CaptureOverlay::HandleToolbar(UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(toolbar_, &ps);
      PaintToolbar(hdc);
      EndPaint(toolbar_, &ps);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (!tb_tracking_leave_) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = toolbar_;
        if (TrackMouseEvent(&tme)) {
          tb_tracking_leave_ = true;
        }
      }
      UpdateToolbarHover(
          HitToolbar(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)));
      return 0;
    }
    case WM_MOUSELEAVE:
      tb_tracking_leave_ = false;
      UpdateToolbarHover(0);
      return 0;
    case WM_LBUTTONDOWN: {
      // Pressed state + capture, like the pet bubbles/menu pills:
      // only the button the press started on fires, so pressing on
      // the overlay and sliding onto ✓/✕ no longer completes or
      // cancels the shot on release. Disabled undo takes no press.
      const int id = HitToolbar(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      tb_press_id_ =
          (id == TbUndo && annotations_.empty()) ? 0 : id;
      if (tb_press_id_) {
        SetCapture(toolbar_);
        InvalidateRect(toolbar_, nullptr, FALSE);
      }
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (tb_press_id_) {
        tb_press_id_ = 0;
        InvalidateRect(toolbar_, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONUP: {
      const int pressed = tb_press_id_;
      tb_press_id_ = 0;
      if (GetCapture() == toolbar_) {
        ReleaseCapture();
      }
      const int id = HitToolbar(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (pressed && id == pressed) {
        OnToolbarCommand(id);
      } else if (toolbar_) {
        InvalidateRect(toolbar_, nullptr, FALSE);
      }
      if (hwnd_) {
        SetFocus(hwnd_);
      }
      return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
      if (wparam == VK_ESCAPE) {
        Cancel();
        return 0;
      }
      break;
    case WM_DESTROY:
      HideToolbarTip();
      toolbar_ = nullptr;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(toolbar_, msg, wparam, lparam);
}

LRESULT CALLBACK CaptureOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                         LPARAM lparam) {
  CaptureOverlay* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<CaptureOverlay*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self =
        reinterpret_cast<CaptureOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT CaptureOverlay::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  // A4: the frozen frame is a picture of a desktop that no longer exists
  // after lock / suspend / topology change. Cancel outright (releasing
  // the frame) instead of leaving a stale topmost overlay to resurface on
  // unlock; during the modal save dialog, defer to its return path.
  const bool frozen_stale_event =
      (msg == WM_WTSSESSION_CHANGE && wparam == WTS_SESSION_LOCK) ||
      (msg == WM_POWERBROADCAST && wparam == PBT_APMSUSPEND) ||
      msg == WM_DISPLAYCHANGE;
  if (frozen_stale_event) {
    LogLineA("[shot] lock/suspend/display change — cancelling capture overlay");
    if (in_save_dialog_) {
      frozen_stale_ = true;
    } else {
      Cancel();
    }
    return msg == WM_POWERBROADCAST ? TRUE : 0;
  }
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_MOUSEACTIVATE:
      return MA_ACTIVATE;
    case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT && mode_ == Mode::Annotating) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd_, &pt);
        UpdateResizeCursor(pt);
        return TRUE;
      }
      break;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd_, &ps);
      Paint(hdc, ps.rcPaint);
      EndPaint(hwnd_, &ps);
      return 0;
    }
    case WM_LBUTTONDOWN: {
      // 若期间有系统弹窗抢走前台，点击遮罩时立刻夺回前景与焦点，防止首次点击失效。
      if (GetForegroundWindow() != hwnd_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
      }
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (text_edit_) {
        RECT er{};
        GetWindowRect(text_edit_, &er);
        POINT sp = pt;
        ClientToScreen(hwnd_, &sp);
        if (sp.x < er.left || sp.x >= er.right || sp.y < er.top ||
            sp.y >= er.bottom) {
          CommitInlineText();
        } else {
          return 0;
        }
      }
      if (mode_ == Mode::Annotating && sel_ok_) {
        const ResizeEdge edge = HitResizeEdge(pt);
        if (edge != ResizeEdge::None) {
          BeginResize(edge, pt);
          return 0;
        }
        if (pt.x >= sel_.left && pt.x < sel_.right && pt.y >= sel_.top &&
            pt.y < sel_.bottom) {
          if (tool_ == Tool::Text) {
            BeginInlineText(pt);
            return 0;
          }
          if (tool_ == Tool::Rect || tool_ == Tool::Ellipse ||
              tool_ == Tool::Arrow || tool_ == Tool::Brush ||
              tool_ == Tool::Mosaic) {
            BeginDraft(tool_, pt);
            SetCapture(hwnd_);
            return 0;
          }
        }
        LeaveAnnotateMode();
        RequestRepaint();
      }
      dragging_ = true;
      start_ = end_ = pt;
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (resizing_) {
        const RECT old_sel = sel_;
        if (ApplyResize(pt)) {
          PlaceToolbar();
          RequestRepaintRects(&old_sel, &sel_);
        }
        return 0;
      }
      if (drawing_ && has_draft_) {
        if (UpdateDraft(pt)) {
          RequestRepaintRects(&sel_, nullptr);
        }
        return 0;
      }
      if (dragging_) {
        if (end_.x != pt.x || end_.y != pt.y) {
          const RECT old_drag{
              (std::min)(start_.x, end_.x), (std::min)(start_.y, end_.y),
              (std::max)(start_.x, end_.x), (std::max)(start_.y, end_.y)};
          end_ = pt;
          const RECT new_drag{
              (std::min)(start_.x, end_.x), (std::min)(start_.y, end_.y),
              (std::max)(start_.x, end_.x), (std::max)(start_.y, end_.y)};
          RequestRepaintRects(&old_drag, &new_drag);
        }
        return 0;
      }
      if (mode_ == Mode::Selecting) {
        const RECT old_hover = hover_;
        const bool old_ok = hover_ok_;
        if (UpdateHover(pt)) {
          if (old_ok != hover_ok_) {
            // 提示胶囊在虚拟屏顶部，不在 hover 脏矩形内；跳变时
            // 全屏重绘一次，否则胶囊残影或不出现。
            RequestRepaint();
          } else {
            // Dirty union only — full-screen invalidate every move caused flicker.
            RequestRepaintRects(old_ok ? &old_hover : nullptr,
                                hover_ok_ ? &hover_ : nullptr);
          }
        }
        return 0;
      }
      if (mode_ == Mode::Annotating) {
        UpdateResizeCursor(pt);
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (resizing_) {
        ApplyResize(pt);
        EndResize();
        RequestRepaint();
        return 0;
      }
      if (drawing_ && has_draft_) {
        UpdateDraft(pt);
        CommitDraft();
        ReleaseCapture();
        return 0;
      }
      if (dragging_) {
        end_ = pt;
        dragging_ = false;
        ReleaseCapture();
        CommitSelection();
        return 0;
      }
      return 0;
    }
    case WM_LBUTTONDBLCLK: {
      if (mode_ == Mode::Annotating && sel_ok_ && !text_edit_ && !drawing_ &&
          !resizing_ && !in_save_dialog_ && tool_ == Tool::None) {
        const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const RECT sel = CurrentSelectionRect();
        if (PtInRect(&sel, pt) && FinishSelection(FinishAction::Copy)) {
          Cancel();
        }
      }
      return 0;
    }
    case WM_RBUTTONUP:
      Cancel();
      return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
      if (wparam == VK_ESCAPE) {
        // WeChat: Esc exits capture. While typing, first Esc only closes the
        // text box; a second Esc (or Esc with no editor) cancels the shot.
        if (text_edit_) {
          CancelInlineText();
          return 0;
        }
        Cancel();
        return 0;
      }
      if (msg == WM_SYSKEYDOWN &&
          !(wparam == VK_LEFT || wparam == VK_RIGHT || wparam == VK_UP ||
            wparam == VK_DOWN)) {
        // Alt+arrow (resize top/left edges) arrives as SYSKEYDOWN and
        // falls through to the arrow handling below; every other
        // Alt chord keeps the old swallow-and-ignore behaviour.
        return 0;
      }
      if (wparam == 'Z' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        UndoAnnotation();
        return 0;
      }
      if (wparam == 'C' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        if (FinishSelection(FinishAction::Copy)) {
          Cancel();
        }
        return 0;
      }
      if (wparam == 'S' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        if (FinishSelection(FinishAction::Save)) {
          Cancel();
        }
        return 0;
      }
      if (wparam == VK_RETURN) {
        if (text_edit_) {
          CommitInlineText();
          return 0;
        }
        if (FinishSelection(FinishAction::Copy)) {
          Cancel();
        }
        return 0;
      }
      // Keyboard selection + tools (AUDIT5 A3). Arrows nudge the
      // selection 1px (Ctrl = 10px), Shift+arrow resizes the
      // right/bottom edges, Alt+arrow the left/top edges. In
      // Selecting mode the first arrow seeds a selection around the
      // cursor so the whole flow works without a drag. Single letters
      // switch annotation tools (tips carry the keys).
      if (!text_edit_ && !drawing_ && !resizing_ && !in_save_dialog_) {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if (wparam == VK_LEFT || wparam == VK_RIGHT || wparam == VK_UP ||
            wparam == VK_DOWN) {
          const int step = ctrl ? 10 : 1;
          const int dx = wparam == VK_LEFT ? -step
                         : wparam == VK_RIGHT ? step
                                              : 0;
          const int dy = wparam == VK_UP ? -step
                         : wparam == VK_DOWN ? step
                                             : 0;
          RECT client{};
          GetClientRect(hwnd_, &client);
          if (!sel_ok_) {
            POINT cur{};
            GetCursorPos(&cur);
            ScreenToClient(hwnd_, &cur);
            const int w0 = (std::min)(480, (std::max)(kMinSel,
                                        static_cast<int>(client.right) / 2));
            const int h0 = (std::min)(320, (std::max)(kMinSel,
                                        static_cast<int>(client.bottom) / 2));
            int x0 = (std::max)(0, (std::min)(static_cast<int>(cur.x) - w0 / 2,
                                              static_cast<int>(client.right) - w0));
            int y0 = (std::max)(0, (std::min)(static_cast<int>(cur.y) - h0 / 2,
                                              static_cast<int>(client.bottom) - h0));
            start_ = {x0, y0};
            end_ = {x0 + w0, y0 + h0};
            dragging_ = false;
            CommitSelection();
            return 0;
          }
          RECT r = sel_;
          if (shift) {
            r.right += dx;
            r.bottom += dy;
          } else if (alt) {
            r.left += dx;
            r.top += dy;
          } else {
            r.left += dx;
            r.right += dx;
            r.top += dy;
            r.bottom += dy;
          }
          // Clamp inside the virtual screen, keep the minimum size.
          if (shift || alt) {
            r.left = (std::max)(client.left, (std::min)(r.left, client.right - kMinSel));
            r.top = (std::max)(client.top, (std::min)(r.top, client.bottom - kMinSel));
            r.right = (std::min)(client.right, (std::max)(r.right, client.left + kMinSel));
            r.bottom = (std::min)(client.bottom, (std::max)(r.bottom, client.top + kMinSel));
            if (r.right - r.left < kMinSel) {
              if (!shift && alt && dx != 0) {
                r.left = r.right - kMinSel;
              } else {
                r.right = r.left + kMinSel;
              }
            }
            if (r.bottom - r.top < kMinSel) {
              if (!shift && alt && dy != 0) {
                r.top = r.bottom - kMinSel;
              } else {
                r.bottom = r.top + kMinSel;
              }
            }
          } else {
            if (r.left < client.left) {
              r.right += client.left - r.left;
              r.left = client.left;
            }
            if (r.top < client.top) {
              r.bottom += client.top - r.top;
              r.top = client.top;
            }
            if (r.right > client.right) {
              r.left -= r.right - client.right;
              r.right = client.right;
            }
            if (r.bottom > client.bottom) {
              r.top -= r.bottom - client.bottom;
              r.bottom = client.bottom;
            }
          }
          r.left = (std::max)(static_cast<int>(client.left),
                              (std::min)(static_cast<int>(r.left),
                                         static_cast<int>(client.right) - kMinSel));
          r.top = (std::max)(static_cast<int>(client.top),
                             (std::min)(static_cast<int>(r.top),
                                        static_cast<int>(client.bottom) - kMinSel));
          if (!RectEqual(r, sel_)) {
            const RECT old_sel = sel_;
            sel_ = r;
            start_ = {sel_.left, sel_.top};
            end_ = {sel_.right, sel_.bottom};
            PlaceToolbar();
            RequestRepaintRects(&old_sel, &sel_);
          }
          return 0;
        }
        if (mode_ == Mode::Annotating && !ctrl && !alt) {
          int cmd = 0;
          switch (wparam) {
            case 'R': cmd = TbRect; break;
            case 'O': cmd = TbEllipse; break;
            case 'A': cmd = TbArrow; break;
            case 'B': cmd = TbBrush; break;
            case 'M': cmd = TbMosaic; break;
            case 'T': cmd = TbText; break;
            case 'C': cmd = TbColor; break;
            case 'W': cmd = TbWidth; break;
            case 'V':
              tool_ = Tool::None;
              if (toolbar_) {
                InvalidateRect(toolbar_, nullptr, FALSE);
              }
              return 0;
            default: break;
          }
          if (cmd) {
            OnToolbarCommand(cmd);
            return 0;
          }
        }
      }
      return 0;
    case WM_CAPTURECHANGED:
      if (reinterpret_cast<HWND>(lparam) != hwnd_) {
        dragging_ = false;
        resizing_ = false;
        drawing_ = false;
        has_draft_ = false;
      }
      return 0;
    case WM_DESTROY:
      UninstallCaptureEscHook(this);
      DestroyInlineText();
      DestroyToolbar();
      hwnd_ = nullptr;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void CaptureOverlay::Paint(HDC hdc, const RECT& dirty) {
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int cw = (std::max)(1, static_cast<int>(rc.right - rc.left));
  const int ch = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

  RECT clip{};
  if (!IntersectRect(&clip, &dirty, &rc) || clip.right <= clip.left ||
      clip.bottom <= clip.top) {
    clip = rc;
  }

  // Reuse backbuffer & compatible DCs — recreating a virtual-screen DIB or DC
  // every mouse-move paints was a primary flicker/latency source.
  if (!back_bmp_ || back_w_ != cw || back_h_ != ch) {
    if (back_dc_ && back_old_) {
      SelectObject(back_dc_, back_old_);
      back_old_ = nullptr;
    }
    if (back_bmp_) {
      DeleteObject(back_bmp_);
      back_bmp_ = nullptr;
    }
    HDC screen = GetDC(nullptr);
    back_bmp_ = CreateCompatibleBitmap(screen ? screen : hdc, cw, ch);
    if (screen) {
      ReleaseDC(nullptr, screen);
    }
    back_w_ = cw;
    back_h_ = ch;
    if (back_dc_ && back_bmp_) {
      back_old_ = SelectObject(back_dc_, back_bmp_);
    }
  }
  if (!back_bmp_) {
    PaintContent(hdc, clip);
    return;
  }
  if (!back_dc_) {
    back_dc_ = CreateCompatibleDC(hdc);
    if (back_dc_) {
      back_old_ = SelectObject(back_dc_, back_bmp_);
    }
  }
  if (!back_dc_) {
    PaintContent(hdc, clip);
    return;
  }
  const int saved = SaveDC(back_dc_);
  IntersectClipRect(back_dc_, clip.left, clip.top, clip.right, clip.bottom);
  PaintContent(back_dc_, clip);
  RestoreDC(back_dc_, saved);
  BitBlt(hdc, clip.left, clip.top, clip.right - clip.left,
         clip.bottom - clip.top, back_dc_, clip.left, clip.top, SRCCOPY);
}

void CaptureOverlay::PaintContent(HDC hdc, const RECT& clip) {
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int cw = rc.right - rc.left;
  const int ch = rc.bottom - rc.top;

  RECT hole{};
  bool have_hole = false;
  if (sel_ok_) {
    hole = sel_;
    have_hole = true;
  } else if (dragging_) {
    hole = {(std::min)(start_.x, end_.x), (std::min)(start_.y, end_.y),
            (std::max)(start_.x, end_.x), (std::max)(start_.y, end_.y)};
    have_hole = true;
  } else if (hover_ok_) {
    hole = hover_;
    have_hole = true;
  }

  if (!src_dc_) {
    src_dc_ = CreateCompatibleDC(hdc);
  }
  HDC mem = src_dc_;
  // Prefer pre-dimmed freeze: 仅拷贝脏矩形 clip 区域，大幅减少全屏带宽占用。
  HBITMAP base = dim_bmp_ ? dim_bmp_ : bkg_bmp_;
  if (mem && base && bkg_w_ > 0 && bkg_h_ > 0) {
    HGDIOBJ old = SelectObject(mem, base);
    if (cw == bkg_w_ && ch == bkg_h_) {
      BitBlt(hdc, clip.left, clip.top, clip.right - clip.left,
             clip.bottom - clip.top, mem, clip.left, clip.top, SRCCOPY);
    } else {
      SetStretchBltMode(hdc, COLORONCOLOR);
      StretchBlt(hdc, 0, 0, cw, ch, mem, 0, 0, bkg_w_, bkg_h_, SRCCOPY);
    }
    SelectObject(mem, old);
    if (dim_bmp_) {
      if (have_hole && bkg_bmp_) {
        // Punch bright hole from pristine freeze (仅拷贝 hole 与 clip 交集).
        RECT bright{};
        if (IntersectRect(&bright, &hole, &clip)) {
          SelectObject(mem, bkg_bmp_);
          const int hl = (std::max)(0, static_cast<int>(bright.left));
          const int ht = (std::max)(0, static_cast<int>(bright.top));
          const int hole_r = (std::min)(cw, static_cast<int>(bright.right));
          const int hb = (std::min)(ch, static_cast<int>(bright.bottom));
          const int hw = hole_r - hl;
          const int hh = hb - ht;
          if (hw > 0 && hh > 0) {
            if (cw == bkg_w_ && ch == bkg_h_) {
              BitBlt(hdc, hl, ht, hw, hh, mem, hl, ht, SRCCOPY);
            } else {
              const int sx = hl * bkg_w_ / cw;
              const int sy = ht * bkg_h_ / ch;
              const int sw = hw * bkg_w_ / cw;
              const int sh = hh * bkg_h_ / ch;
              StretchBlt(hdc, hl, ht, hw, hh, mem, sx, sy, sw, sh, SRCCOPY);
            }
          }
          SelectObject(mem, old);
        }
      }
    } else if (bkg_bmp_) {
      // Fallback: live dim if prebuild failed.
      HRGN dim = CreateRectRgn(0, 0, cw, ch);
      if (have_hole) {
        HRGN hole_rgn =
            CreateRectRgn(hole.left, hole.top, hole.right, hole.bottom);
        CombineRgn(dim, dim, hole_rgn, RGN_DIFF);
        DeleteObject(hole_rgn);
      }
      DimRegion(hdc, dim, cw, ch);
      DeleteObject(dim);
    }
  } else {
    HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(hdc, &clip, black);
    DeleteObject(black);
  }

  if (have_hole) {
    theme_surface::Palette pal;
    const bool themed = theme_surface::CurrentPalette(&pal);
    const COLORREF sel_c = themed ? pal.accent : RGB(7, 193, 96);
    HPEN outer = CreatePen(
        PS_SOLID, 1,
        themed ? theme_surface::Blend(sel_c, RGB(0, 0, 0), 0.35f)
               : RGB(0, 120, 60));
    HGDIOBJ old_pen = SelectObject(hdc, outer);
    HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, hole.left, hole.top, hole.right, hole.bottom);
    HPEN pen = CreatePen(PS_SOLID, 2, sel_c);
    SelectObject(hdc, pen);
    Rectangle(hdc, hole.left + 1, hole.top + 1, hole.right - 1,
              hole.bottom - 1);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
    DeleteObject(outer);

    if (sel_ok_ || dragging_) {
      const POINT corners[4] = {
          {hole.left, hole.top},
          {hole.right - 1, hole.top},
          {hole.left, hole.bottom - 1},
          {hole.right - 1, hole.bottom - 1},
      };
      // A 精修：圆角手柄（白底+accent 边），命中几何不变。
      const POINT mids[4] = {
          {(hole.left + hole.right) / 2, hole.top},
          {(hole.left + hole.right) / 2, hole.bottom - 1},
          {hole.left, (hole.top + hole.bottom) / 2},
          {hole.right - 1, (hole.top + hole.bottom) / 2},
      };
      {
        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const Gdiplus::REAL hs = static_cast<Gdiplus::REAL>(kHandle + 2);
        const Gdiplus::REAL hr = 3.f;
        Gdiplus::SolidBrush fill(Gdiplus::Color(255, 255, 255, 255));
        Gdiplus::Pen edge(GpColor(sel_c), 1.6f);
        auto draw_handle = [&](POINT c) {
          const Gdiplus::REAL x = static_cast<Gdiplus::REAL>(c.x) - hs * 0.5f;
          const Gdiplus::REAL y = static_cast<Gdiplus::REAL>(c.y) - hs * 0.5f;
          Gdiplus::GraphicsPath p;
          p.AddArc(x, y, hr * 2, hr * 2, 180.f, 90.f);
          p.AddArc(x + hs - hr * 2, y, hr * 2, hr * 2, 270.f, 90.f);
          p.AddArc(x + hs - hr * 2, y + hs - hr * 2, hr * 2, hr * 2, 0.f,
                   90.f);
          p.AddArc(x, y + hs - hr * 2, hr * 2, hr * 2, 90.f, 90.f);
          p.CloseFigure();
          g.FillPath(&fill, &p);
          g.DrawPath(&edge, &p);
        };
        for (const POINT& c : corners) {
          draw_handle(c);
        }
        for (const POINT& c : mids) {
          draw_handle(c);
        }
      }
    }

    {
      // A 精修：尺寸徽标改主题胶囊（bg_mid 底+ink 字+edge 边），
      // 不再写死深色方角；绘制仍在选区脏矩形邻域内。
      const int w = hole.right - hole.left;
      const int h = hole.bottom - hole.top;
      wchar_t label[64];
      swprintf_s(label, L"%d × %d", w, h);
      HFONT font = CreateFontW(
          -TbSx(12), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
      HGDIOBJ old_font = font ? SelectObject(hdc, font) : nullptr;
      SIZE sz{};
      GetTextExtentPoint32W(hdc, label, static_cast<int>(wcslen(label)), &sz);
      const int pad_x = TbSx(10);
      const int pad_y = TbSx(4);
      const int bw = sz.cx + pad_x * 2;
      const int bh = sz.cy + pad_y * 2;
      int bx = hole.left;
      int by = hole.top - bh - TbSx(6);
      if (by < rc.top) {
        by = hole.top + TbSx(6);
      }
      if (bx + bw > rc.right) {
        bx = rc.right - bw;
      }
      RECT badge{bx, by, bx + bw, by + bh};
      {
        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const Gdiplus::REAL rad = static_cast<Gdiplus::REAL>(bh) * 0.5f;
        Gdiplus::GraphicsPath p;
        const Gdiplus::REAL x = static_cast<Gdiplus::REAL>(bx);
        const Gdiplus::REAL y = static_cast<Gdiplus::REAL>(by);
        const Gdiplus::REAL fw = static_cast<Gdiplus::REAL>(bw);
        const Gdiplus::REAL fh = static_cast<Gdiplus::REAL>(bh);
        p.AddArc(x, y, rad * 2, rad * 2, 180.f, 90.f);
        p.AddArc(x + fw - rad * 2, y, rad * 2, rad * 2, 270.f, 90.f);
        p.AddArc(x + fw - rad * 2, y + fh - rad * 2, rad * 2, rad * 2, 0.f,
                 90.f);
        p.AddArc(x, y + fh - rad * 2, rad * 2, rad * 2, 90.f, 90.f);
        p.CloseFigure();
        Gdiplus::SolidBrush fill(
            themed ? GpColor(pal.bg_mid, 242)
                   : Gdiplus::Color(242, 45, 45, 45));
        g.FillPath(&fill, &p);
        Gdiplus::Pen edge(
            themed ? Gdiplus::Color(static_cast<BYTE>(pal.edge >> 24),
                                    static_cast<BYTE>(pal.edge >> 16),
                                    static_cast<BYTE>(pal.edge >> 8),
                                    static_cast<BYTE>(pal.edge))
                   : Gdiplus::Color(255, 90, 90, 90),
            1.f);
        g.DrawPath(&edge, &p);
      }
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, themed ? pal.ink : RGB(255, 255, 255));
      DrawTextW(hdc, label, -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
      if (old_font) {
        SelectObject(hdc, old_font);
      }
      if (font) {
        DeleteObject(font);
      }
    }
  }

  if (sel_ok_) {
    DrawAnnotations(hdc);
  }

  if (mode_ == Mode::Selecting && !dragging_ && !hover_ok_) {
    // A 精修：提示改主题胶囊（裸白字在亮桌面上看不清）。
    const wchar_t* text =
        L"拖拽选区 · 悬停窗口单击 · 松手后标注 · Ctrl+C 复制 · Esc 取消";
    theme_surface::Palette pal;
    const bool themed = theme_surface::CurrentPalette(&pal);
    HFONT font = CreateFontW(
        -TbSx(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HGDIOBJ old_font = font ? SelectObject(hdc, font) : nullptr;
    SIZE sz{};
    GetTextExtentPoint32W(hdc, text, static_cast<int>(wcslen(text)), &sz);
    const int bw = sz.cx + TbSx(36);
    const int bh = sz.cy + TbSx(14);
    const int bx = rc.left + ((rc.right - rc.left) - bw) / 2;
    const int by = rc.top + TbSx(24);
    RECT hint{bx, by, bx + bw, by + bh};
    {
      Gdiplus::Graphics g(hdc);
      g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      const Gdiplus::REAL rad = static_cast<Gdiplus::REAL>(bh) * 0.5f;
      const Gdiplus::REAL x = static_cast<Gdiplus::REAL>(bx);
      const Gdiplus::REAL y = static_cast<Gdiplus::REAL>(by);
      const Gdiplus::REAL fw = static_cast<Gdiplus::REAL>(bw);
      const Gdiplus::REAL fh = static_cast<Gdiplus::REAL>(bh);
      Gdiplus::GraphicsPath p;
      p.AddArc(x, y, rad * 2, rad * 2, 180.f, 90.f);
      p.AddArc(x + fw - rad * 2, y, rad * 2, rad * 2, 270.f, 90.f);
      p.AddArc(x + fw - rad * 2, y + fh - rad * 2, rad * 2, rad * 2, 0.f,
               90.f);
      p.AddArc(x, y + fh - rad * 2, rad * 2, rad * 2, 90.f, 90.f);
      p.CloseFigure();
      Gdiplus::SolidBrush fill(themed ? GpColor(pal.bg_mid, 238)
                                      : Gdiplus::Color(238, 45, 45, 45));
      g.FillPath(&fill, &p);
      Gdiplus::Pen edge(
          themed ? Gdiplus::Color(static_cast<BYTE>(pal.edge >> 24),
                                  static_cast<BYTE>(pal.edge >> 16),
                                  static_cast<BYTE>(pal.edge >> 8),
                                  static_cast<BYTE>(pal.edge))
                 : Gdiplus::Color(255, 90, 90, 90),
          1.f);
      g.DrawPath(&edge, &p);
    }
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, themed ? pal.ink : RGB(255, 255, 255));
    DrawTextW(hdc, text, -1, &hint, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (old_font) {
      SelectObject(hdc, old_font);
    }
    if (font) {
      DeleteObject(font);
    }
  }
}
