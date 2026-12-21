#pragma once

#include <Windows.h>

#include <string>
#include <vector>

std::vector<std::wstring> LoadWhitelist();
// loaded_ok 守卫（审计 #2）：Load 降级（损坏/截断且 .bak 救不回）时拒绝
// 全量覆盖；空表覆盖非空磁盘文件一律拦截（验证器口径，白名单变空会把
// 受保护图标钉进分区），allow_empty 仅用户显式删到空时传 true；
// force 仅供导入/迁移等显式权威覆盖。
bool SaveWhitelist(const std::vector<std::wstring>& names,
                   bool allow_empty = false, bool force = false);
bool WhitelistLoadedOk();
bool IsWhitelisted(const std::wstring& path_or_name,
                   const std::vector<std::wstring>& names);
void EditWhitelistDialog(HWND owner);
