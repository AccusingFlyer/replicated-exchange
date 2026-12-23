// Order storage for many symbols. All memory is reserved in the constructor; no operation allocates.
//
//   id index   open-addressing hash table: order id -> order slot
//   orders     slab of nodes; each price level is an intrusive FIFO list of nodes
//   levels     slab of price levels
//   sides      per symbol and side, a sorted array of (price key, level) with the best price at the end
#pragma once
#include <sys/mman.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>

#include "rex/hash.hpp"
#include "rex/types.hpp"

namespace rex {

struct EngineConfig {
  std::uint32_t max_symbols = 16;
  std::uint32_t max_orders = 1u << 16;          // resting orders across all symbols
  std::uint32_t max_levels_per_side = 1u << 12;  // distinct prices on one side of one symbol
};

// Dense: accessed all over, so back it with 2 MiB pages where the kernel allows. Random access to tens of
// megabytes through 4 KiB pages misses the TLB on almost every order. Sparse: mostly untouched, so huge pages
// would commit memory that is never used.
enum class Pages { Dense, Sparse };

// Fixed-size zeroed array. Large blocks come from the kernel as untouched zero pages, so capacity that is never
// used costs address space rather than memory.
template <class T>
class FixedArray {
  static_assert(std::is_trivially_copyable_v<T>);

 public:
  explicit FixedArray(std::size_t n, Pages pages = Pages::Sparse) : n_(n) {
    constexpr std::size_t kHuge = std::size_t{2} << 20;
    const std::size_t bytes = n * sizeof(T);
    if (pages == Pages::Dense && bytes >= kHuge) {
      const std::size_t rounded = (bytes + kHuge - 1) / kHuge * kHuge;
      void* p = std::aligned_alloc(kHuge, rounded);
      if (!p) throw std::bad_alloc();
      p_.reset(static_cast<T*>(p));
      ::madvise(p, rounded, MADV_HUGEPAGE);  // a hint; failure only costs speed
      std::memset(p, 0, bytes);
    } else {
      p_.reset(static_cast<T*>(std::calloc(n ? n : 1, sizeof(T))));
      if (!p_) throw std::bad_alloc();
    }
  }
  T& operator[](std::size_t i) {
    assert(i < n_);
    return p_.get()[i];
  }
  const T& operator[](std::size_t i) const {
    assert(i < n_);
    return p_.get()[i];
  }
  T* data() { return p_.get(); }
  const T* data() const { return p_.get(); }
  std::size_t size() const { return n_; }

 private:
  struct Free {
    void operator()(T* p) const { std::free(p); }
  };
  std::size_t n_;
  std::unique_ptr<T, Free> p_;
};

class BookStore {
 public:
  static constexpr std::uint32_t kNil = 0xffffffffu;

  struct Order {
    OrderId id;
    Qty qty;
    std::uint32_t prev, next;  // neighbours in the level's FIFO; `next` also links the free list
    std::uint32_t level;
    Price price;
    std::uint32_t symbol_side;  // symbol << 1 | side
    SymbolId symbol() const { return symbol_side >> 1; }
    Side side() const { return static_cast<Side>(symbol_side & 1); }
  };
  static_assert(sizeof(Order) == 32);

  struct Level {
    std::uint64_t total_qty;
    std::uint32_t head, tail;  // `head` also links the free list
    Price price;
    std::uint32_t orders;
  };

  explicit BookStore(const EngineConfig& cfg)
      : cfg_(validated(cfg)),
        orders_(cfg.max_orders, Pages::Dense),
        levels_(std::min<std::uint64_t>(cfg.max_orders,
                                        2ull * cfg.max_symbols * cfg.max_levels_per_side),
                Pages::Dense),
        side_count_(2ull * cfg.max_symbols),
        side_refs_(2ull * cfg.max_symbols * cfg.max_levels_per_side),
        index_(std::bit_ceil(2ull * cfg.max_orders), Pages::Dense),
        index_mask_(index_.size() - 1),
        index_shift_(64 - std::countr_zero(index_.size())) {}

  const EngineConfig& config() const { return cfg_; }
  std::uint32_t size() const { return live_orders_; }
  bool full() const { return live_orders_ == cfg_.max_orders; }

  // Touch every page now so that first use does not take page faults later.
  void prefault() {
    touch(orders_);
    touch(levels_);
    touch(side_count_);
    touch(side_refs_);
    touch(index_);
  }

  std::uint32_t find(OrderId id) const {
    for (std::size_t i = home(id);; i = (i + 1) & index_mask_) {
      const IndexEntry& e = index_[i];
      if (e.id == id) return e.slot;
      if (e.id == 0) return kNil;
    }
  }

  // Hint that find(id) or add(id) is coming soon.
  void prefetch(OrderId id) const { __builtin_prefetch(index_.data() + home(id)); }

