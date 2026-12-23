#include "ui_theme.h"

#include "theme_surface.h"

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
  const char* faint;
  const char* border_hover;
  const char* hover;
  const char* shadow_sm;
  const char* shadow_md;
  const char* shadow_lg;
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
      "#0C0F12", "#EEF2F7", "#8593A3", "#93B4F9",
      "#7C8A99", "#39434F", "#242C36",
      "0 1px 2px rgba(0, 0, 0, 0.35), 0 2px 6px rgba(0, 0, 0, 0.30)",
      "0 6px 18px rgba(0, 0, 0, 0.45), 0 2px 6px rgba(0, 0, 0, 0.35)",
      "0 18px 48px rgba(0, 0, 0, 0.55)"};
  static const Palette kNavy{
      "#0A1A28", "#0D2133", "#122A40", "#0E2233", "#1F3A4E", "#EAF4FF", "#8FA9C0",
      "#38BDF8", "rgba(56, 189, 248, 0.16)", "#5CCBF9", "#38BDF8", "#5CCBF9", "#E5484D",
      "#071521", "#EAF4FF", "#7E99B0", "#38BDF8",
      "#6F8CA6", "#2C4E68", "#17334A",
      "0 1px 2px rgba(0, 0, 0, 0.35), 0 2px 6px rgba(0, 0, 0, 0.30)",
      "0 6px 18px rgba(0, 0, 0, 0.45), 0 2px 6px rgba(0, 0, 0, 0.35)",
      "0 18px 48px rgba(0, 0, 0, 0.55)"};
  static const Palette kMica{
      "#EDF1F4", "#F3F6F8", "#FFFFFF", "#EDF1F4", "#D9E1E8", "#22303E", "#5C7185",
      "#4F7EC4", "rgba(79, 126, 196, 0.12)", "#3D68AC", "#4F7EC4", "#3D68AC", "#D83931",
      "#F8FAFB", "#22303E", "#71808F", "#3D68AC",
      // faint 与 muted 拉开层级（旧 #607386 与 muted #5C7185 几乎
      // 同值，次级/三级字不可分）；hover 深于 card_sub/row 静止底
      // （旧值与两者同为 #EDF1F4，行 hover 完全不可见）。
      "#71808F", "#C3CFDA", "#E2EAF0",
      "0 1px 2px rgba(31, 46, 61, 0.05), 0 2px 6px rgba(31, 46, 61, 0.05)",
      "0 6px 18px rgba(31, 46, 61, 0.09), 0 2px 6px rgba(31, 46, 61, 0.05)",
      "0 18px 48px rgba(31, 46, 61, 0.22)"};
  static const Palette kAurora{
      "#0C1712", "#101E18", "#15251E", "#12211B", "#24382E", "#E9F4EF", "#90AFA0",
      "#3EC6AE", "rgba(62, 198, 174, 0.15)", "#5BD3BC", "#14A085", "#0E7C6B", "#E5484D",
      "#091310", "#E9F4EF", "#7FA193", "#3EC6AE",
      "#72907F", "#34493C", "#1B2E25",
      "0 1px 2px rgba(0, 0, 0, 0.35), 0 2px 6px rgba(0, 0, 0, 0.30)",
      "0 6px 18px rgba(0, 0, 0, 0.45), 0 2px 6px rgba(0, 0, 0, 0.35)",
      "0 18px 48px rgba(0, 0, 0, 0.55)"};
  static const Palette kSunset{
      "#1D1510", "#241A13", "#2B2018", "#211812", "#463626", "#FDF3E3", "#BFA98C",
      "#E8A33D", "rgba(232, 163, 61, 0.15)", "#F0B45A", "#DE9A2E", "#C98820", "#E5484D",
      "#17100B", "#FDF3E3", "#A8916F", "#E8A33D",
      "#9C8768", "#5A4630", "#35271C",
      "0 1px 2px rgba(0, 0, 0, 0.35), 0 2px 6px rgba(0, 0, 0, 0.30)",
      "0 6px 18px rgba(0, 0, 0, 0.45), 0 2px 6px rgba(0, 0, 0, 0.35)",
      "0 18px 48px rgba(0, 0, 0, 0.55)"};
  static const Palette kMidnight{
      "#131118", "#181520", "#1F1B2A", "#1A1724", "#2F2A40", "#F1EFF7", "#A49FC0",
      "#A79BDB", "rgba(167, 155, 219, 0.16)", "#BDB1E6", "#A79BDB", "#9486C9", "#E5484D",
      "#0F0D14", "#F1EFF7", "#9792B3", "#A79BDB",
      "#837EA3", "#403A55", "#272236",
      "0 1px 2px rgba(0, 0, 0, 0.35), 0 2px 6px rgba(0, 0, 0, 0.30)",
      "0 6px 18px rgba(0, 0, 0, 0.45), 0 2px 6px rgba(0, 0, 0, 0.35)",
      "0 18px 48px rgba(0, 0, 0, 0.55)"};
  static const Palette kLiquidGlass{
      "#0D141C", "#111A24", "#17222E", "#131D28", "#2B3D4F", "#EAF2F8", "#93A9BC",
      "#6FA8C9", "rgba(111, 168, 201, 0.16)", "#8AB9D6", "#6FA8C9", "#5989AC", "#E5484D",
      "#0A0F16", "#EAF2F8", "#8299AD", "#6FA8C9",
      "#71879A", "#3B5066", "#1E2B38",
      "0 1px 2px rgba(0, 0, 0, 0.35), 0 2px 6px rgba(0, 0, 0, 0.30)",
      "0 6px 18px rgba(0, 0, 0, 0.45), 0 2px 6px rgba(0, 0, 0, 0.35)",
      "0 18px 48px rgba(0, 0, 0, 0.55)"};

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
  // 界面主题简化为深色 / 浅色两套。
  //
  // PaletteFor() 里其余几套配色仍保留：老用户 prefs 里可能存着 navy /
  // aurora 等旧 id，NormalizeUiTheme 会把它们归一到这两套之一，
  // 保证升级后界面不会因为找不到配色而变空白。
  static const std::vector<UiThemeOption> kThemes = {
      {"obsidian", L"深色"},
      {"mica", L"浅色"},
  };
  return kThemes;
}

