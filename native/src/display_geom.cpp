#include "display_geom.h"

#include "display_geom_core.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <winreg.h>
#include <unordered_map>
#include <utility>

namespace {

BOOL CALLBACK EnumProc(HMONITOR mon, HDC, LPRECT, LPARAM lparam) {
  auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(lparam);
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(mon, &mi)) {
    return TRUE;
  }
  MonitorInfo info;
  info.handle = mon;
  info.monitor = mi.rcMonitor;
  info.work = mi.rcWork;
  info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  wcsncpy_s(info.device, mi.szDevice, _TRUNCATE);
  out->push_back(info);
  return TRUE;
}

using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

UINT MonitorDpi(HMONITOR mon) {
  static const GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (!shcore) {
      return nullptr;
    }
    // Keep shcore loaded for process lifetime.
    return reinterpret_cast<GetDpiForMonitorFn>(
        GetProcAddress(shcore, "GetDpiForMonitor"));
  }();
  if (fn && mon) {
    UINT dpi_x = 96;
    UINT dpi_y = 96;
    // MDT_EFFECTIVE_DPI == 0
    if (SUCCEEDED(fn(mon, 0, &dpi_x, &dpi_y)) && dpi_x > 0) {
      return dpi_x;
    }
  }
  return 96;
}

std::mutex g_mm_mu;
std::unordered_map<std::wstring, std::pair<int, int>> g_mm_cache;

void PhysicalMm(const MonitorInfo& m, int* mm_w, int* mm_h) {
  *mm_w = 520;
  *mm_h = 290;
  const std::wstring dev_key = m.device[0] ? m.device : L"DEFAULT";
  {
    std::lock_guard<std::mutex> lock(g_mm_mu);
    auto it = g_mm_cache.find(dev_key);
    if (it != g_mm_cache.end()) {
      *mm_w = it->second.first;
      *mm_h = it->second.second;
      return;
    }
  }
  HDC dc = CreateDCW(L"DISPLAY", m.device[0] ? m.device : nullptr, nullptr,
                     nullptr);
  if (!dc) {
    std::lock_guard<std::mutex> lock(g_mm_mu);
    g_mm_cache[dev_key] = {*mm_w, *mm_h};
    return;
  }
  const int w = GetDeviceCaps(dc, HORZSIZE);
  const int h = GetDeviceCaps(dc, VERTSIZE);
  DeleteDC(dc);
  if (w > 0) {
    *mm_w = w;
  }
  if (h > 0) {
    *mm_h = h;
  }
  std::lock_guard<std::mutex> lock(g_mm_mu);
  g_mm_cache[dev_key] = {*mm_w, *mm_h};
}

std::string FormatDpr(double dpr) {
  char buf[32];
  sprintf_s(buf, "%.2f", dpr);
  std::string s(buf);
  while (!s.empty() && s.back() == '0') {
    s.pop_back();
  }
  if (!s.empty() && s.back() == '.') {
    s.pop_back();
  }
  if (s.empty()) {
    return "1";
  }
  return s;
}

bool ParsePanelPixels(const std::string& part, int* w, int* h) {
  // `{x},{y},{w}x{h}@...`
  const size_t c1 = part.find(',');
  if (c1 == std::string::npos) {
    return false;
  }
  const size_t c2 = part.find(',', c1 + 1);
  if (c2 == std::string::npos) {
    return false;
  }
  const size_t at = part.find('@', c2 + 1);
  const std::string wh =
      part.substr(c2 + 1, at == std::string::npos ? std::string::npos : at - c2 - 1);
  const size_t x = wh.find('x');
  if (x == std::string::npos) {
    return false;
  }
  *w = atoi(wh.substr(0, x).c_str());
  *h = atoi(wh.substr(x + 1).c_str());
  return *w > 0 && *h > 0;
}

