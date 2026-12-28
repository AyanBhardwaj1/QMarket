#pragma once
// Level-3 (order-by-order) limit order book and matching engine.
//
//  * Price-time (FIFO) priority. Prices are integer ticks within a fixed band.
//  * Each side is a dense ladder of price levels indexed by tick, holding an
//    intrusive doubly-linked FIFO of orders: O(1) add / cancel / fill.
//  * Best-price discovery after a level empties uses a hierarchical bitset:
//    O(1) (three word reads + tzcnt/lzcnt) instead of a tree walk.
//  * Orders live in a fixed-capacity pool (no allocation while trading) and
//    are located by id through an open-addressing hash map.
//  * Order types: Limit (GTC), Market, IOC, FOK, PostOnly. Optional
//    self-trade prevention (cancel resting). Quantity reduction keeps queue
//    priority; price amendments are cancel/replace and lose priority.
//  * Events are delivered to a statically-dispatched Listener (zero overhead
//    with NullListener), so the same engine serves benchmarks and simulators.

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "qm/core/object_pool.hpp"
#include "qm/core/types.hpp"
#include "qm/lob/flat_id_map.hpp"
#include "qm/lob/hier_bitset.hpp"

namespace qm::lob {

enum class OrderType : std::uint8_t { Limit, Market, IOC, FOK, PostOnly };

enum class Status : std::uint8_t {
  Resting,         // fully or partially rested on the book
  Filled,          // completely executed on entry
  Cancelled,       // IOC/Market remainder cancelled, or FOK killed
  Rejected,        // invalid / post-only would cross / duplicate id / out of band
};

enum class RejectReason : std::uint8_t { None, DuplicateId, BadQty, OutOfBand, WouldCross, PoolFull };

struct Level;

struct Order {
  OrderId id = kInvalidOrder;
  Price price = 0;
  Qty qty = 0;        // remaining quantity
  Qty orig_qty = 0;
  Timestamp ts = 0;
  std::uint32_t owner = 0;  // 0 = anonymous (no self-trade prevention)
  Side side = Side::Buy;
  Order* prev = nullptr;
  Order* next = nullptr;
};

struct Level {
  Order* head = nullptr;
  Order* tail = nullptr;
  Qty total = 0;
  std::uint32_t count = 0;
};

struct OrderRequest {
  OrderId id = kInvalidOrder;
  Side side = Side::Buy;
  OrderType type = OrderType::Limit;
  Price price = 0;  // ignored for Market
  Qty qty = 0;
  std::uint32_t owner = 0;
  Timestamp ts = 0;
};

struct Trade {
  OrderId maker_id;
  OrderId taker_id;
  std::uint32_t maker_owner;
  std::uint32_t taker_owner;
  Price price;
  Qty qty;
  Side taker_side;
  Timestamp ts;
  Qty maker_leaves;  // maker remaining after this fill
};

struct SubmitResult {
  Status status = Status::Rejected;
  Qty filled = 0;
  Qty resting = 0;
  RejectReason reason = RejectReason::None;
};

/// Default listener: every hook compiles away.
struct NullListener {
  void on_trade(const Trade&) noexcept {}
  void on_rest(const Order&) noexcept {}
  void on_cancel(const Order&, Qty /*cancelled_qty*/) noexcept {}
  void on_reject(const OrderRequest&, RejectReason) noexcept {}
};

struct BookConfig {
  Price min_price = 0;              // lowest tradable tick
  std::size_t num_ticks = 1 << 16;  // band width in ticks (<= 262,144)
  std::size_t max_orders = 1 << 18; // pool capacity (live resting orders)
  bool self_trade_prevention = true;
};

template <class Listener = NullListener>
class OrderBook {
 public:
  explicit OrderBook(const BookConfig& cfg = {}, Listener* listener = nullptr)
      : cfg_(cfg),
        listener_(listener ? listener : &local_),
        pool_(cfg.max_orders),
        ids_(cfg.max_orders),
        bids_(cfg.num_ticks),
        asks_(cfg.num_ticks),
        bid_bits_(cfg.num_ticks),
        ask_bits_(cfg.num_ticks) {}

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  // ------------------------------------------------------------------ queries
  Price min_price() const noexcept { return cfg_.min_price; }
  Price max_price() const noexcept { return cfg_.min_price + static_cast<Price>(cfg_.num_ticks) - 1; }
  bool in_band(Price p) const noexcept { return p >= min_price() && p <= max_price(); }

