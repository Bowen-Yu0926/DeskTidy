#pragma once

// Icon-content fingerprint (AUDIT4 part5 A5: icon body changes at the same
// path never refreshed).
//
// Identity used to be path+name+is_link only, and the master icon cache was
// keyed by path@size — so replacing an .exe/.ico, retargeting a .lnk, or an
// app update swapping its icon left the old bitmap on screen until process
// restart. The fingerprint mixes the file's last-write time, size and
// attributes (all already present in WIN32_FIND_DATA during a scan, so the
// common path costs no extra stat); desktop_items.cpp additionally mixes
// the .lnk target / icon-location file stat for shortcuts. Any change
// flips the fingerprint, which (a) breaks DesktopItem identity equality so
// fence/public/dock SetItems reloads instead of short-circuiting, and
// (b) invalidates the master-cache entry so LoadItemIcon re-extracts.
//
// Known limits, by design (mtime/size fingerprint, not a content hash —
// hashing every desktop file per refresh is not viable):
//   * a same-size rewrite that also preserves mtime is not detected;
//   * a generic file-type association change (e.g. .txt handler icon) is
//     not detected — the file itself did not change;
//   * editing an existing desktop.ini in place may not move the folder's
//     mtime.
// All three still refresh on restart / cache eviction, as before.
//
// Header-only pure logic, unit-tested headless on Linux:
// tests/test_desktop_icon_fingerprint.cpp.

#include <cstdint>

namespace iconfp {

// FNV-1a 64 mix of one integer field.
inline uint64_t Mix(uint64_t seed, uint64_t value) {
  uint64_t h = seed;
  for (int i = 0; i < 8; ++i) {
    h ^= (value >> (i * 8)) & 0xFFu;
    h *= 1099511628211ull;
  }
  return h;
}

constexpr uint64_t kSeed = 1469598103934665603ull;

// Fingerprint of one file from its stat fields. Never returns 0: 0 is the
// "unknown" sentinel (namespace items, items built without a stat), and
// identity comparison treats unknown as "cannot prove a change".
inline uint64_t FromStat(uint64_t mtime_quad, uint64_t size_bytes,
                         uint32_t attributes) {
  uint64_t h = kSeed;
  h = Mix(h, mtime_quad);
  h = Mix(h, size_bytes);
  h = Mix(h, attributes);
  return h == 0 ? 1 : h;
}

// Combine an item's own fingerprint with a resolved target/icon file's.
// Either side may be 0 (unknown / unresolvable); the other still counts.
inline uint64_t Combine(uint64_t own, uint64_t target) {
  if (own == 0) return target;
  if (target == 0) return own;
  const uint64_t h = Mix(own, target);
  return h == 0 ? 1 : h;
}

// Identity rule: fingerprints prove a change only when both are known and
// differ. Unknown on either side keeps the old path+name behaviour rather
// than forcing a reload on every refresh.
inline bool ProvesChange(uint64_t a, uint64_t b) {
  return a != 0 && b != 0 && a != b;
}

}  // namespace iconfp
