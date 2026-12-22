// Slow, deliberately plain matching engine used as the oracle in differential tests.
// It shares only the value types with the real engine: no storage, helper or matching code.
#pragma once
#include <list>
#include <map>
#include <vector>

#include "rex/book.hpp"  // EngineConfig only
#include "rex/hash.hpp"
#include "rex/types.hpp"

namespace rex {

class ReferenceEngine {
 public:
  explicit ReferenceEngine(const EngineConfig& cfg) : cfg_(cfg), books_(cfg.max_symbols) {}

  std::vector<Event> apply(const Command& c) {
    out_.clear();
    if (c.type == CmdType::New) {
      new_order(c);
    } else if (c.type == CmdType::Cancel) {
      cancel(c);
    } else if (c.type == CmdType::Replace) {
      replace(c);
    } else if (c.type == CmdType::Query) {
      query(c);
    } else {
      reject(c, Reason::BadType);
    }
    return out_;
  }

  std::uint64_t state_hash() const {
    std::uint64_t h = hash_combine(0, seq_);
    auto add = [&](std::size_t sym, unsigned side, const Resting& o) {
      h = hash_combine(h, o.id);
      h = hash_combine(h, (static_cast<std::uint64_t>(sym) * 2 + side) << 32 | o.price);
      h = hash_combine(h, o.qty);
    };
    for (std::size_t s = 0; s < books_.size(); ++s) {
      for (auto it = books_[s].bids.rbegin(); it != books_[s].bids.rend(); ++it)
        for (const auto& o : it->second) add(s, 0, o);
      for (const auto& [px, q] : books_[s].asks)
        for (const auto& o : q) add(s, 1, o);
    }
    return h;
  }
  std::size_t size() const { return where_.size(); }

 private:
  struct Resting {
    OrderId id;
    Price price;
    Qty qty;
  };
  using Queue = std::list<Resting>;
  struct Book {
    std::map<Price, Queue> bids, asks;
  };
  struct Where {
    SymbolId symbol;
    Side side;
    Price price;
  };

  void emit(EventType t, Reason r, OrderId order, OrderId other, SymbolId sym, Side side, Price px, Qty qty,
            Qty leaves) {
    Event e;
    e.seq = ++seq_;
    e.order = order;
    e.other = other;
    e.symbol = sym;
    e.price = px;
    e.qty = qty;
    e.leaves = leaves;
    e.type = t;
    e.reason = r;
    e.side = side;
    out_.push_back(e);
  }
  void reject(const Command& c, Reason r) {
    emit(EventType::Rejected, r, c.order, c.other, c.symbol, c.side, c.price, c.qty, 0);
  }

  // Resting orders the incoming order may trade with, in priority order.
  std::vector<Resting> eligible(SymbolId sym, Side side, Price limit) const {
    std::vector<Resting> v;
    const Book& b = books_[sym];
    if (side == Side::Buy) {
      for (const auto& [px, q] : b.asks)
        if (px <= limit) v.insert(v.end(), q.begin(), q.end());
    } else {
      for (auto it = b.bids.rbegin(); it != b.bids.rend(); ++it)
        if (it->first >= limit) v.insert(v.end(), it->second.begin(), it->second.end());
    }
    return v;
  }

  std::map<Price, Queue>& side_map(SymbolId sym, Side side) {
    return side == Side::Buy ? books_[sym].bids : books_[sym].asks;
  }

  // Take `qty` from a resting order; returns what is left of it.
  Qty take(OrderId id, Qty qty) {
    const Where w = where_.at(id);
    auto& m = side_map(w.symbol, w.side);
    Queue& q = m.at(w.price);
    for (auto it = q.begin(); it != q.end(); ++it) {
      if (it->id != id) continue;
      it->qty -= qty;
      const Qty left = it->qty;
      if (left == 0) {
        q.erase(it);
        if (q.empty()) m.erase(w.price);
        where_.erase(id);
      }
      return left;
    }
    return 0;
  }
  Qty quantity(OrderId id) {
    const Where w = where_.at(id);
    for (const auto& o : side_map(w.symbol, w.side).at(w.price))
      if (o.id == id) return o.qty;
    return 0;
  }

