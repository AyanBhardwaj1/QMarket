// qm_statarb: statistical-arbitrage research lab.
//
//   1. Cointegration diagnostics on a synthetic pair with a drifting hedge ratio
//   2. Kalman pairs trading: latent AR(1) spread vs static calibration vs
//      innovation trading, with PSR / DSR / bootstrap inference
//   3. Avellaneda-Lee PCA residual mean reversion on a factor universe
//
// Usage: qm_statarb [seed]

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/mean_reversion.hpp"
#include "qm/stats/performance.hpp"
#include "qm/stats/unit_root.hpp"
#include "qm/statarb/strategies.hpp"
#include "qm/statarb/synthetic.hpp"

using namespace qm;
using math::Vector;

namespace {
void rule(char c = '-', int n = 96) {
  for (int i = 0; i < n; ++i) std::putchar(c);
  std::putchar('\n');
}
void title(const char* s) {
  std::putchar('\n');
  rule('=');
  std::printf(" %s\n", s);
  rule('=');
}
const char* yesno(bool b) { return b ? "REJECT" : "accept"; }

struct Row {
  std::string name;
  stats::PerformanceSummary s;
  std::size_t trades;
  double dsr;
  stats::BootstrapCI ci;
};

void perf_header() {
  std::printf("%-26s %7s %7s %7s %7s %7s %6s %6s %6s %16s\n", "strategy", "Sharpe", "Sortino", "CAGR%", "Vol%", "MDD%",
              "trades", "PSR", "DSR", "Sharpe 95% CI");
  rule();
}
void perf_row(const Row& r) {
  std::printf("%-26s %7.2f %7.2f %7.2f %7.2f %7.2f %6zu %6.3f %6.3f   [%5.2f, %5.2f]\n", r.name.c_str(), r.s.sharpe,
              r.s.sortino, 100 * r.s.cagr, 100 * r.s.ann_vol, 100 * r.s.max_drawdown, r.trades, r.s.psr, r.dsr,
              r.ci.lower, r.ci.upper);
}
Row make_row(const std::string& name, const Vector& rets, std::size_t trades, std::size_t n_trials) {
  Row r{name, stats::summarize(rets), trades, stats::deflated_sharpe(rets, n_trials), {}};
  r.ci = stats::stationary_bootstrap_ci(
      rets, [](const Vector& x) { return stats::sharpe_ratio(x); }, 400, 20.0, 0.95, 99);
  return r;
}
}  // namespace

