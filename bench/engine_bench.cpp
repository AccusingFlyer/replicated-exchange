// Matching only: one process, one thread, no replication, no network, no disk.
//   engine_bench [--symbols N] [--resting N] [--commands N] [--runs N] [--seed S] [--cpu C] [--json FILE]
//   engine_bench --commands-file F --warmup N ...   replay recorded commands; the first N are not timed
#include <string>

#include "bench_util.hpp"
#include "market_workload.hpp"
#include "rex/args.hpp"

using namespace rex;
using namespace rex::bench;

namespace {
// Every event feeds a digest that is printed, so the compiler cannot drop any of the work.
struct DigestSink {
  std::uint32_t resting_now = 0;
  std::uint64_t digest = 0, events = 0, trades = 0;
  void operator()(const Event& e) {
    digest = digest * 31 + (e.order ^ e.qty ^ e.leaves);
    ++events;
    trades += e.type == EventType::Trade;
  }
};
}  // namespace

namespace {
Flow load_flow(const std::string& path, std::uint64_t warmup) {
  Flow f;
  f.engine = EngineConfig{1u << 14, 1u << 22, 1u << 13};
  std::FILE* in = std::fopen(path.c_str(), "rb");
  if (!in) throw std::runtime_error("cannot open " + path);
  std::vector<Command> chunk(1 << 16);
  std::uint64_t seen = 0;
  for (std::size_t n; (n = std::fread(static_cast<void*>(chunk.data()), sizeof(Command), chunk.size(), in)) > 0; seen += n) {
    auto& to = seen < warmup ? f.warmup : f.measured;
    to.insert(to.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n));
  }
  std::fclose(in);
  return f;
}
}  // namespace

int main(int argc, char** argv) {
  const Args a(argc, argv);
  const auto symbols = static_cast<std::uint32_t>(a.u64("--symbols", 1000));
  const auto resting = static_cast<std::uint32_t>(a.u64("--resting", 500000));
  const auto runs = a.u64("--runs", 5);
  const auto seed = a.u64("--seed", 1);
  const bool pinned = pin_to_cpu(static_cast<int>(a.u64("--cpu", 1)));
  const std::string file = a.str("--commands-file");
  const Flow flow = file.empty() ? make_flow(seed, symbols, resting, a.u64("--commands", 5000000)) : load_flow(file, a.u64("--warmup", 0));
  const std::uint64_t commands = flow.measured.size();
  const double ticks = tsc_per_ns();

  Histogram overhead;
  for (int i = 0; i < 1000000; ++i) {
    const auto t = tsc_begin();
    overhead.add(tsc_end() - t);
  }
  const double timer_ns = static_cast<double>(overhead.quantile(0.5)) / ticks;

  std::vector<double> rate, batched, q50, q99, q999, qmax;
  std::uint32_t resting_now = 0;
  std::uint64_t digest = 0, events = 0, trades = 0;
  for (std::uint64_t r = 0; r < runs; ++r) {
    {
      MatchingEngine eng(flow.engine);
      eng.book().prefault();
      DigestSink sink;
      for (const Command& c : flow.warmup) eng.apply(c, sink);
      sink = {};
      resting_now = eng.book().size();
      const auto t0 = tsc_begin();
      for (const Command& c : flow.measured) eng.apply(c, sink);
      const auto t1 = tsc_end();
      rate.push_back(static_cast<double>(flow.measured.size()) * ticks * 1000 / static_cast<double>(t1 - t0));
      if (r && sink.digest != digest) {
        std::fprintf(stderr, "runs differ\n");
        return 1;
      }
      digest = sink.digest;
      events = sink.events;
      trades = sink.trades;
    }
    {  // the same work with the command stream visible in advance
      MatchingEngine eng(flow.engine);
      eng.book().prefault();
      DigestSink sink;
      for (const Command& c : flow.warmup) eng.apply(c, sink);
      sink = {};
      const auto t0 = tsc_begin();
      eng.apply_batch(flow.measured, sink);
      const auto t1 = tsc_end();
      batched.push_back(static_cast<double>(flow.measured.size()) * ticks * 1000 / static_cast<double>(t1 - t0));
      if (sink.digest != digest) {
        std::fprintf(stderr, "batched run differs\n");
        return 1;
      }
    }
    {  // timed one command at a time, on a fresh engine
      MatchingEngine eng(flow.engine);
      eng.book().prefault();
      DigestSink sink;
      Histogram h;
      for (const Command& c : flow.warmup) eng.apply(c, sink);
      for (const Command& c : flow.measured) {
        const auto t0 = tsc_begin();
        eng.apply(c, sink);
        h.add(tsc_end() - t0);
      }
      q50.push_back(static_cast<double>(h.quantile(0.5)) / ticks);
      q99.push_back(static_cast<double>(h.quantile(0.99)) / ticks);
      q999.push_back(static_cast<double>(h.quantile(0.999)) / ticks);
      qmax.push_back(static_cast<double>(h.max()) / ticks);
    }
  }
  std::string out = "{\n";
  char line[500];
  std::snprintf(line, sizeof line,
                "  \"benchmark\": \"matching only, one thread\",\n  \"flow\": \"%s\", \"symbols\": %u, \"resting_orders\": %u, \"warmup_commands\": %llu, \"commands\": %llu, "
                "\"runs\": %llu, \"seed\": %llu, \"pinned\": %s,\n",
                file.empty() ? "synthetic" : "derived from Nasdaq ITCH", flow.engine.max_symbols, resting_now,
                static_cast<unsigned long long>(flow.warmup.size()), static_cast<unsigned long long>(commands), static_cast<unsigned long long>(runs),
                static_cast<unsigned long long>(seed), pinned ? "true" : "false");
  out += line;
  std::snprintf(line, sizeof line, "  \"events\": %llu, \"trades\": %llu, \"digest\": \"%016llx\", \"timer_overhead_ns\": %.1f,\n",
                static_cast<unsigned long long>(events), static_cast<unsigned long long>(trades),
                static_cast<unsigned long long>(digest), timer_ns);
  out += line;
  const std::pair<const char*, const std::vector<double>*> rows[] = {
      {"million_commands_per_s", &rate}, {"million_commands_per_s_batched", &batched}, {"latency_ns_p50", &q50}, {"latency_ns_p99", &q99}, {"latency_ns_p999", &q999}, {"latency_ns_max", &qmax}};
  for (const auto& [name, v] : rows) {
    const Summary s = summarize(*v);
    std::snprintf(line, sizeof line, "  \"%s\": {\"median\": %.2f, \"min\": %.2f, \"max\": %.2f}%s\n", name, s.median, s.min, s.max,
                  v == &qmax ? "" : ",");
    out += line;
  }
  out += "}\n";
  std::fputs(out.c_str(), stdout);
  if (const std::string path = a.str("--json"); !path.empty()) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return 1;
    std::fputs(out.c_str(), f);
    std::fclose(f);
  }
}
