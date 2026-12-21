#include "layout.h"

#include "display_geom.h"
#include "fence_style.h"
#include "lifecycle_guard.h"
#include "log.h"
#include "paths_util.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace {

std::string Narrow(const std::wstring& ws) { return NarrowUtf8(ws); }

std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

std::string EscapeJson(const std::string& s) { return EscapeJsonUtf8(s); }

// Find a JSON key `"<key>"` followed by `:` at the given brace depth (or any
// depth when `required_depth < 0`), ignoring occurrences inside string values.
// Returns the index of the `:` after the key, or std::string::npos.
size_t FindJsonKeyColon(const std::string& body, const char* key,
                        int required_depth = -1) {
  const size_t key_len = strlen(key);
  int depth = 0;
  bool in_str = false;
  for (size_t i = 0; i < body.size(); ++i) {
    const char c = body[i];
    if (in_str) {
      if (c == '\\' && i + 1 < body.size()) {
        ++i;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '{' || c == '[') {
      ++depth;
      continue;
    }
    if (c == '}' || c == ']') {
      --depth;
      continue;
    }
    if (c == '"') {
      const size_t start = i + 1;
      size_t end = start;
      bool has_escape = false;
      while (end < body.size() && body[end] != '"') {
        if (body[end] == '\\' && end + 1 < body.size()) {
          has_escape = true;
          end += 2;
        } else {
          ++end;
        }
      }
      if (end >= body.size()) {
        break;
      }
      size_t after = end + 1;
      while (after < body.size() &&
             (body[after] == ' ' || body[after] == '\t' ||
              body[after] == '\r' || body[after] == '\n')) {
        ++after;
      }
      if (after < body.size() && body[after] == ':' &&
          (required_depth < 0 || depth == required_depth) && !has_escape &&
          (end - start) == key_len &&
          body.compare(start, key_len, key) == 0) {
        return after;
      }
      i = end;
    }
  }
  return std::string::npos;
}

bool FindNumber(const std::string& body, const char* key, int* out) {
  size_t p = FindJsonKeyColon(body, key, 1);
  if (p == std::string::npos) {
    return false;
  }
  ++p;
  while (p < body.size() && (body[p] == ' ' || body[p] == '\t')) {
    ++p;
  }
  int sign = 1;
  if (p < body.size() && body[p] == '-') {
    sign = -1;
    ++p;
  }
  if (p >= body.size() || body[p] < '0' || body[p] > '9') {
    return false;
  }
  int64_t v = 0;
  while (p < body.size() && body[p] >= '0' && body[p] <= '9') {
    const int digit = body[p] - '0';
    // Saturate instead of letting a long digit run wrap past 32 bits: a
    // corrupt/edited layout.json must not become absurd negative geometry.
    if (v <= (0x7FFFFFFFLL - digit) / 10) {
      v = v * 10 + digit;
    } else {
      v = 0x7FFFFFFFLL;
    }
    ++p;
  }
  *out = static_cast<int>(v * sign);
  return true;
}

bool FindString(const std::string& body, const char* key, std::string* out) {
  size_t p = FindJsonKeyColon(body, key, 1);
  if (p == std::string::npos) {
    return false;
  }
  ++p;
  while (p < body.size() && (body[p] == ' ' || body[p] == '\t' ||
                             body[p] == '\r' || body[p] == '\n')) {
    ++p;
  }
  if (p >= body.size() || body[p] != '"') {
    return false;
  }
  ++p;
  std::string raw;
  while (p < body.size() && body[p] != '"') {
    if (body[p] == '\\' && p + 1 < body.size()) {
      raw.push_back(body[p++]);
      raw.push_back(body[p++]);
      continue;
    }
    raw.push_back(body[p++]);
  }
  if (p >= body.size() || body[p] != '"') {
    return false;
  }
  *out = UnescapeJsonUtf8(raw);
  return true;
}

bool FindBool(const std::string& body, const char* key, bool* out) {
  size_t p = FindJsonKeyColon(body, key, 1);
  if (p == std::string::npos) {
    return false;
  }
  ++p;
  while (p < body.size() && (body[p] == ' ' || body[p] == '\t')) {
    ++p;
  }
  if (body.compare(p, 4, "true") == 0) {
    *out = true;
    return true;
  }
  if (body.compare(p, 5, "false") == 0) {
    *out = false;
    return true;
  }
  return false;
}

// Decode one JSON string starting at the opening quote index ``q``.
// Advances ``q`` past the closing quote. Mirrors FindString unescaping so
// Windows paths ("D:\\foo") do not accumulate backslashes across save cycles.
bool ParseJsonStringAt(const std::string& body, size_t* q, std::string* out) {
  if (*q >= body.size() || body[*q] != '"') {
    return false;
  }
  ++(*q);
  std::string raw;
  while (*q < body.size() && body[*q] != '"') {
    if (body[*q] == '\\' && *q + 1 < body.size()) {
      raw.push_back(body[(*q)++]);
      raw.push_back(body[(*q)++]);
      continue;
    }
    raw.push_back(body[(*q)++]);
  }
  if (*q >= body.size() || body[*q] != '"') {
    return false;
  }
  ++(*q);  // closing quote
  *out = UnescapeJsonUtf8(raw);
  return true;
}

// Extract the next flat JSON object "{...}" starting at or after *pos,
// ignoring '{' and '}' inside string literals and resetting on outer '{'.
bool NextFlatJsonObject(const std::string& json, size_t* pos,
                        std::string* out) {
  size_t obj_start = std::string::npos;
  bool in_str = false;
  for (size_t i = *pos; i < json.size(); ++i) {
    const char c = json[i];
    if (in_str) {
      if (c == '\\' && i + 1 < json.size()) {
        ++i;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '"') {
      in_str = true;
    } else if (c == '{') {
      obj_start = i;
    } else if (c == '}' && obj_start != std::string::npos) {
      *out = json.substr(obj_start, i - obj_start + 1);
      *pos = i + 1;
      return true;
    }
  }
  *pos = json.size();
  return false;
}

// Extract a JSON array of strings, e.g. "organize_kinds":["icon","file"].
bool FindStringArray(const std::string& body, const char* key,
                     std::vector<std::string>* out) {
  size_t p = FindJsonKeyColon(body, key, 1);
  if (p == std::string::npos) {
    return false;
  }
  ++p;
  while (p < body.size() && (body[p] == ' ' || body[p] == '\t' ||
                             body[p] == '\r' || body[p] == '\n')) {
    ++p;
  }
  if (p >= body.size() || body[p] != '[') {
    return false;
  }
  // Do not use find(']') — paths with escaped quotes / huge corrupt runs
  // make a naive scan wrong; walk tokens instead.
  size_t q = p + 1;
  while (q < body.size()) {
    while (q < body.size() &&
           (body[q] == ' ' || body[q] == '\t' || body[q] == '\n' ||
            body[q] == '\r' || body[q] == ',')) {
      ++q;
    }
    if (q >= body.size()) {
      break;
    }
    if (body[q] == ']') {
      return true;
    }
    if (body[q] != '"') {
      break;
    }
    std::string item;
    if (!ParseJsonStringAt(body, &q, &item)) {
      break;
    }
    out->push_back(std::move(item));
  }
  // True when ']' reached (including empty []); false only on parse error.
  return q < body.size() && body[q] == ']';
}

}  // namespace

std::wstring LayoutFilePath() {
  // U4 portable + single source of truth: route through NativeDataDir() so
  // layout.json follows the resolved data root (portable.txt / --portable).
  return JoinPath(NativeDataDir(), L"layout.json");
}

std::vector<std::wstring> DefaultPageNames() {
  return {L"工作", L"文档"};
}

std::wstring NextPageName(size_t one_based_index) {
  if (one_based_index == 0) {
    one_based_index = 1;
  }
  return L"页" + std::to_wstring(one_based_index);
}

void NormalizePageNames(std::vector<std::wstring>* names) {
  if (!names) {
    return;
  }
  auto is_legacy = [](const std::wstring& n, int i) {
    const std::wstring a = L"第 " + std::to_wstring(i + 1) + L" 页";
    const std::wstring b = L"第" + std::to_wstring(i + 1) + L"页";
    return n == a || n == b;
  };
  // Old native default pair → product names (Python 工作/文档).
  if (names->size() >= 2 && is_legacy((*names)[0], 0) &&
      is_legacy((*names)[1], 1)) {
    (*names)[0] = L"工作";
    (*names)[1] = L"文档";
  }
  if (names->empty()) {
    *names = DefaultPageNames();
  } else if (names->size() == 1) {
    if (is_legacy((*names)[0], 0)) {
      (*names)[0] = L"工作";
    }
    names->push_back(L"文档");
  }
}

std::vector<FenceLayout> DefaultLayouts() {
  // Fences-class: 工作页「常用」与「其他」采用均衡适中的网格列宽（约 1.25:1 比例，两侧均工整对齐单元格）；
  // 底部留出呼吸边距，高度自适应容纳 2~3 行完整图标，避免底部切断。文档页「文档」铺满工作区。
  const RECT work = PrimaryWorkArea();
  const int aw = (std::max)(320, static_cast<int>(work.right - work.left));
  const int ah = (std::max)(240, static_cast<int>(work.bottom - work.top));
  const int dpi = SystemDpi();
  const int gap = MulDiv(10, dpi, 96);
  const int pad = MulDiv(10, dpi, 96);

  const IconGridMetrics grid = QueryIconGridMetrics();
  const int cell_w = (std::max)(64, grid.cell_w);

  // 工作区分页横向100%铺满屏幕：去除两端外留白，常用与其它左右拼接占满全宽aw
  const int usable_w = (std::max)(280, aw - gap);
  const int total_cols = (std::max)(6, (usable_w - pad * 4) / cell_w);

  // 比例约 1.25:1（常用分配 ~56% 列数，其他分配 ~44% 列数），确保两侧均有足够列宽容纳图标
  const int common_cols = (std::max)(3, (total_cols * 56 + 50) / 100);
  const int side_cols = (std::max)(3, total_cols - common_cols);

  int right_w = pad * 2 + side_cols * cell_w;
  int left_w = usable_w - right_w;
  if (left_w < right_w) {
    left_w = (usable_w + 1) / 2;
    right_w = usable_w - left_w;
  }
  // 保持两分区+间隙严格横向铺满主工作区全宽，且主分区「常用」不窄于「其他」
  if (left_w + gap + right_w != aw) {
    left_w = aw - right_w - gap;
  }

  // 高度：自适应容纳完整图标行数 + header + pad + footer，绝不切断半个图标
  const int target_rows = (ah >= 860) ? 3 : 2;
  const int content_h = MinFenceHeightForIconRows(target_rows, &grid);
  const int content_min = MinFenceHeightForIconRows(2, &grid);
  const int row_h = (std::min)(ah * 48 / 100, (std::max)(content_min, content_h));

  std::vector<FenceLayout> out;
  FenceLayout common;
  common.id = "system_common";
  common.title = L"常用";
  common.x = work.left;
  common.y = work.top;
  common.w = left_w;
  common.h = row_h;
  common.page = 0;
  common.organize_kinds = {"icon"};
  out.push_back(common);

  FenceLayout side;
  side.id = "system_software_side";
  side.title = L"其他";
  side.x = work.left + left_w + gap;
  side.y = work.top;
  side.w = right_w;
  side.h = row_h;
  side.page = 0;
  out.push_back(side);

  FenceLayout docs;
  docs.id = "system_docs";
  docs.title = L"文档";
  docs.x = work.left;
  docs.y = work.top;
  docs.w = aw;
  docs.h = ah;  // 铺满工作区（宽+高）
  docs.page = 1;
  docs.organize_kinds = {"file"};
  out.push_back(docs);
  return out;
}

void MigrateLegacySystemFences(std::vector<FenceLayout>* fences) {
  if (!fences) {
    return;
  }
  for (auto& f : *fences) {
    if (f.id == "system_software" || f.id == "system_software_side") {
      f.id = "system_software_side";
      if (f.title == L"软件" || f.title.empty()) {
        f.title = L"其他";
      }
      f.page = 0;
      f.pages = {0};
      // Product default:「其他」不参与一键整理（empty kinds）. A prior bug in
      // EnsureOrganizeFencesForEmptyPages forced {"file"} onto this fence
      // whenever page 0 lacked a file zone — clear that mistaken heal.
      if (f.organize_kinds.size() == 1 && f.organize_kinds[0] == "file") {
        f.organize_kinds.clear();
      }
    } else if (f.id == "system_page2" || f.id == "system_docs") {
      f.id = "system_docs";
      if (f.title == L"第二页" || f.title.empty()) {
        f.title = L"文档";
      }
      f.page = 1;
      f.pages = {1};
      // Python 导入后 organize_kinds 常为空 → 一键整理退回扩展名规则，
      // 文档会被钉到「常用」。空 kinds 时按默认补「文档」规则。
      if (f.organize_kinds.empty()) {
        f.organize_kinds = {"file"};
      }
    } else if (f.id == "system_common") {
      if (f.title.empty()) {
        f.title = L"常用";
      }
      f.page = 0;
      f.pages = {0};
      if (f.organize_kinds.empty()) {
        f.organize_kinds = {"icon"};
      }
    }
  }
}

std::string MakeFenceId() {
  static int seq = 0;
  ++seq;
  char buf[64];
  sprintf_s(buf, "fence_%lu_%d", GetTickCount(), seq);
  return buf;
}

// Hard cap: a healthy layout.json is a few KB. A runaway EscapeJson /
// FindStringArray bug once wrote ~2GB of backslashes — never mmap that again.
constexpr std::uintmax_t kMaxLayoutJsonBytes = 8ull * 1024ull * 1024ull;

namespace {

StoreLoadedGuard g_layout_guard;

// 布局文件完整：结构完整且带顶层 fences 键（SaveAppState 恒写；
// 缺 fences 的完整 JSON 不是布局文件，降级处理不覆盖原文）。
bool LayoutJsonComplete(const std::string& json) {
  return JsonTextLooksComplete(json) &&
         FindJsonKeyColon(json, "fences", 1) != std::string::npos;
}

// Read a layout JSON. 主文件完整 → 用主文件；主文件损坏/截断/读不出 →
// 完整 .bak 恢复；都救不回 → 返回可读到的部分内容供降级展示，
// complete=false。exists 表示主文件存在（区分首次运行与损坏）。
// Returns false only when neither copy is readable at all.
bool ReadLayoutJson(const std::wstring& path, std::string* out,
                    bool* complete, bool* exists) {
  *complete = false;
  *exists = false;
  std::string main_json;
  bool main_exists = false;
  bool main_read = false;
  {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
        !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      const ULARGE_INTEGER sz{fad.nFileSizeLow, fad.nFileSizeHigh};
      if (sz.QuadPart > kMaxLayoutJsonBytes) {
        LogLine(L"[layout] skip oversized %s (%llu bytes)", path.c_str(),
                static_cast<unsigned long long>(sz.QuadPart));
        // Quarantine runaway main file so the next save cannot promote it
        // to .bak; 原文保存在 .corrupt，之后按主文件不存在处理。
        const std::wstring bad = path + L".corrupt";
        DeleteFileW(bad.c_str());
        MoveFileExW(path.c_str(), bad.c_str(), MOVEFILE_REPLACE_EXISTING);
        LogLine(L"[layout] quarantined oversized main → %s", bad.c_str());
      } else {
        main_read = ReadUtf8FileStrict(path, &main_json, &main_exists);
      }
    }
  }
  *exists = main_exists;
  if (main_read && LayoutJsonComplete(main_json)) {
    *out = std::move(main_json);
    *complete = true;
    return true;
  }
  std::string bak_json;
  if (ReadUtf8FileStrict(path + L".bak", &bak_json) &&
      LayoutJsonComplete(bak_json)) {
    LogLine(L"[layout] restored %s from .bak", path.c_str());
    *out = std::move(bak_json);
    *complete = true;
    return true;
  }
  // 降级：部分内容仍解析展示（分区位置尽量保留），但守卫拒绝保存覆盖。
  if (main_read && !main_json.empty()) {
    *out = std::move(main_json);
    return true;
  }
  if (!bak_json.empty()) {
    *out = std::move(bak_json);
    return true;
  }
  return false;
}

}  // namespace

