#pragma once

#include <Windows.h>

#include "security_guards.h"

#include <functional>
#include <memory>
#include <string>

// Prefetch the DeskNote WebView2 environment (persistent profile) so the first
// note open does not pay a full Edge cold start. Safe to call multiple times.
void NotesWarmWebViewEnv();

// Hosts a WebView2 surface for the notes window. Two kinds are supported:
//   kWysiwyg — the ToastUI markdown editor (edits markdown in place).
//   kViewer  — the offline markdown preview (read-only render + PDF export).
class NotesWebView {
 public:
  enum class Kind { kWysiwyg, kViewer, kLibrary };

  ~NotesWebView() { Destroy(); }
  bool Create(HWND parent);
  void Destroy();
  bool Available() const { return available_; }
  bool Ready() const { return ready_; }
  // True after title chrome painted (chromeReady) or Editor set (contentReady).
  // Safe to cover RichEdit staging — body Toast may still be loading.
  bool ContentReady() const { return content_ready_; }
  Kind GetKind() const { return kind_; }
  void Show();
  void Hide();
  void Resize();
  // Move Win32 + WebView2 controller + ProseMirror DOM focus to the editor.
  void FocusEditor();
  void SetKind(Kind kind) { kind_ = kind; }
  // Left-rail unified library (online + local), notes_library.html.
  void ShowLibrary(const std::wstring& state_json);
  void PushLibraryState(const std::wstring& state_json);
  void ShowWysiwygEditor();
  // Preview/editor chrome theme: "light" or "dark" (P2-30).
  void SetTheme(const std::wstring& theme) { theme_ = theme; }
  const std::wstring& Theme() const { return theme_; }

