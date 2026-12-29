// deskTerm 私钥端到端加密同步测试：加密往返 / 错口令 / 篡改密文与
// AAD 字段 / KDF 降级拒绝 / 版本向量 / 冲突保留两份+合并 / 离线队列
// 防抖退避 / 新设备拉取恢复 / 持久化状态不含口令与明文。
// 真 crypto（Argon2id 仓库实现 + 平台 AES-256-GCM），fake 传输模拟
// 服务端 revision 前置条件。Linux 可真跑：
//   for f in argon2 core encoding ref blake2/blake2b; do
//     gcc -DARGON2_NO_THREADS -I native/third_party/argon2/include
//       -I native/third_party/argon2/src
//       -c native/third_party/argon2/src/$f.c -o /tmp/$(basename $f).o; done
//   g++ -std=c++17 -DARGON2_NO_THREADS -I native/src
//     -I native/third_party/argon2/include
//     native/tests/test_ssh_sync.cpp native/src/ssh_sync.cpp
//     /tmp/argon2.o /tmp/core.o /tmp/encoding.o /tmp/ref.o /tmp/blake2b.o
//     -lcrypto -o /tmp/t && /tmp/t
#include "ssh_sync.h"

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

using namespace sshsync;

const char* kPassphrase = "correct horse battery staple";
const char* kDeviceA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
const char* kDeviceB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
// 测试用快速但合规的 KDF（下限 m=19MiB,t=2），生产默认 64MiB,t=3,p=2。
KdfParams FastKdf() {
  KdfParams k;
  k.time_cost = 2;
  k.memory_kib = 19456;
  k.parallelism = 1;
  return k;
}

Bundle SampleBundle(const std::string& host_name, const std::string& key_body) {
  Bundle b;
  sshcore::SshHost h;
  h.id = "0123456789abcdef0123456789abcdef";
  h.name = host_name;
  h.host = "example.com";
  h.port = 22;
  h.user = "alice";
  const std::string key_name = MakeBundleKeyName(
      "C:\\Users\\alice\\.ssh\\id_ed25519", key_body);
  h.identity_file = std::string(kBundleKeyPrefix) + key_name;
  h.last_connected = 1766000000LL;
  b.store.hosts.push_back(h);
  b.keys.push_back(KeyFile{key_name, key_body});
  return b;
}

const char* kFakeKeyA =
    "-----BEGIN OPENSSH PRIVATE KEY-----\nFAKE-KEY-A\n"
    "-----END OPENSSH PRIVATE KEY-----\n";
const char* kFakeKeyB =
    "-----BEGIN OPENSSH PRIVATE KEY-----\nFAKE-KEY-B\n"
    "-----END OPENSSH PRIVATE KEY-----\n";

// 模拟服务端：存不透明信封 + revision 前置条件，可切离线/鉴权失败。
struct FakeServer : ITransport {
  bool online = true;
  bool auth_ok = true;
  std::string envelope;
  std::string revision;
  int revision_counter = 0;
  int upload_count = 0;

  SyncError Gate() const {
    if (!online) return SyncError::Network;
    if (!auth_ok) return SyncError::Unauthorized;
    return SyncError::Ok;
  }
  SyncError ListMeta(RemoteMeta* out) override {
    const SyncError g = Gate();
    if (g != SyncError::Ok) return g;
    if (envelope.empty()) {
      *out = RemoteMeta{};
      return SyncError::Ok;
    }
    EnvelopeMeta meta;
    if (ParseEnvelopeMeta(envelope, &meta) != SyncError::Ok) {
      return SyncError::ServerError;
    }
    out->exists = true;
    out->revision = revision;
    out->device_id = meta.device_id;
    out->vv = meta.vv;
    out->updated_at = meta.updated_at;
    out->size = static_cast<long long>(envelope.size());
    return SyncError::Ok;
  }
  SyncError Download(std::string* env_out, RemoteMeta* meta_out) override {
    const SyncError g = Gate();
    if (g != SyncError::Ok) return g;
    if (envelope.empty()) return SyncError::ServerError;
    *env_out = envelope;
    return ListMeta(meta_out);
  }
  SyncError Upload(const std::string& env, const std::string& base_revision,
                   RemoteMeta* meta_out) override {
    const SyncError g = Gate();
    if (g != SyncError::Ok) return g;
    if (envelope.empty()) {
      if (!base_revision.empty()) return SyncError::Conflict;
    } else if (base_revision != revision) {
      return SyncError::Conflict;
    }
    envelope = env;
    revision = "rev-" + std::to_string(++revision_counter);
    ++upload_count;
    return ListMeta(meta_out);
  }
  SyncError Delete(const std::string& base_revision) override {
    const SyncError g = Gate();
    if (g != SyncError::Ok) return g;
    if (!envelope.empty() && base_revision != revision) {
      return SyncError::Conflict;
    }
    envelope.clear();
    revision.clear();
    return SyncError::Ok;
  }
};

struct FakeDevice {
  Bundle local;
  Bundle applied;
  bool has_applied = false;
  int apply_count = 0;
  bool keys_present = true;   // 模拟 ssh_keys\ 托管副本在/被删
  bool collect_ok = true;     // 模拟私钥读不出整包采集失败
  PersistedState persisted;
  std::string conflict_copy;

  SyncEngine::CollectFn Collect() {
    return [this](Bundle* out, std::string* err) {
      if (!collect_ok) {
        if (err) *err = "私钥文件读不出，已取消同步";
        return false;
      }
      *out = local;
      return true;
    };
  }
  SyncEngine::ApplyFn Apply() {
    return [this](const Bundle& b, bool, std::string*) {
      applied = b;
      local = b;  // 模拟恢复后本地即远端内容
      has_applied = true;
      ++apply_count;
      keys_present = true;  // 恢复重建托管副本
      return true;
    };
  }
  SyncEngine::LocalKeysPresentFn LocalKeysPresent() {
    return [this](std::string* err) {
      if (!keys_present && err) *err = "主机私钥文件缺失或损坏";
      return keys_present;
    };
  }
  SyncEngine::PersistFn Persist() {
    return [this](const PersistedState& s) { persisted = s; };
  }
  SyncEngine::ConflictCopyFn ConflictCopy() {
    return [this](const std::string& env) { conflict_copy = env; };
  }
};

PersistedState DeviceState(const char* device_id) {
  PersistedState s;
  s.enabled = true;
  s.device_id = device_id;
  return s;
}

