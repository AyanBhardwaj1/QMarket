// CSCV probability of backtest overfitting: agreement with a direct
// enumeration of the splits, and the behaviour the method promises on
// configurations with no skill and with one real edge.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <stdexcept>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/overfitting.hpp"
#include "qm/stats/performance.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using math::Matrix;

namespace {

Matrix noise(std::size_t T, std::size_t N, std::uint64_t seed, double drift_first = 0.0) {
  Rng rng(seed);
  Matrix R(T, N);
  for (std::size_t t = 0; t < T; ++t)
    for (std::size_t j = 0; j < N; ++j) R(t, j) = (j == 0 ? drift_first : 0.0) + 0.01 * rng.normal();
  return R;
}

struct Split {
  double lambda, is, oos;
  std::size_t winner;
};

/// The definition, applied literally: every split built as explicit IS and
/// OOS series, Sharpe ratios by stats::sharpe_ratio, ranks by counting.
/// Splits in the documented order (halves containing block 0 by increasing
/// bitmask; IS = half first, IS = complement second).
std::vector<Split> brute_force(const Matrix& R, std::size_t S, double ppy) {
  const std::size_t T = R.rows(), N = R.cols(), b = T / S, drop = T % S;
  std::vector<Split> out;
  const auto sharpes = [&](std::size_t mask) {
    std::vector<double> sr(N);
    for (std::size_t j = 0; j < N; ++j) {
      std::vector<double> x;
      for (std::size_t k = 0; k < S; ++k)
        if (mask >> k & 1u)
          for (std::size_t t = 0; t < b; ++t) x.push_back(R(drop + k * b + t, j));
      sr[j] = stats::sharpe_ratio(x, ppy);
    }
    return sr;
  };
  const std::size_t all = (std::size_t{1} << S) - 1;
  for (std::size_t m = 1; m <= all; m += 2) {  // bit 0 set
    if (static_cast<std::size_t>(std::popcount(m)) != S / 2) continue;
    for (const std::size_t is_mask : {m, all & ~m}) {
      const std::vector<double> is = sharpes(is_mask), oos = sharpes(all & ~is_mask);
      std::size_t w = 0;
      for (std::size_t j = 1; j < N; ++j)
        if (is[j] > is[w]) w = j;
      double rank = 0.0;
      for (std::size_t j = 0; j < N; ++j) rank += oos[j] < oos[w] ? 1.0 : oos[j] == oos[w] ? 0.5 : 0.0;
      rank += 0.5;  // the winner itself counts half of its own tie
      const double omega = rank / static_cast<double>(N + 1);
      out.push_back({std::log(omega / (1.0 - omega)), is[w], oos[w], w});
    }
  }
  return out;
}

}  // namespace

TEST_CASE("stats/overfitting: CSCV matches a direct enumeration of every split") {
  struct Case {
    std::size_t T, N, S;
  };
  for (const Case c : {Case{83, 5, 2}, Case{120, 7, 4}, Case{203, 6, 6}, Case{250, 9, 8}}) {
    const Matrix R = noise(c.T, c.N, 1000 + c.S, 0.0004);
    const stats::CscvResult res = stats::cscv(R, c.S, 252.0);
    const std::vector<Split> ref = brute_force(R, c.S, 252.0);
    std::size_t combos = 1;
    for (std::size_t k = 0; k < c.S / 2; ++k) combos = combos * (c.S - k) / (k + 1);
    REQUIRE(ref.size() == combos);
    REQUIRE(res.n_splits == combos);
    REQUIRE(res.lambda.size() == combos);
    CHECK_EQ(res.blocks, c.S);
    CHECK_EQ(res.block_size, c.T / c.S);
    CHECK_EQ(res.rows_dropped, c.T % c.S);
    CHECK_EQ(res.n_configs, c.N);
    std::size_t below = 0, losses = 0;
    for (std::size_t i = 0; i < combos; ++i) {
      CHECK_EQ(res.winner[i], ref[i].winner);
      CHECK_NEAR(res.lambda[i], ref[i].lambda, 1e-12);
      CHECK_NEAR(res.is_sharpe[i], ref[i].is, 1e-9);
      CHECK_NEAR(res.oos_sharpe[i], ref[i].oos, 1e-9);
      below += ref[i].lambda <= 0.0;
      losses += ref[i].oos < 0.0;
    }
    CHECK_NEAR(res.pbo, static_cast<double>(below) / static_cast<double>(combos), 1e-15);
    CHECK_NEAR(res.prob_oos_loss, static_cast<double>(losses) / static_cast<double>(combos), 1e-15);
    // Degradation: the least-squares line of OOS on IS Sharpe of the winners.
    std::vector<double> x, y;
    for (const Split& s : ref) {
      x.push_back(s.is);
      y.push_back(s.oos);
    }
    const double mx = stats::mean(x), my = stats::mean(y);
    double sxy = 0, sxx = 0, syy = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
      sxy += (x[i] - mx) * (y[i] - my);
      sxx += (x[i] - mx) * (x[i] - mx);
      syy += (y[i] - my) * (y[i] - my);
    }
    CHECK_NEAR(res.slope, sxy / sxx, 1e-8);
    CHECK_NEAR(res.intercept, my - sxy / sxx * mx, 1e-8);
    CHECK_NEAR(res.r2, sxy * sxy / (sxx * syy), 1e-8);
  }
}