AppState LoadAppStateFromPath(const std::wstring& path, bool inject_defaults) {
  AppState state;
  const bool is_live = _wcsicmp(path.c_str(), LayoutFilePath().c_str()) == 0;
  std::string json;
  bool complete = false;
  bool exists = false;
  if (!ReadLayoutJson(path, &json, &complete, &exists)) {
    // 缺失（首次运行）→ 默认布局可保存；存在却读不出 → 降级默认，
    // 守卫拒绝 SaveAppState 全量覆盖，磁盘原文保留待修复。
    LogLine(L"[layout] layout.json unreadable or truncated — using defaults");
    if (is_live) {
      g_layout_guard.MarkLoaded(!exists);
    }
    if (inject_defaults) {
      state.fences = DefaultLayouts();
    }
    return state;
  }
  if (is_live) {
    g_layout_guard.MarkLoaded(complete);
    if (!complete) {
      LogLine(L"[layout] layout.json incomplete, refusing overwrite");
    }
  }
  FindNumber(json, "current_page", &state.current_page);
  FindBool(json, "dock_visible", &state.dock_visible);
  FindBool(json, "pet_visible", &state.pet_visible);
  if (state.current_page < 0) {
    state.current_page = 0;
  }

  size_t pos = 0;
  std::string obj;
  while (NextFlatJsonObject(json, &pos, &obj)) {
    std::string id;
    std::string title;
    int x = 0, y = 0, w = 0, h = 0, page = 0;
    std::string style_id;
    if (!FindString(obj, "id", &id)) {
      continue;
    }
    // Skip root object fields mistaken as fences
    if (id == "current_page" || id.empty()) {
      continue;
    }
    std::string fp;
    if (FindString(obj, "fp", &fp) && !fp.empty()) {
      continue;  // display-profile rows applied below
    }
    if (FindJsonKeyColon(obj, "pg", 1) != std::string::npos) {
      continue;  // per-page geometry rows applied below
    }
    FindString(obj, "title", &title);
    FindNumber(obj, "x", &x);
    FindNumber(obj, "y", &y);
    FindNumber(obj, "w", &w);
    FindNumber(obj, "h", &h);
    FindNumber(obj, "page", &page);
    FindString(obj, "style", &style_id);
    std::string portal;
    FindString(obj, "portal", &portal);
    bool collapsed = false;
    FindBool(obj, "collapsed", &collapsed);
    bool position_locked = false;
    FindBool(obj, "position_locked", &position_locked);
    bool content_locked = false;
    FindBool(obj, "content_locked", &content_locked);
    std::string sort_by;
    FindString(obj, "sort_by", &sort_by);
    // Missing key = pre-toggle layout.json. Fall back to the historical
    // direction for that key so an upgrade does not silently re-order fences.
    bool sort_desc = false;
    if (!FindBool(obj, "sort_desc", &sort_desc)) {
      const std::string key = sort_by.empty() ? "name" : sort_by;
      sort_desc = (key == "date" || key == "created" || key == "size");
    }
    std::string view_mode;
    FindString(obj, "view_mode", &view_mode);
    int opacity = -1;
    FindNumber(obj, "opacity", &opacity);
    bool visible = true;
    FindBool(obj, "visible", &visible);
    std::vector<std::string> organize_kinds;
    FindStringArray(obj, "organize_kinds", &organize_kinds);
    std::vector<int> fence_pages;
    {
      const size_t arr = FindJsonKeyColon(obj, "pages", 1);
      if (arr != std::string::npos) {
        size_t lb = arr + 1;
        while (lb < obj.size() && (obj[lb] == ' ' || obj[lb] == '\t' ||
                                   obj[lb] == '\r' || obj[lb] == '\n')) {
          ++lb;
        }
        if (lb >= obj.size() || obj[lb] != '[') {
          lb = std::string::npos;
        }
        size_t rb = lb == std::string::npos ? std::string::npos : obj.find(']', lb);
        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
          size_t p = lb + 1;
          while (p < rb) {
            while (p < rb && (obj[p] == ' ' || obj[p] == ',' || obj[p] == '\t' ||
                              obj[p] == '\n' || obj[p] == '\r')) {
              ++p;
            }
            if (p >= rb || obj[p] < '0' || obj[p] > '9') {
              break;
            }
            int v = 0;
            while (p < rb && obj[p] >= '0' && obj[p] <= '9') {
              v = v * 10 + (obj[p] - '0');
              ++p;
            }
            fence_pages.push_back(v);
          }
        }
      }
    }
    int radius = -1;
    FindNumber(obj, "radius", &radius);
    bool show_title = true;
    FindBool(obj, "show_title", &show_title);
    bool collapsible = true;
    FindBool(obj, "collapsible", &collapsible);
    bool auto_hide = false;
    FindBool(obj, "auto_hide", &auto_hide);
    bool has_custom = false;
    FindBool(obj, "has_custom_colors", &has_custom);
    int custom_bg = 0;
    int custom_accent = 0;
    FindNumber(obj, "custom_bg", &custom_bg);
    FindNumber(obj, "custom_accent", &custom_accent);
    if (w < kFenceMinW) {
      w = kFenceDefaultW;
    }
    if (h < kFenceMinH) {
      h = (std::max)(kFenceExpandedFloor, MinFenceHeightForIconRows(2));
    }
    FenceLayout fl;
    fl.id = id;
    fl.title = Widen(title.empty() ? id : title);
    fl.x = x;
    fl.y = y;
    fl.w = w;
    fl.h = h;
    fl.page = page;
    if (fence_pages.empty()) {
      fl.pages = {page};
    } else {
      fl.pages = fence_pages;
      // Prefer the explicit "page" when it is a member; only fall back to
      // pages[0] when the singleton/list disagrees (stale pages after move).
      bool page_in_list = false;
      for (int p : fl.pages) {
        if (p == page) {
          page_in_list = true;
          break;
        }
      }
      if (!page_in_list) {
        fl.page = fl.pages[0];
      }
    }
    // 成套主题迁移：mica→cloud / slate→obsidian / cream→cloud 等退役
    // id 加载即归一，下次回写落盘新 id。
    fl.style_id =
        NormalizeFenceStyleId(style_id.empty() ? "navy" : style_id);
    fl.portal_path = Widen(portal);
    fl.collapsed = collapsed;
    fl.auto_hide = auto_hide;
    fl.position_locked = position_locked;
    fl.content_locked = content_locked;
    // 【预设化】排序固定手动：存量 sort_by/sort_desc 解析但忽略，下次回写
    // 即落盘为 manual/false（与样式覆盖字段同口径）。
    (void)sort_by;
    (void)sort_desc;
    fl.sort_by = "manual";
    fl.sort_desc = false;
    fl.view_mode = (view_mode == "list") ? "list" : "grid";
    if (opacity >= 0 && opacity <= 255) {
      fl.opacity = opacity;
    }
    fl.radius = radius;
    fl.show_title = show_title;
    fl.collapsible = collapsible;
    fl.has_custom_colors = has_custom;
    fl.custom_bg = static_cast<COLORREF>(custom_bg);
    fl.custom_accent = static_cast<COLORREF>(custom_accent);
    fl.visible = visible;
    fl.organize_kinds = organize_kinds;
    int icon_zoom = 100;
    if (FindNumber(obj, "icon_zoom", &icon_zoom)) {
      fl.icon_zoom = (std::min)(160, (std::max)(70, icon_zoom));
    }
    // 【预设化】标签固定 2 行：存量值解析但忽略。
    int label_lines = 2;
    FindNumber(obj, "label_lines", &label_lines);
    (void)label_lines;
    fl.label_lines = 2;
    bool show_labels = true;
    FindBool(obj, "show_labels", &show_labels);
    fl.show_labels = show_labels;
    // 【预设化】间距固定标准 100%：存量值解析但忽略。
    int cell_scale = 100;
    FindNumber(obj, "cell_scale", &cell_scale);
    (void)cell_scale;
    fl.cell_scale = 100;
    bool fade_on_idle = false;
    FindBool(obj, "fade_on_idle", &fade_on_idle);
    fl.fade_on_idle = fade_on_idle;
    std::vector<std::string> pin_order;
    FindStringArray(obj, "pin_order", &pin_order);
    for (const auto& p : pin_order) {
      fl.pin_order.push_back(NormalizeStoredPath(Widen(p)));
    }
    std::string tab_group;
    FindString(obj, "tab_group", &tab_group);
    fl.tab_group = tab_group;
    std::string tab_title;
    FindString(obj, "tab_title", &tab_title);
    fl.tab_title = Widen(tab_title);
    bool tab_active = false;
    FindBool(obj, "tab_active", &tab_active);
    fl.tab_active = tab_active;
    state.fences.push_back(fl);
  }
  if (state.fences.empty()) {
    if (inject_defaults) {
      state.fences = DefaultLayouts();
    }
  } else if (inject_defaults) {
    bool has_page2 = false;
    for (const auto& f : state.fences) {
      if (f.page == 1 || f.id == "system_page2") {
        has_page2 = true;
        break;
      }
    }
    if (!has_page2) {
      FenceLayout page2;
      page2.id = "system_page2";
      page2.title = L"第二页";
      page2.x = 80;
      page2.y = 80;
      page2.w = kFenceDefaultW + 80;
      page2.h = (std::max)(kFenceExpandedFloor, MinFenceHeightForIconRows(2));
      page2.page = 1;
      state.fences.push_back(page2);
    }
  }

  struct ProfileRow {
    std::string fp;
    std::string id;
    int x = 0, y = 0, w = 0, h = 0;
    int rx = -1, ry = -1, rw = -1, rh = -1;
  };
  std::vector<ProfileRow> profiles;
  pos = 0;
  while (NextFlatJsonObject(json, &pos, &obj)) {
    ProfileRow row;
    if (!FindString(obj, "fp", &row.fp) || row.fp.empty()) {
      continue;
    }
    if (!FindString(obj, "id", &row.id)) {
      continue;
    }
    FindNumber(obj, "x", &row.x);
    FindNumber(obj, "y", &row.y);
    FindNumber(obj, "w", &row.w);
    FindNumber(obj, "h", &row.h);
    FindNumber(obj, "rx", &row.rx);
    FindNumber(obj, "ry", &row.ry);
    FindNumber(obj, "rw", &row.rw);
    FindNumber(obj, "rh", &row.rh);
    profiles.push_back(row);
  }

  // Per-page geometry rows (G3): {"pg":true,"id":...,"page":...,"x":...,...}.
  struct PageGeoRow {
    std::string id;
    int page = 0;
    int x = 0, y = 0, w = 0, h = 0;
    bool visible = true;
    bool collapsed = false;
  };
  std::vector<PageGeoRow> page_rows;
  pos = 0;
  while (NextFlatJsonObject(json, &pos, &obj)) {
    if (FindJsonKeyColon(obj, "pg", 1) == std::string::npos) {
      continue;
    }
    PageGeoRow row;
    if (!FindString(obj, "id", &row.id) || row.id.empty()) {
      continue;
    }
    FindNumber(obj, "page", &row.page);
    FindNumber(obj, "x", &row.x);
    FindNumber(obj, "y", &row.y);
    FindNumber(obj, "w", &row.w);
    FindNumber(obj, "h", &row.h);
    FindBool(obj, "visible", &row.visible);
    FindBool(obj, "collapsed", &row.collapsed);
    page_rows.push_back(row);
  }
  for (const auto& row : page_rows) {
    for (auto& f : state.fences) {
      if (f.id != row.id) {
        continue;
      }
      FencePageGeometry geo;
      geo.x = row.x;
      geo.y = row.y;
      geo.w = row.w;
      geo.h = row.h;
      geo.visible = row.visible;
      geo.collapsed = row.collapsed;
      f.page_geometries[row.page] = geo;
      break;
    }
  }

  std::string last_fp;
  FindString(json, "last_display_fingerprint", &last_fp);
  state.last_display_fingerprint = last_fp;
  const std::string current = DisplayFingerprint();
  auto strip_work_suffix = [](const std::string& fp) -> std::string {
    std::string out;
    out.reserve(fp.size());
    size_t pos = 0;
    while (pos < fp.size()) {
      size_t bar = fp.find('|', pos);
      size_t end = (bar == std::string::npos) ? fp.size() : bar;
      size_t tilde = fp.find('~', pos);
      size_t seg_end = (tilde != std::string::npos && tilde < end) ? tilde : end;
      if (!out.empty()) out.push_back('|');
      out.append(fp, pos, seg_end - pos);
      if (bar == std::string::npos) break;
      pos = bar + 1;
    }
    return out;
  };
  auto find_row = [&](const std::string& fp, const std::string& id) -> const ProfileRow* {
    for (const auto& r : profiles) {
      if (r.fp == fp && r.id == id) {
        return &r;
      }
    }
    // 仅兼容旧版未带 ~workarea 后缀的历史多屏 profile 指纹（绝不误命中其他新版 profile）
    const std::string legacy_fp = strip_work_suffix(fp);
    if (!legacy_fp.empty() && legacy_fp != fp) {
      for (const auto& r : profiles) {
        if (r.id == id && r.fp == legacy_fp) {
          return &r;
        }
      }
    }
    return nullptr;
  };
  bool profile_restored = false;
  if (!FingerprintIsTransient(current)) {
    bool any = false;
    for (auto& f : state.fences) {
      if (const auto* r = find_row(current, f.id)) {
        f.x = r->x;
        f.y = r->y;
        f.w = r->w;
        f.h = r->h;
        any = true;
      }
    }
    if (any) {
      profile_restored = true;
    } else if (!last_fp.empty() && last_fp != current) {
      const IconGridMetrics grid = QueryIconGridMetrics();
      const int content_min = MinFenceHeightForIconRows(2, &grid);
      for (auto& f : state.fences) {
        const auto* r = find_row(last_fp, f.id);
        if (!r || r->rw < 0) {
          continue;
        }
        // U3: pick the target monitor from the stored absolute position so the
        // fence lands on the matching screen (Python per-monitor work area),
        // not the primary monitor.
        POINT stored{r->x, r->y};
        const RECT work = WorkAreaAtPoint(stored);
        const int ww = (std::max)(1, static_cast<int>(work.right - work.left));
        const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
        f.x = work.left + r->rx * ww / 10000;
        f.y = work.top + r->ry * wh / 10000;
        // Cap ratios: rh>10000 means taller than the work area (corrupt persist).
        const int rw = (std::min)(10000, (std::max)(0, r->rw));
        const int rh = (std::min)(8500, (std::max)(0, r->rh));
        f.w = (std::max)(kFenceMinW, rw * ww / 10000);
        f.h = (std::max)(content_min, rh * wh / 10000);
        if (f.h > wh) {
          f.h = wh;
        }
        profile_restored = true;
      }
    }
  }
  // 跨显示器指纹切换或已命中当前 profile 恢复时，跳过无指纹的绝对像素提升，
  // 防止旧屏幕分辨率的 page_geometries 覆盖刚恢复的多屏独立布局。
  if (!profile_restored || (!last_fp.empty() && last_fp == current)) {
    PromoteHomePageGeometries(&state.fences);
  }
  if (inject_defaults) {
    HealFenceLayouts(&state.fences);
  }
  const auto pages_key = FindJsonKeyColon(json, "pages", 1);
  if (pages_key != std::string::npos) {
    size_t p = pages_key + 1;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                               json[p] == '\r' || json[p] == '\n')) {
      ++p;
    }
    if (p < json.size() && json[p] == '[') {
      ++p;
      while (p < json.size()) {
        while (p < json.size() &&
               (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' ||
                json[p] == '\n' || json[p] == ',')) {
          ++p;
        }
        if (p >= json.size() || json[p] == ']') {
          break;
        }
        if (json[p] != '"') {
          break;
        }
        std::string name;
        if (!ParseJsonStringAt(json, &p, &name)) {
          break;
        }
        if (!name.empty()) {
          state.page_names.push_back(Widen(name));
        }
      }
    }
  }
  // U7 page.locked: parse the per-page lock flags array (index = page id).
  {
    const auto lock_key = FindJsonKeyColon(json, "page_locked", 1);
    if (lock_key != std::string::npos) {
      size_t lb = lock_key + 1;
      while (lb < json.size() && (json[lb] == ' ' || json[lb] == '\t' ||
                                  json[lb] == '\r' || json[lb] == '\n')) {
        ++lb;
      }
      if (lb >= json.size() || json[lb] != '[') {
        lb = std::string::npos;
      }
      const auto rb = lb == std::string::npos ? std::string::npos
                                              : json.find(']', lb);
      if (lb != std::string::npos && rb != std::string::npos) {
        for (size_t p = lb + 1; p < rb;) {
          if (json.compare(p, 4, "true") == 0) {
            state.page_locked.push_back(true);
            p += 4;
          } else if (json.compare(p, 5, "false") == 0) {
            state.page_locked.push_back(false);
            p += 5;
          } else {
            ++p;
          }
        }
      }
    }
  }
  if (inject_defaults) {
    NormalizePageNames(&state.page_names);
  }
  int max_page = 0;
  for (const auto& f : state.fences) {
    if (f.page > max_page) {
      max_page = f.page;
    }
  }
  while (inject_defaults &&
         static_cast<int>(state.page_names.size()) <= max_page) {
    state.page_names.push_back(NextPageName(state.page_names.size() + 1));
  }
  if (state.current_page < 0 ||
      (!state.page_names.empty() &&
       state.current_page >= static_cast<int>(state.page_names.size()))) {
    state.current_page = 0;
  }
  if (inject_defaults) {
    MigrateLegacySystemFences(&state.fences);
  }
  return state;
}

