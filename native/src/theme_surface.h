#pragma once

// ---------------------------------------------------------------------------
// 成套主题联动面派生层（2026-12-11，规格 desktidy_theme_mockup/DESIGN.md
// 联动盘点裁决）。
//
// 分区是主题本体；其余表面（灵动岛 / 宠物 Dock / 气泡 / 宠物菜单 /
// page_bar / toast / 搜索 / TOTP / 布局编辑器 / 截图浮条 /
// 快照 / 首运行 / 对话框·帮助·设置 accent）一律从当前 FenceStylePreset
// 同源派生，不再各自维护配色。派生规则（DESIGN「岛派生 / 气泡·toast·
// 菜单派生」口径，逐面 alpha 由预设字段给出）：
//
//   底   = 三停靠渐变 bg_top → bg_mid(mid_pos) → background，
//          alpha 抬到该面的 island_alpha / dock_alpha / bubble_alpha
//          （下止点 −14，岛口径；搜索面 alpha 下限 232 保可读）
//   字   = title；次级字 = title 向 bg_mid 弱化 20%
//   强调 = accent；accent 底上的字按相对亮度在白 / 深墨间取对比度高者
//          （深色预设 accent 是高亮色，白字只有 ~2:1，必须深墨）
//   槽位 = plate（选中/悬停行 alpha 下限 70 保可辨）+ plate_edge 发丝边
//   边   = edge_color（材质边语言）；圆角 = radius / tab_radius /
//          plate_radius；阴影色 = shadow
//   母题 = decor / title_dot 呼应（青瓷印章位、暮金金线、深海波纹、
//          云白/琉璃环点、曜石角刻度），饰品 PNG 微缩可选、不强求
//
// 对比度核算（scripts/check_theme_contrast.py 复算，六套）：岛面
// muted 次级字压纯黑/纯白壁纸两极端最差 ≥4.5（AUDIT5 A7 修正：
// 弱化 32%→20%，琉璃岛 alpha 176→196；修正前浅色三套岛面
// 2.60–3.48）；accent
// 压 bg_mid 3.97（云白）–8.18，作图形强调/下划线 ≥3:1 成立，作文字
// 时走 AccentForBase() 调整到 ≥4.5（见下）。
//
// 本头 header-only（无新增链接依赖）：toast.cpp 同时编进 deskNote.exe，
// 那边不链接 fence_style.cpp——全局槽为空时各面保持原有兜底色，
// DeskNote 全窗本就不联动（DESIGN 不纳入清单）。
// ---------------------------------------------------------------------------

#include "fence_style.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace theme_surface {

// a 向 b 混合 t（0=a，1=b）。
inline COLORREF Blend(COLORREF a, COLORREF b, float t) {
  t = (std::max)(0.f, (std::min)(1.f, t));
  auto ch = [t](int x, int y) {
    return static_cast<int>(x + (y - x) * t + 0.5f);
  };
  return RGB(ch(GetRValue(a), GetRValue(b)), ch(GetGValue(a), GetGValue(b)),
             ch(GetBValue(a), GetBValue(b)));
}

// fg 以 alpha 压到 bg 上合成（不透明结果，GDI 面/预览面用）。
inline COLORREF CompositeOver(COLORREF fg, int alpha, COLORREF bg) {
  alpha = (std::max)(0, (std::min)(255, alpha));
  return Blend(bg, fg, alpha / 255.f);
}

inline DWORD WithAlpha(DWORD argb, int alpha) {
  alpha = (std::max)(0, (std::min)(255, alpha));
  return (static_cast<DWORD>(alpha) << 24) | (argb & 0x00FFFFFFu);
}

inline int AlphaOf(DWORD argb) { return static_cast<int>(argb >> 24); }

inline COLORREF RgbOf(DWORD argb) {
  return RGB(static_cast<BYTE>(argb >> 16), static_cast<BYTE>(argb >> 8),
             static_cast<BYTE>(argb));
}

