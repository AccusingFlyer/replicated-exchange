// Replays an ITCH feed into the engine. docs/VALIDATION.md defines what is counted.
#pragma once
#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "rex/engine.hpp"
#include "rex/itch.hpp"

namespace rex::itch {

enum class Mode { Book, Validate };

struct Tally {
  std::uint64_t executions = 0, matched = 0, better_price = 0, not_first = 0;
};

// How an order came to rest, as far as the feed tells.
enum class Origin : std::uint8_t { Add, AddAttributed, ReplaceNewPrice, ReplaceSamePriceSmaller, ReplaceSamePriceLarger };
inline constexpr const char* kOriginNames[] = {"add", "add_attributed", "replace_new_price", "replace_same_price_not_larger",
                                               "replace_same_price_larger"};

// What the feed says about executions where an older order at the same price was passed over. These numbers explain
// mismatches; they do not change what counts as one.
struct Diagnosis {
  std::uint64_t cases = 0;
  std::uint64_t better_for_taker = 0, same_price = 0, worse_for_taker = 0;  // execution price against displayed price
  std::uint64_t executed_origin[5] = {}, skipped_origin[5] = {};
  std::uint64_t ahead_one = 0, ahead_2_to_5 = 0, ahead_more = 0;  // orders that were passed over
  // What happened next to the order at the head of the queue.
  std::uint64_t head_canceled_1ms = 0, head_traded_1ms = 0, head_canceled_later = 0, head_traded_later = 0;
  std::uint64_t first_minute = 0;    // of regular hours
  std::uint64_t executed_is_newest = 0;  // the executed order was the last in the queue
  std::map<std::string, std::uint64_t> by_stock;
  std::map<std::uint32_t, std::uint64_t> by_time;  // hhmm of the start of the five-minute interval
};

struct ReplayStats {
  Diagnosis diagnosis[2];  // E, C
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
  Replay(const EngineConfig& cfg, Mode mode)
      : engine_(cfg), mode_(mode), notes_(mode == Mode::Validate ? cfg.max_orders : 0) {}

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
    now_ = m.timestamp;
    switch (m.type) {
      case 'A': return add(m.ref, m.locate, m.side, m.price, m.shares, Origin::Add);
      case 'F': return add(m.ref, m.locate, m.side, m.price, m.shares, Origin::AddAttributed);
      case 'E':
      case 'C': return execute(m);
      case 'X': return cancel(m.ref, m.shares);
      case 'D': return cancel(m.ref, 0);
      case 'U': return replace(m);
      case 'R': {
        std::string name(m.stock, 8);
        name.erase(name.find_last_not_of(' ') + 1);
        for (char& c : name)
          if (c < '!' || c > '~' || c == '"' || c == '\\') c = '?';  // safe to print as JSON
        names_[m.locate] = std::move(name);
        return;
      }
      case 'S':
        if (m.code == 'Q') {
          session_ = 1;
          opened_ = m.timestamp;
        }
        if (m.code == 'M') session_ = 2;
        return;
      default: return;
    }
  }

  const ReplayStats& stats() const { return stats_; }
  const MatchingEngine& engine() const { return engine_; }

 private:
  // Displayed orders are added without matching: the feed says they rest, so the exchange did not trade them.
  void add(OrderId ref, SymbolId sym, Side side, Price price, Qty qty, Origin origin) {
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
    if (mode_ == Mode::Validate) notes_[b.find(ref)] = Note{0, origin, 0};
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
    settle(slot, false);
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
    settle(slot, false);
    const BookStore::Order old = b.order(slot);
    b.remove(slot);
    add(m.new_ref, old.symbol(), old.side(), m.price, m.shares,
        m.price != old.price    ? Origin::ReplaceNewPrice
        : m.shares <= old.qty ? Origin::ReplaceSamePriceSmaller
                              : Origin::ReplaceSamePriceLarger);
  }

