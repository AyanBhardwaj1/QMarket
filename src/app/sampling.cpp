#include "qm/app/sampling.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace qm::app {

double sample_gamma(double shape, Rng& rng) {
  if (!(shape > 0.0)) throw std::invalid_argument("sample_gamma: shape must be positive");
  if (shape < 1.0) {
    // Gamma(a) = Gamma(a + 1) * U^(1/a)  (Marsaglia & Tsang, section 6).
    const double u = rng.uniform();
    return sample_gamma(shape + 1.0, rng) * std::pow(u, 1.0 / shape);
  }
  const double d = shape - 1.0 / 3.0, c = 1.0 / std::sqrt(9.0 * d);
  for (;;) {
    double x, v;
    do {
      x = rng.normal();
      v = 1.0 + c * x;
    } while (v <= 0.0);
    v = v * v * v;
    const double u = rng.uniform();
    // Squeeze first, then the exact log test.
    if (u < 1.0 - 0.0331 * (x * x) * (x * x)) return d * v;
    if (std::log(u) < 0.5 * x * x + d * (1.0 - v + std::log(v))) return d * v;
  }
}

double sample_student_t(double dof, Rng& rng) {
  if (!(dof > 0.0)) throw std::invalid_argument("sample_student_t: dof must be positive");
  const double z = rng.normal();
  const double chi2 = 2.0 * sample_gamma(0.5 * dof, rng);
  return z / std::sqrt(chi2 / dof);
}

double sample_unit_student_t(double dof, Rng& rng) {
  if (!(dof > 2.0)) throw std::invalid_argument("sample_unit_student_t: dof must exceed 2");
  if (dof > 1000.0) return rng.normal();
  return sample_student_t(dof, rng) * std::sqrt((dof - 2.0) / dof);
}

StationaryBootstrapStream::StationaryBootstrapStream(const std::vector<double>* history, double mean_block, Rng& rng)
    : x_(history), p_new_(1.0 / std::max(mean_block, 1.0)) {
  if (!x_ || x_->empty()) throw std::invalid_argument("StationaryBootstrapStream: empty history");
  idx_ = static_cast<std::size_t>(rng.below(x_->size()));
}

double StationaryBootstrapStream::next(Rng& rng) noexcept {
  if (started_) {
    if (rng.uniform() < p_new_)
      idx_ = static_cast<std::size_t>(rng.below(x_->size()));
    else
      idx_ = (idx_ + 1) % x_->size();
  }
  started_ = true;
  return (*x_)[idx_];
}

}  // namespace qm::app
