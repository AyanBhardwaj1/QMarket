#include "qm/risk/var.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "qm/core/rng.hpp"
#include "qm/math/special.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/garch.hpp"

namespace qm::risk {

namespace {
double xlogy(double x, double y) { return x == 0.0 ? 0.0 : x * std::log(y); }

double tail_mean(const Vector& x, double q) {
  double s = 0.0;
  std::size_t c = 0;
  for (double v : x)
    if (v <= q) s += v, ++c;
  return c ? s / static_cast<double>(c) : q;
}

// Cornish-Fisher expansion of the p-quantile of a standardised variable.
double cf_quantile(double p, double s, double k) {
  const double z = math::inv_norm_cdf(p);
  return z + (z * z - 1.0) * s / 6.0 + (z * z * z - 3.0 * z) * k / 24.0 - (2.0 * z * z * z - 5.0 * z) * s * s / 36.0;
}

// Marsaglia & Tsang (2000) gamma(shape a >= 1, scale 1).
double gamma_mt(double a, Rng& rng) {
  const double d = a - 1.0 / 3.0, c = 1.0 / std::sqrt(9.0 * d);
  for (;;) {
    double x, v;
    do {
      x = rng.normal();
      v = 1.0 + c * x;
    } while (v <= 0.0);
    v = v * v * v;
    const double u = rng.uniform();
    if (std::log(u) < 0.5 * x * x + d - d * v + d * std::log(v)) return d * v;
  }
}
}  // namespace

RiskEstimate historical_var(const Vector& r, double alpha) {
  const double q = stats::quantile(r, 1.0 - alpha);
  return {-q, -tail_mean(r, q)};
}

RiskEstimate gaussian_var(const Vector& r, double alpha) {
  const double mu = stats::mean(r), sd = stats::stddev(r);
  const double z = math::inv_norm_cdf(1.0 - alpha);
  return {-(mu + sd * z), -mu + sd * math::norm_pdf(z) / (1.0 - alpha)};
}

RiskEstimate cornish_fisher_var(const Vector& r, double alpha) {
  const double mu = stats::mean(r), sd = stats::stddev(r);
  const double s = stats::skewness(r), k = stats::excess_kurtosis(r);
  const double tail = 1.0 - alpha;
  RiskEstimate e;
  e.var = -(mu + sd * cf_quantile(tail, s, k));
  // ES = average of the CF quantile function over the tail (midpoint rule).
  constexpr int kPts = 400;
  double acc = 0.0;
  for (int i = 0; i < kPts; ++i) acc += cf_quantile(tail * (i + 0.5) / kPts, s, k);
  e.es = -(mu + sd * acc / kPts);
  return e;
}

RiskEstimate filtered_historical_var(const Vector& r, double alpha, bool gjr) {
  return filtered_historical_var(stats::fit_garch(r, gjr), alpha);
}

RiskEstimate filtered_historical_var(const stats::GarchFit& fit, double alpha) {
  const double sig = std::sqrt(fit.next_sigma2);
  const double q = stats::quantile(fit.std_resid, 1.0 - alpha);
  return {-(fit.params.mu + sig * q), -(fit.params.mu + sig * tail_mean(fit.std_resid, q))};
}

RiskEstimate monte_carlo_var(const Vector& w, const Vector& mu, const Matrix& cov, double alpha,
                             const MonteCarloSpec& spec) {
  const std::size_t n = w.size();
  const auto L = math::cholesky(cov);
  if (!L) throw std::invalid_argument("monte_carlo_var: covariance not positive definite");
  // Portfolio return is linear: only the projection b = L' w matters.
  Vector b(n, 0.0);
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t j = 0; j <= i; ++j) b[j] += w[i] * (*L)(i, j);
  const double pm = math::dot(w, mu);
  Rng rng(spec.seed);
  Vector pnl(spec.n_sims);
  const bool student = spec.dof > 2.0;
  const double tscale = student ? std::sqrt((spec.dof - 2.0) / spec.dof) : 1.0;  // unit-variance t
  for (std::size_t s = 0; s < spec.n_sims; ++s) {
    double x = 0.0;
    for (std::size_t j = 0; j < n; ++j) x += b[j] * rng.normal();
    if (student) {
      const double chi2 = 2.0 * gamma_mt(0.5 * spec.dof, rng);
      x *= tscale * std::sqrt(spec.dof / chi2);
    }
    pnl[s] = pm + x;
  }
  return historical_var(pnl, alpha);
}

