#include "pin_store.h"

#include "log.h"
#include "paths_util.h"
#include "pin_store_model.h"

#include <Windows.h>
#include <ShlObj.h>

#include <cstdio>
#include <fstream>
#include <sstream>

namespace {

std::string Narrow(const std::wstring& ws) { return NarrowUtf8(ws); }

std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

std::string EscapeJson(const std::string& s) { return EscapeJsonUtf8(s); }

using pinmodel::ReadJsonQuoted;

}  // namespace

std::wstring NormalizePinKey(const std::wstring& path) {
  return pinmodel::NormalizePinKey(path);
}

std::wstring PinFilePath() {
  return JoinPath(NativeDataDir(), L"pins.json");
}

namespace {

StoreLoadedGuard g_pin_guard;

PinMap ParsePinsJson(const std::string& json, bool* out_ok = nullptr) {
  return pinmodel::ParsePinsJson(
      json, [](const std::string& s) { return Widen(s); }, out_ok);
}

PinMap LoadPinsFromPath(const std::wstring& path) {
  // 非 live 路径（.bak donor 等）只解析不触碰守卫。
  const bool is_live = (path == PinFilePath());
  std::string json;
  bool exists = false;
  const bool read = ReadUtf8FileStrict(path, &json, &exists);
  if (!exists) {
    std::string bak;
    if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty()) {
      bool bak_ok = false;
      PinMap bak_pins = ParsePinsJson(bak, &bak_ok);
      if (bak_ok) {
        if (is_live) {
          g_pin_guard.MarkLoaded(true);
          LogLine(L"[pins] main missing, restored from .bak");
        }
        return bak_pins;
      }
    }
    if (is_live) {
      g_pin_guard.MarkLoaded(true);  // 不存在 = 合法空表
    }
    return {};
  }
  bool ok = false;
  PinMap pins;
  if (read && !json.empty()) {
    pins = ParsePinsJson(json, &ok);
    if (ok) {
      if (is_live) {
        g_pin_guard.MarkLoaded(true);
      }
      return pins;
    }
  }
  // 主文件损坏/截断/读不出/为空：完整 .bak 恢复（合法空表 {"pins":{}}
  // 上面已 ok 返回，不会复活旧数据）。
  std::string bak;
  if (ReadUtf8FileStrict(path + L".bak", &bak) && !bak.empty()) {
    bool bak_ok = false;
    PinMap bak_pins = ParsePinsJson(bak, &bak_ok);
    if (bak_ok) {
      if (is_live) {
        g_pin_guard.MarkLoaded(true);
        LogLine(L"[pins] main corrupt, restored from .bak");
      }
      return bak_pins;
    }
    if (pins.empty()) {
      pins = std::move(bak_pins);  // 降级展示部分条目
    }
  }
  if (is_live) {
    g_pin_guard.MarkLoaded(false);
    LogLine(L"[pins] pins.json incomplete, refusing overwrite");
  }
  return pins;
}

}  // namespace

PinMap LoadPins() { return LoadPinsFromPath(PinFilePath()); }

bool PinsLoadedOk() { return g_pin_guard.loaded_ok(); }

int HealPinsFromBakOnce(PinMap* pins) {
  if (!pins) {
    return 0;
  }
  if (g_pin_guard.state() == StoreLoadState::Degraded) {
    // 降级加载时合并结果落不了盘；不写 marker，修复后下次启动重试。
    return 0;
  }
  const std::wstring marker =
      JoinPath(NativeDataDir(), L"pins_bak_heal.done");
  if (!FileMissingOrTiny(marker, 1)) {
    return 0;
  }
  const std::wstring root = NativeDataDir();
  int added = 0;
  for (const wchar_t* name :
       {L"pins.json.bak", L"pins.json.bak-python-import"}) {
    const auto donor = LoadPinsFromPath(JoinPath(root, name));
    for (const auto& kv : donor) {
      if (pins->count(kv.first) != 0) {
        continue;
      }
      const bool keep =
          kv.first.find(L"::") != std::wstring::npos ||
          GetFileAttributesW(kv.first.c_str()) != INVALID_FILE_ATTRIBUTES;
      if (!keep) {
        continue;
      }
      (*pins)[kv.first] = kv.second;
      ++added;
    }
  }
  HANDLE h = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    const char ok[] = "1\n";
    DWORD w = 0;
    WriteFile(h, ok, 2, &w, nullptr);
    CloseHandle(h);
  }
  return added;
}

bool SavePins(const PinMap& pins, bool force) {
  if (!g_pin_guard.CanSave(force)) {
    LogLine(L"[pins] skip SavePins: load was degraded");
    return false;
  }
  if (!force && g_pin_guard.state() == StoreLoadState::Unknown &&
      StoreDiskMainLooksCorrupt(PinFilePath())) {
    LogLine(L"[pins] skip SavePins: disk corrupt, never loaded");
    return false;
  }
  const std::string json = pinmodel::SerializePinsJson(
      pins, [](const std::wstring& ws) { return Narrow(ws); },
      [](const std::string& s) { return EscapeJson(s); });
  const bool ok =
      AtomicWriteUtf8File(PinFilePath(), json, true, false, true);
  if (ok) {
    g_pin_guard.MarkSaved();
  }
  return ok;
}

void SetPin(PinMap* pins, const std::wstring& path, const std::string& fence_id) {
  pinmodel::SetPin(pins, path, fence_id);
}

void ClearPin(PinMap* pins, const std::wstring& path) {
  pinmodel::ClearPin(pins, path);
}

const std::string* FindPin(const PinMap& pins, const std::wstring& path) {
  return pinmodel::FindPin(pins, path);
}
