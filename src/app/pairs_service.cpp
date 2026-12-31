// POST /api/pairs/scan and POST /api/pairs/backtest
//
// Scan: every pair (a, b), a before b in the requested order, is tested with
// the Engle-Granger two-step procedure on log prices over the lookback window:
// OLS of log(a) on a constant and log(b), then an ADF test (AIC lag choice)
// on the residual with MacKinnon p-values. The residual's AR(1) half-life
// (exact OU MLE) and the Hurst exponent of its increments (Anis-Lloyd
// corrected R/S; below 0.5 means mean-reverting) describe the spread. With m
// pairs tested, m * 0.05 "discoveries" are expected at the 5% level by chance
// alone, so the response carries the Bonferroni threshold 0.05 / m and
// Benjamini-Hochberg q-values. The tests are independent and run in parallel.
//
// Backtest: statarb::run_kalman_pairs in latent-spread mode on log prices
// (1$ of y against beta $ of x). The model regresses y on x and treats x as
// moving on its own, so both directions are fitted on the calibration window
// and the one with the higher joint likelihood p(y | x) p(x) is used, x a
// Gaussian random walk. The spread model
// is fitted by maximum likelihood on the first calibration_days (no trading),
// then re-estimated every recalibrate_days on a trailing window, so every
// trading signal uses only past data. Statistics cover the trading period
// only. The Sharpe ratio gets a 95% stationary-bootstrap interval (1,000
// resamples, mean block 20 days, about one holding period) and a Deflated
// Sharpe Ratio against the expected maximum Sharpe of n_trials unskilled
// strategies, which is the right benchmark after scanning n_trials pairs.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include "qm/app/analytics.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"
#include "qm/statarb/strategies.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/mean_reversion.hpp"
#include "qm/stats/performance.hpp"
#include "qm/stats/unit_root.hpp"

