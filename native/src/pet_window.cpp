#include "pet_window.h"
#include "desktop_dblclick.h"

#include "desktop_shell.h"
#include "fence_style.h"
#include "theme_surface.h"
#include "pet_lines.h"
#include "pet_pack_guard.h"
#include "pet_tick_guard.h"
#include "display_geom.h"
#include "i18n.h"
#include "paths_util.h"
#include "tool_paths.h"
#include "log.h"

#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <new>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "gdiplus.lib")

namespace {
constexpr wchar_t kClassName[] = L"DeskTidyNativePet";
constexpr int kSize = 72;
// Soft pets cap width so HiDPI bitmaps stay light. Pixel pets skip this cap
// (integer-cell art must not be resampled down before nearest upscale).
constexpr int kSpriteMaxW = 220;
// ---- Bubble-cluster dock (概念 B 气泡簇, approved 2026-12-11) ----
// Page/folder bubbles cascade down one side of the pet on a dotted
// accent trail (no bubble tails — user asked the little arrows off),
// tool buttons sit in a row at its feet. The cluster is part of the
// pet composition instead of a bar hovering over its head. Geometry
// is design px @96dpi, scaled by DPI and (clamped) pet size in
// LayoutDock. Bubble rect height is the selected height for every
// bubble so selection/hover never shifts layout; paint insets the
// resting bubble inside its rect.
constexpr int kBubbleH = 34;       // bubble rect (selected) height
constexpr int kBubbleRestInset = 2;  // resting bubble inset in rect
constexpr int kBubblePadX = 14;    // label side padding
constexpr int kBubbleIconW = 19;   // folder icon + gap allowance
constexpr int kBubbleMinW = 64;
constexpr int kBubbleMaxW = 150;
constexpr int kToolBtnD = 46;      // tool circle diameter
constexpr int kToolBtnGap = 10;
// Visible upper bubbles cap: pages (<=12) then folders; past the cap
// items keep zero rects (reachable from settings / island), like the
// old row cap. 6 pages + 6 tools is the designed extension point.
constexpr int kClusterMaxUpper = 12;
// Window margins around the cluster so soft shadows/glow fall off
// inside the layered window instead of clipping at its edge.
constexpr int kDockShadowX = 18;
constexpr int kDockShadowTop = 16;
constexpr int kDockShadowBottom = 18;
// pages_ WM_TIMER id driving dock animation (appear fade, selected
// transition, avoidance fade, float micro-motion), decoupled from
// the pet Tick cadence (Tick remains the fallback).
constexpr UINT_PTR kDockAnimTimerId = 7;
constexpr int kDockFallbackH = 120;  // empty / initial window height
// Animations: 180ms ease-out, the speech bubble's pop-in curve.
constexpr DWORD kDockAnimMs = 180;
// Extra tick window after an animation ends so the final, fully settled
// frame is guaranteed a repaint before the dock goes quiet.
constexpr DWORD kDockAnimGraceMs = 40;
constexpr float kDockRisePx = 5.f;  // appear rise distance (bubble: 5px)
// Right-click menu (2026-12-11 slim-down): header with the current
// character's name + one wide pill — the character's own rest
// activity. Anything the mouse triggers directly （摸摸/跌落/拎起/
// 删除/过渡/待机…) is not a menu entry; character switching lives
// in Settings.
constexpr int kMenuPad = 10;
constexpr int kMenuHeaderH = 20;
constexpr int kMenuPillH = 34;
constexpr int kMenuGap = 6;
constexpr int kMenuW = 152;
// P1/P4/P5 — physics & AI constants aligned with Python pet_widget.py.
constexpr float kGravityPxPerSec = 1600.f;
constexpr float kThrowMinPxPerSec = 180.f;
constexpr float kThrowMaxPxPerSec = 980.f;
constexpr int kDragThresholdPx = 6;
constexpr int kSnapThresholdPx = 24;
constexpr float kLonelySoftSec = 35.f;
constexpr float kLonelyHardSec = 90.f;
// Design @96 DPI; runtime uses GroundMarginPx() (DPI + sprite-relative).
constexpr int kGroundMargin0 = 48;
bool g_registered = false;

// P2-22: motion / FX aligned with Python pet_anim._motion + paint helpers.
struct PetMotion {
  float bob = 0.f;
  float squash = 1.f;
  float tilt = 0.f;
  float sway = 0.f;
  float stretch = 1.f;
};

bool IsHoodieFamily(const std::wstring& character) {
  return character == L"hoodie";
}

bool IsPixelArtCharacter(const std::wstring& character) {
  return character == L"gufeng";
}

bool PoseSkipsMotion(const std::wstring& character, const std::wstring& pose) {
  if (IsHoodieFamily(character)) {
    return pose == L"wait" || pose == L"hold" || pose == L"fall" ||
           pose == L"dizzy" || pose == L"trash";
  }
  if (character == L"voyage") {
    return pose == L"wait" || pose == L"hold" || pose == L"fall" ||
           pose == L"dizzy" || pose == L"trash" || pose == L"pet";
  }
  if (character == L"jiaojiao") {
    // 蕉蕉 v3 真帧自带完整表演（拎叶悬空/抱香蕉/摔落恢复），与 hoodie
    // 同口径：运行时 bob/sway 不要叠加到这些姿势上。
    return pose == L"wait" || pose == L"hold" || pose == L"fall" ||
           pose == L"dizzy" || pose == L"trash";
  }
  if (character == L"blackcat") {
    // 墨墨（黑猫）v3 真帧自带完整表演（拎后颈皮悬空/坐着洗脸/四脚
    // 落地），与 hoodie 同口径：运行时 bob/sway 不要叠加。
    return pose == L"wait" || pose == L"hold" || pose == L"fall" ||
           pose == L"dizzy" || pose == L"trash";
  }
  if (character == L"philosopher") {
    // 哲学家（老哲）v3 真帧自带完整表演（拎披风领口悬空/展开卷轴
    // 研读/跌坐接卷轴），与 hoodie 同口径：运行时 bob/sway 不要叠加。
    return pose == L"wait" || pose == L"hold" || pose == L"fall" ||
           pose == L"dizzy" || pose == L"trash";
  }
  if (character == L"mech") {
    // 绿色机甲（布里茨）v3 真帧自带完整表演（拎头悬空蹬腿/眼灯扫描
    // 泄压/重砸撑起），与 hoodie 同口径：运行时 bob/sway 不要叠加。
    return pose == L"wait" || pose == L"hold" || pose == L"fall" ||
           pose == L"dizzy" || pose == L"trash";
  }
  return false;
}

PetMotion ComputePetMotion(const std::wstring& character,
                           const std::wstring& pose, float time_s) {
  PetMotion m;
  if (PoseSkipsMotion(character, pose)) {
    return m;
  }
  // Virtual 30fps frame count from real elapsed time (was: tick counter).
  const float frame = time_s * 30.f;
  const float t = frame / 10.f;
  // 剑仙睡觉含树干：整体 bob 会让树「飘」——帧内呼吸已够，跳过位移。
  if (character == L"xianjian" && (pose == L"sleep" || pose == L"lie")) {
    return m;
  }
  const bool soft_sleep =
      (IsHoodieFamily(character) || character == L"voyage") &&
      (pose == L"sleep" || pose == L"lie");
  if (soft_sleep) {
    const float breath = std::sin(t * 0.4f);
    m.bob = 0.6f * breath;
    return m;
  }
  if (character == L"langfrog") {
    if (pose == L"sleep" || pose == L"lie") {
      const float breath = std::sin(t * 0.38f);
      m.bob = 0.4f * breath;
      m.squash = 1.f + 0.09f * breath;
      m.sway = 1.2f * breath;
      m.stretch = 1.f + 0.06f * breath;
      return m;
    }
  }
  if (pose == L"sleep" || pose == L"lie") {
    const float breath = std::sin(t * 0.5f);
    m.bob = 0.8f * breath;
    m.squash = 1.f + 0.06f * breath;
    m.sway = 0.5f * breath;
    m.stretch = 1.f + 0.04f * breath;
    return m;
  }
  if (pose == L"fall") {
    const float spin = std::fmod(frame * 14.f, 360.f) - 180.f;
    const float tumble = std::sin(t * 3.6f);
    m.bob = 2.f + 3.f * std::fabs(tumble);
    m.squash = 1.08f + 0.08f * tumble;
    m.tilt = spin * 0.22f;
    m.sway = 4.f * tumble;
    m.stretch = 0.92f + 0.1f * std::fabs(tumble);
    return m;
  }
  if (pose == L"wait") {
    const float wobble = std::sin(t * 0.35f);
    m.bob = 0.7f * wobble;
    m.squash = 1.f + 0.015f * wobble;
    return m;
  }
  if (pose == L"pet") {
    const float s = std::fabs(std::sin(t * 1.5f));
    m.bob = 3.2f * s;
    m.squash = 0.95f + 0.06f * s;
    m.tilt = 3.f * std::sin(t * 1.5f);
    return m;
  }
  // idle default — slower breath so soft bob matches the slower cel cadence.
  const float breath = std::sin(t * 0.45f);
  m.bob = 1.5f * breath;
  m.squash = 1.f + 0.02f * breath;
  return m;
}

// v2 layer B — breathing micro-scale, quantized to 0.5% steps and returned
// as per-mille (1000 = 1.0). Quantization is the whole point: the display
// size only changes a few times per breath cycle, so the scaled-cel cache
// cache rebuilds at step boundaries instead of every frame (a continuous
// scale would re-run the GDI+ bicubic resize on every Present). Callers
// draw the scaled cel bottom-anchored inside the unchanged window buffer,
// so the window itself never resizes. Amplitude is ±0.8% (idle/pet) /
// ±1.0% (sleep/lie) — a ~2px height change on a 280px pet.
int BreathScaleQ(const std::wstring& character, const std::wstring& pose,
                 float time_s, bool dense_true_frames = false) {
  if (IsPixelArtCharacter(character) || dense_true_frames) {
    return 1000;
  }
  // 剑仙倚树 sleep: scaling would pump the tree against the ground.
  if (character == L"xianjian" && (pose == L"sleep" || pose == L"lie")) {
    return 1000;
  }
  float scale;
  if (pose == L"idle" || pose == L"pet") {
    scale = 1.f + 0.008f * std::sin(time_s * 1.35f);
  } else if (pose == L"sleep" || pose == L"lie") {
    scale = 1.f + 0.010f * std::sin(time_s * 0.9f);
  } else {
    return 1000;
  }
  const int q = static_cast<int>(std::lround(scale * 1000.f));
  return (q + 2) / 5 * 5;  // snap to 0.5% steps
}

bool PoseNeedsLivePaint(const std::wstring& character,
                        const std::wstring& pose) {
  // Only re-Present for soft bob (no FX overlays that need continuous paint).
  if (PoseSkipsMotion(character, pose)) {
    return false;
  }
  return pose == L"sleep" || pose == L"lie" || pose == L"idle" ||
         pose == L"pet" || pose == L"wait";
}

void PaintZzz(Gdiplus::Graphics& g, int cw, int ch, float time_s,
              const std::wstring& character) {
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 剑仙倚树抱剑：树冠占画幅顶部，Zzz 贴在脸左侧（树外）上飘，勿进树叶。
  float base_x;
  float base_y;
  const bool xj = character == L"xianjian";
  if (xj) {
    base_x = cw * 0.04f;
    base_y = ch * 0.36f;
  } else if (IsHoodieFamily(character)) {
    base_x = cw * 0.54f;
    base_y = (std::max)(4.f, ch * 0.24f);
  } else {
    base_x = cw * 0.58f;
    base_y = (std::max)(4.f, ch * 0.12f);
  }
  const float delays[] = {0.f, 0.34f, 0.68f};
  const int sizes_xj[] = {13, 15, 17};
  const int sizes_def[] = {9, 10, 11};
  const int* sizes = xj ? sizes_xj : sizes_def;
  const int ox[] = {0, 6, 12};
  const int oy0[] = {4, -2, -8};
  const float rise_max = xj ? 16.f : 12.f;
  Gdiplus::FontFamily family(L"Segoe UI");
  for (int i = 0; i < 3; ++i) {
    const float t = std::fmod(time_s * 0.75f + delays[i], 1.f);
    const int rise = static_cast<int>(t * rise_max);
    const float fade = 1.f - std::fabs(t - 0.45f) * 1.6f;
    const int alpha =
        (std::max)(0, (std::min)(235, static_cast<int>((xj ? 220 : 190) * fade)));
    if (alpha < 20) {
      continue;
    }
    const int x =
        static_cast<int>(base_x + ox[i] + 2 * std::sin(t * 3.14159265f * 2));
    const int y = static_cast<int>(base_y + oy0[i] - rise);
    const Gdiplus::PointF pt(static_cast<Gdiplus::REAL>(x),
                             static_cast<Gdiplus::REAL>(y));
    Gdiplus::Font font(&family, static_cast<Gdiplus::REAL>(sizes[i]),
                       Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    // Soft halo so z stays readable beside dark hair / leaves.
    if (xj) {
      Gdiplus::SolidBrush halo(
          Gdiplus::Color(static_cast<BYTE>((std::min)(160, alpha)), 255, 255,
                         255));
      g.DrawString(L"z", 1, &font,
                   Gdiplus::PointF(pt.X + 1.f, pt.Y + 1.f), &halo);
    }
    Gdiplus::SolidBrush br(
        Gdiplus::Color(static_cast<BYTE>(alpha), 70, 80, 140));
    g.DrawString(L"z", 1, &font, pt, &br);
  }
}

void EnsureGdiplus() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}

// target_rect (when given) is the window rect the ULW blit must land on:
// UpdateLayeredWindow moves + resizes + swaps pixels atomically, so the
// caller never SetWindowPos-es first and lets DWM composite an
// intermediate frame (old pixels at the new rect / size). Only valid for
// non-child windows — UpdateOverlayLayered drops the origin for WS_CHILD
// (desktop_shell.cpp), so callers must assert that first.
//
// `cache` is the caller's per-window DIB (bubble cluster / panel): the
// mem DC + DIB section are created once and reused across animation
// frames, rebuilt only when the window size changes (audit #33 — this
// used to CreateDIBSection + CreateCompatibleDC + DeleteObject on
// every 33ms dock frame). The surface is still cleared and repainted
// in full each call, so reuse cannot leak stale pixels; the DIB stays
// selected into the mem DC between frames, exactly like the pet's own
// present buffer.
bool PresentTransparent(HWND hwnd, const RECT* target_rect,
                        PetWindow::PresentDibCache* cache,
                        std::function<void(Gdiplus::Graphics&, int, int)> paint) {
  if (!hwnd || !cache) {
    return false;
  }
  RECT wr{};
  if (target_rect) {
    wr = *target_rect;
  } else {
    GetWindowRect(hwnd, &wr);
  }
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  EnsureGdiplus();
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  if (!cache->dib || !cache->mem_dc || !cache->bits || cache->w != w ||
      cache->h != h) {
    cache->Release();
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP dib =
        mem ? CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0)
            : nullptr;
    if (!mem || !dib || !bits) {
      if (dib) {
        DeleteObject(dib);
      }
      if (mem) {
        DeleteDC(mem);
      }
      ReleaseDC(nullptr, screen);
      return false;
    }
    cache->mem_dc = mem;
    cache->dib = dib;
    cache->bits = bits;
    cache->w = w;
    cache->h = h;
    cache->old = SelectObject(mem, dib);
  }
  std::memset(cache->bits, 0,
              static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  {
    Gdiplus::Graphics g(cache->mem_dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    paint(g, w, h);
  }
  POINT origin{wr.left, wr.top};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd, screen, &origin, &size, cache->mem_dc, &src, 0,
                      &blend, ULW_ALPHA);
  ReleaseDC(nullptr, screen);
  return true;
}

bool PresentTransparent(HWND hwnd, PetWindow::PresentDibCache* cache,
                        std::function<void(Gdiplus::Graphics&, int, int)> paint) {
  return PresentTransparent(hwnd, nullptr, cache, std::move(paint));
}

void AddRoundRectPath(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& r,
                      float rad) {
  path.AddArc(r.X, r.Y, rad * 2, rad * 2, 180, 90);
  path.AddArc(r.X + r.Width - rad * 2, r.Y, rad * 2, rad * 2, 270, 90);
  path.AddArc(r.X + r.Width - rad * 2, r.Y + r.Height - rad * 2, rad * 2,
              rad * 2, 0, 90);
  path.AddArc(r.X, r.Y + r.Height - rad * 2, rad * 2, rad * 2, 90, 90);
  path.CloseFigure();
}

Gdiplus::Color CrColor(COLORREF cr, BYTE alpha) {
  return Gdiplus::Color(alpha, GetRValue(cr), GetGValue(cr), GetBValue(cr));
}

Gdiplus::Color ArgbColor(DWORD argb) {
  return Gdiplus::Color(static_cast<BYTE>(argb >> 24),
                        static_cast<BYTE>(argb >> 16),
                        static_cast<BYTE>(argb >> 8),
                        static_cast<BYTE>(argb));
}

// Blend two COLORREFs; t is the weight of `b` (0..1).
Gdiplus::Color BlendCr(COLORREF a, COLORREF b, float t, BYTE alpha) {
  auto mix = [t](BYTE x, BYTE y) {
    return static_cast<BYTE>(static_cast<float>(x) +
                             (static_cast<float>(y) - x) * t + 0.5f);
  };
  return Gdiplus::Color(alpha, mix(GetRValue(a), GetRValue(b)),
                        mix(GetGValue(a), GetGValue(b)),
                        mix(GetBValue(a), GetBValue(b)));
}

Gdiplus::Color WithAlphaF(Gdiplus::Color c, float s) {
  const int a = static_cast<int>(c.GetA() * s + 0.5f);
  return Gdiplus::Color(
      static_cast<BYTE>((std::max)(0, (std::min)(255, a))), c.GetR(),
      c.GetG(), c.GetB());
}

// Lerp two GDI+ colours channel-wise; t is the weight of `b` (0..1).
Gdiplus::Color LerpColor(Gdiplus::Color a, Gdiplus::Color b, float t) {
  auto mix = [t](BYTE x, BYTE y) {
    return static_cast<BYTE>(static_cast<float>(x) +
                             (static_cast<float>(y) - x) * t + 0.5f);
  };
  return Gdiplus::Color(mix(a.GetA(), b.GetA()), mix(a.GetR(), b.GetR()),
                        mix(a.GetG(), b.GetG()), mix(a.GetB(), b.GetB()));
}

// Natural dock segment width for a label. The caller selects the bold
// 13px label font into `hdc` first: segments are measured bold so the
// selected capsule's width never changes as selection moves. `extra_w`
// is everything around the text: side padding + folder-icon allowance.
int MeasureDockSegWidth(HDC hdc, const std::wstring& label, int extra_w) {
  SIZE sz{};
  GetTextExtentPoint32W(hdc, label.c_str(), static_cast<int>(label.size()),
                        &sz);
  // +4px safety margin: GDI measurement vs GDI+ DrawString advance can
  // differ by a couple of px (bold overhang / rounding), and an exact-fit
  // rect made DrawString ellipsize labels that actually fit.
  return (std::max)(kBubbleMinW, static_cast<int>(sz.cx) + extra_w + 4);
}

// Line folder icon (same polygon as the island's folder rows), drawn
// in a 13px box at (x, y) — the folder segment's only fill-free mark.
void DrawDockFolderIcon(Gdiplus::Graphics& g, float x, float y,
                        Gdiplus::Color color) {
  constexpr float kIsz = 13.f;
  Gdiplus::Pen pen(color, 1.35f);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  const Gdiplus::PointF pts[6] = {
      {x, y + kIsz * 0.22f},
      {x + kIsz * 0.38f, y + kIsz * 0.22f},
      {x + kIsz * 0.50f, y + kIsz * 0.36f},
      {x + kIsz, y + kIsz * 0.36f},
      {x + kIsz, y + kIsz * 0.88f},
      {x, y + kIsz * 0.88f},
  };
  g.DrawPolygon(&pen, pts, 6);
}

// Small line icon per tool, in a 12px box at (x, y). Same glyphs as
// the island's DrawToolIcon (round 3: note/record/totp had drifted
// into different drawings per surface — shield vs key for the same
// 验证 entry). One stroke weight and round caps throughout;
// colour is the caller's (accent, or on-accent on hover). The
// record dot stays red on both surfaces (recording semantics).
void DrawDockToolIcon(Gdiplus::Graphics& g, const std::wstring& tool_id,
                      float x, float y, Gdiplus::Color color) {
  Gdiplus::Pen pen(color, 1.4f);
  pen.SetStartCap(Gdiplus::LineCapRound);
  pen.SetEndCap(Gdiplus::LineCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush fill(color);
  auto round_rect = [&](float rx, float ry, float rw, float rh, float rad) {
    Gdiplus::GraphicsPath path;
    AddRoundRectPath(path, Gdiplus::RectF(x + rx, y + ry, rw, rh), rad);
    g.DrawPath(&pen, &path);
  };
  if (tool_id == L"note") {  // page, binding line, text lines (island)
    round_rect(2.f, 0.5f, 8.f, 11.f, 1.5f);
    g.DrawLine(&pen, x + 4.2f, y + 0.5f, x + 4.2f, y + 11.5f);
    g.DrawLine(&pen, x + 6.f, y + 4.f, x + 8.6f, y + 4.f);
    g.DrawLine(&pen, x + 6.f, y + 7.f, x + 8.6f, y + 7.f);
    g.DrawLine(&pen, x + 6.f, y + 10.f, x + 7.6f, y + 10.f);
  } else if (tool_id == L"record") {  // ring + red dot + outer arc
    g.DrawEllipse(&pen, x + 1.2f, y + 1.2f, 9.6f, 9.6f);
    Gdiplus::SolidBrush rec(Gdiplus::Color(
        color.GetA(), 234, 84, 84));
    g.FillEllipse(&rec, x + 4.2f, y + 4.2f, 3.6f, 3.6f);
    Gdiplus::Pen arc(color, 1.1f);
    arc.SetStartCap(Gdiplus::LineCapRound);
    arc.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&arc, x - 0.6f, y - 0.6f, 13.2f, 13.2f, -55.f, 90.f);
  } else if (tool_id == L"search") {  // magnifier (island)
    g.DrawEllipse(&pen, x + 1.f, y + 1.f, 8.f, 8.f);
    g.DrawLine(&pen, x + 8.f, y + 8.f, x + 11.f, y + 11.f);
  } else if (tool_id == L"calculator") {  // body, display, key dots
    round_rect(2.f, 0.5f, 8.f, 11.f, 1.5f);
    g.DrawLine(&pen, x + 4.f, y + 3.5f, x + 8.f, y + 3.5f);
    for (int r = 0; r < 2; ++r) {
      for (int c = 0; c < 2; ++c) {
        g.FillEllipse(&fill, x + 3.8f + c * 3.4f, y + 5.8f + r * 3.2f, 1.6f,
                      1.6f);
      }
    }
  } else if (tool_id == L"ssh") {  // terminal window + prompt
    round_rect(0.5f, 1.f, 11.f, 10.f, 1.8f);
    const Gdiplus::PointF prompt[3] = {{x + 3.f, y + 4.2f},
                                       {x + 5.6f, y + 6.2f},
                                       {x + 3.f, y + 8.2f}};
    g.DrawLines(&pen, prompt, 3);
    g.DrawLine(&pen, x + 6.8f, y + 8.6f, x + 9.4f, y + 8.6f);
  } else if (tool_id == L"totp") {  // shield + keyhole (island)
    const Gdiplus::PointF shield[6] = {
        {x + 6.f, y + 0.5f},  {x + 10.5f, y + 2.2f},
        {x + 10.5f, y + 6.5f}, {x + 6.f, y + 11.5f},
        {x + 1.5f, y + 6.5f},  {x + 1.5f, y + 2.2f}};
    g.DrawPolygon(&pen, shield, 6);
    g.FillEllipse(&fill, x + 4.7f, y + 3.6f, 2.6f, 2.6f);
    g.DrawLine(&pen, x + 6.f, y + 5.8f, x + 6.f, y + 8.6f);
  } else {
    g.FillEllipse(&fill, x + 4.f, y + 4.f, 4.f, 4.f);
  }
}

// Segment width cap for page/folder chips: a label is only ellipsized
// when its measured width would push the segment past this (the old
// hard 8-character cut truncated short Latin names that fit easily and
// let wide CJK names overflow). `extra_w` is the non-text part of the
// segment (padding / icon allowance, as in LayoutDock).
constexpr int kDockSegMaxW = kBubbleMaxW;
std::wstring ChipLabel(const std::wstring& page_name, int index, int extra_w) {
  // Prefer the real page name; empty → 1-based index.
  if (page_name.empty()) {
    return std::to_wstring(index + 1);
  }
  // -4: MeasureDockSegWidth's safety margin counts toward the cap.
  const int max_text_w = kDockSegMaxW - extra_w - 4;
  HDC hdc = GetDC(nullptr);
  if (!hdc) {
    return page_name;
  }
  // Measure bold, like LayoutDock: the selected capsule is bold and the
  // segment width must not change with selection.
  HFONT font = CreateFontW(-13, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  HGDIOBJ old = SelectObject(hdc, font);
  auto text_w = [&](const std::wstring& t) {
    SIZE sz{};
    GetTextExtentPoint32W(hdc, t.c_str(), static_cast<int>(t.size()), &sz);
    return static_cast<int>(sz.cx);
  };
  std::wstring label = page_name;
  if (text_w(label) > max_text_w) {
    while (label.size() > 1 && text_w(label + L"…") > max_text_w) {
      label.pop_back();
      // Never leave a dangling high surrogate behind.
      if (!label.empty() && label.back() >= 0xD800 && label.back() <= 0xDBFF) {
        label.pop_back();
      }
    }
    label += L"…";
  }
  SelectObject(hdc, old);
  DeleteObject(font);
  ReleaseDC(nullptr, hdc);
  return label;
}

// Numeric frame index of a {stem}_{N}.png filename; -1 when no numbered suffix
// (i.e. the base "{pose}.png" image, which must not be treated as an anim cel).
int FrameIndexFromName(const std::wstring& path) {
  std::wstring name = path;
  const size_t slash = name.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    name = name.substr(slash + 1);
  }
  const size_t dot = name.rfind(L'.');
  if (dot == std::wstring::npos) {
    return -1;
  }
  const std::wstring stem = name.substr(0, dot);
  const size_t under = stem.rfind(L'_');
  if (under == std::wstring::npos || under + 1 >= stem.size()) {
    return -1;
  }
  const std::wstring tail = stem.substr(under + 1);
  for (wchar_t c : tail) {
    if (c < L'0' || c > L'9') {
      return -1;
    }
  }
  return _wtoi(tail.c_str());
}

// Sort frame paths by their numeric suffix so trash_2 < trash_10 (not string order).
void SortFrameFilesNumeric(std::vector<std::wstring>* files) {
  std::stable_sort(files->begin(), files->end(),
                   [](const std::wstring& a, const std::wstring& b) {
                     const int ia = FrameIndexFromName(a);
                     const int ib = FrameIndexFromName(b);
                     if (ia >= 0 && ib >= 0) {
                       return ia < ib;
                     }
                     if (ia >= 0) {
                       return true;  // numbered before base
                     }
                     if (ib >= 0) {
                       return false;
                     }
                     return a < b;
                   });
}

// Per-character trash prop parameters (2026-12-11 audit): the prop used
// to spawn from one hard-coded point (0.50W, 0.45H) for every character,
// visibly detached from the hands that threw it. start/dx/arc/ball_w are
// fractions of the sprite window (W for x/width, H for y/arc); launch_s
// is anchored to the release cel at 60ms/cel (hoodie cel38, voyage cel41,
// xianjian cel14 slash, jiaojiao cel40, blackcat cel34, philosopher
// cel39, mech cel32). Facing mirror: start_x -> 1-x, dx -> -dx.
// mech （布里茨） frames were mirrored in place 2026-12-11 to face left
// like the rest of the cast, so his spec below is already the flipped
// one (hand on the right, throws right). xianjian's
// start is the slash point his paper flies into; his flight_s is the
// halves' flutter time.
struct TrashPropSpec {
  float launch_s;
  float start_x;
  float start_y;
  float dx;
  float arc;
  float ball_w;
  float flight_s;
};
TrashPropSpec TrashPropSpecFor(const std::wstring& character, bool dense) {
  if (!dense) {
    return {0.55f, 0.50f, 0.45f, 0.58f, 0.34f, 0.11f, 1.4f};  // legacy pack
  }
  if (character == L"hoodie") {
    // start_y 0.36 -> 0.34: shoe-graft fix grew the trash canvas
    // 396 -> 420px at the bottom, so the hand sits higher as a
    // fraction of H; 0.36 * 396 / 420 = 0.339 keeps the spawn on it.
    return {2.28f, 0.82f, 0.34f, 0.55f, 0.22f, 0.20f, 1.4f};
  }
  if (_wcsicmp(character.c_str(), L"voyage") == 0) {
    return {2.46f, 0.66f, 0.50f, 0.42f, 0.30f, 0.11f, 0.95f};
  }
  if (character == L"xianjian") {
    return {0.84f, 0.60f, 0.42f, 0.f, 0.f, 0.23f, 0.95f};
  }
  if (character == L"jiaojiao") {
    return {2.40f, 0.86f, 0.34f, 0.34f, 0.20f, 0.15f, 1.4f};
  }
  if (character == L"blackcat") {
    return {2.04f, 0.74f, 0.58f, 0.36f, 0.28f, 0.11f, 1.4f};
  }
  if (character == L"philosopher") {
    // start (0.84,0.60) -> (0.95,0.45): the old point sat on his hip;
    // at the cel39 release the throwing hand is extended to the canvas
    // right edge (alpha bbox right 242/255 = 0.95) at chest height
    // (2026-12-21 pets audit), so the ball spawned at his waist.
    return {2.34f, 0.95f, 0.45f, 0.30f, 0.30f, 0.11f, 1.4f};
  }
  if (character == L"mech") {
    return {1.92f, 0.86f, 0.52f, 0.38f, 0.22f, 0.11f, 1.1f};
  }
  return {0.55f, 0.50f, 0.45f, 0.58f, 0.34f, 0.11f, 1.4f};
}

}  // namespace

void PetWindow::PresentDibCache::Release() {
  if (mem_dc) {
    if (old) {
      SelectObject(mem_dc, old);
    }
    DeleteDC(mem_dc);
    mem_dc = nullptr;
  }
  if (dib) {
    DeleteObject(dib);
    dib = nullptr;
  }
  old = nullptr;
  bits = nullptr;
  w = 0;
  h = 0;
}

namespace {
// Lock PARGB BGRA rows out of a GDI+ bitmap. HBITMAP round-trips flatten
// alpha (see pet_window.h) — ULW must use these pixels, not GetHBITMAP.
bool ExtractPargb(Gdiplus::Bitmap& bmp, int w, int h, std::vector<BYTE>* pargb,
                  std::vector<BYTE>* alpha) {
  if (!pargb || w <= 0 || h <= 0 ||
      static_cast<int64_t>(w) * h > petguard::kMaxExtractPixels) {
    return false;
  }
  Gdiplus::BitmapData bd{};
  Gdiplus::Rect area(0, 0, w, h);
  Gdiplus::Status st =
      bmp.LockBits(&area, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &bd);
  const bool locked_pargb = (st == Gdiplus::Ok && bd.Scan0);
  if (!locked_pargb) {
    st = bmp.LockBits(&area, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB,
                      &bd);
  }
  if (st != Gdiplus::Ok || !bd.Scan0) {
    LogLineA("[pet] PARGB LockBits failed st=%d", static_cast<int>(st));
    return false;
  }
  const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
  try {
    pargb->assign(n * 4, 0);
    if (alpha) {
      alpha->assign(n, 0);
    }
  } catch (const std::bad_alloc&) {
    // A hostile/oversize pack must degrade to a missing cel, never
    // terminate the process (AUDIT3: uncaught bad_alloc).
    bmp.UnlockBits(&bd);
    pargb->clear();
    if (alpha) alpha->clear();
    LogLineA("[pet] PARGB alloc failed %dx%d", w, h);
    return false;
  }
  const BYTE* base = static_cast<const BYTE*>(bd.Scan0);
  int nonzero = 0;
  for (int y = 0; y < h; ++y) {
    const BYTE* row = base + static_cast<size_t>(y) * bd.Stride;
    BYTE* dst = pargb->data() + static_cast<size_t>(y) * w * 4;
    for (int x = 0; x < w; ++x) {
      const BYTE* p = row + static_cast<size_t>(x) * 4;
      BYTE b = p[0], g = p[1], r = p[2], a = p[3];
      // ARGB LockBits fallback: premultiply for ULW_ALPHA.
      if (!locked_pargb && a < 255) {
        if (a == 0) {
          b = g = r = 0;
        } else {
          b = static_cast<BYTE>((b * a) / 255);
          g = static_cast<BYTE>((g * a) / 255);
          r = static_cast<BYTE>((r * a) / 255);
        }
      }
      dst[x * 4 + 0] = b;
      dst[x * 4 + 1] = g;
      dst[x * 4 + 2] = r;
      dst[x * 4 + 3] = a;
      if (alpha) {
        (*alpha)[static_cast<size_t>(y) * w + x] = a;
      }
      if (a) {
        ++nonzero;
      }
    }
  }
  bmp.UnlockBits(&bd);
  static bool logged_first = false;
  if (!logged_first) {
    LogLineA("[pet] mask alpha %dx%d nonzero=%d", w, h, nonzero);
    logged_first = true;
  }
  return nonzero > 0;
}

}  // namespace

namespace {
// Cheap pre-decode validation for user-supplied images: file size +
// PNG IHDR dimensions from the first 24 bytes, so an oversize source
// is rejected before GDI+ allocates a full-size bitmap. Non-PNG data
// (renamed file) reports probed=false; callers then check the
// decoder's header dimensions before any scaled allocation.
struct ImageProbe {
  bool probed = false;  // PNG header parsed
  int w = 0;
  int h = 0;
  uint64_t file_bytes = 0;
};
ImageProbe ProbeImageFile(const std::wstring& path) {
  ImageProbe probe;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    probe.file_bytes =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return probe;
  }
  unsigned char header[24] = {};
  in.read(reinterpret_cast<char*>(header), sizeof(header));
  if (in.gcount() >= 24) {
    probe.probed = petguard::ParsePngSize(
        header, static_cast<size_t>(in.gcount()), &probe.w, &probe.h);
  }
  return probe;
}
// True when the source may proceed to decode. A probed PNG must meet
// the source caps outright; an unprobed file must at least meet the
// file-size cap (dimensions are checked again post-header in decode).
bool SourceProbeOk(const ImageProbe& probe) {
  if (probe.file_bytes > petguard::kMaxSourceFileBytes) return false;
  if (probe.probed) {
    return petguard::SourceImageOk(probe.w, probe.h, probe.file_bytes);
  }
  return true;
}
}  // namespace

std::vector<std::wstring> PetWindow::PetAssetRoots() {
  return {
      JoinPath(NativeDataDir(), L"pets"),
      JoinPath(ExeDir(), L"pets"),
      JoinPath(ExeDir(), L"assets\\pets"),
  };
}

void PetWindow::TryLoadSprite() {
  const std::wstring candidates[] = {
      JoinPath(NativeDataDir(), L"pet.png"),
      JoinPath(ExeDir(), L"pet.png"),
      JoinPath(ExeDir(), L"assets\\pet.png"),
  };
  EnsureGdiplus();
  for (const auto& path : candidates) {
    // Validate before decode: a user pet.png used to be capped by
    // width only, so 10x100000 went straight into PARGB (AUDIT3).
    const ImageProbe probe = ProbeImageFile(path);
    if (!SourceProbeOk(probe)) {
      LogLine(L"[pet] sprite rejected (oversize) %s", path.c_str());
      continue;
    }
    Gdiplus::Bitmap src(path.c_str());
    if (src.GetLastStatus() != Gdiplus::Ok) {
      continue;
    }
    sprite_w_ = static_cast<int>(src.GetWidth());
    sprite_h_ = static_cast<int>(src.GetHeight());
    if (!petguard::SourceImageOk(sprite_w_, sprite_h_, probe.file_bytes)) {
      LogLine(L"[pet] sprite rejected (dims %dx%d) %s", sprite_w_, sprite_h_,
              path.c_str());
      sprite_w_ = 0;
      sprite_h_ = 0;
      continue;
    }
    // Proportional cap on both dimensions (aspect preserved).
    if (sprite_w_ > kSpriteMaxW || sprite_h_ > petguard::kMaxSpriteH) {
      const double scale =
          (std::min)(static_cast<double>(kSpriteMaxW) / sprite_w_,
                     static_cast<double>(petguard::kMaxSpriteH) / sprite_h_);
      sprite_w_ = (std::max)(1, static_cast<int>(std::lround(sprite_w_ * scale)));
      sprite_h_ = (std::max)(1, static_cast<int>(std::lround(sprite_h_ * scale)));
    }
    base_sprite_h_ = sprite_h_;
    Gdiplus::Bitmap scaled(sprite_w_, sprite_h_, PixelFormat32bppPARGB);
    {
      Gdiplus::Graphics g(&scaled);
      g.Clear(Gdiplus::Color(0, 0, 0, 0));
      g.DrawImage(&src, 0, 0, sprite_w_, sprite_h_);
    }
    std::vector<BYTE> pargb;
    std::vector<BYTE> alpha;
    if (!ExtractPargb(scaled, sprite_w_, sprite_h_, &pargb, &alpha)) {
      continue;
    }
    sprite_pargb_ = std::move(pargb);
    sprite_alpha_ = std::move(alpha);
    HBITMAP hb = nullptr;
    scaled.GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hb);
    if (hb) {
      if (sprite_) {
        DeleteObject(sprite_);
      }
      sprite_ = hb;
    }
    break;
  }
}

void PetWindow::ClearFrames() {
  ReleaseScaledCels();
  for (auto* hb : frames_) {
    if (hb) {
      DeleteObject(hb);
    }
  }
  frames_.clear();
  frames_pargb_.clear();
  frames_pargb_flip_.clear();
  active_pose_files_.clear();
  decoded_cel_count_ = 0;
  predecode_cursor_ = 0;
  // Pose change retries bad cels (AUDIT7 F3): marks are per-pose-entry,
  // never carried through the pose cache.
  cel_failed_.clear();
  cel_failed_stamp_.clear();
  cel_failed_count_ = 0;
  last_good_frame_i_ = -1;
  sprite_pargb_flip_.clear();
  present_content_valid_ = false;
  ++mask_gen_counter_;
  frame_i_ = 0;
  dissolve_ = 0;
}

namespace {
std::wstring PoseCacheKey(const std::wstring& character,
                          const std::wstring& pose) {
  return character + L"\n" + pose;
}
bool IsHotPose(const std::wstring& pose) {
  return pose == L"idle" || pose == L"wait" || pose == L"pet" ||
         pose == L"enter" || pose == L"sleep" || pose == L"lie";
}
size_t PosePackBytes(const std::vector<std::vector<BYTE>>& v) {
  size_t total = 0;
  for (const auto& cel : v) {
    total += cel.size();
  }
  return total;
}
}  // namespace

void PetWindow::StorePoseCache() {
  if (frames_pargb_.empty() || pose_.empty()) {
    return;
  }
  // Partially decoded packs are cached too (audit #22): first play is
  // often interrupted by a pose switch (click→pet, grab→hold), and
  // discarding the decoded prefix meant the next entry re-decoded
  // from cel 0 on the UI thread. The entry carries the source paths
  // for the undecoded tail; RestorePoseCache hands them back and lazy
  // decode resumes. Only a pack with nothing decoded (or no canvas
  // frozen yet) is not worth caching.
  if (decoded_cel_count_ == 0 || sprite_w_ <= 0 || sprite_h_ <= 0) {
    return;
  }
  if (decoded_cel_count_ < frames_pargb_.size() &&
      active_pose_files_.size() != frames_pargb_.size()) {
    return;  // partial pack without a path table could never finish
  }
  PoseCelCacheEntry entry;
  entry.pargb = std::move(frames_pargb_);
  entry.flip = std::move(frames_pargb_flip_);
  entry.scaled = std::move(scaled_cels_);
  entry.scaled_alias = std::move(scaled_alias_);
  entry.files = std::move(active_pose_files_);
  entry.sprite_w = sprite_w_;
  entry.sprite_h = sprite_h_;
  entry.scaled_w = scaled_buf_w_;
  entry.scaled_h = scaled_buf_h_;
  entry.scaled_facing = scaled_facing_;
  scaled_buf_w_ = 0;
  scaled_buf_h_ = 0;
  scaled_facing_ = 0;
  scaled_gen_ = -1;
  // Aliased scaled slots are empty vectors, so this sum is the actual
  // occupancy — the shared pargb/flip buffer is counted exactly once.
  entry.bytes = PosePackBytes(entry.pargb) + PosePackBytes(entry.flip) +
                PosePackBytes(entry.scaled);
  const std::wstring key = PoseCacheKey(character_, pose_);
  auto it = pose_cache_.find(key);
  if (it != pose_cache_.end()) {
    pose_cache_bytes_ -= it->second.bytes;
    pose_cache_lru_.erase(it->second.lru_it);
    pose_cache_.erase(it);
  }
  pose_cache_lru_.push_front(key);
  entry.lru_it = pose_cache_lru_.begin();
  pose_cache_bytes_ += entry.bytes;
  pose_cache_[key] = std::move(entry);
  EnforceMemoryBudget();
}

bool PetWindow::RestorePoseCache(const std::wstring& pose) {
  auto it = pose_cache_.find(PoseCacheKey(character_, pose));
  if (it == pose_cache_.end()) {
    return false;
  }
  PoseCelCacheEntry entry = std::move(it->second);
  pose_cache_bytes_ -= entry.bytes;
  pose_cache_lru_.erase(entry.lru_it);
  pose_cache_.erase(it);
  frames_pargb_ = std::move(entry.pargb);
  frames_pargb_flip_ = std::move(entry.flip);
  scaled_cels_ = std::move(entry.scaled);
  scaled_alias_ = std::move(entry.scaled_alias);
  if (scaled_alias_.size() != scaled_cels_.size()) {
    // Flags must stay parallel to the slots; a mismatch would make
    // aliased (empty) slots look unbuilt, so drop the flags and let
    // GetScaledCelPtr rebuild (re-alias) them on demand.
    scaled_alias_.assign(scaled_cels_.size(), 0);
  }
  scaled_buf_w_ = entry.scaled_w;
  scaled_buf_h_ = entry.scaled_h;
  scaled_facing_ = entry.scaled_facing;
  scaled_gen_ = scaled_cels_.empty() ? -1 : mask_gen_counter_;
  frames_.assign(frames_pargb_.size(), nullptr);
  // Partial pack: keep the source paths so the undecoded tail can
  // still lazy-decode (EnsureDecodedCel / PredecodeNextCels). The
  // decoded count is recomputed from the slots, never trusted from
  // the entry, so it cannot drift from reality.
  active_pose_files_ = std::move(entry.files);
  decoded_cel_count_ = 0;
  last_good_frame_i_ = -1;
  for (size_t i = 0; i < frames_pargb_.size(); ++i) {
    if (!frames_pargb_[i].empty()) {
      ++decoded_cel_count_;
      if (last_good_frame_i_ < 0) {
        last_good_frame_i_ = static_cast<int>(i);
      }
    }
  }
  predecode_cursor_ = 0;
  sprite_w_ = entry.sprite_w;
  sprite_h_ = entry.sprite_h;
  if (pose == L"idle") {
    base_sprite_h_ = sprite_h_;
  }
  return true;
}

size_t PetWindow::CurrentPackBytes() const {
  // Aliased scaled slots are empty vectors, so this is actual
  // occupancy; the shared pargb/flip buffer counts exactly once.
  return PosePackBytes(frames_pargb_) + PosePackBytes(frames_pargb_flip_) +
         PosePackBytes(scaled_cels_);
}

void PetWindow::StripCachedScaledCels() {
  for (auto& kv : pose_cache_) {
    PoseCelCacheEntry& entry = kv.second;
    const size_t scaled_bytes = PosePackBytes(entry.scaled);
    if (scaled_bytes == 0 && entry.scaled.empty()) {
      continue;
    }
    entry.bytes -= scaled_bytes;
    pose_cache_bytes_ -= scaled_bytes;
    entry.scaled.clear();
    entry.scaled.shrink_to_fit();
    entry.scaled_alias.clear();
    entry.scaled_w = 0;
    entry.scaled_h = 0;
    entry.scaled_facing = 0;
  }
}

void PetWindow::EnforceMemoryBudget(int protect_scaled_idx) {
  // One budget for cache + current pose (AUDIT3: the old 96MiB covered
  // only the cache, so at 150% DPI the current pose's scaled cels
  // stacked on top to ~153MiB). Eviction order preserves smoothness:
  // derived scaled cels of cached packs go first (pargb kept, scaled
  // rebuilds lazily / pre-warms on restore), then whole cached packs
  // (non-hot LRU first), then current-pose scaled cels farthest from
  // the playhead. Current pargb is never evicted — it is bounded by
  // the pack validation caps instead.
  const size_t budget = petguard::kPetMemoryBudgetBytes;
  auto over_budget = [&] {
    return pose_cache_bytes_ + CurrentPackBytes() > budget;
  };
  if (!over_budget()) {
    return;
  }
  auto entry_pose = [](const std::wstring& key) {
    const size_t nl = key.find(L'\n');
    return nl == std::wstring::npos ? key : key.substr(nl + 1);
  };
  // Pass 1+2: strip scaled from cached packs, non-hot LRU first, then
  // hot LRU. One entry per iteration so we stop as soon as we fit.
  for (int pass = 0; pass < 2 && over_budget(); ++pass) {
    for (auto rit = pose_cache_lru_.rbegin();
         rit != pose_cache_lru_.rend() && over_budget(); ++rit) {
      const bool hot = IsHotPose(entry_pose(*rit));
      if ((pass == 0) == hot) {
        continue;
      }
      auto it = pose_cache_.find(*rit);
      if (it == pose_cache_.end()) {
        continue;
      }
      PoseCelCacheEntry& entry = it->second;
      const size_t scaled_bytes = PosePackBytes(entry.scaled);
      if (scaled_bytes == 0) {
        continue;
      }
      entry.bytes -= scaled_bytes;
      pose_cache_bytes_ -= scaled_bytes;
      entry.scaled.clear();
      entry.scaled.shrink_to_fit();
      entry.scaled_alias.clear();
      entry.scaled_w = 0;
      entry.scaled_h = 0;
      entry.scaled_facing = 0;
    }
  }
  // Pass 3: evict whole cached packs, non-hot LRU first, hot last.
  while (over_budget() && !pose_cache_lru_.empty()) {
    auto victim = pose_cache_lru_.end();
    for (auto rit = pose_cache_lru_.rbegin(); rit != pose_cache_lru_.rend();
         ++rit) {
      if (!IsHotPose(entry_pose(*rit))) {
        victim = std::prev(rit.base());
        break;
      }
    }
    if (victim == pose_cache_lru_.end()) {
      victim = std::prev(pose_cache_lru_.end());
    }
    auto it = pose_cache_.find(*victim);
    if (it != pose_cache_.end()) {
      pose_cache_bytes_ -= it->second.bytes;
      pose_cache_.erase(it);
    }
    pose_cache_lru_.erase(victim);
  }
  // Pass 4: current-pose scaled window — evict the resident cel
  // farthest from the playhead (behind it during forward play, the
  // turnaround end while ping-ponging). The displayed cel, the
  // crossfade partner and the just-built cel are protected.
  const int next_i = CrossfadeActive() ? CrossfadeNextIndex() : -1;
  while (over_budget()) {
    int victim = -1;
    int victim_dist = -1;
    for (size_t i = 0; i < scaled_cels_.size(); ++i) {
      if (scaled_cels_[i].empty()) {
        continue;
      }
      const int idx = static_cast<int>(i);
      if (idx == protect_scaled_idx || idx == frame_i_ || idx == next_i) {
        continue;
      }
      const int dist = idx > frame_i_ ? idx - frame_i_ : frame_i_ - idx;
      if (dist > victim_dist) {
        victim_dist = dist;
        victim = idx;
      }
    }
    if (victim < 0) {
      break;  // only protected cels + current pargb remain: bounded
    }
    scaled_cels_[static_cast<size_t>(victim)].clear();
    scaled_cels_[static_cast<size_t>(victim)].shrink_to_fit();
    if (static_cast<size_t>(victim) < scaled_alias_.size()) {
      scaled_alias_[static_cast<size_t>(victim)] = 0;
    }
  }
}

void PetWindow::InvalidatePoseCache() {
  pose_cache_.clear();
  pose_cache_lru_.clear();
  pose_cache_bytes_ = 0;
}

void PetWindow::LoadPrefs() {
  std::ifstream in(JoinPath(NativeDataDir(), L"pet.json"));
  if (!in) {
    return;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  auto field = [&](const char* key) -> std::string {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) {
      return {};
    }
    const size_t colon = json.find(':', p + needle.size());
    if (colon == std::string::npos) {
      return {};
    }
    p = json.find('"', colon + 1);
    if (p == std::string::npos) {
      return {};
    }
    ++p;
    std::string v;
    while (p < json.size() && json[p] != '"') {
      if (json[p] == '\\' && p + 1 < json.size()) {
        ++p;
      }
      v.push_back(json[p++]);
    }
    return v;
  };
  auto bool_field = [&](const char* key, bool fallback) -> bool {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) {
      return fallback;
    }
    p = json.find(':', p + needle.size());
    if (p == std::string::npos) {
      return fallback;
    }
    ++p;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) {
      ++p;
    }
    if (p + 4 <= json.size() && json.compare(p, 4, "true") == 0) {
      return true;
    }
    if (p + 5 <= json.size() && json.compare(p, 5, "false") == 0) {
      return false;
    }
    return fallback;
  };
  auto num_field = [&](const char* key, double fallback) -> double {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) {
      return fallback;
    }
    p = json.find(':', p + needle.size());
    if (p == std::string::npos) {
      return fallback;
    }
    return std::atof(json.c_str() + p + 1);
  };
  const std::string ch = field("character");
  const std::string pose = field("pose");
  if (!ch.empty()) {
    character_ = WidenUtf8(ch);
  }
  if (!pose.empty()) {
    pose_ = WidenUtf8(pose);
  }
  // 宠物气泡固定开启：宠物出现即接管分页切换，设置页已移除开关。
  // 强制忽略旧配置里的 false，避免升级后行为不一致。
  show_page_bubbles_ = true;
  menu_hint_shown_ = bool_field("menu_hint_shown", false);
  const double scale = num_field("size_scale", 1.0);
  if (scale >= 0.5 && scale <= 2.0) {
    size_scale_ = static_cast<float>(scale);
  }
  // P2: restored position (new fields; existing keys untouched).
  const double px = num_field("pos_x", 0.0);
  const double py = num_field("pos_y", 0.0);
  if (px != 0.0 || py != 0.0) {
    pos_x_ = static_cast<float>(px);
    pos_y_ = static_cast<float>(py);
    has_saved_pos_ = true;
  }
}

void PetWindow::PersistPrefs() {
  std::ostringstream out;
  out << "{\n  \"character\":\"" << NarrowUtf8(character_) << "\",\n  \"pose\":\""
      << NarrowUtf8(pose_) << "\",\n  \"show_page_bubbles\": "
      << (show_page_bubbles_ ? "true" : "false")
      << ",\n  \"menu_hint_shown\": " << (menu_hint_shown_ ? "true" : "false")
      << ",\n  \"size_scale\": "
      << size_scale_ << ",\n  \"pos_x\": " << static_cast<int>(std::lround(pos_x_))
      << ",\n  \"pos_y\": " << static_cast<int>(std::lround(pos_y_))
      << "\n}\n";
  AtomicWriteUtf8File(JoinPath(NativeDataDir(), L"pet.json"), out.str());
}

void PetWindow::LoadCharacters() {
  character_ids_.clear();
  auto push_unique = [&](const std::wstring& name) {
    if (name.empty() || _wcsicmp(name.c_str(), L"pixehood") == 0 ||
        character_ids_.size() >= petguard::kMaxCharactersListed) {
      return;
    }
    // Case-insensitive dedupe: Hoodie and hoodie are one character on
    // a case-insensitive filesystem; listing both split the calibrated
    // branches (frame intervals / props) from the frames.
    for (const auto& existing : character_ids_) {
      if (_wcsicmp(existing.c_str(), name.c_str()) == 0) {
        return;
      }
    }
    character_ids_.push_back(name);
  };
  // A character directory only registers when it actually contains a
  // pose pack (AUDIT3: any empty directory used to register, and
  // selecting it persisted a blank pet). The check is directory
  // listing only — no image decode, bounded per root — so it never
  // stalls the UI. Flat files only register when their pose token is
  // a known pose (foo_bar.png no longer invents character "foo").
  auto dir_has_pose_pack = [](const std::wstring& char_root) {
    const wchar_t* poses[] = {L"idle", L"sleep", L"wait", L"pet",
                              L"fall", L"hold",  L"trash", L"enter"};
    for (const wchar_t* pose : poses) {
      WIN32_FIND_DATAW fd{};
      HANDLE h = FindFirstFileW(
          JoinPath(JoinPath(char_root, pose), L"*.png").c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) {
        continue;
      }
      bool found = false;
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
          found = true;
          break;
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
      if (found) {
        return true;
      }
    }
    return false;
  };
  const auto roots = PetAssetRoots();
  // PetAssetRoots order: [user data pets, exe pets, exe assets\pets].
  // Scan the built-in root FIRST and with the built-in scan cap: it ships
  // 2037 flat PNGs, so the user-pack cap (1024) truncated the listing
  // mid-alphabet and the last built-in characters never registered
  // (AUDIT4 R1); scanning it first also keeps the 128-character listing
  // cap from being crowded out by user-pack junk. Pose loading keeps its
  // own root priority (user packs still override built-in art).
  std::vector<size_t> root_order;
  if (roots.size() == 3) {
    root_order = {2, 0, 1};
  } else {
    for (size_t i = 0; i < roots.size(); ++i) root_order.push_back(i);
  }
  for (const size_t root_index : root_order) {
    const std::wstring& root = roots[root_index];
    const bool builtin_root = roots.size() == 3 && root_index == 2;
    const size_t scan_limit = petguard::ScanEntryLimit(builtin_root);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(root, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }
    size_t scanned = 0;
    do {
      if (++scanned > scan_limit) {
        LogLine(L"[pet] character scan truncated root=%s limit=%zu",
                root.c_str(), scan_limit);
        break;
      }
      const std::wstring name = fd.cFileName;
      if (name.empty() || name[0] == L'.') {
        continue;
      }
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        // Character dirs contain pose subdirs; skip known pose & asset dirs.
        std::wstring lower = name;
        for (wchar_t& c : lower) {
          if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        }
        if (petguard::IsKnownPoseName(lower) ||
            _wcsicmp(name.c_str(), L"props") == 0) {
          continue;
        }
        if (dir_has_pose_pack(JoinPath(root, name))) {
          push_unique(name);
        } else {
          LogLine(L"[pet] character dir skipped (no pose pack) %s\\%s",
                  root.c_str(), name.c_str());
        }
        continue;
      }
      // Flat layout: hoodie_idle_0.png / my_pet_idle_12.png
      const petguard::FlatPackName flat = petguard::ParseFlatPackName(name);
      if (flat.ok) {
        push_unique(flat.character);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    // Keep scanning every root — a user pet in NativeDataDir\pets must not hide
    // the built-in characters in assets\pets (previously showed only one).
  }
  if (character_ids_.empty()) {
    character_ids_.push_back(L"hoodie");
  }
  std::sort(character_ids_.begin(), character_ids_.end());
  // Prefer product default when prefs are empty / unknown.
  bool has_hoodie = false;
  for (const auto& id : character_ids_) {
    if (id == L"hoodie") {
      has_hoodie = true;
      break;
    }
  }
  if (has_hoodie && (character_.empty() || character_ == L"default")) {
    character_ = L"hoodie";
  }
}

void PetWindow::LoadPosePacks() {
  pose_names_.clear();
  pose_files_.clear();
  char_scale_factor_ = 0.0;
  idle_canvas_h_ = 0;
  petguard::PackReport report;
  const auto roots = PetAssetRoots();
  const wchar_t* poses[] = {L"idle", L"sleep", L"wait", L"pet",
                            L"fall", L"hold",  L"trash", L"enter"};
  // Truncation priority when budgets bind (lower = keep): idle/rest
  // poses first, loop/one-shot tails (hold/fall) give up frames first.
  auto pose_priority = [](const std::wstring& pose) {
    if (pose == L"idle") return 0;
    if (pose == L"sleep") return 1;
    if (pose == L"wait") return 2;
    if (pose == L"pet") return 3;
    if (pose == L"enter") return 4;
    if (pose == L"trash") return 5;
    if (pose == L"fall") return 6;
    return 7;  // hold
  };
  // Standalone sleep exists only for xianjian (its wait pose, leaning on
  // the tree); other characters never load a sleep pack.
  std::vector<const wchar_t*> active_poses;
  for (size_t pi = 0; pi < sizeof(poses) / sizeof(poses[0]); ++pi) {
    if (wcscmp(poses[pi], L"sleep") == 0 && character_ != L"xianjian") {
      continue;
    }
    active_poses.push_back(poses[pi]);
  }
  // Directory scans are metadata-only (names + file sizes from
  // FindFirstFile) and entry-capped, so validation never decodes an
  // image or stalls the UI before load. Oversize files are dropped
  // here; dimension checks happen on PNG headers below.
  constexpr size_t kMaxScanEntries = 8192;
  constexpr size_t kMaxCollectedFiles = 2048;
  auto scan_dir = [&](const std::wstring& dir) {
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*.png").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      return files;
    }
    size_t scanned = 0;
    do {
      if (++scanned > kMaxScanEntries) {
        report.truncated_frames += 1;
        LogLine(L"[pet] pose dir scan truncated %s", dir.c_str());
        break;
      }
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        continue;
      }
      const uint64_t bytes =
          (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
      if (bytes > petguard::kMaxSourceFileBytes) {
        ++report.dropped_files;
        continue;
      }
      if (files.size() < kMaxCollectedFiles) {
        files.push_back(JoinPath(dir, fd.cFileName));
      } else {
        report.truncated_frames += 1;
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    SortFrameFilesNumeric(&files);
    return files;
  };
  auto scan_flat = [&](const std::wstring& root, const wchar_t* pose) {
    // Python assets: hoodie_idle_0.png … (base hoodie_idle.png is NOT a
    // cel when numbered cels exist). Files must parse as exactly this
    // character+pose — the old prefix glob swallowed hoodie_idleX_0.png
    // into the idle pack.
    const std::wstring pattern =
        JoinPath(root, character_ + L"_" + pose + L"*.png");
    std::vector<std::wstring> numbered;
    std::vector<std::wstring> base;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      return numbered;
    }
    size_t scanned = 0;
    do {
      if (++scanned > kMaxScanEntries) {
        report.truncated_frames += 1;
        break;
      }
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        continue;
      }
      const petguard::FlatPackName flat =
          petguard::ParseFlatPackName(fd.cFileName);
      if (!flat.ok || _wcsicmp(flat.character.c_str(), character_.c_str()) != 0 ||
          flat.pose != pose) {
        continue;
      }
      const uint64_t bytes =
          (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
      if (bytes > petguard::kMaxSourceFileBytes) {
        ++report.dropped_files;
        continue;
      }
      const std::wstring path = JoinPath(root, fd.cFileName);
      if (flat.index >= 0) {
        if (numbered.size() < kMaxCollectedFiles) {
          numbered.push_back(path);
        } else {
          report.truncated_frames += 1;
        }
      } else {
        base.push_back(path);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!numbered.empty()) {
      SortFrameFilesNumeric(&numbered);
      return numbered;
    }
    if (!base.empty()) {
      // No numbered cels → fall back to the single base image.
      return std::vector<std::wstring>{base.front()};
    }
    return numbered;
  };
  struct FoundPose {
    std::wstring pose;
    std::vector<std::wstring> files;
    std::wstring root;
    size_t cel_bytes = 0;  // estimated decoded bytes per cel
  };
  std::vector<FoundPose> found;
  // Per-pose root fallback (AUDIT3: a partial same-name user pack used
  // to shadow the whole built-in character — idle-only custom hoodie
  // lost wait/pet/trash/... with no hint). Each pose independently
  // takes the highest-priority root that provides it, so missing
  // poses fall back to the built-in pack.
  for (const wchar_t* pose : active_poses) {
    for (const auto& root : roots) {
      std::vector<std::wstring> files =
          scan_dir(JoinPath(JoinPath(root, character_), pose));
      if (files.empty()) {
        files = scan_flat(root, pose);
      }
      if (!files.empty()) {
        found.push_back({pose, std::move(files), root, 0});
        break;
      }
    }
  }
  if (found.empty()) {
    // Flat pets/<pose>/ generic pack (no character level).
    for (const auto& root : roots) {
      for (const wchar_t* pose : active_poses) {
        std::vector<std::wstring> files = scan_dir(JoinPath(root, pose));
        if (!files.empty()) {
          found.push_back({pose, std::move(files), root, 0});
        }
      }
      if (!found.empty()) {
        break;
      }
    }
  }
  // Probe the first few cels of a pose (PNG headers only). A pose
  // whose probed cels are all oversize is dropped outright instead of
  // decoding into blank frames; unprobeable (non-PNG) cels defer to
  // the decode-time dimension guard.
  auto probe_pose = [&](const FoundPose& fp, int* src_w, int* src_h) {
    *src_w = 0;
    *src_h = 0;
    const size_t tries = (std::min)(fp.files.size(), size_t{3});
    bool saw_probed = false;
    for (size_t i = 0; i < tries; ++i) {
      const ImageProbe probe = ProbeImageFile(fp.files[i]);
      if (!probe.probed) {
        continue;
      }
      saw_probed = true;
      if (petguard::SourceImageOk(probe.w, probe.h, probe.file_bytes)) {
        *src_w = probe.w;
        *src_h = probe.h;
        return true;
      }
    }
    return !saw_probed;  // unknown format: let decode-time guard decide
  };
  // Capture the per-character constant decode factor from the idle
  // pack's first valid cel (see char_scale_factor_ in the header),
  // clamped so a tiny idle cannot blow up every other pose.
  if (!IsPixelArtCharacter(character_)) {
    for (const auto& fp : found) {
      if (fp.pose != L"idle") {
        continue;
      }
      int src_w = 0;
      int src_h = 0;
      if (probe_pose(fp, &src_w, &src_h) && src_h > 0) {
        idle_canvas_h_ = src_h;
      } else if (!fp.files.empty()) {
        // Non-PNG idle: decoder header dimensions, still cap-checked.
        EnsureGdiplus();
        Gdiplus::Bitmap probe(fp.files[0].c_str());
        if (probe.GetLastStatus() == Gdiplus::Ok &&
            petguard::SourceImageOk(static_cast<int>(probe.GetWidth()),
                                    static_cast<int>(probe.GetHeight()), 0)) {
          idle_canvas_h_ = static_cast<int>(probe.GetHeight());
        }
      }
      if (idle_canvas_h_ > 0) {
        const double raw = 220.0 / idle_canvas_h_;
        char_scale_factor_ = petguard::ClampCharScaleFactor(raw);
        if (char_scale_factor_ < raw) {
          report.factor_clamped = true;
        }
      }
      break;
    }
  }
  // Validate poses + estimate decoded size, then apply frame/byte
  // budgets as one plan (truncation degrades animation length, never
  // blanks a pose: every kept pose retains at least one frame).
  std::vector<FoundPose> kept;
  for (auto& fp : found) {
    int src_w = 0;
    int src_h = 0;
    if (!probe_pose(fp, &src_w, &src_h)) {
      ++report.dropped_poses;
      LogLine(L"[pet] pose dropped (oversize cels) character=%s pose=%s "
              L"root=%s",
              character_.c_str(), fp.pose.c_str(), fp.root.c_str());
      continue;
    }
    if (src_w > 0 && src_h > 0) {
      const int legacy_max_h =
          (character_ == L"xianjian" &&
           (fp.pose == L"sleep" || fp.pose == L"enter"))
              ? 285
              : 220;
      int canvas_w = src_w;
      int canvas_h = src_h;
      if (!IsPixelArtCharacter(character_)) {
        petguard::ComputeCanvasDims(src_w, src_h, char_scale_factor_,
                                    legacy_max_h, &canvas_w, &canvas_h);
      }
      fp.cel_bytes = petguard::CelPargbBytes(canvas_w, canvas_h);
    }
    kept.push_back(std::move(fp));
  }
  std::vector<petguard::PoseBudgetInput> inputs;
  for (const auto& fp : kept) {
    inputs.push_back(
        {fp.files.size(), fp.cel_bytes, pose_priority(fp.pose)});
  }
  const petguard::PoseBudgetPlan plan = petguard::PlanPoseBudgets(inputs);
  report.truncated_frames += plan.truncated_frames;
  bool has_idle = false;
  for (size_t i = 0; i < kept.size(); ++i) {
    if (kept[i].files.size() > plan.allowed_frames[i]) {
      kept[i].files.resize(plan.allowed_frames[i]);
    }
    if (kept[i].pose == L"idle") {
      has_idle = true;
    }
    pose_names_.push_back(kept[i].pose);
    pose_files_.push_back(std::move(kept[i].files));
  }
  report.missing_idle = !pose_names_.empty() && !has_idle;
  pending_pack_notice_ = petguard::PackNoticeText(report);
  // Diagnostic (aspect audit): which root supplied each pose — a user
  // pack shadowing built-ins is indistinguishable from a geometry bug
  // without this. Frame lists are summarised, not dumped whole (a
  // custom pack could carry thousands of names).
  LogLine(L"[pet] load character=%s idle_canvas_h=%d "
          L"char_scale_factor=%.6f poses=%zu dropped_files=%zu "
          L"dropped_poses=%zu truncated=%zu missing_idle=%d",
          character_.c_str(), idle_canvas_h_, char_scale_factor_,
          pose_names_.size(), report.dropped_files, report.dropped_poses,
          report.truncated_frames, report.missing_idle ? 1 : 0);
  for (size_t i = 0; i < kept.size(); ++i) {
    const auto& files = pose_files_[i];
    auto base_name = [](const std::wstring& f) {
      const size_t slash = f.find_last_of(L"\\/");
      return slash == std::wstring::npos ? f : f.substr(slash + 1);
    };
    LogLine(L"[pet] pose=%s frames=%zu root=%s first=%s last=%s",
            kept[i].pose.c_str(), files.size(), kept[i].root.c_str(),
            files.empty() ? L"(none)" : base_name(files.front()).c_str(),
            files.empty() ? L"(none)" : base_name(files.back()).c_str());
  }
}

void PetWindow::FlushPackNotice() {
  if (pending_pack_notice_.empty() || !hwnd_) {
    return;
  }
  const std::wstring notice = pending_pack_notice_;
  pending_pack_notice_.clear();
  SayText(notice);
}

void PetWindow::SetCharacter(const std::wstring& character) {
  const std::wstring previous = character_;
  const std::wstring candidate =
      character == L"pixehood" ? L"hoodie" : character;
  // Reset transient overlays / transition state so previous character's
  // butterfly, trash prop, or enter sequence never bleeds onto the new one.
  bfly_env_ = 0.f;
  bfly_reach_ = 0.f;
  trash_prop_start_s_ = -1.f;
  enter_done_ = false;
  enter_reverse_ = false;
  enter_target_.clear();
  rest_anchor_valid_ = false;
  hearts_.clear();
  // Character switch (and the pose-pack rescan below) invalidates every
  // cached pack — keys are per character and pack contents may differ.
  InvalidatePoseCache();
  // Drop the old character's live frames NOW: the SetPose below would
  // otherwise park them in the cache under the NEW character's key
  // (StorePoseCache keys by the already-updated character_).
  ClearFrames();
  character_ = candidate;
  LoadPosePacks();
  if (pose_names_.empty()) {
    // Blank-pet guard (AUDIT3): an empty/invalid pack must never be
    // committed or persisted. Fall back to the previous character,
    // then the built-in default, then any listed character with a
    // usable pack, and tell the user what happened.
    std::vector<std::wstring> fallbacks;
    auto add_fallback = [&](const std::wstring& name) {
      if (name.empty() || name == candidate) return;
      for (const auto& f : fallbacks) {
        if (f == name) return;
      }
      fallbacks.push_back(name);
    };
    add_fallback(previous);
    add_fallback(L"hoodie");
    for (const auto& id : character_ids_) add_fallback(id);
    bool recovered = false;
    for (const auto& fallback : fallbacks) {
      character_ = fallback;
      LoadPosePacks();
      if (!pose_names_.empty()) {
        recovered = true;
        break;
      }
    }
    if (!recovered) {
      // Nothing usable anywhere: keep the candidate name in memory
      // only (never persist a blank pet) and say so.
      character_ = candidate;
      pose_names_.clear();
      pose_files_.clear();
      pending_pack_notice_ = L"宠物包无效，未找到可用宠物";
      LogLine(L"[pet] character rejected, no fallback character=%s",
              candidate.c_str());
      FlushPackNotice();
      return;
    }
    pending_pack_notice_ = L"宠物包无效，已切回可用宠物";
    LogLine(L"[pet] character rejected character=%s fallback=%s",
            candidate.c_str(), character_.c_str());
  }
  SetPose(pose_names_[0]);
  PersistPrefs();
  FlushPackNotice();
}

void PetWindow::SetPose(const std::wstring& pose) {
  // Idle re-asserts the same pose every few seconds (ScheduleIdle after the
  // dwell expires). Re-decoding the whole pose
  // pack from disk on each of those caused periodic hitches while the app was
  // otherwise idle, so a no-op pose change returns immediately.
  if (pose == pose_ && !frames_pargb_.empty()) {
    return;
  }
  // v2 layer C — capture the outgoing display cel for a ~150ms ease
  // dissolve into the new pose (visual layer only). AUDIT3 seam fix:
  // the dissolve now also covers the seams that used to hard-cut —
  // fall→idle (landing recovery end), the whole rest chain
  // idle↔enter↔wait/sleep (enter tail → wait head, wait/sleep at an
  // arbitrary ping-pong phase → reversed enter, enter head → idle) —
  // on top of the original calm idle/wait/pet switches. Drag/hold/
  // trash entry stay hard cuts (mouse/physics own the position; trash
  // is a designed one-shot), pixel art stays crisp. Incoming
  // sleep/lie renders through the fast path while the dissolve runs
  // (see Present), outgoing sleep builds its scaled cel on demand
  // below, so neither side needs the GDI+ path for the blend.
  auto is_rest_pose = [](const std::wstring& p) {
    return p == L"idle" || p == L"wait" || p == L"sleep" ||
           p == L"lie" || p == L"enter";
  };
  const bool rest_seam =
      pose != pose_ && is_rest_pose(pose_) && is_rest_pose(pose);
  const bool fall_to_idle = pose_ == L"fall" && pose == L"idle";
  {
    auto calm = [](const std::wstring& p) {
      return p == L"idle" || p == L"wait" || p == L"pet";
    };
    // The outgoing display cel: its scaled slot, or — when that slot
    // aliases the pargb/flip cel (display size == canvas) — the source
    // cel itself. Either way it is copied below, so the dissolve keeps
    // its own snapshot while the pose cache moves/clears underneath.
    const std::vector<BYTE>* cur_scaled = nullptr;
    if (frame_i_ >= 0 &&
        static_cast<size_t>(frame_i_) < scaled_cels_.size()) {
      if (!scaled_cels_[static_cast<size_t>(frame_i_)].empty()) {
        cur_scaled = &scaled_cels_[static_cast<size_t>(frame_i_)];
      } else if (static_cast<size_t>(frame_i_) < scaled_alias_.size() &&
                 scaled_alias_[static_cast<size_t>(frame_i_)]) {
        cur_scaled = ScaledAliasSource(frame_i_, scaled_facing_);
      }
    }
    int cap_w = scaled_buf_w_;
    int cap_h = scaled_buf_h_;
    const bool dissolve_seam =
        (calm(pose_) && calm(pose)) || rest_seam || fall_to_idle;
    if (!cur_scaled && dissolve_seam && !frames_pargb_.empty()) {
      // Outgoing sleep/lie never built a scaled slot (GDI+ Paint path),
      // and a just-entered pose may not have Presented yet. Build the
      // one outgoing cel at display size so the seam still dissolves
      // instead of hard-cutting (AUDIT3 §2.1/2.5).
      cur_scaled = GetScaledCelPtr(frame_i_, ScaledW(), ScaledH());
      cap_w = ScaledW();
      cap_h = ScaledH();
    }
    const bool has_cur_scaled =
        cur_scaled && !cur_scaled->empty() && cap_w > 0 && cap_h > 0 &&
        cur_scaled->size() >= petguard::CelPargbBytes(cap_w, cap_h);
    // No present_content_valid_ requirement: the captured cel comes
    // from the live frame pack, so a pose switched away before its
    // first Present (rapid clicks, enter tail) still dissolves.
    if (hwnd_ && !dragging_ && !falling_ &&
        !IsPixelArtCharacter(character_) && dissolve_seam &&
        has_cur_scaled) {
      trans_src_pargb_ = *cur_scaled;
      trans_src_w_ = cap_w;
      trans_src_h_ = cap_h;
      trans_anchor_valid_ = false;  // align block below may set it
      {
        double sum_a = 0.0;
        double sum_ax = 0.0;
        for (int y = 0; y < cap_h; ++y) {
          const BYTE* row =
              trans_src_pargb_.data() + static_cast<size_t>(y) * cap_w * 4;
          for (int x = 0; x < cap_w; ++x) {
            const double a = row[x * 4 + 3];
            sum_a += a;
            sum_ax += a * x;
          }
        }
        trans_src_cx_ =
            sum_a > 0.0 ? static_cast<float>(sum_ax / sum_a) : cap_w / 2.f;
      }
      trans_scaled_.clear();
      trans_scaled_w_ = 0;
      trans_scaled_h_ = 0;
      trans_start_s_ = anim_time_s_;
      trans_active_ = true;
    } else {
      trans_active_ = false;
    }
  }
  // Horizontal seam compensation (2026-12-11 audit): pose packs have
  // different canvas widths and figure placements, and the window's left
  // edge is fixed across a pose switch, so the figure's alpha centroid
  // jumped sideways at seams (入 trash up to 47 source px for
  // philosopher, trash→enter up to 70 for blackcat). Align the incoming
  // first cel's centroid onto the outgoing cel's by shifting pos_x_ at
  // the trash seams (into trash from any calm pose, trash→enter/idle,
  // and the post-trash enter→wait landing) — the generic form of the
  // audit's offset table, which only fits idle entry. AUDIT3 extends
  // the same compensation to the two remaining jump seams:
  //   * fall→idle aligns directly onto the fall tail centroid
  //     (jiaojiao measured −74.5px: the wide fall canvas halves);
  //   * the rest chain idle↔enter↔wait/sleep aligns onto a fixed
  //     screen-space anchor captured at cycle start (see
  //     rest_anchor_* in the header) — aligning seam-to-seam would
  //     random-walk pos_x_ by the packs' centroid wander, anchoring
  //     to the cycle start cannot. If the pet moved mid-cycle (drag,
  //     clamp), the anchor re-bases on the current position instead
  //     of snapping back.
  // Drag/hold (mouse owns the position) and pet (designed lunge)
  // remain excluded. Fall/rest compensation is capped so a
  // pathological custom pack cannot teleport the pet; the trash
  // chain keeps its historical uncapped behaviour.
  auto calm_ground = [](const std::wstring& p) {
    return p == L"idle" || p == L"wait" || p == L"enter" || p == L"trash";
  };
  const bool trash_seam =
      pose_ == L"trash" || pose == L"trash" ||
      (post_trash_wait_ && pose_ == L"enter" &&
       (pose == L"wait" || pose == L"idle"));
  const bool align_centroid =
      !dragging_ && !falling_ && pose != pose_ &&
      ((trash_seam && calm_ground(pose_) && calm_ground(pose)) ||
       fall_to_idle || rest_seam);
  float old_centroid_disp = 0.f;
  bool have_old_centroid = false;
  float align_target_cx = 0.f;
  bool have_align_target = false;
  const bool align_is_rest = rest_seam && !trash_seam;
  const float align_cap = trash_seam ? 0.f : 160.f;
  auto cel_centroid_disp = [this](float* out) {
    if (frame_i_ < 0 ||
        static_cast<size_t>(frame_i_) >= frames_pargb_.size() ||
        sprite_w_ <= 0 || sprite_h_ <= 0) {
      return false;
    }
    const std::vector<BYTE>& cel =
        frames_pargb_[static_cast<size_t>(frame_i_)];
    if (cel.size() < petguard::CelPargbBytes(sprite_w_, sprite_h_)) {
      return false;
    }
    double sum_a = 0.0;
    double sum_ax = 0.0;
    for (int y = 0; y < sprite_h_; ++y) {
      const BYTE* row = cel.data() + static_cast<size_t>(y) * sprite_w_ * 4;
      for (int x = 0; x < sprite_w_; ++x) {
        const double a = row[x * 4 + 3];
        sum_a += a;
        sum_ax += a * x;
      }
    }
    if (sum_a <= 0.0) {
      return false;
    }
    double cx = sum_ax / sum_a;
    if (facing_ < 0) {
      cx = (sprite_w_ - 1) - cx;
    }
    // Map through the same fit EnsureScaledCel applies (canvas ->
    // display rect): when the 24px floor / per-dimension rounding skews
    // the display aspect, the cel letterboxes with a fit.left offset
    // and a scale narrower than ScaledW()/sprite_w_ — ignoring that
    // misplaces the compensation by the letterbox amount.
    const RECT fit =
        FitContainBottomCenter(sprite_w_, sprite_h_, ScaledW(), ScaledH());
    const double fit_w = static_cast<double>(fit.right - fit.left);
    *out = static_cast<float>(fit.left + cx * fit_w / sprite_w_);
    return true;
  };
  if (align_centroid) {
    if (frame_i_ >= 0 &&
        static_cast<size_t>(frame_i_) < frames_pargb_.size()) {
      EnsureDecodedCel(static_cast<size_t>(frame_i_));
    }
    have_old_centroid = cel_centroid_disp(&old_centroid_disp);
    if (have_old_centroid) {
      if (align_is_rest && rest_anchor_valid_ &&
          std::fabs(pos_x_ - rest_anchor_pos_x_) <= 1.f) {
        align_target_cx = rest_anchor_cx_;
      } else {
        align_target_cx = pos_x_ + old_centroid_disp;
        if (align_is_rest) {
          // Cycle start (or the pet moved mid-cycle): (re)base the
          // anchor on where the figure actually is now.
          rest_anchor_cx_ = align_target_cx;
          rest_anchor_valid_ = true;
        }
      }
      have_align_target = true;
      if (trans_active_) {
        // Keep the dissolve ghost on the same screen centroid the
        // incoming cel is being aligned to (see EnsureTransCel).
        trans_anchor_cx_ = align_target_cx;
        trans_anchor_valid_ = true;
      }
    }
  }
  // Park the outgoing pose's decoded cels in the cache before
  // ClearFrames() wipes them — the next switch back is then a memcpy,
  // not a full PNG re-decode.
  StorePoseCache();
  pose_ = pose;
  sleep_anim_dir_ = 1;
  if (pose != L"enter") {
    enter_done_ = false;  // a stale completion must never fire later
    enter_reverse_ = false;
    enter_target_.clear();
  }
  if (pose != L"trash") {
    trash_prop_start_s_ = -1.f;
  }
  // 剑仙倚树：Doubao 原图已面朝左；勿镜像，也勿继承走路/拖拽朝向。
  // facing_=1 = 按素材原向（朝左）。
  if (character_ == L"xianjian" && (pose == L"sleep" || pose == L"lie")) {
    facing_ = 1;
  }
  ClearFrames();
  std::vector<std::wstring> files;
  for (size_t i = 0; i < pose_names_.size(); ++i) {
    if (pose_names_[i] == pose) {
      files = pose_files_[i];
      break;
    }
  }
  if (files.empty()) {
    return;
  }
  // Cache hit: frames_pargb_/flips and the pose stride are already in place —
  // skip the decode loop and share the tail.
  const bool restored = RestorePoseCache(pose);
  if (!restored) {
    EnsureGdiplus();
    // Lazy/progressive per-cel decoding: decode only the initial cel now so
    // switching into a 30–66 cel pack never hitches the UI thread, and freeze
    // sprite_w_/sprite_h_ from that cel; remaining cels decode on demand / in Tick.
    active_pose_files_ = std::move(files);
    frames_.assign(active_pose_files_.size(), nullptr);
    frames_pargb_.assign(active_pose_files_.size(), {});
    decoded_cel_count_ = 0;
    predecode_cursor_ = 0;
    sprite_w_ = 0;
    sprite_h_ = 0;
    const size_t first_idx =
        (pose == L"enter" && enter_reverse_ && !active_pose_files_.empty())
            ? (active_pose_files_.size() - 1)
            : 0;
    if (!EnsureDecodedCel(first_idx)) {
      for (size_t i = 0; i < active_pose_files_.size(); ++i) {
        if (i != first_idx && EnsureDecodedCel(i)) {
          // Seed the last-good frame so a bad first cel holds this
          // frame instead of the placeholder (AUDIT7 F3).
          last_good_frame_i_ = static_cast<int>(i);
          break;
        }
      }
    } else {
      last_good_frame_i_ = static_cast<int>(first_idx);
    }
  }  // if (!restored)
  if (pose == L"enter" && enter_reverse_ && !frames_.empty()) {
    frame_i_ = static_cast<int>(frames_.size()) - 1;
    frame_pos_ = static_cast<float>(frame_i_);
  } else {
    frame_i_ = 0;
    frame_pos_ = 0.f;
  }
  // Diagnostic (aspect audit): first displayed cel + the full geometry
  // chain that sizes it, so a real-machine report can be split into
  // shadow-pack vs decode vs display scaling from the log alone. The path
  // lives in active_pose_files_ on a fresh decode and in `files` on a
  // cache restore (which clears active_pose_files_).
  {
    const std::wstring* first_file = nullptr;
    if (frame_i_ >= 0 &&
        static_cast<size_t>(frame_i_) < active_pose_files_.size()) {
      first_file = &active_pose_files_[static_cast<size_t>(frame_i_)];
    } else if (frame_i_ >= 0 &&
               static_cast<size_t>(frame_i_) < files.size()) {
      first_file = &files[static_cast<size_t>(frame_i_)];
    }
    LogLine(L"[pet] pose character=%s pose=%s sprite=%dx%d scaled=%dx%d "
            L"dpi=%d size_scale=%.3f cached=%d first=%s",
            character_.c_str(), pose.c_str(), sprite_w_, sprite_h_,
            ScaledW(), ScaledH(), current_dpi_ > 0 ? current_dpi_ : 96,
            static_cast<double>(size_scale_), restored ? 1 : 0,
            first_file ? first_file->c_str() : L"(none)");
  }
  if (have_align_target) {
    if (frame_i_ >= 0 &&
        static_cast<size_t>(frame_i_) < frames_pargb_.size()) {
      EnsureDecodedCel(static_cast<size_t>(frame_i_));
    }
    float new_centroid_disp = 0.f;
    if (cel_centroid_disp(&new_centroid_disp)) {
      float comp = align_target_cx - (pos_x_ + new_centroid_disp);
      if (align_cap > 0.f) {
        comp = (std::max)(-align_cap, (std::min)(align_cap, comp));
      }
      if (std::fabs(comp) >= 2.f) {
        pos_x_ += comp;  // work-area clamp below keeps it on-screen
      }
    }
    if (align_is_rest) {
      // Remember where this seam left the pet; the next seam only
      // trusts the anchor if the pet is still there. Landing back on
      // idle closes the cycle — the next rest entry re-anchors.
      rest_anchor_pos_x_ = pos_x_;
      if (pose == L"idle") {
        rest_anchor_valid_ = false;
      }
    } else if (trash_seam) {
      rest_anchor_valid_ = false;
    }
  }
  present_dirty_ = true;
  chrome_dirty_ = true;
  // No PersistPrefs here: SetPose is also hit by transient state switches
  // (pet/sleep/fall) — writing pet.json on every one
  // of those was high-frequency disk churn. Persist only on explicit picks.
  if (hwnd_) {
    RebaseFloor();
    // Sleep-with-tree (and other taller poses) must lift with the new height,
    // otherwise the window grows downward and ClampRect/work-area clips the
    // canopy — users only see the lower trunk.
    if (!falling_ && !dragging_) {
      pos_y_ = static_cast<float>(base_y_);
      // Compact-refit packs give every pose a different canvas size, and
      // only pos_y_ was re-based — pos_x_ kept the OLD pose's width in
      // mind. A wider pose (fall/hold/trash) entered near a screen edge
      // pushed the window off-screen and cut the pet in half. Re-clamp
      // the full rect with the NEW size, exactly like SetSizeScale and
      // EndDrag already do. While falling, StepPhysics clamps per-step
      // with the live size; while dragging, the mouse owns the position
      // and EndDrag clamps on release.
      RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
              static_cast<LONG>(pos_x_) + ScaledW(),
              static_cast<LONG>(pos_y_) + ScaledH()};
      ClampRectToWorkArea(&rc);
      pos_x_ = static_cast<float>(rc.left);
      pos_y_ = static_cast<float>(rc.top);
      RebaseFloor();
    }
    ApplyScaledWindowSize();
    Present();
    PlacePages();
    PlaceMenu();
  }
}

void PetWindow::LoadFramePack() {
  LoadPrefs();
  LoadCharacters();
  bool known = false;
  for (const auto& id : character_ids_) {
    if (id == character_) {
      known = true;
      break;
    }
  }
  if (!known && !character_ids_.empty()) {
    character_ = character_ids_[0];
  }
  LoadPosePacks();
  if (pose_names_.empty()) {
    // Saved character's pack is gone/invalid (or was persisted blank
    // by an older build): fall back to a usable character instead of
    // starting blank, and persist the correction.
    const std::wstring saved = character_;
    std::vector<std::wstring> fallbacks;
    if (saved != L"hoodie") fallbacks.push_back(L"hoodie");
    for (const auto& id : character_ids_) {
      if (id != saved && id != L"hoodie") fallbacks.push_back(id);
    }
    for (const auto& fallback : fallbacks) {
      character_ = fallback;
      LoadPosePacks();
      if (!pose_names_.empty()) {
        pending_pack_notice_ = L"宠物包无效，已切回可用宠物";
        LogLine(L"[pet] startup character fallback saved=%s fallback=%s",
                saved.c_str(), fallback.c_str());
        PersistPrefs();
        break;
      }
    }
    if (pose_names_.empty()) {
      character_ = saved;
    }
  }
  if (!pose_names_.empty()) {
    bool pose_ok = false;
    for (const auto& p : pose_names_) {
      if (p == pose_) {
        pose_ok = true;
        break;
      }
    }
    // Never restore into a transient pose (fall/trash/hold) — Python doesn't
    // persist the pose at all; start on idle instead of a frozen mid-throw cel.
    if (pose_ == L"fall" || pose_ == L"trash" || pose_ == L"hold") {
      pose_ok = false;
    }
    // Standalone sleep is xianjian-only; never restore it for others.
    if (pose_ == L"sleep" && character_ != L"xianjian") {
      pose_ok = false;
    }
    SetPose(pose_ok ? pose_ : pose_names_[0]);
    return;
  }
  // Flat pets\*.png fallback (no pose subdirs).
  const auto roots = PetAssetRoots();
  std::vector<std::wstring> files;
  for (const auto& root : roots) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(root, L"*.png").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }
    size_t scanned = 0;
    do {
      if (++scanned > 8192) {
        break;
      }
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        continue;
      }
      const uint64_t bytes =
          (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
      if (bytes > petguard::kMaxSourceFileBytes) {
        continue;
      }
      if (files.size() < petguard::kMaxFramesPerPose) {
        files.push_back(JoinPath(root, fd.cFileName));
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!files.empty()) {
      break;
    }
  }
  std::sort(files.begin(), files.end());
  if (files.size() < 2) {
    return;
  }
  pose_files_ = {files};
  pose_names_ = {L"idle"};
  SetPose(L"idle");
}

bool PetWindow::HasPose(const std::wstring& pose) const {
  return std::find(pose_names_.begin(), pose_names_.end(), pose) !=
         pose_names_.end();
}

int PetWindow::FrameIntervalMs(const std::wstring& pose) const {
  const bool voyage = _wcsicmp(character_.c_str(), L"voyage") == 0;
  const bool xj = character_ == L"xianjian";
  const bool jj = character_ == L"jiaojiao";
  const bool bc = character_ == L"blackcat";
  const bool ph = character_ == L"philosopher";
  const bool mc = character_ == L"mech";
  if (pose == L"fall") {
    return -1;  // frozen single cel (Python holds one airborne frame)
  }
  if (pose == L"wait") {
    // v3 等待是 15fps 真帧序列（hoodie 玩手机 / voyage 抓蝴蝶 / 蕉蕉
    // 抱香蕉）：66ms/cel ping-pong 播真帧。其余角色的旧 wait cel 仍按 220ms。
    if (IsHoodieFamily(character_) || voyage || jj || bc || ph || mc) {
      return 66;
    }
    return 220;
  }
  if (pose == L"sleep" || pose == L"lie") {
    // 睡觉 ping-pong 换帧（AdvanceFrames 反射推进），左右共用。
    // 剑仙 sleep 是他的 v3 等待（倚树睡，15fps 真帧）→ 66ms；其余仍旧。
    if (xj) {
      return 66;
    }
    return 240;
  }
  if (pose == L"hold") {
    // v3 hold 是 15fps 真帧循环段（拎帽子/荡秋千/踏剑/拎叶）→ 66ms/cel。
    if (IsHoodieFamily(character_) || voyage || xj || jj || bc || ph || mc) {
      return 66;
    }
    return 160;
  }
  if (pose == L"trash") {
    // v3 trash 是真帧一镜到底。2026-12-10 时长对齐：60ms/cel，人物段
    // 47/42/43 cel ≈ 2.82/2.52/2.58s（市面点触类动作 2.5–3s 档）；
    // 道具出手时刻在 EnsureDropTarget 按 cel 锚点随此间隔重算。
    // 旧包仍 210ms/cel（hoodie 实际播放 10 cel ≈ 2.1s）。
    if (IsHoodieFamily(character_) || voyage || xj || jj || bc || ph || mc) {
      return 60;
    }
    return 210;
  }
  if (pose == L"pet") {
    // 摸摸：v3 三人是真帧反应序列（一次性正放）。2026-12-10 时长对齐：
    // 52ms/cel × 48 cel ≈ 2.50s（市面点触反应 0.8–1.5s 是小动作档，
    // 这是整段表演型反应，收进 2.2–2.6s 档）；状态时长在 EnterPet
    // 按本函数返回值兜底，不截尾。
    if (IsHoodieFamily(character_) || voyage || xj || jj || bc || ph || mc) {
      return 52;
    }
    return voyage ? 220 : 200;
  }
  if (pose == L"enter") {
    // v3 等待进入/退出过渡段：真帧，一次性正放/倒放。2026-12-10
    // 时长对齐：48ms/cel，26/24/30 cel ≈ 1.25/1.15/1.44s（过渡 0.5–1s
    // 是硬切档，这是有表演的坐下/起身段，收进约 1.2–1.4s 档）。
    return 48;
  }
  // 站立 idle：v3 四人 idle 都是 15fps 真帧序列（视频抽帧），66ms/cel
  // ping-pong 播放，15 张不同图/秒。其余角色保留旧节奏。
  if (IsHoodieFamily(character_) || voyage || xj || jj || bc || ph || mc) {
    return 66;
  }
  return 180;
}

int PetWindow::PixelDisplayMul() const {
  if (!IsPixelArtCharacter(character_) || sprite_w_ <= 0) {
    return 1;
  }
  const float dpi = current_dpi_ > 0 ? current_dpi_ / 96.0f : 1.0f;
  // 32–36 cell sprites read tiny at 1× — default ~2×, snap to integer cells
  // so nearest-neighbor stays chunky (desktop-mascot / Shimeji class).
  int mul = static_cast<int>(std::lround(size_scale_ * dpi * 2.f));
  if (mul < 1) {
    mul = 1;
  }
  if (mul > 5) {
    mul = 5;
  }
  return mul;
}

int PetWindow::ScaledW() const {
  if (IsPixelArtCharacter(character_) && sprite_w_ > 0) {
    return (std::max)(24, sprite_w_ * PixelDisplayMul());
  }
  const float dpi = current_dpi_ > 0 ? current_dpi_ / 96.0f : 1.0f;
  return (std::max)(24, static_cast<int>(std::lround(sprite_w_ * size_scale_ * dpi)));
}

int PetWindow::ScaledH() const {
  if (IsPixelArtCharacter(character_) && sprite_h_ > 0) {
    return (std::max)(24, sprite_h_ * PixelDisplayMul());
  }
  const float dpi = current_dpi_ > 0 ? current_dpi_ / 96.0f : 1.0f;
  return (std::max)(24, static_cast<int>(std::lround(sprite_h_ * size_scale_ * dpi)));
}

int PetWindow::GroundMarginPx() const {
  const int dpi = current_dpi_ > 0 ? current_dpi_ : SystemDpi();
  const int design = ScalePxForDpi(kGroundMargin0, dpi);
  // Keep a visible band under the sprite on small/HiDPI work areas.
  const int from_sprite = ScaledH() * 12 / 100;
  const int lo = ScalePxForDpi(24, dpi);
  const int hi = ScalePxForDpi(72, dpi);
  return (std::max)(lo, (std::min)(hi, (std::max)(design, from_sprite)));
}

void PetWindow::ApplyScaledWindowSize() {
  if (!hwnd_) {
    return;
  }
  SetOverlayScreenPos(hwnd_, 0, 0, ScaledW(), ScaledH() + BubbleExtraH(),
                      SWP_NOMOVE | SWP_NOZORDER);
}

void PetWindow::RebaseFloor() {
  // Floor on the monitor under the pet (not always primary) — P1-15.
  POINT pt{static_cast<LONG>(pos_x_ + ScaledW() / 2),
           static_cast<LONG>(pos_y_ + ScaledH() / 2)};
  if (pt.x == 0 && pt.y == 0 && hwnd_) {
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    pt.x = (wr.left + wr.right) / 2;
    pt.y = (wr.top + wr.bottom) / 2;
  }
  const RECT work = WorkAreaAtPoint(pt);
  base_y_ = work.bottom - ScaledH() - GroundMarginPx();
}

bool PetWindow::RectVisibleOnAnyMonitor(const RECT& rc) const {
  for (const auto& m : EnumMonitors()) {
    RECT inter{};
    if (IntersectRect(&inter, &rc, &m.work) &&
        (inter.right - inter.left) >= 40 && (inter.bottom - inter.top) >= 40) {
      return true;
    }
  }
  return false;
}

void PetWindow::RestorePosition() {
  const int ww = ScaledW();
  const int hh = ScaledH();
  const RECT work = PrimaryWorkArea();
  RebaseFloor();
  if (has_saved_pos_) {
    RECT saved{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
               static_cast<LONG>(pos_x_ + ww), static_cast<LONG>(pos_y_ + hh)};
    if (RectVisibleOnAnyMonitor(saved)) {
      ClampRectToWorkArea(&saved);
      pos_x_ = static_cast<float>(saved.left);
      pos_y_ = static_cast<float>(saved.top);
      LogLine(L"[pet] restore pos=(%d,%d)", static_cast<int>(pos_x_),
              static_cast<int>(pos_y_));
      return;
    }
    // Saved monitor disconnected → fall back to primary work area bottom-right.
    LogLine(L"[pet] saved monitor offline → fallback pos");
  }
  base_y_ = static_cast<int>(work.bottom) - hh - GroundMarginPx();
  pos_x_ = static_cast<float>((std::max)(static_cast<LONG>(work.left),
                                         work.right - ww - 40));
  pos_y_ = static_cast<float>((std::max)(static_cast<LONG>(work.top),
                                         static_cast<LONG>(base_y_)));
}

void PetWindow::EnterPet(DWORD now) {
  last_interact_ms_ = now;
  mood_ = (std::min)(100.f, mood_ + 18.f);
  // A click interrupts any rest enter/exit sequence outright.
  enter_done_ = false;
  enter_reverse_ = false;
  enter_target_.clear();
  rest_anchor_valid_ = false;
  SpawnHearts(5);
  falling_ = false;
  if (HasPose(L"pet")) {
    SetPose(L"pet");
  } else if (HasPose(L"idle")) {
    SetPose(L"idle");
  }
  const bool voyage = _wcsicmp(character_.c_str(), L"voyage") == 0;
  // 2026-12-10 时长对齐：反应段收至约 2.5s 后，状态基线同步收至
  // 2600/2700ms；兜底用 FrameIntervalMs(L"pet") 实算（48 cel × 52ms
  // + 150ms 末帧停留 = 2646ms），保证状态时长 ≥ 动画时长、不截尾。
  DWORD dur = voyage ? 2700u : 2600u;
  if (pose_ == L"pet" && frames_.size() >= 12) {
    const DWORD anim_ms = static_cast<DWORD>(frames_.size()) *
                              static_cast<DWORD>(FrameIntervalMs(L"pet")) +
                          150u;
    if (anim_ms > dur) {
      dur = anim_ms;
    }
  }
  state_until_ms_ = now + dur;
  LogLine(L"[pet] click→pet pose=%s hearts=%d", pose_.c_str(),
          static_cast<int>(hearts_.size()));
  Say("pet");
}

void PetWindow::EnterSleep(DWORD now) {
  falling_ = false;
  // 剑仙倚树略长一档（约 18–30s）；其它角色约 14–24s。
  const DWORD base = character_ == L"xianjian" ? 18000u : 14000u;
  const DWORD span = character_ == L"xianjian" ? 12000u : 10000u;
  const DWORD dwell = base + static_cast<DWORD>(rand() % span);
  // v3 batch2: xianjian settles into the tree sleep through the one-shot
  // "enter" segment (倚树坐下) instead of a hard pose cut.
  bool entered = false;
  if (character_ == L"xianjian" && HasPose(L"sleep")) {
    sleep_anim_dir_ = 1;
    facing_ = 1;  // 原图朝左，不镜像
    entered = BeginRestEnter(L"sleep", now, dwell);
  }
  if (!entered && HasPose(L"sleep")) {
    sleep_anim_dir_ = 1;
    if (character_ == L"xianjian") {
      facing_ = 1;  // 原图朝左，不镜像
    }
    SetPose(L"sleep");
    state_until_ms_ = now + dwell;
  }
  LogLine(L"[pet] idle→sleep");
  Say("sleep");
}

bool PetWindow::BeginRestEnter(const std::wstring& target, DWORD now,
                               DWORD rest_ms) {
  if (!HasPose(L"enter")) {
    return false;
  }
  enter_target_ = target;
  enter_reverse_ = false;
  enter_done_ = false;
  SetPose(L"enter");
  if (pose_ != L"enter" || frames_.empty()) {
    enter_target_.clear();
    return false;
  }
  // The rest dwell starts after the segment finishes; state_until_ covers
  // both so RunAi's wait/sleep expiry fires at the right time.
  const DWORD enter_ms = static_cast<DWORD>(frames_.size()) *
                         static_cast<DWORD>(FrameIntervalMs(L"enter"));
  state_until_ms_ = now + enter_ms + rest_ms;
  LogLine(L"[pet] rest enter→%s (%d cels)", target.c_str(),
          static_cast<int>(frames_.size()));
  return true;
}

void PetWindow::ExitRest(DWORD now) {
  post_trash_wait_ = false;
  const bool rest_pose =
      pose_ == L"wait" ||
      ((pose_ == L"sleep" || pose_ == L"lie") && character_ == L"xianjian");
  if (rest_pose && HasPose(L"enter")) {
    enter_target_ = L"idle";
    enter_reverse_ = true;
    enter_done_ = false;
    SetPose(L"enter");
    if (pose_ == L"enter" && !frames_.empty()) {
      // Reverse playback starts on the last cel (== rest pose stance).
      frame_pos_ = static_cast<float>(frames_.size() - 1);
      frame_i_ = static_cast<int>(frames_.size() - 1);
      present_dirty_ = true;
      // Reverse segment at FrameIntervalMs(L"enter") (48ms) + 300ms
      // settle margin (was n×66+600 ≈ 2.2–2.6s total; now ≈1.5–1.7s).
      state_until_ms_ = now + static_cast<DWORD>(frames_.size()) *
                                  static_cast<DWORD>(
                                      FrameIntervalMs(L"enter")) +
                              300u;
      LogLine(L"[pet] rest exit (reversed enter)");
      return;
    }
    enter_reverse_ = false;
    enter_target_.clear();
  }
  ScheduleIdle(now);
}

void PetWindow::FinishEnterSeq(DWORD now) {
  if (!enter_done_ || pose_ != L"enter") {
    return;
  }
  enter_done_ = false;
  if (enter_reverse_) {
    enter_reverse_ = false;
    enter_target_.clear();
    ScheduleIdle(now);
    return;
  }
  const std::wstring target = enter_target_;
  enter_target_.clear();
  if (!target.empty() && HasPose(target)) {
    SetPose(target);
  } else {
    ScheduleIdle(now);
  }
}

void PetWindow::EnterWait(DWORD now) {
  // 剑仙「休息」应对齐倚树打盹素材；闭目站立 wait 无树，用户会觉得没在睡觉。
  if (character_ == L"xianjian" && HasPose(L"sleep")) {
    EnterSleep(now);
    return;
  }
  facing_ = 1;
  falling_ = false;
  const DWORD dwell = 12000 + static_cast<DWORD>(rand() % 10000);
  // v3 batch2: settle into wait through the one-shot "enter" segment
  // (掏手机 / 注意到蝴蝶抬头) when the pack exists.
  if (!(HasPose(L"wait") && BeginRestEnter(L"wait", now, dwell))) {
    if (HasPose(L"wait")) {
      SetPose(L"wait");
    }
    state_until_ms_ = now + dwell;
  }
  LogLine(L"[pet] idle→wait");
  Say("wait");
}

void PetWindow::ScheduleIdle(DWORD now) {
  facing_ = 1;
  falling_ = false;
  if (HasPose(L"idle")) {
    SetPose(L"idle");
  }
  const float lonely = (now - last_interact_ms_) / 1000.0f;
  int dwell_ms;
  if (lonely >= kLonelyHardSec) {
    dwell_ms = 1800 + rand() % 1700;
  } else if (lonely >= kLonelySoftSec) {
    dwell_ms = 2500 + rand() % 2500;
  } else {
    dwell_ms = 3500 + rand() % 4500;
  }
  state_until_ms_ = now + static_cast<DWORD>(dwell_ms);
}

void PetWindow::ChooseNextAfterIdle(DWORD now) {
  // Python: rest chance 18% / 38% / 55% by loneliness — not every idle (P1-18).
  // Rest is fixed per character: xianjian → tree sleep, others → wait.
  const bool can_rest =
      character_ == L"xianjian" ? HasPose(L"sleep") : HasPose(L"wait");
  if (!can_rest) {
    ScheduleIdle(now);
    return;
  }
  const float lonely = (now - last_interact_ms_) / 1000.0f;
  const float roll = static_cast<float>(rand() % 1000) / 1000.f;
  float chance = 0.18f;
  if (lonely >= kLonelyHardSec) {
    chance = 0.55f;
  } else if (lonely >= kLonelySoftSec) {
    chance = 0.38f;
  }
  if (roll >= chance) {
    ScheduleIdle(now);
    return;
  }
  if (character_ == L"xianjian") {
    EnterSleep(now);
  } else {
    EnterWait(now);
  }
}

void PetWindow::RunAi(DWORD now) {
  if (dragging_ || !hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  if (pose_ == L"trash" && now >= state_until_ms_) {
    LogLine(L"[pet] trash→done");
    if (character_ != L"xianjian" && HasPose(L"wait")) {
      post_trash_wait_ = true;
      EnterWait(now);
    } else {
      ScheduleIdle(now);
    }
    return;
  }
  if (pose_ == L"pet" && now >= state_until_ms_) {
    ScheduleIdle(now);
    return;
  }
  if (pose_ == L"fall" && !falling_) {
    const bool done =
        frames_.empty() ||
        frame_i_ >= static_cast<int>(frames_.size()) - 1 ||
        now >= state_until_ms_;
    if (done) {
      ScheduleIdle(now);
      return;
    }
  }
  if (pose_ == L"sleep" && now >= state_until_ms_) {
    ExitRest(now);
    return;
  }
  if (pose_ == L"wait" && now >= state_until_ms_) {
    ExitRest(now);
    return;
  }
  if (pose_ == L"idle" && now >= state_until_ms_ && !falling_) {
    ChooseNextAfterIdle(now);
    return;
  }

  // 朝向固定（2026-12-11 用户反馈）：不跟随鼠标位置翻转/转向，
  // 鼠标靠近也不唤醒睡眠——动画只由点击/拖拽/菜单/自主计时驱动。
  if (facing_ != 1) {
    facing_ = 1;
    present_dirty_ = true;
  }
}

void PetWindow::SpawnHearts(int count) {
  const DWORD now = GetTickCount();
  for (int i = 0; i < count; ++i) {
    Heart h;
    h.fx = 0.15f + static_cast<float>(rand() % 70) / 100.0f;
    h.fy = 0.05f + static_cast<float>(rand() % 40) / 100.0f;
    h.born = now + static_cast<DWORD>(rand() % 120);
    hearts_.push_back(h);
  }
}

void PetWindow::Say(const char* action) {
  const auto line = PetActionLine(character_, action);
  if (!line.empty()) {
    SayText(line);
  }
}

void PetWindow::SayText(const std::wstring& line) {
  if (line.empty() || !hwnd_) {
    return;
  }
  bubble_text_ = line;
  const DWORD now = GetTickCount();
  bubble_show_tick_ = now;
  // Same on-screen lifetime the speech toast used (toast kDefaultMs).
  bubble_until_ms_ = now + 2200;
  bubble_pargb_.clear();  // force a re-render for the new text
  present_dirty_ = true;
  // Present first (bubble drawn, window grown upward), then step the
  // dock above the bubble — the reverse order left one frame with the
  // dock already stepped up over an absent bubble.
  Present();
  PlacePages();
  PlaceMenu();
}

int PetWindow::BubbleExtraH() const {
  if (bubble_text_.empty()) {
    return 0;
  }
  const int dpi = current_dpi_ > 0 ? current_dpi_ : 96;
  // Mirrors the old toast speech geometry: margin + body + tail + margin.
  return MulDiv(3 + 36 + 10 + 3, dpi, 96);
}

int PetWindow::PresentOriginY() const {
  const int extra = BubbleExtraH();
  int oy = static_cast<int>(pos_y_) - extra;
  if (extra > 0) {
    // Pet hugging the screen top: the whole window (bubble + sprite)
    // shifts down just enough to keep the bubble inside the work area.
    const RECT work = WorkAreaAtPoint(
        {static_cast<LONG>(pos_x_ + ScaledW() / 2),
         static_cast<LONG>(pos_y_ + ScaledH() / 2)});
    if (oy < work.top) {
      oy = static_cast<int>(work.top);
    }
  }
  return oy;
}

void PetWindow::AdvanceFrames(DWORD elapsed_ms, DWORD, bool* frame_changed) {
  *frame_changed = false;
  const int n = static_cast<int>(frames_.size());
  if (n <= 1) {
    frame_pos_ = 0.f;
    if (frame_i_ != 0) {
      frame_i_ = 0;
      *frame_changed = true;
    }
    return;
  }
  if (pose_ == L"fall") {
    // v3: fall packs are one-shot sequences (air → land → recover). Play
    // forward once at 52ms/cel (2026-12-10 时长对齐：66/96/56 cel ≈
    // 3.43/4.99/2.91s，市面摔落+爬起 1.5–2.5s 是短动作档，这是有完整
    // 恢复表演的长段；voyage 96 cel 含捡帽→抛接→戴回完整收尾弧
    // (BATCH6)，中段约 20 cel 的趴地喜剧段 ≈1.0s 仍可读) and hold the last cel; the physics landing
    // in StepPhysics/RunAi hands control back to idle. Sparse legacy
    // packs keep the old frozen-first-cel behavior. StepPhysics 的落地
    // 恢复计时用的也是 52ms/cel，两处必须一致。
    const bool v3 = IsHoodieFamily(character_) ||
                    _wcsicmp(character_.c_str(), L"voyage") == 0 ||
                    character_ == L"xianjian" ||
                    character_ == L"jiaojiao" ||
                    character_ == L"blackcat" ||
                    character_ == L"philosopher" ||
                    character_ == L"mech";
    if (v3 && n > 1) {
      const int prev_f = frame_i_;
      frame_pos_ = (std::min)(static_cast<float>(n - 1),
                              frame_pos_ + elapsed_ms / 52.f);
      frame_i_ = static_cast<int>(std::floor(frame_pos_));
      if (frame_i_ != prev_f) {
        *frame_changed = true;
      }
      return;
    }
    frame_pos_ = 0.f;
    if (frame_i_ != 0) {
      frame_i_ = 0;
      *frame_changed = true;
    }
    return;
  }
  if (pose_ == L"enter") {
    // One-shot transition segment: forward into the rest pose, or reversed
    // on exit. Completion is consumed by Tick → FinishEnterSeq.
    const int prev_e = frame_i_;
    const float enter_step =
        elapsed_ms / static_cast<float>(FrameIntervalMs(L"enter"));
    if (enter_reverse_) {
      // Exit phase handling (AUDIT3 §2.1): wait/sleep ping-pong stops
      // at an arbitrary phase, so the reversed enter segment starts
      // from a stance that need not match the outgoing cel. Hold the
      // enter tail cel while the 150ms seam dissolve runs — the blend
      // absorbs the phase mismatch, then reverse playback starts
      // from a settled frame instead of double-exposing motion.
      // ExitRest's state budget carries a 300ms margin over the
      // segment, so the hold never truncates the tail.
      if (trans_active_ && PoseTransFrac() < 1.f) {
        return;
      }
      frame_pos_ -= enter_step;
      if (frame_pos_ <= 0.f) {
        frame_pos_ = 0.f;
        enter_done_ = true;
      }
    } else {
      frame_pos_ += enter_step;
      if (frame_pos_ >= static_cast<float>(n - 1)) {
        frame_pos_ = static_cast<float>(n - 1);
        enter_done_ = true;
      }
    }
    frame_i_ = static_cast<int>(std::floor(frame_pos_));
    if (frame_i_ != prev_e) {
      *frame_changed = true;
    }
    return;
  }
  const int interval = FrameIntervalMs(pose_);
  if (interval <= 0) {
    return;
  }
  // 剑仙 sleep（v3 等待·倚树睡）已是真帧序列，不再定格一帧：
  // 点头下沉→惊醒→再沉的表演全在帧里，走下面的 ping-pong 推进。
  // Continuous position in cel units, advanced by real elapsed time — the
  // integer part picks the cel, the fraction drives the crossfade. (The old
  // code stepped an integer counter per accumulated interval and hard-cut.)
  const float delta = static_cast<float>(elapsed_ms) / interval;
  const int prev = frame_i_;
  if (pose_ == L"trash" || (pose_ == L"pet" && n >= 12)) {
    // One-shot → hold last cel (Python min(n-1, frame//ticks)). Dense v3
    // pet packs (摸摸反应) are one-shot too: the reaction plays once and
    // settles on its final stance until EnterPet's timer returns to idle
    // — looping it would re-play the reaction, which reads as a glitch.
    if (pose_ == L"trash" && n >= 12 &&
        _wcsicmp(character_.c_str(), L"voyage") == 0) {
      // Voyage's ball leaves on her last cel (cel41): holding that
      // follow-through stance read as a freeze, so reflect back 5 cels
      // (cel41→36) as a settle （收势） and hold there. sleep_anim_dir_
      // is reset to +1 by SetPose and unused by trash otherwise.
      const float max_pos = static_cast<float>(n - 1);
      const float floor_pos = (std::max)(0.f, max_pos - 5.f);
      if (sleep_anim_dir_ < 0) {
        frame_pos_ = (std::max)(floor_pos, frame_pos_ - delta);
      } else {
        frame_pos_ += delta;
        if (frame_pos_ >= max_pos) {
          frame_pos_ =
              (std::max)(floor_pos, 2.f * max_pos - frame_pos_);
          sleep_anim_dir_ = -1;
        }
      }
      frame_i_ = (std::min)(n - 1,
                            static_cast<int>(std::floor(frame_pos_)));
    } else {
      frame_pos_ = (std::min)(static_cast<float>(n - 1), frame_pos_ + delta);
      frame_i_ = static_cast<int>(std::floor(frame_pos_));
    }
  } else if (pose_ == L"sleep" || pose_ == L"lie" || pose_ == L"idle" ||
             pose_ == L"wait" ||
             (pose_ == L"hold" && n >= 12)) {
    // Dense v3 hold packs are sway loops — ping-pong keeps them seamless
    // (sparse legacy hold packs keep the wrap-around loop below).
    // True ping-pong 0→1→…→n-1→n-2→…→0: reflect the float position at both
    // ends and flip sleep_anim_dir_ (previously declared but never used).
    // v3: idle/wait 的真帧段本身是往返型动作（呼吸/头倾/视线跟随），
    // ping-pong 让首尾天然无缝，不必要求视频首尾帧一致。
    const float max_pos = static_cast<float>(n - 1);
    frame_pos_ += sleep_anim_dir_ * delta;
    for (int guard = 0; guard < 64 &&
                        (frame_pos_ > max_pos || frame_pos_ < 0.f);
         ++guard) {
      if (frame_pos_ > max_pos) {
        frame_pos_ = 2.f * max_pos - frame_pos_;
        sleep_anim_dir_ = -1;
      }
      if (frame_pos_ < 0.f) {
        frame_pos_ = -frame_pos_;
        sleep_anim_dir_ = 1;
      }
    }
    frame_pos_ = (std::max)(0.f, (std::min)(max_pos, frame_pos_));
    frame_i_ =
        (std::min)(n - 1, static_cast<int>(std::floor(frame_pos_)));
  } else {
    frame_pos_ += delta;
    if (frame_pos_ >= static_cast<float>(n)) {
      frame_pos_ = std::fmod(frame_pos_, static_cast<float>(n));
    }
    frame_i_ = static_cast<int>(std::floor(frame_pos_)) % n;
  }
  if (frame_i_ != prev) {
    *frame_changed = true;
  }
}

int PetWindow::CrossfadeNextIndex() const {
  const int n = static_cast<int>(frames_pargb_.size());
  if (n <= 1 || frame_i_ < 0 || frame_i_ >= n) {
    return frame_i_;
  }
  if (pose_ == L"trash" || pose_ == L"sleep" || pose_ == L"lie") {
    return (std::min)(n - 1, frame_i_ + 1);
  }
  return (frame_i_ + 1) % n;
}

bool PetWindow::CrossfadeActive() const {
  return CrossfadeFrac() > 0.001f;
}

float PetWindow::CrossfadeFrac() const {
  // A pose transition (layer C) owns the blend while it runs.
  if (trans_active_) {
    return 0.f;
  }
  // Poses with dense true-frame cels (v3 idle/wait for all three
  // characters, xianjian sleep) play true frames — a crossfade on top
  // would double-blur them. Crossfade remains for pose transitions
  // and the remaining sparse-cel poses.
  if (pose_ == L"idle" || pose_ == L"wait") {
    return 0.f;
  }
  if (pose_ == L"pet" && frames_pargb_.size() >= 12) {
    return 0.f;  // dense v3 reaction pack: true frames, no blend on top
  }
  if (pose_ == L"trash" && frames_pargb_.size() >= 12) {
    return 0.f;  // dense v3 trash pack: true frames, no blend on top
  }
  if (pose_ == L"sleep" && character_ == L"xianjian") {
    return 0.f;
  }
  // Crossfade only where cels differ gently; big-motion / pixel-art poses
  // keep hard cuts (hold/fall) or stay crisp (pixel art).
  if (frames_pargb_.size() <= 1 || IsPixelArtCharacter(character_)) {
    return 0.f;
  }
  if (pose_ != L"idle" && pose_ != L"wait" && pose_ != L"sleep" &&
      pose_ != L"lie" && pose_ != L"pet" && pose_ != L"trash") {
    return 0.f;
  }
  const int next = CrossfadeNextIndex();
  if (next == frame_i_) {
    return 0.f;
  }
  const float frac = frame_pos_ - std::floor(frame_pos_);
  return (std::max)(0.f, (std::min)(1.f, frac));
}

void PetWindow::StepPhysics(DWORD elapsed_ms) {
  // Clamp the physics step to 50ms: after a modal menu / system sleep the
  // first Tick can see seconds of elapsed time, and integrating gravity
  // over that gap would explode vel_y_/pos_ in one step. Normal ticks are
  // 16ms (falling) / 33ms, so regular animation is unaffected; only the
  // physics integration is clamped, frame advance keeps real elapsed.
  const float dt =
      (std::min)(0.05f, (std::max)(0.001f, elapsed_ms / 1000.0f));
  POINT mid{static_cast<LONG>(pos_x_ + ScaledW() / 2),
            static_cast<LONG>(pos_y_ + ScaledH() / 2)};
  const RECT work = WorkAreaAtPoint(mid);
  const int ww = ScaledW();

  if (falling_) {
    vel_y_ += kGravityPxPerSec * dt;
    pos_y_ += vel_y_ * dt;
    pos_x_ += vel_x_ * dt;
    // Left wall reserves the cluster extent while it is mirrored
    // to the left (right side cannot fit); on the default right
    // side there is no left reserve.
    int left_limit = static_cast<int>(work.left);
    if (dock_left_extent_ > 0) {
      left_limit = (std::max)(
          left_limit, static_cast<int>(work.left) - ww / 2 +
                          dock_left_extent_);
    }
    if (pos_x_ < static_cast<float>(left_limit)) {
      pos_x_ = static_cast<float>(left_limit);
      vel_x_ = -vel_x_ * 0.35f;
    }
    // Right wall reserves the bubble cluster's right-side extent
    // (default side), so a throw bounces off the reserve boundary
    // instead of landing under where the bubbles need to be.
    int right_limit = static_cast<int>(work.right) - ww;
    if (dock_right_extent_ > 0) {
      right_limit = (std::min)(
          right_limit,
          static_cast<int>(work.right) - ww / 2 - dock_right_extent_);
    }
    right_limit = (std::max)(static_cast<int>(work.left), right_limit);
    if (pos_x_ > static_cast<float>(right_limit)) {
      pos_x_ = static_cast<float>(right_limit);
      vel_x_ = -vel_x_ * 0.35f;
    }
    if (pos_y_ < static_cast<float>(work.top)) {
      pos_y_ = static_cast<float>(work.top);
      if (vel_y_ < 0.f) {
        vel_y_ = -vel_y_ * 0.25f;
      }
    }
    if (pos_y_ >= static_cast<float>(base_y_)) {
      pos_y_ = static_cast<float>(base_y_);
      if (std::abs(vel_y_) < 220.f && std::abs(vel_x_) < 120.f) {
        // Soft land: for v3 multi-cel fall packs (air → land → recover), keep
        // playing the recovery cels on the ground until RunAi transitions to idle.
        falling_ = false;
        vel_y_ = 0.f;
        vel_x_ = 0.f;
        RebaseFloor();
        PersistPrefs();
        const DWORD now_ms = GetTickCount();
        const int total_cels = static_cast<int>(frames_.size());
        if (pose_ == L"fall" && total_cels >= 12 && frame_i_ < total_cels - 1) {
          const int rem = total_cels - 1 - frame_i_;
          // 52ms/cel must match the fall advance rate in AdvanceFrames.
          state_until_ms_ = now_ms + static_cast<DWORD>(rem) * 52u + 180u;
        } else {
          if (HasPose(L"idle")) {
            SetPose(L"idle");
          }
          ScheduleIdle(now_ms);
        }
      } else {
        // Bounce (Python vy = -|vy|*0.35, vx *= 0.72).
        vel_y_ = -std::abs(vel_y_) * 0.35f;
        vel_x_ *= 0.72f;
      }
    }
    present_dirty_ = true;
    chrome_dirty_ = true;
    return;
  }

}

void PetWindow::EndDrag(POINT release) {
  dragging_ = false;
  press_captured_ = false;
  if (GetCapture() == hwnd_) {
    ReleaseCapture();
  }
  const DWORD now = GetTickCount();
  PushDragSample(release);

  float vx = 0.f;
  float vy = 0.f;
  // Velocity from samples inside the trailing 120 ms window (Python _drag_velocity).
  int first = -1;
  int last = -1;
  for (int k = 0; k < drag_sample_n_; ++k) {
    const int idx = (drag_sample_i_ - drag_sample_n_ + k + 8 * 8) % 8;
    const DragSample& s = drag_samples_[idx];
    if (now - s.tick > 120) {
      continue;
    }
    if (first < 0) {
      first = idx;
    }
    last = idx;
  }
  if (first >= 0 && last >= 0 && first != last) {
    const DragSample& a = drag_samples_[first];
    const DragSample& b = drag_samples_[last];
    const float sec = (std::max)(0.016f, static_cast<float>(b.tick - a.tick) / 1000.0f);
    vx = (b.pt.x - a.pt.x) / sec;
    vy = (b.pt.y - a.pt.y) / sec;
  }
  const float speed = std::sqrt(vx * vx + vy * vy);
  if (speed >= kThrowMinPxPerSec) {
    EndDragFloat();
    StartThrow(vx, vy);
    Present();
    return;
  }

  // Prefer pos_ (ULW-updated during drag) over GetWindowRect — region/TOPMOST
  // paths can leave Win32 rect stale relative to the layered blit origin.
  RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
          static_cast<LONG>(pos_x_) + ScaledW(),
          static_cast<LONG>(pos_y_) + ScaledH()};
  // Snap near screen edges (Python snap_geometry, 24 px). P1-15: use the work
  // area of the monitor under the pet, so a secondary-monitor drop stays there
  // instead of being pulled back to the primary monitor.
  POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
  const RECT work = WorkAreaAtPoint(center);
  {
    // Left snap lands on the cluster-reserve boundary while the
    // cluster is mirrored left; otherwise the plain work edge.
    const int rc_w0 = static_cast<int>(rc.right - rc.left);
    int min_left = static_cast<int>(work.left);
    if (dock_left_extent_ > 0) {
      min_left = (std::max)(min_left, static_cast<int>(work.left) -
                                          rc_w0 / 2 + dock_left_extent_);
    }
    if (rc.left - min_left < kSnapThresholdPx) {
      rc.right = min_left + rc_w0;
      rc.left = min_left;
    }
  }
  // Right snap lands on the cluster-reserve boundary, not the work
  // edge: the cluster defaults to the pet's right, so snapping the
  // pet itself to the edge would leave no room for the bubbles.
  {
    const int rc_w = static_cast<int>(rc.right - rc.left);
    int max_left = static_cast<int>(work.right) - rc_w;
    if (dock_right_extent_ > 0) {
      max_left = (std::min)(max_left, static_cast<int>(work.right) -
                                          rc_w / 2 - dock_right_extent_);
    }
    max_left = (std::max)(static_cast<int>(work.left), max_left);
    if (max_left - rc.left < kSnapThresholdPx) {
      rc.left = max_left;
      rc.right = rc.left + rc_w;
    }
  }
  if (rc.top - work.top < kSnapThresholdPx) {
    rc.bottom = work.top + (rc.bottom - rc.top);
    rc.top = work.top;
  }
  if (work.bottom - rc.bottom < kSnapThresholdPx) {
    rc.top = work.bottom - (rc.bottom - rc.top);
    rc.bottom = work.bottom;
  }
  ClampRectToWorkArea(&rc);
  pos_x_ = static_cast<float>(rc.left);
  pos_y_ = static_cast<float>(rc.top);
  RebaseFloor();
  if (rc.top < base_y_ - 24) {
    EndDragFloat();
    StartThrow(0.f, 80.f);  // dropped above floor → fall (Python)
    Present();
    return;
  }
  base_y_ = work.bottom - (rc.bottom - rc.top) - GroundMarginPx();
  pos_y_ = static_cast<float>(base_y_);
  PersistPrefs();
  const std::wstring restore = pose_before_drag_;
  pose_before_drag_.clear();
  falling_ = false;
  // Pose restore before EndDragFloat so SetPose's ApplyScaledWindowSize wipe
  // is covered by the final double-Present in EndDragFloat.
  if (restore == L"sleep" && HasPose(L"sleep")) {
    sleep_anim_dir_ = 1;
    if (character_ == L"xianjian") {
      facing_ = 1;
    }
    if (pose_ != L"sleep") {
      SetPose(L"sleep");
    }
    const DWORD base = character_ == L"xianjian" ? 18000u : 14000u;
    const DWORD span = character_ == L"xianjian" ? 12000u : 10000u;
    state_until_ms_ = now + base + static_cast<DWORD>(rand() % span);
  } else if (restore == L"wait" && HasPose(L"wait")) {
    if (pose_ != L"wait") {
      SetPose(L"wait");
    }
    state_until_ms_ = now + 12000 + static_cast<DWORD>(rand() % 10000);
  } else if (pose_ != L"idle" && HasPose(L"idle")) {
    ScheduleIdle(now);
  }
  EndDragFloat();
  chrome_dirty_ = true;
  if (pages_) {
    PlacePages();
  }
}

void PetWindow::NudgeClearOfFenceBottoms(
    const std::vector<RECT>& fence_screen_rects) {
  // P1-17: push the pet below any visible fence whose fill overlaps the pet
  // chrome (page chips + crown). Mirrors Python _nudge_clear_of_fence_bottoms.
  if (!hwnd_ || dragging_ || fence_screen_rects.empty()) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int chrome_top = wr.top;
  const int chrome_bottom = wr.bottom;
  const int spr_l = wr.left;
  const int spr_r = wr.right;
  const int base_h = base_sprite_h_ > 0 ? base_sprite_h_ : sprite_h_;
  const int margin =
      (std::max)(20, static_cast<int>(std::lround(base_h * 0.14 * size_scale_)));
  int need_y = -1;
  for (const RECT& fr : fence_screen_rects) {
    // Horizontal overlap with an 8px inset (Python parity).
    if (spr_r < fr.left + 8 || spr_l > fr.right - 8) {
      continue;
    }
    const int fence_top = fr.top;
    const int fence_bottom = fr.bottom;
    POINT fence_mid{(fr.left + fr.right) / 2, (fr.top + fr.bottom) / 2};
    const RECT fence_work = WorkAreaAtPoint(fence_mid);
    if (fence_bottom >= fence_work.bottom - 16) {
      // Full-height / maximized fence reaching work area bottom — cannot nudge below.
      continue;
    }
    if (chrome_bottom <= fence_top || chrome_top >= fence_bottom) {
      continue;
    }
    const int delta = (fence_bottom + margin) - chrome_top;
    if (delta <= 0) {
      continue;
    }
    const int candidate = static_cast<int>(pos_y_) + delta;
    if (need_y < 0 || candidate > need_y) {
      need_y = candidate;
    }
  }
  if (need_y < 0 || need_y <= static_cast<int>(pos_y_)) {
    return;
  }
  // Clamp to the work area, only moving down.
  POINT mid{spr_l + ScaledW() / 2, need_y + ScaledH() / 2};
  const RECT work = WorkAreaAtPoint(mid);
  const int max_y = work.bottom - ScaledH() - GroundMarginPx();
  if (need_y > max_y) {
    need_y = max_y;
  }
  if (need_y <= static_cast<int>(pos_y_)) {
    return;
  }
  pos_y_ = static_cast<float>(need_y);
  present_dirty_ = true;
  Present();
  PlacePages();
  PlaceMenu();
  PersistPrefs();
  LogLine(L"[pet] nudge clear of fence bottom → y=%d", need_y);
}

void PetWindow::StartFall() {
  // Menu「跌落」: hop up then tumble (Python random vx/vy).
  const float vx = static_cast<float>(rand() % 521 - 260);
  const float vy = static_cast<float>(-520 + rand() % 161);
  StartThrow(vx, vy);
}

void PetWindow::StartThrow(float vx, float vy) {
  falling_ = true;
  vel_x_ = (std::max)(-kThrowMaxPxPerSec, (std::min)(kThrowMaxPxPerSec, vx));
  vel_y_ = (std::max)(-kThrowMaxPxPerSec, (std::min)(kThrowMaxPxPerSec, vy));
  // Keep pos_ (drag/ULW origin). GetWindowRect after SoftSeat/region is the
  // hit-region bbox and would yank the pet or leave Present painting off-box.
  RebaseFloor();
  if (HasPose(L"fall")) {
    SetPose(L"fall");
  }
}

void PetWindow::PushDragSample(POINT screen) {
  drag_samples_[drag_sample_i_].tick = GetTickCount();
  drag_samples_[drag_sample_i_].pt = screen;
  drag_sample_i_ = (drag_sample_i_ + 1) % 8;
  if (drag_sample_n_ < 8) {
    ++drag_sample_n_;
  }
}

bool PetWindow::Create(HINSTANCE instance) {
  // Seed the shared rand() RNG once so idle→rest rolls (P1-18) and other pet
  // randomness are not deterministic across runs.
  static bool rng_seeded = false;
  if (!rng_seeded) {
    srand(static_cast<unsigned>(GetTickCount()) ^
          static_cast<unsigned>(GetCurrentProcessId()));
    rng_seeded = true;
  }
  if (!g_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PetWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);
    g_registered = true;
  }
  LoadPrefs();
  TryLoadSprite();
  LoadCharacters();
  LoadFramePack();
  // P6: initialize effective monitor DPI before sizing the window.
  // Use the monitor under the cursor: the pet lives on whichever display the
  // user works on, and its DPI must come from there (primary-only sized the
  // window wrong on mixed-DPI setups).
  POINT start_cursor{};
  GetCursorPos(&start_cursor);
  const RECT work = WorkAreaAtPoint(start_cursor);
  current_dpi_ = DpiAtPoint({work.left + 4, work.top + 4});
  // P2: restore saved position (falls back to primary bottom-right when the
  // saved monitor is disconnected).
  RestorePosition();
  // The saved position may be on a different-DPI monitor than the cursor:
  // re-derive DPI from where the pet will actually sit and re-size/clamp
  // with it, instead of waiting for a WM_DPICHANGED that may never come
  // (AUDIT2/3 P2 初始 DPI 取光标屏).
  current_dpi_ = DpiAtPoint({static_cast<LONG>(pos_x_) + 4,
                             static_cast<LONG>(pos_y_) + 4});
  int ww = (sprite_ || !frames_.empty()) ? ScaledW() : kSize;
  int hh = (sprite_ || !frames_.empty()) ? ScaledH() : kSize;
  {
    RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
            static_cast<LONG>(pos_x_) + ww, static_cast<LONG>(pos_y_) + hh};
    ClampRectToWorkArea(&rc);
    pos_x_ = static_cast<float>(rc.left);
    pos_y_ = static_cast<float>(rc.top);
    ww = rc.right - rc.left;
    hh = rc.bottom - rc.top;
  }
  RebaseFloor();
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClassName, L"Pet",
      WS_POPUP, static_cast<int>(pos_x_), static_cast<int>(pos_y_), ww, hh,
      nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  // Per-pixel alpha via UpdateLayeredWindow in Present() — do not also call
  // SetLayeredWindowAttributes (they conflict once ULW_ALPHA is used).
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  EnsureDropTarget();
  CreateBuoy(instance);
  CreatePages(instance);
  CreateMenu(instance);
  last_tick_ms_ = GetTickCount();
  last_interact_ms_ = last_tick_ms_;
  state_until_ms_ = last_tick_ms_ + 4000;
  present_dirty_ = true;
  chrome_dirty_ = true;
  Present();
  PlacePages();
  PlaceMenu();
  // One-time onboarding: the ⋯ button is gone, so the very first run
  // teaches the right-click menu through the speech bubble itself. The
  // flag is persisted BEFORE speaking so even a crash can't repeat it.
  if (!menu_hint_shown_) {
    menu_hint_shown_ = true;
    PersistPrefs();
    SayText(Tr("pet_menu_hint"));
  }
  // Pack-validation / fallback notice from the startup load (packs
  // load before hwnd_ exists, so it was queued).
  FlushPackNotice();
  return true;
}

void PetWindow::CreateBuoy(HINSTANCE instance) {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PetWindow::BuoyProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_HAND);
    wc.lpszClassName = L"DeskTidyNativePetBuoy";
    RegisterClassExW(&wc);
    registered = true;
  }
  // The buoy is a fixed anchor strip on the primary display's bottom edge.
  const RECT work = PrimaryWorkArea();
  buoy_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
      L"DeskTidyNativePetBuoy", L"PetBuoy", WS_POPUP, work.left + 12,
      work.bottom - 44, 88, 28, nullptr, nullptr, instance, this);
  if (!buoy_) {
    return;
  }
  SetLayeredWindowAttributes(buoy_, 0, 220, LWA_ALPHA);
  SetWindowLongPtrW(buoy_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
}

void PetWindow::SetToolFlags(bool record, bool calculator,
                             bool totp, bool note, bool ssh) {
  tool_record_ = record;
  tool_calculator_ = calculator;
  tool_totp_ = totp;
  tool_note_ = note;
  tool_ssh_ = ssh;
  RebuildChromeItems();
  if (pages_) {
    PlacePages();
  }
}

void PetWindow::SetPages(const std::vector<std::wstring>& names, int current) {
  const bool names_changed = names != page_names_;
  const bool page_changed = current != current_page_;
  // Capture the capsule's current rect before the selection moves so
  // PaintPages can slide it to the new segment (mid-slide switches
  // re-target from wherever the capsule currently is).
  float from_x = 0.f, from_y = 0.f, from_w = 0.f, from_h = 0.f;
  int from_index = -1;
  bool have_from = false;
  if (page_changed && !names_changed && pages_ && IsWindowVisible(pages_)) {
    std::vector<RECT> segs;
    LayoutDock(&segs, nullptr, nullptr, nullptr);
    have_from = DockCapsuleRect(segs, &from_x, &from_y, &from_w, &from_h,
                                nullptr);
    for (int i = 0; i < static_cast<int>(chrome_.size()); ++i) {
      const ChromeItem& item = chrome_[static_cast<size_t>(i)];
      if (item.kind == ChromeItem::Kind::Page &&
          item.page_index == current_page_) {
        from_index = i;
        break;
      }
    }
  }
  page_names_ = names;
  current_page_ = current;
  // Page-switch only changes the highlight — skip SetWindowPos (page flash).
  if (names_changed) {
    dock_slide_tick_ = 0;
    RebuildChromeItems();
    if (pages_) {
      PlacePages();
    }
    return;
  }
  if (page_changed && pages_ && IsWindowVisible(pages_)) {
    float to_x = 0.f, to_y = 0.f, to_w = 0.f, to_h = 0.f;
    std::vector<RECT> segs;
    LayoutDock(&segs, nullptr, nullptr, nullptr);
    dock_slide_tick_ = 0;
    if (have_from &&
        DockCapsuleRect(segs, &to_x, &to_y, &to_w, &to_h, nullptr) &&
        (std::fabs(to_x - from_x) > 0.5f || std::fabs(to_y - from_y) > 0.5f ||
         std::fabs(to_w - from_w) > 0.5f)) {
      dock_slide_from_x_ = from_x;
      dock_slide_from_y_ = from_y;
      dock_slide_from_w_ = from_w;
      dock_slide_from_h_ = from_h;
      dock_slide_from_index_ = from_index;
      dock_slide_tick_ = GetTickCount();
    }
    PaintPages(nullptr);
    if (dock_slide_tick_ != 0) {
      StartDockAnimTimer();
    }
  }
}

void PetWindow::SetFolders(const std::vector<FolderChip>& folders) {
  folders_ = folders;
  RebuildChromeItems();
  if (pages_) {
    PlacePages();
  }
}

void PetWindow::SetShowPageBubbles(bool on) {
  if (show_page_bubbles_ == on) return;
  show_page_bubbles_ = on;
  PersistPrefs();
  // chrome_ 是气泡内容的缓存：关掉时 RebuildChromeItems 会清空它，
  // 打开时重新生成。不重建的话，关闭后旧 chip 仍在 chrome_ 里，
  // PlacePages 会继续把它们画出来——这正是「页签和气泡同时出现」的成因。
  RebuildChromeItems();
  if (pages_) {
    PlacePages();
  }
}

void PetWindow::SetSizeScale(float scale) {
  if (scale < 0.5f) {
    scale = 0.5f;
  }
  if (scale > 2.0f) {
    scale = 2.0f;
  }
  size_scale_ = scale;
  // Cached scaled cels were built at the old display size; strip them
  // (pargb kept) instead of letting them occupy budget until restore.
  StripCachedScaledCels();
  PersistPrefs();
  if (hwnd_ && sprite_w_ > 0 && sprite_h_ > 0) {
    // P6: apply scale + DPI immediately without losing it on the next pose swap.
    RebaseFloor();
    if (!dragging_ && !falling_) {
      pos_y_ = static_cast<float>(base_y_);
    }
    RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
            static_cast<LONG>(pos_x_) + ScaledW(),
            static_cast<LONG>(pos_y_) + ScaledH()};
    ClampRectToWorkArea(&rc);
    pos_x_ = static_cast<float>(rc.left);
    pos_y_ = static_cast<float>(rc.top);
    ApplyScaledWindowSize();
    present_dirty_ = true;
    chrome_dirty_ = true;
    // SetWindowPos on a layered window clears its surface; repaint now instead
    // of waiting up to a second for the next idle tick (the pet blinked out).
    // Present before PlacePages so the dock never sits at the new scale's
    // offset over the old-size pet for a frame.
    Present();
    PlacePages();
    PlaceMenu();
  }
}

void PetWindow::RebuildChromeItems() {
  chrome_.clear();
  // Geometry is about to change under any in-flight capsule slide /
  // hover: drop both so the next paint cannot slide toward a stale
  // rect or wash a segment that no longer exists. (SetPages' pure
  // page-switch path does not rebuild, so its slide is unaffected.)
  chrome_hover_ = -1;
  dock_slide_tick_ = 0;
  dock_slide_from_index_ = -1;
  if (!show_page_bubbles_) {
    return;
  }
  // Match Python float bar: show up to 12 page chips (was hard-capped at 8).
  const int n = (std::min)(static_cast<int>(page_names_.size()), 12);
  for (int i = 0; i < n; ++i) {
    ChromeItem item;
    item.kind = ChromeItem::Kind::Page;
    item.page_index = i;
    item.label = ChipLabel(page_names_[static_cast<size_t>(i)], i,
                           2 * kBubblePadX + kBubbleIconW);
    chrome_.push_back(std::move(item));
  }
  for (const auto& f : folders_) {
    if (f.path.empty()) {
      continue;
    }
    ChromeItem item;
    item.kind = ChromeItem::Kind::Folder;
    item.folder_path = f.path;
    item.label =
        ChipLabel(f.name.empty() ? Tr("pet_dock_folder") : f.name, 0,
                          2 * kBubblePadX + kBubbleIconW);
    chrome_.push_back(std::move(item));
  }
  // Enabled feature entries. Search/organize/screenshot remain island /
  // hotkey actions; note and enabled extensions must survive pet mode.
  auto add_tool = [&](bool on, const wchar_t* id, std::wstring label) {
    if (!on) {
      return;
    }
    ChromeItem item;
    item.kind = ChromeItem::Kind::Tool;
    item.tool_id = id;
    item.label = std::move(label);
    chrome_.push_back(std::move(item));
  };
  // 工具位短标签走 i18n（此前写死中文，英文 locale 下 Dock 仍是中文）。
  add_tool(tool_note_, L"note", Tr("pet_dock_note"));
  add_tool(tool_record_, L"record", Tr("pet_dock_record"));
  add_tool(tool_calculator_, L"calculator", Tr("pet_dock_calculator"));
  // 验证器入口。Dock 支持它之后，宠物模式不必再靠右侧栏承载。
  add_tool(tool_totp_, L"totp", Tr("pet_dock_totp"));
  add_tool(tool_ssh_, L"ssh", Tr("pet_dock_ssh"));
}

void PetWindow::CreatePages(HINSTANCE instance) {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PetWindow::PagesProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_HAND);
    wc.lpszClassName = L"DeskTidyNativePetPages";
    RegisterClassExW(&wc);
    registered = true;
  }
  pages_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
      L"DeskTidyNativePetPages", L"PetPages", WS_POPUP, 0, 0, 80,
      kDockFallbackH, nullptr, nullptr, instance, this);
  if (!pages_) {
    return;
  }
  // Per-pixel alpha via UpdateLayeredWindow (no color-key jaggies).
  SetWindowLongPtrW(pages_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
}

bool PetWindow::DockAvoiding() const {
  // Trash deliberately excluded (user feedback 2026-12-11): deleting a
  // file must not make the bubble cluster vanish — the pet stays put
  // during the throw, so the cluster keeps showing and stays clickable
  // (the prop may cross a bubble briefly; that beats disappearing).
  // Drag/fall keep the fade: the pet itself is moving then.
  return dragging_ || falling_ || pose_ == L"fall" || pose_ == L"hold";
}

void PetWindow::LayoutDock(std::vector<RECT>* out_segs,
                           std::vector<RECT>* out_bars, int* out_w,
                           int* out_h) const {
  if (out_segs) {
    out_segs->clear();
  }
  if (out_bars) {
    out_bars->clear();  // no bar body anymore; kept for signature parity
  }
  if (chrome_.empty()) {
    if (out_w) {
      *out_w = 40;
    }
    if (out_h) {
      *out_h = 48;
    }
    dock_anchor_x_ = 20;
    dock_anchor_y_ = 32;
    return;
  }

  // Design px scale: DPI plus a clamped slice of the pet size scale,
  // so the cluster stays in proportion to the pet without ballooning.
  const float dpi_s = (current_dpi_ > 0 ? current_dpi_ : 96) / 96.f;
  const float s = dpi_s * (std::max)(0.85f, (std::min)(1.2f, size_scale_));
  auto S = [s](float v) { return static_cast<int>(std::lround(v * s)); };
  const int pet_h = (std::max)(120, ScaledH());
  const int pet_w = (std::max)(60, ScaledW());
  // 计算布局指纹：chrome 标签/类型、DPI、缩放、宠物尺寸与左右方向不变时直接复用缓存，
  // 消除 WM_NCHITTEST / WM_MOUSEMOVE 高频调用时的 CreateFontW + 测字开销。
  uint64_t fp = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) {
    fp ^= v;
    fp *= 1099511628211ULL;
  };
  mix(static_cast<uint64_t>(current_dpi_));
  mix(static_cast<uint64_t>(std::lround(size_scale_ * 1000.f)));
  mix(static_cast<uint64_t>(pet_w));
  mix(static_cast<uint64_t>(pet_h));
  mix(dock_on_left_ ? 1ULL : 0ULL);
  mix(static_cast<uint64_t>(chrome_.size()));
  for (const auto& item : chrome_) {
    mix(static_cast<uint64_t>(item.kind));
    for (wchar_t c : item.label) {
      mix(static_cast<uint64_t>(c));
    }
    mix(0xFFULL);
  }
  if (dock_cache_valid_ && dock_cache_fp_ == fp) {
    dock_anchor_x_ = dock_cache_anchor_x_;
    dock_anchor_y_ = dock_cache_anchor_y_;
    if (out_segs) *out_segs = dock_cache_segs_;
    if (out_w) *out_w = dock_cache_w_;
    if (out_h) *out_h = dock_cache_h_;
    return;
  }

  HDC hdc = pages_ ? GetDC(pages_) : GetDC(nullptr);
  HFONT font = CreateFontW(-S(13.f), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
  HGDIOBJ old = SelectObject(hdc, font);

  const int n = static_cast<int>(chrome_.size());
  std::vector<int> widths(static_cast<size_t>(n), 0);
  std::vector<int> upper;
  std::vector<int> tools;
  const int bubble_extra = S(2.f * kBubblePadX + kBubbleIconW);
  for (int i = 0; i < n; ++i) {
    const ChromeItem& item = chrome_[static_cast<size_t>(i)];
    if (item.kind == ChromeItem::Kind::Tool) {
      widths[static_cast<size_t>(i)] = S(kToolBtnD);
      tools.push_back(i);
    } else if (static_cast<int>(upper.size()) < kClusterMaxUpper) {
      widths[static_cast<size_t>(i)] = (std::min)(
          S(kBubbleMaxW), MeasureDockSegWidth(hdc, item.label, bubble_extra));
      upper.push_back(i);
    }
    // Past the cap: zero rect (paint/hit-test skip), as before.
  }
  SelectObject(hdc, old);
  DeleteObject(font);
  ReleaseDC(pages_ ? pages_ : nullptr, hdc);

  // Canonical (right-side) geometry relative to the pet anchor:
  // anchor = pet centre-x, feet-y. Bubbles cascade from beside the
  // head down to beside the knees, bowing outward then back in —
  // the v4 B diagonal. Tools row along the ground to the pet's side.
  const int bubble_h = S(kBubbleH);
  const int nu = static_cast<int>(upper.size());
  const int nt = static_cast<int>(tools.size());
  // Vertical span of bubble centres, relative to feet (negative up).
  const float top_cy = -(pet_h - S(26.f));       // beside the head
  const float bot_cy = -(S(64.f));               // beside the knees
  float step = S(52.f);
  if (nu > 1) {
    step = (bot_cy - top_cy) / static_cast<float>(nu - 1);
    // Many bubbles: compress the step but never overlap rects; the
    // cascade then extends above the head instead of crushing.
    step = (std::max)(static_cast<float>(bubble_h + S(4.f)),
                      (std::min)(step, static_cast<float>(S(56.f))));
  }
  std::vector<RECT> segs(static_cast<size_t>(n));  // zero = not laid out
  float min_x = 0.f, max_x = 0.f, min_y = 0.f;
  for (int k = 0; k < nu; ++k) {
    const int i = upper[static_cast<size_t>(k)];
    const float t = nu > 1 ? static_cast<float>(k) / (nu - 1) : 0.f;
    // Outward bow: nearest the pet at both ends, furthest mid-cascade.
    const float bow = std::sin(t * 3.14159265f);
    const float cx = pet_w * 0.5f + S(30.f) + bow * S(34.f) +
                     widths[static_cast<size_t>(i)] * 0.5f;
    const float cy = (nu == 1) ? top_cy + S(10.f)
                               : bot_cy - step * static_cast<float>(nu - 1 - k);
    const int w = widths[static_cast<size_t>(i)];
    RECT r{static_cast<LONG>(std::lround(cx - w * 0.5f)),
           static_cast<LONG>(std::lround(cy - bubble_h * 0.5f)),
           static_cast<LONG>(std::lround(cx + w * 0.5f)),
           static_cast<LONG>(std::lround(cy + bubble_h * 0.5f))};
    segs[static_cast<size_t>(i)] = r;
    min_x = (std::min)(min_x, static_cast<float>(r.left));
    max_x = (std::max)(max_x, static_cast<float>(r.right));
    min_y = (std::min)(min_y, static_cast<float>(r.top));
  }
  // Tool buttons at the feet on the cluster's side (canonical right
  // here; mirrored with the bubbles when dock_on_left_): start
  // beside the pet and run outward, with or without page bubbles.
  const int tool_d = S(kToolBtnD);
  const int tool_gap = S(kToolBtnGap);
  if (nt > 0) {
    int x = static_cast<int>(pet_w * 0.5f) + S(16.f);
    const int y = -tool_d + S(4.f);  // circle bottom ~at the feet line
    for (int i : tools) {
      segs[static_cast<size_t>(i)] = RECT{x, y, x + tool_d, y + tool_d};
      min_x = (std::min)(min_x, static_cast<float>(x));
      max_x = (std::max)(max_x, static_cast<float>(x + tool_d));
      min_y = (std::min)(min_y, static_cast<float>(y));
      x += tool_d + tool_gap;
    }
  }
  if (nu == 0 && nt == 0) {
    if (out_w) *out_w = 40;
    if (out_h) *out_h = 48;
    dock_anchor_x_ = 20;
    dock_anchor_y_ = 32;
    if (out_segs) *out_segs = std::move(segs);
    return;
  }
  // Mirror to the pet's left when PlacePages' space check decided
  // the right side cannot fit: canonical right-side rects reflect
  // around the anchor (pet centre-x), so bubbles cascade down the
  // left side and tools row along the left feet. Pet facing is
  // untouched — only the cluster moves.
  if (dock_on_left_) {
    for (RECT& r : segs) {
      if (r.right <= r.left || r.bottom <= r.top) {
        continue;
      }
      const LONG l = -r.right;
      const LONG rr = -r.left;
      r.left = l;
      r.right = rr;
    }
    const float old_min = min_x;
    min_x = -max_x;
    max_x = -old_min;
  }
  // Window = cluster bounds + shadow margins; anchor recorded inside.
  const int win_w = static_cast<int>(std::ceil(max_x - min_x)) +
                    2 * S(kDockShadowX);
  const int win_h = static_cast<int>(std::ceil(-min_y)) + S(kDockShadowTop) +
                    S(kDockShadowBottom);
  const int off_x = S(kDockShadowX) - static_cast<int>(std::floor(min_x));
  const int off_y = S(kDockShadowTop) - static_cast<int>(std::floor(min_y));
  for (RECT& r : segs) {
    if (r.right <= r.left || r.bottom <= r.top) {
      continue;
    }
    r.left += off_x;
    r.right += off_x;
    r.top += off_y;
    r.bottom += off_y;
  }
  // Default side is the pet's right; dock_on_left_ (set only by
  // PlacePages' space check) mirrors the whole cluster left.
  dock_anchor_x_ = off_x;
  dock_anchor_y_ = off_y;
  dock_cache_segs_ = segs;
  dock_cache_w_ = win_w;
  dock_cache_h_ = win_h;
  dock_cache_anchor_x_ = off_x;
  dock_cache_anchor_y_ = off_y;
  dock_cache_fp_ = fp;
  dock_cache_valid_ = true;
  if (out_segs) {
    *out_segs = std::move(segs);
  }
  if (out_w) {
    *out_w = win_w;
  }
  if (out_h) {
    *out_h = win_h;
  }
}

void PetWindow::LayoutChrome(std::vector<RECT>* out_rects, int* out_w,
                             int* out_h) const {
  LayoutDock(out_rects, nullptr, out_w, out_h);
}

bool PetWindow::DockCapsuleRect(const std::vector<RECT>& segs, float* x,
                                float* y, float* w, float* h,
                                float* slide_e) const {
  int sel = -1;
  for (int i = 0; i < static_cast<int>(chrome_.size()) &&
                  i < static_cast<int>(segs.size());
       ++i) {
    const ChromeItem& item = chrome_[static_cast<size_t>(i)];
    if (item.kind == ChromeItem::Kind::Page &&
        item.page_index == current_page_) {
      sel = i;
      break;
    }
  }
  if (sel < 0) {
    return false;
  }
  const RECT& r = segs[static_cast<size_t>(sel)];
  if (r.right <= r.left || r.bottom <= r.top) {
    return false;  // selected bubble past the visible cap
  }
  float cx = static_cast<float>(r.left);
  float cy = static_cast<float>(r.top);
  float cw = static_cast<float>(r.right - r.left);
  float ch = static_cast<float>(r.bottom - r.top);
  float e = 1.f;
  if (dock_slide_tick_ != 0 && !SystemReducedMotion()) {
    const DWORD el = GetTickCount() - dock_slide_tick_;
    if (el < kDockAnimMs) {
      const float t = el / static_cast<float>(kDockAnimMs);
      e = 1.f - (1.f - t) * (1.f - t);  // bubble pop-in curve
      cx = dock_slide_from_x_ + (cx - dock_slide_from_x_) * e;
      cy = dock_slide_from_y_ + (cy - dock_slide_from_y_) * e;
      cw = dock_slide_from_w_ + (cw - dock_slide_from_w_) * e;
      ch = dock_slide_from_h_ + (ch - dock_slide_from_h_) * e;
    }
  }
  *x = cx;
  *y = cy;
  *w = cw;
  *h = ch;
  if (slide_e) {
    *slide_e = e;
  }
  return true;
}

bool PetWindow::DockAnimInProgress() const {
  if (!pages_) {
    return false;
  }
  // Reduced motion: appear/slide snap (painted settled), so they
  // must not keep the 33ms timer alive; only an avoidance-fade
  // mismatch counts, and the timer handler snaps that in one step.
  if (!SystemReducedMotion()) {
    const DWORD now = GetTickCount();
    const DWORD window = kDockAnimMs + kDockAnimGraceMs;
    if (pages_show_tick_ != 0 && (now - pages_show_tick_) < window) {
      return true;
    }
    if (dock_slide_tick_ != 0 && (now - dock_slide_tick_) < window) {
      return true;
    }
  }
  const float fade_target = DockAvoiding() ? 0.f : 1.f;
  if (std::fabs(dock_fade_ - fade_target) > 0.01f) {
    return true;
  }
  return false;
}

int PetWindow::HitTestChrome(int local_x, int local_y) const {
  std::vector<RECT> rects;
  LayoutChrome(&rects, nullptr, nullptr);
  for (int i = 0; i < static_cast<int>(rects.size()); ++i) {
    const RECT& r = rects[static_cast<size_t>(i)];
    // Hit = the segment rect exactly: the bar's padding, gaps and
    // shadow margins around the segments are not clickable.
    if (local_x >= r.left && local_x < r.right && local_y >= r.top &&
        local_y < r.bottom) {
      return i;
    }
  }
  return -1;
}

void PetWindow::ActivateChrome(int index) {
  if (index < 0 || index >= static_cast<int>(chrome_.size())) {
    return;
  }
  const ChromeItem& item = chrome_[static_cast<size_t>(index)];
  if (item.kind == ChromeItem::Kind::Page) {
    if (on_page_) {
      on_page_(item.page_index);
    }
    return;
  }
  if (item.kind == ChromeItem::Kind::Folder) {
    if (on_folder_) {
      on_folder_(item.folder_path);
    }
    return;
  }
  if (on_tool_) {
    on_tool_(item.tool_id);
  }
}

void PetWindow::StartDockAnimTimer() {
  // Already armed: SetTimer would reset the 33ms period, and callers
  // (PlacePages on every chrome change, Tick while an animation runs)
  // can arrive faster than the period — the timer would starve and
  // the cluster would freeze mid-animation.
  if (pages_ && !dock_timer_running_) {
    if (SetTimer(pages_, kDockAnimTimerId, 33, nullptr)) {
      dock_timer_running_ = true;
    }
  }
}

void PetWindow::StopDockAnimTimer() {
  if (pages_) {
    KillTimer(pages_, kDockAnimTimerId);
  }
  dock_timer_running_ = false;
  // Next start must not inherit a stale tick: a minutes-old dt would
  // snap dock_fade_ straight to its target instead of fading.
  dock_fade_tick_ = 0;
}

void PetWindow::HidePages() {
  if (!pages_) {
    return;
  }
  StopDockAnimTimer();
  ShowWindow(pages_, SW_HIDE);
}

void PetWindow::PlacePages() {
  if (!pages_ || !hwnd_) {
    return;
  }
  // 分页由右侧页签栏接管时，宠物气泡必须真正隐藏。
  // 上层 app.cpp 已按 page_display_mode 决定是否把 pet_hosts 算作接管方，
  // 这里再兜一层：只要本窗口还在被调用，开关关闭就不能显示任何东西。
  if (!show_page_bubbles_) {
    dock_right_extent_ = 0;  // island mode: no side reserve
    dock_left_extent_ = 0;
    HidePages();
    return;
  }
  // Pet hidden ⇒ chrome bubbles must disappear (Python mutual exclusion).
  if (!IsWindowVisible(hwnd_)) {
    HidePages();
    return;
  }
  // P5: bubbles hidden while dragging (Python _paint_page_bubbles).
  if (dragging_) {
    HidePages();
    return;
  }
  if (chrome_.empty()) {
    RebuildChromeItems();
  }
  if (chrome_.empty()) {
    dock_right_extent_ = 0;  // nothing to reserve room for
    dock_left_extent_ = 0;
    HidePages();
    return;
  }
  // Use pos_/Scaled* — GetWindowRect lags ULW-only moves and left bubbles
  // stranded where the pet used to be after a blanking drop (see recording).
  const int pet_w = ScaledW();
  const int pet_h = ScaledH();
  const RECT work = WorkAreaAtPoint({static_cast<LONG>(pos_x_) + pet_w / 2,
                                     static_cast<LONG>(pos_y_) + pet_h / 2});
  const int feet_y = static_cast<int>(pos_y_) + pet_h;
  // Side decision (2026-12-11 user feedback, overlap fix): the
  // cluster defaults to the pet's right and stays there whenever
  // the right side can show it in full — near the right edge the
  // pet itself shifts left to make room (bubbles never clamp back
  // over the pet's body). Only when the right side genuinely
  // cannot fit — shifting left would push the pet out of the work
  // area (narrow screen), or the pet is mid-fall past the reserve
  // boundary — does the whole cluster mirror to the left, and only
  // if the left actually has the room. Hysteresis (24px) applies
  // only mid-fall, so the cluster never flip-flops while the pet is
  // moving; once landed it flips back the moment the right fits.
  // Pet facing stays fixed regardless.
  int w = 80;
  int h = kDockFallbackH;
  LayoutChrome(nullptr, &w, &h);
  // Far extent = anchor to the cluster's outer edge on its side
  // (same magnitude mirrored); near extent is just shadow margin.
  const int far_extent =
      (std::max)(dock_anchor_x_, w - dock_anchor_x_);
  int pet_cx = static_cast<int>(pos_x_) + pet_w / 2;
  const int space_r = static_cast<int>(work.right) - pet_cx;
  const int space_l = pet_cx - static_cast<int>(work.left);
  // Right fits (with the pet shifting left) iff the shifted pet
  // still lies fully inside the work area.
  const bool right_fits_with_shift =
      static_cast<int>(work.right) - far_extent - pet_w / 2 >=
      static_cast<int>(work.left);
  bool want_left = dock_on_left_;
  if (!dock_on_left_) {
    if (!right_fits_with_shift && space_l > space_r) {
      want_left = true;  // narrow screen: left has more room
    } else if (falling_ && space_r < far_extent &&
               space_l >= far_extent) {
      want_left = true;  // mid-fall past the reserve: don't clamp
                         // the cluster back over the pet
    }
  } else {
    // 24px hysteresis only while falling (position still moving);
    // once landed, flip back as soon as the right side fits exactly,
    // otherwise a pet resting in the 24px band keeps the cluster
    // mirrored forever.
    if (space_r >= far_extent + (falling_ ? 24 : 0)) {
      want_left = false;  // right comfortably fits again
    } else if (space_l < far_extent && space_r > space_l + 32) {
      want_left = false;  // left stopped fitting, right clearly wins
    }
  }
  if (want_left != dock_on_left_) {
    dock_on_left_ = want_left;
    dock_slide_tick_ = 0;  // no capsule slide across the flip
    LayoutChrome(nullptr, &w, &h);  // mirrored geometry/anchor
  }
  dock_right_extent_ = dock_on_left_ ? 0 : far_extent;
  dock_left_extent_ = dock_on_left_ ? far_extent : 0;
  if (!dock_on_left_) {
    const int max_pet_x =
        (std::max)(static_cast<int>(work.left),
                   static_cast<int>(work.right) - pet_w / 2 -
                       dock_right_extent_);
    if (!falling_ && static_cast<int>(pos_x_) > max_pet_x) {
      pos_x_ = static_cast<float>(max_pet_x);
      pet_cx = static_cast<int>(pos_x_) + pet_w / 2;
      Present();       // pet window follows before the dock seats
      PersistPrefs();  // shifted position is the new resting spot
    }
  } else if (!falling_) {
    // Mirrored: symmetric shift — pet moves right so the left-side
    // cluster stays fully inside the work area.
    const int min_pet_x =
        (std::min)(static_cast<int>(work.right) - pet_w,
                   static_cast<int>(work.left) - pet_w / 2 +
                       dock_left_extent_);
    if (static_cast<int>(pos_x_) < min_pet_x) {
      pos_x_ = static_cast<float>(min_pet_x);
      pet_cx = static_cast<int>(pos_x_) + pet_w / 2;
      Present();
      PersistPrefs();
    }
  }
  int x = pet_cx - dock_anchor_x_;
  int y = feet_y - dock_anchor_y_;
  x = (std::max)(static_cast<int>(work.left),
                 (std::min)(x, static_cast<int>(work.right) - w));
  y = (std::max)(static_cast<int>(work.top),
                 (std::min)(y, static_cast<int>(work.bottom) - h));
  const RECT target{x, y, x + w, y + h};
  const bool was_visible = IsWindowVisible(pages_) != FALSE;
  // Atomic placement: PaintPages blits with UpdateLayeredWindow at the
  // target rect, which moves + resizes + swaps pixels in one DWM step.
  // The old SetWindowPos-then-paint order let DWM composite the
  // intermediate frame (stale pixels stretched at the new rect) — the
  // dock's abnormal animation frames. ULW origin is honoured only for
  // non-child windows (UpdateOverlayLayered drops it for WS_CHILD);
  // pages_ is a WS_POPUP seated by owner (AttachOverlayToDesktop), so
  // assert that here and fall back if it ever becomes a child.
  const bool is_child =
      (GetWindowLongPtrW(pages_, GWL_STYLE) & WS_CHILD) != 0;
  if (is_child) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      LogLine(L"[pet] pages window unexpectedly WS_CHILD; ULW rect "
              L"placement disabled");
    }
    SetWindowPos(pages_, nullptr, x, y, w, h,
                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
    if (!was_visible) {
      pages_show_tick_ = GetTickCount();
      dock_slide_tick_ = 0;
    }
    PaintPages(nullptr);
    StartDockAnimTimer();
    return;
  }
  if (!was_visible) {
    // Win11 规范：禁止在隐藏窗口上先调用 UpdateLayeredWindow（Show 后可能空白）；
    // 先 ShowWindow 再立刻 PaintPages 提交首帧。
    pages_show_tick_ = GetTickCount();
    dock_slide_tick_ = 0;
    ShowWindow(pages_, SW_SHOWNOACTIVATE);
    PaintPages(nullptr, &target);
    StartDockAnimTimer();
    return;
  }
  RECT cur{};
  GetWindowRect(pages_, &cur);
  if (!EqualRect(&cur, &target)) {
    PaintPages(nullptr, &target);
  } else {
    PaintPages(nullptr);  // rect unchanged: repaint only, no move
  }
  StartDockAnimTimer();
}

void PetWindow::SetPageBarStyle(const FenceStylePreset* preset) {
  page_bar_preset_ = preset;
  const uint32_t fp = preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == page_bar_preset_fp_) {
    return;  // 同预设重推不清气泡缓存、不重绘 Dock/菜单
  }
  page_bar_preset_fp_ = fp;
  // 气泡位图缓存按预设指纹失效（隐藏期切换/变色龙原地刷新不留旧色）；
  // Dock/菜单可见时即时重绘，气泡可见时标脏走下一帧 Present。
  bubble_pargb_.clear();
  if (!bubble_text_.empty()) {
    present_dirty_ = true;
  }
  if (pages_ && IsWindowVisible(pages_)) {
    PaintPages(nullptr);
  }
  if (menu_ && IsWindowVisible(menu_)) {
    PaintMenu(nullptr);
  }
}

// Cached GDI+ resources for PaintPages. The dock bar animates at ~60fps
// (fade/rise + capsule slide), so rebuilding Fonts/FontFamily/StringFormats
// on every frame showed up in profiles; reuse them until the DPI scale
// changes. Released from PetWindow::Destroy().
void PetWindow::ReleasePageResources() {
  delete page_fonts_.regular;
  delete page_fonts_.bold;
  delete page_fonts_.small_regular;
  delete page_fonts_.small_bold;
  page_fonts_.regular = nullptr;
  page_fonts_.bold = nullptr;
  page_fonts_.small_regular = nullptr;
  page_fonts_.small_bold = nullptr;
  delete page_fonts_.family;
  page_fonts_.family = nullptr;
  page_fonts_.scale = 0.f;
  delete page_fmt_;
  delete page_fmt_left_;
  delete page_fmt_left_clip_;
  page_fmt_ = nullptr;
  page_fmt_left_ = nullptr;
  page_fmt_left_clip_ = nullptr;
}

void PetWindow::EnsurePageFonts(float scale) {
  if (page_fonts_.regular && page_fonts_.scale == scale) {
    return;
  }
  // Destroy() clears Gdiplus state/caches; delete before creating new ones.
  ReleasePageResources();
  EnsureGdiplus();
  page_fonts_.family = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
  if (!page_fonts_.family->IsAvailable()) {
    delete page_fonts_.family;
    page_fonts_.family = nullptr;
    // GenericSansSerif() returns a process-lifetime static; borrow it.
  }
  const Gdiplus::FontFamily* face =
      page_fonts_.family ? page_fonts_.family
                         : Gdiplus::FontFamily::GenericSansSerif();
  page_fonts_.regular = new Gdiplus::Font(
      face, 13.f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
  page_fonts_.bold = new Gdiplus::Font(
      face, 13.f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  page_fonts_.small_regular = new Gdiplus::Font(
      face, 10.f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
  page_fonts_.small_bold = new Gdiplus::Font(
      face, 10.f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  page_fonts_.scale = scale;
}

void PetWindow::EnsurePageFormats() {
  if (page_fmt_) {
    return;
  }
  page_fmt_ = new Gdiplus::StringFormat();
  page_fmt_->SetAlignment(Gdiplus::StringAlignmentCenter);
  page_fmt_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  page_fmt_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  page_fmt_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  page_fmt_left_ = new Gdiplus::StringFormat();
  page_fmt_left_->SetAlignment(Gdiplus::StringAlignmentNear);
  page_fmt_left_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  page_fmt_left_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap |
                                 Gdiplus::StringFormatFlagsNoClip);
  page_fmt_left_->SetTrimming(Gdiplus::StringTrimmingNone);
  page_fmt_left_clip_ = new Gdiplus::StringFormat();
  page_fmt_left_clip_->SetAlignment(Gdiplus::StringAlignmentNear);
  page_fmt_left_clip_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  page_fmt_left_clip_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  page_fmt_left_clip_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
}

void PetWindow::PaintPages(HDC, const RECT* target_rect) {
  // target_rect paints into a hidden window at its reveal rect (see
  // PlacePages); without one, only a visible window repaints.
  if (!pages_ || (!target_rect && !IsWindowVisible(pages_))) {
    return;
  }
  if (chrome_.empty()) {
    RebuildChromeItems();
  }
  std::vector<RECT> segs;
  LayoutDock(&segs, nullptr, nullptr, nullptr);
  if (segs.empty()) {
    return;
  }
  const FenceStylePreset& st =
      page_bar_preset_ ? *page_bar_preset_ : DefaultFenceStyle();

  // ---- Palette derived from the preset (theme_surface 同源派生) ----
  // Bubbles are the dock surface cut into pills: preset three-stop
  // gradient at dock_alpha, edge hairline, sheen top arc. Selected =
  // accent gradient + glow + on-accent ink; hover lifts with an
  // accent rim. Tools are glass circles at the feet, accent icon,
  // hover rim + lift. All six themes + chameleon derive from the
  // same preset fields as fences/island — no per-theme constants.
  const theme_surface::Palette pal = theme_surface::Derive(st);
  const Gdiplus::Color acc = CrColor(st.accent, 255);
  const Gdiplus::Color ttl = CrColor(st.title, 255);
  const Gdiplus::Color glass_top = CrColor(
      pal.bg_top, static_cast<BYTE>(pal.AlphaTop(pal.dock_alpha)));
  const Gdiplus::Color glass_mid = CrColor(
      pal.bg_mid, static_cast<BYTE>(pal.AlphaMid(pal.dock_alpha)));
  const Gdiplus::Color glass_bot = CrColor(
      pal.bg_bottom, static_cast<BYTE>(pal.AlphaBottom(pal.dock_alpha)));
  const Gdiplus::Color edge = ArgbColor(pal.edge);
  const Gdiplus::Color sheen = ArgbColor(pal.sheen);
  const Gdiplus::Color on_accent = CrColor(pal.on_accent, 255);
  const Gdiplus::Color shadow_ink = CrColor(theme_surface::RgbOf(pal.shadow),
                                            255);
  // Selected fill follows the island口径 (button_fill base, light
  // themes lighten only 0.04 since round 3): the old raw-accent
  // +0.22 white top put white ink at 2.93:1 (cloud) at the gradient
  // top; 0.08 gave top 3.93 / glyph-top ~4.25; 0.04 gives cloud
  // top 4.25, glyph-top 4.49, centre 4.76 (six-theme recalc in
  // desktidy_ui_polish3 notes).
  const Gdiplus::Color acc_hi = BlendCr(
      pal.button_fill, RGB(255, 255, 255), st.light ? 0.04f : 0.18f, 255);
  const Gdiplus::Color acc_mid = CrColor(pal.button_fill, 255);
  const Gdiplus::Color acc_lo =
      BlendCr(pal.button_fill, RGB(0, 0, 0), 0.10f, 255);

  // ---- Appear fade/rise + avoidance fade (one alpha for all) ----
  float alpha_s = dock_fade_;
  float dy = 0.f;
  if (pages_show_tick_ != 0 && !SystemReducedMotion()) {
    const DWORD el = GetTickCount() - pages_show_tick_;
    if (el < kDockAnimMs) {
      const float t = el / static_cast<float>(kDockAnimMs);
      const float e = 1.f - (1.f - t) * (1.f - t);
      alpha_s *= (110.f + 125.f * e) / 235.f;
      dy = (1.f - e) * kDockRisePx;
    }
  }
  if (alpha_s <= 0.01f) {
    // Fully avoided: paint an empty surface (window stays seated so
    // the fade back in is one atomic present, no reveal frame).
    PresentTransparent(pages_, target_rect, &pages_dib_,
                       [](Gdiplus::Graphics&, int, int) {});
    return;
  }

  float cap_x = 0.f, cap_y = 0.f, cap_w = 0.f, cap_h = 0.f;
  float slide_e = 1.f;
  const bool have_capsule =
      DockCapsuleRect(segs, &cap_x, &cap_y, &cap_w, &cap_h, &slide_e);
  const bool sliding = have_capsule && slide_e < 1.f;
  const int cur = current_page_;
  const int hover = chrome_hover_;
  const float dpi_s = (current_dpi_ > 0 ? current_dpi_ : 96) / 96.f;
  const float s = dpi_s * (std::max)(0.85f, (std::min)(1.2f, size_scale_));
  // 已停用常驻 30fps 气泡微浮动，固定纵向偏移为 0，避免重绘时气泡上下跳变并省去 SPI 查询。
  auto float_dy = [&](int) { return 0.f; };

  // Fonts + StringFormats are cached: PaintPages runs every ~16ms while the
  // dock bar fades/slides, and building 4 GDI+ Fonts (+ FontFamily probe)
  // per frame was pure churn.
  EnsurePageFonts(s);
  EnsurePageFormats();
  const Gdiplus::Font& font = *page_fonts_.regular;
  const Gdiplus::Font& font_bold = *page_fonts_.bold;
  const Gdiplus::Font& font_small = *page_fonts_.small_regular;
  const Gdiplus::Font& font_small_bold = *page_fonts_.small_bold;
  const Gdiplus::StringFormat& fmt = *page_fmt_;
  const Gdiplus::StringFormat& fmt_left = *page_fmt_left_;
  const Gdiplus::StringFormat& fmt_left_clip = *page_fmt_left_clip_;

  PresentTransparent(pages_, target_rect, &pages_dib_,
                     [&](Gdiplus::Graphics& g, int, int) {
    auto left_fmt_for = [&](const std::wstring& label,
                            const Gdiplus::Font* f, float avail_w) {
      Gdiplus::RectF bounds;
      g.MeasureString(label.c_str(), -1, f, Gdiplus::PointF(0.f, 0.f),
                      &fmt_left, &bounds);
      return bounds.Width > avail_w + 2.f ? &fmt_left_clip : &fmt_left;
    };
    g.TranslateTransform(0.f, dy);

    auto shadow_pill = [&](const Gdiplus::RectF& r, float rad,
                           Gdiplus::Color ink, float strength) {
      static const float kExpand[4] = {9.f, 6.f, 3.f, 0.f};
      static const BYTE kAlpha[4] = {10, 14, 18, 22};
      for (int i = 0; i < 4; ++i) {
        const float ex = kExpand[i] * s;
        Gdiplus::GraphicsPath path;
        AddRoundRectPath(
            path,
            Gdiplus::RectF(r.X - ex, r.Y - ex + 3.f * s + ex * 0.25f,
                           r.Width + 2.f * ex, r.Height + 2.f * ex),
            rad + ex);
        Gdiplus::SolidBrush sh(WithAlphaF(
            Gdiplus::Color(static_cast<BYTE>(kAlpha[i] * strength), ink.GetR(),
                           ink.GetG(), ink.GetB()),
            alpha_s));
        g.FillPath(&sh, &path);
      }
    };
    auto glass_fill = [&](const Gdiplus::RectF& r, float rad,
                          Gdiplus::Color top, Gdiplus::Color mid,
                          Gdiplus::Color bot) {
      Gdiplus::GraphicsPath body;
      AddRoundRectPath(body, r, rad);
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(r.X, r.Y), Gdiplus::PointF(r.X, r.Y + r.Height),
          WithAlphaF(top, alpha_s), WithAlphaF(bot, alpha_s));
      Gdiplus::Color stops[3] = {WithAlphaF(top, alpha_s),
                                 WithAlphaF(mid, alpha_s),
                                 WithAlphaF(bot, alpha_s)};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &body);
      // Specular top gloss, clipped to the pill.
      Gdiplus::Region clip(&body);
      Gdiplus::Region old_clip;
      g.GetClip(&old_clip);
      g.SetClip(&clip, Gdiplus::CombineModeIntersect);
      Gdiplus::SolidBrush gloss(WithAlphaF(
          Gdiplus::Color(st.light ? 90 : 60, 255, 255, 255), alpha_s));
      g.FillEllipse(&gloss, r.X + r.Width * 0.08f, r.Y + 1.5f * s,
                    r.Width * 0.84f, r.Height * 0.52f);
      g.SetClip(&old_clip, Gdiplus::CombineModeReplace);
    };

    // Dotted trail through the bubble centres (and from the pet's
    // face side to the first bubble), accent dots fading down the
    // cascade. No tails on the bubbles themselves.
    {
      std::vector<Gdiplus::PointF> pts;
      pts.push_back(Gdiplus::PointF(static_cast<float>(dock_anchor_x_),
                                    static_cast<float>(dock_anchor_y_) -
                                        ScaledH() * 0.78f));
      int order = 0;
      for (int i = 0; i < static_cast<int>(chrome_.size()) &&
                      i < static_cast<int>(segs.size());
           ++i) {
        if (chrome_[static_cast<size_t>(i)].kind ==
            ChromeItem::Kind::Tool) {
          continue;
        }
        const RECT& r = segs[static_cast<size_t>(i)];
        if (r.right <= r.left || r.bottom <= r.top) {
          continue;
        }
        pts.push_back(Gdiplus::PointF((r.left + r.right) * 0.5f,
                                      (r.top + r.bottom) * 0.5f +
                                          float_dy(order++)));
      }
      for (size_t k = 0; k + 1 < pts.size(); ++k) {
        const float dx = pts[k + 1].X - pts[k].X;
        const float dyy = pts[k + 1].Y - pts[k].Y;
        const float dist = std::sqrt(dx * dx + dyy * dyy);
        const int steps = static_cast<int>(dist / (11.f * s));
        for (int j = 1; j < steps; ++j) {
          const float t = static_cast<float>(j) / steps;
          // Skip dots hidden under the bubbles at both ends.
          if (t < 0.22f || t > 0.82f) {
            continue;
          }
          const float x = pts[k].X + dx * t;
          const float y = pts[k].Y + dyy * t;
          const float rad = (1.6f + 0.8f * std::sin(t * 3.14159265f)) * s;
          Gdiplus::SolidBrush dot(WithAlphaF(
              CrColor(st.accent, 130), alpha_s));
          g.FillEllipse(&dot, x - rad, y - rad, rad * 2.f, rad * 2.f);
        }
      }
    }

    // Bubbles + tool circles.
    int order = 0;
    for (int i = 0; i < static_cast<int>(chrome_.size()) &&
                    i < static_cast<int>(segs.size());
         ++i) {
      const ChromeItem& item = chrome_[static_cast<size_t>(i)];
      const RECT& r = segs[static_cast<size_t>(i)];
      if (r.right <= r.left || r.bottom <= r.top) {
        continue;  // past the visible cap — not laid out
      }
      const bool current =
          item.kind == ChromeItem::Kind::Page && item.page_index == cur;
      const bool hov = (i == hover);
      // Pressed (previously LBUTTONUP activated with no press visual
      // at all): sink the hover lift and thicken the rim; dragging
      // off the bubble drops hover, which cancels the press visual
      // and the up-activation (PagesProc checks the same index).
      const bool pressed = hov && i == chrome_press_;
      const float lift = hov && !current && !pressed ? -2.f * s : 0.f;
      if (item.kind == ChromeItem::Kind::Tool) {
        const float d = static_cast<float>(r.right - r.left);
        Gdiplus::RectF c(static_cast<float>(r.left),
                         static_cast<float>(r.top) + lift, d, d);
        shadow_pill(c, d * 0.5f, shadow_ink, hov ? 1.3f : 1.f);
        glass_fill(c, d * 0.5f, glass_top, glass_mid, glass_bot);
        Gdiplus::Pen rim(WithAlphaF(hov ? CrColor(st.accent, 230) : edge,
                                    alpha_s),
                         (pressed ? 2.4f : hov ? 1.8f : 1.1f) * s);
        g.DrawEllipse(&rim, c);
        Gdiplus::Pen arc(WithAlphaF(sheen, alpha_s), 1.4f * s);
        g.DrawArc(&arc, c.X + 2.f * s, c.Y + 2.f * s, c.Width - 4.f * s,
                  c.Height - 4.f * s, 185.f, 170.f);
        {
          const Gdiplus::GraphicsState gs = g.Save();
          g.TranslateTransform(c.X + (d - 12.f * s) * 0.5f,
                               c.Y + d * 0.5f - 13.f * s);
          g.ScaleTransform(s, s);
          DrawDockToolIcon(g, item.tool_id, 0.f, 0.f,
                           WithAlphaF(hov ? acc : CrColor(pal.muted, 255),
                                      alpha_s));
          g.Restore(gs);
        }
        Gdiplus::SolidBrush ink_br(WithAlphaF(ttl, alpha_s));
        const Gdiplus::RectF text_rc(c.X - 4.f * s, c.Y + d * 0.5f + 1.f * s,
                                     d + 8.f * s, 14.f * s);
        g.DrawString(item.label.c_str(), -1,
                     hov ? &font_small_bold : &font_small, text_rc, &fmt,
                     &ink_br);
        continue;
      }
      // Page / folder bubble. During a switch transition the accent
      // fill is the travelling capsule rect; the two bubbles' inks
      // crossfade so accent never sits on the wrong label.
      const float fdy = float_dy(order++);
      const float inset = current ? 0.f : kBubbleRestInset * s;
      Gdiplus::RectF b(static_cast<float>(r.left) + inset * 0.5f,
                       static_cast<float>(r.top) + inset + fdy + lift,
                       static_cast<float>(r.right - r.left) - inset,
                       static_cast<float>(r.bottom - r.top) - inset * 2.f);
      const float rad = b.Height * 0.5f;
      if (current && !sliding) {
        shadow_pill(b, rad, acc, 1.6f);  // accent glow
        glass_fill(b, rad, acc_hi, acc_mid, acc_lo);
        Gdiplus::Pen rim(WithAlphaF(
                             Gdiplus::Color(st.light ? 150 : 110, 255, 255,
                                            255),
                             alpha_s),
                         1.2f * s);
        Gdiplus::GraphicsPath path;
        AddRoundRectPath(path, b, rad);
        g.DrawPath(&rim, &path);
        if (pressed) {
          // Selected+pressed confirmation ring (island口径): the
          // fill is already accent, so press reads as an inner
          // on-accent ring, not a colour change.
          Gdiplus::GraphicsPath inner;
          AddRoundRectPath(
              inner,
              Gdiplus::RectF(b.X + 1.5f * s, b.Y + 1.5f * s,
                             b.Width - 3.f * s, b.Height - 3.f * s),
              (b.Height - 3.f * s) * 0.5f);
          Gdiplus::Pen inner_rim(
              WithAlphaF(CrColor(pal.on_accent, 200), alpha_s), 1.2f * s);
          g.DrawPath(&inner_rim, &inner);
        }
      } else {
        shadow_pill(b, rad, shadow_ink, hov ? 1.35f : 1.f);
        glass_fill(b, rad, glass_top, glass_mid, glass_bot);
        Gdiplus::GraphicsPath path;
        AddRoundRectPath(path, b, rad);
        Gdiplus::Pen rim(WithAlphaF(
                             hov ? CrColor(st.accent, 225) : edge, alpha_s),
                         (pressed ? 2.4f : hov ? 1.8f : 1.1f) * s);
        g.DrawPath(&rim, &path);
        Gdiplus::Pen arc(WithAlphaF(sheen, alpha_s), 1.4f * s);
        g.DrawArc(&arc, b.X + 3.f * s, b.Y + 2.f * s, b.Width - 6.f * s,
                  b.Height - 4.f * s, 180.f, 180.f);
      }
      Gdiplus::Color item_ink = ttl;
      const Gdiplus::Font* item_font = &font;
      if (current) {
        item_font = &font_bold;
        item_ink = sliding ? LerpColor(ttl, on_accent, slide_e) : on_accent;
      } else if (sliding && i == dock_slide_from_index_) {
        item_font = &font_bold;
        item_ink = LerpColor(on_accent, ttl, slide_e);
      } else if (hov) {
        item_font = &font_bold;
      }
      const Gdiplus::Color icon_ink =
          current && !sliding
              ? on_accent
              : (sliding && (current || i == dock_slide_from_index_)
                     ? item_ink
                     : acc);
      {
        const Gdiplus::GraphicsState gs = g.Save();
        g.TranslateTransform(b.X + 11.f * s,
                             b.Y + (b.Height - 13.f * s) * 0.5f);
        g.ScaleTransform(s, s);
        DrawDockFolderIcon(g, 0.f, 0.f, WithAlphaF(icon_ink, alpha_s));
        g.Restore(gs);
      }
      Gdiplus::SolidBrush ink_br(WithAlphaF(item_ink, alpha_s));
      const float text_x = b.X + (11.f + kBubbleIconW) * s;
      const Gdiplus::RectF text_rc(
          text_x, b.Y, (std::max)(1.f, b.X + b.Width - text_x -
                                           (kBubblePadX - 4.f) * s),
          b.Height);
      g.DrawString(item.label.c_str(), -1, item_font, text_rc,
                   left_fmt_for(item.label, item_font, text_rc.Width),
                   &ink_br);
    }

    // Travelling accent fill during a page-switch transition.
    if (sliding) {
      const Gdiplus::RectF cap(cap_x, cap_y, cap_w, cap_h);
      shadow_pill(cap, cap.Height * 0.5f, acc, 1.6f * slide_e);
      // Painted under the labels would need a second label pass; the
      // fill is translucent mid-flight so labels stay readable.
      Gdiplus::GraphicsPath path;
      AddRoundRectPath(path, cap, cap.Height * 0.5f);
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(cap.X, cap.Y),
          Gdiplus::PointF(cap.X, cap.Y + cap.Height),
          WithAlphaF(CrColor(pal.button_fill, 150), alpha_s),
          WithAlphaF(CrColor(pal.button_fill, 150), alpha_s));
      g.FillPath(&fill, &path);
    }
  });
}

LRESULT CALLBACK PetWindow::PagesProc(HWND hwnd, UINT msg, WPARAM wparam,
                                      LPARAM lparam) {
  auto* self =
      reinterpret_cast<PetWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = WorkAreaAtPoint(pt);
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    // Only bubble / tool-button rects are clickable. The transparent
    // cluster window overlaps the pet and desktop; everything else
    // must fall through. While the cluster is faded out for a big
    // pet motion it is not clickable either.
    POINT local = pt;
    ScreenToClient(hwnd, &local);
    if (self->dock_fade_ > 0.5f &&
        self->HitTestChrome(local.x, local.y) >= 0) {
      return HTCLIENT;
    }
    return HTTRANSPARENT;
  }
  if (msg == WM_MOUSEACTIVATE) {
    return MA_NOACTIVATE;
  }
  if (msg == WM_TIMER && wparam == kDockAnimTimerId) {
    // Dock animation drive: appear fade, selected-bubble transition,
    // avoidance fade (drag/fall/hold; trash keeps the cluster).
    // Under reduced motion every transition snaps (round 3: this
    // cluster previously animated regardless, unlike island/dock);
    // the timer then paints one settled frame and stops.
    const DWORD now = GetTickCount();
    const float target = self->DockAvoiding() ? 0.f : 1.f;
    if (SystemReducedMotion()) {
      // Snap instead of fading (island/dock口径); the stop check
      // below then kills the timer after this one settled paint.
      self->dock_fade_ = target;
      if (target == 0.f) {
        self->chrome_hover_ = -1;
      }
    }
    if (self->dock_fade_tick_ == 0) {
      self->dock_fade_tick_ = now;
    }
    const float dt =
        (std::min)(0.05f, (now - self->dock_fade_tick_) / 1000.f);
    self->dock_fade_tick_ = now;
    if (self->dock_fade_ < target) {
      self->dock_fade_ = (std::min)(target, self->dock_fade_ + dt / 0.22f);
    } else if (self->dock_fade_ > target) {
      self->dock_fade_ = (std::max)(target, self->dock_fade_ - dt / 0.16f);
      if (target == 0.f && self->chrome_hover_ >= 0) {
        self->chrome_hover_ = -1;
      }
    }
    if (IsWindowVisible(hwnd)) {
      self->PaintPages(nullptr);
    }
    // 仅在过渡动画（出现/切页/避让淡出）进行期间运行 30fps 定时器，结束后立即停表，
    // 消除常驻 33ms 空转引发的持续 CPU 与 GDI 句柄抖动。
    if (!self->DockAnimInProgress()) {
      self->pages_show_tick_ = 0;
      self->dock_slide_tick_ = 0;
      self->dock_slide_from_index_ = -1;
      self->dock_fade_tick_ = 0;
      self->StopDockAnimTimer();
    }
    return 0;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps{};
    BeginPaint(hwnd, &ps);
    EndPaint(hwnd, &ps);
    self->PaintPages(nullptr);
    return 0;
  }
  if (msg == WM_MOUSEMOVE) {
    TRACKMOUSEEVENT tme{};
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_LEAVE;
    tme.hwndTrack = hwnd;
    TrackMouseEvent(&tme);
    const int index =
        self->HitTestChrome(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
    if (index != self->chrome_hover_) {
      self->chrome_hover_ = index;
      self->PaintPages(nullptr);
    }
    return 0;
  }
  if (msg == WM_MOUSELEAVE) {
    if (self->chrome_hover_ >= 0) {
      self->chrome_hover_ = -1;
      self->PaintPages(nullptr);
    }
    return 0;
  }
  if (msg == WM_LBUTTONDOWN) {
    // Press visual + up-target check: previously any LBUTTONUP over
    // a bubble activated it, even when the press started on the
    // desktop/pet and slid in. Capture so an up outside the cluster
    // still clears the press instead of leaving it stuck.
    self->chrome_press_ =
        self->HitTestChrome(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
    if (self->chrome_press_ >= 0) {
      self->chrome_hover_ = self->chrome_press_;
      SetCapture(hwnd);
      self->PaintPages(nullptr);
    }
    return 0;
  }
  if (msg == WM_CAPTURECHANGED) {
    if (self->chrome_press_ >= 0) {
      self->chrome_press_ = -1;
      self->PaintPages(nullptr);
    }
    return 0;
  }
  if (msg == WM_LBUTTONUP) {
    const int index =
        self->HitTestChrome(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
    const int pressed = self->chrome_press_;
    self->chrome_press_ = -1;
    if (GetCapture() == hwnd) {
      ReleaseCapture();
    }
    if (index >= 0 && index == pressed) {
      self->ActivateChrome(index);
    } else if (pressed >= 0) {
      self->PaintPages(nullptr);  // clear the cancelled press visual
    }
    return 0;
  }
  if (msg == WM_RBUTTONUP) {
    // P1-16: right-click page chip → new fence on that page.
    const int index =
        self->HitTestChrome(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
    if (index >= 0 && index < static_cast<int>(self->chrome_.size())) {
      const ChromeItem& item = self->chrome_[static_cast<size_t>(index)];
      if (item.kind == ChromeItem::Kind::Page && self->on_create_fence_) {
        self->on_create_fence_(item.page_index);
      }
    }
    return 0;
  }
  if (msg == WM_DESTROY) {
    self->pages_ = nullptr;
    self->dock_timer_running_ = false;  // timer dies with the window
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void PetWindow::PaintBuoy(HDC hdc) {
  RECT rc{};
  GetClientRect(buoy_, &rc);
  HBRUSH bg = CreateSolidBrush(RGB(28, 32, 40));
  FillRect(hdc, &rc, bg);
  DeleteObject(bg);
  const wchar_t* labels[] = {L"落", L"落"};
  SetBkMode(hdc, TRANSPARENT);
  SetTextColor(hdc, RGB(230, 230, 230));
  for (int i = 0; i < 2; ++i) {
    RECT r{i * 44 + 2, 2, (i + 1) * 44 - 2, rc.bottom - 2};
    HBRUSH b = CreateSolidBrush(RGB(55, 70, 90));
    FillRect(hdc, &r, b);
    DeleteObject(b);
    DrawTextW(hdc, labels[i], -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  }
}

LRESULT CALLBACK PetWindow::BuoyProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  auto* self =
      reinterpret_cast<PetWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    self->PaintBuoy(hdc);
    EndPaint(hwnd, &ps);
    return 0;
  }
  if (msg == WM_LBUTTONUP) {
    const int x = GET_X_LPARAM(lparam);
    (void)x;
    self->StartFall();
    return 0;
  }
  if (msg == WM_DESTROY) {
    self->buoy_ = nullptr;
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void PetWindow::CreateMenu(HINSTANCE instance) {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PetWindow::MenuProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_HAND);
    wc.lpszClassName = L"DeskTidyNativePetMenu";
    RegisterClassExW(&wc);
    registered = true;
  }
  // Created hidden and unsized: PlaceMenu() sizes/shows it only while the
  // right-click panel is open (no persistent ⋯ button window anymore).
  menu_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
      L"DeskTidyNativePetMenu", L"PetMenu", WS_POPUP, 0, 0, 1, 1,
      nullptr, nullptr, instance, this);
  if (!menu_) {
    return;
  }
  SetWindowLongPtrW(menu_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
}

void PetWindow::LayoutPanel(std::vector<PanelItem>* items, int* out_w,
                            int* out_h) const {
  // Pills under the character-name header: 待机 (back to idle /
  // wake from rest), the character's own rest activity (only when
  // it has a wait/sleep pack; xianjian's rest is its tree sleep),
  // and 关闭 (hide the pet + bubble cluster; reopen from Settings
  // 启用桌面宠物 or the tray 显示宠物）. The rest pill always shows
  // its own name and is accent-filled while resting; 待机 is
  // accent-filled while idle; 关闭 is muted against misclicks.
  // No character circles (Settings switches characters) and
  // nothing the mouse triggers directly （摸摸/跌落/拎起/删除/过渡）.
  const bool has_rest = HasPose(L"wait") || HasPose(L"sleep");
  const int pills = has_rest ? 3 : 2;
  // Design px scaled by monitor DPI (same proportion rule as the bubble
  // cluster): the panel used raw 96-DPI metrics, so it shrank relative to
  // the pet on 150%/200% displays (AUDIT2/3 P2 宠物菜单不随 DPI).
  const float dpi_s = (current_dpi_ > 0 ? current_dpi_ : 96) / 96.f;
  const float sc = dpi_s * (std::max)(0.85f, (std::min)(1.2f, size_scale_));
  auto S = [sc](int v) { return static_cast<int>(std::lround(v * sc)); };
  const int pad = S(kMenuPad);
  const int header_h = S(kMenuHeaderH);
  const int pill_h = S(kMenuPillH);
  const int gap = S(kMenuGap);
  const int w = S(kMenuW);
  const int h = pad + header_h + gap + pills * pill_h + (pills - 1) * gap + pad;
  if (items) {
    items->clear();
    const bool resting =
        pose_ == L"wait" || pose_ == L"sleep" ||
        (pose_ == L"enter" && !enter_reverse_ &&
         (enter_target_ == L"wait" || enter_target_ == L"sleep"));
    const bool idle_now =
        pose_ == L"idle" ||
        (pose_ == L"enter" && enter_reverse_ && enter_target_ == L"idle");
    int y = pad + header_h + gap;
    PanelItem idle;
    idle.index = 0;
    idle.label = Tr("pet_menu_idle");
    idle.hot = idle_now;
    idle.rc = {pad, y, w - pad, y + pill_h};
    items->push_back(idle);
    if (has_rest) {
      y += pill_h + gap;
      PanelItem it;
      it.index = 1;
      it.hot = resting;
      // Per-character rest name; unknown packs fall back to generic.
      const char* key = "pet_wait_generic";
      if (character_ == L"hoodie") key = "pet_wait_hoodie";
      else if (character_ == L"voyage") key = "pet_wait_voyage";
      else if (character_ == L"xianjian") key = "pet_wait_xianjian";
      else if (character_ == L"jiaojiao") key = "pet_wait_jiaojiao";
      else if (character_ == L"blackcat") key = "pet_wait_blackcat";
      else if (character_ == L"philosopher") key = "pet_wait_philosopher";
      else if (character_ == L"mech") key = "pet_wait_mech";
      it.label = Tr(key);
      it.rc = {pad, y, w - pad, y + pill_h};
      items->push_back(it);
      y += pill_h + gap;
    }
    PanelItem close;
    close.index = 2;
    close.label = Tr("pet_menu_close");
    close.muted = true;
    close.rc = {pad, y, w - pad, y + pill_h};
    items->push_back(close);
  }
  if (out_w) {
    *out_w = w;
  }
  if (out_h) {
    *out_h = h;
  }
}

void PetWindow::PlaceMenu() {
  if (!menu_ || !hwnd_) {
    return;
  }
  // No persistent ⋯ button anymore: the panel window exists only while
  // the panel is open (right-click toggles it).
  if (!menu_open_ || !IsWindowVisible(hwnd_) || dragging_) {
    ShowWindow(menu_, SW_HIDE);
    return;
  }
  int w = 0;
  int h = 0;
  LayoutPanel(nullptr, &w, &h);
  // Smart side selection (2026-12-11: the old fixed right-shoulder
  // anchor + work-area clamp put the panel over/below the pet whenever
  // the pet sat near the right or bottom edge — the clamp dragged it
  // back across the sprite). Candidates in priority order — above the
  // pet, above the whole head stack (Dock bar / speech bubble, which
  // stay visible per existing behaviour), right, left, below — each
  // clamped into the work area of the monitor under the pet's centre
  // (multi-monitor: the panel never leaves that monitor). The first
  // candidate that overlaps nothing (pet / Dock visual bar / bubble)
  // wins; if none is clean (tiny work area), the least-overlapping
  // clamped candidate wins, so the panel still never spills off-screen.
  const int pet_w = ScaledW();
  const int pet_h = ScaledH();
  const int pet_x = static_cast<int>(pos_x_);
  const int pet_y = static_cast<int>(pos_y_);
  const RECT work = WorkAreaAtPoint({pet_x + pet_w / 2, pet_y + pet_h / 2});
  std::vector<RECT> obstacles;
  obstacles.push_back({pet_x, pet_y, pet_x + pet_w, pet_y + pet_h});
  int stack_top = pet_y;
  int dock_bottom = pet_y;
  bool dock_visible = false;
  if (!bubble_text_.empty()) {
    // Speech bubble occupies the band above the sprite inside the pet
    // window (full sprite width, conservative).
    const RECT bubble{pet_x, PresentOriginY(), pet_x + pet_w, pet_y};
    if (bubble.bottom > bubble.top) {
      obstacles.push_back(bubble);
      stack_top = (std::min)(stack_top, static_cast<int>(bubble.top));
    }
  }
  // Same DPI/size scale LayoutPanel/LayoutDock use: the gap and the
  // Dock shadow margins below were raw 96-DPI px, so at 150/200% the
  // panel sat closer to the pet and the obstacle rect over-claimed
  // transparent margin as visual bar.
  const float dpi_s = (current_dpi_ > 0 ? current_dpi_ : 96) / 96.f;
  const float sc = dpi_s * (std::max)(0.85f, (std::min)(1.2f, size_scale_));
  auto Spx = [sc](int v) { return static_cast<int>(std::lround(v * sc)); };
  if (pages_ && show_page_bubbles_ && IsWindowVisible(pages_)) {
    RECT dr{};
    if (GetWindowRect(pages_, &dr)) {
      // Visual bar only: the window's shadow margins are transparent
      // and may underlap the panel without a visible collision.
      const RECT bar{dr.left + Spx(kDockShadowX), dr.top + Spx(kDockShadowTop),
                     dr.right - Spx(kDockShadowX),
                     dr.bottom - Spx(kDockShadowBottom)};
      if (bar.right > bar.left && bar.bottom > bar.top) {
        obstacles.push_back(bar);
        stack_top = (std::min)(stack_top, static_cast<int>(bar.top));
        dock_bottom = static_cast<int>(bar.bottom);
        dock_visible = true;
      }
    }
  }
  const int kGap = Spx(8);
  const int cx = pet_x + pet_w / 2;
  struct Cand {
    int x;
    int y;
  };
  std::vector<Cand> cands;
  auto add = [&](int x, int y) { cands.push_back({x, y}); };
  // 1) Above the pet: centred, then edge-aligned (an aligned panel can
  //    dodge a narrow / edge-clamped Dock bar sideways).
  add(cx - w / 2, pet_y - kGap - h);
  add(pet_x, pet_y - kGap - h);
  add(pet_x + pet_w - w, pet_y - kGap - h);
  // 2) Above the whole stack (Dock / bubble stay up, panel clears both).
  if (stack_top < pet_y) {
    add(cx - w / 2, stack_top - kGap - h);
    add(pet_x, stack_top - kGap - h);
    add(pet_x + pet_w - w, stack_top - kGap - h);
  }
  // 3) Right, then 4) left: top-aligned, bottom-aligned, and (when the
  //    Dock is pinned to the work-area top over the crown) below-Dock.
  for (int side = 0; side < 2; ++side) {
    const int sx = side == 0 ? pet_x + pet_w + kGap : pet_x - kGap - w;
    add(sx, pet_y);
    add(sx, pet_y + pet_h - h);
    if (dock_visible) {
      add(sx, dock_bottom + kGap);
    }
  }
  // 5) Below the pet (last resort before the overlap fallback).
  add(cx - w / 2, pet_y + pet_h + kGap);
  add(pet_x, pet_y + pet_h + kGap);
  add(pet_x + pet_w - w, pet_y + pet_h + kGap);

  auto clamp_x = [&](int x) {
    return (std::max)(static_cast<int>(work.left),
                      (std::min)(x, static_cast<int>(work.right) - w));
  };
  auto clamp_y = [&](int y) {
    return (std::max)(static_cast<int>(work.top),
                      (std::min)(y, static_cast<int>(work.bottom) - h));
  };
  auto overlap_area = [&](int x, int y) {
    long area = 0;
    const RECT m{x, y, x + w, y + h};
    for (const RECT& ob : obstacles) {
      RECT inter{};
      if (IntersectRect(&inter, &m, &ob)) {
        area += static_cast<long>(inter.right - inter.left) *
                static_cast<long>(inter.bottom - inter.top);
      }
    }
    return area;
  };
  int best_x = clamp_x(cands.front().x);
  int best_y = clamp_y(cands.front().y);
  long best_overlap = -1;
  for (const Cand& c : cands) {
    const int x = clamp_x(c.x);
    const int y = clamp_y(c.y);
    const long ov = overlap_area(x, y);
    if (ov == 0) {
      best_x = x;
      best_y = y;
      best_overlap = 0;
      break;
    }
    if (best_overlap < 0 || ov < best_overlap) {
      best_x = x;
      best_y = y;
      best_overlap = ov;
    }
  }
  SetWindowPos(menu_, nullptr, best_x, best_y, w, h,
               SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
  PaintMenu(nullptr);
}

void PetWindow::ToggleMenuPanel() {
  // Every pack gets the menu: 待机 + 关闭 always there, the rest
  // pill only when the pack has a wait/sleep pose.
  menu_open_ = !menu_open_;
  menu_hover_ = -1;
  menu_press_ = -1;
  menu_kb_ = -1;
  PlaceMenu();
}

void PetWindow::CloseMenuPanel() {
  if (!menu_open_) {
    return;
  }
  menu_open_ = false;
  menu_hover_ = -1;
  menu_press_ = -1;
  menu_kb_ = -1;
  PlaceMenu();
}

void PetWindow::ActivatePanelItem(const PanelItem& item) {
  RunMenuAction(item.index);  // closes the panel itself
}

void PetWindow::HandleMenuKey(UINT vk, bool shift) {
  if (!menu_open_) {
    return;
  }
  if (vk == VK_ESCAPE) {
    CloseMenuPanel();
    return;
  }
  std::vector<PanelItem> items;
  LayoutPanel(&items, nullptr, nullptr);
  if (items.empty()) {
    return;
  }
  const int n = static_cast<int>(items.size());
  int pos = -1;
  for (int i = 0; i < n; ++i) {
    if (items[static_cast<size_t>(i)].index == menu_kb_) {
      pos = i;
      break;
    }
  }
  if (vk == VK_DOWN || (vk == VK_TAB && !shift)) {
    pos = (pos < 0) ? 0 : (pos + 1) % n;
  } else if (vk == VK_UP || (vk == VK_TAB && shift)) {
    pos = (pos < 0) ? n - 1 : (pos + n - 1) % n;
  } else if (vk == VK_RETURN || vk == VK_SPACE) {
    // No cursor yet: Enter/Space must not guess a pill (the hot pill
    // is the current state, not a default action).
    if (pos >= 0) {
      ActivatePanelItem(items[static_cast<size_t>(pos)]);
    }
    return;
  } else {
    return;
  }
  menu_kb_ = items[static_cast<size_t>(pos)].index;
  PaintMenu(nullptr);
}

void PetWindow::PaintMenu(HDC) {
  if (!menu_ || !IsWindowVisible(menu_)) {
    return;
  }
  std::vector<PanelItem> items;
  int pw = 0;
  int ph = 0;
  LayoutPanel(&items, &pw, &ph);
  const FenceStylePreset& st =
      page_bar_preset_ ? *page_bar_preset_ : DefaultFenceStyle();
  const theme_surface::Palette pal = theme_surface::Derive(st);
  // Header = current character name (i18n; unknown packs show their id).
  std::wstring char_name = character_;
  {
    const char* key = nullptr;
    if (character_ == L"hoodie") key = "pet_char_hoodie";
    else if (character_ == L"voyage") key = "pet_char_voyage";
    else if (character_ == L"xianjian") key = "pet_char_xianjian";
    else if (character_ == L"jiaojiao") key = "pet_char_jiaojiao";
    else if (character_ == L"blackcat") key = "pet_char_blackcat";
    else if (character_ == L"philosopher") key = "pet_char_philosopher";
    else if (character_ == L"mech") key = "pet_char_mech";
    else if (character_ == L"gufeng") key = "pet_char_gufeng";
    if (key) {
      char_name = Tr(key);
    }
  }
  const float dpi_s = (current_dpi_ > 0 ? current_dpi_ : 96) / 96.f;
  const float sc = dpi_s * (std::max)(0.85f, (std::min)(1.2f, size_scale_));
  PresentTransparent(menu_, &menu_dib_, [&](Gdiplus::Graphics& g, int, int) {
    // Glass panel in the bubble-cluster language: preset gradient at
    // bubble_alpha, edge hairline, top specular sheen, radius 16.
    {
      const Gdiplus::RectF bg(0.f, 0.f, static_cast<float>(pw),
                              static_cast<float>(ph));
      Gdiplus::GraphicsPath path;
      AddRoundRectPath(path, bg, 16.f * sc);
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, bg.Height),
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.bubble_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.bubble_alpha))));
      Gdiplus::Color stops[3] = {
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.bubble_alpha))),
          CrColor(pal.bg_mid,
                  static_cast<BYTE>(pal.AlphaMid(pal.bubble_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.bubble_alpha)))};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &path);
      // Specular sheen along the top edge, clipped to the panel.
      Gdiplus::Region clip(&path);
      g.SetClip(&clip);
      Gdiplus::LinearGradientBrush sheen(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, 26.f * sc),
          Gdiplus::Color(52, 255, 255, 255), Gdiplus::Color(0, 255, 255, 255));
      g.FillRectangle(&sheen, bg);
      g.ResetClip();
      Gdiplus::Pen pen(ArgbColor(pal.edge), 1.f * sc);
      g.DrawPath(&pen, &path);
    }
    Gdiplus::FontFamily family(L"Microsoft YaHei UI");
    const Gdiplus::FontFamily* face =
        family.IsAvailable() ? &family : Gdiplus::FontFamily::GenericSansSerif();
    Gdiplus::Font header_font(face, 11.f * sc, Gdiplus::FontStyleBold,
                              Gdiplus::UnitPixel);
    Gdiplus::Font pill_font(face, 12.f * sc, Gdiplus::FontStyleBold,
                            Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    // Header: accent dot + character name, left aligned.
    {
      const float pad = kMenuPad * sc;
      const float header_h = kMenuHeaderH * sc;
      const float dot_d = 7.f * sc;
      const float dot_x = pad + 2.f * sc;
      const float dot_y = pad + (header_h - dot_d) * 0.5f;
      Gdiplus::SolidBrush dot(CrColor(pal.accent, 255));
      g.FillEllipse(&dot, dot_x, dot_y, dot_d, dot_d);
      Gdiplus::StringFormat left_fmt;
      left_fmt.SetAlignment(Gdiplus::StringAlignmentNear);
      left_fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      left_fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
      left_fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
      Gdiplus::SolidBrush ink(CrColor(pal.ink, 255));
      g.DrawString(char_name.c_str(), -1, &header_font,
                   Gdiplus::RectF(dot_x + dot_d + 6.f * sc, pad,
                                  static_cast<float>(pw) - dot_x - dot_d -
                                      6.f * sc - pad,
                                  header_h),
                   &left_fmt, &ink);
    }
    for (const auto& item : items) {
      const Gdiplus::RectF r(
          static_cast<float>(item.rc.left), static_cast<float>(item.rc.top),
          static_cast<float>(item.rc.right - item.rc.left),
          static_cast<float>(item.rc.bottom - item.rc.top));
      const bool hover = item.index == menu_hover_;
      const bool pressed = hover && item.index == menu_press_;
      Gdiplus::GraphicsPath chip;
      AddRoundRectPath(chip, r, r.Height * 0.5f);
      if (item.hot) {
        // Selected pill: opaque button_fill gradient (island/bubble
        //口径). The old raw-accent fill at alpha 235→200 washed out
        // over the light bubble surface — white ink bottomed at
        // 3.00:1 (cloud) / 3.71–4.10 (liquid/obsidian) worst-case;
        // opaque button_fill centre is 4.76–6.83 (light lighten
        // 0.04, round 3). Hover/pressed on
        // the hot pill (previously indistinguishable from resting)
        // read as an inner on-accent ring, stronger when pressed.
        const Gdiplus::Color hi = BlendCr(
            pal.button_fill, RGB(255, 255, 255),
            pal.light ? 0.04f : 0.18f, 255);
        const Gdiplus::Color lo =
            BlendCr(pal.button_fill, RGB(0, 0, 0), 0.10f, 255);
        Gdiplus::LinearGradientBrush fill(
            Gdiplus::PointF(r.X, r.Y), Gdiplus::PointF(r.X, r.Y + r.Height),
            hi, lo);
        g.FillPath(&fill, &chip);
        if (hover) {
          Gdiplus::GraphicsPath inner;
          AddRoundRectPath(
              inner,
              Gdiplus::RectF(r.X + 1.5f * sc, r.Y + 1.5f * sc,
                             r.Width - 3.f * sc, r.Height - 3.f * sc),
              (r.Height - 3.f * sc) * 0.5f);
          Gdiplus::Pen inner_rim(
              CrColor(pal.on_accent, pressed ? 255 : 170),
              (pressed ? 1.8f : 1.2f) * sc);
          g.DrawPath(&inner_rim, &inner);
        }
      } else {
        // Muted （关闭） must be weaker than resting: PlateArgb(36)
        // is a floor, so celadon (plate α77) / cloud (α66) muted
        // pills were as strong as — or stronger than — other
        // themes' resting pills. AtMost caps it at 36.
        Gdiplus::SolidBrush fill(
            pressed ? CrColor(pal.accent, 104)
            : hover ? CrColor(pal.accent, 64)
            : item.muted ? ArgbColor(pal.PlateArgbAtMost(36))
                         : ArgbColor(pal.PlateArgb(70)));
        g.FillPath(&fill, &chip);
      }
      Gdiplus::Pen pen(
          item.hot || hover ? CrColor(pal.accent, 220)
                            : ArgbColor(pal.plate_edge),
          (pressed ? 2.0f : item.hot || hover ? 1.5f : 1.0f) * sc);
      g.DrawPath(&pen, &chip);
      Gdiplus::SolidBrush ink(CrColor(
          item.hot ? pal.on_accent
                   : (item.muted && !hover ? pal.muted : pal.ink),
          255));
      g.DrawString(item.label.c_str(), -1, &pill_font, r, &fmt, &ink);
      if (item.index == menu_kb_) {
        // Keyboard cursor: accent ring outside the pill (pad 10 /
        // gap 6 leave room), distinct from hover fill and from the
        // hot pill's inner on-accent ring. Accent on the bubble
        // surface is 3.97:1 worst-case (cloud) — graphic ring ≥3.
        Gdiplus::GraphicsPath ring;
        AddRoundRectPath(
            ring,
            Gdiplus::RectF(r.X - 2.5f * sc, r.Y - 2.5f * sc,
                           r.Width + 5.f * sc, r.Height + 5.f * sc),
            (r.Height + 5.f * sc) * 0.5f);
        Gdiplus::Pen ring_pen(CrColor(pal.accent, 255), 2.f * sc);
        g.DrawPath(&ring_pen, &ring);
      }
    }
  });
}

void PetWindow::RunMenuAction(int index) {
  menu_open_ = false;
  menu_hover_ = -1;
  menu_press_ = -1;
  menu_kb_ = -1;
  PlaceMenu();
  const DWORD now = GetTickCount();
  const bool resting =
      pose_ == L"wait" || pose_ == L"sleep" ||
      (pose_ == L"enter" && !enter_reverse_ &&
       (enter_target_ == L"wait" || enter_target_ == L"sleep"));
  if (index == 0) {
    // 待机： back to idle. From rest this is the wake path (reversed
    // enter segment); from anything else (pet/trash/fall/idle) it
    // cancels the current sequence and reschedules idle.
    last_interact_ms_ = now;
    if (resting) {
      falling_ = false;
      if (pose_ == L"enter") {
        // Still settling into rest — cancel the segment outright
        // instead of reversing a rest pose we never reached.
        enter_done_ = false;
        enter_reverse_ = false;
        enter_target_.clear();
        post_trash_wait_ = false;
        ScheduleIdle(now);
      } else {
        ExitRest(now);
      }
      Say("wake");
    } else if (pose_ == L"enter" && enter_reverse_ &&
               enter_target_ == L"idle") {
      // Already on the way back to idle — let the segment finish.
    } else {
      enter_done_ = false;
      enter_reverse_ = false;
      enter_target_.clear();
      post_trash_wait_ = false;
      ScheduleIdle(now);
    }
    return;
  }
  if (index == 2) {
    // 关闭： hide pet + bubble cluster via App's pet_visible switch
    // (persisted in layout state, same as Settings 启用桌面宠物）.
    // Reopen from Settings or the tray 显示宠物 entry.
    if (on_close_) {
      on_close_();
    } else {
      Hide();
    }
    return;
  }
  // Rest activity: the character's own wait (xianjian: tree sleep).
  // Already resting (or entering rest) — do not re-trigger.
  if (resting) {
    return;
  }
  falling_ = false;
  if (character_ == L"xianjian" && HasPose(L"sleep")) {
    EnterSleep(now);
  } else if (HasPose(L"wait")) {
    EnterWait(now);
  } else if (HasPose(L"sleep")) {
    EnterSleep(now);
  }
}

LRESULT CALLBACK PetWindow::MenuProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  auto* self =
      reinterpret_cast<PetWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = WorkAreaAtPoint(pt);
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    return HTCLIENT;
  }
  if (msg == WM_MOUSEACTIVATE) {
    return MA_NOACTIVATE;
  }
  if (msg == WM_APP + 64) {
    // Keyboard key posted by the App LL hook (vk + shift flag); the
    // NOACTIVATE panel itself never receives WM_KEYDOWN.
    self->HandleMenuKey(static_cast<UINT>(wparam), lparam != 0);
    return 0;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps{};
    BeginPaint(hwnd, &ps);
    EndPaint(hwnd, &ps);
    self->PaintMenu(nullptr);
    return 0;
  }
  if (msg == WM_MOUSEMOVE) {
    const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    std::vector<PanelItem> items;
    self->LayoutPanel(&items, nullptr, nullptr);
    int hover = -1;
    for (const auto& item : items) {
      if (PtInRect(&item.rc, pt)) {
        hover = item.index;
        break;
      }
    }
    // Mouse takes over from the keyboard cursor (island口径).
    const bool kb_cleared = self->menu_kb_ != -1;
    self->menu_kb_ = -1;
    if (hover != self->menu_hover_ || kb_cleared) {
      self->menu_hover_ = hover;
      self->PaintMenu(nullptr);
    }
    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
    TrackMouseEvent(&tme);
    return 0;
  }
  if (msg == WM_MOUSELEAVE) {
    if (self->menu_hover_ != -1) {
      self->menu_hover_ = -1;
      self->PaintMenu(nullptr);
    }
    return 0;
  }
  if (msg == WM_LBUTTONDOWN) {
    if (!self->menu_open_) {
      return 0;
    }
    const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    std::vector<PanelItem> items;
    self->LayoutPanel(&items, nullptr, nullptr);
    self->menu_press_ = -1;
    for (const auto& item : items) {
      if (PtInRect(&item.rc, pt)) {
        self->menu_press_ = item.index;
        self->menu_hover_ = item.index;
        break;
      }
    }
    if (self->menu_press_ >= 0) {
      SetCapture(hwnd);
      self->PaintMenu(nullptr);
    }
    return 0;
  }
  if (msg == WM_CAPTURECHANGED) {
    if (self->menu_press_ >= 0) {
      self->menu_press_ = -1;
      self->PaintMenu(nullptr);
    }
    return 0;
  }
  if (msg == WM_LBUTTONUP) {
    if (!self->menu_open_) {
      return 0;
    }
    // Activate only the pill the press started on (dragging off
    // cancels, matching the press visual); previously any up over
    // a pill fired it even if the press began outside the panel.
    const int pressed = self->menu_press_;
    self->menu_press_ = -1;
    if (GetCapture() == hwnd) {
      ReleaseCapture();
    }
    const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    std::vector<PanelItem> items;
    self->LayoutPanel(&items, nullptr, nullptr);
    for (const auto& item : items) {
      if (item.index == pressed && PtInRect(&item.rc, pt)) {
        self->ActivatePanelItem(item);
        return 0;
      }
    }
    if (pressed >= 0) {
      self->PaintMenu(nullptr);
    }
    return 0;
  }
  if (msg == WM_DESTROY) {
    self->menu_ = nullptr;
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void PetWindow::EnsureDropTarget() {
  if (!hwnd_ || drop_target_) {
    return;
  }
  drop_target_ =
      new PathDropTarget([this](const std::vector<std::wstring>& paths,
                                DWORD proposed) -> DWORD {
        auto has_pose = [&](const wchar_t* name) {
          return std::find(pose_names_.begin(), pose_names_.end(), name) !=
                 pose_names_.end();
        };
        falling_ = false;
        drop_hover_ = false;
        bool ok = false;
        if (on_trash_) {
          ok = on_trash_(paths);
        }
        if (ok) {
          Say("trash");
          if (has_pose(L"trash")) {
            SetPose(L"trash");
            trash_prop_start_s_ = anim_time_s_;
            // P5: one-shot crumple → hold last cel, then back to idle/wait.
            const bool voyage = _wcsicmp(character_.c_str(), L"voyage") == 0;
            int cels = static_cast<int>(frames_.size());
            const bool dense = cels >= 12;
            int played = cels;
            if (!dense && !voyage && cels >= 10) {
              played = cels - 2;  // legacy Python hoodie pack skips last 2 cels
            }
            const int interval = FrameIntervalMs(L"trash");
            // v3 packs: the prop launches when the throw/slash lands in
            // the character's own timeline (folding/crumpling is slow),
            // and the state must outlast the prop's flight. Launch times
            // and trajectories are per character (TrashPropSpecFor,
            // anchored to the release cel at 60ms/cel — 2026-12-11
            // audit re-anchored hoodie cel38 / xianjian cel14 /
            // philosopher cel39; jiaojiao cel40 after its duplicate
            // cel was removed from the pack).
            const TrashPropSpec spec = TrashPropSpecFor(character_, dense);
            trash_launch_s_ = spec.launch_s;
            DWORD dur = static_cast<DWORD>(played * interval) +
                        (dense ? (voyage ? 1100 : 400) : (voyage ? 400 : 0));
            // State must outlast launch + flight (+50ms settle); for
            // voyage that floor is launch+1.0s (flight 0.95s), and the
            // cel41→36 reflect settle plays inside it. Xianjian's
            // sparkle burst runs 1.2s past the slash.
            const float prop_flight_s =
                (character_ == L"xianjian") ? 1.25f : spec.flight_s + 0.05f;
            const DWORD min_prop_dur =
                static_cast<DWORD>((trash_launch_s_ + prop_flight_s) * 1000.f);
            if (dur < min_prop_dur) {
              dur = min_prop_dur;
            }
            if (dur < 1200) {
              dur = 1200;
            }
            last_interact_ms_ = GetTickCount();
            state_until_ms_ = GetTickCount() + dur;
          } else if (has_pose(L"idle")) {
            SetPose(L"idle");
          }
        }
        // AIGC START
        return ok ? proposed : DROPEFFECT_NONE;
        // AIGC END
      });
  // AIGC START
  drop_target_->SetFileDropSemantics(FileDropSemantics::PreferMove);
  // AIGC END
  // Live drop feedback, same channel fences use for their insert bar:
  // an accepted file drag over the pet stamps a ground ring (the drop
  // deletes to the Recycle Bin — that must read before release, not
  // only from the OLE cursor). DragOver fires per mouse move; only
  // the enter/leave transitions repaint.
  drop_target_->SetDragOverFn([this](POINTL, bool active) {
    if (drop_hover_ == active) {
      return;
    }
    drop_hover_ = active;
    present_dirty_ = true;
    Present();
  });
  if (!RegisterPathDropTarget(hwnd_, drop_target_)) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
}

void PetWindow::ReleasePresentBuffer() {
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
  present_buf_w_ = 0;
  present_buf_h_ = 0;
  present_content_valid_ = false;
  present_frame_i_ = -1;
  present_facing_ = 0;
  present_anim_time_s_ = -1.f;
}

bool PetWindow::EnsureDecodedCel(size_t idx) {
  if (idx >= frames_pargb_.size()) {
    return false;
  }
  if (!frames_pargb_[idx].empty()) {
    return true;
  }
  if (idx >= active_pose_files_.size() || active_pose_files_[idx].empty()) {
    return false;
  }
  // Bad-cel mark (AUDIT7 F3): a deterministically failing cel is not
  // retried until its file changes (mtime/size fingerprint) or the
  // pose changes. Without this, Predecode re-attempted (and
  // re-logged) the same corrupt file on every scan wrap forever.
  auto file_stamp = [this, idx]() -> uint64_t {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(active_pose_files_[idx].c_str(),
                              GetFileExInfoStandard, &fad)) {
      return 0;
    }
    const uint64_t mtime =
        (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
        fad.ftLastWriteTime.dwLowDateTime;
    const uint64_t size =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    return mtime ^ (size * 2654435761ull);
  };
  if (cel_failed_.size() != frames_pargb_.size()) {
    cel_failed_.assign(frames_pargb_.size(), 0);
    cel_failed_stamp_.assign(frames_pargb_.size(), 0);
    cel_failed_count_ = 0;
  }
  if (cel_failed_[idx]) {
    if (file_stamp() == cel_failed_stamp_[idx]) {
      return false;
    }
    cel_failed_[idx] = 0;  // file changed on disk: retry below
    --cel_failed_count_;
  }
  auto mark_failed = [this, idx, &file_stamp]() {
    if (!cel_failed_[idx]) {
      cel_failed_[idx] = 1;
      cel_failed_stamp_[idx] = file_stamp();
      ++cel_failed_count_;
    }
    return false;
  };
  // Validate before decode (AUDIT3: no size limits at all — GDI+
  // allocated the full source bitmap, then bad_alloc terminated the
  // process). PNG dimensions come from the header; the file-size cap
  // applies to every format.
  const ImageProbe probe = ProbeImageFile(active_pose_files_[idx]);
  if (!SourceProbeOk(probe)) {
    LogLine(L"[pet] cel rejected (oversize %dx%d) %s", probe.w, probe.h,
            active_pose_files_[idx].c_str());
    return mark_failed();
  }
  EnsureGdiplus();
  Gdiplus::Bitmap src(active_pose_files_[idx].c_str());
  if (src.GetLastStatus() != Gdiplus::Ok) {
    LogLine(L"[pet] cel decode failed %s", active_pose_files_[idx].c_str());
    return mark_failed();
  }
  int w = static_cast<int>(src.GetWidth());
  int h = static_cast<int>(src.GetHeight());
  if (!petguard::SourceImageOk(w, h, probe.file_bytes)) {
    LogLine(L"[pet] cel rejected (dims %dx%d) %s", w, h,
            active_pose_files_[idx].c_str());
    return mark_failed();
  }
  if (!IsPixelArtCharacter(character_)) {
    // Per-character constant factor: every pose of this character scales
    // by 220 / idle canvas height, so pose switches keep the figure at
    // one screen size (idle maps to exactly 220 tall, unchanged). This
    // replaces the per-pose height cap whose canvas-height dependence —
    // and the xianjian sleep/enter 285 exception — made figures drift
    // (enter +29%, sleep head 1.7x, voyage fall factor 0.811). The
    // factor is clamped at load and the canvas is clamped here, so a
    // tiny idle or a huge pose degrades in size, never in memory.
    const int legacy_max_h =
        (character_ == L"xianjian" &&
         (pose_ == L"sleep" || pose_ == L"lie" || pose_ == L"enter"))
            ? 285
            : 220;
    petguard::ComputeCanvasDims(w, h, char_scale_factor_, legacy_max_h, &w,
                                &h);
  } else {
    petguard::ClampCanvasDims(&w, &h, petguard::kMaxCanvasDim,
                              petguard::kMaxCanvasPixels);
  }
  // The pose canvas freezes at the first decoded cel (sprite_w_/sprite_h_);
  // every later cel is letterboxed into it at its own aspect-correct size
  // (bottom-centre, shrink-only). The old code overwrote w/h with the
  // frozen canvas and stretched the cel to fill it, so a mixed-canvas pack
  // deformed frame by frame. Canvas padding differences between frames
  // are not figure-size differences — never upscale a smaller cel to fill.
  const int canvas_w = sprite_w_ > 0 ? sprite_w_ : w;
  const int canvas_h = sprite_h_ > 0 ? sprite_h_ : h;
  const RECT fit =
      FitContainBottomCenter(w, h, canvas_w, canvas_h, /*allow_upscale=*/false);
  Gdiplus::Bitmap scaled(canvas_w, canvas_h, PixelFormat32bppPARGB);
  if (scaled.GetLastStatus() != Gdiplus::Ok) {
    return false;  // allocation-class failure: retry next time
  }
  {
    Gdiplus::Graphics g(&scaled);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    const bool pixel = IsPixelArtCharacter(character_);
    g.SetInterpolationMode(pixel ? Gdiplus::InterpolationModeNearestNeighbor
                                 : Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(pixel ? Gdiplus::PixelOffsetModeNone
                               : Gdiplus::PixelOffsetModeHalf);
    g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
    g.DrawImage(&src, static_cast<int>(fit.left), static_cast<int>(fit.top),
                static_cast<int>(fit.right - fit.left),
                static_cast<int>(fit.bottom - fit.top));
  }  // destroy Graphics before LockBits
  std::vector<BYTE> pargb;
  if (!ExtractPargb(scaled, canvas_w, canvas_h, &pargb, nullptr)) {
    return false;  // allocation-class failure: retry next time
  }
  try {
    frames_pargb_[idx] = std::move(pargb);
  } catch (const std::bad_alloc&) {
    return false;
  }
  ++decoded_cel_count_;
  if (sprite_w_ <= 0 || sprite_h_ <= 0) {
    sprite_w_ = canvas_w;
    sprite_h_ = canvas_h;
    if (pose_ == L"idle") {
      base_sprite_h_ = canvas_h;
    }
    // Backstop for packs whose scan-time estimate was unknown (non-PNG
    // first cel) or wrong (mixed canvas): if the frozen canvas makes
    // the whole pose exceed the per-pose byte cap, trim the tail now
    // instead of decoding into unbounded memory.
    const size_t cel_bytes = petguard::CelPargbBytes(canvas_w, canvas_h);
    if (cel_bytes > 0 &&
        frames_pargb_.size() * cel_bytes > petguard::kMaxPosePargbBytes) {
      const size_t allowed = (std::max)(
          size_t{1}, petguard::kMaxPosePargbBytes / cel_bytes);
      if (allowed < frames_pargb_.size()) {
        LogLine(L"[pet] pose trimmed to byte cap pose=%s frames=%zu->%zu",
                pose_.c_str(), frames_pargb_.size(), allowed);
        frames_pargb_.resize(allowed);
        frames_.resize(allowed);
        if (cel_failed_.size() > allowed) {
          cel_failed_.resize(allowed);
          cel_failed_stamp_.resize(allowed);
          cel_failed_count_ = 0;
          for (char f : cel_failed_) {
            if (f) ++cel_failed_count_;
          }
        }
        if (active_pose_files_.size() > allowed) {
          active_pose_files_.resize(allowed);
        }
        if (frames_pargb_flip_.size() > allowed) {
          frames_pargb_flip_.resize(allowed);
        }
        if (scaled_cels_.size() > allowed) {
          scaled_cels_.resize(allowed);
          scaled_alias_.resize(allowed);
        }
        if (frame_i_ >= static_cast<int>(allowed)) {
          frame_i_ = static_cast<int>(allowed) - 1;
          frame_pos_ = static_cast<float>(frame_i_);
        }
      }
    }
  }
  // Decoded pargb counts against the shared budget; cached packs
  // yield (scaled first) before the current pose grows unbounded.
  EnforceMemoryBudget();
  return true;
}

void PetWindow::PredecodeNextCels(int budget_ms) {
  const size_t n = frames_pargb_.size();
  if (budget_ms <= 0 || n == 0) {
    return;
  }
  // Scaled warming applies only to dense packs (breathing scale is
  // pinned at 1000 there, so ScaledW/H is the size Present will ask
  // for) with a non-alias scaled cache already established by Present.
  // It spreads the bicubic re-scale of budget-stripped/evicted scaled
  // cels ahead of the playhead instead of paying it on the frame the
  // cel first shows.
  const bool warm_scaled =
      n >= 12 && scaled_buf_w_ == ScaledW() && scaled_buf_h_ == ScaledH() &&
      scaled_cels_.size() == n &&
      !(scaled_buf_w_ == sprite_w_ && scaled_buf_h_ == sprite_h_);
  if (decoded_cel_count_ + cel_failed_count_ >= n && !warm_scaled) {
    return;  // every cel is decoded or marked bad (AUDIT7 F3)
  }
  if (decoded_cel_count_ < n && active_pose_files_.empty()) {
    return;
  }
  // Time budget (audit #22): decode upcoming cels until ~budget_ms of
  // UI-thread time is spent, measured with QPC between cels. A single
  // cel decode+scale is indivisible (2-8ms), so the first cel always
  // runs and can overshoot — the budget caps the *additional* cels a
  // tick stacks on top, and cheap cels now warm several-per-tick
  // instead of one, so the pack gets ahead of playback sooner.
  // Order: imminent cels first (frame_i_+1 forward, wrapping) — the
  // crossfade partner and the next displayed cel are what Present
  // would otherwise decode synchronously. Scanning past already-warm
  // slots is a pointer check per cel (n <= ~96), so no cursor hint.
  static const LONGLONG qpf = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  LARGE_INTEGER start{};
  QueryPerformanceCounter(&start);
  const size_t first =
      n == 0 ? 0
             : (static_cast<size_t>((std::max)(0, frame_i_)) + 1) % n;
  const size_t scan_from = first;
  for (size_t step = 0; step < n; ++step) {
    const size_t idx = (scan_from + step) % n;
    const bool need_decode =
        frames_pargb_[idx].empty() &&
        !(idx < cel_failed_.size() && cel_failed_[idx]);
    const bool need_scaled =
        warm_scaled && scaled_cels_[idx].empty() &&
        (idx >= scaled_alias_.size() || !scaled_alias_[idx]);
    if (!need_decode && !need_scaled) {
      continue;
    }
    if (step > 0 && qpf > 0) {
      LARGE_INTEGER now_qpc{};
      QueryPerformanceCounter(&now_qpc);
      const double spent_ms =
          static_cast<double>(now_qpc.QuadPart - start.QuadPart) * 1000.0 /
          static_cast<double>(qpf);
      if (spent_ms >= budget_ms) {
        break;
      }
    }
    if (need_decode && !EnsureDecodedCel(idx)) {
      // Undecodable cel: EnsureDecodedCel marks deterministic
      // failures (AUDIT7 F3) and the scan skips marked slots, so one
      // bad file cannot eat every tick's budget retrying. It is
      // retried when the file changes or the pose is re-entered.
      predecode_cursor_ = (idx + 1) % n;
      continue;
    }
    if (need_scaled && !frames_pargb_[idx].empty()) {
      GetScaledCelPtr(static_cast<int>(idx), scaled_buf_w_, scaled_buf_h_);
    }
    predecode_cursor_ = (idx + 1) % n;
  }
}

void PetWindow::EnsureFlippedPargbCel(size_t idx) {
  if (idx >= frames_pargb_.size()) {
    return;
  }
  if (!EnsureDecodedCel(idx)) {
    return;
  }
  if (frames_pargb_flip_.size() != frames_pargb_.size()) {
    frames_pargb_flip_.assign(frames_pargb_.size(), {});
  }
  if (!frames_pargb_flip_[idx].empty()) {
    return;
  }
  const auto& src = frames_pargb_[idx];
  const int bw = sprite_w_;
  const int bh = sprite_h_;
  if (bw <= 0 || bh <= 0 ||
      src.size() < petguard::CelPargbBytes(bw, bh)) {
    return;
  }
  std::vector<BYTE> dst;
  try {
    dst.resize(src.size());
  } catch (const std::bad_alloc&) {
    return;
  }
  for (int y = 0; y < bh; ++y) {
    const BYTE* row = src.data() + static_cast<size_t>(y) * bw * 4;
    BYTE* out = dst.data() + static_cast<size_t>(y) * bw * 4;
    for (int x = 0; x < bw; ++x) {
      const BYTE* p = row + (bw - 1 - x) * 4;
      BYTE* q = out + x * 4;
      q[0] = p[0];
      q[1] = p[1];
      q[2] = p[2];
      q[3] = p[3];
    }
  }
  frames_pargb_flip_[idx] = std::move(dst);
  EnforceMemoryBudget();
}

void PetWindow::ReleaseScaledCels() {
  scaled_cels_.clear();
  scaled_alias_.clear();
  scaled_buf_w_ = 0;
  scaled_buf_h_ = 0;
  scaled_facing_ = 0;
  scaled_gen_ = -1;
}

const std::vector<BYTE>* PetWindow::ScaledAliasSource(
    int idx, int scaled_facing) const {
  if (idx < 0) {
    return nullptr;
  }
  const size_t i = static_cast<size_t>(idx);
  // Same source selection EnsureScaledCel copies from: the flip cel
  // when built facing left (it is built before the alias is set), the
  // pargb cel otherwise.
  if (scaled_facing < 0 && i < frames_pargb_flip_.size() &&
      !frames_pargb_flip_[i].empty()) {
    return &frames_pargb_flip_[i];
  }
  if (i < frames_pargb_.size() && !frames_pargb_[i].empty()) {
    return &frames_pargb_[i];
  }
  return nullptr;
}

bool PetWindow::EnsureScaledCel(int idx, int w, int h,
                                 std::vector<BYTE>* out, bool* out_alias) {
  if (!out || !out_alias || idx < 0 ||
      idx >= static_cast<int>(frames_pargb_.size())) {
    return false;
  }
  *out_alias = false;
  if (!EnsureDecodedCel(static_cast<size_t>(idx))) {
    return false;
  }
  const int bw = sprite_w_;
  const int bh = sprite_h_;
  const BYTE* pargb = frames_pargb_[static_cast<size_t>(idx)].data();
  if (facing_ < 0) {
    EnsureFlippedPargbCel(static_cast<size_t>(idx));
    if (static_cast<size_t>(idx) < frames_pargb_flip_.size() &&
        !frames_pargb_flip_[static_cast<size_t>(idx)].empty()) {
      pargb = frames_pargb_flip_[static_cast<size_t>(idx)].data();
    }
  }
  if (bw <= 0 || bh <= 0 ||
      frames_pargb_[static_cast<size_t>(idx)].size() <
          petguard::CelPargbBytes(bw, bh) ||
      static_cast<int64_t>(w) * h > petguard::kMaxExtractPixels) {
    return false;
  }
  if (bw == w && bh == h) {
    // Display size == sprite canvas (100% DPI, size_scale 1): the
    // scaled cel would be a byte-identical full-frame copy of the
    // pargb/flip cel. Alias it instead — leave the slot empty and let
    // GetScaledCelPtr hand out the source cel. Nothing is owned by
    // the alias, so releasing/evicting the scaled cache cannot
    // double-free, and pose-cache byte accounting (which sums slot
    // sizes) counts the shared buffer once.
    out->clear();
    out->shrink_to_fit();
    *out_alias = true;
    return true;
  }
  // One GDI+ bicubic scale per (cel, display size) — cached per cel index so
  // 15fps loops never re-run GDI+ bicubic after the first pass. The display
  // rect normally derives from the sprite size, but its 24px floor and
  // per-dimension rounding can skew the aspect — fit, never stretch.
  const RECT fit = FitContainBottomCenter(bw, bh, w, h);
  EnsureGdiplus();
  Gdiplus::Bitmap src(bw, bh, bw * 4, PixelFormat32bppPARGB,
                      const_cast<BYTE*>(pargb));
  if (src.GetLastStatus() != Gdiplus::Ok) {
    return false;
  }
  Gdiplus::Bitmap scaled(w, h, PixelFormat32bppPARGB);
  if (scaled.GetLastStatus() != Gdiplus::Ok) {
    return false;
  }
  {
    Gdiplus::Graphics g(&scaled);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    const bool pixel = IsPixelArtCharacter(character_);
    g.SetInterpolationMode(pixel ? Gdiplus::InterpolationModeNearestNeighbor
                                 : Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(pixel ? Gdiplus::PixelOffsetModeNone
                               : Gdiplus::PixelOffsetModeHalf);
    g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
    g.DrawImage(&src, static_cast<int>(fit.left), static_cast<int>(fit.top),
                static_cast<int>(fit.right - fit.left),
                static_cast<int>(fit.bottom - fit.top));
  }  // destroy Graphics before LockBits (GDI+ refuses while it is alive)
  return ExtractPargb(scaled, w, h, out, nullptr);
}

const std::vector<BYTE>* PetWindow::GetScaledCelPtr(int idx, int w, int h) {
  if (idx < 0 || idx >= static_cast<int>(frames_pargb_.size()) || w <= 0 ||
      h <= 0) {
    return nullptr;
  }
  if (scaled_gen_ != mask_gen_counter_ || scaled_buf_w_ != w ||
      scaled_buf_h_ != h || scaled_facing_ != facing_ ||
      scaled_cels_.size() != frames_pargb_.size() ||
      scaled_alias_.size() != scaled_cels_.size()) {
    scaled_cels_.assign(frames_pargb_.size(), {});
    scaled_alias_.assign(frames_pargb_.size(), 0);
    scaled_buf_w_ = w;
    scaled_buf_h_ = h;
    scaled_facing_ = facing_;
    scaled_gen_ = mask_gen_counter_;
  }
  const size_t i = static_cast<size_t>(idx);
  if (scaled_alias_[i]) {
    // Aliased slot: hand out the shared pargb/flip cel. Its lifetime
    // matches the old scaled slot's — both are dropped together on
    // pose/size/facing change, and callers use the pointer within
    // the current Present.
    return ScaledAliasSource(idx, scaled_facing_);
  }
  auto& slot = scaled_cels_[i];
  if (slot.empty()) {
    bool alias = false;
    if (!EnsureScaledCel(idx, w, h, &slot, &alias)) {
      return nullptr;
    }
    if (alias) {
      scaled_alias_[i] = 1;
      return ScaledAliasSource(idx, scaled_facing_);
    }
    // Tier cap on resident scaled cels of the current pose: at 150%
    // DPI a 66-cel pose would otherwise hold ~40MiB of display-size
    // copies on top of its pargb. Evict farthest-from-playhead cels
    // (rebuilt/pre-warmed on demand); the displayed cel, crossfade
    // partner and the just-built cel are protected.
    if (sprite_w_ > 0 && sprite_h_ > 0) {
      const double display_scale =
          (std::max)(static_cast<double>(w) / sprite_w_,
                     static_cast<double>(h) / sprite_h_);
      const petguard::ScaledTier tier =
          petguard::ScaledTierFor(display_scale);
      if (tier.tier > 0) {
        const int next_i = CrossfadeActive() ? CrossfadeNextIndex() : -1;
        while (PosePackBytes(scaled_cels_) > tier.current_scaled_budget) {
          int victim = -1;
          int victim_dist = -1;
          for (size_t k = 0; k < scaled_cels_.size(); ++k) {
            if (scaled_cels_[k].empty()) continue;
            const int kidx = static_cast<int>(k);
            if (kidx == idx || kidx == frame_i_ || kidx == next_i) continue;
            const int dist =
                kidx > frame_i_ ? kidx - frame_i_ : frame_i_ - kidx;
            if (dist > victim_dist) {
              victim_dist = dist;
              victim = kidx;
            }
          }
          if (victim < 0) break;
          scaled_cels_[static_cast<size_t>(victim)].clear();
          scaled_cels_[static_cast<size_t>(victim)].shrink_to_fit();
          if (static_cast<size_t>(victim) < scaled_alias_.size()) {
            scaled_alias_[static_cast<size_t>(victim)] = 0;
          }
        }
      }
    }
    EnforceMemoryBudget(idx);
  }
  return &slot;
}

float PetWindow::PoseTransFrac() const {
  if (!trans_active_) {
    return 0.f;
  }
  // 150ms dissolve window; Present/Tick treat >=1 as finished.
  return (anim_time_s_ - trans_start_s_) / 0.15f;
}

bool PetWindow::EnsureTransCel(int w, int h) {
  if (trans_src_pargb_.empty() || trans_src_w_ <= 0 || trans_src_h_ <= 0) {
    return false;
  }
  if (!trans_scaled_.empty() && trans_scaled_w_ == w && trans_scaled_h_ == h) {
    return true;
  }
  // One GDI+ scale of the captured outgoing cel per display size (the
  // source is already premultiplied PARGB at the old pose's display size).
  // Fit bottom-centre into the incoming pose's rect, shrink-only: stretching
  // the ghost to fill a differently-shaped rect deformed it for the whole
  // dissolve (blackcat idle->pet +29.6% wide), and upscaling it to fill a
  // larger rect would make it jump size the moment the dissolve starts.
  RECT fit = FitContainBottomCenter(trans_src_w_, trans_src_h_, w, h,
                                    /*allow_upscale=*/false);
  if (trans_anchor_valid_ && ScaledW() > 0) {
    // Seam compensation moved the window so the incoming centroid
    // lands on trans_anchor_cx_; shift the ghost by the same logic
    // so it stays where the outgoing figure actually was on screen
    // instead of jumping with the window. Desired ghost centroid in
    // this buffer's coordinates (breath-scaled w vs ScaledW()).
    const float fit_w = static_cast<float>(fit.right - fit.left);
    const float ghost_cx =
        fit.left + trans_src_cx_ * fit_w / trans_src_w_;
    const float want_cx =
        (trans_anchor_cx_ - pos_x_) * w / ScaledW();
    float shift = want_cx - ghost_cx;
    shift = (std::max)(-w / 2.f, (std::min)(w / 2.f, shift));
    fit.left += static_cast<LONG>(std::lround(shift));
    fit.right += static_cast<LONG>(std::lround(shift));
  }
  EnsureGdiplus();
  Gdiplus::Bitmap src(trans_src_w_, trans_src_h_, trans_src_w_ * 4,
                      PixelFormat32bppPARGB, trans_src_pargb_.data());
  if (src.GetLastStatus() != Gdiplus::Ok) {
    return false;
  }
  Gdiplus::Bitmap scaled(w, h, PixelFormat32bppPARGB);
  if (scaled.GetLastStatus() != Gdiplus::Ok) {
    return false;
  }
  {
    Gdiplus::Graphics g(&scaled);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
    g.DrawImage(&src, static_cast<int>(fit.left), static_cast<int>(fit.top),
                static_cast<int>(fit.right - fit.left),
                static_cast<int>(fit.bottom - fit.top));
  }  // destroy Graphics before LockBits
  std::vector<BYTE> out;
  std::vector<BYTE> alpha;
  if (!ExtractPargb(scaled, w, h, &out, &alpha)) {
    return false;
  }
  trans_scaled_ = std::move(out);
  trans_scaled_w_ = w;
  trans_scaled_h_ = h;
  return true;
}

bool PetWindow::EnsurePresentBuffer(int w, int h) {
  if (w <= 0 || h <= 0) {
    return false;
  }
  if (present_dc_ && present_dib_ && present_bits_ && present_buf_w_ == w &&
      present_buf_h_ == h) {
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
  HBITMAP dib =
      CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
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
  present_buf_w_ = w;
  present_buf_h_ = h;
  return true;
}

void PetWindow::Destroy() {
  if (buoy_) {
    DestroyWindow(buoy_);
    buoy_ = nullptr;
  }
  if (menu_) {
    DestroyWindow(menu_);
    menu_ = nullptr;
  }
  if (pages_) {
    DestroyWindow(pages_);
    pages_ = nullptr;
  }
  if (hwnd_) {
    if (drop_target_) {
      RevokePathDropTarget(hwnd_);
      drop_target_->Release();
      drop_target_ = nullptr;
    }
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  if (drop_target_) {
    drop_target_->Release();
    drop_target_ = nullptr;
  }
  if (sprite_) {
    DeleteObject(sprite_);
    sprite_ = nullptr;
  }
  if (mask_rgn_) {
    DeleteObject(mask_rgn_);
    mask_rgn_ = nullptr;
  }
  InvalidatePoseCache();
  ClearFrames();
  ReleasePresentBuffer();
  pages_dib_.Release();
  menu_dib_.Release();
  ReleasePageResources();
}

void PetWindow::Show() {
  if (!hwnd_) {
    return;
  }
  const bool was = IsWindowVisible(hwnd_) != FALSE;
  if (!was) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();
  // SoftSeat/Raise wipe UpdateLayeredWindow pixels even when already mapped —
  // always re-blit (fence Show does the same; skipping left a blank pet).
  Present();
  // Buoy (走/爬/落) is superseded by the ⋯ action menu, matching Python.
  if (pages_) {
    PlacePages();
    if (IsWindowVisible(pages_)) {
      if (!AttachOverlayToDesktop(pages_, true)) {
        ForceAttachOverlayToDesktop(pages_, true);
      }
      // SoftSeat/Raise can wipe the ULW surface (see Present above):
      // re-blit the dock at its current rect after seating.
      PaintPages(nullptr);
    }
  }
  if (menu_) {
    PlaceMenu();
    if (IsWindowVisible(menu_)) {
      if (!AttachOverlayToDesktop(menu_, true)) {
        ForceAttachOverlayToDesktop(menu_, true);
      }
    }
  }
}

void PetWindow::Hide() {
  drop_hover_ = false;
  menu_open_ = false;
  menu_kb_ = -1;
  if (hwnd_) {
    ShowWindow(hwnd_, SW_HIDE);
  }
  if (buoy_) {
    ShowWindow(buoy_, SW_HIDE);
  }
  if (pages_) {
    HidePages();
  }
  if (menu_) {
    ShowWindow(menu_, SW_HIDE);
  }
}

void PetWindow::SetVisible(bool on) {
  if (on) {
    Show();
  } else {
    Hide();
  }
}

void PetWindow::AttachToDesktopLayer() {
  if (!hwnd_) {
    return;
  }
  if (!AttachOverlayToDesktop(hwnd_, true)) {
    ForceAttachOverlayToDesktop(hwnd_, true);
  }
  RaiseOverlayInDesktopBand(hwnd_);
  if (pages_) {
    const bool show_pages =
        show_page_bubbles_ && !chrome_.empty() && !dragging_ &&
        IsWindowVisible(hwnd_) != FALSE;
    if (!AttachOverlayToDesktop(pages_, show_pages)) {
      ForceAttachOverlayToDesktop(pages_, show_pages);
    }
    if (show_pages) {
      RaiseOverlayInDesktopBand(pages_);
      if (IsWindowVisible(pages_)) {
        PaintPages(nullptr);  // seating may have wiped the ULW surface
      }
    } else {
      // Attach hides the dock on this path (dragging / bubbles off /
      // pet hidden) without going through PlacePages/HidePages — the
      // 16ms anim timer must not keep firing into a hidden window.
      StopDockAnimTimer();
    }
  }
  if (menu_) {
    const bool show_menu = IsWindowVisible(menu_) != FALSE;
    if (!AttachOverlayToDesktop(menu_, show_menu)) {
      ForceAttachOverlayToDesktop(menu_, show_menu);
    }
    if (show_menu) {
      RaiseOverlayInDesktopBand(menu_);
    }
  }
}

void PetWindow::RefreshLayer() {
  if (!hwnd_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
    return;
  }
  // ULW pptDst + Scaled size in Present() reseats without SetWindowPos wipe.
  Present();
  // SoftSeat/Raise 引发 SWP_FRAMECHANGED 也会清空附属分页气泡与菜单的 ULW 表面。
  if (pages_ && IsWindowVisible(pages_)) {
    PaintPages(nullptr);
  }
  if (menu_ && IsWindowVisible(menu_)) {
    PaintMenu(nullptr);
  }
}

void PetWindow::BeginDragFloat() {
  if (!hwnd_) {
    return;
  }
  // Clear hit-region for the drag so GetWindowRect stays full sprite size.
  // No SetWindowPos — ULW pptDst+SIZE in Present reseats without wiping.
  SetWindowRgn(hwnd_, nullptr, FALSE);
  if (mask_rgn_) {
    DeleteObject(mask_rgn_);
    mask_rgn_ = nullptr;
  }
  Present();
}

void PetWindow::EndDragFloat() {
  if (!hwnd_) {
    return;
  }
  if (!IsAttachedToDesktop(hwnd_)) {
    AttachToDesktopLayer();
  }
  Present();
  present_dirty_ = true;
}

void PetWindow::SampleCelJitter(bool frame_changed) {
  // Instrumentation only (audit #23): how long did the outgoing cel
  // actually stay on screen vs its nominal interval? The pet tick is
  // a plain WM_TIMER (no timeBeginPeriod), so a 66ms cel can display
  // for ~94ms when the timer quantum slips; this measures that on
  // real machines before anyone changes scheduling. QPC, not
  // GetTickCount — the latter's ~15.6ms granularity would quantize
  // the very jitter being measured.
  if (!frame_changed) {
    return;
  }
  static const LONGLONG qpf = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  if (qpf <= 0) {
    return;
  }
  LARGE_INTEGER qpc{};
  QueryPerformanceCounter(&qpc);
  const DWORD now_ms = GetTickCount();
  if (jitter_window_start_ms_ == 0) {
    jitter_window_start_ms_ = now_ms;
  }
  if (jitter_last_cel_qpc_ > 0 && jitter_pose_ == pose_) {
    const double shown_ms =
        static_cast<double>(qpc.QuadPart - jitter_last_cel_qpc_) * 1000.0 /
        static_cast<double>(qpf);
    // fall advances at a hard-coded 52ms/cel in AdvanceFrames;
    // FrameIntervalMs returns -1 for it.
    const int nominal = pose_ == L"fall" ? 52 : FrameIntervalMs(pose_);
    // Exclude hidden/game-suspended gaps and one-shot holds: a cel
    // shown >1s was not timer jitter, it was not being ticked.
    if (nominal > 0 && shown_ms > 0.0 && shown_ms < 1000.0) {
      const double dev = shown_ms - nominal;
      ++jitter_n_;
      jitter_nominal_ms_ = nominal;
      jitter_sum_ms_ += shown_ms;
      jitter_sum_abs_dev_ms_ += dev < 0.0 ? -dev : dev;
      const double abs_dev = dev < 0.0 ? -dev : dev;
      if (abs_dev > jitter_max_abs_dev_ms_) {
        jitter_max_abs_dev_ms_ = abs_dev;
      }
      if (shown_ms > nominal * 1.5) {
        ++jitter_late_;
      }
    }
  }
  jitter_last_cel_qpc_ = qpc.QuadPart;
  jitter_pose_ = pose_;
  // Throttled summary: at most one line per 30s, and only with a
  // meaningful sample count; a sparse window is dropped silently
  // after 60s so stale samples never mix into a later summary.
  const DWORD window_ms = now_ms - jitter_window_start_ms_;
  if (window_ms >= 30000 && jitter_n_ >= 30) {
    LogLineA("[pet] cel jitter n=%d nominal=%dms mean=%.1fms "
             "mean_abs_dev=%.1fms max_abs_dev=%.1fms late_gt_1.5x=%d "
             "(window %lus, pose at flush=%s)",
             jitter_n_, jitter_nominal_ms_,
             jitter_sum_ms_ / jitter_n_,
             jitter_sum_abs_dev_ms_ / jitter_n_, jitter_max_abs_dev_ms_,
             jitter_late_, static_cast<unsigned long>(window_ms / 1000),
             NarrowUtf8(pose_).c_str());
    jitter_n_ = 0;
    jitter_late_ = 0;
    jitter_sum_ms_ = 0.0;
    jitter_sum_abs_dev_ms_ = 0.0;
    jitter_max_abs_dev_ms_ = 0.0;
    jitter_window_start_ms_ = now_ms;
  } else if (window_ms >= 60000) {
    jitter_n_ = 0;
    jitter_late_ = 0;
    jitter_sum_ms_ = 0.0;
    jitter_sum_abs_dev_ms_ = 0.0;
    jitter_max_abs_dev_ms_ = 0.0;
    jitter_window_start_ms_ = now_ms;
  }
}

bool PetWindow::SampleOcclusion() const {
  // Internal kill switch (AUDIT7 F3): DESKTIDY_PET_OCCLUSION=0
  // reverts to the old IsAppsForegroundQuiet proxy without a rebuild,
  // in case the Z-walk misjudges some desktop configuration.
  static const bool enabled = [] {
    wchar_t v[8] = {};
    const DWORD n = GetEnvironmentVariableW(L"DESKTIDY_PET_OCCLUSION", v,
                                            static_cast<DWORD>(std::size(v)));
    return !(n == 1 && v[0] == L'0');
  }();
  if (!enabled || !hwnd_ || !IsWindowVisible(hwnd_)) {
    occ_known_ = false;
    return false;
  }
  // Targets: pet window (includes the bubble band when grown) plus
  // the visible cluster windows — the composition the user sees.
  std::vector<RECT> targets;
  RECT rc{};
  if (GetWindowRect(hwnd_, &rc)) {
    targets.push_back(rc);
  }
  if (pages_ && IsWindowVisible(pages_) && GetWindowRect(pages_, &rc)) {
    targets.push_back(rc);
  }
  if (menu_ && IsWindowVisible(menu_) && GetWindowRect(menu_, &rc)) {
    targets.push_back(rc);
  }
  if (targets.empty()) {
    occ_known_ = false;
    return false;
  }
  RECT bbox = targets[0];
  for (const RECT& r : targets) {
    bbox.left = (std::min)(bbox.left, r.left);
    bbox.top = (std::min)(bbox.top, r.top);
    bbox.right = (std::max)(bbox.right, r.right);
    bbox.bottom = (std::max)(bbox.bottom, r.bottom);
  }
  const ULONGLONG now = GetTickCount64();
  const HWND fg = GetForegroundWindow();
  const bool fresh =
      occ_known_ && now - occ_sample_tick_ < 500 && fg == occ_sample_fg_ &&
      bbox.left == occ_sample_bbox_.left &&
      bbox.top == occ_sample_bbox_.top &&
      bbox.right == occ_sample_bbox_.right &&
      bbox.bottom == occ_sample_bbox_.bottom;
  if (fresh) {
    return true;
  }
  double ratio = 0.0;
  if (!QueryPetOcclusionRatio(hwnd_, targets, &ratio)) {
    // API failure / caps exceeded: fall back to the foreground proxy
    // and reset the tracker so a later good sample starts clean.
    occ_known_ = false;
    occ_tracker_.Reset();
    return false;
  }
  occ_tracker_.Update(ratio);
  occ_known_ = true;
  occ_sample_tick_ = now;
  occ_sample_fg_ = fg;
  occ_sample_bbox_ = bbox;
  return true;
}

bool PetWindow::DeepOccluded() const {
  return SampleOcclusion() &&
         occ_tracker_.band == pettick::OcclusionBand::kDeep;
}

int PetWindow::WantedTickMs() const {
  // Cadence decision is pure logic (pet_tick_guard.h; AUDIT5 P1,
  // AUDIT7 F3 real occlusion): >=98% covered deep-throttles to
  // 1000ms, 50-98% to 250ms, <50% stays 33ms even under a foreground
  // app. Drag/fall/dissolve/crossfade/hearts keep 16ms (transient,
  // user-caused; physics dt is clamped, so throttling would slow the
  // motion itself). The animation clocks integrate QPC/elapsed time,
  // so the throttled loop resumes on-phase when the desktop returns —
  // no frame drift. Occlusion/proxy are only consulted when they can
  // change the answer (visible, not dragging/suspended/high-rate).
  pettick::Inputs in;
  in.visible = hwnd_ && IsWindowVisible(hwnd_);
  in.dragging = dragging_;
  in.game_suspended = in.visible && !in.dragging &&
                      IsBalancedGameModeSuspended();
  // Bubble/dock-cluster animation is user-facing interaction with the
  // pet itself (it can be visible beside a non-maximized app), so it
  // also keeps the fast cadence rather than the occlusion throttle.
  in.high_rate_motion =
      falling_ || trans_active_ || CrossfadeActive() || !hearts_.empty();
  in.interactive_animation = BubbleVisible() || DockAnimInProgress();
  in.animated = frames_pargb_.size() > 1 ||
                PoseNeedsLivePaint(character_, pose_) || OverlayActive();
  // Real occlusion first (AUDIT7 F3): a small foreground app in the
  // opposite corner no longer throttles a fully visible pet, and a
  // fully covered pet deep-throttles to 1000ms. The foreground proxy
  // remains the fallback when no sample is available.
  const bool can_throttle = in.visible && !in.dragging &&
                            !in.game_suspended && !in.high_rate_motion &&
                            !in.interactive_animation;
  in.occlusion_known = can_throttle && SampleOcclusion();
  in.occlusion = occ_tracker_.band;
  in.apps_foreground_quiet =
      can_throttle && !in.occlusion_known && IsAppsForegroundQuiet();
  return pettick::WantedTickMs(in);
}

void PetWindow::Tick() {
  if (!hwnd_) {
    return;
  }
  const DWORD now = GetTickCount();
  const DWORD elapsed =
      (now >= last_tick_ms_) ? (now - last_tick_ms_) : 0;
  last_tick_ms_ = now;
  // Real-time anim clock from QPC deltas (sub-ms, monotonic) — replaces the
  // old ++anim_tick_ counter, whose rate depended on the tick cadence.
  {
    static const LONGLONG qpf = [] {
      LARGE_INTEGER f{};
      QueryPerformanceFrequency(&f);
      return f.QuadPart;
    }();
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    if (anim_qpc_last_ > 0 && qpf > 0) {
      anim_time_s_ += static_cast<float>(qpc.QuadPart - anim_qpc_last_) /
                      static_cast<float>(qpf);
    }
    anim_qpc_last_ = qpc.QuadPart;
  }
  // Butterfly envelope + frame-driven reach (voyage wait). The phase
  // integrates speed and NEVER resets, so flying in/out is
  // trajectory-continuous — the sprite can't pop in or out when wait
  // starts/ends. The reach factor is driven by her wait playback
  // position (frame_pos_, a true ping-pong float): it ramps in over
  // cel 13→19 and holds through the catch segment (cel 19-23, where
  // her raised hand hovers), so the butterfly homes to her palm as she
  // reaches and settles back symmetrically as ping-pong playback
  // lowers the hand — sync is structural. (The old code pulsed a
  // "dodge" off anim_time_s_ mod 5.15s, a free-running clock that
  // drifted against the actual frames and routinely left the
  // butterfly on the far side of the window from her hand.)
  {
    const float dt = elapsed / 1000.f;
    const bool want = character_ == L"voyage" &&
                      (pose_ == L"wait" ||
                       (pose_ == L"enter" && !enter_reverse_));
    const float target = want ? 1.f : 0.f;
    if (bfly_env_ < target) {
      bfly_env_ = (std::min)(1.f, bfly_env_ + dt / 1.1f);
    } else if (bfly_env_ > target) {
      bfly_env_ = (std::max)(0.f, bfly_env_ - dt / 0.9f);
    }
    float reach = 0.f;
    if (character_ == L"voyage" && pose_ == L"wait") {
      const float u = (std::max)(0.f, (std::min)(1.f,
          (frame_pos_ - 13.f) / 6.f));
      reach = u * u * (3.f - 2.f * u);
    }
    bfly_reach_ = reach;
    bfly_phase_ += dt * 1.1f;
  }
  // Retire a finished pose transition here too: if no Present happened to
  // observe tf>=1 (e.g. the new pose renders via the GDI+ path), the flag
  // must not suppress crossfade / pin the 16ms tick forever.
  if (trans_active_ && PoseTransFrac() >= 1.f) {
    trans_active_ = false;
  }

  const bool had_hearts = !hearts_.empty();
  for (size_t i = 0; i < hearts_.size();) {
    // 使用有符号差值：born 带有未来错峰偏移（0~120ms），避免无符号下溢首帧即删。
    const int age_ms = static_cast<int>(now - hearts_[i].born);
    if (age_ms > 1100) {
      hearts_.erase(hearts_.begin() + i);
    } else {
      ++i;
    }
  }
  const bool hearts_active = !hearts_.empty();

  if (!IsWindowVisible(hwnd_)) {
    return;
  }
  if (!dragging_ && IsBalancedGameModeSuspended()) {
    return;
  }

  // Speech bubble lifetime: when it lapses, the window shrinks back to
  // the sprite size — the dirty flag makes this same tick re-Present.
  if (!bubble_text_.empty() &&
      static_cast<int>(now - bubble_until_ms_) >= 0) {
    bubble_text_.clear();
    bubble_pargb_.clear();
    present_dirty_ = true;
    // Shrink the pet window first, then step the dock back down (mirror
    // of SayText) — no frame with the dock dropped over a live bubble.
    Present();
    PlacePages();
    PlaceMenu();
  }
  // Panel auto-close: a mouse press anywhere outside the panel and the
  // pet closes it (the NOACTIVATE panel never sees outside clicks
  // itself). Presses on the pet are excluded — WM_RBUTTONUP toggles the
  // panel and WM_LBUTTONDOWN closes it explicitly.
  if (menu_open_ && ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) ||
                     (GetAsyncKeyState(VK_RBUTTON) & 0x8000))) {
    POINT cur{};
    GetCursorPos(&cur);
    bool inside = false;
    if (menu_) {
      RECT mr{};
      if (GetWindowRect(menu_, &mr) && PtInRect(&mr, cur)) {
        inside = true;
      }
    }
    if (!inside) {
      const int top = PresentOriginY();
      const RECT pr{static_cast<LONG>(pos_x_), top,
                    static_cast<LONG>(pos_x_) + ScaledW(),
                    top + ScaledH() + BubbleExtraH()};
      inside = PtInRect(&pr, cur) != FALSE;
    }
    if (!inside) {
      CloseMenuPanel();
    }
  }

  RunAi(now);

  bool frame_changed = false;
  if (dragging_) {
    const bool use_hold = HasPose(L"hold");
    bool pose_switched = false;
    if (use_hold && pose_ != L"hold") {
      SetPose(L"hold");
      pose_switched = true;
    }
    AdvanceFrames(elapsed, now, &frame_changed);
    SampleCelJitter(frame_changed);
    if (chrome_dirty_) {
      PlacePages();
      PlaceMenu();
      chrome_dirty_ = false;
    }
    // Position is driven by WM_MOUSEMOVE PresentMoveOnly. Full Present only
    // when the cel/pose changes (avoids 2× ULW with mouse moves).
    if (pose_switched || frame_changed || !present_content_valid_) {
      Present();
    }
    present_dirty_ = false;
    return;
  }

  AdvanceFrames(elapsed, now, &frame_changed);
  SampleCelJitter(frame_changed);
  FinishEnterSeq(now);
  StepPhysics(elapsed);
  // Deep occlusion (AUDIT7 F3, >=98% covered, hysteresis-confirmed):
  // skip Predecode and Present — nobody can see the surface, and the
  // animation clocks integrate elapsed time so playback resumes
  // on-phase when uncovered. Interactive/transient motion (bubble,
  // dock animation, hearts, dissolve/crossfade) is exempt, matching
  // WantedTickMs. AdvanceFrames/StepPhysics above still run so pose
  // state machines (enter/rest timing) cannot stall behind a window.
  const bool deep_occluded =
      hearts_.empty() && !trans_active_ && !CrossfadeActive() &&
      !BubbleVisible() && !DockAnimInProgress() && DeepOccluded();
  // Progressively pre-decode upcoming cels within a 4ms/tick budget so
  // the pack warms up ahead of playback without stacking decode+scale
  // work onto the UI thread (audit #22).
  if (!deep_occluded) {
    PredecodeNextCels(4);
  }

  if (chrome_dirty_) {
    PlacePages();
    PlaceMenu();
    chrome_dirty_ = false;
  }

  // The dock's appear fade/rise, capsule slide and avoidance fade are
  // painted by the pages_ dock timer alone (33ms, armed by PlacePages
  // / SetPages). Tick used to repaint the cluster here as well — two
  // 33ms drivers painting the same animation (audit #33). Tick now
  // only makes sure the timer is armed: an avoidance fade can become
  // due without a PlacePages call (fall/hold starts), and the fade
  // itself only advances inside the timer handler.
  if (pages_ && DockAnimInProgress() && IsWindowVisible(pages_)) {
    StartDockAnimTimer();
  } else if (pages_show_tick_ != 0 || dock_slide_tick_ != 0) {
    // Animation window (180+40ms) expired between ticks — with a
    // static pose the tick cadence is 250ms, so the settled frame may
    // never have painted and the capsule/bar would freeze mid-slide /
    // mid-fade. Paint the settled frame once and clear the ticks.
    if (pages_ && IsWindowVisible(pages_)) {
      PaintPages(nullptr);
    }
    pages_show_tick_ = 0;
    dock_slide_tick_ = 0;
    dock_slide_from_index_ = -1;
    StopDockAnimTimer();
  }

  // Soft bob / ZZZ / crossfade need live Present while the cel index is
  // still. Cel changes, hearts, and dirty flags Present ASAP; an in-progress
  // crossfade Presents every tick so the blend actually animates.
  const bool live_fx = PoseNeedsLivePaint(character_, pose_);
  // Sleep/lie crossfade is not blended (GDI+ Zzz path) — don't let it force
  // a 33ms GDI+ Present; its cel changes + 100ms soft gap below are enough.
  const bool crossfade_present =
      CrossfadeActive() && pose_ != L"sleep" && pose_ != L"lie";
  // A running pose transition dissolves every tick (60fps at the 16ms tick).
  const bool trans_present = PoseTransFrac() > 0.f && PoseTransFrac() < 1.f;
  // The bubble's 180ms pop-in animates even when the cel itself is still.
  const bool bubble_present = BubbleVisible() &&
                              (now - bubble_show_tick_) < 200 &&
                              !SystemReducedMotion();
  bool need_present = !deep_occluded &&
                      (present_dirty_ || frame_changed || hearts_active ||
                       had_hearts || crossfade_present || trans_present ||
                       OverlayActive() || bubble_present);
  if (!need_present && !deep_occluded && live_fx) {
    // Cached-cel Presents are cheap now: standing poses update bob/breath
    // at tick rate; sleep/lie go through the GDI+ Zzz path, so 100ms is
    // enough there.
    const DWORD soft_gap =
        (pose_ == L"sleep" || pose_ == L"lie") ? 100u : 16u;
    if (last_soft_present_ms_ == 0 ||
        now - last_soft_present_ms_ >= soft_gap) {
      // Skip when neither the integer bob nor the quantized breathing
      // scale step changed (nothing visible would move).
      const PetMotion motion =
          ComputePetMotion(character_, pose_, anim_time_s_);
      const int bob_y = static_cast<int>(std::lround(motion.bob));
      const int breath_q = BreathScaleQ(character_, pose_, anim_time_s_,
                                        frames_pargb_.size() >= 12);
      if (present_content_valid_ && present_frame_i_ == frame_i_ &&
          present_facing_ == facing_ && present_bob_y_ == bob_y &&
          present_breath_q_ == breath_q &&
          pose_ != L"sleep" && pose_ != L"lie") {
        last_soft_present_ms_ = now;
      } else {
        need_present = true;
      }
    }
  }
  if (need_present) {
    Present();
    if (live_fx) {
      last_soft_present_ms_ = now;
    }
  }
  // A dirty flag raised while deep-occluded (theme/size change) must
  // survive until the first uncovered tick presents it.
  present_dirty_ = deep_occluded && present_dirty_;
}

LRESULT CALLBACK PetWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                    LPARAM lparam) {
  PetWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<PetWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<PetWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT PetWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = WorkAreaAtPoint(pt);
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    return HTCLIENT;
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_SETCURSOR:
      if (dragging_ && LOWORD(lparam) == HTCLIENT) {
        SetCursor(LoadCursor(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd_, &ps);
      EndPaint(hwnd_, &ps);
      Present();
      return 0;
    }
    case WM_LBUTTONDOWN: {
      // A left press on the pet counts as "elsewhere" for the panel —
      // close it; the press itself still pets/drags as usual.
      CloseMenuPanel();
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ClientToScreen(hwnd_, &pt);
      press_origin_ = pt;
      press_captured_ = true;
      dragging_ = false;
      drag_sample_n_ = 0;
      drag_sample_i_ = 0;
      // Offset from authoritative sprite origin (not region bbox GetWindowRect).
      drag_offset_.x = pt.x - static_cast<int>(pos_x_);
      drag_offset_.y = pt.y - static_cast<int>(pos_y_);
      PushDragSample(pt);
      SetCapture(hwnd_);
      return 0;
    }
    case WM_MOUSEMOVE:
      if (press_captured_ && (wparam & MK_LBUTTON)) {
        POINT pt{};
        GetCursorPos(&pt);
        if (!dragging_) {
          // P5: 6px drag threshold — below this is still a click.
          const int dx = pt.x - press_origin_.x;
          const int dy = pt.y - press_origin_.y;
          if (dx * dx + dy * dy < kDragThresholdPx * kDragThresholdPx) {
            return 0;
          }
          dragging_ = true;
          CloseMenuPanel();
          pose_before_drag_ = pose_;
          if (HasPose(L"hold")) {
            SetPose(L"hold");
          }
          last_interact_ms_ = GetTickCount();
          chrome_dirty_ = true;
          if (!drag_size_cursor_) {
            drag_size_cursor_ = LoadCursor(nullptr, IDC_SIZEALL);
          }
          SetCursor(drag_size_cursor_ ? drag_size_cursor_
                                      : LoadCursor(nullptr, IDC_HAND));
          if (pages_) {
            PlacePages();  // hide bubbles while dragging (Python)
          }
          BeginDragFloat();
        }
        if (!drag_size_cursor_) {
          drag_size_cursor_ = LoadCursor(nullptr, IDC_SIZEALL);
        }
        if (drag_size_cursor_) {
          SetCursor(drag_size_cursor_);
        }
        const RECT work = WorkAreaAtPoint(pt);
        const int ww = ScaledW();
        const int hh = ScaledH();
        // Drag limits reserve the cluster extent on whichever side
        // it currently sits (default right; left only when the
        // right side cannot fit), so releasing at an edge never
        // needs a jump and the cluster never clamps over the pet.
        int max_x = static_cast<int>(work.right) - ww;
        if (dock_right_extent_ > 0) {
          max_x = (std::min)(max_x, static_cast<int>(work.right) - ww / 2 -
                                        dock_right_extent_);
        }
        max_x = (std::max)(static_cast<int>(work.left), max_x);
        int min_x = static_cast<int>(work.left);
        if (dock_left_extent_ > 0) {
          min_x = (std::max)(min_x, static_cast<int>(work.left) - ww / 2 +
                                        dock_left_extent_);
        }
        min_x = (std::min)(min_x, max_x);
        const int new_x = (std::max)(
            min_x,
            (std::min)(static_cast<int>(pt.x - drag_offset_.x), max_x));
        const int new_y = (std::max)(
            static_cast<int>(work.top),
            (std::min)(static_cast<int>(pt.y - drag_offset_.y),
                       static_cast<int>(work.bottom) - hh));
        if (new_x != static_cast<int>(pos_x_) ||
            new_y != static_cast<int>(pos_y_)) {
          // 朝向固定（2026-12-11 用户反馈）：拖拽方向不再翻转宠物。
          pos_x_ = static_cast<float>(new_x);
          pos_y_ = static_cast<float>(new_y);
          PushDragSample(pt);
          PresentMoveOnly();  // falls back to Present when stale
        }
      }
      return 0;
    case WM_LBUTTONUP: {
      POINT cur{};
      GetCursorPos(&cur);
      if (press_captured_ && !dragging_) {
        // P3: click = 摸摸 (pet + hearts), not a drag.
        press_captured_ = false;
        ReleaseCapture();
        drag_sample_n_ = 0;
        drag_sample_i_ = 0;
        EnterPet(GetTickCount());
        return 0;
      }
      if (dragging_) {
        EndDrag(cur);
        return 0;
      }
      press_captured_ = false;
      ReleaseCapture();
      return 0;
    }
    case WM_CAPTURECHANGED: {
      const bool was_dragging = dragging_;
      dragging_ = false;
      press_captured_ = false;
      drag_sample_n_ = 0;
      if (was_dragging) {
        RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
                static_cast<LONG>(pos_x_) + ScaledW(),
                static_cast<LONG>(pos_y_) + ScaledH()};
        ClampRectToWorkArea(&rc);
        pos_x_ = static_cast<float>(rc.left);
        pos_y_ = static_cast<float>(rc.top);
        RebaseFloor();
        if (pos_y_ < static_cast<float>(base_y_ - 4)) {
          StartThrow(0.f, 80.f);
        } else if (!pose_before_drag_.empty() &&
                   pose_before_drag_ != L"enter" &&
                   HasPose(pose_before_drag_.c_str())) {
          SetPose(pose_before_drag_.c_str());
        } else if (HasPose(L"idle")) {
          ScheduleIdle(GetTickCount());
        }
        pose_before_drag_.clear();
        EndDragFloat();
        PlacePages();
        PlaceMenu();
      }
      return 0;
    }
    case WM_RBUTTONUP: {
      // VPet/Shimeji-style: right-click toggles the action panel. The
      // right button never arms press_captured_/dragging_, so this can't
      // be mistaken for a pet click or a drag.
      ToggleMenuPanel();
      return 0;
    }
    case WM_DPICHANGED: {
      // P6: recalc size on monitor DPI change (Per-Monitor V2).
      InvalidateDisplayGeomCache();
      const int old_bubble_extra = BubbleVisible() ? BubbleExtraH() : 0;
      const int dpi = HIWORD(wparam);
      current_dpi_ = dpi > 0 ? dpi : SystemDpi();
      StripCachedScaledCels();  // stale-size derived cels, see SetSizeScale
      // Cluster geometry scales with DPI; PlacePages below re-seats it.
      const RECT* prc = reinterpret_cast<const RECT*>(lparam);
      if (prc) {
        pos_x_ = static_cast<float>(prc->left);
        // 气泡显示时窗口顶部高于角色本体 BubbleExtraH()，校正回角色顶边。
        pos_y_ = static_cast<float>(prc->top + old_bubble_extra);
      }
      RebaseFloor();
      {
        RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
                static_cast<LONG>(pos_x_) + ScaledW(),
                static_cast<LONG>(pos_y_) + ScaledH()};
        ClampRectToWorkArea(&rc);
        pos_x_ = static_cast<float>(rc.left);
        pos_y_ = static_cast<float>(rc.top);
      }
      ApplyScaledWindowSize();
      present_dirty_ = true;
      chrome_dirty_ = true;
      // Resizing a layered window clears its pixels; repaint immediately.
      Present();
      PlacePages();
      PlaceMenu();
      return 0;
    }
    case WM_DESTROY:
      if (drop_target_) {
        RevokePathDropTarget(hwnd_);
        drop_target_->Release();
        drop_target_ = nullptr;
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void PetWindow::Paint(HDC hdc) {
  // Sprite geometry only — never GetClientRect (region/SoftSeat can shrink it
  // and leave an empty ULW upload while the pet "stands").
  const int cw = (std::max)(1, ScaledW());
  const int ch = (std::max)(1, ScaledH());
  // The Present DIB is taller than the sprite while a speech bubble is up:
  // the sprite area starts this far below the buffer top.
  const int y0 = BubbleExtraH();

  const BYTE* pargb = nullptr;
  int bw = sprite_w_;
  int bh = sprite_h_;
  if (!frames_pargb_.empty()) {
    const int idx =
        (std::min)(frame_i_, static_cast<int>(frames_pargb_.size()) - 1);
    EnsureDecodedCel(static_cast<size_t>(idx));
    const auto& cel = frames_pargb_[static_cast<size_t>(idx)];
    if (static_cast<int>(cel.size()) >= bw * bh * 4) {
      pargb = cel.data();
      last_good_frame_i_ = idx;
    } else if (last_good_frame_i_ >= 0 &&
               last_good_frame_i_ <
                   static_cast<int>(frames_pargb_.size())) {
      // Bad cel: hold the last good frame (AUDIT7 F3), same as the
      // fast Present path, instead of the placeholder blob.
      const auto& good =
          frames_pargb_[static_cast<size_t>(last_good_frame_i_)];
      if (static_cast<int>(good.size()) >= bw * bh * 4) {
        pargb = good.data();
      }
    }
  } else if (!sprite_pargb_.empty() &&
             static_cast<int>(sprite_pargb_.size()) >= bw * bh * 4) {
    pargb = sprite_pargb_.data();
  }

  // Soft bob: integer Y offset only. No scale/rotate/FX overlays — those left
  // a black halo on UpdateLayeredWindow (straight alpha vs premultiplied).
  const PetMotion motion = ComputePetMotion(character_, pose_, anim_time_s_);
  const int bob_y = static_cast<int>(std::lround(motion.bob));
  present_bob_y_ = bob_y;
  // v2 layer B on the GDI+ path (sleep/lie live here): same quantized
  // breathing scale as the fast path, bottom-anchored. This path already
  // pays a GDI+ draw per Present (rate-limited to 100ms for sleep), so the
  // scale adds no new per-frame cost class.
  const int breath_q =
      dragging_ ? 1000
                : BreathScaleQ(character_, pose_, anim_time_s_,
                               frames_pargb_.size() >= 12);
  present_breath_q_ = breath_q;
  const int dcw =
      (std::max)(1, static_cast<int>(std::lround(cw * breath_q / 1000.0)));
  const int dch =
      (std::max)(1, static_cast<int>(std::lround(ch * breath_q / 1000.0)));

  EnsureGdiplus();
  if (pargb && bw > 0 && bh > 0) {
    // Draw from load-time PARGB bytes — GetHBITMAP loses alpha (header note),
    // which made AlphaBlend/ULW upload a fully transparent pet while page
    // bubbles (GDI+ chips) kept showing.
    if (facing_ < 0) {
      if (!frames_pargb_.empty()) {
        const int idx =
            (std::min)(frame_i_, static_cast<int>(frames_pargb_.size()) - 1);
        EnsureFlippedPargbCel(static_cast<size_t>(idx));
        if (idx >= 0 &&
            static_cast<size_t>(idx) < frames_pargb_flip_.size() &&
            !frames_pargb_flip_[static_cast<size_t>(idx)].empty()) {
          pargb = frames_pargb_flip_[static_cast<size_t>(idx)].data();
        }
      } else if (!sprite_pargb_.empty()) {
        if (sprite_pargb_flip_.empty() &&
            static_cast<int>(sprite_pargb_.size()) >= bw * bh * 4) {
          sprite_pargb_flip_.resize(sprite_pargb_.size());
          for (int y = 0; y < bh; ++y) {
            const BYTE* row =
                sprite_pargb_.data() + static_cast<size_t>(y) * bw * 4;
            BYTE* out =
                sprite_pargb_flip_.data() + static_cast<size_t>(y) * bw * 4;
            for (int x = 0; x < bw; ++x) {
              const BYTE* p = row + (bw - 1 - x) * 4;
              BYTE* q = out + x * 4;
              q[0] = p[0];
              q[1] = p[1];
              q[2] = p[2];
              q[3] = p[3];
            }
          }
        }
        if (!sprite_pargb_flip_.empty()) {
          pargb = sprite_pargb_flip_.data();
        }
      }
    }
    Gdiplus::Bitmap held(bw, bh, bw * 4, PixelFormat32bppPARGB,
                         const_cast<BYTE*>(pargb));
    Gdiplus::Graphics g(hdc);
    const bool pixel = IsPixelArtCharacter(character_);
    g.SetInterpolationMode(pixel ? Gdiplus::InterpolationModeNearestNeighbor
                                 : Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(pixel ? Gdiplus::PixelOffsetModeNone
                               : Gdiplus::PixelOffsetModeHalf);
    g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    // Fit inside the breath-scaled rect instead of stretching to it: cw/ch
    // carry the 24px floor and per-dimension rounding, so dcw/dch aspect
    // can differ from the cel's (same rule as EnsureScaledCel).
    const RECT fit = FitContainBottomCenter(bw, bh, dcw, dch);
    g.DrawImage(&held, (cw - dcw) / 2 + static_cast<int>(fit.left),
                bob_y + y0 + (ch - dch) + static_cast<int>(fit.top),
                static_cast<int>(fit.right - fit.left),
                static_cast<int>(fit.bottom - fit.top));
  } else {
    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::SolidBrush body(Gdiplus::Color(230, 120, 200, 140));
    Gdiplus::Pen outline(Gdiplus::Color(255, 40, 80, 50), 2.0f);
    g.FillEllipse(&body, 8, 10, cw - 16, ch - 16);
    g.DrawEllipse(&outline, 8, 10, cw - 16, ch - 16);
    Gdiplus::SolidBrush eye(Gdiplus::Color(255, 20, 20, 20));
    g.FillEllipse(&eye, 24, 28, 10, 10);
    g.FillEllipse(&eye, 40, 28, 10, 10);
  }

  // Sleep Zzz (esp. 剑仙 fixed-tree sleep — no cel swap, Zzz carries life).
  if (pose_ == L"sleep" || pose_ == L"lie") {
    Gdiplus::Graphics gz(hdc);
    if (y0 != 0) {
      gz.TranslateTransform(0.f, static_cast<Gdiplus::REAL>(y0));
    }
    PaintZzz(gz, cw, ch, anim_time_s_, character_);
  }

  // Pet-reaction particles are no longer drawn here: Present() stamps
  // them as premultiplied sprites (StampHearts) over either render path.
}

bool PetWindow::LoadPropPargb(const wchar_t* name, std::vector<BYTE>* out,
                              int* pw, int* ph) {
  if (!out || !pw || !ph) {
    return false;
  }
  if (!out->empty()) {
    return true;
  }
  EnsureGdiplus();
  for (const auto& root : PetAssetRoots()) {
    const std::wstring candidates[] = {
        JoinPath(JoinPath(root, L"props"), name), JoinPath(root, name)};
    for (const auto& path : candidates) {
      // A user prop replaces the built-in one; cap it like any other
      // user image (AUDIT3: arbitrary-size prop stayed resident).
      // Oversize candidates fall through to the built-in prop.
      const ImageProbe probe = ProbeImageFile(path);
      if (probe.file_bytes > petguard::kMaxPropFileBytes ||
          (probe.probed &&
           !petguard::PropImageOk(probe.w, probe.h, probe.file_bytes))) {
        LogLine(L"[pet] prop rejected (oversize) %s", path.c_str());
        continue;
      }
      Gdiplus::Bitmap src(path.c_str());
      if (src.GetLastStatus() != Gdiplus::Ok) {
        continue;
      }
      const int w = static_cast<int>(src.GetWidth());
      const int h = static_cast<int>(src.GetHeight());
      if (!petguard::PropImageOk(w, h, probe.file_bytes)) {
        LogLine(L"[pet] prop rejected (dims %dx%d) %s", w, h, path.c_str());
        continue;
      }
      if (ExtractPargb(src, w, h, out, nullptr)) {
        *pw = w;
        *ph = h;
        return true;
      }
    }
  }
  return false;
}

// Premultiplied-over stamp of a PARGB sprite into the Present DIB
// (nearest-sampled; props are small and move continuously, so this stays
// cheap and never touches GDI+ on the Present path).
static void StampPargb(BYTE* bits, int W, int H, const BYTE* src, int sw,
                       int sh, int cx, int cy, int dw, int dh, int alpha_mul,
                       bool flip) {
  if (!src || dw <= 0 || dh <= 0 || alpha_mul <= 0) {
    return;
  }
  const int x0 = cx - dw / 2;
  const int y0 = cy - dh / 2;
  for (int y = 0; y < dh; ++y) {
    const int dy = y0 + y;
    if (dy < 0 || dy >= H) {
      continue;
    }
    const int sy = (std::min)(sh - 1, y * sh / dh);
    const BYTE* srow = src + static_cast<size_t>(sy) * sw * 4;
    BYTE* drow = bits + static_cast<size_t>(dy) * W * 4;
    for (int x = 0; x < dw; ++x) {
      const int dx = x0 + x;
      if (dx < 0 || dx >= W) {
        continue;
      }
      int sx = (std::min)(sw - 1, x * sw / dw);
      if (flip) {
        sx = sw - 1 - sx;
      }
      const BYTE* s = srow + static_cast<size_t>(sx) * 4;
      const int ea = s[3] * alpha_mul / 255;
      if (ea <= 0) {
        continue;
      }
      BYTE* d = drow + static_cast<size_t>(dx) * 4;
      const int inv = 255 - ea;
      d[0] = static_cast<BYTE>(s[0] * alpha_mul / 255 + d[0] * inv / 255);
      d[1] = static_cast<BYTE>(s[1] * alpha_mul / 255 + d[1] * inv / 255);
      d[2] = static_cast<BYTE>(s[2] * alpha_mul / 255 + d[2] * inv / 255);
      d[3] = static_cast<BYTE>(ea + d[3] * inv / 255);
    }
  }
}

// StampPargb variant that draws only a sub-rectangle of the source
// (used for the two halves of xianjian's cut paper).
static void StampPargbRegion(BYTE* bits, int W, int H, const BYTE* src, int sw,
                             int sh, int src_x, int src_y, int src_w,
                             int src_h, int cx, int cy, int dw, int dh,
                             int alpha_mul, bool flip) {
  if (!src || dw <= 0 || dh <= 0 || alpha_mul <= 0 || src_w <= 0 ||
      src_h <= 0) {
    return;
  }
  const int x0 = cx - dw / 2;
  const int y0 = cy - dh / 2;
  for (int y = 0; y < dh; ++y) {
    const int dy = y0 + y;
    if (dy < 0 || dy >= H) {
      continue;
    }
    const int sy = src_y + (std::min)(src_h - 1, y * src_h / dh);
    if (sy < 0 || sy >= sh) {
      continue;
    }
    const BYTE* srow = src + static_cast<size_t>(sy) * sw * 4;
    BYTE* drow = bits + static_cast<size_t>(dy) * W * 4;
    for (int x = 0; x < dw; ++x) {
      const int dx = x0 + x;
      if (dx < 0 || dx >= W) {
        continue;
      }
      int sxo = (std::min)(src_w - 1, x * src_w / dw);
      if (flip) {
        sxo = src_w - 1 - sxo;
      }
      const int sx = src_x + sxo;
      if (sx < 0 || sx >= sw) {
        continue;
      }
      const BYTE* s = srow + static_cast<size_t>(sx) * 4;
      const int ea = s[3] * alpha_mul / 255;
      if (ea <= 0) {
        continue;
      }
      BYTE* d = drow + static_cast<size_t>(dx) * 4;
      const int inv = 255 - ea;
      d[0] = static_cast<BYTE>(s[0] * alpha_mul / 255 + d[0] * inv / 255);
      d[1] = static_cast<BYTE>(s[1] * alpha_mul / 255 + d[1] * inv / 255);
      d[2] = static_cast<BYTE>(s[2] * alpha_mul / 255 + d[2] * inv / 255);
      d[3] = static_cast<BYTE>(ea + d[3] * inv / 255);
    }
  }
}

bool PetWindow::OverlayActive() const {
  if (bfly_env_ > 0.02f) {
    return true;
  }
  if (character_ == L"voyage" && pose_ == L"wait") {
    return true;  // envelope still ramping in
  }
  if (pose_ == L"trash" && trash_prop_start_s_ >= 0.f) {
    const float lt = anim_time_s_ - trash_prop_start_s_;
    const TrashPropSpec spec =
        TrashPropSpecFor(character_, frames_.size() >= 12);
    // xianjian's paper flies in almost immediately (see StampOverlayProps),
    // so his overlay must go live earlier than the other props', which
    // only exist from their launch cel onward.
    const bool xj = character_ == L"xianjian";
    const float start_s = xj ? 0.05f : spec.launch_s;
    const float end_s =
        spec.launch_s + (xj ? 1.25f : spec.flight_s + 0.05f);
    if (lt > start_s && lt < end_s) {
      return true;
    }
  }
  return false;
}

void PetWindow::StampOverlayProps(BYTE* bits, int w, int h) {
  if (!bits || w <= 0 || h <= 0) {
    return;
  }
  if (!prop_tried_) {
    prop_tried_ = true;
    LoadPropPargb(L"prop_butterfly.png", &prop_butterfly_, &prop_butterfly_w_,
                  &prop_butterfly_h_);
    LoadPropPargb(L"prop_plane.png", &prop_plane_, &prop_plane_w_,
                  &prop_plane_h_);
    LoadPropPargb(L"prop_ball.png", &prop_ball_, &prop_ball_w_, &prop_ball_h_);
    LoadPropPargb(L"prop_paper.png", &prop_paper_, &prop_paper_w_,
                  &prop_paper_h_);
  }
  const float t = anim_time_s_;
  // Butterfly: Lissajous (figure-8) around voyage during her wait. The
  // envelope eases it in from the top-right corner and back out on exit;
  // the phase is integrated in Tick and never resets, so there is no pop.
  if (bfly_env_ > 0.02f && !prop_butterfly_.empty() && prop_butterfly_w_ > 0) {
    const float e = bfly_env_ * bfly_env_ * (3.f - 2.f * bfly_env_);
    const float cx0 = w * 0.50f;
    const float cy0 = h * 0.30f;
    const float lx = cx0 + std::sin(bfly_phase_) * w * 0.34f;
    const float ly = cy0 + std::sin(bfly_phase_ * 2.f + 1.3f) * h * 0.12f;
    // Frame-driven reach: blend the orbit onto her palm point during
    // the catch segment. Palm fraction calibrated on the compact wait
    // pack (259x407): her raised hand hovers at ~(0.11W, 0.29H) over
    // cel 19-23. Wait pins facing_ = 1, so no mirror correction here.
    const float hx = w * 0.11f;
    const float hy = h * 0.29f;
    const float px = lx + (hx - lx) * bfly_reach_;
    const float py = ly + (hy - ly) * bfly_reach_;
    const float ex = w * 1.05f;
    const float ey = -h * 0.08f;
    const int bx = static_cast<int>(std::lround(ex + (px - ex) * e));
    const int by = static_cast<int>(std::lround(ey + (py - ey) * e));
    const float flap = 0.80f + 0.20f * std::sin(t * 16.f);
    const int bw = (std::max)(
        8, static_cast<int>(std::lround(w * 0.17f * flap)));
    const int bh = (std::max)(
        8, static_cast<int>(std::lround(
               bw * static_cast<float>(prop_butterfly_h_) /
               static_cast<float>(prop_butterfly_w_))));
    StampPargb(bits, w, h, prop_butterfly_.data(), prop_butterfly_w_,
               prop_butterfly_h_, bx, by, bw, bh,
               static_cast<int>(std::lround(255.f * e)), false);
  }
  // Trash props: paper plane (hoodie) / paper ball (voyage) fly real
  // trajectories from the pet's hands. xianjian's own frames contain no
  // paper at all (his source video is a bare sword performance), so his
  // deleted file is a runtime prop too: a paper sheet flies in, reaches
  // the sword at trash_launch_s_, is cut in two, and the halves flutter
  // down through the gold sparkle burst.
  if (pose_ == L"trash" && trash_prop_start_s_ >= 0.f) {
    const float lt = t - trash_prop_start_s_;
    const int dir = facing_ < 0 ? -1 : 1;
    const TrashPropSpec spec =
        TrashPropSpecFor(character_, frames_.size() >= 12);
    // Facing mirror: start_x -> 1-x, dx -> -dx.
    const float start_x = dir > 0 ? spec.start_x : 1.f - spec.start_x;
    const float dx = dir > 0 ? spec.dx : -spec.dx;
    if (character_ == L"xianjian") {
      if (!prop_paper_.empty() && prop_paper_w_ > 0) {
        const float slash_s = trash_launch_s_;
        const int pw = (std::max)(
            14, static_cast<int>(std::lround(w * spec.ball_w)));
        const int ph = (std::max)(
            14, static_cast<int>(std::lround(
                    pw * static_cast<float>(prop_paper_h_) /
                    static_cast<float>(prop_paper_w_))));
        // Slash point on the cel14 horizontal cut (mirrored by facing).
        const int tx = static_cast<int>(std::lround(w * start_x));
        const int ty = static_cast<int>(std::lround(h * spec.start_y));
        if (lt > 0.08f && lt < slash_s) {
          // Fly-in: ease-out from the top corner on the facing side, so
          // the sheet decelerates onto the slash point and stays readable
          // (0.08→0.84s of travel at a quarter of the window's width).
          const float p = (lt - 0.08f) / (slash_s - 0.08f);
          const float e = 1.f - (1.f - p) * (1.f - p) * (1.f - p);
          const int sx0 = static_cast<int>(
              std::lround(w * (dir > 0 ? 1.04f : -0.04f)));
          const int sy0 = static_cast<int>(std::lround(-h * 0.06f));
          const int px = static_cast<int>(std::lround(sx0 + (tx - sx0) * e));
          const int py = static_cast<int>(std::lround(
              sy0 + (ty - sy0) * e - std::sin(p * 3.14159f) * h * 0.05f));
          const float flap = 0.86f + 0.14f * std::sin(t * 11.f);
          const int fw = (std::max)(10, static_cast<int>(std::lround(pw * flap)));
          StampPargb(bits, w, h, prop_paper_.data(), prop_paper_w_,
                     prop_paper_h_, px, py, fw, ph, 255, false);
        } else if (lt >= slash_s && lt < slash_s + spec.flight_s) {
          // Cut in two: halves part sideways, sway as they sink, fade out.
          const float p = (lt - slash_s) / spec.flight_s;
          const int alpha = static_cast<int>(std::lround(
              255.f * (p < 0.55f ? 1.f : 1.f - (p - 0.55f) / 0.45f)));
          const int hh = (std::max)(4, ph / 2);
          const int sway =
              static_cast<int>(std::lround(std::sin(p * 9.f) * w * 0.012f));
          const int top_y = static_cast<int>(
              std::lround(ty - hh / 2 - std::sin(p * 3.14159f) * h * 0.03f +
                          p * p * h * 0.22f));
          const int bot_y =
              static_cast<int>(std::lround(ty + hh / 2 + p * p * h * 0.34f));
          const int top_x = tx - static_cast<int>(std::lround(p * w * 0.05f)) + sway;
          const int bot_x = tx + static_cast<int>(std::lround(p * w * 0.05f)) - sway;
          StampPargbRegion(bits, w, h, prop_paper_.data(), prop_paper_w_,
                           prop_paper_h_, 0, 0, prop_paper_w_,
                           prop_paper_h_ / 2, top_x, top_y, pw, hh, alpha,
                           false);
          StampPargbRegion(bits, w, h, prop_paper_.data(), prop_paper_w_,
                           prop_paper_h_, 0, prop_paper_h_ / 2, prop_paper_w_,
                           prop_paper_h_ - prop_paper_h_ / 2, bot_x, bot_y, pw,
                           hh, alpha, false);
        }
      }
      if (lt > trash_launch_s_ && lt < trash_launch_s_ + 1.2f) {
        const float p = (lt - trash_launch_s_) / 1.2f;
        const float cx = start_x;
        const float cy = spec.start_y;
        const int alpha = static_cast<int>(
            std::lround(255.f * (1.f - p) * (p < 0.15f ? p / 0.15f : 1.f)));
        for (int i = 0; i < 6; ++i) {
          const float ang = i * 1.7f + t * 0.7f;
          const float rad = 0.06f + 0.16f * p;
          const int sx = static_cast<int>(
              std::lround(w * (cx + std::cos(ang) * rad * 1.4f)));
          const int sy = static_cast<int>(
              std::lround(h * (cy + std::sin(ang) * rad)));
          const int arm = 3 + static_cast<int>(3.f * (1.f - p));
          for (int k = -arm; k <= arm; ++k) {
            for (int s = 0; s < 2; ++s) {
              const int xx = sx + (s == 0 ? k : 0);
              const int yy = sy + (s == 0 ? 0 : k);
              if (xx < 0 || xx >= w || yy < 0 || yy >= h) {
                continue;
              }
              BYTE* d = bits + (static_cast<size_t>(yy) * w + xx) * 4;
              const int inv = 255 - alpha;
              d[0] = static_cast<BYTE>(30 * alpha / 255 + d[0] * inv / 255);
              d[1] = static_cast<BYTE>(200 * alpha / 255 + d[1] * inv / 255);
              d[2] = static_cast<BYTE>(255 * alpha / 255 + d[2] * inv / 255);
              d[3] = static_cast<BYTE>(alpha + d[3] * inv / 255);
            }
          }
        }
      }
    } else if (lt > trash_launch_s_ &&
               lt < trash_launch_s_ + spec.flight_s) {
      const float p = (lt - trash_launch_s_) / spec.flight_s;
      if (IsHoodieFamily(character_) && !prop_plane_.empty() &&
          prop_plane_w_ > 0) {
        const int px = static_cast<int>(
            std::lround(w * (start_x + dx * p)));
        const int py = static_cast<int>(std::lround(
            h * (spec.start_y - std::sin(p * 3.14159f) * spec.arc -
                 p * 0.06f) +
            std::sin(p * 9.f) * 4.f));
        const int bw = (std::max)(10, static_cast<int>(std::lround(
                                          w * spec.ball_w *
                                          (1.f - 0.3f * p))));
        const int bh = (std::max)(
            4, static_cast<int>(std::lround(
                   bw * static_cast<float>(prop_plane_h_) /
                   static_cast<float>(prop_plane_w_))));
        StampPargb(bits, w, h, prop_plane_.data(), prop_plane_w_,
                   prop_plane_h_, px, py, bw, bh, 255, dir < 0);
      } else if ((_wcsicmp(character_.c_str(), L"voyage") == 0 ||
                  character_ == L"jiaojiao" ||
                  character_ == L"blackcat" ||
                  character_ == L"philosopher" ||
                  character_ == L"mech") &&
                 !prop_ball_.empty() && prop_ball_w_ > 0) {
        const int px = static_cast<int>(
            std::lround(w * (start_x + dx * p)));
        const int py = static_cast<int>(std::lround(
            h * (spec.start_y - std::sin(p * 3.14159f) * spec.arc +
                 p * p * 0.30f)));
        const int bw = (std::max)(
            8, static_cast<int>(std::lround(w * spec.ball_w)));
        const int bh = (std::max)(
            8, static_cast<int>(std::lround(
                   bw * static_cast<float>(prop_ball_h_) /
                   static_cast<float>(prop_ball_w_))));
        StampPargb(bits, w, h, prop_ball_.data(), prop_ball_w_, prop_ball_h_,
                   px, py, bw, bh, 255, false);
      }
    }
  }
}

// ---- In-window speech bubble -------------------------------------------
// The bubble is rendered once per (text, window width, DPI) into a PARGB
// bitmap with GDI+ (same pipeline as the prop sprites), then stamped into
// the Present DIB with the toast's old pop-in alpha/rise applied per
// frame. Geometry mirrors the retired toast speech bubble: white rounded
// body, warm border, soft shadow, tail down toward the pet's crown.
bool PetWindow::EnsureBubbleBitmap() {
  const int win_w = ScaledW();
  const int dpi = current_dpi_ > 0 ? current_dpi_ : 96;
  const FenceStylePreset& st =
      page_bar_preset_ ? *page_bar_preset_ : DefaultFenceStyle();
  const theme_surface::Palette pal = theme_surface::Derive(st);
  const uint32_t style_fp = theme_surface::Fingerprint(st);
  if (!bubble_pargb_.empty() && bubble_cache_text_ == bubble_text_ &&
      bubble_cache_w_ == win_w && bubble_cache_dpi_ == dpi &&
      bubble_cache_style_fp_ == style_fp) {
    return true;
  }
  EnsureGdiplus();
  const float s = dpi / 96.f;
  const int extra = BubbleExtraH();
  const int margin = (std::max)(1, static_cast<int>(std::lround(3 * s)));
  const int tail_h = static_cast<int>(std::lround(10 * s));
  const int body_h = (std::max)(8, extra - tail_h - margin * 2);
  const int max_body_w = (std::max)(24, win_w - margin * 2);
  // Measure the line; step the font down before letting the bubble outgrow
  // the pet window's width (very long lines ellipsize, like the toast).
  int font_px = static_cast<int>(std::lround(13 * s));
  const int min_font_px = static_cast<int>(std::lround(10 * s));
  int text_w = 0;
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  for (;;) {
    HFONT font = CreateFontW(-font_px, 0, 0, 0, FW_MEDIUM, FALSE, FALSE,
                             FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH | FF_DONTCARE,
                             L"Microsoft YaHei UI");
    HGDIOBJ old_f = SelectObject(screen, font);
    RECT m{0, 0, 0, 0};
    DrawTextW(screen, bubble_text_.c_str(), -1, &m,
              DT_CALCRECT | DT_SINGLELINE);
    SelectObject(screen, old_f);
    DeleteObject(font);
    text_w = static_cast<int>(m.right - m.left);
    const int need = text_w + static_cast<int>(std::lround(28 * s));
    if (need <= max_body_w || font_px <= min_font_px) {
      break;
    }
    --font_px;
  }
  ReleaseDC(nullptr, screen);
  int body_w = text_w + static_cast<int>(std::lround(28 * s));
  const int floor_w =
      (std::min)(static_cast<int>(std::lround(64 * s)), max_body_w);
  body_w = (std::max)(floor_w, (std::min)(body_w, max_body_w));
  const int bw = body_w + margin * 2;
  const int bh = extra;

  Gdiplus::Bitmap bmp(bw, bh, PixelFormat32bppARGB);
  {
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    const float rad = (std::min)(20.f * s, body_h * 0.5f);
    auto round_rect_path = [](Gdiplus::GraphicsPath& path,
                              const Gdiplus::RectF& r, float rr) {
      path.AddArc(r.X, r.Y, rr * 2, rr * 2, 180, 90);
      path.AddArc(r.X + r.Width - rr * 2, r.Y, rr * 2, rr * 2, 270, 90);
      path.AddArc(r.X + r.Width - rr * 2, r.Y + r.Height - rr * 2, rr * 2,
                  rr * 2, 0, 90);
      path.AddArc(r.X, r.Y + r.Height - rr * 2, rr * 2, rr * 2, 90, 90);
      path.CloseFigure();
    };
    const Gdiplus::RectF body(static_cast<float>(margin),
                              static_cast<float>(margin),
                              static_cast<float>(body_w),
                              static_cast<float>(body_h));
    // Soft shadow in the preset shadow colour (alpha-softened for the
    // premultiplied stamp).
    {
      Gdiplus::RectF sh = body;
      sh.X += 1.f * s;
      sh.Y += 2.f * s;
      Gdiplus::GraphicsPath p;
      round_rect_path(p, sh, rad);
      const COLORREF sh_c = theme_surface::RgbOf(pal.shadow);
      Gdiplus::SolidBrush br(Gdiplus::Color(
          110, GetRValue(sh_c), GetGValue(sh_c), GetBValue(sh_c)));
      g.FillPath(&br, &p);
    }
    // Body: preset three-stop gradient at bubble_alpha (下止点 −14),
    // edge_color hairline. Radius 20 per DESIGN 气泡圆角.
    {
      Gdiplus::GraphicsPath p;
      round_rect_path(p, body, rad);
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(body.X, body.Y),
          Gdiplus::PointF(body.X, body.Y + body.Height),
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.bubble_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.bubble_alpha))));
      Gdiplus::Color stops[3] = {
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.bubble_alpha))),
          CrColor(pal.bg_mid,
                  static_cast<BYTE>(pal.AlphaMid(pal.bubble_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.bubble_alpha)))};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &p);
      Gdiplus::Pen pen(ArgbColor(pal.edge), 1.f * s);
      g.DrawPath(&pen, &p);
    }
    // Tail: centered, tip at the bottom of the bubble band (the sprite's
    // crown), seam erased so body + tail read as one bubble.
    const float cx = bw / 2.f;
    const float tail_half = 7.f * s;
    const float body_bottom = body.Y + body.Height;
    {
      Gdiplus::PointF pts[3] = {
          {cx - tail_half, body_bottom - 1.f},
          {cx + tail_half, body_bottom - 1.f},
          {cx, body_bottom + static_cast<float>(tail_h)}};
      // Tail in the body's bottom-stop colour/alpha — same surface.
      const Gdiplus::Color tail_c = CrColor(
          pal.bg_bottom,
          static_cast<BYTE>(pal.AlphaBottom(pal.bubble_alpha)));
      Gdiplus::SolidBrush br(tail_c);
      g.FillPolygon(&br, pts, 3);
      Gdiplus::Pen pen(ArgbColor(pal.edge), 1.f * s);
      g.DrawLine(&pen, pts[0], pts[2]);
      g.DrawLine(&pen, pts[2], pts[1]);
      Gdiplus::Pen seam(tail_c, 1.5f * s);
      g.DrawLine(&seam, cx - tail_half + 1.f, body_bottom - 1.f,
                 cx + tail_half - 1.f, body_bottom - 1.f);
    }
    {
      Gdiplus::FontFamily family(L"Microsoft YaHei UI");
      const Gdiplus::FontFamily* face =
          family.IsAvailable() ? &family
                               : Gdiplus::FontFamily::GenericSansSerif();
      Gdiplus::Font font(face, static_cast<Gdiplus::REAL>(font_px),
                         Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
      Gdiplus::StringFormat fmt;
      fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
      fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
      fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
      Gdiplus::SolidBrush ink(CrColor(pal.ink, 255));
      g.DrawString(bubble_text_.c_str(), -1, &font, body, &fmt, &ink);
    }
  }
  if (!ExtractPargb(bmp, bw, bh, &bubble_pargb_, nullptr)) {
    bubble_pargb_.clear();
    return false;
  }
  bubble_bmp_w_ = bw;
  bubble_bmp_h_ = bh;
  bubble_cache_text_ = bubble_text_;
  bubble_cache_w_ = win_w;
  bubble_cache_dpi_ = dpi;
  bubble_cache_style_fp_ = style_fp;
  return true;
}

void PetWindow::StampBubble(BYTE* bits, int w, int total_h) {
  if (!BubbleVisible() || !bits || w <= 0 || total_h <= 0) {
    return;
  }
  if (!EnsureBubbleBitmap()) {
    return;
  }
  const float s = (current_dpi_ > 0 ? current_dpi_ : 96) / 96.f;
  const DWORD el = GetTickCount() - bubble_show_tick_;
  int alpha = 235;
  int rise = 0;
  if (el < 180 && !SystemReducedMotion()) {
    const float t = el / 180.f;
    const float e = 1.f - (1.f - t) * (1.f - t);
    alpha = static_cast<int>(110.f + (235.f - 110.f) * e);
    rise = static_cast<int>((1.f - e) * 5.f * s);
  }
  StampPargb(bits, w, total_h, bubble_pargb_.data(), bubble_bmp_w_,
             bubble_bmp_h_, w / 2, bubble_bmp_h_ / 2 + rise, bubble_bmp_w_,
             bubble_bmp_h_, alpha, false);
}

// ---- Pet-reaction particle sprites --------------------------------------
// Built once at 2x and stamped with StampPargb. Sizes are the source
// bitmap dimensions; display sizes are derived in StampHearts.
namespace {
constexpr int kFxHeartW = 38;
constexpr int kFxHeartH = 36;
constexpr int kFxLeafW = 40;
constexpr int kFxLeafH = 28;
constexpr int kFxStarW = 38;
constexpr int kFxStarH = 38;
}  // namespace

void PetWindow::EnsureParticleBitmaps() {
  if (fx_tried_) {
    return;
  }
  fx_tried_ = true;
  EnsureGdiplus();
  {  // Heart (hoodie & default): two lobes + tapering bottom, pink.
    Gdiplus::Bitmap bmp(kFxHeartW, kFxHeartH, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::SolidBrush br(Gdiplus::Color(255, 255, 90, 120));
    g.FillEllipse(&br, 2.f, 2.f, 16.f, 16.f);
    g.FillEllipse(&br, 20.f, 2.f, 16.f, 16.f);
    const Gdiplus::PointF tri[3] = {{3.f, 11.f}, {35.f, 11.f}, {19.f, 34.f}};
    g.FillPolygon(&br, tri, 3);
    Gdiplus::SolidBrush hi(Gdiplus::Color(110, 255, 255, 255));
    g.FillEllipse(&hi, 8.f, 6.f, 7.f, 5.f);
    ExtractPargb(bmp, kFxHeartW, kFxHeartH, &fx_heart_, nullptr);
  }
  {  // Leaf (xianjian): pointed leaf on a diagonal, green with a pale vein.
    Gdiplus::Bitmap bmp(kFxLeafW, kFxLeafH, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::GraphicsPath path;
    path.StartFigure();
    path.AddBezier(2.f, 22.f, 10.f, 4.f, 24.f, 0.f, 38.f, 6.f);
    path.AddBezier(38.f, 6.f, 30.f, 22.f, 16.f, 27.f, 2.f, 22.f);
    path.CloseFigure();
    Gdiplus::SolidBrush br(Gdiplus::Color(255, 96, 168, 92));
    g.FillPath(&br, &path);
    Gdiplus::Pen vein(Gdiplus::Color(255, 190, 230, 170), 2.2f);
    g.DrawLine(&vein, 6.f, 20.f, 33.f, 8.f);
    ExtractPargb(bmp, kFxLeafW, kFxLeafH, &fx_leaf_, nullptr);
  }
  {  // Sparkle (voyage): four-point gold star with a white core.
    Gdiplus::Bitmap bmp(kFxStarW, kFxStarH, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    const Gdiplus::PointF pts[8] = {
        {19.f, 1.f},  {24.5f, 13.5f}, {37.f, 19.f}, {24.5f, 24.5f},
        {19.f, 37.f}, {13.5f, 24.5f}, {1.f, 19.f},  {13.5f, 13.5f}};
    Gdiplus::SolidBrush br(Gdiplus::Color(255, 255, 214, 80));
    g.FillPolygon(&br, pts, 8);
    Gdiplus::SolidBrush core(Gdiplus::Color(200, 255, 255, 255));
    g.FillEllipse(&core, 15.f, 15.f, 8.f, 8.f);
    ExtractPargb(bmp, kFxStarW, kFxStarH, &fx_star_, nullptr);
  }
}

void PetWindow::StampHearts(BYTE* bits, int w, int h) {
  if (hearts_.empty() || !bits || w <= 0 || h <= 0) {
    return;
  }
  EnsureParticleBitmaps();
  const DWORD now = GetTickCount();
  // Particle display size tracks the pet's rendered height (the old GDI+
  // shapes were fixed-pixel: 8x5 leaves / 6x6 "hearts" at any DPI).
  const float scale =
      (std::max)(0.75f, (std::min)(2.2f, ScaledH() / 220.f));
  const bool xj = character_ == L"xianjian";
  const bool vy = _wcsicmp(character_.c_str(), L"voyage") == 0;
  for (size_t i = 0; i < hearts_.size(); ++i) {
    const Heart& hp = hearts_[i];
    const int age_ms = static_cast<int>(now - hp.born);
    if (age_ms < 0) {
      continue;
    }
    const float age = static_cast<float>(age_ms) / 1000.0f;
    const int alpha =
        (std::max)(0, static_cast<int>(220 * (1.0f - age / 1.1f)));
    if (alpha < 16) {
      continue;
    }
    const int px = static_cast<int>(hp.fx * w);
    const int py = static_cast<int>(hp.fy * h - age * 36.f * scale);
    if (xj) {
      if (fx_leaf_.empty()) {
        continue;
      }
      const int sway = static_cast<int>(
          std::lround(3 * std::sin(age * 3.f + hp.fx * 9.f) * scale));
      const int dw = static_cast<int>(std::lround(20 * scale));
      const int dh = static_cast<int>(std::lround(14 * scale));
      // Alternate the leaf's facing so the drift doesn't look stamped out.
      StampPargb(bits, w, h, fx_leaf_.data(), kFxLeafW, kFxLeafH, px + sway,
                 py, dw, dh, alpha, (i % 2) == 0);
    } else if (vy) {
      if (fx_star_.empty()) {
        continue;
      }
      const int d = static_cast<int>(std::lround(17 * scale));
      StampPargb(bits, w, h, fx_star_.data(), kFxStarW, kFxStarH, px, py, d,
                 d, alpha, false);
    } else {
      if (fx_heart_.empty()) {
        continue;
      }
      const int dw = static_cast<int>(std::lround(17 * scale));
      const int dh = static_cast<int>(std::lround(16 * scale));
      StampPargb(bits, w, h, fx_heart_.data(), kFxHeartW, kFxHeartH, px, py,
                 dw, dh, alpha, false);
    }
  }
}

void PetWindow::StampDropHover(BYTE* bits, int w, int h) {
  if (!bits || w <= 0 || h <= 0) {
    return;
  }
  // Ground ellipse under the feet: accent ring with a white outer
  // halo (caption-halo口径) so it reads on bright and dark wallpaper
  // alike, plus a soft accent wash inside. Premultiplied-over stamp
  // in sprite-area coordinates, like StampHearts.
  const FenceStylePreset& st =
      page_bar_preset_ ? *page_bar_preset_ : DefaultFenceStyle();
  const COLORREF accent = st.accent;
  const int ar = GetRValue(accent);
  const int ag = GetGValue(accent);
  const int ab = GetBValue(accent);
  const double cx = w * 0.5;
  const double cy = h - (std::max)(6.0, h * 0.045);
  const double rx = w * 0.42;
  const double ry = (std::max)(7.0, h * 0.055);
  const int x0 = (std::max)(0, static_cast<int>(cx - rx - 4));
  const int x1 = (std::min)(w - 1, static_cast<int>(cx + rx + 4));
  const int y0 = (std::max)(0, static_cast<int>(cy - ry - 4));
  const int y1 = (std::min)(h - 1, static_cast<int>(cy + ry + 4));
  auto stamp = [&](int x, int y, int r, int g, int b, int alpha) {
    if (alpha <= 0) {
      return;
    }
    BYTE* d = bits + (static_cast<size_t>(y) * w + x) * 4;
    const int inv = 255 - alpha;
    d[0] = static_cast<BYTE>(b * alpha / 255 + d[0] * inv / 255);
    d[1] = static_cast<BYTE>(g * alpha / 255 + d[1] * inv / 255);
    d[2] = static_cast<BYTE>(r * alpha / 255 + d[2] * inv / 255);
    d[3] = static_cast<BYTE>(alpha + d[3] * inv / 255);
  };
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      const double dx = (x - cx) / rx;
      const double dy = (y - cy) / ry;
      const double q = std::sqrt(dx * dx + dy * dy);
      if (q < 0.86) {
        stamp(x, y, ar, ag, ab, 36);  // soft wash inside the ring
      } else if (q <= 1.0) {
        stamp(x, y, ar, ag, ab, 235);  // accent ring
      } else if (q <= 1.10) {
        stamp(x, y, 255, 255, 255, 200);  // white halo outside
      }
    }
  }
}

void PetWindow::ClampToWorkArea() {
  if (!hwnd_ || dragging_ || falling_) {
    return;
  }
  RECT rc{static_cast<LONG>(pos_x_), static_cast<LONG>(pos_y_),
          static_cast<LONG>(pos_x_) + ScaledW(),
          static_cast<LONG>(pos_y_) + ScaledH()};
  const RECT before = rc;
  // Existing-areas clamp (not nearest-monitor): a pet whose monitor
  // vanished lands on a real work area; one merely under a moved
  // taskbar slides the minimum distance back inside.
  rc = ClampRectToExistingWorkAreas(rc);
  // ClampRectToExistingWorkAreas 仅救援拔掉副屏的窗口；再严格钳制到
  // 当前显示器 work 区，确保任务栏换边/增高时宠物立即退让、不压任务栏。
  ClampRectToWorkArea(&rc);
  const bool moved = (rc.left != before.left || rc.top != before.top);
  if (moved) {
    pos_x_ = static_cast<float>(rc.left);
    pos_y_ = static_cast<float>(rc.top);
  }
  RebaseFloor();
  const bool floor_pulled = pos_y_ > base_y_;
  if (floor_pulled) {
    pos_y_ = base_y_;
  }
  if (moved || floor_pulled) {
    present_dirty_ = true;
    chrome_dirty_ = true;
    Present();
  }
  PlacePages();
  PlaceMenu();
}

void PetWindow::PresentMoveOnly() {
  if (!hwnd_ || !present_content_valid_ || !present_dc_ || !present_bits_) {
    Present();
    return;
  }
  const int w = (std::max)(1, ScaledW());
  const int h = (std::max)(1, ScaledH() + BubbleExtraH());
  if (w != present_buf_w_ || h != present_buf_h_ ||
      frame_i_ != present_frame_i_ || facing_ != present_facing_ ||
      CrossfadeActive() || PoseTransFrac() > 0.f || OverlayActive() ||
      BubbleVisible() ||
      BreathScaleQ(character_, pose_, anim_time_s_,
                   frames_pargb_.size() >= 12) != present_breath_q_) {
    Present();
    return;
  }
  {
    const LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if ((ex & WS_EX_LAYERED) == 0) {
      SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    }
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  POINT origin{static_cast<int>(pos_x_), PresentOriginY()};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  if (!UpdateOverlayLayered(hwnd_, screen, &origin, &size, present_dc_, &src, 0,
                            &blend, ULW_ALPHA)) {
    const LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    if (!UpdateOverlayLayered(hwnd_, screen, &origin, &size, present_dc_, &src,
                              0, &blend, ULW_ALPHA)) {
      present_content_valid_ = false;
      LogLine(L"[pet] UpdateLayeredWindow(move) failed err=%lu size=%dx%d",
              GetLastError(), w, h);
    }
  }
  ReleaseDC(nullptr, screen);
}

void PetWindow::Present() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  // ULW-only path: never SetWindowPos here. SetWindowPos clears the layered
  // bitmap (blank pet) and was also thrashing the desktop band → jank while
  // standing. Position/size are carried by UpdateLayeredWindow pptDst+SIZE.
  // No SetWindowRgn either — ULW_ALPHA already hit-tests by alpha.
  const int w = (std::max)(1, ScaledW());
  const int sh = (std::max)(1, ScaledH());
  const int extra = BubbleExtraH();
  const int h = sh + extra;  // DIB height: bubble band + sprite area
  const int ox = static_cast<int>(pos_x_);
  const int oy = PresentOriginY();

  if (mask_rgn_) {
    SetWindowRgn(hwnd_, nullptr, FALSE);
    DeleteObject(mask_rgn_);
    mask_rgn_ = nullptr;
  }

  // Win11: SoftSeat/Raise can leave WS_EX_LAYERED with a dead ULW surface.
  // Toggle layered (while keeping mapped) so the next blit sticks — same
  // repair as PublicHost::ForceRemapPresent, without a hide flash.
  {
    const LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if ((ex & WS_EX_LAYERED) == 0) {
      SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    }
  }

  if (!EnsurePresentBuffer(w, h)) {
    present_content_valid_ = false;
    return;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return;
  }
  HDC mem = present_dc_;
  void* bits = present_bits_;
  std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4);

  // Fast path: blit the pre-scaled / premultiplied / mirrored cel cache with
  // the soft-bob Y offset — no GDI+ scale and no full-buffer premultiply on
  // the Present path. Crossfade lerps the two cached cels in premultiplied
  // space (all four BGRA channels), which is what avoids the black fringes
  // the old GDI+ straight-alpha crossfade produced on transparent edges.
  bool soft_pargb = false;
  // Hearts/leaves/sparkles no longer force the GDI+ path: they are
  // stamped into the DIB below (StampHearts), over either render path.
  // Sleep/lie normally render via Paint (GDI+ Zzz), but while a seam
  // dissolve into sleep is running (enter→sleep, AUDIT3) the blend
  // only exists on this premultiplied fast path — take it for those
  // ~150ms (Zzz pauses, bob/breath formulas are shared), then Paint
  // resumes once trans_active_ retires.
  if ((pose_ != L"sleep" && pose_ != L"lie") || trans_active_) {
    const PetMotion motion =
        ComputePetMotion(character_, pose_, anim_time_s_);
    const int bob_y = static_cast<int>(std::lround(motion.bob));
    present_bob_y_ = bob_y;
    auto* dst = static_cast<BYTE*>(bits);
    const int stride = w * 4;
    // v2 layer B: breathing micro-scale. The cel is drawn at a quantized
    // (0.5%-step) size, bottom-anchored inside the unchanged window
    // buffer; GetScaledCelPtr caches per size step, so the GDI+ resize
    // runs only when the step changes (a few times per breath cycle).
    const int breath_q =
        dragging_ ? 1000
                  : BreathScaleQ(character_, pose_, anim_time_s_,
                                 frames_pargb_.size() >= 12);
    present_breath_q_ = breath_q;
    const int dw =
        (std::max)(1, static_cast<int>(std::lround(w * breath_q / 1000.0)));
    const int dh =
        (std::max)(1, static_cast<int>(std::lround(sh * breath_q / 1000.0)));
    const std::vector<BYTE>* present_cel = nullptr;
    if (!frames_pargb_.empty()) {
      present_cel = GetScaledCelPtr(frame_i_, dw, dh);
      if (present_cel) {
        last_good_frame_i_ = frame_i_;
      } else if (last_good_frame_i_ >= 0 &&
                 last_good_frame_i_ <
                     static_cast<int>(frames_pargb_.size()) &&
                 last_good_frame_i_ != frame_i_) {
        // Bad cel (AUDIT7 F3): hold the last good frame instead of
        // dropping to the placeholder blob for one cel interval.
        present_cel = GetScaledCelPtr(last_good_frame_i_, dw, dh);
      }
    }
    if (present_cel) {
      const std::vector<BYTE>* cur_cel = present_cel;
      const int next_i = CrossfadeActive() ? CrossfadeNextIndex() : -1;
      const std::vector<BYTE>* next_cel =
          (next_i >= 0 && next_i != frame_i_)
              ? GetScaledCelPtr(next_i, dw, dh)
              : nullptr;
      // v2 layer C: pose transition dissolves the captured outgoing cel
      // into the current cel with a smoothstep ease (150ms window).
      bool use_trans = false;
      int t255 = 0;
      const float tf = PoseTransFrac();
      if (tf >= 1.f) {
        trans_active_ = false;
      } else if (tf > 0.f && EnsureTransCel(dw, dh)) {
        const float ease = tf * tf * (3.f - 2.f * tf);
        t255 = static_cast<int>(std::lround(ease * 255.f));
        use_trans = t255 > 0;
      }
      const float frac = use_trans ? 0.f : CrossfadeFrac();
      const int f255 = static_cast<int>(std::lround(frac * 255.f));
      const bool blend = f255 > 0 && next_cel && !next_cel->empty();
      const int dstride = dw * 4;
      const int x_off = (w - dw) / 2;
      // Bottom-anchored to the DIB bottom (feet stay planted); with a
      // bubble up, this also lands the cel below the bubble band.
      const int y_off = h - dh;
      // Horizontal clip: at breath steps above 100% dw > w and x_off goes
      // negative — never write outside the row.
      int dx0 = x_off;
      int sx0 = 0;
      int copy_w = dw;
      if (dx0 < 0) {
        sx0 = -dx0;
        copy_w += dx0;
        dx0 = 0;
      }
      if (dx0 + copy_w > w) {
        copy_w = w - dx0;
      }
      const int copy_bytes = copy_w * 4;
      for (int y = 0; y < dh; ++y) {
        const int dy = y + y_off + bob_y;
        if (dy < 0 || dy >= h) {
          continue;
        }
        BYTE* out = dst + static_cast<size_t>(dy) * stride + dx0 * 4;
        const BYTE* a_row = cur_cel->data() +
                            static_cast<size_t>(y) * dstride + sx0 * 4;
        if (use_trans) {
          const BYTE* b_row = trans_scaled_.data() +
                              static_cast<size_t>(y) * dstride + sx0 * 4;
          for (int i = 0; i < copy_bytes; ++i) {
            out[i] = static_cast<BYTE>(
                (b_row[i] * (255 - t255) + a_row[i] * t255 + 127) / 255);
          }
        } else if (!blend) {
          std::memcpy(out, a_row, static_cast<size_t>(copy_bytes));
        } else {
          const BYTE* b_row = next_cel->data() +
                              static_cast<size_t>(y) * dstride + sx0 * 4;
          for (int i = 0; i < copy_bytes; ++i) {
            out[i] = static_cast<BYTE>(
                (a_row[i] * (255 - f255) + b_row[i] * f255 + 127) / 255);
          }
        }
      }
      soft_pargb = true;
    } else if (frames_pargb_.empty() && !sprite_pargb_.empty()) {
      // Single-sprite fallback (no pose pack): 1:1 PARGB blit, as before.
      const int bw = sprite_w_;
      const int bh = sprite_h_;
      const BYTE* pargb = sprite_pargb_.data();
      if (facing_ < 0) {
        if (sprite_pargb_flip_.empty() &&
            static_cast<int>(sprite_pargb_.size()) >= bw * bh * 4) {
          sprite_pargb_flip_.resize(sprite_pargb_.size());
          for (int y = 0; y < bh; ++y) {
            const BYTE* row =
                sprite_pargb_.data() + static_cast<size_t>(y) * bw * 4;
            BYTE* out =
                sprite_pargb_flip_.data() + static_cast<size_t>(y) * bw * 4;
            for (int x = 0; x < bw; ++x) {
              const BYTE* p = row + (bw - 1 - x) * 4;
              BYTE* q = out + x * 4;
              q[0] = p[0];
              q[1] = p[1];
              q[2] = p[2];
              q[3] = p[3];
            }
          }
        }
        if (!sprite_pargb_flip_.empty()) {
          pargb = sprite_pargb_flip_.data();
        }
      }
      if (bw == w && bh == sh &&
          static_cast<int>(sprite_pargb_.size()) >= bw * bh * 4) {
        for (int y = 0; y < bh; ++y) {
          const int dy = y + extra + bob_y;
          if (dy < 0 || dy >= h) {
            continue;
          }
          std::memcpy(dst + static_cast<size_t>(dy) * stride,
                      pargb + static_cast<size_t>(y) * stride,
                      static_cast<size_t>(stride));
        }
        soft_pargb = true;
      }
    }
  }
  if (!soft_pargb) {
    Paint(mem);
    // GDI+ → HDC writes straight alpha; ULW_ALPHA needs premultiplied.
    auto* px = static_cast<BYTE*>(bits);
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < n; ++i) {
      BYTE* p = px + i * 4;
      const unsigned a = p[3];
      if (a == 0) {
        p[0] = p[1] = p[2] = 0;
      } else if (a < 255) {
        if (p[0] > a || p[1] > a || p[2] > a) {
          p[0] = static_cast<BYTE>((p[0] * a) / 255);
          p[1] = static_cast<BYTE>((p[1] * a) / 255);
          p[2] = static_cast<BYTE>((p[2] * a) / 255);
        }
      }
    }
  }
  // v3 overlay props ride on top of whichever render path produced the
  // cel (both leave the DIB premultiplied at this point). Props and
  // particles are addressed in sprite-area coordinates, so they get a
  // bits pointer shifted past the bubble band; the bubble itself is
  // stamped last, over the full DIB.
  BYTE* sprite_bits =
      static_cast<BYTE*>(bits) + static_cast<size_t>(extra) * w * 4;
  StampOverlayProps(sprite_bits, w, sh);
  StampHearts(sprite_bits, w, sh);
  if (drop_hover_) {
    StampDropHover(sprite_bits, w, sh);
  }
  StampBubble(static_cast<BYTE*>(bits), w, h);
  POINT origin{ox, oy};
  SIZE size{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  bool ok = UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0,
                                 &blend, ULW_ALPHA);
  if (!ok) {
    // Dead layered surface: reset WS_EX_LAYERED once and retry (PublicHost).
    const LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    ok = UpdateOverlayLayered(hwnd_, screen, &origin, &size, mem, &src, 0,
                              &blend, ULW_ALPHA);
    if (!ok) {
      LogLine(L"[pet] UpdateLayeredWindow failed err=%lu size=%dx%d",
              GetLastError(), w, h);
    }
  }
  present_content_valid_ = ok;
  if (ok) {
    present_frame_i_ = frame_i_;
    present_facing_ = facing_;
    present_anim_time_s_ = anim_time_s_;
  }

  ReleaseDC(nullptr, screen);
}
