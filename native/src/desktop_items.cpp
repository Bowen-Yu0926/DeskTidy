#include "desktop_items.h"

#include "lifecycle_guard.h"
#include "log.h"

#include "namespace_icons.h"
#include "organize.h"
#include "paths_util.h"

#include <CommCtrl.h>
#include <ShlObj.h>
#include <Shellapi.h>
#include <Shobjidl.h>
#include <commoncontrols.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <list>
#include <mutex>
#include <objbase.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

#ifndef SHIL_LARGE
#define SHIL_LARGE 0x0
#endif
#ifndef SHIL_SMALL
#define SHIL_SMALL 0x1
#endif
#ifndef SHIL_EXTRALARGE
#define SHIL_EXTRALARGE 0x2
#endif
#ifndef SHIL_SYSSMALL
#define SHIL_SYSSMALL 0x3
#endif
#ifndef SHIL_JUMBO
#define SHIL_JUMBO 0x4
#endif

bool EndsWithIgnoreCase(const std::wstring& s, const wchar_t* suffix) {
  const size_t n = wcslen(suffix);
  if (s.size() < n) {
    return false;
  }
  return _wcsicmp(s.c_str() + (s.size() - n), suffix) == 0;
}

// 2.5s scan cache (Python _SCAN_CACHE_TTL_S).
// Guarded by g_scan_mu: the organize worker thread scans while the UI thread
// may invalidate/rebuild the same vector — unguarded this corrupted the heap.
constexpr ULONGLONG kScanCacheTtlMs = 2500;
std::mutex g_scan_mu;
ULONGLONG g_scan_tick = 0;
bool g_scan_valid = false;
std::vector<DesktopItem> g_scan_cache;

std::wstring ScanDedupKey(const std::wstring& path);

void AppendFolder(const std::wstring& folder,
                  const std::vector<std::wstring>& excludes,
                  std::vector<DesktopItem>* out) {
  if (folder.empty()) {
    return;
  }
  // Excludes are resolved once per scan by the caller: this runs for the user
  // desktop AND public desktop, so loading prefs here read+parsed the same file
  // twice on every scan.
  const std::wstring prefix =
      (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/'))
          ? folder
          : (folder + L"\\");
  const std::wstring pattern = prefix + L"*";
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(LongPathForWin32(pattern).c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return;
  }
  do {
    if (fd.cFileName[0] == L'.' &&
        (fd.cFileName[1] == L'\0' ||
         (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
      continue;
    }
    // Desktop-scan visibility hides only genuinely-transient entries (dot / ~ /
    // ~$ / office locks) plus the user's own exclude_patterns. The broader
    // portal temp set (.part/.wbk/.asd/…) is deliberately NOT applied here — a
    // user-visible partial download or a folder named "DeskTidy" must not
    // vanish from every fence/float/dock. The full IsPortalEntryExcluded set is
    // applied later, at organize/portal time.
    if (IsDesktopEntryHidden(fd.cFileName)) {
      continue;
    }
    bool excluded = false;
    for (const auto& pat : excludes) {
      if (NameMatchesExclude(fd.cFileName, pat)) {
        excluded = true;
        break;
      }
    }
    if (excluded) {
      continue;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) {
      continue;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
          !EndsWithIgnoreCase(fd.cFileName, L".lnk")) {
        continue;
      }
    }
    DesktopItem item;
    item.path = prefix + fd.cFileName;
    item.name = fd.cFileName;
    item.is_link = EndsWithIgnoreCase(item.name, L".lnk") ||
                   EndsWithIgnoreCase(item.name, L".url");
    // Icon fingerprint from the FindData stat we already have (no extra
    // stat on the scan path); .lnk additionally mixes its target/icon
    // file stat inside the helper (30s-cached resolution).
    {
      ULARGE_INTEGER mtime{};
      mtime.LowPart = fd.ftLastWriteTime.dwLowDateTime;
      mtime.HighPart = fd.ftLastWriteTime.dwHighDateTime;
      ULARGE_INTEGER size{};
      size.LowPart = fd.nFileSizeLow;
      size.HighPart = fd.nFileSizeHigh;
      item.icon_fingerprint = DesktopIconFingerprintFromStat(
          item.path, mtime.QuadPart, size.QuadPart, fd.dwFileAttributes);
    }
    // SHGetFileInfo(DISPLAYNAME) is ~1–5ms per call. Ordinary files keep the
    // FindFirst name (Fences-class); only resolve shell display names for
    // shortcuts / internet shortcuts where the caption differs from the file.
    // Cache by path + FindData mtime so scan-cache misses don't re-query every
    // paste/notify storm.
    if (item.is_link) {
      if (EndsWithIgnoreCase(item.name, L".lnk") && item.name.size() > 4) {
        item.name.resize(item.name.size() - 4);
      } else if (EndsWithIgnoreCase(item.name, L".url") &&
                 item.name.size() > 4) {
        item.name.resize(item.name.size() - 4);
      }
      ULARGE_INTEGER mtime{};
      mtime.LowPart = fd.ftLastWriteTime.dwLowDateTime;
      mtime.HighPart = fd.ftLastWriteTime.dwHighDateTime;
      item.name =
          ResolveCachedLinkDisplayName(item.path, item.name, mtime.QuadPart);
    }
    out->push_back(std::move(item));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

std::wstring ScanDedupKey(const std::wstring& path) {
  std::wstring key = path;
  for (auto& c : key) {
    if (c == L'/') {
      c = L'\\';
    } else if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  return key;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
  if (IsEqualGUID(id, FOLDERID_Desktop)) {
    static const std::wstring s_user_desktop = []() {
      PWSTR p = nullptr;
      if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) || !p) {
        return std::wstring{};
      }
      std::wstring out = p;
      CoTaskMemFree(p);
      return out;
    }();
    return s_user_desktop;
  }
  if (IsEqualGUID(id, FOLDERID_PublicDesktop)) {
    static const std::wstring s_pub_desktop = []() {
      PWSTR p = nullptr;
      if (FAILED(SHGetKnownFolderPath(FOLDERID_PublicDesktop, 0, nullptr, &p)) ||
          !p) {
        return std::wstring{};
      }
      std::wstring out = p;
      CoTaskMemFree(p);
      return out;
    }();
    return s_pub_desktop;
  }
  PWSTR p = nullptr;
  if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &p)) || !p) {
    return {};
  }
  std::wstring out = p;
  CoTaskMemFree(p);
  return out;
}

