#include "public_host.h"

#include "desktop_shell.h"
#include "display_geom.h"
#include "fence_keys.h"
#include "i18n.h"
#include "icon_actions.h"
#include "icon_reuse_guard.h"
#include "log.h"
#include "namespace_icons.h"
#include "ole_drag.h"
#include "organize_suppress.h"
#include "paths_util.h"
#include "pin_store.h"
#include "shell_clipboard.h"
#include "shell_context_menu.h"
#include "toast.h"

#include <Shellapi.h>
#include <ShlObj.h>
#include <commctrl.h>
#include <imm.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "imm32.lib")

namespace {
constexpr wchar_t kClass[] = L"DeskTidyNativePublic";
constexpr wchar_t kMarqueeClass[] = L"DeskTidyNativeMarquee";
// Design @96 DPI — Layout() scales with the host monitor.
constexpr int kMargin0 = 20;
constexpr int kGapX0 = 0;
constexpr int kGapY0 = 6;
// Fences / Explorer loose icons have no host title chrome. A dark header plate
// used to appear as a「黑影」above unpinned floats (especially near top-left).
constexpr int kHeaderH = 0;
constexpr int kExtPublicRefresh = 1;
constexpr int kExtPublicMovePage = 2;
constexpr int kExtPublicAlignGrid = 3;
// Icon zoom on loose floats: same 15pp steps and range as the fence zoom.
constexpr int kExtPublicZoomIn = 4;
constexpr int kExtPublicZoomOut = 5;
constexpr int kExtPublicZoomReset = 6;
constexpr int kExtPublicSettings = 7;
constexpr int kExtPublicNewFence = 8;
constexpr int kExtPublicOrganize = 9;
constexpr int kExtPublicDeskNote = 10;
constexpr int kDragThreshold = 6;
bool g_reg = false;
ULONG_PTR g_gdiplus = 0;

void EnsureGdiplus() {
  if (g_gdiplus) {
    return;
  }
  Gdiplus::GdiplusStartupInput input;
  Gdiplus::GdiplusStartup(&g_gdiplus, &input, nullptr);
}

// DrawIconEx straight into the 32bpp ULW bitmap leaves alpha at 0 for the
// glyph pixels, so UpdateOverlayLayered(ULW_ALPHA) made the float icons fully
// transparent: only the header plate showed and clicks missed the icons.
// Compose through a premultiplied GDI+ bitmap (same approach as
// fence_window's DrawIconSharp, duplicated here to avoid a shared header
// change while that file is in flux).
// Builds an owned premultiplied 32bpp bitmap for `icon` drawn at `dest`
// (source size = the icon's native color width clamped to [dest, 256]).
// Returns nullptr on failure; the caller owns the returned Gdiplus::Bitmap.
Gdiplus::Bitmap* BuildPremultipliedIcon(HICON icon, int dest) {
  if (!icon || dest <= 0) {
    return nullptr;
  }
  ICONINFO ii{};
  int src = dest;
  if (GetIconInfo(icon, &ii)) {
    BITMAP bm{};
    if (ii.hbmColor && GetObject(ii.hbmColor, sizeof(bm), &bm) == sizeof(bm) &&
        bm.bmWidth > 0) {
      src = bm.bmWidth;
    }
    if (ii.hbmColor) {
      DeleteObject(ii.hbmColor);
    }
    if (ii.hbmMask) {
      DeleteObject(ii.hbmMask);
    }
  }
  // Match fence_window: native-size DrawIconEx, then bicubic to dest×dest.
  // Never draw below dest; never cap to dest*2 (that used StretchBlt smear).
  src = (std::max)(dest, (std::min)(src, 256));

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = src;
  bmi.bmiHeader.biHeight = -src;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return nullptr;
  }
  HGDIOBJ old = SelectObject(mem, dib);
  std::memset(bits, 0, static_cast<size_t>(src) * static_cast<size_t>(src) * 4);
  DrawIconEx(mem, 0, 0, icon, src, src, 0, nullptr, DI_NORMAL);
  auto* px = static_cast<BYTE*>(bits);
  const int n = src * src;
  for (int i = 0; i < n; ++i) {
    BYTE* p = px + i * 4;
    BYTE a = p[3];
    if (a == 0 && (p[0] | p[1] | p[2])) {
      a = 255;
    }
    if (src != dest) {
      if (a > 0 && a < 255) {
        p[0] = static_cast<BYTE>((std::min)(255, (p[0] * 255) / a));
        p[1] = static_cast<BYTE>((std::min)(255, (p[1] * 255) / a));
        p[2] = static_cast<BYTE>((std::min)(255, (p[2] * 255) / a));
      }
    }
    p[3] = a;
  }
  Gdiplus::Bitmap* out = new Gdiplus::Bitmap(dest, dest, PixelFormat32bppPARGB);
  {
    Gdiplus::Graphics g2(out);
    g2.Clear(Gdiplus::Color(0, 0, 0, 0));
    if (src == dest) {
      Gdiplus::Bitmap ref(src, src, src * 4, PixelFormat32bppPARGB,
                          static_cast<BYTE*>(bits));
      g2.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
      g2.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
      g2.DrawImage(&ref, 0, 0, dest, dest);
    } else {
      Gdiplus::Bitmap ref(src, src, src * 4, PixelFormat32bppARGB,
                          static_cast<BYTE*>(bits));
      g2.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
      g2.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      g2.DrawImage(&ref, 0, 0, dest, dest);
    }
  }
  SelectObject(mem, old);
  DeleteObject(dib);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return out;
}

// Explorer/DefView: icon label color follows wallpaper luminance (light desk →
// near-black ink; dark desk → white ink), with a soft opposing glow.
COLORREF ReadDesktopSolidBackground() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_READ,
                    &key) != ERROR_SUCCESS) {
    return RGB(0, 0, 0);
  }
  wchar_t buf[64] = {};
  DWORD type = 0;
  DWORD bytes = sizeof(buf);
  const LONG rc =
      RegQueryValueExW(key, L"Background", nullptr, &type,
                       reinterpret_cast<LPBYTE>(buf), &bytes);
  RegCloseKey(key);
  if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
    return RGB(0, 0, 0);
  }
  int r = 0;
  int g = 0;
  int b = 0;
  if (swscanf_s(buf, L"%d %d %d", &r, &g, &b) != 3) {
    return RGB(0, 0, 0);
  }
  return RGB(r, g, b);
}

int SampleWallpaperLuminance() {
  wchar_t path[MAX_PATH] = {};
  SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0);
  if (path[0] && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
    Gdiplus::Bitmap bmp(path);
    if (bmp.GetLastStatus() == Gdiplus::Ok && bmp.GetWidth() > 0 &&
        bmp.GetHeight() > 0) {
      const UINT w = bmp.GetWidth();
      const UINT h = bmp.GetHeight();
      // Sparse grid — enough for light/dark decision, cheap on 4K photos.
      double sum = 0;
      int n = 0;
      for (UINT y = h / 10; y < h && n < 64; y += (std::max)(1u, h / 8)) {
        for (UINT x = w / 10; x < w && n < 64; x += (std::max)(1u, w / 8)) {
          Gdiplus::Color c;
          if (bmp.GetPixel(static_cast<INT>(x), static_cast<INT>(y), &c) !=
              Gdiplus::Ok) {
            continue;
          }
          // Rec. 601 luma.
          sum += 0.299 * c.GetR() + 0.587 * c.GetG() + 0.114 * c.GetB();
          ++n;
        }
      }
      if (n > 0) {
        return static_cast<int>(sum / n);
      }
    }
  }
  const COLORREF solid = ReadDesktopSolidBackground();
  return static_cast<int>(0.299 * GetRValue(solid) + 0.587 * GetGValue(solid) +
                          0.114 * GetBValue(solid));
}

bool DesktopCaptionUseDarkInk() {
  static ULONGLONG s_tick = 0;
  static wchar_t s_path[MAX_PATH] = {};
  static bool s_dark_ink = false;
  const ULONGLONG now = GetTickCount64();
  // Check the TTL BEFORE the SPI call: this runs per caption on every Paint
  // (rubber-band storms repaint at 60fps), and SystemParametersInfoW is a
  // win32k round-trip — N captions × N frames was N syscalls per frame.
  if (s_tick != 0 && now - s_tick < 3000) {
    return s_dark_ink;
  }
  wchar_t path[MAX_PATH] = {};
  SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0);
  wcscpy_s(s_path, path);
  s_tick = now;
  // Explorer threshold sits near mid-grey; bias slightly toward dark ink so
  // pale wallpapers match black desktop labels.
  s_dark_ink = SampleWallpaperLuminance() >= 140;
  return s_dark_ink;
}

void DrawExplorerCaption(Gdiplus::Graphics& g, const std::wstring& text,
                         const Gdiplus::RectF& box, const Gdiplus::Font& font,
                         const Gdiplus::StringFormat& fmt,
                         BYTE opacity = 255) {
  if (text.empty()) {
    return;
  }
  const bool dark_ink = DesktopCaptionUseDarkInk();
  const BYTE glow_a =
      static_cast<BYTE>((110 * static_cast<int>(opacity)) / 255);
  const BYTE ink_a = opacity;
  const BYTE glow = dark_ink ? 255 : 0;
  Gdiplus::SolidBrush glow_br(Gdiplus::Color(glow_a, glow, glow, glow));
  Gdiplus::SolidBrush ink_br(
      dark_ink ? Gdiplus::Color(ink_a, 0, 0, 0)
               : Gdiplus::Color(ink_a, 255, 255, 255));
  auto paint_at = [&](float dx, float dy) {
    Gdiplus::RectF r = box;
    r.X += dx;
    r.Y += dy;
    g.DrawString(text.c_str(), -1, &font, r, &fmt, &glow_br);
  };
  // 4-direction glow + main ink (Explorer drop-shadow readability).
  paint_at(-1.f, 0.f);
  paint_at(1.f, 0.f);
  paint_at(0.f, -1.f);
  paint_at(0.f, 1.f);
  g.DrawString(text.c_str(), -1, &font, box, &fmt, &ink_br);
}

std::wstring PublicLowerPath(std::wstring s) {
  for (auto& c : s) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  return s;
}

// Cut-path set cached by clipboard sequence (same idea as fence Present).
DWORD g_public_cut_seq = 0xFFFFFFFF;
std::unordered_set<std::wstring> g_public_cut_set;

const std::unordered_set<std::wstring>& PublicCutPathSet() {
  const DWORD seq = GetClipboardSequenceNumber();
  if (seq != g_public_cut_seq) {
    g_public_cut_seq = seq;
    g_public_cut_set.clear();
    std::vector<std::wstring> files;
    bool cut = false;
    if (ClipboardGetFilesWithEffect(&files, &cut) && cut) {
      for (auto& p : files) {
        g_public_cut_set.insert(PublicLowerPath(std::move(p)));
      }
    }
  }
  return g_public_cut_set;
}
}  // namespace

void PublicHost::ClearIconCache() {
  for (auto& kv : icon_cache_) {
    delete kv.second;
  }
  icon_cache_.clear();
}

void PublicHost::DrawIconCached(Gdiplus::Graphics& g, HICON icon, int x, int y,
                                int dest, BYTE opacity) {
  if (!icon || dest <= 0) {
    return;
  }
  const IconCacheKey key{icon, dest};
  auto it = icon_cache_.find(key);
  Gdiplus::Bitmap* bmp = nullptr;
  if (it == icon_cache_.end()) {
    // Bounded layer cache (AUDIT5 P2): evict a batch before inserting
    // past the cap instead of growing for the process lifetime.
    iconreuse::TrimLayerIconCache(
        &icon_cache_, [](Gdiplus::Bitmap* b) { delete b; });
    bmp = BuildPremultipliedIcon(icon, dest);
    if (!bmp) {
      return;
    }
    icon_cache_.emplace(key, bmp);
  } else {
    bmp = it->second;
  }
  // Override Paint's HighQualityBicubic — PARGB 1:1 must stay nearest.
  const Gdiplus::InterpolationMode prev = g.GetInterpolationMode();
  const Gdiplus::PixelOffsetMode prev_px = g.GetPixelOffsetMode();
  g.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
  g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
  if (opacity >= 255) {
    g.DrawImage(bmp, x, y, dest, dest);
  } else {
    // PARGB cut ghost ≈0.42: scale RGB+A together (alpha-only matrix fringe).
    const Gdiplus::REAL a = static_cast<Gdiplus::REAL>(opacity) / 255.f;
    Gdiplus::ColorMatrix cm = {
        {{a, 0, 0, 0, 0},
         {0, a, 0, 0, 0},
         {0, 0, a, 0, 0},
         {0, 0, 0, a, 0},
         {0, 0, 0, 0, 1}}};
    Gdiplus::ImageAttributes attrs;
    attrs.SetColorMatrix(&cm, Gdiplus::ColorMatrixFlagsDefault,
                         Gdiplus::ColorAdjustTypeBitmap);
    const Gdiplus::Rect dest_rc(x, y, dest, dest);
    g.DrawImage(bmp, dest_rc, 0, 0, dest, dest, Gdiplus::UnitPixel, &attrs);
  }
  g.SetInterpolationMode(prev);
  g.SetPixelOffsetMode(prev_px);
}

bool PublicHost::Create(HINSTANCE instance) {
  if (!g_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;  // Explorer: double-click opens floats.
    wc.lpfnWndProc = PublicHost::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    g_reg = true;
  }
  metrics_ = QueryIconGridMetrics();
  // Initial seat: start where the user is working; Reflow() re-clamps later.
  POINT create_cursor{};
  GetCursorPos(&create_cursor);
  const RECT work = WorkAreaAtPoint(create_cursor);
  const int margin = ScalePxForDpi(kMargin0, SystemDpi());
  // Drop NOACTIVATE so Del/F2 work after click (Explorer DefView activates too).
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_LAYERED, kClass, L"Public", WS_POPUP,
      work.left + margin, work.top + margin, metrics_.cell_w,
      kHeaderH + metrics_.cell_h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  EnsureDropTarget();
  return true;
}

void PublicHost::EnsureDropTarget() {
  if (!hwnd_ || drop_target_) {
    return;
  }
  drop_target_ = new PathDropTarget(
      [this](const std::vector<std::wstring>& paths, DWORD proposed) -> DWORD {
        // Explorer: drop onto a float folder icon → import into that folder.
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd_, &pt);
        const int hit = HitTest(pt.x, pt.y);
        std::wstring into;
        if (hit >= 0 && hit < static_cast<int>(slots_.size())) {
          const std::wstring& p = slots_[static_cast<size_t>(hit)].item.path;
          // Explorer: drop on Recycle Bin float → delete, never import.
          const std::wstring clsid = GetLnkNamespaceClsid(p);
          if (clsid == L"{645FF040-5081-101B-9F08-00AA002F954E}") {
            const IconFsResult del_res = RecycleShellPaths(hwnd_, paths);
            std::vector<std::wstring> removed;
            for (const auto& src : paths) {
              if (del_res == IconFsResult::Ok ||
                  GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
                removed.push_back(src);
              }
            }
            if (!removed.empty()) {
              NotifyRemovedPaths(removed);
              if (on_refresh_) {
                on_refresh_();
              }
            }
            return del_res == IconFsResult::Ok ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
          }
          const DWORD attr = GetFileAttributesW(p.c_str());
          if (attr != INVALID_FILE_ATTRIBUTES &&
              (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            into = p;
          }
        }
        auto land_into = [&](const std::wstring& dest_dir) -> DWORD {
          if (dest_dir.empty()) {
            return DROPEFFECT_NONE;
          }
          const bool want_link =
              proposed == DROPEFFECT_LINK || WantDropLinkEffect();
          const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
          const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
          int ok = 0;
          int moved = 0;
          std::vector<std::wstring> moved_paths;
          moved_paths.reserve(paths.size());
          for (const auto& src : paths) {
            // Explorer: refuse folder→self and folder→own child.
            if (src.empty() || _wcsicmp(src.c_str(), dest_dir.c_str()) == 0 ||
                IsStrictPathPrefix(src, dest_dir)) {
              continue;
            }
            std::wstring dest;
            if (want_link) {
              if (CreateShortcutIntoDir(hwnd_, src, dest_dir, &dest)) {
                ++ok;
              }
              continue;
            }
            bool move = SameVolume(src, dest_dir);
            if (ctrl && !shift) {
              move = false;
            } else if (shift && !ctrl) {
              move = true;
            }
            bool actually_moved = false;
            if (MoveOrCopyFileIntoDir(hwnd_, src, dest_dir, move, &dest,
                                      &actually_moved)) {
              ++ok;
              if (actually_moved) {
                ++moved;
                moved_paths.push_back(src);
              }
            }
          }
          // Moved off the float seat — drop placement/pin immediately.
          if (!moved_paths.empty()) {
            NotifyRemovedPaths(moved_paths);
          }
          if (on_refresh_) {
            on_refresh_();
          }
          if (ok <= 0) {
            return DROPEFFECT_NONE;
          }
          if (want_link) {
            return DROPEFFECT_LINK;
          }
          return (moved == ok) ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        };
        if (!into.empty()) {
          return land_into(into);
        }
        if (on_paths_dropped_) {
          return on_paths_dropped_(paths);
        }
        // Fallback: Explorer same-volume MOVE / cross-volume COPY / Alt→LINK.
        PWSTR desk_raw = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) ||
            !desk_raw) {
          return DROPEFFECT_NONE;
        }
        const std::wstring desk = desk_raw;
        CoTaskMemFree(desk_raw);
        return land_into(desk);
      });
  // AIGC START
  drop_target_->SetFileDropSemantics(FileDropSemantics::Physical);
  drop_target_->SetDestDirProvider([this]() -> std::wstring {
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(hwnd_, &pt);
    const int hit = HitTest(pt.x, pt.y);
    if (hit >= 0 && hit < static_cast<int>(slots_.size())) {
      const std::wstring& p = slots_[static_cast<size_t>(hit)].item.path;
      if (GetLnkNamespaceClsid(p) ==
          L"{645FF040-5081-101B-9F08-00AA002F954E}") {
        return {};  // Recycle → PreferMove delete via Drop, not FO into dir
      }
      const DWORD attr = GetFileAttributesW(p.c_str());
      if (attr != INVALID_FILE_ATTRIBUTES &&
          (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return p;
      }
    }
    PWSTR desk_raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) ||
        !desk_raw) {
      return {};
    }
    std::wstring desk = desk_raw;
    CoTaskMemFree(desk_raw);
    return desk;
  });
  // AIGC END
  if (!RegisterPathDropTarget(hwnd_, drop_target_)) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
  SetPublicDropSinkHitFn([this](POINT screen_pt) -> bool {
    if (!hwnd_ || !IsWindowVisible(hwnd_)) {
      return false;
    }
    POINT cp = screen_pt;
    ScreenToClient(hwnd_, &cp);
    const int hit = HitTest(cp.x, cp.y);
    if (hit < 0 || hit >= static_cast<int>(slots_.size())) {
      return false;
    }
    if (IsSelected(hit)) {
      return false;
    }
    const std::wstring& p = slots_[static_cast<size_t>(hit)].item.path;
    if (GetLnkNamespaceClsid(p) == L"{645FF040-5081-101B-9F08-00AA002F954E}") {
      return true;
    }
    const DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES &&
           (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
  });
}

