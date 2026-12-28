#include "qm/pricing/monte_carlo.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/sobol.hpp"
#include "qm/math/special.hpp"
#include "qm/pricing/brownian_bridge.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::pricing {

using math::inv_norm_cdf;
using math::norm_cdf;

namespace {

MCResult finish(const stats::RunningStats& rs) {
  return {rs.mean(), rs.stddev() / std::sqrt(static_cast<double>(rs.count())), rs.count()};
}

inline double payoff(OptionType t, double x, double K) {
  return std::max(payoff_sign(t) * (x - K), 0.0);
}

// Control-variate accumulator: estimates E[Y] using X with known mean mu_x.
struct ControlVariate {
  double n = 0, sy = 0, sx = 0, syy = 0, sxx = 0, sxy = 0;
  void push(double y, double x) {
    n += 1;
    sy += y, sx += x, syy += y * y, sxx += x * x, sxy += x * y;
  }
  MCResult result(double mu_x) const {
    const double my = sy / n, mx = sx / n;
    const double vxx = (sxx - n * mx * mx) / (n - 1);
    const double vxy = (sxy - n * mx * my) / (n - 1);
    const double vyy = (syy - n * my * my) / (n - 1);
    const double beta = vxx > 0 ? vxy / vxx : 0.0;
    const double var = std::max(vyy - 2 * beta * vxy + beta * beta * vxx, 0.0);
    return {my - beta * (mx - mu_x), std::sqrt(var / n), static_cast<std::size_t>(n)};
  }
};

}  // namespace

MCResult mc_european_gbm(OptionType type, double S, double K, double T, double r, double q, double sigma,
                         std::size_t paths, std::uint64_t seed, bool antithetic) {
  Rng rng(seed);
  const double drift = std::log(S) + (r - q - 0.5 * sigma * sigma) * T;
  const double vol = sigma * std::sqrt(T), df = std::exp(-r * T);
  stats::RunningStats rs;
  const std::size_t n = antithetic ? paths / 2 : paths;
  for (std::size_t i = 0; i < n; ++i) {
    const double z = rng.normal();
    double v = payoff(type, std::exp(drift + vol * z), K);
    if (antithetic) v = 0.5 * (v + payoff(type, std::exp(drift - vol * z), K));
    rs.push(df * v);
  }
  return finish(rs);
}

double asian_geometric_price(OptionType type, double S, double K, double T, double r, double q,
                             double sigma, int fixings) {
  const double n = fixings;
  const double mu = std::log(S) + (r - q - 0.5 * sigma * sigma) * T * (n + 1.0) / (2.0 * n);
  const double var = sigma * sigma * T * (n + 1.0) * (2.0 * n + 1.0) / (6.0 * n * n);
  const double sd = std::sqrt(var);
  const double d1 = (mu - std::log(K) + var) / sd, d2 = d1 - sd;
  const double fwd = std::exp(mu + 0.5 * var), df = std::exp(-r * T);
  if (type == OptionType::Call) return df * (fwd * norm_cdf(d1) - K * norm_cdf(d2));
  return df * (K * norm_cdf(-d2) - fwd * norm_cdf(-d1));
}

MCResult mc_asian_arithmetic(OptionType type, double S, double K, double T, double r, double q,
                             double sigma, const AsianMCOptions& opt) {
  if (opt.fixings < 1) throw std::invalid_argument("mc_asian_arithmetic: fixings >= 1");
  Rng rng(opt.seed);
  const int n = opt.fixings;
  const double dt = T / n, df = std::exp(-r * T);
  const double mu = (r - q - 0.5 * sigma * sigma) * dt, sd = sigma * std::sqrt(dt);
  std::vector<double> z(static_cast<std::size_t>(n));
  auto path = [&](double sgn, double& arith, double& geo) {
    double lnS = std::log(S), sum = 0.0, lsum = 0.0;
    for (int i = 0; i < n; ++i) {
      lnS += mu + sd * sgn * z[static_cast<std::size_t>(i)];
      sum += std::exp(lnS);
      lsum += lnS;
    }
    arith = df * payoff(type, sum / n, K);
    geo = df * payoff(type, std::exp(lsum / n), K);
  };
  const std::size_t m = opt.antithetic ? opt.paths / 2 : opt.paths;
  ControlVariate cv;
  stats::RunningStats plain;
  for (std::size_t p = 0; p < m; ++p) {
    for (auto& v : z) v = rng.normal();
    double a1, g1;
    path(1.0, a1, g1);
    if (opt.antithetic) {
      double a2, g2;
      path(-1.0, a2, g2);
      a1 = 0.5 * (a1 + a2);
      g1 = 0.5 * (g1 + g2);
    }
    cv.push(a1, g1);
    plain.push(a1);
  }
  if (!opt.control_variate) return finish(plain);
  return cv.result(asian_geometric_price(type, S, K, T, r, q, sigma, n));
}