void TestShaAndBundle() {
  Check(Sha256Hex("abc") ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "sha256 known vector");
  Check(Sha256Hex("") ==
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        "sha256 empty vector");

  Bundle b = SampleBundle("示例服务器", kFakeKeyA);
  std::string err;
  Check(ValidateBundle(b, &err), "sample bundle valid");
  const std::string json = SerializeBundle(b);
  Bundle back;
  Check(ParseBundle(json, &back, &err), "bundle roundtrip parses");
  Check(back.store.hosts.size() == 1 && back.keys.size() == 1,
        "bundle roundtrip counts");
  if (back.keys.size() == 1) {
    Check(back.keys[0].content == kFakeKeyA, "bundle key content roundtrip");
  }
  // 清单哈希篡改 → 拒绝
  std::string tampered = json;
  const size_t pos = tampered.find("FAKE");
  Check(pos == std::string::npos, "bundle json carries no plaintext key");
  std::string bad_sha = json;
  const size_t sha_pos = bad_sha.find("\"sha256\":\"");
  bad_sha[sha_pos + 10] = bad_sha[sha_pos + 10] == 'a' ? 'b' : 'a';
  Bundle dummy;
  Check(!ParseBundle(bad_sha, &dummy, &err), "bundle sha tamper rejected");
  // 路径穿越名拒绝
  Check(!IsValidKeyName("../evil"), "key name traversal rejected");
  Check(!IsValidKeyName("a/b"), "key name slash rejected");
  Check(!IsValidKeyName(".."), "key name dotdot rejected");
  Check(IsValidKeyName("id_ed25519-1a2b3c4d"), "key name ok");
  // 绝对路径引用拒绝（包内只能是 bundle:// 标记）
  Bundle abs = b;
  abs.store.hosts[0].identity_file = "C:\\Users\\alice\\.ssh\\id_ed25519";
  Check(!ValidateBundle(abs, &err), "absolute identity path rejected");
  WipeBundle(&b);
  WipeBundle(&back);

  // 自动命令随包往返；老包缺字段默认空；超限命令整包拒绝
  Bundle with_cmd = SampleBundle("示例服务器", kFakeKeyA);
  with_cmd.store.hosts[0].startup_commands = "cd /srv/app\ntmux attach";
  with_cmd.store.hosts[0].startup_enabled = false;
  Check(ValidateBundle(with_cmd, &err), "bundle startup valid");
  Bundle cmd_back;
  Check(ParseBundle(SerializeBundle(with_cmd), &cmd_back, &err) &&
            cmd_back.store.hosts.size() == 1 &&
            cmd_back.store.hosts[0].startup_commands ==
                with_cmd.store.hosts[0].startup_commands &&
            !cmd_back.store.hosts[0].startup_enabled,
        "bundle startup roundtrip");
  Bundle legacy = SampleBundle("示例服务器", kFakeKeyA);
  Bundle legacy_back;
  Check(ParseBundle(SerializeBundle(legacy), &legacy_back, &err) &&
            legacy_back.store.hosts.size() == 1 &&
            legacy_back.store.hosts[0].startup_commands.empty(),
        "bundle legacy no startup field ok");
  Bundle bad_cmd = SampleBundle("示例服务器", kFakeKeyA);
  bad_cmd.store.hosts[0].startup_commands = std::string(2000, 'x');
  Check(!ValidateBundle(bad_cmd, &err), "bundle startup oversize rejected");
  WipeBundle(&with_cmd);
  WipeBundle(&cmd_back);
  WipeBundle(&legacy);
  WipeBundle(&legacy_back);
  WipeBundle(&bad_cmd);
}

void TestVersionVector() {
  VersionVector a, b;
  Check(ParseVersionVector(std::string(kDeviceA) + ":3," + kDeviceB + ":1",
                           &a),
        "vv parse");
  Check(SerializeVersionVector(a) ==
            std::string(kDeviceA) + ":3," + kDeviceB + ":1",
        "vv serialize canonical");
  Check(!ParseVersionVector("xyz:1", &b), "vv bad device rejected");
  Check(!ParseVersionVector(std::string(kDeviceA) + ":x", &b),
        "vv bad counter rejected");
  Check(!ParseVersionVector(std::string(kDeviceA) + ":1,", &b),
        "vv trailing comma rejected");
  VersionVector empty;
  Check(CompareVersionVectors(a, a) == VvRelation::Equal, "vv equal");
  Check(CompareVersionVectors(a, empty) == VvRelation::Dominates,
        "vv dominates empty");
  Check(CompareVersionVectors(empty, a) == VvRelation::Dominated,
        "vv dominated by nonempty");
  VersionVector c;
  c[kDeviceA] = 4;
  VersionVector d;
  d[kDeviceA] = 3;
  d[kDeviceB] = 2;
  Check(CompareVersionVectors(c, d) == VvRelation::Concurrent,
        "vv concurrent");
  const VersionVector merged = MergeVersionVectors(c, d);
  Check(merged.at(kDeviceA) == 4 && merged.at(kDeviceB) == 2, "vv merge max");
}

void TestCryptoRoundtrip(ICrypto* crypto) {
  Bundle b = SampleBundle("示例服务器", kFakeKeyA);
  EnvelopeMeta meta;
  meta.kdf = FastKdf();
  meta.device_id = kDeviceA;
  meta.vv[kDeviceA] = 1;
  meta.updated_at = 1766000000LL;
  std::string envelope, err;
  Check(EncryptBundle(b, kPassphrase, meta, crypto, &envelope, &err) ==
            SyncError::Ok,
        "encrypt ok");
  Check(envelope.find("FAKE-KEY") == std::string::npos,
        "envelope carries no plaintext key");
  Check(envelope.find("example.com") == std::string::npos,
        "envelope carries no plaintext host");
  Check(envelope.find(kPassphrase) == std::string::npos,
        "envelope carries no passphrase");

  Bundle back;
  EnvelopeMeta back_meta;
  Check(DecryptEnvelope(envelope, kPassphrase, crypto, &back, &back_meta,
                        &err) == SyncError::Ok,
        "decrypt roundtrip ok");
  Check(back.keys.size() == 1 && back.keys[0].content == kFakeKeyA,
        "decrypt key content matches");
  Check(back_meta.device_id == kDeviceA && back_meta.vv.at(kDeviceA) == 1,
        "decrypt meta matches");
  WipeBundle(&back);

  // 错口令
  Bundle dummy;
  Check(DecryptEnvelope(envelope, "wrong passphrase entirely", crypto,
                        &dummy, nullptr, &err) ==
            SyncError::WrongPassphraseOrTampered,
        "wrong passphrase rejected");
  // 短口令拒绝加密
  std::string env2;
  Check(EncryptBundle(b, "short", meta, crypto, &env2, &err) ==
            SyncError::Locked,
        "short passphrase rejected");

  // 篡改密文一位
  std::string tampered = envelope;
  const size_t ct_pos = tampered.find("\"ciphertext\":\"");
  Check(ct_pos != std::string::npos, "ciphertext field present");
  char& ch = tampered[ct_pos + 20];
  ch = ch == 'A' ? 'B' : 'A';
  Check(DecryptEnvelope(tampered, kPassphrase, crypto, &dummy, nullptr,
                        &err) == SyncError::WrongPassphraseOrTampered,
        "tampered ciphertext rejected");

  // 篡改 AAD 字段（vv 冒充更新版本）→ tag 失败
  std::string tampered_vv = envelope;
  const size_t vv_pos = tampered_vv.find(std::string(kDeviceA) + ":1");
  Check(vv_pos != std::string::npos, "vv field present");
  tampered_vv[vv_pos + 33] = '9';
  Check(DecryptEnvelope(tampered_vv, kPassphrase, crypto, &dummy, nullptr,
                        &err) == SyncError::WrongPassphraseOrTampered,
        "tampered vv (AAD) rejected");

  // KDF 降级：把 memory_kib 改小 → 下限拒绝（先于解密）
  std::string downgraded = envelope;
  const size_t mem_pos = downgraded.find("\"memory_kib\":19456");
  Check(mem_pos != std::string::npos, "kdf field present");
  downgraded.replace(mem_pos, 18, "\"memory_kib\":1024 ");
  Check(DecryptEnvelope(downgraded, kPassphrase, crypto, &dummy, nullptr,
                        &err) == SyncError::KdfTooWeak,
        "kdf downgrade rejected");

  // PBKDF2 解密兼容路径
  EnvelopeMeta pb_meta = meta;
  pb_meta.kdf.algo = "pbkdf2";
  pb_meta.kdf.iterations = 600000;
  std::string pb_env;
  Check(EncryptBundle(b, kPassphrase, pb_meta, crypto, &pb_env, &err) ==
            SyncError::Ok,
        "pbkdf2 encrypt ok");
  Bundle pb_back;
  Check(DecryptEnvelope(pb_env, kPassphrase, crypto, &pb_back, nullptr,
                        &err) == SyncError::Ok &&
            pb_back.keys.size() == 1,
        "pbkdf2 decrypt roundtrip");
  WipeBundle(&pb_back);
  WipeBundle(&b);
}

