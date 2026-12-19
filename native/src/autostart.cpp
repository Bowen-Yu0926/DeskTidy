#include "autostart.h"

#include "log.h"
#include "paths_util.h"

#include <ShlObj.h>
#include <shobjidl.h>
#define SECURITY_WIN32
#include <Security.h>
#include <taskschd.h>

#include <string>

#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "oleaut32.lib")

namespace {
// U5: 优先使用当前用户无延迟登录计划任务（绕过 Windows HKCU\Run 的开机排队与
// StartupDelay 节流，进桌面秒起，且无需 UAC）；仅当任务计划服务不可用时降级到 HKCU\Run。
constexpr wchar_t kTaskName[] = L"DeskTidyAutostart";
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

struct ComScope {
  bool need_uninit = false;
  ComScope() {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    need_uninit = (hr == S_OK || hr == S_FALSE);
  }
  ~ComScope() {
    if (need_uninit) CoUninitialize();
  }
};

struct BstrGuard {
  BSTR b = nullptr;
  explicit BstrGuard(const wchar_t* s) : b(s ? SysAllocString(s) : nullptr) {}
  ~BstrGuard() {
    if (b) SysFreeString(b);
  }
  operator BSTR() const { return b; }
};

bool ConnectTaskRoot(ITaskService** svc_out, ITaskFolder** root_out) {
  *svc_out = nullptr;
  *root_out = nullptr;
  ITaskService* svc = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr,
                                CLSCTX_INPROC_SERVER, IID_ITaskService,
                                reinterpret_cast<void**>(&svc));
  if (FAILED(hr) || !svc) return false;
  VARIANT empty{};
  VariantInit(&empty);
  hr = svc->Connect(empty, empty, empty, empty);
  if (FAILED(hr)) {
    svc->Release();
    return false;
  }
  ITaskFolder* root = nullptr;
  BstrGuard root_path(L"\\");
  hr = svc->GetFolder(root_path, &root);
  if (FAILED(hr) || !root) {
    svc->Release();
    return false;
  }
  *svc_out = svc;
  *root_out = root;
  return true;
}

enum class AutostartTaskState {
  kMissing,
  kDisabled,
  kEnabledCurrent,
  kEnabledStalePath,
};

AutostartTaskState QueryAutostartTaskState(const std::wstring& expected_exe) {
  ComScope com;
  ITaskService* svc = nullptr;
  ITaskFolder* root = nullptr;
  if (!ConnectTaskRoot(&svc, &root)) return AutostartTaskState::kMissing;

  IRegisteredTask* task = nullptr;
  BstrGuard name(kTaskName);
  const HRESULT hr = root->GetTask(name, &task);
  AutostartTaskState state = AutostartTaskState::kMissing;
  if (SUCCEEDED(hr) && task) {
    VARIANT_BOOL en = VARIANT_FALSE;
    if (SUCCEEDED(task->get_Enabled(&en)) && en == VARIANT_TRUE) {
      state = AutostartTaskState::kEnabledCurrent;
      if (!expected_exe.empty()) {
        ITaskDefinition* def = nullptr;
        if (SUCCEEDED(task->get_Definition(&def)) && def) {
          IActionCollection* acts = nullptr;
          if (SUCCEEDED(def->get_Actions(&acts)) && acts) {
            IAction* act = nullptr;
            if (SUCCEEDED(acts->get_Item(1, &act)) && act) {
              IExecAction* exec = nullptr;
              if (SUCCEEDED(act->QueryInterface(
                      IID_IExecAction, reinterpret_cast<void**>(&exec))) &&
                  exec) {
                BSTR task_path = nullptr;
                if (SUCCEEDED(exec->get_Path(&task_path)) && task_path) {
                  std::wstring p(task_path);
                  SysFreeString(task_path);
                  // 去掉可能包裹的双引号再与当前 exe 路径比对
                  while (!p.empty() && (p.front() == L'"' || p.front() == L' ')) {
                    p.erase(p.begin());
                  }
                  while (!p.empty() && (p.back() == L'"' || p.back() == L' ')) {
                    p.pop_back();
                  }
                  if (_wcsicmp(p.c_str(), expected_exe.c_str()) != 0) {
                    state = AutostartTaskState::kEnabledStalePath;
                  }
                }
                exec->Release();
              }
              act->Release();
            }
            acts->Release();
          }
          def->Release();
        }
      }
    } else {
      state = AutostartTaskState::kDisabled;
    }
    task->Release();
  }
  root->Release();
  svc->Release();
  return state;
}

bool AutostartTaskEnabled() {
  const AutostartTaskState st = QueryAutostartTaskState(NativeExePath());
  return st == AutostartTaskState::kEnabledCurrent ||
         st == AutostartTaskState::kEnabledStalePath;
}

