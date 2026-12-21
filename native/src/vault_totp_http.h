#pragma once

#include <Windows.h>

#include <string>
#include <vector>

#include "totp.h"

// TOTP 验证器云端同步（StarNav Worker + D1）。
//
// 与 vault_http 的凭据同步同构：
//   - 复用同一份会话文件（account_vault_session.json）与 token
//   - secret 在客户端用主密钥加密后上传，服务端只存密文
//   - 未登录时所有接口返回 false，调用方回退到纯本地模式

struct VaultHttpTotp {
  int id = 0;
  std::wstring title;
  std::wstring issuer;
  std::string secret;   // 本地明文（上传前加密，下载后解密）
  totp::Params params;
  bool pinned = false;
  int sort_order = 0;
  int enc_ver = 0;      // 0 明文（本地），1 客户端密文（云端）
};

// 拉取云端全部验证器。传入主密钥时解密 secret_enc（enc_ver=1）。
// 未登录或网络失败返回 false。complete 非空时写入是否全部条目都
// 成功解密/解析（有跳过条目时为 false，导出不得冒充完整）。
bool VaultHttpTotpList(std::vector<VaultHttpTotp>* out,
                       const std::vector<BYTE>& master_key,
                       bool* complete = nullptr);

// 新增。secret 用主密钥加密后上传。
// 成功时 *created_id 写入服务端分配的 id。
bool VaultHttpTotpCreate(const VaultHttpTotp& item,
                         const std::vector<BYTE>& master_key,
                         int* created_id);

// 更新指定 id。
bool VaultHttpTotpUpdate(int id, const VaultHttpTotp& item,
                         const std::vector<BYTE>& master_key);

// 删除。
bool VaultHttpTotpDelete(int id);
