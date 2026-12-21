#pragma once

// Header-only, platform-free guards for user-supplied pet packs and the
// pet frame-cache memory budget (AUDIT3 pet P1s: custom packs had no
// size/frame limits and could register a blank pet; the 96MiB cache
// budget excluded the current pose, so 150% DPI peaked ~153MiB).
// Everything here is pure logic so it can be unit-tested headless:
//   g++ -std=c++17 -I native/src native/tests/test_pet_pack_guard.cpp
// Win32/GDI+ glue (directory scans, PNG header reads, cache eviction)
// lives in pet_window.cpp; this header only decides limits and plans.
//
// Threshold rationale (built-in packs measured 2026-12-21): max source
// cel 563x427 / 240k px / 154KiB, max 96 frames per pose, ~301 frames
// and 33-50MiB decoded PARGB per character, max single pose 17.7MiB.
// Every cap below sits well above the built-ins (no behaviour change
// for shipped art) while bounding a hostile/corrupt custom pack to a
// few tens of MiB and a bounded scan.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace petguard {

// ---- Custom-pack limits -------------------------------------------------
inline constexpr size_t kMaxFramesPerPose = 240;       // built-in max 96
inline constexpr size_t kMaxFramesPerCharacter = 1200; // built-in max ~301
inline constexpr size_t kMaxCharactersListed = 128;
// Character-listing scan cap. This bounds USER pack roots only: the
// built-in assets/pets root ships 2037 flat PNGs (7 characters), and the
// old single 1024 cap truncated the scan mid-alphabet so philosopher /
// voyage / xianjian never registered in the character menu (AUDIT4 R1).
// The built-in root keeps a generous sanity cap so a corrupt install
// still cannot make the listing scan unbounded.
inline constexpr size_t kMaxScanEntriesPerRoot = 1024;        // user roots
inline constexpr size_t kMaxScanEntriesBuiltinRoot = 65536;   // assets/pets
inline size_t ScanEntryLimit(bool builtin_root) {
  return builtin_root ? kMaxScanEntriesBuiltinRoot
                      : kMaxScanEntriesPerRoot;
}
inline constexpr int kMaxSourceDim = 2048;             // built-in max 563
inline constexpr int64_t kMaxSourcePixels = 4 * 1024 * 1024;  // 4MP, 16MiB transient
inline constexpr uint64_t kMaxSourceFileBytes = 16ull * 1024 * 1024;
inline constexpr int kMaxCanvasDim = 1024;             // decoded cel canvas
inline constexpr int64_t kMaxCanvasPixels = 512 * 1024;  // 2MiB PARGB per cel
inline constexpr size_t kMaxPosePargbBytes = 32ull * 1024 * 1024;
inline constexpr size_t kMaxCharacterPargbBytes = 96ull * 1024 * 1024;
// char_scale_factor_ = 220 / idle canvas height. A tiny idle (e.g. 10px)
// would otherwise multiply every other pose by 22x. Cap the upscale at
// 4x: smaller sprites simply display smaller (degrade, never blank).
inline constexpr double kMaxCharScaleFactor = 4.0;
// Overlay props are stamped at <= ~64px; built-ins are <=240x300.
inline constexpr int kMaxPropDim = 512;
inline constexpr int64_t kMaxPropPixels = 256 * 1024;
inline constexpr uint64_t kMaxPropFileBytes = 4ull * 1024 * 1024;
// Single-image sprite fallback (pet.png) canvas cap.
inline constexpr int kMaxSpriteW = 220;
inline constexpr int kMaxSpriteH = 440;
// Last-ditch cap for any single PARGB extraction (display-size cels at
// size_scale 2.0 x 200% DPI are the largest legitimate case, ~1-4MP).
inline constexpr int64_t kMaxExtractPixels = 16 * 1024 * 1024;

// ---- Memory budget ------------------------------------------------------
// One honest budget: pose cache (non-current packs) + current pose
// (pargb + flip + scaled) together. Previously 96MiB covered only the
// cache, so the current pose's scaled cels stacked on top unbounded.
inline constexpr size_t kPetMemoryBudgetBytes = 96ull * 1024 * 1024;

// Scaled-cel cache tier by display scale (size_scale x DPI scale).
// Tier 0 aliases the pargb cel (zero extra bytes). Higher tiers cap
// how many display-size cels of the *current* pose stay resident;
// evicted cels are rebuilt on demand (and pre-warmed ahead of the
// playhead), so the cap trades a bounded re-scale for bounded memory.
// Cached (non-current) poses lose their derived scaled cels first
// under budget pressure — pargb is kept, scaled is rebuildable.
struct ScaledTier {
  int tier = 0;
  size_t current_scaled_budget = 0;  // bytes; 0 = alias, nothing owned
};
inline ScaledTier ScaledTierFor(double display_scale) {
  if (display_scale <= 1.02) return {0, 0};
  if (display_scale <= 1.35) return {1, 32ull * 1024 * 1024};
  if (display_scale <= 1.80) return {2, 24ull * 1024 * 1024};  // 150% DPI
  return {3, 16ull * 1024 * 1024};  // 200% DPI / size_scale stacking
}

