#include "native_cleanup.h"

#include "autostart.h"
#include "file_assoc.h"
#include "log.h"
#include "mist_msg.h"
#include "namespace_icons.h"
#include "paths_util.h"
#include "shell_icons.h"
#include "shell_verbs.h"

#include <Shellapi.h>
#include <ShlObj.h>
#include <TlHelp32.h>

#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

namespace {

bool WipeDirectory(const std::wstring& dir) {
  if (dir.empty() ||
      (dir.find(L"DeskTidyNative") == std::wstring::npos &&
       !IsPortableMode())) {
    return false;
  }
  std::wstring from = dir;
  from.push_back(L'\0');
  from.push_back(L'\0');
  SHFILEOPSTRUCTW op{};
  op.wFunc = FO_DELETE;
  op.pFrom = from.c_str();
  op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOF_ALLOWUNDO;
  return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

void KillOtherNativeInstances() {
  const DWORD self = GetCurrentProcessId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) {
    return;
  }
  std::vector<HANDLE> terminated;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (pe.th32ProcessID == self) {
        continue;
      }
      if (_wcsicmp(pe.szExeFile, L"desktidy_native.exe") != 0 &&
          _wcsicmp(pe.szExeFile, L"deskNote.exe") != 0 &&
          _wcsicmp(pe.szExeFile, L"deskTerm.exe") != 0) {
        continue;
      }
      HANDLE proc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE,
                                pe.th32ProcessID);
      if (!proc) {
        proc = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
      }
      if (proc) {
        TerminateProcess(proc, 0);
        terminated.push_back(proc);
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  // 等待被结束的旧实例退出释放文件句柄，避免后续清理数据目录因占用失败。
  for (HANDLE proc : terminated) {
    WaitForSingleObject(proc, 2000);
    CloseHandle(proc);
  }
}

void RemoveDesktopShortcuts() {
  PWSTR desk = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk)) ||
      !desk) {
    return;
  }
  const std::wstring folder = desk;
  CoTaskMemFree(desk);
  // DeskNote.lnk is (re)created at runtime by SyncDeskNoteShortcuts,
  // so Inno's icon tracking alone can leave it behind when the
  // installer task was unchecked (AUDIT3 P1-4).
  const wchar_t* names[] = {L"DeskTidy.lnk", L"DeskTidy Native.lnk",
                            L"Desktidy.lnk", L"DeskNote.lnk"};
  for (const wchar_t* name : names) {
    const std::wstring path = folder + L"\\" + name;
    DeleteFileW(path.c_str());
  }
  PWSTR programs = nullptr;
  if (SUCCEEDED(
          SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &programs)) &&
      programs) {
    const std::wstring prog = programs;
    CoTaskMemFree(programs);
    DeleteFileW(JoinPath(JoinPath(prog, L"DeskTidy"), L"DeskNote.lnk")
                    .c_str());
    DeleteFileW(JoinPath(prog, L"DeskNote.lnk").c_str());
  }
}

// Remove HKCU Run / StartupApproved values matching DeskTidy legacy + native
// names. The native build normally autostarts via a Startup folder .lnk (see
// autostart.cpp), but old installs / the Python suite may have left Run keys.
void DeleteRunValues() {
  const wchar_t* names[] = {L"DeskTidy Native", L"DeskTidy", L"Desktidy",
                            L"桌面整理（私人版）"};
  const wchar_t* subs[] = {
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\"
      L"Run",
  };
  for (const wchar_t* sub : subs) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, sub, 0, KEY_SET_VALUE, &key) !=
        ERROR_SUCCESS) {
      continue;
    }
    for (const wchar_t* name : names) {
      RegDeleteValueW(key, name);
    }
    RegCloseKey(key);
  }
}

