// Raft consensus core (Ongaro & Ousterhout, "In Search of an Understandable Consensus Algorithm").
//
// This class does no I/O, starts no threads and reads no clock. The caller feeds it ticks, messages, proposals
// and disk completions, then collects an Output: at most one Write for stable storage and messages to send.
// The simulator and the real server drive exactly this code.
//
// Durability rule, enforced here rather than in the drivers: a message that promises something about this
// node's stable state (a vote, an append acknowledgement, a vote request implying a self-vote) is held back
// until the caller confirms, through on_persisted(), that every Write issued so far is durable.
//
// Not implemented: membership changes, leadership transfer.
//
// REX_BUG_* macros plant known bugs in test-only builds; see tests/planted_bugs.
#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "rex/hash.hpp"

namespace rex::raft {

using Term = std::uint64_t;
using Index = std::uint64_t;
using NodeId = std::uint32_t;  // 1-based; 0 means none
using Bytes = std::vector<std::uint8_t>;
using Payload = std::shared_ptr<const Bytes>;  // null for the no-op a new leader appends

struct Entry {
  Term term = 0;
  Index index = 0;
  Payload data;
};

struct HardState {
  Term term = 0;
  NodeId vote = 0;
  bool operator==(const HardState&) const = default;
};

struct Snapshot {
  Index index = 0;
  Term term = 0;
  Payload data;
};

enum class MsgType : std::uint8_t { PreVote = 1, PreVoteResp, Vote, VoteResp, Append, AppendResp, Snapshot };

struct Message {
  MsgType type{};
  NodeId from = 0, to = 0;
  Term term = 0;
  // Append: entry preceding `entries`. Votes: the candidate's last entry. Snapshot: last included entry.
  // AppendResp: index known to match, or, if `reject`, the preceding index that did not match.
  Index index = 0;
  Term log_term = 0;
  Index commit = 0;     // Append: leader's commit index
  Index hint = 0;       // rejected AppendResp: where the leader should try next
  // Append and Snapshot: counts how often the leader has rewound this follower; echoed in the AppendResp. The
  // leader acts on a rejection only if it answers something sent since the last rewind.
  std::uint64_t round = 0;
  bool reject = false;  // responses only
  std::vector<Entry> entries;
  Payload snapshot;
};

// One atomic-in-order unit for stable storage. Appending an entry with index i discards any stored entry with
// index >= i. If `snapshot` is set, the Write describes the complete state and replaces everything before it.
struct Write {
  std::uint64_t seq = 0;
  std::optional<Snapshot> snapshot;
  std::optional<HardState> hard_state;
  std::vector<Entry> entries;
};

struct Output {
  std::optional<Write> write;
  std::vector<Message> messages;  // already safe to send
};

struct Config {
  NodeId id = 0;
  std::uint32_t nodes = 3;
  std::uint32_t election_ticks = 10;  // timeout is drawn from [election_ticks, 2 * election_ticks)
  std::uint32_t heartbeat_ticks = 1;
  std::uint32_t snapshot_retry_ticks = 20;
  std::size_t max_append_bytes = 1 << 20;
  std::size_t max_append_entries = 1024;
  std::size_t max_inflight_entries = 8192;  // sent but unacknowledged, per follower
  std::uint64_t seed = 1;                   // for election timeouts only
};

// State read back from stable storage.
struct Restored {
  HardState hard_state;
  Snapshot snapshot;
  std::vector<Entry> entries;  // contiguous, starting at snapshot.index + 1
};

enum class Role : std::uint8_t { Follower, PreCandidate, Candidate, Leader };

class Raft {
 public:
  Raft(const Config& cfg, Restored r)
      : cfg_(cfg), rng_(cfg.seed), hs_(r.hard_state), snapshot_(std::move(r.snapshot)), peers_(cfg.nodes + 1) {
    if (cfg.id == 0 || cfg.id > cfg.nodes || cfg.nodes < 2) throw std::invalid_argument("bad raft config");
#ifdef REX_BUG_FORGET_VOTE
    hs_.vote = 0;
#endif
    base_index_ = commit_ = applied_ = snapshot_.index;
    base_term_ = snapshot_.term;
    for (Entry& e : r.entries) {
      if (e.index != last_index() + 1) throw std::runtime_error("gap in restored log");
      log_.push_back(std::move(e));
    }
    unstable_from_ = last_index() + 1;
    durable_index_ = last_index();
    become_follower(hs_.term, 0);
  }

  // --- inputs ---

