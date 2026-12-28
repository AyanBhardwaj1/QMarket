#include "qm/stats/garch.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>

#include "qm/math/optimize.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::stats {

namespace {
double logistic(double x) { return 1.0 / (1.0 + std::exp(-x)); }
double logit(double p) { return std::log(p / (1.0 - p)); }

// Unconstrained z -> GarchParams. z = [mu, log omega, logit(persistence), shares...]
// GARCH:  shares = logit(alpha / persistence)
// GJR:    softmax over (alpha, gamma/2, beta) with beta as the reference class.
GarchParams decode(const Vector& z, bool gjr, bool estimate_mean, double mu_fixed, double scale) {
  GarchParams p;
  std::size_t i = 0;
  p.mu = estimate_mean ? scale * z[i++] : mu_fixed;  // mean is optimised in units of sample sd
  p.omega = std::exp(z[i++]);
  const double pers = 0.9999 * logistic(z[i++]);
  if (!gjr) {
    const double share = logistic(z[i]);
    p.alpha = pers * share;
    p.beta = pers * (1.0 - share);
    p.gamma = 0.0;
  } else {
    const double ea = std::exp(z[i]), eg = std::exp(z[i + 1]);
    const double denom = 1.0 + ea + eg;
    p.alpha = pers * ea / denom;
    p.gamma = 2.0 * pers * eg / denom;
    p.beta = pers / denom;
  }
  return p;
}

Vector encode(const GarchParams& p, bool gjr, bool estimate_mean, double scale) {
  Vector z;
  if (estimate_mean) z.push_back(p.mu / scale);
  z.push_back(std::log(p.omega));
  const double pers = p.persistence();
  z.push_back(logit(std::clamp(pers / 0.9999, 1e-6, 1.0 - 1e-6)));
  if (!gjr) {
    z.push_back(logit(std::clamp(p.alpha / pers, 1e-6, 1.0 - 1e-6)));
  } else {
    z.push_back(std::log(std::max(p.alpha, 1e-8) / p.beta));
    z.push_back(std::log(std::max(0.5 * p.gamma, 1e-8) / p.beta));
  }
  return z;
}

Vector to_natural(const GarchParams& p, bool gjr) {
  Vector v{p.mu, p.omega, p.alpha, p.beta};
  if (gjr) v.push_back(p.gamma);
  return v;
}

GarchParams from_natural(const Vector& v, bool gjr) {
  GarchParams p;
  p.mu = v[0];
  p.omega = v[1];
  p.alpha = v[2];
  p.beta = v[3];
  p.gamma = gjr ? v[4] : 0.0;
  return p;
}
}  // namespace

Vector garch_filter(const Vector& r, const GarchParams& p, double* next_sigma2) {
  const std::size_t n = r.size();
  Vector s2(n);
  double var0 = 0.0;
  for (double x : r) var0 += (x - p.mu) * (x - p.mu);
  var0 /= static_cast<double>(n);
  double prev_s2 = var0, prev_e = 0.0;
  for (std::size_t t = 0; t < n; ++t) {
    if (t == 0) {
      s2[t] = var0;
    } else {
      const double lev = prev_e < 0.0 ? p.gamma : 0.0;
      s2[t] = p.omega + (p.alpha + lev) * prev_e * prev_e + p.beta * prev_s2;
    }
    prev_s2 = s2[t];
    prev_e = r[t] - p.mu;
  }
  if (next_sigma2) {
    const double lev = prev_e < 0.0 ? p.gamma : 0.0;
    *next_sigma2 = p.omega + (p.alpha + lev) * prev_e * prev_e + p.beta * prev_s2;
  }
  return s2;
}

double garch_loglik(const Vector& r, const GarchParams& p) {
  const Vector s2 = garch_filter(r, p);
  double ll = 0.0;
  constexpr double l2pi = 1.8378770664093454836;  // ln(2 pi)
  for (std::size_t t = 0; t < r.size(); ++t) {
    if (!(s2[t] > 0.0) || !std::isfinite(s2[t])) return -std::numeric_limits<double>::infinity();
    const double e = r[t] - p.mu;
    ll -= 0.5 * (l2pi + std::log(s2[t]) + e * e / s2[t]);
  }
  return ll;
}

