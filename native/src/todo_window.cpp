#include "todo_window.h"

#include "desktop_shell.h"
#include "display_geom.h"
#include "i18n.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "toast.h"
#include "ui_theme.h"
#include "fence_style.h"
#include "theme_surface.h"

#include <Windows.h>

#include <objbase.h>
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::Callback;

namespace {
constexpr wchar_t kClass[] = L"DeskTidyNativeTodo";
constexpr wchar_t kHostClass[] = L"DeskTidyNativeTodoWeb";
constexpr UINT kTimerSaveDebounce = 1;
constexpr UINT kSaveDebounceMs = 400;

std::wstring TodosPath() { return JoinPath(NativeDataDir(), L"todos.json"); }
std::wstring TodosTxtPath() { return JoinPath(NativeDataDir(), L"todos.txt"); }
std::wstring TodosGeoPath() {
  return JoinPath(NativeDataDir(), L"todos_geo.json");
}

int ReadGeoInt(const std::string& json, const char* key, int fallback) {
  const std::string needle = std::string("\"") + key + "\"";
  size_t p = json.find(needle);
  if (p == std::string::npos) {
    return fallback;
  }
  p = json.find(':', p);
  if (p == std::string::npos) {
    return fallback;
  }
  return atoi(json.c_str() + p + 1);
}

bool ReadTextFile(const std::wstring& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  *out = ss.str();
  return true;
}

// Index just past the closing quote of a JSON string starting at s[start]=='"'.
size_t SkipJsonString(const std::string& s, size_t start) {
  size_t i = start + 1;
  while (i < s.size()) {
    if (s[i] == '\\') {
      i += 2;
      continue;
    }
    if (s[i] == '"') {
      return i + 1;
    }
    ++i;
  }
  return s.size();
}

// Index just past the JSON value starting at s[start].
size_t SkipJsonValue(const std::string& s, size_t start) {
  if (start >= s.size()) {
    return start;
  }
  const char c = s[start];
  if (c == '"') {
    return SkipJsonString(s, start);
  }
  if (c == '{' || c == '[') {
    int depth = 0;
    for (size_t i = start; i < s.size(); ++i) {
      if (s[i] == '"') {
        i = SkipJsonString(s, i) - 1;
        continue;
      }
      if (s[i] == '{' || s[i] == '[') {
        ++depth;
      } else if (s[i] == '}' || s[i] == ']') {
        --depth;
        if (depth == 0) {
          return i + 1;
        }
      }
    }
    return s.size();
  }
  size_t i = start;
  while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
         s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') {
    ++i;
  }
  return i;
}

std::string UnescapeJsonString(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c != '\\' || i + 1 >= s.size()) {
      out.push_back(c);
      continue;
    }
    const char n = s[i + 1];
    switch (n) {
      case '"': out.push_back('"'); ++i; break;
      case '\\': out.push_back('\\'); ++i; break;
      case '/': out.push_back('/'); ++i; break;
      case 'b': out.push_back('\b'); ++i; break;
      case 'f': out.push_back('\f'); ++i; break;
      case 'n': out.push_back('\n'); ++i; break;
      case 'r': out.push_back('\r'); ++i; break;
      case 't': out.push_back('\t'); ++i; break;
      case 'u': {
        auto parse_hex4 = [&](size_t pos, unsigned* out_cp) -> bool {
          if (pos + 4 > s.size()) return false;
          unsigned v = 0;
          for (int k = 0; k < 4; ++k) {
            const char h = s[pos + k];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f') v |= static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') v |= static_cast<unsigned>(h - 'A' + 10);
            else return false;
          }
          *out_cp = v;
          return true;
        };
        unsigned cp = 0;
        if (parse_hex4(i + 2, &cp)) {
          if (cp >= 0xD800 && cp <= 0xDBFF && i + 11 < s.size() &&
              s[i + 6] == '\\' && s[i + 7] == 'u') {
            unsigned low = 0;
            if (parse_hex4(i + 8, &low) && low >= 0xDC00 && low <= 0xDFFF) {
              cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
              i += 6;
            }
          }
          if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
          } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
          i += 5;
        } else {
          out.push_back('\\');
          out.push_back('u');
          ++i;
        }
        break;
      }
      default: out.push_back(n); ++i; break;
    }
  }
  return out;
}

