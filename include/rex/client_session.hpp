// Client half of exactly-once execution, free of I/O and clocks. Used by the simulator and the TCP client.
//
// Requests are numbered in order and kept until acknowledged. After a timeout, a reconnect or a "not leader"
// answer the caller sends everything in unacknowledged() again, in order; the server removes duplicates.
#pragma once
#include <cstdint>
#include <deque>

#include "rex/exchange.hpp"

namespace rex {

class ClientSession {
 public:
  ClientSession(ClientId id, std::size_t window) : id_(id), window_(window) {}

  bool can_submit() const { return pending_.size() < window_; }
  const Request& submit(const Command& c) {
    pending_.push_back(Pending{Request{id_, ++last_seq_, c}, false});
    return pending_.back().request;
  }

  // True if this reply completes a request for the first time.
  bool on_reply(const Reply& r) {
    if (r.client != id_ || r.status != Status::Ok) return false;
    if (pending_.empty() || r.seq < pending_.front().request.seq || r.seq > pending_.back().request.seq) return false;
    Pending& p = pending_[static_cast<std::size_t>(r.seq - pending_.front().request.seq)];
    if (p.done) return false;
    p.done = true;
    while (!pending_.empty() && pending_.front().done) pending_.pop_front();
    return true;
  }

  // Calls f(const Request&) in sequence order for each request without an answer. Requests after a gap in the
  // answers are included, so the window never exceeds what the server remembers.
  template <class F>
  void unacknowledged(F&& f) const {
    for (const Pending& p : pending_)
      if (!p.done) f(p.request);
  }
  std::size_t in_flight() const { return pending_.size(); }
  std::uint64_t last_seq() const { return last_seq_; }
  ClientId id() const { return id_; }

 private:
  struct Pending {
    Request request;
    bool done;
  };
  ClientId id_;
  std::size_t window_;
  std::uint64_t last_seq_ = 0;
  std::deque<Pending> pending_;
};

}  // namespace rex
