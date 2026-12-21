#include "page_folders.h"
#include "desktop_dblclick.h"

#include "log.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "prompt_text.h"
#include "toast.h"
#include "tools_misc.h"

#include <ShlObj.h>
#include <Shellapi.h>

#include <algorithm>
#include <sstream>

namespace {

std::wstring CfgPath() {
  return JoinPath(NativeDataDir(), L"page_folders.json");
}

StoreLoadedGuard g_page_folders_guard;

// complete=false：结构损坏/截断/条目缺 path，out 仅已读到部分。
bool ParsePageFoldersJson(const std::string& json,
                          std::vector<PageFolderItem>* out_items) {
  std::vector<PageFolderItem>& out = *out_items;
  out.clear();
  bool complete = JsonTextLooksComplete(json);
  size_t pos = 0;
  const size_t arr = json.find('[');
  if (arr == std::string::npos) {
    return false;
  }
  pos = arr + 1;
  while (true) {
    const size_t start = json.find('{', pos);
    if (start == std::string::npos) {
      break;
    }
    size_t end = std::string::npos;
    bool in_str = false;
    for (size_t i = start + 1; i < json.size(); ++i) {
      if (in_str) {
        if (json[i] == '\\' && i + 1 < json.size()) {
          ++i;
        } else if (json[i] == '"') {
          in_str = false;
        }
      } else {
        if (json[i] == '"') {
          in_str = true;
        } else if (json[i] == '}') {
          end = i;
          break;
        }
      }
    }
    if (end == std::string::npos) {
      complete = false;  // 半截条目（截断写入）
      break;
    }
    const std::string obj = json.substr(start, end - start + 1);
    pos = end + 1;
    auto field = [&](const char* key) -> std::string {
      const std::string needle = std::string("\"") + key + "\"";
      size_t p = obj.find(needle);
      if (p == std::string::npos) {
        return {};
      }
      const size_t colon = obj.find(':', p + needle.size());
      if (colon == std::string::npos) {
        return {};
      }
      p = obj.find('"', colon + 1);
      if (p == std::string::npos) {
        return {};
      }
      ++p;
      std::string v;
      while (p < obj.size() && obj[p] != '"') {
        if (obj[p] == '\\' && p + 1 < obj.size()) {
          ++p;
          switch (obj[p]) {
            case 'n':
              v.push_back('\n');
              break;
            case 'r':
              v.push_back('\r');
              break;
            case 't':
              v.push_back('\t');
              break;
            default:
              v.push_back(obj[p]);
              break;
          }
          ++p;
          continue;
        }
        v.push_back(obj[p++]);
      }
      return v;
    };
    PageFolderItem it;
    it.path = WidenUtf8(field("path"));
    it.name = WidenUtf8(field("name"));
    if (it.path.empty()) {
      complete = false;  // 缺 path 的条目读不出，保存不覆盖原文
      continue;
    }
    if (it.name.empty()) {
      const size_t slash = it.path.find_last_of(L"\\/");
      it.name = slash == std::wstring::npos ? it.path
                                            : it.path.substr(slash + 1);
    }
    out.push_back(std::move(it));
  }
  return complete;
}

}  // namespace

std::vector<PageFolderItem> LoadPageFolders() {
  // Portable → LocalAppData switches used to leave page_folders behind in
  // <exe>\data; adopt before the first read so settings/page-bar stay filled.
  AdoptOrphanPortableSidecarOnce();

  const std::wstring path = CfgPath();
  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    std::string bak;
    std::vector<PageFolderItem> bak_items;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty() &&
        ParsePageFoldersJson(bak, &bak_items)) {
      g_page_folders_guard.MarkLoaded(true);
      LogLine(L"[page_folders] main missing, restored from .bak");
      return bak_items;
    }
    g_page_folders_guard.MarkLoaded(true);  // 不存在 = 合法空
    return {};
  }
  std::vector<PageFolderItem> items;
  if (read && !json.empty() && ParsePageFoldersJson(json, &items)) {
    g_page_folders_guard.MarkLoaded(true);
    return items;
  }
  std::string bak;
  std::vector<PageFolderItem> bak_items;
  if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty() &&
      ParsePageFoldersJson(bak, &bak_items)) {
    g_page_folders_guard.MarkLoaded(true);
    LogLine(L"[page_folders] main corrupt, restored from .bak");
    return bak_items;
  }
  if (items.empty() && !bak.empty()) {
    ParsePageFoldersJson(bak, &items);
  }
  g_page_folders_guard.MarkLoaded(false);
  LogLine(L"[page_folders] page_folders.json incomplete, refusing overwrite");
  return items;
}

bool PageFoldersLoadedOk() { return g_page_folders_guard.loaded_ok(); }

bool SavePageFolders(const std::vector<PageFolderItem>& items, bool force) {
  if (!g_page_folders_guard.CanSave(force)) {
    LogLine(L"[page_folders] skip SavePageFolders: load was degraded");
    return false;
  }
  if (!force && g_page_folders_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(CfgPath())) {
    LogLine(L"[page_folders] skip SavePageFolders: disk corrupt, never "
            L"loaded");
    return false;
  }
  std::ostringstream out;
  out << "{\n  \"folders\": [\n";
  for (size_t i = 0; i < items.size(); ++i) {
    out << "    {\"name\":\"" << EscapeJsonUtf8(NarrowUtf8(items[i].name))
        << "\",\"path\":\"" << EscapeJsonUtf8(NarrowUtf8(items[i].path))
        << "\"}";
    if (i + 1 < items.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]\n}\n";
  const bool ok = AtomicWriteUtf8File(CfgPath(), out.str(), true, false, true);
  if (ok) {
    g_page_folders_guard.MarkSaved();
  }
  return ok;
}

