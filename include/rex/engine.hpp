// Price-time priority matching engine.
//
// Deterministic: apply() reads nothing but its arguments and its own state, so equal command sequences give
// byte-identical events. Events go to a caller-supplied sink, called in order.
//
// At a capacity limit an order still trades against the book; only a remainder that cannot be stored is
// canceled, with the reason OrderCapacity or LevelCapacity.
#pragma once
#include <span>

#include "rex/book.hpp"

namespace rex {

class MatchingEngine {
 public:
  explicit MatchingEngine(const EngineConfig& cfg) : book_(cfg) {}

  const BookStore& book() const { return book_; }
  BookStore& book() { return book_; }
  std::uint64_t event_seq() const { return seq_; }

  template <class Sink>
  void apply(const Command& c, Sink&& sink) {
    switch (c.type) {
      case CmdType::New: return on_new(c, sink);
      case CmdType::Cancel: return on_cancel(c, sink);
      case CmdType::Replace: return on_replace(c, sink);
      case CmdType::Query: return on_query(c, sink);
    }
    reject(c, Reason::BadType, sink);
  }

  // Same result as calling apply() on each command in turn. Knowing what comes next allows its id lookups to be
  // fetched from memory while earlier commands run.
  template <class Sink>
  void apply_batch(std::span<const Command> batch, Sink&& sink) {
    constexpr std::size_t kAhead = 6;
    for (std::size_t i = 0; i < batch.size(); ++i) {
      if (i + kAhead < batch.size()) {
        const Command& soon = batch[i + kAhead];
        book_.prefetch(soon.order);
        if (soon.type == CmdType::Replace) book_.prefetch(soon.other);
      }
      apply(batch[i], sink);
    }
  }

  // Digest of all state that can influence future events.
  std::uint64_t state_hash() const {
    std::uint64_t h = hash_combine(0, seq_);
    book_.for_each([&](const BookStore::Order& o) {
      h = hash_combine(h, o.id);
      h = hash_combine(h, std::uint64_t{o.symbol_side} << 32 | o.price);
      h = hash_combine(h, o.qty);
    });
    return h;
  }

  // Rebuild from a snapshot: call restore_order in BookStore::for_each order on an empty engine.
  Reason restore_order(OrderId id, SymbolId sym, Side side, Price price, Qty qty) {
    if (id == 0 || qty == 0 || price == 0 || sym >= book_.config().max_symbols) return Reason::BadType;
    if (book_.find(id) != BookStore::kNil) return Reason::DuplicateId;
    return book_.add(id, sym, side, price, qty);
  }
  void restore_event_seq(std::uint64_t seq) { seq_ = seq; }

 private:
  static bool crosses(Side taker, Price limit, Price resting) {
    return taker == Side::Buy ? resting <= limit : resting >= limit;
  }

  template <class Sink>
  void emit(Sink& sink, EventType type, Reason reason, OrderId order, OrderId other, SymbolId sym, Side side,
            Price price, Qty qty, Qty leaves) {
    sink(Event{++seq_, order, other, sym, price, qty, leaves, type, reason, side, 0, 0});
  }

  template <class Sink>
  void reject(const Command& c, Reason r, Sink& sink) {
    emit(sink, EventType::Rejected, r, c.order, c.other, c.symbol, c.side, c.price, c.qty, 0);
  }

  // Checks shared by New and Replace. Symbol and side are explicit because Replace inherits them.
  Reason validate(const Command& c, SymbolId sym, Side side) const {
    if (c.order == 0) return Reason::BadId;
    if (static_cast<std::uint8_t>(c.side) > 1 || static_cast<std::uint8_t>(c.tif) > 3) return Reason::BadType;
    if (sym >= book_.config().max_symbols) return Reason::BadSymbol;
    if (c.price == 0) return Reason::BadPrice;
    if (c.qty == 0) return Reason::BadQty;
    if (book_.find(c.order) != BookStore::kNil) return Reason::DuplicateId;
    if (c.tif == Tif::PostOnly) {
      const std::uint32_t l = book_.best(sym, opposite(side));
      if (l != BookStore::kNil && crosses(side, c.price, book_.level(l).price)) return Reason::WouldCross;
    }
    return Reason::None;
  }

  bool fillable(SymbolId sym, Side side, Price limit, Qty qty) const {
    std::uint64_t available = 0;
    for (std::uint32_t d = 0;; ++d) {
      const std::uint32_t l = book_.level_at(sym, opposite(side), d);
      if (l == BookStore::kNil || !crosses(side, limit, book_.level(l).price)) return false;
      available += book_.level(l).total_qty;
      if (available >= qty) return true;
    }
  }

