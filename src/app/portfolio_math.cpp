#include "qm/app/portfolio_math.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

#include "qm/risk/covariance.hpp"
#include "qm/risk/portfolio.hpp"

namespace qm::app {

Vector cap_weights(Vector w, double cap) {
  const std::size_t n = w.size();
  if (n == 0) return w;
  if (cap * static_cast<double>(n) < 1.0 - 1e-12) throw std::invalid_argument("cap_weights: cap * n must be >= 1");
  double total = 0.0;
  for (double v : w) {
    if (!(v >= 0.0)) throw std::invalid_argument("cap_weights: weights must be non-negative");
    total += v;
  }
  if (!(total > 0.0)) throw std::invalid_argument("cap_weights: weights sum to zero");
  for (double& v : w) v /= total;
  if (cap >= 1.0) return w;

  std::vector<bool> fixed(n, false);
  for (std::size_t round = 0; round <= n; ++round) {
    double excess = 0.0, free_mass = 0.0;
    std::size_t n_free = 0;
    for (std::size_t i = 0; i < n; ++i) {
      if (fixed[i]) continue;
      if (w[i] > cap) {
        excess += w[i] - cap;
        w[i] = cap;
        fixed[i] = true;
      }
    }
    if (excess <= 1e-15) break;
    for (std::size_t i = 0; i < n; ++i)
      if (!fixed[i]) free_mass += w[i], ++n_free;
    if (n_free == 0) break;  // only possible when cap * n == 1: everything sits at the cap
    for (std::size_t i = 0; i < n; ++i) {
      if (fixed[i]) continue;
      // Proportional to size; uniformly when the free weights are all zero.
      w[i] += free_mass > 0.0 ? excess * w[i] / free_mass : excess / static_cast<double>(n_free);
    }
  }
  return w;
}

Vector project_capped_simplex(const Vector& v, double cap) {
  const std::size_t n = v.size();
  if (n == 0) return {};
  if (cap * static_cast<double>(n) < 1.0 - 1e-12)
    throw std::invalid_argument("project_capped_simplex: cap * n must be >= 1");
  if (cap >= 1.0) return risk::project_simplex(v);
  auto mass = [&](double tau) {
    double s = 0.0;
    for (double x : v) s += std::clamp(x - tau, 0.0, cap);
    return s;
  };
  // mass() is continuous and non-increasing: n*cap >= 1 at lo, 0 at hi.
  double lo = *std::min_element(v.begin(), v.end()) - cap;
  double hi = *std::max_element(v.begin(), v.end());
  for (int it = 0; it < 200 && hi - lo > 1e-15 * (1.0 + std::fabs(lo) + std::fabs(hi)); ++it) {
    const double mid = 0.5 * (lo + hi);
    (mass(mid) > 1.0 ? lo : hi) = mid;
  }
  double tau = 0.5 * (lo + hi);
  // Exact solve on the active set: sum_{free} (v_i - tau) + cap * n_capped = 1.
  double free_sum = 0.0;
  std::size_t n_free = 0, n_cap = 0;
  for (double x : v) {
    const double y = x - tau;
    if (y >= cap)
      ++n_cap;
    else if (y > 0.0)
      free_sum += x, ++n_free;
  }
  if (n_free > 0) tau = (free_sum + cap * static_cast<double>(n_cap) - 1.0) / static_cast<double>(n_free);
  Vector w(n);
  for (std::size_t i = 0; i < n; ++i) w[i] = std::clamp(v[i] - tau, 0.0, cap);
  // Remove the last rounding residue on the free coordinates.
  const double s = std::accumulate(w.begin(), w.end(), 0.0);
  if (n_free > 0 && std::fabs(s - 1.0) > 0.0) {
    const double adj = (1.0 - s) / static_cast<double>(n_free);
    for (double& x : w)
      if (x > 0.0 && x < cap) x = std::clamp(x + adj, 0.0, cap);
  }
  return w;
}

Vector min_variance_capped(const Matrix& cov, double cap, int max_iter, double tol) {
  const std::size_t n = cov.rows();
  if (n == 0) return {};
  if (cap >= 1.0) return risk::min_variance_long_only(cov, max_iter, tol);
  const double L = math::eigen_sym(cov).values.front();
  if (!(L > 0.0)) throw std::invalid_argument("min_variance_capped: covariance has no positive eigenvalue");
  const double step = 1.0 / L;
  // Same accelerated projected-gradient scheme as risk::min_variance_long_only,
  // started from the (feasible) equal-weight portfolio.
  Vector w(n, 1.0 / static_cast<double>(n)), z = w, w_prev = w, y(n);
  double t = 1.0;
  for (int it = 0; it < max_iter; ++it) {
    const Vector g = cov * z;
    for (std::size_t i = 0; i < n; ++i) y[i] = z[i] - step * g[i];
    w = project_capped_simplex(y, cap);
    const double t_next = 0.5 * (1.0 + std::sqrt(1.0 + 4.0 * t * t));
    double diff = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      z[i] = w[i] + ((t - 1.0) / t_next) * (w[i] - w_prev[i]);
      diff += (w[i] - w_prev[i]) * (w[i] - w_prev[i]);
    }
    w_prev = w;
    t = t_next;
    if (std::sqrt(diff) < tol) break;
  }
  return w;
}

Vector max_diversification(const Matrix& cov) {
  const std::size_t n = cov.rows();
  if (n == 0) return {};
  for (std::size_t i = 0; i < n; ++i)
    if (!(cov(i, i) > 0.0)) throw std::invalid_argument("max_diversification: every variance must be positive");
  const Vector y = risk::min_variance_long_only(risk::cov_to_corr(cov));
  Vector w(n);
  double s = 0.0;
  for (std::size_t i = 0; i < n; ++i) s += (w[i] = y[i] / std::sqrt(cov(i, i)));
  for (double& v : w) v /= s;
  return w;
}

double diversification_ratio(const Vector& w, const Matrix& cov) {
  double num = 0.0;
  for (std::size_t i = 0; i < w.size(); ++i) num += std::fabs(w[i]) * std::sqrt(cov(i, i));
  const double vol = risk::portfolio_vol(w, cov);
  return vol > 0.0 ? num / vol : 0.0;
}

double effective_n(const Vector& w) {
  double s = 0.0;
  for (double v : w) s += v * v;
  return s > 0.0 ? 1.0 / s : 0.0;
}

}  // namespace qm::app