void PublicHost::EnsureCaptionFonts(int dpi) {
  if (dpi <= 0) {
    dpi = SystemDpi();
  }
  EnsureGdiplus();
  if (!caption_family_) {
    caption_family_ = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
  }
  if (!caption_font_ || caption_font_dpi_ != dpi) {
    delete caption_font_;
    const Gdiplus::FontFamily* face =
        caption_family_->IsAvailable()
            ? caption_family_
            : Gdiplus::FontFamily::GenericSansSerif();
    // Same DPI as the caption metrics in HitTest/IconLabelRect: a 12px font on
    // a 150% display painted 12 physical px while its hit band was scaled.
    caption_font_ = new Gdiplus::Font(
        face, static_cast<Gdiplus::REAL>(ScalePxForDpi(12, dpi)),
        Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    caption_font_dpi_ = dpi;
  }
  if (!caption_fmt_) {
    caption_fmt_ = new Gdiplus::StringFormat();
    caption_fmt_->SetAlignment(Gdiplus::StringAlignmentCenter);
    caption_fmt_->SetLineAlignment(Gdiplus::StringAlignmentNear);
    caption_fmt_->SetTrimming(Gdiplus::StringTrimmingEllipsisWord);
    caption_fmt_->SetFormatFlags(Gdiplus::StringFormatFlagsLineLimit);
  }
}

void PublicHost::ReleaseCaptionFonts() {
  delete caption_fmt_;
  caption_fmt_ = nullptr;
  delete caption_font_;
  caption_font_ = nullptr;
  delete caption_family_;
  caption_family_ = nullptr;
  caption_font_dpi_ = 0;
}

void PublicHost::InvalidateDpiCaches() {
  // Caption font + the premultiplied icon bitmaps are both sized in physical
  // pixels; both are stale once the host lands on a monitor with another DPI.
  ReleaseCaptionFonts();
  ClearIconCache();
}

void PublicHost::Destroy() {
  // The global OLE drag hook captures `this`; clear it before teardown or a
  // drag started afterwards calls into freed memory.
  SetPublicDropSinkHitFn({});
  if (GetFenceKeyTarget() == hwnd_) {
    ClearFenceKeyTarget();
  }
  if (rename_edit_) {
    FinishInlineRename(false);
  }
  if (tip_) {
    DestroyWindow(tip_);
    tip_ = nullptr;
  }
  tip_index_ = -1;
  tip_text_.clear();
  HideMarqueeBand();
  if (marquee_hwnd_ && IsWindow(marquee_hwnd_)) {
    DestroyWindow(marquee_hwnd_);
  }
  marquee_hwnd_ = nullptr;
  ReleaseMarqueeBuffer();
  ClearRubberBaseCache();
  ReleasePresentBuffer();
  ReleaseCaptionFonts();
  ClearIconCache();
  for (auto& s : slots_) {
    if (s.icon) {
      DestroyIcon(s.icon);
    }
  }
  slots_.clear();
  rubber_ = false;
  if (hwnd_) {
    RevokePathDropTarget(hwnd_);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  if (drop_target_) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
}

void PublicHost::Show() { SetVisible(true); }

void PublicHost::Hide() { SetVisible(false); }

void PublicHost::ReleaseCaptureSelf() {
  if (GetCapture() != hwnd_) {
    return;
  }
  self_releasing_capture_ = true;
  ReleaseCapture();
  self_releasing_capture_ = false;
}

void PublicHost::NotifyRemovedPaths(const std::vector<std::wstring>& paths) {
  if (paths.empty()) {
    return;
  }
  if (on_removed_batch_) {
    on_removed_batch_(paths);
    return;
  }
  if (on_removed_) {
    for (const auto& p : paths) {
      on_removed_(p);
    }
  }
}

void PublicHost::BeginDeferPresent() { defer_present_ = true; }

void PublicHost::EndDeferPresent() { defer_present_ = false; }

void PublicHost::ForceRemapPresent() {
  if (!hwnd_ || slots_.empty()) {
    return;
  }
  defer_present_ = false;
  want_visible_ = true;
  int drawable = 0;
  for (const auto& s : slots_) {
    if (s.icon) {
      ++drawable;
    }
  }
  if (drawable <= 0) {
    LogLine(L"[public] ForceRemapPresent abort slots=%d drawable=0",
            static_cast<int>(slots_.size()));
    return;
  }
  // Stay hidden while repairing the layered surface — toggling WS_EX_LAYERED
  // while visible caused the flash; skipping the reset left Win11 blank ULW.
  if (IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
    ShowWindow(hwnd_, SW_HIDE);
  }
  if (!IsAttachedToDesktop(hwnd_)) {
    if (!AttachOverlayToDesktop(hwnd_, /*show=*/false)) {
      ForceAttachOverlayToDesktop(hwnd_, /*show=*/false);
    }
  }
  {
    const LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_LAYERED);
  }
  ReleasePresentBuffer();
  layer_dirty_ = true;
  // One visible transition: map then blit (pixels ready on first frame).
  ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  RaiseOverlayInDesktopBand(hwnd_);
  Present();
}

void PublicHost::ApplyVisibility() {
  if (!hwnd_) {
    return;
  }
  // Hide when nothing can actually be drawn: an empty slot list, or slots
  // whose icon failed to load. Either case used to leave a bare header plate
  // floating over the wallpaper that also swallowed clicks.
  bool drawable = false;
  for (const auto& s : slots_) {
    if (s.icon) {
      drawable = true;
      break;
    }
  }
  if (!want_visible_ || slots_.empty() || !drawable) {
    ShowWindow(hwnd_, SW_HIDE);
    return;
  }
  // During OLE-unpin defer: keep hidden + dirty. Mapping an empty ULW first
  // then Present was the visible flash; Reveal does one Show+Present.
  if (defer_present_) {
    layer_dirty_ = true;
    return;
  }
  // Map first, then ULW — never UpdateLayeredWindow while hidden (Win11
  // blank-after-Show; click Present was the only recovery).
  if (IsIconic(hwnd_)) {
    ShowWindow(hwnd_, SW_RESTORE);
  } else if (!IsWindowVisible(hwnd_)) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();  // no-op when already seated (avoids page flash)
  Present();
}

void PublicHost::SetVisible(bool on) {
  want_visible_ = on;
  ApplyVisibility();
}

void PublicHost::AttachToDesktopLayer() {
  if (!hwnd_) {
    return;
  }
  // Fences keepalive: Raise only when Z-order actually needs a move.
  if (!AttachOverlayToDesktop(hwnd_, true)) {
    ForceAttachOverlayToDesktop(hwnd_, true);
  }
  RaiseOverlayInDesktopBand(hwnd_);
}

void PublicHost::SetBlockedRects(std::vector<RECT> rects) {
  blocked_ = std::move(rects);
}

void PublicHost::Reflow() {
  if (!hwnd_ || slots_.empty()) {
    return;
  }
  Layout();
  ApplyVisibility();
}

void PublicHost::SetPlacements(FloatPlacementMap placements) {
  placements_ = std::move(placements);
}

void PublicHost::SetItems(std::vector<DesktopItem> items) {
  if (rename_edit_) {
    FinishInlineRename(false);
  }
  std::unordered_set<std::wstring> prev_sel_keys;
  std::wstring prev_anchor_key;
  std::wstring prev_focus_key;
  for (size_t i = 0; i < slots_.size() && i < selected_.size(); ++i) {
    if (selected_[i] && !slots_[i].item.path.empty()) {
      prev_sel_keys.insert(NormalizePinKey(slots_[i].item.path));
    }
  }
  if (selection_anchor_ >= 0 &&
      selection_anchor_ < static_cast<int>(slots_.size()) &&
      !slots_[static_cast<size_t>(selection_anchor_)].item.path.empty()) {
    prev_anchor_key = NormalizePinKey(
        slots_[static_cast<size_t>(selection_anchor_)].item.path);
  }
  if (selection_focus_ >= 0 &&
      selection_focus_ < static_cast<int>(slots_.size()) &&
      !slots_[static_cast<size_t>(selection_focus_)].item.path.empty()) {
    prev_focus_key = NormalizePinKey(
        slots_[static_cast<size_t>(selection_focus_)].item.path);
  }
  // Premultiplied bitmap cache is keyed by HICON — clear only when icons are
  // replaced/destroyed so same-seat desktop watches keep warm Present caches.
  std::vector<DesktopItem> before;
  before.reserve(slots_.size());
  for (const auto& s : slots_) {
    before.push_back(s.item);
  }
  if (!items.empty() && DesktopItemListsIdentityEqual(before, items) &&
      slots_.size() == items.size()) {
    bool all_icons = true;
    for (const auto& s : slots_) {
      if (!s.icon) {
        all_icons = false;
        break;
      }
    }
    if (all_icons) {
      Layout();
      ApplyVisibility();
      return;
    }
  }
  // Reuse pool keyed by path, carrying each icon's fingerprint (AUDIT5
  // P1: path-only reuse kept the stale HICON after an icon-body change)
  // and queuing duplicates instead of leaking the second handle (P2).
  iconreuse::Pool<std::wstring, HICON> reuse;
  for (auto& s : slots_) {
    if (s.icon) {
      reuse.Add(NormalizePinKey(s.item.path), s.item.icon_fingerprint,
                s.icon);
      s.icon = nullptr;
    }
  }
  slots_.clear();
  metrics_ = QueryIconGridMetrics();
  slots_.reserve(items.size());
  bool loaded_any = false;
  std::vector<std::pair<std::wstring, int>> cold;
  // FillMissingIcons clamps to >=16 — key cold jobs on the same size so the
  // preloaded master entry is the one the fill actually finds.
  const int icon_sz = (std::max)(16, metrics_.icon_size);
  for (auto& item : items) {
    // Caller (RebuildPublicItems / ScanDesktopItems) already filtered live
    // paths — skip per-item GetFileAttributesW (large desktops hitch UI).
    Slot s;
    s.item = std::move(item);
    const std::wstring key = NormalizePinKey(s.item.path);
    if (HICON reused = reuse.Take(key, s.item.icon_fingerprint)) {
      s.icon = reused;
    } else if (ItemIconCached(s.item.path, icon_sz)) {
      // Warm: master-cache hit is a cheap CopyIcon, never shell extraction.
      s.icon = LoadItemIcon(s.item.path, icon_sz);
      loaded_any = true;
    } else if (!s.item.path.empty()) {
      // Cold: leave null and let the long-lived STA worker extract off the UI
      // thread. The done message re-resolves these from the now-warm cache
      // (FillMissingIcons) and repaints — same shape as FenceWindow::SetItems.
      s.icon = nullptr;
      loaded_any = true;
      cold.emplace_back(s.item.path, icon_sz);
    }
    slots_.push_back(std::move(s));
  }
  // Lone-float carve-out: one float with no cached HICON used to paint only an
  // invisible α=1 plate (looks missing) for the whole async round-trip. A single
  // extraction is one shell call — take it synchronously. Many cold floats stay
  // async so a big desktop refresh never blocks the UI thread on SHGetFileInfo.
  if (cold.size() == 1 && slots_.size() == 1) {
    slots_.front().icon = LoadItemIcon(cold.front().first, icon_sz);
    cold.clear();
  }
  if (!cold.empty() && hwnd_) {
    // Notify our own hwnd: HandleMessage re-resolves just these slots from the
    // now-warm cache and repaints when the STA batch lands.
    PreloadIconsAsync(cold, hwnd_, kDeskTidyMsgIconsPreloaded);
  }
  const std::vector<HICON> destroyed_icons = reuse.Remaining();
  const bool destroyed_unused = !destroyed_icons.empty();
  for (HICON stale : destroyed_icons) {
    if (stale) {
      DestroyIcon(stale);
    }
  }
  std::vector<DesktopItem> after;
  after.reserve(slots_.size());
  for (const auto& s : slots_) {
    after.push_back(s.item);
  }
  const bool same_seats =
      !loaded_any && DesktopItemListsIdentityEqual(before, after);
  // Evict only the cache entries bound to destroyed HICONs (removed items).
  // Same-seat desktop watches keep their warm premultiplied bitmaps instead of
  // a full cache flush on every unrelated item change.
  if (destroyed_unused) {
    for (HICON stale : destroyed_icons) {
      if (!stale) {
        continue;
      }
      for (auto it = icon_cache_.begin(); it != icon_cache_.end();) {
        if (it->first.icon == stale) {
          delete it->second;
          it = icon_cache_.erase(it);
        } else {
          ++it;
        }
      }
    }
  }
  if (same_seats) {
    // Same icons: keep selection, but reflow — blocked fence rects / placements
    // are applied just before SetItems in RebuildPublicItems.
    Layout();
    ApplyVisibility();
    return;
  }
  selected_.clear();
  selection_anchor_ = -1;
  selection_focus_ = -1;
  if (rubber_) {
    rubber_ = false;
    rubber_additive_ = false;
    ReleaseCaptureSelf();
  }
  HideMarqueeBand();
  ClearRubberBaseCache();
  EnsureSelSize();
  if (!prev_sel_keys.empty()) {
    for (size_t i = 0; i < slots_.size(); ++i) {
      if (slots_[i].item.path.empty()) {
        continue;
      }
      const std::wstring k = NormalizePinKey(slots_[i].item.path);
      if (prev_sel_keys.count(k)) {
        selected_[i] = 1;
      }
      if (!prev_anchor_key.empty() && k == prev_anchor_key) {
        selection_anchor_ = static_cast<int>(i);
      }
      if (!prev_focus_key.empty() && k == prev_focus_key) {
        selection_focus_ = static_cast<int>(i);
      }
    }
  }
  Layout();
  ApplyVisibility();
}

bool PublicHost::FillMissingIcons() {
  const int icon_sz = (std::max)(16, metrics_.icon_size);
  bool any = false;
  for (auto& s : slots_) {
    if (s.icon || s.item.path.empty()) {
      continue;
    }
    if (!ItemIconCached(s.item.path, icon_sz)) {
      continue;
    }
    s.icon = LoadItemIcon(s.item.path, icon_sz);
    if (s.icon) {
      any = true;
    }
  }
  if (!any) {
    return false;
  }
  if (hwnd_) {
    if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
      RefreshLayer();
    } else if (want_visible_) {
      ApplyVisibility();
    }
  }
  return true;
}

