#include "qm/app/selection.hpp"

#include <cmath>
#include <set>

#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

using net::ApiError;
using net::Json;

std::vector<std::string> PortfolioSelection::symbols() const {
  std::vector<std::string> s;
  s.reserve(assets.size());
  for (std::size_t i : assets) s.push_back(dataset->assets[i].symbol);
  return s;
}

std::vector<double> PortfolioSelection::total_weights() const {
  std::vector<double> w(weights);
  for (double& v : w) v *= 1.0 - cash_weight;
  return w;
}

std::vector<double> PortfolioSelection::daily_returns(std::size_t first) const {
  const std::size_t T = dataset->n_obs();
  std::vector<double> r;
  if (first + 1 >= T) return r;
  r.assign(T - 1 - first, 0.0);
  const double invested = 1.0 - cash_weight;
  for (std::size_t k = 0; k < assets.size(); ++k) {
    const std::vector<double>& p = dataset->prices[assets[k]];
    const double w = invested * weights[k];
    for (std::size_t t = first + 1; t < T; ++t) r[t - 1 - first] += w * (p[t] / p[t - 1] - 1.0);
  }
  return r;
}

std::shared_ptr<const Dataset> require_dataset(const Workspace& ws, const std::string& id, std::string_view field) {
  auto ds = ws.dataset(id);
  if (!ds) throw ApiError::not_found("field '" + std::string(field) + "': dataset '" + id + "' not found");
  return ds;
}

std::vector<Holding> parse_holdings(const Json& holdings, const Dataset& ds, std::string_view path) {
  if (!holdings.is_array()) svc::type_error(path, "an array of {\"symbol\", \"shares\"} objects");
  std::vector<Holding> out;
  std::set<std::string> seen;
  for (std::size_t k = 0; k < holdings.size(); ++k) {
    const std::string item = std::string(path) + "[" + std::to_string(k) + "]";
    const Json& h = holdings.at(k);
    if (!h.is_object()) svc::type_error(item, "an object with 'symbol' and 'shares'");
    const std::string sym = svc::required_string(h, "symbol", 64, item);
    const Json& sh = h["shares"];
    if (sh.is_null()) throw ApiError::bad_request("missing required field '" + item + ".shares'");
    if (!sh.is_number()) svc::type_error(item + ".shares", "a number");
    const double shares = sh.as_number();
    if (!ds.find(sym)) svc::value_error(item + ".symbol", "unknown symbol '" + sym + "' in dataset '" + ds.id + "'");
    if (!seen.insert(sym).second) svc::value_error(item + ".symbol", "duplicate symbol '" + sym + "'");
    if (!(std::isfinite(shares) && shares >= 0.0)) svc::value_error(item + ".shares", "must be zero or positive");
    out.push_back({sym, shares});
  }
  return out;
}

std::vector<std::size_t> resolve_symbols(const Dataset& ds, const std::vector<std::string>& symbols,
                                         std::string_view path) {
  std::vector<std::size_t> idx;
  if (symbols.empty()) {
    for (std::size_t i = 0; i < ds.n_assets(); ++i) idx.push_back(i);
    return idx;
  }
  std::set<std::size_t> seen;
  for (std::size_t k = 0; k < symbols.size(); ++k) {
    const auto i = ds.find(symbols[k]);
    const std::string item = std::string(path) + "[" + std::to_string(k) + "]";
    if (!i) svc::value_error(item, "unknown symbol '" + symbols[k] + "' in dataset '" + ds.id + "'");
    if (!seen.insert(*i).second) svc::value_error(item, "duplicate symbol '" + symbols[k] + "'");
    idx.push_back(*i);
  }
  return idx;
}

math::Matrix asset_returns(const Dataset& ds, const std::vector<std::size_t>& assets, std::size_t first,
                           std::size_t count) {
  math::Matrix R(count, assets.size());
  for (std::size_t k = 0; k < assets.size(); ++k) {
    const std::vector<double>& p = ds.prices[assets[k]];
    for (std::size_t t = 0; t < count; ++t) R(t, k) = p[first + t + 1] / p[first + t] - 1.0;
  }
  return R;
}