std::wstring CurrentUserSamName() {
  wchar_t buf[512] = {};
  ULONG len = static_cast<ULONG>(sizeof(buf) / sizeof(buf[0]));
  if (GetUserNameExW(NameSamCompatible, buf, &len) && buf[0]) {
    return std::wstring(buf);
  }
  wchar_t user[256] = {};
  DWORD ulen = static_cast<DWORD>(sizeof(user) / sizeof(user[0]));
  if (!GetUserNameW(user, &ulen) || !user[0]) {
    return {};
  }
  wchar_t dom[256] = {};
  const DWORD dlen =
      GetEnvironmentVariableW(L"USERDOMAIN", dom,
                              static_cast<DWORD>(sizeof(dom) / sizeof(dom[0])));
  if (dlen > 0 && dlen < 256) {
    return std::wstring(dom) + L"\\" + user;
  }
  return std::wstring(user);
}

bool CreateOrUpdateAutostartTask(const std::wstring& exe) {
  if (exe.empty()) return false;
  const std::wstring user_id = CurrentUserSamName();
  if (user_id.empty()) {
    LogLine(L"[autostart] cannot resolve current user SAM name");
    return false;
  }
  ComScope com;
  ITaskService* svc = nullptr;
  ITaskFolder* root = nullptr;
  if (!ConnectTaskRoot(&svc, &root)) {
    LogLine(L"[autostart] TaskScheduler connect failed, will fallback to Run");
    return false;
  }

  bool ok = false;
  ITaskDefinition* def = nullptr;
  if (SUCCEEDED(svc->NewTask(0, &def)) && def) {
    IRegistrationInfo* reg = nullptr;
    if (SUCCEEDED(def->get_RegistrationInfo(&reg)) && reg) {
      BstrGuard desc(L"DeskTidy 桌面整理开机快速启动（无延迟）");
      reg->put_Description(desc);
      reg->Release();
    }

    IPrincipal* principal = nullptr;
    if (SUCCEEDED(def->get_Principal(&principal)) && principal) {
      BstrGuard uid(user_id.c_str());
      principal->put_UserId(uid);
      principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
      principal->put_RunLevel(TASK_RUNLEVEL_LUA);
      principal->Release();
    }

    ITaskSettings* settings = nullptr;
    if (SUCCEEDED(def->get_Settings(&settings)) && settings) {
      settings->put_StartWhenAvailable(VARIANT_TRUE);
      settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
      settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
      settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
      BstrGuard no_limit(L"PT0S");
      settings->put_ExecutionTimeLimit(no_limit);
      settings->Release();
    }

    ITriggerCollection* triggers = nullptr;
    if (SUCCEEDED(def->get_Triggers(&triggers)) && triggers) {
      ITrigger* trig = nullptr;
      if (SUCCEEDED(triggers->Create(TASK_TRIGGER_LOGON, &trig)) && trig) {
        ILogonTrigger* logon = nullptr;
        if (SUCCEEDED(trig->QueryInterface(IID_ILogonTrigger,
                                           reinterpret_cast<void**>(&logon))) &&
            logon) {
          BstrGuard id(L"DeskTidyLogon");
          logon->put_Id(id);
          // 必须绑定当前用户 UserId，否则 Windows 视为「所有用户登录触发」需要管理员权限
          // 并在标准用户下报 0x80070005 (E_ACCESSDENIED)。
          BstrGuard uid(user_id.c_str());
          logon->put_UserId(uid);
          // 显式置零延迟（标准 ISO-8601 PT0S），进桌面即启动。
          BstrGuard no_delay(L"PT0S");
          logon->put_Delay(no_delay);
          logon->Release();
        }
        trig->Release();
      }
      triggers->Release();
    }

    IActionCollection* actions = nullptr;
    if (SUCCEEDED(def->get_Actions(&actions)) && actions) {
      IAction* act = nullptr;
      if (SUCCEEDED(actions->Create(TASK_ACTION_EXEC, &act)) && act) {
        IExecAction* exec = nullptr;
        if (SUCCEEDED(act->QueryInterface(IID_IExecAction,
                                          reinterpret_cast<void**>(&exec))) &&
            exec) {
          BstrGuard path(exe.c_str());
          exec->put_Path(path);
          const size_t slash = exe.find_last_of(L"\\/");
          if (slash != std::wstring::npos && slash > 0) {
            const std::wstring dir = exe.substr(0, slash);
            BstrGuard wd(dir.c_str());
            exec->put_WorkingDirectory(wd);
          }
          exec->Release();
        }
        act->Release();
      }
      actions->Release();
    }

    IRegisteredTask* registered = nullptr;
    BstrGuard name(kTaskName);
    VARIANT empty{};
    VariantInit(&empty);
    const HRESULT hr = root->RegisterTaskDefinition(
        name, def, TASK_CREATE_OR_UPDATE, empty, empty,
        TASK_LOGON_INTERACTIVE_TOKEN, empty, &registered);
    if (SUCCEEDED(hr) && registered) {
      ok = true;
      registered->Release();
      LogLine(L"[autostart] registered logon task -> %s", exe.c_str());
    } else {
      LogLine(L"[autostart] RegisterTaskDefinition failed hr=0x%08x",
              static_cast<unsigned>(hr));
    }
    def->Release();
  }
  root->Release();
  svc->Release();
  return ok;
}

