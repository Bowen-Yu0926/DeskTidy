#pragma once

#include <Windows.h>

#include "security_guards.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// APPWINDOW settings host — WebView2 UI (Python mist sidebar style).
class SettingsWindow {
 public:
  using VoidFn = std::function<void()>;
  using IndexFn = std::function<void(int)>;
  using RenameFn = std::function<void(int, const std::wstring&)>;
  using PageFn = std::function<void(int, int)>;
  using BoolFn = std::function<void(bool)>;

  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  ~SettingsWindow() { Destroy(); }
  // Prefetch WebView2 so the first tray open is not a cold start.
  HWND Hwnd() const { return hwnd_; }
  bool IsOpen() const;
  // True once the settings WebView has loaded and can receive state pushes.
  // While false (window never opened, or hidden before first ready) App's
  // expensive PushExtensionSettings/PushHotkeyState should only mark dirty.
  bool IsWebReady() const { return webview_ != nullptr && web_ready_; }

  void SetFenceNames(const std::vector<std::wstring>& names);
  void SetPageNames(const std::vector<std::wstring>& names, bool push = true);
  void SetCurrentPage(int page, bool push = true);
  // Mirror a settings.html toggle into ext_ so the next PushState is not stale.
  bool ApplyExtToggleLocal(const std::wstring& id, bool value);
  void ApplyStyle(COLORREF background, COLORREF accent, COLORREF title);
  void SetToggles(bool dock_on, bool pet_on, bool autostart_on);
  void SetOrganizePrefs(bool startup_on);
  struct OrgFileRow {
    std::wstring name;
    std::wstring type;
    std::wstring size;
  };
  // pending / organized / total KPIs + table rows + dry-run preview lines.
  void SetOrganizePreview(const std::vector<std::wstring>& preview_lines,
                          int pending = -1, int organized = -1, int total = -1,
                          const std::vector<OrgFileRow>& files = {});
  // Extensions page fields (Python ExtensionsWidget parity).
  struct ExtState {
    // U1: real tool enable/disable (Python calculator/calculator
    // .enabled). *_on_bar only controls page-bar visibility.
    bool calculator_enabled = false;
    bool notepad_enabled = true;
    // Opt-in UAC hotkey helper for elevated/fullscreen FG (default off).
    bool elevate_hotkey_helper = false;
    bool record_on_bar = false;
    // U1 screen_record.enabled (tray T1 gating).
    bool record_enabled = false;
    bool calculator_on_bar = false;
    int screenshot_max_pins = 3;
    int record_quality = 2;
    std::wstring notepad_folder;
    std::wstring record_dir;
    // 扩展卡摘要真实化探针（F2-11）：文件夹实际存在性与
    // DeskNote 快捷方式实际落点，由 app 填充，页面不编造。
    bool notepad_folder_exists = false;
    bool record_dir_exists = false;
    bool desknote_shortcut_desktop = false;
    bool desknote_shortcut_start_menu = false;
    std::wstring record_mic;
    std::vector<std::wstring> record_mics;
    // Resolved defaults for empty-path placeholders (Python resolve_*).
    std::wstring notepad_folder_default;
    std::wstring record_dir_default;
    struct PageFolder {
      std::wstring name;
      std::wstring path;
    };
    std::vector<PageFolder> page_folders;
    std::vector<std::wstring> whitelist;
    bool search_desktop = true;
    bool search_documents = true;
    bool search_downloads = true;
    bool search_all_drives = false;
    int search_max_results = 50;
    int search_max_depth = 12;
    // U1 file_search.include_open_folders / include_hidden / threads.
    bool search_include_open_folders = true;
    bool search_include_hidden = false;
    int search_threads = 2;
    bool pet_show_bubbles = true;
    float pet_size_scale = 1.f;
    std::wstring pet_character = L"hoodie";
    std::vector<std::wstring> pet_characters;
    int dock_edge = 0;
    int dock_opacity = 85;
    // U1 dock.items — independent dock item paths (Python dock.items).
    std::vector<std::wstring> dock_items;
    // U1 exclude_patterns — editable portal scan excludes (Python exclude_patterns).
    std::vector<std::wstring> exclude_patterns;
    // U1 filename_rules / category_fence_map (Python organize categories),
    // editable single-line forms ("cat=fence; ..." / "cat=p1,p2; ...").
    std::wstring category_fence_map_text;
    std::wstring filename_rules_text;
    bool desktop_right_click_menu = true;
  bool show_fences = true;
  bool double_click_hide = false;
    bool enable_public_desktop = true;
    bool show_page_indicator = true;
    bool balanced_game_mode = true;
    int glass_radius_override = 0;
    int glass_opacity_pct = 0;
    int glass_specular_pct = 100;
    bool clock_widget_enabled = false;
    bool totp_widget_enabled = false;
    bool ssh_terminal_enabled = false;
    bool totp_account_unlocked = false;
    std::wstring totp_account_login;
    bool is_admin = false;   // 仅用于显示「账号管理」入口
    bool dynamic_island_enabled = true;
    std::string page_display_mode = "pet";    // pet | edge
    std::string page_bar_style = "navy";
    std::string lang = "zh";
    std::wstring app_version = L"0.0.0";
    // Fence style preset (legacy field name theme_id in JSON).
    std::string theme_id = "navy";
    std::string ui_theme = "mica";   // 界面主题：obsidian(深) / mica(浅)
    struct ThemeOption {
      std::string id;
      std::wstring name;
      // Preset colours for the settings-page mini-fence preview (fence
      // themes only; ui_themes leave these empty). The page renders the
      // preview from these fields — not from a hard-coded table — so a
      // preset retune (incl. chameleon's wallpaper-sampled colours and the
      // upcoming theme bundles) flows into the preview automatically.
      std::wstring bg;      // "#RRGGBB" gradient bottom stop
      std::wstring bg_top;  // "#RRGGBB" gradient top stop
      std::wstring bg_mid;  // "#RRGGBB" gradient middle stop
      int mid_pos = 50;     // middle stop position percent
      std::wstring accent;  // "#RRGGBB"
      std::wstring text;    // "#RRGGBB" title/caption ink
      std::wstring plate;   // "rgba(r,g,b,a)" icon-cell backing plate
      std::wstring plate_edge;  // "rgba(r,g,b,a)" plate hairline
      int plate_radius = 10;    // plate corner radius px @96 DPI
      int alpha = 255;      // panel alpha 0..255 (representative = mid)
      int alpha_top = 255;  // per-stop panel alphas (成套主题逐套透明度)
      int alpha_mid = 255;
      int alpha_bottom = 255;
      int radius = 20;      // corner radius px @96 DPI
      int tab_radius = 12;  // tab capsule radius px @96 DPI
      bool light = false;
      // Material language enums (FenceTexture/FenceSheen/FenceEdge/
      // FenceDecor/FenceTitleDot/FenceOrnament values) + ornament asset
      // stem, so the settings preview can render the full theme without
      // a hard-coded table.
      int texture = 0;
      int texture_alpha = 0;
      int sheen = 0;
      std::wstring sheen_color;  // "rgba(r,g,b,a)"
      int edge = 0;
      std::wstring edge_color;   // "rgba(r,g,b,a)"
      int decor = 0;
      std::wstring decor_color;  // "rgba(r,g,b,a)"
      int title_dot = 0;
      int ornament = 0;
      std::string ornament_id;   // cloud/obsidian/celadon/sunset/navy/glass
      int island_alpha = 255;
      int dock_alpha = 255;
      int bubble_alpha = 255;
      int shadow_blur = 9;
      int shadow_dy = 6;
    };
    std::vector<ThemeOption> themes;
    std::vector<ThemeOption> ui_themes;
    struct FenceCard {
      int index = 0;
      std::wstring title;
      int page = 0;
      // Multi-page membership (Fences); empty → treat as {page}.
      std::vector<int> pages;
      std::string style_id = "navy";
      int opacity_pct = 70;  // 35–100
      // Organize rule kinds: "icon" (软件) / "file" (文档). Empty = no rule.
      std::vector<std::string> organize_kinds;
      bool system_fence = false;
      bool position_locked = false;
      // Freezes icon set + order (separate from position lock, as in Fences).
      bool content_locked = false;
      // Caption lines for idle tiles (1..3) and caption visibility.
      int label_lines = 2;
      bool show_labels = true;
      // Grid pitch percent, title bar visibility, idle fade.
      int cell_scale = 100;
      // Sort key + direction (direction is ignored when sort_by == "manual").
      std::string sort_by = "manual";  // 预设化：固定手动
      bool sort_desc = false;
      // Corner radius px @96 DPI; -1 = follow the style preset.
      int radius = -1;
      bool show_title = true;
      bool fade_on_idle = false;
      // User-hide (fence menu 「隐藏」); settings can Show again (Fences recover).
      bool visible = true;
      // Custom colours override the preset; "#rrggbb" for the pickers.
      bool has_custom_colors = false;
      std::wstring custom_bg;
      std::wstring custom_accent;
    };
    std::vector<FenceCard> fence_cards;
    // Per-page lock flags (index aligned with page_names_).
    std::vector<bool> page_locked;
    struct SnapPreviewBox {
      std::wstring title;
      int x = 0;
      int y = 0;
      int w = 0;
      int h = 0;
      int page = 0;
      std::string style_id = "navy";
      bool collapsed = false;
      int icon_count = 0;
      std::vector<std::string> pin_thumbs;
    };
    struct SnapPreviewIcon {
      int x = 0;
      int y = 0;
      std::string thumb;
    };
    struct SnapCard {
      std::wstring name;
      std::wstring meta;
      int focus_page = 0;
      int work_w = 0;
      int work_h = 0;
      std::vector<std::wstring> page_names;
      std::vector<SnapPreviewBox> preview;
      std::vector<SnapPreviewIcon> icons;
    };
    std::vector<SnapCard> snapshots;
  };
  void SetExtensionState(const ExtState& ext);
  // Fired when WM_CLOSE hides the window to tray (P2-1 tray tip + trim).
  void SetOnHideToTray(VoidFn fn) { on_hide_to_tray_ = std::move(fn); }
  // Fired after settings.html is ready (each Navigate). App should re-push
  // extension state so snapshot/fence cards are not lost across reloads.
  void SetOnReady(VoidFn fn) { on_ready_ = std::move(fn); }
  // Fired at the end of Show() (tray re-open). App uses it to flush state that
  // changed while the window was hidden and no WebView push was possible.
  void SetOnShown(VoidFn fn) { on_shown_ = std::move(fn); }
  void ApplyUiThemeVars(const std::unordered_map<std::string, std::string>& vars);
  void SetOnFenceStyle(std::function<void(int, const std::wstring&)> fn) {
    on_fence_style_ = std::move(fn);
  }
  void SetOnFenceOpacity(std::function<void(int, int)> fn) {
    on_fence_opacity_ = std::move(fn);
  }
  // Custom bg/accent colours for one fence. `enabled` false = back to preset.
  void SetOnFenceColors(std::function<void(int, bool, const std::wstring&,
                                            const std::wstring&)> fn) {
    on_fence_colors_ = std::move(fn);
  }
  void SetOnFenceStyleAll(std::function<void(const std::wstring&)> fn) {
    on_fence_style_all_ = std::move(fn);
  }
  void SetOnFencePage(PageFn fn) { on_fence_page_card_ = std::move(fn); }
  // Caption lines (1..3) and caption visibility for one fence.
  void SetOnFenceLabels(std::function<void(int, int, bool)> fn) {
    on_fence_labels_ = std::move(fn);
  }
  // Per-fence icon grid pitch (percent), title-bar visibility, idle fade.
  void SetOnFenceScale(std::function<void(int, int)> fn) {
    on_fence_scale_ = std::move(fn);
  }
  // Sort key + direction for one fence. `by` is name/date/created/size/type/
  // manual; `desc` is ignored for manual.
  void SetOnFenceSort(std::function<void(int, const std::wstring&, bool)> fn) {
    on_fence_sort_ = std::move(fn);
  }
  // Corner radius px @96 DPI; -1 = follow the preset.
  void SetOnFenceRadius(std::function<void(int, int)> fn) {
    on_fence_radius_ = std::move(fn);
  }
  void SetOnFenceTitle(std::function<void(int)> fn) {
    on_fence_title_ = std::move(fn);
  }
  void SetOnFenceFade(std::function<void(int)> fn) {
    on_fence_fade_ = std::move(fn);
  }
  struct HotkeyRow {
    std::wstring id;
    std::wstring label;
    // Chord actually in effect at runtime (may be empty on conflict or
    // a fallback chord); preferred is the saved user chord. status is
    // "" (in effect as preferred), "fallback", or "conflict".
    std::wstring chord;
    std::wstring preferred;
    std::wstring status;
  };
  void SetHotkeyRows(const std::vector<HotkeyRow>& rows);
  // Switch 设置 page subtab: general / hotkey / rules / backup.
  void FocusSubpage(const std::wstring& sub);
  void SetOnExtToggle(std::function<void(const std::wstring&, bool)> fn) {
    on_ext_toggle_ = std::move(fn);
  }
  void SetOnExtField(std::function<void(const std::wstring&, const std::wstring&)> fn) {
    on_ext_field_ = std::move(fn);
  }
  void SetOnHotkeyCapture(std::function<void(const std::wstring&)> fn) {
    on_hotkey_capture_ = std::move(fn);
  }
  void SetOnHotkeySet(
      std::function<void(const std::wstring&, const std::wstring&)> fn) {
    on_hotkey_set_ = std::move(fn);
  }
  void SetHandlers(VoidFn on_add, IndexFn on_remove, VoidFn on_seat,
                   RenameFn on_rename, PageFn on_page, VoidFn on_org_virtual,
                   BoolFn on_dock, BoolFn on_pet, VoidFn on_edit_rules,
                   BoolFn on_autostart, VoidFn on_whitelist = {},
                   VoidFn on_page_folders = {}, VoidFn on_help = {},
                   BoolFn on_org_startup = {},
                   VoidFn on_record_cfg = {}, VoidFn on_org_preview = {});
  // Optional: recompute pins for every desktop item ("重新整理").
  void SetOnOrganizeReassign(VoidFn fn) { on_org_reassign_ = std::move(fn); }
  void SetExtraHandlers(VoidFn on_snap_save, VoidFn on_snap_manage,
                        VoidFn on_layout, VoidFn on_notes, VoidFn on_theme,
                        VoidFn on_hotkeys, VoidFn on_hotkey_help);
  // Any action id not handled above (search, shot, …).
  void SetCommandHandler(std::function<void(const std::wstring&)> on_command);
  // Show update-check/download progress beside the 检查更新 button (no
  // desktop toast / popup over the fences).
  void SetUpdateStatus(const std::wstring& text);
  // 管理员账号列表回填 / 单次操作结果提示
  void PushAdminUsers(bool ok, const std::wstring& rows_json,
                      const std::wstring& error);
  void PushAdminAction(bool ok, const std::wstring& error);

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK HostProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  bool CreateWebView();
  void DestroyWebView();
  void ResizeWebView();
  void NavigateHome();
  void NavigateFallback();
  void PushState();
  // Show() 后 flush 隐藏期间暂存的推送（C-P1-1）。
  void FlushPendingPushes();
  void OnWebMessage(const std::wstring& json);
  void DispatchAction(const std::wstring& json);
  void OnWebReady();
  std::wstring BuildStateJson() const;

