#pragma once

// 会话绑定校验的纯逻辑（无 Win32 依赖，可在 Linux 上单测）。
//
// 背景（P1-2 校验-请求 TOCTOU）：笔记推送队列 / TOTP 导入批次先校验
// 「会话代次 + 账号」，再调用 vault 请求函数；请求函数内部重新
// LoadSession() 取 token。校验与取 token 之间若发生登出/换号（本进程
// 或共享会话文件的兄弟进程 DeskTidy<->DeskNote），请求就会拿新账号的
// token 发旧账号的数据（串号）。
//
// 修法：调用方把校验时的期望会话（VaultExpectedSession）传进请求函数，
// 请求函数在同一临界区内一次性快照 {代次, login, token} 并用本头文件
// 的 VaultCheckExpectedSession 校验；不一致直接中止、不发请求。校验
// 通过后请求只使用该快照里的 token —— 之后再换号，请求用的仍是期望
// 账号自己的 token（至多被服务端 401 拒绝），不会串到新账号。
//
// 注意代次（generation）是进程内计数：兄弟进程换号不会递增本进程代次，
// 因此账号比对不可省；代次负责捕捉本进程内的登出/重登（同账号重登也
// 中止，调用方按「会话已变化」隔离/降级，宁可重试不可串号）。

#include <cstdint>
#include <string>

// vault 请求的明确错误码。None = 请求已发出且成功；其余均为失败，
// 其中 SessionMismatch / NotLoggedIn 表示请求根本没有发出。
enum class VaultRequestError {
  None = 0,
  // 当前会话与期望不一致（换号/同账号重登/期望账号为空）：未发请求。
  SessionMismatch,
  // 当前无可用 token（未登录/已登出）：未发请求。
  NotLoggedIn,
  // 请求已发出但失败（网络/服务端拒绝等），与旧 bool=false 语义一致。
  Failed,
};

// 调用方校验时绑定的期望会话。
struct VaultExpectedSession {
  // 期望的会话代次；0 = 不校验代次（仅按账号绑定，如跨重启恢复的
  // 队列条目没有可比的代次）。正常链路应传捕获时的真实代次。
  uint64_t generation = 0;
  // 期望账号（login）。比对前双方都走 VaultNormalizeAccount 规范化，
  // 传规范化或原始 login 均可。enabled 时为空 = 无主数据，一律中止。
  std::wstring account;
  // false = 不做会话绑定（旧调用方兼容路径）；true = 必须一致才发请求。
  bool enabled = false;
};

// 账号规范化口径与 notes_cloud_sync / TOTP 导入一致：去掉空白字符
// （空格/制表/回车/换行），ASCII 大写转小写。
inline std::wstring VaultNormalizeAccount(const std::wstring& login) {
  std::wstring out;
  out.reserve(login.size());
  for (wchar_t c : login) {
    if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') {
      continue;
    }
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    out.push_back(c);
  }
  return out;
}

// 在「当前会话快照」上校验期望会话。current_login / has_token 必须与
// 实际要使用的 token 来自同一次快照（同一临界区），否则校验无意义。
inline VaultRequestError VaultCheckExpectedSession(
    const VaultExpectedSession& expected, uint64_t current_generation,
    const std::wstring& current_login, bool has_token) {
  if (!expected.enabled) {
    return VaultRequestError::None;
  }
  if (!has_token) {
    return VaultRequestError::NotLoggedIn;
  }
  if (expected.generation != 0 &&
      expected.generation != current_generation) {
    return VaultRequestError::SessionMismatch;
  }
  const std::wstring want = VaultNormalizeAccount(expected.account);
  if (want.empty() || want != VaultNormalizeAccount(current_login)) {
    return VaultRequestError::SessionMismatch;
  }
  return VaultRequestError::None;
}
