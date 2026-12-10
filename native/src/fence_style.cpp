#include "fence_style.h"

#include <Windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>

#pragma comment(lib, "gdiplus.lib")

namespace {

// 2026-12 预设重做（效果图 desktidy_fence_mockup/mockup.html 为规格）：
// 设计语言统一为「底子低饱和近中性、颜色只出现在强调色一个点上」，深色款
// 不透明度统一提到 ≈70%（旧款 ≈46% 灰蒙蒙是显脏主因），圆角统一 20。
// style id 保持稳定：mica/navy/obsidian/sunset/liquid_glass 原地重做，
// 被砍的 aurora/midnight/rose 由 NormalizeFenceStyleId 回退映射（见下）。
//
// 2026-12 材质升级（效果图 mockup2.html 为规格，用户选定全量 + 新增奶油）：
// 不换配色身份，只把材质做精致——双停靠渐变显式化（bg_top → background，
// 不再靠渲染自动提亮猜上缘）、图标底衬 plate、投影色 shadow 带色温、
// 深色款底色加深加饱和并略降 alpha 换通透、静谧灰抬亮成雾霾蓝灰与曜石
// 拉开（圆角 18→20 归队）、琉璃 alpha 41→52 只补一口气（秩序靠底衬）。
// 字段序：id, name, background(下止点), bg_top(上止点), accent, title,
// alpha, radius, specular, plate(ARGB), shadow(ARGB，alpha=峰值), light。
constexpr FenceStylePreset kPresets[] = {
    // 1. 曜石（默认；顶 #232A35 透气、底 #0D1015 压住，α179→172 靠纵深
    //    而非不透明撑存在感；底衬白 9%，近黑影）
    {"obsidian", L"曜石", RGB(13, 16, 21), RGB(35, 42, 53),
     RGB(130, 172, 249), RGB(238, 242, 247), 172, 20, 100,
     0x17FFFFFF, 0x6B05070C, false},

    // 2. 深海（顶色提亮到能读出“水面光”#14334D、底沉到近黑蓝 #071422；
    //    底衬与投影都带天青色温，氛围感最强）
    {"navy", L"深海", RGB(7, 20, 34), RGB(20, 51, 77),
     RGB(69, 200, 245), RGB(234, 244, 255), 172, 20, 110,
     0x1A78C8FF, 0x7302101F, false},

    // 3. 雾白（浅色主力；α158→166 补回亮壁纸上的存在感，白 62% 底衬 +
    //    发丝边是秩序感主来源，墨色柔影）
    {"mica", L"雾白", RGB(237, 242, 246), RGB(255, 255, 255),
     RGB(74, 124, 194), RGB(34, 48, 62), 166, 20, 115,
     0x9EFFFFFF, 0x331F2E3D, true},

    // 4. 青瓷（底色加深一档釉色更实、α148→158，治彩色壁纸上偏“水”；
    //    白 55% 底衬，黛绿墨影；接替极光绿的槽位）
    {"celadon", L"青瓷", RGB(203, 227, 215), RGB(239, 247, 242),
     RGB(12, 117, 99), RGB(20, 56, 47), 158, 20, 115,
     0x8CFFFFFF, 0x3314382F, true},

    // 5. 暮金（顶色带琥珀光晕、投影换暖棕——黑影会把金压脏，暖影才衬得
    //    住；合并替代落霞金 + 暮色红）
    {"sunset", L"暮金", RGB(23, 15, 10), RGB(56, 39, 26),
     RGB(240, 172, 69), RGB(253, 243, 227), 174, 20, 105,
     0x17FFDCAA, 0x75120802, false},

    // 6. 静谧灰（整体抬亮成雾霾蓝灰与曜石拉开：曜石是“黑”、它是“灰蓝”，
    //    不再像同一套的深浅版；圆角 18→20 归队，蓝灰影）
    {"slate", L"静谧灰", RGB(35, 46, 61), RGB(57, 70, 90),
     RGB(168, 188, 212), RGB(248, 250, 252), 166, 20, 95,
     0x1AFFFFFF, 0x660A101A, false},

    // 7. 琉璃（近全透明：α41→52 只补一口气，秩序靠白 38% 底衬——透明
    //    面板上图标各有落点；specular 140 全预设最高，轮廓靠内高光边 +
    //    折射定义；浅色契约——深色标题/黛蓝强调压深一档保可读）
    {"liquid_glass", L"琉璃", RGB(255, 255, 255), RGB(255, 255, 255),
     RGB(53, 116, 158), RGB(29, 43, 56), 52, 22, 140,
     0x61FFFFFF, 0x2E1F2E3D, true},

    // 8. 奶油（2026-12 新增：暖白 #FFFBF2→#F7EBD9 + 焦糖强调，与暮金成对
    //    ——暖色一深一浅，补浅色全是冷调的缺口，配米色/原木/落日壁纸；
    //    白 60% 底衬，暖墨影）
    {"cream", L"奶油", RGB(247, 235, 217), RGB(255, 251, 242),
     RGB(192, 122, 62), RGB(67, 51, 31), 168, 20, 110,
     0x99FFFFFF, 0x335A3E1E, true},
};

}  // namespace

// Chameleon helpers are defined further down (they need GDI+ and the wallpaper
// sampler, which stay local to this TU). Declared here so the style lookup can
// use them without a second translation unit.
namespace {
FenceStylePreset& ChameleonPreset();
}  // namespace

const FenceStylePreset& DefaultFenceStyle() { return kPresets[0]; } // 默认 obsidian (曜石)