bool DeleteAutostartTask() {
  ComScope com;
  ITaskService* svc = nullptr;
  ITaskFolder* root = nullptr;
  if (!ConnectTaskRoot(&svc, &root)) return false;
  BstrGuard name(kTaskName);
  const HRESULT hr = root->DeleteTask(name, 0);
  root->Release();
  svc->Release();
  return SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
}

bool RunValuePresent(bool* has_any_key_out = nullptr) {
  if (has_any_key_out) *has_any_key_out = false;
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &key) !=
      ERROR_SUCCESS) {
    return false;
  }
  wchar_t buf[1024] = {};
  DWORD type = 0;
  DWORD size = sizeof(buf) - sizeof(wchar_t);
  const LONG rc = RegQueryValueExW(key, kRunValueName, nullptr, &type,
                                   reinterpret_cast<BYTE*>(buf), &size);
  RegCloseKey(key);
  if (rc != ERROR_SUCCESS) {
    return false;
  }
  if (has_any_key_out) *has_any_key_out = true;
  if ((type != REG_SZ && type != REG_EXPAND_SZ) || size <= sizeof(wchar_t)) {
    return false;
  }
  buf[size / sizeof(wchar_t)] = L'\0';
  std::wstring val(buf);
  // 去掉首尾空白与引号，校验有效命令非空（防止空 REG_SZ 误判为已启用）
  size_t a = 0;
  while (a < val.size() && (val[a] == L' ' || val[a] == L'\t' || val[a] == L'"')) ++a;
  size_t b = val.size();
  while (b > a && (val[b - 1] == L' ' || val[b - 1] == L'\t' || val[b - 1] == L'"')) --b;
  return b > a;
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
  if (AutostartTaskEnabled()) {
    return true;
  }
  // 兼容降级路径：HKCU Run 有效且未被任务管理器禁用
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
    DeleteAutostartTask();
    const bool removed = RemoveRunValue();
    RemoveApproved();
    RemoveLegacyApproved();
    RemoveLegacyShortcuts();
    return removed && !RunValuePresent() && !AutostartTaskEnabled();
  }

  const std::wstring exe = NativeExePath();
  if (exe.empty()) {
    return false;
  }
  // 优先写入无延迟登录计划任务；成功后清理 Run 键避免开机重复启动。
  if (CreateOrUpdateAutostartTask(exe)) {
    RemoveRunValue();
    RemoveApproved();
    RemoveLegacyShortcuts();
    RemoveLegacyApproved();
    return true;
  }
  // 计划任务服务不可用时降级写 HKCU\Run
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
  bool has_run_key = false;
  const bool has_valid_run = RunValuePresent(&has_run_key);

  const std::wstring exe = NativeExePath();
  if (exe.empty()) {
    return;
  }
  const AutostartTaskState task_state = QueryAutostartTaskState(exe);
  // 若登录计划任务已启用但指向了旧安装目录，自动刷新到当前 exe 路径。
  if (task_state == AutostartTaskState::kEnabledStalePath) {
    if (CreateOrUpdateAutostartTask(exe)) {
      LogLine(L"[autostart] refreshed stale logon task -> %s", exe.c_str());
    }
    return;
  }
  // 已有旧 HKCU\Run 项（含损坏的空值）或旧启动快捷方式时，平滑升级为无延迟登录计划任务。
  if (!python_lnk && !native_lnk && !has_run_key) {
    return;
  }
  if (CreateOrUpdateAutostartTask(exe)) {
    RemoveRunValue();
    RemoveApproved();
    RemoveLegacyShortcuts();
    RemoveLegacyApproved();
    LogLine(L"[autostart] upgraded to logon task -> %s (py_lnk=%d native_lnk=%d run_valid=%d)",
            exe.c_str(), python_lnk ? 1 : 0, native_lnk ? 1 : 0,
            has_valid_run ? 1 : 0);
    return;
  }
  if (!SetRunValue(L"\"" + exe + L"\"")) {
    LogLine(L"[autostart] migration aborted: SetRunValue failed, keeping legacy shortcuts");
    return;
  }
  WriteApprovedEnabled();
  RemoveLegacyShortcuts();
  RemoveLegacyApproved();
  LogLine(L"[autostart] migrated legacy shortcut -> %s (py_lnk=%d native_lnk=%d)",
          exe.c_str(), python_lnk ? 1 : 0, native_lnk ? 1 : 0);
}
