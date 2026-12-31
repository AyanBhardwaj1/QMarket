#pragma once
// Statistical-arbitrage strategies.
//
//  * Kalman-filter pairs trading: dynamic hedge ratio y = a_t + b_t x, trade
//    the one-step-ahead forecast error standardised by its predicted variance.
//  * Avellaneda & Lee (2010) "Statistical arbitrage in the US equities market":
//    PCA eigenportfolio factors, OU model of cumulative residuals, s-score
//    bands with factor-hedged positions.

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"
#include "qm/stats/kalman.hpp"
#include "qm/statarb/backtest.hpp"

namespace qm::statarb {

using math::Matrix;
using math::Vector;

enum class PairsSignal {
  LatentSpread,  // trade the filtered AR(1) spread state (default)
  Innovation,    // trade one-step-ahead forecast errors of y = a_t + b_t x (Chan 2013)
};

struct PairsConfig {
  PairsSignal signal = PairsSignal::LatentSpread;
  std::size_t calibration = 500;  // initial MLE window / burn-in (no trading, no look-ahead)
  std::size_t recalibrate_every = 63;   // walk-forward re-estimation period (LatentSpread); 0 = never
  std::size_t calibration_window = 750; // rolling window length used when re-estimating
  // Innovation-mode noise variances; values <= 0 are estimated by Kalman MLE.
  double beta_noise = -1.0;
  double obs_var = -1.0;
  double alpha_noise = 0.0;  // 0 keeps the intercept static
  // Filter log prices instead of prices. The hedge ratio is then an
  // elasticity, and the position holds 1$ of y against beta $ of x; with
  // prices it holds 1 share of y against beta shares of x. Pairs whose
  // relationship is multiplicative (most equity pairs) need log prices: in
  // price units their true hedge ratio drifts with the price level, and a
  // random-walk beta then absorbs the spread.
  bool log_prices = false;
  double entry_z = 1.0;
  double exit_z = 0.25;
  double stop_z = 6.0;       // hard stop when |z| explodes (relationship break)
  double cost_bps = 2.0;
};

struct PairsResult {
  Vector alpha, beta, zscore;  // filtered coefficients and trading signal per day
  Vector position;  // +1 long spread, -1 short spread, 0 flat (decided at close t)
  Matrix weights;   // T x 2 dollar weights in (y, x)
  BacktestResult backtest;
  std::size_t n_trades = 0;
  stats::SpreadModelParams spread_model;  // LatentSpread mode (latest calibration)
  std::size_t n_recalibrations = 0;
  stats::HedgeNoiseFit noise_fit;         // Innovation mode
};

PairsResult run_kalman_pairs(const Vector& y, const Vector& x, const PairsConfig& cfg = {});

struct AvellanedaLeeConfig {
  std::size_t pca_window = 252;
  std::size_t reg_window = 60;
  std::size_t n_factors = 3;
  std::size_t recompute_every = 5;  // re-estimate eigenportfolios every k days
  double s_open = 1.25;
  double s_close_long = 0.50;   // close long when s > -s_close_long
  double s_close_short = 0.75;  // close short when s < +s_close_short
  double kappa_min = 252.0 / 30.0;  // require half-life well below the window
  double leverage = 1.0;        // gross exposure target
  double cost_bps = 2.0;
};

struct AvellanedaLeeResult {
  Matrix weights;    // T x N
  Matrix sscore;     // T x N (NaN when not estimable)
  BacktestResult backtest;
  std::size_t n_trades = 0;
  double avg_active = 0;          // average number of open positions
  double avg_explained_var = 0;   // share of variance captured by the PCA factors
  double median_half_life = 0;    // days, among valid OU fits
};

AvellanedaLeeResult run_avellaneda_lee(const Matrix& returns, const AvellanedaLeeConfig& cfg = {});

}  // namespace qm::statarb
