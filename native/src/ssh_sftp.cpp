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
      "not found", "Couldn't", "Can't ", "failed", "Failure",
      "Connection closed", "not a directory", "Is a directory",
      "File exists", "Operation unsupported", "Read-only",
      "No space", "quota", "Invalid", "denied", "refused",
      "timed out", "Could not resolve", "Host key verification failed",
      "REMOTE HOST IDENTIFICATION", "No route", "Network is unreachable",
      "Directory not empty", "not empty", "Error", "error",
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

long long LocalFileSize(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
    return -1;
  }
  return (static_cast<long long>(data.nFileSizeHigh) << 32) |
         data.nFileSizeLow;
}

// 环境块：继承当前环境 + SSH_ASKPASS 指向 deskTerm 自身
// （--askpass 弹窗，见 deskterm_main.cpp）。REQUIRE=force 需
// OpenSSH 8.4+；旧版靠 DISPLAY 触发 askpass，一并设置。
std::wstring BuildEnvBlock() {
  std::wstring self(MAX_PATH, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, self.data(),
                                     static_cast<DWORD>(self.size()));
  self.resize(n);
  std::wstring block;
  if (LPWCH env = GetEnvironmentStringsW()) {
    for (const wchar_t* p = env; *p;) {
      const std::wstring entry(p);
      const size_t eq = entry.find(L'=');
      const std::wstring key =
          eq == std::wstring::npos ? entry : entry.substr(0, eq);
      if (_wcsicmp(key.c_str(), L"SSH_ASKPASS") != 0 &&
          _wcsicmp(key.c_str(), L"SSH_ASKPASS_REQUIRE") != 0 &&
          _wcsicmp(key.c_str(), L"DISPLAY") != 0 &&
          _wcsicmp(key.c_str(), L"TERM") != 0) {
        block += entry;
        block += L'\0';
      }
      p += entry.size() + 1;
    }
    FreeEnvironmentStringsW(env);
  }
  block += L"SSH_ASKPASS=" + self;
  block += L'\0';
  block += L"SSH_ASKPASS_REQUIRE=force";
  block += L'\0';
  block += L"DISPLAY=desktidy";
  block += L'\0';
  block += L"TERM=dumb";
  block += L'\0';
  block += L'\0';
  return block;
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
  {
    std::lock_guard<std::mutex> lk(mu_);
    queue_.push_back(std::move(job));
  }
  cv_.notify_one();
}

bool SftpManager::Busy() {
  std::lock_guard<std::mutex> lk(mu_);
  return busy_ || !queue_.empty();
}

void SftpManager::CancelAll() {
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
  if (void* process = conn_process_.load()) {
    TerminateProcess(static_cast<HANDLE>(process), 1);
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
    }
    cancel_current_.store(false);
    SftpResult result = Execute(job);
    {
      std::lock_guard<std::mutex> lk(mu_);
      busy_ = false;
    }
    if (on_done_) on_done_(std::move(result));
  }
  CloseConn();
}

void SftpManager::CloseConn() {
  conn_process_.store(nullptr);
  if (!conn_) return;
  conn_->dead.store(true);
  if (conn_->stdin_write) {
    CloseHandle(static_cast<HANDLE>(conn_->stdin_write));
    conn_->stdin_write = nullptr;
  }
  if (conn_->process) {
    TerminateProcess(static_cast<HANDLE>(conn_->process), 1);
    WaitForSingleObject(static_cast<HANDLE>(conn_->process), 3000);
  }
  if (conn_->out_reader.joinable()) conn_->out_reader.join();
  if (conn_->err_reader.joinable()) conn_->err_reader.join();
  if (conn_->process) CloseHandle(static_cast<HANDLE>(conn_->process));
  if (conn_->job_object) CloseHandle(static_cast<HANDLE>(conn_->job_object));
  conn_.reset();
}

bool SftpManager::EnsureConn(const SftpJob& job, std::string* error) {
  if (conn_ && conn_->host_id == job.host_id && !conn_->dead.load()) {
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
  if (!CreatePipe(&in_read, &in_write, &sa, 0) ||
      !CreatePipe(&out_read, &out_write, &sa, 0) ||
      !CreatePipe(&err_read, &err_write, &sa, 0)) {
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
  std::wstring env = BuildEnvBlock();
  std::vector<wchar_t> cmd(cmdline.begin(), cmdline.end());
  cmd.push_back(L'\0');
  const BOOL created = CreateProcessW(
      sftp_exe_.c_str(), cmd.data(), nullptr, nullptr, TRUE,
      CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(), nullptr,
      &si, &pi);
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
  conn->process = pi.hProcess;
  conn->stdin_write = in_write;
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
          raw->out_lines.push_back(std::move(line));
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
    }
    CloseHandle(err_read);
  });
  conn_process_.store(conn->process);
  conn_ = std::move(conn);
  LogLineA("[sftp] connected process started host_id=%s",
           job.host_id.c_str());
  return true;
}

