#include <cmath>

#include "qm/sim/hawkes.hpp"
#include "qm/sim/market_simulator.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::sim;

TEST_CASE("hawkes: stationarity and empirical intensities match (I-G)^-1 mu") {
  const HawkesParams p = MarketSimConfig::default_flow();
  CHECK(p.stationary());
  CHECK(p.spectral_radius() < 0.8);
  const auto lam = p.stationary_intensity();
  const double T = 20000.0;
  const auto ev = simulate_hawkes(p, T, 99);
  std::vector<double> counts(p.dim(), 0.0);
  for (const auto& e : ev) counts[e.type] += 1.0;
  for (std::size_t i = 0; i < p.dim(); ++i) CHECK_REL(counts[i] / T, lam[i], 0.05);
  // event times strictly increasing
  bool sorted = true;
  for (std::size_t i = 1; i < ev.size(); ++i) sorted &= ev[i].t > ev[i - 1].t;
  CHECK(sorted);
}

TEST_CASE("hawkes: univariate spectral radius equals alpha/beta") {
  const auto p = HawkesParams::univariate(0.5, 0.8, 1.6);
  CHECK_NEAR(p.spectral_radius(), 0.5, 1e-12);
  CHECK_NEAR(p.stationary_intensity()[0], 1.0, 1e-12);
}

TEST_CASE("hawkes: EM maximum likelihood recovers univariate parameters") {
  const auto truth = HawkesParams::univariate(0.5, 0.8, 1.6);
  const double T = 30000.0;
  const auto ev = simulate_hawkes(truth, T, 7);
  const auto fit = fit_hawkes(ev, 1, T, 1.0);
  CHECK(fit.converged);
  CHECK_REL(fit.params.mu[0], 0.5, 0.10);
  CHECK_REL(fit.params.alpha(0, 0) / fit.params.beta(0, 0), 0.5, 0.08);
  CHECK_REL(fit.params.beta(0, 0), 1.6, 0.15);
  // MLE should (weakly) beat the truth in-sample and clearly beat a perturbed model
  const double ll_true = hawkes_log_likelihood(truth, ev, T);
  CHECK(fit.log_likelihood >= ll_true - 1.0);
  auto worse = truth;
  worse.alpha(0, 0) = 0.3;
  CHECK(hawkes_log_likelihood(worse, ev, T) < ll_true - 50.0);
}

TEST_CASE("hawkes: EM recovers a bivariate cross-exciting process") {
  HawkesParams p;
  p.mu = {0.3, 0.6};
  p.beta = math::Matrix(2, 2, 2.0);
  p.alpha = math::Matrix{{0.6, 0.2}, {0.8, 0.4}};  // branching {{.3,.1},{.4,.2}}
  const double T = 20000.0;
  const auto ev = simulate_hawkes(p, T, 2025);
  const auto fit = fit_hawkes(ev, 2, T, 1.0);
  const auto G = fit.params.branching(), G0 = p.branching();
  for (int i = 0; i < 2; ++i)
    for (int j = 0; j < 2; ++j) CHECK_NEAR(G(i, j), G0(i, j), 0.05);
  CHECK_REL(fit.params.beta(0, 0), 2.0, 0.15);
  CHECK_REL(fit.params.mu[0], 0.3, 0.2);
  CHECK_REL(fit.params.mu[1], 0.6, 0.2);
}

TEST_CASE("hawkes: time-rescaling goodness of fit (KS) accepts truth, rejects Poisson") {
  const auto truth = HawkesParams::univariate(0.5, 1.2, 2.0);
  const double T = 8000.0;
  const auto ev = simulate_hawkes(truth, T, 31);
  const auto ks = ks_test_exp1(hawkes_residuals(truth, ev, 0));
  CHECK(ks.p_value > 0.01);
  // Poisson with the right average rate is badly misspecified for clustered data
  const double rate = static_cast<double>(ev.size()) / T;
  const auto pois = HawkesParams::univariate(rate, 0.0, 1.0);
  const auto ks2 = ks_test_exp1(hawkes_residuals(pois, ev, 0));
  CHECK(ks2.p_value < 1e-6);
  CHECK(ks2.statistic > ks.statistic);
}