void TestMergeBundles() {
  Bundle local = SampleBundle("本地主机", kFakeKeyA);
  Bundle remote = SampleBundle("远端主机", kFakeKeyB);
  // 远端多一台主机
  sshcore::SshHost extra;
  extra.id = "ffffffffffffffffffffffffffffffff";
  extra.name = "远端独有";
  extra.host = "db.example.com";
  remote.store.hosts.push_back(extra);
  const Bundle merged = MergeBundles(local, remote, kDeviceB);
  // 同 id 内容不同且 updated_at 均未记录（无法判定）：保留两份
  // （本地 + 远端 (cloud) 份）+ 远端独有 = 3，不静默覆盖。
  Check(merged.store.hosts.size() == 3, "merge hosts union keep both");
  // 同名不同钥（同源文件名、不同内容 → MakeBundleKeyName 哈希后缀不同，
  // 故两把钥都在）。
  Check(merged.keys.size() == 2, "merge keys both kept");
  std::string err;
  Check(ValidateBundle(merged, &err), "merged bundle valid");

  // 同名同内容 → 一把；同名不同内容 → 改名保留两份
  Bundle l2 = SampleBundle("h", kFakeKeyA);
  Bundle r2 = l2;
  r2.keys[0].content = kFakeKeyB;  // 强制同名不同内容
  const Bundle m2 = MergeBundles(l2, r2, kDeviceB);
  Check(m2.keys.size() == 2, "same-name different key both kept");
  bool has_conflict_name = false;
  for (const KeyFile& k : m2.keys) {
    if (k.name.find("-conflict-") != std::string::npos) {
      has_conflict_name = true;
    }
  }
  Check(has_conflict_name, "conflict key renamed");
  Check(ValidateBundle(m2, &err), "renamed merge valid");
  // 常用命令合并：并集 + 同 id 不同内容保留双方
  Bundle cl = SampleBundle("h", kFakeKeyA);
  Bundle cr = SampleBundle("h", kFakeKeyA);
  cl.store.commands = {{"c1", "本地", "ls"}, {"c2", "相同", "pwd"}};
  cr.store.commands = {{"c1", "云端改", "ls -la"}, {"c2", "相同", "pwd"},
                       {"c3", "云端独有", "df -h"}};
  const Bundle cm = MergeBundles(cl, cr, kDeviceB);
  Check(cm.store.commands.size() == 4, "merge commands union+conflict kept");
  bool has_cloud_copy = false, has_remote_only = false;
  for (const auto& c : cm.store.commands) {
    if (c.name.find("(cloud)") != std::string::npos) has_cloud_copy = true;
    if (c.id == "c3") has_remote_only = true;
  }
  Check(has_cloud_copy && has_remote_only, "merge commands copies present");
  Check(ValidateBundle(cm, &err), "merged commands bundle valid");
  // 非法命令进包校验拒绝
  Bundle badb = SampleBundle("h", kFakeKeyA);
  badb.store.commands = {{"x", "n", "ls\nrm"}};
  Check(!ValidateBundle(badb, &err), "bundle invalid command rejected");
}


void TestEngineSyncAndRestore(ICrypto* crypto) {
  FakeServer server;
  FakeDevice dev_a;
  dev_a.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine_a(crypto, &server, dev_a.Collect(), dev_a.Apply(),
                      dev_a.Persist(), dev_a.ConflictCopy());
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();
  engine_a.SetConfig(cfg);
  PersistedState state_a = DeviceState(kDeviceA);
  state_a.enabled = false;  // 默认关
  engine_a.RestoreState(state_a);
  Check(engine_a.state() == SyncState::Disabled, "default disabled");
  Check(engine_a.Unlock(kPassphrase) == SyncError::Ok, "unlock ok");
  engine_a.NotifyLocalChanged(1000);
  Check(engine_a.Tick(100000) == SyncError::Disabled,
        "disabled tick does not upload");
  Check(server.upload_count == 0, "disabled no upload");

  engine_a.SetEnabled(true);
  // 防抖：变更后 5 秒内不传，到期才传
  engine_a.NotifyLocalChanged(10000);
  Check(engine_a.state() == SyncState::Pending, "pending after change");
  Check(engine_a.Tick(14999) == SyncError::Ok && server.upload_count == 0,
        "debounce holds upload");
  Check(engine_a.Tick(15000) == SyncError::Ok && server.upload_count == 1,
        "debounce expiry uploads");
  Check(engine_a.state() == SyncState::Synced, "synced after upload");
  Check(!dev_a.persisted.dirty, "dirty cleared after upload");
  // 持久化状态不含口令/私钥/主机明文
  const std::string state_json = SerializePersistedState(dev_a.persisted);
  Check(state_json.find(kPassphrase) == std::string::npos &&
            state_json.find("FAKE-KEY") == std::string::npos &&
            state_json.find("example.com") == std::string::npos,
        "persisted state carries no secrets");
  PersistedState reparsed;
  Check(ParsePersistedState(state_json, &reparsed) &&
            reparsed.device_id == kDeviceA && reparsed.enabled,
        "persisted state roundtrip");

  // 新设备拉取恢复
  FakeDevice dev_b;
  SyncEngine engine_b(crypto, &server, dev_b.Collect(), dev_b.Apply(),
                      dev_b.Persist(), dev_b.ConflictCopy());
  engine_b.SetConfig(cfg);
  engine_b.RestoreState(DeviceState(kDeviceB));
  Check(engine_b.Unlock("wrong passphrase entirely") == SyncError::Ok,
        "unlock accepts any long passphrase");
  Check(engine_b.PullNow(20000) == SyncError::WrongPassphraseOrTampered,
        "pull with wrong passphrase fails");
  Check(engine_b.state() == SyncState::Failed, "wrong passphrase failed state");
  Check(!dev_b.has_applied, "wrong passphrase applies nothing");
  engine_b.Unlock(kPassphrase);
  Check(engine_b.PullNow(21000) == SyncError::Ok, "new device pull ok");
  Check(dev_b.has_applied && dev_b.applied.keys.size() == 1 &&
            dev_b.applied.keys[0].content == kFakeKeyA,
        "new device restored key");
  Check(engine_b.state() == SyncState::Synced, "new device synced");
}

void TestEngineOfflineQueue(ICrypto* crypto) {
  FakeServer server;
  server.online = false;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                    dev.Persist(), dev.ConflictCopy());
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();
  engine.SetConfig(cfg);
  engine.RestoreState(DeviceState(kDeviceA));
  engine.Unlock(kPassphrase);
  engine.NotifyLocalChanged(0);
  Check(engine.Tick(5000) == SyncError::Network, "offline tick network error");
  Check(engine.state() == SyncState::Pending, "offline stays pending");
  Check(dev.persisted.dirty && dev.persisted.attempts == 1 &&
            dev.persisted.next_retry_ms == 10000,
        "offline queue persisted with backoff");
  // 退避未到期不重试
  Check(engine.Tick(9999) == SyncError::Ok, "backoff holds retry");
  // 恢复在线后退避到期自动补传
  server.online = true;
  Check(engine.Tick(10000) == SyncError::Ok && server.upload_count == 1,
        "offline queue drains when back online");
  Check(engine.state() == SyncState::Synced && !dev.persisted.dirty,
        "queue cleared after drain");

  // 鉴权失效：停自动重试进 Failed，dirty 保留
  server.auth_ok = false;
  engine.NotifyLocalChanged(20000);
  Check(engine.Tick(25000) == SyncError::Unauthorized, "auth failure surfaced");
  Check(engine.state() == SyncState::Failed, "auth failure failed state");
  Check(dev.persisted.dirty, "auth failure keeps dirty queue");
}

