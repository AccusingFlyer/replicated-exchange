// One node of the replicated exchange: Raft, the state machine and client replies.
// Like the Raft core it does no I/O; the simulator and the TCP server are both thin drivers around it.
#pragma once
#include <map>
#include <memory>
#include <stdexcept>
#include <vector>

#include "rex/exchange.hpp"
#include "rex/raft.hpp"

namespace rex {

struct ReplicaConfig {
  raft::Config raft;
  ExchangeConfig exchange;
  std::uint64_t snapshot_every = 10000;  // applied entries between snapshots
  std::uint64_t snapshot_retain = 1000;  // older entries kept in memory for slow followers
  std::size_t max_batch = 256;           // requests per log entry
  std::uint64_t max_uncommitted = 4096;  // entries; beyond this the leader answers Busy
};

// Test hook: sees every state machine transition on a node.
class ReplicaObserver {
 public:
  virtual ~ReplicaObserver() = default;
  virtual void on_apply(raft::NodeId node, const raft::Entry& e, const Exchange& after) = 0;
  virtual void on_restore(raft::NodeId node, raft::Index index, const Exchange& after) = 0;
  virtual void on_snapshot(raft::NodeId node, raft::Index index, const Exchange& state) = 0;
};

struct ReplicaOutput {
  std::optional<raft::Write> write;
  std::vector<raft::Message> messages;
  std::vector<Reply> replies;
};

class Replica {
 public:
  Replica(const ReplicaConfig& cfg, raft::Restored state, ReplicaObserver* observer = nullptr)
      : cfg_(cfg), observer_(observer), exchange_(std::make_unique<Exchange>(cfg.exchange)) {
    if (state.snapshot.index) restore(state.snapshot);
    raft_ = std::make_unique<raft::Raft>(cfg.raft, std::move(state));
    // Spread the nodes out, so that they do not all pause for a snapshot at the same moment.
    next_snapshot_ = raft_->applied_index() + std::max<std::uint64_t>(1, cfg.snapshot_every * cfg.raft.id / cfg.raft.nodes);
  }

  void tick() { raft_->tick(); }
  void on_message(raft::Message m) { raft_->step(std::move(m)); }
  void on_persisted(std::uint64_t seq) { raft_->on_persisted(seq); }

  // Requests received between two calls to poll() are batched into as few log entries as possible.
  void on_request(const Request& q) {
    if (!raft_->is_leader()) return refuse(q, Status::NotLeader);
    if (raft_->last_index() - raft_->commit_index() >= cfg_.max_uncommitted) return refuse(q, Status::Busy);
#ifndef REX_BUG_NO_DEDUP
    if (auto done = exchange_->already_executed(q)) {
      ++answered_retries_;
      done->leader = static_cast<std::uint8_t>(raft_->id());
      return replies_.push_back(*done);
    }
    // A retry of something already in this leader's log would only make the log longer. The state machine still
    // removes duplicates that arrive through different leaders.
    if (proposed_term_ != raft_->term()) {
      proposed_term_ = raft_->term();
      proposed_.clear();
    }
    std::uint64_t& highest = proposed_[q.client];
    if (q.seq <= highest) return;
    if (q.seq != std::max(highest, exchange_->last_seq(q.client)) + 1) return refuse(q, Status::Gap);
    highest = q.seq;
#endif
    batch_.push_back(q);
    if (batch_.size() >= cfg_.max_batch) flush();
  }

  ReplicaOutput poll() {
    flush();
    if (auto snap = raft_->take_installed_snapshot()) {
      restore(*snap);
      next_snapshot_ = snap->index + cfg_.snapshot_every;
    }
    while (const raft::Entry* e = raft_->next_committed()) apply(*e);
    if (raft_->applied_index() >= next_snapshot_) {
      const raft::Index at = raft_->applied_index();
      next_snapshot_ = at + cfg_.snapshot_every;
      if (observer_) observer_->on_snapshot(raft_->id(), at, *exchange_);
      raft_->compact(at, std::make_shared<const Bytes>(exchange_->snapshot()), cfg_.snapshot_retain);
    }
    raft::Output o = raft_->take_output();
    return ReplicaOutput{std::move(o.write), std::move(o.messages), std::exchange(replies_, {})};
  }

  // Retries the leader answered from committed state, without using the log. Local statistic.
  std::uint64_t answered_retries() const { return answered_retries_; }

  const raft::Raft& raft() const { return *raft_; }
  const Exchange& exchange() const { return *exchange_; }

 private:
  void refuse(const Request& q, Status s) {
    Reply r;
    r.client = q.client;
    r.seq = q.seq;
    r.status = s;
    r.leader = static_cast<std::uint8_t>(raft_->leader());
    replies_.push_back(r);
  }

  void flush() {
    if (batch_.empty()) return;
    if (!raft_->propose(encode_batch(batch_)))
      for (const Request& q : batch_) refuse(q, Status::NotLeader);  // lost leadership since on_request()
    batch_.clear();
  }

  void apply(const raft::Entry& e) {
    if (e.data) {
      const bool ok = decode_batch(*e.data, [&](const Request& q) {
        Reply r = exchange_->execute(q);
        // Only the leader answers. The entry is committed, so the reply is an acknowledgement that must hold
        // whatever fails next. If this node loses leadership first, the client retries elsewhere.
        if (raft_->is_leader()) {
          r.leader = static_cast<std::uint8_t>(raft_->id());
          replies_.push_back(r);
        }
      });
      if (!ok) throw std::runtime_error("replica: malformed committed entry");
    }
    if (observer_) observer_->on_apply(raft_->id(), e, *exchange_);
  }

  void restore(const raft::Snapshot& s) {
    exchange_ = std::make_unique<Exchange>(Exchange::restore(cfg_.exchange, *s.data));
    if (observer_) observer_->on_restore(cfg_.raft.id, s.index, *exchange_);
  }

  ReplicaConfig cfg_;
  ReplicaObserver* observer_;
  std::unique_ptr<Exchange> exchange_;
  std::unique_ptr<raft::Raft> raft_;
  raft::Index next_snapshot_ = 0;
  std::vector<Request> batch_;
  raft::Term proposed_term_ = 0;
  std::map<std::uint64_t, std::uint64_t> proposed_;  // client -> highest sequence number proposed in this term
  std::uint64_t answered_retries_ = 0;
  std::vector<Reply> replies_;
};

}  // namespace rex
