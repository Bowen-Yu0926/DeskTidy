#pragma once

#include <Windows.h>

#include <string>
#include <vector>

#include "vault_totp_http.h"

// 身份验证器导出为二维码图片：一张 PNG 网格排布，每条一个标准
// otpauth:// 二维码（任何验证器 App 可逐个扫码导入），下方标注
// 服务方/账号名。条数多时自动分页（每页上限见实现），文件名在
// 扩展名前加 _1/_2…。图片含账号密钥，调用方必须先做安全确认。
struct TotpQrExportResult {
  bool ok = false;
  int exported = 0;
  // 编码失败（如名称过长超出二维码容量）的条目名，不静默缺条。
  std::vector<std::wstring> failed_names;
  std::vector<std::wstring> files;
  std::wstring error;
};

// path 为用户在保存对话框选定的目标；多页时实际文件为
// <stem>_1.png、<stem>_2.png…，其中与 path 不同的分页文件若已
// 存在则拒绝覆盖并报错（保存对话框只确认过 path 本身）。
// source_label 印在标题区（如「云端 + 本机」「仅本机」），不含密钥。
bool ExportTotpQrPng(const std::vector<VaultHttpTotp>& entries,
                     const std::wstring& path,
                     const std::wstring& source_label,
                     TotpQrExportResult* result);