  bool has_bid() const noexcept { return best_bid_ != kInvalidPrice; }
  bool has_ask() const noexcept { return best_ask_ != kInvalidPrice; }
  Price best_bid() const noexcept { return best_bid_; }
  Price best_ask() const noexcept { return best_ask_; }
  Price spread() const noexcept { return has_bid() && has_ask() ? best_ask_ - best_bid_ : kInvalidPrice; }
  /// Mid in ticks (may be x.5); NaN-free: returns the one-sided quote if needed.
  double mid() const noexcept {
    if (has_bid() && has_ask()) return 0.5 * static_cast<double>(best_bid_ + best_ask_);
    if (has_bid()) return static_cast<double>(best_bid_);
    if (has_ask()) return static_cast<double>(best_ask_);
    return 0.0;
  }

  Qty depth(Side s, Price p) const noexcept {
    return in_band(p) ? ladder(s)[idx(p)].total : 0;
  }
  std::uint32_t level_count(Side s, Price p) const noexcept {
    return in_band(p) ? ladder(s)[idx(p)].count : 0;
  }
  Qty best_bid_qty() const noexcept { return has_bid() ? bids_[idx(best_bid_)].total : 0; }
  Qty best_ask_qty() const noexcept { return has_ask() ? asks_[idx(best_ask_)].total : 0; }

  std::size_t order_count() const noexcept { return ids_.size(); }
  const Order* find(OrderId id) const noexcept { return ids_.find(id); }

  /// Visit up to `max_levels` non-empty levels from the touch outward:
  /// f(Price, Qty total, uint32 count).
  template <class F>
  void for_each_level(Side s, std::size_t max_levels, F&& f) const {
    const HierBitset& bits = s == Side::Buy ? bid_bits_ : ask_bits_;
    Price p = s == Side::Buy ? best_bid_ : best_ask_;
    for (std::size_t n = 0; n < max_levels && p != kInvalidPrice; ++n) {
      const Level& lv = ladder(s)[idx(p)];
      f(p, lv.total, lv.count);
      std::size_t nx = s == Side::Buy ? (idx(p) == 0 ? HierBitset::npos : bits.prev_le(idx(p) - 1))
                                      : bits.next_ge(idx(p) + 1);
      p = nx == HierBitset::npos ? kInvalidPrice : px(nx);
    }
  }

  /// Quantity resting ahead of an order in its FIFO queue (queue position).
  Qty queue_ahead(OrderId id) const noexcept {
    const Order* o = ids_.find(id);
    if (!o) return -1;
    Qty ahead = 0;
    for (const Order* q = ladder(o->side)[idx(o->price)].head; q && q != o; q = q->next) ahead += q->qty;
    return ahead;
  }

