#include "float_placements.h"

#include "display_geom.h"
#include "paths_util.h"
#include "pin_store.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <locale>
#include <sstream>

namespace {

double Clamp01(double v) {
  if (!std::isfinite(v) || v < 0.0) {
    return 0.0;
  }
  if (v > 1.0) {
    return 1.0;
  }
  return v;
}

size_t FindObjectEnd(const std::string& body, size_t from) {
  bool in_str = false;
  for (size_t i = from; i < body.size(); ++i) {
    if (in_str) {
      if (body[i] == '\\' && i + 1 < body.size()) {
        ++i;
      } else if (body[i] == '"') {
        in_str = false;
      }
    } else {
      if (body[i] == '"') {
        in_str = true;
      } else if (body[i] == '}') {
        return i;
      }
    }
  }
  return body.size();
}

size_t FindKeyValueStartNear(const std::string& body, size_t from,
                             size_t limit, const char* key) {
  if (!key) {
    return std::string::npos;
  }
  const size_t key_len = std::strlen(key);
  for (size_t i = from; i < limit; ++i) {
    if (body[i] != '"') {
      continue;
    }
    const size_t start = i + 1;
    size_t end = start;
    bool has_esc = false;
    while (end < limit && body[end] != '"') {
      if (body[end] == '\\' && end + 1 < limit) {
        has_esc = true;
        end += 2;
      } else {
        ++end;
      }
    }
    if (end >= limit) {
      break;
    }
    size_t after = end + 1;
    while (after < limit &&
           (body[after] == ' ' || body[after] == '\t' ||
            body[after] == '\r' || body[after] == '\n')) {
      ++after;
    }
    if (after < limit && body[after] == ':' && !has_esc &&
        (end - start) == key_len && body.compare(start, key_len, key) == 0) {
      size_t val = after + 1;
      while (val < limit &&
             (body[val] == ' ' || body[val] == '\t' ||
              body[val] == '\r' || body[val] == '\n')) {
        ++val;
      }
      return val;
    }
    i = end;
  }
  return std::string::npos;
}

bool FindStringNear(const std::string& body, size_t from, size_t limit,
                    const char* key, std::string* out) {
  if (!out) {
    return false;
  }
  const size_t val = FindKeyValueStartNear(body, from, limit, key);
  if (val == std::string::npos || val >= limit || body[val] != '"') {
    return false;
  }
  size_t i = val + 1;
  while (i < limit && body[i] != '"') {
    if (body[i] == '\\' && i + 1 < limit) {
      i += 2;
    } else {
      ++i;
    }
  }
  if (i >= limit) {
    return false;
  }
  *out = UnescapeJsonUtf8(body.substr(val + 1, i - (val + 1)));
  return true;
}

bool FindDoubleNear(const std::string& body, size_t from, size_t limit,
                    const char* key, double* out) {
  if (!out || !key) {
    return false;
  }
  const size_t i = FindKeyValueStartNear(body, from, limit, key);
  if (i == std::string::npos || i >= limit) {
    return false;
  }
  try {
    size_t consumed = 0;
    *out = std::stod(body.substr(i, limit - i), &consumed);
    return consumed > 0;
  } catch (...) {
    return false;
  }
}

bool FindIntNear(const std::string& body, size_t from, size_t limit,
                 const char* key, int* out) {
  double d = 0;
  if (!FindDoubleNear(body, from, limit, key, &d)) {
    return false;
  }
  *out = static_cast<int>(std::lround(d));
  return true;
}

bool FindBoolNear(const std::string& body, size_t from, size_t limit,
                  const char* key, bool* out) {
  if (!out || !key) {
    return false;
  }
  const size_t i = FindKeyValueStartNear(body, from, limit, key);
  if (i == std::string::npos || i >= limit) {
    return false;
  }
  if (i + 4 <= limit && body.compare(i, 4, "true") == 0) {
    *out = true;
    return true;
  }
  if (i + 5 <= limit && body.compare(i, 5, "false") == 0) {
    *out = false;
    return true;
  }
  return false;
}

}  // namespace

std::wstring FloatPlacementsPath() {
  return JoinPath(NativeDataDir(), L"float_placements.json");
}

FloatPlacementMap LoadFloatPlacements() {
  FloatPlacementMap map;
  const std::wstring path = FloatPlacementsPath();
  std::string json;
  if (!ReadUtf8FileWithBak(path, &json) || json.empty()) {
    return map;
  }
  if (json.find("\"items\"") == std::string::npos) {
    std::string bak;
    if (ReadUtf8FileWithBak(path + L".bak", &bak) &&
        bak.find("\"items\"") != std::string::npos) {
      json = std::move(bak);
    }
  }
  const size_t items_key = json.find("\"items\"");
  const size_t arr_start =
      items_key == std::string::npos ? 0 : json.find('[', items_key);
  size_t pos = arr_start == std::string::npos ? 0 : arr_start + 1;
  while (pos < json.size()) {
    size_t obj_start = std::string::npos;
    bool in_str = false;
    for (size_t i = pos; i < json.size(); ++i) {
      if (in_str) {
        if (json[i] == '\\' && i + 1 < json.size()) {
          ++i;
        } else if (json[i] == '"') {
          in_str = false;
        }
      } else if (json[i] == '"') {
        in_str = true;
      } else if (json[i] == '{') {
        obj_start = i;
        break;
      } else if (json[i] == ']') {
        break;
      }
    }
    if (obj_start == std::string::npos) {
      break;
    }
    const size_t obj_end = FindObjectEnd(json, obj_start + 1);
    if (obj_end >= json.size()) {
      break;
    }
    std::string path_u8;
    if (FindStringNear(json, obj_start + 1, obj_end, "path", &path_u8)) {
      FloatPlacement fp;
      fp.path = WidenUtf8(path_u8);
      FindIntNear(json, obj_start + 1, obj_end, "page", &fp.page);
      double rx = 0.05;
      double ry = 0.05;
      const bool has_rx =
          FindDoubleNear(json, obj_start + 1, obj_end, "rx", &rx);
      const bool has_ry =
          FindDoubleNear(json, obj_start + 1, obj_end, "ry", &ry);
      fp.rx = Clamp01(rx);
      fp.ry = Clamp01(ry);
      fp.has_pos = has_rx && has_ry;
      int ox = 0;
      int oy = 0;
      const bool has_ox = FindIntNear(json, obj_start + 1, obj_end, "ox", &ox);
      const bool has_oy = FindIntNear(json, obj_start + 1, obj_end, "oy", &oy);
      if (has_ox && has_oy) {
        fp.ox = ox;
        fp.oy = oy;
        fp.has_origin = true;
      }
      FindBoolNear(json, obj_start + 1, obj_end, "page_local", &fp.page_local);
      if (!fp.path.empty()) {
        map[NormalizePinKey(fp.path)] = fp;
      }
    }
    pos = obj_end + 1;
  }
  return map;
}

