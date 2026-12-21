// Pure-logic tests for the AUDIT4 core batch guards:
// lifecycle_guard.h (IPC outcomes/retry, shutdown latch, join budgets,
// save-failure throttle, empty-layout defence) and
// vault_refresh_guard.h (ISO-8601 parse + refresh decision).
// No Win32 dependency, runs on Linux and Windows CI:
//   g++ -std=c++17 -I native/src native/tests/test_lifecycle_guard.cpp
#include "lifecycle_guard.h"
#include "vault_refresh_guard.h"

#include <cstdio>
#include <set>
#include <string>
#include <vector>

namespace {
int g_failures = 0;
int g_checks = 0;
void Check(bool cond, const char* what) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}
using namespace lifeguard;
}  // namespace

int main() {
  // --- IPC outcome classification (AUDIT4 P1-1) ---
  Check(ClassifyIpcSend(true, 1, 0) == IpcOutcome::Accepted,
        "receiver TRUE = accepted");
  Check(ClassifyIpcSend(true, 0, 0) == IpcOutcome::Rejected,
        "receiver FALSE = rejected, not success");
  Check(ClassifyIpcSend(false, 0, 1460) == IpcOutcome::TimeoutAmbiguous,
        "ERROR_TIMEOUT = ambiguous");
  Check(ClassifyIpcSend(false, 0, 5) == IpcOutcome::SendFailed,
        "other send failure");
  Check(IpcDelivered(IpcOutcome::Accepted), "accepted delivered");
  Check(!IpcDelivered(IpcOutcome::Rejected), "rejected not delivered");
  Check(!IpcDelivered(IpcOutcome::TimeoutAmbiguous),
        "timeout not delivered");
  Check(!IpcDelivered(IpcOutcome::Oversize), "oversize not delivered");

  // Retry only provably-not-executed outcomes (AUDIT4 P1-2).
  Check(IpcShouldRetry(IpcOutcome::Rejected), "retry rejected");
  Check(IpcShouldRetry(IpcOutcome::NoReceiver), "retry no receiver");
  Check(!IpcShouldRetry(IpcOutcome::TimeoutAmbiguous),
        "never retry ambiguous timeout (double delivery)");
  Check(!IpcShouldRetry(IpcOutcome::Oversize), "never retry oversize");
  Check(!IpcShouldRetry(IpcOutcome::Accepted), "never retry accepted");
  Check(IpcRetryBudgetLeft(0) && IpcRetryBudgetLeft(kIpcRetryBudgetMs - 1),
        "retry budget left");
  Check(!IpcRetryBudgetLeft(kIpcRetryBudgetMs), "retry budget exhausted");

  // Payload cap includes the token envelope.
  Check(IpcActionFits(kIpcMaxPayloadChars - kIpcEnvelopeChars),
        "action exactly at cap fits");
  Check(!IpcActionFits(kIpcMaxPayloadChars - kIpcEnvelopeChars + 1),
        "action one over cap rejected");
  Check(IpcActionFits(6), "--focus fits");

  // --- Shutdown latch (AUDIT4 P0) ---
  {
    ShutdownOnce once;
    Check(!once.claimed(), "shutdown not claimed initially");
    Check(once.Claim(), "first shutdown claims");
    Check(once.claimed(), "shutdown claimed after first");
    Check(!once.Claim(), "second shutdown (ENDSESSION+main) refused");
    Check(!once.Claim(), "third shutdown refused");
  }

  // --- Join budget allocation ---
  Check(AllocateWaitMs(0, 3000, 2000) == 2000, "join capped per worker");
  Check(AllocateWaitMs(2500, 3000, 2000) == 500,
        "join limited by shared deadline");
  Check(AllocateWaitMs(3000, 3000, 2000) == 0, "deadline reached = no wait");
  Check(AllocateWaitMs(4000, 3000, 2000) == 0, "past deadline = no wait");
  Check(kRelayJoinMs > 0 && kWorkersJoinMs > 0 && kIconWorkerJoinMs > 0 &&
            kRecordMergeJoinMs > 0,
        "all exit joins bounded");

  // --- Save-failure notice throttle ---
  {
    NoticeThrottle throttle(kSaveFailureNoticeIntervalMs);
    Check(throttle.ShouldNotify(1000), "first failure notifies");
    Check(!throttle.ShouldNotify(2000), "storm suppressed");
    Check(!throttle.ShouldNotify(1000 + kSaveFailureNoticeIntervalMs - 1),
          "still suppressed inside interval");
    Check(throttle.ShouldNotify(1000 + kSaveFailureNoticeIntervalMs),
          "notifies again after interval");
  }

  // --- Save-failure notice queue: throttled notices re-report ---
  {
    SaveFailureNoticeQueue q(kSaveFailureNoticeIntervalMs);
    SaveFailureNotice out;
    Check(!q.Poll(1000, &out), "empty queue polls false");
    q.Record(L"C:\\data\\layout.json", 112, SaveFailureKind::WriteFailed);
    Check(q.Poll(1000, &out) && out.path == L"C:\\data\\layout.json",
          "first failure reported immediately");
    // Second distinct failure inside the window: not consumed.
    q.Record(L"C:\\data\\rules.json", 112, SaveFailureKind::WriteFailed);
    Check(!q.Poll(2000, &out), "throttled poll reports nothing");
    Check(q.pending_count() == 1, "throttled failure stays pending");
    // No newer failure arrives; a later drain still re-reports it.
    Check(!q.Poll(1000 + kSaveFailureNoticeIntervalMs - 1, &out),
          "still throttled just inside window");
    Check(q.Poll(1000 + kSaveFailureNoticeIntervalMs, &out) &&
              out.path == L"C:\\data\\rules.json",
          "throttled failure re-reported after window");
    Check(q.pending_count() == 0, "queue drained after re-report");
  }
  {
    // Same-path repeats merge; most severe kind wins both ways.
    SaveFailureNoticeQueue q(kSaveFailureNoticeIntervalMs);
    SaveFailureNotice out;
    q.Record(L"C:\\data\\app_prefs.json", 5,
             SaveFailureKind::WriteFailed);
    q.Record(L"C:\\data\\app_prefs.json", 5,
             SaveFailureKind::SettingsFailed);
    Check(q.pending_count() == 1, "same path merges into one notice");
    Check(q.Poll(1000, &out) && out.count == 2 &&
              out.kind == SaveFailureKind::WriteFailed,
          "merged notice keeps write-failed kind and count");
    q.Record(L"C:\\data\\layout.json", 112,
             SaveFailureKind::BackupDegraded);
    q.Record(L"C:\\data\\layout.json", 112, SaveFailureKind::WriteFailed);
    Check(q.Poll(1000 + kSaveFailureNoticeIntervalMs, &out) &&
              out.kind == SaveFailureKind::WriteFailed,
          "later write failure upgrades degraded notice");
  }
  {
    // Distinct files: one per window, write failure before degraded.
    SaveFailureNoticeQueue q(kSaveFailureNoticeIntervalMs);
    SaveFailureNotice out;
    q.Record(L"C:\\data\\a.json", 112, SaveFailureKind::BackupDegraded);
    q.Record(L"C:\\data\\b.json", 112, SaveFailureKind::WriteFailed);
    q.Record(L"C:\\data\\c.json", 112, SaveFailureKind::WriteFailed);
    Check(q.Poll(1000, &out) && out.path == L"C:\\data\\b.json",
          "write failure jumps ahead of degraded notice");
    Check(q.Poll(1000 + kSaveFailureNoticeIntervalMs, &out) &&
              out.path == L"C:\\data\\c.json",
          "next distinct failure next window");
    Check(q.Poll(1000 + 2 * kSaveFailureNoticeIntervalMs, &out) &&
              out.path == L"C:\\data\\a.json" &&
              out.kind == SaveFailureKind::BackupDegraded,
          "degraded notice still reported last, not dropped");
  }

  // --- Cross-process session mutex name ---
  {
    const std::wstring a = SessionMutexNameForPath(
        L"C:\\Users\\u\\AppData\\Local\\DeskTidyNative\\"
        L"account_vault_session.json");
    Check(a == SessionMutexNameForPath(
                   L"c:/users/u/appdata/local/desktidynative/"
                   L"ACCOUNT_VAULT_SESSION.JSON"),
          "session mutex name folds case and slashes");
    Check(a.rfind(L"Local\\DeskTidySessionFile-", 0) == 0,
          "session mutex name is Local-scoped");
    Check(a != SessionMutexNameForPath(
                   L"D:\\portable\\data\\account_vault_session.json"),
          "different data dir gets a different session mutex");
  }

  // --- Empty-layout defence ---
  Check(JsonArrayFieldNonEmpty("{\"fences\": [{\"id\":\"a\"}]}", "fences"),
        "non-empty fences detected");
  Check(JsonArrayFieldNonEmpty("{\"fences\":[\n {\"id\":\"a\"}\n]}", "fences"),
        "non-empty fences with whitespace");
  Check(!JsonArrayFieldNonEmpty("{\"fences\": []}", "fences"),
        "empty fences not non-empty");
  Check(!JsonArrayFieldNonEmpty("{\"fences\":[\n]}", "fences"),
        "empty fences multiline");
  Check(!JsonArrayFieldNonEmpty("{\"pages\": [\"x\"]}", "fences"),
        "missing field");
  Check(!JsonArrayFieldNonEmpty("", "fences"), "empty json");

  // --- Vault refresh: ISO-8601 parsing ---
  using namespace vaultrefresh;
  Check(ParseIso8601Utc("1970-01-01T00:00:00Z") == 0, "epoch parses");
  Check(ParseIso8601Utc("1970-01-02T00:00:00.000Z") == 86400,
        "fractional seconds");
  Check(ParseIso8601Utc("2026-12-21 00:00:00") ==
            ParseIso8601Utc("2026-12-21T00:00:00Z"),
        "space separator = UTC");
  Check(ParseIso8601Utc("2026-12-21T08:00:00+08:00") ==
            ParseIso8601Utc("2026-12-21T00:00:00Z"),
        "explicit offset honoured");
  Check(ParseIso8601Utc("2024-02-29T12:00:00Z") -
                ParseIso8601Utc("2024-02-28T12:00:00Z") ==
            86400,
        "leap day arithmetic");
  Check(ParseIso8601Utc("") == -1, "empty rejected");
  Check(ParseIso8601Utc("not-a-date") == -1, "garbage rejected");
  Check(ParseIso8601Utc("2026-13-01T00:00:00Z") == -1, "month 13 rejected");
  Check(ParseIso8601Utc("2026-12-21T25:00:00Z") == -1, "hour 25 rejected");
  Check(ParseIso8601Utc("2026-12-21") == -1, "date only rejected");

  // --- Vault refresh decision ---
  {
    const int64_t now = ParseIso8601Utc("2026-12-21T00:00:00Z");
    Check(DecideRefresh(false, now, "", "") == RefreshDecision::NotLoggedIn,
          "no token = nothing to refresh");
    Check(DecideRefresh(true, now, "", "") == RefreshDecision::ProbeMe,
          "legacy session probes /me");
    Check(DecideRefresh(true, now, "2027-01-20T00:00:00Z",
                        "2027-01-13T00:00:00Z") == RefreshDecision::NotDue,
          "fresh 30-day token not due");
    Check(DecideRefresh(true, now, "2026-12-27T00:00:00Z", "") ==
              RefreshDecision::Due,
          "inside 7-day window due");
    Check(DecideRefresh(true, now, "2027-01-20T00:00:00Z",
                        "2026-12-21T00:00:00Z") == RefreshDecision::Due,
          "refreshAfter reached due");
    Check(DecideRefresh(true, now, "garbage", "") ==
              RefreshDecision::ProbeMe,
          "unparseable expiry probes, never assumed expired");
    Check(DecideRefresh(true, now, "", "2027-01-13T00:00:00Z") ==
              RefreshDecision::NotDue,
          "future refreshAfter alone = not due");
    Check(RefreshRetryDelaySec(now, "2027-01-20T00:00:00Z") ==
              kRefreshRetrySec,
          "normal retry delay");
    Check(RefreshRetryDelaySec(now, "2026-12-21T12:00:00Z") ==
              kRefreshRetryUrgentSec,
          "urgent retry near expiry");
    Check(RefreshRetryDelaySec(now, "") == kRefreshRetrySec,
          "unknown expiry normal retry");
  }

  std::printf("%s: %d checks, %d failures\n", g_failures ? "FAIL" : "PASS",
              g_checks, g_failures);
  return g_failures ? 1 : 0;
}
