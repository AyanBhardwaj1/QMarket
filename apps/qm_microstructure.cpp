// Empirical microstructure study of the agent-based market:
//   * stylized facts (heavy tails, aggregational Gaussianity, no linear
//     predictability, spread distribution, book shape)
//   * Hawkes MLE on the market-order stream + time-rescaling KS diagnostics
//   * volatility signature plot vs the noise-robust TSRV
//   * linear price impact of order-flow imbalance (Cont-Kukanov-Stoikov)
//   * Almgren-Chriss optimal execution efficient frontier
//
// Usage: qm_microstructure [hours=4] [seed=11]

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#include "qm/core/latency.hpp"
#include "qm/lob/snapshot.hpp"
#include "qm/signals/order_flow.hpp"
#include "qm/signals/realized.hpp"
#include "qm/sim/hawkes.hpp"
#include "qm/sim/market_simulator.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/strategy/almgren_chriss.hpp"

using namespace qm;

namespace {
std::vector<double> aggregate(const std::vector<double>& r, std::size_t k) {
  std::vector<double> out;
  for (std::size_t i = 0; i + k <= r.size(); i += k) {
    double s = 0;
    for (std::size_t j = i; j < i + k; ++j) s += r[j];
    out.push_back(s);
  }
  return out;
}
std::vector<double> absval(std::vector<double> v) {
  for (auto& x : v) x = std::fabs(x);
  return v;
}
double ols_slope(const std::vector<double>& x, const std::vector<double>& y) {
  return stats::covariance(x, y) / stats::variance(x);
}
}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  const double hours = argc > 1 ? std::atof(argv[1]) : 4.0;
  const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 11;
  const double T = hours * 3600.0;
  Stopwatch sw;

  sim::MarketSimConfig cfg;
  cfg.seed = seed;
  sim::MarketSimulator sim(cfg);
  struct Tape : sim::BookObserver {
    std::vector<double> trade_px;
    std::map<OrderId, std::pair<double, Side>> aggressors;  // first fill time per taker
    void on_trade(const lob::Trade& t) override {
      trade_px.push_back(static_cast<double>(t.price));
      aggressors.emplace(t.taker_id, std::make_pair(static_cast<double>(t.ts) * 1e-9, t.taker_side));
    }
    void on_cancel(const lob::Order&, Qty) override {}
  } tape;
  sim.set_observer(&tape);

  std::vector<double> mid1s;
  std::vector<lob::DepthSnapshot> snaps;  // 100ms grid
  std::map<long, long> spread_hist;
  std::vector<double> shape_b(5, 0.0), shape_a(5, 0.0);
  double n_shape = 0;
  std::uint64_t events = 0;
  for (int k = 1; k <= static_cast<int>(T * 10); ++k) {
    const double t = k * 0.1;
    while (sim.peek_next_time() <= t) {
      sim.step();
      ++events;
    }
    sim.advance_to(t);
    const auto s = lob::capture(sim.book(), t);
    snaps.push_back(s);
    if (k % 10 == 0) {
      mid1s.push_back(s.mid());
      if (s.two_sided()) spread_hist[s.spread()]++;
      for (int l = 0; l < 5; ++l) {
        const auto ls = static_cast<std::size_t>(l);
        const Price bp = s.best_bid() - l, ap = s.best_ask() + l;
        shape_b[ls] += static_cast<double>(sim.book().depth(Side::Buy, bp));
        shape_a[ls] += static_cast<double>(sim.book().depth(Side::Sell, ap));
      }
      n_shape += 1;
    }
  }
  const double sim_secs = sw.elapsed_s();
  std::printf("Simulated %.1fh: %llu events (%.2fM events/s wall), %llu trades, volume %lld lots\n\n", hours,
              static_cast<unsigned long long>(events), static_cast<double>(events) / sim_secs / 1e6,
              static_cast<unsigned long long>(sim.counters().trades), static_cast<long long>(sim.counters().volume));

  // ------------------------------------------------------------ stylized facts
  const auto r1 = stats::diff(mid1s);
  std::printf("=== Stylized facts of mid-price returns (ticks) ===\n");
  std::printf("%8s %10s %10s %10s %10s %12s\n", "horizon", "std", "skew", "ex.kurt", "acf(1)", "acf|r|(1)");
  for (std::size_t h : {1ul, 10ul, 60ul, 300ul}) {
    const auto r = aggregate(r1, h);
    std::printf("%7zus %10.3f %10.3f %10.2f %10.3f %12.3f\n", h, stats::stddev(r), stats::skewness(r),
                stats::excess_kurtosis(r), stats::autocorrelation(r, 1), stats::autocorrelation(absval(r), 1));
  }
  std::printf("variance ratio VR(60) = Var(r_60) / (60 Var(r_1)) = %.3f  (1 = random walk)\n",
              stats::variance(aggregate(r1, 60)) / (60.0 * stats::variance(r1)));
  std::printf("spread distribution: ");
  double tot = 0;
  for (auto& [k, v] : spread_hist) tot += static_cast<double>(v);
  for (auto& [k, v] : spread_hist)
    if (static_cast<double>(v) / tot > 0.002) std::printf("%ld tick: %.1f%%  ", k, 100.0 * static_cast<double>(v) / tot);
  std::printf("\naverage book shape (lots at best+l):  bid ");
  for (double v : shape_b) std::printf("%6.1f", v / n_shape);
  std::printf("   ask ");
  for (double v : shape_a) std::printf("%6.1f", v / n_shape);
  std::printf("\n\n");

  // ------------------------------------------------------------- Hawkes MLE
  std::vector<sim::HawkesEvent> mo;
  for (const auto& [id, ts] : tape.aggressors) mo.push_back({ts.first, ts.second == Side::Buy ? 0u : 1u});
  std::sort(mo.begin(), mo.end(), [](const auto& a, const auto& b) { return a.t < b.t; });
  for (std::size_t i = 1; i < mo.size(); ++i)
    if (mo[i].t <= mo[i - 1].t) mo[i].t = mo[i - 1].t + 1e-9;  // break exact ties
  Stopwatch fit_sw;
  const auto fit = sim::fit_hawkes(mo, 2, T, 1.0);
  std::printf("=== Hawkes MLE on %zu aggressive orders (EM, %d iterations, %.0f ms) ===\n", mo.size(), fit.iterations,
              fit_sw.elapsed_s() * 1e3);
  const auto G = fit.params.branching();
  std::printf("mu = [%.3f, %.3f] /s   beta = %.3f /s   branching G = [[%.3f %.3f] [%.3f %.3f]]   rho(G) = %.3f\n",
              fit.params.mu[0], fit.params.mu[1], fit.params.beta(0, 0), G(0, 0), G(0, 1), G(1, 0), G(1, 1),
              fit.params.spectral_radius());
  const double rate = static_cast<double>(mo.size()) / T;
  auto pois = sim::HawkesParams::univariate(rate / 2, 0.0, 1.0);
  pois.mu = {rate / 2, rate / 2};
  pois.alpha = math::Matrix(2, 2, 0.0);
  pois.beta = math::Matrix(2, 2, 1.0);
  const double ll_h = fit.log_likelihood, ll_p = sim::hawkes_log_likelihood(pois, mo, T);
  std::printf("log-lik Hawkes %.1f vs Poisson %.1f  (LR = %.1f on 5 extra params)\n", ll_h, ll_p, 2 * (ll_h - ll_p));
  for (std::size_t c = 0; c < 2; ++c) {
    const auto ks_h = sim::ks_test_exp1(sim::hawkes_residuals(fit.params, mo, c));
    const auto ks_p = sim::ks_test_exp1(sim::hawkes_residuals(pois, mo, c));
    std::printf("  %s residuals KS: Hawkes D=%.4f (p=%.3f)   Poisson D=%.4f (p=%.2e)\n", c ? "sell" : "buy ",
                ks_h.statistic, ks_h.p_value, ks_p.statistic, ks_p.p_value);
  }
  std::printf("(the generator mixes Hawkes liquidity flow with state-dependent informed flow, so a\n"
              " 2-d exponential Hawkes is an approximation; the KS test quantifies the misfit)\n\n");

  // --------------------------------------------------- realised volatility
  std::vector<double> mid100;
  for (const auto& s : snaps) mid100.push_back(s.mid());
  std::printf("=== Volatility signature plot (daily-equivalent RV of the mid, ticks^2 per hour) ===\n");
  const std::vector<std::size_t> steps = {1, 10, 50, 100, 300, 600};
  const auto sig = signals::signature_plot(mid100, steps);
  for (std::size_t i = 0; i < steps.size(); ++i)
    std::printf("  sampling %6.1fs : RV/h = %8.2f\n", static_cast<double>(steps[i]) * 0.1, sig[i] / hours);
  std::printf("  TSRV (K=300)    : IV/h = %8.2f   (latent efficient price: %.2f)\n", signals::tsrv(mid100, 300) / hours,
              cfg.fundamental_vol * cfg.fundamental_vol * 3600.0);
  std::printf("  Roll effective spread from trade prices: %.3f ticks\n\n", signals::roll_spread(tape.trade_px));

  // ------------------------------------------------------------- OFI impact
  std::printf("=== Linear price impact of order-flow imbalance (Cont-Kukanov-Stoikov 2014) ===\n");
  std::printf("%8s %12s %10s %12s\n", "window", "beta(tick/lot)", "R^2(L1)", "R^2(5-level)");
  for (std::size_t w : {10ul, 100ul, 600ul}) {
    std::vector<double> o1, o5, dm;
    signals::OfiAccumulator acc(5);
    acc.update(snaps[0]);
    for (std::size_t i = 0; i + w < snaps.size(); i += w) {
      acc.reset();
      for (std::size_t j = i + 1; j <= i + w; ++j) acc.update(snaps[j]);
      o1.push_back(acc.ofi(0));
      o5.push_back(acc.integrated());
      dm.push_back(snaps[i + w].mid() - snaps[i].mid());
    }
    const double c1 = stats::correlation(o1, dm), c5 = stats::correlation(o5, dm);
    std::printf("%7.1fs %12.4f %10.3f %12.3f\n", static_cast<double>(w) * 0.1, ols_slope(o1, dm), c1 * c1, c5 * c5);
  }

  // ---------------------------------------------------------- Almgren-Chriss
  std::printf("\n=== Almgren-Chriss optimal liquidation (1M shares, 1 day, 50 slices) ===\n");
  std::printf("%10s %14s %14s %12s %10s\n", "lambda", "E[cost] ($)", "sd[cost] ($)", "kappa*T", "x(T/2)/X");
  strategy::AlmgrenChrissParams ac;
  for (double lam : {0.0, 1e-7, 5e-7, 1e-6, 5e-6, 2e-5}) {
    ac.lambda = lam;
    const auto s = strategy::almgren_chriss(ac);
    std::printf("%10.1e %14.0f %14.0f %12.3f %10.3f\n", lam, s.expected_cost, std::sqrt(s.variance), s.kappa * ac.horizon,
                s.holdings[static_cast<std::size_t>(ac.periods / 2)] / ac.shares);
  }
  ac.lambda = 1e-6;
  const auto s = strategy::almgren_chriss(ac);
  const auto [mc_m, mc_v] = strategy::simulate_shortfall(ac, s, 20000, 3);
  std::printf("Monte-Carlo check (lambda=1e-6): E=%.0f (closed form %.0f), sd=%.0f (closed form %.0f)\n", mc_m,
              s.expected_cost, std::sqrt(mc_v), std::sqrt(s.variance));
  std::printf("\nTotal wall time %.2fs\n", sw.elapsed_s());
  return 0;
}