std::string SftpManager::NewStderrSinceMark() {
  if (!conn_) return {};
  std::lock_guard<std::mutex> lk(conn_->mu);
  if (conn_->err_mark > conn_->err_tail.size()) return conn_->err_tail;
  return conn_->err_tail.substr(conn_->err_mark);
}

bool SftpManager::RunCommands(const SftpJob& job,
                              const std::vector<std::string>& commands,
                              std::vector<std::string>* out_lines,
                              std::string* error) {
  out_lines->clear();
  {
    std::lock_guard<std::mutex> lk(conn_->mu);
    conn_->err_mark = conn_->err_tail.size();
    conn_->out_lines.clear();  // 上一轮残留（不应有）丢弃防串话
  }
  std::string payload;
  for (const std::string& c : commands) payload += c + "\n";
  payload += "version\n";
  DWORD written = 0;
  if (!WriteFile(static_cast<HANDLE>(conn_->stdin_write), payload.data(),
                 static_cast<DWORD>(payload.size()), &written, nullptr) ||
      written != payload.size()) {
    *error = Err("sftp_err_write");
    conn_->dead.store(true);
    return false;
  }
  const bool transfer = job.kind == SftpJob::Kind::Upload ||
                        job.kind == SftpJob::Kind::Download;
  // 首次连接含密码/指纹弹窗输入时间，放宽到 5 分钟；已认证的
  // 普通操作 60s；传输不限时（下载另有停滞检测）。
  const long long timeout_ms =
      transfer ? 0 : (conn_->authed ? 60000 : 300000);
  const long long started = NowMs();
  long long last_progress = 0;
  long long last_part_size = -1;
  long long last_growth = started;
  const std::wstring part_path =
      job.kind == SftpJob::Kind::Download ? job.local_path + L".part"
                                          : std::wstring();
  for (;;) {
    std::unique_lock<std::mutex> lk(conn_->mu);
    const bool ready = conn_->cv.wait_for(
        lk, std::chrono::milliseconds(250), [this] {
          if (conn_->dead.load() || cancel_current_.load()) return true;
          for (const std::string& line : conn_->out_lines) {
            if (sshcore::IsSftpVersionMarker(line)) return true;
          }
          return false;
        });
    // 取出标记前的全部行。
    bool marker = false;
    while (!conn_->out_lines.empty()) {
      std::string line = std::move(conn_->out_lines.front());
      conn_->out_lines.pop_front();
      if (sshcore::IsSftpVersionMarker(line)) {
        marker = true;
        break;
      }
      out_lines->push_back(std::move(line));
    }
    lk.unlock();
    if (marker) {
      conn_->authed = true;
      return true;
    }
    if (cancel_current_.load()) {
      *error = Err("sftp_err_cancelled");
      return false;
    }
    if (conn_->dead.load()) {
      // 等 stderr 尾巴落盘再摘要。
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      const std::string err = SummarizeStderr(NewStderrSinceMark());
      *error = err.empty() ? Err("sftp_err_disconnected") : err;
      return false;
    }
    const long long now = NowMs();
    if (timeout_ms > 0 && now - started > timeout_ms) {
      *error = Err("sftp_err_timeout");
      CancelAll();  // 杀进程防半死连接被复用
      return false;
    }
    if (transfer && on_progress_ && now - last_progress >= 250) {
      last_progress = now;
      SftpProgress p;
      p.id = job.id;
      p.total_bytes = job.total_size;
      p.elapsed_ms = now - started;
      if (job.kind == SftpJob::Kind::Download) {
        const long long size = LocalFileSize(part_path);
        p.done_bytes = size < 0 ? 0 : size;
        if (size != last_part_size) {
          last_part_size = size;
          last_growth = now;
        } else if (size >= 0 && now - last_growth > 120000) {
          // 下载 2 分钟无增长判停滞：断开并保留 .part 续传。
          *error = Err("sftp_err_stalled");
          CancelAll();
          return false;
        }
      }
      on_progress_(p);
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
  switch (job.kind) {
    case SftpJob::Kind::List: {
      if (!RunCommands(job, sshcore::SftpListCommands(job.remote_path),
                       &lines, &error)) {
        return finish(false);
      }
      std::string cwd;
      for (const std::string& line : lines) {
        if (sshcore::ParseSftpPwdLine(line, &cwd)) result.cwd = cwd;
        sshcore::RemoteEntry entry;
        if (sshcore::ParseSftpLsLine(line, &entry)) {
          result.entries.push_back(std::move(entry));
        }
      }
      // cd 失败时 sftp 不退出、ls 在旧目录执行：cwd 与目标不符
      // 必须报错，绝不把旧目录当目标目录展示（防误删/误传）。
      if (!job.remote_path.empty() && !result.cwd.empty() &&
          sshcore::NormalizeRemotePath(result.cwd) !=
              sshcore::NormalizeRemotePath(job.remote_path)) {
        const std::string err = SummarizeStderr(NewStderrSinceMark());
        result.error =
            err.empty()
                ? ErrFmt("sftp_err_enter_dir", WidenUtf8(job.remote_path))
                : err;
        result.entries.clear();
        return finish(false);
      }
      if (result.cwd.empty()) {
        result.error = Err("sftp_err_list");
        return finish(false);
      }
      return finish(true);
    }
    case SftpJob::Kind::Mkdir:
    case SftpJob::Kind::Rename:
    case SftpJob::Kind::Remove: {
      const std::vector<std::string> cmds =
          job.kind == SftpJob::Kind::Mkdir
              ? sshcore::SftpMkdirCommands(job.remote_path)
              : job.kind == SftpJob::Kind::Rename
                    ? sshcore::SftpRenameCommands(job.remote_path,
                                                  job.remote_path2)
                    : sshcore::SftpRemoveCommands(job.remote_path,
                                                  job.is_dir);
      if (!RunCommands(job, cmds, &lines, &error)) return finish(false);
      const std::string err_text = NewStderrSinceMark();
      if (StderrLooksLikeError(err_text)) {
        result.error = SummarizeStderr(err_text);
        return finish(false);
      }
      return finish(true);
    }
    case SftpJob::Kind::Upload: {
      const std::vector<std::string> cmds = sshcore::SftpUploadCommands(
          NarrowUtf8(job.local_path), job.remote_path, job.resume);
      if (!RunCommands(job, cmds, &lines, &error)) return finish(false);
      const std::string err_text = NewStderrSinceMark();
      if (StderrLooksLikeError(err_text)) {
        result.error = SummarizeStderr(err_text) +
                       Err("sftp_err_upload_partial");
        return finish(false);
      }
      // 大小校验：ls -l 远端文件比对（防静默截断）。
      if (job.total_size > 0) {
        std::vector<std::string> check;
        std::string check_err;
        if (RunCommands(job,
                        {"ls -l " + sshcore::SftpQuote(job.remote_path)},
                        &check, &check_err)) {
          for (const std::string& line : check) {
            sshcore::RemoteEntry entry;
            // ls -l <path> 的名称段是完整路径，解析器照常取 size。
            if (sshcore::ParseSftpLsLine(line, &entry)) {
              if (entry.size != job.total_size) {
                result.error = ErrFmt("sftp_err_upload_size",
                                      std::to_wstring(entry.size),
                                      std::to_wstring(job.total_size));
                return finish(false);
              }
              break;
            }
          }
        }
      }
      return finish(true);
    }
    case SftpJob::Kind::Download: {
      const std::wstring part_path = job.local_path + L".part";
      const std::vector<std::string> cmds = sshcore::SftpDownloadCommands(
          job.remote_path, NarrowUtf8(part_path), job.resume);
      if (!RunCommands(job, cmds, &lines, &error)) return finish(false);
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
      if (job.total_size > 0 && got != job.total_size) {
        result.error = ErrFmt("sftp_err_download_size",
                              std::to_wstring(got),
                              std::to_wstring(job.total_size));
        return finish(false);
      }
      // .part 改名落位（覆盖同名由 UI 先确认）。
      if (!MoveFileExW(part_path.c_str(), job.local_path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        result.error = ErrFmt("sftp_err_rename_part",
                              std::to_wstring(GetLastError()), part_path);
        return finish(false);
      }
      return finish(true);
    }
  }
  return finish(false);
}
