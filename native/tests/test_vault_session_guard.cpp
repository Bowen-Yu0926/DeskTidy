// Vault session guard (P1-2 校验-请求 TOCTOU): the pure check that runs
// inside vault request functions on the same session snapshot the token
// comes from. Header-only, no Win32 — also runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_vault_session_guard.cpp
#include "vault_session_guard.h"

#include <cstdio>

namespace {

int g_fails = 0;
int g_checks = 0;

void Expect(VaultRequestError got, VaultRequestError want, const char* msg) {
  ++g_checks;
  if (got != want) {
    std::fprintf(stderr, "FAIL: %s got=%d want=%d\n", msg,
                 static_cast<int>(got), static_cast<int>(want));
    ++g_fails;
  }
}

VaultExpectedSession Expected(uint64_t gen, const wchar_t* account) {
  VaultExpectedSession e;
  e.generation = gen;
  e.account = account;
  e.enabled = true;
  return e;
}

}  // namespace

int main() {
  using E = VaultRequestError;

  // 一致放行：代次 + 账号都相同。
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 7, L"alice", true),
         E::None, "same gen+account passes");
  // 账号规范化：大小写/空白差异不算换号（与队列绑定口径一致）。
  Expect(VaultCheckExpectedSession(Expected(7, L" Alice "), 7, L"alice", true),
         E::None, "normalised account passes");
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 7, L"ALICE", true),
         E::None, "current login normalised");

  // 换号中止：兄弟进程换号时代次不变，靠账号比对拦截。
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 7, L"bob", true),
         E::SessionMismatch, "account switch aborts despite same gen");
  // 本进程登出/重登：代次变化即中止（同账号重登也中止，宁可重试）。
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 8, L"alice", true),
         E::SessionMismatch, "gen change aborts");
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 8, L"bob", true),
         E::SessionMismatch, "gen+account change aborts");

  // 登出：无 token 单独报 NotLoggedIn，调用方据此隔离/降级。
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 8, L"", false),
         E::NotLoggedIn, "logged out aborts as NotLoggedIn");
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 7, L"alice", false),
         E::NotLoggedIn, "token gone aborts even if login remains");

  // 无主期望（enabled 但账号为空）一律中止，绝不发给当前账号。
  Expect(VaultCheckExpectedSession(Expected(7, L""), 7, L"alice", true),
         E::SessionMismatch, "empty expected account aborts");
  Expect(VaultCheckExpectedSession(Expected(0, L"  "), 7, L"alice", true),
         E::SessionMismatch, "blank expected account aborts");
  // 当前会话有 token 但 login 为空（旧会话文件）：无法证明同账号，中止。
  Expect(VaultCheckExpectedSession(Expected(7, L"alice"), 7, L"", true),
         E::SessionMismatch, "empty current login aborts");

  // generation=0 表示仅按账号绑定（跨重启恢复的队列条目）。
  Expect(VaultCheckExpectedSession(Expected(0, L"alice"), 99, L"alice", true),
         E::None, "gen 0 skips gen check, account matches");
  Expect(VaultCheckExpectedSession(Expected(0, L"alice"), 99, L"bob", true),
         E::SessionMismatch, "gen 0 still checks account");

  // 未启用绑定（旧调用方兼容）：不拦截。
  VaultExpectedSession disabled;
  Expect(VaultCheckExpectedSession(disabled, 3, L"bob", true), E::None,
         "disabled guard passes");
  Expect(VaultCheckExpectedSession(disabled, 3, L"", false), E::None,
         "disabled guard passes logged out (caller checks token)");

  if (g_fails == 0) {
    std::printf("test_vault_session_guard: %d checks passed\n", g_checks);
    return 0;
  }
  std::fprintf(stderr, "test_vault_session_guard: %d/%d failed\n", g_fails,
               g_checks);
  return 1;
}
