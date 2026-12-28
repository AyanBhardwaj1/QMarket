#pragma once
// Descriptive statistics: batch moments, quantiles, autocorrelation and a
// numerically stable streaming accumulator (Welford / Pébay higher moments).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <vector>

namespace qm::stats {

inline double mean(const std::vector<double>& x) {
  if (x.empty()) return std::numeric_limits<double>::quiet_NaN();
  double m = 0.0;
  std::size_t k = 0;
  for (double v : x) m += (v - m) / static_cast<double>(++k);  // stable running mean
  return m;
}

/// Sample variance (ddof = 1 by default).
inline double variance(const std::vector<double>& x, int ddof = 1) {
  const std::size_t n = x.size();
  if (n <= static_cast<std::size_t>(ddof)) return std::numeric_limits<double>::quiet_NaN();
  const double m = mean(x);
  double s = 0.0, c = 0.0;  // two-pass with compensation term
  for (double v : x) {
    s += (v - m) * (v - m);
    c += v - m;
  }
  return (s - c * c / static_cast<double>(n)) / static_cast<double>(n - static_cast<std::size_t>(ddof));
}

inline double stddev(const std::vector<double>& x, int ddof = 1) { return std::sqrt(variance(x, ddof)); }

/// Sample skewness (biased, population moment estimator g1).
inline double skewness(const std::vector<double>& x) {
  const double m = mean(x);
  double m2 = 0, m3 = 0;
  for (double v : x) {
    const double d = v - m;
    m2 += d * d;
    m3 += d * d * d;
  }
  const double n = static_cast<double>(x.size());
  m2 /= n;
  m3 /= n;
  return m3 / std::pow(m2, 1.5);
}

/// Excess kurtosis (biased estimator g2 = m4/m2^2 - 3).
inline double excess_kurtosis(const std::vector<double>& x) {
  const double m = mean(x);
  double m2 = 0, m4 = 0;
  for (double v : x) {
    const double d2 = (v - m) * (v - m);
    m2 += d2;
    m4 += d2 * d2;
  }
  const double n = static_cast<double>(x.size());
  m2 /= n;
  m4 /= n;
  return m4 / (m2 * m2) - 3.0;
}

inline double covariance(const std::vector<double>& x, const std::vector<double>& y, int ddof = 1) {
  if (x.size() != y.size()) throw std::invalid_argument("covariance: size mismatch");
  const double mx = mean(x), my = mean(y);
  double s = 0.0;
  for (std::size_t i = 0; i < x.size(); ++i) s += (x[i] - mx) * (y[i] - my);
  return s / static_cast<double>(x.size() - static_cast<std::size_t>(ddof));
}

inline double correlation(const std::vector<double>& x, const std::vector<double>& y) {
  return covariance(x, y) / (stddev(x) * stddev(y));
}

/// Quantile with linear interpolation between order statistics (R type 7).
inline double quantile(std::vector<double> x, double q) {
  if (x.empty()) return std::numeric_limits<double>::quiet_NaN();
  std::sort(x.begin(), x.end());
  const double h = (static_cast<double>(x.size()) - 1.0) * std::clamp(q, 0.0, 1.0);
  const auto lo = static_cast<std::size_t>(std::floor(h));
  const auto hi = std::min(lo + 1, x.size() - 1);
  return x[lo] + (h - static_cast<double>(lo)) * (x[hi] - x[lo]);
}

inline double autocorrelation(const std::vector<double>& x, std::size_t lag) {
  const std::size_t n = x.size();
  if (lag >= n) return std::numeric_limits<double>::quiet_NaN();
  const double m = mean(x);
  double num = 0, den = 0;
  for (std::size_t i = 0; i < n; ++i) den += (x[i] - m) * (x[i] - m);
  for (std::size_t i = lag; i < n; ++i) num += (x[i] - m) * (x[i - lag] - m);
  return num / den;
}

/// Simple returns -> log returns etc.
inline std::vector<double> diff(const std::vector<double>& x) {
  std::vector<double> d;
  if (x.size() < 2) return d;
  d.reserve(x.size() - 1);
  for (std::size_t i = 1; i < x.size(); ++i) d.push_back(x[i] - x[i - 1]);
  return d;
}
inline std::vector<double> log_returns(const std::vector<double>& p) {
  std::vector<double> r;
  if (p.size() < 2) return r;
  r.reserve(p.size() - 1);
  for (std::size_t i = 1; i < p.size(); ++i) r.push_back(std::log(p[i] / p[i - 1]));
  return r;
}

/// Streaming mean/variance/skew/kurtosis (Pébay 2008 update formulas). O(1) per sample.
class RunningStats {
 public:
  void push(double x) noexcept {
    const double n1 = static_cast<double>(n_);
    ++n_;
    const double n = static_cast<double>(n_);
    const double delta = x - m1_;
    const double dn = delta / n;
    const double dn2 = dn * dn;
    const double t1 = delta * dn * n1;
    m1_ += dn;
    m4_ += t1 * dn2 * (n * n - 3 * n + 3) + 6 * dn2 * m2_ - 4 * dn * m3_;
    m3_ += t1 * dn * (n - 2) - 3 * dn * m2_;
    m2_ += t1;
    min_ = std::min(min_, x);
    max_ = std::max(max_, x);
  }
  std::size_t count() const noexcept { return n_; }
  double mean() const noexcept { return m1_; }
  double variance() const noexcept { return n_ > 1 ? m2_ / static_cast<double>(n_ - 1) : 0.0; }
  double stddev() const noexcept { return std::sqrt(variance()); }
  double skewness() const noexcept {
    return m2_ > 0 ? std::sqrt(static_cast<double>(n_)) * m3_ / std::pow(m2_, 1.5) : 0.0;
  }
  double excess_kurtosis() const noexcept {
    return m2_ > 0 ? static_cast<double>(n_) * m4_ / (m2_ * m2_) - 3.0 : 0.0;
  }
  double min() const noexcept { return min_; }
  double max() const noexcept { return max_; }

 private:
  std::size_t n_ = 0;
  double m1_ = 0, m2_ = 0, m3_ = 0, m4_ = 0;
  double min_ = std::numeric_limits<double>::infinity();
  double max_ = -std::numeric_limits<double>::infinity();
};

}  // namespace qm::stats
