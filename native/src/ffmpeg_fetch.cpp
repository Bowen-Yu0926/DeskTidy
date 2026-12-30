#include <cstdlib>
#include "ffmpeg_fetch.h"

#include "ipc_guard.h"
#include "log.h"
#include "mist_msg.h"
#include "paths_util.h"
#include "theme_surface.h"
#include "tool_paths.h"
#include "update_release_guard.h"

#include <ShlObj.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace {

// Pinned FFmpeg build (AUDIT3 P1-5): a dated autobuild tag — the
// month-end build upstream keeps for two years — plus its SHA-256 from
// that release's checksums.sha256, verified before anything is extracted
// or executed. Update URL + hash together with each app release; never
// point this at the mutable "latest" alias. Pinned 2026-12-21.
constexpr wchar_t kPinnedUrl[] =
    L"https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/"
    L"autobuild-2026-11-30-12-45/"
    L"ffmpeg-N-129410-g7deb6639f9-win64-gpl-shared.zip";
constexpr char kPinnedSha256[] =
    "0cad1b18be7c4b2f33bca6f64d2218259a04758fce08b0f7ca590b128176000e";
constexpr ULONGLONG kMaxDownloadBytes = 256ull * 1024 * 1024;
constexpr uint64_t kMaxExtractedBytes = 1024ull * 1024 * 1024;
constexpr uint64_t kMaxEntryBytes = 512ull * 1024 * 1024;

std::wstring GetEnvW(const wchar_t* name) {
  wchar_t* v = nullptr;
  size_t len = 0;
  if (_wdupenv_s(&v, &len, name) != 0 || !v) {
    return L"";
  }
  std::wstring out(v);
  free(v);
  return out;
}

bool FileExistsW(const std::wstring& path) {
  const DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring FfmpegCacheDir() {
  // 统一落盘至 NativeDataDir()\ffmpeg（便携与非便携模式一致，与 FindAllFfmpegExes
  // 高优目录对齐，避免下载后下次又命中旧残缺 ffmpeg 陷入重下死循环）。
  const std::wstring data_dir = NativeDataDir();
  if (!data_dir.empty()) {
    CreateDirectoryW(data_dir.c_str(), nullptr);
    std::wstring dir = JoinPath(data_dir, L"ffmpeg");
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
  }
  std::wstring base = GetEnvW(L"USERPROFILE");
  if (base.empty()) {
    base = L"C:\\";
  }
  std::wstring dir = JoinPath(base, L".desktidy");
  CreateDirectoryW(dir.c_str(), nullptr);
  dir = JoinPath(dir, L"ffmpeg");
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

// Run ffmpeg hidden, capture stdout+stderr. Returns process exit presence
// (false when CreateProcess fails); output always appended to `out`.
bool RunCapture(const std::wstring& exe, const std::wstring& args,
                std::string* out) {
  std::wstring cmd = L"\"" + exe + L"\" " + args;
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) {
    return false;
  }
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = wr;
  si.hStdError = wr;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(L'\0');
  if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    CloseHandle(rd);
    CloseHandle(wr);
    return false;
  }
  CloseHandle(wr);
  // ffmpeg 能力探测走 UI 线程。同步 ReadFile 在进程卡住时会无限等待；
  // 用 PeekNamedPipe + 短休眠轮询，超时后强杀子进程并报告探测失败。
  constexpr DWORD kProbeTimeoutMs = 15000;
  const ULONGLONG deadline = GetTickCount64() + kProbeTimeoutMs;
  bool timed_out = false;
  char chunk[4096];
  DWORD read = 0;
  for (;;) {
    // 必须在每轮循环检查：持续输出 stderr 的进程永远走不到 avail==0 分支。
    if (GetTickCount64() >= deadline) {
      timed_out = true;
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 1000);
      break;
    }
    DWORD avail = 0;
    if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) {
      break;
    }
    if (avail == 0) {
      if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
        DWORD tail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &tail, nullptr) || tail == 0) {
          break;  // 进程已退出且管道确认已排空
        }
        avail = tail;
      } else {
        Sleep(10);
        continue;
      }
    }
    if (!ReadFile(rd, chunk, (std::min)(static_cast<DWORD>(sizeof(chunk)), avail),
                  &read, nullptr) || read == 0) {
      break;
    }
    out->append(chunk, read);
  }
  WaitForSingleObject(pi.hProcess, 1000);
  CloseHandle(rd);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return !timed_out;
}

}  // namespace

