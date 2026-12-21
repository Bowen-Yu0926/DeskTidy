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
  std::string identity_file;  // 私钥路径，可空
  std::string jump;           // -J 透传：[user@]host[:port]，逗号链，可空
  std::string local_forwards;   // -L 列表，分号分隔，可空
  std::string remote_forwards;  // -R 列表，分号分隔，可空
  bool agent_forward = false;   // -A
  std::string upload_dir;       // scp 上传目标目录，可空 = 远端 home
  std::string note;
  // 连接后自动执行命令：每行一条，shell 就绪后按序发送（回显可见）。
  // 随主机配置 DPAPI 加密存储并进入同步包；内容不进日志/Toast。
  std::string startup_commands;
  bool startup_enabled = true;  // 关 = 保留命令但连接时不执行
  long long last_connected = 0;  // unix 秒，0 = 从未连接
};

struct TermSettings {
  std::string font_family;  // 空 = 页面默认等宽字体栈
  int font_size = 14;       // 10..24
  int win_x = -1;           // 窗口位置/尺寸（-1 = 默认居中）
  int win_y = -1;
  int win_w = 0;
  int win_h = 0;
};

struct StoreData {
  std::vector<SshHost> hosts;
  TermSettings settings;
};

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
  if (host.size() > 253) return "主机地址过长";
  if (host.front() == '-') return "主机地址不能以 - 开头";
  if (host.front() == '.' || host.back() == '.') {
    // 尾点 FQDN 合法（example.com.），首点不合法。
    if (host.front() == '.') return "主机地址格式不正确";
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
    return "IPv6 地址格式不正确";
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
      const std::string err = ValidateUserField(rest.substr(0, at));
      if (!err.empty()) return "跳板" + err;
      rest = rest.substr(at + 1);
    }
    std::string host = rest;
    if (!rest.empty() && rest.front() == '[') {
      const size_t close = rest.find(']');
      if (close == std::string::npos) return "跳板 IPv6 地址缺少 ]";
      host = rest.substr(1, close - 1);
      const std::string tail = rest.substr(close + 1);
      if (!tail.empty()) {
        if (tail.front() != ':' || !ParsePort(tail.substr(1), nullptr)) {
          return "跳板端口不正确";
        }
      }
    } else {
      const size_t colon = rest.rfind(':');
      if (colon != std::string::npos &&
          rest.find(':') == colon) {  // 单冒号 = host:port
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
      if (i < tail.size()) ++i;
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
      "动态码", "短信码", "认证码", "安全码", "令牌", "指纹确认",
      "确认指纹", "按回车", "按任意键",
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
      "username", "user name", "authentication", "fingerprint",
      "challenge", "tokencode", "用户名", "账号", "账户", "密钥",
      "指纹",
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

// 整机校验（保存与连接前都跑）。返回首个错误。
inline std::string ValidateHost(const SshHost& h) {
  std::string err = ValidateDisplayText(h.name, "名称", 128, false);
  if (!err.empty()) return err;
  err = ValidateHostField(h.host);
  if (!err.empty()) return err;
  if (h.port < 1 || h.port > 65535) return "端口应在 1–65535 之间";
  err = ValidateUserField(h.user);
  if (!err.empty()) return err;
  err = ValidateIdentityFile(h.identity_file);
  if (!err.empty()) return err;
  err = ValidateJumpField(h.jump);
  if (!err.empty()) return err;
  err = ValidateForwardList(h.local_forwards);
  if (!err.empty()) return "本地转发：" + err;
  err = ValidateForwardList(h.remote_forwards);
  if (!err.empty()) return "远程转发：" + err;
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

inline std::string ScpTarget(const SshHost& h, const std::string& remote_path) {
  std::string host = IsIpv6Host(h.host) ? "[" + h.host + "]" : h.host;
  std::string out = h.user.empty() ? host : h.user + "@" + host;
  out += ":";
  out += remote_path;
  return out;
}

namespace detail {
inline void AppendCommonOptions(const SshHost& h, bool scp,
                                std::vector<std::string>* argv) {
  argv->push_back(scp ? "-P" : "-p");
  argv->push_back(std::to_string(h.port));
  if (!h.identity_file.empty()) {
    argv->push_back("-i");
    argv->push_back(h.identity_file);
    // 指定密钥时只用这把，避免 agent 里其它密钥先试错触发服务端限流。
    argv->push_back("-o");
    argv->push_back("IdentitiesOnly=yes");
  }
  if (h.agent_forward) argv->push_back("-A");
  if (!h.jump.empty()) {
    argv->push_back("-J");
    argv->push_back(h.jump);
  }
  // 首次连接指纹确认不绕过（覆盖用户 ssh_config 里可能的弱化设置）。
  argv->push_back("-o");
  argv->push_back("StrictHostKeyChecking=ask");
  if (!scp) {
    // 死连接探测：断线后终端能及时给出重连提示而不是假死。
    argv->push_back("-o");
    argv->push_back("ServerAliveInterval=30");
    argv->push_back("-o");
    argv->push_back("ServerAliveCountMax=3");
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

inline std::string SerializeStore(const StoreData& data) {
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
    field("identity_file", h.identity_file);
    field("jump", h.jump);
    field("local_forwards", h.local_forwards);
    field("remote_forwards", h.remote_forwards);
    out += std::string("\"agent_forward\":") +
           (h.agent_forward ? "true" : "false") + ",";
    field("upload_dir", h.upload_dir);
    field("note", h.note);
    field("startup_commands", h.startup_commands);
    out += std::string("\"startup_enabled\":") +
           (h.startup_enabled ? "true" : "false") + ",";
    out += "\"last_connected\":" + std::to_string(h.last_connected);
    out += "}";
  }
  out += "],\"settings\":{";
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

}  // namespace detail

// 严格解析存储 JSON。任何结构错误返回 false 且不改 *out。
inline bool ParseStore(const std::string& json, StoreData* out) {
  detail::JsonParser parser{json.data(), json.data() + json.size(), 0};
  detail::JsonValue root;
  if (!parser.ParseValue(&root)) return false;
  parser.SkipWs();
  if (parser.p != parser.end) return false;  // 尾部垃圾
  if (root.type != detail::JsonValue::Type::Object) return false;

  StoreData data;
  if (const detail::JsonValue* hosts = root.Find("hosts")) {
    if (hosts->type != detail::JsonValue::Type::Array) return false;
    for (const detail::JsonValue& item : hosts->items) {
      if (item.type != detail::JsonValue::Type::Object) return false;
      SshHost h;
      if (!detail::GetString(item, "id", &h.id) ||
          !detail::GetString(item, "name", &h.name) ||
          !detail::GetString(item, "host", &h.host) ||
          !detail::GetString(item, "user", &h.user) ||
          !detail::GetString(item, "identity_file", &h.identity_file) ||
          !detail::GetString(item, "jump", &h.jump) ||
          !detail::GetString(item, "local_forwards", &h.local_forwards) ||
          !detail::GetString(item, "remote_forwards", &h.remote_forwards) ||
          !detail::GetString(item, "upload_dir", &h.upload_dir) ||
          !detail::GetString(item, "note", &h.note) ||
          !detail::GetString(item, "startup_commands",
                             &h.startup_commands)) {
        return false;
      }
      if (const detail::JsonValue* v = item.Find("port")) {
        if (v->type != detail::JsonValue::Type::Number) return false;
        h.port = static_cast<int>(v->number);
      }
      if (const detail::JsonValue* v = item.Find("agent_forward")) {
        if (v->type != detail::JsonValue::Type::Bool) return false;
        h.agent_forward = v->boolean;
      }
      if (const detail::JsonValue* v = item.Find("startup_enabled")) {
        if (v->type != detail::JsonValue::Type::Bool) return false;
        h.startup_enabled = v->boolean;
      }
      if (const detail::JsonValue* v = item.Find("last_connected")) {
        if (v->type != detail::JsonValue::Type::Number) return false;
        h.last_connected = static_cast<long long>(v->number);
      }
      data.hosts.push_back(std::move(h));
    }
  }
  if (const detail::JsonValue* settings = root.Find("settings")) {
    if (settings->type != detail::JsonValue::Type::Object) return false;
    if (!detail::GetString(*settings, "font_family",
                           &data.settings.font_family)) {
      return false;
    }
    if (const detail::JsonValue* v = settings->Find("font_size")) {
      if (v->type != detail::JsonValue::Type::Number) return false;
      data.settings.font_size =
          std::max(10, std::min(24, static_cast<int>(v->number)));
    }
    auto get_int = [&](const char* key, int* out) {
      const detail::JsonValue* v = settings->Find(key);
      if (!v) return true;
      if (v->type != detail::JsonValue::Type::Number) return false;
      *out = static_cast<int>(v->number);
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

}  // namespace sshcore
