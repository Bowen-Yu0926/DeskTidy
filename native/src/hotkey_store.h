#pragma once

#include <Windows.h>

#include <string>
#include <vector>

struct HotkeyDef {
  // Python ids: organize, toggle_fences, toggle_icons, peek_fences,
  // page_next, page_prev, screenshot, show_screenshot, screen_record,
  // file_search, calculator
  std::string id;
  std::wstring label;
  UINT modifiers = 0;
  UINT vk = 0;
};

std::vector<HotkeyDef> DefaultHotkeys();
std::vector<HotkeyDef> LoadHotkeys();
// loaded_ok 守卫（审计 #2）：Load 降级（文件损坏/截断/组合键不可解析且
// .bak 救不回）时 SaveHotkeys 拒绝全量覆盖，截断尾部的已解绑键不会被
// 默认值复活落盘。force 仅供导入/迁移/用户确认重置等显式权威覆盖。
bool SaveHotkeys(const std::vector<HotkeyDef>& keys, bool force = false);
bool HotkeysLoadedOk();
std::wstring FormatHotkey(UINT modifiers, UINT vk);
bool ParseHotkey(const std::wstring& text, UINT* modifiers, UINT* vk);
bool CaptureHotkeyChord(HWND owner, UINT* mods, UINT* vk);

// Fallback chords tried when a configured binding is occupied/unparseable
// (mirrors Python HOTKEY_FALLBACKS). Empty for actions with no fallbacks.
std::vector<std::wstring> HotkeyFallbacks(const std::string& id);