std::string NormalizeUiTheme(const std::string& id) {
  // 界面主题只剩两套，其余全部归一到最接近的一套。
  // 深色系（曜石/深海/幻夜/液态玻璃）→ obsidian
  // 浅色系（云母/极光/落霞）→ mica
  if (id == "obsidian" || id == "graphite" || id == "dark" || id == "black" ||
      id == "navy" || id == "sky" || id == "cyberpunk" ||
      id == "midnight" || id == "lavender" || id == "purple" ||
      id == "slate" || id == "gray" || id == "grey" ||
      id == "liquid_glass" || id == "glass" || id == "liquid") {
    return "obsidian";
  }
  if (id == "mica" || id == "mist" || id == "light" || id == "white" ||
      id == "cloud" || id == "celadon" || id == "cream" ||
      id == "aurora" || id == "mint" || id == "matcha" ||
      id == "sunset" || id == "peach" || id == "latte") {
    return "mica";
  }
  return "obsidian";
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
  // 无预设分支 primary 同样走 PrimaryAccent 压暗（F2-12）：调色板
  // primary 原色（曜石 #7AA2F7 / 云母 #4F7EC4）配白字只有
  // 2.52/4.11 < 4.5；hover 向黑再压一档，绝不用 accent_hover
  // 的提亮色（白字对比度更低）。有预设时下面整段覆盖。
  {
    unsigned r = 0, g = 0, b = 0;
    if (p.accent && p.accent[0] == '#') {
      sscanf_s(p.accent + 1, "%02x%02x%02x", &r, &g, &b);
    }
    const COLORREF primary =
        theme_surface::PrimaryAccent(RGB(r, g, b));
    out["primary"] = theme_surface::Hex(primary);
    out["primary-hover"] =
        theme_surface::Hex(theme_surface::Blend(primary, RGB(0, 0, 0), 0.10f));
  }
  out["danger"] = p.danger;
  out["sidebar"] = p.sidebar;
  out["sidebar-text"] = p.sidebar_text;
  out["sidebar-muted"] = p.sidebar_muted;
  out["nav-active"] = p.nav_active;
  out["faint"] = p.faint;
  out["border-hover"] = p.border_hover;
  out["hover"] = p.hover;
  out["shadow-sm"] = p.shadow_sm;
  out["shadow-md"] = p.shadow_md;
  out["shadow-lg"] = p.shadow_lg;
  out["sidebar-hover"] = RgbaFromHex(p.accent, 0.12f);
  out["sidebar-active"] = RgbaFromHex(p.accent, 0.18f);
  out["sidebar-line"] = RgbaFromHex(p.accent, 0.18f);
  out["inlay"] = p.accent;
  // Aliases for the dialog / search / online-notes pages, whose :root blocks
  // predate the settings token names. Values track the palette, so those
  // pages follow light/dark with no per-page mapping table.
  const bool dark = NormalizeUiTheme(id) == "obsidian";
  out["bg"] = p.content;
  out["row"] = p.card_sub;
  out["row-hover"] = p.hover;
  out["shadow"] = p.shadow_md;
  out["border-strong"] = p.border_hover;
  out["accent-deep"] = p.accent_hover;
  out["chip"] = p.card_sub;
  out["chip-on"] = p.accent_soft;
  out["chip-on-border"] = RgbaFromHex(p.accent, 0.42f);
  // Search overlay title bar: ink bar in light, sidebar tone in dark.
  out["titlebar"] = dark ? p.sidebar : "#22303E";
  out["titlebar-text"] = dark ? p.text : "#EAF0FA";
  out["titlebar-muted"] = dark ? p.sidebar_muted : "#9AAFCB";
  out["accent-border"] = RgbaFromHex(p.accent, 0.45f);
  // Functional soft tones (danger/warn/info) — same hues, dark-safe fills.
  out["danger-soft"] = dark ? "rgba(229, 72, 77, 0.16)" : "#FDECEC";
  out["danger-hover"] = dark ? "#F2555A" : "#B92B24";
  out["warn"] = dark ? "#E8A33D" : "#D97706";
  out["warn-soft"] = dark ? "rgba(232, 163, 61, 0.16)" : "#FEF3E2";
  out["info"] = p.accent;
  out["info-soft"] = p.accent_soft;
  // Success (batch-3): muted family green; no per-palette field needed.
  out["success"] = dark ? "#5FBF8F" : "#1F7A4D";
  out["success-soft"] = dark ? "rgba(95, 191, 143, 0.16)" : "#E6F2EA";
  // 成套主题 accent 注入（DESIGN 联动盘点：设置页/对话框/帮助仅 accent
  // 注入，页面底维持 mist/obsidian 保长文可读）。当前预设由
  // App::ApplyChromeTheme 写入 theme_surface 全局槽；槽为空（DeskNote
  // 进程不联动 / 极早期）时保持上面的界面主题 accent 不变。
  // 口径：accent 作文字压内容底调整到对比度 ≥4.5（AccentForBase，
  // 原样成立的组合零调整）；primary 底白字恒定，压暗到白字 ≥4.5；
  // soft/border/侧栏晕染用预设 accent 原色（图形强调不调）。
  // 语义色 danger/warn/success 不染（跨主题恒定）。
  if (const FenceStylePreset* preset = theme_surface::CurrentPreset()) {
    const COLORREF raw = preset->accent;
    const COLORREF content =
        dark ? RGB(0x16, 0x1A, 0x20) : RGB(0xF3, 0xF6, 0xF8);
    const COLORREF accent = theme_surface::AccentForBase(raw, content);
    const COLORREF primary = theme_surface::PrimaryAccent(raw);
    out["accent"] = theme_surface::Hex(accent);
    out["accent-soft"] = theme_surface::Rgba(raw, 36);  // ≈0.14
    out["accent-hover"] = theme_surface::Hex(theme_surface::Blend(
        accent, dark ? RGB(255, 255, 255) : RGB(0, 0, 0), 0.12f));
    out["accent-deep"] = out["accent-hover"];
    out["primary"] = theme_surface::Hex(primary);
    out["primary-hover"] =
        theme_surface::Hex(theme_surface::Blend(primary, RGB(0, 0, 0), 0.10f));
    out["nav-active"] = theme_surface::Hex(accent);
    out["inlay"] = theme_surface::Hex(raw);
    out["info"] = theme_surface::Hex(accent);
    out["info-soft"] = out["accent-soft"];
    out["chip-on"] = out["accent-soft"];
    out["chip-on-border"] = theme_surface::Rgba(raw, 107);   // ≈0.42
    out["accent-border"] = theme_surface::Rgba(raw, 115);    // ≈0.45
    out["sidebar-hover"] = theme_surface::Rgba(raw, 31);     // ≈0.12
    out["sidebar-active"] = theme_surface::Rgba(raw, 46);    // ≈0.18
    out["sidebar-line"] = theme_surface::Rgba(raw, 46);
  }
  return out;
}