// namespace_icons.cpp exposes RestoreDesktopIconsIfHidden — a state-machine
// restore that returns each hosted icon to its recorded original visibility
// (precise, never guesses defaults). Delegate to it.
void RestoreNamespaceIcons() {
  RestoreDesktopIconsIfHidden();
}

void ClearReadOnlyRecursive(const std::wstring& dir) {
  WIN32_FIND_DATAW fd{};
  const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return;
  }
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) {
      continue;
    }
    const std::wstring p = dir + L"\\" + fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      continue;  // 跳过符号链接/Junction，防止穿透修改外部目录
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      ClearReadOnlyRecursive(p);
    } else {
      SetFileAttributesW(p.c_str(),
                         fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
}

void DeleteDirBestEffort(const std::wstring& dir) {
  if (dir.empty()) {
    return;
  }
  const DWORD attr = GetFileAttributesW(dir.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES) {
    return;
  }
  if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
    RemoveDirectoryW(dir.c_str());
    return;
  }
  ClearReadOnlyRecursive(dir);
  std::wstring from = dir;
  from.push_back(L'\0');
  from.push_back(L'\0');
  SHFILEOPSTRUCTW op{};
  op.wFunc = FO_DELETE;
  op.pFrom = from.c_str();
  op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
  SHFileOperationW(&op);
}

void DeleteFileBestEffort(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
  DeleteFileW(path.c_str());
}


// ---- Retired feature data cleanup (todos + meeting minutes) -------------
// Both features were removed 2026-12-21; on startup, delete their leftover
// data files (user-confirmed). Idempotent: missing files are skipped, any
// failure is logged and never blocks startup, no UI. Safety boundary: only
// the program's own known paths / file names. For the minutes folder taken
// from minutes.json, only files matching the generated name pattern
// YYYYMMDD_NNN.(md|rtf|docx) are deleted — never a whole-directory wipe of
// a user-pointed folder.

bool IsMinutesFileName(const std::wstring& name) {
  // YYYYMMDD_NNN.md / .rtf / .docx (serial from old NextSerial, %03d —
  // the shortest name, .md, is 15 chars; serials past 999 grow a digit).
  if (name.size() < 15) return false;
  for (int i = 0; i < 8; ++i) {
    if (name[i] < L'0' || name[i] > L'9') return false;
  }
  if (name[8] != L'_') return false;
  size_t i = 9;
  while (i < name.size() && name[i] >= L'0' && name[i] <= L'9') ++i;
  if (i - 9 < 3 || i >= name.size() || name[i] != L'.') return false;
  const std::wstring ext = name.substr(i + 1);
  return _wcsicmp(ext.c_str(), L"md") == 0 ||
         _wcsicmp(ext.c_str(), L"rtf") == 0 ||
         _wcsicmp(ext.c_str(), L"docx") == 0;
}