// Estimated peak resident bytes for a character whose packs total
// `total_pargb` decoded, with `current_pargb` on screen at
// `display_scale`. Mirrors the runtime policy: current scaled capped
// by tier, cache (pargb, scaled stripped under pressure) fills only
// what the total budget leaves.
inline size_t EstimatePeakBytes(size_t total_pargb, size_t current_pargb,
                                double display_scale) {
  const ScaledTier t = ScaledTierFor(display_scale);
  const double scaled_est =
      static_cast<double>(current_pargb) * display_scale * display_scale;
  size_t scaled = static_cast<size_t>(scaled_est);
  if (t.tier == 0) scaled = 0;
  scaled = (std::min)(scaled, t.current_scaled_budget);
  const size_t cache_pargb =
      total_pargb > current_pargb ? total_pargb - current_pargb : 0;
  const size_t used = current_pargb + scaled;
  const size_t cache_room =
      kPetMemoryBudgetBytes > used ? kPetMemoryBudgetBytes - used : 0;
  return used + (std::min)(cache_pargb, cache_room);
}

// ---- PNG header probe ---------------------------------------------------
// Parse width/height from a PNG IHDR without decoding any pixels, so
// oversize sources are rejected before GDI+ allocates a full-size
// bitmap. `data` needs only the first 24 bytes. Returns false when the
// signature/IHDR does not match (caller falls back to decoder dims).
inline bool ParsePngSize(const unsigned char* data, size_t len, int* w,
                         int* h) {
  if (!data || !w || !h || len < 24) return false;
  static const unsigned char kSig[8] = {0x89, 'P', 'N', 'G',
                                        0x0D, 0x0A, 0x1A, 0x0A};
  for (int i = 0; i < 8; ++i) {
    if (data[i] != kSig[i]) return false;
  }
  if (data[12] != 'I' || data[13] != 'H' || data[14] != 'D' ||
      data[15] != 'R') {
    return false;
  }
  auto be32 = [&](int off) -> uint32_t {
    return (static_cast<uint32_t>(data[off]) << 24) |
           (static_cast<uint32_t>(data[off + 1]) << 16) |
           (static_cast<uint32_t>(data[off + 2]) << 8) |
           static_cast<uint32_t>(data[off + 3]);
  };
  const uint32_t pw = be32(16);
  const uint32_t ph = be32(20);
  if (pw == 0 || ph == 0 || pw > 0x7FFFFFFFu || ph > 0x7FFFFFFFu) {
    return false;
  }
  *w = static_cast<int>(pw);
  *h = static_cast<int>(ph);
  return true;
}

inline bool SourceImageOk(int w, int h, uint64_t file_bytes) {
  if (w <= 0 || h <= 0) return false;
  if (w > kMaxSourceDim || h > kMaxSourceDim) return false;
  if (static_cast<int64_t>(w) * h > kMaxSourcePixels) return false;
  if (file_bytes > kMaxSourceFileBytes) return false;
  return true;
}

inline bool PropImageOk(int w, int h, uint64_t file_bytes) {
  if (w <= 0 || h <= 0) return false;
  if (w > kMaxPropDim || h > kMaxPropDim) return false;
  if (static_cast<int64_t>(w) * h > kMaxPropPixels) return false;
  if (file_bytes > kMaxPropFileBytes) return false;
  return true;
}

inline double ClampCharScaleFactor(double factor) {
  if (!(factor > 0.0)) return 0.0;
  return (std::min)(factor, kMaxCharScaleFactor);
}

// Shrink (w,h) proportionally until both the per-dimension and pixel
// caps hold. Never upscales. Result is at least 1x1.
inline void ClampCanvasDims(int* w, int* h, int max_dim,
                            int64_t max_pixels) {
  if (!w || !h) return;
  int cw = (std::max)(1, *w);
  int ch = (std::max)(1, *h);
  double scale = 1.0;
  if (cw > max_dim) scale = (std::min)(scale, static_cast<double>(max_dim) / cw);
  if (ch > max_dim) scale = (std::min)(scale, static_cast<double>(max_dim) / ch);
  const int64_t px = static_cast<int64_t>(cw) * ch;
  if (px > max_pixels) {
    scale = (std::min)(scale, std::sqrt(static_cast<double>(max_pixels) /
                                        static_cast<double>(px)));
  }
  if (scale < 1.0) {
    cw = (std::max)(1, static_cast<int>(std::lround(cw * scale)));
    ch = (std::max)(1, static_cast<int>(std::lround(ch * scale)));
    // Rounding can land one pixel over a cap; trim the long side.
    while (cw > max_dim || ch > max_dim ||
           static_cast<int64_t>(cw) * ch > max_pixels) {
      if (cw >= ch && cw > 1) --cw;
      else if (ch > 1) --ch;
      else break;
    }
  }
  *w = cw;
  *h = ch;
}

