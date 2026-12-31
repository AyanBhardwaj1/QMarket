// POST /api/lab/run and GET /api/lab/rules: the strategy lab.
//
// A run backtests one systematic rule (qm/statarb/rules.hpp) over a grid of
// up to 200 parameter configurations on a dataset's daily closes, then asks
// how much of the best result is luck.
//
// Protocol. Each configuration's weights are decided at the close of day t
// from prices up to t and earn day t + 1 (statarb::backtest_weights), with
// cost_bps charged on every change of weight. All configurations are scored
// over the same days: the test starts on the first day every configuration
// in the grid has the history its rule needs (the longest warm-up), or later
// when lookback_days asks for a shorter test, and every configuration starts
// from cash on that day, so each pays its first purchase. Cash earns nothing
// and borrowing costs nothing.
//
// Diagnostics, on the T x N matrix of daily test returns:
//  * the probability of backtest overfitting by CSCV (stats::cscv; Bailey,
//    Borwein, López de Prado & Zhu 2017) with the distribution of the logit
//    lambda, the regression of out-of-sample on in-sample Sharpe ratio of the
//    in-sample winners (performance degradation) and the share of splits in
//    which the winner lost money out of sample;
//  * the Deflated Sharpe Ratio (Bailey & López de Prado 2014) of the
//    configuration with the best Sharpe ratio over the whole test, with N
//    trials and the observed variance of the N (per-day) Sharpe ratios;
//  * a benchmark: the same symbols bought in equal amounts on the first test
//    day and held (buy and hold, weights drifting with prices), charged the
//    same cost for that purchase. For volatility targeting the base
//    portfolio itself (constant weights, unscaled) is reported as well.
// The best, median and benchmark Sharpe ratios get 95% stationary-bootstrap
// intervals (1,000 resamples, mean block 20 days, fixed seed). The best
// configuration's interval ignores that it was selected; the Deflated Sharpe
// Ratio does not.
//
// Cost control: the configurations are independent and run in parallel; CSCV
// costs O(N S) per split after one O(T N) pass. On the demo universe a run
// of 200 configurations takes well under a second.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "qm/app/analytics.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"
#include "qm/statarb/backtest.hpp"
#include "qm/statarb/rules.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/overfitting.hpp"
#include "qm/stats/performance.hpp"