CoverageTest var_backtest(const Vector& r, const Vector& var, double alpha) {
  if (r.size() != var.size()) throw std::invalid_argument("var_backtest: size mismatch");
  CoverageTest t;
  t.n = r.size();
  t.expected_rate = 1.0 - alpha;
  std::size_t n00 = 0, n01 = 0, n10 = 0, n11 = 0;
  int prev = -1;
  for (std::size_t i = 0; i < r.size(); ++i) {
    const int hit = r[i] < -var[i] ? 1 : 0;
    t.exceptions += static_cast<std::size_t>(hit);
    if (prev == 0) (hit ? n01 : n00)++;
    if (prev == 1) (hit ? n11 : n10)++;
    prev = hit;
  }
  const double T = static_cast<double>(t.n), x = static_cast<double>(t.exceptions), p = t.expected_rate;
  t.observed_rate = x / T;
  const double ph = x / T;
  t.lr_pof = -2.0 * (xlogy(T - x, 1.0 - p) + xlogy(x, p) - xlogy(T - x, 1.0 - ph) - xlogy(x, ph));
  t.p_pof = 1.0 - math::chi2_cdf(std::max(t.lr_pof, 0.0), 1.0);

  const double d00 = static_cast<double>(n00), d01 = static_cast<double>(n01);
  const double d10 = static_cast<double>(n10), d11 = static_cast<double>(n11);
  const double pi0 = (d00 + d01) > 0 ? d01 / (d00 + d01) : 0.0;
  const double pi1 = (d10 + d11) > 0 ? d11 / (d10 + d11) : 0.0;
  const double pi = (d00 + d01 + d10 + d11) > 0 ? (d01 + d11) / (d00 + d01 + d10 + d11) : 0.0;
  const double l_null = xlogy(d00 + d10, 1.0 - pi) + xlogy(d01 + d11, pi);
  const double l_alt = xlogy(d00, 1.0 - pi0) + xlogy(d01, pi0) + xlogy(d10, 1.0 - pi1) + xlogy(d11, pi1);
  t.lr_ind = std::max(0.0, -2.0 * (l_null - l_alt));
  t.p_ind = 1.0 - math::chi2_cdf(t.lr_ind, 1.0);
  t.lr_cc = t.lr_pof + t.lr_ind;
  t.p_cc = 1.0 - math::chi2_cdf(std::max(t.lr_cc, 0.0), 2.0);
  return t;
}

RollingBacktest rolling_var_backtest(const Vector& r, std::size_t window, double alpha, const VarModel& model,
                                     std::size_t refit_every) {
  if (r.size() <= window) throw std::invalid_argument("rolling_var_backtest: series shorter than window");
  RollingBacktest bt;
  RiskEstimate last;
  refit_every = std::max<std::size_t>(refit_every, 1);
  for (std::size_t t = window; t < r.size(); ++t) {
    if ((t - window) % refit_every == 0) {
      const Vector win(r.begin() + static_cast<std::ptrdiff_t>(t - window), r.begin() + static_cast<std::ptrdiff_t>(t));
      last = model(win, alpha);
    }
    bt.var.push_back(last.var);
    bt.es.push_back(last.es);
    bt.realised.push_back(r[t]);
  }
  bt.test = var_backtest(bt.realised, bt.var, alpha);
  return bt;
}

RollingBacktest rolling_fhs_backtest(const Vector& r, std::size_t window, double alpha, std::size_t refit_every,
                                     bool gjr) {
  if (r.size() <= window) throw std::invalid_argument("rolling_fhs_backtest: series shorter than window");
  RollingBacktest bt;
  stats::GarchParams params;
  refit_every = std::max<std::size_t>(refit_every, 1);
  for (std::size_t t = window; t < r.size(); ++t) {
    const Vector win(r.begin() + static_cast<std::ptrdiff_t>(t - window), r.begin() + static_cast<std::ptrdiff_t>(t));
    if ((t - window) % refit_every == 0) params = stats::fit_garch(win, gjr).params;
    double next_s2 = 0.0;
    const Vector s2 = stats::garch_filter(win, params, &next_s2);
    Vector z(win.size());
    for (std::size_t i = 0; i < win.size(); ++i) z[i] = (win[i] - params.mu) / std::sqrt(s2[i]);
    const double q = stats::quantile(z, 1.0 - alpha);
    const double sig = std::sqrt(next_s2);
    bt.var.push_back(-(params.mu + sig * q));
    bt.es.push_back(-(params.mu + sig * tail_mean(z, q)));
    bt.realised.push_back(r[t]);
  }
  bt.test = var_backtest(bt.realised, bt.var, alpha);
  return bt;
}

}  // namespace qm::risk
