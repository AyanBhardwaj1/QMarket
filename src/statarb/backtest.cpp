#include "qm/statarb/backtest.hpp"

#include <cmath>
#include <stdexcept>

namespace qm::statarb {

BacktestResult backtest_weights(const Matrix& R, const Matrix& W, double cost_bps) {
  if (R.rows() != W.rows() || R.cols() != W.cols()) throw std::invalid_argument("backtest_weights: shape mismatch");
  const std::size_t T = R.rows(), N = R.cols();
  const double c = cost_bps * 1e-4;
  BacktestResult b;
  if (T < 2) return b;
  b.returns.resize(T - 1);
  b.gross_returns.resize(T - 1);
  b.turnover.resize(T - 1);
  b.gross_exposure.resize(T - 1);
  for (std::size_t t = 0; t + 1 < T; ++t) {
    double pnl = 0.0, to = 0.0, gross = 0.0;
    for (std::size_t i = 0; i < N; ++i) {
      const double w = W(t, i);
      const double wprev = t > 0 ? W(t - 1, i) : 0.0;
      pnl += w * R(t + 1, i);
      to += std::fabs(w - wprev);
      gross += std::fabs(w);
    }
    b.gross_returns[t] = pnl;
    b.turnover[t] = to;
    b.gross_exposure[t] = gross;
    b.returns[t] = pnl - c * to;
    b.total_cost += c * to;
    b.avg_turnover += to;
    b.avg_gross += gross;
  }
  b.avg_turnover /= static_cast<double>(T - 1);
  b.avg_gross /= static_cast<double>(T - 1);
  return b;
}

}  // namespace qm::statarb
