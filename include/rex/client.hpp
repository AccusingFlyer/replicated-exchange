// TCP client for one session. Follows the leader, reconnects and retries; ClientSession plus the servers'
// session tables make the retries safe. Single-threaded: the owner polls fd() and calls the methods below.
#pragma once
#include <poll.h>

#include <chrono>

#include "rex/client_session.hpp"
#include "rex/net.hpp"

namespace rex {

class TcpClient {
 public:
  using Clock = std::chrono::steady_clock;
  using Time = Clock::time_point;

  TcpClient(ClientId id, std::vector<Endpoint> nodes, std::size_t window)
      : nodes_(std::move(nodes)), session_(id, window), target_(id % nodes_.size()) {}
  ~TcpClient() { disconnect(); }
  TcpClient(TcpClient&& o) noexcept
      : nodes_(std::move(o.nodes_)), session_(std::move(o.session_)), target_(o.target_), fd_(std::exchange(o.fd_, -1)),
        connecting_(o.connecting_), in_(std::move(o.in_)), out_(std::move(o.out_)), retry_at_(o.retry_at_),
        last_progress_(o.last_progress_), resend_(o.resend_), fresh_(std::move(o.fresh_)) {}
  TcpClient& operator=(TcpClient&&) = delete;

  bool can_submit() const { return session_.can_submit(); }
  std::uint64_t submit(const Command& c, Time now) {
    if (session_.in_flight() == 0) last_progress_ = now;
    const Request& q = session_.submit(c);
    if (fd_ >= 0 && !connecting_ && !resend_) fresh_.push_back(q);  // otherwise the pending resend covers it
    return q.seq;
  }
  const ClientSession& session() const { return session_; }

  int fd() const { return fd_; }
  short events() const { return static_cast<short>(POLLIN | (connecting_ || !out_.empty() ? POLLOUT : 0)); }

  // Read what arrived. Calls f(const Reply&) once per completed request.
  template <class F>
  void on_ready(short revents, Time now, F&& f) {
    if (fd_ < 0) return;
    if (connecting_ && (revents & (POLLOUT | POLLERR | POLLHUP))) {
      int err = 0;
      socklen_t len = sizeof err;
      ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len);
      if (err) return fail_over(now, {});
      connecting_ = false;
    }
    if (!(revents & (POLLIN | POLLERR | POLLHUP))) return;
    while (true) {
      constexpr std::size_t kChunk = 64 * 1024;
      const ssize_t n = ::recv(fd_, in_.prepare(kChunk), kChunk, 0);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      if (n <= 0) return fail_over(now, {});
      in_.commit(static_cast<std::size_t>(n));
      FrameType type;
      ByteView payload;
      FrameReader::Status s;
      while ((s = in_.next(type, payload)) == FrameReader::Status::Frame) {
        if (type != FrameType::Replies || !parse_array(payload, replies_)) return fail_over(now, {});
        for (const Reply& r : replies_)
          if (!on_reply(r, now, f)) return;
      }
      if (s == FrameReader::Status::Corrupt) return fail_over(now, {});
      if (static_cast<std::size_t>(n) < kChunk) return;
    }
  }

  // Connect, time out, resend and flush as needed. Call before every poll().
  void service(Time now) {
    if (session_.in_flight() && now - last_progress_ > kTimeout && now >= retry_at_) {
      last_progress_ = now;
      fail_over(now, {});
    }
    if (fd_ < 0) {
      if (now < retry_at_) return;
      fd_ = start_connect(nodes_[target_]);
      if (fd_ < 0) return fail_over(now, {});
      connecting_ = resend_ = true;
      append_frame(out_.bytes(), FrameType::HelloClient, [&](Bytes& b) { Writer(b).put(std::uint64_t{session_.id()}); });
    }
    if (connecting_) return;
    if (resend_ && now >= retry_at_) {
      resend_ = false;
      fresh_.clear();
      session_.unacknowledged([&](const Request& q) { fresh_.push_back(q); });
    }
    if (!fresh_.empty()) {
      append_array_frame(out_.bytes(), FrameType::Requests, std::span<const Request>(fresh_));
      fresh_.clear();
    }
    if (!out_.empty() && !out_.flush(fd_)) fail_over(now, {});
  }

 private:
  static constexpr auto kTimeout = std::chrono::milliseconds(500);
  static constexpr auto kPause = std::chrono::milliseconds(5);

  template <class F>
  bool on_reply(const Reply& r, Time now, F& f) {
    if (r.status == Status::Ok) {
      if (session_.on_reply(r)) {
        last_progress_ = now;
        f(r);
      }
      return true;
    }
    if (r.status == Status::NotLeader) {
      fail_over(now, r.leader);
      return false;  // connection and buffers are gone
    }
    if (r.status == Status::Expired || r.status == Status::NoSession)
      throw std::runtime_error("server refused the session for good");
    if (!resend_) {  // Gap or Busy: send everything again shortly
      resend_ = true;
      retry_at_ = now + kPause;
    }
    return true;
  }

  void disconnect() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    connecting_ = false;
    in_ = FrameReader{};
    out_ = SendBuffer{};
    fresh_.clear();
  }
  // Move to the node named by the hint, or to the next one after a short pause.
  void fail_over(Time now, std::uint8_t leader_hint) {
    disconnect();
    if (leader_hint && leader_hint <= nodes_.size() && leader_hint - 1u != target_) {
      target_ = leader_hint - 1u;
      retry_at_ = now;
    } else {
      target_ = (target_ + 1) % nodes_.size();
      retry_at_ = now + kPause;
    }
  }

  std::vector<Endpoint> nodes_;
  ClientSession session_;
  std::size_t target_;
  int fd_ = -1;
  bool connecting_ = false;
  FrameReader in_;
  SendBuffer out_;
  Time retry_at_{};
  Time last_progress_{};
  bool resend_ = false;
  std::vector<Request> fresh_;
  std::vector<Reply> replies_;
};

// Ask one node for its local, possibly stale, statistics. Returns false if it does not answer in time.
inline bool query_stats(const Endpoint& e, NodeStats& out, int timeout_ms = 1000) {
  const int fd = start_connect(e);
  if (fd < 0) return false;
  SendBuffer sb;
  append_frame(sb.bytes(), FrameType::StatsQuery, [](Bytes&) {});
  FrameReader in;
  bool ok = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!ok) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) break;
    pollfd p{fd, static_cast<short>(sb.empty() ? POLLIN : POLLOUT), 0};
    if (::poll(&p, 1, static_cast<int>(left.count())) <= 0) break;
    if (!sb.empty()) {
      if (!sb.flush(fd)) break;
      continue;
    }
    const ssize_t n = ::recv(fd, in.prepare(4096), 4096, 0);
    if (n <= 0) break;
    in.commit(static_cast<std::size_t>(n));
    FrameType type;
    ByteView payload;
    if (in.next(type, payload) == FrameReader::Status::Frame && type == FrameType::Stats) {
      Reader r(payload);
      out = r.get<NodeStats>();
      ok = r.done();
      break;
    }
  }
  ::close(fd);
  return ok;
}

}  // namespace rex