  Reason problem(const Command& c, SymbolId sym, Side side) {
    if (c.order == 0) return Reason::BadId;
    if (static_cast<int>(c.side) > 1 || static_cast<int>(c.tif) > 3) return Reason::BadType;
    if (sym >= cfg_.max_symbols) return Reason::BadSymbol;
    if (c.price == 0) return Reason::BadPrice;
    if (c.qty == 0) return Reason::BadQty;
    if (where_.count(c.order)) return Reason::DuplicateId;
    if (c.tif == Tif::PostOnly && !eligible(sym, side, c.price).empty()) return Reason::WouldCross;
    return Reason::None;
  }

  void trade_then_rest(const Command& c, SymbolId sym, Side side) {
    Qty left = c.qty;
    for (const Resting& maker : eligible(sym, side, c.price)) {
      if (left == 0) break;
      const Qty q = left < maker.qty ? left : maker.qty;
      left -= q;
      const Qty maker_left = take(maker.id, q);
      emit(EventType::Trade, Reason::None, c.order, maker.id, sym, side, maker.price, q, maker_left);
    }
    if (left == 0) return;
    auto& m = side_map(sym, side);
    Reason r = Reason::None;
    if (c.tif == Tif::Ioc)
      r = Reason::IocRemainder;
    else if (where_.size() >= cfg_.max_orders)
      r = Reason::OrderCapacity;
    else if (!m.count(c.price) && m.size() >= cfg_.max_levels_per_side)
      r = Reason::LevelCapacity;
    if (r != Reason::None) {
      emit(EventType::Canceled, r, c.order, 0, sym, side, c.price, left, 0);
      return;
    }
    m[c.price].push_back(Resting{c.order, c.price, left});
    where_[c.order] = Where{sym, side, c.price};
  }

  void new_order(const Command& c) {
    const Reason r = problem(c, c.symbol, c.side);
    if (r != Reason::None) return reject(c, r);
    emit(EventType::Accepted, Reason::None, c.order, 0, c.symbol, c.side, c.price, c.qty, c.qty);
    if (c.tif == Tif::Fok) {
      std::uint64_t available = 0;
      for (const auto& o : eligible(c.symbol, c.side, c.price)) available += o.qty;
      if (available < c.qty)
        return emit(EventType::Canceled, Reason::FokUnfillable, c.order, 0, c.symbol, c.side, c.price, c.qty, 0);
    }
    trade_then_rest(c, c.symbol, c.side);
  }

  void cancel(const Command& c) {
    if (!where_.count(c.order)) return reject(c, Reason::UnknownOrder);
    const Where w = where_.at(c.order);
    const Qty have = quantity(c.order);
    const Qty removed = (c.qty == 0 || c.qty > have) ? have : c.qty;
    const Qty left = take(c.order, removed);
    emit(EventType::Canceled, Reason::UserCancel, c.order, 0, w.symbol, w.side, w.price, removed, left);
  }

  void replace(const Command& c) {
    if (!where_.count(c.other)) return reject(c, Reason::UnknownOrder);
    if (c.tif != Tif::Limit && c.tif != Tif::PostOnly) return reject(c, Reason::BadType);
    const Where w = where_.at(c.other);
    const Reason r = problem(c, w.symbol, w.side);
    if (r != Reason::None) return reject(c, r);
    take(c.other, quantity(c.other));
    emit(EventType::Replaced, Reason::None, c.order, c.other, w.symbol, w.side, c.price, c.qty, c.qty);
    trade_then_rest(c, w.symbol, w.side);
  }

  void query(const Command& c) {
    if (c.symbol >= cfg_.max_symbols) return reject(c, Reason::BadSymbol);
    auto total = [](const Queue& q) {
      std::uint64_t t = 0;
      for (const auto& o : q) t += o.qty;
      return t > 0xffffffffu ? Qty{0xffffffffu} : static_cast<Qty>(t);
    };
    const Book& b = books_[c.symbol];
    const Price bid = b.bids.empty() ? 0 : b.bids.rbegin()->first;
    const Price ask = b.asks.empty() ? 0 : b.asks.begin()->first;
    emit(EventType::Quote, Reason::None, c.order, ask, c.symbol, Side::Buy, bid,
         bid ? total(b.bids.rbegin()->second) : 0, ask ? total(b.asks.begin()->second) : 0);
  }

  EngineConfig cfg_;
  std::vector<Book> books_;
  std::map<OrderId, Where> where_;
  std::vector<Event> out_;
  std::uint64_t seq_ = 0;
};

}  // namespace rex
