// Bounds-checked little-endian encoding, CRC-32C, and the wire form of Raft messages.
#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "rex/raft.hpp"

namespace rex {

static_assert(std::endian::native == std::endian::little, "wire format is native little-endian");

using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

namespace detail {
constexpr auto make_crc_tables() {
  std::array<std::array<std::uint32_t, 256>, 8> t{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0x82f63b78u & (0u - (c & 1)));
    t[0][i] = c;
  }
  for (std::uint32_t i = 0; i < 256; ++i)
    for (std::size_t s = 1; s < 8; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xff];
  return t;
}
inline constexpr auto kCrcTables = make_crc_tables();
}  // namespace detail

// CRC-32C (Castagnoli), slicing-by-8.
inline std::uint32_t crc32c(ByteView data, std::uint32_t crc = 0) {
  const auto& t = detail::kCrcTables;
  const std::uint8_t* p = data.data();
  std::size_t n = data.size();
  crc = ~crc;
  while (n >= 8) {
    std::uint64_t w;
    std::memcpy(&w, p, 8);
    w ^= crc;
    crc = t[7][w & 0xff] ^ t[6][(w >> 8) & 0xff] ^ t[5][(w >> 16) & 0xff] ^ t[4][(w >> 24) & 0xff] ^
          t[3][(w >> 32) & 0xff] ^ t[2][(w >> 40) & 0xff] ^ t[1][(w >> 48) & 0xff] ^ t[0][w >> 56];
    p += 8;
    n -= 8;
  }
  while (n--) crc = (crc >> 8) ^ t[0][(crc ^ *p++) & 0xff];
  return ~crc;
}

class Writer {
 public:
  explicit Writer(Bytes& out) : out_(out) {}
  template <class T>
  void put(const T& v) {
    static_assert(std::has_unique_object_representations_v<T>, "padding would leak indeterminate bytes");
    const std::size_t at = out_.size();
    out_.resize(at + sizeof(T));
    std::memcpy(out_.data() + at, &v, sizeof(T));
  }
  void put_bytes(ByteView b) {
    put(static_cast<std::uint32_t>(b.size()));
    out_.insert(out_.end(), b.begin(), b.end());
  }

 private:
  Bytes& out_;
};

// Reading past the end sets ok() to false and yields zeros; callers check ok() once at the end.
class Reader {
 public:
  explicit Reader(ByteView in) : in_(in) {}
  template <class T>
  T get() {
    static_assert(std::has_unique_object_representations_v<T>);
    T v{};
    if (in_.size() < sizeof(T)) {
      fail();
      return v;
    }
    std::memcpy(static_cast<void*>(&v), in_.data(), sizeof(T));
    in_ = in_.subspan(sizeof(T));
    return v;
  }
  ByteView get_bytes() {
    const auto n = get<std::uint32_t>();
    if (n > in_.size()) {
      fail();
      return {};
    }
    const ByteView b = in_.first(n);
    in_ = in_.subspan(n);
    return b;
  }
  bool ok() const { return ok_; }
  bool done() const { return ok_ && in_.empty(); }
  std::size_t remaining() const { return in_.size(); }

 private:
  void fail() {
    ok_ = false;
    in_ = {};
  }
  ByteView in_;
  bool ok_ = true;
};

inline void encode_entry(Writer& w, const raft::Entry& e) {
  w.put(e.term);
  w.put(e.index);
  w.put(static_cast<std::uint8_t>(e.data != nullptr));
  if (e.data) w.put_bytes(*e.data);
}
inline raft::Entry decode_entry(Reader& r) {
  raft::Entry e;
  e.term = r.get<std::uint64_t>();
  e.index = r.get<std::uint64_t>();
  if (r.get<std::uint8_t>()) {
    const ByteView b = r.get_bytes();
    e.data = std::make_shared<const Bytes>(b.begin(), b.end());
  }
  return e;
}

inline void encode_message(Bytes& out, const raft::Message& m) {
  std::size_t size = 72 + (m.snapshot ? m.snapshot->size() : 0);
  for (const auto& e : m.entries) size += 21 + (e.data ? e.data->size() : 0);
  out.reserve(out.size() + size);
  Writer w(out);
  w.put(static_cast<std::uint8_t>(m.type));
  w.put(static_cast<std::uint8_t>(m.reject));
  w.put(m.from);
  w.put(m.to);
  w.put(m.term);
  w.put(m.index);
  w.put(m.log_term);
  w.put(m.commit);
  w.put(m.hint);
  w.put(m.round);
  w.put(static_cast<std::uint32_t>(m.entries.size()));
  for (const auto& e : m.entries) encode_entry(w, e);
  w.put(static_cast<std::uint8_t>(m.snapshot != nullptr));
  if (m.snapshot) w.put_bytes(*m.snapshot);
}

inline std::optional<raft::Message> decode_message(ByteView in) {
  Reader r(in);
  raft::Message m;
  const auto type = r.get<std::uint8_t>();
  if (type < 1 || type > static_cast<std::uint8_t>(raft::MsgType::Snapshot)) return std::nullopt;
  m.type = static_cast<raft::MsgType>(type);
  m.reject = r.get<std::uint8_t>() != 0;
  m.from = r.get<std::uint32_t>();
  m.to = r.get<std::uint32_t>();
  m.term = r.get<std::uint64_t>();
  m.index = r.get<std::uint64_t>();
  m.log_term = r.get<std::uint64_t>();
  m.commit = r.get<std::uint64_t>();
  m.hint = r.get<std::uint64_t>();
  m.round = r.get<std::uint64_t>();
  const auto n = r.get<std::uint32_t>();
  if (n > r.remaining() / 17) return std::nullopt;  // smallest entry is 17 bytes
  m.entries.reserve(n);
  for (std::uint32_t i = 0; i < n && r.ok(); ++i) m.entries.push_back(decode_entry(r));
  if (r.get<std::uint8_t>()) {
    const ByteView b = r.get_bytes();
    m.snapshot = std::make_shared<const Bytes>(b.begin(), b.end());
  }
  if (!r.done()) return std::nullopt;
  return m;
}

}  // namespace rex
