#include "fence_style.h"

#include <Windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <string>

#pragma comment(lib, "gdiplus.lib")

namespace {

// 成套主题（2026-12-11，规格 desktidy_theme_mockup/DESIGN.md，数值与
// render_themes.py 同源）：6 套主题 + 跟随壁纸自适应。每套单独设计面板
// 透明度（三停靠 alpha）与色差，材质语言（纹理/sheen/边框/装饰母题/
// 饰品/底衬/阴影）逐套不同，分区/岛/Dock/气泡同源派生。
// 与旧 9 预设映射：mica 雾白→cloud 云白（新 id）、slate 静谧灰→obsidian
// 退役、cream 奶油→cloud 退役，其余保留 id 原地升级（见 Normalize）。
// 字段序：id, name, background(下止点), bg_top(上止点), accent, title,
// alpha(=alpha_mid 代表值), radius, specular, plate(ARGB), shadow(ARGB),
// light, bg_mid, mid_pos%, alpha 上/中/下, texture+alpha, sheen+ARGB,
// edge+ARGB, plate_radius+plate_edge, title_dot, decor+ARGB,
// ornament+ARGB+size+资产stem, island/dock/bubble alpha,
// shadow_blur/dy, tab_radius。
constexpr FenceStylePreset kPresets[] = {
    // 1. 云白（标杆；纯白玻璃高透轻盈：α158→156→140，极小色差靠折射
    //    双层亮边立形，细噪点+镜面带，环点+角折射弧，云朵饰品）
    {"cloud", L"云白", RGB(0xE4, 0xED, 0xF4), RGB(0xFF, 0xFF, 0xFF),
     RGB(0x4A, 0x7C, 0xC2), RGB(0x22, 0x30, 0x3E), 156, 24, 115,
     0x42FFFFFF, 0x341F2E3D, true,
     RGB(0xF4, 0xF8, 0xFB), 50, 158, 156, 140,
     FenceTexture::kNoise, 12,
     FenceSheen::kMirror, 0x42FFFFFF,
     FenceEdge::kRefract, 0xE1FFFFFF,
     14, 0x1C4A7CC2,
     FenceTitleDot::kRing,
     FenceDecor::kCornerGlint, 0xFFFFFFFF,
     FenceOrnament::kCloud, 0xFF4A7CC2, 30, "cloud",
     218, 212, 232, 16, 8, 15},

    // 2. 曜石（默认；黑玻璃近实沉稳：α240→236→242，斜切刃光切近黑，
    //    冷蓝发丝边+角刻度 L 标，菱形宝石饰品，对比最高）
    {"obsidian", L"曜石", RGB(0x05, 0x07, 0x0A), RGB(0x26, 0x2E, 0x3A),
     RGB(0x82, 0xAC, 0xF9), RGB(0xEE, 0xF2, 0xF7), 236, 14, 100,
     0x1A9AB8FF, 0x8C000000, false,
     RGB(0x12, 0x17, 0x1F), 40, 240, 236, 242,
     FenceTexture::kNone, 0,
     FenceSheen::kBlade, 0x34DCE9FF,
     FenceEdge::kHairline, 0x699AB8FF,
     8, 0x249AB8FF,
     FenceTitleDot::kRound,
     FenceDecor::kCornerTicks, 0xBE82ACF9,
     FenceOrnament::kGem, 0xFF82ACF9, 30, "obsidian",
     242, 240, 244, 9, 4, 10},

    // 3. 青瓷（瓷釉：α190→180→184 釉色沉底，开片纹+釉面光带，青釉边
    //    双层，青玉如意饰品+右下瓷瓶水印）
    {"celadon", L"青瓷", RGB(0xB4, 0xD6, 0xBF), RGB(0xF3, 0xF9, 0xF4),
     RGB(0x0C, 0x75, 0x63), RGB(0x14, 0x38, 0x2F), 180, 22, 110,
     0x4DE0F8E9, 0x4214382F, true,
     RGB(0xDC, 0xED, 0xE1), 50, 190, 180, 184,
     FenceTexture::kCrackle, 46,
     FenceSheen::kGlazeBand, 0x3AEFFFF4,
     FenceEdge::kGlaze, 0x967FB49B,
     12, 0x1A145040,
     FenceTitleDot::kSeal,
     FenceDecor::kSealWatermark, 0x240C7563,
     FenceOrnament::kSeal, 0xFF0C7563, 30, "celadon",
     230, 226, 236, 13, 7, 14},

    // 4. 暮金（拉丝金属半透暖调：α208→202→210，琥珀顶光→深棕大色差，
    //    横拉丝+暖顶光，金属金边，金线分隔+四角铆钉，金怀表饰品）
    {"sunset", L"暮金", RGB(0x17, 0x0E, 0x07), RGB(0x6B, 0x4A, 0x28),
     RGB(0xF0, 0xAC, 0x45), RGB(0xFD, 0xF3, 0xE3), 202, 16, 105,
     0x1FFFBE66, 0x7C180C02, false,
     RGB(0x33, 0x20, 0x0F), 45, 208, 202, 210,
     FenceTexture::kBrushed, 26,
     FenceSheen::kSoftTop, 0x30FFD9A0,
     FenceEdge::kMetal, 0xAFE8B96A,
     10, 0x2EF0AC45,
     FenceTitleDot::kRound,
     FenceDecor::kRivetsGoldLine, 0xDCE8B96A,
     FenceOrnament::kWatch, 0xFFF0AC45, 30, "sunset",
     234, 230, 238, 13, 6, 11},

    // 5. 深海（深海光晕纵深辉光：α224→226→232，水面光→海底黑最大色差，
    //    底部辉光+三层青辉光边+底部波纹线，贝壳饰品）
    {"navy", L"深海", RGB(0x03, 0x0D, 0x18), RGB(0x1E, 0x4E, 0x73),
     RGB(0x45, 0xC8, 0xF5), RGB(0xEA, 0xF4, 0xFF), 226, 20, 110,
     0x2154CCFF, 0x8002101F, false,
     RGB(0x0B, 0x24, 0x38), 50, 224, 226, 232,
     FenceTexture::kNone, 0,
     FenceSheen::kBottomGlow, 0x5C2FB9E8,
     FenceEdge::kGlow, 0x5C45C8F5,
     12, 0x2A54CCFF,
     FenceTitleDot::kRound,
     FenceDecor::kWave, 0x7845C8F5,
     FenceOrnament::kShell, 0xFF45C8F5, 30, "navy",
     238, 234, 240, 17, 8, 13},

    // 6. 琉璃（液态玻璃极透折射：α58→45→32 近零色差，靠折射双层边+
    //    角闪光+底衬立秩序，镜面带，棱镜水滴饰品；岛 α196 为可读下限（AUDIT5 A7：muted 次级字压黑壁纸岛面须 ≥4.5）。
    //    底衬 α41 冰蓝淡底（原 α128 白压极透面板过曝，整片像选中态；
    //    2026-12-11 实机校准，描边同步 α130→48）。
    //    id 保留 liquid_glass，饰品资产 stem 为 glass）
    {"liquid_glass", L"琉璃", RGB(0xEA, 0xF4, 0xFF), RGB(0xFF, 0xFF, 0xFF),
     RGB(0x2E, 0x6B, 0x96), RGB(0x0E, 0x20, 0x30), 45, 26, 140,
     0x29DCECF8, 0x2A1F2E3D, true,
     RGB(0xF4, 0xFA, 0xFF), 50, 58, 45, 32,
     FenceTexture::kNone, 0,
     FenceSheen::kMirror, 0x50FFFFFF,
     FenceEdge::kRefract, 0xF0FFFFFF,
     16, 0x30FFFFFF,
     FenceTitleDot::kRing,
     FenceDecor::kCornerGlint, 0xFFFFFFFF,
     FenceOrnament::kDrop, 0xFF2E6B96, 30, "glass",
     196, 168, 196, 19, 10, 15},
};

}  // namespace

