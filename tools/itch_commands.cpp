// itch_commands OUT N < decompressed ITCH stream
// Writes the first N order commands derived from the feed as raw rex::Command records, for engine_bench. Working
// files stay on the machine that made them; they are derived from Nasdaq data and must not be published.
// Also prints how far from the best price new orders are placed.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#include "rex/itch_replay.hpp"

int main(int argc, char** argv) {
  using namespace rex;
  if (argc != 3) return 2;
  std::FILE* out = std::fopen(argv[1], "wb");
  if (!out) return 1;
  const std::uint64_t want = std::strtoull(argv[2], nullptr, 10);
  itch::Replay book(EngineConfig{1u << 14, 1u << 23, 1u << 13}, itch::Mode::Book);
  itch::Splitter split;
  std::uint64_t written = 0, depth[14] = {}, adds = 0;
  const auto& b = book.engine().book();
  while (written < want) {
    const auto space = split.space();
    const ssize_t n = ::read(0, space.data(), space.size());
    if (n <= 0) break;
    split.commit(static_cast<std::size_t>(n));
    split.each([&](itch::View raw) {
      itch::Msg m;
      if (written >= want || itch::parse(raw, m) != itch::Error::None) return;
      Command c;
      const std::uint32_t slot = m.ref ? b.find(m.ref) : BookStore::kNil;
      switch (m.type) {
        case 'A':
        case 'F':
          c = Command{m.ref, 0, m.locate, m.price, m.shares, CmdType::New, m.side, Tif::Limit, 0};
          break;
        case 'E':
        case 'C': {
          if (slot == BookStore::kNil) return;
          const auto& o = b.order(slot);
          c = Command{~OrderId{0}, 0, o.symbol(), o.price, m.shares, CmdType::New, opposite(o.side()), Tif::Ioc, 0};
          break;
        }
        case 'X': c = Command{m.ref, 0, 0, 0, m.shares, CmdType::Cancel, Side::Buy, Tif::Limit, 0}; break;
        case 'D': c = Command{m.ref, 0, 0, 0, 0, CmdType::Cancel, Side::Buy, Tif::Limit, 0}; break;
        case 'U': c = Command{m.new_ref, m.ref, 0, m.price, m.shares, CmdType::Replace, Side::Buy, Tif::Limit, 0}; break;
        default: return;
      }
      std::fwrite(&c, sizeof c, 1, out);
      ++written;
      book.apply(m);
      if (m.type == 'A' || m.type == 'F') {  // levels between the new order and the best price, by powers of two
        const std::uint32_t s = b.find(m.ref);
        if (s == BookStore::kNil) return;
        std::uint32_t d = 0;
        while (b.level_at(m.locate, m.side, d) != b.order(s).level) ++d;
        ++depth[d == 0 ? 0 : std::min(13, 32 - __builtin_clz(d))];
        ++adds;
      }
    });
  }
  std::printf("{\"commands\": %llu, \"adds\": %llu, \"adds_by_depth\": {", static_cast<unsigned long long>(written),
              static_cast<unsigned long long>(adds));
  for (int i = 0; i < 14; ++i)
    std::printf("%s\"%s%d\": %llu", i ? ", " : "", i ? "below_" : "", i ? 1 << i : 0, static_cast<unsigned long long>(depth[i]));
  std::printf("}}\n");
  return std::fclose(out);
}
