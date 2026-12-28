#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/garch.hpp"
#include "qm/stats/kalman.hpp"
#include "qm/stats/regression.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::stats;

TEST_CASE("stats/garch: GARCH(1,1) MLE recovers simulated parameters") {
  Rng rng(4242);
  GarchParams tp;
  tp.mu = 0.0003;
  tp.omega = 2e-6;
  tp.alpha = 0.08;
  tp.beta = 0.90;
  const Vector r = garch_simulate(tp, 4000, rng);
  const GarchFit f = fit_garch(r);
  CHECK_NEAR(f.params.alpha, tp.alpha, 0.03);
  CHECK_NEAR(f.params.beta, tp.beta, 0.04);
  CHECK_NEAR(f.params.persistence(), 0.98, 0.015);
  CHECK(f.params.persistence() < 1.0);
  CHECK(f.loglik > garch_loglik(r, GarchParams{tp.mu, 1e-5, 0.0, 0.0, 0.0}));  // beats constant variance
  // Standard errors are finite and of plausible size.
  for (double s : f.se) CHECK(std::isfinite(s) && s > 0);
  CHECK(f.se[2] < 0.03);
  // Standardised residuals have ~unit variance.
  CHECK_NEAR(variance(f.std_resid), 1.0, 0.08);
}

TEST_CASE("stats/garch: agrees with the arch package on identical data") {
  // Reproduces the validation-harness series exactly: Rng(777) advanced by the
  // 3600 normals used for the econometrics reference data, then simulated.
  Rng rng(777);
  for (int i = 0; i < 3600; ++i) rng.normal();
  GarchParams tp;
  tp.mu = 0.0003;
  tp.omega = 2e-6;
  tp.alpha = 0.08;
  tp.beta = 0.9;
  const Vector r = garch_simulate(tp, 3000, rng);
  const GarchFit ours = fit_garch(r);
  // [arch 9.0] arch_model(100 r, mean='Constant', vol='GARCH', dist='normal'), rescaled.
  // arch initialises sigma_0^2 by an exponential backcast, hence small differences.
  CHECK_NEAR(ours.params.mu, 0.000351649, 5e-6);
  CHECK_REL(ours.params.omega, 2.00655e-06, 0.02);
  CHECK_NEAR(ours.params.alpha, 0.073511, 1e-3);
  CHECK_NEAR(ours.params.beta, 0.902484, 1e-3);
  CHECK_NEAR(ours.loglik, 9993.67, 0.5);
  CHECK_REL(ours.se[2], 8.89267146e-03, 0.15);  // robust-vs-Hessian SEs agree to ~10%
  CHECK_REL(ours.se[3], 1.20235141e-02, 0.15);
  // First-order optimality: perturbations never improve the likelihood.
  for (double da : {-0.005, 0.005}) {
    GarchParams p = ours.params;
    p.alpha += da;
    CHECK(garch_loglik(r, p) <= ours.loglik + 1e-6);
    p = ours.params;
    p.beta += da;
    CHECK(garch_loglik(r, p) <= ours.loglik + 1e-6);
  }
}

TEST_CASE("stats/garch: GJR leverage term and forecasts") {
  Rng rng(77);
  GarchParams tp;
  tp.mu = 0.0;
  tp.omega = 2e-6;
  tp.alpha = 0.02;
  tp.gamma = 0.12;
  tp.beta = 0.90;
  const Vector r = garch_simulate(tp, 5000, rng);
  const GarchFit g = fit_garch(r, true);
  const GarchFit s = fit_garch(r, false);
  CHECK(g.params.gamma > 0.05);
  CHECK(g.params.persistence() < 1.0);
  CHECK(g.loglik > s.loglik);  // nested model: GJR dominates
  CHECK(g.aic < s.aic);
  const Vector fc = garch_forecast(g.params, g.next_sigma2, 2000);
  CHECK_NEAR(fc.front(), g.next_sigma2, 1e-18);
  CHECK_REL(fc.back(), g.params.unconditional_variance(), 1e-3);
}