void PublicHost::Layout() {
  if (!hwnd_ || slots_.empty()) {
    return;
  }
  metrics_ = QueryIconGridMetrics();
  // Zoom is applied to a local copy so metrics_ stays the pristine desktop
  // grid — SetItems/FillMissingIcons pre-load icons keyed on that size, and a
  // mutated metrics_ would make every zoomed paint miss the icon cache.
  const IconGridMetrics zoomed = [this]() {
    IconGridMetrics m = QueryIconGridMetrics();
    if (icon_zoom_ != 100) {
      m.cell_w = MulDiv(m.cell_w, icon_zoom_, 100);
      m.cell_h = MulDiv(m.cell_h, icon_zoom_, 100);
      m.icon_size = MulDiv(m.icon_size, icon_zoom_, 100);
    }
    return m;
  }();
  const int cell_w = (std::max)(48, zoomed.cell_w);
  const int cell_h = (std::max)(56, zoomed.cell_h);
  const int icon = (std::max)(16, zoomed.icon_size);
  (void)icon;

  auto intersects_blocked = [](const std::vector<RECT>& blk, const RECT& slot) {
    for (const RECT& b : blk) {
      if (slot.left < b.right && slot.right > b.left && slot.top < b.bottom &&
          slot.bottom > b.top) {
        return true;
      }
    }
    return false;
  };

  // Scan every monitor work area (Fences: icons stay on the screen they land).
  // Prefer primary first — EnumDisplayMonitors often returns the left secondary
  // ahead of primary, so unpositioned new floats (AI/save-to-Desktop) used to
  // land off the main screen while fences stayed on primary (looks「没显示」).
  constexpr size_t kMaxCandidates = 768;
  std::vector<RECT> candidates;
  candidates.reserve((std::min)(kMaxCandidates, slots_.size() * 8 + 32));
  auto monitors = CachedMonitorList();
  std::stable_partition(monitors.begin(), monitors.end(),
                        [](const MonitorInfo& m) { return m.primary; });
  const int sys_dpi = (std::max)(96, SystemDpi());
  int step_x = cell_w;
  int step_y = cell_h;
  for (const auto& mon : monitors) {
    const RECT& work = mon.work;
    POINT mid{(work.left + work.right) / 2, (work.top + work.bottom) / 2};
    const int dpi = DpiAtPoint(mid);
    const int margin = ScalePxForDpi(kMargin0, dpi);
    // 混合 DPI 多屏：各屏网格单元按该屏 DPI 独立缩放，与文字字体比例保持一致。
    const int mon_cell_w = (std::max)(48, MulDiv(cell_w, dpi, sys_dpi));
    const int mon_cell_h = (std::max)(56, MulDiv(cell_h, dpi, sys_dpi));
    step_x = mon_cell_w + ScalePxForDpi(kGapX0, dpi);
    step_y = mon_cell_h + ScalePxForDpi(kGapY0, dpi);
    int search_bottom = work.bottom - margin;
    int search_right = work.right - margin;
    for (const RECT& b : blocked_) {
      if (b.left >= work.right || b.right <= work.left ||
          b.top >= work.bottom || b.bottom <= work.top) {
        continue;
      }
      search_bottom =
          (std::max)(search_bottom, static_cast<int>(b.bottom) + step_y);
      search_right =
          (std::max)(search_right, static_cast<int>(b.right) + step_x);
    }
    search_bottom = (std::min)(search_bottom, static_cast<int>(work.bottom));
    search_right = (std::min)(search_right, static_cast<int>(work.right));
    // Pre-filter blocked rects to this monitor's search region: a rect that
    // provably cannot intersect any candidate is dropped from the inner scan
    // (results unchanged — candidates are all within [sx0,search_right]×[sy0,search_bottom]).
    const int sx0 = work.left + margin;
    const int sy0 = work.top + margin;
    std::vector<RECT> mon_blocked;
    mon_blocked.reserve(blocked_.size());
    for (const RECT& b : blocked_) {
      if (b.right <= sx0 || b.left >= search_right || b.bottom <= sy0 ||
          b.top >= search_bottom) {
        continue;
      }
      mon_blocked.push_back(b);
    }
    for (int x = work.left + margin; x + mon_cell_w <= search_right; x += step_x) {
      for (int y = work.top + margin; y + mon_cell_h <= search_bottom;
           y += step_y) {
        const RECT slot{x, y, x + mon_cell_w, y + mon_cell_h};
        if (intersects_blocked(mon_blocked, slot)) {
          continue;
        }
        candidates.push_back(slot);
        if (candidates.size() >= kMaxCandidates) {
          break;
        }
      }
      if (candidates.size() >= kMaxCandidates) {
        break;
      }
    }
    if (candidates.size() >= kMaxCandidates) {
      break;
    }
  }
  if (candidates.empty()) {
    // No free grid cell found: try a finer scan across monitors before falling
    // back to a raw top-left coordinate so new icons do not land under fences.
    for (const auto& mon : monitors) {
      const RECT& w = mon.work;
      const int m = ScalePxForDpi(kMargin0, DpiAtPoint({(w.left + w.right) / 2,
                                                        (w.top + w.bottom) / 2}));
      for (int y = w.top + m; y + cell_h <= w.bottom - m;
           y += (std::max)(16, step_y / 2)) {
        for (int x = w.left + m; x + cell_w <= w.right - m;
             x += (std::max)(16, step_x / 2)) {
          const RECT slot{x, y, x + cell_w, y + cell_h};
          if (!intersects_blocked(blocked_, slot)) {
            candidates.push_back(slot);
            break;
          }
        }
        if (!candidates.empty()) {
          break;
        }
      }
      if (!candidates.empty()) {
        break;
      }
    }
  }
  if (candidates.empty()) {
    POINT cursor{};
    GetCursorPos(&cursor);
    const RECT work = WorkAreaAtPoint(cursor);
    const int margin = ScalePxForDpi(kMargin0, SystemDpi());
    candidates.push_back({work.left + margin, work.top + margin,
                          work.left + margin + cell_w,
                          work.top + margin + cell_h});
  }
  while (candidates.size() < slots_.size()) {
    RECT last = candidates.back();
    const RECT w = WorkAreaAtPoint({(last.left + last.right) / 2,
                                    (last.top + last.bottom) / 2});
    OffsetRect(&last, step_x, 0);
    if (last.right > w.right) {
      last.left = w.left + ScalePxForDpi(kMargin0, SystemDpi());
      last.right = last.left + cell_w;
      last.top += step_y;
      last.bottom = last.top + cell_h;
      if (last.bottom > w.bottom) {
        last.top = w.top + ScalePxForDpi(kMargin0, SystemDpi());
        last.bottom = last.top + cell_h;
      }
    }
    candidates.push_back(last);
  }

  std::vector<char> used(candidates.size(), 0);
  std::vector<RECT> assigned(slots_.size());
  auto nearest_free = [&](POINT prefer) -> size_t {
    size_t best = SIZE_MAX;
    long long best_d = LLONG_MAX;
    for (size_t i = 0; i < candidates.size(); ++i) {
      if (used[i]) {
        continue;
      }
      const RECT& c = candidates[i];
      const long long cx = (c.left + c.right) / 2;
      const long long cy = (c.top + c.bottom) / 2;
      const long long dx = cx - prefer.x;
      const long long dy = cy - prefer.y;
      const long long d = dx * dx + dy * dy;
      if (d < best_d) {
        best_d = d;
        best = i;
      }
    }
    return best;
  };

  // Pass 1: items with saved positions claim the nearest free cell.
  for (size_t i = 0; i < slots_.size(); ++i) {
    const auto it = placements_.find(NormalizePinKey(slots_[i].item.path));
    if (it == placements_.end() || !it->second.has_pos) {
      continue;
    }
    const size_t idx = nearest_free(FloatScreenPoint(it->second));
    if (idx == SIZE_MAX) {
      continue;
    }
    used[idx] = 1;
    assigned[i] = candidates[idx];
  }
  // Pass 2: remaining items take the next free cells in scan order.
  size_t next = 0;
  for (size_t i = 0; i < slots_.size(); ++i) {
    if (assigned[i].right > assigned[i].left) {
      continue;
    }
    while (next < candidates.size() && used[next]) {
      ++next;
    }
    if (next >= candidates.size()) {
      // Never alias the last candidate: it may already be claimed by a saved
      // position, and reusing it makes two icons overlap. Wrap inside the
      // current monitor's work area instead of sliding indefinitely past right.
      RECT extra = candidates.back();
      const RECT mw = WorkAreaAtPoint(
          {(extra.left + extra.right) / 2, (extra.top + extra.bottom) / 2});
      OffsetRect(&extra, step_x, 0);
      if (extra.right > mw.right) {
        const LONG w_cell = extra.right - extra.left;
        const LONG h_cell = extra.bottom - extra.top;
        extra.left = mw.left + 12;
        extra.right = extra.left + w_cell;
        extra.top += step_y;
        extra.bottom = extra.top + h_cell;
        if (extra.bottom > mw.bottom) {
          extra.top = (std::max)(mw.top, mw.bottom - h_cell);
          extra.bottom = extra.top + h_cell;
        }
      }
      candidates.push_back(extra);
      used.push_back(0);
      used[next] = 1;
      assigned[i] = candidates[next++];
      continue;
    }
    used[next] = 1;
    assigned[i] = candidates[next++];
  }

  // AIGC START
  // Fences-class: host stays a tight icon bbox. Marquee is a separate band
  // window — never SetWindowPos the icon host during multi-select (flash).
  LONG min_l = LONG_MAX;
  LONG min_t = LONG_MAX;
  LONG max_r = LONG_MIN;
  LONG max_b = LONG_MIN;
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& sc = assigned[i];
    min_l = (std::min)(min_l, sc.left);
    min_t = (std::min)(min_t, sc.top);
    max_r = (std::max)(max_r, sc.right);
    max_b = (std::max)(max_b, sc.bottom);
  }
  const int pad = (std::max)(48, cell_w / 2);
  // 取所有游离图标实际所在显示器的工作区并集：单屏时精确受限于该屏工作区（绝不侵入任务栏）；
  // 跨多屏时保留全部涉及显示器的工作区，防止另一块屏幕上的游离图标被单屏 clamp 裁掉。
  RECT work{};
  bool have_work = false;
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& sc = assigned[i];
    const RECT mw = WorkAreaAtPoint({(sc.left + sc.right) / 2,
                                     (sc.top + sc.bottom) / 2});
    if (!have_work) {
      work = mw;
      have_work = true;
    } else {
      UnionRect(&work, &work, &mw);
    }
  }
  if (!have_work) {
    work = WorkAreaAtPoint({(min_l + max_r) / 2, (min_t + max_b) / 2});
  }
  // Invariant: float host bounds must NEVER bleed into the taskbar or outside work area
  const LONG max_hl = (std::max)(work.left, work.right - static_cast<LONG>(cell_w));
  const LONG max_ht = (std::max)(work.top, work.bottom - static_cast<LONG>(cell_h));
  LONG hl = (std::min)(max_hl, (std::max)(work.left, static_cast<LONG>(min_l - pad)));
  LONG ht = (std::min)(max_ht, (std::max)(work.top, static_cast<LONG>(min_t - pad)));
  LONG hr = (std::min)(work.right, static_cast<LONG>(max_r + pad));
  LONG hb = (std::min)(work.bottom, static_cast<LONG>(max_b + pad));
  if (hr < hl + cell_w) hr = (std::min)(work.right, hl + cell_w);
  if (hb < ht + cell_h) hb = (std::min)(work.bottom, ht + cell_h);
  const RECT host_rc = {hl, ht, hr, hb};
  const int origin_x = host_rc.left;
  const int origin_y = host_rc.top;
  const int max_w = (std::max)(1, static_cast<int>(work.right - origin_x));
  const int max_h = (std::max)(1, static_cast<int>(work.bottom - origin_y));
  const int w = (std::min)(
      max_w, (std::max)(cell_w, static_cast<int>(host_rc.right - host_rc.left)));
  const int h = (std::min)(
      max_h, (std::max)(cell_h, static_cast<int>(host_rc.bottom - host_rc.top)));
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& sc = assigned[i];
    const int cx = sc.left - origin_x;
    const int cy = sc.top - origin_y;
    const int slot_dpi = DpiAtPoint({sc.left, sc.top});
    const int sc_w = (std::max)(48, static_cast<int>(sc.right - sc.left));
    const int sc_h = (std::max)(56, static_cast<int>(sc.bottom - sc.top));
    const int slot_icon =
        (std::max)(16, MulDiv(icon, slot_dpi, sys_dpi));
    const int slot_icon_pad = (std::max)(0, (sc_w - slot_icon) / 2);
    slots_[i].bounds = {cx, cy, cx + sc_w, cy + sc_h};
    slots_[i].icon_rc = {cx + slot_icon_pad, cy + 4,
                         cx + slot_icon_pad + slot_icon, cy + 4 + slot_icon};
    // Monitor DPI of the slot, cached so Paint/HitTest don't run
    // MonitorFromPoint + GetDpiForMonitor per caption per frame.
    slots_[i].dpi = slot_dpi;
  }
  ClearRubberBaseCache();
  SetOverlayScreenPos(hwnd_, origin_x, origin_y, w, h,
                      SWP_NOZORDER | SWP_NOREDRAW);
  // AIGC END
  // Never Present here: every caller follows Layout() with ApplyVisibility()
  // or an explicit Present() for the visible case — Presenting in both did
  // two full ULW blits per desktop refresh (Layout + ApplyVisibility).
  // Geometry only while hidden — callers Present after Show.
  if (!IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
    layer_dirty_ = true;
  }
}

void PublicHost::PasteClipboardFiles(bool as_link) {
  // Explorer: single selected folder → paste into it (not Desktop root).
  const std::wstring into = SelectedSingleDirectory();
  if (!into.empty()) {
    std::vector<std::wstring> paths;
    bool cut = false;
    if (!ClipboardGetFilesWithEffect(&paths, &cut) || paths.empty()) {
      ShowToast(L"剪贴板里没有文件");
      return;
    }
    int n = 0;
    if (as_link) {
      n = PasteClipboardLinksIntoDir(hwnd_, into, nullptr);
    } else {
      for (const auto& src : paths) {
        std::wstring dest;
        if (MoveOrCopyFileIntoDir(hwnd_, src, into, cut, &dest)) {
          ++n;
          SuppressOrganizePath(dest, 24.0 * 3600.0);
        }
      }
      if (cut && n > 0) {
        ClipboardConsumeCut();
      }
    }
    if (n <= 0) {
      ShowToast(L"无法粘贴到所选文件夹");
      return;
    }
    ShowToast(L"已粘贴 " + std::to_wstring(n) + L" 项");
    if (on_refresh_) {
      on_refresh_();
    }
    return;
  }
  if (on_paste_) {
    on_paste_(as_link);
    return;
  }
  int n = 0;
  std::vector<std::wstring> landed;
  if (as_link) {
    PWSTR desk_raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) &&
        desk_raw) {
      const std::wstring desk = desk_raw;
      CoTaskMemFree(desk_raw);
      n = PasteClipboardLinksIntoDir(hwnd_, desk, &landed);
    }
  } else {
    n = PasteClipboardToDesktopFolder(hwnd_, &landed);
  }
  if (n <= 0) {
    ShowToast(L"剪贴板里没有文件");
    return;
  }
  for (const auto& p : landed) {
    SuppressOrganizePath(p, 24.0 * 3600.0);
  }
  if (on_refresh_) {
    on_refresh_();
  }
  // Explorer: keep selection on the items just pasted.
  if (!landed.empty()) {
    SelectPaths(landed);
  }
}

void PublicHost::ShowBackgroundMenu(POINT screen) {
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
  const std::vector<ShellMenuExtra> extras{
      {Tr("fence_options"), kExtPublicSettings},
      {Tr("menu_new_fence"), kExtPublicNewFence},
      {Tr("hk_organize"), kExtPublicOrganize},
      {Tr("menu_refresh"), kExtPublicRefresh},
      {Tr("menu_align_grid"), kExtPublicAlignGrid},
      {Tr("menu_zoom_in"), kExtPublicZoomIn},
      {Tr("menu_zoom_out"), kExtPublicZoomOut},
      {Tr("menu_zoom_reset"), kExtPublicZoomReset},
      {Tr("menu_open_desknote"), kExtPublicDeskNote},
  };
  // Snapshot Desktop membership so New can SuppressOrganize (Fences: new
  // loose icons stay as floats; watch must not vacuum them into a fence).
  std::vector<std::wstring> desk_before;
  auto list_desk = [&desk]() {
    std::vector<std::wstring> out;
    if (desk.empty()) {
      return out;
    }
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
  // Fences / Ctrl+V path: Cut→blank desktop must release virtual pins.
  // Shell Paste alone is a Desktop self-MOVE no-op and leaves the pin.
  ShellInterceptFn on_intercept = [this](const std::wstring& verb) {
    if (verb == L"paste" || verb == L"pasteto") {
      PasteClipboardFiles(/*as_link=*/false);
      return true;
    }
    if (verb == L"pastelink") {
      PasteClipboardFiles(/*as_link=*/true);
      return true;
    }
    return false;
  };
  ShellVerbFn on_verb = [this, &desk_before, &list_desk](const std::wstring& verb) {
    if (verb == L"paste" || verb == L"pastelink" || verb == L"pasteto") {
      return;  // handled by intercept
    }
    if (verb == L"undo" && on_undo_) {
      // Shell already undid; re-pin any remembered seats.
      on_undo_();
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
          // Match paste: keep New as a public float under auto-organize watch.
          SuppressOrganizePath(p, 24.0 * 3600.0);
        }
      }
    }
    if (on_refresh_) {
      on_refresh_();
    }
  };
  const int rc = TrackShellFolderBackgroundMenu(hwnd_, screen, desk, extras,
                                                on_verb, on_before, on_intercept);
  if (rc < 0) {
    // Explorer background menu unavailable — keep the loose-float actions
    // reachable instead of showing nothing.
    LogLine(L"[menu] public background menu unavailable; using fallback");
    TrackFallbackDesktopMenu(hwnd_, screen, desk);
    return;
  }
  if (rc == kExtPublicSettings && on_open_settings_) {
    on_open_settings_();
  } else if (rc == kExtPublicNewFence && on_new_fence_) {
    on_new_fence_(screen);
  } else if (rc == kExtPublicOrganize && on_organize_) {
    on_organize_();
  } else if (rc == kExtPublicDeskNote && on_notes_) {
    on_notes_();
  } else if (rc == kExtPublicRefresh && on_refresh_) {
    on_refresh_();
  } else if (rc == kExtPublicAlignGrid) {
    AlignIconsToGrid();
  } else if (rc == kExtPublicZoomIn) {
    SetIconZoom(icon_zoom_ + 15);
  } else if (rc == kExtPublicZoomOut) {
    SetIconZoom(icon_zoom_ - 15);
  } else if (rc == kExtPublicZoomReset) {
    SetIconZoom(100);
  }
}

void PublicHost::ShowMoveToPageFenceMenu(POINT screen) {
  auto paths = SelectedPaths();
  if (paths.empty() || !on_move_to_fence_) {
    return;
  }
  std::vector<MoveFenceMenuTarget> targets;
  if (on_query_fences_) {
    targets = on_query_fences_();
  }
  const std::string fence_id =
      TrackMoveToPageThenFenceMenu(hwnd_, screen, page_names_, targets);
  if (!fence_id.empty()) {
    on_move_to_fence_(paths, fence_id);
  }
}