AppState LoadAppState() {
  return LoadAppStateFromPath(LayoutFilePath(), true);
}

bool LayoutLoadedOk() { return g_layout_guard.loaded_ok(); }

bool SaveAppState(const AppState& state, bool force) {
  const std::wstring path = LayoutFilePath();
  if (!g_layout_guard.CanSave(force)) {
    LogLine(L"[layout] skip SaveAppState: load was degraded");
    return false;
  }
  if (!force && g_layout_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(path)) {
    LogLine(L"[layout] skip SaveAppState: disk corrupt, never loaded");
    return false;
  }
  std::string previous;
  {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
      const ULARGE_INTEGER sz{fad.nFileSizeLow, fad.nFileSizeHigh};
      // Never re-ingest a runaway layout as profile donor / .bak source.
      if (sz.QuadPart > 0 && sz.QuadPart <= kMaxLayoutJsonBytes) {
        std::ifstream in(path, std::ios::binary);
        if (in) {
          std::ostringstream ss;
          ss << in.rdbuf();
          previous = ss.str();
        }
      }
    }
  }
  struct Kept {
    std::string fp, id;
    int x = 0, y = 0, w = 0, h = 0;
    int rx = -1, ry = -1, rw = -1, rh = -1;
  };
  std::vector<Kept> kept;
  const std::string live = DisplayFingerprint();
  std::string profile_fp = state.last_display_fingerprint;
  if (profile_fp.empty() || FingerprintIsTransient(profile_fp)) {
    profile_fp = live;
  }
  // 仅当实时拓扑与 profile_fp 一致时才用实时工作区重算并覆写该指纹行；
  // 热插拔瞬间 profile_fp != live，保留 previous 中已有比例避免用新屏幕尺寸污染旧 donor。
  const bool can_recompute_profile = (profile_fp == live);

  size_t pos = 0;
  std::string obj;
  // profile donor 只取完整旧文件：损坏原文的行不回灌新文件。
  const bool previous_complete =
      !previous.empty() && LayoutJsonComplete(previous);
  // Defence-in-depth (AUDIT4 P0): an empty fence list never overwrites
  // a non-empty on-disk layout outside an explicit force save. The
  // logoff double-Shutdown path is latched in App, but any future
  // teardown-order bug must not be able to erase the layout + .bak.
  if (!force && state.fences.empty() && previous_complete &&
      lifeguard::JsonArrayFieldNonEmpty(previous, "fences")) {
    LogLine(L"[layout] skip SaveAppState: empty fences over non-empty disk layout");
    return false;
  }
  while (previous_complete && NextFlatJsonObject(previous, &pos, &obj)) {
    std::string fp, id;
    if (!FindString(obj, "fp", &fp) || fp.empty() ||
        (can_recompute_profile && fp == profile_fp) ||
        FingerprintIsTransient(fp)) {
      continue;
    }
    if (!FindString(obj, "id", &id)) {
      continue;
    }
    Kept k{};
    k.fp = fp;
    k.id = id;
    FindNumber(obj, "x", &k.x);
    FindNumber(obj, "y", &k.y);
    FindNumber(obj, "w", &k.w);
    FindNumber(obj, "h", &k.h);
    FindNumber(obj, "rx", &k.rx);
    FindNumber(obj, "ry", &k.ry);
    FindNumber(obj, "rw", &k.rw);
    FindNumber(obj, "rh", &k.rh);
    kept.push_back(k);
  }

  std::ostringstream out;
  const std::string fp_out = profile_fp;
  out << "{\n"
      << "  \"current_page\":" << state.current_page << ",\n"
      << "  \"dock_visible\":" << (state.dock_visible ? "true" : "false")
      << ",\n"
      << "  \"pet_visible\":" << (state.pet_visible ? "true" : "false") << ",\n"
      << "  \"last_display_fingerprint\":\"" << EscapeJson(fp_out) << "\",\n"
      << "  \"pages\": [";
  std::vector<std::wstring> pages = state.page_names;
  NormalizePageNames(&pages);
  for (size_t i = 0; i < pages.size(); ++i) {
    if (i) {
      out << ", ";
    }
    out << "\"" << EscapeJson(Narrow(pages[i])) << "\"";
  }
  out << "],\n  \"page_locked\": [";
  for (size_t i = 0; i < pages.size(); ++i) {
    if (i) {
      out << ", ";
    }
    // U7: system pages 0/1 always locked; others persist their flag.
    bool locked = (i == 0 || i == 1);
    if (!locked && i < state.page_locked.size()) {
      locked = state.page_locked[i];
    }
    out << (locked ? "true" : "false");
  }
  out << "],\n  \"fences\": [\n";
  for (size_t i = 0; i < state.fences.size(); ++i) {
    const auto& f = state.fences[i];
    out << "    {"
        << "\"id\":\"" << EscapeJson(f.id) << "\","
        << "\"title\":\"" << EscapeJson(Narrow(f.title)) << "\","
        << "\"x\":" << f.x << ","
        << "\"y\":" << f.y << ","
        << "\"w\":" << f.w << ","
        << "\"h\":" << f.h << ","
        << "\"page\":" << f.page << ","
        << "\"pages\":[";
    {
      const auto& pg =
          f.pages.empty() ? std::vector<int>{f.page} : f.pages;
      for (size_t pi = 0; pi < pg.size(); ++pi) {
        if (pi) {
          out << ",";
        }
        out << pg[pi];
      }
    }
    out << "],"
        << "\"style\":\""
        << EscapeJson(f.style_id.empty() ? "navy" : f.style_id) << "\","
        << "\"portal\":\"" << EscapeJson(Narrow(f.portal_path)) << "\","
        << "\"collapsed\":" << (f.collapsed ? "true" : "false") << ","
        << "\"auto_hide\":" << (f.auto_hide ? "true" : "false") << ","
        << "\"position_locked\":"
        << (f.position_locked ? "true" : "false") << ","
        << "\"content_locked\":"
        << (f.content_locked ? "true" : "false") << ","
        << "\"sort_by\":\""
        << EscapeJson(f.sort_by.empty() ? "manual" : f.sort_by) << "\","
        << "\"sort_desc\":" << (f.sort_desc ? "true" : "false") << ","
        << "\"view_mode\":\""
        << EscapeJson(f.view_mode == "list" ? "list" : "grid") << "\","
        << "\"visible\":" << (f.visible ? "true" : "false") << ","
        << "\"opacity\":" << f.opacity << ","
        << "\"radius\":" << f.radius << ","
        << "\"show_title\":" << (f.show_title ? "true" : "false") << ","
        << "\"collapsible\":" << (f.collapsible ? "true" : "false") << ","
        << "\"has_custom_colors\":"
        << (f.has_custom_colors ? "true" : "false") << ","
        << "\"custom_bg\":" << static_cast<unsigned>(f.custom_bg) << ","
        << "\"custom_accent\":" << static_cast<unsigned>(f.custom_accent)
        << ","
        << "\"organize_kinds\":[";
    for (size_t k = 0; k < f.organize_kinds.size(); ++k) {
      if (k) {
        out << ",";
      }
      out << "\"" << EscapeJson(f.organize_kinds[k]) << "\"";
    }
    out << "],"
        << "\"icon_zoom\":" << f.icon_zoom << ","
        << "\"tab_group\":\"" << EscapeJson(f.tab_group) << "\","
        << "\"tab_title\":\"" << EscapeJson(Narrow(f.tab_title)) << "\","
        << "\"tab_active\":" << (f.tab_active ? "true" : "false") << ","
        << "\"label_lines\":" << f.label_lines << ","
        << "\"show_labels\":" << (f.show_labels ? "true" : "false") << ","
        << "\"cell_scale\":" << f.cell_scale << ","
        << "\"fade_on_idle\":" << (f.fade_on_idle ? "true" : "false") << ","
        << "\"pin_order\":[";
    for (size_t k = 0; k < f.pin_order.size(); ++k) {
      if (k) {
        out << ",";
      }
      out << "\""
          << EscapeJson(Narrow(NormalizeStoredPath(f.pin_order[k]))) << "\"";
    }
    out << "]}";
    if (i + 1 < state.fences.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ],\n  \"profiles\": [\n";
  bool first = true;
  auto write_row = [&](const std::string& fp, const std::string& id, int x, int y,
                       int w, int h, int rx, int ry, int rw, int rh) {
    if (!first) {
      out << ",\n";
    }
    first = false;
    out << "    {\"fp\":\"" << EscapeJson(fp) << "\",\"id\":\"" << EscapeJson(id)
        << "\",\"x\":" << x << ",\"y\":" << y << ",\"w\":" << w << ",\"h\":" << h
        << ",\"rx\":" << rx << ",\"ry\":" << ry << ",\"rw\":" << rw
        << ",\"rh\":" << rh << "}";
  };
  for (const auto& k : kept) {
    write_row(k.fp, k.id, k.x, k.y, k.w, k.h, k.rx, k.ry, k.rw, k.rh);
  }
  if (can_recompute_profile && !FingerprintIsTransient(profile_fp)) {
    for (const auto& f : state.fences) {
      // A1: the profile row for the *current* fingerprint must describe a
      // seat on a monitor that exists now. If the top-level rect still
      // points at a removed display, write the rescue-clamped rect (the
      // stored page_geometries below keep the original seat untouched, and
      // other fingerprints' rows are kept verbatim above).
      const RECT seat = ClampRectToExistingWorkAreas(
          RECT{f.x, f.y, f.x + f.w, f.y + f.h});
      const int sx = seat.left;
      const int sy = seat.top;
      const int sw = seat.right - seat.left;
      const int sh = seat.bottom - seat.top;
      // U3: ratios are relative to the fence's own monitor work area (Python
      // _target_screen_rect / _ratios_for), not the primary work area. This
      // keeps each fence anchored to its display across hot-plug changes.
      const POINT c{sx + sw / 2, sy + sh / 2};
      const RECT wa = WorkAreaAtPoint(c);
      const int ww = (std::max)(1, static_cast<int>(wa.right - wa.left));
      const int wh = (std::max)(1, static_cast<int>(wa.bottom - wa.top));
      const int rx = (sx - wa.left) * 10000 / ww;
      const int ry = (sy - wa.top) * 10000 / wh;
      const int rw = sw * 10000 / ww;
      const int rh = sh * 10000 / wh;
      write_row(profile_fp, f.id, sx, sy, sw, sh, rx, ry, rw, rh);
    }
  }
  out << "\n  ],\n  \"page_geometries\": [";
  bool first_pg = true;
  for (const auto& f : state.fences) {
    for (const auto& kv : f.page_geometries) {
      const FencePageGeometry& g = kv.second;
      if (!first_pg) {
        out << ",";
      }
      first_pg = false;
      out << "\n    {\"pg\":true,\"id\":\"" << EscapeJson(f.id) << "\","
          << "\"page\":" << kv.first << ","
          << "\"x\":" << g.x << ",\"y\":" << g.y << ",\"w\":" << g.w
          << ",\"h\":" << g.h << ","
          << "\"visible\":" << (g.visible ? "true" : "false") << ","
          << "\"collapsed\":" << (g.collapsed ? "true" : "false") << "}";
    }
  }
  out << "\n  ]\n}\n";
  const std::string json = out.str();

  // U2: atomic write — unique temp file, preserve a single .bak of the previous
  // good file, then atomic replace (avoid double synchronous hardware flush on
  // the UI thread during interactive drag/resize).
  const std::wstring tmp = AtomicTempPathFor(path);
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    LogLine(L"[layout] save failed: cannot create temp file %s", tmp.c_str());
    return false;
  }
  DWORD written = 0;
  const BOOL ok = WriteFile(h, json.data(), static_cast<DWORD>(json.size()),
                            &written, nullptr);
  CloseHandle(h);
  if (!ok || written != json.size()) {
    DeleteFileW(tmp.c_str());
    LogLine(L"[layout] save failed: temp write short (%lu != %zu)", written,
            json.size());
    return false;
  }
  // Only promote a previous *good* layout to .bak — never a runaway 2GB
  // file, and never a corrupt/truncated one (would pollute the last good
  // .bak; 损坏主文件保留在原地直到被新文件替换，.bak 仍可恢复).
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
      !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    const ULARGE_INTEGER sz{fad.nFileSizeLow, fad.nFileSizeHigh};
    if (sz.QuadPart > 0 && sz.QuadPart <= kMaxLayoutJsonBytes) {
      if (previous_complete) {
        CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE);
      } else {
        LogLine(L"[layout] skip .bak promotion, main file incomplete");
      }
    } else if (sz.QuadPart > kMaxLayoutJsonBytes) {
      const std::wstring bad = path + L".corrupt";
      DeleteFileW(bad.c_str());
      MoveFileExW(path.c_str(), bad.c_str(), MOVEFILE_REPLACE_EXISTING);
      LogLine(L"[layout] quarantined oversized before save → %s", bad.c_str());
    }
  }
  if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    LogLine(L"[layout] save failed: MoveFileExW replace");
    return false;
  }
  g_layout_guard.MarkSaved();
  return true;
}