namespace {
std::string& CurrentUiThemeSlot() {
  static std::string id = "mica";
  return id;
}
}  // namespace

void SetCurrentUiTheme(const std::string& id) {
  CurrentUiThemeSlot() = NormalizeUiTheme(id);
}

std::string CurrentUiTheme() { return CurrentUiThemeSlot(); }

namespace {

// {type:"ui_theme",theme,vars} JSON shared by the push script and the
// document-created pre-inject script — one payload shape.
std::wstring UiThemeJsonFor(
    const std::unordered_map<std::string, std::string>& vars,
    const std::string& id) {
  // Keys/values are ASCII (hex / rgba / shadow lists) — widen byte-wise.
  auto widen = [](const std::string& s) {
    return std::wstring(s.begin(), s.end());
  };
  std::wstring json = L"{\"type\":\"ui_theme\",\"theme\":\"";
  json += widen(id);
  json += L"\",\"vars\":{";
  bool first = true;
  for (const auto& kv : vars) {
    if (!first) {
      json += L',';
    }
    first = false;
    json += L'"';
    json += widen(kv.first);
    json += L"\":\"";
    json += widen(kv.second);
    json += L'"';
  }
  json += L"}}";
  return json;
}

UiThemeRgb RgbFromHex(const char* hex) {
  unsigned r = 0, g = 0, b = 0;
  if (hex && hex[0] == '#') {
    sscanf_s(hex + 1, "%02x%02x%02x", &r, &g, &b);
  }
  return UiThemeRgb{static_cast<unsigned char>(r),
                    static_cast<unsigned char>(g),
                    static_cast<unsigned char>(b)};
}

}  // namespace

