#include "snapshot.h"
#include "gdiplus_encoder.h"

#include "desktop_items.h"
#include "display_geom.h"
#include "float_placements.h"
#include "log.h"
#include "i18n.h"
#include "paths_util.h"
#include "pin_store.h"
#include "shell_icons.h"
#include "snapshot_sidecar.h"

#include <Windows.h>
#include <Wincrypt.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

std::string Narrow(const std::wstring& ws) { return NarrowUtf8(ws); }

std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

void EnsureSnapGdiplus() {
  static std::once_flag once;
  std::call_once(once, []() {
    static ULONG_PTR token = 0;
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  });
}

std::string B64EncodeBytes(const BYTE* data, DWORD len) {
  if (!data || !len) {
    return {};
  }
  DWORD out_len = 0;
  CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                       nullptr, &out_len);
  std::string out(out_len, '\0');
  CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                       out.data(), &out_len);
  while (!out.empty() &&
         (out.back() == '\0' || out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  return out;
}

// 20×20 PNG data-URL for snapshot thumbs (real shell glyphs, not grey dots).
// Prefer DrawIconEx into a DIB — Gdiplus::Bitmap::FromHICON fails on some shells.
std::string IconToPngDataUrl(HICON icon, int size = 20) {
  if (!icon || size < 8) {
    return {};
  }
  EnsureSnapGdiplus();
  CLSID png{};
  if (GetPngEncoderClsid(&png) < 0) {
    return {};
  }

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = size;
  bmi.bmiHeader.biHeight = -size;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib || !bits) {
    if (dib) {
      DeleteObject(dib);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return {};
  }
  HGDIOBJ old = SelectObject(mem, dib);
  std::memset(bits, 0, static_cast<size_t>(size) * size * 4);
  DrawIconEx(mem, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
  auto* px = static_cast<BYTE*>(bits);
  const int n = size * size;
  int opaque = 0;
  for (int i = 0; i < n; ++i) {
    BYTE* p = px + i * 4;
    BYTE a = p[3];
    if (a == 0 && (p[0] | p[1] | p[2])) {
      a = 255;
    }
    if (a > 16) {
      ++opaque;
    }
    p[3] = a;
  }

  // Keep DIB alive until after PNG encode (Bitmap wraps px without copy).
  Gdiplus::Bitmap canvas(size, size, size * 4, PixelFormat32bppARGB, px);
  if (opaque < 4) {
    Gdiplus::Bitmap* src = Gdiplus::Bitmap::FromHICON(icon);
    if (src) {
      Gdiplus::Graphics g(&canvas);
      g.Clear(Gdiplus::Color(0, 0, 0, 0));
      g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
      g.DrawImage(src, 0, 0, size, size);
      delete src;
    }
  }

  IStream* stream = nullptr;
  std::string result;
  if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) == S_OK && stream) {
    if (canvas.Save(stream, &png, nullptr) == Gdiplus::Ok) {
      STATSTG stat{};
      if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME))) {
        const ULONG nbytes = static_cast<ULONG>(stat.cbSize.QuadPart);
        if (nbytes > 0 && nbytes <= 64 * 1024) {
          LARGE_INTEGER zero{};
          stream->Seek(zero, STREAM_SEEK_SET, nullptr);
          std::vector<BYTE> bytes(nbytes);
          ULONG read = 0;
          if (SUCCEEDED(stream->Read(bytes.data(), nbytes, &read)) &&
              read == nbytes) {
            const std::string b64 = B64EncodeBytes(bytes.data(), read);
            if (!b64.empty()) {
              result = "data:image/png;base64," + b64;
            }
          }
        }
      }
    }
    stream->Release();
  }

  SelectObject(mem, old);
  DeleteObject(dib);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return result;
}

std::string PathToPngDataUrl(const std::wstring& path) {
  if (path.empty()) {
    return {};
  }
  HICON icon = LoadItemIcon(path, 32);
  if (!icon) {
    return {};
  }
  std::string url = IconToPngDataUrl(icon, 20);
  DestroyIcon(icon);
  return url;
}

std::string EscapeJson(const std::string& s) { return EscapeJsonUtf8(s); }

std::wstring StripJsonExt(const std::wstring& path) {
  const std::wstring suf = L".json";
  if (path.size() >= suf.size() &&
      _wcsicmp(path.c_str() + (path.size() - suf.size()), suf.c_str()) == 0) {
    return path.substr(0, path.size() - suf.size());
  }
  return path;
}

std::wstring BaseName(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return path;
  }
  return path.substr(slash + 1);
}

