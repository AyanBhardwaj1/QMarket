// QMarket derivatives-pricing research demo.
//
// Walks through the pricing stack end to end: closed forms vs Fourier vs
// simulation, variance reduction, early exercise, smile models, surface
// calibration and static-arbitrage diagnostics, rough volatility.

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/pricing/american.hpp"
#include "qm/pricing/black_scholes.hpp"
#include "qm/pricing/heston.hpp"
#include "qm/pricing/monte_carlo.hpp"
#include "qm/pricing/rough_bergomi.hpp"
#include "qm/pricing/sabr.hpp"
#include "qm/vol/svi.hpp"

using namespace qm::pricing;
namespace vol = qm::vol;

namespace {

void header(const char* title) {
  std::printf("\n");
  std::printf("==============================================================================\n");
  std::printf("  %s\n", title);
  std::printf("==============================================================================\n");
}

double elapsed_ms(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

int main() {
  std::printf("QMarket :: derivatives pricing & volatility research demo\n");

  // ---------------------------------------------------------------------
  header("1. European call under GBM: closed form vs Monte Carlo vs RQMC");
  {
    const double S = 100, K = 105, T = 1, r = 0.03, q = 0.01, s = 0.25;
    const Greeks g = bs_greeks(OptionType::Call, S, K, T, r, q, s);
    std::printf("  Black-Scholes      price %.6f  delta %.4f  gamma %.5f  vega %.4f  theta %.4f\n", g.price,
                g.delta, g.gamma, g.vega, g.theta);
    std::printf("                     rho %.4f  vanna %.5f  volga %.4f\n", g.rho, g.vanna, g.volga);
    auto t0 = std::chrono::steady_clock::now();
    const MCResult mc = mc_european_gbm(OptionType::Call, S, K, T, r, q, s, 1'000'000, 42);
    const double t_mc = elapsed_ms(t0);
    t0 = std::chrono::steady_clock::now();
    const MCResult qmc = qmc_european_gbm(OptionType::Call, S, K, T, r, q, s, {1u << 15, 16, true, 7});
    const double t_qmc = elapsed_ms(t0);
    std::printf("  MC (1M, antith.)   price %.6f  s.e. %.6f  err %+.2e  [%6.1f ms]\n", mc.price, mc.std_error,
                mc.price - g.price, t_mc);
    std::printf("  RQMC (16x2^15)     price %.6f  s.e. %.6f  err %+.2e  [%6.1f ms]\n", qmc.price, qmc.std_error,
                qmc.price - g.price, t_qmc);
    std::printf("  implied vol round trip: %.15f (input 0.25)\n",
                implied_vol(OptionType::Call, g.price, S, K, T, r, q));
  }

  // ---------------------------------------------------------------------
  header("2. Heston: COS (Fang-Oosterlee) vs Gil-Pelaez quadrature vs QE Monte Carlo");
  {
    const HestonParams hp{0.04, 1.5, 0.04, 0.8, -0.75};
    const double S = 100, T = 1, r = 0.02, q = 0;
    std::printf("  v0=%.3f kappa=%.2f theta=%.3f sigma=%.2f rho=%.2f   Feller: %s\n", hp.v0, hp.kappa, hp.theta,
                hp.sigma, hp.rho, hp.feller_satisfied() ? "satisfied" : "VIOLATED (QE handles it)");
    std::printf("  %6s %14s %14s %10s %14s %8s %8s\n", "K", "COS N=1024", "Gil-Pelaez", "|diff|", "QE MC", "+-s.e.",
                "IV");
    HestonMCOptions mo;
    mo.steps = 50;
    mo.paths = 200'000;
    for (double K : {70.0, 85.0, 100.0, 115.0, 130.0}) {
      const OptionType t = K < S ? OptionType::Put : OptionType::Call;
      const double cos = heston_price_cos(t, S, K, T, r, q, hp, {1024, 12});
      const double ref = heston_price_reference(t, S, K, T, r, q, hp);
      const MCResult mc = mc_european_heston_qe(t, S, K, T, r, q, hp, mo);
      std::printf("  %6.0f %14.8f %14.8f %10.1e %14.6f %8.4f %8.4f\n", K, cos, ref, std::fabs(cos - ref), mc.price,
                  mc.std_error, implied_vol(t, cos, S, K, T, r, q));
    }
    const double ref = heston_price_reference(OptionType::Put, S, 90, T, r, q, hp);
    std::printf("\n  COS convergence (K=90 put): ");
    for (int N : {32, 64, 128, 256, 512, 1024})
      std::printf("N=%d: %.1e  ", N, std::fabs(heston_price_cos(OptionType::Put, S, 90, T, r, q, hp, {N, 12}) - ref));
    std::printf("\n");
  }

  // ---------------------------------------------------------------------
  header("3. Arithmetic Asian (16 fixings): variance reduction league table");
  {
    const double S = 100, K = 100, T = 1, r = 0.05, q = 0, s = 0.3;
    AsianMCOptions o;
    o.fixings = 16;
    o.paths = 200'000;
    o.antithetic = false;
    o.control_variate = false;
    const MCResult plain = mc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, o);
    o.antithetic = true;
    const MCResult anti = mc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, o);
    o.control_variate = true;
    const MCResult cv = mc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, o);
    QmcOptions qo{1u << 13, 16, false, 3};
    const MCResult rq_inc = qmc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, 16, qo);
    qo.brownian_bridge = true;
    const MCResult rq_bb = qmc_asian_arithmetic(OptionType::Call, S, K, T, r, q, s, 16, qo);
    const double base_var = plain.std_error * plain.std_error * static_cast<double>(o.paths);
    auto row = [&](const char* name, const MCResult& m, std::size_t evals) {
      const double vrf = base_var / (m.std_error * m.std_error * static_cast<double>(evals));
      std::printf("  %-38s %10.6f  +- %.6f   VRF/cost %9.1f\n", name, m.price, m.std_error, vrf);
    };
    std::printf("  geometric Asian closed form (control): %.6f\n",
                asian_geometric_price(OptionType::Call, S, K, T, r, q, s, 16));
    row("plain MC (200k paths)", plain, o.paths);
    row("antithetic (200k paths)", anti, o.paths);
    row("antithetic + geometric control", cv, o.paths);
    row("RQMC Sobol, incremental (16 x 8192)", rq_inc, 16u * 8192u);
    row("RQMC Sobol + Brownian bridge", rq_bb, 16u * 8192u);
  }

  // ---------------------------------------------------------------------
  header("4. American put: Leisen-Reimer / CRR lattices vs Longstaff-Schwartz");
  {
    const double S = 36, K = 40, T = 1, r = 0.06, q = 0, s = 0.2;
    const double eu = bs_price(OptionType::Put, S, K, T, r, q, s);
    std::printf("  S=36 K=40 r=6%% sigma=20%% T=1  (Longstaff-Schwartz 2001, Table 1)\n");
    std::printf("  %-34s %10.5f\n", "European (Black-Scholes)", eu);
    for (int n : {51, 201, 1001}) {
      std::printf("  LR n=%-5d %10.5f    CRR n=%-5d %10.5f\n", n, binomial_price(OptionType::Put, S, K, T, r, q, s, n), n,
                  binomial_price(OptionType::Put, S, K, T, r, q, s, n, true, Lattice::CRR));
    }
    for (LsmBasis b : {LsmBasis::Laguerre, LsmBasis::Monomial}) {
      LsmOptions lo;
      lo.basis = b;
      lo.paths = 200'000;
      const MCResult m = lsm_american_gbm(OptionType::Put, S, K, T, r, q, s, lo);
      std::printf("  LSM %-9s 50 dates, 200k     %10.5f  +- %.5f   (paper: 4.472)\n",
                  b == LsmBasis::Laguerre ? "Laguerre" : "monomial", m.price, m.std_error);
    }
    std::printf("  early-exercise premium (LR 1001): %.5f\n",
                binomial_price(OptionType::Put, S, K, T, r, q, s, 1001) - eu);
  }

  // ---------------------------------------------------------------------
  header("5. Heston calibration to a noisy implied-vol surface (bounded LM)");
  {
    const HestonParams truth{0.032, 2.1, 0.05, 0.62, -0.68};
    const double S = 100, r = 0.02, q = 0.005;
    qm::Rng rng(99);
    std::vector<VolQuote> quotes;
    for (double T : {0.1, 0.25, 0.5, 1.0, 2.0})
      for (double m : {0.75, 0.85, 0.95, 1.0, 1.05, 1.15, 1.3}) {
        const double K = S * m;
        const OptionType t = m >= 1 ? OptionType::Call : OptionType::Put;
        const double px = heston_price_cos(t, S, K, T, r, q, truth);
        quotes.push_back({K, T, implied_vol(t, px, S, K, T, r, q) + 0.0005 * rng.normal()});  // 5bp noise
      }
    const auto t0 = std::chrono::steady_clock::now();
    const auto cal = calibrate_heston(S, r, q, quotes, HestonParams{0.06, 1.0, 0.06, 0.4, -0.3});
    std::printf("  %zu quotes, 5bp vol noise, %d LM iterations, %.1f ms\n", quotes.size(), cal.iterations,
                elapsed_ms(t0));
    std::printf("  %-8s %10s %10s\n", "param", "truth", "fitted");
    std::printf("  %-8s %10.4f %10.4f\n", "v0", truth.v0, cal.params.v0);
    std::printf("  %-8s %10.4f %10.4f\n", "kappa", truth.kappa, cal.params.kappa);
    std::printf("  %-8s %10.4f %10.4f\n", "theta", truth.theta, cal.params.theta);
    std::printf("  %-8s %10.4f %10.4f\n", "sigma", truth.sigma, cal.params.sigma);
    std::printf("  %-8s %10.4f %10.4f\n", "rho", truth.rho, cal.params.rho);
    std::printf("  implied-vol RMSE: %.2f bp (noise floor 5 bp)\n", cal.rmse_vol * 1e4);
  }

  // ---------------------------------------------------------------------
  header("6. SABR smile fit (beta = 0.5), Hagan 2002 vs Obloj 2008");
  {
    const SabrParams truth{0.045, 0.5, -0.3, 0.55};
    const double F = 0.028, T = 2.0;
    qm::Rng rng(5);
    std::vector<SabrQuote> qs;
    for (double m : {0.4, 0.55, 0.7, 0.85, 1.0, 1.15, 1.35, 1.6, 2.0})
      qs.push_back({F * m, sabr_implied_vol(F, F * m, T, truth) + 0.0003 * rng.normal()});
    const auto cal = calibrate_sabr(F, T, 0.5, qs);
    std::printf("  fitted alpha=%.5f rho=%.4f nu=%.4f   (truth %.5f / %.4f / %.4f)  RMSE %.2f bp\n",
                cal.params.alpha, cal.params.rho, cal.params.nu, truth.alpha, truth.rho, truth.nu,
                cal.rmse_vol * 1e4);
    std::printf("  %8s %10s %10s %10s %10s\n", "K", "quote", "fit", "resid bp", "Hagan02");
    for (const auto& qt : qs) {
      const double f = sabr_implied_vol(F, qt.K, T, cal.params);
      std::printf("  %8.4f %10.5f %10.5f %10.2f %10.5f\n", qt.K, qt.vol, f, (f - qt.vol) * 1e4,
                  sabr_implied_vol(F, qt.K, T, cal.params, SabrFormula::Hagan2002));
    }
  }

  // ---------------------------------------------------------------------
  header("7. SVI slice fit to a Heston smile + static-arbitrage diagnostics");
  {
    const HestonParams hp{0.03, 1.2, 0.05, 0.9, -0.7};
    const double S = 100, r = 0, q = 0;
    std::vector<vol::SviRaw> slices;
    std::printf("  %6s %9s %9s %8s %8s %8s %12s %10s\n", "T", "a", "b", "rho", "m", "sigma", "RMSE(w)", "min g(k)");
    for (double T : {0.25, 0.5, 1.0, 2.0}) {
      std::vector<double> ks, ws;
      for (double k = -0.6; k <= 0.4001; k += 0.05) {
        const double K = S * std::exp(k);
        const OptionType t = k >= 0 ? OptionType::Call : OptionType::Put;
        const double iv = implied_vol(t, heston_price_cos(t, S, K, T, r, q, hp), S, K, T, r, q);
        ks.push_back(k);
        ws.push_back(iv * iv * T);
      }
      const auto fit = vol::calibrate_svi(ks, ws);
      const auto bf = vol::check_butterfly(fit.params);
      slices.push_back(fit.params);
      std::printf("  %6.2f %9.5f %9.5f %8.4f %8.4f %8.4f %12.2e %10.4f\n", T, fit.params.a, fit.params.b,
                  fit.params.rho, fit.params.m, fit.params.sigma, fit.rmse_w, bf.min_g);
    }
    bool cal_ok = true;
    for (std::size_t i = 0; i + 1 < slices.size(); ++i)
      cal_ok = cal_ok && vol::check_calendar(slices[i], slices[i + 1], -1.0, 1.0).arbitrage_free;
    std::printf("  calendar-spread arbitrage across fitted slices: %s\n", cal_ok ? "none" : "DETECTED");
    const vol::SviRaw gj{-0.0410, 0.1331, 0.3060, 0.3586, 0.4153};
    const auto rep = vol::check_butterfly(gj, -1.5, 1.5);
    std::printf("  Gatheral-Jacquier counter-example: min g = %.4f at k = %.3f -> butterfly arbitrage %s\n",
                rep.min_g, rep.argmin_k, rep.arbitrage_free ? "absent" : "PRESENT");
  }

  // ---------------------------------------------------------------------
  header("8. SSVI surface (power-law phi) and Dupire local volatility");
  {
    const vol::SsviPowerLaw ss{-0.55, 0.85, 0.4};
    const vol::SsviSurface surf(ss, [](double T) { return 0.04 * T + 0.004 * std::sqrt(T); });
    std::printf("  rho=%.2f eta=%.2f gamma=%.2f   calendar-free: %s   butterfly-free (theta in [1e-3, 1]): %s\n",
                ss.rho, ss.eta, ss.gamma, ss.calendar_free(1e-3, 1.0) ? "yes" : "no",
                (ss.butterfly_free(1e-3) && ss.butterfly_free(1.0)) ? "yes" : "no");
    std::printf("  %6s |", "T \\ k");
    const std::vector<double> ks{-0.4, -0.2, 0.0, 0.2, 0.4};
    for (double k : ks) std::printf("  impl  local  (k=%+.1f)", k);
    std::printf("\n");
    for (double T : {0.1, 0.5, 1.0, 2.0}) {
      std::printf("  %6.2f |", T);
      for (double k : ks)
        std::printf("  %.3f  %.3f            ", surf.implied_vol(k, T), std::sqrt(surf.local_variance(k, T)));
      std::printf("\n");
    }
  }

  // ---------------------------------------------------------------------
  header("9. Rough Bergomi (H = 0.07): hybrid-scheme smile and ATM skew term structure");
  {
    const RoughBergomiParams p{0.07, 1.9, -0.9, 0.0235};
    const std::vector<double> ks{-0.3, -0.2, -0.1, -0.05, 0.0, 0.05, 0.1, 0.2};
    RoughBergomiOptions o;
    o.steps = 128;
    o.paths = 60'000;
    std::printf("  H=%.2f eta=%.2f rho=%.2f xi0=%.4f, %d steps, %zu paths\n", p.H, p.eta, p.rho, p.xi0, o.steps,
                o.paths);
    std::printf("  %6s", "k");
    for (double k : ks) std::printf(" %8.2f", k);
    std::printf("\n");
    for (double T : {0.25, 1.0}) {
      const auto iv = RoughBergomi(p, T, o).implied_vols(ks);
      std::printf("  T=%-4.2f", T);
      for (double v : iv) std::printf(" %8.4f", v);
      std::printf("\n");
    }
    std::printf("\n  ATM skew |d sigma / dk| vs maturity (rough vol predicts ~ T^(H-1/2) = T^%.2f):\n", p.H - 0.5);
    double prev_T = 0, prev_s = 0;
    for (double T : {0.02, 0.08, 0.32, 1.28}) {
      RoughBergomiOptions oo;
      oo.steps = 64;
      oo.paths = 60'000;
      const double h = 0.05 * std::sqrt(p.xi0 * T);
      const auto iv = RoughBergomi(p, T, oo).implied_vols({-h, h});
      const double sk = std::fabs((iv[1] - iv[0]) / (2 * h));
      std::printf("    T=%5.2f  skew %.4f", T, sk);
      if (prev_T > 0) std::printf("   local slope d log skew / d log T = %+.3f", std::log(sk / prev_s) / std::log(T / prev_T));
      std::printf("\n");
      prev_T = T, prev_s = sk;
    }
  }
  std::printf("\nDone.\n");
  return 0;
}