namespace qm::app {

using math::Matrix;
using math::Vector;
using net::ApiError;
using net::Json;
using svc::num;

namespace {

constexpr double kTradingDays = 252.0;
constexpr std::size_t kMaxConfigs = 200;
constexpr std::size_t kMaxSymbols = 100;
constexpr std::size_t kMinTestDays = 60;
constexpr std::size_t kMinBlockDays = 20;
constexpr std::int64_t kDefaultBlocks = 16;
constexpr std::size_t kMaxScatterPoints = 500;
constexpr std::size_t kHistogramBins = 20;
constexpr std::size_t kBootstrapDraws = 1000;
constexpr double kBootstrapBlock = 20.0;
constexpr std::uint64_t kBootstrapSeed = 20170401;

enum class Rule { ts_momentum, ma_crossover, xs_momentum, reversal, vol_target };
enum class Kind { integer, number, boolean };

struct Param {
  const char* key;
  const char* label;  // as shown in the interface; lower-cased in prose
  const char* unit;   // "days", "fraction", "multiple" or nullptr (a switch)
  Kind kind;
  double lo, hi, def;
  std::vector<double> preset;
  const char* help;
};

struct RuleInfo {
  Rule rule;
  const char* key;
  const char* label;
  const char* source;
  const char* summary;
  std::size_t min_symbols;
  std::size_t heat_x, heat_y;  // preferred heat-map axes (indices into params)
  std::vector<Param> params;
};

const std::vector<RuleInfo>& rule_table() {
  static const std::vector<RuleInfo> table = {
      {Rule::ts_momentum,
       "ts_momentum",
       "Time-series momentum",
       "Moskowitz, Ooi & Pedersen (2012)",
       "Each asset is held long after a rise over the lookback and short after a fall, sized so that it "
       "would swing by the volatility target, then the assets are averaged.",
       1,
       0,
       1,
       {{"lookback", "Lookback", "days", Kind::integer, 5, 1000, 252, {21, 42, 63, 126, 189, 252, 378, 504},
         "Days of past return that decide long or short."},
        {"vol_target", "Volatility target", "fraction", Kind::number, 0.01, 1.0, 0.40, {0.05, 0.10, 0.20, 0.40},
         "Annual volatility each asset is scaled to."},
        {"leverage_cap", "Leverage cap", "multiple", Kind::number, 0.1, 10.0, 2.0, {2.0},
         "Largest position in one asset, as a multiple of its equal share of capital."}}},
      {Rule::ma_crossover,
       "ma_crossover",
       "Moving-average crossover",
       "Brock, Lakonishok & LeBaron (1992)",
       "Each asset gets an equal share of capital while its fast moving average is above its slow one, and "
       "is in cash otherwise.",
       1,
       0,
       1,
       {{"fast", "Fast window", "days", Kind::integer, 1, 500, 50, {1, 5, 10, 20, 40},
         "Days in the short moving average; 1 uses the price itself."},
        {"slow", "Slow window", "days", Kind::integer, 2, 1000, 200, {50, 100, 150, 200, 250},
         "Days in the long moving average; must be longer than the fast window."}}},
      {Rule::xs_momentum,
       "xs_momentum",
       "Cross-sectional momentum",
       "Jegadeesh & Titman (1993)",
       "At each rebalance the assets that rose most over the formation period are bought; long-short also "
       "sells the ones that rose least.",
       2,
       0,
       2,
       {{"formation", "Formation period", "days", Kind::integer, 5, 1000, 252, {63, 126, 189, 252},
         "Days of past return used to rank the assets."},
        {"skip", "Skip", "days", Kind::integer, 0, 100, 21, {0, 21},
         "Most recent days left out of the ranking return."},
        {"top_fraction", "Top fraction", "fraction", Kind::number, 0.05, 1.0, 0.25, {0.25, 0.5},
         "Share of the assets held in each leg."},
        {"long_short", "Long-short", nullptr, Kind::boolean, 0, 1, 0, {0, 1},
         "Also sell the weakest assets short, with half of capital in each leg."},
        {"rebalance", "Rebalance every", "days", Kind::integer, 1, 252, 21, {21}, "Days between rebalances."}}},
      {Rule::reversal,
       "reversal",
       "Short-term reversal",
       "Lehmann (1990); Lo & MacKinlay (1990)",
       "At each rebalance the assets that fell most over the formation period are bought and the ones that "
       "rose most are sold short, half of capital in each leg.",
       2,
       0,
       1,
       {{"formation", "Formation period", "days", Kind::integer, 1, 252, 5, {1, 2, 3, 5, 10, 21},
         "Days of past return used to rank the assets."},
        {"top_fraction", "Top fraction", "fraction", Kind::number, 0.05, 0.5, 0.25, {0.1, 0.25, 0.5},
         "Share of the assets held in each leg."},
        {"rebalance", "Rebalance every", "days", Kind::integer, 1, 63, 5, {1, 5, 21}, "Days between rebalances."}}},
      {Rule::vol_target,
       "vol_target",
       "Volatility targeting",
       "Moreira & Muir (2017)",
       "A base portfolio is scaled up when its recent volatility is low and down when it is high, aiming at "
       "a constant volatility; the rest is cash.",
       1,
       0,
       1,
       {{"halflife", "Volatility half-life", "days", Kind::number, 2, 500, 21, {5, 10, 21, 42, 63, 126},
         "How quickly the volatility estimate forgets old returns."},
        {"vol_target", "Volatility target", "fraction", Kind::number, 0.01, 1.0, 0.10, {0.06, 0.08, 0.10, 0.12, 0.15},
         "Annual volatility the portfolio aims at."},
        {"leverage_cap", "Leverage cap", "multiple", Kind::number, 0.1, 10.0, 2.0, {2.0},
         "Largest multiple of the base portfolio held."}}},
  };
  return table;
}

const RuleInfo* find_rule(const std::string& key) {
  for (const RuleInfo& r : rule_table())
    if (key == r.key) return &r;
  return nullptr;
}

std::string rule_list() {
  std::string s;
  for (const RuleInfo& r : rule_table()) s += (s.empty() ? "" : ", ") + std::string(r.key);
  return s;
}

std::size_t as_days(double v) { return static_cast<std::size_t>(std::llround(v)); }

/// Configurations a rule cannot run: a fast average that is not faster.
bool admissible(const RuleInfo& ri, const std::vector<double>& v) {
  return ri.rule != Rule::ma_crossover || v[0] < v[1];
}

std::size_t warmup_of(const RuleInfo& ri, const std::vector<double>& v) {
  switch (ri.rule) {
    case Rule::ts_momentum: {
      statarb::TsMomentumConfig c;
      c.lookback = as_days(v[0]);
      return c.warmup();
    }
    case Rule::ma_crossover: {
      statarb::MaCrossoverConfig c;
      c.slow = as_days(v[1]);
      return c.warmup();
    }
    case Rule::xs_momentum: {
      statarb::XsMomentumConfig c;
      c.formation = as_days(v[0]);
      c.skip = as_days(v[1]);
      return c.warmup();
    }
    case Rule::reversal: {
      statarb::ReversalConfig c;
      c.formation = as_days(v[0]);
      return c.warmup();
    }
    case Rule::vol_target: {
      statarb::VolTargetConfig c;
      c.halflife = v[0];
      return c.warmup();
    }
  }
  return 0;
}

Matrix weights_of(const RuleInfo& ri, const std::vector<double>& v, const Matrix& P, const Vector& base) {
  switch (ri.rule) {
    case Rule::ts_momentum: {
      statarb::TsMomentumConfig c;
      c.lookback = as_days(v[0]);
      c.vol_target = v[1];
      c.leverage_cap = v[2];
      c.periods_per_year = kTradingDays;
      return statarb::ts_momentum_weights(P, c);
    }
    case Rule::ma_crossover: {
      statarb::MaCrossoverConfig c;
      c.fast = as_days(v[0]);
      c.slow = as_days(v[1]);
      return statarb::ma_crossover_weights(P, c);
    }
    case Rule::xs_momentum: {
      statarb::XsMomentumConfig c;
      c.formation = as_days(v[0]);
      c.skip = as_days(v[1]);
      c.top_fraction = v[2];
      c.long_short = v[3] != 0.0;
      c.rebalance = as_days(v[4]);
      return statarb::xs_momentum_weights(P, c);
    }
    case Rule::reversal: {
      statarb::ReversalConfig c;
      c.formation = as_days(v[0]);
      c.top_fraction = v[1];
      c.rebalance = as_days(v[2]);
      return statarb::reversal_weights(P, c);
    }
    case Rule::vol_target: {
      statarb::VolTargetConfig c;
      c.halflife = v[0];
      c.vol_target = v[1];
      c.leverage_cap = v[2];
      c.periods_per_year = kTradingDays;
      return statarb::vol_target_weights(P, base, c);
    }
  }
  return {};
}

// --- grid parsing -------------------------------------------------------------

double grid_value(const Param& p, const Json& v, const std::string& path) {
  if (p.kind == Kind::boolean) {
    if (v.is_bool()) return v.as_bool() ? 1.0 : 0.0;
    if (v.is_number() && (v.as_number() == 0.0 || v.as_number() == 1.0)) return v.as_number();
    svc::type_error(path, "true or false");
  }
  if (!v.is_number()) svc::type_error(path, p.kind == Kind::integer ? "an integer" : "a number");
  const double x = v.as_number();
  if (!std::isfinite(x)) svc::value_error(path, "must be a finite number");
  if (p.kind == Kind::integer && x != std::floor(x)) svc::type_error(path, "an integer");
  if (x < p.lo || x > p.hi) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "must be between %g and %g", p.lo, p.hi);
    svc::value_error(path, buf);
  }
  return x;
}

