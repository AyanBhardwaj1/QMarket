#pragma once
// Vectorised daily portfolio backtester.
//
// weights(t, i) is the target weight chosen at the close of day t and held
// over day t+1. Portfolio return on day t+1:
//     R_{t+1} = sum_i w_{t,i} r_{t+1,i} - c * sum_i |w_{t,i} - w_{t-1,i}|
// with c = cost_bps * 1e-4 charged on traded notional (fraction of capital).

#include <cstddef>

#include "qm/math/linalg.hpp"

namespace qm::statarb {

using math::Matrix;
using math::Vector;

struct BacktestResult {
  Vector returns;     // net portfolio returns, length T-1 (days 1..T-1)
  Vector gross_returns;
  Vector turnover;    // traded notional per rebalance
  Vector gross_exposure;
  double total_cost = 0;
  double avg_turnover = 0;
  double avg_gross = 0;
};

BacktestResult backtest_weights(const Matrix& asset_returns, const Matrix& weights, double cost_bps = 0.0);

}  // namespace qm::statarb
