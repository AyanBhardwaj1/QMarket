#include "qm/pricing/heston.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

#include "qm/math/optimize.hpp"
#include "qm/pricing/quadrature.hpp"

namespace qm::pricing {

using cd = std::complex<double>;

cd heston_cf(cd u, double T, double r, double q, const HestonParams& p) {
  const cd i(0.0, 1.0);
  const double s2 = p.sigma * p.sigma;
  const cd xi = p.kappa - p.rho * p.sigma * i * u;
  const cd d = std::sqrt(xi * xi + s2 * (i * u + u * u));
  const cd g = (xi - d) / (xi + d);
  const cd e = std::exp(-d * T);
  const cd A = (p.kappa * p.theta / s2) * ((xi - d) * T - 2.0 * std::log((1.0 - g * e) / (1.0 - g)));
  const cd B = (p.v0 / s2) * (xi - d) * (1.0 - e) / (1.0 - g * e);
  return std::exp(i * u * ((r - q) * T) + A + B);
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
// z = ln(S_T / S_0). Returns undiscounted put values divided by nothing (raw).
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
    phi[k] = heston_cf(cd(u[k], 0.0), T, r, q, p) * std::exp(cd(0.0, -u[k] * a));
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
    const double ecup = std::exp(cup), ea = std::exp(a);
    double sum = 0.0;
    for (int k = 0; k < N; ++k) {
      const double uk = u[k];
      const double cs = std::cos(uk * (cup - a)), sn = std::sin(uk * (cup - a));
      // chi_k(a, cup) = int_a^cup e^z cos(u (z - a)) dz
      const double chi = (cs * ecup - ea + uk * sn * ecup) / (1.0 + uk * uk);
      // psi_k(a, cup) = int_a^cup cos(u (z - a)) dz
      const double psi = k == 0 ? (cup - a) : sn / uk;
      const double Vk = psi - std::exp(x) * chi;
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
