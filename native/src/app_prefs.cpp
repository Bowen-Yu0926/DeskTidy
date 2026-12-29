#include "app_prefs.h"
#include "app_prefs_parse.h"

#include "fence_style.h"
#include "log.h"
#include "paths_util.h"

#include <Windows.h>

#include <fstream>
#include <sstream>
#include <string>

namespace {

StoreLoadedGuard g_prefs_guard;

std::wstring PrefsPath() { return JoinPath(NativeDataDir(), L"app_prefs.json"); }

using prefsparse::ConsumeIntToken;
using prefsparse::FindIntField;
using prefsparse::FindPrefsKeyColon;
using prefsparse::ParseBoolField;
using prefsparse::ParseInt64Field;
using prefsparse::ParseIntField;

std::string ParseStringField(const std::string& json, const char* key) {
  const size_t colon = FindPrefsKeyColon(json, key);
  if (colon == std::string::npos) {
    return {};
  }
  size_t p = colon + 1;
  while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                             json[p] == '\r' || json[p] == '\n')) {
    ++p;
  }
  if (p >= json.size() || json[p] != '"') {
    return {};
  }
  ++p;
  const size_t begin = p;
  // Walk to the unescaped closing quote, then decode the escape sequence as a
  // whole. The old per-char loop dropped the backslash and kept the next char,
  // turning a legacy escaped "\u4e2d\u6587" path into literal "u4e2du6587".
  while (p < json.size()) {
    if (json[p] == '\\' && p + 1 < json.size()) {
      p += 2;
    } else if (json[p] == '"') {
      break;
    } else {
      ++p;
    }
  }
  if (p >= json.size()) {
    return {};
  }
  return UnescapeJsonUtf8(json.substr(begin, p - begin));
}

std::string EscapeJson(const std::string& s) { return EscapeJsonUtf8(s); }

// Parse a JSON array of strings, e.g. "exclude_patterns":["desktop.ini","DeskTidy"].
std::vector<std::wstring> ParseStringArrayField(const std::string& json,
                                                const char* key) {
  std::vector<std::wstring> out;
  const size_t colon = FindPrefsKeyColon(json, key);
  if (colon == std::string::npos) {
    return out;
  }
  size_t p = colon + 1;
  while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                             json[p] == '\r' || json[p] == '\n')) {
    ++p;
  }
  if (p >= json.size() || json[p] != '[') {
    return out;
  }
  size_t q = p + 1;
  while (q < json.size()) {
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t' ||
                               json[q] == '\n' || json[q] == '\r' ||
                               json[q] == ',')) {
      ++q;
    }
    if (q >= json.size() || json[q] == ']') {
      break;
    }
    if (json[q] != '"') {
      break;
    }
    ++q;
    const size_t begin = q;
    while (q < json.size() && json[q] != '"') {
      if (json[q] == '\\' && q + 1 < json.size()) {
        q += 2;
      } else {
        ++q;
      }
    }
    if (q >= json.size()) {
      break;
    }
    out.push_back(WidenUtf8(UnescapeJsonUtf8(json.substr(begin, q - begin))));
    ++q;
  }
  return out;
}

// A prefs file is usable only if structurally complete (not a truncated /
// corrupted write). The per-field parser is otherwise lenient: missing
// fields fall back to defaults (old-file compatibility), but a torn file
// must not degrade to defaults and then be saved over the original.
bool LooksLikePrefsJson(const std::string& s) {
  return JsonTextLooksComplete(s);
}

}  // namespace

std::wstring NormalizeRecordMic(const std::wstring& mic) {
  return prefsparse::NormalizeRecordMic(mic);
}