  void tick() {
    ++elapsed_;
    if (role_ == Role::Leader) {
      if (elapsed_ >= patience()) {
        elapsed_ = 0;
        // A leader cut off from a majority steps down so that its clients look elsewhere.
        std::uint32_t active = 1;
        for (NodeId p = 1; p <= cfg_.nodes; ++p)
          if (p != cfg_.id && std::exchange(peers_[p].recent_active, false)) ++active;
        if (active < quorum()) return become_follower(hs_.term, 0);
      }
      if (++heartbeat_elapsed_ >= cfg_.heartbeat_ticks) {
        heartbeat_elapsed_ = 0;
        for (NodeId p = 1; p <= cfg_.nodes; ++p)
          if (p != cfg_.id) heartbeat(p);
      }
    } else if (elapsed_ >= timeout_) {
      campaign(Role::PreCandidate);
    }
  }

  void step(Message m) {
    if (m.to != cfg_.id || m.from == 0 || m.from > cfg_.nodes || m.from == cfg_.id) return;
    if (m.term > hs_.term) {
      const bool future_term_is_hypothetical =
          m.type == MsgType::PreVote || (m.type == MsgType::PreVoteResp && !m.reject);
      if (m.type == MsgType::Vote && has_live_leader()) return;  // do not disturb a working leader
      if (!future_term_is_hypothetical)
        become_follower(m.term, m.type == MsgType::Append || m.type == MsgType::Snapshot ? m.from : 0);
    } else if (m.term < hs_.term) {
      // Tell a stale sender about the newer term.
      if (m.type == MsgType::PreVote) {
        send(reply(m, MsgType::PreVoteResp, true));
      } else if (m.type == MsgType::Vote) {
        send_when_durable(reply(m, MsgType::VoteResp, true));
      } else if (m.type == MsgType::Append || m.type == MsgType::Snapshot) {
        send_when_durable(reply(m, MsgType::AppendResp, true));
      }
      return;
    }
    switch (m.type) {
      case MsgType::PreVote: return on_pre_vote(m);
      case MsgType::PreVoteResp: return on_pre_vote_resp(m);
      case MsgType::Vote: return on_vote(m);
      case MsgType::VoteResp: return on_vote_resp(m);
      case MsgType::Append: return on_append(m);
      case MsgType::AppendResp: return on_append_resp(m);
      case MsgType::Snapshot: return on_snapshot(m);
    }
  }

  // Append a command to the leader's log. Returns its index, or 0 if this node is not the leader.
  // Replication happens in take_output(), so consecutive proposals share one message.
  Index propose(Payload data) {
    if (role_ != Role::Leader) return 0;
    append(Entry{hs_.term, last_index() + 1, std::move(data)});
    return last_index();
  }

  // Every Write with seq <= `seq` is now on stable storage.
  void on_persisted(std::uint64_t seq) {
    persisted_seq_ = std::max(persisted_seq_, seq);
    while (!issued_.empty() && issued_.front().seq <= seq) {
      durable_index_ = std::max(durable_index_, issued_.front().last_index);
      issued_.pop_front();
    }
    release_deferred();
    if (role_ == Role::Leader) advance_commit();
  }

  // Next committed entry to run through the state machine, or null.
  const Entry* next_committed() {
    if (applied_ >= commit_) return nullptr;
    return &at(++applied_);
  }

  // A snapshot received from the leader that must replace the state machine before anything else is applied.
  std::optional<Snapshot> take_installed_snapshot() { return std::exchange(installed_, std::nullopt); }

  // The state machine captured everything up to `index` (which must have been applied) in `data`.
  // Up to `retain` older entries stay in memory so that a slightly slow follower avoids a full snapshot.
  void compact(Index index, Payload data, Index retain) {
    if (index <= snapshot_.index || index > applied_) return;
    snapshot_ = Snapshot{index, term_at(index), std::move(data)};
    rewrite_ = true;
    trim_to_ = std::max(trim_to_, index > retain ? index - retain : 0);
  }

