// Econometrics tests. Reference values marked [statsmodels] / [arch] were
// produced by statsmodels 0.15 / arch 9.0 on exactly the same simulated data
// (generated below with the project RNG and exported to CSV at 6 significant
// digits, hence the 1e-4-level tolerances).

#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/stats/mean_reversion.hpp"
#include "qm/stats/regression.hpp"
#include "qm/stats/unit_root.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::stats;

namespace {
struct RefData {
  Vector rw, ar, x, y, z, logp;
};

RefData make_ref_data() {
  Rng rng(777);
  const int n = 600;
  RefData d;
  d.rw.resize(n), d.ar.resize(n), d.x.resize(n), d.y.resize(n), d.z.resize(n);
  double a = 0, b = 0, xx = 0, s = 0, zz = 0;
  for (int t = 0; t < n; ++t) {
    a += rng.normal();
    d.rw[t] = a;
    b = 0.6 * b + rng.normal();
    d.ar[t] = b + 0.01 * t;
    xx += rng.normal();
    s = 0.7 * s + rng.normal();
    d.x[t] = xx;
    d.y[t] = 2.0 + 1.3 * xx + s;
    zz += rng.normal();
    d.z[t] = zz + 0.5 * xx;
  }
  d.logp.resize(n);
  double c = 4.0;
  for (int t = 0; t < n; ++t) {
    c += 0.01 * rng.normal() * (1 + (t % 50 == 0));
    d.logp[t] = c;
  }
  return d;
}
}  // namespace

TEST_CASE("stats/ols: exact fit, R^2 and information criteria") {
  Matrix X(50, 2);
  Vector y(50);
  Rng rng(3);
  for (int i = 0; i < 50; ++i) {
    X(i, 0) = 1.0;
    X(i, 1) = i * 0.1;
    y[i] = 0.5 - 1.5 * X(i, 1) + 0.01 * rng.normal();
  }
  const OLSResult r = ols(X, y);
  CHECK_NEAR(r.beta[0], 0.5, 0.01);
  CHECK_NEAR(r.beta[1], -1.5, 0.005);
  CHECK(r.r2 > 0.999);
  CHECK(r.bic > r.aic);  // ln(50) > 2
  CHECK_NEAR(r.tstat[1], r.beta[1] / r.se[1], 1e-12);
}

TEST_CASE("stats/ols: Newey-West and HC0 match statsmodels") {
  const RefData d = make_ref_data();
  Matrix X(d.x.size(), 2);
  for (std::size_t t = 0; t < d.x.size(); ++t) X(t, 0) = 1.0, X(t, 1) = d.x[t];
  const OLSResult nw = ols(X, d.y, CovType::NeweyWest, 5);
  const OLSResult hc = ols(X, d.y, CovType::HC0);
  const OLSResult cl = ols(X, d.y, CovType::Classic);
  CHECK_NEAR(nw.se[0], 0.21158305, 2e-4);  // [statsmodels] HAC maxlags=5
  CHECK_NEAR(nw.se[1], 0.00924, 2e-5);
  CHECK_NEAR(hc.se[0], 0.12068324, 2e-4);  // [statsmodels] HC0
  CHECK_NEAR(hc.se[1], 0.00535723, 2e-5);
  // AR(0.7) errors: HAC standard errors must exceed the iid ones.
  CHECK(nw.se[1] > 1.3 * cl.se[1]);
  CHECK_EQ(newey_west_default_lags(600), 5);
}

TEST_CASE("stats/adf: MacKinnon tables reproduce 5% quantiles") {
  // Asymptotic 5% critical value must map back to p ~= 0.05 for every surface.
  for (int n = 1; n <= 6; ++n) {
    const CriticalValues c = mackinnon_crit(Trend::Constant, n, 1000000);
    CHECK_NEAR(mackinnon_pvalue(c.cv5, Trend::Constant, n), 0.05, 2e-3);
    CHECK_NEAR(mackinnon_pvalue(c.cv1, Trend::Constant, n), 0.01, 1e-3);
    const CriticalValues ct = mackinnon_crit(Trend::ConstantTrend, n, 1000000);
    CHECK_NEAR(mackinnon_pvalue(ct.cv5, Trend::ConstantTrend, n), 0.05, 2e-3);
  }
  CHECK_NEAR(mackinnon_crit(Trend::Constant, 1, 100).cv5, -2.8909, 1e-4);
  // [statsmodels] mackinnonp
  CHECK_NEAR(mackinnon_pvalue(-3.0, Trend::Constant, 1), 0.03489, 1e-5);
  CHECK_NEAR(mackinnon_pvalue(-1.0, Trend::Constant, 1), 0.75326, 1e-5);
  CHECK_NEAR(mackinnon_pvalue(-2.5, Trend::Constant, 4), 0.67483, 1e-5);
  CHECK_NEAR(mackinnon_pvalue(-3.0, Trend::ConstantTrend, 3), 0.42990, 1e-5);
  CHECK_NEAR(mackinnon_pvalue(-1.0, Trend::ConstantTrend, 6), 0.99982, 1e-5);
  CHECK_NEAR(mackinnon_pvalue(-2.5, Trend::None, 1), 0.01200, 1e-5);
}