  // Fire-and-forget script (Shift+Enter soft break, etc.).
  void EvalScript(const std::wstring& js);
  // Insert an image node at the caret (WYSIWYG). `url` stays relative in the
  // saved markdown; the page resolves it against the note folder.
  void InsertImage(const std::wstring& url, const std::wstring& alt,
                   const std::wstring& base_url = std::wstring());
  // 通知 WYSIWYG 前端用 resolveAssetUrl 原地重载破损图片（不整篇重置编辑器）。
  void ReloadBrokenImages();
  // WYSIWYG editor (kWysiwyg). `base_dir` is the note's folder: Toast loads
  // from https://app.desknote/, so `assets/x.png` would resolve inside the
  // shell folder and 404 — the page prefixes relative srcs with this dir.
  void SetMarkdown(const std::wstring& md,
                   const std::wstring& base_dir = std::wstring());
  // Result of a checked pull. ok=false means the page did not answer for
  // the current document in time (timeout, script failure, stale-token
  // reply, stale-document guard rejection): md then holds the host cache,
  // which may be missing the user's last input. Callers that would mark
  // the note saved MUST abort on ok=false instead of writing the cache
  // (AUDIT2/3 pull 超时旧缓存标已保存丢输入).
  struct PullResult {
    bool ok = false;
    std::wstring md;
  };
  // Non-blocking pull: ask Toast for its current markdown and deliver the
  // result (validated against a stale previous-tab document) via `done` on
  // the UI thread. If the WebView is not ready / still applying a new
  // document, `done` is called synchronously with ok=true and the host
  // cache (authoritative in those states). A timeout delivers ok=false.
  // Used by the Save path so Ctrl+S does not stall the message pump on
  // Sleep() polling.
  void PullMarkdownAsync(
      DWORD timeout_ms, const std::wstring& expected_first_line,
      std::function<void(bool ok, const std::wstring&)> done);
  // Invalidate an in-flight PullMarkdownAsync without invoking its callback
  // (a synchronous save or teardown is taking over).
  void CancelAsyncPull();
  // Last known markdown (updated by SetMarkdown / Toast `changed`) — no IPC.
  const std::wstring& CachedMarkdown() const { return pending_md_; }
  // Internal: synchronous pull without the async-callback hand-off.
  PullResult PullMarkdownSync(DWORD timeout_ms,
                              const std::wstring& expected_first_line);
  // Monotonic counter bumped on every pending_md_ change. Lets periodic
  // consumers (e.g. the 800ms note status bar) skip re-hashing the whole
  // document when nothing changed since the last read.
  unsigned MarkdownRevision() const { return markdown_rev_; }
  // Host-side title compose without a Toast round-trip.
  void SetCachedMarkdown(const std::wstring& md,
                         const std::wstring& base_dir = std::wstring());
  // Immediately invalidate the previous document's token and arm the set
  // handshake before a deferred WM_APP+83 SetMarkdown() fires, closing the
  // race window where in-flight `changed`/`dirty` or PullMarkdown() from the
  // outgoing tab could overwrite the incoming tab.
  void BeginDocumentSwitch(const std::wstring& md,
                           const std::wstring& base_dir = std::wstring());
  bool IsApplyingSet() const { return SetHandshakeActive(); }
  // Round-trip get (slow). Prefer CachedMarkdown when the cache is authoritative.
  // expected_first_line: when non-empty, a pulled body whose first line differs
  // is from a stale document still rendered in the WebView; it is discarded.
  // If an async pull (e.g. SaveAsync) was in flight, its callback is still
  // delivered — with this pull's result — instead of being dropped.
  // PullMarkdownChecked reports timeout/failure via PullResult::ok; the
  // plain PullMarkdown wrapper keeps the old cache-on-failure behaviour
  // for read-only callers that cannot act on the distinction.
  PullResult PullMarkdownChecked(
      DWORD timeout_ms = 1500,
      const std::wstring& expected_first_line = std::wstring());
  std::wstring PullMarkdown(DWORD timeout_ms = 1500,
                            const std::wstring& expected_first_line = std::wstring());
  // After a successful Save: clear Toast mdDirty + cancel debounced `changed`
  // so the tab glyph can flip disc → check (Typora / VS Code).
  void AckClean();
  // Map the note's folder to https://note.assets/ so relative image srcs
  // (`assets/x.png`) load from the page's own origin instead of 404ing inside
  // the shell folder. Returns the URL prefix ("" when `dir` is unusable).
  std::wstring SetAssetBaseDir(const std::wstring& dir);
  const std::wstring& AssetBaseDir() const { return asset_base_dir_; }
  // Drop the https://note.assets/ folder mapping.
  //
  // Why: SetVirtualHostNameToFolderMapping makes WebView2 treat the folder as a
  // resource root and keeps read access to the files inside it for as long as
  // the mapping lives. Closing a tab only swapped the editor content, so the
  // note's parent folder stayed mapped and the .md file could not be deleted /
  // renamed from Explorer until DeskNote itself exited. Callers must drop the
  // mapping when no open tab still needs that folder.
  void ClearAssetBaseDir();

  // Preview viewer (kViewer).
  // `base_dir` is the note's directory, used to resolve relative images.
  void SetPreview(const std::wstring& md, const std::wstring& base_dir);
  // Wait until the preview finished rendering the last SetPreview (mermaid
  // diagrams + images). Returns false on timeout — the caller should then fall
  // back to a plain delay rather than exporting a half-painted document.
  bool WaitRendered(DWORD timeout_ms = 5000);
  void SetScrollRatio(double ratio);
  double RequestScrollRatio(DWORD timeout_ms = 800);
  // Export the current page to PDF via ICoreWebView2_7. Returns false and fills
  // `err` on failure.
  bool PrintToPdf(const std::wstring& path, std::wstring* err);
  // Send execCommand to webview (copy, cut, paste, undo, redo, selectAll)
  void ExecCommand(const std::wstring& cmd);
  // In-page Markdown source view (single document, two views).
  void SetSourceMode(bool on);
  // Source-view edit commands: "wrap"/"insert"/"prefixLine"/"duplicateLine"/
  // "moveLineUp"/"moveLineDown"/"setLine".
  void SourceCommand(const std::wstring& cmd, const std::wstring& arg_json = L"{}");
  // Run find/replace in the source view; returns raw JSON result synchronously
  // (small doc edit, short wait).
  std::wstring SourceFind(const std::wstring& opts_json, DWORD timeout_ms = 250);
  // Find-and-select in the visual (ProseMirror) view via window.find.
  bool VisualFind(const std::wstring& what, bool match_case, bool backwards,
                  bool wrap, DWORD timeout_ms = 250);
  bool IsSourceMode() const { return source_mode_; }
  void SetSourceModeLocal(bool on) { source_mode_ = on; }