bool SaveFloatPlacements(const FloatPlacementMap& map) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << "{\n  \"items\": [\n";
  size_t i = 0;
  for (const auto& kv : map) {
    const FloatPlacement& fp = kv.second;
    out << "    {\"path\":\"" << EscapeJsonUtf8(NarrowUtf8(fp.path))
        << "\",\"page\":" << fp.page;
    if (fp.has_pos) {
      out << ",\"rx\":" << fp.rx << ",\"ry\":" << fp.ry;
    }
    if (fp.has_origin) {
      out << ",\"ox\":" << fp.ox << ",\"oy\":" << fp.oy;
    }
    if (fp.page_local) {
      out << ",\"page_local\":true";
    }
    out << "}";
    if (++i < map.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]\n}\n";
  return AtomicWriteUtf8File(FloatPlacementsPath(), out.str());
}

void FloatRatiosFromScreen(POINT screen, double* rx, double* ry) {
  if (!rx || !ry) {
    return;
  }
  const RECT work = WorkAreaAtPoint(screen);
  const int ww = (std::max)(1, static_cast<int>(work.right - work.left));
  const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
  *rx = Clamp01(static_cast<double>(screen.x - work.left) / ww);
  *ry = Clamp01(static_cast<double>(screen.y - work.top) / wh);
}

POINT FloatScreenPoint(const FloatPlacement& fp) {
  // Prefer the work area where the float was saved (Fences: stay on that
  // monitor). Legacy rows without ox/oy still probe primary.
  POINT probe{0, 0};
  if (fp.has_origin) {
    probe.x = fp.ox + 8;
    probe.y = fp.oy + 8;
  } else {
    const RECT primary = PrimaryWorkArea();
    probe.x = primary.left + static_cast<LONG>(
                  Clamp01(fp.rx) * (primary.right - primary.left));
    probe.y = primary.top + static_cast<LONG>(
                  Clamp01(fp.ry) * (primary.bottom - primary.top));
  }
  const RECT work = WorkAreaAtPoint(probe);
  POINT out{};
  out.x = work.left + static_cast<LONG>(
              Clamp01(fp.rx) * (std::max)(1, static_cast<int>(work.right - work.left)));
  out.y = work.top + static_cast<LONG>(
              Clamp01(fp.ry) * (std::max)(1, static_cast<int>(work.bottom - work.top)));
  return out;
}

void UpsertFloatPlacement(FloatPlacementMap* map, const std::wstring& path,
                          int page, POINT screen) {
  if (!map || path.empty()) {
    return;
  }
  const std::wstring key = NormalizePinKey(path);
  FloatPlacement fp;
  auto it = map->find(key);
  if (it != map->end()) {
    fp = it->second;  // keep page_local / prior page unless overridden
  }
  fp.path = path;
  fp.page = (std::max)(0, page);
  const RECT work = WorkAreaAtPoint(screen);
  fp.ox = work.left;
  fp.oy = work.top;
  fp.has_origin = true;
  FloatRatiosFromScreen(screen, &fp.rx, &fp.ry);
  fp.has_pos = true;
  (*map)[key] = std::move(fp);
}

void SetFloatPage(FloatPlacementMap* map, const std::wstring& path, int page,
                  bool page_local) {
  if (!map || path.empty()) {
    return;
  }
  const std::wstring key = NormalizePinKey(path);
  auto it = map->find(key);
  if (it == map->end()) {
    FloatPlacement fp;
    fp.path = path;
    fp.page = (std::max)(0, page);
    fp.has_pos = false;
    fp.page_local = page_local;
    (*map)[key] = std::move(fp);
    return;
  }
  it->second.page = (std::max)(0, page);
  it->second.path = path;
  it->second.page_local = page_local;
}

void EraseFloatPlacement(FloatPlacementMap* map, const std::wstring& path) {
  if (!map) {
    return;
  }
  map->erase(NormalizePinKey(path));
}

void RetargetFloatPlacement(FloatPlacementMap* map, const std::wstring& from,
                            const std::wstring& to) {
  if (!map || from.empty() || to.empty()) {
    return;
  }
  const std::wstring fk = NormalizePinKey(from);
  auto it = map->find(fk);
  if (it == map->end()) {
    return;
  }
  FloatPlacement fp = it->second;
  map->erase(it);
  fp.path = to;
  (*map)[NormalizePinKey(to)] = std::move(fp);
}