AppPrefs LoadAppPrefsFromPath(const std::wstring& path) {
  const bool is_live = _wcsicmp(path.c_str(), PrefsPath().c_str()) == 0;
  std::string json;
  bool exists = false;
  bool healed_broken_theme = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    // 主文件不存在：.bak 完整则恢复，否则合法默认（首次运行）。
    std::string bak;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && LooksLikePrefsJson(bak)) {
      json = std::move(bak);
      if (is_live) {
        g_prefs_guard.MarkLoaded(true);
        LogLine(L"[prefs] main missing, restored from .bak");
      }
    } else {
      if (is_live) {
        g_prefs_guard.MarkLoaded(true);
      }
      return AppPrefs{};
    }
  } else if (!read || !LooksLikePrefsJson(json)) {
    // 先尝试自愈历史版本 "theme": "mica, 漏闭合引号导致的主文件损坏，
    // 优先保住主文件中用户的最新开关配置（如 ssh_terminal_enabled），
    // 自愈失败再回退完整 .bak 或进入降级保护。
    std::string healed = json;
    if (read && prefsparse::HealLegacyBrokenThemeQuote(&healed) &&
        LooksLikePrefsJson(healed)) {
      json = std::move(healed);
      healed_broken_theme = true;
      if (is_live) {
        g_prefs_guard.MarkLoaded(true);
        LogLine(L"[prefs] healed legacy missing quote on theme field");
      }
    } else {
      std::string bak;
      if (ReadUtf8FileStrict(path + L".bak", &bak) && LooksLikePrefsJson(bak)) {
        json = std::move(bak);
        if (is_live) {
          g_prefs_guard.MarkLoaded(true);
          LogLine(L"[prefs] main corrupt, restored from .bak");
        }
      } else {
        if (is_live) {
          g_prefs_guard.MarkLoaded(false);
          LogLine(L"[prefs] app_prefs.json incomplete, refusing overwrite");
        }
        return AppPrefs{};
      }
    }
  } else if (is_live) {
    g_prefs_guard.MarkLoaded(true);
  }
  AppPrefs prefs;
  prefs.auto_organize_on_startup =
      ParseBoolField(json, "auto_organize_on_startup", false);
  prefs.record_seconds = ParseIntField(json, "record_seconds", 0);
  if (prefs.record_seconds < 0) {
    prefs.record_seconds = 0;
  }
  prefs.record_max_mb = ParseIntField(json, "record_max_mb", 2048);
  if (prefs.record_max_mb < 0) {
    prefs.record_max_mb = 0;
  }
  prefs.record_quality = ParseIntField(json, "record_quality", 2);
  if (prefs.record_quality < 0 || prefs.record_quality > 2) {
    prefs.record_quality = 2;
  }
  prefs.record_fps = ParseIntField(json, "record_fps", 30);
  if (prefs.record_fps < 15 || prefs.record_fps > 60) {
    prefs.record_fps = 30;
  }
  prefs.record_enabled = ParseBoolField(json, "record_enabled", false);
  const std::string dir = ParseStringField(json, "record_output_dir");
  if (!dir.empty()) {
    prefs.record_output_dir = WidenUtf8(dir);
  }
  const std::string mic = ParseStringField(json, "record_mic");
  if (!mic.empty()) {
    const std::wstring norm = NormalizeRecordMic(WidenUtf8(mic));
    if (!norm.empty()) {
      prefs.record_mic = norm;
    }
  }
  const std::string theme = ParseStringField(json, "theme_id");
  if (!theme.empty()) {
    prefs.theme_id = theme;
  }
  // Python fence_style_preset / theme keys (import compatibility).
  const std::string fence_preset = ParseStringField(json, "fence_style_preset");
  if (!fence_preset.empty()) {
    prefs.theme_id = fence_preset;
  }
  // 成套主题迁移：退役 id（mica/slate/cream…）加载即归一到后继主题，
  // 下次 SaveAppPrefs 落盘新 id，存量配置无痛升级。
  if (!prefs.theme_id.empty()) {
    prefs.theme_id = NormalizeFenceStyleId(prefs.theme_id);
  }
  const std::string ui = ParseStringField(json, "ui_theme");
  if (!ui.empty()) {
    prefs.ui_theme = ui;
  } else {
    const std::string py_theme = ParseStringField(json, "theme");
    // Avoid treating fence ids (charcoal/…) as UI themes.
    if (py_theme == "mist" || py_theme == "graphite" || py_theme == "sky" ||
        py_theme == "mint" || py_theme == "lavender" || py_theme == "peach") {
      prefs.ui_theme = py_theme;
    }
  }
  prefs.calculator_enabled = ParseBoolField(json, "calculator_enabled", false);
  prefs.notepad_enabled = ParseBoolField(json, "notepad_enabled", true);
  prefs.elevate_hotkey_helper =
      ParseBoolField(json, "elevate_hotkey_helper", false);
  prefs.record_on_bar = ParseBoolField(json, "record_on_bar", false);
  prefs.calculator_on_bar = ParseBoolField(json, "calculator_on_bar", false);
  prefs.screenshot_max_pins = ParseIntField(json, "screenshot_max_pins", 3);
  if (prefs.screenshot_max_pins < 1) {
    prefs.screenshot_max_pins = 1;
  }
  if (prefs.screenshot_max_pins > 5) {
    prefs.screenshot_max_pins = 5;
  }
  const std::string notes = ParseStringField(json, "notepad_folder");
  if (!notes.empty()) {
    prefs.notepad_folder = WidenUtf8(notes);
  }
  prefs.notes_migrated = ParseBoolField(json, "notes_migrated", false);
  prefs.page_bar_anchor_y = ParseIntField(json, "page_bar_anchor_y", -1);
  prefs.search_desktop = ParseBoolField(json, "search_desktop", true);
  prefs.search_documents = ParseBoolField(json, "search_documents", true);
  prefs.search_downloads = ParseBoolField(json, "search_downloads", true);
  prefs.search_all_drives = ParseBoolField(json, "search_all_drives", false);
  prefs.search_max_results = ParseIntField(json, "search_max_results", 50);
  if (prefs.search_max_results < 10) {
    prefs.search_max_results = 10;
  }
  if (prefs.search_max_results > 500) {
    prefs.search_max_results = 500;
  }
  prefs.search_max_depth = ParseIntField(json, "search_max_depth", 12);
  if (prefs.search_max_depth < 1) {
    prefs.search_max_depth = 1;
  }
  if (prefs.search_max_depth > 32) {
    prefs.search_max_depth = 32;
  }
  prefs.search_include_open_folders =
      ParseBoolField(json, "search_include_open_folders", true);
  prefs.search_include_hidden =
      ParseBoolField(json, "search_include_hidden", false);
  prefs.search_threads = ParseIntField(json, "search_threads", 2);
  if (prefs.search_threads < 1) {
    prefs.search_threads = 1;
  }
  if (prefs.search_threads > 64) {
    prefs.search_threads = 64;
  }
  prefs.dock_edge = ParseIntField(json, "dock_edge", 0);
  if (prefs.dock_edge < 0 || prefs.dock_edge > 2) {
    prefs.dock_edge = 0;
  }
  prefs.dock_opacity = ParseIntField(json, "dock_opacity", 85);
  if (prefs.dock_opacity < 50) {
    prefs.dock_opacity = 50;
  }
  if (prefs.dock_opacity > 100) {
    prefs.dock_opacity = 100;
  }
  prefs.dock_visible = ParseBoolField(json, "dock_visible", false);
  prefs.dock_items = ParseStringArrayField(json, "dock_items");
  const std::string notified = ParseStringField(json, "update_notified_tag");
  if (!notified.empty()) {
    prefs.update_notified_tag = WidenUtf8(notified);
  }
  prefs.update_notified_at =
      ParseInt64Field(json, "update_notified_at", 0);
  // auto_snapshot_on_change removed — ignore if present in older prefs files.
  // Always on; settings toggle removed (parity: shell verbs stay registered).
  prefs.desktop_right_click_menu = true;
  prefs.session_active = ParseBoolField(json, "session_active", false);
  prefs.show_fences = true;  // always shown; ignore persisted false
  prefs.double_click_hide = false;  // feature removed
  const bool public_migrated =
      ParseBoolField(json, "public_desktop_pref_migrated_v1", false);
  // 公共区域功能（未入分区图标跨分页共享）默认且始终启用
  prefs.enable_public_desktop = true;
  prefs.public_icon_zoom =
      (std::min)(160, (std::max)(70,
                                 ParseIntField(json, "public_icon_zoom", 100)));
  prefs.show_page_indicator =
      ParseBoolField(json, "show_page_indicator", true);
  {
    const std::string mode = ParseStringField(json, "page_display_mode");
    // 只接受两个明确取值，其余（含旧配置缺字段）一律回默认 pet。
    prefs.page_display_mode = (mode == "edge") ? "edge" : "pet";
  }
  {
    const std::string bar_style = ParseStringField(json, "page_bar_style");
    if (!bar_style.empty()) {
      prefs.page_bar_style = NormalizeFenceStyleId(bar_style);
    } else {
      prefs.page_bar_style = "navy";
    }
  }
  prefs.exclude_patterns = ParseStringArrayField(json, "exclude_patterns");
  if (prefs.exclude_patterns.empty()) {
    prefs.exclude_patterns = {L"desktop.ini", L"DeskTidy"};
  }
  prefs.first_run_guide_done =
      ParseBoolField(json, "first_run_guide_done", false);
  prefs.first_run_organize_done =
      ParseBoolField(json, "first_run_organize_done", false);
  const std::string seen_ver = ParseStringField(json, "last_seen_version");
  if (!seen_ver.empty()) {
    prefs.last_seen_version = WidenUtf8(seen_ver);
  }
  prefs.notes_search_case_sensitive =
      ParseBoolField(json, "notes_search_case_sensitive", false);
  prefs.notes_search_max_hits = ParseIntField(json, "notes_search_max_hits", 200);
  if (prefs.notes_search_max_hits < 10) {
    prefs.notes_search_max_hits = 10;
  }
  if (prefs.notes_search_max_hits > 2000) {
    prefs.notes_search_max_hits = 2000;
  }
  prefs.notes_search_max_file_bytes =
      ParseIntField(json, "notes_search_max_file_bytes", 512 * 1024);
  if (prefs.notes_search_max_file_bytes < 64 * 1024) {
    prefs.notes_search_max_file_bytes = 64 * 1024;
  }
  if (prefs.notes_search_max_file_bytes > 16 * 1024 * 1024) {
    prefs.notes_search_max_file_bytes = 16 * 1024 * 1024;
  }
  prefs.balanced_game_mode = ParseBoolField(json, "balanced_game_mode", true);
  prefs.glass_radius_override =
      ParseIntField(json, "glass_radius_override", 0);
  if (prefs.glass_radius_override < 0) prefs.glass_radius_override = 0;
  if (prefs.glass_radius_override > 28) prefs.glass_radius_override = 28;
  prefs.glass_opacity_pct = ParseIntField(json, "glass_opacity_pct", 0);
  if (prefs.glass_opacity_pct < 0) prefs.glass_opacity_pct = 0;
  if (prefs.glass_opacity_pct > 100) prefs.glass_opacity_pct = 100;
  prefs.glass_specular_pct = ParseIntField(json, "glass_specular_pct", 100);
  if (prefs.glass_specular_pct < 0) prefs.glass_specular_pct = 0;
  if (prefs.glass_specular_pct > 150) prefs.glass_specular_pct = 150;
  prefs.clock_widget_enabled =
      ParseBoolField(json, "clock_widget_enabled", false);
  prefs.clock_widget_x = ParseIntField(json, "clock_widget_x", -1);
  prefs.clock_widget_y = ParseIntField(json, "clock_widget_y", -1);
  prefs.totp_widget_enabled =
      ParseBoolField(json, "totp_widget_enabled", false);
  prefs.ssh_terminal_enabled =
      ParseBoolField(json, "ssh_terminal_enabled", false);
  prefs.totp_panel_open = ParseBoolField(json, "totp_panel_open", false);
  prefs.totp_widget_x = ParseIntField(json, "totp_widget_x", -1);
  prefs.totp_widget_y = ParseIntField(json, "totp_widget_y", -1);
  prefs.countdown_title = WidenUtf8(ParseStringField(json, "countdown_title"));
  prefs.countdown_date = WidenUtf8(ParseStringField(json, "countdown_date"));
  prefs.dynamic_island_enabled =
      ParseBoolField(json, "dynamic_island_enabled", true);
  if ((!public_migrated || healed_broken_theme) &&
      _wcsicmp(path.c_str(), PrefsPath().c_str()) == 0) {
    // Persist heal so a later opt-out or repaired JSON is written cleanly (only
    // for the live prefs file — never mutate an arbitrary file during ImportPrefs).
    SaveAppPrefsToPath(prefs, path);
  }
  return prefs;
}

