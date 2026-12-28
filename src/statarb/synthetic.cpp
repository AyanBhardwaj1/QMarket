#include "qm/statarb/synthetic.hpp"

#include <cmath>

namespace qm::statarb {

PairSeries simulate_cointegrated_pair(std::size_t n, Rng& rng, const PairSpec& s) {
  PairSeries p;
  p.x.resize(n);
  p.y.resize(n);
  p.beta.resize(n);
  p.spread.resize(n);
  double x = s.x0, beta = s.beta;
  double spr = s.spread_vol / std::sqrt(1.0 - (1.0 - s.spread_kappa) * (1.0 - s.spread_kappa)) * rng.normal();
  for (std::size_t t = 0; t < n; ++t) {
    if (t > 0) {
      x *= std::exp(s.x_vol * rng.normal() - 0.5 * s.x_vol * s.x_vol);
      beta += s.beta_vol * rng.normal();
      spr = (1.0 - s.spread_kappa) * spr + s.spread_vol * rng.normal();
    }
    p.x[t] = x;
    p.beta[t] = beta;
    p.spread[t] = spr;
    p.y[t] = s.alpha + beta * x + spr;
  }
  return p;
}

Universe simulate_factor_universe(std::size_t T, Rng& rng, const UniverseSpec& s) {
  const std::size_t N = s.n_assets, K = s.n_factors;
  constexpr double dt = 1.0 / 252.0;
  Universe u;
  u.returns = Matrix(T, N);
  u.prices = Matrix(T, N);
  u.loadings = Matrix(N, K);
  u.kappa.resize(N);
  for (std::size_t i = 0; i < N; ++i) {
    for (std::size_t k = 0; k < K; ++k) u.loadings(i, k) = k == 0 ? 1.0 + 0.25 * rng.normal() : 0.6 * rng.normal();
    u.kappa[i] = rng.uniform(s.idio_kappa_min, s.idio_kappa_max);
  }
  Vector X(N, 0.0), logp(N, std::log(100.0));
  for (std::size_t i = 0; i < N; ++i) {
    const double sd_eq = s.idio_vol / std::sqrt(2.0 * u.kappa[i]);
    X[i] = sd_eq * rng.normal();
    u.prices(0, i) = 100.0;
  }
  Vector f(K);
  for (std::size_t t = 1; t < T; ++t) {
    for (std::size_t k = 0; k < K; ++k) f[k] = (k == 0 ? s.market_vol : s.factor_vol) * rng.normal();
    for (std::size_t i = 0; i < N; ++i) {
      // Exact OU transition for the idiosyncratic log-price component.
      const double b = std::exp(-u.kappa[i] * dt);
      const double sd = s.idio_vol * std::sqrt((1.0 - b * b) / (2.0 * u.kappa[i]));
      const double Xn = b * X[i] + sd * rng.normal();
      double r = Xn - X[i] + s.noise_vol * rng.normal();
      X[i] = Xn;
      for (std::size_t k = 0; k < K; ++k) r += u.loadings(i, k) * f[k];
      logp[i] += r;
      u.prices(t, i) = std::exp(logp[i]);
      u.returns(t, i) = u.prices(t, i) / u.prices(t - 1, i) - 1.0;
    }
  }
  return u;
}

Vector simple_returns(const Vector& p) {
  Vector r(p.size(), 0.0);
  for (std::size_t t = 1; t < p.size(); ++t) r[t] = p[t] / p[t - 1] - 1.0;
  return r;
}

}  // namespace qm::statarb
