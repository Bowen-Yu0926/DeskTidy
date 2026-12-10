#pragma once

#include <Windows.h>

#include <functional>
#include <string>

// Brief tip; auto-dismisses after ~2.2s.
// Default: top-center of the primary work area (system/status tips).
// (Pet speech used to ride this window as ShowToastNear; it now renders
// inside the pet's own window — see PetWindow::SayText.)
void ShowToast(const std::wstring& text);
// Same as ShowToast but custom lifetime (ms). Use for download progress.
void ShowToastTimed(const std::wstring& text, UINT duration_ms);
// Soft actionable tip (e.g. startup update). Click runs ``on_click`` then
// dismisses. Longer default lifetime (~8s).
void ShowActionToast(const std::wstring& text, std::function<void()> on_click);
// Update text of the visible toast in place (no flash). If none is up, shows
// a timed toast. Resets the dismiss timer when ``duration_ms`` > 0.
void UpdateToastText(const std::wstring& text, UINT duration_ms = 4000);
