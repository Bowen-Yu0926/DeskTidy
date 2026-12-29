#pragma once

// SSH 终端纯逻辑层：主机模型、字段校验、ssh/scp 参数数组构建、
// 存储 JSON 序列化、IPC base64。刻意不依赖 Win32——deskTerm.exe 与
// tests/test_ssh_core.cpp 共用同一份代码，Linux 上可直接编译运行。
//
// 安全口径：
// - 所有用户字段先校验再进 argv；argv 是参数数组，永不拼 shell 字符串。
//   唯一拼成单字符串的是 CreateProcess 命令行，走 QuoteWin32Arg 标准
//   引号算法（与 desknote_launch 同口径）。
// - 密码不进本层：不存、不传、不拼。认证走密钥/agent，或 ssh 在终端
//   里交互输入（ConPTY 直通，DeskTidy 不经手）。
// - known_hosts 走系统 OpenSSH 机制，StrictHostKeyChecking 显式 ask，
//   首次连接指纹确认不绕过、不预置 accept-new。

#include <algorithm>
#include <cctype>
#include <ctime>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace sshcore {

struct SshHost {
  std::string id;             // 本地稳定 id（hex，创建时生成）
  std::string name;           // 显示名
  std::string host;           // 主机名 / IPv4 / IPv6（不带方括号）
  int port = 22;
  std::string user;           // 可空 = ssh 自行决定（配置/当前用户）
  // 认证方式："password" | "key" | "agent"；空 = 旧数据未记录，
  // 按 identity_file 推断（有 = key，无 = agent/自动，保持旧行为）。
  // 必须持久化并翻译成 ssh 参数：只在表单里选「密码」而不落到
  // argv，ssh 仍会先试默认私钥/agent（加密私钥的 passphrase 提示
  // 易被当成服务器密码输入、失败的公钥尝试还会消耗服务端
  // MaxAuthTries），~/.ssh/config 也能把密码认证关掉。
  std::string auth_mode;
  // 密码登录可选保存密码（UTF-8，留空 = 终端交互输入）：
  // 本机随主机库 Windows DPAPI 加密保存，同步时随 Argon2id+AES-GCM
  // 零知识加密包上云；绝不进日志、不通过命令行/环境变量传递。
  std::string password;
  std::string identity_file;  // 私钥路径，可空（key 模式必填）
  std::string jump;           // -J 透传：[user@]host[:port]，逗号链，可空
  std::string local_forwards;   // -L 列表，分号分隔，可空
  std::string remote_forwards;  // -R 列表，分号分隔，可空
  // 以下为对标轮 additive 字段（旧读新忽略、新读旧给默认值，
  // 与 auth_mode/startup_commands 同口径，随同步包 E2E 上云）：
  std::string group;            // 单层分组名，可空 = 未分组
  bool favorite = false;        // 收藏（列表置顶分区）
  std::string tags;             // 标签，逗号分隔，可空
  std::string dynamic_forwards;  // -D SOCKS 列表：[bind:]port，分号分隔
  // 保活预设：""（旧数据）| "standard" 30s×3 | "weak" 15s×6 |
  // "off" 关闭。预设化不给自由数值（与终端双预设同哲学）。
  std::string keepalive;
  bool auto_reconnect = false;  // 断线自动重连（仅 key/agent 实际生效）
  bool agent_forward = false;   // -A
  std::string upload_dir;       // scp 上传目标目录，可空 = 远端 home
  std::string note;
  // 连接后自动执行命令：每行一条，shell 就绪后按序发送（回显可见）。
  // 随主机配置 DPAPI 加密存储并进入同步包；内容不进日志/Toast。
  std::string startup_commands;
  bool startup_enabled = true;  // 关 = 保留命令但连接时不执行
  long long last_connected = 0;  // unix 秒，0 = 从未连接
  // 编辑打戳（unix 秒，0 = 旧数据未记录）：同步合并按它裁决新旧，
  // last_connected 只表示最近连接、绝不参与编辑新旧判定（连接
  // 一次不能覆盖另一设备的新编辑）。保存主机时打戳。
  long long updated_at = 0;
};

struct TermSettings {
  // 终端样式预设 id："classic"（深色经典）| "soft"（柔和护眼）。
  // 页面只给两套整套预设（字体栈/字号/配色/光标），持久化只存 id；
  // 空/未知 = 旧数据，由 EffectiveTermPreset 按旧 font_size 迁移。
  std::string preset;
  // 旧自由配置字段：仅作迁移来源与旧版本回读兼容，不再由页面编辑。
  // 保存预设时同步维护（font_family 清空、font_size 写预设字号），
  // 旧版本读新库/同步包仍得到最接近的字号。
  std::string font_family;  // 空 = 页面默认等宽字体栈
  int font_size = 14;       // 10..24
  int win_x = -1;           // 窗口位置/尺寸（-1 = 默认居中）
  int win_y = -1;
  int win_w = 0;
  int win_h = 0;
};

// 常用命令：名称 + 单行命令文本，vector 顺序即显示顺序。
// 随主机库 DPAPI 存储并进入同步包 E2E 加密上云；点击只填入
// 终端输入行（或填入并执行），命令内容不进日志。
struct CommonCommand {
  std::string id;       // 本地稳定 id（hex，创建时生成）
  std::string name;     // 显示名
  std::string command;  // 单行命令文本
  long long updated_at = 0;  // 编辑打戳（unix 秒，0 = 旧数据）
};

// 删除墓碑：删主机/命令时留 {id, deleted_at}，随本地库与同步包
// 传播，合并按时间裁决（墓碑新于对方 updated_at 才删），防已删
// 条目被另一设备的旧包复活。保留 180 天后清理（见 ssh_sync 合并）。
struct Tombstone {
  std::string id;
  long long deleted_at = 0;  // unix 秒
  std::string kind;          // "host" | "command"（旧包无此字段=host）
};

struct StoreData {
  std::vector<SshHost> hosts;
  std::vector<CommonCommand> commands;
  TermSettings settings;
  std::vector<Tombstone> tombstones;  // 旧库/旧包无字段 = 空
};

// 本地主机数上限：与同步包 kMaxHosts 同口径，保存时超限明示拒绝，
// 不让本地攒到同步时才整包失败。
constexpr size_t kMaxLocalHosts = 512;
constexpr size_t kMaxTombstones = 2048;
constexpr long long kTombstoneRetentionSec = 180LL * 24 * 3600;
// 入站时间戳允许的时钟偏差：超过 now+300s 的 updated_at/deleted_at
// 一律钳到 now+300s，伪造/时钟错乱的未来戳不能在合并裁决里
// 永久压过真实编辑、也不能把墓碑保留期无限推后。
constexpr long long kFutureTimestampSlackSec = 300;
inline long long ClampFutureTimestamp(long long ts, long long now_sec) {
  if (now_sec > 0 && ts > now_sec + kFutureTimestampSlackSec) {
    return now_sec + kFutureTimestampSlackSec;
  }
  return ts;
}

// 同步包/本地库 id 字符集：主机/命令/墓碑 id 只允许
// [A-Za-z0-9._-]{1,128}（本机生成为 hex，冲突副本带 -r 后缀，
// 都在集内）；入站超集 id 整包拒绝，防 id 携带路径/控制字符
// 进入后续拼接面。
inline bool IsValidSyncId(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                    c == '-';
    if (!ok) return false;
  }
  return true;
}

// 墓碑统一维护入口（删除路径与 Load/Save prune 共用，防墓碑
// 只增不减攒过上限后整库/整包自锁）：同 kind+id 去重取
// deleted_at 最大；丢弃超过 180 天的；仍超上限丢最旧并计数
// 返回，调用方据此向用户明示（丢弃意味着极旧删除可能被
// 另一设备的旧包复活，不能静默）。
struct TombstonePruneResult {
  int dropped_expired = 0;
  int dropped_oldest = 0;  // 超上限丢弃（需 UI 明示）
};
inline TombstonePruneResult PruneTombstones(
    std::vector<Tombstone>* tombs, long long now_sec) {
  TombstonePruneResult result;
  std::vector<Tombstone> deduped;
  for (const Tombstone& t : *tombs) {
    if (t.id.empty()) continue;
    const std::string kind = t.kind.empty() ? "host" : t.kind;
    bool merged = false;
    for (Tombstone& d : deduped) {
      if (d.kind == kind && d.id == t.id) {
        d.deleted_at = std::max(d.deleted_at, t.deleted_at);
        merged = true;
        break;
      }
    }
    if (!merged) {
      Tombstone copy = t;
      copy.kind = kind;
      deduped.push_back(std::move(copy));
    }
  }
  if (now_sec > 0) {
    const size_t before = deduped.size();
    deduped.erase(
        std::remove_if(deduped.begin(), deduped.end(),
                       [now_sec](const Tombstone& t) {
                         return t.deleted_at <
                                now_sec - kTombstoneRetentionSec;
                       }),
        deduped.end());
    result.dropped_expired =
        static_cast<int>(before - deduped.size());
  }
  if (deduped.size() > kMaxTombstones) {
    std::sort(deduped.begin(), deduped.end(),
              [](const Tombstone& a, const Tombstone& b) {
                return a.deleted_at < b.deleted_at;
              });
    const size_t drop = deduped.size() - kMaxTombstones;
    result.dropped_oldest = static_cast<int>(drop);
    deduped.erase(deduped.begin(),
                  deduped.begin() + static_cast<long>(drop));
  }
  *tombs = std::move(deduped);
  return result;
}

// 删除一条主机/命令时留墓碑的唯一入口：去重 + 过期清理 +
// 超限丢最旧（返回值同 PruneTombstones，UI 据 dropped_oldest
// 明示）。deleted_at 同样钳未来戳。
inline TombstonePruneResult AddTombstone(std::vector<Tombstone>* tombs,
                                         const std::string& kind,
                                         const std::string& id,
                                         long long deleted_at,
                                         long long now_sec) {
  if (!id.empty()) {
    tombs->push_back(Tombstone{
        id, ClampFutureTimestamp(deleted_at, now_sec), kind});
  }
  return PruneTombstones(tombs, now_sec);
}

// 有效预设：显式 preset 优先；旧数据（空/未知，如未来版本的新预设
// 被旧构建读到）按旧字号映射最接近的一套——≥15 → soft（15px），
// 其余 → classic（14px）；旧自定义字体忽略。页面 currentPresetId
// 同口径。序列化写有效值，旧库在下一次保存时即完成迁移落盘。
inline std::string EffectiveTermPreset(const TermSettings& s) {
  if (s.preset == "classic" || s.preset == "soft") return s.preset;
  return s.font_size >= 15 ? "soft" : "classic";
}

// ---------------------------------------------------------------------------
// 字段校验。返回空串 = 合法；否则返回可直接展示的中文错误。
// ---------------------------------------------------------------------------

inline bool HasControlOrSpace(const std::string& s) {
  for (unsigned char c : s) {
    if (c <= 0x20 || c == 0x7F) return true;
  }
  return false;
}

// 主机名 / IPv4 / IPv6。严格字符集：注入面（空格、; & | $ ` " ' 等）
// 一律拒绝；首字符 '-' 拒绝（防选项注入，纵使 argv 隔离也不放行）。
inline std::string ValidateHostField(const std::string& host) {
  if (host.empty()) return "主机地址不能为空";
  if (host.size() > 253) return "主机地址过长";  // i18n-exempt: pure-logic error, core has no i18n dep
  if (host.front() == '-') return "主机地址不能以 - 开头";
  if (host.front() == '.' || host.back() == '.') {
    // 尾点 FQDN 合法（example.com.），首点不合法。
    if (host.front() == '.') return "主机地址格式不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
  }
  for (unsigned char c : host) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                    c == '_' || c == ':' || c == '%';
    if (!ok) return "主机地址含有不允许的字符";
  }
  // ':' 只应出现在 IPv6 里；出现时要求至少两个 ':'（单个冒号多半是
  // 把端口误填进了地址）。
  const size_t colons =
      static_cast<size_t>(std::count(host.begin(), host.end(), ':'));
  if (colons == 1) return "地址里不要带端口，端口请填在端口栏";
  if (colons > 0 && host.find("::") == std::string::npos && colons < 2) {
    return "IPv6 地址格式不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
  }
  return {};
}

inline bool IsIpv6Host(const std::string& host) {
  return host.find(':') != std::string::npos;
}

inline std::string ValidateUserField(const std::string& user) {
  if (user.empty()) return {};  // 可空
  if (user.size() > 64) return "用户名过长";
  if (user.front() == '-') return "用户名不能以 - 开头";
  int backslashes = 0;
  for (unsigned char c : user) {
    if (c == '\\') {
      ++backslashes;  // DOMAIN\user 形式放行一个
      continue;
    }
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                    c == '_';
    if (!ok) return "用户名含有不允许的字符";
  }
  if (backslashes > 1) return "用户名格式不正确";
  return {};
}

// 端口文本 → int。严格十进制，无符号无空格。
inline bool ParsePort(const std::string& text, int* out) {
  if (text.empty() || text.size() > 5) return false;
  long v = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  if (v < 1 || v > 65535) return false;
  if (out) *out = static_cast<int>(v);
  return true;
}

inline std::string ValidateIdentityFile(const std::string& path) {
  if (path.empty()) return {};  // 可空
  if (path.size() > 1024) return "密钥路径过长";
  if (path.front() == '-') return "密钥路径不能以 - 开头，请填完整路径";
  for (unsigned char c : path) {
    if (c < 0x20 || c == 0x7F) return "密钥路径含有不允许的字符";
  }
  return {};
}