  // ---------------------------------------------------------------- mutators
  SubmitResult submit(const OrderRequest& rq) {
    SubmitResult res;
    if (rq.qty <= 0) return reject(rq, RejectReason::BadQty);
    if (rq.id == kInvalidOrder || ids_.find(rq.id)) return reject(rq, RejectReason::DuplicateId);
    const bool is_market = rq.type == OrderType::Market;
    if (!is_market && !in_band(rq.price)) return reject(rq, RejectReason::OutOfBand);
    const Price limit = is_market ? (rq.side == Side::Buy ? max_price() : min_price()) : rq.price;

    if (rq.type == OrderType::PostOnly && crosses(rq.side, limit)) return reject(rq, RejectReason::WouldCross);
    if (rq.type == OrderType::FOK && available(rq.side, limit, rq.qty, rq.owner) < rq.qty) {
      res.status = Status::Cancelled;
      return res;
    }

    Qty remaining = rq.qty;
    if (rq.side == Side::Buy) remaining = match<Side::Buy>(rq, limit, remaining);
    else remaining = match<Side::Sell>(rq, limit, remaining);
    res.filled = rq.qty - remaining;

    if (remaining == 0) {
      res.status = Status::Filled;
      return res;
    }
    if (rq.type == OrderType::Limit || rq.type == OrderType::PostOnly) {
      Order* o = pool_.acquire();
      if (!o) [[unlikely]] {
        res.status = res.filled ? Status::Cancelled : Status::Rejected;
        res.reason = RejectReason::PoolFull;
        return res;
      }
      o->id = rq.id;
      o->price = rq.price;
      o->qty = remaining;
      o->orig_qty = rq.qty;
      o->ts = rq.ts;
      o->owner = rq.owner;
      o->side = rq.side;
      link(o);
      ids_.insert(rq.id, o);
      listener_->on_rest(*o);
      res.status = Status::Resting;
      res.resting = remaining;
      return res;
    }
    res.status = Status::Cancelled;  // IOC / Market remainder
    return res;
  }

  bool cancel(OrderId id) {
    Order* o = ids_.find(id);
    if (!o) return false;
    listener_->on_cancel(*o, o->qty);
    remove(o);
    return true;
  }

  /// Reduce remaining quantity in place (keeps time priority). new_qty <= 0 cancels.
  bool reduce(OrderId id, Qty new_qty) {
    Order* o = ids_.find(id);
    if (!o || new_qty >= o->qty) return false;
    if (new_qty <= 0) return cancel(id);
    Level& lv = ladder(o->side)[idx(o->price)];
    listener_->on_cancel(*o, o->qty - new_qty);
    lv.total -= o->qty - new_qty;
    o->qty = new_qty;
    return true;
  }

  /// Cancel/replace: loses time priority (exchange semantics for price changes).
  SubmitResult replace(OrderId old_id, const OrderRequest& rq) {
    if (!cancel(old_id)) {
      SubmitResult r;
      r.reason = RejectReason::None;
      return r;
    }
    return submit(rq);
  }

  void clear() {
    while (has_bid()) remove(bids_[idx(best_bid_)].head);
    while (has_ask()) remove(asks_[idx(best_ask_)].head);
  }

 private:
  std::size_t idx(Price p) const noexcept { return static_cast<std::size_t>(p - cfg_.min_price); }
  Price px(std::size_t i) const noexcept { return cfg_.min_price + static_cast<Price>(i); }
  std::vector<Level>& ladder(Side s) noexcept { return s == Side::Buy ? bids_ : asks_; }
  const std::vector<Level>& ladder(Side s) const noexcept { return s == Side::Buy ? bids_ : asks_; }

  SubmitResult reject(const OrderRequest& rq, RejectReason why) {
    listener_->on_reject(rq, why);
    SubmitResult r;
    r.status = Status::Rejected;
    r.reason = why;
    return r;
  }

  bool crosses(Side s, Price limit) const noexcept {
    return s == Side::Buy ? (has_ask() && limit >= best_ask_) : (has_bid() && limit <= best_bid_);
  }

  // Liquidity executable against an incoming order (respecting STP skips).
  Qty available(Side s, Price limit, Qty want, std::uint32_t owner) const {
    Qty acc = 0;
    const Side opp = opposite(s);
    for_each_level_until(opp, [&](Price p, const Level& lv) {
      if (s == Side::Buy ? p > limit : p < limit) return false;
      if (cfg_.self_trade_prevention && owner != 0) {
        for (const Order* o = lv.head; o; o = o->next)
          if (o->owner != owner) acc += o->qty;
      } else {
        acc += lv.total;
      }
      return acc < want;
    });
    return acc;
  }

