#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"
#include "qm/math/optimize.hpp"
#include "qm/math/special.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::math;

TEST_CASE("math/special: normal cdf and inverse round-trip") {
  CHECK_NEAR(norm_cdf(0.0), 0.5, 1e-16);
  CHECK_NEAR(norm_cdf(1.959963984540054), 0.975, 1e-14);
  for (double p : {1e-12, 1e-6, 0.01, 0.2, 0.5, 0.7, 0.99, 1 - 1e-9}) {
    CHECK_REL(norm_cdf(inv_norm_cdf(p)), p, 1e-12);
  }
  CHECK_NEAR(inv_norm_cdf(0.975), 1.959963984540054, 1e-12);
}

TEST_CASE("math/special: student-t and chi-square cdf") {
  CHECK_NEAR(student_t_cdf(0.0, 5.0), 0.5, 1e-14);
  CHECK_NEAR(student_t_cdf(2.570581835636314, 5.0), 0.975, 1e-10);  // t_{0.975,5}
  CHECK_NEAR(chi2_cdf(3.841458820694124, 1.0), 0.95, 1e-10);
  CHECK_NEAR(chi2_cdf(18.307038053275146, 10.0), 0.95, 1e-10);
}

TEST_CASE("math/linalg: cholesky, LU, inverse") {
  Matrix A{{4, 12, -16}, {12, 37, -43}, {-16, -43, 98}};
  auto L = cholesky(A);
  REQUIRE(L.has_value());
  CHECK_NEAR((*L)(0, 0), 2.0, 1e-14);
  CHECK_NEAR((*L)(1, 0), 6.0, 1e-14);
  CHECK_NEAR((*L)(2, 2), 3.0, 1e-14);
  Vector b{1, 2, 3};
  Vector x1 = cholesky_solve(*L, b), x2 = solve(A, b);
  for (int i = 0; i < 3; ++i) CHECK_NEAR(x1[i], x2[i], 1e-10);
  Matrix I = A * inverse(A);
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) CHECK_NEAR(I(i, j), i == j ? 1.0 : 0.0, 1e-10);
  CHECK_NEAR(lu_decompose(A).determinant(), 36.0, 1e-9);
}

TEST_CASE("math/linalg: symmetric eigen decomposition") {
  Matrix A{{2, -1, 0}, {-1, 2, -1}, {0, -1, 2}};
  auto e = eigen_sym(A);
  CHECK_NEAR(e.values[0], 2 + std::sqrt(2.0), 1e-12);
  CHECK_NEAR(e.values[1], 2.0, 1e-12);
  CHECK_NEAR(e.values[2], 2 - std::sqrt(2.0), 1e-12);
  // A v = lambda v
  for (int k = 0; k < 3; ++k) {
    Vector v = e.vectors.col(k);
    Vector Av = A * v;
    for (int i = 0; i < 3; ++i) CHECK_NEAR(Av[i], e.values[k] * v[i], 1e-11);
  }
}

TEST_CASE("math/linalg: householder least squares") {
  // y = 1 + 2x exactly
  Matrix X(5, 2);
  Vector y(5);
  for (int i = 0; i < 5; ++i) X(i, 0) = 1.0, X(i, 1) = i, y[i] = 1.0 + 2.0 * i;
  Vector beta = lstsq(X, y);
  CHECK_NEAR(beta[0], 1.0, 1e-12);
  CHECK_NEAR(beta[1], 2.0, 1e-12);
}

TEST_CASE("math/optimize: brent, golden, nelder-mead, LM") {
  CHECK_NEAR(brent_root([](double x) { return x * x - 2.0; }, 0.0, 2.0), std::sqrt(2.0), 1e-12);
  CHECK_NEAR(golden_section_min([](double x) { return (x - 1.3) * (x - 1.3); }, -5, 5), 1.3, 1e-7);
  auto rosen = [](const Vector& v) {
    return 100 * std::pow(v[1] - v[0] * v[0], 2) + std::pow(1 - v[0], 2);
  };
  auto nm = nelder_mead(rosen, {-1.2, 1.0}, 0.5, 1e-14, 20000);
  CHECK_NEAR(nm.x[0], 1.0, 1e-4);
  CHECK_NEAR(nm.x[1], 1.0, 1e-4);
  // Fit y = a*exp(b*t)
  Vector t, y;
  for (int i = 0; i < 20; ++i) t.push_back(0.1 * i), y.push_back(2.5 * std::exp(-1.3 * 0.1 * i));
  auto res = levenberg_marquardt(
      [&](const Vector& p) {
        Vector r(t.size());
        for (std::size_t i = 0; i < t.size(); ++i) r[i] = p[0] * std::exp(p[1] * t[i]) - y[i];
        return r;
      },
      {1.0, 0.0});
  CHECK_NEAR(res.x[0], 2.5, 1e-6);
  CHECK_NEAR(res.x[1], -1.3, 1e-6);
}

TEST_CASE("core/rng: moments of uniform, normal, poisson") {
  Rng rng(42);
  stats::RunningStats u, z, p_small, p_large;
  for (int i = 0; i < 200000; ++i) {
    u.push(rng.uniform());
    z.push(rng.normal());
    p_small.push(static_cast<double>(rng.poisson(3.0)));
    p_large.push(static_cast<double>(rng.poisson(50.0)));
  }
  CHECK_NEAR(u.mean(), 0.5, 5e-3);
  CHECK_NEAR(u.variance(), 1.0 / 12.0, 2e-3);
  CHECK_NEAR(z.mean(), 0.0, 1e-2);
  CHECK_NEAR(z.variance(), 1.0, 1e-2);
  CHECK_NEAR(z.excess_kurtosis(), 0.0, 5e-2);
  CHECK_NEAR(p_small.mean(), 3.0, 3e-2);
  CHECK_NEAR(p_small.variance(), 3.0, 6e-2);
  CHECK_NEAR(p_large.mean(), 50.0, 0.1);
  CHECK_NEAR(p_large.variance(), 50.0, 1.0);
  Rng a(7), b(7);
  b.jump();
  CHECK(a.next() != b.next());
}

TEST_CASE("stats/descriptive: batch vs streaming agree") {
  Rng rng(1);
  std::vector<double> x;
  stats::RunningStats rs;
  for (int i = 0; i < 5000; ++i) {
    double v = rng.normal() + 0.3 * rng.exponential(1.0);
    x.push_back(v);
    rs.push(v);
  }
  CHECK_NEAR(stats::mean(x), rs.mean(), 1e-12);
  CHECK_NEAR(stats::variance(x), rs.variance(), 1e-10);
  CHECK_NEAR(stats::skewness(x), rs.skewness(), 1e-9);
  CHECK_NEAR(stats::excess_kurtosis(x), rs.excess_kurtosis(), 1e-8);
  CHECK_NEAR(stats::quantile({1, 2, 3, 4}, 0.5), 2.5, 1e-15);
}