std::string EscapeJsonString(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          sprintf_s(buf, "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

// Split a JSON object (s points at '{') into raw "key":value fragments.
std::vector<std::string> ParseJsonObjectPairs(const std::string& s,
                                              size_t obj_start) {
  std::vector<std::string> pairs;
  size_t i = obj_start + 1;
  while (i < s.size()) {
    while (i < s.size() &&
           (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n' ||
            s[i] == ',')) {
      ++i;
    }
    if (i >= s.size() || s[i] == '}') {
      break;
    }
    if (s[i] != '"') {
      ++i;
      continue;
    }
    const size_t key_end = SkipJsonString(s, i);
    size_t colon = key_end;
    while (colon < s.size() &&
           (s[colon] == ' ' || s[colon] == '\t' || s[colon] == '\r' ||
            s[colon] == '\n')) {
      ++colon;
    }
    if (colon >= s.size() || s[colon] != ':') {
      break;
    }
    size_t val_start = colon + 1;
    while (val_start < s.size() &&
           (s[val_start] == ' ' || s[val_start] == '\t' ||
            s[val_start] == '\r' || s[val_start] == '\n')) {
      ++val_start;
    }
    const size_t val_end = SkipJsonValue(s, val_start);
    pairs.push_back(s.substr(i, val_end - i));
    i = val_end;
  }
  return pairs;
}

void SplitRawPair(const std::string& raw, std::string* key,
                  std::string* value) {
  if (raw.empty() || raw[0] != '"') {
    key->clear();
    value->clear();
    return;
  }
  const size_t key_end = SkipJsonString(raw, 0);
  if (key_end == std::string::npos || key_end < 2) {
    key->clear();
    value->clear();
    return;
  }
  size_t colon = key_end;
  while (colon < raw.size() &&
         (raw[colon] == ' ' || raw[colon] == '\t' || raw[colon] == '\r' ||
          raw[colon] == '\n')) {
    ++colon;
  }
  if (colon < raw.size() && raw[colon] == ':') {
    ++colon;
  }
  while (colon < raw.size() &&
         (raw[colon] == ' ' || raw[colon] == '\t' || raw[colon] == '\r' ||
          raw[colon] == '\n')) {
    ++colon;
  }
  *value = raw.substr(colon);
  *key = UnescapeJsonString(raw.substr(1, key_end - 2));
}

std::string ParseJsonStringValue(const std::string& raw) {
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
    return UnescapeJsonString(raw.substr(1, raw.size() - 2));
  }
  return {};
}

std::string NewTodoId() {
  static std::mt19937 rng(std::random_device{}());
  std::uniform_int_distribution<int> dist(0, 15);
  static const char kHex[] = "0123456789abcdef";
  std::string s(12, '0');
  for (char& c : s) {
    c = kHex[dist(rng)];
  }
  return s;
}

std::string NowTodoTimestamp() {
  SYSTEMTIME st{};
  GetLocalTime(&st);
  char buf[32];
  sprintf_s(buf, "%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond);
  return buf;
}

TodoWindow::Item NewTodoItem(const std::wstring& text, bool done) {
  TodoWindow::Item it;
  it.done = done;
  it.text = text;
  it.id = NewTodoId();
  it.created_at = NowTodoTimestamp();
  return it;
}

// Atomic UTF-8 write via the shared helper (unique temp + .bak + replace).
void SaveStringAtomic(const std::string& data, const std::wstring& path) {
  AtomicWriteUtf8File(path, data);
}

std::string SerializeTodos(const std::vector<TodoWindow::Item>& items) {
  std::ostringstream os;
  os << "{\n  \"version\": 1,\n  \"items\": [\n";
  for (size_t i = 0; i < items.size(); ++i) {
    const auto& it = items[i];
    os << "    {\n";
    os << "      \"id\": \"" << EscapeJsonString(it.id.empty() ? NewTodoId() : it.id)
       << "\",\n";
    os << "      \"text\": \"" << EscapeJsonString(NarrowUtf8(it.text))
       << "\",\n";
    os << "      \"done\": " << (it.done ? "true" : "false") << ",\n";
    os << "      \"created_at\": \"" << EscapeJsonString(it.created_at) << "\"";
    for (const auto& e : it.extra) {
      os << ",\n      " << e;
    }
    os << "\n    }";
    if (i + 1 < items.size()) {
      os << ",";
    }
    os << "\n";
  }
  os << "  ]\n}\n";
  return os.str();
}

TodoWindow::Item ParseTodoItem(const std::string& obj) {
  TodoWindow::Item it;
  for (const auto& raw : ParseJsonObjectPairs(obj, 0)) {
    std::string key, value;
    SplitRawPair(raw, &key, &value);
    if (key == "text") {
      it.text = WidenUtf8(ParseJsonStringValue(value));
    } else if (key == "done") {
      it.done = (value == "true");
    } else if (key == "id") {
      it.id = ParseJsonStringValue(value);
    } else if (key == "created_at") {
      it.created_at = ParseJsonStringValue(value);
    } else {
      it.extra.push_back(raw);
    }
  }
  return it;
}

void ParseTodosJson(const std::string& json, std::vector<TodoWindow::Item>* out) {
  const size_t arr = json.find('[');
  if (arr == std::string::npos) {
    return;
  }
  int depth = 0;
  size_t arr_end = std::string::npos;
  for (size_t i = arr; i < json.size(); ++i) {
    if (json[i] == '"') {
      i = SkipJsonString(json, i) - 1;
      continue;
    }
    if (json[i] == '[') {
      ++depth;
    } else if (json[i] == ']') {
      --depth;
      if (depth == 0) {
        arr_end = i;
        break;
      }
    }
  }
  if (arr_end == std::string::npos) {
    return;
  }
  size_t p = arr + 1;
  while (p < arr_end) {
    while (p < arr_end &&
           (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' ||
            json[p] == '\n' || json[p] == ',')) {
      ++p;
    }
    if (p >= arr_end) {
      break;
    }
    if (json[p] != '{') {
      const size_t e = SkipJsonValue(json, p);
      p = (e > p) ? e : p + 1;
      continue;
    }
    const size_t e = SkipJsonValue(json, p);
    TodoWindow::Item it = ParseTodoItem(json.substr(p, e - p));
    if (!it.text.empty() || it.done) {
      out->push_back(std::move(it));
    }
    p = e;
  }
}

// One-shot migration from the legacy todos.txt (line-per-item). Preserves the
// old [x]/[ ] done markers, generates id/created_at, then renames to .bak.
bool MigrateTodosTxt(const std::wstring& json_path) {
  const std::wstring txt_path = TodosTxtPath();
  const DWORD a = GetFileAttributesW(txt_path.c_str());
  if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) {
    return false;
  }
  std::string txt;
  if (!ReadTextFile(txt_path, &txt)) {
    return false;
  }
  std::vector<TodoWindow::Item> items;
  const std::wstring text = WidenUtf8(txt);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t eol = text.find_first_of(L"\r\n", pos);
    if (eol == std::wstring::npos) {
      eol = text.size();
    }
    std::wstring line = text.substr(pos, eol - pos);
    pos = eol;
    while (pos < text.size() && (text[pos] == L'\r' || text[pos] == L'\n')) {
      ++pos;
    }
    if (line.empty()) {
      continue;
    }
    bool done = false;
    if (line.size() >= 4 &&
        (line.compare(0, 4, L"[x] ") == 0 || line.compare(0, 4, L"[X] ") == 0)) {
      done = true;
      line = line.substr(4);
    } else if (line.size() >= 4 && line.compare(0, 4, L"[ ] ") == 0) {
      done = false;
      line = line.substr(4);
    } else if (line[0] == L'-') {
      line = line.substr(1);
      while (!line.empty() && line[0] == L' ') {
        line.erase(line.begin());
      }
    }
    if (!line.empty()) {
      items.push_back(NewTodoItem(line, done));
    }
  }
  SaveStringAtomic(SerializeTodos(items), json_path);
  MoveFileExW(txt_path.c_str(), (txt_path + L".bak").c_str(),
              MOVEFILE_REPLACE_EXISTING);
  return true;
}