void TestEngineConflict(ICrypto* crypto) {
  FakeServer server;
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();

  FakeDevice dev_a;
  dev_a.local = SampleBundle("A 的主机", kFakeKeyA);
  SyncEngine engine_a(crypto, &server, dev_a.Collect(), dev_a.Apply(),
                      dev_a.Persist(), dev_a.ConflictCopy());
  engine_a.SetConfig(cfg);
  engine_a.RestoreState(DeviceState(kDeviceA));
  engine_a.Unlock(kPassphrase);
  engine_a.NotifyLocalChanged(0);
  Check(engine_a.Tick(5000) == SyncError::Ok, "device A initial upload");

  // 设备 B 从未同步过，本地有自己的修改 → 并发冲突，保留两份
  FakeDevice dev_b;
  dev_b.local = SampleBundle("B 的主机", kFakeKeyB);
  sshcore::SshHost extra;
  extra.id = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
  extra.name = "B 独有";
  extra.host = "db.example.com";
  dev_b.local.store.hosts.push_back(extra);
  SyncEngine engine_b(crypto, &server, dev_b.Collect(), dev_b.Apply(),
                      dev_b.Persist(), dev_b.ConflictCopy());
  engine_b.SetConfig(cfg);
  engine_b.RestoreState(DeviceState(kDeviceB));
  engine_b.Unlock(kPassphrase);
  engine_b.NotifyLocalChanged(10000);
  Check(engine_b.Tick(15000) == SyncError::Conflict,
        "concurrent edits conflict");
  Check(engine_b.state() == SyncState::Conflict, "conflict state");
  Check(!dev_b.conflict_copy.empty(), "remote conflict copy retained");
  Check(dev_b.conflict_copy.find("FAKE-KEY") == std::string::npos,
        "conflict copy is ciphertext only");
  Check(dev_b.local.store.hosts.size() == 2,
        "local data untouched during conflict");

  // 合并解决：两边主机都在、两把钥都在、上传成功
  Check(engine_b.ResolveConflict(ConflictStrategy::Merge, 20000) ==
            SyncError::Ok,
        "merge resolve ok");
  Check(engine_b.state() == SyncState::Synced, "synced after merge");
  Check(dev_b.applied.store.hosts.size() == 3, "merged hosts applied");
  Check(dev_b.applied.keys.size() == 2, "merged keys both kept");

  // 设备 A 再同步：远端支配 → 拉取合并结果
  Check(engine_a.SyncNow(30000) == SyncError::Ok, "device A pulls merged");
  Check(dev_a.applied.store.hosts.size() == 3, "device A got merged hosts");
  Check(dev_a.applied.keys.size() == 2, "device A got both keys");
}

void TestVerifyRemotePassphrase(ICrypto* crypto) {
  FakeServer server;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                    dev.Persist(), dev.ConflictCopy());
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();
  engine.SetConfig(cfg);
  engine.RestoreState(DeviceState(kDeviceA));

  // 云端无数据：候选口令即首次设置，remote_exists=false。
  bool exists = true;
  Check(engine.VerifyRemotePassphrase(kPassphrase, &exists) ==
                SyncError::Ok &&
            !exists,
        "verify with empty remote is first setup");
  Check(engine.VerifyRemotePassphrase("short", &exists) ==
            SyncError::Locked,
        "verify rejects short passphrase");

  // 先正常上传一份云端数据。
  Check(engine.Unlock(kPassphrase) == SyncError::Ok, "verify-test unlock");
  engine.NotifyLocalChanged(1000);
  Check(engine.SyncNow(2000) == SyncError::Ok, "verify-test upload");
  engine.Lock();

  // 错口令校验失败且不解锁、不应用、不改状态机（防错口令覆盖云端）。
  exists = false;
  Check(engine.VerifyRemotePassphrase("wrong passphrase entirely",
                                      &exists) ==
                SyncError::WrongPassphraseOrTampered &&
            exists,
        "verify wrong passphrase rejected");
  Check(!engine.unlocked() && !dev.has_applied,
        "verify wrong passphrase unlocks/applies nothing");
  Check(engine.state() == SyncState::Locked,
        "verify failure keeps locked state");

  // 正确口令校验通过，同样不自动解锁/应用。
  Check(engine.VerifyRemotePassphrase(kPassphrase, &exists) ==
                SyncError::Ok &&
            exists,
        "verify correct passphrase ok");
  Check(!engine.unlocked() && !dev.has_applied,
        "verify ok does not unlock or apply");

  // 401 原样上报，UI 据此停重试提示重新登录。
  server.auth_ok = false;
  Check(engine.VerifyRemotePassphrase(kPassphrase, &exists) ==
            SyncError::Unauthorized,
        "verify unauthorized propagates");
  server.auth_ok = true;
  server.online = false;
  Check(engine.VerifyRemotePassphrase(kPassphrase, &exists) ==
            SyncError::Network,
        "verify network propagates");
}

