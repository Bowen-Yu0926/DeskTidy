#pragma once

#include <string>
#include <unordered_map>
#include <vector>

struct UiThemeOption {
  const char* id;
  const wchar_t* name_zh;
};

// Python THEME_OPTIONS / get_theme_palette (with dark sidebar ink).
const std::vector<UiThemeOption>& AllUiThemes();
std::string NormalizeUiTheme(const std::string& id);
const UiThemeOption* UiThemeById(const std::string& id);
// CSS custom properties for settings.html :root (keys without leading --).
// Includes alias keys (bg/row/shadow/...) so dialog/search/online-notes pages
// whose :root uses those names can consume the same map unchanged.
std::unordered_map<std::string, std::string> UiThemeCssVars(const std::string& id);

// Process-wide current UI theme, for hosts that have no theme member of their
// own (mist dialogs / help). App::ApplyUiThemeId and DeskNote's main() keep
// it in sync with prefs; defaults to "mica" (the prefs default).
void SetCurrentUiTheme(const std::string& id);
std::string CurrentUiTheme();
// ExecuteScript payload that pushes the current theme to a page defining
// window.applyUiTheme(m) — same {type:"ui_theme",vars:{...}} shape settings
// already receives, plus a "theme" id field.
std::wstring UiThemePushScript();
// Self-contained variant for AddScriptToExecuteOnDocumentCreated: runs
// before the page defines applyUiTheme, so it applies the same vars /
// colorScheme / body.theme-dark directly (body class deferred to
// DOMContentLoaded when <body> does not exist yet). Idempotent — the
// NavigationCompleted UiThemePushScript() re-apply is a no-op visually.
// Registering this before Navigate() kills the dark-theme first-frame
// white flash (the page's light :root defaults never paint).
std::wstring UiThemeDocumentCreatedScript();
// Variants carrying caller-derived vars (search overlay: preset surface
// colours over the mist/obsidian skeleton). Same payload shape and
// dark flag semantics (theme id decides body.theme-dark).
std::wstring UiThemePushScriptFor(
    const std::unordered_map<std::string, std::string>& vars,
    const std::string& theme_id);
std::wstring UiThemeDocumentCreatedScriptFor(
    const std::unordered_map<std::string, std::string>& vars,
    const std::string& theme_id);

struct UiThemeRgb {
  unsigned char r;
  unsigned char g;
  unsigned char b;
};
bool CurrentUiThemeIsDark();
// Palette "window" / "content" tones of the current theme, for host-window
// background brushes and WebView2 DefaultBackgroundColor so the native
// surface under/around the page matches the page's first frame
// (obsidian #111419/#161A20, mica #EDF1F4/#F3F6F8).
UiThemeRgb CurrentUiThemeWindowRgb();
UiThemeRgb CurrentUiThemeContentRgb();
