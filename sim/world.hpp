// Deterministic simulation of a three-node cluster, its network, disks and clients.
//
// One thread, virtual time, one seed. The seed picks the cluster's tuning, the workload and every fault. All
// randomness comes from one generator and events with equal times run in creation order, so a seed always
// produces the same execution, summarised in a trace hash.
#pragma once
#include <algorithm>
#include <cstdio>
#include <memory>

#include "checker.hpp"
#include "rex/client_session.hpp"
#include "rex/workload.hpp"
#include "sim_disk.hpp"

namespace rex::sim {

struct Stats {
  std::uint64_t virtual_us = 0, events = 0, trace_hash = 0;
  std::uint64_t crashes = 0, power_losses = 0, mid_io_crashes = 0, ambushes = 0, restarts = 0;
  std::uint64_t partitions = 0, one_way_partitions = 0, heals = 0;
  std::uint64_t messages = 0, dropped = 0, duplicated = 0, blocked = 0;
  std::uint64_t elections_won = 0, committed_entries = 0, snapshots_installed = 0;
  std::uint64_t max_queue = 0, submitted = 0, acknowledged = 0, acked_during_faults = 0, retransmits = 0, duplicates_suppressed = 0;
  DiskStats disk;

  void add(const Stats& o) {
    virtual_us += o.virtual_us;
    events += o.events;
    trace_hash ^= o.trace_hash;
    crashes += o.crashes;
    power_losses += o.power_losses;
    mid_io_crashes += o.mid_io_crashes;
    ambushes += o.ambushes;
    restarts += o.restarts;
    partitions += o.partitions;
    one_way_partitions += o.one_way_partitions;
    heals += o.heals;
    messages += o.messages;
    dropped += o.dropped;
    duplicated += o.duplicated;
    blocked += o.blocked;
    elections_won += o.elections_won;
    committed_entries += o.committed_entries;
    snapshots_installed += o.snapshots_installed;
    max_queue = std::max(max_queue, o.max_queue);
    submitted += o.submitted;
    acknowledged += o.acknowledged;
    acked_during_faults += o.acked_during_faults;
    retransmits += o.retransmits;
    duplicates_suppressed += o.duplicates_suppressed;
    disk.syncs += o.disk.syncs;
    disk.lost_bytes += o.disk.lost_bytes;
    disk.torn_tails += o.disk.torn_tails;
    disk.lost_dir_ops += o.disk.lost_dir_ops;
  }
};

struct Options {
  bool trace = false;   // print every event
  bool faults = true;
};

class World {
 public:
  static constexpr std::uint32_t kNodes = 3;

