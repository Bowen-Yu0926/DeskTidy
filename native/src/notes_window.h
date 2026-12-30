#pragma once

#include "notes_cloud_sync.h"
#include "notes_library.h"
#include "notes_webview.h"
#include "ole_drag.h"
#include "paths_util.h"

#include <Windows.h>
#include <CommCtrl.h>

#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

struct VaultHttpNote;

class NotesWindow {
 public:
  ~NotesWindow();
  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  // Maximize, raise, and focus (matches Python DeskNote.present).
  void Present();
  // Open the window and load the given files (first replaces the current tab,
  // the rest open as new tabs). Empty list behaves like Show().
  void OpenPaths(const std::vector<std::wstring>& paths);
  // Apply UI theme palette (content/card/text) — same ids as settings ui_theme.
  void ApplyUiTheme(const std::string& ui_theme);
  // When true, WM_CLOSE destroys the window and posts quit (standalone DeskNote).
  void SetQuitOnClose(bool quit) { quit_on_close_ = quit; }
  // 提权交接进程只负责落盘，随后退出；禁止退出前自动保存以免覆盖目标。
  void SetElevatedSaveOnly(bool value) { in_elevated_save_ = value; }
  HWND Hwnd() const { return hwnd_; }
  // Global shortcuts (work even when focus is not on the editor).
  bool TranslateAccel(MSG* msg) const;
  // IsDialogMessage with an editor guard (AUDIT5 A4): sidebar/font/tab
  // controls carry WS_TABSTOP so Tab navigation works, but Tab/Enter/
  // Esc/arrows typed into the editor surface (RichEdit or any WebView)
  // must never be reinterpreted as dialog navigation.
  bool HandleDialogKey(MSG* msg);
  bool IsOpen() const;
  // Prompt (save/discard/cancel) for any unsaved edits across tabs.
  // Returns false if the caller should abort the close/exit.
  bool ConfirmCloseAll();
  // Logoff/shutdown (WM_ENDSESSION): synchronously save the dirty note
  // (if any) + tab session + view settings, without prompts. The
  // process may be killed right after, so nothing here may defer.
  void SaveForEndSession();

 private:
  // RAII guard for PDF export: forces the preview WebView to the light
  // theme for printing (dark preview printed dark-on-dark / wasted ink)
  // and restores the previous theme on every exit path, re-pushing the
  // visible preview so it repaints in the restored theme. Defined in
  // notes_window.cpp next to ExportPdf.
  struct PdfExportThemeGuard {
    explicit PdfExportThemeGuard(NotesWindow& owner);
    ~PdfExportThemeGuard();
    PdfExportThemeGuard(const PdfExportThemeGuard&) = delete;
    PdfExportThemeGuard& operator=(const PdfExportThemeGuard&) = delete;
    NotesWindow& owner_;
    std::wstring saved_theme_;
  };

