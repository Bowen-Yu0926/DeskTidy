#pragma once

#include <Windows.h>

#include <vector>

// Fences / Rainmeter desktop-layer shell helpers (native).
//
// Seat: Progman/WorkerW-owned top-level WS_POPUP | WS_EX_LAYERED (Rainmeter
// OnDesktop / classic Fences-class). HWND_BOTTOM under APPWINDOWs; ownership
// keeps chrome above DefView icons.
//
// Win11 24H2+ raised desktop (Progman WS_EX_NOREDIRECTIONBITMAP): DefView
// *children* do not compose UpdateLayeredWindow pixels — do NOT SetParent to
// DefView. Soft-heal owner only (no hard Detach flash).
//
// Peek: DetachOverlayFromDesktop + HWND_TOPMOST.

struct DefViewHost {
  HWND host = nullptr;     // Progman or WorkerW containing DefView
  HWND defview = nullptr;  // SHELLDLL_DefView
};

DefViewHost FindDefViewHost();
void InvalidateDefViewCache();
bool IsWallpaperWorkerW(HWND hwnd);
// Win11 24H2+ "raised desktop": Progman has WS_EX_NOREDIRECTIONBITMAP.
// Runtime detect (Fences-class) — one binary for Win10 + Win11, no split builds.
bool IsRaisedDesktopShell();
bool IsAttachedToDesktop(HWND hwnd, const DefViewHost* cached = nullptr);
bool AttachOverlayToDesktop(HWND hwnd, bool show = true);
bool ForceAttachOverlayToDesktop(HWND hwnd, bool show = true);
bool DetachOverlayFromDesktop(HWND hwnd);
void PlaceOverlayInDesktopBand(HWND hwnd, bool force = false);
void RaiseOverlayInDesktopBand(HWND hwnd, bool bring_above_peers = false);
// The Z-order facts a restack needs, resolved once per pass. Raising N overlays
// used to re-walk the window stack N times; callers that seat a whole batch
// resolve this once and pass it down so every overlay is judged on the same
// snapshot instead of re-querying a state that cannot change mid-pass.
struct DesktopBandState {
  bool show_desktop = false;   // Win+D / show-desktop active
  bool fullscreen_cover = false;  // a visible app covers the monitor
  bool apps_quiet = false;  // normal app owns FG (IsAppsForegroundQuiet)
};
// One sampled snapshot behind a 250ms TTL cache (AUDIT7 F3): the
// guard/watch/restore passes used to re-walk the Z-order separately
// for show_desktop, apps_quiet and the healthy check within the same
// tick. All three now read this single sampling; the cache is
// invalidated by a foreground-window change or a DefView/host
// TOPMOST flip (the classic Win+D signal), so transitions are still
// seen immediately. IsShowDesktopActive / IsAppsForegroundQuiet read
// the same cache — callers keep their signatures.
DesktopBandState QueryDesktopBandState();
void RaiseOverlayInDesktopBandWith(HWND hwnd, const DesktopBandState& state,
                                   bool bring_above_peers = false);
bool IsOverlayAboveDefView(HWND hwnd, const DefViewHost* cached = nullptr);
bool IsExplorerDesktopForeground();
bool IsShowDesktopActive();
// True when normal apps own FG (not Explorer desktop / Win+D). Fences-class
// quiet chrome: skip band restack probes. Avoids EnumWindows cover scans on
// the common multi-app path (cover only matters for TOPMOST show-desktop).
bool IsAppsForegroundQuiet();
// Real pet occlusion (AUDIT7 F3): walk the Z-order above `self`,
// collect rects of visible, non-iconic, non-DWM-cloaked, non-shell,
// foreign-process windows intersecting the targets' bounding box,
// and return the covered fraction of the targets' union area
// (pettick::CoveredRatio). Returns false — caller falls back to
// IsAppsForegroundQuiet — when the walk cannot run (no self window,
// empty targets) or exceeds its caps (512 windows walked / 64
// occluders collected), so a pathological desktop degrades to the
// old proxy instead of a wrong ratio.
bool QueryPetOcclusionRatio(HWND self, const std::vector<RECT>& targets,
                            double* ratio_out);
// Boot / diagnostics: OS build + DefView host + raised-desktop bit (one line).
void LogDesktopShellCompatProfile();
// Monitor-covering APPWINDOW still visible (borderless/fullscreen game).
// Fences/Rainmeter: do not ride DefView TOPMOST over a live cover — that only
// "lifts fences" without actually showing the desktop.
HWND FindFullscreenCoverWindow();
bool HasVisibleFullscreenCover();
// 全屏/游戏自动节能策略：开启时若检测到前台存在全屏覆盖应用（游戏/视频等），
// 返回 true 提示桌面挂件、Dock 与桌宠暂停动画定时器和高频重绘。
void SetBalancedGameModeEnabled(bool enabled);
bool IsBalancedGameModeSuspended();
// System reduced motion (AUDIT5 B1): Windows Settings > Accessibility >
// Visual effects > Animation effects off (SPI_GETCLIENTAREAANIMATION ==
// FALSE, the same signal Chromium maps to prefers-reduced-motion).
// Native UI animation (island expand, Dock hover) snaps to its end state
// instead of tweening; the pet's own frame animation is product content
// and is not gated here. Cached briefly; toggling the OS setting takes
// effect within about a second without a restart.
bool SystemReducedMotion();
// Call right after issuing a minimize to a cover window (Win+D over a
// borderless game): the window stays "visible" for a few frames, so it must
// not count as a cover while the animation lands.
void InvalidateFullscreenCoverCache();
bool IsCoverBeingDismissed();
bool FilterDesktopChromeSysCommand(WPARAM wparam);
bool FilterDesktopChromeWindowPosChanging(WINDOWPOS* wp);

bool SetOverlayScreenPos(HWND hwnd, int x, int y, int w, int h, UINT flags);
bool MoveOverlayScreen(HWND hwnd, int x, int y);

// Layered blit. If hwnd is unexpectedly parented, omit pptDst (child ULW
// treats screen coords as client and drifts).
bool UpdateOverlayLayered(HWND hwnd, HDC hdc_dst, const POINT* screen_origin,
                          const SIZE* size, HDC hdc_src, const POINT* ppt_src,
                          COLORREF key, BLENDFUNCTION* blend, DWORD flags);

class OverlayWindowBatch {
 public:
  void Hide(HWND hwnd);
  void Show(HWND hwnd);
  void Commit();

 private:
  enum Op : int { kHide = 1, kShow = 2, kMove = 3 };
  struct Item {
    Op op;
    HWND hwnd;
    int x = 0, y = 0, w = 0, h = 0;
  };
  std::vector<Item> items_;
};

bool PollExplorerDesktopRebuild();
bool PollExplorerDesktopRebuildFor(HWND* tracked_defview);
