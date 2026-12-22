// The queue must deliver every item once and in order, and the waker must never lose a wake-up.
#include "rex/spsc_queue.hpp"

#include <thread>

#include "test_util.hpp"

using namespace rex;

namespace {

void order_and_capacity() {
  SpscQueue<int> q(4);
  for (int i = 0; i < 4; ++i) CHECK(q.try_push(i));
  int x = 9;
  CHECK(!q.try_push(x));
  CHECK_EQ(x, 9);
  for (int i = 0; i < 4; ++i) CHECK(q.try_pop(x) && x == i);
  CHECK(!q.try_pop(x) && q.empty());
}

void two_threads_with_sleeping_consumer() {
  constexpr int kItems = 300000;
  SpscQueue<std::unique_ptr<int>> q(64);
  Waker waker;
  int longest_wait_hits = 0;
  std::thread consumer([&] {
    std::unique_ptr<int> v;
    for (int want = 0; want < kItems;) {
      if (q.try_pop(v)) {
        CHECK_EQ(*v, want);
        ++want;
        continue;
      }
      const auto t0 = std::chrono::steady_clock::now();
      waker.wait(5'000'000'000, [&] { return !q.empty(); });
      longest_wait_hits += std::chrono::steady_clock::now() - t0 > std::chrono::seconds(4);
    }
  });
  for (int i = 0; i < kItems; ++i) {
    auto p = std::make_unique<int>(i);
    while (!q.try_push(p)) std::this_thread::yield();
    waker.notify();
    if (i % 1000 == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));  // let the consumer sleep
  }
  consumer.join();
  CHECK_EQ(longest_wait_hits, 0);  // a full timeout means a lost wake-up
}

}  // namespace

int main() {
  RUN(order_and_capacity);
  RUN(two_threads_with_sleeping_consumer);
}
