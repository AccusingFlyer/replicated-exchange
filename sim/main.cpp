// Runs seeded simulations.
//   sim --seed S                 one seed (add --trace 1 to print it)
//   sim --start S --seeds N      a campaign; stops at the first violation
//   options: --threads T  --minutes M (stop early after M minutes)  --json FILE  --expect-bug 1
//
// Each simulated cluster is single-threaded. --threads only runs independent seeds side by side.
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "../tests/test_util.hpp"
#include "world.hpp"

using namespace rex::sim;

namespace {
unsigned long long u(std::uint64_t v) { return v; }

const char* arg_str(int argc, char** argv, const char* name) {
  for (int i = 1; i + 1 < argc; ++i)
    if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
  return nullptr;
}
}  // namespace

int main(int argc, char** argv) {
  Options opt;
  opt.trace = arg_u64(argc, argv, "--trace", 0) != 0;
  opt.faults = arg_u64(argc, argv, "--faults", 1) != 0;
  const bool single = arg_str(argc, argv, "--seed") != nullptr;
  const std::uint64_t start = single ? arg_u64(argc, argv, "--seed", 1) : arg_u64(argc, argv, "--start", 1);
  const std::uint64_t seeds = single ? 1 : arg_u64(argc, argv, "--seeds", 200);
  const std::uint64_t minutes = arg_u64(argc, argv, "--minutes", 0);
  const unsigned threads = static_cast<unsigned>(single ? 1 : arg_u64(argc, argv, "--threads", 1));
  const bool expect_bug = arg_u64(argc, argv, "--expect-bug", 0) != 0;

  std::atomic<std::uint64_t> next{start};
  std::atomic<std::uint64_t> first_bad{~0ull};
  std::mutex mu;
  Stats total;
  std::uint64_t completed = 0, zero_ack_runs = 0, bad_seed = ~0ull;
  Violation bad;
  const auto t0 = std::chrono::steady_clock::now();
  auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };

  auto worker = [&] {
    while (true) {
      const std::uint64_t seed = next++;
      if (seed >= start + seeds || seed > first_bad) return;
      if (minutes && elapsed() > static_cast<double>(minutes) * 60) return;
      try {
        World w(seed, opt);
        const Stats s = w.run();
        std::lock_guard lock(mu);
        total.add(s);
        ++completed;
        zero_ack_runs += s.acked_during_faults == 0;
      } catch (const Violation& v) {
        std::lock_guard lock(mu);
        if (seed < bad_seed) {
          bad_seed = seed;
          bad = v;
          first_bad = seed;
        }
      }
    }
  };
  std::vector<std::thread> pool;
  for (unsigned i = 0; i < threads; ++i) pool.emplace_back(worker);
  for (auto& t : pool) t.join();
  const double secs = elapsed();

  const bool found = bad_seed != ~0ull;
  if (found) {
    std::printf("VIOLATION of \"%s\": %s\n  reproduce with: %s --seed %llu\n", bad.invariant.c_str(), bad.detail.c_str(),
                argv[0], u(bad_seed));
  }
  std::printf("%llu seeds passed in %.1f s; %.1f virtual hours, %llu crashes (%llu power losses), %llu partitions, "
              "%llu elections, %llu acknowledged (%llu during faults), %llu duplicates suppressed, trace %016llx\n",
              u(completed), secs, static_cast<double>(total.virtual_us) / 3.6e9, u(total.crashes), u(total.power_losses),
              u(total.partitions + total.one_way_partitions), u(total.elections_won), u(total.acknowledged),
              u(total.acked_during_faults), u(total.duplicates_suppressed), u(total.trace_hash));

  if (const char* path = arg_str(argc, argv, "--json")) {
    std::FILE* f = std::fopen(path, "w");
    if (!f) return 2;
    std::fprintf(f, "{\n  \"first_seed\": %llu,\n  \"seeds_passed\": %llu,\n  \"violation\": %s,\n", u(start), u(completed),
                 found ? "true" : "false");
    if (found)
      std::fprintf(f, "  \"violation_seed\": %llu,\n  \"invariant\": \"%s\",\n  \"detail\": \"%s\",\n", u(bad_seed),
                   bad.invariant.c_str(), bad.detail.c_str());
    const std::pair<const char*, std::uint64_t> fields[] = {
        {"virtual_seconds", total.virtual_us / 1000000},
        {"events", total.events},
        {"crashes", total.crashes},
        {"power_losses", total.power_losses},
        {"crashes_mid_disk_operation", total.mid_io_crashes},
        {"crashes_right_after_a_vote_or_election", total.ambushes},
        {"node_starts", total.restarts},
        {"partitions_two_way", total.partitions},
        {"partitions_one_way", total.one_way_partitions},
        {"heals", total.heals},
        {"messages_sent", total.messages},
        {"messages_dropped", total.dropped},
        {"messages_duplicated", total.duplicated},
        {"messages_blocked_by_partition", total.blocked},
        {"unsynced_bytes_lost", total.disk.lost_bytes},
        {"torn_tails", total.disk.torn_tails},
        {"directory_changes_lost", total.disk.lost_dir_ops},
        {"disk_syncs", total.disk.syncs},
        {"terms_with_a_leader", total.elections_won},
        {"committed_entries", total.committed_entries},
        {"snapshots_received", total.snapshots_installed},
        {"most_events_in_flight", total.max_queue},
        {"requests_submitted", total.submitted},
        {"requests_acknowledged", total.acknowledged},
        {"requests_acknowledged_during_faults", total.acked_during_faults},
        {"seeds_with_no_ack_during_faults", zero_ack_runs},
        {"client_retransmits", total.retransmits},
        {"duplicate_requests_suppressed", total.duplicates_suppressed},
    };
    for (const auto& [name, v] : fields) std::fprintf(f, "  \"%s\": %llu,\n", name, u(v));
    std::fprintf(f, "  \"trace_hash_xor\": \"%016llx\",\n  \"wall_seconds\": %.1f,\n  \"threads\": %u\n}\n", u(total.trace_hash),
                 secs, threads);
    std::fclose(f);
  }
  if (expect_bug) return found ? 0 : 1;
  return found ? 1 : 0;
}
