// Nasdaq TotalView-ITCH 5.0 decoder. Every message is checked against the length the specification gives for its
// type before any field is read.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "rex/types.hpp"

namespace rex::itch {

using View = std::span<const std::uint8_t>;

inline std::uint64_t be(const std::uint8_t* p, int n) {
  std::uint64_t v = 0;
  for (int i = 0; i < n; ++i) v = v << 8 | p[i];
  return v;
}
inline std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }
inline std::uint32_t be32(const std::uint8_t* p) {
  std::uint32_t v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline std::uint64_t be64(const std::uint8_t* p) {
  std::uint64_t v;
  std::memcpy(&v, p, 8);
  return __builtin_bswap64(v);
}

// Message length by type, 0 if the type is unknown.
constexpr std::array<std::uint8_t, 256> kLength = [] {
  std::array<std::uint8_t, 256> a{};
  a['S'] = 12; a['R'] = 39; a['H'] = 25; a['Y'] = 20; a['L'] = 26; a['V'] = 35; a['W'] = 12; a['K'] = 28;
  a['J'] = 35; a['h'] = 21; a['A'] = 36; a['F'] = 40; a['E'] = 31; a['C'] = 36; a['X'] = 23; a['D'] = 19;
  a['U'] = 35; a['P'] = 44; a['Q'] = 40; a['B'] = 19; a['I'] = 50; a['N'] = 20; a['O'] = 48;
  return a;
}();

// The fields this project uses, for all message types.
struct Msg {
  char type = 0;
  std::uint16_t locate = 0;       // Nasdaq's number for the stock, valid for one day
  std::uint64_t timestamp = 0;    // nanoseconds since midnight
  std::uint64_t ref = 0;          // A F E C X D U: order reference (U: the order being replaced)
  std::uint64_t new_ref = 0;      // U
  std::uint32_t shares = 0;       // A F E C X U P
  std::uint32_t price = 0;        // A F C U P, in 1/10000 USD
  Side side = Side::Buy;          // A F
  bool printable = true;          // C
  char stock[8] = {};             // R
  char code = 0;                  // S: event code. H: trading state. Q: cross type
};

enum class Error { None, Empty, UnknownType, BadLength, BadField };

inline Error parse(View b, Msg& m) {
  if (b.empty()) return Error::Empty;
  const std::uint8_t len = kLength[b[0]];
  if (len == 0) return Error::UnknownType;
  if (b.size() != len) return Error::BadLength;
  const std::uint8_t* p = b.data();
  m = Msg{};
  m.type = static_cast<char>(p[0]);
  m.locate = be16(p + 1);
  m.timestamp = be(p + 5, 6);
  switch (m.type) {
    case 'A':
    case 'F':
      m.ref = be64(p + 11);
      if (p[19] != 'B' && p[19] != 'S') return Error::BadField;
      m.side = p[19] == 'B' ? Side::Buy : Side::Sell;
      m.shares = be32(p + 20);
      m.price = be32(p + 32);
      break;
    case 'E':
      m.ref = be64(p + 11);
      m.shares = be32(p + 19);
      break;
    case 'C':
      m.ref = be64(p + 11);
      m.shares = be32(p + 19);
      if (p[31] != 'Y' && p[31] != 'N') return Error::BadField;
      m.printable = p[31] == 'Y';
      m.price = be32(p + 32);
      break;
    case 'X':
      m.ref = be64(p + 11);
      m.shares = be32(p + 19);
      break;
    case 'D': m.ref = be64(p + 11); break;
    case 'U':
      m.ref = be64(p + 11);
      m.new_ref = be64(p + 19);
      m.shares = be32(p + 27);
      m.price = be32(p + 31);
      break;
    case 'P':
      m.shares = be32(p + 20);
      m.price = be32(p + 32);
      break;
    case 'R': std::memcpy(m.stock, p + 11, 8); break;
    case 'S': m.code = static_cast<char>(p[11]); break;
    case 'H': m.code = static_cast<char>(p[19]); break;
    case 'Q': m.code = static_cast<char>(p[39]); break;
    default: break;
  }
  return Error::None;
}

}  // namespace rex::itch