  HWND Host() const { return host_; }

  // Context menu requested from webview.
  std::function<void(POINT screen_pt, bool has_selection)> on_context_menu;
  // Invoked with the document scroll ratio (0..1) whenever the page scrolls.
  std::function<void(double)> on_scroll;
  // WYSIWYG document changed (Toast `changed` message with markdown).
  std::function<void()> on_changed;
  // Page finished applying a SetMarkdown document (Toast `contentReady`),
  // as opposed to just painting title chrome (`chromeReady`).
  std::function<void()> on_document_ready;
  // Immediate dirty signal (no markdown body) — debounce window safe.
  std::function<void(bool real_input)> on_dirty;
  // Page booted empty / resized and wants the host to re-push markdown.
  std::function<void()> on_need_content;
  // Toast applied a setMarkdown/boot — host may swap from staging RichEdit.
  std::function<void()> on_content_ready;
  // Fires when the in-page Markdown source/visual view toggles (keeps C++ in sync).
  std::function<void(bool on)> on_source_mode_changed;
  // Title line edited in the full-document source view: the native title
  // field must follow, or save-compose (native title authoritative)
  // would revert the source edit. Level is the ATX level (1-6).
  std::function<void(const std::wstring& title, int level)>
      on_title_from_source;
  // Ctrl+F / F3 from WebView (replace Chromium find bar — market note find).
  std::function<void(bool replace)> on_find;
  std::function<void(bool down)> on_find_again;
  // Ctrl+S while focus is in WebView2 (Chromium otherwise eats the accel).
  std::function<void()> on_save;
  // Toast toolbar font face/size changed — persist host prefs.
  std::function<void(const std::wstring& face, int pt)> on_font_prefs;
  // Explorer file drop onto the WebView surface (AllowExternalDrop → file://
  // NavigationStarting cancel). Opens note / inserts image in the host.
  std::function<void(const std::vector<std::wstring>&)> on_external_drop;
  // WYSIWYG image paste / upload: decode dataUrl and save into <NoteBaseDir>/assets/,
  // returning the relative path ("assets/img_...png").
  std::function<std::wstring(const std::wstring& name, const std::wstring& mime,
                             const std::wstring& data_url)>
      on_upload_image;
  // WYSIWYG 图片插件点击“选择本地图片”时由宿主弹出原生文件选择框。
  std::function<void()> on_pick_image;
  // Real caret position (1-based line/col) from the page, for the status
  // bar — the WYSIWYG surface previously reported a constant 行1列1.
  std::function<void(int line, int col)> on_caret;
  // Unified library rail actions (JSON from notes_library.html).
  std::function<void(const std::wstring& json)> on_library_action;

 private:
  void NavigateHome();
  // Resume a hide-suspended page before talking to it (ExecuteScript /
  // PostWebMessage / sync pulls stall on a suspended page).
  void ResumeForHostCall();
  void OnReady();
  void OnWebMessage(const std::wstring& json);
  // True only while a SetMarkdown handshake is legitimately in flight.
  // Falls back to false after 5s so a page that never posts contentReady
  // cannot suppress dirty/changed posts forever.
  bool SetHandshakeActive() const;
  // Pull failed/timed out: adopt any `changed` body stashed during the
  // pull (newer than the pre-pull cache) into pending_md_. No-op when the
  // stash is empty. Always clears the stash.
  void AdoptPullStash();
  static LRESULT CALLBACK HostProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleHost(UINT msg, WPARAM wparam, LPARAM lparam);

