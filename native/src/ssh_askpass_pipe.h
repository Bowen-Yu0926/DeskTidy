#pragma once

// 单次消费的本机 Named Pipe，用于把主机已保存密码安全传递给
// OpenSSH 拉起的 deskTerm SSH_ASKPASS 子进程：
// - 密码绝不通过命令行参数或环境变量传递；
// - 管道仅限本机（PIPE_REJECT_REMOTE_CLIENTS）、仅当前用户 DACL、
//   nMaxInstances = 1；
// - 只服务一次连接：送出密码后立即关闭管道并 SecureZeroMemory 清零，
//   若密码错误 OpenSSH 第二次重试时管道已关闭，askpass 自动降级为
//   手工弹窗，避免错误密码循环锁定服务器账号。

#include <Windows.h>
#include <bcrypt.h>
#include <sddl.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

class AskpassSecretPipe {
 public:
  AskpassSecretPipe() = default;
  ~AskpassSecretPipe() { Stop(); }
  AskpassSecretPipe(const AskpassSecretPipe&) = delete;
  AskpassSecretPipe& operator=(const AskpassSecretPipe&) = delete;

  // 启动单次消费管道并返回管道完整路径；失败返回空串。
  std::wstring Start(const std::string& secret_utf8) {
    Stop();
    if (secret_utf8.empty() || secret_utf8.size() > 512) return {};

    unsigned char rnd[16] = {};
    if (BCryptGenRandom(nullptr, rnd, sizeof(rnd),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
      return {};
    }
    wchar_t hex[33] = {};
    for (int i = 0; i < 16; ++i) {
      swprintf_s(hex + i * 2, 3, L"%02x", rnd[i]);
    }
    std::wstring name = std::wstring(L"\\\\.\\pipe\\desktidy_ap_") + hex;

    // 仅允许当前登录用户的真实 SID 访问，拒绝其他本地用户和远程客户端。
    // 注意：不能用 SDDL 的 OW（Owner Rights），CreateFileW 连管道时会触发 ACCESS_DENIED。
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR sd = nullptr;
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
      DWORD need = 0;
      GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
      if (need > 0) {
        std::vector<BYTE> buf(need);
        if (GetTokenInformation(tok, TokenUser, buf.data(), need, &need)) {
          auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
          LPWSTR sid_str = nullptr;
          if (ConvertSidToStringSidW(tu->User.Sid, &sid_str) && sid_str) {
            const std::wstring sddl =
                std::wstring(L"D:(A;;GA;;;") + sid_str + L")";
            LocalFree(sid_str);
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
              sa.lpSecurityDescriptor = sd;
            }
          }
        }
      }
      CloseHandle(tok);
    }
    // Fail-closed：无法构造仅当前用户可访问的 DACL 时拒绝建管，
    // 绝不降级使用系统默认安全描述符暴露明文 SSH 凭据。
    if (!sd) return {};
    // 使用 PIPE_ACCESS_DUPLEX 以便写完密码后通过可取消的重叠 ReadFile
    // 等待客户端读毕关闭句柄（避免同步阻塞且不可取消的 FlushFileBuffers 死锁）。
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
            FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 1024, 64,
        0, &sa);
    LocalFree(sd);
    if (pipe == INVALID_HANDLE_VALUE) return {};

    HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_ev) {
      CloseHandle(pipe);
      return {};
    }

    pipe_ = pipe;
    stop_event_ = stop_ev;
    pipe_name_ = name;
    std::string secret_copy = secret_utf8;
    worker_ = std::thread(
        [pipe, stop_ev, secret = std::move(secret_copy)]() mutable {
          OVERLAPPED ov{};
          ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
          if (ov.hEvent) {
            bool connected = false;
            if (ConnectNamedPipe(pipe, &ov)) {
              connected = true;
            } else {
              const DWORD err = GetLastError();
              if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
              } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {ov.hEvent, stop_ev};
                // 最多等待 60 秒完成首次认证握手，超时自动回收清零。
                const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 60000);
                if (w == WAIT_OBJECT_0) {
                  DWORD dummy = 0;
                  connected =
                      GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
                } else {
                  CancelIoEx(pipe, &ov);
                  DWORD dummy = 0;
                  // 必须同步等待内核完成取消后再关闭事件与退栈销毁 ov。
                  GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                }
              }
            }
            if (connected && !secret.empty()) {
              bool write_ok = false;
              OVERLAPPED wov{};
              wov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
              if (wov.hEvent) {
                DWORD written = 0;
                if (WriteFile(pipe, secret.data(),
                              static_cast<DWORD>(secret.size()), &written,
                              &wov)) {
                  write_ok = true;
                } else if (GetLastError() == ERROR_IO_PENDING) {
                  if (WaitForSingleObject(wov.hEvent, 3000) == WAIT_OBJECT_0) {
                    write_ok =
                        GetOverlappedResult(pipe, &wov, &written, FALSE) !=
                        FALSE;
                  } else {
                    CancelIoEx(pipe, &wov);
                    // 必须等待内核彻底放弃对 wov 与 secret 缓冲区的引用。
                    GetOverlappedResult(pipe, &wov, &written, TRUE);
                  }
                }
                CloseHandle(wov.hEvent);
              }
              if (write_ok) {
                // 等待客户端读完关闭句柄（ReadFile 立即返回 BROKEN_PIPE），
                // 响应 stop_ev 且最多等 3s，彻底消除 FlushFileBuffers 永久死锁。
                OVERLAPPED rov{};
                rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (rov.hEvent) {
                  char eof_byte = 0;
                  DWORD got = 0;
                  if (!ReadFile(pipe, &eof_byte, 1, &got, &rov) &&
                      GetLastError() == ERROR_IO_PENDING) {
                    HANDLE rwaits[2] = {rov.hEvent, stop_ev};
                    const DWORD rw =
                        WaitForMultipleObjects(2, rwaits, FALSE, 3000);
                    if (rw != WAIT_OBJECT_0) {
                      CancelIoEx(pipe, &rov);
                    }
                    GetOverlappedResult(pipe, &rov, &got, TRUE);
                  }
                  CloseHandle(rov.hEvent);
                }
              }
              DisconnectNamedPipe(pipe);
            }
            CloseHandle(ov.hEvent);
          }
          if (!secret.empty()) {
            SecureZeroMemory(secret.data(), secret.size());
            secret.clear();
          }
          CloseHandle(pipe);
        });
    return pipe_name_;
  }

  void Stop() {
    if (stop_event_) SetEvent(stop_event_);
    if (worker_.joinable()) worker_.join();
    if (stop_event_) {
      CloseHandle(stop_event_);
      stop_event_ = nullptr;
    }
    pipe_ = INVALID_HANDLE_VALUE;
    pipe_name_.clear();
  }

  const std::wstring& pipe_name() const { return pipe_name_; }

 private:
  HANDLE pipe_ = INVALID_HANDLE_VALUE;
  HANDLE stop_event_ = nullptr;
  std::wstring pipe_name_;
  std::thread worker_;
};
