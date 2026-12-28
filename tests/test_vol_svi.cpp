#include <cmath>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/vol/svi.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm::vol;

TEST_CASE("vol/svi: analytic derivatives match finite differences") {
  const SviRaw s{0.02, 0.4, -0.4, 0.05, 0.2};
  for (double k : {-1.0, -0.2, 0.0, 0.3, 1.2}) {
    const double h = 1e-5;
    CHECK_NEAR(s.dw(k), (s.w(k + h) - s.w(k - h)) / (2 * h), 1e-8);
    CHECK_NEAR(s.d2w(k), (s.dw(k + h) - s.dw(k - h)) / (2 * h), 1e-7);
  }
  CHECK_NEAR(s.min_variance(), 0.02 + 0.4 * 0.2 * std::sqrt(1 - 0.16), 1e-15);
}

TEST_CASE("vol/svi: quasi-explicit calibration recovers an exact slice") {
  const SviRaw truth{0.03, 0.25, -0.55, 0.1, 0.15};
  std::vector<double> k, w;
  for (double x = -1.0; x <= 1.0001; x += 0.1) k.push_back(x), w.push_back(truth.w(x));
  const SviFit fit = calibrate_svi(k, w);
  CHECK(fit.rmse_w < 1e-9);
  CHECK_NEAR(fit.params.a, truth.a, 1e-6);
  CHECK_NEAR(fit.params.b, truth.b, 1e-6);
  CHECK_NEAR(fit.params.rho, truth.rho, 1e-6);
  CHECK_NEAR(fit.params.m, truth.m, 1e-6);
  CHECK_NEAR(fit.params.sigma, truth.sigma, 1e-6);
}

TEST_CASE("vol/svi: calibration is robust to noisy quotes") {
  const SviRaw truth{0.04, 0.2, -0.3, -0.05, 0.25};
  qm::Rng rng(17);
  std::vector<double> k, w;
  for (double x = -0.8; x <= 0.8001; x += 0.05) {
    k.push_back(x);
    w.push_back(truth.w(x) * (1.0 + 0.002 * rng.normal()));
  }
  const SviFit fit = calibrate_svi(k, w);
  CHECK(fit.params.admissible());
  CHECK(fit.rmse_w < 3e-4);
  CHECK(check_butterfly(fit.params).arbitrage_free);
}

TEST_CASE("vol/svi: Durrleman condition detects butterfly arbitrage") {
  // Gatheral-Jacquier (2014) Example 3.1: a raw SVI slice with butterfly arbitrage.
  const SviRaw bad{-0.0410, 0.1331, 0.3060, 0.3586, 0.4153};
  const ButterflyReport rb = check_butterfly(bad, -1.5, 1.5);
  CHECK(!rb.arbitrage_free);
  CHECK(rb.min_g < 0.0);
  const SviRaw good{0.04, 0.1, -0.3, 0.0, 0.2};
  CHECK(check_butterfly(good).arbitrage_free);
  // Calendar: shifting total variance up removes calendar arbitrage
  SviRaw later = good;
  later.a += 0.01;
  CHECK(check_calendar(good, later).arbitrage_free);
  CHECK(!check_calendar(later, good).arbitrage_free);
}

TEST_CASE("vol/ssvi: raw-SVI mapping, no-arbitrage conditions") {
  const SsviPowerLaw ss{-0.6, 0.9, 0.35};
  for (double theta : {0.01, 0.05, 0.2}) {
    const SviRaw raw = ss.slice(theta);
    for (double k : {-1.0, -0.3, 0.0, 0.4, 1.0}) CHECK_NEAR(raw.w(k), ss.w(k, theta), 1e-14);
    CHECK_NEAR(ss.w(0.0, theta), theta, 1e-15);  // theta is ATM total variance
    CHECK(ss.butterfly_free(theta));
    CHECK(check_butterfly(raw, -2, 2).arbitrage_free);
  }
  CHECK(ss.calendar_free(1e-4, 5.0));
  // eta large enough breaks the sufficient butterfly condition
  const SsviPowerLaw wild{-0.9, 6.0, 0.1};
  CHECK(!wild.butterfly_free(1.0));
}

TEST_CASE("vol/dupire: local variance limits") {
  // Flat smile with deterministic term structure: w = a T + b T^2 -> sigma_loc^2 = a + 2 b T
  const auto w = [](double, double T) { return 0.04 * T + 0.01 * T * T; };
  for (double T : {0.25, 1.0, 2.0})
    for (double k : {-0.5, 0.0, 0.5}) CHECK_NEAR(dupire_local_variance(w, k, T), 0.04 + 0.02 * T, 1e-6);
  // SSVI surface: local variance is positive on an arbitrage-free surface,
  // and at-the-money local vol is below implied vol for negative skew... check positivity
  const SsviSurface surf(SsviPowerLaw{-0.5, 0.8, 0.4}, [](double T) { return 0.04 * T; });
  for (double T : {0.1, 0.5, 1.0, 2.0})
    for (double k : {-0.6, -0.2, 0.0, 0.2, 0.6}) CHECK(surf.local_variance(k, T) > 0.0);
  CHECK_NEAR(surf.implied_vol(0.0, 1.0), 0.2, 1e-14);
}