void TestAccountBinding(ICrypto* crypto) {
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();

  // 序列化往返含 account / needs_reconfirm（含需转义的账号字符）。
  PersistedState bound = DeviceState(kDeviceA);
  bound.account = "a\"b\\c@example.com";
  bound.needs_reconfirm = true;
  bound.enabled = false;
  bound.vv[kDeviceA] = 3;
  bound.base_revision = "rev-9";
  bound.dirty = true;
  PersistedState reparsed;
  Check(ParsePersistedState(SerializePersistedState(bound), &reparsed) &&
            reparsed.account == bound.account && reparsed.needs_reconfirm &&
            !reparsed.enabled,
        "persisted account roundtrip");
  // 待确认不变量：旧 vv/base_revision 不得随文件复活。
  Check(reparsed.vv.empty() && reparsed.base_revision.empty(),
        "needs_reconfirm clears vv/base_revision on parse");

  // 老状态文件无 account 且有同步历史：保守重置 + 待重新确认。
  const std::string legacy_json =
      "{\"version\":1,\"enabled\":true,\"device_id\":\"" +
      std::string(kDeviceA) + "\",\"vv\":\"" + kDeviceA +
      ":3\",\"base_revision\":\"rev-9\",\"dirty\":true,"
      "\"queued_at_ms\":100,\"attempts\":2,\"next_retry_ms\":200}";
  PersistedState legacy;
  Check(ParsePersistedState(legacy_json, &legacy) && legacy.needs_reconfirm &&
            !legacy.enabled && legacy.account.empty() && legacy.vv.empty() &&
            legacy.base_revision.empty() && !legacy.dirty &&
            legacy.attempts == 0 && legacy.next_retry_ms == 0,
        "legacy state without account is conservative");
  // 老文件无同步历史：等同全新状态，不要求重新确认。
  PersistedState legacy_fresh;
  Check(ParsePersistedState("{\"version\":1,\"enabled\":false}",
                            &legacy_fresh) &&
            !legacy_fresh.needs_reconfirm,
        "legacy state without history needs no reconfirm");

  // 换号重置 / 同一账号不重置 / 确认后绑定。
  FakeServer server;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                    dev.Persist(), dev.ConflictCopy());
  engine.SetConfig(cfg);
  PersistedState alice_state = DeviceState(kDeviceA);
  alice_state.account = "alice@example.com";
  alice_state.vv[kDeviceA] = 3;
  alice_state.base_revision = "rev-9";
  alice_state.dirty = true;
  alice_state.attempts = 2;
  alice_state.next_retry_ms = 999999;
  engine.RestoreState(alice_state);
  Check(!engine.SetCurrentAccount("alice@example.com"),
        "same account needs no reconfirm");
  Check(engine.persisted().enabled && engine.persisted().dirty &&
            engine.persisted().vv.at(kDeviceA) == 3 &&
            engine.persisted().base_revision == "rev-9",
        "same account keeps vv/base_revision/dirty");
  Check(engine.Unlock(kPassphrase) == SyncError::Ok, "alice unlock");
  // 登出只清口令，绑定状态保留；同账号再登录不重置。
  Check(!engine.SetCurrentAccount(""), "logout keeps binding");
  Check(!engine.unlocked() && engine.persisted().enabled &&
            engine.persisted().dirty &&
            engine.persisted().account == "alice@example.com",
        "logout clears passphrase only");
  Check(!engine.SetCurrentAccount("alice@example.com") &&
            engine.persisted().vv.at(kDeviceA) == 3,
        "same account relogin keeps state");
  Check(engine.Unlock(kPassphrase) == SyncError::Ok, "alice re-unlock");

  // 换号：重置 vv/base_revision/dirty/队列、关自动同步、清口令。
  Check(engine.SetCurrentAccount("bob@example.com"),
        "account switch needs reconfirm");
  Check(engine.needs_reconfirm() && !engine.persisted().enabled &&
            engine.persisted().account.empty() &&
            engine.persisted().vv.empty() &&
            engine.persisted().base_revision.empty() &&
            !engine.persisted().dirty && engine.persisted().attempts == 0 &&
            engine.persisted().next_retry_ms == 0 && !engine.unlocked(),
        "account switch resets sync state");
  Check(dev.persisted.needs_reconfirm && dev.persisted.account.empty(),
        "account switch reset persisted");
  // 待重新确认不自动上传：Tick/SyncNow 都被门禁拦下。
  Check(engine.Tick(1000000) == SyncError::Disabled &&
            server.upload_count == 0,
        "needs_reconfirm tick does not upload");
  // 无开关：确认账号后输入口令即绑定并自动同步。
  Check(engine.Unlock(kPassphrase) == SyncError::Ok,
        "unlock confirms account while reconfirm pending");
  Check(!engine.needs_reconfirm() &&
            engine.persisted().account == "bob@example.com" &&
            engine.persisted().enabled && engine.persisted().dirty,
        "reconfirm passphrase binds current account");
  Check(engine.SyncNow(1001000) == SyncError::Ok &&
            server.upload_count == 1 && !engine.persisted().dirty,
        "upload after reconfirm passphrase");
  Check(dev.persisted.account == "bob@example.com" &&
            !dev.persisted.needs_reconfirm,
        "bound account persisted");

  // 老文件引擎：恢复后对账当前账号仍待确认，确认后绑定。
  FakeServer legacy_server;
  FakeDevice legacy_dev;
  legacy_dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine legacy_engine(crypto, &legacy_server, legacy_dev.Collect(),
                           legacy_dev.Apply(), legacy_dev.Persist(),
                           legacy_dev.ConflictCopy());
  legacy_engine.SetConfig(cfg);
  legacy_engine.RestoreState(legacy);
  Check(legacy_engine.SetCurrentAccount("alice@example.com") &&
            legacy_engine.needs_reconfirm() &&
            !legacy_engine.persisted().enabled,
        "legacy engine stays reconfirm after account check");
  Check(legacy_engine.Tick(1000000) == SyncError::Disabled &&
            legacy_server.upload_count == 0,
        "legacy engine does not auto upload");
  Check(legacy_engine.Unlock(kPassphrase) == SyncError::Ok &&
            legacy_engine.persisted().account == "alice@example.com" &&
            legacy_engine.persisted().enabled &&
            !legacy_engine.needs_reconfirm(),
        "legacy passphrase binds current account");

  // 全新状态设口令即绑定自动同步；之后换号清口令并待确认。
  FakeDevice fresh_dev;
  fresh_dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine fresh_engine(crypto, &legacy_server, fresh_dev.Collect(),
                          fresh_dev.Apply(), fresh_dev.Persist(),
                          fresh_dev.ConflictCopy());
  fresh_engine.SetConfig(cfg);
  PersistedState fresh_state = DeviceState(kDeviceB);
  fresh_state.enabled = false;
  fresh_engine.RestoreState(fresh_state);
  Check(!fresh_engine.SetCurrentAccount("alice@example.com"),
        "fresh state needs no reconfirm");
  Check(fresh_engine.Unlock(kPassphrase) == SyncError::Ok, "fresh unlock");
  Check(fresh_engine.persisted().enabled &&
            fresh_engine.persisted().account == "alice@example.com",
        "fresh passphrase binds and auto-syncs");
  Check(fresh_engine.SetCurrentAccount("bob@example.com") &&
            fresh_engine.needs_reconfirm() && !fresh_engine.unlocked(),
        "account switch clears passphrase, needs confirm");
  Check(fresh_engine.Unlock(kPassphrase) == SyncError::Ok &&
            fresh_engine.persisted().account == "bob@example.com" &&
            fresh_engine.persisted().enabled,
        "passphrase for new account binds it");

  // 待重新确认时明确拉取恢复：成功后绑定当前账号并自动同步。
  FakeServer bob_server;
  FakeDevice bob_dev;
  bob_dev.local = SampleBundle("Bob 的主机", kFakeKeyB);
  SyncEngine bob_engine(crypto, &bob_server, bob_dev.Collect(),
                        bob_dev.Apply(), bob_dev.Persist(),
                        bob_dev.ConflictCopy());
  bob_engine.SetConfig(cfg);
  PersistedState bob_state = DeviceState(kDeviceB);
  bob_state.account = "bob@example.com";
  bob_engine.RestoreState(bob_state);
  bob_engine.SetCurrentAccount("bob@example.com");
  bob_engine.Unlock(kPassphrase);
  bob_engine.NotifyLocalChanged(0);
  Check(bob_engine.SyncNow(1000) == SyncError::Ok &&
            bob_server.upload_count == 1,
        "bob initial upload for pull test");

  FakeDevice pull_dev;
  SyncEngine pull_engine(crypto, &bob_server, pull_dev.Collect(),
                         pull_dev.Apply(), pull_dev.Persist(),
                         pull_dev.ConflictCopy());
  pull_engine.SetConfig(cfg);
  pull_engine.RestoreState(alice_state);  // 本地状态还绑着 alice
  Check(pull_engine.SetCurrentAccount("bob@example.com") &&
            pull_engine.needs_reconfirm(),
        "pull device switch needs reconfirm");
  Check(pull_engine.Unlock(kPassphrase) == SyncError::Ok,
        "pull device unlock");
  Check(pull_engine.PullNow(2000) == SyncError::Ok &&
            pull_dev.has_applied &&
            pull_engine.persisted().account == "bob@example.com" &&
            !pull_engine.needs_reconfirm() &&
            pull_engine.persisted().enabled,
        "explicit pull binds current account and auto-syncs");
}

