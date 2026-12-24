#include "fence_window.h"
#include "desktop_dblclick.h"

#include "fence_keys.h"

#include "desktop_shell.h"
#include "display_geom.h"
#include "fence_style.h"
#include "icon_actions.h"
#include "icon_reuse_guard.h"
#include "log.h"
#include "namespace_icons.h"
#include "paths_util.h"
#include "pin_store.h"
#include "shell_clipboard.h"
#include "i18n.h"
#include "shell_context_menu.h"
#include "theme_surface.h"
#include "toast.h"
#include "whitelist.h"

#include <ShlObj.h>
#include <Shellapi.h>
#include <commctrl.h>
#include <imm.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cwchar>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "imm32.lib")

namespace {
// Defined with the other EDIT subclasses below; the filter box is created
// long before that point in the file.
LRESULT CALLBACK FilterEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                LPARAM lparam);
constexpr wchar_t kClassName[] = L"DeskTidyNativeFence";
constexpr int kHeaderH0 = 32;
constexpr int kCollapsedH0 = 44;
constexpr int kPad0 = 10;
// Wider cells + 2-line captions (Explorer / Fences / Python FenceIconItem).
constexpr int kCellW0 = 96;
constexpr int kCellH0 = 102;
constexpr int kIconSize0 = 40;  // match Python FenceIconItem.DEFAULT_ICON_SIZE
constexpr int kListRowH0 = 28;
constexpr int kListIcon0 = 22;
constexpr int kDragThreshold = 6;
constexpr int kEdge = 6;
// Compact grid-cell rhythm @96dpi. The old Explorer pitch reserved a full
// 2-line shelf plus generous plate/cell padding in every row, so a one-line
// caption sat over roughly two blank text lines. Rows now size to the
// tallest caption actually in the row (see LayoutCellsTo).
constexpr int kGridLabelGap0 = 4;    // icon -> caption
constexpr int kGridPlatePadY0 = 5;   // plate padding above/below content
constexpr int kGridRowGap0 = 4;      // breathing room between plate rows

void EnsureGdiplusStarted() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}
// DeskTidy extras prepended to the hosted shell menu (ids 1..99).
constexpr int kExtFenceRefresh = 1;
constexpr int kExtFenceHide = 2;
constexpr int kExtFenceDissolve = 3;
constexpr int kExtFenceLock = 4;
// Freezes icon set/order (Fences keeps this separate from position lock).
constexpr int kExtFenceLockContent = 16;
constexpr int kExtFenceRename = 5;
constexpr int kExtFenceCollapse = 6;
// Formal blank-menu extras (were fallback-only) — ids stay in 1..99.
constexpr int kExtFencePortalSet = 7;
constexpr int kExtFencePortalClear = 8;
constexpr int kExtFencePortalUp = 9;
constexpr int kExtFencePortalRoot = 17;
// constexpr int kExtFenceSortName = 10;  // RETIRED（排序预设化，见下方说明）
constexpr int kExtFenceAutoHide = 15;
constexpr int kExtFenceFadeIdle = 18;
constexpr UINT kTimerAutoHide = 77;
// Idle fade animation tick + how dim a fence goes when the pointer is away.
constexpr UINT kTimerIdleFade = 79;
constexpr BYTE kIdleFadeAlpha = 150;
constexpr int kIdleFadeStep = 18;
constexpr UINT kIdleFadeIntervalMs = 30;
// Drag-to-edge auto-scroll tick (Explorer keeps scrolling while the cursor
// rests against the edge; mouse-move alone would stop as soon as it settles).
constexpr UINT kTimerDragScroll = 78;
// One-shot flush for a throttled hover-chrome repaint (UpdateHoverTip). Guarantees
// the highlight still lands when the cursor stops mid-cell or leaves the fence
// before the next WM_MOUSEMOVE.
constexpr UINT kTimerHoverFlush = 81;
constexpr int kHoverRepaintThrottleMs = 16;
// One-shot debounce for drop-shadow re-renders while a live resize stream
// is in flight: rebuilding the shadow bitmap (two box-blur passes + a full
// ULW upload) on every intermediate size makes the drag itself stutter, so
// SyncShadow only follows position during the stream and renders once it
// settles (this timer) or ends (WM_EXITSIZEMOVE).
constexpr UINT kTimerShadowRender = 80;
constexpr UINT kShadowRenderDebounceMs = 80;
// Marquee repaint cadence while the rubber band is live (~60 Hz).
constexpr ULONGLONG kRubberPresentThrottleMs = 16;
// RETIRED: 排序子菜单 ids（名称/日期/大小/类型/手动/创建日期/升降序）与
// 间距子菜单 ids 91–94 —— 标签/间距/排序已预设化（2 行/标准/手动），
// 菜单项与处理分支删除，id 槽位保留不复用。
// constexpr int kExtFenceSortName = 10;
// constexpr int kExtFenceSortDate = 11;
// constexpr int kExtFenceSortSize = 12;
// constexpr int kExtFenceSortType = 13;
// constexpr int kExtFenceSortManual = 14;
// constexpr int kExtFenceSortCreated = 19;
// constexpr int kExtFenceSpacingCompact = 91;
// constexpr int kExtFenceSpacingNormal = 92;
// constexpr int kExtFenceSpacingWide = 93;
// constexpr int kExtFenceSpacingXl = 94;
constexpr int kExtFenceShowTitle = 95;
// Tabbed fences: join/leave a tab group.
constexpr int kExtFenceTabJoin = 96;
constexpr int kExtFenceTabLeave = 97;
constexpr int kExtFenceViewGrid = 20;
constexpr int kExtFenceViewList = 21;
// Quick filter box (Fences-style type-to-narrow).
constexpr int kExtFenceFilter = 22;
// constexpr int kExtFenceSortAsc = 23;   // RETIRED（见上）
// constexpr int kExtFenceSortDesc = 24;  // RETIRED（见上）
constexpr int kExtFenceSettings = 25;
// RETIRED: ids 30–35 were the per-fence opacity submenu (跟随/40/55/70/85/
// 不透明). Opacity tuning was folded into the style presets — the menu items
// and handlers are gone, but the id slots stay reserved here so they are
// never reused for a different meaning.
// constexpr int kExtFenceOpaFollow = 30;
// constexpr int kExtFenceOpa40 = 31;
// constexpr int kExtFenceOpa55 = 32;
// constexpr int kExtFenceOpa70 = 33;
// constexpr int kExtFenceOpa85 = 34;
// constexpr int kExtFenceOpaOpaque = 35;
constexpr int kExtFencePageBase = 40;   // 40..51 → page 0..11
constexpr int kExtFenceStyleBase = 60;  // 60..66 → 6 themes + chameleon
constexpr int kExtUnpin = 1;
constexpr int kExtWhitelist = 2;
constexpr int kExtMovePage = 3;
constexpr int kExtOpenNotes = 4;
bool g_class_registered = false;
// Drop-shadow sibling window (see SyncShadow): click-through layered window
// seated directly below the fence. The fence's own geometry / hit-testing is
// never touched — the shadow is pure decoration on its own surface.
constexpr wchar_t kShadowClassName[] = L"DeskTidyNativeFenceShadow";
bool g_shadow_class_registered = false;
constexpr int kShadowPad0 = 24;  // min surface margin around the fence
                                 // (@96dpi); grows with the preset's
                                 // shadow_blur + shadow_dy (琉璃 19+10)
// Peak shadow alpha + colour come from the preset's shadow ARGB field
// (mockup2) — the former light/dark two-step constants are retired.

// The shadow lives in the desktop band like every other overlay, so it
// takes the same desktop-chrome filtering as the fence itself (and clock /
// dock / pet / page bar): Win+D must never minimize it away from its
// fence, and the show-desktop parking move must not tear it out of the
// fence's z-order. Everything else stays with DefWindowProcW.
LRESULT CALLBACK ShadowWindowProc(HWND hwnd, UINT msg, WPARAM wparam,
                                  LPARAM lparam) {
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(
        reinterpret_cast<WINDOWPOS*>(lparam));
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

std::wstring DesktopDirectory() {
  PWSTR p = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
    std::wstring dir(p);
    CoTaskMemFree(p);
    return dir;
  }
  return L"";
}

int FenceDpi(HWND hwnd) {
  using Fn = UINT(WINAPI*)(HWND);
  static Fn get_dpi = reinterpret_cast<Fn>(
      GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
  if (get_dpi && hwnd) {
    const UINT dpi = get_dpi(hwnd);
    if (dpi > 0) {
      return static_cast<int>(dpi);
    }
  }
  HDC dc = GetDC(nullptr);
  const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
  ReleaseDC(nullptr, dc);
  return dpi > 0 ? dpi : 96;
}

std::wstring Widen(const std::string& s) {
  std::wstring out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
  }
  return out;
}

// Explorer / Fences style: translucent accent plate. Must use GDI+ (not GDI
// RoundRect) so per-pixel alpha stays valid for UpdateLayeredWindow.
//
// `fill`/`edge` are owned by the caller and built once per PresentLayered —
// they used to be allocated here for every selected/hover/focus cell (and
// selected cells are painted twice per Present), which is pure churn.
void PaintSelectionChrome(Gdiplus::Graphics& g, Gdiplus::SolidBrush& fill,
                          Gdiplus::Pen* edge, int left, int top, int right,
                          int bottom, int radius) {
  const int w = right - left;
  const int h = bottom - top;
  if (w < 4 || h < 4) {
    return;
  }
  Gdiplus::GraphicsPath path;
  const int rr = (std::min)(radius * 2, (std::min)(w, h));
  if (rr > 2) {
    path.AddArc(left, top, rr, rr, 180.f, 90.f);
    path.AddArc(right - rr, top, rr, rr, 270.f, 90.f);
    path.AddArc(right - rr, bottom - rr, rr, rr, 0.f, 90.f);
    path.AddArc(left, bottom - rr, rr, rr, 90.f, 90.f);
    path.CloseFigure();
  } else {
    path.AddRectangle(Gdiplus::Rect(left, top, w, h));
  }
  g.FillPath(&fill, &path);
  if (edge) {
    g.DrawPath(edge, &path);
  }
}

// ARGB DWORD (preset fields) → GDI+ colour.
Gdiplus::Color ArgbColor(DWORD argb) {
  return Gdiplus::Color(static_cast<BYTE>((argb >> 24) & 0xFF),
                        static_cast<BYTE>((argb >> 16) & 0xFF),
                        static_cast<BYTE>((argb >> 8) & 0xFF),
                        static_cast<BYTE>(argb & 0xFF));
}
Gdiplus::Color CrAlpha(COLORREF c, int a) {
  return Gdiplus::Color(static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
                        GetRValue(c), GetGValue(c), GetBValue(c));
}

// ---- Panel texture tiles (成套主题) --------------------------------------
// 128² tiles generated once per (kind, alpha, tint, light) and tiled with a
// TextureBrush inside the panel clip — the result lands in panel_chrome_,
// so per-frame cost is zero. Deterministic LCG so every fence of a theme
// shows the same grain and chrome rebuilds are pixel-stable.
uint32_t TextureRand(uint32_t* state) {
  *state = *state * 1664525u + 1013904223u;
  return *state >> 8;
}

Gdiplus::Bitmap* TextureTile(FenceTexture kind, BYTE alpha, COLORREF tint,
                             bool light) {
  if (kind == FenceTexture::kNone || alpha == 0) {
    return nullptr;
  }
  const uint64_t key = (static_cast<uint64_t>(kind) << 56) |
                       (static_cast<uint64_t>(alpha) << 48) |
                       (static_cast<uint64_t>(light ? 1 : 0) << 40) |
                       static_cast<uint32_t>(tint);
  static std::unordered_map<uint64_t, Gdiplus::Bitmap*> cache;
  const auto it = cache.find(key);
  if (it != cache.end()) {
    return it->second;
  }
  if (cache.size() >= 24) {  // chameleon hue drift must not grow unbounded
    for (auto& kv : cache) {
      delete kv.second;
    }
    cache.clear();
  }
  constexpr int kTile = 128;
  auto* bmp = new Gdiplus::Bitmap(kTile, kTile, PixelFormat32bppPARGB);
  if (bmp->GetLastStatus() != Gdiplus::Ok) {
    delete bmp;
    return nullptr;
  }
  uint32_t rng = 0x9E3779B9u ^ static_cast<uint32_t>(kind) * 2654435761u;
  if (kind == FenceTexture::kNoise) {
    // Fine grain: per-pixel speckle, white on dark / ink on light, alpha
    // jittered 0..alpha so it reads as material, not dirt.
    Gdiplus::BitmapData data{};
    Gdiplus::Rect rect(0, 0, kTile, kTile);
    if (bmp->LockBits(&rect, Gdiplus::ImageLockModeWrite,
                      PixelFormat32bppPARGB, &data) == Gdiplus::Ok) {
      const BYTE tr = light ? GetRValue(tint) : 255;
      const BYTE tg = light ? GetGValue(tint) : 255;
      const BYTE tb = light ? GetBValue(tint) : 255;
      for (int y = 0; y < kTile; ++y) {
        auto* row = static_cast<BYTE*>(data.Scan0) +
                    static_cast<size_t>(y) * data.Stride;
        for (int x = 0; x < kTile; ++x) {
          const uint32_t r = TextureRand(&rng);
          const int a = (r % 3 == 0)
                            ? 0
                            : static_cast<int>((r >> 4) % (alpha + 1));
          BYTE* px = row + x * 4;  // BGRA premultiplied
          px[0] = static_cast<BYTE>(tb * a / 255);
          px[1] = static_cast<BYTE>(tg * a / 255);
          px[2] = static_cast<BYTE>(tr * a / 255);
          px[3] = static_cast<BYTE>(a);
        }
      }
      bmp->UnlockBits(&data);
    }
  } else {
    Gdiplus::Graphics g(bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (kind == FenceTexture::kCrackle) {
      // 开片: a sparse web of short jagged polylines in the glaze tint.
      // Segments stay inside the tile with a margin so tiling seams do
      // not draw a visible grid; alpha is the DESIGN 46 at most.
      Gdiplus::Pen pen(CrAlpha(tint, alpha), 1.0f);
      Gdiplus::Pen faint(CrAlpha(tint, alpha / 2), 1.0f);
      for (int i = 0; i < 26; ++i) {
        float x = 6.f + static_cast<float>(TextureRand(&rng) % 116);
        float y = 6.f + static_cast<float>(TextureRand(&rng) % 116);
        float ang = static_cast<float>(TextureRand(&rng) % 628) / 100.f;
        const int segs = 3 + static_cast<int>(TextureRand(&rng) % 4);
        for (int s = 0; s < segs; ++s) {
          const float len = 7.f + static_cast<float>(TextureRand(&rng) % 14);
          const float nx = x + len * std::cos(ang);
          const float ny = y + len * std::sin(ang);
          g.DrawLine((i % 3 == 0) ? &faint : &pen, x, y, nx, ny);
          x = (std::max)(2.f, (std::min)(126.f, nx));
          y = (std::max)(2.f, (std::min)(126.f, ny));
          ang += (static_cast<float>(TextureRand(&rng) % 160) - 80.f) / 100.f;
        }
      }
    } else {  // kBrushed: 横拉丝 horizontal hairlines, alternating light/dark
      for (int y = 0; y < kTile; ++y) {
        const uint32_t r = TextureRand(&rng);
        if (r % 3 == 0) {
          continue;
        }
        const int a = static_cast<int>((r >> 4) % (alpha + 1));
        const bool bright = (r & 0x100) != 0;
        Gdiplus::Pen pen(
            bright ? Gdiplus::Color(static_cast<BYTE>(a), 255, 226, 180)
                   : Gdiplus::Color(static_cast<BYTE>(a), 20, 10, 4),
            1.0f);
        const float x0 = static_cast<float>(TextureRand(&rng) % 32);
        const float x1 = 96.f + static_cast<float>(TextureRand(&rng) % 32);
        g.DrawLine(&pen, x0, static_cast<float>(y) + 0.5f, x1,
                   static_cast<float>(y) + 0.5f);
      }
    }
  }
  cache[key] = bmp;
  return bmp;
}

// ---- Ornament PNG assets (标题左侧徽记) ----------------------------------
// Convention: native/assets/ornaments/<stem>_<size>.png, stem =
// cloud/obsidian/celadon/sunset/navy/glass, size tiers 30/60/90 chosen by
// the device-px box. Missing asset → nullptr and the caller falls back to
// the preset's title dot; misses are re-probed at most every 10s so assets
// landing while the app runs are picked up without a restart.
Gdiplus::Bitmap* OrnamentBitmap(const std::string& stem, int box_px) {
  if (stem.empty() || box_px <= 0) {
    return nullptr;
  }
  const int tier = box_px <= 36 ? 30 : (box_px <= 72 ? 60 : 90);
  struct Entry {
    Gdiplus::Bitmap* bmp = nullptr;
    DWORD probed_tick = 0;
  };
  static std::unordered_map<std::string, Entry> cache;
  const std::string key = stem + "_" + std::to_string(tier);
  const DWORD now = GetTickCount();
  const auto it = cache.find(key);
  if (it != cache.end() &&
      (it->second.bmp || now - it->second.probed_tick < 10000)) {
    return it->second.bmp;
  }
  // Preferred tier first, then the others (a lone 90px asset still beats
  // the fallback dot; GDI+ bicubic downscale keeps it clean).
  const int tiers[3] = {tier, tier == 90 ? 60 : 90, 30};
  // 琉璃资产 stem 两种命名都认：约定 glass，资产任务实际落盘
  // liquid_glass（与 preset id 一致）——两者都探，免得整套饰品回退圆点。
  const std::string stems[2] = {
      stem, stem == "glass" ? "liquid_glass" : stem};
  Gdiplus::Bitmap* found = nullptr;
  const std::wstring exe = NativeExeDir();
  for (int t = 0; t < 3 && !found; ++t) {
    if (t > 0 && tiers[t] == tier) {
      continue;
    }
    for (int si = 0; si < 2 && !found; ++si) {
    if (si > 0 && stems[si] == stems[0]) {
      continue;
    }
    const std::wstring leaf = L"ornaments\\" + Widen(stems[si]) + L"_" +
                              std::to_wstring(tiers[t]) + L".png";
    const std::wstring candidates[] = {
        JoinPath(exe, L"assets\\" + leaf),
        JoinPath(exe, L"..\\assets\\" + leaf),
        JoinPath(exe, L"..\\..\\assets\\" + leaf),
        JoinPath(exe, L"native\\assets\\" + leaf),
    };
    for (const auto& path : candidates) {
      if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      auto* bmp = new Gdiplus::Bitmap(path.c_str());
      if (bmp->GetLastStatus() == Gdiplus::Ok && bmp->GetWidth() > 0) {
        found = bmp;
        break;
      }
      delete bmp;
    }
    }
  }
  Entry& e = cache[key];
  if (e.bmp && e.bmp != found) {
    delete e.bmp;
  }
  e.bmp = found;
  e.probed_tick = now;
  return found;
}

// opacity: 255 = full; ~107 (~0.42) matches Python cut ghost.
// Builds an owned premultiplied 32bpp bitmap for `icon` drawn at `dest`
// (source size = the icon's native color width clamped to [dest, 256]).
// Returns nullptr on failure; the caller owns the returned Gdiplus::Bitmap.
Gdiplus::Bitmap* BuildPremultipliedIcon(HICON icon, int dest, BYTE opacity) {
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
  // Draw at the icon's native size (after jumbo trim), never below dest.
  // Capping to dest*2 forced DrawIconEx's StretchBlt downscale — soft Chrome /
  // Cursor. Cache only dest×dest; the native DIB is temporary.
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
  // DrawIconEx writes PARGB. Downscale: un-premultiply so bicubic sees straight
  // color. 1:1: keep PARGB as-is (re-multiplying would darken).
  for (int i = 0; i < n; ++i) {
    BYTE* p = px + i * 4;
    BYTE a = p[3];
    if (a == 0 && (p[0] | p[1] | p[2])) {
      a = 255;  // legacy 24bpp source with bogus 0 alpha
    }
    if (src != dest) {
      if (a > 0 && a < 255) {
        p[0] = static_cast<BYTE>((std::min)(255, (p[0] * 255) / a));
        p[1] = static_cast<BYTE>((std::min)(255, (p[1] * 255) / a));
        p[2] = static_cast<BYTE>((std::min)(255, (p[2] * 255) / a));
      }
      if (opacity < 255) {
        a = static_cast<BYTE>((a * opacity) / 255);
      }
      p[3] = a;
    } else if (opacity < 255) {
      p[0] = static_cast<BYTE>((p[0] * opacity) / 255);
      p[1] = static_cast<BYTE>((p[1] * opacity) / 255);
      p[2] = static_cast<BYTE>((p[2] * opacity) / 255);
      p[3] = static_cast<BYTE>((a * opacity) / 255);
    }
  }
  // Visible-content bbox: source icons carry very different transparent
  // padding (folder glyph wide/short, document narrow/tall, app tiles full
  // bleed), so drawing the full square made glyphs look off-centre and
  // unevenly sized inside the plate. Fit the visible content into the dest
  // box, centred, with the upscale capped at 1.3x nominal so intentionally
  // small glyphs do not balloon past full-bleed neighbours.
  int bx0 = src, by0 = src, bx1 = -1, by1 = -1;
  for (int yy = 0; yy < src; ++yy) {
    const BYTE* row = px + static_cast<size_t>(yy) * src * 4;
    for (int xx = 0; xx < src; ++xx) {
      const BYTE* p = row + xx * 4;
      int a = p[3];
      if (a == 0 && (p[0] | p[1] | p[2])) {
        a = 255;  // legacy 24bpp source with bogus 0 alpha
      }
      if (a > 20) {
        if (xx < bx0) bx0 = xx;
        if (xx > bx1) bx1 = xx;
        if (yy < by0) by0 = yy;
        if (yy > by1) by1 = yy;
      }
    }
  }
  Gdiplus::Bitmap* out = new Gdiplus::Bitmap(dest, dest, PixelFormat32bppPARGB);
  {
    Gdiplus::Graphics g2(out);
    g2.Clear(Gdiplus::Color(0, 0, 0, 0));
    const bool has_content = bx1 >= bx0 && by1 >= by0;
    const int bw = has_content ? (bx1 - bx0 + 1) : src;
    const int bh = has_content ? (by1 - by0 + 1) : src;
    const float nominal = static_cast<float>(dest) / static_cast<float>(src);
    float scale = nominal;
    if (has_content && (bw < src || bh < src)) {
      const float fit = (std::min)(static_cast<float>(dest) / bw,
                                   static_cast<float>(dest) / bh);
      scale = (std::min)(fit, nominal * 1.3f);
    }
    const float dw = bw * scale;
    const float dh = bh * scale;
    const Gdiplus::RectF dst((dest - dw) / 2.f, (dest - dh) / 2.f, dw, dh);
    if (src == dest && scale == nominal && bw == src && bh == src) {
      Gdiplus::Bitmap ref(src, src, src * 4, PixelFormat32bppPARGB,
                          static_cast<BYTE*>(bits));
      g2.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
      g2.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
      g2.DrawImage(&ref, 0, 0, dest, dest);
    } else if (src == dest) {
      // PARGB pixels, resampled only for the bbox fit.
      Gdiplus::Bitmap ref(src, src, src * 4, PixelFormat32bppPARGB,
                          static_cast<BYTE*>(bits));
      g2.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
      g2.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      g2.DrawImage(&ref, dst, static_cast<Gdiplus::REAL>(bx0),
                   static_cast<Gdiplus::REAL>(by0),
                   static_cast<Gdiplus::REAL>(bw),
                   static_cast<Gdiplus::REAL>(bh), Gdiplus::UnitPixel);
    } else {
      Gdiplus::Bitmap ref(src, src, src * 4, PixelFormat32bppARGB,
                          static_cast<BYTE*>(bits));
      g2.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
      g2.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      g2.DrawImage(&ref, dst, static_cast<Gdiplus::REAL>(bx0),
                   static_cast<Gdiplus::REAL>(by0),
                   static_cast<Gdiplus::REAL>(bw),
                   static_cast<Gdiplus::REAL>(bh), Gdiplus::UnitPixel);
    }
  }
  SelectObject(mem, old);
  DeleteObject(dib);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return out;
}

std::wstring LowerPath(std::wstring s) {
  for (auto& c : s) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  return s;
}

// Cut-path set cached by clipboard sequence number (avoids the per-cell
// O(cut) linear _wcsicmp walk per cell during Paint).
DWORD g_cut_seq = 0xFFFFFFFF;
std::unordered_set<std::wstring> g_cut_set;

const std::unordered_set<std::wstring>& CutPathSet() {
  const DWORD seq = GetClipboardSequenceNumber();
  if (seq != g_cut_seq) {
    g_cut_seq = seq;
    g_cut_set.clear();
    std::vector<std::wstring> files;
    bool cut = false;
    if (ClipboardGetFilesWithEffect(&files, &cut) && cut) {
      for (auto& p : files) {
        g_cut_set.insert(LowerPath(std::move(p)));
      }
    }
  }
  return g_cut_set;
}
}  // namespace

// Scale a 96-dpi design value by this window's cached DPI. Cached because S()
// runs per cell inside hit-test and paint loops.
int FenceWindow::S(int px) const {
  if (dpi_ <= 0) {
    if (!hwnd_) {
      // No window yet: FenceDpi falls back to the system DPI, which may be
      // another monitor's. Use it for this call only — caching it poisoned
      // every later S() until the next WM_DPICHANGED (AUDIT2/3 P2).
      return MulDiv(px, FenceDpi(nullptr), 96);
    }
    dpi_ = FenceDpi(hwnd_);
  }
  return MulDiv(px, dpi_, 96);
}

void FenceWindow::ClearIconCache() {
  for (auto& kv : icon_cache_) {
    delete kv.second;
  }
  icon_cache_.clear();
}

void FenceWindow::DrawIconCached(Gdiplus::Graphics& g, HICON icon, int x, int y,
                                 int dest, BYTE opacity) {
  if (!icon || dest <= 0) {
    return;
  }
  const IconCacheKey key{icon, dest, opacity};
  auto it = icon_cache_.find(key);
  Gdiplus::Bitmap* bmp = nullptr;
  if (it == icon_cache_.end()) {
    // Bounded layer cache (AUDIT5 P2): evict a batch before inserting
    // past the cap instead of growing for the process lifetime.
    iconreuse::TrimLayerIconCache(
        &icon_cache_, [](Gdiplus::Bitmap* b) { delete b; });
    bmp = BuildPremultipliedIcon(icon, dest, opacity);
    if (!bmp) {
      return;
    }
    icon_cache_.emplace(key, bmp);
  } else {
    bmp = it->second;
  }
  // 1:1 nearest; downscale (≤2× cache) with bilinear. Global HighQualityBicubic
  // on PARGB uses negative weights and dark-fringe-blurs icons.
  const Gdiplus::InterpolationMode prev = g.GetInterpolationMode();
  const Gdiplus::PixelOffsetMode prev_px = g.GetPixelOffsetMode();
  if (static_cast<int>(bmp->GetWidth()) == dest &&
      static_cast<int>(bmp->GetHeight()) == dest) {
    g.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
  } else {
    g.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
  }
  g.DrawImage(bmp, x, y, dest, dest);
  g.SetInterpolationMode(prev);
  g.SetPixelOffsetMode(prev_px);
}

void FenceWindow::EnsureFonts(int title_px, int caption_px, int footer_px) {
  if (!caption_family_) {
    caption_family_ = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
    if (!caption_family_->IsAvailable()) {
      delete caption_family_;
      // GenericSansSerif() returns a process-lifetime static; borrow it.
      caption_family_ = const_cast<Gdiplus::FontFamily*>(
          Gdiplus::FontFamily::GenericSansSerif());
      caption_family_borrowed_ = true;
    }
  }
  if (!title_font_ || cached_title_px_ != title_px) {
    delete title_font_;
    title_font_ = new Gdiplus::Font(
        caption_family_, static_cast<Gdiplus::REAL>(title_px),
        Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    cached_title_px_ = title_px;
  }
  if (!caption_font_ || cached_caption_px_ != caption_px) {
    delete caption_font_;
    caption_font_ = new Gdiplus::Font(
        caption_family_, static_cast<Gdiplus::REAL>(caption_px),
        Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    cached_caption_px_ = caption_px;
  }
  if (!footer_font_ || cached_footer_px_ != footer_px) {
    delete footer_font_;
    footer_font_ = new Gdiplus::Font(
        caption_family_, static_cast<Gdiplus::REAL>(footer_px),
        Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    cached_footer_px_ = footer_px;
  }
}

// Drag-count badge font, cached the same way as the chrome fonts. The badge
// keeps Segoe UI Bold so the glyphs stay identical to the old per-frame build.
void FenceWindow::EnsureBadgeFont(int badge_px) {
  if (!badge_family_) {
    badge_family_ = new Gdiplus::FontFamily(L"Segoe UI");
  }
  if (!badge_font_ || cached_badge_px_ != badge_px) {
    delete badge_font_;
    badge_font_ = new Gdiplus::Font(
        badge_family_, static_cast<Gdiplus::REAL>(badge_px),
        Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    cached_badge_px_ = badge_px;
  }
}

// Footer count band: the StringFormat is constant and the brush only varies
// with caption_color_, so both are cached across Presents.
void FenceWindow::EnsureFooterFormat() {
  if (!footer_fmt_) {
    footer_fmt_ = new Gdiplus::StringFormat();
    footer_fmt_->SetAlignment(Gdiplus::StringAlignmentNear);
    footer_fmt_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
    footer_fmt_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    footer_fmt_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  }
  if (!footer_brush_ || footer_brush_color_ != caption_color_) {
    delete footer_brush_;
    // α215 (was 190): footer count sat at 3.08-3.33:1 panel-only on
    // cloud/celadon worst-case wallpaper; 215 matches the unselected
    // tab ink and stays below the 255 caption.
    footer_brush_ = new Gdiplus::SolidBrush(Gdiplus::Color(
        215, GetRValue(caption_color_), GetGValue(caption_color_),
        GetBValue(caption_color_)));
    footer_brush_color_ = caption_color_;
  }
}

void FenceWindow::EnsurePaintFormats() {
  if (paint_fmt_tab_) {
    return;
  }
  paint_fmt_tab_ = new Gdiplus::StringFormat();
  paint_fmt_tab_->SetAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_tab_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_tab_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  paint_fmt_tab_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  paint_fmt_title_ = new Gdiplus::StringFormat();
  paint_fmt_title_->SetAlignment(Gdiplus::StringAlignmentNear);
  paint_fmt_title_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_title_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  paint_fmt_title_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  paint_fmt_list_ = new Gdiplus::StringFormat();
  paint_fmt_list_->SetAlignment(Gdiplus::StringAlignmentNear);
  paint_fmt_list_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_list_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  paint_fmt_list_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  paint_fmt_grid_ = new Gdiplus::StringFormat();
  paint_fmt_grid_->SetAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_grid_->SetLineAlignment(Gdiplus::StringAlignmentNear);
  paint_fmt_grid_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  paint_fmt_grid_->SetFormatFlags(Gdiplus::StringFormatFlagsLineLimit);
  paint_fmt_sel_ = new Gdiplus::StringFormat();
  paint_fmt_sel_->SetAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_sel_->SetLineAlignment(Gdiplus::StringAlignmentNear);
  paint_fmt_sel_->SetTrimming(Gdiplus::StringTrimmingNone);
  paint_fmt_ellipsis_ = new Gdiplus::StringFormat();
  paint_fmt_ellipsis_->SetAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_ellipsis_->SetLineAlignment(Gdiplus::StringAlignmentNear);
  paint_fmt_ellipsis_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  paint_fmt_ellipsis_->SetFormatFlags(Gdiplus::StringFormatFlagsLineLimit);
  paint_fmt_cc_ = new Gdiplus::StringFormat();
  paint_fmt_cc_->SetAlignment(Gdiplus::StringAlignmentCenter);
  paint_fmt_cc_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
}

void FenceWindow::ReleaseFonts() {
  delete caption_font_;
  delete title_font_;
  delete footer_font_;
  delete badge_font_;
  if (caption_family_ && !caption_family_borrowed_) {
    delete caption_family_;
  }
  if (badge_family_) {
    delete badge_family_;
  }
  delete footer_brush_;
  delete footer_fmt_;
  footer_brush_ = nullptr;
  footer_brush_color_ = 0;
  footer_fmt_ = nullptr;
  delete paint_fmt_tab_;
  delete paint_fmt_title_;
  delete paint_fmt_list_;
  delete paint_fmt_grid_;
  delete paint_fmt_sel_;
  delete paint_fmt_ellipsis_;
  delete paint_fmt_cc_;
  paint_fmt_tab_ = nullptr;
  paint_fmt_title_ = nullptr;
  paint_fmt_list_ = nullptr;
  paint_fmt_grid_ = nullptr;
  paint_fmt_sel_ = nullptr;
  paint_fmt_ellipsis_ = nullptr;
  paint_fmt_cc_ = nullptr;
  caption_font_ = nullptr;
  title_font_ = nullptr;
  footer_font_ = nullptr;
  badge_font_ = nullptr;
  badge_family_ = nullptr;
  caption_family_ = nullptr;
  caption_family_borrowed_ = false;
  cached_title_px_ = 0;
  cached_caption_px_ = 0;
  cached_footer_px_ = 0;
  cached_badge_px_ = 0;
}

void FenceWindow::ApplyStyle() {
  const auto* preset = FenceStyleById(style_id_);
  style_id_ = preset->id;
  // 预设即唯一真相：背景 / 强调 / 标题 / 不透明度 / 圆角 / 折射高光一律取
  // 预设值。存量布局里的单分区覆盖（has_custom_colors_ / opacity_override_
  // / radius_override_）与已下线的全局玻璃微调不再咨询——成员仍随布局解析
  // 与回写（兼容旧文件），但不影响渲染。
  bg_ = preset->background;
  bg_top_ = preset->bg_top;
  bg_mid_ = preset->bg_mid;
  mid_pos_ = preset->mid_pos;
  alpha_top_ = preset->alpha_top;
  alpha_mid_ = preset->alpha_mid;
  alpha_bottom_ = preset->alpha_bottom;
  texture_ = preset->texture;
  texture_alpha_ = preset->texture_alpha;
  sheen_ = preset->sheen;
  sheen_color_ = preset->sheen_color;
  edge_ = preset->edge;
  edge_color_ = preset->edge_color;
  plate_ = preset->plate;
  plate_radius_ = preset->plate_radius;
  plate_edge_ = preset->plate_edge;
  title_dot_ = preset->title_dot;
  decor_ = preset->decor;
  decor_color_ = preset->decor_color;
  ornament_ = preset->ornament;
  ornament_color_ = preset->ornament_color;
  ornament_size_ = preset->ornament_size;
  ornament_id_ = preset->ornament_id ? preset->ornament_id : "";
  shadow_ = preset->shadow;
  shadow_blur_ = preset->shadow_blur;
  shadow_dy_ = preset->shadow_dy;
  tab_radius_ = preset->tab_radius;
  accent_ = preset->accent;
  title_color_ = preset->title;
  caption_color_ = preset->title;
  panel_alpha_ = preset->alpha;
  radius_ = preset->radius;
  specular_pct_ = preset->specular;
  light_panel_ = preset->light;
  if (hwnd_) {
    // Per-pixel alpha via UpdateLayeredWindow only — do not call
    // SetLayeredWindowAttributes (it disables subsequent ULW updates).
    // Soft-park: never ULW while hidden (Win11 blank-after-Show).
    if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
      PresentLayered();
    } else {
      layer_dirty_ = true;
    }
  }
}

void FenceWindow::SetPage(int page) {
  if (page < 0) {
    page = 0;
  }
  // 迁移当前几何到目标页并清理旧页残留条目，避免目标页历史 visible=false 导致移入后消失。
  FencePageGeometry geo = GeometryForPage(page_);
  geo.visible = true;
  page_ = page;
  pages_ = {page_};
  page_geometries_.clear();
  page_geometries_[page_] = geo;
}

void FenceWindow::SetPages(std::vector<int> pages) {
  pages_.clear();
  std::vector<char> seen(64, 0);
  for (int p : pages) {
    if (p < 0 || p >= 64 || seen[static_cast<size_t>(p)]) {
      continue;
    }
    seen[static_cast<size_t>(p)] = 1;
    pages_.push_back(p);
  }
  if (pages_.empty()) {
    pages_.push_back(page_);
  }
  page_ = pages_[0];
}

bool FenceWindow::OnPage(int page) const {
  if (pages_.empty()) {
    return page == page_;
  }
  for (int p : pages_) {
    if (p == page) {
      return true;
    }
  }
  return false;
}

void FenceWindow::TogglePageMembership(int page) {
  if (page < 0) {
    return;
  }
  // A locked page must not gain or lose fences — same invariant App enforces
  // for create/delete/move of whole fences.
  if (page_locked_query_ && page_locked_query_(page)) {
    ShowToast(Tr("fence_page_locked_move"));
    return;
  }
  if (OnPage(page)) {
    if (pages_.size() <= 1) {
      return;  // keep at least one page
    }
    pages_.erase(std::remove(pages_.begin(), pages_.end(), page),
                 pages_.end());
    if (!OnPage(page_)) {
      page_ = pages_.empty() ? 0 : pages_[0];
    }
  } else {
    pages_.push_back(page);
  }
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::RemapPagesAfterDelete(int deleted) {
  if (deleted < 0) {
    return;
  }
  std::vector<int> src = pages_.empty() ? std::vector<int>{page_} : pages_;
  std::vector<int> next;
  next.reserve(src.size());
  std::vector<char> seen(64, 0);
  for (int p : src) {
    if (p == deleted) {
      continue;
    }
    if (p > deleted) {
      --p;
    }
    if (p < 0 || p >= 64 || seen[static_cast<size_t>(p)]) {
      continue;
    }
    seen[static_cast<size_t>(p)] = 1;
    next.push_back(p);
  }
  if (next.empty()) {
    next.push_back(0);
  }
  pages_ = std::move(next);
  if (page_ == deleted || !OnPage(page_)) {
    page_ = pages_[0];
  } else if (page_ > deleted) {
    --page_;
  }
  std::map<int, FencePageGeometry> geos;
  for (const auto& kv : page_geometries_) {
    int p = kv.first;
    if (p == deleted) {
      continue;
    }
    if (p > deleted) {
      --p;
    }
    geos[p] = kv.second;
  }
  page_geometries_ = std::move(geos);
}

bool FenceWindow::ResolveLayerSize(int* out_w, int* out_h) const {
  if (!out_w || !out_h || !hwnd_ || !IsWindow(hwnd_) || IsIconic(hwnd_)) {
    return false;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  int w = static_cast<int>(wr.right - wr.left);
  int h = static_cast<int>(wr.bottom - wr.top);
  const int chrome_min = S(kCollapsedH0);
  const int owned_h =
      collapsed_ ? chrome_min : (std::max)(expanded_h_, kFenceExpandedFloor);
  // Explorer create/copy/attach can report a transient tiny HWND rect.
  // UpdateLayeredWindow would then permanently shrink/blank the fence
  // (Fences keep an application-owned size for the layered surface).
  if (w < 80) {
    const FencePageGeometry g = GeometryForPage(page_);
    w = (std::max)(120, g.w > 0 ? g.w : 200);
  }
  // Height is application-owned (Fences-class). Trust HWND only while the
  // user is live-dragging an edge — otherwise shell churn / a bad persist
  // (display-scale ×10) would stretch the layered frame to full screen.
  if (collapsed_) {
    h = chrome_min;
  } else if (resizing_) {
    if (h < 100) {
      h = owned_h;
    }
  } else {
    h = owned_h;
  }
  *out_w = (std::max)(1, w);
  *out_h = (std::max)(1, h);
  return true;
}

void FenceWindow::InvalidatePanelChromeCache() {
  panel_chrome_.clear();
  panel_chrome_w_ = 0;
  panel_chrome_h_ = 0;
  panel_chrome_radius_ = -1;
}

void FenceWindow::ReleaseLayerBuffer() {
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
  layer_buf_w_ = 0;
  layer_buf_h_ = 0;
  InvalidatePanelChromeCache();
}

bool FenceWindow::EnsureLayerBuffer(int w, int h) {
  if (w <= 0 || h <= 0) {
    return false;
  }
  if (layer_dc_ && layer_dib_ && layer_bits_ && layer_buf_w_ == w &&
      layer_buf_h_ == h) {
    return true;
  }
  ReleaseLayerBuffer();
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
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
    if (dib) {
      DeleteObject(dib);
    }
    if (mem) {
      DeleteDC(mem);
    }
    return false;
  }
  layer_old_ = SelectObject(mem, dib);
  layer_dc_ = mem;
  layer_dib_ = dib;
  layer_bits_ = bits;
  layer_buf_w_ = w;
  layer_buf_h_ = h;
  return true;
}

namespace {
// Full-field preset comparison for the panel-chrome cache key. Every
// field that can influence chrome pixels is compared (id/name pointers by
// value); ornament_id is compared separately by the caller because the
// snapshot stores the pointer, not the string.
bool SamePresetForChrome(const FenceStylePreset& a,
                         const FenceStylePreset& b) {
  return a.background == b.background && a.bg_top == b.bg_top &&
         a.bg_mid == b.bg_mid && a.mid_pos == b.mid_pos &&
         a.accent == b.accent && a.title == b.title &&
         a.alpha == b.alpha && a.alpha_top == b.alpha_top &&
         a.alpha_mid == b.alpha_mid && a.alpha_bottom == b.alpha_bottom &&
         a.radius == b.radius && a.specular == b.specular &&
         a.plate == b.plate && a.plate_radius == b.plate_radius &&
         a.plate_edge == b.plate_edge && a.shadow == b.shadow &&
         a.shadow_blur == b.shadow_blur && a.shadow_dy == b.shadow_dy &&
         a.light == b.light && a.texture == b.texture &&
         a.texture_alpha == b.texture_alpha && a.sheen == b.sheen &&
         a.sheen_color == b.sheen_color && a.edge == b.edge &&
         a.edge_color == b.edge_color && a.title_dot == b.title_dot &&
         a.decor == b.decor && a.decor_color == b.decor_color &&
         a.ornament == b.ornament &&
         a.ornament_color == b.ornament_color &&
         a.ornament_size == b.ornament_size &&
         a.island_alpha == b.island_alpha &&
         a.dock_alpha == b.dock_alpha && a.bubble_alpha == b.bubble_alpha &&
         a.tab_radius == b.tab_radius;
}

}  // namespace

// 全局液态玻璃材质微调（glass_radius_override / glass_opacity_pct /
// glass_specular_pct）已下线：三个值已整合进各预设自身（半径/alpha/
// FenceStylePreset::specular）。prefs 里仍解析存量字段，但无人应用。

void FenceWindow::PresentLayered() {
  if (!hwnd_) {
    return;
  }
  // Win11 规范：禁止在隐藏窗口上调用 UpdateLayeredWindow（Show 后可能空白）；
  // 记脏等待下次 Show() 补绘。
  if (!IsWindowVisible(hwnd_)) {
    layer_dirty_ = true;
    return;
  }
  int w = 0;
  int h = 0;
  if (!ResolveLayerSize(&w, &h)) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  if ((wr.right - wr.left) != w || (wr.bottom - wr.top) != h) {
    SetOverlayScreenPos(hwnd_, wr.left, wr.top, w, h,
                        SWP_NOZORDER | SWP_NOREDRAW);
  }
  // Always layout for the exact frame we blit — never paint stale cell bounds
  // after a desktop watch / organize refresh (blank body,「共 N 项」left).
  LayoutCellsTo(w, h);

  EnsureGdiplusStarted();

  if (!EnsureLayerBuffer(w, h)) {
    return;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  HDC mem = layer_dc_;
  void* bits = layer_bits_;
  const size_t nbytes =
      static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;

  // Radius / alphas / material come from the active preset only
  // (ApplyStyle resolved them into the *_ members). The chrome cache key
  // is the full preset snapshot: chameleon can flip every material field
  // under the same style_id when the wallpaper changes lightness, so any
  // field left out of the key would serve stale chrome.
  const int radius = (std::max)(0, S(radius_));
  // Key snapshot is built from the applied members (what the chrome is
  // actually drawn from), not re-read from the preset table: if the
  // chameleon palette refreshed but ApplyStyle has not run yet, the key
  // still describes the pixels honestly and the next ApplyStyle rebuilds.
  FenceStylePreset current{};
  current.background = bg_;
  current.bg_top = bg_top_;
  current.bg_mid = bg_mid_;
  current.mid_pos = static_cast<uint8_t>(mid_pos_);
  current.accent = accent_;
  current.title = title_color_;
  current.alpha = panel_alpha_;
  current.alpha_top = alpha_top_;
  current.alpha_mid = alpha_mid_;
  current.alpha_bottom = alpha_bottom_;
  current.radius = radius_;
  current.specular = specular_pct_;
  current.plate = plate_;
  current.plate_radius = static_cast<uint8_t>(plate_radius_);
  current.plate_edge = plate_edge_;
  current.shadow = shadow_;
  current.shadow_blur = static_cast<uint8_t>(shadow_blur_);
  current.shadow_dy = static_cast<uint8_t>(shadow_dy_);
  current.light = light_panel_;
  current.texture = texture_;
  current.texture_alpha = texture_alpha_;
  current.sheen = sheen_;
  current.sheen_color = sheen_color_;
  current.edge = edge_;
  current.edge_color = edge_color_;
  current.title_dot = title_dot_;
  current.decor = decor_;
  current.decor_color = decor_color_;
  current.ornament = ornament_;
  current.ornament_color = ornament_color_;
  current.ornament_size = static_cast<uint8_t>(ornament_size_);
  current.tab_radius = static_cast<uint8_t>(tab_radius_);
  const bool chrome_hit =
      panel_chrome_w_ == w && panel_chrome_h_ == h &&
      panel_chrome_radius_ == radius && panel_chrome_dpi_ == dpi_ &&
      panel_chrome_style_ == style_id_ &&
      panel_chrome_ornament_id_ == ornament_id_ &&
      SamePresetForChrome(panel_chrome_preset_, current) &&
      panel_chrome_.size() == nbytes;
  if (chrome_hit) {
    std::memcpy(bits, panel_chrome_.data(), nbytes);
  } else {
    std::memset(bits, 0, nbytes);
    // Scope the background Graphics. Leaving it alive sets a half-pixel
    // world transform on this DC, which blurs later GDI text and icons.
    Gdiplus::Graphics g(mem);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
    // Panel alphas are CSS-spec values: blend linearly (AssumeLinear) or
    // GDI+ gamma-corrected compositing amplifies the translucent stops.
    g.SetCompositingQuality(Gdiplus::CompositingQualityAssumeLinear);
    const float fw = (std::max)(2.f, static_cast<float>(w) - 1.5f);
    const float fh = (std::max)(2.f, static_cast<float>(h) - 1.5f);
    const float rad_f =
        (std::min)(static_cast<float>(radius), (std::min)(fw, fh) * 0.45f);
    const float rr_f = rad_f * 2.f;
    const int header_h = S(kHeaderH0);
    const bool rounded = rr_f > 2.f && rr_f < fw && rr_f < fh;

    auto build_round_path = [](Gdiplus::GraphicsPath* p, float x, float y,
                               float pw, float ph, float r) {
      p->Reset();
      const float d = r * 2.f;
      p->AddArc(x, y, d, d, 180.f, 90.f);
      p->AddArc(x + pw - d, y, d, d, 270.f, 90.f);
      p->AddArc(x + pw - d, y + ph - d, d, d, 0.f, 90.f);
      p->AddArc(x, y + ph - d, d, d, 90.f, 90.f);
      p->CloseFigure();
    };

    Gdiplus::GraphicsPath path;
    if (rounded) {
      build_round_path(&path, 0.5f, 0.5f, fw, fh, rad_f);
    }
    auto fill_panel = [&](Gdiplus::Brush* brush) {
      if (rounded) {
        g.FillPath(brush, &path);
      } else {
        g.FillRectangle(brush, 0.5f, 0.5f, fw, fh);
      }
    };
    auto clip_panel = [&]() {
      if (rounded) {
        g.SetClip(&path);
      }
    };

    // 1) Three-stop gradient, each stop with its own designed alpha
    //    (云白 158→142→128 高透 … 曜石 240→236→242 近实 … 琉璃 58→45→32).
    {
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, fh),
          CrAlpha(bg_top_, alpha_top_), CrAlpha(bg_, alpha_bottom_));
      Gdiplus::Color stops[3] = {CrAlpha(bg_top_, alpha_top_),
                                 CrAlpha(bg_mid_, alpha_mid_),
                                 CrAlpha(bg_, alpha_bottom_)};
      const float mid = (std::max)(0.05f, (std::min)(0.95f, mid_pos_ / 100.f));
      Gdiplus::REAL pos[3] = {0.0f, mid, 1.0f};
      fill.SetInterpolationColors(stops, pos, 3);
      fill_panel(&fill);
    }

    // 2) Texture (细噪点/开片/横拉丝): pre-generated 128² tile, clipped
    //    to the panel, alpha already baked at the DESIGN strength.
    if (Gdiplus::Bitmap* tile = TextureTile(
            texture_, texture_alpha_,
            texture_ == FenceTexture::kCrackle ? accent_ : title_color_,
            light_panel_)) {
      clip_panel();
      Gdiplus::TextureBrush brush(tile, Gdiplus::WrapModeTile);
      g.FillRectangle(&brush, 0.f, 0.f, fw + 1.f, fh + 1.f);
      if (rounded) {
        g.ResetClip();
      }
    }

    // 3) Sheen — five material lights, strength from sheen_color alpha.
    {
      const Gdiplus::Color sc = ArgbColor(sheen_color_);
      const int sa = sc.GetA();
      auto sheen_col = [&](int a) {
        return Gdiplus::Color(
            static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
            sc.GetR(), sc.GetG(), sc.GetB());
      };
      clip_panel();
      switch (sheen_) {
        case FenceSheen::kSoftTop: {  // 暮金暖顶光
          const float sheen_h =
              static_cast<float>((std::min)(header_h + S(30), h / 2));
          Gdiplus::LinearGradientBrush wash(
              Gdiplus::PointF(0.f, 0.f),
              Gdiplus::PointF(fw * 0.2f, sheen_h), sheen_col(sa),
              sheen_col(0));
          g.FillRectangle(&wash, 0.f, 0.f, fw + 1.f, sheen_h);
          break;
        }
        case FenceSheen::kBlade: {  // 曜石斜切刃光: diagonal light blade
          // Angle clamped on narrow fences so the blade stays a blade,
          // not a wash (DESIGN risk note).
          const float run = (std::max)(fw * 0.55f, static_cast<float>(S(120)));
          Gdiplus::LinearGradientBrush blade(
              Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(run, fh * 0.7f),
              sheen_col(0), sheen_col(0));
          Gdiplus::Color cols[4] = {sheen_col(0), sheen_col(sa),
                                    sheen_col(sa / 3), sheen_col(0)};
          Gdiplus::REAL pos[4] = {0.0f, 0.32f, 0.45f, 0.75f};
          blade.SetInterpolationColors(cols, pos, 4);
          g.FillRectangle(&blade, 0.f, 0.f, fw + 1.f, fh + 1.f);
          break;
        }
        case FenceSheen::kBottomGlow: {  // 深海底部辉光
          const float glow_h = fh * 0.45f;
          Gdiplus::LinearGradientBrush glow(
              Gdiplus::PointF(0.f, fh - glow_h), Gdiplus::PointF(0.f, fh),
              sheen_col(0), sheen_col(sa));
          g.FillRectangle(&glow, 0.f, fh - glow_h, fw + 1.f, glow_h + 1.f);
          break;
        }
        case FenceSheen::kGlazeBand: {  // 青瓷釉面光带: soft diagonal band
          Gdiplus::LinearGradientBrush band(
              Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(fw * 0.8f, fh),
              sheen_col(0), sheen_col(0));
          Gdiplus::Color cols[4] = {sheen_col(sa), sheen_col(sa / 4),
                                    sheen_col(sa * 2 / 3), sheen_col(0)};
          Gdiplus::REAL pos[4] = {0.0f, 0.35f, 0.62f, 1.0f};
          band.SetInterpolationColors(cols, pos, 4);
          g.FillRectangle(&band, 0.f, 0.f, fw + 1.f, fh + 1.f);
          break;
        }
        case FenceSheen::kMirror: {  // 云白/琉璃镜面带
          const float sheen_h =
              static_cast<float>((std::min)(header_h + S(44), h / 2));
          Gdiplus::LinearGradientBrush mirror(
              Gdiplus::PointF(0.f, 0.f),
              Gdiplus::PointF(fw * 0.25f, sheen_h), sheen_col(sa),
              sheen_col(0));
          g.FillRectangle(&mirror, 0.f, 0.f, fw + 1.f, sheen_h);
          // Faint second reflection low on the panel (glass thickness).
          Gdiplus::LinearGradientBrush echo(
              Gdiplus::PointF(0.f, fh * 0.72f), Gdiplus::PointF(0.f, fh),
              sheen_col(0), sheen_col(sa / 4));
          g.FillRectangle(&echo, 0.f, fh * 0.72f, fw + 1.f, fh * 0.28f + 1.f);
          break;
        }
        case FenceSheen::kNone:
          break;
      }
      if (rounded) {
        g.ResetClip();
      }
    }

    // Header separator: 暮金金线渐隐 / 深海波纹由 decor 绘制，其余发丝线。
    if (h > header_h + 2 && decor_ != FenceDecor::kRivetsGoldLine) {
      const Gdiplus::Color mid_col =
          light_panel_ ? Gdiplus::Color(32, 34, 48, 62)
                       : Gdiplus::Color(44, 255, 255, 255);
      const Gdiplus::Color trans_col(0, mid_col.GetR(), mid_col.GetG(),
                                     mid_col.GetB());
      Gdiplus::LinearGradientBrush sep(
          Gdiplus::PointF(0.f, static_cast<float>(header_h)),
          Gdiplus::PointF(fw, static_cast<float>(header_h)), trans_col,
          trans_col);
      Gdiplus::Color colors[3] = {trans_col, mid_col, trans_col};
      Gdiplus::REAL positions[3] = {0.0f, 0.5f, 1.0f};
      sep.SetInterpolationColors(colors, positions, 3);
      Gdiplus::Pen sep_pen(&sep, 1.0f);
      g.DrawLine(&sep_pen, static_cast<float>(S(12)),
                 static_cast<float>(header_h),
                 fw - static_cast<float>(S(12)),
                 static_cast<float>(header_h));
    }

    // Inner top highlight + bottom shade (material edge definition,
    // clipped so line ends follow the corner curve).
    if (rounded) {
      g.SetClip(&path);
      Gdiplus::Pen top_pen(light_panel_ ? Gdiplus::Color(160, 255, 255, 255)
                                        : Gdiplus::Color(41, 255, 255, 255),
                           1.0f);
      g.DrawLine(&top_pen, 0.f, 1.75f, fw + 1.f, 1.75f);
      Gdiplus::Pen bot_pen(light_panel_ ? Gdiplus::Color(18, 34, 48, 62)
                                        : Gdiplus::Color(89, 0, 0, 0),
                           1.0f);
      g.DrawLine(&bot_pen, 0.f, fh - 0.75f, fw + 1.f, fh - 0.75f);
      g.ResetClip();
    }

    // 4) Decor motif (装饰母题).
    {
      const Gdiplus::Color dc = ArgbColor(decor_color_);
      const int da = dc.GetA();
      auto decor_col = [&](int a) {
        return Gdiplus::Color(
            static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
            dc.GetR(), dc.GetG(), dc.GetB());
      };
      clip_panel();
      switch (decor_) {
        case FenceDecor::kCornerTicks: {  // 曜石角刻度 L 标 (TR + BL)
          Gdiplus::Pen pen(decor_col(da), static_cast<float>(S(2)));
          pen.SetStartCap(Gdiplus::LineCapRound);
          pen.SetEndCap(Gdiplus::LineCapRound);
          const float in = static_cast<float>(S(12));
          const float len = static_cast<float>(S(16));
          // Top-right L
          g.DrawLine(&pen, fw - in - len, in, fw - in, in);
          g.DrawLine(&pen, fw - in, in, fw - in, in + len);
          // Bottom-left L
          g.DrawLine(&pen, in, fh - in, in + len, fh - in);
          g.DrawLine(&pen, in, fh - in - len, in, fh - in);
          break;
        }
        case FenceDecor::kRivetsGoldLine: {  // 暮金四角铆钉 + 金线分隔
          const float in = static_cast<float>(S(13));
          const float r = static_cast<float>(S(3));
          Gdiplus::SolidBrush rivet(decor_col(da));
          Gdiplus::SolidBrush glint(Gdiplus::Color(255, 255, 240, 205));
          const float xs[2] = {in, fw - in};
          const float ys[2] = {in, fh - in};
          for (float cx : xs) {
            for (float cy : ys) {
              g.FillEllipse(&rivet, cx - r, cy - r, r * 2.f, r * 2.f);
              const float gr = (std::max)(1.f, r * 0.35f);
              g.FillEllipse(&glint, cx - gr, cy - gr * 1.6f, gr * 2.f,
                            gr * 2.f);
            }
          }
          if (h > header_h + 2) {
            // Gold line fading at both ends under the header.
            const Gdiplus::Color trans(0, dc.GetR(), dc.GetG(), dc.GetB());
            Gdiplus::LinearGradientBrush line(
                Gdiplus::PointF(0.f, static_cast<float>(header_h)),
                Gdiplus::PointF(fw, static_cast<float>(header_h)), trans,
                trans);
            Gdiplus::Color cols[3] = {trans, decor_col(150), trans};
            Gdiplus::REAL pos[3] = {0.0f, 0.5f, 1.0f};
            line.SetInterpolationColors(cols, pos, 3);
            Gdiplus::Pen pen(&line, 1.0f);
            g.DrawLine(&pen, static_cast<float>(S(22)),
                       static_cast<float>(header_h),
                       fw - static_cast<float>(S(22)),
                       static_cast<float>(header_h));
          }
          break;
        }
        case FenceDecor::kWave: {  // 深海底部波纹线
          Gdiplus::Pen pen(decor_col(da), static_cast<float>(S(2)));
          pen.SetStartCap(Gdiplus::LineCapRound);
          pen.SetEndCap(Gdiplus::LineCapRound);
          const float y0 = fh - static_cast<float>(S(14));
          const float amp = static_cast<float>(S(3));
          const float x0 = static_cast<float>(S(18));
          const float x1 = fw - static_cast<float>(S(18));
          if (x1 > x0 + 8.f) {
            const int steps =
                (std::max)(8, static_cast<int>((x1 - x0) / 4.f));
            std::vector<Gdiplus::PointF> pts;
            pts.reserve(static_cast<size_t>(steps) + 1);
            for (int i = 0; i <= steps; ++i) {
              const float x = x0 + (x1 - x0) * i / steps;
              const float y =
                  y0 + amp * std::sin((x - x0) / static_cast<float>(S(18)) *
                                      6.28318f);
              pts.push_back(Gdiplus::PointF(x, y));
            }
            g.DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
          }
          break;
        }
        case FenceDecor::kCornerGlint: {  // 云白/琉璃角折射弧
          const float d = static_cast<float>(S(76));
          Gdiplus::Pen tl(decor_col(da), static_cast<float>(S(2)));
          g.DrawArc(&tl, 2.f, 2.f, d, d, 180.f, 90.f);
          Gdiplus::Pen br(decor_col(da * 2 / 3), static_cast<float>(S(2)));
          g.DrawArc(&br, fw - d - 2.f, fh - d - 2.f, d, d, 0.f, 90.f);
          break;
        }
        case FenceDecor::kSealWatermark: {  // 青瓷右下瓷瓶水印 (α36)
          const int logical_w = dpi_ > 0 ? MulDiv(w, 96, dpi_) : w;
          if (logical_w >= 340 && h > header_h + S(80)) {
            // Vase silhouette: neck + shoulder + belly bezier, accent ink
            // at the decor alpha — a watermark, never competing with icons.
            const float bw = static_cast<float>(S(54));
            const float bh = static_cast<float>(S(84));
            const float bx = fw - bw - static_cast<float>(S(18));
            const float by = fh - bh - static_cast<float>(S(16));
            Gdiplus::GraphicsPath vase;
            vase.AddBezier(bx + bw * 0.38f, by, bx + bw * 0.38f,
                           by + bh * 0.16f, bx + bw * 0.10f, by + bh * 0.24f,
                           bx + bw * 0.08f, by + bh * 0.44f);
            vase.AddBezier(bx + bw * 0.08f, by + bh * 0.44f, bx,
                           by + bh * 0.78f, bx + bw * 0.22f, by + bh,
                           bx + bw * 0.5f, by + bh);
            vase.AddBezier(bx + bw * 0.5f, by + bh, bx + bw * 0.78f,
                           by + bh, bx + bw, by + bh * 0.78f,
                           bx + bw * 0.92f, by + bh * 0.44f);
            vase.AddBezier(bx + bw * 0.92f, by + bh * 0.44f,
                           bx + bw * 0.90f, by + bh * 0.24f,
                           bx + bw * 0.62f, by + bh * 0.16f,
                           bx + bw * 0.62f, by);
            vase.CloseFigure();
            Gdiplus::SolidBrush ink(decor_col(da));
            g.FillPath(&ink, &vase);
          }
          break;
        }
        case FenceDecor::kNone:
          break;
      }
      if (rounded) {
        g.ResetClip();
      }
    }

    // 5) Edge — six material borders, strength from edge_color alpha.
    {
      const Gdiplus::Color ec = ArgbColor(edge_color_);
      const int ea = ec.GetA();
      auto edge_col = [&](int a) {
        return Gdiplus::Color(
            static_cast<BYTE>((std::max)(0, (std::min)(255, a))),
            ec.GetR(), ec.GetG(), ec.GetB());
      };
      auto draw_edge = [&](Gdiplus::Pen* pen, float inset) {
        if (rounded && rad_f > inset + 1.f) {
          Gdiplus::GraphicsPath ep;
          build_round_path(&ep, 0.5f + inset, 0.5f + inset,
                           fw - inset * 2.f, fh - inset * 2.f,
                           rad_f - inset);
          g.DrawPath(pen, &ep);
        } else if (!rounded) {
          g.DrawRectangle(pen, 0.5f + inset, 0.5f + inset,
                          fw - inset * 2.f, fh - inset * 2.f);
        }
      };
      switch (edge_) {
        case FenceEdge::kHairline: {  // 曜石冷蓝发丝
          Gdiplus::Pen pen(edge_col(ea), 1.0f);
          draw_edge(&pen, 0.f);
          break;
        }
        case FenceEdge::kGlaze: {  // 青瓷釉边 + 内白边
          Gdiplus::Pen outer(edge_col(ea), 1.25f);
          draw_edge(&outer, 0.f);
          Gdiplus::Pen inner(Gdiplus::Color(120, 255, 255, 255), 1.0f);
          draw_edge(&inner, 1.5f);
          break;
        }
        case FenceEdge::kMetal: {  // 暮金金属金边 + 顶亮线
          Gdiplus::Pen outer(edge_col(ea), 1.25f);
          draw_edge(&outer, 0.f);
          if (rounded) {
            g.SetClip(&path);
            Gdiplus::Pen top(Gdiplus::Color(200, 255, 240, 205), 1.0f);
            g.DrawLine(&top, rad_f, 1.25f, fw - rad_f, 1.25f);
            g.ResetClip();
          }
          break;
        }
        case FenceEdge::kGlow: {  // 深海三层青辉光 α26/44/92
          Gdiplus::Pen halo2(edge_col(26), 3.0f);
          draw_edge(&halo2, 2.5f);
          Gdiplus::Pen halo1(edge_col(44), 2.0f);
          draw_edge(&halo1, 1.5f);
          Gdiplus::Pen core(edge_col(ea), 1.25f);
          draw_edge(&core, 0.f);
          break;
        }
        case FenceEdge::kRefract: {  // 云白/琉璃折射双层 + 角闪光
          // Diagonal double-ended refraction rim: bright TL → clear waist
          // → secondary BR return light.
          Gdiplus::LinearGradientBrush rim_b(
              Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(fw, fh),
              edge_col(ea), edge_col(ea * 2 / 3));
          Gdiplus::Color cols[4] = {edge_col(ea), edge_col(ea / 4),
                                    edge_col(ea / 5), edge_col(ea * 7 / 10)};
          Gdiplus::REAL pos[4] = {0.0f, 0.36f, 0.70f, 1.0f};
          rim_b.SetInterpolationColors(cols, pos, 4);
          Gdiplus::Pen outer(&rim_b, 1.25f);
          draw_edge(&outer, 0.f);
          Gdiplus::LinearGradientBrush inner_b(
              Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(fw, fh),
              edge_col(ea / 3), edge_col(ea / 8));
          Gdiplus::Pen inner(&inner_b, 1.0f);
          draw_edge(&inner, 1.5f);
          break;
        }
        case FenceEdge::kFlat: {
          Gdiplus::Pen pen(edge_col(ea > 0 ? ea : 90), 1.0f);
          draw_edge(&pen, 0.f);
          break;
        }
      }
    }

    panel_chrome_.resize(nbytes);
    std::memcpy(panel_chrome_.data(), bits, nbytes);
    panel_chrome_w_ = w;
    panel_chrome_h_ = h;
    panel_chrome_radius_ = radius;
    panel_chrome_dpi_ = dpi_;
    panel_chrome_style_ = style_id_;
    panel_chrome_ornament_id_ = ornament_id_;
    panel_chrome_preset_ = current;
  }
  SetGraphicsMode(mem, GM_COMPATIBLE);

  Paint(mem);

  GetWindowRect(hwnd_, &wr);
  POINT origin{wr.left, wr.top};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = fade_alpha_;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0, &blend,
                      ULW_ALPHA);

  ReleaseDC(nullptr, screen);
  layer_dirty_ = false;
  // Present is the fence's "geometry + style settled" point: seat the shadow.
  SyncShadow();
}

void FenceWindow::BlitLayerAtAlpha(BYTE alpha) {
  // Fade steps must not repaint: Paint() walks every cell (icons + captions)
  // and doing that per animation frame is what makes ULW overlays stutter.
  // The layer bitmap already holds the last full render, so only the constant
  // alpha changes here.
  if (!hwnd_ || layer_dirty_ || !IsWindowVisible(hwnd_)) {
    // The fence cannot blit on this step, but the shadow still has to
    // track fade_alpha_ / visibility now instead of one step later.
    SyncShadow();
    return;
  }
  int w = 0;
  int h = 0;
  if (!ResolveLayerSize(&w, &h)) {
    return;
  }
  if (!layer_dc_ || layer_buf_w_ != w || layer_buf_h_ != h) {
    PresentLayered();
    return;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  POINT origin{wr.left, wr.top};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = alpha;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &size, layer_dc_, &src, 0,
                       &blend, ULW_ALPHA);
  ReleaseDC(nullptr, screen);
  // The shadow tracks the same constant alpha (idle fade dims both).
  SyncShadow();
}

// ---------------------------------------------------------------------------
// Drop shadow: a separate click-through layered sibling window seated
// directly below the fence. The fence window's own geometry, hit-testing and
// rendering are untouched; the shadow surface re-renders only when the
// size/radius/blur/light/shadow-ARGB key changes — deferred by a short debounce while
// a live resize stream is in flight — and pure moves are a single
// SetWindowPos (the already-presented layered surface travels with its
// window).
// ---------------------------------------------------------------------------
namespace {

// One separable box-blur pass (horizontal + vertical) over an alpha plane.
// Sliding-window sums keep it O(w*h) regardless of radius.
void BoxBlurAlphaPlane(std::vector<BYTE>* plane, int w, int h, int radius) {
  if (!plane || w <= 0 || h <= 0 || radius <= 0) {
    return;
  }
  std::vector<BYTE>& src = *plane;
  std::vector<BYTE> tmp(src.size());
  const int span = radius * 2 + 1;
  for (int y = 0; y < h; ++y) {
    const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
    int sum = 0;
    for (int x = -radius; x <= radius; ++x) {
      const int cx = (std::min)(w - 1, (std::max)(0, x));
      sum += src[row + static_cast<size_t>(cx)];
    }
    for (int x = 0; x < w; ++x) {
      tmp[row + static_cast<size_t>(x)] = static_cast<BYTE>(sum / span);
      const int out_x = (std::max)(0, x - radius);
      const int in_x = (std::min)(w - 1, x + radius + 1);
      sum += src[row + static_cast<size_t>(in_x)] -
             src[row + static_cast<size_t>(out_x)];
    }
  }
  for (int x = 0; x < w; ++x) {
    int sum = 0;
    for (int y = -radius; y <= radius; ++y) {
      const int cy = (std::min)(h - 1, (std::max)(0, y));
      sum += tmp[static_cast<size_t>(cy) * static_cast<size_t>(w) +
                 static_cast<size_t>(x)];
    }
    for (int y = 0; y < h; ++y) {
      src[static_cast<size_t>(y) * static_cast<size_t>(w) +
          static_cast<size_t>(x)] = static_cast<BYTE>(sum / span);
      const int out_y = (std::max)(0, y - radius);
      const int in_y = (std::min)(h - 1, y + radius + 1);
      sum += tmp[static_cast<size_t>(in_y) * static_cast<size_t>(w) +
                 static_cast<size_t>(x)] -
             tmp[static_cast<size_t>(out_y) * static_cast<size_t>(w) +
                 static_cast<size_t>(x)];
    }
  }
}

}  // namespace

void FenceWindow::EnsureShadowWindow() {
  if (shadow_destroying_) {
    return;
  }
  if (shadow_hwnd_ && IsWindow(shadow_hwnd_)) {
    return;
  }
  shadow_hwnd_ = nullptr;
  if (!g_shadow_class_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ShadowWindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kShadowClassName;
    if (!RegisterClassExW(&wc) &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      return;
    }
    g_shadow_class_registered = true;
  }
  // TRANSPARENT: clicks fall through to the desktop / fence beneath.
  // NOACTIVATE + TOOLWINDOW: never steals focus, never shows in taskbar.
  shadow_hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
      kShadowClassName, nullptr, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
      GetModuleHandleW(nullptr), nullptr);
}

void FenceWindow::DestroyShadowWindow() {
  // Latch first: from here on SyncShadow/EnsureShadowWindow refuse to run,
  // so no position message delivered during teardown can resurrect the
  // shadow once it is destroyed. Also disarm the deferred-render timer:
  // it must never fire into a fence that is going away.
  shadow_destroying_ = true;
  if (hwnd_) {
    KillTimer(hwnd_, kTimerShadowRender);
  }
  shadow_render_pending_ = false;
  shadow_render_force_ = false;
  if (shadow_hwnd_) {
    DestroyWindow(shadow_hwnd_);
    shadow_hwnd_ = nullptr;
  }
  shadow_shown_ = false;
  if (shadow_dc_ && shadow_old_) {
    SelectObject(shadow_dc_, shadow_old_);
    shadow_old_ = nullptr;
  }
  if (shadow_dib_) {
    DeleteObject(shadow_dib_);
    shadow_dib_ = nullptr;
  }
  if (shadow_dc_) {
    DeleteDC(shadow_dc_);
    shadow_dc_ = nullptr;
  }
  shadow_bits_ = nullptr;
  shadow_buf_w_ = 0;
  shadow_buf_h_ = 0;
  shadow_key_w_ = -1;
  shadow_key_h_ = -1;
  shadow_key_radius_ = -1;
  shadow_key_blur_ = -1;
  shadow_key_dy_ = -1;
  shadow_key_shadow_ = 0;
  shadow_blit_alpha_ = 0;
  shadow_ulw_valid_ = false;
}

void FenceWindow::RenderShadowBitmap(int fw, int fh) {
  const int pad = S((std::max)(kShadowPad0, shadow_blur_ + shadow_dy_ + 8));
  const int drop = S(shadow_dy_);
  const int sw = fw + pad * 2;
  const int sh = fh + pad * 2;
  if (sw <= 0 || sh <= 0) {
    return;
  }
  if (!shadow_dc_ || shadow_buf_w_ != sw || shadow_buf_h_ != sh) {
    if (shadow_dc_ && shadow_old_) {
      SelectObject(shadow_dc_, shadow_old_);
      shadow_old_ = nullptr;
    }
    if (shadow_dib_) {
      DeleteObject(shadow_dib_);
      shadow_dib_ = nullptr;
    }
    if (shadow_dc_) {
      DeleteDC(shadow_dc_);
      shadow_dc_ = nullptr;
    }
    shadow_bits_ = nullptr;
    shadow_buf_w_ = 0;
    shadow_buf_h_ = 0;
    HDC screen = GetDC(nullptr);
    if (!screen) {
      return;
    }
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sw;
    bmi.bmiHeader.biHeight = -sh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib =
        CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!mem || !dib || !bits) {
      if (dib) {
        DeleteObject(dib);
      }
      if (mem) {
        DeleteDC(mem);
      }
      return;
    }
    HGDIOBJ old = SelectObject(mem, dib);
    if (!old) {
      // Without a recorded previous object the DIB could never be safely
      // deselected before deletion (DeleteObject on a still-selected
      // bitmap fails and leaks it); fail the render instead.
      DeleteObject(dib);
      DeleteDC(mem);
      return;
    }
    shadow_old_ = old;
    shadow_dc_ = mem;
    shadow_dib_ = dib;
    shadow_bits_ = bits;
    shadow_buf_w_ = sw;
    shadow_buf_h_ = sh;
  }
  const size_t npix =
      static_cast<size_t>(sw) * static_cast<size_t>(sh);
  std::memset(shadow_bits_, 0, npix * 4u);
  // Silhouette: white rounded rect at full alpha (same GDI+-onto-cleared-DIB
  // premultiplied technique as the panel chrome). The peak shadow alpha is
  // applied when the blurred alpha plane is written back below.
  static ULONG_PTR shadow_gdi_token = 0;
  if (!shadow_gdi_token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&shadow_gdi_token, &input, nullptr);
  }
  const int eff_radius_base = radius_;  // preset radius only (ApplyStyle)
  const int rad_key = (std::max)(0, S(eff_radius_base));
  {
    Gdiplus::Graphics g(shadow_dc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
    float rad = static_cast<float>(rad_key);
    rad = (std::min)(rad, (std::min)(static_cast<float>(fw),
                                     static_cast<float>(fh)) *
                              0.45f);
    const float x = static_cast<float>(pad);
    const float y = static_cast<float>(pad + drop);
    const float wf = static_cast<float>(fw);
    const float hf = static_cast<float>(fh);
    Gdiplus::GraphicsPath path;
    if (rad > 1.f) {
      const float d = rad * 2.f;
      path.AddArc(x, y, d, d, 180.f, 90.f);
      path.AddArc(x + wf - d, y, d, d, 270.f, 90.f);
      path.AddArc(x + wf - d, y + hf - d, d, d, 0.f, 90.f);
      path.AddArc(x, y + hf - d, d, d, 90.f, 90.f);
      path.CloseFigure();
    } else {
      path.AddRectangle(Gdiplus::RectF(x, y, wf, hf));
    }
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    g.FillPath(&white, &path);
  }
  // Blur the alpha plane, then write back the premultiplied shadow colour.
  auto* px = static_cast<BYTE*>(shadow_bits_);
  std::vector<BYTE> alpha(npix);
  for (size_t i = 0; i < npix; ++i) {
    alpha[i] = px[i * 4 + 3];
  }
  const int blur_r = (std::max)(2, S(shadow_blur_));
  BoxBlurAlphaPlane(&alpha, sw, sh, blur_r);
  BoxBlurAlphaPlane(&alpha, sw, sh, blur_r);
  // Shadow colour + peak alpha come from the preset (mockup2 shadow field:
  // ARGB, alpha byte = peak). Each preset casts at its own colour
  // temperature — 暮金 warm brown, 深海 deep blue, light presets ink.
  const int peak = static_cast<int>((shadow_ >> 24) & 0xFF);
  const int cr = static_cast<int>((shadow_ >> 16) & 0xFF);
  const int cg = static_cast<int>((shadow_ >> 8) & 0xFF);
  const int cb = static_cast<int>(shadow_ & 0xFF);
  for (size_t i = 0; i < npix; ++i) {
    const int a = static_cast<int>(alpha[i]) * peak / 255;
    px[i * 4 + 0] = static_cast<BYTE>(cb * a / 255);
    px[i * 4 + 1] = static_cast<BYTE>(cg * a / 255);
    px[i * 4 + 2] = static_cast<BYTE>(cr * a / 255);
    px[i * 4 + 3] = static_cast<BYTE>(a);
  }
  shadow_key_w_ = fw;
  shadow_key_h_ = fh;
  shadow_key_radius_ = rad_key;
  shadow_key_blur_ = blur_r;
  shadow_key_dy_ = drop;
  shadow_key_light_ = light_panel_;
  shadow_key_shadow_ = shadow_;
  shadow_blit_alpha_ = 0;  // force a ULW re-upload in SyncShadow
}

void FenceWindow::SyncShadow() {
  if (!hwnd_ || shadow_destroying_) {
    return;
  }
  const bool force_render = shadow_render_force_;
  shadow_render_force_ = false;
  const bool fence_visible = IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
  if (!fence_visible) {
    if (shadow_render_pending_) {
      KillTimer(hwnd_, kTimerShadowRender);
      shadow_render_pending_ = false;
    }
    if (shadow_hwnd_ && shadow_shown_) {
      ShowWindow(shadow_hwnd_, SW_HIDE);
      shadow_shown_ = false;
    }
    return;
  }
  EnsureShadowWindow();
  if (!shadow_hwnd_) {
    return;
  }
  RECT wr{};
  if (!GetWindowRect(hwnd_, &wr)) {
    return;
  }
  const int fw = static_cast<int>(wr.right - wr.left);
  const int fh = static_cast<int>(wr.bottom - wr.top);
  if (fw <= 0 || fh <= 0) {
    return;
  }
  // Seat in the desktop band under the same owner as the fence, so the
  // insert-after z-order below is judged inside one owner group.
  if (IsAttachedToDesktop(hwnd_) && !IsAttachedToDesktop(shadow_hwnd_)) {
    AttachOverlayToDesktop(shadow_hwnd_, false);
  }
  const int pad = S((std::max)(kShadowPad0, shadow_blur_ + shadow_dy_ + 8));
  const int sw = fw + pad * 2;
  const int sh = fh + pad * 2;
  const int sx = static_cast<int>(wr.left) - pad;
  const int sy = static_cast<int>(wr.top) - pad;
  // The shadow's physical geometry is confined to the work area of the
  // monitor the fence sits on (os_compatibility_rules.md: overlay
  // geometry is limited to the current monitor's WorkArea) — near a
  // screen edge the pad would otherwise spill over the taskbar. The
  // bitmap is still rendered for the full padded surface; the window
  // presents only the intersection, and the ULW source point shifts by
  // the clipped amount so the silhouette stays glued to the fence.
  const RECT work = WorkAreaForRect(wr);
  const int vx = (std::max)(sx, static_cast<int>(work.left));
  const int vy = (std::max)(sy, static_cast<int>(work.top));
  const int vw = (std::min)(sx + sw, static_cast<int>(work.right)) - vx;
  const int vh = (std::min)(sy + sh, static_cast<int>(work.bottom)) - vy;
  if (vw <= 0 || vh <= 0) {
    // Fence entirely outside the work area: nothing of the shadow may
    // be presented either.
    if (shadow_shown_) {
      ShowWindow(shadow_hwnd_, SW_HIDE);
      shadow_shown_ = false;
    }
    return;
  }
  const int eff_radius_base = radius_;  // preset radius only (ApplyStyle)
  const int rad_key = (std::max)(0, S(eff_radius_base));
  // The blur radius is part of the render key: a DPI change that leaves
  // size/radius untouched must still rebuild the bitmap at the new blur.
  const int blur_key = (std::max)(2, S(shadow_blur_));
  const bool size_changed = shadow_key_w_ != fw || shadow_key_h_ != fh ||
                            shadow_buf_w_ != sw || shadow_buf_h_ != sh;
  const bool need_render = !shadow_dc_ || size_changed ||
                           shadow_key_radius_ != rad_key ||
                           shadow_key_blur_ != blur_key ||
                           shadow_key_dy_ != S(shadow_dy_) ||
                           shadow_key_light_ != light_panel_ ||
                           shadow_key_shadow_ != shadow_;
  bool rendered = false;
  bool deferred = false;
  if (need_render) {
    if (size_changed && !force_render && shadow_dc_ && shadow_shown_) {
      // Live resize stream: rebuilding the bitmap (two box-blur passes +
      // a full ULW upload) on every intermediate size makes the drag
      // itself stutter. Follow position with the stale bitmap for now;
      // the debounce timer (or WM_EXITSIZEMOVE) renders the final size
      // once the stream settles, pixel-identical to an unthrottled run.
      deferred = true;
      shadow_render_pending_ = true;
      SetTimer(hwnd_, kTimerShadowRender, kShadowRenderDebounceMs, nullptr);
    } else {
      if (shadow_render_pending_) {
        KillTimer(hwnd_, kTimerShadowRender);
        shadow_render_pending_ = false;
      }
      RenderShadowBitmap(fw, fh);
      rendered = true;
    }
  } else if (shadow_render_pending_) {
    // The size settled back onto the already-rendered key: the armed
    // deferred render has nothing left to do.
    KillTimer(hwnd_, kTimerShadowRender);
    shadow_render_pending_ = false;
  }
  // Move + z-order in one call: the shadow sits directly below its fence.
  // A position-only change needs no ULW re-upload — the presented layered
  // surface travels with the window. While a re-render is deferred the
  // window keeps its old size as well (SWP_NOSIZE), so the stale bitmap
  // stays presented undistorted until the final render lands.
  //
  // The first show is folded into this same call, BEFORE the ULW upload
  // below: os_compatibility_rules.md forbids UpdateLayeredWindow on a
  // hidden window on Win11 (the surface presents blank once shown). A
  // layered window that has never been uploaded to presents nothing, so
  // showing first does not flash an empty frame either.
  const bool first_show = !shadow_shown_;
  SetWindowPos(shadow_hwnd_, hwnd_, vx, vy, vw, vh,
               SWP_NOACTIVATE | (deferred ? SWP_NOSIZE : 0) |
                   (first_show ? SWP_SHOWWINDOW : 0));
  if (first_show) {
    shadow_shown_ = true;
  }
  // Re-upload when the bitmap changed, the fade alpha changed, or the
  // work-area clamp changed which sub-rectangle of the bitmap is
  // presented (window size / source point) even though the bitmap
  // itself is unchanged.
  const POINT want_src{vx - sx, vy - sy};
  const bool present_changed =
      !shadow_ulw_valid_ ||
      (shadow_ulw_rect_.right - shadow_ulw_rect_.left) != vw ||
      (shadow_ulw_rect_.bottom - shadow_ulw_rect_.top) != vh ||
      shadow_ulw_src_.x != want_src.x || shadow_ulw_src_.y != want_src.y;
  if (!deferred && shadow_dc_ &&
      (rendered || first_show || present_changed ||
       shadow_blit_alpha_ != fade_alpha_)) {
    HDC screen = GetDC(nullptr);
    if (screen) {
      POINT origin{vx, vy};
      SIZE size{vw, vh};
      BLENDFUNCTION blend{};
      blend.BlendOp = AC_SRC_OVER;
      blend.SourceConstantAlpha = fade_alpha_;
      blend.AlphaFormat = AC_SRC_ALPHA;
      if (UpdateOverlayLayered(shadow_hwnd_, screen, &origin, &size,
                               shadow_dc_, &want_src, 0, &blend, ULW_ALPHA)) {
        shadow_blit_alpha_ = fade_alpha_;
        shadow_ulw_rect_ = RECT{vx, vy, vx + vw, vy + vh};
        shadow_ulw_src_ = want_src;
        shadow_ulw_valid_ = true;
      }
      ReleaseDC(nullptr, screen);
    }
  }
}

void FenceWindow::ReleaseCaptureSelf() {
  // ReleaseCapture sends WM_CAPTURECHANGED synchronously. Flag it so the
  // handler knows this was our own gesture teardown and must not wipe the
  // state the caller is still using.
  if (GetCapture() != hwnd_) {
    return;
  }
  self_releasing_capture_ = true;
  ReleaseCapture();
  self_releasing_capture_ = false;
}

void FenceWindow::RefreshLayer() {
  // Re-upload visible fence pixels. Fixes hybrid-GPU (Optimus) machines where
  // the initial UpdateLayeredWindow blit is lost after the driver/DWM swaps
  // adapters — the fence window reports visible but renders blank until some
  // other message triggers a re-Present.
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  }
}

void FenceWindow::SetStyleId(const std::string& style_id) {
  style_id_ = NormalizeFenceStyleId(style_id);
  has_custom_colors_ = false;
  opacity_override_ = -1;
  radius_override_ = -1;
  ApplyStyle();
}

void FenceWindow::RefreshStyleFromPreset() {
  ApplyStyle();
}

void FenceWindow::SetOpacity(int opacity) {
  if (opacity < 0) {
    opacity_override_ = -1;
  } else {
    opacity_override_ = (std::min)(255, (std::max)(40, opacity));
  }
  ApplyStyle();
}

void FenceWindow::SetRadius(int radius) {
  // -1 = follow the style preset. 0 = square, capped at 40px so a small fence
  // cannot be rounded into a circle.
  radius_override_ = radius < 0 ? -1 : (std::min)(40, radius);
  ApplyStyle();
}

void FenceWindow::SetCustomColors(bool enabled, COLORREF bg, COLORREF accent) {
  // Explicit custom colours override the preset's bg/accent but keep the
  // preset's title colour, alpha and light/dark flag (ApplyStyle handles that).
  has_custom_colors_ = enabled;
  if (enabled) {
    bg_ = bg;
    accent_ = accent;
  }
  ApplyStyle();
}

IconGridMetrics FenceWindow::EffectiveGridMetrics() const {
  // S(96) is this fence's monitor DPI (cached; system DPI before the
  // window exists). Metrics measured at the primary DPI rescale to it.
  return ScaleIconGridMetricsForDpi(grid_metrics_, S(96));
}

int FenceWindow::IconSizePx() const {
  if (view_mode_ == "list") {
    return S(kListIcon0);  // kListIcon0 is a 96-dpi design value.
  }
  // A2: grid_metrics_ is physical px at its source (primary) DPI. On the
  // primary that is already right — re-scaling by DPI/96 double-counted
  // and inflated icons on scaled displays — but on a different-DPI
  // secondary the cell/icon must follow this fence's DPI like the caption
  // font does, or labels truncate (200% secondary, 100% primary).
  const int base =
      MulDiv(EffectiveGridMetrics().icon_size, icon_zoom_percent_, 100);
  // The desktop icon size alone left glyphs small inside the wide comfort
  // cell (icon ≈40% of cell width, plate mostly empty). Size the glyph to
  // the cell instead: ~46% of cell width. Row height is derived from this
  // size (GridRowHeightPx), not the other way round, so there is no cap
  // against the old inflated Explorer pitch; a soft 64px@96dpi ceiling
  // (never below the desktop size itself) keeps very wide cells sane.
  const int desired = MulDiv(CellWidthPx(), 46, 100);
  const int target = (std::max)(base, desired);
  const int cap = (std::max)(base, MulDiv(S(64), icon_zoom_percent_, 100));
  return (std::max)(16, (std::min)(target, cap));
}

int FenceWindow::GridLabelLinePx() const {
  return S(12) + S(5);
}

int FenceWindow::GridRowHeightPx(int label_lines) const {
  const int lines = show_labels_ ? (std::max)(0, label_lines) : 0;
  const int caption =
      lines > 0 ? S(kGridLabelGap0) + lines * GridLabelLinePx() : 0;
  return IconSizePx() + caption + S(kGridPlatePadY0) * 2 + S(kGridRowGap0);
}

int FenceWindow::GridLabelLines(Cell& cell, int label_width) {
  if (!show_labels_) {
    return 0;
  }
  if (label_lines_ <= 1 || cell.item.path.empty() || cell.item.name.empty()) {
    return 1;
  }
  const int font_px = S(12);
  if (cell.label_lines_cached > 0 &&
      cell.label_lines_name == cell.item.name &&
      cell.label_lines_width == label_width &&
      cell.label_lines_font_px == font_px) {
    return cell.label_lines_cached;
  }
  EnsureGdiplusStarted();
  EnsureFonts(S(14), font_px, S(11));
  Gdiplus::Graphics graphics(hwnd_);
  Gdiplus::StringFormat fmt;
  fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
  fmt.SetLineAlignment(Gdiplus::StringAlignmentNear);
  fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  fmt.SetFormatFlags(Gdiplus::StringFormatFlagsLineLimit);
  const int line_h = GridLabelLinePx();
  Gdiplus::RectF measure(
      0.f, 0.f, static_cast<Gdiplus::REAL>((std::max)(1, label_width)),
      static_cast<Gdiplus::REAL>(line_h * label_lines_ + S(2)));
  Gdiplus::RectF bound;
  graphics.MeasureString(cell.item.name.c_str(), -1, caption_font_, measure,
                         &fmt, &bound);
  int lines = static_cast<int>(bound.Height / line_h + 0.5f);
  lines = (std::max)(1, (std::min)(label_lines_, lines));
  cell.label_lines_name = cell.item.name;
  cell.label_lines_width = label_width;
  cell.label_lines_font_px = font_px;
  cell.label_lines_cached = lines;
  return lines;
}

FenceWindow::GridCellGeom FenceWindow::GridGeom(const RECT& b) const {
  GridCellGeom g;
  const int cell_w = static_cast<int>(b.right - b.left);
  const int cell_h = static_cast<int>(b.bottom - b.top);
  const int line_h = GridLabelLinePx();
  g.icon_sz = IconSizePx();
  const int gap = show_labels_ ? S(kGridLabelGap0) : 0;
  // The row height encodes how many caption lines this row reserved
  // (LayoutCellsTo sizes each row to its tallest caption), so recover the
  // shelf from the cell instead of always reserving the preset 2 lines.
  int lines = 0;
  if (show_labels_) {
    const int shelf_cap = cell_h - g.icon_sz - gap -
                          S(kGridPlatePadY0) * 2 - S(kGridRowGap0);
    lines = (std::max)(1, (std::min)(label_lines_, shelf_cap / line_h));
  }
  g.label_h = lines * line_h;
  const int content_h = g.icon_sz + gap + g.label_h;
  // Plate hugs the content with even padding and is centred in the cell.
  const int plate_h = (std::min)(content_h + S(kGridPlatePadY0) * 2,
                                 (std::max)(1, cell_h - S(kGridRowGap0)));
  const int plate_top = b.top + (std::max)(0, (cell_h - plate_h) / 2);
  const int inset_x = (std::min)(S(5), (std::max)(0, cell_w / 4));
  g.plate = RECT{b.left + inset_x, plate_top, b.right - inset_x,
                 plate_top + plate_h};
  g.icon_x = b.left + (cell_w - g.icon_sz) / 2;
  g.icon_y = plate_top + (std::max)(0, (plate_h - content_h) / 2);
  g.label_top = g.icon_y + g.icon_sz + gap;
  return g;
}

int FenceWindow::CellWidthPx() const {
  // A2: per-fence DPI cell width. LayoutCells, label width and hit-testing
  // all derive from this one value, so geometry stays in sync.
  return MulDiv(MulDiv(EffectiveGridMetrics().cell_w, cell_scale_, 100),
                icon_zoom_percent_, 100);
}

int FenceWindow::CellHeightPx() const {
  // Maximum (preset-line) grid row height. Individual rows may be shorter
  // when every caption in the row fits on one line; the old Explorer pitch
  // (grid_metrics_.cell_h) is no longer the row height.
  return GridRowHeightPx(label_lines_);
}

void FenceWindow::SetCellScale(int percent) {
  // 【预设化】间距固定标准 100%，入参忽略（桥接/旧调用安全落空）。
  (void)percent;
  const int clamped = 100;
  if (clamped == cell_scale_) {
    return;
  }
  cell_scale_ = clamped;
  LayoutCells();
  PresentLayered();
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::SetFadeOnIdle(bool on) {
  if (on == fade_on_idle_) {
    return;
  }
  fade_on_idle_ = on;
  if (hwnd_ && !on) {
    KillTimer(hwnd_, kTimerIdleFade);
    if (fade_alpha_ != 255) {
      fade_alpha_ = 255;
      BlitLayerAtAlpha(fade_alpha_);
    }
  }
  // Persist here rather than in the caller: every other per-fence setter owns
  // its own persistence, and a caller that forgets loses the toggle on restart.
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::TickIdleFade() {
  // Target: dimmed while the pointer is outside, full while inside.
  POINT pt{};
  GetCursorPos(&pt);
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const BYTE target = PtInRect(&rc, pt) ? 255 : kIdleFadeAlpha;
  if (fade_alpha_ == target) {
    KillTimer(hwnd_, kTimerIdleFade);
    return;
  }
  if (SystemReducedMotion()) {
    // Snap to the idle alpha instead of stepping (island/dock口径);
    // the dimmed state itself is a user setting, only the tween goes.
    fade_alpha_ = target;
    BlitLayerAtAlpha(fade_alpha_);
    KillTimer(hwnd_, kTimerIdleFade);
    return;
  }
  const int step = (target > fade_alpha_) ? kIdleFadeStep : -kIdleFadeStep;
  int next = static_cast<int>(fade_alpha_) + step;
  next = (std::min)(255, (std::max)(static_cast<int>(kIdleFadeAlpha), next));
  if ((step > 0 && next > target) || (step < 0 && next < target)) {
    next = target;
  }
  fade_alpha_ = static_cast<BYTE>(next);
  BlitLayerAtAlpha(fade_alpha_);
  if (fade_alpha_ == target) {
    KillTimer(hwnd_, kTimerIdleFade);
  }
}

void FenceWindow::SetShowTitle(bool show) {
  if (show == show_title_) {
    return;
  }
  show_title_ = show;
  // The header strip is part of the cell layout origin, so a title toggle has
  // to re-lay out, not just repaint.
  LayoutCells();
  PresentLayered();
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::SetIconZoom(int percent) {
  // Match Python _icon_zoom_bounds(): 0.7 .. 1.6.
  const int clamped = (std::min)(160, (std::max)(70, percent));
  if (clamped == icon_zoom_percent_) {
    return;
  }
  icon_zoom_percent_ = clamped;
  footer_zoom_hint_until_ = GetTickCount() + 900;
  RebuildIconsForZoom();
  if (on_zoom_changed_) {
    on_zoom_changed_(this, icon_zoom_percent_);
  }
}

void FenceWindow::SetLabelStyle(int lines, bool show) {
  // 【预设化】标签固定 2 行，lines 入参忽略；show 仍可切换。
  (void)lines;
  const int clamped = 2;
  if (clamped == label_lines_ && show == show_labels_) {
    return;
  }
  label_lines_ = clamped;
  show_labels_ = show;
  LayoutCells();
  PresentLayered();
  if (on_moved_) {
    on_moved_(this);
  }
}

bool FenceWindow::NameMatchesFilter(const std::wstring& name) const {
  if (filter_text_.empty()) {
    return true;
  }
  // Case-insensitive substring, same feel as Explorer's type-to-find.
  const auto it = std::search(
      name.begin(), name.end(), filter_text_.begin(), filter_text_.end(),
      [](wchar_t a, wchar_t b) { return towlower(a) == towlower(b); });
  return it != name.end();
}

void FenceWindow::BeginFilter() {
  if (!hwnd_ || collapsed_) {
    return;
  }
  if (filter_edit_) {
    SetFocus(filter_edit_);
    SendMessageW(filter_edit_, EM_SETSEL, 0, -1);
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int edit_h = S(24);
  // Pin the box to the fence's top strip so the filtered grid below it stays
  // readable; popup (not WS_CHILD) because ULW hosts hide child EDITs.
  POINT origin{S(6), S(4)};
  ClientToScreen(hwnd_, &origin);
  const int edit_w =
      (std::max)(S(120), static_cast<int>(rc.right - S(12)));
  const RECT work = WorkAreaAtPoint(origin);
  int fx = (std::max)(static_cast<int>(work.left),
                      (std::min)(static_cast<int>(origin.x),
                                 static_cast<int>(work.right) - edit_w));
  int fy = (std::max)(static_cast<int>(work.top),
                      (std::min)(static_cast<int>(origin.y),
                                 static_cast<int>(work.bottom) - edit_h));
  filter_edit_ = CreateWindowExW(
      WS_EX_TOOLWINDOW, L"EDIT", filter_text_.c_str(),
      WS_POPUP | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, fx, fy,
      edit_w, edit_h, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!filter_edit_) {
    return;
  }
  filter_proc_ = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(filter_edit_, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(FilterEditProc)));
  SetPropW(filter_edit_, L"oldproc",
           reinterpret_cast<HANDLE>(filter_proc_));
  // Marks this EDIT for the key hook: it has no input queue of its own, so
  // typed characters keep arriving through the hook instead of the control.
  SetPropW(filter_edit_, L"desktidy_fence_filter",
           reinterpret_cast<HANDLE>(1));
  SetWindowLongPtrW(filter_edit_, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(this));
  SetFocus(filter_edit_);
}

void FenceWindow::ApplyFilter(const std::wstring& text) {
  if (text == filter_text_) {
    return;
  }
  filter_text_ = text;
  std::vector<DesktopItem> narrowed;
  narrowed.reserve(all_items_.size());
  for (const auto& it : all_items_) {
    if (NameMatchesFilter(it.name)) {
      narrowed.push_back(it);
    }
  }
  ApplyVisibleItems(std::move(narrowed));
}

void FenceWindow::CloseFilterEdit() {
  if (!filter_edit_) {
    return;
  }
  HWND edit = filter_edit_;
  WNDPROC old_proc = filter_proc_;
  filter_edit_ = nullptr;
  filter_proc_ = nullptr;
  if (old_proc) {
    SetWindowLongPtrW(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old_proc));
  }
  RemovePropW(edit, L"desktidy_fence_filter");
  DestroyWindow(edit);
}

void FenceWindow::EndFilter() {
  CloseFilterEdit();
  if (!filter_text_.empty()) {
    filter_text_.clear();
    ApplyVisibleItems(all_items_);
  }
}

void FenceWindow::RebuildIconsForZoom() {
  ClearIconCache();
  const int icon_sz = IconSizePx();
  std::vector<std::pair<std::wstring, int>> cold;
  for (auto& cell : cells_) {
    if (cell.icon) {
      DestroyIcon(cell.icon);
      cell.icon = nullptr;
    }
    if (ItemIconCached(cell.item.path, icon_sz)) {
      cell.icon = LoadItemIcon(cell.item.path, icon_sz);
    } else if (!cell.item.path.empty()) {
      cold.emplace_back(cell.item.path, icon_sz);
    }
  }
  LayoutCells();
  if (!cold.empty()) {
    PreloadIconsNotifyApp(cold);
  }
  if (!hwnd_) {
    return;
  }
  if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  } else {
    layer_dirty_ = true;
  }
}

void FenceWindow::ApplyZoomWheel(int delta) {
  if (view_mode_ == "list" || delta == 0) {
    return;
  }
  // Python: 0.15 step per notch → 15 percentage points. Accumulate
  // sub-notch deltas from high-precision wheels instead of dropping them.
  const int total = wheel_zoom_rem_ + delta;
  const int notches = total / WHEEL_DELTA;
  wheel_zoom_rem_ = total - notches * WHEEL_DELTA;
  if (notches == 0) {
    return;
  }
  SetIconZoom(icon_zoom_percent_ + 15 * notches);
}

void FenceWindow::SetPinOrder(std::vector<std::wstring> order) {
  pin_order_ = std::move(order);
}

void FenceWindow::InsertPinOrder(const std::vector<std::wstring>& paths,
                                 int at) {
  // Drop index is relative to the current visual cells_ (Fences-class). Splice
  // against that order — an empty/stale pin_order_ made `at` clamp to 0 and the
  // icon jump to the front / name-sort tail instead of the drop slot.
  std::vector<std::wstring> base;
  if (!FilterActive() && !cells_.empty()) {
    base.reserve(cells_.size());
    for (const auto& c : cells_) {
      if (!c.item.path.empty()) {
        base.push_back(c.item.path);
      }
    }
  } else {
    for (const auto& p : pin_order_) {
      if (!p.empty()) {
        base.push_back(p);
      }
    }
  }
  auto is_dropped = [&](const std::wstring& p) {
    if (p.empty()) {
      return false;
    }
    const std::wstring key = NormalizePinKey(p);
    for (const auto& d : paths) {
      if (!d.empty() && NormalizePinKey(d) == key) {
        return true;
      }
    }
    return false;
  };
  std::vector<std::wstring> filtered;
  filtered.reserve(base.size() + paths.size());
  for (const auto& p : base) {
    if (!is_dropped(p)) {
      filtered.push_back(p);
    }
  }
  const size_t n = filtered.size();
  size_t idx = at < 0 ? n : static_cast<size_t>(at);
  if (idx > n) {
    idx = n;
  }
  filtered.insert(filtered.begin() + static_cast<ptrdiff_t>(idx), paths.begin(),
                  paths.end());
  pin_order_ = std::move(filtered);
}

void FenceWindow::RemovePinOrder(const std::vector<std::wstring>& paths) {
  // Fences packs to top-left: mid-remove collapses the seat (no empty holes).
  auto is_dropped = [&](const std::wstring& p) {
    if (p.empty()) {
      return true;  // also strip any legacy "" sentinels
    }
    const std::wstring key = NormalizePinKey(p);
    for (const auto& d : paths) {
      if (!d.empty() && NormalizePinKey(d) == key) {
        return true;
      }
    }
    return false;
  };
  std::vector<std::wstring> filtered;
  filtered.reserve(pin_order_.size());
  for (const auto& p : pin_order_) {
    if (!is_dropped(p)) {
      filtered.push_back(p);
    }
  }
  pin_order_ = std::move(filtered);
}

void FenceWindow::RetargetPinOrder(const std::wstring& from,
                                   const std::wstring& to) {
  if (from.empty() || to.empty()) {
    return;
  }
  const std::wstring from_key = NormalizePinKey(from);
  const std::wstring to_key = NormalizePinKey(to);
  if (from_key == to_key) {
    return;
  }
  // Drop any pre-existing `to` seat so the renamed path keeps a single slot.
  // Leave "" holes untouched.
  for (auto it = pin_order_.begin(); it != pin_order_.end();) {
    if (it->empty()) {
      ++it;
      continue;
    }
    if (NormalizePinKey(*it) == to_key) {
      it = pin_order_.erase(it);
    } else {
      ++it;
    }
  }
  bool hit = false;
  for (auto& p : pin_order_) {
    if (p.empty()) {
      continue;
    }
    if (NormalizePinKey(p) == from_key) {
      p = to;
      hit = true;
    }
  }
  if (!hit) {
    return;
  }
  // Keep cells_ in sync until the next SetItems (avoids a one-frame jump).
  for (auto& c : cells_) {
    if (NormalizePinKey(c.item.path) == from_key) {
      c.item.path = to;
      const size_t slash = to.find_last_of(L"\\/");
      c.item.name = slash == std::wstring::npos ? to : to.substr(slash + 1);
    }
  }
}

void FenceWindow::UpdateOleDropPreview(int x, int y) {
  // The recycle/folder probes are real shell work (CoCreate ShellLink +
  // IPersistFile::Load for the bin, GetFileAttributes for folders) and DragOver
  // fires on every mouse move — gate them to ~30 Hz so an OLE drag over a fence
  // does not spin the UI thread in COM. InsertIndexAt is pure geometry and stays
  // on every event so the seat cursor tracks exactly.
  const DWORD now = GetTickCount();
  bool recycle = false;
  std::wstring folder;
  if (last_ole_preview_probe_ms_ == 0 ||
      now - last_ole_preview_probe_ms_ >= 33u) {
    last_ole_preview_probe_ms_ = now;
    recycle = IsRecycleBinIconAt(x, y);
    folder = recycle ? std::wstring() : DirectoryIconAt(x, y);
    ole_probe_recycle_ = recycle;
    ole_probe_folder_ = folder;
  } else {
    recycle = ole_probe_recycle_;
    folder = ole_probe_folder_;
  }
  const bool is_folder = !folder.empty();
  const int insert = (recycle || is_folder) ? -1 : InsertIndexAt(x, y);
  if (drop_preview_ && drop_over_recycle_ == recycle &&
      drop_over_folder_ == is_folder && drop_insert_ == insert &&
      drop_pt_.x == x && drop_pt_.y == y) {
    return;
  }
  const bool structural =
      !drop_preview_ || drop_over_recycle_ != recycle ||
      drop_over_folder_ != is_folder || drop_insert_ != insert;
  drop_preview_ = true;
  drop_over_recycle_ = recycle;
  drop_over_folder_ = is_folder;
  drop_insert_ = insert;
  drop_pt_ = {x, y};
  drop_highlight_ = false;
  if (!hwnd_) {
    return;
  }
  // Insert/recycle/folder changes: immediate. Ghost cursor only: ~30fps.
  if (structural || last_ole_preview_present_ms_ == 0 ||
      now - last_ole_preview_present_ms_ >= 33u) {
    PresentLayered();
    last_ole_preview_present_ms_ = now;
  }
}

void FenceWindow::ClearOleDropPreview() {
  if (!drop_preview_ && !drop_highlight_ && !drop_over_recycle_ &&
      !drop_over_folder_ && drop_insert_ < 0) {
    return;
  }
  drop_preview_ = false;
  drop_over_recycle_ = false;
  drop_over_folder_ = false;
  drop_insert_ = -1;
  drop_pt_ = {};
  drop_highlight_ = false;
  last_ole_preview_present_ms_ = 0;
  last_ole_preview_probe_ms_ = 0;
  ole_probe_recycle_ = false;
  ole_probe_folder_.clear();
  if (hwnd_) {
    PresentLayered();
  }
}

void FenceWindow::SetPageGeometry(int page, const FencePageGeometry& geo) {
  page_geometries_[page] = geo;
}

FencePageGeometry FenceWindow::GeometryForPage(int page) const {
  return FenceGeometryForPage(CurrentLayout(), page);
}

void FenceWindow::ApplyPageGeometry(const FencePageGeometry& geo,
                                    bool present) {
  const int raw_w = (std::max)(geo.w, 120);
  const int raw_h = (std::max)(geo.h, 80);
  // A1: page geometry is absolute pixels with no fingerprint key. If its
  // monitor was unplugged (or shrank) since it was stored, rescue-clamp
  // the *window* into an existing work area so the fence is visible and
  // clickable after a page switch. page_geometries_ is deliberately NOT
  // updated with the clamped rect, and SyncPageGeometryFromTopLevel
  // refuses to overwrite a rescue-needing stored seat, so the original
  // position returns when the monitor does.
  const RECT seat = ClampRectToExistingWorkAreas(
      RECT{geo.x, geo.y, geo.x + raw_w, geo.y + raw_h});
  const int w = (std::max)(120, static_cast<int>(seat.right - seat.left));
  const int h = (std::max)(80, static_cast<int>(seat.bottom - seat.top));
  collapsed_ = geo.collapsed;
  expanded_h_ = (std::max)(h, kFenceExpandedFloor);
  if (hwnd_) {
    const int win_h = collapsed_ ? S(kCollapsedH0) : expanded_h_;
    SetOverlayScreenPos(hwnd_, seat.left, seat.top, w, win_h,
                        SWP_NOZORDER | SWP_NOREDRAW);
    // The seat may be on a different-DPI monitor than the previous page's;
    // drop the cached DPI so LayoutCells (cell width, fonts) re-queries at
    // the new seat instead of waiting for WM_DPICHANGED (A2).
    dpi_ = 0;
    LayoutCells();
    // Skip expensive layered present for fences that are (or will stay) hidden
    // on this page — page switches used to redraw every fence twice.
    if (present && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
      PresentLayered();
    }
  }
}

bool FenceWindow::VisibleOnPage(int page) const {
  if (!OnPage(page)) {
    return false;
  }
  const auto it = page_geometries_.find(page);
  return it != page_geometries_.end() ? it->second.visible : visible_;
}

void FenceWindow::SetOrganizeKinds(std::vector<std::string> kinds) {
  organize_kinds_ = std::move(kinds);
}

void FenceWindow::SetIconGrid(const IconGridMetrics& m) {
  // RefreshIconGrids fires every ~600ms and re-queries Explorer's grid metrics.
  // In the common case nothing changed; rebuilding every cell's HICON,
  // re-laying out and doing a full layered blit that often (per fence) burned
  // CPU and made drags feel stuck. Skip the no-op case.
  if (grid_metrics_.cell_w == m.cell_w && grid_metrics_.cell_h == m.cell_h &&
      grid_metrics_.icon_size == m.icon_size &&
      grid_metrics_.caption_lines == m.caption_lines &&
      grid_metrics_.source_dpi == m.source_dpi) {
    return;
  }
  grid_metrics_ = m;
  RebuildIconsForZoom();
}

bool FenceWindow::Create(HINSTANCE instance, const FenceLayout& layout) {
  id_ = layout.id;
  title_ = layout.title;
  page_ = layout.page;
  if (!layout.pages.empty()) {
    SetPages(layout.pages);
  } else {
    pages_ = {layout.page};
  }
  style_id_ = NormalizeFenceStyleId(layout.style_id);
  portal_path_ = layout.portal_path;
  collapsed_ = layout.collapsed;
  auto_hide_ = layout.auto_hide;
  position_locked_ = layout.position_locked;
  content_locked_ = layout.content_locked;
  // 【预设化】标签 2 行 / 间距标准 / 排序手动，存量值一律归一。
  label_lines_ = 2;
  cell_scale_ = 100;
  fade_on_idle_ = layout.fade_on_idle;
  show_labels_ = layout.show_labels;
  sort_by_ = "manual";
  sort_desc_ = false;
  tab_group_ = layout.tab_group;
  tab_title_ = layout.tab_title;
  tab_active_ = layout.tab_active;
  view_mode_ = (layout.view_mode == "list") ? "list" : "grid";
  show_title_ = layout.show_title;
  collapsible_ = layout.collapsible;
  radius_override_ = layout.radius;
  has_custom_colors_ = layout.has_custom_colors;
  if (has_custom_colors_) {
    bg_ = layout.custom_bg;
    accent_ = layout.custom_accent;
  }
  opacity_override_ =
      (layout.opacity >= 0 && layout.opacity <= 255) ? layout.opacity : -1;
  visible_ = layout.visible;
  organize_kinds_ = layout.organize_kinds;
  page_geometries_ = layout.page_geometries;
  pin_order_ = layout.pin_order;
  icon_zoom_percent_ = (std::min)(160, (std::max)(70, layout.icon_zoom));
  grid_metrics_ = QueryIconGridMetrics();
  expanded_h_ = (std::max)(layout.h, kFenceExpandedFloor);
  const int win_h = collapsed_ ? kCollapsedH0 : layout.h;

  if (!g_class_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    // CS_DBLCLKS required for WM_LBUTTONDBLCLK (open on double-click).
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = FenceWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    wc.hbrBackground = nullptr;
    if (!RegisterClassExW(&wc)) {
      if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
      }
    }
    g_class_registered = true;
  }

  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_ACCEPTFILES,
      kClassName, title_.c_str(), WS_POPUP, layout.x, layout.y, layout.w,
      win_h, nullptr, nullptr, instance, this);

  if (!hwnd_) {
    return false;
  }

  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  ApplyStyle();
  EnsureDropTarget();
  // First paint happens on Show / WarmLayerOffscreen / SetItems while mapped.
  layer_dirty_ = true;
  return true;
}

void FenceWindow::SetCollapsed(bool collapsed, bool persist) {
  if (position_locked_ && collapsed != collapsed_) {
    return;
  }
  if (!hwnd_) {
    collapsed_ = collapsed;
    return;
  }
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const int w = rc.right - rc.left;
  const int cur_h = rc.bottom - rc.top;
  if (collapsed) {
    if (!collapsed_) {
      expanded_h_ = (std::max)(cur_h, kFenceExpandedFloor);
    }
    collapsed_ = true;
    EndFilter();
    SetOverlayScreenPos(hwnd_, rc.left, rc.top, w, S(kCollapsedH0),
                        SWP_NOZORDER);
  } else {
    collapsed_ = false;
    const int h = (std::max)(expanded_h_, kFenceExpandedFloor);
    RECT next{rc.left, rc.top, rc.left + w, rc.top + h};
    SnapRectToWorkArea(&next, 0);
    SetOverlayScreenPos(hwnd_, next.left, next.top, next.right - next.left,
                        next.bottom - next.top, SWP_NOZORDER);
  }
  LayoutCells();
  PresentLayered();
  // Auto-hide hover expand/collapse must not rewrite layout.json every move.
  if (persist) {
    // 同步更新已存在的分页几何中的 collapsed 状态，避免切页后被旧状态覆盖。
    for (auto& kv : page_geometries_) {
      kv.second.collapsed = collapsed_;
    }
    if (on_moved_) {
      on_moved_(this);
    }
  }
}

void FenceWindow::ToggleCollapsed() {
  // Fences Lock freezes rollup too (position + size + collapse).
  if (!collapsible_ || position_locked_) {
    return;
  }
  SetCollapsed(!collapsed_, /*persist=*/true);
}

void FenceWindow::SetAutoHide(bool on) {
  if (auto_hide_ == on) {
    return;
  }
  auto_hide_ = on;
  if (hwnd_) {
    KillTimer(hwnd_, kTimerAutoHide);
  }
  // Fences: enabling Auto-hide rests in the collapsed title strip.
  if (auto_hide_ && collapsible_ && !collapsed_ && !position_locked_) {
    SetCollapsed(true, /*persist=*/false);
  }
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::SetPositionLocked(bool locked) {
  if (position_locked_ == locked) {
    return;
  }
  position_locked_ = locked;
  if (hwnd_) {
    PresentLayered();
  }
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::SetContentLocked(bool locked) {
  if (content_locked_ == locked) {
    return;
  }
  content_locked_ = locked;
  if (hwnd_) {
    PresentLayered();
  }
  // Persist through the same layout path position lock uses.
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::EnsureDropTarget() {
  if (!hwnd_ || drop_target_) {
    return;
  }
  drop_target_ =
      new PathDropTarget(
          [this](const std::vector<std::wstring>& paths,
                 DWORD proposed) -> DWORD {
            // Content lock freezes membership: refuse inbound drops so the
            // source keeps its files (DROPEFFECT_NONE, never a fake MOVE).
            if (content_locked_) {
              return DROPEFFECT_NONE;
            }
            // Fences/Explorer: drop on Recycle Bin icon deletes, never pins
            // into the fence that hosts the bin (desktop batch-drag bug).
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd_, &pt);
            if (IsRecycleBinIconAt(pt.x, pt.y)) {
              return RecycleDroppedPaths(
                         std::vector<std::wstring>(paths))
                         ? DROPEFFECT_MOVE
                         : DROPEFFECT_NONE;
            }
            // Explorer: drop onto a folder icon → import into that folder.
            const std::wstring folder = DirectoryIconAt(pt.x, pt.y);
            if (!folder.empty()) {
              return ImportPathsIntoDirectory(paths, folder, proposed);
            }
            if (on_paths_dropped_at_) {
              // F1: derive insertion index from the drop point (cursor is still
              // at the drop location when PathDropTarget::Drop fires).
              const int at = InsertIndexAt(pt.x, pt.y);
              return on_paths_dropped_at_(this, paths, at, proposed);
            }
            if (on_paths_dropped_) {
              return on_paths_dropped_(this, paths, proposed);
            }
            return proposed;
          },
          [this](const std::wstring& src, const std::vector<std::wstring>& paths,
                 bool commit) -> DWORD {
            if (content_locked_) {
              return DROPEFFECT_NONE;
            }
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd_, &pt);
            if (IsRecycleBinIconAt(pt.x, pt.y)) {
              if (!commit) {
                return DROPEFFECT_MOVE;
              }
              return RecycleDroppedPaths(
                         std::vector<std::wstring>(paths))
                         ? DROPEFFECT_MOVE
                         : DROPEFFECT_NONE;
            }
            const std::wstring folder = DirectoryIconAt(pt.x, pt.y);
            if (!folder.empty()) {
              // Explorer: Ctrl=copy, Shift=move, Alt/Ctrl+Shift=.lnk.
              DWORD effect = DROPEFFECT_MOVE;
              if (WantDropLinkEffect()) {
                effect = DROPEFFECT_LINK;
              } else if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
                         (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
                effect = DROPEFFECT_COPY;
              }
              if (!commit) {
                return effect;
              }
              return ImportPathsIntoDirectory(paths, folder, effect);
            }
            if (on_pin_drop_) {
              // Fences: drop seat decides pin_order insert (not always append).
              const int at = InsertIndexAt(pt.x, pt.y);
              return on_pin_drop_(this, src, paths, commit, at);
            }
            return DROPEFFECT_NONE;
          });
  drop_target_->SetHighlightFn([this](bool on) {
    if (!on) {
      ClearOleDropPreview();
      if (auto_hide_ && !position_locked_ && !collapsed_ && collapsible_ &&
          !dragging_ && !resizing_ && !icon_dragging_ && !rubber_ &&
          !rename_edit_) {
        SetTimer(hwnd_, kTimerAutoHide, 350, nullptr);
      }
      return;
    }
    if (auto_hide_ && !position_locked_) {
      KillTimer(hwnd_, kTimerAutoHide);
      if (collapsed_ && collapsible_) {
        SetCollapsed(false, /*persist=*/false);
      }
    }
  });
  drop_target_->SetDragOverFn([this](POINTL spt, bool active) {
    if (!active) {
      ClearOleDropPreview();
      // Fences Auto-hide: OLE leave → same delayed collapse as WM_MOUSELEAVE.
      if (auto_hide_ && !position_locked_ && !collapsed_ && collapsible_ &&
          !dragging_ && !resizing_ && !icon_dragging_ && !rubber_ &&
          !rename_edit_) {
        SetTimer(hwnd_, kTimerAutoHide, 350, nullptr);
      }
      return;
    }
    // Fences Auto-hide: expand on drag-over so insert seats are visible.
    if (auto_hide_ && !position_locked_) {
      KillTimer(hwnd_, kTimerAutoHide);
      if (collapsed_ && collapsible_ && !dragging_ && !resizing_ &&
          !icon_dragging_ && !rubber_ && !rename_edit_) {
        SetCollapsed(false, /*persist=*/false);
      }
    }
    POINT pt{spt.x, spt.y};
    ScreenToClient(hwnd_, &pt);
    UpdateOleDropPreview(pt.x, pt.y);
  });
  // AIGC START
  // Plain fence = virtual pin (COPY so Explorer keeps the source). Portal =
  // physical import with Explorer volume/modifier rules. Hovering the hosted
  // Recycle Bin advertises MOVE (delete) like Explorer.
  drop_target_->SetFileDropSemanticsProvider([this]() {
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(hwnd_, &pt);
    const DWORD now = GetTickCount();
    const bool use_cache =
        last_ole_preview_probe_ms_ != 0 &&
        (now - last_ole_preview_probe_ms_ < 33u) &&
        std::abs(pt.x - drop_pt_.x) <= 2 && std::abs(pt.y - drop_pt_.y) <= 2;
    const bool is_recycle =
        use_cache ? ole_probe_recycle_ : IsRecycleBinIconAt(pt.x, pt.y);
    if (is_recycle) {
      return FileDropSemantics::PreferMove;
    }
    const std::wstring folder =
        use_cache ? ole_probe_folder_ : DirectoryIconAt(pt.x, pt.y);
    if (!folder.empty()) {
      return FileDropSemantics::Physical;
    }
    return portal_path_.empty() ? FileDropSemantics::VirtualPin
                                : FileDropSemantics::Physical;
  });
  drop_target_->SetDestDirProvider([this]() {
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(hwnd_, &pt);
    const DWORD now = GetTickCount();
    const bool use_cache =
        last_ole_preview_probe_ms_ != 0 &&
        (now - last_ole_preview_probe_ms_ < 33u) &&
        std::abs(pt.x - drop_pt_.x) <= 2 && std::abs(pt.y - drop_pt_.y) <= 2;
    const std::wstring folder =
        use_cache ? ole_probe_folder_ : DirectoryIconAt(pt.x, pt.y);
    if (!folder.empty()) {
      return folder;
    }
    return PortalBrowsePath();
  });
  // AIGC END
  if (!RegisterPathDropTarget(hwnd_, drop_target_)) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
}

void FenceWindow::Destroy() {
  if (GetFenceKeyTarget() == hwnd_) {
    ClearFenceKeyTarget();
  }
  FinishInlineRename(false);
  CloseFilterEdit();
  ClearIcons();
  ReleaseFonts();
  ReleaseLayerBuffer();
  DestroyShadowWindow();
  if (tip_) {
    DestroyWindow(tip_);
    tip_ = nullptr;
  }
  tip_index_ = -1;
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

void FenceWindow::EnsureTooltip() {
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

bool FenceWindow::TitleLabelRect(RECT* out) const {
  if (!out || !hwnd_ || !show_title_) {
    return false;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  RECT collapse_rc{}, lock_rc{}, dissolve_rc{}, portal_up_rc{};
  HeaderBtnRects(&collapse_rc, &lock_rc, &dissolve_rc, &portal_up_rc);
  int chrome_right = rc.right;
  auto consider = [&](const RECT& r) {
    if (r.right > r.left && r.left < chrome_right) {
      chrome_right = r.left;
    }
  };
  consider(collapse_rc);
  consider(lock_rc);
  consider(dissolve_rc);
  chrome_right = (std::max)(0, chrome_right - S(6));
  const int title_top = S(6);
  const int title_px = S(13);
  const int title_left = TitleTextLeftPx(rc.right - rc.left, portal_up_rc);
  out->left = title_left;
  out->top = title_top;
  out->right = chrome_right;
  out->bottom = title_top + title_px + S(6);
  return out->right > out->left && out->bottom > out->top;
}

bool FenceWindow::CaptionFitsLabel(const std::wstring& text,
                                   const RECT& label) const {
  if (!show_labels_) {
    return false;
  }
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
  // Match Paint's caption size (grid 12 / list 13); measuring at 11px
  // under-reported truncation, so borderline names got no tooltip.
  const int font_px = S(view_mode_ == "list" ? 13 : 12);
  static int s_cached_px = 0;
  static HFONT s_cached_font = nullptr;
  if (s_cached_px != font_px || !s_cached_font) {
    if (s_cached_font) {
      DeleteObject(s_cached_font);
    }
    s_cached_font = CreateFontW(
        -font_px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    s_cached_px = font_px;
  }
  HGDIOBJ old = s_cached_font ? SelectObject(hdc, s_cached_font) : nullptr;
  SIZE sz{};
  GetTextExtentPoint32W(hdc, text.c_str(), static_cast<int>(text.size()), &sz);
  if (old) {
    SelectObject(hdc, old);
  }
  ReleaseDC(hwnd_, hdc);
  // Shelf lines actually reserved for this row (dynamic row heights: a
  // one-line row must not claim the preset two lines of caption room).
  const int lines =
      (view_mode_ == "list")
          ? 1
          : (std::max)(1, static_cast<int>(label.bottom - label.top) /
                              (std::max)(1, GridLabelLinePx()));
  return sz.cx <= box_w * lines;
}

void FenceWindow::UpdateHoverTip(int index) {
  // Explorer/Fences: show full name tip only when the caption is truncated.
  EnsureTooltip();
  const int prev = tip_index_;
  tip_index_ =
      (index >= 0 && index < static_cast<int>(cells_.size())) ? index : -1;
  if (tip_index_ != prev) {
    hover_present_pending_ = true;
    // One-shot fallback: if the pointer stops (or leaves) before the throttle
    // window elapses, the timer flushes the pending highlight anyway.
    if (hwnd_) {
      SetTimer(hwnd_, kTimerHoverFlush, kHoverRepaintThrottleMs, nullptr);
    }
  }
  // Flushing the hover chrome means a full-window ULW upload, so throttle it to
  // ~60Hz (same shape as the drag/OLE-preview gates). Tooltip tracking still
  // runs every call; only the repaint of the per-cell highlight is gated.
  const DWORD now = GetTickCount();
  if (hover_present_pending_ && hwnd_ &&
      (last_hover_present_ms_ == 0 ||
       now - last_hover_present_ms_ >=
           static_cast<DWORD>(kHoverRepaintThrottleMs))) {
    hover_present_pending_ = false;
    last_hover_present_ms_ = now;
    PresentLayered();
  }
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
  const std::wstring& name = cells_[static_cast<size_t>(tip_index_)].item.name;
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
  SendMessageW(tip_, TTM_TRACKPOSITION, 0,
               MAKELPARAM(pt.x + S(12), pt.y + S(16)));
  SendMessageW(tip_, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&ti));
}

void FenceWindow::ClearIcons() {
  ClearIconCache();
  for (auto& c : cells_) {
    if (c.icon) {
      DestroyIcon(c.icon);
      c.icon = nullptr;
    }
  }
  cells_.clear();
}

const std::vector<DesktopItem> FenceWindow::ItemSnapshot() const {
  std::vector<DesktopItem> out;
  out.reserve(cells_.size());
  for (const auto& c : cells_) {
    if (c.item.path.empty()) {
      continue;  // sparse seats are not membership
    }
    out.push_back(c.item);
  }
  return out;
}

void FenceWindow::SetTitle(const std::wstring& title) {
  title_ = title;
  if (hwnd_) {
    SetWindowTextW(hwnd_, DisplayTitle().c_str());
    PresentLayered();
  }
}

std::wstring FenceWindow::DisplayTitle() const {
  // Fences Folder Portal: root keeps the fence title; drilled-in shows the
  // current folder leaf (same idea as Explorer's address / portal chrome).
  if (portal_path_.empty() || portal_cwd_.empty()) {
    return title_;
  }
  std::wstring cur = portal_cwd_;
  while (!cur.empty() && (cur.back() == L'\\' || cur.back() == L'/')) {
    cur.pop_back();
  }
  const size_t slash = cur.find_last_of(L"\\/");
  const std::wstring leaf =
      slash == std::wstring::npos ? cur : cur.substr(slash + 1);
  return leaf.empty() ? title_ : leaf;
}

FenceLayout FenceWindow::CurrentLayout() const {
  FenceLayout fl;
  fl.id = id_;
  fl.title = title_;
  fl.page = page_;
  fl.pages = pages_.empty() ? std::vector<int>{page_} : pages_;
  fl.style_id = style_id_;
  fl.portal_path = portal_path_;
  fl.collapsed = collapsed_;
  fl.auto_hide = auto_hide_;
  fl.position_locked = position_locked_;
  fl.content_locked = content_locked_;
  fl.label_lines = label_lines_;
  fl.cell_scale = cell_scale_;
  fl.fade_on_idle = fade_on_idle_;
  fl.show_labels = show_labels_;
  fl.sort_by = sort_by_;
  fl.sort_desc = sort_desc_;
  fl.tab_group = tab_group_;
  fl.tab_title = tab_title_;
  fl.tab_active = tab_active_;
  fl.view_mode = view_mode_;
  fl.opacity = opacity_override_;
  fl.radius = radius_override_;
  fl.show_title = show_title_;
  fl.collapsible = collapsible_;
  fl.has_custom_colors = has_custom_colors_;
  fl.custom_bg = bg_;
  fl.custom_accent = accent_;
  fl.visible = visible_;
  fl.organize_kinds = organize_kinds_;
  fl.page_geometries = page_geometries_;
  fl.icon_zoom = icon_zoom_percent_;
  fl.pin_order = pin_order_;
  // Height always from owned expanded_h_ (collapse chrome is not layout.h).
  fl.h = (std::max)(expanded_h_, kFenceExpandedFloor);
  if (hwnd_) {
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    fl.x = rc.left;
    fl.y = rc.top;
    fl.w = rc.right - rc.left;
  }
  return fl;
}

bool FenceWindow::Show() {
  if (!hwnd_) {
    return false;
  }
  // Callers (SetPage / RestoreDesktopChrome) already filter VisibleOnPage for
  // the *current* app page. Do not gate on page_ alone — that is only the
  // primary membership and no-op'd multi-page / soft-park restores.
  // 只恢复窗口可见性与当前页的缺省几何：每页独立的 visible 标志是用户
  // 在布局编辑器里设置的，不能被切页/Win+D 的 Show() 全部重置为 true。
  // 全局 Hide() 仍会清掉所有页的 visible，所以显式隐藏语义不变。
  visible_ = true;
  if (page_geometries_.find(page_) == page_geometries_.end()) {
    FencePageGeometry geo = GeometryForPage(page_);
    geo.visible = true;
    page_geometries_[page_] = geo;
  }
  // Win+D minimizes desktop-owned overlays: IsWindowVisible stays TRUE while
  // IsIconic is set, and SW_SHOWNOACTIVATE cannot un-minimize. Treat iconic as
  // not-visible and restore it (Python overlay_win32_visible does the same).
  const bool was_iconic = IsIconic(hwnd_) != FALSE;
  const bool was_visible = IsWindowVisible(hwnd_) != FALSE && !was_iconic;
  const bool attached = IsAttachedToDesktop(hwnd_);
  // One Z-order probe per Show(): IsOverlayAboveDefView walks the window stack
  // with cross-process DwmGetWindowAttribute calls, and Show() runs for every
  // fence on each page switch / restore tick.
  const bool above = attached && IsOverlayAboveDefView(hwnd_);
  const bool buried = was_visible && attached && !above;

  // Win11 24H2 (raised desktop): 隐藏/最小化窗口先映射再落座并 Raise，最后再
  // PresentLayered，避免在隐藏态跳过 Raise 或 ULW 丢失导致切到文档页空白。
  if (was_iconic) {
    ShowWindow(hwnd_, SW_RESTORE);
  } else if (!was_visible) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }

  if (!attached) {
    AttachToDesktopLayer();
  } else if (!was_visible || was_iconic || buried || !above) {
    RaiseOverlayInDesktopBand(hwnd_);
  }

  if (!was_visible || was_iconic || buried || layer_dirty_) {
    LayoutCells();
    PresentLayered();
  }
  SyncShadow();
  return true;
}

void FenceWindow::Hide() {
  // 隐藏分区时同步清理所有悬浮编辑框、提示与延迟定时器，避免跨页残留或隐藏态触发 ULW。
  FinishInlineRename(false);
  EndFilter();
  UpdateHoverTip(-1);
  // Drop any in-flight idle fade: a dimmed layer would come back dim on Show.
  if (fade_alpha_ != 255) {
    fade_alpha_ = 255;
  }
  if (hwnd_) {
    KillTimer(hwnd_, kTimerIdleFade);
    KillTimer(hwnd_, kTimerAutoHide);
    KillTimer(hwnd_, kTimerHoverFlush);
  }
  // Persist user-hide so ApplyPageVisibility does not resurrect (P1-2).
  // Fence-level: clear every page_geometries_ row — multi-page membership
  // used to leave sibling pages visible=true and resurrect on page switch.
  visible_ = false;
  for (auto& kv : page_geometries_) {
    kv.second.visible = false;
  }
  if (page_geometries_.find(page_) == page_geometries_.end()) {
    FencePageGeometry geo = GeometryForPage(page_);
    geo.visible = false;
    page_geometries_[page_] = geo;
  }
  if (hwnd_) {
    ShowWindow(hwnd_, SW_HIDE);
  }
  SyncShadow();
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::HideTransient() {
  FinishInlineRename(false);
  EndFilter();
  UpdateHoverTip(-1);
  if (hwnd_) {
    KillTimer(hwnd_, kTimerAutoHide);
    KillTimer(hwnd_, kTimerHoverFlush);
    ShowWindow(hwnd_, SW_HIDE);
  }
  SyncShadow();
}

void FenceWindow::AttachToDesktopLayer() {
  if (!hwnd_) {
    return;
  }
  // Fences keepalive: seat first, then Raise only if Z-order actually moved
  // (RaiseOverlay skips no-op SetWindowPos under many open apps).
  if (!AttachOverlayToDesktop(hwnd_, true)) {
    ForceAttachOverlayToDesktop(hwnd_, true);
  }
  RaiseOverlayInDesktopBand(hwnd_);
}

void FenceWindow::WarmLayerOffscreen() {
  if (!hwnd_ || !IsWindow(hwnd_) || !layer_dirty_) {
    return;
  }
  if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
    return;
  }
  RECT wr{};
  if (!GetWindowRect(hwnd_, &wr) || wr.right <= wr.left ||
      wr.bottom <= wr.top) {
    return;
  }
  const int w = wr.right - wr.left;
  const int h = wr.bottom - wr.top;
  // Show off-screen so ULW sticks, then soft-hide at the real seat.
  // If SetPage maps us mid-warm, do NOT Hide — that was "click desktop to see".
  SetWindowPos(hwnd_, nullptr, -32000, -32000, w, h,
               SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
  PresentLayered();
  RECT now{};
  if (!GetWindowRect(hwnd_, &now)) {
    return;
  }
  // Still parked off-screen ⇒ soft-hide back to the saved seat.
  if (now.left <= -16000 && now.top <= -16000) {
    SetWindowPos(hwnd_, nullptr, wr.left, wr.top, w, h,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_NOREDRAW);
  }
}

void FenceWindow::SetViewMode(const std::string& mode) {
  const std::string next = (mode == "list") ? "list" : "grid";
  if (view_mode_ == next) {
    return;
  }
  view_mode_ = next;
  ClearIconCache();
  // Reload icons at the size matching the view (cache-hit sync; cold async).
  const int sz = IconSizePx();
  std::vector<std::pair<std::wstring, int>> cold;
  for (auto& cell : cells_) {
    if (cell.icon) {
      DestroyIcon(cell.icon);
      cell.icon = nullptr;
    }
    if (ItemIconCached(cell.item.path, sz)) {
      cell.icon = LoadItemIcon(cell.item.path, sz);
    } else if (!cell.item.path.empty()) {
      cold.emplace_back(cell.item.path, sz);
    }
  }
  LayoutCells();
  if (!cold.empty()) {
    PreloadIconsNotifyApp(cold);
  }
  if (hwnd_) {
    PresentLayered();
  }
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::SetItems(std::vector<DesktopItem> items) {
  // A refresh (watch tick / organize) must not silently widen a live filter:
  // remember the unfiltered set and narrow the incoming list the same way.
  all_items_ = items;
  if (!filter_text_.empty()) {
    std::vector<DesktopItem> narrowed;
    narrowed.reserve(items.size());
    for (auto& it : items) {
      if (NameMatchesFilter(it.name)) {
        narrowed.push_back(std::move(it));
      }
    }
    items = std::move(narrowed);
  }
  ApplyVisibleItems(std::move(items));
}

void FenceWindow::ApplyVisibleItems(std::vector<DesktopItem> items) {
  // Keep HICONs across refresh when the path set is stable (desktop watch /
  // organize often re-pushes the same pins). Avoid SHGetFileInfo storms.
  // Premultiplied bitmap cache is keyed by HICON — only drop it when icons
  // are actually replaced/destroyed (same-seat refresh used to wipe it every
  // watch tick and force cold Present).
  const std::vector<DesktopItem> before = ItemSnapshot();
  // Dock-class early-out: identical membership + every filled cell has an
  // icon → skip clear/rebuild/sort/layout (RefreshDesktopIcons spam).
  // Sparse seats: cells_.size() may exceed items.size() (empty holes).
  {
    size_t filled = 0;
    bool all_icons = true;
    for (const auto& c : cells_) {
      if (c.item.path.empty()) {
        continue;
      }
      ++filled;
      if (!c.icon) {
        all_icons = false;
      }
    }
    if (!items.empty() && filled == items.size() &&
        DesktopItemListsIdentityEqual(before, items) && all_icons) {
      return;
    }
  }
  // Capture live rename/selection paths before cells_ is rebuilt so a
  // background desktop watch never redirects rename_index_ onto an unrelated
  // file or wipes the user's active selection.
  std::wstring prev_rename_key;
  if (rename_edit_ && rename_index_ >= 0 &&
      rename_index_ < static_cast<int>(cells_.size()) &&
      !cells_[static_cast<size_t>(rename_index_)].item.path.empty()) {
    prev_rename_key =
        NormalizePinKey(cells_[static_cast<size_t>(rename_index_)].item.path);
  }
  if (icon_dragging_) {
    icon_dragging_ = false;
    drag_indices_.clear();
    drag_paths_.clear();
    ReleaseCaptureSelf();
  }
  std::unordered_set<std::wstring> prev_sel_keys;
  std::wstring prev_anchor_key;
  std::wstring prev_focus_key;
  for (size_t i = 0; i < cells_.size() && i < selected_.size(); ++i) {
    if (selected_[i] && !cells_[i].item.path.empty()) {
      prev_sel_keys.insert(NormalizePinKey(cells_[i].item.path));
    }
  }
  if (selection_anchor_ >= 0 &&
      selection_anchor_ < static_cast<int>(cells_.size()) &&
      !cells_[static_cast<size_t>(selection_anchor_)].item.path.empty()) {
    prev_anchor_key = NormalizePinKey(
        cells_[static_cast<size_t>(selection_anchor_)].item.path);
  }
  if (selection_focus_ >= 0 &&
      selection_focus_ < static_cast<int>(cells_.size()) &&
      !cells_[static_cast<size_t>(selection_focus_)].item.path.empty()) {
    prev_focus_key = NormalizePinKey(
        cells_[static_cast<size_t>(selection_focus_)].item.path);
  }
  // Reuse pool keyed by path, carrying each icon's fingerprint (AUDIT5
  // P1: path-only reuse kept the stale HICON after an icon-body change)
  // and queuing duplicates instead of leaking the second handle (P2).
  iconreuse::Pool<std::wstring, HICON> reuse;
  for (auto& c : cells_) {
    if (!c.icon) {
      continue;
    }
    if (c.item.path.empty()) {
      DestroyIcon(c.icon);  // no reuse key: do not leak it via clear()
    } else {
      reuse.Add(NormalizePinKey(c.item.path), c.item.icon_fingerprint,
                c.icon);
    }
    c.icon = nullptr;
  }
  cells_.clear();
  cells_.reserve(items.size());
  const int icon_sz = IconSizePx();
  bool loaded_any = false;
  for (auto& it : items) {
    Cell cell;
    cell.item = std::move(it);
    const std::wstring key = NormalizePinKey(cell.item.path);
    if (HICON reused = reuse.Take(key, cell.item.icon_fingerprint)) {
      cell.icon = reused;
    } else if (ItemIconCached(cell.item.path, icon_sz)) {
      cell.icon = LoadItemIcon(cell.item.path, icon_sz);
      loaded_any = true;
    } else {
      // Cold icon: leave empty and let STA preload + FillMissingIcons fill in
      // (keeps RefreshDesktopIcons off the UI-thread SHGetFileInfo storm).
      cell.icon = nullptr;
      loaded_any = true;
    }
    cells_.push_back(std::move(cell));
  }
  const bool destroyed_unused = !reuse.empty();
  for (HICON stale : reuse.Remaining()) {
    if (stale) {
      DestroyIcon(stale);
    }
  }
  // Manual: honor pin_order_ (drop insert / drag reorder). Else name/date/…
  // Fences packs from top-left — skip empty/missing entries (no sparse seats).
  if (sort_by_ == "manual" && !pin_order_.empty()) {
    std::vector<Cell> ordered;
    ordered.reserve(cells_.size());
    std::vector<char> used(cells_.size(), 0);
    std::vector<std::wstring> cell_keys(cells_.size());
    for (size_t i = 0; i < cells_.size(); ++i) {
      if (!cells_[i].item.path.empty()) {
        cell_keys[i] = NormalizePinKey(cells_[i].item.path);
      }
    }
    auto match = [&](const std::wstring& want) -> int {
      if (want.empty()) {
        return -1;
      }
      const std::wstring key = NormalizePinKey(want);
      for (size_t i = 0; i < cells_.size(); ++i) {
        if (used[i] || cell_keys[i].empty()) {
          continue;
        }
        if (cell_keys[i] == key) {
          return static_cast<int>(i);
        }
      }
      return -1;
    };
    for (const auto& p : pin_order_) {
      const int i = match(p);
      if (i < 0) {
        continue;
      }
      used[static_cast<size_t>(i)] = 1;
      ordered.push_back(std::move(cells_[static_cast<size_t>(i)]));
    }
    for (size_t i = 0; i < cells_.size(); ++i) {
      if (!used[i] && !cells_[i].item.path.empty()) {
        ordered.push_back(std::move(cells_[i]));
      }
    }
    cells_ = std::move(ordered);
  } else {
    SortCells();
  }
  // Same seats: keep scroll + selection. Soft-parked fences may skip the
  // layered blit (buffer preserved). Visible fences must still Present —
  // skipping blit while mapped left HWND visible but fully transparent
  // (「文档」page looked empty after folder→Desktop refresh storms).
  const bool same_seats =
      !loaded_any && DesktopItemListsIdentityEqual(before, ItemSnapshot());
  if (!same_seats || destroyed_unused) {
    ClearIconCache();
  }
  if (!same_seats) {
    selected_.assign(cells_.size(), 0);
    selection_anchor_ = -1;
    selection_focus_ = -1;
    tip_index_ = -1;
    last_icon_click_ = -1;
    last_label_click_ = -1;
    int remapped_rename = -1;
    for (size_t i = 0; i < cells_.size(); ++i) {
      if (cells_[i].item.path.empty()) {
        continue;
      }
      const std::wstring k = NormalizePinKey(cells_[i].item.path);
      if (prev_sel_keys.count(k)) {
        selected_[i] = 1;
      }
      if (!prev_anchor_key.empty() && k == prev_anchor_key) {
        selection_anchor_ = static_cast<int>(i);
      }
      if (!prev_focus_key.empty() && k == prev_focus_key) {
        selection_focus_ = static_cast<int>(i);
      }
      if (!prev_rename_key.empty() && k == prev_rename_key) {
        remapped_rename = static_cast<int>(i);
      }
    }
    if (rename_edit_) {
      if (remapped_rename >= 0) {
        rename_index_ = remapped_rename;
      } else {
        FinishInlineRename(false);
      }
    }
  }
  LayoutCells();
  if (!hwnd_) {
    return;
  }
  // Never UpdateLayeredWindow while hidden (Win11 blank-after-Show). Mark dirty
  // so SetPage / Show / WarmLayerOffscreen can paint after mapping.
  if (!IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
    if (!same_seats) {
      layer_dirty_ = true;
    }
    return;
  }
  // SoftSeat no longer FRAMECHANGEs on every raise — same seats keep a valid
  // ULW buffer. Desktop-watch / organize used to force N× full blit even when
  // membership was unchanged (Fences-class: only repaint on dirty content).
  if (same_seats && !layer_dirty_) {
    return;
  }
  PresentLayered();
}

bool FenceWindow::FillMissingIcons() {
  const int icon_sz = IconSizePx();
  bool any = false;
  for (auto& cell : cells_) {
    if (cell.icon || cell.item.path.empty()) {
      continue;
    }
    if (!ItemIconCached(cell.item.path, icon_sz)) {
      continue;
    }
    cell.icon = LoadItemIcon(cell.item.path, icon_sz);
    if (cell.icon) {
      any = true;
    }
  }
  if (!any) {
    return false;
  }
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  } else {
    layer_dirty_ = true;
  }
  return true;
}

void FenceWindow::SetSortDescending(bool desc) {
  if (desc == sort_desc_) {
    return;
  }
  // Same guard as SetSortBy: re-sorting is a content mutation.
  if (content_locked_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  if (sort_by_ == "manual") {
    // Manual order has no direction — the user's stored order IS the order.
    return;
  }
  sort_desc_ = desc;
  SortCells();
  selected_.assign(cells_.size(), 0);
  selection_anchor_ = -1;
  selection_focus_ = -1;
  LayoutCells();
  if (hwnd_) {
    PresentLayered();
  }
  if (on_moved_) {
    on_moved_(this);  // persist layout (incl. sort_desc)
  }
}

void FenceWindow::ApplyLayoutGeometry(const FenceLayout& layout) {
  if (!hwnd_) {
    return;
  }
  expanded_h_ = (std::max)(layout.h, kFenceExpandedFloor);
  const int win_h = collapsed_ ? S(kCollapsedH0) : layout.h;
  RECT target{layout.x, layout.y, layout.x + layout.w, layout.y + win_h};
  ClampRectToWorkArea(&target);
  SetWindowPos(hwnd_, nullptr, target.left, target.top,
               target.right - target.left, target.bottom - target.top,
               SWP_NOZORDER | SWP_NOACTIVATE);
  LayoutCells();
  layer_dirty_ = true;
  if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  }
  if (on_moved_) {
    on_moved_(this);
  }
}

void FenceWindow::SetTabGroup(const std::string& group) {
  if (group == tab_group_) {
    if (group.empty() && !tab_entries_.empty()) {
      tab_entries_.clear();
      if (hwnd_ && IsWindowVisible(hwnd_)) {
        PresentLayered();
      }
    }
    return;
  }
  tab_group_ = group;
  if (group.empty()) {
    tab_entries_.clear();
  }
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    PresentLayered();
  }
}

void FenceWindow::SetTabActive(bool active) {
  if (active == tab_active_) {
    return;
  }
  tab_active_ = active;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    PresentLayered();
  }
}

void FenceWindow::TabStripRects(std::vector<RECT>* out) const {
  if (!out) {
    return;
  }
  out->clear();
  if (tab_entries_.size() < 2 || !hwnd_) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int header = S(kHeaderH0);
  const int pad = S(4);
  // Leave room for the right-hand chrome (collapse / lock / dissolve).
  RECT collapse_rc{}, lock_rc{}, dissolve_rc{}, portal_up_rc{};
  HeaderBtnRects(&collapse_rc, &lock_rc, &dissolve_rc, &portal_up_rc);
  int right_limit = rc.right - pad;
  auto consider = [&](const RECT& r) {
    if (r.right > r.left && r.left < right_limit) {
      right_limit = r.left - S(4);
    }
  };
  consider(collapse_rc);
  consider(lock_rc);
  consider(dissolve_rc);
  const int left_start = TitleTextLeftPx(rc.right - rc.left, portal_up_rc);
  const int avail = (std::max)(0, right_limit - left_start);
  if (avail <= 0) {
    return;
  }
  const int n = static_cast<int>(tab_entries_.size());
  const int gap = S(hwnd_, 4);
  const int total_gaps = (n > 1) ? (n - 1) * gap : 0;
  // Cap tab width so 2-3 tabs stay compact pill tabs instead of stretching
  // across the entire fence width; leaves header blank space for dragging.
  int tab_w = (avail - total_gaps) / n;
  tab_w = (std::min)(S(hwnd_, 132), (std::max)(S(hwnd_, 44), tab_w));
  int x = left_start;
  for (int i = 0; i < n; ++i) {
    RECT r{x, S(3), x + tab_w, header - S(3)};
    if (r.right > right_limit) {
      r.right = right_limit;
    }
    if (r.right - r.left < S(hwnd_, 24)) {
      break;
    }
    out->push_back(r);
    x = r.right + gap;
    if (x >= right_limit) {
      break;
    }
  }
}

int FenceWindow::HitTestTab(int x, int y) const {
  if (tab_entries_.size() < 2) {
    return -1;
  }
  std::vector<RECT> rects;
  TabStripRects(&rects);
  for (size_t i = 0; i < rects.size(); ++i) {
    const RECT& r = rects[i];
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

void FenceWindow::SetSortBy(const std::string& sort_by) {
  // 【预设化】排序固定手动（拖动即排序），入参忽略；自动排序 SortCells
  // 分支保留但不可达。
  (void)sort_by;
  const std::string next = "manual";
  // Content lock freezes the icon set AND its order, so re-sorting is a
  // content mutation. Guarding here covers every caller (menu, settings page).
  if (content_locked_ && next != sort_by_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  const bool entering_manual = (next == "manual" && sort_by_ != "manual");
  // Switching the sort key resets the direction to that key's natural default
  // (Explorer does the same): name/type ascending, date/size descending.
  if (next != sort_by_) {
    sort_desc_ = (next == "date" || next == "created" || next == "size");
  }
  sort_by_ = next;
  // Fences: switching to Manual freezes the current visual order — seed
  // pin_order_ now so the next SetItems/watch refresh cannot scramble seats.
  if (entering_manual && !cells_.empty()) {
    pin_order_.clear();
    pin_order_.reserve(cells_.size());
    for (const auto& c : cells_) {
      pin_order_.push_back(c.item.path);
    }
    if (on_reorder_) {
      on_reorder_(this, pin_order_);
    }
  }
  SortCells();
  selected_.assign(cells_.size(), 0);
  selection_anchor_ = -1;
  selection_focus_ = -1;
  LayoutCells();
  if (hwnd_) {
    PresentLayered();
  }
  if (on_moved_) {
    on_moved_(this);  // persist layout (incl. sort_by)
  }
}

void FenceWindow::SortCells() {
  if (cells_.size() < 2 || sort_by_ == "manual") {
    return;
  }
  // Short-TTL attr cache across refresh/sort storms (same paths re-queried).
  struct AttrRec {
    ULONGLONG mtime = 0;
    ULONGLONG ctime = 0;
    ULONGLONG size = 0;
    bool ok = false;
    ULONGLONG tick = 0;
  };
  static std::unordered_map<std::wstring, AttrRec> s_attr;
  constexpr ULONGLONG kAttrTtlMs = 4000;
  auto lookup_attr = [&](const std::wstring& path) -> AttrRec {
    const ULONGLONG now = GetTickCount64();
    auto it = s_attr.find(path);
    if (it != s_attr.end() && now - it->second.tick < kAttrTtlMs) {
      return it->second;
    }
    AttrRec rec;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    rec.ok = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) != 0;
    if (rec.ok) {
      ULARGE_INTEGER mt{};
      mt.LowPart = fa.ftLastWriteTime.dwLowDateTime;
      mt.HighPart = fa.ftLastWriteTime.dwHighDateTime;
      rec.mtime = mt.QuadPart;
      ULARGE_INTEGER ct{};
      ct.LowPart = fa.ftCreationTime.dwLowDateTime;
      ct.HighPart = fa.ftCreationTime.dwHighDateTime;
      rec.ctime = ct.QuadPart;
      ULARGE_INTEGER sz{};
      sz.LowPart = fa.nFileSizeLow;
      sz.HighPart = fa.nFileSizeHigh;
      rec.size = sz.QuadPart;
    }
    rec.tick = now;
    if (s_attr.size() > 1024) {
      s_attr.clear();
    }
    s_attr[path] = rec;
    return rec;
  };
  auto ext_of = [](const std::wstring& path) -> std::wstring {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos ||
        (slash != std::wstring::npos && dot < slash)) {
      return {};
    }
    std::wstring e = path.substr(dot);
    for (auto& c : e) {
      if (c >= L'A' && c <= L'Z') {
        c = static_cast<wchar_t>(c - L'A' + L'a');
      }
    }
    return e;
  };
  auto lower = [](std::wstring s) {
    for (auto& c : s) {
      if (c >= L'A' && c <= L'Z') {
        c = static_cast<wchar_t>(c - L'A' + L'a');
      }
    }
    return s;
  };
  if (sort_by_ == "date" || sort_by_ == "created") {
    // Hoist GetFileAttributesExW out of the comparator (was N× per comparison).
    const bool by_created = sort_by_ == "created";
    struct Rec {
      size_t idx;
      ULONGLONG ft;
      bool ok;
    };
    std::vector<Rec> recs;
    recs.reserve(cells_.size());
    for (size_t i = 0; i < cells_.size(); ++i) {
      const AttrRec a = lookup_attr(cells_[i].item.path);
      recs.push_back({i, by_created ? a.ctime : a.mtime, a.ok});
    }
    std::stable_sort(recs.begin(), recs.end(), [desc = sort_desc_](const Rec& a,
                                                                  const Rec& b) {
      if (!a.ok || !b.ok) {
        return a.ok && !b.ok;  // unreadable entries always sink
      }
      return desc ? (a.ft > b.ft) : (a.ft < b.ft);
    });
    std::vector<Cell> ordered;
    ordered.reserve(cells_.size());
    for (const auto& r : recs) {
      ordered.push_back(std::move(cells_[r.idx]));
    }
    cells_ = std::move(ordered);
  } else if (sort_by_ == "size") {
    struct Rec {
      size_t idx;
      ULONGLONG size;
    };
    std::vector<Rec> recs;
    recs.reserve(cells_.size());
    for (size_t i = 0; i < cells_.size(); ++i) {
      recs.push_back({i, lookup_attr(cells_[i].item.path).size});
    }
    std::stable_sort(recs.begin(), recs.end(),
                     [desc = sort_desc_](const Rec& a, const Rec& b) {
                       return desc ? (a.size > b.size) : (a.size < b.size);
                     });
    std::vector<Cell> ordered;
    ordered.reserve(cells_.size());
    for (const auto& r : recs) {
      ordered.push_back(std::move(cells_[r.idx]));
    }
    cells_ = std::move(ordered);
  } else if (sort_by_ == "type") {
    std::stable_sort(cells_.begin(), cells_.end(),
                     [&](const Cell& a, const Cell& b) {
                       const std::wstring ea = ext_of(a.item.path);
                       const std::wstring eb = ext_of(b.item.path);
                       if (ea != eb) {
                         return sort_desc_ ? (eb < ea) : (ea < eb);
                       }
                       const std::wstring la = lower(a.item.name);
                       const std::wstring lb = lower(b.item.name);
                       return sort_desc_ ? (lb < la) : (la < lb);
                     });
  } else {
    std::stable_sort(cells_.begin(), cells_.end(),
                     [&](const Cell& a, const Cell& b) {
                       const std::wstring la = lower(a.item.name);
                       const std::wstring lb = lower(b.item.name);
                       // Explicit swapped comparison — NOT !less, which would
                       // report true for equal keys and break strict weak
                       // ordering (undefined behaviour in std::stable_sort).
                       return sort_desc_ ? (lb < la) : (la < lb);
                     });
  }
}

void FenceWindow::LayoutCells() {
  int w = 0;
  int h = 0;
  if (!ResolveLayerSize(&w, &h)) {
    return;
  }
  LayoutCellsTo(w, h);
}

void FenceWindow::ClampScrollForView(int view_h) {
  const int max_scroll = (std::max)(0, content_h_ - (std::max)(0, view_h));
  if (scroll_y_ < 0) {
    scroll_y_ = 0;
  }
  if (scroll_y_ > max_scroll) {
    scroll_y_ = max_scroll;
  }
}

void FenceWindow::ClampScroll() {
  int w = 0;
  int h = 0;
  if (!ResolveLayerSize(&w, &h)) {
    return;
  }
  const int pad = S(kPad0);
  const int footer_h =
      (!collapsed_ && (w - pad * 2) >= S(180) && !cells_.empty())
          ? S(24)
          : 0;
  const int view =
      (std::max)(0, h - S(kHeaderH0) - pad - footer_h);
  ClampScrollForView(view);
}

void FenceWindow::LayoutCellsTo(int w, int h) {
  if (!hwnd_ || w <= 0 || h <= 0) {
    return;
  }
  RECT rc{0, 0, w, h};
  const int pad = S(kPad0);
  const int header = S(kHeaderH0);
  const int inner_l = rc.left + pad;
  const int inner_r = rc.right - pad;

  // Measure → clamp scroll → place (never place then clamp: that left bounds
  // at the old offset while scroll_y_ shrank, and Paint skipped every cell).
  int cell_w = 0;
  int cols = 1;
  int row_h = 0;
  std::vector<int> row_heights;
  if (view_mode_ == "list") {
    row_h = S(kListRowH0);
    content_h_ = static_cast<int>(cells_.size()) * row_h;
  } else {
    cell_w = (std::max)(1, CellWidthPx());
    cols = (std::max)(1, (inner_r - inner_l) / cell_w);
    const int rows =
        cells_.empty()
            ? 0
            : static_cast<int>((cells_.size() + static_cast<size_t>(cols) - 1) /
                               static_cast<size_t>(cols));
    // Per-row height: a row whose captions all fit on one line is one
    // caption line shorter, instead of every row reserving the preset
    // 2-line shelf (the blank band under one-line names). Plates within a
    // row stay equal-height with a shared icon baseline; a mixed row keeps
    // the 2-line shelf so two-line names are never clipped.
    const int inset_x = (std::min)(S(5), (std::max)(0, cell_w / 4));
    const int label_w = (std::max)(1, cell_w - inset_x * 2 - S(6));
    row_heights.reserve(static_cast<size_t>(rows));
    content_h_ = 0;
    for (int row = 0; row < rows; ++row) {
      int lines = show_labels_ ? 1 : 0;
      const size_t begin = static_cast<size_t>(row * cols);
      const size_t end =
          (std::min)(cells_.size(), begin + static_cast<size_t>(cols));
      for (size_t i = begin; i < end; ++i) {
        lines = (std::max)(lines, GridLabelLines(cells_[i], label_w));
      }
      const int row_height = GridRowHeightPx(lines);
      row_heights.push_back(row_height);
      content_h_ += row_height;
    }
  }
  grid_row_heights_ = row_heights;
  const int footer_h =
      (!collapsed_ && (inner_r - inner_l) >= S(180) && !cells_.empty())
          ? S(24)
          : 0;
  const int view = (std::max)(0, h - header - pad - footer_h);
  ClampScrollForView(view);

  const int inner_t = rc.top + header - scroll_y_;
  if (view_mode_ == "list") {
    const int width = (std::max)(40, inner_r - inner_l);
    for (size_t i = 0; i < cells_.size(); ++i) {
      RECT& b = cells_[i].bounds;
      b.left = inner_l;
      b.top = inner_t + static_cast<int>(i) * row_h;
      b.right = b.left + width;
      b.bottom = b.top + row_h;
    }
  } else {
    int row_top = inner_t;
    for (size_t row = 0; row < row_heights.size(); ++row) {
      const size_t begin = row * static_cast<size_t>(cols);
      const size_t end =
          (std::min)(cells_.size(), begin + static_cast<size_t>(cols));
      for (size_t i = begin; i < end; ++i) {
        const int col = static_cast<int>(i - begin);
        RECT& b = cells_[i].bounds;
        b.left = inner_l + col * cell_w;
        b.top = row_top;
        b.right = b.left + cell_w;
        b.bottom = b.top + row_heights[row];
      }
      row_top += row_heights[row];
    }
  }
}

bool FenceWindow::IconLabelRect(size_t index, RECT* out) const {
  if (!out || index >= cells_.size()) {
    return false;
  }
  const RECT& b = cells_[index].bounds;
  if (view_mode_ == "list") {
    // List: text starts after the fixed icon slot (see Paint list branch).
    const int icon = IconSizePx();
    out->left = b.left + S(6) + icon + S(8);
    out->top = b.top;
    out->right = b.right - S(4);
    out->bottom = b.bottom;
    return out->right > out->left;
  }
  const GridCellGeom g = GridGeom(b);
  out->left = g.plate.left + S(3);
  out->top = g.label_top;
  out->right = g.plate.right - S(3);
  out->bottom = (std::min)(g.label_top + g.label_h,
                           static_cast<int>(g.plate.bottom) - S(2));
  return out->bottom > out->top;
}

bool FenceWindow::IconContentRect(size_t index, RECT* out) const {
  if (!out || index >= cells_.size()) {
    return false;
  }
  // Empty seats take grid space but are not hittable (Fences sparse grid).
  if (cells_[index].item.path.empty()) {
    return false;
  }
  const RECT& b = cells_[index].bounds;
  if (view_mode_ == "list") {
    // List rows: whole row is the hit target (Explorer details-style).
    *out = b;
    return true;
  }
  // Hit box = the plate (glyph + caption shelf). Selected paint may grow
  // taller, but expanding the hit box to the cell bottom made "blank"
  // clicks inside the same cell re-hit the icon (rename) instead of
  // clearing selection.
  *out = GridGeom(b).plate;
  return true;
}

int FenceWindow::HitTestIcon(int x, int y) const {
  if (collapsed_) {
    return -1;
  }
  if (y < S(kHeaderH0)) {
    return -1;
  }
  // Explorer / Fences: only glyph + caption are "icons". Cell padding and empty
  // panel chrome stay blank so a click clears selection (full-cell hit made
  // nearly every grid pixel an icon — blank clicks could not deselect).
  for (size_t i = 0; i < cells_.size(); ++i) {
    RECT content{};
    if (!IconContentRect(i, &content)) {
      continue;
    }
    if (x >= content.left && x < content.right && y >= content.top &&
        y < content.bottom) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int FenceWindow::GridColumnCount() const {
  if (!hwnd_ || view_mode_ == "list") {
    return 1;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int pad = S(kPad0);
  const int cell_w = CellWidthPx();
  const int inner = (std::max)(1, static_cast<int>(rc.right - rc.left) - pad * 2);
  return (std::max)(1, inner / cell_w);
}

bool FenceWindow::ScrollbarVisible() const {
  if (!hwnd_ || collapsed_) {
    return false;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int pad = S(kPad0);
  const int footer_h =
      (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180) &&
       !cells_.empty())
          ? S(24)
          : 0;
  const int view = (std::max)(
      0, static_cast<int>(rc.bottom) - S(kHeaderH0) - pad - footer_h);
  return content_h_ > view && view > 0;
}

int FenceWindow::HitTestScrollbar(int x, int y) const {
  if (!ScrollbarVisible()) {
    return 0;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int header = S(kHeaderH0);
  const int pad = S(kPad0);
  // Keep scrollbar clear of the east resize strip ([rc.right - kEdge, rc.right))
  const int edge = kEdge;
  const int hit_w = S(hwnd_, 12);
  if (x < rc.right - edge - hit_w || x >= rc.right - edge) {
    return 0;
  }
  const int track_top = header + S(hwnd_, 4);
  const int track_h =
      (std::max)(S(hwnd_, 8), static_cast<int>(rc.bottom) - track_top - S(hwnd_, 6));
  if (y < track_top || y > track_top + track_h) {
    return 0;
  }
  const int footer_h =
      (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180) &&
       !cells_.empty())
          ? S(24)
          : 0;
  const int view =
      (std::max)(0, static_cast<int>(rc.bottom) - header - pad - footer_h);
  const int thumb_h =
      (std::max)(S(hwnd_, 24), track_h * view / (std::max)(1, content_h_));
  const int travel = (std::max)(1, track_h - thumb_h);
  const int max_scroll = (std::max)(1, content_h_ - view);
  const int thumb_y = track_top + travel * scroll_y_ / max_scroll;
  if (y >= thumb_y && y <= thumb_y + thumb_h) {
    return 1;  // thumb
  }
  return 2;  // track
}

void FenceWindow::ScrollbarPage(int dir) {
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int pad = S(kPad0);
  const int footer_h =
      (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180) &&
       !cells_.empty())
          ? S(24)
          : 0;
  const int view = (std::max)(
      0, static_cast<int>(rc.bottom) - S(kHeaderH0) - pad - footer_h);
  scroll_y_ += dir * view;
  ClampScroll();
  LayoutCells();
  PresentLayered();
}

void FenceWindow::PreviewStyleId(const std::string& style_id) {
  if (!style_preview_active_) {
    // Snapshot the full visual state, not just the style id: SetStyleId()
    // resets the custom colours/opacity/radius overrides, so reverting only
    // the id silently discarded a fence's custom look just from hovering the
    // style submenu.
    preview_style_id_ = style_id_;
    preview_style_snapshot_ = StyleSnapshot{
        has_custom_colors_, bg_, accent_, opacity_override_, radius_override_};
    style_preview_active_ = true;
  }
  SetStyleId(style_id);
}

void FenceWindow::RevertStylePreview() {
  if (!style_preview_active_) {
    return;
  }
  style_preview_active_ = false;
  SetStyleId(preview_style_id_);
  const StyleSnapshot& s = preview_style_snapshot_;
  has_custom_colors_ = s.has_custom_colors;
  bg_ = s.bg;
  accent_ = s.accent;
  opacity_override_ = s.opacity;
  radius_override_ = s.radius;
  ApplyStyle();
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    PresentLayered();
  }
  preview_style_id_.clear();
}

void FenceWindow::ApplyRubberBandSelection() {
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  }
  if (!rubber_additive_) {
    std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
    selection_anchor_ = -1;
    selection_focus_ = -1;
  }
  const int l = (std::min)(rubber_a_.x, rubber_b_.x);
  const int t = (std::min)(rubber_a_.y, rubber_b_.y);
  const int r = (std::max)(rubber_a_.x, rubber_b_.x);
  const int b = (std::max)(rubber_a_.y, rubber_b_.y);
  // Intersect glyph+caption only. Full-cell marquee re-selected the icon under
  // a blank click after a few pixels of jitter (felt like deselect never worked).
  for (size_t i = 0; i < cells_.size(); ++i) {
    RECT content{};
    if (!IconContentRect(i, &content)) {
      continue;
    }
    const bool hit = !(content.right < l || content.left > r ||
                       content.bottom < t || content.top > b);
    if (hit) {
      selected_[i] = 1;
      // Ctrl+marquee: keep mark; only move focus to the last hit.
      if (selection_anchor_ < 0) {
        selection_anchor_ = static_cast<int>(i);
      }
      selection_focus_ = static_cast<int>(i);
    }
  }
}

void FenceWindow::OpenSelectedItems() {
  if (SelectedPaths().empty()) {
    return;
  }
  // Shift+Enter: open externally (portal folders → Explorer, not drill-in).
  // Ctrl+Enter: new Explorer window for folders (same as Ctrl+dblclick).
  const bool external = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
  const bool ctrl_new =
      !external && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  for (size_t i = 0; i < selected_.size() && i < cells_.size(); ++i) {
    if (!selected_[i] || cells_[i].item.path.empty()) {
      continue;
    }
    if (ctrl_new) {
      ExploreShellPath(cells_[i].item.path);
    } else {
      OpenItem(static_cast<int>(i), external);
    }
  }
}

void FenceWindow::NavigateSelection(int dx, int dy, bool extend,
                                    bool focus_only) {
  if (cells_.empty()) {
    return;
  }
  const int cols = GridColumnCount();
  const int n = static_cast<int>(cells_.size());
  auto occupied = [&](int i) {
    return i >= 0 && i < n && !cells_[static_cast<size_t>(i)].item.path.empty();
  };
  // Shift-extend moves the focus end; plain arrows move from focus/anchor.
  int cur = selection_focus_;
  if (cur < 0 || cur >= n || !occupied(cur)) {
    cur = selection_anchor_;
  }
  if (cur < 0 || cur >= n || !occupied(cur)) {
    cur = -1;
    for (size_t i = 0; i < selected_.size() && i < cells_.size(); ++i) {
      if (selected_[i] && occupied(static_cast<int>(i))) {
        cur = static_cast<int>(i);
        break;
      }
    }
  }
  if (cur < 0) {
    // First occupied seat (sparse pin grids may start with empties).
    for (int i = 0; i < n; ++i) {
      if (occupied(i)) {
        if (focus_only) {
          selection_focus_ = i;
          if (selection_anchor_ < 0) {
            selection_anchor_ = i;
          }
          EnsureCellVisible(i);
          PresentLayered();
        } else {
          SelectOnly(i);
          EnsureCellVisible(i);
        }
        return;
      }
    }
    return;
  }
  // Step along the primary axis, skipping empty sparse seats (Explorer).
  const int step = dy * cols + dx;
  if (step == 0) {
    return;
  }
  int next = cur + step;
  while (next >= 0 && next < n && !occupied(next)) {
    next += step;
  }
  if (next < 0 || next >= n) {
    return;
  }
  if (focus_only) {
    // Explorer: Ctrl+Arrow moves focus without changing the selection set.
    selection_focus_ = next;
    EnsureCellVisible(next);
    PresentLayered();
    return;
  }
  if (extend) {
    if (selection_anchor_ < 0 || !occupied(selection_anchor_)) {
      selection_anchor_ = cur;
    }
    SelectRange(next);
  } else {
    SelectOnly(next);
  }
  EnsureCellVisible(next);
}

void FenceWindow::EnsureCellVisible(int index) {
  if (!hwnd_ || index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int header = S(kHeaderH0);
  const RECT& b = cells_[static_cast<size_t>(index)].bounds;
  bool moved = false;
  if (b.top < header) {
    scroll_y_ -= (header - b.top);
    moved = true;
  } else if (b.bottom > rc.bottom) {
    scroll_y_ += (b.bottom - rc.bottom);
    moved = true;
  }
  if (moved) {
    ClampScroll();
    LayoutCells();
    PresentLayered();
  }
}

void FenceWindow::TypeAheadFind(wchar_t ch) {
  if (!ch || all_items_.empty()) {
    return;
  }
  const DWORD now = GetTickCount();
  if (now - typeahead_tick_ > 1000) {
    typeahead_.clear();
  }
  typeahead_tick_ = now;
  typeahead_.push_back(ch);
  CharLowerBuffW(typeahead_.data() + (typeahead_.size() - 1), 1);
  // Type-to-find narrows the visible set (Fences quick filter) instead of only
  // moving the selection: with a 40-icon fence, jumping the anchor still left
  // the user hunting through the same wall of names.
  if (filter_edit_) {
    SetWindowTextW(filter_edit_, typeahead_.c_str());
    SendMessageW(filter_edit_, EM_SETSEL, typeahead_.size(),
                 typeahead_.size());
  }
  ApplyFilter(typeahead_);
  // No prefix match — restart from just this character (Explorer).
  if (typeahead_.size() > 1 && cells_.empty()) {
    typeahead_.assign(1, ch);
    CharLowerBuffW(typeahead_.data(), 1);
    if (filter_edit_) {
      SetWindowTextW(filter_edit_, typeahead_.c_str());
    }
    ApplyFilter(typeahead_);
  }
}

void FenceWindow::TypeAheadFindNext() {
  if (typeahead_.empty() || cells_.empty()) {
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
    if (cells_[i].item.path.empty()) {
      return false;
    }
    const std::wstring n = lower_name(cells_[i].item.name);
    return n.size() >= typeahead_.size() &&
           n.compare(0, typeahead_.size(), typeahead_) == 0;
  };
  int start = selection_anchor_ + 1;
  if (start < 0 || start > static_cast<int>(cells_.size())) {
    start = 0;
  }
  for (int pass = 0; pass < 2; ++pass) {
    const int from = (pass == 0) ? start : 0;
    const int to = (pass == 0) ? static_cast<int>(cells_.size()) : start;
    for (int i = from; i < to; ++i) {
      if (matches(static_cast<size_t>(i))) {
        SelectOnly(i);
        EnsureCellVisible(i);
        return;
      }
    }
  }
}

bool FenceWindow::TypeAheadBackspace() {
  if (typeahead_.empty()) {
    return false;
  }
  typeahead_.pop_back();
  typeahead_tick_ = GetTickCount();
  if (filter_edit_) {
    SetWindowTextW(filter_edit_, typeahead_.c_str());
    SendMessageW(filter_edit_, EM_SETSEL, typeahead_.size(),
                 typeahead_.size());
  }
  ApplyFilter(typeahead_);
  return true;
}

namespace {

std::wstring UniqueNewFolderPath(const std::wstring& parent) {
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

}  // namespace

void FenceWindow::CreateNewFolder() {
  if (rename_edit_) {
    return;
  }
  if (content_locked_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  const std::wstring parent =
      portal_path_.empty() ? DesktopDirectory() : PortalBrowsePath();
  const std::wstring path = UniqueNewFolderPath(parent);
  if (path.empty()) {
    return;
  }
  if (!CreateDirectoryW(path.c_str(), nullptr)) {
    return;
  }
  typeahead_.clear();
  if (portal_path_.empty()) {
    // Virtual fence: Desktop land → pin (Fences New / Ctrl+Shift+N).
    if (on_created_) {
      on_created_(this, {path});
    } else if (on_pasted_) {
      on_pasted_(this, {path}, /*cut=*/false, /*as_link=*/false);
    } else if (on_refresh_) {
      on_refresh_(this);
    }
  } else if (on_refresh_) {
    on_refresh_(this);
  }
  for (size_t i = 0; i < cells_.size(); ++i) {
    if (_wcsicmp(cells_[i].item.path.c_str(), path.c_str()) == 0) {
      SelectOnly(static_cast<int>(i));
      EnsureCellVisible(static_cast<int>(i));
      BeginInlineRename();
      return;
    }
  }
}

void FenceWindow::ShowSelectionContextMenu() {
  if (rename_edit_) {
    return;
  }
  int index = -1;
  if (selection_anchor_ >= 0 &&
      selection_anchor_ < static_cast<int>(cells_.size()) &&
      IsSelected(selection_anchor_)) {
    index = selection_anchor_;
  } else {
    for (size_t i = 0; i < cells_.size(); ++i) {
      if (IsSelected(static_cast<int>(i)) && !cells_[i].item.path.empty()) {
        index = static_cast<int>(i);
        break;
      }
    }
  }
  // Explorer: Apps / Shift+F10 with no selection → folder background menu.
  if (index < 0) {
    POINT pt{};
    GetCursorPos(&pt);
    ShowFenceMenu(pt);
    return;
  }
  POINT pt{};
  const RECT& b = cells_[static_cast<size_t>(index)].bounds;
  pt.x = (b.left + b.right) / 2;
  pt.y = (b.top + b.bottom) / 2;
  ClientToScreen(hwnd_, &pt);
  ShowIconMenu(index, pt);
}

void FenceWindow::HandleFenceHotkey(int vk, bool ctrl, bool shift) {
  if (rename_edit_) {
    return;
  }
  if (vk == VK_TAB) {
    // Keyboard activation landing (Tab/F6 rotation in fence_keys.cpp):
    // a collapsed fence expands so the selection is visible, then the
    // landing selects the first item exactly like Home.
    if (collapsed_) {
      SetCollapsed(false, /*persist=*/false);
    }
    vk = VK_HOME;
    shift = false;
  }
  if (vk == 'F' && ctrl && !shift) {
    BeginFilter();
    return;
  }
  if (vk == VK_ESCAPE) {
    // Explorer: Esc first clears typeahead/filter; then cancels drag/rubber; then selection.
    if (!typeahead_.empty() || FilterActive()) {
      typeahead_.clear();
      EndFilter();
      return;
    }
    // Esc cancels an in-flight window drag/resize and reverts to the
    // start seat (Explorer window-drag口径) instead of falling
    // through to ClearSelection while the gesture keeps running.
    if (resizing_) {
      resizing_ = false;
      resize_edge_ = Edge::None;
      last_resize_ms_ = 0;
      if (!collapsed_) {
        expanded_h_ = (std::max)(
            kFenceExpandedFloor,
            static_cast<int>(resize_start_rc_.bottom - resize_start_rc_.top));
      }
      SetOverlayScreenPos(
          hwnd_, resize_start_rc_.left, resize_start_rc_.top,
          resize_start_rc_.right - resize_start_rc_.left,
          collapsed_ ? S(kCollapsedH0)
                     : static_cast<int>(resize_start_rc_.bottom -
                                        resize_start_rc_.top),
          SWP_NOZORDER);
      LayoutCells();
      PresentLayered();
      if (GetCapture() == hwnd_) {
        ReleaseCaptureSelf();
      }
      return;
    }
    if (dragging_) {
      dragging_ = false;
      drag_moved_ = false;
      MoveOverlayScreen(hwnd_, drag_start_rc_.left, drag_start_rc_.top);
      PresentLayered();
      if (GetCapture() == hwnd_) {
        ReleaseCaptureSelf();
      }
      return;
    }
    if (rubber_) {
      rubber_ = false;
      rubber_additive_ = false;
      ReleaseCaptureSelf();
      PresentLayered();
      return;
    }
    if (icon_dragging_) {
      icon_dragging_ = false;
      drag_paths_.clear();
      drag_indices_.clear();
      drag_insert_ = -1;
      drag_left_ = false;
      last_manual_drag_present_ms_ = 0;
      if (GetCapture() == hwnd_) {
        ReleaseCaptureSelf();
      }
      PresentLayered();
      return;
    }
    ClearSelection();
    return;
  }
  if (vk == VK_BACK || vk == VK_BROWSER_BACK) {
    // Explorer: Backspace first edits typeahead; else portal goes up.
    if (vk == VK_BACK && TypeAheadBackspace()) {
      return;
    }
    // Fences portal: Backspace / mouse-back → up one folder level.
    if (PortalGoUp()) {
      typeahead_.clear();
      if (on_refresh_) {
        on_refresh_(this);
      }
    }
    return;
  }
  if (vk == VK_F3) {
    // Explorer: F3 → next typeahead match (same prefix).
    typeahead_tick_ = GetTickCount();
    TypeAheadFindNext();
    return;
  }
  // Explorer: Alt+↑ / Alt+← → up one folder (portal; do not steal plain arrows).
  if ((vk == VK_UP || vk == VK_LEFT) &&
      (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 && !ctrl && !shift) {
    if (PortalGoUp()) {
      typeahead_.clear();
      if (on_refresh_) {
        on_refresh_(this);
      }
    }
    return;
  }
  // Explorer / browser: Alt+→ / BrowserForward → portal forward history.
  if ((vk == VK_RIGHT || vk == VK_BROWSER_FORWARD) &&
      ((vk == VK_BROWSER_FORWARD) ||
       ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0 && !ctrl && !shift))) {
    if (PortalGoForward()) {
      typeahead_.clear();
      if (on_refresh_) {
        on_refresh_(this);
      }
    }
    return;
  }
  // Explorer / Fences: Ctrl+/- → icon zoom (same 15pp steps as wheel).
  if (ctrl && !shift &&
      (vk == VK_OEM_PLUS || vk == VK_ADD || vk == VK_OEM_MINUS ||
       vk == VK_SUBTRACT)) {
    typeahead_.clear();
    const int delta =
        (vk == VK_OEM_MINUS || vk == VK_SUBTRACT) ? -15 : 15;
    SetIconZoom(icon_zoom_percent_ + delta);
    return;
  }
  // Explorer: Ctrl+0 / Ctrl+NumPad0 → reset icon zoom to 100%.
  if (ctrl && !shift && (vk == '0' || vk == VK_NUMPAD0)) {
    typeahead_.clear();
    SetIconZoom(100);
    return;
  }
  if (vk == VK_RETURN) {
    // Explorer / Fences: Alt+Enter → Properties; Ctrl+Enter → new window;
    // Shift+Enter → open externally (portal skips drill-in); Enter → open.
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
      typeahead_.clear();
      const auto paths = SelectedPaths();
      if (!paths.empty()) {
        ShowShellPathsProperties(hwnd_, paths);
      }
      return;
    }
    typeahead_.clear();
    OpenSelectedItems();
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
    // Explorer / Fences: F5 refreshes the fence contents.
    typeahead_.clear();
    if (on_refresh_) {
      on_refresh_(this);
    }
    return;
  }
  if (vk == VK_SPACE) {
    // Plain Space selects focused/hovered. Ctrl+Space is Peek (default chord) —
    // fence_keys lets it pass through; do not steal here either.
    if (ctrl) {
      return;
    }
    typeahead_.clear();
    // Prefer keyboard focus (Ctrl+Arrow), then hover, then anchor.
    int idx = selection_focus_;
    if (idx < 0 || idx >= static_cast<int>(cells_.size()) ||
        cells_[static_cast<size_t>(idx)].item.path.empty()) {
      idx = tip_index_;
    }
    if (idx < 0 || idx >= static_cast<int>(cells_.size())) {
      idx = selection_anchor_;
    }
    if (idx < 0 || idx >= static_cast<int>(cells_.size())) {
      for (size_t i = 0; i < selected_.size() && i < cells_.size(); ++i) {
        if (selected_[i]) {
          idx = static_cast<int>(i);
          break;
        }
      }
    }
    if (idx < 0 || idx >= static_cast<int>(cells_.size())) {
      return;
    }
    SelectOnly(idx);
    return;
  }
  if (ctrl && shift && vk == 'C') {
    // Explorer: Ctrl+Shift+C → copy path(s) as text.
    typeahead_.clear();
    CopySelectionPathsAsText();
    return;
  }
  if ((ctrl && vk == 'C') || (ctrl && !shift && vk == VK_INSERT)) {
    // Explorer: Ctrl+C / Ctrl+Insert → copy.
    typeahead_.clear();
    CopySelection();
    return;
  }
  if (ctrl && vk == 'X') {
    typeahead_.clear();
    CutSelection();
    return;
  }
  if ((ctrl && vk == 'V') || (shift && vk == VK_INSERT)) {
    // Explorer: Ctrl+V / Shift+Insert → paste; +Ctrl → 粘贴快捷方式.
    typeahead_.clear();
    PasteClipboardFiles(/*as_link=*/ctrl && shift);
    return;
  }
  if (ctrl && vk == 'A') {
    SelectAll();
    return;
  }
  if (ctrl && shift && vk == 'N') {
    // Explorer / Fences: Ctrl+Shift+N → new folder (virtual pin or portal cwd).
    CreateNewFolder();
    return;
  }
  if (ctrl && !shift && vk == 'Z') {
    // Explorer: Ctrl+Z undoes in the active folder (portal cwd vs Desktop).
    const std::wstring folder =
        portal_path_.empty() ? DesktopDirectory() : PortalBrowsePath();
    if (!folder.empty()) {
      InvokeShellFolderVerb(hwnd_, folder, L"undo");
    }
    if (portal_path_.empty() && on_undo_) {
      on_undo_();
    } else if (!portal_path_.empty() && on_refresh_) {
      on_refresh_(this);
    }
    return;
  }
  if (ctrl && !shift && vk == 'Y') {
    // Explorer: Ctrl+Y redo in the active folder.
    const std::wstring folder =
        portal_path_.empty() ? DesktopDirectory() : PortalBrowsePath();
    if (!folder.empty()) {
      InvokeShellFolderVerb(hwnd_, folder, L"redo");
    }
    if (on_refresh_) {
      on_refresh_(this);
    }
    return;
  }
  if (vk == VK_APPS || (shift && !ctrl && vk == VK_F10)) {
    ShowSelectionContextMenu();
    return;
  }
  if (vk == VK_HOME) {
    typeahead_.clear();
    if (cells_.empty()) {
      return;
    }
    int first = -1;
    for (int i = 0; i < static_cast<int>(cells_.size()); ++i) {
      if (!cells_[static_cast<size_t>(i)].item.path.empty()) {
        first = i;
        break;
      }
    }
    if (first < 0) {
      return;
    }
    if (shift) {
      if (selection_anchor_ < 0) {
        selection_anchor_ = first;
      }
      SelectRange(first);
    } else {
      SelectOnly(first);
    }
    EnsureCellVisible(first);
    return;
  }
  if (vk == VK_END) {
    typeahead_.clear();
    if (cells_.empty()) {
      return;
    }
    int last = -1;
    for (int i = static_cast<int>(cells_.size()) - 1; i >= 0; --i) {
      if (!cells_[static_cast<size_t>(i)].item.path.empty()) {
        last = i;
        break;
      }
    }
    if (last < 0) {
      return;
    }
    if (shift) {
      if (selection_anchor_ < 0) {
        selection_anchor_ = last;
      }
      SelectRange(last);
    } else {
      SelectOnly(last);
    }
    EnsureCellVisible(last);
    return;
  }
  if (vk == VK_PRIOR || vk == VK_NEXT) {
    // Explorer / Fences: Page Up/Down moves by roughly one viewport of rows.
    typeahead_.clear();
    if (cells_.empty() || !hwnd_) {
      return;
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int header = S(kHeaderH0);
    const int view_h = (std::max)(1, static_cast<int>(rc.bottom) - header);
    int cell_h = 48;
    if (!grid_row_heights_.empty()) {
      // Rows vary (1-line vs 2-line captions); page by the average row.
      int sum = 0;
      for (int h : grid_row_heights_) {
        sum += h;
      }
      cell_h = (std::max)(
          1, sum / static_cast<int>(grid_row_heights_.size()));
    } else if (!cells_.empty()) {
      const RECT& b = cells_[0].bounds;
      cell_h = (std::max)(1, static_cast<int>(b.bottom - b.top));
    }
    const int rows = (std::max)(1, view_h / cell_h);
    NavigateSelection(0, vk == VK_PRIOR ? -rows : rows, shift);
    return;
  }
  if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
    typeahead_.clear();
    // Explorer: Ctrl+Arrow moves focus only; Shift extends; plain selects.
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

FenceWindow::Edge FenceWindow::HitTestEdge(int x, int y) const {
  if (position_locked_) {
    return Edge::None;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int header = S(kHeaderH0);
  // Title bar hosts lock / collapse / delete — never treat L/R as resize there
  // (otherwise the right-edge strip steals button clicks).
  if (y < header) {
    if (!collapsed_ && y <= kEdge) {
      return Edge::Top;
    }
    return Edge::None;
  }
  int e = 0;
  if (x <= kEdge) {
    e |= static_cast<int>(Edge::Left);
  }
  if (x >= rc.right - kEdge) {
    e |= static_cast<int>(Edge::Right);
  }
  // Collapsed: only horizontal resize (keep chrome height fixed).
  if (!collapsed_) {
    if (y <= kEdge) {
      e |= static_cast<int>(Edge::Top);
    }
    if (y >= rc.bottom - kEdge) {
      e |= static_cast<int>(Edge::Bottom);
    }
  }
  return static_cast<Edge>(e);
}

bool FenceWindow::IsSystemFence() const {
  return id_.rfind("system_", 0) == 0;
}

int FenceWindow::OrnamentBoxPx(int client_w) const {
  if (!show_title_ || ornament_ == FenceOrnament::kNone) {
    return 0;
  }
  // Narrow rules are in logical (96dpi) px: <200 hidden, <260 shrunk.
  const int logical_w = dpi_ > 0 ? MulDiv(client_w, 96, dpi_) : client_w;
  if (logical_w < 200) {
    return 0;
  }
  const int box = logical_w < 260 ? 22 : ornament_size_;
  return S(box);
}

int FenceWindow::TitleTextLeftPx(int client_w,
                                 const RECT& portal_up_rc) const {
  const int base =
      (portal_up_rc.right > portal_up_rc.left) ? portal_up_rc.right + S(4)
                                               : S(14);
  const int box = OrnamentBoxPx(client_w);
  if (box <= 0) {
    // Ornament hidden (narrow fence / title off): plain 22px title inset,
    // unless the portal button already pushed past it.
    return (std::max)(base, S(22));
  }
  return base + box + S(8);
}

void FenceWindow::HeaderBtnRects(RECT* collapse, RECT* lock, RECT* dissolve,
                                RECT* portal_up) const {
  if (collapse) {
    *collapse = {};
  }
  if (lock) {
    *lock = {};
  }
  if (dissolve) {
    *dissolve = {};
  }
  if (portal_up) {
    *portal_up = {};
  }
  if (!hwnd_) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const int header = S(kHeaderH0);
  const int btn = S(22);
  const int gap = S(2);
  int right = rc.right - 2;
  auto place = [&](RECT* out, bool enabled) {
    if (!out || !enabled) {
      return;
    }
    out->right = right;
    out->left = right - btn;
    out->top = 2;
    out->bottom = header - 2;
    right = out->left - gap;
  };
  // Right → left: collapse, lock, dissolve (delete).
  place(collapse, collapsible_);
  place(lock, true);
  place(dissolve, !IsSystemFence());
  // Fences Folder Portal: up chevron on the left when drilled below root.
  if (portal_up && PortalCanGoUp()) {
    portal_up->left = 2;
    portal_up->right = 2 + btn;
    portal_up->top = 2;
    portal_up->bottom = header - 2;
  }
}

FenceWindow::HeaderBtn FenceWindow::HitTestHeaderBtn(int x, int y) const {
  RECT collapse{}, lock{}, dissolve{}, portal_up{};
  HeaderBtnRects(&collapse, &lock, &dissolve, &portal_up);
  auto hit = [&](const RECT& r) {
    return r.right > r.left && x >= r.left && x < r.right && y >= r.top &&
           y < r.bottom;
  };
  if (hit(portal_up)) {
    return HeaderBtn::PortalUp;
  }
  if (hit(collapse)) {
    return HeaderBtn::Collapse;
  }
  if (hit(lock)) {
    return HeaderBtn::Lock;
  }
  if (hit(dissolve)) {
    return HeaderBtn::Dissolve;
  }
  return HeaderBtn::None;
}

void FenceWindow::ActivateHeaderBtn(HeaderBtn btn) {
  if (btn == HeaderBtn::Collapse) {
    ToggleCollapsed();
  } else if (btn == HeaderBtn::Lock) {
    // This button owns position lock only; content lock is the separate
    // accent dot on the button + its own checked menu item (audit #37).
    // Name it in the toast so the click never reads as a generic "lock".
    SetPositionLocked(!position_locked_);
    ShowToast(Tr(position_locked_ ? "fence_pos_locked" : "fence_pos_unlocked"));
  } else if (btn == HeaderBtn::Dissolve) {
    // Defer: the callback destroys this FenceWindow synchronously. Calling it
    // from WM_LBUTTONUP left the handler touching freed `this` afterwards.
    if (on_dissolve_ && hwnd_) {
      PostMessageW(hwnd_, WM_APP + 61, 0, 0);
    }
  } else if (btn == HeaderBtn::PortalUp) {
    // Shift+上一级 → 门户根 (Fences Folder Portal).
    const bool to_root = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool moved = to_root ? PortalGoRoot() : PortalGoUp();
    if (moved && on_refresh_) {
      on_refresh_(this);
    }
  }
}

void FenceWindow::ResetPortalBrowseChrome() {
  // Explorer: entering a folder clears selection / typeahead and scrolls top.
  CloseFilterEdit();
  filter_text_.clear();
  typeahead_.clear();
  scroll_y_ = 0;
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  } else {
    std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  }
  selection_anchor_ = -1;
  selection_focus_ = -1;
}

void FenceWindow::OpenItem(int index, bool external) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  const std::wstring& path = cells_[static_cast<size_t>(index)].item.path;
  if (path.empty()) {
    return;
  }
  // Explorer: Ctrl+dblclick folder → new Explorer window (even in portal).
  const bool ctrl_new =
      (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  if (ctrl_new && !external) {
    ExploreShellPath(path);
    return;
  }
  // Fences Folder Portal: double-click / Enter drills in; Shift+Enter opens
  // Explorer (external) like Explorer's open-in-new-window habit.
  if (!external && !portal_path_.empty()) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES &&
        (attr & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
      if (NavigatePortalInto(path)) {
        if (on_refresh_) {
          on_refresh_(this);
        }
        return;
      }
    }
  }
  OpenShellPath(path);
}

void FenceWindow::RevealItem(int index) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  const std::wstring& path = cells_[static_cast<size_t>(index)].item.path;
  if (path.empty()) {
    return;
  }
  const std::wstring arg = L"/select,\"" + path + L"\"";
  ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr,
                SW_SHOWNORMAL);
}

void FenceWindow::BeginIconDrag(int index) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  if (content_locked_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  if (cells_[static_cast<size_t>(index)].item.path.empty()) {
    return;
  }
  // Portal fences mirror a real folder: keep the OLE file drag (physical move/
  // copy out). Plain fences pin virtual items → manual in-app drag (reorder /
  // drag-out unpin), matching Python's virtual semantics.
  if (!portal_path_.empty()) {
    std::vector<std::wstring> paths;
    if (IsSelected(index)) {
      paths = SelectedPaths();
    }
    if (paths.empty()) {
      paths.push_back(cells_[static_cast<size_t>(index)].item.path);
    }
    icon_press_ = false;
    icon_press_index_ = -1;
    ReleaseCaptureSelf();
    const auto alive = alive_;
    ShellDoDragFiles(paths);
    if (!*alive) {
      return;
    }
    if (on_drag_done_) {
      on_drag_done_(this);
    }
    return;
  }
  StartManualIconDrag(index);
}

void FenceWindow::StartManualIconDrag(int index) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  if (content_locked_) {
    return;
  }
  icon_press_ = false;
  icon_press_index_ = -1;
  drag_paths_.clear();
  drag_indices_.clear();
  if (IsSelected(index)) {
    for (size_t i = 0; i < selected_.size() && i < cells_.size(); ++i) {
      if (selected_[i]) {
        drag_indices_.push_back(static_cast<int>(i));
        drag_paths_.push_back(cells_[i].item.path);
      }
    }
  }
  if (drag_indices_.empty()) {
    drag_indices_.push_back(index);
    drag_paths_.push_back(cells_[static_cast<size_t>(index)].item.path);
  }
  icon_dragging_ = true;
  drag_insert_ = -1;
  drag_left_ = false;
  drag_pt_ = {};
  last_manual_drag_present_ms_ = 0;
  {
    POINT cur{};
    if (GetCursorPos(&cur) && ScreenToClient(hwnd_, &cur)) {
      drag_pt_ = cur;
    }
  }
  SetCapture(hwnd_);
  UpdateHoverTip(-1);
  LogLine(L"[fence] manual drag start: %d items from %s",
          static_cast<int>(drag_paths_.size()), title_.c_str());
  PresentLayered();
  last_manual_drag_present_ms_ = GetTickCount();
}

void FenceWindow::UpdateManualIconDrag(int x, int y) {
  if (!icon_dragging_) {
    return;
  }
  const int prev_insert = drag_insert_;
  const bool prev_left = drag_left_;
  drag_pt_ = {x, y};
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const bool outside = x < 0 || y < 0 || x >= rc.right || y >= rc.bottom;
  if (outside && !drag_left_) {
    // P1-13: pointer left the fence mid-drag → hand off to the OLE pin-transfer
    // drag (cross-fence transfer / Explorer / Recycle Bin / desktop).
    drag_left_ = true;
    icon_dragging_ = false;
    std::vector<std::wstring> paths = std::move(drag_paths_);
    drag_paths_.clear();
    drag_indices_.clear();
    drag_insert_ = -1;
    last_manual_drag_present_ms_ = 0;
    ReleaseCaptureSelf();
    PresentLayered();
    CommitDragOutPins(std::move(paths));
    return;
  }
  drag_left_ = outside;
  // Explorer/Fences: dragging an icon to the top/bottom edge scrolls the fence
  // so it can be dropped at a seat outside the current viewport. The marquee
  // path already did this; icon drags could not reach a scrolled-out seat.
  bool scrolled = false;
  if (!outside) {
    const int header = S(kHeaderH0);
    const int margin = S(28);
    const bool at_edge = y < header + margin || y > rc.bottom - margin;
    // Keep a ticker running while parked on the edge: a mouse that stops
    // moving must still keep scrolling, as it does in Explorer.
    if (at_edge) {
      SetTimer(hwnd_, kTimerDragScroll, 60, nullptr);
    } else {
      KillTimer(hwnd_, kTimerDragScroll);
    }
    scrolled = ScrollIfAtDragEdge(x, y);
  } else {
    KillTimer(hwnd_, kTimerDragScroll);
  }
  drag_insert_ = outside ? -1 : InsertIndexAt(x, y);
  const bool structural =
      drag_insert_ != prev_insert || drag_left_ != prev_left;
  const DWORD now = GetTickCount();
  if (structural || scrolled || last_manual_drag_present_ms_ == 0 ||
      now - last_manual_drag_present_ms_ >= 33u) {
    PresentLayered();
    last_manual_drag_present_ms_ = now;
  }
}

bool FenceWindow::ScrollIfAtDragEdge(int x, int y) {
  if (!icon_dragging_) {
    return false;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  if (x < 0 || y < 0 || x >= rc.right || y >= rc.bottom) {
    return false;
  }
  const int header = S(kHeaderH0);
  const int margin = S(28);
  const int step = S(24);
  const int old_scroll = scroll_y_;
  if (y < header + margin) {
    scroll_y_ -= step;
  } else if (y > rc.bottom - margin) {
    scroll_y_ += step;
  }
  if (scroll_y_ == old_scroll) {
    return false;
  }
  ClampScroll();
  // Cells move with the viewport; the drag cursor is fixed, so the insert
  // seat is recomputed by the caller against the new bounds.
  LayoutCells();
  return true;
}

void FenceWindow::FinishManualIconDrag(int x, int y) {
  if (!icon_dragging_) {
    return;
  }
  KillTimer(hwnd_, kTimerDragScroll);
  icon_dragging_ = false;
  last_manual_drag_present_ms_ = 0;
  ReleaseCaptureSelf();
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  const bool outside =
      x < 0 || y < 0 || x >= rc.right || y >= rc.bottom;
  if (outside) {
    // P1-13: hand off to OLE pin-transfer (cross-fence / Explorer / apps).
    std::vector<std::wstring> paths = std::move(drag_paths_);
    drag_paths_.clear();
    drag_indices_.clear();
    drag_insert_ = -1;
    drag_left_ = false;
    PresentLayered();
    CommitDragOutPins(std::move(paths));
    return;
  }
  if (y >= S(kHeaderH0)) {
    // Dropped onto the Recycle Bin icon → recycle (delete) instead of reorder.
    if (IsRecycleBinIconAt(x, y)) {
      std::vector<std::wstring> paths = std::move(drag_paths_);
      drag_paths_.clear();
      drag_indices_.clear();
      drag_insert_ = -1;
      drag_left_ = false;
      PresentLayered();
      RecycleDroppedPaths(std::move(paths));
      return;
    }
    // Drop onto a folder icon → import into that folder (Explorer).
    // Self-only (drag folder onto itself) → fall through to reorder.
    const std::wstring folder = DirectoryIconAt(x, y);
    if (!folder.empty()) {
      std::vector<std::wstring> to_import;
      to_import.reserve(drag_paths_.size());
      for (const auto& p : drag_paths_) {
        if (p.empty() || _wcsicmp(p.c_str(), folder.c_str()) == 0) {
          continue;
        }
        if (IsStrictPathPrefix(p, folder)) {
          continue;  // folder→own child
        }
        to_import.push_back(p);
      }
      if (!to_import.empty()) {
        DWORD effect = DROPEFFECT_MOVE;
        if (WantDropLinkEffect()) {
          effect = DROPEFFECT_LINK;
        } else if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
                   (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
          effect = DROPEFFECT_COPY;
        }
        drag_paths_.clear();
        drag_indices_.clear();
        drag_insert_ = -1;
        drag_left_ = false;
        PresentLayered();
        ImportPathsIntoDirectory(to_import, folder, effect);
        return;
      }
    }
    const int at = InsertIndexAt(x, y);
    // Explorer: Ctrl+drag within view → copy; Alt / Ctrl+Shift → .lnk.
    // Portal lands in browse cwd; virtual lands on Desktop then pins at seat.
    const bool want_link = WantDropLinkEffect();
    const bool want_copy =
        !want_link && (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
        (GetKeyState(VK_SHIFT) & 0x8000) == 0;
    if ((want_link || want_copy) && !drag_paths_.empty()) {
      std::vector<std::wstring> paths = std::move(drag_paths_);
      drag_paths_.clear();
      drag_indices_.clear();
      drag_insert_ = -1;
      drag_left_ = false;
      PresentLayered();
      const std::wstring dest_dir =
          portal_path_.empty() ? DesktopDirectory() : PortalBrowsePath();
      if (dest_dir.empty()) {
        return;
      }
      std::vector<std::wstring> landed;
      landed.reserve(paths.size());
      for (const auto& src : paths) {
        if (src.empty()) {
          continue;
        }
        std::wstring dest;
        const bool ok =
            want_link
                ? CreateShortcutIntoDir(hwnd_, src, dest_dir, &dest)
                : MoveOrCopyFileIntoDir(hwnd_, src, dest_dir, /*move=*/false,
                                        &dest);
        if (ok && !dest.empty()) {
          landed.push_back(dest);
        }
      }
      if (landed.empty()) {
        ShowToast(want_link ? L"无法创建快捷方式" : L"无法复制");
        return;
      }
      if (portal_path_.empty()) {
        SetSortBy("manual");
        InsertPinOrder(landed, at);
        if (on_created_) {
          on_created_(this, landed);
        } else if (on_refresh_) {
          on_refresh_(this);
        }
      } else if (on_refresh_) {
        on_refresh_(this);
      }
      ShowToast((want_link ? L"已创建快捷方式 " : L"已复制 ") +
                std::to_wstring(landed.size()) + L" 项");
      return;
    }
    CommitReorder(at);
  }
  drag_paths_.clear();
  drag_indices_.clear();
  drag_insert_ = -1;
  drag_left_ = false;
  PresentLayered();
}

bool FenceWindow::IsRecycleBinIconAt(int x, int y) const {
  const int over = HitTestIcon(x, y);
  if (over < 0 || over >= static_cast<int>(cells_.size())) {
    return false;
  }
  const std::wstring& path = cells_[static_cast<size_t>(over)].item.path;
  if (path.empty()) {
    return false;
  }
  static std::wstring s_last_path;
  static ULONGLONG s_last_tick = 0;
  static bool s_last_recycle = false;
  const ULONGLONG now = GetTickCount64();
  if (s_last_path == path && now - s_last_tick < 1500) {
    return s_last_recycle;
  }
  s_last_path = path;
  s_last_tick = now;
  const std::wstring clsid = GetLnkNamespaceClsid(path);
  s_last_recycle = (clsid == L"{645FF040-5081-101B-9F08-00AA002F954E}");
  return s_last_recycle;
}

std::wstring FenceWindow::DirectoryIconAt(int x, int y) const {
  if (IsRecycleBinIconAt(x, y)) {
    return L"";
  }
  const int over = HitTestIcon(x, y);
  if (over < 0 || over >= static_cast<int>(cells_.size())) {
    return L"";
  }
  const std::wstring& path = cells_[static_cast<size_t>(over)].item.path;
  if (path.empty()) {
    return L"";
  }
  static std::wstring s_last_dir_path;
  static ULONGLONG s_last_dir_tick = 0;
  static bool s_last_is_dir = false;
  const ULONGLONG now = GetTickCount64();
  if (s_last_dir_path == path && now - s_last_dir_tick < 1500) {
    return s_last_is_dir ? path : L"";
  }
  s_last_dir_path = path;
  s_last_dir_tick = now;
  const DWORD attr = GetFileAttributesW(path.c_str());
  s_last_is_dir =
      (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
  return s_last_is_dir ? path : L"";
}

DWORD FenceWindow::ImportPathsIntoDirectory(
    const std::vector<std::wstring>& paths, const std::wstring& dest_dir,
    DWORD proposed) {
  if (paths.empty() || dest_dir.empty()) {
    return DROPEFFECT_NONE;
  }
  const bool want_link =
      (proposed & DROPEFFECT_LINK) != 0 || WantDropLinkEffect();
  const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  int ok = 0;
  int moved = 0;
  std::vector<std::wstring> moved_paths;
  moved_paths.reserve(paths.size());
  for (const auto& src : paths) {
    if (src.empty()) {
      continue;
    }
    // Don't import a folder into itself or into its own descendant.
    if (_wcsicmp(src.c_str(), dest_dir.c_str()) == 0 ||
        IsStrictPathPrefix(src, dest_dir)) {
      continue;
    }
    std::wstring dest;
    if (want_link) {
      if (CreateShortcutIntoDir(hwnd_, src, dest_dir, &dest) && !dest.empty()) {
        ++ok;
      }
      continue;
    }
    // Explorer: Ctrl=COPY, Shift=MOVE, else same-volume MOVE / cross COPY.
    bool move = SameVolume(src, dest_dir);
    if (ctrl && !shift) {
      move = false;
    } else if (shift && !ctrl) {
      move = true;
    } else if ((proposed & DROPEFFECT_MOVE) != 0 &&
               (proposed & DROPEFFECT_COPY) == 0) {
      move = true;
    } else if ((proposed & DROPEFFECT_COPY) != 0 &&
               (proposed & DROPEFFECT_MOVE) == 0) {
      move = false;
    }
    if (MoveOrCopyFileIntoDir(hwnd_, src, dest_dir, move, &dest) &&
        !dest.empty()) {
      ++ok;
      if (move) {
        ++moved;
        moved_paths.push_back(src);
      }
    }
  }
  if (ok <= 0) {
    return DROPEFFECT_NONE;
  }
  // File left the Desktop/fence seat — drop pin immediately (no sticky ghost).
  if (!moved_paths.empty()) {
    if (on_unpin_many_) {
      on_unpin_many_(this, moved_paths, nullptr);
    } else {
      for (const auto& p : moved_paths) {
        if (on_unpin_) {
          on_unpin_(this, p, nullptr);
        }
      }
    }
  }
  if (on_refresh_) {
    on_refresh_(this);
  } else if (on_drag_done_) {
    on_drag_done_(this);
  }
  if (want_link) {
    ShowToast(L"已创建快捷方式 " + std::to_wstring(ok) + L" 项");
    return DROPEFFECT_LINK;
  }
  ShowToast(L"已放入文件夹 " + std::to_wstring(ok) + L" 项");
  return (moved == ok) ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
}

bool FenceWindow::RecycleDroppedPaths(std::vector<std::wstring> paths) {
  if (paths.empty()) {
    return false;
  }
  const bool ok = RecycleShellPaths(hwnd_, paths) == IconFsResult::Ok;
  std::vector<std::wstring> removed;
  for (const auto& p : paths) {
    if (ok || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
      removed.push_back(p);
    }
  }
  if (!removed.empty()) {
    // Drop may include paths not pinned here (desktop float / other fence);
    // on_unpin_ ClearPins globally and RemovePinOrder is a no-op when absent.
    RemovePinOrder(removed);
    for (const auto& p : removed) {
      if (on_unpin_) {
        // File is gone — no float seat.
        on_unpin_(this, p, nullptr);
      }
    }
  }
  if (on_pin_drag_end_) {
    on_pin_drag_end_(this);
  }
  if (on_drag_done_) {
    on_drag_done_(this);
  }
  return ok;
}

int FenceWindow::InsertIndexAt(int x, int y) const {
  if (cells_.empty()) {
    return 0;
  }
  // Map to the nearest cell midpoint: before/after by grid axis (Python
  // _insert_index_at uses the cell midpoint along the dominant axis).
  for (size_t i = 0; i < cells_.size(); ++i) {
    const RECT& b = cells_[i].bounds;
    if (x >= b.left && x < b.right && y >= b.top && y < b.bottom) {
      if (view_mode_ == "list") {
        return static_cast<int>(i) +
               (y >= (b.top + b.bottom) / 2 ? 1 : 0);
      }
      return static_cast<int>(i) +
             (x >= (b.left + b.right) / 2 ? 1 : 0);
    }
  }
  // Empty gutter: nearest cell edge (prefer same row in grid).
  int best = static_cast<int>(cells_.size());
  long long best_d = LLONG_MAX;
  for (size_t i = 0; i < cells_.size(); ++i) {
    const RECT& b = cells_[i].bounds;
    const int anchors_x[2] = {b.left, b.right};
    const int anchor_iy[2] = {static_cast<int>(i), static_cast<int>(i) + 1};
    for (int k = 0; k < 2; ++k) {
      const long long dx = static_cast<long long>(x - anchors_x[k]);
      const long long dy = static_cast<long long>(y - ((b.top + b.bottom) / 2));
      const long long d = (view_mode_ == "list") ? dy * dy + dx * dx * 9
                                                  : dx * dx + dy * dy * 9;
      if (d < best_d) {
        best_d = d;
        best = anchor_iy[k];
      }
    }
  }
  return best;
}

void FenceWindow::CommitReorder(int insert_index) {
  if (FilterActive() || drag_indices_.empty() || cells_.empty()) {
    return;
  }
  // Extract dragged cells (in index order), remove them, then re-insert as a
  // contiguous block at the adjusted position.
  std::vector<Cell> dragged;
  dragged.reserve(drag_indices_.size());
  for (int idx : drag_indices_) {
    if (idx >= 0 && idx < static_cast<int>(cells_.size())) {
      dragged.push_back(std::move(cells_[static_cast<size_t>(idx)]));
    }
  }
  if (dragged.empty()) {
    return;
  }
  // Remove in descending order to keep indices valid.
  std::vector<int> sorted = drag_indices_;
  std::sort(sorted.begin(), sorted.end(), std::greater<int>());
  for (int idx : sorted) {
    if (idx >= 0 && idx < static_cast<int>(cells_.size())) {
      cells_.erase(cells_.begin() + idx);
    }
  }
  // Adjust insert position for the removed block (all before insert shift it).
  int at = insert_index;
  for (int idx : sorted) {
    if (idx < at) {
      --at;
    }
  }
  at = (std::min)(at, static_cast<int>(cells_.size()));
  at = (std::max)(0, at);
  cells_.insert(cells_.begin() + at, std::make_move_iterator(dragged.begin()),
                std::make_move_iterator(dragged.end()));
  selected_.assign(cells_.size(), 0);
  selection_anchor_ = -1;
  selection_focus_ = -1;
  sort_by_ = "manual";  // manual order now reflects the new arrangement
  LayoutCells();
  if (on_moved_) {
    on_moved_(this);  // persist sort_by=manual (pin order needs app-side storage)
  }
  if (on_reorder_) {
    std::vector<std::wstring> order;
    order.reserve(cells_.size());
    for (const auto& c : cells_) {
      order.push_back(c.item.path);
    }
    on_reorder_(this, order);
  }
  LogLine(L"[fence] reorder committed: %d items -> insert %d",
          static_cast<int>(dragged.size()), at);
}

void FenceWindow::CommitDragOutPins(std::vector<std::wstring> paths) {
  // P1-13 / Fences-class: only unpin when the pin truly left the fence —
  // desktop/public release, or OLE MOVE (Recycle / move-to-folder). Sharing
  // to WeChat (COPY) or Esc cancel must keep the pin (old code unpinned on
  // every non-fence drop → icons reappeared on the desktop).
  PinDragResult result = PinDragResult::KeptInFence;
  const auto alive = alive_;
  if (!paths.empty()) {
    result = ShellDoDragPins(paths, Widen(id_));
    if (!*alive) {
      return;
    }
    LogLine(L"[fence] drag-out done paths=%d result=%d",
            static_cast<int>(paths.size()), static_cast<int>(result));
    if (result == PinDragResult::Unpinned) {
      RemovePinOrder(paths);
      POINT drop{};
      GetCursorPos(&drop);
      // Fences-class: cascade from the drop seat — same POINT for every path
      // used to clamp into one left-edge stack after multi-unpin.
      if (on_unpin_many_) {
        on_unpin_many_(this, paths, &drop);
      } else if (on_unpin_) {
        for (const auto& p : paths) {
          on_unpin_(this, p, &drop);
        }
      }
    }
  }
  if (on_pin_drag_end_) {
    on_pin_drag_end_(this);
  }
  if (on_drag_done_) {
    on_drag_done_(this);
  }
  // KeptInFence only: OLE can leave a blank ULW while cells remain, and
  // SetItems same_seats skips Present. Skip after Unpinned — on_drag_done
  // already refreshed membership; an extra blit flashed the fence.
  if (result == PinDragResult::KeptInFence && hwnd_ &&
      IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  }
}

void FenceWindow::RenameItem(int index) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  // Fences / Explorer: context Rename → inline label EDIT (dialog only if
  // BeginInlineRename cannot start — e.g. multi-select / missing cell).
  SelectOnly(index);
  BeginInlineRename();
}

void FenceWindow::ShowItemProperties(int index) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  ShowShellPathProperties(hwnd_, cells_[static_cast<size_t>(index)].item.path);
}

void FenceWindow::ClearSelection() {
  // AIGC START
  // Blank-desktop clicks clear every fence; skip Present when nothing was
  // selected — otherwise each click re-blits layered chrome (visible flash).
  bool any = false;
  for (char c : selected_) {
    if (c) {
      any = true;
      break;
    }
  }
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  } else {
    std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  }
  selection_anchor_ = -1;
  selection_focus_ = -1;
  if (any && hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  }
  // AIGC END
}

void FenceWindow::SelectOnly(int index) {
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  }
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  selection_anchor_ = -1;
  selection_focus_ = -1;
  if (index >= 0 && index < static_cast<int>(selected_.size()) &&
      index < static_cast<int>(cells_.size()) &&
      !cells_[static_cast<size_t>(index)].item.path.empty()) {
    selected_[static_cast<size_t>(index)] = 1;
    selection_anchor_ = index;
    selection_focus_ = index;
  }
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    PresentLayered();
  } else {
    layer_dirty_ = true;
  }
}

void FenceWindow::ToggleSelected(int index) {
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  }
  if (index < 0 || index >= static_cast<int>(selected_.size()) ||
      index >= static_cast<int>(cells_.size()) ||
      cells_[static_cast<size_t>(index)].item.path.empty()) {
    return;
  }
  selected_[static_cast<size_t>(index)] =
      selected_[static_cast<size_t>(index)] ? 0 : 1;
  // Ctrl+click: move focus only; keep selection mark for later Shift-extend.
  selection_focus_ = index;
  if (selection_anchor_ < 0) {
    selection_anchor_ = index;
  }
  if (hwnd_) {
    PresentLayered();
  }
}

void FenceWindow::SelectRange(int index) {
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  }
  if (index < 0 || index >= static_cast<int>(selected_.size())) {
    return;
  }
  int a = selection_anchor_;
  if (a < 0 || a >= static_cast<int>(selected_.size())) {
    a = index;
    selection_anchor_ = index;
  }
  const int lo = (std::min)(a, index);
  const int hi = (std::max)(a, index);
  std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  for (int i = lo; i <= hi; ++i) {
    if (i < static_cast<int>(cells_.size()) &&
        !cells_[static_cast<size_t>(i)].item.path.empty()) {
      selected_[static_cast<size_t>(i)] = 1;
    }
  }
  selection_focus_ = index;
  if (hwnd_) {
    PresentLayered();
  }
}

void FenceWindow::SelectPaths(const std::vector<std::wstring>& paths) {
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  } else {
    std::fill(selected_.begin(), selected_.end(), static_cast<char>(0));
  }
  selection_anchor_ = -1;
  selection_focus_ = -1;
  for (const auto& want : paths) {
    if (want.empty()) {
      continue;
    }
    for (size_t i = 0; i < cells_.size(); ++i) {
      if (!cells_[i].item.path.empty() &&
          _wcsicmp(cells_[i].item.path.c_str(), want.c_str()) == 0) {
        selected_[i] = 1;
        if (selection_anchor_ < 0) {
          selection_anchor_ = static_cast<int>(i);
        }
        selection_focus_ = static_cast<int>(i);
        break;
      }
    }
  }
  if (selection_focus_ >= 0) {
    EnsureCellVisible(selection_focus_);
  }
  if (hwnd_) {
    PresentLayered();
  }
}

void FenceWindow::CopySelectionPathsAsText() {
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

bool FenceWindow::IsSelected(int index) const {
  return index >= 0 && index < static_cast<int>(selected_.size()) &&
         selected_[static_cast<size_t>(index)] != 0;
}

std::vector<std::wstring> FenceWindow::SelectedPaths() const {
  std::vector<std::wstring> paths;
  const size_t n = (std::min)(selected_.size(), cells_.size());
  for (size_t i = 0; i < n; ++i) {
    if (selected_[i] && !cells_[i].item.path.empty()) {
      paths.push_back(cells_[i].item.path);
    }
  }
  return paths;
}

void FenceWindow::ApplySelectionCommand(int cmd, int clicked) {
  if (clicked < 0 || clicked >= static_cast<int>(cells_.size())) {
    return;
  }
  std::vector<std::wstring> paths;
  if (IsSelected(clicked)) {
    paths = SelectedPaths();
  }
  if (paths.empty()) {
    paths.push_back(cells_[static_cast<size_t>(clicked)].item.path);
  }
  if (cmd == 3) {
    if (content_locked_) {
      ShowToast(Tr("fence_locked_cannot_move_out"));
      return;
    }
    // Menu「移出分区」: auto-pack floats (Fences); do not seat at menu cursor.
    for (const auto& p : paths) {
      if (on_unpin_) {
        on_unpin_(this, p, nullptr);
      }
    }
    return;
  }
  if (cmd == 4 || cmd == 5) {
    if (cmd == 5 && content_locked_) {
      ShowToast(Tr("fence_locked_cannot_cut"));
      return;
    }
    if (ClipboardSetFiles(hwnd_, paths, cmd == 5)) {
      ShowToast(Tr(cmd == 5 ? "fence_cut_clipboard" : "fence_copied_clipboard"));
      PresentLayered();
    }
    return;
  }
  if (cmd == 6) {
    std::wstring text;
    for (size_t i = 0; i < paths.size(); ++i) {
      if (i) {
        text += L"\r\n";
      }
      text += paths[i];
    }
    CopyShellPathText(hwnd_, text);
    return;
  }
  if (cmd == 9) {
    const bool ok = RecycleShellPaths(hwnd_, paths) == IconFsResult::Ok;
    for (const auto& p : paths) {
      if ((ok || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) &&
          on_unpin_) {
        on_unpin_(this, p, nullptr);
      }
    }
  }
}

void FenceWindow::ShowIconMenu(int index, POINT screen) {
  if (index < 0 || index >= static_cast<int>(cells_.size())) {
    return;
  }
  if (!IsSelected(index)) {
    SelectOnly(index);
  }
  auto paths = SelectedPaths();
  if (paths.empty()) {
    paths.push_back(cells_[static_cast<size_t>(index)].item.path);
  }
  bool whitelisted = false;
  if (!paths.empty()) {
    whitelisted = IsWhitelisted(paths[0], LoadWhitelist());
  }
  // Single entry「移动到分页」→ page → fence (not two flat move items).
  const std::vector<ShellMenuExtra> extras{
      {Tr("menu_unpin"), kExtUnpin},
      {whitelisted ? Tr("wl_remove_item") : Tr("wl_add_item"), kExtWhitelist},
      {Tr("menu_move_page"), kExtMovePage},
      {Tr("notes_open_in_notepad"), kExtOpenNotes},
  };
  // Fences: IContextMenu + quiet cancel; rescan only for mutating verbs.
  // P1-11: snapshot namespace CLSIDs only immediately before InvokeCommand.
  bool rename_picked = false;
  bool verb_ran = false;
  bool needs_rescan = false;
  std::wstring last_verb;
  std::vector<std::wstring> ns_clsids;
  std::vector<std::wstring> desk_before;
  auto list_desk = []() {
    std::vector<std::wstring> out;
    const std::wstring desk = DesktopDirectory();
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
  ShellBeforeInvokeFn on_before = [&]() {
    ns_clsids.clear();
    ns_clsids.reserve(paths.size());
    for (const auto& p : paths) {
      ns_clsids.push_back(GetLnkNamespaceClsid(p));
    }
    // Virtual fence: snapshot Desktop so Create shortcut can pin the new .lnk.
    if (portal_path_.empty()) {
      desk_before = list_desk();
    }
  };
  ShellVerbFn on_verb = [&](const std::wstring& verb) {
    if (verb == L"rename") {
      rename_picked = true;
      return;
    }
    // Content lock freezes the icon set: any verb that would rescan the
    // desktop (delete / paste / createlink / move / undo…) is a content
    // mutation, so it must not run while locked. Same predicate the caller
    // already uses to decide whether a rescan is needed.
    if (content_locked_ && ShellVerbNeedsDesktopRescan(verb)) {
      ShowToast(Tr("fence_content_locked"));
      verb_ran = false;
      last_verb.clear();
      return;
    }
    verb_ran = true;
    last_verb = verb;
    needs_rescan = ShellVerbNeedsDesktopRescan(verb);
  };
  const auto alive = alive_;
  const int shell_cmd = TrackShellContextMenu(hwnd_, screen, paths, extras,
                                              on_verb, on_before);
  if (!*alive) {
    return;
  }
  if (shell_cmd == kExtUnpin) {
    ApplySelectionCommand(3, index);
    return;
  }
  if (shell_cmd == kExtWhitelist) {
    if (on_whitelist_) {
      on_whitelist_(this, paths, !whitelisted);
    }
    return;
  }
  if (shell_cmd == kExtMovePage) {
    ShowMoveToPageFenceMenu(screen);
    return;
  }
  if (shell_cmd == kExtOpenNotes) {
    if (on_open_notes_) {
      on_open_notes_(this, paths);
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
    // Drop pins for vanished paths (delete); restore hosted namespace icons.
    bool any_gone = false;
    for (size_t i = 0; i < paths.size(); ++i) {
      const auto& p = paths[i];
      if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      any_gone = true;
      if (i < ns_clsids.size() && !ns_clsids[i].empty()) {
        ReturnNamespaceIconToDesktop(ns_clsids[i]);
      }
      if (on_unpin_) {
        on_unpin_(this, p, nullptr);
      }
    }
    // Explorer 「创建快捷方式」on Desktop: pin the new .lnk into this fence
    // (same New→pin path as blank-menu newfolder).
    if (portal_path_.empty() &&
        (last_verb == L"link" || last_verb == L"createlink") &&
        (on_created_ || on_pasted_)) {
      const auto after = list_desk();
      std::vector<std::wstring> neu;
      for (const auto& p : after) {
        bool was = false;
        for (const auto& b : desk_before) {
          if (_wcsicmp(b.c_str(), p.c_str()) == 0) {
            was = true;
            break;
          }
        }
        if (!was) {
          neu.push_back(p);
        }
      }
      if (!neu.empty()) {
        if (on_created_) {
          on_created_(this, neu);
        } else {
          on_pasted_(this, neu, /*cut=*/false, /*as_link=*/false);
        }
        return;
      }
    }
    if ((needs_rescan || any_gone) && on_drag_done_) {
      on_drag_done_(this);
    } else if (last_verb == L"cut" || last_verb == L"copy") {
      // Cut ghost / selection chrome only — no full desktop rebuild.
      PresentLayered();
    }
    return;
  }
  // Fallback hand-rolled menu when IContextMenu unavailable.
  const int cmd = TrackIconShellMenu(hwnd_, screen, true);
  if (cmd == 1) {
    OpenItem(index);
  } else if (cmd == 2) {
    RevealItem(index);
  } else if (cmd == 3 || cmd == 4 || cmd == 5 || cmd == 6 || cmd == 9) {
    ApplySelectionCommand(cmd, index);
  } else if (cmd == 7) {
    RenameItem(index);
  } else if (cmd == 8) {
    ShowItemProperties(index);
  }
}

void FenceWindow::ShowMoveToPageFenceMenu(POINT screen) {
  const auto paths = SelectedPaths();
  if (paths.empty() || !on_move_to_fence_) {
    return;
  }
  std::vector<MoveFenceMenuTarget> targets;
  if (on_query_fences_) {
    for (auto& t : on_query_fences_()) {
      MoveFenceMenuTarget m;
      m.id = std::move(t.id);
      m.title = std::move(t.title);
      m.pages = std::move(t.pages);
      targets.push_back(std::move(m));
    }
  }
  const std::string fence_id = TrackMoveToPageThenFenceMenu(
      hwnd_, screen, page_names_, targets, /*exclude_fence_id=*/id_);
  if (!fence_id.empty()) {
    on_move_to_fence_(this, paths, fence_id);
  }
}

void FenceWindow::SetPortalPath(const std::wstring& path) {
  portal_path_ = path;
  portal_cwd_.clear();
  portal_forward_.clear();
}

const std::wstring& FenceWindow::PortalBrowsePath() const {
  if (!portal_cwd_.empty()) {
    return portal_cwd_;
  }
  return portal_path_;
}

bool FenceWindow::PortalCanGoUp() const {
  if (portal_path_.empty() || portal_cwd_.empty()) {
    return false;
  }
  // Still below root when cwd is a strict child of portal_path_.
  if (portal_cwd_.size() <= portal_path_.size()) {
    return false;
  }
  return _wcsnicmp(portal_cwd_.c_str(), portal_path_.c_str(),
                   portal_path_.size()) == 0;
}

bool FenceWindow::PortalCanGoForward() const {
  return !portal_path_.empty() && !portal_forward_.empty();
}

bool FenceWindow::NavigatePortalInto(const std::wstring& folder) {
  if (portal_path_.empty() || folder.empty()) {
    return false;
  }
  const DWORD attr = GetFileAttributesW(folder.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES ||
      !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
    return false;
  }
  // Must stay under the portal root (Fences portal sandbox).
  std::wstring root = portal_path_;
  while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) {
    root.pop_back();
  }
  std::wstring next = folder;
  while (!next.empty() && (next.back() == L'\\' || next.back() == L'/')) {
    next.pop_back();
  }
  if (_wcsicmp(next.c_str(), root.c_str()) != 0 &&
      (next.size() <= root.size() ||
       _wcsnicmp(next.c_str(), root.c_str(), root.size()) != 0 ||
       (next[root.size()] != L'\\' && next[root.size()] != L'/'))) {
    return false;
  }
  // New drill-in clears forward history (browser / Explorer).
  portal_forward_.clear();
  if (_wcsicmp(next.c_str(), root.c_str()) == 0) {
    portal_cwd_.clear();
  } else {
    portal_cwd_ = next;
  }
  ResetPortalBrowseChrome();
  if (hwnd_) {
    SetWindowTextW(hwnd_, DisplayTitle().c_str());
    // Caption + portal-up chrome change before items rescan lands.
    PresentLayered();
  }
  return true;
}

bool FenceWindow::PortalGoUp() {
  if (!PortalCanGoUp()) {
    return false;
  }
  std::wstring cur = portal_cwd_;
  while (!cur.empty() && (cur.back() == L'\\' || cur.back() == L'/')) {
    cur.pop_back();
  }
  // Remember the folder we leave so Alt+→ / XBUTTON2 can restore it.
  if (!cur.empty()) {
    portal_forward_.push_back(cur);
  }
  const size_t slash = cur.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    portal_cwd_.clear();
    ResetPortalBrowseChrome();
    if (hwnd_) {
      SetWindowTextW(hwnd_, DisplayTitle().c_str());
      PresentLayered();
    }
    return true;
  }
  std::wstring parent = cur.substr(0, slash);
  std::wstring root = portal_path_;
  while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) {
    root.pop_back();
  }
  if (_wcsicmp(parent.c_str(), root.c_str()) == 0 || parent.size() < root.size()) {
    portal_cwd_.clear();
  } else {
    portal_cwd_ = parent;
  }
  ResetPortalBrowseChrome();
  if (hwnd_) {
    SetWindowTextW(hwnd_, DisplayTitle().c_str());
    PresentLayered();
  }
  return true;
}

bool FenceWindow::PortalGoRoot() {
  if (portal_path_.empty() || portal_cwd_.empty()) {
    return false;
  }
  std::wstring cur = portal_cwd_;
  while (!cur.empty() && (cur.back() == L'\\' || cur.back() == L'/')) {
    cur.pop_back();
  }
  if (!cur.empty()) {
    portal_forward_.push_back(cur);
  }
  portal_cwd_.clear();
  ResetPortalBrowseChrome();
  if (hwnd_) {
    SetWindowTextW(hwnd_, DisplayTitle().c_str());
    PresentLayered();
  }
  return true;
}

bool FenceWindow::PortalGoForward() {
  if (!PortalCanGoForward()) {
    return false;
  }
  std::wstring next = portal_forward_.back();
  portal_forward_.pop_back();
  while (!next.empty() && (next.back() == L'\\' || next.back() == L'/')) {
    next.pop_back();
  }
  if (next.empty()) {
    return false;
  }
  const DWORD attr = GetFileAttributesW(next.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES ||
      !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
    return false;
  }
  std::wstring root = portal_path_;
  while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) {
    root.pop_back();
  }
  if (_wcsicmp(next.c_str(), root.c_str()) == 0) {
    portal_cwd_.clear();
  } else if (next.size() > root.size() &&
             _wcsnicmp(next.c_str(), root.c_str(), root.size()) == 0 &&
             (next[root.size()] == L'\\' || next[root.size()] == L'/')) {
    portal_cwd_ = next;
  } else {
    return false;
  }
  ResetPortalBrowseChrome();
  if (hwnd_) {
    SetWindowTextW(hwnd_, DisplayTitle().c_str());
    PresentLayered();
  }
  return true;
}

void FenceWindow::CopySelection() {
  const auto paths = SelectedPaths();
  if (!paths.empty() && ClipboardSetFiles(hwnd_, paths, false)) {
    ShowToast(Tr("fence_copied_clipboard"));
    // Clear cut-ghost dimming after Preferred DropEffect flips to copy.
    PresentLayered();
  }
}

void FenceWindow::CutSelection() {
  if (content_locked_) {
    ShowToast(Tr("fence_locked_cannot_cut"));
    return;
  }
  const auto paths = SelectedPaths();
  if (!paths.empty() && ClipboardSetFiles(hwnd_, paths, true)) {
    ShowToast(L"已剪切到剪贴板");
    PresentLayered();
  }
}

void FenceWindow::DeleteSelection(bool permanent) {
  const auto paths = SelectedPaths();
  if (paths.empty()) {
    return;
  }
  if (content_locked_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  // Explorer: after delete, keep keyboard focus on the next surviving icon.
  int first_sel = -1;
  for (size_t i = 0; i < selected_.size() && i < cells_.size(); ++i) {
    if (selected_[i] && !cells_[i].item.path.empty()) {
      first_sel = static_cast<int>(i);
      break;
    }
  }
  std::wstring next_path;
  if (first_sel >= 0) {
    for (int i = first_sel + 1; i < static_cast<int>(cells_.size()); ++i) {
      if (i < static_cast<int>(selected_.size()) && selected_[static_cast<size_t>(i)]) {
        continue;
      }
      if (!cells_[static_cast<size_t>(i)].item.path.empty()) {
        next_path = cells_[static_cast<size_t>(i)].item.path;
        break;
      }
    }
    if (next_path.empty()) {
      for (int i = first_sel - 1; i >= 0; --i) {
        if (i < static_cast<int>(selected_.size()) &&
            selected_[static_cast<size_t>(i)]) {
          continue;
        }
        if (!cells_[static_cast<size_t>(i)].item.path.empty()) {
          next_path = cells_[static_cast<size_t>(i)].item.path;
          break;
        }
      }
    }
  }
  const bool ok =
      RecycleShellPaths(hwnd_, paths, permanent) == IconFsResult::Ok;
  bool any_removed = false;
  for (const auto& p : paths) {
    if (ok || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
      any_removed = true;
      if (on_unpin_) {
        on_unpin_(this, p, nullptr);
      }
    }
  }
  if (!any_removed) {
    return;
  }
  if (!next_path.empty()) {
    for (size_t i = 0; i < cells_.size(); ++i) {
      if (_wcsicmp(cells_[i].item.path.c_str(), next_path.c_str()) == 0) {
        SelectOnly(static_cast<int>(i));
        EnsureCellVisible(static_cast<int>(i));
        PresentLayered();
        break;
      }
    }
  }
}

void FenceWindow::SelectAll() {
  typeahead_.clear();
  if (selected_.size() != cells_.size()) {
    selected_.assign(cells_.size(), 0);
  }
  selection_anchor_ = -1;
  selection_focus_ = -1;
  for (size_t i = 0; i < cells_.size(); ++i) {
    if (cells_[i].item.path.empty()) {
      selected_[i] = 0;
      continue;
    }
    selected_[i] = 1;
    if (selection_anchor_ < 0) {
      selection_anchor_ = static_cast<int>(i);
    }
    selection_focus_ = static_cast<int>(i);
  }
  PresentLayered();
}

std::wstring FenceWindow::SelectedSingleDirectory() const {
  std::wstring dir;
  int n = 0;
  const size_t lim = (std::min)(selected_.size(), cells_.size());
  for (size_t i = 0; i < lim; ++i) {
    if (!selected_[i] || cells_[i].item.path.empty()) {
      continue;
    }
    const DWORD attr = GetFileAttributesW(cells_[i].item.path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES ||
        !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
      return L"";
    }
    dir = cells_[i].item.path;
    ++n;
    if (n > 1) {
      return L"";
    }
  }
  return n == 1 ? dir : L"";
}

namespace {
constexpr int kRenameEdit = 77;

bool RenameEditImeComposing(HWND hwnd) {
  HIMC himc = ImmGetContext(hwnd);
  if (!himc) {
    return false;
  }
  const LONG bytes =
      ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
  ImmReleaseContext(hwnd, himc);
  return bytes > 0;
}

LRESULT CALLBACK FilterEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                LPARAM lparam) {
  auto* self =
      reinterpret_cast<FenceWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  auto call_old = [&]() -> LRESULT {
    WNDPROC old = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"oldproc"));
    if (old) {
      return CallWindowProcW(old, hwnd, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  };
  if (msg == WM_KEYDOWN && wparam == VK_ESCAPE) {
    // Esc abandons the filter entirely and restores the full set.
    if (self) {
      self->EndFilter();
    }
    return 0;
  }
  if (msg == WM_KEYDOWN && wparam == VK_RETURN) {
    // Enter keeps the narrowed result but hands the keyboard back to the
    // desktop — a popup EDIT that kept focus swallowed every later key.
    if (self) {
      self->CloseFilterEdit();
    }
    return 0;
  }
  if (msg == WM_KILLFOCUS) {
    if (self) {
      self->CloseFilterEdit();
    }
    return 0;
  }
  if (msg == WM_CHAR && wparam == VK_ESCAPE) {
    return 0;
  }
  const LRESULT r = call_old();
  if (msg == WM_CHAR && self) {
    wchar_t buf[260] = {};
    GetWindowTextW(hwnd, buf, 260);
    self->ApplyFilter(buf);
  }
  return r;
}

LRESULT CALLBACK RenameEditProc(HWND hwnd, UINT msg, WPARAM wparam,
                                LPARAM lparam) {
  auto* self = reinterpret_cast<FenceWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_KEYDOWN && wparam == VK_TAB) {
    // Explorer: Tab / Shift+Tab commits and renames next / previous.
    if (self && !RenameEditImeComposing(hwnd)) {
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
    // Explorer/IME: Enter while composing only commits the candidate —
    // do not finish rename yet (stealing Enter left caret dead / number-only).
    if (wparam == VK_RETURN && RenameEditImeComposing(hwnd)) {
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
  // Explorer: leaving the edit commits (Esc already handled above).
  // Note this alone is not enough: fences are WS_EX_NOACTIVATE /
  // MA_NOACTIVATE and the organized desktop's SysListView is hidden, so
  // clicking desktop blank or another fence never moves keyboard focus
  // and WM_KILLFOCUS never arrives. App::OnDesktopBlankLeftDown and the
  // fence/public activation paths finish the rename explicitly.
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

void FenceWindow::CommitRenameAndAdvance(int delta) {
  const int from = rename_index_;
  FinishInlineRename(true);
  if (rename_edit_) {
    // Invalid/duplicate name: FinishInlineRename kept the EDIT open with the
    // user's text (toast shown). Advancing would BeginInlineRename on the
    // next cell, whose FinishInlineRename(false) silently discarded that
    // text (AUDIT2/3 P2 Tab 非法名丢弃). Stay and let the user fix it.
    SetFocus(rename_edit_);
    return;
  }
  if (from < 0 || cells_.empty() || delta == 0) {
    return;
  }
  const int n = static_cast<int>(cells_.size());
  for (int step = 1; step <= n; ++step) {
    int i = (from + delta * step) % n;
    if (i < 0) {
      i += n;
    }
    if (cells_[static_cast<size_t>(i)].item.path.empty()) {
      continue;
    }
    SelectOnly(i);
    EnsureCellVisible(i);
    BeginInlineRename();
    return;
  }
}

void FenceWindow::BeginInlineRename() {
  if (content_locked_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  // Explorer / Fences: F2 renames the anchor (or first selected) even when
  // multiple icons are selected — never a silent no-op.
  int index = -1;
  if (selection_anchor_ >= 0 &&
      selection_anchor_ < static_cast<int>(selected_.size()) &&
      selection_anchor_ < static_cast<int>(cells_.size()) &&
      selected_[static_cast<size_t>(selection_anchor_)]) {
    index = selection_anchor_;
  } else {
    for (size_t i = 0; i < selected_.size() && i < cells_.size(); ++i) {
      if (selected_[i]) {
        index = static_cast<int>(i);
        break;
      }
    }
  }
  if (index < 0 || cells_[static_cast<size_t>(index)].item.path.empty()) {
    return;
  }
  if (rename_edit_ && rename_index_ >= 0) {
    // Already renaming an icon: refocus instead of discarding the text.
    SetFocus(rename_edit_);
    return;
  }
  SelectOnly(index);
  if (rename_edit_) {
    FinishInlineRename(false);  // title rename in progress: switch target
  }
  rename_index_ = index;
  RECT label{};
  if (!IconLabelRect(static_cast<size_t>(index), &label)) {
    const RECT& b = cells_[static_cast<size_t>(index)].bounds;
    label = b;
  }
  POINT origin{label.left, label.top};
  ClientToScreen(hwnd_, &origin);
  const int edit_w =
      (std::max)(S(72), static_cast<int>(label.right - label.left));
  const int edit_h = (std::max)(S(22), S(20));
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
      cells_[static_cast<size_t>(index)].item.name.c_str(),
      WS_POPUP | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, rx, ry,
      edit_w, edit_h, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!rename_edit_) {
    return;
  }
  rename_proc_ = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(rename_edit_, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(RenameEditProc)));
  SetPropW(rename_edit_, L"oldproc", reinterpret_cast<HANDLE>(rename_proc_));
  SetWindowLongPtrW(rename_edit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  // Explorer: select stem, leave extension unselected for files.
  const std::wstring& name = cells_[static_cast<size_t>(index)].item.name;
  const std::wstring& path = cells_[static_cast<size_t>(index)].item.path;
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

void FenceWindow::BeginTitleInlineRename() {
  if (!hwnd_ || !show_title_) {
    return;
  }
  if (rename_edit_ && rename_index_ == -2) {
    SetFocus(rename_edit_);
    return;
  }
  if (rename_edit_) {
    FinishInlineRename(false);
  }
  // -2 = title rename (distinct from icon cell index).
  rename_index_ = -2;
  RECT label{};
  if (!TitleLabelRect(&label)) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    label = {S(6), S(6), rc.right - S(80),
             S(kHeaderH0) - 2};
  }
  POINT origin{label.left, label.top};
  ClientToScreen(hwnd_, &origin);
  const int edit_w =
      (std::max)(S(96), static_cast<int>(label.right - label.left));
  const int edit_h =
      (std::max)(S(22), static_cast<int>(label.bottom - label.top));
  const RECT work = WorkAreaAtPoint(origin);
  int tx = (std::max)(static_cast<int>(work.left),
                      (std::min)(static_cast<int>(origin.x),
                                 static_cast<int>(work.right) - edit_w));
  int ty = (std::max)(static_cast<int>(work.top),
                      (std::min)(static_cast<int>(origin.y),
                                 static_cast<int>(work.bottom) - edit_h));
  rename_edit_ = CreateWindowExW(
      WS_EX_TOOLWINDOW, L"EDIT", title_.c_str(),
      WS_POPUP | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, tx, ty,
      edit_w, edit_h, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!rename_edit_) {
    rename_index_ = -1;
    return;
  }
  rename_proc_ = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(rename_edit_, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(RenameEditProc)));
  SetPropW(rename_edit_, L"oldproc", reinterpret_cast<HANDLE>(rename_proc_));
  SetWindowLongPtrW(rename_edit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  SendMessageW(rename_edit_, EM_SETSEL, 0, -1);
  SetFocus(rename_edit_);
}

void FenceWindow::RepositionRenameEdit() {
  if (!rename_edit_ || !hwnd_ || rename_finishing_) {
    return;
  }
  RECT label{};
  if (rename_index_ == -2) {
    if (!TitleLabelRect(&label)) {
      return;
    }
  } else if (rename_index_ >= 0 &&
             rename_index_ < static_cast<int>(cells_.size())) {
    if (!IconLabelRect(static_cast<size_t>(rename_index_), &label)) {
      label = cells_[static_cast<size_t>(rename_index_)].bounds;
    }
  } else {
    return;
  }
  POINT origin{label.left, label.top};
  ClientToScreen(hwnd_, &origin);
  RECT edit_rc{};
  GetWindowRect(rename_edit_, &edit_rc);
  const int edit_w = edit_rc.right - edit_rc.left;
  const int edit_h = edit_rc.bottom - edit_rc.top;
  const RECT work = WorkAreaAtPoint(origin);
  const int rx = (std::max)(static_cast<int>(work.left),
                            (std::min)(static_cast<int>(origin.x),
                                       static_cast<int>(work.right) - edit_w));
  const int ry = (std::max)(static_cast<int>(work.top),
                            (std::min)(static_cast<int>(origin.y),
                                       static_cast<int>(work.bottom) - edit_h));
  if (rx != edit_rc.left || ry != edit_rc.top) {
    SetWindowPos(rename_edit_, HWND_TOPMOST, rx, ry, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
  }
}

void FenceWindow::FinishInlineRename(bool commit, bool focus_loss) {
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
  if (index == -2) {
    if (!commit) {
      close_edit();
      rename_finishing_ = false;
      return;
    }
    std::wstring neu = buf;
    while (!neu.empty() && (neu.back() == L' ' || neu.back() == L'\t')) {
      neu.pop_back();
    }
    size_t start = 0;
    while (start < neu.size() && (neu[start] == L' ' || neu[start] == L'\t')) {
      ++start;
    }
    neu = neu.substr(start);
    close_edit();
    rename_finishing_ = false;
    if (neu.empty() || neu == title_) {
      return;
    }
    SetTitle(neu);
    if (on_rename_) {
      on_rename_(this);
    }
    return;
  }
  if (!commit || index < 0 || index >= static_cast<int>(cells_.size())) {
    close_edit();
    rename_finishing_ = false;
    return;
  }
  const std::wstring old_path = cells_[static_cast<size_t>(index)].item.path;
  const std::wstring neu = buf;
  const RenamePlan plan = PlanRename(old_path, neu);
  // Unchanged name: close silently (Explorer). This used to fall into the
  // invalid branch below — toast + SetFocus(edit) — so clicking away with
  // the name untouched left the EDIT hanging on screen forever.
  if (plan.unchanged) {
    close_edit();
    rename_finishing_ = false;
    return;
  }
  // Explorer: invalid/duplicate name keeps the edit box open on Enter, but
  // clicking away reverts to the old name and closes (with the same toast).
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
  // _wcsicmp exemption: a case-only rename's dest "exists" (it is itself).
  if (_wcsicmp(old_path.c_str(), plan.dest.c_str()) != 0 &&
      GetFileAttributesW(plan.dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
    ShowToast(Tr("rename_name_exists"));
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
  if (!MoveFileW(old_path.c_str(), plan.dest.c_str())) {
    const DWORD err = GetLastError();
    if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
      ShowToast(Tr("rename_file_in_use"));
    } else {
      ShowToast(Tr("rename_failed_in_use"));
    }
    return;
  }
  SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW, old_path.c_str(),
                 plan.dest.c_str());
  if (on_path_replaced_) {
    on_path_replaced_(old_path, plan.dest);
  }
}

void FenceWindow::PasteClipboardFiles(bool as_link) {
  if (content_locked_) {
    ShowToast(Tr("fence_content_locked"));
    return;
  }
  std::vector<std::wstring> paths;
  bool cut = false;
  if (!ClipboardGetFilesWithEffect(&paths, &cut) || paths.empty()) {
    ShowToast(Tr("fence_clipboard_no_files"));
    return;
  }
  if (on_pasted_) {
    // pastelink ignores Preferred DropEffect MOVE (source stays put).
    on_pasted_(this, paths, as_link ? false : cut, as_link);
  }
}

void FenceWindow::ShowFenceMenu(POINT screen) {
  // Host Explorer's folder-background menu with DeskTidy cascading extras
  // (Sort / View / Opacity / Pages / Style / Portal) — Fences blank-menu parity.
  // A style hover preview must never outlive its menu (AUDIT2/3 A2): if a
  // previous menu ended without committing or reverting, roll back now so
  // the previewed style cannot become the snapshot baseline for this menu.
  RevertStylePreview();
  if (hwnd_) {
    KillTimer(hwnd_, kTimerAutoHide);
  }
  // The menu (hosted or fallback) runs modally with the auto-hide timer
  // killed above; every exit path must re-arm it or an expanded auto-hide
  // fence stays expanded until the next mouse-leave. Conditions mirror the
  // kTimerAutoHide handler so we never arm a timer it would just drop
  // (hidden / collapsed / locked / mid-gesture / inline rename), and the
  // cursor must actually be outside the fence. Callers must check the
  // alive flag before invoking this after a modal menu.
  auto rearm_auto_hide = [this]() {
    if (!auto_hide_ || !visible_ || position_locked_ || collapsed_ ||
        !collapsible_ || dragging_ || resizing_ || icon_dragging_ ||
        rubber_ || rename_edit_ || !hwnd_ || !IsWindow(hwnd_) ||
        !IsWindowVisible(hwnd_)) {
      return;
    }
    POINT cur{};
    RECT wrc{};
    if (GetCursorPos(&cur) && GetWindowRect(hwnd_, &wrc) &&
        !PtInRect(&wrc, cur)) {
      SetTimer(hwnd_, kTimerAutoHide, 350, nullptr);
    }
  };
  if (page_names_.empty()) {
    page_names_ = {Tr("page1"), Tr("page2")};
  }
  const auto all_styles = AllFenceStyles();

  auto leaf = [](const std::wstring& label, int id, bool checked = false) {
    ShellMenuExtra ex;
    ex.label = label;
    ex.id = id;
    ex.checked = checked;
    return ex;
  };
  auto submenu = [](const std::wstring& label,
                    std::vector<ShellMenuExtra> kids) {
    ShellMenuExtra ex;
    ex.label = label;
    ex.children = std::move(kids);
    return ex;
  };

  std::vector<ShellMenuExtra> view_kids = {
      leaf(Tr("view_grid"), kExtFenceViewGrid, view_mode_ != "list"),
      leaf(Tr("view_list"), kExtFenceViewList, view_mode_ == "list"),
  };
  std::vector<ShellMenuExtra> page_kids;
  for (size_t i = 0; i < page_names_.size() && i < 12; ++i) {
    page_kids.push_back(leaf(page_names_[i],
                             kExtFencePageBase + static_cast<int>(i),
                             OnPage(static_cast<int>(i))));
  }
  std::vector<ShellMenuExtra> style_kids;
  for (size_t i = 0; i < all_styles.size(); ++i) {
    // 主题名走 i18n（theme_<id>，中英齐全）；缺条目时 Tr 回退 key，
    // 故新主题加预设时须同步 i18n.cpp 两表。
    style_kids.push_back(leaf(Tr(("theme_" + std::string(all_styles[i]->id)).c_str()),
                              kExtFenceStyleBase + static_cast<int>(i),
                              style_id_ == all_styles[i]->id));
  }

  auto leaf_en = [](const std::wstring& label, int id, bool checked,
                    bool enabled) {
    ShellMenuExtra ex;
    ex.label = label;
    ex.id = id;
    ex.checked = checked;
    ex.enabled = enabled;
    return ex;
  };
  std::vector<ShellMenuExtra> extras{
      leaf(Tr("fence_options"), kExtFenceSettings),
      leaf(Tr("fence_rename"), kExtFenceRename),
      leaf_en(collapsed_ ? Tr("fence_expand") : Tr("fence_collapse"),
              kExtFenceCollapse, false, !position_locked_),
      leaf_en(Tr("fence_auto_hide"), kExtFenceAutoHide, auto_hide_,
              !position_locked_),
      leaf_en(Tr("fence_fade_idle"), kExtFenceFadeIdle, fade_on_idle_,
              !position_locked_),
      leaf(Tr("fence_refresh"), kExtFenceRefresh),
      leaf(Tr("fence_filter"), kExtFenceFilter),
      leaf(Tr("fence_lock_position"), kExtFenceLock, position_locked_),
      leaf(Tr("fence_lock_content"), kExtFenceLockContent, content_locked_),
      leaf(Tr("fence_hide"), kExtFenceHide),
      leaf(Tr("fence_dissolve"), kExtFenceDissolve),
      leaf(portal_path_.empty() ? Tr("fence_portal_set")
                                : Tr("fence_portal_change"),
           kExtFencePortalSet),
  };
  if (!portal_path_.empty()) {
    extras.push_back(leaf(Tr("fence_portal_clear"), kExtFencePortalClear));
  }
  if (PortalCanGoUp()) {
    extras.push_back(leaf(Tr("fence_portal_up"), kExtFencePortalUp));
    extras.push_back(leaf(Tr("fence_portal_root"), kExtFencePortalRoot));
  }
  extras.push_back(submenu(Tr("fence_page"), std::move(page_kids)));
  extras.push_back(leaf(Tr("fence_show_title"), kExtFenceShowTitle,
                        show_title_));
  // Tabbed fences: 「合并到标签组…」 opens a picker (App owns the fence list and
  // the grouping rules), 「脱离标签组」 leaves the current group.
  if (on_join_tab_group_) {
    extras.push_back(leaf(Tr("fence_tab_join"), kExtFenceTabJoin));
  }
  if (!tab_group_.empty()) {
    extras.push_back(leaf(Tr("fence_tab_leave"), kExtFenceTabLeave));
  }
  extras.push_back(submenu(Tr("fence_view"), std::move(view_kids)));
  extras.push_back(submenu(Tr("fence_style"), std::move(style_kids)));

  // Fences: portal blank menu owns the mirrored folder; virtual fence Paste
  // pins (Ctrl+V path) instead of dumping onto the Desktop as a float.
  const std::wstring menu_folder =
      portal_path_.empty() ? DesktopDirectory() : PortalBrowsePath();
  std::vector<std::wstring> desk_before;
  auto list_desk = []() {
    std::vector<std::wstring> out;
    const std::wstring desk = DesktopDirectory();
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
  ShellBeforeInvokeFn on_before = [&]() {
    if (portal_path_.empty()) {
      desk_before = list_desk();
    }
  };
  ShellInterceptFn on_intercept = [this](const std::wstring& verb) {
    // Portal: let Explorer paste/pastelink into the mirrored folder.
    if (!portal_path_.empty()) {
      return false;
    }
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
    if (portal_path_.empty() &&
        (verb == L"paste" || verb == L"pastelink" || verb == L"pasteto")) {
      // Already handled by intercept (pin paste / paste-shortcut).
      return;
    }
    if (verb == L"undo" && on_undo_) {
      // Shell already undid; App re-pins remembered fence seats.
      on_undo_();
    }
    if (!ShellVerbNeedsDesktopRescan(verb)) {
      return;
    }
    // Virtual fence New → land on Desktop then pin as-is (not Copy→Paste FO_COPY).
    if (portal_path_.empty() &&
        (verb == L"newfolder" || verb.rfind(L"new", 0) == 0) &&
        (on_created_ || on_pasted_)) {
      const auto after = list_desk();
      std::vector<std::wstring> neu;
      for (const auto& p : after) {
        bool was = false;
        for (const auto& b : desk_before) {
          if (_wcsicmp(b.c_str(), p.c_str()) == 0) {
            was = true;
            break;
          }
        }
        if (!was) {
          neu.push_back(p);
        }
      }
      if (!neu.empty()) {
        if (on_created_) {
          on_created_(this, neu);
        } else {
          on_pasted_(this, neu, /*cut=*/false, /*as_link=*/false);
        }
        return;
      }
    }
    if (on_refresh_) {
      on_refresh_(this);
    }
  };
  const auto alive = alive_;
  const int rc = TrackShellFolderBackgroundMenu(
      hwnd_, screen, menu_folder, extras, on_verb, on_before, on_intercept);
  if (!*alive) {
    return;
  }
  if (rc >= 0) {
    if (rc == kExtFenceRefresh) {
      if (on_refresh_) {
        on_refresh_(this);
      }
    } else if (rc == kExtFenceHide) {
      Hide();
    } else if (rc == kExtFenceLock) {
      SetPositionLocked(!position_locked_);
    } else if (rc == kExtFenceLockContent) {
      SetContentLocked(!content_locked_);
    } else if (rc == kExtFenceDissolve) {
      // Defer destruction out of the menu command handler (see WM_APP+61).
      if (on_dissolve_ && hwnd_) {
        PostMessageW(hwnd_, WM_APP + 61, 0, 0);
      }
    } else if (rc == kExtFenceRename) {
      BeginTitleInlineRename();
    } else if (rc == kExtFenceCollapse) {
      ToggleCollapsed();
    } else if (rc == kExtFenceAutoHide) {
if (!position_locked_) {
        SetAutoHide(!auto_hide_);
      }
    } else if (rc == kExtFenceFadeIdle) {
      if (!position_locked_) {
        SetFadeOnIdle(!fade_on_idle_);
      }
    } else if (rc == kExtFencePortalUp) {
      if (PortalGoUp() && on_refresh_) {
        on_refresh_(this);
      }
    } else if (rc == kExtFencePortalRoot) {
      if (PortalGoRoot() && on_refresh_) {
        on_refresh_(this);
      }
    } else if (rc == kExtFenceTabJoin) {
      if (on_join_tab_group_) {
        on_join_tab_group_(this);
      }
    } else if (rc == kExtFenceTabLeave) {
      if (on_leave_tab_group_) {
        on_leave_tab_group_(this);
      }
    } else if (rc == kExtFenceShowTitle) {
      SetShowTitle(!show_title_);
    } else if (rc == kExtFenceViewGrid) {
      SetViewMode("grid");
    } else if (rc == kExtFenceViewList) {
      SetViewMode("list");
    } else if (rc == kExtFenceFilter) {
      BeginFilter();
    } else if (rc == kExtFencePortalClear) {
      portal_path_.clear();
      portal_cwd_.clear();
      if (on_portal_) {
        on_portal_(this, L"");
      }
    } else if (rc == kExtFencePortalSet) {
      BROWSEINFOW bi{};
      bi.hwndOwner = hwnd_;
      const std::wstring portal_pick_title = Tr("fence_portal_pick_title");
      bi.lpszTitle = portal_pick_title.c_str();
      bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
      PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
      if (pidl) {
        wchar_t path[MAX_PATH] = {};
        if (SHGetPathFromIDListW(pidl, path)) {
          SetPortalPath(path);
          if (on_portal_) {
            on_portal_(this, portal_path_);
          }
        }
        CoTaskMemFree(pidl);
      }
    } else if (rc >= kExtFencePageBase &&
               rc < kExtFencePageBase + static_cast<int>(page_names_.size()) &&
               rc < kExtFencePageBase + 12) {
      TogglePageMembership(rc - kExtFencePageBase);
    } else if (rc == kExtFenceSettings) {
      if (on_open_settings_) {
        on_open_settings_();
      }
    } else if (rc >= kExtFenceStyleBase &&
               rc < kExtFenceStyleBase + static_cast<int>(all_styles.size())) {
      SetStyleId(all_styles[static_cast<size_t>(rc - kExtFenceStyleBase)]->id);
      if (on_style_changed_) {
        on_style_changed_(this);
      }
    }
    // Hosted menu done (picked or cancelled): re-arm auto-hide.
    rearm_auto_hide();
    return;
  }
  // Hosted menu unavailable — fall back to the hand-rolled fence menu.
  HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING, 17, Tr("fence_options").c_str());
  AppendMenuW(menu, MF_STRING, 10, Tr("fence_rename").c_str());
  AppendMenuW(menu, MF_STRING, 11,
              collapsed_ ? Tr("fence_expand").c_str()
                         : Tr("fence_collapse").c_str());
  AppendMenuW(menu, MF_STRING | (auto_hide_ ? MF_CHECKED : 0), 16,
              Tr("fence_auto_hide").c_str());
  AppendMenuW(menu, MF_STRING, 13, Tr("fence_paste").c_str());
  AppendMenuW(menu, MF_STRING, 14,
              Tr(portal_path_.empty() ? "fence_portal_set"
                                      : "fence_portal_change")
                  .c_str());
  if (!portal_path_.empty()) {
    AppendMenuW(menu, MF_STRING, 15, Tr("fence_portal_clear").c_str());
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  HMENU pages = CreatePopupMenu();
  if (page_names_.empty()) {
    page_names_ = {Tr("page1"), Tr("page2")};
  }
  for (size_t i = 0; i < page_names_.size() && i < 12; ++i) {
    const UINT flags =
        MF_STRING | (OnPage(static_cast<int>(i)) ? MF_CHECKED : 0);
    AppendMenuW(pages, flags, 400 + static_cast<UINT>(i), page_names_[i].c_str());
  }
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(pages),
              Tr("fence_page").c_str());
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  HMENU viewm = CreatePopupMenu();
  AppendMenuW(viewm, MF_STRING | (view_mode_ != "list" ? MF_CHECKED : 0), 510,
              Tr("view_grid").c_str());
  AppendMenuW(viewm, MF_STRING | (view_mode_ == "list" ? MF_CHECKED : 0), 511,
              Tr("view_list").c_str());
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(viewm),
              Tr("fence_view").c_str());
  // (Fallback-menu opacity submenu ids 520–525 retired together with the
  // hosted menu's 30–35: opacity comes from the style preset only.)
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  HMENU styles = CreatePopupMenu();
  const auto all = AllFenceStyles();
  for (size_t i = 0; i < all.size(); ++i) {
    const UINT flags =
        MF_STRING | (style_id_ == all[i]->id ? MF_CHECKED : 0);
    // Same theme_<id> i18n names as the hosted menu above.
    AppendMenuW(styles, flags, 100 + static_cast<UINT>(i),
                Tr(("theme_" + std::string(all[i]->id)).c_str()).c_str());
  }
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(styles),
              Tr("fence_style").c_str());
  // Do not SetForegroundWindow(hwnd_) — lifts the fence over apps. Fallback
  // menu tracks against the fence hwnd for messages only (no FG steal).
  // F8: remember original style so hover preview can revert on cancel.
  preview_style_id_ = style_id_;
  style_preview_active_ = false;
  style_menu_open_ = true;
  int cmd = 0;
  {
    ScopedDesktopPopupMenuGuard menu_guard(hwnd_);
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                         screen.x, screen.y, 0, hwnd_, nullptr);
  }
  if (!*alive) {
    DestroyMenu(menu);
    return;
  }
  PostMessageW(hwnd_, WM_NULL, 0, 0);
  style_menu_open_ = false;
  DestroyMenu(menu);
  if (cmd == 0) {
    RevertStylePreview();
    rearm_auto_hide();
    return;
  }
  // AUDIT2/3 A2: picking a non-style command (rename/collapse/page/…) used
  // to keep the hover-previewed style and leave style_preview_active_ set,
  // so the next menu snapshotted the polluted style as its baseline. Only
  // an explicit style pick commits the preview; everything else reverts
  // first, then runs its command on the restored fence.
  const bool picked_style =
      cmd >= 100 && cmd < 100 + static_cast<int>(all.size());
  if (!picked_style) {
    RevertStylePreview();
  }
  if (cmd == 17) {
    if (on_open_settings_) {
      on_open_settings_();
    }
  } else if (cmd == 10) {
    BeginTitleInlineRename();
  } else if (cmd == 11) {
    ToggleCollapsed();
  } else if (cmd == 16) {
    SetAutoHide(!auto_hide_);
  } else if (cmd == 12) {
    SetPositionLocked(!position_locked_);
  } else if (cmd == 13) {
    PasteClipboardFiles();
  } else if (cmd == 510) {
    SetViewMode("grid");
  } else if (cmd == 511) {
    SetViewMode("list");
  } else if (cmd == 14 || cmd == 15) {
    if (cmd == 15) {
      portal_path_.clear();
      if (on_portal_) {
        on_portal_(this, L"");
      }
    } else {
      BROWSEINFOW bi{};
      bi.hwndOwner = hwnd_;
      const std::wstring portal_pick_title = Tr("fence_portal_pick_title");
      bi.lpszTitle = portal_pick_title.c_str();
      bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
      PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
      if (pidl) {
        wchar_t path[MAX_PATH] = {};
        if (SHGetPathFromIDListW(pidl, path)) {
          SetPortalPath(path);
          if (on_portal_) {
            on_portal_(this, portal_path_);
          }
        }
        CoTaskMemFree(pidl);
      }
    }
  } else if (cmd >= 400 &&
             cmd < 400 + static_cast<int>(page_names_.size())) {
    // P2-11: toggle multi-page membership (keep ≥1 page).
    TogglePageMembership(cmd - 400);
  } else if (cmd >= 100 && cmd < 100 + static_cast<int>(all.size())) {
    SetStyleId(all[static_cast<size_t>(cmd - 100)]->id);
    style_preview_active_ = false;
    preview_style_id_.clear();
    if (on_style_changed_) {
      on_style_changed_(this);
    }
  }
  rearm_auto_hide();
}

LRESULT CALLBACK FenceWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                      LPARAM lparam) {
  FenceWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<FenceWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self =
        reinterpret_cast<FenceWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT FenceWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_APP + 61) {
    // Deferred dissolve: safe point to destroy this window.
    if (on_dissolve_) {
      on_dissolve_(this);
    }
    return 0;
  }
  if (msg == WM_DPICHANGED) {
    // Adopt the DPI the message carries (LOWORD = X DPI); 0 = re-query.
    const int new_dpi = static_cast<int>(LOWORD(wparam));
    dpi_ = new_dpi > 0 ? new_dpi : 0;
    InvalidatePanelChromeCache();
    if (hwnd_ && collapsed_) {
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      SetOverlayScreenPos(hwnd_, rc.left, rc.top, rc.right - rc.left,
                          S(kCollapsedH0), SWP_NOZORDER);
    }
    // Icon HICONs / premultiplied cache were built at the old DPI size;
    // reload at the new IconSizePx instead of stretching stale bitmaps
    // (AUDIT2/3 P2 DPI 变化不重载图标). Also layouts + presents.
    RebuildIconsForZoom();
    RepositionRenameEdit();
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
    HandleFenceHotkey(vk, ctrl, shift);
    return 0;
  }
  // Desktop chrome ≠ APPWINDOW (Fences / Rainmeter): never minimize with Win+D.
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_WINDOWPOSCHANGED) {
    // Every move/resize/z-order/visibility change lands here — drag, live
    // resize, collapse, page geometry, band raises — so the drop shadow
    // follows from this one seat instead of chasing each call site.
    SyncShadow();
    // The rename popup EDIT is not a child; keep it glued to its label.
    RepositionRenameEdit();
  }
  if (msg == WM_SHOWWINDOW && !wparam && rename_edit_) {
    // Page switch / hide: a floating rename box over another page would
    // edit an invisible icon. Commit like focus loss (invalid reverts).
    FinishInlineRename(true, /*focus_loss=*/true);
  }
  switch (msg) {
    case WM_NCHITTEST: {
      // 安全兜底：鼠标落在当前显示器工作区之外（如任务栏区域）时必须穿透。
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const RECT work = WorkAreaAtPoint(pt);
      if (pt.x < work.left || pt.x >= work.right || pt.y < work.top ||
          pt.y >= work.bottom) {
        return HTTRANSPARENT;
      }
      return DefWindowProcW(hwnd_, msg, wparam, lparam);
    }
    case WM_MOUSEACTIVATE:
      // Desktop overlay invariant: never activate or change Z-order on click,
      // keeping fences strictly below all app windows, prompts, and dialogs.
      //
      // MA_NOACTIVATE, never MA_NOACTIVATEANDEAT. The fence is WS_EX_NOACTIVATE,
      // so every click arrives here; ANDEAT discards the mouse message
      // (documented), which would keep the fence from ever seeing
      // WM_LBUTTONDOWN — no icon selection, no drag. MA_NOACTIVATE keeps this
      // window unactivated and still delivers the click.
      return MA_NOACTIVATE;
    case WM_ACTIVATE:
      if (wparam != WA_INACTIVE) {
        RefreshLayer();
      }
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd_, &ps);
      EndPaint(hwnd_, &ps);
      PresentLayered();
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_SIZE:
      // Win+D minimizes overlays: painting the iconic size blanks the layered
      // buffer (count chrome may survive a later stretch, icons do not).
      if (wparam == SIZE_MINIMIZED) {
        return 0;
      }
      LayoutCells();
      PresentLayered();
      return 0;
    case WM_KEYDOWN:
      if (wparam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        PasteClipboardFiles(/*as_link=*/shift);
        return 0;
      }
      break;
    case WM_MOUSEWHEEL: {
      if (collapsed_) {
        return 0;
      }
      const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
      // F4: Alt/Ctrl + wheel zooms this fence's icons (matches Python).
      const bool zoom_mod =
          (GetKeyState(VK_MENU) & 0x8000) != 0 ||
          (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (zoom_mod) {
        ApplyZoomWheel(delta);
        return 0;
      }
      // Accumulate sub-notch deltas: delta/2 alone swallowed |delta| < 2
      // from high-precision wheels entirely (AUDIT2/3 P2).
      const int total = wheel_scroll_rem_ + delta;
      const int step = total / 2;
      wheel_scroll_rem_ = total - step * 2;
      if (step == 0) {
        return 0;
      }
      scroll_y_ -= step;
      ClampScroll();
      LayoutCells();
      PresentLayered();
      RepositionRenameEdit();
      return 0;
    }
    case WM_MENUSELECT: {
      // F8: hover over a style item previews it (reverted on cancel, on
      // picking a non-style command, and when the hover leaves the style
      // submenu for another item — AUDIT2/3 A2).
      if (style_menu_open_ && !(HIWORD(wparam) & MF_POPUP)) {
        const UINT id = LOWORD(wparam);
        const auto all = AllFenceStyles();
        if (id >= 100 && id < 100 + all.size()) {
          PreviewStyleId(all[id - 100]->id);
          return 0;
        }
        if (id != 0xFFFF) {  // 0xFFFF = menu closed, handled by caller
          RevertStylePreview();
        }
      }
      break;
    }
    case WM_SETCURSOR: {
      if (LOWORD(lparam) == HTCLIENT) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd_, &pt);
        if (HitTestHeaderBtn(pt.x, pt.y) != HeaderBtn::None ||
            HitTestTab(pt.x, pt.y) >= 0) {
          SetCursor(LoadCursor(nullptr, IDC_HAND));
          return TRUE;
        }
        // Icons own the cursor over resize strips (Python fence_widget parity).
        if (HitTestIcon(pt.x, pt.y) < 0) {
          const Edge e = HitTestEdge(pt.x, pt.y);
          const int v = static_cast<int>(e);
          if (v == (static_cast<int>(Edge::Left) | static_cast<int>(Edge::Top)) ||
              v == (static_cast<int>(Edge::Right) |
                   static_cast<int>(Edge::Bottom))) {
            SetCursor(LoadCursor(nullptr, IDC_SIZENWSE));
            return TRUE;
          }
          if (v == (static_cast<int>(Edge::Right) | static_cast<int>(Edge::Top)) ||
              v == (static_cast<int>(Edge::Left) |
                   static_cast<int>(Edge::Bottom))) {
            SetCursor(LoadCursor(nullptr, IDC_SIZENESW));
            return TRUE;
          }
          if (v &
              (static_cast<int>(Edge::Left) | static_cast<int>(Edge::Right))) {
            SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
            return TRUE;
          }
          if (v &
              (static_cast<int>(Edge::Top) | static_cast<int>(Edge::Bottom))) {
            SetCursor(LoadCursor(nullptr, IDC_SIZENS));
            return TRUE;
          }
        }
      }
      break;
    }
    case WM_LBUTTONDOWN: {
      // Fences: click activates this fence for keyboard chords (Ctrl+C…).
      SetFenceKeyTarget(hwnd_);
      if (on_activated_) {
        on_activated_(this);
      }
      // MA_NOACTIVATE: this press never moves keyboard focus, so a rename
      // EDIT in this fence would keep focus (and stay open) forever.
      // Clicking the EDIT itself never reaches here (separate popup).
      if (rename_edit_) {
        FinishInlineRename(true, /*focus_loss=*/true);
      }
      press_client_ = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      header_press_ = HeaderBtn::None;
      // Title-bar chrome (collapse / lock / delete) before resize / drag.
      {
        const HeaderBtn hb =
            HitTestHeaderBtn(press_client_.x, press_client_.y);
        if (hb != HeaderBtn::None) {
          header_press_ = hb;
          dragging_ = false;
          rubber_ = false;
          icon_press_ = false;
          SetCapture(hwnd_);
          PresentLayered();
          return 0;
        }
      }
      // Tab strip (tabbed fences): clicking a non-active tab swaps the group's
      // visible member. Checked before resize/drag so a tab click never starts
      // a window drag.
      {
        const int tab = HitTestTab(press_client_.x, press_client_.y);
        if (tab >= 0 && tab < static_cast<int>(tab_entries_.size())) {
          if (!tab_entries_[static_cast<size_t>(tab)].active &&
              on_tab_picked_) {
            on_tab_picked_(tab_entries_[static_cast<size_t>(tab)].fence_id);
          }
          return 0;
        }
      }
      // Resize edge takes absolute precedence over inner scrollbar on border strips
      const Edge edge = HitTestEdge(press_client_.x, press_client_.y);
      const int icon = HitTestIcon(press_client_.x, press_client_.y);
      if (edge != Edge::None && icon < 0) {
        ClearSelection();
        resizing_ = true;
        resize_edge_ = edge;
        GetWindowRect(hwnd_, &resize_start_rc_);
        GetCursorPos(&resize_start_pt_);
        SetCapture(hwnd_);
        return 0;
      }

      // Scrollbar handling (clear of resize strip)
      const int sb = HitTestScrollbar(press_client_.x, press_client_.y);
      if (sb == 1) {
        thumb_dragging_ = true;
        thumb_start_y_ = press_client_.y;
        thumb_start_scroll_ = scroll_y_;
        SetCapture(hwnd_);
        return 0;
      }
      if (sb == 2) {
        // Click above/below thumb → page scroll.
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const int header = S(kHeaderH0);
        const int pad = S(kPad0);
        const int footer_h =
            (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180) &&
             !cells_.empty())
                ? S(24)
                : 0;
        const int view = (std::max)(
            0, static_cast<int>(rc.bottom) - header - pad - footer_h);
        const int track_top = header + S(hwnd_, 4);
        const int track_h =
            (std::max)(S(hwnd_, 8), static_cast<int>(rc.bottom) - track_top - S(hwnd_, 6));
        const int thumb_h =
            (std::max)(S(hwnd_, 24), track_h * view / (std::max)(1, content_h_));
        const int travel = (std::max)(1, track_h - thumb_h);
        const int max_scroll = (std::max)(1, content_h_ - view);
        int thumb_y = track_top + travel * scroll_y_ / max_scroll;
        ScrollbarPage(press_client_.y < thumb_y ? -1 : 1);
        return 0;
      }

      const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      // Explorer / Fences: click empty panel (or header/edge) clears selection.
      // Ctrl keeps selection for additive rubber-band.
      if (icon < 0 && !ctrl) {
        typeahead_.clear();
        ClearSelection();
        last_label_click_ = -1;
        last_label_click_tick_ = 0;
      }
      // Prefer icon over resize edge (bottom/side strips used to steal last-row
      // and edge-column clicks — Python clears resize when over an icon).
      if (icon >= 0) {
        dragging_ = false;
        drag_moved_ = false;
        rubber_ = false;
        rubber_additive_ = false;
        icon_press_ = true;
        icon_press_index_ = icon;
        // Explorer/Fences: Ctrl/Shift select on press so a following drag
        // includes the new target (public host already does this).
        // SelectRange/ToggleSelected already repaint — a second PresentLayered
        // here rendered and uploaded the whole fence twice per click.
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (shift && selection_anchor_ >= 0) {
          SelectRange(icon);
        } else if (ctrl) {
          ToggleSelected(icon);
        }
        SetCapture(hwnd_);
        return 0;
      }
      if (edge != Edge::None) {
        resizing_ = true;
        resize_edge_ = edge;
        GetWindowRect(hwnd_, &resize_start_rc_);
        GetCursorPos(&resize_start_pt_);
        SetCapture(hwnd_);
        return 0;
      }
      icon_press_ = false;
      icon_press_index_ = -1;
      if (press_client_.y >= S(kHeaderH0)) {
        if (collapsed_) {
          return 0;
        }
        rubber_ = true;
        rubber_additive_ = ctrl;
        dragging_ = false;
        rubber_a_ = rubber_b_ = press_client_;
        SetCapture(hwnd_);
        return 0;
      }
      if (position_locked_) {
        return 0;
      }
      rubber_ = false;
      dragging_ = true;
      drag_moved_ = false;
      POINT pt = press_client_;
      ClientToScreen(hwnd_, &pt);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      drag_start_rc_ = rc;
      drag_offset_.x = pt.x - rc.left;
      drag_offset_.y = pt.y - rc.top;
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE: {
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd_;
      TrackMouseEvent(&tme);
      // Fences Auto-hide: cancel pending collapse and expand on hover.
      if (auto_hide_) {
        KillTimer(hwnd_, kTimerAutoHide);
        if (collapsed_ && collapsible_ && !dragging_ && !resizing_ &&
            !icon_dragging_ && !rubber_ && !rename_edit_) {
          SetCollapsed(false, /*persist=*/false);
        }
      }
      if (fade_on_idle_ && fade_alpha_ != 255) {
        SetTimer(hwnd_, kTimerIdleFade, kIdleFadeIntervalMs, nullptr);
      }
      if (resizing_ && (wparam & MK_LBUTTON)) {
        const ULONGLONG now_rs = GetTickCount64();
        if (last_resize_ms_ != 0 && now_rs - last_resize_ms_ < 16) {
          return 0;
        }
        last_resize_ms_ = now_rs;
        UpdateHoverTip(-1);
        POINT pt{};
        GetCursorPos(&pt);
        const int dx = pt.x - resize_start_pt_.x;
        const int dy = pt.y - resize_start_pt_.y;
        int l = resize_start_rc_.left;
        int t = resize_start_rc_.top;
        int r = resize_start_rc_.right;
        int b = resize_start_rc_.bottom;
        const int ev = static_cast<int>(resize_edge_);
        if (ev & static_cast<int>(Edge::Left)) {
          l += dx;
        }
        if (ev & static_cast<int>(Edge::Right)) {
          r += dx;
        }
        if (ev & static_cast<int>(Edge::Top)) {
          t += dy;
        }
        if (ev & static_cast<int>(Edge::Bottom)) {
          b += dy;
        }
        if (r - l < kFenceMinW) {
          if (ev & static_cast<int>(Edge::Left)) {
            l = r - kFenceMinW;
          } else {
            r = l + kFenceMinW;
          }
        }
        if (b - t < kFenceMinH) {
          if (ev & static_cast<int>(Edge::Top)) {
            t = b - kFenceMinH;
          } else {
            b = t + kFenceMinH;
          }
        }
        // Live edge snap to monitor work area (Python snap_geometry on resize).
        RECT snapped{l, t, r, b};
        SnapRectToWorkArea(&snapped, 0);
        SetOverlayScreenPos(hwnd_, snapped.left, snapped.top,
                            snapped.right - snapped.left,
                            snapped.bottom - snapped.top, SWP_NOZORDER);
        // Keep owned height in lockstep so PresentLayered does not snap back.
        if (!collapsed_) {
          expanded_h_ = (std::max)(
              kFenceExpandedFloor,
              static_cast<int>(snapped.bottom - snapped.top));
        }
        return 0;
      }
      if (rubber_ && (wparam & MK_LBUTTON)) {
        UpdateHoverTip(-1);
        rubber_b_ = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        // Explorer: auto-scroll when the marquee nears the viewport edge.
        {
          RECT rc{};
          GetClientRect(hwnd_, &rc);
          const int header = S(kHeaderH0);
          const int margin = S(28);
          const int step = S(24);
          const int old_scroll = scroll_y_;
          if (rubber_b_.y < header + margin) {
            scroll_y_ -= step;
          } else if (rubber_b_.y > rc.bottom - margin) {
            scroll_y_ += step;
          }
          if (scroll_y_ != old_scroll) {
            ClampScroll();
            // Keep content-relative origin stable while cells reflow.
            rubber_a_.y += (old_scroll - scroll_y_);
            LayoutCells();
          }
        }
        // Live marquee like Explorer / Fences. Require a real rectangle so
        // click-jitter on blank does not re-select the nearest icon.
        const int bw = abs(rubber_b_.x - rubber_a_.x);
        const int bh = abs(rubber_b_.y - rubber_a_.y);
        // Explorer/public: either axis past threshold counts (thin marquees).
        if (bw >= kDragThreshold || bh >= kDragThreshold) {
          ApplyRubberBandSelection();
        }
        // PresentLayered() re-renders every cell (two text runs each) and
        // re-uploads the whole surface. At raw mouse rate that is hundreds of
        // full renders per second, so throttle it like the icon-drag path.
        const ULONGLONG now_ms = GetTickCount64();
        if (now_ms - last_rubber_present_ms_ >= kRubberPresentThrottleMs) {
          last_rubber_present_ms_ = now_ms;
          PresentLayered();
        }
        return 0;
      }
      if (rbutton_press_ && (wparam & MK_RBUTTON) && rbutton_icon_ >= 0 &&
          !rbutton_dragged_) {
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        if (abs(x - rbutton_press_pt_.x) >= kDragThreshold ||
            abs(y - rbutton_press_pt_.y) >= kDragThreshold) {
          if (content_locked_) {
            rbutton_press_ = false;
            rbutton_icon_ = -1;
            if (GetCapture() == hwnd_) {
              ReleaseCaptureSelf();
            }
            return 0;
          }
          // Explorer right-drag → OLE; sinks show Copy/Move/Create shortcut.
          rbutton_dragged_ = true;
          rbutton_press_ = false;
          std::vector<std::wstring> paths = SelectedPaths();
          if (paths.empty() &&
              rbutton_icon_ < static_cast<int>(cells_.size())) {
            paths.push_back(
                cells_[static_cast<size_t>(rbutton_icon_)].item.path);
          }
          rbutton_icon_ = -1;
          if (GetCapture() == hwnd_) {
            ReleaseCaptureSelf();
          }
          if (!paths.empty()) {
            if (!portal_path_.empty()) {
              ShellDoDragFiles(paths);
            } else {
              CommitDragOutPins(std::move(paths));
            }
          }
          return 0;
        }
      }
      if (icon_press_ && (wparam & MK_LBUTTON)) {
        UpdateHoverTip(-1);
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        if (abs(x - press_client_.x) >= kDragThreshold ||
            abs(y - press_client_.y) >= kDragThreshold) {
          BeginIconDrag(icon_press_index_);
        }
        return 0;
      }
      if (icon_dragging_ && (wparam & MK_LBUTTON)) {
        UpdateManualIconDrag(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
      }
      if (thumb_dragging_ && (wparam & MK_LBUTTON)) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd_, &pt);
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const int dy = pt.y - thumb_start_y_;
        const int header = S(kHeaderH0);
        const int pad = S(kPad0);
        const int footer_h =
            (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180) &&
             !cells_.empty())
                ? S(24)
                : 0;
        const int view = (std::max)(
            0, static_cast<int>(rc.bottom) - header - pad - footer_h);
        const int track_top = header + S(hwnd_, 4);
        const int track_h =
            (std::max)(S(hwnd_, 8), static_cast<int>(rc.bottom) - track_top - S(hwnd_, 6));
        const int thumb_h =
            (std::max)(S(hwnd_, 24), track_h * view / (std::max)(1, content_h_));
        const int max_scroll = (std::max)(1, content_h_ - view);
        const int travel = (std::max)(1, track_h - thumb_h);
        const int prev_scroll = scroll_y_;
        scroll_y_ = thumb_start_scroll_ + dy * max_scroll / travel;
        ClampScroll();
        if (scroll_y_ != prev_scroll) {
          const ULONGLONG now_th = GetTickCount64();
          if (last_thumb_ms_ == 0 || now_th - last_thumb_ms_ >= 16) {
            last_thumb_ms_ = now_th;
            LayoutCells();
            PresentLayered();
          }
        }
        return 0;
      }
      if (!dragging_ || !(wparam & MK_LBUTTON)) {
        const int mx = GET_X_LPARAM(lparam);
        const int my = GET_Y_LPARAM(lparam);
        const HeaderBtn hb = HitTestHeaderBtn(mx, my);
        const int th = (hb == HeaderBtn::None) ? HitTestTab(mx, my) : -1;
        const bool sb_h =
            (hb == HeaderBtn::None && th < 0 && HitTestScrollbar(mx, my) > 0);
        if (hb != header_hover_ || th != tab_hover_ ||
            sb_h != scrollbar_hover_) {
          header_hover_ = hb;
          tab_hover_ = th;
          scrollbar_hover_ = sb_h;
          hover_present_pending_ = true;
          if (hwnd_) {
            SetTimer(hwnd_, kTimerHoverFlush, kHoverRepaintThrottleMs, nullptr);
          }
        }
        const int hit = HitTestIcon(mx, my);
        if (hit != tip_index_) {
          UpdateHoverTip(hit);
        } else if (hover_present_pending_ && hwnd_) {
          const DWORD now = GetTickCount();
          if (last_hover_present_ms_ == 0 ||
              now - last_hover_present_ms_ >=
                  static_cast<DWORD>(kHoverRepaintThrottleMs)) {
            hover_present_pending_ = false;
            last_hover_present_ms_ = now;
            PresentLayered();
          }
        } else if (hit >= 0 && tip_) {
          POINT pt{};
          GetCursorPos(&pt);
          SendMessageW(tip_, TTM_TRACKPOSITION, 0,
                       MAKELPARAM(pt.x + S(12), pt.y + S(16)));
        }
        return 0;
      }
      UpdateHoverTip(-1);
      POINT pt{};
      GetCursorPos(&pt);
      RECT cur{};
      GetWindowRect(hwnd_, &cur);
      const int w = cur.right - cur.left;
      const int h = cur.bottom - cur.top;
      RECT next{pt.x - drag_offset_.x, pt.y - drag_offset_.y,
                pt.x - drag_offset_.x + w, pt.y - drag_offset_.y + h};
      // Live edge snap while dragging (Python fence_widget mouseMove).
      SnapRectToWorkArea(&next, 0);
      MoveOverlayScreen(hwnd_, next.left, next.top);
      drag_moved_ = true;
      return 0;
    }
    case WM_MOUSELEAVE:
      if (header_hover_ != HeaderBtn::None || tab_hover_ >= 0 ||
          scrollbar_hover_) {
        header_hover_ = HeaderBtn::None;
        tab_hover_ = -1;
        scrollbar_hover_ = false;
        hover_present_pending_ = true;
        if (hwnd_) {
          SetTimer(hwnd_, kTimerHoverFlush, kHoverRepaintThrottleMs, nullptr);
        }
      }
      UpdateHoverTip(-1);
      if (fade_on_idle_) {
        SetTimer(hwnd_, kTimerIdleFade, kIdleFadeIntervalMs, nullptr);
      }
      // Fences Auto-hide: short delay so title-button / menu hops don't flicker.
      if (auto_hide_ && !position_locked_ && !collapsed_ && collapsible_ &&
          !dragging_ && !resizing_ && !icon_dragging_ && !rubber_ &&
          !rename_edit_ && header_press_ == HeaderBtn::None) {
        SetTimer(hwnd_, kTimerAutoHide, 350, nullptr);
      }
      return 0;
    case WM_TIMER:
      if (wparam == kTimerIdleFade) {
        TickIdleFade();
        return 0;
      }
      if (wparam == kTimerAutoHide) {
        KillTimer(hwnd_, kTimerAutoHide);
        if (auto_hide_ && !position_locked_ && !collapsed_ && collapsible_ &&
            !dragging_ && !resizing_ && !icon_dragging_ && !rubber_ &&
            !rename_edit_ && !style_menu_open_ && !drop_preview_) {
          POINT pt{};
          GetCursorPos(&pt);
          RECT rc{};
          GetWindowRect(hwnd_, &rc);
          if (!PtInRect(&rc, pt)) {
            SetCollapsed(true, /*persist=*/false);
          }
        }
        return 0;
      }
if (wparam == kTimerDragScroll) {
        if (!icon_dragging_) {
          KillTimer(hwnd_, kTimerDragScroll);
          return 0;
        }
        // Cursor is parked against an edge: keep scrolling on every tick.
        POINT cur{};
        if (GetCursorPos(&cur) && ScreenToClient(hwnd_, &cur) &&
            ScrollIfAtDragEdge(cur.x, cur.y)) {
          drag_insert_ = InsertIndexAt(cur.x, cur.y);
          PresentLayered();
        }
        return 0;
      }
      if (wparam == kTimerHoverFlush) {
        // Fallback flush for a hover repaint throttled in UpdateHoverTip: if the
        // cursor stopped (or left the fence) before the throttle window opened,
        // paint the pending highlight now instead of losing it.
        KillTimer(hwnd_, kTimerHoverFlush);
        if (hover_present_pending_ && hwnd_) {
          hover_present_pending_ = false;
          last_hover_present_ms_ = GetTickCount();
          PresentLayered();
        }
        return 0;
      }
      if (wparam == kTimerShadowRender) {
        KillTimer(hwnd_, kTimerShadowRender);
        shadow_render_pending_ = false;
        // The resize stream has settled: render the shadow bitmap at the
        // final size now (forced — SyncShadow would otherwise defer it
        // again).
        shadow_render_force_ = true;
        SyncShadow();
        return 0;
      }
      break;
    case WM_EXITSIZEMOVE:
      // End of a modal size/move loop: do not wait out the debounce —
      // render the shadow at its final size right away.
      if (shadow_render_pending_) {
        KillTimer(hwnd_, kTimerShadowRender);
        shadow_render_pending_ = false;
        shadow_render_force_ = true;
        SyncShadow();
      }
      break;
    case WM_LBUTTONUP: {
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      // The gesture state below is consumed by this message: capture is
      // released last (via ReleaseCaptureSelf) so the synchronously sent
      // WM_CAPTURECHANGED cannot clear the flags first.
      if (header_press_ != HeaderBtn::None) {
        const HeaderBtn pressed = header_press_;
        header_press_ = HeaderBtn::None;
        header_hover_ = HitTestHeaderBtn(x, y);
        PresentLayered();
        if (header_hover_ == pressed && !dragging_ && !rubber_ &&
            !icon_dragging_ && !thumb_dragging_ && !resizing_) {
          ActivateHeaderBtn(pressed);
        }
        ReleaseCaptureSelf();
        return 0;
      }
      if (thumb_dragging_) {
        thumb_dragging_ = false;
        last_thumb_ms_ = 0;
        scrollbar_hover_ = HitTestScrollbar(x, y) > 0;
        // 补调 LayoutCells() 确保若最后一次 WM_MOUSEMOVE 被 16ms 节流跳过时，
        // 图标格子坐标与最新 scroll_y_ 严格对齐。
        LayoutCells();
        PresentLayered();
        ReleaseCaptureSelf();
        return 0;
      }
      if (icon_dragging_) {
        FinishManualIconDrag(x, y);
        ReleaseCaptureSelf();
        return 0;
      }
      if (rubber_) {
        rubber_ = false;
        const int bw = abs(rubber_b_.x - rubber_a_.x);
        const int bh = abs(rubber_b_.y - rubber_a_.y);
        // Click / tiny jitter on blank = deselect only (cleared on press).
        if (bw < kDragThreshold && bh < kDragThreshold && !rubber_additive_) {
          rubber_additive_ = false;
          ClearSelection();
          ReleaseCaptureSelf();
          return 0;
        }
        ApplyRubberBandSelection();
        rubber_additive_ = false;
        PresentLayered();
        ReleaseCaptureSelf();
        return 0;
      }
      if (resizing_) {
        resizing_ = false;
        last_resize_ms_ = 0;
        // 按松手瞬间光标位置补算最终边界，避免最后 0~16ms 被节流吞掉导致少拖几十像素。
        {
          POINT pt{};
          GetCursorPos(&pt);
          const int dx = pt.x - resize_start_pt_.x;
          const int dy = pt.y - resize_start_pt_.y;
          int l = resize_start_rc_.left;
          int t = resize_start_rc_.top;
          int r = resize_start_rc_.right;
          int b = resize_start_rc_.bottom;
          const int ev = static_cast<int>(resize_edge_);
          if (ev & static_cast<int>(Edge::Left)) l += dx;
          if (ev & static_cast<int>(Edge::Right)) r += dx;
          if (ev & static_cast<int>(Edge::Top)) t += dy;
          if (ev & static_cast<int>(Edge::Bottom)) b += dy;
          if (r - l < kFenceMinW) {
            if (ev & static_cast<int>(Edge::Left)) l = r - kFenceMinW;
            else r = l + kFenceMinW;
          }
          if (b - t < kFenceMinH) {
            if (ev & static_cast<int>(Edge::Top)) t = b - kFenceMinH;
            else b = t + kFenceMinH;
          }
          RECT rc{l, t, r, b};
          SnapRectToWorkArea(&rc, 0);

          // Honor exact user-dragged bounds without artificial discrete step jump
          int nw = (std::max)(kFenceMinW, static_cast<int>(rc.right - rc.left));
          int nh = (std::max)(kFenceMinH, static_cast<int>(rc.bottom - rc.top));
          if (ev & static_cast<int>(Edge::Bottom)) {
            // Snap to full icon row height to avoid cutting icons horizontally
            const int header = S(kHeaderH0);
            const int pad = S(kPad0);
            // Same footer condition as LayoutCellsTo; narrow/empty fences
            // have no footer band, so snapping must not reserve one.
            const int footer_h =
                (!collapsed_ && (nw - pad * 2) >= S(180) && !cells_.empty())
                    ? S(24)
                    : 0;
            // Snap to the nearest actual row boundary: rows vary with
            // caption lines, so a uniform pitch would overshoot one-line
            // rows. Beyond the laid-out rows, extrapolate at the maximum
            // row height. Chrome is header + content + pad + footer
            // (LayoutCellsTo view height), not pad on both ends.
            const int target = nh - header - pad - footer_h;
            int best_cum = 0;
            int cum = 0;
            const int max_row = view_mode_ == "list"
                                    ? S(kListRowH0)
                                    : (std::max)(1, CellHeightPx());
            const int est_rows =
                (std::max)(1, (target + max_row / 2) / max_row);
            const int total_rows = (std::max)(
                est_rows, static_cast<int>(grid_row_heights_.size()));
            for (int row = 0; row < total_rows; ++row) {
              cum += (view_mode_ != "list" &&
                      row < static_cast<int>(grid_row_heights_.size()))
                         ? grid_row_heights_[static_cast<size_t>(row)]
                         : max_row;
              if (best_cum == 0 ||
                  std::abs(cum - target) < std::abs(best_cum - target)) {
                best_cum = cum;
              }
            }
            const int snapped_h = header + pad + footer_h + best_cum;
            if (best_cum > 0 && std::abs(nh - snapped_h) <= 24) {
              nh = snapped_h;
            }
          }
          if (ev & static_cast<int>(Edge::Left)) {
            rc.left = rc.right - nw;
          } else {
            rc.right = rc.left + nw;
          }
          if (ev & static_cast<int>(Edge::Top)) {
            rc.top = rc.bottom - nh;
          } else {
            rc.bottom = rc.top + nh;
          }
          SnapRectToWorkArea(&rc, 0);

          if (!collapsed_) {
            expanded_h_ = (std::max)(kFenceExpandedFloor, static_cast<int>(rc.bottom - rc.top));
          }
          SetOverlayScreenPos(hwnd_, rc.left, rc.top, rc.right - rc.left,
                              collapsed_ ? S(kCollapsedH0) : expanded_h_,
                              SWP_NOZORDER);
        }
        resize_edge_ = Edge::None;
        AttachToDesktopLayer();
        PresentLayered();
        // Final snap + sibling resolve (same path as drag-end).
        if (on_geometry_moved_) {
          on_geometry_moved_(this);
        } else if (on_moved_) {
          on_moved_(this);
        }
        ReleaseCaptureSelf();
        return 0;
      }
      if (icon_press_) {
        const int idx = icon_press_index_;
        icon_press_ = false;
        icon_press_index_ = -1;
        // Commit if release stays on the same cell, or never left the drag
        // threshold (small slip off glyph/padding still counts as a click).
        if (idx >= 0 && (HitTestIcon(x, y) == idx || !drag_moved_)) {
          const bool was_selected = IsSelected(idx);
          const DWORD now = GetTickCount();
          const UINT dbl = GetDoubleClickTime();
          if (idx == last_icon_click_ &&
              now - last_icon_click_tick_ <= dbl) {
            last_icon_click_ = -1;
            last_icon_click_tick_ = 0;
            // Alt+dblclick → Properties; Shift+dblclick → open externally.
            if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
              SelectOnly(idx);
              ShowShellPathsProperties(hwnd_, SelectedPaths());
              ReleaseCaptureSelf();
              return 0;
            }
            const bool external =
                (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            OpenItem(idx, external);
            ReleaseCaptureSelf();
            return 0;
          }
          last_icon_click_ = idx;
          last_icon_click_tick_ = now;
          const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
          const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
          // Ctrl/Shift already applied on LBUTTONDOWN (drag sees new selection).
          if (ctrl || shift) {
            ReleaseCaptureSelf();
            return 0;
          }
          if (was_selected) {
            // Explorer-style slow rename: require TWO DISTINCT clicks on the
            // NAME area of the same item. The first name click only records
            // intent; the second starts inline editing. A glyph click (or a
            // selection made by another means) must not arm rename.
            RECT label{};
            const bool on_label =
                show_labels_ &&
                IconLabelRect(static_cast<size_t>(idx), &label) &&
                x >= label.left && x < label.right && y >= label.top &&
                y < label.bottom;
            if (on_label && last_label_click_ == idx &&
                now - last_label_click_tick_ <= 5000) {
              last_label_click_ = -1;
              last_label_click_tick_ = 0;
              BeginInlineRename();
            } else {
              last_label_click_ = on_label ? idx : -1;
              last_label_click_tick_ = on_label ? now : 0;
            }
          } else {
            SelectOnly(idx);
            last_label_click_ = -1;
            last_label_click_tick_ = 0;
          }
        }
        ReleaseCaptureSelf();
        return 0;
      }
      if (dragging_) {
        dragging_ = false;
        if (!drag_moved_) {
          ClearSelection();
        }
        if (drag_moved_) {
          AttachToDesktopLayer();
          if (on_geometry_moved_) {
            on_geometry_moved_(this);
          } else if (on_moved_) {
            RECT rc{};
            GetWindowRect(hwnd_, &rc);
            SnapRectToWorkArea(&rc, 0);
            MoveOverlayScreen(hwnd_, rc.left, rc.top);
            on_moved_(this);
          }
        }
        ReleaseCaptureSelf();
        return 0;
      }
      ReleaseCaptureSelf();
      return 0;
    }
    case WM_RBUTTONDOWN: {
      SetFenceKeyTarget(hwnd_);
      if (on_activated_) {
        on_activated_(this);
      }
      if (rename_edit_) {
        FinishInlineRename(true, /*focus_loss=*/true);
      }
      // Match Explorer: right-press on empty cancels rubber / keeps chrome clean.
      if (rubber_) {
        rubber_ = false;
        rubber_additive_ = false;
        ReleaseCaptureSelf();
        PresentLayered();
      }
      rbutton_press_ = true;
      rbutton_dragged_ = false;
      rbutton_press_pt_ = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      rbutton_icon_ = HitTestIcon(rbutton_press_pt_.x, rbutton_press_pt_.y);
      if (rbutton_icon_ >= 0) {
        if (!IsSelected(rbutton_icon_)) {
          SelectOnly(rbutton_icon_);
          PresentLayered();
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
      if (GetCapture() == hwnd_) {
        ReleaseCaptureSelf();
      }
      if (was_drag) {
        return 0;  // OLE right-drag already handled drop / cancel
      }
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const int icon = HitTestIcon(pt.x, pt.y);
      ClientToScreen(hwnd_, &pt);
      if (icon >= 0) {
        // ShowIconMenu keeps multi-select when the clicked item is already selected.
        ShowIconMenu(icon, pt);
      } else {
        ShowFenceMenu(pt);
      }
      if (auto_hide_ && !position_locked_ && !collapsed_ && collapsible_ &&
          hwnd_ && IsWindow(hwnd_)) {
        POINT cur{};
        RECT wrc{};
        if (GetCursorPos(&cur) && GetWindowRect(hwnd_, &wrc) &&
            !PtInRect(&wrc, cur)) {
          SetTimer(hwnd_, kTimerAutoHide, 350, nullptr);
        }
      }
      return 0;
    }
    case WM_CAPTURECHANGED: {
      // ReleaseCapture sends this synchronously from our own gesture teardown;
      // only a genuine external steal should cancel the in-flight gesture.
      if (self_releasing_capture_) {
        return 0;
      }
      if (reinterpret_cast<HWND>(lparam) != hwnd_) {
        KillTimer(hwnd_, kTimerDragScroll);
        const bool need_repaint =
            rubber_ || icon_dragging_ || header_press_ != HeaderBtn::None;
        dragging_ = false;
        drag_moved_ = false;
        resizing_ = false;
        resize_edge_ = Edge::None;
        thumb_dragging_ = false;
        rubber_ = false;
        rubber_additive_ = false;
        icon_press_ = false;
        icon_press_index_ = -1;
        icon_dragging_ = false;
        drag_paths_.clear();
        drag_indices_.clear();
        drag_insert_ = -1;
        drag_left_ = false;
        rbutton_press_ = false;
        rbutton_dragged_ = false;
        rbutton_icon_ = -1;
        header_press_ = HeaderBtn::None;
        if (need_repaint) {
          PresentLayered();
        }
      }
      return 0;
    }
    case WM_LBUTTONDBLCLK: {
      const int x = GET_X_LPARAM(lparam);
      const int y = GET_Y_LPARAM(lparam);
      const int icon = HitTestIcon(x, y);
      if (icon >= 0) {
        last_icon_click_ = -1;
        last_icon_click_tick_ = 0;
        // Alt+dblclick → Properties; Shift+dblclick → open externally;
        // Ctrl+dblclick → new window (handled inside OpenItem).
        if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
          SelectOnly(icon);
          ShowShellPathsProperties(hwnd_, SelectedPaths());
          return 0;
        }
        const bool external = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        OpenItem(icon, external);
        return 0;
      }
      if (y < S(kHeaderH0) && HitTestEdge(x, y) == Edge::None &&
          HitTestHeaderBtn(x, y) == HeaderBtn::None &&
          HitTestTab(x, y) < 0) {
        // Ctrl+title dblclick on portal → Explorer open current folder (Fences).
        if (!portal_path_.empty() &&
            (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
          ExploreShellPath(PortalBrowsePath());
          return 0;
        }
        // Title double-click toggles collapse (rename stays in context menu).
        ToggleCollapsed();
      }
      return 0;
    }
    case WM_MBUTTONUP: {
      // Explorer: middle-click folder → new window; files open normally.
      const int icon =
          HitTestIcon(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (icon >= 0 && icon < static_cast<int>(cells_.size()) &&
          !cells_[static_cast<size_t>(icon)].item.path.empty()) {
        if (!IsSelected(icon)) {
          SelectOnly(icon);
        }
        ExploreShellPath(cells_[static_cast<size_t>(icon)].item.path);
      }
      return 0;
    }
    case WM_XBUTTONUP: {
      // Explorer / browser: XBUTTON1 Back → up; XBUTTON2 Forward → restore.
      if (GET_XBUTTON_WPARAM(wparam) == XBUTTON1) {
        if (PortalGoUp()) {
          typeahead_.clear();
          if (on_refresh_) {
            on_refresh_(this);
          }
        }
        return TRUE;
      }
      if (GET_XBUTTON_WPARAM(wparam) == XBUTTON2) {
        if (PortalGoForward()) {
          typeahead_.clear();
          if (on_refresh_) {
            on_refresh_(this);
          }
        }
        return TRUE;
      }
      break;
    }
    case WM_DESTROY:
      tip_ = nullptr;
      tip_index_ = -1;
      // The shadow sibling must die with the fence (Destroy() also calls
      // this; idempotent). DestroyShadowWindow latches shadow_destroying_,
      // so SyncShadow/EnsureShadowWindow refuse to run from here on and a
      // late position message during teardown cannot resurrect it.
      DestroyShadowWindow();
      // A popup EDIT outlives its owner's HWND: destroy it here or it floats
      // over the desktop after the fence is removed.
      FinishInlineRename(false);
      CloseFilterEdit();
      ClearIcons();
      if (drop_target_) {
        RevokePathDropTarget(hwnd_);
        drop_target_->Release();
        drop_target_ = nullptr;
      }
      ReleaseFonts();
      ReleaseLayerBuffer();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void FenceWindow::Paint(HDC hdc) {
  int lw = 0;
  int lh = 0;
  if (!ResolveLayerSize(&lw, &lh)) {
    return;
  }
  RECT rc{0, 0, lw, lh};

  const int header = S(kHeaderH0);
  const int pad = S(kPad0);
  const bool list = view_mode_ == "list";
  const int cell_w = CellWidthPx();
  const int icon = IconSizePx();
  const int font_px = S(list ? 13 : 12);
  const int title_px = S(14);

  SetGraphicsMode(hdc, GM_COMPATIBLE);
  Gdiplus::Graphics g(hdc);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
  g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
  g.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
  // Grid-fit grayscale AA stays sharp on a layered (premultiplied) surface.
  // ClearType assumes an opaque background and fringes here.
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
  g.SetTextContrast(4);

  EnsureFonts(title_px, font_px, S(11));
  EnsureFooterFormat();
  EnsurePaintFormats();
  // 琉璃 2026-12 起是浅色契约（深色标题），不再有白字特例：
  // 所有预设统一用 preset 的 title 色。
  Gdiplus::SolidBrush title_brush(
      Gdiplus::Color(255, GetRValue(title_color_), GetGValue(title_color_),
                     GetBValue(title_color_)));
  const int title_top = 0;
  RECT collapse_rc{}, lock_rc{}, dissolve_rc{}, portal_up_rc{};
  HeaderBtnRects(&collapse_rc, &lock_rc, &dissolve_rc, &portal_up_rc);
  const int title_left = TitleTextLeftPx(lw, portal_up_rc);
  const int chrome_right = [&]() {
    int leftmost = rc.right;
    auto consider = [&](const RECT& r) {
      if (r.right > r.left && r.left < leftmost) {
        leftmost = r.left;
      }
    };
    consider(collapse_rc);
    consider(lock_rc);
    consider(dissolve_rc);
    return (std::max)(title_left, leftmost - S(6));
  }();
  if (show_title_) {
    // Ornament badge （标题左侧徽记位）: theme PNG at 30×30 (@96dpi, DPI
    // tier 30/60/90), optically centred on the header line; title/tab
    // strip already yielded via TitleTextLeftPx. No hit region of its
    // own — clicks fall through to the header drag area. Collapsed fences
    // keep it (the ornament is the collapsed fence's identity mark).
    // Asset missing → fall back to the preset's title dot （环点/印章/圆点）
    // in the same slot, never a blank hole.
    {
      const int box = OrnamentBoxPx(lw);
      if (box > 0) {
        const int base_x =
            (portal_up_rc.right > portal_up_rc.left)
                ? portal_up_rc.right + S(4)
                : S(14);
        const float bx = static_cast<float>(base_x);
        const float by = (static_cast<float>(header) - box) * 0.5f;
        Gdiplus::Bitmap* bmp = OrnamentBitmap(ornament_id_, box);
        if (bmp) {
          g.DrawImage(bmp, bx, by, static_cast<float>(box),
                      static_cast<float>(box));
        } else {
          const Gdiplus::Color oc = ArgbColor(ornament_color_);
          const float cx = bx + box * 0.5f;
          const float cy = by + box * 0.5f;
          if (title_dot_ == FenceTitleDot::kRing) {
            const float d = static_cast<float>(S(11));
            Gdiplus::Pen ring(oc, static_cast<float>(S(2)));
            g.DrawEllipse(&ring, cx - d * 0.5f, cy - d * 0.5f, d, d);
            Gdiplus::SolidBrush dot(oc);
            const float dd = static_cast<float>(S(3));
            g.FillEllipse(&dot, cx - dd * 0.5f, cy - dd * 0.5f, dd, dd);
          } else if (title_dot_ == FenceTitleDot::kSeal) {
            const float d = static_cast<float>(S(14));
            Gdiplus::GraphicsPath seal;
            const float r = static_cast<float>(S(3)) * 2.f;
            seal.AddArc(cx - d * 0.5f, cy - d * 0.5f, r, r, 180.f, 90.f);
            seal.AddArc(cx + d * 0.5f - r, cy - d * 0.5f, r, r, 270.f, 90.f);
            seal.AddArc(cx + d * 0.5f - r, cy + d * 0.5f - r, r, r, 0.f,
                        90.f);
            seal.AddArc(cx - d * 0.5f, cy + d * 0.5f - r, r, r, 90.f, 90.f);
            seal.CloseFigure();
            Gdiplus::SolidBrush fill(oc);
            g.FillPath(&fill, &seal);
            Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
            g.DrawString(L"瓷", -1, footer_font_,
                         Gdiplus::RectF(cx - d * 0.5f, cy - d * 0.5f, d, d),
                         paint_fmt_cc_, &white);
          } else if (title_dot_ == FenceTitleDot::kSquare) {
            const float d = static_cast<float>(S(9));
            Gdiplus::SolidBrush fill(oc);
            g.FillRectangle(&fill, cx - d * 0.5f, cy - d * 0.5f, d, d);
          } else {
            const float d = static_cast<float>(S(9));
            Gdiplus::SolidBrush fill(oc);
            g.FillEllipse(&fill, cx - d * 0.5f, cy - d * 0.5f, d, d);
          }
        }
      }
    }
    const BYTE ar = GetRValue(accent_);
    const BYTE ag = GetGValue(accent_);
    const BYTE ab = GetBValue(accent_);
    if (tab_entries_.size() >= 2) {
      // Tabbed fence: modern segmented pill tabs with active accent bar & hover.
      std::vector<RECT> tabs;
      TabStripRects(&tabs);
      const Gdiplus::StringFormat& tf = *paint_fmt_tab_;
      for (size_t i = 0; i < tabs.size() && i < tab_entries_.size(); ++i) {
        const RECT& r = tabs[i];
        const bool on = tab_entries_[i].active;
        const bool hov = (!on && tab_hover_ == static_cast<int>(i));
        Gdiplus::RectF rf(static_cast<Gdiplus::REAL>(r.left),
                          static_cast<Gdiplus::REAL>(r.top),
                          static_cast<Gdiplus::REAL>(r.right - r.left),
                          static_cast<Gdiplus::REAL>(r.bottom - r.top));
        if (rf.Width < 2.f || rf.Height < 2.f) {
          continue;
        }
        Gdiplus::GraphicsPath path;
        const float rad = (std::min)(
            {static_cast<float>(S(hwnd_, tab_radius_ * 2)), rf.Width,
             rf.Height});
        path.AddArc(rf.X, rf.Y, rad, rad, 180.f, 90.f);
        path.AddArc(rf.GetRight() - rad, rf.Y, rad, rad, 270.f, 90.f);
        path.AddArc(rf.GetRight() - rad, rf.GetBottom() - rad, rad, rad, 0.f,
                    90.f);
        path.AddArc(rf.X, rf.GetBottom() - rad, rad, rad, 90.f, 90.f);
        path.CloseFigure();
        if (on) {
          // 选中标签按效果图分浅/深两套语言：浅色主题（云白/青瓷/琉璃）=
          // 近白胶囊 + 底部强调色 2px 亮条 + 深色字；深色预设 = 强调色
          // 低饱和填充（alpha 95→70 渐变）+ 亮条 + 近白字（title 色）。
          // 琉璃旧白玻璃分支已删——它现在是浅色契约，走浅色分支。
          Gdiplus::Color c_top = light_panel_
              ? Gdiplus::Color(240, 255, 255, 255)
              : Gdiplus::Color(95,
                               static_cast<BYTE>((ar * 3 + 255 * 2) / 5),
                               static_cast<BYTE>((ag * 3 + 255 * 2) / 5),
                               static_cast<BYTE>((ab * 3 + 255 * 2) / 5));
          Gdiplus::Color c_bot = light_panel_
              ? Gdiplus::Color(215, 248, 250, 252)
              : Gdiplus::Color(70, ar, ag, ab);
          Gdiplus::LinearGradientBrush chip(
              Gdiplus::PointF(rf.X, rf.Y),
              Gdiplus::PointF(rf.X, rf.GetBottom()), c_top, c_bot);
          // CSS-alpha surface: linear blend (gamma fix, see panel chrome).
          g.SetCompositingQuality(Gdiplus::CompositingQualityAssumeLinear);
          g.FillPath(&chip, &path);
          Gdiplus::Pen rim(
              light_panel_ ? Gdiplus::Color(90, ar, ag, ab)
                           : Gdiplus::Color(140,
                                            static_cast<BYTE>((ar + 255) / 2),
                                            static_cast<BYTE>((ag + 255) / 2),
                                            static_cast<BYTE>((ab + 255) / 2)),
              1.0f * static_cast<float>(S(100)) / 100.f);
          g.DrawPath(&rim, &path);
          g.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
          // Bottom luminous accent bar inside active tab
          const float bar_u = static_cast<float>(S(100)) / 100.f;
          const float bar_w = (std::max)(12.f * bar_u, rf.Width * 0.36f);
          const float bar_x = rf.X + (rf.Width - bar_w) * 0.5f;
          const float bar_y = rf.GetBottom() - 2.5f * bar_u;
          Gdiplus::Pen bar_pen(Gdiplus::Color(235, ar, ag, ab), 2.0f * bar_u);
          bar_pen.SetStartCap(Gdiplus::LineCapRound);
          bar_pen.SetEndCap(Gdiplus::LineCapRound);
          g.DrawLine(&bar_pen, bar_x, bar_y, bar_x + bar_w, bar_y);
        } else {
          // Unselected tabs get the preset's plate at 55% strength
          // (页签淡底仍用 plate；图标格已去底衬，见下方 paint_cell),
          // hover deepens it.
          {
            const Gdiplus::Color pc = ArgbColor(plate_);
            // 静止底 alpha 下限：深色三套 plate α26–33 的 55% 只有
            // 14–18，未选中页签近乎无底、只剩文字浮在面板上；抬到
            // 26（浅色 22）仍远弱于选中底与 hover（+40）。
            const int pa =
                (std::max)(pc.GetA() * 55 / 100, light_panel_ ? 22 : 26) +
                (hov ? 40 : 0);
            Gdiplus::SolidBrush chip(Gdiplus::Color(
                static_cast<BYTE>((std::min)(255, pa)), pc.GetR(), pc.GetG(),
                pc.GetB()));
          // CSS-alpha surface: blend linearly, or Paint's gamma-corrected
          // compositing amplifies the dark presets' faint wash into a
          // solid tile.
          g.SetCompositingQuality(Gdiplus::CompositingQualityAssumeLinear);
          g.FillPath(&chip, &path);
          if (hov) {
            Gdiplus::Pen hpen(
                light_panel_ ? Gdiplus::Color(40, 34, 48, 62)
                             : Gdiplus::Color(65, 255, 255, 255),
                1.0f * static_cast<float>(S(100)) / 100.f);
            g.DrawPath(&hpen, &path);
          }
          g.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
          }
        }
        // Resting ink α215 (was 190): unselected tab labels sat at
        // 3.51:1 (cloud) / 3.63 (celadon) / 4.19 (sunset) worst-case
        // panel-only; 215 lifts them to 4.18/4.45/4.84 while staying
        // visibly below hover (235) and selected (255). 琉璃 relies
        // on the halo below, as before.
        Gdiplus::SolidBrush ink(
            Gdiplus::Color(on ? 255 : (hov ? 235 : 215),
                           GetRValue(title_color_), GetGValue(title_color_),
                           GetBValue(title_color_)));
        // 标签左右内缩：旧口径整胶囊宽绘制，长标签省略号贴到圆角
        // 边缘；内缩 S(8) 与岛行文字右预留同口径。
        Gdiplus::RectF rf_text = rf;
        rf_text.X += static_cast<float>(S(8));
        rf_text.Width =
            (std::max)(1.f, rf.Width - static_cast<float>(S(16)));
        if (!on && light_panel_ && alpha_mid_ <= 170) {
          // Unselected tab label sits on a faint plate wash: same halo
          // ring as the title/captions (AUDIT5 A7).
          const BYTE halo_alpha = alpha_mid_ <= 60 ? 128 : 90;
          Gdiplus::SolidBrush halo_br(
              Gdiplus::Color(halo_alpha, 255, 255, 255));
          const float offs[4][2] = {
              {-1.f, 0.f}, {1.f, 0.f}, {0.f, -1.f}, {0.f, 1.f}};
          for (const auto& o : offs) {
            Gdiplus::RectF hb = rf_text;
            hb.X += o[0];
            hb.Y += o[1];
            g.DrawString(tab_entries_[i].label.c_str(), -1, title_font_, hb,
                         &tf, &halo_br);
          }
        }
        g.DrawString(tab_entries_[i].label.c_str(), -1, title_font_, rf_text,
                     &tf, &ink);
      }
    } else {
      // Title left-aligned after the ornament badge (title_left already
      // yielded the badge slot; narrow fences <200px get the 22px inset
      // with no badge). Collapsed count badge reserves its width at the
      // region's right end so the title never slides under it.
      const std::wstring caption = DisplayTitle();
      int badge_filled = 0;
      float badge_w = 0.f;
      if (collapsed_) {
        for (const auto& c : cells_) {
          if (!c.item.path.empty()) {
            ++badge_filled;
          }
        }
        if (badge_filled > 0 &&
            chrome_right - title_left > S(hwnd_, 96)) {
          badge_w =
              static_cast<float>(S(hwnd_, badge_filled >= 10 ? 24 : 18));
        }
      }
      const float title_right =
          static_cast<float>(chrome_right) -
          (badge_w > 0.f ? badge_w + static_cast<float>(S(hwnd_, 8))
                         : 0.f);
      const Gdiplus::StringFormat& title_fmt_left = *paint_fmt_title_;
      Gdiplus::RectF title_box(
          static_cast<float>(title_left),
          static_cast<Gdiplus::REAL>(title_top),
          (std::max)(0.f, title_right - static_cast<float>(title_left)),
          static_cast<Gdiplus::REAL>(header));
      // Soft shadow for readability on glass (360-like caption).
      // High-transparency light themes get the same white halo ring as
      // icon captions (AUDIT5 A7: glass title over a black wallpaper is
      // 1.18:1 panel-only; the halo neighbourhood is ~5.4:1, and the
      // ring is invisible on light wallpapers).
      if (light_panel_ && alpha_mid_ <= 170) {
        const BYTE halo_alpha = alpha_mid_ <= 60 ? 128 : 90;
        Gdiplus::SolidBrush halo_br(
            Gdiplus::Color(halo_alpha, 255, 255, 255));
        const float offs[8][2] = {{-1.f, 0.f}, {1.f, 0.f},  {0.f, -1.f},
                                  {0.f, 1.f},  {-1.f, -1.f}, {1.f, -1.f},
                                  {-1.f, 1.f}, {1.f, 1.f}};
        for (const auto& o : offs) {
          Gdiplus::RectF hb = title_box;
          hb.X += o[0];
          hb.Y += o[1];
          g.DrawString(caption.c_str(), -1, title_font_, hb, &title_fmt_left,
                       &halo_br);
        }
      } else {
        Gdiplus::SolidBrush shadow_br(Gdiplus::Color(
            light_panel_ ? 40 : 90,
            light_panel_ ? 255 : 0, light_panel_ ? 255 : 0,
            light_panel_ ? 255 : 0));
        Gdiplus::RectF shadow_box = title_box;
        shadow_box.Y += 1.f;
        g.DrawString(caption.c_str(), -1, title_font_, shadow_box,
                     &title_fmt_left, &shadow_br);
      }
      g.DrawString(caption.c_str(), -1, title_font_, title_box,
                   &title_fmt_left, &title_brush);
      // When collapsed, show a subtle item-count pill badge next to
      // header buttons (width already reserved out of the title region).
      if (badge_w > 0.f) {
        const std::wstring cnt_str = std::to_wstring(badge_filled);
        const float bh = static_cast<float>(S(hwnd_, 16));
        const float bw = badge_w;
        const float bx = static_cast<float>(chrome_right) - bw - S(hwnd_, 2);
        const float by = (header - bh) * 0.5f;
        Gdiplus::GraphicsPath bp;
        bp.AddArc(bx, by, bh, bh, 90.f, 180.f);
        bp.AddArc(bx + bw - bh, by, bh, bh, 270.f, 180.f);
        bp.CloseFigure();
        // Light alpha 20 (was 36): the accent wash darkened celadon's
        // badge enough to drop its count ink to 4.16:1 worst-case;
        // 20 keeps the pill visible at 4.82:1 (cloud/glass higher).
        Gdiplus::SolidBrush bfill(
            light_panel_ ? Gdiplus::Color(20, ar, ag, ab)
                         : Gdiplus::Color(64, ar, ag, ab));
        g.FillPath(&bfill, &bp);
        const Gdiplus::StringFormat& bfmt = *paint_fmt_cc_;
        Gdiplus::RectF brf(bx, by, bw, bh);
        g.DrawString(cnt_str.c_str(), -1, footer_font_, brf, &bfmt,
                     &title_brush);
      }
    }
  }
  // Title-bar icons only (no text): collapse · lock · delete. Edit stays in settings.
  // Glyph geometry is authored @96dpi and scaled by u (audit #37: the
  // backing circle already scaled via S(11) but the glyphs inside it were
  // fixed px, so they shrank relative to the button at 150/200% DPI).
  // Hit rects (HeaderBtnRects) are unchanged — paint-only scaling.
  {
    const float u = static_cast<float>(S(100)) / 100.f;
    auto mid = [](const RECT& r) {
      return Gdiplus::PointF(
          (r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
    };
    auto draw_btn_backing = [&](const RECT& r, HeaderBtn kind) {
      if (r.right <= r.left) {
        return;
      }
      const bool hov = (header_hover_ == kind);
      const bool prs = (header_press_ == kind);
      const auto c = mid(r);
      const float br = (std::min)(static_cast<float>(S(hwnd_, 11)),
                                  (r.bottom - r.top) * 0.45f);
      if (kind == HeaderBtn::Dissolve && (hov || prs)) {
        Gdiplus::SolidBrush danger_bg(
            Gdiplus::Color(prs ? 220 : 175, 239, 68, 68));
        g.FillEllipse(&danger_bg, c.X - br, c.Y - br, br * 2.0f, br * 2.0f);
        Gdiplus::Pen danger_rim(Gdiplus::Color(160, 255, 255, 255), 1.0f * u);
        g.DrawEllipse(&danger_rim, c.X - br, c.Y - br, br * 2.0f, br * 2.0f);
      } else if (hov || prs) {
        // Lume 微玻璃圆形按钮：悬停/按下浮现通透玻璃光晕 + 1px 折射亮边
        const BYTE alpha = prs ? (light_panel_ ? 92 : 76)
                               : (light_panel_ ? 64 : 46);
        Gdiplus::SolidBrush chip_bg(Gdiplus::Color(alpha, 255, 255, 255));
        g.FillEllipse(&chip_bg, c.X - br, c.Y - br, br * 2.0f, br * 2.0f);
        Gdiplus::Pen chip_rim(
            Gdiplus::Color(light_panel_ ? 145 : 135, 255, 255, 255), 1.0f * u);
        g.DrawEllipse(&chip_rim, c.X - br, c.Y - br, br * 2.0f, br * 2.0f);
      } else {
        // 常态极轻柔微玻璃圆底，保证按钮边界清晰但不抢视觉
        Gdiplus::SolidBrush idle_bg(
            Gdiplus::Color(light_panel_ ? 24 : 16, 255, 255, 255));
        g.FillEllipse(&idle_bg, c.X - br, c.Y - br, br * 2.0f, br * 2.0f);
        Gdiplus::Pen idle_rim(
            Gdiplus::Color(light_panel_ ? 58 : 34, 255, 255, 255), 0.9f * u);
        g.DrawEllipse(&idle_rim, c.X - br, c.Y - br, br * 2.0f, br * 2.0f);
      }
    };
    draw_btn_backing(portal_up_rc, HeaderBtn::PortalUp);
    draw_btn_backing(collapse_rc, HeaderBtn::Collapse);
    draw_btn_backing(lock_rc, HeaderBtn::Lock);
    draw_btn_backing(dissolve_rc, HeaderBtn::Dissolve);

    auto icon_color = [&](HeaderBtn kind) -> Gdiplus::Color {
      const bool hov = (header_hover_ == kind || header_press_ == kind);
      if (kind == HeaderBtn::Dissolve && hov) {
        return Gdiplus::Color(255, 255, 245, 245);
      }
      return Gdiplus::Color(hov ? 255 : 172, GetRValue(title_color_),
                            GetGValue(title_color_), GetBValue(title_color_));
    };
    // Gdiplus::Pen is non-copyable, so each glyph builds its own pen at
    // the scaled width instead of returning one from a helper.
    auto cap_round = [](Gdiplus::Pen& pen) {
      pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                     Gdiplus::DashCapRound);
    };
    // Portal up (Fences Folder Portal — left of title when drilled in).
    if (portal_up_rc.right > portal_up_rc.left) {
      Gdiplus::Pen pen(icon_color(HeaderBtn::PortalUp), 1.6f * u);
      cap_round(pen);
      const auto c = mid(portal_up_rc);
      const float s = 4.5f * u;
      g.DrawLine(&pen, c.X - s, c.Y + s * 0.2f, c.X, c.Y - s * 0.6f);
      g.DrawLine(&pen, c.X, c.Y - s * 0.6f, c.X + s, c.Y + s * 0.2f);
    }
    // Collapse chevron
    if (collapse_rc.right > collapse_rc.left) {
      Gdiplus::Pen pen(icon_color(HeaderBtn::Collapse), 1.6f * u);
      cap_round(pen);
      const auto c = mid(collapse_rc);
      const float s = 4.5f * u;
      if (collapsed_) {
        g.DrawLine(&pen, c.X - s, c.Y - s * 0.4f, c.X, c.Y + s * 0.5f);
        g.DrawLine(&pen, c.X, c.Y + s * 0.5f, c.X + s, c.Y - s * 0.4f);
      } else {
        g.DrawLine(&pen, c.X - s, c.Y + s * 0.4f, c.X, c.Y - s * 0.5f);
        g.DrawLine(&pen, c.X, c.Y - s * 0.5f, c.X + s, c.Y + s * 0.4f);
      }
    }
    // Padlock = position lock ONLY (the state this button toggles):
    // closed shackle + filled body when locked, open shackle + outline
    // body when not. Content lock no longer bends the shackle/keyhole
    // (audit #37 one-button-two-meanings); it is the separate accent dot
    // at the button's top-right corner, mirrored by the checked
    // 「锁定内容」 menu item. Dot stays inside the 22px hit rect
    // (centre +7.5u, radius 3u → right edge +10.5u < 11u half-width).
    if (lock_rc.right > lock_rc.left) {
      Gdiplus::Pen pen(icon_color(HeaderBtn::Lock), 1.6f * u);
      cap_round(pen);
      const auto c = mid(lock_rc);
      const float bw = 7.f * u, bh = 6.f * u;
      Gdiplus::RectF body(c.X - bw * 0.5f, c.Y - 0.5f * u, bw, bh);
      if (position_locked_) {
        g.FillRectangle(&title_brush, body);
      } else {
        g.DrawRectangle(&pen, body);
      }
      const Gdiplus::REAL sh_top = c.Y - 6.5f * u;
      const Gdiplus::REAL sh_bot = c.Y - 0.5f * u;
      if (position_locked_) {
        g.DrawArc(&pen, c.X - 3.2f * u, sh_top, 6.4f * u, 7.f * u, 200.f,
                  140.f);
      } else {
        g.DrawArc(&pen, c.X - 1.2f * u, sh_top, 6.4f * u, 7.f * u, 200.f,
                  140.f);
        g.DrawLine(&pen, c.X + 5.f * u, sh_bot - 1.f * u, c.X + 5.f * u,
                   sh_top + 2.f * u);
      }
      // Keyhole: knock-out (panel mid tone) on the filled body, title ink
      // on the outline body — same glyph either way, no second meaning.
      const Gdiplus::Color key_col =
          position_locked_
              ? Gdiplus::Color(220, GetRValue(bg_mid_), GetGValue(bg_mid_),
                               GetBValue(bg_mid_))
              : icon_color(HeaderBtn::Lock);
      Gdiplus::SolidBrush key_brush(key_col);
      g.FillEllipse(&key_brush, c.X - 1.1f * u, c.Y + 0.8f * u, 2.2f * u,
                    2.2f * u);
      Gdiplus::Pen key_pen(key_col, 1.6f * u);
      key_pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
                         Gdiplus::DashCapRound);
      g.DrawLine(&key_pen, c.X, c.Y + 2.5f * u, c.X, c.Y + 4.2f * u);
      if (content_locked_) {
        const COLORREF fill = theme_surface::ButtonFill(accent_);
        const COLORREF ink = theme_surface::OnAccentInk(fill);
        const float dcx = c.X + 7.5f * u;
        const float dcy = c.Y - 7.5f * u;
        const float dr = 3.f * u;
        Gdiplus::SolidBrush dot(Gdiplus::Color(255, GetRValue(fill),
                                               GetGValue(fill),
                                               GetBValue(fill)));
        g.FillEllipse(&dot, dcx - dr, dcy - dr, dr * 2.f, dr * 2.f);
        Gdiplus::Pen dot_rim(
            Gdiplus::Color(255, GetRValue(ink), GetGValue(ink),
                           GetBValue(ink)),
            1.0f * u);
        g.DrawEllipse(&dot_rim, dcx - dr, dcy - dr, dr * 2.f, dr * 2.f);
      }
    }
    // Delete = X
    if (dissolve_rc.right > dissolve_rc.left) {
      const bool hov = (header_hover_ == HeaderBtn::Dissolve ||
                        header_press_ == HeaderBtn::Dissolve);
      Gdiplus::Pen pen(icon_color(HeaderBtn::Dissolve),
                       (hov ? 1.7f : 1.6f) * u);
      cap_round(pen);
      const auto c = mid(dissolve_rc);
      const float s = 4.2f * u;
      g.DrawLine(&pen, c.X - s, c.Y - s, c.X + s, c.Y + s);
      g.DrawLine(&pen, c.X + s, c.Y - s, c.X - s, c.Y + s);
    }
  }
  if (collapsed_) {
    return;
  }

  const int footer_reserve =
      (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180) &&
       !cells_.empty())
          ? S(24)
          : 0;
  const int view =
      (std::max)(0, static_cast<int>(rc.bottom) - header - pad - footer_reserve);
  // Modern pill scrollbar with DPI scaling and hover/drag expansion.
  // Drawn AFTER the cells (invoked past ResetClip below): painting it
  // here let the rightmost column's icons cover the thumb's
  // right edge.
  auto draw_scrollbar = [&]() {
  if (content_h_ > view && view > 0) {
    const int track_top = header + S(hwnd_, 4);
    const int track_h =
        (std::max)(S(hwnd_, 8), static_cast<int>(rc.bottom) - track_top - S(hwnd_, 6));
    const int thumb_h =
        (std::max)(S(hwnd_, 24), track_h * view / (std::max)(1, content_h_));
    const int travel = (std::max)(1, track_h - thumb_h);
    const int max_scroll = (std::max)(1, content_h_ - view);
    int thumb_y = track_top + travel * scroll_y_ / max_scroll;
    if (thumb_y + thumb_h > track_top + track_h) {
      thumb_y = track_top + track_h - thumb_h;
    }
    const bool sb_active = scrollbar_hover_ || thumb_dragging_;
    const float pill_w =
        static_cast<float>(S(hwnd_, sb_active ? 6 : 4));
    const float pill_x =
        static_cast<float>(rc.right - kEdge - S(hwnd_, 3)) - pill_w;
    const float pill_y = static_cast<float>(thumb_y);
    const float pill_h = static_cast<float>(thumb_h);

    if (sb_active) {
      Gdiplus::GraphicsPath track_path;
      const float tr_h = static_cast<float>(track_h);
      const float tr_y = static_cast<float>(track_top);
      track_path.AddArc(pill_x, tr_y, pill_w, pill_w, 180.f, 180.f);
      track_path.AddArc(pill_x, tr_y + tr_h - pill_w, pill_w, pill_w, 0.f, 180.f);
      track_path.CloseFigure();
      Gdiplus::SolidBrush track_br(
          light_panel_ ? Gdiplus::Color(22, 34, 48, 62)
                       : Gdiplus::Color(26, 255, 255, 255));
      g.FillPath(&track_br, &track_path);
    }

    Gdiplus::GraphicsPath pill_path;
    pill_path.AddArc(pill_x, pill_y, pill_w, pill_w, 180.f, 180.f);
    pill_path.AddArc(pill_x, pill_y + pill_h - pill_w, pill_w, pill_w, 0.f, 180.f);
    pill_path.CloseFigure();

    const BYTE sb_alpha = thumb_dragging_
                              ? (light_panel_ ? 185 : 210)
                              : (scrollbar_hover_ ? (light_panel_ ? 145 : 175)
                                                  : (light_panel_ ? 95 : 125));
    Gdiplus::SolidBrush pill_br(Gdiplus::Color(
        sb_alpha, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)));
    g.FillPath(&pill_br, &pill_path);
  }
  };

  const int clip_bottom = (std::max)(header, static_cast<int>(rc.bottom) - footer_reserve);
  g.SetClip(Gdiplus::Rect(rc.left, header, rc.right - rc.left,
                          clip_bottom - header));

  Gdiplus::StringFormat& list_fmt = *paint_fmt_list_;
  // Idle grid: wrap up to 2 lines with ellipsis (Explorer / Fences style).
  Gdiplus::StringFormat& grid_fmt = *paint_fmt_grid_;
  // Selected: full name, no ellipsis — grow vertically like Explorer.
  Gdiplus::StringFormat& sel_fmt = *paint_fmt_sel_;

  const int line_h = font_px + S(5);
  const int max_sel_lines = 8;

  // Cut ghost opacity matches Python _CUT_GHOST_OPACITY ≈ 0.42.
  constexpr BYTE kCutOpacity = 107;
  // Resolve the cut set once per Present instead of per cell (was O(cell×cut)).
  const auto& cut_set = CutPathSet();

  // Pre-build caption brushes once per Present (avoid per-cell GDI+ churn).
  // 琉璃浅色契约后，图标文字与其他预设统一走 caption 色（旧白字特例已删）。
  Gdiplus::SolidBrush name_brush_normal(
      Gdiplus::Color(255, GetRValue(caption_color_), GetGValue(caption_color_),
                     GetBValue(caption_color_)));
  Gdiplus::SolidBrush name_brush_cut(
      Gdiplus::Color(kCutOpacity, GetRValue(caption_color_),
                     GetGValue(caption_color_), GetBValue(caption_color_)));
  Gdiplus::SolidBrush cap_shadow(
      Gdiplus::Color(light_panel_ ? 48 : 96,
                     light_panel_ ? 255 : 0, light_panel_ ? 255 : 0,
                     light_panel_ ? 255 : 0));
  // 去框后标签直接落在面板上：浅色高透主题（云白 αmid156 / 琉璃 45 /
  // 跟随壁纸浅态借云白 156）壁纸透出时深色字可能压在深色壁纸上，给标签
  // 一圈白晕兜底（AUDIT5 A7 分档加强：琉璃极透面板压纯黑壁纸时标题
  // 面板对比仅 1.18:1，光晕环 α128 八向后字形邻域 ≈5.4:1；云白
  // α90 后底止点邻域 ≈5.9:1。光晕在亮壁纸上白压白不可见，只在深
  // 壁纸上显形，不动主题 alpha 身份）。青瓷 αmid180 面板足够实、
  // 深色组 αmid>=202，均只保留上面原有的单向柔影，不加晕。判据用
  // alpha_mid_ 而非 style_id，跟随壁纸明暗切换自动跟随。
  const bool caption_halo = light_panel_ && alpha_mid_ <= 170;
  const BYTE halo_alpha = alpha_mid_ <= 60 ? 128 : 90;
  Gdiplus::SolidBrush cap_halo(Gdiplus::Color(halo_alpha, 255, 255, 255));
  Gdiplus::SolidBrush cap_halo_cut(
      Gdiplus::Color(static_cast<BYTE>(halo_alpha * 2 / 5), 255, 255, 255));
  // 标签绘制（grid/list 共用）：光晕 = 八向 1px 偏移半透明重绘（仅标签
  // 本身多 8 次 DrawString，无路径/缓存开销；剪切/拖拽幽灵态同步降
  // alpha），非光晕主题 = 原单向柔影。最后画正文。
  auto draw_caption = [&](const std::wstring& name, const Gdiplus::RectF& box,
                          Gdiplus::StringFormat* fmt,
                          Gdiplus::SolidBrush* brush, bool ghost) {
    if (caption_halo) {
      Gdiplus::SolidBrush* halo = ghost ? &cap_halo_cut : &cap_halo;
      const float d = 1.f;
      const float offs[8][2] = {{-d, 0.f}, {d, 0.f},  {0.f, -d}, {0.f, d},
                                {-d, -d},  {d, -d},   {-d, d},   {d, d}};
      for (const auto& o : offs) {
        Gdiplus::RectF hb = box;
        hb.X += o[0];
        hb.Y += o[1];
        g.DrawString(name.c_str(), -1, caption_font_, hb, fmt, halo);
      }
    } else {
      Gdiplus::RectF sb = box;
      sb.Y += 1.f;
      g.DrawString(name.c_str(), -1, caption_font_, sb, fmt, &cap_shadow);
    }
    g.DrawString(name.c_str(), -1, caption_font_, box, fmt, brush);
  };

  // Selection / focus / hover chrome brushes + pens, built once per Present.
  // PaintSelectionChrome used to allocate a SolidBrush + Pen per cell.
  // 图标格去底衬（2026-12-11 用户确认去框版）：常态不画 plate 底 /
  // plate_edge 描边 / 顶高光，图标+标签直接落在面板上；状态层级 =
  // 常态无框 < hover accent α64 淡晕（无描边）< 选中 α110 底 + α220
  // 描边，焦点 α52 底 + α110 环（键盘焦点指示，沿用校准值）。alpha
  // 均沿用今早底衬校准（c49ab1e），常态 plate 不再参与图标格绘制
  // （plate 字段保留：页签淡底与灵动岛/Dock 槽位仍用，见页签分支）。
  // 琉璃的选中框走强调色——近全透明面板上白框几乎不可见。
  // 状态描边笔宽随 DPI（旧恒 1.5px，200% 下相对图标细一半，与
  // 拖放边 S(2)/插入条 S(2) 口径不一致）。
  const float chrome_u = static_cast<float>(S(100)) / 100.f;
  Gdiplus::SolidBrush chrome_sel_brush(
      Gdiplus::Color(110, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)));
  Gdiplus::Pen chrome_sel_pen(
      Gdiplus::Color(220, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)),
      1.5f * chrome_u);
  Gdiplus::SolidBrush chrome_focus_brush(
      Gdiplus::Color(52, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)));
  Gdiplus::Pen chrome_focus_pen(
      Gdiplus::Color(110, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)),
      1.5f * chrome_u);
  Gdiplus::SolidBrush chrome_hover_brush(
      Gdiplus::Color(64, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)));
  chrome_sel_pen.SetLineJoin(Gdiplus::LineJoinRound);
  chrome_focus_pen.SetLineJoin(Gdiplus::LineJoinRound);
  // 多选时焦点锚点内环：焦点落在已选中格时旧口径完全不可见
  // （is_focus 限定 !is_sel），Shift 扩选的锚点无从分辨。单选
  // 不画，避免每次点击都多一圈双边框。环色走 caption 墨，与
  // accent 选中底形成明暗对比（六主题均成立）。
  Gdiplus::SolidBrush chrome_anchor_brush(Gdiplus::Color(0, 0, 0, 0));
  Gdiplus::Pen chrome_anchor_pen(
      Gdiplus::Color(170, GetRValue(caption_color_),
                     GetGValue(caption_color_), GetBValue(caption_color_)),
      1.5f * chrome_u);
  chrome_anchor_pen.SetLineJoin(Gdiplus::LineJoinRound);
  int chrome_sel_count = 0;
  for (char c : selected_) {
    if (c) {
      ++chrome_sel_count;
    }
  }

  // Selected-caption ink height cache. MeasureString with an 8-line box used to
  // run for every selected cell on every Present. Keyed by (hwnd, index, name,
  // label width, font px) so multiple fences do not thrash a shared static cache.
  struct SelInkKey {
    HWND hwnd;
    size_t index;
    std::wstring name;
    int label_w;
    int font_px;
  };
  static std::vector<std::pair<SelInkKey, int>> sel_ink_cache;
  if (sel_ink_cache.capacity() == 0) {
    sel_ink_cache.reserve(64);
  }
  auto cached_sel_ink = [&](size_t idx, const std::wstring& name, int lw,
                            int fpx, Gdiplus::Graphics& gfx) -> int {
    for (const auto& e : sel_ink_cache) {
      if (e.first.hwnd == hwnd_ && e.first.index == idx &&
          e.first.label_w == lw && e.first.font_px == fpx &&
          e.first.name == name) {
        return e.second;
      }
    }
    Gdiplus::RectF measure(
        0.f, 0.f, static_cast<Gdiplus::REAL>(lw),
        static_cast<Gdiplus::REAL>(line_h * max_sel_lines + 8));
    Gdiplus::RectF bound;
    gfx.MeasureString(name.c_str(), -1, caption_font_, measure, &sel_fmt,
                      &bound);
    const int h = static_cast<int>(bound.Height + 0.5f) + 2;
    if (sel_ink_cache.size() >= 128) {
      sel_ink_cache.clear();
    }
    sel_ink_cache.push_back({SelInkKey{hwnd_, idx, name, lw, fpx}, h});
    return h;
  };

  auto paint_cell = [&](size_t i, bool selected_pass) {
    if (i >= cells_.size()) {
      return;
    }
    const auto& cell = cells_[i];
    if (cell.item.path.empty()) {
      return;  // sparse seat — blank chrome only
    }
    const bool is_sel =
        i < selected_.size() && selected_[i] != 0;
    if (selected_pass != is_sel) {
      return;
    }
    const RECT& b = cell.bounds;
    if (b.bottom < header || b.top > rc.bottom) {
      return;
    }
    // Short-circuit: no cut/ghost set → skip the per-cell lowercase+alloc.
    const bool is_cut =
        !cut_set.empty() &&
        cut_set.find(LowerPath(cell.item.path)) != cut_set.end();
    bool is_drag_src = false;
    if (icon_dragging_) {
      for (int di : drag_indices_) {
        if (di == static_cast<int>(i)) {
          is_drag_src = true;
          break;
        }
      }
    }
    const bool is_hover =
        !is_sel && tip_index_ >= 0 &&
        static_cast<size_t>(tip_index_) == i;
    const bool is_focus =
        !is_sel && selection_focus_ == static_cast<int>(i);
    const bool is_anchor = is_sel && chrome_sel_count > 1 &&
                           selection_focus_ == static_cast<int>(i);
    // Source cells stay as faint placeholders while the cursor ghost moves
    // (Explorer / Fences-style; same opacity as cut ghost).
    const BYTE icon_op =
        (is_cut || is_drag_src) ? kCutOpacity : 255;
    Gdiplus::SolidBrush* name_brush =
        (is_cut || is_drag_src) ? &name_brush_cut : &name_brush_normal;
    if (list) {
      // 去框：常态无底衬；状态晕染几何 = 原底衬矩形（行内缩 2/1px）与
      // 原底衬圆角，命中矩形不变（IconContentRect 仍整行）。
      const int chrome_rad = S((std::min)(plate_radius_, 8));
      if (is_sel) {
        PaintSelectionChrome(g, chrome_sel_brush, &chrome_sel_pen,
                             b.left + S(2), b.top + S(1), b.right - S(2),
                             b.bottom - S(1), chrome_rad);
        if (is_anchor) {
          PaintSelectionChrome(g, chrome_anchor_brush, &chrome_anchor_pen,
                               b.left + S(4), b.top + S(3),
                               b.right - S(4), b.bottom - S(3),
                               (std::max)(2, chrome_rad - S(2)));
        }
      } else if (is_focus) {
        // Ctrl+Arrow focus (not selected) — lighter ring than full selection.
        PaintSelectionChrome(g, chrome_focus_brush, &chrome_focus_pen,
                             b.left + S(2), b.top + S(1), b.right - S(2),
                             b.bottom - S(1), chrome_rad);
      } else if (is_hover) {
        // Hover 淡晕无描边（去框版口径）。
        PaintSelectionChrome(g, chrome_hover_brush, nullptr,
                             b.left + S(2), b.top + S(1), b.right - S(2),
                             b.bottom - S(1), chrome_rad);
      }
      const int iy = b.top + ((b.bottom - b.top) - icon) / 2;
      if (cell.icon) {
        DrawIconCached(g, cell.icon, b.left + S(6), iy, icon, icon_op);
      }
      const int label_x = b.left + S(6) + icon + S(8);
      const int lw =
          (std::max)(1, static_cast<int>(b.right - S(4) - label_x));
      Gdiplus::RectF label(static_cast<Gdiplus::REAL>(label_x),
                           static_cast<Gdiplus::REAL>(b.top),
                           static_cast<Gdiplus::REAL>(lw),
                           static_cast<Gdiplus::REAL>(b.bottom - b.top));
      draw_caption(cell.item.name, label, &list_fmt, name_brush,
                   is_cut || is_drag_src);
      return;
    }

    // One geometry source for cell rect / icon / caption / chrome /
    // hit-test: geom.plate (原底衬矩形，去框后只作几何口径) hugs icon +
    // caption shelf, centred in the cell; a selected cell's expanded
    // caption paints past its bottom edge instead of stretching the
    // chrome over the row below. Hit box stays geom.plate (unchanged).
    const GridCellGeom geom = GridGeom(b);
    const int label_w =
        (std::max)(1, static_cast<int>(geom.plate.right - geom.plate.left) -
                          S(6));
    const int label_top = geom.label_top;
    int label_h = geom.label_h;
    int ink_h = geom.label_h;
    const int plate_b = geom.plate.bottom;
    // 去框：常态不画任何底衬；下方状态晕染矩形/圆角与原底衬一致。
    const int chrome_rad = S(plate_radius_);
    if (is_sel) {
      ink_h = cached_sel_ink(i, cell.item.name, label_w, font_px, g);
      if (ink_h < line_h) {
        ink_h = line_h;
      }
      label_h = ink_h;
      if (label_h < geom.label_h) {
        label_h = geom.label_h;
      }
      const int cap = line_h * max_sel_lines + S(8);
      if (label_h > cap) {
        label_h = cap;
      }
      if (ink_h > label_h) {
        ink_h = label_h;
      }
      // Hug glyph + caption ink (not empty 2-line shelf). Translucent
      // accent. Labels hidden: no caption ink either — hug the cell rect.
      const int chrome_b =
          show_labels_ ? (std::max)(plate_b, label_top + ink_h + S(3))
                       : plate_b;
      PaintSelectionChrome(g, chrome_sel_brush, &chrome_sel_pen,
                           geom.plate.left, geom.plate.top, geom.plate.right,
                           chrome_b, chrome_rad);
      if (is_anchor) {
        PaintSelectionChrome(g, chrome_anchor_brush, &chrome_anchor_pen,
                             geom.plate.left + S(2), geom.plate.top + S(2),
                             geom.plate.right - S(2), chrome_b - S(2),
                             (std::max)(2, chrome_rad - S(2)));
      }
    } else if (is_focus) {
      const int chrome_b = plate_b;  // clamp to the cell rect (R3)
      PaintSelectionChrome(g, chrome_focus_brush, &chrome_focus_pen,
                           geom.plate.left, geom.plate.top, geom.plate.right,
                           chrome_b, chrome_rad);
    } else if (is_hover) {
      const int chrome_b = plate_b;  // clamp to the cell rect (R3)
      // Hover 淡晕无描边（去框版口径）。
      PaintSelectionChrome(g, chrome_hover_brush, nullptr,
                           geom.plate.left, geom.plate.top, geom.plate.right,
                           chrome_b, chrome_rad);
    }

    if (cell.icon) {
      DrawIconCached(g, cell.icon, geom.icon_x, geom.icon_y, geom.icon_sz,
                     icon_op);
    }
    Gdiplus::RectF label(
        static_cast<Gdiplus::REAL>(geom.plate.left + S(3)),
                         static_cast<Gdiplus::REAL>(label_top),
                         static_cast<Gdiplus::REAL>(label_w),
                         static_cast<Gdiplus::REAL>(label_h));
    Gdiplus::StringFormat* fmt = is_sel ? &sel_fmt : &grid_fmt;
    // The ellipsis format is only needed for the rare overflowing selection;
    // constructing it per cell was a GDI+ heap allocation in the hottest loop.
    if (is_sel && label_h >= line_h * max_sel_lines) {
      // If still overflowing max lines, fall back to ellipsis on last line.
      fmt = paint_fmt_ellipsis_;
    }
    // Caption halo / soft shadow + text (see draw_caption).
    if (show_labels_) {
      draw_caption(cell.item.name, label, fmt, name_brush,
                   is_cut || is_drag_src);
    }
  };

  // Idle cells first, then selected on top (expanded captions overlay neighbors).
  for (size_t i = 0; i < cells_.size(); ++i) {
    paint_cell(i, false);
  }
  for (size_t i = 0; i < cells_.size(); ++i) {
    paint_cell(i, true);
  }

  // Empty fence: one weak centred hint (audit #37) — caption ink at low
  // alpha, no plate/button, nothing to click. Suppressed while a drag /
  // drop preview is live (the insert bar is the affordance then) and on
  // fences too small to hold the text without crowding the header.
  {
    bool any_filled = false;
    for (const auto& c : cells_) {
      if (!c.item.path.empty()) {
        any_filled = true;
        break;
      }
    }
    const int body_h = clip_bottom - header;
    if (!any_filled && !icon_dragging_ && !drop_preview_ &&
        (rc.right - rc.left) >= S(120) && body_h >= S(40)) {
      const std::wstring hint_text =
          Tr(FilterActive() ? "fence_empty_no_match"
             : !portal_path_.empty() ? "fence_empty_portal"
             : content_locked_ ? "fence_empty_locked"
                               : "fence_empty_drop");
      const wchar_t* hint = hint_text.c_str();
      // alpha 115→150 并补 caption 同款光晕：云白/琉璃高透面板压
      // 深色壁纸时，旧口径深色弱字无光晕近乎不可见（标题/标签
      // 都有光晕，唯独空状态提示漏了）。Round 4: 150→205 — this
      // hint is the empty fence's only next-step instruction, and at
      // 150 it sat at 2.50-2.89:1 (halo neighbourhood) on the light
      // themes; 205 lifts it to 3.67-4.67 while staying below the
      // 215 footer / 255 caption hierarchy.
      Gdiplus::SolidBrush hint_brush(Gdiplus::Color(
          205, GetRValue(caption_color_), GetGValue(caption_color_),
          GetBValue(caption_color_)));
      Gdiplus::RectF hint_box(
          static_cast<Gdiplus::REAL>(pad),
          static_cast<Gdiplus::REAL>(header),
          static_cast<Gdiplus::REAL>(
              (std::max)(0, static_cast<int>(rc.right - rc.left) - pad * 2)),
          static_cast<Gdiplus::REAL>(body_h));
      if (caption_halo) {
        const float offs[4][2] = {
            {-1.f, 0.f}, {1.f, 0.f}, {0.f, -1.f}, {0.f, 1.f}};
        for (const auto& o : offs) {
          Gdiplus::RectF hb = hint_box;
          hb.X += o[0];
          hb.Y += o[1];
          g.DrawString(hint, -1, footer_font_, hb, paint_fmt_cc_,
                       &cap_halo_cut);
        }
      }
      g.DrawString(hint, -1, footer_font_, hint_box, paint_fmt_cc_,
                   &hint_brush);
    }
  }

  g.ResetClip();
  draw_scrollbar();
  if (rubber_) {
    const int l = (std::min)(rubber_a_.x, rubber_b_.x);
    const int t = (std::min)(rubber_a_.y, rubber_b_.y);
    const int r = (std::max)(rubber_a_.x, rubber_b_.x);
    const int b = (std::max)(rubber_a_.y, rubber_b_.y);
    if (r - l >= 2 && b - t >= 2) {
      // Explorer-style translucent blue-ish band (use accent; keep alpha valid
      // for UpdateLayeredWindow — no GDI Rectangle).
      Gdiplus::SolidBrush fill(Gdiplus::Color(
          56, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)));
      g.FillRectangle(&fill, l, t, r - l, b - t);
      Gdiplus::Pen edge(
          Gdiplus::Color(200, GetRValue(accent_), GetGValue(accent_),
                         GetBValue(accent_)),
          1.0f * chrome_u);
      g.DrawRectangle(&edge, l, t, r - l - 1, b - t - 1);
    }
  }

  // Recycle Bin / folder hover (OLE inbound): accent that cell only.
  if (drop_preview_ && (drop_over_recycle_ || drop_over_folder_)) {
    const int over = HitTestIcon(drop_pt_.x, drop_pt_.y);
    if (over >= 0 && over < static_cast<int>(cells_.size())) {
      const RECT& b = cells_[static_cast<size_t>(over)].bounds;
      // Rounded plate at the selection-chrome geometry (audit #37: was a
      // square FillRectangle over the whole cell): grid hugs GridGeom's
      // plate, list hugs the inset row — same rect/radius the hover and
      // selected states paint, so the drop target reads as one family.
      Gdiplus::SolidBrush fill(Gdiplus::Color(
          72, GetRValue(accent_), GetGValue(accent_), GetBValue(accent_)));
      Gdiplus::Pen edge(
          Gdiplus::Color(230, GetRValue(accent_), GetGValue(accent_),
                         GetBValue(accent_)),
          static_cast<float>(S(2)));
      edge.SetLineJoin(Gdiplus::LineJoinRound);
      if (list) {
        PaintSelectionChrome(g, fill, &edge, b.left + S(2), b.top + S(1),
                             b.right - S(2), b.bottom - S(1),
                             S((std::min)(plate_radius_, 8)));
      } else {
        const GridCellGeom geom = GridGeom(b);
        PaintSelectionChrome(g, fill, &edge, geom.plate.left,
                             geom.plate.top, geom.plate.right,
                             geom.plate.bottom, S(plate_radius_));
      }
    }
  }

  // F2 / OLE: insert bar ≈ icon length (manual reorder or external drop).
  const bool show_insert =
      (icon_dragging_ && !drag_left_ && drag_insert_ >= 0) ||
      (drop_preview_ && !drop_over_recycle_ && !drop_over_folder_ &&
       drop_insert_ >= 0);
  if (show_insert) {
    const int raw_insert =
        (icon_dragging_ && !drag_left_) ? drag_insert_ : drop_insert_;
    const int insert =
        (std::min)(raw_insert, static_cast<int>(cells_.size()));
    // The bar marks the seat, so it stays centred on the reference
    // cell — it used to follow the cursor along its axis, floating
    // over the header/footer and reading as a free-floating line
    // rather than the landing slot. (tip kept for the empty-fence
    // fallback below, where there is no cell to anchor to.)
    const POINT tip =
        (icon_dragging_ && !drag_left_) ? drag_pt_ : drop_pt_;
    Gdiplus::Pen pen(Gdiplus::Color(235, GetRValue(accent_), GetGValue(accent_),
                                    GetBValue(accent_)),
                     static_cast<float>(S(2)));
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    const RECT* ref = nullptr;
    if (insert < static_cast<int>(cells_.size())) {
      ref = &cells_[static_cast<size_t>(insert)].bounds;
    } else if (!cells_.empty()) {
      ref = &cells_.back().bounds;
    }
    const int bar = icon + S(8);
    if (view_mode_ == "list") {
      const int y = ref ? (insert < static_cast<int>(cells_.size()) ? ref->top
                                                                   : ref->bottom)
                        : (header + pad);
      int mid_x = ref ? (ref->left + ref->right) / 2
                      : (rc.left + pad + cell_w / 2);
      if (!ref && tip.x > 0) {
        mid_x = tip.x;
      }
      g.DrawLine(&pen, mid_x - bar / 2, y, mid_x + bar / 2, y);
    } else {
      const int x = ref ? (insert < static_cast<int>(cells_.size()) ? ref->left
                                                                   : ref->right)
                        : (rc.left + pad);
      int mid_y = ref ? (GridGeom(*ref).icon_y + icon / 2)
                      : (header + pad + icon / 2);
      if (!ref && tip.y > header) {
        mid_y = tip.y;
      }
      g.DrawLine(&pen, x, mid_y - bar / 2, x, mid_y + bar / 2);
    }
  }

  // Fences-style drag ghost: translucent icon(s) + count badge under cursor.
  if (icon_dragging_ && !drag_left_ && !drag_indices_.empty()) {
    constexpr BYTE kGhostOp = 160;
    const int total = static_cast<int>(drag_indices_.size());
    const int stack = (std::min)(3, total);
    int stack_right = drag_pt_.x - icon / 2;
    int stack_bottom = drag_pt_.y - icon / 2;
    for (int s = stack - 1; s >= 0; --s) {
      const int di = drag_indices_[static_cast<size_t>(s)];
      if (di < 0 || di >= static_cast<int>(cells_.size())) {
        continue;
      }
      HICON ic = cells_[static_cast<size_t>(di)].icon;
      if (!ic) {
        continue;
      }
      const int ox = drag_pt_.x - icon / 2 + s * S(4);
      const int oy = drag_pt_.y - icon / 2 + s * S(4);
      stack_right = (std::max)(stack_right, ox + icon);
      stack_bottom = (std::max)(stack_bottom, oy + icon);
      DrawIconCached(g, ic, ox, oy, icon, kGhostOp);
    }
    if (total > 1) {
      const int badge = (std::max)(S(18), icon / 3);
      const int bx = stack_right - badge + S(2);
      const int by = stack_bottom - badge + S(2);
      // Six-theme accent derivation (audit #37: was fixed Windows blue
      // RGB(0,120,215) + white ink, wrong on every preset). ButtonFill
      // darkens only when white ink needs it; OnAccentInk then picks the
      // readable ink for that fill (dark ink on the bright dark-preset
      // accents, white on the light-preset ones). accent_ is the preset
      // accent copied by ApplyStyle, so this tracks theme + chameleon.
      const COLORREF badge_fill = theme_surface::ButtonFill(accent_);
      const COLORREF badge_ink = theme_surface::OnAccentInk(badge_fill);
      // Opaque (was α230): over a white wallpaper the wash lifted
      // cloud's fill enough to drop its white count to 3.82:1;
      // opaque is the ButtonFill pairing's 4.55:1.
      Gdiplus::SolidBrush fill(Gdiplus::Color(
          255, GetRValue(badge_fill), GetGValue(badge_fill),
          GetBValue(badge_fill)));
      g.FillEllipse(&fill, bx, by, badge, badge);
      Gdiplus::Pen ring(
          Gdiplus::Color(255, GetRValue(badge_ink), GetGValue(badge_ink),
                         GetBValue(badge_ink)),
          static_cast<float>(S(1)));
      g.DrawEllipse(&ring, bx, by, badge, badge);
      const std::wstring label = std::to_wstring(total);
      // Badge font is cached (was a new FontFamily + Font every drag frame).
      EnsureBadgeFont((std::max)(S(10), badge * 2 / 3));
      Gdiplus::SolidBrush ink(Gdiplus::Color(
          255, GetRValue(badge_ink), GetGValue(badge_ink),
          GetBValue(badge_ink)));
      Gdiplus::RectF box(static_cast<Gdiplus::REAL>(bx),
                         static_cast<Gdiplus::REAL>(by),
                         static_cast<Gdiplus::REAL>(badge),
                         static_cast<Gdiplus::REAL>(badge));
      g.DrawString(label.c_str(), -1, badge_font_, box, paint_fmt_cc_, &ink);
    }
  }

  // F5: bottom count / zoom hint band (hidden when narrow or collapsed).
  if (!collapsed_ && (rc.right - rc.left - pad * 2) >= S(180)) {
    const int footer_h = S(20);
    const int fy = rc.bottom - footer_h - S(4);
    std::wstring footer;
    if (GetTickCount() < footer_zoom_hint_until_) {
      {
        wchar_t buf[64];
        swprintf_s(buf, Tr("fence_footer_icon_size").c_str(),
                   icon_zoom_percent_);
        footer = buf;
      }
    } else {
      int filled = 0;
      int sel_cnt = 0;
      for (size_t i = 0; i < cells_.size(); ++i) {
        if (!cells_[i].item.path.empty()) {
          ++filled;
          if (i < selected_.size() && selected_[i] != 0) {
            ++sel_cnt;
          }
        }
      }
      if (filled > 0) {
        if (sel_cnt > 0) {
          wchar_t buf[64];
          swprintf_s(buf, Tr("fence_footer_selected").c_str(), sel_cnt,
                     filled);
          footer = buf;
        } else {
          {
            wchar_t buf[64];
            swprintf_s(buf, Tr("fence_footer_total").c_str(), filled);
            footer = buf;
          }
        }
      }
    }
    if (!footer.empty()) {
      // Brush + StringFormat cached per caption color (was rebuilt per frame).
      // 盒宽与左右 pad 对齐（旧 -12 未缩放）；高透浅色主题补光晕，
      // 与标题/标签/空状态同口径。
      Gdiplus::RectF f_box(
          static_cast<Gdiplus::REAL>(pad), static_cast<Gdiplus::REAL>(fy),
          static_cast<Gdiplus::REAL>(
              (std::max)(0, static_cast<int>(rc.right - rc.left) - pad * 2)),
          static_cast<Gdiplus::REAL>(footer_h));
      if (caption_halo) {
        const float offs[4][2] = {
            {-1.f, 0.f}, {1.f, 0.f}, {0.f, -1.f}, {0.f, 1.f}};
        for (const auto& o : offs) {
          Gdiplus::RectF hb = f_box;
          hb.X += o[0];
          hb.Y += o[1];
          g.DrawString(footer.c_str(), -1, footer_font_, hb, footer_fmt_,
                       &cap_halo_cut);
        }
      }
      g.DrawString(footer.c_str(), -1, footer_font_, f_box, footer_fmt_,
                   footer_brush_);
    }
  }
}