bool ValidateRecordingFfmpeg(const std::wstring& exe, std::wstring* error_out) {
  if (!FileExistsW(exe)) {
    if (error_out) {
      *error_out = L"未找到 ffmpeg 可执行文件";
    }
    return false;
  }
  std::string demuxers;
  std::string encoders;
  if (!RunCapture(exe, L"-hide_banner -demuxers", &demuxers) ||
      !RunCapture(exe, L"-hide_banner -encoders", &encoders)) {
    if (error_out) {
      *error_out = L"无法运行 ffmpeg 探测能力";
    }
    return false;
  }
  const bool has_gdigrab = demuxers.find("gdigrab") != std::string::npos;
  const bool has_lavfi = demuxers.find("lavfi") != std::string::npos;
  const bool has_h264mf = encoders.find("h264_mf") != std::string::npos;
  const bool has_libx264 = encoders.find("libx264") != std::string::npos;
  LogLine(L"[ffmpeg] probe %s: gdigrab=%d lavfi=%d h264_mf=%d libx264=%d",
          exe.c_str(), has_gdigrab ? 1 : 0, has_lavfi ? 1 : 0,
          has_h264mf ? 1 : 0, has_libx264 ? 1 : 0);
  std::wstring missing;
  if (!has_gdigrab || !has_lavfi) {
    missing += L"缺少采集输入（gdigrab/lavfi）";
  }
  if (!has_h264mf && !has_libx264) {
    if (!missing.empty()) {
      missing += L"；";
    }
    missing += L"缺少 H.264 编码器（h264_mf/libx264）";
  }
  if (!missing.empty()) {
    if (error_out) {
      *error_out = missing;
    }
    return false;
  }
  return true;
}

std::wstring PreferredRecordingEncoder(const std::wstring& exe) {
  std::string encoders;
  if (!RunCapture(exe, L"-hide_banner -encoders", &encoders)) {
    return L"libx264";
  }
  if (encoders.find("h264_mf") != std::string::npos) {
    return L"h264_mf";
  }
  return L"libx264";
}

