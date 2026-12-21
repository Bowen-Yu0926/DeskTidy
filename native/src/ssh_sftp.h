#pragma once

// deskTerm SFTP 文件面板的进程管理层：系统 OpenSSH sftp.exe 常驻
// 子进程（stdin 命令管道 + `version` 输出行分帧），认证口径与
// ssh 会话一致（ssh_core::BuildSftpArgs），密码/指纹确认经
// SSH_ASKPASS 回到 deskTerm 自身弹窗输入——不存储、不进日志。
// 同一时刻只保持一条连接（切换主机先断旧连），任务串行队列。
// 传输进度：下载按本机 .part 文件增长实测；上传 sftp 管道模式
// 无进度输出，只报已用时（不确定进度），取消/断线保留 .part /
// 远端部分文件供 reget/reput 续传。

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
  long long total_size = 0;    // 已知总字节（0=未知），进度/校验用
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
  std::vector<sshcore::RemoteEntry> entries;  // List 结果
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
  void Shutdown();

 private:
  struct Conn {
    std::string host_id;
    void* process = nullptr;    // HANDLE
    void* job_object = nullptr; // HANDLE，防孤儿
    void* stdin_write = nullptr;
    std::thread out_reader;
    std::thread err_reader;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> out_lines;
    std::string err_tail;       // 最近 stderr（封顶），错误摘要用
    size_t err_mark = 0;        // 任务开始时 err_tail 长度水位
    std::atomic<bool> dead{false};
    bool authed = false;        // 已成功完成过一轮命令（认证已过）
  };

  void WorkerLoop();
  bool EnsureConn(const SftpJob& job, std::string* error);
  void CloseConn();
  // 发送一组命令 + version 标记，等待标记行；收集标记前的
  // stdout 行。超时/进程退出/取消返回 false 并填 error。
  bool RunCommands(const SftpJob& job,
                   const std::vector<std::string>& commands,
                   std::vector<std::string>* out_lines, std::string* error);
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
  // 当前 sftp 进程句柄镜像：CancelAll（UI 线程）只读此原子量，
  // 不触碰工作线程独占的 conn_，避免 unique_ptr reset 竞态 UAF。
  std::atomic<void*> conn_process_{nullptr};
  std::unique_ptr<Conn> conn_;  // 仅工作线程访问
};
