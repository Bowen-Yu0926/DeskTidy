#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "desktop_icon_fingerprint.h"

struct DesktopItem {
  std::wstring path;
  std::wstring name;
  bool is_link = false;
  // Icon-content fingerprint (mtime/size/attrs, plus .lnk target/icon
  // stat — see desktop_icon_fingerprint.h). 0 = unknown (namespace
  // items / no stat available). A known change at the same path breaks
  // identity equality so the icon actually reloads (AUDIT4 A5).
  uint64_t icon_fingerprint = 0;
};

// Fingerprint from stat fields the caller already has (WIN32_FIND_DATA /
// WIN32_FILE_ATTRIBUTE_DATA), resolving the .lnk target/icon file when
// path is a shortcut (cached 30s per path+own-stat). 0 when unresolvable
// and no stat was supplied.
uint64_t DesktopIconFingerprintFromStat(const std::wstring& path,
                                        uint64_t mtime_quad,
                                        uint64_t size_bytes,
                                        uint32_t attributes);
// Fingerprint by stating path now. 0 when the path cannot be stated
// (shell namespace items, vanished files).
uint64_t DesktopIconFingerprintForPath(const std::wstring& path);

// Path (case/slash) + name + is_link + icon fingerprint — used to skip
// fence/public icon reloads.
bool DesktopItemIdentityEqual(const DesktopItem& a, const DesktopItem& b);
bool DesktopItemListsIdentityEqual(const std::vector<DesktopItem>& a,
                                   const std::vector<DesktopItem>& b);

// User desktop + Public desktop (.lnk / files / folders). Skips hidden system clutter.
// Owning copy — safe across helpers / workers / long-lived storage, and safe to
// hold while another thread invalidates the cache. Warm 2.5s cache inside.
std::vector<DesktopItem> ScanDesktopItems();

// Drop the cached scan so the next ScanDesktopItems re-reads the desktop
// (call after file create/delete/move, or after organize).
void InvalidateDesktopScanCache();

// Resolve .lnk/.url shell display name with path+mtime cache (avoids repeated
// SHGetFileInfo on scan/refresh storms). stem_fallback used when shell fails.
std::wstring ResolveCachedLinkDisplayName(const std::wstring& path,
                                          const std::wstring& stem_fallback,
                                          ULONGLONG mtime_quad);

// High-res shell icon (Jumbo/ExtraLarge when available). Caller DestroyIcon.
HICON LoadItemIcon(const std::wstring& path, int size_px = 48);

// True when the process-wide master cache already holds this path@size.
bool ItemIconCached(const std::wstring& path, int size_px);

// Posted to App message hwnd when STA preload finishes (fill missing icons).
constexpr UINT kDeskTidyMsgIconsPreloaded = WM_APP + 55;

// Queue cold icons on a dedicated STA worker (single-threaded — shell
// extensions are not safe on ephemeral thread pools). When the batch finishes,
// PostMessage(notify, done_msg, 0, 0) if notify is set.
void PreloadIconsAsync(const std::vector<std::pair<std::wstring, int>>& jobs,
                       HWND notify = nullptr, UINT done_msg = 0);

// Find DeskTidy message HWND and queue cold icons (fence zoom / view mode).
void PreloadIconsNotifyApp(const std::vector<std::pair<std::wstring, int>>& jobs);

// Legacy name: enqueue on the STA worker (non-blocking). Prefer Async + notify.
void PreloadIconsParallel(const std::vector<std::pair<std::wstring, int>>& jobs);
void ShutdownIconPreloadWorker();