  struct TabState {
    bool wysiwyg = false;
    bool source_view = false;  // Markdown page shown in source view.
    bool wrap = true;  // Per-tab word wrap (Python page.wrap).
    LONG caret = 0;
    int first_visible_line = 0;  // Restore scroll on tab switch.
    // First ATX heading text when non-empty → tab chip label (Typora-like).
    // Local body-only notes keep this empty (label falls back to filename);
    // it must never hold a display-only fallback that Compose would write
    // back into the document as a forced "# filename" (AUDIT2/3).
    std::wstring title_hint;
    // online:// 页签的归属复合键 api_base|account（F2-10，旧格式
    // 仅 account 兼容读）：持久化进 notes_tabs.json，恢复时仅同
    // 主机同账号才打开；空 = 无归属，不在任何账号下自动恢复。
    // 本地页签恒为空。
    std::wstring online_owner;
    long long deferred_since = 0;  // online 延期起始 unix 秒（F2-10）
    // ATX level of the document's leading heading (1-6); preserved on save
    // so a "## Title" note is not downgraded to H1. Reset to 1 when the
    // title is cleared (a newly typed title is a fresh H1).
    int title_level = 1;
    // Cross-tab replace-all baseline (AUDIT2 P0-4): fingerprint of the file
    // as last opened / saved by us. Before replace-all writes a non-current
    // tab straight to disk it re-hashes the file; a mismatch means the file
    // changed outside DeskNote since we last saw it, so that tab is skipped
    // instead of silently overwriting the external edit. attempted guards
    // the one-time capture in EnsureTabStates (no repeated stat/read for
    // tabs whose file is missing or not a note file).
    std::wstring disk_baseline_tab_path;
    std::wstring disk_baseline_path_key;
    unsigned long long disk_baseline_size = 0;
    unsigned long long disk_baseline_mtime = 0;
    unsigned long long disk_baseline_hash = 0;
    bool disk_baseline_valid = false;
    bool disk_baseline_attempted = false;
  };

  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK EditProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK TitleEditProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK TabsProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK SidebarProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK StatusProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK GutterProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK OutlineProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Load();
  // Re-read current path from disk (prompts if dirty).
  void ReloadFromDisk();
  void PromptGotoLine();
  // authoritative_pull: Toast getMarkdown before write (close / Ctrl+S).
  // push_cloud: also VaultHttpUpdateNote for sync-attributed files.
  // Tab switches pass false so switching never blocks on the network.
  void Save(bool authoritative_pull = false, bool push_cloud = true,
            bool silent = false);
  // 离开当前文档前的统一保存守卫：尝试权威保存，失败时弹窗挽留，
  // 仅用户显式确认丢弃时返回 true 并清 dirty_，否则返回 false 中止离开。
  bool FlushDirtyBeforeLeave();
  // Non-blocking Save for interactive Ctrl+S / menu Save: when the WYSIWYG
  // editor must be queried first, the write happens asynchronously when
  // Toast answers (no Sleep-poll wait on the UI thread). Falls back to the
  // synchronous Save() when no pull is needed.
  void SaveAsync(bool authoritative_pull = true, bool push_cloud = true);
  void SaveAs();
  // Notepad++ 式：打开系统 hosts（保存时遇 ACL 走提权）。
  void OpenHostsFile();
  // Leave preview/WYSIWYG and show the plain editor (Python Ctrl+E).
  void ShowEditMode();
  // Full-width Markdown preview (Python Ctrl+Shift+V / right strip).
  void ShowPreviewMode();
  void ToggleMdViewMode();
  // Force .md onto Toast WYSIWYG (single edit surface).
  void EnsureMarkdownEditor(bool force_reload = false);
  void UpdateModeStrip();
  void RenameSidebarSelected();
  // Commit inline / modal rename: stem only; keeps original suffix.
  // quiet: no MistAlert (auto title→filename sync while typing).
  bool ApplySidebarRename(const std::wstring& path,
                          const std::wstring& new_stem, bool quiet = false);
  void DeleteSidebarSelected();
  // Paths in the library multi-select (Ctrl+click); empty → fall back to focus item.
  std::vector<std::wstring> SidebarSelectedPaths() const;
  bool SidebarPathInMulti(const std::wstring& path) const;
  void SidebarClearMultiSelect();
  // Ctrl toggles; Shift ranges from anchor; plain click replaces selection.
  void SidebarApplyClickSelect(HTREEITEM item, bool ctrl, bool shift);
  std::wstring SidebarPathFromItem(HTREEITEM item) const;
  // Access-denied save → UAC relaunch handoff. Returns true when handed off.
  bool OfferElevatedSave(const std::wstring& path, const std::wstring& text);
  void BuildAccelerators();
  bool PathLooksMarkdown() const;
  // Plain-text save path（.md/.txt/代码/hosts 等；.rtf 仍走 RTF）。
  bool PathLooksTextish() const;
  // Wrap current selection with markdown markers (**.md / .markdown).
  void WrapSelectionMarkdown(const wchar_t* left, const wchar_t* right);
  // Leave preview so Format/insert menu actions hit the visible source editor.
  void EnsureSourceEditForFormat();
  // Markdown + WYSIWYG + page in source view (single doc, two views).
  bool MarkdownSourceActive() const;
  // Caret's 0-based line in the page's source view (-1 when inactive).
  int SourceViewCurrentLine();
  // Switch the Markdown page between visual (WYSIWYG) and source view.
  void SetMarkdownSourceView(bool on);
  void ApplyBold();
  void ApplyItalic();
  void ApplyUnderline();
  void InsertMdLink();
  void InsertMdCodeFence();
  void InsertMdHeading(int level);
  // File picker → assets/ + markdown image snippet (Python insert image).
  void InsertImageFromFile();
  // Copy image path into note assets/; returns false on failure.
  bool InsertImageFile(const std::wstring& src_path);
  void RefreshCurrentTabLabel();
  // Pull first Markdown heading into tab_states_[current].title_hint + repaint.
  void SyncCurrentTabTitleHint();
  void ToggleAlwaysOnTop();
  void ToggleSyncScroll();
  void OpenLibrary();
  void SearchLibrary();
  // Jump caret to 0-based line (P1-19 search hit).
  void GotoLine(int line0);
  void PreviewMarkdown();
  void ExportMarkdown(const std::wstring& target_path = L"");
  void ExportHtml(const std::wstring& target_path = L"");
  void ExportPdf(const std::wstring& target_path = L"");
  void ExportWord(const std::wstring& target_path = L"");
  bool ExportNoteWithAssets(const std::wstring& target_path,
                            const std::wstring& default_ext = L"docx");
  void FindAgain(bool down);
  void ToggleOutline();
  void RebuildOutline();
  void JumpToOutline();
  // Outline as a floating overlay panel (not a resident rail): headings of
  // the current document, click/Enter jumps, Esc or re-toggle closes.
  void ShowOutlineOverlay();
  void HideOutlineOverlay();
  void ToggleFocus();
  void ToggleTypewriter();
  void CenterCaret();
  void LayoutClient();
  void ExportWithPandoc();
  void OpenWithShell();
  void PasteHtmlAsMarkdown();
  // Image → assets, or HTML → Markdown (md only); false = use default paste.
  bool SmartPaste();
  void PersistViewSettings();
  // Debounced PersistViewSettings for high-frequency changes (Ctrl+wheel zoom).
  void SchedulePersistViewSettings();
  void LoadViewSettings();
  void ApplyViewMenuChecks();
  // Gray out Markdown-only commands when the active file is not .md.
  void SyncMdMenuState();
  // 未登录时在线功能入口不显示（非置灰）：文件菜单动态增删云文档/恢复/
  // 转在线三项（未登录换成一项「登录云账号…」），并同步侧栏 ↻ 显隐、
  // 标签云标与状态栏。登录态变化的每个入口都调这里收口。
  void RefreshAccountChrome();
  // 启动未登录时被延期的 online:// 页签：登录后插回原位置（不抢焦点）。
  void RestoreDeferredOnlineTabs();
  // 延期页签过期（30 天）/上限（24）清理（F2-10）。
  void PruneDeferredOnlineTabs();
  // 被动登出/换号/本地登出关在线页签前：当前页 dirty 正文另存本地
  // 恢复副本并 toast 明示（B-P1-8），绝不静默丢弃。old_account 为
  // 关闭前归属账号（规范化）。返回是否救回了一份。
  bool RescueDirtyOnlineTab(const std::wstring& old_account);
  void SetSaveEncoding(TextFileEncoding enc);
  void CopyPathToClipboard(const std::wstring& path);
  void ToggleToast();
  void ToggleWysiwyg();
  // Mirror the WYSIWYG body into RichEdit staging. Returns false when the
  // page pull timed out/failed while there were unsaved edits: staging may
  // then be older than the page, so save/export callers must abort rather
  // than write the stale copy and mark the note saved (AUDIT2/3).
  bool SyncFromWysiwyg();
  // A save pull timed out: keep dirty_, tell the user (throttled toast +
  // status), and re-arm autosave so it retries instead of dropping input.
  void ReportPullSaveFailure();
  // Shared tail of Save()/SaveAsync(): write the file from the current
  // RichEdit text (the WYSIWYG body has already been mirrored there).
  // intentional_empty: the save pull proved the user cleared title+body
  // (content-ready, token-checked pull, dirty) — write the empty document
  // instead of letting the empty-seed guard refuse the clear.
  void SaveWithToastBody(bool authoritative_pull, bool push_cloud,
                         bool intentional_empty = false,
                         bool silent = false);
  // Notepad++-style focus forwarding: restore keyboard focus and caret to the
  // active editor (WebView2 ProseMirror or RichEdit) on window activation,
  // tab switch, or initial content ready.
  void FocusActiveEditor(bool force = false);
  void SetFontSize(int pt);
  void SetFontFace(const std::wstring& face);
  void EnsureFontControls();
  void SyncFontControls();
  void PushEditorFontToWeb();
  void InsertTemplate();
  void ShowFind(bool replace);
  void OpenFileDialog();
  void OpenNotesFolder();
  void ShowHelp();
  void ToggleSidebar();
  void RebuildSidebar();
  // Scan the local notes library for images under each note folder's assets/
  // that no note body references, and move them to the Recycle Bin. Excludes
  // the 云笔记 tree entirely: an online-only note has no local .md to scan,
  // so its images would look orphaned and be deleted while still in use.
  void CleanOrphanNoteAssets();
  // Drag-to-reorder in the library tree (WM_NOTIFY TVN_BEGINDRAG).
  void StartSidebarDrag(HTREEITEM item);
  void MoveSidebarItem(HTREEITEM drag_item, HTREEITEM target_item, bool after);
  void ApplySidebarDrop();
  void EndSidebarDrag();
  void PersistSidebarOrder();
  void LoadSidebarOrder();
  // Drop matching file rows from the tree without a full library rescan.
  void SidebarRemovePaths(const std::vector<std::wstring>& paths);
  // Insert or refresh one file row under「全部笔记」(no Heal / full walk).
  void SidebarUpsertFile(const std::wstring& path);
  void HandleSidebarContextMenu(const POINT& pt);
  void OpenSelectedSidebarItem();
  std::wstring SidebarSelectedPath();
  // P1-22: inline library search / new / pin.
  void RunSidebarSearch();
  void OpenSidebarResult(int index);
  // Select + scroll the sidebar tree to match the active tab path.
  void HighlightSidebarPath(const std::wstring& path);
  void TogglePinPath(const std::wstring& path);
  bool PathIsPinned(const std::wstring& path) const;
  // Tab lock: locked tabs cannot be deleted; 账号库 is always locked.
  void ToggleLockPath(const std::wstring& path);
  bool PathIsLocked(const std::wstring& path) const;
  // Keep pinned open tabs on the left (Python pin-to-front).
  void ApplyPinnedTabOrder();
  static std::wstring NormalizePathKey(const std::wstring& path);
  // toast_echo=true: call from Toast `dirty`/`changed` callbacks — these can
  // be debounced echoes of a Save and are swallowed for ignore_dirty_until_.
  // Real user edits (EN_CHANGE, title field, menu actions) pass false so
  // typing within 600ms of a Save is never dropped.
  void MarkDirty(bool toast_echo = false);
  void RefreshTitle();
  void ApplyChrome();
  void ApplyEditorFont();
  void ApplyUiFonts();
  // Returns true if a match was selected. Updates status_out when non-null.
  bool RunFindOnce(bool down, bool wrap, bool match_case, bool whole,
                   std::wstring* status_out, bool sync_wysiwyg = true);
  bool RunReplaceOnce(bool match_case, bool whole, bool wrap,
                      std::wstring* status_out);
  int RunReplaceAll(bool match_case, bool whole);
  // RichEdit CP-aligned plain text (\r line ends) for find/gutter ops.
  std::wstring EditTextCpAligned() const;
  std::wstring CurrentPlainText() const;
  void EnsureGutter();
  void LayoutGutter(int left, int top, int height);
  void RefreshGutter();
  void ToggleBookmarkAtCaret();
  void GotoBookmark(bool next);
  void DuplicateCurrentLine();
  void MoveCurrentLine(int delta);
  void NewTab();
  // Template picker (新建): every new-note entry opens it first; cancel
  // creates nothing. Returns the chosen template id or "" on cancel.
  std::wstring PickNewNoteTemplate();
  // Create a local note from a template id (blank/word/excel/ppt/markdown/
  // text/csv/rtf/todo/journal) as a real file of that type. Filename =
  // 模板名-日期, auto-numbered; Office formats open externally.
  bool NewTabFromTemplate(const std::wstring& template_id);
  void ShowNewNoteMenu(POINT screen_pt);
  // Ctrl+W / 菜单：仅关闭页签（与帮助一致），文件保留。删除走明确入口
  // （页签右键 / 侧栏删除 / 菜单「删除文件并关闭」）且需确认。
  void CloseTab();
  void DeleteCurrentTabFile();
  // 页签 × / 中键 / 双击：仅关页签，文件保留；未保存内容静默写入。
  void CloseTabAt(int index);
  void CloseTabOnly();
  // 关闭页签后，若没有其他页签还在同一目录，就解除 WebView2 的 note.assets
  // 目录映射——否则该目录的文件会被一直占用，Explorer 里无法改名/删除。
  void ReleaseFolderMappingIfUnused(const std::wstring& closed_path);
  void CloseTabOnlyAt(int index);
  // Make room when tab_paths_.size() >= 12 by silently closing one tab
  // (preferring the oldest non-active, unpinned tab) without deleting files.
  void EvictOneTabForLimit();
  // 删文件并移除页签；ask_confirm 为 false 时跳过弹窗（调用方已确认）。
  void DeleteAndCloseTabAt(int index, bool ask_confirm);
  // 账号库.md — fixed system tab (cannot close / delete / rename / unlock).
  bool IsLockedAccountsTab(int index) const;
  void NotifyAccountsTabLocked();
  void NotifyTabDeleteLocked();
  void CloseOtherTabs(int keep_index);
  void CloseTabsToTheRight(int index);
  void InsertMdStrike();
  void InsertMdBullet();
  void InsertMdQuote();
  void InsertMdHorizontalRule();
  void InsertDateTime();
  // Enter in a Markdown list: continue marker, or exit empty item.
  bool TryContinueMarkdownList();
  // Shift+Enter: soft break at caret; next line keeps the same column.
  void InsertSoftLineBreak();
  // Typora-class: rename file to match document title.
  bool SyncFilenameToTitle();
  void ScheduleSyncFilenameToTitle();
  void HandleEditContextMenu(POINT screen_pt);
  void HandleWysiwygContextMenu(POINT pt, bool has_sel);
  void HandleTabContextMenu(int index, POINT screen_pt);
  // Prompt rename for open tab (right-click or double-click on chip body).
  void RenameTabAt(int index);
  void ReorderTab(int from, int to);
  // Replace in current tab; when all_tabs, walk every open tab (P2-26).
  int RunReplaceAllTabs(bool match_case, bool whole);
  std::wstring MakeNewNotePath();
  // Notepad++: never zero tabs — seed 未命名.md and clear title/editor state.
  bool SeedBlankDraftTab();
  // After SeedBlankDraftTab: chrome/tree only — no Load + full Heal rescan.
  void ActivateSeededBlankDraft(const std::wstring& removed_path);
  // Load active tab + rebuild chips; optionally rescan the file tree.
  void SyncTabsAndSidebar(bool reload_editor, bool rebuild_tree = true);
  // untitled* → 未命名* on disk + retarget tabs/sidebar/chrome labels.
  bool HealRetargetPath(std::wstring* path_inout);
  // Scan library (+ legacy 文档\DeskTidy\notes) and rename leftover untitled*.
  void HealUntitledDraftsOnDisk();
  void SwitchToTab(int index, bool save_current);
  void RebuildTabControl();
  void RelayoutTabChips();
  void PaintTabBar(HDC hdc);
  // out_zone: 0=body 1=pin 2=close 3=new(+); returns tab index or -1.
  int HitTestTabBar(POINT client, int* out_zone) const;
  void PersistTabs();
  // Coalesce rapid SwitchToTab disk writes (Notepad++ / VS Code style).
  void SchedulePersistTabs();
  void LoadTabSession();
  // Same stem as window title / tab chip (title_hint → H1 → localized filename).
  // disk_peek: read first heading from disk when the path is not an open tab.
  std::wstring NoteDisplayName(const std::wstring& path,
                               bool disk_peek = false) const;
  std::wstring TabLabel(const std::wstring& path) const;
  // Repaint one tree row when the active note's title_hint changes.
  void RefreshSidebarLabelForPath(const std::wstring& path);
  void AdoptPath(const std::wstring& path);
  // Activate existing tab or open in a new tab (Python _activate_or_open_path).
  void OpenOrActivatePath(const std::wstring& path);
  // untitled.md / Untitled-1.md → 未命名.md on disk (UI + Explorer same name).
  bool HealEnglishUntitledPath(std::wstring* path_inout);
  // Update path_ / tabs / pins / sidebar slots after a disk rename.
  void RetargetNotePath(const std::wstring& old_path,
                        const std::wstring& new_path);
  // Heal English untitled then explorer /select (toast on success).
  void RevealPathInExplorer(std::wstring path);
  // Explorer-style drop: images → insert; openable notes → OpenPaths.
  void HandleDroppedPaths(const std::vector<std::wstring>& paths);
  void EnsureDropTarget();
  void RegisterDropOnHwnd(HWND hwnd);
  void RegisterDropOnSubtree(HWND root);
  void RevokeDropOnSubtree(HWND root);
  // Markdown live preview (M1) + PDF export (M3) + image paste (M2).
  void TogglePreview();
  void UpdatePreview();
  void SchedulePreviewRefresh();
  void SyncEditToPreview();
  void SyncPreviewToEdit(double ratio);
  double EditScrollRatio();
  void SetEditScrollRatio(double ratio);
  bool PasteImageToMarkdown();
  std::wstring NoteBaseDir() const;
  void EnsureTabStates();
  void ApplyWysiwygVisibility();
  // Typora-class native title (instant; not waiting on WebView2).
  void EnsureTitleEdit();
  void RaiseTitleEdit();
  void ApplyTitleFont();
  int TitleChromeHeight() const;
  std::wstring NativeTitleText() const;
  void SetNativeTitleText(const std::wstring& title);
  void ApplyNativeTitleFromMarkdown(const std::wstring& md);
  // Join native title + body (RichEdit staging or Toast cache body).
  std::wstring ComposeMarkdownWithNativeTitle(
      const std::wstring& body_or_full) const;
  void PushNativeTitleToWeb();
  void ToggleWordWrap();
  void ApplyWordWrap();
  void UpdateStatusBar();
  int TabIndexFromPoint(POINT client) const;