MCResult qmc_european_gbm(OptionType type, double S, double K, double T, double r, double q,
                          double sigma, const QmcOptions& opt) {
  const double drift = std::log(S) + (r - q - 0.5 * sigma * sigma) * T;
  const double vol = sigma * std::sqrt(T), df = std::exp(-r * T);
  stats::RunningStats reps;
  for (int rep = 0; rep < opt.replications; ++rep) {
    math::Sobol sob(1, opt.seed + 0x9e3779b97f4a7c15ULL * static_cast<std::uint64_t>(rep + 1), false);
    double sum = 0.0, u;
    for (std::size_t i = 0; i < opt.points; ++i) {
      sob.next(&u);
      sum += payoff(type, std::exp(drift + vol * inv_norm_cdf(u)), K);
    }
    reps.push(df * sum / static_cast<double>(opt.points));
  }
  return finish(reps);
}

MCResult qmc_asian_arithmetic(OptionType type, double S, double K, double T, double r, double q,
                              double sigma, int fixings, const QmcOptions& opt) {
  if (fixings < 1 || static_cast<unsigned>(fixings) > math::Sobol::kMaxDim)
    throw std::invalid_argument("qmc_asian_arithmetic: fixings in [1, 1024]");
  const auto n = static_cast<std::size_t>(fixings);
  std::vector<double> times(n);
  for (std::size_t i = 0; i < n; ++i) times[i] = T * static_cast<double>(i + 1) / static_cast<double>(n);
  const BrownianBridge bridge(times);
  const double df = std::exp(-r * T), lnS = std::log(S), mu = r - q - 0.5 * sigma * sigma;
  std::vector<double> u(n), z(n), W(n);
  stats::RunningStats reps;
  for (int rep = 0; rep < opt.replications; ++rep) {
    math::Sobol sob(static_cast<unsigned>(n), opt.seed + 0x9e3779b97f4a7c15ULL * static_cast<std::uint64_t>(rep + 1),
                    false);
    double sum = 0.0;
    for (std::size_t i = 0; i < opt.points; ++i) {
      sob.next(u.data());
      for (std::size_t k = 0; k < n; ++k) z[k] = inv_norm_cdf(u[k]);
      if (opt.brownian_bridge) {
        bridge.build(z.data(), W.data());
      } else {
        double w = 0.0, tp = 0.0;
        for (std::size_t k = 0; k < n; ++k) w += std::sqrt(times[k] - tp) * z[k], tp = times[k], W[k] = w;
      }
      double avg = 0.0;
      for (std::size_t k = 0; k < n; ++k) avg += std::exp(lnS + mu * times[k] + sigma * W[k]);
      sum += payoff(type, avg / static_cast<double>(n), K);
    }
    reps.push(df * sum / static_cast<double>(opt.points));
  }
  return finish(reps);
}

namespace {

// Andersen (2008) QE scheme: one step for variance and log-price.
struct QEStepper {
  double dt, drift, theta, ekd, c1, c2, k0, k1, k2, k3, k4, A, psi_c;
  bool mc;

