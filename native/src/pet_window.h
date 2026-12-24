#pragma once

#include "ole_drag.h"
#include "pet_tick_guard.h"

#include <Windows.h>

#include <functional>
#include <list>
#include <map>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct FenceStylePreset;

namespace Gdiplus {
class Font;
class FontFamily;
class StringFormat;
}

// Desktop-band pet with optional character/pose packs and light physics.
class PetWindow {
 public:
  // Return true when paths were recycled (OLE may advertise MOVE).
  using TrashFn = std::function<bool(const std::vector<std::wstring>&)>;
  using PageFn = std::function<void(int)>;

  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  ~PetWindow() { Destroy(); }
  void SetVisible(bool on);
  HWND Hwnd() const { return hwnd_; }
  HWND PagesHwnd() const { return pages_; }
  HWND MenuHwnd() const { return menu_; }
  // Right-click panel keyboard routing: the panel is NOACTIVATE and
  // never receives key messages, so App's single LL keyboard hook
  // posts WM_APP+64 here while this is true (island keyboard-mode
  //口径, desktop-foreground gated in the hook).
  bool MenuOpen() const {
    return menu_open_ && menu_ && IsWindowVisible(menu_);
  }
  void AttachToDesktopLayer();
  // Re-upload ULW after SoftSeat/Raise (same cure as FenceWindow::RefreshLayer).
  void RefreshLayer();
  void Tick();
  // 33ms (~30fps) whenever visible; 1000ms only when hidden / game-suspended.
  int WantedTickMs() const;
  void SetOnTrash(TrashFn fn) { on_trash_ = std::move(fn); }
  void SetOnPage(PageFn fn) { on_page_ = std::move(fn); }
  // Right-click page chip → create fence on that page (Python create_fence_requested).
  void SetOnCreateFence(PageFn fn) { on_create_fence_ = std::move(fn); }
  // Push sprite below overlapping fence bottoms (P1-17).
  void NudgeClearOfFenceBottoms(const std::vector<RECT>& fence_screen_rects);
  // Work-area / topology changed (taskbar moved or resized, monitor
  // unplugged): pull the pet back inside an existing work area and
  // re-seat the bubble cluster / menu. No-op while dragging/falling
  // (the mouse / physics own the position then).
  void ClampToWorkArea();
  // Float-bar tools hosted on the pet (Python: pages + tools on pet).
  void SetOnTool(std::function<void(const std::wstring&)> fn) {
    on_tool_ = std::move(fn);
  }
  // Dock tool entries. App passes feature-enabled state; the pet Dock is
  // the pagination chrome in pet mode, so enabled tools must not be lost
  // merely because the right-side island is hidden.
  void SetToolFlags(bool record, bool calculator,
                    bool totp = false, bool note = false, bool ssh = false);
  void SetPages(const std::vector<std::wstring>& names, int current);
  struct FolderChip {
    std::wstring name;
    std::wstring path;
  };
  void SetFolders(const std::vector<FolderChip>& folders);
  void SetOnFolder(std::function<void(const std::wstring&)> fn) {
    on_folder_ = std::move(fn);
  }
  // Right-click menu 关闭： App hides the pet (bubble cluster hides
  // with it) through the same pet_visible switch as Settings/tray.
  void SetOnClose(std::function<void()> fn) { on_close_ = std::move(fn); }
  // Settings parity with Python desktop_pet.
  void SetShowPageBubbles(bool on);
  bool ShowPageBubbles() const { return show_page_bubbles_; }
  // 气泡分页栏当前是否应当处于可见状态（供健康检查精准判定，
  // 避免灵动岛分页模式或拖拽隐藏期间误触发全量重绘与 WorkerW 重扫）。
  bool ShouldShowPages() const {
    return show_page_bubbles_ && !chrome_.empty() && !dragging_;
  }
  // Page-bar preset (prefs page_bar_style, resolved by App): the
  // floating dock derives its whole palette from it at paint time.
  // The preset structs are static (chameleon resolves through a cached
  // pointer), so holding the pointer also tracks wallpaper refreshes.
  void SetPageBarStyle(const FenceStylePreset* preset);
  void SetSizeScale(float scale);
  float SizeScale() const { return size_scale_; }
  const std::wstring& Character() const { return character_; }
  const std::vector<std::wstring>& Characters() const { return character_ids_; }
  void ApplyCharacter(const std::wstring& id) { SetCharacter(id); }
  // Reused ULW DIB for a layered chrome window (bubble cluster /
  // panel), rebuilt only on size change. Public so the file-local
  // PresentTransparent helper can name the type; the instances stay
  // private members below.
  struct PresentDibCache {
    HDC mem_dc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ old = nullptr;
    void* bits = nullptr;
    int w = 0;
    int h = 0;
    void Release();
  };
 private:
  struct ChromeItem {
    enum class Kind { Page, Folder, Tool };
    Kind kind = Kind::Page;
    int page_index = 0;
    std::wstring label;
    std::wstring tool_id;  // note / record / calculator / totp / ssh
    std::wstring folder_path;
  };
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Paint(HDC hdc);
  void Present();
  // Drag hot-path: re-ULW with the last present DIB (no Paint/premultiply).
  void PresentMoveOnly();
  void ReleasePresentBuffer();
  bool EnsurePresentBuffer(int w, int h);
  // Mirror frames_pargb_[idx] into frames_pargb_flip_ (lazy, once per cel).
  void EnsureFlippedPargbCel(size_t idx);
  // Display-size PARGB cels, scaled (GDI+ bicubic) + premultiplied + mirrored
  // once per (cel, size, facing, pose gen) and cached; Present only blends.
  bool EnsureDecodedCel(size_t idx);
  // Real-occlusion sampling (AUDIT7 F3): refreshes occ_tracker_ from
  // QueryPetOcclusionRatio at most every 500ms (foreground change or
  // pet/cluster move invalidates sooner). Returns false when no
  // sample is available — callers fall back to IsAppsForegroundQuiet.
  bool SampleOcclusion() const;
  // Deep-occluded right now (band confirmed, sample fresh enough).
  bool DeepOccluded() const;
  // Warm upcoming cels within a per-tick time budget (ms, QPC-measured
  // between cels; one cel is indivisible, so a single slow decode can
  // overshoot). Imminent cels (frame_i_+1 forward, wrapping) go first.
  void PredecodeNextCels(int budget_ms);
  // Cel display-duration jitter instrumentation (audit #23): records how
  // long each cel actually stayed up vs its nominal interval and logs a
  // throttled summary. Measurement only — no scheduling change.
  void SampleCelJitter(bool frame_changed);
  // Builds the display-size cel into *out, or — when the display size
  // equals the sprite canvas (100% DPI, size_scale 1) — sets *out_alias
  // and leaves *out empty: the scaled cel is then the pargb/flip cel
  // itself, shared instead of copied (see scaled_alias_ below).
  bool EnsureScaledCel(int idx, int w, int h, std::vector<BYTE>* out,
                       bool* out_alias);
  const std::vector<BYTE>* GetScaledCelPtr(int idx, int w, int h);
  // Source cel an aliased scaled slot points at (flip when the scaled
  // cache was built facing left, pargb otherwise); nullptr if missing.
  const std::vector<BYTE>* ScaledAliasSource(int idx, int scaled_facing) const;
  bool EnsureTransCel(int w, int h);
  float PoseTransFrac() const;
  void ReleaseScaledCels();
  int CrossfadeNextIndex() const;
  float CrossfadeFrac() const;
  bool CrossfadeActive() const;
  // Rebuild + apply the sprite-shaped hit region (cached per frame).
  void EnsureDropTarget();
  void TryLoadSprite();
  void LoadFramePack();
  void LoadPosePacks();
  void LoadCharacters();
  void SetCharacter(const std::wstring& character);
  void SetPose(const std::wstring& pose);
  void ClearFrames();
  // Decoded-cel cache (see pose_cache_ below).
  void StorePoseCache();
  bool RestorePoseCache(const std::wstring& pose);
  void InvalidatePoseCache();
  // Total-memory budget enforcement (pet_pack_guard.h): pose cache +
  // current pose together <= kPetMemoryBudgetBytes. Eviction order:
  // strip derived scaled cels from cached packs (LRU, non-hot first),
  // evict whole cached packs, then evict current-pose scaled cels
  // farthest from the playhead (never protect_idx / frame_i_ /
  // crossfade partner). Current pargb is never evicted.
  void EnforceMemoryBudget(int protect_scaled_idx = -1);
  size_t CurrentPackBytes() const;
  // Drop every cached pack's scaled cels (stale display size after a
  // DPI / size_scale change; pargb kept, scaled rebuilds on restore).
  void StripCachedScaledCels();
  // Show the pending pack-validation notice in the speech bubble once
  // the window exists (startup loads packs before Create finishes).
  void FlushPackNotice();
  // P1/P3/P4/P5/P6 helpers
  bool HasPose(const std::wstring& pose) const;
  int FrameIntervalMs(const std::wstring& pose) const;
  int ScaledW() const;
  int ScaledH() const;
  // Integer cell multiplier for pixehood (crisp nearest upscale).
  int PixelDisplayMul() const;
  // Ground clearance: DPI-scaled floor + sprite fraction (display-adaptivity).
  int GroundMarginPx() const;
  // Bubble-to-head gap so the pointer tip never sits on hair.
  void ApplyScaledWindowSize();
  void EnterPet(DWORD now);
  void EnterSleep(DWORD now);
  void EnterWait(DWORD now);
  // v3 batch2: "enter" pose = one-shot transition into the character's rest
  // pose (hoodie/voyage → wait, xianjian → sleep); exit replays it reversed.
  bool BeginRestEnter(const std::wstring& target, DWORD now, DWORD rest_ms);
  void ExitRest(DWORD now);
  void FinishEnterSeq(DWORD now);
  // v3 overlay props (butterfly / paper plane / paper ball / trash sparkles),
  // stamped into the Present DIB in premultiplied space, above the pet cel.
  void StampOverlayProps(BYTE* bits, int w, int h);
  bool LoadPropPargb(const wchar_t* name, std::vector<BYTE>* out, int* pw,
                     int* ph);
  bool OverlayActive() const;
  void ScheduleIdle(DWORD now);
  void ChooseNextAfterIdle(DWORD now);
  void RunAi(DWORD now);
  void SpawnHearts(int count);
  // Speech bubble drawn INTO the pet's own layered surface: while a line
  // is up, the window grows upward by BubbleExtraH() (sprite bottom stays
  // anchored at pos_y_ + ScaledH()) and the comic bubble is stamped into
  // the Present DIB above the sprite's head.
  void Say(const char* action);
  void SayText(const std::wstring& line);
  int BubbleExtraH() const;
  bool BubbleVisible() const { return !bubble_text_.empty(); }
  // ULW origin Y for the (possibly bubble-extended) window; clamps the
  // expanded top into the work area when the pet hugs the screen top.
  int PresentOriginY() const;
  bool EnsureBubbleBitmap();
  void StampBubble(BYTE* bits, int w, int total_h);
  // Pet-reaction particles (hoodie hearts / xianjian leaves / voyage
  // sparkles) as premultiplied PARGB sprites stamped on the Present path —
  // the old GDI+ ellipses drawn into the DIB read as flat green/pink
  // blocks at pet scale and fought the straight-alpha fix-up pass.
  void EnsureParticleBitmaps();
  void StampHearts(BYTE* bits, int w, int h);
  // Drop-hover ground ring (premultiplied stamp, sprite-area coords).
  void StampDropHover(BYTE* bits, int w, int h);
  void AdvanceFrames(DWORD elapsed_ms, DWORD now, bool* frame_changed);
  void StepPhysics(DWORD elapsed_ms);
  // Drag chrome: Detach+TOPMOST while moving (Progman-owned blanks mid-drag);
  // SoftSeat + double Present on drop (no SetWindowRgn).
  void BeginDragFloat();
  void EndDragFloat();
  void EndDrag(POINT release);
  void RebaseFloor();
  bool RectVisibleOnAnyMonitor(const RECT& rc) const;
  void RestorePosition();
  void StartFall();
  void StartThrow(float vx, float vy);
  void PushDragSample(POINT screen);
  void CreateBuoy(HINSTANCE instance);
  void CreatePages(HINSTANCE instance);
  void CreateMenu(HINSTANCE instance);
  void PlacePages();
  // Dock appear/slide animation drive: 16ms WM_TIMER on pages_ itself
  // (decoupled from the pet Tick, which stays as fallback).
  void StartDockAnimTimer();
  void StopDockAnimTimer();
  void HidePages();
  void PlaceMenu();
  void PaintMenu(HDC hdc);
  void RunMenuAction(int index);
  // Right-click panel (2026-12-11 slim-down): character-name header +
  // 待机 pill + the character's own rest-activity pill (only when it
  // has a wait/sleep pack; packs without one show 待机 alone).
  // 待机 returns to idle (wakes from rest); the rest pill always
  // shows its own name, accent-filled while resting, and clicking it
  // while already resting does not re-trigger. Character switching
  // lives in Settings; anything the mouse triggers directly
  // （摸摸/跌落/拎起/删除/过渡） is not a menu entry.
  struct PanelItem {
    int index = 0;        // 0 = 待机， 1 = rest, 2 = 关闭 (hover identity)
    std::wstring label;   // pill text
    bool hot = false;     // current state (accent fill)
    bool muted = false;   // 关闭： de-emphasised so it is not hit by accident
    RECT rc{};            // panel-window coordinates
  };
  void LayoutPanel(std::vector<PanelItem>* items, int* out_w,
                   int* out_h) const;
  void ToggleMenuPanel();
  void CloseMenuPanel();
  void ActivatePanelItem(const PanelItem& item);
  // Keyboard cursor over the panel pills (vk + shift, posted by the
  // App LL hook as WM_APP+64): Esc closes, Up/Down/Tab cycle,
  // Enter/Space activates the cursor pill.
  void HandleMenuKey(UINT vk, bool shift);
  static LRESULT CALLBACK MenuProc(HWND, UINT, WPARAM, LPARAM);
  void RebuildChromeItems();
  void LayoutChrome(std::vector<RECT>* out_rects, int* out_w, int* out_h) const;
  // Bubble-cluster dock geometry (概念 B 气泡簇, approved 2026-12-11,
  // no bubble tails): one rect per chrome item (the hit rects exactly;
  // zero rect = past the visible cap) — page/folder bubbles cascade
  // down the pet's side on a dotted trail, tool buttons sit in a row
  // at its feet. Coordinates are pages-window local; the pet anchor
  // (centre-x / feet-y) inside the window is recorded in
  // dock_anchor_x_/dock_anchor_y_ so PlacePages can seat the window
  // on the pet. The cluster defaults to the pet's right (2026-12-11);
  // PlacePages shifts the pet left near the right edge, and only
  // when the right side genuinely cannot fit (shifting would push
  // the pet out of the work area / narrow screen) does the whole
  // cluster mirror to the left (dock_on_left_). The pet's own
  // facing never flips either way.
  void LayoutDock(std::vector<RECT>* out_segs, std::vector<RECT>* out_bars,
                  int* out_w, int* out_h) const;
  // True while the cluster should fade out of the way (fall / hold /
  // dragging) so big pet motions never fight the bubbles. Trash is
  // excluded: deleting must not make the cluster vanish.
  bool DockAvoiding() const;
  // Current selected-bubble rect for a layout, or its eased position
  // mid-transition on a page switch. False when no page is selected.
  // *slide_e (when given) is the eased progress, 1 when settled.
  bool DockCapsuleRect(const std::vector<RECT>& segs, float* x, float* y,
                       float* w, float* h, float* slide_e) const;
  // True while the dock's appear fade/rise or capsule slide is running
  // (plus a short grace so the settled frame gets its repaint).
  bool DockAnimInProgress() const;
  int HitTestChrome(int local_x, int local_y) const;
  void ActivateChrome(int index);
  static LRESULT CALLBACK BuoyProc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK PagesProc(HWND, UINT, WPARAM, LPARAM);
  void PaintBuoy(HDC hdc);
  // target_rect: paint at that screen rect via ULW (atomic move+resize+
  // pixels), including into a still-hidden window before reveal.
  void PaintPages(HDC hdc, const RECT* target_rect = nullptr);
  void PersistPrefs();
  void LoadPrefs();
  static std::vector<std::wstring> PetAssetRoots();

