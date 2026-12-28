#pragma once
// Portfolio construction from a covariance matrix.
//
//  * Global minimum variance (analytic) and long-only minimum variance
//    (projected gradient onto the simplex, Duchi et al. 2008)
//  * Equal Risk Contribution / risk budgeting via cyclical coordinate descent
//    on Spinu's (2013) convex log-barrier formulation
//  * Hierarchical Risk Parity (López de Prado 2016)
//  * Inverse-volatility weighting

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::risk {

using math::Matrix;
using math::Vector;

double portfolio_variance(const Vector& w, const Matrix& cov);
double portfolio_vol(const Vector& w, const Matrix& cov);
/// Risk contributions RC_i = w_i (Sigma w)_i / sigma_p (sum = sigma_p).
Vector risk_contributions(const Vector& w, const Matrix& cov);

Vector inverse_volatility(const Matrix& cov);
Vector min_variance(const Matrix& cov);
Vector min_variance_long_only(const Matrix& cov, int max_iter = 20000, double tol = 1e-12);
/// Euclidean projection onto the probability simplex {w >= 0, sum w = 1}.
Vector project_simplex(const Vector& v);

/// Risk-budgeting portfolio: RC_i / sigma_p = b_i. Empty budget -> equal (ERC).
Vector risk_parity(const Matrix& cov, Vector budget = {}, int max_sweeps = 10000, double tol = 1e-12);

struct HRPResult {
  Vector weights;
  std::vector<std::size_t> order;  // quasi-diagonal leaf order
  /// Linkage rows: (cluster a, cluster b, distance, size). Leaves are 0..N-1,
  /// merged clusters are N.. in creation order (SciPy convention).
  struct Link {
    std::size_t a, b;
    double distance;
    std::size_t size;
  };
  std::vector<Link> linkage;
};

/// Hierarchical Risk Parity with single linkage on the correlation-distance
/// "distance of distances" metric.
HRPResult hierarchical_risk_parity(const Matrix& cov);

}  // namespace qm::risk
