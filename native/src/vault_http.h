#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Cloud access is governed solely by the session token (VaultHttpLoggedIn).
// The old `cloud_enabled.json` master switch is gone entirely: it was a second
// gate on the same feature and made logged-in users see "云服务未启用".

// WinHTTP client for DeskTidy vault API (enc_ver:0 plaintext + enc_ver:1 ZK).
// Default base: https://chromhome.kdns.fr/api/ (Cloudflare-fronted).
// Session: %LocalAppData%\DeskTidy\account_vault_session.json (NativeDataDir).

struct VaultHttpCredential {
  int id = 0;
  std::wstring title;
  std::wstring username;
  std::wstring password;
  std::wstring url;
  std::wstring note;
  bool pinned = false;
  int sort_order = 0;
  int enc_ver = 0;  // 0 plaintext, 1 client-side ZK ciphertext.
};

// 配置当前进程使用的会话文件名（默认 "account_vault_session.json"）。
// DeskTidy 主程序可设为独立文件名，与 DeskNote 账号会话完全解耦。
void VaultHttpSetSessionFileName(const std::wstring& filename);

// Persist preferred API base into the session file (keeps token if any).
void VaultHttpSetApiBase(const std::wstring& api_base);
std::wstring VaultHttpGetApiBase();
bool VaultHttpLoggedIn();
// Session login name (empty if never logged in / cleared).
std::wstring VaultHttpSessionLogin();
// 当前登录账号是否管理员。仅用于决定「账号管理」入口是否显示，
// 真正的权限校验在服务端每个 /api/admin/* 请求里。
bool VaultHttpSessionIsAdmin();
// If native session has no token, copy Python ~/.desktidy/account_vault_session.json.
// Returns true when a session token is available afterwards.
bool VaultHttpImportPythonSessionIfNeeded();

bool VaultHttpHealth();
bool VaultHttpLogin(const std::wstring& login, const std::wstring& password);
// Same, but reports WHY it failed. Callers that surface an error to the user
// need the distinction: "wrong password" and "server unreachable" used to be
// reported with one vague sentence, so a user with a dead network kept
// retyping a correct password.
enum class VaultLoginError { None, Network, Rejected, Empty };
bool VaultHttpLoginEx(const std::wstring& login, const std::wstring& password,
                      VaultLoginError* err);
// Register (auth/register). Returns false with *error_msg set on failure.
bool VaultHttpRegister(const std::wstring& login, const std::wstring& password,
                       const std::wstring& display_name,
                       std::wstring* error_msg);
bool VaultHttpLogout();
// 方案 A 跨端一键登录（网页 → 桌面）：在 127.0.0.1 开临时回环回调端口，
// 拉起系统浏览器访问星航导航授权页，换取独立桌面 token 并写入共享会话。
bool VaultHttpBrowserHandoffLogin(std::wstring* error_msg = nullptr);
// 方案 A 跨端免密打开网页（桌面 → 网页）：用当前桌面 token 向后端申请 60 秒
// 一次性授权码，返回带 #handoff=<code> 的网页 URL。
bool VaultHttpCreateBrowserHandoffUrl(std::wstring* url_out);
// 单调递增的会话代际号：每次登录/登出/清理 Session 时递增，后台线程回写缓存前用于防串号。
uint64_t VaultHttpSessionGeneration();
// 注册会话清理回调（在 ClearSessionFile 清本地凭据的同一同步点执行，如清理云笔记磁盘缓存）。
void VaultHttpSetOnSessionCleared(std::function<void()> cb);
// 跨进程共享会话变更广播消息（DeskTidy 与 DeskNote 任一方登录/登出时自动广播，
// wParam 为发起方 PID，接收方忽略本进程消息并同步刷新登录状态）。
UINT VaultHttpSharedSessionMessage();
std::vector<VaultHttpCredential> VaultHttpListCredentials();
bool VaultHttpUpsertCredential(const std::wstring& title,
                               const std::wstring& user,
                               const std::wstring& pass,
                               const std::wstring& url,
                               const std::wstring& note, bool pinned,
                               int sort_order);
// DELETE a remote credential by id.
bool VaultHttpDeleteCredential(int id);
// Push local entries to cloud (create missing / update matched by title+user).
bool VaultHttpPushAll(const std::vector<VaultHttpCredential>& entries);
// Push using in-memory master key when present (ZK), else plaintext PushAll.
bool VaultHttpPushLocalMirror(const std::vector<VaultHttpCredential>& entries);
// Pull remote list and merge into *entries (remote wins on title+user clash).
// enc_ver=1 rows are decrypted when a master key is in process memory.
bool VaultHttpPullMerge(std::vector<VaultHttpCredential>* entries);

// Zero-knowledge path: encrypt fields as enc_ver=1 before upload; decrypt on pull.
bool VaultHttpPushAllZk(const std::vector<VaultHttpCredential>& entries,
                        const std::vector<BYTE>& key);
bool VaultHttpPullMergeZk(std::vector<VaultHttpCredential>* entries,
                          const std::vector<BYTE>& key);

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
void VaultHttpSetKdfParams(const std::wstring& salt_b64, int iterations,
                           const std::wstring& key_check,
                           const std::wstring& algo);
// Upload master KDF params (base64 salt). Returns true when server accepted.
bool VaultHttpEnsureMaster(const std::wstring& salt_b64, int iterations,
                           const std::wstring& key_check,
                           const std::wstring& algo);
// Re-encrypt legacy enc_ver=0 rows to enc_ver=1 under *key. Returns count.
int VaultHttpMigrateLegacyToE2e(const std::vector<BYTE>& key);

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

// Online-note image assets. Bodies only carry `assets/<name>` references; the
// binaries are stored separately on the server so other devices can render
// them. `data_b64` is standard base64 (no URL-safe alphabet).
bool VaultHttpPutNoteAsset(int note_id, const std::wstring& name,
                           const std::wstring& mime,
                           const std::string& data_b64);
// Returns raw bytes on success (mime is inferred from the filename on client).
bool VaultHttpGetNoteAsset(int note_id, const std::wstring& name,
                           std::vector<BYTE>* out_bytes);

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

// 改昵称 / 管理员标记。display_name 为空表示不改；is_admin 传 -1 表示不改。
bool VaultHttpAdminUpdateUser(int user_id, const std::wstring& display_name,
                              int is_admin, std::wstring* error);

// 删除账号及其全部云端数据。
bool VaultHttpAdminDeleteUser(int user_id, std::wstring* error);