// Monitor list cache (drag/resize hot path): EnumDisplayMonitors +
// GetMonitorInfoW per monitor was re-enumerated on every SnapRectToWorkArea
// during a drag. Reuse for a short TTL, invalidating early when the monitor
// count changes (plug/unplug) — same short-TTL pattern as icon grid metrics.
std::mutex g_mon_mu;
std::vector<MonitorInfo> g_mon_cache;
ULONGLONG g_mon_tick = 0;
bool g_mon_valid = false;
constexpr ULONGLONG kMonCacheTtlMs = 500;

// Per-HMONITOR effective DPI cache. DpiAtPoint() runs per slot in
// PublicHost::Layout, per portal/monitor guess in island geometry at 16ms
// animation frames, and per mouse move in HitTest paths; MonitorFromPoint +
// GetDpiForMonitor is a cross-module round trip each time, so remember the
// answer for the short TTL above (WM_DPICHANGED / WM_SETTINGCHANGE /
// WM_DISPLAYCHANGE already invalidate the monitor cache).
std::mutex g_dpi_mu;
std::unordered_map<HMONITOR, std::pair<UINT, ULONGLONG>> g_dpi_cache;

std::vector<MonitorInfo> CachedMonitors() {
  std::lock_guard<std::mutex> lock(g_mon_mu);
  const ULONGLONG now = GetTickCount64();
  const int count = GetSystemMetrics(SM_CMONITORS);
  if (g_mon_valid && now - g_mon_tick < kMonCacheTtlMs &&
      static_cast<int>(g_mon_cache.size()) == count) {
    return g_mon_cache;
  }
  g_mon_cache = EnumMonitors();
  g_mon_tick = now;
  g_mon_valid = true;
  return g_mon_cache;
}

}  // namespace

void InvalidateDisplayGeomCache() {
  {
    std::lock_guard<std::mutex> lock(g_mon_mu);
    g_mon_valid = false;
  }
  {
    std::lock_guard<std::mutex> lock(g_mm_mu);
    g_mm_cache.clear();
  }
  {
    std::lock_guard<std::mutex> lock(g_dpi_mu);
    g_dpi_cache.clear();
  }
}

std::vector<MonitorInfo> EnumMonitors() {
  std::vector<MonitorInfo> out;
  EnumDisplayMonitors(nullptr, nullptr, EnumProc,
                      reinterpret_cast<LPARAM>(&out));
  return out;
}

std::vector<MonitorInfo> CachedMonitorList() { return CachedMonitors(); }

RECT VirtualScreenRect() {
  RECT rc{};
  rc.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
  rc.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  rc.right = rc.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
  rc.bottom = rc.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (rc.right <= rc.left || rc.bottom <= rc.top) {
    rc.left = 0;
    rc.top = 0;
    rc.right = GetSystemMetrics(SM_CXSCREEN);
    rc.bottom = GetSystemMetrics(SM_CYSCREEN);
  }
  return rc;
}

RECT PrimaryWorkArea() {
  for (const auto& m : CachedMonitors()) {
    if (m.primary) {
      return m.work;
    }
  }
  RECT rc{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0);
  return rc;
}

RECT WorkAreaAtPoint(POINT pt) {
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (GetMonitorInfoW(mon, &mi)) {
    return mi.rcWork;
  }
  return PrimaryWorkArea();
}

RECT WorkAreaForRect(const RECT& rc) {
  // Match Python snap_geometry: pick by overlap area; dual-overlap → primary.
  const auto& mons = CachedMonitors();
  if (mons.empty()) {
    return PrimaryWorkArea();
  }
  struct Hit {
    LONGLONG area = 0;
    RECT work{};
    bool primary = false;
  };
  std::vector<Hit> hits;
  hits.reserve(mons.size());
  for (const auto& m : mons) {
    const int l = (std::max)(rc.left, m.work.left);
    const int t = (std::max)(rc.top, m.work.top);
    const int r = (std::min)(rc.right, m.work.right);
    const int b = (std::min)(rc.bottom, m.work.bottom);
    if (r <= l || b <= t) {
      continue;
    }
    Hit h;
    h.area = static_cast<LONGLONG>(r - l) * static_cast<LONGLONG>(b - t);
    h.work = m.work;
    h.primary = m.primary;
    hits.push_back(h);
  }
  if (!hits.empty()) {
    // 始终按最大重叠面积选屏，避免副屏内侧边缘轻微跨屏被强拉回主屏；
    // 仅在重叠面积相同时优先主屏。
    std::sort(hits.begin(), hits.end(),
              [](const Hit& a, const Hit& b) {
                if (a.area != b.area) return a.area > b.area;
                return a.primary && !b.primary;
              });
    return hits.front().work;
  }
  // Fully off-screen / unplugged: nearest to center, else primary.
  POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
  return WorkAreaAtPoint(center);
}

