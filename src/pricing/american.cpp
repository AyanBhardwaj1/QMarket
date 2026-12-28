#include "qm/pricing/american.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::pricing {

namespace {

// Peizer-Pratt method-2 inversion of the normal CDF for the LR tree.
double peizer_pratt(double z, int n) {
  const double dn = n;
  const double t = z / (dn + 1.0 / 3.0 + 0.1 / (dn + 1.0));
  const double s = std::sqrt(0.25 - 0.25 * std::exp(-t * t * (dn + 1.0 / 6.0)));
  return 0.5 + (z >= 0 ? s : -s);
}

}  // namespace

double binomial_price(OptionType type, double S, double K, double T, double r, double q, double sigma,
                      int steps, bool american, Lattice lattice) {
  if (steps < 1) throw std::invalid_argument("binomial_price: steps >= 1");
  int n = steps;
  if (lattice == Lattice::LeisenReimer && n % 2 == 0) ++n;  // LR requires an odd number of steps
  const double dt = T / n;
  const double growth = std::exp((r - q) * dt), disc = std::exp(-r * dt);
  double u, d, p;
  if (lattice == Lattice::CRR) {
    u = std::exp(sigma * std::sqrt(dt));
    d = 1.0 / u;
    p = (growth - d) / (u - d);
  } else {
    const double sd = sigma * std::sqrt(T);
    const double d1 = (std::log(S / K) + (r - q) * T) / sd + 0.5 * sd;
    const double d2 = d1 - sd;
    p = peizer_pratt(d2, n);
    const double pbar = peizer_pratt(d1, n);
    u = growth * pbar / p;
    d = (growth - p * u) / (1.0 - p);
  }
  if (!(p > 0.0 && p < 1.0)) throw std::domain_error("binomial_price: non-arbitrage-free lattice");
  const double w = payoff_sign(type);
  std::vector<double> v(static_cast<std::size_t>(n) + 1);
  const double ud = u / d;
  double Sj = S * std::pow(d, n);
  for (int j = 0; j <= n; ++j, Sj *= ud) v[static_cast<std::size_t>(j)] = std::max(w * (Sj - K), 0.0);
  const double pu = disc * p, pd = disc * (1.0 - p);
  for (int i = n - 1; i >= 0; --i) {
    double Si = S * std::pow(d, i);
    for (int j = 0; j <= i; ++j, Si *= ud) {
      const auto jj = static_cast<std::size_t>(j);
      const double cont = pu * v[jj + 1] + pd * v[jj];
      v[jj] = american ? std::max(cont, w * (Si - K)) : cont;
    }
  }
  return v[0];
}

MCResult lsm_american_gbm(OptionType type, double S, double K, double T, double r, double q,
                          double sigma, const LsmOptions& opt) {
  const int M = opt.exercise_dates;
  const std::size_t half = opt.antithetic ? opt.paths / 2 : opt.paths;
  const std::size_t N = opt.antithetic ? 2 * half : half;
  const double dt = T / M, disc = std::exp(-r * dt);
  const double mu = (r - q - 0.5 * sigma * sigma) * dt, sd = sigma * std::sqrt(dt);
  const double w = payoff_sign(type);

  // Simulate all paths (normalised by K for a well-conditioned regression).
  std::vector<double> X(N * static_cast<std::size_t>(M + 1));
  auto at = [&](std::size_t path, int t) -> double& { return X[path * static_cast<std::size_t>(M + 1) + static_cast<std::size_t>(t)]; };
  Rng rng(opt.seed);
  for (std::size_t i = 0; i < half; ++i) {
    double a = S / K, b = S / K;
    at(i, 0) = a;
    if (opt.antithetic) at(half + i, 0) = b;
    for (int t = 1; t <= M; ++t) {
      const double z = rng.normal();
      a *= std::exp(mu + sd * z);
      at(i, t) = a;
      if (opt.antithetic) {
        b *= std::exp(mu - sd * z);
        at(half + i, t) = b;
      }
    }
  }

  const int deg = opt.basis_degree;
  auto basis = [&](double x, double* out) {
    if (opt.basis == LsmBasis::Monomial) {
      double p = 1.0;
      for (int k = 0; k <= deg; ++k) out[k] = p, p *= x;
    } else {  // weighted Laguerre e^{-x/2} L_k(x), plus a constant term
      const double e = std::exp(-0.5 * x);
      double l0 = 1.0, l1 = 1.0 - x;
      out[0] = 1.0;
      if (deg >= 1) out[1] = e * l0;
      if (deg >= 2) out[2] = e * l1;
      for (int k = 2; k < deg; ++k) {
        const double l2 = ((2.0 * k - 1.0 - x) * l1 - (k - 1.0) * l0) / k;
        out[k + 1] = e * l2;
        l0 = l1, l1 = l2;
      }
    }
  };

  // Cash flows (in units of K), discounted back to the current date as we go.
  std::vector<double> cf(N);
  for (std::size_t i = 0; i < N; ++i) cf[i] = std::max(w * (at(i, M) - 1.0), 0.0);
  const std::size_t nb = static_cast<std::size_t>(deg) + 1;
  std::vector<std::size_t> itm;
  std::vector<double> phi(nb);
  for (int t = M - 1; t >= 1; --t) {
    for (auto& c : cf) c *= disc;
    itm.clear();
    for (std::size_t i = 0; i < N; ++i)
      if (w * (at(i, t) - 1.0) > 0.0) itm.push_back(i);
    if (itm.size() < 4 * nb) continue;
    math::Matrix A(itm.size(), nb);
    math::Vector y(itm.size());
    for (std::size_t k = 0; k < itm.size(); ++k) {
      basis(at(itm[k], t), A.row(k));
      y[k] = cf[itm[k]];
    }
    const math::Vector beta = math::lstsq(A, y);
    for (std::size_t k = 0; k < itm.size(); ++k) {
      const std::size_t i = itm[k];
      basis(at(i, t), phi.data());
      double cont = 0.0;
      for (std::size_t j = 0; j < nb; ++j) cont += beta[j] * phi[j];
      const double ex = w * (at(i, t) - 1.0);
      if (ex > cont) cf[i] = ex;
    }
  }
  for (auto& c : cf) c *= disc;
  // Exercise at t = 0 is allowed: compare with immediate intrinsic value.
  stats::RunningStats rs;
  if (opt.antithetic)
    for (std::size_t i = 0; i < half; ++i) rs.push(0.5 * (cf[i] + cf[half + i]) * K);
  else
    for (std::size_t i = 0; i < N; ++i) rs.push(cf[i] * K);
  MCResult res{rs.mean(), rs.stddev() / std::sqrt(static_cast<double>(rs.count())), rs.count()};
  res.price = std::max(res.price, std::max(w * (S - K), 0.0));
  return res;
}

}  // namespace qm::pricing
