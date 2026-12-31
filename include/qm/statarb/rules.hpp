#pragma once
// Systematic trading rules on daily closes, as target-weight matrices for the
// vectorised backtester (qm/statarb/backtest.hpp).
//
// Every rule takes a T x n matrix of prices (row t = the close of day t) and
// returns a T x n matrix of weights. Row t is the position decided at the
// close of day t from prices up to and including row t only, so changing a
// later price never changes it; backtest_weights then earns it the returns
// of day t + 1 and charges costs on every change of weight. Rows before a
// rule has the history it needs (its warm-up, `warmup()`) are zero: the rule
// holds cash. Weights are fractions of capital; a negative weight is a short.
//
//  * Time-series momentum (Moskowitz, Ooi & Pedersen 2012, "Time series
//    momentum", Journal of Financial Economics 104(2)). Each asset is held
//    long when its return over the last `lookback` days is positive and short
//    when it is negative, scaled to `vol_target` annualised volatility by its
//    ex-ante volatility (an EWMA of squared daily returns with a centre of
//    mass of 60 days, as in the paper), with the absolute position capped at
//    `leverage_cap`. The portfolio is the equal-weight average over the
//    assets, so its gross exposure is at most `leverage_cap`.
//  * Moving-average crossover (Brock, Lakonishok & LeBaron 1992, "Simple
//    technical trading rules and the stochastic properties of stock returns",
//    Journal of Finance 47(5)). Each asset gets 1/n of capital while its
//    `fast`-day simple moving average of prices is above its `slow`-day one,
//    and is in cash otherwise. fast = 1 compares the price itself with the
//    slow average, the variable-length rules of the paper.
//  * Cross-sectional momentum (Jegadeesh & Titman 1993, "Returns to buying
//    winners and selling losers", Journal of Finance 48(1)). Every
//    `rebalance` days the assets are ranked by their return over `formation`
//    days ending `skip` days ago; the top k = round(top_fraction n) (at least
//    one) are held in equal amounts. Long-short also sells the bottom k
//    short, with half of capital in each leg (gross exposure 1, net 0). One
//    portfolio is held at a time rather than the paper's overlapping cohorts.
//  * Short-term reversal (Lehmann 1990, "Fads, martingales, and market
//    efficiency", Quarterly Journal of Economics 105(1); Lo & MacKinlay 1990,
//    "When are contrarian profits due to stock market overreaction?", Review
//    of Financial Studies 3(2)). Every `rebalance` days the k assets with the
//    lowest return over the last `formation` days are bought and the k with
//    the highest sold short, half of capital in each leg: the quantile version
//    of their contrarian portfolios.
//  * Volatility targeting (Moreira & Muir 2017, "Volatility-managed
//    portfolios", Journal of Finance 72(4)). A fixed base portfolio w0 is
//    scaled by c_t = min(leverage_cap, vol_target / sigma_t), sigma_t the
//    annualised EWMA volatility (half-life `halflife` days) of the base
//    portfolio's daily returns up to day t. Moreira and Muir scale by inverse
//    variance; scaling by inverse volatility instead aims at a constant
//    volatility, which is how the rule is used in practice.
//
// Ties in the cross-sectional rankings are broken by column order, so the
// rules are deterministic.

#include <cstddef>

#include "qm/math/linalg.hpp"

namespace qm::statarb {

using math::Matrix;
using math::Vector;

/// Fewest daily returns an EWMA volatility estimate is used with.
inline constexpr std::size_t kMinVolObs = 20;

/// Simple returns aligned for backtest_weights: row 0 is zero and row t is
/// P(t) / P(t - 1) - 1. Throws std::invalid_argument unless every price is
/// positive and finite.
Matrix price_returns(const Matrix& prices);

/// Exponentially weighted volatility per period (RiskMetrics 1996, not
/// demeaned): out[t]^2 = sum_{s <= t} decay^(t - s) r_s^2 / sum_{s <= t}
/// decay^(t - s), so out[t] uses returns[0..t] only and needs no starting
/// value. NaN while fewer than `min_obs` returns have been seen.
Vector ewma_volatility(const Vector& returns, double decay, std::size_t min_obs = kMinVolObs);

/// EWMA decay with the given half-life in periods, 0.5^(1 / halflife).
double decay_from_halflife(double halflife);

struct TsMomentumConfig {
  std::size_t lookback = 252;      // days of past return that set the direction
  double vol_target = 0.40;        // annualised volatility each asset is scaled to
  double leverage_cap = 2.0;       // largest absolute position per asset
  double vol_com = 60.0;           // centre of mass, in days, of the EWMA volatility
  double periods_per_year = 252.0;
  std::size_t warmup() const;      // max(lookback, kMinVolObs)
};
Matrix ts_momentum_weights(const Matrix& prices, const TsMomentumConfig& cfg);

struct MaCrossoverConfig {
  std::size_t fast = 50;           // days in the fast average; 1 is the price itself
  std::size_t slow = 200;          // days in the slow average, more than fast
  std::size_t warmup() const { return slow - 1; }
};
Matrix ma_crossover_weights(const Matrix& prices, const MaCrossoverConfig& cfg);

struct XsMomentumConfig {
  std::size_t formation = 252;     // days of return the ranking uses
  std::size_t skip = 21;           // most recent days left out of that return
  double top_fraction = 0.3;       // share of assets in each leg
  bool long_short = false;         // also sell the losers short
  std::size_t rebalance = 21;      // days between rebalances
  std::size_t warmup() const { return formation + skip; }
};
Matrix xs_momentum_weights(const Matrix& prices, const XsMomentumConfig& cfg);

struct ReversalConfig {
  std::size_t formation = 5;       // days of return the ranking uses
  double top_fraction = 0.2;       // share of assets in each leg
  std::size_t rebalance = 5;       // days between rebalances
  std::size_t warmup() const { return formation; }
};
Matrix reversal_weights(const Matrix& prices, const ReversalConfig& cfg);

struct VolTargetConfig {
  double halflife = 21.0;          // days, EWMA volatility of the base portfolio
  double vol_target = 0.10;        // annualised
  double leverage_cap = 2.0;       // largest multiple of the base weights
  double periods_per_year = 252.0;
  std::size_t warmup() const;      // max(kMinVolObs, ceil(halflife))
};
/// `base` holds the base weight of each column of `prices`.
Matrix vol_target_weights(const Matrix& prices, const Vector& base, const VolTargetConfig& cfg);

/// Number of assets in each leg of a cross-sectional rule: round(fraction n),
/// at least 1 and at most n (n / 2 for long-short).
std::size_t leg_size(std::size_t n, double fraction, bool long_short);

}  // namespace qm::statarb