// -J 透传：逗号分隔的 [user@]host[:port] 链。逐段按主机/用户/端口
// 同口径校验；IPv6 跳板需写 [::1]:port 或 [::1]。
inline std::string ValidateJumpField(const std::string& jump) {
  if (jump.empty()) return {};
  if (jump.size() > 512) return "跳板配置过长";
  if (HasControlOrSpace(jump)) return "跳板配置不能含空格";
  size_t pos = 0;
  while (pos <= jump.size()) {
    const size_t comma = jump.find(',', pos);
    const std::string seg = jump.substr(
        pos, comma == std::string::npos ? std::string::npos : comma - pos);
    if (seg.empty()) return "跳板配置格式不正确（空段）";
    std::string rest = seg;
    const size_t at = rest.rfind('@');
    if (at != std::string::npos) {
      if (at == 0) return "跳板用户名不能为空";  // i18n-exempt: pure-logic error, core has no i18n dep
      const std::string err = ValidateUserField(rest.substr(0, at));
      if (!err.empty()) return "跳板" + err;
      rest = rest.substr(at + 1);
    }
    std::string host = rest;
    if (!rest.empty() && rest.front() == '[') {
      const size_t close = rest.find(']');
      if (close == std::string::npos) return "跳板 IPv6 地址缺少 ]";  // i18n-exempt: pure-logic error, core has no i18n dep
      host = rest.substr(1, close - 1);
      const std::string tail = rest.substr(close + 1);
      if (!tail.empty()) {
        if (tail.front() != ':' || !ParsePort(tail.substr(1), nullptr)) {
          return "跳板端口不正确";
        }
      }
    } else {
      const size_t colon = rest.rfind(':');
      if (colon != std::string::npos) {
        if (rest.find(':') != colon) {
          // 裸 IPv6（如 ::1）不被 OpenSSH -o ProxyJump 接受，必须用 [::1]。
          return "跳板 IPv6 地址请用 [::1] 形式";  // i18n-exempt: pure-logic error, core has no i18n dep
        }
        host = rest.substr(0, colon);
        if (!ParsePort(rest.substr(colon + 1), nullptr)) {
          return "跳板端口不正确";
        }
      }
    }
    const std::string err = ValidateHostField(host);
    if (!err.empty()) return "跳板" + err;
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return {};
}

// 单条转发：[bind:]port:host:hostport（-L/-R 同形）。bind 可为
// 主机名/IP/'*'；host 为目标主机名/IP（IPv6 目标需 [::1] 形式）。
inline std::string ValidateForwardSpec(const std::string& spec) {
  if (spec.empty()) return "转发配置不能为空";
  if (spec.size() > 256) return "转发配置过长";
  if (HasControlOrSpace(spec)) return "转发配置不能含空格";
  if (spec.front() == '-') return "转发配置不能以 - 开头";
  // 按 ':' 切分，但 [ipv6] 段整体保留。
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= spec.size()) {
    if (i < spec.size() && spec[i] == '[') {
      const size_t close = spec.find(']', i);
      if (close == std::string::npos) return "转发配置 IPv6 缺少 ]";
      parts.push_back(spec.substr(i, close - i + 1));
      i = close + 1;
      if (i < spec.size()) {
        if (spec[i] != ':') return "转发配置格式不正确";
        ++i;
      }
      continue;
    }
    const size_t colon = spec.find(':', i);
    if (colon == std::string::npos) {
      parts.push_back(spec.substr(i));
      break;
    }
    parts.push_back(spec.substr(i, colon - i));
    i = colon + 1;
  }
  // 合法形态：port:host:hostport 或 bind:port:host:hostport。
  if (parts.size() != 3 && parts.size() != 4) {
    return "转发格式应为 [绑定地址:]本地端口:目标主机:目标端口";
  }
  const size_t base = parts.size() - 3;
  if (base == 1) {
    const std::string& bind = parts[0];
    if (bind != "*") {
      std::string b = bind;
      if (b.size() >= 2 && b.front() == '[' && b.back() == ']') {
        b = b.substr(1, b.size() - 2);
      }
      const std::string err = ValidateHostField(b);
      if (!err.empty()) return "转发绑定地址不正确";
    }
  }
  if (!ParsePort(parts[base], nullptr)) return "转发本地端口不正确";
  {
    std::string target = parts[base + 1];
    if (target.size() >= 2 && target.front() == '[' && target.back() == ']') {
      target = target.substr(1, target.size() - 2);
    }
    const std::string err = ValidateHostField(target);
    if (!err.empty()) return "转发目标主机不正确";
  }
  if (!ParsePort(parts[base + 2], nullptr)) return "转发目标端口不正确";
  return {};
}

// 分号分隔的转发列表（空 = 无）。
inline std::vector<std::string> SplitForwards(const std::string& list) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= list.size()) {
    const size_t semi = list.find(';', pos);
    std::string seg = list.substr(
        pos, semi == std::string::npos ? std::string::npos : semi - pos);
    // 容忍段首尾空格（表单输入），段内空格仍由校验拒绝。
    const size_t b = seg.find_first_not_of(" \t");
    const size_t e = seg.find_last_not_of(" \t");
    if (b != std::string::npos) out.push_back(seg.substr(b, e - b + 1));
    if (semi == std::string::npos) break;
    pos = semi + 1;
  }
  return out;
}

inline std::string ValidateForwardList(const std::string& list) {
  for (const std::string& spec : SplitForwards(list)) {
    const std::string err = ValidateForwardSpec(spec);
    if (!err.empty()) return err;
  }
  return {};
}

// 动态转发 -D：[bind:]port（SOCKS 代理）。bind 口径与 -L 相同；
// 页面默认只生成 127.0.0.1:port，用户手写 0.0.0.0 才对外暴露。
inline std::string ValidateDynamicForwardSpec(const std::string& spec) {
  if (spec.empty()) return "动态转发配置不能为空";  // i18n-exempt: pure-logic error, core has no i18n dep
  if (spec.size() > 256) return "动态转发配置过长";  // i18n-exempt: pure-logic error, core has no i18n dep
  if (HasControlOrSpace(spec)) return "动态转发配置不能含空格";  // i18n-exempt: pure-logic error, core has no i18n dep
  if (spec.front() == '-') return "动态转发配置不能以 - 开头";  // i18n-exempt: pure-logic error, core has no i18n dep
  std::string rest = spec;
  if (rest.front() == '[') {  // [ipv6]:port
    const size_t close = rest.find(']');
    if (close == std::string::npos) return "动态转发 IPv6 缺少 ]";  // i18n-exempt: pure-logic error, core has no i18n dep
    const std::string err =
        ValidateHostField(rest.substr(1, close - 1));
    if (!err.empty()) return "动态转发绑定地址不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
    if (close + 1 >= rest.size() || rest[close + 1] != ':' ||
        !ParsePort(rest.substr(close + 2), nullptr)) {
      return "动态转发端口不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
    }
    return {};
  }
  const size_t colon = rest.rfind(':');
  if (colon == std::string::npos) {
    return ParsePort(rest, nullptr) ? std::string{}
                                    : std::string("动态转发端口不正确");  // i18n-exempt: pure-logic error, core has no i18n dep
  }
  if (rest.find(':') != colon) return "动态转发格式应为 [绑定地址:]端口";  // i18n-exempt: pure-logic error, core has no i18n dep
  const std::string bind = rest.substr(0, colon);
  if (bind != "*") {
    const std::string err = ValidateHostField(bind);
    if (!err.empty()) return "动态转发绑定地址不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
  }
  if (!ParsePort(rest.substr(colon + 1), nullptr)) {
    return "动态转发端口不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
  }
  return {};
}

inline std::string ValidateDynamicForwardList(const std::string& list) {
  for (const std::string& spec : SplitForwards(list)) {
    const std::string err = ValidateDynamicForwardSpec(spec);
    if (!err.empty()) return err;
  }
  return {};
}

// 保活预设 → ServerAliveInterval/CountMax。空/未知（旧数据或未来
// 版本新预设被旧构建读到）一律 standard，与历史硬编码 30×3 一致。
inline std::string EffectiveKeepalive(const SshHost& h) {
  if (h.keepalive == "off" || h.keepalive == "weak") return h.keepalive;
  return "standard";
}

// 远端路径（scp 上传目录 / 下载源路径）。现代 OpenSSH scp 默认走
// SFTP 协议、路径按字面传递，但仍拒绝 shell 元字符与首 '-'，
// 避免旧式 scp/远端 shell 解释面。
inline std::string ValidateRemotePath(const std::string& path,
                                      bool allow_empty) {
  if (path.empty()) return allow_empty ? std::string{} : "远端路径不能为空";
  if (path.size() > 1024) return "远端路径过长";
  if (path.front() == '-') return "远端路径不能以 - 开头";
  for (unsigned char c : path) {
    if (c < 0x20 || c == 0x7F) return "远端路径含有不允许的字符";
    if (c == ';' || c == '&' || c == '|' || c == '$' || c == '`' ||
        c == '"' || c == '\'' || c == '<' || c == '>' || c == '\n') {
      return "远端路径含有不允许的字符（; & | $ ` \" ' < >）";
    }
  }
  return {};
}

inline std::string ValidateDisplayText(const std::string& text,
                                       const char* what, size_t max_len,
                                       bool allow_empty) {
  if (text.empty()) {
    return allow_empty ? std::string{} : std::string(what) + "不能为空";
  }
  if (text.size() > max_len) return std::string(what) + "过长";
  for (unsigned char c : text) {
    if (c < 0x20 || c == 0x7F) return std::string(what) + "含有不允许的字符";
  }
  return {};
}


inline std::string LowerAscii(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

// ---------------------------------------------------------------------------
// 连接后自动执行命令
// ---------------------------------------------------------------------------
constexpr size_t kMaxStartupLines = 50;
constexpr size_t kMaxStartupLineBytes = 1024;
constexpr size_t kMaxStartupTotalBytes = 8192;

// 拆分命令：按行、去首尾空白、跳过空行；CRLF 归一。不做 shell 语法
// 过滤——用户编辑自己的命令在自己的会话执行，管道/&&/环境变量照常。
inline std::vector<std::string> SplitStartupCommands(
    const std::string& text) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    std::string line = text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    const size_t b = line.find_first_not_of(" \t\r");
    const size_t e = line.find_last_not_of(" \t\r");
    if (b != std::string::npos) out.push_back(line.substr(b, e - b + 1));
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return out;
}

inline std::string ValidateStartupCommands(const std::string& text) {
  if (text.size() > kMaxStartupTotalBytes) {
    return "自动执行命令总长度超上限（8192 字节）";
  }
  for (unsigned char c : text) {
    if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c == 0x7F) {
      return "自动执行命令含有不允许的控制字符";
    }
  }
  const std::vector<std::string> lines = SplitStartupCommands(text);
  if (lines.size() > kMaxStartupLines) {
    return "自动执行命令最多 50 行";
  }
  for (const std::string& line : lines) {
    if (line.size() > kMaxStartupLineBytes) {
      return "自动执行命令单行超上限（1024 字节）";
    }
  }
  return {};
}

constexpr size_t kMaxCommonCommands = 100;
constexpr size_t kMaxCommonCommandNameBytes = 128;
constexpr size_t kMaxCommonCommandBytes = 2048;

// 常用命令整表校验（保存与同步包入站共用）：单行、无控制字符
// （填入终端时不会夹带回车/ESC 提前执行或驱动终端），id 唯一。
inline std::string ValidateCommonCommands(
    const std::vector<CommonCommand>& commands, bool allow_empty_id = false) {
  if (commands.size() > kMaxCommonCommands) {
    return "常用命令最多 100 条";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  }
  std::vector<std::string> ids;
  for (const CommonCommand& c : commands) {
    if (c.id.empty()) {
      if (!allow_empty_id) return "常用命令 id 不合法";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
    } else {
      if (c.id.size() > 64) return "常用命令 id 不合法";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
      for (const std::string& seen : ids) {
        if (seen == c.id) return "常用命令 id 重复";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
      }
      ids.push_back(c.id);
    }
    if (c.name.empty() || c.name.size() > kMaxCommonCommandNameBytes) {
      return "常用命令名称不能为空且不超过 128 字节";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
    }
    if (c.command.empty() || c.command.size() > kMaxCommonCommandBytes) {
      return "常用命令不能为空且不超过 2048 字节";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
    }
    for (unsigned char ch : c.name) {
      if (ch < 0x20 || ch == 0x7F) return "常用命令名称含有控制字符";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
    }
    for (unsigned char ch : c.command) {
      if ((ch < 0x20 && ch != '\t') || ch == 0x7F) {
        return "常用命令须为单行且不含控制字符";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
      }
    }
  }
  return {};
}

// shell 就绪判定（纯逻辑，deskTerm 定时器驱动）：
// - 必须见过输出且最后一行像 shell 提示符（$ # % > 结尾）、
//   输出静默满 700ms、连接满 1200ms，才发送第一条；认不出
//   提示符（自定义主题）走 15s + 静默 3s 兜底。只看静默会在
//   慢连接时把命令灌进尚未出现的密码提示，故不用。
// - 每一行发送前都查尾部输出：像密码/口令/验证码/指纹确认等
//   交互提示时绝不发送（命令会被当密码输入或误答 yes/no）。
//   首行如此，后续行同样如此——第一行 sudo 触发密码提示时，
//   第二行必须暂停，等用户答完、提示符回来且再次静默才续发。
// - 行间静默口径与首行一致：提示符形态 + 静默 700ms 快发；
//   认不出提示符走静默 3s 兜底（认证已过，不再等首行的 15s）。
//   静默从「上一行发送」与「最后输出」较晚者起算，且快发要求
//   上一行发送后确有新输出——否则旧提示符尾巴会让下一行在
//   sudo 提示出现前就被灌进去。
// - 超时放弃剩余命令：首行 60s 未就绪；后续行等待（命令长跑
//   输出不断/无静默）60s；命中交互提示暂停等用户答题 120s。
//   放弃由调用方在终端/状态明示，命令内容不进日志。
enum class StartupDecision { Wait, Send, Abandon };

constexpr long long kStartupQuietMs = 700;
constexpr long long kStartupFallbackQuietMs = 3000;
constexpr long long kStartupFirstTimeoutMs = 60000;
constexpr long long kStartupLineTimeoutMs = 60000;
constexpr long long kStartupBlockedTimeoutMs = 120000;

inline std::string StripAnsiForPrompt(const std::string& tail) {
  std::string out;
  for (size_t i = 0; i < tail.size();) {
    const unsigned char c = static_cast<unsigned char>(tail[i]);
    if (c == 0x1B && i + 1 < tail.size() && tail[i + 1] == '[') {
      i += 2;
      while (i < tail.size() &&
             !(tail[i] >= '@' && tail[i] <= '~')) {
        ++i;
      }
      if (i < tail.size()) {
        // ConPTY 常用光标定位/下移序列（H/f/E/B）代替 \n 换行：
        // 若直接吞掉会把整屏 MOTD 与 shell 提示符粘成一行，导致误拦或
        // 识别不出提示符。遇到这些终结符时补一个 \n 还原真实行边界。
        const char fin = tail[i];
        if ((fin == 'H' || fin == 'f' || fin == 'E' || fin == 'B') &&
            !out.empty() && out.back() != '\n') {
          out.push_back('\n');
        }
        ++i;
      }
      continue;
    }
    if (c == 0x1B && i + 1 < tail.size() && tail[i + 1] == ']') {
      i += 2;
      while (i < tail.size() && tail[i] != '\x07' &&
             !(tail[i] == '\x1B' && i + 1 < tail.size() &&
               tail[i + 1] == '\\')) {
        ++i;
      }
      if (i < tail.size() && tail[i] == '\x07') ++i;
      else if (i + 1 < tail.size()) i += 2;
      continue;
    }
    if (c >= 0x20 || c == '\n' || c == '\t') out.push_back(tail[i]);
    ++i;
  }
  return LowerAscii(out);
}

inline std::string StartupLastLine(const std::string& output_tail) {
  const std::string t = StripAnsiForPrompt(output_tail);
  size_t end = t.size();
  while (end > 0 && (t[end - 1] == '\n' || t[end - 1] == '\r' ||
                     t[end - 1] == ' ' || t[end - 1] == '\t')) {
    --end;
  }
  size_t begin = end;
  while (begin > 0 && t[begin - 1] != '\n' && t[begin - 1] != '\r') {
    --begin;
  }
  return t.substr(begin, end - begin);
}