// 私钥云端化 + 无开关自动同步：状态判定、登录+口令即开启、
// 首次设口令云端为空也上传、启动查云拉新钥、上传后托管回调、
// 换新私钥替换云端、存量迁移（已设口令开启/从未设不开启）。
void TestKeyCloudAutoSync(ICrypto* crypto) {
  Check(EvaluateKeyCloudAction(false, false, false, false) ==
            KeyCloudAction::NeedLogin,
        "key cloud: logged out local only");
  Check(EvaluateKeyCloudAction(true, false, false, false) ==
            KeyCloudAction::NeedUnlock,
        "key cloud: no passphrase local only");
  Check(EvaluateKeyCloudAction(true, false, false, true) ==
            KeyCloudAction::NeedReconfirm,
        "key cloud: reconfirm before passphrase");
  Check(EvaluateKeyCloudAction(true, false, true, false) ==
            KeyCloudAction::AutoUpload,
        "key cloud: login+passphrase auto uploads, no switch");

  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();

  // 首次设口令：云端为空、本地干净也要加密上传选好的私钥，
  // 上传成功触发托管回调（落 ssh_keys 并改指，平台层实现）。
  FakeServer server;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                    dev.Persist(), dev.ConflictCopy());
  engine.SetConfig(cfg);
  PersistedState fresh = DeviceState(kDeviceA);
  fresh.enabled = false;
  engine.RestoreState(fresh);
  Check(!engine.migrated_auto_sync() && !engine.persisted().enabled,
        "never set passphrase: not auto enabled");
  engine.SetCurrentAccount("alice@example.com");
  int materialized = 0;
  std::string materialized_key;
  engine.SetMaterializeFn([&](const Bundle& b, std::string*) {
    ++materialized;
    if (!b.keys.empty()) materialized_key = b.keys[0].content;
    return true;
  });
  Check(engine.Unlock(kPassphrase) == SyncError::Ok &&
            engine.persisted().enabled &&
            engine.persisted().account == "alice@example.com",
        "login+passphrase enables auto-sync, no switch");
  Check(engine.Tick(1000) == SyncError::Ok && server.upload_count == 1,
        "first passphrase uploads local key to empty cloud");
  Check(materialized == 1 && materialized_key == kFakeKeyA,
        "materialize callback after upload");

  // 本地换新私钥：保存通知后防抖上传替换云端。
  dev.local = SampleBundle("示例服务器", kFakeKeyB);
  engine.NotifyLocalChanged(10000);
  Check(engine.Tick(14999) == SyncError::Ok && server.upload_count == 1,
        "key replace debounce holds");
  Check(engine.Tick(15000) == SyncError::Ok && server.upload_count == 2 &&
            materialized_key == kFakeKeyB,
        "new local key replaces cloud key");

  // 下次打开：新设备本地干净，解锁后 Tick 先查云端拉新版。
  FakeDevice dev2;
  SyncEngine engine2(crypto, &server, dev2.Collect(), dev2.Apply(),
                     dev2.Persist(), dev2.ConflictCopy());
  engine2.SetConfig(cfg);
  PersistedState state2 = DeviceState(kDeviceB);
  state2.enabled = false;
  state2.account = "alice@example.com";
  engine2.RestoreState(state2);
  Check(engine2.migrated_auto_sync() && engine2.persisted().enabled,
        "stock user with passphrase history migrates to auto-sync");
  engine2.SetCurrentAccount("alice@example.com");
  Check(engine2.Unlock(kPassphrase) == SyncError::Ok &&
            engine2.cloud_check_pending(),
        "unlock queues cloud check");
  Check(engine2.Tick(20000) == SyncError::Ok && dev2.has_applied &&
            dev2.applied.keys.size() == 1 &&
            dev2.applied.keys[0].content == kFakeKeyB,
        "startup check pulls latest cloud key");
  Check(!engine2.cloud_check_pending(), "cloud check cleared after pull");

  // 存量从未设口令（只有 dirty 队列）：不迁移开启。
  FakeDevice dev3;
  SyncEngine engine3(crypto, &server, dev3.Collect(), dev3.Apply(),
                     dev3.Persist(), dev3.ConflictCopy());
  engine3.SetConfig(cfg);
  PersistedState state3 = DeviceState(kDeviceB);
  state3.enabled = false;
  state3.dirty = true;
  engine3.RestoreState(state3);
  Check(!engine3.migrated_auto_sync() && !engine3.persisted().enabled,
        "dirty-only stock state not migrated");
}

void TestAudit6Sync(ICrypto* crypto) {
  std::string err;
  // ValidateBundle 入站整机校验
  Bundle dup = SampleBundle("h", kFakeKeyA);
  dup.store.hosts.push_back(dup.store.hosts[0]);
  Check(!ValidateBundle(dup, &err), "bundle duplicate host id rejected");
  Bundle empty_id = SampleBundle("h", kFakeKeyA);
  empty_id.store.hosts[0].id.clear();
  Check(!ValidateBundle(empty_id, &err), "bundle empty host id rejected");
  Bundle bad_auth = SampleBundle("h", kFakeKeyA);
  bad_auth.store.hosts[0].auth_mode = "kerberos";
  Check(!ValidateBundle(bad_auth, &err), "bundle bad auth rejected");
  Bundle bad_jump = SampleBundle("h", kFakeKeyA);
  bad_jump.store.hosts[0].jump = "jump host;rm";
  Check(!ValidateBundle(bad_jump, &err), "bundle bad jump rejected");
  Bundle bad_fwd = SampleBundle("h", kFakeKeyA);
  bad_fwd.store.hosts[0].local_forwards = "not-a-forward";
  Check(!ValidateBundle(bad_fwd, &err), "bundle bad forward rejected");
  Bundle long_name = SampleBundle(std::string(500, 'x'), kFakeKeyA);
  Check(!ValidateBundle(long_name, &err), "bundle long name rejected");
  Bundle not_key = SampleBundle("h", "just some text, not a key");
  Check(!ValidateBundle(not_key, &err), "bundle non-key content rejected");

  // updated_at 裁决：编辑较新胜，last_connected 不参与
  Bundle local = SampleBundle("本地新编辑", kFakeKeyA);
  local.store.hosts[0].updated_at = 2000;
  local.store.hosts[0].last_connected = 1000;
  Bundle remote = SampleBundle("远端旧编辑", kFakeKeyA);
  remote.store.hosts[0].updated_at = 1000;
  remote.store.hosts[0].last_connected = 999999;
  Bundle merged = MergeBundles(local, remote, kDeviceB, nullptr, 3000);
  Check(merged.store.hosts.size() == 1 &&
            merged.store.hosts[0].name == "本地新编辑",
        "merge updated_at wins over last_connected");
  // 墓碑：删除新于编辑 → 不复活；编辑新于删除 → 保留
  Bundle deleter = SampleBundle("h", kFakeKeyA);
  deleter.store.hosts.clear();
  deleter.store.tombstones.push_back(
      sshcore::Tombstone{local.store.hosts[0].id, 2500, "host"});
  Bundle after_delete =
      MergeBundles(local, deleter, kDeviceB, nullptr, 3000);
  Check(after_delete.store.hosts.empty() &&
            after_delete.store.tombstones.size() == 1,
        "tombstone deletes older host");
  Bundle editor = SampleBundle("删除后新编辑", kFakeKeyA);
  editor.store.hosts[0].updated_at = 2600;
  Bundle after_edit =
      MergeBundles(editor, deleter, kDeviceB, nullptr, 3000);
  Check(after_edit.store.hosts.size() == 1 &&
            after_edit.store.tombstones.empty(),
        "newer edit supersedes tombstone");
  // 命令墓碑
  Bundle cmd_local = SampleBundle("h", kFakeKeyA);
  cmd_local.store.commands = {{"c1", "n", "ls", 1000}};
  Bundle cmd_remote = SampleBundle("h", kFakeKeyA);
  cmd_remote.store.tombstones.push_back(
      sshcore::Tombstone{"c1", 2000, "command"});
  Bundle cmd_merged =
      MergeBundles(cmd_local, cmd_remote, kDeviceB, nullptr, 3000);
  Check(cmd_merged.store.commands.empty(),
        "command tombstone deletes");
  // 合并超限明示不静默丢
  Bundle many_local = SampleBundle("h", kFakeKeyA);
  Bundle many_remote = SampleBundle("h", kFakeKeyA);
  for (int i = 0; i < 600; ++i) {
    sshcore::SshHost extra;
    extra.id = "host-" + std::to_string(i);
    extra.name = "h" + std::to_string(i);
    extra.host = "example.com";
    extra.auth_mode = "agent";
    many_remote.store.hosts.push_back(extra);
  }
  std::string note;
  Bundle many = MergeBundles(many_local, many_remote, kDeviceB, &note,
                             3000);
  Check(many.store.hosts.size() > kMaxHosts && !note.empty(),
        "merge over limit noted not dropped");
  Check(!ValidateBundle(many, &err), "merge over limit invalid");

  // 改口令响应丢失：pending 持久化 + 旧口令不覆盖 + 新口令恢复
  struct LoseResponseServer : FakeServer {
    bool lose_next_upload = false;
    SyncError Upload(const std::string& env,
                     const std::string& base_revision,
                     RemoteMeta* meta_out) override {
      const SyncError e = FakeServer::Upload(env, base_revision, meta_out);
      if (e == SyncError::Ok && lose_next_upload) {
        lose_next_upload = false;
        return SyncError::Network;  // 已落云但响应丢失
      }
      return e;
    }
  };
  LoseResponseServer server;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                    dev.Persist(), dev.ConflictCopy());
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();
  engine.SetConfig(cfg);
  engine.RestoreState(DeviceState(kDeviceA));
  engine.Unlock(kPassphrase);
  engine.NotifyLocalChanged(1000);
  Check(engine.Tick(10000) == SyncError::Ok, "pending test initial sync");
  const int uploads_before = server.upload_count;
  server.lose_next_upload = true;
  Check(engine.ChangePassphrase("brand new passphrase 42", 20000) !=
            SyncError::Ok,
        "change passphrase response lost fails");
  Check(dev.persisted.passphrase_change_pending,
        "passphrase change pending persisted");
  // 旧口令自动同步：核对发现云端已是新口令信封，停同步不覆盖
  Check(engine.SyncNow(30000) == SyncError::Locked,
        "old passphrase does not overwrite new envelope");
  Check(server.upload_count == uploads_before + 1,
        "no overwrite upload after lost response");
  // 新口令解锁后核对通过、pending 清除、同步恢复
  engine.Lock();
  engine.Unlock("brand new passphrase 42");
  Check(engine.SyncNow(40000) == SyncError::Ok,
        "new passphrase reconciles and syncs");
  Check(!dev.persisted.passphrase_change_pending,
        "pending cleared after reconcile");
  // pending 序列化往返
  PersistedState ps;
  ps.passphrase_change_pending = true;
  PersistedState ps_back;
  Check(ParsePersistedState(SerializePersistedState(ps), &ps_back) &&
            ps_back.passphrase_change_pending,
        "pending state roundtrip");
}

