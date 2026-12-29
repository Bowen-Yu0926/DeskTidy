#include "ssh_sftp.h"

#include "i18n.h"
#include "log.h"
#include "paths_util.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>

namespace {

std::string Err(const char* key) { return NarrowUtf8(Tr(key)); }
std::string ErrFmt(const char* key, const std::wstring& a,
                   const std::wstring& b = L"") {
  return NarrowUtf8(TrFmt(key, a, b));
}

long long NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// stderr 错误模式：服务器 banner 等无关输出不误判为失败；
// 传输另有大小校验、列表另有 cwd 校验兜底。
bool StderrLooksLikeError(const std::string& text) {
  static const char* kPatterns[] = {
      "Permission denied", "permission denied", "No such file",
      "not found", "Couldn't", "Could not ", "Can't ", "Cannot ",
      "Failure", "failure", "Connection closed", "Broken pipe",
      "not a directory", "Is a directory", "File exists",
      "Operation unsupported", "Read-only", "No space", "Disk quota",
      "Invalid ", "Connection refused", "timed out",
      "Host key verification failed", "REMOTE HOST IDENTIFICATION",
      "No route", "Network is unreachable", "Directory not empty",
      "not empty", "Authentication failed",
      "Too many authentication failures", "subsystem request failed",
      "ssh_dispatch", "remote ",
  };
  for (const char* p : kPatterns) {
    if (text.find(p) != std::string::npos) return true;
  }
  return false;
}

// 取 stderr 尾部最后几行作用户可读错误（截断防超长）。
std::string SummarizeStderr(const std::string& text) {
  std::string t = text;
  while (!t.empty() && (t.back() == '\n' || t.back() == '\r' ||
                        t.back() == ' ' || t.back() == '\t')) {
    t.pop_back();
  }
  if (t.size() > 600) t = "..." + t.substr(t.size() - 600);
  return t;
}

long long LocalFileMtime(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  const std::wstring lp = LongPathForWin32(path);
  if (!GetFileAttributesExW(lp.c_str(), GetFileExInfoStandard, &data)) {
    return -1;
  }
  ULARGE_INTEGER ticks;
  ticks.LowPart = data.ftLastWriteTime.dwLowDateTime;
  ticks.HighPart = data.ftLastWriteTime.dwHighDateTime;
  return static_cast<long long>(ticks.QuadPart / 10000000ULL -
                                11644473600ULL);
}

bool WriteTextFile(const std::wstring& path, const std::string& text) {
  const std::wstring lp = LongPathForWin32(path);
  HANDLE f = CreateFileW(lp.c_str(), GENERIC_WRITE, 0, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool ok = WriteFile(f, text.data(),
                            static_cast<DWORD>(text.size()), &written,
                            nullptr) &&
                  written == text.size();
  CloseHandle(f);
  return ok;
}

bool ReadTextFile(const std::wstring& path, std::string* out) {
  const std::wstring lp = LongPathForWin32(path);
  HANDLE f = CreateFileW(lp.c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  char buf[4096];
  DWORD got = 0;
  std::string text;
  while (ReadFile(f, buf, sizeof(buf), &got, nullptr) && got > 0) {
    text.append(buf, got);
    if (text.size() > 65536) break;
  }
  CloseHandle(f);
  *out = text;
  return true;
}

long long LocalFileSize(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  const std::wstring lp = LongPathForWin32(path);
  if (!GetFileAttributesExW(lp.c_str(), GetFileExInfoStandard, &data)) {
    return -1;
  }
  return (static_cast<long long>(data.nFileSizeHigh) << 32) |
         data.nFileSizeLow;
}

// 环境块白名单化：只透传系统/用户目录/agent 套接字等必需
// 变量，父进程环境里的 SSH_ASKPASS*、GIT_SSH*、代理类变量
// 不进 sftp 子进程（防环境注入改道认证/连接）。SSH_ASKPASS
// 指向 deskTerm 自身（--askpass 弹窗，见 deskterm_main.cpp），
// REQUIRE=force 需 OpenSSH 8.4+；旧版靠 DISPLAY 触发，一并
// 设置。DESKTIDY_ASKPASS_CONTEXT 带 user@host:port 供弹窗
// 展示连接上下文（非机密，主机字段已经校验）。
std::wstring BuildEnvBlock(const sshcore::SshHost& host,
                           const std::wstring& askpass_pipe_name) {
  static const wchar_t* kBlocked[] = {
      L"SSH_ASKPASS", L"SSH_ASKPASS_REQUIRE", L"DISPLAY", L"TERM",
      L"GIT_SSH", L"GIT_SSH_COMMAND",
      L"HTTP_PROXY", L"HTTPS_PROXY", L"ALL_PROXY", L"NO_PROXY", L"FTP_PROXY",
      L"DESKTIDY_ASKPASS_CONTEXT", L"DESKTIDY_ASKPASS_PIPE",
      L"DESKTIDY_ASKPASS_HAS_JUMP",
  };
  const std::wstring self = NativeExePath();
  std::vector<std::wstring> entries;
  if (LPWCH env = GetEnvironmentStringsW()) {
    for (const wchar_t* p = env; *p;) {
      const std::wstring entry(p);
      if (!entry.empty() && entry[0] != L'=') {
        const size_t eq = entry.find(L'=');
        const std::wstring key =
            eq == std::wstring::npos ? entry : entry.substr(0, eq);
        bool blocked = false;
        for (const wchar_t* b : kBlocked) {
          if (_wcsicmp(key.c_str(), b) == 0) { blocked = true; break; }
        }
        if (!blocked) entries.push_back(entry);
      }
      p += entry.size() + 1;
    }
    FreeEnvironmentStringsW(env);
  }
  entries.push_back(L"SSH_ASKPASS=" + self);
  entries.push_back(L"SSH_ASKPASS_REQUIRE=force");
  entries.push_back(L"DISPLAY=desktidy");
  entries.push_back(L"TERM=dumb");
  const std::string host_disp =
      sshcore::IsIpv6Host(host.host) ? "[" + host.host + "]" : host.host;
  std::string context = host.user.empty() ? host_disp
                                          : host.user + "@" + host_disp;
  context += ":" + std::to_string(host.port);
  entries.push_back(L"DESKTIDY_ASKPASS_CONTEXT=" + WidenUtf8(context));
  if (!host.jump.empty()) {
    entries.push_back(L"DESKTIDY_ASKPASS_HAS_JUMP=1");
  }
  if (!askpass_pipe_name.empty()) {
    entries.push_back(L"DESKTIDY_ASKPASS_PIPE=" + askpass_pipe_name);
  }
  std::sort(entries.begin(), entries.end(),
            [](const std::wstring& a, const std::wstring& b) {
              const size_t ea = a.find(L'=');
              const size_t eb = b.find(L'=');
              const std::wstring ka = ea == std::wstring::npos ? a : a.substr(0, ea);
              const std::wstring kb = eb == std::wstring::npos ? b : b.substr(0, eb);
              return _wcsicmp(ka.c_str(), kb.c_str()) < 0;
            });
  std::wstring block;
  for (const std::wstring& e : entries) {
    block += e;
    block += L'\0';
  }
  block += L'\0';
  return block;
}

std::wstring UserProfileDir() {
  wchar_t buf[MAX_PATH * 2] = {};
  const DWORD n = GetEnvironmentVariableW(
      L"USERPROFILE", buf,
      static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
  if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return {};
  return buf;
}

}  // namespace

SftpManager::~SftpManager() { Shutdown(); }

void SftpManager::Start(std::wstring sftp_exe, DoneFn on_done,
                        ProgressFn on_progress) {
  sftp_exe_ = std::move(sftp_exe);
  on_done_ = std::move(on_done);
  on_progress_ = std::move(on_progress);
  worker_ = std::thread([this] { WorkerLoop(); });
}

void SftpManager::Enqueue(SftpJob job) {
  auto is_mutating = [](SftpJob::Kind k) {
    return k == SftpJob::Kind::Mkdir || k == SftpJob::Kind::Rename ||
           k == SftpJob::Kind::Remove || k == SftpJob::Kind::Upload;
  };
  job.generation = cancel_generation_.load();
  // 目录缓存命中（非强制刷新且同主机无在途/排队变更操作）：直接回调
  // 不入队，并同步取消队列中该主机已被取代的旧 List，防旧 List 延迟覆盖。
  if (job.kind == SftpJob::Kind::List && !job.force_refresh &&
      !job.remote_path.empty() && on_done_) {
    bool has_pending_write = false;
    std::deque<SftpJob> superseded_on_hit;
    SftpResult cached_result;
    bool hit_cached = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (busy_ && current_host_id_ == job.host_id && current_is_mutating_) {
        has_pending_write = true;
      }
      if (!has_pending_write) {
        for (const SftpJob& q : queue_) {
          if (q.host_id == job.host_id && is_mutating(q.kind)) {
            has_pending_write = true;
            break;
          }
        }
      }
      if (!has_pending_write) {
        const std::string key = sshcore::SftpDirCache::Key(
            job.host_id, sshcore::HostConnectionFingerprint(job.host),
            job.remote_path);
        sshcore::SftpDirCacheEntry entry;
        {
          std::lock_guard<std::mutex> clk(cache_mu_);
          hit_cached = dir_cache_.Get(key, NowMs(), &entry);
        }
        if (hit_cached) {
          for (auto it = queue_.begin(); it != queue_.end();) {
            if (it->kind == SftpJob::Kind::List &&
                it->host_id == job.host_id) {
              superseded_on_hit.push_back(std::move(*it));
              it = queue_.erase(it);
            } else {
              ++it;
            }
          }
          cached_result.kind = job.kind;
          cached_result.id = job.id;
          cached_result.host_id = job.host_id;
          cached_result.ok = true;
          cached_result.cwd = entry.cwd;
          cached_result.remote_path = job.remote_path;
          cached_result.entries = std::move(entry.entries);
          cached_result.truncated = entry.truncated;
        }
      }
    }
    if (hit_cached) {
      for (const SftpJob& old : superseded_on_hit) {
        SftpResult dropped;
        dropped.kind = old.kind;
        dropped.id = old.id;
        dropped.host_id = old.host_id;
        dropped.cancelled = true;
        dropped.error = Err("sftp_err_cancelled");
        dropped.remote_path = old.remote_path;
        on_done_(std::move(dropped));
      }
      on_done_(std::move(cached_result));
      return;
    }
  }
  std::deque<SftpJob> superseded;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_) return;
    if (job.kind == SftpJob::Kind::List) {
      // 同主机排队中的旧列表已被新导航取代：直接以 cancelled
      // 回报，不让它占一轮网络往返拖慢最新目录（页面按 job id
      // 忽略过期结果）。
      for (auto it = queue_.begin(); it != queue_.end();) {
        if (it->kind == SftpJob::Kind::List &&
            it->host_id == job.host_id) {
          superseded.push_back(std::move(*it));
          it = queue_.erase(it);
        } else {
          ++it;
        }
      }
    }
    queue_.push_back(std::move(job));
  }
  if (on_done_) {
    for (const SftpJob& old : superseded) {
      SftpResult result;
      result.kind = old.kind;
      result.id = old.id;
      result.host_id = old.host_id;
      result.cancelled = true;
      result.error = Err("sftp_err_cancelled");
      result.remote_path = old.remote_path;
      on_done_(std::move(result));
    }
  }
  cv_.notify_one();
}