  const Order& order(std::uint32_t slot) const { return orders_[slot]; }
  const Level& level(std::uint32_t l) const { return levels_[l]; }

  // Level at `depth` from the best price (0 = best), or kNil.
  std::uint32_t level_at(SymbolId sym, Side side, std::uint32_t depth) const {
    const std::uint32_t s = side_index(sym, side);
    const std::uint32_t n = side_count_[s];
    return depth < n ? refs(s)[n - 1 - depth].level : kNil;
  }
  std::uint32_t best(SymbolId sym, Side side) const { return level_at(sym, side, 0); }
  std::uint32_t level_count(SymbolId sym, Side side) const { return side_count_[side_index(sym, side)]; }

  // Append to the back of the FIFO at `price`. Does not match and does not check for duplicate ids.
  Reason add(OrderId id, SymbolId sym, Side side, Price price, Qty qty) {
    if (full()) return Reason::OrderCapacity;
    const std::uint32_t s = side_index(sym, side);
    const std::uint32_t l = find_or_create_level(s, side, price);
    if (l == kNil) return Reason::LevelCapacity;
    const std::uint32_t slot = take_order();
    Level& lv = levels_[l];
    orders_[slot] = Order{id, qty, lv.tail, kNil, l, price, s};
    if (lv.tail == kNil)
      lv.head = slot;
    else
      orders_[lv.tail].next = slot;
    lv.tail = slot;
    lv.total_qty += qty;
    ++lv.orders;
    index_insert(id, slot);
    return Reason::None;
  }

  // Lower an order's quantity in place, keeping its queue position. `by` must be less than its quantity.
  void reduce(std::uint32_t slot, Qty by) {
    Order& o = orders_[slot];
    assert(by < o.qty);
    o.qty -= by;
    levels_[o.level].total_qty -= by;
  }

  void remove(std::uint32_t slot) {
    const Order o = orders_[slot];
    Level& lv = levels_[o.level];
    lv.total_qty -= o.qty;
    (o.prev == kNil ? lv.head : orders_[o.prev].next) = o.next;
    (o.next == kNil ? lv.tail : orders_[o.next].prev) = o.prev;
    if (--lv.orders == 0) erase_level(o.symbol_side, o.side(), o.price, o.level);
    index_erase(o.id);
    orders_[slot].next = free_order_;
    free_order_ = slot;
    --live_orders_;
  }

  // Structural self-check for tests; returns nullptr or a description of the first problem.
  const char* check() const;

  // Visit resting orders in canonical order: symbol, side, best price first, then queue position.
  template <class F>
  void for_each(F&& f) const {
    for (SymbolId sym = 0; sym < cfg_.max_symbols; ++sym)
      for (Side side : {Side::Buy, Side::Sell})
        for (std::uint32_t d = 0, n = level_count(sym, side); d < n; ++d)
          for (std::uint32_t o = levels_[level_at(sym, side, d)].head; o != kNil; o = orders_[o].next)
            f(orders_[o]);
  }

 private:
  struct IndexEntry {
    OrderId id;
    std::uint32_t slot;
    std::uint32_t pad;
  };
  // Prices are stored as a key that grows as the price gets better, so both sides share one code path.
  struct LevelRef {
    std::uint32_t key;
    std::uint32_t level;
  };

  static const EngineConfig& validated(const EngineConfig& c) {
    if (!c.max_symbols || !c.max_orders || !c.max_levels_per_side || c.max_orders >= (1u << 31) ||
        c.max_symbols >= (1u << 31))
      throw std::invalid_argument("bad EngineConfig");
    return c;
  }
  static std::uint32_t side_index(SymbolId sym, Side side) {
    return sym << 1 | static_cast<std::uint32_t>(side);
  }
  static std::uint32_t price_key(Side side, Price p) { return side == Side::Buy ? p : ~p; }
  LevelRef* refs(std::uint32_t s) { return side_refs_.data() + std::size_t{s} * cfg_.max_levels_per_side; }
  const LevelRef* refs(std::uint32_t s) const {
    return side_refs_.data() + std::size_t{s} * cfg_.max_levels_per_side;
  }

  template <class T>
  static void touch(FixedArray<T>& a) {
    auto* p = reinterpret_cast<volatile unsigned char*>(a.data());
    for (std::size_t i = 0; i < a.size() * sizeof(T); i += 4096) p[i] = p[i];
  }

  // Number of levels strictly worse than `key`, i.e. the position of `key` in the sorted array.
  // Most activity is close to the best price, at the end, so search outwards from there with growing steps and
  // then bisect. Cost grows with the logarithm of the distance from the best price, not of the book's depth.
  static std::uint32_t position(const LevelRef* r, std::uint32_t n, std::uint32_t key) {
    std::uint32_t hi = n, step = 1;  // every level at or after `hi` has a key >= `key`
    while (hi > 0) {
      const std::uint32_t probe = hi > step ? hi - step : 0;
      if (r[probe].key < key) {
        std::uint32_t lo = probe + 1;  // every level before `lo` has a smaller key
        while (lo < hi) {
          const std::uint32_t mid = lo + (hi - lo) / 2;
          if (r[mid].key < key)
            lo = mid + 1;
          else
            hi = mid;
        }
        return lo;
      }
      hi = probe;
      step *= 2;
    }
    return 0;
  }

