// Replicated round trip: client -> leader -> two followers -> leader -> client, over loopback TCP between three
// server processes on this one machine.
//   cluster_bench SERVER --fsync 0|1 --rate N [--runs N] [--seconds N] [--warmup N] [--connections N]
//                 [--spin-us N] [--dir PATH] [--json FILE]
//
// Open loop: request k is due at start + k / rate whether or not earlier ones were answered, and its latency is
// counted from that due time. A stall therefore shows up in every request it delayed (no coordinated omission).
// With --fsync 0 an acknowledged order survives a process crash but NOT a power loss.
#include <deque>

#include "../tests/cluster_harness.hpp"
#include "bench_util.hpp"
#include "rex/args.hpp"
#include "rex/workload.hpp"

using namespace rex;
using namespace rex::bench;
using Clock = TcpClient::Clock;

namespace {

struct RunResult {
  Histogram latency_ns;
  double achieved = 0;  // acknowledged per second over the measured period
  std::uint64_t unanswered = 0;
};

RunResult run(const std::vector<Endpoint>& nodes, std::uint32_t first_id, std::uint32_t connections, std::uint64_t rate,
              std::uint64_t warmup_s, std::uint64_t seconds) {
  struct Conn {
    TcpClient client;
    Workload load;
    std::deque<std::uint64_t> due;  // of requests not yet answered, by sequence number
    std::uint64_t first_seq = 1;
  };
  std::deque<Conn> conns;
  for (std::uint32_t i = 0; i < connections; ++i) {
    WorkloadConfig wc;
    wc.symbols = 16;
    wc.id_base = make_order_id(first_id + i, 0);
    conns.push_back(Conn{TcpClient(first_id + i, nodes, 1024), Workload(wc, first_id + i), {}, 1});
  }
  RunResult res;
  const std::uint64_t measured_from = warmup_s * 1'000'000'000, end = measured_from + seconds * 1'000'000'000;
  std::uint64_t next = 0, acked = 0, sent = 0, last_ack = 0;
  std::vector<pollfd> fds(connections);
  const auto start = Clock::now();
  auto now_ns = [&] { return static_cast<std::uint64_t>(std::chrono::nanoseconds(Clock::now() - start).count()); };
  auto due_at = [&](std::uint64_t k) { return static_cast<std::uint64_t>(static_cast<double>(k) * 1e9 / static_cast<double>(rate)); };
  while (true) {
    const auto wall = Clock::now();
    const std::uint64_t now = now_ns();
    std::uint32_t blocked = 0;
    while (due_at(next) <= now && due_at(next) < end && blocked < connections) {
      Conn& c = conns[(next + blocked) % connections];
      if (!c.client.can_submit()) {  // window full: the request stays due and its clock keeps running
        ++blocked;
        continue;
      }
      c.client.submit(c.load.next(), wall);
      c.due.push_back(due_at(next));
      ++next;
      ++sent;
      blocked = 0;
    }
    if (due_at(next) >= end && acked == sent) break;
    if (now > end + 10'000'000'000ull) break;
    for (std::uint32_t i = 0; i < connections; ++i) {
      conns[i].client.service(wall);
      fds[i] = {conns[i].client.fd(), conns[i].client.events(), 0};
    }
    const std::uint64_t t = now_ns(), due = due_at(next);
    std::uint64_t wait = blocked || due >= end ? 1'000'000 : due > t ? std::min<std::uint64_t>(due - t, 1'000'000) : 0;
    const timespec ts{0, static_cast<long>(wait)};
    ::ppoll(fds.data(), fds.size(), &ts, nullptr);
    const auto after = Clock::now();
    for (std::uint32_t i = 0; i < connections; ++i) {
      if (!fds[i].revents) continue;
      Conn& c = conns[i];
      c.client.on_ready(fds[i].revents, after, [&](const Reply& r) {
        const std::uint64_t t1 = now_ns();
        const std::uint64_t scheduled = c.due.at(static_cast<std::size_t>(r.seq - c.first_seq));
        ++acked;
        if (scheduled >= measured_from) {
          res.latency_ns.add(t1 - scheduled);
          last_ack = t1;
        }
      });
      const std::uint64_t oldest = c.client.session().last_seq() + 1 - c.client.session().in_flight();
      while (c.first_seq < oldest) {
        c.due.pop_front();
        ++c.first_seq;
      }
    }
  }
  res.unanswered = sent - acked;
  res.achieved = static_cast<double>(res.latency_ns.count()) * 1e9 / static_cast<double>(std::max(last_ack, end) - measured_from);
  return res;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  const Args a(argc, argv);
  const bool durable = a.u64("--fsync", 1) != 0;
  const auto rate = a.u64("--rate", 10000), runs = a.u64("--runs", 5), seconds = a.u64("--seconds", 10),
             warmup = a.u64("--warmup", 2);
  const auto connections = static_cast<std::uint32_t>(a.u64("--connections", 4));
  const std::string spin = a.str("--spin-us", "0");
  ::prctl(PR_SET_TIMERSLACK, 1UL);
  std::vector<double> rows[5];
  std::uint64_t unanswered = 0, requests = 0, terms = 0;
  for (std::uint64_t r = 0; r < runs; ++r) {
    // A fresh cluster per run, so that runs are independent.
    LocalCluster cluster(argv[1], a.str("--dir", "cluster_bench_data"), {"--fsync", durable ? "1" : "0", "--spin-us", spin});
    const auto before = cluster.converged();
    if (before.empty()) {
      std::fprintf(stderr, "cluster did not start\n");
      return 1;
    }
    const RunResult res = run(cluster.nodes(), 1, connections, rate, warmup, seconds);
    const auto& h = res.latency_ns;
    rows[0].push_back(static_cast<double>(h.quantile(0.5)) / 1000);
    rows[1].push_back(static_cast<double>(h.quantile(0.99)) / 1000);
    rows[2].push_back(static_cast<double>(h.quantile(0.999)) / 1000);
    rows[3].push_back(static_cast<double>(h.max()) / 1000);
    rows[4].push_back(res.achieved);
    unanswered += res.unanswered;
    requests += h.count();
    const auto after = cluster.converged();
    if (after.empty()) {
      std::fprintf(stderr, "cluster did not converge\n");
      return 1;
    }
    terms += after[0].term - before[0].term;
  }
  std::string out = "{\n";
  char line[600];
  std::snprintf(line, sizeof line,
                "  \"benchmark\": \"replicated round trip, 3 processes on one machine, loopback TCP\",\n  \"durable\": %s, \"acknowledged_after\": \"%s\",\n"
                "  \"offered_per_s\": %llu, \"runs\": %llu, \"seconds_per_run\": %llu, \"warmup_seconds\": %llu, \"connections\": %u, \"spin_us\": %s,\n"
                "  \"requests_measured\": %llu, \"unanswered\": %llu, \"leader_changes\": %llu, \"latency_from\": \"scheduled send time\",\n",
                durable ? "true" : "false", durable ? "fdatasync on a majority" : "written on a majority without fsync; NOT durable",
                static_cast<unsigned long long>(rate), static_cast<unsigned long long>(runs), static_cast<unsigned long long>(seconds),
                static_cast<unsigned long long>(warmup), connections, spin.c_str(), static_cast<unsigned long long>(requests),
                static_cast<unsigned long long>(unanswered), static_cast<unsigned long long>(terms));
  out += line;
  const char* const names[] = {"latency_us_p50", "latency_us_p99", "latency_us_p999", "latency_us_max", "acknowledged_per_s"};
  for (int i = 0; i < 5; ++i) {
    const Summary s = summarize(rows[i]);
    std::snprintf(line, sizeof line, "  \"%s\": {\"median\": %.1f, \"min\": %.1f, \"max\": %.1f}%s\n", names[i], s.median, s.min, s.max, i < 4 ? "," : "");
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
  return unanswered ? 1 : 0;
}