namespace qm::app {

using math::Vector;
using net::ApiError;
using net::Json;
using svc::num;

namespace {

constexpr double kTradingDays = 252.0;
constexpr std::size_t kMaxScanSymbols = 40;
constexpr double kLevel = 0.05;

struct PairResult {
  std::size_t a = 0, b = 0;
  double corr = 0, stat = 0, pvalue = 1, hedge = 0, half_life = NAN, hurst = NAN, qvalue = 1;
  std::string error;
};

// Gaussian random walk with drift, at its maximum-likelihood variance.
double random_walk_loglik(const Vector& x) {
  const std::size_t n = x.size();
  double m = 0.0, v = 0.0;
  for (std::size_t t = 1; t < n; ++t) m += x[t] - x[t - 1];
  m /= static_cast<double>(n - 1);
  for (std::size_t t = 1; t < n; ++t) v += (x[t] - x[t - 1] - m) * (x[t] - x[t - 1] - m);
  v = std::max(v / static_cast<double>(n - 1), 1e-300);
  return -0.5 * static_cast<double>(n - 1) * (std::log(2.0 * M_PI * v) + 1.0);
}

// Which leg the spread model should regress on which. The model treats the
// regressor as moving on its own; if the regressor itself carries the spread,
// the fitted spread is a different, far more persistent object. Both
// directions are fitted on the calibration window only (no look-ahead), and
// p(y | x) p(x), with a random-walk marginal for x, makes them comparable.
struct Direction {
  bool a_on_b = true;
  double ll_a_on_b = 0.0, ll_b_on_a = 0.0;
};

Direction choose_direction(const Vector& pa, const Vector& pb, std::size_t calibration) {
  Vector la(calibration), lb(calibration);
  for (std::size_t t = 0; t < calibration; ++t) la[t] = std::log(pa[t]), lb[t] = std::log(pb[t]);
  Direction d;
  d.ll_a_on_b = stats::fit_spread_model(la, lb).loglik + random_walk_loglik(lb);
  d.ll_b_on_a = stats::fit_spread_model(lb, la).loglik + random_walk_loglik(la);
  d.a_on_b = !(d.ll_b_on_a > d.ll_a_on_b);
  return d;
}

}  // namespace

Json pairs_scan_report(const Json& req, const Workspace& ws) {
  const auto ds_ptr = require_dataset(ws, svc::required_string(req, "dataset", 64), "dataset");
  const Dataset& ds = *ds_ptr;
  const std::vector<std::size_t> assets = resolve_symbols(ds, svc::string_list(req, "symbols"), "symbols");
  if (assets.size() < 2) svc::value_error("symbols", "at least two symbols are needed");
  if (assets.size() > kMaxScanSymbols)
    svc::value_error("symbols", "at most " + std::to_string(kMaxScanSymbols) + " symbols can be scanned at once (" +
                                    std::to_string(assets.size() * (assets.size() - 1) / 2) + " pairs); pass a subset");
  const std::int64_t lookback = svc::int_field(req, "lookback_days", 756, 0, 100000);
  if (lookback > 0 && lookback < 60) svc::value_error("lookback_days", "must be 0 (the full history) or at least 60");
  const auto max_results = static_cast<std::size_t>(svc::int_field(req, "max_results", 20, 1, 1000));

  const std::size_t T = ds.n_obs();
  const std::size_t n_prices = lookback == 0 ? T : std::min<std::size_t>(static_cast<std::size_t>(lookback) + 1, T);
  if (n_prices < 61) svc::value_error("dataset", "at least 61 prices are needed for a scan");
  const std::size_t first = T - n_prices;
  std::vector<Vector> logp(assets.size()), rets(assets.size());
  for (std::size_t k = 0; k < assets.size(); ++k) {
    const std::vector<double>& p = ds.prices[assets[k]];
    logp[k].resize(n_prices);
    for (std::size_t t = 0; t < n_prices; ++t) logp[k][t] = std::log(p[first + t]);
    rets[k] = stats::diff(logp[k]);
  }

  std::vector<PairResult> results;
  for (std::size_t i = 0; i < assets.size(); ++i)
    for (std::size_t j = i + 1; j < assets.size(); ++j) {
      PairResult r;
      r.a = i;
      r.b = j;
      results.push_back(r);
    }
  svc::parallel_for(results.size(), [&](std::size_t k) {
    PairResult& r = results[k];
    try {
      const double sa = stats::stddev(rets[r.a]), sb = stats::stddev(rets[r.b]);
      if (!(sa > 0.0 && sb > 0.0)) throw std::invalid_argument("a constant price series cannot be tested");
      r.corr = stats::correlation(rets[r.a], rets[r.b]);
      const stats::EngleGrangerResult eg = stats::engle_granger(logp[r.a], {logp[r.b]});
      r.stat = eg.stat;
      r.pvalue = std::clamp(eg.pvalue, 0.0, 1.0);
      r.hedge = eg.coint_vector.at(1);
      const stats::OUParams ou = stats::fit_ou(eg.resid);
      if (ou.valid) r.half_life = ou.half_life;
      try {
        r.hurst = stats::hurst_rs(stats::diff(eg.resid));
      } catch (const std::exception&) {
        r.hurst = NAN;
      }
    } catch (const std::exception& e) {
      r.error = e.what();
      r.pvalue = 1.0;
    }
  });

  const std::size_t m = results.size();
  std::stable_sort(results.begin(), results.end(), [](const PairResult& x, const PairResult& y) {
    if (x.pvalue != y.pvalue) return x.pvalue < y.pvalue;
    return x.stat < y.stat;
  });
  // Benjamini-Hochberg step-up adjusted p-values.
  double running = 1.0;
  for (std::size_t k = m; k-- > 0;) {
    running = std::min(running, results[k].pvalue * static_cast<double>(m) / static_cast<double>(k + 1));
    results[k].qvalue = running;
  }
  const double bonferroni = kLevel / static_cast<double>(m);
  std::size_t sig5 = 0, sig_bonf = 0, sig_fdr = 0;
  for (const PairResult& r : results) {
    sig5 += r.pvalue < kLevel;
    sig_bonf += r.pvalue < bonferroni;
    sig_fdr += r.qvalue < kLevel;
  }

  Json pairs = Json::array();
  for (std::size_t k = 0; k < std::min(max_results, m); ++k) {
    const PairResult& r = results[k];
    Json pj = Json::object();
    pj["a"] = ds.assets[assets[r.a]].symbol;
    pj["b"] = ds.assets[assets[r.b]].symbol;
    pj["correlation"] = num(r.corr);
    pj["eg_stat"] = r.error.empty() ? num(r.stat) : Json();
    pj["pvalue"] = num(r.pvalue);
    pj["hedge_ratio"] = r.error.empty() ? num(r.hedge) : Json();
    pj["half_life"] = num(r.half_life);
    pj["hurst"] = num(r.hurst);
    pj["significant_bonferroni"] = r.pvalue < bonferroni;
    pj["qvalue"] = num(r.qvalue);
    if (!r.error.empty()) pj["error"] = r.error;
    pairs.push_back(std::move(pj));
  }
  Json notes = Json::array();
  char buf[256];
  std::snprintf(buf, sizeof buf,
                "%zu of %zu pairs have p < 0.05, where about %.1f would be expected by chance even if no pair were "
                "cointegrated; %zu pass the Bonferroni threshold %.2g and %zu have a false-discovery rate below 5%%.",
                sig5, m, kLevel * static_cast<double>(m), sig_bonf, bonferroni, sig_fdr);
  notes.push_back(std::string(buf));
  notes.push_back(
      "Cointegration over a past window does not guarantee it will persist; backtest a pair before "
      "trusting it.");
  if (ds.synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");

  Json out = Json::object();
  out["tested"] = m;
  out["bonferroni_p"] = num(bonferroni);
  out["pairs"] = std::move(pairs);
  out["expected_false_positives"] = num(kLevel * static_cast<double>(m));
  out["significant"] = sig5;
  out["significant_bonferroni_count"] = sig_bonf;
  out["lookback_days"] = n_prices - 1;
  out["notes"] = std::move(notes);
  return out;
}

Json pairs_backtest_report(const Json& req, const Workspace& ws) {
  const auto ds_ptr = require_dataset(ws, svc::required_string(req, "dataset", 64), "dataset");
  const Dataset& ds = *ds_ptr;
  const std::string a = svc::required_string(req, "a", 64);
  const std::string b = svc::required_string(req, "b", 64);
  const auto ia = ds.find(a), ib = ds.find(b);
  if (!ia) svc::value_error("a", "unknown symbol '" + a + "' in dataset '" + ds.id + "'");
  if (!ib) svc::value_error("b", "unknown symbol '" + b + "' in dataset '" + ds.id + "'");
  if (*ia == *ib) svc::value_error("b", "must differ from 'a'");
  const std::size_t T = ds.n_obs();
  const double entry = svc::number_field(req, "entry_z", 2.0, 0.1, 10.0);
  const double exit = svc::number_field(req, "exit_z", 0.5, 0.0, 10.0);
  const double stop = svc::number_field(req, "stop_z", 4.0, 0.1, 50.0);
  if (exit >= entry) svc::value_error("exit_z", "must be below entry_z");
  if (stop <= entry) svc::value_error("stop_z", "must be above entry_z");
  const double cost_bps = svc::number_field(req, "cost_bps", 2.0, 0.0, 1000.0);
  if (T < 240) svc::value_error("dataset", "a pairs backtest needs at least 240 prices");
  const auto T_i = static_cast<std::int64_t>(T);
  const auto calibration = static_cast<std::size_t>(
      svc::int_field(req, "calibration_days", std::min<std::int64_t>(500, T_i / 2), 120, T_i - 120));
  const std::size_t n_assets = ds.n_assets();
  const auto n_trials = static_cast<std::size_t>(svc::int_field(
      req, "n_trials", static_cast<std::int64_t>(std::max<std::size_t>(1, n_assets * (n_assets - 1) / 2)), 1, 1000000));
  const auto recal = static_cast<std::size_t>(svc::int_field(req, "recalibrate_days", 63, 0, 1000));

  statarb::PairsConfig cfg;
  cfg.signal = statarb::PairsSignal::LatentSpread;
  cfg.calibration = calibration;
  cfg.recalibrate_every = recal;
  cfg.calibration_window = std::max<std::size_t>(750, calibration);
  cfg.entry_z = entry;
  cfg.exit_z = exit;
  cfg.stop_z = stop;
  cfg.cost_bps = cost_bps;
  cfg.log_prices = true;  // the scan's relationship is in log prices too
  for (const auto i : {*ia, *ib})
    for (const double v : ds.prices[i])
      if (!(v > 0.0)) svc::value_error(i == *ia ? "a" : "b", "prices must be positive for a pairs backtest");
  statarb::PairsResult res;
  Direction dir;
  try {
    dir = choose_direction(ds.prices[*ia], ds.prices[*ib], calibration);
    const std::size_t iy = dir.a_on_b ? *ia : *ib, ix = dir.a_on_b ? *ib : *ia;
    res = statarb::run_kalman_pairs(ds.prices[iy], ds.prices[ix], cfg);
  } catch (const std::exception& e) {
    svc::value_error("a", std::string("the spread model could not be estimated for this pair: ") + e.what());
  }
  const std::string& ysym = dir.a_on_b ? a : b;
  const std::string& xsym = dir.a_on_b ? b : a;

  // Out-of-sample returns: backtest.returns[t] is earned on day t + 1 by the
  // position decided at the close of day t; trading starts at `calibration`.
  const Vector& all = res.backtest.returns;
  const Vector oos(all.begin() + static_cast<std::ptrdiff_t>(calibration), all.end());
  const stats::PerformanceSummary ps = stats::summarize(oos, kTradingDays);
  const auto sharpe = [](const std::vector<double>& r) { return stats::sharpe_ratio(r, kTradingDays); };
  const stats::BootstrapCI ci = stats::stationary_bootstrap_ci(oos, sharpe, 1000, 20.0, 0.95, 20240601);
  const double dsr = stats::deflated_sharpe(oos, n_trials);

  std::vector<std::string> dates(ds.dates.begin() + static_cast<std::ptrdiff_t>(calibration), ds.dates.end());
  std::vector<double> equity(dates.size()), z(dates.size()), beta(dates.size()), pos(dates.size());
  equity[0] = 1.0;
  for (std::size_t t = 0; t < oos.size(); ++t) equity[t + 1] = equity[t] * (1.0 + oos[t]);
  for (std::size_t t = 0; t < dates.size(); ++t) {
    z[t] = res.zscore[calibration + t];
    beta[t] = res.beta[calibration + t];
    pos[t] = res.position[calibration + t];
  }

  Json stj = Json::object();
  stj["sharpe"] = num(ps.sharpe);
  stj["sortino"] = num(ps.sortino);
  stj["cagr"] = num(ps.cagr);
  stj["ann_vol"] = num(ps.ann_vol);
  stj["max_drawdown"] = num(ps.max_drawdown);
  stj["trades"] = res.n_trades;
  stj["psr"] = num(ps.psr);
  stj["dsr"] = num(dsr);
  Json ci_json = Json::array();
  ci_json.push_back(num(ci.lower));
  ci_json.push_back(num(ci.upper));
  stj["sharpe_ci"] = std::move(ci_json);
  stj["total_cost"] = num(res.backtest.total_cost);
  stj["days"] = oos.size();

  const double phi = res.spread_model.phi;
  Json notes = Json::array();
  if (res.n_trades == 0)
    notes.push_back("No trades were triggered: the spread never moved beyond the entry band after calibration.");
  {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%.1f", std::fabs(dir.ll_a_on_b - dir.ll_b_on_a));
    notes.push_back("The model follows " + ysym + " against " + xsym +
                    ": on the calibration window that direction describes the pair better (log-likelihood higher by " +
                    buf + "). The reference leg should be the one that moves on its own.");
  }
  notes.push_back("The first " + std::to_string(calibration) +
                  " days calibrate the model and are excluded from the statistics; " +
                  (recal ? "the model is then re-estimated every " + std::to_string(recal) + " days on past data only."
                         : std::string("the model is not re-estimated afterwards.")));
  notes.push_back("The Deflated Sharpe Ratio assumes " + std::to_string(n_trials) +
                  " pairs were tried; it is the probability that the true Sharpe beats the best of that many lucky "
                  "guesses.");
  if (ds.synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");

  Json out = Json::object();
  out["a"] = a;
  out["b"] = b;
  out["y"] = ysym;  // the spread is y - alpha - beta x, in log prices
  out["x"] = xsym;
  Json dll = Json::object();
  dll["a_on_b"] = num(dir.ll_a_on_b);
  dll["b_on_a"] = num(dir.ll_b_on_a);
  out["direction_loglik"] = std::move(dll);
  out["stats"] = std::move(stj);
  out["equity"] = svc::series_json(dates, equity);
  out["spread_z"] = svc::series_json(dates, z);
  out["hedge_ratio"] = svc::series_json(dates, beta);
  out["position"] = svc::series_json(dates, pos);
  out["phi"] = num(phi);
  out["half_life"] = phi > 0.0 && phi < 1.0 ? num(res.spread_model.half_life()) : Json();
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace qm::app
