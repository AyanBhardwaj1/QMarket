#include "qm/risk/portfolio.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>

#include "qm/risk/covariance.hpp"

namespace qm::risk {

double portfolio_variance(const Vector& w, const Matrix& cov) { return math::dot(w, cov * w); }
double portfolio_vol(const Vector& w, const Matrix& cov) { return std::sqrt(portfolio_variance(w, cov)); }

Vector risk_contributions(const Vector& w, const Matrix& cov) {
  const Vector sw = cov * w;
  const double vol = std::sqrt(math::dot(w, sw));
  Vector rc(w.size());
  for (std::size_t i = 0; i < w.size(); ++i) rc[i] = w[i] * sw[i] / vol;
  return rc;
}

Vector inverse_volatility(const Matrix& cov) {
  Vector w(cov.rows());
  double s = 0.0;
  for (std::size_t i = 0; i < w.size(); ++i) s += (w[i] = 1.0 / std::sqrt(cov(i, i)));
  for (auto& v : w) v /= s;
  return w;
}

Vector min_variance(const Matrix& cov) {
  const Vector ones(cov.rows(), 1.0);
  Vector x = math::solve(cov, ones);
  const double s = std::accumulate(x.begin(), x.end(), 0.0);
  for (auto& v : x) v /= s;
  return x;
}

Vector project_simplex(const Vector& v) {
  Vector u = v;
  std::sort(u.begin(), u.end(), std::greater<>());
  double css = 0.0, theta = 0.0;
  for (std::size_t j = 0; j < u.size(); ++j) {
    css += u[j];
    const double t = (css - 1.0) / static_cast<double>(j + 1);
    if (u[j] - t > 0) theta = t;
  }
  Vector w(v.size());
  for (std::size_t i = 0; i < v.size(); ++i) w[i] = std::max(v[i] - theta, 0.0);
  return w;
}

Vector min_variance_long_only(const Matrix& cov, int max_iter, double tol) {
  const std::size_t n = cov.rows();
  const double L = math::eigen_sym(cov).values.front();
  const double step = 1.0 / L;
  // FISTA (Beck & Teboulle 2009) on f(w) = 0.5 w' S w over the simplex.
  Vector w(n, 1.0 / static_cast<double>(n)), z = w, w_prev = w;
  double t = 1.0;
  for (int it = 0; it < max_iter; ++it) {
    const Vector g = cov * z;
    Vector y(n);
    for (std::size_t i = 0; i < n; ++i) y[i] = z[i] - step * g[i];
    w = project_simplex(y);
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

Vector risk_parity(const Matrix& cov, Vector budget, int max_sweeps, double tol) {
  const std::size_t n = cov.rows();
  if (budget.empty()) budget.assign(n, 1.0 / static_cast<double>(n));
  const double bs = std::accumulate(budget.begin(), budget.end(), 0.0);
  for (auto& b : budget) b /= bs;
  // Cyclical coordinate descent (Griveau-Billion, Richard & Roncalli 2013) on
  // min 0.5 y'Sy - sum b_i ln y_i; the solution normalised to sum 1 is the RB portfolio.
  Vector y(n);
  for (std::size_t i = 0; i < n; ++i) y[i] = 1.0 / std::sqrt(cov(i, i));
  for (int sweep = 0; sweep < max_sweeps; ++sweep) {
    double change = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      double c = 0.0;
      for (std::size_t j = 0; j < n; ++j)
        if (j != i) c += cov(i, j) * y[j];
      const double a = cov(i, i);
      const double yi = (-c + std::sqrt(c * c + 4.0 * a * budget[i])) / (2.0 * a);
      change = std::max(change, std::fabs(yi - y[i]) / std::max(std::fabs(y[i]), 1e-300));
      y[i] = yi;
    }
    if (change < tol) break;
  }
  const double s = std::accumulate(y.begin(), y.end(), 0.0);
  for (auto& v : y) v /= s;
  return y;
}

HRPResult hierarchical_risk_parity(const Matrix& cov) {
  const std::size_t N = cov.rows();
  HRPResult res;
  if (N == 0) return res;
  if (N == 1) {
    res.weights.assign(1, 1.0);
    res.order.assign(1, 0);
    return res;
  }
  const Matrix corr = cov_to_corr(cov);
  // Step 1: correlation distance and the Euclidean "distance of distances".
  Matrix d(N, N), dd(N, N);
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) d(i, j) = std::sqrt(std::max(0.0, 0.5 * (1.0 - corr(i, j))));
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) {
      double s = 0.0;
      for (std::size_t k = 0; k < N; ++k) s += (d(k, i) - d(k, j)) * (d(k, i) - d(k, j));
      dd(i, j) = std::sqrt(s);
    }

