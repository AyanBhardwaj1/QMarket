#pragma once
// Almgren & Chriss (2000), "Optimal execution of portfolio transactions".
//
// Liquidate X shares over [0, T] in N intervals of length tau with
// arithmetic-Brownian prices (vol sigma), linear permanent impact gamma*v and
// linear temporary impact eps*sgn(n) + eta*n/tau. The mean-variance optimal
// (risk aversion lambda) holdings are
//     x_j = X sinh(kappa (T - t_j)) / sinh(kappa T),
//     cosh(kappa tau) = 1 + tau^2 kappa_tilde^2 / 2,  kappa_tilde^2 = lambda sigma^2 / eta_tilde,
//     eta_tilde = eta - gamma tau / 2,
// with E[cost] = gamma X^2/2 + eps sum|n_j| + (eta_tilde / tau) sum n_j^2 and
// Var[cost] = sigma^2 tau sum x_j^2. lambda -> 0 recovers TWAP.

#include <cstdint>
#include <vector>

namespace qm::strategy {

struct AlmgrenChrissParams {
  double shares = 1e6;   // X
  double horizon = 1.0;  // T (e.g. days)
  int periods = 50;      // N
  double sigma = 0.95;   // price vol per sqrt(time unit), currency
  double eta = 2.5e-6;   // temporary impact (currency / (share/time))
  double gamma = 2.5e-7; // permanent impact (currency / share)
  double epsilon = 0.0625;  // fixed cost per share (half spread + fees)
  double lambda = 1e-6;  // risk aversion
};

struct ExecutionSchedule {
  std::vector<double> times;     // t_0..t_N
  std::vector<double> holdings;  // x_0..x_N
  std::vector<double> trades;    // n_1..n_N
  double kappa = 0.0;
  double expected_cost = 0.0;
  double variance = 0.0;
  double half_life = 0.0;        // 1/kappa: trade "half-life"
};

ExecutionSchedule almgren_chriss(const AlmgrenChrissParams& p);

/// Efficient frontier (Var, E) traced over a set of risk aversions.
std::vector<std::pair<double, double>> almgren_chriss_frontier(AlmgrenChrissParams p,
                                                               const std::vector<double>& lambdas);

/// Monte-Carlo implementation shortfall of a schedule under the model dynamics:
/// returns (mean, variance) of cost. Used to validate the closed forms.
std::pair<double, double> simulate_shortfall(const AlmgrenChrissParams& p, const ExecutionSchedule& s,
                                             int paths, std::uint64_t seed);

}  // namespace qm::strategy