bool SftpManager::Busy() {
  std::lock_guard<std::mutex> lk(mu_);
  return busy_ || !queue_.empty();
}

bool SftpManager::HasPendingForHost(const std::string& host_id) {
  std::lock_guard<std::mutex> lk(mu_);
  if (busy_ && current_host_id_ == host_id) return true;
  for (const SftpJob& job : queue_) {
    if (job.host_id == host_id) return true;
  }
  return false;
}

void SftpManager::CancelAll() {
  cancel_generation_.fetch_add(1);  // 旧世代任务一律不再执行
  cancel_current_.store(true);
  // 排队任务直接以 cancelled 回报（不再逐个拉起 sftp 进程）；
  // 当前任务靠杀进程让工作线程等待立即返回，连接随之失效。
  std::deque<SftpJob> dropped;
  {
    std::lock_guard<std::mutex> lk(mu_);
    dropped.swap(queue_);
  }
  if (on_done_) {
    for (const SftpJob& job : dropped) {
      SftpResult result;
      result.kind = job.kind;
      result.id = job.id;
      result.host_id = job.host_id;
      result.cancelled = true;
      result.error = Err("sftp_err_cancelled");
      result.remote_path = job.remote_path;
      result.local_path = job.local_path;
      on_done_(std::move(result));
    }
  }
  AbortCurrentConn();
}

