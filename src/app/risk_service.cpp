// POST /api/risk
//
// The portfolio is analysed as currently held: today's weights applied to the
// historical daily returns of each asset (cash earns nothing). That is the
// "historical simulation of the current portfolio" convention of risk
// systems, so the statistics describe the risk of what is held now rather
// than the record of past trading.
//
// Cost control. Filtered historical simulation needs a GARCH fit per
// re-estimation, about 15 ms (GARCH) and 25 ms (GJR) for a 500-day window.
// The rolling backtests re-estimate the GARCH parameters every 20 days, or
// less often on long histories so that each model does at most 15 fits
// (refit = max(20, ceil(days / 15))); between fits the conditional volatility
// and the standardised-residual distribution are still updated daily
// (risk::rolling_fhs_backtest). The two FHS models and the three cheap ones
// run on separate threads. On the demo data the endpoint takes well under a
// second for the default 756-day lookback and for the full history.

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "qm/app/analytics.hpp"
#include "qm/app/estimation.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"
#include "qm/risk/covariance.hpp"
#include "qm/risk/portfolio.hpp"
#include "qm/risk/var.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/performance.hpp"

namespace qm::app {

using net::ApiError;
using net::Json;
using svc::num;

namespace {

constexpr double kTradingDays = 252.0;
constexpr std::size_t kBacktestWindow = 500;
constexpr std::size_t kMinBacktestDays = 100;
constexpr std::size_t kFhsRefitDays = 20;
constexpr std::size_t kMaxFhsFits = 15;
constexpr std::size_t kRollingVolDays = 63;
constexpr std::size_t kStressWindow = 21;
constexpr std::size_t kMaxScenarios = 20;

struct ModelResult {
  const char* key;
  const char* label;
  risk::RiskEstimate est;
  std::optional<risk::RollingBacktest> bt;
  std::optional<stats::GarchFit> fit;  // the two filtered-HS models only
  std::string error;
};

// Volatility half-life in days: shocks to the conditional variance decay
// geometrically at the persistence rate alpha + gamma / 2 + beta.
double vol_half_life(double persistence) {
  return persistence > 0.0 && persistence < 1.0 ? std::log(0.5) / std::log(persistence) : std::nan("");
}

Json garch_json(const stats::GarchFit& f) {
  Json j = Json::object();
  j["omega"] = svc::num(f.params.omega);
  j["alpha"] = svc::num(f.params.alpha);
  j["beta"] = svc::num(f.params.beta);
  j["gamma"] = f.gjr ? svc::num(f.params.gamma) : Json();
  j["persistence"] = svc::num(f.params.persistence());
  j["half_life_days"] = svc::num(vol_half_life(f.params.persistence()));
  j["next_day_vol"] = svc::num(std::sqrt(f.next_sigma2 * kTradingDays));
  j["long_run_vol"] = svc::num(std::sqrt(f.params.unconditional_variance() * kTradingDays));
  j["loglik"] = svc::num(f.loglik);
  j["converged"] = f.converged;
  return j;
}

std::string pct_text(double x, int digits = 1) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.*f%%", digits, 100.0 * x);
  return buf;
}

/// Compound returns of r over windows [s, s + len), for every s.
std::vector<double> window_returns(const std::vector<double>& r, std::size_t len) {
  std::vector<double> w;
  if (r.size() < len) return w;
  w.resize(r.size() - len + 1);
  double log_sum = 0.0;
  for (std::size_t t = 0; t < r.size(); ++t) {
    log_sum += std::log1p(r[t]);
    if (t >= len) log_sum -= std::log1p(r[t - len]);
    if (t + 1 >= len) w[t + 1 - len] = std::expm1(log_sum);
  }
  return w;
}

/// The `k` worst non-overlapping windows: greedily take the worst start whose
/// window does not intersect one already taken.
std::vector<std::size_t> worst_windows(const std::vector<double>& wr, std::size_t len, std::size_t k) {
  std::vector<std::size_t> order(wr.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return wr[a] < wr[b]; });
  std::vector<std::size_t> picked;
  for (std::size_t s : order) {
    if (picked.size() >= k) break;
    bool overlaps = false;
    for (std::size_t p : picked) overlaps = overlaps || (s < p + len && p < s + len);
    if (!overlaps) picked.push_back(s);
  }
  return picked;
}

struct Scenario {
  std::string name;
  std::vector<double> shock;  // per dataset asset
  bool preset = false;
  std::string start, end;
};

