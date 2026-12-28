#include <cmath>

#include "qm/pricing/heston.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm::pricing;

namespace {
// Fang & Oosterlee (2008), Table 4 parameters (Feller condition violated).
const HestonParams kFO{0.0175, 1.5768, 0.0398, 0.5751, -0.5711};
}  // namespace

TEST_CASE("pricing/heston: COS and quadrature agree on the Fang-Oosterlee benchmark") {
  // Published reference 5.785155450 (FO 2008); both independent methods here
  // converge to 5.7851554344, i.e. agree with the published figure to 2e-8.
  const double c = heston_price_cos(OptionType::Call, 100, 100, 1.0, 0.0, 0.0, kFO, {1024, 12});
  const double ref = heston_price_reference(OptionType::Call, 100, 100, 1.0, 0.0, 0.0, kFO);
  CHECK_NEAR(c, ref, 1e-9);
  CHECK_NEAR(ref, 5.785155450, 2e-8);
}

TEST_CASE("pricing/heston: COS vs Gil-Pelaez reference across strikes and maturities") {
  const HestonParams p{0.04, 2.0, 0.05, 0.6, -0.75};
  double worst = 0.0;
  for (double T : {0.1, 0.5, 1.0, 3.0})
    for (double K : {60.0, 80.0, 95.0, 100.0, 110.0, 130.0, 160.0}) {
      for (OptionType t : {OptionType::Call, OptionType::Put}) {
        const double cos = heston_price_cos(t, 100, K, T, 0.02, 0.01, p, {512, 12});
        const double ref = heston_price_reference(t, 100, K, T, 0.02, 0.01, p);
        worst = std::max(worst, std::fabs(cos - ref));
      }
    }
  CHECK(worst < 1e-7);
}

TEST_CASE("pricing/heston: zero vol-of-vol limit approaches Black-Scholes") {
  // sigma -> 0 and v0 = theta: variance is deterministic and constant.
  const HestonParams p{0.04, 1.0, 0.04, 1e-4, 0.0};
  for (double K : {80.0, 100.0, 120.0}) {
    const double h = heston_price_cos(OptionType::Call, 100, K, 1.0, 0.03, 0.0, p);
    const double b = bs_price(OptionType::Call, 100, K, 1.0, 0.03, 0.0, 0.2);
    CHECK_NEAR(h, b, 1e-5);
  }
}

TEST_CASE("pricing/heston: COS convergence is exponential in N") {
  const double ref = heston_price_reference(OptionType::Put, 100, 90, 0.5, 0.01, 0.0, kFO);
  auto err = [&](int N) {
    return std::fabs(heston_price_cos(OptionType::Put, 100, 90, 0.5, 0.01, 0.0, kFO, {N, 12}) - ref);
  };
  const double e64 = err(64), e128 = err(128), e256 = err(256), e512 = err(512);
  CHECK(e128 < e64);
  CHECK(e256 < 1e-2 * e128);  // geometric decay
  CHECK(e512 < 1e-8);
}

TEST_CASE("pricing/heston: calibration recovers generating parameters") {
  const HestonParams truth{0.03, 1.8, 0.045, 0.55, -0.65};
  const double S = 100, r = 0.02, q = 0.0;
  std::vector<VolQuote> quotes;
  for (double T : {0.25, 0.5, 1.0, 2.0})
    for (double m : {0.8, 0.9, 1.0, 1.1, 1.2}) {
      const double K = S * m;
      const OptionType t = m >= 1.0 ? OptionType::Call : OptionType::Put;
      const double px = heston_price_cos(t, S, K, T, r, q, truth);
      quotes.push_back({K, T, implied_vol(t, px, S, K, T, r, q)});
    }
  const auto cal = calibrate_heston(S, r, q, quotes, HestonParams{0.06, 1.0, 0.06, 0.3, -0.3});
  CHECK(cal.rmse_vol < 1e-5);
  CHECK_NEAR(cal.params.v0, truth.v0, 2e-3);
  CHECK_NEAR(cal.params.rho, truth.rho, 3e-2);
  CHECK_NEAR(cal.params.sigma, truth.sigma, 5e-2);
}
