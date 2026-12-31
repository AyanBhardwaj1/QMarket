#pragma once
// Random sampling for the goal planner: gamma, Student-t and a streaming
// stationary bootstrap.

#include <cstddef>
#include <vector>

#include "qm/core/rng.hpp"

namespace qm::app {

/// Gamma(shape, 1) by Marsaglia & Tsang (2000), with the U^(1/shape) boost for
/// shape < 1. Requires shape > 0.
double sample_gamma(double shape, Rng& rng);

/// Standard Student-t with `dof` > 0 degrees of freedom: Z / sqrt(V / dof)
/// with V ~ chi^2(dof) = 2 Gamma(dof / 2).
double sample_student_t(double dof, Rng& rng);

/// Student-t rescaled to unit variance (requires dof > 2):
/// t * sqrt((dof - 2) / dof). Above 1000 degrees of freedom it is a normal.
double sample_unit_student_t(double dof, Rng& rng);

/// One path of the Politis & Romano (1994) stationary bootstrap, drawn one
/// value at a time. Each draw continues the current block (circularly) and a
/// new block starts at a uniform random index with probability
/// 1 / mean_block, so block lengths are geometric with that mean. This is the
/// algorithm of stats::stationary_bootstrap_sample, restated as a stream so a
/// path can be longer than the history and need not be stored.
class StationaryBootstrapStream {
 public:
  StationaryBootstrapStream() = default;
  /// `history` must outlive the stream and be non-empty.
  StationaryBootstrapStream(const std::vector<double>* history, double mean_block, Rng& rng);
  double next(Rng& rng) noexcept;

 private:
  const std::vector<double>* x_ = nullptr;
  double p_new_ = 1.0;
  std::size_t idx_ = 0;
  bool started_ = false;
};

}  // namespace qm::app
