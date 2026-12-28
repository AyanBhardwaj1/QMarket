#include "qm/stats/mean_reversion.hpp"

#include <cmath>
#include <numbers>
#include <stdexcept>

#include "qm/math/special.hpp"

namespace qm::stats {

VarianceRatioResult variance_ratio(const Vector& p, int q) {
  if (q < 2) throw std::invalid_argument("variance_ratio: q must be >= 2");
  const std::size_t nq = p.size() - 1;  // number of one-period returns
  const auto uq = static_cast<std::size_t>(q);
  if (nq < 4 * uq) throw std::invalid_argument("variance_ratio: series too short for q");
  const double T = static_cast<double>(nq), dq = static_cast<double>(q);
  const double mu = (p[nq] - p[0]) / T;

  double sa = 0.0;
  Vector dev(nq);
  for (std::size_t t = 1; t <= nq; ++t) {
    dev[t - 1] = p[t] - p[t - 1] - mu;
    sa += dev[t - 1] * dev[t - 1];
  }
  const double var_a = sa / (T - 1.0);
  double sc = 0.0;
  for (std::size_t t = uq; t <= nq; ++t) {
    const double d = p[t] - p[t - uq] - dq * mu;
    sc += d * d;
  }
  const double m = dq * (T - dq + 1.0) * (1.0 - dq / T);
  const double var_c = sc / m;

  VarianceRatioResult r;
  r.q = q;
  r.vr = var_c / var_a;
  r.z = (r.vr - 1.0) / std::sqrt(2.0 * (2.0 * dq - 1.0) * (dq - 1.0) / (3.0 * dq * T));
  double theta = 0.0;
  for (std::size_t j = 1; j < uq; ++j) {
    double num = 0.0;
    for (std::size_t t = j; t < nq; ++t) num += dev[t] * dev[t] * dev[t - j] * dev[t - j];
    const double delta = T * num / (sa * sa);
    const double w = 2.0 * (dq - static_cast<double>(j)) / dq;
    theta += w * w * delta;
  }
  r.z_robust = std::sqrt(T) * (r.vr - 1.0) / std::sqrt(theta);
  r.pvalue = 2.0 * (1.0 - math::norm_cdf(std::fabs(r.z_robust)));
  return r;
}

namespace {
// Simple OLS slope of y on x.
double slope(const Vector& x, const Vector& y) {
  const double n = static_cast<double>(x.size());
  double mx = 0, my = 0;
  for (std::size_t i = 0; i < x.size(); ++i) mx += x[i], my += y[i];
  mx /= n;
  my /= n;
  double sxy = 0, sxx = 0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    sxy += (x[i] - mx) * (y[i] - my);
    sxx += (x[i] - mx) * (x[i] - mx);
  }
  return sxy / sxx;
}

std::vector<std::size_t> log_windows(std::size_t n, std::size_t min_w) {
  std::vector<std::size_t> w;
  for (double s = static_cast<double>(min_w); s <= static_cast<double>(n) / 4.0; s *= 1.4142135623730951) {
    const auto v = static_cast<std::size_t>(std::round(s));
    if (w.empty() || v != w.back()) w.push_back(v);
  }
  return w;
}

// Expected R/S under iid Gaussian increments (Anis & Lloyd 1976, Peters 1994 correction).
double expected_rs(std::size_t n) {
  const double dn = static_cast<double>(n);
  double sum = 0.0;
  for (std::size_t i = 1; i < n; ++i) sum += std::sqrt((dn - static_cast<double>(i)) / static_cast<double>(i));
  const double front = n <= 340
                           ? std::exp(std::lgamma(0.5 * (dn - 1.0)) - std::lgamma(0.5 * dn)) / std::sqrt(std::numbers::pi)
                           : 1.0 / std::sqrt(0.5 * dn * std::numbers::pi);
  return ((dn - 0.5) / dn) * front * sum;
}
}  // namespace

