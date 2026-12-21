#pragma once

#include <Windows.h>

#include <string>
#include <vector>

struct PageFolderItem {
  std::wstring name;
  std::wstring path;
};

std::vector<PageFolderItem> LoadPageFolders();
// loaded_ok 守卫（审计 #2）：Load 降级（损坏/截断且 .bak 救不回）时拒绝
// 全量覆盖；force 仅供导入/迁移等显式权威覆盖。
bool SavePageFolders(const std::vector<PageFolderItem>& items,
                     bool force = false);
bool PageFoldersLoadedOk();
void EditPageFoldersDialog(HWND owner);
