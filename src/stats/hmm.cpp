#include "qm/stats/hmm.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>

#include "qm/math/optimize.hpp"
#include "qm/math/special.hpp"

namespace qm::stats {

namespace {

constexpr double kLog2Pi = 1.8378770664093454836;  // ln(2 pi)
constexpr double kNegInf = -std::numeric_limits<double>::infinity();
// Below this expected number of visits a state is treated as unused and its
// emission parameters are left where they were.
constexpr double kDeadState = 1e-10;
// Two-stage fitting: every start gets kScreenIter EM iterations, then the
// kFinalists best run to convergence (the "em-EM" strategy of Biernacki,
// Celeux & Govaert 2003).
constexpr int kScreenIter = 30;
constexpr std::size_t kFinalists = 3;

double sample_mean(const Vector& x) {
  double m = 0.0;
  for (double v : x) m += v;
  return m / static_cast<double>(x.size());
}

/// False when every observation is the same number.
bool varies(const Vector& x) {
  const auto [lo, hi] = std::minmax_element(x.begin(), x.end());
  return *lo < *hi;
}

/// Maximum-likelihood (biased) variance.
double sample_var(const Vector& x) {
  const double m = sample_mean(x);
  double s = 0.0;
  for (double v : x) s += (v - m) * (v - m);
  return s / static_cast<double>(x.size());
}

double log_density(double x, double mu, double var) {
  const double d = x - mu;
  return -0.5 * (kLog2Pi + std::log(var) + d * d / var);
}

/// Per-day emission densities b_i(x_t), scaled by their maximum over states:
/// B(t, i) = exp(log b_i(x_t) - shift_t), so max_i B(t, i) = 1.
void emissions(const Vector& x, const GaussianHmm& m, Matrix& B, Vector& shift) {
  const std::size_t T = x.size(), K = m.states();
  if (B.rows() != T || B.cols() != K) B = Matrix(T, K);
  shift.resize(T);
  Vector inv(K), lnorm(K);
  for (std::size_t i = 0; i < K; ++i) {
    inv[i] = 1.0 / m.variance[i];
    lnorm[i] = -0.5 * (kLog2Pi + std::log(m.variance[i]));
  }
  for (std::size_t t = 0; t < T; ++t) {
    double* b = B.row(t);
    double mx = kNegInf;
    for (std::size_t i = 0; i < K; ++i) {
      const double d = x[t] - m.mean[i];
      b[i] = lnorm[i] - 0.5 * d * d * inv[i];
      mx = std::max(mx, b[i]);
    }
    for (std::size_t i = 0; i < K; ++i) b[i] = std::exp(b[i] - mx);
    shift[t] = mx;
  }
}

/// Scaled forward recursion (Rabiner 1989, eqs. 91-92). alpha row t is
/// P(S_t = i | x_1..t); c[t] is the scaled one-step predictive density.
/// Returns log p(x_1..T).
double forward(const Matrix& B, const Vector& shift, const GaussianHmm& m, Matrix& alpha, Vector& c) {
  const std::size_t T = B.rows(), K = B.cols();
  if (alpha.rows() != T || alpha.cols() != K) alpha = Matrix(T, K);
  c.resize(T);
  Vector pred(K);
  double ll = 0.0;
  for (std::size_t t = 0; t < T; ++t) {
    if (t == 0) {
      for (std::size_t i = 0; i < K; ++i) pred[i] = m.initial[i];
    } else {
      const double* prev = alpha.row(t - 1);
      for (std::size_t j = 0; j < K; ++j) {
        double s = 0.0;
        for (std::size_t i = 0; i < K; ++i) s += prev[i] * m.transition(i, j);
        pred[j] = s;
      }
    }
    double* a = alpha.row(t);
    const double* b = B.row(t);
    double sum = 0.0;
    for (std::size_t j = 0; j < K; ++j) sum += (a[j] = pred[j] * b[j]);
    if (!(sum > 0.0) || !std::isfinite(sum)) {
      // Every state the chain can reach has a negligible density here (only
      // possible with hand-set parameters): the data are impossible under
      // the model. Carry the prediction forward so the filter stays defined.
      double ps = 0.0;
      for (std::size_t j = 0; j < K; ++j) ps += pred[j];
      for (std::size_t j = 0; j < K; ++j) a[j] = ps > 0.0 ? pred[j] / ps : 1.0 / static_cast<double>(K);
      c[t] = 1.0;
      ll = kNegInf;
      continue;
    }
    for (std::size_t j = 0; j < K; ++j) a[j] /= sum;
    c[t] = sum;
    ll += std::log(sum) + shift[t];
  }
  return ll;
}

/// Scaled backward recursion. Writes the smoothed probabilities to gamma and,
/// when xi is given, the expected transition counts sum_t xi_t(i, j).
void backward(const Matrix& B, const Vector& c, const GaussianHmm& m, const Matrix& alpha, Matrix& gamma, Matrix* xi) {
  const std::size_t T = B.rows(), K = B.cols();
  if (gamma.rows() != T || gamma.cols() != K) gamma = Matrix(T, K);
  if (xi) *xi = Matrix(K, K, 0.0);
  Vector beta(K, 1.0), next(K), v(K);
  for (std::size_t i = 0; i < K; ++i) gamma(T - 1, i) = alpha(T - 1, i);
  for (std::size_t t = T - 1; t-- > 0;) {
    const double* b = B.row(t + 1);
    for (std::size_t j = 0; j < K; ++j) v[j] = b[j] * beta[j] / c[t + 1];
    const double* a = alpha.row(t);
    double norm = 0.0;
    for (std::size_t i = 0; i < K; ++i) {
      double s = 0.0;
      for (std::size_t j = 0; j < K; ++j) {
        const double w = m.transition(i, j) * v[j];
        s += w;
        if (xi) (*xi)(i, j) += a[i] * w;
      }
      next[i] = s;
      norm += (gamma(t, i) = a[i] * s);
    }
    if (norm > 0.0 && std::isfinite(norm))
      for (std::size_t i = 0; i < K; ++i) gamma(t, i) /= norm;
    beta.swap(next);
  }
}

void check_data(const Vector& x, const char* who) {
  if (x.empty()) throw std::invalid_argument(std::string(who) + ": no observations");
  for (double v : x)
    if (!std::isfinite(v)) throw std::invalid_argument(std::string(who) + ": observations must be finite");
}

struct EStep {
  Matrix B, alpha, gamma, xi;
  Vector shift, c;
  double run(const Vector& x, const GaussianHmm& m) {
    emissions(x, m, B, shift);
    const double ll = forward(B, shift, m, alpha, c);
    backward(B, c, m, alpha, gamma, &xi);
    return ll;
  }
};

/// The EM update from the expectations in `e`. `floor` is the absolute variance floor.
GaussianHmm m_step(const Vector& x, const GaussianHmm& old, const EStep& e, double floor) {
  const std::size_t T = x.size(), K = old.states();
  GaussianHmm m = old;
  double s0 = 0.0;
  for (std::size_t i = 0; i < K; ++i) s0 += e.gamma(0, i);
  for (std::size_t i = 0; i < K; ++i) m.initial[i] = s0 > 0.0 ? e.gamma(0, i) / s0 : old.initial[i];
  for (std::size_t i = 0; i < K; ++i) {
    double row = 0.0;
    for (std::size_t j = 0; j < K; ++j) row += e.xi(i, j);
    if (row > kDeadState)
      for (std::size_t j = 0; j < K; ++j) m.transition(i, j) = e.xi(i, j) / row;
  }
  for (std::size_t i = 0; i < K; ++i) {
    double w = 0.0, wx = 0.0;
    for (std::size_t t = 0; t < T; ++t) {
      w += e.gamma(t, i);
      wx += e.gamma(t, i) * x[t];
    }
    if (!(w > kDeadState)) continue;
    const double mu = wx / w;
    double ss = 0.0;
    for (std::size_t t = 0; t < T; ++t) ss += e.gamma(t, i) * (x[t] - mu) * (x[t] - mu);
    m.mean[i] = mu;
    m.variance[i] = std::max(ss / w, floor);
  }
  return m;
}

/// Mean and variance of x over the indices with label k, with a fallback to
/// the whole sample for groups too small to have a variance.
void group_moments(const Vector& x, const std::vector<int>& label, int K, double floor, double all_mean, double all_var,
                   Vector& mean, Vector& var) {
  mean.assign(static_cast<std::size_t>(K), all_mean);
  var.assign(static_cast<std::size_t>(K), all_var);
  for (int k = 0; k < K; ++k) {
    double n = 0.0, s = 0.0;
    for (std::size_t t = 0; t < x.size(); ++t)
      if (label[t] == k) n += 1.0, s += x[t];
    if (n < 2.0) continue;
    const double mu = s / n;
    double ss = 0.0;
    for (std::size_t t = 0; t < x.size(); ++t)
      if (label[t] == k) ss += (x[t] - mu) * (x[t] - mu);
    mean[static_cast<std::size_t>(k)] = mu;
    var[static_cast<std::size_t>(k)] = std::max(ss / n, floor);
  }
}

/// Labels 0..K-1 by equal-count quantile groups of `score`.
std::vector<int> quantile_labels(const Vector& score, int K) {
  const std::size_t T = score.size();
  std::vector<std::size_t> order(T);
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return score[a] < score[b]; });
  std::vector<int> label(T);
  for (std::size_t r = 0; r < T; ++r)
    label[order[r]] = static_cast<int>(std::min<std::size_t>(r * static_cast<std::size_t>(K) / T, K - 1));
  return label;
}