  HWND hwnd_ = nullptr;
  HWND tabs_ = nullptr;
  HWND edit_ = nullptr;
  HWND title_edit_ = nullptr;  // WYSIWYG native title (above body)
  HWND gutter_ = nullptr;
  HWND outline_list_ = nullptr;
  HWND outline_strip_ = nullptr;  // Collapse handle (Python CollapsibleMdPane).
  HWND outline_overlay_ = nullptr;  // floating outline panel (ListBox)
  std::vector<int> outline_lines_;  // line index per overlay row
  HWND sidebar_ = nullptr;
  HWND sidebar_search_ = nullptr;
  HWND sidebar_new_ = nullptr;
  HWND sidebar_refresh_ = nullptr;
  HWND sidebar_account_ = nullptr;  // bottom strip: "登录/注册" or username
  HWND account_tooltip_ = nullptr;  // 账号条全文 tooltip（长账号截断时）
  std::wstring account_tooltip_text_;
  void OpenOnlineNotes(bool create_new);
  void EnsureLibraryRail();
  // refresh_online: hit network for cloud list (refresh / login / CRUD).
  // Otherwise reuse library_online_cache_ so tab switches stay snappy.
  void PushLibraryRailState(bool refresh_online = false);
  // Coalesced rail push for bursts (batch tab close): one full push after
  // the burst settles instead of one per closed tab on the UI thread.
  void ScheduleLibraryRailPush();
  // Async cloud list fetch (worker → WM_APP+85): a dead server (15s×3
  // attempts + backoff) must never freeze typing on the UI thread.
  void EnsureLibraryListFetch();
  void UpdateLibraryRailActiveOnly();
  void DismissLibraryMenu();
  void HandleLibraryRailAction(const std::wstring& json);
  // JSON queued from library WebView; run off WebMessageReceived (Mist freezes).
  std::deque<std::wstring> pending_library_actions_;
  void OpenOnlineNoteInEditor(int note_id);
  void NewOnlineNoteInEditor();
  void EnsureLibraryCloudLogin();
  // Returns true if logged in after the dialog closes.
  bool ShowAccountLoginDialog();
  void ConvertPathToCloud(const std::wstring& path);
  void ConvertPathToLocal(const std::wstring& path, int note_id);
  void RenameOnlineNote(int note_id, const std::wstring& fallback_title);
  void DeleteOnlineNote(int note_id, const std::wstring& fallback_title,
                        bool confirm = true);
  void SyncRefreshFromCloud();
  bool PathIsCloudSynced(const std::wstring& path) const;
  void LoadAndSweepCloudSync();
  // Fire-and-forget VaultHttpUpdateNote (local save already done). A failed
  // upload is re-queued and retried; the user is told when it fails.
  // account_override 非空时按该账号隔离入队（未登录/异账号编辑已同步
  // 本地文件：正文只会在链接账号重新登录后上传，绝不串号）。
  // base_override 非空时用作冲突基线（保存前磁盘原文的指纹）。
  void QueueCloudNotePush(int note_id, std::wstring title, std::wstring body,
                          const std::wstring& account_override = {},
                          const std::wstring& base_override = {});
  // Start the process-wide push worker if it isn't running yet. Shared by the
  // enqueue path and startup recovery (recover re-arms it after loading any
  // bodies that were queued but unsent when the previous run exited).
  void EnsureCloudPushWorker();
  // Patch a single rail row's title in place (avoids full rail rebuild on
  // title-edit debounce). See UpdateLibraryRailActiveOnly for the pattern.
  void UpdateLibraryRailTitleOnly(const std::wstring& path);
  HWND sidebar_results_ = nullptr;
  HWND status_ = nullptr;
  HWND mode_strip_ = nullptr;  // Top-right 预览/编辑 toggle chip.
  HWND font_face_combo_ = nullptr;  // 微软雅黑 / 宋体
  HWND font_size_combo_ = nullptr;
  HWND font_smaller_btn_ = nullptr;  // A− beside size
  HWND font_bigger_btn_ = nullptr;   // A+
  HMENU menu_ = nullptr;
  HMENU file_menu_ = nullptr;  // 文件子菜单（RefreshAccountChrome 增删项）
  bool file_menu_online_shown_ = true;   // 建菜单时三项在线入口都在
  bool file_menu_login_shown_ = false;   // 未登录时插入的「登录云账号…」
  bool account_chrome_init_ = false;
  bool account_chrome_logged_in_ = false;
  // 启动未登录时不恢复的 online:// 页签（原位置 + 页签状态）。它们不进
  // tab_paths_，但 PersistTabs 会并回持久化会话，登录后 Restore 插回，
  // 全程不覆盖/丢失原会话。pinned/locked 列表里的 online 路径不动。
  struct DeferredOnlineTab {
    std::wstring path;
    TabState state;
    size_t index = 0;
    std::wstring owner;  // api_base|account 复合归属键（F2-10）
    long long deferred_since = 0;  // 首次延期 unix 秒，过期清理用
  };
  std::vector<DeferredOnlineTab> deferred_online_tabs_;
  HFONT font_ = nullptr;
  HFONT ui_font_ = nullptr;       // Segoe UI — chrome
  HFONT ui_font_bold_ = nullptr;  // active tab / emphasis
  HFONT title_font_ = nullptr;    // large title field (DPI-aware)
  HBRUSH bg_brush_ = nullptr;
  HBRUSH card_brush_ = nullptr;
  // Clean white stage + cool gray rail（写作产品分区，不要暖色）。
  COLORREF content_bg_ = RGB(255, 255, 255);   // editor / window
  COLORREF card_bg_ = RGB(255, 255, 255);
  COLORREF rail_bg_ = RGB(245, 246, 248);      // left library rail
  COLORREF text_color_ = RGB(32, 36, 42);
  COLORREF muted_color_ = RGB(120, 128, 140);
  COLORREF border_color_ = RGB(226, 230, 236);
  int font_pt_ = 12;
  // Editor body face (Typora-class). Display labels map in SyncFontControls.
  std::wstring font_face_ = L"Microsoft YaHei";
  HBRUSH rail_brush_ = nullptr;
  std::wstring path_;
  std::string ui_theme_ = "mica";  // DeskNote 固定浅色，见 ApplyUiTheme
  // Encoding detected on Load(); Save() writes the same codec (P0-4).
  TextFileEncoding text_enc_ = TextFileEncoding::Utf8;
  std::vector<std::wstring> tab_paths_;
  std::vector<std::wstring> sidebar_paths_;
  // Last tree item whose label RefreshSidebarLabelForPath touched; validated
  // through lParam on reuse so title keystrokes skip a full tree walk.
  HTREEITEM sidebar_label_item_ = nullptr;
  // User drag-order for the library tree, keyed by parent dir (normalized).
  // Children listed here sort before everything else, in this exact order;
  // unlisted files keep the default dirs → pinned → newest order after them.
  std::map<std::wstring, std::vector<std::wstring>> sidebar_order_;
  // Ctrl/Shift multi-select in the library tree (paths, not HTREEITEM — rebuild-safe).
  std::vector<std::wstring> sidebar_multi_;
  std::wstring sidebar_anchor_path_;
  std::vector<std::wstring> pinned_paths_;
  // User-locked note paths (delete blocked). 账号库 is locked without listing.
  std::vector<std::wstring> locked_paths_;
  HTREEITEM sidebar_drag_item_ = nullptr;
  // Pending drop target — the reorder is applied once on mouse-up so the node
  // under the cursor is never destroyed mid-drag.
  HTREEITEM sidebar_drag_target_ = nullptr;
  bool sidebar_drag_after_ = false;
  std::vector<NoteSearchHit> sidebar_hits_;
  std::vector<TabState> tab_states_;
  int tab_index_ = 0;
  std::wstring last_session_login_;
  bool last_session_logged_in_ = false;
  bool last_session_init_ = false;
  // 上次已处理广播时的会话文件指纹（F2-14①）：文件未变的重复/伪造
  // 广播 no-op。init=false 时首条广播照常处理。
  uint64_t last_session_fingerprint_ = 0;
  bool last_session_fingerprint_init_ = false;
  // 本地会话代次（B-P1-2）：广播/本地登录登出/401 发现账号变化时
  // 递增。VaultHttpSessionGeneration 是进程内计数、兄弟进程换号不
  // 递增，后台列表/同步结果应用前必须同时核对本代次与期望账号，
  // 旧账号正文绝不落盘覆盖新账号同 id 笔记。
  uint64_t session_epoch_ = 1;
  // Sized to findguard::kMaxFindChars + NUL. Longer dialog input is
  // rejected with a status message, never silently truncated (AUDIT2/3:
  // a truncated needle widens replace-all's blast radius).
  wchar_t find_what_[1024]{};
  wchar_t replace_with_[1024]{};
  bool find_match_case_ = false;
  bool find_whole_word_ = false;
  bool find_regex_ = false;
  bool find_wrap_ = true;
  bool find_all_tabs_ = false;
  std::set<int> bookmarks_;  // 0-based line indices (current tab).
  int gutter_width_ = 44;
  int pending_goto_line_ = -1;  // P1-19: deferred after SwitchToTab caret restore
  // Online note whose body is being fetched on a worker; the placeholder is
  // IDs of online notes whose bodies are still being fetched. Multiple tabs
  // can be loaded concurrently; a single id would let one fetch clobber another.
  std::set<int> pending_online_load_ids_;
  // NOTE: cleared on (a) WM_APP+89 success/failure and (b) reopening
  // the note. Without (b), a worker whose PostMessageW failed during
  // teardown would leave the id pending forever, blocking every save.
  // Bodies whose fetch FAILED. The editor then shows a placeholder, and
  // saving it would overwrite the real cloud body with '# '. Cleared on a
  // successful retry, so the guard lifts as soon as the body arrives.
  std::set<int> online_load_failed_ids_;
  bool quit_on_close_ = false;
  bool toast_ = false;
  bool wysiwyg_ = false;
  bool outline_ = false;
  bool focus_ = false;
  bool typewriter_ = false;
  bool sidebar_visible_ = true;  // Match Python library_sidebar default.
  bool dirty_ = false;
  bool loading_ = false;
  // Autosave cap: tick of the first unsaved edit in this dirty stretch, so
  // continuous typing still lands on disk at least every kAutoSaveMaxMs.
  ULONGLONG dirty_since_ = 0;
  // External-change fingerprint of the active local file as last loaded /
  // saved by us (size + mtime). A mismatch at save time means another
  // program edited the file; we keep a conflict copy instead of clobbering.
  std::wstring disk_fp_path_;
  unsigned long long disk_fp_size_ = 0;
  unsigned long long disk_fp_mtime_ = 0;
  bool disk_fp_valid_ = false;
  void RememberDiskFingerprint(const std::wstring& path);
  // Refresh the replace-all baseline of every tab pointing at path (after
  // our own load/save/cloud-pull write). Never touches disk_fp_*.
  void RefreshTabDiskBaseline(const std::wstring& path);
  // AUDIT2 P0-2: true (and alert shown) when an export destination is the
  // same file as the source note or any open tab, so the export must not
  // overwrite a live note with docx/pdf/html/md output.
  bool ExportDestinationBlocked(const std::wstring& dst,
                                const std::wstring& note_path);
  // Returns false when the file changed externally since our fingerprint
  // (caller must not silently overwrite). Missing file = false too.
  bool DiskUnchangedSinceLoad(const std::wstring& path) const;
  // Last template chosen in the picker (persisted in notes_ui.json; a
  // default behaviour, not a settings entry).
  std::wstring last_template_id_ = L"blank";
  // Recently used template ids, most recent first (picker pins them;
  // local record only, no settings entry).
  std::vector<std::wstring> template_recent_;
  // Delete-undo: body/title of the most recently deleted cloud note, kept
  // for one Ctrl+Z-style restore via the status-bar hint / menu. Local
  // deletes already go to the Recycle Bin.
  struct DeletedCloudNote {
    int note_id = 0;
    std::wstring title;
    std::wstring body;
    std::wstring account;
  };
  DeletedCloudNote last_deleted_cloud_;
  void RestoreLastDeletedCloudNote();
  // WYSIWYG caret (1-based) reported by the page; 0 = unknown yet.
  int web_caret_line_ = 0;
  int web_caret_col_ = 0;
  bool in_elevated_save_ = false;
  // Swallow Toast dirty/changed for a beat after Save (debounced posts).
  ULONGLONG ignore_dirty_until_ = 0;
  // Last pull-timeout toast tick (throttle: autosave retries every few
  // seconds while the page is hung, the user needs one notice, not a stream).
  ULONGLONG pull_fail_toast_at_ = 0;
  bool title_applying_ = false;  // suppress EN_CHANGE while SetWindowText title
  // Default edit mode — blank preview stage feels broken on new notes.
  bool preview_ = false;
  bool sync_scroll_ = true;
  bool syncing_scroll_ = false;
  bool word_wrap_ = true;
  int applied_word_wrap_ = -1;  // -1 未应用，0/1 对应当前已同步到 RichEdit 的换行态
  NotesWebView web_;
  NotesWebView preview_web_;
  NotesWebView library_web_;  // Unified online+local list (notes_library.html)
  struct LibraryOnlineItem {
    int id = 0;
    std::wstring client_uid;
    std::wstring title;
    std::wstring updated_at;
  };
  void ReconcileCloudLinksWithRemote(const std::vector<VaultHttpNote>& remote_list);
  struct OnlineBodyCache {
    std::wstring title;
    std::wstring body;
  };
  std::vector<LibraryOnlineItem> library_online_cache_;
  bool library_online_stale_ = true;
  std::map<int, OnlineBodyCache> online_body_cache_;
  // Writes into online_body_cache_ with a size cap (see the definition).
  void RememberOnlineBody(int note_id, const std::wstring& title,
                          const std::wstring& body,
                          const std::wstring& expected_account = {});
  NoteCloudSyncStore cloud_sync_;
  // Cloud list / refresh fetches run on worker threads; WM_APP+85 (list) and
  // WM_APP+86 (refresh) apply results back on the UI thread. The busy flags
  // are only touched on the UI thread.
  bool library_list_busy_ = false;
  // Tick when library_list_busy_ was set, so a lost completion message
  // cannot latch the rail into a permanently-busy state.
  ULONGLONG library_list_busy_since_ = 0;
  // True once an online-list fetch has completed; an empty list is a valid
  // answer and must not trigger refetch-on-every-push.
  bool library_list_loaded_once_ = false;
  bool library_list_refresh_pending_ = false;
  bool sync_cloud_busy_ = false;
  ULONGLONG sync_cloud_busy_since_ = 0;
  // Last JSON pushed to the library rail — identical pushes skip EvalScript
  // (and the page's full innerHTML rebuild) entirely.
  std::wstring last_library_json_;
  // Tab switch: defer Toast SetMarkdown so chrome paints before JSON escape.
  std::wstring pending_tab_markdown_;
  bool has_pending_tab_markdown_ = false;
  PathDropTarget* drop_target_ = nullptr;
  WNDPROC edit_proc_ = nullptr;
  WNDPROC title_edit_proc_ = nullptr;
  WNDPROC tabs_proc_ = nullptr;
  WNDPROC sidebar_proc_ = nullptr;
  WNDPROC status_proc_ = nullptr;
  HACCEL accel_ = nullptr;
  bool always_on_top_ = false;
  bool lossy_decode_ = false;
  int tab_drag_from_ = -1;
  bool tab_dragging_ = false;
  POINT tab_drag_origin_{};
  // Custom paper tab strip (replaces SysTabControl native chrome).
  std::vector<RECT> tab_chip_rects_;
  RECT tab_new_btn_rect_{};
  // Tab overflow: chips compress to a floor width, then the strip scrolls
  // (wheel / ‹ › buttons) and a 全部页签 list button opens every tab.
  RECT tab_scroll_left_rect_{};
  RECT tab_scroll_right_rect_{};
  RECT tab_all_rect_{};
  int tab_scroll_x_ = 0;
  int tab_strip_content_w_ = 0;
  void ShowAllTabsMenu();
  // Visible chrome toggles living on the tab strip (sidebar / source /
  // outline) so they are reachable without the menu bar.
  RECT chrome_sidebar_rect_{};
  RECT chrome_source_rect_{};
  RECT chrome_outline_rect_{};
  int sidebar_w_ = 240;  // effective rail width (DPI + narrow-window)
  int tab_hover_index_ = -1;  // -1 none; -2 = new button
  int tab_hover_zone_ = 0;    // 0 body, 1 pin, 2 close, 3 new
  bool tab_chips_dirty_ = true;
  // Status-bar word-count cache (avoid O(n) scan every 400ms timer).
  size_t status_stats_hash_ = 0;
  size_t status_stats_len_ = 0;
  int status_chars_ = 0;
  int status_words_ = 0;
  // Full-document stats (no-selection source mode): re-read the whole RichEdit
  // text only when EN_CHANGE marks it dirty, not on every 800ms status tick.
  int status_full_chars_ = 0;
  int status_full_words_ = 0;
  bool status_full_text_dirty_ = true;
  // Bumped whenever an in-flight SaveAsync continuation must be ignored.
  unsigned save_async_gen_ = 0;
  // WYSIWYG stats cache key: revision of NotesWebView's markdown cache the
  // last CountTextStats() ran against (UINT_MAX = never).
  unsigned status_md_rev_ = 0xFFFFFFFFu;
  // loaded_ok guards for this window's JSON stores (audit #5).
  StoreLoadedGuard notes_ui_guard_;
  StoreLoadedGuard notes_tabs_guard_;
  StoreLoadedGuard sidebar_order_guard_;
  // Sidebar search prefs, loaded once (avoid app_prefs.json re-read per debounce).
  bool sidebar_search_prefs_loaded_ = false;
  bool notes_search_case_sensitive_ = false;
  int notes_search_max_hits_ = 200;
  int notes_search_max_file_bytes_ = 512 * 1024;
  // LayoutClient early-out when client chrome geometry is unchanged.
  int layout_w_ = -1;
  int layout_h_ = -1;
  int layout_top_ = -1;
  int layout_bottom_ = -1;
  int layout_left_ = -1;
  int layout_right_ = -1;
  bool layout_wysiwyg_ = false;
  bool layout_sidebar_ = false;
  bool layout_outline_ = false;
  bool layout_preview_ = false;
  bool layout_toast_ = false;
  bool layout_focus_ = false;
  bool layout_looks_md_ = false;
  bool layout_searching_ = false;
  bool layout_logged_in_ = false;  // ↻ 显隐/搜索框宽度随登录态变化
  // Vault password copy auto-clear (matches DeskTidy vault clipboard seconds).
  // Independent online-notes window removed (dead code, audit): the
  // library rail + online tabs are the only cloud surfaces.
};
