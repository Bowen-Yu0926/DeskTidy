#include "screen_record.h"

#include "app_prefs.h"
#include "display_geom.h"
#include "display_geom_core.h"
#include "ffmpeg_fetch.h"
#include "i18n.h"
#include "lifecycle_guard.h"
#include "log.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "prompt_text.h"
#include "screen_record_name.h"
#include "toast.h"
#include "theme_surface.h"
#include "tool_paths.h"

#include <Shellapi.h>
#include <ShlObj.h>
#include <objbase.h>
#include <ocidl.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// Forward declaration (defined in app_prefs.cpp): normalizes record mic device.
std::wstring NormalizeRecordMic(const std::wstring& mic);

namespace {

constexpr wchar_t kBadgeClass[] = L"DeskTidyNativeRecBadge";
constexpr wchar_t kBorderClass[] = L"DeskTidyNativeRecBorder";
constexpr UINT kBadgeTimer = 1;
constexpr int kBorderPx = 3;

// Market parity (OBS / ShareX / Game Bar): recording chrome stays on screen for
// the user but must not appear in gdigrab / Desktop Duplication output.
void ExcludeOverlayFromCapture(HWND hwnd) {
  if (!hwnd) {
    return;
  }
  SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

HANDLE g_proc = nullptr;
// Job Object isolating the live recording ffmpeg (AUDIT2 P0-1): with
// KILL_ON_JOB_CLOSE the kernel terminates ffmpeg when this process dies
// for any reason (crash / taskkill /F), so screen+mic never keep
// recording as an orphan until the next launch's recovery. Owned
// alongside g_proc: transferred to the merge thread by
// FinalizeAndMergeAsync, closed only after the process handle is closed
// (closing it earlier would kill a still-finalizing ffmpeg). nullptr =
// degraded (job create/assign failed, logged) — recording still runs and
// the state-file orphan recovery remains the fallback.
HANDLE g_job = nullptr;
DWORD g_proc_pid = 0;
ULONGLONG g_proc_create_ms = 0;
HANDLE g_stdin_wr = nullptr;
std::vector<HWND> g_badges;
std::vector<HWND> g_borders;
RECT g_capture_rc{};
bool g_capture_rc_set = false;
std::wstring g_out_path;  // current (segment) output path
// %TEMP%\dtff_seg_*.err capturing the live segment's ffmpeg stderr
// (AUDIT7 F3): segment stderr used to go to NUL, so a segment that
// died on a device/encoder error left no trace anywhere. The tail is
// logged when the segment finalizes; the dtff_ prefix is also what
// uninstall cleanup sweeps if we crash before that.
std::wstring g_seg_err_path;
bool g_class_reg = false;
bool g_border_class_reg = false;
bool g_paused = false;
// A4: true only when *we* paused for lock/suspend. Unlock/resume offers
// to continue (action toast + badge resume); a manual pause never prompts
// and recording never auto-resumes into a just-unlocked desktop.
bool g_auto_paused = false;
std::atomic<bool> g_merging{false};
std::thread g_merge_thread;
// Audit #16: crash recovery (orphan kill + ffmpeg remux/concat, up to 120s
// per segment) runs on g_recovery_thread, never synchronously on the startup
// / hotkey UI thread. g_recovering is the duplicate-start guard and blocks
// StartRecording while a recovery owns screen_record_state.json + segments.
// g_recovery_abandoned is set by ReapScreenRecordOnExit when the process
// quits mid-recovery: the worker is detached, the state file is left in
// place, and the next launch retries (segments are only deleted after a
// successful merge, so nothing recoverable is lost).
std::atomic<bool> g_recovering{false};
std::atomic<bool> g_recovery_abandoned{false};
std::thread g_recovery_thread;
// Post a toast from any thread: marshals to the UI thread via the RecDone
// message window (ShowToast creates its window on the calling thread and is
// not thread-safe). Defined below, after EnsureRecDoneHwnd.
void PostRecordToast(const std::wstring& text);
DWORD g_rec_start_tick = 0;
DWORD g_paused_accum_ms = 0;
DWORD g_pause_tick = 0;
// B2: heartbeat for crash recovery trimming — epoch seconds at start and the
// most recent 2s heartbeat, so a killed parent leaves a bounded cut point.
ULONGLONG g_started_at = 0;
ULONGLONG g_last_beat = 0;
bool g_adopted = false;  // orphan reopen: no stdin pipe to send 'q'
bool g_badge_dragging = false;
POINT g_badge_drag_origin{};
POINT g_badge_win_origin{};

// DirectShow device-enumeration interfaces (declared manually so we never need
// strmiids.lib — only ole32). Matches ffmpeg `-f dshow` device friendly names.
const GUID CLSID_SystemDeviceEnum = {0x62BE5D10, 0x60EB, 0x11d0,
                                     {0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11,
                                      0xCE, 0x86}};
const GUID CLSID_AudioInputDeviceCategory = {0x33d9a762, 0x90c8, 0x11d0,
                                             {0xbd, 0x43, 0x00, 0xa0, 0xc9,
                                              0x11, 0xce, 0x86}};
MIDL_INTERFACE("29840822-5B84-11D0-BD3B-00A0C911CE86")
ICreateDevEnum : public IUnknown {
 public:
  virtual HRESULT STDMETHODCALLTYPE CreateClassEnumerator(
      REFCLSID clsidDeviceClass, IEnumMoniker** ppEnumMoniker, DWORD dwFlags) = 0;
};

// Immutable per-session command template so pause can spawn later segments.
struct RecCmd {
  std::wstring ff;
  std::wstring region;  // gdigrab -offset_x/-offset_y/-video_size (may be empty)
  int fps = 30;
  int crf = 23;
  int mf_quality = 70;  // h264_mf -quality 0–100
  bool use_h264_mf = false;
  bool with_audio = false;
  std::wstring audio_in;  // -f dshow -i audio="..."
  std::wstring out_dir;
  std::wstring stem;  // DeskTidy_YYYYMMDD_HHMMSS_mmm (unique in out_dir)
  int seconds = 0;    // >0 = -t auto-stop on the FIRST segment
  int max_mb = 0;     // P2-38: soft size cap (0 = off)
};
RecCmd g_cmd;
std::vector<std::wstring> g_segments;

// --- ffmpeg Job Object isolation (AUDIT2 P0-1) ---
// Same pattern as the SSH terminal's job (ssh_terminal_window.cpp):
// create the job up front, spawn the child CREATE_SUSPENDED, assign it
// to the job, then resume — so there is no window where ffmpeg runs
// outside the job. Unlike the SSH side, failures here degrade loudly
// instead of silently: a recording that cannot be isolated still runs
// (the state-file orphan recovery on next launch is the fallback), but
// the log says so.
HANDLE CreateRecordJob(const char* what) {
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (!job) {
    LogLineA("[record] %s: CreateJobObject failed err=%lu — ffmpeg runs "
             "without job isolation (orphan recovery still applies)",
             what, static_cast<unsigned long>(GetLastError()));
    return nullptr;
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags =
      JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                               &limits, sizeof(limits))) {
    LogLineA("[record] %s: SetInformationJobObject(KILL_ON_JOB_CLOSE) "
             "failed err=%lu — ffmpeg runs without job isolation",
             what, static_cast<unsigned long>(GetLastError()));
    CloseHandle(job);
    return nullptr;
  }
  return job;
}

// Assign a just-spawned (still suspended) ffmpeg to its job. On failure
// the job is closed and nullptr returned: the caller resumes the child
// unisolated rather than failing the recording/merge outright.
HANDLE AssignRecordJob(HANDLE job, HANDLE proc, const char* what) {
  if (!job) {
    return nullptr;
  }
  if (!AssignProcessToJobObject(job, proc)) {
    LogLineA("[record] %s: AssignProcessToJobObject failed err=%lu — "
             "ffmpeg runs without job isolation",
             what, static_cast<unsigned long>(GetLastError()));
    CloseHandle(job);
    return nullptr;
  }
  return job;
}

// Resume a suspended ffmpeg child. Returns false only if ResumeThread
// itself failed, leaving the child frozen forever — the caller must
// then terminate it and fail the spawn instead of recording nothing.
bool ResumeRecordChild(HANDLE thread, const char* what) {
  if (ResumeThread(thread) != static_cast<DWORD>(-1)) {
    return true;
  }
  LogLineA("[record] %s: ResumeThread failed err=%lu", what,
           static_cast<unsigned long>(GetLastError()));
  return false;
}

// Close a job handle and null the slot. KILL_ON_JOB_CLOSE means this
// terminates any child still in the job, so callers close the job only
// after the child has exited (or after terminate+wait, where the job
// close is the final guarantee that no ffmpeg outlives us).
void CloseRecordJob(HANDLE* job) {
  if (job && *job) {
    CloseHandle(*job);
    *job = nullptr;
  }
}

std::wstring RecordStatePath() {
  return JoinPath(NativeDataDir(), L"screen_record_state.json");
}

ULONGLONG FileTimeToMs(const FILETIME& ft) {
  ULARGE_INTEGER u{};
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return u.QuadPart / 10000ULL;  // 100ns → ms
}

ULONGLONG ProcessCreateTimeMs(HANDLE proc) {
  FILETIME create{}, exit_t{}, kernel{}, user{};
  if (!GetProcessTimes(proc, &create, &exit_t, &kernel, &user)) {
    return 0;
  }
  return FileTimeToMs(create);
}

bool IsFfmpegImage(DWORD pid, const std::wstring& expected_exe) {
  HANDLE proc =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) {
    return false;
  }
  wchar_t path[MAX_PATH] = {};
  DWORD n = MAX_PATH;
  const BOOL ok = QueryFullProcessImageNameW(proc, 0, path, &n);
  CloseHandle(proc);
  if (!ok || n == 0) {
    return false;
  }
  const std::wstring image = path;
  const size_t slash = image.find_last_of(L"\\/");
  const std::wstring base =
      slash == std::wstring::npos ? image : image.substr(slash + 1);
  if (_wcsicmp(base.c_str(), L"ffmpeg.exe") != 0) {
    return false;
  }
  if (!expected_exe.empty()) {
    // Accept either exact path match or same basename under a different dir.
    if (_wcsicmp(image.c_str(), expected_exe.c_str()) != 0) {
      const size_t es = expected_exe.find_last_of(L"\\/");
      const std::wstring ebase = es == std::wstring::npos
                                     ? expected_exe
                                     : expected_exe.substr(es + 1);
      if (_wcsicmp(base.c_str(), ebase.c_str()) != 0) {
        return false;
      }
    }
  }
  return true;
}

void ClearRecordState() {
  DeleteFileW(RecordStatePath().c_str());
}

// Escape a UTF-8 string for embedding inside a JSON string literal. Windows
// paths contain backslashes that must be written as \\ for a correct round-trip
// (the reader unescapes them).
std::string JsonEscapeUtf8(const std::string& s) { return EscapeJsonUtf8(s); }

// One screen_record_state.json payload. recover_failures counts
// consecutive failed crash-recovery attempts for THIS recording
// (AUDIT7 F3): recovery used to clear the state file on first
// failure, orphaning the segments with no retry. Now the state is
// kept (and the count persisted) until the 3rd failure, so a
// transient cause (ffmpeg briefly missing, output volume unmounted)
// gets retried on the next launch instead of silently giving up.
struct RecordStateSnapshot {
  DWORD pid = 0;
  std::wstring output;
  std::wstring exe;
  ULONGLONG create_ms = 0;
  ULONGLONG started_at = 0;
  ULONGLONG last_beat = 0;
  std::wstring out_dir;
  std::wstring stem;
  std::vector<std::wstring> segments;
  int recover_failures = 0;
};
constexpr int kMaxRecoverFailures = 3;

void WriteRecordStateSnapshot(const RecordStateSnapshot& s) {
  std::ostringstream out;
  out << "{\n  \"pid\": " << s.pid << ",\n  \"output\": \""
      << JsonEscapeUtf8(NarrowUtf8(s.output)) << "\",\n  \"exe\": \""
      << JsonEscapeUtf8(NarrowUtf8(s.exe)) << "\",\n  \"create_time_ms\": "
      << s.create_ms << ",\n  \"started_at\": " << s.started_at
      << ",\n  \"last_beat\": " << s.last_beat << ",\n  \"out_dir\": \""
      << JsonEscapeUtf8(NarrowUtf8(s.out_dir)) << "\",\n  \"stem\": \""
      << JsonEscapeUtf8(NarrowUtf8(s.stem)) << "\",\n  \"recover_failures\": "
      << s.recover_failures << ",\n  \"segments\": [";
  for (size_t i = 0; i < s.segments.size(); ++i) {
    if (i) {
      out << ", ";
    }
    out << "\"" << JsonEscapeUtf8(NarrowUtf8(s.segments[i])) << "\"";
  }
  out << "]\n}\n";
  // 每 2 秒心跳重写一次；普通 ofstream 在进程被杀时可能留下 0 字节文件，
  // 使崩溃恢复读不到正在录制的进程。走统一原子写。
  AtomicWriteUtf8File(RecordStatePath(), out.str(), false);
}