/// Transition matrix with a_ii = stay and the rest spread evenly.
Matrix sticky(int K, double stay) {
  const auto k = static_cast<std::size_t>(K);
  Matrix A(k, k, K > 1 ? (1.0 - stay) / static_cast<double>(K - 1) : 1.0);
  for (std::size_t i = 0; i < k; ++i) A(i, i) = K > 1 ? stay : 1.0;
  return A;
}

/// Empirical transition frequencies of a label path, with one pseudo-count per cell.
Matrix transition_counts(const std::vector<int>& label, int K) {
  const auto k = static_cast<std::size_t>(K);
  Matrix A(k, k, 1.0);
  for (std::size_t t = 1; t < label.size(); ++t)
    A(static_cast<std::size_t>(label[t - 1]), static_cast<std::size_t>(label[t])) += 1.0;
  for (std::size_t i = 0; i < k; ++i) {
    double row = 0.0;
    for (std::size_t j = 0; j < k; ++j) row += A(i, j);
    for (std::size_t j = 0; j < k; ++j) A(i, j) /= row;
  }
  return A;
}

}  // namespace

void GaussianHmm::validate() const {
  const std::size_t K = states();
  auto fail = [](const std::string& why) { throw std::invalid_argument("GaussianHmm: " + why); };
  if (K == 0) fail("no states");
  if (initial.size() != K || variance.size() != K || transition.rows() != K || transition.cols() != K)
    fail("dimensions disagree");
  auto check_dist = [&](const double* p, const char* what) {
    double s = 0.0;
    for (std::size_t i = 0; i < K; ++i) {
      if (!(p[i] >= 0.0 && p[i] <= 1.0)) fail(std::string(what) + " has a probability outside [0, 1]");
      s += p[i];
    }
    if (std::fabs(s - 1.0) > 1e-6) fail(std::string(what) + " does not sum to one");
  };
  check_dist(initial.data(), "initial distribution");
  for (std::size_t i = 0; i < K; ++i) check_dist(transition.row(i), "a transition row");
  for (std::size_t i = 0; i < K; ++i) {
    if (!std::isfinite(mean[i])) fail("a mean is not finite");
    if (!(variance[i] > 0.0) || !std::isfinite(variance[i])) fail("a variance is not positive and finite");
  }
}