AppPrefs LoadAppPrefs() { return LoadAppPrefsFromPath(PrefsPath()); }

bool AppPrefsLoadedOk() { return g_prefs_guard.loaded_ok(); }

bool SaveAppPrefsToPath(const AppPrefs& prefs, const std::wstring& path,
                        bool force) {
  const bool is_live = _wcsicmp(path.c_str(), PrefsPath().c_str()) == 0;
  if (is_live && !g_prefs_guard.CanSave(force)) {
    LogLine(L"[prefs] skip SaveAppPrefs: load was degraded");
    return false;
  }
  if (is_live && !force &&
      g_prefs_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(path)) {
    LogLine(L"[prefs] skip SaveAppPrefs: disk corrupt, never loaded");
    return false;
  }
  std::ostringstream out;
  out << "{\n  \"auto_organize_on_startup\": "
      << (prefs.auto_organize_on_startup ? "true" : "false")
      << ",\n  \"record_seconds\": " << prefs.record_seconds
      << ",\n  \"record_max_mb\": " << prefs.record_max_mb
      << ",\n  \"record_quality\": " << prefs.record_quality
      << ",\n  \"record_fps\": " << prefs.record_fps
      << ",\n  \"record_enabled\": "
      << (prefs.record_enabled ? "true" : "false")
      << ",\n  \"record_output_dir\": \""
      << EscapeJson(NarrowUtf8(prefs.record_output_dir))
      << "\",\n  \"record_mic\": \""
      << EscapeJson(NarrowUtf8(prefs.record_mic))
      << "\",\n  \"theme_id\": \"" << EscapeJson(prefs.theme_id)
      << "\",\n  \"fence_style_preset\": \"" << EscapeJson(prefs.theme_id)
      << "\",\n  \"ui_theme\": \"" << EscapeJson(prefs.ui_theme)
      << "\",\n  \"theme\": \"" << EscapeJson(prefs.ui_theme)
      << "\",\n  \"calculator_enabled\": "
      << (prefs.calculator_enabled ? "true" : "false")
      << ",\n  \"notepad_enabled\": "
      << (prefs.notepad_enabled ? "true" : "false")
      << ",\n  \"elevate_hotkey_helper\": "
      << (prefs.elevate_hotkey_helper ? "true" : "false")
      << ",\n  \"record_on_bar\": "
      << (prefs.record_on_bar ? "true" : "false")
      << ",\n  \"calculator_on_bar\": "
      << (prefs.calculator_on_bar ? "true" : "false")
      << ",\n  \"screenshot_max_pins\": " << prefs.screenshot_max_pins
      << ",\n  \"notepad_folder\": \""
      << EscapeJson(NarrowUtf8(prefs.notepad_folder))
      << "\",\n  \"notes_migrated\": "
      << (prefs.notes_migrated ? "true" : "false")
      << ",\n  \"page_bar_anchor_y\": " << prefs.page_bar_anchor_y
      << ",\n  \"search_desktop\": "
      << (prefs.search_desktop ? "true" : "false")
      << ",\n  \"search_documents\": "
      << (prefs.search_documents ? "true" : "false")
      << ",\n  \"search_downloads\": "
      << (prefs.search_downloads ? "true" : "false")
      << ",\n  \"search_all_drives\": "
      << (prefs.search_all_drives ? "true" : "false")
      << ",\n  \"search_max_results\": " << prefs.search_max_results
      << ",\n  \"search_max_depth\": " << prefs.search_max_depth
      << ",\n  \"search_include_open_folders\": "
      << (prefs.search_include_open_folders ? "true" : "false")
      << ",\n  \"search_include_hidden\": "
      << (prefs.search_include_hidden ? "true" : "false")
      << ",\n  \"search_threads\": " << prefs.search_threads
      << ",\n  \"dock_edge\": " << prefs.dock_edge
      << ",\n  \"dock_opacity\": " << prefs.dock_opacity
      << ",\n  \"dock_visible\": " << (prefs.dock_visible ? "true" : "false")
      << ",\n  \"update_notified_tag\": \""
      << EscapeJson(NarrowUtf8(prefs.update_notified_tag))
      << "\",\n  \"update_notified_at\": " << prefs.update_notified_at
      << ",\n  \"desktop_right_click_menu\": "
      << (prefs.desktop_right_click_menu ? "true" : "false")
      << ",\n  \"session_active\": "
      << (prefs.session_active ? "true" : "false")
      << ",\n  \"show_fences\": " << (prefs.show_fences ? "true" : "false")
      << ",\n  \"double_click_hide\": "
      << (prefs.double_click_hide ? "true" : "false")
      << ",\n  \"enable_public_desktop\": "
      << (prefs.enable_public_desktop ? "true" : "false")
      << ",\n  \"public_desktop_pref_migrated_v1\": true"
      << ",\n  \"public_icon_zoom\": " << prefs.public_icon_zoom
      << ",\n  \"show_page_indicator\": "
      << (prefs.show_page_indicator ? "true" : "false")
      << ",\n  \"page_display_mode\": \""
      << EscapeJson(prefs.page_display_mode) << "\""
      << ",\n  \"page_bar_style\": \""
      << EscapeJson(prefs.page_bar_style) << "\""
       << ",\n  \"exclude_patterns\": [";
  for (size_t i = 0; i < prefs.exclude_patterns.size(); ++i) {
    if (i) {
      out << ", ";
    }
    out << "\"" << EscapeJson(NarrowUtf8(prefs.exclude_patterns[i])) << "\"";
  }
  out << "],\n  \"dock_items\": [";
  for (size_t i = 0; i < prefs.dock_items.size(); ++i) {
    if (i) {
      out << ", ";
    }
    out << "\"" << EscapeJson(NarrowUtf8(prefs.dock_items[i])) << "\"";
  }
  out << "],\n  \"notes_search_case_sensitive\": "
      << (prefs.notes_search_case_sensitive ? "true" : "false")
      << ",\n  \"notes_search_max_hits\": " << prefs.notes_search_max_hits
      << ",\n  \"notes_search_max_file_bytes\": "
      << prefs.notes_search_max_file_bytes
      << ",\n  \"first_run_guide_done\": "
      << (prefs.first_run_guide_done ? "true" : "false")
      << ",\n  \"first_run_organize_done\": "
      << (prefs.first_run_organize_done ? "true" : "false")
      << ",\n  \"last_seen_version\": \""
      << EscapeJson(NarrowUtf8(prefs.last_seen_version))
      << "\",\n  \"balanced_game_mode\": "
      << (prefs.balanced_game_mode ? "true" : "false")
      << ",\n  \"glass_radius_override\": " << prefs.glass_radius_override
      << ",\n  \"glass_opacity_pct\": " << prefs.glass_opacity_pct
      << ",\n  \"glass_specular_pct\": " << prefs.glass_specular_pct
      << ",\n  \"clock_widget_enabled\": "
      << (prefs.clock_widget_enabled ? "true" : "false")
      << ",\n  \"clock_widget_x\": " << prefs.clock_widget_x
      << ",\n  \"clock_widget_y\": " << prefs.clock_widget_y
      << ",\n  \"totp_widget_enabled\": "
      << (prefs.totp_widget_enabled ? "true" : "false")
      << ",\n  \"ssh_terminal_enabled\": "
      << (prefs.ssh_terminal_enabled ? "true" : "false")
      << ",\n  \"totp_panel_open\": "
      << (prefs.totp_panel_open ? "true" : "false")
      << ",\n  \"totp_widget_x\": " << prefs.totp_widget_x
      << ",\n  \"totp_widget_y\": " << prefs.totp_widget_y
      << ",\n  \"countdown_title\": \""
      << EscapeJson(NarrowUtf8(prefs.countdown_title))
      << "\",\n  \"countdown_date\": \""
      << EscapeJson(NarrowUtf8(prefs.countdown_date))
      << "\",\n  \"dynamic_island_enabled\": "
      << (prefs.dynamic_island_enabled ? "true" : "false")
      << "\n}\n";
  const std::string json = out.str();

  // Atomic write: unique temp + write-through flush, then atomic replace with
  // a .bak of the previous good file (.bak 提升前校验主文件完整，损坏主
  // 文件不污染 .bak). Shared helper so this and the layout / rules /
  // stores cannot drift apart.
  const bool ok = AtomicWriteUtf8File(path, json, true, false, true);
  if (ok && is_live) {
    g_prefs_guard.MarkSaved();
  }
  return ok;
}

bool SaveAppPrefs(const AppPrefs& prefs, bool force) {
  return SaveAppPrefsToPath(prefs, PrefsPath(), force);
}