// Chameleon helpers are defined further down (they need GDI+ and the wallpaper
// sampler, which stay local to this TU). Declared here so the style lookup can
// use them without a second translation unit.
namespace {
FenceStylePreset& ChameleonPreset();
}  // namespace

const FenceStylePreset& DefaultFenceStyle() {
  // 默认 obsidian（曜石）；表序按 DESIGN 主题清单（云白在前），故按 id 取。
  for (const auto& p : kPresets) {
    if (std::string(p.id) == "obsidian") {
      return p;
    }
  }
  return kPresets[0];
}

const FenceStylePreset* FenceStyleById(const std::string& id) {
  const std::string key = NormalizeFenceStyleId(id);
  if (key == kChameleonStyleId) {
    // Resolve lazily: the palette needs GDI+ and a wallpaper read, which must
    // not happen during static init or on a thread without GDI+ started.
    if (!ChameleonPaletteReady()) {
      RefreshChameleonPalette();
    }
    return &ChameleonPreset();
  }
  for (const auto& p : kPresets) {
    if (key == p.id) {
      return &p;
    }
  }
  return &DefaultFenceStyle();
}

std::vector<const FenceStylePreset*> AllFenceStyles() {
  std::vector<const FenceStylePreset*> out;
  for (const auto& p : kPresets) {
    out.push_back(&p);
  }
  // Chameleon rides along as the last entry so the fence menu / settings chips
  // offer it without a second code path.
  if (!ChameleonPaletteReady()) {
    RefreshChameleonPalette();
  }
  out.push_back(&ChameleonPreset());
  return out;
}

