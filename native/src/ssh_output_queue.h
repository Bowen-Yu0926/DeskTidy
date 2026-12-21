#pragma once

// Bounded SSH terminal output queue (AUDIT4 part2 P1-7).
//
// Policy — backpressure, never silent drop:
//   The reader thread Push()es ConPTY output here; the UI thread Take()s
//   chunks for the page. When the queue is at cap, Push() BLOCKS the reader
//   thread instead of growing without bound. The ConPTY/ssh pipe then fills
//   and the remote process is throttled by ordinary pipe flow control —
//   exactly like a terminal whose scrollback consumer has stopped reading.
//   No session output byte is ever discarded to make room: `yes`, `cat
//   bigfile`, scp progress and shell prompts all survive a hidden /
//   suspended / busy UI, they just arrive later. The only discard path is
//   Stop() during session teardown, when the session is being destroyed
//   anyway and the remaining bytes have nowhere to go.
//
//   Blocking is observable, not silent: the first Push() that has to wait
//   arms a one-shot notice flag; the UI drains it via
//   TakeBackpressureNotice() and shows a toast ("output paused, nothing
//   dropped") when it next drains. While the UI cannot drain at all
//   (hidden/suspended) nothing can be shown anyway — memory stays bounded
//   and the notice fires on the first drain after resume.
//
// Header-only pure logic (std::mutex/condition_variable only), so it is
// unit-tested headless on Linux: tests/test_ssh_output_queue.cpp.

#include <condition_variable>
#include <deque>
#include <cstddef>
#include <mutex>
#include <string>

namespace sshout {

// 4 MiB, matching the existing 4 MiB cap on the input (paste) queue.
// At the UI drain rate (192 KiB x 4 chunks per posted message, reposted
// while non-empty) a full queue is ~6 drain rounds — seconds of backlog
// for a visible terminal, and a hard memory bound for a hidden one.
constexpr size_t kOutputQueueCapBytes = 4 * 1024 * 1024;

class BoundedOutputQueue {
 public:
  explicit BoundedOutputQueue(size_t cap_bytes = kOutputQueueCapBytes)
      : cap_(cap_bytes == 0 ? 1 : cap_bytes) {}

  BoundedOutputQueue(const BoundedOutputQueue&) = delete;
  BoundedOutputQueue& operator=(const BoundedOutputQueue&) = delete;

  // Append all of [data, data+len), blocking while the queue is full.
  // Returns false only when Stop() interrupted the wait (teardown); the
  // un-queued remainder is then discarded by the caller. A chunk larger
  // than the cap is queued in cap-sized slices as space frees up, so a
  // single huge Push cannot deadlock against itself.
  bool Push(const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
      std::unique_lock<std::mutex> lk(mu_);
      if (stopped_) {
        return false;
      }
      if (size_ >= cap_) {
        notice_pending_ = true;
        cv_space_.wait(lk, [&] { return stopped_ || size_ < cap_; });
        if (stopped_) {
          return false;
        }
      }
      const size_t room = cap_ - size_;
      const size_t take = room < (len - off) ? room : (len - off);
      chunks_.emplace_back(data + off, take);
      size_ += take;
      off += take;
    }
    return true;
  }

  // Remove up to max_bytes from the front. Wakes a blocked Push().
  std::string Take(size_t max_bytes) {
    std::string chunk;
    {
      std::lock_guard<std::mutex> lk(mu_);
      size_t want = size_ < max_bytes ? size_ : max_bytes;
      chunk.reserve(want);
      while (want > 0 && !chunks_.empty()) {
        std::string& front = chunks_.front();
        const size_t avail = front.size() - front_off_;
        const size_t take = avail < want ? avail : want;
        chunk.append(front.data() + front_off_, take);
        front_off_ += take;
        size_ -= take;
        want -= take;
        if (front_off_ >= front.size()) {
          chunks_.pop_front();
          front_off_ = 0;
        }
      }
    }
    cv_space_.notify_all();
    return chunk;
  }

  // Teardown: wake any blocked Push() (it returns false) and refuse to
  // queue further output. Already-queued bytes stay Take()-able.
  void Stop() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      stopped_ = true;
    }
    cv_space_.notify_all();
  }

  bool empty() const {
    std::lock_guard<std::mutex> lk(mu_);
    return size_ == 0;
  }

  size_t size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return size_;
  }

  size_t cap() const { return cap_; }

  // One-shot: true once per backpressure episode (a Push had to wait).
  // The UI calls this on drain and surfaces the pause to the user.
  bool TakeBackpressureNotice() {
    std::lock_guard<std::mutex> lk(mu_);
    const bool pending = notice_pending_;
    notice_pending_ = false;
    return pending;
  }

 private:
  const size_t cap_;
  mutable std::mutex mu_;
  std::condition_variable cv_space_;
  // Chunk deque (no O(n) front-erase memmove on Take).
  std::deque<std::string> chunks_;
  size_t front_off_ = 0;
  size_t size_ = 0;
  bool stopped_ = false;
  bool notice_pending_ = false;
};

}  // namespace sshout
