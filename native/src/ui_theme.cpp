#include "ui_theme.h"

#include <cstdio>
#include <string>

namespace {

struct Palette {
  const char* window;
  const char* content;
  const char* card;
  const char* card_sub;
  const char* border;
  const char* text;
  const char* muted;
  const char* accent;
  const char* accent_soft;
  const char* accent_hover;
  const char* primary;
  const char* primary_hover;
  const char* danger;
  const char* sidebar;
  const char* sidebar_text;
  const char* sidebar_muted;
  const char* nav_active;
};

std::string RgbaFromHex(const char* hex, float alpha) {
  unsigned r = 0, g = 0, b = 0;
  if (hex && hex[0] == '#') {
    sscanf_s(hex + 1, "%02x%02x%02x", &r, &g, &b);
  }
  char buf[64];
  sprintf_s(buf, "rgba(%u, %u, %u, %.3f)", r, g, b, alpha);
  return buf;
}

const Palette& PaletteFor(const std::string& id) {
  // Design tokens (APP_STYLE_PASS.md): every palette is built on the fence
  // family's neutral skeleton — low-saturation bases, hairline borders, and
  // colour only in the accent. Light = 雾白 (base #F3F6F8, ink #22303E,
  // accent #4F7EC4); dark = 曜石 (base #111419/#1A1F26, ink #EEF2F7, accent
  // #7AA2F7). The other themes keep their hue identity via the matching
  // fence accent （深海 #38BDF8, 青瓷 #0E7C6B, 暮金 #E8A33D, 琉璃 #3D7EA6）。
  static const Palette kObsidian{
      "#111419", "#161A20", "#1A1F26", "#141920", "#262D37", "#EEF2F7", "#9AA7B5",
      "#7AA2F7", "rgba(122, 162, 247, 0.16)", "#93B4F9", "#7AA2F7", "#93B4F9", "#E5484D",
      "#0C0F12", "#EEF2F7", "#8593A3", "#7AA2F7"};
  static const Palette kNavy{
      "#0A1A28", "#0D2133", "#122A40", "#0E2233", "#1F3A4E", "#EAF4FF", "#8FA9C0",
      "#38BDF8", "rgba(56, 189, 248, 0.16)", "#5CCBF9", "#38BDF8", "#5CCBF9", "#E5484D",
      "#071521", "#EAF4FF", "#7E99B0", "#38BDF8"};
  static const Palette kMica{
      "#EDF1F4", "#F3F6F8", "#FFFFFF", "#EDF1F4", "#D9E1E8", "#22303E", "#5C7185",
      "#4F7EC4", "rgba(79, 126, 196, 0.12)", "#3D68AC", "#4F7EC4", "#3D68AC", "#D83931",
      "#F8FAFB", "#22303E", "#71808F", "#4F7EC4"};
  static const Palette kAurora{
      "#0C1712", "#101E18", "#15251E", "#12211B", "#24382E", "#E9F4EF", "#90AFA0",
      "#3EC6AE", "rgba(62, 198, 174, 0.15)", "#5BD3BC", "#14A085", "#0E7C6B", "#E5484D",
      "#091310", "#E9F4EF", "#7FA193", "#3EC6AE"};
  static const Palette kSunset{
      "#1D1510", "#241A13", "#2B2018", "#211812", "#463626", "#FDF3E3", "#BFA98C",
      "#E8A33D", "rgba(232, 163, 61, 0.15)", "#F0B45A", "#DE9A2E", "#C98820", "#E5484D",
      "#17100B", "#FDF3E3", "#A8916F", "#E8A33D"};
  static const Palette kMidnight{
      "#131118", "#181520", "#1F1B2A", "#1A1724", "#2F2A40", "#F1EFF7", "#A49FC0",
      "#A79BDB", "rgba(167, 155, 219, 0.16)", "#BDB1E6", "#A79BDB", "#9486C9", "#E5484D",
      "#0F0D14", "#F1EFF7", "#9792B3", "#A79BDB"};
  static const Palette kLiquidGlass{
      "#0D141C", "#111A24", "#17222E", "#131D28", "#2B3D4F", "#EAF2F8", "#93A9BC",
      "#6FA8C9", "rgba(111, 168, 201, 0.16)", "#8AB9D6", "#6FA8C9", "#5989AC", "#E5484D",
      "#0A0F16", "#EAF2F8", "#8299AD", "#6FA8C9"};

  if (id == "navy") {
    return kNavy;
  }
  if (id == "mica") {
    return kMica;
  }
  if (id == "aurora") {
    return kAurora;
  }
  if (id == "sunset") {
    return kSunset;
  }
  if (id == "midnight") {
    return kMidnight;
  }
  if (id == "liquid_glass") {
    return kLiquidGlass;
  }
  return kObsidian;
}

}  // namespace

