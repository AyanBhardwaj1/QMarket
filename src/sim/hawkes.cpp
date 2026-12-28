#include "qm/sim/hawkes.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace qm::sim {

using math::Matrix;

// ----------------------------------------------------------------- params
HawkesParams HawkesParams::univariate(double mu, double alpha, double beta) {
  HawkesParams p;
  p.mu.assign(1, mu);
  p.alpha = Matrix(1, 1, alpha);
  p.beta = Matrix(1, 1, beta);
  return p;
}

void HawkesParams::validate() const {
  const std::size_t d = dim();
  if (d == 0 || alpha.rows() != d || alpha.cols() != d || beta.rows() != d || beta.cols() != d)
    throw std::invalid_argument("HawkesParams: inconsistent dimensions");
  for (std::size_t i = 0; i < d; ++i) {
    if (!(mu[i] >= 0)) throw std::invalid_argument("HawkesParams: mu must be >= 0");
    for (std::size_t j = 0; j < d; ++j)
      if (!(alpha(i, j) >= 0) || !(beta(i, j) > 0))
        throw std::invalid_argument("HawkesParams: alpha >= 0 and beta > 0 required");
  }
}

Matrix HawkesParams::branching() const {
  const std::size_t d = dim();
  Matrix g(d, d);
  for (std::size_t i = 0; i < d; ++i)
    for (std::size_t j = 0; j < d; ++j) g(i, j) = alpha(i, j) / beta(i, j);
  return g;
}

double HawkesParams::spectral_radius() const {
  // Perron root of a non-negative matrix via power iteration on G + I
  // (the shift makes the iteration aperiodic; subtract it at the end).
  const std::size_t d = dim();
  Matrix g = branching();
  for (std::size_t i = 0; i < d; ++i) g(i, i) += 1.0;
  math::Vector v(d, 1.0);
  double lam = 1.0;
  for (int it = 0; it < 2000; ++it) {
    math::Vector w = g * v;
    const double n = *std::max_element(w.begin(), w.end());
    if (n <= 0) return 0.0;
    for (auto& x : w) x /= n;
    const double diff = std::fabs(n - lam);
    lam = n;
    v = std::move(w);
    if (diff < 1e-14) break;
  }
  return lam - 1.0;
}

std::vector<double> HawkesParams::stationary_intensity() const {
  const std::size_t d = dim();
  Matrix a = Matrix::identity(d) - branching();
  return math::solve(a, mu);
}

// -------------------------------------------------------------- simulator
HawkesProcess::HawkesProcess(HawkesParams p, std::uint64_t seed) : p_(std::move(p)), rng_(seed) {
  p_.validate();
  s_.assign(p_.dim() * p_.dim(), 0.0);
}

double HawkesProcess::intensity(std::size_t i) const {
  const std::size_t d = p_.dim();
  double l = p_.mu[i];
  for (std::size_t j = 0; j < d; ++j) l += s_[i * d + j];
  return l;
}

double HawkesProcess::total_intensity() const {
  double l = 0.0;
  for (std::size_t i = 0; i < p_.dim(); ++i) l += intensity(i);
  return l;
}

HawkesEvent HawkesProcess::generate() {
  const std::size_t d = p_.dim();
  for (;;) {
    // Between events every kernel decays, so the current intensity bounds the
    // intensity on [t, next event): a valid Ogata dominating rate.
    const double bar = total_intensity();
    if (!(bar > 0)) throw std::runtime_error("HawkesProcess: zero intensity");
    const double w = rng_.exponential(bar);
    t_ += w;
    for (std::size_t i = 0; i < d; ++i)
      for (std::size_t j = 0; j < d; ++j) s_[i * d + j] *= std::exp(-p_.beta(i, j) * w);
    const double lam = total_intensity();
    const double u = rng_.uniform() * bar;
    if (u > lam) continue;  // thinned
    double acc = 0.0;
    std::size_t k = 0;
    for (; k + 1 < d; ++k) {
      acc += intensity(k);
      if (u <= acc) break;
    }
    for (std::size_t i = 0; i < d; ++i) s_[i * d + k] += p_.alpha(i, k);
    return {t_, k};
  }
}

