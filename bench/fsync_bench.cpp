// How long one small append plus fdatasync takes here. Context for the durable round-trip numbers.
//   fsync_bench [--count N] [--bytes N] [--dir PATH] [--json FILE]
#include <filesystem>

#include "bench_util.hpp"
#include "rex/args.hpp"
#include "rex/posix_disk.hpp"

int main(int argc, char** argv) {
  using namespace rex;
  const Args a(argc, argv);
  const auto count = a.u64("--count", 5000), bytes = a.u64("--bytes", 512);
  const std::string dir = a.str("--dir", "fsync_bench_data");
  std::filesystem::remove_all(dir);
  PosixDisk disk(dir, true);
  disk.create(1);
  disk.sync_dir();
  const Bytes data(bytes, 1);
  bench::Histogram h;
  for (std::uint64_t i = 0; i < count; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    disk.append(1, data);
    disk.sync(1);
    h.add(static_cast<std::uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - t0).count()));
  }
  std::filesystem::remove_all(dir);
  char out[300];
  std::snprintf(out, sizeof out, "{\"append_bytes\": %llu, \"count\": %llu, \"us_p50\": %.1f, \"us_p99\": %.1f, \"us_max\": %.1f}\n",
                static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(count), static_cast<double>(h.quantile(0.5)) / 1000,
                static_cast<double>(h.quantile(0.99)) / 1000, static_cast<double>(h.max()) / 1000);
  std::fputs(out, stdout);
  if (const std::string path = a.str("--json"); !path.empty()) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return 1;
    std::fputs(out, f);
    std::fclose(f);
  }
}