int hmm_parameter_count(int states) noexcept { return states * states + 2 * states - 1; }

HmmFilter forward_filter(const Vector& x, const GaussianHmm& m) {
  m.validate();
  check_data(x, "forward_filter");
  Matrix B;
  Vector shift, c;
  HmmFilter f;
  emissions(x, m, B, shift);
  f.loglik = forward(B, shift, m, f.prob, c);
  return f;
}

Matrix smooth(const Vector& x, const GaussianHmm& m) {
  m.validate();
  check_data(x, "smooth");
  Matrix B, alpha, gamma;
  Vector shift, c;
  emissions(x, m, B, shift);
  forward(B, shift, m, alpha, c);
  backward(B, c, m, alpha, gamma, nullptr);
  return gamma;
}

std::vector<int> viterbi(const Vector& x, const GaussianHmm& m) {
  m.validate();
  check_data(x, "viterbi");
  const std::size_t T = x.size(), K = m.states();
  auto safe_log = [](double p) { return p > 0.0 ? std::log(p) : kNegInf; };
  Matrix logA(K, K);
  for (std::size_t i = 0; i < K; ++i)
    for (std::size_t j = 0; j < K; ++j) logA(i, j) = safe_log(m.transition(i, j));
  std::vector<int> back(T * K, 0);
  Vector delta(K), next(K);
  for (std::size_t i = 0; i < K; ++i) delta[i] = safe_log(m.initial[i]) + log_density(x[0], m.mean[i], m.variance[i]);
  for (std::size_t t = 1; t < T; ++t) {
    for (std::size_t j = 0; j < K; ++j) {
      double best = kNegInf;
      int arg = 0;
      for (std::size_t i = 0; i < K; ++i) {
        const double v = delta[i] + logA(i, j);
        if (v > best) best = v, arg = static_cast<int>(i);
      }
      next[j] = best + log_density(x[t], m.mean[j], m.variance[j]);
      back[t * K + j] = arg;
    }
    delta.swap(next);
  }
  std::vector<int> path(T);
  int s = 0;
  for (std::size_t i = 1; i < K; ++i)
    if (delta[i] > delta[static_cast<std::size_t>(s)]) s = static_cast<int>(i);
  path[T - 1] = s;
  for (std::size_t t = T - 1; t > 0; --t) path[t - 1] = s = back[t * K + static_cast<std::size_t>(s)];
  return path;
}

