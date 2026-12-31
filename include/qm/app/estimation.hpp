#pragma once
// Covariance estimation by name, as selected by the "cov_method" request field.

#include <optional>
#include <string>
#include <string_view>

#include "qm/math/linalg.hpp"

namespace qm::app {

struct CovEstimate {
  math::Matrix cov;                 // per-period (daily) covariance
  std::optional<double> shrinkage;  // Ledoit-Wolf intensity, when applicable
  std::size_t n_signal = 0;         // eigenvalues kept above the Marchenko-Pastur edge ("denoised")
};

/// sample | ledoit_wolf | ledoit_wolf_cc | denoised
bool is_cov_method(std::string_view method) noexcept;

/// Covariance of the columns of X (rows are observations). Single-asset
/// inputs fall back to the sample variance, where shrinkage is undefined. A
/// ridge of 1e-10 times the average variance is added to the diagonal so
/// that a numerically singular sample covariance (more assets than
/// observations, duplicated columns) can still be inverted.
CovEstimate estimate_covariance(const math::Matrix& X, std::string_view method);

/// Index of the first column of X whose values are all equal (zero variance
/// breaks every correlation-based estimator), if any.
std::optional<std::size_t> first_constant_column(const math::Matrix& X) noexcept;

}  // namespace qm::app
