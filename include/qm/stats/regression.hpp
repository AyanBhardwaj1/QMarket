#pragma once
// Ordinary least squares with classical, White (HC0) and Newey-West (HAC)
// covariance estimators, plus information criteria used for lag selection.

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::stats {

using math::Matrix;
using math::Vector;

enum class CovType {
  Classic,    // sigma^2 (X'X)^-1
  HC0,        // White (1980) heteroskedasticity-consistent
  NeweyWest,  // Newey & West (1987) Bartlett-kernel HAC
};

struct OLSResult {
  Vector beta;    // coefficient estimates
  Vector se;      // standard errors under the requested covariance
  Vector tstat;   // beta / se
  Vector resid;   // y - X beta
  Matrix cov;     // coefficient covariance matrix
  double sigma2 = 0;  // residual variance ssr / (n - k)
  double ssr = 0;
  double r2 = 0;
  double adj_r2 = 0;
  double loglik = 0;  // Gaussian log-likelihood at the MLE of sigma^2
  double aic = 0;
  double bic = 0;
  std::size_t nobs = 0;
  std::size_t k = 0;
  int hac_lags = 0;
};

/// Newey-West automatic bandwidth floor(4 (n/100)^(2/9)).
int newey_west_default_lags(std::size_t n);

/// Fit y = X beta + e. X must already contain a constant column if desired.
/// nw_lags < 0 selects the automatic bandwidth when cov == NeweyWest.
OLSResult ols(const Matrix& X, const Vector& y, CovType cov = CovType::Classic, int nw_lags = -1);

/// Prepend a column of ones.
Matrix add_constant(const Matrix& X);

/// Build a design matrix from column vectors (all of equal length).
Matrix from_columns(const std::vector<Vector>& cols);

/// Residuals of a multivariate regression Y ~ X (each column of Y separately).
Matrix residualize(const Matrix& Y, const Matrix& X);

}  // namespace qm::stats