/// User scenarios: keys may name a symbol, a sector or an asset class of the
/// dataset; a symbol overrides its sector, which overrides its class.
std::vector<Scenario> parse_scenarios(const Json& req, const Dataset& ds) {
  std::vector<Scenario> out;
  const Json& arr = req["scenarios"];
  if (arr.is_null()) return out;
  if (!arr.is_array()) svc::type_error("scenarios", "an array of {\"name\", \"shocks\"} objects");
  if (arr.size() > kMaxScenarios)
    svc::value_error("scenarios", "at most " + std::to_string(kMaxScenarios) + " are allowed");
  for (std::size_t k = 0; k < arr.size(); ++k) {
    const std::string path = "scenarios[" + std::to_string(k) + "]";
    const Json& s = arr.at(k);
    if (!s.is_object()) svc::type_error(path, "an object");
    Scenario sc;
    sc.name = svc::string_field(s, "name", "Scenario " + std::to_string(k + 1), 120, path);
    const Json* shocks = svc::object_field(s, "shocks", path);
    if (!shocks) throw ApiError::bad_request("missing required field '" + path + ".shocks'");
    std::vector<double> by_symbol(ds.n_assets(), std::nan("")), by_sector = by_symbol, by_class = by_symbol;
    for (const auto& [key, v] : shocks->as_object()) {
      const std::string kp = path + ".shocks." + key;
      if (!v.is_number()) svc::type_error(kp, "a number (a return, e.g. -0.3)");
      const double x = v.as_number();
      if (!(std::isfinite(x) && x >= -1.0 && x <= 10.0)) svc::value_error(kp, "must be between -1 and 10");
      bool matched = false;
      const std::string lk = svc::lower(key);
      for (std::size_t i = 0; i < ds.n_assets(); ++i) {
        const Asset& a = ds.assets[i];
        if (a.symbol == key) by_symbol[i] = x, matched = true;
        if (svc::lower(a.sector) == lk) by_sector[i] = x, matched = true;
        if (a.asset_class == lk) by_class[i] = x, matched = true;
      }
      if (!matched)
        svc::value_error(kp, "'" + key + "' is not a symbol, sector or asset class of dataset '" + ds.id + "'");
    }
    sc.shock.assign(ds.n_assets(), 0.0);
    for (std::size_t i = 0; i < ds.n_assets(); ++i) {
      if (std::isfinite(by_symbol[i]))
        sc.shock[i] = by_symbol[i];
      else if (std::isfinite(by_sector[i]))
        sc.shock[i] = by_sector[i];
      else if (std::isfinite(by_class[i]))
        sc.shock[i] = by_class[i];
    }
    out.push_back(std::move(sc));
  }
  return out;
}

/// Historical replays: for the equity and bond sleeves of the dataset (or the
/// whole dataset when it has neither), the worst 21-day stretch of their
/// equal-weight index over the full history, applied asset by asset.
std::vector<Scenario> preset_scenarios(const Dataset& ds) {
  struct Group {
    std::string title;
    std::vector<std::size_t> members;
  };
  std::vector<Group> groups;
  for (const char* cls : {"equity", "bond"}) {
    Group g{cls == std::string("equity") ? "equities" : "bonds", {}};
    for (std::size_t i = 0; i < ds.n_assets(); ++i)
      if (ds.assets[i].asset_class == cls) g.members.push_back(i);
    if (!g.members.empty()) groups.push_back(std::move(g));
  }
  if (groups.empty()) {
    Group g{"the dataset", {}};
    for (std::size_t i = 0; i < ds.n_assets(); ++i) g.members.push_back(i);
    groups.push_back(std::move(g));
  }
  std::vector<Scenario> out;
  const std::size_t T = ds.n_obs();
  if (T <= kStressWindow + 1) return out;
  for (const Group& g : groups) {
    std::vector<double> idx(T - 1, 0.0);
    for (std::size_t i : g.members)
      for (std::size_t t = 1; t < T; ++t)
        idx[t - 1] += (ds.prices[i][t] / ds.prices[i][t - 1] - 1.0) / static_cast<double>(g.members.size());
    const std::vector<double> wr = window_returns(idx, kStressWindow);
    const std::size_t s = static_cast<std::size_t>(std::min_element(wr.begin(), wr.end()) - wr.begin());
    Scenario sc;
    sc.preset = true;
    sc.start = ds.dates[s];
    sc.end = ds.dates[s + kStressWindow];
    sc.name = "Replay: worst month for " + g.title + " (" + sc.start + " to " + sc.end + ")";
    sc.shock.resize(ds.n_assets());
    for (std::size_t i = 0; i < ds.n_assets(); ++i)
      sc.shock[i] = ds.prices[i][s + kStressWindow] / ds.prices[i][s] - 1.0;
    out.push_back(std::move(sc));
  }
  return out;
}

