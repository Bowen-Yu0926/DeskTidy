#pragma once

#include "app_prefs.h"
#include "capture_overlay.h"
#include "desktop_refresh_guard.h"
#include "fence_region_overlay.h"
#include "desktop_watch.h"
#include "dock_window.h"
#include "dynamic_island.h"
#include "fence_window.h"
#include "hotkey_relay.h"
#include "lifecycle_guard.h"
#include "hotkey_store.h"
#include "layout.h"
#include "pet_window.h"
#include "pin_store.h"
#include "pinned_image.h"
#include "public_host.h"
#include "rule_store.h"
#include "search_window.h"
#include "settings_window.h"
#include "totp_widget.h"
#include "update_check.h"

#include <Windows.h>
#include <ShlObj.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class App {
 public:
  bool Init(HINSTANCE instance);
  int Run();
  void Shutdown();
  void HandleCliAction(const std::wstring& action);

  void OpenSettings();
  void OpenNotes();
  void OpenPathsInNotes(const std::vector<std::wstring>& paths);
  void RequestQuit();
  // 入口锚点（宠物+气泡簇 / 灵动岛 / 光标），验证器共用口径。
  bool EntryAnchorRect(RECT* anchor);
  void OpenSearch();
  // After 账号浮窗 hides: cancel band-settle Raise and sink fences under apps.
  void SeatAllFencesUnderApps();
  // Soft-park: SW_HIDE every fence that must not paint on this page (leaks of
  // IsWindowVisible off-page fences ghost under apps when DefView is covered).
  void HideOffPageFences();
  // Live fence state as a persistable snapshot (shared by autosave + export).
  AppState BuildAppState() const;
  void PersistLayouts();
  void SchedulePersistLayouts();
  // Idle off-screen Present for soft-parked dirty fences (snappy page switch).
  // Update public-float blocked rects + layout without rescanning the desktop.
  void ReflowPublicFloats();
  void RefreshSettingsList();
  void RefreshDesktopIcons();
  // Python fence_rules.prune_missing_virtual_items: drop pins whose path has
  // been missing past the sticky grace (45s) so save-then-rewrite keeps them.
  void PruneStickyMissingPins();
  void RefreshIconGrids();
  // Re-upload every visible layered overlay (fences/page-bar/dock/public-host).
  // Called on boot recovery timer, DWM composition change and display change.
  void RefreshOverlays();
  void AddFence();
  void AddFenceAtRect(const RECT& screen);
  void MoveDesktopItemsToFence(const std::vector<std::wstring>& paths,
                               const std::string& fence_id);
  void MoveDesktopItemsToPage(const std::vector<std::wstring>& paths,
                              int page_index);
  void RemoveFenceAt(int index);
  void RenameFenceAt(int index, const std::wstring& title);
  void SetFencePageAt(int index, int page);
  void SetPage(int page);
  void AddPage();
  void RemoveCurrentPage();
  void RenameCurrentPage();
  void CreateFenceOnPage(int page, bool switch_to_page = true);
  // Formerly auto-spawned a page-named file fence after organize; kept as a
  // no-op so call sites stay, without resurrecting dissolved fences (Fences).
  void EnsureOrganizeFencesForEmptyPages();
  void DeletePageAt(int page);
  void RenamePageAt(int page);
  void OpenLayoutEditor();
  void CycleTheme();
  void ApplyUiThemeId(const std::string& ui_theme);
  void SetFenceStyleAt(int index, const std::wstring& style_id);
  void SetAllFenceStyle(const std::wstring& style_id);
  void SetPageBarStyle(const std::wstring& style_id);
  void SetFenceOpacityPctAt(int index, int opacity_pct);
  // Custom bg/accent for one fence; `enabled` false reverts to the preset.
  void SetFenceColorsAt(int index, bool enabled, const std::wstring& bg,
                        const std::wstring& accent);
  void ApplyDockPrefs();
  void SyncPageChrome();
  void MaybeStartupUpdateCheck();
  void OnUpdateCheckDone(UpdateCheckResult* r);
  void OnUpdateInstallDone(UpdateInstallResult* r);
  void OnUpdateInstallLaunched(UpdateInstallResult* r);
  void OnUpdateProgress(int pct);
  // Shared Yes/No/Cancel offer after a soft toast click or manual check.
  void PromptAvailableUpdate(const std::wstring& latest,
                             const std::wstring& current,
                             const std::wstring& html_url);
  // quiet: no toast/dialog. reassign: recompute targets for already-pinned
  // items too (only pins whose target changed are written).
  void OrganizeVirtual(bool quiet = false, bool reassign = false);
  void OrganizeReassign();
  void OnOrganizeDone(struct OrganizeJobResult* job);
  void SetOrganizeStartup(bool on);
  void SetDockVisible(bool on);
  void SetPublicVisible(bool on);
  void SetPetVisible(bool on);
  void TogglePet();
  void SetAutostart(bool on);
  void RestoreDesktopChrome();
  void EditRules();
  // `drop` unused for seating — floats auto-pack into free desktop grid seats
  // (avoid fences), Fences-class tidy after drag-out / menu unpin.
  void UnpinPath(const std::wstring& path, const POINT* drop = nullptr);
  void UnpinPaths(const std::vector<std::wstring>& paths,
                  const POINT* drop = nullptr);
  void RetargetPin(const std::wstring& from, const std::wstring& to);
  // Explorer Cut/Delete of a Desktop item: drop pin/float immediately (do not
  // wait for the 45s sticky prune — same-name arrivals must not be stolen).
  void ForgetDeletedDesktopPath(const std::wstring& path);
  // DefView blank「新建」→ keep as float (match PublicHost New suppress).
  void MaybeSuppressDesktopShellNew(const std::wstring& path);
  // P1-13: move pins from `src` to `dst` (insert at `at`, -1 = append).
  // Returns false (no mutation) for src==dst / missing dst / portal src.
  bool TransferPins(const std::wstring& src, const std::wstring& dst,
                    const std::vector<std::wstring>& paths, int at = -1);
  void TogglePeek();
  // 验证器面板：切换显示 / 打开添加对话框。keyboard=true（热键打开）
  // 时给卡片键盘焦点 + 首行选中，上下键/Enter 可直接复制。
  void ToggleTotpWidget(bool keyboard = false);
  // 灵动岛键盘模式（热键展开 + 槽位光标）：LL 钩子据此路由方向键。
  bool IslandKeyboardModeActive() const {
    return dynamic_island_.KeyboardModeActive();
  }
  HWND IslandHwnd() const { return dynamic_island_.Hwnd(); }
  // 宠物右键菜单键盘光标：LL 钩子据此路由 Esc/方向/Tab/Enter。
  bool PetMenuOpen() const { return pet_.MenuOpen(); }
  HWND PetMenuHwnd() const { return pet_.MenuHwnd(); }
  // SSH 终端：拉起/聚焦独立进程 deskTerm.exe（主程序零终端开销）。
  void OpenSshTerminal();
  bool TotpPanelVisible() const { return totp_widget_.IsVisible(); }
  void OpenTotpAddDialog();
  // 导出全部验证器为二维码图片（每次实时拉取，含后续新增账号）。
  void ExportTotpQr(HWND owner_hint = nullptr);
  void OpenTotpAccountDialog(bool unlock_mode);
  void LogoutTotpAccount();
  std::vector<BYTE> EnsureTotpMasterKey();
  void EnsureFencesVisible();
  void ToggleFencesVisible();
  // Collapse/expand every collapsible fence on the current page (one action).
  void ToggleAllFencesCollapsed();
  void SaveLayoutSnapshot();
  void RestoreLayoutSnapshot();
  // Optional pre_scanned avoids a second ScanDesktopItems (+ vector copy) when
  // the caller already holds a fresh desktop list (RefreshDesktopIcons).
  void RebuildPublicItems(
      const std::vector<DesktopItem>* pre_scanned = nullptr);
  // Post-OLE unpin: ForceAttach + Present after the drag loop settles.
  void ScheduleRevealPublicFloats();
  void RevealPublicFloatsNow();
  void StartRegionCapture();
  void ShowHotkeys();
  void EditHotkeys();
  void CaptureHotkey(const std::wstring& key_id);
  void ApplyHotkeyChord(const std::wstring& key_id, const std::wstring& chord);
  void DispatchSettingsCommand(const std::wstring& id);
  bool PinImage(const std::wstring& path);
  bool PinClipboardImage();
  void CleanStalePinFiles();
  // True when an open pin already shows this file (case-insensitive).
  bool IsPathPinned(const std::wstring& path) const;
  // Drop pins whose window has closed (their objects stay in pins_img_).
  void PruneClosedPins();
  void RememberPinClipboardSeq();
  // Re-registers all chords; returns human-readable conflict lines (also
  // toasted here). Callers must not show a success toast afterwards when
  // the list is non-empty — it would overwrite the conflict notice.
  std::vector<std::wstring> ReregisterHotkeys();
  // P1-28: elevated hotkey helper relay. Runs only while the elevate pref
  // is on; user_requested=true (settings toggle) may retry a UAC prompt
  // the user previously cancelled, routine syncs must not re-prompt.
  void SyncHotkeyRelay(bool user_requested = false);
  void OnRelayHotkeyAction(const std::string& action);
  void PushExtensionSettings();
  void PushHotkeyState();
  // Marked when a push was requested while the settings WebView could not
  // receive it; flushed on the next SettingsWindow::Show()/OnReady.
  bool settings_ext_dirty_ = false;
  bool settings_hotkey_dirty_ = false;
  void ApplyUiLanguage();
  // 导出完整系统日志到用户选择的文件（含环境画像 + 整个 desktidy.log）。
  void ExportSystemLog(HWND owner);

  // 管理员账号管理（仅 is_admin 账号可用，服务端二次校验）
  // 管理员操作的后台状态。
  //
  // 用 shared_ptr 而非直接成员：后台线程以 detach 方式运行，若直接捕获
  // this，App 析构后线程仍在访问成员就是野指针。改成共享状态后，
  // 线程只持有 state 的强引用，App 退出时把 alive 置 false，
  // 线程即便跑完也只会写进这块独立内存，不会碰已销毁的 App。
  // 单次后台操作的结果。每次操作 new 一个，随 PostMessage 传给主线程，
  // 主线程处理完即释放。
  //
  // 之前四个操作共用一个槽位（admin_state_->result/error），连续点击时
  // 后完成的线程会覆盖前一个尚未被读取的结果——比如先点「重置密码」
  // 再点「刷新列表」，列表结果可能被迟到的密码操作错误覆盖。
  struct AdminResult {
    bool ok = false;
    WPARAM kind = 0;
    std::wstring result;
    std::wstring error;
  };

  // 仅用于标记「App 是否还活着」，与单次结果解耦。
  struct AdminAliveFlag {
    std::mutex mu;
    bool alive = true;
  };
  std::shared_ptr<AdminAliveFlag> admin_alive_ =
      std::make_shared<AdminAliveFlag>();

  // 宠物是否接管分页切换（显示头顶气泡、右侧页签栏让位）。
  // 由 prefs_.page_display_mode 决定，且要求宠物确实可见。
  // 集中成一处，避免「气泡和页签同时出现」这类判断散落各处后不一致。
  bool PetHostsPageChrome() const;
  // 灵动岛是否应显示：与宠物 Dock 严格二选一的唯一判据。所有显隐/
  // 落座/健康检查路径都走这里，避免某条恢复路径只看
  // dynamic_island_enabled 把岛重新拉出来与宠物 Dock 双显。
  bool IslandShouldShow() const;
  void ApplyPageDisplayMode();

  void AdminListUsers();
  void AdminCreateUser(const std::wstring& payload);
  void AdminResetPassword(const std::wstring& payload);
  void AdminDeleteUser(const std::wstring& payload);
  void ExportPrefs();
  void ImportPrefs();
  // 保存 prefs 并如实报错：失败记日志 + 节流 toast，绝不报成功。
  bool SavePrefsChecked();
  // 存量整理规则词边界迁移提示（AUDIT4 R6）：一次性可点击 toast，
  // 点击后确认才把 setup 改写为 *setup*，不静默改用户规则。
  void MaybePromptLegacyRuleMigration();
  // 数据目录可写探针 + 保存失败提示排水（节流 toast）。
  void CheckDataDirWritableOnce();
  void DrainSaveFailureNotice();
  void ApplyLoadedGeneralPrefs();
  void OnDesktopBlankDoubleClick();
  // Explorer / Fences: left-click blank desktop clears fence icon selection.
  void OnDesktopBlankLeftDown(LPARAM screen_pt);
  // Organized mode: blank wallpaper RMB → Desktop background menu (Paste/New).
  void OnDesktopBlankRightClick(LPARAM screen_pt);
  // Organized mode: paste clipboard files onto the real Desktop folder (floats).
  // as_link: Explorer 「粘贴快捷方式」→ land .lnk (source untouched).
  void OnDesktopPaste(bool as_link = false);
  // Fence/public Ctrl+Z or blank Undo: shell undo then re-pin remembered paths.
  void RememberPinUndo(const std::wstring& path, const std::string& fence_id);
  void RepinFromUndoStack();
  // Explorer drop onto public float chrome → Desktop folder. Returns OLE effect.
  DWORD OnDesktopDropPaths(const std::vector<std::wstring>& paths);
  // P1-6: double-click toggles stock Explorer desktop ↔ organized DeskTidy view.
  // Single source of truth for Explorer icon visibility: Shell applies the
  // toggle asynchronously, so loose floats must follow our intent, not the
  // (lagging) live window state.
  void SetIconsVisible(bool visible, bool toast);
  HWND MessageHwnd() const { return message_hwnd_; }
  // P1-28: LL-hook fallback when WM_HOTKEY is swallowed (exclusive fullscreen).
  void TryDispatchLlHotkey(UINT vk);
  void RebuildLlHotkeyVkIndex();

 private:
  static LRESULT CALLBACK TrayWndProc(HWND, UINT, WPARAM, LPARAM);
  void CreateTrayIcon();
  void RemoveTrayIcon();
  bool TryConsumeTrayOpen();
  bool SpawnFence(const FenceLayout& layout);
  void ApplyPageVisibility();
  // Tabbed fences: push each member's tab strip (sibling labels + active flag)
  // and decide which member of every group is the visible one. Call after any
  // layout change that can move a fence in/out of a group.
  void SyncFenceTabGroups();
  // User picked a tab → make that member the group's active one, hide the
  // previous one, persist.
  void ActivateFenceTab(const std::string& fence_id);
  // 「合并到标签组…」: ask which fence to group with, then put both into one
  // group (a new id when neither is grouped yet).
  void JoinFenceTabGroup(FenceWindow* fence);
  void LeaveFenceTabGroup(FenceWindow* fence);
  void ApplyChromeTheme();
  void ApplyTrayThemeIcon();
  void TrimMemory();
  void ShowTrayBalloon(const std::wstring& title, const std::wstring& text);
  COLORREF TrayAccentColor() const;
  DWORD OnPathsDropped(FenceWindow* fence,
                       const std::vector<std::wstring>& paths,
                       DWORD proposed_effect = DROPEFFECT_NONE);
  void OnPathsPasted(FenceWindow* fence, const std::vector<std::wstring>& paths,
                     bool move, bool as_link = false);
  // Shell New on a virtual fence: pin the landed Desktop path (no FO_COPY).
  void OnPathsCreated(FenceWindow* fence,
                      const std::vector<std::wstring>& paths);
  // P1-13: pin-transfer drop handler + floating hint lifecycle.
  DWORD OnPinDropped(FenceWindow* fence, const std::wstring& src_fence_id,
                     const std::vector<std::wstring>& paths, bool commit,
                     int at = -1);
  void UpdatePinDragHint(POINT cursor, const PinDragHint& hint);
  void HidePinDragHint();
  void DissolveFence(FenceWindow* fence);
  void SetWhitelistForPaths(const std::vector<std::wstring>& paths, bool add);
  // Returns OLE effect for drag sinks (COPY for virtual pin; MOVE/COPY/NONE
  // for portal imports). Paste callers may ignore the return.
  DWORD HandleIncomingPaths(FenceWindow* fence,
                            const std::vector<std::wstring>& paths, bool paste,
                            bool move, DWORD proposed_effect = DROPEFFECT_NONE);
  // pre_scanned: reuse the caller's desktop enumeration instead of
  // re-scanning (warm-cache copy) for the legacy dock fallback.
  void RebuildDockItems(const std::vector<DesktopItem>* pre_scanned = nullptr);
  void WireFence(FenceWindow* fence);
  // Non-critical boot work deferred past the first frame (autostart
  // migration/default, first-run guide, startup organize, orphan-record
  // reclaim, degraded-store toast) — same relative order as the old
  // synchronous Init tail, run from kTimerBootDeferred.
  void RunDeferredBootTasks();
  // Background enumeration for shell-notify/watch refreshes: the FS walk
  // (desktop + portals + rules reload) runs on a worker, only the apply
  // (fence/public/dock SetItems) touches the UI thread. Explicit user
  // mutations keep using synchronous RefreshDesktopIcons().
  struct DesktopScanResult {
    uint64_t token = 0;
    std::vector<DesktopItem> items;
    std::unordered_map<std::wstring, std::vector<DesktopItem>> portal_items;
    RuleMap rules;
  };
  void StartDesktopContentScan();
  void ApplyDesktopScanResult(DesktopScanResult* result);
  void AfterDesktopContentRefresh();
  // Shared refresh body. pre_items/pre_portal (moved-from when set) let
  // the background scan hand its enumeration to the UI apply; nullptr
  // scans synchronously as before.
  void RefreshDesktopIconsImpl(
      std::vector<DesktopItem>* pre_items,
      std::unordered_map<std::wstring, std::vector<DesktopItem>>* pre_portal);
  // Drop incremental-apply caches (fence set rebuilt / public cleared by
  // a path other than the refresh apply, so cached membership may no
  // longer describe what is on screen).
  void InvalidateDesktopApplyCaches();
  // heal_geometry: true after display change; false when applying a snapshot
  // (keep exact fence sizes/positions from the saved layout).
  void ReloadFencesFromState(const AppState& state, bool heal_geometry = true,
                             bool apply_dock_visibility = false);
  void HealLayoutsNow(bool toast);
  void OnDisplayTopologyMaybeChanged();
  void TogglePageLock(int page);
  // User-toggled page lock: block fence create / dissolve / move-onto.
  // Pages 0/1 stay create-friendly; page delete is gated
  // separately via hard-coded system pages.
  bool PageLockedForFences(int page) const;
  // U4: single converge action for WM_DISPLAYCHANGE (scale + reload).
  void ConvergeDisplayChange();
  void OnDisplayChangeTimerFired();
  void DispatchHotkey(const std::string& id);
  void ScheduleDesktopBandRestore();
  // Keep the settle timer alive while the Win+D transition is still flipping
  // the band state, so the fixed 3-tick budget cannot be spent mid-animation.
  void ExtendBandSettleIfTransitioning();
  // False while settings (owned modal) should keep desktop chrome still.
  bool DesktopChromeMayRestack() const;
  // True when current-page overlays are already attached + mapped (settle no-op).
  bool DesktopChromeHealthy() const;
  void StartForegroundHook();
  void StopForegroundHook();
  // Explorer desktop membership (Fences-class): SHChangeNotify + debounce,
  // not a blind PresentLayered patch after every poll tick.
  void StartDesktopShellNotify();
  void StopDesktopShellNotify();
  void ScheduleDesktopContentRefresh();
  void OnDesktopContentRefresh();
  // Worker threads (organize / notes sync) are joined with a bounded wait on
  // shutdown instead of being detached (P1 exit race).
  void ReapFinishedWorkers();
  void JoinWorkers();
  static void CALLBACK ForegroundWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG,
                                          LONG, DWORD, DWORD);
  // Win+D minimises every top-level window; watching MINIMIZESTART/END is the
  // reliable signal (there is no shell notification for "show desktop").
  static void CALLBACK MinimizeWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG, LONG,
                                        DWORD, DWORD);

  HINSTANCE instance_ = nullptr;
  HWND message_hwnd_ = nullptr;
  HWINEVENTHOOK fg_hook_ = nullptr;
  HWINEVENTHOOK min_hook_ = nullptr;
  std::vector<std::thread> workers_;
  // Shutdown 幂等闩（AUDIT4 P0）：WM_ENDSESSION 内 Shutdown 后 main
  // 还会再调一次，第二次必须直接返回，绝不能把已清空的 fences
  // 持久化覆盖好布局与 .bak。
  lifeguard::ShutdownOnce shutdown_once_;
  int band_restore_left_ = 0;
  bool band_restore_force_ = false;
  ULONGLONG win_d_restore_deadline_ms_ = 0;
  bool IsWinDRestoring() const {
    return win_d_restore_deadline_ms_ != 0 && GetTickCount64() < win_d_restore_deadline_ms_;
  }
  // Start of the current Win+D settle burst; 0 = no burst in flight. Used to
  // bound ExtendBandSettleIfTransitioning so a flapping probe cannot spin.
  ULONGLONG band_settle_started_ms_ = 0;
  // Hybrid-GPU (Optimus/AMD switchable) overlay re-upload budget: re-Present
  // visible layered windows a few times after boot so a lost initial blit
  // recovers without a desktop click.
  int overlay_refresh_left_ = 0;
  int reveal_public_left_ = 0;
  // Throttle for RefreshOverlays: min gap between full ULW sweeps (ms). Guards
  // against WM_DWMCOMPOSITIONCHANGED storms (driver flap reconnects DWM rapidly).
  ULONGLONG last_overlay_refresh_ = 0;
  // Manual paste/drop already refreshed; suppress the trailing SHChangeNotify
  // debounced refresh so a single copy doesn't rescan the grid 2-3 times.
  ULONGLONG last_manual_refresh_ = 0;
  // Last known Win+D / Show Desktop band (DefView TOPMOST). Re-seat only on
  // transition — Rainmeter CheckDesktopState, not every settle tick.
  bool show_desktop_seated_ = false;
  // Tick until which ScheduleDesktopBandRestore is ignored (modal dismiss).
  ULONGLONG suppress_band_restore_until_ = 0;
  std::vector<std::unique_ptr<FenceWindow>> fences_;
  SettingsWindow settings_;
  SearchWindow search_;
  DockWindow dock_;
  DynamicIsland dynamic_island_;
  TotpWidget totp_widget_;
  bool totp_export_in_progress_ = false;  // 导出全流程防重入
  PetWindow pet_;
  PublicHost public_host_;
  CaptureOverlay capture_;
  FenceRegionOverlay fence_region_;
  std::vector<std::unique_ptr<PinnedImage>> pins_img_;
  // Newest-first paths for show_screenshot walk (Python recent stack).
  std::vector<std::wstring> recent_shots_;
  size_t recent_shot_i_ = 0;
  // Snipaste/PixPin: F2 only re-reads clipboard when its sequence changes;
  // otherwise cycle recent_shots_ so the same bitmap is not pinned again.
  DWORD last_pin_clipboard_seq_ = 0;
  // Clipboard sequence right after our region capture (path already on disk).
  DWORD last_capture_clipboard_seq_ = 0;
  PinMap pins_;
  FloatPlacementMap float_placements_;
  // Bumped on every interactive pin mutate; organize workers snapshot this so
  // OnOrganizeDone can drop stale results instead of clobbering a fresh drop.
  unsigned long long pins_epoch_ = 0;
  void BumpPinsEpoch() { ++pins_epoch_; }
  // TTL stack: recycle/unpin-from-delete → Ctrl+Z re-pins after shell Undo.
  struct PinUndoEntry {
    std::wstring path;
    std::string fence_id;
    ULONGLONG tick = 0;
  };
  std::vector<PinUndoEntry> pin_undo_;
  std::unordered_map<std::wstring, ULONGLONG> pin_missing_since_;
  ULONGLONG pin_prune_last_ms_ = 0;
  RuleMap rules_;
  std::vector<HotkeyDef> hotkeys_;
  std::vector<HotkeyDef> live_hotkeys_;
  bool capturing_hotkey_ = false;
  // Fast LL-hook filter: only bound VKs pay GetAsyncKeyState + scan cost.
  bool ll_hotkey_vk_[256] = {};
  HotkeyRelay hotkey_relay_;
  DesktopWatch desktop_watch_;
  ULONG shell_notify_id_ = 0;
  PIDLIST_ABSOLUTE shell_notify_pidls_[2]{};
  int shell_notify_pidl_count_ = 0;
  AppPrefs prefs_;
  // Last dock membership — skip SetItems/icon reload when unchanged.
  std::vector<DesktopItem> last_dock_items_;
  // Background desktop-scan coalescing (one in flight + one queued rerun;
  // a synchronous RefreshDesktopIcons invalidates the in-flight result).
  desktop_refresh::ScanCoalescer desktop_scan_coalescer_;
  // Start of the current shell-notify debounce burst (max-wait cap).
  ULONGLONG desktop_refresh_first_pending_ms_ = 0;
  bool boot_deferred_done_ = false;
  // Incremental fence apply: last membership pushed to each fence (by id,
  // guarded by object identity + icon size/DPI/sort/pin-order/portal key).
  // A refresh whose computed membership is identical skips SetItems —
  // the fence's own early-out still paid all_items_ + snapshot copies.
  struct FenceApplyCacheEntry {
    const FenceWindow* fence_ptr = nullptr;
    int icon_px = 0;
    int dpi = 0;
    uint64_t pin_order_hash = 0;
    std::string sort_by;
    bool sort_desc = false;
    std::wstring portal_key;
    std::vector<DesktopItem> items;
  };
  std::unordered_map<std::string, FenceApplyCacheEntry> fence_apply_cache_;
  // Incremental public-float apply: last list/blocked-rects/fingerprint
  // pushed to public_host_; identical recomputes skip the three setters
  // + SetItems rebuild.
  std::vector<DesktopItem> last_public_items_;
  std::vector<RECT> last_public_blocked_;
  uint64_t last_public_fp_ = 0;
  bool public_apply_cache_valid_ = false;
  std::string display_fp_;
  // Throttle the 2s watch-tick fingerprint recompute (EnumDisplayMonitors +
  // per-monitor CreateDCW/GetDeviceCaps) — WM_DISPLAYCHANGE already converges
  // real changes; this is only the slow backup.
  ULONGLONG display_check_last_ms_ = 0;
  int app_dpi_ = 96;
  std::vector<std::wstring> page_names_;
  // U7: per-page lock flags (index = page id). Consulted for fence create/move/
  // delete gating. Loaded from AppState.
  std::vector<bool> page_locked_;
  int current_page_ = 0;
  bool dock_visible_ = true;
  bool pet_visible_ = true;
  bool session_locked_ = false;
  // Float host visible while Explorer icons are hidden; cross-page sharing
  // still follows prefs_.enable_public_desktop inside RebuildPublicItems.
  bool public_visible_ = false;
  // Intended Explorer-icon visibility. Shell applies toggles asynchronously,
  // so AreDesktopIconsVisible() can lag and must not drive float visibility.
  bool icons_visible_intent_ = true;
  bool peek_active_ = false;
  bool fences_hidden_ = false;
  NOTIFYICONDATAW nid_{};
  bool tray_added_ = false;
  UINT_PTR restore_timer_ = 0;
  // Adaptive keepalive: 4s on desktop / unhealthy, ~10s under apps FG (quiet).
  UINT restore_tick_ms_ = 4000;
  UINT_PTR pet_timer_ = 0;
  UINT pet_tick_ms_ = 200;
  UINT_PTR watch_timer_ = 0;
  // Adaptive folder/chrome poll: 2s on desktop, ~8s under apps FG.
  UINT watch_tick_ms_ = 2000;
  UINT_PTR update_timer_ = 0;
  int update_progress_last_pct_ = -1;
  UINT_PTR display_change_timer_ = 0;
  // 0 idle; 1 add (single converge); 2 remove stage1; 3 remove stage2.
  int display_change_stage_ = 0;
  // Primary work area captured alongside display_fp_ (U4 scale reference).
  RECT display_work_{};
  DWORD last_tray_open_tick_ = 0;
  // Debounce / post-capture suppression per action id (GetTickCount64 ms).
  std::unordered_map<std::string, ULONGLONG> hotkey_last_fire_;
  std::unordered_map<std::string, ULONGLONG> hotkey_suppress_until_;
};
