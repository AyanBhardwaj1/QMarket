// Market-making research workflow on the agent-based L3 simulator:
//
//   1. In-sample session: calibrate the Stoikov micro-price (Markov-chain
//      estimator) and the fill-intensity curve Lambda(delta) = A e^{-k delta}.
//   2. Out-of-sample session (different seed): event-driven, latency-aware
//      backtests of Naive / Avellaneda-Stoikov / GLFT market makers with
//      several fair-value models. Reports PnL, drawdown, spread capture and
//      the adverse-selection (markout) curve.
//   3. Robustness across independent out-of-sample sessions, including the
//      Sharpe ratio of session PnL and its Probabilistic Sharpe Ratio.
//   4. Latency sensitivity of the best strategy.
//
// Usage: qm_market_making [hours=1] [seed=2024]

#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "qm/backtest/backtester.hpp"
#include "qm/core/latency.hpp"
#include "qm/signals/alpha.hpp"
#include "qm/signals/microprice.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/performance.hpp"
#include "qm/strategy/makers.hpp"

using namespace qm;

namespace {

struct Calibration {
  std::shared_ptr<signals::MicropriceModel> micro;
  std::shared_ptr<signals::LinearAlpha> alpha;
  strategy::FillIntensityEstimator::Fit fill;
};

// In-sample session: sample the book every 250ms, track aggressor depth and the
// alpha features, then fit the micro-price chain, Lambda(delta) and the alpha.
Calibration calibrate(std::uint64_t seed, double hours, double horizon) {
  sim::MarketSimConfig cfg;
  cfg.seed = seed;
  sim::MarketSimulator sim(cfg);
  struct TapeObs : sim::BookObserver {
    std::vector<lob::Trade> trades;
    void on_trade(const lob::Trade& t) override { trades.push_back(t); }
    void on_cancel(const lob::Order&, Qty) override {}
  } tape;
  sim.set_observer(&tape);
  strategy::FillIntensityEstimator est;
  signals::AlphaFeatures af;
  std::vector<signals::BookSample> samples;
  std::vector<lob::DepthSnapshot> snaps;
  std::vector<signals::AlphaFeatures::Vec> feats;
  const double T = hours * 3600.0, dt = 0.25;
  for (double t = dt; t <= T; t += dt) {
    while (sim.peek_next_time() <= t) {
      const double m = sim.book().mid();
      tape.trades.clear();
      sim.step();
      if (tape.trades.empty()) continue;
      double d = 0;
      for (const auto& tr : tape.trades) {
        d = std::max(d, tr.taker_side == Side::Buy ? static_cast<double>(tr.price) - m
                                                   : m - static_cast<double>(tr.price));
        af.on_trade(tr.taker_side, tr.qty, sim.now());
      }
      est.on_market_order(d);
    }
    sim.advance_to(t);
    const auto snap = lob::capture(sim.book(), t);
    af.on_book(snap);
    snaps.push_back(snap);
    feats.push_back(af.features(nullptr));  // f0 filled once the micro-price is fitted
    if (snap.two_sided())
      samples.push_back({snap.mid(), static_cast<double>(snap.bid_qty()), static_cast<double>(snap.ask_qty()),
                         static_cast<int>(snap.spread())});
  }
  est.add_time(T);
  Calibration c;
  c.fill = est.fit();
  c.micro = std::make_shared<signals::MicropriceModel>(10, 2);
  c.micro->fit(samples);
  // supervised alpha: features at t -> mid(t + horizon) - mid(t)
  const auto lag = static_cast<std::size_t>(horizon / dt);
  std::vector<signals::AlphaFeatures::Vec> X;
  std::vector<double> y;
  for (std::size_t i = 0; i + lag < snaps.size(); ++i) {
    if (!snaps[i].two_sided() || !snaps[i + lag].two_sided()) continue;
    auto f = feats[i];
    f[0] = c.micro->adjustment(snaps[i].imbalance(), static_cast<int>(snaps[i].spread()));
    X.push_back(f);
    y.push_back(snaps[i + lag].mid() - snaps[i].mid());
  }
  c.alpha = std::make_shared<signals::LinearAlpha>(c.micro, horizon);
  c.alpha->fit(X, y);
  return c;
}

backtest::BacktestResult run(backtest::Strategy& s, std::uint64_t seed, double hours, double latency) {
  sim::MarketSimConfig cfg;
  cfg.seed = seed;
  sim::MarketSimulator sim(cfg);
  backtest::BacktestConfig bc;
  bc.warmup = 60;
  bc.duration = hours * 3600.0;
  bc.order_latency = latency;
  bc.feed_latency = 0.6 * latency;
  backtest::Backtester bt(sim, bc);
  return bt.run(s);
}

void print_header() {
  std::printf("%-28s %10s %8s %6s %7s %6s | %6s %6s %6s %6s | %5s %5s\n", "strategy", "PnL($)", "MaxDD",
              "fills", "volume", "edge", "mk.1s", "mk1s", "mk5s", "mk30s", "|inv|", "O/T");
  std::printf("%s\n", std::string(122, '-').c_str());
}

void print_row(const backtest::BacktestResult& r) {
  std::printf("%-28s %10.0f %8.0f %6zu %7lld %6.3f | %6.3f %6.3f %6.3f %6.3f | %5.1f %5.2f\n",
              r.strategy.c_str(), r.final_pnl, r.max_drawdown, r.n_fills,
              static_cast<long long>(r.volume), r.spread_capture, r.markouts[0], r.markouts[1], r.markouts[2],
              r.markouts[3], r.mean_abs_inventory, r.order_to_trade);
}

}  // namespace