TEST_CASE("stats/overfitting: configurations with no skill give a PBO near one half") {
  // 50 configurations of independent noise: whichever looks best in-sample is
  // an arbitrary draw out of sample, so in every split the chance that it ends
  // at or below the median is exactly 1/2 and the expected PBO is 1/2. All
  // splits of one sample share its data, so one sample's PBO scatters widely
  // around 1/2 (over 60 samples of this design: 10% below 0.31, 10% above
  // 0.69); the PRD band [0.3, 0.7] is for the PBO of the design, estimated
  // here over 20 samples, and must hold for most single samples.
  std::vector<double> pbos;
  std::size_t inside = 0;
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    const stats::CscvResult res = stats::cscv(noise(800, 50, 77 + seed), 16, 252.0);
    CHECK_EQ(res.n_splits, std::size_t{12870});
    pbos.push_back(res.pbo);
    inside += res.pbo >= 0.3 && res.pbo <= 0.7;
  }
  const double m = stats::mean(pbos);
  CHECK(m >= 0.3 && m <= 0.7);
  CHECK_NEAR(m, 0.5, 0.08);
  CHECK(inside >= 14);
}

TEST_CASE("stats/overfitting: one configuration with a real edge gives a PBO near zero") {
  // Daily drift 0.15% at 1% volatility, an annual Sharpe ratio of about 2.4,
  // among 49 configurations of noise over ten years: it wins in-sample in
  // most splits and stays in the top half out of sample.
  std::vector<double> pbos;
  for (std::uint64_t seed = 1; seed <= 5; ++seed) {
    const stats::CscvResult res = stats::cscv(noise(2520, 50, 300 + seed, 0.0015), 16, 252.0);
    CHECK(res.pbo < 0.1);
    pbos.push_back(res.pbo);
    const auto wins = static_cast<double>(std::count(res.winner.begin(), res.winner.end(), std::size_t{0}));
    CHECK(wins / static_cast<double>(res.n_splits) > 0.5);
    CHECK(res.prob_oos_loss < 0.1);
  }
  CHECK(stats::mean(pbos) < 0.05);
}