// ---------------------------------------------------------------------------
// Chameleon palette
// ---------------------------------------------------------------------------
namespace {

// Runtime preset backing FenceStyleById("chameleon"). The struct stores
// `const char*` / `const wchar_t*`, so the strings must outlive the result —
// these are function-local statics, not stack buffers.
FenceStylePreset& ChameleonPreset() {
  // Pre-sample default: dark state in the obsidian material language
  // (teal instance); RefreshChameleonPalette overwrites every field from
  // the wallpaper sample, switching the whole material language by
  // lightness (dark → obsidian, light → cloud).
  static FenceStylePreset s_preset = {
      kChameleonStyleId, L"跟随壁纸", RGB(0x04, 0x0A, 0x09),
      RGB(0x1C, 0x2E, 0x2B), RGB(0x7F, 0xD1, 0xC0), RGB(0xEF, 0xFA, 0xF6),
      236, 14, 100, 0x217FD1C0, 0x8C000000, false,
      RGB(0x0E, 0x1A, 0x18), 40, 240, 236, 242,
      FenceTexture::kNone, 0,
      FenceSheen::kBlade, 0x34D8FFF4,
      FenceEdge::kHairline, 0x697FD1C0,
      8, 0x2E7FD1C0,
      FenceTitleDot::kRound,
      FenceDecor::kCornerTicks, 0xBE7FD1C0,
      FenceOrnament::kGem, 0xFF7FD1C0, 30, "obsidian",
      242, 240, 244, 9, 4, 10};
  return s_preset;
}

bool g_chameleon_ready = false;
// Last sampled wallpaper identity (path + size + mtime). ImmersiveColorSet /
// repeat WM_SETTINGCHANGE notifications re-ran the full-image GDI+ decode
// even when the wallpaper file had not changed.
std::wstring g_wallpaper_cache_key;
double g_wallpaper_hue = 210.0;
double g_wallpaper_value = 0.25;
bool g_wallpaper_has_chroma = false;
bool g_wallpaper_ok = false;

// RGB → HSV. Hue in [0,360), saturation/value in [0,1].
void RgbToHsv(int r, int g, int b, double* h, double* s, double* v) {
  const double rf = r / 255.0;
  const double gf = g / 255.0;
  const double bf = b / 255.0;
  const double mx = (std::max)(rf, (std::max)(gf, bf));
  const double mn = (std::min)(rf, (std::min)(gf, bf));
  const double d = mx - mn;
  *v = mx;
  *s = mx <= 0.0 ? 0.0 : d / mx;
  double hue = 0.0;
  if (d > 0.0) {
    if (mx == rf) {
      hue = 60.0 * ((gf - bf) / d);
      if (hue < 0.0) {
        hue += 360.0;
      }
    } else if (mx == gf) {
      hue = 60.0 * (((bf - rf) / d) + 2.0);
    } else {
      hue = 60.0 * (((rf - gf) / d) + 4.0);
    }
  }
  *h = hue;
}

void HsvToRgb(double h, double s, double v, int* r, int* g, int* b) {
  const double c = v * s;
  const double hp = h / 60.0;
  const double x = c * (1.0 - std::fabs(std::fmod(hp, 2.0) - 1.0));
  double r1 = 0, g1 = 0, b1 = 0;
  if (hp < 1) {
    r1 = c; g1 = x;
  } else if (hp < 2) {
    r1 = x; g1 = c;
  } else if (hp < 3) {
    g1 = c; b1 = x;
  } else if (hp < 4) {
    g1 = x; b1 = c;
  } else if (hp < 5) {
    r1 = x; b1 = c;
  } else {
    r1 = c; b1 = x;
  }
  const double m = v - c;
  auto to8 = [&](double f) {
    const int i = static_cast<int>((f + m) * 255.0 + 0.5);
    return (std::min)(255, (std::max)(0, i));
  };
  *r = to8(r1);
  *g = to8(g1);
  *b = to8(b1);
}

// Read the wallpaper and return its dominant hue plus mean luminance.
// Falls back to the solid desktop background colour when the wallpaper is a
// solid fill (or unreadable), so chameleon still tracks the user's colour.
void SampleWallpaperHue(double* hue, double* value, bool* has_chroma, bool* ok) {
  *has_chroma = false;
  *hue = 210.0;   // navy-ish default
  *value = 0.25;
  *ok = false;

  // Cache by wallpaper file identity: unchanged file (or unchanged solid
  // desktop colour) returns the previous sample without re-decoding.
  wchar_t cache_path[MAX_PATH] = {};
  SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, cache_path, 0);
  std::wstring cache_key = cache_path;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (cache_path[0] &&
      GetFileAttributesExW(cache_path, GetFileExInfoStandard, &fad)) {
    cache_key += L"|" + std::to_wstring(fad.nFileSizeHigh) + L":" +
                 std::to_wstring(fad.nFileSizeLow) + L":" +
                 std::to_wstring(fad.ftLastWriteTime.dwHighDateTime) + L":" +
                 std::to_wstring(fad.ftLastWriteTime.dwLowDateTime);
  } else {
    cache_key += L"|solid:" + std::to_wstring(GetSysColor(COLOR_DESKTOP));
  }
  if (!g_wallpaper_cache_key.empty() && cache_key == g_wallpaper_cache_key) {
    *hue = g_wallpaper_hue;
    *value = g_wallpaper_value;
    *has_chroma = g_wallpaper_has_chroma;
    *ok = g_wallpaper_ok;
    return;
  }
  auto store_cache = [&]() {
    g_wallpaper_cache_key = cache_key;
    g_wallpaper_hue = *hue;
    g_wallpaper_value = *value;
    g_wallpaper_has_chroma = *has_chroma;
    g_wallpaper_ok = *ok;
  };

