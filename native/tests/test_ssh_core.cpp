// SSH 终端纯逻辑测试（ssh_core.h）：字段校验 / argv 构建防注入 /
// 存储 JSON 往返与严格解析 / base64 / Windows 命令行引号。
// 无 Win32 依赖，Linux 与 Windows CI 都可跑：
//   g++ -std=c++17 -I native/src native/tests/test_ssh_core.cpp -o /tmp/t && /tmp/t
#include "paths_util.h"  // StoreLoadedGuard（header-only 纯逻辑）
#include "ssh_core.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* what) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}

void CheckEq(const std::string& got, const std::string& want,
             const char* what) {
  ++g_checks;
  if (got != want) {
    ++g_failures;
    std::printf("FAIL: %s\n  got:  %s\n  want: %s\n", what, got.c_str(),
                want.c_str());
  }
}

bool ArgvHas(const std::vector<std::string>& argv, const std::string& needle) {
  for (const std::string& a : argv) {
    if (a == needle) return true;
  }
  return false;
}

sshcore::SshHost BaseHost() {
  sshcore::SshHost h;
  h.id = "0123456789abcdef0123456789abcdef";
  h.name = "示例服务器";
  h.host = "example.com";
  h.port = 22;
  h.user = "alice";
  return h;
}

void TestValidation() {
  using namespace sshcore;
  Check(ValidateHost(BaseHost()).empty(), "base host valid");

  // 主机注入面
  for (const char* bad : {"", "-oProxyCommand=calc", "example.com;calc",
                          "example.com&&calc", "exam ple.com", "a|b",
                          "a`b`", "$(calc)", "example.com:22", ".example.com",
                          "exam/ple.com", "user@example.com", "a\"b", "a'b",
                          "a<b", "a>b", "a(b)", "a[b]", "a{b}", "a*b", "a?b",
                          "a#b", "a~b", "a\\b", "a,b", "a=b"}) {
    Check(!ValidateHostField(bad).empty(),
          (std::string("host rejected: ") + bad).c_str());
  }
  for (const char* good : {"example.com", "example.com.", "192.168.1.10",
                           "localhost", "my-server_1.internal", "::1",
                           "2001:db8::1", "fe80::1%eth0"}) {
    Check(ValidateHostField(good).empty(),
          (std::string("host accepted: ") + good).c_str());
  }

  // 用户注入面
  for (const char* bad : {"-lroot", "a b", "a;b", "a@b", "a:b", "a/b",
                          "a\\b\\c", "$(x)"}) {
    Check(!ValidateUserField(bad).empty(),
          (std::string("user rejected: ") + bad).c_str());
  }
  Check(ValidateUserField("").empty(), "empty user ok");
  Check(ValidateUserField("DOMAIN\\alice").empty(), "domain user ok");
  Check(ValidateUserField("alice.smith-1_2").empty(), "dotted user ok");

  // 端口
  int port = 0;
  Check(ParsePort("22", &port) && port == 22, "port 22");
  Check(ParsePort("65535", &port) && port == 65535, "port max");
  for (const char* bad : {"", "0", "65536", "-22", "22x", " 22", "22 ",
                          "+22", "999999"}) {
    Check(!ParsePort(bad, &port),
          (std::string("port rejected: ") + bad).c_str());
  }

  // 密钥路径：空格合法（argv 引号处理），首 '-' 与控制字符拒绝
  Check(ValidateIdentityFile("C:\\Users\\alice\\.ssh\\id_ed25519").empty(),
        "identity path ok");
  Check(ValidateIdentityFile("C:\\My Keys\\id_rsa").empty(),
        "identity path with space ok");
  Check(!ValidateIdentityFile("-iEvil").empty(), "identity dash rejected");
  Check(!ValidateIdentityFile("a\nb").empty(), "identity newline rejected");

  // 跳板
  Check(ValidateJumpField("").empty(), "empty jump ok");
  Check(ValidateJumpField("bastion.example.com").empty(), "jump host ok");
  Check(ValidateJumpField("alice@bastion.example.com:2200").empty(),
        "jump user+port ok");
  Check(ValidateJumpField("a.example.com,b.example.com:2222").empty(),
        "jump chain ok");
  Check(ValidateJumpField("alice@[2001:db8::1]:2200").empty(),
        "jump ipv6 ok");
  for (const char* bad : {"-Jevil", "a b", "a;b", "host:99999", "host:",
                          ",host", "host,", "a,,b", "[::1", "user@@host"}) {
    Check(!ValidateJumpField(bad).empty(),
          (std::string("jump rejected: ") + bad).c_str());
  }

  // 转发
  Check(ValidateForwardSpec("8080:localhost:80").empty(), "fwd basic ok");
  Check(ValidateForwardSpec("127.0.0.1:8080:db.internal:5432").empty(),
        "fwd bind ok");
  Check(ValidateForwardSpec("*:9000:localhost:9000").empty(), "fwd star ok");
  Check(ValidateForwardSpec("[::1]:8080:[2001:db8::2]:443").empty(),
        "fwd ipv6 ok");
  Check(ValidateForwardList("8080:localhost:80; 9000:localhost:9000").empty(),
        "fwd list ok");
  for (const char* bad : {"", "-L8080:localhost:80", "8080:localhost",
                          "0:localhost:80", "8080:localhost:99999",
                          "8080:bad host:80", "8080:localhost:80:extra:more",
                          "abc:localhost:80", "8080::80"}) {
    Check(!ValidateForwardSpec(bad).empty(),
          (std::string("fwd rejected: ") + bad).c_str());
  }

  // 远端路径
  Check(ValidateRemotePath("", true).empty(), "remote empty ok");
  Check(!ValidateRemotePath("", false).empty(), "remote empty rejected");
  Check(ValidateRemotePath("~/backups", false).empty(), "remote ~ ok");
  Check(ValidateRemotePath("/var/log/app.log", false).empty(),
        "remote abs ok");
  Check(ValidateRemotePath("my file.txt", false).empty(),
        "remote space ok (sftp literal)");
  for (const char* bad : {"-rf", "a;b", "a&&b", "a|b", "$(x)", "a`b`",
                          "a\"b", "a'b", "a<b"}) {
    Check(!ValidateRemotePath(bad, false).empty(),
          (std::string("remote rejected: ") + bad).c_str());
  }
}