  QEStepper(const HestonParams& p, double dt_, double r, double q, double psi_c_, bool martingale)
      : dt(dt_), drift((r - q) * dt_), theta(p.theta), psi_c(psi_c_), mc(martingale) {
    ekd = std::exp(-p.kappa * dt);
    const double s2 = p.sigma * p.sigma;
    c1 = s2 * ekd * (1.0 - ekd) / p.kappa;
    c2 = theta * s2 * (1.0 - ekd) * (1.0 - ekd) / (2.0 * p.kappa);
    constexpr double g1 = 0.5, g2 = 0.5;  // central discretisation of int V dt
    k0 = -p.rho * p.kappa * theta * dt / p.sigma;
    k1 = g1 * dt * (p.kappa * p.rho / p.sigma - 0.5) - p.rho / p.sigma;
    k2 = g2 * dt * (p.kappa * p.rho / p.sigma - 0.5) + p.rho / p.sigma;
    k3 = g1 * dt * (1.0 - p.rho * p.rho);
    k4 = g2 * dt * (1.0 - p.rho * p.rho);
    A = k2 + 0.5 * k4;
  }

  // Advances (V, lnX) using the standard normals zv (variance) and z (price).
  void step(double& V, double& lnX, double zv, double z) const {
    const double m = theta + (V - theta) * ekd;
    const double s2 = V * c1 + c2;
    const double psi = s2 / (m * m);
    double Vn, K0 = k0;
    if (psi <= psi_c) {
      const double ip = 2.0 / psi;
      const double b2 = ip - 1.0 + std::sqrt(ip) * std::sqrt(ip - 1.0);
      const double a = m / (1.0 + b2);
      const double b = std::sqrt(b2);
      Vn = a * (b + zv) * (b + zv);
      if (mc && A < 0.5 / a)
        K0 = -A * b2 * a / (1.0 - 2.0 * A * a) + 0.5 * std::log(1.0 - 2.0 * A * a) - (k1 + 0.5 * k3) * V;
    } else {
      const double p = (psi - 1.0) / (psi + 1.0);
      const double beta = (1.0 - p) / m;
      const double one_minus_u = norm_cdf(-zv);  // U = Phi(zv), antithetic-friendly
      Vn = (1.0 - one_minus_u) <= p ? 0.0 : std::log((1.0 - p) / one_minus_u) / beta;
      if (mc && A < beta) K0 = -std::log(p + beta * (1.0 - p) / (beta - A)) - (k1 + 0.5 * k3) * V;
    }
    lnX += drift + K0 + k1 * V + k2 * Vn + std::sqrt(std::max(k3 * V + k4 * Vn, 0.0)) * z;
    V = Vn;
  }
};

template <class F>
MCResult heston_qe_run(double S, double T, double r, double q, const HestonParams& p,
                       const HestonMCOptions& opt, F&& value_of_terminal) {
  if (opt.steps < 1) throw std::invalid_argument("heston QE: steps >= 1");
  const QEStepper st(p, T / opt.steps, r, q, opt.psi_c, opt.martingale_correction);
  Rng rng(opt.seed);
  stats::RunningStats rs;
  const std::size_t m = opt.antithetic ? opt.paths / 2 : opt.paths;
  const double lnS0 = std::log(S);
  for (std::size_t i = 0; i < m; ++i) {
    double V1 = p.v0, X1 = lnS0, V2 = p.v0, X2 = lnS0;
    for (int k = 0; k < opt.steps; ++k) {
      const double zv = rng.normal(), z = rng.normal();
      st.step(V1, X1, zv, z);
      if (opt.antithetic) st.step(V2, X2, -zv, -z);
    }
    double v = value_of_terminal(std::exp(X1));
    if (opt.antithetic) v = 0.5 * (v + value_of_terminal(std::exp(X2)));
    rs.push(v);
  }
  return finish(rs);
}

}  // namespace

MCResult mc_european_heston_qe(OptionType type, double S, double K, double T, double r, double q,
                               const HestonParams& p, const HestonMCOptions& opt) {
  const double df = std::exp(-r * T);
  return heston_qe_run(S, T, r, q, p, opt, [&](double ST) { return df * payoff(type, ST, K); });
}

MCResult mc_heston_qe_forward(double S, double T, double r, double q, const HestonParams& p,
                              const HestonMCOptions& opt) {
  return heston_qe_run(S, T, r, q, p, opt, [](double ST) { return ST; });
}

}  // namespace qm::pricing