void SftpManager::AbortCurrentConn() {
  std::lock_guard<std::mutex> lk(conn_handle_mu_);
  if (active_job_) {
    TerminateJobObject(static_cast<HANDLE>(active_job_), 1);
  } else if (active_process_) {
    TerminateProcess(static_cast<HANDLE>(active_process_), 1);
  }
}

void SftpManager::Shutdown() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_) return;
    stop_ = true;
  }
  CancelAll();
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

void SftpManager::WorkerLoop() {
  for (;;) {
    SftpJob job;
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
      if (stop_ && queue_.empty()) break;
      if (queue_.empty()) continue;
      job = std::move(queue_.front());
      queue_.pop_front();
      busy_ = true;
      current_host_id_ = job.host_id;
      current_is_mutating_ = job.kind == SftpJob::Kind::Mkdir ||
                             job.kind == SftpJob::Kind::Rename ||
                             job.kind == SftpJob::Kind::Remove ||
                             job.kind == SftpJob::Kind::Upload;
    }
    cancel_current_.store(false);
    SftpResult result;
    if (job.generation != cancel_generation_.load()) {
      // 已被取消但工作线程先取走：不执行、不写命令，直接回报。
      result.kind = job.kind;
      result.id = job.id;
      result.host_id = job.host_id;
      result.cancelled = true;
      result.error = Err("sftp_err_cancelled");
      result.remote_path = job.remote_path;
      result.local_path = job.local_path;
    } else {
      result = Execute(job);
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      busy_ = false;
      current_host_id_.clear();
      current_is_mutating_ = false;
    }
    if (on_done_) on_done_(std::move(result));
  }
  CloseConn();
}

void SftpManager::CloseConn() {
  {
    std::lock_guard<std::mutex> lk(conn_handle_mu_);
    active_process_ = nullptr;
    active_job_ = nullptr;
  }
  if (!conn_) return;
  conn_->dead.store(true);
  if (conn_->stdin_write) {
    CloseHandle(static_cast<HANDLE>(conn_->stdin_write));
    conn_->stdin_write = nullptr;
  }
  if (conn_->job_object) {
    TerminateJobObject(static_cast<HANDLE>(conn_->job_object), 1);
  } else if (conn_->process) {
    TerminateProcess(static_cast<HANDLE>(conn_->process), 1);
  }
  if (conn_->process) {
    WaitForSingleObject(static_cast<HANDLE>(conn_->process), 3000);
  }
  if (conn_->out_reader.joinable()) conn_->out_reader.join();
  if (conn_->err_reader.joinable()) conn_->err_reader.join();
  if (conn_->process) CloseHandle(static_cast<HANDLE>(conn_->process));
  if (conn_->job_object) CloseHandle(static_cast<HANDLE>(conn_->job_object));
  conn_.reset();
}