// WCAG 相对亮度 / 对比度（派生调整与核算共用同一口径）。
inline double Luminance(COLORREF c) {
  auto f = [](int v) {
    const double s = v / 255.0;
    return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
  };
  return 0.2126 * f(GetRValue(c)) + 0.7152 * f(GetGValue(c)) +
         0.0722 * f(GetBValue(c));
}

inline double Contrast(COLORREF a, COLORREF b) {
  const double la = Luminance(a);
  const double lb = Luminance(b);
  const double hi = (std::max)(la, lb);
  const double lo = (std::min)(la, lb);
  return (hi + 0.05) / (lo + 0.05);
}

// accent 底上的文字色：白 / 深墨取对比度高者（云白·青瓷·琉璃 accent
// 压深过 → 白字 4.24–5.74；曜石·暮金·深海 accent 高亮 → 深墨
// 6.08–7.14，白字只有 1.94–2.28）。
inline COLORREF OnAccentInk(COLORREF accent) {
  const COLORREF white = RGB(255, 255, 255);
  const COLORREF dark = RGB(31, 46, 61);
  return Contrast(white, accent) >= Contrast(dark, accent) ? white : dark;
}

// accent 作文字/链接压在中性底（mist/obsidian 内容底）上时的可读调整：
// 向黑（浅底）或向白（深底）步进混合直到对比度 ≥ min_ratio，色相保留。
// 原样成立的组合零调整（青瓷/琉璃压 mist、曜石/暮金/深海压 obsidian）；
// 最重的调整是暮金金/深海天青压 mist（1.8 → 压暗约 40% 到 4.6）。
inline COLORREF AccentForBase(COLORREF accent, COLORREF base,
                              double min_ratio = 4.5) {
  if (Contrast(accent, base) >= min_ratio) {
    return accent;
  }
  const COLORREF target =
      Luminance(base) > 0.18 ? RGB(0, 0, 0) : RGB(255, 255, 255);
  for (int step = 2; step <= 90; step += 2) {
    const COLORREF c = Blend(accent, target, step / 100.f);
    if (Contrast(c, base) >= min_ratio) {
      return c;
    }
  }
  return Blend(accent, target, 0.9f);
}

// 主按钮底：页面侧主按钮文字恒白（settings/dialog/help 均 color:#fff），
// 故 accent 向黑压暗到白字对比度 ≥4.5（与 mist 底调整同向、数值接近）。
inline COLORREF PrimaryAccent(COLORREF accent) {
  if (Contrast(RGB(255, 255, 255), accent) >= 4.5) {
    return accent;
  }
  for (int step = 2; step <= 90; step += 2) {
    const COLORREF c = Blend(accent, RGB(0, 0, 0), step / 100.f);
    if (Contrast(RGB(255, 255, 255), c) >= 4.5) {
      return c;
    }
  }
  return Blend(accent, RGB(0, 0, 0), 0.9f);
}

// Accent-filled button background paired with OnAccentInk() text: when
// white is the better ink but still under 4.5 (cloud accent: 4.24),
// darken the fill via PrimaryAccent; dark-ink presets keep the raw
// accent (dark ink on it is 6.08-7.14).
inline COLORREF ButtonFill(COLORREF accent) {
  return Contrast(RGB(255, 255, 255), accent) >=
                 Contrast(RGB(31, 46, 61), accent)
             ? PrimaryAccent(accent)
             : accent;
}

inline std::string Hex(COLORREF c) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", GetRValue(c), GetGValue(c),
                GetBValue(c));
  return buf;
}

inline std::string Rgba(COLORREF c, int alpha) {
  char buf[48];
  std::snprintf(buf, sizeof(buf), "rgba(%d, %d, %d, %.3f)", GetRValue(c),
                GetGValue(c), GetBValue(c),
                (std::max)(0, (std::min)(255, alpha)) / 255.0);
  return buf;
}

