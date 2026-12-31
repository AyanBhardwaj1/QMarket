#pragma once
// Value-at-Risk and Expected Shortfall, with regulatory-style backtests.
//
// Convention: VaR and ES are reported as POSITIVE loss fractions at
// confidence level `alpha` (e.g. 0.99 => 1% left tail of returns).
//
//  * Historical simulation
//  * Parametric Gaussian
//  * Cornish-Fisher modified VaR (Zangari 1996; Favre & Galeano 2002)
//  * Filtered historical simulation with GARCH(1,1) (Barone-Adesi et al. 1999)
//  * Monte Carlo for a linear portfolio (Gaussian or multivariate Student-t)
//  * Kupiec (1995) proportion-of-failures and Christoffersen (1998)
//    independence / conditional-coverage likelihood-ratio tests

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "qm/math/linalg.hpp"
#include "qm/stats/garch.hpp"

namespace qm::risk {

using math::Matrix;
using math::Vector;

struct RiskEstimate {
  double var = 0;
  double es = 0;
};

RiskEstimate historical_var(const Vector& returns, double alpha = 0.99);
RiskEstimate gaussian_var(const Vector& returns, double alpha = 0.99);
RiskEstimate cornish_fisher_var(const Vector& returns, double alpha = 0.99);
RiskEstimate filtered_historical_var(const Vector& returns, double alpha = 0.99, bool gjr = false);
/// Filtered historical simulation from an existing GARCH or GJR fit: the next-day
/// volatility forecast times the empirical quantile of the standardised residuals.
RiskEstimate filtered_historical_var(const stats::GarchFit& fit, double alpha = 0.99);

struct MonteCarloSpec {
  std::size_t n_sims = 100000;
  double dof = 0.0;  // 0 => Gaussian; > 2 => multivariate Student-t with this dof
  std::uint64_t seed = 2024;
};
/// One-period VaR/ES of a linear portfolio with weights w, mean mu, covariance cov.
RiskEstimate monte_carlo_var(const Vector& w, const Vector& mu, const Matrix& cov, double alpha = 0.99,
                             const MonteCarloSpec& spec = {});

struct CoverageTest {
  std::size_t n = 0;
  std::size_t exceptions = 0;
  double expected_rate = 0;
  double observed_rate = 0;
  double lr_pof = 0, p_pof = 1;  // Kupiec unconditional coverage, chi2(1)
  double lr_ind = 0, p_ind = 1;  // Christoffersen independence, chi2(1)
  double lr_cc = 0, p_cc = 1;    // conditional coverage, chi2(2)
};
/// Exceptions are days where loss > VaR (i.e. return < -var).
CoverageTest var_backtest(const Vector& returns, const Vector& var_forecasts, double alpha);

using VarModel = std::function<RiskEstimate(const Vector& window, double alpha)>;
struct RollingBacktest {
  Vector var;      // forecast for day t made from (t-window, t-1]
  Vector es;
  Vector realised;
  CoverageTest test;
};
/// Rolling one-day-ahead out-of-sample VaR backtest; `refit_every` > 1
/// reuses the last forecast between refits (for expensive models).
RollingBacktest rolling_var_backtest(const Vector& returns, std::size_t window, double alpha,
                                     const VarModel& model, std::size_t refit_every = 1);

/// Rolling filtered-historical-simulation backtest: GARCH parameters are
/// re-estimated every `refit_every` days, while the conditional volatility
/// and standardised-residual distribution are updated every day.
RollingBacktest rolling_fhs_backtest(const Vector& returns, std::size_t window, double alpha,
                                     std::size_t refit_every = 20, bool gjr = false);

}  // namespace qm::risk
