// qm_risk: portfolio-risk research lab.
//
//   1. Covariance estimation in high dimension (N/T large): out-of-sample
//      minimum-variance performance of sample, Ledoit-Wolf and MP-denoised
//      estimators against the true covariance
//   2. Allocation: 1/N, inverse-vol, min-var, long-only min-var, ERC, HRP
//   3. VaR model risk: rolling 99% VaR backtests (historical, Gaussian,
//      Cornish-Fisher, GARCH-filtered HS) with Kupiec / Christoffersen tests
//   4. Monte Carlo portfolio VaR: Gaussian vs Student-t tails
//
// Usage: qm_risk [seed]

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <string>
#include <vector>

#include "qm/core/rng.hpp"
#include "qm/risk/covariance.hpp"
#include "qm/risk/portfolio.hpp"
#include "qm/risk/var.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/garch.hpp"

using namespace qm;
using math::Matrix;
using math::Vector;

namespace {
void rule(char c = '-', int n = 100) {
  for (int i = 0; i < n; ++i) std::putchar(c);
  std::putchar('\n');
}
void title(const char* s) {
  std::putchar('\n');
  rule('=');
  std::printf(" %s\n", s);
  rule('=');
}

// Block-structured "true" covariance: market + 5 sectors + heterogeneous idio vols.
struct Truth {
  Matrix cov;
  Matrix chol;
};
Truth make_truth(std::size_t N, Rng& rng) {
  Matrix B(N, 6);
  Vector idio(N);
  for (std::size_t i = 0; i < N; ++i) {
    B(i, 0) = 0.8 + 0.4 * rng.uniform();
    B(i, 1 + i % 5) = 0.5 + 0.5 * rng.uniform();
    idio[i] = 0.6 + 1.2 * rng.uniform();
  }
  Matrix S = B * B.transpose();
  for (std::size_t i = 0; i < N; ++i) S(i, i) += idio[i] * idio[i];
  S *= 1e-4;  // ~1-2% daily vols
  return {S, *math::cholesky(S)};
}

Matrix sample_returns(const Truth& tr, std::size_t T, Rng& rng) {
  const std::size_t N = tr.cov.rows();
  Matrix R(T, N);
  Vector z(N);
  for (std::size_t t = 0; t < T; ++t) {
    for (auto& v : z) v = rng.normal();
    for (std::size_t i = 0; i < N; ++i) {
      double s = 0.0;
      for (std::size_t k = 0; k <= i; ++k) s += tr.chol(i, k) * z[k];
      R(t, i) = s;
    }
  }
  return R;
}

double hhi(const Vector& w) {
  double s = 0.0, g = 0.0;
  for (double v : w) s += v * v, g += std::fabs(v);
  return s / (g * g);
}
}  // namespace