Vector stationary_distribution(const Matrix& A) {
  const std::size_t K = A.rows();
  if (K == 0 || A.cols() != K) throw std::invalid_argument("stationary_distribution: need a square matrix");
  if (K == 1) return {1.0};
  // pi (A - I) = 0 with the last equation replaced by sum pi = 1.
  Matrix M(K, K);
  for (std::size_t i = 0; i < K; ++i)
    for (std::size_t j = 0; j < K; ++j) M(i, j) = A(j, i) - (i == j ? 1.0 : 0.0);
  for (std::size_t j = 0; j < K; ++j) M(K - 1, j) = 1.0;
  Vector rhs(K, 0.0);
  rhs[K - 1] = 1.0;
  Vector pi;
  bool ok = false;
  try {
    pi = math::lu_decompose(M).solve(rhs);
    ok = true;
    for (double& p : pi) {
      if (!std::isfinite(p) || p < -1e-9) ok = false;
      p = std::max(p, 0.0);
    }
    if (ok) {
      // A nearly singular system can return garbage without a zero pivot.
      const Vector q = predict_next(pi, A);
      for (std::size_t i = 0; i < K; ++i) ok = ok && std::fabs(q[i] - pi[i]) <= 1e-9;
    }
  } catch (const std::exception&) {
    ok = false;
  }
  if (!ok) {
    // Reducible chain: the long-run average of the uniform start.
    Vector p(K, 1.0 / static_cast<double>(K)), acc(K, 0.0);
    constexpr int kSteps = 20000;
    for (int n = 0; n < kSteps; ++n) {
      p = predict_next(p, A);
      for (std::size_t i = 0; i < K; ++i) acc[i] += p[i];
    }
    pi = acc;
  }
  const double s = std::accumulate(pi.begin(), pi.end(), 0.0);
  for (double& p : pi) p /= s;
  return pi;
}

Vector expected_durations(const Matrix& A) {
  Vector d(A.rows());
  for (std::size_t i = 0; i < A.rows(); ++i)
    d[i] = A(i, i) < 1.0 ? 1.0 / (1.0 - A(i, i)) : std::numeric_limits<double>::infinity();
  return d;
}