void PublicHost::ShowSlotMenu(int index, POINT screen) {
  if (index < 0 || index >= static_cast<int>(slots_.size())) {
    return;
  }
  // Keep marquee multi-select; only collapse when the click was outside it.
  if (!IsSelected(index)) {
    SelectOnly(index);
  }
  auto paths = SelectedPaths();
  if (paths.empty()) {
    paths.push_back(slots_[static_cast<size_t>(index)].item.path);
  }
  // P1-7: full Explorer IContextMenu with DeskTidy extras (refresh + move page).
  // Operate on the whole selection (Fences / Explorer multi-select).
  const std::vector<ShellMenuExtra> extras{
      {Tr("menu_move_page"), kExtPublicMovePage},
      {Tr("menu_refresh"), kExtPublicRefresh},
  };
  // Fences: IContextMenu + quiet cancel; rescan only for mutating verbs.
  bool rename_picked = false;
  bool verb_ran = false;
  bool needs_rescan = false;
  std::wstring last_verb;
  std::vector<std::wstring> desk_before;
  auto list_desk = []() {
    std::vector<std::wstring> out;
    PWSTR desk_raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_raw)) ||
        !desk_raw) {
      return out;
    }
    const std::wstring desk = desk_raw;
    CoTaskMemFree(desk_raw);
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
  ShellVerbFn on_verb = [&](const std::wstring& verb) {
    if (verb == L"rename") {
      rename_picked = true;
      return;
    }
    verb_ran = true;
    last_verb = verb;
    needs_rescan = ShellVerbNeedsDesktopRescan(verb);
  };
  const int shell_cmd =
      TrackShellContextMenu(hwnd_, screen, paths, extras, on_verb, on_before);
  if (shell_cmd == kExtPublicMovePage) {
    ShowMoveToPageFenceMenu(screen);
    return;
  }
  if (shell_cmd == kExtPublicRefresh) {
    if (on_refresh_) {
      on_refresh_();
    }
    return;
  }
  if (shell_cmd == 0) {
    if (rename_picked) {
      BeginInlineRename();
      return;
    }
    if (!verb_ran) {
      return;
    }
    std::vector<std::wstring> gone_paths;
    for (const auto& p : paths) {
      if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
        gone_paths.push_back(p);
      }
    }
    const bool any_gone = !gone_paths.empty();
    if (any_gone) {
      NotifyRemovedPaths(gone_paths);
    }
    // Create shortcut / New → keep new Desktop items as floats (not auto-pin).
    if (last_verb == L"link" || last_verb == L"createlink" ||
        last_verb == L"newfolder" || last_verb.rfind(L"new", 0) == 0) {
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
    if ((needs_rescan || any_gone) && on_refresh_) {
      on_refresh_();
    } else if (last_verb == L"cut" || last_verb == L"copy") {
      Present();
    }
    return;
  }
  if (shell_cmd < 0) {
    // IContextMenu unavailable — fall back to the hand-rolled menu.
    const std::wstring& path = paths.front();
    const int cmd = TrackIconShellMenu(hwnd_, screen, false);
    switch (cmd) {
      case 1:
        OpenShellPath(path);
        break;
      case 2:
        RevealShellPath(path);
        break;
      case 4:
        CopyOrCutShellPath(hwnd_, path, false);
        break;
      case 5:
        CopyOrCutShellPath(hwnd_, path, true);
        break;
      case 6:
        CopyShellPathText(hwnd_, path);
        break;
      case 7:
        BeginInlineRename();
        break;
      case 8:
        ShowShellPathProperties(hwnd_, path);
        break;
      case 9:
        if (RecycleShellPath(hwnd_, path) == IconFsResult::Ok && on_removed_) {
          on_removed_(path);
        }
        break;
      default:
        break;
    }
  }
}

