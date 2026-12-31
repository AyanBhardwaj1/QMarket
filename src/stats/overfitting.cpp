#include "qm/stats/overfitting.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace qm::stats {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kTieTol = 1e-9;  // relative: Sharpe ratios this close are ties

// Annualised Sharpe ratio of a subsample from its size n, the sum s and the
// sum of squares q of its returns centred on mu. A variance below 1e-10 of
// the raw second moment is rounding residue (a subsample whose returns are
// all equal) and gives 0, as stats::sharpe_ratio does for a constant series.
double sharpe_from_moments(double mu, double s, double q, double n, double ann) {
  const double ss = q - s * s / n;
  if (!(q > 0.0) || !(ss > 1e-10 * q)) return 0.0;
  return (mu + s / n) / std::sqrt(ss / (n - 1.0)) * ann;
}

// Every bitmask of `n` bits with `k` bits set, in increasing order (Gosper's hack).
template <class F>
void for_each_combination(unsigned n, unsigned k, F&& f) {
  if (k == 0) {
    f(std::uint32_t{0});
    return;
  }
  const std::uint32_t limit = std::uint32_t{1} << n;
  for (std::uint32_t m = (std::uint32_t{1} << k) - 1; m < limit;) {
    f(m);
    const std::uint32_t c = m & (~m + 1);
    const std::uint32_t r = m + c;
    m = (((r ^ m) >> 2) / c) | r;
  }
}

}  // namespace

double rank_logit(const std::vector<double>& values, double value, double rel_tol) {
  std::size_t less = 0, equal = 0;
  for (double v : values) {
    const double tol = rel_tol * std::max({1.0, std::fabs(v), std::fabs(value)});
    if (std::fabs(v - value) <= tol) ++equal;
    else if (v < value) ++less;
  }
  if (equal == 0) throw std::invalid_argument("rank_logit: value is not one of the values");
  const double n = static_cast<double>(values.size());
  const double rank = static_cast<double>(less) + 0.5 * static_cast<double>(equal + 1);
  const double w = rank / (n + 1.0);
  return std::log(w / (1.0 - w));
}