void WriteRecordState() {
  if ((g_proc_pid == 0 || g_out_path.empty()) && g_segments.empty()) {
    return;
  }
  RecordStateSnapshot s;
  s.pid = g_proc_pid;
  s.output = g_out_path;
  s.exe = g_cmd.ff;
  s.create_ms = g_proc_create_ms;
  s.started_at = g_started_at;
  s.last_beat = g_last_beat;
  s.out_dir = g_cmd.out_dir;
  s.stem = g_cmd.stem;
  s.segments = g_segments;
  s.recover_failures = 0;  // a live recording has no recovery debt
  WriteRecordStateSnapshot(s);
}

bool ReadRecordState(DWORD* pid, std::wstring* output, std::wstring* exe,
                     ULONGLONG* create_ms, std::wstring* out_dir,
                     std::wstring* stem, std::vector<std::wstring>* segments,
                     ULONGLONG* started_at, ULONGLONG* last_beat,
                     int* recover_failures = nullptr) {
  std::ifstream in(RecordStatePath(), std::ios::binary);
  if (!in) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  auto find_num = [&](const char* key, ULONGLONG* out_v) -> bool {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) {
      return false;
    }
    p = json.find(':', p + needle.size());
    if (p == std::string::npos) {
      return false;
    }
    ++p;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) {
      ++p;
    }
    ULONGLONG v = 0;
    if (p >= json.size() || json[p] < '0' || json[p] > '9') {
      return false;
    }
    while (p < json.size() && json[p] >= '0' && json[p] <= '9') {
      v = v * 10 + static_cast<ULONGLONG>(json[p] - '0');
      ++p;
    }
    *out_v = v;
    return true;
  };
  auto find_str = [&](const char* key, std::wstring* out_s) -> bool {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) {
      return false;
    }
    p = json.find(':', p + needle.size());
    if (p == std::string::npos) {
      return false;
    }
    p = json.find('"', p + 1);
    if (p == std::string::npos) {
      return false;
    }
    ++p;
    std::string v;
    while (p < json.size() && json[p] != '"') {
      if (json[p] == '\\' && p + 1 < json.size() &&
          (json[p + 1] == '\\' || json[p + 1] == '"')) {
        ++p;  // consume escape char, push the escaped char below
      }
      v.push_back(json[p++]);
    }
    *out_s = WidenUtf8(v);
    return true;
  };
  ULONGLONG pid_u = 0;
  find_num("pid", &pid_u);
  *pid = static_cast<DWORD>(pid_u);
  find_str("output", output);
  find_str("exe", exe);
  ULONGLONG cms = 0;
  find_num("create_time_ms", &cms);
  *create_ms = cms;
  ULONGLONG sat = 0;
  if (started_at && find_num("started_at", &sat)) {
    *started_at = sat;
  }
  ULONGLONG lb = 0;
  if (last_beat && find_num("last_beat", &lb)) {
    *last_beat = lb;
  }
  if (recover_failures) {
    ULONGLONG rf = 0;
    *recover_failures =
        find_num("recover_failures", &rf) ? static_cast<int>(rf) : 0;
  }
  find_str("out_dir", out_dir);
  find_str("stem", stem);
  if (segments) {
    segments->clear();
    const size_t arr = json.find("\"segments\"");
    if (arr != std::string::npos) {
      size_t p = json.find('[', arr);
      if (p != std::string::npos) {
        ++p;
        while (p < json.size() && json[p] != ']') {
          while (p < json.size() && json[p] != '"' && json[p] != ']') {
            ++p;
          }
          if (p >= json.size() || json[p] == ']') {
            break;
          }
          ++p;
          std::string v;
          while (p < json.size() && json[p] != '"') {
            if (json[p] == '\\' && p + 1 < json.size() &&
                (json[p + 1] == '\\' || json[p + 1] == '"')) {
              ++p;  // consume escape char, push the escaped char below
            }
            v.push_back(json[p++]);
          }
          if (p < json.size() && json[p] == '"') {
            ++p;
          }
          if (!v.empty()) {
            segments->push_back(WidenUtf8(v));
          }
        }
      }
    }
  }
  // 暂停期间崩溃时 pid=0 且 output=""，但 segments 中仍保存着已完成分段，允许恢复合并。
  const bool has_segs = segments && !segments->empty();
  if (*pid == 0 && output->empty() && !has_segs) {
    return false;
  }
  return true;
}

std::wstring SegmentPath(int index) {
  wchar_t n[16];
  swprintf_s(n, L".part%03d.mp4", index);
  return JoinPath(g_cmd.out_dir, g_cmd.stem + n);
}

std::wstring QuoteWin32ArgW(const std::wstring& arg) {
  std::wstring out = L"\"";
  size_t bs = 0;
  for (wchar_t c : arg) {
    if (c == L'\\') {
      ++bs;
    } else if (c == L'"') {
      out.append(bs * 2 + 1, L'\\');
      out.push_back(L'"');
      bs = 0;
    } else {
      out.append(bs, L'\\');
      out.push_back(c);
      bs = 0;
    }
  }
  out.append(bs * 2, L'\\');
  out.push_back(L'"');
  return out;
}

std::wstring BuildCmd(const std::wstring& out_path, bool timed) {
  // -nostats -loglevel warning: stderr goes to a temp file whose tail
  // is logged at finalize (AUDIT7 F3) — progress stats would bloat it
  // by megabytes per hour and bury the actual error.
  std::wstring cmd = QuoteWin32ArgW(g_cmd.ff) +
                     L" -y -nostats -loglevel warning -f gdigrab "
                     L"-framerate " +
                     std::to_wstring(g_cmd.fps) + g_cmd.region + L" -i desktop" +
                     g_cmd.audio_in;
  if (timed && g_cmd.seconds > 0) {
    cmd += L" -t " + std::to_wstring(g_cmd.seconds);
  }
  // P1-24: prefer h264_mf when probed (Python probe_preferred_encoder).
  if (g_cmd.use_h264_mf) {
    cmd += L" -c:v h264_mf -rate_control quality -quality " +
           std::to_wstring(g_cmd.mf_quality) + L" -pix_fmt nv12";
  } else {
    // ultrafast + zerolatency keep the desktop responsive during capture.
    cmd += L" -c:v libx264 -preset ultrafast -tune zerolatency -crf " +
           std::to_wstring(g_cmd.crf) + L" -pix_fmt yuv420p";
  }
  if (g_cmd.with_audio) {
    cmd += L" -c:a aac -shortest";
  }
  // P1-25 crash safety: fragmented mp4 writes the moov up front and flushes
  // each fragment as it is produced, so a segment left behind by a hard kill
  // still carries a recoverable header (recoverable via `-c copy`). Without
  // this, a `taskkill /F` orphan leaves an unfinalized moov that -c copy cannot
  // read ("moov atom not found").
  cmd += L" -movflags +frag_keyframe+empty_moov -flush_packets 1 ";
  cmd += QuoteWin32ArgW(out_path);
  return cmd;
}

std::wstring ResolveOutDir(const AppPrefs& prefs) {
  std::wstring custom = prefs.record_output_dir;
  while (!custom.empty() &&
         (custom.front() == L' ' || custom.front() == L'\t' ||
          custom.front() == L'\r' || custom.front() == L'\n')) {
    custom.erase(custom.begin());
  }
  while (!custom.empty() &&
         (custom.back() == L' ' || custom.back() == L'\t' ||
          custom.back() == L'\r' || custom.back() == L'\n')) {
    custom.pop_back();
  }
  if (custom.size() >= 2 && custom.front() == L'"' && custom.back() == L'"') {
    custom = custom.substr(1, custom.size() - 2);
  }
  bool safe = !custom.empty();
  for (wchar_t c : custom) {
    if (c < 0x20 || c == L'"') {
      safe = false;
      break;
    }
  }
  if (safe) {
    CreateDirectoryW(custom.c_str(), nullptr);
    return custom;
  }
  // Python default: <install_root>/录屏 beside the exe.
  const std::wstring dir = JoinPath(ExeDir(), L"录屏");
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

void DestroyBorders() {
  for (HWND h : g_borders) {
    if (h) {
      DestroyWindow(h);
    }
  }
  g_borders.clear();
}

void DestroyBadges() {
  for (HWND h : g_badges) {
    if (h) {
      KillTimer(h, kBadgeTimer);
      // A4: badge owns the session-lock registration (see ShowBadges).
      WTSUnRegisterSessionNotification(h);
      DestroyWindow(h);
    }
  }
  g_badges.clear();
  DestroyBorders();
  // Do NOT clear g_capture_rc_set here: it records the *recording target*,
  // and ShowBadges() destroys the previous badges before re-creating them, so
  // clearing it here made every re-create (start, pause, resume) fall into the
  // "whole desktop" branch and lose the selected monitor. It is reset by
  // StartRecording / ClearRecordState instead.
}

LRESULT CALLBACK BorderProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      // Capture frame follows the six-theme accent (audit #38); the
      // layered alpha (220, set at creation) keeps it a frame, not a wall.
      theme_surface::Palette pal;
      theme_surface::CurrentPalette(&pal);
      HBRUSH br = CreateSolidBrush(pal.accent);
      FillRect(hdc, &rc, br);
      DeleteObject(br);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_NCHITTEST:
      return HTTRANSPARENT;  // clicks pass through to desktop/apps
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void ShowBorders(HINSTANCE instance, const RECT& target, bool clear_first) {
  if (clear_first) {
    DestroyBorders();
  }
  if (!g_border_class_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = BorderProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kBorderClass;
    RegisterClassExW(&wc);
    g_border_class_reg = true;
  }
  const int b = kBorderPx;
  const int x = target.left;
  const int y = target.top;
  const int w = target.right - target.left;
  const int h = target.bottom - target.top;
  if (w <= 0 || h <= 0) {
    return;
  }
  const RECT strips[4] = {
      {x, y, x + w, y + b},
      {x, y + h - b, x + w, y + h},
      {x, y, x + b, y + h},
      {x + w - b, y, x + w, y + h},
  };
  for (const RECT& s : strips) {
    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_NOACTIVATE,
        kBorderClass, L"", WS_POPUP, s.left, s.top, s.right - s.left,
        s.bottom - s.top, nullptr, nullptr, instance, nullptr);
    if (hwnd) {
      SetLayeredWindowAttributes(hwnd, 0, 220, LWA_ALPHA);
      ExcludeOverlayFromCapture(hwnd);
      ShowWindow(hwnd, SW_SHOWNOACTIVATE);
      g_borders.push_back(hwnd);
    }
  }
}

DWORD ElapsedRecMs() {
  if (!g_rec_start_tick) {
    return 0;
  }
  DWORD now = GetTickCount();
  DWORD paused = g_paused_accum_ms;
  if (g_paused && g_pause_tick) {
    paused += now - g_pause_tick;
  }
  const DWORD total = now - g_rec_start_tick;
  return total > paused ? total - paused : 0;
}

// Floating-bar geometry, one source for paint + hit-test (audit #38):
// [drag clock | pause/resume | stop]. Segment boundaries are the hit
// boundaries; the painted chips are inset inside them, so what looks
// clickable is exactly what is clickable at any DPI. The bar itself is
// one rounded pill (window region in ShowBadges), not three square
// segments butted together with unpainted seams.
struct BadgeGeom {
  int dpi = 96;
  int time_w = 0;  // drag strip / clock
  int mid = 0;     // pause | stop boundary
};
BadgeGeom BadgeGeometry(HWND hwnd, const RECT& rc) {
  RECT wr{};
  GetWindowRect(hwnd, &wr);
  BadgeGeom geo;
  geo.dpi = static_cast<int>(
      DpiAtPoint({(wr.left + wr.right) / 2, (wr.top + wr.bottom) / 2}));
  if (geo.dpi <= 0) {
    geo.dpi = 96;
  }
  geo.time_w = MulDiv(76, geo.dpi, 96);
  geo.mid = geo.time_w + (rc.right - geo.time_w) / 2;
  return geo;
}

