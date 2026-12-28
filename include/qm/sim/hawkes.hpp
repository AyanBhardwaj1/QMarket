#pragma once
// Multivariate Hawkes processes with exponential kernels.
//
//   lambda_i(t) = mu_i + sum_j sum_{t_k^j < t} alpha_ij * exp(-beta_ij (t - t_k^j))
//
// alpha_ij is the jump in the intensity of component i caused by an event of
// component j. The branching matrix G_ij = alpha_ij / beta_ij gives the mean
// number of direct offspring; the process is stationary iff rho(G) < 1, with
// stationary mean intensity (I - G)^{-1} mu.
//
// Provided:
//  * incremental Ogata (1981) thinning simulator (O(D^2) per candidate),
//    exploiting that intensities only decay between events;
//  * exact log-likelihood via the Ozaki (1979) O(N D^2) recursion;
//  * maximum-likelihood estimation (log-parametrised, Nelder-Mead);
//  * time-rescaling residuals (Brown et al. 2002) + Kolmogorov-Smirnov test
//    against Exp(1) for goodness of fit.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"

namespace qm::sim {

struct HawkesParams {
  std::vector<double> mu;  // baseline intensities (D)
  math::Matrix alpha;      // D x D excitation jumps
  math::Matrix beta;       // D x D decay rates

  std::size_t dim() const noexcept { return mu.size(); }
  math::Matrix branching() const;              // alpha / beta elementwise
  double spectral_radius() const;              // Perron root of the branching matrix
  bool stationary() const { return spectral_radius() < 1.0; }
  std::vector<double> stationary_intensity() const;  // (I - G)^{-1} mu
  void validate() const;

  static HawkesParams univariate(double mu, double alpha, double beta);
};

struct HawkesEvent {
  double t;
  std::size_t type;
};

/// Incremental simulator: call next() repeatedly to stream events.
class HawkesProcess {
 public:
  HawkesProcess(HawkesParams p, std::uint64_t seed);

  /// Next event (advances the process).
  HawkesEvent next();
  /// Look at the next event without consuming it (it is computed lazily once).
  const HawkesEvent& peek();

  double time() const noexcept { return t_; }
  /// Intensity of component i at the current time (right-continuous).
  double intensity(std::size_t i) const;
  double total_intensity() const;
  const HawkesParams& params() const noexcept { return p_; }

 private:
  HawkesEvent generate();
  HawkesParams p_;
  Rng rng_;
  double t_ = 0.0;
  std::vector<double> s_;  // excitation state S_ij, row-major D x D
  bool has_peek_ = false;
  HawkesEvent peek_{0.0, 0};
};

std::vector<HawkesEvent> simulate_hawkes(const HawkesParams& p, double horizon, std::uint64_t seed);

/// Exact log-likelihood of a sorted event stream observed on [0, horizon].
double hawkes_log_likelihood(const HawkesParams& p, const std::vector<HawkesEvent>& ev, double horizon);

struct HawkesFit {
  HawkesParams params;
  double log_likelihood = 0.0;
  int iterations = 0;
  bool converged = false;
  double aic = 0.0;
};

/// MLE with a single shared decay beta (the usual identifiable specification).
HawkesFit fit_hawkes(const std::vector<HawkesEvent>& ev, std::size_t dim, double horizon,
                     double beta_init = 1.0);

/// Time-rescaled inter-arrival compensators for component i (iid Exp(1) under
/// a correctly specified model).
std::vector<double> hawkes_residuals(const HawkesParams& p, const std::vector<HawkesEvent>& ev,
                                     std::size_t component);

/// One-sample Kolmogorov-Smirnov statistic against Exp(1) and its asymptotic p-value.
struct KsResult {
  double statistic;
  double p_value;
};
KsResult ks_test_exp1(std::vector<double> x);

}  // namespace qm::sim