  // Hue histogram: 24 buckets × 15°. Saturation-weighted so a big grey field
  // does not drown the actual coloured content.
  double bucket_w[24] = {};
  // Weighted circular sums per bucket: the winning hue is refined from
  // the actual sample angles (best bucket ± neighbours) instead of
  // snapping to the 15° bucket centre, which could shift the whole
  // palette by up to 7.5° from the wallpaper's real dominant hue.
  double bucket_cos[24] = {};
  double bucket_sin[24] = {};
  double lum_sum = 0.0;
  int samples = 0;

  wchar_t path[MAX_PATH] = {};
  SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0);
  if (path[0] && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
    Gdiplus::Bitmap bmp(path);
    if (bmp.GetLastStatus() == Gdiplus::Ok && bmp.GetWidth() > 0 &&
        bmp.GetHeight() > 0) {
      const UINT w = bmp.GetWidth();
      const UINT h = bmp.GetHeight();
      // 24×24 sparse grid: 12×12 aliased against stripes/checkerboard
      // textures (every sample landing on the same phase); 576 GetPixel
      // calls are still trivial next to the full-image decode.
      const UINT step_x = (std::max)(1u, w / 24);
      const UINT step_y = (std::max)(1u, h / 24);
      for (UINT y = step_y / 2; y < h; y += step_y) {
        for (UINT x = step_x / 2; x < w; x += step_x) {
          Gdiplus::Color c;
          if (bmp.GetPixel(static_cast<INT>(x), static_cast<INT>(y), &c) !=
              Gdiplus::Ok) {
            continue;
          }
          const int r = c.GetR();
          const int g = c.GetG();
          const int b = c.GetB();
          double hh = 0, ss = 0, vv = 0;
          RgbToHsv(r, g, b, &hh, &ss, &vv);
          lum_sum += 0.299 * r + 0.587 * g + 0.114 * b;
          ++samples;
          if (ss < 0.12) {
            continue;  // near-grey carries no usable hue
          }
          int idx = static_cast<int>(hh / 15.0) % 24;
          const double weight = ss * vv;
          bucket_w[idx] += weight;
          const double rad = hh * 3.141592653589793 / 180.0;
          bucket_cos[idx] += weight * std::cos(rad);
          bucket_sin[idx] += weight * std::sin(rad);
        }
      }
    }
  }
  if (samples == 0) {
    // Solid colour desktop (no wallpaper file): sample GetSysColor(COLOR_DESKTOP).
    const COLORREF desk_c = GetSysColor(COLOR_DESKTOP);
    const int r = GetRValue(desk_c);
    const int g = GetGValue(desk_c);
    const int b = GetBValue(desk_c);
    double hh = 0, ss = 0, vv = 0;
    RgbToHsv(r, g, b, &hh, &ss, &vv);
    *value = (0.299 * r + 0.587 * g + 0.114 * b) / 255.0;
    *ok = true;
    if (ss >= 0.12) {
      *hue = hh;
      *has_chroma = true;
    }
    store_cache();
    return;
  }
  *value = (lum_sum / samples) / 255.0;
  *ok = true;

  int best = -1;
  double best_w = 0.0;
  for (int i = 0; i < 24; ++i) {
    if (bucket_w[i] > best_w) {
      best_w = bucket_w[i];
      best = i;
    }
  }
  if (best >= 0 && best_w > 0.0) {
    double cx = 0.0;
    double cy = 0.0;
    for (int d = -1; d <= 1; ++d) {
      const int idx = (best + d + 24) % 24;
      cx += bucket_cos[idx];
      cy += bucket_sin[idx];
    }
    double refined = std::atan2(cy, cx) * 180.0 / 3.141592653589793;
    if (refined < 0.0) {
      refined += 360.0;
    }
    // Guard: a bimodal neighbour set must not drag the result out of
    // the winning bucket's neighbourhood.
    double delta = refined - (best * 15.0 + 7.5);
    if (delta > 180.0) delta -= 360.0;
    if (delta < -180.0) delta += 360.0;
    *hue = (delta >= -22.5 && delta <= 22.5) ? refined
                                             : best * 15.0 + 7.5;
    *has_chroma = true;
    store_cache();
    return;
  }
  store_cache();
  // No saturated content: keep the neutral default hue but still honour the
  // wallpaper's lightness so a white desktop gets a light fence.
}

}  // namespace

