// Synthetic order flow with the broad shape of an equity feed: mostly adds and cancels, few trades, activity
// concentrated in some symbols, prices clustered near the best but with a long tail of deep orders.
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

#include "rex/engine.hpp"

namespace rex::bench {

struct Flow {
  EngineConfig engine;
  std::vector<Command> warmup;   // brings the book to its steady size
  std::vector<Command> measured;
};

inline Flow make_flow(std::uint64_t seed, std::uint32_t symbols, std::uint32_t resting, std::size_t commands) {
  Flow f;
  f.engine = EngineConfig{symbols, resting * 2, 1u << 13};
  MatchingEngine eng(f.engine);
  Rng rng(seed);
  std::vector<OrderId> live;
  std::vector<Price> mid(symbols);
  for (Price& p : mid) p = static_cast<Price>(rng.range(20'000, 60'000));
  OrderId next = 0;
  auto symbol = [&] {  // squaring a uniform value favours low symbol numbers
    const std::uint64_t u = rng.below(1u << 16);
    return static_cast<SymbolId>((u * u * symbols) >> 32);
  };
  auto generate = [&](bool filling) {
    Command c;
    const std::uint64_t roll = rng.below(1000);
    if (!filling && !live.empty() && roll < 530) {  // 44% cancel, 9% replace
      // Half of the cancels hit recent orders, as in real feeds.
      const std::size_t recent = std::min<std::size_t>(live.size(), 2000);
      const std::size_t i = rng.chance(1, 2) ? live.size() - 1 - rng.below(recent) : rng.below(live.size());
      const OrderId id = live[i];
      live[i] = live.back();
      live.pop_back();
      if (roll < 440) {
        c.type = CmdType::Cancel;
        c.order = id;
        return c;
      }
      const std::uint32_t slot = eng.book().find(id);
      c.type = CmdType::Replace;
      c.other = id;
      c.order = ++next;
      c.price = slot == BookStore::kNil ? 1000 : static_cast<Price>(eng.book().order(slot).price + rng.below(3));
      c.qty = static_cast<Qty>(100 * rng.range(1, 5));
      return c;
    }
    c.symbol = symbol();
    Price& m = mid[c.symbol];
    if (rng.chance(1, 50)) m = static_cast<Price>(m + rng.below(3) - 1);
    c.order = ++next;
    c.side = rng.chance(1, 2) ? Side::Buy : Side::Sell;
    c.qty = static_cast<Qty>(100 * rng.range(1, 5));
    if (!filling && roll >= 960) {  // 4% take liquidity
      c.tif = Tif::Ioc;
      c.price = c.side == Side::Buy ? m + 3 : m - 3;
    } else {
      const double u = static_cast<double>(rng.below(1u << 20)) / (1u << 20);
      const auto away = static_cast<Price>(std::exp(u * std::log(3000.0)));  // 1 to 3000 ticks, log-uniform
      c.price = c.side == Side::Buy ? m - away : m + away;
    }
    return c;
  };
  auto run = [&](const Command& c) {
    eng.apply(c, [](const Event&) {});
    if (c.type != CmdType::Cancel && eng.book().find(c.order) != BookStore::kNil) live.push_back(c.order);
  };
  while (eng.book().size() < resting) {
    f.warmup.push_back(generate(true));
    run(f.warmup.back());
  }
  for (std::size_t i = 0; i < commands; ++i) {
    // Hold the book near its target size.
    f.measured.push_back(generate(eng.book().size() < resting && rng.chance(1, 4)));
    run(f.measured.back());
  }
  return f;
}

}  // namespace rex::bench
