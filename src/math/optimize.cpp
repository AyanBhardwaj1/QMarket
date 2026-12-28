#include "qm/math/optimize.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace qm::math {

double brent_root(const ScalarFn& f, double a, double b, double tol, int max_iter) {
  double fa = f(a), fb = f(b);
  if (fa == 0.0) return a;
  if (fb == 0.0) return b;
  if ((fa > 0) == (fb > 0)) throw std::domain_error("brent_root: root not bracketed");
  double c = b, fc = fb, d = b - a, e = d;
  constexpr double eps = std::numeric_limits<double>::epsilon();
  for (int it = 0; it < max_iter; ++it) {
    if ((fb > 0 && fc > 0) || (fb < 0 && fc < 0)) {
      c = a;
      fc = fa;
      e = d = b - a;
    }
    if (std::fabs(fc) < std::fabs(fb)) {
      a = b, b = c, c = a;
      fa = fb, fb = fc, fc = fa;
    }
    const double tol1 = 2.0 * eps * std::fabs(b) + 0.5 * tol;
    const double xm = 0.5 * (c - b);
    if (std::fabs(xm) <= tol1 || fb == 0.0) return b;
    if (std::fabs(e) >= tol1 && std::fabs(fa) > std::fabs(fb)) {
      const double s = fb / fa;
      double p, q;
      if (a == c) {
        p = 2.0 * xm * s;
        q = 1.0 - s;
      } else {
        const double qq = fa / fc, r = fb / fc;
        p = s * (2.0 * xm * qq * (qq - r) - (b - a) * (r - 1.0));
        q = (qq - 1.0) * (r - 1.0) * (s - 1.0);
      }
      if (p > 0) q = -q;
      p = std::fabs(p);
      const double min1 = 3.0 * xm * q - std::fabs(tol1 * q);
      const double min2 = std::fabs(e * q);
      if (2.0 * p < std::min(min1, min2)) {
        e = d;
        d = p / q;
      } else {
        d = xm;
        e = d;
      }
    } else {
      d = xm;
      e = d;
    }
    a = b;
    fa = fb;
    b += std::fabs(d) > tol1 ? d : std::copysign(tol1, xm);
    fb = f(b);
  }
  return b;
}

double newton_bracketed(const ScalarFn& f, const ScalarFn& df, double x0, double lo, double hi,
                        double tol, int max_iter) {
  double x = std::clamp(x0, lo, hi);
  for (int it = 0; it < max_iter; ++it) {
    const double fx = f(x);
    if (std::fabs(fx) < tol) return x;
    if (fx > 0) hi = std::min(hi, x);  // assumes increasing f on the bracket
    else lo = std::max(lo, x);
    const double d = df(x);
    double xn = (d != 0.0 && std::isfinite(d)) ? x - fx / d : 0.5 * (lo + hi);
    if (!(xn > lo && xn < hi)) xn = 0.5 * (lo + hi);
    if (std::fabs(xn - x) < tol * std::max(1.0, std::fabs(x))) return xn;
    x = xn;
  }
  return x;
}

double golden_section_min(const ScalarFn& f, double a, double b, double tol) {
  constexpr double invphi = 0.6180339887498948482;
  double c = b - invphi * (b - a), d = a + invphi * (b - a);
  double fc = f(c), fd = f(d);
  while (std::fabs(b - a) > tol * (1.0 + std::fabs(a) + std::fabs(b))) {
    if (fc < fd) {
      b = d, d = c, fd = fc;
      c = b - invphi * (b - a);
      fc = f(c);
    } else {
      a = c, c = d, fc = fd;
      d = a + invphi * (b - a);
      fd = f(d);
    }
  }
  return 0.5 * (a + b);
}

OptResult nelder_mead(const ObjectiveFn& f, const Vector& x0, double step, double tol, int max_iter) {
  const std::size_t n = x0.size();
  const double dn = static_cast<double>(n);
  // Gao & Han (2012) dimension-adaptive parameters.
  const double alpha = 1.0;
  const double beta = n > 2 ? 1.0 + 2.0 / dn : 2.0;
  const double gamma = n > 2 ? 0.75 - 1.0 / (2.0 * dn) : 0.5;
  const double delta = n > 2 ? 1.0 - 1.0 / dn : 0.5;

  std::vector<Vector> s(n + 1, x0);
  std::vector<double> fs(n + 1);
  for (std::size_t i = 0; i < n; ++i) s[i + 1][i] += (x0[i] != 0.0 ? step * std::fabs(x0[i]) : step);
  for (std::size_t i = 0; i <= n; ++i) fs[i] = f(s[i]);

  std::vector<std::size_t> idx(n + 1);
  OptResult res;
  int it = 0;
  for (; it < max_iter; ++it) {
    std::iota(idx.begin(), idx.end(), std::size_t{0});
    std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return fs[a] < fs[b]; });
    const std::size_t best = idx[0], worst = idx[n], second = idx[n - 1];
    if (std::fabs(fs[worst] - fs[best]) <= tol * (std::fabs(fs[best]) + 1e-300) + 1e-300) {
      res.converged = true;
      break;
    }
    Vector centroid(n, 0.0);
    for (std::size_t k = 0; k < n; ++k)
      for (std::size_t j = 0; j < n; ++j) centroid[j] += s[idx[k]][j] / dn;
    auto along = [&](double t) {
      Vector p(n);
      for (std::size_t j = 0; j < n; ++j) p[j] = centroid[j] + t * (s[worst][j] - centroid[j]);
      return p;
    };
    Vector xr = along(-alpha);
    const double fr = f(xr);
    if (fr < fs[best]) {
      Vector xe = along(-alpha * beta);
      const double fe = f(xe);
      if (fe < fr) s[worst] = std::move(xe), fs[worst] = fe;
      else s[worst] = std::move(xr), fs[worst] = fr;
    } else if (fr < fs[second]) {
      s[worst] = std::move(xr), fs[worst] = fr;
    } else {
      const bool outside = fr < fs[worst];
      Vector xc = along(outside ? -alpha * gamma : gamma);
      const double fc = f(xc);
      if (fc < std::min(fr, fs[worst])) {
        s[worst] = std::move(xc), fs[worst] = fc;
      } else {
        for (std::size_t k = 1; k <= n; ++k) {
          auto& p = s[idx[k]];
          for (std::size_t j = 0; j < n; ++j) p[j] = s[best][j] + delta * (p[j] - s[best][j]);
          fs[idx[k]] = f(p);
        }
      }
    }
  }
  const auto bi = static_cast<std::size_t>(std::min_element(fs.begin(), fs.end()) - fs.begin());
  res.x = s[bi];
  res.fx = fs[bi];
  res.iterations = it;
  return res;
}