void ClampRectToWorkArea(RECT* rc) {
  if (!rc) {
    return;
  }
  const RECT work = WorkAreaForRect(*rc);
  const int max_w = (std::max)(1, static_cast<int>(work.right - work.left));
  const int max_h = (std::max)(1, static_cast<int>(work.bottom - work.top));
  // Cap size first (Fences/snap_geometry): a partition cannot outgrow its
  // monitor work area — otherwise hotplug scale bugs persist as "fullscreen".
  int w = rc->right - rc->left;
  int h = rc->bottom - rc->top;
  if (w < 1) {
    w = 1;
  }
  if (h < 1) {
    h = 1;
  }
  if (w > max_w) {
    w = max_w;
  }
  if (h > max_h) {
    h = max_h;
  }
  int x = rc->left;
  int y = rc->top;
  if (x + w > work.right) {
    x = work.right - w;
  }
  if (y + h > work.bottom) {
    y = work.bottom - h;
  }
  if (x < work.left) {
    x = work.left;
  }
  if (y < work.top) {
    y = work.top;
  }
  rc->left = x;
  rc->top = y;
  rc->right = x + w;
  rc->bottom = y + h;
}

RECT ClampRectToExistingWorkAreas(const RECT& rc, bool* changed) {
  std::vector<display_core::MonitorGeomI> mons;
  for (const auto& m : CachedMonitors()) {
    display_core::MonitorGeomI g;
    g.monitor = {m.monitor.left, m.monitor.top, m.monitor.right,
                 m.monitor.bottom};
    g.work = {m.work.left, m.work.top, m.work.right, m.work.bottom};
    g.primary = m.primary;
    mons.push_back(g);
  }
  const display_core::RectI in{rc.left, rc.top, rc.right, rc.bottom};
  const display_core::RectI out =
      display_core::ClampRectToExistingWorkAreas(in, mons);
  if (changed) {
    *changed = (out != in);
  }
  return RECT{out.left, out.top, out.right, out.bottom};
}

void SnapRectToWorkArea(RECT* rc, int threshold) {
  if (!rc) {
    return;
  }
  const RECT work = WorkAreaForRect(*rc);
  POINT center{(rc->left + rc->right) / 2, (rc->top + rc->bottom) / 2};
  int thr = threshold;
  if (thr <= 0) {
    const int dpi = DpiAtPoint(center);
    thr = (std::max)(24, MulDiv(24, dpi, 96));
  }
  const int top_thr = (std::min)(8, thr);

  int x = rc->left;
  int y = rc->top;
  int w = rc->right - rc->left;
  int h = rc->bottom - rc->top;
  if (w < 1) {
    w = 1;
  }
  if (h < 1) {
    h = 1;
  }

  auto AbsI = [](int v) { return v < 0 ? -v : v; };
  if (AbsI(x - work.left) <= thr) {
    x = work.left;
  } else if (AbsI((x + w) - work.right) <= thr) {
    x = work.right - w;
  }
  // Tighter top snap — loose top + desktop parenting left fences stuck at y=0.
  if (AbsI(y - work.top) <= top_thr) {
    y = work.top;
  } else if (AbsI((y + h) - work.bottom) <= thr) {
    y = work.bottom - h;
  }

  const int max_w = work.right - work.left;
  const int max_h = work.bottom - work.top;
  if (w > max_w) {
    w = max_w;
  }
  if (h > max_h) {
    h = max_h;
  }
  if (x < work.left) {
    x = work.left;
  }
  if (y < work.top) {
    y = work.top;
  }
  if (x + w > work.right) {
    x = work.right - w;
  }
  if (y + h > work.bottom) {
    y = work.bottom - h;
  }
  rc->left = x;
  rc->top = y;
  rc->right = x + w;
  rc->bottom = y + h;
}

