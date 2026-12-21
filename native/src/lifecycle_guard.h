#pragma once

// Header-only pure logic for the AUDIT4 core batch: IPC send outcomes,
// shutdown idempotence / join budgets, and save-failure toast throttling.
// No Win32 dependency so it unit-tests headless on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_lifecycle_guard.cpp
// The Win32 glue (SendMessageTimeout, WaitForSingleObject, ShowToast)
// lives in cli_ipc.cpp / desknote_launch.cpp / deskterm_launch.cpp /
// app.cpp; this header only decides what a result means.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lifeguard {

// ---- IPC send outcome ----------------------------------------------------
// SendMessageTimeoutW returning non-zero only means the receiver's window
// proc ran; the receiver's verdict is the result value (TRUE = accepted,
// FALSE = rejected: bad/rotated token, oversize payload, action not on
// the whitelist). The three senders used to ignore the verdict, so a
// rejected action was reported as delivered (AUDIT4 P1-1).
enum class IpcOutcome {
  Accepted,          // receiver returned TRUE (action queued/executed)
  Rejected,          // receiver returned FALSE (definitely NOT executed)
  NoReceiver,        // no IPC window / no token to envelope with
  Oversize,          // payload exceeds the receiver cap; never sent
  TimeoutAmbiguous,  // send timed out: receiver may still execute it
  SendFailed,        // SendMessageTimeout failed for another reason
};

// Receiver-side WM_COPYDATA cap (ipc_guard.h DecodeAuthenticatedAction).
inline constexpr size_t kIpcMaxPayloadChars = 16384;
// "DTIPC1:" + 64 hex token chars + '\n' envelope overhead.
inline constexpr size_t kIpcEnvelopeChars = 7 + 64 + 1;

inline bool IpcActionFits(size_t action_chars) {
  return action_chars + kIpcEnvelopeChars <= kIpcMaxPayloadChars;
}

// Classify one SendMessageTimeoutW call. `send_ok` is the API return
// (non-zero = message processed), `result` the receiver's return value,
// `last_error` GetLastError() captured immediately after a failed call
// (ERROR_TIMEOUT = 1460 when the receiver did not answer in time).
inline IpcOutcome ClassifyIpcSend(bool send_ok, uintptr_t result,
                                  unsigned long last_error) {
  if (send_ok) {
    return result != 0 ? IpcOutcome::Accepted : IpcOutcome::Rejected;
  }
  if (last_error == 1460 /*ERROR_TIMEOUT*/) {
    return IpcOutcome::TimeoutAmbiguous;
  }
  return IpcOutcome::SendFailed;
}

inline bool IpcDelivered(IpcOutcome outcome) {
  return outcome == IpcOutcome::Accepted;
}

// Retry policy for second-instance forwarding loops. Only outcomes where
// the action provably did not run may be retried: Rejected (receiver
// refused it — e.g. token file rotated mid-startup, a fresh envelope may
// pass) and NoReceiver (target still starting). TimeoutAmbiguous must
// NEVER be retried: the receiver queues actions asynchronously now, but
// a timed-out send may still be delivered by the OS, and re-sending
// would execute e.g. --open twice (AUDIT4 P1-2). Oversize never fits.
inline bool IpcShouldRetry(IpcOutcome outcome) {
  return outcome == IpcOutcome::Rejected ||
         outcome == IpcOutcome::NoReceiver;
}

// Total wall-clock budget for a forwarding retry loop, so a wedged
// receiver cannot block the caller for attempts x per-send timeout
// (was 40 x 4s = ~160s). `elapsed_ms` is measured by the caller.
inline constexpr uint64_t kIpcRetryBudgetMs = 3000;
inline bool IpcRetryBudgetLeft(uint64_t elapsed_ms) {
  return elapsed_ms < kIpcRetryBudgetMs;
}

