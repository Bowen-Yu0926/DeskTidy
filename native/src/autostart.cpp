#include "autostart.h"

#include "log.h"
#include "paths_util.h"

#include <ShlObj.h>
#include <shobjidl.h>

#include <string>

namespace {
// U5: mirror Python settings.py — HKCU Run value named "DeskTidy" is the single
// source of truth (APP_NAME). Legacy Startup-folder shortcuts are migrated away.
constexpr wchar_t kRunValueName[] = L"DeskTidy";
constexpr wchar_t kShortcutName[] = L"DeskTidy Native.lnk";
constexpr wchar_t kRunKeyPath[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kApprovedKeyPath[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

// Legacy shortcuts to clean (Python LEGACY_APP_NAMES + the old native lnk).
constexpr const wchar_t* kLegacyShortcutNames[] = {
    L"DeskTidy Native.lnk", L"DeskTidy.lnk", L"Desktidy.lnk",
    L"桌面整理（私人版）.lnk", L"DeskTidy-桌面守护.lnk",
    L"Desktidy-桌面守护.lnk", L"桌面整理（私人版）-桌面守护.lnk",
};

std::wstring StartupDir() {
  PWSTR p = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &p)) || !p) {
    return {};
  }
  std::wstring out = p;
  CoTaskMemFree(p);
  return out;
}

bool SetRunValue(const std::wstring& command) {
  if (command.empty()) {
    return false;
  }
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0,
                      KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS ||
      !key) {
    LogLine(L"[autostart] cannot open Run key");
    return false;
  }
  const std::wstring data = command;
  const LONG rc = RegSetValueExW(
      key, kRunValueName, 0, REG_SZ,
      reinterpret_cast<const BYTE*>(data.c_str()),
      static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
  LogLine(L"[autostart] Run value write rc=%d", static_cast<int>(rc));
  return rc == ERROR_SUCCESS;
}

bool RemoveRunValue() {
  HKEY key = nullptr;
  const LONG open_rc =
      RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE, &key);
  if (open_rc == ERROR_FILE_NOT_FOUND) {
    return true;
  }
  if (open_rc != ERROR_SUCCESS) {
    return false;
  }
  const LONG del_rc = RegDeleteValueW(key, kRunValueName);
  RegCloseKey(key);
  return del_rc == ERROR_SUCCESS || del_rc == ERROR_FILE_NOT_FOUND;
}

// StartupApproved\Run\<name>: write an "enabled" entry so Task Manager's startup
// tab lists it as on (Python removes legacy entries; an explicit enabled flag is
// harmless and keeps the toggle state consistent with the Run value).
void WriteApprovedEnabled() {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kApprovedKeyPath, 0, nullptr, 0,
                      KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS ||
      !key) {
    return;
  }
  const BYTE approved[12] = {0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  RegSetValueExW(key, kRunValueName, 0, REG_BINARY, approved,
                 sizeof(approved));
  RegCloseKey(key);
}

void RemoveApproved() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKeyPath, 0, KEY_SET_VALUE,
                    &key) != ERROR_SUCCESS) {
    return;
  }
  RegDeleteValueW(key, kRunValueName);
  RegCloseKey(key);
}

// Also drop StartupApproved entries left by older Python / native names.
void RemoveLegacyApproved() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKeyPath, 0, KEY_SET_VALUE,
                    &key) != ERROR_SUCCESS) {
    return;
  }
  static const wchar_t* kLegacy[] = {
      L"DeskTidy Native", L"Desktidy", L"桌面整理（私人版）",
      L"DeskTidy-桌面守护", L"Desktidy-桌面守护",
  };
  for (const wchar_t* name : kLegacy) {
    RegDeleteValueW(key, name);
  }
  RegCloseKey(key);
}

void RemoveLegacyShortcuts() {
  const std::wstring dir = StartupDir();
  if (dir.empty()) {
    return;
  }
  for (const wchar_t* name : kLegacyShortcutNames) {
    const std::wstring link = dir + L"\\" + name;
    const DWORD attrs = GetFileAttributesW(link.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      DeleteFileW(link.c_str());
      LogLine(L"[autostart] removed legacy shortcut %s", name);
    }
  }
}