/// One list of values per parameter, in the rule's parameter order. Missing
/// parameters take their default (or, with no grid at all, their preset).
std::vector<std::vector<double>> parse_grid(const Json& req, const RuleInfo& ri) {
  std::vector<std::vector<double>> lists(ri.params.size());
  const Json* grid = svc::object_field(req, "grid");
  if (!grid) {
    for (std::size_t k = 0; k < ri.params.size(); ++k) lists[k] = ri.params[k].preset;
    return lists;
  }
  for (const auto& [key, val] : grid->as_object()) {
    const std::string path = "grid." + key;
    std::size_t k = 0;
    while (k < ri.params.size() && key != ri.params[k].key) ++k;
    if (k == ri.params.size()) {
      std::string names;
      for (const Param& p : ri.params) names += (names.empty() ? "" : ", ") + std::string(p.key);
      svc::value_error(path, "'" + key + "' is not a parameter of " + ri.key + " (use " + names + ")");
    }
    const Param& p = ri.params[k];
    std::vector<double>& out = lists[k];
    if (val.is_array()) {
      if (val.size() == 0) svc::value_error(path, "needs at least one value");
      if (val.size() > kMaxConfigs) throw ApiError::bad_request("field '" + path + "': at most 200 values");
      for (std::size_t i = 0; i < val.size(); ++i) {
        const std::string ip = path + "[" + std::to_string(i) + "]";
        const double x = grid_value(p, val.at(i), ip);
        if (std::find(out.begin(), out.end(), x) != out.end()) svc::value_error(ip, "duplicate value");
        out.push_back(x);
      }
    } else if (!val.is_null()) {
      out.push_back(grid_value(p, val, path));
    }
  }
  for (std::size_t k = 0; k < ri.params.size(); ++k)
    if (lists[k].empty()) lists[k].push_back(ri.params[k].def);
  return lists;
}

// --- prose ----------------------------------------------------------------------

std::string fmt(const char* f, double x) {
  char buf[64];
  std::snprintf(buf, sizeof buf, f, std::fabs(x));
  const bool negative = x < 0.0 && std::strtod(buf, nullptr) != 0.0;
  return (negative ? "\u2212" : "") + std::string(buf);  // a true minus sign, as the interface prints
}
std::string pct(double x, int digits = 0) {
  char buf[48];
  std::snprintf(buf, sizeof buf, "%.*f%%", digits, 100.0 * x);
  return buf;
}
/// Spearman rank correlation, with tied values given their mean rank; NaN
/// when either series is constant.
double rank_correlation(const std::vector<double>& a, const std::vector<double>& b) {
  const std::size_t n = a.size();
  const auto ranks = [n](const std::vector<double>& v) {
    std::vector<std::size_t> idx(n);
    for (std::size_t i = 0; i < n; ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](std::size_t x, std::size_t y) { return v[x] < v[y]; });
    std::vector<double> r(n);
    for (std::size_t i = 0; i < n;) {
      std::size_t j = i;
      while (j + 1 < n && v[idx[j + 1]] == v[idx[i]]) ++j;
      for (std::size_t k = i; k <= j; ++k) r[idx[k]] = 0.5 * static_cast<double>(i + j);
      i = j + 1;
    }
    return r;
  };
  const std::vector<double> ra = ranks(a), rb = ranks(b);
  const double m = 0.5 * static_cast<double>(n - 1);
  double sab = 0.0, saa = 0.0, sbb = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    sab += (ra[i] - m) * (rb[i] - m);
    saa += (ra[i] - m) * (ra[i] - m);
    sbb += (rb[i] - m) * (rb[i] - m);
  }
  return saa > 0.0 && sbb > 0.0 ? sab / std::sqrt(saa * sbb) : std::nan("");
}
std::string lower_first(std::string s) {
  if (!s.empty() && s[0] >= 'A' && s[0] <= 'Z') s[0] = static_cast<char>(s[0] - 'A' + 'a');
  return s;
}
std::string value_text(const Param& p, double x) {
  if (p.kind == Kind::boolean) return x != 0.0 ? "long-short" : "long only";
  const std::string u = p.unit ? p.unit : "";
  const std::string name = lower_first(p.label) + " ";
  const int digits = x == std::floor(x) ? 0 : 1;
  if (u == "fraction") return name + pct(x, std::fabs(x * 100.0 - std::round(x * 100.0)) > 1e-9 ? 1 : 0);
  if (u == "days") return name + svc::grouped(x, digits) + (x == 1.0 ? " day" : " days");
  return name + svc::grouped(x, digits);
}
/// "fast window 20 days, slow window 150 days": the parameters that vary in the grid.
std::string describe(const RuleInfo& ri, const std::vector<double>& v, const std::vector<std::vector<double>>& lists) {
  std::string s;
  bool any = false;
  for (const auto& l : lists) any = any || l.size() > 1;
  for (std::size_t k = 0; k < ri.params.size(); ++k) {
    if (any && lists[k].size() < 2) continue;
    s += (s.empty() ? "" : ", ") + value_text(ri.params[k], v[k]);
  }
  return s;
}

Json param_value(const Param& p, double x) { return p.kind == Kind::boolean ? Json(x != 0.0) : num(x); }

Json params_json(const RuleInfo& ri, const std::vector<double>& v) {
  Json o = Json::object();
  for (std::size_t k = 0; k < ri.params.size(); ++k) o[ri.params[k].key] = param_value(ri.params[k], v[k]);
  return o;
}

// --- results --------------------------------------------------------------------

struct Run {
  std::vector<double> params;
  Vector ret;  // test-period daily returns
  double sharpe = 0, ann_return = 0, ann_vol = 0, max_drawdown = 0, turnover = 0, total_cost = 0;
};

/// Statistics of a test-period return series; turnover is one-way and annualised.
void score(Run& r, double turnover_sum) {
  const double years = static_cast<double>(r.ret.size()) / kTradingDays;
  r.sharpe = stats::sharpe_ratio(r.ret, kTradingDays);
  r.ann_return = stats::mean(r.ret) * kTradingDays;
  r.ann_vol = stats::stddev(r.ret) * std::sqrt(kTradingDays);
  r.max_drawdown = stats::max_drawdown(r.ret).max_drawdown;
  r.turnover = years > 0.0 ? 0.5 * turnover_sum / years : 0.0;
}