  HWND hwnd_ = nullptr;
  HWND host_ = nullptr;
  void* controller_ = nullptr;
  void* webview_ = nullptr;
  bool web_ready_ = false;
  bool web_available_ = false;
  // Hide/minimize TrySuspend state (webview_guard.h); shared so the
  // async suspend completion can outlive this window object.
  std::shared_ptr<secguard::WebSuspendState> suspend_state_ =
      std::make_shared<secguard::WebSuspendState>();
  bool web_creating_ = false;
  bool push_pending_ = false;
  // 隐藏挂起期间的宿主推送暂存（C-P1-1）：只置 pending 不 Resume
  // 页面，Show() 时统一 flush。管理员应答/更新状态/主题变量同走。
  bool admin_users_pending_ = false;
  bool admin_users_ok_ = false;
  std::wstring admin_users_rows_;
  std::wstring admin_users_error_;
  std::wstring admin_users_account_;  // 应答绑账号（F2-3）
  bool admin_action_pending_ = false;
  bool admin_action_ok_ = false;
  std::wstring admin_action_error_;
  std::wstring admin_action_account_;
  bool update_status_pending_ = false;
  std::wstring update_status_text_;
  bool theme_vars_pending_ = false;
  std::unordered_map<std::string, std::string> theme_vars_;
  bool ready_handling_ = false;
  // Actions that may open MistWebDialog / MessageBox — never run inside
  // WebMessageReceived (nested WebView2 stays blank / freezes).
  std::vector<std::wstring> pending_action_jsons_;