void RefreshChameleonPalette() {
  double hue = 210.0;
  double value = 0.25;
  bool has_chroma = false;
  bool ok = false;
  SampleWallpaperHue(&hue, &value, &has_chroma, &ok);
  FenceStylePreset& p = ChameleonPreset();
  // 成套主题口径：自适应不是第七套配色，而是借材质语言——深色壁纸借
  // 曜石（近实 α240/236/242、斜切刃光、冷发丝边、角刻度、宝石饰品、
  // r14、紧影），浅色壁纸借云白（高透 α158/156/140、细噪点、镜面带、
  // 折射双层、角折射弧、云朵饰品、r24、柔影）；三停靠/accent/plate/
  // shadow/饰品主色一律由采样色相派生，明暗切换随 chrome 重建生效。
  auto argb = [](int a, COLORREF c) {
    return (static_cast<DWORD>(a) << 24) |
           (static_cast<DWORD>(GetRValue(c)) << 16) |
           (static_cast<DWORD>(GetGValue(c)) << 8) |
           static_cast<DWORD>(GetBValue(c));
  };
  auto hsv = [&](double s, double v) {
    int r = 0, g = 0, b = 0;
    HsvToRgb(has_chroma ? hue : 210.0, has_chroma ? s : s * 0.35, v, &r, &g,
             &b);
    return RGB(r, g, b);
  };
  p.ornament_size = 30;
  // Hysteresis around the light/dark flip: a mid-tone or bimodal
  // wallpaper (mean ≈ threshold) otherwise flip-flops the whole
  // material language on every slideshow tick / re-sample. Inside
  // [0.50, 0.60) keep the previous state once one exists; the first
  // sample still uses the plain 0.55 threshold.
  const bool light_state =
      (g_chameleon_ready && value >= 0.50 && value < 0.60)
          ? p.light
          : value >= 0.55;
  if (light_state) {
    // ---- 浅态：云白语言 ----
    p.bg_top = hsv(0.02, 1.00);
    p.bg_mid = hsv(0.05, 0.98);
    p.background = hsv(0.10, 0.94);
    p.mid_pos = 50;
    p.accent = hsv(0.58, 0.70);
    // Yellow/green hues at this saturation/value are luminous: as a
    // graphic (icons, focus/insert rings) on the near-white panel the
    // raw accent fell to 2.18:1 (hue 60, panel over white). Darken
    // toward black — hue preserved — until it clears 3.4:1 against
    // bg_mid; blue/red hues already pass and stay untouched.
    {
      auto luminance = [](COLORREF c) {
        auto f = [](int v) {
          const double s = v / 255.0;
          return s <= 0.03928 ? s / 12.92
                              : std::pow((s + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * f(GetRValue(c)) + 0.7152 * f(GetGValue(c)) +
               0.0722 * f(GetBValue(c));
      };
      const COLORREF base = hsv(0.05, 0.98);
      const double base_lum = luminance(base);
      for (int step = 0; step <= 45; step += 2) {
        const double t = step / 100.0;
        const COLORREF c =
            RGB(static_cast<int>(GetRValue(p.accent) * (1.0 - t) + 0.5),
                static_cast<int>(GetGValue(p.accent) * (1.0 - t) + 0.5),
                static_cast<int>(GetBValue(p.accent) * (1.0 - t) + 0.5));
        const double lum = luminance(c);
        const double ratio =
            (std::max)(lum, base_lum) + 0.05;
        const double denom = (std::min)(lum, base_lum) + 0.05;
        if (ratio / denom >= 3.4 || step == 45) {
          p.accent = c;
          break;
        }
      }
    }
    // v 0.22 → 0.19: title over a locally-black patch of an otherwise
    // light wallpaper (panel α156) was 4.17:1 at yellow hues; 0.19
    // lifts the worst hue to ≈4.65:1 before the caption halo.
    p.title = hsv(0.42, 0.19);
    p.alpha = 156;
    p.alpha_top = 158;
    p.alpha_mid = 156;
    p.alpha_bottom = 140;
    p.radius = 24;
    p.specular = 115;
    p.plate = 0x42FFFFFF;  // white .26, cloud plate
    p.plate_radius = 14;
    p.plate_edge = argb(28, p.accent);
    p.shadow = argb(52, hsv(0.45, 0.20));
    p.shadow_blur = 16;
    p.shadow_dy = 8;
    p.texture = FenceTexture::kNoise;
    p.texture_alpha = 12;
    p.sheen = FenceSheen::kMirror;
    p.sheen_color = 0x42FFFFFF;
    p.edge = FenceEdge::kRefract;
    p.edge_color = 0xE1FFFFFF;
    p.title_dot = FenceTitleDot::kRing;
    p.decor = FenceDecor::kCornerGlint;
    p.decor_color = 0xFFFFFFFF;
    p.ornament = FenceOrnament::kCloud;
    p.ornament_color = argb(255, p.accent);
    p.ornament_id = "cloud";
    p.island_alpha = 218;
    p.dock_alpha = 212;
    p.bubble_alpha = 232;
    p.tab_radius = 15;
    p.light = true;
  } else {
    // ---- 深态：曜石语言 ----
    p.bg_top = hsv(0.38, 0.20);
    p.bg_mid = hsv(0.42, 0.11);
    p.background = hsv(0.45, 0.045);
    p.mid_pos = 40;
    p.accent = hsv(0.45, 0.95);
    p.title = hsv(0.06, 0.97);
    p.alpha = 236;
    p.alpha_top = 240;
    p.alpha_mid = 236;
    p.alpha_bottom = 242;
    p.radius = 14;
    p.specular = 100;
    p.plate = argb(26, p.accent);  // .10 accent-tinted, obsidian plate
    p.plate_radius = 8;
    p.plate_edge = argb(36, p.accent);
    p.shadow = 0x8C000000;  // pure black peak 140, obsidian shadow
    p.shadow_blur = 9;
    p.shadow_dy = 4;
    p.texture = FenceTexture::kNone;
    p.texture_alpha = 0;
    p.sheen = FenceSheen::kBlade;
    p.sheen_color = argb(52, hsv(0.18, 1.00));
    p.edge = FenceEdge::kHairline;
    p.edge_color = argb(105, p.accent);
    p.title_dot = FenceTitleDot::kRound;
    p.decor = FenceDecor::kCornerTicks;
    p.decor_color = argb(190, p.accent);
    p.ornament = FenceOrnament::kGem;
    p.ornament_color = argb(255, p.accent);
    p.ornament_id = "obsidian";
    p.island_alpha = 242;
    p.dock_alpha = 240;
    p.bubble_alpha = 244;
    p.tab_radius = 10;
    p.light = false;
  }
  g_chameleon_ready = true;
}

bool ChameleonPaletteReady() { return g_chameleon_ready; }

void InvalidateChameleonPalette() {
  // Keep the file-identity cache: if the wallpaper turns out unchanged the
  // lazy re-sample is a cache hit, not a decode.
  g_chameleon_ready = false;
}