HICON IconFromImageList(int shil, int index) {
  IImageList* list = nullptr;
  if (FAILED(SHGetImageList(shil, IID_IImageList,
                            reinterpret_cast<void**>(&list))) ||
      !list) {
    return nullptr;
  }
  HICON icon = nullptr;
  list->GetIcon(index, ILD_TRANSPARENT, &icon);
  list->Release();
  return icon;
}

// Explorer-class extract: IShellItemImageFactory picks the right .ico frame for
// the requested pixel size (avoids Jumbo→DrawIconEx→GDI+ soft downscale).
HICON IconFromShellItemFactory(const std::wstring& path, int size_px) {
  if (path.empty() || size_px <= 0) {
    return nullptr;
  }
  IShellItem* item = nullptr;
  HRESULT hr = SHCreateItemFromParsingName(path.c_str(), nullptr,
                                           IID_PPV_ARGS(&item));
  if (FAILED(hr) || !item) {
    return nullptr;
  }
  IShellItemImageFactory* factory = nullptr;
  hr = item->QueryInterface(IID_PPV_ARGS(&factory));
  item->Release();
  if (FAILED(hr) || !factory) {
    return nullptr;
  }
  // Exact cell size via the shell's own scaler (Explorer parity). ICONONLY
  // avoids document thumbnails. Fall back to BIGGERSIZEOK if the exact size
  // cannot be produced (rare).
  const int req = (std::max)(16, (std::min)(256, size_px));
  SIZE sz{req, req};
  HBITMAP hbmp = nullptr;
  hr = factory->GetImage(sz, SIIGBF_ICONONLY, &hbmp);
  if (FAILED(hr) || !hbmp) {
    hr = factory->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
  }
  factory->Release();
  if (FAILED(hr) || !hbmp) {
    return nullptr;
  }
  BITMAP bm{};
  if (GetObjectW(hbmp, sizeof(bm), &bm) != sizeof(bm) || bm.bmWidth <= 0 ||
      bm.bmHeight <= 0) {
    DeleteObject(hbmp);
    return nullptr;
  }
  // Fill the 1bpp AND-mask all-opaque (0 = opaque). CreateBitmap with nullptr
  // leaves the bits uninitialized; if they land all-1 the icon is fully
  // transparent and renders blank on some machines. The 32bpp alpha channel
  // then drives the real transparency.
  const size_t stride_bytes =
      static_cast<size_t>(((bm.bmWidth + 15) / 16) * 2);
  std::vector<BYTE> zero_mask(
      stride_bytes * static_cast<size_t>(bm.bmHeight), 0);
  HBITMAP mask =
      CreateBitmap(bm.bmWidth, bm.bmHeight, 1, 1, zero_mask.data());
  if (!mask) {
    DeleteObject(hbmp);
    return nullptr;
  }
  ICONINFO ii{};
  ii.fIcon = TRUE;
  ii.hbmColor = hbmp;
  ii.hbmMask = mask;
  HICON icon = CreateIconIndirect(&ii);
  DeleteObject(hbmp);
  DeleteObject(mask);
  return icon;
}

// Snap the continuous icon_zoom (70%..160%) to a fixed set of standard sizes,
// so the process-wide cache cannot grow unboundedly as the zoom changes.
int IconSizeBucket(int size_px) {
  static constexpr int kBuckets[] = {16,  20,  24,  28,  32,  40,  48,
                                     56,  64,  80,  96,  128, 192, 256};
  int best = kBuckets[0];
  int best_d = size_px > best ? size_px - best : best - size_px;
  for (int b : kBuckets) {
    const int d = size_px > b ? size_px - b : b - size_px;
    if (d < best_d) {
      best_d = d;
      best = b;
    }
  }
  return best;
}

