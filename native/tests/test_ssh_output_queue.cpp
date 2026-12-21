// Bounded SSH output queue (AUDIT4 part2 P1-7): backpressure, no drop.
#include "ssh_output_queue.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  } else {
    std::printf("OK: %s\n", msg);
  }
}

}  // namespace

int main() {
  using sshout::BoundedOutputQueue;

  {
    BoundedOutputQueue q(16);
    Expect(q.Push("hello", 5), "push under cap");
    Expect(q.size() == 5 && !q.empty(), "size after push");
    Expect(q.Take(3) == "hel", "take partial");
    Expect(q.Take(64) == "lo", "take rest clamps");
    Expect(q.empty(), "empty after drain");
    Expect(!q.TakeBackpressureNotice(), "no notice without backpressure");
  }

  {
    // Push past cap blocks (does not drop, does not grow past cap) until
    // the consumer drains; byte order and content survive intact.
    BoundedOutputQueue q(8);
    std::string received;
    std::thread producer([&] {
      const std::string payload = "0123456789ABCDEFGHIJ";  // 20 > cap 8
      Expect(q.Push(payload.data(), payload.size()), "blocked push completes");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Expect(q.size() <= 8, "queue never exceeds cap while producer blocked");
    Expect(q.TakeBackpressureNotice(), "backpressure notice armed once");
    Expect(!q.TakeBackpressureNotice(), "notice is one-shot");
    while (received.size() < 20) {
      std::string chunk = q.Take(4);
      if (!chunk.empty()) {
        received += chunk;
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    producer.join();
    Expect(received == "0123456789ABCDEFGHIJ",
           "no bytes dropped or reordered under backpressure");
  }

  {
    // Stop() wakes a blocked producer (teardown must not deadlock the
    // reader-thread join) and reports the discard honestly via false.
    BoundedOutputQueue q(4);
    Expect(q.Push("abcd", 4), "fill to cap");
    bool push_result = true;
    std::thread producer([&] { push_result = q.Push("efgh", 4); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    q.Stop();
    producer.join();
    Expect(!push_result, "stopped push returns false");
    Expect(q.Take(64) == "abcd", "queued bytes still drainable after stop");
  }

  {
    // Default cap is the documented 4 MiB.
    BoundedOutputQueue q;
    Expect(q.cap() == 4 * 1024 * 1024, "default cap 4 MiB");
  }

  if (g_fails) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all passed\n");
  return 0;
}
