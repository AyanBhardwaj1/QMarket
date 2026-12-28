#pragma once
// GARCH(1,1) (Bollerslev 1986) and GJR-GARCH(1,1) (Glosten, Jagannathan &
// Runkle 1993) estimated by Gaussian (quasi-)maximum likelihood.
//
//   eps_t = r_t - mu,  sigma_t^2 = omega + (alpha + gamma 1{eps_{t-1}<0}) eps_{t-1}^2 + beta sigma_{t-1}^2
//
// Optimisation runs in an unconstrained reparametrisation that enforces
// omega > 0, alpha, beta, gamma >= 0 and covariance stationarity
// alpha + gamma/2 + beta < 1 by construction.

#include <cstddef>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"

namespace qm::stats {

using math::Vector;

struct GarchParams {
  double mu = 0.0;
  double omega = 1e-6;
  double alpha = 0.05;
  double beta = 0.90;
  double gamma = 0.0;  // leverage term, 0 for symmetric GARCH

  double persistence() const noexcept { return alpha + 0.5 * gamma + beta; }
  double unconditional_variance() const noexcept { return omega / (1.0 - persistence()); }
};

struct GarchFit {
  GarchParams params;
  Vector se;            // standard errors (mu, omega, alpha, beta[, gamma]) from the numerical Hessian
  double loglik = 0;
  double aic = 0;
  double bic = 0;
  Vector sigma2;        // in-sample conditional variances sigma_t^2
  Vector std_resid;     // eps_t / sigma_t
  double next_sigma2 = 0;  // one-step-ahead forecast sigma_{T+1}^2
  int iterations = 0;
  bool converged = false;
  bool gjr = false;
};

/// Conditional variance recursion, initialised at the sample variance.
Vector garch_filter(const Vector& returns, const GarchParams& p, double* next_sigma2 = nullptr);

/// Gaussian log-likelihood of returns under p.
double garch_loglik(const Vector& returns, const GarchParams& p);

/// Fit GARCH(1,1) (gjr = false) or GJR-GARCH(1,1) (gjr = true).
GarchFit fit_garch(const Vector& returns, bool gjr = false, bool estimate_mean = true);

/// h-step-ahead variance forecasts sigma^2_{T+1..T+h} (mean-reverting to the
/// unconditional variance at rate `persistence`).
Vector garch_forecast(const GarchParams& p, double next_sigma2, std::size_t horizon);

/// Simulate n returns from the model (Gaussian innovations).
Vector garch_simulate(const GarchParams& p, std::size_t n, Rng& rng, std::size_t burn_in = 500);

}  // namespace qm::stats