int DeleteMinutesPatternFiles(const std::wstring& dir) {
  if (dir.empty()) return 0;
  const DWORD attr = GetFileAttributesW(dir.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES ||
      !(attr & FILE_ATTRIBUTE_DIRECTORY) ||
      (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return 0;
  }
  int removed = 0;
  WIN32_FIND_DATAW fd{};
  const HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    if (!IsMinutesFileName(fd.cFileName)) continue;
    const std::wstring path = JoinPath(dir, fd.cFileName);
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileW(path.c_str())) {
      ++removed;
    } else {
      LogLine(L"[cleanup] retired minutes file delete failed: %s",
              path.c_str());
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return removed;
}

// Read "folder" out of minutes.json (UTF-8, minimal parse + unescape).
std::wstring ReadMinutesFolderCfg(const std::wstring& cfg_path) {
  HANDLE f = CreateFileW(cfg_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (f == INVALID_HANDLE_VALUE) return {};
  std::string raw;
  char buf[4096];
  DWORD got = 0;
  while (ReadFile(f, buf, sizeof(buf), &got, nullptr) && got > 0) {
    raw.append(buf, got);
    if (raw.size() > 65536) break;
  }
  CloseHandle(f);
  const size_t key = raw.find("\"folder\"");
  if (key == std::string::npos) return {};
  size_t colon = raw.find(':', key);
  if (colon == std::string::npos) return {};
  size_t open = raw.find('"', colon);
  if (open == std::string::npos) return {};
  std::string value;
  for (size_t i = open + 1; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size()) {
      value.push_back(raw[i + 1]);
      ++i;
    } else if (raw[i] == '"') {
      break;
    } else {
      value.push_back(raw[i]);
    }
  }
  std::wstring folder = WidenUtf8(value);
  while (!folder.empty() &&
         (folder.front() == L'"' || folder.front() == L' ' ||
          folder.front() == L'\t')) {
    folder.erase(folder.begin());
  }
  while (!folder.empty() &&
         (folder.back() == L'"' || folder.back() == L' ' ||
          folder.back() == L'\t')) {
    folder.pop_back();
  }
  if (folder == L"." || folder == L"\\\"\\\"") folder.clear();
  return folder;
}

bool DeleteKnownFile(const std::wstring& path) {
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
  if (DeleteFileW(path.c_str())) return true;
  LogLine(L"[cleanup] retired data delete failed: %s", path.c_str());
  return false;
}

// ---- In-use wallpaper rescue -------------------------------------------
// The removed wallpaper feature could leave the *current* desktop
// wallpaper pointing into <data>/wallpapers/. Deleting that cache
// during uninstall would strand the desktop on a missing file (black /
// reset background). Before any deletion that covers the cache, copy
// the in-use wallpaper out to the user's Pictures folder and repoint
// SPI_SETDESKWALLPAPER at the copy; if that fails, the caller must
// keep the in-use file.

std::wstring CanonicalPath(const std::wstring& path) {
  if (path.empty()) {
    return {};
  }
  wchar_t expanded[MAX_PATH * 4] = {};
  const DWORD en = ExpandEnvironmentStringsW(
      path.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
  const wchar_t* src = (en > 0 && en <= std::size(expanded)) ? expanded
                                                             : path.c_str();
  wchar_t full[MAX_PATH * 4] = {};
  const DWORD fn = GetFullPathNameW(src, static_cast<DWORD>(std::size(full)),
                                    full, nullptr);
  std::wstring out = (fn > 0 && fn < std::size(full)) ? full : src;
  while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) {
    out.pop_back();
  }
  return out;
}

bool PathIsUnderDir(const std::wstring& path, const std::wstring& dir) {
  const std::wstring p = CanonicalPath(path);
  const std::wstring d = CanonicalPath(dir);
  if (p.empty() || d.empty() || p.size() <= d.size()) {
    return false;
  }
  if (_wcsnicmp(p.c_str(), d.c_str(), d.size()) != 0) {
    return false;
  }
  const wchar_t sep = p[d.size()];
  return sep == L'\\' || sep == L'/';
}

enum class WallpaperGuard {
  kNotInDir,  // current wallpaper elsewhere (or none): delete freely
  kRescued,   // copied out + repointed: delete freely
  kFailed,    // in use inside dir and rescue failed: keep the file
};

WallpaperGuard RescueWallpaperFromDir(const std::wstring& dir,
                                      std::wstring* keep_path) {
  if (keep_path) {
    keep_path->clear();
  }
  wchar_t current[MAX_PATH * 4] = {};
  if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER,
                             static_cast<UINT>(std::size(current)),
                             current, 0) ||
      !current[0]) {
    return WallpaperGuard::kNotInDir;  // solid colour / no wallpaper
  }
  if (!PathIsUnderDir(current, dir)) {
    return WallpaperGuard::kNotInDir;
  }
  const std::wstring src = CanonicalPath(current);
  if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return WallpaperGuard::kNotInDir;  // stale registry path, file gone
  }
  if (keep_path) {
    *keep_path = src;
  }
  // Destination: Pictures (fallback Desktop), outside the data dir.
  std::wstring dest_dir;
  for (const KNOWNFOLDERID* fid : {&FOLDERID_Pictures, &FOLDERID_Desktop}) {
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(*fid, 0, nullptr, &known)) &&
        known) {
      dest_dir = known;
      CoTaskMemFree(known);
      if (!dest_dir.empty() && !PathIsUnderDir(dest_dir, dir) &&
          _wcsicmp(CanonicalPath(dest_dir).c_str(),
                   CanonicalPath(dir).c_str()) != 0) {
        break;
      }
      dest_dir.clear();
    }
  }
  if (dest_dir.empty()) {
    LogLineA("[cleanup] wallpaper rescue: no safe destination folder");
    return WallpaperGuard::kFailed;
  }
  const size_t slash = src.find_last_of(L"\\/");
  const std::wstring leaf =
      slash == std::wstring::npos ? src : src.substr(slash + 1);
  const size_t dot = leaf.find_last_of(L'.');
  const std::wstring stem =
      dot == std::wstring::npos ? leaf : leaf.substr(0, dot);
  const std::wstring ext =
      dot == std::wstring::npos ? std::wstring() : leaf.substr(dot);
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::wstring name = stem;
    if (attempt > 0) {
      name += L" (DeskTidy";
      if (attempt > 1) {
        name += L" " + std::to_wstring(attempt);
      }
      name += L")";
    }
    name += ext;
    const std::wstring dest = JoinPath(dest_dir, name);
    if (!CopyFileW(src.c_str(), dest.c_str(), TRUE)) {
      if (GetLastError() == ERROR_FILE_EXISTS) {
        continue;  // never overwrite a user file; try the next name
      }
      LogLineA("[cleanup] wallpaper rescue: copy failed");
      return WallpaperGuard::kFailed;
    }
    if (SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0,
                              const_cast<wchar_t*>(dest.c_str()),
                              SPIF_UPDATEINIFILE | SPIF_SENDCHANGE)) {
      LogLine(L"[cleanup] wallpaper rescued to %s", dest.c_str());
      return WallpaperGuard::kRescued;
    }
    // Repoint failed: remove the copy we just made and keep the
    // original in place rather than deleting the in-use file.
    DeleteFileW(dest.c_str());
    LogLineA("[cleanup] wallpaper rescue: SPI_SETDESKWALLPAPER failed");
    return WallpaperGuard::kFailed;
  }
  LogLineA("[cleanup] wallpaper rescue: destination name exhausted");
  return WallpaperGuard::kFailed;
}