int PublicHost::HitTest(int x, int y) const {
  // Fences / Explorer: only glyph + caption are "the icon". Cell padding and
  // empty host chrome stay blank so rubber-band multi-select can start
  // (full-cell hit made nearly every pixel an icon — no batch select).
  // Inline-rename / label metrics only need the local DPI; take it from the
  // slots' cached monitor DPI (set in Layout) instead of a MonitorFromPoint +
  // GetDpiForMonitor round-trip on every mouse move. SystemDpi() itself is
  // only consulted when Layout has not run yet.
  int fallback_dpi = 0;
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& b = slots_[i].bounds;
    if (x < b.left || x >= b.right || y < b.top || y >= b.bottom) {
      continue;
    }
    // Selected slots render a full-bounds highlight plate: honour the full
    // visual highlight box so clicking near its rim starts a multi-drag
    // instead of passing through to blank desktop and clearing selection.
    if (IsSelected(static_cast<int>(i))) {
      return static_cast<int>(i);
    }
    int dpi = slots_[i].dpi;
    if (dpi <= 0) {
      if (fallback_dpi <= 0) {
        fallback_dpi = SystemDpi();
      }
      dpi = fallback_dpi;
    }
    const int font_px = ScalePxForDpi(12, dpi);
    const int line_h = font_px + ScalePxForDpi(5, dpi);
    const int label_h = line_h * 2 + ScalePxForDpi(4, dpi);
    const RECT& ir = slots_[i].icon_rc;
    const int content_l = (std::min)(ir.left, b.left + 2);
    const int content_t = (std::min)(ir.top, b.top + 2);
    const int content_r = (std::max)(ir.right, b.right - 2);
    const int content_b =
        (std::min)(b.bottom - 2, ir.bottom + 2 + label_h);
    if (x >= content_l && x < content_r && y >= content_t && y < content_b) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

void PublicHost::PersistSlotPlacements() {
  if (!hwnd_ || slots_.empty()) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  for (const auto& s : slots_) {
    POINT mid{(s.bounds.left + s.bounds.right) / 2,
              (s.bounds.top + s.bounds.bottom) / 2};
    mid.x += wr.left;
    mid.y += wr.top;
    UpsertFloatPlacement(&placements_, s.item.path, current_page_, mid);
  }
  if (on_placements_changed_) {
    on_placements_changed_(placements_);
  }
}

void PublicHost::AlignIconsToGrid() {
  // Explorer 「对齐图标到网格」/ Fences: keep relative seats, snap each float
  // to the nearest free Explorer grid cell (fence rects stay blocked).
  if (!hwnd_ || slots_.empty()) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  for (const auto& s : slots_) {
    POINT mid{(s.bounds.left + s.bounds.right) / 2 + wr.left,
              (s.bounds.top + s.bounds.bottom) / 2 + wr.top};
    UpsertFloatPlacement(&placements_, s.item.path, current_page_, mid);
  }
  Layout();
  PersistSlotPlacements();
  if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

void PublicHost::SetIconZoom(int percent) {
  const int clamped = (std::min)(160, (std::max)(70, percent));
  if (clamped == icon_zoom_) {
    return;
  }
  icon_zoom_ = clamped;
  Layout();
  PersistSlotPlacements();
  if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
  if (on_icon_zoom_changed_) {
    on_icon_zoom_changed_(icon_zoom_);
  }
}

void PublicHost::ReorderTo(int from, int to) {
  if (from < 0 || to < 0 || from >= static_cast<int>(slots_.size()) ||
      to >= static_cast<int>(slots_.size()) || from == to) {
    return;
  }
  // Swap preferred positions so Layout keeps visual order after persist.
  RECT wa = slots_[static_cast<size_t>(from)].bounds;
  RECT wb = slots_[static_cast<size_t>(to)].bounds;
  const std::wstring displaced_path = slots_[static_cast<size_t>(to)].item.path;
  Slot moving = std::move(slots_[static_cast<size_t>(from)]);
  slots_.erase(slots_.begin() + from);
  slots_.insert(slots_.begin() + to, std::move(moving));
  // Assign screen midpoints of the two cells before reflow.
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  auto mid_of = [&](const RECT& b) {
    POINT p{(b.left + b.right) / 2 + wr.left, (b.top + b.bottom) / 2 + wr.top};
    return p;
  };
  if (from < static_cast<int>(slots_.size()) &&
      to < static_cast<int>(slots_.size())) {
    UpsertFloatPlacement(&placements_, slots_[static_cast<size_t>(to)].item.path,
                         current_page_, mid_of(wb));
    if (!displaced_path.empty()) {
      UpsertFloatPlacement(&placements_, displaced_path, current_page_,
                           mid_of(wa));
    }
  }
  Layout();
  PersistSlotPlacements();
  if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

bool PublicHost::HasSelection() const {
  for (char c : selected_) {
    if (c) {
      return true;
    }
  }
  return false;
}

void PublicHost::EnsureSelSize() {
  if (selected_.size() != slots_.size()) {
    selected_.assign(slots_.size(), 0);
  }
}

void PublicHost::ClearSelection() {
  EnsureSelSize();
  // Match FenceWindow: blank / cross-chrome clear must repaint or the old
  // selection halo sticks until the next Present (Fences / Explorer).
  bool any = false;
  for (char c : selected_) {
    if (c) {
      any = true;
      break;
    }
  }
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  selection_anchor_ = -1;
  selection_focus_ = -1;
  typeahead_.clear();
  if (any && hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void PublicHost::SelectOnly(int index) {
  EnsureSelSize();
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  selection_anchor_ = -1;
  selection_focus_ = -1;
  if (index >= 0 && index < static_cast<int>(selected_.size())) {
    selected_[static_cast<size_t>(index)] = 1;
    selection_anchor_ = index;
    selection_focus_ = index;
  }
}

void PublicHost::ToggleSelected(int index) {
  EnsureSelSize();
  if (index < 0 || index >= static_cast<int>(selected_.size())) {
    return;
  }
  selected_[static_cast<size_t>(index)] =
      selected_[static_cast<size_t>(index)] ? 0 : 1;
  // Ctrl+click: move focus only; keep mark for Shift-extend.
  selection_focus_ = index;
  if (selection_anchor_ < 0) {
    selection_anchor_ = index;
  }
}

void PublicHost::SelectRange(int from, int to) {
  EnsureSelSize();
  if (from > to) {
    std::swap(from, to);
  }
  from = (std::max)(0, from);
  to = (std::min)(to, static_cast<int>(selected_.size()) - 1);
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  for (int i = from; i <= to; ++i) {
    selected_[static_cast<size_t>(i)] = 1;
  }
  selection_focus_ = to;
  if (selection_anchor_ < 0) {
    selection_anchor_ = from;
  }
}

void PublicHost::SelectPaths(const std::vector<std::wstring>& paths) {
  EnsureSelSize();
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  selection_anchor_ = -1;
  selection_focus_ = -1;
  for (const auto& want : paths) {
    if (want.empty()) {
      continue;
    }
    for (size_t i = 0; i < slots_.size(); ++i) {
      if (!slots_[i].item.path.empty() &&
          _wcsicmp(slots_[i].item.path.c_str(), want.c_str()) == 0) {
        selected_[i] = 1;
        if (selection_anchor_ < 0) {
          selection_anchor_ = static_cast<int>(i);
        }
        selection_focus_ = static_cast<int>(i);
        break;
      }
    }
  }
  if (hwnd_) {
    Present();
  }
}

void PublicHost::CopySelectionPathsAsText() {
  const auto paths = SelectedPaths();
  if (paths.empty()) {
    return;
  }
  std::wstring text;
  for (size_t i = 0; i < paths.size(); ++i) {
    if (i) {
      text += L"\r\n";
    }
    text += paths[i];
  }
  CopyShellPathText(hwnd_, text);
}

void PublicHost::SelectIntersecting(RECT client_rc) {
  EnsureSelSize();
  if (client_rc.left > client_rc.right) {
    std::swap(client_rc.left, client_rc.right);
  }
  if (client_rc.top > client_rc.bottom) {
    std::swap(client_rc.top, client_rc.bottom);
  }
  // Ctrl+rubber keeps prior selection (Explorer / Fences additive marquee).
  if (!rubber_additive_) {
    std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
    selection_anchor_ = -1;
    selection_focus_ = -1;
  }
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& b = slots_[i].bounds;
    if (b.left < client_rc.right && b.right > client_rc.left &&
        b.top < client_rc.bottom && b.bottom > client_rc.top) {
      selected_[i] = 1;
      if (selection_anchor_ < 0) {
        selection_anchor_ = static_cast<int>(i);
      }
      selection_focus_ = static_cast<int>(i);
    }
  }
}

// AIGC START
void PublicHost::ReleasePresentBuffer() {
  if (present_dc_ && present_old_) {
    SelectObject(present_dc_, present_old_);
    present_old_ = nullptr;
  }
  if (present_dib_) {
    DeleteObject(present_dib_);
    present_dib_ = nullptr;
  }
  if (present_dc_) {
    DeleteDC(present_dc_);
    present_dc_ = nullptr;
  }
  present_bits_ = nullptr;
  present_w_ = 0;
  present_h_ = 0;
}

bool PublicHost::EnsurePresentBuffer(int w, int h) {
  if (w <= 0 || h <= 0) {
    return false;
  }
  if (present_dc_ && present_dib_ && present_bits_ && present_w_ == w &&
      present_h_ == h) {
    return true;
  }
  ReleasePresentBuffer();
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!mem || !dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    if (mem) {
      DeleteDC(mem);
    }
    return false;
  }
  present_old_ = SelectObject(mem, dib);
  present_dc_ = mem;
  present_dib_ = dib;
  present_bits_ = bits;
  present_w_ = w;
  present_h_ = h;
  return true;
}

void PublicHost::ClearRubberBaseCache() {
  if (rubber_base_dib_) {
    DeleteObject(rubber_base_dib_);
    rubber_base_dib_ = nullptr;
  }
  rubber_base_bits_ = nullptr;
  rubber_base_w_ = 0;
  rubber_base_h_ = 0;
}

bool PublicHost::SelectionFingerprint(std::vector<char>* out) const {
  if (!out) {
    return false;
  }
  *out = selected_;
  return true;
}

void PublicHost::HideMarqueeBand() {
  if (marquee_hwnd_ && IsWindow(marquee_hwnd_)) {
    ShowWindow(marquee_hwnd_, SW_HIDE);
  }
}

void PublicHost::ReleaseMarqueeBuffer() {
  if (marquee_dc_ && marquee_old_) {
    SelectObject(marquee_dc_, marquee_old_);
    marquee_old_ = nullptr;
  }
  if (marquee_dib_) {
    DeleteObject(marquee_dib_);
    marquee_dib_ = nullptr;
  }
  if (marquee_dc_) {
    DeleteDC(marquee_dc_);
    marquee_dc_ = nullptr;
  }
  marquee_bits_ = nullptr;
  marquee_dib_w_ = 0;
  marquee_dib_h_ = 0;
}

bool PublicHost::EnsureMarqueeBuffer(int w, int h) {
  if (w <= 0 || h <= 0) {
    return false;
  }
  if (marquee_dc_ && marquee_dib_ && marquee_bits_ && marquee_dib_w_ >= w &&
      marquee_dib_h_ >= h) {
    return true;
  }
  // 按 256px 块向上对齐扩容，避免拉大框选时逐像素销毁重建 DIBSection。
  const int want_w = (w + 255) & ~255;
  const int want_h = (h + 255) & ~255;
  const int alloc_w = (std::max)({want_w, marquee_dib_w_, 256});
  const int alloc_h = (std::max)({want_h, marquee_dib_h_, 256});
  ReleaseMarqueeBuffer();
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = alloc_w;
  bi.bmiHeader.biHeight = -alloc_h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!mem || !dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    if (mem) {
      DeleteDC(mem);
    }
    return false;
  }
  marquee_old_ = SelectObject(mem, dib);
  marquee_dc_ = mem;
  marquee_dib_ = dib;
  marquee_bits_ = bits;
  marquee_dib_w_ = alloc_w;
  marquee_dib_h_ = alloc_h;
  return true;
}

void PublicHost::PresentMarqueeBand() {
  if (!hwnd_ || !rubber_) {
    HideMarqueeBand();
    return;
  }
  RECT r = rubber_rc_;
  if (r.left > r.right) {
    std::swap(r.left, r.right);
  }
  if (r.top > r.bottom) {
    std::swap(r.top, r.bottom);
  }
  POINT tl{r.left, r.top};
  POINT br{r.right, r.bottom};
  ClientToScreen(hwnd_, &tl);
  ClientToScreen(hwnd_, &br);
  int bw = br.x - tl.x;
  int bh = br.y - tl.y;
  if (bw < 2 || bh < 2) {
    HideMarqueeBand();
    return;
  }
  static bool marquee_class = false;
  if (!marquee_class) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kMarqueeClass;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    marquee_class = true;
  }
  const RECT mwork = WorkAreaAtPoint(tl);
  const int cl = (std::max)(static_cast<int>(mwork.left), static_cast<int>(tl.x));
  const int ct = (std::max)(static_cast<int>(mwork.top), static_cast<int>(tl.y));
  const int cr = (std::min)(static_cast<int>(mwork.right), static_cast<int>(tl.x) + bw);
  const int cb = (std::min)(static_cast<int>(mwork.bottom), static_cast<int>(tl.y) + bh);
  if (cr <= cl || cb <= ct) {
    HideMarqueeBand();
    return;
  }
  tl.x = cl;
  tl.y = ct;
  bw = cr - cl;
  bh = cb - ct;
  if (!marquee_hwnd_ || !IsWindow(marquee_hwnd_)) {
    marquee_hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kMarqueeClass, L"", WS_POPUP, tl.x, tl.y, bw, bh, nullptr, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (!marquee_hwnd_) {
      return;
    }
    AttachOverlayToDesktop(marquee_hwnd_, false);
  }
  if (!EnsureMarqueeBuffer(bw, bh)) {
    return;
  }
  if (!IsWindowVisible(marquee_hwnd_)) {
    SetWindowPos(marquee_hwnd_, HWND_NOTOPMOST, tl.x, tl.y, bw, bh,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
    RaiseOverlayInDesktopBand(marquee_hwnd_);
  }
  auto* row = static_cast<unsigned char*>(marquee_bits_);
  const size_t stride = static_cast<size_t>(marquee_dib_w_) * 4;
  const size_t row_bytes = static_cast<size_t>(bw) * 4;
  for (int y = 0; y < bh; ++y) {
    std::memset(row + static_cast<size_t>(y) * stride, 0, row_bytes);
  }
  EnsureGdiplus();
  {
    Gdiplus::Graphics g(marquee_dc_);
    Gdiplus::SolidBrush fill(Gdiplus::Color(40, 0, 120, 215));
    Gdiplus::Pen pen(Gdiplus::Color(200, 0, 120, 215), 1.f);
    g.FillRectangle(&fill, 0, 0, bw, bh);
    g.DrawRectangle(&pen, 0, 0, bw - 1, bh - 1);
  }
  HDC screen = GetDC(nullptr);
  POINT origin{tl.x, tl.y};
  SIZE size{bw, bh};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(marquee_hwnd_, screen, &origin, &size, marquee_dc_, &src,
                       0, &blend, ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

bool PublicHost::EnsureRubberBaseCache(int w, int h) {
  if (rubber_base_dib_ && rubber_base_w_ == w && rubber_base_h_ == h &&
      rubber_base_bits_) {
    return true;
  }
  ClearRubberBaseCache();
  HDC screen = GetDC(nullptr);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    ReleaseDC(nullptr, screen);
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  HGDIOBJ old = SelectObject(mem, dib);
  std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  // Base = hit plate + icons + captions (no selection / rubber).
  Paint(mem, /*draw_selection=*/false, /*draw_rubber=*/false);
  SelectObject(mem, old);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  rubber_base_dib_ = dib;
  rubber_base_bits_ = bits;
  rubber_base_w_ = w;
  rubber_base_h_ = h;
  return true;
}

void PublicHost::BeginRubberFromScreen(POINT screen, bool additive) {
  if (!hwnd_ || !IsWindowVisible(hwnd_) || slots_.empty()) {
    return;
  }
  // Do NOT EnterMarqueeCover on button-down — click-to-deselect on DefView
  // blank was Expand→Present→Leave→Present and flashed icons. Cover expands
  // only after the drag passes threshold (same as in-host blank chrome).
  POINT client = screen;
  ScreenToClient(hwnd_, &client);
  if (HitTest(client.x, client.y) >= 0) {
    return;
  }
  SetFenceKeyTarget(hwnd_);
  if (on_activated_) {
    on_activated_();
  }
  // Never SetFocus here. This runs from the global mouse hook on a blank
  // desktop press, and the host is a MA_NOACTIVATE layered overlay: forcing
  // keyboard focus onto a non-activating window steals it from whatever the
  // user was typing in, so every app stops accepting input until they switch
  // windows. Keyboard routing already goes through SetFenceKeyTarget above.
  drag_from_ = -1;
  drag_moved_ = false;
  const bool had_sel = HasSelection();
  if (!additive) {
    ClearSelection();
  }
  rubber_ = true;
  rubber_additive_ = additive;
  rubber_origin_ = client;
  rubber_rc_ = {client.x, client.y, client.x, client.y};
  if (had_sel && !additive) {
    Present();
  }
  // Do NOT SetCapture here. This runs from the global mouse hook on a blank
  // desktop press: capturing there routes every later click to this overlay,
  // so the user cannot select any other window (they must Alt+Tab out to
  // recover). The hook itself keeps feeding Update/EndRubberFromScreen below,
  // which is why no capture is needed.
}

void PublicHost::UpdateRubberFromScreen(POINT screen) {
  if (!rubber_ || !hwnd_) {
    return;
  }
  POINT client = screen;
  ScreenToClient(hwnd_, &client);
  rubber_rc_ = {rubber_origin_.x, rubber_origin_.y, client.x, client.y};
  const int bw = std::abs(rubber_rc_.right - rubber_rc_.left);
  const int bh = std::abs(rubber_rc_.bottom - rubber_rc_.top);
  if (bw >= kDragThreshold || bh >= kDragThreshold) {
    SelectIntersecting(rubber_rc_);
  }
  PresentRubberFast();
}

void PublicHost::EndRubberFromScreen(POINT screen) {
  if (!rubber_ || !hwnd_) {
    return;
  }
  POINT client = screen;
  ScreenToClient(hwnd_, &client);
  rubber_rc_ = {rubber_origin_.x, rubber_origin_.y, client.x, client.y};
  const int bw = std::abs(rubber_rc_.right - rubber_rc_.left);
  const int bh = std::abs(rubber_rc_.bottom - rubber_rc_.top);
  const bool real_marquee = bw >= kDragThreshold || bh >= kDragThreshold;
  if (real_marquee) {
    SelectIntersecting(rubber_rc_);
  }
  rubber_ = false;
  rubber_additive_ = false;
  HideMarqueeBand();
  if (real_marquee) {
    Present();
  }
}
// AIGC END

std::vector<std::wstring> PublicHost::SelectedPaths() const {
  std::vector<std::wstring> paths;
  const size_t n = (std::min)(selected_.size(), slots_.size());
  for (size_t i = 0; i < n; ++i) {
    if (selected_[i]) {
      paths.push_back(slots_[i].item.path);
    }
  }
  return paths;
}

std::vector<std::pair<std::wstring, RECT>> PublicHost::SlotScreenRects() const {
  std::vector<std::pair<std::wstring, RECT>> out;
  if (!hwnd_) {
    return out;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  out.reserve(slots_.size());
  for (const auto& s : slots_) {
    RECT r{wr.left + s.bounds.left, wr.top + s.bounds.top,
           wr.left + s.bounds.right, wr.top + s.bounds.bottom};
    out.emplace_back(s.item.path, r);
  }
  return out;
}

void PublicHost::CopySelection() {
  const auto paths = SelectedPaths();
  if (!paths.empty() && ClipboardSetFiles(hwnd_, paths, false)) {
    ShowToast(L"已复制到剪贴板");
    // Clear cut-ghost dimming after Preferred DropEffect flips to copy.
    Present();
  }
}

int PublicHost::FocusedSlotIndex() const {
  if (selection_focus_ >= 0 &&
      selection_focus_ < static_cast<int>(slots_.size())) {
    return selection_focus_;
  }
  if (selection_anchor_ >= 0 &&
      selection_anchor_ < static_cast<int>(slots_.size())) {
    return selection_anchor_;
  }
  for (size_t i = 0; i < selected_.size() && i < slots_.size(); ++i) {
    if (selected_[i]) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

void PublicHost::SelectBetween(int from, int to) {
  EnsureSelSize();
  if (from < 0 || to < 0 || from >= static_cast<int>(slots_.size()) ||
      to >= static_cast<int>(slots_.size())) {
    return;
  }
  const RECT& a = slots_[static_cast<size_t>(from)].bounds;
  const RECT& b = slots_[static_cast<size_t>(to)].bounds;
  const RECT box{(std::min)(a.left, b.left), (std::min)(a.top, b.top),
                 (std::max)(a.right, b.right), (std::max)(a.bottom, b.bottom)};
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  for (size_t i = 0; i < slots_.size(); ++i) {
    const RECT& r = slots_[i].bounds;
    if (!(r.right < box.left || r.left > box.right || r.bottom < box.top ||
          r.top > box.bottom)) {
      selected_[i] = 1;
    }
  }
  selection_anchor_ = from;
  selection_focus_ = to;
}

void PublicHost::NavigateSelection(int dx, int dy, bool extend,
                                   bool focus_only) {
  if (slots_.empty()) {
    return;
  }
  int cur = FocusedSlotIndex();
  if (cur < 0) {
    if (focus_only) {
      selection_focus_ = 0;
      if (selection_anchor_ < 0) {
        selection_anchor_ = 0;
      }
    } else {
      SelectOnly(0);
    }
    Present();
    return;
  }
  const RECT& cb = slots_[static_cast<size_t>(cur)].bounds;
  const int cx = (cb.left + cb.right) / 2;
  const int cy = (cb.top + cb.bottom) / 2;
  int best = -1;
  long long best_score = LLONG_MAX;
  for (size_t i = 0; i < slots_.size(); ++i) {
    if (static_cast<int>(i) == cur) {
      continue;
    }
    const RECT& b = slots_[i].bounds;
    const int ox = (b.left + b.right) / 2 - cx;
    const int oy = (b.top + b.bottom) / 2 - cy;
    if (dx > 0 && ox <= 0) {
      continue;
    }
    if (dx < 0 && ox >= 0) {
      continue;
    }
    if (dy > 0 && oy <= 0) {
      continue;
    }
    if (dy < 0 && oy >= 0) {
      continue;
    }
    // Prefer primary-axis progress; penalize secondary-axis drift (Explorer).
    const long long primary = dx != 0 ? std::llabs(static_cast<long long>(ox))
                                      : std::llabs(static_cast<long long>(oy));
    const long long secondary = dx != 0
                                    ? std::llabs(static_cast<long long>(oy))
                                    : std::llabs(static_cast<long long>(ox));
    const long long score = primary * primary + secondary * secondary * 4;
    if (score < best_score) {
      best_score = score;
      best = static_cast<int>(i);
    }
  }
  if (best < 0) {
    return;
  }
  if (focus_only) {
    selection_focus_ = best;
    Present();
    return;
  }
  if (extend) {
    const int anchor = selection_anchor_ >= 0 ? selection_anchor_ : cur;
    SelectBetween(anchor, best);
  } else {
    SelectOnly(best);
  }
  Present();
}

void PublicHost::TypeAheadFind(wchar_t ch) {
  if (!ch || slots_.empty()) {
    return;
  }
  const DWORD now = GetTickCount();
  if (now - typeahead_tick_ > 1000) {
    typeahead_.clear();
  }
  typeahead_tick_ = now;
  typeahead_.push_back(ch);
  CharLowerBuffW(typeahead_.data() + (typeahead_.size() - 1), 1);
  const int before = selection_anchor_;
  TypeAheadFindNext();
  if (typeahead_.size() > 1 && selection_anchor_ == before) {
    auto lower_name = [](std::wstring s) {
      if (!s.empty()) {
        CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
      }
      return s;
    };
    bool matched =
        selection_anchor_ >= 0 &&
        selection_anchor_ < static_cast<int>(slots_.size()) && [&]() {
          const std::wstring n =
              lower_name(slots_[static_cast<size_t>(selection_anchor_)].item.name);
          return n.size() >= typeahead_.size() &&
                 n.compare(0, typeahead_.size(), typeahead_) == 0;
        }();
    if (!matched) {
      typeahead_.assign(1, ch);
      CharLowerBuffW(typeahead_.data(), 1);
      TypeAheadFindNext();
    }
  }
}

void PublicHost::TypeAheadFindNext() {
  if (typeahead_.empty() || slots_.empty()) {
    return;
  }
  typeahead_tick_ = GetTickCount();
  auto lower_name = [](std::wstring s) {
    if (!s.empty()) {
      CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    }
    return s;
  };
  auto matches = [&](size_t i) {
    const std::wstring n = lower_name(slots_[i].item.name);
    return n.size() >= typeahead_.size() &&
           n.compare(0, typeahead_.size(), typeahead_) == 0;
  };
  int start = selection_anchor_ + 1;
  if (start < 0 || start > static_cast<int>(slots_.size())) {
    start = 0;
  }
  for (int pass = 0; pass < 2; ++pass) {
    const int from = (pass == 0) ? start : 0;
    const int to = (pass == 0) ? static_cast<int>(slots_.size()) : start;
    for (int i = from; i < to; ++i) {
      if (matches(static_cast<size_t>(i))) {
        SelectOnly(i);
        Present();
        return;
      }
    }
  }
}

bool PublicHost::TypeAheadBackspace() {
  if (typeahead_.empty()) {
    return false;
  }
  typeahead_.pop_back();
  typeahead_tick_ = GetTickCount();
  if (typeahead_.empty()) {
    return true;
  }
  auto lower_name = [](std::wstring s) {
    if (!s.empty()) {
      CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    }
    return s;
  };
  for (size_t i = 0; i < slots_.size(); ++i) {
    std::wstring n = lower_name(slots_[i].item.name);
    if (n.size() >= typeahead_.size() &&
        n.compare(0, typeahead_.size(), typeahead_) == 0) {
      SelectOnly(static_cast<int>(i));
      Present();
      break;
    }
  }
  return true;
}

namespace {

std::wstring PublicUniqueNewFolderPath(const std::wstring& parent) {
  if (parent.empty()) {
    return L"";
  }
  const LANGID lang = PRIMARYLANGID(GetUserDefaultUILanguage());
  const wchar_t* base =
      (lang == LANG_CHINESE) ? L"新建文件夹" : L"New folder";
  std::wstring path = parent + L"\\" + base;
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return path;
  }
  for (int i = 2; i < 10000; ++i) {
    path = parent + L"\\" + base + L" (" + std::to_wstring(i) + L")";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      return path;
    }
  }
  return L"";
}

std::wstring PublicDesktopDirectory() {
  PWSTR p = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
    std::wstring dir(p);
    CoTaskMemFree(p);
    return dir;
  }
  return L"";
}

}  // namespace

void PublicHost::CreateNewFolder() {
  if (rename_edit_) {
    return;
  }
  const std::wstring parent = PublicDesktopDirectory();
  const std::wstring path = PublicUniqueNewFolderPath(parent);
  if (path.empty()) {
    return;
  }
  if (!CreateDirectoryW(path.c_str(), nullptr)) {
    return;
  }
  // Match blank-menu New: keep as float under auto-organize watch.
  SuppressOrganizePath(path, 24.0 * 3600.0);
  typeahead_.clear();
  // Seed a seat near the focused float so refresh keeps it visible for rename.
  POINT seat{};
  GetCursorPos(&seat);
  const int focus = FocusedSlotIndex();
  if (focus >= 0 && focus < static_cast<int>(slots_.size())) {
    const RECT& b = slots_[static_cast<size_t>(focus)].bounds;
    POINT mid{(b.left + b.right) / 2, (b.top + b.bottom) / 2};
    ClientToScreen(hwnd_, &mid);
    seat = mid;
  }
  UpsertFloatPlacement(&placements_, path, current_page_, seat);
  if (on_placements_changed_) {
    on_placements_changed_(placements_);
  }
  if (on_refresh_) {
    on_refresh_();
  } else {
    Present();
  }
  for (size_t i = 0; i < slots_.size(); ++i) {
    if (_wcsicmp(slots_[i].item.path.c_str(), path.c_str()) == 0) {
      SelectOnly(static_cast<int>(i));
      BeginInlineRename();
      return;
    }
  }
}

void PublicHost::ShowSelectionContextMenu() {
  if (rename_edit_) {
    return;
  }
  int index = FocusedSlotIndex();
  if (index < 0 || index >= static_cast<int>(slots_.size()) ||
      !IsSelected(index)) {
    index = -1;
    for (size_t i = 0; i < slots_.size(); ++i) {
      if (IsSelected(static_cast<int>(i))) {
        index = static_cast<int>(i);
        break;
      }
    }
  }
  // Explorer: Apps / Shift+F10 with no selection → Desktop background menu.
  if (index < 0) {
    POINT pt{};
    GetCursorPos(&pt);
    ShowBackgroundMenu(pt);
    return;
  }
  POINT pt{};
  const RECT& b = slots_[static_cast<size_t>(index)].bounds;
  pt.x = (b.left + b.right) / 2;
  pt.y = (b.top + b.bottom) / 2;
  ClientToScreen(hwnd_, &pt);
  ShowSlotMenu(index, pt);
}

void PublicHost::HandlePublicHotkey(int vk, bool ctrl, bool shift) {
  if (rename_edit_) {
    return;
  }
  if (vk == VK_TAB) {
    // Keyboard activation landing (Tab/F6 rotation in fence_keys.cpp):
    // select the first float exactly like Home.
    vk = VK_HOME;
    shift = false;
  }
  if (vk == VK_ESCAPE) {
    // Explorer: Esc first clears typeahead; then cancels drag/rubber; then selection.
    if (!typeahead_.empty()) {
      typeahead_.clear();
      return;
    }
    if (rubber_) {
      rubber_ = false;
      rubber_additive_ = false;
      HideMarqueeBand();
      if (GetCapture() == hwnd_) {
        ReleaseCapture();
      }
      Present();
      return;
    }
    if (drag_from_ >= 0) {
      drag_from_ = -1;
      drag_moved_ = false;
      if (GetCapture() == hwnd_) {
        ReleaseCapture();
      }
      Present();
      return;
    }
    ClearSelection();
    Present();
    return;
  }
  if (vk == VK_BACK) {
    // Explorer: Backspace edits typeahead when active.
    if (TypeAheadBackspace()) {
      return;
    }
    return;
  }
  if (vk == VK_F3) {
    TypeAheadFindNext();
    return;
  }
  if (vk == VK_RETURN) {
    // Explorer / Fences: Alt+Enter → Properties; Ctrl+Enter → new window;
    // Enter → open.
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
      typeahead_.clear();
      const auto paths = SelectedPaths();
      if (!paths.empty()) {
        ShowShellPathsProperties(hwnd_, paths);
      }
      return;
    }
    typeahead_.clear();
    OpenSelection();
    return;
  }
  if (vk == VK_DELETE) {
    // Explorer: Del → recycle; Shift+Del → permanent.
    typeahead_.clear();
    DeleteSelection(shift);
    return;
  }
  if (vk == VK_F2) {
    typeahead_.clear();
    BeginInlineRename();
    return;
  }
  if (vk == VK_F5) {
    // Explorer: F5 rescans floats (icons may have changed on disk).
    typeahead_.clear();
    if (on_refresh_) {
      on_refresh_();
    } else {
      Present();
    }
    return;
  }
  if (vk == VK_SPACE) {
    // Ctrl+Space is Peek — do not toggle selection here.
    if (ctrl) {
      return;
    }
    typeahead_.clear();
    int idx = FocusedSlotIndex();
    if (idx < 0 || idx >= static_cast<int>(slots_.size())) {
      return;
    }
    SelectOnly(idx);
    Present();
    return;
  }
  if (ctrl && shift && vk == L'C') {
    // Explorer: Ctrl+Shift+C → copy path(s) as text.
    typeahead_.clear();
    CopySelectionPathsAsText();
    return;
  }
  if ((ctrl && vk == L'C') || (ctrl && !shift && vk == VK_INSERT)) {
    // Explorer: Ctrl+C / Ctrl+Insert → copy.
    typeahead_.clear();
    CopySelection();
    return;
  }
  if (ctrl && vk == L'X') {
    typeahead_.clear();
    CutSelection();
    return;
  }
  if ((ctrl && vk == L'V') || (shift && vk == VK_INSERT)) {
    // Explorer: Ctrl+V / Shift+Insert → paste; +Ctrl → 粘贴快捷方式.
    typeahead_.clear();
    PasteClipboardFiles(/*as_link=*/ctrl && shift);
    return;
  }
  if (ctrl && vk == L'A') {
    typeahead_.clear();
    EnsureSelSize();
    std::fill(selected_.begin(), selected_.end(), static_cast<char>(1));
    if (!slots_.empty()) {
      selection_anchor_ = 0;
      selection_focus_ = static_cast<int>(slots_.size()) - 1;
    } else {
      selection_anchor_ = -1;
      selection_focus_ = -1;
    }
    Present();
    return;
  }
  if (ctrl && shift && vk == L'N') {
    // Explorer / Fences: Ctrl+Shift+N → new folder float (DeskNote keeps the
    // chord when no public/fence key target).
    CreateNewFolder();
    return;
  }
  if (ctrl && !shift && vk == L'Z') {
    // Explorer: Ctrl+Z → Desktop shell Undo; App re-pins remembered fence seats.
    const std::wstring desk = PublicDesktopDirectory();
    if (!desk.empty()) {
      InvokeShellFolderVerb(hwnd_, desk, L"undo");
    }
    if (on_undo_) {
      on_undo_();
    }
    return;
  }
  if (ctrl && !shift && vk == L'Y') {
    // Explorer: Ctrl+Y → Desktop shell Redo.
    const std::wstring desk = PublicDesktopDirectory();
    if (!desk.empty()) {
      InvokeShellFolderVerb(hwnd_, desk, L"redo");
    }
    if (on_refresh_) {
      on_refresh_();
    } else {
      Present();
    }
    return;
  }
  if (vk == VK_APPS || (shift && !ctrl && vk == VK_F10)) {
    ShowSelectionContextMenu();
    return;
  }
  if (vk == VK_HOME || vk == VK_END) {
    typeahead_.clear();
    if (slots_.empty()) {
      return;
    }
    int best = 0;
    long long best_key = vk == VK_HOME ? LLONG_MAX : LLONG_MIN;
    for (size_t i = 0; i < slots_.size(); ++i) {
      const RECT& b = slots_[i].bounds;
      const long long key =
          static_cast<long long>(b.top) * 100000LL + b.left;
      if (vk == VK_HOME) {
        if (key < best_key) {
          best_key = key;
          best = static_cast<int>(i);
        }
      } else if (key > best_key) {
        best_key = key;
        best = static_cast<int>(i);
      }
    }
    if (shift) {
      const int anchor =
          selection_anchor_ >= 0 ? selection_anchor_ : FocusedSlotIndex();
      SelectBetween(anchor < 0 ? best : anchor, best);
    } else {
      SelectOnly(best);
    }
    Present();
    return;
  }
  if (vk == VK_PRIOR || vk == VK_NEXT) {
    // Explorer: Page Up/Down jumps ~one screen of icons on the float layer.
    typeahead_.clear();
    if (slots_.empty()) {
      return;
    }
    int cur = FocusedSlotIndex();
    if (cur < 0) {
      SelectOnly(0);
      Present();
      return;
    }
    const RECT& cb = slots_[static_cast<size_t>(cur)].bounds;
    const int cx = (cb.left + cb.right) / 2;
    const int cy = (cb.top + cb.bottom) / 2;
    const int step = (std::max)(80, GetSystemMetrics(SM_CYSCREEN) / 3);
    const int ty = cy + (vk == VK_PRIOR ? -step : step);
    int best = cur;
    long long best_score = LLONG_MAX;
    for (size_t i = 0; i < slots_.size(); ++i) {
      const RECT& b = slots_[i].bounds;
      const int ox = (b.left + b.right) / 2 - cx;
      const int oy = (b.top + b.bottom) / 2 - ty;
      const long long score =
          static_cast<long long>(ox) * ox + static_cast<long long>(oy) * oy;
      if (score < best_score) {
        best_score = score;
        best = static_cast<int>(i);
      }
    }
    if (shift) {
      const int anchor =
          selection_anchor_ >= 0 ? selection_anchor_ : FocusedSlotIndex();
      SelectBetween(anchor < 0 ? best : anchor, best);
    } else {
      SelectOnly(best);
    }
    Present();
    return;
  }
  if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
    typeahead_.clear();
    const bool focus_only = ctrl && !shift;
    if (vk == VK_LEFT) {
      NavigateSelection(-1, 0, shift, focus_only);
    } else if (vk == VK_RIGHT) {
      NavigateSelection(1, 0, shift, focus_only);
    } else if (vk == VK_UP) {
      NavigateSelection(0, -1, shift, focus_only);
    } else if (vk == VK_DOWN) {
      NavigateSelection(0, 1, shift, focus_only);
    }
  }
}

void PublicHost::CutSelection() {
  const auto paths = SelectedPaths();
  if (!paths.empty() && ClipboardSetFiles(hwnd_, paths, true)) {
    ShowToast(L"已剪切到剪贴板");
    Present();
  }
}

void PublicHost::DeleteSelection(bool permanent) {
  auto paths = SelectedPaths();
  if (paths.empty()) {
    return;
  }
  // Explorer: after delete, keep keyboard focus on the next surviving icon.
  int first_sel = -1;
  for (size_t i = 0; i < selected_.size() && i < slots_.size(); ++i) {
    if (selected_[i]) {
      first_sel = static_cast<int>(i);
      break;
    }
  }
  std::wstring next_path;
  if (first_sel >= 0) {
    for (int i = first_sel + 1; i < static_cast<int>(slots_.size()); ++i) {
      if (i < static_cast<int>(selected_.size()) && selected_[static_cast<size_t>(i)]) {
        continue;
      }
      next_path = slots_[static_cast<size_t>(i)].item.path;
      break;
    }
    if (next_path.empty()) {
      for (int i = first_sel - 1; i >= 0; --i) {
        if (i < static_cast<int>(selected_.size()) &&
            selected_[static_cast<size_t>(i)]) {
          continue;
        }
        next_path = slots_[static_cast<size_t>(i)].item.path;
        break;
      }
    }
  }
  const IconFsResult del_res = RecycleShellPaths(hwnd_, paths, permanent);
  std::vector<std::wstring> removed;
  for (const auto& p : paths) {
    if (del_res == IconFsResult::Ok ||
        GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
      removed.push_back(p);
    }
  }
  if (removed.empty()) {
    return;
  }
  NotifyRemovedPaths(removed);
  if (on_refresh_) {
    on_refresh_();
  }
  if (!next_path.empty()) {
    for (size_t i = 0; i < slots_.size(); ++i) {
      if (_wcsicmp(slots_[i].item.path.c_str(), next_path.c_str()) == 0) {
        SelectOnly(static_cast<int>(i));
        Present();
        break;
      }
    }
  }
}

void PublicHost::EnsureTooltip() {
  if (tip_ || !hwnd_) {
    return;
  }
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES};
  InitCommonControlsEx(&icc);
  tip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                         WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
                         hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!tip_) {
    return;
  }
  SetWindowPos(tip_, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  TOOLINFOW ti{};
  ti.cbSize = sizeof(ti);
  ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
  ti.hwnd = hwnd_;
  ti.uId = 1;
  ti.lpszText = const_cast<wchar_t*>(L"");
  SendMessageW(tip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
  SendMessageW(tip_, TTM_SETMAXTIPWIDTH, 0, 320);
}

bool PublicHost::CaptionFitsLabel(const std::wstring& text,
                                  const RECT& label) const {
  if (text.empty() || !hwnd_) {
    return true;
  }
  const int box_w = label.right - label.left;
  if (box_w <= 0) {
    return true;
  }
  HDC hdc = GetDC(hwnd_);
  if (!hdc) {
    return true;
  }
  POINT sp{label.left, label.top};
  ClientToScreen(hwnd_, &sp);
  const int dpi = DpiAtPoint(sp);
  const int font_px = ScalePxForDpi(12, dpi);
  HFONT font = CreateFontW(-font_px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
  HGDIOBJ old = font ? SelectObject(hdc, font) : nullptr;
  SIZE sz{};
  GetTextExtentPoint32W(hdc, text.c_str(), static_cast<int>(text.size()), &sz);
  if (old) {
    SelectObject(hdc, old);
  }
  if (font) {
    DeleteObject(font);
  }
  ReleaseDC(hwnd_, hdc);
  return sz.cx <= box_w;
}

void PublicHost::UpdateHoverTip(int index) {
  EnsureTooltip();
  tip_index_ =
      (index >= 0 && index < static_cast<int>(slots_.size())) ? index : -1;
  if (!tip_) {
    return;
  }
  TOOLINFOW ti{};
  ti.cbSize = sizeof(ti);
  ti.hwnd = hwnd_;
  ti.uId = 1;
  if (tip_index_ < 0) {
    SendMessageW(tip_, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&ti));
    tip_text_.clear();
    return;
  }
  RECT label{};
  if (!IconLabelRect(static_cast<size_t>(tip_index_), &label)) {
    SendMessageW(tip_, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&ti));
    return;
  }
  const std::wstring& name = slots_[static_cast<size_t>(tip_index_)].item.name;
  if (CaptionFitsLabel(name, label)) {
    SendMessageW(tip_, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&ti));
    tip_text_.clear();
    return;
  }
  tip_text_ = name;
  ti.lpszText = tip_text_.data();
  SendMessageW(tip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
  POINT pt{};
  GetCursorPos(&pt);
  SendMessageW(tip_, TTM_TRACKPOSITION, 0, MAKELPARAM(pt.x + 12, pt.y + 16));
  SendMessageW(tip_, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&ti));
}