std::string DisplayFingerprint() {
  auto mons = EnumMonitors();
  if (mons.empty()) {
    return "0,0,1920x1080@520x290mm@1~0,0,1920x1040P";
  }
  std::vector<display_core::FingerprintPanel> panels;
  panels.reserve(mons.size());
  for (const auto& m : mons) {
    display_core::FingerprintPanel panel;
    panel.monitor = {m.monitor.left, m.monitor.top, m.monitor.right,
                     m.monitor.bottom};
    panel.work = {m.work.left, m.work.top, m.work.right, m.work.bottom};
    panel.primary = m.primary;
    int mm_w = 520;
    int mm_h = 290;
    PhysicalMm(m, &mm_w, &mm_h);
    panel.mm_w = mm_w < 1 ? 520 : mm_w;
    panel.mm_h = mm_h < 1 ? 290 : mm_h;
    const double dpr = static_cast<double>(MonitorDpi(m.handle)) / 96.0;
    panel.dpr = FormatDpr(dpr);
    // Device name is only the sort tiebreak for stacked monitors sharing an
    // origin (A10); it is never serialised into the key.
    for (const wchar_t* d = m.device; *d; ++d) {
      panel.device.push_back(static_cast<char>(*d & 0x7F));
    }
    panels.push_back(std::move(panel));
  }
  return display_core::FormatDisplayFingerprint(std::move(panels));
}

bool FingerprintIsTransient(const std::string& fp) {
  if (fp.empty()) {
    return false;
  }
  size_t start = 0;
  while (start <= fp.size()) {
    size_t end = fp.find('|', start);
    if (end == std::string::npos) {
      end = fp.size();
    }
    const std::string part = fp.substr(start, end - start);
    // trim spaces
    size_t a = 0;
    while (a < part.size() && (part[a] == ' ' || part[a] == '\t')) {
      ++a;
    }
    size_t b = part.size();
    while (b > a && (part[b - 1] == ' ' || part[b - 1] == '\t')) {
      --b;
    }
    if (b > a) {
      int w = 0;
      int h = 0;
      if (ParsePanelPixels(part.substr(a, b - a), &w, &h)) {
        // Tiny / square fake panels during plug-unplug (Qt offscreen ~800²).
        // Do NOT treat every w<1280 panel as transient — that killed profiles for
        // portrait secondaries, 1280-wide laptops, and projectors (Fences keeps
        // those topologies).
        if (w < 900 && h < 900) {
          return true;
        }
        if (w == h && w <= 1024) {
          return true;
        }
        // Hotplug stub: absurdly short work height on a normal-width panel.
        if (w >= 640 && h > 0 && h < 400) {
          return true;
        }
      }
    }
    if (end == fp.size()) {
      break;
    }
    start = end + 1;
  }
  return false;
}

// ---------------------------------------------------------------------------
// G6 / G7 — DPI recalc + Explorer icon grid metrics.
// ---------------------------------------------------------------------------
namespace {

constexpr UINT kSpiIconHorz = 0x000D;
constexpr UINT kSpiIconVert = 0x0018;
constexpr UINT kSpiIconTitleWrap = 0x0019;
constexpr UINT kLvmGetItemSpacing = 0x1000 + 51;  // LVM_FIRST + 51

HWND FindDesktopListView() {
  HWND progman = FindWindowW(L"Progman", nullptr);
  if (progman) {
    HWND def = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def) {
      HWND lv = FindWindowExW(def, nullptr, L"SysListView32", nullptr);
      if (lv) {
        return lv;
      }
    }
  }
  HWND worker = nullptr;
  while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) !=
         nullptr) {
    HWND def = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def) {
      HWND lv = FindWindowExW(def, nullptr, L"SysListView32", nullptr);
      if (lv) {
        return lv;
      }
    }
  }
  return nullptr;
}