  HWND hwnd_ = nullptr;
  // Real-time anim clock for breath/sway/FX: seconds accumulated from QPC
  // deltas in Tick (not a per-tick counter, so cadence changes can't drift it).
  float anim_time_s_ = 0.f;
  LONGLONG anim_qpc_last_ = 0;
  // Continuous cel position (cel units, fractional): frame_i_ = floor of it,
  // the fraction drives the premultiplied crossfade to the next cel.
  float frame_pos_ = 0.f;
  int base_y_ = 0;
  bool dragging_ = false;
  // Pose at drag start — restore after gentle drop (sleep keeps tree).
  std::wstring pose_before_drag_;
  // Sleep ping-pong direction (+1 / -1) so tree cels don't hard-cut 7→0.
  int sleep_anim_dir_ = 1;
  POINT drag_offset_{};
  struct DragSample {
    DWORD tick = 0;
    POINT pt{};
  };
  DragSample drag_samples_[8]{};
  int drag_sample_n_ = 0;
  int drag_sample_i_ = 0;
  PathDropTarget* drop_target_ = nullptr;
  // File drag hovering the pet (accepted OLE drag): Present stamps a
  // ground ring so the delete-on-drop affordance is visible before
  // release — previously only the cursor effect hinted at it.
  bool drop_hover_ = false;
  TrashFn on_trash_;
  PageFn on_page_;
  PageFn on_create_fence_;
  std::function<void(const std::wstring&)> on_tool_;
  std::function<void(const std::wstring&)> on_folder_;
  std::function<void()> on_close_;
  HWND menu_ = nullptr;
  bool menu_open_ = false;
  int menu_hover_ = -1;  // hovered pill index, -1 = none
  int menu_press_ = -1;  // pressed pill index (visual + up-target check)
  int menu_kb_ = -1;     // keyboard-cursor pill index, -1 = none yet
  int pose_hold_ticks_ = 0;
  std::vector<std::wstring> page_names_;
  std::vector<ChromeItem> chrome_;
  std::vector<FolderChip> folders_;
  int chrome_hover_ = -1;
  int chrome_press_ = -1;  // pressed bubble/tool index, -1 = none
  int current_page_ = 0;
  bool tool_record_ = false;
  bool tool_calculator_ = false;
  // 验证器入口：Dock 条支持它之后，宠物模式不再需要强制显示右侧栏。
  bool tool_totp_ = false;
  // DeskNote 入口：灵动岛有「笔记」，宠物 Dock 接管分页时也要有。
  bool tool_note_ = false;
  // SSH 终端入口（deskTerm 独立进程）：启用后气泡簇出现「终端」。
  bool tool_ssh_ = false;
  bool show_page_bubbles_ = true;
  float size_scale_ = 1.f;
  HBITMAP sprite_ = nullptr;
  int sprite_w_ = 0;
  // Per-character constant decode scale (2026-12-10 size-consistency fix):
  // factor = 220 / idle canvas height, captured in LoadPosePacks from the
  // idle pack's first cel. EVERY pose of a character decodes through this
  // one factor, so the figure's screen size no longer drifts with each
  // pose's canvas height (the old per-pose height cap — 220, or 285 for
  // xianjian sleep/enter — made enter +29% and sleep's head 1.7x). Idle
  // itself is unchanged: its canvas maps to exactly 220 tall, as before.
  // 0 = unknown (no idle pack found) → EnsureDecodedCel falls back to the
  // legacy height cap. Unused for pixel-art characters (PixelDisplayMul).
  double char_scale_factor_ = 0.0;
  int idle_canvas_h_ = 0;
  // Base (idle) sprite height captured at load, kept stable across poses so the
  // fence-nudge margin matches Python's fixed _sprite_h (P1-17).
  int base_sprite_h_ = 0;
  // Cached hit-test region built from the sprite's own PNG alpha (P0-12).
  // HBITMAP round-trips lose alpha, so masks are captured at load time.
  HRGN mask_rgn_ = nullptr;
  int mask_w_ = 0;
  int mask_h_ = 0;
  int mask_facing_ = 1;
  int mask_index_ = -1;
  int mask_gen_ = -1;
  int mask_gen_counter_ = 0;
  // Full BGRA PARGB cels (HBITMAP round-trips drop alpha → ULW blank pet).
  std::vector<std::vector<BYTE>> frames_pargb_;
  // Horizontal mirrors of frames_pargb_ (lazy); avoids GDI+ flip every Paint.
  std::vector<std::vector<BYTE>> frames_pargb_flip_;
  // Source file paths for lazy/progressive per-cel decoding (avoids main-thread
  // hitch when switching into a 30–66 cel pose for the first time).
  std::vector<std::wstring> active_pose_files_;
  size_t decoded_cel_count_ = 0;
  size_t predecode_cursor_ = 0;
  // Bad-cel marks (AUDIT7 F3): a cel whose decode deterministically
  // fails (corrupt/oversize file) is marked with the file's
  // mtime+size at failure time. Predecode skips marked cels instead
  // of retrying (and re-logging) every wrap; Present shows the last
  // good cel instead of the placeholder blob. The mark clears when
  // the file changes on disk (mtime/size) or the pose changes
  // (ClearFrames), so fixing the file is picked up without a restart.
  std::vector<char> cel_failed_;
  std::vector<uint64_t> cel_failed_stamp_;  // mtime^size fingerprint
  size_t cel_failed_count_ = 0;
  int last_good_frame_i_ = -1;
  // Occlusion sample cache (AUDIT7 F3), mutable: WantedTickMs is
  // const but drives the sampling cadence.
  mutable pettick::OcclusionTracker occ_tracker_;
  mutable bool occ_known_ = false;
  mutable ULONGLONG occ_sample_tick_ = 0;
  mutable HWND occ_sample_fg_ = nullptr;
  mutable RECT occ_sample_bbox_{};
  std::vector<BYTE> sprite_alpha_;
  std::vector<BYTE> sprite_pargb_;
  std::vector<BYTE> sprite_pargb_flip_;
  int sprite_h_ = 0;
  std::vector<HBITMAP> frames_;
  int frame_i_ = 0;
  int dissolve_ = 0;
  std::wstring character_ = L"hoodie";
  std::wstring pose_ = L"idle";
  std::vector<std::wstring> character_ids_;
  std::vector<std::wstring> pose_names_;
  std::vector<std::vector<std::wstring>> pose_files_;
  // Decoded-cel cache: SetPose used to re-decode the whole PNG pack on
  // every switch (36-66 GDI+ decodes + scales) — a one-shot hitch exactly
  // on latency-sensitive entries (click→pet, grab→hold). The cache keeps
  // the decoded PARGB cels + alpha masks + any lazily built flips per
  // (character, pose). The displayed pose is never in the cache: it is
  // moved out on restore and stored back when it becomes the outgoing
  // pose, so memory is never double-counted. LRU by total bytes under
  // one 96MiB budget shared with the current pose (EnforceMemoryBudget);
  // hot poses (idle/wait/pet/enter/sleep) are evicted last, transient
  // packs (hold/fall/trash) go first, and a cached pack's derived
  // scaled cels are stripped before the pack itself is evicted.
  // Character switch and pose-pack reloads invalidate the whole table.
  struct PoseCelCacheEntry {
    std::vector<std::vector<BYTE>> pargb;
    std::vector<std::vector<BYTE>> flip;
    std::vector<std::vector<BYTE>> scaled;
    // Per-cel alias flags parallel to scaled: an aliased slot is empty
    // and shares the pargb/flip cel, so it owns no buffer and adds
    // nothing to bytes (accounting stays actual occupancy).
    std::vector<char> scaled_alias;
    // Source paths for cels not decoded yet: a partially decoded pack
    // is cached too (first play interrupted by a pose switch no longer
    // throws the decoded prefix away); RestorePoseCache hands the
    // paths back so lazy decode resumes where it stopped. A fully
    // decoded pack carries its paths too; they are simply never
    // consulted again (every cel slot is non-empty).
    std::vector<std::wstring> files;
    int sprite_w = 0;
    int sprite_h = 0;
    int scaled_w = 0;
    int scaled_h = 0;
    int scaled_facing = 0;
    size_t bytes = 0;
    std::list<std::wstring>::iterator lru_it;
  };
  std::list<std::wstring> pose_cache_lru_;  // front = most recently used
  std::unordered_map<std::wstring, PoseCelCacheEntry> pose_cache_;
  size_t pose_cache_bytes_ = 0;
  // Pending user-facing pack-validation notice (pet_pack_guard.h
  // PackNoticeText / character-fallback message), flushed to the
  // speech bubble by FlushPackNotice once hwnd_ exists.
  std::wstring pending_pack_notice_;
  // Physics
  float vel_x_ = 0.f;
  float vel_y_ = 0.f;
  float pos_x_ = 0.f;
  float pos_y_ = 0.f;
  bool falling_ = false;
  // Fixed facing (2026-12-11): always 1 = sprite as authored. The
  // old drag-direction flip (P1-14) is gone; the flip caches below
  // stay only as dormant plumbing for the facing_ < 0 branches.
  int facing_ = 1;
  HWND buoy_ = nullptr;
  HWND pages_ = nullptr;
  // GDI+ fonts/StringFormats for PaintPages, built once per scale instead of
  // per 16ms animation frame (released in Destroy()).
  struct PageFonts {
    Gdiplus::FontFamily* family = nullptr;
    Gdiplus::Font* regular = nullptr;
    Gdiplus::Font* bold = nullptr;
    Gdiplus::Font* small_regular = nullptr;
    Gdiplus::Font* small_bold = nullptr;
    float scale = 0.f;
  };
  PageFonts page_fonts_;
  Gdiplus::StringFormat* page_fmt_ = nullptr;
  Gdiplus::StringFormat* page_fmt_left_ = nullptr;
  Gdiplus::StringFormat* page_fmt_left_clip_ = nullptr;
  void EnsurePageFonts(float scale);
  void EnsurePageFormats();
  void ReleasePageResources();
  // Page-bar preset pushed by App::ApplyChromeTheme (nullptr → the
  // default fence style is used for the dock palette).
  const FenceStylePreset* page_bar_preset_ = nullptr;
  // GetTickCount when the dock last transitioned hidden → shown;
  // drives the one-shot fade/rise in PaintPages. 0 = settled / never.
  DWORD pages_show_tick_ = 0;
  // Selected-bubble transition on page switch: start tick (0 =
  // settled) and the rect it eases from, in pages-window coordinates.
  // Bubble-cluster placement state, written by LayoutDock/PlacePages:
  // anchor = pet centre-x/feet-y in window coordinates; right_extent
  // = cluster width right of the anchor, reserved against the work
  // area's right edge by drag/physics/PlacePages clamps (0 = bubbles
  // off / not laid out yet); fade = avoidance opacity 0..1 (animated
  // by the dock timer toward DockAvoiding()'s target).
  int dock_right_extent_ = 0;
  // Mirrored-cluster state: true only while the right side cannot
  // fit (see PlacePages space check, with hysteresis so it never
  // flip-flops). dock_left_extent_ is the left-side reserve used by
  // drag/physics/snap clamps while mirrored (0 on the right side).
  bool dock_on_left_ = false;
  int dock_left_extent_ = 0;
  mutable int dock_anchor_x_ = 0;
  mutable int dock_anchor_y_ = 0;
  // LayoutDock 结果缓存：消除 WM_NCHITTEST / WM_MOUSEMOVE 高频调用时的
  // GetDC + CreateFontW + GetTextExtentPoint32W 开销。
  mutable std::vector<RECT> dock_cache_segs_;
  mutable int dock_cache_w_ = 0;
  mutable int dock_cache_h_ = 0;
  mutable int dock_cache_anchor_x_ = 0;
  mutable int dock_cache_anchor_y_ = 0;
  mutable uint64_t dock_cache_fp_ = 0;
  mutable bool dock_cache_valid_ = false;
  float dock_fade_ = 1.f;
  DWORD dock_fade_tick_ = 0;
  // True while the pages_ dock-anim timer is armed. The timer is the
  // single painter for dock animation frames (Tick no longer repaints
  // the cluster too); StartDockAnimTimer is a no-op while armed so
  // repeated PlacePages calls cannot keep resetting its 33ms period.
  bool dock_timer_running_ = false;
  // Reused ULW DIBs for the bubble cluster (pages_) and the right-click
  // panel (menu_): PresentTransparent used to CreateDIBSection +
  // CreateCompatibleDC + DeleteObject on every animation frame. The
  // buffer is rebuilt only when the window size changes; contents are
  // still cleared and repainted in full every frame.
  PresentDibCache pages_dib_;
  PresentDibCache menu_dib_;
  // Cel jitter stats window (SampleCelJitter): QPC stamp of the last
  // cel change + running aggregates, flushed to the log at most every
  // 30s. jitter_pose_ is the pose the last cel belonged to (a pose
  // switch must not count the outgoing cel's hold time).
  int64_t jitter_last_cel_qpc_ = 0;
  std::wstring jitter_pose_;
  int jitter_n_ = 0;
  int jitter_late_ = 0;
  int jitter_nominal_ms_ = 0;
  double jitter_sum_ms_ = 0.0;
  double jitter_sum_abs_dev_ms_ = 0.0;
  double jitter_max_abs_dev_ms_ = 0.0;
  DWORD jitter_window_start_ms_ = 0;

