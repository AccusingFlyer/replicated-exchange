// Framing and socket helpers shared by the server and its clients.
//
// frame: u32 length | u32 crc32c(type, payload) | u8 type | payload
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <system_error>
#include <vector>

#include "rex/codec.hpp"

namespace rex {

enum class FrameType : std::uint8_t {
  HelloPeer = 1,    // u32 node id
  HelloClient = 2,  // u64 client id
  Raft = 3,         // encoded raft::Message
  Requests = 4,     // Request[]
  Replies = 5,      // Reply[]
  StatsQuery = 6,   // empty
  Stats = 7,        // NodeStats
};

// Local view of one node. May be stale; not a linearizable read.
struct NodeStats {
  std::uint64_t id = 0, role = 0, term = 0, leader = 0;
  std::uint64_t commit = 0, applied = 0, snapshot = 0;
  std::uint64_t executed = 0, duplicates = 0, digest = 0, state_hash = 0;
};

inline constexpr std::size_t kFrameHeader = 9;
inline constexpr std::size_t kMaxFrame = 256u << 20;

// Append a frame whose payload is produced by f(Bytes&).
template <class F>
void append_frame(Bytes& out, FrameType type, F&& f) {
  const std::size_t at = out.size();
  out.resize(at + kFrameHeader);
  f(out);
  const auto len = static_cast<std::uint32_t>(out.size() - at - kFrameHeader);
  out[at + 8] = static_cast<std::uint8_t>(type);
  const std::uint32_t crc = crc32c(ByteView(out.data() + at + 8, len + 1));
  std::memcpy(out.data() + at, &len, 4);
  std::memcpy(out.data() + at + 4, &crc, 4);
}
template <class T>
void append_array_frame(Bytes& out, FrameType type, std::span<const T> items) {
  static_assert(std::has_unique_object_representations_v<T>);
  append_frame(out, type, [&](Bytes& b) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(items.data());
    b.insert(b.end(), p, p + items.size_bytes());
  });
}
template <class T>
bool parse_array(ByteView payload, std::vector<T>& out) {
  if (payload.size() % sizeof(T)) return false;
  out.resize(payload.size() / sizeof(T));
  if (!out.empty()) std::memcpy(static_cast<void*>(out.data()), payload.data(), payload.size());
  return true;
}

// Reassembles frames from a byte stream.
class FrameReader {
 public:
  // Space for at least `n` more bytes; report how many arrived with commit().
  std::uint8_t* prepare(std::size_t n) {
    if (begin_ == end_) begin_ = end_ = 0;
    if (buf_.size() - end_ < n) {
      if (begin_ > 0) {
        std::memmove(buf_.data(), buf_.data() + begin_, end_ - begin_);
        end_ -= begin_;
        begin_ = 0;
      }
      if (buf_.size() - end_ < n) buf_.resize(std::max(buf_.size() * 2, end_ + n));
    }
    return buf_.data() + end_;
  }
  void commit(std::size_t n) { end_ += n; }

  enum class Status { Frame, NeedMore, Corrupt };
  // The payload view is valid until the next prepare().
  Status next(FrameType& type, ByteView& payload) {
    const std::uint8_t* p = buf_.data() + begin_;
    const std::size_t have = end_ - begin_;
    if (have < kFrameHeader) return Status::NeedMore;
    std::uint32_t len, crc;
    std::memcpy(&len, p, 4);
    std::memcpy(&crc, p + 4, 4);
    if (len > kMaxFrame) return Status::Corrupt;
    if (have < kFrameHeader + len) return Status::NeedMore;
    if (crc != crc32c(ByteView(p + 8, std::size_t{len} + 1))) return Status::Corrupt;
    type = static_cast<FrameType>(p[8]);
    payload = ByteView(p + kFrameHeader, len);
    begin_ += kFrameHeader + len;
    return Status::Frame;
  }

 private:
  Bytes buf_;
  std::size_t begin_ = 0, end_ = 0;
};

struct Endpoint {
  std::string host;  // dotted IPv4
  std::uint16_t port = 0;

  static Endpoint parse(const std::string& s) {
    const auto colon = s.rfind(':');
    if (colon == std::string::npos) throw std::invalid_argument("expected host:port, got " + s);
    return {s.substr(0, colon), static_cast<std::uint16_t>(std::stoul(s.substr(colon + 1)))};
  }
  sockaddr_in addr() const {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) throw std::invalid_argument("bad address " + host);
    return a;
  }
};

inline std::vector<Endpoint> parse_endpoints(const std::string& list) {
  std::vector<Endpoint> v;
  for (std::size_t pos = 0; pos <= list.size();) {
    const auto comma = std::min(list.find(',', pos), list.size());
    v.push_back(Endpoint::parse(list.substr(pos, comma - pos)));
    pos = comma + 1;
  }
  return v;
}

[[noreturn]] inline void throw_errno(const char* what) {
  throw std::system_error(errno, std::generic_category(), what);
}

inline void set_nodelay(int fd) {
  const int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

// Starts a non-blocking connect. Returns -1 if it failed at once.
inline int start_connect(const Endpoint& e) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) throw_errno("socket");
  set_nodelay(fd);
  const sockaddr_in a = e.addr();
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0 && errno != EINPROGRESS) {
    ::close(fd);
    return -1;
  }
  return fd;
}

inline int start_listen(const Endpoint& e) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) throw_errno("socket");
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  const sockaddr_in a = e.addr();
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) throw_errno("bind");
  if (::listen(fd, 128) != 0) throw_errno("listen");
  return fd;
}

// Outgoing bytes of one connection.
class SendBuffer {
 public:
  Bytes& bytes() { return buf_; }
  std::size_t size() const { return buf_.size() - pos_; }
  bool empty() const { return size() == 0; }
  // Writes what the socket accepts. Returns false if the connection is broken.
  bool flush(int fd) {
    while (pos_ < buf_.size()) {
      const ssize_t n = ::send(fd, buf_.data() + pos_, buf_.size() - pos_, MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK;
      }
      pos_ += static_cast<std::size_t>(n);
    }
    buf_.clear();
    pos_ = 0;
    return true;
  }

 private:
  Bytes buf_;
  std::size_t pos_ = 0;
};

}  // namespace rex