GarchFit fit_garch(const Vector& r, bool gjr, bool estimate_mean) {
  if (r.size() < 50) throw std::invalid_argument("fit_garch: need at least 50 observations");
  const double m = mean(r);
  const double v = variance(r);
  const double mu_fixed = estimate_mean ? m : 0.0;
  const double sd = std::sqrt(v);

  auto objective = [&](const Vector& z) {
    const GarchParams p = decode(z, gjr, estimate_mean, mu_fixed, sd);
    const double ll = garch_loglik(r, p);
    return std::isfinite(ll) ? -ll : 1e100;
  };

  // Multi-start over a small grid of persistence / reaction pairs.
  math::OptResult best;
  best.fx = std::numeric_limits<double>::infinity();
  const double starts[][2] = {{0.05, 0.90}, {0.10, 0.85}, {0.03, 0.96}, {0.15, 0.60}};
  for (const auto& s : starts) {
    GarchParams p0;
    p0.mu = mu_fixed;
    p0.alpha = gjr ? 0.5 * s[0] : s[0];
    p0.gamma = gjr ? s[0] : 0.0;
    p0.beta = s[1];
    p0.omega = std::max(v * (1.0 - p0.persistence()), 1e-12);
    math::OptResult res = math::nelder_mead(objective, encode(p0, gjr, estimate_mean, sd), 0.3, 1e-12, 4000);
    // Polish with a restart from the incumbent (standard NM practice).
    res = math::nelder_mead(objective, res.x, 0.05, 1e-13, 2000);
    if (res.fx < best.fx) best = res;
  }

  GarchFit fit;
  fit.gjr = gjr;
  fit.params = decode(best.x, gjr, estimate_mean, mu_fixed, sd);
  fit.loglik = -best.fx;
  fit.iterations = best.iterations;
  fit.converged = best.converged;
  const double k = static_cast<double>(best.x.size());
  const double n = static_cast<double>(r.size());
  fit.aic = -2.0 * fit.loglik + 2.0 * k;
  fit.bic = -2.0 * fit.loglik + k * std::log(n);
  fit.sigma2 = garch_filter(r, fit.params, &fit.next_sigma2);
  fit.std_resid.resize(r.size());
  for (std::size_t t = 0; t < r.size(); ++t) fit.std_resid[t] = (r[t] - fit.params.mu) / std::sqrt(fit.sigma2[t]);

  // Standard errors from the inverse numerical Hessian of -loglik in natural parameters.
  const Vector theta = to_natural(fit.params, gjr);
  const std::size_t d = theta.size();
  auto nll = [&](const Vector& th) { return -garch_loglik(r, from_natural(th, gjr)); };
  math::Matrix H(d, d);
  Vector h(d);
  for (std::size_t i = 0; i < d; ++i) h[i] = 1e-4 * std::max(std::fabs(theta[i]), 1e-6);
  const double f0 = nll(theta);
  for (std::size_t i = 0; i < d; ++i) {
    for (std::size_t j = i; j < d; ++j) {
      double val;
      if (i == j) {
        Vector tp = theta, tm = theta;
        tp[i] += h[i];
        tm[i] -= h[i];
        val = (nll(tp) - 2.0 * f0 + nll(tm)) / (h[i] * h[i]);
      } else {
        Vector tpp = theta, tpm = theta, tmp = theta, tmm = theta;
        tpp[i] += h[i], tpp[j] += h[j];
        tpm[i] += h[i], tpm[j] -= h[j];
        tmp[i] -= h[i], tmp[j] += h[j];
        tmm[i] -= h[i], tmm[j] -= h[j];
        val = (nll(tpp) - nll(tpm) - nll(tmp) + nll(tmm)) / (4.0 * h[i] * h[j]);
      }
      H(i, j) = H(j, i) = val;
    }
  }
  fit.se.assign(d, std::numeric_limits<double>::quiet_NaN());
  try {
    const math::Matrix C = math::inverse(H);
    for (std::size_t i = 0; i < d; ++i)
      if (C(i, i) > 0) fit.se[i] = std::sqrt(C(i, i));
  } catch (const std::exception&) {
    // Singular Hessian (e.g. parameter on the boundary): leave SEs as NaN.
  }
  return fit;
}

Vector garch_forecast(const GarchParams& p, double next_sigma2, std::size_t horizon) {
  Vector f(horizon);
  const double vbar = p.unconditional_variance();
  const double phi = p.persistence();
  double dev = next_sigma2 - vbar;
  for (std::size_t h = 0; h < horizon; ++h) {
    f[h] = vbar + dev;
    dev *= phi;
  }
  return f;
}

Vector garch_simulate(const GarchParams& p, std::size_t n, Rng& rng, std::size_t burn_in) {
  if (p.persistence() >= 1.0) throw std::invalid_argument("garch_simulate: non-stationary parameters");
  Vector r(n);
  double s2 = p.unconditional_variance(), e = 0.0;
  for (std::size_t t = 0; t < n + burn_in; ++t) {
    const double lev = e < 0.0 ? p.gamma : 0.0;
    if (t > 0) s2 = p.omega + (p.alpha + lev) * e * e + p.beta * s2;
    e = std::sqrt(s2) * rng.normal();
    if (t >= burn_in) r[t - burn_in] = p.mu + e;
  }
  return r;
}

}  // namespace qm::stats
