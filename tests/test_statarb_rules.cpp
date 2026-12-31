// Systematic trading rules: weights checked by hand on small price paths, no
// use of later prices, and volatility targeting reaching its target.

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"
#include "qm/statarb/backtest.hpp"
#include "qm/statarb/rules.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::statarb;

namespace {

Matrix from_columns(const std::vector<std::vector<double>>& cols) {
  Matrix P(cols.front().size(), cols.size());
  for (std::size_t i = 0; i < cols.size(); ++i)
    for (std::size_t t = 0; t < cols[i].size(); ++t) P(t, i) = cols[i][t];
  return P;
}

/// Geometric path from 100 with the given daily return on every day.
std::vector<double> path(std::size_t T, const std::function<double(std::size_t)>& ret) {
  std::vector<double> p(T, 100.0);
  for (std::size_t t = 1; t < T; ++t) p[t] = p[t - 1] * (1.0 + ret(t));
  return p;
}

Matrix random_walks(std::size_t T, std::size_t n, std::uint64_t seed) {
  Rng rng(seed);
  Matrix P(T, n);
  for (std::size_t i = 0; i < n; ++i) {
    double lp = std::log(50.0 + 10.0 * static_cast<double>(i));
    for (std::size_t t = 0; t < T; ++t) {
      if (t > 0) lp += 0.0002 + 0.015 * rng.normal();
      P(t, i) = std::exp(lp);
    }
  }
  return P;
}

void check_rows(const Matrix& W, std::size_t t, const std::vector<double>& expected, double tol = 1e-12) {
  REQUIRE(W.cols() == expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) CHECK_NEAR(W(t, i), expected[i], tol);
}

}  // namespace

TEST_CASE("statarb/rules: price returns, EWMA volatility and leg sizes") {
  const Matrix P = from_columns({{100, 110, 99}, {50, 50, 55}});
  const Matrix R = price_returns(P);
  check_rows(R, 0, {0.0, 0.0});
  check_rows(R, 1, {0.10, 0.0});
  check_rows(R, 2, {-0.10, 0.10});
  CHECK_THROWS(price_returns(from_columns({{100, 0, 99}})));
  CHECK_THROWS(price_returns(from_columns({{100, std::nan(""), 99}})));

  // The EWMA of squared returns, normalised by the sum of its weights.
  const Vector v = ewma_volatility({1.0, 0.0, 2.0}, 0.5, 1);
  CHECK_NEAR(v[0], 1.0, 1e-15);
  CHECK_NEAR(v[1], std::sqrt(0.5 / 1.5), 1e-15);
  CHECK_NEAR(v[2], std::sqrt((0.25 + 4.0) / 1.75), 1e-15);
  const Vector early = ewma_volatility({0.01, 0.01, 0.01}, 0.9, 3);
  CHECK(std::isnan(early[0]) && std::isnan(early[1]));
  CHECK_NEAR(early[2], 0.01, 1e-15);
  CHECK_THROWS(ewma_volatility({0.01}, 1.0, 1));
  CHECK_NEAR(decay_from_halflife(2.0), std::sqrt(0.5), 1e-15);
  CHECK_THROWS(decay_from_halflife(0.0));

  CHECK_EQ(leg_size(12, 0.25, false), std::size_t{3});
  CHECK_EQ(leg_size(12, 0.5, true), std::size_t{6});
  CHECK_EQ(leg_size(12, 1.0, true), std::size_t{6});
  CHECK_EQ(leg_size(12, 1.0, false), std::size_t{12});
  CHECK_EQ(leg_size(3, 0.05, true), std::size_t{1});
  CHECK_EQ(leg_size(2, 1.0, true), std::size_t{1});
}