void TestArgv() {
  using namespace sshcore;
  const std::string ssh = "C:\\Windows\\System32\\OpenSSH\\ssh.exe";

  SshHost h = BaseHost();
  std::vector<std::string> argv = BuildSshArgs(ssh, h);
  Check(!argv.empty(), "ssh argv built");
  CheckEq(argv.front(), ssh, "argv0 is ssh.exe path");
  CheckEq(argv.back(), "alice@example.com", "destination last");
  Check(ArgvHas(argv, "--"), "ssh argv has -- separator");
  Check(ArgvHas(argv, "StrictHostKeyChecking=ask"), "host key ask forced");
  Check(!ArgvHas(argv, "StrictHostKeyChecking=no"), "no host key bypass");
  Check(!ArgvHas(argv, "StrictHostKeyChecking=accept-new"),
        "no accept-new");
  Check(ArgvHas(argv, "-p") && ArgvHas(argv, "22"), "port present");

  // 全字段
  h.port = 2222;
  h.identity_file = "C:\\My Keys\\id_ed25519";
  h.jump = "alice@bastion.example.com:2200";
  h.local_forwards = "8080:localhost:80;9000:db.internal:5432";
  h.remote_forwards = "7000:localhost:7000";
  h.agent_forward = true;
  argv = BuildSshArgs(ssh, h);
  Check(ArgvHas(argv, "2222"), "custom port");
  Check(ArgvHas(argv, "C:\\My Keys\\id_ed25519"),
        "identity with space is single argv");
  Check(ArgvHas(argv, "IdentitiesOnly=yes"), "identities only");
  Check(ArgvHas(argv, "-A"), "agent forward");
  Check(ArgvHas(argv, "-J") &&
            ArgvHas(argv, "alice@bastion.example.com:2200"),
        "jump passthrough");
  Check(ArgvHas(argv, "8080:localhost:80") &&
            ArgvHas(argv, "9000:db.internal:5432"),
        "two -L forwards");
  Check(ArgvHas(argv, "-R") && ArgvHas(argv, "7000:localhost:7000"),
        "-R forward");

  // 无用户 / IPv6
  h = BaseHost();
  h.user = "";
  h.host = "2001:db8::1";
  argv = BuildSshArgs(ssh, h);
  CheckEq(argv.back(), "2001:db8::1", "ipv6 ssh destination unbracketed");

  // 注入主机：argv 必须为空（第二道闸）
  h = BaseHost();
  h.host = "example.com -oProxyCommand=calc";
  Check(BuildSshArgs(ssh, h).empty(), "injection host yields no argv");
  h = BaseHost();
  h.user = "-oProxyCommand=calc";
  Check(BuildSshArgs(ssh, h).empty(), "injection user yields no argv");
  h = BaseHost();
  h.jump = "x;calc";
  Check(BuildSshArgs(ssh, h).empty(), "injection jump yields no argv");
  h = BaseHost();
  h.local_forwards = "8080:localhost:80 -oProxyCommand=calc";
  Check(BuildSshArgs(ssh, h).empty(), "injection forward yields no argv");

  // scp 上传/下载
  const std::string scp = "C:\\Windows\\System32\\OpenSSH\\scp.exe";
  h = BaseHost();
  h.port = 2222;
  argv = BuildScpUploadArgs(scp, h, {"C:\\Users\\alice\\a b.txt"}, "");
  Check(!argv.empty(), "scp upload argv");
  Check(ArgvHas(argv, "-P") && ArgvHas(argv, "2222"), "scp -P port");
  Check(ArgvHas(argv, "C:\\Users\\alice\\a b.txt"),
        "scp local file single argv");
  CheckEq(argv.back(), "alice@example.com:.", "scp upload home target");
  argv = BuildScpUploadArgs(scp, h, {"C:\\a.txt"}, "~/backups");
  CheckEq(argv.back(), "alice@example.com:~/backups", "scp upload dir");
  Check(BuildScpUploadArgs(scp, h, {"-oProxyCommand=calc"}, "").empty(),
        "scp dash local file rejected");
  Check(BuildScpUploadArgs(scp, h, {}, "").empty(),
        "scp empty upload rejected");

  argv = BuildScpDownloadArgs(scp, h, "/var/log/app.log",
                              "C:\\Users\\alice\\Downloads");
  Check(!argv.empty(), "scp download argv");
  Check(ArgvHas(argv, "alice@example.com:/var/log/app.log"),
        "scp download source");
  CheckEq(argv.back(), "C:\\Users\\alice\\Downloads", "scp download dest");
  Check(BuildScpDownloadArgs(scp, h, "a;rm -rf /", "C:\\dl").empty(),
        "scp injection remote rejected");

  h.host = "2001:db8::1";
  argv = BuildScpUploadArgs(scp, h, {"C:\\a.txt"}, "");
  CheckEq(argv.back(), "alice@[2001:db8::1]:.", "scp ipv6 bracketed");
}

