#include "qm/app/estimation.hpp"

#include <stdexcept>

#include "qm/risk/covariance.hpp"

namespace qm::app {

bool is_cov_method(std::string_view m) noexcept {
  return m == "sample" || m == "ledoit_wolf" || m == "ledoit_wolf_cc" || m == "denoised";
}

CovEstimate estimate_covariance(const math::Matrix& X, std::string_view method) {
  if (!is_cov_method(method)) throw std::invalid_argument("unknown covariance method");
  if (X.rows() < 3 || X.cols() == 0) throw std::invalid_argument("estimate_covariance: too few observations");
  CovEstimate e;
  if (X.cols() == 1 || method == "sample") {
    e.cov = risk::sample_covariance(X);
  } else if (method == "ledoit_wolf") {
    risk::ShrinkageResult s = risk::ledoit_wolf_identity(X);
    e.cov = std::move(s.cov);
    e.shrinkage = s.intensity;
  } else if (method == "ledoit_wolf_cc") {
    risk::ShrinkageResult s = risk::ledoit_wolf_constant_correlation(X);
    e.cov = std::move(s.cov);
    e.shrinkage = s.intensity;
  } else {
    risk::DenoiseResult d = risk::marchenko_pastur_denoise(X);
    e.cov = std::move(d.cov);
    e.n_signal = d.n_signal;
  }
  const std::size_t n = e.cov.rows();
  double avg = 0.0;
  for (std::size_t i = 0; i < n; ++i) avg += e.cov(i, i);
  avg /= static_cast<double>(n);
  for (std::size_t i = 0; i < n; ++i) e.cov(i, i) += 1e-10 * avg;
  return e;
}

std::optional<std::size_t> first_constant_column(const math::Matrix& X) noexcept {
  for (std::size_t j = 0; j < X.cols(); ++j) {
    bool constant = true;
    for (std::size_t t = 1; t < X.rows() && constant; ++t) constant = X(t, j) == X(0, j);
    if (constant) return j;
  }
  return std::nullopt;
}

}  // namespace qm::app