bool RunValuePresent() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &key) !=
      ERROR_SUCCESS) {
    return false;
  }
  const LONG rc = RegQueryValueExW(key, kRunValueName, nullptr, nullptr, nullptr,
                                   nullptr);
  RegCloseKey(key);
  return rc == ERROR_SUCCESS;
}

bool IsStartupApprovedDisabled() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKeyPath, 0, KEY_QUERY_VALUE,
                    &key) != ERROR_SUCCESS) {
    return false;
  }
  BYTE data[16] = {};
  DWORD type = 0;
  DWORD size = sizeof(data);
  const LONG rc =
      RegQueryValueExW(key, kRunValueName, nullptr, &type, data, &size);
  RegCloseKey(key);
  return rc == ERROR_SUCCESS && type == REG_BINARY && size >= 1 &&
         (data[0] & 1) != 0;
}
}  // namespace

std::wstring NativeExePath() {
  DWORD cap = MAX_PATH;
  for (int attempt = 0; attempt < 6; ++attempt) {
    std::wstring buf(cap, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), cap);
    if (n == 0) {
      return L"";
    }
    if (n < cap - 1) {
      buf.resize(n);
      return buf;
    }
    cap *= 2;
  }
  return L"";
}

bool IsNativeAutostartEnabled() {
  // U5: state = HKCU Run value presence (Python is_auto_start_enabled). Fall
  // back to the legacy Startup lnk only for migration detection on old installs.
  if (RunValuePresent()) {
    return !IsStartupApprovedDisabled();
  }
  const std::wstring dir = StartupDir();
  if (dir.empty()) {
    return false;
  }
  const std::wstring link = dir + L"\\" + kShortcutName;
  const DWORD attrs = GetFileAttributesW(link.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool SetNativeAutostart(bool enable) {
  if (!enable) {
    const bool removed = RemoveRunValue();
    RemoveApproved();
    RemoveLegacyApproved();
    RemoveLegacyShortcuts();
    return removed && !RunValuePresent();
  }

  const std::wstring exe = NativeExePath();
  if (exe.empty()) {
    return false;
  }
  const std::wstring command = L"\"" + exe + L"\"";
  if (!SetRunValue(command)) {
    return false;
  }
  WriteApprovedEnabled();
  RemoveLegacyShortcuts();
  RemoveLegacyApproved();
  return RunValuePresent();
}

// P2-6: Python shipped a Startup-folder shortcut named "DeskTidy.lnk" (or
// "Desktidy.lnk"); its presence is the legacy enabled flag and must be read
// before it is deleted.
bool PythonStartupShortcutPresent() {
  const std::wstring dir = StartupDir();
  if (dir.empty()) {
    return false;
  }
  static const wchar_t* kPythonNames[] = {L"DeskTidy.lnk", L"Desktidy.lnk"};
  for (const wchar_t* name : kPythonNames) {
    const std::wstring link = dir + L"\\" + name;
    const DWORD attrs = GetFileAttributesW(link.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      return true;
    }
  }
  return false;
}

void MigratePythonAutostartOnce() {
  if (IsPortableMode() || IsDevRuntime()) {
    return;
  }
  // 尊重任务管理器禁用状态，绝不每次启动强行覆盖用户禁用选择
  if (IsStartupApprovedDisabled()) {
    return;
  }
  const bool python_lnk = PythonStartupShortcutPresent();
  const std::wstring dir = StartupDir();
  const std::wstring native_lnk_path =
      dir.empty() ? std::wstring{} : (dir + L"\\" + kShortcutName);
  const DWORD attrs = native_lnk_path.empty()
                          ? INVALID_FILE_ATTRIBUTES
                          : GetFileAttributesW(native_lnk_path.c_str());
  const bool native_lnk =
      attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;

  if (!python_lnk && !native_lnk) {
    return;
  }
  const std::wstring exe = NativeExePath();
  if (exe.empty() || !SetRunValue(L"\"" + exe + L"\"")) {
    LogLine(L"[autostart] migration aborted: SetRunValue failed, keeping legacy shortcuts");
    return;
  }
  WriteApprovedEnabled();
  RemoveLegacyShortcuts();
  RemoveLegacyApproved();
  LogLine(L"[autostart] migrated legacy shortcut → %s (py_lnk=%d native_lnk=%d)",
          exe.c_str(), python_lnk ? 1 : 0, native_lnk ? 1 : 0);
}
