// One node of the cluster as a process: the Replica from the simulator, driven by three threads.
//
//   network thread   epoll over peers and clients; frames in, frames out
//   engine thread    owns the Replica: Raft, matching, replies. Never touches a socket or a file
//   log thread       writes and fsyncs whatever has accumulated (group commit), then reports it durable
//
// The threads share nothing but three SPSC queues and one atomic counter. While one fsync runs, new orders keep
// arriving, are replicated to followers, and share the next fsync.
#pragma once
#include <sys/epoll.h>
#include <sys/prctl.h>

#include <chrono>
#include <deque>
#include <thread>
#include <unordered_map>
#include <variant>

#include "rex/net.hpp"
#include "rex/posix_disk.hpp"
#include "rex/replica.hpp"
#include "rex/spsc_queue.hpp"

namespace rex {

struct ServerConfig {
  raft::NodeId id = 0;
  std::vector<Endpoint> nodes;  // nodes[i] is where node i + 1 listens, for peers and clients alike
  std::string data_dir;
  bool durable = true;
  std::uint32_t tick_ms = 10;
  std::uint32_t spin_us = 0;  // busy-wait this long before the engine thread sleeps
  ReplicaConfig replica;
};

class Server {
 public:
  explicit Server(const ServerConfig& cfg)
      : cfg_(cfg),
        disk_(cfg.data_dir, cfg.durable),
        storage_(disk_),
        to_engine_(1 << 14),
        to_net_(1 << 14),
        to_log_(1 << 12),
        peers_(cfg.nodes.size() + 1) {
    cfg_.replica.raft.id = cfg.id;
    cfg_.replica.raft.nodes = static_cast<std::uint32_t>(cfg.nodes.size());
    cfg_.replica.raft.seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                             (std::uint64_t{cfg.id} << 56);
    replica_ = std::make_unique<Replica>(cfg_.replica, storage_.recover());
    listen_fd_ = start_listen(cfg.nodes.at(cfg.id - 1));
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) throw_errno("epoll_create1");
    watch(EPOLL_CTL_ADD, listen_fd_, EPOLLIN);
    watch(EPOLL_CTL_ADD, net_waker_.fd(), EPOLLIN);
  }
  ~Server() {
    for (auto& [fd, _] : conns_) ::close(fd);
    ::close(epoll_fd_);
    ::close(listen_fd_);
  }
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // Runs until stop() is called from another thread or a signal handler.
  void run() {
    std::thread engine([this] { engine_loop(); });
    std::thread log([this] { log_loop(); });
    std::exception_ptr error;
    try {
      net_loop();
    } catch (...) {
      error = std::current_exception();
      stop();
    }
    engine.join();
    log.join();
    if (error) std::rethrow_exception(error);
  }
  void stop() { stop_.store(true, std::memory_order_relaxed); }  // async-signal-safe; noticed within 100 ms

 private:
  struct StatsFor {
    int fd;
    std::uint64_t conn;
    NodeStats stats;
  };
  using ToEngine = std::variant<std::monostate, raft::Message, std::vector<Request>, StatsFor>;
  using ToNet = std::variant<std::monostate, raft::Message, std::vector<Reply>, StatsFor>;

  static constexpr std::int64_t kIdleNs = 100'000'000;

  bool stopping() const { return stop_.load(std::memory_order_relaxed); }

  // ------------------------------------------------------------------ engine thread

