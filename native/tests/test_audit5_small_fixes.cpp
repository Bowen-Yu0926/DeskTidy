// AUDIT5 immediate small-fix batch: pure-logic guards behind the pet
// occlusion throttle, fence/public HICON reuse + cache cap, update
// release binding + request-target query handling, and the legacy rule
// migration marker/save transaction. Header-only, no Win32 — also runs
// on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_audit5_small_fixes.cpp
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "icon_reuse_guard.h"
#include "pet_tick_guard.h"
#include "rule_migration_guard.h"
#include "update_release_guard.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
  if (!cond) {
    std::printf("FAIL: %s\n", what);
    ++g_failures;
  }
}

void TestPetTick() {
  using pettick::Inputs;
  Inputs in;
  in.visible = true;
  in.animated = true;
  Check(pettick::WantedTickMs(in) == 33, "pet: desktop animated stays 33ms");
  in.apps_foreground_quiet = true;
  Check(pettick::WantedTickMs(in) == 250,
        "pet: app foreground animated throttles to 250ms");
  in.animated = false;
  Check(pettick::WantedTickMs(in) == 1000,
        "pet: app foreground static throttles to 1000ms");
  in.apps_foreground_quiet = false;
  Check(pettick::WantedTickMs(in) == 250, "pet: desktop static stays 250ms");
  // Transient/interactive motion is never throttled (physics dt clamp
  // would slow it instead of merely sampling the clock less often).
  in.apps_foreground_quiet = true;
  in.high_rate_motion = true;
  Check(pettick::WantedTickMs(in) == 16, "pet: fall/dissolve keeps 16ms");
  in.high_rate_motion = false;
  in.dragging = true;
  Check(pettick::WantedTickMs(in) == 16, "pet: drag keeps 16ms");
  in.dragging = false;
  in.interactive_animation = true;
  Check(pettick::WantedTickMs(in) == 33,
        "pet: bubble/dock animation keeps 33ms under app foreground");
  in.interactive_animation = false;
  in.game_suspended = true;
  Check(pettick::WantedTickMs(in) == 1000, "pet: game suspend stays 1000ms");
  in.visible = false;
  in.game_suspended = false;
  Check(pettick::WantedTickMs(in) == 1000, "pet: hidden stays 1000ms");
}

void TestIconReusePool() {
  // Handles are opaque ints here; 0 is the null handle.
  iconreuse::Pool<std::wstring, int> pool;
  pool.Add(L"c:\\a.exe", 111, 1);
  pool.Add(L"c:\\a.exe", 111, 2);  // duplicate path, second cell
  pool.Add(L"c:\\b.exe", 222, 3);
  Check(pool.size() == 3, "reuse: duplicates are both kept (no leak)");
  Check(pool.Take(L"c:\\a.exe", 111) == 1, "reuse: first duplicate handed back");
  Check(pool.Take(L"c:\\a.exe", 111) == 2,
        "reuse: second duplicate handed back, not leaked");
  // Fingerprint flip at the same path must not reuse the stale icon.
  Check(pool.Take(L"c:\\b.exe", 999) == 0,
        "reuse: fingerprint change refuses stale HICON");
  Check(pool.size() == 1, "reuse: stale icon left for caller to destroy");
  const auto rest = pool.Remaining();
  Check(rest.size() == 1 && rest[0] == 3,
        "reuse: remaining holds exactly the stale icon");
  // Unknown fingerprint on either side keeps the old reuse behaviour.
  iconreuse::Pool<std::wstring, int> unknown;
  unknown.Add(L"c:\\c.exe", 0, 7);
  Check(unknown.Take(L"c:\\c.exe", 555) == 7,
        "reuse: unknown stored fingerprint still reuses");
  unknown.Add(L"c:\\d.exe", 555, 8);
  Check(unknown.Take(L"c:\\d.exe", 0) == 8,
        "reuse: unknown incoming fingerprint still reuses");
  Check(unknown.Take(L"c:\\missing.exe", 1) == 0, "reuse: miss returns null");
  unknown.Add(L"c:\\e.exe", 1, 0);
  Check(unknown.empty(), "reuse: null handle is not pooled");
}

void TestLayerIconCacheCap() {
  std::unordered_map<int, int> cache;
  int destroyed = 0;
  auto destroy = [&destroyed](int) { ++destroyed; };
  for (int i = 0; i < 100; ++i) {
    cache[i] = i;
  }
  iconreuse::TrimLayerIconCache(&cache, destroy);
  Check(cache.size() == 100 && destroyed == 0,
        "cache cap: under cap untouched");
  for (int i = 100; i < 600; ++i) {
    cache[i] = i;
  }
  iconreuse::TrimLayerIconCache(&cache, destroy);
  Check(cache.size() == iconreuse::kLayerIconCacheCap * 3 / 4,
        "cache cap: evicts down to 3/4 of cap");
  Check(destroyed == 600 - static_cast<int>(cache.size()),
        "cache cap: every evicted bitmap destroyed exactly once");
}

