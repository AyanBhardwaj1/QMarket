#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/special.hpp"
#include "qm/stats/hmm.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::stats;

namespace {

/// The two-state process of the acceptance criteria: daily volatilities of
/// 0.7% and 2.0%, p_11 = 0.98 and p_22 = 0.95.
GaussianHmm two_state_truth() {
  GaussianHmm m;
  m.mean = {0.0006, -0.0012};
  m.variance = {0.007 * 0.007, 0.020 * 0.020};
  m.transition = math::Matrix{{0.98, 0.02}, {0.05, 0.95}};
  m.initial = stationary_distribution(m.transition);
  return m;
}

double log_density(double x, double mu, double var) {
  return -0.5 * (std::log(2.0 * M_PI * var) + (x - mu) * (x - mu) / var);
}

/// Joint log-density of x and one state path.
double path_logp(const Vector& x, const GaussianHmm& m, const std::vector<int>& s) {
  double lp = std::log(m.initial[static_cast<std::size_t>(s[0])]);
  for (std::size_t t = 0; t < x.size(); ++t) {
    const auto i = static_cast<std::size_t>(s[t]);
    if (t > 0) lp += std::log(m.transition(static_cast<std::size_t>(s[t - 1]), i));
    lp += log_density(x[t], m.mean[i], m.variance[i]);
  }
  return lp;
}

/// Calls fn(path) for every one of the K^T state paths.
template <class Fn>
void for_each_path(std::size_t T, int K, Fn&& fn) {
  std::vector<int> s(T, 0);
  for (;;) {
    fn(s);
    std::size_t t = 0;
    while (t < T && ++s[t] == K) s[t++] = 0;
    if (t == T) return;
  }
}

GaussianHmm random_model(int K, Rng& rng) {
  const auto k = static_cast<std::size_t>(K);
  GaussianHmm m;
  m.mean.resize(k);
  m.variance.resize(k);
  m.initial.resize(k);
  m.transition = math::Matrix(k, k);
  double s0 = 0.0;
  for (std::size_t i = 0; i < k; ++i) {
    m.mean[i] = rng.normal(0.0, 1.0);
    m.variance[i] = rng.uniform(0.2, 3.0);
    s0 += (m.initial[i] = rng.uniform(0.05, 1.0));
    double row = 0.0;
    for (std::size_t j = 0; j < k; ++j) row += (m.transition(i, j) = rng.uniform(0.05, 1.0));
    for (std::size_t j = 0; j < k; ++j) m.transition(i, j) /= row;
  }
  for (double& p : m.initial) p /= s0;
  return m;
}

}  // namespace

TEST_CASE("stats/hmm: recovers a simulated two-state process") {
  const GaussianHmm truth = two_state_truth();
  Rng rng(20261231);
  std::vector<int> path;
  const Vector x = hmm_simulate(truth, 5000, rng, &path);
  const HmmFit fit = fit_gaussian_hmm(x, 2);
  const GaussianHmm& m = fit.params;
  REQUIRE(m.states() == 2);
  CHECK(fit.converged);
  CHECK_EQ(fit.n_params, 7);
  // Tolerances are about three standard errors at this sample size.
  CHECK_NEAR(m.mean[0], truth.mean[0], 4e-4);
  CHECK_NEAR(m.mean[1], truth.mean[1], 1.6e-3);
  CHECK_NEAR(std::sqrt(m.variance[0]), 0.007, 4e-4);
  CHECK_NEAR(std::sqrt(m.variance[1]), 0.020, 1.2e-3);
  CHECK_NEAR(m.transition(0, 0), 0.98, 0.01);
  CHECK_NEAR(m.transition(1, 1), 0.95, 0.02);
  const Vector pi = stationary_distribution(m.transition);
  CHECK_NEAR(pi[0], truth.initial[0], 0.06);
  const Vector dur = expected_durations(m.transition);
  CHECK_NEAR(dur[0], 50.0, 25.0);
  CHECK_NEAR(dur[1], 20.0, 10.0);
  // The decoded path matches the simulated one on more than 90% of days.
  const std::vector<int> vit = viterbi(x, m);
  std::size_t hits = 0;
  for (std::size_t t = 0; t < x.size(); ++t) hits += vit[t] == path[t] ? 1 : 0;
  const double accuracy = static_cast<double>(hits) / static_cast<double>(x.size());
  CHECK(accuracy > 0.9);
  // So does the smoothed classification.
  const math::Matrix g = smooth(x, m);
  std::size_t shits = 0;
  for (std::size_t t = 0; t < x.size(); ++t) shits += (g(t, 1) > 0.5 ? 1 : 0) == path[t] ? 1 : 0;
  CHECK(static_cast<double>(shits) / static_cast<double>(x.size()) > 0.9);
  // The fitted model explains the data at least as well as the truth.
  CHECK(fit.loglik >= forward_filter(x, truth).loglik - 1e-6);
  CHECK_NEAR(fit.loglik, forward_filter(x, m).loglik, 1e-8);
  CHECK_NEAR(fit.bic, -2.0 * fit.loglik + 7.0 * std::log(5000.0), 1e-8);
  CHECK_NEAR(fit.aic, -2.0 * fit.loglik + 14.0, 1e-8);
}