void PaintBadge(HWND hwnd, HDC hdc) {
  RECT rc{};
  GetClientRect(hwnd, &rc);
  const BadgeGeom geo = BadgeGeometry(hwnd, rc);
  const int dpi = geo.dpi;
  auto sx = [dpi](int px96) { return MulDiv(px96, dpi, 96); };
  // All colours derive from the current six-theme palette via
  // theme_surface (audit #38). No light/dark preset fallback branches:
  // when the slot is empty (very early / non-linked process) the
  // theme_surface default palette stands, same derivation path.
  theme_surface::Palette pal;
  theme_surface::CurrentPalette(&pal);
  // One pill surface: preset gradient top -> bottom.
  {
    TRIVERTEX verts[2] = {
        {rc.left, rc.top,
         static_cast<COLOR16>(GetRValue(pal.bg_top) << 8),
         static_cast<COLOR16>(GetGValue(pal.bg_top) << 8),
         static_cast<COLOR16>(GetBValue(pal.bg_top) << 8), 0},
        {rc.right, rc.bottom,
         static_cast<COLOR16>(GetRValue(pal.bg_bottom) << 8),
         static_cast<COLOR16>(GetGValue(pal.bg_bottom) << 8),
         static_cast<COLOR16>(GetBValue(pal.bg_bottom) << 8), 0}};
    GRADIENT_RECT grad{0, 1};
    GradientFill(hdc, verts, 2, &grad, 1, GRADIENT_FILL_RECT_V);
  }
  const int chip_pad = sx(3);
  const int chip_rad =
      (std::max)(sx(6), static_cast<int>((rc.bottom - chip_pad * 2) / 2));
  auto fill_chip = [&](const RECT& seg, COLORREF fill, COLORREF edge) {
    RECT chip{seg.left + chip_pad, seg.top + chip_pad,
              seg.right - chip_pad, seg.bottom - chip_pad};
    if (chip.right <= chip.left || chip.bottom <= chip.top) {
      return chip;
    }
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, edge);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    RoundRect(hdc, chip.left, chip.top, chip.right, chip.bottom,
              chip_rad * 2, chip_rad * 2);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(br);
    DeleteObject(pen);
    return chip;
  };
  const COLORREF plate_fill = theme_surface::CompositeOver(
      theme_surface::RgbOf(pal.plate),
      (std::max)(theme_surface::AlphaOf(pal.plate), 70), pal.bg_mid);
  const COLORREF plate_edge = theme_surface::CompositeOver(
      theme_surface::RgbOf(pal.plate_edge),
      (std::max)(theme_surface::AlphaOf(pal.plate_edge), 90), pal.bg_mid);
  // Pause/resume semantics, one rule (audit #38: was green "pause" while
  // recording vs amber "resume" while paused — action colour and state
  // colour fighting). The accent fill marks the primary next action:
  // while paused, resume is accent-filled; while recording, pause is a
  // quiet plate chip and the accent lives on the REC dot instead.
  const COLORREF resume_fill = theme_surface::ButtonFill(pal.accent);
  const COLORREF pause_fill = g_paused ? resume_fill : plate_fill;
  const COLORREF pause_edge = g_paused ? resume_fill : plate_edge;
  const COLORREF pause_ink =
      g_paused ? theme_surface::OnAccentInk(resume_fill) : pal.ink;
  // Stop stays a neutral chip one step stronger than plate (ink blended
  // into the surface) — distinct from pause, never competing with the
  // accent resume action, and still palette-derived.
  const COLORREF stop_fill = theme_surface::Blend(pal.bg_mid, pal.ink, 0.18f);
  const RECT pause_seg{geo.time_w, 0, geo.mid, rc.bottom};
  const RECT stop_seg{geo.mid, 0, rc.right, rc.bottom};
  const RECT pause_chip = fill_chip(pause_seg, pause_fill, pause_edge);
  const RECT stop_chip = fill_chip(stop_seg, stop_fill, plate_edge);
  // Pill rim: preset edge composited over the surface mid tone.
  {
    const COLORREF rim = theme_surface::CompositeOver(
        theme_surface::RgbOf(pal.edge), theme_surface::AlphaOf(pal.edge),
        pal.bg_mid);
    HPEN pen = CreatePen(PS_SOLID, 1, rim);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    HGDIOBJ old_br = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, rc.bottom,
              rc.bottom);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
  }
  HFONT font = CreateFontW(-sx(12), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE,
                           FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE,
                           L"Microsoft YaHei UI");
  HGDIOBJ old_font = SelectObject(hdc, font);
  SetBkMode(hdc, TRANSPARENT);
  // REC dot: accent-filled while recording, hollow muted ring while
  // paused — state reads from the dot, action from the chip.
  {
    const int dot_d = sx(8);
    const int dot_x = sx(10);
    const int dot_y = (rc.bottom - dot_d) / 2;
    if (g_paused) {
      HPEN pen = CreatePen(PS_SOLID, (std::max)(1, sx(1)), pal.muted);
      HGDIOBJ old_pen = SelectObject(hdc, pen);
      HGDIOBJ old_br = SelectObject(hdc, GetStockObject(NULL_BRUSH));
      Ellipse(hdc, dot_x, dot_y, dot_x + dot_d, dot_y + dot_d);
      SelectObject(hdc, old_br);
      SelectObject(hdc, old_pen);
      DeleteObject(pen);
    } else {
      HBRUSH br = CreateSolidBrush(pal.accent);
      HPEN pen = CreatePen(PS_SOLID, 1, pal.accent);
      HGDIOBJ old_br = SelectObject(hdc, br);
      HGDIOBJ old_pen = SelectObject(hdc, pen);
      Ellipse(hdc, dot_x, dot_y, dot_x + dot_d, dot_y + dot_d);
      SelectObject(hdc, old_br);
      SelectObject(hdc, old_pen);
      DeleteObject(br);
      DeleteObject(pen);
    }
  }
  const DWORD ms = ElapsedRecMs();
  const int sec = static_cast<int>(ms / 1000);
  wchar_t clock[32];
  swprintf_s(clock, L"%02d:%02d", sec / 60, sec % 60);
  RECT time_rc{sx(22), 0, geo.time_w, rc.bottom};
  SetTextColor(hdc, g_paused ? pal.muted : pal.ink);
  DrawTextW(hdc, clock, -1, &time_rc,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE);
  SetTextColor(hdc, pause_ink);
  const std::wstring pause =
      g_paused ? Tr("record_resume") : Tr("record_pause");
  DrawTextW(hdc, pause.c_str(), -1, const_cast<RECT*>(&pause_chip),
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SetTextColor(hdc, pal.ink);
  const std::wstring stop = Tr("record_stop");
  DrawTextW(hdc, stop.c_str(), -1, const_cast<RECT*>(&stop_chip),
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SelectObject(hdc, old_font);
  DeleteObject(font);
}

ULONGLONG TotalRecordedBytes();
void FinalizeAndMergeAsync();

// A4: lock/suspend auto-pauses a live recording through the existing
// segment-finalize pause path, so ffmpeg (screen + microphone) stops
// instead of capturing the lock screen / room audio. Unlock/resume does
// not silently restart capture: it offers resume via an action toast
// (the badge's resume button remains as the persistent affordance).
void HandleRecordSessionEvent(display_core::RecordSessionEvent ev) {
  const auto action = display_core::DecideRecordSessionAction(
      ev, g_proc != nullptr || g_paused, g_paused, g_auto_paused);
  if (action == display_core::RecordSessionAction::AutoPause) {
    g_auto_paused = true;
    LogLineA("[record] session lock/suspend — auto-pausing recording");
    PauseScreenRecord(true);
    if (!g_paused) {
      g_auto_paused = false;  // pause did not take (ffmpeg already gone)
    }
  } else if (action == display_core::RecordSessionAction::OfferResume) {
    ShowActionToast(Tr("toast_record_paused_lock"), []() {
      if (g_auto_paused && g_paused) {
        g_auto_paused = false;
        PauseScreenRecord(false);
      }
    });
  }
}

LRESULT CALLBACK BadgeProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_WTSSESSION_CHANGE:
      // A4: the badge window registers for session notifications in
      // ShowBadges, so lock handling needs no app.cpp message forwarding.
      if (wparam == WTS_SESSION_LOCK) {
        HandleRecordSessionEvent(display_core::RecordSessionEvent::Lock);
      } else if (wparam == WTS_SESSION_UNLOCK) {
        HandleRecordSessionEvent(display_core::RecordSessionEvent::Unlock);
      }
      return 0;
    case WM_POWERBROADCAST:
      // Broadcast to top-level windows. Suspend finalizes the current
      // segment before the machine sleeps (no timestamp jump / mic gap
      // inside a segment); resume offers to continue like unlock does.
      if (wparam == PBT_APMSUSPEND) {
        HandleRecordSessionEvent(display_core::RecordSessionEvent::Suspend);
      } else if (wparam == PBT_APMRESUMEAUTOMATIC ||
                 wparam == PBT_APMRESUMESUSPEND) {
        HandleRecordSessionEvent(display_core::RecordSessionEvent::Resume);
      }
      return TRUE;
    case WM_TIMER:
      if (wparam == kBadgeTimer) {
        // 直接在 Badge 定时器检测 ffmpeg 退出，解除对桌宠定时器的耦合（隐藏桌宠并
        // 经历锁屏/解锁后定时录屏或异常退出也能正常收尾合并）。
        if (!g_paused && g_proc &&
            WaitForSingleObject(g_proc, 0) != WAIT_TIMEOUT) {
          LogLineA("[record] ffmpeg process exited — finalizing from badge timer");
          FinalizeAndMergeAsync();
          return 0;
        }
        // P2-38: stop when the cumulative size across all segments + the live
        // output exceeds record_max_mb (pause/resume cannot reset the budget).
        if (g_cmd.max_mb > 0 && !g_paused) {
          const ULONGLONG limit =
              static_cast<ULONGLONG>(g_cmd.max_mb) * 1024ull * 1024ull;
          if (TotalRecordedBytes() >= limit) {
            LogLine(L"[record] size cap %d MiB reached — stopping",
                    g_cmd.max_mb);
            StopScreenRecord();
            ShowToast(L"录制文件已达大小上限，已自动停止");
            return 0;
          }
        }
        // B2: heartbeat — refresh last_beat every 2s so crash recovery can
        // bound the orphan ffmpeg's overrun to a tight cut point.
        if (!g_paused && g_proc) {
          const ULONGLONG now = static_cast<ULONGLONG>(time(nullptr));
          if (now >= g_last_beat + 2) {
            g_last_beat = now;
            WriteRecordState();
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      RECT rc{};
      GetClientRect(hwnd, &rc);
      // Drag from the REC clock strip; buttons keep click semantics.
      // Same BadgeGeometry as paint — chip insets do not shrink hits.
      if (pt.x < BadgeGeometry(hwnd, rc).time_w) {
        SetCapture(hwnd);
        g_badge_dragging = true;
        GetCursorPos(&g_badge_drag_origin);
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        g_badge_win_origin = {wr.left, wr.top};
        return 0;
      }
      break;
    }
    case WM_MOUSEMOVE:
      if (g_badge_dragging && (wparam & MK_LBUTTON)) {
        POINT cur{};
        GetCursorPos(&cur);
        SetWindowPos(hwnd, nullptr,
                     g_badge_win_origin.x + (cur.x - g_badge_drag_origin.x),
                     g_badge_win_origin.y + (cur.y - g_badge_drag_origin.y), 0,
                     0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
      }
      break;
    case WM_CAPTURECHANGED:
      g_badge_dragging = false;
      return 0;
    case WM_LBUTTONUP: {
      if (g_badge_dragging) {
        g_badge_dragging = false;
        ReleaseCapture();
        return 0;
      }
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      RECT rc{};
      GetClientRect(hwnd, &rc);
      const BadgeGeom geo = BadgeGeometry(hwnd, rc);
      if (pt.x < geo.time_w) {
        return 0;
      }
      if (pt.x < geo.mid) {
        PauseScreenRecord(!g_paused);
      } else {
        StopScreenRecord();
      }
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;  // PaintBadge fills the whole pill; no square erase flash
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      PaintBadge(hwnd, hdc);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_DESTROY:
      KillTimer(hwnd, kBadgeTimer);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// One REC indicator per monitor so a recording is visible no matter where the
// user is looking.
void ShowBadges(HINSTANCE instance) {
  if (!g_class_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = BadgeProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_HAND);
    wc.lpszClassName = kBadgeClass;
    RegisterClassExW(&wc);
    g_class_reg = true;
  }
  DestroyBadges();
  // P2-36: red capture frame + one movable REC badge on the target (or primary).
  RECT badge_work = PrimaryWorkArea();
  if (g_capture_rc_set) {
    ShowBorders(instance, g_capture_rc, true);
    badge_work = g_capture_rc;
  } else {
    // Full desktop: frame each monitor; badge on primary.
    DestroyBorders();
    for (const auto& m : EnumMonitors()) {
      ShowBorders(instance, m.monitor, false);
    }
  }
  const int badge_dpi = static_cast<int>(
      DpiAtPoint({(badge_work.left + badge_work.right) / 2,
                  (badge_work.top + badge_work.bottom) / 2}));
  const int ww = MulDiv(224, badge_dpi, 96);
  const int hh = MulDiv(30, badge_dpi, 96);
  const int margin_x = MulDiv(16, badge_dpi, 96);
  const int margin_y = MulDiv(12, badge_dpi, 96);
  HWND b = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kBadgeClass, L"REC",
      WS_POPUP, badge_work.right - ww - margin_x, badge_work.top + margin_y, ww,
      hh, nullptr, nullptr, instance, nullptr);
  if (b) {
    // One rounded pill: the region clips paint and hit-testing together,
    // so the square corners neither show nor swallow clicks (audit #38).
    if (HRGN rgn = CreateRoundRectRgn(0, 0, ww + 1, hh + 1, hh, hh)) {
      if (!SetWindowRgn(b, rgn, FALSE)) {
        DeleteObject(rgn);
      }  // else the system owns rgn
    }
    ExcludeOverlayFromCapture(b);
    // A4: session lock/unlock notifications land on BadgeProc. The badge
    // exists exactly while a recording session is live (incl. paused), so
    // registration lifetime matches the thing being protected.
    WTSRegisterSessionNotification(b, NOTIFY_FOR_THIS_SESSION);
    SetTimer(b, kBadgeTimer, 500, nullptr);
    ShowWindow(b, SW_SHOWNOACTIVATE);
    g_badges.push_back(b);
  }
}

bool PickRecordMonitor(HWND owner, const std::vector<MonitorInfo>& mons,
                       int* mon_index) {
  if (!mon_index || mons.empty()) {
    return false;
  }
  // Default / single display: primary (or the only) monitor — no "整桌面".
  int primary = 0;
  for (size_t i = 0; i < mons.size(); ++i) {
    if (mons[i].primary) {
      primary = static_cast<int>(i);
      break;
    }
  }
  *mon_index = primary;
  if (mons.size() == 1) {
    return true;
  }
  std::vector<std::wstring> labels;
  labels.reserve(mons.size());
  for (size_t i = 0; i < mons.size(); ++i) {
    const auto& m = mons[i];
    std::wstring lab = L"显示器 " + std::to_wstring(i + 1) + L"： " +
                       std::to_wstring(m.monitor.right - m.monitor.left) + L"x" +
                       std::to_wstring(m.monitor.bottom - m.monitor.top);
    if (m.primary) {
      lab += L"（主屏）";
    }
    labels.push_back(std::move(lab));
  }
  bool ok = false;
  int choice = primary;
  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.user_data_subdir = L"webview2-rec-mon";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\pick_list.html");
  if (dlg.html_path.empty()) {
    return true;
  }
  dlg.build_state = [&]() {
    std::wstring json =
        L"{\"type\":\"state\",\"title\":\"录屏\",\"hint\":\"选择录制目标\","
        L"\"open_label\":\"开始\",\"allow_new\":false,\"sel\":";
    json += std::to_wstring(primary);
    json += L",\"items\":[";
    for (size_t i = 0; i < labels.size(); ++i) {
      if (i) {
        json += L',';
      }
      json += L'"';
      json += MistJsonEscape(labels[i]);
      json += L'"';
    }
    json += L"]}";
    return json;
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
    if (id == L"open") {
      const int index = MistJsonIntField(json, L"index", -1);
      if (index >= 0 && index < static_cast<int>(labels.size())) {
        choice = index;
        ok = true;
        return true;
      }
      return false;
    }
    if (id == L"cancel") {
      return true;
    }
    return false;
  };
  MistWebDialogRun(&dlg, L"录屏", 560, 420);
  if (!ok) {
    return false;
  }
  *mon_index = choice;
  return true;
}

// Log the tail of a finished segment's ffmpeg stderr file, then
// delete it. Only the last ~1.5KB is logged (warnings/errors; stats
// are suppressed in BuildCmd) and only when there is something to
// say — a clean segment with an empty file stays silent. A non-zero
// exit or an empty segment file always logs, even with no stderr.
void LogSegmentStderrTail(const std::wstring& err_path, DWORD exit_code,
                          const std::wstring& seg_path) {
  if (err_path.empty()) {
    return;
  }
  std::string tail;
  HANDLE f = CreateFileW(err_path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0) {
      const LONGLONG want =
          size.QuadPart > 1536 ? 1536 : size.QuadPart;
      LARGE_INTEGER off{};
      off.QuadPart = size.QuadPart - want;
      SetFilePointerEx(f, off, nullptr, FILE_BEGIN);
      char buf[1536];
      DWORD got = 0;
      if (ReadFile(f, buf, static_cast<DWORD>(want), &got, nullptr) &&
          got > 0) {
        tail.assign(buf, got);
      }
    }
    CloseHandle(f);
  }
  DeleteFileW(err_path.c_str());
  ULONGLONG seg_bytes = 0;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (GetFileAttributesExW(seg_path.c_str(), GetFileExInfoStandard,
                           &fad)) {
    seg_bytes = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) |
                fad.nFileSizeLow;
  }
  if (tail.empty() && exit_code == 0 && seg_bytes > 0) {
    return;
  }
  for (char& c : tail) {
    if (c == '\r' || c == '\n') {
      c = ' ';
    }
  }
  LogLineA("[record] segment exit=%lu bytes=%llu stderr tail: %s",
           static_cast<unsigned long>(exit_code),
           static_cast<unsigned long long>(seg_bytes),
           tail.empty() ? "(empty)" : tail.c_str());
}

bool SpawnSegment(int index, bool timed) {
  const std::wstring seg_path = SegmentPath(index);
  const std::wstring cmd = BuildCmd(seg_path, timed);
  LogLine(L"[record] spawn segment %d: %s", index, cmd.c_str());

  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr;
  HANDLE wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) {
    return false;
  }
  SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);

  HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  // Segment stderr → %TEMP%\dtff_seg_*.err (tail logged at finalize,
  // AUDIT7 F3). Fall back to NUL if the temp file cannot be created —
  // recording must not fail over a diagnostic channel.
  std::wstring err_path;
  HANDLE err_file = INVALID_HANDLE_VALUE;
  {
    wchar_t tmp[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmp) > 0) {
      wchar_t err_name[MAX_PATH] = {};
      swprintf_s(err_name, L"dtff_seg_%lu_%d_%lu.err",
                 GetCurrentProcessId(), index, GetTickCount());
      err_path = JoinPath(tmp, err_name);
      err_file = CreateFileW(err_path.c_str(), GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (err_file == INVALID_HANDLE_VALUE) {
        err_path.clear();
      }
    }
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = rd;
  si.hStdOutput = (nul != INVALID_HANDLE_VALUE) ? nul : GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = (err_file != INVALID_HANDLE_VALUE)
                     ? err_file
                     : ((nul != INVALID_HANDLE_VALUE)
                            ? nul
                            : GetStdHandle(STD_ERROR_HANDLE));
  // AUDIT2 P0-1: isolate ffmpeg in a KILL_ON_JOB_CLOSE job so a crash /
  // force-kill of DeskTidy cannot leave it recording screen+mic as an
  // orphan. Suspended spawn → assign → resume leaves no unisolated
  // window; job failures degrade to unisolated (logged in the helpers).
  HANDLE job = CreateRecordJob("segment");
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(L'\0');
  if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                      CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                      &si, &pi)) {
    LogLineA("[record] segment: CreateProcess failed err=%lu",
             static_cast<unsigned long>(GetLastError()));
    CloseRecordJob(&job);
    if (nul != INVALID_HANDLE_VALUE) {
      CloseHandle(nul);
    }
    if (err_file != INVALID_HANDLE_VALUE) {
      CloseHandle(err_file);
      DeleteFileW(err_path.c_str());
    }
    CloseHandle(rd);
    CloseHandle(wr);
    return false;
  }
  job = AssignRecordJob(job, pi.hProcess, "segment");
  if (!ResumeRecordChild(pi.hThread, "segment")) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseRecordJob(&job);
    if (nul != INVALID_HANDLE_VALUE) {
      CloseHandle(nul);
    }
    if (err_file != INVALID_HANDLE_VALUE) {
      CloseHandle(err_file);
      DeleteFileW(err_path.c_str());
    }
    CloseHandle(rd);
    CloseHandle(wr);
    return false;
  }
  if (nul != INVALID_HANDLE_VALUE) {
    CloseHandle(nul);
  }
  if (err_file != INVALID_HANDLE_VALUE) {
    CloseHandle(err_file);  // child holds its own inherited handle
  }
  CloseHandle(rd);
  CloseHandle(pi.hThread);
  g_out_path = seg_path;
  g_seg_err_path = err_path;
  g_stdin_wr = wr;
  g_proc = pi.hProcess;
  if (g_job) {
    // Invariant: the previous segment's job is closed by pause/stop
    // before a new segment spawns. Never leak the handle if that breaks.
    LogLineA("[record] segment: previous job handle still open, closing");
    CloseRecordJob(&g_job);
  }
  g_job = job;
  g_proc_pid = pi.dwProcessId;
  g_proc_create_ms = ProcessCreateTimeMs(g_proc);
  g_adopted = false;
  if (index == 1) {
    g_rec_start_tick = GetTickCount();
    g_paused_accum_ms = 0;
    g_pause_tick = 0;
  }
  // 每次启动新分段都重置当前分段心跳起止时间，避免崩溃恢复用整次总时长裁剪最后一段。
  g_started_at = static_cast<ULONGLONG>(time(nullptr));
  g_last_beat = g_started_at;
  WriteRecordState();
  ShowBadges(GetModuleHandleW(nullptr));
  return true;
}