int main(int argc, char** argv) {
  const std::uint64_t seed = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2718;
  const auto t0 = std::chrono::steady_clock::now();

  // -------------------------------------------------------------------------
  title("1. Cointegration diagnostics (synthetic pair, hedge ratio drifting as a random walk)");
  Rng rng(seed);
  statarb::PairSpec spec;
  spec.beta_vol = 0.002;
  const statarb::PairSeries pair = statarb::simulate_cointegrated_pair(2520, rng, spec);
  Vector walk(2520);
  {
    double v = 60.0;
    for (auto& w : walk) w = (v *= std::exp(0.012 * rng.normal()));
  }
  std::printf("%-34s %10s %9s %5s %10s %10s  %s\n", "test", "stat", "p-value", "lags", "cv 5%", "cv 1%", "H0 @5%");
  rule();
  auto adf_row = [](const char* name, const stats::ADFResult& r) {
    std::printf("%-34s %10.4f %9.4f %5d %10.4f %10.4f  %s\n", name, r.stat, r.pvalue, r.lags, r.crit.cv5, r.crit.cv1,
                yesno(r.reject()));
  };
  adf_row("ADF  x (c, AIC)", stats::adf_test(pair.x));
  adf_row("ADF  y (c, AIC)", stats::adf_test(pair.y));
  adf_row("ADF  true spread (c, AIC)", stats::adf_test(pair.spread));
  const auto first = [](const Vector& v, std::size_t n) { return Vector(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n)); };
  for (std::size_t n : {500, 2520}) {
    const stats::EngleGrangerResult eg = stats::engle_granger(first(pair.y, n), {first(pair.x, n)});
    std::printf("%-34s %10.4f %9.4f %5d %10.4f %10.4f  %s   beta=%.3f\n",
                (std::string("Engle-Granger y~x, first ") + std::to_string(n) + "d").c_str(), eg.stat, eg.pvalue,
                eg.lags, eg.crit.cv5, eg.crit.cv1, yesno(eg.reject()), eg.coint_vector[1]);
  }
  const stats::EngleGrangerResult egs = stats::engle_granger(pair.y, {walk});
  std::printf("%-34s %10.4f %9.4f %5d %10.4f %10.4f  %s\n", "Engle-Granger y~independent walk", egs.stat, egs.pvalue,
              egs.lags, egs.crit.cv5, egs.crit.cv1, yesno(egs.reject()));
  const stats::JohansenResult jo = stats::johansen({first(pair.y, 500), first(pair.x, 500), first(walk, 500)}, 1);
  std::printf("\nJohansen (y, x, walk; first 500d, k_ar_diff=1): eigenvalues %.4f %.4f %.4f\n", jo.eigenvalues[0],
              jo.eigenvalues[1], jo.eigenvalues[2]);
  std::printf("  %-10s %10s %9s %10s %9s\n", "H0 rank<=", "trace", "cv95", "max-eig", "cv95");
  for (std::size_t r = 0; r < 3; ++r)
    std::printf("  %-10zu %10.3f %9.3f %10.3f %9.3f\n", r, jo.trace_stat[r], jo.trace_crit[r].cv5, jo.max_stat[r],
                jo.max_crit[r].cv5);
  std::printf("  => selected cointegration rank (trace, 5%%): %d\n", jo.rank_trace());
  const stats::OUParams ou = stats::fit_ou(pair.spread);
  const stats::VarianceRatioResult vr = stats::variance_ratio(pair.spread, 10);
  std::printf("\nTrue spread: OU theta=%.4f/day, half-life=%.2f days (true %.2f), VR(10)=%.3f (z*=%.2f), DFA alpha=%.3f\n",
              ou.theta, ou.half_life, std::log(2.0) / -std::log(1.0 - spec.spread_kappa), vr.vr, vr.z_robust,
              stats::dfa_exponent(stats::diff(pair.spread)));

  // -------------------------------------------------------------------------
  title("2. Kalman pairs trading (2 bps costs, trading starts after a 500-day calibration window)");
  statarb::PairsConfig base;
  struct Variant {
    const char* name;
    statarb::PairsConfig cfg;
  };
  std::vector<Variant> variants;
  variants.push_back({"latent spread, walk-fwd", base});
  {
    statarb::PairsConfig c = base;
    c.recalibrate_every = 0;
    variants.push_back({"latent spread, static", c});
  }
  {
    statarb::PairsConfig c = base;
    c.signal = statarb::PairsSignal::Innovation;
    variants.push_back({"innovations (MLE noise)", c});
  }
  {
    statarb::PairsConfig c = base;
    c.signal = statarb::PairsSignal::Innovation;
    c.beta_noise = 4e-6;
    c.obs_var = 0.8;
    variants.push_back({"innovations (hand-tuned)", c});
  }
  perf_header();
  statarb::PairsResult best;
  for (std::size_t i = 0; i < variants.size(); ++i) {
    const statarb::PairsResult res = statarb::run_kalman_pairs(pair.y, pair.x, variants[i].cfg);
    const Vector live(res.backtest.returns.begin() + 500, res.backtest.returns.end());
    perf_row(make_row(variants[i].name, live, res.n_trades, variants.size()));
    if (i == 0) best = res;
  }
  double err = 0.0;
  for (std::size_t t = 500; t < pair.x.size(); ++t) err += std::fabs(best.beta[t] - pair.beta[t]);
  std::printf("\nWalk-forward model: %zu recalibrations, latest phi=%.4f (true %.2f), spread sd=%.3f, half-life=%.1fd,\n",
              best.n_recalibrations, best.spread_model.phi, 1.0 - spec.spread_kappa, best.spread_model.spread_sd(),
              best.spread_model.half_life());
  std::printf("                    q_beta=%.2e (true %.2e), mean |beta_hat - beta| = %.4f\n", best.spread_model.q_beta,
              spec.beta_vol * spec.beta_vol, err / static_cast<double>(pair.x.size() - 500));
  std::printf("Insight: one-step-ahead MLE of a random-walk-coefficient model absorbs a persistent spread into\n"
              "         the coefficients (great forecasts, no residual to trade); modelling the spread as its own\n"
              "         AR(1) state separates reversion from hedge-ratio drift through the dynamics.\n");

  // -------------------------------------------------------------------------
  title("3. Avellaneda-Lee (2010) PCA residual reversion: 60 names, 3 factors, 1500 days");
  statarb::UniverseSpec us;
  us.n_assets = 60;
  us.n_factors = 3;
  us.idio_vol = 0.15;   // OU residual diffusion (annualised)
  us.noise_vol = 0.012; // non-reverting idiosyncratic noise (daily) => realistic signal-to-noise
  std::printf("Universe: market vol %.1f%%/day, residual OU kappa in [%.0f, %.0f]/yr, OU vol %.0f%%/yr, noise %.1f%%/day\n\n",
              100 * us.market_vol, us.idio_kappa_min, us.idio_kappa_max, 100 * us.idio_vol, 100 * us.noise_vol);
  const statarb::Universe uni = statarb::simulate_factor_universe(1500, rng, us);
  perf_header();
  const double opens[] = {1.0, 1.25, 1.5};
  for (double so : opens) {
    for (double bps : {0.0, 5.0}) {
      statarb::AvellanedaLeeConfig cfg;
      cfg.n_factors = 3;
      cfg.s_open = so;
      cfg.cost_bps = bps;
      const statarb::AvellanedaLeeResult res = statarb::run_avellaneda_lee(uni.returns, cfg);
      const Vector live(res.backtest.returns.begin() + 252, res.backtest.returns.end());
      char name[64];
      std::snprintf(name, sizeof name, "s_open=%.2f, %2.0f bps", so, bps);
      perf_row(make_row(name, live, res.n_trades, 6));
      if (so == 1.25 && bps == 5.0)
        std::printf("    -> avg open positions %.1f, PCA variance explained %.1f%%, median residual half-life %.1fd,"
                    " turnover %.2f/day\n",
                    res.avg_active, 100 * res.avg_explained_var, res.median_half_life, res.backtest.avg_turnover);
    }
  }
  std::printf("DSR deflates each Sharpe for the 6 configurations tried (Bailey & Lopez de Prado 2014).\n");

  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("\nCompleted in %.2fs (seed %llu)\n", secs, static_cast<unsigned long long>(seed));
  return 0;
}