  // Collect everything to be done since the last call.
  Output take_output() {
    trim();
    if (role_ == Role::Leader)
      for (NodeId p = 1; p <= cfg_.nodes; ++p)
        if (p != cfg_.id) replicate(p);
    Output out;
    if (rewrite_ || hard_state_dirty_ || unstable_from_ <= last_index()) {
      Write w;
      w.seq = ++issued_seq_;
      if (rewrite_) {
        w.snapshot = snapshot_;
        unstable_from_ = snapshot_.index + 1;
      }
      if (rewrite_ || hard_state_dirty_) w.hard_state = hs_;
      for (Index i = unstable_from_; i <= last_index(); ++i) w.entries.push_back(at(i));
      unstable_from_ = last_index() + 1;
      issued_.push_back({w.seq, last_index()});
      rewrite_ = hard_state_dirty_ = false;
      out.write = std::move(w);
    }
    for (auto& d : deferred_)
      if (d.seq == kUnassigned) d.seq = issued_seq_;
    release_deferred();
    out.messages = std::exchange(outbox_, {});
    return out;
  }

  // --- observers ---

  Role role() const { return role_; }
  bool is_leader() const { return role_ == Role::Leader; }
  Term term() const { return hs_.term; }
  NodeId leader() const { return leader_; }
  NodeId id() const { return cfg_.id; }
  Index commit_index() const { return commit_; }
  Index applied_index() const { return applied_; }
  Index last_index() const { return base_index_ + log_.size(); }
  Index snapshot_index() const { return snapshot_.index; }
  Index durable_index() const { return durable_index_; }

 private:
  enum class Flow : std::uint8_t { Probe, Replicate, Snapshot };
  struct Peer {
    Index match = 0;  // highest index known to be durable and identical on the follower
    Index next = 1;   // next index to send
    Flow flow = Flow::Probe;
    std::uint64_t round = 0;
    bool probe_sent = false;  // Probe: wait for an answer or the next heartbeat
    bool recent_active = false;
    bool vote_granted = false;
    std::uint32_t snapshot_ticks = 0;
  };
  static constexpr std::uint64_t kUnassigned = ~0ull;
  static constexpr std::uint64_t kNoRound = ~0ull;  // matches no round, so it cannot change the flow of appends
  struct Deferred {
    Message m;
    std::uint64_t seq;
  };
  struct Issued {
    std::uint64_t seq;
    Index last_index;
  };

  std::uint32_t quorum() const { return cfg_.nodes / 2 + 1; }

  const Entry& at(Index i) const { return log_[static_cast<std::size_t>(i - base_index_ - 1)]; }
  bool has(Index i) const { return i >= base_index_ && i <= last_index(); }
  Term term_at(Index i) const { return i == base_index_ ? base_term_ : at(i).term; }
  Term last_term() const { return term_at(last_index()); }

  bool has_live_leader() const {
    return role_ == Role::Leader || (leader_ != 0 && elapsed_ < cfg_.election_ticks);
  }

  // --- output helpers ---

  void send(Message m) {
    m.from = cfg_.id;
    outbox_.push_back(std::move(m));
  }
  void send_when_durable(Message m) {
#ifdef REX_BUG_ACK_BEFORE_DURABLE
    return send(std::move(m));
#endif
    m.from = cfg_.id;
    deferred_.push_back(Deferred{std::move(m), kUnassigned});
  }
  void release_deferred() {
    while (!deferred_.empty() && deferred_.front().seq <= persisted_seq_) {
      outbox_.push_back(std::move(deferred_.front().m));
      deferred_.pop_front();
    }
  }
  Message reply(const Message& m, MsgType type, bool reject) const {
    Message r;
    r.type = type;
    r.to = m.from;
    r.term = hs_.term;
    r.round = m.round;
    r.reject = reject;
    return r;
  }

  // --- log ---

  void append(Entry e) {
    unstable_from_ = std::min(unstable_from_, e.index);
    log_.push_back(std::move(e));
  }
  // Free compacted entries a few at a time. Freeing a hundred thousand at once stalls the node for milliseconds.
  void trim() {
    for (int n = 0; n < 64 && base_index_ < trim_to_; ++n) {
      base_term_ = log_.front().term;
      ++base_index_;
      log_.pop_front();
    }
  }
  void truncate_from(Index i) {
    if (i <= commit_) throw std::logic_error("raft: truncating a committed entry");
    log_.erase(log_.begin() + static_cast<std::ptrdiff_t>(i - base_index_ - 1), log_.end());
    unstable_from_ = std::min(unstable_from_, i);
    // Entries that are durable, or about to be, no longer count once they are replaced.
    durable_index_ = std::min(durable_index_, i - 1);
    for (Issued& w : issued_) w.last_index = std::min(w.last_index, i - 1);
  }

  // --- role changes ---

  void set_hard_state(Term term, NodeId vote) {
    const HardState next{term, vote};
    if (next == hs_) return;
    hs_ = next;
    hard_state_dirty_ = true;
  }