std::string NormalizeFenceStyleId(const std::string& id) {
  // Chameleon is a valid style id but has no static entry in kPresets — check
  // it before the fallback, or it would be normalised away to navy.
  if (id == kChameleonStyleId) {
    return id;
  }
  for (const auto& p : kPresets) {
    if (id == p.id) {
      return id;
    }
  }
  // 历史与扩展旧预设向前兼容映射至现行预设
  if (id == "liquid_glass" || id == "glass" || id == "liquid" || id == "acrylic_glass") return "liquid_glass";
  if (id == "cyberpunk" || id == "sky") return "navy";
  if (id == "graphite" || id == "dark" || id == "black") return "obsidian";
  if (id == "latte" || id == "peach") return "sunset";
  // 2026-12 砍掉的预设回退：极光绿 → 青瓷（同为绿色系接替槽位）、
  // 幻夜紫 → 曜石（默认款）、暮色红 → 暮金（暮金即落霞金+暮色红的合并款）。
  if (id == "aurora" || id == "matcha" || id == "mint") return "celadon";
  if (id == "mist" || id == "light" || id == "white") return "mica";
  if (id == "midnight" || id == "lavender" || id == "purple") return "obsidian";
  if (id == "rose" || id == "red" || id == "crimson") return "sunset";
  if (id == "gray" || id == "grey") return "slate";

  return DefaultFenceStyle().id;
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
  // Pre-sample default mirrors the mockup2 teal instance; RefreshChameleon-
  // Palette overwrites every colour field from the wallpaper sample.
  // Radius 20 / specular 105 match the upgraded family (was r13/spec100).
  static FenceStylePreset s_preset = {
      kChameleonStyleId, L"跟随壁纸", RGB(23, 51, 47), RGB(46, 95, 91),
      RGB(127, 209, 192), RGB(239, 250, 246), 162, 20, 105,
      0x1AFFFFFF, 0x6B081A18, false};
  return s_preset;
}

bool g_chameleon_ready = false;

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

  // Hue histogram: 24 buckets × 15°. Saturation-weighted so a big grey field
  // does not drown the actual coloured content.
  double bucket_w[24] = {};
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
      // 12×12 sparse grid: enough to find the dominant hue, cheap on 4K.
      const UINT step_x = (std::max)(1u, w / 12);
      const UINT step_y = (std::max)(1u, h / 12);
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
          bucket_w[idx] += ss * vv;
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
    *hue = best * 15.0 + 7.5;
    *has_chroma = true;
    return;
  }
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
  // Material-upgrade fields are derived from the sampled base colour, no
  // extra sampling: bg_top is the base lifted toward light, background
  // (bottom stop) the base pressed down — the same top-airs/bottom-anchors
  // relationship the hand-tuned presets use. Plate/shadow follow the
  // light/dark family values, tinted by the sampled hue where the mockup
  // calls for colour temperature.
  auto scale_rgb = [](int r, int g, int b, double f) {
    auto ch = [f](int v) {
      return (std::min)(255, (std::max)(0, static_cast<int>(v * f + 0.5)));
    };
    return RGB(ch(r), ch(g), ch(b));
  };
  auto mix_white = [](int r, int g, int b, double t) {
    auto ch = [t](int v) {
      return static_cast<int>(v + (255 - v) * t + 0.5);
    };
    return RGB(ch(r), ch(g), ch(b));
  };
  auto argb = [](int a, COLORREF c) {
    return (static_cast<DWORD>(a) << 24) |
           (static_cast<DWORD>(GetRValue(c)) << 16) |
           (static_cast<DWORD>(GetGValue(c)) << 8) |
           static_cast<DWORD>(GetBValue(c));
  };
  p.radius = 20;
  p.specular = 105;
  if (value >= 0.55) {
    int br = 240, bg = 242, bb = 246;
    if (has_chroma) {
      HsvToRgb(hue, 0.08, 0.96, &br, &bg, &bb);
    }
    p.bg_top = mix_white(br, bg, bb, 0.60);
    p.background = scale_rgb(br, bg, bb, 0.94);
    int ar = 71, ag = 85, ab = 105;
    if (has_chroma) {
      HsvToRgb(hue, 0.75, 0.62, &ar, &ag, &ab);
    }
    p.accent = RGB(ar, ag, ab);
    p.title = RGB(28, 32, 40);
    p.alpha = 165;
    p.plate = 0x94FFFFFF;  // white 58%, in the light-family 55–62% band
    int sr = 37, sg = 41, sb = 45;
    if (has_chroma) {
      HsvToRgb(hue, 0.45, 0.16, &sr, &sg, &sb);
    }
    p.shadow = argb(51, RGB(sr, sg, sb));  // hue-tinted ink, peak 0.20
    p.light = true;
  } else {
    int br = 30, bg = 34, bb = 42;
    int ar = 148, ag = 163, ab = 184;
    if (has_chroma) {
      HsvToRgb(hue, 0.55, 0.28, &br, &bg, &bb);
      HsvToRgb(hue, 0.62, 0.95, &ar, &ag, &ab);
    }
    // ×1.35 / ×0.70 reproduces the mockup2 teal instance's stop pair
    // (#2E5F5B → #17332F) from its sampled base.
    p.bg_top = scale_rgb(br, bg, bb, 1.35);
    p.background = scale_rgb(br, bg, bb, 0.70);
    p.accent = RGB(ar, ag, ab);
    p.title = RGB(255, 255, 255);
    p.alpha = 162;
    p.plate = 0x1AFFFFFF;  // white 10%, dark-family plate
    p.shadow = argb(107, scale_rgb(GetRValue(p.background),
                                   GetGValue(p.background),
                                   GetBValue(p.background), 0.35));
    p.light = false;
  }
  g_chameleon_ready = true;
}

bool ChameleonPaletteReady() { return g_chameleon_ready; }
