#pragma once
// Event-driven, latency-aware backtester running strategies against the
// agent-based L3 simulator.
//
// Because strategy orders rest in the *same* L3 book as the simulated flow,
// queue position, partial fills, adverse selection and market impact are
// modelled exactly rather than approximated (no "fill if price touched"
// heuristics). Realism knobs:
//   * order-entry latency (strategy -> exchange)
//   * feed latency (exchange -> strategy) for market data and exec reports
//   * conflated L2 feed: the strategy sees the most recent snapshot whose
//     capture time is at least feed_latency old, plus the trade tape
//   * maker rebate / taker fee, local pre-trade risk limits
//   * strategy-visible state (position, open orders) only updates when the
//     corresponding report arrives, as in production
// Diagnostics: PnL path, inventory path, fill markouts at multiple horizons
// (adverse-selection curve), spread capture, order-to-trade ratio.

#include <deque>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "qm/lob/snapshot.hpp"
#include "qm/sim/market_simulator.hpp"

namespace qm::backtest {

using lob::DepthSnapshot;

inline constexpr std::uint32_t kStrategyOwner = 1;

struct TradePrint {
  double t;
  OrderId taker_id;
  Side taker_side;
  Price price;
  Qty qty;
};

enum class ExecType : std::uint8_t { New, Fill, Cancelled, Rejected, CancelRejected };

struct ExecReport {
  ExecType type;
  OrderId id;
  Side side;
  Price price;     // order price, or fill price for Fill
  Qty qty;         // fill quantity (Fill) / cancelled quantity (Cancelled)
  Qty leaves;      // remaining open quantity after this report
  bool maker;      // Fill only
  double exch_time;
};

struct LocalOrder {
  enum class State : std::uint8_t { PendingNew, Live, PendingCancel };
  OrderId id;
  Side side;
  Price price;
  Qty qty;
  Qty leaves;
  lob::OrderType type;
  State state;
};

struct BacktestConfig {
  double warmup = 60.0;            // seconds of background flow before the strategy starts
  double duration = 3600.0;        // seconds of trading after warmup
  double order_latency = 250e-6;   // strategy -> matching engine
  double feed_latency = 150e-6;    // matching engine -> strategy
  double timer_interval = 1.0;
  double sample_interval = 1.0;    // PnL / inventory sampling
  double maker_rebate = 0.20;      // ticks per lot received for passive fills
  double taker_fee = 0.30;         // ticks per lot paid for aggressive fills
  double lot_size = 100.0;         // shares per lot (for currency PnL)
  Qty max_position = 200;          // local risk limit (lots)
  std::vector<double> markout_horizons = {0.1, 1.0, 5.0, 30.0};
};

class Backtester;

/// The strategy's handle onto the venue. All state is as *known* by the
/// strategy (i.e. delayed by feed latency).
class Context {
 public:
  double now() const noexcept;
  /// Returns the new order id, or 0 if blocked by the local risk check.
  OrderId send(Side side, Price price, Qty qty, lob::OrderType type = lob::OrderType::PostOnly);
  OrderId send_market(Side side, Qty qty) { return send(side, 0, qty, lob::OrderType::Market); }
  bool cancel(OrderId id);
  void cancel_all();
  Qty position() const noexcept { return position_; }
  double cash_ticks() const noexcept { return cash_; }
  const std::unordered_map<OrderId, LocalOrder>& orders() const noexcept { return orders_; }
  /// Open quantity on a side including pending-new orders (exposure).
  Qty open_qty(Side s) const;
  double tick_size() const noexcept;

 private:
  friend class Backtester;
  explicit Context(Backtester* bt) : bt_(bt) {}
  void apply(const ExecReport& r);
  Backtester* bt_;
  Qty position_ = 0;
  double cash_ = 0.0;
  std::unordered_map<OrderId, LocalOrder> orders_;
};

class Strategy {
 public:
  virtual ~Strategy() = default;
  virtual std::string name() const = 0;
  virtual void on_start(Context&) {}
  virtual void on_market_data(const DepthSnapshot& book, const std::vector<TradePrint>& prints, Context& ctx) = 0;
  virtual void on_exec(const ExecReport&, Context&) {}
  virtual void on_timer(Context&) {}
};

struct FillRecord {
  double t;
  Side side;
  Price price;
  Qty qty;
  bool maker;
  double mid;  // true mid just before the fill
};

struct BacktestResult {
  std::string strategy;
  std::vector<double> times, pnl, inventory, mid;  // sampled every sample_interval
  std::vector<FillRecord> fills;
  double final_pnl = 0.0;        // currency
  double pnl_per_hour = 0.0;
  double sharpe = 0.0;           // annualised from 1-minute PnL increments (252 x 6.5h)
  double max_drawdown = 0.0;     // currency
  double fees = 0.0;             // currency, net (negative = rebates earned)
  std::size_t n_fills = 0, n_maker = 0, n_taker = 0;
  Qty volume = 0;
  double mean_abs_inventory = 0.0;
  Qty max_abs_inventory = 0;
  double spread_capture = 0.0;   // avg ticks earned vs mid at fill, per lot
  std::vector<double> markouts;  // avg ticks per lot at each horizon (positive = favourable)
  std::size_t orders_sent = 0, cancels_sent = 0;
  double order_to_trade = 0.0;
  std::uint64_t md_updates = 0;
};

class Backtester : private sim::BookObserver {
 public:
  Backtester(sim::MarketSimulator& sim, BacktestConfig cfg);
  BacktestResult run(Strategy& strategy);

 private:
  friend class Context;
  struct Action {
    double arrival;
    bool is_cancel;
    OrderId id;
    Side side;
    Price price;
    Qty qty;
    lob::OrderType type;
  };
  struct Pending {
    double deliver;
    ExecReport report;
  };

  // BookObserver
  void on_trade(const lob::Trade& t) override;
  void on_cancel(const lob::Order& o, Qty cancelled) override;

  void process_action(const Action& a);
  void capture_if_changed();
  void deliver_market_data();
  void enqueue(const ExecReport& r);
  void sample();
  BacktestResult finalize(const std::string& name);

  sim::MarketSimulator& sim_;
  BacktestConfig cfg_;
  Context ctx_;
  Strategy* strategy_ = nullptr;
  double now_ = 0.0;
  OrderId next_id_ = OrderId{1} << 62;

  std::deque<Action> actions_;
  std::deque<Pending> execs_;
  std::deque<DepthSnapshot> snaps_;
  std::deque<TradePrint> tape_;
  std::vector<TradePrint> prints_buf_;
  DepthSnapshot last_capture_{};
  bool in_submit_ = false;
  Qty taker_filled_so_far_ = 0;
  std::vector<ExecReport> submit_buf_;

  // truth accounting (ticks x lots)
  Qty pos_ = 0;
  double cash_ = 0.0, fees_ = 0.0;
  std::vector<FillRecord> fills_;
  std::vector<std::pair<double, double>> mid_path_;
  std::vector<double> times_, pnl_, inv_, mids_;
  std::size_t orders_sent_ = 0, cancels_sent_ = 0;
  std::uint64_t md_updates_ = 0;
};

}  // namespace qm::backtest
