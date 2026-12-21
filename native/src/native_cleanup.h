#pragma once

#include <Windows.h>

// Unregister shell verbs, disable autostart; optional wipe of Native data dir.
void RunNativeCleanup(HWND owner);
// Headless uninstall cleanup invoked by the installer via
// --uninstall-cleanup [--wipe-all-data]. Stops other instances, restores
// desktop/namespace icons, removes autostart + shell verbs + Run values,
// and purges config/cache/logs plus ALL sensitive material (SSH
// hosts/keys/sync state, vault/TOTP sessions, local TOTP store, note
// sync queues/caches, downloaded FFmpeg) regardless of wipe_all_data.
// wipe_all_data (user opted in at uninstall) additionally sends the
// whole data dir to the Recycle Bin. 笔记 / 录屏 beside the exe are
// never touched. Never shows UI. Returns 0 on completion.
int RunUninstallCleanup(bool wipe_all_data);
// Startup cleanup of retired todos/minutes data files (features removed
// 2026-12-21). Idempotent, best-effort, log-only, never blocks startup.
void CleanRetiredFeatureData();