void TestQuoting() {
  using namespace sshcore;
  CheckEq(QuoteWin32Arg(std::string("plain")), "plain", "quote plain");
  CheckEq(QuoteWin32Arg(std::string("")), "\"\"", "quote empty");
  CheckEq(QuoteWin32Arg(std::string("a b")), "\"a b\"", "quote space");
  CheckEq(QuoteWin32Arg(std::string("C:\\My Keys\\id")),
          "\"C:\\My Keys\\id\"", "quote path space");
  CheckEq(QuoteWin32Arg(std::string("a\"b")), "\"a\\\"b\"", "quote dquote");
  CheckEq(QuoteWin32Arg(std::string("a b\\")), "\"a b\\\\\"",
          "quote trailing backslash");
  CheckEq(QuoteWin32Arg(std::string("a\\\\\"b")), "\"a\\\\\\\\\\\"b\"",
          "quote backslashes before dquote");
  // 注入尝试经引号后仍是单个参数：命令串里不存在未引号的分隔。
  const std::string cmd = JoinWin32CommandLine<char>(
      {"ssh.exe", "--", "alice@example.com\"; calc; \""});
  CheckEq(cmd, "ssh.exe -- \"alice@example.com\\\"; calc; \\\"\"",
          "injection stays one quoted arg");
}