TEST_CASE("stats/hmm: EM log-likelihood never decreases") {
  Rng rng(99);
  const Vector x = hmm_simulate(two_state_truth(), 3000, rng);
  int runs = 0;
  for (int K : {2, 3}) {
    for (double floor : {1e-2, 0.5}) {  // 0.5 makes the variance floor bind
      HmmOptions opt;
      opt.var_floor = floor;
      opt.max_iter = 300;
      for (const GaussianHmm& start : hmm_starting_values(x, K, 6, 7)) {
        const HmmFit f = baum_welch(x, start, opt);
        REQUIRE(f.loglik_trace.size() == static_cast<std::size_t>(f.iterations) + 1);
        for (std::size_t k = 1; k < f.loglik_trace.size(); ++k)
          CHECK(f.loglik_trace[k] >= f.loglik_trace[k - 1] - 1e-10 * std::fabs(f.loglik_trace[k - 1]));
        CHECK_EQ(f.loglik, f.loglik_trace.back());
        double var = 0.0, mu = 0.0;
        for (double v : x) mu += v / static_cast<double>(x.size());
        for (double v : x) var += (v - mu) * (v - mu) / static_cast<double>(x.size());
        for (double v : f.params.variance) CHECK(v >= floor * var * (1.0 - 1e-12));
        ++runs;
      }
    }
  }
  CHECK_EQ(runs, 24);
}

TEST_CASE("stats/hmm: one state is the closed-form Gaussian MLE") {
  Rng rng(5);
  Vector x(1500);
  for (double& v : x) v = 0.0004 + 0.011 * rng.normal();
  const HmmFit f = fit_gaussian_hmm(x, 1);
  const double n = static_cast<double>(x.size());
  double mu = 0.0;
  for (double v : x) mu += v;
  mu /= n;
  double var = 0.0;
  for (double v : x) var += (v - mu) * (v - mu);
  var /= n;  // biased, the MLE
  CHECK_REL(f.params.mean[0], mu, 1e-12);
  CHECK_REL(f.params.variance[0], var, 1e-12);
  const double ll = -0.5 * n * (std::log(2.0 * M_PI * var) + 1.0);
  CHECK_REL(f.loglik, ll, 1e-12);
  CHECK_EQ(f.n_params, 2);
  CHECK_REL(f.bic, -2.0 * ll + 2.0 * std::log(n), 1e-12);
  CHECK(f.converged);
  CHECK_EQ(f.params.transition(0, 0), 1.0);
  CHECK_EQ(f.params.initial[0], 1.0);
}