// Process-wide master icon cache: maps "lowerpath@bucket" -> already-trimmed
// master HICON. Callers only ever receive a CopyIcon() clone and keep
// DestroyIcon() ownership semantics unchanged. Mutex-guarded so
// PreloadIconsParallel can fill it from worker threads.
//
// Bounded LRU (audit #17): at most kMaxMasterIconCacheEntries masters; the
// list holds keys most-recently-used first, and inserting past the cap evicts
// from the least-recently-used tail (DestroyIcon). Previously the cap evicted
// an arbitrary quarter of the hash map, which could drop icons that were on
// screen and keep long-dead ones — the next refresh then re-extracted the
// visible set through the shell.
constexpr size_t kMaxMasterIconCacheEntries = 1024;
struct MasterIconEntry {
  HICON icon = nullptr;
  // Icon-content fingerprint at extraction time (A5). A cache hit is
  // only served while the file's current fingerprint still matches;
  // 0 = unknown at extraction (namespace/vanished), served as before.
  uint64_t fingerprint = 0;
  std::list<std::wstring>::iterator lru_it;
};
std::unordered_map<std::wstring, MasterIconEntry> g_master_icon_cache;
std::list<std::wstring> g_master_icon_lru;  // front = MRU, back = LRU
std::mutex g_master_icon_cache_mutex;

// Caller must hold g_master_icon_cache_mutex.
void TouchMasterIconLocked(
    std::unordered_map<std::wstring, MasterIconEntry>::iterator it) {
  if (it->second.lru_it != g_master_icon_lru.begin()) {
    g_master_icon_lru.splice(g_master_icon_lru.begin(), g_master_icon_lru,
                             it->second.lru_it);
  }
}

// Caller must hold g_master_icon_cache_mutex. Evict LRU entries until the
// cache is within its cap.
void TrimMasterIconCacheLocked() {
  while (g_master_icon_cache.size() > kMaxMasterIconCacheEntries &&
         !g_master_icon_lru.empty()) {
    const std::wstring victim = g_master_icon_lru.back();
    g_master_icon_lru.pop_back();
    const auto it = g_master_icon_cache.find(victim);
    if (it != g_master_icon_cache.end()) {
      if (it->second.icon) {
        DestroyIcon(it->second.icon);
      }
      g_master_icon_cache.erase(it);
    }
  }
}

// Caller must hold g_master_icon_cache_mutex. Drop one entry (stale
// fingerprint) so the next load re-extracts through the shell.
void EraseMasterIconLocked(
    std::unordered_map<std::wstring, MasterIconEntry>::iterator it) {
  g_master_icon_lru.erase(it->second.lru_it);
  if (it->second.icon) {
    DestroyIcon(it->second.icon);
  }
  g_master_icon_cache.erase(it);
}

void DestroyMasterIconCache() {
  std::lock_guard<std::mutex> lk(g_master_icon_cache_mutex);
  for (auto& kv : g_master_icon_cache) {
    if (kv.second.icon) {
      DestroyIcon(kv.second.icon);
    }
  }
  g_master_icon_cache.clear();
  g_master_icon_lru.clear();
}

}  // namespace

std::wstring ResolveCachedLinkDisplayName(const std::wstring& path,
                                          const std::wstring& stem_fallback,
                                          ULONGLONG mtime_quad) {
  const std::wstring dkey =
      ScanDedupKey(path) + L"@" + std::to_wstring(mtime_quad);
  static std::mutex s_disp_mu;
  static std::unordered_map<std::wstring, std::wstring> s_disp_cache;
  {
    std::lock_guard<std::mutex> lk(s_disp_mu);
    auto hit = s_disp_cache.find(dkey);
    if (hit != s_disp_cache.end()) {
      return hit->second;
    }
  }
  std::wstring name = stem_fallback;
  SHFILEINFOW sfi{};
  if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_DISPLAYNAME) &&
      sfi.szDisplayName[0] != L'\0') {
    name = sfi.szDisplayName;
  }
  std::lock_guard<std::mutex> lk(s_disp_mu);
  if (s_disp_cache.size() > 2048) {
    s_disp_cache.clear();
  }
  s_disp_cache.emplace(dkey, name);
  return name;
}