namespace detail {

// 短关键词（pin/otp 等）按词界匹配，避免 shipping 之类误拦。
inline bool ContainsWord(const std::string& line, const char* word) {
  const size_t len = std::string(word).size();
  size_t pos = 0;
  while ((pos = line.find(word, pos)) != std::string::npos) {
    const bool left_ok =
        pos == 0 ||
        !std::isalnum(static_cast<unsigned char>(line[pos - 1]));
    const size_t after = pos + len;
    const bool right_ok =
        after >= line.size() ||
        !std::isalnum(static_cast<unsigned char>(line[after]));
    if (left_ok && right_ok) return true;
    pos = after;
  }
  return false;
}

inline bool EndsWith(const std::string& s, const char* suffix) {
  const size_t len = std::string(suffix).size();
  return s.size() >= len && s.compare(s.size() - len, len, suffix) == 0;
}

}  // namespace detail

inline bool StartupPromptBlocked(const std::string& output_tail) {
  // 只看最后一行：横幅里出现 password 字样（如过期提醒）不误拦，
  // 真正的密码/指纹提示必然停在最后一行等输入。宁可暂停不可
  // 误发：未知形态靠「敏感关键词 + 提示式结尾（冒号/问号/>）」
  // 与「关键词收尾」启发式兜底，误拦的代价只是等提示符回来
  // 或超时放弃并明示，误发的代价是命令被当密码/答案吞掉。
  const std::string line = StartupLastLine(output_tail);
  if (line.empty()) return false;
  // 以 $ # % 结尾是 shell 提示符的强信号（目录名叫 password
  // 也照常放行）；密码/确认提示以冒号或问号收尾，不长这样。
  // '>' 不豁免：交互提示也常用 > 收尾。
  const char last = line.back();
  if (last == '$' || last == '#' || last == '%') return false;
  // PowerShell 提示符 "PS C:\...>" 同样是强信号，路径含敏感词
  // 不误拦；密码提示不会以 "ps " 开头。
  if (last == '>' && line.rfind("ps ", 0) == 0) return false;

  // 强信号：出现在最后一行任意位置即拦截（提示可能不带冒号，
  // 如 "Enter your password"、"请输入短信验证码"）。
  static const char* kStrong[] = {
      "password", "passphrase", "passcode", "verification code",
      "authentication code", "security code", "one-time",
      "one time code", "pin code", "continue connecting",
      "are you sure", "(yes/no", "yes/no", "y/n", "press enter",
      "press any key", "authentication is required",
      "authentication required", "密码", "口令", "验证码", "校验码",
      "动态码", "短信码", "短信验证", "认证码", "安全码", "令牌",  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
      "二次验证", "双重验证", "身份验证", "指纹确认", "确认指纹",  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
      "按回车", "按任意键", "凭证",  // i18n-exempt: prompt pattern
  };
  for (const char* needle : kStrong) {
    if (line.find(needle) != std::string::npos) return true;
  }
  if (detail::ContainsWord(line, "otp")) return true;

  // 提示式结尾：冒号（含全角）/问号（含全角）/> 收尾，且含
  // 敏感关键词——覆盖 "Enter PIN:"、"Secret:"、"login:"、
  // "用户名："、"服务器指纹：" 等未知形态。
  const bool prompt_ending = last == ':' || last == '?' || last == '>' ||
                             detail::EndsWith(line, "：") ||
                             detail::EndsWith(line, "？");
  // 关键词收尾（无标点）：如 "Enter token"、"enter pin"。
  std::string trimmed = line;
  while (!trimmed.empty() &&
         (trimmed.back() == ':' || trimmed.back() == '?' ||
          trimmed.back() == '>' || trimmed.back() == ']' ||
          trimmed.back() == ')')) {
    trimmed.pop_back();
  }
  if (detail::EndsWith(trimmed, "：") || detail::EndsWith(trimmed, "？")) {
    trimmed.erase(trimmed.size() - 3);
  }
  static const char* kKeywords[] = {
      "token", "secret", "credential", "credentials", "login",
      "username", "user name", "user", "authentication",
      "fingerprint", "challenge", "tokencode", "code", "factor",
      "response", "option", "select", "choose", "choice",
      "authenticator", "用户名", "账号", "账户", "密钥", "指纹",
  };
  for (const char* keyword : kKeywords) {
    if (prompt_ending &&
        line.find(keyword) != std::string::npos) {
      return true;
    }
    if (detail::EndsWith(trimmed, keyword)) return true;
  }
  for (const char* word : {"pin", "otp", "2fa", "mfa"}) {
    if (prompt_ending && detail::ContainsWord(line, word)) return true;
    if (detail::EndsWith(trimmed, word) &&
        (trimmed.size() == std::string(word).size() ||
         !std::isalnum(static_cast<unsigned char>(
             trimmed[trimmed.size() - std::string(word).size() - 1])))) {
      return true;
    }
  }
  // "enter/input + 敏感词" 无冒号形态，如 "Enter security key"、
  // "Input the code"（code/key 单独太宽，只在 enter/input 后拦）。
  if (line.find("enter ") != std::string::npos ||
      line.find("input ") != std::string::npos ||
      line.find("请输入") != std::string::npos) {
    static const char* kEnterKeywords[] = {
        "code", "key", "token", "secret", "credential", "用户名",
        "账号", "账户", "密钥",
    };
    for (const char* keyword : kEnterKeywords) {
      if (line.find(keyword) != std::string::npos) return true;
    }
    if (detail::ContainsWord(line, "pin") ||
        detail::ContainsWord(line, "otp")) {
      return true;
    }
  }
  return false;
}

// 提示符形态：最后一行以 $ # % > 结尾（bash/zsh/fish/PowerShell
// 常见形态）。这是 shell 已就绪的最强信号；自定义提示符走
// DecideStartupReady 的长静默兜底。
inline bool StartupPromptReady(const std::string& output_tail) {
  const std::string line = StartupLastLine(output_tail);
  if (line.empty()) return false;
  const char last = line.back();
  return last == '$' || last == '#' || last == '%' || last == '>';
}

// 终端模拟器自动应答序列判定（ConPTY/远端发起查询后，xterm.js 经 onData
// 自动回送的协议应答，并非用户手动输入）：
// - CPR/DSR: ESC [ row;col R / ESC [ ?row;col R / ESC [ n / ESC [ ?n
// - DA1/DA2/DA3: ESC [ ?...c / ESC [ >...c / ESC [ =...c
// - Focus In/Out: ESC [ I / ESC [ O
// - DECRPM: ESC [ ?p1;p2$y / ESC [ p1;p2$y
// - XTWINOPS 尺寸报告: ESC [ 4;h;w t / ESC [ 8;r;c t
// - OSC 颜色等查询应答: ESC ] digits;... (BEL | ST)
// - DCS 应答 (XTVERSION/DECRQSS 等): ESC P ... ST (ESC \)
// 必须整段完全由上述协议应答组成才返回 true；任何真实按键（含单独 ESC、
// 方向键 ESC [ A、功能键、Ctrl+C、普通文本或混合字节）一律返回 false。
inline bool IsTerminalProtocolReply(const std::string& bytes) {
  if (bytes.empty()) return false;
  auto is_digits_semi = [](const std::string& s, size_t b, size_t e) {
    if (b >= e) return false;
    bool has_digit = false;
    for (size_t k = b; k < e; ++k) {
      const char ch = s[k];
      if (ch >= '0' && ch <= '9') {
        has_digit = true;
      } else if (ch != ';') {
        return false;
      }
    }
    return has_digit;
  };
  size_t i = 0;
  const size_t n = bytes.size();
  while (i < n) {
    if (bytes[i] != '\x1b' || i + 1 >= n) return false;
    const char next = bytes[i + 1];
    if (next == '[') {
      size_t p = i + 2;
      if (p >= n) return false;
      // Focus In / Focus Out: ESC [ I / ESC [ O
      if (bytes[p] == 'I' || bytes[p] == 'O') {
        i = p + 1;
        continue;
      }
      const char prefix =
          (bytes[p] == '?' || bytes[p] == '>' || bytes[p] == '=')
              ? bytes[p++]
              : '\0';
      const size_t params_start = p;
      while (p < n && ((bytes[p] >= '0' && bytes[p] <= '9') ||
                       bytes[p] == ';')) {
        ++p;
      }
      const size_t params_end = p;
      if (p >= n) return false;
      // DECRPM: ESC [ [?] digits;digits $y
      if (bytes[p] == '$' && p + 1 < n && bytes[p + 1] == 'y' &&
          (prefix == '\0' || prefix == '?') &&
          is_digits_semi(bytes, params_start, params_end) &&
          bytes.find(';', params_start) < params_end) {
        i = p + 2;
        continue;
      }
      const char fin = bytes[p];
      // DA1/DA2/DA3: ESC [ (?|>|=) digits/semi c
      if (fin == 'c' && prefix != '\0' &&
          is_digits_semi(bytes, params_start, params_end)) {
        i = p + 1;
        continue;
      }
      // CPR: ESC [ [?] row;col R
      if (fin == 'R' && (prefix == '\0' || prefix == '?') &&
          is_digits_semi(bytes, params_start, params_end) &&
          bytes.find(';', params_start) < params_end) {
        i = p + 1;
        continue;
      }
      // DSR: ESC [ [?] digits n
      if (fin == 'n' && (prefix == '\0' || prefix == '?') &&
          is_digits_semi(bytes, params_start, params_end)) {
        i = p + 1;
        continue;
      }
      // XTWINOPS 尺寸报告: ESC [ (4|8);...;... t
      if (fin == 't' && prefix == '\0' &&
          is_digits_semi(bytes, params_start, params_end) &&
          (bytes[params_start] == '4' || bytes[params_start] == '8') &&
          params_start + 1 < params_end && bytes[params_start + 1] == ';') {
        i = p + 1;
        continue;
      }
      return false;
    }
    if (next == ']') {
      // OSC 应答：ESC ] digits;... (BEL | ESC \)
      size_t p = i + 2;
      const size_t code_start = p;
      while (p < n && bytes[p] >= '0' && bytes[p] <= '9') ++p;
      if (p == code_start || p >= n || bytes[p] != ';') return false;
      ++p;
      bool closed = false;
      while (p < n) {
        if (bytes[p] == '\x07') {
          i = p + 1;
          closed = true;
          break;
        }
        if (bytes[p] == '\x1b' && p + 1 < n && bytes[p + 1] == '\\') {
          i = p + 2;
          closed = true;
          break;
        }
        ++p;
      }
      if (!closed) return false;
      continue;
    }
    if (next == 'P') {
      // DCS 应答：ESC P ... ESC \ (XTVERSION / DECRQSS 等)
      size_t p = i + 2;
      bool closed = false;
      while (p + 1 < n) {
        if (bytes[p] == '\x1b' && bytes[p + 1] == '\\') {
          i = p + 2;
          closed = true;
          break;
        }
        ++p;
      }
      if (!closed) return false;
      continue;
    }
    return false;
  }
  return true;
}

inline StartupDecision DecideStartupReady(long long elapsed_ms,
                                          long long quiet_ms,
                                          bool saw_output,
                                          bool prompt_blocked,
                                          bool prompt_ready) {
  if (elapsed_ms >= kStartupFirstTimeoutMs) {
    return StartupDecision::Abandon;
  }
  if (!saw_output || prompt_blocked) return StartupDecision::Wait;
  // 主路径：提示符形态 + 静默 700ms。慢连接（TCP/认证耗时）时
  // ConPTY 先有转义输出再静默，若只看静默会把命令灌进尚未出现
  // 的密码提示——提示符形态杜绝这一点。
  if (prompt_ready && elapsed_ms >= 1200 && quiet_ms >= kStartupQuietMs) {
    return StartupDecision::Send;
  }
  // 兜底：自定义提示符认不出时，15s + 静默 3s 才发（此时认证
  // 必然已过或密码提示已被上面拦截）。
  if (elapsed_ms >= 15000 && quiet_ms >= kStartupFallbackQuietMs) {
    return StartupDecision::Send;
  }
  return StartupDecision::Wait;
}

// 后续行判定（第二行起，每行发送前调用）：
// - wait_elapsed_ms：本行累计非拦截等待毫秒数（命令运行/等
//   静默）；quiet_ms：距「上一行发送与最后输出较晚者」的静默
//   毫秒数；saw_output_since_send：上一行发送后是否确有新
//   输出（回显/命令输出/新提示符）。
// - blocked_elapsed_ms：本行累计命中交互提示暂停的毫秒数
//   （答错重问等多段暂停累加；未命中传 0）。命中即暂停
//   （哪怕静默已满），等提示消失——用户答完出现提示符——
//   再按静默口径续发；累计暂停满 120s 放弃剩余命令。非拦截
//   等待满 60s 同样放弃，避免几小时后用户 Ctrl-C 时陈旧命令
//   突然执行。两类等待分开累计：答题花掉的时间不吃命令
//   运行的 60s 额度，反之亦然。
// - 发送口径与首行一致：提示符形态 + 静默 700ms；认不出提示符
//   静默 3s 兜底。快发另要求发送后见过新输出，防旧提示符尾巴
//   在 sudo 提示出现前放行下一行。
inline StartupDecision DecideStartupNextLine(long long wait_elapsed_ms,
                                             long long quiet_ms,
                                             bool saw_output_since_send,
                                             bool prompt_blocked,
                                             bool prompt_ready,
                                             long long blocked_elapsed_ms) {
  if (prompt_blocked) {
    if (blocked_elapsed_ms >= kStartupBlockedTimeoutMs) {
      return StartupDecision::Abandon;
    }
    return StartupDecision::Wait;
  }
  if (wait_elapsed_ms >= kStartupLineTimeoutMs) {
    return StartupDecision::Abandon;
  }
  if (prompt_ready && saw_output_since_send &&
      quiet_ms >= kStartupQuietMs) {
    return StartupDecision::Send;
  }
  if (quiet_ms >= kStartupFallbackQuietMs) {
    return StartupDecision::Send;
  }
  return StartupDecision::Wait;
}

// 有效认证方式：显式 auth_mode 优先；旧数据（空）按旧行为推断
// ——有私钥走 key、无私钥走 agent/自动，不改变老主机的登录路径。
inline std::string EffectiveAuthMode(const SshHost& h) {
  if (h.auth_mode == "password" || h.auth_mode == "key" ||
      h.auth_mode == "agent") {
    return h.auth_mode;
  }
  return h.identity_file.empty() ? "agent" : "key";
}

inline std::string ValidatePassword(const std::string& pw) {
  if (pw.empty()) return {};
  if (pw.size() > 512) return "密码过长（最多 512 字节）";  // i18n-exempt: pure-logic error, core has no i18n dep
  for (unsigned char c : pw) {
    if (c == '\r' || c == '\n' || c == '\0') {
      return "密码不能包含换行符";  // i18n-exempt: pure-logic error, core has no i18n dep
    }
  }
  return {};
}