const HawkesEvent& HawkesProcess::peek() {
  if (!has_peek_) {
    peek_ = generate();
    has_peek_ = true;
  }
  return peek_;
}

HawkesEvent HawkesProcess::next() {
  if (has_peek_) {
    has_peek_ = false;
    return peek_;
  }
  return generate();
}

std::vector<HawkesEvent> simulate_hawkes(const HawkesParams& p, double horizon, std::uint64_t seed) {
  HawkesProcess proc(p, seed);
  std::vector<HawkesEvent> out;
  for (;;) {
    const HawkesEvent e = proc.next();
    if (e.t > horizon) break;
    out.push_back(e);
  }
  return out;
}

// ------------------------------------------------------------ likelihood
double hawkes_log_likelihood(const HawkesParams& p, const std::vector<HawkesEvent>& ev, double horizon) {
  const std::size_t d = p.dim();
  std::vector<double> s(d * d, 0.0);
  double ll = 0.0, last = 0.0;
  double comp = 0.0;
  for (std::size_t i = 0; i < d; ++i) comp += p.mu[i] * horizon;
  for (const auto& e : ev) {
    const double dt = e.t - last;
    for (std::size_t i = 0; i < d; ++i)
      for (std::size_t j = 0; j < d; ++j) s[i * d + j] *= std::exp(-p.beta(i, j) * dt);
    double lam = p.mu[e.type];
    for (std::size_t j = 0; j < d; ++j) lam += s[e.type * d + j];
    if (!(lam > 0)) return -std::numeric_limits<double>::infinity();
    ll += std::log(lam);
    for (std::size_t i = 0; i < d; ++i) {
      s[i * d + e.type] += p.alpha(i, e.type);
      comp += p.alpha(i, e.type) / p.beta(i, e.type) * (1.0 - std::exp(-p.beta(i, e.type) * (horizon - e.t)));
    }
    last = e.t;
  }
  return ll - comp;
}

// -------------------------------------------------------------------- EM
// Expectation-Maximisation with a shared exponential decay (Veen & Schoenberg
// 2008; Lewis & Mohler 2011). Branching probabilities are never materialised:
// all E-step sufficient statistics are carried by O(D^2) recursions
//   R_ij(t) = sum_{t_l^j < t} e^{-beta (t - t_l)},
//   U_ij(t) = sum_{t_l^j < t} (t - t_l) e^{-beta (t - t_l)},
// which advance as R <- e^{-beta dt} R and U <- e^{-beta dt} (U + dt R).
HawkesFit fit_hawkes(const std::vector<HawkesEvent>& ev, std::size_t d, double horizon, double beta_init) {
  if (ev.empty()) throw std::invalid_argument("fit_hawkes: no events");
  std::vector<double> counts(d, 0.0);
  for (const auto& e : ev) {
    if (e.type >= d) throw std::invalid_argument("fit_hawkes: event type out of range");
    counts[e.type] += 1.0;
  }
  std::vector<double> mu(d), n(d * d);
  for (std::size_t i = 0; i < d; ++i) mu[i] = 0.5 * counts[i] / horizon;
  for (auto& x : n) x = 0.4 / static_cast<double>(d);
  double beta = beta_init;

  auto make_params = [&]() {
    HawkesParams p;
    p.mu = mu;
    p.alpha = Matrix(d, d);
    p.beta = Matrix(d, d, beta);
    for (std::size_t i = 0; i < d; ++i)
      for (std::size_t j = 0; j < d; ++j) p.alpha(i, j) = n[i * d + j] * beta;
    return p;
  };

  std::vector<double> R(d * d), U(d * d), mu_num(d), n_num(d * d), cnt(d);
  double prev_ll = -std::numeric_limits<double>::infinity();
  HawkesFit fit;
  int it = 0;
  for (; it < 1000; ++it) {
    std::fill(R.begin(), R.end(), 0.0);
    std::fill(U.begin(), U.end(), 0.0);
    std::fill(mu_num.begin(), mu_num.end(), 0.0);
    std::fill(n_num.begin(), n_num.end(), 0.0);
    std::fill(cnt.begin(), cnt.end(), 0.0);
    double b_num = 0.0, b_den = 0.0, ll = 0.0, last = 0.0;
    for (const auto& e : ev) {
      const double dt = e.t - last;
      const double dec = std::exp(-beta * dt);
      for (std::size_t k = 0; k < d * d; ++k) {
        U[k] = dec * (U[k] + dt * R[k]);
        R[k] *= dec;
      }
      const std::size_t i = e.type;
      double lam = mu[i];
      for (std::size_t j = 0; j < d; ++j) lam += n[i * d + j] * beta * R[i * d + j];
      ll += std::log(lam);
      mu_num[i] += mu[i] / lam;
      for (std::size_t j = 0; j < d; ++j) {
        const double pij = n[i * d + j] * beta * R[i * d + j] / lam;  // P(parent in j)
        n_num[i * d + j] += pij;
        b_num += pij;
        b_den += n[i * d + j] * beta * U[i * d + j] / lam;
      }
      for (std::size_t r = 0; r < d; ++r) R[r * d + i] += 1.0;
      cnt[i] += 1.0 - std::exp(-beta * (horizon - e.t));
      last = e.t;
    }
    double comp = 0.0;
    for (std::size_t i = 0; i < d; ++i) {
      comp += mu[i] * horizon;
      for (std::size_t j = 0; j < d; ++j) comp += n[i * d + j] * cnt[j];
    }
    ll -= comp;
    fit.log_likelihood = ll;
    if (std::fabs(ll - prev_ll) < 1e-10 * std::fabs(ll)) {
      fit.converged = true;
      break;
    }
    prev_ll = ll;
    // M-step
    for (std::size_t i = 0; i < d; ++i) mu[i] = mu_num[i] / horizon;
    for (std::size_t i = 0; i < d; ++i)
      for (std::size_t j = 0; j < d; ++j) n[i * d + j] = cnt[j] > 0 ? n_num[i * d + j] / cnt[j] : 0.0;
    if (b_den > 0) beta = b_num / b_den;
  }
  fit.params = make_params();
  fit.log_likelihood = hawkes_log_likelihood(fit.params, ev, horizon);
  fit.iterations = it;
  const double k = static_cast<double>(d + d * d + 1);
  fit.aic = 2.0 * k - 2.0 * fit.log_likelihood;
  return fit;
}