Vector predict_next(const Vector& p, const Matrix& A) {
  if (p.size() != A.rows() || A.rows() != A.cols()) throw std::invalid_argument("predict_next: dimensions disagree");
  Vector q(A.cols(), 0.0);
  for (std::size_t i = 0; i < A.rows(); ++i)
    for (std::size_t j = 0; j < A.cols(); ++j) q[j] += p[i] * A(i, j);
  return q;
}

double mixture_quantile(const Vector& w, const Vector& mean, const Vector& var, double p) {
  const std::size_t K = w.size();
  if (K == 0 || mean.size() != K || var.size() != K)
    throw std::invalid_argument("mixture_quantile: dimensions disagree");
  if (!(p > 0.0 && p < 1.0)) throw std::invalid_argument("mixture_quantile: p must be in (0, 1)");
  double total = 0.0;
  for (std::size_t i = 0; i < K; ++i) {
    if (!(w[i] >= 0.0) || !std::isfinite(w[i])) throw std::invalid_argument("mixture_quantile: negative weight");
    if (!(var[i] > 0.0) || !std::isfinite(mean[i])) throw std::invalid_argument("mixture_quantile: bad component");
    total += w[i];
  }
  if (!(total > 0.0)) throw std::invalid_argument("mixture_quantile: weights sum to zero");
  const double z = math::inv_norm_cdf(p);
  double lo = std::numeric_limits<double>::infinity(), hi = -lo;
  for (std::size_t i = 0; i < K; ++i) {
    if (w[i] <= 0.0) continue;
    const double q = mean[i] + std::sqrt(var[i]) * z;
    lo = std::min(lo, q);
    hi = std::max(hi, q);
  }
  // F is a weighted average of the component CDFs, each equal to p at its own
  // quantile, so F(lo) <= p <= F(hi).
  auto F = [&](double q) {
    double s = 0.0;
    for (std::size_t i = 0; i < K; ++i)
      if (w[i] > 0.0) s += w[i] * math::norm_cdf((q - mean[i]) / std::sqrt(var[i]));
    return s / total - p;
  };
  if (hi - lo <= 1e-15 * std::max(1.0, std::fabs(lo))) return lo;
  const double flo = F(lo), fhi = F(hi);
  if (flo >= 0.0) return lo;
  if (fhi <= 0.0) return hi;
  return math::brent_root(F, lo, hi, 1e-15 * std::max(1.0, std::fabs(hi - lo)), 300);
}

GaussianHmm sort_states_by_variance(const GaussianHmm& m, std::vector<int>* order_out) {
  const std::size_t K = m.states();
  std::vector<int> order(K);
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
    const auto ua = static_cast<std::size_t>(a), ub = static_cast<std::size_t>(b);
    if (m.variance[ua] != m.variance[ub]) return m.variance[ua] < m.variance[ub];
    return m.mean[ua] < m.mean[ub];
  });
  GaussianHmm s;
  s.initial.resize(K);
  s.mean.resize(K);
  s.variance.resize(K);
  s.transition = Matrix(K, K);
  for (std::size_t k = 0; k < K; ++k) {
    const auto o = static_cast<std::size_t>(order[k]);
    s.initial[k] = m.initial[o];
    s.mean[k] = m.mean[o];
    s.variance[k] = m.variance[o];
    for (std::size_t l = 0; l < K; ++l) s.transition(k, l) = m.transition(o, static_cast<std::size_t>(order[l]));
  }
  if (order_out) *order_out = std::move(order);
  return s;
}

