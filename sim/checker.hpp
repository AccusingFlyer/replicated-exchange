// Global observer that checks the cluster against the properties Raft and the exchange promise.
//
// It sees every log write, every applied entry, every snapshot and every client acknowledgement. The final
// check replays the committed log through the independent ReferenceEngine.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "rex/reference_engine.hpp"
#include "rex/replica.hpp"

namespace rex::sim {

struct Violation {
  std::string invariant;
  std::string detail;
};

struct Ack {
  std::uint64_t invoked = 0, acked = 0;  // virtual time
  bool done = false;
  Request request;
  Result result;
};

class Checker final : public ReplicaObserver {
 public:
  Checker(std::uint32_t nodes, const EngineConfig& engine) : shadow_(nodes + 1), node_term_(nodes + 1), ref_(engine) {}

  // --- hooks ---

  // Log contents changed. Every append and truncation on a node shows up in the Writes it issues.
  void on_write(raft::NodeId node, const raft::Write& w) {
    if (w.snapshot) reset(node, w.snapshot->index);
    for (const raft::Entry& e : w.entries) on_append(node, e);
  }
  void on_restart(raft::NodeId node, const raft::Restored& r) {
    reset(node, r.snapshot.index);
    for (const raft::Entry& e : r.entries) on_append(node, e);
  }

  // Call after every step of a node.
  void on_step(raft::NodeId node, const raft::Raft& r) {
    node_term_[node] = r.term();
    if (!r.is_leader()) return;
    const auto [it, fresh] = leaders_.emplace(r.term(), node);
    if (it->second != node)
      fail("election safety", "nodes " + str(it->second) + " and " + str(node) + " both lead term " + str(r.term()));
    if (fresh) check_leader_completeness(node, r.term());
  }

  void on_apply(raft::NodeId node, const raft::Entry& e, const Exchange& after) override {
    if (e.index == committed_.size() + 1) {
      const std::uint64_t prev = committed_.empty() ? 0 : committed_.back().chain;
      committed_.push_back(Committed{e.term, node_term_[node], chain(prev, e), after.digest(), e.data});
      return;
    }
    if (e.index > committed_.size()) fail("state machine safety", "node applied past the committed log");
    const Committed& c = committed_[e.index - 1];
    if (c.term != e.term || !same(c.data, e.data))
      fail("state machine safety", "node " + str(node) + " applied a different entry at index " + str(e.index));
    if (c.digest != after.digest())
      fail("identical state", "node " + str(node) + " diverged at index " + str(e.index));
  }

  void on_snapshot(raft::NodeId node, raft::Index index, const Exchange& state) override {
    const auto [it, fresh] = snapshot_hash_.emplace(index, state.state_hash());
    if (!fresh && it->second != state.state_hash())
      fail("identical state", "node " + str(node) + " snapshot differs at index " + str(index));
  }
  void on_restore(raft::NodeId node, raft::Index index, const Exchange& after) override {
    const auto it = snapshot_hash_.find(index);
    if (index > committed_.size() || it == snapshot_hash_.end())
      fail("state machine safety", "node " + str(node) + " restored a snapshot nobody took");
    if (it->second != after.state_hash())
      fail("identical state", "node " + str(node) + " restored snapshot " + str(index) + " to a different state");
  }

  // --- final check ---

  // `acks[c]` holds client c's requests in sequence order.
  void check_history(const std::map<std::uint64_t, std::vector<Ack>>& acks) {
    std::map<std::uint64_t, std::uint64_t> last;                              // independent model of sessions
    std::map<std::pair<std::uint64_t, std::uint64_t>, Result> results;
    std::uint64_t latest_invocation = 0;
    for (const Committed& c : committed_) {
      if (!c.data) continue;
      decode_batch(*c.data, [&](const Request& q) {
        if (q.seq != last[q.client] + 1) return;  // repeat or gap: must have no effect
        last[q.client] = q.seq;
        const auto who = acks.find(q.client);
        if (who == acks.end() || q.seq > who->second.size() || !(who->second[q.seq - 1].request == q))
          fail("validity", "log contains a request no client sent");
        const Ack& a = who->second[q.seq - 1];
        // Linearizability: the log order must respect real time. If b was sent after a was acknowledged, b must
        // come after a. Equivalently, nothing may be acknowledged before an earlier entry was even sent.
        latest_invocation = std::max(latest_invocation, a.invoked);
        if (a.done && a.acked < latest_invocation)
          fail("linearizability", "client " + str(q.client) + " seq " + str(q.seq) + " took effect out of order");
        results[{q.client, q.seq}] = model(q);
        ++executed_;
      });
    }
    for (const auto& [client, list] : acks) {
      for (std::size_t i = 0; i < list.size(); ++i) {
        if (!list[i].done) continue;
        const auto it = results.find({client, i + 1});
        if (it == results.end())
          fail("durability", "acknowledged request of client " + str(client) + " seq " + str(i + 1) + " was lost");
        if (!(it->second == list[i].result))
          fail("correct result", "client " + str(client) + " seq " + str(i + 1) + " got a result the model disagrees with");
      }
    }
  }