// One-shot import from Python %USERPROFILE%\.desktidy\todos.json.
// Both sides share {"version":1,"items":[{id,text,done,created_at}]}.
bool MigratePythonTodos(const std::wstring& json_path) {
  wchar_t profile[MAX_PATH];
  const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    return false;
  }
  const std::wstring py_path =
      JoinPath(JoinPath(profile, L".desktidy"), L"todos.json");
  const DWORD a = GetFileAttributesW(py_path.c_str());
  if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) {
    return false;
  }
  std::string json;
  if (!ReadTextFile(py_path, &json)) {
    return false;
  }
  std::vector<TodoWindow::Item> items;
  ParseTodosJson(json, &items);
  if (items.empty()) {
    return false;
  }
  SaveStringAtomic(SerializeTodos(items), json_path);
  return true;
}

// ---------------------------------------------------------------------------
// Show placement (2026-12-11): unpinned todo card avoids covering fences.
// Candidates: beside the entry anchor (totp-card 口径: side + bottom
// aligned), work-area corners/edges, and slots flush beside each obstacle
// (catches narrow free strips the grid misses). Score = obstacle overlap
// area (obstacles inflated by a breathing gap) first, distance to the
// anchor (or to the current spot when no anchor, so an already-clear card
// stays put) second. All candidates clamped into the anchor's work area.
// ---------------------------------------------------------------------------
long long OverlapArea(const RECT& a, const RECT& b) {
  const long long w =
      static_cast<long long>((std::min)(a.right, b.right)) -
      (std::max)(a.left, b.left);
  const long long h =
      static_cast<long long>((std::min)(a.bottom, b.bottom)) -
      (std::max)(a.top, b.top);
  return (w > 0 && h > 0) ? w * h : 0;
}

