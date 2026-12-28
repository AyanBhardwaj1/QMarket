#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/math/special.hpp"
#include "qm/risk/var.hpp"
#include "qm/stats/garch.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::risk;

TEST_CASE("risk/var: historical and Gaussian match NumPy/SciPy") {
  Rng rng(99);
  const int T = 500, N = 12;
  Vector r(T);
  for (int t = 0; t < T; ++t) {
    const double m = rng.normal(), g1 = rng.normal(), g2 = rng.normal();
    for (int i = 0; i < N; ++i) {
      const double v = 0.01 * (0.4 * m + (i < 6 ? 0.7 * g1 : 0.7 * g2) + (0.5 + 0.1 * i) * rng.normal());
      if (i == 0) r[t] = v;
    }
  }
  const RiskEstimate h = historical_var(r, 0.99);
  CHECK_NEAR(h.var, 0.02270300, 1e-8);  // [numpy] -quantile(r, 0.01)
  CHECK_NEAR(h.es, 0.02535696, 1e-8);
  const RiskEstimate g = gaussian_var(r, 0.99);
  CHECK_NEAR(g.var, 0.02291896, 1e-8);  // [scipy] norm.ppf / norm.pdf
  CHECK_NEAR(g.es, 0.02619497, 1e-8);
  CHECK(g.es > g.var);
}

TEST_CASE("risk/var: Cornish-Fisher reduces to Gaussian and captures skewness") {
  Rng rng(1);
  Vector z(200000), skewed(200000);
  for (std::size_t i = 0; i < z.size(); ++i) {
    z[i] = 0.01 * rng.normal();
    const double e = rng.normal();
    skewed[i] = 0.01 * (e - 0.08 * (e * e - 1.0));  // skew ~ -0.48, excess kurtosis ~ 0.3
  }
  const RiskEstimate cfz = cornish_fisher_var(z, 0.99);
  const RiskEstimate gz = gaussian_var(z, 0.99);
  CHECK_REL(cfz.var, gz.var, 0.01);
  CHECK_REL(cfz.es, gz.es, 0.02);
  for (double a : {0.95, 0.99}) {
    const RiskEstimate cf = cornish_fisher_var(skewed, a);
    const RiskEstimate g = gaussian_var(skewed, a);
    const RiskEstimate h = historical_var(skewed, a);
    CHECK(cf.var > g.var);  // negative skew fattens the loss tail
    CHECK(std::fabs(cf.var - h.var) < 0.1 * std::fabs(g.var - h.var));
    CHECK_REL(cf.es, h.es, 0.01);
  }
}

TEST_CASE("risk/var: Monte Carlo agrees with analytic Gaussian portfolio VaR") {
  const Vector w{0.5, 0.3, 0.2};
  const Vector mu{0.0005, 0.0002, 0.0001};
  const math::Matrix cov{{4e-4, 1e-4, 5e-5}, {1e-4, 2.25e-4, 3e-5}, {5e-5, 3e-5, 1e-4}};
  MonteCarloSpec spec;
  spec.n_sims = 400000;
  const RiskEstimate mc = monte_carlo_var(w, mu, cov, 0.99, spec);
  const double pm = math::dot(w, mu), ps = std::sqrt(math::dot(w, cov * w));
  const double z = math::inv_norm_cdf(0.01);
  CHECK_REL(mc.var, -(pm + ps * z), 0.01);
  CHECK_REL(mc.es, -pm + ps * math::norm_pdf(z) / 0.01, 0.015);
  // Student-t with the same covariance has a fatter 99.9% tail.
  spec.dof = 4.0;
  const RiskEstimate t = monte_carlo_var(w, mu, cov, 0.999, spec);
  spec.dof = 0.0;
  const RiskEstimate n = monte_carlo_var(w, mu, cov, 0.999, spec);
  CHECK(t.var > n.var);
  CHECK(t.es > 1.15 * n.es);
}

TEST_CASE("risk/var: Kupiec and Christoffersen likelihood ratios") {
  // 250 days, 5 exceptions at 99%, three of them clustered.
  Vector r(250, 0.0), var(250, 0.02);
  for (int i : {10, 11, 12, 100, 200}) r[static_cast<std::size_t>(i)] = -0.05;
  const CoverageTest t = var_backtest(r, var, 0.99);
  CHECK_EQ(t.exceptions, std::size_t{5});
  CHECK_NEAR(t.lr_pof, 1.956809788230622, 1e-10);  // [scipy] closed form
  CHECK_NEAR(t.p_pof, 0.1618549171960425, 1e-8);
  CHECK_NEAR(t.lr_ind, 9.894654433330205, 1e-10);
  CHECK_NEAR(t.p_ind, 0.0016575957546647313, 1e-8);
  CHECK_NEAR(t.lr_cc, 11.851464221560827, 1e-10);
  CHECK_NEAR(t.p_cc, 0.00266985234184125, 1e-8);
  // No exceptions at all is fine for independence.
  const CoverageTest z = var_backtest(Vector(250, 0.0), var, 0.99);
  CHECK_EQ(z.exceptions, std::size_t{0});
  CHECK_NEAR(z.lr_ind, 0.0, 1e-12);
}

TEST_CASE("risk/var: filtered historical simulation adapts to volatility clustering") {
  Rng rng(314);
  stats::GarchParams p;
  p.mu = 0.0;
  p.omega = 1e-6;
  p.alpha = 0.10;
  p.beta = 0.88;
  const Vector r = stats::garch_simulate(p, 2500, rng);
  // Rolling out-of-sample backtest: FHS achieves nominal coverage with
  // volatility-responsive forecasts; one-shot FHS equals the last rolling point.
  const Vector last(r.begin() + 1499, r.begin() + 2499);
  const RiskEstimate one = filtered_historical_var(last, 0.99);
  CHECK(one.var > 0 && one.es > one.var);
  const RollingBacktest fhs = rolling_fhs_backtest(r, 1000, 0.99, 100);
  const RollingBacktest hs = rolling_var_backtest(r, 250, 0.99, [](const Vector& w, double a) { return historical_var(w, a); });
  CHECK_EQ(fhs.var.size(), std::size_t{1500});
  CHECK(fhs.test.observed_rate < 0.03);
  CHECK(fhs.test.p_pof > 0.01);
  // FHS VaR co-moves with realised volatility: its forecasts vary more than HS's.
  double vf = 0, vh = 0, mf = 0, mh = 0;
  for (std::size_t i = 0; i < 1500; ++i) mf += fhs.var[i], mh += hs.var[i + 750];
  mf /= 1500, mh /= 1500;
  for (std::size_t i = 0; i < 1500; ++i) vf += std::pow(fhs.var[i] - mf, 2), vh += std::pow(hs.var[i + 750] - mh, 2);
  CHECK(vf > vh);
}
