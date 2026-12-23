// Synthetic ITCH feed: runs random orders through the reference engine and writes what it did as ITCH messages.
// The feed follows price-time priority by construction, so validating it must give a 100% match rate.
#pragma once
#include <map>
#include <vector>

#include "rex/itch.hpp"
#include "rex/reference_engine.hpp"
#include "rex/workload.hpp"

namespace rex::itch {

class Generator {
 public:
  explicit Generator(std::uint64_t seed, std::uint32_t symbols = 8)
      : engine_(EngineConfig{symbols, 1u << 16, 1u << 12}), load_(config(symbols), seed) {
    system('Q');
  }

  // Appends about `commands` orders' worth of messages, each with its 2-byte length.
  void generate(std::size_t commands) {
    for (std::size_t i = 0; i < commands; ++i) {
      const Command c = load_.next();
      Event order{};  // the Accepted or Replaced event of this command
      Qty left = 0;
      for (const Event& e : engine_.apply(c)) {
        clock_ += 100;
        switch (e.type) {
          case EventType::Accepted:
          case EventType::Replaced:
            order = e;
            left = e.qty;
            break;
          case EventType::Trade:
            left -= e.qty;
            if (order.type == EventType::Replaced && !gone_) {  // a crossing replace leaves the book first
              del(e.symbol, order.other);
              gone_ = true;
            }
            begin('E', e.symbol);
            put(e.other, 8);
            put(e.qty, 4);
            put(++match_, 8);
            end();
            break;
          case EventType::Canceled:
            if (e.reason != Reason::UserCancel) {
              if (order.type == EventType::Replaced && !gone_) del(e.symbol, order.other);
              gone_ = true;
              left = 0;
            } else if (e.leaves == 0) {
              del(e.symbol, e.order);
            } else {
              begin('X', e.symbol);
              put(e.order, 8);
              put(e.qty, 4);
              end();
            }
            break;
          default: break;
        }
      }
      if (order.order && left) {
        if (order.type == EventType::Replaced && !gone_) {
          begin('U', order.symbol);
          put(order.other, 8);
          put(order.order, 8);
          put(left, 4);
          put(order.price, 4);
        } else {
          begin('A', order.symbol);
          put(order.order, 8);
          put(order.side == Side::Buy ? 'B' : 'S', 1);
          put(left, 4);
          put(0x5445535420202020, 8);  // stock name "TEST    "
          put(order.price, 4);
        }
        end();
      }
      gone_ = false;
    }
  }

  std::vector<std::uint8_t> out;

 private:
  static WorkloadConfig config(std::uint32_t symbols) {
    WorkloadConfig w;
    w.symbols = symbols;
    w.half_spread = 40;
    w.recent_ids = 3000;
    return w;
  }
  void system(char code) {
    begin('S', 0);
    put(static_cast<std::uint8_t>(code), 1);
    end();
  }
  void del(SymbolId sym, OrderId ref) {
    begin('D', sym);
    put(ref, 8);
    end();
  }
  void begin(char type, SymbolId sym) {
    start_ = out.size();
    out.resize(start_ + 2);
    put(static_cast<std::uint8_t>(type), 1);
    put(sym, 2);
    put(0, 2);
    put(clock_, 6);
  }
  void end() {
    const std::size_t len = out.size() - start_ - 2;
    out[start_] = static_cast<std::uint8_t>(len >> 8);
    out[start_ + 1] = static_cast<std::uint8_t>(len);
  }
  void put(std::uint64_t v, int n) {
    const std::size_t at = out.size();
    out.resize(at + static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) out[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * (n - 1 - i)));
  }

  ReferenceEngine engine_;
  Workload load_;
  std::uint64_t clock_ = 34'200'000'000'000ull, match_ = 0;
  std::size_t start_ = 0;
  bool gone_ = false;
};

}  // namespace rex::itch