// Decoded canvas for one source cel. With a character factor, every
// pose scales by the same factor (idle -> 220 tall). Without one
// (no idle pack), the legacy per-pose height cap applies — and now a
// width/pixel cap too (100000x220 used to pass the height cap alone).
// Either way the result is clamped to the canvas caps.
inline void ComputeCanvasDims(int src_w, int src_h, double char_factor,
                              int legacy_max_h, int* out_w, int* out_h) {
  int w = (std::max)(1, src_w);
  int h = (std::max)(1, src_h);
  const double factor = ClampCharScaleFactor(char_factor);
  if (factor > 0.0) {
    w = (std::max)(1, static_cast<int>(std::lround(w * factor)));
    h = (std::max)(1, static_cast<int>(std::lround(h * factor)));
  } else if (legacy_max_h > 0 && h > legacy_max_h) {
    w = (std::max)(1, static_cast<int>(std::lround(
                          static_cast<double>(w) * legacy_max_h / h)));
    h = legacy_max_h;
  }
  ClampCanvasDims(&w, &h, kMaxCanvasDim, kMaxCanvasPixels);
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
}

inline size_t CelPargbBytes(int canvas_w, int canvas_h) {
  if (canvas_w <= 0 || canvas_h <= 0) return 0;
  return static_cast<size_t>(canvas_w) * static_cast<size_t>(canvas_h) * 4;
}

// ---- Frame-count / byte budget plan -------------------------------------
struct PoseBudgetInput {
  size_t frames = 0;
  size_t cel_bytes = 0;   // estimated decoded bytes per cel (0 = unknown)
  int priority = 0;       // lower = keep first (idle 0 ... enter last)
};
struct PoseBudgetPlan {
  std::vector<size_t> allowed_frames;  // parallel to inputs
  size_t truncated_frames = 0;
};

// Decide how many frames of each pose may load. Per-pose frame and
// byte caps first, then character frame/byte caps by truncating the
// lowest-priority poses (a pose always keeps at least 1 frame when it
// had any, so truncation degrades animation length, never blanks a
// pose). Unknown cel_bytes (unprobeable first cel) falls back to the
// frame caps here; decode-time canvas caps remain the backstop.
inline PoseBudgetPlan PlanPoseBudgets(
    const std::vector<PoseBudgetInput>& inputs) {
  PoseBudgetPlan plan;
  plan.allowed_frames.resize(inputs.size());
  for (size_t i = 0; i < inputs.size(); ++i) {
    size_t allowed = (std::min)(inputs[i].frames, kMaxFramesPerPose);
    if (inputs[i].cel_bytes > 0) {
      const size_t by_bytes = kMaxPosePargbBytes / inputs[i].cel_bytes;
      allowed = (std::min)(allowed, (std::max)(size_t{1}, by_bytes));
    }
    if (inputs[i].frames > 0 && allowed == 0) allowed = 1;
    plan.allowed_frames[i] = allowed;
  }
  auto total_frames = [&] {
    size_t t = 0;
    for (size_t a : plan.allowed_frames) t += a;
    return t;
  };
  auto total_bytes = [&] {
    size_t t = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
      t += plan.allowed_frames[i] * inputs[i].cel_bytes;
    }
    return t;
  };
  // Truncation order: lowest priority first; ties -> larger pack first.
  std::vector<size_t> order(inputs.size());
  for (size_t i = 0; i < inputs.size(); ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    if (inputs[a].priority != inputs[b].priority) {
      return inputs[a].priority > inputs[b].priority;
    }
    return plan.allowed_frames[a] > plan.allowed_frames[b];
  });
  for (size_t idx : order) {
    while (plan.allowed_frames[idx] > 1 &&
           (total_frames() > kMaxFramesPerCharacter ||
            total_bytes() > kMaxCharacterPargbBytes)) {
      // Cut straight to the fitting count instead of one by one.
      size_t cut = 0;
      if (total_frames() > kMaxFramesPerCharacter) {
        cut = (std::max)(cut, total_frames() - kMaxFramesPerCharacter);
      }
      if (inputs[idx].cel_bytes > 0 &&
          total_bytes() > kMaxCharacterPargbBytes) {
        const size_t over = total_bytes() - kMaxCharacterPargbBytes;
        cut = (std::max)(
            cut, (over + inputs[idx].cel_bytes - 1) / inputs[idx].cel_bytes);
      }
      if (cut == 0) break;
      const size_t room = plan.allowed_frames[idx] - 1;
      plan.allowed_frames[idx] -= (std::min)(cut, room);
    }
  }
  for (size_t i = 0; i < inputs.size(); ++i) {
    if (inputs[i].frames > plan.allowed_frames[i]) {
      plan.truncated_frames += inputs[i].frames - plan.allowed_frames[i];
    }
  }
  return plan;
}