int main(int argc, char** argv) {
  const double hours = argc > 1 ? std::atof(argv[1]) : 1.0;
  const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 2024;
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  Stopwatch sw;

  std::printf("=== 1. In-sample calibration (seed %llu, %.1fh) ===\n", static_cast<unsigned long long>(seed), 2 * hours);
  const Calibration cal = calibrate(seed, 2 * hours, 5.0);
  const auto& ff = cal.fill;
  const auto& micro = cal.micro;
  std::printf("fill intensity  Lambda(d) = %.3f * exp(-%.3f d)   (R^2 = %.4f)\n", ff.A, ff.k, ff.r2);
  std::printf("micro-price     %zu transitions, %d series terms; g*(I, S=1) in ticks:\n  I:  ",
              micro->transitions_used(), micro->series_terms());
  for (int b = 0; b < 10; ++b) std::printf("%7.2f", (b + 0.5) / 10.0);
  std::printf("\n  g*: ");
  for (int b = 0; b < 10; ++b) std::printf("%7.3f", micro->adjustment((b + 0.5) / 10.0, 1));
  std::printf("\n  g1: ");
  for (int b = 0; b < 10; ++b) std::printf("%7.3f", micro->first_order((b + 0.5) / 10.0, 1));
  const auto& cb = cal.alpha->coefficients();
  std::printf("\nlinear alpha    E[dmid(5s)] = %.3f + %.3f*g* + %.3f*flow + %.3f*depth_imb   (in-sample R^2 = %.3f)\n\n",
              cb[0], cb[1], cb[2], cb[3], cal.alpha->r2());

  const std::uint64_t oos = seed + 1;
  std::printf("=== 2. Out-of-sample backtests (seed %llu, %.1fh, 250us order latency) ===\n",
              static_cast<unsigned long long>(oos), hours);
  std::printf("edge = avg ticks earned vs pre-fill mid per lot; mk.h = markout (ticks/lot) at horizon h\n");
  print_header();

  constexpr Qty kSize = 5, kMaxInv = 60;
  strategy::NaiveMaker naive(kSize, kMaxInv);
  print_row(run(naive, oos, hours, 250e-6));

  strategy::ASParams ap;
  ap.gamma = 0.05;
  ap.k = ff.ok ? ff.k : 1.0;
  ap.tau = 30.0;
  ap.size = kSize;
  ap.max_inventory = kMaxInv;
  strategy::AvellanedaStoikovMaker as(ap);
  print_row(run(as, oos, hours, 250e-6));

  auto glft_params = [&](strategy::FairValue fv) {
    strategy::GlftParams gp;
    gp.gamma = 0.1;
    gp.A = ff.ok ? ff.A : 1.0;
    gp.k = ff.ok ? ff.k : 1.0;
    gp.size = kSize;
    gp.max_inventory = kMaxInv;
    gp.fair = fv;
    gp.micro = micro;
    gp.alpha = cal.alpha;
    return gp;
  };
  strategy::GlftMaker g_mid(glft_params(strategy::FairValue::Mid));
  print_row(run(g_mid, oos, hours, 250e-6));
  strategy::GlftMaker g_wm(glft_params(strategy::FairValue::WeightedMid));
  print_row(run(g_wm, oos, hours, 250e-6));
  strategy::GlftMaker g_mp(glft_params(strategy::FairValue::Microprice));
  print_row(run(g_mp, oos, hours, 250e-6));
  strategy::GlftMaker g_al(glft_params(strategy::FairValue::Alpha));
  print_row(run(g_al, oos, hours, 250e-6));
  std::printf("GLFT online calibration: A = %.3f /s, k = %.3f /tick, sigma = %.3f ticks/sqrt(s)\n\n", g_al.A(),
              g_al.k(), g_al.volatility().sigma());

  // ---------------------------------------------------------------------
  // Single paths are noisy (PnL is path-dependent once the strategy trades),
  // so robustness is assessed across independent seeds: mean +/- std. error.
  constexpr int kSeeds = 8;
  auto mean_se = [](const std::vector<double>& v) {
    double m = 0, s2 = 0;
    for (double x : v) m += x;
    m /= static_cast<double>(v.size());
    for (double x : v) s2 += (x - m) * (x - m);
    return std::make_pair(m, std::sqrt(s2 / static_cast<double>(v.size() - 1) / static_cast<double>(v.size())));
  };
  // Sharpe is measured on the PnL of independent sessions: SR = mean / sd of
  // session PnL, i.e. a Sharpe ratio per session. It is deliberately not
  // annualised: multiplying by sqrt(sessions per year) assumes every trading
  // hour is an independent draw from one stationary market, which holds in
  // this simulator (no regime shifts, no competing liquidity providers) but
  // not in a real one, so the annual figure would mostly measure the model.
  // PSR (Bailey & Lopez de Prado 2012) is P[true per-session SR > 0] given
  // only kSeeds sessions and their skewness and kurtosis.
  const double sessions_per_year = 252.0 * 6.5 / hours;
  auto sharpe_cols = [&](const std::vector<double>& pnl) {
    const double sd = stats::stddev(pnl);
    const double sr = sd > 0 ? stats::mean(pnl) / sd : 0.0;
    const double psr = stats::probabilistic_sharpe(pnl, 0.0);
    char buf[48];
    if (std::isfinite(psr))
      std::snprintf(buf, sizeof buf, "%7.2f %6.3f", sr, psr);
    else
      std::snprintf(buf, sizeof buf, "%7.2f %6s", sr, "n/a");
    return std::string(buf);
  };
  std::printf("=== 3. Robustness: %d independent out-of-sample sessions of %.1fh ===\n", kSeeds, hours);
  std::printf("%-28s %19s %7s %6s %16s %14s %9s\n", "strategy", "PnL/h ($) +- se", "SR/sess", "PSR",
              "mk30s +- se", "edge +- se", "win rate");
  auto robust = [&](const std::string& label, auto make) {
    std::vector<double> pnl, mk, edge;
    int wins = 0;
    for (int k = 0; k < kSeeds; ++k) {
      auto strat = make();
      const auto r = run(*strat, oos + 100 + static_cast<std::uint64_t>(k), hours, 250e-6);
      pnl.push_back(r.pnl_per_hour);
      mk.push_back(r.markouts[3]);
      edge.push_back(r.spread_capture);
      wins += r.final_pnl > 0;
    }
    const auto [pm, ps] = mean_se(pnl);
    const auto [mm, ms] = mean_se(mk);
    const auto [em, es] = mean_se(edge);
    std::printf("%-28s %9.0f +- %-6.0f %s %7.3f +- %-6.3f %6.3f +- %-5.3f %6d/%d\n", label.c_str(), pm, ps,
                sharpe_cols(pnl).c_str(), mm, ms, em, es, wins, kSeeds);
  };
  robust("Naive (join touch)", [&] { return std::make_unique<strategy::NaiveMaker>(kSize, kMaxInv); });
  robust("Avellaneda-Stoikov", [&] { return std::make_unique<strategy::AvellanedaStoikovMaker>(ap); });
  robust("GLFT (mid)", [&] { return std::make_unique<strategy::GlftMaker>(glft_params(strategy::FairValue::Mid)); });
  robust("GLFT (Stoikov micro-price)",
         [&] { return std::make_unique<strategy::GlftMaker>(glft_params(strategy::FairValue::Microprice)); });
  robust("GLFT (linear alpha)",
         [&] { return std::make_unique<strategy::GlftMaker>(glft_params(strategy::FairValue::Alpha)); });
  std::printf("SR/sess = mean / sd of session PnL (not annualised); PSR = P[true SR > 0] given %d sessions.\n"
              "Annualising would multiply SR/sess by sqrt(%.0f) = %.1f, assuming independent hours of one stationary\n"
              "market; that holds in the simulator but not in a real market, so no annual Sharpe is reported.\n",
              kSeeds, sessions_per_year, std::sqrt(sessions_per_year));

  std::printf("\n=== 4. Latency sensitivity: GLFT (linear alpha), %d sessions each ===\n", kSeeds);
  std::printf("%12s %19s %7s %6s %16s %8s\n", "latency", "PnL/h ($) +- se", "SR/sess", "PSR", "mk30s +- se",
              "fills");
  for (double lat : {10e-6, 100e-6, 1e-3, 10e-3, 50e-3, 200e-3}) {
    std::vector<double> pnl, mk;
    double fills = 0;
    for (int k = 0; k < kSeeds; ++k) {
      strategy::GlftMaker g(glft_params(strategy::FairValue::Alpha));
      const auto r = run(g, oos + 100 + static_cast<std::uint64_t>(k), hours, lat);
      pnl.push_back(r.pnl_per_hour);
      mk.push_back(r.markouts[3]);
      fills += static_cast<double>(r.n_fills) / kSeeds;
    }
    const auto [pm, ps] = mean_se(pnl);
    const auto [mm, ms] = mean_se(mk);
    std::printf("%10.0fus %9.0f +- %-6.0f %s %7.3f +- %-6.3f %8.0f\n", lat * 1e6, pm, ps, sharpe_cols(pnl).c_str(),
                mm, ms, fills);
  }
  std::printf("\nTotal wall time %.2fs\n", sw.elapsed_s());
  return 0;
}
