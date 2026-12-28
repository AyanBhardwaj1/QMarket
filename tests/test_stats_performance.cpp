#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/performance.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::stats;

TEST_CASE("stats/performance: drawdown, CAGR, Sharpe on handcrafted paths") {
  // Equity 1 -> 1.1 -> 0.88 -> 0.968 -> 1.1616
  const Series r{0.10, -0.20, 0.10, 0.20};
  const Drawdown dd = max_drawdown(r);
  CHECK_NEAR(dd.max_drawdown, 0.20, 1e-12);
  CHECK_EQ(dd.peak, std::size_t{0});
  CHECK_EQ(dd.trough, std::size_t{1});
  CHECK_EQ(dd.max_duration, std::size_t{2});
  CHECK_NEAR(cagr(r, 4.0), 0.1616, 1e-12);  // 4 periods = 1 year
  const Series flat{0.01, 0.01, 0.01};
  CHECK_NEAR(max_drawdown(flat).max_drawdown, 0.0, 0.0);
  const Series alt{0.01, -0.01, 0.01, -0.01};
  CHECK_NEAR(sharpe_ratio(alt), 0.0, 1e-12);
  Series pos{0.02, 0.01, 0.03, 0.00};
  CHECK_NEAR(sharpe_ratio(pos, 1.0), mean(pos) / stddev(pos), 1e-12);
  CHECK(std::isinf(sortino_ratio(pos)));
}

TEST_CASE("stats/performance: PSR, expected max Sharpe, DSR, MinTRL") {
  // Reference values from the closed-form expressions of Bailey & López de Prado.
  CHECK_NEAR(probabilistic_sharpe(0.1, 0.0, 500, -0.5, 5.0), 0.9849847651995092, 1e-12);
  CHECK_NEAR(probabilistic_sharpe(0.1, 0.1, 500, -0.5, 5.0), 0.5, 1e-15);
  CHECK_NEAR(expected_max_sharpe(100, 0.002), 0.11317200186513214, 1e-10);
  CHECK_NEAR(min_track_record_length(0.1, 0.0, -0.5, 5.0, 0.95), 287.78760613411384, 1e-8);

  Rng rng(31);
  Series r(1000);
  for (auto& v : r) v = 0.0005 + 0.01 * rng.normal();
  const double psr = probabilistic_sharpe(r, 0.0);
  const double dsr10 = deflated_sharpe(r, 10);
  const double dsr1000 = deflated_sharpe(r, 1000);
  CHECK(psr > dsr10);
  CHECK(dsr10 > dsr1000);  // more trials -> higher bar
  CHECK(dsr1000 >= 0.0 && dsr1000 <= 1.0);
  // Negative skew / fat tails reduce confidence relative to Gaussian returns.
  CHECK(probabilistic_sharpe(0.08, 0.0, 400, -1.0, 8.0) < probabilistic_sharpe(0.08, 0.0, 400, 0.0, 3.0));
}

TEST_CASE("stats/performance: stationary bootstrap CI covers the truth") {
  Rng rng(99);
  // AR(1) returns with known mean.
  Series r(1500);
  double e = 0.0;
  for (auto& v : r) {
    e = 0.3 * e + rng.normal();
    v = 0.001 + 0.01 * e;
  }
  const BootstrapCI ci = stationary_bootstrap_ci(r, [](const Series& s) { return mean(s); }, 600, 20.0, 0.95, 7);
  CHECK(ci.lower < ci.estimate && ci.estimate < ci.upper);
  CHECK(ci.lower < 0.001 && 0.001 < ci.upper);
  // Block bootstrap SE reflects autocorrelation: larger than the iid SE.
  const double iid_se = stddev(r) / std::sqrt(static_cast<double>(r.size()));
  CHECK(ci.std_error > 1.15 * iid_se);
  CHECK(ci.std_error < 2.0 * iid_se);
  // Long-run variance ratio for AR(0.3) is (1+phi)/(1-phi) => SE ratio ~1.36
  CHECK_NEAR(ci.std_error / iid_se, std::sqrt(1.3 / 0.7), 0.25);
}

TEST_CASE("stats/performance: summary is internally consistent") {
  Rng rng(5);
  Series r(756);
  for (auto& v : r) v = 0.0004 + 0.012 * rng.normal();
  const PerformanceSummary s = summarize(r);
  CHECK_NEAR(s.sharpe, sharpe_ratio(r), 1e-12);
  CHECK_NEAR(s.ann_vol, 0.012 * std::sqrt(252.0), 0.02);
  CHECK(s.max_drawdown > 0 && s.max_drawdown < 1);
  CHECK_NEAR(s.kurtosis, 3.0, 0.5);
  CHECK(s.hit_rate > 0.45 && s.hit_rate < 0.6);
  CHECK_NEAR(s.calmar, s.cagr / s.max_drawdown, 1e-12);
}