namespace {

struct Ctx {
  std::vector<PageFolderItem> items;
  int sel = 0;
  bool dirty = false;
};

std::wstring BuildState(Ctx* ctx) {
  std::wstring json = L"{\"type\":\"state\",\"sel\":";
  json += std::to_wstring(ctx->sel);
  json += L",\"items\":[";
  for (size_t i = 0; i < ctx->items.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"{\"name\":\"";
    json += MistJsonEscape(ctx->items[i].name);
    json += L"\",\"path\":\"";
    json += MistJsonEscape(ctx->items[i].path);
    json += L"\"}";
  }
  json += L"]}";
  return json;
}

bool BrowseAddFolder(HWND owner, Ctx* ctx) {
  // Prefer the shared picker (same as record dir).
  const std::wstring path = BrowseFolderDialog(owner, L"选择文件夹");
  if (path.empty()) {
    return false;
  }
  PageFolderItem it;
  it.path = path;
  const size_t slash = it.path.find_last_of(L"\\/");
  it.name = slash == std::wstring::npos ? it.path : it.path.substr(slash + 1);
  // Called from on_deferred (off WebMessageReceived) — Mist prompt is safe.
  const std::wstring custom =
      PromptText(owner, L"分页文件夹", L"显示名称：", it.name);
  if (custom.empty()) {
    return false;
  }
  it.name = custom;
  ctx->items.push_back(std::move(it));
  ctx->sel = static_cast<int>(ctx->items.size()) - 1;
  ctx->dirty = true;
  return true;
}

bool PersistIfDirty(Ctx* ctx) {
  if (!ctx || !ctx->dirty) {
    return true;
  }
  if (!SavePageFolders(ctx->items)) {
    ShowToast(L"保存失败：分页文件夹文件损坏或磁盘不可写，未覆盖原文件");
    return false;
  }
  ctx->dirty = false;
  return true;
}

}  // namespace

void EditPageFoldersDialog(HWND owner) {
  Ctx ctx;
  ctx.items = LoadPageFolders();

  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.user_data_subdir = L"webview2-page-folders";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\page_folders.html");
  if (dlg.html_path.empty()) {
    MistAlert(owner, L"分页文件夹", L"找不到 page_folders.html",
              MistMsgTone::Warn);
    return;
  }
  dlg.build_state = [&ctx]() { return BuildState(&ctx); };
  // Leave WebMessageReceived before folder picker / rename (nested browse or
  // Mist prompt from that stack freezes the page-folders dialog).
  constexpr WPARAM kDeferAdd = 1;
  constexpr WPARAM kDeferRename = 2;
  bool defer_busy = false;
  dlg.on_deferred = [&](WPARAM op, LPARAM index_lp) {
    if (defer_busy) {
      return;
    }
    defer_busy = true;
    HWND parent = dlg.hwnd ? dlg.hwnd : owner;
    if (op == kDeferAdd) {
      if (BrowseAddFolder(parent, &ctx)) {
        PersistIfDirty(&ctx);
        MistWebDialogPushState(&dlg);
      }
      defer_busy = false;
      return;
    }
    if (op == kDeferRename) {
      const int index = static_cast<int>(index_lp);
      if (index >= 0 && index < static_cast<int>(ctx.items.size())) {
        const std::wstring target_path =
            ctx.items[static_cast<size_t>(index)].path;
        const std::wstring old_name =
            ctx.items[static_cast<size_t>(index)].name;
        const std::wstring neu =
            PromptText(parent, L"重命名", L"显示名称：", old_name);
        if (!neu.empty()) {
          for (size_t i = 0; i < ctx.items.size(); ++i) {
            if (_wcsicmp(ctx.items[i].path.c_str(), target_path.c_str()) == 0) {
              ctx.items[i].name = neu;
              ctx.sel = static_cast<int>(i);
              ctx.dirty = true;
              PersistIfDirty(&ctx);
              MistWebDialogPushState(&dlg);
              break;
            }
          }
        }
      }
    }
    defer_busy = false;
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
    if (id == L"add") {
      if (!defer_busy && dlg.hwnd) {
        PostMessageW(dlg.hwnd, WM_APP + 81, kDeferAdd, 0);
      }
      return false;
    }
    if (id == L"rename") {
      const int index = MistJsonIntField(json, L"index", -1);
      if (!defer_busy && dlg.hwnd && index >= 0) {
        PostMessageW(dlg.hwnd, WM_APP + 81, kDeferRename,
                     static_cast<LPARAM>(index));
      }
      return false;
    }
    if (id == L"del") {
      if (defer_busy) {
        return false;
      }
      const int index = MistJsonIntField(json, L"index", -1);
      if (index >= 0 && index < static_cast<int>(ctx.items.size())) {
        ctx.items.erase(ctx.items.begin() + index);
        ctx.sel = ctx.items.empty()
                      ? -1
                      : (std::min)(index, static_cast<int>(ctx.items.size()) - 1);
        ctx.dirty = true;
        PersistIfDirty(&ctx);
        MistWebDialogPushState(&dlg);
      }
      return false;
    }
    if (id == L"save") {
      ctx.dirty = true;
      if (!PersistIfDirty(&ctx)) {
        // Toast only — MistAlert from WebMessageReceived can freeze the host.
        ShowToast(L"保存失败，请检查磁盘权限后重试");
        return false;
      }
      return true;
    }
    if (id == L"cancel") {
      // Dirty edits already flushed on each mutation; cancel just closes.
      return true;
    }
    return false;
  };

  MistWebDialogRun(&dlg, L"分页文件夹", 660, 520);
  // Closing the title-bar X used to discard unsaved adds — flush once more.
  PersistIfDirty(&ctx);
}
