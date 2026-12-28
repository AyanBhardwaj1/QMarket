#pragma once
// Implied-volatility surface parameterisations and static-arbitrage diagnostics.
//
//  * Raw SVI (Gatheral 2004): w(k) = a + b ( rho (k-m) + sqrt((k-m)^2 + sigma^2) )
//    in total implied variance w = sigma_BS^2 T and log-moneyness k = ln(K/F).
//  * Calibration: quasi-explicit reduction (De Marco & Martini / Zeliade 2009):
//    for fixed (m, sigma) the slice is linear in (a, d, c) -> exact constrained
//    least squares on the cone c >= |d|; outer Nelder-Mead on (m, log sigma);
//    final Levenberg-Marquardt polish on all five raw parameters.
//  * Butterfly arbitrage: Durrleman's condition g(k) >= 0 (Gatheral & Jacquier 2014).
//  * Calendar arbitrage: total variance non-decreasing in T at fixed k.
//  * SSVI (Gatheral & Jacquier 2014) with power-law phi and its sufficient
//    no-arbitrage conditions (Theorems 4.1 and 4.2), and exact SSVI -> raw SVI map.
//  * Dupire local variance from the total-variance surface (Gatheral 2006, eq. 1.10).

#include <functional>
#include <utility>
#include <vector>

namespace qm::vol {

struct SviRaw {
  double a = 0.04, b = 0.1, rho = -0.3, m = 0.0, sigma = 0.1;

  double w(double k) const noexcept;    // total implied variance
  double dw(double k) const noexcept;   // dw/dk
  double d2w(double k) const noexcept;  // d2w/dk2
  /// Parameter domain: b >= 0, |rho| < 1, sigma > 0, a + b sigma sqrt(1-rho^2) >= 0.
  bool admissible() const noexcept;
  /// Minimum of w over k (closed form).
  double min_variance() const noexcept;
};

/// Durrleman's function g(k); a slice is free of butterfly arbitrage iff g >= 0
/// (together with d_+(k) -> -infinity as k -> +infinity).
double durrleman_g(double w, double dw, double d2w, double k) noexcept;
double svi_g(const SviRaw& s, double k) noexcept;

struct ButterflyReport {
  bool arbitrage_free = true;
  double min_g = 0.0;
  double argmin_k = 0.0;
};
ButterflyReport check_butterfly(const SviRaw& s, double kmin = -3.0, double kmax = 3.0, int n = 2001);

struct CalendarReport {
  bool arbitrage_free = true;
  double worst_gap = 0.0;  // min_k (w_far(k) - w_near(k))
  double argmin_k = 0.0;
};
CalendarReport check_calendar(const SviRaw& near, const SviRaw& far, double kmin = -3.0, double kmax = 3.0,
                              int n = 2001);

struct SviFit {
  SviRaw params;
  double rmse_w = 0.0;  // RMSE in total variance
  bool converged = false;
};
/// Fit one slice to (k_i, w_i) with optional weights.
SviFit calibrate_svi(const std::vector<double>& k, const std::vector<double>& w,
                     const std::vector<double>& weights = {});

/// SSVI with power-law curvature phi(theta) = eta / (theta^gamma (1+theta)^(1-gamma)).
struct SsviPowerLaw {
  double rho = -0.4, eta = 1.0, gamma = 0.4;

  double phi(double theta) const noexcept;
  double w(double k, double theta) const noexcept;
  /// The SSVI slice at ATM total variance theta as raw SVI parameters.
  SviRaw slice(double theta) const noexcept;
  /// Gatheral-Jacquier Thm 4.2 sufficient butterfly conditions at theta.
  bool butterfly_free(double theta) const noexcept;
  /// Thm 4.1: calendar-free iff theta(T) non-decreasing and
  /// 0 <= d(theta phi)/dtheta <= (1 + sqrt(1-rho^2)) phi / rho^2.
  bool calendar_free(double theta_min, double theta_max, int n = 400) const noexcept;
};

using TotalVarianceFn = std::function<double(double k, double T)>;

/// Dupire local variance sigma_loc^2(k, T) from w(k, T), by finite differences:
///   sigma_loc^2 = (dw/dT) / g(k)   with g the Durrleman denominator.
double dupire_local_variance(const TotalVarianceFn& w, double k, double T, double hk = 1e-4,
                             double hT = 1e-5);

/// SSVI surface with a user-supplied ATM total-variance term structure theta(T).
class SsviSurface {
 public:
  SsviSurface(SsviPowerLaw p, std::function<double(double)> theta) : p_(p), theta_(std::move(theta)) {}
  double w(double k, double T) const { return p_.w(k, theta_(T)); }
  double implied_vol(double k, double T) const;
  double local_variance(double k, double T) const;
  const SsviPowerLaw& params() const noexcept { return p_; }

 private:
  SsviPowerLaw p_;
  std::function<double(double)> theta_;
};

}  // namespace qm::vol