  HWND parent_ = nullptr;
  HWND host_ = nullptr;
  Kind kind_ = Kind::kWysiwyg;
  bool available_ = false;
  bool ready_ = false;
  bool content_ready_ = false;
  bool got_md_ = false;
  bool pulling_md_ = false;  // Ignore late `changed` completing PullMarkdown.
  // In-flight async pull from PullMarkdownAsync: when the tokenised script
  // reply arrives, apply the same stale-document guard as the sync path and
  // invoke the completion callback on the UI thread.
  bool async_pull_pending_ = false;
  std::wstring async_pull_cache_before_;
  std::wstring async_pull_expected_head_;
  std::function<void(bool ok, const std::wstring&)> async_pull_done_;
  // Newest `changed` body that arrived while a pull owned pending_md_.
  // Those posts used to be dropped, so a pull timeout fell back to a cache
  // older than the user's last input. On pull failure the stash (which is
  // newer than the pre-pull cache) is adopted into pending_md_ instead.
  std::wstring pull_stash_md_;
  bool pull_stash_valid_ = false;
  // After SetMarkdown, ignore in-flight `changed` bodies from the previous
  // document until Toast posts contentReady for the new set.
  bool applying_set_ = false;
  // Deadline for the set handshake: contentReady normally clears applying_set_,
  // but a page navigation / crashed bundle never posts it. Without a timeout
  // every later `changed`/`dirty` post is discarded and edits are silently lost.
  ULONGLONG applying_set_deadline_ = 0;
  // After AckClean / Save: drop Toast dirty/changed so the tab check sticks.
  ULONGLONG quiet_dirty_until_ = 0;
  std::wstring theme_ = L"light";
  std::wstring pending_md_;
  unsigned markdown_rev_ = 0;
  std::wstring pending_set_;
  std::wstring pending_base_;
  // Folder currently served under https://note.assets/ (empty = none).
  std::wstring asset_base_dir_;
  std::wstring pending_library_json_;
  void PushLibraryData();
  bool got_scroll_ = false;
  double scroll_ratio_ = 0.0;
  // Render handshake: SetPreview bumps render_token_ and the page reports back
  // with the same token once mermaid + images settled.
  unsigned render_token_ = 0;
  unsigned render_done_token_ = 0;
  bool print_done_ = false;
  bool print_ok_ = false;
  bool source_mode_ = false;
  void* controller_ = nullptr;  // ICoreWebView2Controller*
  void* webview_ = nullptr;     // ICoreWebView2*
  // EventRegistrationTokens for the handlers registered in Create(). They are
  // removed on Destroy: the callbacks capture `this` with a bare pointer, and
  // a WebView2 message already in flight while the owner is being torn down
  // would call into a half-destroyed NotesWebView.
  // Stores EventRegistrationToken values (int64). Kept type-erased so this
  // header does not have to include WebView2.h.
  long long msg_token_ = 0;
  long long nav_token_ = 0;
  long long complete_token_ = 0;
  long long res_token_ = 0;
  long long accel_token_ = 0;
  unsigned print_seq_ = 0;
  unsigned pull_seq_ = 0;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  int last_ww_height_ = -1;     // Skip redundant Toast setHeight scripts.
  int visible_state_ = -1;      // -1 未知，0 隐藏，1 可见（跳过冗余 put_IsVisible）。
  // Hide TrySuspend state (webview_guard.h); shared so the async
  // suspend completion can outlive this object.
  std::shared_ptr<secguard::WebSuspendState> suspend_state_ =
      std::make_shared<secguard::WebSuspendState>();
  bool has_last_bounds_ = false;
  RECT last_bounds_{};          // 跳过冗余 put_Bounds COM IPC。
};
