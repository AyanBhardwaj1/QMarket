#include "qm/strategy/almgren_chriss.hpp"

#include <cmath>
#include <stdexcept>

#include "qm/core/rng.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::strategy {

ExecutionSchedule almgren_chriss(const AlmgrenChrissParams& p) {
  if (p.periods < 1 || p.horizon <= 0) throw std::invalid_argument("almgren_chriss: bad grid");
  const int N = p.periods;
  const double tau = p.horizon / N;
  const double eta_t = p.eta - 0.5 * p.gamma * tau;
  if (eta_t <= 0) throw std::invalid_argument("almgren_chriss: eta_tilde must be positive");
  ExecutionSchedule s;
  const double kt2 = p.lambda * p.sigma * p.sigma / eta_t;
  s.kappa = kt2 > 0 ? std::acosh(1.0 + 0.5 * kt2 * tau * tau) / tau : 0.0;
  s.half_life = s.kappa > 0 ? 1.0 / s.kappa : std::numeric_limits<double>::infinity();
  s.times.resize(static_cast<std::size_t>(N) + 1);
  s.holdings.resize(static_cast<std::size_t>(N) + 1);
  for (int j = 0; j <= N; ++j) {
    const double t = j * tau;
    s.times[static_cast<std::size_t>(j)] = t;
    s.holdings[static_cast<std::size_t>(j)] =
        s.kappa * p.horizon < 1e-10 ? p.shares * (1.0 - t / p.horizon)
                                    : p.shares * std::sinh(s.kappa * (p.horizon - t)) / std::sinh(s.kappa * p.horizon);
  }
  double sum_abs = 0, sum_sq = 0, var = 0;
  for (int j = 1; j <= N; ++j) {
    const double n = s.holdings[static_cast<std::size_t>(j) - 1] - s.holdings[static_cast<std::size_t>(j)];
    s.trades.push_back(n);
    sum_abs += std::fabs(n);
    sum_sq += n * n;
    var += s.holdings[static_cast<std::size_t>(j)] * s.holdings[static_cast<std::size_t>(j)];
  }
  s.expected_cost = 0.5 * p.gamma * p.shares * p.shares + p.epsilon * sum_abs + eta_t / tau * sum_sq;
  s.variance = p.sigma * p.sigma * tau * var;
  return s;
}

std::vector<std::pair<double, double>> almgren_chriss_frontier(AlmgrenChrissParams p,
                                                               const std::vector<double>& lambdas) {
  std::vector<std::pair<double, double>> out;
  for (double l : lambdas) {
    p.lambda = l;
    const auto s = almgren_chriss(p);
    out.emplace_back(s.variance, s.expected_cost);
  }
  return out;
}

std::pair<double, double> simulate_shortfall(const AlmgrenChrissParams& p, const ExecutionSchedule& s, int paths,
                                             std::uint64_t seed) {
  Rng rng(seed);
  const double tau = p.horizon / p.periods;
  stats::RunningStats rs;
  for (int k = 0; k < paths; ++k) {
    // Price process S_j = S_{j-1} + sigma sqrt(tau) xi_j - gamma n_j ; execution at
    // S_{j-1} - eps sgn(n) - eta n / tau. Shortfall = X S_0 - sum n_j * exec_j (S_0 = 0).
    double S = 0.0, proceeds = 0.0;
    for (int j = 1; j <= p.periods; ++j) {
      const double n = s.trades[static_cast<std::size_t>(j) - 1];
      const double exec = S - p.epsilon * (n > 0 ? 1.0 : n < 0 ? -1.0 : 0.0) - p.eta * n / tau;
      proceeds += n * exec;
      S += p.sigma * std::sqrt(tau) * rng.normal() - p.gamma * n;
    }
    rs.push(-proceeds);
  }
  return {rs.mean(), rs.variance()};
}

}  // namespace qm::strategy