  DWORD dock_slide_tick_ = 0;
  float dock_slide_from_x_ = 0.f;
  float dock_slide_from_y_ = 0.f;
  float dock_slide_from_w_ = 0.f;
  float dock_slide_from_h_ = 0.f;
  int dock_slide_from_index_ = -1;  // chrome index losing selection
  // ---- P1/P3/P4/P5/P6 additions ----
  DWORD last_tick_ms_ = 0;
  DWORD last_soft_present_ms_ = 0;
  bool present_dirty_ = false;
  bool chrome_dirty_ = false;
  // Reused ULW DIB (Fences-style layer buffer; avoid CreateDIBSection every tick).
  HDC present_dc_ = nullptr;
  HBITMAP present_dib_ = nullptr;
  HGDIOBJ present_old_ = nullptr;
  void* present_bits_ = nullptr;
  int present_buf_w_ = 0;
  int present_buf_h_ = 0;
  // True after a full Present filled present_bits_ for current size/frame/facing.
  bool present_content_valid_ = false;
  int present_frame_i_ = -1;
  int present_facing_ = 0;
  float present_anim_time_s_ = -1.f;
  // Scaled-cel cache per cel index for current (size, facing, pose gen).
  // At display size == sprite canvas (100% DPI, size_scale 1) a slot
  // aliases its pargb/flip cel instead of holding a full-frame copy:
  // the slot stays empty, scaled_alias_[i] is set, and GetScaledCelPtr
  // returns the source cel. The flag owns nothing, so clear/evict/store
  // can never double-free; the source cel lives and dies with
  // frames_pargb_/frames_pargb_flip_, which move with the scaled cache
  // through Store/RestorePoseCache. This halves the per-character cel
  // footprint (66-100MiB -> 33-50MiB). Above 100% display scale the
  // scaled cache is tier-capped (pet_pack_guard.h ScaledTierFor) and
  // counted in the same 96MiB total budget as the pose cache.
  std::vector<std::vector<BYTE>> scaled_cels_;
  std::vector<char> scaled_alias_;
  int scaled_buf_w_ = 0;
  int scaled_buf_h_ = 0;
  int scaled_facing_ = 0;
  int scaled_gen_ = -1;
  int present_bob_y_ = 0x7fffffff;
  // Pose transition (v2 layer C): copy of the outgoing pose's display cel
  // (premultiplied, display size, facing applied) dissolved into the new
  // pose over ~150ms in Present — visual layer only, state logic untouched.
  std::vector<BYTE> trans_src_pargb_;
  int trans_src_w_ = 0;
  int trans_src_h_ = 0;
  float trans_start_s_ = 0.f;
  bool trans_active_ = false;
  std::vector<BYTE> trans_scaled_;
  int trans_scaled_w_ = 0;
  int trans_scaled_h_ = 0;
  // Rest-chain centroid anchor (AUDIT3 pet seams): screen-space alpha
  // centroid captured when the idle→enter→wait/sleep→enter→idle cycle
  // starts. Every seam in the cycle aligns the incoming cel onto this
  // fixed anchor instead of onto the previous cel, so compensation can
  // never random-walk pos_x_ across cycles. rest_anchor_pos_x_ is the
  // pos_x_ the last seam left behind; if the pet moved since (drag,
  // work-area clamp), the anchor is re-based on the current position
  // rather than snapping the pet back to where the cycle started.
  float rest_anchor_cx_ = 0.f;
  float rest_anchor_pos_x_ = 0.f;
  bool rest_anchor_valid_ = false;
  // Dissolve ghost anchoring: alpha centroid of the captured
  // outgoing cel (source px) and the screen-space centroid it must
  // stay on while the window shifts by the seam compensation —
  // without this the ghost itself jumps by the compensation amount
  // at dissolve start, undoing the alignment for 150ms.
  float trans_src_cx_ = 0.f;
  float trans_anchor_cx_ = 0.f;
  bool trans_anchor_valid_ = false;
  // Quantized breathing scale (per-mille, 0.5% steps) used by the last
  // Present; Tick/MoveOnly compare against it to skip redundant uploads.
  int present_breath_q_ = 1000;
  HCURSOR drag_size_cursor_ = nullptr;
  // Click vs drag (P3/P5)
  bool press_captured_ = false;
  POINT press_origin_{};
  // Mood / autonomous behavior (P3/P4)
  float mood_ = 50.f;
  DWORD last_interact_ms_ = 0;
  DWORD state_until_ms_ = 0;
  bool post_trash_wait_ = false;
  struct Heart {
    float fx = 0.f;
    float fy = 0.f;
    DWORD born = 0;
  };
  std::vector<Heart> hearts_;
  // ---- v3 batch2/3 overlay + transition state ----
  std::vector<BYTE> prop_butterfly_;
  std::vector<BYTE> prop_plane_;
  std::vector<BYTE> prop_ball_;
  std::vector<BYTE> prop_paper_;
  int prop_butterfly_w_ = 0;
  int prop_butterfly_h_ = 0;
  int prop_plane_w_ = 0;
  int prop_plane_h_ = 0;
  int prop_ball_w_ = 0;
  int prop_ball_h_ = 0;
  int prop_paper_w_ = 0;
  int prop_paper_h_ = 0;
  bool prop_tried_ = false;
  // Butterfly envelope (0..1 fly-in/out) and continuous Lissajous phase —
  // the phase never resets, so entering/leaving wait can't pop the sprite.
  // bfly_reach_ (0..1) is driven by the wait pack's frame_pos_: it pulls
  // the butterfly from its orbit onto her palm during the catch segment.
  float bfly_env_ = 0.f;
  float bfly_phase_ = 0.f;
  float bfly_reach_ = 0.f;
  // anim_time_s_ when the current trash pose started (prop flight timing).
  float trash_prop_start_s_ = -1.f;
  // v3 trash packs: when the character's throw/slash lands in playback
  // time (per character, set in the drop handler); the prop flight /
  // sparkle burst launches then, not at pose start.
  float trash_launch_s_ = 0.55f;
  // Enter-sequence state (see BeginRestEnter).
  std::wstring enter_target_;
  bool enter_reverse_ = false;
  bool enter_done_ = false;
  // ---- In-window speech bubble state ----
  std::wstring bubble_text_;
  DWORD bubble_until_ms_ = 0;
  DWORD bubble_show_tick_ = 0;
  // Cached PARGB render of the current bubble (rebuilt on text/size/DPI
  // change); the pop-in alpha/rise is applied per-Present at stamp time.
  std::vector<BYTE> bubble_pargb_;
  int bubble_bmp_w_ = 0;
  int bubble_bmp_h_ = 0;
  std::wstring bubble_cache_text_;
  int bubble_cache_w_ = 0;
  int bubble_cache_dpi_ = 0;
  uint32_t bubble_cache_style_fp_ = 0;  // theme_surface::Fingerprint
  uint32_t page_bar_preset_fp_ = 0;     // SetPageBarStyle repaint guard
  // ---- Pet-particle sprites (built once, lazily) ----
  std::vector<BYTE> fx_heart_;
  std::vector<BYTE> fx_leaf_;
  std::vector<BYTE> fx_star_;
  bool fx_tried_ = false;
  // Persisted: the right-click-menu hint line is spoken exactly once.
  bool menu_hint_shown_ = false;
  // Position persistence / DPI (P2/P6)
  bool has_saved_pos_ = false;
  int current_dpi_ = 0;
};