namespace {

bool IsRemoteOrUncPath(const std::wstring& path) {
  if (path.size() >= 2 &&
      ((path[0] == L'\\' && path[1] == L'\\') ||
       (path[0] == L'/' && path[1] == L'/'))) {
    // 放行 \\?\C:\ 本地长路径前缀；拦截 \\server\share 与 \\?\UNC\...
    if (path.size() >= 6 && (path[2] == L'?' || path[2] == L'.') &&
        path[3] == L'\\' && path[5] == L':') {
      wchar_t root[4] = {path[4], L':', L'\\', L'\0'};
      return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    return true;
  }
  if (path.size() >= 2 && path[1] == L':') {
    wchar_t root[4] = {path[0], L':', L'\\', L'\0'};
    return GetDriveTypeW(root) == DRIVE_REMOTE;
  }
  return false;
}

uint64_t StatFingerprint(const std::wstring& path) {
  if (path.empty() || IsRemoteOrUncPath(path)) {
    return 0;
  }
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(LongPathForWin32(path).c_str(),
                            GetFileExInfoStandard, &fad)) {
    return 0;
  }
  ULARGE_INTEGER mtime{};
  mtime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
  mtime.HighPart = fad.ftLastWriteTime.dwHighDateTime;
  ULARGE_INTEGER size{};
  size.LowPart = fad.nFileSizeLow;
  size.HighPart = fad.nFileSizeHigh;
  return iconfp::FromStat(mtime.QuadPart, size.QuadPart,
                          fad.dwFileAttributes);
}

std::wstring ExpandEnv(const std::wstring& in) {
  if (in.find(L'%') == std::wstring::npos) return in;
  const DWORD need = ExpandEnvironmentStringsW(in.c_str(), nullptr, 0);
  if (need == 0) return in;
  std::wstring out(need, L'\0');
  const DWORD got =
      ExpandEnvironmentStringsW(in.c_str(), out.data(), need);
  if (got == 0 || got > need) return in;
  out.resize(got - 1);
  return out;
}

// .lnk target + icon-location stat fingerprint. An app update that swaps
// the target exe's icon (or a retargeted shortcut whose .lnk bytes were
// rewritten with preserved timestamps) changes this even when the .lnk
// file's own stat does not move. 0 when nothing resolves.
uint64_t ResolveLinkTargetFingerprint(const std::wstring& path) {
  const HRESULT com_hr =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool com_owned = com_hr == S_OK || com_hr == S_FALSE;
  uint64_t combined = 0;
  IShellLinkW* link = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr,
                                 CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
      link) {
    IPersistFile* persist = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persist))) && persist) {
      if (SUCCEEDED(persist->Load(LongPathForWin32(path).c_str(),
                                  STGM_READ))) {
        std::vector<wchar_t> buf(32768, L'\0');
        if (SUCCEEDED(link->GetPath(buf.data(),
                                    static_cast<int>(buf.size()), nullptr,
                                    0)) &&
            buf[0] != L'\0') {
          combined = iconfp::Combine(
              combined, StatFingerprint(ExpandEnv(buf.data())));
        }
        int icon_index = 0;
        std::fill(buf.begin(), buf.end(), L'\0');
        if (SUCCEEDED(link->GetIconLocation(
                buf.data(), static_cast<int>(buf.size()), &icon_index)) &&
            buf[0] != L'\0') {
          combined = iconfp::Combine(
              combined, StatFingerprint(ExpandEnv(buf.data())));
          combined = iconfp::Combine(
              combined, iconfp::Mix(iconfp::kSeed,
                                    static_cast<uint64_t>(
                                        static_cast<int64_t>(icon_index))));
        }
      }
      persist->Release();
    }
    link->Release();
  }
  if (com_owned) {
    CoUninitialize();
  }
  return combined;
}

}  // namespace

uint64_t DesktopIconFingerprintFromStat(const std::wstring& path,
                                        uint64_t mtime_quad,
                                        uint64_t size_bytes,
                                        uint32_t attributes) {
  const uint64_t own = iconfp::FromStat(mtime_quad, size_bytes, attributes);
  if (!EndsWithIgnoreCase(path, L".lnk")) {
    return own;
  }
  // Resolving a shortcut (COM + target stat) per scan per .lnk would
  // tax every refresh; cache the combined fingerprint per path+own-stat
  // for 30s. A target-only change therefore surfaces within 30s + the
  // next refresh, instead of never (the A5 bug) — and a .lnk rewrite
  // (own stat moves) invalidates immediately.
  struct LinkFpEntry {
    uint64_t own = 0;
    uint64_t combined = 0;
    ULONGLONG tick = 0;
  };
  static std::mutex s_link_mu;
  static std::unordered_map<std::wstring, LinkFpEntry> s_link_cache;
  const std::wstring key = ScanDedupKey(path);
  const ULONGLONG now = GetTickCount64();
  {
    std::lock_guard<std::mutex> lk(s_link_mu);
    const auto hit = s_link_cache.find(key);
    if (hit != s_link_cache.end() && hit->second.own == own &&
        now - hit->second.tick < 30000) {
      return hit->second.combined;
    }
  }
  const uint64_t combined =
      iconfp::Combine(own, ResolveLinkTargetFingerprint(path));
  std::lock_guard<std::mutex> lk(s_link_mu);
  if (s_link_cache.size() > 2048) {
    s_link_cache.clear();
  }
  s_link_cache[key] = LinkFpEntry{own, combined, now};
  return combined;
}

uint64_t DesktopIconFingerprintForPath(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (path.empty() ||
      !GetFileAttributesExW(LongPathForWin32(path).c_str(),
                            GetFileExInfoStandard, &fad)) {
    return 0;
  }
  ULARGE_INTEGER mtime{};
  mtime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
  mtime.HighPart = fad.ftLastWriteTime.dwHighDateTime;
  ULARGE_INTEGER size{};
  size.LowPart = fad.nFileSizeLow;
  size.HighPart = fad.nFileSizeHigh;
  return DesktopIconFingerprintFromStat(path, mtime.QuadPart, size.QuadPart,
                                        fad.dwFileAttributes);
}

static uint64_t g_scan_gen = 0;

