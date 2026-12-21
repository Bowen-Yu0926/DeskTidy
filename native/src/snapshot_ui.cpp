#include "snapshot_ui.h"

#include "i18n.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "prompt_text.h"
#include "snapshot.h"
#include "toast.h"

#include <Windows.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

struct Ctx {
  std::vector<SnapshotInfo> list;
  // Structured preview cards, parallel to list. Geometry/meta only
  // (render_thumbs=false): the dialog paints the same desktop schematic
  // as the settings snapshot page, without icon PNG encoding.
  std::vector<SnapshotCardData> cards;
  AppState* applied = nullptr;
  std::wstring* applied_path = nullptr;
  bool restored = false;
  int sel = -1;
};

void EnsureCards(Ctx* ctx) {
  if (ctx->cards.size() == ctx->list.size()) {
    return;
  }
  ctx->cards.clear();
  ctx->cards.reserve(ctx->list.size());
  SnapshotCardOptions opts;
  opts.render_thumbs = false;
  for (const auto& info : ctx->list) {
    ctx->cards.push_back(BuildSnapshotCard(info, opts));
  }
}

// Same item shape the settings page consumes (settings_window.cpp
// snapshots[]): name/meta/focus_page/work size/page_names/preview boxes/
// free icons, minus pin/icon thumbs. Keep the two in step so the manager
// preview and the settings preview stay one language.
void AppendCardJson(std::wstring* json, const SnapshotInfo& info,
                    const SnapshotCardData& card) {
  *json += L"{\"name\":\"";
  *json += MistJsonEscape(info.name);
  *json += L"\",\"meta\":\"";
  *json += MistJsonEscape(card.meta);
  *json += L"\",\"focus_page\":";
  *json += std::to_wstring(card.focus_page);
  *json += L",\"work_w\":";
  *json += std::to_wstring(card.work_w);
  *json += L",\"work_h\":";
  *json += std::to_wstring(card.work_h);
  *json += L",\"page_names\":[";
  for (size_t p = 0; p < card.page_names.size(); ++p) {
    if (p) {
      *json += L',';
    }
    *json += L'"';
    *json += MistJsonEscape(card.page_names[p]);
    *json += L'"';
  }
  *json += L"],\"preview\":[";
  for (size_t j = 0; j < card.boxes.size(); ++j) {
    if (j) {
      *json += L',';
    }
    const auto& b = card.boxes[j];
    *json += L"{\"title\":\"";
    *json += MistJsonEscape(b.title);
    *json += L"\",\"x\":";
    *json += std::to_wstring(b.x);
    *json += L",\"y\":";
    *json += std::to_wstring(b.y);
    *json += L",\"w\":";
    *json += std::to_wstring(b.w);
    *json += L",\"h\":";
    *json += std::to_wstring(b.h);
    *json += L",\"page\":";
    *json += std::to_wstring(b.page);
    *json += L",\"style_id\":\"";
    *json += MistJsonEscape(WidenUtf8(b.style_id));
    *json += L"\",\"collapsed\":";
    *json += b.collapsed ? L"true" : L"false";
    *json += L",\"icon_count\":";
    *json += std::to_wstring(b.icon_count);
    *json += L'}';
  }
  *json += L"],\"icons\":[";
  for (size_t k = 0; k < card.icons.size(); ++k) {
    if (k) {
      *json += L',';
    }
    *json += L"{\"x\":";
    *json += std::to_wstring(card.icons[k].x);
    *json += L",\"y\":";
    *json += std::to_wstring(card.icons[k].y);
    *json += L'}';
  }
  *json += L"]}";
}

std::wstring BuildState(Ctx* ctx) {
  EnsureCards(ctx);
  if (ctx->list.empty()) {
    ctx->sel = -1;
  } else if (ctx->sel < 0 || ctx->sel >= static_cast<int>(ctx->list.size())) {
    ctx->sel = 0;
  }
  std::wstring json = L"{\"type\":\"state\",\"sel\":";
  json += std::to_wstring(ctx->sel);
  // Empty-state copy comes from i18n (snap_empty) so the dialog's empty
  // panel is reachable and localised instead of a dead HTML branch.
  json += L",\"empty_hint\":\"";
  json += MistJsonEscape(Tr("snap_empty"));
  json += L"\",\"items\":[";
  for (size_t i = 0; i < ctx->list.size(); ++i) {
    if (i) {
      json += L',';
    }
    AppendCardJson(&json, ctx->list[i], ctx->cards[i]);
  }
  json += L"]}";
  return json;
}

}  // namespace