  void become_follower(Term term, NodeId leader) {
    set_hard_state(term, term == hs_.term ? hs_.vote : 0);
    role_ = Role::Follower;
    leader_ = leader;
    reset_election_timer();
  }

  // Raft needs an election timeout well above the time to collect votes, which includes disk syncs. If that does not
  // hold, every candidate gives up just before its votes arrive, forever. So wait longer after repeated failures.
  std::uint32_t patience() const {
    const std::uint32_t doublings = elections_lost_ < 2 ? 0 : std::min(elections_lost_ - 1, 5u);
    return cfg_.election_ticks << doublings;
  }
  void reset_election_timer() {
    elapsed_ = 0;
    timeout_ = patience() + static_cast<std::uint32_t>(rng_.below(patience()));
  }

  // The pre-vote round asks "would you vote for me?" without changing any term, so a node that was cut off
  // cannot depose a healthy leader when it comes back.
  void campaign(Role role) {
    role_ = role;
    leader_ = 0;
    if (role == Role::Candidate) ++elections_lost_;  // until proven otherwise
    reset_election_timer();
    if (role == Role::Candidate) set_hard_state(hs_.term + 1, cfg_.id);
    for (Peer& p : peers_) p.vote_granted = false;
    peers_[cfg_.id].vote_granted = true;
    for (NodeId p = 1; p <= cfg_.nodes; ++p) {
      if (p == cfg_.id) continue;
      Message m;
      m.to = p;
      m.index = last_index();
      m.log_term = last_term();
      if (role == Role::PreCandidate) {
        m.type = MsgType::PreVote;
        m.term = hs_.term + 1;
        send(std::move(m));
      } else {
        m.type = MsgType::Vote;
        m.term = hs_.term;
        send_when_durable(std::move(m));  // our vote for ourselves must survive a crash
      }
    }
  }

  std::uint32_t votes() const {
    std::uint32_t n = 0;
    for (const Peer& p : peers_) n += p.vote_granted;
    return n;
  }

  void become_leader() {
    role_ = Role::Leader;
    leader_ = cfg_.id;
    elapsed_ = 0;
    heartbeat_elapsed_ = cfg_.heartbeat_ticks;
    for (Peer& p : peers_) {
      p = Peer{};
      p.next = last_index() + 1;
    }
    // Entries from earlier terms can only be committed together with one from this term (Raft section 5.4.2).
    append(Entry{hs_.term, last_index() + 1, nullptr});
  }

  // --- elections ---

  bool up_to_date(const Message& m) const {
#ifdef REX_BUG_VOTE_IGNORES_LOG
    return true;
#endif
    return m.log_term > last_term() || (m.log_term == last_term() && m.index >= last_index());
  }

  void on_pre_vote(const Message& m) {
    const bool grant = m.term > hs_.term && !has_live_leader() && up_to_date(m);
    Message r = reply(m, MsgType::PreVoteResp, !grant);
    if (grant) r.term = m.term;
    send(std::move(r));
  }

  void on_pre_vote_resp(const Message& m) {
    if (role_ != Role::PreCandidate || m.reject || m.term != hs_.term + 1) return;
    peers_[m.from].vote_granted = true;
    if (votes() >= quorum()) campaign(Role::Candidate);
  }

  void on_vote(const Message& m) {
    const bool grant = (hs_.vote == 0 || hs_.vote == m.from) && role_ == Role::Follower && up_to_date(m);
    if (grant) {
      set_hard_state(hs_.term, m.from);
      reset_election_timer();
    }
    send_when_durable(reply(m, MsgType::VoteResp, !grant));
  }

  void on_vote_resp(const Message& m) {
    if (role_ != Role::Candidate || m.reject) return;
    peers_[m.from].vote_granted = true;
    if (votes() >= quorum()) become_leader();
  }

  // --- replication: follower side ---

  void heard_from_leader(const Message& m) {
    role_ = Role::Follower;
    leader_ = m.from;
    elapsed_ = 0;
  }