TEST_CASE("statarb/rules: time-series momentum by hand") {
  // Asset 0 rises 1% a day and asset 1 falls 1% a day, so both have an EWMA
  // volatility of exactly 1% a day, 0.01 sqrt(252) a year, from the first
  // day the estimate is used (20 returns).
  const std::size_t T = 40;
  const Matrix P = from_columns({path(T, [](std::size_t) { return 0.01; }), path(T, [](std::size_t) { return -0.01; })});
  TsMomentumConfig cfg;
  cfg.lookback = 3;
  cfg.vol_target = 0.10;
  cfg.leverage_cap = 2.0;
  CHECK_EQ(cfg.warmup(), std::size_t{20});
  const Matrix W = ts_momentum_weights(P, cfg);
  const double scale = 0.10 / (0.01 * std::sqrt(252.0));  // 0.63: below the cap
  for (std::size_t t = 0; t < 20; ++t) check_rows(W, t, {0.0, 0.0});
  for (std::size_t t = 20; t < T; ++t) check_rows(W, t, {scale / 2.0, -scale / 2.0});

  cfg.vol_target = 0.40;  // 2.52 times: capped at 2
  const Matrix Wc = ts_momentum_weights(P, cfg);
  for (std::size_t t = 20; t < T; ++t) check_rows(Wc, t, {1.0, -1.0});

  // A long lookback delays the start; after the reversal the sign follows the
  // lookback return.
  const Matrix Q = from_columns({path(60, [](std::size_t t) { return t <= 30 ? 0.01 : -0.01; })});
  cfg.vol_target = 0.10;
  cfg.lookback = 25;
  const Matrix V = ts_momentum_weights(Q, cfg);
  for (std::size_t t = 0; t < 25; ++t) CHECK_EQ(V(t, 0), 0.0);
  for (std::size_t t = 25; t < 60; ++t) {
    const double past = Q(t, 0) / Q(t - 25, 0) - 1.0;
    CHECK_NEAR(V(t, 0), (past > 0 ? 1.0 : -1.0) * scale, 1e-12);
  }
  CHECK(V(26, 0) > 0.0);
  CHECK(V(59, 0) < 0.0);
}

TEST_CASE("statarb/rules: moving-average crossover by hand") {
  // fast 2, slow 3. Row 2: (11 + 12) / 2 = 11.5 > 11; row 4: 10.5 < 11;
  // row 6: 9.5 < 9.67; row 7: 10.5 > 10. The constant asset never crosses.
  const Matrix P = from_columns({{10, 11, 12, 11, 10, 9, 10, 11, 12}, {10, 10, 10, 10, 10, 10, 10, 10, 10}});
  MaCrossoverConfig cfg;
  cfg.fast = 2;
  cfg.slow = 3;
  CHECK_EQ(cfg.warmup(), std::size_t{2});
  const Matrix W = ma_crossover_weights(P, cfg);
  const std::vector<double> on{0, 0, 1, 1, 0, 0, 0, 1, 1};
  for (std::size_t t = 0; t < on.size(); ++t) check_rows(W, t, {0.5 * on[t], 0.0});

  // fast 1 compares the price itself with the slow average.
  cfg.fast = 1;
  const Matrix W1 = ma_crossover_weights(P, cfg);
  const std::vector<double> on1{0, 0, 1, 0, 0, 0, 1, 1, 1};  // 12 > 11, 11 < 11.33, 10 < 11, 9 < 10, 10 > 9.67, ...
  for (std::size_t t = 0; t < on1.size(); ++t) CHECK_NEAR(W1(t, 0), 0.5 * on1[t], 0.0);

  cfg.fast = 3;
  CHECK_THROWS(ma_crossover_weights(P, cfg));  // fast must be shorter than slow
  cfg.fast = 0;
  CHECK_THROWS(ma_crossover_weights(P, cfg));
}

TEST_CASE("statarb/rules: cross-sectional momentum by hand") {
  // Formation 2 days ending 1 day ago, rebalanced every 2 days from row 3.
  // Row 3 ranks P(2) / P(0): A +10%, B +5%, C 0, D -10%.
  // Row 5 ranks P(4) / P(2): B +14.3%, C 0, D 0, A -9.1%.
  const Matrix P = from_columns({{100, 101, 110, 110, 100, 100, 100},
                                 {100, 105, 105, 105, 120, 120, 120},
                                 {100, 100, 100, 100, 100, 100, 100},
                                 {100, 95, 90, 90, 90, 90, 90}});
  XsMomentumConfig cfg;
  cfg.formation = 2;
  cfg.skip = 1;
  cfg.top_fraction = 0.25;
  cfg.rebalance = 2;
  cfg.long_short = false;
  CHECK_EQ(cfg.warmup(), std::size_t{3});
  const Matrix W = xs_momentum_weights(P, cfg);
  for (std::size_t t = 0; t < 3; ++t) check_rows(W, t, {0, 0, 0, 0});
  check_rows(W, 3, {1, 0, 0, 0});
  check_rows(W, 4, {1, 0, 0, 0});  // held until the next rebalance
  check_rows(W, 5, {0, 1, 0, 0});
  check_rows(W, 6, {0, 1, 0, 0});

  cfg.long_short = true;  // half of capital long the best, half short the worst
  const Matrix L = xs_momentum_weights(P, cfg);
  check_rows(L, 3, {0.5, 0, 0, -0.5});
  check_rows(L, 5, {-0.5, 0.5, 0, 0});

  cfg.long_short = false;
  cfg.top_fraction = 0.5;  // the two best, half of capital each
  const Matrix H = xs_momentum_weights(P, cfg);
  check_rows(H, 3, {0.5, 0.5, 0, 0});
  check_rows(H, 5, {0, 0.5, 0.5, 0});  // C and D tie at 0: column order

  cfg.top_fraction = 0.0;
  CHECK_THROWS(xs_momentum_weights(P, cfg));
  cfg.top_fraction = 0.5;
  CHECK_THROWS(xs_momentum_weights(from_columns({{100, 101, 102, 103, 104}}), cfg));  // one asset
}

