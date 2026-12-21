#pragma once

#include <Windows.h>

#include <string>
#include <vector>

// Toggle ffmpeg gdigrab recording. Shows a REC badge (pause / stop).
bool ToggleScreenRecord(HWND owner);
// Enumerate system audio-capture (microphone) devices via DirectShow, for the
// record config dialog (friendly names, never hand-typed).
std::vector<std::wstring> ListAudioCaptureDevices();
bool IsScreenRecording();
// Cheap: true when ffmpeg handle or pause state may need a poll (no Wait).
bool ScreenRecordSessionLive();
bool IsScreenRecordPaused();
void PauseScreenRecord(bool pause);
void StopScreenRecord();
// Theme linkage: repaint open REC badge/border windows with the current
// six-theme palette (they read theme_surface in Paint but nothing
// invalidated them on a theme switch).
void RefreshScreenRecordTheme();
// P1-25 + audit #16: after a crash, recover an orphan recording from
// screen_record_state.json (terminate a still-live orphan ffmpeg, then
// remux/merge its segments). ASYNC: the ffmpeg waits run on a background
// thread, so startup / the record hotkey never block on them. Completion is
// reported by toast ("已恢复上次录制：…" / "上次录制恢复失败，分段已保留：…").
// Returns false in all cases — false means "not recovered (yet)"; callers
// must not claim the file is saved based on this return value. Duplicate
// calls while a recovery is running are no-ops, and starting a new
// recording is refused (with a toast) until recovery finishes.
bool AdoptOrphanScreenRecord();
// P1-25 + audit #16: startup recovery — same async contract as
// AdoptOrphanScreenRecord. Wired from App::Init.
bool RecoverInterruptedRecording();
// True while a background crash-recovery is running.
// Reap any in-flight ffmpeg at process exit: finalize + merge (keep files),
// clear state. Never silently delete recoverable segments (P1-25). If a
// background recovery is still running, it is abandoned without joining
// (shutdown must not wait on ffmpeg): the state file and segments are kept
// and the next launch retries the recovery.
void ReapScreenRecordOnExit();
