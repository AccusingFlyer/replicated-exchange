// Wire-stable value types shared by the matching engine, the replicated state machine and the tools.
#pragma once
#include <cstdint>
#include <type_traits>

namespace rex {

using OrderId = std::uint64_t;  // chosen by the sender; 0 is invalid
using Price = std::uint32_t;    // integer ticks (Nasdaq uses 1/10000 USD); 0 is invalid
using Qty = std::uint32_t;
using SymbolId = std::uint32_t;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

enum class CmdType : std::uint8_t { New = 0, Cancel = 1, Replace = 2, Query = 3 };
enum class Tif : std::uint8_t { Limit = 0, Ioc = 1, Fok = 2, PostOnly = 3 };

enum class EventType : std::uint8_t {
  Accepted = 1,  // qty = order quantity
  Trade = 2,     // order = taker, other = maker, leaves = maker quantity still resting
  Canceled = 3,  // qty = quantity removed, leaves = quantity still resting (non-zero for a partial cancel)
  Replaced = 4,  // order = new id, other = old id
  Rejected = 5,  // no state changed
  Quote = 6,     // reply to Query: price/qty = best bid, other = best ask price, leaves = best ask qty
};

enum class Reason : std::uint8_t {
  None = 0,
  UserCancel = 1,
  IocRemainder = 2,
  FokUnfillable = 3,
  OrderCapacity = 4,
  LevelCapacity = 5,
  BadId = 6,
  DuplicateId = 7,
  BadSymbol = 8,
  BadPrice = 9,
  BadQty = 10,
  BadType = 11,
  UnknownOrder = 12,
  WouldCross = 13,
  NotOwner = 14,  // order id belongs to another client
};

struct Command {
  OrderId order = 0;  // New/Replace: id of the new order. Cancel: order to cancel.
  OrderId other = 0;  // Replace: id of the order being replaced.
  SymbolId symbol = 0;
  Price price = 0;
  Qty qty = 0;  // Cancel: quantity to remove; 0 means all of it.
  CmdType type = CmdType::New;
  Side side = Side::Buy;
  Tif tif = Tif::Limit;
  std::uint8_t pad = 0;
  bool operator==(const Command&) const = default;
};
static_assert(sizeof(Command) == 32 && std::has_unique_object_representations_v<Command>);

struct Event {
  std::uint64_t seq = 0;
  OrderId order = 0;
  OrderId other = 0;
  SymbolId symbol = 0;
  Price price = 0;
  Qty qty = 0;
  Qty leaves = 0;
  EventType type = EventType::Accepted;
  Reason reason = Reason::None;
  Side side = Side::Buy;
  std::uint8_t pad0 = 0;
  std::uint32_t pad1 = 0;
  bool operator==(const Event&) const = default;
};
// No hidden padding, so "byte-identical events" can be checked with memcmp and hashed directly.
static_assert(sizeof(Event) == 48 && std::has_unique_object_representations_v<Event>);

}  // namespace rex
