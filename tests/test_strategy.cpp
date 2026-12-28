#include <cmath>

#include "qm/backtest/backtester.hpp"
#include "qm/core/rng.hpp"
#include "qm/strategy/almgren_chriss.hpp"
#include "qm/strategy/makers.hpp"
#include "qm/strategy/market_making.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::strategy;

TEST_CASE("mm/avellaneda-stoikov: symmetric at zero inventory, skews with inventory") {
  const auto a = avellaneda_stoikov(100.0, 0.0, 2.0, 0.1, 1.5, 10.0);
  CHECK_NEAR(a.reservation, 100.0, 1e-12);
  CHECK_NEAR(a.ask - 100.0, 100.0 - a.bid, 1e-12);
  CHECK_NEAR(2 * a.half_spread, 0.1 * 4.0 * 10.0 + 2.0 / 0.1 * std::log(1 + 0.1 / 1.5), 1e-12);
  const auto l = avellaneda_stoikov(100.0, 3.0, 2.0, 0.1, 1.5, 10.0);
  CHECK(l.reservation < 100.0);  // long -> shade quotes down to sell
  CHECK_NEAR(l.reservation, 100.0 - 3.0 * 0.1 * 4.0 * 10.0, 1e-12);
}

TEST_CASE("mm/glft: closed form coefficients and inventory skew") {
  const double s = 1.5, g = 0.05, A = 1.2, k = 0.8;
  const auto c = glft_coefficients(s, g, A, k);
  CHECK_NEAR(c.c1, std::log(1 + g / k) / g, 1e-12);
  CHECK_NEAR(c.c2, std::sqrt(s * s * g / (2 * A * k) * std::pow(1 + g / k, 1 + k / g)), 1e-12);
  const auto [b0, a0] = glft_offsets(0.0, c);
  CHECK_NEAR(b0, a0, 1e-12);
  const auto [b1, a1] = glft_offsets(2.0, c);
  CHECK(b1 > b0);  // long: bid further away
  CHECK(a1 < a0);  //       ask tighter
  CHECK_NEAR(b1 - a1, 2.0 * 2.0 * c.c2, 1e-12);
  // small gamma limit: c1 -> 1/k
  CHECK_NEAR(glft_coefficients(s, 1e-8, A, k).c1, 1.0 / k, 1e-6);
}

TEST_CASE("mm/intensity estimator recovers A exp(-k delta)") {
  // Market orders arrive at rate A; depth reached ~ Exp(k) -> Lambda(delta) = A e^{-k delta}.
  Rng rng(4);
  const double A = 2.0, k = 0.9, T = 20000.0;
  FillIntensityEstimator est;
  double t = 0;
  while ((t += rng.exponential(A)) < T) est.on_market_order(rng.exponential(k));
  est.add_time(T);
  const auto f = est.fit();
  REQUIRE(f.ok);
  CHECK_REL(f.k, k, 0.05);
  CHECK_REL(f.A, A, 0.06);
  CHECK(f.r2 > 0.99);
}

TEST_CASE("exec/almgren-chriss: TWAP limit, closed forms match Monte Carlo, frontier") {
  AlmgrenChrissParams p;
  p.lambda = 0.0;
  const auto twap = almgren_chriss(p);
  for (std::size_t j = 0; j < twap.holdings.size(); ++j)
    CHECK_REL(twap.holdings[j], p.shares * (1.0 - static_cast<double>(j) / p.periods), 1e-12);
  p.lambda = 2e-6;
  const auto s = almgren_chriss(p);
  bool decreasing = true;
  for (std::size_t j = 1; j < s.holdings.size(); ++j) decreasing &= s.holdings[j] < s.holdings[j - 1];
  CHECK(decreasing);
  CHECK_NEAR(s.holdings.back(), 0.0, 1e-6);
  CHECK(s.holdings[p.periods / 2] < twap.holdings[p.periods / 2]);  // risk-averse front-loads
  const auto [mc_mean, mc_var] = simulate_shortfall(p, s, 40000, 11);
  CHECK_REL(mc_mean, s.expected_cost, 0.02);
  CHECK_REL(mc_var, s.variance, 0.03);
  const auto fr = almgren_chriss_frontier(p, {1e-8, 1e-7, 1e-6, 1e-5});
  for (std::size_t i = 1; i < fr.size(); ++i) {
    CHECK(fr[i].first < fr[i - 1].first);    // variance falls with risk aversion
    CHECK(fr[i].second > fr[i - 1].second);  // expected cost rises
  }
}

namespace {
backtest::BacktestResult run_bt(backtest::Strategy& s, std::uint64_t seed, double dur, double latency = 250e-6) {
  sim::MarketSimConfig cfg;
  cfg.seed = seed;
  sim::MarketSimulator sim(cfg);
  backtest::BacktestConfig bc;
  bc.warmup = 30;
  bc.duration = dur;
  bc.order_latency = latency;
  backtest::Backtester bt(sim, bc);
  return bt.run(s);
}
}  // namespace

TEST_CASE("backtest: accounting identity, limits, determinism") {
  NaiveMaker a(5, 40), b(5, 40);
  const auto r1 = run_bt(a, 42, 900);
  const auto r2 = run_bt(b, 42, 900);
  REQUIRE(r1.n_fills > 50u);
  CHECK_EQ(r1.n_fills, r2.n_fills);
  CHECK_NEAR(r1.final_pnl, r2.final_pnl, 1e-9);
  CHECK_EQ(r1.n_taker, 0u);  // post-only quoting never takes
  // inventory limit: position can overshoot by at most one quote size per side in flight
  CHECK(r1.max_abs_inventory <= 40 + 2 * 5);
  // PnL decomposes: sum of fill cash flows + inventory marked at the final mid
  double cash = 0;
  Qty pos = 0;
  for (const auto& f : r1.fills) {
    cash -= side_sign(f.side) * static_cast<double>(f.price) * static_cast<double>(f.qty);
    cash += 0.20 * static_cast<double>(f.qty);  // maker rebate
    pos += side_sign(f.side) * f.qty;
  }
  CHECK_EQ(static_cast<double>(pos), r1.inventory.back());
  const double pnl = (cash + static_cast<double>(pos) * r1.mid.back() / 0.01) * 0.01 * 100.0;
  CHECK_NEAR(pnl, r1.final_pnl, 1e-6);
  // a joiner earns about half a spread vs the pre-fill mid but is adversely selected
  CHECK(r1.spread_capture > 0.3);
  CHECK(r1.markouts.back() < r1.spread_capture);
}

TEST_CASE("backtest: GLFT calibrates (A,k) online and controls inventory") {
  GlftParams gp;
  gp.gamma = 0.1;
  GlftMaker g(gp);
  const auto r = run_bt(g, 7, 1800);
  CHECK(r.n_fills > 20u);
  CHECK(g.k() > 0.1);
  CHECK(g.k() < 10.0);
  CHECK(g.A() > 0.01);
  CHECK(r.mean_abs_inventory < 40.0);
  CHECK(r.max_abs_inventory <= gp.max_inventory + 2 * gp.size);
}