std::vector<DesktopItem> ScanDesktopItems() {
  const ULONGLONG now = GetTickCount64();
  uint64_t start_gen = 0;
  {
    // Fast path: warm cache hit returns a copy, never the shared vector.
    std::lock_guard<std::mutex> lk(g_scan_mu);
    if (g_scan_valid && now - g_scan_tick < kScanCacheTtlMs) {
      return g_scan_cache;
    }
    start_gen = g_scan_gen;
  }

  // Build outside the lock: the FS walk is slow and must not block a UI thread
  // that only wants a cached read.
  std::vector<DesktopItem> items;
  // One excludes lookup for the whole scan (shared by both desktop folders).
  const std::vector<std::wstring> excludes = LoadExcludePatterns();
  AppendFolder(KnownFolder(FOLDERID_Desktop), excludes, &items);
  AppendFolder(KnownFolder(FOLDERID_PublicDesktop), excludes, &items);
  // Hosted This PC / Recycle Bin shortcuts (Python .public_system).
  AppendPublicSystemItems(&items);

  std::sort(items.begin(), items.end(),
            [](const DesktopItem& a, const DesktopItem& b) {
              return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
            });
  // O(n) path dedupe (was nested O(n²) _wcsicmp walk).
  std::unordered_set<std::wstring> seen;
  seen.reserve(items.size() * 2 + 8);
  std::vector<DesktopItem> unique;
  unique.reserve(items.size());
  for (auto& it : items) {
    if (!seen.insert(ScanDedupKey(it.path)).second) {
      continue;
    }
    unique.push_back(std::move(it));
  }
  {
    std::lock_guard<std::mutex> lk(g_scan_mu);
    if (g_scan_gen == start_gen) {
      g_scan_cache = unique;
      g_scan_tick = now;
      g_scan_valid = true;
    }
  }
  return unique;
}

void InvalidateDesktopScanCache() {
  std::lock_guard<std::mutex> lk(g_scan_mu);
  ++g_scan_gen;
  g_scan_cache.clear();
  g_scan_tick = 0;
  g_scan_valid = false;
  // Do NOT clear g_master_icon_cache here — entries are fingerprint-
  // validated on use (A5), so a changed file re-extracts while unchanged
  // icons stay warm. Clearing it made every refresh reload all icons
  // (hundreds of ms of ShellItemImageFactory).
}

// P2-18: crop sparse shell jumbo padding (Python _trim_icon_padding).
HICON TrimIconTransparentPadding(HICON src) {
  if (!src) {
    return nullptr;
  }
  ICONINFO ii{};
  if (!GetIconInfo(src, &ii)) {
    return src;
  }
  BITMAP bm{};
  if (!ii.hbmColor || !GetObjectW(ii.hbmColor, sizeof(bm), &bm) ||
      bm.bmWidth < 48 || bm.bmHeight < 48) {
    if (ii.hbmColor) {
      DeleteObject(ii.hbmColor);
    }
    if (ii.hbmMask) {
      DeleteObject(ii.hbmMask);
    }
    return src;
  }
  const int w = bm.bmWidth;
  const int h = bm.bmHeight;
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;  // top-down
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  std::vector<BYTE> bits(static_cast<size_t>(w) * h * 4);
  HDC hdc = GetDC(nullptr);
  const int got =
      GetDIBits(hdc, ii.hbmColor, 0, h, bits.data(), &bmi, DIB_RGB_COLORS);
  ReleaseDC(nullptr, hdc);
  if (got != h) {
    DeleteObject(ii.hbmColor);
    if (ii.hbmMask) {
      DeleteObject(ii.hbmMask);
    }
    return src;
  }
  constexpr BYTE kAlphaMin = 16;
  int minx = w, miny = h, maxx = -1, maxy = -1;
  for (int y = 0; y < h; ++y) {
    const BYTE* row = bits.data() + static_cast<size_t>(y) * w * 4;
    for (int x = 0; x < w; ++x) {
      if (row[x * 4 + 3] > kAlphaMin) {
        if (x < minx) {
          minx = x;
        }
        if (x > maxx) {
          maxx = x;
        }
        if (y < miny) {
          miny = y;
        }
        if (y > maxy) {
          maxy = y;
        }
      }
    }
  }
  if (maxx < 0) {
    DeleteObject(ii.hbmColor);
    if (ii.hbmMask) {
      DeleteObject(ii.hbmMask);
    }
    return src;
  }
  const int bw = maxx - minx + 1;
  const int bh = maxy - miny + 1;
  const int canvas = w * h;
  if (bw * bh >= canvas * 0.40 && bw >= w * 7 / 10 && bh >= h * 7 / 10) {
    DeleteObject(ii.hbmColor);
    if (ii.hbmMask) {
      DeleteObject(ii.hbmMask);
    }
    return src;
  }
  const int margin = 1;
  const int x0 = (std::max)(0, minx - margin);
  const int y0 = (std::max)(0, miny - margin);
  const int x1 = (std::min)(w, maxx + 1 + margin);
  const int y1 = (std::min)(h, maxy + 1 + margin);
  const int cw = (std::max)(1, x1 - x0);
  const int ch = (std::max)(1, y1 - y0);

  BITMAPINFO out_bmi{};
  out_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  out_bmi.bmiHeader.biWidth = cw;
  out_bmi.bmiHeader.biHeight = -ch;
  out_bmi.bmiHeader.biPlanes = 1;
  out_bmi.bmiHeader.biBitCount = 32;
  out_bmi.bmiHeader.biCompression = BI_RGB;
  void* out_bits = nullptr;
  HDC screen = GetDC(nullptr);
  HBITMAP color = CreateDIBSection(screen, &out_bmi, DIB_RGB_COLORS, &out_bits,
                                   nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!color || !out_bits) {
    if (color) {
      DeleteObject(color);
    }
    DeleteObject(ii.hbmColor);
    if (ii.hbmMask) {
      DeleteObject(ii.hbmMask);
    }
    return src;
  }
  auto* dst = static_cast<BYTE*>(out_bits);
  for (int y = 0; y < ch; ++y) {
    const BYTE* src_row =
        bits.data() + static_cast<size_t>(y0 + y) * w * 4 + x0 * 4;
    BYTE* dst_row = dst + static_cast<size_t>(y) * cw * 4;
    memcpy(dst_row, src_row, static_cast<size_t>(cw) * 4);
  }
  // 1-bit mask from alpha (CreateBitmap 要求扫描线按 WORD 2字节对齐).
  const int mask_stride = ((cw + 15) / 16) * 2;
  std::vector<BYTE> mask_bits(static_cast<size_t>(mask_stride) * ch, 0xFF);
  for (int y = 0; y < ch; ++y) {
    const BYTE* row = dst + static_cast<size_t>(y) * cw * 4;
    for (int x = 0; x < cw; ++x) {
      if (row[x * 4 + 3] > kAlphaMin) {
        const int byte_i = x / 8;
        const int bit = 7 - (x % 8);
        mask_bits[static_cast<size_t>(y) * mask_stride + byte_i] &=
            static_cast<BYTE>(~(1 << bit));
      }
    }
  }
  HBITMAP mask = CreateBitmap(cw, ch, 1, 1, mask_bits.data());
  DeleteObject(ii.hbmColor);
  if (ii.hbmMask) {
    DeleteObject(ii.hbmMask);
  }
  if (!mask) {
    DeleteObject(color);
    return src;
  }
  ICONINFO out{};
  out.fIcon = TRUE;
  out.hbmColor = color;
  out.hbmMask = mask;
  HICON trimmed = CreateIconIndirect(&out);
  DeleteObject(color);
  DeleteObject(mask);
  if (!trimmed) {
    return src;
  }
  DestroyIcon(src);
  return trimmed;
}