// ---- Shutdown idempotence -------------------------------------------------
// WM_ENDSESSION runs App::Shutdown() synchronously; destroying the
// message window posts WM_QUIT, Run() returns and main() calls Shutdown()
// again. Without a latch the second pass persisted the already-cleared
// fence list over the good layout (and then its .bak). First caller wins.
class ShutdownOnce {
 public:
  // True exactly once (the caller that must run teardown).
  bool Claim() { return !done_.exchange(true, std::memory_order_acq_rel); }
  bool claimed() const { return done_.load(std::memory_order_acquire); }

 private:
  std::atomic<bool> done_{false};
};

// ---- Bounded join budget ---------------------------------------------------
// Exit joins share one deadline instead of each worker getting its own
// full timeout serially (relay 5s + N workers x 2s + unbounded icon /
// merge joins could outlast the logoff kill window, with persist queued
// behind them). AllocateWaitMs hands each join at most `per_join_cap_ms`
// and never past the shared deadline.
inline uint32_t AllocateWaitMs(uint64_t now_ms, uint64_t deadline_ms,
                               uint32_t per_join_cap_ms) {
  if (now_ms >= deadline_ms) return 0;
  const uint64_t left = deadline_ms - now_ms;
  return left < per_join_cap_ms ? static_cast<uint32_t>(left)
                                : per_join_cap_ms;
}

// Shutdown join budgets (persist runs BEFORE any of these).
inline constexpr uint32_t kRelayJoinMs = 2000;    // select ticks at 200ms
inline constexpr uint32_t kWorkersJoinMs = 3000;  // shared across workers
inline constexpr uint32_t kWorkerJoinCapMs = 2000;
inline constexpr uint32_t kIconWorkerJoinMs = 1500;
inline constexpr uint32_t kRecordMergeJoinMs = 8000;

// ---- Save-failure notice throttle ------------------------------------------
// Disk-full / read-only failures used to be silent for every Save* except
// prefs. Notice at most once per interval (per process) so drag-save
// storms cannot spam toasts, but a later distinct failure still surfaces.
class NoticeThrottle {
 public:
  explicit NoticeThrottle(uint64_t interval_ms) : interval_ms_(interval_ms) {}
  // True when a notice may be shown at `now_ms` (and records it).
  bool ShouldNotify(uint64_t now_ms) {
    if (last_ms_ != 0 && now_ms >= last_ms_ &&
        now_ms - last_ms_ < interval_ms_) {
      return false;
    }
    last_ms_ = now_ms == 0 ? 1 : now_ms;
    return true;
  }

 private:
  uint64_t interval_ms_;
  uint64_t last_ms_ = 0;
};

inline constexpr uint64_t kSaveFailureNoticeIntervalMs = 60000;

// ---- Save-failure notice queue (AUDIT5 part1) ------------------------------
// The throttle above alone loses notices: the drain consumed the pending
// failure first and only then asked the throttle, so a failure inside the
// 60s window was dropped and never re-reported if no newer failure came.
// This queue keeps every distinct file's failure pending until a drain
// actually shows it: Poll() inside the window returns false WITHOUT
// consuming, and the periodic drain (watch tick / per-process timer)
// re-reports once the window elapses. Same-path repeats merge (latest
// error wins, count accumulates) so a drag-save storm stays one entry;
// distinct files are reported one per window in first-failure order,
// except that a real write failure always jumps ahead of a mere
// backup-degraded notice (the main file DID save in that case).
enum class SaveFailureKind {
  WriteFailed,     // main file could not be written
  SettingsFailed,  // prefs save refused/failed (settings-specific wording)
  BackupDegraded,  // main file saved, .bak promotion failed (AUDIT5 P1-3)
};

struct SaveFailureNotice {
  std::wstring path;
  unsigned long error = 0;
  SaveFailureKind kind = SaveFailureKind::WriteFailed;
  unsigned count = 0;  // merged repeats of the same path
};

class SaveFailureNoticeQueue {
 public:
  explicit SaveFailureNoticeQueue(uint64_t interval_ms)
      : interval_ms_(interval_ms) {}

