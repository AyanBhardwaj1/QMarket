#pragma once
// Covariance estimation for portfolio construction.
//
//  * Sample covariance / correlation
//  * Ledoit & Wolf (2004) "A well-conditioned estimator for large-dimensional
//    covariance matrices": shrinkage to a scaled identity, analytic intensity
//  * Ledoit & Wolf (2003) "Honey, I shrunk the sample covariance matrix":
//    shrinkage to the constant-correlation target
//  * Marchenko-Pastur eigenvalue clipping (Laloux et al. 1999; López de Prado 2020)

#include "qm/math/linalg.hpp"

namespace qm::risk {

using math::Matrix;
using math::Vector;

/// Rows are observations (T), columns are assets (N).
Matrix sample_covariance(const Matrix& X, int ddof = 1);
Matrix cov_to_corr(const Matrix& cov);
Matrix corr_to_cov(const Matrix& corr, const Vector& vols);
Vector column_means(const Matrix& X);

struct ShrinkageResult {
  Matrix cov;
  double intensity = 0;  // delta in [0,1]: weight on the structured target
};

ShrinkageResult ledoit_wolf_identity(const Matrix& X);
ShrinkageResult ledoit_wolf_constant_correlation(const Matrix& X);

struct DenoiseResult {
  Matrix cov;
  double lambda_plus = 0;       // Marchenko-Pastur upper edge used for clipping
  std::size_t n_signal = 0;     // eigenvalues retained above the noise band
};

/// Replace correlation eigenvalues below the MP edge (with variance sigma2 of
/// the noise, default 1 - lambda_max/N) by their average, preserving the trace.
DenoiseResult marchenko_pastur_denoise(const Matrix& X, double sigma2 = -1.0);

/// Condition number lambda_max / lambda_min of a symmetric matrix.
double condition_number(const Matrix& S);

}  // namespace qm::risk