void TestStoreJson() {
  using namespace sshcore;
  StoreData data;
  SshHost h = BaseHost();
  h.identity_file = "C:\\Users\\alice\\.ssh\\id_ed25519";
  h.jump = "bastion.example.com";
  h.local_forwards = "8080:localhost:80";
  h.agent_forward = true;
  h.upload_dir = "~/backups";
  h.note = "备注 \"quoted\" \\ slash\nnewline\t中文";
  h.last_connected = 1766000000LL;
  data.hosts.push_back(h);
  SshHost h2 = BaseHost();
  h2.id = "ffffffffffffffffffffffffffffffff";
  h2.name = "第二台";
  h2.host = "192.168.1.10";
  h2.user = "";
  data.hosts.push_back(h2);
  data.settings.font_family = "Cascadia Mono";
  data.settings.font_size = 15;

  const std::string json = SerializeStore(data);
  StoreData back;
  Check(ParseStore(json, &back), "store roundtrip parses");
  Check(back.hosts.size() == 2, "roundtrip host count");
  if (back.hosts.size() == 2) {
    CheckEq(back.hosts[0].note, h.note, "roundtrip note escapes");
    CheckEq(back.hosts[0].identity_file, h.identity_file,
            "roundtrip identity");
    Check(back.hosts[0].agent_forward, "roundtrip agent flag");
    Check(back.hosts[0].last_connected == 1766000000LL,
          "roundtrip last_connected");
    CheckEq(back.hosts[1].name, "第二台", "roundtrip utf8 name");
  }
  CheckEq(back.settings.font_family, "Cascadia Mono", "roundtrip font");
  Check(back.settings.font_size == 15, "roundtrip font size");

  // 空库
  StoreData empty;
  Check(ParseStore(SerializeStore(empty), &empty) && empty.hosts.empty(),
        "empty store roundtrip");

  // 严格解析：截断 / 尾部垃圾 / 类型错误 / 未终止字符串一律失败，
  // 且不改 out（守卫靠这个判降级）。
  StoreData sentinel;
  sentinel.hosts.push_back(BaseHost());
  for (const char* bad : {"", "{", "{\"hosts\":[", "{\"hosts\":[]}x",
                          "{\"hosts\":{}}", "{\"hosts\":[{\"port\":\"22\"}]}",
                          "{\"hosts\":[{\"name\":\"unterminated}]}",
                          "{\"hosts\":[{\"agent_forward\":1}]}",
                          "[1,2,3]", "{\"hosts\":[{\"name\":\"\\ud800\"}]}",
                          "{\"settings\":{\"font_size\":\"big\"}}"}) {
    StoreData out = sentinel;
    Check(!ParseStore(bad, &out),
          (std::string("parse rejected: ") + bad).c_str());
    Check(out.hosts.size() == 1, "failed parse leaves out untouched");
  }
  // 未知字段忽略（向前兼容）
  StoreData fwd;
  Check(ParseStore("{\"version\":99,\"future\":true,\"hosts\":[{\"id\":\"x\","
                   "\"name\":\"n\",\"host\":\"example.com\",\"new_field\":[1]}]}",
                   &fwd) &&
            fwd.hosts.size() == 1 && fwd.hosts[0].port == 22,
        "unknown fields ignored, defaults applied");
  // \u 转义与代理对
  StoreData uni;
  Check(ParseStore("{\"hosts\":[{\"name\":\"\\u4e2d\\u6587\\ud83d\\ude00\","
                   "\"host\":\"example.com\"}]}",
                   &uni) &&
            uni.hosts.size() == 1,
        "unicode escapes parse");
  if (uni.hosts.size() == 1) {
    CheckEq(uni.hosts[0].name, "中文\xF0\x9F\x98\x80", "surrogate pair utf8");
  }
}


