#include "ssh_store.h"

#include "log.h"

#include <Windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr char kDpapiPrefix[] = "DPAPI:";

std::wstring StorePath() {
  return JoinPath(NativeDataDir(), L"ssh_hosts.json");
}

bool ReadFileBytes(const std::wstring& path, std::string* out) {
  const std::wstring lp = LongPathForWin32(path);
  FILE* f = nullptr;
  if (_wfopen_s(&f, lp.c_str(), L"rb") != 0 || !f) {
    return false;
  }
  std::string content;
  char buf[8192];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    content.append(buf, n);
    if (content.size() > 16 * 1024 * 1024) {  // 主机库不可能这么大
      fclose(f);
      return false;
    }
  }
  fclose(f);
  *out = std::move(content);
  return true;
}

bool ProtectBytes(const std::string& plain, std::string* out_line) {
  DATA_BLOB in_blob{};
  in_blob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
  in_blob.cbData = static_cast<DWORD>(plain.size());
  DATA_BLOB out_blob{};
  if (!CryptProtectData(&in_blob, L"DeskTidySshHosts", nullptr, nullptr,
                        nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    return false;
  }
  std::string cipher(reinterpret_cast<const char*>(out_blob.pbData),
                     out_blob.cbData);
  LocalFree(out_blob.pbData);
  *out_line = std::string(kDpapiPrefix) + sshcore::Base64Encode(cipher);
  if (!cipher.empty()) SecureZeroMemory(cipher.data(), cipher.size());
  return true;
}

bool UnprotectBytes(const std::string& b64, std::string* out_plain) {
  std::string cipher;
  if (!sshcore::Base64Decode(b64, &cipher) || cipher.empty()) return false;
  DATA_BLOB in_blob{};
  in_blob.pbData = reinterpret_cast<BYTE*>(cipher.data());
  in_blob.cbData = static_cast<DWORD>(cipher.size());
  DATA_BLOB out_blob{};
  if (!CryptUnprotectData(&in_blob, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    return false;
  }
  out_plain->assign(reinterpret_cast<const char*>(out_blob.pbData),
                    out_blob.cbData);
  SecureZeroMemory(out_blob.pbData, out_blob.cbData);
  LocalFree(out_blob.pbData);
  return true;
}

// 解析一份磁盘内容（DPAPI 包）。已存在但为空的文件视为损坏（例如掉电截断），
// 返回 false 以触发 Load() 从 .bak 自动恢复或进入保护模式。
bool ParseDiskContent(std::string content, sshcore::StoreData* out) {
  while (!content.empty() &&
         (content.back() == '\n' || content.back() == '\r')) {
    content.pop_back();
  }
  if (content.empty()) {
    return false;
  }
  if (content.rfind(kDpapiPrefix, 0) != 0) {
    return false;  // 不是 DPAPI 包：拒绝把未知格式当主机库（无明文兼容期）
  }
  std::string plain;
  const bool ok =
      UnprotectBytes(content.substr(sizeof(kDpapiPrefix) - 1), &plain);
  if (!content.empty()) SecureZeroMemory(content.data(), content.size());
  if (!ok) return false;
  const bool parsed = sshcore::ParseStore(plain, out);
  if (!plain.empty()) SecureZeroMemory(plain.data(), plain.size());
  return parsed;
}

}  // namespace

std::recursive_mutex& SshHostStoreMutex() {
  static std::recursive_mutex mu;
  return mu;
}

bool SshHostStore::Load() {
  std::lock_guard<std::recursive_mutex> lk(SshHostStoreMutex());
  const std::wstring path = StorePath();
  const std::wstring long_path = LongPathForWin32(path);
  recovered_from_bak_ = false;
  std::string content;
  if (!ReadFileBytes(path, &content)) {
    const DWORD attrs = GetFileAttributesW(long_path.c_str());
    const DWORD err = GetLastError();
    if (attrs == INVALID_FILE_ATTRIBUTES &&
        (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
      data = sshcore::StoreData{};
      disk_nonempty_ = false;
      guard_.MarkLoaded(true);  // 确认文件不存在 = 首次运行合法空库
      return true;
    }
    // 存在却打不开：降级，禁止覆写。
    data = sshcore::StoreData{};
    disk_nonempty_ = true;
    guard_.MarkLoaded(false);
    LogLineA("[ssh] host store exists but unreadable; save guarded");
    return false;
  }
  sshcore::StoreData parsed;
  if (ParseDiskContent(content, &parsed)) {
    data = std::move(parsed);
    // 语义：磁盘原本是否存有主机（0 台主机时仍应允许保存终端设置与窗口几何）。
    disk_nonempty_ = !data.hosts.empty();
    guard_.MarkLoaded(true);
    return true;
  }
  // 主文件损坏/解密失败：尝试 .bak。
  std::string bak_content;
  if (ReadFileBytes(path + L".bak", &bak_content) &&
      ParseDiskContent(bak_content, &parsed)) {
    data = std::move(parsed);
    disk_nonempty_ = !data.hosts.empty();
    recovered_from_bak_ = true;
    guard_.MarkLoaded(true);  // 保存即修复主文件
    LogLineA("[ssh] host store recovered from .bak");
    return true;
  }
  data = sshcore::StoreData{};
  disk_nonempty_ = true;
  guard_.MarkLoaded(false);
  LogLineA("[ssh] host store corrupt and .bak unusable; save guarded");
  return false;
}

bool SshHostStore::Save(bool allow_empty) {
  std::lock_guard<std::recursive_mutex> lk(SshHostStoreMutex());
  const bool saving_empty = data.hosts.empty();
  if (!guard_.CanSave(/*force=*/false, saving_empty, disk_nonempty_,
                      allow_empty)) {
    LogLineA("[ssh] host store save refused by loaded_ok guard");
    return false;
  }
  std::string plain = sshcore::SerializeStore(data);
  std::string encoded;
  const bool protected_ok = ProtectBytes(plain, &encoded);
  if (!plain.empty()) SecureZeroMemory(plain.data(), plain.size());
  if (!protected_ok) {
    LogLineA("[ssh] DPAPI protect failed; refusing plaintext save");
    return false;
  }
  std::string payload = encoded + "\n";
  // 从 .bak 恢复后的首次保存不提升 .bak：主文件是损坏的，提升会把
  // 好备份盖掉。payload 是 DPAPI 包而非 JSON，故不传
  // bak_requires_valid_json（那是 JSON store 的口径）。
  const bool keep_bak = !recovered_from_bak_;
  const bool ok = AtomicWriteUtf8File(StorePath(), payload, keep_bak,
                                      /*restrict_owner=*/true);
  if (!encoded.empty()) SecureZeroMemory(encoded.data(), encoded.size());
  if (!payload.empty()) SecureZeroMemory(payload.data(), payload.size());
  if (!ok) {
    LogLineA("[ssh] host store atomic write failed");
    return false;
  }
  recovered_from_bak_ = false;
  disk_nonempty_ = !data.hosts.empty();
  guard_.MarkSaved();
  return true;
}

std::string NewSshHostId() {
  uint64_t words[2] = {0, 0};
  if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(words),
                      sizeof(words),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    // 极端兜底：时间 + 进程 id 混合（id 只要求本地唯一，不作密钥）。
    const uint64_t t = GetTickCount64();
    words[0] = t ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32);
    words[1] = t * 0x9E3779B97F4A7C15ULL;
  }
  return sshcore::FormatHostId(words[0], words[1]);
}
