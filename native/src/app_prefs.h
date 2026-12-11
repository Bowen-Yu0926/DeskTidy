#pragma once

#include <string>
#include <vector>

struct AppPrefs {
  bool auto_organize_on_startup = false;
  // 监视桌面变化：新文件/删除后刷新图标。**不再**触发规则整理——规则只在
  // 手动「一键整理 / 重新整理」时执行，避免自动把新文件钉进分区。
  bool auto_organize_watch = true;
  // 0 = record until toggle/stop; >0 = ffmpeg -t seconds auto-stop.
  int record_seconds = 0;
  // Soft file-size cap in MiB (P2-38). 0 = unlimited; default 2048.
  int record_max_mb = 2048;
  // 0 low, 1 medium, 2 high (libx264 CRF).
  int record_quality = 2;
  // Capture frame rate (Python screen_record.fps). Clamped 15–60 at load.
  int record_fps = 30;
  // U1 screen_record.enabled — tray (T1) reads this to decide whether recording
  // is available. Default false (Python screen_record.enabled).
  bool record_enabled = false;
  std::wstring record_output_dir;
  // DirectShow microphone name. Empty skips audio.
  std::wstring record_mic;
  // Fence style preset (Python fence_style_preset). Legacy JSON key: theme_id.
  std::string theme_id = "navy";
  // Settings UI theme (Python theme): mist / graphite / sky / mint / lavender / peach.
  std::string ui_theme = "mica";   // 界面主题：obsidian(深) / mica(浅)
  // Extensions page (Python float-bar / feature toggles).
  bool minutes_on_bar = true;
  // U1: real enable/disable of each tool (Python meeting_minutes.enabled /
  // calculator.enabled / desktop_todos.enabled). Distinct from *_on_bar which
  // only controls the page-bar visibility.
  bool minutes_enabled = false;
  bool calculator_enabled = false;
  bool todos_enabled = false;
  bool notepad_enabled = true;
  bool record_on_bar = false;
  bool calculator_on_bar = false;
  bool todos_on_bar = false;
  int screenshot_max_pins = 3;
  std::wstring notepad_folder;
  // One-shot migration marker: legacy DeskTidyNative\notes copied to the
  // configured notes folder (Python notepad folder). Empty = not yet migrated.
  bool notes_migrated = false;
  // Right-edge page bar Y offset within the primary work area (-1 = center).
  int page_bar_anchor_y = -1;
  // File search (Python file_search).
  bool search_desktop = true;
  bool search_documents = true;
  bool search_downloads = true;
  // When true, search all fixed drives. Default false — pick disks in the
  // search panel (otherwise Desktop/Documents/Downloads).
  bool search_all_drives = false;
  int search_max_results = 50;
  int search_max_depth = 12;
  // U1 file_search.include_open_folders / include_hidden / threads (Python
  // defaults: true / false / 2).
  bool search_include_open_folders = true;
  bool search_include_hidden = false;
  int search_threads = 2;
  // Dock (Python dock.position / opacity).
  // 0=bottom, 1=left, 2=right
  int dock_edge = 0;
  // 50–100 percent opacity for the dock chrome.
  int dock_opacity = 85;
  // Dock visibility (Python dock.enabled). Off by default.
  bool dock_visible = false;
  // U1 dock.items — independent dock item list (Python dock.items). No longer
  // borrows the system_software fence pins.
  std::vector<std::wstring> dock_items;
  bool check_update_on_startup = true;
  // Opt-in: ShellExecute runas hotkey helper for elevated/fullscreen FG (P1-28).
  // Default false — never UAC on every cold start (market: normal-priv always-on).
  bool elevate_hotkey_helper = false;
  std::wstring update_notified_tag;
  // Unix seconds when update_notified_tag was last soft-reminded (24h dedupe).
  long long update_notified_at = 0;
  // Desktop background cascade menu (Python desktop_right_click_menu).
  bool desktop_right_click_menu = true;
  // Settings → 常规 (Python MainWindow general prefs).
  bool close_to_tray = true;
  // One-shot "close vs minimize-to-tray" prompt (Python close_behavior_prompted).
  bool close_behavior_prompted = false;
  // Running-session marker (Python session_active).
  bool session_active = false;
  bool show_fences = true;          // always on; UI toggle removed
  bool double_click_hide = false;   // feature removed; kept for prefs compat
  // Fences-class: unpinned desktop floats shared across pages (default on).
  bool enable_public_desktop = true;
  // Loose-float icon zoom, percent of the desktop grid (70–160). Separate from
  // per-fence zoom: the public strip is a different surface with its own size.
  int public_icon_zoom = 100;
  // Right-edge page bar when pet does not host pages (Python show_page_indicator).
  bool show_page_indicator = true;
  // Edge page chrome: "float" = mist card peek; "tabs" = discrete bookmark chips.
  std::string page_chrome_style = "float";
  // 分页切换器由谁显示：
  //   "pet"  —— 宠物头顶的浮动气泡（默认，宠物可见时接管）
  //   "edge" —— 屏幕右侧的页签栏（无论宠物是否可见都用它）
  // 二选一，不能同时出现。page_chrome_style 只决定"右侧栏长什么样"，
  // 与本项无关——之前把两件事混在一起，导致气泡和页签同时出现。
  std::string page_display_mode = "pet";
  // Page bar independent color style preset (navy / obsidian / aurora / sunset / etc.)
  std::string page_bar_style = "navy";
  // Portal / desktop scan exclude patterns (Python exclude_patterns).
  std::vector<std::wstring> exclude_patterns;
  // U6 first-run markers (Python first_run_guide_done / first_run_organize_done).
  // False = not yet shown/done, so a true first install shows the guide and runs
  // the one-time organize.
  bool first_run_guide_done = false;
  bool first_run_organize_done = false;
  // U6 last-seen product version, for the upgrade "new features" tip.
  std::wstring last_seen_version;
  // Notes library search (Python notes_library.py MAX_SEARCH_* / casefold).
  // Case-sensitive content search (default false = case-insensitive).
  bool notes_search_case_sensitive = false;
  // Cap on search hits so the UI stays responsive (Python 200).
  int notes_search_max_hits = 200;
  // Skip files larger than this many bytes during content search (Python 512KiB).
  int notes_search_max_file_bytes = 512 * 1024;
  // 全屏/游戏自动节能让路（检测到前台全屏覆盖应用时暂停桌面动效与挂件高频刷新）
  bool balanced_game_mode = true;
  // 【已下线，仅存量兼容】液态玻璃材质微调：圆角/不透明度/折射高光已整合
  // 进各样式预设（FenceStylePreset）。三字段继续解析与回写以兼容旧 prefs
  // 文件，但加载后忽略、不再生效；设置页滑杆已移除。
  int glass_radius_override = 0;
  int glass_opacity_pct = 0;
  int glass_specular_pct = 100;
  // 轻量桌面挂件：液态玻璃时钟与倒数日（默认关闭，按需在设置页开启，避免遮挡满屏分区）
  bool clock_widget_enabled = false;
  int clock_widget_x = -1;
  int clock_widget_y = -1;
  // 验证器悬浮卡片（默认隐藏，从托盘菜单打开）
  // 功能开关：决定分页器上是否出现「验证器」入口。
  bool totp_widget_enabled = false;
  // 面板是否处于打开状态。与上面分开存，是因为「启用功能」不等于
  // 「现在就把面板摊在桌面上」——启动和 Win+D 切回时只恢复这里为 true 的。
  bool totp_panel_open = false;
  int totp_widget_x = -1;
  int totp_widget_y = -1;
  std::wstring countdown_title;
  std::wstring countdown_date;
  // 右侧边缘液态玻璃灵动岛（合并原分页条 + 灵动岛，严格桌面层永不置顶）
  bool dynamic_island_enabled = true;
};

AppPrefs LoadAppPrefs();
void SaveAppPrefs(const AppPrefs& prefs);
std::wstring NormalizeRecordMic(const std::wstring& mic);
AppPrefs LoadAppPrefsFromPath(const std::wstring& path);
void SaveAppPrefsToPath(const AppPrefs& prefs, const std::wstring& path);