Json block_json(const Run& r, const std::vector<std::string>& dates, const stats::BootstrapCI& ci,
                std::optional<double> dsr) {
  Json st = Json::object();
  st["sharpe"] = num(r.sharpe);
  st["sharpe_ci"] = Json::array();
  st["sharpe_ci"].push_back(num(ci.lower));
  st["sharpe_ci"].push_back(num(ci.upper));
  st["psr"] = num(stats::probabilistic_sharpe(r.ret, 0.0));
  st["dsr"] = dsr ? num(*dsr) : Json();
  st["ann_return"] = num(r.ann_return);
  st["ann_vol"] = num(r.ann_vol);
  st["cagr"] = num(stats::cagr(r.ret, kTradingDays));
  st["max_drawdown"] = num(r.max_drawdown);
  st["turnover"] = num(r.turnover);
  st["total_cost"] = num(r.total_cost);
  std::vector<double> equity(r.ret.size() + 1, 1.0);
  for (std::size_t t = 0; t < r.ret.size(); ++t) equity[t + 1] = equity[t] * (1.0 + r.ret[t]);
  Json out = Json::object();
  out["stats"] = std::move(st);
  out["equity"] = svc::series_json(dates, equity);
  return out;
}

struct Verdict {
  const char* level;
  std::string title, text;
};

Verdict verdict(const stats::CscvResult& c, bool alike) {
  const bool ties = std::any_of(c.lambda.begin(), c.lambda.end(), [](double x) { return x == 0.0; });
  const std::string where = ties ? "at or below the median" : "below the median";
  const std::string share = pct(c.pbo);
  const std::string luck =
      alike ? " The configurations performed almost alike, so which one looked best was mostly luck." : "";
  if (c.pbo >= 0.5)
    return {"bad", "Probably overfit",
            "In " + share + " of splits the configuration that looked best in-sample was " + where +
                " out of sample: this result is probably overfit." + luck};
  if (c.pbo >= 0.2)
    return {"warn", "Some sign of overfitting",
            "In " + share + " of splits the configuration that looked best in-sample was " + where +
                " out of sample. The ranking carries some information, but the best backtest overstates what to "
                "expect." + luck};
  std::string text = "In only " + share + " of splits was the configuration that looked best in-sample " + where +
                     " out of sample: picking by backtest found configurations that stayed good out of sample.";
  if (c.prob_oos_loss >= 0.25)
    text += " Even so, the in-sample winner lost money out of sample in " + pct(c.prob_oos_loss) + " of splits.";
  return {"good", "The ranking held up out of sample", text};
}

}  // namespace

Json lab_rules_catalog() {
  Json rules = Json::array();
  for (const RuleInfo& ri : rule_table()) {
    Json params = Json::array();
    for (const Param& p : ri.params) {
      Json pj = Json::object();
      pj["key"] = p.key;
      pj["label"] = p.label;
      pj["unit"] = p.unit ? Json(p.unit) : Json();
      pj["type"] = p.kind == Kind::integer ? "integer" : p.kind == Kind::number ? "number" : "boolean";
      pj["min"] = p.kind == Kind::boolean ? Json() : num(p.lo);
      pj["max"] = p.kind == Kind::boolean ? Json() : num(p.hi);
      pj["default"] = param_value(p, p.def);
      Json preset = Json::array();
      for (double x : p.preset) preset.push_back(param_value(p, x));
      pj["preset"] = std::move(preset);
      pj["help"] = p.help;
      params.push_back(std::move(pj));
    }
    Json rj = Json::object();
    rj["rule"] = ri.key;
    rj["label"] = ri.label;
    rj["source"] = ri.source;
    rj["summary"] = ri.summary;
    rj["min_symbols"] = ri.min_symbols;
    rj["uses_base"] = ri.rule == Rule::vol_target;
    rj["params"] = std::move(params);
    rj["heatmap"] = Json::object({{"x", ri.params[ri.heat_x].key}, {"y", ri.params[ri.heat_y].key}});
    rules.push_back(std::move(rj));
  }
  Json limits = Json::object();
  limits["max_configs"] = kMaxConfigs;
  limits["min_blocks"] = 2;
  limits["max_blocks"] = 20;
  limits["default_blocks"] = kDefaultBlocks;
  limits["min_block_days"] = kMinBlockDays;
  limits["min_test_days"] = kMinTestDays;
  limits["max_symbols"] = kMaxSymbols;
  Json out = Json::object();
  out["rules"] = std::move(rules);
  out["limits"] = std::move(limits);
  return out;
}