// 整机校验（保存与连接前都跑）。返回首个错误。
inline std::string ValidateHost(const SshHost& h) {
  std::string err = ValidateDisplayText(h.name, "名称", 128, false);
  if (!err.empty()) return err;
  err = ValidateHostField(h.host);
  if (!err.empty()) return err;
  if (h.port < 1 || h.port > 65535) return "端口应在 1–65535 之间";
  err = ValidateUserField(h.user);
  if (!err.empty()) return err;
  if (!h.auth_mode.empty() && h.auth_mode != "password" &&
      h.auth_mode != "key" && h.auth_mode != "agent") {
    return "认证方式不正确";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  }
  err = ValidatePassword(h.password);
  if (!err.empty()) return err;
  err = ValidateIdentityFile(h.identity_file);
  if (!err.empty()) return err;
  if (h.auth_mode == "key" && h.identity_file.empty()) {
    return "私钥登录需要选择私钥文件";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  }
  err = ValidateJumpField(h.jump);
  if (!err.empty()) return err;
  err = ValidateForwardList(h.local_forwards);
  if (!err.empty()) return "本地转发：" + err;
  err = ValidateForwardList(h.remote_forwards);
  if (!err.empty()) return "远程转发：" + err;
  err = ValidateDynamicForwardList(h.dynamic_forwards);
  if (!err.empty()) return "动态转发：" + err;  // i18n-exempt: pure-logic error, core has no i18n dep
  err = ValidateDisplayText(h.group, "分组", 64, true);  // i18n-exempt: pure-logic error, core has no i18n dep
  if (!err.empty()) return err;
  err = ValidateDisplayText(h.tags, "标签", 256, true);  // i18n-exempt: pure-logic error, core has no i18n dep
  if (!err.empty()) return err;
  if (!h.keepalive.empty() && h.keepalive != "standard" &&
      h.keepalive != "weak" && h.keepalive != "off") {
    return "保活预设不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
  }
  err = ValidateRemotePath(h.upload_dir, true);
  if (!err.empty()) return "上传目录：" + err;
  err = ValidateDisplayText(h.note, "备注", 512, true);
  if (!err.empty()) return err;
  err = ValidateStartupCommands(h.startup_commands);
  if (!err.empty()) return err;
  return {};
}

// ---------------------------------------------------------------------------
// argv 构建。校验不通过返回空数组（调用方必须先 ValidateHost 并展示
// 错误；这里是第二道闸，绝不把未校验字段送进进程）。
// exe 参数为已解析的 ssh.exe / scp.exe 完整路径（UTF-8）。
// ---------------------------------------------------------------------------

inline std::string Destination(const SshHost& h) {
  // ssh 目标：IPv6 不加方括号（OpenSSH 口径）；scp 目标见 ScpTarget。
  return h.user.empty() ? h.host : h.user + "@" + h.host;
}

inline std::string SftpDestination(const SshHost& h) {
  // sftp 位置参数与 scp 同语法 [user@]host[:file]，IPv6 必须加方括号，
  // 否则 OpenSSH sftp 会把首个冒号前的十六进制段当主机、剩余当远端路径。
  const std::string host = IsIpv6Host(h.host) ? "[" + h.host + "]" : h.host;
  return h.user.empty() ? host : h.user + "@" + host;
}

inline std::string ScpTarget(const SshHost& h, const std::string& remote_path) {
  std::string host = IsIpv6Host(h.host) ? "[" + h.host + "]" : h.host;
  std::string out = h.user.empty() ? host : h.user + "@" + host;
  out += ":";
  out += remote_path;
  return out;
}

// 快速连接解析：[ssh://][user@]host[:port]，IPv6 用 [::1][:port]
// 或裸 ::1（无端口）。只解析不拼命令——结果填进 SshHost 走与保存
// 主机完全相同的 ValidateHost + argv 路径，注入面不新增。auth
// 默认 agent/自动（密码回退由 AppendCommonOptions 保证）。
inline bool ParseQuickConnect(const std::string& text, SshHost* out,
                              std::string* err) {
  auto fail = [&](const std::string& message) {
    if (err) *err = message;
    return false;
  };
  std::string s = text;
  const size_t b = s.find_first_not_of(" \t\r\n");
  const size_t e = s.find_last_not_of(" \t\r\n");
  if (b == std::string::npos) return fail("请输入要连接的地址");  // i18n-exempt: pure-logic error, core has no i18n dep
  s = s.substr(b, e - b + 1);
  if (s.size() > 512) return fail("地址过长");  // i18n-exempt: pure-logic error, core has no i18n dep
  if (HasControlOrSpace(s)) return fail("地址不能含空格");  // i18n-exempt: pure-logic error, core has no i18n dep
  if (s.rfind("ssh://", 0) == 0) {
    s = s.substr(6);
    if (!s.empty() && s.back() == '/') s.pop_back();
    if (s.find_first_of("/?#") != std::string::npos) {
      return fail("地址格式不正确（不要带路径）");  // i18n-exempt: pure-logic error, core has no i18n dep
    }
  }
  SshHost h;
  h.port = 22;
  h.auth_mode = "agent";
  std::string rest = s;
  const size_t at = rest.rfind('@');
  if (at != std::string::npos) {
    h.user = rest.substr(0, at);
    rest = rest.substr(at + 1);
    const std::string uerr = ValidateUserField(h.user);
    if (!uerr.empty() || h.user.empty()) {
      return fail(uerr.empty() ? "用户名不能为空" : uerr);  // i18n-exempt: pure-logic error, core has no i18n dep
    }
  }
  if (!rest.empty() && rest.front() == '[') {
    const size_t close = rest.find(']');
    if (close == std::string::npos) return fail("IPv6 地址缺少 ]");  // i18n-exempt: pure-logic error, core has no i18n dep
    h.host = rest.substr(1, close - 1);
    const std::string tail = rest.substr(close + 1);
    if (!tail.empty()) {
      if (tail.front() != ':' || !ParsePort(tail.substr(1), &h.port)) {
        return fail("端口不正确（应为 1–65535）");  // i18n-exempt: pure-logic error, core has no i18n dep
      }
    }
  } else {
    const size_t colons =
        static_cast<size_t>(std::count(rest.begin(), rest.end(), ':'));
    if (colons == 1) {
      const size_t colon = rest.find(':');
      h.host = rest.substr(0, colon);
      if (!ParsePort(rest.substr(colon + 1), &h.port)) {
        return fail("端口不正确（应为 1–65535）");  // i18n-exempt: pure-logic error, core has no i18n dep
      }
    } else {
      h.host = rest;  // 无端口主机名或裸 IPv6
    }
  }
  const std::string herr = ValidateHostField(h.host);
  if (!herr.empty()) return fail(herr);
  h.name = h.host;
  if (out) *out = h;
  return true;
}

// known_hosts 条目名校验：接受普通主机名/IP，以及 OpenSSH 非 22 端口的
// [host]:port 形式（含 IPv6，如 [2001:db8::1]:2200）。
inline std::string ValidateKnownHostName(const std::string& name) {
  if (name.empty()) return "主机地址不能为空";  // i18n-exempt: pure-logic error, core has no i18n dep
  if (name.front() == '[') {
    const size_t close = name.find(']');
    if (close == std::string::npos || close + 1 >= name.size() ||
        name[close + 1] != ':') {
      return "主机地址格式不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
    }
    const std::string inner = name.substr(1, close - 1);
    const std::string port = name.substr(close + 2);
    if (!ParsePort(port, nullptr)) return "端口不正确";  // i18n-exempt: pure-logic error, core has no i18n dep
    return ValidateHostField(inner);
  }
  return ValidateHostField(name);
}

// known_hosts 主机名提取（管理 UI 用）：逐行取首字段，逗号分隔的
// 别名展开，保留 [host]:port 原形以便 ssh-keygen -R 精确删除非 22
// 端口条目；哈希行（|1|…）与注释/标记行（@cert-authority 等）跳过。
// 去重保序，上限 500。
inline std::vector<std::string> ParseKnownHostsNames(
    const std::string& content) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= content.size() && out.size() < 500) {
    const size_t nl = content.find('\n', pos);
    std::string line = content.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (nl == std::string::npos) pos = content.size() + 1;
    else pos = nl + 1;
    const size_t sp = line.find_first_of(" \t\r");
    std::string field = sp == std::string::npos ? line : line.substr(0, sp);
    if (field.empty() || field.front() == '#' || field.front() == '@' ||
        field.rfind("|1|", 0) == 0) {
      continue;
    }
    size_t p = 0;
    while (p <= field.size()) {
      const size_t comma = field.find(',', p);
      std::string name = field.substr(
          p, comma == std::string::npos ? std::string::npos : comma - p);
      if (!name.empty() && ValidateKnownHostName(name).empty() &&
          std::find(out.begin(), out.end(), name) == out.end()) {
        out.push_back(name);
      }
      if (comma == std::string::npos) break;
      p = comma + 1;
    }
  }
  return out;
}

// ssh-keygen 参数（Ed25519 一键生成）：空口令（私钥靠 DPAPI 本地
// 存储 + E2E 同步保护，与托管私钥同口径；页面明示）。path/comment
// 校验后进 argv 数组，永不拼 shell。文件已存在时 ssh-keygen 会
// 交互询问覆盖——调用方必须先保证目标不存在。
inline std::vector<std::string> BuildKeygenArgs(
    const std::string& keygen_exe, const std::string& path,
    const std::string& comment) {
  if (keygen_exe.empty() || !ValidateIdentityFile(path).empty() ||
      path.empty()) {
    return {};
  }
  if (comment.size() > 128 || HasControlOrSpace(comment) ||
      (!comment.empty() && comment.front() == '-')) {
    return {};
  }
  std::vector<std::string> argv = {keygen_exe, "-t", "ed25519", "-f", path,
                                   "-N", ""};
  if (!comment.empty()) {
    argv.push_back("-C");
    argv.push_back(comment);
  }
  return argv;
}

namespace detail {
inline void AppendOption(std::vector<std::string>* argv,
                         const char* option) {
  argv->push_back("-o");
  argv->push_back(option);
}

inline void AppendCommonOptions(const SshHost& h, bool scp,
                                std::vector<std::string>* argv) {
  argv->push_back(scp ? "-P" : "-p");
  argv->push_back(std::to_string(h.port));
  // 交互终端口径（命令行优先于 ~/.ssh/config，首值生效）：
  // BatchMode 在配置里打开会直接禁掉密码/指纹提示，DeskTerm 是
  // 交互式 ConPTY，永远关掉；密码与 keyboard-interactive 显式
  // 打开，保证私钥被拒后能回退到密码提示（表单文案承诺的回退
  // 不能被用户配置悄悄关掉）。ChallengeResponseAuthentication
  // 是 KbdInteractiveAuthentication 的旧名（8.7 起改名、旧名保留
  // 为废弃别名）：系统自带旧版 OpenSSH 不认新名会直接报错退出，
  // 故用全版本都认的旧名。NumberOfPasswordPrompts 恢复默认 3，
  // 防配置写 1 时手误一次就断开。
  AppendOption(argv, "BatchMode=no");
  AppendOption(argv, "PasswordAuthentication=yes");
  AppendOption(argv, "ChallengeResponseAuthentication=yes");
  AppendOption(argv, "NumberOfPasswordPrompts=3");
  // ~/.ssh/config 叠加面钉死（B 档）：表单是唯一配置面，config
  // 里能执行本地命令 / 改道连接 / 劫持转发的项一律关掉，防
  // 一份被改过的 config 在用户点「连接」时悄悄执行命令或把
  // 会话改道到攻击者机器。以下均为 OpenSSH 7.6 以前就有的
  // 选项（Win10 1809 自带 7.7 起全认）；KnownHostsCommand
  // (8.5+)/SecurityKeyProvider(8.2+) 等新项旧版不认会直接
  // 报错退出，故不钉（见帮助手册明示）。代理/跳板只能填
  // 表单跳板（-J），config 的 ProxyCommand/ProxyJump 不生效。
  AppendOption(argv, "PermitLocalCommand=no");
  AppendOption(argv, "ForwardX11=no");
  AppendOption(argv, "ForwardX11Trusted=no");
  AppendOption(argv, "ControlMaster=no");
  // config 写 ClearAllForwardings=yes 会清掉表单 -L/-R/-D；
  // 钉 no 保表单转发（config 自带转发仍会叠加，属 B 档接受面，
  // 帮助手册已明示转发以表单为准、config 转发请勿混用）。
  AppendOption(argv, "ClearAllForwardings=no");
  AppendOption(argv, "CanonicalizeHostname=no");
  if (!scp) {
    // RemoteCommand 会在远端自动执行 config 指定的命令且
    // 吞掉交互 shell；scp/sftp 不支持该项，只对 ssh 钉。
    AppendOption(argv, "RemoteCommand=none");
  }
  if (h.jump.empty()) {
    AppendOption(argv, "ProxyCommand=none");
    AppendOption(argv, "ProxyJump=none");
  } else {
    // OpenSSH 解析命令行首值生效，且若先设 ProxyCommand=none 再传 -J 会直接
    // 报 "Cannot specify -J with ProxyCommand" 退出；且 scp/sftp 在 Win10 1809
    // 自带 OpenSSH 7.7 上不支持 -J。改用全版本通用的 -o ProxyJump=<jump>
    // 并置于 -o ProxyCommand=none 之前，既生效表单跳板又压制 ~/.ssh/config。
    argv->push_back("-o");
    argv->push_back("ProxyJump=" + h.jump);
    AppendOption(argv, "ProxyCommand=none");
  }
  const std::string auth_mode = EffectiveAuthMode(h);
  if (auth_mode == "password") {
    // 纯密码：不试任何私钥/agent/默认身份文件。否则加密私钥的
    // passphrase 提示会被当成服务器密码、失败的公钥尝试消耗
    // 服务端 MaxAuthTries，都表现为「密码正确却提示错误」。
    // identity_file 即使残留（旧数据/同步）也忽略。
    AppendOption(argv, "PubkeyAuthentication=no");
    AppendOption(argv, "IdentitiesOnly=yes");
    AppendOption(argv,
                 "PreferredAuthentications=keyboard-interactive,password");
  } else {
    // key/agent：config 的 PubkeyAuthentication no 不能悄悄
    // 关掉私钥登录（用户会以为私钥被拒）。
    AppendOption(argv, "PubkeyAuthentication=yes");
    if (auth_mode == "key" && !h.identity_file.empty()) {
      argv->push_back("-i");
      argv->push_back(h.identity_file);
      // 指定密钥时只用这把，避免 agent 里其它密钥先试错触发
      // 服务端限流（MaxAuthTries）。
      AppendOption(argv, "IdentitiesOnly=yes");
    }
    if (auth_mode == "key") {
      // 指定私钥时不连 config 指定的 IdentityAgent（可能是
      // 第三方 agent 套接字），只用表单这把钥 + 密码兜底。
      AppendOption(argv, "IdentityAgent=none");
      // 私钥优先、密码兜底的顺序写死，不受配置 Preferred 影响。
      // agent/自动模式不写 Preferred，尊重用户配置（含 GSSAPI
      // 等其它方法），只靠上面几项保证密码回退可用。
      AppendOption(
          argv,
          "PreferredAuthentications=publickey,keyboard-interactive,"
          "password");
    }
  }
  if (h.agent_forward) {
    // 使用 -o ForwardAgent=yes 替代 -A：ssh/scp/sftp 自 OpenSSH 7.7 起全兼容。
    AppendOption(argv, "ForwardAgent=yes");
  } else {
    // 用户明确关闭时 config 的 ForwardAgent yes 不得仍转发。
    AppendOption(argv, "ForwardAgent=no");
  }
  // 首次连接指纹确认不绕过（覆盖用户 ssh_config 里可能的弱化设置）。
  argv->push_back("-o");
  argv->push_back("StrictHostKeyChecking=ask");
  if (!scp) {
    // 死连接探测：断线后终端能及时给出重连提示而不是假死。
    // 保活三档预设（standard 历史默认 30×3；weak 弱网更勤探测、
    // 容忍更久；off 显式关，覆盖 config 里的 ServerAlive）。
    const std::string keepalive = EffectiveKeepalive(h);
    argv->push_back("-o");
    argv->push_back(keepalive == "off"    ? "ServerAliveInterval=0"
                    : keepalive == "weak" ? "ServerAliveInterval=15"
                                          : "ServerAliveInterval=30");
    argv->push_back("-o");
    argv->push_back(keepalive == "weak" ? "ServerAliveCountMax=6"
                                        : "ServerAliveCountMax=3");
    // 有转发规则时转发建不起来（本地端口被占等）必须显式失败，
    // 不能连上后用户以为隧道通了实际没通（市面对标口径）。
    if (!h.local_forwards.empty() || !h.remote_forwards.empty() ||
        !h.dynamic_forwards.empty()) {
      AppendOption(argv, "ExitOnForwardFailure=yes");
    }
  }
}
}  // namespace detail