void TestUpdateGuard() {
  using namespace updguard;
  Check(NormalizeTagVersion(std::wstring(L"v5.1.0")) == L"5.1.0",
        "update: v prefix stripped");
  Check(NormalizeTagVersion(std::string("5.1.0")) == "5.1.0",
        "update: bare version unchanged");
  Check(NormalizeTagVersion(std::string("version5")) == "version5",
        "update: v not before digit is not a tag prefix");
  Check(SameReleaseVersion(std::string("v5.1.0"), std::string("5.1.0")),
        "update: tag equals manifest version");
  Check(!SameReleaseVersion(std::string("v5.1.0"), std::string("5.0.9")),
        "update: intermediate replay version rejected");
  Check(!SameReleaseVersion(std::string(""), std::string("")),
        "update: empty versions never bind");
  Check(InstallerAssetNameForTag(std::string("v5.1.0")) ==
            "DeskTidy_Setup_5.1.0.exe",
        "update: exact asset name from tag");
  Check(InstallerAssetNameForTag(std::string("")).empty(),
        "update: empty tag has no asset name");
  Check(SignedManifestBindsToRelease("5.1.0", "DeskTidy_Setup_5.1.0.exe",
                                     "v5.1.0", "DeskTidy_Setup_5.1.0.exe"),
        "update: signed manifest binds to confirmed release");
  Check(!SignedManifestBindsToRelease("5.0.9", "DeskTidy_Setup_5.0.9.exe",
                                      "v5.1.0", "DeskTidy_Setup_5.0.9.exe"),
        "update: signed intermediate version does not bind to latest tag");
  Check(!SignedManifestBindsToRelease("5.1.0", "",
                                      "v5.1.0", "DeskTidy_Setup_5.1.0.exe"),
        "update: missing signed asset field does not bind");
  Check(!SignedManifestBindsToRelease("5.1.0", "DeskTidy_Setup_5.1.0.exe",
                                      "v5.1.0", "DeskTidy_Setup_5.0.9.exe"),
        "update: downloaded file must be the signed asset");

  // Signed-redirect query must survive into the request target; the
  // fragment must not be sent.
  Check(JoinRequestTarget(L"/releases/download/v5.1.0/DeskTidy_Setup_5.1.0.exe",
                          L"") ==
            L"/releases/download/v5.1.0/DeskTidy_Setup_5.1.0.exe",
        "query: plain path unchanged");
  Check(JoinRequestTarget(L"/asset.exe", L"?sp=r&sig=abc%3D&se=2026") ==
            L"/asset.exe?sp=r&sig=abc%3D&se=2026",
        "query: signed query preserved");
  Check(JoinRequestTarget(L"/asset.exe", L"?sig=abc#frag") ==
            L"/asset.exe?sig=abc",
        "query: fragment stripped, query kept");
  Check(JoinRequestTarget(L"/asset.exe", L"#frag") == L"/asset.exe",
        "query: fragment-only extra info dropped");
  Check(JoinRequestTarget(L"", L"?a=1") == L"/?a=1",
        "query: empty path becomes root");
}

void TestRuleMigration() {
  using namespace rulemig;
  Check(!ShouldWritePromptedMarker(PromptOutcome::Unseen),
        "rules: unseen toast writes no marker");
  Check(!ShouldWritePromptedMarker(PromptOutcome::NothingToMigrate),
        "rules: empty legacy writes no marker (later import still prompts)");
  Check(!ShouldWritePromptedMarker(PromptOutcome::SaveFailed),
        "rules: failed save writes no marker (retry next startup)");
  Check(ShouldWritePromptedMarker(PromptOutcome::Declined),
        "rules: explicit decline writes marker");
  Check(ShouldWritePromptedMarker(PromptOutcome::Migrated),
        "rules: saved migration writes marker");

  Check(PlanAfterSaves(true, false, false) ==
            SavePlan::CommitMemoryAndMarker,
        "rules: filename unchanged -> commit after rules save");
  Check(PlanAfterSaves(true, true, true) == SavePlan::CommitMemoryAndMarker,
        "rules: both saved -> commit");
  Check(PlanAfterSaves(false, true, false) == SavePlan::AbortNothingChanged,
        "rules: first save failed -> nothing changed");
  Check(PlanAfterSaves(true, true, false) == SavePlan::RollbackFirstFile,
        "rules: second save failed -> roll back first file");

  const auto dedup = DedupPatterns({L"setup", L"driver", L"setup"});
  Check(dedup.size() == 2 && dedup[0] == L"setup" && dedup[1] == L"driver",
        "rules: prompt patterns deduplicated in order");

  std::map<std::string, std::vector<std::wstring>> input;
  input["installers"] = {L"setup", L"*.msi", L"driver"};
  input["covered"] = {L"setup", L"*setup*"};
  input["twice"] = {L"setup", L"setup"};
  const FilenameMigration out = MigrateFilenameRules(input);
  Check(out.changed, "rules: filename migration reports change");
  Check(out.rules.at("installers") ==
            std::vector<std::wstring>({L"*setup*", L"*.msi", L"*driver*"}),
        "rules: legacy filename patterns become globs");
  Check(out.rules.at("covered") == std::vector<std::wstring>({L"*setup*"}),
        "rules: covered legacy entry dropped, no duplicate glob");
  Check(out.rules.at("twice") == std::vector<std::wstring>({L"*setup*"}),
        "rules: repeated legacy entry migrates once");
  Check(out.migrated == 3 && out.skipped == 2,
        "rules: migrated/skipped counts");

  std::map<std::string, std::vector<std::wstring>> clean;
  clean["x"] = {L"*.exe", L".zip"};
  const FilenameMigration none = MigrateFilenameRules(clean);
  Check(!none.changed && none.migrated == 0 && none.skipped == 0,
        "rules: clean filename rules untouched");
}

}  // namespace

int main() {
  TestPetTick();
  TestIconReusePool();
  TestLayerIconCacheCap();
  TestUpdateGuard();
  TestRuleMigration();
  if (g_failures == 0) {
    std::printf("all audit5 small-fix tests passed\n");
    return 0;
  }
  std::printf("%d failure(s)\n", g_failures);
  return 1;
}
