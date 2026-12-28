#pragma once
// Mean-reversion diagnostics: Lo-MacKinlay variance ratio, Hurst exponent
// (rescaled range and detrended fluctuation analysis) and exact
// Ornstein-Uhlenbeck maximum likelihood.

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::stats {

using math::Vector;

struct VarianceRatioResult {
  double vr = 1;        // VR(q)
  double z = 0;         // homoskedastic asymptotic z-statistic
  double z_robust = 0;  // heteroskedasticity-robust z* statistic
  double pvalue = 1;    // two-sided, from z_robust
  int q = 2;
};

/// Lo & MacKinlay (1988) overlapping variance-ratio test on log prices.
VarianceRatioResult variance_ratio(const Vector& log_prices, int q);

/// Hurst exponent via the Anis-Lloyd-corrected rescaled-range regression on
/// the increments `x` (e.g. returns). H < 0.5 anti-persistent, > 0.5 trending.
double hurst_rs(const Vector& x, std::size_t min_window = 8);

/// DFA-1 scaling exponent alpha of the increments `x` (Peng et al. 1994).
/// White noise -> 0.5, random walk increments integrated twice -> 1.5.
double dfa_exponent(const Vector& x, std::size_t min_window = 8);

struct OUParams {
  double theta = 0;      // mean-reversion speed (per unit time)
  double mu = 0;         // long-run mean
  double sigma = 0;      // diffusion coefficient
  double half_life = 0;  // ln 2 / theta
  double sigma_eq = 0;   // stationary standard deviation sigma / sqrt(2 theta)
  double loglik = 0;
  bool valid = false;    // false when the AR(1) root is outside (0, 1)
};

/// Exact MLE of dX = theta (mu - X) dt + sigma dW sampled every dt, via the
/// AR(1) representation X_{t+1} = a + b X_t + e, b = exp(-theta dt).
OUParams fit_ou(const Vector& x, double dt = 1.0);

}  // namespace qm::stats
