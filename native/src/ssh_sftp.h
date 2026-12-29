#pragma once

// deskTerm SFTP 文件面板的进程管理层：系统 OpenSSH sftp.exe 常驻
// 子进程（stdin 命令管道 + `version` 标记计数分帧 + 填充行刷
// stdout 全缓冲，见 ssh_core::BuildSftpBatchPayload），认证口径与
// ssh 会话一致（ssh_core::BuildSftpArgs），密码/指纹确认经
// SSH_ASKPASS 回到 deskTerm 自身弹窗输入——不存储、不进日志。
// 同一时刻只保持一条连接（切换主机先断旧连），任务串行队列。
// 传输进度：下载按本机 .part 文件增长实测；上传 sftp 管道模式
// 无进度输出，只报已用时（不确定进度），取消/断线保留 .part /
// 远端部分文件供 reget/reput 续传。

#include "ssh_askpass_pipe.h"
#include "ssh_core.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct SftpJob {
  enum class Kind { List, Mkdir, Rename, Remove, Upload, Download };
  Kind kind = Kind::List;
  int id = 0;
  std::string host_id;
  sshcore::SshHost host;       // 入队时快照（主机被改/删不影响在途任务）
  std::string remote_path;     // List: 目录(空=home)；其余: 目标路径
  std::string remote_path2;    // Rename: 新路径
  std::wstring local_path;     // Upload: 本机文件；Download: 本机目标文件
  bool is_dir = false;         // Remove: 目录走 rmdir（仅空目录）
  bool resume = false;         // Upload/Download: reput/reget
  long long total_size = 0;    // 已知总字节（0=未知，链接下载），进度/校验用
  std::string remote_mtime;    // Download: 远端 ls mtime 文本，续传比对
  // 用户已确认覆盖同名目标：续传元数据对不上时整文件 put/get，
  // 未确认则拒绝续传拼接并明示，不静默拼混合文件。
  bool overwrite_confirmed = false;
  bool force_refresh = false;  // List: 绕过目录缓存强制拉取（刷新按钮）
  long long generation = 0;    // 入队时取消世代（内部，见 CancelAll）
};

struct SftpResult {
  SftpJob::Kind kind = SftpJob::Kind::List;
  int id = 0;
  std::string host_id;
  bool ok = false;
  bool cancelled = false;
  std::string error;           // 用户可读错误（stderr 尾部摘要）
  std::string cwd;             // List: 远端实际工作目录
  std::string remote_path;
  std::wstring local_path;
  std::vector<sshcore::RemoteEntry> entries;  // List 结果（封顶 5000）
  bool truncated = false;  // List 条目超封顶被截断，UI 明示
};

struct SftpProgress {
  int id = 0;
  long long done_bytes = -1;   // -1 = 不确定（上传）
  long long total_bytes = 0;
  long long elapsed_ms = 0;
};

class SftpManager {
 public:
  using DoneFn = std::function<void(SftpResult)>;
  using ProgressFn = std::function<void(SftpProgress)>;

  SftpManager() = default;
  ~SftpManager();
  SftpManager(const SftpManager&) = delete;
  SftpManager& operator=(const SftpManager&) = delete;

  // sftp_exe 为已解析的 sftp.exe 完整路径；回调在工作线程触发，
  // 调用方负责转投 UI 线程。
  void Start(std::wstring sftp_exe, DoneFn on_done, ProgressFn on_progress);
  void Enqueue(SftpJob job);
  // 取消当前任务（杀 sftp 进程，连接失效，下个任务重连）；
  // 排队任务一并以 cancelled 回报。
  void CancelAll();
  bool Busy();
  // 该主机是否有排队/执行中任务（主机配置变更时调用方据此
  // CancelAll 并明示，防排队任务按旧指纹操作旧服务器）。
  bool HasPendingForHost(const std::string& host_id);
  void Shutdown();

 private:
  struct Conn {
    std::string host_id;
    // 连接指纹（host/port/user/auth/identity/jump）：主机改址后
    // 指纹不一致必须断旧连，绝不继续操作旧服务器。
    std::string fingerprint;
    void* process = nullptr;    // HANDLE
    void* job_object = nullptr; // HANDLE，防孤儿
    void* stdin_write = nullptr;
    std::unique_ptr<AskpassSecretPipe> askpass_pipe;
    std::thread out_reader;
    std::thread err_reader;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> out_lines;  // 非标记行（标记只计数）
    size_t out_bytes = 0;       // out_lines 当前排队字节
    size_t batch_lines = 0;     // 本批累计输出行数（防搬移绕过 20000 行封顶）
    size_t batch_bytes = 0;     // 本批累计输出字节（防搬移绕过 8 MiB 封顶）
    sshcore::SftpMarkerTracker markers;  // version 标记计数分帧
    bool out_overflow = false;  // 输出超总量封顶，任务报错断连
    std::string err_tail;       // 最近 stderr（封顶 16KB），断线兜底用
    std::string batch_err;      // 本批独立 stderr（每批清零，避免 16KB 滑动后失明）
    std::string last_cwd;       // 上一轮成功目录，辅助区分软链切换与 cd 失败
    std::atomic<bool> dead{false};
    bool authed = false;        // 已成功完成过一轮命令（认证已过）
  };

  void WorkerLoop();
  bool EnsureConn(const SftpJob& job, std::string* error);
  void AbortCurrentConn();
  void CloseConn();
  // 发送一组命令 + version 标记，等待标记行；收集标记前的
  // stdout 行。超时/进程退出/取消返回 false 并填 error。
  // out_truncated（可空）：本批 stdout 命中输出总量封顶，out_lines
  // 已被截断（标记仍完整到达时也会置位，调用方须明示不完整）。
  // is_transfer：仅主上传/下载批传 true；首次握手探测、目录操作及
  // 续传前的 ls 大小查询一律传 false，避免错误禁用填充或误发传输进度。
  bool RunCommands(const SftpJob& job,
                   const std::vector<std::string>& commands,
                   std::vector<std::string>* out_lines, std::string* error,
                   bool* out_truncated = nullptr, bool is_transfer = false);
  SftpResult Execute(const SftpJob& job);
  std::string NewStderrSinceMark();

  std::wstring sftp_exe_;
  DoneFn on_done_;
  ProgressFn on_progress_;
  std::thread worker_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<SftpJob> queue_;
  bool stop_ = false;
  bool busy_ = false;
  std::atomic<bool> cancel_current_{false};
  // 取消世代：CancelAll 递增，取消前入队的任务（世代旧）即使
  // 已被工作线程取出也不执行；取消后新入队任务世代新、不受影响。
  std::atomic<long long> cancel_generation_{0};
  // 进程/Job 句柄由 conn_handle_mu_ 保护，避免 CancelAll（UI 线程）与
  // CloseConn（工作线程）之间的句柄关闭后使用（TOCTOU）竞态。
  std::mutex conn_handle_mu_;
  void* active_process_ = nullptr;  // HANDLE（不拥有）
  void* active_job_ = nullptr;      // HANDLE（不拥有）
  std::string current_host_id_;  // mu_ 保护，执行中任务主机
  bool current_is_mutating_ = false;  // mu_ 保护，执行中任务是否为写/变更操作
  std::unique_ptr<Conn> conn_;  // 仅工作线程访问
  // 目录列表缓存：Enqueue（调用方线程）命中即回调不入队，
  // 工作线程写入/失效，故独立互斥。变更操作失效相关目录。
  std::mutex cache_mu_;
  sshcore::SftpDirCache dir_cache_;
};
