#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// 成套主题（2026-12-11，规格 desktidy_theme_mockup/DESIGN.md + ORNAMENTS.md）
//
// 6 套主题 + 1 自适应：cloud 云白 / obsidian 曜石 / celadon 青瓷 /
// sunset 暮金 / navy 深海 / liquid_glass 琉璃 + chameleon 跟随壁纸。
// 退役映射（NormalizeFenceStyleId）：mica/mist/light/white/cream → cloud，
// slate/gray/grey → obsidian。琉璃保留 id liquid_glass（存量配置零迁移），
// 其饰品资产文件 stem 为 glass（见 ornament_id）。
//
// 每套单独设计透明度与色差：面板渐变三停靠各带 alpha（alpha_top/mid/
// bottom），岛/Dock/气泡各有逐面 alpha，材质语言由 texture/sheen/edge/
// decor/ornament 五组字段描述，分区绘制进 panel_chrome_ 缓存、零每帧开销；
// 其余表面（岛/Dock/气泡/toast/菜单/设置预览）同源派生这些字段。
// ---------------------------------------------------------------------------

// 面板纹理（预生成 128² 平铺小图，clip 平铺，alpha 极淡）。
enum class FenceTexture : uint8_t {
  kNone = 0,
  kNoise = 1,    // 细噪点（云白）
  kCrackle = 2,  // 开片（青瓷）
  kBrushed = 3,  // 横拉丝（暮金）
};

// 光影 sheen（sheen_color 为 ARGB，alpha 字节即设计强度）。
enum class FenceSheen : uint8_t {
  kNone = 0,
  kSoftTop = 1,  // 顶部柔光（暮金暖顶光）
  kBlade = 2,    // 斜切刃光（曜石）
  kBottomGlow = 3,  // 底部辉光（深海）
  kGlazeBand = 4,   // 釉面光带（青瓷）
  kMirror = 5,      // 镜面带（云白/琉璃）
};

// 面板边框（edge_color 为 ARGB，alpha 字节即设计强度）。
enum class FenceEdge : uint8_t {
  kHairline = 0,  // 发丝（曜石冷蓝发丝）
  kGlaze = 1,     // 釉边双层（青瓷：青釉边 + 内白边）
  kMetal = 2,     // 金属（暮金金边 + 顶亮线）
  kGlow = 3,      // 辉光（深海三层青辉光）
  kRefract = 4,   // 折射双层（云白/琉璃）
  kFlat = 5,      // 平边（单层实边，自适应/兜底）
};

// 标题点（饰品资产缺失时的回退徽记形态）。
enum class FenceTitleDot : uint8_t {
  kRound = 0,  // 圆点
  kSeal = 1,   // 「瓷」印章
  kRing = 2,   // 空心环点 + 中心点
  kSquare = 3, // 方点（预留）
};

// 装饰母题（decor_color 为 ARGB；路径/线条绘制，进 chrome 缓存）。
enum class FenceDecor : uint8_t {
  kNone = 0,
  kCornerTicks = 1,    // 角部刻度 L 标（曜石）
  kRivetsGoldLine = 2, // 四角铆钉 + 金线分隔（暮金）
  kWave = 3,           // 底部波纹线（深海）
  kCornerGlint = 4,    // 角部折射弧（云白/琉璃）
  kSealWatermark = 5,  // 右下淡瓷瓶剪影水印（青瓷次级呼应）
};

// 标题左侧饰品（PNG 资产 native/assets/ornaments/<ornament_id>_<size>.png，
// size 档 30/60/90 按 DPI 选；缺失时回退 title_dot）。
enum class FenceOrnament : uint8_t {
  kNone = 0,
  kCloud = 1,   // 玻璃云朵（云白）
  kGem = 2,     // 菱形宝石（曜石）
  kSeal = 3,    // 青玉如意（青瓷；枚举名沿用 kSeal，资产定案为如意）
  kWatch = 4,   // 金怀表（暮金）
  kShell = 5,   // 贝壳（深海）
  kDrop = 6,    // 棱镜水滴（琉璃）
};

struct FenceStylePreset {
  const char* id;
  const wchar_t* name;
  COLORREF background;  // gradient bottom stop (the panel's resting colour)
  COLORREF bg_top;      // gradient top stop
  COLORREF accent;
  COLORREF title;   // title + caption ink
  BYTE alpha;       // panel alpha 0-255, representative (== alpha_mid);
                    // kept for legacy consumers (opacity readout, previews)
  int radius;       // corner radius (px @ 96 DPI)
  int specular;     // specular highlight strength, percent (100 = neutral).
                    // Island/other surfaces scale their sheen by it; the
                    // fence panel itself uses sheen_color/edge_color alphas
                    // verbatim (DESIGN numbers), no double scaling.
  DWORD plate;      // icon-cell backing plate, ARGB (alpha = plate strength)
  DWORD shadow;     // drop-shadow colour, ARGB (alpha = peak shadow alpha)
  bool light;       // light panel → dark ink / darker border

