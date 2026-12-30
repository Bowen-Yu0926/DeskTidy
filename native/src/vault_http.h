#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "vault_session_guard.h"

// Cloud access is governed solely by the session token (VaultHttpLoggedIn).
// The old `cloud_enabled.json` master switch is gone entirely: it was a second
// gate on the same feature and made logged-in users see "云服务未启用".

// WinHTTP client for DeskTidy vault API (enc_ver:0 plaintext + enc_ver:1 ZK).
// Default base: https://chromhome.kdns.fr/api/ (Cloudflare-fronted).
// Session: %LocalAppData%\DeskTidy\account_vault_session.json (NativeDataDir).

// Persist preferred API base into the session file (keeps token if any).
bool VaultHttpIsValidApiBase(const std::wstring& api_base);
void VaultHttpSetApiBase(const std::wstring& api_base);
std::wstring VaultHttpGetApiBase();
bool VaultHttpLoggedIn();
// Session login name (empty if never logged in / cleared).
std::wstring VaultHttpSessionLogin();
// 当前会话 Bearer token（UTF-8，未登录为空）。仅供进程内同账号
// 接口复用登录态（如 deskTerm 私钥同步的 Authorization 头）：
// 调用方不得落盘、不得进日志、用后清零；每次现取以跟随
// 主程序/DeskNote 的登录、登出与换号（共享会话文件）。
std::string VaultHttpBearerTokenUtf8();
// 原子会话快照：一次读会话文件同时取 login+token，防分开读
// 之间换号导致旧账号数据配新账号 token（串号 TOCTOU）。
bool VaultHttpSessionSnapshot(std::wstring* login, std::string* token);
// 当前登录账号是否管理员。仅用于决定「账号管理」入口是否显示，
// 真正的权限校验在服务端每个 /api/admin/* 请求里。
bool VaultHttpSessionIsAdmin();
// If native session has no token, copy Python ~/.desktidy/account_vault_session.json.
// Returns true when a session token is available afterwards.

bool VaultHttpLogin(const std::wstring& login, const std::wstring& password);
// Same, but reports WHY it failed. Callers that surface an error to the user
// need the distinction: "wrong password" and "server unreachable" used to be
// reported with one vague sentence, so a user with a dead network kept
// retyping a correct password.
enum class VaultLoginError { None, Network, Rejected, Empty, SessionChanged };
bool VaultHttpLoginEx(const std::wstring& login, const std::wstring& password,
                      VaultLoginError* err);
// Register (auth/register). Returns false with *error_msg set on failure.
bool VaultHttpRegister(const std::wstring& login, const std::wstring& password,
                       const std::wstring& display_name,
                       std::wstring* error_msg);