namespace {
bool PublicRenameEditImeComposing(HWND hwnd) {
  HIMC himc = ImmGetContext(hwnd);
  if (!himc) {
    return false;
  }
  const LONG bytes =
      ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
  ImmReleaseContext(hwnd, himc);
  return bytes > 0;
}

LRESULT CALLBACK PublicRenameEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                      LPARAM lparam) {
  auto* self =
      reinterpret_cast<PublicHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_KEYDOWN && wparam == VK_TAB) {
    if (self && !PublicRenameEditImeComposing(hwnd)) {
      const bool back = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      self->CommitRenameAndAdvance(back ? -1 : 1);
    }
    return 0;
  }
  if (msg == WM_KEYDOWN && wparam == VK_F2) {
    // Explorer: second F2 toggles stem selection ↔ full name.
    wchar_t buf[520] = {};
    GetWindowTextW(hwnd, buf, 520);
    const int len = static_cast<int>(wcslen(buf));
    int stem_end = len;
    const wchar_t* dot = wcsrchr(buf, L'.');
    if (dot && dot > buf) {
      stem_end = static_cast<int>(dot - buf);
    }
    DWORD start = 0;
    DWORD end = 0;
    SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&start),
                 reinterpret_cast<LPARAM>(&end));
    if (start == 0 && static_cast<int>(end) == len) {
      SendMessageW(hwnd, EM_SETSEL, 0, stem_end);
    } else {
      SendMessageW(hwnd, EM_SETSEL, 0, -1);
    }
    return 0;
  }
  if (msg == WM_KEYDOWN && (wparam == VK_RETURN || wparam == VK_ESCAPE)) {
    if (wparam == VK_RETURN && PublicRenameEditImeComposing(hwnd)) {
      WNDPROC old = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"oldproc"));
      if (old) {
        return CallWindowProcW(old, hwnd, msg, wparam, lparam);
      }
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    if (self) {
      self->FinishInlineRename(wparam == VK_RETURN);
    }
    return 0;
  }
  // Clicking desktop blank / a fence never moves focus (NOACTIVATE hosts,
  // hidden SysListView), so App and the activation paths also finish the
  // rename explicitly; this covers clicking another app.
  if (msg == WM_KILLFOCUS) {
    if (self) {
      self->FinishInlineRename(true, /*focus_loss=*/true);
    }
    return 0;
  }
  WNDPROC old = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"oldproc"));
  if (old) {
    return CallWindowProcW(old, hwnd, msg, wparam, lparam);
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}
}  // namespace

void PublicHost::CommitRenameAndAdvance(int delta) {
  const int from = rename_index_;
  FinishInlineRename(true);
  if (from < 0 || slots_.empty() || delta == 0) {
    return;
  }
  const int n = static_cast<int>(slots_.size());
  for (int step = 1; step <= n; ++step) {
    int i = (from + delta * step) % n;
    if (i < 0) {
      i += n;
    }
    if (slots_[static_cast<size_t>(i)].item.path.empty()) {
      continue;
    }
    SelectOnly(i);
    BeginInlineRename();
    return;
  }
}

std::wstring PublicHost::SelectedSingleDirectory() const {
  std::wstring dir;
  int n = 0;
  const size_t lim = (std::min)(selected_.size(), slots_.size());
  for (size_t i = 0; i < lim; ++i) {
    if (!selected_[i] || slots_[i].item.path.empty()) {
      continue;
    }
    const DWORD attr = GetFileAttributesW(slots_[i].item.path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES ||
        !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
      return L"";
    }
    dir = slots_[i].item.path;
    ++n;
    if (n > 1) {
      return L"";
    }
  }
  return n == 1 ? dir : L"";
}

bool PublicHost::IconLabelRect(size_t index, RECT* out) const {
  if (!out || index >= slots_.size()) {
    return false;
  }
  const RECT& b = slots_[index].bounds;
  const RECT& ir = slots_[index].icon_rc;
  // Caption metrics follow the same per-monitor DPI as HitTest and Paint.
  POINT sp{b.left, b.top};
  if (hwnd_) {
    ClientToScreen(hwnd_, &sp);
  }
  const int dpi = hwnd_ ? DpiAtPoint(sp) : SystemDpi();
  const int font_px = ScalePxForDpi(12, dpi);
  const int line_h = font_px + ScalePxForDpi(5, dpi);
  const int label_h = line_h * 2 + ScalePxForDpi(4, dpi);
  out->left = b.left + 2;
  out->top = ir.bottom + 2;
  out->right = b.right - 2;
  out->bottom = (std::min)(b.bottom - 2, ir.bottom + 2 + label_h);
  return out->bottom > out->top && out->right > out->left;
}

void PublicHost::BeginInlineRename() {
  EnsureSelSize();
  // Explorer / Fences: F2 renames the focused/anchor item under multi-select.
  int index = -1;
  if (selection_anchor_ >= 0 &&
      selection_anchor_ < static_cast<int>(selected_.size()) &&
      selection_anchor_ < static_cast<int>(slots_.size()) &&
      selected_[static_cast<size_t>(selection_anchor_)]) {
    index = selection_anchor_;
  } else {
    index = FocusedSlotIndex();
  }
  if (index < 0 || index >= static_cast<int>(slots_.size()) || !hwnd_ ||
      slots_[static_cast<size_t>(index)].item.path.empty()) {
    return;
  }
  SelectOnly(index);
  if (rename_edit_) {
    FinishInlineRename(false);
  }
  rename_index_ = index;
  RECT label{};
  if (!IconLabelRect(static_cast<size_t>(index), &label)) {
    label = slots_[static_cast<size_t>(index)].bounds;
  }
  POINT origin{label.left, label.top};
  ClientToScreen(hwnd_, &origin);
  const int edit_w =
      (std::max)(72, static_cast<int>(label.right - label.left));
  const int edit_h = (std::max)(22, 20);
  const RECT work = WorkAreaAtPoint(origin);
  int rx = (std::max)(static_cast<int>(work.left),
                      (std::min)(static_cast<int>(origin.x),
                                 static_cast<int>(work.right) - edit_w));
  int ry = (std::max)(static_cast<int>(work.top),
                      (std::min)(static_cast<int>(origin.y),
                                 static_cast<int>(work.bottom) - edit_h));
  // Popup (not WS_CHILD): UpdateLayeredWindow hosts hide child EDIT controls.
  rename_edit_ = CreateWindowExW(
      WS_EX_TOOLWINDOW, L"EDIT",
      slots_[static_cast<size_t>(index)].item.name.c_str(),
      WS_POPUP | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, rx, ry,
      edit_w, edit_h, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!rename_edit_) {
    return;
  }
  rename_proc_ = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(rename_edit_, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(PublicRenameEditProc)));
  SetPropW(rename_edit_, L"oldproc", reinterpret_cast<HANDLE>(rename_proc_));
  SetWindowLongPtrW(rename_edit_, GWLP_USERDATA,
                     reinterpret_cast<LONG_PTR>(this));
  const std::wstring& name = slots_[static_cast<size_t>(index)].item.name;
  const std::wstring& path = slots_[static_cast<size_t>(index)].item.path;
  const DWORD attr = GetFileAttributesW(path.c_str());
  const bool is_dir =
      attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
  int sel_end = -1;
  if (!is_dir) {
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
      sel_end = static_cast<int>(dot);
    }
  }
  SendMessageW(rename_edit_, EM_SETSEL, 0, sel_end);
  SetFocus(rename_edit_);
}

