#pragma once
// Gauss-Legendre quadrature (nodes by Newton iteration on P_n) and a composite rule.

#include <cmath>
#include <numbers>
#include <vector>

namespace qm::pricing {

struct GaussLegendre {
  std::vector<double> x, w;  // nodes / weights on [-1, 1]

  explicit GaussLegendre(int n) : x(static_cast<std::size_t>(n)), w(static_cast<std::size_t>(n)) {
    const int m = (n + 1) / 2;
    for (int i = 1; i <= m; ++i) {
      double z = std::cos(std::numbers::pi * (i - 0.25) / (n + 0.5));
      double z1, pp;
      do {
        double p1 = 1.0, p2 = 0.0;
        for (int j = 1; j <= n; ++j) {
          const double p3 = p2;
          p2 = p1;
          p1 = ((2.0 * j - 1.0) * z * p2 - (j - 1.0) * p3) / j;
        }
        pp = n * (z * p1 - p2) / (z * z - 1.0);
        z1 = z;
        z = z1 - p1 / pp;
      } while (std::fabs(z - z1) > 1e-15);
      const auto lo = static_cast<std::size_t>(i - 1), hi = static_cast<std::size_t>(n - i);
      x[lo] = -z;
      x[hi] = z;
      w[lo] = w[hi] = 2.0 / ((1.0 - z * z) * pp * pp);
    }
  }

  template <class F>
  double integrate(F&& f, double a, double b) const {
    const double c = 0.5 * (b - a), d = 0.5 * (b + a);
    double s = 0.0;
    for (std::size_t k = 0; k < x.size(); ++k) s += w[k] * f(c * x[k] + d);
    return c * s;
  }
};

/// Composite 8-point Gauss-Legendre over `panels` equal sub-intervals.
template <class F>
double gauss_legendre_composite(F&& f, double a, double b, int panels, int order = 8) {
  static const GaussLegendre gl8(8);
  const GaussLegendre custom(order == 8 ? 1 : order);
  const GaussLegendre& gl = order == 8 ? gl8 : custom;
  const double h = (b - a) / panels;
  double s = 0.0;
  for (int k = 0; k < panels; ++k) s += gl.integrate(f, a + k * h, a + (k + 1) * h);
  return s;
}

}  // namespace qm::pricing
