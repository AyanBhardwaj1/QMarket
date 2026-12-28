#include "qm/pricing/black_scholes.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "qm/math/optimize.hpp"
#include "qm/math/special.hpp"

namespace qm::pricing {

using math::norm_cdf;
using math::norm_pdf;

namespace {
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
}

double black_price(OptionType type, double F, double K, double T, double sigma, double df) {
  const double w = payoff_sign(type);
  const double sd = sigma * std::sqrt(std::max(T, 0.0));
  if (sd <= 0.0 || K <= 0.0) return df * std::max(w * (F - K), 0.0);
  const double d1 = std::log(F / K) / sd + 0.5 * sd;
  const double d2 = d1 - sd;
  return df * w * (F * norm_cdf(w * d1) - K * norm_cdf(w * d2));
}

double bs_price(OptionType type, double S, double K, double T, double r, double q, double sigma) {
  const double F = S * std::exp((r - q) * T);
  return black_price(type, F, K, T, sigma, std::exp(-r * T));
}

Greeks bs_greeks(OptionType type, double S, double K, double T, double r, double q, double sigma) {
  Greeks g;
  const double w = payoff_sign(type);
  const double dq = std::exp(-q * T), dr = std::exp(-r * T);
  const double sqT = std::sqrt(T);
  const double sd = sigma * sqT;
  if (T <= 0.0 || sd <= 0.0) {
    g.price = std::max(w * (S * dq - K * dr), 0.0);
    g.delta = (w * (S * dq - K * dr) > 0) ? w * dq : 0.0;
    return g;
  }
  const double d1 = (std::log(S / K) + (r - q) * T) / sd + 0.5 * sd;
  const double d2 = d1 - sd;
  const double nd1 = norm_pdf(d1);
  const double Nwd1 = norm_cdf(w * d1), Nwd2 = norm_cdf(w * d2);
  g.price = w * (S * dq * Nwd1 - K * dr * Nwd2);
  g.delta = w * dq * Nwd1;
  g.gamma = dq * nd1 / (S * sd);
  g.vega = S * dq * nd1 * sqT;
  g.theta = -S * dq * nd1 * sigma / (2.0 * sqT) - w * r * K * dr * Nwd2 + w * q * S * dq * Nwd1;
  g.rho = w * K * T * dr * Nwd2;
  g.vanna = -dq * nd1 * d2 / sigma;
  g.volga = g.vega * d1 * d2 / sigma;
  return g;
}

double bachelier_price(OptionType type, double F, double K, double T, double sigma_n, double df) {
  const double w = payoff_sign(type);
  const double sd = sigma_n * std::sqrt(std::max(T, 0.0));
  if (sd <= 0.0) return df * std::max(w * (F - K), 0.0);
  const double d = (F - K) / sd;
  return df * (w * (F - K) * norm_cdf(w * d) + sd * norm_pdf(d));
}

double bachelier_vega(double F, double K, double T, double sigma_n, double df) {
  const double sqT = std::sqrt(T);
  const double sd = sigma_n * sqT;
  if (sd <= 0.0) return 0.0;
  return df * sqT * norm_pdf((F - K) / sd);
}

double implied_vol(OptionType type, double price, double S, double K, double T, double r, double q,
                   const ImpliedVolOptions& opt) {
  if (!(T > 0.0) || !(S > 0.0) || !(K > 0.0) || !std::isfinite(price)) return kNaN;
  const double df = std::exp(-r * T);
  const double F = S * std::exp((r - q) * T);
  const double b = price / df;  // undiscounted (forward) premium
  const double w = payoff_sign(type);
  const double intrinsic = std::max(w * (F - K), 0.0);
  const double upper = type == OptionType::Call ? F : K;
  const double scale = std::max(F, K);
  if (b < intrinsic - 1e-14 * scale || b >= upper) return kNaN;

  // Map to the out-of-the-money option: its premium carries the information.
  OptionType otm = type;
  double target = b;
  if (type == OptionType::Call && F > K) otm = OptionType::Put, target = b - (F - K);
  else if (type == OptionType::Put && K > F) otm = OptionType::Call, target = b + (F - K);
  if (target <= 0.0) return 0.0;

  const double sqT = std::sqrt(T);
  auto value = [&](double s) { return black_price(otm, F, K, T, s, 1.0); };
  auto vega = [&](double s) {
    const double sd = s * sqT;
    const double d1 = std::log(F / K) / sd + 0.5 * sd;
    return F * norm_pdf(d1) * sqT;
  };

  double lo = 0.0, hi = opt.sigma_max;
  if (value(hi) < target) return kNaN;

  // Corrado-Miller (1996) initial guess, in total-vol units, from the call premium.
  const double c = otm == OptionType::Call ? target : target + (F - K);
  const double h = c - 0.5 * (F - K);
  const double rad = h * h - (F - K) * (F - K) / std::numbers::pi;
  double s = math::kSqrt2Pi / (F + K) * (h + std::sqrt(std::max(rad, 0.0))) / sqT;
  if (!(s > 0.0) || !std::isfinite(s) || rad < 0.0) {
    // Manaster-Koehler inflection point: guarantees convergence of Newton on C(s).
    s = std::sqrt(2.0 * std::fabs(std::log(F / K)) / T);
    if (!(s > 0.0)) s = 0.2;
  }
  s = std::clamp(s, 1e-4, hi * 0.5);

  const double log_target = std::log(target);
  for (int it = 0; it < opt.max_iter; ++it) {
    const double v = value(s);
    if (!(v > 0.0)) {  // underflow: too small a vol
      lo = s;
      s = std::min(2.0 * s, 0.5 * (lo + hi));
      continue;
    }
    const double f = std::log(v) - log_target;
    if (f == 0.0) return s;
    if (f > 0) hi = s;
    else lo = s;
    const double fp = vega(s) / v;
    double sn = (fp > 0 && std::isfinite(fp)) ? s - f / fp : 0.5 * (lo + hi);
    if (!(sn >= lo && sn <= hi)) sn = 0.5 * (lo + hi);  // safeguard: stay inside the bracket
    if (std::fabs(sn - s) < opt.tol) return sn;
    s = sn;
  }
  // Fallback: Brent on the premium itself.
  try {
    return math::brent_root([&](double x) { return value(x) - target; }, lo, hi, opt.tol, 300);
  } catch (...) {
    return kNaN;
  }
}

double bachelier_implied_vol(OptionType type, double price, double F, double K, double T,
                             double df) {
  if (!(T > 0.0)) return kNaN;
  const double w = payoff_sign(type);
  const double b = price / df;
  const double intrinsic = std::max(w * (F - K), 0.0);
  if (b < intrinsic - 1e-14 * std::max(std::fabs(F), std::fabs(K))) return kNaN;
  if (b <= intrinsic) return 0.0;
  auto f = [&](double s) { return bachelier_price(type, F, K, T, s, 1.0) - b; };
  const double sqT = std::sqrt(T);
  double lo = 0.0, hi = std::max(1e-8, 2.0 * b * math::kSqrt2Pi / sqT);
  while (f(hi) < 0) lo = hi, hi *= 2.0;
  double s = std::clamp(b * math::kSqrt2Pi / sqT, lo + 1e-16, hi);
  for (int it = 0; it < 100; ++it) {
    const double fs = f(s);
    if (fs == 0.0) return s;
    if (fs > 0) hi = s;
    else lo = s;
    const double v = bachelier_vega(F, K, T, s, 1.0);
    double sn = v > 0 ? s - fs / v : 0.5 * (lo + hi);
    if (!(sn >= lo && sn <= hi)) sn = 0.5 * (lo + hi);
    if (std::fabs(sn - s) < 1e-14 * std::max(1.0, s)) return sn;
    s = sn;
  }
  return s;
}

}  // namespace qm::pricing