std::wstring UiThemePushScriptFor(
    const std::unordered_map<std::string, std::string>& vars,
    const std::string& theme_id) {
  return L"(function(){try{var m=" + UiThemeJsonFor(vars, theme_id) +
         L";if(typeof window.applyUiTheme==='function')"
         L"{window.applyUiTheme(m);}}catch(e){}})();";
}

std::wstring UiThemePushScript() {
  return UiThemePushScriptFor(UiThemeCssVars(CurrentUiTheme()),
                              CurrentUiTheme());
}

std::wstring UiThemeDocumentCreatedScriptFor(
    const std::unordered_map<std::string, std::string>& vars,
    const std::string& theme_id) {
  // Mirrors the pages' applyUiTheme body exactly (vars on :root,
  // colorScheme, body.theme-dark) because at document-created time the
  // page script has not run yet. <body> usually does not exist either,
  // so the class toggle is queued on DOMContentLoaded; vars/colorScheme
  // land on <html> immediately, which is what the first paint reads.
  return L"(function(){try{var m=" + UiThemeJsonFor(vars, theme_id) +
         L";window.__dtUiTheme=m;"
         L"var dark=!!(m&&m.theme==='obsidian');"
         L"var root=document.documentElement;"
         L"if(root){var vars=(m&&m.vars)||{};"
         L"for(var k in vars){root.style.setProperty('--'+k,vars[k]);}"
         L"root.style.colorScheme=dark?'dark':'light';}"
         L"var applyBody=function(){if(document.body)"
         L"{document.body.classList.toggle('theme-dark',dark);}};"
         L"if(document.body){applyBody();}"
         L"else{document.addEventListener('DOMContentLoaded',applyBody);}"
         L"if(typeof window.applyUiTheme==='function')"
         L"{window.applyUiTheme(m);}}catch(e){}})();";
}

std::wstring UiThemeDocumentCreatedScript() {
  return UiThemeDocumentCreatedScriptFor(UiThemeCssVars(CurrentUiTheme()),
                                         CurrentUiTheme());
}

bool CurrentUiThemeIsDark() { return CurrentUiTheme() == "obsidian"; }

UiThemeRgb CurrentUiThemeWindowRgb() {
  return RgbFromHex(PaletteFor(CurrentUiTheme()).window);
}

UiThemeRgb CurrentUiThemeContentRgb() {
  return RgbFromHex(PaletteFor(CurrentUiTheme()).content);
}
