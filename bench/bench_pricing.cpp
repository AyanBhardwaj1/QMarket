// Pricing micro-benchmarks (no external dependencies).
//
//   bench_pricing            run all benchmarks
//
// Each benchmark auto-scales its iteration count to ~0.25 s and reports the
// median of 5 repetitions in ns/op.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <vector>

#include "qm/math/sobol.hpp"
#include "qm/pricing/american.hpp"
#include "qm/pricing/black_scholes.hpp"
#include "qm/pricing/heston.hpp"
#include "qm/pricing/monte_carlo.hpp"
#include "qm/pricing/sabr.hpp"
#include "qm/vol/svi.hpp"

using namespace qm::pricing;
using Clock = std::chrono::steady_clock;

namespace {

volatile double g_sink = 0.0;

double time_ns(const std::function<double()>& f, long iters) {
  const auto t0 = Clock::now();
  double acc = 0.0;
  for (long i = 0; i < iters; ++i) acc += f();
  g_sink = g_sink + acc;
  return std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / static_cast<double>(iters);
}

void bench(const char* name, const std::function<double()>& f, const char* unit_note = "") {
  long iters = 1;
  while (true) {
    const auto t0 = Clock::now();
    time_ns(f, iters);
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    if (s > 0.05 || iters > (1L << 30)) {
      iters = std::max(1L, static_cast<long>(static_cast<double>(iters) * 0.25 / std::max(s, 1e-9)));
      break;
    }
    iters *= 4;
  }
  std::vector<double> reps;
  for (int r = 0; r < 5; ++r) reps.push_back(time_ns(f, iters));
  std::sort(reps.begin(), reps.end());
  const double ns = reps[2];
  if (ns < 1e4) std::printf("  %-46s %12.1f ns/op   %s\n", name, ns, unit_note);
  else if (ns < 1e7) std::printf("  %-46s %12.2f us/op   %s\n", name, ns / 1e3, unit_note);
  else std::printf("  %-46s %12.2f ms/op   %s\n", name, ns / 1e6, unit_note);
}

}  // namespace

int main() {
  std::printf("QMarket pricing benchmarks (median of 5)\n\n");
  double K = 90.0;
  auto next_strike = [&] { K = K > 110.0 ? 90.0 : K + 0.37; return K; };

  std::printf("Black-Scholes\n");
  bench("bs_price (call)", [&] { return bs_price(OptionType::Call, 100, next_strike(), 0.75, 0.03, 0.01, 0.22); });
  bench("bs_greeks (all 8)", [&] { return bs_greeks(OptionType::Put, 100, next_strike(), 0.75, 0.03, 0.01, 0.22).vega; });
  bench("implied_vol (round trip incl. pricing)", [&] {
    const double k = next_strike();
    const double p = bs_price(OptionType::Call, 100, k, 0.75, 0.03, 0.01, 0.22);
    return implied_vol(OptionType::Call, p, 100, k, 0.75, 0.03, 0.01);
  });

  std::printf("\nHeston\n");
  const HestonParams hp{0.04, 1.5, 0.04, 0.6, -0.7};
  bench("heston_cf (one evaluation)", [&] { return heston_cf({next_strike() / 100.0, 0.0}, 1.0, 0.02, 0.0, hp).real(); });
  for (int N : {64, 128, 256, 512}) {
    char label[64];
    std::snprintf(label, sizeof label, "heston_price_cos N=%d", N);
    bench(label, [&, N] { return heston_price_cos(OptionType::Call, 100, next_strike(), 1.0, 0.02, 0.0, hp, {N, 12}); });
  }
  std::vector<double> strikes;
  for (int i = 0; i < 50; ++i) strikes.push_back(70.0 + i);
  bench("heston_price_cos N=256, 50 strikes (vector)", [&] {
    return heston_price_cos(OptionType::Call, 100, strikes, 1.0, 0.02, 0.0, hp, {256, 12})[25];
  }, "(CF shared across strikes)");
  bench("heston_price_reference (Gil-Pelaez GL)", [&] {
    return heston_price_reference(OptionType::Call, 100, next_strike(), 1.0, 0.02, 0.0, hp);
  });

  std::printf("\nMonte Carlo (throughput)\n");
  {
    const std::size_t paths = 1'000'000;
    const auto t0 = Clock::now();
    const MCResult r = mc_european_gbm(OptionType::Call, 100, 100, 1, 0.03, 0, 0.2, paths, 1);
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("  %-46s %12.2f M paths/s  (price %.4f +- %.4f)\n", "GBM European, antithetic", paths / s / 1e6, r.price, r.std_error);
  }
  {
    HestonMCOptions o;
    o.steps = 64;
    o.paths = 100'000;
    const auto t0 = Clock::now();
    const MCResult r = mc_european_heston_qe(OptionType::Call, 100, 100, 1, 0.02, 0, hp, o);
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("  %-46s %12.2f M steps/s  (price %.4f +- %.4f)\n", "Heston QE, 64 steps", o.paths * 64 / s / 1e6, r.price, r.std_error);
  }
  {
    qm::math::Sobol sob(64);
    std::vector<double> x(64);
    const auto t0 = Clock::now();
    double acc = 0;
    const int n = 1 << 20;
    for (int i = 0; i < n; ++i) sob.next(x.data()), acc += x[7];
    g_sink = g_sink + acc;
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("  %-46s %12.2f M points/s\n", "Sobol 64-dim (Gray code)", n / s / 1e6);
  }
  {
    LsmOptions lo;
    lo.paths = 100'000;
    lo.exercise_dates = 50;
    const auto t0 = Clock::now();
    const MCResult r = lsm_american_gbm(OptionType::Put, 36, 40, 1, 0.06, 0, 0.2, lo);
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("  %-46s %12.2f ms        (price %.4f +- %.4f)\n", "LSM American put, 100k x 50", s * 1e3, r.price, r.std_error);
  }

  std::printf("\nLattices / smiles\n");
  bench("Leisen-Reimer American put, 201 steps", [&] {
    return binomial_price(OptionType::Put, 100, next_strike(), 1, 0.05, 0, 0.25, 201);
  });
  const SabrParams sp{0.035, 0.5, -0.25, 0.45};
  bench("sabr_implied_vol (Obloj)", [&] { return sabr_implied_vol(0.03, 0.03 * next_strike() / 100.0, 2.0, sp); });
  const qm::vol::SviRaw svi{0.04, 0.2, -0.3, 0.0, 0.2};
  bench("svi_g (Durrleman)", [&] { return qm::vol::svi_g(svi, next_strike() / 100.0 - 1.0); });
  return 0;
}
