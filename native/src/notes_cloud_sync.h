#pragma once

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

// Local file ↔ vault online-note link. 「转云 / 转本地」只改同步属性，文件仍是同一份。
struct NoteCloudLink {
  std::wstring path;        // normalized absolute path
  int note_id = 0;
  bool sync = false;        // true → 出现在在线区并参与同步
  std::wstring client_uid;  // 稳定唯一标识（UUID），跨设备/重命名/重新登录后精准识别同一篇笔记
  // Owner account (normalised login) that note_id belongs to. Empty = legacy
  // link written before account binding: it must NOT sync under whoever logs
  // in next — it only becomes usable when the user explicitly re-converts /
  // reconciles it under the current account (which stamps the owner).
  std::wstring account;
};

struct NoteCloudPendingDelete {
  int note_id = 0;
  // Unix seconds; DeskNote 下次启动扫描，到期则 VaultHttpDeleteNote。
  long long delete_after = 0;
  // Owner account; empty = legacy entry, never executed under a later login.
  std::wstring account;
};

struct NoteCloudSyncStore {
  std::vector<NoteCloudLink> links;
  std::vector<NoteCloudPendingDelete> pending_deletes;
};

NoteCloudSyncStore LoadNoteCloudSync();
bool SaveNoteCloudSync(const NoteCloudSyncStore& store);

const NoteCloudLink* FindNoteCloudLink(const NoteCloudSyncStore& store,
                                       const std::wstring& path);
NoteCloudLink* FindNoteCloudLinkMut(NoteCloudSyncStore* store,
                                    const std::wstring& path);
const NoteCloudLink* FindNoteCloudLinkByUid(const NoteCloudSyncStore& store,
                                            const std::wstring& client_uid);
const NoteCloudLink* FindNoteCloudLinkByNoteId(const NoteCloudSyncStore& store,
                                               int note_id);

std::wstring NoteCloudGenerateUid();
void NoteCloudUpsertLink(NoteCloudSyncStore* store, const std::wstring& path,
                         int note_id, bool sync,
                         const std::wstring& client_uid = {});
// 笔记库目录内的隐藏索引文件（.desknote_index.json）：保存「相对路径 -> client_uid」，
// 不污染 .md 正文，重装或拷贝笔记库文件夹到新电脑后依然能找回每篇笔记的唯一标识。
std::map<std::wstring, std::wstring> LoadLibraryUidIndex(
    const std::wstring& library_root);
bool SaveLibraryUidIndex(const std::wstring& library_root,
                         const NoteCloudSyncStore& store);
std::wstring EnsureLocalNoteUid(NoteCloudSyncStore* store,
                                const std::wstring& library_root,
                                const std::wstring& full_path);
// Follow a renamed/moved local file so its cloud link keeps working. Without
// this the link keeps the stale path, PathIsCloudSynced() goes false, saves
// stop being pushed, and the note silently drops out of the online section.
// Returns true when a link was moved (caller should persist the store).
bool NoteCloudRetargetLink(NoteCloudSyncStore* store,
                           const std::wstring& old_path,
                           const std::wstring& new_path);
void NoteCloudScheduleDelete(NoteCloudSyncStore* store, int note_id,
                             long long delete_after_unix);

// True when this link may sync under the *current* session: logged in, sync
// on, and the link's owner is exactly the current account. Legacy ownerless
// links and foreign-account links are isolated (local file stays editable).
bool NoteCloudLinkUsableForCurrent(const NoteCloudLink& link);
// Same isolation for a scheduled cloud delete.
bool NoteCloudPendingDeleteUsableForCurrent(const NoteCloudPendingDelete& d);
// Stable content fingerprint (FNV-1a over newline-normalised body) used as
// the conflict base: a push only overwrites the cloud copy when the remote
// body still matches the fingerprint the edit was based on.
std::wstring NoteCloudBodyFingerprint(const std::wstring& body);

long long NoteCloudUnixNow();
long long NoteCloudUnixAfterHours(int hours);

