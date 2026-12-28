// bench_risk: wall-clock micro-benchmarks for the stats / stat-arb / risk stack.
// Usage: bench_risk [scale]   (scale multiplies repetition counts, default 1)

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "qm/core/rng.hpp"
#include "qm/risk/covariance.hpp"
#include "qm/risk/portfolio.hpp"
#include "qm/risk/var.hpp"
#include "qm/stats/garch.hpp"
#include "qm/stats/kalman.hpp"
#include "qm/stats/unit_root.hpp"
#include "qm/statarb/strategies.hpp"
#include "qm/statarb/synthetic.hpp"

using namespace qm;
using math::Matrix;
using math::Vector;

namespace {
volatile double g_sink = 0.0;  // defeats dead-code elimination

void bench(const std::string& name, int reps, const std::function<double()>& fn, double items_per_rep = 1.0,
           const char* unit = "op") {
  g_sink = g_sink + fn();  // warm-up
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < reps; ++i) g_sink = g_sink + fn();
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const double per = s / reps;
  std::printf("%-50s %10.3f ms/call %14.0f %s/s\n", name.c_str(), 1e3 * per, items_per_rep / per, unit);
}

Matrix panel(std::size_t T, std::size_t N, Rng& rng) {
  Matrix R(T, N);
  for (std::size_t t = 0; t < T; ++t) {
    const double m = rng.normal();
    for (std::size_t i = 0; i < N; ++i) R(t, i) = 0.01 * (0.5 * m + rng.normal());
  }
  return R;
}

Vector head(const Vector& v, std::size_t n) { return Vector(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n)); }
}  // namespace

int main(int argc, char** argv) {
  const int scale = argc > 1 ? std::max(1, std::atoi(argv[1])) : 1;
  Rng rng(1);
  std::printf("%-50s %18s %20s\n", "benchmark", "latency", "throughput");
  std::printf("----------------------------------------------------------------------------------------------\n");

  for (std::size_t N : {50, 200}) {
    const Matrix X = panel(500, N, rng);
    const std::string tag = "(T=500, N=" + std::to_string(N) + ")";
    bench("Ledoit-Wolf identity " + tag, 20 * scale, [&] { return risk::ledoit_wolf_identity(X).intensity; });
    bench("Ledoit-Wolf constant-correlation " + tag, 3 * scale,
          [&] { return risk::ledoit_wolf_constant_correlation(X).intensity; });
    const Matrix S = risk::ledoit_wolf_identity(X).cov;
    bench("Hierarchical risk parity (N=" + std::to_string(N) + ")", 10 * scale,
          [&] { return risk::hierarchical_risk_parity(S).weights[0]; });
    bench("ERC coordinate descent (N=" + std::to_string(N) + ")", 10 * scale, [&] { return risk::risk_parity(S)[0]; });
    bench("Marchenko-Pastur denoise " + tag, 3 * scale, [&] { return risk::marchenko_pastur_denoise(X).lambda_plus; });
  }

  stats::GarchParams gp;
  gp.omega = 2e-6;
  gp.alpha = 0.08;
  gp.beta = 0.9;
  const Vector r = stats::garch_simulate(gp, 2500, rng);
  bench("GARCH(1,1) MLE incl. Hessian SEs (n=2500)", 3 * scale, [&] { return stats::fit_garch(r).loglik; });
  bench("GJR-GARCH(1,1) MLE incl. Hessian SEs (n=2500)", 3 * scale, [&] { return stats::fit_garch(r, true).loglik; });
  bench("GARCH filter + log-likelihood (n=2500)", 200 * scale, [&] { return stats::garch_loglik(r, gp); }, 2500.0, "obs");
  bench("ADF test with AIC lag search (n=2500)", 20 * scale, [&] { return stats::adf_test(r).stat; });

  statarb::PairSpec ps;
  ps.beta_vol = 0.002;
  const statarb::PairSeries pair = statarb::simulate_cointegrated_pair(5000, rng, ps);
  bench("Kalman hedge ratio, generic KF (5000 steps)", 20 * scale,
        [&] { return stats::dynamic_hedge_ratio(pair.y, pair.x, 1e-5, 0.5).back().beta; }, 5000.0, "steps");
  const stats::SpreadModelParams sp = stats::fit_spread_model(head(pair.y, 750), head(pair.x, 750));
  bench("Latent-spread KF log-lik, fixed-size (5000 steps)", 200 * scale,
        [&] { return stats::spread_model_loglik(sp, pair.y, pair.x); }, 5000.0, "steps");
  bench("Latent-spread MLE calibration (750 obs)", 3 * scale,
        [&] { return stats::fit_spread_model(head(pair.y, 750), head(pair.x, 750)).loglik; });
  bench("Kalman pairs walk-forward backtest (2520 days)", 2 * scale,
        [&] { return statarb::run_kalman_pairs(head(pair.y, 2520), head(pair.x, 2520)).backtest.total_cost; });

  statarb::UniverseSpec us;
  us.n_assets = 60;
  const statarb::Universe u = statarb::simulate_factor_universe(1000, rng, us);
  bench("Avellaneda-Lee backtest (60 names, 1000 days)", 2 * scale,
        [&] { return statarb::run_avellaneda_lee(u.returns).backtest.total_cost; }, 1000.0 - 252.0, "days");

  const Vector w(60, 1.0 / 60.0), mu(60, 0.0);
  const Matrix S60 = risk::ledoit_wolf_identity(u.returns).cov;
  risk::MonteCarloSpec spec;
  spec.n_sims = 200000;
  bench("Monte Carlo VaR (60 assets, 200k paths)", 3 * scale,
        [&] { return risk::monte_carlo_var(w, mu, S60, 0.99, spec).var; }, 200000.0, "paths");
  std::printf("(sink %.3g)\n", static_cast<double>(g_sink));
  return 0;
}
