#include "qm/vol/svi.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "qm/math/linalg.hpp"
#include "qm/math/optimize.hpp"

namespace qm::vol {

double SviRaw::w(double k) const noexcept {
  const double x = k - m;
  return a + b * (rho * x + std::sqrt(x * x + sigma * sigma));
}
double SviRaw::dw(double k) const noexcept {
  const double x = k - m;
  return b * (rho + x / std::sqrt(x * x + sigma * sigma));
}
double SviRaw::d2w(double k) const noexcept {
  const double x = k - m;
  const double r = x * x + sigma * sigma;
  return b * sigma * sigma / (r * std::sqrt(r));
}
bool SviRaw::admissible() const noexcept {
  return b >= 0.0 && std::fabs(rho) < 1.0 && sigma > 0.0 && min_variance() >= 0.0;
}
double SviRaw::min_variance() const noexcept { return a + b * sigma * std::sqrt(1.0 - rho * rho); }

double durrleman_g(double w, double dw, double d2w, double k) noexcept {
  const double t = 1.0 - k * dw / (2.0 * w);
  return t * t - 0.25 * dw * dw * (1.0 / w + 0.25) + 0.5 * d2w;
}
double svi_g(const SviRaw& s, double k) noexcept { return durrleman_g(s.w(k), s.dw(k), s.d2w(k), k); }

ButterflyReport check_butterfly(const SviRaw& s, double kmin, double kmax, int n) {
  ButterflyReport rep;
  rep.min_g = std::numeric_limits<double>::infinity();
  for (int i = 0; i < n; ++i) {
    const double k = kmin + (kmax - kmin) * i / (n - 1);
    const double g = s.w(k) > 0 ? svi_g(s, k) : -1.0;
    if (g < rep.min_g) rep.min_g = g, rep.argmin_k = k;
  }
  rep.arbitrage_free = rep.min_g >= 0.0;
  return rep;
}

CalendarReport check_calendar(const SviRaw& near, const SviRaw& far, double kmin, double kmax, int n) {
  CalendarReport rep;
  rep.worst_gap = std::numeric_limits<double>::infinity();
  for (int i = 0; i < n; ++i) {
    const double k = kmin + (kmax - kmin) * i / (n - 1);
    const double gap = far.w(k) - near.w(k);
    if (gap < rep.worst_gap) rep.worst_gap = gap, rep.argmin_k = k;
  }
  rep.arbitrage_free = rep.worst_gap >= 0.0;
  return rep;
}

namespace {

// Inner problem of the quasi-explicit method: for fixed (m, sigma) solve
//   min sum w_i (a + d y_i + c sqrt(y_i^2+1) - W_i)^2   s.t. c >= |d|, a + sqrt(c^2-d^2) >= 0
// The feasible set is a convex cone, so the optimum is the unconstrained
// minimiser if feasible, else lies on a face d = +-c, else at c = d = 0.
struct Inner {
  double a, d, c, sse;
};

Inner solve_inner(const std::vector<double>& k, const std::vector<double>& W, const std::vector<double>& wt,
                  double m, double sigma) {
  const std::size_t n = k.size();
  std::vector<double> y(n), z(n);
  for (std::size_t i = 0; i < n; ++i) {
    y[i] = (k[i] - m) / sigma;
    z[i] = std::sqrt(y[i] * y[i] + 1.0);
  }
  auto sse_of = [&](double a, double d, double c) {
    double s = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      const double e = a + d * y[i] + c * z[i] - W[i];
      s += wt[i] * e * e;
    }
    return s;
  };
  auto feasible = [](double a, double d, double c) {
    return c >= -1e-14 && std::fabs(d) <= c + 1e-14 && a + std::sqrt(std::max(c * c - d * d, 0.0)) >= -1e-14;
  };
  // Weighted least squares with an arbitrary list of regressors.
  auto wls = [&](int p, auto&& regressor) {
    math::Matrix X(n, static_cast<std::size_t>(p));
    math::Vector rhs(n);
    for (std::size_t i = 0; i < n; ++i) {
      const double sw = std::sqrt(wt[i]);
      for (int j = 0; j < p; ++j) X(i, static_cast<std::size_t>(j)) = sw * regressor(i, j);
      rhs[i] = sw * W[i];
    }
    return math::lstsq(X, rhs);
  };
  Inner best{0, 0, 0, std::numeric_limits<double>::infinity()};
  auto consider = [&](double a, double d, double c) {
    if (!feasible(a, d, c)) return;
    const double s = sse_of(a, d, c);
    if (s < best.sse) best = {a, d, c, s};
  };
  try {
    const auto full = wls(3, [&](std::size_t i, int j) { return j == 0 ? 1.0 : (j == 1 ? y[i] : z[i]); });
    consider(full[0], full[1], full[2]);
  } catch (const std::exception&) {
  }
  if (best.sse < std::numeric_limits<double>::infinity()) return best;
  for (double s : {1.0, -1.0}) {  // faces d = s c  (rho = +-1)
    try {
      const auto face = wls(2, [&](std::size_t i, int j) { return j == 0 ? 1.0 : s * y[i] + z[i]; });
      consider(face[0], s * face[1], face[1]);
    } catch (const std::exception&) {
    }
  }
  double mean = 0.0, sw = 0.0;
  for (std::size_t i = 0; i < n; ++i) mean += wt[i] * W[i], sw += wt[i];
  consider(mean / sw, 0.0, 0.0);
  return best;
}

}  // namespace

