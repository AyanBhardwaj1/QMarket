#include <cmath>

#include "qm/core/rng.hpp"
#include "qm/lob/snapshot.hpp"
#include "qm/signals/microprice.hpp"
#include "qm/signals/order_flow.hpp"
#include "qm/signals/realized.hpp"
#include "qm/sim/market_simulator.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;

TEST_CASE("sim: book stays uncrossed, deterministic for a seed") {
  auto run = [](std::uint64_t seed, double T, bool check) {
    sim::MarketSimConfig cfg;
    cfg.seed = seed;
    sim::MarketSimulator s(cfg);
    bool ok = true;
    while (s.now() < T) {
      s.step();
      if (check) {
        const auto& b = s.book();
        if (b.has_bid() && b.has_ask() && b.best_bid() >= b.best_ask()) ok = false;
      }
    }
    return std::make_pair(ok, s.counters().trades);
  };
  const auto a = run(5, 600.0, true);
  const auto b = run(5, 600.0, false);
  const auto c = run(6, 600.0, false);
  CHECK(a.first);
  CHECK_EQ(a.second, b.second);
  CHECK(a.second != c.second);
  CHECK(a.second > 1000u);
}

TEST_CASE("sim: mid is anchored to the latent fundamental (mispricing mean-reverts)") {
  sim::MarketSimConfig cfg;
  cfg.seed = 17;
  sim::MarketSimulator s(cfg);
  stats::RunningStats mis;
  for (double t = 1; t <= 3600; t += 1) {
    s.advance_to(t);
    mis.push(s.fundamental() - s.book().mid());
  }
  CHECK(std::fabs(mis.mean()) < 1.0);
  CHECK(mis.stddev() < 4.0);  // vs ~sqrt(3600)*1.2 = 72 ticks of fundamental drift
}

TEST_CASE("signals: OFI matches hand-computed Cont-Kukanov-Stoikov increments") {
  lob::DepthSnapshot a, b;
  a.n_bids = a.n_asks = b.n_bids = b.n_asks = 1;
  a.bids[0] = {100, 10};
  a.asks[0] = {101, 8};
  // bid queue grows by 5, ask unchanged -> +5
  b = a;
  b.bids[0].qty = 15;
  CHECK_NEAR(signals::ofi_level(a, b), 5.0, 1e-12);
  // bid price improves to 101? (uncrossed: ask moves up) new bid 101 x 3, ask 102 x 4
  b.bids[0] = {101, 3};
  b.asks[0] = {102, 4};
  // bid up: +3 ; ask up: +prev ask qty 8 -> +11
  CHECK_NEAR(signals::ofi_level(a, b), 11.0, 1e-12);
  // ask queue depleted at same price by 6 -> +6 (sell pressure removed)
  b = a;
  b.asks[0].qty = 2;
  CHECK_NEAR(signals::ofi_level(a, b), 6.0, 1e-12);
}

namespace {
// Shared simulated sample path for signal tests: fixed 0.25s book samples.
struct SamplePath {
  std::vector<lob::DepthSnapshot> snaps;
};
const SamplePath& sample_path() {
  static SamplePath sp = [] {
    SamplePath p;
    sim::MarketSimConfig cfg;
    cfg.seed = 123;
    sim::MarketSimulator s(cfg);
    for (double t = 0.25; t <= 7200; t += 0.25) {
      s.advance_to(t);
      p.snaps.push_back(lob::capture(s.book(), t));
    }
    return p;
  }();
  return sp;
}
}  // namespace

TEST_CASE("signals: OFI explains contemporaneous mid changes (positive impact, R^2)") {
  const auto& sp = sample_path();
  signals::OfiAccumulator acc(1);
  std::vector<double> ofi, dm;
  for (std::size_t i = 0; i + 4 < sp.snaps.size(); i += 4) {  // 1-second buckets
    acc.reset();
    for (std::size_t j = i; j <= i + 4; ++j) acc.update(sp.snaps[j]);
    // note: first update in each bucket seeds prev with the previous bucket's last snapshot
    ofi.push_back(acc.ofi(0));
    dm.push_back(sp.snaps[i + 4].mid() - sp.snaps[i].mid());
  }
  const double rho = stats::correlation(ofi, dm);
  CHECK(rho > 0.3);  // R^2 ~ rho^2; CKS (2014) report R^2 ~ 65% on real data
}

