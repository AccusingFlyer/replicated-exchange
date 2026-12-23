// Differential fuzzing: the engine and the reference engine must emit identical events for every command.
//   engine_fuzz [--seed S] [--runs N] [--commands N]
#include <vector>

#include "rex/engine.hpp"
#include "rex/reference_engine.hpp"
#include "rex/workload.hpp"
#include "test_util.hpp"

using namespace rex;

namespace {
// apply_batch must be indistinguishable from apply.
void batch_equals_single(const EngineConfig& ec, const WorkloadConfig& wc, std::uint64_t seed) {
  Workload w(wc, seed);
  std::vector<Command> cmds;
  for (int i = 0; i < 2000; ++i) cmds.push_back(w.next());
  MatchingEngine one(ec), many(ec);
  std::vector<Event> a, b;
  for (const Command& c : cmds) one.apply(c, [&](const Event& e) { a.push_back(e); });
  many.apply_batch(cmds, [&](const Event& e) { b.push_back(e); });
  CHECK(a == b && one.state_hash() == many.state_hash());
}
}  // namespace

int main(int argc, char** argv) {
  const auto seed0 = arg_u64(argc, argv, "--seed", 1);
  const auto runs = arg_u64(argc, argv, "--runs", 40);
  const auto commands = arg_u64(argc, argv, "--commands", 25000);
  std::uint64_t trades = 0, rejects = 0, order_cap = 0, level_cap = 0, fok = 0, post = 0, replaced = 0;
  for (std::uint64_t seed = seed0; seed < seed0 + runs; ++seed) {
    Rng shape(seed ^ 0xabcdef);
    EngineConfig ec;
    ec.max_symbols = static_cast<std::uint32_t>(shape.range(1, 4));
    ec.max_orders = static_cast<std::uint32_t>(shape.chance(1, 3) ? shape.range(1, 40) : 4096);
    ec.max_levels_per_side = static_cast<std::uint32_t>(shape.chance(1, 3) ? shape.range(1, 8) : 256);
    WorkloadConfig wc;
    wc.symbols = ec.max_symbols;
    wc.half_spread = static_cast<std::uint32_t>(shape.range(1, 60));
    wc.max_qty = static_cast<std::uint32_t>(shape.range(1, 200));
    wc.pct_cancel = static_cast<std::uint32_t>(shape.range(5, 50));
    wc.recent_ids = static_cast<std::uint32_t>(shape.range(10, 2000));
    batch_equals_single(ec, wc, seed);
    MatchingEngine eng(ec);
    ReferenceEngine ref(ec);
    Workload w(wc, seed);
    std::vector<Event> got;
    for (std::uint64_t i = 0; i < commands; ++i) {
      const Command c = w.next();
      got.clear();
      eng.apply(c, [&](const Event& e) { got.push_back(e); });
      const auto want = ref.apply(c);
      if (got.size() != want.size() || std::memcmp(got.data(), want.data(), got.size() * sizeof(Event)) != 0) {
        std::fprintf(stderr, "MISMATCH at command %llu; reproduce with: engine_fuzz --seed %llu --runs 1\n",
                     static_cast<unsigned long long>(i), static_cast<unsigned long long>(seed));
        return 1;
      }
      for (const Event& e : got) {
        trades += e.type == EventType::Trade;
        rejects += e.type == EventType::Rejected;
        order_cap += e.reason == Reason::OrderCapacity;
        level_cap += e.reason == Reason::LevelCapacity;
        fok += e.reason == Reason::FokUnfillable;
        post += e.reason == Reason::WouldCross;
        replaced += e.type == EventType::Replaced;
      }
      if (i % 500 == 0 || i + 1 == commands) {
        const char* err = eng.book().check();
        if (err || eng.state_hash() != ref.state_hash()) {
          std::fprintf(stderr, "STATE MISMATCH (%s); reproduce with: engine_fuzz --seed %llu --runs 1\n",
                       err ? err : "hash", static_cast<unsigned long long>(seed));
          return 1;
        }
      }
    }
  }
  std::printf("%llu commands identical; trades=%llu rejects=%llu order_cap=%llu level_cap=%llu fok_killed=%llu "
              "post_only_rejected=%llu replaced=%llu\n",
              runs * commands, static_cast<unsigned long long>(trades), static_cast<unsigned long long>(rejects),
              static_cast<unsigned long long>(order_cap), static_cast<unsigned long long>(level_cap),
              static_cast<unsigned long long>(fok), static_cast<unsigned long long>(post),
              static_cast<unsigned long long>(replaced));
  // A fuzzer that never reaches an outcome is not testing it.
  if (runs >= 40) CHECK(trades && rejects && order_cap && level_cap && fok && post && replaced);
}