  // Trade against the opposite side, best price first and oldest order first. Returns unfilled quantity.
  template <class Sink>
  Qty match(OrderId taker, SymbolId sym, Side side, Price limit, Qty qty, Sink& sink) {
    while (qty > 0) {
      const std::uint32_t l = book_.best(sym, opposite(side));
      if (l == BookStore::kNil) break;
      const Price price = book_.level(l).price;
      if (!crosses(side, limit, price)) break;
      const std::uint32_t slot = book_.level(l).head;
      const BookStore::Order& maker = book_.order(slot);
      const Qty traded = std::min(qty, maker.qty);
      const Qty leaves = maker.qty - traded;
      emit(sink, EventType::Trade, Reason::None, taker, maker.id, sym, side, price, traded, leaves);
      qty -= traded;
      if (leaves == 0)
        book_.remove(slot);
      else
        book_.reduce(slot, traded);
    }
    return qty;
  }

  template <class Sink>
  void match_and_rest(const Command& c, SymbolId sym, Side side, Sink& sink) {
    const Qty left = match(c.order, sym, side, c.price, c.qty, sink);
    if (left == 0) return;
    const Reason r = c.tif == Tif::Ioc ? Reason::IocRemainder : book_.add(c.order, sym, side, c.price, left);
    if (r != Reason::None) emit(sink, EventType::Canceled, r, c.order, 0, sym, side, c.price, left, 0);
  }

  template <class Sink>
  void on_new(const Command& c, Sink& sink) {
    if (const Reason r = validate(c, c.symbol, c.side); r != Reason::None) return reject(c, r, sink);
    emit(sink, EventType::Accepted, Reason::None, c.order, 0, c.symbol, c.side, c.price, c.qty, c.qty);
    if (c.tif == Tif::Fok && !fillable(c.symbol, c.side, c.price, c.qty)) {
      emit(sink, EventType::Canceled, Reason::FokUnfillable, c.order, 0, c.symbol, c.side, c.price, c.qty, 0);
      return;
    }
    match_and_rest(c, c.symbol, c.side, sink);
  }

  template <class Sink>
  void on_cancel(const Command& c, Sink& sink) {
    const std::uint32_t slot = c.order ? book_.find(c.order) : BookStore::kNil;
    if (slot == BookStore::kNil) return reject(c, Reason::UnknownOrder, sink);
    const BookStore::Order o = book_.order(slot);
    const bool all = c.qty == 0 || c.qty >= o.qty;
    const Qty removed = all ? o.qty : c.qty;
    if (all)
      book_.remove(slot);
    else
      book_.reduce(slot, removed);
    emit(sink, EventType::Canceled, Reason::UserCancel, o.id, 0, o.symbol(), o.side(), o.price, removed,
         o.qty - removed);
  }

  // The replacement keeps symbol and side, gets a new id, and goes to the back of the queue.
  // If it is rejected the original order is untouched.
  template <class Sink>
  void on_replace(const Command& c, Sink& sink) {
    const std::uint32_t slot = c.other ? book_.find(c.other) : BookStore::kNil;
    if (slot == BookStore::kNil) return reject(c, Reason::UnknownOrder, sink);
    if (c.tif != Tif::Limit && c.tif != Tif::PostOnly) return reject(c, Reason::BadType, sink);
    const BookStore::Order o = book_.order(slot);
    if (const Reason r = validate(c, o.symbol(), o.side()); r != Reason::None) return reject(c, r, sink);
    book_.remove(slot);
    emit(sink, EventType::Replaced, Reason::None, c.order, o.id, o.symbol(), o.side(), c.price, c.qty, c.qty);
    match_and_rest(c, o.symbol(), o.side(), sink);
  }

  template <class Sink>
  void on_query(const Command& c, Sink& sink) {
    if (c.symbol >= book_.config().max_symbols) return reject(c, Reason::BadSymbol, sink);
    Price px[2] = {0, 0};
    Qty qty[2] = {0, 0};
    for (Side s : {Side::Buy, Side::Sell}) {
      const std::uint32_t l = book_.best(c.symbol, s);
      if (l == BookStore::kNil) continue;
      const auto& lv = book_.level(l);
      px[static_cast<int>(s)] = lv.price;
      qty[static_cast<int>(s)] = static_cast<Qty>(std::min<std::uint64_t>(lv.total_qty, 0xffffffffu));
    }
    emit(sink, EventType::Quote, Reason::None, c.order, px[1], c.symbol, Side::Buy, px[0], qty[0], qty[1]);
  }

  BookStore book_;
  std::uint64_t seq_ = 0;
};

}  // namespace rex