namespace {
Vector project(Vector x, const LMOptions& o) {
  for (std::size_t i = 0; i < x.size(); ++i) {
    if (!o.lower.empty()) x[i] = std::max(x[i], o.lower[i]);
    if (!o.upper.empty()) x[i] = std::min(x[i], o.upper[i]);
  }
  return x;
}

Matrix jacobian_boxed(const ResidualFn& r, const Vector& x, const Vector& rx, const LMOptions& o) {
  const std::size_t n = x.size(), m = rx.size();
  Matrix J(m, n);
  Vector xp = x;
  for (std::size_t j = 0; j < n; ++j) {
    double h = o.fd_step * std::max(std::fabs(x[j]), 1e-4);
    if (!o.upper.empty() && x[j] + h > o.upper[j]) h = -h;
    xp[j] = x[j] + h;
    const Vector rp = r(xp);
    for (std::size_t i = 0; i < m; ++i) J(i, j) = (rp[i] - rx[i]) / h;
    xp[j] = x[j];
  }
  return J;
}
}  // namespace

Matrix numerical_jacobian(const ResidualFn& r, const Vector& x, const Vector& rx, double rel_step) {
  LMOptions o;
  o.fd_step = rel_step;
  return jacobian_boxed(r, x, rx, o);
}

OptResult levenberg_marquardt(const ResidualFn& rf, const Vector& x0, const LMOptions& opt) {
  const std::size_t n = x0.size();
  Vector x = project(x0, opt);
  Vector r = rf(x);
  double F = 0.5 * dot(r, r);

  auto normal_eq = [&](const Matrix& J, const Vector& res, Matrix& A, Vector& g) {
    A = J.transpose() * J;
    g = J.transpose() * res;
  };
  Matrix J = jacobian_boxed(rf, x, r, opt), A;
  Vector g;
  normal_eq(J, r, A, g);
  const Vector diag0 = A.diagonal();
  double mu = 1e-3 * *std::max_element(diag0.begin(), diag0.end());
  mu = std::max(mu, 1e-12);
  double nu = 2.0;

  OptResult res;
  int it = 0;
  for (; it < opt.max_iter; ++it) {
    double ginf = 0.0;
    for (double gi : g) ginf = std::max(ginf, std::fabs(gi));
    if (ginf < opt.gtol) {
      res.converged = true;
      break;
    }
    Matrix Am = A;
    for (std::size_t i = 0; i < n; ++i) Am(i, i) += mu * std::max(A(i, i), 1e-12);
    auto L = cholesky(Am);
    if (!L) {
      mu *= nu;
      nu *= 2.0;
      continue;
    }
    Vector negg(n);
    for (std::size_t i = 0; i < n; ++i) negg[i] = -g[i];
    const Vector h = cholesky_solve(*L, negg);
    const Vector xn = project(axpy(1.0, h, x), opt);
    Vector heff(n);
    for (std::size_t i = 0; i < n; ++i) heff[i] = xn[i] - x[i];
    if (norm2(heff) <= opt.xtol * (norm2(x) + opt.xtol)) {
      res.converged = true;
      break;
    }
    const Vector rn = rf(xn);
    const double Fn = 0.5 * dot(rn, rn);
    const Vector Ah = A * heff;
    const double pred = -dot(g, heff) - 0.5 * dot(heff, Ah);
    const double rho = pred > 0 ? (F - Fn) / pred : -1.0;
    if (rho > 0 && std::isfinite(Fn)) {
      const bool small = (F - Fn) <= opt.ftol * F;
      x = xn;
      r = rn;
      F = Fn;
      J = jacobian_boxed(rf, x, r, opt);
      normal_eq(J, r, A, g);
      mu *= std::max(1.0 / 3.0, 1.0 - std::pow(2.0 * rho - 1.0, 3));
      nu = 2.0;
      if (small) {
        res.converged = true;
        ++it;
        break;
      }
    } else {
      mu *= nu;
      nu *= 2.0;
      if (mu > 1e30) break;
    }
  }
  res.x = x;
  res.fx = 2.0 * F;
  res.iterations = it;
  return res;
}

}  // namespace qm::math