const std::vector<UiThemeOption>& AllUiThemes() {
  static const std::vector<UiThemeOption> kThemes = {
      {"obsidian", L"曜石黑（360经典黑曜暗晶）"},
      {"navy", L"深海蓝（360经典海蓝磨砂）"},
      {"mica", L"云母白（360经典清新透白）"},
      {"aurora", L"极光绿（360清新翡翠薄荷）"},
      {"sunset", L"落霞金（360暖阳轻奢琥珀）"},
      {"midnight", L"幻夜紫（360神秘暗夜紫晶）"},
      {"liquid_glass", L"液态玻璃（晶莹通透超清毛玻璃）"},
  };
  return kThemes;
}

std::string NormalizeUiTheme(const std::string& id) {
  if (id == "graphite" || id == "dark" || id == "black") {
    return "obsidian";
  }
  if (id == "sky" || id == "cyberpunk") {
    return "navy";
  }
  if (id == "mist" || id == "light" || id == "white") {
    return "mica";
  }
  if (id == "mint" || id == "matcha") {
    return "aurora";
  }
  if (id == "peach" || id == "latte") {
    return "sunset";
  }
  if (id == "lavender" || id == "purple") {
    return "midnight";
  }
  if (id == "liquid_glass" || id == "glass" || id == "liquid") {
    return "liquid_glass";
  }
  for (const auto& t : AllUiThemes()) {
    if (id == t.id) {
      return id;
    }
  }
  return "obsidian";
}

const UiThemeOption* UiThemeById(const std::string& id) {
  const std::string key = NormalizeUiTheme(id);
  for (const auto& t : AllUiThemes()) {
    if (key == t.id) {
      return &t;
    }
  }
  return &AllUiThemes().front();
}

std::unordered_map<std::string, std::string> UiThemeCssVars(const std::string& id) {
  const Palette& p = PaletteFor(NormalizeUiTheme(id));
  std::unordered_map<std::string, std::string> out;
  out["window"] = p.window;
  out["content"] = p.content;
  out["card"] = p.card;
  out["card-sub"] = p.card_sub;
  out["border"] = p.border;
  out["text"] = p.text;
  out["muted"] = p.muted;
  out["accent"] = p.accent;
  out["accent-soft"] = p.accent_soft;
  out["accent-hover"] = p.accent_hover;
  out["primary"] = p.primary;
  out["primary-hover"] = p.primary_hover;
  out["danger"] = p.danger;
  out["sidebar"] = p.sidebar;
  out["sidebar-text"] = p.sidebar_text;
  out["sidebar-muted"] = p.sidebar_muted;
  out["nav-active"] = p.nav_active;
  out["sidebar-hover"] = RgbaFromHex(p.accent, 0.12f);
  out["sidebar-active"] = RgbaFromHex(p.accent, 0.18f);
  out["sidebar-line"] = RgbaFromHex(p.accent, 0.18f);
  out["inlay"] = p.accent;
  return out;
}