double hurst_rs(const Vector& x, std::size_t min_window) {
  const std::size_t n = x.size();
  const auto windows = log_windows(n, min_window);
  if (windows.size() < 3) throw std::invalid_argument("hurst_rs: series too short");
  Vector lx, ly;
  for (std::size_t w : windows) {
    const std::size_t blocks = n / w;
    double rs_sum = 0.0;
    std::size_t used = 0;
    for (std::size_t b = 0; b < blocks; ++b) {
      const std::size_t s = b * w;
      double m = 0.0;
      for (std::size_t i = 0; i < w; ++i) m += x[s + i];
      m /= static_cast<double>(w);
      double cum = 0, mn = 0, mx = 0, ss = 0;
      for (std::size_t i = 0; i < w; ++i) {
        const double d = x[s + i] - m;
        cum += d;
        mn = std::min(mn, cum);
        mx = std::max(mx, cum);
        ss += d * d;
      }
      const double sd = std::sqrt(ss / static_cast<double>(w));
      if (sd > 0) {
        rs_sum += (mx - mn) / sd;
        ++used;
      }
    }
    if (!used) continue;
    // Anis-Lloyd correction: H = 0.5 + slope(log(R/S) - log E[R/S]).
    lx.push_back(std::log(static_cast<double>(w)));
    ly.push_back(std::log(rs_sum / static_cast<double>(used)) - std::log(expected_rs(w)));
  }
  return 0.5 + slope(lx, ly);
}

double dfa_exponent(const Vector& x, std::size_t min_window) {
  const std::size_t n = x.size();
  double m = 0.0;
  for (double v : x) m += v;
  m /= static_cast<double>(n);
  Vector profile(n);
  double c = 0.0;
  for (std::size_t i = 0; i < n; ++i) profile[i] = (c += x[i] - m);
  const auto windows = log_windows(n, min_window);
  if (windows.size() < 3) throw std::invalid_argument("dfa_exponent: series too short");
  Vector lx, ly;
  for (std::size_t w : windows) {
    const std::size_t blocks = n / w;
    double f2 = 0.0;
    const double dw = static_cast<double>(w);
    // Closed-form linear detrend per block (t = 0..w-1).
    const double tm = 0.5 * (dw - 1.0);
    double stt = 0.0;
    for (std::size_t i = 0; i < w; ++i) stt += (static_cast<double>(i) - tm) * (static_cast<double>(i) - tm);
    for (std::size_t b = 0; b < blocks; ++b) {
      const std::size_t s = b * w;
      double ym = 0.0, sty = 0.0;
      for (std::size_t i = 0; i < w; ++i) ym += profile[s + i];
      ym /= dw;
      for (std::size_t i = 0; i < w; ++i) sty += (static_cast<double>(i) - tm) * (profile[s + i] - ym);
      const double beta = sty / stt;
      double e2 = 0.0;
      for (std::size_t i = 0; i < w; ++i) {
        const double e = profile[s + i] - (ym + beta * (static_cast<double>(i) - tm));
        e2 += e * e;
      }
      f2 += e2 / dw;
    }
    lx.push_back(std::log(dw));
    ly.push_back(0.5 * std::log(f2 / static_cast<double>(blocks)));
  }
  return slope(lx, ly);
}

OUParams fit_ou(const Vector& x, double dt) {
  const std::size_t n = x.size();
  if (n < 3) throw std::invalid_argument("fit_ou: need at least 3 observations");
  const double m = static_cast<double>(n - 1);
  double sx = 0, sy = 0, sxx = 0, sxy = 0;
  for (std::size_t i = 0; i + 1 < n; ++i) {
    sx += x[i];
    sy += x[i + 1];
    sxx += x[i] * x[i];
    sxy += x[i] * x[i + 1];
  }
  const double b = (m * sxy - sx * sy) / (m * sxx - sx * sx);
  const double a = (sy - b * sx) / m;
  double s2 = 0.0;
  for (std::size_t i = 0; i + 1 < n; ++i) {
    const double e = x[i + 1] - a - b * x[i];
    s2 += e * e;
  }
  s2 /= m;  // MLE (conditional on x_0)
  OUParams p;
  p.loglik = -0.5 * m * (std::log(2.0 * std::numbers::pi * s2) + 1.0);
  if (!(b > 0.0 && b < 1.0)) return p;
  p.valid = true;
  p.theta = -std::log(b) / dt;
  p.mu = a / (1.0 - b);
  p.sigma = std::sqrt(s2 * 2.0 * p.theta / (1.0 - b * b));
  p.half_life = std::log(2.0) / p.theta;
  p.sigma_eq = p.sigma / std::sqrt(2.0 * p.theta);
  return p;
}

}  // namespace qm::stats