CscvResult cscv(const math::Matrix& R, std::size_t S, double periods_per_year) {
  const std::size_t T = R.rows(), N = R.cols();
  if (N < 2) throw std::invalid_argument("cscv: at least two configurations are needed");
  if (S < 2 || S > 20 || S % 2 != 0) throw std::invalid_argument("cscv: the number of blocks must be even, 2 to 20");
  if (T < 2 * S) throw std::invalid_argument("cscv: every block needs at least two rows");
  if (!(periods_per_year > 0.0)) throw std::invalid_argument("cscv: periods_per_year must be positive");
  const std::size_t b = T / S, first = T - b * S, half = S / 2;
  const double ann = std::sqrt(periods_per_year);

  // Centre each column on its mean over the rows used (running mean: exact for
  // a constant column, so its centred values are exactly zero).
  std::vector<double> mu(N, 0.0);
  for (std::size_t t = first; t < T; ++t) {
    const double k = static_cast<double>(t - first + 1);
    const double* row = R.row(t);
    for (std::size_t j = 0; j < N; ++j) mu[j] += (row[j] - mu[j]) / k;
  }
  // Per-block sums and sums of squares of the centred returns, block-major.
  std::vector<double> bs(S * N, 0.0), bq(S * N, 0.0), ts(N, 0.0), tq(N, 0.0);
  for (std::size_t blk = 0; blk < S; ++blk) {
    double* s = bs.data() + blk * N;
    double* q = bq.data() + blk * N;
    for (std::size_t t = first + blk * b; t < first + (blk + 1) * b; ++t) {
      const double* row = R.row(t);
      for (std::size_t j = 0; j < N; ++j) {
        const double d = row[j] - mu[j];
        s[j] += d;
        q[j] += d * d;
      }
    }
    for (std::size_t j = 0; j < N; ++j) ts[j] += s[j], tq[j] += q[j];
  }

  CscvResult out;
  out.blocks = S;
  out.block_size = b;
  out.rows_dropped = first;
  out.n_configs = N;
  // C(S, S/2), as 2 C(S - 1, S/2 - 1): the halves holding block 0 and their complements.
  std::size_t n_halves = 1;
  for (std::size_t i = 1; i <= half - 1; ++i) n_halves = n_halves * (S - half + i) / i;
  out.n_splits = 2 * n_halves;
  out.lambda.reserve(out.n_splits);
  out.is_sharpe.reserve(out.n_splits);
  out.oos_sharpe.reserve(out.n_splits);
  out.winner.reserve(out.n_splits);

  const double nh = static_cast<double>(half * b);
  std::vector<double> sa(N), qa(N), shA(N), shB(N);
  auto record = [&](const std::vector<double>& is, const std::vector<double>& oos) {
    std::size_t best = 0;
    for (std::size_t j = 1; j < N; ++j)
      if (is[j] > is[best] + kTieTol * std::max({1.0, std::fabs(is[j]), std::fabs(is[best])})) best = j;
    out.lambda.push_back(rank_logit(oos, oos[best], kTieTol));
    out.is_sharpe.push_back(is[best]);
    out.oos_sharpe.push_back(oos[best]);
    out.winner.push_back(best);
  };
  for_each_combination(static_cast<unsigned>(S - 1), static_cast<unsigned>(half - 1), [&](std::uint32_t m) {
    const std::uint32_t mask = (m << 1) | 1u;  // block 0 is always in half A
    std::fill(sa.begin(), sa.end(), 0.0);
    std::fill(qa.begin(), qa.end(), 0.0);
    for (std::size_t blk = 0; blk < S; ++blk) {
      if (!((mask >> blk) & 1u)) continue;
      const double* s = bs.data() + blk * N;
      const double* q = bq.data() + blk * N;
      for (std::size_t j = 0; j < N; ++j) sa[j] += s[j], qa[j] += q[j];
    }
    for (std::size_t j = 0; j < N; ++j) {
      shA[j] = sharpe_from_moments(mu[j], sa[j], qa[j], nh, ann);
      shB[j] = sharpe_from_moments(mu[j], ts[j] - sa[j], tq[j] - qa[j], nh, ann);
    }
    record(shA, shB);  // IS = A
    record(shB, shA);  // IS = complement of A
  });

  const double n = static_cast<double>(out.n_splits);
  std::size_t at_or_below = 0, losses = 0;
  for (std::size_t k = 0; k < out.n_splits; ++k) {
    at_or_below += out.lambda[k] <= 0.0;
    losses += out.oos_sharpe[k] < 0.0;
  }
  out.pbo = static_cast<double>(at_or_below) / n;
  out.prob_oos_loss = static_cast<double>(losses) / n;

  // Least squares of OOS on IS Sharpe, two-pass for accuracy.
  double mx = 0.0, my = 0.0;
  for (std::size_t k = 0; k < out.n_splits; ++k) mx += out.is_sharpe[k], my += out.oos_sharpe[k];
  mx /= n;
  my /= n;
  double sxx = 0.0, sxy = 0.0, syy = 0.0, x2 = 0.0;
  for (std::size_t k = 0; k < out.n_splits; ++k) {
    const double dx = out.is_sharpe[k] - mx, dy = out.oos_sharpe[k] - my;
    sxx += dx * dx;
    sxy += dx * dy;
    syy += dy * dy;
    x2 += out.is_sharpe[k] * out.is_sharpe[k];
  }
  if (sxx > 1e-14 * x2 && sxx > 0.0) {
    out.slope = sxy / sxx;
    out.intercept = my - out.slope * mx;
    out.r2 = syy > 0.0 ? sxy * sxy / (sxx * syy) : kNaN;
  } else {
    out.slope = kNaN;
    out.intercept = kNaN;
    out.r2 = kNaN;
  }
  return out;
}

LambdaHistogram lambda_histogram(const std::vector<double>& lambda, std::size_t n_configs, std::size_t max_bins) {
  if (n_configs < 2) throw std::invalid_argument("lambda_histogram: at least two configurations are needed");
  const double N = static_cast<double>(n_configs), range = 2.0 * std::log(N);
  const double gap = std::log(2.0 * N / (N - 1.0));  // between the logits of ranks N - 1 and N
  std::size_t bins = std::min<std::size_t>(std::max<std::size_t>(max_bins, 2), static_cast<std::size_t>(range / gap + 1e-9));
  bins = std::max<std::size_t>(2, bins - bins % 2);
  const std::size_t half = bins / 2;
  const double w = std::log(N) / static_cast<double>(half);
  LambdaHistogram hst;
  hst.edges.resize(bins + 1);
  for (std::size_t k = 0; k <= bins; ++k)
    hst.edges[k] = (static_cast<double>(k) - static_cast<double>(half)) * w;
  hst.counts.assign(bins, 0);
  for (double x : lambda) {
    if (!std::isfinite(x)) continue;
    // Bins are [e_k, e_k+1), except that 0 belongs to the bin left of it.
    std::ptrdiff_t idx;
    if (x < 0.0) idx = static_cast<std::ptrdiff_t>(half) - static_cast<std::ptrdiff_t>(std::ceil(-x / w));
    else if (x == 0.0) idx = static_cast<std::ptrdiff_t>(half) - 1;
    else idx = static_cast<std::ptrdiff_t>(half) + static_cast<std::ptrdiff_t>(std::floor(x / w));
    idx = std::clamp<std::ptrdiff_t>(idx, 0, static_cast<std::ptrdiff_t>(bins) - 1);
    ++hst.counts[static_cast<std::size_t>(idx)];
  }
  return hst;
}

}  // namespace qm::stats