void TestStartupCommands() {
  using namespace sshcore;
  // 拆分：CRLF 归一、空行跳过、首尾空白去除，shell 语法不误伤
  const auto lines = SplitStartupCommands(
      "cd /srv/app\r\n\r\n  tmux attach || tmux new  \n"
      "export FOO=bar && echo $FOO | tee log\n");
  Check(lines.size() == 3, "startup split count");
  if (lines.size() == 3) {
    CheckEq(lines[0], "cd /srv/app", "startup split crlf");
    CheckEq(lines[1], "tmux attach || tmux new", "startup split trim");
    CheckEq(lines[2], "export FOO=bar && echo $FOO | tee log",
            "startup shell syntax kept");
  }
  Check(SplitStartupCommands("").empty(), "startup empty");
  Check(SplitStartupCommands("\n\n  \n").empty(), "startup blank only");
  Check(ValidateStartupCommands("").empty(), "startup validate empty ok");
  Check(ValidateStartupCommands("ls -la\npwd").empty(),
        "startup validate ok");
  // 上限：行数 / 单行 / 总长 / 控制字符
  std::string many;
  for (int i = 0; i < 51; ++i) many += "true\n";
  Check(!ValidateStartupCommands(many).empty(), "startup 51 lines rejected");
  many.clear();
  for (int i = 0; i < 50; ++i) many += "true\n";
  Check(ValidateStartupCommands(many).empty(), "startup 50 lines ok");
  Check(!ValidateStartupCommands(std::string(1025, 'a')).empty(),
        "startup long line rejected");
  Check(ValidateStartupCommands(std::string(1024, 'a')).empty(),
        "startup 1024 line ok");
  Check(!ValidateStartupCommands(std::string(8193, 'a')).empty(),
        "startup total rejected");
  Check(!ValidateStartupCommands("echo hi\x01").empty(),
        "startup control char rejected");
  Check(!ValidateStartupCommands("echo\x1b[31m").empty(),
        "startup escape rejected");
  Check(ValidateStartupCommands("echo\thi").empty(), "startup tab ok");
  // 整机校验带上自动命令
  SshHost h = BaseHost();
  h.startup_commands = std::string(2000, 'x');
  Check(!ValidateHost(h).empty(), "host validate startup");
  // 提示拦截：密码/指纹/验证码不发送，普通提示符放行
  Check(StartupPromptBlocked("alice@example.com's password: "),
        "prompt password blocked");
  Check(StartupPromptBlocked("Enter passphrase for key: "),
        "prompt passphrase blocked");
  Check(StartupPromptBlocked(
            "Are you sure you want to continue connecting (yes/no)? "),
        "prompt hostkey blocked");
  Check(StartupPromptBlocked("\x1b[31mPassword:\x1b[0m "),
        "prompt ansi password blocked");
  Check(!StartupPromptBlocked("alice@host:~$ "), "prompt shell ok");
  Check(!StartupPromptBlocked("Last login: today\r\nalice@host:~$ "),
        "prompt banner ok");
  // 就绪判定状态机
  Check(DecideStartupReady(500, 500, true, false, true) ==
            StartupDecision::Wait,
        "ready too early waits");
  Check(DecideStartupReady(2000, 300, true, false, true) ==
            StartupDecision::Wait,
        "ready not quiet waits");
  Check(DecideStartupReady(2000, 800, false, false, true) ==
            StartupDecision::Wait,
        "ready no output waits");
  Check(DecideStartupReady(2000, 5000, true, true, false) ==
            StartupDecision::Wait,
        "ready password prompt waits");
  Check(DecideStartupReady(2000, 800, true, false, true) ==
            StartupDecision::Send,
        "ready sends");
  Check(DecideStartupReady(61000, 5000, true, false, true) ==
            StartupDecision::Abandon,
        "ready timeout abandons");
  Check(DecideStartupReady(61000, 0, false, false, false) ==
            StartupDecision::Abandon,
        "ready no-output timeout abandons");
  // 慢连接：有转义输出+静默但无提示符形态，绝不提前发送
  Check(DecideStartupReady(5000, 4000, true, false, false) ==
            StartupDecision::Wait,
        "ready slow connect no prompt waits");
  // 自定义提示符兜底：15s + 静默 3s
  Check(DecideStartupReady(16000, 3500, true, false, false) ==
            StartupDecision::Send,
        "ready custom prompt fallback sends");
  Check(StartupPromptReady("alice@host:~$ "), "prompt ready dollar");
  Check(StartupPromptReady("[root@host ~]# "), "prompt ready hash");
  Check(!StartupPromptReady("connecting..."), "prompt ready none");
  Check(!StartupPromptBlocked(
            "Warning: password expires in 3 days\r\nalice@host:~$ "),
        "prompt banner password word not blocked");
  // 未知形态密码/验证码提示：关键词+冒号结尾等启发式，宁可暂停
  for (const char* prompt :
       {"[sudo] password for alice: ", "Enter your password",
        "请输入动态码：", "请输入短信验证码", "Security code:",
        "Enter PIN:", "Enter OTP ", "One-time code:", "Enter token",
        "Secret:", "Enter security key", "Input the code", "login:",
        "用户名：", "服务器指纹：", "Overwrite file? [y/n] ",
        "Press ENTER to continue", "Passcode or option (1-3):",
        "Authentication is required", "请输入账号："}) {
    Check(StartupPromptBlocked(prompt),
          (std::string("prompt unknown form blocked: ") + prompt)
              .c_str());
  }
  // 不误拦：提示符路径含敏感词、普通输出/输入提示
  for (const char* ok :
       {"alice@host:~/password$ ", "[root@host password]# ",
        "PS C:\\Users\\alice\\password> ", "shipping address:",
        "Enter command:", "Last login: today",
        "token count: 42\r\nalice@host:~$ ", "compiling token.cpp"}) {
    Check(!StartupPromptBlocked(ok),
          (std::string("prompt not blocked: ") + ok).c_str());
  }
  // 后续行：第一行 sudo 触发密码提示，第二行暂停（静默已满
  // 也不发）；答完提示符回来 + 静默 700ms 恢复发送，答题耗时
  // 不吃非拦截等待额度。
  const std::string sudo_tail =
      "sudo systemctl restart app\r\n[sudo] password for alice: ";
  Check(StartupPromptBlocked(sudo_tail), "next sudo prompt blocked");
  Check(DecideStartupNextLine(5000, 10000, true,
                              StartupPromptBlocked(sudo_tail),
                              StartupPromptReady(sudo_tail), 5000) ==
            StartupDecision::Wait,
        "next line pauses on sudo prompt");
  const std::string answered_tail = sudo_tail + "\r\nalice@host:~$ ";
  Check(!StartupPromptBlocked(answered_tail) &&
            StartupPromptReady(answered_tail),
        "next prompt returns after answer");
  Check(DecideStartupNextLine(1000, 699, true, false, true, 90000) ==
            StartupDecision::Wait,
        "next line waits quiet after answer");
  Check(DecideStartupNextLine(1000, 700, true, false, true, 90000) ==
            StartupDecision::Send,
        "next line resumes after answer");
  // 未知形态提示同样暂停后续行
  Check(DecideStartupNextLine(
            5000, 10000, true,
            StartupPromptBlocked("请输入动态码："), false, 5000) ==
            StartupDecision::Wait,
        "next line pauses on unknown prompt");
  // 超时放弃：暂停累计满 120s / 非拦截等待满 60s
  Check(DecideStartupNextLine(5000, 10000, true, true, false,
                              kStartupBlockedTimeoutMs - 1) ==
            StartupDecision::Wait,
        "next blocked just under timeout waits");
  Check(DecideStartupNextLine(5000, 10000, true, true, false,
                              kStartupBlockedTimeoutMs) ==
            StartupDecision::Abandon,
        "next blocked timeout abandons");
  Check(DecideStartupNextLine(kStartupLineTimeoutMs, 0, true, false,
                              false, 0) == StartupDecision::Abandon,
        "next busy timeout abandons");
  Check(DecideStartupNextLine(10000, 100, true, false, false, 0) ==
            StartupDecision::Wait,
        "next streaming output waits");
  // 发送后无新输出：旧提示符尾巴不能快发，静默 3s 才兜底
  Check(DecideStartupNextLine(700, 700, false, false, true, 0) ==
            StartupDecision::Wait,
        "next stale prompt does not fast-send");
  Check(DecideStartupNextLine(3000, 3000, false, false, true, 0) ==
            StartupDecision::Send,
        "next no-output fallback sends");
  // 自定义提示符认不出：静默 3s 兜底（与首行静默口径一致）
  Check(DecideStartupNextLine(2999, 2999, true, false, false, 0) ==
            StartupDecision::Wait,
        "next custom prompt waits fallback quiet");
  Check(DecideStartupNextLine(3000, 3000, true, false, false, 0) ==
            StartupDecision::Send,
        "next custom prompt fallback sends");
  // 存储往返 + 老数据缺字段默认空/启用
  StoreData data;
  SshHost sh = BaseHost();
  sh.startup_commands = "cd /srv/app\ntmux attach";
  sh.startup_enabled = false;
  data.hosts.push_back(sh);
  StoreData back;
  Check(ParseStore(SerializeStore(data), &back) &&
            back.hosts.size() == 1 &&
            back.hosts[0].startup_commands == sh.startup_commands &&
            !back.hosts[0].startup_enabled,
        "startup store roundtrip");
  StoreData legacy;
  Check(ParseStore("{\"hosts\":[{\"id\":\"x\",\"name\":\"n\","
                   "\"host\":\"example.com\"}]}",
                   &legacy) &&
            legacy.hosts.size() == 1 &&
            legacy.hosts[0].startup_commands.empty() &&
            legacy.hosts[0].startup_enabled,
        "startup legacy defaults");
  StoreData bad;
  Check(!ParseStore("{\"hosts\":[{\"startup_enabled\":1}]}", &bad),
        "startup_enabled type strict");
}

