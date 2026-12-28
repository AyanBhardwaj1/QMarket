#include "qm/pricing/rough_bergomi.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "qm/core/rng.hpp"

namespace qm::pricing {

RoughBergomi::RoughBergomi(const RoughBergomiParams& p, double T, const RoughBergomiOptions& opt)
    : p_(p), T_(T), opt_(opt) {
  if (!(p.H > 0.0 && p.H < 0.5)) throw std::invalid_argument("RoughBergomi: H must be in (0, 1/2)");
  if (opt.steps < 2) throw std::invalid_argument("RoughBergomi: steps >= 2");
  const int N = opt.steps;
  dt_ = T / N;
  a_ = p.H - 0.5;
  // Covariance of (int_cell dW, int_cell (t_{i+1}-s)^a dW) over one cell.
  const double v11 = dt_;
  const double v12 = std::pow(dt_, a_ + 1.0) / (a_ + 1.0);
  const double v22 = std::pow(dt_, 2.0 * a_ + 1.0) / (2.0 * a_ + 1.0);
  c11_ = std::sqrt(v11);
  c21_ = v12 / c11_;
  c22_ = std::sqrt(std::max(v22 - c21_ * c21_, 0.0));
  // Optimal evaluation points b_k (BLP 2017, Prop. 2.8).
  G_.assign(static_cast<std::size_t>(N) + 1, 0.0);
  for (int k = 2; k <= N; ++k) {
    const double bk = std::pow((std::pow(k, a_ + 1.0) - std::pow(k - 1.0, a_ + 1.0)) / (a_ + 1.0), 1.0 / a_);
    G_[static_cast<std::size_t>(k)] = std::pow(bk * dt_, a_);
  }
  // Discrete variance of W~_{t_i} = sqrt(2a+1) * Y_i.
  var_.assign(static_cast<std::size_t>(N) + 1, 0.0);
  double cum = 0.0;
  for (int i = 1; i <= N; ++i) {
    if (i >= 2) cum += G_[static_cast<std::size_t>(i)] * G_[static_cast<std::size_t>(i)] * dt_;
    var_[static_cast<std::size_t>(i)] = (2.0 * a_ + 1.0) * (v22 + cum);
  }
}

RoughBergomi::Simulation RoughBergomi::simulate() const {
  const int N = opt_.steps;
  const auto n = static_cast<std::size_t>(N);
  const std::size_t base = opt_.antithetic ? opt_.paths / 2 : opt_.paths;
  const double sq = std::sqrt(2.0 * a_ + 1.0), rho = p_.rho, rhob = std::sqrt(1.0 - rho * rho);
  const double sdt = std::sqrt(dt_);

  // Compensators: exact discrete variance, or the continuous-time t^{2H}.
  std::vector<double> comp(n + 1);
  for (std::size_t i = 0; i <= n; ++i) {
    const double t = static_cast<double>(i) * dt_;
    comp[i] = 0.5 * p_.eta * p_.eta * (opt_.exact_compensator ? var_[i] : std::pow(t, 2.0 * p_.H));
  }

  Simulation sim;
  sim.ST.reserve(opt_.antithetic ? 2 * base : base);
  sim.mean_V.assign(n + 1, 0.0);
  sim.times.resize(n + 1);
  for (std::size_t i = 0; i <= n; ++i) sim.times[i] = static_cast<double>(i) * dt_;

  Rng rng(opt_.seed);
  std::vector<double> x0(n), x1(n), w2(n), V(n + 1);
  auto run = [&](double sgn) {
    V[0] = p_.xi0;
    for (std::size_t i = 1; i <= n; ++i) {
      double y = sgn * x1[i - 1];
      for (std::size_t k = 2; k <= i; ++k) y += G_[k] * sgn * x0[i - k];
      V[i] = p_.xi0 * std::exp(p_.eta * sq * y - comp[i]);
    }
    double lnS = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      const double dB = rho * sgn * x0[i] + rhob * sgn * w2[i];
      lnS += std::sqrt(V[i]) * dB - 0.5 * V[i] * dt_;
    }
    for (std::size_t i = 0; i <= n; ++i) sim.mean_V[i] += V[i];
    sim.ST.push_back(std::exp(lnS));
  };
  for (std::size_t p = 0; p < base; ++p) {
    for (std::size_t i = 0; i < n; ++i) {
      const double z1 = rng.normal(), z2 = rng.normal();
      x0[i] = c11_ * z1;
      x1[i] = c21_ * z1 + c22_ * z2;
      w2[i] = sdt * rng.normal();
    }
    run(1.0);
    if (opt_.antithetic) run(-1.0);
  }
  for (auto& v : sim.mean_V) v /= static_cast<double>(sim.ST.size());
  return sim;
}

std::vector<double> RoughBergomi::implied_vols(const std::vector<double>& log_strikes) const {
  const Simulation sim = simulate();
  std::vector<double> out;
  out.reserve(log_strikes.size());
  for (double k : log_strikes) {
    const double K = std::exp(k);
    const OptionType t = k >= 0 ? OptionType::Call : OptionType::Put;  // OTM side
    double sum = 0.0;
    for (double s : sim.ST) sum += std::max(payoff_sign(t) * (s - K), 0.0);
    const double px = sum / static_cast<double>(sim.ST.size());
    out.push_back(implied_vol(t, px, 1.0, K, T_, 0.0, 0.0));
  }
  return out;
}

}  // namespace qm::pricing
