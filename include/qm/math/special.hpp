#pragma once
// Special functions used throughout pricing / statistics.

#include <cmath>
#include <limits>
#include <numbers>

namespace qm::math {

inline constexpr double kSqrt2 = std::numbers::sqrt2;
inline constexpr double kInvSqrt2Pi = 0.398942280401432677939946059934;  // 1/sqrt(2*pi)
inline constexpr double kSqrt2Pi = 2.50662827463100050241576528481;

inline double norm_pdf(double x) noexcept { return kInvSqrt2Pi * std::exp(-0.5 * x * x); }

/// Standard normal CDF via erfc: accurate in both tails (no cancellation).
inline double norm_cdf(double x) noexcept { return 0.5 * std::erfc(-x / kSqrt2); }

/// Inverse standard normal CDF. Acklam's rational approximation (rel err
/// 1.15e-9) followed by one Halley refinement step -> ~1e-15 accuracy.
inline double inv_norm_cdf(double p) noexcept {
  if (p <= 0.0) return -std::numeric_limits<double>::infinity();
  if (p >= 1.0) return std::numeric_limits<double>::infinity();
  static constexpr double a[] = {-3.969683028665376e+01, 2.209460984245205e+02,
                                 -2.759285104469687e+02, 1.383577518672690e+02,
                                 -3.066479806614716e+01, 2.506628277459239e+00};
  static constexpr double b[] = {-5.447609879822406e+01, 1.615858368580409e+02,
                                 -1.556989798598866e+02, 6.680131188771972e+01,
                                 -1.328068155288572e+01};
  static constexpr double c[] = {-7.784894002430293e-03, -3.223964580411365e-01,
                                 -2.400758277161838e+00, -2.549732539343734e+00,
                                 4.374664141464968e+00,  2.938163982698783e+00};
  static constexpr double d[] = {7.784695709041462e-03, 3.224671290700398e-01,
                                 2.445134137142996e+00, 3.754408661907416e+00};
  constexpr double p_low = 0.02425;
  double x;
  if (p < p_low) {
    const double q = std::sqrt(-2.0 * std::log(p));
    x = (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
        ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0);
  } else if (p <= 1.0 - p_low) {
    const double q = p - 0.5;
    const double r = q * q;
    x = (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r + a[5]) * q /
        (((((b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1.0);
  } else {
    const double q = std::sqrt(-2.0 * std::log1p(-p));
    x = -(((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
        ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0);
  }
  // Halley step on f(x) = Phi(x) - p
  const double e = norm_cdf(x) - p;
  const double u = e * kSqrt2Pi * std::exp(0.5 * x * x);
  x -= u / (1.0 + 0.5 * x * u);
  return x;
}

/// Bivariate-free helpers
inline double sqr(double x) noexcept { return x * x; }

/// Student-t CDF with nu degrees of freedom via the regularized incomplete beta.
double student_t_cdf(double t, double nu);
/// Regularized incomplete beta I_x(a,b) (Lentz continued fraction).
double inc_beta(double a, double b, double x);
/// Regularized lower incomplete gamma P(a,x).
double inc_gamma_p(double a, double x);
/// Chi-square CDF with k degrees of freedom.
inline double chi2_cdf(double x, double k) { return x <= 0 ? 0.0 : inc_gamma_p(0.5 * k, 0.5 * x); }

}  // namespace qm::math
