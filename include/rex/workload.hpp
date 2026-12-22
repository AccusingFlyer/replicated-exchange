// Random command generator for fuzzing, simulation and benchmarks. Fully determined by its seed.
#pragma once
#include <vector>

#include "rex/hash.hpp"
#include "rex/types.hpp"

namespace rex {

struct WorkloadConfig {
  std::uint32_t symbols = 4;
  Price mid = 10000;
  std::uint32_t half_spread = 12;  // prices fall in mid +/- half_spread
  std::uint32_t max_qty = 100;
  std::uint32_t recent_ids = 512;  // cancels and replaces pick from the last N ids
  std::uint32_t pct_cancel = 30, pct_replace = 10, pct_query = 1;
  std::uint32_t pct_invalid = 2;  // malformed or nonsensical commands
  OrderId id_base = 0;            // ids are id_base + 1, 2, 3, ...
};

class Workload {
 public:
  Workload(const WorkloadConfig& cfg, std::uint64_t seed) : cfg_(cfg), rng_(seed) {}

  Command next() {
    Command c;
    if (rng_.chance(cfg_.pct_invalid, 100)) return invalid();
    const std::uint64_t roll = rng_.below(100);
    if (roll < cfg_.pct_cancel && last_) {
      c.type = CmdType::Cancel;
      c.order = recent();
      if (rng_.chance(1, 4)) c.qty = qty();
      return c;
    }
    if (roll < cfg_.pct_cancel + cfg_.pct_query) {
      c.type = CmdType::Query;
      c.symbol = symbol();
      return c;
    }
    if (roll < cfg_.pct_cancel + cfg_.pct_query + cfg_.pct_replace && last_) {
      c.type = CmdType::Replace;
      c.other = recent();
      if (rng_.chance(1, 5)) c.tif = Tif::PostOnly;
    } else {
      c.symbol = symbol();
      c.side = rng_.chance(1, 2) ? Side::Buy : Side::Sell;
      const std::uint64_t t = rng_.below(20);
      c.tif = t < 13 ? Tif::Limit : t < 16 ? Tif::Ioc : t < 18 ? Tif::Fok : Tif::PostOnly;
    }
    c.order = cfg_.id_base + ++last_;
    c.price = price();
    c.qty = qty();
    return c;
  }

 private:
  SymbolId symbol() { return static_cast<SymbolId>(rng_.below(cfg_.symbols)); }
  Price price() {
    return static_cast<Price>(cfg_.mid - cfg_.half_spread + rng_.below(2ull * cfg_.half_spread + 1));
  }
  Qty qty() { return static_cast<Qty>(rng_.range(1, cfg_.max_qty)); }
  OrderId recent() {
    const std::uint64_t span = last_ < cfg_.recent_ids ? last_ : cfg_.recent_ids;
    return cfg_.id_base + last_ - rng_.below(span);
  }

  Command invalid() {
    Command c;
    c.order = cfg_.id_base + ++last_;
    c.symbol = symbol();
    c.side = rng_.chance(1, 2) ? Side::Buy : Side::Sell;
    c.price = price();
    c.qty = qty();
    switch (rng_.below(10)) {
      case 0: c.order = 0; break;
      case 1: c.price = 0; break;
      case 2: c.qty = 0; break;
      case 3: c.symbol = cfg_.symbols + 1000000; break;
      case 4: c.order = recent(); break;
      case 5: c.type = static_cast<CmdType>(rng_.range(4, 255)); break;
      case 6: c.tif = static_cast<Tif>(rng_.range(4, 255)); break;
      case 7: c.qty = 0xffffffffu; break;
      case 8: c.price = 0xffffffffu; break;
      default:
        c.type = CmdType::Replace;
        c.other = recent();
        c.tif = Tif::Ioc;
        break;
    }
    return c;
  }

  WorkloadConfig cfg_;
  Rng rng_;
  OrderId last_ = 0;
};

}  // namespace rex