  std::uint32_t find_or_create_level(std::uint32_t s, Side side, Price price) {
    LevelRef* r = refs(s);
    const std::uint32_t n = side_count_[s];
    const std::uint32_t key = price_key(side, price);
    const std::uint32_t pos = position(r, n, key);
    if (pos < n && r[pos].key == key) return r[pos].level;
    if (n == cfg_.max_levels_per_side) return kNil;
    std::uint32_t l = free_level_;
    if (l != kNil)
      free_level_ = levels_[l].head;
    else
      l = level_high_water_++;
    levels_[l] = Level{0, kNil, kNil, price, 0};
    std::copy_backward(r + pos, r + n, r + n + 1);
    r[pos] = LevelRef{key, l};
    ++side_count_[s];
    return l;
  }

  void erase_level(std::uint32_t s, Side side, Price price, std::uint32_t l) {
    LevelRef* r = refs(s);
    const std::uint32_t n = side_count_[s];
    const std::uint32_t pos = position(r, n, price_key(side, price));
    assert(pos < n && r[pos].level == l);
    std::copy(r + pos + 1, r + n, r + pos);
    --side_count_[s];
    levels_[l].head = free_level_;
    free_level_ = l;
  }

  std::uint32_t take_order() {
    ++live_orders_;
    if (free_order_ == kNil) return order_high_water_++;
    const std::uint32_t slot = free_order_;
    free_order_ = orders_[slot].next;
    return slot;
  }

  std::size_t home(OrderId id) const { return (id * 0x9e3779b97f4a7c15ULL) >> index_shift_; }

  void index_insert(OrderId id, std::uint32_t slot) {
    std::size_t i = home(id);
    while (index_[i].id != 0) i = (i + 1) & index_mask_;
    index_[i] = IndexEntry{id, slot, 0};
  }

  // Backward-shift deletion: no tombstones, so probe lengths do not degrade over a long day.
  void index_erase(OrderId id) {
    std::size_t i = home(id);
    while (index_[i].id != id) i = (i + 1) & index_mask_;
    for (std::size_t j = (i + 1) & index_mask_; index_[j].id != 0; j = (j + 1) & index_mask_) {
      const std::size_t h = home(index_[j].id);
      if (((j - h) & index_mask_) >= ((j - i) & index_mask_)) {
        index_[i] = index_[j];
        i = j;
      }
    }
    index_[i] = IndexEntry{};
  }

  EngineConfig cfg_;
  FixedArray<Order> orders_;
  FixedArray<Level> levels_;
  FixedArray<std::uint32_t> side_count_;
  FixedArray<LevelRef> side_refs_;
  FixedArray<IndexEntry> index_;
  std::size_t index_mask_;
  int index_shift_;
  std::uint32_t free_order_ = kNil, order_high_water_ = 0, live_orders_ = 0;
  std::uint32_t free_level_ = kNil, level_high_water_ = 0;
};

inline const char* BookStore::check() const {
  std::uint64_t seen = 0;
  for (SymbolId sym = 0; sym < cfg_.max_symbols; ++sym) {
    for (Side side : {Side::Buy, Side::Sell}) {
      const std::uint32_t s = side_index(sym, side);
      const LevelRef* r = refs(s);
      for (std::uint32_t i = 0; i < side_count_[s]; ++i) {
        if (i && r[i - 1].key >= r[i].key) return "levels out of order";
        const Level& lv = levels_[r[i].level];
        if (price_key(side, lv.price) != r[i].key) return "level price does not match its key";
        if (lv.orders == 0) return "empty level left in book";
        std::uint64_t qty = 0;
        std::uint32_t n = 0, prev = kNil;
        for (std::uint32_t o = lv.head; o != kNil; prev = o, o = orders_[o].next) {
          const Order& ord = orders_[o];
          if (ord.prev != prev) return "broken FIFO back link";
          if (ord.qty == 0) return "resting order with zero quantity";
          if (ord.level != r[i].level || ord.price != lv.price || ord.symbol_side != s)
            return "order does not belong to its level";
          if (find(ord.id) != o) return "order missing from id index";
          qty += ord.qty;
          ++n;
        }
        if (prev != lv.tail) return "tail does not match FIFO";
        if (qty != lv.total_qty || n != lv.orders) return "level totals wrong";
        seen += n;
      }
    }
  }
  return seen == live_orders_ ? nullptr : "live order count wrong";
}

}  // namespace rex