RECT PickTodoSpot(int w, int h, const RECT& work, const RECT* anchor,
                  const RECT& current,
                  const std::vector<RECT>& obstacles) {
  constexpr int kGap = 12;     // breathing room around fences / anchor
  constexpr int kMargin = 8;   // work-area inset (totp card 口径)
  std::vector<POINT> cand;
  auto add = [&](int x, int y) {
    x = (std::max)(static_cast<int>(work.left) + kMargin,
                   (std::min)(x, static_cast<int>(work.right) - kMargin - w));
    y = (std::max)(static_cast<int>(work.top) + kMargin,
                   (std::min)(y, static_cast<int>(work.bottom) - kMargin - h));
    cand.push_back({x, y});
  };
  // Current spot first: zero overlap + zero distance keeps it in place.
  add(current.left, current.top);
  if (anchor) {
    add(anchor->right + kGap, anchor->bottom - h);   // right, bottom-aligned
    add(anchor->left - kGap - w, anchor->bottom - h);  // left, bottom-aligned
    add(anchor->right + kGap, anchor->top);          // right, top-aligned
    add(anchor->left - kGap - w, anchor->top);       // left, top-aligned
    add(anchor->left, anchor->top - kGap - h);       // above
    add(anchor->left, anchor->bottom + kGap);        // below
    add(anchor->right - w, anchor->top - kGap - h);  // above, right-aligned
    add(anchor->right - w, anchor->bottom + kGap);   // below, right-aligned
  }
  const int mid_x = (work.left + work.right - w) / 2;
  const int mid_y = (work.top + work.bottom - h) / 2;
  add(work.left + 16, work.top + 16);
  add(work.right - 16 - w, work.top + 16);
  add(work.left + 16, work.bottom - 16 - h);
  add(work.right - 16 - w, work.bottom - 16 - h);
  add(work.left + 16, mid_y);
  add(work.right - 16 - w, mid_y);
  add(mid_x, work.top + 16);
  add(mid_x, work.bottom - 16 - h);
  // Flush beside each obstacle (cap keeps candidate count bounded).
  const size_t n = (std::min)(obstacles.size(), static_cast<size_t>(32));
  for (size_t i = 0; i < n; ++i) {
    const RECT& o = obstacles[i];
    add(o.right + kGap, o.top);
    add(o.right + kGap, o.bottom - h);
    add(o.left - kGap - w, o.top);
    add(o.left - kGap - w, o.bottom - h);
    add(o.left, o.bottom + kGap);
    add(o.right - w, o.bottom + kGap);
    add(o.left, o.top - kGap - h);
    add(o.right - w, o.top - kGap - h);
  }
  const POINT ref = anchor
                        ? POINT{(anchor->left + anchor->right) / 2,
                                (anchor->top + anchor->bottom) / 2}
                        : POINT{(current.left + current.right) / 2,
                                (current.top + current.bottom) / 2};
  RECT best{current.left, current.top, current.left + w, current.top + h};
  long long best_score = -1;
  for (const POINT& p : cand) {
    const RECT rc{p.x, p.y, p.x + w, p.y + h};
    long long overlap = 0;
    for (const RECT& o : obstacles) {
      const RECT inflated{o.left - kGap, o.top - kGap, o.right + kGap,
                          o.bottom + kGap};
      overlap += OverlapArea(rc, inflated);
    }
    const long long dx = (rc.left + rc.right) / 2 - ref.x;
    const long long dy = (rc.top + rc.bottom) / 2 - ref.y;
    // Overlap dominates (1px² of fence cover outweighs any distance on a
    // desktop); distance only breaks ties among equally-clear spots.
    const long long score = overlap * 100000 + dx * dx + dy * dy;
    if (best_score < 0 || score < best_score) {
      best_score = score;
      best = rc;
    }
  }
  return best;
}

}  // namespace

bool TodoWindow::Create(HINSTANCE instance) {
  if (hwnd_) {
    Destroy();
  }
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = TodoWindow::WndProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  // Transparent host — card chrome lives in todo.html (Python sticky feel).
  wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(NULL_BRUSH));
  wc.lpszClassName = kClass;
  RegisterClassExW(&wc);

  // Default: left side of work area. 300×320 fits header + empty state
  // + add bar without scrolling (2026-12-11 redesign).
  const RECT work = PrimaryWorkArea();
  const int ww = 300;
  const int wh = 320;
  const int def_x = work.left + 48;
  const int def_y =
      work.top + (std::max)(80, static_cast<int>(work.bottom - work.top - wh) / 4);
  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE, kClass, L"待办",
      WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN, def_x, def_y, ww, wh,
      nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  // Near-opaque; card itself uses CSS rgba translucency over wallpaper.
  SetLayeredWindowAttributes(hwnd_, 0, 250, LWA_ALPHA);
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  LoadGeo();
  Load();
  // WebView2 is created lazily on first Show() — creating it during boot
  // spun up a browser process that delayed the desktop fences from painting.
  return true;
}

