#pragma once
// Gaussian hidden Markov model for regime analysis (Hamilton 1989).
//
//   S_t in {0..K-1} a Markov chain,  P(S_1 = i) = pi_i,  P(S_t+1 = j | S_t = i) = a_ij
//   x_t | S_t = i  ~  N(mu_i, sigma_i^2),  independent given the state path
//
// Estimation is Baum-Welch EM (Baum, Petrie, Soules & Weiss 1970; Dempster,
// Laird & Rubin 1977) with the scaled forward-backward recursions of Rabiner
// (1989, section V.A): the forward variables are renormalised to sum to one
// at every step and the log-likelihood is the sum of the log normalisers, so
// nothing underflows on long series. Emission densities are evaluated in log
// space and shifted by their per-day maximum before exponentiation, which
// keeps a crash-sized return in a low-variance state finite.
//
// The M-step is the closed form: pi = gamma_1, a_ij proportional to the
// expected transition counts, and the gamma-weighted mean and variance of each
// state. Each variance is held at or above a floor (a fraction of the sample
// variance). Without it the likelihood is unbounded, a state collapsing onto a
// single observation (Kiefer & Wolfowitz 1956); the floored M-step is the exact
// constrained maximiser, because the expected complete-data log-likelihood is
// unimodal in each variance, so EM still never decreases the likelihood.
//
// EM finds a local maximum, so the fit runs several starts: quantile-based
// ones (observations grouped by a rolling volatility, by the size of the
// move, and by the move itself) and random ones. Every start gets 30 EM
// iterations, and the three with the highest likelihood then run on to
// convergence: the "em-EM" strategy of Biernacki, Celeux & Govaert (2003),
// which near the optimum saves most of the cost of EM's slow linear
// convergence. States are then ordered by variance, so state 0 is the
// calmest; every array is permuted consistently.
//
// Model choice uses BIC (Schwarz 1978) with K^2 + 2K - 1 free parameters:
// K - 1 initial probabilities, K(K - 1) transition probabilities, K means and
// K variances. Decoding uses the Viterbi algorithm (Viterbi 1967; Forney 1973)
// in log space. Filtered probabilities P(S_t | x_1..t) use no data after t;
// smoothed probabilities P(S_t | x_1..T) use the whole sample.
//
// References: Hamilton, J. (1989), Econometrica 57(2); Rabiner, L. (1989),
// Proceedings of the IEEE 77(2); Biernacki, C., Celeux, G. & Govaert, G.
// (2003), Computational Statistics & Data Analysis 41(3-4); Zucchini,
// MacDonald & Langrock (2016), Hidden Markov Models for Time Series, 2nd ed.,
// chapters 3-5.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"

namespace qm::stats {

using math::Matrix;
using math::Vector;

struct GaussianHmm {
  Vector initial;     // pi_i = P(S_1 = i)
  Matrix transition;  // a_ij = P(S_t+1 = j | S_t = i); rows sum to one
  Vector mean;        // mu_i
  Vector variance;    // sigma_i^2

  std::size_t states() const noexcept { return mean.size(); }
  /// Throws std::invalid_argument when the dimensions disagree or a
  /// probability, row sum or variance is out of range.
  void validate() const;
};

struct HmmOptions {
  int n_starts = 8;         // starting values (one for K = 1)
  int max_iter = 1000;      // EM iterations per start
  double tol = 1e-8;        // stop when the log-likelihood gains less than tol * (1 + |loglik|)
  double var_floor = 1e-2;  // each state's variance stays >= var_floor * sample variance
  std::uint64_t seed = 0x5eed'0b5e'9e11'0001ULL;  // random starts
  /// Optional executor for the independent EM runs: must call fn(i) once for
  /// every i in [0, n), in any order or concurrently. The fit does not depend
  /// on it. Empty runs them one after another.
  std::function<void(std::size_t n, const std::function<void(std::size_t)>& fn)> parallel;
};

struct HmmFit {
  GaussianHmm params;    // states ordered by increasing variance
  double loglik = 0;
  double aic = 0;
  double bic = 0;
  int n_params = 0;      // K^2 + 2K - 1
  int iterations = 0;    // EM iterations of the winning start
  bool converged = false;
  int best_start = 0;    // index into the starting values that won
  Vector loglik_trace;   // log-likelihood before each M-step of the winning start, then at the end
};

struct HmmFilter {
  Matrix prob;        // T x K, row t: P(S_t = i | x_1..t)
  double loglik = 0;  // log p(x_1..T)
};

/// Free parameters of a K-state Gaussian HMM: K^2 + 2K - 1.
int hmm_parameter_count(int states) noexcept;

/// Forward filter: filtered state probabilities and the log-likelihood.
HmmFilter forward_filter(const Vector& x, const GaussianHmm& m);

/// Forward-backward smoother: T x K, row t: P(S_t = i | x_1..T).
Matrix smooth(const Vector& x, const GaussianHmm& m);

/// Most probable state path (Viterbi, in log space).
std::vector<int> viterbi(const Vector& x, const GaussianHmm& m);

/// Stationary distribution of a transition matrix: the solution of
/// pi A = pi, sum pi = 1, or the Cesaro average of pi_0 A^n from the uniform
/// distribution when that system is singular (a reducible chain).
Vector stationary_distribution(const Matrix& transition);

/// Expected sojourn time 1 / (1 - a_ii) of each state, in steps.
Vector expected_durations(const Matrix& transition);

/// Next-step state distribution p' A from a distribution p over today's state.
Vector predict_next(const Vector& prob, const Matrix& transition);

/// Quantile of the Gaussian mixture sum_i w_i N(mean_i, variance_i) at
/// probability p in (0, 1): the root of the mixture CDF minus p, found with
/// Brent's method between the smallest and largest component quantiles,
/// which always bracket it.
double mixture_quantile(const Vector& weights, const Vector& mean, const Vector& variance, double p);

/// Reorders the states by increasing variance (ties by mean): initial,
/// transition rows and columns, means and variances are permuted together.
/// `order`, when given, receives the old index of each new state.
GaussianHmm sort_states_by_variance(const GaussianHmm& m, std::vector<int>* order = nullptr);

/// Starting values for EM, quantile-based first, then random, n_starts in all
/// (one for K = 1). Requires at least 2K observations.
std::vector<GaussianHmm> hmm_starting_values(const Vector& x, int states, int n_starts, std::uint64_t seed);

/// One Baum-Welch run from `start`. States keep the order of `start`.
HmmFit baum_welch(const Vector& x, const GaussianHmm& start, const HmmOptions& opt = {});

/// Fits a K-state model (K >= 1) from the starting values in two stages (see
/// above) and returns the fit with the highest log-likelihood, states
/// ordered by variance. Ties go to the earlier start. Throws
/// std::invalid_argument for fewer than 10 K observations, non-finite data
/// or data that does not vary.
HmmFit fit_gaussian_hmm(const Vector& x, int states, const HmmOptions& opt = {});

/// Simulates n observations (and the state path) from the model.
Vector hmm_simulate(const GaussianHmm& m, std::size_t n, Rng& rng, std::vector<int>* path = nullptr);

}  // namespace qm::stats