// Delete `dir` recursively but keep `keep_path` (and its ancestor
// chain) — used when the in-use wallpaper could not be rescued.
void DeleteDirExceptFile(const std::wstring& dir,
                         const std::wstring& keep_path) {
  WIN32_FIND_DATAW fd{};
  const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return;
  }
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) {
      continue;
    }
    const std::wstring p = dir + L"\\" + fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      continue;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (PathIsUnderDir(keep_path, p)) {
        DeleteDirExceptFile(p, keep_path);
      } else {
        DeleteDirBestEffort(p);
      }
    } else if (_wcsicmp(CanonicalPath(p).c_str(), keep_path.c_str()) != 0) {
      DeleteFileBestEffort(p);
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  // RemoveDirectory fails harmlessly while the kept file remains.
  RemoveDirectoryW(dir.c_str());
}

// Recording temp artifacts outside the data dir (AUDIT7 F3 P1):
// %TEMP%\desktidy_rec holds remuxed recovery segments (screen content)
// and %TEMP%\dtff_*.err holds ffmpeg stderr tails from recovery /
// segment spawns. Both are known-name DeskTidy leftovers, so uninstall
// removes them in BOTH data modes — including the wipe-all path, which
// never reaches CleanNativeDataDir when the whole-dir wipe succeeds.
// Only the exact directory name and the dtff_*.err prefix are touched;
// a reparse-point desktidy_rec loses only the link (DeleteDirBestEffort
// refuses to descend into it).
void CleanTempRecordArtifacts() {
  wchar_t temp[MAX_PATH] = {};
  const DWORD n = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
  if (n == 0 || n >= std::size(temp)) {
    return;
  }
  std::wstring dir(temp);
  while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
    dir.pop_back();
  }
  DeleteDirBestEffort(JoinPath(dir, L"desktidy_rec"));
  WIN32_FIND_DATAW fd{};
  const HANDLE h = FindFirstFileW(JoinPath(dir, L"dtff_*.err").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        DeleteFileBestEffort(JoinPath(dir, fd.cFileName));
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
}

