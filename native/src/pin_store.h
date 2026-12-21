#pragma once

#include <string>
#include <unordered_map>
#include <vector>

// path (lowercase) -> fence id
using PinMap = std::unordered_map<std::wstring, std::string>;

std::wstring PinFilePath();
PinMap LoadPins();
// loaded_ok 守卫（审计 #2）：Load 降级（损坏/截断且 .bak 救不回）时拒绝
// 全量覆盖；force 仅供快照恢复/导入/迁移等显式权威覆盖。
bool SavePins(const PinMap& pins, bool force = false);
bool PinsLoadedOk();
// One-shot: re-add pins present in .bak / .bak-python-import whose paths still
// exist (or namespace :: pins). Returns how many keys were restored.
int HealPinsFromBakOnce(PinMap* pins);
std::wstring NormalizePinKey(const std::wstring& path);

void SetPin(PinMap* pins, const std::wstring& path, const std::string& fence_id);
void ClearPin(PinMap* pins, const std::wstring& path);
const std::string* FindPin(const PinMap& pins, const std::wstring& path);