int main(int argc, char** argv) {
  const std::uint64_t seed = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 7;
  const auto t0 = std::chrono::steady_clock::now();
  Rng rng(seed);

  // -------------------------------------------------------------------------
  title("1. Covariance estimation, N = 100 assets: min-variance portfolio risk under the TRUE covariance");
  const std::size_t N = 100;
  const Truth truth = make_truth(N, rng);
  const double oracle = std::sqrt(risk::portfolio_variance(risk::min_variance(truth.cov), truth.cov)) * std::sqrt(252.0);
  std::printf("Oracle min-variance vol (true covariance known): %.3f%% annualised\n\n", 100 * oracle);
  std::printf("%-8s %-28s %12s %12s %12s %10s\n", "T", "estimator", "true vol %", "excess %", "cond number", "shrink");
  rule();
  for (std::size_t T : {120, 250, 1000}) {
    const int reps = 5;
    struct Acc {
      const char* name;
      double vol = 0, cond = 0, shrink = 0;
    };
    Acc acc[4] = {{"sample covariance"}, {"Ledoit-Wolf (identity)"}, {"Ledoit-Wolf (const corr)"}, {"Marchenko-Pastur clip"}};
    for (int r = 0; r < reps; ++r) {
      const Matrix X = sample_returns(truth, T, rng);
      Matrix est[4];
      est[0] = risk::sample_covariance(X);
      const risk::ShrinkageResult lw = risk::ledoit_wolf_identity(X);
      const risk::ShrinkageResult cc = risk::ledoit_wolf_constant_correlation(X);
      est[1] = lw.cov;
      est[2] = cc.cov;
      est[3] = risk::marchenko_pastur_denoise(X).cov;
      acc[1].shrink += lw.intensity / reps;
      acc[2].shrink += cc.intensity / reps;
      for (int k = 0; k < 4; ++k) {
        const Vector w = risk::min_variance(est[k]);
        acc[k].vol += std::sqrt(risk::portfolio_variance(w, truth.cov) * 252.0) / reps;
        acc[k].cond += risk::condition_number(est[k]) / reps;
      }
    }
    for (int k = 0; k < 4; ++k) {
      std::printf("%-8zu %-28s %12.3f %12.3f %12.0f %10s\n", T, acc[k].name, 100 * acc[k].vol,
                  100 * (acc[k].vol - oracle), acc[k].cond,
                  k == 1 || k == 2 ? (std::to_string(acc[k].shrink).substr(0, 5)).c_str() : "-");
    }
    rule();
  }

  // -------------------------------------------------------------------------
  title("2. Allocation on a 30-asset sector universe (estimate on 500d, evaluate out-of-sample on 500d)");
  const std::size_t M = 30;
  const Truth t2 = make_truth(M, rng);
  const Matrix ins = sample_returns(t2, 500, rng), oos = sample_returns(t2, 500, rng);
  const Matrix S = risk::ledoit_wolf_identity(ins).cov;
  const Matrix Soos = risk::sample_covariance(oos);
  struct Alloc {
    const char* name;
    Vector w;
  };
  std::vector<Alloc> allocs;
  allocs.push_back({"equal weight (1/N)", Vector(M, 1.0 / M)});
  allocs.push_back({"inverse volatility", risk::inverse_volatility(S)});
  allocs.push_back({"minimum variance", risk::min_variance(S)});
  allocs.push_back({"min variance, long-only", risk::min_variance_long_only(S)});
  allocs.push_back({"equal risk contribution", risk::risk_parity(S)});
  const risk::HRPResult hrp = risk::hierarchical_risk_parity(S);
  allocs.push_back({"hierarchical risk parity", hrp.weights});
  std::printf("%-26s %9s %9s %9s %8s %8s %8s %10s\n", "portfolio", "IS vol%", "OOS vol%", "true vol%", "max w", "min w",
              "HHI", "max RC/avg");
  rule();
  for (const auto& a : allocs) {
    const Vector rc = risk::risk_contributions(a.w, S);
    const double vol = risk::portfolio_vol(a.w, S);
    double rcmax = 0.0;
    for (double c : rc) rcmax = std::max(rcmax, c / (vol / static_cast<double>(M)));
    std::printf("%-26s %9.3f %9.3f %9.3f %8.3f %8.3f %8.4f %10.2f\n", a.name, 100 * vol * std::sqrt(252.0),
                100 * risk::portfolio_vol(a.w, Soos) * std::sqrt(252.0),
                100 * risk::portfolio_vol(a.w, t2.cov) * std::sqrt(252.0), *std::max_element(a.w.begin(), a.w.end()),
                *std::min_element(a.w.begin(), a.w.end()), hhi(a.w), rcmax);
  }
  std::printf("HRP quasi-diagonal order (sector = i %% 5):");
  for (std::size_t i = 0; i < hrp.order.size(); ++i) std::printf(" %zu", hrp.order[i] % 5);
  std::printf("\n");

  // -------------------------------------------------------------------------
  title("3. VaR model risk: rolling one-day 99% VaR on GJR-GARCH returns with fat-tailed shocks");
  stats::GarchParams gp;
  gp.mu = 0.0003;
  gp.omega = 1.5e-6;
  gp.alpha = 0.03;
  gp.gamma = 0.10;
  gp.beta = 0.90;
  // GJR-GARCH with Student-t(6) innovations rescaled to unit variance.
  const std::size_t n = 3500;
  Vector r(n);
  {
    double s2 = gp.unconditional_variance(), e = 0.0;
    for (std::size_t t = 0; t < n + 500; ++t) {
      if (t > 0) s2 = gp.omega + (gp.alpha + (e < 0 ? gp.gamma : 0.0)) * e * e + gp.beta * s2;
      double c = 0.0;
      for (int k = 0; k < 6; ++k) {
        const double u = rng.normal();
        c += u * u;
      }
      const double z = rng.normal() / std::sqrt(c / 6.0) * std::sqrt(4.0 / 6.0);
      e = std::sqrt(s2) * z;
      if (t >= 500) r[t - 500] = gp.mu + e;
    }
  }
  std::printf("Simulated %zu days: ann. vol %.1f%%, skew %.2f, excess kurtosis %.2f\n\n", n,
              100 * stats::stddev(r) * std::sqrt(252.0), stats::skewness(r), stats::excess_kurtosis(r));
  const std::size_t window = 1000;
  struct Model {
    const char* name;
    risk::RollingBacktest bt;
  };
  std::vector<Model> models;
  models.push_back({"historical (1000d)", risk::rolling_var_backtest(r, window, 0.99, risk::historical_var)});
  models.push_back({"Gaussian (1000d)", risk::rolling_var_backtest(r, window, 0.99, risk::gaussian_var)});
  models.push_back({"Cornish-Fisher (1000d)", risk::rolling_var_backtest(r, window, 0.99, risk::cornish_fisher_var)});
  models.push_back({"historical (250d)", risk::rolling_var_backtest(
                                             Vector(r.begin() + 750, r.end()), 250, 0.99, risk::historical_var)});
  models.push_back({"FHS GARCH(1,1)", risk::rolling_fhs_backtest(r, window, 0.99, 50, false)});
  models.push_back({"FHS GJR-GARCH(1,1)", risk::rolling_fhs_backtest(r, window, 0.99, 50, true)});
  std::printf("%-24s %6s %6s %8s %9s %9s %9s %9s %9s\n", "model", "days", "hits", "rate%", "avg VaR%", "avg ES%",
              "Kupiec p", "Indep p", "CC p");
  rule();
  for (const auto& m : models) {
    const auto& t = m.bt.test;
    std::printf("%-24s %6zu %6zu %8.2f %9.3f %9.3f %9.4f %9.4f %9.4f %s\n", m.name, t.n, t.exceptions,
                100 * t.observed_rate, 100 * stats::mean(m.bt.var), 100 * stats::mean(m.bt.es), t.p_pof, t.p_ind,
                t.p_cc, t.p_cc < 0.05 ? "<- rejected" : "");
  }
  std::printf("Expected exception rate 1.00%%. Gaussian VaR under-covers fat tails; short-window HS lags volatility\n"
              "regimes; FHS conditions on today's GARCH volatility, reaching nominal coverage with less average capital.\n");

  // -------------------------------------------------------------------------
  title("4. Monte Carlo VaR of a 5-asset portfolio: Gaussian vs multivariate Student-t (same covariance)");
  const Vector w{0.3, 0.25, 0.2, 0.15, 0.1};
  const Vector mu(5, 0.0003);
  const Truth t5 = make_truth(5, rng);
  std::printf("%-12s %12s %12s %12s %12s\n", "alpha", "Gauss VaR%", "Gauss ES%", "t(4) VaR%", "t(4) ES%");
  rule('-', 64);
  for (double a : {0.95, 0.99, 0.999}) {
    risk::MonteCarloSpec spec;
    spec.n_sims = 400000;
    const risk::RiskEstimate g = risk::monte_carlo_var(w, mu, t5.cov, a, spec);
    spec.dof = 4.0;
    const risk::RiskEstimate tt = risk::monte_carlo_var(w, mu, t5.cov, a, spec);
    std::printf("%-12.3f %12.4f %12.4f %12.4f %12.4f\n", a, 100 * g.var, 100 * g.es, 100 * tt.var, 100 * tt.es);
  }
  std::printf("Same volatility, different tail: the t(4) model is *less* risky at 95%% but far riskier at 99.9%%.\n");

  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("\nCompleted in %.2fs (seed %llu)\n", secs, static_cast<unsigned long long>(seed));
  return 0;
}