TEST_CASE("statarb/rules: short-term reversal by hand") {
  // Row 1 ranks one-day returns A +2%, D +1%, C 0, B -1%: buy B, sell A.
  // Row 2: C +3%, B +1.0%, A -2.0%, D -2.0% (D lower): buy D, sell C.
  const Matrix P =
      from_columns({{100, 102, 100}, {100, 99, 100}, {100, 100, 103}, {100, 101, 99}});
  ReversalConfig cfg;
  cfg.formation = 1;
  cfg.top_fraction = 0.25;
  cfg.rebalance = 1;
  CHECK_EQ(cfg.warmup(), std::size_t{1});
  const Matrix W = reversal_weights(P, cfg);
  check_rows(W, 0, {0, 0, 0, 0});
  check_rows(W, 1, {-0.5, 0.5, 0, 0});
  check_rows(W, 2, {0, 0, -0.5, 0.5});
  cfg.rebalance = 2;
  const Matrix W2 = reversal_weights(P, cfg);
  check_rows(W2, 2, {-0.5, 0.5, 0, 0});  // held from row 1
  cfg.top_fraction = 0.5;  // two names per leg, a quarter of capital each
  cfg.rebalance = 1;
  const Matrix H = reversal_weights(P, cfg);
  check_rows(H, 1, {-0.25, 0.25, 0.25, -0.25});
}

TEST_CASE("statarb/rules: volatility targeting by hand") {
  // Both assets alternate +1% and -1%, so the base portfolio does too and its
  // EWMA volatility is exactly 1% a day.
  const std::size_t T = 50;
  const auto alt = [](std::size_t t) { return t % 2 ? 0.01 : -0.01; };
  const Matrix P = from_columns({path(T, alt), path(T, alt)});
  const Vector base{0.25, 0.75};
  VolTargetConfig cfg;
  cfg.halflife = 21;
  cfg.vol_target = 0.10;
  cfg.leverage_cap = 2.0;
  CHECK_EQ(cfg.warmup(), std::size_t{21});
  const Matrix W = vol_target_weights(P, base, cfg);
  const double c = 0.10 / (0.01 * std::sqrt(252.0));
  for (std::size_t t = 0; t < 21; ++t) check_rows(W, t, {0, 0});
  for (std::size_t t = 21; t < T; ++t) check_rows(W, t, {0.25 * c, 0.75 * c});
  cfg.vol_target = 0.40;
  const Matrix Wc = vol_target_weights(P, base, cfg);
  for (std::size_t t = 21; t < T; ++t) check_rows(Wc, t, {0.5, 1.5});  // capped at twice the base
  CHECK_THROWS(vol_target_weights(P, Vector{1.0}, cfg));
  cfg.halflife = 0;
  CHECK_THROWS(vol_target_weights(P, base, cfg));
}