TEST_CASE("signals: Stoikov micro-price is antisymmetric, monotone and predictive") {
  const auto& sp = sample_path();
  std::vector<signals::BookSample> samples;
  for (const auto& s : sp.snaps)
    if (s.two_sided())
      samples.push_back({s.mid(), static_cast<double>(s.bid_qty()), static_cast<double>(s.ask_qty()),
                         static_cast<int>(s.spread())});
  signals::MicropriceModel mp(10, 2);
  mp.fit(samples);
  REQUIRE(mp.fitted());
  CHECK(mp.transitions_used() > 10000u);
  // antisymmetry g(I) = -g(1-I)
  for (double I : {0.05, 0.25, 0.45}) CHECK_NEAR(mp.adjustment(I, 1), -mp.adjustment(1.0 - I, 1), 1e-9);
  // monotone increasing in imbalance and inside the spread for S = 1
  double prev = -1e9;
  bool mono = true;
  for (int b = 0; b < 10; ++b) {
    const double g = mp.adjustment((b + 0.5) / 10.0, 1);
    mono &= g >= prev - 1e-9;
    prev = g;
    CHECK(std::fabs(g) <= 0.5 + 1e-9);
  }
  CHECK(mono);
  CHECK(mp.adjustment(0.95, 1) > 0.05);
  // predictive: micro-price adjustment correlates with the next 1s mid change
  std::vector<double> adj, fut;
  for (std::size_t i = 0; i + 4 < sp.snaps.size(); ++i) {
    const auto& s = sp.snaps[i];
    if (!s.two_sided() || s.spread() > 2) continue;
    adj.push_back(mp.adjustment(s.imbalance(), static_cast<int>(s.spread())));
    fut.push_back(sp.snaps[i + 4].mid() - s.mid());
  }
  CHECK(stats::correlation(adj, fut) > 0.1);
}

TEST_CASE("signals: VPIN in [0,1], ~1 for one-sided flow, small for balanced flow") {
  signals::Vpin one(100.0, 20, 1.0), bal(100.0, 20, 1.0);
  Rng rng(9);
  for (int i = 0; i < 500; ++i) {
    one.on_bar(5.0, 37.0);                 // persistent strong up-moves -> all buys
    bal.on_bar(rng.normal() * 0.01, 37.0); // tiny symmetric moves -> ~50/50
  }
  CHECK(one.ready());
  CHECK(one.value() > 0.99);
  CHECK(bal.value() < 0.05);
  CHECK(bal.value() >= 0.0);
}

TEST_CASE("signals: TSRV is robust to microstructure noise, RV is not") {
  Rng rng(77);
  const int n = 23400;  // one-second sampling over a 6.5h day
  const double iv = 1e-4;  // integrated variance over the day
  std::vector<double> x(n + 1);
  double p = 0;
  for (int i = 0; i <= n; ++i) {
    if (i) p += std::sqrt(iv / n) * rng.normal();
    x[static_cast<std::size_t>(i)] = p + 5e-4 * rng.normal();  // iid noise, sd 5bp
  }
  const double rv = signals::realized_variance(x);
  const double ts = signals::tsrv(x, 300);
  CHECK(rv > 5.0 * iv);          // noise dominates: E[RV] ~ IV + 2 n omega^2
  CHECK_REL(ts, iv, 0.25);
  CHECK_REL(signals::noise_variance(x), 25e-8, 0.1);
  // signature plot decreases with sampling step
  const auto sig = signals::signature_plot(x, {1, 10, 100});
  CHECK(sig[0] > sig[1]);
  CHECK(sig[1] > sig[2]);
}

TEST_CASE("signals: Roll spread recovers a bid-ask bounce, BV ~ RV without jumps") {
  Rng rng(5);
  std::vector<double> prices, clean;
  double m = 100.0;
  for (int i = 0; i < 200000; ++i) {
    m += 0.001 * rng.normal();
    clean.push_back(m);
    prices.push_back(m + (rng.bernoulli(0.5) ? 0.01 : -0.01));  // spread 0.02
  }
  CHECK_REL(signals::roll_spread(prices), 0.02, 0.05);
  CHECK_REL(signals::bipower_variation(clean), signals::realized_variance(clean), 0.03);
}