namespace {

// --- Minimal progress window (modeless, pumped during download) ------------

constexpr wchar_t kProgClass[] = L"DeskTidyNativeFfProg";
HWND g_prog_hwnd = nullptr;
std::atomic<ULONGLONG> g_prog_done{0};
std::atomic<ULONGLONG> g_prog_total{0};
bool g_prog_reg = false;

LRESULT CALLBACK ProgProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      // Six-theme derived (was hard-coded light); system colours only if
      // no palette has been published yet.
      theme_surface::Palette pal;
      const bool themed = theme_surface::CurrentPalette(&pal);
      HBRUSH br = CreateSolidBrush(
          themed ? pal.bg_mid : GetSysColor(COLOR_WINDOW));
      FillRect(hdc, &rc, br);
      DeleteObject(br);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, themed ? pal.ink : GetSysColor(COLOR_WINDOWTEXT));
      ULONGLONG done = g_prog_done.load();
      ULONGLONG total = g_prog_total.load();
      wchar_t line[256];
      if (total > 0) {
        swprintf_s(line, L"正在下载 FFmpeg …  %.1f MB / %.1f MB",
                   done / 1048576.0, total / 1048576.0);
      } else {
        swprintf_s(line, L"正在下载 FFmpeg …  %.1f MB", done / 1048576.0);
      }
      DrawTextW(hdc, line, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_DESTROY:
      if (g_prog_hwnd == hwnd) {
        g_prog_hwnd = nullptr;
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void ShowProgress(HINSTANCE inst) {
  if (!g_prog_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ProgProc;
    wc.hInstance = inst;
    wc.lpszClassName = kProgClass;
    wc.hbrBackground = nullptr;
    RegisterClassExW(&wc);
    g_prog_reg = true;
  }
  g_prog_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kProgClass,
                                L"FFmpeg", WS_POPUP | WS_CAPTION, 0, 0, 360, 64,
                                nullptr, nullptr, inst, nullptr);
  if (g_prog_hwnd) {
    RECT rc{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0);
    SetWindowPos(g_prog_hwnd, HWND_TOPMOST, rc.right - 380, rc.bottom - 84, 360,
                 64, SWP_NOACTIVATE);
    ShowWindow(g_prog_hwnd, SW_SHOWNOACTIVATE);
  }
}

void CloseProgress() {
  if (g_prog_hwnd) {
    DestroyWindow(g_prog_hwnd);
    g_prog_hwnd = nullptr;
  }
}

std::atomic<bool> g_quit_requested{false};

void Pump() {
  MSG m;
  while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
    if (m.message == WM_QUIT) {
      g_quit_requested.store(true, std::memory_order_release);
      PostQuitMessage(static_cast<int>(m.wParam));
      return;
    }
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  if (g_prog_hwnd && IsWindow(g_prog_hwnd)) {
    InvalidateRect(g_prog_hwnd, nullptr, FALSE);
    UpdateWindow(g_prog_hwnd);
  }
}

bool DownloadToFile(const std::wstring& url, const std::wstring& dest,
                    std::wstring* error) {
  URL_COMPONENTS uc{};
  wchar_t host[256] = {};
  wchar_t path[2048] = {};
  wchar_t extra[8192] = {};
  uc.dwStructSize = sizeof(uc);
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  // "?query#fragment" lives in lpszExtraInfo, not lpszUrlPath — reading
  // only the path would drop a signed query (same fix as update_check).
  uc.lpszExtraInfo = extra;
  uc.dwExtraInfoLength = 8192;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
    if (error) {
      *error = L"无法解析下载地址";
    }
    return false;
  }
  HINTERNET session = WinHttpOpen(L"DeskTidyNative-FFmpeg",
                                  WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                  0);
  if (!session) {
    session = WinHttpOpen(L"DeskTidyNative-FFmpeg",
                          WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  }
  if (!session) {
    if (error) {
      *error = L"初始化网络失败";
    }
    return false;
  }
  WinHttpSetTimeouts(session, 8000, 8000, 60000, 60000);
  const std::wstring target = updguard::JoinRequestTarget(
      std::wstring(path, uc.dwUrlPathLength),
      std::wstring(extra, uc.dwExtraInfoLength));
  HINTERNET conn = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
  HINTERNET req =
      conn ? WinHttpOpenRequest(conn, L"GET", target.c_str(), nullptr,
                                WINHTTP_NO_REFERER,
                                WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
           : nullptr;
  DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
  if (req) {
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                     sizeof(policy));
  }
  bool ok = false;
  if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(req, nullptr)) {
    DWORD status = 0, status_size = sizeof(status);
    WinHttpQueryHeaders(req,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
      if (error) {
        wchar_t buf[64];
        swprintf_s(buf, L"下载失败（HTTP %lu）", status);
        *error = buf;
      }
    } else {
      ULONGLONG total = 0;
      DWORD len = 0;
      if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                               WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &len,
                               WINHTTP_NO_HEADER_INDEX) &&
          GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
        std::vector<wchar_t> v(len / sizeof(wchar_t) + 2, L'\0');
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                                WINHTTP_HEADER_NAME_BY_INDEX, v.data(), &len,
                                WINHTTP_NO_HEADER_INDEX)) {
          total = _wcstoui64(v.data(), nullptr, 10);
        }
      }
      if (total > kMaxDownloadBytes) {
        if (error) *error = L"下载文件异常过大，已中止";
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        return false;
      }
      g_prog_total.store(total);
      g_prog_done.store(0);
      FILE* f = nullptr;
      // CREATE_NEW semantics via "wbx": never truncate/follow a planted file.
      if (_wfopen_s(&f, dest.c_str(), L"wbx") == 0 && f) {
        ULONGLONG done = 0;
        for (;;) {
          DWORD avail = 0;
          if (!WinHttpQueryDataAvailable(req, &avail)) {
            ok = false;
            break;
          }
          if (avail == 0) {
            // A connection that dies mid-transfer reports EOF too. If the
            // server told us the expected size, require an exact match or we
            // would extract a truncated ZIP over a working ffmpeg install.
            ok = done > 0 && (total == 0 || done == total);
            break;
          }
          std::vector<BYTE> chunk(avail);
          DWORD read = 0;
          if (!WinHttpReadData(req, chunk.data(), avail, &read) || read == 0) {
            break;
          }
          if (done + read > kMaxDownloadBytes) {
            if (error) *error = L"下载文件异常过大，已中止";
            break;
          }
          if (fwrite(chunk.data(), 1, read, f) != read) {
            if (error) {
              *error = L"写入文件失败（磁盘空间不足）";
            }
            break;
          }
          done += read;
          g_prog_done.store(done);
          Pump();
          if (g_quit_requested.load(std::memory_order_acquire)) {
            if (error) {
              *error = L"下载已取消";
            }
            break;
          }
        }
        fclose(f);
      }
      if (!ok && error && *error == L"") {
        *error = L"下载失败（连接中断）";
      }
    }
  } else if (error) {
    *error = L"下载失败（无法连接）";
  }
  if (req) {
    WinHttpCloseHandle(req);
  }
  if (conn) {
    WinHttpCloseHandle(conn);
  }
  WinHttpCloseHandle(session);
  return ok;
}