bool VaultHttpLogout();
// 期望账号登出（F2-15）：仅当共享会话文件当前 login 与 expected_login
// 规范化后一致时才在进程内锁+跨进程文件锁内删除会话并吊销该 token；
// 账号已变化/未登录/拿不到跨进程锁时不删任何会话、返回 false，调用方
// 按当前真实状态刷新 UI（绝不把新账号当旧账号退出）。expected_login
// 为空恒返回 false。deskTerm 宿主同样应走此接口（前端确认时捕获的
// login 传入），不要再用无条件 VaultHttpLogout。
bool VaultHttpLogoutExpected(const std::wstring& expected_login);
// Session-token refresh (AUDIT4 R7): star-nav sessions cap at 30 days;
// inside the last 7 days the desktop rotates via POST auth/refresh in
// the background (old token keeps a 10-minute server grace), so an
// actively used install is never hard-kicked at day 30. Cheap and
// throttled internally; safe to call on boot / periodic ticks / before
// cloud use. Network failure keeps the session and retries later; a
// 401 (truly expired/revoked) clears it and fires the expired callback
// so the UI can guide re-login instead of silently dropping sync.
void VaultHttpMaybeRefreshSession();
// Fired only when a 401 proved the stored session dead (not on manual
// logout). Register once; invoked on the requesting thread.
void VaultHttpSetOnSessionExpired(std::function<void()> cb);
// 方案 A 跨端一键登录（网页 → 桌面）：在 127.0.0.1 开临时回环回调端口，
// 拉起系统浏览器访问星航导航授权页，换取独立桌面 token 并写入共享会话。
bool VaultHttpBrowserHandoffLogin(std::wstring* error_msg = nullptr);
// 浏览器授权等待期间的取消/重开（登录框等待态按钮）：Cancel 让阻塞中的
// VaultHttpBrowserHandoffLogin 在约 1 秒内以「已取消」返回；Reopen 再次
// 拉起同一授权页 URL（无进行中的等待时返回 false）。线程安全，可从 UI
// 线程调用；无等待时 Cancel 为无操作且不影响下一次登录。
void VaultHttpCancelBrowserHandoff();
bool VaultHttpReopenBrowserHandoff();
// 单调递增的会话代际号：每次登录/登出/清理 Session 时递增，后台线程回写缓存前用于防串号。
uint64_t VaultHttpSessionGeneration();
// 原子捕获当前会话的期望绑定 {代次, 规范化账号}：代次与 login 在同一
// 临界区（g_session_mutex）内读自同一会话快照，避免分开读
// VaultHttpSessionGeneration()+VaultHttpSessionLogin() 时中间换号、
// 拼出一对从未共存过的 (gen, account)。返回的 enabled 恒为 true：
// 捕获时未登录则 account 为空，带它发请求必然 SessionMismatch/
// NotLoggedIn 中止，绝不会误发给之后登录的账号。
// 后台链路（笔记推送队列、TOTP 导入批次等）校验时捕获一份，传给下面
// 带 expected 的请求重载；请求内部在取 token 的同一快照上复核，
// 不一致不发请求并以 VaultRequestError 报告（见 vault_session_guard.h）。
VaultExpectedSession VaultHttpCaptureExpectedSession();
// 注册会话清理回调（在 ClearSessionFile 清本地凭据的同一同步点执行，如清理云笔记磁盘缓存）。
void VaultHttpSetOnSessionCleared(std::function<void()> cb);
// 跨进程共享会话变更广播消息（DeskTidy 与 DeskNote 任一方登录/登出时自动广播，
// wParam 为发起方 PID，接收方忽略本进程消息并同步刷新登录状态）。
// lParam 为变更种类（VaultSessionChangeKind）：每次会话保存都广播，但
// 非身份变更（主密钥落盘、key_check 回写、token 轮换、api_base 等）
// 接收方只失效会话缓存，绝不关页签/清队列/清主密钥——否则未登录时
// 任意一次保存都会反复清掉 DeskNote 的隔离队列（B-P1-1）。
// 0 = 旧版本发送方（未带种类）：按身份变更处理，兼容混版本三进程。
enum VaultSessionChangeKind {
  kVaultSessionChangeLegacyIdentity = 0,
  kVaultSessionChangeMetadata = 1,
  kVaultSessionChangeIdentity = 2,
  kVaultSessionChangeExpired = 3,
};
UINT VaultHttpSharedSessionMessage();
// 只失效本进程会话文件缓存（下一次 LoadSession 重读共享文件），
// 不动主密钥/队列/页签。元数据类广播的接收方用它。
void VaultHttpInvalidateSessionCache();
// 共享会话文件内容指纹（FNV-1a 64，文件不存在为 0）：跨进程广播接收方
// 去重用——文件未变（与上次已处理广播的指纹相同）的重复/伪造广播直接
// no-op，状态一律以会话文件现值为准，不信任广播本身（F2-14①）。
uint64_t VaultHttpSessionFileFingerprint();
// Master key (derived) kept in process memory only — never persisted.
void VaultHttpSetMasterKey(const std::vector<BYTE>& key);
void VaultHttpClearMasterKey();
bool VaultHttpHasMasterKey();
// 取一份主密钥副本。未解锁时返回空 vector。
// 供 TOTP 等需要自行解密云端字段的模块使用（vault_http 内部不代理解密）。
std::vector<BYTE> VaultHttpGetMasterKey();

// 用账号密码派生主密钥并驻留内存（零知识模式的前提）。
//
// 调用时机：登录成功后、或用户重新输入密码解锁时。
// 派生参数（salt / iterations / algo）取自登录响应，跨设备一致，
// 因此同一账号在任何设备上派生出的主密钥都相同 —— 这是云端数据可解密的基础。
//
// 若服务端返回了 key_check，会校验派生结果；不匹配说明密码错误或参数异常。
// 返回 false 时不会污染已有的主密钥状态。
bool VaultHttpUnlock(const std::wstring& password);
// Server KDF params adopted at login (or persisted locally when first set).
bool VaultHttpGetKdfParams(std::wstring* salt_b64, int* iterations,
                           std::wstring* key_check, std::wstring* algo);
// Online notes (same Bearer session as credentials). List omits body.
struct VaultHttpNote {
  int id = 0;
  std::wstring client_uid;
  std::wstring title;
  std::wstring body;
  std::wstring updated_at;
  std::wstring created_at;
  int enc_ver = 0;
};

bool VaultHttpListNotes(std::vector<VaultHttpNote>* out);
bool VaultHttpGetNote(int id, VaultHttpNote* out);
bool VaultHttpCreateNote(const std::wstring& title, const std::wstring& body,
                         VaultHttpNote* created,
                         const std::wstring& client_uid = {});
bool VaultHttpUpdateNote(int id, const std::wstring& title,
                         const std::wstring& body, VaultHttpNote* updated,
                         int* out_status = nullptr,
                         const std::wstring& client_uid = {});
