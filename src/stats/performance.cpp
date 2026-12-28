#include "qm/stats/performance.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>

#include "qm/math/special.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::stats {

namespace {
constexpr double kEulerGamma = 0.57721566490153286061;
double nan() { return std::numeric_limits<double>::quiet_NaN(); }
}  // namespace

double sharpe_ratio(const Series& r, double ppy, double rf) {
  if (r.size() < 2) return nan();
  Series ex(r);
  for (auto& v : ex) v -= rf;
  const double sd = stddev(ex);
  return sd > 0 ? mean(ex) / sd * std::sqrt(ppy) : 0.0;
}

double sortino_ratio(const Series& r, double ppy, double target) {
  if (r.size() < 2) return nan();
  double dd = 0.0, m = 0.0;
  for (double v : r) {
    m += v - target;
    const double d = std::min(0.0, v - target);
    dd += d * d;
  }
  const double n = static_cast<double>(r.size());
  dd = std::sqrt(dd / n);
  return dd > 0 ? (m / n) / dd * std::sqrt(ppy) : std::numeric_limits<double>::infinity();
}

double cagr(const Series& r, double ppy) {
  if (r.empty()) return 0.0;
  double log_eq = 0.0;
  for (double v : r) log_eq += std::log1p(v);
  return std::expm1(log_eq * ppy / static_cast<double>(r.size()));
}

Drawdown max_drawdown(const Series& r) {
  Drawdown d;
  double eq = 1.0, peak = 1.0;
  std::size_t peak_idx = 0, under = 0;
  for (std::size_t t = 0; t < r.size(); ++t) {
    eq *= 1.0 + r[t];
    if (eq >= peak) {
      peak = eq;
      peak_idx = t;
      under = 0;
    } else {
      ++under;
      d.max_duration = std::max(d.max_duration, under);
      const double dd = 1.0 - eq / peak;
      if (dd > d.max_drawdown) {
        d.max_drawdown = dd;
        d.peak = peak_idx;
        d.trough = t;
      }
    }
  }
  return d;
}

double calmar_ratio(const Series& r, double ppy) {
  const double mdd = max_drawdown(r).max_drawdown;
  return mdd > 0 ? cagr(r, ppy) / mdd : std::numeric_limits<double>::infinity();
}

double probabilistic_sharpe(double sr, double sr_bench, std::size_t n, double skew, double kurtosis) {
  if (n < 2) return nan();
  const double denom = 1.0 - skew * sr + 0.25 * (kurtosis - 1.0) * sr * sr;
  if (!(denom > 0)) return nan();
  return math::norm_cdf((sr - sr_bench) * std::sqrt(static_cast<double>(n) - 1.0) / std::sqrt(denom));
}

double probabilistic_sharpe(const Series& r, double sr_bench) {
  const double sd = stddev(r);
  if (!(sd > 0)) return nan();
  const double sr = mean(r) / sd;
  return probabilistic_sharpe(sr, sr_bench, r.size(), skewness(r), excess_kurtosis(r) + 3.0);
}

double expected_max_sharpe(std::size_t n_trials, double var_sr) {
  if (n_trials < 2) return 0.0;
  const double N = static_cast<double>(n_trials);
  return std::sqrt(var_sr) * ((1.0 - kEulerGamma) * math::inv_norm_cdf(1.0 - 1.0 / N) +
                              kEulerGamma * math::inv_norm_cdf(1.0 - 1.0 / (N * std::numbers::e)));
}

double deflated_sharpe(const Series& r, std::size_t n_trials, double var_sr) {
  const double sd = stddev(r);
  if (!(sd > 0)) return nan();
  const double sr = mean(r) / sd;
  const double sk = skewness(r), ku = excess_kurtosis(r) + 3.0;
  if (var_sr <= 0.0) var_sr = (1.0 - sk * sr + 0.25 * (ku - 1.0) * sr * sr) / (static_cast<double>(r.size()) - 1.0);
  const double sr0 = expected_max_sharpe(n_trials, var_sr);
  return probabilistic_sharpe(sr, sr0, r.size(), sk, ku);
}

double min_track_record_length(double sr, double sr_bench, double skew, double kurtosis, double prob) {
  if (sr <= sr_bench) return std::numeric_limits<double>::infinity();
  const double z = math::inv_norm_cdf(prob);
  const double q = z / (sr - sr_bench);
  return 1.0 + (1.0 - skew * sr + 0.25 * (kurtosis - 1.0) * sr * sr) * q * q;
}

Series stationary_bootstrap_sample(const Series& x, double mean_block, Rng& rng) {
  const std::size_t n = x.size();
  Series out(n);
  const double p = 1.0 / std::max(mean_block, 1.0);
  std::size_t idx = static_cast<std::size_t>(rng.below(n));
  for (std::size_t t = 0; t < n; ++t) {
    out[t] = x[idx];
    if (rng.uniform() < p) idx = static_cast<std::size_t>(rng.below(n));
    else idx = (idx + 1) % n;  // circular wrap (Politis & Romano)
  }
  return out;
}

BootstrapCI stationary_bootstrap_ci(const Series& x, const std::function<double(const Series&)>& stat,
                                    std::size_t n_boot, double mean_block, double confidence,
                                    std::uint64_t seed) {
  Rng rng(seed);
  Series draws;
  draws.reserve(n_boot);
  for (std::size_t b = 0; b < n_boot; ++b) draws.push_back(stat(stationary_bootstrap_sample(x, mean_block, rng)));
  BootstrapCI ci;
  ci.estimate = stat(x);
  const double a = 0.5 * (1.0 - confidence);
  ci.lower = quantile(draws, a);
  ci.upper = quantile(draws, 1.0 - a);
  ci.std_error = stddev(draws);
  return ci;
}

PerformanceSummary summarize(const Series& r, double ppy) {
  PerformanceSummary s;
  s.n = r.size();
  if (r.size() < 3) return s;
  double log_eq = 0.0;
  std::size_t pos = 0, nonzero = 0;
  for (double v : r) {
    log_eq += std::log1p(v);
    if (v != 0.0) {
      ++nonzero;
      if (v > 0) ++pos;
    }
  }
  s.total_return = std::expm1(log_eq);
  s.cagr = cagr(r, ppy);
  s.ann_vol = stddev(r) * std::sqrt(ppy);
  s.sharpe = sharpe_ratio(r, ppy);
  s.sortino = sortino_ratio(r, ppy);
  const Drawdown dd = max_drawdown(r);
  s.max_drawdown = dd.max_drawdown;
  s.max_dd_duration = dd.max_duration;
  s.calmar = dd.max_drawdown > 0 ? s.cagr / dd.max_drawdown : 0.0;
  s.skew = skewness(r);
  s.kurtosis = excess_kurtosis(r) + 3.0;
  s.psr = probabilistic_sharpe(r, 0.0);
  s.hit_rate = nonzero ? static_cast<double>(pos) / static_cast<double>(nonzero) : 0.0;
  return s;
}

}  // namespace qm::stats
