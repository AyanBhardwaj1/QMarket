// Portfolio-risk tests. [sklearn] / [reference] values come from
// scikit-learn 1.10 LedoitWolf, Wolf's covCor.m translated to NumPy, SciPy
// single linkage + López de Prado's HRP code, and SciPy optimisers.

#include <cmath>
#include <numeric>

#include "qm/core/rng.hpp"
#include "qm/risk/covariance.hpp"
#include "qm/risk/portfolio.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::risk;

namespace {
// Same generator as the validation harness (one-factor model, heterogeneous vols).
Matrix one_factor_panel() {
  Rng rng(777);
  for (int i = 0; i < 3600; ++i) rng.normal();
  // skip the two GARCH simulations of the harness (3500 normals each)
  for (int i = 0; i < 7000; ++i) rng.normal();
  const int T = 120, N = 40;
  Matrix R(T, N);
  for (int t = 0; t < T; ++t) {
    const double m = rng.normal();
    for (int i = 0; i < N; ++i) R(t, i) = 0.01 * (0.6 * m + rng.normal()) * (1 + 0.02 * i);
  }
  return R;
}

Matrix two_block_panel() {
  Rng rng(99);
  const int T = 500, N = 12;
  Matrix R(T, N);
  for (int t = 0; t < T; ++t) {
    const double m = rng.normal(), g1 = rng.normal(), g2 = rng.normal();
    for (int i = 0; i < N; ++i)
      R(t, i) = 0.01 * (0.4 * m + (i < 6 ? 0.7 * g1 : 0.7 * g2) + (0.5 + 0.1 * i) * rng.normal());
  }
  return R;
}
}  // namespace

TEST_CASE("risk/covariance: Ledoit-Wolf identity target matches sklearn") {
  const Matrix R = one_factor_panel();
  const ShrinkageResult lw = ledoit_wolf_identity(R);
  CHECK_NEAR(lw.intensity, 0.10372023, 1e-7);  // [sklearn] LedoitWolf().shrinkage_
  CHECK_REL(lw.cov(0, 0), 0.0001526043216, 1e-8);
  CHECK_REL(lw.cov(0, 1), 3.596346234e-05, 1e-8);
  CHECK(lw.intensity >= 0 && lw.intensity <= 1);
  // Shrinkage improves conditioning (N/T = 1/3).
  CHECK(condition_number(lw.cov) < condition_number(sample_covariance(R)));
}

TEST_CASE("risk/covariance: Ledoit-Wolf constant-correlation target") {
  const Matrix R = one_factor_panel();
  const ShrinkageResult cc = ledoit_wolf_constant_correlation(R);
  // [reference] covCor.m: kappa/T = 1.142 -> clipped to 1 (target is the true model here)
  CHECK_NEAR(cc.intensity, 1.0, 1e-12);
  CHECK_REL(cc.cov(0, 1), 4.046609309e-05, 1e-8);
  // On an unstructured panel the intensity is interior.
  Rng rng(4);
  Matrix X(300, 10);
  for (std::size_t t = 0; t < 300; ++t)
    for (std::size_t i = 0; i < 10; ++i) X(t, i) = rng.normal() * (1.0 + static_cast<double>(i)) + (i > 0 ? X(t, i - 1) : 0.0);
  const ShrinkageResult c2 = ledoit_wolf_constant_correlation(X);
  CHECK(c2.intensity > 0.0 && c2.intensity < 1.0);
}

TEST_CASE("risk/covariance: Marchenko-Pastur denoising") {
  // Pure noise: no eigenvalue survives, denoised correlation ~ identity.
  Rng rng(21);
  const std::size_t T = 400, N = 100;
  Matrix X(T, N);
  for (std::size_t t = 0; t < T; ++t)
    for (std::size_t i = 0; i < N; ++i) X(t, i) = rng.normal();
  DenoiseResult d = marchenko_pastur_denoise(X, 1.0);
  CHECK(d.n_signal <= 1);
  CHECK_NEAR(d.lambda_plus, std::pow(1 + std::sqrt(0.25), 2), 1e-12);
  const Matrix C = cov_to_corr(d.cov);
  double off = 0.0;
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j)
      if (i != j) off = std::max(off, std::fabs(C(i, j)));
  CHECK(off < 0.05);
  // One strong factor: exactly one signal eigenvalue kept.
  for (std::size_t t = 0; t < T; ++t) {
    const double m = rng.normal();
    for (std::size_t i = 0; i < N; ++i) X(t, i) += 0.8 * m;
  }
  d = marchenko_pastur_denoise(X);
  CHECK_EQ(d.n_signal, std::size_t{1});
  CHECK(condition_number(d.cov) < condition_number(sample_covariance(X)));
}