void TestAudit7Sync(ICrypto* crypto) {
  std::string err;
  // 相差 <120s 内容不同按平局保留两份；(cloud) 副本内容
  // 去重，重复合并同一远端不再增殖。
  Bundle local = SampleBundle("本地", kFakeKeyA);
  local.store.hosts[0].updated_at = 10000;
  Bundle remote = SampleBundle("远端", kFakeKeyA);
  remote.store.hosts[0].updated_at = 10060;  // 相差 60s
  Bundle merged = MergeBundles(local, remote, kDeviceB, nullptr, 20000);
  Check(merged.store.hosts.size() == 2,
        "near-tie edit keeps both copies");
  Bundle merged2 = MergeBundles(merged, remote, kDeviceB, nullptr,
                                20000);
  Check(merged2.store.hosts.size() == 2,
        "cloud copy dedup no proliferation");
  // 入站 id 字符集
  Bundle bad_id = SampleBundle("h", kFakeKeyA);
  bad_id.store.hosts[0].id = "a/b";
  Check(!ValidateBundle(bad_id, &err), "bundle bad host id charset");
  // 非 key 模式 identity 残留：规范化清掉不拒包；墓碑去重
  Bundle stale = SampleBundle("h", kFakeKeyA);
  stale.store.hosts[0].auth_mode = "password";
  stale.store.hosts[0].identity_file = "managed:old";
  stale.keys.clear();
  stale.store.tombstones = {{"t1", 100, "host"}, {"t1", 200, "host"}};
  Check(!ValidateBundle(stale, &err),
        "duplicate tombstone rejected pre-normalize");
  NormalizeBundle(&stale);
  Check(stale.store.hosts[0].identity_file.empty() &&
            stale.store.tombstones.size() == 1 &&
            stale.store.tombstones[0].deleted_at == 200 &&
            ValidateBundle(stale, &err),
        "normalize clears stale identity and dedups tombstones");
  // pending_upload_vv 序列化往返
  PersistedState ps;
  ps.passphrase_change_pending = true;
  ps.pending_upload_vv = {{kDeviceA, 7}};
  PersistedState ps_back;
  Check(ParsePersistedState(SerializePersistedState(ps), &ps_back) &&
            ps_back.pending_upload_vv.size() == 1 &&
            ps_back.pending_upload_vv[kDeviceA] == 7,
        "pending upload vv roundtrip");
  // 改口令响应丢失后他端上传：reconcile 转冲突不覆盖
  struct LoseServer : FakeServer {
    bool lose_next_upload = false;
    SyncError Upload(const std::string& env,
                     const std::string& base_revision,
                     RemoteMeta* meta_out) override {
      const SyncError e = FakeServer::Upload(env, base_revision, meta_out);
      if (e == SyncError::Ok && lose_next_upload) {
        lose_next_upload = false;
        return SyncError::Network;
      }
      return e;
    }
  };
  LoseServer server;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                    dev.Persist(), dev.ConflictCopy());
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();
  engine.SetConfig(cfg);
  engine.RestoreState(DeviceState(kDeviceA));
  engine.Unlock(kPassphrase);
  engine.NotifyLocalChanged(1000);
  Check(engine.Tick(10000) == SyncError::Ok, "audit7 initial sync");
  server.lose_next_upload = true;
  Check(engine.ChangePassphrase("brand new passphrase 42", 20000) !=
            SyncError::Ok,
        "audit7 change passphrase response lost");
  Check(!dev.persisted.pending_upload_vv.empty(),
        "pending upload vv persisted");
  // 他端在改口令期间上传了自己的信封（vv 与 pending 不同）
  EnvelopeMeta other_meta;
  other_meta.device_id = kDeviceB;
  other_meta.vv = {{kDeviceB, 5}};
  other_meta.kdf = FastKdf();
  std::string other_env;
  Check(EncryptBundle(SampleBundle("他端", kFakeKeyB), kPassphrase,
                      other_meta, crypto, &other_env, &err) ==
            SyncError::Ok,
        "other device envelope built");
  server.envelope = other_env;
  server.revision = "rev-other";
  const int uploads_before = server.upload_count;
  engine.SyncNow(30000);
  Check(engine.state() == SyncState::Conflict &&
            server.upload_count == uploads_before &&
            server.envelope == other_env,
        "reconcile other-device upload goes conflict no overwrite");
  // base_url 换源：needs_reconfirm + 清 base_revision/vv
  FakeServer server2;
  FakeDevice dev2;
  dev2.local = SampleBundle("h", kFakeKeyA);
  SyncEngine engine2(crypto, &server2, dev2.Collect(), dev2.Apply(),
                     dev2.Persist(), dev2.ConflictCopy());
  engine2.SetConfig(cfg);
  PersistedState st = DeviceState(kDeviceA);
  st.base_url = "https://old.example.com";
  st.base_revision = "rev-1";
  st.vv = {{kDeviceA, 3}};
  engine2.RestoreState(st);
  engine2.UpdateBaseUrl("https://new.example.com");
  Check(engine2.persisted().needs_reconfirm &&
            engine2.persisted().base_revision.empty() &&
            engine2.persisted().vv.empty() &&
            !engine2.persisted().enabled,
        "base url change requires reconfirm");
}

void TestReviewFixes() {
  // FindFieldValue 词法感知：跳过字符串字面量伪键与嵌套对象同名键。
  const std::string tricky =
      "{\"account\":\"a\\\"dirty\\\":false\",\"nested\":{\"dirty\":false},"
      "\"dirty\":true}";
  bool dirty = false;
  Check(detail::ExtractBoolField(tricky, "dirty", &dirty) && dirty,
        "FindFieldValue skips string literal and nested object keys");

  // MergeBundles 墓碑删除主机后必须裁剪孤儿私钥。
  Bundle local = SampleBundle("h-del", kFakeKeyA);
  local.store.hosts[0].updated_at = 100;
  Bundle remote = SampleBundle("h-del", kFakeKeyA);
  remote.store.hosts.clear();
  sshcore::Tombstone tomb;
  tomb.kind = "host";
  tomb.id = local.store.hosts[0].id;
  tomb.deleted_at = 200;
  remote.store.tombstones.push_back(tomb);
  remote.keys.clear();
  std::string merge_err;
  Bundle merged = MergeBundles(local, remote, "dev-local", &merge_err, 300);
  Check(merged.store.hosts.empty() && merged.keys.empty(),
        "MergeBundles prunes orphan keys after tombstone host deletion");
}