bool SftpManager::EnsureConn(const SftpJob& job, std::string* error) {
  const std::string fingerprint =
      sshcore::HostConnectionFingerprint(job.host);
  if (conn_ && conn_->host_id == job.host_id &&
      conn_->fingerprint == fingerprint && !conn_->dead.load() &&
      conn_->stdin_write != nullptr) {
    // 进程还活着才复用（认证只做一次）。
    DWORD code = 0;
    if (GetExitCodeProcess(static_cast<HANDLE>(conn_->process), &code) &&
        code == STILL_ACTIVE) {
      return true;
    }
    conn_->dead.store(true);
  }
  CloseConn();
  if (sftp_exe_.empty()) {
    *error = Err("sftp_err_no_exe");
    return false;
  }
  const std::vector<std::string> argv =
      sshcore::BuildSftpArgs(NarrowUtf8(sftp_exe_), job.host);
  if (argv.empty()) {
    *error = Err("sftp_err_bad_host");
    return false;
  }
  std::wstring cmdline;
  for (const std::string& a : argv) {
    if (!cmdline.empty()) cmdline += L' ';
    cmdline += sshcore::QuoteWin32Arg(WidenUtf8(a));
  }

  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE in_read = nullptr, in_write = nullptr;
  HANDLE out_read = nullptr, out_write = nullptr;
  HANDLE err_read = nullptr, err_write = nullptr;
  auto fail = [&](const std::string& what) {
    *error = what;
    for (HANDLE h : {in_read, in_write, out_read, out_write, err_read,
                     err_write}) {
      if (h) CloseHandle(h);
    }
    return false;
  };
  // 显式指定 64KB 管道缓冲：单批载荷含 512 行 version 填充（>=4115B），
  // 若用默认 4096B 缓冲，在握手/Askpass 等待期间 sftp.exe 尚未读 stdin 时
  // 首次 WriteFile 就会同步阻塞，绕过超时与进度检测。
  if (!CreatePipe(&in_read, &in_write, &sa, 65536) ||
      !CreatePipe(&out_read, &out_write, &sa, 65536) ||
      !CreatePipe(&err_read, &err_write, &sa, 16384)) {
    return fail(Err("sftp_err_pipe").c_str());
  }
  // 本端句柄不继承，避免子进程持有写端导致 EOF 永不到达。
  SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = in_read;
  si.hStdOutput = out_write;
  si.hStdError = err_write;
  PROCESS_INFORMATION pi{};
  std::unique_ptr<AskpassSecretPipe> askpass_pipe;
  std::wstring askpass_pipe_name;
  if (sshcore::EffectiveAuthMode(job.host) == "password" &&
      !job.host.password.empty()) {
    askpass_pipe = std::make_unique<AskpassSecretPipe>();
    askpass_pipe_name = askpass_pipe->Start(job.host.password);
  }
  std::wstring env = BuildEnvBlock(job.host, askpass_pipe_name);
  const std::wstring cwd = UserProfileDir();
  std::vector<wchar_t> cmd(cmdline.begin(), cmdline.end());
  cmd.push_back(L'\0');
  const BOOL created = CreateProcessW(
      sftp_exe_.c_str(), cmd.data(), nullptr, nullptr, TRUE,
      CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(),
      cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
  CloseHandle(in_read);
  CloseHandle(out_write);
  CloseHandle(err_write);
  if (!created) {
    CloseHandle(in_write);
    CloseHandle(out_read);
    CloseHandle(err_read);
    *error = ErrFmt("sftp_err_start",
                    std::to_wstring(GetLastError()));
    return false;
  }
  CloseHandle(pi.hThread);

  auto conn = std::make_unique<Conn>();
  conn->host_id = job.host_id;
  conn->fingerprint = fingerprint;
  conn->process = pi.hProcess;
  conn->stdin_write = in_write;
  conn->askpass_pipe = std::move(askpass_pipe);
  // Job 对象：deskTerm 崩溃/被杀时 sftp 不留孤儿。
  HANDLE job_object = CreateJobObjectW(nullptr, nullptr);
  if (job_object) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job_object, JobObjectExtendedLimitInformation,
                            &info, sizeof(info));
    if (AssignProcessToJobObject(job_object, pi.hProcess)) {
      conn->job_object = job_object;
    } else {
      CloseHandle(job_object);
    }
  }
  Conn* raw = conn.get();
  conn->out_reader = std::thread([raw, out_read] {
    std::string pending;
    char buf[8192];
    DWORD got = 0;
    while (ReadFile(out_read, buf, sizeof(buf), &got, nullptr) && got > 0) {
      pending.append(buf, got);
      size_t pos;
      while ((pos = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        pending.erase(0, pos + 1);
        {
          std::lock_guard<std::mutex> lk(raw->mu);
          if (sshcore::IsSftpVersionMarker(line)) {
            // 标记行（真标记+刷缓冲填充）只计数不入队：
            // 填充每批数百行，入队会挤占输出封顶与解析。
            ++raw->markers.received;
          } else if (raw->batch_lines >= 20000 ||
                     raw->batch_bytes + line.size() > 8 * 1024 * 1024) {
            // 按整批累计总量封顶（非仅当前排队量）：防止工作线程持续搬移
            // 绕过 20000 行 / 8 MiB 上限导致 OOM。
            raw->out_overflow = true;
          } else {
            ++raw->batch_lines;
            raw->batch_bytes += line.size() + 1;
            raw->out_bytes += line.size() + 1;
            raw->out_lines.push_back(std::move(line));
          }
        }
        raw->cv.notify_all();
      }
      // 防异常输出灌爆：单行封顶丢弃。
      if (pending.size() > 1024 * 1024) pending.clear();
    }
    CloseHandle(out_read);
    raw->dead.store(true);
    raw->cv.notify_all();
  });
  conn->err_reader = std::thread([raw, err_read] {
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(err_read, buf, sizeof(buf), &got, nullptr) && got > 0) {
      std::lock_guard<std::mutex> lk(raw->mu);
      raw->err_tail.append(buf, got);
      if (raw->err_tail.size() > 16384) {
        raw->err_tail.erase(0, raw->err_tail.size() - 16384);
      }
      raw->batch_err.append(buf, got);
      if (raw->batch_err.size() > 16384) {
        raw->batch_err.erase(0, raw->batch_err.size() - 16384);
      }
    }
    CloseHandle(err_read);
  });
  {
    std::lock_guard<std::mutex> lk(conn_handle_mu_);
    active_process_ = conn->process;
    active_job_ = conn->job_object;
  }
  conn_ = std::move(conn);
  LogLineA("[sftp] connected process started host_id=%s",
           job.host_id.c_str());
  return true;
}

std::string SftpManager::NewStderrSinceMark() {
  if (!conn_) return {};
  std::lock_guard<std::mutex> lk(conn_->mu);
  return conn_->batch_err;
}