Json backtest_json(const risk::RollingBacktest& bt) {
  const risk::CoverageTest& t = bt.test;
  Json j = Json::object();
  j["days"] = t.n;
  j["exceptions"] = t.exceptions;
  j["expected"] = num(static_cast<double>(t.n) * t.expected_rate);
  j["rate"] = num(t.observed_rate);
  j["kupiec_p"] = num(t.p_pof);
  j["christoffersen_p"] = num(t.p_ind);
  j["cc_p"] = num(t.p_cc);
  j["pass"] = t.p_cc > 0.05;
  j["avg_var"] = num(bt.var.empty() ? std::nan("") : stats::mean(bt.var));
  return j;
}

}  // namespace

Json risk_report(const Json& req, const Workspace& ws) {
  const PortfolioSelection sel = select_portfolio(req, ws);
  const Dataset& ds = *sel.dataset;
  const std::int64_t lookback = svc::int_field(req, "lookback_days", 756, 0, 100000);
  if (lookback > 0 && lookback < 60) svc::value_error("lookback_days", "must be 0 (the full history) or at least 60");
  const double conf = svc::number_field(req, "confidence", 0.99, 0.8, 0.9995);
  const auto horizon = static_cast<std::size_t>(svc::int_field(req, "horizon_days", 1, 1, 250));
  const std::string cov_method = svc::string_field(req, "cov_method", "ledoit_wolf", 32);
  if (!is_cov_method(cov_method))
    svc::value_error("cov_method", "must be one of sample, ledoit_wolf, ledoit_wolf_cc, denoised");
  std::vector<Scenario> scenarios = parse_scenarios(req, ds);
  if (svc::bool_field(req, "preset_scenarios", true))
    for (Scenario& s : preset_scenarios(ds)) scenarios.push_back(std::move(s));

  Json notes = Json::array();
  const std::size_t available = ds.n_obs() - 1;
  std::size_t n = lookback == 0 ? available : std::min<std::size_t>(static_cast<std::size_t>(lookback), available);
  if (lookback > 0 && static_cast<std::size_t>(lookback) > available)
    notes.push_back("The history requested is longer than the data; all " + std::to_string(available) +
                    " daily returns are used.");
  if (n < 50)
    svc::value_error("dataset",
                     "risk analysis needs at least 51 prices; this dataset has " + std::to_string(ds.n_obs()));
  const std::size_t first = available - n;  // index of the first price in the window
  const std::vector<double> r = sel.daily_returns(first);
  if (!(stats::stddev(r) > 0.0)) svc::value_error("portfolio", "the portfolio's returns do not vary over the window");
  const std::optional<double> value = sel.value;
  auto money = [&](double frac) { return value ? num(frac * *value) : Json(); };
  auto return_date = [&](std::size_t t) -> const std::string& { return ds.dates[first + 1 + t]; };

  // --- headline statistics -------------------------------------------------
  const stats::PerformanceSummary ps = stats::summarize(r, kTradingDays);
  Json st = Json::object();
  st["ann_return"] = num(stats::mean(r) * kTradingDays);
  st["ann_vol"] = num(ps.ann_vol);
  st["sharpe"] = num(ps.sharpe);
  st["sortino"] = num(ps.sortino);
  st["max_drawdown"] = num(ps.max_drawdown);
  st["calmar"] = num(ps.calmar);
  st["cagr"] = num(ps.cagr);
  st["psr"] = num(ps.psr);
  st["skew"] = num(ps.skew);
  st["excess_kurtosis"] = num(ps.kurtosis - 3.0);
  st["n_days"] = n;
  st["best_day"] = num(*std::max_element(r.begin(), r.end()));
  st["worst_day"] = num(*std::min_element(r.begin(), r.end()));

  // --- VaR / ES with backtests ---------------------------------------------
  std::vector<ModelResult> models = {
      {"historical", "Historical simulation", {}, std::nullopt, std::nullopt, {}},
      {"gaussian", "Gaussian", {}, std::nullopt, std::nullopt, {}},
      {"cornish_fisher", "Cornish-Fisher", {}, std::nullopt, std::nullopt, {}},
      {"fhs_garch", "Filtered HS (GARCH)", {}, std::nullopt, std::nullopt, {}},
      {"fhs_gjr", "Filtered HS (GJR-GARCH)", {}, std::nullopt, std::nullopt, {}},
  };
  const bool backtest = n >= kBacktestWindow + kMinBacktestDays;
  const std::size_t bt_days = backtest ? n - kBacktestWindow : 0;
  const std::size_t refit = std::max(kFhsRefitDays, (bt_days + kMaxFhsFits - 1) / kMaxFhsFits);
  svc::parallel_for(3, [&](std::size_t task) {
    auto run = [&](ModelResult& m, auto&& estimate, auto&& roll) {
      try {
        m.est = estimate();
        if (backtest) m.bt = roll();
      } catch (const std::exception& e) {
        m.error = e.what();
      }
    };
    if (task == 0) {
      run(
          models[0], [&] { return risk::historical_var(r, conf); },
          [&] { return risk::rolling_var_backtest(r, kBacktestWindow, conf, risk::historical_var); });
      run(
          models[1], [&] { return risk::gaussian_var(r, conf); },
          [&] { return risk::rolling_var_backtest(r, kBacktestWindow, conf, risk::gaussian_var); });
      run(
          models[2], [&] { return risk::cornish_fisher_var(r, conf); },
          [&] { return risk::rolling_var_backtest(r, kBacktestWindow, conf, risk::cornish_fisher_var); });
    } else {
      const bool gjr = task == 2;
      ModelResult& m = models[task + 2];
      run(
          m,
          [&] {
            m.fit = stats::fit_garch(r, gjr);
            return risk::filtered_historical_var(*m.fit, conf);
          },
          [&] { return risk::rolling_fhs_backtest(r, kBacktestWindow, conf, refit, gjr); });
    }
  });
  const double hscale = std::sqrt(static_cast<double>(horizon));
  Json var_list = Json::array();
  const ModelResult* recommended = nullptr;
  std::vector<std::string> rejected;
  for (const ModelResult& m : models) {
    Json mj = Json::object();
    mj["model"] = m.key;
    mj["label"] = m.label;
    const bool ok = m.error.empty() && std::isfinite(m.est.var) && std::isfinite(m.est.es);
    // Expected shortfall is never below VaR; the max() guards rounding in the parametric formulas.
    const double v = ok ? m.est.var * hscale : std::nan("");
    const double es = ok ? std::max(m.est.es, m.est.var) * hscale : std::nan("");
    mj["var"] = num(v);
    mj["es"] = num(es);
    mj["var_value"] = ok ? money(v) : Json();
    mj["es_value"] = ok ? money(es) : Json();
    mj["backtest"] = m.bt ? backtest_json(*m.bt) : Json();
    if (m.fit) mj["fit"] = garch_json(*m.fit);
    if (!m.error.empty()) mj["error"] = m.error;
    var_list.push_back(std::move(mj));
    if (!m.bt || !ok) continue;
    if (m.bt->test.p_cc <= 0.05) rejected.push_back(m.key);
    auto better = [&](const ModelResult& a, const ModelResult& b) {
      const bool pa = a.bt->test.p_cc > 0.05, pb = b.bt->test.p_cc > 0.05;
      if (pa != pb) return pa;
      // Differences under 0.01% of VaR are optimiser tolerance, and a tie
      // keeps the earlier, simpler model: GJR with a zero asymmetry term is
      // GARCH, and should not win on the fifth significant digit.
      if (pa) {
        const double ma = stats::mean(a.bt->var), mb = stats::mean(b.bt->var);
        return ma < mb * (1.0 - 1e-4);
      }
      return a.bt->test.p_cc > b.bt->test.p_cc;
    };
    if (!recommended || better(m, *recommended)) recommended = &m;
  }

  // --- risk decomposition and correlation ----------------------------------
  const math::Matrix X = asset_returns(ds, sel.assets, first, n);
  const std::vector<std::string> syms = sel.symbols();
  if (const auto c = first_constant_column(X))
    svc::value_error("portfolio", "'" + syms[*c] + "' has a constant price over the window");
  CovEstimate ce = estimate_covariance(X, cov_method);
  math::Matrix cov = ce.cov * kTradingDays;
  const std::vector<double> wt = sel.total_weights();
  const double vol_p = risk::portfolio_vol(wt, cov);
  const std::vector<double> rc = risk::risk_contributions(wt, cov);
  std::vector<std::size_t> by_rc(syms.size());
  std::iota(by_rc.begin(), by_rc.end(), std::size_t{0});
  std::stable_sort(by_rc.begin(), by_rc.end(), [&](std::size_t a, std::size_t b) { return rc[a] > rc[b]; });
  Json contributions = Json::array();
  for (std::size_t k : by_rc) {
    Json cj = Json::object();
    cj["symbol"] = syms[k];
    cj["weight"] = num(sel.weights[k]);
    cj["vol"] = num(std::sqrt(cov(k, k)));
    cj["contribution"] = num(rc[k]);
    cj["pct"] = num(vol_p > 0.0 ? rc[k] / vol_p : std::nan(""));
    contributions.push_back(std::move(cj));
  }
  const math::Matrix corr = risk::cov_to_corr(cov);
  Json matrix = Json::array();
  for (std::size_t i = 0; i < corr.rows(); ++i) {
    std::vector<double> row(corr.cols());
    for (std::size_t j = 0; j < corr.cols(); ++j) row[j] = i == j ? 1.0 : std::clamp(corr(i, j), -1.0, 1.0);
    matrix.push_back(svc::num_array(row));
  }
  Json correlation = Json::object();
  correlation["symbols"] = Json(syms);
  correlation["matrix"] = std::move(matrix);
  correlation["method"] = cov_method;
  correlation["shrinkage"] = ce.shrinkage ? num(*ce.shrinkage) : Json();

  // --- charts ---------------------------------------------------------------
  std::vector<std::string> eq_dates(ds.dates.begin() + static_cast<std::ptrdiff_t>(first), ds.dates.end());
  std::vector<double> equity(n + 1), drawdown(n + 1);
  equity[0] = value.value_or(1.0);
  double peak = equity[0];
  drawdown[0] = 0.0;
  for (std::size_t t = 0; t < n; ++t) {
    equity[t + 1] = equity[t] * (1.0 + r[t]);
    peak = std::max(peak, equity[t + 1]);
    drawdown[t + 1] = equity[t + 1] / peak - 1.0;
  }
  std::vector<std::string> rv_dates;
  std::vector<double> rolling_vol;
  for (std::size_t t = kRollingVolDays; t <= n; ++t) {
    const std::vector<double> win(r.begin() + static_cast<std::ptrdiff_t>(t - kRollingVolDays),
                                  r.begin() + static_cast<std::ptrdiff_t>(t));
    rolling_vol.push_back(stats::stddev(win) * std::sqrt(kTradingDays));
    rv_dates.push_back(return_date(t - 1));
  }

  // --- stress ---------------------------------------------------------------
  Json worst_days = Json::array();
  {
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), std::size_t{0});
    const std::size_t k = std::min<std::size_t>(5, n);
    std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(k), order.end(),
                      [&](std::size_t a, std::size_t b) { return r[a] < r[b]; });
    for (std::size_t i = 0; i < k; ++i) {
      Json d = Json::object();
      d["date"] = return_date(order[i]);
      d["return"] = num(r[order[i]]);
      d["value"] = money(r[order[i]]);
      worst_days.push_back(std::move(d));
    }
  }
  Json worst_win = Json::array();
  {
    const std::vector<double> wr = window_returns(r, kStressWindow);
    for (std::size_t s : worst_windows(wr, kStressWindow, 5)) {
      Json w = Json::object();
      w["start"] = ds.dates[first + s];
      w["end"] = ds.dates[first + s + kStressWindow];
      w["return"] = num(wr[s]);
      w["value"] = money(wr[s]);
      worst_win.push_back(std::move(w));
    }
  }
  Json scen = Json::array();
  for (const Scenario& sc : scenarios) {
    double total = 0.0;
    Json by = Json::object();
    for (std::size_t k = 0; k < sel.assets.size(); ++k) {
      const double shock = sc.shock[sel.assets[k]];
      if (shock == 0.0) continue;
      total += wt[k] * shock;
      by[syms[k]] = num(wt[k] * shock);
    }
    Json sj = Json::object();
    sj["name"] = sc.name;
    sj["return"] = num(total);
    sj["value"] = money(total);
    sj["by_symbol"] = std::move(by);
    sj["preset"] = sc.preset;
    if (sc.preset) {
      sj["start"] = sc.start;
      sj["end"] = sc.end;
    }
    scen.push_back(std::move(sj));
  }
  Json stress = Json::object();
  stress["worst_days"] = std::move(worst_days);
  stress["worst_windows"] = std::move(worst_win);
  stress["scenarios"] = std::move(scen);

  // --- notes ----------------------------------------------------------------
  if (ds.synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");
  if (!value) notes.push_back("The portfolio was given as weights, so currency amounts are not available.");
  if (horizon > 1)
    notes.push_back("VaR and ES are scaled from one day to " + std::to_string(horizon) +
                    " days by the square root of time, which assumes independent daily returns; the backtests are "
                    "of the one-day forecasts.");
  if (backtest) {
    notes.push_back("Backtests forecast each of the last " + std::to_string(bt_days) +
                    " days from the previous 500; GARCH parameters are re-estimated every " + std::to_string(refit) +
                    " days.");
    if (!rejected.empty()) {
      std::string list;
      for (const std::string& m : rejected) list += (list.empty() ? "" : ", ") + m;
      notes.push_back("Rejected by the conditional-coverage test at 5%: " + list + ".");
    }
    if (recommended)
      notes.push_back(std::string("Recommended model: ") + recommended->label +
                      (recommended->bt->test.p_cc > 0.05 ? " (passes its backtest with the lowest average VaR)."
                                                         : " (no model passes; this one comes closest)."));
  } else {
    notes.push_back("The VaR backtests need at least " + std::to_string(kBacktestWindow + kMinBacktestDays) +
                    " daily returns; choose a longer history to run them.");
  }
  if (const ModelResult &g = models[3], &j = models[4]; g.fit && j.fit) {
    // A likelihood-ratio statistic for gamma = 0 has a boundary null: half
    // chi-square(0), half chi-square(1), so the 5% critical value is 2.71.
    const double lr = 2.0 * (j.fit->loglik - g.fit->loglik);
    const double gamma = j.fit->params.gamma;
    const double alpha = j.fit->params.alpha;
    if (gamma < 1e-4)
      notes.push_back("GJR-GARCH found no sign that falls raise volatility more than rises (its asymmetry term is "
                      "zero), so it reduces to GARCH and the two give the same estimate.");
    else
      notes.push_back(std::string("GJR-GARCH: ") +
                      (alpha < 1e-3 ? "only falls raise next-day variance; rises of the same size barely move it"
                                    : "a fall raises next-day variance " + svc::grouped(1.0 + gamma / alpha, 1) +
                                          " times as much as a rise of the same size") +
                      (lr > 2.71 ? " (significant at 5%, likelihood ratio " + svc::grouped(lr, 1) + ")."
                                 : ", but the improvement in fit is not significant at 5%."));
    // With a tiny reaction term beta is barely identified, and with a short
    // half-life the forecast is the long-run level within days; either way the
    // useful statement is that clustering is weak, not a half-life.
    const stats::GarchParams& gp = g.fit->params;
    const double hl = vol_half_life(gp.persistence());
    if (gp.alpha < 0.02 || !(hl >= 5.0))
      notes.push_back("Volatility clustering is weak over this window (GARCH persistence " +
                      svc::grouped(gp.persistence(), 3) +
                      "): shocks to volatility fade within days, so the forecast stays near the long-run level of " +
                      pct_text(std::sqrt(gp.unconditional_variance() * kTradingDays)) + " a year.");
    else
      notes.push_back("Volatility shocks fade with a half-life of about " + svc::grouped(hl, 0) +
                      " trading days (GARCH persistence " + svc::grouped(gp.persistence(), 3) + ").");
  }
  if (const double dd = ps.max_drawdown; dd > 0.0)
    notes.push_back("The worst peak-to-trough fall over the window was " + pct_text(dd) + ".");

  Json weights = Json::object();
  for (std::size_t k = 0; k < syms.size(); ++k) weights[syms[k]] = num(sel.weights[k]);
  Json out = Json::object();
  out["as_of"] = ds.dates.back();
  out["value"] = value ? num(*value) : Json();
  out["weights"] = std::move(weights);
  out["cash_weight"] = num(sel.cash_weight);
  out["stats"] = std::move(st);
  out["var"] = std::move(var_list);
  out["recommended_model"] = recommended ? Json(recommended->key) : Json();
  out["confidence"] = conf;
  out["horizon_days"] = horizon;
  out["ex_ante_vol"] = num(vol_p);
  out["risk_contributions"] = std::move(contributions);
  out["correlation"] = std::move(correlation);
  out["equity"] = svc::series_json(eq_dates, equity);
  out["drawdown"] = svc::series_json(eq_dates, drawdown);
  out["rolling_vol"] = svc::series_json(rv_dates, rolling_vol);
  out["stress"] = std::move(stress);
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace qm::app