// 删托管副本自动重建：vv 与云端相等、本地干净时核对本地钥
// 齐全性，缺失自动拉取重建（不误报已同步）；齐全不重复拉取；
// 重建遇网络失败状态 Pending 明示且退避后重试成功；本地
// dirty 时不因钥缺失拉取覆盖（走上传采集失败保护）。
void TestManagedKeyRebuild(ICrypto* crypto) {
  FakeServer server;
  FakeDevice dev;
  dev.local = SampleBundle("示例服务器", kFakeKeyA);
  SyncEngine::Config cfg;
  cfg.kdf = FastKdf();
  {
    SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                      dev.Persist(), dev.ConflictCopy());
    engine.SetConfig(cfg);
    engine.SetLocalKeysPresentFn(dev.LocalKeysPresent());
    engine.RestoreState(DeviceState(kDeviceA));
    Check(engine.Unlock(kPassphrase) == SyncError::Ok,
          "rebuild setup unlock");
    engine.NotifyLocalChanged(1000);
    Check(engine.Tick(10000) == SyncError::Ok &&
              server.upload_count == 1,
          "rebuild setup upload");
    Check(engine.state() == SyncState::Synced, "rebuild setup synced");
  }
  // 删托管副本后重启解锁：Equal 核对触发自动拉取重建。
  dev.keys_present = false;
  {
    SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                      dev.Persist(), dev.ConflictCopy());
    engine.SetConfig(cfg);
    engine.SetLocalKeysPresentFn(dev.LocalKeysPresent());
    engine.RestoreState(dev.persisted);
    Check(engine.Unlock(kPassphrase) == SyncError::Ok,
          "rebuild unlock after key deletion");
    Check(engine.Tick(20000) == SyncError::Ok,
          "missing managed key tick ok");
    Check(dev.apply_count == 1 && dev.keys_present,
          "missing managed key auto rebuilt from cloud");
    Check(dev.applied.keys.size() == 1 &&
              dev.applied.keys[0].content == kFakeKeyA,
          "rebuilt key content matches cloud");
    Check(engine.state() == SyncState::Synced &&
              server.upload_count == 1,
          "rebuild synced without re-upload");
    Check(!engine.last_error_message().empty(),
          "rebuild result message explicit");
  }
  // 文件齐全：重启核对不重复拉取。
  {
    SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                      dev.Persist(), dev.ConflictCopy());
    engine.SetConfig(cfg);
    engine.SetLocalKeysPresentFn(dev.LocalKeysPresent());
    engine.RestoreState(dev.persisted);
    engine.Unlock(kPassphrase);
    Check(engine.Tick(30000) == SyncError::Ok &&
              dev.apply_count == 1,
          "keys present no redundant pull");
    Check(engine.state() == SyncState::Synced,
          "keys present synced");
  }
  // 重建遇网络失败：Pending 明示（不误报已同步）、不标 dirty
  // 上传队列；网络恢复退避到期后重试重建成功。
  dev.keys_present = false;
  server.online = false;
  {
    SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                      dev.Persist(), dev.ConflictCopy());
    engine.SetConfig(cfg);
    engine.SetLocalKeysPresentFn(dev.LocalKeysPresent());
    engine.RestoreState(dev.persisted);
    engine.Unlock(kPassphrase);
    Check(engine.Tick(40000) == SyncError::Network,
          "rebuild offline returns network error");
    Check(engine.state() == SyncState::Pending,
          "rebuild offline pending not synced");
    Check(!dev.persisted.dirty,
          "rebuild offline does not queue upload");
    Check(!engine.last_error_message().empty(),
          "rebuild offline message explicit");
    server.online = true;
    Check(engine.Tick(40000 + 6000) == SyncError::Ok &&
              dev.apply_count == 2 && dev.keys_present,
          "rebuild retries after backoff and succeeds");
    Check(engine.state() == SyncState::Synced,
          "rebuild retry synced");
  }
  // 本地 dirty + 钥缺失：不拉取覆盖本地，走上传且采集失败
  // 明示（云端旧版不被缺钥配置覆盖）。
  dev.keys_present = false;
  dev.collect_ok = false;
  {
    SyncEngine engine(crypto, &server, dev.Collect(), dev.Apply(),
                      dev.Persist(), dev.ConflictCopy());
    engine.SetConfig(cfg);
    engine.SetLocalKeysPresentFn(dev.LocalKeysPresent());
    engine.RestoreState(dev.persisted);
    engine.Unlock(kPassphrase);
    engine.NotifyLocalChanged(50000);
    Check(engine.SyncNow(51000) == SyncError::InvalidBundle,
          "dirty missing key upload collect fails explicit");
    Check(dev.apply_count == 2,
          "dirty missing key does not pull overwrite local");
  }
  // 超长主机名冲突合并：先按 UTF-8 边界截断原名再拼 " (cloud)"，
  // 完整保留后缀且二次合并去重不增殖。
  {
    const std::string long_name(125, 'a');
    const std::string cloud_name = MakeCloudCopyName(long_name, 128);
    Check(cloud_name.size() == 128 &&
              cloud_name.compare(cloud_name.size() - 8, 8, " (cloud)") == 0,
          "MakeCloudCopyName keeps full (cloud) suffix within 128 bytes");
    Bundle lb, rb;
    sshcore::SshHost lh;
    lh.id = "h1";
    lh.name = long_name;
    lh.host = "10.0.0.1";
    lh.updated_at = 1000;
    lb.store.hosts.push_back(lh);
    sshcore::SshHost rh = lh;
    rh.host = "10.0.0.2";
    rb.store.hosts.push_back(rh);
    const Bundle m1 = MergeBundles(lb, rb, "dev-remote", nullptr, 2000);
    Check(m1.store.hosts.size() == 2 &&
              m1.store.hosts[1].name == cloud_name,
          "merge long host name produces intact (cloud) copy");
    const Bundle m2 = MergeBundles(m1, rb, "dev-remote", nullptr, 2000);
    Check(m2.store.hosts.size() == 2,
          "second merge deduplicates intact (cloud) copy");
  }
  // 口令下限按 UTF-8 字符（码点）计：4 个汉字（12 字节）必须被拒绝，12 个汉字通过。
  {
    const std::string four_cjk = "\xE5\xAF\x86\xE7\xA0\x81\xE5\x8F\xA3\xE4\xBB\xA4";
    const std::string twelve_cjk = four_cjk + four_cjk + four_cjk;
    Check(four_cjk.size() == 12 && Utf8CodepointCount(four_cjk) == 4 &&
              Utf8CodepointCount(twelve_cjk) == 12,
          "utf8 codepoint count distinguishes 4 vs 12 CJK chars");
    SyncEngine eng(crypto, &server, nullptr, nullptr, nullptr, nullptr);
    Check(eng.Unlock(four_cjk) == SyncError::Locked,
          "unlock rejects 4 CJK chars (12 bytes)");
    bool exists = false;
    Check(eng.VerifyRemotePassphrase(four_cjk, &exists) == SyncError::Locked,
          "verify rejects 4 CJK chars (12 bytes)");
    Check(eng.Unlock(twelve_cjk) == SyncError::Ok,
          "unlock accepts 12 CJK chars");
    Check(eng.ChangePassphrase(four_cjk, 1000) == SyncError::Locked,
          "change passphrase rejects 4 CJK chars (12 bytes)");
  }
}

}  // namespace

int main() {
  std::unique_ptr<ICrypto> crypto = CreatePlatformCrypto();
  TestShaAndBundle();
  TestVersionVector();
  TestCryptoRoundtrip(crypto.get());
  TestMergeBundles();
  TestEngineSyncAndRestore(crypto.get());
  TestEngineOfflineQueue(crypto.get());
  TestEngineConflict(crypto.get());
  TestVerifyRemotePassphrase(crypto.get());
  TestAccountBinding(crypto.get());
  TestKeyCloudAutoSync(crypto.get());
  TestAudit6Sync(crypto.get());
  TestAudit7Sync(crypto.get());
  TestReviewFixes();
  TestManagedKeyRebuild(crypto.get());
  std::printf("test_ssh_sync: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}
