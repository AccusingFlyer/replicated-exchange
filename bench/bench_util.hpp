// Timing helpers for benchmarks.
#pragma once
#include <sched.h>
#include <x86intrin.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace rex::bench {

inline std::uint64_t tsc_begin() {
  _mm_lfence();  // earlier work finishes before the clock is read
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
}
inline std::uint64_t tsc_end() {
  unsigned aux;
  const std::uint64_t t = __rdtscp(&aux);  // waits for the measured work
  _mm_lfence();
  return t;
}

// TSC ticks per nanosecond, measured against the monotonic clock.
inline double tsc_per_ns() {
  const auto c0 = std::chrono::steady_clock::now();
  const std::uint64_t t0 = tsc_begin();
  while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(200)) {
  }
  const std::uint64_t t1 = tsc_end();
  const auto c1 = std::chrono::steady_clock::now();
  return static_cast<double>(t1 - t0) / static_cast<double>(std::chrono::nanoseconds(c1 - c0).count());
}

inline bool pin_to_cpu(int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<unsigned>(cpu), &set);
  return ::sched_setaffinity(0, sizeof set, &set) == 0;
}

// Log-linear histogram: 64 buckets per power of two, so quantiles are within 1.6% of the true value. Reported
// quantiles are the upper edge of their bucket, never lower than the truth. The maximum is exact.
class Histogram {
 public:
  Histogram() : counts_(64 * 60) {}
  void add(std::uint64_t v) {
    ++counts_[bucket(v)];
    ++n_;
    max_ = std::max(max_, v);
  }
  std::uint64_t quantile(double q) const {
    const auto want = static_cast<std::uint64_t>(q * static_cast<double>(n_));
    std::uint64_t seen = 0;
    for (std::size_t b = 0; b < counts_.size(); ++b) {
      seen += counts_[b];
      if (seen > want) return std::min(upper(b), max_);
    }
    return max_;
  }
  std::uint64_t max() const { return max_; }
  std::uint64_t count() const { return n_; }

 private:
  static std::size_t bucket(std::uint64_t v) {
    if (v < 64) return static_cast<std::size_t>(v);
    const int shift = 63 - __builtin_clzll(v) - 6;
    return static_cast<std::size_t>((shift + 1) * 64) + static_cast<std::size_t>((v >> shift) - 64);
  }
  static std::uint64_t upper(std::size_t b) {
    if (b < 64) return b;
    const std::size_t shift = b / 64 - 1;
    return ((64 + b % 64 + 1) << shift) - 1;
  }
  std::vector<std::uint64_t> counts_;
  std::uint64_t n_ = 0, max_ = 0;
};

struct Summary {
  double median, min, max;
};
inline Summary summarize(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return {(v[(v.size() - 1) / 2] + v[v.size() / 2]) / 2, v.front(), v.back()};
}

}  // namespace rex::bench
