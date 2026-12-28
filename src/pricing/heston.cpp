#include "qm/pricing/heston.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

#include "qm/math/optimize.hpp"
#include "qm/pricing/quadrature.hpp"

namespace qm::pricing {

using cd = std::complex<double>;

namespace {
// Plain complex multiply/divide. std::complex operator* and operator/ follow
// C99 Annex G (NaN/inf recovery via __muldc3/__divdc3), several times slower;
// all quantities here are finite and well scaled.
inline cd cmul(cd a, cd b) noexcept {
  return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
}
inline cd cdiv(cd a, cd b) noexcept {
  const double inv = 1.0 / (b.real() * b.real() + b.imag() * b.imag());
  return {(a.real() * b.real() + a.imag() * b.imag()) * inv, (a.imag() * b.real() - a.real() * b.imag()) * inv};
}
// Principal-branch elementary functions without the special-value handling of
// libm's cexp/clog/csqrt (inputs here are always finite and non-zero).
inline cd cexp_fast(cd z) noexcept {
  const double m = std::exp(z.real());
  return {m * std::cos(z.imag()), m * std::sin(z.imag())};
}
inline cd clog_fast(cd z) noexcept {
  return {0.5 * std::log(z.real() * z.real() + z.imag() * z.imag()), std::atan2(z.imag(), z.real())};
}
inline cd csqrt_fast(cd z) noexcept {
  const double x = z.real(), y = z.imag();
  const double r = std::sqrt(x * x + y * y);
  if (r == 0.0) return {0.0, 0.0};
  if (x >= 0.0) {
    const double t = std::sqrt(0.5 * (r + x));
    return {t, 0.5 * y / t};
  }
  const double t = std::sqrt(0.5 * (r - x));
  return {0.5 * std::fabs(y) / t, std::copysign(t, y)};
}
}  // namespace

cd heston_cf(cd u, double T, double r, double q, const HestonParams& p) {
  const double s2 = p.sigma * p.sigma;
  const cd iu(-u.imag(), u.real());
  const cd xi(p.kappa - p.rho * p.sigma * iu.real(), -p.rho * p.sigma * iu.imag());
  const cd d = csqrt_fast(cmul(xi, xi) + s2 * (iu + cmul(u, u)));
  const cd xm = xi - d;
  const cd g = cdiv(xm, xi + d);
  const cd e = cexp_fast(-T * d);
  const cd one_ge = 1.0 - cmul(g, e);
  const cd A = (p.kappa * p.theta / s2) * (T * xm - 2.0 * clog_fast(cdiv(one_ge, 1.0 - g)));
  const cd B = (p.v0 / s2) * cdiv(cmul(xm, 1.0 - e), one_ge);
  return cexp_fast(((r - q) * T) * iu + A + B);
}

Cumulants heston_cumulants(double T, double r, double q, const HestonParams& p) {
  auto Psi = [&](double u) { return std::log(heston_cf(cd(u, 0.0), T, r, q, p)); };
  const double h = 1e-3;
  const cd ph = Psi(h);
  const double c1 = ph.imag() / h;
  const double c2 = -2.0 * ph.real() / (h * h);
  const double h4 = 0.05;
  const double c4 = 2.0 * (Psi(2.0 * h4) - 4.0 * Psi(h4)).real() / std::pow(h4, 4);
  return {c1, std::max(c2, 1e-12), std::max(c4, 0.0)};
}

namespace {

// COS expansion of the put payoff for each strike on the common z-range [a,b],
// z = ln(S_T / S_0). Returns discounted put prices.
std::vector<double> cos_puts(double S, const std::vector<double>& K, double T, double r, double q,
                             const HestonParams& p, const CosOptions& opt) {
  const Cumulants c = heston_cumulants(T, r, q, p);
  const double width = opt.L * std::sqrt(c.c2 + std::sqrt(c.c4));
  const double a = c.c1 - width, b = c.c1 + width;
  const double ba = b - a;
  const int N = opt.N;

  // Pre-compute Re{phi(u_k) e^{-i u_k a}} once per term; reuse across strikes.
  std::vector<double> u(N);
  std::vector<cd> phi(N);
  for (int k = 0; k < N; ++k) {
    u[k] = k * std::numbers::pi / ba;
    phi[k] = cmul(heston_cf(cd(u[k], 0.0), T, r, q, p), cd(std::cos(u[k] * a), -std::sin(u[k] * a)));
  }

  std::vector<double> out(K.size());
  const double disc = std::exp(-r * T);
  for (std::size_t j = 0; j < K.size(); ++j) {
    const double x = std::log(S / K[j]);
    const double cup = std::clamp(-x, a, b);  // put pays for z < -x
    if (cup <= a) {
      out[j] = 0.0;
      continue;
    }
    const double ecup = std::exp(cup), ea = std::exp(a), ex = std::exp(x);
    // cos/sin(k * th) by rotation recurrence, re-anchored every 64 terms.
    const double th = std::numbers::pi * (cup - a) / ba;
    const double c1 = std::cos(th), s1 = std::sin(th);
    double cs = 1.0, sn = 0.0, sum = 0.0;
    for (int k = 0; k < N; ++k) {
      if (k > 0) {
        if ((k & 63) == 0) {
          cs = std::cos(k * th), sn = std::sin(k * th);
        } else {
          const double cn = cs * c1 - sn * s1;
          sn = sn * c1 + cs * s1;
          cs = cn;
        }
      }
      const double uk = u[k];
      // chi_k(a, cup) = int_a^cup e^z cos(u (z - a)) dz
      const double chi = (cs * ecup - ea + uk * sn * ecup) / (1.0 + uk * uk);
      // psi_k(a, cup) = int_a^cup cos(u (z - a)) dz
      const double psi = k == 0 ? (cup - a) : sn / uk;
      const double Vk = psi - ex * chi;
      const double term = phi[k].real() * Vk;
      sum += (k == 0 ? 0.5 : 1.0) * term;
    }
    out[j] = std::max(disc * K[j] * (2.0 / ba) * sum, 0.0);
  }
  return out;
}

}  // namespace

std::vector<double> heston_price_cos(OptionType type, double S, const std::vector<double>& K, double T,
                                     double r, double q, const HestonParams& p, const CosOptions& opt) {
  std::vector<double> v = cos_puts(S, K, T, r, q, p, opt);
  if (type == OptionType::Call) {
    const double fs = S * std::exp(-q * T), dr = std::exp(-r * T);
    for (std::size_t j = 0; j < K.size(); ++j) v[j] = std::max(v[j] + fs - K[j] * dr, 0.0);
  }
  return v;
}

double heston_price_cos(OptionType type, double S, double K, double T, double r, double q,
                        const HestonParams& p, const CosOptions& opt) {
  return heston_price_cos(type, S, std::vector<double>{K}, T, r, q, p, opt)[0];
}

double heston_price_reference(OptionType type, double S, double K, double T, double r, double q,
                              const HestonParams& p, double u_max, int panels) {
  const cd i(0.0, 1.0);
  const double x = std::log(S / K);
  const double fwd_growth = std::exp((r - q) * T);
  auto f1 = [&](double u) {
    const cd v = std::exp(i * u * x) * heston_cf(cd(u, -1.0), T, r, q, p) / (i * u * fwd_growth);
    return v.real();
  };
  auto f2 = [&](double u) {
    const cd v = std::exp(i * u * x) * heston_cf(cd(u, 0.0), T, r, q, p) / (i * u);
    return v.real();
  };
  const double P1 = 0.5 + gauss_legendre_composite(f1, 0.0, u_max, panels) / std::numbers::pi;
  const double P2 = 0.5 + gauss_legendre_composite(f2, 0.0, u_max, panels) / std::numbers::pi;
  const double call = S * std::exp(-q * T) * P1 - K * std::exp(-r * T) * P2;
  if (type == OptionType::Call) return call;
  return call - S * std::exp(-q * T) + K * std::exp(-r * T);
}

HestonCalibration calibrate_heston(double S, double r, double q, const std::vector<VolQuote>& quotes,
                                   const HestonParams& initial, const CosOptions& opt) {
  if (quotes.size() < 5) throw std::invalid_argument("calibrate_heston: need >= 5 quotes");
  struct Prepared {
    OptionType type;
    double K, T, price, vega;
  };
  std::vector<Prepared> mk;
  mk.reserve(quotes.size());
  for (const auto& qt : quotes) {
    const double F = S * std::exp((r - q) * qt.T);
    const OptionType t = qt.K >= F ? OptionType::Call : OptionType::Put;  // OTM side
    const Greeks g = bs_greeks(t, S, qt.K, qt.T, r, q, qt.vol);
    mk.push_back({t, qt.K, qt.T, g.price, std::max(g.vega, 1e-8 * S)});
  }
  auto unpack = [](const math::Vector& x) { return HestonParams{x[0], x[1], x[2], x[3], x[4]}; };
  auto residuals = [&](const math::Vector& x) {
    const HestonParams hp = unpack(x);
    math::Vector res(mk.size());
    for (std::size_t j = 0; j < mk.size(); ++j) {
      const double model = heston_price_cos(mk[j].type, S, mk[j].K, mk[j].T, r, q, hp, opt);
      res[j] = (model - mk[j].price) / mk[j].vega;
    }
    return res;
  };
  math::LMOptions lm;
  lm.lower = {1e-4, 1e-2, 1e-4, 1e-2, -0.999};
  lm.upper = {2.0, 20.0, 2.0, 5.0, 0.999};
  lm.max_iter = 300;
  const auto fit = math::levenberg_marquardt(
      residuals, {initial.v0, initial.kappa, initial.theta, initial.sigma, initial.rho}, lm);

  HestonCalibration out;
  out.params = unpack(fit.x);
  out.iterations = fit.iterations;
  out.converged = fit.converged;
  double se = 0.0;
  for (std::size_t j = 0; j < mk.size(); ++j) {
    const double model = heston_price_cos(mk[j].type, S, mk[j].K, mk[j].T, r, q, out.params, opt);
    const double iv = implied_vol(mk[j].type, model, S, mk[j].K, mk[j].T, r, q);
    se += (iv - quotes[j].vol) * (iv - quotes[j].vol);
  }
  out.rmse_vol = std::sqrt(se / static_cast<double>(mk.size()));
  return out;
}

}  // namespace qm::pricing