  void Record(const std::wstring& path, unsigned long error,
              SaveFailureKind kind) {
    for (auto& entry : pending_) {
      if (entry.path == path) {
        entry.error = error;
        ++entry.count;
        // Keep the most severe kind seen for this path: a settings or
        // backup notice must not mask an actual write failure, and a
        // later write failure upgrades an earlier degraded notice.
        if (Severity(kind) > Severity(entry.kind)) {
          entry.kind = kind;
        }
        return;
      }
    }
    if (pending_.size() >= kMaxPending) {
      // Bounded memory over completeness: the log already has every
      // failure. Evict the oldest degraded notice first; if none, drop
      // the new entry rather than an unreported write failure.
      for (size_t i = 0; i < pending_.size(); ++i) {
        if (pending_[i].kind == SaveFailureKind::BackupDegraded) {
          pending_.erase(pending_.begin() + static_cast<long>(i));
          break;
        }
      }
      if (pending_.size() >= kMaxPending) {
        return;
      }
    }
    pending_.push_back(SaveFailureNotice{path, error, kind, 1});
  }

  // True when a notice may be shown at `now_ms`; the notice is removed
  // and the throttle window restarts. False leaves everything pending
  // for a later drain (the re-report path).
  bool Poll(uint64_t now_ms, SaveFailureNotice* out) {
    if (pending_.empty()) {
      return false;
    }
    if (last_ms_ != 0 && now_ms >= last_ms_ &&
        now_ms - last_ms_ < interval_ms_) {
      return false;
    }
    size_t pick = 0;
    for (size_t i = 0; i < pending_.size(); ++i) {
      if (pending_[i].kind != SaveFailureKind::BackupDegraded) {
        pick = i;
        break;
      }
    }
    if (out) {
      *out = pending_[pick];
    }
    pending_.erase(pending_.begin() + static_cast<long>(pick));
    last_ms_ = now_ms == 0 ? 1 : now_ms;
    return true;
  }

  size_t pending_count() const { return pending_.size(); }

 private:
  static int Severity(SaveFailureKind kind) {
    switch (kind) {
      case SaveFailureKind::WriteFailed:
        return 2;
      case SaveFailureKind::SettingsFailed:
        return 1;
      case SaveFailureKind::BackupDegraded:
        return 0;
    }
    return 0;
  }

  static constexpr size_t kMaxPending = 16;
  uint64_t interval_ms_;
  uint64_t last_ms_ = 0;
  std::vector<SaveFailureNotice> pending_;
};

// ---- Cross-process session-file mutex name (AUDIT5 P1-1) -------------------
// Main / DeskNote / DeskTerm share one session file; its read-compare-write
// critical sections need a named mutex, not just the in-process one. The
// name is keyed by the session file's path so a portable copy and an
// installed copy (different data dirs) do not serialise against each
// other, while the three sibling processes of one install — which resolve
// the identical path — always agree. Case and slash direction are folded
// (Windows paths); FNV-1a over the folded UTF-16 code units.
inline std::wstring SessionMutexNameForPath(const std::wstring& path) {
  uint64_t hash = 14695981039346656037ull;  // FNV-1a offset basis
  for (wchar_t ch : path) {
    wchar_t c = ch;
    if (c == L'/') {
      c = L'\\';
    } else if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    hash ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
    hash *= 1099511628211ull;  // FNV prime
  }
  static constexpr wchar_t kHex[] = L"0123456789abcdef";
  std::wstring name = L"Local\\DeskTidySessionFile-";
  for (int shift = 60; shift >= 0; shift -= 4) {
    name.push_back(kHex[(hash >> shift) & 0xF]);
  }
  return name;
}

// True when `json` has a top-level-ish `"field": [ ... ]` array with at
// least one element. Defence-in-depth for the logoff layout loss: an
// empty in-memory fence list must never overwrite a non-empty on-disk
// layout, even if some future teardown path persists twice.
inline bool JsonArrayFieldNonEmpty(const std::string& json,
                                   const char* field) {
  const std::string needle = std::string("\"") + field + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos) return false;
  pos = json.find('[', pos + needle.size());
  if (pos == std::string::npos) return false;
  ++pos;
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  return pos < json.size() && json[pos] != ']';
}

}  // namespace lifeguard