TEST_CASE("risk/portfolio: HRP reproduces the reference implementation") {
  const Matrix S = sample_covariance(two_block_panel());
  const HRPResult h = hierarchical_risk_parity(S);
  const std::size_t ref_order[] = {5, 4, 2, 3, 0, 1, 10, 8, 11, 9, 6, 7};
  const double ref_w[] = {0.096813, 0.081358, 0.106652, 0.109384, 0.073675, 0.104101,
                          0.080519, 0.068705, 0.078398, 0.068115, 0.075730, 0.056550};
  REQUIRE(h.order.size() == 12);
  for (int i = 0; i < 12; ++i) {
    CHECK_EQ(h.order[i], ref_order[i]);
    CHECK_NEAR(h.weights[i], ref_w[i], 1e-6);
  }
  CHECK_NEAR(std::accumulate(h.weights.begin(), h.weights.end(), 0.0), 1.0, 1e-12);
  CHECK_EQ(h.linkage.size(), std::size_t{11});
  CHECK_EQ(h.linkage.back().size, std::size_t{12});
  for (double w : h.weights) CHECK(w > 0);
}

TEST_CASE("risk/portfolio: ERC equalises risk contributions") {
  const Matrix S = sample_covariance(two_block_panel());
  const Vector w = risk_parity(S);
  const double ref[] = {0.094814, 0.088391, 0.097401, 0.084831, 0.084635, 0.085997,
                        0.088157, 0.074868, 0.086575, 0.069371, 0.077059, 0.067901};
  for (int i = 0; i < 12; ++i) CHECK_NEAR(w[i], ref[i], 2e-6);  // [reference] SciPy L-BFGS-B on Spinu's objective
  const Vector rc = risk_contributions(w, S);
  const double vol = portfolio_vol(w, S);
  for (double c : rc) CHECK_NEAR(c / vol, 1.0 / 12.0, 1e-9);
  // Risk budgets: 2:1 budget split is honoured.
  Vector b(12, 1.0);
  b[0] = 2.0;
  const Vector wb = risk_parity(S, b);
  const Vector rcb = risk_contributions(wb, S);
  CHECK_NEAR(rcb[0] / rcb[1], 2.0, 1e-7);
}

TEST_CASE("risk/portfolio: minimum variance, long-only and simplex projection") {
  const Matrix S = sample_covariance(two_block_panel());
  const Vector mv = min_variance(S);
  CHECK_NEAR(std::accumulate(mv.begin(), mv.end(), 0.0), 1.0, 1e-12);
  // First-order condition: Sigma w proportional to 1.
  const Vector g = S * mv;
  for (double v : g) CHECK_REL(v, g[0], 1e-9);
  const Vector lo = min_variance_long_only(S);
  const double ref[] = {0.199012, 0.0701, 0.180835, 0.034105, 0.050424, 0.057096,
                        0.132324, 0.0462, 0.107326, 0.02501, 0.074438, 0.023132};
  for (int i = 0; i < 12; ++i) CHECK_NEAR(lo[i], ref[i], 2e-5);  // [reference] SciPy SLSQP
  CHECK(portfolio_variance(lo, S) >= portfolio_variance(mv, S) - 1e-15);
  CHECK(portfolio_variance(lo, S) <= portfolio_variance(risk_parity(S), S));
  // Projection onto the simplex.
  const Vector p = project_simplex({0.5, 1.5, -0.3});
  CHECK_NEAR(p[0], 0.0, 1e-15);
  CHECK_NEAR(p[1], 1.0, 1e-15);
  CHECK_NEAR(p[2], 0.0, 1e-15);
  const Vector q = project_simplex({0.4, 0.4, 0.4});
  for (double v : q) CHECK_NEAR(v, 1.0 / 3.0, 1e-15);
  // Inverse vol on a diagonal matrix.
  const Vector iv = inverse_volatility(math::Matrix::diag({1.0, 4.0}));
  CHECK_NEAR(iv[0], 2.0 / 3.0, 1e-15);
}