void TestMisc() {
  using namespace sshcore;
  // base64 往返（含二进制与切分边界）
  for (const std::string& s :
       {std::string(""), std::string("f"), std::string("fo"),
        std::string("foo"), std::string("\x00\x01\x02\xff\xfe", 5),
        std::string("\x1b[31mred\x1b[0m\r\n")}) {
    std::string back;
    Check(Base64Decode(Base64Encode(s), &back) && back == s,
          "base64 roundtrip");
  }
  CheckEq(Base64Encode("foo"), "Zm9v", "base64 known vector");
  std::string dummy;
  Check(!Base64Decode("!!bad!!", &dummy), "base64 invalid rejected");

  // 搜索 / 最近排序
  SshHost a = BaseHost();
  a.name = "Alpha";
  a.last_connected = 100;
  SshHost b = BaseHost();
  b.name = "beta";
  b.host = "db.example.com";
  b.last_connected = 300;
  SshHost c = BaseHost();
  c.name = "Gamma";
  c.last_connected = 0;
  Check(HostMatchesQuery(a, "ALP"), "search name case-insensitive");
  Check(HostMatchesQuery(b, "db.example"), "search host");
  Check(!HostMatchesQuery(a, "zzz"), "search miss");
  Check(HostMatchesQuery(a, ""), "search empty matches all");
  std::vector<SshHost> hosts{a, b, c};
  SortHostsRecentFirst(&hosts);
  Check(hosts[0].name == "beta" && hosts[1].name == "Alpha" &&
            hosts[2].name == "Gamma",
        "recent first sort");

  CheckEq(FormatHostId(0x0123456789abcdefULL, 0xfedcba9876543210ULL),
          "0123456789abcdeffedcba9876543210", "host id format");
}

}  // namespace

