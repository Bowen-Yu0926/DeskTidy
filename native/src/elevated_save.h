#pragma once

#include <string>

// Notepad++-style elevated (UAC) save handoff for system-protected paths.
// Pending payload lives under NativeDataDir()/elevated_save_pending.json.
//
// AUDIT3 P0-2 binding: each request carries a random 128-bit nonce and a
// request_id inside the pending file, plus a SHA-256 commitment (digest)
// over request_id+nonce+target+text+written_at_ms that travels ONLY on
// the runas command line (see elevated_pending_guard.h). The elevated
// helper recomputes the digest from the pending file it claims and
// rejects any mismatch, so a same-user process racing to replace the
// pending file after the user approved UAC cannot change what gets
// written. Pending requests expire after 120s and are consumed exactly
// once (atomic rename claim). The helper also refuses to run at all
// when its own token is not elevated.

// Ticket for one pending request. `digest`/`nonce` are lowercase hex.
// The digest is a commitment, not a secret: disclosing it (command line,
// logs) does not let anyone forge different content.
struct ElevatedPendingTicket {
  unsigned request_id = 0;
  std::wstring nonce;
  std::wstring digest;
};

std::wstring ElevatedPendingPath();
// Helper writes a small result file so the original window can distinguish a
// completed write from a UAC denial / helper crash / 30s timeout.
std::wstring ElevatedResultPath();
bool WriteElevatedResult(const std::wstring& target, unsigned request_id,
                         bool ok);
// Returns true when a result exists for `target`/`request_id`; *ok reports
// the write outcome. request_id=0 accepts any result (legacy compatibility).
bool ReadElevatedResult(const std::wstring& target, unsigned request_id,
                        bool* ok);
bool ClearElevatedResult();

// True when the elevated helper must refuse this target outright
// (executable/script/registry-hive class, ADS, trailing dot/space).
// Checked by the caller before UAC so the user gets a clear message,
// and again by the helper before writing.
bool IsDangerousElevatedTarget(const std::wstring& target);

// Write the pending payload and fill *ticket with its nonce/digest.
// request_id must be non-zero. Fails (writing nothing) for dangerous
// targets or when randomness is unavailable.
bool WriteElevatedPending(const std::wstring& target, const std::wstring& text,
                          unsigned request_id, ElevatedPendingTicket* ticket);
bool ClearElevatedPending();
void PurgeOrphanElevatedPending();

// Elevated relaunch consumer: claim the pending file exactly once, verify
// it against the ticket from the command line (request_id/nonce/digest,
// 120s freshness, target match, dangerous-target refusal), then write.
// Returns false without touching the pending file when the current
// process is not elevated or the ticket itself is malformed; once a
// well-formed elevated consume starts, the pending request is burned
// whether validation/write succeeds or fails (retry re-creates it).
bool ConsumeElevatedPending(const std::wstring& target,
                            const ElevatedPendingTicket& ticket);

// ShellExecuteW("runas") deskNote.exe --elevated-save[-reopen] "<target>"
// <request_id> <nonce> <digest>.
// reopen=true asks the elevated helper to relaunch a normal DeskNote window
// with the saved target after the handoff completes.
bool RelaunchDeskNoteElevated(const std::wstring& target,
                              const ElevatedPendingTicket& ticket,
                              bool reopen = false);

// True when current process runs with elevated (admin) token.
bool IsCurrentProcessElevated();

// True when last CreateFile/Write failed with ERROR_ACCESS_DENIED (or share).
bool LastWriteWasAccessDenied();

// Write raw bytes to path. Sets LastWriteWasAccessDenied on fail.
bool WriteFileBytes(const std::wstring& path, const void* data, size_t size);
