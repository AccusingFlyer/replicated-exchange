// Directed tests for the Raft core. Messages are delivered by hand, so each scenario is exact.
#include "rex/raft.hpp"

#include <map>

#include "test_util.hpp"

using namespace rex::raft;

namespace {

Payload bytes(std::uint8_t b) { return std::make_shared<const Bytes>(Bytes{b}); }

struct Node {
  std::unique_ptr<Raft> r;
  Restored disk;  // what is durable
  std::vector<Write> pending;
};

// Three nodes whose messages wait in `net` until delivered. Writes are durable at once unless `slow_disk`.
struct Cluster {
  std::map<NodeId, Node> n;
  std::vector<Message> net;
  bool slow_disk = false;

  Cluster() {
    for (NodeId i = 1; i <= 3; ++i) boot(i);
  }
  void boot(NodeId i) {
    Config c;
    c.id = i;
    c.seed = i;
    n[i].r = std::make_unique<Raft>(c, n[i].disk);
    n[i].pending.clear();
  }
  static void persist(Restored& d, const Write& w) {
    if (w.snapshot) d = Restored{d.hard_state, *w.snapshot, {}};
    if (w.hard_state) d.hard_state = *w.hard_state;
    for (const Entry& e : w.entries) {
      d.entries.resize(static_cast<std::size_t>(e.index - d.snapshot.index - 1));
      d.entries.push_back(e);
    }
  }
  void pump(NodeId i) {
    Output o = n[i].r->take_output();
    for (auto& m : o.messages) net.push_back(m);
    if (!o.write) return;
    n[i].pending.push_back(*o.write);
    if (!slow_disk) flush(i);
  }
  void flush(NodeId i) {
    if (n[i].pending.empty()) return;
    for (const Write& w : n[i].pending) persist(n[i].disk, w);
    const auto seq = n[i].pending.back().seq;
    n[i].pending.clear();
    n[i].r->on_persisted(seq);
    pump(i);
  }
  // Let a node forget the leader it last heard from, so that it is willing to vote.
  void expire(NodeId i) {
    for (int t = 0; t < 10; ++t) n[i].r->tick();
    pump(i);
    net.clear();
  }
  // Deliver everything between nodes for which `link(from, to)` holds; drop the rest.
  template <class F>
  void settle(F link) {
    while (!net.empty()) {
      auto batch = std::exchange(net, {});
      for (auto& m : batch) {
        if (!link(m.from, m.to)) continue;
        const NodeId to = m.to;
        n[to].r->step(std::move(m));
        pump(to);
      }
    }
  }
  void settle() {
    settle([](NodeId, NodeId) { return true; });
  }
  template <class F>
  void elect(NodeId i, F link) {
    for (int t = 0; t < 40 && !n[i].r->is_leader(); ++t) {
      n[i].r->tick();
      pump(i);
      settle(link);
    }
    CHECK(n[i].r->is_leader());
  }
  void elect(NodeId i) {
    elect(i, [](NodeId, NodeId) { return true; });
  }
};

void elects_and_replicates() {
  Cluster c;
  c.elect(1);
  CHECK_EQ(c.n[1].r->propose(bytes(7)), 2u);  // index 1 is the new leader's no-op
  c.pump(1);
  c.settle();
  CHECK_EQ(c.n[1].r->commit_index(), 2u);
  c.n[1].r->tick();  // the next heartbeat carries the commit index
  c.pump(1);
  c.settle();
  CHECK_EQ(c.n[2].r->commit_index(), 2u);
  CHECK_EQ(c.n[3].r->commit_index(), 2u);
  CHECK_EQ(c.n[2].r->propose(bytes(1)), 0u);
}

void minority_cannot_commit() {
  Cluster c;
  c.elect(1);
  c.n[1].r->propose(bytes(1));
  c.pump(1);
  c.settle([](NodeId, NodeId) { return false; });
  CHECK_EQ(c.n[1].r->commit_index(), 1u);
  for (int t = 0; t < 25; ++t) {
    c.n[1].r->tick();
    c.pump(1);
    c.net.clear();
  }
  CHECK(!c.n[1].r->is_leader());  // check-quorum
}

void nothing_is_promised_before_it_is_durable() {
  Cluster c;
  c.slow_disk = true;
  for (int t = 0; t < 40 && c.n[1].r->term() == 0; ++t) {
    c.n[1].r->tick();
    c.pump(1);
    // Deliver only pre-vote traffic.
    auto batch = std::exchange(c.net, {});
    for (auto& m : batch) {
      const NodeId to = m.to;
      c.n[to].r->step(std::move(m));
      c.pump(to);
    }
  }
  CHECK_EQ(c.n[1].r->term(), 1u);
  for (const Message& m : c.net) CHECK(m.type != MsgType::Vote);  // own vote not durable yet
  c.net.clear();
  c.flush(1);
  bool asked = false;
  for (const Message& m : c.net) asked |= m.type == MsgType::Vote;
  CHECK(asked);
  c.settle();
  CHECK(!c.n[1].r->is_leader());  // the voters have not persisted their votes
  c.flush(2);
  c.settle();
  CHECK(c.n[1].r->is_leader());
  // The leader's own copy and the followers' copies count only once durable.
  CHECK_EQ(c.n[1].r->commit_index(), 0u);
  c.flush(2);
  c.settle();
  CHECK_EQ(c.n[1].r->commit_index(), 0u);  // one durable copy of three
  c.flush(1);
  CHECK_EQ(c.n[1].r->commit_index(), 1u);
}

// Figure 8 of the Raft paper: an entry from an old term sits on a majority but must not be committed until an
// entry of the current term is.
void figure_8() {
  Cluster c;
  c.elect(1);  // term 1
  c.settle();
  // Leader 1 appends "A" but reaches nobody.
  c.n[1].r->propose(bytes('A'));
  c.pump(1);
  c.net.clear();
  // Node 3 leads the next term and appends its own entries, also unseen by anyone.
  c.boot(1);
  c.expire(2);
  c.elect(3, [](NodeId a, NodeId b) { return a != 1 && b != 1; });
  const Index before = c.n[3].r->commit_index();
  CHECK(before >= 1);
  c.boot(1);
  CHECK_EQ(c.n[1].r->last_index(), 2u);
  // Node 1's log ends in an older term than node 3's, so it cannot win against node 2, which has the newer entry.
  c.expire(2);
  for (int t = 0; t < 60; ++t) {
    c.n[1].r->tick();
    c.pump(1);
    c.settle([](NodeId a, NodeId b) { return a != 3 && b != 3; });
  }
  CHECK(!c.n[1].r->is_leader());

  // Direct check of the rule: a leader of term 5 whose follower acknowledges only a term-2 entry.
  Config cfg;
  cfg.id = 1;
  Restored r;
  r.hard_state = {4, 0};
  r.entries = {Entry{1, 1, nullptr}, Entry{2, 2, bytes('B')}};
  Raft lead(cfg, r);
  auto drain = [&] {
    const Output o = lead.take_output();
    if (o.write) lead.on_persisted(o.write->seq);
    lead.take_output();
  };
  while (lead.role() != Role::PreCandidate) lead.tick();
  drain();
  Message m;
  m.from = 2;
  m.to = 1;
  m.type = MsgType::PreVoteResp;
  m.term = 5;
  lead.step(m);
  drain();
  m.type = MsgType::VoteResp;
  lead.step(m);
  CHECK(lead.is_leader());
  drain();
  m.type = MsgType::AppendResp;
  m.index = 2;  // entry of term 2 now on two of three nodes
  lead.step(m);
  CHECK_EQ(lead.commit_index(), 0u);
  m.index = 3;  // the leader's own no-op of term 5
  lead.step(m);
  CHECK_EQ(lead.commit_index(), 3u);
}

void rejoining_node_does_not_depose_leader() {
  Cluster c;
  c.elect(1);
  const Term t = c.n[1].r->term();
  for (int i = 0; i < 100; ++i) {  // node 3 is cut off and keeps timing out
    c.n[3].r->tick();
    c.pump(3);
    c.net.clear();
  }
  CHECK_EQ(c.n[3].r->term(), t);  // pre-vote never raised its term
  c.n[1].r->tick();
  c.pump(1);
  c.settle();
  CHECK(c.n[1].r->is_leader());
  CHECK_EQ(c.n[3].r->leader(), 1u);
}

void slow_follower_gets_snapshot() {
  Cluster c;
  c.elect(1);
  const auto no3 = [](NodeId a, NodeId b) { return a != 3 && b != 3; };
  for (int i = 0; i < 50; ++i) {
    c.n[1].r->propose(bytes(static_cast<std::uint8_t>(i)));
    c.pump(1);
    c.settle(no3);
  }
  while (c.n[1].r->next_committed()) {
  }
  const Index at = c.n[1].r->applied_index();
  c.n[1].r->compact(at, bytes(99), 0);
  for (int i = 0; i < 30; ++i) {
    c.n[1].r->tick();
    c.pump(1);
    c.settle();
  }
  const auto snap = c.n[3].r->take_installed_snapshot();
  CHECK(snap.has_value());
  CHECK_EQ(snap->index, at);
  CHECK(*snap->data == *bytes(99));
  c.n[1].r->propose(bytes(1));
  c.pump(1);
  c.settle();
  CHECK_EQ(c.n[3].r->last_index(), at + 1);
}

// A delayed snapshot must not discard later entries that this node already acknowledged.
void late_snapshot_keeps_acknowledged_suffix() {
  Config cfg;
  cfg.id = 2;
  Restored r;
  r.hard_state = {1, 1};
  for (Index i = 1; i <= 10; ++i) r.entries.push_back(Entry{1, i, bytes(1)});
  Raft f(cfg, r);
  Message m;
  m.type = MsgType::Snapshot;
  m.from = 1;
  m.to = 2;
  m.term = 1;
  m.index = 5;
  m.log_term = 1;
  m.snapshot = bytes(9);
  f.step(m);
  CHECK_EQ(f.last_index(), 10u);
  CHECK_EQ(f.commit_index(), 5u);
  CHECK(!f.take_installed_snapshot());
}

// Regression test for a bug the simulator found. On a network that reorders, every message that arrives early is
// rejected. The leader used to resend its whole window for every rejection; the copies were reordered in turn, and
// traffic grew without bound. Catching up on n entries must take a number of messages of order n.
void reordering_does_not_cause_a_storm() {
  constexpr Index kBacklog = 400;
  Config cfg;
  cfg.max_append_entries = 2;
  Restored full;
  full.hard_state = {1, 1};
  for (Index i = 1; i <= kBacklog; ++i) full.entries.push_back(Entry{1, i, bytes(1)});
  cfg.id = 1;
  Raft leader(cfg, full);
  cfg.id = 2;
  Raft follower(cfg, Restored{});
  rex::Rng rng(1);
  std::multimap<std::uint64_t, Message> net;  // by arrival time: usually 1, sometimes up to 200 later
  std::uint64_t now = 0, sent = 0;
  auto pump = [&](Raft& r) {
    for (int i = 0; i < 2; ++i) {  // the second round releases what waited for the disk
      Output o = r.take_output();
      if (o.write) r.on_persisted(o.write->seq);
      for (Message& m : o.messages) {
        ++sent;
        const std::uint64_t arrival = now + 1 + (rng.chance(3, 10) ? rng.below(200) : 0);
        if (m.to != 3) net.emplace(arrival, std::move(m));
      }
    }
  };
  for (; follower.last_index() <= kBacklog; ++now) {
    CHECK(sent < 40 * kBacklog);
    if (now % 10 == 0) {
      leader.tick();
      pump(leader);
    }
    while (!net.empty() && net.begin()->first <= now) {
      Message m = std::move(net.begin()->second);
      net.erase(net.begin());
      Raft& to = m.to == 1 ? leader : follower;
      to.step(std::move(m));
      pump(to);
    }
  }
  std::printf("     caught up on %llu entries with %llu messages\n", static_cast<unsigned long long>(kBacklog),
              static_cast<unsigned long long>(sent));
}

// Regression test for a bug found by a long campaign (about one seed in 400,000). When collecting votes takes longer
// than the election timeout, every candidate used to give up and start over just before it won.
void slow_votes_still_elect_a_stable_leader() {
  constexpr std::uint64_t kDelay = 4;  // ticks per message and per disk write; the timeout is 3 to 5 ticks
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    std::map<NodeId, std::unique_ptr<Raft>> nodes;
    for (NodeId i = 1; i <= 3; ++i) {
      Config cfg;
      cfg.id = i;
      cfg.election_ticks = 3;
      cfg.seed = seed * 10 + i;
      nodes[i] = std::make_unique<Raft>(cfg, Restored{});
    }
    std::multimap<std::uint64_t, Message> net;
    std::multimap<std::uint64_t, std::pair<NodeId, std::uint64_t>> disk;
    std::uint64_t commits_seen = 0;
    for (std::uint64_t now = 0; now < 3000 && commits_seen < 50; ++now) {
      auto pump = [&](NodeId i) {
        Output o = nodes[i]->take_output();
        for (Message& m : o.messages) net.emplace(now + kDelay, std::move(m));
        if (o.write) disk.emplace(now + kDelay, std::pair{i, o.write->seq});
      };
      for (; !disk.empty() && disk.begin()->first <= now; disk.erase(disk.begin())) {
        const auto [i, seq] = disk.begin()->second;
        nodes[i]->on_persisted(seq);
        pump(i);
      }
      for (; !net.empty() && net.begin()->first <= now; net.erase(net.begin())) {
        const NodeId to = net.begin()->second.to;
        nodes[to]->step(std::move(net.begin()->second));
        pump(to);
      }
      for (NodeId i = 1; i <= 3; ++i) {
        const Index before = nodes[i]->commit_index();
        nodes[i]->tick();
        if (nodes[i]->is_leader() && nodes[i]->last_index() == before) nodes[i]->propose(bytes(1));
        pump(i);
        if (nodes[i]->is_leader()) commits_seen = std::max(commits_seen, nodes[i]->commit_index());
      }
    }
    CHECK(commits_seen >= 50);
  }
}

