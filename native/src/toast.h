#pragma once

#include <Windows.h>

#include <functional>
#include <string>

// Brief tip; auto-dismisses after ~2.2s (longer text stays longer, up
// to ~5.2s; hovering pauses the dismiss timer until the pointer leaves).
// Default: top-center of the primary work area (system/status tips).
// (Pet speech used to ride this window as ShowToastNear; it now renders
// inside the pet's own window — see PetWindow::SayText.)
void ShowToast(const std::wstring& text);
// Same as ShowToast but custom lifetime (ms). Use for download progress.
void ShowToastTimed(const std::wstring& text, UINT duration_ms);
// Soft actionable tip (e.g. startup update). Click runs ``on_click`` then
// dismisses. Longer default lifetime (~8s). Rendered with an accent
// border + trailing "›" (AccentForBase-adjusted) and a hand cursor so
// clickability is visible without tinting the text itself.
void ShowActionToast(const std::wstring& text, std::function<void()> on_click);
// Update text of the visible toast in place (no flash). If none is up, shows
// a timed toast. Resets the dismiss timer when ``duration_ms`` > 0.
// 成套主题联动：当前预设切换后重绘可见 toast（底/字/accent 同源派生，
// 见 theme_surface.h）；无 toast 时无操作，下一次 Show 读最新预设。
// deskNote 进程从不写入预设槽，保持原深色兜底（全窗不联动）。
void RefreshToastTheme();