TEST_CASE("stats/kalman: static regression equals recursive least squares") {
  // With Q = 0 and a diffuse prior the filter reproduces OLS.
  Rng rng(1);
  const std::size_t n = 400;
  Matrix X(n, 2);
  Vector y(n);
  for (std::size_t t = 0; t < n; ++t) {
    X(t, 0) = 1.0;
    X(t, 1) = rng.normal();
    y[t] = 0.3 + 2.0 * X(t, 1) + 0.5 * rng.normal();
  }
  KalmanFilter kf(Matrix::identity(2), Matrix(2, 2), Matrix(1, 1, 0.25), Vector{0, 0}, Matrix::identity(2) * 1e8);
  Matrix H(1, 2);
  for (std::size_t t = 0; t < n; ++t) {
    H(0, 0) = 1.0;
    H(0, 1) = X(t, 1);
    kf.step(Vector{y[t]}, H);
  }
  const OLSResult o = ols(X, y);
  CHECK_NEAR(kf.state()[0], o.beta[0], 1e-6);
  CHECK_NEAR(kf.state()[1], o.beta[1], 1e-6);
  // Posterior covariance equals sigma^2 (X'X)^-1.
  const Matrix C = math::inverse(X.transpose() * X) * 0.25;
  CHECK_REL(kf.covariance()(1, 1), C(1, 1), 1e-5);
}

TEST_CASE("stats/kalman: RTS smoother beats the filter on a local-level model") {
  Rng rng(8);
  const std::size_t n = 2000;
  Vector level(n), obs(n);
  double l = 0.0;
  for (std::size_t t = 0; t < n; ++t) {
    l += 0.1 * rng.normal();
    level[t] = l;
    obs[t] = l + 1.0 * rng.normal();
  }
  KalmanFilter kf(Matrix::identity(1), Matrix(1, 1, 0.01), Matrix(1, 1, 1.0), Vector{0.0}, Matrix(1, 1, 1.0));
  std::vector<KalmanStep> steps;
  const Matrix H = Matrix::identity(1);
  for (double v : obs) steps.push_back(kf.step(Vector{v}, H));
  const SmoothedStates sm = rts_smooth(steps, kf.transition());
  double mse_f = 0, mse_s = 0, mse_raw = 0;
  for (std::size_t t = 0; t < n; ++t) {
    mse_f += std::pow(steps[t].x[0] - level[t], 2);
    mse_s += std::pow(sm.x[t][0] - level[t], 2);
    mse_raw += std::pow(obs[t] - level[t], 2);
  }
  CHECK(mse_f < 0.5 * mse_raw);
  CHECK(mse_s < 0.8 * mse_f);
  // Steady-state filter variance solves the Riccati equation P = (P+q) r / (P+q+r).
  const double q = 0.01, r = 1.0;
  const double Pp = 0.5 * (q + std::sqrt(q * q + 4 * q * r));  // predicted variance fixed point
  CHECK_NEAR(steps.back().P_pred(0, 0), Pp, 1e-6);
  CHECK(std::isfinite(kf.total_loglik()));
}

TEST_CASE("stats/kalman: dynamic hedge ratio tracks a drifting beta") {
  Rng rng(12);
  const std::size_t n = 3000;
  Vector x(n), y(n), beta(n);
  double px = 50.0, b = 1.0;
  for (std::size_t t = 0; t < n; ++t) {
    px += 0.5 * rng.normal();
    b += 0.002 * rng.normal();
    beta[t] = b;
    x[t] = px;
    y[t] = 2.0 + b * px + 0.3 * rng.normal();
  }
  const auto path = dynamic_hedge_ratio(y, x, 1e-5, 0.09);
  double err = 0.0;
  for (std::size_t t = 500; t < n; ++t) err += std::fabs(path[t].beta - beta[t]);
  err /= static_cast<double>(n - 500);
  CHECK(err < 0.03);
  // Innovation z-scores should be roughly standard normal.
  RunningStats zs;
  for (std::size_t t = 500; t < n; ++t) zs.push(path[t].zscore);
  CHECK_NEAR(zs.mean(), 0.0, 0.1);
  CHECK_NEAR(zs.stddev(), 1.0, 0.15);
}