void FinalizeCurrentSegment() {
  DWORD seg_exit = 0;
  if (g_proc) {
    if (g_stdin_wr) {
      DWORD written = 0;
      const char q = 'q';
      WriteFile(g_stdin_wr, &q, 1, &written, nullptr);
      CloseHandle(g_stdin_wr);
      g_stdin_wr = nullptr;
    } else if (g_adopted) {
      // Orphan reopen has no stdin pipe — terminate gracefully enough for concat.
      TerminateProcess(g_proc, 0);
    }
    if (WaitForSingleObject(g_proc, 3000) == WAIT_TIMEOUT) {
      LogLineA("[record] ffmpeg segment did not exit in time, terminating");
      TerminateProcess(g_proc, 0);
      WaitForSingleObject(g_proc, 2000);
    }
    GetExitCodeProcess(g_proc, &seg_exit);
    CloseHandle(g_proc);
    g_proc = nullptr;
    g_proc_pid = 0;
    g_proc_create_ms = 0;
    g_adopted = false;
  }
  LogSegmentStderrTail(g_seg_err_path, seg_exit, g_out_path);
  g_seg_err_path.clear();
  // After the process handle: the segment ffmpeg has exited (or was
  // terminated above), so KILL_ON_JOB_CLOSE has nothing live to kill —
  // and if it somehow survived terminate+wait, closing the job is the
  // guarantee it does not keep recording past a pause/stop.
  CloseRecordJob(&g_job);
  if (g_stdin_wr) {
    CloseHandle(g_stdin_wr);
    g_stdin_wr = nullptr;
  }
  if (!g_out_path.empty()) {
    g_segments.push_back(g_out_path);
    g_out_path.clear();
  }
  WriteRecordState();
}

bool RunConcatForCmd(const RecCmd& cmd_cfg, const std::wstring& list_path,
                     const std::wstring& out_path) {
  // No audio → -c copy. With audio, remux desyncs on pause/resume — re-encode
  // like Python build_concat_command (P0-7).
  // -n, never -y: out_path is a freshly uniquified final name (see
  // UniqueFinalPath), so an existing file there means a race — fail and
  // keep the segments instead of overwriting someone else's recording.
  std::wstring cmd = QuoteWin32ArgW(cmd_cfg.ff) +
                     L" -n -loglevel error -f concat -safe 0 -i " +
                     QuoteWin32ArgW(list_path);
  if (!cmd_cfg.with_audio) {
    cmd += L" -c copy";
  } else {
    cmd += L" -c:v libx264 -preset ultrafast -crf 23 -pix_fmt yuv420p -c:a aac";
  }
  cmd += L" " + QuoteWin32ArgW(out_path);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  // Job isolation as for the recording segment: a force-kill mid-merge
  // must not leave a concat ffmpeg writing the final file unsupervised.
  HANDLE job = CreateRecordJob("concat");
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(L'\0');
  if (!CreateProcessW(cmd_cfg.ff.c_str(), buf.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                      &si, &pi)) {
    LogLineA("[record] concat: CreateProcess failed err=%lu",
             static_cast<unsigned long>(GetLastError()));
    CloseRecordJob(&job);
    return false;
  }
  job = AssignRecordJob(job, pi.hProcess, "concat");
  if (!ResumeRecordChild(pi.hThread, "concat")) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseRecordJob(&job);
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
  CloseRecordJob(&job);
  if (code != 0) {
    LogLineA("[record] concat: ffmpeg exit %lu",
             static_cast<unsigned long>(code));
    return false;
  }
  return true;
}

