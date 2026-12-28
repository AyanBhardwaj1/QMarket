#include <cmath>
#include <vector>

#include "qm/pricing/american.hpp"
#include "qm/pricing/brownian_bridge.hpp"
#include "qm/pricing/heston.hpp"
#include "qm/pricing/monte_carlo.hpp"
#include "qm/core/rng.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm::pricing;

TEST_CASE("pricing/mc: brownian bridge reproduces Brownian covariance") {
  const std::vector<double> t{0.1, 0.25, 0.3, 0.7, 1.0, 1.6, 2.0};
  const BrownianBridge bb(t);
  qm::Rng rng(3);
  const std::size_t n = t.size(), N = 200000;
  std::vector<double> z(n), W(n);
  std::vector<std::vector<double>> sxy(n, std::vector<double>(n, 0.0));
  for (std::size_t p = 0; p < N; ++p) {
    for (auto& v : z) v = rng.normal();
    bb.build(z.data(), W.data());
    for (std::size_t i = 0; i < n; ++i)
      for (std::size_t j = 0; j < n; ++j) sxy[i][j] += W[i] * W[j];
  }
  double worst = 0.0;
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t j = 0; j < n; ++j) worst = std::max(worst, std::fabs(sxy[i][j] / N - std::min(t[i], t[j])));
  CHECK(worst < 0.02);
}

TEST_CASE("pricing/mc: GBM European within 3 s.e. of Black-Scholes") {
  const double bs = bs_price(OptionType::Call, 100, 105, 1.0, 0.03, 0.01, 0.25);
  const MCResult mc = mc_european_gbm(OptionType::Call, 100, 105, 1.0, 0.03, 0.01, 0.25, 400000, 9);
  CHECK(std::fabs(mc.price - bs) < 3.0 * mc.std_error);
  const MCResult qmc = qmc_european_gbm(OptionType::Call, 100, 105, 1.0, 0.03, 0.01, 0.25);
  CHECK(std::fabs(qmc.price - bs) < 4.0 * qmc.std_error + 1e-6);
  CHECK(qmc.std_error < 0.2 * mc.std_error);
}

TEST_CASE("pricing/mc: geometric Asian closed form matches simulation") {
  // Use the arithmetic engine's geometric control as an independent check of Kemna-Vorst.
  const double S = 100, K = 100, T = 1, r = 0.05, q = 0.0, s = 0.3;
  const int n = 12;
  const double cf = asian_geometric_price(OptionType::Call, S, K, T, r, q, s, n);
  qm::Rng rng(5);
  qm::stats::RunningStats rs;
  const double dt = T / n;
  for (int p = 0; p < 200000; ++p) {
    double lnS = std::log(S), lsum = 0.0;
    for (int i = 0; i < n; ++i) {
      lnS += (r - q - 0.5 * s * s) * dt + s * std::sqrt(dt) * rng.normal();
      lsum += lnS;
    }
    rs.push(std::exp(-r * T) * std::max(std::exp(lsum / n) - K, 0.0));
  }
  CHECK(std::fabs(rs.mean() - cf) < 3.0 * rs.stddev() / std::sqrt(200000.0));
}

TEST_CASE("pricing/mc: control variate and RQMC + Brownian bridge on arithmetic Asian") {
  const double S = 100, K = 100, T = 1, r = 0.05, q = 0.0, s = 0.3;
  AsianMCOptions o;
  o.fixings = 16;
  o.paths = 100000;
  o.control_variate = false;
  const MCResult plain = mc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, o);
  o.control_variate = true;
  const MCResult cv = mc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, o);
  CHECK(cv.std_error < 0.1 * plain.std_error);  // > 100x variance reduction
  CHECK(std::fabs(cv.price - plain.price) < 3.0 * plain.std_error);
  QmcOptions qo;
  qo.points = 1u << 12;
  qo.replications = 16;
  const MCResult bb = qmc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, 16, qo);
  qo.brownian_bridge = false;
  const MCResult inc = qmc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, 16, qo);
  CHECK(std::fabs(bb.price - cv.price) < 4.0 * std::hypot(bb.std_error, cv.std_error));
  CHECK(bb.std_error < inc.std_error);  // bridge lowers the effective dimension
}

TEST_CASE("pricing/mc: Heston QE matches COS and is a martingale") {
  const HestonParams p{0.04, 1.5, 0.04, 0.8, -0.8};  // high vol-of-vol: Feller violated
  const double S = 100, T = 1.0, r = 0.02, q = 0.0;
  HestonMCOptions o;
  o.steps = 32;
  o.paths = 200000;
  const MCResult fwd = mc_heston_qe_forward(S, T, r, q, p, o);
  CHECK(std::fabs(fwd.price - S * std::exp((r - q) * T)) < 3.5 * fwd.std_error);
  for (double K : {80.0, 100.0, 120.0}) {
    const OptionType t = K < 100 ? OptionType::Put : OptionType::Call;
    const double ref = heston_price_cos(t, S, K, T, r, q, p);
    const MCResult mc = mc_european_heston_qe(t, S, K, T, r, q, p, o);
    CHECK(std::fabs(mc.price - ref) < 3.5 * mc.std_error + 0.01);
  }
}

TEST_CASE("pricing/american: lattices converge; LSM agrees with Leisen-Reimer") {
  // Longstaff & Schwartz (2001) Table 1 case: S=36, K=40, r=6%, sigma=20%, T=1.
  const double S = 36, K = 40, T = 1, r = 0.06, q = 0.0, s = 0.2;
  const double lr = binomial_price(OptionType::Put, S, K, T, r, q, s, 2001);
  const double crr = binomial_price(OptionType::Put, S, K, T, r, q, s, 4000, true, Lattice::CRR);
  CHECK_NEAR(lr, crr, 2e-3);
  CHECK_NEAR(lr, 4.4867, 2e-3);  // continuous-exercise value (LS report 4.478 by FD)
  // European lattice vs closed form
  CHECK_NEAR(binomial_price(OptionType::Put, S, K, T, r, q, s, 501, false), bs_price(OptionType::Put, S, K, T, r, q, s), 1e-4);
  // American call without dividends = European call
  CHECK_NEAR(binomial_price(OptionType::Call, S, K, T, r, 0.0, s, 501, true),
             bs_price(OptionType::Call, S, K, T, r, 0.0, s), 1e-4);
  LsmOptions lo;
  lo.exercise_dates = 50;
  lo.paths = 100000;
  const MCResult lsm = lsm_american_gbm(OptionType::Put, S, K, T, r, q, s, lo);
  // Bermudan(50) is slightly below American; LSM is low-biased: LS report 4.472.
  CHECK(lsm.price < lr + 3 * lsm.std_error);
  CHECK_NEAR(lsm.price, 4.472, 0.02);
  lo.basis = LsmBasis::Monomial;
  const MCResult lsm2 = lsm_american_gbm(OptionType::Put, S, K, T, r, q, s, lo);
  CHECK_NEAR(lsm2.price, lsm.price, 0.02);
}
