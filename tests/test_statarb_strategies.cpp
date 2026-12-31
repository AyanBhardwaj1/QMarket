#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/performance.hpp"
#include "qm/stats/unit_root.hpp"
#include "qm/statarb/backtest.hpp"
#include "qm/statarb/strategies.hpp"
#include "qm/statarb/synthetic.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::statarb;

TEST_CASE("statarb/backtest: returns and transaction-cost accounting") {
  Matrix R(4, 2), W(4, 2);
  R(1, 0) = 0.01, R(1, 1) = -0.02;
  R(2, 0) = 0.03, R(2, 1) = 0.00;
  R(3, 0) = -0.01, R(3, 1) = 0.01;
  W(0, 0) = 1.0;                 // long A for day 1
  W(1, 0) = 0.5, W(1, 1) = -0.5;  // rebalance
  W(2, 0) = 0.5, W(2, 1) = -0.5;  // hold
  const BacktestResult b = backtest_weights(R, W, 10.0);
  REQUIRE(b.returns.size() == 3);
  CHECK_NEAR(b.gross_returns[0], 0.01, 1e-15);
  CHECK_NEAR(b.gross_returns[1], 0.015, 1e-15);
  CHECK_NEAR(b.gross_returns[2], -0.01, 1e-15);
  CHECK_NEAR(b.turnover[0], 1.0, 1e-15);
  CHECK_NEAR(b.turnover[1], 1.0, 1e-15);
  CHECK_NEAR(b.turnover[2], 0.0, 1e-15);
  CHECK_NEAR(b.returns[0], 0.01 - 0.001, 1e-15);
  CHECK_NEAR(b.total_cost, 0.002, 1e-15);
}

TEST_CASE("statarb/synthetic: cointegrated pair has the advertised structure") {
  Rng rng(10);
  PairSpec spec;
  const PairSeries p = simulate_cointegrated_pair(2000, rng, spec);
  const stats::EngleGrangerResult eg = stats::engle_granger(p.y, {p.x});
  CHECK(eg.reject(0.01));
  CHECK_NEAR(eg.coint_vector[1], spec.beta, 0.05);
  CHECK(!stats::adf_test(p.x).reject(0.05));
  const double sd_eq = spec.spread_vol / std::sqrt(1.0 - std::pow(1.0 - spec.spread_kappa, 2));
  CHECK_NEAR(stats::stddev(p.spread), sd_eq, 0.15 * sd_eq);
}

TEST_CASE("statarb/kalman-pairs: latent-spread model is profitable with drifting beta") {
  Rng rng(2718);
  PairSpec spec;
  spec.beta_vol = 0.002;  // strong hedge-ratio drift: static cointegration fails
  const PairSeries p = simulate_cointegrated_pair(2520, rng, spec);
  PairsConfig cfg;  // LatentSpread, walk-forward MLE every 63 days
  const PairsResult res = run_kalman_pairs(p.y, p.x, cfg);
  REQUIRE(res.backtest.returns.size() == 2519);
  const stats::PerformanceSummary s = stats::summarize(res.backtest.returns);
  CHECK(res.n_trades >= 30);
  CHECK(res.n_recalibrations >= 30);
  CHECK(s.sharpe > 1.0);
  CHECK(s.psr > 0.98);
  // Calibrated spread persistence is close to the truth (phi = 1 - kappa = 0.92).
  CHECK_NEAR(res.spread_model.phi, 0.92, 0.05);
  // Hedge ratio tracks the truth after the initial calibration window.
  double err = 0.0;
  for (std::size_t t = 500; t < p.x.size(); ++t) err += std::fabs(res.beta[t] - p.beta[t]);
  CHECK(err / static_cast<double>(p.x.size() - 500) < 0.06);
  // No trading during calibration; dollar-hedged unit gross exposure afterwards.
  for (std::size_t t = 0; t < cfg.calibration; ++t) CHECK_EQ(res.position[t], 0.0);
  for (std::size_t t = 0; t < p.x.size(); ++t)
    if (res.position[t] != 0.0) CHECK_NEAR(std::fabs(res.weights(t, 0)) + std::fabs(res.weights(t, 1)), 1.0, 1e-12);

  // Walk-forward recalibration beats a single static calibration here.
  PairsConfig fixed = cfg;
  fixed.recalibrate_every = 0;
  CHECK(stats::sharpe_ratio(run_kalman_pairs(p.y, p.x, fixed).backtest.returns) < s.sharpe);
  // Trading MLE-calibrated one-step innovations loses the edge: the likelihood
  // prefers coefficients that absorb the persistent spread.
  PairsConfig innov = cfg;
  innov.signal = PairsSignal::Innovation;
  CHECK(stats::sharpe_ratio(run_kalman_pairs(p.y, p.x, innov).backtest.returns) < 0.5);
}

