// Bounded lock-free queue for exactly one producer thread and one consumer thread, plus the wake-up used when
// the consumer runs out of work.
#pragma once
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <optional>
#include <system_error>

namespace rex {

inline constexpr std::size_t kCacheLine = 64;

template <class T>
class SpscQueue {
 public:
  explicit SpscQueue(std::size_t capacity)
      : mask_(std::bit_ceil(capacity) - 1), slots_(std::make_unique<T[]>(mask_ + 1)) {}

  // Producer only. Moves from `v` only on success.
  bool try_push(T& v) {
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_seen_ > mask_) {
      // The slot is reusable only after the consumer is done with it: pairs with the release in try_pop.
      head_seen_ = head_.load(std::memory_order_acquire);
      if (t - head_seen_ > mask_) return false;
    }
    slots_[t & mask_] = std::move(v);
    // Publishes the slot contents. Sequentially consistent, rather than release, because of Waker below.
    tail_.store(t + 1, std::memory_order_seq_cst);
    return true;
  }

  // Consumer only.
  bool try_pop(T& out) {
    const std::size_t h = head_.load(std::memory_order_relaxed);
    if (h == tail_seen_) {
      tail_seen_ = tail_.load(std::memory_order_acquire);
      if (h == tail_seen_) return false;
    }
    out = std::move(slots_[h & mask_]);
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  // Consumer only.
  bool empty() const {
    return head_.load(std::memory_order_relaxed) == tail_.load(std::memory_order_seq_cst);
  }

 private:
  // Each side's index shares a line only with that side's private copy of the other index, so the two threads
  // do not invalidate each other's lines except when an index is really needed (no false sharing).
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};
  std::size_t tail_seen_ = 0;
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
  std::size_t head_seen_ = 0;
  alignas(kCacheLine) const std::size_t mask_;
  std::unique_ptr<T[]> slots_;
};

// Lets one consumer thread sleep without missing work.
//
// Consumer: set `sleeping`, then look for work once more, then sleep. Producer: publish work, then look at
// `sleeping`. With all four operations sequentially consistent, at least one side sees the other, so either
// the consumer finds the work or the producer sends the wake-up.
class Waker {
 public:
  Waker() : fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "eventfd");
  }
  ~Waker() { ::close(fd_); }
  Waker(const Waker&) = delete;
  Waker& operator=(const Waker&) = delete;

  int fd() const { return fd_; }

  void notify() {
    if (!sleeping_.load(std::memory_order_seq_cst)) return;
    const std::uint64_t one = 1;
    [[maybe_unused]] const auto n = ::write(fd_, &one, sizeof one);
  }

  // Sleep up to `timeout_ns` unless has_work() is already true.
  template <class F>
  void wait(std::int64_t timeout_ns, F&& has_work) {
    prepare();
    if (!has_work() && timeout_ns > 0) {
      pollfd p{fd_, POLLIN, 0};
      const timespec ts{timeout_ns / 1'000'000'000, timeout_ns % 1'000'000'000};
      ::ppoll(&p, 1, &ts, nullptr);
    }
    finish();
  }

  // The two halves of wait(), for a consumer that sleeps in epoll_wait with fd() registered.
  void prepare() { sleeping_.store(true, std::memory_order_seq_cst); }
  void finish() {
    sleeping_.store(false, std::memory_order_relaxed);
    std::uint64_t n;
    [[maybe_unused]] const auto r = ::read(fd_, &n, sizeof n);
  }

 private:
  int fd_;
  alignas(kCacheLine) std::atomic<bool> sleeping_{false};
};

}  // namespace rex
