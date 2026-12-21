#include "elevated_pending_guard.h"
#include "elevated_save.h"
#include "paths_util.h"

#include <Windows.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>

#define CHECK(expr)                                                          \
  do {                                                                       \
    if (!(expr)) {                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
      return 1;                                                              \
    }                                                                        \
  } while (0)

std::wstring DeskNoteExePath() {
  return L"";
}

int main() {
  printf("Running elevated write tests...\n");

  wchar_t tmp_dir[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp_dir);
  std::wstring test_file = std::wstring(tmp_dir) + L"desktidy_elev_test_" +
                           std::to_wstring(GetCurrentProcessId()) + L".txt";

  DeleteFileW(test_file.c_str());

  // 1. 普通文件创建与写入
  const std::string text1 = "Hello, world! This is a longer string to test truncation.";
  bool ok = WriteFileBytes(test_file, text1.data(), text1.size());
  CHECK(ok && "WriteFileBytes failed on new file");

  // 2. 较短内容覆盖写入（验证 SetEndOfFile 是否正常截断）
  const std::string text2 = "Short";
  ok = WriteFileBytes(test_file, text2.data(), text2.size());
  CHECK(ok && "WriteFileBytes failed on overwrite");

  // 读取验证大小是否精确为 5 字节
  HANDLE h = CreateFileW(test_file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  CHECK(h != INVALID_HANDLE_VALUE);
  DWORD sz = GetFileSize(h, nullptr);
  char buf[32] = {};
  DWORD read = 0;
  ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
  CloseHandle(h);
  CHECK(sz == 5 && "File was not truncated properly");
  CHECK(std::string(buf, read) == "Short");
  printf("OK: normal overwrite and truncation\n");

  // 3. 只读文件原地覆写
  SetFileAttributesW(test_file.c_str(), FILE_ATTRIBUTE_READONLY);
  DWORD attrs = GetFileAttributesW(test_file.c_str());
  CHECK((attrs & FILE_ATTRIBUTE_READONLY) != 0);

  const std::string text3 = "Readonly in-place overwrite test successful!";
  ok = WriteFileBytes(test_file, text3.data(), text3.size());
  CHECK(ok && "WriteFileBytes failed on readonly file");

  attrs = GetFileAttributesW(test_file.c_str());
  CHECK((attrs & FILE_ATTRIBUTE_READONLY) != 0 && "Readonly attribute should be preserved");

  h = CreateFileW(test_file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  CHECK(h != INVALID_HANDLE_VALUE);
  sz = GetFileSize(h, nullptr);
  CloseHandle(h);
  CHECK(sz == text3.size());
  printf("OK: readonly file in-place overwrite and attribute preservation\n");

  // 清理临时文件
  SetFileAttributesW(test_file.c_str(), FILE_ATTRIBUTE_NORMAL);
  DeleteFileW(test_file.c_str());

  // 4a. ConsumeElevatedPending 端到端（AUDIT3 P0-2 绑定版）：临时非系统
  //     文本文件走 WriteElevatedPending(票据) → ConsumeElevatedPending。
  //     提权进程：消费成功、内容无损、二次消费必失败（一次性）；
  //     非提权进程：消费被拒绝且 pending 不被烧掉（合法请求保留）。
  const std::wstring payload =
      L"# 主机映射\r\n127.0.0.1 \"local\" \\ path\r\n192.168.1.1 test\r\n";
  const std::wstring pending_target = L"C:\\Windows\\System32\\drivers\\etc\\hosts";
  const std::wstring verify_file = test_file + L".pending_verify";
  const bool elevated = IsCurrentProcessElevated();
  auto pending_exists = []() {
    return GetFileAttributesW(ElevatedPendingPath().c_str()) !=
           INVALID_FILE_ATTRIBUTES;
  };
  {
    std::ofstream out(verify_file, std::ios::binary);
    CHECK(out.good());
    out << "# seed\n";
  }
  ClearElevatedPending();
  ElevatedPendingTicket ticket;
  CHECK(WriteElevatedPending(verify_file, payload, 424242, &ticket));
  CHECK(ticket.request_id == 424242);
  CHECK(ticket.nonce.size() == 32);
  CHECK(ticket.digest.size() == 64);
  CHECK(pending_exists());
  if (elevated) {
    CHECK(ConsumeElevatedPending(verify_file, ticket));
    CHECK(!pending_exists());
    // 一次性：同一票据重放必失败。
    CHECK(!ConsumeElevatedPending(verify_file, ticket));
    std::ifstream in(verify_file, std::ios::binary);
    CHECK(in.good());
    const std::string written((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    std::wstring decoded;
    CHECK(DecodeTextFileBytes(written, &decoded, nullptr));
    CHECK(decoded == payload);
    CHECK(written.find("\r\n") != std::string::npos);
    CHECK(written.find("\r\r") == std::string::npos);
    printf("OK: elevated pending consume round-trip + one-time\n");
  } else {
    CHECK(!ConsumeElevatedPending(verify_file, ticket));
    CHECK(pending_exists());
    ClearElevatedPending();
    printf("OK: non-elevated consume rejected, pending preserved\n");
  }

  // 4b. JSON fixture details for the hosts payload: v2 fields present,
  //     digest NOT stored in the pending file.
  ElevatedPendingTicket hosts_ticket;
  CHECK(WriteElevatedPending(pending_target, payload, 424243, &hosts_ticket));
  {
    std::ifstream in(ElevatedPendingPath(), std::ios::binary);
    CHECK(in.good());
    const std::string json((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    CHECK(json.find("\\r\\n") != std::string::npos);
    CHECK(json.find("\\\"") != std::string::npos);
    CHECK(json.find("\"v\": 2") != std::string::npos);
    CHECK(json.find("\"request\": 424243") != std::string::npos);
    CHECK(json.find("\"nonce\": \"") != std::string::npos);
    CHECK(json.find("\"written_at_ms\": ") != std::string::npos);
    CHECK(json.find(NarrowUtf8(hosts_ticket.digest)) == std::string::npos);
  }
  ClearElevatedPending();
  printf("OK: elevated pending JSON v2 fixture (digest not in file)\n");

  // 4b2. 竞态替换：UAC 同意后 pending 被换成另一份请求（不同
  //      request/nonce/text），用原票据消费必拒绝；提权时请求被烧掉，
  //      目标文件不被改写。
  {
    std::ofstream out(verify_file, std::ios::binary);
    CHECK(out.good());
    out << "# seed\n";
  }
  ElevatedPendingTicket orig_ticket;
  CHECK(WriteElevatedPending(verify_file, payload, 424244, &orig_ticket));
  ElevatedPendingTicket swapped_ticket;
  CHECK(WriteElevatedPending(verify_file, L"6.6.6.6 evil\r\n", 424245,
                             &swapped_ticket));
  CHECK(!ConsumeElevatedPending(verify_file, orig_ticket));
  if (elevated) {
    CHECK(!pending_exists());
  } else {
    CHECK(pending_exists());
    ClearElevatedPending();
  }
  {
    std::ifstream in(verify_file, std::ios::binary);
    const std::string written((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    CHECK(written == "# seed\n");
  }
  printf("OK: swapped pending rejected\n");

  // 4b3. 过期请求：手工构造 written_at_ms 超过 120s、digest 本身正确
  //      的 pending，消费必拒绝（时效不靠 digest 兜底）。
  {
    const std::string nonce = "0123456789abcdef0123456789abcdef";
    const std::int64_t stale_ms =
        static_cast<std::int64_t>(std::time(nullptr)) * 1000 - 121000;
    const std::string target_u8 = NarrowUtf8(verify_file);
    const std::string text_u8 = NarrowUtf8(payload);
    const std::string digest = elevated_guard::ComputePendingDigest(
        424246, nonce, target_u8, text_u8, stale_ms);
    std::string json = "{\n  \"v\": 2,\n  \"request\": 424246,\n  \"nonce\": \"";
    json += nonce;
    json += "\",\n  \"target\": \"";
    json += EscapeJsonUtf8(target_u8);
    json += "\",\n  \"text\": \"";
    json += EscapeJsonUtf8(text_u8);
    json += "\",\n  \"written_at_ms\": ";
    json += std::to_string(stale_ms);
    json += "\n}\n";
    CHECK(AtomicWriteUtf8File(ElevatedPendingPath(), json, false));
    ElevatedPendingTicket stale_ticket;
    stale_ticket.request_id = 424246;
    stale_ticket.nonce = WidenUtf8(nonce);
    stale_ticket.digest = WidenUtf8(digest);
    CHECK(!ConsumeElevatedPending(verify_file, stale_ticket));
    if (elevated) {
      CHECK(!pending_exists());
    } else {
      ClearElevatedPending();
    }
  }
  printf("OK: stale pending rejected\n");

  // 4b4. 高危目标与零 request_id 在写 pending 前就被拒绝，不留文件。
  ClearElevatedPending();
  ElevatedPendingTicket bad_ticket;
  CHECK(IsDangerousElevatedTarget(L"C:\\Windows\\System32\\evil.exe"));
  CHECK(IsDangerousElevatedTarget(L"C:\\protected\\run.ps1"));
  CHECK(!IsDangerousElevatedTarget(pending_target));
  CHECK(!WriteElevatedPending(L"C:\\Windows\\System32\\evil.exe", payload,
                              424247, &bad_ticket));
  CHECK(!pending_exists());
  CHECK(!WriteElevatedPending(verify_file, payload, 0, &bad_ticket));
  CHECK(!pending_exists());
  DeleteFileW(verify_file.c_str());
  printf("OK: dangerous target / zero request refused at write\n");

  // 4c. 结果文件：助手按目标写回成功/失败，原窗口按目标读取。
  const std::wstring result_target = L"C:\\Windows\\System32\\drivers\\etc\\hosts";
  CHECK(WriteElevatedResult(result_target, 42, false));
  bool result_ok = true;
  CHECK(ReadElevatedResult(result_target, 42, &result_ok));
  CHECK(!result_ok);
  CHECK(!ReadElevatedResult(L"C:\\should\\not\\match", 42, &result_ok));
  CHECK(!ReadElevatedResult(result_target, 43, &result_ok));
  CHECK(ClearElevatedResult());
  CHECK(!ReadElevatedResult(result_target, 42, &result_ok));
  printf("OK: elevated result round-trip\n");

  // 5. 受保护路径访问测试（当前进程非管理员运行下写入 hosts 应报 ACCESS_DENIED）
  if (!IsCurrentProcessElevated()) {
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::wstring hosts_path = std::wstring(windir) + L"\\System32\\drivers\\etc\\hosts";
    const std::string dummy = "# test\n";
    ok = WriteFileBytes(hosts_path, dummy.data(), dummy.size());
    CHECK(!ok && "Writing to hosts without elevation must fail");
    CHECK(LastWriteWasAccessDenied() && "LastWriteWasAccessDenied must be true");
    printf("OK: non-elevated hosts write safely denied\n");
  } else {
    printf("INFO: running elevated, skipped access denied assertion\n");
  }

  printf("all elevated save tests passed!\n");
  return 0;
}
