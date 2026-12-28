#pragma once
// Sobol' low-discrepancy sequence (Sobol' 1967; Antonov & Saleev 1979 Gray-code
// construction) with Joe & Kuo (2008) direction numbers for up to 1024
// dimensions, plus optional random digital shift (Owen-style randomisation
// light) for unbiased QMC error estimation over independent replications.

#include <cstdint>
#include <vector>

namespace qm::math {

class Sobol {
 public:
  static constexpr unsigned kMaxDim = 1024;
  static constexpr unsigned kBits = 32;

  /// `shift_seed == 0` gives the plain (deterministic) sequence; any other
  /// value XORs every coordinate with an independent uniform 32-bit word.
  /// The first point (all zeros, before shifting) is skipped by default.
  explicit Sobol(unsigned dim, std::uint64_t shift_seed = 0, bool skip_origin = true);

  unsigned dim() const noexcept { return dim_; }
  std::uint64_t index() const noexcept { return index_; }

  /// Next point in (0,1)^dim.
  void next(double* out);
  std::vector<double> next();

  /// Next point as raw 32-bit integers (before the +1/2 centring).
  const std::vector<std::uint32_t>& next_raw();

  /// Skip ahead n points (O(n) Gray-code steps, O(1) memory).
  void skip(std::uint64_t n);

  /// Direction numbers V_1..V_32 of dimension d (0-based), for testing.
  const std::uint32_t* directions(unsigned d) const noexcept { return &v_[d * kBits]; }

  /// Degree and interior coefficients of the primitive polynomial of dim d (d >= 1).
  static void polynomial(unsigned d, unsigned& degree, unsigned& coeffs);

 private:
  void advance();

  unsigned dim_;
  std::uint64_t index_ = 0;
  std::vector<std::uint32_t> v_;      // dim * 32 direction numbers
  std::vector<std::uint32_t> x_;      // current Gray-code state
  std::vector<std::uint32_t> shift_;  // digital shift
  std::vector<std::uint32_t> out_;    // shifted state
};

}  // namespace qm::math
