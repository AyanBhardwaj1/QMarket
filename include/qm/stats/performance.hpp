#pragma once
// Strategy performance analytics with multiple-testing-aware Sharpe inference.
//
//  * Sharpe, Sortino, Calmar, CAGR, maximum drawdown and its duration
//  * Probabilistic Sharpe Ratio (Bailey & López de Prado 2012)
//  * Deflated Sharpe Ratio (Bailey & López de Prado 2014)
//  * Minimum Track Record Length (Bailey & López de Prado 2012)
//  * Stationary bootstrap confidence intervals (Politis & Romano 1994)

#include <cstddef>
#include <functional>
#include <vector>

#include "qm/core/rng.hpp"

namespace qm::stats {

using Series = std::vector<double>;

struct Drawdown {
  double max_drawdown = 0;     // as a positive fraction of peak equity
  std::size_t peak = 0;        // index of the peak preceding the max drawdown
  std::size_t trough = 0;      // index of the trough
  std::size_t max_duration = 0;  // longest stretch (periods) spent below a prior peak
};

/// Annualised Sharpe ratio of periodic returns (excess of rf per period).
double sharpe_ratio(const Series& r, double periods_per_year = 252.0, double rf = 0.0);
/// Annualised Sortino ratio with downside deviation relative to `target`.
double sortino_ratio(const Series& r, double periods_per_year = 252.0, double target = 0.0);
/// Compound annual growth rate of the equity curve prod(1 + r).
double cagr(const Series& r, double periods_per_year = 252.0);
/// Drawdown statistics of the compounded equity curve.
Drawdown max_drawdown(const Series& r);
double calmar_ratio(const Series& r, double periods_per_year = 252.0);

/// PSR: P[true SR > sr_benchmark] given the observed non-annualised Sharpe,
/// sample size, skewness and (non-excess) kurtosis of the returns.
double probabilistic_sharpe(double sr, double sr_benchmark, std::size_t n, double skew, double kurtosis);
/// PSR computed directly from a return series (non-annualised benchmark).
double probabilistic_sharpe(const Series& r, double sr_benchmark = 0.0);

/// Expected maximum Sharpe among `n_trials` independent unskilled strategies
/// whose Sharpe estimates have variance `var_sr` (False Strategy Theorem).
double expected_max_sharpe(std::size_t n_trials, double var_sr);

/// DSR: PSR evaluated against the expected-max benchmark of `n_trials`.
/// If var_sr <= 0 the asymptotic variance of the SR estimator is used.
double deflated_sharpe(const Series& r, std::size_t n_trials, double var_sr = -1.0);

/// Minimum number of observations for the observed SR to exceed sr_benchmark
/// with confidence `prob`.
double min_track_record_length(double sr, double sr_benchmark, double skew, double kurtosis,
                               double prob = 0.95);

/// Stationary bootstrap resample (geometric blocks with mean length `mean_block`).
Series stationary_bootstrap_sample(const Series& x, double mean_block, Rng& rng);

struct BootstrapCI {
  double estimate = 0, lower = 0, upper = 0, std_error = 0;
};
/// Percentile confidence interval of `stat` under the stationary bootstrap.
BootstrapCI stationary_bootstrap_ci(const Series& x, const std::function<double(const Series&)>& stat,
                                    std::size_t n_boot = 1000, double mean_block = 10.0,
                                    double confidence = 0.95, std::uint64_t seed = 12345);

struct PerformanceSummary {
  double total_return = 0, cagr = 0, ann_vol = 0, sharpe = 0, sortino = 0, calmar = 0;
  double max_drawdown = 0;
  std::size_t max_dd_duration = 0;
  double skew = 0, kurtosis = 0;  // kurtosis is non-excess
  double psr = 0;                 // P[SR > 0]
  double hit_rate = 0;            // fraction of positive periods among non-zero
  std::size_t n = 0;
};
PerformanceSummary summarize(const Series& r, double periods_per_year = 252.0);

}  // namespace qm::stats