bool TodoWindow::CreateWebView() {
  if (web_available_ || controller_ || web_init_in_flight_ || !hwnd_) {
    return web_available_;
  }
  static bool host_reg = false;
  if (!host_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(NULL_BRUSH));
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);
    host_reg = true;
  }
  if (!host_ || !IsWindow(host_)) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    host_ = CreateWindowExW(0, kHostClass, L"", WS_CHILD | WS_VISIBLE, 0, 0,
                            rc.right, rc.bottom, hwnd_, nullptr,
                            GetModuleHandleW(nullptr), nullptr);
    if (!host_) {
      return false;
    }
  }
  const std::wstring user_data = JoinPath(NativeDataDir(), L"webview2-todo");
  CreateDirectoryW(user_data.c_str(), nullptr);
  if (!alive_) {
    alive_ = std::make_shared<bool>(true);
  }
  const auto alive = alive_;
  web_init_in_flight_ = true;
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, user_data.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, alive](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (!alive || !*alive) {
              return S_OK;
            }
            if (FAILED(result) || !env || !hwnd_ || !host_ ||
                !IsWindow(host_)) {
              web_init_in_flight_ = false;
              return S_OK;
            }
            const HRESULT hr2 = env->CreateCoreWebView2Controller(
                host_,
                Callback<
                    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [this, alive](HRESULT result2,
                                  ICoreWebView2Controller* controller) -> HRESULT {
                      if (!alive || !*alive) {
                        if (controller) controller->Close();
                        return S_OK;
                      }
                      web_init_in_flight_ = false;
                      if (FAILED(result2) || !controller) {
                        return S_OK;
                      }
                      if (!hwnd_ || !host_ || !IsWindow(host_) || controller_) {
                        controller->Close();
                        return S_OK;
                      }
                      controller_ = controller;
                      controller->AddRef();
                      ICoreWebView2* web = nullptr;
                      if (FAILED(controller->get_CoreWebView2(&web)) || !web) {
                        controller->Close();
                        controller->Release();
                        controller_ = nullptr;
                        return S_OK;
                      }
                      webview_ = web;
                      web_available_ = true;
                      ResizeWebView();
                      controller->put_IsVisible(TRUE);
                      web->add_WebMessageReceived(
                          Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                              [this, alive](ICoreWebView2*,
                                            ICoreWebView2WebMessageReceivedEventArgs*
                                                args) -> HRESULT {
                                if (!alive || !*alive) return S_OK;
                                LPWSTR raw = nullptr;
                                if (SUCCEEDED(args->TryGetWebMessageAsString(
                                        &raw)) &&
                                    raw) {
                                  OnWebMessage(raw);
                                  CoTaskMemFree(raw);
                                }
                                return S_OK;
                              })
                              .Get(),
                          nullptr);
                      web->add_NavigationCompleted(
                          Callback<ICoreWebView2NavigationCompletedEventHandler>(
                              [this, alive](ICoreWebView2*,
                                            ICoreWebView2NavigationCompletedEventArgs*
                                                args) -> HRESULT {
                                if (!alive || !*alive) return S_OK;
                                BOOL ok = FALSE;
                                if (args) {
                                  args->get_IsSuccess(&ok);
                                }
                                if (ok) {
                                  web_ready_ = true;
                                  PushState();
                                }
                                return S_OK;
                              })
                              .Get(),
                          nullptr);
                      NavigateHome();
                      return S_OK;
                    })
                    .Get());
            if (FAILED(hr2)) {
              web_init_in_flight_ = false;
            }
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    web_init_in_flight_ = false;
    return false;
  }
  return true;
}

void TodoWindow::DestroyWebView() {
  if (alive_) {
    *alive_ = false;
  }
  alive_ = std::make_shared<bool>(true);
  web_init_in_flight_ = false;
  // Close the controller BEFORE dropping the ICoreWebView2 reference: the
  // controller owns the browser process and its message pump, and the
  // WebMessageReceived handler captures `this` with a bare pointer. Releasing
  // the WebView first left a live pump able to call into this half-destroyed
  // object. (Same ordering bug fixed in NotesWebView.)
  if (controller_) {
    static_cast<ICoreWebView2Controller*>(controller_)->Close();
    static_cast<ICoreWebView2Controller*>(controller_)->Release();
    controller_ = nullptr;
  }
  if (webview_) {
    static_cast<ICoreWebView2*>(webview_)->Release();
    webview_ = nullptr;
  }
  if (host_) {
    DestroyWindow(host_);
    host_ = nullptr;
  }
  web_available_ = false;
  web_ready_ = false;
}

void TodoWindow::ResizeWebView() {
  if (!host_ || !hwnd_) {
    return;
  }
  RECT rc{};
  GetClientRect(hwnd_, &rc);
  MoveWindow(host_, 0, 0, rc.right, rc.bottom, TRUE);
  if (controller_) {
    RECT bounds{0, 0, rc.right, rc.bottom};
    static_cast<ICoreWebView2Controller*>(controller_)->put_Bounds(bounds);
  }
}

void TodoWindow::NavigateHome() {
  if (!webview_) {
    return;
  }
  const std::wstring html = MistFindAssetHtml(L"overlays\\todo.html");
  if (html.empty()) {
    return;
  }
  std::wstring url = html;
  for (auto& c : url) {
    if (c == L'\\') {
      c = L'/';
    }
  }
  static_cast<ICoreWebView2*>(webview_)->Navigate((L"file:///" + url).c_str());
}

void TodoWindow::ApplyUiTheme(const std::string& ui_theme) {
  ui_theme_ = NormalizeUiTheme(ui_theme);
  PushState();
}

void TodoWindow::ApplyFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp = preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == preset_fp_) {
    return;  // 同预设重推不重发整包 state；显示时 PushState 读最新
  }
  preset_fp_ = fp;
  PushState();
}

