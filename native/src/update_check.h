#pragma once

#include <Windows.h>

#include <string>

// Messages posted back to `owner` (the App message window) by the background
// update workers. lParam carries a heap-allocated result the UI thread frees.
constexpr UINT kMsgUpdateCheckDone = WM_APP + 101;
constexpr UINT kMsgUpdateInstallDone = WM_APP + 102;
constexpr UINT kMsgUpdateProgress = WM_APP + 103;
// Posted after the installer has been launched and waited-for-idle on a
// background thread; lParam is a heap-allocated UpdateInstallResult* (reuses
// `ok` + `error` + `path` fields) that the UI thread frees.
constexpr UINT kMsgUpdateInstallLaunched = WM_APP + 104;

// Current product version (matches version.rc FileVersion, pure X.Y.Z).
std::wstring NativeProductVersion();
// Human-facing version label (`X.Y.Z-dev` when running from source, else `X.Y.Z`).
std::wstring NativeDisplayVersion();

struct UpdateCheckResult {
  // 0 = error, 1 = up-to-date, 2 = update available.
  int status = 0;
  bool interactive = false;  // manual check toasts progress / up-to-date.
  std::wstring current;
  std::wstring latest;
  std::wstring html_url;
  std::wstring error;
};

struct UpdateInstallResult {
  bool ok = false;            // downloaded + verified + launched.
  bool has_checksum = false;  // release published a sha256 digest.
  bool verify_ok = false;     // digest (or size) verification passed.
  std::wstring path;          // installer path — kept so failures can be shown.
  std::wstring version;       // confirmed release version actually downloaded
                              // (normalised, no v prefix) — shown in the
                              // second confirmation before installing.
  long long bytes = 0;        // downloaded installer size.
  std::string expected_sha256;  // 已验签/校验的期望 SHA256（小写 hex），启动前二次复验防 TOCTOU。
  std::wstring error;
};

// Start a background update check. Posts kMsgUpdateCheckDone with a heap
// UpdateCheckResult*. force=true ignores the 6h disk cache.
void StartUpdateCheckAsync(HWND owner, bool force, bool interactive);

// Start background download → verify → post kMsgUpdateInstallDone. The caller
// (UI thread) asks the user to confirm and then calls LaunchInstallerSilent.
// `expected_latest` is the tag/version the user confirmed in the first
// prompt: the install thread re-reads the latest release and refuses if
// it no longer matches, picks exactly that tag's installer asset, and
// binds the signed manifest version/asset to the same tag (AUDIT5 P1
// anti-downgrade-replay). Empty expected_latest = bind to whatever the
// freshly-read latest tag is.
void StartUpdateInstallAsync(HWND owner,
                             const std::wstring& expected_latest);

// Launch the downloaded installer (/SILENT keeps Inno progress UI).
// Returns false + err on failure.
bool LaunchInstallerSilent(const std::wstring& path, std::wstring* err);

// Launch the installer on a background thread (so WaitForInputIdle/Sleep never
// block the UI thread), then post kMsgUpdateInstallLaunched back to `owner`
// with a heap-allocated UpdateInstallResult* (ok/error/path). Captures only
// path + HWND, never `this`.
void StartInstallerLaunchAsync(HWND owner, const std::wstring& path,
                               const std::string& expected_sha256 = std::string());

// 校验发布页 URL 是否属于本仓库官方 HTTPS 页面，不合法时调用方应回退到默认发布页。
bool IsAllowedReleasePageUrl(const std::wstring& url);

// 进程退出时通知后台更新任务中止，避免退出期间继续写缓存或回发消息。
void CancelPendingUpdateTasks();

// Legacy manual-check entry (tools_misc OpenUpdatePage): async + forced refresh.
void CheckForUpdates(HWND owner);

// Register the App message window that owns the kMsgUpdate* handlers.
// Manual-check entry points live in the settings window / help dialog, whose
// WndProc does not handle kMsgUpdateCheckDone — posting the result there made
// 「检查更新」 appear to do nothing at all. The App calls this once after its
// message window is created; CheckForUpdates then targets it regardless of
// which window triggered the check.
void SetUpdateResultWindow(HWND hwnd);
// Returns the registered result window, falling back to `fallback` when unset.
HWND UpdateResultWindow(HWND fallback);