TEST_CASE("stats/adf: matches statsmodels adfuller") {
  const RefData d = make_ref_data();
  ADFResult r = adf_test(d.rw, Trend::Constant);  // [statsmodels] autolag='AIC'
  CHECK_NEAR(r.stat, -2.209345, 1e-4);
  CHECK_NEAR(r.pvalue, 0.202871, 1e-4);
  CHECK_EQ(r.lags, 1);
  CHECK_EQ(r.nobs, std::size_t{598});
  CHECK_NEAR(r.crit.cv5, -2.86639, 1e-5);
  CHECK(!r.reject());

  r = adf_test(d.rw, Trend::ConstantTrend, -1, LagSelection::BIC);
  CHECK_NEAR(r.stat, -2.555767, 1e-4);
  CHECK_NEAR(r.pvalue, 0.300664, 1e-4);
  CHECK_NEAR(r.crit.cv1, -3.97399, 1e-5);

  r = adf_test(d.ar, Trend::ConstantTrend);
  CHECK_NEAR(r.stat, -12.720721, 1e-4);
  CHECK_EQ(r.lags, 0);
  CHECK(r.reject(0.01));

  r = adf_test(d.ar, Trend::Constant, 4, LagSelection::Fixed);
  CHECK_NEAR(r.stat, -3.531261, 1e-4);
  CHECK_NEAR(r.pvalue, 0.007220, 1e-5);
  CHECK_EQ(r.nobs, std::size_t{595});

  r = adf_test(d.rw, Trend::None);
  CHECK_NEAR(r.stat, -2.128973, 1e-4);
  CHECK_NEAR(r.pvalue, 0.031902, 1e-5);
}

TEST_CASE("stats/adf: size and power on fresh simulations") {
  Rng rng(2024);
  int rw_rejects = 0, ar_rejects = 0;
  const int trials = 40;
  for (int k = 0; k < trials; ++k) {
    Vector rw(400), ar(400);
    double a = 0, b = 0;
    for (int t = 0; t < 400; ++t) {
      a += rng.normal();
      b = 0.85 * b + rng.normal();
      rw[t] = a;
      ar[t] = b;
    }
    rw_rejects += adf_test(rw).reject() ? 1 : 0;
    ar_rejects += adf_test(ar).reject() ? 1 : 0;
  }
  CHECK(rw_rejects <= 6);           // nominal size 5% -> ~2/40
  CHECK(ar_rejects >= trials - 2);  // phi = 0.85, n = 400: power ~ 1
}