void TodoWindow::PushState() {
  if (!webview_ || !web_ready_) {
    return;
  }
  // 成套主题派生（2026-12-11 待办重做）：三停靠玻璃渐变（alpha 取
  // bubble 面口径，下止点 −14）+ plate 条目卡 + edge 发丝边 + sheen
  // 高光 + decor 母题色，与气泡簇同语言；accent 作字压 bg_mid 调整
  // 到 ≥4.5，填充走 ButtonFill/on_accent 对。预设槽为空时退回界面
  // 主题 token 拼同形字段，页面只认这一套键。
  std::map<std::string, std::string> theme;
  int radius = 20;
  int plate_radius = 12;
  bool light = true;
  if (preset_) {
    const theme_surface::Palette pal = theme_surface::Derive(*preset_);
    const int alpha = pal.bubble_alpha;
    theme["bg_top"] = theme_surface::Rgba(pal.bg_top, pal.AlphaTop(alpha));
    theme["bg_mid"] = theme_surface::Rgba(pal.bg_mid, pal.AlphaMid(alpha));
    theme["bg_bottom"] =
        theme_surface::Rgba(pal.bg_bottom, pal.AlphaBottom(alpha));
    theme["plate"] = theme_surface::Rgba(
        theme_surface::RgbOf(pal.PlateArgb()),
        theme_surface::AlphaOf(pal.PlateArgb()));
    theme["plate_edge"] = theme_surface::Rgba(
        theme_surface::RgbOf(pal.plate_edge),
        (std::max)(theme_surface::AlphaOf(pal.plate_edge), 36));
    theme["edge"] = theme_surface::Rgba(
        theme_surface::RgbOf(pal.edge),
        (std::max)(theme_surface::AlphaOf(pal.edge), 90));
    theme["sheen"] = theme_surface::Rgba(
        theme_surface::RgbOf(pal.sheen), theme_surface::AlphaOf(pal.sheen));
    theme["decor"] = theme_surface::Rgba(
        theme_surface::RgbOf(pal.decor),
        (std::max)(theme_surface::AlphaOf(pal.decor), 120));
    theme["text"] = theme_surface::Hex(pal.ink);
    theme["muted"] = theme_surface::Hex(pal.muted);
    theme["accent"] = theme_surface::Hex(
        theme_surface::AccentForBase(pal.accent, pal.bg_mid));
    theme["accent_fill"] =
        theme_surface::Hex(theme_surface::ButtonFill(pal.accent));
    theme["on_accent"] = theme_surface::Hex(pal.on_accent);
    theme["accent_soft"] = theme_surface::Rgba(pal.accent, 36);
    theme["shadow"] = theme_surface::Rgba(
        theme_surface::RgbOf(pal.shadow), theme_surface::AlphaOf(pal.shadow));
    radius = pal.radius;
    plate_radius = pal.plate_radius;
    light = pal.light;
  } else {
    const auto vars = UiThemeCssVars(ui_theme_);
    auto get = [&](const char* key, const char* fallback) {
      const auto it = vars.find(key);
      return it == vars.end() ? std::string(fallback) : it->second;
    };
    theme["bg_top"] = get("card", "#FFFFFF");
    theme["bg_mid"] = get("card", "#FFFFFF");
    theme["bg_bottom"] = get("content", "#F3F6F8");
    theme["plate"] = get("card-sub", "#EDF1F4");
    theme["plate_edge"] = get("border", "#D9E1E8");
    theme["edge"] = get("border", "#D9E1E8");
    theme["sheen"] = "rgba(255, 255, 255, 0.35)";
    theme["decor"] = get("accent-border", "rgba(79, 126, 196, 0.45)");
    theme["text"] = get("text", "#22303E");
    theme["muted"] = get("muted", "#5C7185");
    theme["accent"] = get("accent", "#4F7EC4");
    theme["accent_fill"] = get("primary", "#4F7EC4");
    theme["on_accent"] = "#FFFFFF";
    theme["accent_soft"] = get("accent-soft", "rgba(79, 126, 196, 0.14)");
    theme["shadow"] = "rgba(31, 46, 61, 0.20)";
    light = NormalizeUiTheme(ui_theme_) != "obsidian";
  }
  // Title label matches Python sticky: 「待办」 (not 「待办便签」).
  std::wstring json = L"{\"type\":\"state\",\"title\":\"待办\",\"pinned\":";
  json += pinned_ ? L"true" : L"false";
  json += L",\"theme\":{";
  bool first = true;
  for (const auto& kv : theme) {
    if (!first) {
      json += L',';
    }
    first = false;
    json += L"\"" + WidenUtf8(kv.first) + L"\":\"" +
            MistJsonEscape(WidenUtf8(kv.second)) + L"\"";
  }
  json += L",\"radius\":" + std::to_wstring(radius);
  json += L",\"plate_radius\":" + std::to_wstring(plate_radius);
  json += light ? L",\"light\":true" : L",\"light\":false";
  json += L"},\"items\":[";
  for (size_t i = 0; i < items_.size(); ++i) {
    if (i) {
      json += L',';
    }
    json += L"{\"id\":\"";
    json += MistJsonEscape(WidenUtf8(items_[i].id));
    json += L"\",\"done\":";
    json += items_[i].done ? L"true" : L"false";
    json += L",\"text\":\"";
    json += MistJsonEscape(items_[i].text);
    json += L"\"}";
  }
  json += L"]}";
  auto* web = static_cast<ICoreWebView2*>(webview_);
  web->PostWebMessageAsString(json.c_str());
}

