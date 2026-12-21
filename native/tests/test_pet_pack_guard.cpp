// Pure-logic tests for pet_pack_guard.h (AUDIT3 pet P1s): custom-pack
// limits (frames / source size / canvas / byte budgets), flat-pack name
// parsing (blank-pet prevention), scaled-cache tiers and the honest
// total memory budget estimate. No Win32 dependency, runs on Linux and
// Windows CI:
//   g++ -std=c++17 -I native/src native/tests/test_pet_pack_guard.cpp -o /tmp/t && /tmp/t
#include "pet_pack_guard.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <utility>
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
using namespace petguard;
constexpr size_t kMiB = 1024 * 1024;

std::vector<unsigned char> PngHeader(uint32_t w, uint32_t h) {
  std::vector<unsigned char> b(33, 0);
  const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  std::memcpy(b.data(), sig, 8);
  b[11] = 13;  // IHDR length
  std::memcpy(b.data() + 12, "IHDR", 4);
  for (int i = 0; i < 4; ++i) {
    b[16 + i] = static_cast<unsigned char>(w >> (24 - 8 * i));
    b[20 + i] = static_cast<unsigned char>(h >> (24 - 8 * i));
  }
  return b;
}
}  // namespace

int main() {
  // --- PNG header probe ---
  {
    int w = 0, h = 0;
    const auto hdr = PngHeader(563, 427);
    Check(ParsePngSize(hdr.data(), hdr.size(), &w, &h) && w == 563 &&
              h == 427,
          "png ihdr parse");
    Check(ParsePngSize(hdr.data(), 24, &w, &h), "png ihdr 24 bytes enough");
    Check(!ParsePngSize(hdr.data(), 23, &w, &h), "png ihdr short rejected");
    auto bad = hdr;
    bad[0] = 0;
    Check(!ParsePngSize(bad.data(), bad.size(), &w, &h),
          "png bad signature rejected");
    const auto zero = PngHeader(0, 100);
    Check(!ParsePngSize(zero.data(), zero.size(), &w, &h),
          "png zero width rejected");
    const auto huge = PngHeader(100000, 100000);
    Check(ParsePngSize(huge.data(), huge.size(), &w, &h) && w == 100000,
          "png huge dims parse (guard rejects later)");
    Check(!SourceImageOk(w, h, 1024), "huge source rejected by guard");
  }

  // --- Source / prop caps: built-ins pass, bombs fail ---
  Check(SourceImageOk(563, 427, 154 * 1024), "builtin max cel ok");
  Check(SourceImageOk(2048, 2048, 16 * kMiB), "source at caps ok");
  Check(!SourceImageOk(2049, 100, 1024), "source dim over cap");
  Check(!SourceImageOk(2048, 2049, 1024), "source pixels over cap");
  Check(!SourceImageOk(100, 100, 16 * kMiB + 1), "source file over cap");
  Check(!SourceImageOk(0, 100, 1024), "source zero dim");
  Check(PropImageOk(240, 300, 25 * 1024), "builtin prop ok");
  Check(!PropImageOk(4000, 4000, 1024), "oversize prop rejected");
  Check(!PropImageOk(512, 513, 1024), "prop pixels over cap");

  // --- Canvas computation ---
  {
    int w = 0, h = 0;
    // Built-in-like: idle 287x407 -> factor 220/407, fall 563x427.
    ComputeCanvasDims(563, 427, 220.0 / 407, 220, &w, &h);
    Check(w == 304 && h == 231, "builtin fall canvas unchanged");
    // Tiny idle (10px) + huge other pose: factor clamped to 4, canvas
    // clamped to caps instead of 88000px.
    Check(ClampCharScaleFactor(22.0) == kMaxCharScaleFactor,
          "factor clamped");
    ComputeCanvasDims(4000, 4000, 22.0, 220, &w, &h);
    Check(w <= kMaxCanvasDim && h <= kMaxCanvasDim &&
              static_cast<int64_t>(w) * h <= kMaxCanvasPixels,
          "huge pose canvas clamped");
    // No idle: legacy height cap must also bound width (100000x220).
    ComputeCanvasDims(100000, 220, 0.0, 220, &w, &h);
    Check(w <= kMaxCanvasDim &&
              static_cast<int64_t>(w) * h <= kMaxCanvasPixels,
          "legacy wide canvas clamped");
    // Legacy tall image scales proportionally to the height cap.
    ComputeCanvasDims(400, 800, 0.0, 220, &w, &h);
    Check(w == 110 && h == 220, "legacy height cap proportional");
    // Small custom sprite upscales by factor, no clamp distortion.
    ComputeCanvasDims(55, 55, 4.0, 220, &w, &h);
    Check(w == 220 && h == 220, "small sprite factor upscale");
  }

  // --- Frame / byte budget plan ---
  {
    // Built-in jiaojiao-like pack: untouched.
    const size_t cel = CelPargbBytes(304, 231);  // ~0.27MiB
    std::vector<PoseBudgetInput> in = {
        {30, cel, 0}, {33, cel, 2}, {48, cel, 3}, {66, cel, 4},
        {36, cel, 5}, {46, cel, 6}, {26, cel, 7}};
    const auto plan = PlanPoseBudgets(in);
    Check(plan.truncated_frames == 0, "builtin pack not truncated");
    // 10000-frame pose truncates to the per-pose cap (small cels, so
    // the frame cap binds before the byte cap).
    in = {{10000, 64 * 1024, 0}};
    const auto p2 = PlanPoseBudgets(in);
    Check(p2.allowed_frames[0] == kMaxFramesPerPose,
          "frame count cap applied");
    // Byte cap binds before frame cap for fat cels (2MiB/cel -> 16).
    in = {{240, 2 * kMiB, 0}};
    const auto p3 = PlanPoseBudgets(in);
    Check(p3.allowed_frames[0] == 16, "pose byte cap applied");
    // Character byte cap truncates lowest priority first, idle intact,
    // every pose keeps >= 1 frame.
    in = {{30, 1 * kMiB, 0}, {240, 1 * kMiB, 7}, {240, 1 * kMiB, 6}};
    // per-pose byte cap first: 32 each; total 94MiB fits, no cut.
    const auto p4 = PlanPoseBudgets(in);
    Check(p4.allowed_frames[0] == 30 && p4.allowed_frames[1] == 32,
          "pose byte cap before character cap");
    in = {{30, 1 * kMiB, 0}, {32, 1 * kMiB, 7}, {32, 1 * kMiB, 6},
          {32, 1 * kMiB, 5}};
    const auto p5 = PlanPoseBudgets(in);  // 126MiB -> cut to 96
    size_t bytes = 0;
    for (size_t a : p5.allowed_frames) bytes += a * kMiB;
    Check(bytes <= kMaxCharacterPargbBytes, "character byte cap applied");
    Check(p5.allowed_frames[0] == 30, "idle preserved under byte cap");
    Check(p5.allowed_frames[1] < p5.allowed_frames[3],
          "lowest priority truncated first");
    // Character frame cap: many small poses.
    in.assign(8, {240, 1024, 0});
    for (size_t i = 0; i < in.size(); ++i) in[i].priority = (int)i;
    const auto p6 = PlanPoseBudgets(in);
    size_t frames = 0;
    for (size_t a : p6.allowed_frames) frames += a;
    Check(frames <= kMaxFramesPerCharacter, "character frame cap applied");
    Check(p6.allowed_frames[0] == 240, "idle frames preserved");
    // Unknown cel size: frame caps still apply, no crash.
    in = {{5000, 0, 0}};
    Check(PlanPoseBudgets(in).allowed_frames[0] == kMaxFramesPerPose,
          "unknown cel size frame cap");
  }

  // --- Flat pack names (blank-pet prevention) ---
  {
    const auto a = ParseFlatPackName(L"hoodie_idle_0.png");
    Check(a.ok && a.character == L"hoodie" && a.pose == L"idle" &&
              a.index == 0,
          "flat builtin name");
    const auto b = ParseFlatPackName(L"my_pet_idle_12.png");
    Check(b.ok && b.character == L"my_pet" && b.pose == L"idle" &&
              b.index == 12,
          "flat underscore character");
    Check(!ParseFlatPackName(L"foo_bar.png").ok,
          "unknown pose does not register character");
    Check(!ParseFlatPackName(L"hoodie_idleX_0.png").ok,
          "pose prefix collision rejected");
    const auto c = ParseFlatPackName(L"voyage_wait.png");
    Check(c.ok && c.index == -1 && c.pose == L"wait", "flat base image");
    Check(!ParseFlatPackName(L"hoodie_idle_0.jpg").ok, "non-png rejected");
    Check(!ParseFlatPackName(L"idle_0.png").ok, "no character rejected");
    const auto d = ParseFlatPackName(L"Hoodie_IDLE_3.PNG");
    Check(d.ok && d.pose == L"idle" && d.index == 3,
          "flat case-insensitive pose/ext");
  }

  // --- Scaled tiers + peak estimate ---
  Check(ScaledTierFor(1.0).tier == 0 &&
            ScaledTierFor(1.0).current_scaled_budget == 0,
        "tier0 alias at 100%");
  Check(ScaledTierFor(1.25).tier == 1, "tier1 at 125%");
  Check(ScaledTierFor(1.5).tier == 2, "tier2 at 150%");
  Check(ScaledTierFor(2.0).tier == 3, "tier3 at 200%");
  Check(ScaledTierFor(4.0).tier == 3, "tier3 at size2 x 200%");
  {
    // AUDIT3 worst built-in: jiaojiao total 50.0MiB pargb, fall pose
    // 17.68MiB current at 150% DPI. Old peak ~153MiB; new policy:
    // 17.68 + min(39.8, 24) scaled + 32.32 cache pargb = ~74MiB.
    const size_t peak = EstimatePeakBytes(50 * kMiB, 1768 * kMiB / 100, 1.5);
    Check(peak <= 76 * kMiB, "150% peak estimate bounded ~74MiB");
    Check(peak <= kPetMemoryBudgetBytes, "150% peak within total budget");
    // 100% DPI: alias, peak is just total pargb.
    Check(EstimatePeakBytes(50 * kMiB, 17 * kMiB, 1.0) == 50 * kMiB,
          "100% peak = pargb total");
    // Extreme size_scale 2 x 200% DPI: still within budget.
    Check(EstimatePeakBytes(50 * kMiB, 1768 * kMiB / 100, 4.0) <=
              kPetMemoryBudgetBytes,
          "400% display scale within budget");
    // Oversize custom pack at caps: current pose 32MiB, total 96MiB.
    Check(EstimatePeakBytes(96 * kMiB, 32 * kMiB, 1.5) <=
              kPetMemoryBudgetBytes,
          "capped custom pack within budget");
  }

  // --- Character scan limits (AUDIT4 R1) ---
  {
    Check(ScanEntryLimit(false) == kMaxScanEntriesPerRoot,
          "user root scan cap unchanged");
    Check(ScanEntryLimit(true) == kMaxScanEntriesBuiltinRoot,
          "builtin root scan cap separate");
    Check(ScanEntryLimit(true) > 2037,
          "builtin cap above shipped 2037 flat PNGs");
    // Simulate the shipped flat pack: 7 characters, 2037 files in
    // alphabetical enumeration order. With the old single 1024 cap the
    // scan broke inside mech and the last three characters vanished.
    const std::vector<std::pair<const wchar_t*, int>> shipped = {
        {L"blackcat", 287}, {L"hoodie", 287},   {L"jiaojiao", 286},
        {L"mech", 287},     {L"philosopher", 287},
        {L"voyage", 301},   {L"xianjian", 302}};
    auto scan = [](size_t limit) {
      std::set<std::wstring> chars;
      size_t scanned = 0;
      const std::vector<std::pair<const wchar_t*, int>> shipped = {
          {L"blackcat", 287}, {L"hoodie", 287},   {L"jiaojiao", 286},
          {L"mech", 287},     {L"philosopher", 287},
          {L"voyage", 301},   {L"xianjian", 302}};
      for (const auto& [name, count] : shipped) {
        for (int i = 0; i < count; ++i) {
          if (++scanned > limit) return chars;
          const auto flat = ParseFlatPackName(
              std::wstring(name) + L"_idle_" + std::to_wstring(i) +
              L".png");
          if (flat.ok) chars.insert(flat.character);
        }
      }
      return chars;
    };
    Check(scan(ScanEntryLimit(true)).size() == 7,
          "builtin scan registers all 7 characters");
    Check(scan(ScanEntryLimit(false)).size() < 7,
          "user cap would truncate (kept for user packs only)");
    (void)shipped;
  }

  // --- Notice text ---
  {
    PackReport r;
    Check(PackNoticeText(r).empty(), "clean pack no notice");
    r.missing_idle = true;
    r.truncated_frames = 5000;
    const std::wstring text = PackNoticeText(r);
    Check(!text.empty() && text.find(L"idle") != std::wstring::npos,
          "notice mentions missing idle");
  }

  std::printf("%s: %d checks, %d failures\n",
              g_failures ? "FAIL" : "PASS", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