bool ManageSnapshotsDialog(HWND owner, AppState* applied,
                           std::wstring* applied_path) {
  if (!applied) {
    return false;
  }
  Ctx ctx;
  ctx.list = ListSnapshots();
  ctx.applied = applied;
  ctx.applied_path = applied_path;
  // No snapshots: still open the manager so its empty state (with the
  // snap_empty guidance) is what the user sees, instead of a bare alert
  // that made the HTML empty branch unreachable.
  ctx.sel = ctx.list.empty() ? -1 : 0;

  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.user = &ctx;
  dlg.user_data_subdir = L"webview2-snapshot";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\snapshot.html");
  if (dlg.html_path.empty()) {
    MistAlert(owner, Tr("snap_title").c_str(), L"找不到 snapshot.html",
              MistMsgTone::Warn);
    return false;
  }
  dlg.build_state = [&ctx]() { return BuildState(&ctx); };
  // Nested Mist / MessageBox inside WebMessageReceived freezes — always defer.
  constexpr WPARAM kDeferRestore = 1;
  constexpr WPARAM kDeferDelete = 2;
  constexpr WPARAM kDeferRename = 3;
  bool defer_busy = false;
  dlg.on_deferred = [&](WPARAM op, LPARAM index_lp) {
    if (defer_busy) {
      return;
    }
    const int sel = static_cast<int>(index_lp);
    if (sel < 0 || sel >= static_cast<int>(ctx.list.size())) {
      return;
    }
    struct BusyGuard {
      bool& flag;
      ~BusyGuard() { flag = false; }
    } busy_guard{defer_busy};
    defer_busy = true;
    HWND parent = dlg.hwnd ? dlg.hwnd : owner;
    // 按值拷贝，防止模态嵌套消息循环期间列表变化导致悬垂引用
    const SnapshotInfo item = ctx.list[static_cast<size_t>(sel)];
    if (op == kDeferRestore) {
      const std::wstring ask =
          Tr("snap_restore_ask") + L"\n「" + item.name + L"」";
      if (!MistConfirm(parent, Tr("snap_restore_title").c_str(), ask.c_str(),
                       MistMsgTone::Warn)) {
        return;
      }
      // LoadSnapshotWithIcons backs the current layout up as a
      // 「恢复前」snapshot before overwriting (snapshot.cpp); a failed
      // backup aborts the restore there.
      std::wstring restore_error;
      if (!LoadSnapshotWithIcons(item.path, ctx.applied, &restore_error)) {
        MistAlert(parent, Tr("snap_title").c_str(),
                  restore_error.empty() ? Tr("snap_read_fail").c_str()
                                        : restore_error.c_str(),
                  MistMsgTone::Warn);
        return;
      }
      if (ctx.applied_path) {
        *ctx.applied_path = item.path;
      }
      ctx.restored = true;
      MistWebDialogClose(&dlg);
      return;
    }
    if (op == kDeferDelete) {
      const std::wstring ask =
          Tr("snap_delete_ask") + L"\n「" + item.name + L"」";
      if (!MistConfirm(parent, Tr("snap_delete_title").c_str(), ask.c_str(),
                       MistMsgTone::Danger)) {
        return;
      }
      if (DeleteSnapshot(item.path)) {
        int cur_idx = -1;
        for (size_t i = 0; i < ctx.list.size(); ++i) {
          if (ctx.list[i].path == item.path) {
            cur_idx = static_cast<int>(i);
            break;
          }
        }
        if (cur_idx >= 0) {
          ctx.list.erase(ctx.list.begin() + cur_idx);
          if (cur_idx < static_cast<int>(ctx.cards.size())) {
            ctx.cards.erase(ctx.cards.begin() + cur_idx);
          }
        }
        // Deleting the last snapshot lands on the empty state instead of
        // closing the manager under the user.
        ctx.sel = ctx.list.empty()
                      ? -1
                      : std::min(sel, static_cast<int>(ctx.list.size()) - 1);
        MistWebDialogPushState(&dlg);
      } else {
        MistAlert(parent, Tr("snap_title").c_str(),
                  Tr("snap_delete_fail").c_str(), MistMsgTone::Warn);
      }
      return;
    }
    if (op == kDeferRename) {
      // Deferred: Mist prompt is OK (not on WebMessageReceived stack).
      const std::wstring nv =
          PromptText(parent, L"重命名快照", L"新名称", item.name);
      if (nv.empty() || nv == item.name) {
        return;
      }
      if (!RenameSnapshot(item.path, nv)) {
        MistAlert(parent, L"重命名快照", L"重命名快照失败，请检查名称是否有效或被占用。",
                  MistMsgTone::Warn);
        return;
      }
      ctx.list = ListSnapshots();
      ctx.cards.clear();
      // Keep the renamed snapshot selected (a collision suffix may have
      // changed the final name; fall back to the first entry then).
      ctx.sel = 0;
      for (size_t i = 0; i < ctx.list.size(); ++i) {
        if (ctx.list[i].name == nv) {
          ctx.sel = static_cast<int>(i);
          break;
        }
      }
      MistWebDialogPushState(&dlg);
    }
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"select") {
      const int next = MistJsonIntField(json, L"index", ctx.sel);
      if (next >= 0 && next < static_cast<int>(ctx.list.size())) {
        ctx.sel = next;
      }
      return false;
    }
    if (id == L"restore" || id == L"delete" || id == L"rename") {
      const int sel = MistJsonIntField(json, L"index", ctx.sel);
      if (!dlg.hwnd || sel < 0 || sel >= static_cast<int>(ctx.list.size())) {
        return false;
      }
      WPARAM op = kDeferRestore;
      if (id == L"delete") {
        op = kDeferDelete;
      } else if (id == L"rename") {
        op = kDeferRename;
      }
      PostMessageW(dlg.hwnd, WM_APP + 81, op, static_cast<LPARAM>(sel));
      return false;
    }
    if (id == L"close") {
      return true;
    }
    return false;
  };

  MistWebDialogRun(&dlg, Tr("snap_mgr_title").c_str(), 720, 520);
  return ctx.restored;
}
