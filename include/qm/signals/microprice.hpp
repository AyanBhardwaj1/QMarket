#pragma once
// The micro-price of Stoikov (2018), "The micro-price: a high-frequency
// estimator of future prices", Quantitative Finance 18(12).
//
// The micro-price is the limit of expected future mid-prices conditional on
// the current queue imbalance I and spread S:
//     P_micro = M + g*(I, S),   g* = sum_{i>=1} B^{i-1} g1,
//     g1 = (1 - Q)^{-1} R K,    B = (1 - Q)^{-1} T,
// where, over the discretised state x = (I-bucket, spread):
//   Q_xy = P(dM = 0, X' = y | X = x)      (no mid move)
//   R_xk = P(dM = k | X = x)              (mid moves by k, k in K)
//   T_xy = P(dM != 0, X' = y | X = x)     (mid moved, landed in y)
// Data are symmetrised (I -> 1 - I, dM -> -dM) so g* is antisymmetric and the
// series converges. Estimated from fixed-interval book samples.

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::signals {

struct BookSample {
  double mid;      // ticks (may be x.5)
  double bid_qty;
  double ask_qty;
  int spread;      // ticks
};

class MicropriceModel {
 public:
  explicit MicropriceModel(int imbalance_buckets = 10, int max_spread = 2);

  /// Fit from a time series of (equally spaced) book samples.
  /// Transitions with |dM| > 1 tick or spreads > max_spread are discarded.
  void fit(const std::vector<BookSample>& samples);

  bool fitted() const noexcept { return fitted_; }
  int buckets() const noexcept { return nb_; }
  int max_spread() const noexcept { return ns_; }
  std::size_t transitions_used() const noexcept { return used_; }

  /// Micro-price adjustment g*(I, S) in ticks (0 if S outside the grid).
  double adjustment(double imbalance, int spread) const;
  double microprice(double mid, double imbalance, int spread) const {
    return mid + adjustment(imbalance, spread);
  }
  /// First-order term g1 (expected next mid change) for diagnostics.
  double first_order(double imbalance, int spread) const;
  int series_terms() const noexcept { return terms_; }

 private:
  int state(double imbalance, int spread) const;
  int nb_, ns_;
  bool fitted_ = false;
  std::size_t used_ = 0;
  int terms_ = 0;
  math::Vector g_, g1_;
};

}  // namespace qm::signals