TEST_CASE("stats/hmm: filtered probabilities at t ignore data after t") {
  Rng rng(17);
  const GaussianHmm truth = two_state_truth();
  const Vector x = hmm_simulate(truth, 800, rng);
  const HmmFit f = fit_gaussian_hmm(x, 2);
  const HmmFilter a = forward_filter(x, f.params);
  const math::Matrix sa = smooth(x, f.params);
  const std::size_t cut = 400;
  Vector y = x;
  for (std::size_t t = cut + 1; t < y.size(); ++t) y[t] = -3.0 * y[t] + 0.01 * rng.normal();
  const HmmFilter b = forward_filter(y, f.params);
  const math::Matrix sb = smooth(y, f.params);
  bool same = true;
  for (std::size_t t = 0; t <= cut; ++t)
    for (std::size_t i = 0; i < 2; ++i) same = same && a.prob(t, i) == b.prob(t, i);
  CHECK(same);
  // The smoothed probabilities do use the future, which is what makes the
  // check above meaningful.
  double moved = 0.0;
  for (std::size_t t = 0; t <= cut; ++t) moved = std::max(moved, std::fabs(sa(t, 1) - sb(t, 1)));
  CHECK(moved > 1e-6);
  CHECK(a.loglik != b.loglik);
  // Rows are distributions, and the last filtered row equals the last smoothed one.
  for (std::size_t t = 0; t < x.size(); ++t) CHECK_NEAR(a.prob(t, 0) + a.prob(t, 1), 1.0, 1e-12);
  CHECK_NEAR(a.prob(x.size() - 1, 1), sa(x.size() - 1, 1), 1e-12);
}

TEST_CASE("stats/hmm: forward-backward equals brute force over all paths") {
  Rng rng(3);
  for (int K : {2, 3}) {
    for (int rep = 0; rep < 5; ++rep) {
      const GaussianHmm m = random_model(K, rng);
      const std::size_t T = 6;
      Vector x(T);
      for (double& v : x) v = rng.normal(0.0, 1.5);
      double total = 0.0;
      const auto k = static_cast<std::size_t>(K);
      math::Matrix marg(T, k, 0.0), filt_num(T, k, 0.0);
      for_each_path(T, K, [&](const std::vector<int>& s) {
        const double p = std::exp(path_logp(x, m, s));
        total += p;
        for (std::size_t t = 0; t < T; ++t) marg(t, static_cast<std::size_t>(s[t])) += p;
      });
      const HmmFilter f = forward_filter(x, m);
      CHECK_NEAR(f.loglik, std::log(total), 1e-10);
      const math::Matrix g = smooth(x, m);
      for (std::size_t t = 0; t < T; ++t)
        for (std::size_t i = 0; i < k; ++i) CHECK_NEAR(g(t, i), marg(t, i) / total, 1e-10);
      // Filtered probabilities: the same brute force on the prefix x_1..t.
      for (std::size_t t = 0; t < T; ++t) {
        const Vector head(x.begin(), x.begin() + static_cast<std::ptrdiff_t>(t + 1));
        Vector num(k, 0.0);
        double den = 0.0;
        for_each_path(t + 1, K, [&](const std::vector<int>& s) {
          const double p = std::exp(path_logp(head, m, s));
          den += p;
          num[static_cast<std::size_t>(s[t])] += p;
        });
        for (std::size_t i = 0; i < k; ++i) CHECK_NEAR(f.prob(t, i), num[i] / den, 1e-10);
      }
    }
  }
}

TEST_CASE("stats/hmm: Viterbi equals brute force over all paths") {
  Rng rng(11);
  int cases = 0;
  for (int K : {2, 3}) {
    for (int rep = 0; rep < 10; ++rep) {
      const GaussianHmm m = random_model(K, rng);
      const std::size_t T = 7;
      Vector x(T);
      for (double& v : x) v = rng.normal(0.0, 1.5);
      double best = -std::numeric_limits<double>::infinity();
      std::vector<int> arg;
      for_each_path(T, K, [&](const std::vector<int>& s) {
        const double lp = path_logp(x, m, s);
        if (lp > best) best = lp, arg = s;
      });
      const std::vector<int> v = viterbi(x, m);
      CHECK(v == arg);
      CHECK_NEAR(path_logp(x, m, v), best, 1e-10);
      ++cases;
    }
  }
  CHECK_EQ(cases, 20);
  // A path through a zero-probability transition is never chosen.
  GaussianHmm m;
  m.initial = {1.0, 0.0};
  m.transition = math::Matrix{{1.0, 0.0}, {0.5, 0.5}};
  m.mean = {0.0, 5.0};
  m.variance = {1.0, 1.0};
  const std::vector<int> v = viterbi({0.0, 5.0, 5.0, 0.0}, m);
  CHECK(v == std::vector<int>({0, 0, 0, 0}));
}