  // ---- 成套主题扩展（2026-12-11）----
  COLORREF bg_mid;      // gradient middle stop
  uint8_t mid_pos;      // middle stop position, percent 0..100
  uint8_t alpha_top;    // panel alpha at the top stop
  uint8_t alpha_mid;    // panel alpha at the middle stop
  uint8_t alpha_bottom; // panel alpha at the bottom stop
  FenceTexture texture;
  uint8_t texture_alpha;  // texture tile strength 0..255 (极淡)
  FenceSheen sheen;
  DWORD sheen_color;      // ARGB, alpha = sheen strength
  FenceEdge edge;
  DWORD edge_color;       // ARGB, alpha = edge strength
  uint8_t plate_radius;   // icon-cell plate corner radius (px @ 96 DPI)
  DWORD plate_edge;       // plate hairline edge, ARGB
  FenceTitleDot title_dot;
  FenceDecor decor;
  DWORD decor_color;      // ARGB
  FenceOrnament ornament;
  DWORD ornament_color;   // ARGB main colour (fallback dot / derived tint)
  uint8_t ornament_size;  // ornament box edge px @ 96 DPI (30; narrow rules
                          // clamp at paint time: <260px → 22, <200px hidden)
  const char* ornament_id;  // asset file stem: cloud/obsidian/celadon/
                            // sunset/navy/glass (chameleon switches between
                            // "cloud" light / "obsidian" dark)
  uint8_t island_alpha;   // 灵动岛面 alpha
  uint8_t dock_alpha;     // 宠物 Dock 面 alpha
  uint8_t bubble_alpha;   // 气泡/toast/菜单面 alpha
  uint8_t shadow_blur;    // shadow blur radius px @ 96 DPI
  uint8_t shadow_dy;      // shadow vertical offset px @ 96 DPI
  uint8_t tab_radius;     // 页签胶囊圆角 px @ 96 DPI
};

const FenceStylePreset* FenceStyleById(const std::string& id);
const FenceStylePreset& DefaultFenceStyle();
std::vector<const FenceStylePreset*> AllFenceStyles();

// Retired/historical style id -> current theme id (unknown -> obsidian).
// Header-inline on purpose: app_prefs.cpp and layout.cpp call it and are
// linked into deskNote.exe / test_layout_geom, which do not link
// fence_style.cpp — an out-of-line definition broke those links.
// Current ids: cloud/obsidian/celadon/sunset/navy/liquid_glass/chameleon.
inline std::string NormalizeFenceStyleId(const std::string& id) {
  if (id == "cloud" || id == "obsidian" || id == "celadon" ||
      id == "sunset" || id == "navy" || id == "liquid_glass" ||
      id == "chameleon") {
    return id;
  }
  // 成套主题退役映射：mica 雾白 / mist / light / white / cream 奶油
  // -> cloud 云白；slate 静谧灰 / gray / grey -> obsidian 曜石。
  if (id == "mica" || id == "mist" || id == "light" || id == "white" ||
      id == "cream") {
    return "cloud";
  }
  if (id == "slate" || id == "gray" || id == "grey") return "obsidian";
  if (id == "glass" || id == "liquid" || id == "acrylic_glass") {
    return "liquid_glass";
  }
  if (id == "cyberpunk" || id == "sky") return "navy";
  if (id == "graphite" || id == "dark" || id == "black") return "obsidian";
  if (id == "latte" || id == "peach") return "sunset";
  // 更早砍掉的预设回退：极光绿 -> 青瓷、幻夜紫 -> 曜石、暮色红 -> 暮金。
  if (id == "aurora" || id == "matcha" || id == "mint") return "celadon";
  if (id == "midnight" || id == "lavender" || id == "purple") {
    return "obsidian";
  }
  if (id == "rose" || id == "red" || id == "crimson") return "sunset";
  return "obsidian";
}

// ---------------------------------------------------------------------------
// Chameleon: derive a fence palette from the current desktop wallpaper.
//
// The presets above are static, so chameleon is resolved at paint time:
// sample the wallpaper, pick its dominant hue, and synthesise a panel colour
// + accent that sit naturally on it. `FenceStyleById("chameleon")` returns a
// process-cached result, so callers need no special casing.
//
// 成套主题口径：深色壁纸借曜石的材质语言（刃光/发丝边/角刻度/宝石饰品、
// 近实 alpha），浅色壁纸借云白的材质语言（噪点/镜面带/折射双层/角折射弧/
// 云朵饰品、高透 alpha）；色相一律由采样色相派生。
// ---------------------------------------------------------------------------
constexpr char kChameleonStyleId[] = "chameleon";
constexpr char kLiquidGlassStyleId[] = "liquid_glass";

// Recompute the cached chameleon palette from the current wallpaper. Call
// after a wallpaper change so the next paint picks up the new colours.
void RefreshChameleonPalette();
// Mark the cached palette stale without sampling: the next chameleon lookup
// re-samples lazily. Used when nothing on screen uses chameleon, so a
// wallpaper change does not decode the full image on the UI thread for a
// palette nobody is showing (AUDIT2/3 P2 壁纸采样 UI 线程全图解码).
void InvalidateChameleonPalette();
// True when the chameleon palette has been resolved at least once.
bool ChameleonPaletteReady();