std::wstring IconCacheKey(const std::wstring& path, int size_px) {
  // Encode the source tier (JUMBO vs ExtraLarge) into the key: IconSizeBucket
  // maps 36..44 into the same "40" bucket, so 39px (ExtraLarge) and 44px
  // (JUMBO) would otherwise collide and a 44px request could hit a 48px master
  // then upscale it back — the exact blur we removed.
  const bool jumbo_source = size_px >= 40;
  return ScanDedupKey(path) + L"@" + std::to_wstring(IconSizeBucket(size_px)) +
         (jumbo_source ? L"j" : L"x");
}

HICON LoadItemIcon(const std::wstring& path, int size_px) {
  if (path.empty()) {
    return nullptr;
  }

  const std::wstring key = IconCacheKey(path, size_px);
  // A5: validate the master against the file's current icon fingerprint
  // (one stat; .lnk target resolution is 30s-cached). Same path with a
  // changed body/target must re-extract, not serve the stale bitmap
  // until restart. Unknown fingerprint (0) keeps serving the cache.
  const uint64_t fingerprint = DesktopIconFingerprintForPath(path);
  {
    std::lock_guard<std::mutex> lk(g_master_icon_cache_mutex);
    const auto hit = g_master_icon_cache.find(key);
    if (hit != g_master_icon_cache.end()) {
      if (!iconfp::ProvesChange(hit->second.fingerprint, fingerprint)) {
        TouchMasterIconLocked(hit);
        return CopyIcon(hit->second.icon);
      }
      EraseMasterIconLocked(hit);  // stale: fall through to re-extract
    }
  }

  HICON master = nullptr;
  // 1) Same pipeline Explorer uses for per-pixel icon views.
  master = IconFromShellItemFactory(path, size_px);

  if (!master) {
    SHFILEINFOW sfi{};
    const DWORD_PTR ok = SHGetFileInfoW(
        path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX);
    if (!ok) {
      // Fallback: stock large/small icon (often soft on HiDPI).
      UINT flags = SHGFI_ICON | SHGFI_LARGEICON;
      if (size_px < 28) {
        flags = SHGFI_ICON | SHGFI_SMALLICON;
      }
      if (!SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), flags)) {
        return nullptr;
      }
      master = TrimIconTransparentPadding(sfi.hIcon);
    } else {
      // Jumbo + trim: last resort when ShellItemImageFactory is unavailable.
      const int order[] = {
          size_px >= 40 ? SHIL_JUMBO : SHIL_EXTRALARGE,
          SHIL_JUMBO,
          SHIL_EXTRALARGE,
          SHIL_LARGE,
          SHIL_SMALL,
      };
      for (int shil : order) {
        HICON icon = IconFromImageList(shil, sfi.iIcon);
        if (icon) {
          master = TrimIconTransparentPadding(icon);
          break;
        }
      }
      if (!master) {
        UINT flags = SHGFI_ICON | SHGFI_LARGEICON;
        if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), flags)) {
          master = TrimIconTransparentPadding(sfi.hIcon);
        }
      }
    }
  }

  if (!master) {
    std::wstring lower = path;
    for (auto& ch : lower) {
      ch = towlower(ch);
    }
    if (lower.find(L"desktidy") != std::wstring::npos) {
      HICON app_ico = static_cast<HICON>(LoadImageW(
          GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
          size_px, size_px, LR_DEFAULTCOLOR));
      if (app_ico) {
        master = TrimIconTransparentPadding(app_ico);
      }
    }
  }

  if (!master) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lk(g_master_icon_cache_mutex);
    const auto existing = g_master_icon_cache.find(key);
    if (existing != g_master_icon_cache.end() &&
        !iconfp::ProvesChange(existing->second.fingerprint, fingerprint)) {
      // Another worker already cached this icon — drop our duplicate.
      DestroyIcon(master);
      TouchMasterIconLocked(existing);
      return CopyIcon(existing->second.icon);
    }
    if (existing != g_master_icon_cache.end()) {
      EraseMasterIconLocked(existing);  // stale entry from before the change
    }
    g_master_icon_lru.push_front(key);
    MasterIconEntry entry;
    entry.icon = master;
    entry.fingerprint = fingerprint;
    entry.lru_it = g_master_icon_lru.begin();
    g_master_icon_cache.emplace(key, entry);
    // LRU cap: evict least-recently-used masters (never the just-inserted
    // MRU head unless the cap were 0). Clearing the whole map instead made
    // the next refresh re-extract every icon through the shell, which is
    // the churn the cache exists to prevent.
    TrimMasterIconCacheLocked();
    return CopyIcon(master);
  }
}