bool RunAndWait(const std::wstring& cmd) {
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(L'\0');
  if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    return false;
  }
  const DWORD wr = WaitForSingleObject(pi.hProcess, 120000);
  DWORD code = 1;
  if (wr == WAIT_OBJECT_0) {
    GetExitCodeProcess(pi.hProcess, &code);
  } else {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return wr == WAIT_OBJECT_0 && code == 0;
}

bool ExtractZip(const std::wstring& zip, const std::wstring& dest_dir,
                std::wstring* error) {
  wchar_t sys[MAX_PATH];
  GetSystemDirectoryW(sys, MAX_PATH);
  std::wstring tar = JoinPath(sys, L"tar.exe");
  std::wstring cmd;
  if (FileExistsW(tar)) {
    cmd = L"\"" + tar + L"\" -xf \"" + zip + L"\" -C \"" + dest_dir + L"\"";
  } else {
    auto esc_sq = [](const std::wstring& s) {
      std::wstring o;
      o.reserve(s.size() + 4);
      for (wchar_t c : s) {
        if (c == L'\'') o += L"''";
        else o.push_back(c);
      }
      return o;
    };
    const std::wstring ps =
        JoinPath(sys, L"WindowsPowerShell\\v1.0\\powershell.exe");
    cmd = L"\"" + ps +
          L"\" -NoProfile -ExecutionPolicy Bypass -Command "
          L"\"Expand-Archive -LiteralPath '" +
          esc_sq(zip) + L"' -DestinationPath '" + esc_sq(dest_dir) + L"' -Force\"";
  }
  if (!RunAndWait(cmd)) {
    if (error) {
      *error = L"解压失败（找不到解压工具）";
    }
    return false;
  }
  return true;
}