  void engine_loop() {
    ::prctl(PR_SET_TIMERSLACK, 1UL);
    using Clock = std::chrono::steady_clock;
    const auto tick = std::chrono::milliseconds(cfg_.tick_ms);
    auto next_tick = Clock::now() + tick;
    auto last_work = Clock::now();
    std::uint64_t persisted_seen = 0;
    std::deque<ToNet> overflow;  // keeps the engine from ever blocking on the network thread
    while (!stopping()) {
      bool worked = false;
      ToEngine in;
      for (int i = 0; i < 1024 && to_engine_.try_pop(in); ++i) {
        worked = true;
        if (auto* m = std::get_if<raft::Message>(&in)) {
          replica_->on_message(std::move(*m));
        } else if (auto* reqs = std::get_if<std::vector<Request>>(&in)) {
          for (const Request& q : *reqs) replica_->on_request(q);
        } else if (auto* s = std::get_if<StatsFor>(&in)) {
          s->stats = stats();
          overflow.emplace_back(*s);
        }
      }
      if (const auto p = persisted_.load(std::memory_order_seq_cst); p != persisted_seen) {
        worked = true;
        persisted_seen = p;
        replica_->on_persisted(p);
      }
      // Time is read after the queue is drained and ticks are not made up for. Otherwise a node that was
      // descheduled for a while would call an election before reading the heartbeats waiting in its queue.
      const auto now = Clock::now();
      if (now >= next_tick) {
        worked = true;
        next_tick = now + tick;
        replica_->tick();
      }
      ReplicaOutput out = replica_->poll();
      if (out.write) {
        while (!to_log_.try_push(*out.write)) std::this_thread::yield();
        log_waker_.notify();
      }
      for (auto& m : out.messages) overflow.emplace_back(std::move(m));
      if (!out.replies.empty()) overflow.emplace_back(std::move(out.replies));
      bool pushed = false;
      while (!overflow.empty() && to_net_.try_push(overflow.front())) {
        overflow.pop_front();
        pushed = true;
      }
      if (pushed) net_waker_.notify();

      if (worked) {
        last_work = now;
        continue;
      }
      if (now - last_work < std::chrono::microseconds(cfg_.spin_us)) continue;
      const auto sleep = overflow.empty() ? next_tick - now : std::chrono::microseconds(100);
      engine_waker_.wait(std::chrono::nanoseconds(sleep).count(), [&] {
        return !to_engine_.empty() || persisted_.load(std::memory_order_seq_cst) != persisted_seen;
      });
    }
  }

  NodeStats stats() const {
    const raft::Raft& r = replica_->raft();
    const Exchange& x = replica_->exchange();
    return NodeStats{r.id(),          static_cast<std::uint64_t>(r.role()),
                     r.term(),        r.leader(),
                     r.commit_index(), r.applied_index(),
                     r.snapshot_index(), x.executed(),
                     x.duplicates(),  x.digest(),
                     x.state_hash()};
  }

  // ------------------------------------------------------------------ log thread

  void log_loop() {
    raft::Write w;
    while (!stopping()) {
      std::uint64_t seq = 0;
      for (int i = 0; i < 1024 && to_log_.try_pop(w); ++i) {
        storage_.write(w);
        seq = w.seq;
      }
      if (seq == 0) {
        log_waker_.wait(kIdleNs, [&] { return !to_log_.empty(); });
        continue;
      }
      storage_.sync();
      persisted_.store(seq, std::memory_order_seq_cst);
      engine_waker_.notify();
    }
  }

  // ------------------------------------------------------------------ network thread

  struct Conn {
    std::uint64_t serial = 0;  // tells apart connections that reuse a descriptor
    raft::NodeId dialed = 0;   // set on connections we opened to a peer
    bool connecting = false;
    bool from_peer = false;
    std::uint64_t client = 0;
    bool writable_watch = false;
    FrameReader in;
    SendBuffer out;
  };
  struct PeerLink {
    int fd = -1;
    std::chrono::steady_clock::time_point retry_at{};
  };
  static constexpr std::size_t kMaxBacklog = 512u << 20;  // unsent bytes before a connection is dropped