// ---- Flat pack filename parsing -----------------------------------------
inline bool IsKnownPoseName(const std::wstring& pose) {
  return pose == L"idle" || pose == L"sleep" || pose == L"wait" ||
         pose == L"pet" || pose == L"fall" || pose == L"hold" ||
         pose == L"trash" || pose == L"enter";
}

struct FlatPackName {
  std::wstring character;
  std::wstring pose;
  int index = -1;  // -1 = base image ({char}_{pose}.png)
  bool ok = false;
};

// Parse "{character}_{pose}[_{N}].png" from the right, so character
// names may contain underscores (my_pet_idle_0 -> my_pet/idle/0).
// The old first-underscore split registered "my" for that file and
// "foo" for any foo_bar.png — both blank pets. A file only registers
// a character when its pose token is a known pose.
inline FlatPackName ParseFlatPackName(const std::wstring& filename) {
  FlatPackName out;
  std::wstring name = filename;
  const size_t slash = name.find_last_of(L"\\/");
  if (slash != std::wstring::npos) name = name.substr(slash + 1);
  const size_t dot = name.rfind(L'.');
  if (dot == std::wstring::npos) return out;
  std::wstring ext = name.substr(dot);
  for (wchar_t& c : ext) {
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  if (ext != L".png") return out;
  std::wstring stem = name.substr(0, dot);
  // Optional trailing _{N}.
  const size_t under = stem.rfind(L'_');
  if (under == std::wstring::npos || under == 0) return out;
  const std::wstring tail = stem.substr(under + 1);
  bool numeric = !tail.empty();
  for (wchar_t c : tail) {
    if (c < L'0' || c > L'9') numeric = false;
  }
  if (numeric) {
    // Cap the index parse: absurd digit runs are not frame numbers.
    if (tail.size() > 6) return out;
    int v = 0;
    for (wchar_t c : tail) v = v * 10 + (c - L'0');
    out.index = v;
    stem = stem.substr(0, under);
  }
  const size_t pose_under = stem.rfind(L'_');
  if (pose_under == std::wstring::npos || pose_under == 0 ||
      pose_under + 1 >= stem.size()) {
    return out;
  }
  out.character = stem.substr(0, pose_under);
  out.pose = stem.substr(pose_under + 1);
  // Pose tokens are matched case-insensitively by the filesystem on
  // Windows; normalise to lower case for the known-pose check.
  std::wstring pose_lower = out.pose;
  for (wchar_t& c : pose_lower) {
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  if (!IsKnownPoseName(pose_lower)) return FlatPackName{};
  out.pose = pose_lower;
  out.ok = true;
  return out;
}

// ---- User-facing notice --------------------------------------------------
// Short bubble text summarising what validation changed. Empty when
// the pack loaded clean. Detail (counts, paths) goes to the log.
struct PackReport {
  size_t dropped_files = 0;    // oversize/unreadable source files skipped
  size_t truncated_frames = 0; // frames cut by count/byte budgets
  size_t dropped_poses = 0;    // poses whose cels all failed validation
  bool missing_idle = false;
  bool factor_clamped = false;
  bool Any() const {
    return dropped_files || truncated_frames || dropped_poses ||
           missing_idle || factor_clamped;
  }
};

inline std::wstring PackNoticeText(const PackReport& r) {
  if (!r.Any()) return {};
  std::wstring text = L"宠物包已调整：";
  bool first = true;
  auto add = [&](const wchar_t* part) {
    if (!first) text += L"；";
    text += part;
    first = false;
  };
  if (r.dropped_poses) add(L"超限动作已跳过");
  if (r.dropped_files) add(L"超限图片已跳过");
  if (r.truncated_frames) add(L"帧数超限已截断");
  if (r.factor_clamped) add(L"尺寸异常已缩放");
  if (r.missing_idle) add(L"缺 idle 动作");
  return text;
}

}  // namespace petguard
