// Replays an ITCH feed into the engine. docs/VALIDATION.md defines what is counted.
#pragma once
#include <cstdio>
#include <string>
#include <vector>

#include "rex/engine.hpp"
#include "rex/itch.hpp"

namespace rex::itch {

enum class Mode { Book, Validate };

struct Tally {
  std::uint64_t executions = 0, matched = 0, better_price = 0, not_first = 0;
};

struct ReplayStats {
  std::uint64_t messages = 0, bytes = 0;
  std::uint64_t by_type[256] = {};
  std::uint64_t malformed = 0;
  // Feed against book. All of these must be zero for a correct book.
  std::uint64_t duplicate_ref = 0, unknown_ref = 0, too_many_shares = 0, bad_order = 0, capacity = 0;
  std::uint64_t engine_disagreed = 0;  // engine traded something other than the order at the head of the queue
  // Observations.
  std::uint64_t crossed_after_add = 0;  // adds or replaces that left the displayed book locked or crossed
  std::uint64_t max_orders = 0;
  // [0] E, [1] C printable, [2] C non-printable; then before, during and after regular hours.
  Tally tally[3][3];

  Tally total() const {
    Tally t;
    for (const auto& row : tally)
      for (const Tally& x : row) {
        t.executions += x.executions;
        t.matched += x.matched;
        t.better_price += x.better_price;
        t.not_first += x.not_first;
      }
    return t;
  }
  std::uint64_t feed_errors() const {
    return malformed + duplicate_ref + unknown_ref + too_many_shares + bad_order + capacity + engine_disagreed;
  }
};

class Replay {
 public:
  Replay(const EngineConfig& cfg, Mode mode) : engine_(cfg), mode_(mode) {}

  void on_message(View raw) {
    ++stats_.messages;
    stats_.bytes += raw.size() + 2;
    Msg m;
    if (parse(raw, m) != Error::None) {
      ++stats_.malformed;
      return;
    }
    ++stats_.by_type[static_cast<unsigned char>(m.type)];
    apply(m);
  }

  void apply(const Msg& m) {
    switch (m.type) {
      case 'A':
      case 'F': return add(m.ref, m.locate, m.side, m.price, m.shares);
      case 'E':
      case 'C': return execute(m);
      case 'X': return cancel(m.ref, m.shares);
      case 'D': return cancel(m.ref, 0);
      case 'U': return replace(m);
      case 'S':
        if (m.code == 'Q') session_ = 1;
        if (m.code == 'M') session_ = 2;
        return;
      default: return;
    }
  }

  const ReplayStats& stats() const { return stats_; }
  const MatchingEngine& engine() const { return engine_; }

 private:
  // Displayed orders are added without matching: the feed says they rest, so the exchange did not trade them.
  void add(OrderId ref, SymbolId sym, Side side, Price price, Qty qty) {
    if (ref == 0 || qty == 0 || price == 0 || sym >= engine_.book().config().max_symbols) {
      ++stats_.bad_order;
      return;
    }
    BookStore& b = engine_.book();
    if (b.find(ref) != BookStore::kNil) {
      ++stats_.duplicate_ref;
      return;
    }
    if (b.add(ref, sym, side, price, qty) != Reason::None) {
      ++stats_.capacity;
      return;
    }
    if (b.size() > stats_.max_orders) stats_.max_orders = b.size();
    const std::uint32_t other = b.best(sym, opposite(side));
    if (other != BookStore::kNil) {
      const Price o = b.level(other).price;
      if (side == Side::Buy ? o <= price : o >= price) ++stats_.crossed_after_add;
    }
  }

  void cancel(OrderId ref, Qty shares) {
    BookStore& b = engine_.book();
    const std::uint32_t slot = b.find(ref);
    if (slot == BookStore::kNil) {
      ++stats_.unknown_ref;
      return;
    }
    take(slot, shares ? shares : b.order(slot).qty);
  }

  void take(std::uint32_t slot, Qty shares) {
    BookStore& b = engine_.book();
    const Qty have = b.order(slot).qty;
    if (shares > have) ++stats_.too_many_shares;
    if (shares >= have)
      b.remove(slot);
    else
      b.reduce(slot, shares);
  }

  void replace(const Msg& m) {
    BookStore& b = engine_.book();
    const std::uint32_t slot = b.find(m.ref);
    if (slot == BookStore::kNil) {
      ++stats_.unknown_ref;
      return;
    }
    const BookStore::Order old = b.order(slot);
    b.remove(slot);
    add(m.new_ref, old.symbol(), old.side(), m.price, m.shares);
  }