  void execute(const Msg& m) {
    BookStore& b = engine_.book();
    const std::uint32_t slot = b.find(m.ref);
    if (slot == BookStore::kNil || m.shares == 0) {
      ++stats_.unknown_ref;
      return;
    }
    if (mode_ == Mode::Book) return take(slot, m.shares);

    settle(slot, true);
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
      diagnose(m, slot);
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

  struct Note {
    std::uint64_t skipped_at;  // time of the last execution that passed this order over, 0 if none is pending
    Origin origin;
    std::uint8_t which;  // index into ReplayStats::diagnosis for that execution
  };

  void diagnose(const Msg& m, std::uint32_t slot) {
    const BookStore& b = engine_.book();
    const BookStore::Order& o = b.order(slot);
    const std::uint32_t head = b.level(o.level).head;
    const std::uint8_t which = m.type == 'C';
    Diagnosis& d = stats_.diagnosis[which];
    ++d.cases;
    if (m.type == 'E' || m.price == o.price)
      ++d.same_price;
    else if ((m.price > o.price) == (o.side() == Side::Buy))  // a resting buyer paid more: good for the taker
      ++d.better_for_taker;
    else
      ++d.worse_for_taker;
    ++d.executed_origin[static_cast<int>(notes_[slot].origin)];
    ++d.skipped_origin[static_cast<int>(notes_[head].origin)];
    std::uint32_t ahead = 0;
    for (std::uint32_t p = o.prev; p != BookStore::kNil && ahead < 6; p = b.order(p).prev) ++ahead;
    ++(ahead == 1 ? d.ahead_one : ahead < 6 ? d.ahead_2_to_5 : d.ahead_more);
    d.first_minute += session_ == 1 && now_ - opened_ < 60'000'000'000ull;
    ++d.by_stock[names_[m.locate]];
    const auto minutes = static_cast<std::uint32_t>(now_ / 60'000'000'000ull);
    ++d.by_time[minutes / 60 * 100 + minutes % 60 / 5 * 5];
    d.executed_is_newest += o.next == BookStore::kNil;
    if (notes_[head].skipped_at == 0) {
      notes_[head].skipped_at = now_;
      notes_[head].which = which;
    }
  }

  // The next thing that happens to an order that was passed over.
  void settle(std::uint32_t slot, bool traded) {
    if (mode_ == Mode::Book || notes_[slot].skipped_at == 0) return;
    Diagnosis& d = stats_.diagnosis[notes_[slot].which];
    const bool soon = now_ - notes_[slot].skipped_at <= 1'000'000;
    ++(traded ? (soon ? d.head_traded_1ms : d.head_traded_later) : (soon ? d.head_canceled_1ms : d.head_canceled_later));
    notes_[slot].skipped_at = 0;
  }

  static constexpr OrderId kIncoming = ~OrderId{0};  // never rests, so it can be reused

  MatchingEngine engine_;
  Mode mode_;
  int session_ = 0;
  std::uint64_t now_ = 0, opened_ = 0;
  std::map<std::uint16_t, std::string> names_;
  FixedArray<Note> notes_;  // by order slot; validation mode only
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
    out += ",\n";
  }
  for (int k = 0; k < 2; ++k) {
    const Diagnosis& d = s.diagnosis[k];
    out += k ? "  \"passed_over_C\": {" : "  \"passed_over_E\": {";
    const std::pair<const char*, std::uint64_t> rows[] = {
        {"cases", d.cases},
        {"price_better_for_taker_than_displayed", d.better_for_taker},
        {"price_as_displayed", d.same_price},
        {"price_worse_for_taker_than_displayed", d.worse_for_taker},
        {"one_order_ahead", d.ahead_one},
        {"two_to_five_ahead", d.ahead_2_to_5},
        {"more_ahead", d.ahead_more},
        {"executed_order_was_last_in_queue", d.executed_is_newest},
        {"in_first_minute_of_regular_hours", d.first_minute},
        {"distinct_heads_canceled_within_1ms", d.head_canceled_1ms},
        {"distinct_heads_traded_within_1ms", d.head_traded_1ms},
        {"distinct_heads_canceled_later", d.head_canceled_later},
        {"distinct_heads_traded_later", d.head_traded_later},
    };
    for (const auto& [name, v] : rows) {
      std::snprintf(line, sizeof line, "\"%s\": %llu, ", name, static_cast<unsigned long long>(v));
      out += line;
    }
    for (int side = 0; side < 2; ++side) {
      out += side ? ", \"head_origin\": {" : "\"executed_origin\": {";
      for (int i = 0; i < 5; ++i) {
        std::snprintf(line, sizeof line, "%s\"%s\": %llu", i ? ", " : "", kOriginNames[i],
                      static_cast<unsigned long long>((side ? d.skipped_origin : d.executed_origin)[i]));
        out += line;
      }
      out += "}";
    }
    std::vector<std::pair<std::uint64_t, std::string>> top;
    for (const auto& [name, n] : d.by_stock) top.emplace_back(n, name);
    std::sort(top.rbegin(), top.rend());
    std::snprintf(line, sizeof line, ", \"stocks\": %zu, \"top_stocks\": {", top.size());
    out += line;
    for (std::size_t i = 0; i < top.size() && i < 10; ++i) {
      std::snprintf(line, sizeof line, "%s\"%s\": %llu", i ? ", " : "", top[i].second.c_str(), static_cast<unsigned long long>(top[i].first));
      out += line;
    }
    out += "}, \"by_five_minutes\": {";
    bool head = true;
    for (const auto& [t, n] : d.by_time) {
      std::snprintf(line, sizeof line, "%s\"%04u\": %llu", head ? "" : ", ", t, static_cast<unsigned long long>(n));
      out += line;
      head = false;
    }
    out += "}";
    out += k ? "}\n" : "},\n";
  }
  return out + "}\n";
}

}  // namespace rex::itch
