// SSH 终端纯逻辑测试（ssh_core.h）：字段校验 / argv 构建防注入 /
// 存储 JSON 往返与严格解析 / base64 / Windows 命令行引号。
// 无 Win32 依赖，Linux 与 Windows CI 都可跑：
//   g++ -std=c++17 -I native/src native/tests/test_ssh_core.cpp -o /tmp/t && /tmp/t
#include "paths_util.h"  // StoreLoadedGuard（header-only 纯逻辑）
#include "ssh_core.h"

#include <cstdio>
#include <ctime>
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
                          ",host", "host,", "a,,b", "[::1", "user@@host",
                          "@10.0.0.1", "::1", "2001:db8::1"}) {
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
  Check(ArgvHas(argv, "ForwardAgent=yes"), "agent forward");
  Check(ArgvHas(argv, "ProxyJump=alice@bastion.example.com:2200"),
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

  // 认证方式必须落到 argv（表单选「密码」曾经只清 identity_file，
  // ssh 仍先试默认私钥/agent、配置还能关掉密码认证）。
  h = BaseHost();
  h.auth_mode = "password";
  h.identity_file = "C:\\Users\\alice\\.ssh\\id_ed25519";  // 残留也忽略
  argv = BuildSshArgs(ssh, h);
  Check(ArgvHas(argv, "PubkeyAuthentication=no"),
        "password mode disables pubkey");
  Check(ArgvHas(argv,
                "PreferredAuthentications=keyboard-interactive,password"),
        "password mode preferred order");
  Check(!ArgvHas(argv, "-i"), "password mode sends no identity");
  Check(ArgvHas(argv, "BatchMode=no"), "batch mode forced off");
  Check(ArgvHas(argv, "PasswordAuthentication=yes"),
        "password auth forced on");
  Check(ArgvHas(argv, "ChallengeResponseAuthentication=yes"),
        "kbd-interactive forced on (compat name)");
  Check(ArgvHas(argv, "NumberOfPasswordPrompts=3"),
        "password prompts default restored");
  argv = BuildScpUploadArgs(scp, h, {"C:\\a.txt"}, "");
  Check(ArgvHas(argv, "PubkeyAuthentication=no"),
        "scp password mode disables pubkey");

  h = BaseHost();
  h.auth_mode = "key";
  h.identity_file = "C:\\Users\\alice\\.ssh\\id_ed25519";
  argv = BuildSshArgs(ssh, h);
  Check(ArgvHas(argv, "-i") && ArgvHas(argv, "IdentitiesOnly=yes"),
        "key mode identity only");
  Check(ArgvHas(argv,
                "PreferredAuthentications=publickey,keyboard-interactive,"
                "password"),
        "key mode falls back to password");
  Check(!ArgvHas(argv, "PubkeyAuthentication=no"),
        "key mode keeps pubkey");

  h = BaseHost();
  h.auth_mode = "agent";
  h.identity_file = "C:\\Users\\alice\\.ssh\\id_ed25519";  // 残留忽略
  argv = BuildSshArgs(ssh, h);
  Check(!ArgvHas(argv, "-i") && !ArgvHas(argv, "IdentitiesOnly=yes"),
        "agent mode ignores stale identity");
  Check(ArgvHas(argv, "PubkeyAuthentication=yes"),
        "agent mode forces pubkey on");
  Check(ArgvHas(argv, "ForwardAgent=no"),
        "agent forward off overrides config");
  Check(!ArgvHas(argv, "PubkeyAuthentication=no"),
        "agent mode keeps pubkey");
  Check(!ArgvHas(argv,
                 "PreferredAuthentications=publickey,keyboard-interactive,"
                 "password"),
        "agent mode respects config preference");
  Check(ArgvHas(argv, "BatchMode=no") &&
            ArgvHas(argv, "PasswordAuthentication=yes"),
        "agent mode password fallback available");

  // 旧数据（auth_mode 空）推断：有私钥 = key，无 = agent，保持旧行为
  h = BaseHost();
  CheckEq(EffectiveAuthMode(h), "agent", "legacy no identity is agent");
  h.identity_file = "C:\\Users\\alice\\.ssh\\id_ed25519";
  CheckEq(EffectiveAuthMode(h), "key", "legacy identity is key");
  argv = BuildSshArgs(ssh, h);
  Check(ArgvHas(argv, "-i"), "legacy identity still used");

  // 非法 auth_mode / key 无私钥：整机校验拒绝，argv 为空
  h = BaseHost();
  h.auth_mode = "bogus";
  Check(!ValidateHost(h).empty(), "bogus auth mode rejected");
  Check(BuildSshArgs(ssh, h).empty(), "bogus auth mode yields no argv");
  h.auth_mode = "key";
  Check(!ValidateHost(h).empty(), "key mode without identity rejected");
  Check(BuildSshArgs(ssh, h).empty(), "key without identity no argv");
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
  h.auth_mode = "password";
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
    CheckEq(back.hosts[0].auth_mode, "password", "roundtrip auth_mode");
    Check(back.hosts[1].auth_mode.empty(), "legacy auth_mode empty");
    Check(back.hosts[0].agent_forward, "roundtrip agent flag");
    Check(back.hosts[0].last_connected == 1766000000LL,
          "roundtrip last_connected");
    CheckEq(back.hosts[1].name, "第二台", "roundtrip utf8 name");
  }
  CheckEq(back.settings.font_family, "Cascadia Mono", "roundtrip font");
  Check(back.settings.font_size == 15, "roundtrip font size");
  // preset 未设 + 旧字号 15：序列化写迁移后的有效预设 soft。
  CheckEq(back.settings.preset, "soft", "legacy size15 migrates to soft");

  // 预设往返：显式 preset 原样保留（不被旧字号覆盖）。
  {
    StoreData pd;
    pd.settings.preset = "classic";
    pd.settings.font_size = 18;  // 与预设不一致的旧字段不反客为主
    StoreData pb;
    Check(ParseStore(SerializeStore(pd), &pb), "preset store parses");
    CheckEq(pb.settings.preset, "classic", "explicit preset roundtrip");
    CheckEq(EffectiveTermPreset(pb.settings), "classic",
            "explicit preset wins over legacy size");
  }
  // 旧库无 preset 字段：按字号映射最接近预设；未知 preset 同样回退
  // （未来新预设被旧构建读到时不报错、按字号就近）。
  for (const auto& tc : {std::pair<const char*, const char*>{
           "{\"settings\":{\"font_size\":18}}", "soft"},
       {"{\"settings\":{\"font_size\":12}}", "classic"},
       {"{\"settings\":{\"preset\":\"future\",\"font_size\":14}}",
        "classic"},
       {"{\"settings\":{\"preset\":\"soft\",\"font_size\":12}}", "soft"}}) {
    StoreData ld;
    Check(ParseStore(tc.first, &ld),
          (std::string("legacy settings parse: ") + tc.first).c_str());
    CheckEq(EffectiveTermPreset(ld.settings), tc.second,
            (std::string("legacy preset mapping: ") + tc.first).c_str());
  }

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
                          "{\"hosts\":[{\"auth_mode\":1}]}",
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
  // 但兜底绝不越过交互提示：用户慢慢输密码（>15s）时命令不能
  // 被灌进密码框污染密码。
  Check(DecideStartupReady(
            30000, 10000, true,
            StartupPromptBlocked("alice@example.com's password: "),
            false) == StartupDecision::Wait,
        "ready fallback never sends into password prompt");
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
        "Authentication is required", "请输入账号：",
        "(alice@example.com) Password: ",
        "Enter passphrase for key 'C:\\Users\\alice\\.ssh\\id_rsa': ",
        "请输入密码：", "Code:", "First Factor:", "Second Factor:",
        "Authenticator code:", "User:", "请完成二次验证",
        "alice@example.com's password: \r",
        "The authenticity of host 'example.com' can't be established.\r\n"
        "ED25519 key fingerprint is SHA256:abc.\r\n"
        "Are you sure you want to continue connecting "
        "(yes/no/[fingerprint])? "}) {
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

void TestCommonCommands() {
  sshcore::StoreData store;
  store.commands = {{"c1", "看日志", "tail -f /var/log/app.log"},
                    {"c2", "磁盘", "df -h"}};
  std::string err;
  Check(sshcore::ValidateCommonCommands(store.commands).empty(),
        "commands valid");
  const std::string json = sshcore::SerializeStore(store);
  sshcore::StoreData back;
  Check(sshcore::ParseStore(json, &back), "commands roundtrip parse");
  Check(back.commands.size() == 2 && back.commands[0].id == "c1" &&
            back.commands[1].command == "df -h",
        "commands roundtrip order");
  // 旧 store 无 commands 字段 → 空表兼容
  sshcore::StoreData old;
  Check(sshcore::ParseStore("{\"version\":1,\"hosts\":[]}", &old) &&
            old.commands.empty(),
        "old store without commands");
  // 注入防护：多行/控制字符/空/重复 id/超限
  auto bad = [](std::vector<sshcore::CommonCommand> v) {
    return !sshcore::ValidateCommonCommands(v).empty();
  };
  Check(bad({{"a", "x", "ls\nrm -rf /"}}), "command newline rejected");
  Check(bad({{"a", "x", "ls\rrm"}}), "command CR rejected");
  Check(bad({{"a", "x", std::string("ls\x1b[31m")}}), "command ESC rejected");
  Check(bad({{"a", "", "ls"}}), "command empty name rejected");
  Check(bad({{"a", "x", ""}}), "command empty text rejected");
  Check(bad({{"a", "x", "ls"}, {"a", "y", "pwd"}}), "command dup id rejected");
  Check(bad({{"", "x", "ls"}}), "command empty id rejected");
  Check(!bad({{"a", "x", "echo\thi"}}), "command tab allowed");
  std::vector<sshcore::CommonCommand> many;
  for (int i = 0; i < 101; ++i)
    many.push_back({"id" + std::to_string(i), "n", "ls"});
  Check(bad(many), "command count cap");
  // 页面整表 JSON 解析
  std::vector<sshcore::CommonCommand> parsed;
  Check(sshcore::ParseCommonCommandsJson(
            "[{\"id\":\"a\",\"name\":\"n\",\"command\":\"ls -la\"}]", &parsed,
            &err) &&
            parsed.size() == 1,
        "commands json parse");
  Check(!sshcore::ParseCommonCommandsJson("[{\"id\":\"a\"}]", &parsed, &err),
        "commands json incomplete rejected");
  Check(!sshcore::ParseCommonCommandsJson("not json", &parsed, &err),
        "commands json garbage rejected");
  Check(sshcore::ParseCommonCommandsJson("[]", &parsed, &err) &&
            parsed.empty(),
        "commands json empty ok");
}

void TestSftp() {
  sshcore::SshHost h;
  h.id = "x"; h.name = "n"; h.host = "example.com"; h.port = 2222;
  h.user = "alice"; h.auth_mode = "password";
  const auto argv = sshcore::BuildSftpArgs("sftp.exe", h);
  Check(!argv.empty() && argv[0] == "sftp.exe", "sftp argv exe");
  bool has_port = false, has_dest = false, pubkey_off = false,
       has_dashdash = false;
  for (size_t i = 0; i < argv.size(); ++i) {
    if (argv[i] == "-P" && i + 1 < argv.size() && argv[i + 1] == "2222")
      has_port = true;
    if (argv[i] == "--" && i + 1 < argv.size() &&
        argv[i + 1] == "alice@example.com") {
      has_dashdash = true;
    }
    if (argv[i] == "alice@example.com") has_dest = true;
    if (argv[i] == "PubkeyAuthentication=no") pubkey_off = true;
  }
  Check(has_port && has_dest && has_dashdash && pubkey_off,
        "sftp argv port/dest/--/password-mode");
  // IPv6 主机在 sftp 中必须包裹方括号（否则 sftp 解析为 host:file）
  sshcore::SshHost h6 = h;
  h6.host = "2001:db8::1";
  const auto argv6 = sshcore::BuildSftpArgs("sftp.exe", h6);
  Check(!argv6.empty() && argv6.back() == "alice@[2001:db8::1]",
        "sftp argv brackets ipv6 host");
  // 路径工具
  Check(sshcore::RemoteJoin("/a/b", "c.txt") == "/a/b/c.txt", "remote join");
  Check(sshcore::RemoteJoin("/", "c") == "/c", "remote join root");
  Check(sshcore::RemoteParent("/a/b/c") == "/a/b", "remote parent");
  Check(sshcore::RemoteParent("/a") == "/", "remote parent root");
  Check(sshcore::RemoteBaseName("/a/b c.txt") == "b c.txt", "remote base");
  Check(sshcore::NormalizeRemotePath("/a//b/./c/../d") == "/a/b/d",
        "normalize abs");
  Check(sshcore::NormalizeRemotePath("/../a") == "/a", "normalize no escape");
  Check(sshcore::NormalizeRemotePath("a/../../b") == "../b",
        "normalize relative");
  Check(sshcore::NormalizeRemotePath("/") == "/", "normalize root");
  // 校验
  Check(sshcore::ValidateSftpPath("/a b/$x\"q\"", false).empty(),
        "sftp path specials allowed");
  Check(!sshcore::ValidateSftpPath("/a\nrm", false).empty(),
        "sftp path newline rejected");
  Check(sshcore::ValidateRemoteName("new folder").empty(), "name ok");
  Check(!sshcore::ValidateRemoteName("a/b").empty(), "name slash rejected");
  Check(!sshcore::ValidateRemoteName("..").empty(), "name dotdot rejected");
  Check(sshcore::SftpQuote("a\"b\\c") == "\"a\\\"b\\\\c\"", "sftp quote");
  Check(sshcore::SftpQuote("a\n!calc\rb") == "\"a!calcb\"",
        "sftp quote strips control chars");
  // ls 解析
  sshcore::RemoteEntry e;
  Check(sshcore::ParseSftpLsLine(
            "-rw-r--r--    1 alice staff     1234 Jan  2  2024 my file.txt",
            &e) &&
            e.name == "my file.txt" && e.size == 1234 && !e.is_dir &&
            e.mtime == "Jan 2 2024",
        "ls parse file spaces");
  Check(sshcore::ParseSftpLsLine(
            "drwxr-xr-x    2 alice staff     4096 Dec 21 03:04 sub dir", &e) &&
            e.is_dir && e.name == "sub dir",
        "ls parse dir");
  Check(sshcore::ParseSftpLsLine(
            "lrwxrwxrwx    1 alice staff       11 Jan  2 03:04 link1 -> /etc/hosts",
            &e) &&
            e.is_link && e.name == "link1" && e.link_target == "/etc/hosts",
        "ls parse link");
  // 新增回归：保留前导空格、ISO 日期、含空格组名、目标含 " -> " 的软链
  Check(sshcore::ParseSftpLsLine(
            "-rw-r--r-- 1 alice staff 123 Jan  2  2024  leading.txt", &e) &&
            e.name == " leading.txt",
        "ls parse leading space");
  Check(sshcore::ParseSftpLsLine(
            "-rw-r--r-- 1 alice Domain Users 456 2024-01-02 03:04 iso file.txt",
            &e) &&
            e.size == 456 && e.name == "iso file.txt",
        "ls parse iso date + spaced group");
  Check(sshcore::ParseSftpLsLine(
            "lrwxrwxrwx 1 alice staff 11 Jan  2 03:04 mylink -> a -> b", &e) &&
            e.is_link && e.name == "mylink" && e.link_target == "a -> b",
        "ls parse link target containing arrow");
  Check(!sshcore::ParseSftpLsLine("total 123", &e), "ls total skipped");
  Check(!sshcore::ParseSftpLsLine(
            "drwxr-xr-x    2 alice staff     4096 Dec 21 03:04 .", &e),
        "ls dot skipped");
  Check(!sshcore::ParseSftpLsLine("Permission denied", &e),
        "ls error line skipped");
  std::string pwd;
  Check(sshcore::ParseSftpPwdLine("Remote working directory: /home/alice",
                                  &pwd) &&
            pwd == "/home/alice",
        "pwd parse");
  Check(sshcore::IsSftpVersionMarker("SFTP protocol version 3"),
        "version marker");
  // 批命令
  const auto list = sshcore::SftpListCommands("/a b");
  Check(list.size() == 3 && list[0] == "cd \"/a b\"" && list[2] == "ls -la",
        "list commands");
  Check(sshcore::SftpRemoveCommands("/a/d", true)[0] == "rmdir \"/a/d\"",
        "rmdir command");
  Check(sshcore::SftpUploadCommands("C:\\x y.txt", "/r/x.txt", true)[0] ==
            "reput -- \"C:\\\\x y.txt\" \"/r/x.txt\"",
        "reput command quoting");
  Check(sshcore::SftpDownloadCommands("/r/x.txt", "C:\\x.txt.part",
                                      false)[0] ==
            "get -- \"/r/x.txt\" \"C:\\\\x.txt.part\"",
        "get command quoting");
  // 常驻连接刷缓冲：批载荷 = 命令 + 真标记 + 填充 version，
  // 填充输出量须数倍于 4KB stdout 全缓冲。
  const std::string payload =
      sshcore::BuildSftpBatchPayload({"pwd", "ls -la"});
  Check(payload.rfind("pwd\nls -la\nversion\nversion\n", 0) == 0,
        "batch payload commands then markers");
  Check(payload.size() >
            std::string("pwd\nls -la\n").size() +
                static_cast<size_t>(sshcore::kSftpFlushFillerVersions) * 8,
        "batch payload filler count");
  // 标记计数分帧：真标记序号、迟到填充不串话、升级上限。
  sshcore::SftpMarkerTracker tracker;
  const long long t1 = tracker.BeginBatch();
  Check(t1 == 1 && !tracker.BatchDone(t1), "marker target first batch");
  tracker.received = 1;  // 真标记到达（填充还在缓冲里）
  Check(tracker.BatchDone(t1), "marker done at target");
  const long long t2 = tracker.BeginBatch();
  Check(t2 == 2 + sshcore::kSftpFlushFillerVersions,
        "marker target skips prior filler");
  tracker.received = t2 - 1;  // 上一批填充全到、本批真标记未到
  Check(!tracker.BatchDone(t2), "late filler does not finish batch");
  tracker.received = t2;
  Check(tracker.BatchDone(t2), "second batch done at its marker");
  sshcore::SftpMarkerTracker esc;
  esc.BeginBatch();
  int filled = sshcore::kSftpFlushFillerVersions;
  int add = 0;
  while ((add = esc.EscalateFiller(filled)) > 0) filled += add;
  Check(filled == sshcore::kSftpFlushMaxFillerVersions,
        "filler escalation caps");
  // 在途水位封顶：防止连续慢操作叠满管道
  sshcore::SftpMarkerTracker esc2;
  esc2.BeginBatch();
  int f2 = sshcore::kSftpFlushFillerVersions;
  while ((add = esc2.EscalateFiller(f2, 4096, 1024)) > 0) f2 += add;
  Check(esc2.sent - esc2.received <= 1024 &&
            esc2.EscalateFiller(f2, 4096, 1024) == 0,
        "filler escalation respects in-flight cap");
  // ParseSftpLsLine 兼容带秒 ISO 时间（YYYY-MM-DD HH:MM:SS）
  sshcore::RemoteEntry e_sec;
  Check(sshcore::ParseSftpLsLine(
            "-rw-r--r-- 1 user grp 42 2026-12-29 15:30:45 data.bin", &e_sec) &&
            e_sec.name == "data.bin" && e_sec.size == 42,
        "sftp ls iso date with seconds");
  // 目录缓存：TTL、失效子树、LRU 淘汰、指纹隔离。
  sshcore::SftpDirCache cache;
  sshcore::SftpDirCacheEntry entry;
  entry.cwd = "/a/b";
  entry.stored_ms = 1000;
  const std::string key_ab =
      sshcore::SftpDirCache::Key("h1", "fp1", "/a//b/");
  cache.Put(key_ab, entry);
  sshcore::SftpDirCacheEntry got;
  Check(cache.Get(key_ab, 1000 + sshcore::SftpDirCache::kTtlMs, &got) &&
            got.cwd == "/a/b",
        "dir cache hit within ttl");
  Check(!cache.Get(key_ab, 1001 + sshcore::SftpDirCache::kTtlMs, &got),
        "dir cache expires after ttl");
  entry.stored_ms = 5000;
  cache.Put(sshcore::SftpDirCache::Key("h1", "fp1", "/a"), entry);
  cache.Put(sshcore::SftpDirCache::Key("h1", "fp1", "/a/b/c"), entry);
  cache.Put(sshcore::SftpDirCache::Key("h1", "fp1", "/other"), entry);
  cache.Put(sshcore::SftpDirCache::Key("h1", "fp2", "/a/b"), entry);
  cache.Invalidate("h1", "fp1", "/a/b");
  Check(!cache.Get(sshcore::SftpDirCache::Key("h1", "fp1", "/a/b/c"),
                   6000, &got),
        "dir cache invalidate subtree");
  Check(cache.Get(sshcore::SftpDirCache::Key("h1", "fp1", "/a"), 6000,
                  &got),
        "dir cache invalidate keeps parent");
  Check(cache.Get(sshcore::SftpDirCache::Key("h1", "fp1", "/other"),
                  6000, &got),
        "dir cache invalidate keeps sibling");
  Check(cache.Get(sshcore::SftpDirCache::Key("h1", "fp2", "/a/b"), 6000,
                  &got),
        "dir cache fingerprint isolated");
  cache.Invalidate("h1", "fp1", "/");
  Check(!cache.Get(sshcore::SftpDirCache::Key("h1", "fp1", "/other"),
                   6000, &got),
        "dir cache invalidate root clears subtree");
  sshcore::SftpDirCache big;
  for (size_t i = 0; i < sshcore::SftpDirCache::kMaxDirs + 5; ++i) {
    big.Put(sshcore::SftpDirCache::Key("h", "f", "/d" + std::to_string(i)),
            entry);
  }
  Check(big.Size() == sshcore::SftpDirCache::kMaxDirs,
        "dir cache lru cap");
  Check(!big.Get(sshcore::SftpDirCache::Key("h", "f", "/d0"), 6000, &got),
        "dir cache lru evicts oldest");
}

void TestBenchmarkRound() {
  // 快速连接解析
  sshcore::SshHost h;
  std::string err;
  Check(sshcore::ParseQuickConnect("alice@example.com:2200", &h, &err) &&
            h.user == "alice" && h.host == "example.com" && h.port == 2200 &&
            h.auth_mode == "agent",
        "quick user@host:port");
  Check(sshcore::ParseQuickConnect("ssh://bob@[2001:db8::1]:2222/", &h,
                                   &err) &&
            h.user == "bob" && h.host == "2001:db8::1" && h.port == 2222,
        "quick ssh:// ipv6");
  Check(sshcore::ParseQuickConnect("example.com", &h, &err) &&
            h.user.empty() && h.port == 22,
        "quick bare host");
  Check(sshcore::ParseQuickConnect("2001:db8::2", &h, &err) &&
            h.host == "2001:db8::2" && h.port == 22,
        "quick bare ipv6");
  Check(!sshcore::ParseQuickConnect("-oProxyCommand=evil", &h, &err),
        "quick option injection rejected");
  Check(!sshcore::ParseQuickConnect("alice@example.com;rm", &h, &err),
        "quick metachar rejected");
  Check(!sshcore::ParseQuickConnect("alice@example.com:70000", &h, &err),
        "quick bad port rejected");
  Check(!sshcore::ParseQuickConnect("ssh://example.com/path", &h, &err),
        "quick path rejected");
  Check(!sshcore::ParseQuickConnect("a b@example.com", &h, &err),
        "quick space rejected");
  // 动态转发 + 保活 + 分组/收藏/标签校验与 argv
  sshcore::SshHost host = BaseHost();
  host.group = "生产环境";
  host.favorite = true;
  host.tags = "web,线上";
  host.dynamic_forwards = "127.0.0.1:1080;1081";
  host.keepalive = "weak";
  host.auto_reconnect = true;
  Check(sshcore::ValidateHost(host).empty(), "benchmark fields valid");
  const auto argv = sshcore::BuildSshArgs("ssh.exe", host);
  Check(ArgvHas(argv, "-D") && ArgvHas(argv, "127.0.0.1:1080") &&
            ArgvHas(argv, "ExitOnForwardFailure=yes") &&
            ArgvHas(argv, "ServerAliveInterval=15") &&
            ArgvHas(argv, "ServerAliveCountMax=6"),
        "dynamic forward + weak keepalive argv");
  host.keepalive = "off";
  Check(ArgvHas(sshcore::BuildSshArgs("ssh.exe", host),
                "ServerAliveInterval=0"),
        "keepalive off argv");
  host.keepalive = "bogus";
  Check(!sshcore::ValidateHost(host).empty(), "keepalive enum validated");
  host.keepalive.clear();
  host.dynamic_forwards = "99999";
  Check(!sshcore::ValidateHost(host).empty(), "dynamic port validated");
  host.dynamic_forwards = "-D1080";
  Check(!sshcore::ValidateHost(host).empty(), "dynamic injection rejected");
  // 存储往返 + 旧 JSON 缺字段默认
  host.dynamic_forwards = "127.0.0.1:1080";
  sshcore::StoreData data;
  data.hosts.push_back(host);
  sshcore::StoreData back;
  Check(sshcore::ParseStore(sshcore::SerializeStore(data), &back) &&
            back.hosts.size() == 1 && back.hosts[0].group == "生产环境" &&
            back.hosts[0].favorite && back.hosts[0].tags == "web,线上" &&
            back.hosts[0].dynamic_forwards == "127.0.0.1:1080" &&
            back.hosts[0].auto_reconnect,
        "benchmark fields store roundtrip");
  sshcore::StoreData old;
  Check(sshcore::ParseStore(
            "{\"version\":1,\"hosts\":[{\"id\":\"x\",\"name\":\"n\","
            "\"host\":\"example.com\",\"port\":22}]}",
            &old) &&
            old.hosts.size() == 1 && old.hosts[0].group.empty() &&
            !old.hosts[0].favorite && old.hosts[0].keepalive.empty(),
        "old store defaults for new fields");
  // known_hosts 解析
  const auto names = sshcore::ParseKnownHostsNames(
      "# comment\n"
      "example.com,192.0.2.1 ssh-ed25519 AAAA\n"
      "[db.example.com]:2200 ssh-rsa AAAA\n"
      "|1|hashed ssh-ed25519 AAAA\n"
      "@cert-authority *.example.com ssh-ed25519 AAAA\n"
      "example.com ssh-rsa AAAA\n");
  Check(names.size() == 3 && names[0] == "example.com" &&
            names[1] == "192.0.2.1" && names[2] == "[db.example.com]:2200",
        "known_hosts names preserve [host]:port");
  Check(sshcore::ValidateKnownHostName("[db.example.com]:2200").empty() &&
            sshcore::ValidateKnownHostName("[2001:db8::1]:2200").empty() &&
            !sshcore::ValidateKnownHostName("[db.example.com]:99999").empty(),
        "validate known_hosts names");
  // keygen argv
  const auto kg = sshcore::BuildKeygenArgs(
      "ssh-keygen.exe", "C:\\keys\\id_ed25519_desktidy", "desktidy@example");
  Check(kg.size() == 9 && kg[1] == "-t" && kg[2] == "ed25519" &&
            kg[5] == "-N" && kg[6].empty(),
        "keygen argv");
  Check(sshcore::BuildKeygenArgs("ssh-keygen.exe", "-evil", "").empty(),
        "keygen path injection rejected");
  Check(sshcore::BuildKeygenArgs("ssh-keygen.exe", "C:\\k", "a b").empty(),
        "keygen comment space rejected");
}

void TestAudit6Core() {
  // 落盘文件名净化：穿越/ADS/非法字符/保留名/尾点空格
  Check(sshcore::SanitizeLocalFileName("../../evil.txt") == "evil.txt",
        "sanitize traversal");
  Check(sshcore::SanitizeLocalFileName("..\\..\\evil.txt") == "evil.txt",
        "sanitize backslash traversal");
  Check(sshcore::SanitizeLocalFileName("a:b*c?d\"e<f>g|h.txt") ==
            "a_b_c_d_e_f_g_h.txt",
        "sanitize illegal chars");
  Check(sshcore::SanitizeLocalFileName("file.txt:ads") == "file.txt_ads",
        "sanitize ads colon");
  Check(sshcore::SanitizeLocalFileName("CON") == "_CON",
        "sanitize reserved");
  Check(sshcore::SanitizeLocalFileName("nul.txt") == "_nul.txt",
        "sanitize reserved with ext");
  Check(sshcore::SanitizeLocalFileName("com1.log") == "_com1.log",
        "sanitize reserved com");
  Check(sshcore::SanitizeLocalFileName("name...   ") == "name",
        "sanitize trailing dots spaces");
  Check(sshcore::SanitizeLocalFileName("..") == "download",
        "sanitize dotdot fallback");
  Check(sshcore::SanitizeLocalFileName("") == "download",
        "sanitize empty fallback");
  Check(sshcore::SanitizeLocalFileName("normal file (1).tar.gz") ==
            "normal file (1).tar.gz",
        "sanitize keeps normal");
  // 连接指纹：关键字段变化即变
  sshcore::SshHost h;
  h.host = "example.com";
  h.port = 22;
  h.user = "alice";
  h.auth_mode = "key";
  h.identity_file = "C:\\keys\\id";
  const std::string fp = sshcore::HostConnectionFingerprint(h);
  sshcore::SshHost h2 = h;
  h2.host = "other.example.com";
  Check(sshcore::HostConnectionFingerprint(h2) != fp,
        "fingerprint host change");
  h2 = h; h2.port = 2200;
  Check(sshcore::HostConnectionFingerprint(h2) != fp,
        "fingerprint port change");
  h2 = h; h2.jump = "jump.example.com";
  Check(sshcore::HostConnectionFingerprint(h2) != fp,
        "fingerprint jump change");
  h2 = h; h2.name = "renamed";
  Check(sshcore::HostConnectionFingerprint(h2) == fp,
        "fingerprint ignores display name");
  // 私钥头校验
  Check(sshcore::LooksLikePrivateKey(
            "-----BEGIN OPENSSH PRIVATE KEY-----\nabc\n"),
        "private key header ok");
  Check(!sshcore::LooksLikePrivateKey("hello world\n"),
        "private key header rejects text");
  Check(!sshcore::LooksLikePrivateKey(
            "x-----BEGIN OPENSSH PRIVATE KEY-----\n"),
        "private key header must be at start");
  // 续传元数据往返与比对
  sshcore::ResumeMeta meta{"/srv/a b.txt", 1000, "Jan  2 03:04"};
  sshcore::ResumeMeta back;
  Check(sshcore::ParseResumeMeta(sshcore::SerializeResumeMeta(meta),
                                 &back) &&
            back.remote_path == meta.remote_path &&
            back.total_size == 1000,
        "resume meta roundtrip");
  Check(sshcore::ResumeMetaMatches(back, "/srv/a b.txt", 1000,
                                   "Jan  2 03:04", 400),
        "resume meta matches");
  Check(!sshcore::ResumeMetaMatches(back, "/srv/a b.txt", 2000,
                                    "Jan  2 03:04", 400),
        "resume meta size mismatch");
  Check(!sshcore::ResumeMetaMatches(back, "/srv/a b.txt", 1000,
                                    "Feb  3 04:05", 400),
        "resume meta mtime mismatch");
  Check(!sshcore::ResumeMetaMatches(back, "/srv/a b.txt", 0, "", 400),
        "resume meta unknown size no resume");
  // ParseStore 数值范围：double cast UB 防护
  sshcore::StoreData out;
  Check(!sshcore::ParseStore(
            "{\"hosts\":[{\"id\":\"a\",\"name\":\"n\",\"host\":\"h\","
            "\"port\":1e30}]}", &out),
        "parse store huge port rejected");
  Check(!sshcore::ParseStore(
            "{\"hosts\":[{\"id\":\"a\",\"name\":\"n\",\"host\":\"h\","
            "\"port\":22.5}]}", &out),
        "parse store fractional port rejected");
  Check(!sshcore::ParseStore(
            "{\"hosts\":[{\"id\":\"a\",\"name\":\"n\",\"host\":\"h\","
            "\"last_connected\":-5}]}", &out),
        "parse store negative timestamp rejected");
  // updated_at + tombstone 往返
  sshcore::StoreData data;
  sshcore::SshHost host;
  host.id = "abc";
  host.name = "n";
  host.host = "example.com";
  const long long now_ts =
      static_cast<long long>(std::time(nullptr));
  host.updated_at = now_ts - 300;
  data.hosts.push_back(host);
  data.commands.push_back(
      sshcore::CommonCommand{"c1", "ls", "ls -la", now_ts - 200});
  data.tombstones.push_back(
      sshcore::Tombstone{"dead1", now_ts - 100, "host"});
  sshcore::StoreData restored;
  Check(sshcore::ParseStore(sshcore::SerializeStore(data), &restored) &&
            restored.hosts.size() == 1 &&
            restored.hosts[0].updated_at == now_ts - 300 &&
            restored.commands.size() == 1 &&
            restored.commands[0].updated_at == now_ts - 200 &&
            restored.tombstones.size() == 1 &&
            restored.tombstones[0].id == "dead1" &&
            restored.tombstones[0].kind == "host",
        "updated_at tombstone roundtrip");
  // 老库无 tombstones/updated_at 默认空/0
  sshcore::StoreData legacy;
  Check(sshcore::ParseStore("{\"hosts\":[]}", &legacy) &&
            legacy.tombstones.empty(),
        "legacy store no tombstones ok");
}

void TestAudit7Core() {
  const long long now = 1800000000LL;
  // config 叠加面钉死：ssh 全项、scp 无 RemoteCommand、
  // jump 空钉 ProxyJump=none、表单跳板不误伤、key 钉 IdentityAgent
  sshcore::SshHost h;
  h.id = "h1"; h.name = "n"; h.host = "example.com"; h.port = 22;
  h.user = "alice"; h.auth_mode = "key";
  h.identity_file = "C:\\keys\\id";
  const auto ssh_args = sshcore::BuildSshArgs("ssh.exe", h);
  for (const char* opt : {"PermitLocalCommand=no", "ForwardX11=no",
                          "ForwardX11Trusted=no", "ControlMaster=no",
                          "ClearAllForwardings=no",
                          "CanonicalizeHostname=no", "RemoteCommand=none",
                          "ProxyCommand=none", "ProxyJump=none",
                          "IdentityAgent=none"}) {
    Check(ArgvHas(ssh_args, opt), opt);
  }
  const auto scp_args = sshcore::BuildScpUploadArgs(
      "scp.exe", h, {"C:\\tmp\\a.txt"}, "");
  Check(ArgvHas(scp_args, "PermitLocalCommand=no") &&
            !ArgvHas(scp_args, "RemoteCommand=none"),
        "scp pins without RemoteCommand");
  sshcore::SshHost hj = h;
  hj.jump = "bastion.example.com";
  const auto jump_args = sshcore::BuildSshArgs("ssh.exe", hj);
  auto idx_of = [](const std::vector<std::string>& v, const std::string& x) {
    for (size_t i = 0; i < v.size(); ++i) {
      if (v[i] == x) return static_cast<int>(i);
    }
    return -1;
  };
  const int pj_idx = idx_of(jump_args, "ProxyJump=bastion.example.com");
  const int pc_idx = idx_of(jump_args, "ProxyCommand=none");
  Check(pj_idx >= 0 && pc_idx >= 0 && pj_idx < pc_idx &&
            !ArgvHas(jump_args, "ProxyJump=none"),
        "form jump precedes ProxyCommand=none");
  sshcore::SshHost hp = h;
  hp.auth_mode = "password";
  Check(!ArgvHas(sshcore::BuildSshArgs("ssh.exe", hp),
                 "IdentityAgent=none"),
        "password mode no IdentityAgent pin");
  // 墓碑统一入口：去重/过期/超限丢最旧
  std::vector<sshcore::Tombstone> tombs;
  sshcore::AddTombstone(&tombs, "host", "a", now - 10, now);
  sshcore::AddTombstone(&tombs, "host", "a", now - 5, now);
  sshcore::AddTombstone(&tombs, "command", "a", now - 5, now);
  Check(tombs.size() == 2, "tombstone dedup by kind+id");
  sshcore::AddTombstone(&tombs, "host", "old",
                        now - sshcore::kTombstoneRetentionSec - 1, now);
  Check(tombs.size() == 2, "tombstone expired dropped");
  std::vector<sshcore::Tombstone> many;
  for (size_t i = 0; i < sshcore::kMaxTombstones + 5; ++i) {
    many.push_back(sshcore::Tombstone{
        "id" + std::to_string(i), now - 10000 + static_cast<long long>(i),
        "host"});
  }
  const auto pruned = sshcore::PruneTombstones(&many, now);
  Check(many.size() == sshcore::kMaxTombstones &&
            pruned.dropped_oldest == 5,
        "tombstone over cap drops oldest counted");
  // 未来时间戳钳制 + ParseStore 入站钳制/超限墓碑自愈
  Check(sshcore::ClampFutureTimestamp(now + 99999, now) == now + 300,
        "future timestamp clamped");
  Check(sshcore::ClampFutureTimestamp(now + 100, now) == now + 100,
        "near future within slack kept");
  sshcore::StoreData parsed;
  bool had_tombs = true;
  Check(sshcore::ParseStore(
            "{\"hosts\":[{\"id\":\"x\",\"name\":\"n\","
            "\"host\":\"example.com\",\"updated_at\":4102444800}]}",
            &parsed, now, &had_tombs) &&
            parsed.hosts[0].updated_at == now + 300 && !had_tombs,
        "parse store clamps future, reports missing tombstones");
  std::string big = "{\"hosts\":[],\"tombstones\":[";
  for (size_t i = 0; i < sshcore::kMaxTombstones + 10; ++i) {
    if (i) big += ",";
    big += "{\"id\":\"t" + std::to_string(i) +
           "\",\"deleted_at\":" +
           std::to_string(now - 10000 + static_cast<long long>(i)) +
           ",\"kind\":\"host\"}";
  }
  big += "]}";
  Check(sshcore::ParseStore(big, &parsed, now) &&
            parsed.tombstones.size() == sshcore::kMaxTombstones,
        "parse store over-cap tombstones self-heals");
  // id 字符集
  Check(sshcore::IsValidSyncId("abc-123_X.y"), "sync id ok");
  Check(!sshcore::IsValidSyncId("a/b"), "sync id slash rejected");
  Check(!sshcore::IsValidSyncId(""), "sync id empty rejected");
  Check(!sshcore::IsValidSyncId(std::string(129, 'a')),
        "sync id too long rejected");
  // 净化 UTF-16 封顶 240：星平面字符每字 2 单元
  std::string astral;
  for (int i = 0; i < 200; ++i) astral += "\xF0\x9F\x98\x80";
  astral += ".txt";
  const std::string clean = sshcore::SanitizeLocalFileName(astral);
  // 118 个星平面字 (236 单元) + .txt (4) = 240
  Check(clean.size() == 118 * 4 + 4, "sanitize utf16 unit cap 240");
  // 版本标记锚定
  Check(sshcore::IsSftpVersionMarker("SFTP protocol version 3"),
        "version marker ok");
  Check(!sshcore::IsSftpVersionMarker("SFTP protocol version x"),
        "version marker forged name rejected");
  Check(!sshcore::IsSftpVersionMarker("SFTP protocol version 3x"),
        "version marker trailing junk rejected");
  Check(!sshcore::IsSftpVersionMarker("SFTP protocol version "),
        "version marker empty rejected");
  // Askpass 密码提示判定：PAM 括号边界、邮箱用户名、IPv6、跳板机泛化防误填
  Check(sshcore::IsAskpassPasswordPrompt(
            "alice@10.0.0.5's password: ", "alice@10.0.0.5:22", false),
        "askpass standard password prompt");
  Check(sshcore::IsAskpassPasswordPrompt(
            "(alice@10.0.0.5) Password: ", "alice@10.0.0.5:22", true),
        "askpass PAM keyboard-interactive parenthesized prompt");
  Check(sshcore::IsAskpassPasswordPrompt(
            "alice@corp.com@10.0.0.5's password: ",
            "alice@corp.com@10.0.0.5:2222", true),
        "askpass email username with multiple @");
  Check(sshcore::IsAskpassPasswordPrompt(
            "(alice@corp.com@[2001:db8::1]) Password: ",
            "alice@corp.com@[2001:db8::1]:22", true),
        "askpass PAM email username + ipv6");
  Check(!sshcore::IsAskpassPasswordPrompt(
            "alice@10.0.0.5.evil.com's password: ", "alice@10.0.0.5:22", true),
        "askpass host prefix spoof rejected");
  Check(!sshcore::IsAskpassPasswordPrompt(
            "Password: ", "alice@10.0.0.5:22", true),
        "askpass generic Password rejected with ProxyJump");
  Check(sshcore::IsAskpassPasswordPrompt(
            "Password: ", "alice@10.0.0.5:22", false),
        "askpass generic Password allowed without ProxyJump");
  Check(!sshcore::IsAskpassPasswordPrompt(
            "Enter passphrase for key '/id_ed25519': ", "alice@10.0.0.5:22",
            false),
        "askpass passphrase rejected");
  Check(!sshcore::IsAskpassPasswordPrompt(
            "Verification code (OTP): ", "alice@10.0.0.5:22", false),
        "askpass OTP rejected");
  // 终端协议自动应答判定：隔离 ConPTY/xterm 自动回送的 CPR/DA/Focus/OSC/DCS，
  // 防止自动登录启动命令被误判为「手动输入」而取消。
  Check(sshcore::IsTerminalProtocolReply("\x1b[1;1R"), "CPR reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[24;80R\x1b[?1;2c"),
        "chained CPR + DA1 reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[?62;1;2;6;22c"), "DA1 reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[>0;276;0c"), "DA2 reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[0n"), "DSR reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[I") &&
            sshcore::IsTerminalProtocolReply("\x1b[O"),
        "Focus In/Out reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[?2004;1$y"), "DECRPM reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b[8;24;80t"), "XTWINOPS reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b]11;rgb:1111/1414/1919\x1b\\"),
        "OSC 11 ST reply");
  Check(sshcore::IsTerminalProtocolReply("\x1b]10;rgb:eeee/eeee/eeee\x07"),
        "OSC 10 BEL reply");
  Check(sshcore::IsTerminalProtocolReply("\x1bP>|xterm.js(5.5.0)\x1b\\"),
        "DCS XTVERSION reply");
  Check(!sshcore::IsTerminalProtocolReply(""), "empty is not reply");
  Check(!sshcore::IsTerminalProtocolReply("a"), "plain char is manual");
  Check(!sshcore::IsTerminalProtocolReply("\r"), "enter is manual");
  Check(!sshcore::IsTerminalProtocolReply("\x03"), "Ctrl+C is manual");
  Check(!sshcore::IsTerminalProtocolReply("\x1b"), "bare ESC is manual");
  Check(!sshcore::IsTerminalProtocolReply("\x1b[A"), "arrow up is manual");
  Check(!sshcore::IsTerminalProtocolReply("\x1b[200~ls\x1b[201~"),
        "bracketed paste is manual");
  Check(!sshcore::IsTerminalProtocolReply("\x1b[1;1Rls"),
        "mixed reply + manual text is manual");
}

int main() {
  TestValidation();
  TestArgv();
  TestQuoting();
  TestStoreJson();
  TestStartupCommands();
  TestMisc();
  TestStoreGuard();
  TestCommonCommands();
  TestSftp();
  TestBenchmarkRound();
  TestAudit6Core();
  TestAudit7Core();
  std::printf("test_ssh_core: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}