  void watch(int op, int fd, std::uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, op, fd, &ev) != 0) throw_errno("epoll_ctl");
  }

  void net_loop() {
    std::vector<epoll_event> events(256);
    std::vector<int> dirty;
    while (!stopping()) {
      dial_peers();
      net_waker_.prepare();
      const int timeout = !to_net_.empty() ? 0 : stalled_.empty() ? 20 : 1;
      const int n = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), timeout);
      if (n < 0 && errno != EINTR) throw_errno("epoll_wait");
      net_waker_.finish();

      push_stalled();
      for (int i = 0; i < n; ++i) {
        const int fd = events[static_cast<std::size_t>(i)].data.fd;
        const std::uint32_t ev = events[static_cast<std::size_t>(i)].events;
        if (fd == listen_fd_) {
          accept_all();
        } else if (fd != net_waker_.fd()) {
          on_socket(fd, ev);
        }
      }
      if (std::exchange(pushed_, false)) engine_waker_.notify();

      dirty.clear();
      ToNet item;
      for (int i = 0; i < 4096 && to_net_.try_pop(item); ++i) enqueue(item, dirty);
      for (const int fd : dirty) flush(fd);
    }
  }

  void dial_peers() {
    const auto now = std::chrono::steady_clock::now();
    for (raft::NodeId p = 1; p < peers_.size(); ++p) {
      PeerLink& link = peers_[p];
      if (p == cfg_.id || link.fd >= 0 || now < link.retry_at) continue;
      link.retry_at = now + std::chrono::milliseconds(50);
      const int fd = start_connect(cfg_.nodes[p - 1]);
      if (fd < 0) continue;
      Conn& c = add_conn(fd, EPOLLIN | EPOLLOUT);
      c.dialed = p;
      c.connecting = c.writable_watch = true;
      append_frame(c.out.bytes(), FrameType::HelloPeer, [&](Bytes& b) { Writer(b).put(cfg_.id); });
      link.fd = fd;
    }
  }

  Conn& add_conn(int fd, std::uint32_t events) {
    watch(EPOLL_CTL_ADD, fd, events);
    Conn& c = conns_[fd];
    c.serial = ++next_serial_;
    return c;
  }

  void accept_all() {
    while (true) {
      const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) return;  // drained, or a transient error that epoll will report again
      set_nodelay(fd);
      add_conn(fd, EPOLLIN);
    }
  }

  void close_conn(int fd) {
    const auto it = conns_.find(fd);
    if (it == conns_.end()) return;
    if (it->second.dialed) peers_[it->second.dialed].fd = -1;
    if (const auto c = clients_.find(it->second.client); c != clients_.end() && c->second == fd) clients_.erase(c);
    conns_.erase(it);
    ::close(fd);  // also removes it from epoll
  }

  void on_socket(int fd, std::uint32_t ev) {
    const auto it = conns_.find(fd);
    if (it == conns_.end()) return;  // closed earlier in this batch
    Conn& c = it->second;
    if (c.connecting && (ev & (EPOLLOUT | EPOLLERR | EPOLLHUP))) {
      int err = 0;
      socklen_t len = sizeof err;
      ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
      if (err != 0) return close_conn(fd);
      c.connecting = false;
    }
    if ((ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) && !read_from(fd, c)) return close_conn(fd);
    if (ev & EPOLLOUT) flush(fd);
  }

  bool read_from(int fd, Conn& c) {
    // While the engine is behind, leave data in the kernel: TCP then slows the senders down.
    for (int round = 0; round < 16 && stalled_.empty(); ++round) {
      constexpr std::size_t kChunk = 64 * 1024;
      const ssize_t n = ::recv(fd, c.in.prepare(kChunk), kChunk, 0);
      if (n == 0) return false;
      if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
      c.in.commit(static_cast<std::size_t>(n));
      FrameType type;
      ByteView payload;
      FrameReader::Status s;
      while ((s = c.in.next(type, payload)) == FrameReader::Status::Frame)
        if (!on_frame(fd, c, type, payload)) return false;
      if (s == FrameReader::Status::Corrupt) return false;
      if (static_cast<std::size_t>(n) < kChunk) return true;
    }
    return true;
  }

  bool on_frame(int fd, Conn& c, FrameType type, ByteView payload) {
    Reader r(payload);
    switch (type) {
      case FrameType::HelloPeer: c.from_peer = true; return r.remaining() == 4;
      case FrameType::HelloClient: {
        const auto id = r.get<std::uint64_t>();
        if (!r.done() || id == 0) return false;
        c.client = id;
        clients_[id] = fd;  // the newest connection of a client gets its replies
        return true;
      }
      case FrameType::Raft: {
        if (!c.from_peer) return false;
        auto m = decode_message(payload);
        if (!m) return false;
        to_engine(std::move(*m));
        return true;
      }
      case FrameType::Requests: {
        std::vector<Request> reqs;
        if (!c.client || !parse_array(payload, reqs)) return false;
        for (const Request& q : reqs)
          if (q.client != c.client) return false;
        to_engine(std::move(reqs));
        return true;
      }
      case FrameType::StatsQuery: to_engine(StatsFor{fd, c.serial, {}}); return true;
      default: return false;
    }
  }

  void to_engine(ToEngine item) {
    pushed_ = true;
    if (!stalled_.empty() || !to_engine_.try_push(item)) stalled_.push_back(std::move(item));
  }
  void push_stalled() {
    while (!stalled_.empty() && to_engine_.try_push(stalled_.front())) {
      stalled_.pop_front();
      pushed_ = true;
    }
  }

  void enqueue(ToNet& item, std::vector<int>& dirty) {
    int fd = -1;
    if (const auto* m = std::get_if<raft::Message>(&item)) {
      fd = peers_[m->to].fd;
      if (fd < 0) return;  // Raft tolerates lost messages
      append_frame(conns_.at(fd).out.bytes(), FrameType::Raft, [&](Bytes& b) { encode_message(b, *m); });
    } else if (const auto* replies = std::get_if<std::vector<Reply>>(&item)) {
      // Replies of one client are contiguous more often than not; send each run as one frame.
      for (std::size_t i = 0; i < replies->size();) {
        std::size_t j = i + 1;
        while (j < replies->size() && (*replies)[j].client == (*replies)[i].client) ++j;
        if (const auto it = clients_.find((*replies)[i].client); it != clients_.end()) {
          append_array_frame(conns_.at(it->second).out.bytes(), FrameType::Replies,
                             std::span<const Reply>(replies->data() + i, j - i));
          mark(dirty, it->second);
        }
        i = j;
      }
      return;
    } else if (const auto* s = std::get_if<StatsFor>(&item)) {
      const auto it = conns_.find(s->fd);
      if (it == conns_.end() || it->second.serial != s->conn) return;
      fd = s->fd;
      append_frame(it->second.out.bytes(), FrameType::Stats, [&](Bytes& b) { Writer(b).put(s->stats); });
    }
    if (fd >= 0) mark(dirty, fd);
  }
  static void mark(std::vector<int>& dirty, int fd) {
    if (std::find(dirty.begin(), dirty.end(), fd) == dirty.end()) dirty.push_back(fd);
  }

  void flush(int fd) {
    const auto it = conns_.find(fd);
    if (it == conns_.end()) return;
    Conn& c = it->second;
    if (!c.connecting && !c.out.flush(fd)) return close_conn(fd);
    if (c.out.size() > kMaxBacklog) return close_conn(fd);
    const bool want = c.connecting || !c.out.empty();
    if (want != c.writable_watch) {
      c.writable_watch = want;
      watch(EPOLL_CTL_MOD, fd, want ? EPOLLIN | EPOLLOUT : EPOLLIN);
    }
  }

  ServerConfig cfg_;
  PosixDisk disk_;
  Storage storage_;  // log thread only, once running
  std::unique_ptr<Replica> replica_;  // engine thread only, once running

  SpscQueue<ToEngine> to_engine_;    // network -> engine
  SpscQueue<ToNet> to_net_;          // engine -> network
  SpscQueue<raft::Write> to_log_;    // engine -> log
  std::atomic<std::uint64_t> persisted_{0};  // log -> engine
  Waker engine_waker_, net_waker_, log_waker_;
  std::atomic<bool> stop_{false};

  // Network thread only.
  int listen_fd_ = -1, epoll_fd_ = -1;
  std::unordered_map<int, Conn> conns_;
  std::unordered_map<std::uint64_t, int> clients_;
  std::vector<PeerLink> peers_;
  std::deque<ToEngine> stalled_;
  bool pushed_ = false;
  std::uint64_t next_serial_ = 0;
};

}  // namespace rex