  void execute(const Msg& m) {
    BookStore& b = engine_.book();
    const std::uint32_t slot = b.find(m.ref);
    if (slot == BookStore::kNil || m.shares == 0) {
      ++stats_.unknown_ref;
      return;
    }
    if (mode_ == Mode::Book) return take(slot, m.shares);

    const BookStore::Order named = b.order(slot);
    Tally& t = stats_.tally[m.type == 'E' ? 0 : m.printable ? 1 : 2][session_];
    ++t.executions;
    // What will the engine pick? Looked up first, because letting it trade a different order would make the book
    // drift away from the feed.
    const std::uint32_t best = b.best(named.symbol(), named.side());
    if (best != named.level) {
      ++t.better_price;
      return take(slot, m.shares);
    }
    if (b.level(best).head != slot) {
      ++t.not_first;
      return take(slot, m.shares);
    }
    if (m.shares > named.qty) return take(slot, m.shares);  // counted as a feed error and as unmatched

    Command c;
    c.order = kIncoming;
    c.symbol = named.symbol();
    c.side = opposite(named.side());
    c.price = named.price;
    c.qty = m.shares;
    c.tif = Tif::Ioc;
    std::uint32_t trades = 0;
    bool same = true;
    engine_.apply(c, [&](const Event& e) {
      if (e.type == EventType::Accepted) return;
      same = same && e.type == EventType::Trade && e.other == m.ref && e.qty == m.shares;
      ++trades;
    });
    if (same && trades == 1)
      ++t.matched;
    else
      ++stats_.engine_disagreed;
  }

  static constexpr OrderId kIncoming = ~OrderId{0};  // never rests, so it can be reused

  MatchingEngine engine_;
  Mode mode_;
  int session_ = 0;
  ReplayStats stats_;
};

// Splits a byte stream into messages: u16 big-endian length, then the message.
class Splitter {
 public:
  explicit Splitter(std::size_t buffer = 1 << 22) : buf_(buffer) {}

  std::span<std::uint8_t> space() {
    if (begin_ > 0) {
      std::memmove(buf_.data(), buf_.data() + begin_, end_ - begin_);
      end_ -= begin_;
      begin_ = 0;
    }
    return {buf_.data() + end_, buf_.size() - end_};
  }
  void commit(std::size_t n) { end_ += n; }

  template <class F>
  void each(F&& f) {
    while (end_ - begin_ >= 2) {
      const std::size_t len = be16(buf_.data() + begin_);
      if (end_ - begin_ < 2 + len) return;
      f(View(buf_.data() + begin_ + 2, len));
      begin_ += 2 + len;
    }
  }
  std::size_t leftover() const { return end_ - begin_; }

 private:
  std::vector<std::uint8_t> buf_;  // larger than any message (64 KiB)
  std::size_t begin_ = 0, end_ = 0;
};

inline std::string to_json(const ReplayStats& s) {
  std::string out = "{\n";
  char line[256];
  auto field = [&](const char* name, std::uint64_t v) {
    std::snprintf(line, sizeof line, "  \"%s\": %llu,\n", name, static_cast<unsigned long long>(v));
    out += line;
  };
  auto tally = [&](const char* name, const Tally& t, const char* end) {
    std::snprintf(line, sizeof line,
                  "\"%s\": {\"executions\": %llu, \"matched\": %llu, \"better_price_available\": %llu, \"not_first_in_queue\": %llu}%s",
                  name, static_cast<unsigned long long>(t.executions), static_cast<unsigned long long>(t.matched),
                  static_cast<unsigned long long>(t.better_price), static_cast<unsigned long long>(t.not_first), end);
    out += line;
  };
  field("messages", s.messages);
  field("bytes", s.bytes);
  field("malformed", s.malformed);
  field("duplicate_reference", s.duplicate_ref);
  field("unknown_reference", s.unknown_ref);
  field("more_shares_than_resting", s.too_many_shares);
  field("bad_order", s.bad_order);
  field("capacity_exceeded", s.capacity);
  field("engine_disagreed", s.engine_disagreed);
  field("adds_that_locked_or_crossed", s.crossed_after_add);
  field("max_resting_orders", s.max_orders);
  out += "  \"messages_by_type\": {";
  bool first = true;
  for (int c = 0; c < 256; ++c) {
    if (!s.by_type[c]) continue;
    std::snprintf(line, sizeof line, "%s\"%c\": %llu", first ? "" : ", ", c, static_cast<unsigned long long>(s.by_type[c]));
    out += line;
    first = false;
  }
  out += "},\n  ";
  tally("total", s.total(), ",\n");
  static const char* const kinds[] = {"E", "C_printable", "C_non_printable"};
  static const char* const sessions[] = {"before_hours", "regular_hours", "after_hours"};
  for (int k = 0; k < 3; ++k) {
    std::snprintf(line, sizeof line, "  \"%s\": {", kinds[k]);
    out += line;
    for (int w = 0; w < 3; ++w) tally(sessions[w], s.tally[k][w], w < 2 ? ", " : "}");
    out += k < 2 ? ",\n" : "\n";
  }
  return out + "}\n";
}

}  // namespace rex::itch