  VoidFn on_add_;
  IndexFn on_remove_;
  VoidFn on_seat_;
  RenameFn on_rename_;
  PageFn on_page_;
  VoidFn on_org_virtual_;
  VoidFn on_org_reassign_;
  BoolFn on_dock_;
  BoolFn on_pet_;
  VoidFn on_edit_rules_;
  BoolFn on_autostart_;
  VoidFn on_whitelist_;
  VoidFn on_page_folders_;
  VoidFn on_help_;
  BoolFn on_org_startup_;
  VoidFn on_record_cfg_;
  VoidFn on_org_preview_;
  VoidFn on_snap_save_;
  VoidFn on_snap_manage_;
  VoidFn on_layout_;
  VoidFn on_notes_;
  VoidFn on_theme_;
  VoidFn on_hotkeys_;
  VoidFn on_hotkey_help_;
  VoidFn on_hide_to_tray_;
  VoidFn on_ready_;
  VoidFn on_shown_;
  std::function<void(const std::wstring&)> on_command_;
  std::function<void(const std::wstring&, bool)> on_ext_toggle_;
  std::function<void(const std::wstring&, const std::wstring&)> on_ext_field_;
  std::function<void(const std::wstring&)> on_hotkey_capture_;
  std::function<void(const std::wstring&, const std::wstring&)> on_hotkey_set_;
  std::function<void(int, const std::wstring&)> on_fence_style_;
  std::function<void(int, int)> on_fence_opacity_;
  std::function<void(int, bool, const std::wstring&, const std::wstring&)>
      on_fence_colors_;
  std::function<void(const std::wstring&)> on_fence_style_all_;
  PageFn on_fence_page_card_;
  std::function<void(int, int, bool)> on_fence_labels_;
  std::function<void(int, int)> on_fence_scale_;
  std::function<void(int, const std::wstring&, bool)> on_fence_sort_;
  std::function<void(int, int)> on_fence_radius_;
  std::function<void(int)> on_fence_title_;
  std::function<void(int)> on_fence_fade_;

  std::vector<std::wstring> fence_names_;
  std::vector<std::wstring> page_names_;
  std::vector<std::wstring> org_preview_;
  std::vector<OrgFileRow> org_files_;
  int current_page_ = 0;
  int org_pending_ = 0;
  int org_organized_ = 0;
  int org_total_ = 0;
  std::vector<HotkeyRow> hotkey_rows_;
  ExtState ext_;
  bool dock_on_ = false;
  bool pet_on_ = true;
  bool autostart_on_ = true;
  bool org_startup_on_ = false;
  int selected_ = 0;
  std::wstring focus_sub_;
  int64_t msg_token_ = 0;
  int64_t nav_token_ = 0;
  bool action_busy_ = false;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
