#pragma once
// Order-flow signals.
//
//  * Order Flow Imbalance (Cont, Kukanov & Stoikov 2014, "The price impact of
//    order book events"): net change in queue sizes at the best quotes,
//      e_n = 1{Pb_n >= Pb_{n-1}} qb_n - 1{Pb_n <= Pb_{n-1}} qb_{n-1}
//          - 1{Pa_n <= Pa_{n-1}} qa_n + 1{Pa_n >= Pa_{n-1}} qa_{n-1}.
//    Price changes are ~linear in OFI with slope inversely proportional to depth.
//  * Multi-level OFI (Xu, Gould & Howison 2019; Kolm, Turiel & Westray 2023):
//    the same construction applied to the m-th best level.
//  * VPIN (Easley, López de Prado & O'Hara 2012): volume-synchronised
//    probability of informed trading with bulk-volume classification.

#include <cmath>
#include <deque>
#include <vector>

#include "qm/lob/snapshot.hpp"
#include "qm/math/special.hpp"

namespace qm::signals {

/// OFI contribution of the m-th level between two snapshots (m = 0 is the touch).
inline double ofi_level(const lob::DepthSnapshot& prev, const lob::DepthSnapshot& cur, int m = 0) {
  double e = 0.0;
  const auto mm = static_cast<std::size_t>(m);
  if (m < prev.n_bids && m < cur.n_bids) {
    const auto& pb = prev.bids[mm];
    const auto& cb = cur.bids[mm];
    if (cb.price >= pb.price) e += static_cast<double>(cb.qty);
    if (cb.price <= pb.price) e -= static_cast<double>(pb.qty);
  }
  if (m < prev.n_asks && m < cur.n_asks) {
    const auto& pa = prev.asks[mm];
    const auto& ca = cur.asks[mm];
    if (ca.price <= pa.price) e -= static_cast<double>(ca.qty);
    if (ca.price >= pa.price) e += static_cast<double>(pa.qty);
  }
  return e;
}

/// Integrated multi-level OFI tracker: accumulates OFI per level over a window.
class OfiAccumulator {
 public:
  explicit OfiAccumulator(int levels = lob::DepthSnapshot::kDepth) : levels_(levels), acc_(static_cast<std::size_t>(levels), 0.0) {}

  void update(const lob::DepthSnapshot& cur) {
    if (has_prev_)
      for (int m = 0; m < levels_; ++m) acc_[static_cast<std::size_t>(m)] += ofi_level(prev_, cur, m);
    prev_ = cur;
    has_prev_ = true;
  }
  /// OFI at level m accumulated since the last reset().
  double ofi(int m = 0) const { return acc_[static_cast<std::size_t>(m)]; }
  /// Depth-normalised integrated OFI across levels (equal weights).
  double integrated() const {
    double s = 0;
    for (double v : acc_) s += v;
    return s / static_cast<double>(levels_);
  }
  void reset() { std::fill(acc_.begin(), acc_.end(), 0.0); }
  int levels() const noexcept { return levels_; }

 private:
  int levels_;
  std::vector<double> acc_;
  lob::DepthSnapshot prev_{};
  bool has_prev_ = false;
};

/// VPIN with bulk volume classification over time bars.
class Vpin {
 public:
  /// bucket_volume: volume per bucket; window: number of buckets averaged.
  /// sigma: std of bar price changes (<= 0 -> estimated online, EWMA).
  Vpin(double bucket_volume, int window, double sigma = 0.0)
      : vb_(bucket_volume), n_(window), sigma_(sigma), online_(sigma <= 0) {}

  void on_bar(double price_change, double volume) {
    if (online_) {
      var_ = seen_ ? 0.98 * var_ + 0.02 * price_change * price_change : price_change * price_change;
      seen_ = true;
      sigma_ = std::sqrt(std::max(var_, 1e-12));
    }
    const double buy_frac = math::norm_cdf(price_change / std::max(sigma_, 1e-12));
    double v = volume;
    while (v > 0) {
      const double take = std::min(v, vb_ - filled_);
      buy_ += take * buy_frac;
      sell_ += take * (1.0 - buy_frac);
      filled_ += take;
      v -= take;
      if (filled_ >= vb_ - 1e-9) {
        imbalances_.push_back(std::fabs(buy_ - sell_));
        if (static_cast<int>(imbalances_.size()) > n_) imbalances_.pop_front();
        buy_ = sell_ = filled_ = 0.0;
      }
    }
  }
  bool ready() const noexcept { return static_cast<int>(imbalances_.size()) == n_; }
  double value() const {
    if (imbalances_.empty()) return 0.0;
    double s = 0;
    for (double x : imbalances_) s += x;
    return s / (static_cast<double>(imbalances_.size()) * vb_);
  }

 private:
  double vb_;
  int n_;
  double sigma_;
  bool online_;
  double var_ = 0.0;
  bool seen_ = false;
  double buy_ = 0, sell_ = 0, filled_ = 0;
  std::deque<double> imbalances_;
};

}  // namespace qm::signals