Json lab_run_report(const Json& req, const Workspace& ws) {
  const auto ds_ptr = require_dataset(ws, svc::required_string(req, "dataset", 64), "dataset");
  const Dataset& ds = *ds_ptr;
  const std::string rule_key = svc::required_string(req, "rule", 32);
  const RuleInfo* rip = find_rule(rule_key);
  if (!rip) svc::value_error("rule", "unknown rule '" + rule_key + "' (use " + rule_list() + ")");
  const RuleInfo& ri = *rip;
  const bool scales_base = ri.rule == Rule::vol_target;

  // --- universe -------------------------------------------------------------
  const std::vector<std::string> sym_req = svc::string_list(req, "symbols");
  const Json* base_req = svc::object_field(req, "base");
  std::vector<std::size_t> assets;
  Vector base;
  std::string base_name;
  if (base_req && !scales_base) svc::value_error("base", "only the vol_target rule scales a base portfolio");
  if (base_req) {
    if (!sym_req.empty()) svc::value_error("symbols", "the base portfolio sets the symbols; give one or the other");
    Json b = *base_req;
    bool named = false;
    for (const char* k : {"portfolio", "weights", "holdings"})
      if (const Json* x = b.find(k); x && !x->is_null()) named = true;
    if (!named) throw ApiError::bad_request("field 'base' needs 'portfolio' or 'weights'");
    const Json* pid = b.find("portfolio");
    if (const Json* bd = b.find("dataset"); bd && !bd->is_null() && (!bd->is_string() || bd->as_string() != ds.id))
      svc::value_error("base.dataset", "must be the request's dataset '" + ds.id + "' or left out");
    if (!pid || pid->is_null()) b["dataset"] = ds.id;
    const PortfolioSelection sel = select_portfolio(b, ws, "base");
    if (sel.dataset->id != ds.id)
      svc::value_error("base.portfolio", "portfolio '" + sel.name + "' is priced from dataset '" + sel.dataset->id +
                                             "', not '" + ds.id + "'");
    assets = sel.assets;
    base = sel.total_weights();
    base_name = sel.name.empty() ? "the weights given" : "the " + sel.name;
  } else {
    assets = resolve_symbols(ds, sym_req, "symbols");
    if (scales_base) {
      base.assign(assets.size(), 1.0 / static_cast<double>(std::max<std::size_t>(assets.size(), 1)));
      base_name = "equal weights";
    }
  }
  const std::size_t n = assets.size();
  if (n < ri.min_symbols)
    svc::value_error("symbols", std::string(ri.label) + " ranks assets against each other and needs at least two");
  if (n == 0) svc::value_error("symbols", "at least one symbol is needed");
  if (n > kMaxSymbols)
    svc::value_error("symbols", "at most " + std::to_string(kMaxSymbols) + " symbols can be tested at once");

  // --- grid and settings ----------------------------------------------------
  const std::vector<std::vector<double>> lists = parse_grid(req, ri);
  std::size_t product = 1;
  for (const auto& l : lists) product *= l.size();
  if (product > kMaxConfigs)
    throw ApiError::bad_request("field 'grid': " + std::to_string(product) + " configurations; at most " +
                                std::to_string(kMaxConfigs) + " can be run at once");
  const double cost_bps = svc::number_field(req, "cost_bps", 5.0, 0.0, 1000.0);
  const std::int64_t lookback = svc::int_field(req, "lookback_days", 0, 0, 100000);
  if (lookback > 0 && static_cast<std::size_t>(lookback) < kMinTestDays)
    svc::value_error("lookback_days", "must be 0 (the full history) or at least " + std::to_string(kMinTestDays));
  const std::int64_t blocks_in = svc::int_field(req, "cscv_blocks", kDefaultBlocks, 2, 20);
  if (blocks_in % 2 != 0) svc::value_error("cscv_blocks", "must be even");
  const auto S = static_cast<std::size_t>(blocks_in);

  std::vector<Run> runs;
  std::size_t skipped = 0;
  {
    std::vector<std::size_t> idx(lists.size(), 0);
    for (std::size_t c = 0; c < product; ++c) {
      std::vector<double> v(lists.size());
      for (std::size_t k = 0; k < lists.size(); ++k) v[k] = lists[k][idx[k]];
      if (admissible(ri, v)) {
        Run r;
        r.params = std::move(v);
        runs.push_back(std::move(r));
      } else {
        ++skipped;
      }
      for (std::size_t k = lists.size(); k-- > 0;) {  // the last parameter varies fastest
        if (++idx[k] < lists[k].size()) break;
        idx[k] = 0;
      }
    }
  }
  if (runs.empty())
    svc::value_error("grid", "no configuration can run: the fast window must be shorter than the slow window");
  const std::size_t N = runs.size();

  // Heat-map axes: requested, else the parameters with the most values.
  std::optional<std::size_t> hx, hy;
  if (const Json* hm = svc::object_field(req, "heatmap")) {
    auto axis = [&](const char* key) -> std::optional<std::size_t> {
      const std::string name = svc::string_field(*hm, key, "", 32, "heatmap");
      if (name.empty()) return std::nullopt;
      for (std::size_t k = 0; k < ri.params.size(); ++k)
        if (name == ri.params[k].key) return k;
      svc::value_error(std::string("heatmap.") + key, "'" + name + "' is not a parameter of " + ri.key);
    };
    hx = axis("x");
    hy = axis("y");
    if (hx && hy && *hx == *hy) svc::value_error("heatmap.y", "must differ from heatmap.x");
    if (!hx && hy) svc::value_error("heatmap.x", "is needed with heatmap.y");
  } else {
    std::vector<std::size_t> pref{ri.heat_x, ri.heat_y};
    for (std::size_t k = 0; k < ri.params.size(); ++k)
      if (k != ri.heat_x && k != ri.heat_y) pref.push_back(k);
    std::stable_sort(pref.begin(), pref.end(),
                     [&](std::size_t a, std::size_t b) { return lists[a].size() > lists[b].size(); });
    if (lists[pref[0]].size() > 1) hx = pref[0];
    if (pref.size() > 1 && lists[pref[1]].size() > 1) hy = pref[1];
  }

  // --- the common test window -------------------------------------------------
  const std::size_t T = ds.n_obs();
  std::size_t warm = 0;
  for (const Run& r : runs) warm = std::max(warm, warmup_of(ri, r.params));
  if (T < warm + kMinTestDays + 1)
    svc::value_error("grid", "the longest warm-up (" + svc::grouped(static_cast<double>(warm)) +
                                 " days) leaves fewer than " + std::to_string(kMinTestDays) +
                                 " days to test in a dataset of " + svc::grouped(static_cast<double>(T)) +
                                 " prices; use shorter windows or a longer history");
  std::size_t s = warm;
  bool lookback_capped = false;
  if (lookback > 0) {
    if (static_cast<std::size_t>(lookback) <= T - 1 - warm) s = T - 1 - static_cast<std::size_t>(lookback);
    else lookback_capped = true;
  }
  const std::size_t days = T - 1 - s;
  const bool run_cscv = N >= 2;
  if (run_cscv && days / S < kMinBlockDays)
    svc::value_error("cscv_blocks", "the " + svc::grouped(static_cast<double>(days)) + " test days give blocks of " +
                                        std::to_string(days / S) + " days; at least " + std::to_string(kMinBlockDays) +
                                        " days per block are needed: use fewer blocks or a longer history");

  Matrix P(T, n);
  for (std::size_t k = 0; k < n; ++k)
    for (std::size_t t = 0; t < T; ++t) P(t, k) = ds.prices[assets[k]][t];
  const Matrix R = statarb::price_returns(P);
  const double c = cost_bps * 1e-4;

  // --- every configuration, in parallel ---------------------------------------
  auto run_weights = [&](Run& r, Matrix W) {
    for (std::size_t t = 0; t < s; ++t)
      for (std::size_t i = 0; i < n; ++i) W(t, i) = 0.0;  // every configuration starts from cash on day s
    const statarb::BacktestResult bt = statarb::backtest_weights(R, W, cost_bps);
    r.ret.assign(bt.returns.begin() + static_cast<std::ptrdiff_t>(s), bt.returns.end());
    double traded = 0.0;
    for (std::size_t t = s; t + 1 < T; ++t) {
      r.total_cost += c * bt.turnover[t];
      if (t > s) traded += bt.turnover[t];  // the first purchase is charged but not counted as turnover
    }
    score(r, traded);
  };
  try {
    svc::parallel_for(N, [&](std::size_t j) { run_weights(runs[j], weights_of(ri, runs[j].params, P, base)); });
  } catch (const std::invalid_argument& e) {
    svc::value_error("grid", std::string("a configuration could not be run: ") + e.what());
  }

  // Benchmark: equal amounts bought on day s and held.
  Run bench;
  {
    bench.ret.resize(days);
    double prev = 1.0;
    for (std::size_t t = s + 1; t < T; ++t) {
      double v = 0.0;
      for (std::size_t i = 0; i < n; ++i) v += P(t, i) / P(s, i);
      v /= static_cast<double>(n);
      bench.ret[t - s - 1] = v / prev - 1.0;
      prev = v;
    }
    bench.ret[0] -= c;  // the purchase, one unit of capital traded
    bench.total_cost = c;
    score(bench, 0.0);
  }
  std::optional<Run> base_run;
  if (scales_base) {
    Matrix W(T, n);
    for (std::size_t t = 0; t < T; ++t)
      for (std::size_t i = 0; i < n; ++i) W(t, i) = base[i];
    base_run.emplace();
    run_weights(*base_run, std::move(W));
  }

  // --- selection, deflation, CSCV ---------------------------------------------
  std::vector<std::size_t> by_sharpe(N);
  std::iota(by_sharpe.begin(), by_sharpe.end(), std::size_t{0});
  std::stable_sort(by_sharpe.begin(), by_sharpe.end(),
                   [&](std::size_t a, std::size_t b) { return runs[a].sharpe < runs[b].sharpe; });
  std::size_t best = 0;
  for (std::size_t j = 1; j < N; ++j)
    if (runs[j].sharpe > runs[best].sharpe) best = j;
  const std::size_t median = by_sharpe[(N - 1) / 2];

  std::vector<double> daily_sr(N);
  for (std::size_t j = 0; j < N; ++j) daily_sr[j] = runs[j].sharpe / std::sqrt(kTradingDays);
  const double var_sr = N >= 2 ? stats::variance(daily_sr) : 0.0;
  const double dsr = stats::deflated_sharpe(runs[best].ret, N, var_sr > 0.0 ? var_sr : -1.0);
  const double sr_hurdle = N >= 2 && var_sr > 0.0 ? stats::expected_max_sharpe(N, var_sr) * std::sqrt(kTradingDays)
                                                  : std::nan("");

  std::optional<stats::CscvResult> cv;
  std::vector<stats::BootstrapCI> cis(base_run ? 4 : 3);
  const Run* boot_of[] = {&runs[best], &runs[median], &bench, base_run ? &*base_run : nullptr};
  svc::parallel_for(cis.size() + (run_cscv ? 1 : 0), [&](std::size_t k) {
    if (k == cis.size()) {
      Matrix M(days, N);
      for (std::size_t j = 0; j < N; ++j)
        for (std::size_t t = 0; t < days; ++t) M(t, j) = runs[j].ret[t];
      cv = stats::cscv(M, S, kTradingDays);
      return;
    }
    const auto sharpe = [](const std::vector<double>& r) { return stats::sharpe_ratio(r, kTradingDays); };
    cis[k] = stats::stationary_bootstrap_ci(boot_of[k]->ret, sharpe, kBootstrapDraws, kBootstrapBlock, 0.95,
                                            kBootstrapSeed);
  });

  // --- response ----------------------------------------------------------------
  std::vector<std::string> dates(ds.dates.begin() + static_cast<std::ptrdiff_t>(s), ds.dates.end());
  Json grid_out = Json::object();
  for (std::size_t k = 0; k < ri.params.size(); ++k) {
    Json a = Json::array();
    for (double x : lists[k]) a.push_back(param_value(ri.params[k], x));
    grid_out[ri.params[k].key] = std::move(a);
  }
  Json configs = Json::array();
  for (std::size_t j = 0; j < N; ++j) {
    const Run& r = runs[j];
    Json cj = Json::object();
    cj["id"] = j;
    cj["params"] = params_json(ri, r.params);
    cj["sharpe"] = num(r.sharpe);
    cj["ann_return"] = num(r.ann_return);
    cj["ann_vol"] = num(r.ann_vol);
    cj["max_drawdown"] = num(r.max_drawdown);
    cj["turnover"] = num(r.turnover);
    configs.push_back(std::move(cj));
  }
  auto config_block = [&](std::size_t j, const stats::BootstrapCI& ci, std::optional<double> d) {
    Json b = block_json(runs[j], dates, ci, d);
    b["id"] = j;
    b["params"] = params_json(ri, runs[j].params);
    return b;
  };

  Json heat;
  if (hx) {
    const std::vector<double>& xv = lists[*hx];
    const std::vector<double> yv = hy ? lists[*hy] : std::vector<double>{};
    const std::size_t rows = hy ? yv.size() : 1;
    std::vector<std::vector<double>> sum(rows, std::vector<double>(xv.size(), 0.0));
    std::vector<std::vector<std::size_t>> cnt(rows, std::vector<std::size_t>(xv.size(), 0));
    for (const Run& r : runs) {
      const auto ix = static_cast<std::size_t>(std::find(xv.begin(), xv.end(), r.params[*hx]) - xv.begin());
      const auto iy = hy ? static_cast<std::size_t>(std::find(yv.begin(), yv.end(), r.params[*hy]) - yv.begin()) : 0;
      sum[iy][ix] += r.sharpe;
      ++cnt[iy][ix];
    }
    Json matrix = Json::array(), counts = Json::array();
    std::size_t most = 0;
    for (std::size_t i = 0; i < rows; ++i) {
      std::vector<double> row(xv.size());
      Json crow = Json::array();
      for (std::size_t k = 0; k < xv.size(); ++k) {
        row[k] = cnt[i][k] ? sum[i][k] / static_cast<double>(cnt[i][k]) : std::nan("");
        crow.push_back(cnt[i][k]);
        most = std::max(most, cnt[i][k]);
      }
      matrix.push_back(svc::num_array(row));
      counts.push_back(std::move(crow));
    }
    Json xs = Json::array(), ys = Json::array();
    for (double x : xv) xs.push_back(param_value(ri.params[*hx], x));
    for (double y : yv) ys.push_back(param_value(ri.params[*hy], y));
    heat = Json::object();
    heat["x"] = ri.params[*hx].key;
    heat["y"] = hy ? Json(ri.params[*hy].key) : Json();
    heat["x_values"] = std::move(xs);
    heat["y_values"] = std::move(ys);
    heat["sharpe"] = std::move(matrix);
    heat["counts"] = std::move(counts);
    heat["aggregate"] = most > 1 ? "mean" : "single";
  }

  // Configurations that differ by less than one Sharpe ratio's own sampling
  // error (about sqrt(252 / days), annualised) are statistically alike.
  const double sharpe_range = runs[by_sharpe.back()].sharpe - runs[by_sharpe.front()].sharpe;
  const double sharpe_se = std::sqrt(kTradingDays / static_cast<double>(days));
  const bool alike = N >= 2 && sharpe_range < sharpe_se;

  Json pbo;
  if (cv) {
    const stats::LambdaHistogram hist = stats::lambda_histogram(cv->lambda, N, kHistogramBins);
    Json hj = Json::object();
    hj["edges"] = svc::num_array(hist.edges);
    hj["counts"] = Json(hist.counts);
    Json is = Json::array(), oos = Json::array();
    const std::size_t m = cv->n_splits, keep = std::min(m, kMaxScatterPoints);
    for (std::size_t k = 0; k < keep; ++k) {
      const std::size_t i = keep == m ? k : k * m / keep;
      is.push_back(num(cv->is_sharpe[i]));
      oos.push_back(num(cv->oos_sharpe[i]));
    }
    std::vector<std::size_t> wins(N, 0);
    for (std::size_t w : cv->winner) ++wins[w];
    std::vector<std::size_t> order(N);
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return wins[a] > wins[b]; });
    Json top = Json::array();
    for (std::size_t k = 0; k < std::min<std::size_t>(5, N) && wins[order[k]] > 0; ++k)
      top.push_back(Json::object(
          {{"id", order[k]}, {"share", static_cast<double>(wins[order[k]]) / static_cast<double>(m)}}));
    const Verdict vd = verdict(*cv, alike);
    pbo = Json::object();
    pbo["value"] = num(cv->pbo);
    pbo["n_splits"] = m;
    pbo["blocks"] = S;
    pbo["block_days"] = cv->block_size;
    pbo["days_dropped"] = cv->rows_dropped;
    pbo["lambda_histogram"] = std::move(hj);
    pbo["degradation"] =
        Json::object({{"slope", num(cv->slope)}, {"intercept", num(cv->intercept)}, {"r2", num(cv->r2)}});
    pbo["points"] = Json::object({{"is", std::move(is)}, {"oos", std::move(oos)}});
    pbo["prob_oos_loss"] = num(cv->prob_oos_loss);
    pbo["top_winners"] = std::move(top);
    pbo["verdict"] = Json::object({{"level", vd.level}, {"title", vd.title}, {"text", vd.text}});
  }

  // --- notes ---------------------------------------------------------------------
  std::vector<std::string> syms;
  for (std::size_t i : assets) syms.push_back(ds.assets[i].symbol);
  Json notes = Json::array();
  const Run& b = runs[best];
  const Run& md = runs[median];
  const std::string days_text = svc::grouped(static_cast<double>(days));
  {
    const std::string from_cash = s == warm && warm > 0
                                      ? " after the " + svc::grouped(static_cast<double>(warm)) + " days of history " +
                                            (N == 1 ? "the rule needs." : "the longest warm-up needs.")
                                      : ".";
    notes.push_back((N == 1 ? "The configuration is tested over " + days_text + " days, "
                            : "All " + svc::grouped(static_cast<double>(N)) + " configurations are tested over the same " +
                                  days_text + " days, ") +
                    dates.front() + " to " + dates.back() + (N == 1 ? ", starting from cash" : ", each starting from cash") +
                    from_cash);
  }
  if (lookback_capped)
    notes.push_back("The test period requested is longer than the history left after the warm-up, so all " +
                    days_text + " days are used.");
  if (skipped)
    notes.push_back(svc::grouped(static_cast<double>(skipped)) + (skipped == 1 ? " combination was" : " combinations were") +
                    " skipped because the fast window was not shorter than the slow window.");
  if (scales_base)
    notes.push_back("The base portfolio is " + base_name + " (" + std::to_string(n) + (n == 1 ? " asset" : " assets") +
                    "): its weights are scaled up or down every day and the rest is cash.");
  if (cv) {
    notes.push_back("For the overfitting test the " + days_text + " days are cut into " + std::to_string(S) +
                    " blocks of " + std::to_string(cv->block_size) + " days, and all " +
                    svc::grouped(static_cast<double>(cv->n_splits)) +
                    " ways of choosing half of the blocks as the in-sample period are tried" +
                    (cv->rows_dropped ? " (the first " + std::to_string(cv->rows_dropped) +
                                            " days are left out so the blocks are of equal length)."
                                      : "."));
    if (std::isfinite(cv->slope)) {
      const double sl = cv->slope;
      if (sl < 0.0)
        notes.push_back("Across splits, each extra 1.0 of in-sample Sharpe ratio for the winner went with " +
                        fmt("%.2f", -sl) + " less out of sample (slope " + fmt("%.2f", sl) +
                        "): a strong in-sample result did not predict a strong out-of-sample one.");
      else
        notes.push_back("Across splits, each extra 1.0 of in-sample Sharpe ratio for the winner went with about " +
                        fmt("%.2f", sl) + " more out of sample (slope " + fmt("%.2f", sl) + ").");
    }
    notes.push_back("The in-sample winner lost money out of sample in " + pct(cv->prob_oos_loss) + " of splits.");
    if (alike)
      notes.push_back("All Sharpe ratios lie within " + fmt("%.2f", sharpe_range) + " of each other, less than the ±" +
                      fmt("%.2f", sharpe_se) + " uncertainty of any one of them over this history: the choice among "
                      "these configurations matters little, and their ranking is mostly noise.");
  } else {
    notes.push_back("The overfitting test needs at least two configurations; give more than one value for a parameter.");
  }
  if (N >= 2)
    notes.push_back("The best configuration (" + describe(ri, b.params, lists) + ") had a Sharpe ratio of " +
                    fmt("%.2f", b.sharpe) + ". Allowing for the " + std::to_string(N) +
                    " configurations tried, the chance that its true Sharpe ratio is above zero is " + pct(dsr) +
                    " (the deflated Sharpe ratio); judged on its own it would be " +
                    pct(stats::probabilistic_sharpe(b.ret, 0.0)) + ".");
  // The deflation reads every difference between configurations as luck. When
  // the no-skill hurdle is above the best result, say so, and say when costs
  // explain much of the spread, as they do for rules that trade daily.
  if (N >= 2 && std::isfinite(sr_hurdle) && sr_hurdle > b.sharpe) {
    std::string note = "The Sharpe ratios range from " + fmt("%.2f", runs[by_sharpe.front()].sharpe) + " to " +
                       fmt("%.2f", b.sharpe) + ". With that much spread across " + std::to_string(N) +
                       " configurations, the best would be expected to reach " + fmt("%.2f", sr_hurdle) +
                       " by luck alone, so the deflated figure is low. The deflation treats every difference "
                       "between configurations as luck: where they differ for a known reason it is too strict, "
                       "and the overfitting probability is the better guide.";
    if (cost_bps > 0.0) {
      std::vector<double> sh(N), to(N);
      for (std::size_t j = 0; j < N; ++j) {
        sh[j] = runs[j].sharpe;
        to[j] = runs[j].turnover;
      }
      const double rho = rank_correlation(sh, to);
      if (std::isfinite(rho) && rho <= -0.5)
        note += " Here much of the spread follows trading costs: the configurations that trade most have the "
                "lowest Sharpe ratios (rank correlation " + fmt("%.2f", rho) + " between Sharpe ratio and turnover).";
    }
    notes.push_back(std::move(note));
  }
  if (N == 1)
    notes.push_back("The configuration had a Sharpe ratio of " + fmt("%.2f", b.sharpe) +
                    "; the chance that its true Sharpe ratio is above zero is " + pct(dsr) +
                    " (the probabilistic Sharpe ratio).");
  notes.push_back((n == 1 ? "Holding " + syms[0] : "Holding the " + std::to_string(n) + " assets in equal amounts") +
                  " from the first test day had a Sharpe ratio of " + fmt("%.2f", bench.sharpe) + ", against " +
                  fmt("%.2f", b.sharpe) +
                  (N >= 2 ? " for the best configuration and " + fmt("%.2f", md.sharpe) + " for the median one."
                          : " for the configuration."));
  if (base_run)
    notes.push_back("The base portfolio held at constant weights without scaling had a Sharpe ratio of " +
                    fmt("%.2f", base_run->sharpe) + " and a volatility of " + pct(base_run->ann_vol, 1) + " a year.");
  {
    const double years = static_cast<double>(days) / kTradingDays;
    notes.push_back("Costs of " + svc::grouped(cost_bps, cost_bps == std::floor(cost_bps) ? 0 : 1) +
                    " bp are charged on every change of weight. The " + std::string(N == 1 ? "" : "best ") +
                    "configuration traded " +
                    fmt("%.1f", b.turnover) + " times its capital a year (one way), and costs took " +
                    pct(b.total_cost / years, 2) + " a year from its return.");
  }
  bool levered = ri.rule == Rule::ts_momentum || ri.rule == Rule::reversal;
  if (ri.rule == Rule::xs_momentum)
    for (double x : lists[3]) levered = levered || x != 0.0;
  if (ri.rule == Rule::vol_target)
    for (double x : lists[2]) levered = levered || x > 1.0;
  if (levered)
    notes.push_back("Cash earns nothing and borrowing or shorting costs nothing, so leveraged and short positions "
                    "look slightly better than they would in an account.");
  if (ds.synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");

  Json out = Json::object();
  out["dataset"] = ds.id;
  out["rule"] = ri.key;
  out["label"] = ri.label;
  out["source"] = ri.source;
  out["symbols"] = Json(syms);
  out["start"] = dates.front();
  out["end"] = dates.back();
  out["days"] = days;
  out["warmup_days"] = warm;
  out["cost_bps"] = num(cost_bps);
  out["grid"] = std::move(grid_out);
  out["n_configs"] = N;
  out["skipped"] = skipped;
  out["configs"] = std::move(configs);
  out["best"] = config_block(best, cis[0], dsr);
  out["median"] = config_block(median, cis[1], std::nullopt);
  out["benchmark"] = block_json(bench, dates, cis[2], std::nullopt);
  if (base_run) {
    Json bj = block_json(*base_run, dates, cis[3], std::nullopt);
    Json w = Json::object();
    for (std::size_t i = 0; i < n; ++i) w[syms[i]] = num(base[i]);
    bj["weights"] = std::move(w);
    out["base"] = std::move(bj);
  }
  out["deflation"] = Json::object({{"n_trials", N},
                                   {"sharpe_variance", num(var_sr * kTradingDays)},
                                   {"expected_max_sharpe", num(sr_hurdle)},
                                   {"dsr", num(dsr)}});
  out["heatmap"] = std::move(heat);
  out["pbo"] = std::move(pbo);
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace qm::app