TEST_CASE("statarb/kalman-pairs: log prices recover a multiplicative spread and hedge in dollars") {
  // log y = 0.2 + 1.5 log x + u, u AR(1) with a 5-day half-life: linear in
  // log prices, so the elasticity and the spread are what the filter should find.
  const std::size_t T = 1500;
  Rng rng(11), noise(12);
  const double phi = std::exp(-std::log(2.0) / 5.0);
  Vector x(T), y(T);
  double lx = std::log(50.0), u = 0.0;
  for (std::size_t t = 0; t < T; ++t) {
    if (t) lx += 0.0002 + 0.015 * rng.normal();
    u = phi * u + 0.01 * noise.normal();
    x[t] = std::exp(lx);
    y[t] = std::exp(0.2 + 1.5 * lx + u);
  }
  PairsConfig cfg;
  cfg.log_prices = true;
  cfg.entry_z = 2.0;
  cfg.exit_z = 0.5;
  cfg.stop_z = 4.0;
  const PairsResult r = run_kalman_pairs(y, x, cfg);
  CHECK_NEAR(r.spread_model.phi, phi, 0.03);
  CHECK_NEAR(r.spread_model.spread_sd(), 0.01 / std::sqrt(1.0 - phi * phi), 0.004);
  CHECK_NEAR(r.beta[T - 1], 1.5, 0.05);
  CHECK(r.n_trades >= 10);
  const Vector oos(r.backtest.returns.begin() + static_cast<std::ptrdiff_t>(cfg.calibration), r.backtest.returns.end());
  CHECK(stats::sharpe_ratio(oos, 252.0) > 1.0);
  // Dollar weights: 1$ of y against beta $ of x, unit gross.
  for (std::size_t t = cfg.calibration; t < T; ++t) {
    if (r.position[t] == 0.0) continue;
    CHECK_NEAR(std::fabs(r.weights(t, 0)) + std::fabs(r.weights(t, 1)), 1.0, 1e-12);
    CHECK_NEAR(-r.weights(t, 1) / r.weights(t, 0), r.beta[t], 1e-12);
  }
}

TEST_CASE("statarb/kalman-pairs: transaction costs reduce performance monotonically") {
  Rng rng(5);
  PairSpec spec;
  const PairSeries p = simulate_cointegrated_pair(1500, rng, spec);
  PairsConfig cfg;
  cfg.recalibrate_every = 0;
  double prev = 1e9;
  for (double bps : {0.0, 5.0, 25.0}) {
    cfg.cost_bps = bps;
    const double sr = stats::sharpe_ratio(run_kalman_pairs(p.y, p.x, cfg).backtest.returns);
    CHECK(sr < prev);
    prev = sr;
  }
}

TEST_CASE("statarb/kalman-pairs: no edge on independent random walks") {
  Rng rng(3);
  Vector x(2000), y(2000);
  double a = 50, b = 80;
  for (std::size_t t = 0; t < 2000; ++t) {
    a *= std::exp(0.01 * rng.normal());
    b *= std::exp(0.01 * rng.normal());
    x[t] = a;
    y[t] = b;
  }
  const PairsResult res = run_kalman_pairs(y, x);
  CHECK(stats::sharpe_ratio(res.backtest.returns) < 1.0);
}

TEST_CASE("statarb/avellaneda-lee: PCA residual reversion is profitable on a factor universe") {
  Rng rng(1234);
  UniverseSpec spec;
  spec.n_assets = 30;
  spec.n_factors = 2;
  const Universe u = simulate_factor_universe(900, rng, spec);
  AvellanedaLeeConfig cfg;
  cfg.pca_window = 200;
  cfg.n_factors = 2;
  cfg.recompute_every = 10;
  const AvellanedaLeeResult res = run_avellaneda_lee(u.returns, cfg);
  const stats::PerformanceSummary s = stats::summarize(res.backtest.returns);
  CHECK(res.n_trades > 50);
  CHECK(res.avg_active > 3.0);
  CHECK(res.avg_explained_var > 0.25);
  CHECK(s.sharpe > 1.5);
  // Positions are approximately factor-neutral: low beta to the equal-weight market.
  Vector mkt, strat = res.backtest.returns;
  for (std::size_t t = 1; t < u.returns.rows(); ++t) {
    double m = 0.0;
    for (std::size_t i = 0; i < u.returns.cols(); ++i) m += u.returns(t, i);
    mkt.push_back(m / static_cast<double>(u.returns.cols()));
  }
  CHECK(std::fabs(stats::correlation(mkt, strat)) < 0.2);
  // Median estimated half-life is in the same range as the true OU speeds (8-30 / yr -> 6-22 days).
  CHECK(res.median_half_life > 2.0 && res.median_half_life < 25.0);
}