// Pick a final .mp4 path that does not exist yet: stem.mp4, else
// stem_2.mp4, stem_3.mp4… (AUDIT2 同秒覆盖). Merges used to
// DeleteFile(final) before writing, which destroyed the previous
// recording whenever a stem collided; now an existing final is simply
// stepped around, and the ffmpeg writers use -n so even a race cannot
// overwrite it. Returns empty when out_dir/stem is empty or every
// candidate is taken — callers then keep the segments untouched.
std::wstring UniqueFinalPath(const std::wstring& out_dir,
                             const std::wstring& stem) {
  if (out_dir.empty() || stem.empty()) {
    return {};
  }
  const std::wstring unique = UniqueRecordStem(
      stem, [&out_dir](const std::wstring& candidate) {
        return GetFileAttributesW(
                   JoinPath(out_dir, candidate + L".mp4").c_str()) !=
               INVALID_FILE_ATTRIBUTES;
      });
  if (unique.empty()) {
    LogLineA("[record] no free final name for stem — keeping segments");
    return {};
  }
  if (unique != stem) {
    LogLine(L"[record] final name %s.mp4 taken, using %s.mp4",
            stem.c_str(), unique.c_str());
  }
  return JoinPath(out_dir, unique + L".mp4");
}

std::wstring MergeSegmentsForCmd(const RecCmd& cmd_cfg,
                                 const std::vector<std::wstring>& raw_segments) {
  // 跳过不存在或 0 字节的无效分段，防止恢复失败残留的路径导致 ffmpeg concat 整体报错。
  std::vector<std::wstring> segments;
  segments.reserve(raw_segments.size());
  for (const auto& s : raw_segments) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(s.c_str(), GetFileExInfoStandard, &fad) &&
        ((static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) |
         fad.nFileSizeLow) > 0) {
      segments.push_back(s);
    }
  }
  if (segments.empty()) {
    // 清理 0 字节无效分段，防止录屏目录永久残留 .part001.mp4。
    for (const auto& s : raw_segments) {
      if (!s.empty()) {
        DeleteFileW(s.c_str());
      }
    }
    return {};
  }
  const std::wstring final_path =
      UniqueFinalPath(cmd_cfg.out_dir, cmd_cfg.stem);
  if (segments.size() == 1) {
    const std::wstring seg = segments[0];
    if (!final_path.empty() && _wcsicmp(seg.c_str(), final_path.c_str()) != 0) {
      // final_path was just proven not to exist; MoveFileW (no replace
      // flag) still refuses if a same-named file raced in — the segment
      // is kept rather than clobbering it.
      if (!MoveFileW(seg.c_str(), final_path.c_str())) {
        LogLineA("[record] rename to final failed, keep segment path");
        return seg;
      }
    }
    return final_path.empty() ? seg : final_path;
  }
  if (final_path.empty()) {
    // No free final name (or no stem): keep every segment for manual
    // recovery instead of deleting/overwriting an existing recording.
    return segments.front();
  }
  // Concat demuxer playlist (forward slashes for safe parsing).
  std::string playlist;
  for (const auto& s : segments) {
    std::wstring p = s;
    for (auto& c : p) {
      if (c == L'\\') {
        c = L'/';
      }
    }
    const std::string u8 = NarrowUtf8(p);
    std::string esc;
    esc.reserve(u8.size() + 4);
    for (char ch : u8) {
      if (ch == '\'') esc += "'\\''";
      else esc.push_back(ch);
    }
    playlist += "file '" + esc + "'\n";
  }
  const std::wstring list_path =
      JoinPath(cmd_cfg.out_dir, cmd_cfg.stem + L".concat.txt");
  FILE* f = nullptr;
  if (_wfopen_s(&f, list_path.c_str(), L"wb") != 0 || !f) {
    LogLineA("[record] concat: cannot write playlist");
    return segments.front();
  }
  fwrite(playlist.data(), 1, playlist.size(), f);
  fclose(f);

  // No DeleteFile(final) here anymore: final_path is uniquified and the
  // concat runs with -n, so an existing recording is never removed or
  // overwritten to make room for this merge.
  if (!RunConcatForCmd(cmd_cfg, list_path, final_path)) {
    // Failure: keep segments + playlist so the user can recover (P0-7).
    LogLineA("[record] concat failed, keeping segments");
    return segments.front();
  }
  DeleteFileW(list_path.c_str());
  for (const auto& s : segments) {
    DeleteFileW(s.c_str());
  }
  return final_path;
}

std::wstring MergeSegments() {
  return MergeSegmentsForCmd(g_cmd, g_segments);
}

ULONGLONG FileSizeOf(const std::wstring& path) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    return 0;
  }
  LARGE_INTEGER li{};
  const bool ok = GetFileSizeEx(f, &li);
  CloseHandle(f);
  return ok ? static_cast<ULONGLONG>(li.QuadPart) : 0;
}

// P2-38: cumulative bytes across every finalized segment + the live one, so
// pause/resume cannot reset the record_max_mb budget.
ULONGLONG TotalRecordedBytes() {
  ULONGLONG total = 0;
  for (const auto& seg : g_segments) {
    total += FileSizeOf(seg);
  }
  if (!g_out_path.empty()) {
    total += FileSizeOf(g_out_path);
  }
  return total;
}

// --- crash-recovery remux helpers (moov is never finalized on a hard kill) ---

std::wstring TempSegDir() {
  wchar_t tmp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp);
  return JoinPath(tmp, L"desktidy_rec");
}

bool EnsureDirExists(const std::wstring& dir) {
  return CreateDirectoryW(dir.c_str(), nullptr) != 0 ||
         GetLastError() == ERROR_ALREADY_EXISTS;
}

// Parse the first "Duration: HH:MM:SS.cc" from ffmpeg stderr → milliseconds.
ULONGLONG ParseDurationMs(const std::string& text) {
  const size_t p = text.find("Duration:");
  if (p == std::string::npos) {
    return 0;
  }
  size_t q = p + 9;
  while (q < text.size() && (text[q] == ' ' || text[q] == '\t')) {
    ++q;
  }
  int h = 0;
  int m = 0;
  double s = 0.0;
  if (sscanf_s(text.c_str() + q, "%d:%d:%lf", &h, &m, &s) < 2) {
    return 0;
  }
  return static_cast<ULONGLONG>((h * 3600 + m * 60) * 1000 + s * 1000);
}

// Run ffmpeg with stderr captured to a temp file. Returns false only when the
// process cannot be spawned; otherwise exit_code/stderr_out are filled.
bool RunFfmpegCaptureStderr(const std::wstring& cmd, DWORD timeout_ms,
                            int* exit_code, std::string* stderr_out) {
  if (exit_code) {
    *exit_code = -1;
  }
  if (stderr_out) {
    stderr_out->clear();
  }
  wchar_t tmp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp);
  wchar_t err_name[MAX_PATH] = {};
  swprintf_s(err_name, L"dtff_%lu_%lu.err", GetCurrentProcessId(),
             GetTickCount());
  const std::wstring err_path = JoinPath(tmp, err_name);
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE err_file =
      CreateFileW(err_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                  FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                  FILE_ATTRIBUTE_TEMPORARY, nullptr);
  if (err_file == INVALID_HANDLE_VALUE) {
    return false;
  }
  HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = (nul != INVALID_HANDLE_VALUE) ? nul : GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = err_file;
  // Job isolation (AUDIT2 P0-1): recovery remux/concat ffmpeg must die
  // with DeskTidy too, not keep writing after a force-kill mid-recovery.
  HANDLE job = CreateRecordJob("ffmpeg");
  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(L'\0');
  bool spawned = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                                CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                nullptr, &si, &pi) != 0;
  const DWORD spawn_err = spawned ? 0 : GetLastError();
  if (nul != INVALID_HANDLE_VALUE) {
    CloseHandle(nul);
  }
  if (!spawned) {
    LogLineA("[record] ffmpeg spawn failed (err=%lu)",
             static_cast<unsigned long>(spawn_err));
    CloseRecordJob(&job);
  } else {
    job = AssignRecordJob(job, pi.hProcess, "ffmpeg");
    if (!ResumeRecordChild(pi.hThread, "ffmpeg")) {
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 2000);
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      CloseRecordJob(&job);
      spawned = false;
    }
  }
  if (spawned) {
    const DWORD wr = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 1;
    if (wr == WAIT_OBJECT_0) {
      GetExitCodeProcess(pi.hProcess, &code);
    } else {
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 2000);
    }
    if (exit_code) {
      *exit_code = static_cast<int>(code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseRecordJob(&job);
  }
  if (stderr_out) {
    SetFilePointer(err_file, 0, nullptr, FILE_BEGIN);
    char chunk[4096];
    DWORD read = 0;
    std::string s;
    while (ReadFile(err_file, chunk, sizeof(chunk), &read, nullptr) &&
           read > 0) {
      s.append(chunk, read);
    }
    *stderr_out = std::move(s);
  }
  CloseHandle(err_file);
  DeleteFileW(err_path.c_str());
  return spawned;
}

// Remux a crashed segment with `-c copy` to rebuild the moov. On success
// dur_ms receives the parsed input duration; on failure err_tail gets the last
// 200 chars of ffmpeg stderr (or a spawn error).
// no_overwrite=true is for writing straight to a uniquified final path:
// skip the pre-delete and run ffmpeg -n, so an existing recording at
// out_path (race) fails the remux instead of being destroyed. The
// default keeps delete + -y for our own %TEMP% scratch segments, where
// a stale file must not masquerade as a successful remux.
bool RemuxSegment(const std::wstring& ff, const std::wstring& in_path,
                  const std::wstring& out_path, ULONGLONG* dur_ms,
                  std::string* err_tail, double cut_seconds = 0,
                  bool no_overwrite = false) {
  if (dur_ms) {
    *dur_ms = 0;
  }
  if (err_tail) {
    err_tail->clear();
  }
  if (!no_overwrite) {
    DeleteFileW(out_path.c_str());
  }
  std::wstring cmd = QuoteWin32ArgW(ff) +
                     (no_overwrite ? L" -n -i " : L" -y -i ") +
                     QuoteWin32ArgW(in_path);
  if (cut_seconds > 0) {
    wchar_t buf[64];
    swprintf_s(buf, L" -t %.3f", cut_seconds);
    cmd += buf;
  }
  cmd += L" -c copy " + QuoteWin32ArgW(out_path);
  int code = -1;
  std::string stderr_text;
  if (!RunFfmpegCaptureStderr(cmd, 120000, &code, &stderr_text)) {
    if (err_tail) {
      *err_tail = "CreateProcess failed";
    }
    return false;
  }
  if (dur_ms) {
    *dur_ms = ParseDurationMs(stderr_text);
  }
  if (code != 0 || FileSizeOf(out_path) == 0) {
    if (err_tail) {
      const std::string tail =
          stderr_text.size() > 200 ? stderr_text.substr(stderr_text.size() - 200)
                                   : stderr_text;
      *err_tail = tail;
    }
    return false;
  }
  // A segment with no recoverable duration (0 frames) remuxes to an empty
  // stream; treat it as a failed remux so it is skipped, not concatenated.
  if (dur_ms && *dur_ms == 0) {
    if (err_tail) {
      *err_tail = "0 frames / no duration";
    }
    DeleteFileW(out_path.c_str());
    return false;
  }
  return true;
}