void PublicHost::FinishInlineRename(bool commit, bool focus_loss) {
  if (!rename_edit_ || rename_finishing_) {
    return;
  }
  rename_finishing_ = true;
  HWND edit = rename_edit_;
  wchar_t buf[260] = {};
  GetWindowTextW(edit, buf, 260);
  const int index = rename_index_;
  auto close_edit = [&]() {
    rename_edit_ = nullptr;
    rename_index_ = -1;
    if (auto old = reinterpret_cast<WNDPROC>(RemovePropW(edit, L"oldproc"))) {
      SetWindowLongPtrW(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old));
    }
    DestroyWindow(edit);
  };
  if (!commit || index < 0 || index >= static_cast<int>(slots_.size())) {
    close_edit();
    rename_finishing_ = false;
    return;
  }
  const std::wstring old_path = slots_[static_cast<size_t>(index)].item.path;
  const std::wstring neu = buf;
  const RenamePlan plan = PlanRename(old_path, neu);
  // Unchanged name closes silently; it used to hit the invalid branch and
  // refocus the EDIT, hanging on screen after clicking away.
  if (plan.unchanged || old_path == plan.dest) {
    close_edit();
    rename_finishing_ = false;
    return;
  }
  // Invalid/duplicate keeps the edit open on Enter; clicking away reverts
  // to the old name and closes (same toast).
  if (!plan.valid) {
    if (!neu.empty()) {
      ShowToast(plan.error);
    }
    if (focus_loss) {
      close_edit();
    } else {
      SetFocus(edit);
    }
    rename_finishing_ = false;
    return;
  }
  // 允许在大小写不敏感文件系统上执行“仅修改大小写”重命名。
  if (_wcsicmp(old_path.c_str(), plan.dest.c_str()) != 0 &&
      GetFileAttributesW(LongPathForWin32(plan.dest).c_str()) !=
          INVALID_FILE_ATTRIBUTES) {
    ShowToast(L"该名称已存在");
    if (focus_loss) {
      close_edit();
    } else {
      SetFocus(edit);
    }
    rename_finishing_ = false;
    return;
  }
  close_edit();
  rename_finishing_ = false;
  if (!MoveFileW(LongPathForWin32(old_path).c_str(),
                 LongPathForWin32(plan.dest).c_str())) {
    const DWORD err = GetLastError();
    if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
      ShowToast(L"文件正在使用中，请先关闭占用程序后重试");
    } else {
      ShowToast(L"无法重命名，文件可能被占用");
    }
    return;
  }
  SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW, old_path.c_str(),
                 plan.dest.c_str());
  if (on_path_replaced_) {
    on_path_replaced_(old_path, plan.dest);
  }
  if (on_refresh_) {
    on_refresh_();
  }
}

void PublicHost::OpenSelection() {
  // Explorer: Ctrl+Enter / Ctrl+dblclick → new window for folders.
  const bool ctrl_new = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  for (const auto& p : SelectedPaths()) {
    if (ctrl_new) {
      ExploreShellPath(p);
    } else {
      OpenShellPath(p);
    }
  }
}

void PublicHost::BeginOleDrag() {
  rbutton_press_ = false;
  rbutton_dragged_ = false;
  rbutton_icon_ = -1;
  std::vector<std::wstring> paths = SelectedPaths();
  if (paths.empty() && drag_from_ >= 0 &&
      drag_from_ < static_cast<int>(slots_.size())) {
    paths.push_back(slots_[static_cast<size_t>(drag_from_)].item.path);
  }
  if (paths.empty()) {
    return;
  }
  LogLine(L"[public] BeginOleDrag START paths=%zu first=%s", paths.size(), paths[0].c_str());
  POINT drag_start_screen = drag_press_;
  if (hwnd_) {
    ClientToScreen(hwnd_, &drag_start_screen);
  }
  RECT host_wr{};
  if (hwnd_) {
    GetWindowRect(hwnd_, &host_wr);
  }
  std::unordered_map<std::wstring, POINT> orig_seats;
  for (const auto& s : slots_) {
    POINT sc{host_wr.left + (s.bounds.left + s.bounds.right) / 2,
             host_wr.top + (s.bounds.top + s.bounds.bottom) / 2};
    orig_seats[NormalizePinKey(s.item.path)] = sc;
  }
  drag_from_ = -1;
  drag_moved_ = false;
  rubber_ = false;
  rubber_additive_ = false;
  HideMarqueeBand();
  ReleaseCaptureSelf();
  // AIGC START
  // Fences/Explorer: shell drag the selection. Do not rewrite float geometry
  // aggressively after DoDragDrop — that stacked multi-select on one point or
  // erased placements so Refresh looked like「文件消失」.
  bool dropped = ShellDoDragFiles(paths, /*cancel_desktop_self_drop=*/true);
  const bool drag_escaped = LastShellDragWasEscaped();
  POINT pt{};
  GetCursorPos(&pt);
  HWND under = WindowFromPoint(pt);
  LogLine(L"[public] BeginOleDrag FINISHED dropped=%d escaped=%d pt=(%d,%d) under=0x%p",
          dropped ? 1 : 0, drag_escaped ? 1 : 0, pt.x, pt.y, under);
  // 必须用 GetAncestor(cur, GA_PARENT) 沿真实父子链回溯，绝不能用 GetParent()：
  // Win32 对顶层 WS_POPUP 窗口调用 GetParent() 会跳到 GW_OWNER（Progman/WorkerW），
  // 从而把落到 Dock/桌宠/灵动岛/验证器等覆盖层上的松手误判为桌面空白区。
  for (HWND cur = under; cur; cur = GetAncestor(cur, GA_PARENT)) {
    if (cur == marquee_hwnd_) {
      dropped = false;
      break;
    }
    if (cur == hwnd_) {
      // Only treat as self-drop cancel when NOT dropped onto a float folder/bin.
      POINT cp = pt;
      ScreenToClient(hwnd_, &cp);
      const int hslot = HitTest(cp.x, cp.y);
      bool valid_sink = false;
      if (hslot >= 0 && hslot < static_cast<int>(slots_.size()) &&
          !IsSelected(hslot)) {
        const std::wstring& sp = slots_[static_cast<size_t>(hslot)].item.path;
        if (GetLnkNamespaceClsid(sp) ==
            L"{645FF040-5081-101B-9F08-00AA002F954E}") {
          valid_sink = true;
        } else {
          const DWORD a = GetFileAttributesW(sp.c_str());
          valid_sink = a != INVALID_FILE_ATTRIBUTES &&
                       (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }
      }
      if (!valid_sink) {
        dropped = false;
      }
      break;
    }
  }
  // Organized blank: OLE self-drop is cancelled (same-folder CF_HDROP). With
  // Ctrl / Ctrl+Shift / Alt, Explorer would COPY or create .lnk — do that here.
  auto over_desktop_blank = [](POINT screen) {
    HWND hwnd = WindowFromPoint(screen);
    for (HWND cur = hwnd; cur; cur = GetAncestor(cur, GA_PARENT)) {
      wchar_t cls[128] = {};
      GetClassNameW(cur, cls, 128);
      if (wcscmp(cls, L"DeskTidyNativePublic") == 0 ||
          wcscmp(cls, L"DeskTidyNativeMarquee") == 0) {
        return true;
      }
      if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
          wcscmp(cls, L"SHELLDLL_DefView") == 0) {
        return true;
      }
      if (wcsncmp(cls, L"DeskTidy", 8) == 0) {
        return false;
      }
    }
    return false;
  };
  bool modifier_landed = false;
  if (!dropped && over_desktop_blank(pt)) {
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    const bool want_link = (ctrl && shift) || alt;
    const bool want_copy = ctrl && !shift && !alt;
    if (want_link || want_copy) {
      PWSTR desk_raw = nullptr;
      std::wstring desk;
      if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr,
                                         &desk_raw)) &&
          desk_raw) {
        desk = desk_raw;
        CoTaskMemFree(desk_raw);
      }
      if (!desk.empty()) {
        const IconGridMetrics grid = QueryIconGridMetrics();
        const int step = (std::max)(48, grid.cell_w);
        int cascade = 0;
        int ok = 0;
        for (const auto& src : paths) {
          std::wstring dest;
          bool landed_ok = false;
          if (want_link) {
            landed_ok = CreateShortcutIntoDir(hwnd_, src, desk, &dest) &&
                        !dest.empty();
          } else {
            landed_ok =
                MoveOrCopyFileIntoDir(hwnd_, src, desk, /*move=*/false, &dest) &&
                !dest.empty();
          }
          if (!landed_ok) {
            continue;
          }
          SuppressOrganizePath(dest, 24.0 * 3600.0);
          POINT seat{pt.x + cascade * step / 4, pt.y + cascade * step / 4};
          UpsertFloatPlacement(&placements_, dest, current_page_, seat);
          ++cascade;
          ++ok;
        }
        if (ok > 0) {
          modifier_landed = true;
          if (on_placements_changed_) {
            on_placements_changed_(placements_);
          }
          ShowToast(want_link
                        ? (L"已创建快捷方式 " + std::to_wstring(ok) + L" 项")
                        : (L"已复制 " + std::to_wstring(ok) + L" 项"));
        }
      }
    }
  }
  bool placements_dirty = false;
  std::vector<std::wstring> removed_paths;
  for (const auto& p : paths) {
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
      EraseFloatPlacement(&placements_, p);
      placements_dirty = true;
      removed_paths.push_back(p);
      continue;
    }
    if (!dropped && !modifier_landed && !drag_escaped) {
      if (paths.size() == 1 && over_desktop_blank(pt)) {
        LogLine(L"[public] UpsertFloatPlacement path=%s pt=(%d,%d)", p.c_str(), pt.x, pt.y);
        UpsertFloatPlacement(&placements_, p, current_page_, pt);
        placements_dirty = true;
      } else if (paths.size() > 1 && over_desktop_blank(pt)) {
        const int dx = pt.x - drag_start_screen.x;
        const int dy = pt.y - drag_start_screen.y;
        if (std::abs(dx) >= kDragThreshold || std::abs(dy) >= kDragThreshold) {
          auto oit = orig_seats.find(NormalizePinKey(p));
          POINT base = (oit != orig_seats.end()) ? oit->second : pt;
          POINT target_pt{base.x + dx, base.y + dy};
          const RECT wrc = WorkAreaAtPoint(pt);
          target_pt.x = (std::max)(static_cast<int>(wrc.left) + 24,
                        (std::min)(static_cast<int>(wrc.right) - 24, static_cast<int>(target_pt.x)));
          target_pt.y = (std::max)(static_cast<int>(wrc.top) + 24,
                        (std::min)(static_cast<int>(wrc.bottom) - 24, static_cast<int>(target_pt.y)));
          UpsertFloatPlacement(&placements_, p, current_page_, target_pt);
          placements_dirty = true;
        }
      }
    }
    // Esc cancel: keep prior seats. Successful drop while file still exists
    // (e.g. pinned by a fence): RebuildPublicItems heals via FindPin — do not
    // EraseFloat here or icons vanish for a frame / forever if heal races.
  }
  if (!removed_paths.empty()) {
    NotifyRemovedPaths(removed_paths);
  }
  if (placements_dirty && on_placements_changed_) {
    on_placements_changed_(placements_);
  }
  if (on_refresh_) {
    on_refresh_();
  }
  // AIGC END
}