bool SftpManager::RunCommands(const SftpJob& job,
                              const std::vector<std::string>& commands,
                              std::vector<std::string>* out_lines,
                              std::string* error, bool* out_truncated,
                              bool is_transfer) {
  if (out_truncated) *out_truncated = false;
  if (!EnsureConn(job, error)) return false;
  // 首次建连先做一轮纯 version 握手批，吸收并清空 SSH 握手期的服务端 Banner
  // 与 Warning stderr，避免首个业务批被 Banner 里的 "denied"/"failed" 误杀。
  if (!conn_->authed && !commands.empty()) {
    std::vector<std::string> probe_out;
    if (!RunCommands(job, {}, &probe_out, error, nullptr, false)) return false;
  }
  out_lines->clear();
  if (job.generation != cancel_generation_.load()) {
    *error = Err("sftp_err_cancelled");
    CloseConn();  // 立即回收进程/管道/askpass 线程，不滞留泄漏
    return false;  // 写命令与推进标记前复查取消世代，防污染分帧/串话
  }
  long long marker_target = 0;
  {
    std::lock_guard<std::mutex> lk(conn_->mu);
    conn_->batch_err.clear();
    conn_->out_lines.clear();  // 上一轮残留（不应有）丢弃防串话
    conn_->out_bytes = 0;
    conn_->batch_lines = 0;
    conn_->batch_bytes = 0;
    conn_->out_overflow = false;
    marker_target = conn_->markers.BeginBatch();
  }
  // 常驻连接 + 填充 version 行刷 stdout 全缓冲（见 ssh_core
  // BuildSftpBatchPayload）：不再每批 quit 重连，认证只做一次，
  // 后续列目录只剩命令本身的往返。stdin 保持打开供下一批与
  // 填充升级使用。
  const std::string payload = sshcore::BuildSftpBatchPayload(commands);
  DWORD written = 0;
  if (!WriteFile(static_cast<HANDLE>(conn_->stdin_write), payload.data(),
                 static_cast<DWORD>(payload.size()), &written, nullptr) ||
      written != payload.size()) {
    *error = Err("sftp_err_write");
    CloseConn();
    return false;
  }
  const bool transfer = is_transfer && !commands.empty() &&
                        (job.kind == SftpJob::Kind::Upload ||
                         job.kind == SftpJob::Kind::Download);
  // 首次连接含密码/指纹弹窗输入时间，放宽到 5 分钟；已认证的
  // 普通操作 60s。下载不限总时长（有 2 分钟停滞检测）；上传没有
  // 可观测的进度（OpenSSH sftp 的进度条只在 stderr 是终端时输出，
  // 管道下无任何输出），只能按文件大小估一个宽松总时长兜底，防
  // worker 永久挂起阻塞后续排队任务（10 分钟 + 16KB/s 折算）。
  // 纯 version 握手探测批（is_probe）严禁按传输口径计时或发进度。
  long long upload_timeout_ms = 0;
  if (transfer && job.kind == SftpJob::Kind::Upload) {
    constexpr long long kTransferBaseMs = 10LL * 60 * 1000;
    constexpr long long kMinBytesPerSec = 16 * 1024;
    upload_timeout_ms =
        kTransferBaseMs +
        (job.total_size > 0 ? job.total_size / kMinBytesPerSec * 1000 : 0);
  }
  const long long timeout_ms =
      transfer ? upload_timeout_ms : (conn_->authed ? 60000 : 300000);
  const long long started = NowMs();
  long long last_progress = 0;
  long long last_part_size = -1;
  long long last_growth = started;
  int filler_sent = sshcore::kSftpFlushFillerVersions;
  long long last_filler_ms = started;
  const std::wstring part_path =
      (transfer && job.kind == SftpJob::Kind::Download)
          ? job.local_path + L".part"
          : std::wstring();
  for (;;) {
    std::unique_lock<std::mutex> lk(conn_->mu);
    // 标记计数谓词 O(1)：reader 数到真标记序号即本批完成，
    // 不再每轮全扫排队行（大列表 O(n^2)）。
    const bool ready = conn_->cv.wait_for(
        lk, std::chrono::milliseconds(250), [this, marker_target] {
          return conn_->dead.load() || cancel_current_.load() ||
                 conn_->markers.BatchDone(marker_target) ||
                 conn_->out_overflow;
        });
    const bool overflow = conn_->out_overflow;
    const bool marker = conn_->markers.BatchDone(marker_target);
    // 命令输出恒在真标记之前到达（同一 stdout 流保序），
    // 队列里的非标记行全部属于本批。
    while (!conn_->out_lines.empty()) {
      std::string line = std::move(conn_->out_lines.front());
      conn_->out_lines.pop_front();
      conn_->out_bytes -= std::min(conn_->out_bytes, line.size() + 1);
      out_lines->push_back(std::move(line));
    }
    lk.unlock();
    if (overflow && !marker) {
      *error = "远端输出过多，已断开连接，请缩小目录后重试";  // i18n-exempt: sftp status, no Tr key in this round
      CloseConn();  // 分帧已不可信，立即回收连接防串话与泄漏
      return false;
    }
    if (marker) {
      conn_->authed = true;
      // 输出总量封顶丢弃过行但标记仍完整到达：分帧可信，但本批
      // 结果行不完整——告知调用方（列表按截断明示；依赖输出核对
      // 的操作不得把缺失当“未生效”误报）。
      if (overflow && out_truncated) *out_truncated = true;
      // stdout 收到 version 标记时，stderr 读取线程可能尚未把本轮错误
      // 刷入 batch_err；短暂让出时间片等待管道缓冲落位，降低双管道竞态。
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      return true;
    }
    if (cancel_current_.load() ||
        job.generation != cancel_generation_.load()) {
      *error = Err("sftp_err_cancelled");
      CloseConn();  // 立即回收被取消的 sftp 进程与 askpass 管道
      return false;
    }
    if (conn_->dead.load()) {
      // 等 stderr 尾巴落盘再摘要，随后回收死连接。
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      std::string err = SummarizeStderr(NewStderrSinceMark());
      if (err.empty()) {
        std::lock_guard<std::mutex> elk(conn_->mu);
        err = SummarizeStderr(conn_->err_tail);
      }
      CloseConn();
      *error = err.empty() ? Err("sftp_err_disconnected") : err;
      return false;
    }
    const long long now = NowMs();
    if (timeout_ms > 0 && now - started > timeout_ms) {
      *error = Err("sftp_err_timeout");
      CloseConn();
      return false;
    }
    // 填充升级：仅在已认证稳态连接且在途未确认标记低于 2048 行（~16KB）
    // 且本批填充 <= 4096 行时才追加，避免慢操作连续叠加塞爆 64KB 管道。
    const int kSafeMaxFiller = std::min(sshcore::kSftpFlushMaxFillerVersions, 4096);
    if (!transfer && conn_->authed && now - last_filler_ms >= 800 &&
        filler_sent < kSafeMaxFiller &&
        conn_->stdin_write != nullptr) {
      last_filler_ms = now;
      int add = 0;
      {
        std::lock_guard<std::mutex> lk2(conn_->mu);
        add = conn_->markers.EscalateFiller(filler_sent, kSafeMaxFiller, 2048);
      }
      if (add > 0) {
        filler_sent += add;
        const std::string filler = sshcore::SftpVersionFiller(add);
        DWORD w = 0;
        if (!WriteFile(static_cast<HANDLE>(conn_->stdin_write),
                       filler.data(),
                       static_cast<DWORD>(filler.size()), &w, nullptr) ||
            w != filler.size()) {
          *error = Err("sftp_err_write");
          CloseConn();
          return false;
        }
      }
    }
    if (transfer && now - last_progress >= 250) {
      last_progress = now;
      long long done_bytes = -1;
      if (job.kind == SftpJob::Kind::Download) {
        const long long size = LocalFileSize(part_path);
        done_bytes = size < 0 ? 0 : size;
        if (size != last_part_size) {
          last_part_size = size;
          last_growth = now;
        } else {
          // 停滞检测与 on_progress_ 解耦，且 .part 尚未创建（size < 0）
          // 时同样纳入超时（已认证 2 分钟、首次握手 5 分钟），防挂死工作线程。
          const long long stall_limit =
              (size < 0 && !conn_->authed) ? 300000 : 120000;
          if (now - last_growth > stall_limit) {
            *error = Err("sftp_err_stalled");
            CloseConn();
            return false;
          }
        }
      }
      if (on_progress_) {
        SftpProgress p;
        p.id = job.id;
        p.total_bytes = job.total_size;
        p.elapsed_ms = now - started;
        p.done_bytes = done_bytes;
        on_progress_(p);
      }
    }
    (void)ready;
  }
}