// P1-25: merge segments left behind by a dead ffmpeg into the final mp4.
// A hard-killed ffmpeg never finalizes the mp4 moov, so the old rename/concat
// path failed. Instead: remux each segment with `-c copy` (rebuilds moov), then
// concat. Returns the final path on success, empty on failure — in which case
// the .partNNN.mp4 segments are left untouched for manual recovery.
std::wstring MergeInterruptedRecording(const std::wstring& exe,
                                       const std::wstring& out_dir,
                                       const std::wstring& stem,
                                       const std::vector<std::wstring>& segs,
                                       ULONGLONG started_at,
                                       ULONGLONG last_beat) {
  if (segs.empty() || out_dir.empty() || stem.empty() || exe.empty()) {
    return {};
  }
  // Uniquified final (stem_2.mp4… when stem.mp4 already exists): recovery
  // must never delete/overwrite a finished recording that happens to
  // share the crashed session's stem.
  const std::wstring final_path = UniqueFinalPath(out_dir, stem);
  if (final_path.empty()) {
    return {};
  }

  // B2: with a heartbeat, bound the orphan ffmpeg's overrun. cut = last known
  // parent beat minus start plus a 3s buffer; remux `-t cut` caps the output at
  // cut (a genuinely shorter real duration wins because -t is an upper bound).
  double cut = 0;
  if (started_at > 0 && last_beat >= started_at) {
    const ULONGLONG now = static_cast<ULONGLONG>(time(nullptr));
    cut = static_cast<double>(last_beat - started_at) + 3.0;
    LogLine(L"[record] recovery trim cut=%.2fs beat_age=%.2fs", cut,
            now >= last_beat ? static_cast<double>(now - last_beat) : 0.0);
  }

  if (segs.size() == 1) {
    ULONGLONG dur = 0;
    std::string err;
    if (RemuxSegment(exe, segs[0], final_path, &dur, &err, cut,
                     /*no_overwrite=*/true)) {
      LogLine(L"[record] remux ok seg1 dur=%.2fs", dur / 1000.0);
      DeleteFileW(segs[0].c_str());
      return final_path;
    }
    LogLineA("[record] remux seg1 failed: %s", err.c_str());
    return {};
  }

  // Multi-segment: remux each into %TEMP%\desktidy_rec\segN.mp4, skip the ones
  // that remux to zero frames / fail, then concat the survivors.
  const std::wstring temp_dir = TempSegDir();
  EnsureDirExists(temp_dir);
  std::vector<std::wstring> good;
  for (size_t i = 0; i < segs.size(); ++i) {
    wchar_t name[32];
    swprintf_s(name, L"seg%zu.mp4", i + 1);
    const std::wstring tmp_path = JoinPath(temp_dir, name);
    ULONGLONG dur = 0;
    std::string err;
    // Only the final (un-finalized) segment overruns after a parent kill.
    const double seg_cut = (i + 1 == segs.size()) ? cut : 0.0;
    if (RemuxSegment(exe, segs[i], tmp_path, &dur, &err, seg_cut)) {
      LogLine(L"[record] remux ok seg%zu dur=%.2fs", i + 1, dur / 1000.0);
      good.push_back(tmp_path);
    } else {
      LogLineA("[record] remux seg%zu skipped: %s", i + 1, err.c_str());
      DeleteFileW(tmp_path.c_str());
    }
  }
  if (good.empty()) {
    LogLineA("[record] all remux failed — keeping segments");
    return {};
  }

  if (good.size() == 1) {
    // Only one segment survived — promote it straight to the (uniquified,
    // not-yet-existing) final path. No pre-delete, and the copy fallback
    // fails if a same-named file raced in, keeping the segments instead
    // of overwriting it.
    if (!MoveFileW(good[0].c_str(), final_path.c_str())) {
      if (!CopyFileW(good[0].c_str(), final_path.c_str(), TRUE)) {
        LogLineA("[record] promote single remuxed segment failed");
        return {};
      }
      DeleteFileW(good[0].c_str());
    }
    for (const auto& s : segs) {
      DeleteFileW(s.c_str());
    }
    LogLine(L"[record] concat ok out=%s (single surviving segment)",
            final_path.c_str());
    return final_path;
  }

  std::string playlist;
  for (const auto& p : good) {
    std::wstring w = p;
    for (auto& c : w) {
      if (c == L'\\') {
        c = L'/';
      }
    }
    std::string seg_u8 = NarrowUtf8(w);
    std::string esc_u8;
    esc_u8.reserve(seg_u8.size());
    for (char ch : seg_u8) {
      if (ch == '\'') {
        esc_u8 += "'\\''";
      } else {
        esc_u8.push_back(ch);
      }
    }
    playlist += "file '" + esc_u8 + "'\n";
  }
  const std::wstring list_path = JoinPath(temp_dir, stem + L".concat.txt");
  FILE* f = nullptr;
  if (_wfopen_s(&f, list_path.c_str(), L"wb") != 0 || !f) {
    LogLineA("[record] concat: cannot write playlist");
    return {};
  }
  fwrite(playlist.data(), 1, playlist.size(), f);
  fclose(f);

  // -n against the uniquified final: never delete/overwrite an existing
  // recording to make room for the recovered one.
  const std::wstring cmd = QuoteWin32ArgW(exe) +
                           L" -n -f concat -safe 0 -i " +
                           QuoteWin32ArgW(list_path) + L" -c copy " +
                           QuoteWin32ArgW(final_path);
  int code = -1;
  std::string stderr_text;
  if (!RunFfmpegCaptureStderr(cmd, 120000, &code, &stderr_text) || code != 0 ||
      FileSizeOf(final_path) == 0) {
    const std::string tail = stderr_text.size() > 200
                                 ? stderr_text.substr(stderr_text.size() - 200)
                                 : stderr_text;
    LogLineA("[record] concat failed: %s", tail.c_str());
    return {};
  }
  const ULONGLONG dur = ParseDurationMs(stderr_text);
  LogLine(L"[record] concat ok out=%s dur=%.2fs", final_path.c_str(),
          dur / 1000.0);

  for (const auto& s : segs) {
    DeleteFileW(s.c_str());
  }
  for (const auto& t : good) {
    DeleteFileW(t.c_str());
  }
  DeleteFileW(list_path.c_str());
  return final_path;
}

// P1-25: dead-ffmpeg recovery — merge leftover segments, keep them on failure.
// Runs on the recovery worker thread (audit #16): ffmpeg waits happen here,
// completion is reported with a toast marshalled to the UI thread.
bool RecoverDeadRecord(const std::wstring& exe, const std::wstring& out_dir,
                       const std::wstring& stem,
                       const std::vector<std::wstring>& segs,
                       ULONGLONG started_at, ULONGLONG last_beat,
                       const RecordStateSnapshot& snapshot) {
  const std::wstring final =
      MergeInterruptedRecording(exe, out_dir, stem, segs, started_at,
                                last_beat);
  if (final.empty()) {
    LogLineA("[record] interrupted merge failed — keeping segments");
    if (g_recovery_abandoned.load()) {
      // Exiting mid-recovery: keep the state file untouched (no
      // failure counted) so the next launch retries.
      PostRecordToast(
          TrFmt("record_recover_failed", JoinPath(out_dir, stem)));
      return false;
    }
    // AUDIT7 F3: keep the state file and persist the failure count;
    // only the kMaxRecoverFailures-th consecutive failure clears it
    // (segments stay either way for manual recovery). Clearing on
    // first failure orphaned segments whenever the cause was
    // transient (ffmpeg missing, output volume not yet mounted).
    const int failures = snapshot.recover_failures + 1;
    if (failures < kMaxRecoverFailures) {
      RecordStateSnapshot retry = snapshot;
      retry.recover_failures = failures;
      WriteRecordStateSnapshot(retry);
      LogLineA("[record] recovery failure %d/%d — state kept for retry",
               failures, kMaxRecoverFailures);
      PostRecordToast(TrFmt("record_recover_retry",
                            std::to_wstring(failures),
                            JoinPath(out_dir, stem)));
    } else {
      ClearRecordState();
      LogLineA("[record] recovery failure %d/%d — giving up, segments kept",
               failures, kMaxRecoverFailures);
      PostRecordToast(
          TrFmt("record_recover_giveup", JoinPath(out_dir, stem)));
    }
    return false;
  }
  ClearRecordState();
  LogLine(L"[record] recovered interrupted recording → %s", final.c_str());
  // Startup / crash recovery: toast only — never the keep/discard dialog
  // (that dialog is only for an intentional stop in this session).
  PostRecordToast(L"已恢复上次录制：" + final);
  return true;
}

std::wstring SanitizeRecordStem(std::wstring stem) {
  // Strip path / reserved characters so rename stays inside the record folder.
  for (wchar_t& ch : stem) {
    if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch)) {
      ch = L'_';
    }
  }
  while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'.')) {
    stem.pop_back();
  }
  size_t i = 0;
  while (i < stem.size() && stem[i] == L' ') {
    ++i;
  }
  if (i) {
    stem.erase(0, i);
  }
  return stem;
}

bool ApplyRecordKeepName(std::wstring* path, const std::wstring& stem_in) {
  if (!path || path->empty()) {
    return false;
  }
  const std::wstring stem = SanitizeRecordStem(stem_in);
  if (stem.empty()) {
    return false;
  }
  const size_t slash = path->find_last_of(L'\\');
  const size_t dot = path->find_last_of(L'.');
  const std::wstring dir =
      (slash == std::wstring::npos) ? L"" : path->substr(0, slash + 1);
  const std::wstring ext =
      (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash))
          ? path->substr(dot)
          : L".mp4";
  const std::wstring dest = dir + stem + ext;
  if (_wcsicmp(dest.c_str(), path->c_str()) == 0) {
    return true;
  }
  // Collision: the typed name belongs to another file (usually an
  // earlier recording). Confirm before replacing it — this used to
  // overwrite silently via MOVEFILE_REPLACE_EXISTING (AUDIT7 F3).
  if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
    const std::wstring msg = TrFmt("record_rename_collision", dest);
    if (!MistConfirm(nullptr, Tr("record_title").c_str(), msg.c_str(),
                     MistMsgTone::Warn,
                     /*topmost=*/true)) {
      LogLine(L"[record] rename collision declined, keeping %s",
              path->c_str());
      return true;  // keep original path
    }
  }
  // Never delete the destination before the move: if the user typed the name
  // of another recording and the move then fails, both files are lost.
  // MOVEFILE_REPLACE_EXISTING overwrites atomically only on success.
  if (!MoveFileExW(path->c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    MistAlert(nullptr, L"录屏", L"重命名失败，已保留原文件名。",
              MistMsgTone::Warn);
    return true;  // keep original path
  }
  *path = dest;
  LogLine(L"[record] renamed to %s", dest.c_str());
  return true;
}

