// The replicated state machine: matching engine plus client sessions.
//
// Exactly-once execution. Every client numbers its requests 1, 2, 3, ... The session remembers the last number
// executed and the results of the most recent ones. A request runs only if it is the next in sequence; a
// repeat returns the stored result. Sessions are part of the replicated state and of every snapshot, so the
// answer survives leader changes, restarts and log compaction.
#pragma once
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

#include "rex/codec.hpp"
#include "rex/engine.hpp"

namespace rex {

using ClientId = std::uint32_t;  // 0 is invalid

struct Request {
  std::uint64_t client = 0;  // ClientId; 64-bit on the wire to avoid padding
  std::uint64_t seq = 0;
  Command cmd;
  bool operator==(const Request&) const = default;
};
static_assert(sizeof(Request) == 48 && std::has_unique_object_representations_v<Request>);

enum class Status : std::uint8_t {
  Ok = 0,         // executed exactly once; `result` is the original result, also for a repeat
  Gap = 1,        // an earlier request of this client is missing; not executed
  Expired = 2,    // executed long ago and its result is no longer kept; not executed again
  NoSession = 3,  // session table full, or client id 0; not executed
  NotLeader = 4,  // not executed by this node; `leader` is a hint
  Busy = 5,       // leader's queue is full; not executed
};

// Fixed-size summary of what one command did. The digest covers every event, so two results are equal only if
// all their events were.
struct Result {
  std::uint64_t first_event = 0;  // sequence number of the first event
  std::uint64_t notional = 0;     // sum of price * quantity traded. Query: best bid price << 32 | best ask price
  std::uint64_t digest = 0;
  std::uint32_t events = 0;
  Qty filled = 0;  // Query: best bid quantity
  Qty leaves = 0;  // quantity resting afterwards. Query: best ask quantity
  Reason reason = Reason::None;
  std::uint8_t pad[3] = {};
  bool operator==(const Result&) const = default;
};
static_assert(sizeof(Result) == 40 && std::has_unique_object_representations_v<Result>);

struct Reply {
  std::uint64_t client = 0;
  std::uint64_t seq = 0;
  Result result;
  Status status = Status::Ok;
  std::uint8_t leader = 0;
  std::uint8_t pad[6] = {};
  bool operator==(const Reply&) const = default;
};
static_assert(sizeof(Reply) == 64 && std::has_unique_object_representations_v<Reply>);

struct ExchangeConfig {
  EngineConfig engine;
  std::uint32_t max_sessions = 64;
  std::uint32_t session_window = 256;  // results kept per client; also the most a client may have in flight
};

// Clients own the order ids whose upper 32 bits equal their client id.
constexpr OrderId make_order_id(ClientId client, std::uint32_t n) { return OrderId{client} << 32 | n; }

inline raft::Payload encode_batch(std::span<const Request> reqs) {
  auto b = std::make_shared<Bytes>();
  b->reserve(4 + reqs.size() * sizeof(Request));
  Writer w(*b);
  w.put(static_cast<std::uint32_t>(reqs.size()));
  for (const Request& r : reqs) w.put(r);
  return b;
}

// Calls f(const Request&) for each request. Returns false, having called nothing, if the batch is malformed.
template <class F>
bool decode_batch(ByteView in, F&& f) {
  Reader r(in);
  const auto n = r.get<std::uint32_t>();
  if (!r.ok() || r.remaining() != std::size_t{n} * sizeof(Request)) return false;
  for (std::uint32_t i = 0; i < n; ++i) f(r.get<Request>());
  return true;
}

class Exchange {
 public:
  explicit Exchange(const ExchangeConfig& cfg) : cfg_(cfg), engine_(cfg.engine) {
    if (cfg.session_window == 0) throw std::invalid_argument("bad ExchangeConfig");
  }

  Reply execute(const Request& q) {
    Reply rep;
    rep.client = q.client;
    rep.seq = q.seq;
    auto it = sessions_.find(q.client);
    if (it == sessions_.end()) {
      if (q.client == 0 || q.client > 0xffffffffu || sessions_.size() >= cfg_.max_sessions) {
        rep.status = Status::NoSession;
        return rep;
      }
      if (q.seq != 1) {
        rep.status = Status::Gap;
        return rep;
      }
      it = sessions_.emplace(q.client, Session{0, std::vector<Result>(cfg_.session_window)}).first;
    }
    Session& s = it->second;
#ifndef REX_BUG_NO_DEDUP
    if (q.seq <= s.last_seq) {
      ++duplicates_;
      return recall(s, q);
    }
#endif
    if (q.seq > s.last_seq + 1) {
      rep.status = Status::Gap;
      return rep;
    }
    rep.result = run(q);
    s.last_seq = q.seq;
    s.results[q.seq % cfg_.session_window] = rep.result;
    ++executed_;
    digest_ = hash_combine(hash_combine(digest_, q.client), rep.result.digest);
    return rep;
  }

  // The stored answer if this request was already executed. Lets a leader answer a retry without another trip
  // through the log: everything in this state is committed, so the answer can no longer change.
  std::optional<Reply> already_executed(const Request& q) const {
    const auto it = sessions_.find(q.client);
    if (it == sessions_.end() || q.seq > it->second.last_seq) return std::nullopt;
    return recall(it->second, q);
  }