TEST_CASE("stats/hmm: states are ordered by variance") {
  GaussianHmm m;
  m.initial = {0.2, 0.5, 0.3};
  m.mean = {0.1, -0.2, 0.3};
  m.variance = {4.0, 1.0, 9.0};
  m.transition = math::Matrix{{0.8, 0.15, 0.05}, {0.1, 0.85, 0.05}, {0.2, 0.3, 0.5}};
  std::vector<int> order;
  const GaussianHmm s = sort_states_by_variance(m, &order);
  CHECK(order == std::vector<int>({1, 0, 2}));
  CHECK(s.variance == Vector({1.0, 4.0, 9.0}));
  CHECK(s.mean == Vector({-0.2, 0.1, 0.3}));
  CHECK(s.initial == Vector({0.5, 0.2, 0.3}));
  for (std::size_t k = 0; k < 3; ++k)
    for (std::size_t l = 0; l < 3; ++l)
      CHECK_EQ(s.transition(k, l),
               m.transition(static_cast<std::size_t>(order[k]), static_cast<std::size_t>(order[l])));
  // Relabelling the states changes nothing observable: the likelihood is the
  // same and the smoothed probabilities are permuted with the states.
  Rng rng(8);
  const Vector x = hmm_simulate(m, 300, rng);
  CHECK_NEAR(forward_filter(x, m).loglik, forward_filter(x, s).loglik, 1e-9);
  const math::Matrix gm = smooth(x, m), gs = smooth(x, s);
  for (std::size_t t = 0; t < x.size(); ++t)
    for (std::size_t k = 0; k < 3; ++k) CHECK_NEAR(gs(t, k), gm(t, static_cast<std::size_t>(order[k])), 1e-12);
  // A fit to a process whose turbulent state is listed first still reports
  // the calm state first.
  GaussianHmm rev;
  rev.mean = {-0.0012, 0.0006};
  rev.variance = {0.02 * 0.02, 0.007 * 0.007};
  rev.transition = math::Matrix{{0.95, 0.05}, {0.02, 0.98}};
  rev.initial = {0.5, 0.5};
  Rng rng2(12);
  const HmmFit f = fit_gaussian_hmm(hmm_simulate(rev, 3000, rng2), 2);
  CHECK(f.params.variance[0] < f.params.variance[1]);
  CHECK_NEAR(f.params.transition(0, 0), 0.98, 0.015);
  CHECK_NEAR(std::sqrt(f.params.variance[0]), 0.007, 6e-4);
}

TEST_CASE("stats/hmm: BIC picks two states for the two-state process and one for noise") {
  Rng rng(2718);
  const Vector x = hmm_simulate(two_state_truth(), 5000, rng);
  double bic[4];
  for (int K = 1; K <= 3; ++K) bic[K] = fit_gaussian_hmm(x, K).bic;
  CHECK(bic[2] < bic[1]);
  CHECK(bic[2] < bic[3]);
  Vector z(3000);
  for (double& v : z) v = 0.0003 + 0.01 * rng.normal();
  for (int K = 1; K <= 3; ++K) bic[K] = fit_gaussian_hmm(z, K).bic;
  CHECK(bic[1] < bic[2]);
  CHECK(bic[1] < bic[3]);
  CHECK_EQ(hmm_parameter_count(3), 14);
}

