#pragma once
// Agent-based limit order book simulator.
//
// Background order flow (all owner 0) is the superposition of:
//  1. Liquidity flow: a 4-dimensional Hawkes process over {market buy, market
//     sell, limit buy, limit sell} capturing order-flow clustering, herding and
//     book resilience (market orders excite opposite-side replenishment), in
//     the spirit of Bacry, Mastromatteo & Muzy (2015) and Large (2007).
//  2. Placement: limit prices are drawn from a heavy-tailed (Pareto) distance
//     to the same-side best with a probability of improving inside the
//     spread, following the empirical power law of Bouchaud, Mezard & Potters
//     (2002) / Zovko & Farmer (2002).
//  3. Cancellations: each resting order dies at rate delta (Smith, Farmer,
//     Gillemot & Krishnamurthy 2003), implemented exactly by thinning over a
//     lazily-pruned id list.
//  4. Informed flow: a latent efficient price F_t (Brownian, ticks) is
//     arbitraged by informed traders whose intensity grows with |F - mid|;
//     they send IOC limits capped at F. This injects genuine adverse
//     selection, so microstructure signals carry real predictive content.
//  5. News (optional): compound-Poisson jumps in F at rate jump_rate, of
//     uniform size in [jump_min, jump_max] ticks and random sign, drawn from
//     a dedicated random stream. The book learns about a jump only through
//     the informed flow it triggers. With jump_rate = 0 (the default) no
//     jump clock exists and the event stream is unchanged.
//
// The simulator is a pure event source: a backtester interleaves its own
// latency-delayed strategy orders with step() calls on the same book.

#include <cstdint>
#include <limits>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/lob/order_book.hpp"
#include "qm/sim/hawkes.hpp"

namespace qm::sim {

enum class FlowEvent : std::uint8_t { MarketBuy, MarketSell, LimitBuy, LimitSell, Cancel, Informed, None, Jump };

struct MarketSimConfig {
  Price initial_mid = 10000;        // ticks
  double tick_size = 0.01;          // currency per tick
  std::size_t num_ticks = 1 << 15;  // price band centred on initial_mid
  std::size_t max_orders = 1 << 17;
  HawkesParams flow = default_flow();

  double cancel_rate = 0.04;        // per resting order per second
  double inside_prob = 0.25;        // P(improve quote | spread > 1 tick)
  double depth_tail = 0.8;          // Pareto tail index of placement depth
  double depth_scale = 1.5;         // ticks
  int max_depth = 30;               // ticks behind the best

  double limit_size_mean = 4.0;     // lognormal order sizes (lots)
  double limit_size_sigma = 0.7;
  double market_size_mean = 3.0;
  double market_size_sigma = 0.8;

  double fundamental_vol = 1.2;     // efficient price vol, ticks / sqrt(second)
  double informed_intensity = 3.0;  // orders / sec per tick of mispricing beyond threshold
  double informed_threshold = 0.5;  // ticks
  double informed_size_mean = 4.0;

  double jump_rate = 0.0;           // fundamental jumps / second (0 = none)
  double jump_min = 3.0;            // jump size range, ticks (sign is random)
  double jump_max = 8.0;

  int initial_levels = 15;
  Qty initial_level_qty = 12;
  std::uint64_t seed = 1;

  /// Default 4-d Hawkes: dims {MB, MS, LB, LS}, shared decay 3/s.
  static HawkesParams default_flow();
};

/// Observer for every trade / cancel on the simulated book (e.g. a backtester).
class BookObserver {
 public:
  virtual ~BookObserver() = default;
  virtual void on_trade(const lob::Trade& t) = 0;
  virtual void on_cancel(const lob::Order& o, Qty cancelled) = 0;
};

class MarketSimulator;

struct SimBookHook {
  MarketSimulator* sim = nullptr;
  void on_trade(const lob::Trade& t);
  void on_rest(const lob::Order&) noexcept {}
  void on_cancel(const lob::Order& o, Qty q);
  void on_reject(const lob::OrderRequest&, lob::RejectReason) noexcept {}
};

class MarketSimulator {
 public:
  using Book = lob::OrderBook<SimBookHook>;

  explicit MarketSimulator(const MarketSimConfig& cfg = {});
  MarketSimulator(const MarketSimulator&) = delete;
  MarketSimulator& operator=(const MarketSimulator&) = delete;

  /// Time of the next background event.
  double peek_next_time();
  /// Process the next background event; returns its type.
  FlowEvent step();
  /// Process all background events up to and including time t.
  void advance_to(double t);
  /// Notify that an external agent touched the book at time t (re-arms the
  /// state-dependent exponential clocks; exact by memorylessness).
  void on_external_event(double t);

  double now() const noexcept { return now_; }
  Timestamp now_ns() const noexcept { return static_cast<Timestamp>(now_ * 1e9); }
  double fundamental() const noexcept { return fundamental_; }
  /// Signed size of the most recent fundamental jump (0 before the first).
  double last_jump() const noexcept { return last_jump_; }
  const MarketSimConfig& config() const noexcept { return cfg_; }
  Book& book() noexcept { return book_; }
  const Book& book() const noexcept { return book_; }

  void set_observer(BookObserver* obs) noexcept { observer_ = obs; }
  OrderId next_background_id() const noexcept { return next_id_; }

  struct Counters {
    std::uint64_t events[8] = {};  // indexed by FlowEvent
    std::uint64_t trades = 0;
    Qty volume = 0;
  };
  const Counters& counters() const noexcept { return counters_; }

 private:
  friend struct SimBookHook;
  void handle_trade(const lob::Trade& t);
  void handle_cancel(const lob::Order& o, Qty q);
  void rearm(double t);
  void evolve_fundamental(double t);
  Qty draw_size(double mean, double sigma);
  Price draw_limit_price(Side s);
  void place_limit(Side s, Price p, Qty q);

  MarketSimConfig cfg_;
  SimBookHook hook_;
  Book book_;
  HawkesProcess hawkes_;
  Rng rng_;
  Rng jump_rng_;  // separate stream: enabling jumps leaves rng_ draws in place
  BookObserver* observer_ = nullptr;
  std::vector<OrderId> live_;  // background resting ids (may contain dead ids)
  OrderId next_id_ = 1;
  double now_ = 0.0;
  double fundamental_ = 0.0;
  double fundamental_t_ = 0.0;
  double next_cancel_ = std::numeric_limits<double>::infinity();
  double next_informed_ = std::numeric_limits<double>::infinity();
  double next_jump_ = std::numeric_limits<double>::infinity();
  double last_jump_ = 0.0;
  Counters counters_;
};

}  // namespace qm::sim