// 一面派生色板：颜色字段均为不透明 COLORREF，alpha 单独给（逐面字段），
// plate/edge/decor/sheen/shadow 保留预设 ARGB 原值。
struct Palette {
  const FenceStylePreset* preset = nullptr;
  COLORREF bg_top = RGB(38, 46, 58);
  COLORREF bg_mid = RGB(18, 23, 31);
  COLORREF bg_bottom = RGB(5, 7, 10);
  float mid_pos = 0.4f;  // 0..1
  COLORREF ink = RGB(238, 242, 247);     // title
  COLORREF muted = RGB(154, 167, 181);   // title → bg_mid 弱化 20%
  COLORREF accent = RGB(130, 172, 249);
  // Accent-filled surface colour (selected pill / active button): the raw
  // accent, darkened only when white ink on it would fall under 4.5
  // (ButtonFill). Surfaces that fill with accent must use this, not the
  // raw accent, or cloud's selected text sits at 4.24:1 before any
  // gradient/gloss lightening. on_accent is the ink for THIS fill.
  COLORREF button_fill = RGB(130, 172, 249);
  COLORREF on_accent = RGB(31, 46, 61);
  DWORD plate = 0x1A9AB8FF;
  DWORD plate_edge = 0x249AB8FF;
  DWORD edge = 0x699AB8FF;
  DWORD decor = 0xBE82ACF9;
  DWORD sheen = 0x34DCE9FF;
  DWORD shadow = 0x8C000000;
  int radius = 14;
  int tab_radius = 10;
  int plate_radius = 8;
  int island_alpha = 242;
  int dock_alpha = 240;
  int bubble_alpha = 244;
  bool light = false;

  // 槽位底衬（选中/悬停行）：alpha 下限保可辨（DESIGN 选中行底 plate
  // α 下限 70；浅色预设 plate .16–.30、深色 .10–.13 均抬到下限）。
  // 注意这是下限不是目标值：muted/disabled/动画中间帧等「要更弱」的
  // 场景禁止用它——青瓷 plate α77 时 PlateArgb(36) 仍是 77，比曜石
  // 的静止行还强，弱化意图被下限吞掉。那类场景用 PlateArgbAtMost。
  DWORD PlateArgb(int min_alpha = 70) const {
    return WithAlpha(plate, (std::max)(AlphaOf(plate), min_alpha));
  }
  // 槽位底衬弱化版：alpha 上限封顶（muted/disabled/淡出中间帧），
  // 六套的相对强弱不被各自 plate 原始 alpha 带偏。
  DWORD PlateArgbAtMost(int cap_alpha) const {
    return WithAlpha(plate, (std::min)(AlphaOf(plate), cap_alpha));
  }
  // 三停靠 alpha：上/中 = 面 alpha，下止点 −14（岛派生口径，各面共用）。
  int AlphaTop(int surface_alpha) const { return surface_alpha; }
  int AlphaMid(int surface_alpha) const { return surface_alpha; }
  int AlphaBottom(int surface_alpha) const {
    return (std::max)(0, surface_alpha - 14);
  }
};

inline Palette Derive(const FenceStylePreset& p) {
  Palette out;
  out.preset = &p;
  out.bg_top = p.bg_top;
  out.bg_mid = p.bg_mid;
  out.bg_bottom = p.background;
  out.mid_pos = (std::max)(0.05f, (std::min)(0.95f, p.mid_pos / 100.f));
  out.ink = p.title;
  out.muted = Blend(p.title, p.bg_mid, 0.20f);
  out.accent = p.accent;
  out.button_fill = ButtonFill(p.accent);
  out.on_accent = OnAccentInk(out.button_fill);
  out.plate = p.plate;
  out.plate_edge = p.plate_edge;
  out.edge = p.edge_color;
  out.decor = p.decor_color;
  out.sheen = p.sheen_color;
  out.shadow = p.shadow;
  out.radius = p.radius;
  out.tab_radius = p.tab_radius;
  out.plate_radius = p.plate_radius;
  out.island_alpha = p.island_alpha;
  out.dock_alpha = p.dock_alpha;
  out.bubble_alpha = p.bubble_alpha;
  out.light = p.light;
  return out;
}