bool ItemIconCached(const std::wstring& path, int size_px) {
  if (path.empty()) {
    return false;
  }
  const std::wstring key = IconCacheKey(path, size_px);
  uint64_t cached_fingerprint = 0;
  {
    std::lock_guard<std::mutex> lk(g_master_icon_cache_mutex);
    const auto hit = g_master_icon_cache.find(key);
    if (hit == g_master_icon_cache.end()) {
      return false;
    }
    cached_fingerprint = hit->second.fingerprint;
  }
  // A stale master counts as not cached, so callers route through the
  // preload/re-extract path instead of painting the old icon (A5).
  return !iconfp::ProvesChange(cached_fingerprint,
                               DesktopIconFingerprintForPath(path));
}

namespace {

struct IconPreloadBatch {
  std::vector<std::pair<std::wstring, int>> jobs;
  HWND notify = nullptr;
  UINT done_msg = 0;
};

std::mutex g_icon_worker_mu;
std::condition_variable g_icon_worker_cv;
std::deque<IconPreloadBatch> g_icon_worker_q;
std::thread g_icon_worker;
bool g_icon_worker_started = false;
std::atomic<bool> g_icon_worker_stop{false};

void IconWorkerMain() {
  // Dedicated STA: shell extensions often assume apartment COM. Keep ONE
  // long-lived thread — ephemeral pools crashed with 0xc0000374.
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  for (;;) {
    IconPreloadBatch batch;
    {
      std::unique_lock<std::mutex> lk(g_icon_worker_mu);
      g_icon_worker_cv.wait(lk, [] {
        return g_icon_worker_stop || !g_icon_worker_q.empty();
      });
      if (g_icon_worker_stop && g_icon_worker_q.empty()) {
        break;
      }
      batch = std::move(g_icon_worker_q.front());
      g_icon_worker_q.pop_front();
    }
    for (const auto& item : batch.jobs) {
      if (g_icon_worker_stop) {
        break;
      }
      HICON icon = LoadItemIcon(item.first, item.second);
      if (icon) {
        DestroyIcon(icon);
      }
    }
    if (!g_icon_worker_stop && batch.notify && batch.done_msg &&
        IsWindow(batch.notify)) {
      PostMessageW(batch.notify, batch.done_msg, 0, 0);
    }
  }
  CoUninitialize();
}

void EnsureIconWorker() {
  std::lock_guard<std::mutex> lk(g_icon_worker_mu);
  if (g_icon_worker_started) {
    return;
  }
  g_icon_worker_stop = false;
  g_icon_worker = std::thread(IconWorkerMain);
  g_icon_worker_started = true;
}

}  // namespace

