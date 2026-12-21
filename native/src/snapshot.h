#pragma once

#include "layout.h"

#include <Windows.h>

#include <string>
#include <vector>

struct SnapshotInfo {
  std::wstring name;
  std::wstring path;
};

struct SnapshotPreviewBox {
  std::wstring title;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  int page = 0;
  std::string style_id = "navy";
  bool collapsed = false;
  int icon_count = 0;  // pinned paths (virtual_items) in this fence
  // Small PNG data-URLs for in-fence pins (so thumbs show real icons).
  std::vector<std::string> pin_thumbs;
};

struct SnapshotPreviewIcon {
  int x = 0;
  int y = 0;
  // Optional PNG data-URL for free / shell icons on the schematic.
  std::string thumb;
};

struct SnapshotCardData {
  std::wstring name;
  std::wstring path;
  std::wstring meta;
  int focus_page = 0;
  // 快照保存时的工作区逻辑尺寸（用于放大预览 letterbox，避免扁分区竖向撑满）。
  int work_w = 0;
  int work_h = 0;
  // Page labels for preview pager (工作 / 文档 / …). Empty → derive from boxes.
  std::vector<std::wstring> page_names;
  std::vector<SnapshotPreviewBox> boxes;
  // Shell desktop icon positions from *.icons.json (schematic dots).
  std::vector<SnapshotPreviewIcon> icons;
};

std::wstring SnapshotDir();
// Default save name (today's timestamp, editable) — Python default_snapshot_name.
// 同名快照是否已存在（保存前据此弹覆盖确认；默认保存不覆盖、自动加后缀）。
bool SnapshotNameExists(const std::wstring& name);
// overwrite=true 时覆盖同名快照（调用方须先经用户确认），否则自动加后缀。
std::vector<SnapshotInfo> ListSnapshots();
// Non-destructive summary for UI cards (does not touch live layout file).

// Bounds the thumbnail work BuildSnapshotCard performs. Each thumb is an icon
// extract + GDI+ PNG encode + base64, so a settings list over many snapshots
// used to re-encode every thumb on the UI thread (seconds of stall).
struct SnapshotCardOptions {
  // false → geometry / meta only; pin_thumbs and icon thumbs stay empty
  // (the settings card renders placeholders). Skips all PNG encoding.
  bool render_thumbs = true;
  // Per-fence pin thumbs (was a fixed 24) and free-float thumbs (was 40).
  // Lower these when the snapshot list is long.
  size_t max_pin_thumbs = 24;
  size_t max_free_thumbs = 40;
};

SnapshotCardData BuildSnapshotCard(
    const SnapshotInfo& info,
    const SnapshotCardOptions& opts = SnapshotCardOptions{});

// Same card as BuildSnapshotCard but memoized by snapshot mtime: reopening the
// settings window no longer re-encodes every thumbnail. Only cards built WITH
// thumbs are cached — placeholder builds are cheap enough to redo, and caching
// them would freeze a thumb-less card forever (mtime never changes).
SnapshotCardData BuildSnapshotCardCached(const SnapshotInfo& info,
                                        const SnapshotCardOptions& opts);
// Last-write time of a snapshot json as a single comparable value
// (0 when the file is missing). Used to pick the most recent snapshots.
ULONGLONG SnapshotMtimeQuad(const std::wstring& path);
// error（可空）：失败原因的人读文案。恢复前先校验布局与 pins/floats/
// icons 三份 sidecar 结构，任一损坏都不触碰现行文件；校验通过后先
// 自动备份当前布局为「恢复前」快照，备份失败中止恢复。
bool LoadSnapshot(const std::wstring& path, AppState* out,
                  std::wstring* error = nullptr);
// Also capture Explorer icon positions alongside fence layout.
bool SaveSnapshotWithIcons(const AppState& state, const std::wstring& name,
                           bool overwrite = false);
// Load layout + pins only. Caller must ReloadFencesFromState then
// RestoreSnapshotShellIcons so RefreshDesktopIcons does not stomp positions.
bool LoadSnapshotWithIcons(const std::wstring& path, AppState* out,
                           std::wstring* error = nullptr);
bool RestoreSnapshotShellIcons(const std::wstring& path);
// Rename a snapshot (moves json + icons + pins sidecars). Returns false on
// invalid name or filesystem error. Name collisions get a numeric suffix.
bool RenameSnapshot(const std::wstring& path, const std::wstring& new_name);
bool DeleteSnapshot(const std::wstring& path);
