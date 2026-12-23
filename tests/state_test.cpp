// Codec, storage recovery, sessions, snapshots, and determinism of the simulator.
#include "../sim/world.hpp"
#include <filesystem>

#include "rex/posix_disk.hpp"
#include "test_util.hpp"

using namespace rex;

namespace {

void crc_known_answer() {
  const char* s = "123456789";
  CHECK_EQ(crc32c(ByteView(reinterpret_cast<const std::uint8_t*>(s), 9)), 0xe3069283u);
}

raft::Message sample_message() {
  raft::Message m;
  m.type = raft::MsgType::Append;
  m.from = 1;
  m.to = 2;
  m.term = 9;
  m.index = 41;
  m.entries.push_back({9, 42, std::make_shared<const Bytes>(Bytes{1, 2, 3})});
  m.entries.push_back({9, 43, nullptr});
  m.snapshot = std::make_shared<const Bytes>(Bytes(100, 7));
  return m;
}

void message_round_trip_and_damage() {
  Bytes b;
  encode_message(b, sample_message());
  const auto m = decode_message(b);
  CHECK(m && m->entries.size() == 2 && *m->entries[0].data == Bytes({1, 2, 3}) && !m->entries[1].data);
  Bytes again;
  encode_message(again, *m);
  CHECK(again == b);
  for (std::size_t n = 0; n < b.size(); ++n) CHECK(!decode_message(ByteView(b.data(), n)));
  Rng rng(3);
  for (int i = 0; i < 200000; ++i) {  // must never read out of bounds or allocate wildly
    Bytes x = b;
    for (std::uint64_t k = rng.range(1, 4); k > 0; --k) x[rng.below(x.size())] = static_cast<std::uint8_t>(rng.next());
    (void)decode_message(x);
  }
}

raft::Entry entry(raft::Term t, raft::Index i, std::size_t size = 3000) {
  return {t, i, std::make_shared<const Bytes>(Bytes(size, static_cast<std::uint8_t>(i)))};
}

void storage_survives_power_loss() {
  std::uint64_t torn = 0;
  for (std::uint64_t seed = 1; seed <= 500; ++seed) {
    Rng rng(seed);
    sim::SimDisk disk;
    raft::Write synced, lost;
    synced.hard_state = raft::HardState{3, 2};
    synced.entries = {entry(1, 1), entry(1, 2), entry(1, 3), entry(2, 2)};  // index 2 rewritten, 3 dropped
    lost.hard_state = raft::HardState{4, 1};
    lost.entries = {entry(4, 3), entry(4, 4)};
    {
      Storage s(disk);
      CHECK(s.recover().entries.empty());
      s.write(synced);
      s.sync();
      s.write(lost);
    }
    disk.crash(rng, true);
    torn += disk.stats.torn_tails;
    for (int again = 0; again < 2; ++again) {
      const raft::Restored r = Storage(disk).recover();
      CHECK(r.entries.size() >= 2 && r.entries.size() <= 4);
      CHECK_EQ(r.entries[1].term, 2u);
      CHECK(r.hard_state == *synced.hard_state || r.hard_state == *lost.hard_state);
      for (const auto& e : r.entries) CHECK(*e.data == *entry(0, e.index).data);
    }
  }
  CHECK(torn > 50);
}

// The real disk pre-extends files with zeros. Recovery must stop there and keep everything before.
void posix_disk_recovers_from_preallocated_file() {
  const std::string dir = "state_test_data";
  std::filesystem::remove_all(dir);
  std::vector<raft::Entry> all;
  for (int start = 0; start < 3; ++start) {
    PosixDisk disk(dir, true);
    Storage s(disk);
    const raft::Restored r = s.recover();
    CHECK_EQ(r.entries.size(), all.size());
    for (std::size_t i = 0; i < all.size(); ++i) CHECK(r.entries[i].index == i + 1 && *r.entries[i].data == *all[i].data);
    for (int k = 0; k < 40; ++k) {  // crosses several 4 MiB extensions
      all.push_back(entry(1, all.size() + 1, 300000));
      raft::Write w;
      w.entries = {all.back()};
      s.write(w);
      s.sync();
    }
  }
  std::filesystem::remove_all(dir);
}

// Crash inside every single disk operation of a snapshot switch, and of the recovery that follows.
void storage_survives_crash_at_every_step() {
  for (std::uint32_t step = 1; step < 12; ++step) {
    for (std::uint32_t second = 0; second < 8; ++second) {
      for (std::uint64_t seed = 0; seed < 20; ++seed) {
        Rng rng(seed);
        sim::SimDisk disk;
        try {
          Storage s(disk);
          s.recover();
          raft::Write w;
          w.hard_state = raft::HardState{1, 1};
          w.entries = {entry(1, 1), entry(1, 2), entry(1, 3)};
          s.write(w);
          s.sync();
          raft::Write snap;
          snap.snapshot = raft::Snapshot{2, 1, std::make_shared<const Bytes>(Bytes(5000, 5))};
          snap.hard_state = w.hard_state;
          snap.entries = {entry(1, 3)};
          disk.crash_after(step);
          s.write(snap);
          s.sync();
        } catch (const sim::CrashNow&) {
        }
        disk.crash(rng, true);
        try {
          disk.crash_after(second);
          Storage(disk).recover();
        } catch (const sim::CrashNow&) {
        }
        disk.crash(rng, true);
        const raft::Restored r = Storage(disk).recover();
        CHECK_EQ(r.hard_state.term, 1u);
        CHECK_EQ(r.snapshot.index + r.entries.size(), 3u);
      }
    }
  }
}

ExchangeConfig small() { return ExchangeConfig{EngineConfig{2, 256, 32}, 4, 8}; }

Request order(std::uint64_t client, std::uint64_t seq, Side side, Price p, Qty q) {
  Command c;
  c.order = make_order_id(static_cast<ClientId>(client), static_cast<std::uint32_t>(seq));
  c.side = side;
  c.price = p;
  c.qty = q;
  return Request{client, seq, c};
}

void sessions_execute_once() {
  Exchange x(small());
  const Request sell = order(1, 1, Side::Sell, 100, 10), buy = order(2, 1, Side::Buy, 100, 4);
  x.execute(sell);
  const Reply first = x.execute(buy);
  CHECK(first.status == Status::Ok && first.result.filled == 4 && first.result.notional == 400);
  const auto h = x.state_hash();
  CHECK(x.execute(buy) == first);
  CHECK_EQ(x.state_hash(), h);
  CHECK(x.execute(order(2, 3, Side::Buy, 100, 1)).status == Status::Gap);
  CHECK(x.execute(order(3, 2, Side::Buy, 100, 1)).status == Status::Gap);
  CHECK(x.execute(order(0, 1, Side::Buy, 100, 1)).status == Status::NoSession);
  CHECK_EQ(x.state_hash(), h);
  for (std::uint64_t s = 2; s <= 9; ++s) CHECK(x.execute(order(2, s, Side::Buy, 50, 1)).status == Status::Ok);
  CHECK(x.execute(buy).status == Status::Expired);  // window is 8
  CHECK(x.execute(order(2, 2, Side::Buy, 50, 1)).status == Status::Ok);
  x.execute(order(3, 1, Side::Buy, 50, 1));
  x.execute(order(4, 1, Side::Buy, 50, 1));
  CHECK(x.execute(order(5, 1, Side::Buy, 50, 1)).status == Status::NoSession);  // table holds 4
}

void clients_cannot_touch_each_others_orders() {
  Exchange x(small());
  x.execute(order(1, 1, Side::Sell, 100, 10));
  Command cancel;
  cancel.type = CmdType::Cancel;
  cancel.order = make_order_id(1, 1);
  CHECK(x.execute(Request{2, 1, cancel}).result.reason == Reason::NotOwner);
  CHECK_EQ(x.engine().book().size(), 1u);
  CHECK(x.execute(Request{1, 2, cancel}).result.reason == Reason::UserCancel);
}

void snapshot_restores_identical_behaviour() {
  const ExchangeConfig cfg{EngineConfig{2, 200, 16}, 4, 8};
  WorkloadConfig wc;
  wc.symbols = 2;
  wc.id_base = make_order_id(1, 0);
  Workload w(wc, 5);
  Exchange a(cfg);
  std::uint64_t seq = 0;
  for (int i = 0; i < 5000; ++i) a.execute(Request{1, ++seq, w.next()});
  Exchange b = Exchange::restore(cfg, a.snapshot());
  CHECK_EQ(a.state_hash(), b.state_hash());
  CHECK(a.snapshot() == b.snapshot());
  for (int i = 0; i < 5000; ++i) {
    const Request q{1, ++seq, w.next()};
    CHECK(a.execute(q) == b.execute(q));
  }
  CHECK_EQ(a.state_hash(), b.state_hash());
  CHECK(b.engine().book().check() == nullptr);
  Bytes s = a.snapshot();
  s.pop_back();
  bool threw = false;
  try {
    Exchange::restore(cfg, s);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
}

void simulation_is_deterministic() {
  std::uint64_t prev = 0;
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    const auto a = sim::World(seed, {}).run();
    const auto b = sim::World(seed, {}).run();
    CHECK_EQ(a.trace_hash, b.trace_hash);
    CHECK_EQ(a.events, b.events);
    CHECK(a.trace_hash != prev);
    prev = a.trace_hash;
  }
}

}  // namespace

int main() {
  RUN(crc_known_answer);
  RUN(message_round_trip_and_damage);
  RUN(storage_survives_power_loss);
  RUN(posix_disk_recovers_from_preallocated_file);
  RUN(storage_survives_crash_at_every_step);
  RUN(sessions_execute_once);
  RUN(clients_cannot_touch_each_others_orders);
  RUN(snapshot_restores_identical_behaviour);
  RUN(simulation_is_deterministic);
}