std::wstring NormalizeStoredPath(const std::wstring& path) {
  if (path.empty()) {
    return path;
  }
  std::wstring out;
  out.reserve(path.size());
  size_t i = 0;
  // Preserve UNC \\server\share prefix.
  if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
    out.push_back(L'\\');
    out.push_back(L'\\');
    i = 2;
  }
  for (; i < path.size(); ++i) {
    const wchar_t c = path[i];
    if (c == L'\\' || c == L'/') {
      if (out.empty() || out.back() != L'\\') {
        out.push_back(L'\\');
      }
      while (i + 1 < path.size() &&
             (path[i + 1] == L'\\' || path[i + 1] == L'/')) {
        ++i;
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

void PromoteHomePageGeometries(std::vector<FenceLayout>* fences) {
  if (!fences) {
    return;
  }
  for (auto& f : *fences) {
    const auto it = f.page_geometries.find(f.page);
    if (it == f.page_geometries.end()) {
      continue;
    }
    const FencePageGeometry& g = it->second;
    if (g.w < 120 || g.h < 80) {
      continue;
    }
    // Absolute page_geometries are not fingerprint-keyed. After a resolution /
    // monitor change they can be larger than the current work area or sit off
    // the virtual desktop — promoting them undoes donor ratio restore (Fences
    // keeps per-display sizes; never overlay another machine's pixels).
    POINT mid{g.x + g.w / 2, g.y + g.h / 2};
    const RECT work = WorkAreaAtPoint(mid);
    const int ww = (std::max)(1, static_cast<int>(work.right - work.left));
    const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
    if (g.w > ww + 48 || g.h > wh + 48) {
      continue;
    }
    // Skip only corrupt / off-topology absolutes — keep intentional tall (~80%).
    if (g.h > wh || g.h * 100 >= wh * 95) {
      continue;
    }
    // A1: a seat on a removed monitor (or in an L-shaped dead zone, which
    // the old virtual-screen test missed) must not promote over the
    // donor/healed top-level; ApplyPageGeometry rescue-clamps it for
    // display while the stored geometry stays intact for the monitor's
    // return.
    bool rescue_needed = false;
    ClampRectToExistingWorkAreas(
        RECT{g.x, g.y, g.x + g.w, g.y + g.h}, &rescue_needed);
    if (rescue_needed) {
      continue;
    }
    f.x = g.x;
    f.y = g.y;
    f.w = g.w;
    f.h = g.h;
    f.collapsed = g.collapsed;
    f.visible = g.visible;
  }
}

void SyncPageGeometryFromTopLevel(FenceLayout* fence, int page) {
  if (!fence) {
    return;
  }
  auto it = fence->page_geometries.find(page);
  if (it == fence->page_geometries.end()) {
    return;
  }
  // A1: never overwrite a stored page seat that currently needs rescue
  // clamping (its monitor is unplugged / shrank) with the clamped
  // top-level rect — that would persist the rescue position and lose the
  // original seat when the monitor returns. Explicit user moves write the
  // page geometry directly (SetPageGeometry) before any sync, so they are
  // unaffected: by sync time the stored rect is the new on-screen one.
  const FencePageGeometry& stored = it->second;
  if (stored.x != fence->x || stored.y != fence->y ||
      stored.w != fence->w || stored.h != fence->h) {
    bool rescue_needed = false;
    ClampRectToExistingWorkAreas(
        RECT{stored.x, stored.y, stored.x + stored.w, stored.y + stored.h},
        &rescue_needed);
    if (rescue_needed) {
      return;
    }
  }
  it->second.x = fence->x;
  it->second.y = fence->y;
  it->second.w = fence->w;
  it->second.h = fence->h;
  it->second.collapsed = fence->collapsed;
  it->second.visible = fence->visible;
}

int RestoreSystemFenceProportions(std::vector<FenceLayout>* fences) {
  if (!fences || fences->empty()) {
    return 0;
  }
  FenceLayout* common = nullptr;
  FenceLayout* side = nullptr;
  FenceLayout* docs = nullptr;
  for (auto& f : *fences) {
    if (f.id == "system_common") {
      common = &f;
    } else if (f.id == "system_software_side") {
      side = &f;
    } else if (f.id == "system_docs") {
      docs = &f;
    }
  }
  if (!common || !side) {
    return 0;
  }
  const auto defaults = DefaultLayouts();
  FenceLayout def_common = defaults[0];
  FenceLayout def_side = defaults[1];
  FenceLayout def_docs = defaults.size() > 2 ? defaults[2] : FenceLayout{};
  // Skewed when far from balanced layout (常用 ate the row >78% / 其他 vanished <22%).
  const int row_w =
      (std::max)(1, common->w + side->w +
                        (std::max)(0, side->x - (common->x + common->w)));
  const bool skewed =
      common->w * 100 >= row_w * 78 || side->w * 100 <= row_w * 22;
  const RECT work = PrimaryWorkArea();
  const int ah = (std::max)(1, static_cast<int>(work.bottom - work.top));
  // Full-bleed height from display-scale corruption — same restore as skew.
  const bool stretched =
      common->h * 100 >= ah * 75 || side->h * 100 >= ah * 75;
  int changed = 0;
  if (skewed || stretched) {
    const FenceLayout before_c = *common;
    const FenceLayout before_s = *side;
    common->x = def_common.x;
    common->y = def_common.y;
    common->w = def_common.w;
    common->h = def_common.h;
    side->x = def_side.x;
    side->y = def_side.y;
    side->w = def_side.w;
    side->h = def_side.h;
    if (before_c.x != common->x || before_c.y != common->y ||
        before_c.w != common->w || before_c.h != common->h) {
      SyncPageGeometryFromTopLevel(common, common->page);
      ++changed;
    }
    if (before_s.x != side->x || before_s.y != side->y ||
        before_s.w != side->w || before_s.h != side->h) {
      SyncPageGeometryFromTopLevel(side, side->page);
      ++changed;
    }
  }
  if (docs && def_docs.w > 0) {
    // Docs default is full work area. Restore when collapsed short, or when
    // taller than the work area (hotplug corruption) — do not punish intentional
    // mid-size user layouts.
    const int aw = (std::max)(1, static_cast<int>(work.right - work.left));
    if ((docs->w * 100 >= aw * 90 && docs->h + 40 < def_docs.h) ||
        docs->h > ah) {
      docs->x = def_docs.x;
      docs->y = def_docs.y;
      docs->w = def_docs.w;
      docs->h = def_docs.h;
      SyncPageGeometryFromTopLevel(docs, docs->page);
      ++changed;
    }
  }
  return changed;
}

int HealFenceLayouts(std::vector<FenceLayout>* fences) {
  if (!fences || fences->empty()) {
    return 0;
  }
  // Do not call RestoreSystemFenceProportions here — that wiped user-resized
  // 常用/其他 rows on every boot (side <18% of row looked "skewed").
  int changed = 0;
  const IconGridMetrics grid = QueryIconGridMetrics();
  const int content_min = MinFenceHeightForIconRows(2, &grid);
  const int kMinH = (std::max)(kFenceExpandedFloor, content_min);
  const RECT virt = VirtualScreenRect();
  const RECT primary = PrimaryWorkArea();
  const auto defaults = DefaultLayouts();
  int cascade = 0;
  for (auto& f : *fences) {
    FenceLayout before = f;
    if (f.w < kFenceMinW) {
      f.w = (std::max)(kFenceMinW, kFenceDefaultW);
    }
    if (f.h < kMinH) {
      f.h = kMinH;
    }
    POINT mid{f.x + f.w / 2, f.y + f.h / 2};
    const RECT work = WorkAreaAtPoint(mid);
    const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
    // 仅修复真正超出当前显示器工作区高度的异常损坏值（如热插拔 ×10 漂移），
    // 不硬编码 2000px 或 95% 阈值，避免 4K/竖屏高分区及全高自定义分区重启后被腰斩。
    const bool taller_than_work = f.h > wh;
    if (taller_than_work) {
      bool restored = false;
      for (const auto& d : defaults) {
        if (d.id == f.id && d.h >= kMinH) {
          f.h = d.h;
          restored = true;
          break;
        }
      }
      if (!restored) {
        f.h = (std::max)(kMinH, wh * 40 / 100);
      }
      if (f.y + f.h > work.bottom) {
        f.y = work.top;
      }
    }
    RECT rc{f.x, f.y, f.x + f.w, f.y + f.h};
    const bool mostly_off =
        rc.right < virt.left + 40 || rc.bottom < virt.top + 40 ||
        rc.left > virt.right - 40 || rc.top > virt.bottom - 40;
    if (mostly_off) {
      // Rescue onto the nearest work area (fallback: primary).
      POINT pt{primary.left + 80, primary.top + 80};
      const RECT rescue = WorkAreaAtPoint(pt);
      f.x = rescue.left + 40 + cascade * 28;
      f.y = rescue.top + 40 + cascade * 28;
      ++cascade;
      RECT placed{f.x, f.y, f.x + f.w, f.y + f.h};
      ClampRectToWorkArea(&placed);
      f.x = placed.left;
      f.y = placed.top;
      f.w = placed.right - placed.left;
      f.h = placed.bottom - placed.top;
    } else {
      ClampRectToWorkArea(&rc);
      f.x = rc.left;
      f.y = rc.top;
      f.w = rc.right - rc.left;
      f.h = rc.bottom - rc.top;
    }
    // Keep G3 page overrides from re-promoting corrupt heights on next load.
    // A1: only for seats on a monitor that still exists — a tall seat on an
    // unplugged taller monitor is not corruption, and capping it here
    // would persist the smaller height over the original.
    for (auto& kv : f.page_geometries) {
      const RECT pg_rc{kv.second.x, kv.second.y, kv.second.x + kv.second.w,
                       kv.second.y + kv.second.h};
      // 仅修复仍连接在当前物理显示器上且高度超出该显示器工作区的异常页几何；
      // 已拔掉的更高副屏上的合法高分区保留不动。
      if (MonitorFromRect(&pg_rc, MONITOR_DEFAULTTONULL) != nullptr) {
        const RECT pg_work = WorkAreaForRect(pg_rc);
        const int pg_wh =
            (std::max)(1, static_cast<int>(pg_work.bottom - pg_work.top));
        if (kv.second.h > pg_wh) {
          kv.second.h = pg_wh;
        }
      }
    }
    if (f.x != before.x || f.y != before.y || f.w != before.w ||
        f.h != before.h) {
      SyncPageGeometryFromTopLevel(&f, f.page);
      ++changed;
    }
  }
  // Heavy pairwise overlap on the same page → cascade later fence right.
  for (size_t i = 0; i < fences->size(); ++i) {
    for (size_t j = i + 1; j < fences->size(); ++j) {
      auto& a = (*fences)[i];
      auto& b = (*fences)[j];
      if (a.page != b.page || !a.visible || !b.visible) {
        continue;
      }
      // Tabbed fences intentionally share identical geometry on the same page.
      if (!a.tab_group.empty() && a.tab_group == b.tab_group) {
        continue;
      }
      const int ax2 = a.x + a.w;
      const int ay2 = a.y + a.h;
      const int bx2 = b.x + b.w;
      const int by2 = b.y + b.h;
      const int ix = (std::max)(0, (std::min)(ax2, bx2) - (std::max)(a.x, b.x));
      const int iy = (std::max)(0, (std::min)(ay2, by2) - (std::max)(a.y, b.y));
      const int inter = ix * iy;
      if (inter <= 0) {
        continue;
      }
      const int smaller = (std::min)(a.w * a.h, b.w * b.h);
      if (smaller <= 0 || inter * 2 < smaller) {
        continue;
      }
      FenceLayout before = b;
      b.x = a.x + a.w;
      RECT rc{b.x, b.y, b.x + b.w, b.y + b.h};
      ClampRectToWorkArea(&rc);
      b.x = rc.left;
      b.y = rc.top;
      b.w = rc.right - rc.left;
      b.h = rc.bottom - rc.top;
      if (b.x != before.x || b.y != before.y || b.w != before.w ||
          b.h != before.h) {
        SyncPageGeometryFromTopLevel(&b, b.page);
        ++changed;
      }
    }
  }
  return changed;
}

bool PrepareDestinationProfileForDisplayChange(const RECT& old_work,
                                               const RECT& new_work) {
  // Fences-class: size restore is fingerprint profile / donor ratios in
  // LoadAppState — never unary-scale every fence by primary work delta (that
  // stretched secondary-monitor fences and ×10'd heights on hotplug stubs).
  (void)old_work;
  (void)new_work;
  AppState state = LoadAppState();
  if (state.fences.empty()) {
    return false;
  }
  const int n = HealFenceLayouts(&state.fences);
  // Align G3 absolutes with healed top-level so the next promote cannot
  // resurrect pre-switch pixels.
  for (auto& f : state.fences) {
    SyncPageGeometryFromTopLevel(&f, f.page);
  }
  state.last_display_fingerprint = DisplayFingerprint();
  if (n <= 0) {
    // Still rewrite page_geometries sync even when heal was a no-op.
    return SaveAppState(state);
  }
  LogLine(L"[layout] display converge healed %d fence(s) (no primary scale)", n);
  return SaveAppState(state);
}

// ---------------------------------------------------------------------------
// G1 / G2 / G3 — pure geometry (see layout.h).
// ---------------------------------------------------------------------------
namespace {
int AbsInt(int v) { return v < 0 ? -v : v; }
}  // namespace

LayoutPoint SnapFencePosition(const LayoutRect& moving,
                              const std::vector<LayoutRect>& others,
                              const LayoutRect& work, int snap_px) {
  const int threshold = snap_px > 0 ? snap_px : 24;
  const int top_threshold = (std::min)(8, threshold);

  int x = moving.x;
  int y = moving.y;
  int w = moving.w < 1 ? 1 : moving.w;
  int h = moving.h < 1 ? 1 : moving.h;

  // 1) Screen work-area edges (Python snap_geometry). Top is tighter.
  if (AbsInt(x - work.x) <= threshold) {
    x = work.x;
  } else if (AbsInt((x + w) - work.right()) <= threshold) {
    x = work.right() - w;
  }
  if (AbsInt(y - work.y) <= top_threshold) {
    y = work.y;
  } else if (AbsInt((y + h) - work.bottom()) <= threshold) {
    y = work.bottom() - h;
  }

  // 2) Sibling edge / abut snap (Fences-class fence↔fence align). Pick the
  // closest candidate within threshold so multiple neighbors don't fight.
  {
    int best_dx = threshold + 1;
    int snap_x = x;
    auto try_x = [&](int nx) {
      const int d = AbsInt(nx - x);
      if (d <= threshold && d < best_dx) {
        best_dx = d;
        snap_x = nx;
      }
    };
    int best_dy = threshold + 1;
    int snap_y = y;
    auto try_y = [&](int ny) {
      const int d = AbsInt(ny - y);
      if (d <= threshold && d < best_dy) {
        best_dy = d;
        snap_y = ny;
      }
    };
    for (const auto& o : others) {
      if (o.w < 1 || o.h < 1) {
        continue;
      }
      try_x(o.x);            // left ↔ left
      try_x(o.right() - w);  // right ↔ right
      try_x(o.right());      // left abut other's right
      try_x(o.x - w);        // right abut other's left
      try_y(o.y);            // top ↔ top
      try_y(o.bottom() - h); // bottom ↔ bottom
      try_y(o.bottom());     // top abut other's bottom
      try_y(o.y - h);        // bottom abut other's top
    }
    if (best_dx <= threshold) {
      x = snap_x;
    }
    if (best_dy <= threshold) {
      y = snap_y;
    }
  }

  // 3) Always keep the result fully inside the work area.
  if (w > work.w) {
    w = work.w;
  }
  if (h > work.h) {
    h = work.h;
  }
  if (x < work.x) {
    x = work.x;
  }
  if (y < work.y) {
    y = work.y;
  }
  if (x + w > work.right()) {
    x = work.right() - w;
  }
  if (y + h > work.bottom()) {
    y = work.bottom() - h;
  }

  LayoutPoint out;
  out.x = x;
  out.y = y;
  return out;
}

void ResolveFenceCollisions(std::vector<LayoutRect>* rects, int min_w, int min_h) {
  if (!rects || rects->empty()) {
    return;
  }
  const int mw = min_w > 0 ? min_w : kFenceMinW;
  const int mh = min_h > 0 ? min_h : kFenceMinH;

  for (auto& r : *rects) {
    if (r.w < mw) {
      r.w = mw;
    }
    if (r.h < mh) {
      r.h = mh;
    }
  }

  // Python apply_siblings_rejection "move": at most 2 passes; push a later
  // rect off an earlier one along the dominant (center-delta) axis.
  for (int pass = 0; pass < 2; ++pass) {
    bool touched = false;
    for (size_t i = 0; i < rects->size(); ++i) {
      for (size_t j = i + 1; j < rects->size(); ++j) {
        LayoutRect& a = (*rects)[i];
        LayoutRect& b = (*rects)[j];
        if (!a.Overlaps(b)) {
          continue;
        }
        const int dx = a.center_x() - b.center_x();
        const int dy = a.center_y() - b.center_y();
        if (AbsInt(dx) >= AbsInt(dy)) {
          b.x = (dx >= 0) ? (a.x - b.w) : a.right();
        } else {
          b.y = (dy >= 0) ? (a.y - b.h) : a.bottom();
        }
        touched = true;
      }
    }
    if (!touched) {
      break;
    }
  }
}

FencePageGeometry FenceGeometryForPage(const FenceLayout& fence, int page) {
  const auto it = fence.page_geometries.find(page);
  if (it != fence.page_geometries.end()) {
    return it->second;
  }
  FencePageGeometry out;
  out.x = fence.x;
  out.y = fence.y;
  out.w = fence.w;
  out.h = fence.h;
  out.visible = fence.visible;
  out.collapsed = fence.collapsed;
  return out;
}

void SetFenceGeometryForPage(FenceLayout* fence, int page,
                             const FencePageGeometry& geo) {
  if (!fence) {
    return;
  }
  fence->page_geometries[page] = geo;
}