TEST_CASE("stats/hmm: stationary distribution, durations and mixture quantiles") {
  const Vector pi = stationary_distribution(math::Matrix{{0.9, 0.1}, {0.3, 0.7}});
  CHECK_NEAR(pi[0], 0.75, 1e-12);
  CHECK_NEAR(pi[1], 0.25, 1e-12);
  const math::Matrix A3{{0.97, 0.02, 0.01}, {0.05, 0.9, 0.05}, {0.1, 0.1, 0.8}};
  const Vector p3 = stationary_distribution(A3);
  const Vector q3 = predict_next(p3, A3);
  for (std::size_t i = 0; i < 3; ++i) CHECK_NEAR(q3[i], p3[i], 1e-12);
  CHECK_NEAR(p3[0] + p3[1] + p3[2], 1.0, 1e-12);
  // A reducible chain (two absorbing states) has no unique stationary
  // distribution; the long-run average from the uniform start is returned.
  const Vector pr = stationary_distribution(math::Matrix{{1.0, 0.0}, {0.0, 1.0}});
  CHECK_NEAR(pr[0], 0.5, 1e-12);
  const Vector d = expected_durations(math::Matrix{{0.95, 0.05}, {0.5, 0.5}});
  CHECK_NEAR(d[0], 20.0, 1e-9);
  CHECK_NEAR(d[1], 2.0, 1e-12);

  // One component: the Gaussian quantile.
  const double z = math::inv_norm_cdf(0.01);
  CHECK_NEAR(mixture_quantile({1.0}, {0.001}, {1e-4}, 0.01), 0.001 + 0.01 * z, 1e-14);
  // Identical components give the same quantile.
  CHECK_NEAR(mixture_quantile({0.3, 0.7}, {0.0, 0.0}, {4.0, 4.0}, 0.01), 2.0 * z, 1e-12);
  // Two components: the CDF at the quantile is p, and the quantile lies
  // between the component quantiles.
  const Vector w{0.8, 0.2}, mu{0.0005, -0.002}, var{0.007 * 0.007, 0.025 * 0.025};
  const double q = mixture_quantile(w, mu, var, 0.01);
  const double F = w[0] * math::norm_cdf((q - mu[0]) / std::sqrt(var[0])) +
                   w[1] * math::norm_cdf((q - mu[1]) / std::sqrt(var[1]));
  CHECK_NEAR(F, 0.01, 1e-12);
  CHECK(q > mu[1] + std::sqrt(var[1]) * z && q < mu[0] + std::sqrt(var[0]) * z);
  // Zero weights drop out.
  CHECK_NEAR(mixture_quantile({0.0, 1.0}, mu, var, 0.05), mu[1] + std::sqrt(var[1]) * math::inv_norm_cdf(0.05), 1e-13);
  CHECK_THROWS(mixture_quantile({0.0, 0.0}, mu, var, 0.01));
  CHECK_THROWS(mixture_quantile(w, mu, var, 1.0));
}

TEST_CASE("stats/hmm: input checks") {
  GaussianHmm m = two_state_truth();
  m.transition(0, 1) = 0.5;  // row no longer sums to one
  CHECK_THROWS(m.validate());
  CHECK_THROWS(forward_filter({0.0, 1.0}, m));
  GaussianHmm v = two_state_truth();
  v.variance[1] = 0.0;
  CHECK_THROWS(v.validate());
  CHECK_THROWS(fit_gaussian_hmm(Vector(15, 0.01), 2));         // too short for two states
  CHECK_THROWS(fit_gaussian_hmm(Vector(100, 0.01), 2));        // constant
  CHECK_THROWS(fit_gaussian_hmm({0.1, NAN, 0.2, 0.3, 0.1, 0.0, 0.2, 0.3, 0.1, 0.2, 0.1, 0.3}, 1));
  CHECK_THROWS(fit_gaussian_hmm(Vector(100, 0.01), 0));
  // Starting values: the requested number, all valid.
  Rng rng(1);
  const Vector x = hmm_simulate(two_state_truth(), 500, rng);
  const std::vector<GaussianHmm> s = hmm_starting_values(x, 3, 8, 42);
  CHECK_EQ(s.size(), std::size_t{8});
  for (const GaussianHmm& g : s) g.validate();
  CHECK_EQ(hmm_starting_values(x, 1, 8, 42).size(), std::size_t{1});
  CHECK_EQ(hmm_starting_values(x, 2, 2, 42).size(), std::size_t{2});
  // Deterministic for a fixed seed.
  const HmmFit a = fit_gaussian_hmm(x, 3), b = fit_gaussian_hmm(x, 3);
  CHECK_EQ(a.loglik, b.loglik);
  CHECK(a.params.mean == b.params.mean);
}