int DesktopBagIconSize() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\Shell\\Bags\\1\\Desktop", 0,
                    KEY_READ, &key) == ERROR_SUCCESS) {
    DWORD raw = 0;
    DWORD type = 0;
    DWORD size = sizeof(raw);
    const LONG rc = RegQueryValueExW(key, L"IconSize", nullptr, &type,
                                     reinterpret_cast<LPBYTE>(&raw), &size);
    RegCloseKey(key);
    if (rc == ERROR_SUCCESS && type == REG_DWORD && raw >= 16 && raw <= 256) {
      return static_cast<int>(raw);
    }
  }
  return 0;
}

int RoundScale(int v, double k) {
  return static_cast<int>(llround(static_cast<double>(v) * k));
}

}  // namespace

int SystemDpi() {
  HDC dc = GetDC(nullptr);
  if (dc) {
    const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    if (dpi > 0) {
      return dpi;
    }
  }
  return 96;
}

int DpiAtPoint(POINT pt) {
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
  if (mon) {
    const ULONGLONG now = GetTickCount64();
    {
      std::lock_guard<std::mutex> lock(g_dpi_mu);
      const auto it = g_dpi_cache.find(mon);
      if (it != g_dpi_cache.end() &&
          now - it->second.second < kMonCacheTtlMs) {
        return static_cast<int>(it->second.first);
      }
    }
    const UINT dpi = MonitorDpi(mon);
    if (dpi > 0) {
      std::lock_guard<std::mutex> lock(g_dpi_mu);
      if (g_dpi_cache.size() > 64) {
        g_dpi_cache.clear();
      }
      g_dpi_cache[mon] = {dpi, now};
      return static_cast<int>(dpi);
    }
  }
  return SystemDpi();
}

void ScaleRectForDpi(int* x, int* y, int* w, int* h, int old_dpi, int new_dpi) {
  if (old_dpi <= 0) {
    old_dpi = 96;
  }
  if (new_dpi <= 0) {
    new_dpi = 96;
  }
  if (old_dpi == new_dpi) {
    return;
  }
  const double k = static_cast<double>(new_dpi) / old_dpi;
  if (x) {
    *x = RoundScale(*x, k);
  }
  if (y) {
    *y = RoundScale(*y, k);
  }
  if (w) {
    *w = (std::max)(1, RoundScale(*w, k));
  }
  if (h) {
    *h = (std::max)(1, RoundScale(*h, k));
  }
}

namespace {
std::mutex g_grid_mu;
IconGridMetrics g_grid_cache{};
ULONGLONG g_grid_tick = 0;
bool g_grid_valid = false;
// Public SetItems + Layout often query twice in one refresh — DefView walk +
// SendMessage + registry IconSize is too heavy for every Layout tick.
constexpr ULONGLONG kGridCacheTtlMs = 750;
}  // namespace

void InvalidateIconGridMetricsCache() {
  std::lock_guard<std::mutex> lock(g_grid_mu);
  g_grid_valid = false;
  g_grid_tick = 0;
}