inline std::vector<std::string> BuildSshArgs(const std::string& ssh_exe,
                                             const SshHost& h) {
  if (!ValidateHost(h).empty()) return {};
  std::vector<std::string> argv;
  argv.push_back(ssh_exe);
  detail::AppendCommonOptions(h, false, &argv);
  for (const std::string& f : SplitForwards(h.local_forwards)) {
    argv.push_back("-L");
    argv.push_back(f);
  }
  for (const std::string& f : SplitForwards(h.remote_forwards)) {
    argv.push_back("-R");
    argv.push_back(f);
  }
  for (const std::string& f : SplitForwards(h.dynamic_forwards)) {
    argv.push_back("-D");
    argv.push_back(f);
  }
  argv.push_back("--");
  argv.push_back(Destination(h));
  return argv;
}

// 上传：local_files 为本机绝对路径（文件选择器给出）；remote_dir 空 =
// 远端 home（"."）。-r 兼容误选文件夹的后续扩展，文件无影响。
inline std::vector<std::string> BuildScpUploadArgs(
    const std::string& scp_exe, const SshHost& h,
    const std::vector<std::string>& local_files,
    const std::string& remote_dir) {
  if (!ValidateHost(h).empty() || local_files.empty()) return {};
  if (!ValidateRemotePath(remote_dir, true).empty()) return {};
  for (const std::string& f : local_files) {
    if (f.empty() || f.front() == '-') return {};
    for (unsigned char c : f) {
      if (c < 0x20 || c == 0x7F) return {};
    }
  }
  std::vector<std::string> argv;
  argv.push_back(scp_exe);
  argv.push_back("-r");
  detail::AppendCommonOptions(h, true, &argv);
  argv.push_back("--");
  for (const std::string& f : local_files) argv.push_back(f);
  argv.push_back(ScpTarget(h, remote_dir.empty() ? "." : remote_dir));
  return argv;
}

// 下载：remote_path 为远端文件/目录路径；local_dir 为本机目录
// （绝对路径）。同名文件 scp 直接覆盖——调用方先提示用户。
inline std::vector<std::string> BuildScpDownloadArgs(
    const std::string& scp_exe, const SshHost& h,
    const std::string& remote_path, const std::string& local_dir) {
  if (!ValidateHost(h).empty()) return {};
  if (!ValidateRemotePath(remote_path, false).empty()) return {};
  if (local_dir.empty() || local_dir.front() == '-') return {};
  std::vector<std::string> argv;
  argv.push_back(scp_exe);
  argv.push_back("-r");
  detail::AppendCommonOptions(h, true, &argv);
  argv.push_back("--");
  argv.push_back(ScpTarget(h, remote_path));
  argv.push_back(local_dir);
  return argv;
}


// ---------------------------------------------------------------------------
// SFTP 文件面板（系统 sftp.exe 常驻进程 + stdin 命令管道）。
// 认证口径与 ssh 会话一致（AppendCommonOptions scp 口径：-P 端口、
// 密码/key/agent 同规则）；密码经 SSH_ASKPASS 弹窗输入、不存储。
// 命令分帧：每组命令后追加 `version`，其输出行
// "SFTP protocol version N" 作完成标记（管道模式无 sftp> 提示符）。
// ---------------------------------------------------------------------------

inline std::vector<std::string> BuildSftpArgs(const std::string& sftp_exe,
                                              const SshHost& h) {
  if (!ValidateHost(h).empty()) return {};
  std::vector<std::string> argv;
  argv.push_back(sftp_exe);
  detail::AppendCommonOptions(h, true, &argv);
  // 连接超时：面板操作不能无限挂起等网络（密码输入时间不计入
  // ConnectTimeout，它只约束 TCP/握手阶段）。
  detail::AppendOption(&argv, "ConnectTimeout=15");
  // 常驻连接保活：面板开着闲置时 NAT/防火墙可能静默掐断，
  // ServerAlive 探测让死连接及时退出（下个任务自动重连），
  // 而不是下次列目录挂到操作超时。scp 一次性传输不加。
  detail::AppendOption(&argv, "ServerAliveInterval=30");
  detail::AppendOption(&argv, "ServerAliveCountMax=3");
  argv.push_back("--");
  argv.push_back(SftpDestination(h));
  return argv;
}

// SFTP 路径校验：协议层字面传递，空格/$/引号都合法（靠 SftpQuote
// 转义）；只拒绝控制字符（会破坏 stdin 命令分行）与超长。
inline std::string ValidateSftpPath(const std::string& path,
                                    bool allow_empty) {
  if (path.empty()) return allow_empty ? std::string{} : "路径不能为空";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  if (path.size() > 4096) return "路径过长";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  for (unsigned char c : path) {
    if (c < 0x20 || c == 0x7F) return "路径含有不允许的字符";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  }
  return {};
}

// 单个文件名（新建/重命名）：不含分隔符、不是 . / ..。
inline std::string ValidateRemoteName(const std::string& name) {
  if (name.empty()) return "名称不能为空";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  if (name == "." || name == "..") return "名称不合法";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  if (name.size() > 255) return "名称过长";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
  for (unsigned char c : name) {
    if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') {
      return "名称含有不允许的字符";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
    }
  }
  return {};
}