  // Highest request number executed for this client, 0 if none.
  std::uint64_t last_seq(std::uint64_t client) const {
    const auto it = sessions_.find(client);
    return it == sessions_.end() ? 0 : it->second.last_seq;
  }

  // Cheap running digest of everything executed so far; equal histories give equal digests.
  std::uint64_t digest() const { return digest_; }
  std::uint64_t executed() const { return executed_; }
  std::uint64_t duplicates() const { return duplicates_; }  // local statistic, not part of the state
  const MatchingEngine& engine() const { return engine_; }

  // Full digest over the book and all sessions. Linear in the size of the state.
  std::uint64_t state_hash() const {
    std::uint64_t h = hash_combine(engine_.state_hash(), digest_);
    h = hash_combine(h, executed_);
    for (const auto& [client, s] : sessions_) {
      h = hash_combine(hash_combine(h, client), s.last_seq);
      h = hash_bytes(s.results.data(), s.results.size() * sizeof(Result), h);
    }
    return h;
  }

  Bytes snapshot() const {
    Bytes out;
    Writer w(out);
    w.put(cfg_.session_window);
    w.put(engine_.event_seq());
    w.put(digest_);
    w.put(executed_);
    w.put(engine_.book().size());
    engine_.book().for_each([&](const BookStore::Order& o) {
      w.put(o.id);
      w.put(o.symbol_side);
      w.put(o.price);
      w.put(o.qty);
    });
#ifdef REX_BUG_SNAPSHOT_WITHOUT_SESSIONS
    w.put(std::uint32_t{0});
    return out;
#endif
    w.put(static_cast<std::uint32_t>(sessions_.size()));
    for (const auto& [client, s] : sessions_) {
      w.put(client);
      w.put(s.last_seq);
      for (const Result& r : s.results) w.put(r);
    }
    return out;
  }

  // Rebuild from snapshot bytes. Throws if they are malformed or do not fit this configuration.
  static Exchange restore(const ExchangeConfig& cfg, ByteView in) {
    Exchange x(cfg);
    Reader r(in);
    auto need = [](bool ok) {
      if (!ok) throw std::runtime_error("exchange: bad snapshot");
    };
    need(r.get<std::uint32_t>() == cfg.session_window);
    x.engine_.restore_event_seq(r.get<std::uint64_t>());
    x.digest_ = r.get<std::uint64_t>();
    x.executed_ = r.get<std::uint64_t>();
    for (auto n = r.get<std::uint32_t>(); n > 0; --n) {
      const auto id = r.get<OrderId>();
      const auto symbol_side = r.get<std::uint32_t>();
      const auto price = r.get<Price>();
      const auto qty = r.get<Qty>();
      need(r.ok() && x.engine_.restore_order(id, symbol_side >> 1, static_cast<Side>(symbol_side & 1), price,
                                             qty) == Reason::None);
    }
    for (auto n = r.get<std::uint32_t>(); n > 0; --n) {
      const auto client = r.get<std::uint64_t>();
      Session s{r.get<std::uint64_t>(), std::vector<Result>(cfg.session_window)};
      for (Result& res : s.results) res = r.get<Result>();
      need(r.ok() && x.sessions_.size() < cfg.max_sessions && x.sessions_.emplace(client, std::move(s)).second);
    }
    need(r.done());
    return x;
  }

 private:
  struct Session {
    std::uint64_t last_seq;
    std::vector<Result> results;  // ring indexed by seq % session_window
  };

  Reply recall(const Session& s, const Request& q) const {
    Reply rep;
    rep.client = q.client;
    rep.seq = q.seq;
    if (q.seq == 0 || s.last_seq - q.seq >= cfg_.session_window)
      rep.status = Status::Expired;
    else
      rep.result = s.results[q.seq % cfg_.session_window];
    return rep;
  }

  static bool owns(std::uint64_t client, OrderId id) { return id >> 32 == client; }

  Result run(const Request& q) {
    const Command& c = q.cmd;
    Result res;
    const bool query = c.type == CmdType::Query;
    if (!query && (!owns(q.client, c.order) || (c.type == CmdType::Replace && !owns(q.client, c.other)))) {
      res.reason = Reason::NotOwner;
      res.digest = hash_combine(1, c.order);
      return res;
    }
    res.first_event = engine_.event_seq() + 1;
    engine_.apply(c, [&](const Event& e) {
      ++res.events;
      res.digest = hash_bytes(&e, sizeof e, res.digest);
      switch (e.type) {
        case EventType::Accepted:
        case EventType::Replaced: res.leaves = e.qty; break;
        case EventType::Trade:
          res.filled += e.qty;
          res.leaves -= e.qty;
          res.notional += std::uint64_t{e.price} * e.qty;
          break;
        case EventType::Canceled:
          res.leaves = e.leaves;
          res.reason = e.reason;
          break;
        case EventType::Rejected: res.reason = e.reason; break;
        case EventType::Quote:
          res.notional = std::uint64_t{e.price} << 32 | static_cast<std::uint32_t>(e.other);
          res.filled = e.qty;
          res.leaves = e.leaves;
          break;
      }
    });
    return res;
  }

  ExchangeConfig cfg_;
  MatchingEngine engine_;
  std::map<std::uint64_t, Session> sessions_;  // ordered, so iteration is deterministic
  std::uint64_t digest_ = 0;
  std::uint64_t executed_ = 0;
  std::uint64_t duplicates_ = 0;
};

}  // namespace rex