IconGridMetrics QueryIconGridMetrics() {
  const ULONGLONG now = GetTickCount64();
  {
    std::lock_guard<std::mutex> lock(g_grid_mu);
    if (g_grid_valid && now - g_grid_tick < kGridCacheTtlMs) {
      return g_grid_cache;
    }
  }

  // Legacy fixed defaults — preserved when Explorer metrics are unavailable.
  IconGridMetrics out;
  const double scale = (std::max)(1.0, static_cast<double>(SystemDpi()) / 96.0);

  int native_w = 0;
  int native_h = 0;
  int lines = 2;

  // 1) Explorer DefView large-icon spacing (actual desktop pitch).
  const HWND lv = FindDesktopListView();
  if (lv) {
    DWORD_PTR raw = 0;
    if (SendMessageTimeoutW(lv, kLvmGetItemSpacing, 0, 0, SMTO_ABORTIFHUNG, 80,
                            &raw)) {
      const int cw = static_cast<int>(raw & 0xFFFF);
      const int ch = static_cast<int>((raw >> 16) & 0xFFFF);
      if (cw >= 32 && ch >= 32) {
        native_w = cw;
        native_h = ch;
      }
    }
  }

  // 2) SPI icon spacing fallback.
  if (native_w == 0) {
    UINT spi_w = 0;
    UINT spi_h = 0;
    BOOL wrap = FALSE;
    SystemParametersInfoW(kSpiIconHorz, 0, &spi_w, 0);
    SystemParametersInfoW(kSpiIconVert, 0, &spi_h, 0);
    SystemParametersInfoW(kSpiIconTitleWrap, 0, &wrap, 0);
    if (spi_w >= 32 && spi_h >= 32) {
      native_w = static_cast<int>(spi_w);
      native_h = static_cast<int>(spi_h);
      lines = wrap ? 2 : 1;
    }
  }

  if (native_w == 0 || native_h == 0) {
    // Design-value defaults: physical at 96 DPI (source_dpi stays 96), so
    // per-fence scaling (A2) grows them on scaled monitors instead of the
    // old fixed-physical-pixel behaviour.
    std::lock_guard<std::mutex> lock(g_grid_mu);
    g_grid_cache = out;
    g_grid_tick = now;
    g_grid_valid = true;
    return out;  // keep legacy defaults
  }
  // Explorer pitch / SPI spacing / comfort padding above are all measured
  // at the system (primary) DPI; tag it so fences on other-DPI monitors
  // can rescale the cell to their own DPI (A2).
  out.source_dpi = SystemDpi();

  const int icon = DesktopBagIconSize();
  out.icon_size = icon > 0 ? icon : out.icon_size;
  out.caption_lines = lines < 2 ? 1 : 2;

  // Comfort padding (Python _comfort_cell_size / desktop_icon_footprint_height).
  const int cjk = (std::max)(8, RoundScale(12, scale));
  const int side_chrome = (std::max)(cjk, RoundScale(10, scale));
  const int line_h = (std::max)(12, RoundScale(18, scale));
  const int target_w0 = cjk * 8 + side_chrome;
  const int target_w = (std::max)(target_w0, RoundScale(native_w, 1.55));
  const int margin = (std::max)(2, RoundScale(3, scale));
  const int gap = (std::max)(2, RoundScale(3, scale));
  const int shelf = (std::max)(16, line_h * out.caption_lines + 10);
  const int pitch = (std::max)(8, RoundScale(line_h, 0.7));
  const int footprint = margin + out.icon_size + gap + shelf + margin + pitch;
  const int target_h = (std::max)(native_h, footprint);

  out.cell_w =
      (std::max)(48, (std::max)(native_w, (std::max)(target_w, out.icon_size + cjk * 4)));
  out.cell_h = (std::max)(48, target_h);
  const int min_caption = (std::max)(16, line_h);
  out.cell_h = (std::max)(out.icon_size + min_caption, out.cell_h);
  {
    std::lock_guard<std::mutex> lock(g_grid_mu);
    g_grid_cache = out;
    g_grid_tick = now;
    g_grid_valid = true;
  }
  return out;
}

IconGridMetrics ScaleIconGridMetricsForDpi(const IconGridMetrics& m,
                                           int target_dpi) {
  display_core::GridMetricsI core{m.cell_w, m.cell_h, m.icon_size,
                                  m.caption_lines, m.source_dpi};
  core = display_core::ScaleGridMetricsForDpi(core, target_dpi);
  IconGridMetrics out = m;
  out.cell_w = core.cell_w;
  out.cell_h = core.cell_h;
  out.icon_size = core.icon_size;
  out.caption_lines = core.caption_lines;
  out.source_dpi = core.source_dpi;
  return out;
}

