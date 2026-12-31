#pragma once
// Probability of backtest overfitting by combinatorially symmetric
// cross-validation (CSCV; Bailey, Borwein, López de Prado & Zhu 2017, "The
// probability of backtest overfitting", Journal of Computational Finance
// 20(4)).
//
// Input: a T x N matrix of per-period returns, one column per configuration
// of a strategy (N trials). The rows are cut into S contiguous blocks of
// equal length b = floor(T / S); the first T mod S rows are dropped so that
// the most recent data is kept. For each of the C(S, S/2) ways to choose
// half of the blocks as the in-sample (IS) set J, the rest being the
// out-of-sample (OOS) set:
//
//   * every configuration's Sharpe ratio is computed on J and on its
//     complement;
//   * n* is the configuration with the highest IS Sharpe ratio (the lowest
//     index on ties);
//   * its OOS rank r among the N OOS Sharpe ratios (1 = worst, N = best,
//     ties sharing their average rank) gives the relative rank
//     w = r / (N + 1) and the logit lambda = ln(w / (1 - w)).
//
// Sharpe ratios within a relative 1e-9 of each other count as tied. Rules
// often produce configurations whose Sharpe ratios are equal in exact
// arithmetic (a scaled copy of another configuration, say), and rounding
// would otherwise rank them in an arbitrary order.
//
// PBO is the share of splits with lambda <= 0: how often the configuration
// that looked best in-sample ended at or below the median out of sample.
// With no skill and N exchangeable configurations it is about 1/2; lambda
// lies in [-ln N, ln N].
//
// Alongside PBO the result carries the IS and OOS Sharpe ratios of the IS
// winner of every split, the least-squares line of OOS on IS Sharpe
// ("performance degradation": a slope below one, or below zero, means the
// best IS results do not carry over) and the probability that the IS winner
// loses money out of sample, i.e. has a negative OOS Sharpe ratio.
//
// Cost. Each column is centred on its full-sample mean (which leaves
// variances unchanged and keeps the sums well conditioned); per-block sums
// and sums of squares are computed once, in O(T N). A split's IS and OOS
// moments are then sums over S/2 blocks, so each split costs O(N S) rather
// than O(T N). A split and its complement swap the IS and OOS roles of the
// same two halves, so only the C(S, S/2) / 2 halves that contain the first
// block are summed, each serving two splits. For S = 16, N = 200 and
// T = 2,393 days the whole computation takes about 40 ms on one core.
//
// Splits are reported in a fixed order: for every half A containing the first
// block, in increasing order of its block bitmask (bit k = block k), the split
// with IS = A comes first and the split with IS = complement(A) second.

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::stats {

struct CscvResult {
  double pbo = 0;                 // share of splits with lambda <= 0
  std::size_t n_splits = 0;       // C(S, S/2)
  std::size_t blocks = 0;         // S
  std::size_t block_size = 0;     // rows per block, floor(T / S)
  std::size_t rows_dropped = 0;   // T mod S leading rows left out
  std::size_t n_configs = 0;      // N
  std::vector<double> lambda;     // per split: logit of the IS winner's OOS relative rank
  std::vector<double> is_sharpe;  // per split: the IS winner's IS Sharpe ratio (annualised)
  std::vector<double> oos_sharpe; // per split: the IS winner's OOS Sharpe ratio (annualised)
  std::vector<std::size_t> winner;  // per split: column index of the IS winner
  // Performance degradation: oos_sharpe = intercept + slope * is_sharpe, by
  // least squares over the splits. slope and r2 are NaN when the IS Sharpe
  // ratios of the winners do not vary.
  double slope = 0, intercept = 0, r2 = 0;
  double prob_oos_loss = 0;       // share of splits with oos_sharpe < 0
};

/// CSCV over the columns of `returns` (T x N, N >= 2) with `blocks` blocks
/// (even, 2 to 20, and at most T / 2 so every block holds two rows). Sharpe
/// ratios are mean / standard deviation (ddof = 1) times
/// sqrt(periods_per_year), and 0 for a subsample whose returns do not vary.
/// Throws std::invalid_argument for other inputs.
CscvResult cscv(const math::Matrix& returns, std::size_t blocks = 16, double periods_per_year = 252.0);

/// Logit of the relative rank of `value` among `values`: with r its average
/// rank (1 = smallest; `value` itself is counted, so it must be one of the
/// values), returns ln(w / (1 - w)) for w = r / (N + 1). Values within
/// rel_tol * max(1, |a|, |b|) of each other are ties.
double rank_logit(const std::vector<double>& values, double value, double rel_tol = 1e-9);

struct LambdaHistogram {
  std::vector<double> edges;          // bins + 1 edges, symmetric around 0
  std::vector<std::size_t> counts;    // bins
};

/// Histogram of CSCV logits over [-ln N, ln N] in an even number of equal
/// bins, so 0 is an edge. Ranks are integers (or halves, on ties), so lambda
/// takes discrete values whose spacing grows towards the tails, up to
/// ln(2N / (N - 1)) between the two highest ranks; the bins are made at least
/// that wide, so no bin is empty merely because no rank can fall in it. That
/// gives at most `max_bins` and at least 2 bins. A lambda of exactly 0 (an IS
/// winner ranked at the OOS median) is counted in the bin to the left of 0,
/// as it is in PBO, so the counts left of 0 add up to PBO times the number of
/// splits.
LambdaHistogram lambda_histogram(const std::vector<double>& lambda, std::size_t n_configs, std::size_t max_bins = 20);

}  // namespace qm::stats