void RevealRecordFile(const std::wstring& path) {
  if (path.empty()) {
    return;
  }
  ShellExecuteW(nullptr, L"open", L"explorer.exe",
                (L"/select,\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

constexpr wchar_t kRecDoneClass[] = L"DeskTidyNativeRecDone";
constexpr UINT kMsgRecDonePrompt = WM_APP + 1;
constexpr UINT kMsgRecToast = WM_APP + 2;
std::wstring g_pending_done_path;
HWND g_done_hwnd = nullptr;
bool g_done_class_reg = false;
bool g_done_prompt_open = false;

void RunKeepDiscardRenameDialog(std::wstring saved) {
  const ULONGLONG size = FileSizeOf(saved);
  if (size == 0) {
    LogLineA("[record] output empty, discarding");
    DeleteFileW(saved.c_str());
    MistAlert(nullptr, L"录屏", L"录屏未能保存。（文件为空或未生成，可再试一次）",
              MistMsgTone::Warn);
    return;
  }

  const size_t slash = saved.find_last_of(L'\\');
  const size_t dot = saved.find_last_of(L'.');
  const std::wstring folder =
      (slash == std::wstring::npos) ? saved : saved.substr(0, slash);
  std::wstring stem =
      (slash == std::wstring::npos) ? saved : saved.substr(slash + 1);
  std::wstring ext = L".mp4";
  if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
    ext = saved.substr(dot);
    stem = saved.substr(slash == std::wstring::npos ? 0 : slash + 1,
                        dot - (slash == std::wstring::npos ? 0 : slash + 1));
  }

  enum class Choice { Keep, Discard };
  Choice choice = Choice::Keep;
  std::wstring keep_stem = stem;
  bool answered = false;
  bool mist_attempted = false;

  MistWebDialog dlg;
  dlg.owner = nullptr;
  dlg.frameless = true;
  dlg.user_data_subdir = L"webview2-rec-done";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\record_done.html");
  bool mist_ready = false;
  if (!dlg.html_path.empty()) {
    mist_attempted = true;
    dlg.build_state = [&]() {
      std::wstring json =
          L"{\"type\":\"state\",\"title\":\"录屏已保存\",\"hint\":"
          L"\"可修改文件名后保留；丢弃将删除本次录像。关闭窗口也会保留。\","
          L"\"folder\":\"";
      json += MistJsonEscape(folder);
      json += L"\",\"value\":\"";
      json += MistJsonEscape(stem);
      json += L"\",\"ext\":\"";
      json += MistJsonEscape(ext);
      json += L"\"}";
      return json;
    };
    dlg.on_message = [&](const std::wstring& json) -> bool {
      const std::wstring type = MistJsonStringField(json, L"type");
      if (type != L"action") {
        return false;
      }
      const std::wstring id = MistJsonStringField(json, L"id");
      if (id == L"ready") {
        mist_ready = true;
        MistWebDialogPushState(&dlg);
        return false;
      }
      if (id == L"keep") {
        keep_stem = MistJsonStringField(json, L"value");
        choice = Choice::Keep;
        answered = true;
        return true;
      }
      if (id == L"discard") {
        choice = Choice::Discard;
        answered = true;
        return true;
      }
      return false;
    };
    MistWebDialogRun(&dlg, L"录屏", 540, 360);
  }

  if (!answered && mist_attempted && mist_ready) {
    // Host chrome closed without a button — same as Esc：保留。
    choice = Choice::Keep;
    keep_stem = stem;
    answered = true;
  }

  if (!answered) {
    // Mist/WebView2 unavailable — keep quietly (no Yes/No MessageBox; that
    // legend UI is what we removed). Soft toast + reveal matches update UX.
    LogLineA("[record] mist done-dialog unavailable — keep + toast");
    choice = Choice::Keep;
    keep_stem = stem;
    ShowToast(L"录屏已保存：" + saved);
  }

  if (choice == Choice::Discard) {
    DeleteFileW(saved.c_str());
    LogLineA("[record] user discarded output");
    ShowToast(L"已丢弃本次录屏");
    return;
  }
  ApplyRecordKeepName(&saved, keep_stem.empty() ? stem : keep_stem);
  RevealRecordFile(saved);
}

static std::deque<std::wstring> g_done_prompt_queue;

LRESULT CALLBACK RecDoneWndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                LPARAM lparam) {
  if (msg == kMsgRecToast) {
    std::unique_ptr<std::wstring> text(
        reinterpret_cast<std::wstring*>(lparam));
    if (text && !text->empty()) {
      ShowToast(*text);
    }
    return 0;
  }
  if (msg == kMsgRecDonePrompt) {
    std::unique_ptr<std::wstring> param_path(
        reinterpret_cast<std::wstring*>(lparam));
    std::wstring incoming = param_path ? std::move(*param_path)
                                       : std::move(g_pending_done_path);
    g_pending_done_path.clear();
    if (!incoming.empty()) {
      g_done_prompt_queue.push_back(std::move(incoming));
    }
    if (g_done_prompt_open || g_done_prompt_queue.empty()) {
      return 0;
    }
    g_done_prompt_open = true;
    while (!g_done_prompt_queue.empty()) {
      std::wstring path = std::move(g_done_prompt_queue.front());
      g_done_prompt_queue.pop_front();
      if (!path.empty()) {
        RunKeepDiscardRenameDialog(std::move(path));
      }
    }
    g_done_prompt_open = false;
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void EnsureRecDoneHwnd() {
  if (g_done_hwnd) {
    return;
  }
  HINSTANCE inst = GetModuleHandleW(nullptr);
  if (!g_done_class_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = RecDoneWndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kRecDoneClass;
    RegisterClassExW(&wc);
    g_done_class_reg = true;
  }
  g_done_hwnd = CreateWindowExW(0, kRecDoneClass, L"", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, inst, nullptr);
}

// Marshal a toast to the UI thread (the RecDone message window lives there).
// Safe from the recovery worker; a no-op once exit has abandoned recovery,
// and log-only if the message window could not be created — ShowToast itself
// must never run on a worker thread (it creates its window on the caller).
void PostRecordToast(const std::wstring& text) {
  if (text.empty() || g_recovery_abandoned.load()) {
    return;
  }
  if (!g_done_hwnd) {
    LogLine(L"[record] toast dropped (no message window): %s", text.c_str());
    return;
  }
  auto* heap_text = new std::wstring(text);
  if (!PostMessageW(g_done_hwnd, kMsgRecToast, 0,
                    reinterpret_cast<LPARAM>(heap_text))) {
    delete heap_text;
    LogLine(L"[record] toast post failed: %s", text.c_str());
  }
}
void FinalizeAndMergeAsync() {
  EnsureRecDoneHwnd();
  HANDLE proc = g_proc;
  HANDLE job = g_job;
  HANDLE stdin_wr = g_stdin_wr;
  bool adopted = g_adopted;
  std::wstring out_path = std::move(g_out_path);
  std::wstring seg_err_path = std::move(g_seg_err_path);
  g_seg_err_path.clear();
  std::vector<std::wstring> segments = std::move(g_segments);
  RecCmd cmd = g_cmd;

  g_proc = nullptr;
  g_job = nullptr;
  g_proc_pid = 0;
  g_proc_create_ms = 0;
  g_stdin_wr = nullptr;
  g_adopted = false;
  g_paused = false;
  g_auto_paused = false;
  g_pause_tick = 0;
  g_out_path.clear();
  g_segments.clear();
  g_cmd = RecCmd{};
  DestroyBadges();
  // The recording target is only meaningful for a live session; the next
  // StartRecording sets it again.
  g_capture_rc_set = false;
  g_capture_rc = RECT{};

  if (g_merge_thread.joinable()) {
    g_merge_thread.join();
  }
  g_merging.store(true);
  g_merge_thread = std::thread([proc, job, stdin_wr, adopted,
                                     out_path = std::move(out_path),
                                     seg_err_path = std::move(seg_err_path),
                                     segments = std::move(segments),
                                     cmd = std::move(cmd)]() mutable {
    if (proc) {
      if (stdin_wr) {
        DWORD written = 0;
        const char q = 'q';
        WriteFile(stdin_wr, &q, 1, &written, nullptr);
        CloseHandle(stdin_wr);
        stdin_wr = nullptr;
      } else if (adopted) {
        TerminateProcess(proc, 0);
      }
      if (WaitForSingleObject(proc, 3000) == WAIT_TIMEOUT) {
        LogLineA("[record] ffmpeg segment did not exit in time, terminating");
        TerminateProcess(proc, 0);
        WaitForSingleObject(proc, 2000);
      }
      DWORD seg_exit = 0;
      GetExitCodeProcess(proc, &seg_exit);
      CloseHandle(proc);
      LogSegmentStderrTail(seg_err_path, seg_exit, out_path);
    } else if (!seg_err_path.empty()) {
      DeleteFileW(seg_err_path.c_str());
    }
    // Job closes only now that ffmpeg has exited (or been terminated):
    // closing it earlier would KILL_ON_JOB_CLOSE a segment that is
    // still finalizing after 'q'. The merge's own concat ffmpeg gets
    // its own job in RunConcatForCmd.
    CloseRecordJob(&job);
    if (stdin_wr) {
      CloseHandle(stdin_wr);
    }
    if (!out_path.empty()) {
      segments.push_back(out_path);
    }
    const std::wstring saved = MergeSegmentsForCmd(cmd, segments);
    if (!saved.empty()) {
      LogLine(L"[record] merge saved %s", saved.c_str());
    }
    ClearRecordState();
    if (g_done_hwnd) {
      if (!saved.empty()) {
        auto* heap_saved = new std::wstring(saved);
        if (!PostMessageW(g_done_hwnd, kMsgRecDonePrompt, 0,
                          reinterpret_cast<LPARAM>(heap_saved))) {
          delete heap_saved;
        }
      } else {
        // 0 字节分段（ffmpeg 启动即败）：不能静默消失，弹失败提示告知用户。
        ShowToast(Tr("record_title") + L": ffmpeg");
      }
    }
    g_merging.store(false);
  });
}

bool StartRecording(HWND owner) {
  if (g_recovering.load() || g_merging.load()) {
    // Recovery / merge owns screen_record_state.json + the leftover segments; a new
    // recording would overwrite the state file and the worker's
    // ClearRecordState would then delete the new session's crash record.
    ShowToast(L"正在恢复上次录制，恢复完成后再开始录屏");
    return false;
  }
  if (g_proc || g_paused) {
    return false;
  }
  std::wstring ff;
  if (!EnsureFfmpegForRecording(owner, &ff) || ff.empty()) {
    return false;
  }
  const AppPrefs prefs = LoadAppPrefs();
  const auto mons = EnumMonitors();
  int mon_index = -1;
  if (!PickRecordMonitor(owner, mons, &mon_index)) {
    return false;
  }

  g_cmd = RecCmd{};
  g_cmd.ff = ff;
  g_cmd.fps = prefs.record_fps >= 15 && prefs.record_fps <= 60
                  ? prefs.record_fps
                  : 30;
  g_cmd.crf = prefs.record_quality == 0   ? 28
              : prefs.record_quality == 2 ? 18
                                          : 23;
  g_cmd.mf_quality = prefs.record_quality == 0   ? 55
                     : prefs.record_quality == 2 ? 85
                                                 : 70;
  g_cmd.use_h264_mf =
      PreferredRecordingEncoder(ff) == L"h264_mf";
  g_cmd.seconds = prefs.record_seconds;
  g_cmd.max_mb = prefs.record_max_mb;
  g_cmd.out_dir = ResolveOutDir(prefs);

  // Pre-flight free-space check on the target volume (AUDIT7 F3): a
  // recording that fills the disk mid-session dies inside ffmpeg with
  // a truncated segment; warn while the user can still free space or
  // pick another folder. Threshold: the configured size cap when set,
  // else a 512MiB floor (roughly 4+ minutes even at high bitrate).
  // Query failure (network path quirks) never blocks recording.
  {
    ULARGE_INTEGER free_bytes{};
    if (GetDiskFreeSpaceExW(g_cmd.out_dir.c_str(), &free_bytes, nullptr,
                            nullptr)) {
      const ULONGLONG need =
          g_cmd.max_mb > 0
              ? static_cast<ULONGLONG>(g_cmd.max_mb) * 1024 * 1024
              : 512ull * 1024 * 1024;
      if (free_bytes.QuadPart < need) {
        wchar_t gb[32];
        swprintf_s(gb, L"%.1f",
                   static_cast<double>(free_bytes.QuadPart) /
                       (1024.0 * 1024.0 * 1024.0));
        if (!MistConfirm(owner, Tr("record_title").c_str(),
                         TrFmt("record_low_disk", gb).c_str(),
                         MistMsgTone::Warn)) {
          g_cmd = RecCmd{};
          return false;
        }
      }
    }
  }

  SYSTEMTIME st{};
  GetLocalTime(&st);
  // AUDIT2 同秒覆盖: millisecond stem, then uniquify against anything a
  // previous same-stem session left behind (final / first segment /
  // concat playlist). Reusing a taken stem would let ffmpeg -y clobber
  // the old segment and the merge step around/delete the old final.
  const std::wstring base_stem = RecordStemFromParts(
      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
      st.wMilliseconds);
  g_cmd.stem = UniqueRecordStem(
      base_stem, [&out_dir = g_cmd.out_dir](const std::wstring& candidate) {
        const wchar_t* suffixes[] = {L".mp4", L".part001.mp4",
                                     L".concat.txt"};
        for (const wchar_t* suffix : suffixes) {
          if (GetFileAttributesW(
                  JoinPath(out_dir, candidate + suffix).c_str()) !=
              INVALID_FILE_ATTRIBUTES) {
            return true;
          }
        }
        return false;
      });
  if (g_cmd.stem.empty()) {
    LogLineA("[record] no free recording name in output dir — not starting");
    MistAlert(owner, L"录屏", L"无法创建不重名的录屏文件，已取消录制。",
              MistMsgTone::Warn);
    g_cmd = RecCmd{};
    return false;
  }
  if (g_cmd.stem != base_stem) {
    LogLine(L"[record] stem %s taken, recording as %s", base_stem.c_str(),
            g_cmd.stem.c_str());
  }

  g_capture_rc_set = false;
  if (mon_index >= 0 && mon_index < static_cast<int>(mons.size())) {
    const RECT& r = mons[static_cast<size_t>(mon_index)].monitor;
    wchar_t off[160];
    swprintf_s(off, L" -offset_x %d -offset_y %d -video_size %dx%d", r.left,
               r.top, r.right - r.left, r.bottom - r.top);
    g_cmd.region = off;
    g_capture_rc = r;
    g_capture_rc_set = true;
  }
  std::wstring mic = NormalizeRecordMic(prefs.record_mic);
  if (mic.empty()) {
    const auto mics = ListAudioCaptureDevices();
    if (!mics.empty()) {
      mic = mics.front();
    }
  }
  if (!mic.empty()) {
    // FFmpeg dshow demuxer 将 ':' 视为流分隔符，设备 FriendlyName 含 ':' 时
    // 需转义为 "\:"，随后整段参数经 QuoteWin32ArgW 按 Win32 规则转义。
    std::wstring dshow_mic;
    dshow_mic.reserve(mic.size() + 8);
    for (wchar_t c : mic) {
      if (c == L':') {
        dshow_mic += L"\\:";
      } else {
        dshow_mic.push_back(c);
      }
    }
    g_cmd.with_audio = true;
    g_cmd.audio_in =
        L" -f dshow -i " + QuoteWin32ArgW(L"audio=" + dshow_mic);
  }

  g_segments.clear();
  g_out_path.clear();
  g_paused = false;
  if (!SpawnSegment(1, g_cmd.seconds > 0)) {
    MistAlert(owner, L"录屏", L"无法启动 ffmpeg。", MistMsgTone::Warn);
    g_out_path.clear();
    g_cmd = RecCmd{};
    return false;
  }
  return true;
}

}  // namespace

void RefreshScreenRecordTheme() {
  for (HWND h : g_badges) {
    if (h && IsWindow(h)) {
      InvalidateRect(h, nullptr, TRUE);
    }
  }
  for (HWND h : g_borders) {
    if (h && IsWindow(h)) {
      InvalidateRect(h, nullptr, TRUE);
    }
  }
}

std::vector<std::wstring> ListAudioCaptureDevices() {
  std::vector<std::wstring> out;
  ICreateDevEnum* dev_enum = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr,
                                CLSCTX_INPROC_SERVER, __uuidof(ICreateDevEnum),
                                reinterpret_cast<void**>(&dev_enum));
  if (FAILED(hr) || !dev_enum) {
    return out;
  }
  IEnumMoniker* en = nullptr;
  hr = dev_enum->CreateClassEnumerator(CLSID_AudioInputDeviceCategory, &en, 0);
  if (FAILED(hr) || !en) {
    dev_enum->Release();
    return out;
  }
  IMoniker* mon = nullptr;
  ULONG fetched = 0;
  while (en->Next(1, &mon, &fetched) == S_OK && mon) {
    IPropertyBag* bag = nullptr;
    if (SUCCEEDED(mon->BindToStorage(nullptr, nullptr, IID_IPropertyBag,
                                     reinterpret_cast<void**>(&bag))) &&
        bag) {
      VARIANT var;
      VariantInit(&var);
      if (SUCCEEDED(bag->Read(L"FriendlyName", &var, nullptr)) &&
          var.vt == VT_BSTR && var.bstrVal) {
        out.push_back(var.bstrVal);
      }
      VariantClear(&var);
      bag->Release();
    }
    mon->Release();
  }
  en->Release();
  dev_enum->Release();
  return out;
}

bool IsScreenRecordPaused() { return g_paused; }

void PauseScreenRecord(bool pause) {
  if (pause == g_paused) {
    return;
  }
  if (pause) {
    if (!g_proc) {
      return;
    }
    g_pause_tick = GetTickCount();
    g_paused = true;
    // Segment + concat (Python parity): finalize the current segment, then
    // resume by spawning the next. Timestamps and file length stay correct.
    FinalizeCurrentSegment();
    if (g_proc == nullptr && !g_segments.empty()) {
      LogLineA("[record] paused (segment finalized)");
    }
    if (!g_badges.empty()) {
      for (HWND b : g_badges) {
        InvalidateRect(b, nullptr, TRUE);
      }
    }
    return;
  }
  // resume
  if (g_paused) {
    g_auto_paused = false;  // any explicit resume ends the A4 prompt state
    g_paused_accum_ms += GetTickCount() - g_pause_tick;
    g_pause_tick = 0;
    g_paused = false;
    if (!g_proc) {
      // P2-37: timed recordings must apply remaining seconds to later segments.
      bool timed = false;
      const int budget = g_cmd.seconds;
      if (budget > 0) {
        const int elapsed_s =
            static_cast<int>(ElapsedRecMs() / 1000);
        const int rem = budget - elapsed_s;
        if (rem <= 0) {
          LogLineA("[record] resume: timed budget exhausted → stop");
          FinalizeAndMergeAsync();
          return;
        }
        g_cmd.seconds = rem;
        timed = true;
      }
      if (!SpawnSegment(static_cast<int>(g_segments.size()) + 1, timed)) {
        LogLineA("[record] resume: spawn failed");
        g_paused = true;
        g_pause_tick = GetTickCount();
      }
      if (budget > 0) {
        g_cmd.seconds = budget;  // keep original budget for next pause/resume
      }
    }
    if (!g_badges.empty()) {
      for (HWND b : g_badges) {
        InvalidateRect(b, nullptr, TRUE);
      }
    }
  }
}

bool ScreenRecordSessionLive() { return g_proc != nullptr || g_paused; }

bool IsScreenRecording() {
  if (g_paused) {
    return true;
  }
  if (!g_proc) {
    return false;
  }
  const DWORD wait = WaitForSingleObject(g_proc, 0);
  if (wait != WAIT_TIMEOUT) {
    FinalizeAndMergeAsync();
    return false;
  }
  return true;
}

void StopScreenRecord() {
  if (!g_proc && !g_paused) {
    return;
  }
  FinalizeAndMergeAsync();
}

bool AdoptOrphanScreenRecord() {
  if (g_proc || g_paused || g_merging.load() || g_recovering.load()) {
    return false;
  }
  DWORD pid = 0;
  std::wstring output, exe, out_dir, stem;
  ULONGLONG create_ms = 0;
  ULONGLONG started_at = 0;
  ULONGLONG last_beat = 0;
  int recover_failures = 0;
  std::vector<std::wstring> segs;
  if (!ReadRecordState(&pid, &output, &exe, &create_ms, &out_dir, &stem,
                        &segs, &started_at, &last_beat, &recover_failures)) {
    return false;
  }
  // Derive stem/out_dir from output when the state predates those fields.
  if (stem.empty() && !output.empty()) {
    const size_t slash = output.find_last_of(L"\\/");
    std::wstring name =
        slash == std::wstring::npos ? output : output.substr(slash + 1);
    const size_t part = name.find(L".part");
    if (part != std::wstring::npos) {
      stem = name.substr(0, part);
    }
  }
  if (out_dir.empty() && !output.empty()) {
    const size_t slash = output.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      out_dir = output.substr(0, slash);
    }
  }

  // The live segment being written at crash time is stored in `output`, not in
  // `segments` (which only holds already-finalized segments). Include it so the
  // recovery remuxes the crashed, un-finalized mp4 too.
  std::vector<std::wstring> all_segs = segs;
  if (!output.empty() &&
      std::find(all_segs.begin(), all_segs.end(), output) == all_segs.end()) {
    all_segs.push_back(output);
  }

  // Audit #16: everything past this point can wait on ffmpeg (orphan kill
  // wait + remux/concat at 120s per segment). It used to run synchronously
  // here, freezing startup (App::Init) and the record hotkey for minutes.
  // Now: snapshot the state above (cheap file read, done synchronously so a
  // no-orphan Toggle does not spuriously report "recovering"), claim the
  // recovery slot, and hand the snapshot to a worker thread. Completion is
  // reported by toast from RecoverDeadRecord via PostRecordToast.
  bool expected = false;
  if (!g_recovering.compare_exchange_strong(expected, true)) {
    return false;  // duplicate start: a recovery is already running
  }
  g_recovery_abandoned.store(false);
  // Toast marshalling target must exist before the worker can finish.
  EnsureRecDoneHwnd();
  if (g_recovery_thread.joinable()) {
    g_recovery_thread.join();  // previous recovery already finished
  }
  LogLine(L"[record] orphan pid=%lu — recovering segments in background",
          pid);
  // Snapshot for the failure-count rewrite (AUDIT7 F3): the original
  // output/segments split must round-trip, not the merged all_segs.
  RecordStateSnapshot snapshot;
  snapshot.pid = pid;
  snapshot.output = output;
  snapshot.exe = exe;
  snapshot.create_ms = create_ms;
  snapshot.started_at = started_at;
  snapshot.last_beat = last_beat;
  snapshot.out_dir = out_dir;
  snapshot.stem = stem;
  snapshot.segments = segs;
  snapshot.recover_failures = recover_failures;
  try {
    g_recovery_thread = std::thread([pid, exe, out_dir, stem, all_segs,
                                     create_ms, started_at, last_beat,
                                     snapshot]() {
      struct RecoveringGuard {
        ~RecoveringGuard() { g_recovering.store(false); }
      } guard;
      try {
        // If the orphan ffmpeg is somehow still alive, terminate it and
        // wait so the merge never reads a file that is still being written
        // (moov never finalizes on a hard kill — the remux path rebuilds
        // it). PID-reuse guard: create-time + image name must match.
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION |
                                      PROCESS_TERMINATE | SYNCHRONIZE |
                                      PROCESS_VM_READ,
                                  FALSE, pid);
        if (proc) {
          if (WaitForSingleObject(proc, 0) == WAIT_TIMEOUT) {
            const ULONGLONG live_ms = ProcessCreateTimeMs(proc);
            bool same = create_ms == 0 || live_ms == 0;
            if (!same) {
              const ULONGLONG diff = live_ms > create_ms
                                         ? live_ms - create_ms
                                         : create_ms - live_ms;
              same = diff <= 2000;
            }
            if (same && IsFfmpegImage(pid, exe)) {
              TerminateProcess(proc, 0);
              WaitForSingleObject(proc, 2000);
              LogLine(L"[record] orphan pid=%lu alive — terminated", pid);
            } else {
              LogLine(
                  L"[record] orphan pid=%lu alive but not our ffmpeg — not "
                  L"terminating",
                  pid);
            }
          }
          CloseHandle(proc);
        }
        RecoverDeadRecord(exe, out_dir, stem, all_segs, started_at,
                          last_beat, snapshot);
      } catch (...) {
        // Never let an exception escape the worker (std::terminate) or leave
        // g_recovering stuck: the state file is untouched on this path, so
        // the next launch / Toggle retries the recovery.
        LogLineA("[record] recovery worker exception — state kept for retry");
      }
    });
  } catch (...) {
    g_recovering.store(false);
    LogLineA("[record] recovery thread spawn failed — state kept for retry");
    return false;
  }
  // Async contract: false means "not recovered (yet)". The historical
  // synchronous true drove App::Init's "已恢复…文件已保存" tray balloon;
  // claiming success before the merge finishes would be wrong, so the
  // completion toast is now the only success signal.
  return false;
}

