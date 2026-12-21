#include "tools_misc.h"
#include "gdiplus_encoder.h"

#include "app_prefs.h"
#include "display_geom.h"
#include "help_center.h"
#include "i18n.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "prompt_text.h"
#include "screen_record.h"
#include "security_guards.h"
#include "toast.h"
#include "tool_paths.h"
#include "update_check.h"

#include <Shellapi.h>
#include <ShlObj.h>
#include <shobjidl.h>
#include <objidl.h>
#include <gdiplus.h>

#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#pragma comment(lib, "gdiplus.lib")

namespace {

struct GdiplusOnce {
  ULONG_PTR token = 0;
  GdiplusOnce() {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
  // Intentionally omit GdiplusShutdown in static destructor: calling
  // GdiplusShutdown during CRT exit / loader lock can deadlock or crash if
  // other static GDI+ objects have not yet been destroyed.
};

GdiplusOnce& Gdi() {
  static GdiplusOnce g;
  return g;
}

}  // namespace

std::wstring BrowseFolderDialog(HWND owner, const wchar_t* title) {
  BROWSEINFOW bi{};
  bi.hwndOwner = owner;
  bi.lpszTitle = title ? title : L"选择文件夹";
  bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
  LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
  if (!pidl) {
    return {};
  }
  wchar_t path[MAX_PATH] = {};
  SHGetPathFromIDListW(pidl, path);
  CoTaskMemFree(pidl);
  return path;
}

std::wstring ResolveRecordOutputDir() {
  AppPrefs prefs = LoadAppPrefs();
  if (!prefs.record_output_dir.empty()) {
    return prefs.record_output_dir;
  }
  const std::wstring dir = JoinPath(ExeDir(), L"录屏");
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

bool BrowseRecordOutputDir(HWND owner) {
  const std::wstring path =
      BrowseFolderDialog(owner, L"选择录屏保存文件夹");
  if (path.empty()) {
    return false;
  }
  AppPrefs prefs = LoadAppPrefs();
  prefs.record_output_dir = path;
  SaveAppPrefs(prefs);
  return true;
}

void ResetRecordOutputDir() {
  AppPrefs prefs = LoadAppPrefs();
  prefs.record_output_dir.clear();
  SaveAppPrefs(prefs);
}

bool CaptureRegionToPng(HWND owner) {
  (void)owner;
  // Fallback fullscreen capture (region overlay is preferred via App).
  // Capture the whole VIRTUAL desktop so multi-monitor setups (incl. negative
  // coordinates) are covered, not just the primary screen.
  Gdi();
  const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (w <= 0 || h <= 0) {
    return false;
  }
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP bmp = mem ? CreateCompatibleBitmap(screen, w, h) : nullptr;
  if (!mem || !bmp) {
    if (bmp) {
      DeleteObject(bmp);
    }
    if (mem) {
      DeleteDC(mem);
    }
    ReleaseDC(nullptr, screen);
    return false;
  }
  HGDIOBJ old = SelectObject(mem, bmp);
  BitBlt(mem, 0, 0, w, h, screen, left, top, SRCCOPY);
  // 必须先将 HBITMAP 从内存 DC 解绑，再构造 Gdiplus::Bitmap 并确保先析构再 DeleteObject。
  SelectObject(mem, old);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);

  PWSTR pics = nullptr;
  std::wstring dir = NativeDataDir();
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics)) &&
      pics) {
    dir = JoinPath(pics, L"DeskTidyNative");
    CoTaskMemFree(pics);
    CreateDirectoryW(dir.c_str(), nullptr);
  }
  wchar_t name[64];
  SYSTEMTIME st{};
  GetLocalTime(&st);
  swprintf_s(name, L"shot_%04d%02d%02d_%02d%02d%02d.png", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  const std::wstring path = JoinPath(dir, name);

  bool ok = false;
  {
    Gdiplus::Bitmap bitmap(bmp, nullptr);
    CLSID clsid{};
    if (GetGdiplusEncoderClsid(L"image/png", &clsid) >= 0) {
      ok = bitmap.Save(path.c_str(), &clsid, nullptr) == Gdiplus::Ok;
    }
  }
  DeleteObject(bmp);
  if (ok) {
    ShowToast(std::wstring(L"全屏截图已保存：") + path);
  }
  return ok;
}

bool StartScreenRecord(HWND owner) { return ToggleScreenRecord(owner); }