std::wstring SanitizeName(const std::wstring& name) {
  std::wstring safe = name;
  for (auto& ch : safe) {
    if (ch < 0x20 || ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
        ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
      ch = L'_';
    }
  }
  // Trim trailing dots/spaces that Windows rejects as filenames.
  while (!safe.empty() && (safe.back() == L'.' || safe.back() == L' ')) {
    safe.pop_back();
  }
  // 拦截 Windows 保留设备名（CON/PRN/AUX/NUL/COM1..9/LPT1..9）
  std::wstring upper;
  upper.reserve(safe.size());
  for (wchar_t c : safe) {
    if (c == L'.') break;
    upper.push_back((c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c);
  }
  const bool reserved =
      upper == L"CON" || upper == L"PRN" || upper == L"AUX" || upper == L"NUL" ||
      (upper.size() == 4 &&
       ((upper.rfind(L"COM", 0) == 0) || (upper.rfind(L"LPT", 0) == 0)) &&
       upper[3] >= L'1' && upper[3] <= L'9');
  if (reserved) {
    safe = L"_" + safe;
  }
  return safe;
}

// Resolve the final .json path for a snapshot name, appending _2, _3, … when
// a file with the sanitized name already exists (dedup, never overwrites
// unless the caller confirmed overwrite with the user).
std::wstring ResolveSnapshotPath(const std::wstring& name,
                                 bool overwrite = false) {
  std::wstring safe = SanitizeName(name);
  if (safe.empty()) {
    safe = L"snapshot";
  }
  std::wstring path = JoinPath(SnapshotDir(), safe + L".json");
  if (overwrite) {
    return path;
  }
  int i = 2;
  while (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
    path = JoinPath(SnapshotDir(),
                    safe + L"_" + std::to_wstring(i++) + L".json");
  }
  return path;
}

std::wstring IconsSidecarPath(const std::wstring& snapshot_json) {
  return StripJsonExt(snapshot_json) + L".icons.json";
}

std::wstring PinsSidecarPath(const std::wstring& snapshot_json) {
  return StripJsonExt(snapshot_json) + L".pins.json";
}

std::wstring FloatsSidecarPath(const std::wstring& snapshot_json) {
  return StripJsonExt(snapshot_json) + L".floats.json";
}

bool FileExists(const std::wstring& path) {
  return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsSidecarName(const std::wstring& file) {
  // *.icons.json / *.pins.json / *.floats.json must not appear as cards.
  const std::wstring i = L".icons.json";
  const std::wstring p = L".pins.json";
  const std::wstring f = L".floats.json";
  if (file.size() >= i.size() &&
      _wcsicmp(file.c_str() + (file.size() - i.size()), i.c_str()) == 0) {
    return true;
  }
  if (file.size() >= p.size() &&
      _wcsicmp(file.c_str() + (file.size() - p.size()), p.c_str()) == 0) {
    return true;
  }
  if (file.size() >= f.size() &&
      _wcsicmp(file.c_str() + (file.size() - f.size()), f.c_str()) == 0) {
    return true;
  }
  return false;
}

// Pins (path → fence id) sidecar, same JSON shape as pins.json so restore can
// reuse the parser. This captures each fence's virtual_items (pinned paths).
bool SavePinsToPath(const std::wstring& path, const PinMap& pins) {
  std::ostringstream out;
  out << "{\n  \"pins\": {\n";
  size_t i = 0;
  for (const auto& kv : pins) {
    out << "    \"" << EscapeJson(Narrow(kv.first)) << "\":\""
        << EscapeJson(kv.second) << "\"";
    if (++i < pins.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  }\n}\n";
  return AtomicWriteUtf8File(path, out.str(), false);
}

bool LoadPinsFromPath(const std::wstring& path, PinMap* pins) {
  if (!pins) {
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  size_t pos = json.find("\"pins\"");
  if (pos == std::string::npos) {
    return false;
  }
  pos = json.find('{', pos);
  if (pos == std::string::npos) {
    return false;
  }
  ++pos;
  while (pos < json.size()) {
    while (pos < json.size() &&
           (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' ||
            json[pos] == '\t' || json[pos] == ',')) {
      ++pos;
    }
    if (pos >= json.size() || json[pos] == '}') {
      break;
    }
    if (json[pos] != '"') {
      break;
    }
    ++pos;
    std::string raw_key;
    while (pos < json.size() && json[pos] != '"') {
      if (json[pos] == '\\' && pos + 1 < json.size()) {
        raw_key.push_back(json[pos++]);
        raw_key.push_back(json[pos++]);
        continue;
      }
      raw_key.push_back(json[pos++]);
    }
    if (pos >= json.size()) {
      break;
    }
    ++pos;
    pos = json.find(':', pos);
    if (pos == std::string::npos) {
      break;
    }
    ++pos;
    while (pos < json.size() &&
           (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' ||
            json[pos] == '\t')) {
      ++pos;
    }
    if (pos >= json.size()) {
      break;
    }
    if (json[pos] != '"') {
      while (pos < json.size() && json[pos] != ',' && json[pos] != '}') {
        ++pos;
      }
      continue;
    }
    ++pos;
    std::string raw_val;
    while (pos < json.size() && json[pos] != '"') {
      if (json[pos] == '\\' && pos + 1 < json.size()) {
        raw_val.push_back(json[pos++]);
        raw_val.push_back(json[pos++]);
        continue;
      }
      raw_val.push_back(json[pos++]);
    }
    const std::string item_path = UnescapeJsonUtf8(raw_key);
    const std::string fence = UnescapeJsonUtf8(raw_val);
    if (!item_path.empty() && !fence.empty()) {
      (*pins)[NormalizePinKey(Widen(item_path))] = fence;
    }
    if (pos < json.size() && json[pos] == '"') {
      ++pos;
    }
  }
  return true;
}

int CountPinnedInFence(const PinMap& pins, const std::string& fence_id) {
  int n = 0;
  for (const auto& kv : pins) {
    if (kv.second == fence_id) {
      ++n;
    }
  }
  return n;
}

}  // namespace

std::wstring SnapshotDir() {
  const std::wstring dir = JoinPath(NativeDataDir(), L"snapshots");
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

bool SnapshotNameExists(const std::wstring& name) {
  if (name.empty()) {
    return false;
  }
  return GetFileAttributesW(ResolveSnapshotPath(name, true).c_str()) !=
         INVALID_FILE_ATTRIBUTES;
}

std::vector<SnapshotInfo> ListSnapshots() {
  std::vector<SnapshotInfo> out;
  const std::wstring pattern = JoinPath(SnapshotDir(), L"*.json");
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return out;
  }
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      continue;
    }
    if (IsSidecarName(fd.cFileName)) {
      continue;
    }
    SnapshotInfo info;
    info.name = fd.cFileName;
    if (info.name.size() > 5) {
      info.name.resize(info.name.size() - 5);  // strip .json
    }
    info.path = JoinPath(SnapshotDir(), fd.cFileName);
    out.push_back(std::move(info));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  std::sort(out.begin(), out.end(),
            [](const SnapshotInfo& a, const SnapshotInfo& b) {
              return a.name > b.name;  // newest snap_YYYY… first
            });
  return out;
}

// 从 fingerprint（如 0,0,1920x1080@…）解析最大的显示器逻辑分辨率，
// 供快照放大预览按整块桌面比例 letterbox（对标 Fences 缩略）。
static void InferWorkSizeFromFingerprint(const std::string& fp, int* ww,
                                         int* wh) {
  if (!ww || !wh) {
    return;
  }
  *ww = 0;
  *wh = 0;
  for (size_t i = 0; i + 3 < fp.size(); ++i) {
    if (!isdigit(static_cast<unsigned char>(fp[i]))) {
      continue;
    }
    size_t j = i;
    while (j < fp.size() && isdigit(static_cast<unsigned char>(fp[j]))) {
      ++j;
    }
    if (j >= fp.size() || fp[j] != 'x') {
      i = j;
      continue;
    }
    size_t k = j + 1;
    if (k >= fp.size() || !isdigit(static_cast<unsigned char>(fp[k]))) {
      i = j;
      continue;
    }
    while (k < fp.size() && isdigit(static_cast<unsigned char>(fp[k]))) {
      ++k;
    }
    const int w = atoi(fp.c_str() + i);
    const int h = atoi(fp.c_str() + j + 1);
    if (w >= 800 && h >= 600 && w * h > (*ww) * (*wh)) {
      *ww = w;
      *wh = h;
    }
    i = k;
  }
}

SnapshotCardData BuildSnapshotCard(const SnapshotInfo& info,
                                  const SnapshotCardOptions& opts) {
  SnapshotCardData card;
  card.name = info.name;
  card.path = info.path;
  const AppState st = LoadAppStateFromPath(info.path, false);
  PinMap pins;
  LoadPinsFromPath(PinsSidecarPath(info.path), &pins);
  card.focus_page = st.current_page;
  InferWorkSizeFromFingerprint(st.last_display_fingerprint, &card.work_w,
                               &card.work_h);
  if (card.work_w < 800 || card.work_h < 600) {
    const RECT wa = PrimaryWorkArea();
    card.work_w = (std::max)(1, static_cast<int>(wa.right - wa.left));
    card.work_h = (std::max)(1, static_cast<int>(wa.bottom - wa.top));
  }
  // Resolve desktop paths once so free-icon thumbs can match by display name.
  const auto desktop_items = ScanDesktopItems();
  // Pre-build a case-insensitive name/stem → path map (O(icons) once), then
  // O(1) lookup per shell icon instead of an O(icons×shell) linear scan with
  // per-item substring/rfind/_wcsicmp churn.
  auto lower = [](std::wstring s) {
    for (auto& c : s) {
      if (c >= L'A' && c <= L'Z') {
        c = static_cast<wchar_t>(c - L'A' + L'a');
      }
    }
    return s;
  };
  std::unordered_map<std::wstring, std::wstring> name_to_path;
  name_to_path.reserve(desktop_items.size() * 2);
  for (const auto& it : desktop_items) {
    // Same priority as the original linear scan: per item, full display name
    // first, then extension-stripped file stem. First insertion wins.
    std::wstring nm = lower(it.name);
    if (!nm.empty()) {
      name_to_path.emplace(std::move(nm), it.path);
    }
    const size_t slash = it.path.find_last_of(L"\\/");
    std::wstring file = (slash == std::wstring::npos)
                            ? it.path
                            : it.path.substr(slash + 1);
    const size_t dot = file.rfind(L'.');
    if (dot != std::wstring::npos) {
      file.resize(dot);
    }
    std::wstring stem = lower(file);
    if (!stem.empty()) {
      name_to_path.emplace(std::move(stem), it.path);
    }
  }
  auto path_for_shell_name = [&](const std::wstring& name) -> std::wstring {
    if (name.empty()) {
      return {};
    }
    const auto it = name_to_path.find(lower(name));
    return it == name_to_path.end() ? std::wstring() : it->second;
  };

  card.page_names = st.page_names;
  NormalizePageNames(&card.page_names);

  card.boxes.reserve(st.fences.size() * 2);
  const size_t kMaxPinThumbs = opts.render_thumbs ? opts.max_pin_thumbs : 0;
  for (const auto& f : st.fences) {
    // Prefer saved manual order, then remaining pins for this fence.
    std::vector<std::wstring> ordered = f.pin_order;
    for (auto& p : ordered) {
      p = NormalizeStoredPath(p);
    }
    auto already = [&](const std::wstring& p) {
      for (const auto& q : ordered) {
        if (_wcsicmp(q.c_str(), p.c_str()) == 0) {
          return true;
        }
      }
      return false;
    };
    for (const auto& kv : pins) {
      if (kv.second != f.id) {
        continue;
      }
      const std::wstring path = NormalizeStoredPath(kv.first);
      if (!already(path)) {
        ordered.push_back(path);
      }
    }
    std::vector<std::string> thumbs;
    thumbs.reserve((std::min)(ordered.size(), kMaxPinThumbs));
    for (size_t i = 0; i < ordered.size() && thumbs.size() < kMaxPinThumbs;
         ++i) {
      std::string url = PathToPngDataUrl(ordered[i]);
      if (!url.empty()) {
        thumbs.push_back(std::move(url));
      }
    }
    const int icon_count = CountPinnedInFence(pins, f.id);
    // One preview box per page membership (geometry may differ per page).
    std::vector<int> pgs =
        f.pages.empty() ? std::vector<int>{f.page} : f.pages;
    for (int pg : pgs) {
      SnapshotPreviewBox box;
      box.title = f.title;
      box.x = f.x;
      box.y = f.y;
      box.w = f.w;
      box.h = f.h;
      box.page = pg;
      box.style_id = f.style_id.empty() ? "navy" : f.style_id;
      box.collapsed = f.collapsed;
      box.icon_count = icon_count;
      box.pin_thumbs = thumbs;
      const auto git = f.page_geometries.find(pg);
      if (git != f.page_geometries.end()) {
        if (!git->second.visible) {
          continue;
        }
        box.x = git->second.x;
        box.y = git->second.y;
        box.w = git->second.w;
        box.h = git->second.h;
        box.collapsed = git->second.collapsed;
      }
      card.boxes.push_back(std::move(box));
    }
  }
  // Prefer a page that actually has fences for the thumb (saved current_page
  // may point at an empty page).
  bool focus_has = false;
  for (const auto& b : card.boxes) {
    if (b.page == card.focus_page) {
      focus_has = true;
      break;
    }
  }
  if (!focus_has && !card.boxes.empty()) {
    card.focus_page = card.boxes.front().page;
  }
  // Free floats only for the schematic. Explorer DefView still lists every
  // desktop file (virtual pins stay on disk), so painting the full shell
  // sidecar duplicated fence contents as a ghost column. Market (Fences):
  // preview = fences + unpinned floats, not the raw shell grid.
  std::unordered_set<std::wstring> pinned_keys;
  pinned_keys.reserve(pins.size() * 2);
  auto stem_of = [](const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring file =
        (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    const size_t dot = file.rfind(L'.');
    if (dot != std::wstring::npos && dot > 0) {
      file.resize(dot);
    }
    return file;
  };
  auto lower_w = [](std::wstring s) {
    for (wchar_t& c : s) {
      if (c >= L'A' && c <= L'Z') {
        c = static_cast<wchar_t>(c - L'A' + L'a');
      }
    }
    return s;
  };
  for (const auto& kv : pins) {
    pinned_keys.insert(NormalizePinKey(kv.first));
    const std::wstring stem = lower_w(stem_of(kv.first));
    if (!stem.empty()) {
      pinned_keys.insert(stem);
    }
  }
  auto is_pinned_shell = [&](const std::wstring& name,
                             const std::wstring& path) {
    if (!path.empty() &&
        pinned_keys.count(NormalizePinKey(path)) != 0) {
      return true;
    }
    if (!name.empty() && pinned_keys.count(lower_w(name)) != 0) {
      return true;
    }
    return false;
  };

  const auto shell = LoadShellIconsSidecar(info.path);
  constexpr size_t kMaxPreviewIcons = 80;
  const size_t kMaxFreeThumbs =
      opts.render_thumbs ? opts.max_free_thumbs : 0;
  card.icons.reserve((std::min)(shell.size(), kMaxPreviewIcons));
  for (size_t i = 0; i < shell.size() && card.icons.size() < kMaxPreviewIcons;
       ++i) {
    const std::wstring path =
        kMaxFreeThumbs > 0 ? path_for_shell_name(shell[i].name)
                           : std::wstring();
    if (is_pinned_shell(shell[i].name, path)) {
      continue;
    }
    SnapshotPreviewIcon ic;
    ic.x = shell[i].x;
    ic.y = shell[i].y;
    if (card.icons.size() < kMaxFreeThumbs && !path.empty()) {
      ic.thumb = PathToPngDataUrl(path);
    }
    // 仅在渲染缩略图模式下跳过空白占位，否则保留浮标几何与计数。
    if (opts.render_thumbs && ic.thumb.empty()) {
      continue;
    }
    card.icons.push_back(std::move(ic));
  }
  // Refresh meta: 「壳图标」→ only unpinned floats actually drawn.
  {
    std::wstring meta = std::to_wstring(static_cast<int>(card.boxes.size())) +
                        Tr("snap_meta_fences") + L" / " +
                        std::to_wstring(static_cast<int>(pins.size())) +
                        Tr("snap_meta_pins");
    if (!card.icons.empty()) {
      meta += L" / " + std::to_wstring(static_cast<int>(card.icons.size())) +
              Tr("snap_meta_floats");
    }
    if (!st.page_names.empty()) {
      meta += L" · " + std::to_wstring(st.page_names.size()) +
              Tr("snap_meta_pages");
    }
    card.meta = std::move(meta);
  }
  // When pins sidecar is missing, count shell icons that sit inside each fence
  // so the thumb still shows in-fence dots (older snapshots).
  if (pins.empty() && !card.icons.empty()) {
    for (auto& box : card.boxes) {
      if (box.collapsed || box.icon_count > 0) {
        continue;
      }
      int n = 0;
      for (const auto& ic : card.icons) {
        if (ic.x >= box.x && ic.x < box.x + box.w && ic.y >= box.y &&
            ic.y < box.y + box.h) {
          ++n;
        }
      }
      box.icon_count = n;
    }
  }
  return card;
}

ULONGLONG SnapshotMtimeQuad(const std::wstring& path) {
  if (path.empty()) {
    return 0;
  }
  WIN32_FILE_ATTRIBUTE_DATA fd{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fd)) {
    return 0;
  }
  return (static_cast<ULONGLONG>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
         static_cast<ULONGLONG>(fd.ftLastWriteTime.dwLowDateTime);
}

namespace {

// Memoizes BuildSnapshotCard by snapshot path + mtime + thumb budget, so
// reopening the settings window does not re-extract and re-encode every
// thumbnail on the UI thread. Only thumb-bearing cards are stored (see
// BuildSnapshotCardCached).
constexpr size_t kSnapshotCardCacheMax = 24;

struct SnapshotCardCacheEntry {
  SnapshotCardData card;
  ULONGLONG mtime = 0;
  size_t max_pin_thumbs = 0;
  size_t max_free_thumbs = 0;
};

std::mutex g_snapshot_card_mutex;
std::unordered_map<std::wstring, SnapshotCardCacheEntry>
    g_snapshot_card_cache;

}  // namespace

SnapshotCardData BuildSnapshotCardCached(const SnapshotInfo& info,
                                        const SnapshotCardOptions& opts) {
  const ULONGLONG mtime = SnapshotMtimeQuad(info.path);
  const bool cacheable = opts.render_thumbs && mtime != 0;
  if (cacheable) {
    std::lock_guard<std::mutex> lock(g_snapshot_card_mutex);
    const auto it = g_snapshot_card_cache.find(info.path);
    if (it != g_snapshot_card_cache.end() && it->second.mtime == mtime &&
        it->second.max_pin_thumbs >= opts.max_pin_thumbs &&
        it->second.max_free_thumbs >= opts.max_free_thumbs) {
      // Return a copy — the caller moves out of the card's vectors.
      return it->second.card;
    }
  }

  SnapshotCardData card = BuildSnapshotCard(info, opts);

  if (cacheable) {
    std::lock_guard<std::mutex> lock(g_snapshot_card_mutex);
    SnapshotCardCacheEntry entry;
    entry.card = card;
    entry.mtime = mtime;
    entry.max_pin_thumbs = opts.max_pin_thumbs;
    entry.max_free_thumbs = opts.max_free_thumbs;
    // LRU-ish trim: the settings list is bounded (ListSnapshots), but a
    // long-lived session that keeps creating snapshots could otherwise grow
    // the map without limit.
    if (g_snapshot_card_cache.size() >= kSnapshotCardCacheMax &&
        g_snapshot_card_cache.find(info.path) == g_snapshot_card_cache.end()) {
      g_snapshot_card_cache.erase(g_snapshot_card_cache.begin());
    }
    g_snapshot_card_cache[info.path] = std::move(entry);
  }
  return card;
}

// 恢复前自动备份当前布局为「恢复前_<时间>」快照（布局+pins+floats+图标
// 位置，与普通快照同构成，可直接再恢复回来）。同秒重复恢复靠后缀去重，
// 永不覆盖上一份恢复前备份。当前 layout.json 不存在（首运行）时只
// 备份 pins/floats sidecar（无主 json 不会出现在快照列表），供应用
// 阶段失败时回滚到「原本就没有」的确切状态。
//
// 每个实际存在的组件都查成败：任一失败都删掉半成品备份并返回 false，
// 调用方必须中止恢复——没有完整退路时不覆盖用户当前布局。（旧实现只
// 查 layout 拷贝，pins/floats/icons 写失败也照常恢复，备份是残的。）
// pins/floats 用原文件拷贝而非解析后重写：现行文件即使已降级损坏，
// 备份也原样保留，恢复失败回滚时能一字不差地放回去。
static bool BackupCurrentLayoutBeforeRestore(std::wstring* backup_path) {
  if (backup_path) {
    backup_path->clear();
  }
  const std::wstring layout = LayoutFilePath();
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t name[64];
  swprintf_s(name, L"恢复前_%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
  const std::wstring path = ResolveSnapshotPath(name);
  auto fail = [&]() {
    LogLine(L"[snapshot] pre-restore backup failed, aborting restore: %s",
            path.c_str());
    DeleteFileW(path.c_str());
    DeleteFileW(PinsSidecarPath(path).c_str());
    DeleteFileW(FloatsSidecarPath(path).c_str());
    DeleteFileW(IconsSidecarPath(path).c_str());
    return false;
  };
  if (FileExists(layout) && !CopyFileW(layout.c_str(), path.c_str(), FALSE)) {
    return fail();
  }
  if (FileExists(PinFilePath()) &&
      !CopyFileW(PinFilePath().c_str(), PinsSidecarPath(path).c_str(),
                 FALSE)) {
    return fail();
  }
  if (FileExists(FloatPlacementsPath()) &&
      !CopyFileW(FloatPlacementsPath().c_str(),
                 FloatsSidecarPath(path).c_str(), FALSE)) {
    return fail();
  }
  if (!SaveShellIconsSidecar(path, CaptureShellIconPositions())) {
    return fail();
  }
  if (backup_path) {
    *backup_path = path;
  }
  LogLine(L"[snapshot] pre-restore backup saved: %s", path.c_str());
  return true;
}

// 应用阶段（layout 已替换后）pins/floats 写失败时，用恢复前备份把
// layout/pins/floats 原样放回。备份里没有的组件说明恢复前现行文件
// 本就不存在，删掉恢复刚写进去的对应文件。尽力而为：回滚再失败只能
// 大声记日志，备份快照本身还在快照列表里可手动恢复。
static void RollbackRestoreFromBackup(const std::wstring& backup_path) {
  if (backup_path.empty()) {
    return;
  }
  auto restore_one = [](const std::wstring& backup_file,
                        const std::wstring& live_file) {
    if (!FileExists(backup_file)) {
      DeleteFileW(live_file.c_str());
      return;
    }
    const std::wstring tmp = AtomicTempPathFor(live_file);
    if (!CopyFileW(backup_file.c_str(), tmp.c_str(), FALSE) ||
        !MoveFileExW(tmp.c_str(), live_file.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      DeleteFileW(tmp.c_str());
      LogLine(L"[snapshot] rollback failed for %s (backup: %s)",
              live_file.c_str(), backup_file.c_str());
    }
  };
  restore_one(backup_path, LayoutFilePath());
  restore_one(PinsSidecarPath(backup_path), PinFilePath());
  restore_one(FloatsSidecarPath(backup_path), FloatPlacementsPath());
  LoadAppState();
  LoadPins();
  LoadFloatPlacements();
}

bool LoadSnapshot(const std::wstring& path, AppState* out,
                  std::wstring* error) {
  auto fail_with = [&](const wchar_t* msg) {
    if (error) {
      *error = msg;
    }
    return false;
  };
  if (!out || path.empty()) {
    return fail_with(L"快照路径无效，已取消恢复，当前布局未改动。");
  }
  // 先完整解析快照文件，再替换现行 layout.json。直接 CopyFileW 到目标路径的
  // 话，破损/截断的快照会先把用户当前布局冲掉，随后解析失败只剩默认值。
  std::string snapshot_json;
  // Strict read: same 8 MiB cap as the live layout loader, checked
  // before allocating — a snapshot is a layout.json, never bigger.
  if (!ReadUtf8FileStrict(path, &snapshot_json)) {
    return fail_with(L"无法读取该快照文件，已取消恢复，当前布局未改动。");
  }
  // Structural completeness, not just a brace pair: a truncated
  // snapshot whose head still contains the layout keys must not pass
  // as a partial layout and overwrite the live one.
  if (!JsonTextLooksComplete(snapshot_json)) {
    LogLine(L"[snapshot] reject incomplete snapshot JSON: %s", path.c_str());
    return fail_with(L"该快照的布局文件已损坏（不完整），已取消恢复，当前布局未改动。");
  }
  // A brace pair alone is not a valid layout: a truncated / hand-edited
  // snapshot (e.g. "{}" or half a file) would load as an empty/default AppState
  // and then be written over the live layout.json. Real layout files always
  // contain these top-level keys (see SaveAppState); require all of them before
  // touching the current layout.
  const bool looks_like_layout =
      snapshot_json.find("\"current_page\"") != std::string::npos &&
      snapshot_json.find("\"fences\"") != std::string::npos &&
      snapshot_json.find("\"pages\"") != std::string::npos;
  if (!looks_like_layout) {
    LogLine(L"[snapshot] reject malformed snapshot (missing layout keys): %s",
            path.c_str());
    return fail_with(L"该快照的布局文件已损坏（缺少布局字段），已取消恢复，当前布局未改动。");
  }
  // sidecar 预校验（P2-2）：pins/floats/icons 任一存在就必须结构合法
  // （字段类型/范围，见 snapshot_sidecar.h），损坏则在触碰任何现行
  // 文件之前整体中止。缺失 sidecar 是老快照的合法形态，保持旧口径：
  // 对应现行数据不覆盖。
  const bool has_pins = FileExists(PinsSidecarPath(path));
  PinMap snapshot_pins;
  if (has_pins) {
    std::string pins_json;
    std::vector<std::pair<std::string, std::string>> pairs;
    if (!ReadUtf8FileStrict(PinsSidecarPath(path), &pins_json) ||
        !snapshot_sidecar::ValidatePinsSidecar(pins_json, &pairs)) {
      LogLine(L"[snapshot] reject corrupt pins sidecar: %s",
              PinsSidecarPath(path).c_str());
      return fail_with(
          L"该快照的钉选记录（pins）已损坏，已取消恢复，当前布局未改动。");
    }
    for (const auto& kv : pairs) {
      snapshot_pins[NormalizePinKey(Widen(kv.first))] = kv.second;
    }
  }
  const bool has_floats = FileExists(FloatsSidecarPath(path));
  std::string floats_json;
  if (has_floats &&
      (!ReadUtf8FileStrict(FloatsSidecarPath(path), &floats_json) ||
       !snapshot_sidecar::ValidateFloatsSidecar(floats_json))) {
    LogLine(L"[snapshot] reject corrupt floats sidecar: %s",
            FloatsSidecarPath(path).c_str());
    return fail_with(
        L"该快照的浮标位置（floats）已损坏，已取消恢复，当前布局未改动。");
  }
  if (FileExists(IconsSidecarPath(path))) {
    std::string icons_json;
    if (!ReadUtf8FileStrict(IconsSidecarPath(path), &icons_json) ||
        !snapshot_sidecar::ValidateIconsSidecar(icons_json)) {
      LogLine(L"[snapshot] reject corrupt icons sidecar: %s",
              IconsSidecarPath(path).c_str());
      return fail_with(
          L"该快照的桌面图标位置（icons）已损坏，已取消恢复，当前布局未改动。");
    }
  }
  const std::wstring layout = LayoutFilePath();
  const std::wstring tmp = AtomicTempPathFor(layout);
  {
    std::ofstream out_file(tmp, std::ios::binary | std::ios::trunc);
    if (!out_file) {
      return fail_with(L"无法写入临时文件，已取消恢复，当前布局未改动。");
    }
    out_file << snapshot_json;
    out_file.flush();
    if (!out_file) {
      DeleteFileW(tmp.c_str());
      return fail_with(L"无法写入临时文件，已取消恢复，当前布局未改动。");
    }
  }
  AppState parsed =
      LoadAppStateFromPath(tmp, /*inject_defaults=*/false);
  // Faithful restore: do NOT inject defaults / HealFenceLayouts / migrate
  // kinds — that rewrote「其他」and resized fences away from the snapshot.
  // Profiles for the current display fingerprint still apply inside the load.
  //
  // parse-result sanity: LoadAppStateFromPath returns a bare/empty AppState on
  // a corrupt file (it only *logs*). The key-substring check above can pass on
  // a hand-edited file whose values are still junk, and the empty state would
  // then be written over the user's live layout.json. A real layout always has
  // page names; refuse to touch the live layout if the parsed one is empty.
  if (parsed.page_names.empty()) {
    LogLine(L"[snapshot] reject snapshot that parsed to an empty layout: %s",
            path.c_str());
    DeleteFileW(tmp.c_str());
    return fail_with(L"该快照的布局文件已损坏（解析为空），已取消恢复，当前布局未改动。");
  }
  // 快照与 sidecar 已校验通过、尚未覆盖当前布局：先自动备份当前布局为
  // 「恢复前」快照，备份任一组件失败则中止恢复（不留无退路的覆盖）。
  std::wstring backup_path;
  if (!BackupCurrentLayoutBeforeRestore(&backup_path)) {
    DeleteFileW(tmp.c_str());
    return fail_with(
        L"恢复前自动备份当前布局失败，已取消恢复，当前布局未改动。"
        L"请检查磁盘空间后重试。");
  }
  if (!MoveFileExW(tmp.c_str(), layout.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp.c_str());
    return fail_with(L"写入布局文件失败，已取消恢复，当前布局未改动。");
  }
  // Restore pinned content distribution from the validated sidecar.
  // 快照恢复是显式权威覆盖：force 绕过 pins 降级守卫。
  if (has_pins && !SavePins(snapshot_pins, /*force=*/true)) {
    LogLine(L"[snapshot] pins write failed during restore, rolling back");
    RollbackRestoreFromBackup(backup_path);
    return fail_with(L"恢复时写入钉选记录失败，已回滚到恢复前的布局。");
  }
  // Restore float seats from the validated sidecar text (atomic write,
  // same .bak discipline as SaveFloatPlacements).
  if (has_floats &&
      !AtomicWriteUtf8File(FloatPlacementsPath(), floats_json,
                           /*keep_bak=*/true, /*restrict_owner=*/false,
                           /*bak_requires_valid_json=*/true)) {
    LogLine(L"[snapshot] floats write failed during restore, rolling back");
    RollbackRestoreFromBackup(backup_path);
    return fail_with(L"恢复时写入浮标位置失败，已回滚到恢复前的布局。");
  }
  *out = std::move(parsed);
  // 恢复已直接替换 layout/floats 文件：重读一遍刷新 loaded_ok 守卫，
  // 否则恢复前降级的守卫会继续拦截后续正常保存。
  LoadAppState();
  LoadPins();
  LoadFloatPlacements();
  return true;
}

bool SaveSnapshotWithIcons(const AppState& state, const std::wstring& name,
                           bool overwrite) {
  if (name.empty()) {
    return false;
  }
  const std::wstring path = ResolveSnapshotPath(name, overwrite);
  if (!SaveAppState(state)) {
    return false;
  }
  if (!CopyFileW(LayoutFilePath().c_str(), path.c_str(), FALSE)) {
    return false;
  }
  bool ok = true;
  const std::wstring pins_dst = PinsSidecarPath(path);
  const std::wstring floats_dst = FloatsSidecarPath(path);
  const std::wstring icons_dst = IconsSidecarPath(path);
  if (FileExists(PinFilePath())) {
    ok = CopyFileW(PinFilePath().c_str(), pins_dst.c_str(), FALSE) != FALSE;
  } else {
    DeleteFileW(pins_dst.c_str());
  }
  if (ok) {
    if (FileExists(FloatPlacementsPath())) {
      ok = CopyFileW(FloatPlacementsPath().c_str(), floats_dst.c_str(), FALSE) != FALSE;
    } else {
      DeleteFileW(floats_dst.c_str());
    }
  }
  if (ok) {
    const auto icons = CaptureShellIconPositions();
    ok = SaveShellIconsSidecar(path, icons);
  }
  if (!ok) {
    DeleteFileW(path.c_str());
    DeleteFileW(pins_dst.c_str());
    DeleteFileW(floats_dst.c_str());
    DeleteFileW(icons_dst.c_str());
    return false;
  }
  return true;
}

bool LoadSnapshotWithIcons(const std::wstring& path, AppState* out,
                           std::wstring* error) {
  // Layout + pins only. Shell icon positions must be restored by the host
  // AFTER fences reload and RefreshDesktopIcons — otherwise icon reflow
  // immediately stomps the sidecar coordinates (apply looked like a no-op).
  // icons sidecar 已在 LoadSnapshot 预校验内，损坏时整体中止、不会走到
  // RestoreSnapshotShellIcons。
  return LoadSnapshot(path, out, error);
}

bool RestoreSnapshotShellIcons(const std::wstring& path) {
  // 独立调用时同样先校验：损坏的 icons sidecar 不把半截坐标打到桌面。
  if (FileExists(IconsSidecarPath(path))) {
    std::string icons_json;
    if (!ReadUtf8FileStrict(IconsSidecarPath(path), &icons_json) ||
        !snapshot_sidecar::ValidateIconsSidecar(icons_json)) {
      LogLine(L"[snapshot] refuse corrupt icons sidecar: %s",
              IconsSidecarPath(path).c_str());
      return false;
    }
  }
  const auto icons = LoadShellIconsSidecar(path);
  if (icons.empty()) {
    return false;
  }
  return RestoreShellIconPositions(icons) > 0;
}

bool RenameSnapshot(const std::wstring& path, const std::wstring& new_name) {
  if (path.empty() || new_name.empty()) {
    return false;
  }
  const std::wstring safe = SanitizeName(new_name);
  if (safe.empty()) {
    return false;
  }
  std::wstring target = JoinPath(SnapshotDir(), safe + L".json");
  int i = 2;
  while (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES &&
         _wcsicmp(target.c_str(), path.c_str()) != 0) {
    target = JoinPath(SnapshotDir(),
                      safe + L"_" + std::to_wstring(i++) + L".json");
  }
  if (_wcsicmp(target.c_str(), path.c_str()) == 0) {
    return true;  // same name — nothing to do
  }
  if (!MoveFileW(path.c_str(), target.c_str())) {
    return false;
  }
  struct SidecarMove {
    std::wstring src;
    std::wstring dst;
    bool moved = false;
  };
  SidecarMove moves[3] = {
      {IconsSidecarPath(path), IconsSidecarPath(target), false},
      {PinsSidecarPath(path), PinsSidecarPath(target), false},
      {FloatsSidecarPath(path), FloatsSidecarPath(target), false},
  };
  bool all_ok = true;
  for (auto& m : moves) {
    if (!FileExists(m.src)) continue;
    if (MoveFileExW(m.src.c_str(), m.dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      m.moved = true;
    } else {
      all_ok = false;
      break;
    }
  }
  if (!all_ok) {
    for (auto& m : moves) {
      if (m.moved) {
        MoveFileExW(m.dst.c_str(), m.src.c_str(), MOVEFILE_REPLACE_EXISTING);
      }
    }
    MoveFileExW(target.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(g_snapshot_card_mutex);
    g_snapshot_card_cache.erase(path);
  }
  return true;
}

bool DeleteSnapshot(const std::wstring& path) {
  if (path.empty() || !DeleteFileW(path.c_str())) {
    return false;
  }
  DeleteFileW(IconsSidecarPath(path).c_str());
  DeleteFileW(PinsSidecarPath(path).c_str());
  DeleteFileW(FloatsSidecarPath(path).c_str());
  {
    std::lock_guard<std::mutex> lock(g_snapshot_card_mutex);
    g_snapshot_card_cache.erase(path);
  }
  return true;
}