  void on_append(Message& m) {
    heard_from_leader(m);
    if (m.entries.empty() && (persisted_seq_ < issued_seq_ || unstable_from_ <= last_index() || hard_state_dirty_)) {
      // The real answer has to wait for our disk. Tell the leader at once that we are alive, or a disk stall longer
      // than the election timeout would make it step down. This answer promises nothing about stored entries.
      Message alive = reply(m, MsgType::AppendResp, false);
      alive.round = kNoRound;
      send(std::move(alive));
    }
    std::size_t skip = 0;
    if (m.index < commit_) {
      // Everything up to our commit index already matches the leader. Skip that part.
      const Index end = m.index + m.entries.size();
      if (end <= commit_) return acknowledge(m, commit_);
      skip = static_cast<std::size_t>(commit_ - m.index);
    } else if (m.index > last_index() || term_at(m.index) != m.log_term) {
      Message r = reply(m, MsgType::AppendResp, true);
      r.index = m.index;
      r.hint = conflict_hint(m.index);
      return send_when_durable(std::move(r));
    }
    const Index end = m.index + m.entries.size();
    for (std::size_t i = skip; i < m.entries.size(); ++i) {
      Entry& e = m.entries[i];
      if (e.index != m.index + i + 1) return;  // malformed
#ifdef REX_BUG_ALWAYS_TRUNCATE
      if (i == skip && e.index <= last_index()) truncate_from(e.index);
#endif
      if (e.index <= last_index()) {
        if (term_at(e.index) == e.term) continue;  // already have it
        truncate_from(e.index);
      }
      append(std::move(e));
    }
#ifdef REX_BUG_COMMIT_PAST_MATCH
    commit_ = std::max(commit_, std::min(m.commit, last_index()));
#else
    if (std::min(m.commit, end) > commit_) {
      commit_ = std::min(m.commit, end);
      elections_lost_ = 0;  // a commit, not just a new leader, shows that timeouts are long enough
    }
#endif
    acknowledge(m, end);
  }

  // Skip a whole term of conflicting entries at once instead of stepping back one entry per round trip.
  Index conflict_hint(Index i) const {
    if (i > last_index()) return last_index();
    const Term t = term_at(i);
    while (i > commit_ + 1 && has(i - 1) && term_at(i - 1) == t) --i;
    return i - 1;
  }

  void acknowledge(const Message& m, Index match) {
    Message r = reply(m, MsgType::AppendResp, false);
    r.index = match;
    send_when_durable(std::move(r));
  }

  void on_snapshot(Message& m) {
    heard_from_leader(m);
    if (m.index <= commit_ || !m.snapshot) return acknowledge(m, commit_);
#ifndef REX_BUG_SNAPSHOT_DROPS_SUFFIX
    if (has(m.index) && term_at(m.index) == m.log_term) {
      // We already hold everything the snapshot covers. Later entries may have been acknowledged and counted
      // towards a majority, so discarding them here could lose a committed entry.
      commit_ = m.index;
      return acknowledge(m, m.index);
    }
#endif
    // Our log ends before the snapshot or conflicts with it, so nothing after that point can be committed.
    snapshot_ = Snapshot{m.index, m.log_term, m.snapshot};
    installed_ = snapshot_;
    log_.clear();
    base_index_ = commit_ = applied_ = m.index;
    base_term_ = m.log_term;
    durable_index_ = 0;
    for (Issued& w : issued_) w.last_index = 0;
    rewrite_ = true;
    unstable_from_ = last_index() + 1;
    acknowledge(m, m.index);
  }

  // --- replication: leader side ---

  void on_append_resp(const Message& m) {
    if (role_ != Role::Leader) return;
    Peer& p = peers_[m.from];
    p.recent_active = true;
    if (m.reject) {
      // Without the round checks here and below, reordering sets off a storm: every message that arrives early
      // is rejected, a rejection followed by any late success resends the whole window, and the copies are
      // reordered in turn.
#ifdef REX_BUG_RETRANSMIT_STORM
      if (p.flow == Flow::Snapshot || m.index <= p.match) return;
      if (p.flow == Flow::Probe && m.index != p.next - 1) return;
#else
      if (p.flow == Flow::Snapshot || m.round != p.round || m.index <= p.match) return;
#endif
      return rewind(p, std::max(p.match + 1, std::min(m.index, m.hint + 1)));
    }
    if (m.index > last_index()) return;  // cannot happen with correct peers
    if (m.index > p.match) p.match = m.index;
    p.next = std::max(p.next, p.match + 1);
#ifdef REX_BUG_RETRANSMIT_STORM
    const bool answers_probe = true;
#else
    const bool answers_probe = m.round == p.round;
#endif
    if ((p.flow == Flow::Probe && answers_probe) || (p.flow == Flow::Snapshot && p.match >= base_index_)) {
      p.flow = Flow::Replicate;
      p.next = p.match + 1;
    }
    advance_commit();
  }