  template <class F>
  void for_each_level_until(Side s, F&& f) const {
    const HierBitset& bits = s == Side::Buy ? bid_bits_ : ask_bits_;
    Price p = s == Side::Buy ? best_bid_ : best_ask_;
    while (p != kInvalidPrice) {
      if (!f(p, ladder(s)[idx(p)])) return;
      std::size_t nx = s == Side::Buy ? (idx(p) == 0 ? HierBitset::npos : bits.prev_le(idx(p) - 1))
                                      : bits.next_ge(idx(p) + 1);
      p = nx == HierBitset::npos ? kInvalidPrice : px(nx);
    }
  }

  template <Side TakerSide>
  Qty match(const OrderRequest& rq, Price limit, Qty remaining) {
    constexpr Side MakerSide = TakerSide == Side::Buy ? Side::Sell : Side::Buy;
    std::vector<Level>& book = ladder(MakerSide);
    for (;;) {
      const Price best = TakerSide == Side::Buy ? best_ask_ : best_bid_;
      if (remaining == 0 || best == kInvalidPrice) break;
      if (TakerSide == Side::Buy ? best > limit : best < limit) break;
      Level& lv = book[idx(best)];
      Order* o = lv.head;
      while (o && remaining > 0) {
        Order* nxt = o->next;
        if (cfg_.self_trade_prevention && rq.owner != 0 && o->owner == rq.owner) [[unlikely]] {
          listener_->on_cancel(*o, o->qty);
          remove(o);  // may clear the level and move best
          o = nxt;
          continue;
        }
        const Qty f = std::min(remaining, o->qty);
        remaining -= f;
        o->qty -= f;
        lv.total -= f;
        listener_->on_trade(Trade{o->id, rq.id, o->owner, rq.owner, best, f, TakerSide, rq.ts, o->qty});
        if (o->qty == 0) remove(o);
        o = nxt;
      }
      // If remove() emptied the level, best_* already advanced; otherwise we
      // exhausted `remaining` and the loop terminates on the next check.
    }
    return remaining;
  }

  void link(Order* o) {
    std::vector<Level>& book = ladder(o->side);
    const std::size_t i = idx(o->price);
    Level& lv = book[i];
    o->prev = lv.tail;
    o->next = nullptr;
    if (lv.tail) lv.tail->next = o;
    else lv.head = o;
    lv.tail = o;
    lv.total += o->qty;
    if (lv.count++ == 0) {
      if (o->side == Side::Buy) {
        bid_bits_.set(i);
        if (best_bid_ == kInvalidPrice || o->price > best_bid_) best_bid_ = o->price;
      } else {
        ask_bits_.set(i);
        if (best_ask_ == kInvalidPrice || o->price < best_ask_) best_ask_ = o->price;
      }
    }
  }

  void remove(Order* o) {
    std::vector<Level>& book = ladder(o->side);
    const std::size_t i = idx(o->price);
    Level& lv = book[i];
    if (o->prev) o->prev->next = o->next;
    else lv.head = o->next;
    if (o->next) o->next->prev = o->prev;
    else lv.tail = o->prev;
    lv.total -= o->qty;
    if (--lv.count == 0) {
      lv.total = 0;
      if (o->side == Side::Buy) {
        bid_bits_.clear(i);
        if (o->price == best_bid_) {
          const std::size_t nx = i == 0 ? HierBitset::npos : bid_bits_.prev_le(i - 1);
          best_bid_ = nx == HierBitset::npos ? kInvalidPrice : px(nx);
        }
      } else {
        ask_bits_.clear(i);
        if (o->price == best_ask_) {
          const std::size_t nx = ask_bits_.next_ge(i + 1);
          best_ask_ = nx == HierBitset::npos ? kInvalidPrice : px(nx);
        }
      }
    }
    ids_.erase(o->id);
    pool_.release(o);
  }

  BookConfig cfg_;
  [[no_unique_address]] Listener local_{};  // used when no external listener is supplied
  Listener* listener_;
  ObjectPool<Order> pool_;
  FlatIdMap<Order> ids_;
  std::vector<Level> bids_, asks_;
  HierBitset bid_bits_, ask_bits_;
  Price best_bid_ = kInvalidPrice;
  Price best_ask_ = kInvalidPrice;
};

}  // namespace qm::lob
