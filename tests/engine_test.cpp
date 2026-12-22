// Hand-written matching scenarios, one rule at a time.
#include "rex/engine.hpp"

#include <vector>

#include "test_util.hpp"

using namespace rex;

namespace {

struct Fixture {
  explicit Fixture(EngineConfig cfg = {4, 64, 16}) : eng(cfg) {}
  MatchingEngine eng;
  std::vector<Event> run(const Command& c) {
    std::vector<Event> ev;
    eng.apply(c, [&](const Event& e) { ev.push_back(e); });
    if (const char* err = eng.book().check()) {
      std::fprintf(stderr, "book check: %s\n", err);
      std::exit(1);
    }
    return ev;
  }
  std::vector<Event> add(OrderId id, Side s, Price p, Qty q, Tif t = Tif::Limit, SymbolId sym = 0) {
    return run(Command{id, 0, sym, p, q, CmdType::New, s, t, 0});
  }
  std::vector<Event> cancel(OrderId id, Qty q = 0) {
    return run(Command{id, 0, 0, 0, q, CmdType::Cancel, Side::Buy, Tif::Limit, 0});
  }
  std::vector<Event> replace(OrderId old_id, OrderId id, Price p, Qty q, Tif t = Tif::Limit) {
    return run(Command{id, old_id, 0, p, q, CmdType::Replace, Side::Buy, t, 0});
  }
};

bool rejected(const std::vector<Event>& ev, Reason r) {
  return ev.size() == 1 && ev[0].type == EventType::Rejected && ev[0].reason == r;
}

void price_then_time_priority() {
  Fixture f;
  f.add(1, Side::Sell, 102, 10);
  f.add(2, Side::Sell, 101, 10);
  f.add(3, Side::Sell, 101, 10);
  const auto ev = f.add(9, Side::Buy, 102, 25);
  CHECK_EQ(ev.size(), 4u);
  CHECK(ev[1].other == 2 && ev[1].price == 101 && ev[1].qty == 10 && ev[1].leaves == 0);
  CHECK(ev[2].other == 3 && ev[2].price == 101);
  CHECK(ev[3].other == 1 && ev[3].price == 102 && ev[3].qty == 5 && ev[3].leaves == 5);
  CHECK_EQ(f.eng.book().size(), 1u);
}

void remainder_rests_at_limit() {
  Fixture f;
  f.add(1, Side::Buy, 100, 5);
  f.add(2, Side::Sell, 99, 8);
  const auto& b = f.eng.book();
  CHECK_EQ(b.best(0, Side::Buy), BookStore::kNil);
  CHECK_EQ(b.level(b.best(0, Side::Sell)).price, 99u);
  CHECK_EQ(b.level(b.best(0, Side::Sell)).total_qty, 3u);
}

void ioc_never_rests() {
  Fixture f;
  f.add(1, Side::Sell, 100, 5);
  const auto ev = f.add(2, Side::Buy, 100, 8, Tif::Ioc);
  CHECK_EQ(ev.size(), 3u);
  CHECK(ev[2].type == EventType::Canceled && ev[2].reason == Reason::IocRemainder && ev[2].qty == 3);
  CHECK_EQ(f.eng.book().size(), 0u);
}

void fok_is_all_or_nothing() {
  Fixture f;
  f.add(1, Side::Sell, 100, 5);
  f.add(2, Side::Sell, 101, 5);
  auto ev = f.add(3, Side::Buy, 101, 11, Tif::Fok);
  CHECK(ev.size() == 2 && ev[1].reason == Reason::FokUnfillable);
  ev = f.add(4, Side::Buy, 100, 6, Tif::Fok);  // enough in total, but not within the limit price
  CHECK(ev.size() == 2 && ev[1].reason == Reason::FokUnfillable);
  CHECK_EQ(f.eng.book().size(), 2u);
  ev = f.add(5, Side::Buy, 101, 10, Tif::Fok);
  CHECK_EQ(ev.size(), 3u);
  CHECK_EQ(f.eng.book().size(), 0u);
}

void post_only_rejects_when_crossing() {
  Fixture f;
  f.add(1, Side::Sell, 100, 5);
  CHECK(rejected(f.add(2, Side::Buy, 100, 5, Tif::PostOnly), Reason::WouldCross));
  CHECK_EQ(f.add(3, Side::Buy, 99, 5, Tif::PostOnly).size(), 1u);
  CHECK_EQ(f.eng.book().size(), 2u);
}

void partial_cancel_keeps_priority() {
  Fixture f;
  f.add(1, Side::Buy, 100, 10);
  f.add(2, Side::Buy, 100, 10);
  auto ev = f.cancel(1, 4);
  CHECK(ev[0].qty == 4 && ev[0].leaves == 6);
  ev = f.add(3, Side::Sell, 100, 6);
  CHECK(ev.size() == 2 && ev[1].other == 1);
  CHECK(rejected(f.cancel(1), Reason::UnknownOrder));
  ev = f.cancel(2, 999);
  CHECK(ev[0].qty == 10 && ev[0].leaves == 0);
}

void replace_loses_priority_and_can_trade() {
  Fixture f;
  f.add(1, Side::Buy, 100, 10);
  f.add(2, Side::Buy, 100, 10);
  f.replace(1, 11, 100, 10);
  auto ev = f.add(3, Side::Sell, 100, 10);
  CHECK_EQ(ev[1].other, 2u);
  f.add(4, Side::Sell, 105, 7);
  ev = f.replace(11, 12, 105, 10);
  CHECK(ev.size() == 2 && ev[0].type == EventType::Replaced && ev[1].other == 4 && ev[1].qty == 7);
  CHECK(f.eng.book().find(11) == BookStore::kNil && f.eng.book().find(12) != BookStore::kNil);
}

void failed_replace_leaves_original() {
  Fixture f;
  f.add(1, Side::Buy, 100, 10);
  f.add(2, Side::Sell, 105, 10);
  CHECK(rejected(f.replace(1, 3, 105, 1, Tif::PostOnly), Reason::WouldCross));
  CHECK(rejected(f.replace(1, 2, 100, 1), Reason::DuplicateId));
  CHECK(rejected(f.replace(1, 1, 100, 1), Reason::DuplicateId));
  CHECK(rejected(f.replace(1, 3, 0, 1), Reason::BadPrice));
  CHECK(rejected(f.replace(1, 3, 100, 0), Reason::BadQty));
  CHECK(rejected(f.replace(77, 3, 100, 1), Reason::UnknownOrder));
  CHECK(f.eng.book().find(1) != BookStore::kNil);
}

void symbols_are_independent() {
  Fixture f;
  f.add(1, Side::Sell, 100, 5, Tif::Limit, 0);
  CHECK_EQ(f.add(2, Side::Buy, 100, 5, Tif::Limit, 1).size(), 1u);
  CHECK_EQ(f.eng.book().size(), 2u);
  CHECK(rejected(f.add(3, Side::Buy, 100, 5, Tif::Limit, 4), Reason::BadSymbol));
}

void order_capacity() {
  Fixture f(EngineConfig{1, 2, 8});
  f.add(1, Side::Buy, 100, 5);
  f.add(2, Side::Sell, 110, 5);
  auto ev = f.add(3, Side::Buy, 100, 5);
  CHECK(ev.size() == 2 && ev[1].reason == Reason::OrderCapacity && ev[1].qty == 5);
  ev = f.add(4, Side::Sell, 100, 3);  // a full pool does not stop trading
  CHECK(ev.size() == 2 && ev[1].type == EventType::Trade && ev[1].leaves == 2);
  ev = f.add(5, Side::Sell, 100, 9);  // trading freed a slot, so the remainder may rest
  CHECK(ev.size() == 2 && f.eng.book().find(5) != BookStore::kNil);
  CHECK_EQ(f.eng.book().size(), 2u);
  ev = f.replace(2, 6, 111, 5);  // replacing reuses the slot of the order it removes
  CHECK(ev.size() == 1 && ev[0].type == EventType::Replaced);
}

void level_capacity() {
  Fixture f(EngineConfig{1, 64, 2});
  f.add(1, Side::Buy, 100, 5);
  f.add(2, Side::Buy, 101, 5);
  auto ev = f.add(3, Side::Buy, 102, 5);
  CHECK(ev.size() == 2 && ev[1].reason == Reason::LevelCapacity);
  CHECK_EQ(f.add(4, Side::Buy, 101, 5).size(), 1u);  // existing price is fine
  CHECK_EQ(f.add(5, Side::Sell, 200, 5).size(), 1u);  // limit is per side
}

void extreme_values() {
  Fixture f;
  const Price max = 0xffffffffu;
  f.add(1, Side::Sell, max, max);
  f.add(2, Side::Sell, max, max);  // level total exceeds 32 bits
  const auto& b = f.eng.book();
  CHECK_EQ(b.level(b.best(0, Side::Sell)).total_qty, 2ull * max);
  auto ev = f.add(3, Side::Buy, max, max, Tif::Fok);
  CHECK(ev.size() == 2 && ev[1].qty == max && ev[1].leaves == 0);
  f.add(4, Side::Buy, 1, 1);
  Command q;
  q.type = CmdType::Query;
  ev = f.run(q);
  CHECK(ev[0].type == EventType::Quote && ev[0].price == 1 && ev[0].other == max && ev[0].leaves == max);
}

}  // namespace

int main() {
  RUN(price_then_time_priority);
  RUN(remainder_rests_at_limit);
  RUN(ioc_never_rests);
  RUN(fok_is_all_or_nothing);
  RUN(post_only_rejects_when_crossing);
  RUN(partial_cancel_keeps_priority);
  RUN(replace_loses_priority_and_can_trade);
  RUN(failed_replace_leaves_original);
  RUN(symbols_are_independent);
  RUN(order_capacity);
  RUN(level_capacity);
  RUN(extreme_values);
}