// Purge config / cache / snapshots / logs / webview2-* while preserving user
// (wallpapers/ + wallpaper.json below are legacy leftovers of the wallpaper
// feature removed 2026-12-10; purging them here is the only remaining use.)
// documents (笔记 / 录屏 / notes).
//
// AUDIT3 P1-3: sensitive material is ALWAYS purged on uninstall, even
// when the user declines the full data wipe — SSH hosts/keys/sync
// state, vault + TOTP sessions, the local TOTP store, note sync
// queues/caches (they mirror note bodies), clipboard pin screenshots
// (pins\clip_pin_*.png), the elevated-save handshake files and the
// downloaded FFmpeg
// (~80MB) must not survive to resurrect a login on reinstall or leak
// on a shared/resold machine. wipe_all additionally removes the
// remaining known data-dir content (note snapshots/backups, UI state,
// update staging); it is the fallback when the whole-directory wipe
// in RunUninstallCleanup cannot run (wallpaper rescue failure).
void CleanLegacyFfmpegCache() {
  // Legacy FFmpeg fetch cache under %USERPROFILE%\.desktidy\ffmpeg
  // (non-portable download location, outside NativeDataDir()).
  wchar_t profile[MAX_PATH] = {};
  if (GetEnvironmentVariableW(L"USERPROFILE", profile,
                              static_cast<DWORD>(std::size(profile))) > 0) {
    DeleteDirBestEffort(
        JoinPath(JoinPath(profile, L".desktidy"), L"ffmpeg"));
  }
}