int MinFenceHeightForIconRows(int rows, const IconGridMetrics* metrics) {
  // Estimate at the system DPI: rescale metrics measured elsewhere (the
  // 96-DPI design fallback) so cell/icon and chrome share one DPI (A2).
  const IconGridMetrics local = ScaleIconGridMetricsForDpi(
      metrics ? *metrics : QueryIconGridMetrics(), SystemDpi());
  const int n = (std::max)(1, rows);
  // Match fence_window chrome: header 32 + pad 10 + footer 24 @ 96dpi, then DPI.
  const int dpi = SystemDpi();
  const int header = MulDiv(32, dpi, 96);
  const int pad = MulDiv(10, dpi, 96);
  const int footer = MulDiv(24, dpi, 96);
  // Compact grid row (fence_window GridRowHeightPx): icon sized to the
  // cell (~46% of cell width, soft 64px ceiling) + 4 gap + 2 caption lines
  // (17px each) + 5+5 plate padding + 4 row gap, all @96dpi scaled. The
  // Explorer pitch (local.cell_h) over-reserves and forced fences tall.
  const int desired_icon = MulDiv(local.cell_w, 46, 100);
  const int icon_cap = (std::max)(local.icon_size, MulDiv(64, dpi, 96));
  const int icon = (std::max)(
      16, (std::min)((std::max)(local.icon_size, desired_icon), icon_cap));
  const int cell = icon + MulDiv(4 + 17 * 2 + 5 * 2 + 4, dpi, 96);
  return header + pad + n * cell + footer;
}

int ScalePxForDpi(int px, int dpi) {
  if (dpi <= 0) {
    dpi = SystemDpi();
  }
  if (dpi == 96) {
    return px;
  }
  return MulDiv(px, dpi, 96);
}

void ScaleDialogSizeForPoint(POINT at, int* width, int* height) {
  if (!width || !height) {
    return;
  }
  const int dpi = DpiAtPoint(at);
  *width = ScalePxForDpi(*width, dpi);
  *height = ScalePxForDpi(*height, dpi);
  const RECT work = WorkAreaAtPoint(at);
  const int max_w = (std::max)(200, static_cast<int>(work.right - work.left) * 90 / 100);
  const int max_h = (std::max)(160, static_cast<int>(work.bottom - work.top) * 90 / 100);
  if (*width > max_w) {
    *width = max_w;
  }
  if (*height > max_h) {
    *height = max_h;
  }
  if (*width < 200) {
    *width = 200;
  }
  if (*height < 120) {
    *height = 120;
  }
}

RECT FitContainBottomCenter(int src_w, int src_h, int dst_w, int dst_h,
                            bool allow_upscale) {
  RECT out{0, 0, 0, 0};
  if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
    return out;
  }
  int w = src_w;
  int h = src_h;
  if (allow_upscale || src_w > dst_w || src_h > dst_h) {
    // Cross-multiply (int64: cel sizes are small, but stay overflow-proof)
    // to find the limiting dimension without floating point.
    if (static_cast<long long>(dst_w) * src_h <=
        static_cast<long long>(dst_h) * src_w) {
      w = dst_w;
      h = static_cast<int>(std::lround(static_cast<double>(src_h) * dst_w /
                                        src_w));
    } else {
      h = dst_h;
      w = static_cast<int>(std::lround(static_cast<double>(src_w) * dst_h /
                                        src_h));
    }
    w = (std::max)(1, (std::min)(w, dst_w));
    h = (std::max)(1, (std::min)(h, dst_h));
  }
  out.left = (dst_w - w) / 2;
  out.top = dst_h - h;
  out.right = out.left + w;
  out.bottom = dst_h;
  return out;
}
