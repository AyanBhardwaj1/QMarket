#include "qm/pricing/sabr.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "qm/math/optimize.hpp"

namespace qm::pricing {

namespace {

// chi(z) = log((sqrt(1 - 2 rho z + z^2) + z - rho) / (1 - rho)), series near 0.
double chi(double z, double rho) {
  if (std::fabs(z) < 1e-7) return z + 0.5 * rho * z * z;
  return std::log((std::sqrt(1.0 - 2.0 * rho * z + z * z) + z - rho) / (1.0 - rho));
}

}  // namespace

double sabr_implied_vol(double F, double K, double T, const SabrParams& p, SabrFormula formula) {
  const double a = p.alpha, b = p.beta, rho = p.rho, nu = p.nu;
  const double omb = 1.0 - b;
  const double fk = F * K;
  const double fkb = std::pow(fk, 0.5 * omb);
  const double lfk = std::log(F / K);
  const double corr = 1.0 + (omb * omb * a * a / (24.0 * fkb * fkb) + 0.25 * rho * b * nu * a / fkb +
                             (2.0 - 3.0 * rho * rho) * nu * nu / 24.0) *
                                T;
  if (formula == SabrFormula::Hagan2002) {
    const double l2 = lfk * lfk;
    const double denom = fkb * (1.0 + omb * omb * l2 / 24.0 + std::pow(omb, 4) * l2 * l2 / 1920.0);
    const double z = (nu / a) * fkb * lfk;
    const double zx = std::fabs(z) < 1e-12 ? 1.0 : z / chi(z, rho);
    return a / denom * zx * corr;
  }
  // Obloj (2008)
  if (std::fabs(lfk) < 1e-12) return a / std::pow(F, omb) * corr;
  const double z = omb > 1e-12 ? nu * (std::pow(F, omb) - std::pow(K, omb)) / (a * omb) : nu * lfk / a;
  double lead;
  if (std::fabs(z) < 1e-12) {  // nu -> 0: CEV leading term
    lead = omb > 1e-12 ? a * omb * lfk / (std::pow(F, omb) - std::pow(K, omb)) : a;
  } else {
    lead = nu * lfk / chi(z, rho);
  }
  return lead * corr;
}

SabrCalibration calibrate_sabr(double F, double T, double beta, const std::vector<SabrQuote>& quotes,
                               SabrFormula formula) {
  if (quotes.size() < 3) throw std::invalid_argument("calibrate_sabr: need >= 3 quotes");
  const auto atm = std::min_element(quotes.begin(), quotes.end(), [&](const SabrQuote& x, const SabrQuote& y) {
    return std::fabs(std::log(x.K / F)) < std::fabs(std::log(y.K / F));
  });
  const double alpha0 = atm->vol * std::pow(F, 1.0 - beta);
  auto residuals = [&](const math::Vector& x) {
    const SabrParams sp{x[0], beta, x[1], x[2]};
    math::Vector r(quotes.size());
    for (std::size_t i = 0; i < quotes.size(); ++i)
      r[i] = quotes[i].weight * (sabr_implied_vol(F, quotes[i].K, T, sp, formula) - quotes[i].vol);
    return r;
  };
  math::LMOptions lm;
  lm.lower = {1e-6, -0.999, 1e-4};
  lm.upper = {10.0, 0.999, 10.0};
  // Multi-start over rho to avoid the (rho, nu) ridge local minima.
  SabrCalibration best;
  double best_f = 1e300;
  for (double rho0 : {-0.5, 0.0, 0.5}) {
    const auto fit = math::levenberg_marquardt(residuals, {alpha0, rho0, 0.5}, lm);
    if (fit.fx < best_f) {
      best_f = fit.fx;
      best.params = {fit.x[0], beta, fit.x[1], fit.x[2]};
      best.iterations = fit.iterations;
      best.converged = fit.converged;
    }
  }
  double se = 0.0;
  for (const auto& qt : quotes) {
    const double e = sabr_implied_vol(F, qt.K, T, best.params, formula) - qt.vol;
    se += e * e;
  }
  best.rmse_vol = std::sqrt(se / static_cast<double>(quotes.size()));
  return best;
}

}  // namespace qm::pricing