void PreloadIconsAsync(const std::vector<std::pair<std::wstring, int>>& jobs,
                       HWND notify, UINT done_msg) {
  if (jobs.empty()) {
    if (notify && done_msg && IsWindow(notify)) {
      PostMessageW(notify, done_msg, 0, 0);
    }
    return;
  }
  std::vector<std::pair<std::wstring, int>> cold;
  cold.reserve(jobs.size());
  {
    // De-dupe within the batch first: RefreshDesktopIcons builds this list
    // from every fence + public slot, so the same file commonly appears many
    // times and each duplicate became another shell icon extraction (and,
    // now, another fingerprint stat).
    std::unordered_set<std::wstring> seen;
    seen.reserve(jobs.size() * 2);
    for (const auto& job : jobs) {
      const std::wstring key = IconCacheKey(job.first, job.second);
      if (!seen.insert(key).second) {
        continue;
      }
      uint64_t cached_fingerprint = 0;
      bool cached = false;
      {
        std::lock_guard<std::mutex> lk(g_master_icon_cache_mutex);
        const auto hit = g_master_icon_cache.find(key);
        if (hit != g_master_icon_cache.end()) {
          cached = true;
          cached_fingerprint = hit->second.fingerprint;
          // About to be displayed — count as use so this batch's cold
          // inserts cannot LRU-evict the visible set before the next paint.
          TouchMasterIconLocked(hit);
        }
      }
      if (cached &&
          !iconfp::ProvesChange(cached_fingerprint,
                                DesktopIconFingerprintForPath(job.first))) {
        continue;  // fresh master already cached
      }
      // Cold, or cached-but-stale (A5): (re-)extract on the worker.
      cold.push_back(job);
    }
  }
  if (cold.empty()) {
    if (notify && done_msg && IsWindow(notify)) {
      PostMessageW(notify, done_msg, 0, 0);
    }
    return;
  }
  EnsureIconWorker();
  {
    std::lock_guard<std::mutex> lk(g_icon_worker_mu);
    // Merge into the latest pending batch when possible so fence+public
    // preloads from one RefreshDesktopIcons share a single completion msg.
    if (!g_icon_worker_q.empty() &&
        g_icon_worker_q.back().notify == notify &&
        g_icon_worker_q.back().done_msg == done_msg) {
      // Merge de-duped against what is already pending: repeated
      // RefreshDesktopIcons while the worker is stuck on a slow icon
      // used to append the same jobs again and again (AUDIT4 P2-1).
      auto& pending = g_icon_worker_q.back().jobs;
      std::unordered_set<std::wstring> pending_keys;
      pending_keys.reserve(pending.size() * 2);
      for (const auto& job : pending) {
        pending_keys.insert(IconCacheKey(job.first, job.second));
      }
      for (const auto& job : cold) {
        if (pending_keys.insert(IconCacheKey(job.first, job.second))
                .second) {
          pending.push_back(job);
        }
      }
    } else {
      IconPreloadBatch batch;
      batch.jobs = std::move(cold);
      batch.notify = notify;
      batch.done_msg = done_msg;
      g_icon_worker_q.push_back(std::move(batch));
    }
    // Bound total pending preload work: dropping the oldest pending
    // batches only delays those icons (the next refresh re-enqueues
    // whatever is still cold); it never loses user data. The newest
    // batch is always kept.
    constexpr size_t kMaxPendingPreloadJobs = 8192;
    size_t pending_total = 0;
    for (const auto& batch : g_icon_worker_q) {
      pending_total += batch.jobs.size();
    }
    while (pending_total > kMaxPendingPreloadJobs &&
           g_icon_worker_q.size() > 1) {
      pending_total -= g_icon_worker_q.front().jobs.size();
      g_icon_worker_q.pop_front();
    }
  }
  g_icon_worker_cv.notify_one();
}

void PreloadIconsNotifyApp(
    const std::vector<std::pair<std::wstring, int>>& jobs) {
  HWND msg = FindWindowW(L"DeskTidyNativeMsg", L"DeskTidyNative");
  PreloadIconsAsync(jobs, msg, kDeskTidyMsgIconsPreloaded);
}

void PreloadIconsParallel(const std::vector<std::pair<std::wstring, int>>& jobs) {
  // Non-blocking: UI must not serial-extract shell icons. Completion is best
  // effort without a notify hwnd (next paint/SetItems hits the cache).
  PreloadIconsAsync(jobs, nullptr, 0);
}

void ShutdownIconPreloadWorker() {
  bool was_started = false;
  {
    std::lock_guard<std::mutex> lk(g_icon_worker_mu);
    was_started = g_icon_worker_started;
    if (was_started) {
      g_icon_worker_stop = true;
      g_icon_worker_q.clear();
    }
  }
  bool joined = true;
  if (was_started) {
    g_icon_worker_cv.notify_all();
    if (g_icon_worker.joinable()) {
      // Bounded join (AUDIT4 P1-3): LoadItemIcon can park inside a
      // shell extension / network path indefinitely; exit must not.
      const HANDLE h = static_cast<HANDLE>(g_icon_worker.native_handle());
      const DWORD r =
          h ? WaitForSingleObject(h, lifeguard::kIconWorkerJoinMs)
            : WAIT_TIMEOUT;
      if (r == WAIT_OBJECT_0) {
        g_icon_worker.join();
      } else {
        LogLineA("[shutdown] icon worker join timeout; detaching");
        g_icon_worker.detach();
        joined = false;
      }
    }
    if (joined) {
      std::lock_guard<std::mutex> lk(g_icon_worker_mu);
      g_icon_worker_started = false;
      g_icon_worker_stop = false;
    }
    // On timeout the started/stop flags stay set: the detached worker
    // still owns the queue/cache globals, and the process is exiting.
  }
  if (!joined) {
    return;  // never destroy the cache under a live worker
  }
  // Audit #17: wire the master-cache cleanup into the exit path that already
  // calls this (App shutdown). The master-cache cleanup had zero callers,
  // so up to 1024 master HICONs were only reclaimed by process teardown. The worker
  // is joined above, so no thread can be filling the cache while it is
  // destroyed. Safe to call when the worker never started (direct
  // LoadItemIcon fills) and safe to restart the worker afterwards — the
  // cache simply refills cold.
  DestroyMasterIconCache();
}