namespace {

PortfolioSelection from_holdings(std::shared_ptr<const Dataset> ds, const std::vector<Holding>& holdings, double cash,
                                 std::string_view holdings_path) {
  PortfolioSelection sel;
  sel.dataset = std::move(ds);
  sel.cash = cash;
  double invested = 0.0;
  std::vector<double> values;
  for (const Holding& h : holdings) {
    if (!(h.shares > 0.0)) continue;
    const std::size_t i = *sel.dataset->find(h.symbol);
    const double v = h.shares * sel.dataset->last_price(i);
    sel.assets.push_back(i);
    sel.shares.push_back(h.shares);
    values.push_back(v);
    invested += v;
  }
  if (!(invested > 0.0)) svc::value_error(holdings_path, "the holdings have no value (all share counts are zero)");
  for (double v : values) sel.weights.push_back(v / invested);
  sel.value = invested + cash;
  sel.cash_weight = cash / (invested + cash);
  return sel;
}

}  // namespace

PortfolioSelection select_portfolio(const Json& req, const Workspace& ws, std::string_view parent) {
  const Json* pid = req.find("portfolio");
  if (pid && !pid->is_null()) {
    const std::string path = svc::field_path(parent, "portfolio");
    if (!pid->is_string()) svc::type_error(path, "a portfolio id (string)");
    for (const char* other : {"holdings", "weights"})
      if (const Json* o = req.find(other); o && !o->is_null())
        svc::value_error(path, std::string("give either a saved portfolio or '") + other + "', not both");
    const auto p = ws.portfolio(pid->as_string());
    if (!p) throw ApiError::not_found("field '" + path + "': portfolio '" + pid->as_string() + "' not found");
    auto ds = ws.dataset(p->dataset);
    if (!ds) throw ApiError::not_found("portfolio '" + p->name + "' refers to a missing dataset '" + p->dataset + "'");
    PortfolioSelection sel = from_holdings(ds, p->holdings, p->cash, svc::field_path(parent, "portfolio"));
    sel.portfolio_id = p->id;
    sel.name = p->name;
    return sel;
  }

  const Json* dsid = req.find("dataset");
  if (!dsid || dsid->is_null())
    throw ApiError::bad_request("select a portfolio: give '" + svc::field_path(parent, "portfolio") + "', or '" +
                                svc::field_path(parent, "dataset") + "' with 'holdings' or 'weights'");
  const std::string ds_path = svc::field_path(parent, "dataset");
  if (!dsid->is_string()) svc::type_error(ds_path, "a dataset id (string)");
  auto ds = require_dataset(ws, dsid->as_string(), ds_path);

  const Json* holdings = req.find("holdings");
  const Json* weights = req.find("weights");
  const bool has_h = holdings && !holdings->is_null(), has_w = weights && !weights->is_null();
  if (has_h && has_w)
    svc::value_error(svc::field_path(parent, "weights"), "give either 'holdings' or 'weights', not both");
  if (has_h) {
    const std::string hp = svc::field_path(parent, "holdings");
    const std::vector<Holding> hs = parse_holdings(*holdings, *ds, hp);
    const double cash = svc::number_field(req, "cash", 0.0, 0.0, 1e15, parent);
    return from_holdings(ds, hs, cash, hp);
  }
  if (!has_w)
    throw ApiError::bad_request("field '" + ds_path + "' needs '" + svc::field_path(parent, "holdings") + "' or '" +
                                svc::field_path(parent, "weights") + "'");
  const std::string wp = svc::field_path(parent, "weights");
  if (!weights->is_object()) svc::type_error(wp, "an object of {symbol: weight}");
  PortfolioSelection sel;
  sel.dataset = ds;
  double sum = 0.0;
  std::set<std::size_t> seen;
  for (const auto& [sym, w] : weights->as_object()) {
    const std::string item = wp + "." + sym;
    if (!w.is_number()) svc::type_error(item, "a number");
    const double v = w.as_number();
    if (!std::isfinite(v)) svc::value_error(item, "must be finite");
    const auto i = ds->find(sym);
    if (!i) svc::value_error(item, "unknown symbol '" + sym + "' in dataset '" + ds->id + "'");
    if (v == 0.0) continue;
    if (!seen.insert(*i).second) svc::value_error(item, "duplicate symbol");
    sel.assets.push_back(*i);
    sel.weights.push_back(v);
    sum += v;
  }
  if (!(sum > 1e-12)) svc::value_error(wp, "weights must sum to a positive number");
  for (double& v : sel.weights) v /= sum;
  sel.cash_weight = svc::number_field(req, "cash_weight", 0.0, 0.0, 0.99, parent);
  return sel;
}

}  // namespace qm::app
