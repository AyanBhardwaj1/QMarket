#include "qm/statarb/rules.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

namespace qm::statarb {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

void check_prices(const Matrix& P, const char* who) {
  if (P.rows() == 0 || P.cols() == 0) throw std::invalid_argument(std::string(who) + ": no prices");
  for (std::size_t t = 0; t < P.rows(); ++t)
    for (std::size_t i = 0; i < P.cols(); ++i)
      if (!(P(t, i) > 0.0) || !std::isfinite(P(t, i)))
        throw std::invalid_argument(std::string(who) + ": prices must be positive and finite");
}

void check_fraction(double f, const char* who) {
  if (!(f > 0.0 && f <= 1.0)) throw std::invalid_argument(std::string(who) + ": top_fraction must be in (0, 1]");
}

// Annualised EWMA volatility of every column at every row: entry (t, i) uses
// the returns of days 1..t of column i. NaN while fewer than kMinVolObs.
Matrix column_ewma_vol(const Matrix& R, double decay, double ann) {
  const std::size_t T = R.rows(), n = R.cols();
  Matrix out(T, n, kNaN);
  Vector r(T > 0 ? T - 1 : 0);
  for (std::size_t i = 0; i < n; ++i) {
    for (std::size_t t = 1; t < T; ++t) r[t - 1] = R(t, i);
    const Vector v = ewma_volatility(r, decay);
    for (std::size_t t = 1; t < T; ++t) out(t, i) = v[t - 1] * ann;
  }
  return out;
}

// Indices 0..n-1 by `score` descending, ties in column order.
std::vector<std::size_t> rank_desc(const std::vector<double>& score) {
  std::vector<std::size_t> idx(score.size());
  std::iota(idx.begin(), idx.end(), std::size_t{0});
  std::stable_sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return score[a] > score[b]; });
  return idx;
}

// Holds the weights set at each rebalance row until the next one.
template <class Rebalance>
Matrix periodic(std::size_t T, std::size_t n, std::size_t start, std::size_t every, Rebalance&& set) {
  Matrix W(T, n);
  std::vector<double> w(n, 0.0);
  for (std::size_t t = start; t < T; ++t) {
    if ((t - start) % every == 0) set(t, w);
    for (std::size_t i = 0; i < n; ++i) W(t, i) = w[i];
  }
  return W;
}

}  // namespace

Matrix price_returns(const Matrix& P) {
  check_prices(P, "price_returns");
  Matrix R(P.rows(), P.cols());
  for (std::size_t t = 1; t < P.rows(); ++t)
    for (std::size_t i = 0; i < P.cols(); ++i) R(t, i) = P(t, i) / P(t - 1, i) - 1.0;
  return R;
}

Vector ewma_volatility(const Vector& r, double decay, std::size_t min_obs) {
  if (!(decay >= 0.0 && decay < 1.0)) throw std::invalid_argument("ewma_volatility: decay must be in [0, 1)");
  Vector out(r.size(), kNaN);
  double num = 0.0, den = 0.0;
  for (std::size_t t = 0; t < r.size(); ++t) {
    num = decay * num + r[t] * r[t];
    den = decay * den + 1.0;
    if (t + 1 >= std::max<std::size_t>(min_obs, 1)) out[t] = std::sqrt(num / den);
  }
  return out;
}

double decay_from_halflife(double halflife) {
  if (!(halflife > 0.0)) throw std::invalid_argument("decay_from_halflife: the half-life must be positive");
  return std::pow(0.5, 1.0 / halflife);
}

std::size_t leg_size(std::size_t n, double fraction, bool long_short) {
  const std::size_t most = long_short ? n / 2 : n;
  const auto k = static_cast<std::size_t>(std::max(1L, std::lround(fraction * static_cast<double>(n))));
  return std::min(std::max<std::size_t>(k, 1), std::max<std::size_t>(most, 1));
}

// ---------------------------------------------------------------------------
// Time-series momentum
// ---------------------------------------------------------------------------

std::size_t TsMomentumConfig::warmup() const { return std::max(lookback, kMinVolObs); }

Matrix ts_momentum_weights(const Matrix& P, const TsMomentumConfig& cfg) {
  check_prices(P, "ts_momentum_weights");
  if (cfg.lookback < 1) throw std::invalid_argument("ts_momentum_weights: lookback must be at least 1");
  if (!(cfg.vol_target > 0.0) || !(cfg.leverage_cap > 0.0) || !(cfg.vol_com > 0.0) || !(cfg.periods_per_year > 0.0))
    throw std::invalid_argument("ts_momentum_weights: vol_target, leverage_cap and vol_com must be positive");
  const std::size_t T = P.rows(), n = P.cols();
  const Matrix vol = column_ewma_vol(price_returns(P), cfg.vol_com / (1.0 + cfg.vol_com), std::sqrt(cfg.periods_per_year));
  Matrix W(T, n);
  const double inv_n = 1.0 / static_cast<double>(n);
  for (std::size_t t = cfg.warmup(); t < T; ++t)
    for (std::size_t i = 0; i < n; ++i) {
      const double past = P(t, i) / P(t - cfg.lookback, i) - 1.0;
      const double sign = past > 0.0 ? 1.0 : past < 0.0 ? -1.0 : 0.0;
      const double s = vol(t, i);
      if (sign == 0.0 || std::isnan(s)) continue;
      const double scale = s > 0.0 ? std::min(cfg.leverage_cap, cfg.vol_target / s) : cfg.leverage_cap;
      W(t, i) = sign * scale * inv_n;
    }
  return W;
}

// ---------------------------------------------------------------------------
// Moving-average crossover
// ---------------------------------------------------------------------------