TEST_CASE("stats/coint: Engle-Granger and Johansen match statsmodels") {
  const RefData d = make_ref_data();
  const EngleGrangerResult eg = engle_granger(d.y, {d.x});
  CHECK_NEAR(eg.stat, -10.209931, 1e-4);  // [statsmodels] coint(trend='c')
  CHECK_NEAR(eg.crit.cv1, -3.91481708, 1e-5);
  CHECK_NEAR(eg.crit.cv5, -3.34634952, 1e-5);
  CHECK_NEAR(eg.crit.cv10, -3.05153805, 1e-5);
  CHECK_NEAR(eg.coint_vector[1], 1.3, 0.02);
  CHECK(eg.reject(0.01));
  const EngleGrangerResult eg2 = engle_granger(d.y, {d.x, d.z});
  CHECK_NEAR(eg2.stat, -10.207553, 1e-4);

  // Two independent random walks are not cointegrated.
  const EngleGrangerResult spurious = engle_granger(d.rw, {d.z});
  CHECK(!spurious.reject(0.05));

  const JohansenResult jo = johansen({d.x, d.y, d.z}, 2);  // [statsmodels] coint_johansen(det_order=0, k_ar_diff=2)
  CHECK_NEAR(jo.eigenvalues[0], 0.15972761, 1e-6);
  CHECK_NEAR(jo.eigenvalues[1], 0.0150171, 1e-6);
  CHECK_NEAR(jo.eigenvalues[2], 0.00272516, 1e-6);
  CHECK_NEAR(jo.trace_stat[0], 114.55776338, 1e-3);
  CHECK_NEAR(jo.trace_stat[1], 10.6623517, 1e-3);
  CHECK_NEAR(jo.max_stat[0], 103.89541169, 1e-3);
  CHECK_NEAR(jo.max_stat[1], 9.03320858, 1e-3);
  CHECK_EQ(jo.rank_trace(), 1);
  CHECK_EQ(jo.rank_max(), 1);
  CHECK_NEAR(jo.trace_crit[0].cv5, 29.7961, 1e-9);
  // beta' S11 beta = I normalisation => the first vector is proportional to (-1.3, 1, 0)
  const double ratio = jo.eigenvectors(0, 0) / jo.eigenvectors(1, 0);
  CHECK_NEAR(ratio, -1.3, 0.05);
}

TEST_CASE("stats/variance-ratio: matches arch VarianceRatio") {
  const RefData d = make_ref_data();
  const double ref_vr[] = {0.960987, 0.864501, 0.932208};
  const double ref_z[] = {-0.954834, -1.513663, -0.491405};
  const double ref_zr[] = {-0.871238, -1.407490, -0.472446};
  const int qs[] = {2, 5, 10};
  for (int i = 0; i < 3; ++i) {
    const VarianceRatioResult v = variance_ratio(d.logp, qs[i]);
    CHECK_NEAR(v.vr, ref_vr[i], 1e-4);
    CHECK_NEAR(v.z, ref_z[i], 2e-3);
    CHECK_NEAR(v.z_robust, ref_zr[i], 2e-3);
  }
  // Mean-reverting prices: VR well below one and strongly significant.
  Vector p(2000);
  double x = 0.0;
  Rng rng(5);
  for (auto& v : p) v = (x = 0.5 * x + rng.normal());
  const VarianceRatioResult mr = variance_ratio(p, 4);
  CHECK(mr.vr < 0.5);
  CHECK(mr.pvalue < 1e-6);
}

TEST_CASE("stats/hurst: R/S and DFA exponents") {
  Rng rng(11);
  Vector wn(8192), rw(8192), ar(8192);
  double c = 0.0, a = 0.0, prev = 0.0;
  for (std::size_t i = 0; i < wn.size(); ++i) {
    wn[i] = rng.normal();
    rw[i] = (c += wn[i]);
    a = 0.5 * a + rng.normal();  // stationary level -> anti-persistent increments
    ar[i] = a - prev;
    prev = a;
  }
  CHECK_NEAR(hurst_rs(wn), 0.5, 0.06);
  CHECK_NEAR(dfa_exponent(wn), 0.5, 0.06);
  CHECK_NEAR(dfa_exponent(rw), 1.5, 0.08);
  CHECK(dfa_exponent(ar) < 0.15);
  CHECK(hurst_rs(ar) < 0.25);
}

TEST_CASE("stats/ou: exact MLE recovers parameters") {
  Rng rng(17);
  const double theta = 3.0, mu = 1.5, sigma = 0.4, dt = 1.0 / 252.0;
  const double b = std::exp(-theta * dt), sd = sigma * std::sqrt((1 - b * b) / (2 * theta));
  Vector x(50000);
  double v = mu;
  for (auto& e : x) e = (v = mu + b * (v - mu) + sd * rng.normal());
  const OUParams p = fit_ou(x, dt);
  REQUIRE(p.valid);
  CHECK_NEAR(p.theta, theta, 0.5);
  CHECK_NEAR(p.mu, mu, 0.03);
  CHECK_NEAR(p.sigma, sigma, 0.005);
  CHECK_NEAR(p.half_life, std::log(2.0) / theta, 0.05);
  CHECK_NEAR(p.sigma_eq, sigma / std::sqrt(2 * theta), 0.02);
  // A random walk yields an invalid (b >= 1) or extremely slow fit.
  Vector rw(2000);
  double c = 0;
  for (auto& e : rw) e = (c += rng.normal());
  const OUParams q = fit_ou(rw);
  CHECK(!q.valid || q.half_life > 50.0);
}