// sftp 命令参数引号：双引号包裹，内部 \ 与 " 反斜杠转义
// （OpenSSH sftp 的 makeargv 口径）；兜底剔除控制字符防换行注入。
inline std::string SftpQuote(const std::string& path) {
  std::string out = "\"";
  for (unsigned char uc : path) {
    if (uc < 0x20 || uc == 0x7F) continue;
    const char c = static_cast<char>(uc);
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  out += '"';
  return out;
}

inline std::string RemoteJoin(const std::string& dir,
                              const std::string& name) {
  if (dir.empty() || dir == ".") return name;
  if (dir.back() == '/') return dir + name;
  return dir + "/" + name;
}

inline std::string RemoteParent(const std::string& path) {
  std::string p = path;
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  const size_t slash = p.rfind('/');
  if (slash == std::string::npos) return ".";
  if (slash == 0) return "/";
  return p.substr(0, slash);
}

inline std::string RemoteBaseName(const std::string& path) {
  std::string p = path;
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  const size_t slash = p.rfind('/');
  return slash == std::string::npos ? p : p.substr(slash + 1);
}

// 词法归一：折叠 // 与 . ，解析 ..（不越过根）；相对路径保留相对。
inline std::string NormalizeRemotePath(const std::string& path) {
  if (path.empty()) return ".";
  const bool absolute = path.front() == '/';
  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos <= path.size()) {
    const size_t slash = path.find('/', pos);
    const std::string seg = path.substr(
        pos, slash == std::string::npos ? std::string::npos : slash - pos);
    if (!seg.empty() && seg != ".") {
      if (seg == "..") {
        if (!parts.empty() && parts.back() != "..") {
          parts.pop_back();
        } else if (!absolute) {
          parts.push_back(seg);
        }
      } else {
        parts.push_back(seg);
      }
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  std::string out = absolute ? "/" : "";
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += "/";
    out += parts[i];
  }
  if (out.empty()) return ".";
  return out;
}

struct RemoteEntry {
  std::string name;
  bool is_dir = false;
  bool is_link = false;
  std::string link_target;
  long long size = 0;
  std::string mtime;  // 原样保留 ls 的 "Jan  2  2024" / "Jan  2 03:04"
  std::string perms;
};

// 解析 `ls -la` 一行（OpenSSH sftp 长格式，兼容标准英文月份、ISO 日期、
// 含空格 user/group 如 Windows OpenSSH / AD 域、设备文件及文件名开头空格）：
// -rw-r--r--    1 user group     1234 Jan  2  2024 name with spaces
// -rw-r--r--    1 user group     1234 2024-01-02 03:04  leading space.txt
// lrwxrwxrwx    1 user group       11 Jan  2 03:04 link -> target
// 返回 false = 非条目行（total/空/提示等）。
inline bool ParseSftpLsLine(const std::string& line, RemoteEntry* out) {
  struct Tok {
    size_t start = 0;
    size_t end = 0;
    std::string text;
  };
  auto is_digits = [](const std::string& s) -> bool {
    if (s.empty()) return false;
    for (char c : s) {
      if (c < '0' || c > '9') return false;
    }
    return true;
  };
  auto is_time_or_year = [&](const std::string& s) -> bool {
    if (s.size() == 4 && is_digits(s)) return true;  // YYYY
    if (s.size() == 5 && s[2] == ':' && is_digits(s.substr(0, 2)) &&
        is_digits(s.substr(3, 2))) {
      return true;  // HH:MM
    }
    if (s.size() == 8 && s[2] == ':' && s[5] == ':' &&
        is_digits(s.substr(0, 2)) && is_digits(s.substr(3, 2)) &&
        is_digits(s.substr(6, 2))) {
      return true;  // HH:MM:SS
    }
    return false;
  };
  auto is_iso_date = [&](const std::string& s) -> bool {
    return s.size() == 10 && s[4] == '-' && s[7] == '-' &&
           is_digits(s.substr(0, 4)) && is_digits(s.substr(5, 2)) &&
           is_digits(s.substr(8, 2));
  };
  auto is_month_tok = [](const std::string& s) -> bool {
    if (s.size() == 3) {
      static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
      for (const char* m : kMonths) {
        if (s == m) return true;
      }
    }
    // 中文 locale 月份如 "1月".."12月"
    if (s.size() >= 4 && s.size() <= 5 &&
        s.compare(s.size() - 3, 3, "\xE6\x9C\x88") == 0) {
      for (size_t i = 0; i + 3 < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
      }
      return true;
    }
    return false;
  };

  std::vector<Tok> toks;
  size_t pos = 0;
  // 最多切前 16 个 token 即可定位 perms + size + date（覆盖含空格 user/group）。
  while (toks.size() < 16) {
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    if (pos >= line.size()) break;
    const size_t start = pos;
    while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') ++pos;
    toks.push_back(Tok{start, pos, line.substr(start, pos - start)});
  }
  if (toks.size() < 7) return false;
  const std::string& perms = toks[0].text;
  if (perms.size() < 10) return false;
  const char kind = perms[0];
  if (kind != '-' && kind != 'd' && kind != 'l' && kind != 'b' &&
      kind != 'c' && kind != 'p' && kind != 's') {
    return false;
  }

  // 在 token[3..] 中查找日期锚点：优先识别 ISO "YYYY-MM-DD HH:MM" 或标准 "Mon DD HH:MM/YYYY"。
  size_t date_idx = std::string::npos;
  size_t date_toks = 0;
  long long parsed_size = 0;
  auto parse_size_before = [&](size_t di, long long* sz_out) -> bool {
    if (di < 2) return false;
    if (is_digits(toks[di - 1].text)) {
      try {
        *sz_out = std::stoll(toks[di - 1].text);
      } catch (...) {
        *sz_out = 0;
      }
      return true;
    }
    // 块/字符设备文件：major, minor
    if ((kind == 'b' || kind == 'c') && di >= 3 &&
        !toks[di - 2].text.empty() && toks[di - 2].text.back() == ',' &&
        is_digits(toks[di - 2].text.substr(0, toks[di - 2].text.size() - 1)) &&
        is_digits(toks[di - 1].text)) {
      *sz_out = 0;
      return true;
    }
    return false;
  };
  for (size_t i = 3; i + 1 < toks.size(); ++i) {
    if (is_iso_date(toks[i].text) && is_time_or_year(toks[i + 1].text) &&
        parse_size_before(i, &parsed_size)) {
      date_idx = i;
      date_toks = 2;
      break;
    }
    if (i + 2 < toks.size() && is_month_tok(toks[i].text) &&
        is_digits(toks[i + 1].text) && is_time_or_year(toks[i + 2].text) &&
        parse_size_before(i, &parsed_size)) {
      date_idx = i;
      date_toks = 3;
      break;
    }
  }
  // 兜底：保留传统固定 8 字段格式（兼容未知月份简写）
  if (date_idx == std::string::npos) {
    if (toks.size() < 9 || !is_digits(toks[4].text)) return false;
    date_idx = 5;
    date_toks = 3;
    try {
      parsed_size = std::stoll(toks[4].text);
    } catch (...) {
      parsed_size = 0;
    }
  }
  const size_t last_date_tok = date_idx + date_toks - 1;
  // 日期末尾后仅消费 1 个分隔空格，完整保留文件名自身的前导空格。
  size_t name_pos = toks[last_date_tok].end;
  if (name_pos >= line.size() ||
      (line[name_pos] != ' ' && line[name_pos] != '\t')) {
    return false;
  }
  ++name_pos;
  if (name_pos >= line.size()) return false;

  RemoteEntry e;
  e.perms = perms;
  e.is_dir = kind == 'd';
  e.is_link = kind == 'l';
  e.size = parsed_size;
  e.mtime = toks[date_idx].text;
  for (size_t k = 1; k < date_toks; ++k) {
    e.mtime += " " + toks[date_idx + k].text;
  }
  std::string name = line.substr(name_pos);
  if (e.is_link) {
    const size_t arrow = name.find(" -> ");
    if (arrow != std::string::npos) {
      e.link_target = name.substr(arrow + 4);
      name = name.substr(0, arrow);
    }
  }
  e.name = name;
  if (e.name == "." || e.name == "..") return false;
  *out = e;
  return true;
}

// `pwd` 输出行："Remote working directory: /home/user"
inline bool ParseSftpPwdLine(const std::string& line, std::string* out) {
  const std::string prefix = "Remote working directory: ";
  if (line.rfind(prefix, 0) != 0) return false;
  *out = line.substr(prefix.size());
  return !out->empty();
}

// 版本标记锚定全行形态 "SFTP protocol version <数字>"：远端
// 文件名/横幅伪造同前缀行（如 ls 输出里名为
// "SFTP protocol version x" 的文件）不能提前截断命令分帧。
inline bool IsSftpVersionMarker(const std::string& line) {
  const std::string prefix = "SFTP protocol version ";
  if (line.rfind(prefix, 0) != 0 || line.size() == prefix.size()) {
    return false;
  }
  for (size_t i = prefix.size(); i < line.size(); ++i) {
    if (line[i] < '0' || line[i] > '9') return false;
  }
  return true;
}

// 批命令构建（每组末尾由调用方追加 "version" 标记行）。
// 失败容忍：cd 失败时 sftp 交互模式不退出，ls 仍在旧目录执行——
// 调用方必须比对 pwd 结果与目标目录，不一致即报错（防在错误目录
// 删/传文件）。故 List 固定 cd+pwd+ls 三连。
inline std::vector<std::string> SftpListCommands(const std::string& dir) {
  std::vector<std::string> cmds;
  if (!dir.empty()) cmds.push_back("cd " + SftpQuote(dir));
  cmds.push_back("pwd");
  cmds.push_back("ls -la");
  return cmds;
}
inline std::vector<std::string> SftpMkdirCommands(const std::string& path) {
  return {"mkdir " + SftpQuote(path)};
}
inline std::vector<std::string> SftpRenameCommands(const std::string& from,
                                                   const std::string& to) {
  return {"rename " + SftpQuote(from) + " " + SftpQuote(to)};
}
inline std::vector<std::string> SftpRemoveCommands(const std::string& path,
                                                   bool is_dir) {
  // 目录仅 rmdir（空目录）；递归删除不提供，防误删整棵树。
  return {(is_dir ? "rmdir " : "rm ") + SftpQuote(path)};
}
// 上传：resume=true 用 reput 断点续传（远端已有部分文件时）；
// 加 -- 防止以 '-' 开头的路径被 OpenSSH sftp getopt 当成选项解析。
inline std::vector<std::string> SftpUploadCommands(
    const std::string& local_path, const std::string& remote_path,
    bool resume) {
  return {std::string(resume ? "reput -- " : "put -- ") +
          SftpQuote(local_path) + " " + SftpQuote(remote_path)};
}
// 下载到本机 .part 临时名，成功后调用方改名；resume 用 reget。
inline std::vector<std::string> SftpDownloadCommands(
    const std::string& remote_path, const std::string& local_part_path,
    bool resume) {
  return {std::string(resume ? "reget -- " : "get -- ") +
          SftpQuote(remote_path) + " " + SftpQuote(local_part_path)};
}

// 常驻连接刷缓冲：Windows OpenSSH sftp.exe 在重定向管道下 stdout
// 为 UCRT 全缓冲（约 4KB），小目录输出与 version 标记会卡在缓冲
// 里不 flush——旧做法每批追加 quit 靠退出刷缓冲，代价是每次列
// 目录都新起进程重做 TCP+密钥交换+认证（跳板机翻倍），目录
// 加载慢的主因。改法：每批命令后跟 1 行真标记 version，再跟
// 一串填充 version（本地命令、无网络往返），填充输出把缓冲
// 顶满强制 flush，真标记随之到达，进程常驻、认证只做一次。
// 512 行 × 24B ≈ 12KB 输出，覆盖 4KB 缓冲三倍余量；仍未到达
// 时调用方按 SftpFlushEscalation 追加填充（stdin 保持打开）。
inline constexpr int kSftpFlushFillerVersions = 512;
inline constexpr int kSftpFlushMaxFillerVersions = 8192;

inline std::string SftpVersionFiller(int count) {
  std::string out;
  out.reserve(static_cast<size_t>(count) * 8);
  for (int i = 0; i < count; ++i) out += "version\n";
  return out;
}

// 一批命令的完整 stdin 载荷：命令 + 真标记 + 填充。
inline std::string BuildSftpBatchPayload(
    const std::vector<std::string>& commands) {
  std::string payload;
  for (const std::string& c : commands) payload += c + "\n";
  payload += "version\n";
  payload += SftpVersionFiller(kSftpFlushFillerVersions);
  return payload;
}

// version 标记计数分帧：真标记与填充标记同形，靠累计计数区分。
// 每批真标记是「本批之前已发送总数 + 1」号标记；填充标记随后
// 陆续到达只计数不入队，下一批目标在其后继续累加，迟到的
// 填充不会串话到下一批的命令输出（命令输出恒在真标记之前
// 到达，同一 stdout 流保序）。
struct SftpMarkerTracker {
  long long sent = 0;      // 已发送 version 行总数（真+填充）
  long long received = 0;  // 已收到标记行总数
  // 开始一批：返回真标记序号（received 达到它即本批完成），
  // 并把真标记与首轮填充计入 sent。
  long long BeginBatch() {
    const long long target = sent + 1;
    sent += 1 + kSftpFlushFillerVersions;
    return target;
  }
  // 追加一轮填充（缓冲比预期大时），返回要写的 version 行数；
  // 受本批上限与全局在途未确认水位双重约束，避免连续慢操作叠满
  // 64KB 管道或出现 sent 虚增。
  int EscalateFiller(int already_filled,
                     int max_filler = kSftpFlushMaxFillerVersions,
                     long long max_in_flight = 0) {
    const int cap = std::min(kSftpFlushMaxFillerVersions, max_filler);
    if (already_filled >= cap) return 0;
    const long long in_flight = sent - received;
    if (max_in_flight > 0 && in_flight >= max_in_flight) return 0;
    int add = std::min(kSftpFlushFillerVersions, cap - already_filled);
    if (max_in_flight > 0) {
      add = static_cast<int>(
          std::min<long long>(add, max_in_flight - in_flight));
    }
    if (add <= 0) return 0;
    sent += add;
    return add;
  }
  bool BatchDone(long long target) const { return received >= target; }
};

// 远端目录列表缓存：进子目录后返回上级/重复进入同一目录直接
// 命中，不再走网络。键 = host_id + 连接指纹 + 归一目录（主机
// 改址后指纹变，旧缓存不可达）；TTL 内有效，刷新按钮强制绕过，
// 变更类操作（新建/改名/删除/上传/下载完成）失效相关目录。
// 时间由调用方注入（毫秒），纯逻辑可测。
struct SftpDirCacheEntry {
  std::string cwd;
  std::vector<RemoteEntry> entries;
  bool truncated = false;
  long long stored_ms = 0;
};

class SftpDirCache {
 public:
  static constexpr long long kTtlMs = 30000;
  static constexpr size_t kMaxDirs = 64;

  static std::string Key(const std::string& host_id,
                         const std::string& fingerprint,
                         const std::string& dir) {
    return host_id + "\n" + fingerprint + "\n" + NormalizeRemotePath(dir);
  }

  // 命中且未过期返回 true 并拷出条目；过期条目顺手清掉。
  bool Get(const std::string& key, long long now_ms,
           SftpDirCacheEntry* out) {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
      if (it->first != key) continue;
      if (now_ms - it->second.stored_ms > kTtlMs) {
        items_.erase(it);
        return false;
      }
      *out = it->second;
      // LRU：命中挪到尾部。
      auto item = std::move(*it);
      items_.erase(it);
      items_.push_back(std::move(item));
      return true;
    }
    return false;
  }

  void Put(std::string key, SftpDirCacheEntry entry) {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
      if (it->first == key) {
        items_.erase(it);
        break;
      }
    }
    items_.emplace_back(std::move(key), std::move(entry));
    while (items_.size() > kMaxDirs) items_.erase(items_.begin());
  }

  // 失效某主机某目录及其全部子目录缓存（改名/删除目录后，
  // 子目录路径整体失效）；dir 为空 = 该主机全部失效。
  void Invalidate(const std::string& host_id,
                  const std::string& fingerprint,
                  const std::string& dir) {
    const std::string host_prefix = host_id + "\n" + fingerprint + "\n";
    const std::string dir_norm = NormalizeRemotePath(dir);
    items_.erase(
        std::remove_if(items_.begin(), items_.end(),
                       [&](const Item& item) {
                         if (item.first.rfind(host_prefix, 0) != 0) {
                           return false;
                         }
                         if (dir.empty()) return true;
                         const std::string cached_dir =
                             item.first.substr(host_prefix.size());
                         const std::string subtree =
                             dir_norm == "/" ? "/" : dir_norm + "/";
                         return cached_dir == dir_norm ||
                                cached_dir.rfind(subtree, 0) == 0;
                       }),
        items_.end());
  }

  size_t Size() const { return items_.size(); }

 private:
  using Item = std::pair<std::string, SftpDirCacheEntry>;
  std::vector<Item> items_;  // 头部最旧（LRU 淘汰）
};

// ---------------------------------------------------------------------------
// 本机落盘文件名净化（SFTP 下载）：远端文件名不可信，只取单段并
// 替换 Windows 非法字符 \ / : * ? " < > | 与控制字符为 _，去掉
// 尾点/尾空格（Windows 会静默剥掉，覆盖确认与实际落盘会不一致），
// 保留设备名（CON/PRN/AUX/NUL/COM1-9/LPT1-9，含带扩展名形态）
// 前缀 _ 防写设备/ADS（冒号已替换）。结果恒为单段安全名；调用方
// 仍须 canonicalize 校验最终路径在目标目录内（纵深防御）。
// ---------------------------------------------------------------------------
inline std::string SanitizeLocalFileName(const std::string& remote_name) {
  size_t slash = remote_name.find_last_of("/\\");
  std::string base = slash == std::string::npos
                         ? remote_name
                         : remote_name.substr(slash + 1);
  std::string clean;
  for (unsigned char c : base) {
    if (c < 0x20 || c == 0x7F || c == '\\' || c == '/' || c == ':' ||
        c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
        c == '|') {
      clean += '_';
    } else {
      clean += static_cast<char>(c);
    }
  }
  while (!clean.empty() &&
         (clean.back() == '.' || clean.back() == ' ')) {
    clean.pop_back();
  }
  while (!clean.empty() && clean.front() == ' ') clean.erase(clean.begin());
  if (clean.empty() || clean == "." || clean == "..") clean = "download";
  // 保留设备名：主干（首个点之前）大小写不敏感命中即前缀 _。
  const std::string stem =
      LowerAscii(clean.substr(0, clean.find('.')));
  static const char* kReserved[] = {"con", "prn", "aux", "nul",
                                    "com1", "com2", "com3", "com4",
                                    "com5", "com6", "com7", "com8",
                                    "com9", "lpt1", "lpt2", "lpt3",
                                    "lpt4", "lpt5", "lpt6", "lpt7",
                                    "lpt8", "lpt9"};
  for (const char* r : kReserved) {
    if (stem == r) {
      clean = "_" + clean;
      break;
    }
  }
  // 长度封顶按 UTF-16 单元计（NTFS 单段 255 个 UTF-16 单元，
  // .part/.meta 后缀还要占位，故封顶 240）：按字节封顶会让
  // 多字节名被过度截断、或星平面字符（UTF-16 占 2 单元）
  // 实际超限落盘失败。保留扩展名、不切断 UTF-8 码点。
  auto utf16_units = [](const std::string& s) {
    size_t units = 0;
    for (size_t i = 0; i < s.size();) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      const size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
      units += len == 4 ? 2 : 1;
      i += std::min(len, s.size() - i);
    }
    return units;
  };
  if (utf16_units(clean) > 240) {
    const size_t dot = clean.rfind('.');
    const std::string ext =
        (dot != std::string::npos && clean.size() - dot <= 16)
            ? clean.substr(dot)
            : std::string();
    const size_t budget = 240 - utf16_units(ext);
    std::string trimmed_stem;
    size_t units = 0;
    for (size_t i = 0; i < clean.size();) {
      const unsigned char c = static_cast<unsigned char>(clean[i]);
      const size_t len = std::min<size_t>(
          c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4,
          clean.size() - i);
      const size_t u = len == 4 ? 2 : 1;
      if (units + u > budget) break;
      trimmed_stem.append(clean, i, len);
      units += u;
      i += len;
    }
    clean = trimmed_stem + ext;
    while (!clean.empty() &&
           (clean.back() == '.' || clean.back() == ' ')) {
      clean.pop_back();
    }
    if (clean.empty()) clean = "download";
  }
  return clean;
}

// SSH_ASKPASS 自动填充密码提示判定（纯逻辑，供 deskterm_main 与单测共用）：
// 1. 绝不自动回答主机指纹确认、私钥 passphrase、2FA/OTP/验证码等提示；
// 2. 兼容 OpenSSH 传统 "user@host's password:" 与 PAM keyboard-interactive
//    "(user@host) Password:"，以及含 '@' 的邮箱/堡垒机用户名（如
//    "alice@corp.com@10.0.0.5's password:"）与 IPv6 "[::1]"；
// 3. 若配置了跳板机（has_jump=true），拒绝不含目标主机名的泛化 "Password:"，
//    防跳板机误消费目标机密码。
inline bool IsAskpassPasswordPrompt(const std::string& prompt,
                                    const std::string& context,
                                    bool has_jump) {
  std::string low = prompt;
  for (char& c : low) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (low.find("yes/no") != std::string::npos ||
      low.find("fingerprint") != std::string::npos ||
      low.find("continue connecting") != std::string::npos ||
      low.find("passphrase") != std::string::npos ||
      low.find("one-time") != std::string::npos ||
      low.find("one time") != std::string::npos ||
      low.find("otp") != std::string::npos ||
      low.find("verification") != std::string::npos ||
      low.find("2fa") != std::string::npos ||
      low.find("mfa") != std::string::npos) {
    return false;
  }
  const size_t pw_pos = low.find("password");
  if (pw_pos == std::string::npos) return false;
  if (!context.empty()) {
    std::string target = context;
    const size_t at = target.rfind('@');
    if (at != std::string::npos) target = target.substr(at + 1);
    if (!target.empty() && target.front() == '[') {
      const size_t close = target.find(']');
      if (close != std::string::npos) target = target.substr(1, close - 1);
    } else {
      const size_t colon = target.rfind(':');
      if (colon != std::string::npos) {
        const std::string maybe_port = target.substr(colon + 1);
        bool digits = !maybe_port.empty();
        for (char ch : maybe_port) {
          if (ch < '0' || ch > '9') { digits = false; break; }
        }
        if (digits &&
            (target.find(':') == colon || maybe_port.size() <= 5)) {
          target = target.substr(0, colon);
        }
      }
    }
    for (char& c : target) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    // 在 "password" 之前的区段找最后一个 '@'（兼容邮箱用户名 a@b@host）。
    const size_t prompt_at =
        pw_pos > 0 ? low.rfind('@', pw_pos - 1) : std::string::npos;
    if (prompt_at == std::string::npos) {
      if (has_jump) return false;
      return true;
    }
    if (!target.empty()) {
      auto is_boundary = [](char ch) {
        return ch == '\'' || ch == ')' || ch == ':' || ch == ' ' ||
               ch == '\t' || ch == '\r' || ch == '\n';
      };
      auto match_at = [&](const std::string& needle) {
        const size_t pos = prompt_at + 1;
        if (low.size() < pos + needle.size()) return false;
        if (low.compare(pos, needle.size(), needle) != 0) return false;
        const size_t end = pos + needle.size();
        return end == low.size() || is_boundary(low[end]);
      };
      if (!match_at(target) && !match_at("[" + target + "]")) {
        return false;
      }
    }
  }
  return true;
}