void ConfigureScreenRecord(HWND owner) {
  AppPrefs prefs = LoadAppPrefs();
  bool ok = false;

  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.user_data_subdir = L"webview2-rec-cfg";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\record_cfg.html");
  if (dlg.html_path.empty()) {
    MistAlert(owner, Tr("record_title").c_str(), L"找不到 record_cfg.html",
              MistMsgTone::Warn);
    return;
  }
  dlg.build_state = [&]() {
    int q = prefs.record_quality;
    if (q < 0 || q > 2) {
      q = 2;
    }
    int fps = prefs.record_fps;
    if (fps < 15 || fps > 60) {
      fps = 30;
    }
    const std::vector<std::wstring> mics = ListAudioCaptureDevices();
    std::wstring json = L"{\"type\":\"state\",\"seconds\":";
    json += std::to_wstring(prefs.record_seconds);
    json += L",\"fps\":";
    json += std::to_wstring(fps);
    json += L",\"dir\":\"";
    json += MistJsonEscape(prefs.record_output_dir);
    json += L"\",\"quality\":";
    json += std::to_wstring(q);
    json += L",\"mic\":\"";
    json += MistJsonEscape(prefs.record_mic);
    json += L"\",\"mics\":[";
    for (size_t i = 0; i < mics.size(); ++i) {
      if (i) {
        json += L',';
      }
      json += L'"';
      json += MistJsonEscape(mics[i]);
      json += L'"';
    }
    json += L"]}";
    return json;
  };
  // Folder picker from WebMessageReceived freezes the mist host — defer.
  constexpr WPARAM kDeferBrowse = 1;
  dlg.on_deferred = [&](WPARAM op, LPARAM) {
    if (op != kDeferBrowse) {
      return;
    }
    HWND parent = dlg.hwnd ? dlg.hwnd : owner;
    const std::wstring path =
        BrowseFolderDialog(parent, L"选择录屏保存文件夹");
    if (path.empty()) {
      return;
    }
    prefs.record_output_dir = path;
    std::wstring msg = L"{\"type\":\"dir_picked\",\"path\":\"";
    msg += MistJsonEscape(path);
    msg += L"\"}";
    MistWebDialogPostJson(&dlg, msg);
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"browse") {
      if (dlg.hwnd) {
        PostMessageW(dlg.hwnd, WM_APP + 81, kDeferBrowse, 0);
      }
      return false;
    }
    if (id == L"save") {
      prefs.record_seconds = MistJsonIntField(json, L"seconds", 0);
      if (prefs.record_seconds < 0) {
        prefs.record_seconds = 0;
      }
      prefs.record_output_dir = MistJsonStringField(json, L"dir");
      prefs.record_quality = MistJsonIntField(json, L"quality", 2);
      if (prefs.record_quality < 0 || prefs.record_quality > 2) {
        prefs.record_quality = 2;
      }
      prefs.record_fps = MistJsonIntField(json, L"fps", 30);
      if (prefs.record_fps < 15 || prefs.record_fps > 60) {
        prefs.record_fps = 30;
      }
      prefs.record_mic = MistJsonStringField(json, L"mic");
      ok = true;
      return true;
    }
    if (id == L"cancel") {
      return true;
    }
    return false;
  };

  MistWebDialogRun(&dlg, Tr("record_settings").c_str(), 560, 480);
  if (ok) {
    // 模态弹窗期间托盘/热键可能修改了其他偏好，重新加载并仅合并录屏字段。
    AppPrefs latest = LoadAppPrefs();
    latest.record_seconds = prefs.record_seconds;
    latest.record_output_dir = prefs.record_output_dir;
    latest.record_quality = prefs.record_quality;
    latest.record_fps = prefs.record_fps;
    latest.record_mic = prefs.record_mic;
    SaveAppPrefs(latest);
    ShowToast(Tr("record_saved"));
  }
}

void OpenCalculator() {
  // 真实行为：已有计算器窗口则恢复并置前，没有则启动系统计算器。
  // 不做「再次操作最小化」的切换——设置页文案按此口径写，
  // 不要再承诺最小化（审计 #10）。
  HWND found = nullptr;
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(hwnd)) {
          return TRUE;
        }
        wchar_t cls[128] = {};
        GetClassNameW(hwnd, cls, 128);
        if (wcscmp(cls, L"ApplicationFrameWindow") != 0 &&
            wcscmp(cls, L"CalcFrame") != 0) {
          return TRUE;
        }
        wchar_t title[256] = {};
        GetWindowTextW(hwnd, title, 256);
        if (!title[0]) {
          return TRUE;
        }
        if (_wcsicmp(title, L"计算器") == 0 ||
            _wcsicmp(title, L"Calculator") == 0) {
          *reinterpret_cast<HWND*>(lp) = hwnd;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&found));
  if (found) {
    ShowWindow(found, SW_RESTORE);
    SetForegroundWindow(found);
    return;
  }
  if (ShellExecuteW(nullptr, L"open", L"calc.exe", nullptr, nullptr,
                    SW_SHOWNORMAL) <= reinterpret_cast<HINSTANCE>(32)) {
    ShellExecuteW(nullptr, L"open", L"calculator:", nullptr, nullptr,
                  SW_SHOWNORMAL);
  }
}

