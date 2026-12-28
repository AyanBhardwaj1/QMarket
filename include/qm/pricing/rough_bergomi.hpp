#pragma once
// Rough Bergomi model (Bayer, Friz & Gatheral 2016)
//
//   V_t = xi_0 exp( eta * W~_t - eta^2/2 t^{2H} ),   W~_t = sqrt(2H) int_0^t (t-s)^{H-1/2} dW_s
//   dS_t / S_t = sqrt(V_t) dZ_t,   Z = rho W + sqrt(1-rho^2) W_perp
//
// The Volterra process is simulated with the hybrid scheme of Bennedsen,
// Lunde & Pakkanen (2017) with kappa = 1: the singular kernel is integrated
// exactly on the most recent cell (a correlated Gaussian pair) and
// approximated by a Riemann sum at the optimal evaluation points b_k on the
// remaining cells. Optionally the compensator uses the scheme's exact discrete
// variance so that E[V_t] = xi_0 holds without discretisation bias.

#include <cstdint>
#include <vector>

#include "qm/pricing/black_scholes.hpp"

namespace qm::pricing {

struct RoughBergomiParams {
  double H = 0.07;      // Hurst exponent (rough: H < 1/2)
  double eta = 1.9;     // vol-of-vol
  double rho = -0.9;    // spot/vol correlation
  double xi0 = 0.0235;  // flat forward variance curve
};

struct RoughBergomiOptions {
  int steps = 128;  // time steps over [0, T]
  std::size_t paths = 40'000;
  std::uint64_t seed = 2016;
  bool antithetic = true;
  bool exact_compensator = true;  // use the discrete Var(W~_t) in the exponent
};

class RoughBergomi {
 public:
  RoughBergomi(const RoughBergomiParams& p, double T, const RoughBergomiOptions& opt = {});

  struct Simulation {
    std::vector<double> ST;           // terminal spot (S0 = 1), one per path
    std::vector<double> mean_V;       // E[V_{t_i}] across paths, i = 0..steps
    std::vector<double> times;        // t_i
  };
  /// Simulate with S_0 = 1 (forward-normalised, r = q = 0).
  Simulation simulate() const;

  /// Black implied vols for log-strikes k = ln(K/F) from one simulation.
  std::vector<double> implied_vols(const std::vector<double>& log_strikes) const;

  /// Discrete variance of W~_{t_i} under the hybrid scheme (for diagnostics).
  const std::vector<double>& scheme_variance() const noexcept { return var_; }

 private:
  RoughBergomiParams p_;
  double T_;
  RoughBergomiOptions opt_;
  double dt_, a_;                // a = H - 1/2
  double c11_, c21_, c22_;       // Cholesky of the (dW, int kernel dW) cell covariance
  std::vector<double> G_;        // Riemann weights (b_k dt)^a, k >= 2
  std::vector<double> var_;      // Var(W~_{t_i}) of the scheme
};

}  // namespace qm::pricing