// --- DeskNote cloud-body upload queue -------------------------------------
// Process-scoped (the detached worker outlives any window), so it lives in
// notes_cloud_sync.cpp rather than on NotesWindow. Latest-wins per note id.
//
// Every entry is bound to the account that was logged in when it was queued
// (`account`, normalised login name; empty = queued while logged out, i.e.
// owner unknown). An entry may only ever be uploaded under that same
// account: TakeAll hands out only entries matching the *current* session,
// foreign/ownerless entries stay queued (isolated, persisted) and are never
// woken by another account's login. Explicit logout clears the whole queue
// (NoteCloudPushClearAll + the on-disk mirror, see vault_http.cpp).
struct NoteCloudPushItem {
  std::wstring account;  // normalised owner login; empty = quarantined
  std::wstring title;
  std::wstring body;
  // Fingerprint of the cloud body this edit chain is based on (empty =
  // unknown base, e.g. legacy queue; conflict check is then skipped rather
  // than guessed). Preserved across latest-wins re-enqueues so a second
  // edit cannot move the base past a remote change.
  std::wstring base_hash;
  bool operator==(const NoteCloudPushItem& o) const {
    return account == o.account && title == o.title && body == o.body &&
           base_hash == o.base_hash;
  }
};
// 队列键 = (归属账号, note_id)：同 id 在不同账号下是不同笔记，
// 两账号待推正文可并存隔离，互不覆盖/误丢。
struct NoteCloudPushKey {
  std::wstring account;  // 规范化归属账号；空 = 无归属隔离
  int note_id = 0;
  bool operator<(const NoteCloudPushKey& o) const {
    if (account != o.account) return account < o.account;
    return note_id < o.note_id;
  }
  bool operator==(const NoteCloudPushKey& o) const {
    return account == o.account && note_id == o.note_id;
  }
};
using NoteCloudPushBatch = std::map<NoteCloudPushKey, NoteCloudPushItem>;

// Normalised account identity used for queue/cache binding (trimmed,
// case-folded login). Empty when logged out / unknown.
std::wstring NoteCloudNormalizeAccount(const std::wstring& login);
// Account of the current vault session (empty when logged out).
std::wstring NoteCloudCurrentAccount();

void NoteCloudPushEnqueue(int note_id, const std::wstring& title,
                          const std::wstring& body,
                          const std::wstring& base_hash = {});
// 按指定账号隔离入队：未登录（或异账号登录）时编辑已同步本地文件，链接
// 本身带着归属账号，正文只会在该账号重新登录后上传，绝不串号；登录后
// 同步拉取见队列有待推条目也不会用云端旧版覆盖本地修改。account 为空
// 时拒绝入队（无归属正文不进隔离队列冒充）。
void NoteCloudPushEnqueueForAccount(int note_id, const std::wstring& title,
                                    const std::wstring& body,
                                    const std::wstring& base_hash,
                                    const std::wstring& account);
// Take the queued entries that belong to the current session account.
// Entries owned by another account (or ownerless) stay queued, isolated.
NoteCloudPushBatch NoteCloudPushTakeAll();
// Put a batch back without clobbering newer bodies queued meanwhile.
void NoteCloudPushRequeue(const NoteCloudPushBatch& batch);
// Returns true exactly once, when the worker should be started.
bool NoteCloudPushMarkWorkerStarted();
// Call after a batch uploaded successfully: drop those entries from the on-disk
// pending mirror so a later crash recovery never re-uploads a committed body.
void NoteCloudPushCommitBatch(const NoteCloudPushBatch& uploaded);
// Reload any bodies queued but not yet uploaded when a previous run exited.
// Returns true if anything was recovered (caller should start the worker).
bool NoteCloudPushRecoverPending();
// Wake the worker so a parked/backing-off batch retries now.
void NoteCloudNotifyPushWorker();
// Sleep up to `ms`, waking early on a notify. Caller must hold no lock.
void NoteCloudPushWaitForRetry(unsigned ms);
// True when note_id has an un-uploaded body queued or in flight.
bool NoteCloudPushHasPending(int note_id);
// True only when that pending body belongs to the current session account
// (drives the 待同步 status; a foreign entry must not label this account).
bool NoteCloudPushHasPendingForCurrent(int note_id);
// 若 note_id 已有待上传正文（排队或上传中），原地更新标题并重写正文 H1，
// 避免重命名竞态用远端旧正文覆盖本地新编辑。
bool NoteCloudPushUpdatePendingTitle(
    int note_id, const std::wstring& new_title,
    const std::function<std::wstring(const std::wstring&, const std::wstring&)>&
        body_rewriter);
// Drop a deleted note from pending/inflight queues and persist.
void NoteCloudPushDrop(int note_id);
// Clear all queued/inflight pushes (e.g. on logout / account switch).
void NoteCloudPushClearAll();
