#pragma once
// The Arena's market-making opponent: a GLFT quoter around a short-horizon
// forecast, calibrated offline per scenario and online within the session.
//
// Logic (ticks, lots and seconds throughout):
//
//  * Fair value. f = mid + clip(alpha, +-alpha_cap), where alpha is the linear
//    forecast of the 5-second mid change from three features
//    (signals::AlphaFeatures): the Stoikov micro-price adjustment g*(I, S),
//    the exponentially decayed signed aggressor volume, and the top-5 depth
//    imbalance. The micro-price chain and the regression are fitted once per
//    market configuration on a separate calibration session and shared by
//    every bot quoting that configuration (calibrate_bot_model).
//  * Quotes. Gueant-Lehalle-Fernandez-Tapia closed form around f:
//      bid = floor(f - delta_b(q)), ask = ceil(f + delta_a(q)),
//    q = position / quote size, so the inventory term c2 skews both quotes
//    away from the position. Quotes never cross the current touch.
//  * Online calibration. sigma is an EWMA of the 1-second mid variance; the
//    fill intensity Lambda(delta) = A exp(-k delta) is re-fitted every
//    recalib_interval from the depth reached by every aggressive order seen
//    in the session, starting from the calibration-session estimates.
//  * Execution. At most one post-only order per side, re-quoted only when the
//    target price moves; decisions every decision_interval; orders travel
//    with the same latency as the player's (the engine applies it). Past
//    max_inventory lots it quotes only the side that reduces the position.
//
// Why a forecast and not the mid: informed traders arbitrage a hidden
// fundamental, so a maker quoting symmetrically around the mid is adversely
// selected and loses steadily (README section 2.1). Leaning on the forecast
// does not remove adverse selection, it reduces it below what the spread and
// the maker rebate pay: on normal, 5-second markouts are -0.45 +- 0.04 ticks
// per lot against 0.73 ticks of spread capture plus the 0.2-tick rebate
// earned per lot. The same quoter centred on the mid (alpha_cap = 0) loses
// -170 +- 36 per 300-second session on the seeds below (2/24 positive).
//
// Strength. The defaults (2-lot quotes, forecast capped at 0.5 ticks,
// decisions at 2 Hz, 50 ms order latency) keep the bot modestly profitable
// rather than dominant: larger quotes or a wider forecast cap earned about
// three times as much in the tuning runs. Bot P&L (currency) per 300-second
// session, mean +- standard error over 24 seeds (seeds 1000-1023, no
// player), and its markouts in ticks per lot:
//                pnl          positive  fills  markout 1 s / 5 s / 30 s
//   normal    +116 +- 25    20/24     ~158   -0.37 / -0.45 / -0.50
//   calm      +205 +- 32    24/24      ~87   -0.06 / +0.08 / +0.48
//   volatile  +292 +- 26    24/24     ~339   -1.00 / -1.22 / -1.20
//   news       +76 +- 29    16/24     ~163   -0.53 / -0.74 / -0.73
// and +1,457 +- 210 per hour on normal (6 one-hour sessions, all positive).

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "qm/core/types.hpp"
#include "qm/lob/snapshot.hpp"
#include "qm/signals/alpha.hpp"
#include "qm/signals/microprice.hpp"
#include "qm/sim/market_simulator.hpp"
#include "qm/strategy/market_making.hpp"

namespace qm::app {

/// Parameters estimated on a calibration session.
struct ArenaBotModel {
  std::shared_ptr<const signals::MicropriceModel> micro;  // null if the fit failed
  std::shared_ptr<const signals::LinearAlpha> alpha;      // null if the fit failed
  double A = 1.0;      // fill intensity at the mid, 1/s
  double k = 1.0;      // intensity decay, 1/tick
  double sigma = 1.0;  // mid volatility, ticks / sqrt(s)
  double alpha_r2 = 0.0;
};

/// Runs `seconds` of the simulator with `cfg` (its seed included), samples the
/// book every 0.25 s and fits the micro-price chain, the 5-second linear alpha
/// and Lambda(delta). Deterministic in cfg.
ArenaBotModel calibrate_bot_model(const sim::MarketSimConfig& cfg, double seconds);

struct ArenaBotParams {
  double gamma = 0.1;              // GLFT risk aversion
  Qty size = 2;                    // lots per quote
  Qty max_inventory = 30;          // lots
  double alpha_cap = 0.5;          // |f - mid| cap, ticks
  double decision_interval = 0.5;  // seconds between quote decisions
  double recalib_interval = 60.0;  // seconds between (A, k) re-fits
  Price requote_tolerance = 0;     // keep a working order this close to target
};

class ArenaBot {
 public:
  struct Command {
    bool cancel = false;
    OrderId id = kInvalidOrder;
    Side side = Side::Buy;
    Price price = 0;
    Qty qty = 0;
  };
  struct WorkingOrder {
    OrderId id;
    Side side;
    Price price;
    Qty leaves;
    bool live;         // accepted by the book
    bool cancel_sent;  // a cancel is in flight
  };

  ArenaBot(std::shared_ptr<const ArenaBotModel> model, ArenaBotParams params, OrderId first_id);

  // Market observations, delivered as they happen.
  void on_trade(Side taker_side, Qty qty, double t);
  /// One aggressive order reached `depth` ticks beyond the pre-trade mid.
  void on_aggressor(double depth);

  // Reports for the bot's own orders.
  void on_accepted(OrderId id);
  /// leaves < 0: unknown, derived from the working order.
  void on_fill(OrderId id, Side side, Qty qty, Qty leaves);
  /// Cancelled or rejected: the order is gone.
  void on_done(OrderId id);

  /// Quote decision at time t with the current book; appends commands.
  void decide(const lob::DepthSnapshot& book, double t, std::vector<Command>& out);

  Qty position() const noexcept { return position_; }
  std::optional<Price> working_bid() const noexcept { return working(Side::Buy); }
  std::optional<Price> working_ask() const noexcept { return working(Side::Sell); }
  const std::vector<WorkingOrder>& orders() const noexcept { return orders_; }
  double fair() const noexcept { return fair_; }
  double A() const noexcept { return A_; }
  double k() const noexcept { return k_; }
  double sigma() const noexcept;
  const ArenaBotParams& params() const noexcept { return p_; }

 private:
  std::optional<Price> working(Side s) const noexcept;
  void manage(Side s, bool on, Price px, std::vector<Command>& out);
  WorkingOrder* find(OrderId id) noexcept;

  std::shared_ptr<const ArenaBotModel> model_;
  ArenaBotParams p_;
  OrderId next_id_;
  std::vector<WorkingOrder> orders_;  // at most a handful
  Qty position_ = 0;
  signals::AlphaFeatures features_;
  strategy::FillIntensityEstimator intensity_;
  strategy::EwmaVolatility vol_{120.0};
  double A_, k_;
  double fair_ = 0.0;
  double last_t_ = 0.0, last_vol_t_ = 0.0, last_calib_ = 0.0;
  bool started_ = false;
};

}  // namespace qm::app
