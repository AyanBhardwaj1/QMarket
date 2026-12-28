#include <cmath>
#include <numbers>

#include "qm/pricing/black_scholes.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm::pricing;

TEST_CASE("pricing/bs: textbook values and put-call parity") {
  // Hull: S=42, K=40, r=10%, sigma=20%, T=0.5 -> C=4.76, P=0.81
  CHECK_NEAR(bs_price(OptionType::Call, 42, 40, 0.5, 0.10, 0.0, 0.2), 4.759422392871532, 1e-12);
  CHECK_NEAR(bs_price(OptionType::Put, 42, 40, 0.5, 0.10, 0.0, 0.2), 0.808599372900092, 1e-12);
  for (double K : {50.0, 90.0, 100.0, 130.0}) {
    const double S = 100, T = 1.3, r = 0.03, q = 0.015, s = 0.27;
    const double c = bs_price(OptionType::Call, S, K, T, r, q, s);
    const double p = bs_price(OptionType::Put, S, K, T, r, q, s);
    CHECK_NEAR(c - p, S * std::exp(-q * T) - K * std::exp(-r * T), 1e-12);
  }
}

TEST_CASE("pricing/bs: greeks match finite differences") {
  const double S = 100, K = 95, T = 0.75, r = 0.02, q = 0.01, s = 0.3;
  for (OptionType t : {OptionType::Call, OptionType::Put}) {
    const Greeks g = bs_greeks(t, S, K, T, r, q, s);
    auto P = [&](double S_, double T_, double r_, double s_) { return bs_price(t, S_, K, T_, r_, q, s_); };
    const double hS = 1e-4 * S, hs = 1e-5, hT = 1e-6, hr = 1e-6;
    CHECK_NEAR(g.price, P(S, T, r, s), 1e-12);
    CHECK_NEAR(g.delta, (P(S + hS, T, r, s) - P(S - hS, T, r, s)) / (2 * hS), 1e-8);
    CHECK_NEAR(g.gamma, (P(S + hS, T, r, s) - 2 * P(S, T, r, s) + P(S - hS, T, r, s)) / (hS * hS), 1e-6);
    CHECK_NEAR(g.vega, (P(S, T, r, s + hs) - P(S, T, r, s - hs)) / (2 * hs), 1e-6);
    CHECK_NEAR(g.theta, -(P(S, T + hT, r, s) - P(S, T - hT, r, s)) / (2 * hT), 1e-5);
    CHECK_NEAR(g.rho, (P(S, T, r + hr, s) - P(S, T, r - hr, s)) / (2 * hr), 1e-5);
    auto vega = [&](double S_, double s_) { return bs_greeks(t, S_, K, T, r, q, s_).vega; };
    CHECK_NEAR(g.vanna, (vega(S + hS, s) - vega(S - hS, s)) / (2 * hS), 1e-6);
    CHECK_NEAR(g.volga, (vega(S, s + hs) - vega(S, s - hs)) / (2 * hs), 1e-4);
  }
}

TEST_CASE("pricing/bs: implied vol round-trip across a wide grid") {
  double worst = 0.0;
  int tested = 0;
  for (double T : {1.0 / 365, 0.05, 0.5, 2.0, 10.0})
    for (double m : {0.3, 0.6, 0.9, 1.0, 1.1, 1.5, 3.0})
      for (double s : {0.02, 0.1, 0.25, 0.6, 1.5, 4.0})
        for (OptionType t : {OptionType::Call, OptionType::Put}) {
          const double S = 100, r = 0.03, q = 0.01;
          const double F = S * std::exp((r - q) * T);
          const double K = F * m;
          const double px = bs_price(t, S, K, T, r, q, s);
          // the OTM premium must carry information (not underflowed / rounded away)
          const double otm = bs_price(K > F ? OptionType::Call : OptionType::Put, S, K, T, r, q, s);
          if (otm < 1e-10 * S) continue;
          if (px - std::max(payoff_sign(t) * (F - K), 0.0) * std::exp(-r * T) < 1e-9 * S) continue;
          const double iv = implied_vol(t, px, S, K, T, r, q);
          // Achievable accuracy is limited by the conditioning eps * V / vega.
          const double vega = bs_greeks(t, S, K, T, r, q, s).vega;
          const double cond = 1e-15 * std::max(F, K) / vega;
          worst = std::max(worst, std::fabs(iv - s) / (1e-10 + cond));
          ++tested;
        }
  CHECK(tested > 250);
  CHECK(worst < 1.0);  // within 1e-10 + conditioning bound everywhere
}

TEST_CASE("pricing/bs: implied vol rejects arbitrage-violating prices") {
  CHECK(std::isnan(implied_vol(OptionType::Call, 101.0, 100, 100, 1, 0, 0)));   // > S
  CHECK(std::isnan(implied_vol(OptionType::Call, 4.0, 100, 95, 1, 0, 0)));      // < intrinsic
  CHECK_NEAR(implied_vol(OptionType::Call, 5.0, 100, 95, 1, 0, 0), 0.0, 1e-15);  // = intrinsic
}

TEST_CASE("pricing/bachelier: price, parity and implied normal vol") {
  const double F = 0.03, T = 2.0, sn = 0.008, df = 0.95;
  for (double K : {0.0, 0.02, 0.03, 0.045}) {
    const double c = bachelier_price(OptionType::Call, F, K, T, sn, df);
    const double p = bachelier_price(OptionType::Put, F, K, T, sn, df);
    CHECK_NEAR(c - p, df * (F - K), 1e-15);
    CHECK_NEAR(bachelier_implied_vol(OptionType::Call, c, F, K, T, df), sn, 1e-12);
  }
  // ATM: sigma sqrt(T / 2pi)
  CHECK_NEAR(bachelier_price(OptionType::Call, 1.0, 1.0, 1.0, 0.2), 0.2 / std::sqrt(2 * std::numbers::pi), 1e-15);
}