  // Step 2: single-linkage agglomerative clustering (naive O(N^3), fine for N <= few hundred).
  const std::size_t M = 2 * N - 1;
  Matrix D(M, M, std::numeric_limits<double>::infinity());
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j)
      if (i != j) D(i, j) = dd(i, j);
  std::vector<std::size_t> active(N), size(M, 1);
  std::iota(active.begin(), active.end(), std::size_t{0});
  for (std::size_t next = N; next < M; ++next) {
    double best = std::numeric_limits<double>::infinity();
    std::size_t ba = 0, bb = 0;
    for (std::size_t x = 0; x < active.size(); ++x)
      for (std::size_t y = x + 1; y < active.size(); ++y) {
        const double v = D(active[x], active[y]);
        if (v < best) best = v, ba = x, bb = y;
      }
    const std::size_t a = active[ba], b = active[bb];
    size[next] = size[a] + size[b];
    res.linkage.push_back({std::min(a, b), std::max(a, b), best, size[next]});
    for (std::size_t k : active) {
      if (k == a || k == b) continue;
      D(next, k) = D(k, next) = std::min(D(a, k), D(b, k));
    }
    active.erase(active.begin() + static_cast<std::ptrdiff_t>(bb));
    active.erase(active.begin() + static_cast<std::ptrdiff_t>(ba));
    active.push_back(next);
  }

  // Step 3: quasi-diagonalisation (leaf order of the dendrogram).
  std::function<void(std::size_t)> expand = [&](std::size_t id) {
    if (id < N) {
      res.order.push_back(id);
      return;
    }
    const auto& l = res.linkage[id - N];
    expand(l.a);
    expand(l.b);
  };
  expand(M - 1);

  // Step 4: recursive bisection with inverse-variance cluster allocation.
  auto cluster_var = [&](const std::vector<std::size_t>& items) {
    Vector w(items.size());
    double s = 0.0;
    for (std::size_t i = 0; i < items.size(); ++i) s += (w[i] = 1.0 / cov(items[i], items[i]));
    double v = 0.0;
    for (std::size_t i = 0; i < items.size(); ++i)
      for (std::size_t j = 0; j < items.size(); ++j) v += w[i] * w[j] * cov(items[i], items[j]);
    return v / (s * s);
  };
  res.weights.assign(N, 1.0);
  std::vector<std::vector<std::size_t>> clusters{res.order};
  while (!clusters.empty()) {
    std::vector<std::vector<std::size_t>> next_level;
    for (const auto& c : clusters) {
      if (c.size() <= 1) continue;
      const std::size_t half = c.size() / 2;
      std::vector<std::size_t> left(c.begin(), c.begin() + static_cast<std::ptrdiff_t>(half));
      std::vector<std::size_t> right(c.begin() + static_cast<std::ptrdiff_t>(half), c.end());
      const double vl = cluster_var(left), vr = cluster_var(right);
      const double alpha = 1.0 - vl / (vl + vr);
      for (std::size_t i : left) res.weights[i] *= alpha;
      for (std::size_t i : right) res.weights[i] *= 1.0 - alpha;
      next_level.push_back(std::move(left));
      next_level.push_back(std::move(right));
    }
    clusters = std::move(next_level);
  }
  return res;
}

}  // namespace qm::risk