Matrix ma_crossover_weights(const Matrix& P, const MaCrossoverConfig& cfg) {
  check_prices(P, "ma_crossover_weights");
  if (cfg.fast < 1 || cfg.slow <= cfg.fast)
    throw std::invalid_argument("ma_crossover_weights: need 1 <= fast < slow");
  const std::size_t T = P.rows(), n = P.cols();
  Matrix W(T, n);
  const double inv_n = 1.0 / static_cast<double>(n);
  const double fw = static_cast<double>(cfg.fast), sw = static_cast<double>(cfg.slow);
  for (std::size_t i = 0; i < n; ++i) {
    // Rolling sums over the trailing windows ending at row t.
    double sf = 0.0, ss = 0.0;
    for (std::size_t t = 0; t < T; ++t) {
      sf += P(t, i);
      ss += P(t, i);
      if (t >= cfg.fast) sf -= P(t - cfg.fast, i);
      if (t >= cfg.slow) ss -= P(t - cfg.slow, i);
      if (t + 1 >= cfg.slow && sf / fw > ss / sw) W(t, i) = inv_n;
    }
  }
  return W;
}

// ---------------------------------------------------------------------------
// Cross-sectional momentum and short-term reversal
// ---------------------------------------------------------------------------

Matrix xs_momentum_weights(const Matrix& P, const XsMomentumConfig& cfg) {
  check_prices(P, "xs_momentum_weights");
  check_fraction(cfg.top_fraction, "xs_momentum_weights");
  if (cfg.formation < 1 || cfg.rebalance < 1)
    throw std::invalid_argument("xs_momentum_weights: formation and rebalance must be at least 1");
  const std::size_t T = P.rows(), n = P.cols();
  if (n < 2) throw std::invalid_argument("xs_momentum_weights: a cross-sectional rule needs at least two assets");
  const std::size_t k = leg_size(n, cfg.top_fraction, cfg.long_short);
  const double leg = cfg.long_short ? 0.5 : 1.0;
  std::vector<double> score(n);
  return periodic(T, n, cfg.warmup(), cfg.rebalance, [&](std::size_t t, std::vector<double>& w) {
    const std::size_t end = t - cfg.skip, begin = end - cfg.formation;
    for (std::size_t i = 0; i < n; ++i) score[i] = P(end, i) / P(begin, i) - 1.0;
    const std::vector<std::size_t> order = rank_desc(score);
    std::fill(w.begin(), w.end(), 0.0);
    for (std::size_t r = 0; r < k; ++r) w[order[r]] = leg / static_cast<double>(k);
    if (cfg.long_short)
      for (std::size_t r = 0; r < k; ++r) w[order[n - 1 - r]] = -leg / static_cast<double>(k);
  });
}

Matrix reversal_weights(const Matrix& P, const ReversalConfig& cfg) {
  check_prices(P, "reversal_weights");
  check_fraction(cfg.top_fraction, "reversal_weights");
  if (cfg.formation < 1 || cfg.rebalance < 1)
    throw std::invalid_argument("reversal_weights: formation and rebalance must be at least 1");
  const std::size_t T = P.rows(), n = P.cols();
  if (n < 2) throw std::invalid_argument("reversal_weights: a cross-sectional rule needs at least two assets");
  const std::size_t k = leg_size(n, cfg.top_fraction, true);
  std::vector<double> score(n);
  return periodic(T, n, cfg.warmup(), cfg.rebalance, [&](std::size_t t, std::vector<double>& w) {
    for (std::size_t i = 0; i < n; ++i) score[i] = P(t, i) / P(t - cfg.formation, i) - 1.0;
    const std::vector<std::size_t> order = rank_desc(score);
    std::fill(w.begin(), w.end(), 0.0);
    for (std::size_t r = 0; r < k; ++r) {
      w[order[n - 1 - r]] = 0.5 / static_cast<double>(k);  // losers bought
      w[order[r]] = -0.5 / static_cast<double>(k);         // winners sold
    }
  });
}

// ---------------------------------------------------------------------------
// Volatility targeting
// ---------------------------------------------------------------------------

std::size_t VolTargetConfig::warmup() const {
  return std::max(kMinVolObs, static_cast<std::size_t>(std::ceil(std::max(halflife, 0.0))));
}

Matrix vol_target_weights(const Matrix& P, const Vector& base, const VolTargetConfig& cfg) {
  check_prices(P, "vol_target_weights");
  if (base.size() != P.cols()) throw std::invalid_argument("vol_target_weights: one base weight per column is needed");
  if (!(cfg.halflife > 0.0) || !(cfg.vol_target > 0.0) || !(cfg.leverage_cap > 0.0) || !(cfg.periods_per_year > 0.0))
    throw std::invalid_argument("vol_target_weights: halflife, vol_target and leverage_cap must be positive");
  const std::size_t T = P.rows(), n = P.cols();
  const Matrix R = price_returns(P);
  Vector rp(T > 0 ? T - 1 : 0, 0.0);  // base portfolio return of day t + 1
  for (std::size_t t = 1; t < T; ++t)
    for (std::size_t i = 0; i < n; ++i) rp[t - 1] += base[i] * R(t, i);
  const Vector vol = ewma_volatility(rp, decay_from_halflife(cfg.halflife));
  const double ann = std::sqrt(cfg.periods_per_year);
  Matrix W(T, n);
  for (std::size_t t = std::max<std::size_t>(cfg.warmup(), 1); t < T; ++t) {
    const double s = vol[t - 1] * ann;
    if (std::isnan(s)) continue;
    const double c = s > 0.0 ? std::min(cfg.leverage_cap, cfg.vol_target / s) : cfg.leverage_cap;
    for (std::size_t i = 0; i < n; ++i) W(t, i) = c * base[i];
  }
  return W;
}

}  // namespace qm::statarb