SviFit calibrate_svi(const std::vector<double>& k, const std::vector<double>& w,
                     const std::vector<double>& weights) {
  const std::size_t n = k.size();
  if (n < 5 || w.size() != n) throw std::invalid_argument("calibrate_svi: need >= 5 (k, w) pairs");
  std::vector<double> wt = weights.empty() ? std::vector<double>(n, 1.0) : weights;

  // Outer search over (m, log sigma), multi-started around the variance minimum.
  const auto imin = static_cast<std::size_t>(std::min_element(w.begin(), w.end()) - w.begin());
  const double kspan = *std::max_element(k.begin(), k.end()) - *std::min_element(k.begin(), k.end());
  auto outer = [&](const math::Vector& x) {
    const double sigma = std::exp(x[1]);
    return solve_inner(k, w, wt, x[0], sigma).sse;
  };
  math::OptResult best;
  best.fx = std::numeric_limits<double>::infinity();
  for (double s0 : {0.05, 0.2, 0.6})
    for (double dm : {-0.2, 0.0, 0.2}) {
      const auto r = math::nelder_mead(outer, {k[imin] + dm * kspan, std::log(s0 * kspan)}, 0.3, 1e-14, 4000);
      if (r.fx < best.fx) best = r;
    }
  const double m = best.x[0], sigma = std::exp(best.x[1]);
  const Inner in = solve_inner(k, w, wt, m, sigma);
  SviRaw raw{in.a, in.c / sigma, in.c > 0 ? std::clamp(in.d / in.c, -0.999999, 0.999999) : 0.0, m, sigma};

  // Polish all five parameters jointly.
  auto resid = [&](const math::Vector& x) {
    const SviRaw s{x[0], x[1], x[2], x[3], x[4]};
    math::Vector r(n);
    for (std::size_t i = 0; i < n; ++i) r[i] = std::sqrt(wt[i]) * (s.w(k[i]) - w[i]);
    return r;
  };
  math::LMOptions lm;
  lm.lower = {-10.0, 0.0, -0.999999, -10.0, 1e-8};
  lm.upper = {10.0, 100.0, 0.999999, 10.0, 100.0};
  const auto fit = math::levenberg_marquardt(resid, {raw.a, raw.b, raw.rho, raw.m, raw.sigma}, lm);
  const SviRaw polished{fit.x[0], fit.x[1], fit.x[2], fit.x[3], fit.x[4]};

  SviFit out;
  double sse_raw = 0.0, sse_pol = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    sse_raw += wt[i] * std::pow(raw.w(k[i]) - w[i], 2);
    sse_pol += wt[i] * std::pow(polished.w(k[i]) - w[i], 2);
  }
  const bool use_pol = polished.admissible() && sse_pol <= sse_raw;
  out.params = use_pol ? polished : raw;
  double se = 0.0;
  for (std::size_t i = 0; i < n; ++i) se += std::pow(out.params.w(k[i]) - w[i], 2);
  out.rmse_w = std::sqrt(se / static_cast<double>(n));
  out.converged = best.converged || fit.converged;
  return out;
}

// ---------------------------------------------------------------------------
// SSVI
// ---------------------------------------------------------------------------

double SsviPowerLaw::phi(double theta) const noexcept {
  return eta / (std::pow(theta, gamma) * std::pow(1.0 + theta, 1.0 - gamma));
}

double SsviPowerLaw::w(double k, double theta) const noexcept {
  const double ph = phi(theta);
  const double x = ph * k + rho;
  return 0.5 * theta * (1.0 + rho * ph * k + std::sqrt(x * x + 1.0 - rho * rho));
}

SviRaw SsviPowerLaw::slice(double theta) const noexcept {
  const double ph = phi(theta);
  return {0.5 * theta * (1.0 - rho * rho), 0.5 * theta * ph, rho, -rho / ph, std::sqrt(1.0 - rho * rho) / ph};
}

bool SsviPowerLaw::butterfly_free(double theta) const noexcept {
  const double ph = phi(theta);
  const double r = 1.0 + std::fabs(rho);
  return theta * ph * r < 4.0 && theta * ph * ph * r <= 4.0;
}

bool SsviPowerLaw::calendar_free(double theta_min, double theta_max, int n) const noexcept {
  const double bound_scale = rho == 0.0 ? std::numeric_limits<double>::infinity()
                                        : (1.0 + std::sqrt(1.0 - rho * rho)) / (rho * rho);
  for (int i = 0; i < n; ++i) {
    const double th = theta_min * std::pow(theta_max / theta_min, static_cast<double>(i) / (n - 1));
    const double h = 1e-6 * th;
    const double deriv = ((th + h) * phi(th + h) - (th - h) * phi(th - h)) / (2.0 * h);
    if (deriv < -1e-12 || deriv > bound_scale * phi(th) + 1e-12) return false;
  }
  return true;
}

double dupire_local_variance(const TotalVarianceFn& w, double k, double T, double hk, double hT) {
  const double w0 = w(k, T);
  const double wp = w(k + hk, T), wm = w(k - hk, T);
  const double dk = (wp - wm) / (2.0 * hk);
  const double dkk = (wp - 2.0 * w0 + wm) / (hk * hk);
  const double dT = T > hT ? (w(k, T + hT) - w(k, T - hT)) / (2.0 * hT) : (w(k, T + hT) - w0) / hT;
  return dT / durrleman_g(w0, dk, dkk, k);
}

double SsviSurface::implied_vol(double k, double T) const { return std::sqrt(w(k, T) / T); }

double SsviSurface::local_variance(double k, double T) const {
  return dupire_local_variance([this](double kk, double TT) { return w(kk, TT); }, k, T);
}

}  // namespace qm::vol
