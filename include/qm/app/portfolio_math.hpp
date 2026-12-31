#pragma once
// Portfolio-construction pieces the Desk optimiser needs on top of
// qm/risk/portfolio.hpp: weight caps, a capped long-only minimum-variance
// solver and the maximum-diversification portfolio.

#include "qm/math/linalg.hpp"

namespace qm::app {

using math::Matrix;
using math::Vector;

/// Caps every weight at `cap` and hands the excess to the uncapped weights in
/// proportion to their size, repeating until no weight exceeds the cap
/// (water-filling; at most n rounds). Weights must be non-negative with a
/// positive sum, and cap * n >= 1. The result sums to 1.
Vector cap_weights(Vector w, double cap);

/// Euclidean projection of v onto the capped simplex {0 <= w_i <= cap, sum w = 1}.
/// The solution is w_i = clip(v_i - tau, 0, cap) for the unique tau that makes
/// the sum one; tau is bracketed by bisection and then solved exactly on the
/// set of coordinates strictly inside (0, cap). Requires cap * n >= 1.
Vector project_capped_simplex(const Vector& v, double cap);

/// Long-only minimum variance with w_i <= cap: FISTA (Beck & Teboulle 2009)
/// with the capped-simplex projection. With cap >= 1 this is the problem
/// solved by risk::min_variance_long_only.
Vector min_variance_capped(const Matrix& cov, double cap, int max_iter = 20000, double tol = 1e-12);

/// Long-only maximum-diversification portfolio (Choueifaty & Coignard 2008),
/// maximising DR(w) = w'sigma / sqrt(w' Sigma w). With y_i = w_i sigma_i / w'sigma,
/// DR = 1 / sqrt(y' C y) for the correlation matrix C, so the optimum is
/// w ∝ y* / sigma with y* the long-only minimum-variance portfolio of C.
Vector max_diversification(const Matrix& cov);

/// sum |w_i| sigma_i / sqrt(w' Sigma w).
double diversification_ratio(const Vector& w, const Matrix& cov);

/// 1 / sum w_i^2 (inverse Herfindahl index).
double effective_n(const Vector& w);

}  // namespace qm::app