// 连接指纹：SFTP 连接复用/重连快照新鲜度判定。任一关键字段变化
// （地址/端口/用户/认证/密码摘要/私钥/跳板）指纹即变，旧连接不得复用。
inline std::string HostConnectionFingerprint(const SshHost& h) {
  uint64_t pw_hash = 14695981039346656037ULL;
  for (unsigned char c : h.password) {
    pw_hash ^= c;
    pw_hash *= 1099511628211ULL;
  }
  return h.host + "\n" + std::to_string(h.port) + "\n" + h.user + "\n" +
         EffectiveAuthMode(h) + "\n" +
         (h.password.empty() ? "0" : std::to_string(pw_hash)) + "\n" +
         h.identity_file + "\n" + h.jump;
}

// 私钥内容头校验（采集上云前）：只认常见私钥 PEM/OpenSSH 头，
// 防 identity_file 误指普通文件被当私钥加密上云/托管覆盖。
inline bool LooksLikePrivateKey(const std::string& content) {
  static const char* kHeaders[] = {
      "-----BEGIN OPENSSH PRIVATE KEY-----",
      "-----BEGIN RSA PRIVATE KEY-----",
      "-----BEGIN EC PRIVATE KEY-----",
      "-----BEGIN DSA PRIVATE KEY-----",
      "-----BEGIN PRIVATE KEY-----",
      "-----BEGIN ENCRYPTED PRIVATE KEY-----",
      "PuTTY-User-Key-File-",
  };
  // 允许文件头有少量空白/BOM，不全文件搜索（正文里出现不算）。
  size_t pos = 0;
  if (content.size() >= 3 &&
      static_cast<unsigned char>(content[0]) == 0xEF &&
      static_cast<unsigned char>(content[1]) == 0xBB &&
      static_cast<unsigned char>(content[2]) == 0xBF) {
    pos = 3;
  }
  while (pos < content.size() &&
         (content[pos] == ' ' || content[pos] == '\t' ||
          content[pos] == '\r' || content[pos] == '\n')) {
    ++pos;
  }
  for (const char* header : kHeaders) {
    const size_t len = std::string(header).size();
    if (content.compare(pos, len, header) == 0) return true;
  }
  return false;
}

// 续传元数据标记：记录部分文件对应的远端路径/大小/mtime 文本，
// 续传前逐项比对，对不上不得 reput/reget 拼混合文件（走整文件
// 覆盖确认后 put/get）。序列化为单行 key=value（路径转义换行）。
struct ResumeMeta {
  std::string remote_path;
  long long total_size = 0;
  std::string remote_mtime;  // ls 文本原样（可空=未知）
};
inline std::string SerializeResumeMeta(const ResumeMeta& m) {
  std::string path;
  for (char c : m.remote_path) {
    if (c == '\\') path += "\\\\";
    else if (c == '\n') path += "\\n";
    else if (c == '\r') path += "\\r";
    else path += c;
  }
  return "v1\n" + path + "\n" + std::to_string(m.total_size) + "\n" +
         m.remote_mtime + "\n";
}
inline bool ParseResumeMeta(const std::string& text, ResumeMeta* out) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= text.size() && lines.size() < 5) {
    const size_t nl = text.find('\n', pos);
    lines.push_back(text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos));
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (lines.size() < 4 || lines[0] != "v1") return false;
  ResumeMeta m;
  for (size_t i = 0; i < lines[1].size(); ++i) {
    if (lines[1][i] == '\\' && i + 1 < lines[1].size()) {
      const char n = lines[1][++i];
      m.remote_path += n == 'n' ? '\n' : n == 'r' ? '\r' : n;
    } else {
      m.remote_path += lines[1][i];
    }
  }
  try {
    size_t used = 0;
    m.total_size = std::stoll(lines[2], &used);
    if (used != lines[2].size() || m.total_size < 0) return false;
  } catch (...) {
    return false;
  }
  m.remote_mtime = lines[3];
  if (!m.remote_mtime.empty() && m.remote_mtime.back() == '\r') {
    m.remote_mtime.pop_back();
  }
  if (out) *out = m;
  return true;
}
// 续传判定：部分大小须在 (0,total) 内且元数据与当前目标一致；
// total/mtime 未知（0/空，链接等）时不续传——大小未知拼文件
// 无法校验，整文件重下更安全。
inline bool ResumeMetaMatches(const ResumeMeta& m,
                              const std::string& remote_path,
                              long long total_size,
                              const std::string& remote_mtime,
                              long long part_size) {
  if (total_size <= 0 || part_size <= 0 || part_size >= total_size) {
    return false;
  }
  if (m.remote_path != remote_path || m.total_size != total_size) {
    return false;
  }
  if (!m.remote_mtime.empty() && !remote_mtime.empty() &&
      m.remote_mtime != remote_mtime) {
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// CreateProcess 命令行引号（Windows 标准算法，宽窄通用）。
// ---------------------------------------------------------------------------
template <typename CharT>
std::basic_string<CharT> QuoteWin32Arg(const std::basic_string<CharT>& arg) {
  bool needs = arg.empty();
  for (CharT c : arg) {
    if (c == static_cast<CharT>(' ') || c == static_cast<CharT>('\t') ||
        c == static_cast<CharT>('"')) {
      needs = true;
      break;
    }
  }
  if (!needs) return arg;
  std::basic_string<CharT> out;
  out.push_back(static_cast<CharT>('"'));
  size_t backslashes = 0;
  for (CharT c : arg) {
    if (c == static_cast<CharT>('\\')) {
      ++backslashes;
    } else if (c == static_cast<CharT>('"')) {
      out.append(backslashes * 2 + 1, static_cast<CharT>('\\'));
      out.push_back(static_cast<CharT>('"'));
      backslashes = 0;
    } else {
      out.append(backslashes, static_cast<CharT>('\\'));
      backslashes = 0;
      out.push_back(c);
    }
  }
  out.append(backslashes * 2, static_cast<CharT>('\\'));
  out.push_back(static_cast<CharT>('"'));
  return out;
}

template <typename CharT>
std::basic_string<CharT> JoinWin32CommandLine(
    const std::vector<std::basic_string<CharT>>& argv) {
  std::basic_string<CharT> out;
  for (size_t i = 0; i < argv.size(); ++i) {
    if (i) out.push_back(static_cast<CharT>(' '));
    out += QuoteWin32Arg(argv[i]);
  }
  return out;
}

// ---------------------------------------------------------------------------
// 搜索 / 最近连接 / id
// ---------------------------------------------------------------------------

inline bool HostMatchesQuery(const SshHost& h, const std::string& query) {
  if (query.empty()) return true;
  const std::string q = LowerAscii(query);
  return LowerAscii(h.name).find(q) != std::string::npos ||
         LowerAscii(h.host).find(q) != std::string::npos ||
         LowerAscii(h.user).find(q) != std::string::npos ||
         LowerAscii(h.note).find(q) != std::string::npos;
}

// 最近连接优先，其次名称。原地排序副本由调用方决定。
inline void SortHostsRecentFirst(std::vector<SshHost>* hosts) {
  std::stable_sort(hosts->begin(), hosts->end(),
                   [](const SshHost& a, const SshHost& b) {
                     if (a.last_connected != b.last_connected) {
                       return a.last_connected > b.last_connected;
                     }
                     return LowerAscii(a.name) < LowerAscii(b.name);
                   });
}

inline std::string FormatHostId(uint64_t hi, uint64_t lo) {
  const char* hex = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (uint64_t v : {hi, lo}) {
    for (int shift = 60; shift >= 0; shift -= 4) {
      out.push_back(hex[(v >> shift) & 0xF]);
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// base64（终端输出 IPC：字节流可能在 UTF-8 序列中间被切分，base64
// 是唯一无损的 JSON 载体；页面解码为 Uint8Array 交给 xterm.write）。
// ---------------------------------------------------------------------------

inline std::string Base64Encode(const std::string& data) {
  static const char* kTable =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((data.size() + 2) / 3 * 4);
  size_t i = 0;
  while (i + 3 <= data.size()) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i + 1])) << 8) |
        static_cast<uint32_t>(static_cast<unsigned char>(data[i + 2]));
    out.push_back(kTable[(v >> 18) & 63]);
    out.push_back(kTable[(v >> 12) & 63]);
    out.push_back(kTable[(v >> 6) & 63]);
    out.push_back(kTable[v & 63]);
    i += 3;
  }
  const size_t rem = data.size() - i;
  if (rem == 1) {
    const uint32_t v =
        static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << 16;
    out.push_back(kTable[(v >> 18) & 63]);
    out.push_back(kTable[(v >> 12) & 63]);
    out += "==";
  } else if (rem == 2) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i + 1])) << 8);
    out.push_back(kTable[(v >> 18) & 63]);
    out.push_back(kTable[(v >> 12) & 63]);
    out.push_back(kTable[(v >> 6) & 63]);
    out.push_back('=');
  }
  return out;
}

inline bool Base64Decode(const std::string& text, std::string* out) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::string result;
  int acc = 0;
  int bits = 0;
  for (char c : text) {
    if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
    const int v = val(c);
    if (v < 0) return false;
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      result.push_back(static_cast<char>((acc >> bits) & 0xFF));
    }
  }
  if (out) *out = std::move(result);
  return true;
}

// ---------------------------------------------------------------------------
// 存储 JSON：{"version":1,"hosts":[...],"settings":{...}}
// 明文 JSON 只存在于内存与 DPAPI 密文内部，永不直接落盘（见
// ssh_store.cpp）。解析严格：尾部垃圾/截断/类型错误一律失败，
// 调用方据此走 loaded_ok 降级守卫，绝不用半份数据覆盖磁盘。
// 未知字段忽略（向前兼容）；保存时不保留未知字段。
// ---------------------------------------------------------------------------

