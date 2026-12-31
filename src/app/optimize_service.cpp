// POST /api/optimize
//
// Seven allocation rules, each estimated on the trailing `lookback_days` of
// daily returns and evaluated three ways: ex-ante risk on today's estimate, a
// walk-forward backtest, and the trades that move the current portfolio to the
// target.
//
// Walk-forward protocol: at the close before each rebalance day the
// covariance is re-estimated on the trailing window only (no look-ahead), new
// target weights are set, and costs of cost_bps per unit of traded notional
// are charged on the rebalance day. Between rebalances the weights drift with
// prices (buy and hold), so turnover is measured against the drifted
// portfolio, as it would be in an account. Turnover is reported one-way
// (half the sum of absolute weight changes) and annualised; the initial
// purchase is charged but not counted as turnover. The covariance and all
// seven targets for every rebalance date are independent, so they are
// computed in parallel; only the cheap drift simulation is sequential.

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "qm/app/analytics.hpp"
#include "qm/app/estimation.hpp"
#include "qm/app/portfolio_math.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"
#include "qm/risk/portfolio.hpp"
#include "qm/stats/descriptive.hpp"
#include "qm/stats/performance.hpp"

namespace qm::app {

using math::Matrix;
using math::Vector;
using net::ApiError;
using net::Json;
using svc::num;

namespace {

constexpr double kTradingDays = 252.0;
constexpr std::size_t kMinOosDays = 63;

enum class Method { equal, inverse_vol, min_variance, min_variance_long_only, risk_parity, hrp, max_diversification };

struct MethodInfo {
  Method method;
  const char* key;
  const char* label;
  bool capped;  // max_weight applies
};

constexpr MethodInfo kMethods[] = {
    {Method::equal, "equal", "Equal weight", false},
    {Method::inverse_vol, "inverse_vol", "Inverse volatility", false},
    {Method::min_variance, "min_variance", "Minimum variance", false},
    {Method::min_variance_long_only, "min_variance_long_only", "Minimum variance (long-only)", true},
    {Method::risk_parity, "risk_parity", "Equal risk contribution", true},
    {Method::hrp, "hrp", "Hierarchical risk parity", true},
    {Method::max_diversification, "max_diversification", "Maximum diversification", true},
};

Vector allocate(Method m, const Matrix& cov, double cap) {
  const std::size_t n = cov.rows();
  switch (m) {
    case Method::equal:
      return Vector(n, 1.0 / static_cast<double>(n));
    case Method::inverse_vol:
      return risk::inverse_volatility(cov);
    case Method::min_variance:
      return risk::min_variance(cov);
    case Method::min_variance_long_only:
      return min_variance_capped(cov, cap);
    case Method::risk_parity:
      return cap_weights(risk::risk_parity(cov), cap);
    case Method::hrp:
      return cap_weights(risk::hierarchical_risk_parity(cov).weights, cap);
    case Method::max_diversification:
      return cap_weights(max_diversification(cov), cap);
  }
  return {};
}

struct Backtest {
  std::vector<double> returns;  // net daily returns over the out-of-sample period
  double turnover = 0.0;        // annualised one-way
};

/// Buy-and-hold drift between rebalances; `targets[k]` applies from return
/// day start + k * every.
Backtest simulate(const Matrix& R, std::size_t start, std::size_t every, const std::vector<Vector>& targets,
                  double cost) {
  const std::size_t T = R.rows(), n = R.cols();
  Backtest bt;
  bt.returns.reserve(T - start);
  Vector w(n, 0.0);
  double one_way = 0.0;
  for (std::size_t t = start; t < T; ++t) {
    double charge = 0.0;
    if ((t - start) % every == 0) {
      const Vector& target = targets[(t - start) / every];
      double traded = 0.0;
      for (std::size_t i = 0; i < n; ++i) traded += std::fabs(target[i] - w[i]);
      if (t > start) one_way += 0.5 * traded;
      charge = cost * traded;
      w = target;
    }
    double rp = 0.0;
    for (std::size_t i = 0; i < n; ++i) rp += w[i] * R(t, i);
    bt.returns.push_back(rp - charge);
    const double growth = 1.0 + rp;
    if (growth > 1e-12)
      for (std::size_t i = 0; i < n; ++i) w[i] = w[i] * (1.0 + R(t, i)) / growth;
  }
  const double years = static_cast<double>(bt.returns.size()) / kTradingDays;
  bt.turnover = years > 0.0 ? one_way / years : 0.0;
  return bt;
}

struct Current {
  std::vector<double> shares;  // per dataset asset
  double cash = 0.0;
  bool present = false;
};

Current read_current(const Json& req, const Workspace& ws, const Dataset& ds) {
  Current c;
  c.shares.assign(ds.n_assets(), 0.0);
  const Json* cur = svc::object_field(req, "current");
  if (!cur) return c;
  std::vector<Holding> holdings;
  const Json* pid = cur->find("portfolio");
  if (pid && !pid->is_null()) {
    if (!pid->is_string()) svc::type_error("current.portfolio", "a portfolio id (string)");
    const auto p = ws.portfolio(pid->as_string());
    if (!p) throw ApiError::not_found("field 'current.portfolio': portfolio '" + pid->as_string() + "' not found");
    if (p->dataset != ds.id)
      svc::value_error("current.portfolio",
                       "portfolio '" + p->name + "' is priced from dataset '" + p->dataset + "', not '" + ds.id + "'");
    holdings = p->holdings;
    c.cash = p->cash;
  } else {
    const Json& hs = (*cur)["holdings"];
    if (hs.is_null()) throw ApiError::bad_request("field 'current' needs 'portfolio' or 'holdings'");
    holdings = parse_holdings(hs, ds, "current.holdings");
    c.cash = svc::number_field(*cur, "cash", 0.0, 0.0, 1e15, "current");
  }
  for (const Holding& h : holdings) c.shares[*ds.find(h.symbol)] += h.shares;
  c.present = true;
  return c;
}

}  // namespace

Json optimize_report(const Json& req, const Workspace& ws) {
  const auto ds_ptr = require_dataset(ws, svc::required_string(req, "dataset", 64), "dataset");
  const Dataset& ds = *ds_ptr;
  const std::vector<std::size_t> assets = resolve_symbols(ds, svc::string_list(req, "symbols"), "symbols");
  const std::size_t N = assets.size();
  if (N < 2) svc::value_error("symbols", "at least two symbols are needed");
  const auto lookback = static_cast<std::size_t>(svc::int_field(req, "lookback_days", 504, 60, 10000));
  const std::string cov_method = svc::string_field(req, "cov_method", "ledoit_wolf", 32);
  if (!is_cov_method(cov_method))
    svc::value_error("cov_method", "must be one of sample, ledoit_wolf, ledoit_wolf_cc, denoised");
  std::vector<const MethodInfo*> methods;
  {
    const std::vector<std::string> names = svc::string_list(req, "methods");
    if (names.empty())
      for (const MethodInfo& m : kMethods) methods.push_back(&m);
    for (std::size_t k = 0; k < names.size(); ++k) {
      const MethodInfo* found = nullptr;
      for (const MethodInfo& m : kMethods)
        if (names[k] == m.key) found = &m;
      if (!found)
        svc::value_error("methods[" + std::to_string(k) + "]",
                         "unknown method '" + names[k] +
                             "' (use equal, inverse_vol, min_variance, min_variance_long_only, risk_parity, hrp, "
                             "max_diversification)");
      if (std::find(methods.begin(), methods.end(), found) == methods.end()) methods.push_back(found);
    }
  }
  const double cap = svc::number_field(req, "max_weight", 1.0, 1e-6, 1.0);
  if (cap * static_cast<double>(N) < 1.0 - 1e-9)
    svc::value_error("max_weight",
                     "must be at least 1/" + std::to_string(N) + " for " + std::to_string(N) + " symbols");
  const auto every = static_cast<std::size_t>(svc::int_field(req, "rebalance_days", 21, 1, 252));
  const double cost_bps = svc::number_field(req, "cost_bps", 5.0, 0.0, 1000.0);
  const std::optional<double> value_in = svc::optional_number(req, "value", 0.0, 1e15);
  const bool invest_cash = svc::bool_field(req, "invest_cash", false);
  const Current current = read_current(req, ws, ds);

  const std::size_t Tr = ds.n_obs() - 1;
  if (Tr < 60) svc::value_error("dataset", "at least 61 prices are needed");
  const std::size_t L = std::min(lookback, Tr);
  const Matrix R = asset_returns(ds, assets, 0, Tr);
  std::vector<std::string> syms;
  for (std::size_t i : assets) syms.push_back(ds.assets[i].symbol);
  Json notes = Json::array();
  if (L < lookback)
    notes.push_back("The estimation window is longer than the history; all " + std::to_string(L) + " days are used.");

  auto window = [&](std::size_t end) {  // returns rows [end - L, end)
    Matrix X(L, N);
    for (std::size_t t = 0; t < L; ++t)
      for (std::size_t i = 0; i < N; ++i) X(t, i) = R(end - L + t, i);
    return X;
  };
  const Matrix X_now = window(Tr);
  if (const auto c = first_constant_column(X_now))
    svc::value_error("symbols", "'" + syms[*c] + "' has a constant price over the lookback window");

  // --- today's targets and ex-ante risk -------------------------------------
  const CovEstimate ce_now = estimate_covariance(X_now, cov_method);
  const Matrix cov_ann = ce_now.cov * kTradingDays;
  std::vector<Vector> w_now(methods.size());
  std::vector<std::string> errors(methods.size());
  for (std::size_t m = 0; m < methods.size(); ++m) {
    try {
      w_now[m] = allocate(methods[m]->method, ce_now.cov, cap);
      for (double v : w_now[m])
        if (!std::isfinite(v)) throw std::runtime_error("the optimiser did not converge");
    } catch (const std::exception& e) {
      errors[m] = e.what();
    }
  }

  // --- walk-forward targets (parallel over rebalance dates) -----------------
  const bool backtest = Tr >= L + kMinOosDays;
  std::vector<std::vector<Vector>> targets(methods.size());
  std::size_t n_rebal = 0;
  if (backtest) {
    n_rebal = (Tr - L + every - 1) / every;
    for (auto& t : targets) t.assign(n_rebal, Vector());
    svc::parallel_for(n_rebal, [&](std::size_t k) {
      const std::size_t end = L + k * every;
      const Matrix X = window(end);
      const std::optional<std::size_t> flat = first_constant_column(X);
      const CovEstimate ce = flat ? CovEstimate{} : estimate_covariance(X, cov_method);
      for (std::size_t m = 0; m < methods.size(); ++m) {
        Vector w;
        if (!flat && errors[m].empty()) {
          try {
            w = allocate(methods[m]->method, ce.cov, cap);
          } catch (const std::exception&) {
            w.clear();
          }
        }
        bool ok = w.size() == N;
        for (double v : w) ok = ok && std::isfinite(v);
        targets[m][k] = ok ? std::move(w) : Vector(N, 1.0 / static_cast<double>(N));  // fall back to 1/N
      }
    });
  } else {
    notes.push_back("The history is too short for a walk-forward backtest with a " + std::to_string(L) +
                    "-day estimation window, so backtests are omitted.");
  }

  // --- the portfolio to trade from ------------------------------------------
  double held_value = 0.0;
  for (std::size_t i = 0; i < ds.n_assets(); ++i) held_value += current.shares[i] * ds.last_price(i);
  const double total_value = held_value + current.cash;
  // The amount the target weights apply to: the invested part of the current
  // account (all of it with invest_cash, or when it holds only cash), else `value`.
  std::optional<double> trade_value;
  if (current.present) trade_value = invest_cash || held_value <= 0.0 ? total_value : held_value;
  if (!(trade_value.value_or(0.0) > 0.0)) trade_value.reset();
  if (!trade_value && value_in && *value_in > 0.0) trade_value = value_in;
  const double equity_start = trade_value.value_or(1.0);
  const double cost = cost_bps * 1e-4;

  Json out_methods = Json::array();
  for (std::size_t m = 0; m < methods.size(); ++m) {
    const MethodInfo& info = *methods[m];
    Json mj = Json::object();
    mj["method"] = info.key;
    mj["label"] = info.label;
    if (!errors[m].empty()) {
      mj["error"] = errors[m];
      for (const char* k : {"weights", "ex_ante_vol", "risk_pct", "effective_n", "diversification_ratio", "max_weight",
                            "backtest", "est_cost"})
        mj[k] = Json();
      mj["trades"] = Json::array();
      out_methods.push_back(std::move(mj));
      continue;
    }
    const Vector& w = w_now[m];
    const double vol = risk::portfolio_vol(w, cov_ann);
    const Vector rc = risk::risk_contributions(w, cov_ann);
    Json weights = Json::object(), risk_pct = Json::object();
    for (std::size_t i = 0; i < N; ++i) {
      weights[syms[i]] = num(w[i]);
      risk_pct[syms[i]] = num(vol > 0.0 ? rc[i] / vol : std::nan(""));
    }
    mj["weights"] = std::move(weights);
    mj["ex_ante_vol"] = num(vol);
    mj["risk_pct"] = std::move(risk_pct);
    mj["effective_n"] = num(effective_n(w));
    mj["diversification_ratio"] = num(diversification_ratio(w, cov_ann));
    mj["max_weight"] = num(*std::max_element(w.begin(), w.end()));

    if (backtest) {
      const Backtest bt = simulate(R, L, every, targets[m], cost);
      const stats::PerformanceSummary ps = stats::summarize(bt.returns, kTradingDays);
      std::vector<std::string> dates;
      std::vector<double> equity;
      dates.reserve(bt.returns.size() + 1);
      equity.reserve(bt.returns.size() + 1);
      dates.push_back(ds.dates[L]);
      equity.push_back(equity_start);
      for (std::size_t t = 0; t < bt.returns.size(); ++t) {
        dates.push_back(ds.dates[L + t + 1]);
        equity.push_back(equity.back() * (1.0 + bt.returns[t]));
      }
      Json bj = Json::object();
      bj["ann_return"] = num(stats::mean(bt.returns) * kTradingDays);
      bj["ann_vol"] = num(ps.ann_vol);
      bj["sharpe"] = num(ps.sharpe);
      bj["max_drawdown"] = num(ps.max_drawdown);
      bj["turnover"] = num(bt.turnover);
      bj["psr"] = num(ps.psr);
      bj["cagr"] = num(ps.cagr);
      bj["equity"] = svc::series_json(dates, equity);
      mj["backtest"] = std::move(bj);
    } else {
      mj["backtest"] = Json();
    }

    // Trades from the current portfolio (or from cash) to the target.
    Json trades = Json::array();
    double traded = 0.0;
    if (trade_value) {
      struct Trade {
        std::size_t asset;
        double shares, notional, from_w, to_w;
      };
      std::vector<Trade> list;
      std::vector<double> target(ds.n_assets(), 0.0);
      for (std::size_t i = 0; i < N; ++i) target[assets[i]] = w[i];
      for (std::size_t a = 0; a < ds.n_assets(); ++a) {
        const double price = ds.last_price(a);
        const double now = current.shares[a];
        const double want = std::round(target[a] * *trade_value / price);
        const double delta = want - now;
        if (std::fabs(delta) < 1e-9) continue;
        list.push_back({a, delta, delta * price, now * price / *trade_value, target[a]});
        traded += std::fabs(delta * price);
      }
      std::sort(list.begin(), list.end(),
                [](const Trade& x, const Trade& y) { return std::fabs(x.notional) > std::fabs(y.notional); });
      for (const Trade& t : list) {
        Json tj = Json::object();
        tj["symbol"] = ds.assets[t.asset].symbol;
        tj["shares"] = num(t.shares);
        tj["notional"] = num(t.notional);
        tj["from_weight"] = num(t.from_w);
        tj["to_weight"] = num(t.to_w);
        trades.push_back(std::move(tj));
      }
    }
    mj["trades"] = std::move(trades);
    mj["est_cost"] = trade_value ? num(traded * cost) : Json();
    out_methods.push_back(std::move(mj));
  }

  if (ds.synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");
  if (backtest)
    notes.push_back("Walk-forward: weights are re-estimated every " + std::to_string(every) +
                    " trading days on the previous " + std::to_string(L) + " days only, " + std::to_string(n_rebal) +
                    " times, with costs of " + std::to_string(static_cast<long>(std::lround(cost_bps))) +
                    " bp per unit traded.");
  if (cap < 1.0)
    notes.push_back(
        "The largest-weight limit applies to the long-only methods. Minimum variance (long-only) solves the "
        "capped problem exactly; the others are capped and the excess is spread over the other assets in "
        "proportion.");
  for (const MethodInfo* m : methods)
    if (m->method == Method::min_variance)
      notes.push_back(
          "Unconstrained minimum variance may short assets and has the lowest ex-ante volatility by "
          "construction; its out-of-sample record is usually less impressive.");
  if (current.present) {
    bool outside = false;
    for (std::size_t a = 0; a < ds.n_assets(); ++a)
      outside = outside || (current.shares[a] > 0 && std::find(assets.begin(), assets.end(), a) == assets.end());
    if (outside) notes.push_back("Holdings outside the optimised symbols are sold in the trade lists.");
    if (!invest_cash && current.cash > 0 && held_value > 0)
      notes.push_back("Cash is left as it is: the trades rebalance only the invested part of the portfolio.");
  }
  if (!trade_value) notes.push_back("No current portfolio or value was given, so no trades are listed.");

  Json out = Json::object();
  out["as_of"] = ds.dates.back();
  out["symbols"] = Json(syms);
  out["cov_method"] = cov_method;
  out["lookback_days"] = L;
  out["shrinkage"] = ce_now.shrinkage ? num(*ce_now.shrinkage) : Json();
  out["methods"] = std::move(out_methods);
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace qm::app