TEST_CASE("statarb/rules: no rule uses a price after the day it trades") {
  // Every price after row t0 is changed; rows 0..t0 of every weight matrix,
  // and the backtest returns of days 1..t0, must not move.
  const std::size_t T = 320, n = 6;
  const Matrix P = random_walks(T, n, 11);
  const Vector base{0.3, 0.1, 0.2, 0.1, 0.2, 0.1};
  std::vector<std::pair<std::string, std::function<Matrix(const Matrix&)>>> rules;
  rules.emplace_back("ts_momentum", [](const Matrix& X) {
    TsMomentumConfig c;
    c.lookback = 21;
    return ts_momentum_weights(X, c);
  });
  rules.emplace_back("ma_crossover", [](const Matrix& X) {
    MaCrossoverConfig c;
    c.fast = 5;
    c.slow = 30;
    return ma_crossover_weights(X, c);
  });
  rules.emplace_back("xs_momentum", [](const Matrix& X) {
    XsMomentumConfig c;
    c.formation = 20;
    c.skip = 2;
    c.rebalance = 5;
    c.long_short = true;
    return xs_momentum_weights(X, c);
  });
  rules.emplace_back("xs_momentum_noskip", [](const Matrix& X) {
    XsMomentumConfig c;
    c.formation = 10;
    c.skip = 0;
    c.rebalance = 1;
    return xs_momentum_weights(X, c);
  });
  rules.emplace_back("reversal", [](const Matrix& X) {
    ReversalConfig c;
    c.formation = 1;
    c.rebalance = 1;
    return reversal_weights(X, c);
  });
  rules.emplace_back("vol_target", [&base](const Matrix& X) {
    VolTargetConfig c;
    c.halflife = 5;
    return vol_target_weights(X, base, c);
  });
  const Matrix R = price_returns(P);
  for (const auto& [name, rule] : rules) {
    const Matrix W = rule(P);
    const BacktestResult bt = backtest_weights(R, W, 10.0);
    for (const std::size_t t0 : {std::size_t{25}, std::size_t{140}, T - 2}) {
      Matrix Q = P;
      Rng rng(t0);
      for (std::size_t t = t0 + 1; t < T; ++t)
        for (std::size_t i = 0; i < n; ++i) Q(t, i) *= std::exp(0.08 * rng.normal());
      const Matrix V = rule(Q);
      bool same = true, later_differs = false;
      for (std::size_t t = 0; t < T; ++t)
        for (std::size_t i = 0; i < n; ++i) {
          if (t <= t0) same = same && V(t, i) == W(t, i);
          else later_differs = later_differs || V(t, i) != W(t, i);
        }
      if (!same) std::printf("  %s: a weight up to row %zu changed\n", name.c_str(), t0);
      CHECK(same);
      CHECK(later_differs || t0 == T - 2 || t0 + 1 >= T);
      const BacktestResult bq = backtest_weights(price_returns(Q), V, 10.0);
      for (std::size_t t = 0; t < t0; ++t) CHECK_EQ(bq.returns[t], bt.returns[t]);
    }
  }
}

TEST_CASE("statarb/rules: volatility targeting reaches its target on a stationary series") {
  // Independent normal returns at 2% a day (31.7% a year), scaled to 10%.
  const std::size_t T = 6000;
  Rng rng(42);
  std::vector<double> r(T, 0.0);
  for (std::size_t t = 1; t < T; ++t) r[t] = 0.0003 + 0.02 * rng.normal();
  const Matrix P = from_columns({path(T, [&](std::size_t t) { return r[t]; })});
  VolTargetConfig cfg;
  cfg.halflife = 21;
  cfg.vol_target = 0.10;
  cfg.leverage_cap = 10.0;
  const Matrix W = vol_target_weights(P, Vector{1.0}, cfg);
  const BacktestResult bt = backtest_weights(price_returns(P), W, 0.0);
  const std::vector<double> live(bt.returns.begin() + 100, bt.returns.end());
  const double vol = stats::stddev(live) * std::sqrt(252.0);
  CHECK_NEAR(vol, 0.10, 0.006);
  // The scale is target / estimated volatility, about 0.10 / 0.317 = 0.315.
  std::vector<double> scale;
  for (std::size_t t = 100; t < T; ++t) scale.push_back(W(t, 0));
  CHECK_NEAR(stats::mean(scale), 0.10 / (0.02 * std::sqrt(252.0)), 0.01);

  // Two regimes, 1% then 3% a day: unscaled volatility triples, the scaled
  // portfolio stays near its target in both once the estimate has adjusted.
  Rng rng2(43);
  std::vector<double> q(T, 0.0);
  for (std::size_t t = 1; t < T; ++t) q[t] = (t < T / 2 ? 0.01 : 0.03) * rng2.normal();
  const Matrix Q = from_columns({path(T, [&](std::size_t t) { return q[t]; })});
  const BacktestResult bq = backtest_weights(price_returns(Q), vol_target_weights(Q, Vector{1.0}, cfg), 0.0);
  const std::vector<double> calm(bq.returns.begin() + 100, bq.returns.begin() + T / 2 - 1);
  const std::vector<double> wild(bq.returns.begin() + T / 2 + 150, bq.returns.end());
  CHECK_NEAR(stats::stddev(calm) * std::sqrt(252.0), 0.10, 0.008);
  CHECK_NEAR(stats::stddev(wild) * std::sqrt(252.0), 0.10, 0.008);
}
