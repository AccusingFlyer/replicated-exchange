// ITCH decoding, damaged input, and the validation logic on feeds with a known answer.
#include "rex/itch_replay.hpp"

#include "rex/itch_gen.hpp"
#include "test_util.hpp"

using namespace rex;
using namespace rex::itch;

namespace {

constexpr EngineConfig kEngine{8, 1 << 16, 1 << 12};

void feed(Replay& r, const std::vector<std::uint8_t>& bytes) {
  Splitter s;
  for (std::size_t pos = 0; pos < bytes.size();) {
    const auto space = s.space();
    const std::size_t n = std::min({space.size(), bytes.size() - pos, std::size_t{70001}});
    std::memcpy(space.data(), bytes.data() + pos, n);
    s.commit(n);
    pos += n;
    s.each([&](View m) { r.on_message(m); });
  }
}

void synthetic_feed_matches_completely() {
  Generator g(1);
  g.generate(300000);
  Replay v(kEngine, Mode::Validate), b(kEngine, Mode::Book);
  feed(v, g.out);
  feed(b, g.out);
  const Tally t = v.stats().total();
  CHECK_EQ(v.stats().feed_errors(), 0u);
  CHECK_EQ(b.stats().feed_errors(), 0u);
  CHECK(t.executions > 50000);
  CHECK_EQ(t.matched, t.executions);
  CHECK(v.engine().book().check() == nullptr);
  // Both modes must end with the same book.
  std::vector<std::uint64_t> x, y;
  v.engine().book().for_each([&](const BookStore::Order& o) { x.insert(x.end(), {o.id, o.qty, o.price}); });
  b.engine().book().for_each([&](const BookStore::Order& o) { y.insert(y.end(), {o.id, o.qty, o.price}); });
  CHECK(x == y && !x.empty());
}

Msg add(std::uint64_t ref, Side side, Price price, Qty qty) {
  Msg m;
  m.type = 'A';
  m.ref = ref;
  m.side = side;
  m.price = price;
  m.shares = qty;
  m.timestamp = 1000;
  return m;
}
Msg exec(std::uint64_t ref, Qty qty) {
  Msg m;
  m.type = 'E';
  m.ref = ref;
  m.shares = qty;
  m.timestamp = 1000;
  return m;
}

void mismatches_are_classified() {
  Replay r(kEngine, Mode::Validate);
  r.apply(add(1, Side::Buy, 100, 10));
  r.apply(add(2, Side::Buy, 100, 10));
  r.apply(add(3, Side::Buy, 99, 10));
  r.apply(exec(2, 5));   // order 1 is ahead
  r.apply(exec(3, 5));   // better price exists
  r.apply(exec(1, 10));  // correct
  r.apply(exec(2, 5));   // correct: the earlier mismatch still reduced order 2
  r.apply(exec(9, 5));   // no such order
  const Tally t = r.stats().total();
  CHECK_EQ(t.executions, 4u);
  CHECK_EQ(t.matched, 2u);
  CHECK_EQ(t.not_first, 1u);
  CHECK_EQ(t.better_price, 1u);
  CHECK_EQ(r.stats().unknown_ref, 1u);
  const Diagnosis& d = r.stats().diagnosis[0];
  CHECK(d.cases == 1 && d.ahead_one == 1 && d.executed_is_newest == 1 && d.head_traded_1ms == 1 && d.same_price == 1);
  CHECK_EQ(r.engine().book().size(), 1u);
}

void known_bytes() {
  // Add order: locate 5, time 1 ns, ref 7, buy 100 ZVZZT at 12.3456.
  const std::uint8_t a[] = {'A', 0, 5, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 7, 'B', 0, 0, 0, 100,
                            'Z', 'V', 'Z', 'Z', 'T', ' ', ' ', ' ', 0, 1, 0xe2, 0x40};
  Msg m;
  CHECK(parse(a, m) == Error::None);
  CHECK(m.locate == 5 && m.timestamp == 1 && m.ref == 7 && m.side == Side::Buy && m.shares == 100 && m.price == 123456);
  CHECK(parse(View(a, 35), m) == Error::BadLength);
  CHECK(parse(View(a, 0), m) == Error::Empty);
}

void damaged_input_is_safe() {
  Generator g(2);
  g.generate(3000);
  Rng rng(9);
  std::uint64_t malformed = 0;
  for (int round = 0; round < 150; ++round) {
    auto bytes = g.out;
    for (int k = 0; k < 200; ++k) bytes[rng.below(bytes.size())] = static_cast<std::uint8_t>(rng.next());
    bytes.resize(bytes.size() - rng.below(50));
    Replay r(kEngine, round % 2 ? Mode::Validate : Mode::Book);
    feed(r, bytes);
    malformed += r.stats().malformed;
    CHECK(r.engine().book().check() == nullptr);
  }
  CHECK(malformed > 0);
  for (int i = 0; i < 300000; ++i) {  // pure noise with a plausible type and length
    std::uint8_t b[64];
    for (auto& x : b) x = static_cast<std::uint8_t>(rng.next());
    b[0] = static_cast<std::uint8_t>("SRHYLVWKJhAFECXDUPQBINO"[rng.below(23)]);
    Msg m;
    (void)parse(View(b, rng.chance(1, 2) ? kLength[b[0]] : rng.below(64)), m);
  }
}

}  // namespace

int main() {
  RUN(known_bytes);
  RUN(synthetic_feed_matches_completely);
  RUN(mismatches_are_classified);
  RUN(damaged_input_is_safe);
}
