#pragma once
// Latency measurement: a log-linear bucketed histogram (HdrHistogram-style,
// ~1.5% relative precision, constant memory) plus a steady-clock stopwatch.

#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

namespace qm {

class LatencyHistogram {
  // Values are bucketed by (exponent, 64 linear sub-buckets) -> <= 1/64 rel error.
  static constexpr int kSub = 64;
  static constexpr int kExp = 48;

 public:
  void record(std::uint64_t v) noexcept {
    ++counts_[index(v)];
    ++total_;
    sum_ += v;
    if (v > max_) max_ = v;
    if (v < min_) min_ = v;
  }
  std::uint64_t count() const noexcept { return total_; }
  double mean() const noexcept { return total_ ? static_cast<double>(sum_) / static_cast<double>(total_) : 0.0; }
  std::uint64_t max() const noexcept { return max_; }
  std::uint64_t min() const noexcept { return total_ ? min_ : 0; }

  /// Value at quantile q in [0,1] (upper edge of the containing bucket).
  std::uint64_t percentile(double q) const noexcept {
    if (!total_) return 0;
    const auto target = static_cast<std::uint64_t>(q * static_cast<double>(total_ - 1)) + 1;
    std::uint64_t acc = 0;
    for (std::size_t i = 0; i < counts_.size(); ++i) {
      acc += counts_[i];
      if (acc >= target) {
        const std::uint64_t v = upper(i);
        return v < max_ ? v : max_;
      }
    }
    return max_;
  }

  std::string summary(const char* unit = "ns") const {
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "n=%llu mean=%.1f%s p50=%llu p90=%llu p99=%llu p99.9=%llu max=%llu",
                  static_cast<unsigned long long>(total_), mean(), unit,
                  static_cast<unsigned long long>(percentile(0.50)),
                  static_cast<unsigned long long>(percentile(0.90)),
                  static_cast<unsigned long long>(percentile(0.99)),
                  static_cast<unsigned long long>(percentile(0.999)),
                  static_cast<unsigned long long>(max_));
    return buf;
  }

 private:
  static std::size_t index(std::uint64_t v) noexcept {
    if (v < kSub) return static_cast<std::size_t>(v);
    const int msb = 63 - std::countl_zero(v);  // >= 6
    const int shift = msb - 6;
    const auto sub = static_cast<std::size_t>((v >> shift) & (kSub - 1));
    const auto e = static_cast<std::size_t>(shift + 1);
    const std::size_t idx = e * kSub + sub;
    return idx < kSub * kExp ? idx : kSub * kExp - 1;
  }
  static std::uint64_t upper(std::size_t idx) noexcept {
    if (idx < kSub) return idx;
    const std::size_t e = idx / kSub, sub = idx % kSub;
    const int shift = static_cast<int>(e) - 1;
    return ((std::uint64_t{kSub} | sub) << shift) + ((std::uint64_t{1} << shift) - 1);
  }

  std::array<std::uint64_t, kSub * kExp> counts_{};
  std::uint64_t total_ = 0, sum_ = 0, max_ = 0, min_ = ~std::uint64_t{0};
};

class Stopwatch {
 public:
  using clock = std::chrono::steady_clock;
  Stopwatch() : t0_(clock::now()) {}
  void reset() { t0_ = clock::now(); }
  std::int64_t elapsed_ns() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t0_).count();
  }
  double elapsed_s() const { return static_cast<double>(elapsed_ns()) * 1e-9; }

 private:
  clock::time_point t0_;
};

/// Prevent the optimiser from discarding a computed value in benchmarks.
template <class T>
inline void do_not_optimize(T const& value) {
  asm volatile("" : : "r,m"(value) : "memory");
}

}  // namespace qm