LRESULT CALLBACK PublicHost::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  PublicHost* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<PublicHost*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<PublicHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT PublicHost::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    // Invariant: Never intercept clicks outside the work area (e.g. taskbar, multi-mon borders)
    const RECT work = WorkAreaAtPoint(pt);
    if (pt.y >= work.bottom || pt.y < work.top || pt.x < work.left ||
        pt.x >= work.right) {
      return HTTRANSPARENT;
    }
    // 钩子框选若丢失抬起事件，兜底自动复位，避免空白区永久拦截点击。
    if (rubber_ && GetCapture() != hwnd_ &&
        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
      rubber_ = false;
      rubber_additive_ = false;
      HideMarqueeBand();
    }
    // While capturing / rubber-banding inside work area, keep all moves.
    if (rubber_ || GetCapture() == hwnd_) {
      return HTCLIENT;
    }
    POINT client = pt;
    ScreenToClient(hwnd_, &client);
    const int hit = HitTest(client.x, client.y);
    if (hit >= 0) {
      return HTCLIENT;
    }
    // Pass clicks through fence frames under our bounding box so partitions
    // stay clickable (host spans min→max float cells and often overlaps).
    for (const RECT& b : blocked_) {
      if (pt.x >= b.left && pt.x < b.right && pt.y >= b.top &&
          pt.y < b.bottom) {
        return HTTRANSPARENT;
      }
    }
    // Everything else inside the bounding box is empty host chrome. The host
    // window spans min→max of all float cells, so most of that rectangle is
    // blank; returning HTCLIENT here swallowed clicks meant for whatever app
    // sits underneath (typing into an editor became impossible until the user
    // alt-tabbed away). Only a real icon hit (checked above) may take the
    // click — blank space must pass through.
    return HTTRANSPARENT;
  }
  if (msg == WM_DPICHANGED) {
    InvalidateDisplayGeomCache();
    Reflow();
    return 0;
  }
  if (msg == kDeskTidyMsgIconsPreloaded) {
    // STA icon worker finished the cold batch queued by SetItems — re-resolve
    // just those slots from the now-warm master cache and repaint. FillMissingIcons
    // only touches slots whose icon is null AND whose (path,size) is now cached,
    // so a batch for a stale item list is a cheap no-op.
    FillMissingIcons();
    return 0;
  }
  if (msg == WM_APP + 60) {
    if ((lparam & 8) != 0) {
      ClearSelection();
      return 0;
    }
    const int vk = static_cast<int>(wparam);
    const bool ctrl = (lparam & 1) != 0;
    const bool shift = (lparam & 2) != 0;
    const bool typeahead = (lparam & 4) != 0;
    if (typeahead) {
      // fence_keys posts Unicode char in wParam (ToUnicodeEx).
      if (wparam) {
        TypeAheadFind(static_cast<wchar_t>(wparam));
      }
      return 0;
    }
    HandlePublicHotkey(vk, ctrl, shift);
    return 0;
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      // Desktop overlay invariant: never activate or change Z-order on click,
      // keeping public floats strictly below all app windows, prompts, and dialogs.
      // MA_NOACTIVATE, never MA_NOACTIVATEANDEAT. ANDEAT discards the mouse message
      // which prevents WM_LBUTTONDOWN / selection / drag / double-click from firing.
      return MA_NOACTIVATE;
    case WM_CAPTURECHANGED: {
      if (self_releasing_capture_ ||
          reinterpret_cast<HWND>(lparam) == hwnd_) {
        return 0;
      }
      const bool was_rubber = rubber_;
      rubber_ = false;
      rubber_additive_ = false;
      drag_from_ = -1;
      drag_moved_ = false;
      rbutton_press_ = false;
      rbutton_dragged_ = false;
      rbutton_icon_ = -1;
      HideMarqueeBand();
      if (was_rubber) {
        Present();
      }
      return 0;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd_, &ps);
      EndPaint(hwnd_, &ps);
      Present();
      return 0;
    }
    case WM_LBUTTONDOWN: {
      SetFenceKeyTarget(hwnd_);
      if (on_activated_) {
        on_activated_();
      }
      // MA_NOACTIVATE press never moves focus; end our own rename here
      // (clicking the EDIT itself never reaches this host).
      if (rename_edit_) {
        FinishInlineRename(true, /*focus_loss=*/true);
      }
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      drag_from_ = HitTest(x, y);
      LogLine(L"[public] LBUTTONDOWN pt=(%d,%d) drag_from=%d", x, y, drag_from_);
      drag_moved_ = false;
      drag_press_ = {x, y};
      rubber_ = false;
      rubber_additive_ = false;
      const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      lbutton_was_selected_ = false;
      if (drag_from_ >= 0) {
        HideMarqueeBand();
        EnsureSelSize();
        lbutton_was_selected_ = IsSelected(drag_from_);
        if (shift && selection_anchor_ >= 0) {
          SelectRange(selection_anchor_, drag_from_);
        } else if (ctrl) {
          ToggleSelected(drag_from_);
        } else if (!lbutton_was_selected_) {
          SelectOnly(drag_from_);
        }
        Present();
        SetCapture(hwnd_);
      } else {
        // Explorer/Fences: blank click clears selection; host geometry fixed.
        const bool had_sel = HasSelection();
        if (!ctrl) {
          ClearSelection();
        }
        rubber_ = true;
        rubber_additive_ = ctrl;
        rubber_origin_ = {x, y};
        rubber_rc_ = {x, y, x, y};
        rubber_sel_finger_.clear();
        if (had_sel && !ctrl) {
          Present();
        }
        SetCapture(hwnd_);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      tracking_mouse_ = false;
      if (tip_index_ >= 0) {
        UpdateHoverTip(-1);
      }
      return 0;
    case WM_MOUSEMOVE: {
      // TTF_TRACK tooltips stay pinned until told otherwise; without a leave
      // notification the name tip hung over the desktop after the cursor left.
      if (!tracking_mouse_) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd_;
        tracking_mouse_ = TrackMouseEvent(&tme) != FALSE;
      }
      if (rbutton_press_ && (wparam & MK_RBUTTON) && rbutton_icon_ >= 0 &&
          !rbutton_dragged_) {
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        if (std::abs(x - rbutton_press_pt_.x) >= kDragThreshold ||
            std::abs(y - rbutton_press_pt_.y) >= kDragThreshold) {
          rbutton_dragged_ = true;
          rbutton_press_ = false;
          drag_from_ = rbutton_icon_;
          rbutton_icon_ = -1;
          ReleaseCaptureSelf();
          BeginOleDrag();
          return 0;
        }
      }
      if ((wparam & MK_LBUTTON) == 0) {
        const int hit =
            HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        if (hit != tip_index_) {
          UpdateHoverTip(hit);
        } else if (hit >= 0 && tip_) {
          POINT pt{};
          GetCursorPos(&pt);
          SendMessageW(tip_, TTM_TRACKPOSITION, 0,
                       MAKELPARAM(pt.x + 12, pt.y + 16));
        }
        break;
      }
      UpdateHoverTip(-1);
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      if (rubber_) {
        rubber_rc_ = {rubber_origin_.x, rubber_origin_.y, x, y};
        const int bw = std::abs(rubber_rc_.right - rubber_rc_.left);
        const int bh = std::abs(rubber_rc_.bottom - rubber_rc_.top);
        if (bw >= kDragThreshold || bh >= kDragThreshold) {
          SelectIntersecting(rubber_rc_);
        }
        PresentRubberFast();
        return 0;
      }
      if (drag_from_ < 0) {
        break;
      }
      if (!drag_moved_ &&
          (std::abs(x - drag_press_.x) >= kDragThreshold ||
           std::abs(y - drag_press_.y) >= kDragThreshold)) {
        drag_moved_ = true;
        EnsureSelSize();
        if (!IsSelected(drag_from_)) {
          SelectOnly(drag_from_);
        }
      }
      if (!drag_moved_) {
        return 0;
      }
      // AIGC START
      // Fences/Explorer: multi-select → shell drag as soon as threshold is met
      // (do not wait for "outside host"; glyph padding used to fire OLE early
      // then wipe placements).
      // Ctrl / Alt drag → COPY /.lnk via OLE (never plain seat reorder).
      const bool drag_ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool drag_shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      if (WantDropLinkEffect() || (drag_ctrl && !drag_shift)) {
        BeginOleDrag();
        return 0;
      }
      int sel_count = 0;
      for (char c : selected_) {
        if (c) {
          ++sel_count;
        }
      }
      if (sel_count > 1) {
        BeginOleDrag();
        return 0;
      }
      const int hit = HitTest(x, y);
      POINT screen{x, y};
      ClientToScreen(hwnd_, &screen);
      RECT wr{};
      GetWindowRect(hwnd_, &wr);
      const bool outside_host =
          screen.x < wr.left || screen.x >= wr.right || screen.y < wr.top ||
          screen.y >= wr.bottom;
      if (outside_host || hit < 0) {
        BeginOleDrag();
        return 0;
      }
      if (hit != drag_from_) {
        // Dragging onto Recycle Bin goes through OLE drop (PathDropTarget) so
        // simply hovering past Recycle Bin never interrupts drag with a prompt.
        if (hit >= 0 && hit < static_cast<int>(slots_.size())) {
          const std::wstring& p = slots_[static_cast<size_t>(hit)].item.path;
          if (GetLnkNamespaceClsid(p) ==
              L"{645FF040-5081-101B-9F08-00AA002F954E}") {
            BeginOleDrag();
            return 0;
          }
        }
        ReorderTo(drag_from_, hit);
        drag_from_ = hit;
        SelectOnly(hit);
      }
      // AIGC END
      return 0;
    }
    case WM_LBUTTONUP: {
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      ReleaseCaptureSelf();
      if (rubber_) {
        rubber_rc_ = {rubber_origin_.x, rubber_origin_.y, x, y};
        // Tiny drag = click blank, not a marquee (Explorer threshold).
        const int bw = std::abs(rubber_rc_.right - rubber_rc_.left);
        const int bh = std::abs(rubber_rc_.bottom - rubber_rc_.top);
        const bool real_marquee =
            bw >= kDragThreshold || bh >= kDragThreshold;
        if (real_marquee) {
          SelectIntersecting(rubber_rc_);
        }
        rubber_ = false;
        rubber_additive_ = false;
        HideMarqueeBand();
        if (real_marquee) {
          Present();
        }
        drag_from_ = -1;
        drag_moved_ = false;
        return 0;
      }
      if (!drag_moved_) {
        const int hit = HitTest(x, y);
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        // Explorer/Fences: plain click collapses; slow second click on the
        // *name* starts inline rename (glyph re-click keeps selection).
        if (hit >= 0 && !ctrl && !shift) {
          const bool was_selected =
              (hit == drag_from_) && lbutton_was_selected_;
          const DWORD now = GetTickCount();
          const UINT dbl = GetDoubleClickTime();
          if (hit == last_icon_click_ &&
              now - last_icon_click_tick_ <= dbl) {
            last_icon_click_ = -1;
            last_icon_click_tick_ = 0;
            SelectOnly(hit);
            Present();
          } else {
            last_icon_click_ = hit;
            last_icon_click_tick_ = now;
            if (was_selected) {
              RECT label{};
              if (IconLabelRect(static_cast<size_t>(hit), &label) &&
                  x >= label.left && x < label.right && y >= label.top &&
                  y < label.bottom) {
                BeginInlineRename();
              } else {
                SelectOnly(hit);
                Present();
              }
            } else {
              SelectOnly(hit);
              Present();
            }
          }
        } else if (hit < 0) {
          last_icon_click_ = -1;
          last_icon_click_tick_ = 0;
          ClearSelection();
          Present();
        }
      }
      drag_from_ = -1;
      drag_moved_ = false;
      return 0;
    }
    case WM_LBUTTONDBLCLK: {
      last_icon_click_ = -1;
      last_icon_click_tick_ = 0;
      const int hit =
          HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit >= 0 && hit < static_cast<int>(slots_.size())) {
        SelectOnly(hit);
        // Explorer: Alt+dblclick → Properties; Ctrl+dblclick folder → new window.
        if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
          ShowShellPathsProperties(hwnd_, SelectedPaths());
        } else if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
          ExploreShellPath(slots_[static_cast<size_t>(hit)].item.path);
        } else {
          OpenShellPath(slots_[static_cast<size_t>(hit)].item.path);
        }
        Present();
      }
      return 0;
    }
    case WM_MBUTTONUP: {
      // Explorer: middle-click folder → new window; files open normally.
      const int hit =
          HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit >= 0 && hit < static_cast<int>(slots_.size()) &&
          !slots_[static_cast<size_t>(hit)].item.path.empty()) {
        if (!IsSelected(hit)) {
          SelectOnly(hit);
        }
        ExploreShellPath(slots_[static_cast<size_t>(hit)].item.path);
        Present();
      }
      return 0;
    }
    case WM_RBUTTONDOWN: {
      SetFenceKeyTarget(hwnd_);
      if (on_activated_) {
        on_activated_();
      }
      if (rename_edit_) {
        FinishInlineRename(true, /*focus_loss=*/true);
      }
      rbutton_press_ = true;
      rbutton_dragged_ = false;
      rbutton_press_pt_ = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      rbutton_icon_ = HitTest(rbutton_press_pt_.x, rbutton_press_pt_.y);
      if (rbutton_icon_ >= 0) {
        EnsureSelSize();
        if (!IsSelected(rbutton_icon_)) {
          SelectOnly(rbutton_icon_);
          Present();
        }
        SetCapture(hwnd_);
      }
      return 0;
    }
    case WM_RBUTTONUP: {
      const bool was_drag = rbutton_dragged_;
      rbutton_press_ = false;
      rbutton_dragged_ = false;
      rbutton_icon_ = -1;
      if (!drag_moved_) {
        ReleaseCaptureSelf();
      }
      if (was_drag) {
        return 0;
      }
      const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      POINT pt{};
      GetCursorPos(&pt);
      if (hit >= 0) {
        EnsureSelSize();
        if (!IsSelected(hit)) {
          SelectOnly(hit);
          Present();
        }
        ShowSlotMenu(hit, pt);
      } else {
        // Blank float chrome: Explorer desktop background menu (Paste / New…).
        ShowBackgroundMenu(pt);
      }
      return 0;
    }
    case WM_KEYDOWN: {
      const int vk = static_cast<int>(wparam);
      const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      HandlePublicHotkey(vk, ctrl, shift);
      return 0;
    }
    case WM_DESTROY:
      if (hwnd_) {
        RevokePathDropTarget(hwnd_);
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

bool PublicHost::IsSelected(int index) const {
  return index >= 0 && index < static_cast<int>(selected_.size()) &&
         selected_[static_cast<size_t>(index)] != 0;
}

void PublicHost::Paint(HDC hdc, bool draw_selection, bool draw_rubber) {
  EnsureGdiplus();
  // Process-lifetime brushes — Present/Paint allocates these every frame under
  // rubber-band / selection storms (many apps open → ULW tax).
  static Gdiplus::SolidBrush* s_hit = nullptr;
  static Gdiplus::SolidBrush* s_sel = nullptr;
  static Gdiplus::SolidBrush* s_focus = nullptr;
  static Gdiplus::SolidBrush* s_rubber_fill = nullptr;
  static Gdiplus::Pen* s_rubber_pen = nullptr;
  if (!s_hit) {
    s_hit = new Gdiplus::SolidBrush(Gdiplus::Color(1, 0, 0, 0));
    s_sel = new Gdiplus::SolidBrush(Gdiplus::Color(90, 0, 120, 215));
    s_focus = new Gdiplus::SolidBrush(Gdiplus::Color(40, 0, 120, 215));
    s_rubber_fill = new Gdiplus::SolidBrush(Gdiplus::Color(40, 0, 120, 215));
    s_rubber_pen = new Gdiplus::Pen(Gdiplus::Color(200, 0, 120, 215), 1.f);
  }
  {
    Gdiplus::Graphics g0(hdc);
    g0.Clear(Gdiplus::Color(0, 0, 0, 0));
    // ULW_ALPHA hit-tests by alpha: fully clear pixels never get mouse input,
    // so rubber-band multi-select on "blank" could not start. Alpha=1 plate is
    // strictly clipped to each monitor's work area so heterogeneous multi-monitor
    // bounding boxes never leave alpha>0 pixels over any taskbar.
    RECT screen_wr{};
    GetWindowRect(hwnd_, &screen_wr);
    const auto& mons = CachedMonitorList();
    if (!mons.empty()) {
      for (const auto& mon : mons) {
        RECT inter{};
        if (IntersectRect(&inter, &screen_wr, &mon.work)) {
          g0.FillRectangle(s_hit,
                           static_cast<int>(inter.left - screen_wr.left),
                           static_cast<int>(inter.top - screen_wr.top),
                           static_cast<int>(inter.right - inter.left),
                           static_cast<int>(inter.bottom - inter.top));
        }
      }
    } else {
      RECT wr{};
      GetClientRect(hwnd_, &wr);
      g0.FillRectangle(s_hit, 0, 0, static_cast<int>(wr.right - wr.left),
                       static_cast<int>(wr.bottom - wr.top));
    }
  }
  // Cut ghost opacity matches fence / Python _CUT_GHOST_OPACITY ≈ 0.42.
  constexpr BYTE kCutOpacity = 107;
  const auto& cut_set = PublicCutPathSet();
  // Icons must be composited through GDI+ (see DrawIconCached) so the alpha
  // channel survives ULW_ALPHA; plain DrawIconEx left them invisible.
  {
    Gdiplus::Graphics gi(hdc);
    for (size_t i = 0; i < slots_.size(); ++i) {
      const auto& s = slots_[i];
      if (draw_selection && i < selected_.size() && selected_[i]) {
        gi.FillRectangle(s_sel,
                         static_cast<INT>(s.bounds.left),
                         static_cast<INT>(s.bounds.top),
                         static_cast<INT>(s.bounds.right - s.bounds.left),
                         static_cast<INT>(s.bounds.bottom - s.bounds.top));
      } else if (draw_selection && selection_focus_ == static_cast<int>(i) &&
                 s_focus) {
        // Ctrl+Arrow focus ring (not selected).
        gi.FillRectangle(s_focus,
                         static_cast<INT>(s.bounds.left),
                         static_cast<INT>(s.bounds.top),
                         static_cast<INT>(s.bounds.right - s.bounds.left),
                         static_cast<INT>(s.bounds.bottom - s.bounds.top));
      }
      if (s.icon) {
        const bool is_cut =
            !cut_set.empty() &&
            cut_set.find(PublicLowerPath(s.item.path)) != cut_set.end();
        const int draw_icon = (std::max)(
            16, static_cast<int>(s.icon_rc.right - s.icon_rc.left));
        DrawIconCached(gi, s.icon, s.icon_rc.left, s.icon_rc.top, draw_icon,
                       is_cut ? kCutOpacity : 255);
      }
    }
    if (draw_rubber && rubber_) {
      RECT r = rubber_rc_;
      if (r.left > r.right) {
        std::swap(r.left, r.right);
      }
      if (r.top > r.bottom) {
        std::swap(r.top, r.bottom);
      }
      gi.FillRectangle(s_rubber_fill, static_cast<INT>(r.left),
                       static_cast<INT>(r.top),
                       static_cast<INT>(r.right - r.left),
                       static_cast<INT>(r.bottom - r.top));
      gi.DrawRectangle(s_rubber_pen, static_cast<INT>(r.left),
                       static_cast<INT>(r.top),
                       static_cast<INT>(r.right - r.left),
                       static_cast<INT>(r.bottom - r.top));
    }
  }
  // Captions: Explorer white + dark glow (readable on light wallpaper).
  RECT wr{};
  if (hwnd_) {
    GetWindowRect(hwnd_, &wr);
  }
  Gdiplus::Graphics g(hdc);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
  g.SetTextContrast(4);
  for (const auto& s : slots_) {
    const int slot_dpi = s.dpi > 0 ? s.dpi : SystemDpi();
    EnsureCaptionFonts(slot_dpi);
    const std::wstring& name = s.item.name.empty() ? s.item.path : s.item.name;
    Gdiplus::RectF box(
        static_cast<Gdiplus::REAL>(s.bounds.left + 2),
        static_cast<Gdiplus::REAL>(s.icon_rc.bottom + 2),
        static_cast<Gdiplus::REAL>(s.bounds.right - s.bounds.left - 4),
        static_cast<Gdiplus::REAL>(s.bounds.bottom - s.icon_rc.bottom - 2));
    const bool is_cut =
        !cut_set.empty() &&
        cut_set.find(PublicLowerPath(s.item.path)) != cut_set.end();
    DrawExplorerCaption(g, name, box, *caption_font_, *caption_fmt_,
                        is_cut ? kCutOpacity : 255);
  }
}

// AIGC START
void PublicHost::PresentRubberFast() {
  if (!hwnd_ || !rubber_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
    return;
  }
  // 统一 16ms (60fps) 节流：将 PresentMarqueeBand 纳入节流，
  // 防止 500~1000Hz 鼠标移动风暴每像素全量上传框选位图拖垮主线程。
  const ULONGLONG now = GetTickCount64();
  if (rubber_present_ms_ && now - rubber_present_ms_ < 16) {
    return;
  }
  rubber_present_ms_ = now;

  // Fences: rubber band is its own overlay — icon host never moves.
  PresentMarqueeBand();

  std::vector<char> finger;
  SelectionFingerprint(&finger);
  if (finger == rubber_sel_finger_) {
    return;
  }
  rubber_sel_finger_ = std::move(finger);

  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  if (!EnsureRubberBaseCache(w, h)) {
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib =
        CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib && bits) {
      HGDIOBJ old = SelectObject(mem, dib);
      std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
      Paint(mem, true, /*draw_rubber=*/false);
      POINT origin{wr.left, wr.top};
      SIZE size{w, h};
      POINT src{0, 0};
      BLENDFUNCTION blend{};
      blend.BlendOp = AC_SRC_OVER;
      blend.SourceConstantAlpha = 255;
      blend.AlphaFormat = AC_SRC_ALPHA;
      UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0, &blend,
                          ULW_ALPHA);
      SelectObject(mem, old);
      DeleteObject(dib);
    } else if (dib) {
      DeleteObject(dib);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return;
  }

  // Reuse the cached Present back-buffer for the composite (base + selection)
  // instead of a fresh CreateCompatibleDC + CreateDIBSection every frame.
  if (!EnsurePresentBuffer(w, h)) {
    return;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  HDC mem = present_dc_;
  const size_t nbytes =
      static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  std::memcpy(present_bits_, rubber_base_bits_, nbytes);
  EnsureGdiplus();
  {
    static Gdiplus::SolidBrush* s_sel_fast = nullptr;
    if (!s_sel_fast) {
      s_sel_fast = new Gdiplus::SolidBrush(Gdiplus::Color(90, 0, 120, 215));
    }
    Gdiplus::Graphics gi(mem);
    for (size_t i = 0; i < slots_.size(); ++i) {
      if (i >= selected_.size() || !selected_[i]) {
        continue;
      }
      const auto& s = slots_[i];
      gi.FillRectangle(s_sel_fast, static_cast<INT>(s.bounds.left),
                       static_cast<INT>(s.bounds.top),
                       static_cast<INT>(s.bounds.right - s.bounds.left),
                       static_cast<INT>(s.bounds.bottom - s.bounds.top));
    }
  }
  POINT origin{wr.left, wr.top};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0, &blend,
                      ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}
// AIGC END

void PublicHost::Present() {
  if (!hwnd_) {
    return;
  }
  if (defer_present_) {
    layer_dirty_ = true;
    return;
  }
  // Soft-park / pre-Show: never ULW while hidden (Win11 blank-after-Show).
  if (!IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
    layer_dirty_ = true;
    return;
  }
  if (rubber_) {
    PresentRubberFast();
    return;
  }
  HideMarqueeBand();
  ClearRubberBaseCache();
  rubber_sel_finger_.clear();
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  if (!EnsurePresentBuffer(w, h)) {
    return;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  HDC mem = present_dc_;
  std::memset(present_bits_, 0,
              static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  Paint(mem, /*draw_selection=*/true, /*draw_rubber=*/false);
  POINT origin{wr.left, wr.top};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  const BOOL ok =
      UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0, &blend,
                           ULW_ALPHA)
          ? TRUE
          : FALSE;
  ReleaseDC(nullptr, screen);
  if (!ok) {
    LogLine(L"[public] UpdateLayeredWindow failed err=%lu size=%dx%d",
            GetLastError(), w, h);
    layer_dirty_ = true;
    return;
  }
  layer_dirty_ = false;
}

void PublicHost::RefreshLayer() {
  if (!hwnd_ || slots_.empty()) {
    return;
  }
  if (defer_present_) {
    layer_dirty_ = true;
    return;
  }
  // Map first when wanted, then blit. Raise/SoftSeat can clear ULW while
  // IsWindowVisible stays TRUE — always re-upload after seating.
  if (want_visible_) {
    if (IsIconic(hwnd_)) {
      ShowWindow(hwnd_, SW_RESTORE);
    } else if (!IsWindowVisible(hwnd_)) {
      ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    }
    AttachToDesktopLayer();
  }
  if (want_visible_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  } else if (want_visible_) {
    layer_dirty_ = true;
  }
}
