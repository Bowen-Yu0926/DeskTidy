#pragma once

// Shared save-failure toast drain for the three processes (AUDIT5 part1).
// AtomicWriteUtf8File queues failures in paths_util (throttled, pending
// until shown); each process calls this on its periodic tick — main on
// the watch timer, DeskNote/DeskTerm on their message-window timers —
// so a failure recorded in any process is reported by that process, and
// one swallowed by the throttle window is re-reported by a later tick
// instead of never. Header-only inline: the three callers already link
// paths_util + i18n + toast.

#include "i18n.h"
#include "paths_util.h"
#include "toast.h"

#include <string>

// Shows at most one toast; returns true when one was shown.
inline bool DrainSaveFailureNoticeToast() {
  AtomicWriteFailure failure;
  if (!PollAtomicWriteFailureNotice(&failure)) {
    return false;
  }
  const size_t slash = failure.path.find_last_of(L"\\/");
  const std::wstring name = slash == std::wstring::npos
                                ? failure.path
                                : failure.path.substr(slash + 1);
  switch (failure.kind) {
    case lifeguard::SaveFailureKind::SettingsFailed:
      ShowToastTimed(Tr("toast_settings_save_failed"), 8000);
      break;
    case lifeguard::SaveFailureKind::BackupDegraded:
      // The save itself succeeded; only the .bak refresh failed. Say
      // so distinctly — "save failed" here would be a lie and would
      // send the user hunting for lost changes that are not lost.
      ShowToastTimed(TrFmt("toast_backup_degraded", name), 8000);
      break;
    case lifeguard::SaveFailureKind::WriteFailed:
      ShowToastTimed(TrFmt("toast_save_failed_disk", name), 8000);
      break;
  }
  return true;
}