void ShowAppHelp(HWND owner) { ShowAppHelpCenter(owner); }

void OpenUpdatePage(HWND owner) { CheckForUpdates(owner); }

bool SendPathsToRecycleBin(const std::vector<std::wstring>& raw_paths,
                           HWND owner) {
  // Pet drag-to-trash guardrails (AUDIT3 P1-6): protected paths are
  // refused, anything that cannot reach the Recycle Bin (network shares,
  // removable media, UNC) is refused rather than permanently deleted,
  // and batch/folder drops ask first. A single local file goes straight
  // to the bin (recoverable) to keep the pet interaction fluid.
  if (raw_paths.size() > 256) {
    MistAlert(owner, L"移到回收站",
              L"一次拖入的项目太多（超过 256 项），已取消。", MistMsgTone::Warn);
    return false;
  }
  std::vector<std::wstring> system_dirs;
  {
    wchar_t win[MAX_PATH] = {};
    if (GetWindowsDirectoryW(win, MAX_PATH)) system_dirs.push_back(win);
    for (const wchar_t* env :
         {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramData"}) {
      wchar_t buf[MAX_PATH] = {};
      if (GetEnvironmentVariableW(env, buf, MAX_PATH)) {
        system_dirs.push_back(buf);
      }
    }
  }
  const std::vector<std::wstring> protected_dirs = {NativeDataDir(),
                                                    NativeExeDir()};

  std::vector<std::wstring> paths;
  std::vector<std::wstring> blocked;
  bool any_folder = false;
  for (const auto& p : raw_paths) {
    if (p.empty()) continue;
    const DWORD attr = GetFileAttributesW(p.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
      blocked.push_back(p);
      continue;
    }
    std::wstring lower = p;
    for (auto& c : lower) {
      if (c == L'/') c = L'\\';
      c = secguard::LowerAsciiW(c);
    }
    const bool in_recycle_bin =
        lower.find(L"\\$recycle.bin\\") != std::wstring::npos ||
        lower.find(L"\\recycler\\") != std::wstring::npos;
    // Recycle Bin only exists on local fixed volumes.
    wchar_t volume[MAX_PATH] = {};
    const bool fixed_local =
        GetVolumePathNameW(p.c_str(), volume, MAX_PATH) &&
        GetDriveTypeW(volume) == DRIVE_FIXED;
    if (in_recycle_bin || !fixed_local ||
        secguard::IsProtectedTrashPath(p, system_dirs, protected_dirs)) {
      blocked.push_back(p);
      continue;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) any_folder = true;
    paths.push_back(p);
  }
  if (paths.empty()) {
    if (!blocked.empty()) {
      MistAlert(owner, L"移到回收站",
                L"所拖项目位于受保护位置，或不在本地固定磁盘上"
                L"（网络/移动介质无法进回收站），已拒绝删除。",
                MistMsgTone::Warn);
    }
    return false;
  }
  if (paths.size() > 1 || any_folder || !blocked.empty()) {
    std::wstring msg = L"确定把 " + std::to_wstring(paths.size()) +
                       L" 项移到回收站吗？";
    if (any_folder) msg += L"\n其中包含文件夹。";
    if (!blocked.empty()) {
      msg += L"\n另有 " + std::to_wstring(blocked.size()) +
             L" 项位于受保护位置或非本地固定磁盘，将被跳过（不删除）。";
    }
    if (!MistConfirm(owner, L"移到回收站", msg.c_str(),
                     MistMsgTone::Danger)) {
      return false;
    }
  }
  size_t chars = 1;
  for (const auto& p : paths) {
    chars += p.size() + 1;
  }
  std::vector<wchar_t> buf(chars, L'\0');
  wchar_t* dest = buf.data();
  for (const auto& p : paths) {
    wcscpy_s(dest, p.size() + 1, p.c_str());
    dest += p.size() + 1;
  }
  SHFILEOPSTRUCTW op{};
  op.hwnd = owner;
  op.wFunc = FO_DELETE;
  op.pFrom = buf.data();
  // ALLOWUNDO = Recycle Bin. Confirmation is ours above; SILENT keeps the
  // shell from adding its own progress/confirm UI.
  op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
  const bool ok = SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
  // Partial success (some blocked) reports false so the caller toasts it,
  // while already-deleted paths are still cleaned up by existence checks.
  return ok && blocked.empty();
}