inline std::string JsonEscapeUtf8(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  const char* hex = "0123456789abcdef";
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          out += "\\u00";
          out.push_back(hex[c >> 4]);
          out.push_back(hex[c & 0xF]);
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

// now_sec=0 取墙钟。序列化前对墓碑副本做统一 prune（去重 +
// 过期 + 超限丢最旧），保证落盘/上云的墓碑永远不超上限自锁；
// 调用方内存态不变，下一次 Load 读到的即 prune 后结果。
inline std::string SerializeStore(const StoreData& data,
                                  long long now_sec = 0) {
  if (now_sec == 0) now_sec = static_cast<long long>(std::time(nullptr));
  std::vector<Tombstone> tombs = data.tombstones;
  PruneTombstones(&tombs, now_sec);
  std::string out = "{\"version\":1,\"hosts\":[";
  bool first = true;
  for (const SshHost& h : data.hosts) {
    if (!first) out += ",";
    first = false;
    auto field = [&](const char* key, const std::string& value) {
      out += "\"";
      out += key;
      out += "\":\"";
      out += JsonEscapeUtf8(value);
      out += "\",";
    };
    out += "{";
    field("id", h.id);
    field("name", h.name);
    field("host", h.host);
    out += "\"port\":" + std::to_string(h.port) + ",";
    field("user", h.user);
    field("auth_mode", h.auth_mode);
    if (!h.password.empty()) {
      field("password", h.password);
    }
    field("identity_file", h.identity_file);
    field("jump", h.jump);
    field("local_forwards", h.local_forwards);
    field("remote_forwards", h.remote_forwards);
    field("group", h.group);
    out += std::string("\"favorite\":") + (h.favorite ? "true" : "false") +
           ",";
    field("tags", h.tags);
    field("dynamic_forwards", h.dynamic_forwards);
    field("keepalive", h.keepalive);
    out += std::string("\"auto_reconnect\":") +
           (h.auto_reconnect ? "true" : "false") + ",";
    out += std::string("\"agent_forward\":") +
           (h.agent_forward ? "true" : "false") + ",";
    field("upload_dir", h.upload_dir);
    field("note", h.note);
    field("startup_commands", h.startup_commands);
    out += std::string("\"startup_enabled\":") +
           (h.startup_enabled ? "true" : "false") + ",";
    out += "\"last_connected\":" + std::to_string(h.last_connected) + ",";
    out += "\"updated_at\":" + std::to_string(h.updated_at);
    out += "}";
  }
  out += "],\"commands\":[";
  first = true;
  for (const CommonCommand& c : data.commands) {
    if (!first) out += ",";
    first = false;
    out += "{\"id\":\"" + JsonEscapeUtf8(c.id) + "\",\"name\":\"" +
           JsonEscapeUtf8(c.name) + "\",\"command\":\"" +
           JsonEscapeUtf8(c.command) + "\",\"updated_at\":" +
           std::to_string(c.updated_at) + "}";
  }
  out += "],\"tombstones\":[";
  first = true;
  for (const Tombstone& t : tombs) {
    if (!first) out += ",";
    first = false;
    out += "{\"id\":\"" + JsonEscapeUtf8(t.id) +
           "\",\"deleted_at\":" + std::to_string(t.deleted_at) +
           ",\"kind\":\"" +
           JsonEscapeUtf8(t.kind.empty() ? "host" : t.kind) + "\"}";
  }
  out += "],\"settings\":{";
  out += "\"preset\":\"" + EffectiveTermPreset(data.settings) + "\",";
  out += "\"font_family\":\"" + JsonEscapeUtf8(data.settings.font_family) +
         "\",";
  out += "\"font_size\":" + std::to_string(data.settings.font_size) + ",";
  out += "\"win_x\":" + std::to_string(data.settings.win_x) + ",";
  out += "\"win_y\":" + std::to_string(data.settings.win_y) + ",";
  out += "\"win_w\":" + std::to_string(data.settings.win_w) + ",";
  out += "\"win_h\":" + std::to_string(data.settings.win_h);
  out += "}}";
  return out;
}

namespace detail {

// 极简 JSON 值解析器（对象/数组/字符串/数字/布尔/null），深度封顶。
struct JsonValue {
  enum class Type { Null, Bool, Number, String, Array, Object };
  Type type = Type::Null;
  bool boolean = false;
  double number = 0;
  std::string str;
  std::vector<JsonValue> items;
  std::vector<std::pair<std::string, JsonValue>> fields;
  const JsonValue* Find(const char* key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& kv : fields) {
      if (kv.first == key) return &kv.second;
    }
    return nullptr;
  }
};

struct JsonParser {
  const char* p;
  const char* end;
  int depth = 0;

  void SkipWs() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
      ++p;
    }
  }
  bool Consume(char c) {
    SkipWs();
    if (p < end && *p == c) {
      ++p;
      return true;
    }
    return false;
  }
  bool ParseStringRaw(std::string* out) {
    if (p >= end || *p != '"') return false;
    ++p;
    std::string result;
    while (p < end) {
      const unsigned char c = static_cast<unsigned char>(*p++);
      if (c == '"') {
        *out = std::move(result);
        return true;
      }
      if (c < 0x20) return false;
      if (c != '\\') {
        result.push_back(static_cast<char>(c));
        continue;
      }
      if (p >= end) return false;
      const char esc = *p++;
      switch (esc) {
        case '"': result.push_back('"'); break;
        case '\\': result.push_back('\\'); break;
        case '/': result.push_back('/'); break;
        case 'b': result.push_back('\b'); break;
        case 'f': result.push_back('\f'); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        case 'u': {
          auto hex4 = [&](uint32_t* v) {
            if (end - p < 4) return false;
            uint32_t value = 0;
            for (int i = 0; i < 4; ++i) {
              const char h = *p++;
              value <<= 4;
              if (h >= '0' && h <= '9') value |= static_cast<uint32_t>(h - '0');
              else if (h >= 'a' && h <= 'f') value |= static_cast<uint32_t>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') value |= static_cast<uint32_t>(h - 'A' + 10);
              else return false;
            }
            *v = value;
            return true;
          };
          uint32_t cp = 0;
          if (!hex4(&cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            // 高代理：要求紧跟 \uDC00–\uDFFF。
            if (end - p < 6 || p[0] != '\\' || p[1] != 'u') return false;
            p += 2;
            uint32_t lo = 0;
            if (!hex4(&lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;  // 孤低代理
          }
          if (cp < 0x80) {
            result.push_back(static_cast<char>(cp));
          } else if (cp < 0x800) {
            result.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            result.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else if (cp < 0x10000) {
            result.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            result.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            result.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else {
            result.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            result.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            result.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            result.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
          break;
        }
        default: return false;
      }
    }
    return false;  // 未终止
  }
  bool ParseValue(JsonValue* out) {
    if (++depth > 64) return false;
    SkipWs();
    if (p >= end) return false;
    bool ok = false;
    const char c = *p;
    if (c == '{') {
      ++p;
      out->type = JsonValue::Type::Object;
      ok = true;
      if (!Consume('}')) {
        while (true) {
          SkipWs();
          std::string key;
          if (!ParseStringRaw(&key)) { ok = false; break; }
          if (!Consume(':')) { ok = false; break; }
          JsonValue value;
          if (!ParseValue(&value)) { ok = false; break; }
          out->fields.emplace_back(std::move(key), std::move(value));
          if (Consume('}')) break;
          if (!Consume(',')) { ok = false; break; }
        }
      }
    } else if (c == '[') {
      ++p;
      out->type = JsonValue::Type::Array;
      ok = true;
      if (!Consume(']')) {
        while (true) {
          JsonValue value;
          if (!ParseValue(&value)) { ok = false; break; }
          out->items.push_back(std::move(value));
          if (Consume(']')) break;
          if (!Consume(',')) { ok = false; break; }
        }
      }
    } else if (c == '"') {
      out->type = JsonValue::Type::String;
      ok = ParseStringRaw(&out->str);
    } else if (c == 't' || c == 'f') {
      const char* word = (c == 't') ? "true" : "false";
      const size_t len = (c == 't') ? 4 : 5;
      if (static_cast<size_t>(end - p) >= len &&
          std::string(p, len) == word) {
        p += len;
        out->type = JsonValue::Type::Bool;
        out->boolean = (c == 't');
        ok = true;
      }
    } else if (c == 'n') {
      if (static_cast<size_t>(end - p) >= 4 && std::string(p, 4) == "null") {
        p += 4;
        out->type = JsonValue::Type::Null;
        ok = true;
      }
    } else if (c == '-' || (c >= '0' && c <= '9')) {
      const char* start = p;
      if (*p == '-') ++p;
      bool digits = false;
      while (p < end && *p >= '0' && *p <= '9') { ++p; digits = true; }
      if (p < end && *p == '.') {
        ++p;
        bool frac = false;
        while (p < end && *p >= '0' && *p <= '9') { ++p; frac = true; }
        digits = digits && frac;
      }
      if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < end && (*p == '+' || *p == '-')) ++p;
        bool exp_digits = false;
        while (p < end && *p >= '0' && *p <= '9') { ++p; exp_digits = true; }
        digits = digits && exp_digits;
      }
      if (digits) {
        out->type = JsonValue::Type::Number;
        try {
          out->number = std::stod(std::string(start, p));
          ok = true;
        } catch (...) {
          ok = false;  // 1e999 之类溢出：按结构错误处理
        }
      }
    }
    --depth;
    return ok;
  }
};

inline bool GetString(const JsonValue& obj, const char* key,
                      std::string* out) {
  const JsonValue* v = obj.Find(key);
  if (!v) return true;  // 缺字段 = 默认值（向前兼容）
  if (v->type != JsonValue::Type::String) return false;
  *out = v->str;
  return true;
}

// 数值字段范围检查：JSON number 是 double，超范围/非整数直接
// cast 是 UB（port=1e30 之类恶意包）。先验有限、整数、在界内。
inline bool GetIntInRange(const JsonValue& obj, const char* key,
                          long long lo, long long hi, long long* out) {
  const JsonValue* v = obj.Find(key);
  if (!v) return true;  // 缺字段 = 默认值
  if (v->type != JsonValue::Type::Number) return false;
  const double d = v->number;
  if (!(d >= static_cast<double>(lo) && d <= static_cast<double>(hi))) {
    return false;  // 含 NaN/Inf：比较恒假
  }
  const long long value = static_cast<long long>(d);
  if (static_cast<double>(value) != d) return false;  // 非整数
  *out = value;
  return true;
}

}  // namespace detail

// 严格解析存储 JSON。任何结构错误返回 false 且不改 *out。
// now_sec=0 取墙钟：入站 updated_at/deleted_at/last_connected
// 超过 now+300s 钳制（见 ClampFutureTimestamp），墓碑 Load
// prune（去重/过期/超限丢最旧）——旧版本攒出的超限墓碑库
// 也能读进来自愈，不再整库拒绝自锁。had_tombstones 供同步层
// 识别旧设备包（无墓碑字段）提示升级。
inline bool ParseStore(const std::string& json, StoreData* out,
                       long long now_sec = 0,
                       bool* had_tombstones = nullptr) {
  if (now_sec == 0) now_sec = static_cast<long long>(std::time(nullptr));
  if (had_tombstones) *had_tombstones = false;
  detail::JsonParser parser{json.data(), json.data() + json.size(), 0};
  detail::JsonValue root;
  if (!parser.ParseValue(&root)) return false;
  parser.SkipWs();
  if (parser.p != parser.end) return false;  // 尾部垃圾
  if (root.type != detail::JsonValue::Type::Object) return false;

  StoreData data;
  if (const detail::JsonValue* hosts = root.Find("hosts")) {
    if (hosts->type != detail::JsonValue::Type::Array) return false;
    if (hosts->items.size() > 4096) return false;  // 入站封顶防灌爆
    for (const detail::JsonValue& item : hosts->items) {
      if (item.type != detail::JsonValue::Type::Object) return false;
      SshHost h;
      if (!detail::GetString(item, "id", &h.id) ||
          !detail::GetString(item, "name", &h.name) ||
          !detail::GetString(item, "host", &h.host) ||
          !detail::GetString(item, "user", &h.user) ||
          !detail::GetString(item, "auth_mode", &h.auth_mode) ||
          !detail::GetString(item, "password", &h.password) ||
          !detail::GetString(item, "identity_file", &h.identity_file) ||
          !detail::GetString(item, "jump", &h.jump) ||
          !detail::GetString(item, "local_forwards", &h.local_forwards) ||
          !detail::GetString(item, "remote_forwards", &h.remote_forwards) ||
          !detail::GetString(item, "group", &h.group) ||
          !detail::GetString(item, "tags", &h.tags) ||
          !detail::GetString(item, "dynamic_forwards",
                             &h.dynamic_forwards) ||
          !detail::GetString(item, "keepalive", &h.keepalive) ||
          !detail::GetString(item, "upload_dir", &h.upload_dir) ||
          !detail::GetString(item, "note", &h.note) ||
          !detail::GetString(item, "startup_commands",
                             &h.startup_commands)) {
        return false;
      }
      {
        long long port = h.port;
        if (!detail::GetIntInRange(item, "port", 1, 65535, &port)) {
          return false;
        }
        h.port = static_cast<int>(port);
      }
      if (const detail::JsonValue* v = item.Find("agent_forward")) {
        if (v->type != detail::JsonValue::Type::Bool) return false;
        h.agent_forward = v->boolean;
      }
      if (const detail::JsonValue* v = item.Find("startup_enabled")) {
        if (v->type != detail::JsonValue::Type::Bool) return false;
        h.startup_enabled = v->boolean;
      }
      if (const detail::JsonValue* v = item.Find("favorite")) {
        if (v->type != detail::JsonValue::Type::Bool) return false;
        h.favorite = v->boolean;
      }
      if (const detail::JsonValue* v = item.Find("auto_reconnect")) {
        if (v->type != detail::JsonValue::Type::Bool) return false;
        h.auto_reconnect = v->boolean;
      }
      // 时间戳界：0..2100 年，防 double cast UB 与伪造未来时间
      // 在合并裁决里永久压过真实编辑。
      if (!detail::GetIntInRange(item, "last_connected", 0, 4102444800LL,
                                 &h.last_connected) ||
          !detail::GetIntInRange(item, "updated_at", 0, 4102444800LL,
                                 &h.updated_at)) {
        return false;
      }
      h.last_connected = ClampFutureTimestamp(h.last_connected, now_sec);
      h.updated_at = ClampFutureTimestamp(h.updated_at, now_sec);
      data.hosts.push_back(std::move(h));
    }
  }
  // commands 缺失 = 老库/老同步包，默认空表兼容。
  if (const detail::JsonValue* commands = root.Find("commands")) {
    if (commands->type != detail::JsonValue::Type::Array) return false;
    for (const detail::JsonValue& item : commands->items) {
      if (item.type != detail::JsonValue::Type::Object) return false;
      CommonCommand c;
      if (!detail::GetString(item, "id", &c.id) ||
          !detail::GetString(item, "name", &c.name) ||
          !detail::GetString(item, "command", &c.command) ||
          !detail::GetIntInRange(item, "updated_at", 0, 4102444800LL,
                                 &c.updated_at)) {
        return false;
      }
      c.updated_at = ClampFutureTimestamp(c.updated_at, now_sec);
      data.commands.push_back(std::move(c));
    }
    if (!ValidateCommonCommands(data.commands).empty()) return false;
  }
  // tombstones 缺失 = 老库/老包，默认空兼容。
  if (const detail::JsonValue* tombs = root.Find("tombstones")) {
    if (had_tombstones) *had_tombstones = true;
    if (tombs->type != detail::JsonValue::Type::Array) return false;
    // 原始条目封顶防灌爆；超过 kMaxTombstones 不整库拒绝，
    // 下方 PruneTombstones 去重/丢最旧自愈（防墓碑自锁）。
    if (tombs->items.size() > 16384) return false;
    for (const detail::JsonValue& item : tombs->items) {
      if (item.type != detail::JsonValue::Type::Object) return false;
      Tombstone t;
      if (!detail::GetString(item, "id", &t.id) ||
          !detail::GetString(item, "kind", &t.kind) ||
          !detail::GetIntInRange(item, "deleted_at", 0, 4102444800LL,
                                 &t.deleted_at)) {
        return false;
      }
      if (t.id.empty() || t.id.size() > 128) return false;
      if (t.kind.empty()) t.kind = "host";
      if (t.kind != "host" && t.kind != "command") return false;
      t.deleted_at = ClampFutureTimestamp(t.deleted_at, now_sec);
      data.tombstones.push_back(std::move(t));
    }
    PruneTombstones(&data.tombstones, now_sec);
  }
  if (const detail::JsonValue* settings = root.Find("settings")) {
    if (settings->type != detail::JsonValue::Type::Object) return false;
    if (!detail::GetString(*settings, "preset",
                           &data.settings.preset) ||
        !detail::GetString(*settings, "font_family",
                           &data.settings.font_family)) {
      return false;
    }
    {
      long long font_size = data.settings.font_size;
      if (!detail::GetIntInRange(*settings, "font_size", 1, 200,
                                 &font_size)) {
        return false;
      }
      data.settings.font_size =
          std::max(10, std::min(24, static_cast<int>(font_size)));
    }
    auto get_int = [&](const char* key, int* out) {
      long long value = *out;
      if (!detail::GetIntInRange(*settings, key, -100000, 100000,
                                 &value)) {
        return false;
      }
      *out = static_cast<int>(value);
      return true;
    };
    if (!get_int("win_x", &data.settings.win_x) ||
        !get_int("win_y", &data.settings.win_y) ||
        !get_int("win_w", &data.settings.win_w) ||
        !get_int("win_h", &data.settings.win_h)) {
      return false;
    }
  }
  *out = std::move(data);
  return true;
}

// 页面保存常用命令整表（JSON 数组字符串）解析 + 校验。
inline bool ParseCommonCommandsJson(const std::string& json,
                                    std::vector<CommonCommand>* out,
                                    std::string* err,
                                    bool allow_empty_id = false) {
  detail::JsonParser parser{json.data(), json.data() + json.size(), 0};
  detail::JsonValue root;
  if (!parser.ParseValue(&root)) {
    if (err) *err = "常用命令数据不合法";  // i18n-exempt: pure-logic error/prompt-pattern, core has no i18n dep (same class as baseline ValidateHost errors)
    return false;
  }
  parser.SkipWs();
  if (parser.p != parser.end ||
      root.type != detail::JsonValue::Type::Array) {
    if (err) *err = "常用命令数据不合法";  // i18n-exempt: pure-logic error, core has no i18n dep
    return false;
  }
  std::vector<CommonCommand> commands;
  for (const detail::JsonValue& item : root.items) {
    if (item.type != detail::JsonValue::Type::Object) {
      if (err) *err = "常用命令数据不合法";  // i18n-exempt: pure-logic error, core has no i18n dep
      return false;
    }
    CommonCommand c;
    if (!detail::GetString(item, "id", &c.id) ||
        !detail::GetString(item, "name", &c.name) ||
        !detail::GetString(item, "command", &c.command) ||
        !detail::GetIntInRange(item, "updated_at", 0, 4102444800LL,
                               &c.updated_at)) {
      if (err) *err = "常用命令数据不合法";  // i18n-exempt: pure-logic error, core has no i18n dep
      return false;
    }
    commands.push_back(std::move(c));
  }
  const std::string invalid =
      ValidateCommonCommands(commands, allow_empty_id);
  if (!invalid.empty()) {
    if (err) *err = invalid;
    return false;
  }
  *out = std::move(commands);
  return true;
}

}  // namespace sshcore