std::vector<GaussianHmm> hmm_starting_values(const Vector& x, int K, int n_starts, std::uint64_t seed) {
  if (K < 1) throw std::invalid_argument("hmm_starting_values: need at least one state");
  check_data(x, "hmm_starting_values");
  const std::size_t T = x.size(), k = static_cast<std::size_t>(K);
  if (T < 2 * k) throw std::invalid_argument("hmm_starting_values: need at least two observations per state");
  const double mu = sample_mean(x), var = sample_var(x), sd = std::sqrt(var);
  const double floor = 1e-6 * var;
  std::vector<GaussianHmm> out;
  auto add = [&](Vector mean, Vector v, Matrix A) {
    GaussianHmm m;
    m.initial.assign(k, 1.0 / static_cast<double>(K));
    m.mean = std::move(mean);
    m.variance = std::move(v);
    m.transition = std::move(A);
    out.push_back(std::move(m));
  };
  if (K == 1) {
    add({mu}, {var}, Matrix(1, 1, 1.0));
    return out;
  }
  const auto n = static_cast<std::size_t>(std::max(1, n_starts));
  Vector mean, v;

  // 1. Persistent volatility regimes: group the days by a centred 21-day
  //    root-mean-square deviation, and take the transitions of that grouping.
  {
    constexpr std::size_t kHalf = 10;
    Vector dev2(T), prefix(T + 1, 0.0), local(T);
    for (std::size_t t = 0; t < T; ++t) dev2[t] = (x[t] - mu) * (x[t] - mu);
    for (std::size_t t = 0; t < T; ++t) prefix[t + 1] = prefix[t] + dev2[t];
    for (std::size_t t = 0; t < T; ++t) {
      const std::size_t a = t > kHalf ? t - kHalf : 0, b = std::min(T, t + kHalf + 1);
      local[t] = (prefix[b] - prefix[a]) / static_cast<double>(b - a);
    }
    const std::vector<int> label = quantile_labels(local, K);
    group_moments(x, label, K, floor, mu, var, mean, v);
    add(mean, v, transition_counts(label, K));
  }
  // 2. Volatility without persistence: group by the size of each move.
  if (out.size() < n) {
    Vector size(T);
    for (std::size_t t = 0; t < T; ++t) size[t] = std::fabs(x[t] - mu);
    group_moments(x, quantile_labels(size, K), K, floor, mu, var, mean, v);
    add(mean, v, sticky(K, 0.9));
  }
  // 3. Regimes that differ in level: group by the move itself.
  if (out.size() < n) {
    group_moments(x, quantile_labels(x, K), K, floor, mu, var, mean, v);
    add(mean, v, sticky(K, 0.9));
  }
  // 4. Random starts around the sample moments: means within a few tenths of
  //    a standard deviation, volatilities from 0.45 to 1.7 times the sample's,
  //    persistent transitions with a random split of the switching mass.
  Rng rng(seed);
  while (out.size() < n) {
    mean.assign(k, 0.0);
    v.assign(k, 0.0);
    Matrix A(k, k, 0.0);
    for (std::size_t i = 0; i < k; ++i) {
      mean[i] = mu + 0.3 * sd * rng.normal();
      v[i] = var * std::exp(rng.uniform(std::log(0.2), std::log(3.0)));
      const double stay = rng.uniform(0.7, 0.99);
      Vector share(k, 0.0);
      double s = 0.0;
      for (std::size_t j = 0; j < k; ++j)
        if (j != i) s += (share[j] = rng.exponential(1.0));
      for (std::size_t j = 0; j < k; ++j) A(i, j) = j == i ? stay : (1.0 - stay) * share[j] / s;
    }
    add(mean, v, A);
  }
  return out;
}

HmmFit baum_welch(const Vector& x, const GaussianHmm& start, const HmmOptions& opt) {
  start.validate();
  check_data(x, "baum_welch");
  if (x.size() < 2) throw std::invalid_argument("baum_welch: need at least two observations");
  if (!varies(x)) throw std::invalid_argument("baum_welch: the observations do not vary");
  const double var = sample_var(x);
  const double floor = std::max(opt.var_floor, 0.0) * var;
  const auto K = static_cast<int>(start.states());

  GaussianHmm m = start;
  for (double& v : m.variance) v = std::max(v, floor);
  EStep e;
  HmmFit fit;
  double ll = e.run(x, m);
  fit.loglik_trace.push_back(ll);
  for (int it = 0; it < opt.max_iter; ++it) {
    GaussianHmm next = m_step(x, m, e, floor);
    const double ll_next = e.run(x, next);
    fit.loglik_trace.push_back(ll_next);
    m = std::move(next);
    ++fit.iterations;
    const double gain = ll_next - ll;
    ll = ll_next;
    if (!(gain >= opt.tol * (1.0 + std::fabs(ll)))) {
      fit.converged = std::isfinite(ll);
      break;
    }
  }
  fit.params = std::move(m);
  fit.loglik = ll;
  fit.n_params = hmm_parameter_count(K);
  const double n = static_cast<double>(x.size()), p = static_cast<double>(fit.n_params);
  fit.aic = -2.0 * ll + 2.0 * p;
  fit.bic = -2.0 * ll + p * std::log(n);
  return fit;
}

