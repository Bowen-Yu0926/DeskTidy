#pragma once

#include "paths_util.h"
#include "ssh_core.h"

#include <mutex>
#include <string>

// 进程内主机库互斥锁：串行化 UI 线程与后台同步线程对 ssh_hosts.json 的
// 读-改-写，防止跨线程覆盖丢失与共享冲突误触发只读保护模式。
std::recursive_mutex& SshHostStoreMutex();

// SSH 主机列表本地存储（仅 deskTerm.exe 进程使用，主程序不读）。
// 口径与验证器本地存储一致：
// - 整包 JSON 经 DPAPI（当前用户）加密后以 "DPAPI:<base64>" 落盘，
//   明文永不写盘；DPAPI 失败拒绝保存，绝不降级明文。
// - loaded_ok 守卫：主文件损坏且 .bak 救不回时进入 Degraded，
//   Save 拒绝全量覆盖（保护磁盘原文）；从 .bak 恢复则允许保存修复
//   主文件，且首次保存不提升 .bak（避免把损坏主文件盖掉好备份）。
// - 原子写（临时文件 + 替换）+ .bak + 仅当前用户 DACL。
// - 空表覆盖拦截：非显式删除路径算出空表时不清空磁盘已有主机。
class SshHostStore {
 public:
  // 加载。返回 true = 完整加载（或文件不存在的合法空库 / .bak 恢复）；
  // false = 降级（data 为空展示，Save 将被守卫拒绝）。
  bool Load();
  // 保存当前 data。allow_empty 仅供用户显式删到空时传 true。
  bool Save(bool allow_empty = false);
  bool LoadedOk() const { return guard_.loaded_ok(); }
  bool RecoveredFromBak() const { return recovered_from_bak_; }

  sshcore::StoreData data;

 private:
  StoreLoadedGuard guard_;
  bool recovered_from_bak_ = false;
  bool disk_nonempty_ = false;
};

// 生成新主机 id（BCrypt 随机 128 位 hex）。
std::string NewSshHostId();