SftpResult SftpManager::Execute(const SftpJob& job) {
  SftpResult result;
  result.kind = job.kind;
  result.id = job.id;
  result.host_id = job.host_id;
  result.remote_path = job.remote_path;
  result.local_path = job.local_path;
  // 第二道闸：统一校验远端/本地路径，杜绝任何调用方绕过校验引发批命令注入。
  const bool allow_empty_remote = job.kind == SftpJob::Kind::List;
  std::string path_err =
      sshcore::ValidateSftpPath(job.remote_path, allow_empty_remote);
  if (path_err.empty() && job.kind == SftpJob::Kind::Rename) {
    path_err = sshcore::ValidateSftpPath(job.remote_path2, false);
  }
  if (path_err.empty() && (job.kind == SftpJob::Kind::Upload ||
                           job.kind == SftpJob::Kind::Download)) {
    path_err = sshcore::ValidateSftpPath(NarrowUtf8(job.local_path), false);
  }
  if (!path_err.empty()) {
    result.error = path_err;
    return result;
  }
  std::string error;
  if (!EnsureConn(job, &error)) {
    result.error = error;
    result.cancelled = cancel_current_.load();
    return result;
  }
  std::vector<std::string> lines;
  auto finish = [&](bool ok) {
    result.ok = ok;
    result.cancelled = cancel_current_.load() && !ok;
    if (!ok && result.error.empty()) result.error = error;
    return result;
  };
  const std::string fingerprint =
      sshcore::HostConnectionFingerprint(job.host);
  auto invalidate_dir = [&](const std::string& dir) {
    std::lock_guard<std::mutex> lk(cache_mu_);
    dir_cache_.Invalidate(job.host_id, fingerprint, dir);
  };
  switch (job.kind) {
    case SftpJob::Kind::List: {
      bool truncated = false;
      if (!RunCommands(job, sshcore::SftpListCommands(job.remote_path),
                       &lines, &error, &truncated)) {
        return finish(false);
      }
      // 输出总量封顶丢过行：列表不完整，明示截断（不静默当完整目录）。
      if (truncated) result.truncated = true;
      std::string cwd;
      for (const std::string& line : lines) {
        if (sshcore::ParseSftpPwdLine(line, &cwd)) result.cwd = cwd;
        sshcore::RemoteEntry entry;
        if (sshcore::ParseSftpLsLine(line, &entry)) {
          if (result.entries.size() >= 5000) {
            result.truncated = true;  // UI 明示只显示前 5000 条
            continue;
          }
          result.entries.push_back(std::move(entry));
        }
      }
      // cd 失败时 sftp 不退出、ls 在旧目录执行：
      // 软链目录（如 /var/run -> /run）或相对路径 cd 成功后 pwd 会返回解析
      // 后的真实路径，因此不能单靠字面路径不等就判失败；结合本批 stderr 报错
      // 以及 cwd 是否滞留在旧目录综合判定，既不误杀软链也不把旧目录当目标。
      std::string err_text = NewStderrSinceMark();
      const bool path_mismatch =
          !job.remote_path.empty() && !result.cwd.empty() &&
          sshcore::NormalizeRemotePath(result.cwd) !=
              sshcore::NormalizeRemotePath(job.remote_path);
      const bool stuck_on_old_cwd =
          conn_ && !conn_->last_cwd.empty() && !result.cwd.empty() &&
          sshcore::NormalizeRemotePath(result.cwd) ==
              sshcore::NormalizeRemotePath(conn_->last_cwd);
      // 仅在疑似 cd 失败（路径不匹配且停留在旧目录）而 stderr 尚未落位时
      // 短暂等待 err_reader 收敛，消除高负载下的 15ms 双管道竞态。
      if (path_mismatch && stuck_on_old_cwd && err_text.empty()) {
        for (int wait_i = 0; wait_i < 16 && err_text.empty(); ++wait_i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          err_text = NewStderrSinceMark();
        }
      }
      if (path_mismatch &&
          (StderrLooksLikeError(err_text) ||
           (stuck_on_old_cwd && !SummarizeStderr(err_text).empty()))) {
        const std::string err = SummarizeStderr(err_text);
        result.error =
            err.empty()
                ? ErrFmt("sftp_err_enter_dir", WidenUtf8(job.remote_path))
                : err;
        result.entries.clear();
        return finish(false);
      }
      if (conn_ && !result.cwd.empty()) {
        conn_->last_cwd = result.cwd;
      }
      if (result.cwd.empty()) {
        result.error = Err("sftp_err_list");
        return finish(false);
      }
      {
        // 按实际 cwd 入缓存：返回上级/重复进入零往返命中。
        sshcore::SftpDirCacheEntry entry;
        entry.cwd = result.cwd;
        entry.entries = result.entries;
        entry.truncated = result.truncated;
        entry.stored_ms = NowMs();
        std::lock_guard<std::mutex> lk(cache_mu_);
        dir_cache_.Put(sshcore::SftpDirCache::Key(job.host_id,
                                                  fingerprint,
                                                  result.cwd),
                       std::move(entry));
      }
      return finish(true);
    }
    case SftpJob::Kind::Mkdir:
    case SftpJob::Kind::Rename:
    case SftpJob::Kind::Remove: {
      // 成功判定不只靠 stderr 关键词：ls 父目录核对实际效果
      // （新建/改名后条目在、删除后条目不在），banner 噪声不
      // 误判、静默失败不误报成功。核对 ls 与操作命令同一批
      // 发送（sftp 顺序执行），一轮往返完成，不再单独一批。
      const std::string target = job.kind == SftpJob::Kind::Rename
                                     ? job.remote_path2
                                     : job.remote_path;
      const std::string parent = sshcore::RemoteParent(target);
      const std::string base = sshcore::RemoteBaseName(target);
      std::vector<std::string> cmds =
          job.kind == SftpJob::Kind::Mkdir
              ? sshcore::SftpMkdirCommands(job.remote_path)
              : job.kind == SftpJob::Kind::Rename
                    ? sshcore::SftpRenameCommands(job.remote_path,
                                                  job.remote_path2)
                    : sshcore::SftpRemoveCommands(job.remote_path,
                                                  job.is_dir);
      cmds.push_back("ls -la -- " + sshcore::SftpQuote(parent));
      bool ls_truncated = false;
      const bool ran =
          RunCommands(job, cmds, &lines, &error, &ls_truncated, true);
      // 无论成败远端状态都可能已变：父目录与目标子树缓存失效，
      // 页面随后的刷新列表拉到真实状态。
      invalidate_dir(parent);
      invalidate_dir(job.remote_path);
      if (job.kind == SftpJob::Kind::Rename) {
        // 跨目录重命名/移动时同步失效源父目录缓存。
        invalidate_dir(sshcore::RemoteParent(job.remote_path));
        invalidate_dir(job.remote_path2);
      }
      if (!ran) return finish(false);
      const std::string err_text = NewStderrSinceMark();
      bool present = false;
      const bool verified = true;  // 核对 ls 已随批执行
      for (const std::string& line : lines) {
        sshcore::RemoteEntry entry;
        if (sshcore::ParseSftpLsLine(line, &entry) &&
            entry.name == base &&
            (job.kind != SftpJob::Kind::Mkdir || entry.is_dir)) {
          present = true;
          break;
        }
      }
      const bool want_present = job.kind != SftpJob::Kind::Remove;
      // rename 目标预先存在或 mkdir 目标为同名普通文件/无权限时 stderr
      // 报错优先，绝不误报成功。
      if ((job.kind == SftpJob::Kind::Rename ||
           job.kind == SftpJob::Kind::Mkdir) &&
          StderrLooksLikeError(err_text)) {
        result.error = SummarizeStderr(err_text);
        return finish(false);
      }
      if (ls_truncated && !present) {
        // 核对输出被总量封顶截断且目标条目未在保留行里：无论新建/改名
        // 还是删除都无法证实最终状态（Remove 时不得误把未见条目当删除成功）；
        // 若 stderr 有明确报错则优先展示真实错误。
        result.error = StderrLooksLikeError(err_text)
                           ? SummarizeStderr(err_text)
                           : "远端操作结果未能核对（输出被截断），请刷新列表确认";  // i18n-exempt: sftp status, no Tr key in this round
        return finish(false);
      }
      if (verified && present == want_present) return finish(true);
      if (verified && present != want_present) {
        result.error = SummarizeStderr(err_text);
        if (result.error.empty()) {
          result.error = "远端操作未生效，请刷新后重试";  // i18n-exempt: sftp status, no Tr key in this round
        }
        return finish(false);
      }
      // 核对本身失败（断线等）：退回 stderr 判定并明示未核对。
      if (StderrLooksLikeError(err_text)) {
        result.error = SummarizeStderr(err_text);
        return finish(false);
      }
      result.error = "远端操作结果未能核对，请刷新列表确认";  // i18n-exempt: sftp status, no Tr key in this round
      return finish(false);
    }
    case SftpJob::Kind::Upload: {
      bool resume = job.resume;
      const std::wstring marker_path = job.local_path + L".desktidy-part";
      const std::string local_mtime =
          std::to_string(LocalFileMtime(job.local_path));
      if (resume) {
        // reput 前比对续传元数据（远端路径/大小/本机 mtime）+
        // 远端部分大小，任一对不上不拼混合文件。
        std::string meta_text;
        sshcore::ResumeMeta meta;
        bool meta_ok = ReadTextFile(marker_path, &meta_text) &&
                       sshcore::ParseResumeMeta(meta_text, &meta) &&
                       meta.remote_path == job.remote_path &&
                       meta.total_size == job.total_size &&
                       meta.remote_mtime == local_mtime;
        long long remote_size = -1;
        if (meta_ok) {
          std::vector<std::string> check;
          std::string check_err;
          if (RunCommands(job,
                          {"ls -l -- " + sshcore::SftpQuote(job.remote_path)},
                          &check, &check_err)) {
            for (const std::string& line : check) {
              sshcore::RemoteEntry entry;
              if (sshcore::ParseSftpLsLine(line, &entry)) {
                remote_size = entry.size;
                break;
              }
            }
          }
          meta_ok = remote_size > 0 && remote_size < job.total_size;
        }
        if (!meta_ok) {
          if (!job.overwrite_confirmed) {
            result.error =
                "远端部分文件与本机文件对不上，已取消断点续传；"  // i18n-exempt: sftp status, no Tr key in this round
                "确认覆盖后将整文件重新上传";  // i18n-exempt: sftp status
            return finish(false);
          }
          resume = false;  // 已确认覆盖：整文件 put
        }
      }
      // 写续传标记（失败/取消后凭它 reput；成功删除）。
      WriteTextFile(marker_path,
                    sshcore::SerializeResumeMeta(sshcore::ResumeMeta{
                        job.remote_path, job.total_size, local_mtime}));
      std::vector<std::string> cmds = sshcore::SftpUploadCommands(
          NarrowUtf8(job.local_path), job.remote_path, resume);
      // 大小校验 ls -l 与 put 同一批顺序执行（防静默截断），
      // 不再单独一批往返。校验失败必须明示，不吞成成功。
      if (job.total_size > 0) {
        cmds.push_back("ls -l -- " + sshcore::SftpQuote(job.remote_path));
      }
      bool ls_truncated = false;
      const bool ran =
          RunCommands(job, cmds, &lines, &error, &ls_truncated, true);
      // 上传（哪怕部分）改变了远端目录：缓存失效。
      invalidate_dir(sshcore::RemoteParent(job.remote_path));
      if (!ran) return finish(false);
      const std::string err_text = NewStderrSinceMark();
      if (job.total_size > 0) {
        bool found = false;
        long long remote_size = -1;
        for (const std::string& line : lines) {
          sshcore::RemoteEntry entry;
          if (sshcore::ParseSftpLsLine(line, &entry)) {
            found = true;
            remote_size = entry.size;
            break;
          }
        }
        if (found && remote_size == job.total_size &&
            !StderrLooksLikeError(err_text)) {
          DeleteFileW(LongPathForWin32(marker_path).c_str());
          return finish(true);
        }
        if (StderrLooksLikeError(err_text)) {
          result.error = SummarizeStderr(err_text) +
                         Err("sftp_err_upload_partial");
          return finish(false);
        }
        if (!found && ls_truncated) {
          // 校验输出被截断：无法断定远端大小，不谎报“已上传/校验失败”。
          result.error =
              "上传结果未能核对（输出被截断），请刷新列表确认";  // i18n-exempt: sftp status, no Tr key in this round
          return finish(false);
        }
        if (!found) {
          result.error =
              "文件已上传，但远端大小校验失败，请刷新列表确认";  // i18n-exempt: sftp status, no Tr key in this round
          return finish(false);
        }
        result.error = ErrFmt("sftp_err_upload_size",
                              std::to_wstring(remote_size),
                              std::to_wstring(job.total_size));
        return finish(false);
      }
      if (StderrLooksLikeError(err_text)) {
        result.error = SummarizeStderr(err_text) +
                       Err("sftp_err_upload_partial");
        return finish(false);
      }
      DeleteFileW(LongPathForWin32(marker_path).c_str());
      return finish(true);
    }
    case SftpJob::Kind::Download: {
      // 纵深防御：落盘名必须是已净化的单段名（调用方净化 +
      // canonicalize 在目标目录内），含分隔符/非法字符/保留名
      // 直接拒绝，绝不穿越覆盖。
      const size_t slash = job.local_path.find_last_of(L"\\/");
      const std::wstring base_w = slash == std::wstring::npos
                                      ? job.local_path
                                      : job.local_path.substr(slash + 1);
      if (base_w.empty() ||
          sshcore::SanitizeLocalFileName(NarrowUtf8(base_w)) !=
              NarrowUtf8(base_w)) {
        result.error = "本机落盘文件名不合法，已拒绝下载";  // i18n-exempt: sftp status, no Tr key in this round
        return finish(false);
      }
      const std::wstring part_path = job.local_path + L".part";
      const std::wstring meta_path = part_path + L".meta";
      bool resume = job.resume;
      const long long part_size = LocalFileSize(part_path);
      if (resume) {
        std::string meta_text;
        sshcore::ResumeMeta meta;
        const bool meta_ok =
            ReadTextFile(meta_path, &meta_text) &&
            sshcore::ParseResumeMeta(meta_text, &meta) &&
            sshcore::ResumeMetaMatches(meta, job.remote_path,
                                       job.total_size, job.remote_mtime,
                                       part_size);
        if (!meta_ok) {
          if (!job.overwrite_confirmed) {
            result.error =
                "本机 .part 部分文件与远端文件对不上，已取消断点"  // i18n-exempt: sftp status, no Tr key in this round
                "续传；确认覆盖后将整文件重新下载";  // i18n-exempt: sftp status
            return finish(false);
          }
          resume = false;
          DeleteFileW(LongPathForWin32(part_path).c_str());
          DeleteFileW(LongPathForWin32(meta_path).c_str());
        }
      }
      if (!resume) {
        // 全新下载：先删旧 .part 再写 meta。顺序反了的话，
        // 写 meta 后进程被杀会留下「新 meta + 旧 .part」，
        // 下次续传比对通过却拼出混合文件。
        DeleteFileW(LongPathForWin32(part_path).c_str());
        DeleteFileW(LongPathForWin32(meta_path).c_str());
      }
      WriteTextFile(meta_path,
                    sshcore::SerializeResumeMeta(sshcore::ResumeMeta{
                        job.remote_path, job.total_size,
                        job.remote_mtime}));
      const std::vector<std::string> cmds = sshcore::SftpDownloadCommands(
          job.remote_path, NarrowUtf8(part_path), resume);
      if (!RunCommands(job, cmds, &lines, &error, nullptr, true)) {
        return finish(false);
      }
      const std::string err_text = NewStderrSinceMark();
      if (StderrLooksLikeError(err_text)) {
        result.error = SummarizeStderr(err_text) +
                       Err("sftp_err_download_partial");
        return finish(false);
      }
      const long long got = LocalFileSize(part_path);
      if (got < 0) {
        result.error = Err("sftp_err_no_local");
        return finish(false);
      }
      // total_size=0 = 大小未知（链接目标等，ls 大小是链接路径
      // 长度）：不按大小误判，落盘文件存在即成功。
      if (job.total_size > 0 && got != job.total_size) {
        result.error = ErrFmt("sftp_err_download_size",
                              std::to_wstring(got),
                              std::to_wstring(job.total_size));
        return finish(false);
      }
      // .part 改名落位（覆盖同名由 UI 先按最终路径确认）。
      const std::wstring lp_part = LongPathForWin32(part_path);
      const std::wstring lp_local = LongPathForWin32(job.local_path);
      if (!MoveFileExW(lp_part.c_str(), lp_local.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        result.error = ErrFmt("sftp_err_rename_part",
                              std::to_wstring(GetLastError()), part_path);
        return finish(false);
      }
      DeleteFileW(LongPathForWin32(meta_path).c_str());
      return finish(true);
    }
  }
  return finish(false);
}
