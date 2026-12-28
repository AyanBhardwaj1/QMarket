#pragma once
// Optimal market-making models and their online calibration.
//
//  * Avellaneda & Stoikov (2008), "High-frequency trading in a limit order
//    book": reservation price r = s - q gamma sigma^2 tau and total spread
//    gamma sigma^2 tau + (2/gamma) ln(1 + gamma/k).
//  * Guéant, Lehalle & Fernandez-Tapia (2013), "Dealing with the inventory
//    risk": asymptotic closed-form quotes for the infinite-horizon problem
//    with exponential fill intensity Lambda(delta) = A exp(-k delta):
//      delta_b(q) = c1 + (2q + 1)/2 * c2,  delta_a(q) = c1 - (2q - 1)/2 * c2
//      c1 = (1/gamma) ln(1 + gamma/k)
//      c2 = sqrt( sigma^2 gamma / (2 A k) * (1 + gamma/k)^(1 + k/gamma) )
//  * FillIntensityEstimator: non-parametric estimate of Lambda(delta) from
//    the tape (how often market orders reach depth delta), then a log-linear
//    least-squares fit for (A, k) - the standard calibration in practice.
//  * EwmaVolatility: per-second variance of the mid from fixed sampling.

#include <cmath>
#include <vector>

namespace qm::strategy {

struct ASQuote {
  double reservation;
  double half_spread;
  double bid;
  double ask;
};

inline ASQuote avellaneda_stoikov(double mid, double q, double sigma, double gamma, double k, double tau) {
  const double r = mid - q * gamma * sigma * sigma * tau;
  const double spread = gamma * sigma * sigma * tau + (2.0 / gamma) * std::log1p(gamma / k);
  return {r, 0.5 * spread, r - 0.5 * spread, r + 0.5 * spread};
}

struct GlftCoefficients {
  double c1;  // inventory-neutral half spread
  double c2;  // skew per unit of inventory
};

inline GlftCoefficients glft_coefficients(double sigma, double gamma, double A, double k) {
  const double c1 = std::log1p(gamma / k) / gamma;
  const double c2 = std::sqrt(sigma * sigma * gamma / (2.0 * A * k) * std::pow(1.0 + gamma / k, 1.0 + k / gamma));
  return {c1, c2};
}

/// Optimal (bid, ask) distances from the fair price for inventory q (in quote units).
inline std::pair<double, double> glft_offsets(double q, const GlftCoefficients& c) {
  return {c.c1 + (2.0 * q + 1.0) * 0.5 * c.c2, c.c1 - (2.0 * q - 1.0) * 0.5 * c.c2};
}

class FillIntensityEstimator {
 public:
  /// Depth grid (ticks from mid) at which intensities are tracked.
  explicit FillIntensityEstimator(std::vector<double> grid = {0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0});

  /// A market order (aggregated over its fills) reached `depth` ticks from the pre-trade mid.
  void on_market_order(double depth);
  void add_time(double dt) { elapsed_ += dt; }
  double elapsed() const noexcept { return elapsed_; }

  struct Fit {
    double A = 0.0;  // intensity at the mid (1/s)
    double k = 0.0;  // decay (1/tick)
    double r2 = 0.0;
    bool ok = false;
  };
  /// Weighted log-linear least squares on grid points with >= min_count hits.
  Fit fit(double min_count = 5.0) const;
  const std::vector<double>& grid() const noexcept { return grid_; }
  const std::vector<double>& counts() const noexcept { return counts_; }

 private:
  std::vector<double> grid_, counts_;
  double elapsed_ = 0.0;
};

class EwmaVolatility {
 public:
  explicit EwmaVolatility(double halflife_samples = 60.0) : lambda_(std::exp(-std::log(2.0) / halflife_samples)) {}
  /// Feed the mid at regular-ish intervals; dt in seconds.
  void update(double mid, double dt) {
    if (has_ && dt > 0) {
      const double r2 = (mid - last_) * (mid - last_) / dt;
      var_ = n_ == 0 ? r2 : lambda_ * var_ + (1.0 - lambda_) * r2;
      ++n_;
    }
    last_ = mid;
    has_ = true;
  }
  double variance_per_sec() const noexcept { return var_; }
  double sigma() const noexcept { return std::sqrt(var_); }
  int samples() const noexcept { return n_; }

 private:
  double lambda_;
  double var_ = 0.0, last_ = 0.0;
  bool has_ = false;
  int n_ = 0;
};

}  // namespace qm::strategy
