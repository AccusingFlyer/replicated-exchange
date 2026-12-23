// itch_replay --mode book|validate [--max-messages N] [--json FILE] < decompressed ITCH 5.0 stream
#include <unistd.h>

#include <chrono>

#include "rex/args.hpp"
#include "rex/itch_replay.hpp"

int main(int argc, char** argv) {
  using namespace rex;
  const Args a(argc, argv);
  const bool validate = a.str("--mode", "validate") == "validate";
  const std::uint64_t max = a.u64("--max-messages", ~0ull);
  EngineConfig cfg;
  cfg.max_symbols = 1u << 14;  // stock locate codes
  cfg.max_orders = static_cast<std::uint32_t>(a.u64("--max-orders", 1u << 23));
  cfg.max_levels_per_side = 1u << 13;
  itch::Replay replay(cfg, validate ? itch::Mode::Validate : itch::Mode::Book);
  itch::Splitter split;
  std::uint64_t next_check = 50'000'000;
  const char* broken = nullptr;
  bool eof = false;
  const auto t0 = std::chrono::steady_clock::now();
  while (!eof && !broken && replay.stats().messages < max) {
    const auto space = split.space();
    const ssize_t n = ::read(0, space.data(), space.size());
    if (n < 0) {
      std::perror("read");
      return 1;
    }
    eof = n == 0;
    split.commit(static_cast<std::size_t>(n));
    split.each([&](itch::View m) { replay.on_message(m); });
    if (replay.stats().messages >= next_check || eof) {
      broken = replay.engine().book().check();
      std::fprintf(stderr, "%llu messages, %u resting orders, %.0f s\n", static_cast<unsigned long long>(replay.stats().messages),
                   replay.engine().book().size(), std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
      next_check += 50'000'000;
    }
  }
  if (broken) std::fprintf(stderr, "book invariant broken: %s\n", broken);
  if (split.leftover()) std::fprintf(stderr, "stream ended inside a message (%zu bytes left)\n", split.leftover());
  const std::string json = itch::to_json(replay.stats());
  std::fputs(json.c_str(), stdout);
  if (const std::string path = a.str("--json"); !path.empty()) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return 1;
    std::fputs(json.c_str(), f);
    std::fclose(f);
  }
  return broken ? 1 : 0;
}