void TodoWindow::OnWebMessage(const std::wstring& json) {
  const std::wstring type = MistJsonStringField(json, L"type");
  if (type != L"action") {
    return;
  }
  const std::wstring id = MistJsonStringField(json, L"id");
  if (id == L"ready") {
    PushState();
  } else if (id == L"hide") {
    Hide();
  } else if (id == L"pin_toggle") {
    // 钉住开关：钉住=固定在当前位置，下次打开不自动避让；解除后
    // 下次打开恢复避开分区选位（当前不跳位，避免点开关就飞走）。
    pinned_ = !pinned_;
    PersistGeo();
    PushState();
  } else if (id == L"add") {
    // 添加区带文案回车直达；空文案同旧行为（空行行内编辑）。
    items_.insert(items_.begin(),
                  NewTodoItem(MistJsonStringField(json, L"text"), false));
    Save();
    PushState();
  } else if (id == L"clear") {
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [](const Item& it) { return it.done; }),
                 items_.end());
    Save();
    PushState();
  } else if (id == L"del" || id == L"toggle" || id == L"edit") {
    const std::string target_id = NarrowUtf8(MistJsonStringField(json, L"item_id"));
    int index = -1;
    if (!target_id.empty()) {
      for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].id == target_id) {
          index = static_cast<int>(i);
          break;
        }
      }
    } else {
      index = MistJsonIntField(json, L"index", -1);
    }
    if (index >= 0 && index < static_cast<int>(items_.size())) {
      if (id == L"del") {
        items_.erase(items_.begin() + index);
        Save();
        PushState();
      } else if (id == L"toggle") {
        items_[static_cast<size_t>(index)].done =
            json.find(L"\"done\":true") != std::wstring::npos;
        std::stable_partition(items_.begin(), items_.end(),
                              [](const Item& it) { return !it.done; });
        Save();
        PushState();
      } else if (id == L"edit") {
        items_[static_cast<size_t>(index)].text =
            MistJsonStringField(json, L"text");
        dirty_ = true;
        if (hwnd_) {
          SetTimer(hwnd_, kTimerSaveDebounce, kSaveDebounceMs, nullptr);
        }
      }
    }
  } else if (id == L"drag_start") {
    dragging_ = true;
    // 使用 Win32 物理光标坐标，避免 WebView2 CSS 逻辑坐标在高 DPI 下拖拽失步。
    GetCursorPos(&drag_origin_);
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    win_origin_ = {wr.left, wr.top};
  } else if (id == L"drag_move" && dragging_) {
    POINT pt{};
    GetCursorPos(&pt);
    RECT cur{};
    GetWindowRect(hwnd_, &cur);
    const int nx = win_origin_.x + (pt.x - drag_origin_.x);
    const int ny = win_origin_.y + (pt.y - drag_origin_.y);
    RECT rc{nx, ny, nx + (cur.right - cur.left), ny + (cur.bottom - cur.top)};
    ClampRectToWorkArea(&rc);
    SetWindowPos(hwnd_, nullptr, rc.left, rc.top, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  } else if (id == L"drag_end") {
    dragging_ = false;
    pinned_ = true;  // 拖动即钉住：用户亲手放的位置不被避让覆盖
    RECT rc{};
    if (GetWindowRect(hwnd_, &rc)) {
      ClampRectToWorkArea(&rc);
      SetWindowPos(hwnd_, nullptr, rc.left, rc.top, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    PersistGeo();
    PushState();  // 钉子按钮点亮
    AttachOverlayToDesktop(hwnd_, true);
    PlaceOverlayInDesktopBand(hwnd_, true);
  }
}

void TodoWindow::Destroy() {
  PersistGeo();
  if (loaded_ && dirty_) {
    Save();
  }
  DestroyWebView();
  if (hwnd_) {
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
}

void TodoWindow::PlaceForShow(const RECT* anchor,
                              const std::vector<RECT>& obstacles) {
  RECT cur{};
  if (!hwnd_ || !GetWindowRect(hwnd_, &cur)) {
    return;
  }
  const int w = cur.right - cur.left;
  const int h = cur.bottom - cur.top;
  if (pinned_) {
    // 钉住位置不被自动避让覆盖；分辨率/多屏变化后只钳回可见工作区。
    RECT rc = cur;
    ClampRectToWorkArea(&rc);
    if (rc.left != cur.left || rc.top != cur.top) {
      SetWindowPos(hwnd_, nullptr, rc.left, rc.top, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    return;
  }
  const POINT ref = anchor
                        ? POINT{(anchor->left + anchor->right) / 2,
                                (anchor->top + anchor->bottom) / 2}
                        : POINT{(cur.left + cur.right) / 2,
                                (cur.top + cur.bottom) / 2};
  const RECT work = WorkAreaAtPoint(ref);
  std::vector<RECT> obs = obstacles;
  if (anchor) {
    obs.push_back(*anchor);  // 别盖住宠物/灵动岛本体
  }
  const RECT spot = PickTodoSpot(w, h, work, anchor, cur, obs);
  // Position while still hidden so the card never flashes at the old spot.
  SetWindowPos(hwnd_, nullptr, spot.left, spot.top, 0, 0,
               SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void TodoWindow::Show() { ShowPlaced(nullptr, {}); }

void TodoWindow::ShowPlaced(const RECT* anchor,
                            const std::vector<RECT>& obstacles) {
  if (!hwnd_) {
    return;
  }
  if (!web_available_ && !CreateWebView()) {
    ShowToast(L"桌面待办需要 WebView2 Runtime 支持");
    return;
  }
  if (!IsWindowVisible(hwnd_)) {
    PlaceForShow(anchor, obstacles);
  }
  ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  AttachOverlayToDesktop(hwnd_, true);
  PlaceOverlayInDesktopBand(hwnd_, true);
  RaiseOverlayInDesktopBand(hwnd_);
  PushState();
}

void TodoWindow::Hide() {
  PersistGeo();
  if (loaded_ && dirty_) {
    Save();
  }
  if (hwnd_) {
    ShowWindow(hwnd_, SW_HIDE);
  }
}

void TodoWindow::LoadGeo() {
  std::ifstream in(TodosGeoPath());
  if (!in || !hwnd_) {
    return;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  constexpr int kUnsetCoord = INT_MIN;
  const int x = ReadGeoInt(json, "x", kUnsetCoord);
  const int y = ReadGeoInt(json, "y", kUnsetCoord);
  // Width clamped like Python (_MIN_W=220 … _MAX_W=420).
  const int w = (std::max)(220, (std::min)(420, ReadGeoInt(json, "w", 300)));
  const int h = (std::max)(200, ReadGeoInt(json, "h", 320));
  // 旧 geo 无 pinned 字段：按未钉住处理，打开时自动避开分区选位
  // （尺寸保留，旧坐标只作选位参考）；拖动一次即钉住。
  pinned_ = ReadGeoInt(json, "pinned", 0) != 0;
  if (x == kUnsetCoord || y == kUnsetCoord) {
    return;
  }
  RECT rc{x, y, x + w, y + h};
  ClampRectToWorkArea(&rc);
  SetWindowPos(hwnd_, nullptr, rc.left, rc.top, rc.right - rc.left,
               rc.bottom - rc.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

void TodoWindow::PersistGeo() {
  if (!hwnd_) {
    return;
  }
  RECT rc{};
  GetWindowRect(hwnd_, &rc);
  const std::wstring path = TodosGeoPath();
  const std::wstring tmp = path + L".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      return;
    }
    out << "{\n  \"x\":" << rc.left << ",\n  \"y\":" << rc.top
        << ",\n  \"w\":" << (rc.right - rc.left) << ",\n  \"h\":"
        << (rc.bottom - rc.top) << ",\n  \"pinned\":" << (pinned_ ? 1 : 0)
        << "\n}\n";
    out.flush();
    if (!out.good()) {
      out.close();
      DeleteFileW(tmp.c_str());
      return;
    }
  }
  if (!MoveFileExW(tmp.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp.c_str());
  }
}

void TodoWindow::Load() {
  items_.clear();
  std::string json;
  bool have_file = ReadTextFile(TodosPath(), &json);
  if (!have_file && MigratePythonTodos(TodosPath())) {
    have_file = ReadTextFile(TodosPath(), &json);
  }
  if (!have_file && MigrateTodosTxt(TodosPath())) {
    have_file = ReadTextFile(TodosPath(), &json);
  }
  if (!have_file) {
    items_.push_back(NewTodoItem(Tr("todo_sample"), false));
    loaded_ = true;
    return;
  }
  ParseTodosJson(json, &items_);
  // 合法的空待办文件形如 {"version": 1, "items": []}，不得误判为损坏；
  // 若文件损坏（包括断电导致的 0 字节、全 NUL 或半截 JSON），均回退读取 .bak 备份。
  const bool valid_empty_json =
      json.find("\"items\"") != std::string::npos &&
      json.find('[') != std::string::npos &&
      json.find(']') != std::string::npos &&
      json.find('}') != std::string::npos;
  if (items_.empty() && !valid_empty_json) {
    std::string bak;
    if (ReadTextFile(TodosPath() + L".bak", &bak) && !bak.empty()) {
      ParseTodosJson(bak, &items_);
    }
  }
  loaded_ = true;
}

void TodoWindow::Save() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerSaveDebounce);
  }
  dirty_ = false;
  SaveStringAtomic(SerializeTodos(items_), TodosPath());
}

LRESULT CALLBACK TodoWindow::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                     LPARAM lparam) {
  TodoWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<TodoWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<TodoWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT TodoWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_TIMER:
      if (wparam == kTimerSaveDebounce) {
        Save();
        return 0;
      }
      break;
    case WM_SIZE:
      ResizeWebView();
      return 0;
    case WM_EXITSIZEMOVE:
      if (hwnd_) {
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        ClampRectToWorkArea(&rc);
        SetWindowPos(hwnd_, nullptr, rc.left, rc.top, rc.right - rc.left,
                     rc.bottom - rc.top, SWP_NOZORDER | SWP_NOACTIVATE);
        PersistGeo();
        AttachOverlayToDesktop(hwnd_, true);
        PlaceOverlayInDesktopBand(hwnd_, true);
      }
      return 0;
    case WM_CLOSE:
      Hide();
      return 0;
    case WM_DESTROY:
      if (dirty_) {
        Save();
      }
      DestroyWebView();
      hwnd_ = nullptr;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}