// P1-25 + audit #16: startup recovery — kick off background recovery of a
// recording interrupted by a crash. Returns immediately; see
// AdoptOrphanScreenRecord for the async return contract.
bool RecoverInterruptedRecording() {
  return AdoptOrphanScreenRecord();
}

void ReapScreenRecordOnExit() {
  if (g_recovery_thread.joinable()) {
    if (g_recovering.load()) {
      // Exit during recovery (audit #16): do NOT join — that would freeze
      // shutdown for the remaining ffmpeg waits (up to 120s/segment).
      // Detach and abandon: the state file stays, segments stay (they are
      // only deleted after a successful merge), and the next launch
      // retries. The worker suppresses its toast once abandoned; if it
      // still finishes during teardown it clears state normally, and if
      // the process dies first it is equivalent to the original crash.
      g_recovery_abandoned.store(true);
      g_recovery_thread.detach();
      LogLineA("[record] exit during recovery — state kept, retry next launch");
    } else {
      g_recovery_thread.join();
    }
  }
  // Bounded merge join (AUDIT4 P1-3): concat can wait 120s/segment, so
  // exit waits at most kRecordMergeJoinMs, then detaches and leaves
  // screen_record_state.json + segments for next-launch recovery
  // (segments are only deleted after a successful merge).
  auto join_merge_bounded = []() -> bool {
    if (!g_merge_thread.joinable()) return true;
    const HANDLE h = static_cast<HANDLE>(g_merge_thread.native_handle());
    const DWORD r =
        h ? WaitForSingleObject(h, lifeguard::kRecordMergeJoinMs)
          : WAIT_TIMEOUT;
    if (r == WAIT_OBJECT_0) {
      g_merge_thread.join();
      return true;
    }
    LogLineA("[record] exit merge join timeout — state kept, retry next launch");
    g_merge_thread.detach();
    return false;
  };
  if (!join_merge_bounded()) {
    return;  // merge still owns the state file; touch nothing else
  }
  // P1-25: clean exit merges segments instead of deleting them. Crash path
  // leaves screen_record_state.json so the next launch can AdoptOrphan…
  const bool had_active = (g_proc != nullptr || g_paused);
  if (had_active) {
    g_auto_paused = false;
    // Same async finalize as a manual stop (ffmpeg 'q' + concat on the
    // merge thread), then the same bounded join — the old synchronous
    // MergeSegments() here could block logoff for minutes.
    FinalizeAndMergeAsync();
    if (!join_merge_bounded()) {
      return;  // state kept for recovery; globals already handed off
    }
  }
  g_out_path.clear();
  g_segments.clear();
  g_cmd = RecCmd{};
  g_proc_pid = 0;
  if (had_active && !g_merging.load()) {
    ClearRecordState();
  }
}

bool ToggleScreenRecord(HWND owner) {
  // MistWebDialogRun pumps the thread queue; WM_HOTKEY / relay can re-enter
  // here and open a second「选择录制目标」dialog (F4 / Ctrl+Alt+3 double UI).
  static bool busy = false;
  if (busy) {
    return false;
  }
  busy = true;
  struct BusyGuard {
    ~BusyGuard() { busy = false; }
  } guard;

  AdoptOrphanScreenRecord();
  if (IsScreenRecording()) {
    StopScreenRecord();
    return true;
  }
  return StartRecording(owner);
}