// A disk that stalls for a long time delays commits, but must not cost the leader its leadership.
void disk_stall_does_not_depose_the_leader() {
  Cluster c;
  c.elect(1);
  c.settle();
  const Term t = c.n[1].r->term();
  c.slow_disk = true;  // from here on nothing becomes durable
  c.n[1].r->propose(bytes(1));
  for (int i = 0; i < 200; ++i) {
    for (NodeId k = 1; k <= 3; ++k) {
      c.n[k].r->tick();
      c.pump(k);
    }
    c.settle();
  }
  CHECK(c.n[1].r->is_leader());
  CHECK_EQ(c.n[1].r->term(), t);
  CHECK_EQ(c.n[1].r->commit_index(), 1u);  // and nothing was committed on the strength of those answers
  c.slow_disk = false;
  for (NodeId k = 1; k <= 3; ++k) c.flush(k);
  c.settle();
  CHECK_EQ(c.n[1].r->commit_index(), 2u);
}

}  // namespace

int main() {
  RUN(elects_and_replicates);
  RUN(minority_cannot_commit);
  RUN(nothing_is_promised_before_it_is_durable);
  RUN(figure_8);
  RUN(rejoining_node_does_not_depose_leader);
  RUN(slow_follower_gets_snapshot);
  RUN(reordering_does_not_cause_a_storm);
  RUN(slow_votes_still_elect_a_stable_leader);
  RUN(disk_stall_does_not_depose_the_leader);
  RUN(late_snapshot_keeps_acknowledged_suffix);
}
