#include <cmath>
#include <vector>

#include "qm/pricing/rough_bergomi.hpp"
#include "qm/pricing/sabr.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm::pricing;

TEST_CASE("pricing/sabr: ATM continuity and Hagan/Obloj agreement near ATM") {
  const SabrParams p{0.035, 0.5, -0.25, 0.45};
  const double F = 0.03, T = 2.0;
  for (SabrFormula f : {SabrFormula::Hagan2002, SabrFormula::Obloj2008}) {
    const double atm = sabr_implied_vol(F, F, T, p, f);
    CHECK_NEAR(sabr_implied_vol(F, F * (1 + 1e-7), T, p, f), atm, 1e-7);
    CHECK_NEAR(sabr_implied_vol(F, F * (1 - 1e-7), T, p, f), atm, 1e-7);
  }
  for (double m : {0.9, 1.0, 1.1})
    CHECK_NEAR(sabr_implied_vol(F, F * m, T, p, SabrFormula::Hagan2002),
               sabr_implied_vol(F, F * m, T, p, SabrFormula::Obloj2008), 2e-3);
  // beta = 1, nu -> 0: lognormal model with constant vol alpha
  const SabrParams bs{0.2, 1.0, 0.0, 1e-8};
  for (double K : {0.5, 1.0, 2.0}) CHECK_NEAR(sabr_implied_vol(1.0, K, 1.0, bs), 0.2, 1e-9);
  // negative rho produces a downward skew
  CHECK(sabr_implied_vol(F, 0.8 * F, T, p) > sabr_implied_vol(F, 1.2 * F, T, p));
}

TEST_CASE("pricing/sabr: calibration recovers parameters") {
  const SabrParams truth{0.04, 0.5, -0.35, 0.6};
  const double F = 0.025, T = 1.5;
  std::vector<SabrQuote> qs;
  for (double m : {0.5, 0.65, 0.8, 0.9, 1.0, 1.1, 1.25, 1.5, 2.0})
    qs.push_back({F * m, sabr_implied_vol(F, F * m, T, truth)});
  const auto cal = calibrate_sabr(F, T, 0.5, qs);
  CHECK(cal.rmse_vol < 1e-8);
  CHECK_NEAR(cal.params.alpha, truth.alpha, 1e-5);
  CHECK_NEAR(cal.params.rho, truth.rho, 1e-4);
  CHECK_NEAR(cal.params.nu, truth.nu, 1e-4);
}

TEST_CASE("pricing/rbergomi: hybrid scheme variance, martingale and smile shape") {
  const RoughBergomiParams p{0.07, 1.9, -0.9, 0.0235};
  RoughBergomiOptions o;
  o.steps = 100;
  o.paths = 30000;
  const double T = 1.0;
  const RoughBergomi model(p, T, o);
  // Scheme variance of the Volterra process approximates t^{2H}.
  const auto& v = model.scheme_variance();
  CHECK_NEAR(v.back(), std::pow(T, 2 * p.H), 0.02);
  const auto sim = model.simulate();
  qm::stats::RunningStats st;
  for (double s : sim.ST) st.push(s);
  CHECK(std::fabs(st.mean() - 1.0) < 4.0 * st.stddev() / std::sqrt(static_cast<double>(st.count())));
  CHECK_NEAR(sim.mean_V.back() / p.xi0, 1.0, 0.05);  // exact compensator: E[V_T] = xi0
  CHECK_NEAR(sim.mean_V[50] / p.xi0, 1.0, 0.05);
  const std::vector<double> ks{-0.2, -0.1, 0.0, 0.1, 0.2};
  const auto iv = model.implied_vols(ks);
  for (double x : iv) CHECK(std::isfinite(x));
  CHECK(iv[0] > iv[1]);
  CHECK(iv[1] > iv[2]);
  CHECK(iv[2] > iv[3]);
  // ATM implied vol is close to sqrt(xi0) (slightly below for rho < 0)
  CHECK_NEAR(iv[2], std::sqrt(p.xi0), 0.03);
}

TEST_CASE("pricing/rbergomi: rough ATM skew explodes as T -> 0 (power law ~ T^{H-1/2})") {
  const RoughBergomiParams p{0.1, 1.5, -0.7, 0.04};
  auto skew = [&](double T) {
    RoughBergomiOptions o;
    o.steps = 64;
    o.paths = 30000;
    const RoughBergomi m(p, T, o);
    const double h = 0.05 * std::sqrt(p.xi0 * T);
    const auto iv = m.implied_vols({-h, h});
    return (iv[1] - iv[0]) / (2 * h);
  };
  const double s_short = skew(0.05), s_long = skew(1.0);
  CHECK(s_short < 0.0);
  CHECK(s_long < 0.0);
  // ratio ~ (0.05)^{H - 1/2} = 3.3; require clearly steeper at the short end
  CHECK(s_short / s_long > 2.0);
}
