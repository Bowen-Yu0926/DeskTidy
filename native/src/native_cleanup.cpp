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
          _wcsicmp(pe.szExeFile, L"deskNote.exe") != 0) {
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
  const wchar_t* names[] = {L"DeskTidy.lnk", L"DeskTidy Native.lnk",
                            L"Desktidy.lnk"};
  for (const wchar_t* name : names) {
    const std::wstring path = folder + L"\\" + name;
    DeleteFileW(path.c_str());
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

// Purge config / cache / snapshots / logs / webview2-* while preserving user
// (wallpapers/ + wallpaper.json below are legacy leftovers of the wallpaper
// feature removed 2026-12-10; purging them here is the only remaining use.)
// documents (笔记 / 录屏 / 纪要 / notes / todos).
void CleanNativeDataDir() {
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
      L"pet.json",
      L"pet.png",
  };
  for (const wchar_t* f : files) {
    const std::wstring p = JoinPath(base, f);
    DeleteFileBestEffort(p);
    DeleteFileBestEffort(p + L".bak");
  }
  LogLine(L"[cleanup] 已清理数据目录（保留 笔记/录屏/纪要 等用户文档）：%s",
          base.c_str());
}

}  // namespace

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

int RunUninstallCleanup() {
  LogLineA("[uninstall] cleanup started");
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
  CleanNativeDataDir();
  LogLineA("[uninstall] cleanup finished");
  return 0;
}