// ------------------------------------------------------------- residuals
std::vector<double> hawkes_residuals(const HawkesParams& p, const std::vector<HawkesEvent>& ev,
                                     std::size_t component) {
  const std::size_t d = p.dim();
  std::vector<double> s(d * d, 0.0), out;
  double acc = 0.0, last = 0.0;
  bool started = false;
  for (const auto& e : ev) {
    const double dt = e.t - last;
    // integral of lambda_component over (last, e.t]
    double integral = p.mu[component] * dt;
    for (std::size_t j = 0; j < d; ++j) {
      const double b = p.beta(component, j);
      integral += s[component * d + j] * (1.0 - std::exp(-b * dt)) / b;
    }
    acc += integral;
    for (std::size_t i = 0; i < d; ++i)
      for (std::size_t j = 0; j < d; ++j) s[i * d + j] *= std::exp(-p.beta(i, j) * dt);
    if (e.type == component) {
      if (started) out.push_back(acc);
      started = true;
      acc = 0.0;
    }
    for (std::size_t i = 0; i < d; ++i) s[i * d + e.type] += p.alpha(i, e.type);
    last = e.t;
  }
  return out;
}

KsResult ks_test_exp1(std::vector<double> x) {
  std::sort(x.begin(), x.end());
  const double n = static_cast<double>(x.size());
  double dmax = 0.0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    const double f = 1.0 - std::exp(-x[i]);
    dmax = std::max({dmax, f - static_cast<double>(i) / n, static_cast<double>(i + 1) / n - f});
  }
  const double sn = std::sqrt(n);
  const double lam = (sn + 0.12 + 0.11 / sn) * dmax;  // Stephens (1970) correction
  double p = 0.0;
  for (int j = 1; j <= 100; ++j) {
    const double term = 2.0 * ((j % 2) ? 1.0 : -1.0) * std::exp(-2.0 * j * j * lam * lam);
    p += term;
    if (std::fabs(term) < 1e-12) break;
  }
  return {dmax, std::clamp(p, 0.0, 1.0)};
}

}  // namespace qm::sim