void TestStoreGuard() {
  // 主机存储守卫口径（ssh_store.cpp 与验证器同源）：降级拒绝全量
  // 覆盖、空表覆盖拦截、显式删到空放行、保存后恢复。
  StoreLoadedGuard guard;
  Check(guard.CanSave(false), "guard unknown allows first save");
  guard.MarkLoaded(false);  // 主文件损坏且 .bak 救不回
  Check(!guard.loaded_ok(), "guard degraded not loaded_ok");
  Check(!guard.CanSave(false), "guard degraded refuses save");
  Check(!guard.CanSave(false, false, true, true),
        "guard degraded refuses even allow_empty");
  guard.MarkLoaded(true);  // .bak 恢复 / 完整加载
  Check(guard.CanSave(false), "guard ok allows save");
  Check(!guard.CanSave(false, true, true, false),
        "empty-overwrite intercepted");
  Check(guard.CanSave(false, true, true, true),
        "explicit delete-to-empty allowed");
  Check(guard.CanSave(false, true, false, false),
        "empty save on empty disk allowed");
  Check(guard.CanSave(false, false, true, false),
        "nonempty save allowed");
}

int main() {
  TestValidation();
  TestArgv();
  TestQuoting();
  TestStoreJson();
  TestStartupCommands();
  TestMisc();
  TestStoreGuard();
  std::printf("test_ssh_core: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}