// Recursively find a file by name under `root`.
bool FindFileRecursive(const std::wstring& root, const wchar_t* name,
                       std::wstring* out, int depth = 0) {
  if (depth > 8) return false;
  WIN32_FIND_DATAW fd{};
  HANDLE h =
      FindFirstFileW(JoinPath(root, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  do {
    if (fd.cFileName[0] == L'.' && fd.cFileName[1] == 0) {
      continue;
    }
    if (fd.cFileName[0] == L'.' && fd.cFileName[1] == L'.' &&
        fd.cFileName[2] == 0) {
      continue;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      continue;  // never follow links out of the staging tree
    }
    const std::wstring full = JoinPath(root, fd.cFileName);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (FindFileRecursive(full, name, out, depth + 1)) {
        FindClose(h);
        return true;
      }
    } else if (_wcsicmp(fd.cFileName, name) == 0) {
      *out = full;
      FindClose(h);
      return true;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return false;
}

std::wstring DirOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L'\\');
  return (slash != std::wstring::npos) ? path.substr(0, slash) : path;
}

void RemoveTreeRecursive(const std::wstring& dir) {
  if (dir.empty()) return;
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
        continue;
      }
      const std::wstring child = JoinPath(dir, fd.cFileName);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        // Unlink the link itself; recursing would delete its target.
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          RemoveDirectoryW(child.c_str());
        } else {
          DeleteFileW(child.c_str());
        }
      } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        RemoveTreeRecursive(child);
      } else {
        SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(child.c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
}

std::string Sha256FileHex(const std::wstring& path) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  std::string out;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) ==
          0 &&
      BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
    std::vector<BYTE> buf(1 << 20);
    bool ok = true;
    for (;;) {
      DWORD read = 0;
      if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read,
                    nullptr)) {
        ok = false;
        break;
      }
      if (read == 0) break;
      if (BCryptHashData(hash, buf.data(), read, 0) != 0) {
        ok = false;
        break;
      }
    }
    unsigned char digest[32] = {};
    if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
      static constexpr char kHex[] = "0123456789abcdef";
      for (unsigned char c : digest) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0xF]);
      }
    }
  }
  if (hash) BCryptDestroyHash(hash);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  CloseHandle(h);
  return out;
}

bool ReadFileRange(const std::wstring& path, uint64_t offset, size_t size,
                   std::vector<uint8_t>* out) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER pos{};
  pos.QuadPart = static_cast<LONGLONG>(offset);
  bool ok = SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) != FALSE;
  out->assign(size, 0);
  size_t done = 0;
  while (ok && done < size) {
    DWORD read = 0;
    ok = ReadFile(h, out->data() + done,
                  static_cast<DWORD>(size - done), &read, nullptr) &&
         read > 0;
    done += read;
  }
  CloseHandle(h);
  return ok && done == size;
}

// Verify the downloaded zip before extraction: pinned SHA-256 first, then
// central-directory entry validation (no Zip Slip, symlinks, encryption,
// oversize entries) so the extractor only ever sees a sane archive.
bool VerifyPinnedZip(const std::wstring& zip, std::wstring* error) {
  const std::string digest = Sha256FileHex(zip);
  if (!secguard::Sha256HexEqual(digest, kPinnedSha256)) {
    LogLine(L"[ffmpeg] sha256 mismatch: got %s", WidenUtf8(digest).c_str());
    if (error) *error = L"下载文件校验失败（SHA-256 不匹配），已中止安装";
    return false;
  }
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(zip.c_str(), GetFileExInfoStandard, &fad)) {
    if (error) *error = L"无法读取下载文件";
    return false;
  }
  const uint64_t file_size =
      (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
  const size_t tail_size =
      static_cast<size_t>((std::min<uint64_t>)(file_size, 65557));
  std::vector<uint8_t> tail;
  uint64_t cd_offset = 0, cd_size = 0;
  size_t count = 0;
  if (!ReadFileRange(zip, file_size - tail_size, tail_size, &tail) ||
      !secguard::FindZipCentralDirectory(tail.data(), tail.size(), file_size,
                                         &cd_offset, &cd_size, &count) ||
      cd_size > 16ull * 1024 * 1024) {
    if (error) *error = L"压缩包结构异常，已中止安装";
    return false;
  }
  std::vector<uint8_t> cd;
  std::vector<secguard::ZipEntryInfo> entries;
  if (!ReadFileRange(zip, cd_offset, static_cast<size_t>(cd_size), &cd) ||
      !secguard::ParseZipCentralDirectory(cd.data(), cd.size(), count,
                                          &entries) ||
      !secguard::ValidateZipEntries(entries, 4096, kMaxExtractedBytes,
                                    kMaxEntryBytes)) {
    if (error) *error = L"压缩包条目校验失败，已中止安装";
    return false;
  }
  return true;
}

