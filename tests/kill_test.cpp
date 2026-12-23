// kill -9 the leader under load, again and again.
//   kill_test SERVER [--rounds N] [--rate REQ_PER_S] [--dir PATH] [--json FILE]
//
// Ledger clients make every request count: each places one resting order and then cancels exactly one unit of it
// per request. The k-th reply must therefore report exactly `initial - k`. A lost request would leave the
// quantity too high and one executed twice too low, for that reply and every later one.
// One further client sends random orders so that matching runs too.
//
// kill -9 ends the process but not the kernel, so this test does not exercise power loss; the simulator does.
#include <memory>

#include "cluster_harness.hpp"
#include "rex/args.hpp"
#include "rex/workload.hpp"
#include "test_util.hpp"

using namespace rex;
using Clock = TcpClient::Clock;

namespace {

constexpr Qty kInitial = 4'000'000'000u;
constexpr std::uint32_t kLedgers = 4;

struct Driver {
  explicit Driver(const std::vector<Endpoint>& nodes, std::uint64_t rate)
      : interval(std::chrono::nanoseconds(std::uint64_t{1'000'000'000} * (kLedgers + 1) / rate)) {
    for (std::uint32_t id = 1; id <= kLedgers + 1; ++id) clients.push_back(std::make_unique<TcpClient>(id, nodes, 512));
    WorkloadConfig wc;
    wc.symbols = 2;
    wc.id_base = make_order_id(kLedgers + 1, 0);
    random = std::make_unique<Workload>(wc, 42);
    next_send = Clock::now();
  }

  Command command(std::uint32_t id, std::uint64_t seq) {
    if (id > kLedgers) return random->next();
    Command c;
    c.order = make_order_id(id, 1);
    if (seq == 1) {
      c.symbol = 10 + id;
      c.price = 1000;
      c.qty = kInitial;
    } else {
      c.type = CmdType::Cancel;
      c.qty = 1;
    }
    return c;
  }

  void on_reply(std::uint32_t id, const Reply& r, Clock::time_point now) {
    ++acked;
    if (id <= kLedgers) {
      const Qty want = kInitial - static_cast<Qty>(r.seq - 1);
      if (r.result.leaves != want) {
        std::fprintf(stderr, "client %u request %llu: quantity left %u, expected %u\n", id,
                     static_cast<unsigned long long>(r.seq), r.result.leaves, want);
        std::exit(1);
      }
    }
    // Recovery is the time from the kill to the first reply for a request that was sent after it.
    if (watching && r.seq > seq_at_kill[id]) {
      watching = false;
      recovery_ms = std::chrono::duration<double, std::milli>(now - killed_at).count();
    }
  }

  void run_until(Clock::time_point end, bool submit) {
    std::vector<pollfd> fds;
    std::vector<std::uint32_t> who;
    while (true) {
      auto now = Clock::now();
      if (now >= end) return;
      if (submit && now >= next_send) {
        for (std::uint32_t id = 1; id <= clients.size(); ++id) {
          TcpClient& c = *clients[id - 1];
          if (c.can_submit()) c.submit(command(id, c.session().last_seq() + 1), now);
        }
        next_send += interval;
        if (now - next_send > std::chrono::milliseconds(100)) next_send = now;  // do not make up for an outage in a burst
      }
      fds.clear();
      who.clear();
      bool idle = true;
      for (std::uint32_t id = 1; id <= clients.size(); ++id) {
        TcpClient& c = *clients[id - 1];
        c.service(now);
        idle = idle && c.session().in_flight() == 0;
        if (c.fd() < 0) continue;
        fds.push_back({c.fd(), c.events(), 0});
        who.push_back(id);
      }
      if (!submit && idle) return;
      ::poll(fds.data(), fds.size(), 1);
      now = Clock::now();
      for (std::size_t i = 0; i < fds.size(); ++i)
        if (fds[i].revents)
          clients[who[i] - 1]->on_ready(fds[i].revents, now, [&](const Reply& r) { on_reply(who[i], r, now); });
    }
  }

  void mark_kill() {
    killed_at = Clock::now();
    watching = true;
    for (std::uint32_t id = 1; id <= clients.size(); ++id) seq_at_kill[id] = clients[id - 1]->session().last_seq();
  }

  std::vector<std::unique_ptr<TcpClient>> clients;
  std::unique_ptr<Workload> random;
  std::chrono::nanoseconds interval;
  Clock::time_point next_send, killed_at;
  bool watching = false;
  std::uint64_t seq_at_kill[kLedgers + 2] = {};
  double recovery_ms = 0;
  std::uint64_t acked = 0;
};

// Bytes that are not our protocol, and well-formed frames that make no sense, must cost the sender its connection
// and nothing else.
void send_garbage(const std::vector<Endpoint>& nodes) {
  Rng rng(7);
  for (int i = 0; i < 60; ++i) {
    const int fd = start_connect(nodes[static_cast<std::size_t>(i) % nodes.size()]);
    if (fd < 0) continue;
    pollfd p{fd, POLLOUT, 0};
    ::poll(&p, 1, 100);
    Bytes b;
    if (i % 2) append_frame(b, static_cast<FrameType>(rng.range(0, 9)), [&](Bytes& out) { out.resize(out.size() + rng.below(300), 0xff); });
    for (std::uint64_t n = rng.below(400); n > 0; --n) b.push_back(static_cast<std::uint8_t>(rng.next()));
    [[maybe_unused]] const auto sent = ::send(fd, b.data(), b.size(), MSG_NOSIGNAL);
    ::close(fd);
  }
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc > 1);
  const Args a(argc, argv);
  const auto rounds = a.u64("--rounds", 5);
  const auto rate = a.u64("--rate", 5000);
  using namespace std::chrono_literals;
  LocalCluster cluster(argv[1], a.str("--dir", "kill_test_data"), {"--snapshot-every", "2000", "--snapshot-retain", "200"});
  Driver d(cluster.nodes(), rate);
  const auto began = Clock::now();
  std::vector<double> recovery;
  d.run_until(Clock::now() + 200ms, true);
  send_garbage(cluster.nodes());
  for (std::uint64_t round = 0; round < rounds; ++round) {
    const std::uint64_t before = d.acked;
    d.run_until(Clock::now() + (round ? 700ms : 1500ms), true);
    CHECK(d.acked > before);
    // Ask the nodes instead of trusting the last reply: killing a node that has just lost leadership would record
    // a "recovery" of a few milliseconds.
    const std::uint32_t victim = cluster.leader();
    if (victim == 0) {  // an election is under way for some other reason; try this round again
      --round;
      continue;
    }
    cluster.stop(victim, SIGKILL);
    d.mark_kill();
    const auto give_up = Clock::now() + 20s;
    while (d.watching && Clock::now() < give_up) d.run_until(Clock::now() + 10ms, true);
    CHECK(!d.watching);
    recovery.push_back(d.recovery_ms);
    std::printf("round %llu: killed leader %u, recovered in %.1f ms\n", static_cast<unsigned long long>(round + 1), victim,
                d.recovery_ms);
    std::fflush(stdout);
    d.run_until(Clock::now() + 300ms, true);
    cluster.start(victim);
  }
  d.run_until(Clock::now() + 700ms, true);
  const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
  d.run_until(Clock::now() + 30s, false);  // finish what is outstanding

  std::uint64_t submitted = 0;
  for (const auto& c : d.clients) {
    CHECK_EQ(c->session().in_flight(), 0u);
    submitted += c->session().last_seq();
  }
  CHECK_EQ(d.acked, submitted);
  const auto stats = cluster.converged();
  CHECK_EQ(stats.size(), 3u);
  for (const NodeStats& s : stats) {
    CHECK_EQ(s.executed, submitted);  // every request exactly once, on every node
    CHECK_EQ(s.state_hash, stats[0].state_hash);
  }
  for (std::uint32_t id = 1; id <= 3; ++id) CHECK_EQ(cluster.stop(id, SIGTERM), 0);  // clean shutdown

  auto sorted = recovery;
  std::sort(sorted.begin(), sorted.end());
  const double median = (sorted[(sorted.size() - 1) / 2] + sorted[sorted.size() / 2]) / 2;
  std::printf("%zu leader kills in %.0f s of load, %llu requests acknowledged, none lost, none executed twice; "
              "recovery median %.1f ms, min %.1f, max %.1f\n",
              recovery.size(), seconds, static_cast<unsigned long long>(d.acked), median, sorted.front(), sorted.back());
  if (const std::string path = a.str("--json"); !path.empty()) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    CHECK(f != nullptr);
    std::fprintf(f, "{\"rounds\": %zu, \"target_rate_per_s\": %llu, \"load_seconds\": %.0f, \"acknowledged\": %llu, \"lost\": 0, \"executed_twice\": 0,\n \"recovery_ms_median\": %.1f, "
                 "\"recovery_ms_min\": %.1f, \"recovery_ms_max\": %.1f,\n \"recovery_ms\": [",
                 recovery.size(), static_cast<unsigned long long>(rate), seconds, static_cast<unsigned long long>(d.acked), median, sorted.front(), sorted.back());
    for (std::size_t i = 0; i < recovery.size(); ++i) std::fprintf(f, "%s%.1f", i ? ", " : "", recovery[i]);
    std::fprintf(f, "]}\n");
    std::fclose(f);
  }
}