// 预设指纹：缓存键 / 预注入脚本键用。变色龙原地刷新同指针改色值，
// 指纹必须吃进全部派生相关字段，隐藏期切换/壁纸变化才不留旧色。
inline uint32_t Fingerprint(const FenceStylePreset& p) {
  uint32_t h = 2166136261u;
  auto mix = [&h](uint32_t v) {
    h ^= v;
    h *= 16777619u;
  };
  mix(static_cast<uint32_t>(p.background));
  mix(static_cast<uint32_t>(p.bg_top));
  mix(static_cast<uint32_t>(p.bg_mid));
  mix(static_cast<uint32_t>(p.accent));
  mix(static_cast<uint32_t>(p.title));
  mix(p.plate);
  mix(p.plate_edge);
  mix(p.edge_color);
  mix(p.decor_color);
  mix(p.sheen_color);
  mix(p.shadow);
  mix(static_cast<uint32_t>(p.mid_pos) |
      (static_cast<uint32_t>(p.island_alpha) << 8) |
      (static_cast<uint32_t>(p.dock_alpha) << 16) |
      (static_cast<uint32_t>(p.bubble_alpha) << 24));
  mix(static_cast<uint32_t>(p.radius) |
      (static_cast<uint32_t>(p.tab_radius) << 8) |
      (static_cast<uint32_t>(p.plate_radius) << 16) |
      (p.light ? 1u << 24 : 0u));
  mix(static_cast<uint32_t>(p.decor) |
      (static_cast<uint32_t>(p.title_dot) << 8) |
      (static_cast<uint32_t>(p.sheen) << 16) |
      (static_cast<uint32_t>(p.edge) << 24));
  // Ornament/texture/alpha stops: the island draws the ornament PNG
  // from the preset, so a preset differing only there must not hit
  // the fingerprint early-out and keep the old motif.
  mix(static_cast<uint32_t>(p.ornament) |
      (static_cast<uint32_t>(p.ornament_size) << 8) |
      (static_cast<uint32_t>(p.texture) << 16) |
      (static_cast<uint32_t>(p.texture_alpha) << 24));
  mix(p.ornament_color);
  if (p.ornament_id) {
    for (const char* c = p.ornament_id; *c; ++c) {
      mix(static_cast<uint32_t>(static_cast<unsigned char>(*c)));
    }
  }
  mix(static_cast<uint32_t>(p.alpha_top) |
      (static_cast<uint32_t>(p.alpha_mid) << 8) |
      (static_cast<uint32_t>(p.alpha_bottom) << 16) |
      (static_cast<uint32_t>(p.specular) << 24));
  mix(static_cast<uint32_t>(p.shadow_blur) |
      (static_cast<uint32_t>(p.shadow_dy) << 8));
  return h;
}

// ---------------------------------------------------------------------------
// 全局当前预设槽：App::ApplyChromeTheme 是唯一写入点（启动 / 主题切换 /
// 变色龙壁纸变化都走它）。模态面（布局编辑器/首运行/截图/快照/对话框）
// 打开时读槽，天然拿到最新主题；常驻面由 ApplyChromeTheme 逐个推送
// 重绘。槽为空（DeskNote 进程 / 极早期）时各面保持原兜底色。
// ---------------------------------------------------------------------------
inline const FenceStylePreset*& CurrentSlot() {
  static const FenceStylePreset* preset = nullptr;
  return preset;
}

inline void SetCurrentPreset(const FenceStylePreset* preset) {
  CurrentSlot() = preset;
}

inline const FenceStylePreset* CurrentPreset() { return CurrentSlot(); }

// 当前派生色板；槽为空返回 false（调用方用自己的兜底）。
inline bool CurrentPalette(Palette* out) {
  const FenceStylePreset* p = CurrentPreset();
  if (!p || !out) {
    return false;
  }
  *out = Derive(*p);
  return true;
}
}  // namespace theme_surface
