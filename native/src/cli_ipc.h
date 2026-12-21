#pragma once

#include <Windows.h>

#include <string>

#include "lifecycle_guard.h"

constexpr wchar_t kNativeMsgWindowClass[] = L"DeskTidyNativeMsg";
constexpr UINT kCliActionMsg = WM_APP + 90;

// Forward a CLI flag like L"--notes" to the running instance. The Ex
// form reports the receiver's real verdict (AUDIT4 P1-1): Accepted only
// when the running instance authenticated, whitelisted and queued the
// action; Rejected/Oversize/TimeoutAmbiguous are distinct failures and
// must not be reported as success.
lifeguard::IpcOutcome ForwardCliToRunningInstanceEx(
    const std::wstring& action, DWORD* out_pid = nullptr);
bool ForwardCliToRunningInstance(const std::wstring& action,
                                 DWORD* out_pid = nullptr);

// Probe whether another process holds the single-instance mutex (no ownership
// taken). Used by --status so a fresh launch can report run state.
bool IsNativeInstanceRunning();