  World(std::uint64_t seed, const Options& opt) : opt_(opt), rng_(mix64(seed + 0x5eed)) {
    // Tuning drawn from the seed so that a campaign covers many shapes of cluster and workload.
    cfg_.exchange.engine = EngineConfig{2, static_cast<std::uint32_t>(rng_.chance(1, 4) ? 32 : 2048), 64};
    cfg_.exchange.max_sessions = 8;
    cfg_.exchange.session_window = 16;
    cfg_.raft.nodes = kNodes;
    cfg_.raft.max_append_entries = rng_.chance(1, 3) ? 1 : rng_.range(1, 64);
    cfg_.raft.max_inflight_entries = rng_.range(1, 1024);
    cfg_.snapshot_every = rng_.chance(1, 5) ? 1000000 : rng_.range(10, 400);
    // With a large value a follower that was away catches up through a long run of small appends.
    cfg_.snapshot_retain = rng_.chance(1, 2) ? rng_.below(40) : rng_.below(3000);
    cfg_.max_batch = rng_.range(1, 32);
    if (rng_.chance(1, 3)) cfg_.max_uncommitted = rng_.range(3, 40);  // makes the leader answer Busy
    fault_end_ = opt.faults ? rng_.range(1'000'000, 6'000'000) : 1'000'000;
    fault_mean_ = rng_.range(20'000, 400'000);
    base_delay_ = rng_.range(50, 5'000);
    jitter_ = rng_.range(10, 10'000);
    sync_us_ = rng_.range(50, 10'000);
    crash_bias_ = rng_.range(1, 8);
    // Short, tightly spaced election timeouts make split votes and rival candidates common.
    cfg_.raft.election_ticks = static_cast<std::uint32_t>(rng_.chance(1, 2) ? 10 : rng_.range(3, 10));
    ambush_permille_ = rng_.chance(1, 2) ? 0 : rng_.range(20, 300);
    straggler_permille_ = rng_.chance(1, 2) ? 20 : rng_.range(20, 300);
    straggler_us_ = rng_.range(5'000, 200'000);
    quick_restart_pct_ = rng_.range(10, 95);
    set_loss();
    checker_ = std::make_unique<Checker>(kNodes, cfg_.exchange.engine);
    nodes_.resize(kNodes + 1);
    for (raft::NodeId n = 1; n <= kNodes; ++n) {
      nodes_[n].disk = std::make_unique<SimDisk>();
      nodes_[n].tick_us = kTickUs;
      start(n);
    }
    const std::uint32_t clients = static_cast<std::uint32_t>(rng_.range(1, 4));
    for (std::uint32_t c = 1; c <= clients; ++c) {
      WorkloadConfig wc;
      wc.symbols = 2;
      wc.half_spread = 6;
      wc.recent_ids = 40;
      wc.id_base = make_order_id(c, 0);
      clients_.push_back(Client{ClientSession(c, rng_.range(1, 16)), Workload(wc, rng_.next()),
                                static_cast<raft::NodeId>(rng_.range(1, kNodes)), 0, 0, rng_.range(500, 20'000)});
      schedule(rng_.below(5000), Kind::ClientStep, c);
      schedule(kClientTimer, Kind::ClientTimer, c);
    }
    if (opt.faults) schedule(rng_.below(2 * fault_mean_), Kind::Fault, 0);
    schedule(fault_end_, Kind::EndFaults, 0);
  }

  // Runs to completion. Throws Violation.
  Stats run() {
    const std::uint64_t deadline = fault_end_ + kRecoveryLimit;
    while (!finished()) {
      stats_.max_queue = std::max<std::uint64_t>(stats_.max_queue, heap_.size());
      if (heap_.size() > kMaxInFlight) Checker::fail("progress", "message storm: the cluster floods its own network");
      if (heap_.empty()) Checker::fail("progress", "simulation ran out of events");
      std::pop_heap(heap_.begin(), heap_.end(), Later{});
      Ev e = std::move(heap_.back());
      heap_.pop_back();
      now_ = e.t;
      if (now_ > deadline)
        Checker::fail("progress", "cluster did not finish all requests and converge within " +
                                      std::to_string(kRecoveryLimit / 1000000) + " s after the last fault");
      ++stats_.events;
      trace(e);
      dispatch(e);
    }
    std::map<std::uint64_t, std::vector<Ack>> acks;
    for (std::size_t c = 0; c < clients_.size(); ++c) acks[c + 1] = clients_[c].acks;
    checker_->check_history(acks);
    for (raft::NodeId n = 1; n <= kNodes; ++n) checker_->check_final_state(n, *nodes_[n].replica);
    stats_.virtual_us = now_;
    stats_.trace_hash = hash_;
    stats_.elections_won = checker_->leaders();
    stats_.committed_entries = checker_->committed();
    for (raft::NodeId n = 1; n <= kNodes; ++n) {
      const DiskStats& d = nodes_[n].disk->stats;
      stats_.disk.syncs += d.syncs;
      stats_.disk.lost_bytes += d.lost_bytes;
      stats_.disk.torn_tails += d.torn_tails;
      stats_.disk.lost_dir_ops += d.lost_dir_ops;
      stats_.duplicates_suppressed = std::max(stats_.duplicates_suppressed, nodes_[n].replica->exchange().duplicates());
    }
    return stats_;
  }

  const Stats& stats() const { return stats_; }
  std::uint64_t now() const { return now_; }

 private:
  static constexpr std::uint64_t kTickUs = 10'000;
  static constexpr std::uint64_t kClientTimer = 50'000;
  static constexpr std::uint64_t kClientTimeout = 300'000;
  static constexpr std::uint64_t kRetryPause = 5'000;
  static constexpr std::uint64_t kRecoveryLimit = 30'000'000;
  static constexpr std::size_t kMaxInFlight = 50'000;  // a healthy run stays far below this
  static constexpr std::uint64_t kOpsAfterFaults = 20;

  enum class Kind : std::uint8_t { Tick, Message, SyncDone, Restart, Fault, EndFaults, ToNode, ToClient, ClientStep, ClientTimer, ClientRetry, MutedCrash };
  struct Ev {
    std::uint64_t t, id;
    Kind kind;
    std::uint32_t target;
    std::uint64_t incarnation;
    std::uint32_t from;
    Bytes data;
  };
  struct Later {
    bool operator()(const Ev& a, const Ev& b) const { return a.t != b.t ? a.t > b.t : a.id > b.id; }
  };
  struct Node {
    std::unique_ptr<SimDisk> disk;
    std::unique_ptr<Storage> storage;
    std::unique_ptr<Replica> replica;
    std::uint64_t incarnation = 0;
    std::uint64_t tick_us = 0;
    std::vector<raft::Write> pending;
    std::uint64_t syncing = 0;  // seq being made durable; 0 if the disk is idle
    std::uint64_t sync_factor = 1;
    raft::Term led_term = 0;            // latest term this node was seen leading, and
    raft::Index first_own_index = 0;    // the index of its first entry in that term
    bool up() const { return replica != nullptr; }
  };
  struct Client {
    ClientSession session;
    Workload load;
    raft::NodeId target;
    std::uint64_t last_progress, last_resend;
    std::uint64_t think_us;
    std::uint64_t after_faults = 0;
    bool retry_scheduled = false;
    std::vector<Ack> acks{};
  };

  void schedule(std::uint64_t delay, Kind k, std::uint32_t target, std::uint64_t inc = 0, std::uint32_t from = 0,
                Bytes data = {}) {
    heap_.push_back(Ev{now_ + delay, next_id_++, k, target, inc, from, std::move(data)});
    std::push_heap(heap_.begin(), heap_.end(), Later{});
  }

  void trace(const Ev& e) {
    hash_ = hash_combine(hash_, e.t);
    hash_ = hash_combine(hash_, static_cast<std::uint64_t>(e.kind) << 32 | e.target);
    if (!e.data.empty()) hash_ = hash_bytes(e.data.data(), e.data.size(), hash_);
    if (!opt_.trace) return;
    static const char* const names[] = {"tick",       "message", "sync_done", "restart",     "fault",
                                        "end_faults", "request", "reply",     "client_step", "client_timer", "client_retry", "muted_crash"};
    if (e.kind != Kind::Tick && e.kind != Kind::ClientStep && e.kind != Kind::ClientTimer) {
      std::printf("%10.3f ms  %-10s to=%u from=%u", static_cast<double>(e.t) / 1000, names[static_cast<int>(e.kind)],
                  e.target, e.from);
      if (e.kind == Kind::Message) {
        if (const auto m = decode_message(e.data)) {
          static const char* const mt[] = {"?", "prevote", "prevote_resp", "vote", "vote_resp", "append", "append_resp", "snapshot"};
          std::printf(" %s term=%llu index=%llu log_term=%llu commit=%llu entries=%zu%s", mt[static_cast<int>(m->type)],
                      ull(m->term), ull(m->index), ull(m->log_term), ull(m->commit), m->entries.size(),
                      m->reject ? " reject" : "");
        }
      }
      if (e.kind == Kind::ToNode) std::printf(" client=%llu seq=%llu", ull(Reader(e.data).get<Request>().client), ull(Reader(e.data).get<Request>().seq));
      if (e.kind == Kind::ToClient) {
        const auto r = Reader(e.data).get<Reply>();
        std::printf(" seq=%llu status=%d leader=%d", ull(r.seq), static_cast<int>(r.status), r.leader);
      }
      std::printf("\n");
    }
  }
  static unsigned long long ull(std::uint64_t v) { return v; }
  void note(const char* what, std::uint32_t node) {
    hash_ = hash_combine(hash_, node);
    if (opt_.trace) std::printf("%10.3f ms  ** %s node=%u\n", static_cast<double>(now_) / 1000, what, node);
  }

  void dispatch(Ev& e) {
    switch (e.kind) {
      case Kind::Tick:
      case Kind::SyncDone:
      case Kind::Message:
      case Kind::ToNode: return on_node_event(e);
      case Kind::Restart:
        if (!nodes_[e.target].up() && nodes_[e.target].incarnation == e.incarnation) start(e.target);
        return;
      case Kind::Fault:
        if (now_ >= fault_end_) return;
        inject();
        return schedule(1 + rng_.below(2 * fault_mean_), Kind::Fault, 0);
      case Kind::EndFaults: return end_faults();
      case Kind::MutedCrash:
        for (std::uint32_t o = 1; o <= kNodes; ++o) cut_[e.target][o] = false;
        if (nodes_[e.target].up() && nodes_[e.target].incarnation == e.incarnation && !faults_over_) crash(e.target);
        return;
      case Kind::ToClient: return on_reply(e);
      case Kind::ClientStep: return client_step(e.target);
      case Kind::ClientTimer: return client_timer(e.target);
      case Kind::ClientRetry:
        clients_[e.target - 1].retry_scheduled = false;
        return resend(clients_[e.target - 1]);
    }
  }

  // --- nodes ---

  void start(raft::NodeId id) {
    Node& n = nodes_[id];
    ++n.incarnation;
    ++stats_.restarts;
    n.storage = std::make_unique<Storage>(*n.disk);
    try {
      raft::Restored state = n.storage->recover();
      checker_->on_restart(id, state);
      ReplicaConfig cfg = cfg_;
      cfg.raft.id = id;
      cfg.raft.seed = rng_.next();
      n.replica = std::make_unique<Replica>(cfg, std::move(state), checker_.get());
    } catch (const CrashNow&) {
      ++stats_.mid_io_crashes;
      return crash(id);
    } catch (const std::exception& ex) {
      Checker::fail("recovery", std::string("node could not restart: ") + ex.what());
    }
    note("start", id);
    schedule(rng_.below(n.tick_us), Kind::Tick, id, n.incarnation);
  }

  void crash(raft::NodeId id) {
    Node& n = nodes_[id];
    const bool power = rng_.chance(2, 3);
    ++stats_.crashes;
    stats_.power_losses += power;
    n.replica.reset();
    n.storage.reset();
    n.pending.clear();
    n.syncing = 0;
    n.disk->crash(rng_, power);
    ++n.incarnation;  // events addressed to the old process are ignored
    note(power ? "power loss" : "process crash", id);
    const std::uint64_t down = faults_over_ ? 1000 : rng_.chance(quick_restart_pct_, 100) ? rng_.below(5'000) : rng_.below(1'500'000);
    schedule(down, Kind::Restart, id, n.incarnation);
  }

  void on_node_event(Ev& e) {
    Node& n = nodes_[e.target];
    if (!n.up()) return;
    if ((e.kind == Kind::Tick || e.kind == Kind::SyncDone) && e.incarnation != n.incarnation) return;
    try {
      if (e.kind == Kind::Tick) {
        n.replica->tick();
        schedule(n.tick_us, Kind::Tick, e.target, n.incarnation);
      } else if (e.kind == Kind::Message) {
        auto m = decode_message(e.data);
        if (!m) Checker::fail("codec", "message did not decode");
        if (m->type == raft::MsgType::Snapshot) ++stats_.snapshots_installed;
        n.replica->on_message(std::move(*m));
      } else if (e.kind == Kind::ToNode) {
        Reader r(e.data);
        n.replica->on_request(r.get<Request>());
      } else {
        n.storage->sync();
        n.replica->on_persisted(n.syncing);
        n.syncing = 0;
      }
      drain(e.target);
    } catch (const CrashNow&) {
      ++stats_.mid_io_crashes;
      crash(e.target);
    } catch (const std::exception& ex) {
      Checker::fail("internal error", ex.what());
    }
  }

  bool lie_in_wait() { return opt_.faults && now_ < fault_end_ && rng_.below(1000) < ambush_permille_; }

  void drain(raft::NodeId id) {
    Node& n = nodes_[id];
    ReplicaOutput o = n.replica->poll();
    if (o.write) {
      checker_->on_write(id, *o.write);
      n.pending.push_back(std::move(*o.write));
    }
    checker_->on_step(id, n.replica->raft());
    bool ambush = false;
    const raft::Raft& raft = n.replica->raft();
    if (raft.is_leader() && n.led_term != raft.term()) {
      n.led_term = raft.term();
      n.first_own_index = raft.last_index();
    }
    // A leader that has not yet committed an entry of its own term is where Figure 8 lives.
    // Either kill it on the spot, or cut its outgoing links first so that its latest entries reach only its own
    // disk before it dies.
    if (raft.is_leader() && raft.commit_index() < n.first_own_index && lie_in_wait()) {
      if (rng_.chance(1, 2)) {
        ambush = true;
      } else {
        ++stats_.one_way_partitions;
        note("mute new leader", id);
        for (std::uint32_t to = 1; to <= kNodes; ++to)
          if (to != id) cut_[id][to] = true;
        schedule(rng_.range(1'000, 60'000), Kind::MutedCrash, id, n.incarnation);
      }
    }
    for (const raft::Message& m : o.messages) {
      Bytes b;
      encode_message(b, m);
      transmit(id, m.to, Kind::Message, m.to, std::move(b));
      // Moments where a crash is most likely to expose a missing sync or a forgotten promise.
      const bool promise = (m.type == raft::MsgType::VoteResp && !m.reject) || m.type == raft::MsgType::Vote;
      ambush = ambush || (promise && lie_in_wait());
    }
    for (const Reply& r : o.replies) {
      Bytes b;
      Writer(b).put(r);
      transmit(id, kClientSide, Kind::ToClient, static_cast<std::uint32_t>(r.client), std::move(b));
    }
    if (ambush) {
      ++stats_.ambushes;
      return crash(id);
    }
    // Group commit: everything issued while the disk was busy goes into the next sync.
    if (n.syncing == 0 && !n.pending.empty()) {
      n.syncing = n.pending.back().seq;
      const auto batch = std::exchange(n.pending, {});
      for (const raft::Write& w : batch) n.storage->write(w);
      schedule((1 + rng_.below(2 * sync_us_)) * n.sync_factor, Kind::SyncDone, id, n.incarnation);
    }
  }

  // --- network ---

  static constexpr std::uint32_t kClientSide = 0;  // all clients share one position in the partition matrix

  void transmit(std::uint32_t from, std::uint32_t to, Kind kind, std::uint32_t target, Bytes data) {
    ++stats_.messages;
    if (cut_[from][to]) {
      ++stats_.blocked;
      return;
    }
    if (rng_.below(1000) < drop_permille_) {
      ++stats_.dropped;
      return;
    }
    if (rng_.below(1000) < dup_permille_) {
      ++stats_.duplicated;
      schedule(delay(), kind, target, 0, from, data);
    }
    schedule(delay(), kind, target, 0, from, std::move(data));
  }
  std::uint64_t delay() {
    // Mostly short with an occasional long straggler, which is what produces reordering.
    const std::uint64_t d = base_delay_ + rng_.below(jitter_);
    return rng_.below(1000) < straggler_permille_ && !faults_over_ ? d + rng_.below(straggler_us_) : d;
  }
  void set_loss() {
    drop_permille_ = !opt_.faults || rng_.chance(1, 3) ? 0 : rng_.below(rng_.chance(1, 4) ? 300 : 50);
    dup_permille_ = !opt_.faults || rng_.chance(1, 3) ? 0 : rng_.below(100);
  }

  // --- faults ---

  void inject() {
    const auto node = static_cast<raft::NodeId>(rng_.range(1, kNodes));
    raft::NodeId leader = 0;
    for (raft::NodeId n = 1; n <= kNodes; ++n)
      if (nodes_[n].up() && nodes_[n].replica->raft().is_leader()) leader = n;
    const std::uint64_t roll = rng_.below(12 + crash_bias_);
    if (roll >= 12) {  // crash, half of the time aimed at the leader
      const raft::NodeId victim = leader && rng_.chance(1, 2) ? leader : node;
      if (nodes_[victim].up()) crash(victim);
    } else if (roll == 0) {
      note("crash all", 0);
      for (raft::NodeId n = 1; n <= kNodes; ++n)
        if (nodes_[n].up()) crash(n);
    } else if (roll <= 2) {
      nodes_[node].disk->crash_after(static_cast<std::uint32_t>(rng_.range(1, 12)));
    } else if (roll <= 4) {  // isolate one node completely, sometimes from clients too
      ++stats_.partitions;
      note("isolate", node);
      const std::uint32_t first = rng_.chance(1, 3) ? kClientSide : 1;
      for (std::uint32_t o = first; o <= kNodes; ++o)
        if (o != node) cut_[node][o] = cut_[o][node] = true;
    } else if (roll == 5) {  // one direction only: can hear but not speak, or the reverse
      ++stats_.one_way_partitions;
      note("one-way isolate", node);
      const bool outgoing = rng_.chance(1, 2);
      for (std::uint32_t o = 1; o <= kNodes; ++o)
        if (o != node) (outgoing ? cut_[node][o] : cut_[o][node]) = true;
    } else if (roll == 6) {  // a single link, one way
      ++stats_.one_way_partitions;
      const auto other = static_cast<raft::NodeId>(rng_.range(1, kNodes));
      note("cut one link", node);
      if (other != node) cut_[node][other] = true;
    } else if (roll <= 9) {
      heal();
    } else if (roll == 10) {
      set_loss();
      nodes_[node].sync_factor = rng_.chance(1, 2) ? 1 : rng_.range(2, 50);
    } else {  // clock drift: this node's idea of a tick becomes 0.5x to 2x
      nodes_[node].tick_us = rng_.range(kTickUs / 2, kTickUs * 2);
    }
  }
  void heal() {
    ++stats_.heals;
    note("heal", 0);
    for (auto& row : cut_)
      for (bool& c : row) c = false;
  }
  void end_faults() {
    faults_over_ = true;
    heal();
    drop_permille_ = dup_permille_ = 0;
    for (const Client& c : clients_)
      for (const Ack& a : c.acks) stats_.acked_during_faults += a.done;
    for (raft::NodeId n = 1; n <= kNodes; ++n) {
      nodes_[n].disk->crash_after(0);
      nodes_[n].sync_factor = 1;
      if (!nodes_[n].up()) schedule(rng_.below(100'000), Kind::Restart, n, nodes_[n].incarnation);
    }
  }

  // --- clients ---

  void send_request(Client& c, const Request& q) {
    Bytes b;
    Writer(b).put(q);
    transmit(kClientSide, c.target, Kind::ToNode, c.target, std::move(b));
  }
  void resend(Client& c) {
    c.last_resend = now_;
    c.session.unacknowledged([&](const Request& q) {
      ++stats_.retransmits;
      send_request(c, q);
    });
  }
  void client_step(std::uint32_t id) {
    Client& c = clients_[id - 1];
    if (faults_over_ && c.after_faults >= kOpsAfterFaults) return;
    if (c.session.can_submit()) {
      const Request q = c.session.submit(c.load.next());
      if (c.session.in_flight() == 1) c.last_progress = now_;
      Ack a;
      a.invoked = now_;
      a.request = q;
      c.acks.push_back(a);
      ++stats_.submitted;
      c.after_faults += faults_over_;
      send_request(c, q);
    }
    schedule(1 + rng_.below(2 * c.think_us), Kind::ClientStep, id);
  }
  void client_timer(std::uint32_t id) {
    Client& c = clients_[id - 1];
    if (c.session.in_flight() && now_ - c.last_progress > kClientTimeout && now_ - c.last_resend > kClientTimeout) {
      c.target = static_cast<raft::NodeId>(rng_.range(1, kNodes));
      resend(c);
    }
    schedule(kClientTimer, Kind::ClientTimer, id);
  }
  void on_reply(const Ev& e) {
    Client& c = clients_[e.target - 1];
    Reader r(e.data);
    const auto rep = r.get<Reply>();
    if (rep.status == Status::Ok) {
      Ack& a = c.acks.at(static_cast<std::size_t>(rep.seq - 1));
      if (a.done && !(a.result == rep.result))
        Checker::fail("stable result", "a repeated request returned a different result");
      if (c.session.on_reply(rep)) {
        a.done = true;
        a.acked = now_;
        a.result = rep.result;
        c.last_progress = now_;
        ++stats_.acknowledged;
      }
      return;
    }
    if (rep.status == Status::Expired || rep.status == Status::NoSession) {
      // Allowed only for a stale duplicate of something already answered.
      if (rep.status == Status::NoSession || !c.acks.at(static_cast<std::size_t>(rep.seq - 1)).done)
        Checker::fail("session", "an unanswered request was refused for good");
      return;
    }
    // NotLeader, Gap or Busy: send everything again, but let a burst of refusals cause only one resend.
    if (rep.status == Status::NotLeader)
      c.target = rep.leader ? rep.leader : static_cast<raft::NodeId>(rng_.range(1, kNodes));
    if (c.retry_scheduled) return;
    c.retry_scheduled = true;
    schedule(kRetryPause, Kind::ClientRetry, e.target);
  }

  bool finished() const {
    if (!faults_over_) return false;
    for (const Client& c : clients_)
      if (c.after_faults < kOpsAfterFaults || c.session.in_flight()) return false;
    for (raft::NodeId n = 1; n <= kNodes; ++n)
      if (!nodes_[n].up() || nodes_[n].replica->raft().applied_index() != checker_->committed()) return false;
    return true;
  }

  Options opt_;
  Rng rng_;
  ReplicaConfig cfg_;
  std::uint64_t now_ = 0, next_id_ = 0, hash_ = 0;
  std::vector<Ev> heap_;
  std::unique_ptr<Checker> checker_;
  std::vector<Node> nodes_;
  std::vector<Client> clients_;
  bool cut_[kNodes + 1][kNodes + 1] = {};
  bool faults_over_ = false;
  std::uint64_t fault_end_ = 0, fault_mean_ = 0, base_delay_ = 0, jitter_ = 0, sync_us_ = 0, crash_bias_ = 0;
  std::uint64_t ambush_permille_ = 0, straggler_permille_ = 0, straggler_us_ = 1, quick_restart_pct_ = 50;
  std::uint64_t drop_permille_ = 0, dup_permille_ = 0;
  Stats stats_;
};

}  // namespace rex::sim