HmmFit fit_gaussian_hmm(const Vector& x, int K, const HmmOptions& opt) {
  if (K < 1) throw std::invalid_argument("fit_gaussian_hmm: need at least one state");
  check_data(x, "fit_gaussian_hmm");
  if (x.size() < 10 * static_cast<std::size_t>(K))
    throw std::invalid_argument("fit_gaussian_hmm: need at least 10 observations per state");
  if (!varies(x)) throw std::invalid_argument("fit_gaussian_hmm: the observations do not vary");
  const std::vector<GaussianHmm> starts = hmm_starting_values(x, K, opt.n_starts, opt.seed);
  auto run_all = [&](std::size_t n, const std::function<void(std::size_t)>& fn) {
    if (opt.parallel) {
      opt.parallel(n, fn);
    } else {
      for (std::size_t i = 0; i < n; ++i) fn(i);
    }
  };
  // Stage one: a short EM run from every start.
  HmmOptions screen_opt = opt;
  screen_opt.max_iter = std::min(opt.max_iter, kScreenIter);
  std::vector<HmmFit> fits(starts.size());
  run_all(starts.size(), [&](std::size_t s) { fits[s] = baum_welch(x, starts[s], screen_opt); });
  std::vector<std::size_t> rank(fits.size());
  std::iota(rank.begin(), rank.end(), std::size_t{0});
  std::stable_sort(rank.begin(), rank.end(),
                   [&](std::size_t a, std::size_t b) { return fits[a].loglik > fits[b].loglik; });
  rank.resize(std::min(kFinalists, rank.size()));
  // Stage two: the leaders run on to convergence. EM is a map on the
  // parameters, so continuing from a run's parameters is the same as never
  // having stopped it.
  run_all(rank.size(), [&](std::size_t r) {
    HmmFit& f = fits[rank[r]];
    if (f.converged || opt.max_iter <= f.iterations) return;
    HmmOptions rest = opt;
    rest.max_iter = opt.max_iter - f.iterations;
    HmmFit more = baum_welch(x, f.params, rest);
    f.loglik_trace.insert(f.loglik_trace.end(), more.loglik_trace.begin() + 1, more.loglik_trace.end());
    f.iterations += more.iterations;
    f.converged = more.converged;
    f.loglik = more.loglik;
    f.aic = more.aic;
    f.bic = more.bic;
    f.params = std::move(more.params);
  });
  // The best finalist; ties go to the earlier start, so the result does not
  // depend on the order in which the runs finished.
  std::size_t win = rank.front();
  for (std::size_t s : rank)
    if (fits[s].loglik > fits[win].loglik || (fits[s].loglik == fits[win].loglik && s < win)) win = s;
  HmmFit best = std::move(fits[win]);
  best.best_start = static_cast<int>(win);
  best.params = sort_states_by_variance(best.params);
  return best;
}

Vector hmm_simulate(const GaussianHmm& m, std::size_t n, Rng& rng, std::vector<int>* path) {
  m.validate();
  const std::size_t K = m.states();
  auto draw = [&](const double* p) {
    double u = rng.uniform(), c = 0.0;
    for (std::size_t i = 0; i + 1 < K; ++i)
      if (u < (c += p[i])) return i;
    return K - 1;
  };
  Vector x(n);
  if (path) path->assign(n, 0);
  std::size_t s = draw(m.initial.data());
  for (std::size_t t = 0; t < n; ++t) {
    if (t > 0) s = draw(m.transition.row(s));
    if (path) (*path)[t] = static_cast<int>(s);
    x[t] = m.mean[s] + std::sqrt(m.variance[s]) * rng.normal();
  }
  return x;
}

}  // namespace qm::stats