bool VaultHttpDeleteNote(int id);

// 会话绑定版（P1-2）：expected 与当前会话快照不一致时不发请求，返回
// false 且 *err（非空时）为 SessionMismatch/NotLoggedIn；请求发出后
// 失败 *err 为 Failed，成功为 None。后台队列/批次链路必须用这组重载，
// 把校验时捕获的 gen/account 传进来，堵住校验与取 token 之间的换号窗口。
bool VaultHttpListNotes(std::vector<VaultHttpNote>* out,
                        const VaultExpectedSession& expected,
                        VaultRequestError* err = nullptr);
bool VaultHttpGetNote(int id, VaultHttpNote* out,
                      const VaultExpectedSession& expected,
                      VaultRequestError* err = nullptr);
bool VaultHttpCreateNote(const std::wstring& title, const std::wstring& body,
                         VaultHttpNote* created,
                         const VaultExpectedSession& expected,
                         VaultRequestError* err = nullptr,
                         const std::wstring& client_uid = {});
bool VaultHttpUpdateNote(int id, const std::wstring& title,
                         const std::wstring& body, VaultHttpNote* updated,
                         const VaultExpectedSession& expected,
                         VaultRequestError* err = nullptr,
                         int* out_status = nullptr,
                         const std::wstring& client_uid = {});
bool VaultHttpDeleteNote(int id, const VaultExpectedSession& expected,
                         VaultRequestError* err = nullptr);

// Online-note image assets. Bodies only carry `assets/<name>` references; the
// binaries are stored separately on the server so other devices can render
// them. `data_b64` is standard base64 (no URL-safe alphabet).
bool VaultHttpPutNoteAsset(int note_id, const std::wstring& name,
                           const std::wstring& mime,
                           const std::string& data_b64);
bool VaultHttpPutNoteAsset(int note_id, const std::wstring& name,
                           const std::wstring& mime,
                           const std::string& data_b64,
                           const VaultExpectedSession& expected,
                           VaultRequestError* err = nullptr);
// Returns raw bytes on success (mime is inferred from the filename on client).
bool VaultHttpGetNoteAsset(int note_id, const std::wstring& name,
                           std::vector<BYTE>* out_bytes);
bool VaultHttpGetNoteAsset(int note_id, const std::wstring& name,
                           std::vector<BYTE>* out_bytes,
                           const VaultExpectedSession& expected,
                           VaultRequestError* err = nullptr);

// ── 管理员账号管理 ────────────────────────────────────────────────────────
//
// 仅当当前登录账号带 is_admin=1 时可用，否则服务端返回 403。
// 自助注册已关闭，账号一律由管理员在这里创建。

struct VaultAdminUser {
  int id = 0;
  std::wstring login;
  std::wstring display_name;
  bool is_admin = false;
  bool has_key_check = false;
  std::wstring created_at;
};

// 拉取全部账号。非管理员或未登录返回 false。
bool VaultHttpAdminListUsers(std::vector<VaultAdminUser>* out,
                             std::wstring* error);

// 创建账号。password 至少 12 位（服务端强制）。
bool VaultHttpAdminCreateUser(const std::wstring& login,
                              const std::wstring& password,
                              const std::wstring& display_name, bool is_admin,
                              std::wstring* error);

// 重置密码。成功后服务端会清空 key_check 并吊销该账号全部会话，
// 用户需用新密码重新登录并重新解锁金库。
bool VaultHttpAdminResetPassword(int user_id, const std::wstring& password,
                                 std::wstring* error);

// 删除账号及其全部云端数据。
bool VaultHttpAdminDeleteUser(int user_id, std::wstring* error);

// 会话绑定版管理员接口：管理员操作在后台线程执行，确认与发请求之间
// 换号不得以新管理员身份执行旧确认。expected 不一致时不发请求，
// *error 写明会话已变化，*err（非空时）为 SessionMismatch/NotLoggedIn。
bool VaultHttpAdminListUsers(std::vector<VaultAdminUser>* out,
                             std::wstring* error,
                             const VaultExpectedSession& expected,
                             VaultRequestError* err = nullptr);
bool VaultHttpAdminCreateUser(const std::wstring& login,
                              const std::wstring& password,
                              const std::wstring& display_name, bool is_admin,
                              std::wstring* error,
                              const VaultExpectedSession& expected,
                              VaultRequestError* err = nullptr);
bool VaultHttpAdminResetPassword(int user_id, const std::wstring& password,
                                 std::wstring* error,
                                 const VaultExpectedSession& expected,
                                 VaultRequestError* err = nullptr);
bool VaultHttpAdminDeleteUser(int user_id, std::wstring* error,
                              const VaultExpectedSession& expected,
                              VaultRequestError* err = nullptr);