  // Once the cluster has converged, every node must match the model exactly.
  void check_final_state(raft::NodeId node, const Replica& r) {
    if (r.raft().applied_index() != committed_.size())
      fail("convergence", "node " + str(node) + " did not catch up");
    if (r.exchange().engine().state_hash() != ref_.state_hash() || r.exchange().executed() != executed_)
      fail("exactly once", "node " + str(node) + " book differs from the model after replaying the log once");
  }

  std::uint64_t committed() const { return committed_.size(); }
  std::uint64_t leaders() const { return leaders_.size(); }

  [[noreturn]] static void fail(std::string invariant, std::string detail) {
    throw Violation{std::move(invariant), std::move(detail)};
  }

 private:
  struct Committed {
    raft::Term term;
    raft::Term committed_in;  // term of the leader that first applied it
    std::uint64_t chain;      // hash of this entry and everything before it
    std::uint64_t digest;     // state digest after applying it
    raft::Payload data;
  };
  struct Shadow {
    raft::Index base = 0;
    std::uint64_t base_chain = 0;
    std::vector<std::uint64_t> chain;
  };

  static std::string str(std::uint64_t v) { return std::to_string(v); }
  static bool same(const raft::Payload& a, const raft::Payload& b) { return a == b || (a && b && *a == *b); }
  static std::uint64_t chain(std::uint64_t prev, const raft::Entry& e) {
    std::uint64_t h = hash_combine(prev, e.term);
    return e.data ? hash_bytes(e.data->data(), e.data->size(), h) : h;
  }

  void reset(raft::NodeId node, raft::Index base) {
    if (base > committed_.size()) fail("state machine safety", "snapshot covers uncommitted entries");
    shadow_[node] = Shadow{base, base ? committed_[base - 1].chain : 0, {}};
  }

  // Log matching: an (index, term) pair identifies the entry and everything before it.
  void on_append(raft::NodeId node, const raft::Entry& e) {
    Shadow& s = shadow_[node];
    if (e.index <= s.base || e.index > s.base + s.chain.size() + 1) fail("log matching", "gap in a node's log");
    s.chain.resize(static_cast<std::size_t>(e.index - s.base - 1));
    const std::uint64_t h = chain(s.chain.empty() ? s.base_chain : s.chain.back(), e);
    s.chain.push_back(h);
    const auto [it, fresh] = by_index_term_.emplace(std::pair{e.index, e.term}, h);
    if (!fresh && it->second != h)
      fail("log matching", "two logs differ at or before index " + str(e.index) + " term " + str(e.term));
  }

  void check_leader_completeness(raft::NodeId node, raft::Term term) {
    std::size_t i = committed_.size();
    while (i > 0 && committed_[i - 1].committed_in >= term) --i;
    const Shadow& s = shadow_[node];
    if (i <= s.base) return;
    if (s.base + s.chain.size() < i || s.chain[i - s.base - 1] != committed_[i - 1].chain)
      fail("leader completeness", "leader of term " + str(term) + " lacks committed entry " + str(i));
  }

  Result model(const Request& q) {
    Result r;
    const Command& c = q.cmd;
    if (c.type != CmdType::Query &&
        (c.order >> 32 != q.client || (c.type == CmdType::Replace && c.other >> 32 != q.client))) {
      r.reason = Reason::NotOwner;
      r.digest = hash_combine(1, c.order);
      return r;
    }
    for (const Event& e : ref_.apply(c)) {
      if (r.events++ == 0) r.first_event = e.seq;
      r.digest = hash_bytes(&e, sizeof e, r.digest);
      if (e.type == EventType::Accepted || e.type == EventType::Replaced) r.leaves = e.qty;
      if (e.type == EventType::Trade) {
        r.filled += e.qty;
        r.leaves -= e.qty;
        r.notional += std::uint64_t{e.price} * e.qty;
      }
      if (e.type == EventType::Canceled) r.leaves = e.leaves;
      if (e.type == EventType::Canceled || e.type == EventType::Rejected) r.reason = e.reason;
      if (e.type == EventType::Quote) {
        r.notional = (std::uint64_t{e.price} << 32) + e.other;
        r.filled = e.qty;
        r.leaves = e.leaves;
      }
    }
    return r;
  }

  std::vector<Shadow> shadow_;
  std::vector<raft::Term> node_term_;
  std::map<raft::Term, raft::NodeId> leaders_;
  std::map<std::pair<raft::Index, raft::Term>, std::uint64_t> by_index_term_;
  std::vector<Committed> committed_;
  std::map<raft::Index, std::uint64_t> snapshot_hash_;
  ReferenceEngine ref_;
  std::uint64_t executed_ = 0;
};

}  // namespace rex::sim