void CleanNativeDataDir(bool wipe_all = false) {
  const std::wstring base = NativeDataDir();
  // P2-2: portable mode uses `<exe>\data` (no DeskTidyNative in path).
  if (base.empty() ||
      (base.find(L"DeskTidyNative") == std::wstring::npos &&
       !IsPortableMode())) {
    LogLineA("[cleanup] refuse to clean suspicious data dir");
    return;
  }
  // 先释放当前进程持有的 desktidy.log 句柄再删除 logs 目录
  LogShutdown();
  const wchar_t* dirs[] = {L"logs",      L"snapshots",
                           L".public_system", L"settings",  L"md_preview",
                           L"pets"};
  for (const wchar_t* d : dirs) {
    DeleteDirBestEffort(JoinPath(base, d));
  }
  // Sensitive directories: always purged (see header comment).
  // ssh_keys holds synced private keys; online_note_cache mirrors
  // cloud note bodies; ffmpeg is the ~80MB runtime download.
  const wchar_t* sensitive_dirs[] = {L"ssh_keys", L"online_note_cache",
                                     L"ffmpeg"};
  for (const wchar_t* d : sensitive_dirs) {
    DeleteDirBestEffort(JoinPath(base, d));
  }
  if (wipe_all) {
    const wchar_t* extra_dirs[] = {L"note_snapshots", L"replace_backups",
                                   L"updates", L"pins"};
    for (const wchar_t* d : extra_dirs) {
      DeleteDirBestEffort(JoinPath(base, d));
    }
  }
  CleanLegacyFfmpegCache();
  {
    // Legacy wallpaper cache: never delete the in-use wallpaper.
    const std::wstring wallpapers = JoinPath(base, L"wallpapers");
    std::wstring keep;
    if (RescueWallpaperFromDir(wallpapers, &keep) ==
        WallpaperGuard::kFailed) {
      DeleteDirExceptFile(wallpapers, keep);
    } else {
      DeleteDirBestEffort(wallpapers);
    }
  }
  WIN32_FIND_DATAW fd{};
  const HANDLE h = FindFirstFileW((base + L"\\webview2-*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        DeleteDirBestEffort(base + L"\\" + fd.cFileName);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  const wchar_t* files[] = {
      L"app_prefs.json",
      L"hotkeys.json",
      L"ui_lang.txt",
      L"minutes.json",
      L"page_folders.json",
      L"whitelist.json",
      L"pins.json",
      L"float_placements.json",
      L"layout.json",
      L"rules.json",
      L"categories.json",
      L"dock_items.json",
      L"pins_bak_heal.done",
      L"adopted_portable_sidecar.done",
      L"firstrun.done",
      L"preview_note.html",
      L"python_layout_migrated.done",
      L"wallpaper.json",
      L"update_check_cache.json",
      L"last_settings_push.json",
      L"last_settings_push_meta.txt",
      L"last_toggle.txt",
      L"todos_geo.json",
      L"todos.json",
      L"todos.txt",
      L"pet.json",
      L"pet.png",
      // Sensitive files: always purged (see header comment). The
      // .bak sibling is removed by the loop below as well.
      L"ssh_hosts.json",
      L"ssh_sync_state.json",
      L"ssh_sync_conflict_remote.json",
      // Elevated-save handshake: the pending payload can carry a full
      // note body awaiting the UAC helper; the result echoes its path.
      // Both used to survive the default uninstall (AUDIT7 F3 P1).
      L"elevated_save_pending.json",
      L"elevated_save_result.json",
      L"account_vault_session.json",
      L"desktidy_totp_session.json",
      L"totp_local.json",
      L"notes_cloud_sync.json",
      L"notes_push_pending.json",
      L"screen_record_state.json",
      L"DeskTidy_manual.html",
      L"autostart_default_on.done",
  };
  for (const wchar_t* f : files) {
    const std::wstring p = JoinPath(base, f);
    DeleteFileBestEffort(p);
    DeleteFileBestEffort(p + L".bak");
  }
  if (wipe_all) {
    const wchar_t* extra_files[] = {
        L"notes_ui.json",      L"notes_tabs.json",
        L"notes_sidebar_order.json", L"desktop_icons_state.json",
        L"organize_categories.json",
    };
    for (const wchar_t* f : extra_files) {
      const std::wstring p = JoinPath(base, f);
      DeleteFileBestEffort(p);
      DeleteFileBestEffort(p + L".bak");
    }
  }
  {
    // Clipboard pin screenshots (pins\clip_pin_*.png) are screen
    // captures the user pinned from the clipboard — sensitive by
    // content, so the default uninstall purges them too. Other files
    // under pins\ (user-kept pin images) stay unless wipe_all removes
    // the whole pins dir above (AUDIT7 F3 P1).
    const std::wstring pins_dir = JoinPath(base, L"pins");
    WIN32_FIND_DATAW cfd{};
    const HANDLE ch =
        FindFirstFileW(JoinPath(pins_dir, L"clip_pin_*.png").c_str(), &cfd);
    if (ch != INVALID_HANDLE_VALUE) {
      do {
        if (!(cfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
          DeleteFileBestEffort(JoinPath(pins_dir, cfd.cFileName));
        }
      } while (FindNextFileW(ch, &cfd));
      FindClose(ch);
    }
  }
  {
    // Generated note previews (preview_note_<...>.html) can contain
    // full note bodies.
    WIN32_FIND_DATAW pfd{};
    const HANDLE ph =
        FindFirstFileW((base + L"\\preview_note_*.html").c_str(), &pfd);
    if (ph != INVALID_HANDLE_VALUE) {
      do {
        if (!(pfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
          DeleteFileBestEffort(base + L"\\" + pfd.cFileName);
        }
      } while (FindNextFileW(ph, &pfd));
      FindClose(ph);
    }
  }
  LogLine(L"[cleanup] 已清理数据目录（保留 笔记/录屏 等用户文档）：%s",
          base.c_str());
}

}  // namespace


void CleanRetiredFeatureData() {
  int removed = 0;
  const std::wstring base = NativeDataDir();
  if (!base.empty()) {
    // Todos: data + geometry + legacy text + WebView profile.
    const wchar_t* todo_files[] = {L"todos.json", L"todos.json.bak",
                                   L"todos.txt", L"todos_geo.json",
                                   L"todos_geo.json.bak"};
    for (const wchar_t* f : todo_files) {
      if (DeleteKnownFile(JoinPath(base, f))) ++removed;
    }
    const std::wstring webview_todo = JoinPath(base, L"webview2-todo");
    if (GetFileAttributesW(webview_todo.c_str()) !=
        INVALID_FILE_ATTRIBUTES) {
      DeleteDirBestEffort(webview_todo);
      ++removed;
    }
    // Minutes: 仅清理旧配置文件本身，绝不静默永久删除用户自定义目录下的个人文档。
    const std::wstring cfg = JoinPath(base, L"minutes.json");
    if (DeleteKnownFile(cfg)) ++removed;
    if (DeleteKnownFile(cfg + L".bak")) ++removed;
  }
  // Legacy Python todos import source: %USERPROFILE%\.desktidy\todos.json
  wchar_t profile[MAX_PATH] = {};
  if (GetEnvironmentVariableW(L"USERPROFILE", profile,
                              static_cast<DWORD>(std::size(profile))) > 0) {
    const std::wstring legacy =
        JoinPath(JoinPath(profile, L".desktidy"), L"todos.json");
    if (DeleteKnownFile(legacy)) ++removed;
  }
  // Default minutes folder beside the exe: pattern files only, then the
  // folder itself if it is now empty (RemoveDirectory fails harmlessly
  // when other files remain).
  const std::wstring default_minutes = JoinPath(NativeExeDir(), L"纪要");
  removed += DeleteMinutesPatternFiles(default_minutes);
  // A junction/symlink named 纪要 is the user's own arrangement — the
  // pattern delete above already refused to enter it; do not remove the
  // link itself either.
  const DWORD dm_attr = GetFileAttributesW(default_minutes.c_str());
  if (dm_attr != INVALID_FILE_ATTRIBUTES &&
      !(dm_attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
    RemoveDirectoryW(default_minutes.c_str());
  }
  if (removed > 0) {
    LogLine(L"[cleanup] retired todos/minutes data removed: %d item(s)",
            removed);
  }
}

void RunNativeCleanup(HWND owner) {
  const MistMsgResult wipe = MistMessage(
      owner, L"卸载清理",
      L"卸载清理 DeskTidy Native：\n\n"
      L"将恢复桌面图标、取消右键动词、关闭开机启动，并结束其它实例。\n\n"
      L"是 = 同时删除数据目录（可进回收站）\n"
      L"否 = 仅清理注册项与开机启动\n"
      L"取消 = 返回",
      MistMsgKind::YesNoCancel, MistMsgTone::Danger);
  if (wipe == MistMsgResult::Cancel) {
    return;
  }

  KillOtherNativeInstances();
  SetDesktopIconsVisible(true);
  RestoreNamespaceIcons();
  UnregisterNativeShellVerbs();
  UnregisterNoteFileAssociations();
  SetNativeAutostart(false);
  DeleteRunValues();
  RemoveDesktopShortcuts();
  CleanTempRecordArtifacts();

  if (wipe == MistMsgResult::Yes) {
    // 删数据目录前先释放本进程持有的 desktidy.log 文件句柄，防止删除因占用失败。
    LogShutdown();
    // Never delete the in-use wallpaper with the data dir: rescue it
    // first; if that fails, fall back to the selective clean (which
    // keeps the in-use file) instead of the whole-dir wipe.
    std::wstring keep;
    const bool wallpaper_safe =
        RescueWallpaperFromDir(NativeDataDir(), &keep) !=
        WallpaperGuard::kFailed;
    bool wiped = false;
    if (wallpaper_safe) {
      wiped = WipeDirectory(NativeDataDir());
    } else {
      CleanNativeDataDir();
    }
    MistAlert(owner, L"卸载清理",
              wiped ? L"已恢复桌面图标、清理注册项与开机启动，并删除数据目录。"
                    : L"已恢复桌面图标、清理注册项与开机启动，但部分数据目录文件可能被占用未能完全删除。",
              wiped ? MistMsgTone::Info : MistMsgTone::Warn);
  } else {
    MistAlert(owner, L"卸载清理",
              L"已恢复桌面图标，并取消右键动词与开机启动。数据目录保留。",
              MistMsgTone::Info);
  }
}

int RunUninstallCleanup(bool wipe_all_data) {
  LogLineA(wipe_all_data ? "[uninstall] cleanup started (wipe all data)"
                         : "[uninstall] cleanup started");
  KillOtherNativeInstances();
  LogLineA("[uninstall] other instances stopped");
  SetDesktopIconsVisible(true);
  LogLineA("[uninstall] desktop icons restored");
  RestoreNamespaceIcons();
  LogLineA("[uninstall] namespace icons restored (HideDesktopIcons registry)");
  UnregisterNativeShellVerbs();
  LogLineA("[uninstall] shell verbs unregistered");
  UnregisterNoteFileAssociations();
  LogLineA("[uninstall] note file associations unregistered");
  SetNativeAutostart(false);
  LogLineA("[uninstall] autostart disabled");
  DeleteRunValues();
  LogLineA("[uninstall] Run registry values removed");
  RemoveDesktopShortcuts();
  LogLineA("[uninstall] desktop shortcuts removed");
  // Temp recording artifacts go in both modes (see
  // CleanTempRecordArtifacts) — the wipe-all success path below never
  // reaches CleanNativeDataDir.
  CleanTempRecordArtifacts();
  CleanLegacyFfmpegCache();
  LogLineA("[uninstall] temp recording artifacts and ffmpeg cache removed");
  if (wipe_all_data) {
    // User explicitly chose full data deletion in the uninstaller:
    // send the whole data dir to the Recycle Bin (recoverable),
    // rescuing an in-use wallpaper first. If either step cannot
    // run, fall back to the expanded selective purge so sensitive
    // material is still gone. 笔记/录屏 beside the exe are outside
    // the data dir and are never touched here.
    LogShutdown();
    std::wstring keep;
    const bool wallpaper_safe =
        RescueWallpaperFromDir(NativeDataDir(), &keep) !=
        WallpaperGuard::kFailed;
    bool wiped = false;
    if (wallpaper_safe) {
      wiped = WipeDirectory(NativeDataDir());
    }
    if (!wiped) {
      CleanNativeDataDir(/*wipe_all=*/true);
    }
    LogLineA(wiped ? "[uninstall] data dir wiped (recycle bin)"
                   : "[uninstall] selective purge (wipe fallback)");
  } else {
    // Default: config/cache + all sensitive material (SSH, sessions,
    // TOTP store, sync queues, FFmpeg) purged; note snapshots and
    // other non-sensitive leftovers stay for a future reinstall.
    CleanNativeDataDir();
  }
  LogLineA("[uninstall] cleanup finished");
  return 0;
}