TEST_CASE("stats/overfitting: the logit is antisymmetric and bounded by ln N") {
  // Ranks k and N + 1 - k have opposite logits; the median rank has logit 0.
  const std::vector<double> v{0.3, -1.2, 2.5, 0.0, 0.9, -0.4, 1.7};
  std::vector<double> sorted = v;
  std::sort(sorted.begin(), sorted.end());
  const std::size_t N = v.size();
  for (std::size_t k = 0; k < N; ++k)
    CHECK_NEAR(stats::rank_logit(v, sorted[k]), -stats::rank_logit(v, sorted[N - 1 - k]), 1e-14);
  CHECK_NEAR(stats::rank_logit(v, sorted[N / 2]), 0.0, 1e-15);
  CHECK_NEAR(stats::rank_logit(v, sorted.back()), std::log(static_cast<double>(N)), 1e-14);
  CHECK_NEAR(stats::rank_logit(v, sorted.front()), -std::log(static_cast<double>(N)), 1e-14);
  // Ties share their average rank: two values tied for the top rank 6.5 of 7.
  const std::vector<double> tied{1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 6.0};
  CHECK_NEAR(stats::rank_logit(tied, 6.0), std::log(6.5 / 1.5), 1e-14);
  CHECK_THROWS(stats::rank_logit(v, 42.0));

  // With no skill the OOS rank of the IS winner is uniform over 1..N, so the
  // logits spread symmetrically around zero within [-ln N, ln N].
  const stats::CscvResult res = stats::cscv(noise(1600, 40, 9), 16, 252.0);
  double lo = 0, hi = 0, sum = 0;
  for (double l : res.lambda) {
    lo = std::min(lo, l);
    hi = std::max(hi, l);
    sum += l;
  }
  CHECK(lo >= -std::log(40.0) - 1e-12);
  CHECK(hi <= std::log(40.0) + 1e-12);
  CHECK(std::fabs(sum / static_cast<double>(res.lambda.size())) < 0.4);
  const stats::LambdaHistogram h = stats::lambda_histogram(res.lambda, 40, 20);
  REQUIRE(h.edges.size() == h.counts.size() + 1);
  CHECK(h.counts.size() % 2 == 0);
  CHECK_NEAR(h.edges.front(), -std::log(40.0), 1e-12);
  CHECK_NEAR(h.edges.back(), std::log(40.0), 1e-12);
  CHECK_NEAR(h.edges[h.counts.size() / 2], 0.0, 1e-12);
  std::size_t left = 0, total = 0;
  for (std::size_t k = 0; k < h.counts.size(); ++k) {
    total += h.counts[k];
    if (k < h.counts.size() / 2) left += h.counts[k];
  }
  CHECK_EQ(total, res.n_splits);
  CHECK_EQ(left, static_cast<std::size_t>(std::llround(res.pbo * static_cast<double>(res.n_splits))));
  // The mass on each side of zero is about the same with no skill.
  CHECK(std::fabs(static_cast<double>(left) / static_cast<double>(total) - 0.5) < 0.2);
}

TEST_CASE("stats/overfitting: ties, identical columns and invalid input") {
  // Identical configurations are all tied: rank (N + 1) / 2, logit 0, every
  // split counts as overfit (lambda <= 0) and degradation is undefined only
  // when the winners' IS Sharpe ratios do not vary.
  Matrix same(200, 4);
  Rng rng(5);
  for (std::size_t t = 0; t < 200; ++t) {
    const double x = 0.01 * rng.normal();
    for (std::size_t j = 0; j < 4; ++j) same(t, j) = x;
  }
  const stats::CscvResult r1 = stats::cscv(same, 4, 252.0);
  for (double l : r1.lambda) CHECK_NEAR(l, 0.0, 1e-15);
  for (std::size_t w : r1.winner) CHECK_EQ(w, std::size_t{0});
  CHECK_NEAR(r1.pbo, 1.0, 0.0);

  // Scaled copies have the same Sharpe ratio in exact arithmetic and must tie
  // despite rounding.
  Matrix scaled(200, 3);
  for (std::size_t t = 0; t < 200; ++t) {
    scaled(t, 0) = same(t, 0);
    scaled(t, 1) = 3.0 * same(t, 0);
    scaled(t, 2) = 0.1 * same(t, 0);
  }
  const stats::CscvResult r2 = stats::cscv(scaled, 4, 252.0);
  for (double l : r2.lambda) CHECK_NEAR(l, 0.0, 1e-15);

  // Constant columns have a Sharpe ratio of 0, like stats::sharpe_ratio.
  Matrix flat(100, 2, 0.001);
  const stats::CscvResult r3 = stats::cscv(flat, 2, 252.0);
  CHECK_EQ(r3.n_splits, std::size_t{2});
  for (double s : r3.is_sharpe) CHECK_NEAR(s, 0.0, 0.0);
  CHECK(std::isnan(r3.slope));

  CHECK_THROWS(stats::cscv(Matrix(100, 1, 0.0), 4, 252.0));   // one configuration
  CHECK_THROWS(stats::cscv(noise(100, 3, 1), 5, 252.0));      // odd block count
  CHECK_THROWS(stats::cscv(noise(100, 3, 1), 22, 252.0));     // too many blocks
  CHECK_THROWS(stats::cscv(noise(100, 3, 1), 0, 252.0));
  CHECK_THROWS(stats::cscv(noise(7, 3, 1), 4, 252.0));        // fewer than two rows per block
  CHECK_THROWS(stats::cscv(noise(100, 3, 1), 4, 0.0));
  CHECK_THROWS(stats::lambda_histogram({0.1}, 1, 20));
}