  static void rewind(Peer& p, Index next) {
    p.flow = Flow::Probe;
    p.next = next;
    p.probe_sent = false;
    ++p.round;
  }

  void advance_commit() {
    std::vector<Index> match;
    match.reserve(cfg_.nodes);
    for (NodeId p = 1; p <= cfg_.nodes; ++p) match.push_back(p == cfg_.id ? durable_index_ : peers_[p].match);
    std::sort(match.begin(), match.end(), std::greater<>());
    const Index n = match[quorum() - 1];
    if (n <= commit_) return;
#ifndef REX_BUG_FIGURE8
    // An old-term entry on a majority can still be overwritten (Figure 8), so only count current-term ones.
    if (term_at(n) != hs_.term) return;
#endif
    commit_ = n;
    elections_lost_ = 0;
  }

  Message append_message(NodeId to, Index prev) const {
    Message m;
    m.type = MsgType::Append;
    m.to = to;
    m.term = hs_.term;
    m.index = prev;
    m.log_term = term_at(prev);
    m.commit = commit_;
    m.round = peers_[to].round;
    return m;
  }

  void heartbeat(NodeId to) {
    Peer& p = peers_[to];
    p.probe_sent = false;
    if (p.flow == Flow::Snapshot) {
      if (++p.snapshot_ticks * cfg_.heartbeat_ticks >= cfg_.snapshot_retry_ticks) {
        return rewind(p, p.match + 1);  // the snapshot was probably lost; replicate() sends it again
      }
      // Keeps the follower from starting an election while it installs the snapshot. Index 0 always matches.
      Message m;
      m.type = MsgType::Append;
      m.to = to;
      m.term = hs_.term;
      m.round = p.round;
      return send(std::move(m));
    }
    if (p.next - 1 < base_index_) return;  // replicate() sends a snapshot
    // If the last append was lost, this one does not match on the follower, whose rejection rewinds `next`.
    send(append_message(to, p.next - 1));
  }

  void replicate(NodeId to) {
    Peer& p = peers_[to];
    if (p.flow == Flow::Snapshot || (p.flow == Flow::Probe && p.probe_sent)) return;
    if (p.next - 1 < base_index_) {
      Message m;
      m.type = MsgType::Snapshot;
      m.to = to;
      m.term = hs_.term;
      m.index = snapshot_.index;
      m.log_term = snapshot_.term;
      m.snapshot = snapshot_.data;
      m.round = p.round;
      p.flow = Flow::Snapshot;
      p.snapshot_ticks = 0;
      return send(std::move(m));
    }
    while (p.next <= last_index() && p.next - p.match <= cfg_.max_inflight_entries) {
      Message m = append_message(to, p.next - 1);
      std::size_t bytes = 0;
      Index i = p.next;
      for (; i <= last_index() && m.entries.size() < cfg_.max_append_entries && bytes < cfg_.max_append_bytes; ++i) {
        m.entries.push_back(at(i));
        bytes += 24 + (at(i).data ? at(i).data->size() : 0);
      }
      send(std::move(m));
      if (p.flow == Flow::Probe) {  // one message at a time until the logs are known to match
        p.probe_sent = true;
        return;
      }
      p.next = i;  // optimistic: pipeline the next batch without waiting
    }
  }

  Config cfg_;
  Rng rng_;
  HardState hs_;
  Role role_ = Role::Follower;
  NodeId leader_ = 0;
  std::uint32_t elapsed_ = 0, timeout_ = 0, heartbeat_elapsed_ = 0;
  std::uint32_t elections_lost_ = 0;  // elections this node started since it last saw a commit

  // Entries (base_index_, last_index()]; the entry at base_index_ is known only by its term.
  std::deque<Entry> log_;
  Index base_index_ = 0;
  Term base_term_ = 0;
  Index trim_to_ = 0;  // entries up to here are covered by the snapshot and no longer wanted
  Snapshot snapshot_;
  Index commit_ = 0, applied_ = 0;
  std::optional<Snapshot> installed_;

  std::vector<Peer> peers_;

  bool hard_state_dirty_ = false, rewrite_ = false;
  Index unstable_from_ = 1;  // first index not yet handed out in a Write
  Index durable_index_ = 0;  // last index known to be on our own stable storage
  std::uint64_t issued_seq_ = 0, persisted_seq_ = 0;
  std::deque<Issued> issued_;
  std::deque<Deferred> deferred_;
  std::vector<Message> outbox_;
};

}  // namespace rex::raft