// Exclusive, unpredictable staging directory under %TEMP%: CreateDirectoryW
// fails if anything (incl. a pre-planted junction) already sits at the name.
bool CreateExclusiveStagingDir(std::wstring* out) {
  wchar_t temp[MAX_PATH] = {};
  if (!GetTempPathW(MAX_PATH, temp) || !temp[0]) return false;
  for (int attempt = 0; attempt < 16; ++attempt) {
    const std::wstring token = ipcguard::RandomTokenHex().substr(0, 32);
    if (token.empty()) return false;
    const std::wstring dir =
        JoinPath(temp, L"desktidy-ffmpeg-" + token);
    if (CreateDirectoryW(dir.c_str(), nullptr)) {
      const DWORD attr = GetFileAttributesW(dir.c_str());
      if (attr != INVALID_FILE_ATTRIBUTES &&
          (attr & FILE_ATTRIBUTE_DIRECTORY) &&
          !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        *out = dir;
        return true;
      }
      RemoveDirectoryW(dir.c_str());
      return false;
    }
    if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
  }
  return false;
}

// Post-extraction sweep: no reparse points anywhere in the tree
// (entry count/total size were already bounded pre-extraction).
bool VerifyExtractedTree(const std::wstring& root, int depth = 0) {
  if (depth > 8) return false;
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(JoinPath(root, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return depth > 0;
  bool ok = true;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
      continue;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      ok = false;
      break;
    }
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (!VerifyExtractedTree(JoinPath(root, fd.cFileName), depth + 1)) {
        ok = false;
        break;
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return ok;
}

bool FetchAndInstall(std::wstring* error, std::wstring* installed_exe) {
  const std::wstring cache = FfmpegCacheDir();
  std::wstring staging;
  if (!CreateExclusiveStagingDir(&staging)) {
    if (error) *error = L"无法创建临时目录";
    return false;
  }
  struct StagingGuard {
    std::wstring dir;
    ~StagingGuard() { RemoveTreeRecursive(dir); }
  } staging_guard{staging};
  const std::wstring zip = JoinPath(staging, L"ffmpeg.zip");

  std::wstring dl_err;
  if (!DownloadToFile(kPinnedUrl, zip, &dl_err)) {
    LogLine(L"[ffmpeg] download failed: %s", dl_err.c_str());
    if (error) {
      *error = dl_err.empty() ? L"下载失败" : dl_err;
    }
    return false;
  }
  LogLine(L"[ffmpeg] downloaded pinned build from %s", kPinnedUrl);
  if (!VerifyPinnedZip(zip, error)) {
    return false;
  }

  const std::wstring extract = JoinPath(staging, L"x");
  if (!CreateDirectoryW(extract.c_str(), nullptr)) {
    if (error) *error = L"无法创建解压目录";
    return false;
  }
  std::wstring ex_err;
  if (!ExtractZip(zip, extract, &ex_err)) {
    if (error) {
      *error = ex_err;
    }
    return false;
  }
  if (!VerifyExtractedTree(extract)) {
    if (error) *error = L"解压内容校验失败，已中止安装";
    return false;
  }
  std::wstring found_exe;
  if (!FindFileRecursive(extract, L"ffmpeg.exe", &found_exe)) {
    if (error) {
      *error = L"压缩包中未找到 bin/ffmpeg.exe";
    }
    return false;
  }
  std::wstring val_err;
  if (!ValidateRecordingFfmpeg(found_exe, &val_err)) {
    LogLine(L"[ffmpeg] staging validation failed: %s", val_err.c_str());
    if (error) {
      *error = L"下载的 FFmpeg 校验失败：" + val_err;
    }
    return false;
  }
  const std::wstring bin = DirOf(found_exe);
  // Collect ffmpeg.exe + runtime DLLs, skipping ffplay/ffprobe.
  std::vector<std::wstring> install_names;
  {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(JoinPath(bin, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes &
            (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
          continue;
        }
        std::wstring base = fd.cFileName;
        if (_wcsicmp(base.c_str(), L"ffplay.exe") == 0 ||
            _wcsicmp(base.c_str(), L"ffprobe.exe") == 0) {
          continue;
        }
        std::wstring lower = base;
        for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
        const bool is_exe = _wcsicmp(base.c_str(), L"ffmpeg.exe") == 0;
        const bool is_dll = lower.size() >= 4 &&
                            lower.compare(lower.size() - 4, 4, L".dll") == 0;
        if (is_exe || is_dll) install_names.push_back(base);
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  if (install_names.empty()) {
    if (error) *error = L"压缩包中未找到可安装的 FFmpeg 文件";
    return false;
  }

  // Atomic-as-possible install: stage the new set in a random subdir of the
  // cache (same volume), validate it there, then swap files into place,
  // keeping the previous set as backup until the installed exe validates.
  // A failed/interrupted install never leaves a half-copied ffmpeg behind.
  const std::wstring token = ipcguard::RandomTokenHex().substr(0, 32);
  if (token.empty()) {
    if (error) *error = L"无法创建安装暂存目录";
    return false;
  }
  const std::wstring stage_dir = JoinPath(cache, L".ffmpeg-stage-" + token);
  const std::wstring backup_dir = JoinPath(cache, L".ffmpeg-backup-" + token);
  if (!CreateDirectoryW(stage_dir.c_str(), nullptr) ||
      !CreateDirectoryW(backup_dir.c_str(), nullptr)) {
    RemoveTreeRecursive(stage_dir);
    RemoveTreeRecursive(backup_dir);
    if (error) *error = L"无法创建安装暂存目录";
    return false;
  }
  struct DirCleanup {
    std::wstring a, b;
    ~DirCleanup() {
      RemoveTreeRecursive(a);
      RemoveTreeRecursive(b);
    }
  } cleanup{stage_dir, backup_dir};

  for (const auto& base : install_names) {
    if (!CopyFileW(JoinPath(bin, base).c_str(),
                   JoinPath(stage_dir, base).c_str(), TRUE)) {
      if (error) {
        *error = L"安装 FFmpeg 失败（文件可能被占用或磁盘已满）";
      }
      return false;
    }
  }
  if (!ValidateRecordingFfmpeg(JoinPath(stage_dir, L"ffmpeg.exe"), &val_err)) {
    LogLine(L"[ffmpeg] staged validation failed: %s", val_err.c_str());
    if (error) *error = L"下载的 FFmpeg 校验失败：" + val_err;
    return false;
  }

  std::vector<std::wstring> backed_up;
  std::vector<std::wstring> placed;
  auto rollback = [&]() {
    for (const auto& base : placed) {
      DeleteFileW(JoinPath(cache, base).c_str());
    }
    for (const auto& base : backed_up) {
      MoveFileExW(JoinPath(backup_dir, base).c_str(),
                  JoinPath(cache, base).c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
  };
  for (const auto& base : install_names) {
    const std::wstring dst = JoinPath(cache, base);
    if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
      if (!MoveFileExW(dst.c_str(), JoinPath(backup_dir, base).c_str(),
                       MOVEFILE_WRITE_THROUGH)) {
        rollback();
        if (error) {
          *error = L"安装 FFmpeg 失败（现有文件被占用），已保留原版本";
        }
        return false;
      }
      backed_up.push_back(base);
    }
    if (!MoveFileExW(JoinPath(stage_dir, base).c_str(), dst.c_str(),
                     MOVEFILE_WRITE_THROUGH)) {
      rollback();
      if (error) *error = L"安装 FFmpeg 失败，已保留原版本";
      return false;
    }
    placed.push_back(base);
  }

  const std::wstring installed = JoinPath(cache, L"ffmpeg.exe");
  if (!ValidateRecordingFfmpeg(installed, &val_err)) {
    LogLine(L"[ffmpeg] installed validation failed, rolling back: %s",
            val_err.c_str());
    rollback();
    if (error) {
      *error = L"下载的 FFmpeg 校验失败，已保留原版本：" + val_err;
    }
    return false;
  }
  LogLine(L"[ffmpeg] installed + validated: %s", installed.c_str());
  if (installed_exe) {
    *installed_exe = installed;
  }
  return true;
}

}  // namespace

bool EnsureFfmpegForRecording(HWND owner, std::wstring* out_exe) {
  static bool s_in_progress = false;
  if (s_in_progress) {
    return false;
  }
  struct ReentryGuard {
    bool* flag;
    ~ReentryGuard() { *flag = false; }
  } reentry_guard{&s_in_progress};
  s_in_progress = true;
  g_quit_requested.store(false, std::memory_order_release);

  // 遍历全部候选 ffmpeg.exe，返回首个通过能力验证的可执行文件，
  // 避免单个残缺高优路径导致已下载完整版本被忽略、陷入重复下载 80MB 死循环。
  const std::vector<std::wstring> cands = FindAllFfmpegExes();
  std::wstring last_err;
  for (const auto& exe : cands) {
    std::wstring probe_err;
    if (ValidateRecordingFfmpeg(exe, &probe_err)) {
      if (out_exe) {
        *out_exe = exe;
      }
      return true;
    }
    if (last_err.empty()) {
      last_err = probe_err;
    }
  }
  if (!cands.empty()) {
    if (!MistConfirm(
            owner, L"录屏",
            (L"检测到 ffmpeg，但能力不满足录屏要求：\n" + last_err +
             L"\n\n是否重新下载完整版本（约 80 MB）？")
                .c_str(),
            MistMsgTone::Warn)) {
      return false;
    }
  } else {
    if (!MistConfirm(
            owner, L"录屏",
            L"录屏需要 FFmpeg。\n未找到 FFmpeg，是否自动下载（约 80 MB）？",
            MistMsgTone::Info)) {
      return false;
    }
  }

  ShowProgress(GetModuleHandleW(nullptr));
  std::wstring err;
  std::wstring installed;
  const bool ok = FetchAndInstall(&err, &installed);
  CloseProgress();
  if (!ok) {
    LogLine(L"[ffmpeg] fetch failed: %s", err.c_str());
    if (g_quit_requested.load(std::memory_order_acquire)) {
      return false;  // 程序正在退出：静默取消，不弹模态框卡住退出流程
    }
    MistAlert(owner, L"录屏",
              (L"下载 FFmpeg 失败。\n" + (err.empty() ? L"未知错误" : err) +
               L"\n\n建议手动安装：winget install Gyan.FFmpeg")
                  .c_str(),
              MistMsgTone::Danger);
    return false;
  }
  if (out_exe) {
    *out_exe = !installed.empty() ? installed : FindFfmpegExe();
  }
  return true;
}
