#pragma once

// HICON reuse pool + premultiplied-bitmap cache cap (AUDIT5 P1/P2).
//
// Header-only pure logic, unit-tested headless on Linux:
// tests/test_audit5_small_fixes.cpp. Handles are opaque to this header;
// the caller owns destroying whatever Take() does not hand back.
//
// Two fence/public defects share this code:
//   * Reuse was keyed by path only, so an icon-body change at the same
//     path (fingerprint flip) still reused the stale HICON and the new
//     icon never appeared. Entries now carry the icon fingerprint and
//     Take() only hands back an entry whose fingerprint does not prove
//     a change against the incoming item (iconfp::ProvesChange: unknown
//     on either side keeps the old reuse behaviour).
//   * Duplicate paths (same file in two cells) lost the second HICON:
//     emplace into a path-keyed map failed after ownership had already
//     been detached from the cell, leaking one icon per duplicate per
//     refresh. The pool keeps a queue per path, so duplicates each get
//     their own handle back and nothing is silently dropped.

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "desktop_icon_fingerprint.h"

namespace iconreuse {

template <typename Key, typename Handle>
class Pool {
 public:
  void Add(Key key, uint64_t fingerprint, Handle handle) {
    if (!handle) {
      return;
    }
    queues_[std::move(key)].push_back(Entry{fingerprint, handle});
    ++size_;
  }

  // Hand back one reusable handle for `key`, or nullptr. An entry whose
  // fingerprint proves the icon changed is left in the pool for the
  // caller to destroy via Remaining() — it must not be reused.
  Handle Take(const Key& key, uint64_t fingerprint) {
    auto it = queues_.find(key);
    if (it == queues_.end()) {
      return Handle{};
    }
    auto& queue = it->second;
    for (size_t i = 0; i < queue.size(); ++i) {
      if (!iconfp::ProvesChange(queue[i].fingerprint, fingerprint)) {
        Handle handle = queue[i].handle;
        queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(i));
        --size_;
        if (queue.empty()) {
          queues_.erase(it);
        }
        return handle;
      }
    }
    return Handle{};
  }

  bool empty() const { return size_ == 0; }
  size_t size() const { return size_; }

  // Every handle never taken (removed items, fingerprint-changed icons,
  // surplus duplicates). Caller destroys each exactly once.
  std::vector<Handle> Remaining() const {
    std::vector<Handle> out;
    out.reserve(size_);
    for (const auto& kv : queues_) {
      for (const auto& entry : kv.second) {
        out.push_back(entry.handle);
      }
    }
    return out;
  }

 private:
  struct Entry {
    uint64_t fingerprint;
    Handle handle;
  };
  std::unordered_map<Key, std::vector<Entry>> queues_;
  size_t size_ = 0;
};

// Per-fence / per-public premultiplied bitmap caches had no upper bound
// (the master icon cache already caps at 1024). Cap each layer cache and,
// when full, evict down to 3/4 in one pass so a fence with more icons
// than the cap rebuilds a batch occasionally instead of thrashing one
// entry per paint. Eviction order is hash order — these bitmaps are
// cheap to rebuild from the HICON, so LRU bookkeeping is not worth it.
constexpr size_t kLayerIconCacheCap = 512;

template <typename Map, typename Destroy>
void TrimLayerIconCache(Map* cache, Destroy destroy) {
  if (!cache || cache->size() < kLayerIconCacheCap) {
    return;
  }
  const size_t target = kLayerIconCacheCap * 3 / 4;
  auto it = cache->begin();
  while (cache->size() > target && it != cache->end()) {
    destroy(it->second);
    it = cache->erase(it);
  }
}

}  // namespace iconreuse
