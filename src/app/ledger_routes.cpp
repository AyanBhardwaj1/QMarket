// Ledger and performance endpoints: /api/portfolios/:id/transactions*,
// /api/portfolios/:id/ledger/start, /api/ledger/example, /api/performance and
// /api/rebalance. The methods are in ledger.hpp; this file reads requests,
// shapes the responses and writes the plain-language notes.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/csv_import.hpp"
#include "qm/app/dates.hpp"
#include "qm/app/ledger.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/app/workspace.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

using net::ApiError;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;

namespace {

constexpr std::size_t kMaxCsvBytes = std::size_t{8} << 20;
constexpr double kNearPoints = 0.0025;  // returns closer than this are "about the same"

const char* const kMonthNames[] = {"January", "February", "March",     "April",   "May",      "June",
                                   "July",    "August",   "September", "October", "November", "December"};

std::string pct_text(double x, int digits = 1) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.*f%%", digits, 100.0 * x);
  return buf;
}

std::string points_text(double x) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f", 100.0 * std::fabs(x));
  return std::string(buf) + (std::fabs(100.0 * x - 1.0) < 0.05 ? " percentage point" : " percentage points");
}

std::string money_text(double x) {
  const std::string s = svc::grouped(std::fabs(x), 0);
  return x < 0 ? "-" + s : s;
}

/// "a gain of 1,234" or "a loss of 1,234".
std::string gain_text(double x) { return (x >= 0.0 ? "a gain of " : "a loss of ") + money_text(std::fabs(x)); }

std::string month_text(const std::string& iso) {
  const dates::Civil c = dates::to_civil(*dates::parse_iso(iso));
  return std::string(kMonthNames[c.m - 1]) + " " + std::to_string(c.y);
}

std::string list_text(const std::vector<std::string>& items) {
  std::string s;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i) s += i + 1 == items.size() ? " and " : ", ";
    s += items[i];
  }
  return s;
}

Json opt_num(const std::optional<double>& x) { return x ? svc::num(*x) : Json(); }

const char* lot_method_words(LotMethod m) {
  switch (m) {
    case LotMethod::fifo:
      return "first in, first out (FIFO)";
    case LotMethod::lifo:
      return "last in, first out (LIFO)";
    case LotMethod::hifo:
      return "highest cost first (HIFO)";
    case LotMethod::average:
      return "average cost";
  }
  return "first in, first out (FIFO)";
}

const char* lot_method_short(LotMethod m) {
  switch (m) {
    case LotMethod::fifo:
      return "FIFO";
    case LotMethod::lifo:
      return "LIFO";
    case LotMethod::hifo:
      return "HIFO";
    case LotMethod::average:
      return "average cost";
  }
  return "FIFO";
}

/// A portfolio with hand-entered holdings and no ledger: adding transactions
/// would replace those holdings with what the transactions leave.
void refuse_unledgered(const Portfolio& p) {
  if (p.transactions.empty() && (!p.holdings.empty() || p.cash != 0.0))
    throw ApiError::conflict("portfolio '" + p.name + "' has hand-entered holdings and no ledger; start the ledger "
                             "from those holdings first (POST /api/portfolios/" + p.id + "/ledger/start), or import "
                             "a file with \"mode\": \"replace\"");
}

Portfolio require_portfolio(const Workspace& ws, const std::string& id) {
  auto p = ws.portfolio(id);
  if (!p) throw ApiError::not_found("portfolio '" + id + "' not found");
  return std::move(*p);
}

std::shared_ptr<const Dataset> portfolio_dataset(const Workspace& ws, const Portfolio& p) {
  auto ds = ws.dataset(p.dataset);
  if (!ds) throw ApiError::not_found("portfolio '" + p.name + "' refers to a missing dataset '" + p.dataset + "'");
  return ds;
}

Json priced(const Portfolio& p, const Workspace& ws) { return portfolio_json(p, ws.dataset(p.dataset).get()); }

LotMethod lot_method_field(const Json& body) {
  const std::string m = svc::lower(svc::string_field(body, "lot_method", "fifo", 16));
  const auto lm = lot_method_from_name(m);
  if (!lm) svc::value_error("lot_method", "'" + m + "' is not one of fifo, lifo, hifo, average");
  return *lm;
}

/// 422 naming transaction k of an inline list.
[[noreturn]] void inline_ledger_error(const LedgerError& e, std::string_view path) {
  svc::value_error(std::string(path) + "[" + std::to_string(e.index()) + "]" +
                       (e.field().empty() ? "" : "." + e.field()),
                   e.what());
}

// ---------------------------------------------------------------------------
// The ledger of a saved portfolio
// ---------------------------------------------------------------------------

Json ledger_response(const Portfolio& p, const Workspace& ws) {
  Json out = Json::object();
  out["portfolio"] = priced(p, ws);
  Json txs = Json::array();
  for (const Transaction& t : p.transactions) txs.push_back(transaction_json(t, true));
  out["transactions"] = std::move(txs);
  out["count"] = p.transactions.size();
  return out;
}

HttpResponse post_transactions(const HttpRequest& req, Workspace& ws) {
  const std::string& id = req.param("id");
  const Portfolio p = require_portfolio(ws, id);
  const auto ds = portfolio_dataset(ws, p);
  const Json body = req.json();
  if (!body.is_object()) svc::type_error("body", "a transaction object, or {\"transactions\": [...]}");
  refuse_unledgered(p);
  std::vector<Transaction> txs;
  TransactionLabel label;
  if (const Json* arr = body.find("transactions"); arr && !arr->is_null()) {
    txs = parse_transactions(*arr, *ds, "transactions");
    if (txs.empty()) svc::value_error("transactions", "must hold at least one transaction");
  } else {
    txs.push_back(parse_transaction(body, *ds, ""));
    label = [](std::size_t) { return std::string("the new transaction"); };
  }
  std::vector<std::string> added;
  const auto updated = ws.add_transactions(id, std::move(txs), false, label, &added);
  if (!updated) throw ApiError::not_found("portfolio '" + id + "' not found");
  Json out = ledger_response(*updated, ws);
  out["added"] = Json(added);
  return HttpResponse::json(out, 201);
}

HttpResponse import_transactions(const HttpRequest& req, Workspace& ws) {
  const std::string& id = req.param("id");
  const Portfolio p = require_portfolio(ws, id);
  const auto ds = portfolio_dataset(ws, p);
  const Json body = req.json();
  const Json& csv = body["csv"];
  if (csv.is_null()) throw ApiError::bad_request("missing required field 'csv'");
  if (!csv.is_string()) svc::type_error("csv", "the file contents as a string");
  if (csv.as_string().size() > kMaxCsvBytes) svc::value_error("csv", "the file is larger than 8 MiB");
  const std::string mode = svc::lower(svc::string_field(body, "mode", "append", 16));
  if (mode != "append" && mode != "replace") svc::value_error("mode", "'" + mode + "' is not append or replace");
  if (mode == "append") refuse_unledgered(p);
  LedgerCsvResult parsed;
  try {
    parsed = parse_ledger_csv(csv.as_string(), *ds);
  } catch (const CsvImportError& e) {
    svc::value_error("csv", e.what());
  }
  if (parsed.transactions.size() > kMaxTransactions)
    svc::value_error("csv", "the file has more than " + std::to_string(kMaxTransactions) + " transactions");
  const std::vector<std::size_t> lines = parsed.lines;
  const TransactionLabel label = [&lines](std::size_t k) {
    return "field 'csv': line " + std::to_string(k < lines.size() ? lines[k] : 0);
  };
  std::vector<std::string> added;
  const auto updated = ws.add_transactions(id, std::move(parsed.transactions), mode == "replace", label, &added);
  if (!updated) throw ApiError::not_found("portfolio '" + id + "' not found");
  Json out = ledger_response(*updated, ws);
  out["added"] = Json(added);
  Json report = Json::object();
  report["rows_read"] = parsed.rows_read;
  report["imported"] = added.size();
  report["mode"] = mode;
  report["date_format"] = parsed.date_format;
  report["separator"] = parsed.separator == '\t' ? std::string("tab") : std::string(1, parsed.separator);
  report["warnings"] = Json(parsed.warnings);
  out["report"] = std::move(report);
  return HttpResponse::json(out, 201);
}

HttpResponse start_ledger(const HttpRequest& req, Workspace& ws) {
  const std::string& id = req.param("id");
  const Portfolio p = require_portfolio(ws, id);
  const auto ds = portfolio_dataset(ws, p);
  const Json body = req.json();
  const std::string date(svc::trim(svc::required_string(body, "date", 32)));
  const bool replace = svc::bool_field(body, "replace", false);
  if (!dates::parse_iso(date)) svc::value_error("date", "'" + date + "' is not a date in YYYY-MM-DD form");
  const auto t = calendar_index(*ds, date);
  if (!t) {
    Transaction probe;
    probe.date = date;
    probe.amount = 1.0;
    try {
      validate_transaction(probe, *ds);
    } catch (const std::invalid_argument& e) {
      const std::string m = e.what();
      svc::value_error("date", m.substr(m.find(": ") + 2));
    }
  }
  if (!p.transactions.empty() && !replace)
    throw ApiError::conflict("portfolio '" + p.name + "' already keeps a ledger of " +
                             std::to_string(p.transactions.size()) +
                             " transactions; send \"replace\": true to start it again from the current holdings");
  std::vector<std::pair<std::string, double>> holdings;
  for (const Holding& h : p.holdings) holdings.emplace_back(h.symbol, h.shares);
  std::vector<Transaction> txs;
  try {
    txs = opening_ledger(*ds, *t, holdings, p.cash);
  } catch (const std::invalid_argument& e) {
    throw ApiError::unprocessable(std::string("portfolio '") + p.name + "': " + e.what());
  }
  std::vector<std::string> added;
  const auto updated = ws.add_transactions(id, std::move(txs), true, {}, &added);
  if (!updated) throw ApiError::not_found("portfolio '" + id + "' not found");
  Json out = ledger_response(*updated, ws);
  out["added"] = Json(added);
  return HttpResponse::json(out, 201);
}

HttpResponse example_ledger_portfolio(Workspace& ws) {
  for (const Portfolio& p : ws.portfolios())
    if (p.name == kExampleLedgerName && p.dataset == kDemoDatasetId && !p.transactions.empty()) {
      Json out = Json::object();
      out["portfolio"] = priced(p, ws);
      out["created"] = false;
      return HttpResponse::json(out);
    }
  const auto demo = ws.dataset(kDemoDatasetId);
  if (!demo) throw ApiError::not_found("the demo dataset is not available");
  Portfolio p;
  p.name = kExampleLedgerName;
  p.dataset = kDemoDatasetId;
  try {
    p.transactions = example_ledger(*demo);
  } catch (const std::invalid_argument& e) {
    throw ApiError::unprocessable(e.what());
  }
  const Portfolio stored = ws.create_portfolio(std::move(p));
  Json out = Json::object();
  out["portfolio"] = priced(stored, ws);
  out["created"] = true;
  return HttpResponse::json(out, 201);
}

// ---------------------------------------------------------------------------
// /api/performance
// ---------------------------------------------------------------------------

struct LedgerSource {
  std::shared_ptr<const Dataset> dataset;
  std::vector<Transaction> transactions;
  std::string id, name;  // a saved portfolio's; empty inline
  bool saved = false;
};

/// {"portfolio": id} or {"dataset": id, "transactions": [...]}.
LedgerSource ledger_source(const Json& body, const Workspace& ws) {
  LedgerSource src;
  const Json* pid = body.find("portfolio");
  if (pid && !pid->is_null()) {
    if (!pid->is_string()) svc::type_error("portfolio", "a portfolio id (string)");
    if (const Json* t = body.find("transactions"); t && !t->is_null())
      svc::value_error("portfolio", "give either a saved portfolio or 'transactions', not both");
    const auto p = ws.portfolio(pid->as_string());
    if (!p) throw ApiError::not_found("field 'portfolio': portfolio '" + pid->as_string() + "' not found");
    src.dataset = portfolio_dataset(ws, *p);
    src.transactions = p->transactions;
    src.id = p->id;
    src.name = p->name;
    src.saved = true;
    if (src.transactions.empty())
      throw ApiError::conflict("portfolio '" + p->name + "' has no transactions, so there is no history to measure; "
                               "start a ledger from its holdings or add transactions first");
    return src;
  }
  const Json* dsid = body.find("dataset");
  if (!dsid || dsid->is_null())
    throw ApiError::bad_request("select a ledger: give 'portfolio', or 'dataset' with 'transactions'");
  if (!dsid->is_string()) svc::type_error("dataset", "a dataset id (string)");
  src.dataset = require_dataset(ws, dsid->as_string(), "dataset");
  const Json* txs = body.find("transactions");
  if (!txs || txs->is_null()) throw ApiError::bad_request("field 'dataset' needs 'transactions'");
  src.transactions = parse_transactions(*txs, *src.dataset, "transactions");
  if (src.transactions.empty()) svc::value_error("transactions", "must hold at least one transaction");
  return src;
}

std::vector<std::string> date_range(const Dataset& ds, std::size_t first) {
  return {ds.dates.begin() + static_cast<std::ptrdiff_t>(first), ds.dates.end()};
}

Json return_set_json(const ReturnSet& r) {
  Json j = Json::object();
  j["twr_total"] = svc::num(r.twr_total);
  j["twr_ann"] = opt_num(r.twr_ann);
  j["mwr_total"] = opt_num(r.mwr_total);
  j["mwr_ann"] = opt_num(r.mwr_ann);
  return j;
}

/// Plain-words reading of TWR against MWR (see the header comment in ledger.hpp).
std::string timing_note(const PerformanceResult& P, const Dataset& ds) {
  const bool annual = P.own.twr_ann.has_value();
  const std::optional<double> twr = annual ? P.own.twr_ann : std::optional<double>(P.own.twr_total);
  const std::optional<double> mwr = annual ? P.own.mwr_ann : P.own.mwr_total;
  if (!mwr) return {};
  const std::string unit = annual ? " a year" : "";
  const std::string own = "your own return (" + pct_text(*mwr) + unit + ")";
  const std::string funds = "the holdings' return (" + pct_text(*twr) + unit + ")";
  const double diff = *mwr - *twr;
  if (std::fabs(diff) < kNearPoints)
    return "The timing of your deposits and withdrawals made little difference: " + own + " is close to " + funds +
           ".";
  // Deposits before the worst fall's peak and after its trough.
  double total = 0.0, before = 0.0, after = 0.0;
  const std::size_t n = P.flow.size();
  for (std::size_t k = 0; k < n; ++k) {
    if (!(P.flow[k] > 0.0)) continue;
    total += P.flow[k];
    if (k <= P.dd.peak) before += P.flow[k];
    if (k > P.dd.trough) after += P.flow[k];
  }
  const bool big_fall = P.dd.max >= 0.10 && P.dd.trough > P.dd.peak && total > 0.0;
  const std::string peak = big_fall ? month_text(ds.dates[P.first + P.dd.peak]) : std::string();
  std::string s;
  if (diff < 0.0) {
    if (big_fall && before / total >= 0.5)
      s = "You added most of your money (" + pct_text(before / total, 0) + " of deposits) before the fall from the " +
          peak + " peak, so " + own + " is below " + funds + ".";
    else
      s = "More of your money was invested during the weaker stretches, so " + own + " is below " + funds + ".";
  } else {
    if (big_fall && after / total >= 0.25)
      s = "A good part of your money (" + pct_text(after / total, 0) +
          " of deposits) went in after the fall from the " +
          peak + " peak, at lower prices, so " + own + " is above " + funds + ".";
    else
      s = "More of your money was invested during the stronger stretches, so " + own + " is above " + funds + ".";
  }
  s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
  return s + " The holdings' return ignores when money went in or out; yours does not.";
}

Json performance_report(const Json& body, const Workspace& ws) {
  const LedgerSource src = ledger_source(body, ws);
  const Dataset& ds = *src.dataset;
  PerformanceOptions opt;
  opt.lot_method = lot_method_field(body);
  const std::string timing = svc::lower(svc::string_field(body, "flow_timing", "start_of_day", 16));
  if (timing == "end_of_day")
    opt.timing = FlowTiming::end_of_day;
  else if (timing != "start_of_day")
    svc::value_error("flow_timing", "'" + timing + "' is not start_of_day or end_of_day");
  const std::string bench = std::string(svc::trim(svc::string_field(body, "benchmark", "equal_weight", 64)));
  if (bench != "equal_weight") {
    const auto a = ds.find(bench);
    if (!a)
      svc::value_error("benchmark",
                       "'" + bench + "' is neither 'equal_weight' nor a symbol of dataset '" + ds.id + "'");
    opt.benchmark_asset = *a;
  }
  const auto max_points = static_cast<std::size_t>(svc::int_field(body, "max_points", 1000, 50, 5000));

  PerformanceResult P;
  try {
    P = measure_performance(ds, src.transactions, opt);
  } catch (const LedgerError& e) {
    if (src.saved) throw ApiError::conflict(std::string("the stored ledger does not replay: ") + e.what());
    inline_ledger_error(e, "transactions");
  }
  const LedgerReplay& R = P.replay;
  const std::size_t first = P.first, days = P.value.size(), T = ds.n_obs();
  const std::vector<std::string> dates = date_range(ds, first);
  const std::int64_t last_day = *dates::parse_iso(ds.dates.back());
  const std::string bench_label = opt.benchmark_asset ? ds.assets[*opt.benchmark_asset].symbol
                                                      : std::string("the equal-weight universe");

  Json out = Json::object();
  if (src.saved) {
    Json pj = Json::object();
    pj["id"] = src.id;
    pj["name"] = src.name;
    out["portfolio"] = std::move(pj);
  } else {
    out["portfolio"] = Json();
  }
  out["dataset"] = ds.id;
  out["synthetic"] = ds.synthetic;
  out["start"] = ds.dates[first];
  out["end"] = ds.dates.back();
  out["period_days"] = P.period_days;
  out["years"] = svc::num(static_cast<double>(P.period_days) / 365.0);
  out["annualised"] = P.own.twr_ann.has_value();
  out["lot_method"] = lot_method_name(opt.lot_method);
  out["flow_timing"] = flow_timing_name(opt.timing);
  out["transactions"] = src.transactions.size();
  Json bj = Json::object();
  bj["kind"] = opt.benchmark_asset ? "symbol" : "equal_weight";
  bj["symbol"] = opt.benchmark_asset ? Json(ds.assets[*opt.benchmark_asset].symbol) : Json();
  bj["label"] = opt.benchmark_asset ? ds.assets[*opt.benchmark_asset].symbol : std::string("Equal weight");
  bj["exhausted_on"] = P.benchmark_exhausted ? Json(ds.dates[first + *P.benchmark_exhausted]) : Json();
  out["benchmark"] = std::move(bj);

  // --- series -----------------------------------------------------------------
  Json series = Json::object();
  series["value"] = svc::series_json(dates, P.value, max_points);
  series["invested"] = svc::series_json(dates, P.invested, max_points);
  series["cash"] = svc::series_json(dates, P.cash, max_points);
  series["benchmark"] = svc::series_json(dates, P.benchmark_value, max_points);
  std::vector<double> growth(P.twr_index);
  for (double& g : growth) g -= 1.0;
  series["twr"] = svc::series_json(dates, growth, max_points);
  series["drawdown"] = svc::series_json(dates, P.drawdown, max_points);
  out["series"] = std::move(series);

  // --- returns ----------------------------------------------------------------
  Json rj = return_set_json(P.own);
  rj["benchmark_twr_total"] = svc::num(P.benchmark.twr_total);
  rj["benchmark_twr_ann"] = opt_num(P.benchmark.twr_ann);
  rj["benchmark_mwr_total"] = opt_num(P.benchmark.mwr_total);
  rj["benchmark_mwr_ann"] = opt_num(P.benchmark.mwr_ann);
  out["returns"] = std::move(rj);

  const double v_end = P.value.back(), invested_end = P.invested.back();
  Json summary = Json::object();
  summary["value"] = svc::num(v_end);
  summary["cash"] = svc::num(R.final_cash);
  summary["deposits"] = svc::num(R.deposits);
  summary["withdrawals"] = svc::num(R.withdrawals);
  summary["net_contributions"] = svc::num(invested_end);
  summary["gain"] = svc::num(v_end - invested_end);
  summary["dividends"] = svc::num(R.dividends);
  summary["fees"] = svc::num(R.fees);
  summary["benchmark_value"] = svc::num(P.benchmark_value.back());
  summary["cash_weight_avg"] = svc::num(P.cash_weight_avg);
  out["summary"] = std::move(summary);

  Json risk = Json::object();
  risk["max_drawdown"] = svc::num(P.dd.max);
  risk["peak"] = P.dd.max > 0.0 ? Json(dates[P.dd.peak]) : Json();
  risk["trough"] = P.dd.max > 0.0 ? Json(dates[P.dd.trough]) : Json();
  risk["recovery"] = P.dd.recovery ? Json(dates[*P.dd.recovery]) : Json();
  risk["ann_vol"] = days > 2 ? svc::num(P.ann_vol) : Json();
  out["risk"] = std::move(risk);

  // --- calendar ---------------------------------------------------------------
  Json cal = Json::array();
  for (const CalendarYear& y : P.calendar) {
    Json yj = Json::object();
    yj["year"] = y.year;
    Json months = Json::array();
    for (const auto& m : y.months) months.push_back(opt_num(m));
    yj["months"] = std::move(months);
    yj["year_return"] = opt_num(y.year_return);
    cal.push_back(std::move(yj));
  }
  out["calendar"] = std::move(cal);

  // --- realised and unrealised ------------------------------------------------
  double r_short = 0.0, r_long = 0.0;
  std::map<int, std::array<double, 5>> by_year;  // short, long, proceeds, cost, count
  Json sales = Json::array();
  for (const RealisedSale& s : R.realised) {
    r_short += s.short_term;
    r_long += s.long_term;
    auto& y = by_year[dates::to_civil(s.day).y];
    y[0] += s.short_term;
    y[1] += s.long_term;
    y[2] += s.proceeds;
    y[3] += s.cost;
    y[4] += 1.0;
    Json sj = Json::object();
    sj["transaction"] = s.transaction;
    sj["date"] = s.date;
    sj["symbol"] = s.symbol;
    sj["shares"] = svc::num(s.shares);
    sj["proceeds"] = svc::num(s.proceeds);
    sj["cost"] = svc::num(s.cost);
    sj["gain"] = svc::num(s.gain());
    sj["short_term"] = svc::num(s.short_term);
    sj["long_term"] = svc::num(s.long_term);
    sales.push_back(std::move(sj));
  }
  Json realised = Json::object();
  realised["total"] = svc::num(r_short + r_long);
  realised["short_term"] = svc::num(r_short);
  realised["long_term"] = svc::num(r_long);
  Json years = Json::array();
  for (const auto& [y, v] : by_year) {
    Json yj = Json::object();
    yj["year"] = y;
    yj["short_term"] = svc::num(v[0]);
    yj["long_term"] = svc::num(v[1]);
    yj["total"] = svc::num(v[0] + v[1]);
    yj["proceeds"] = svc::num(v[2]);
    yj["cost"] = svc::num(v[3]);
    yj["sales"] = static_cast<int>(v[4]);
    years.push_back(std::move(yj));
  }
  realised["by_year"] = std::move(years);
  realised["sales"] = std::move(sales);
  out["realised"] = std::move(realised);

  Json lots = Json::array();
  double u_short = 0.0, u_long = 0.0;
  std::vector<double> basis(ds.n_assets(), 0.0);
  for (const Lot& l : R.open_lots) {
    const double px = ds.prices[l.asset][T - 1];
    const double cost = l.shares * l.cost_per_share, value = l.shares * px;
    const std::int64_t held = last_day - l.open_day;
    const bool long_term = held > 365;
    (long_term ? u_long : u_short) += value - cost;
    basis[l.asset] += cost;
    Json lj = Json::object();
    lj["symbol"] = l.symbol;
    lj["transaction"] = l.transaction;
    lj["opened"] = dates::to_iso(l.open_day);
    lj["shares"] = svc::num(l.shares);
    lj["cost_per_share"] = svc::num(l.cost_per_share);
    lj["cost_basis"] = svc::num(cost);
    lj["price"] = svc::num(px);
    lj["value"] = svc::num(value);
    lj["unrealised"] = svc::num(value - cost);
    lj["unrealised_pct"] = cost > 0.0 ? svc::num(value / cost - 1.0) : Json();
    lj["holding_days"] = held;
    lj["term"] = long_term ? "long" : "short";
    lots.push_back(std::move(lj));
  }
  out["lots"] = std::move(lots);
  Json unreal = Json::object();
  unreal["total"] = svc::num(u_short + u_long);
  unreal["short_term"] = svc::num(u_short);
  unreal["long_term"] = svc::num(u_long);
  out["unrealised"] = std::move(unreal);

  Json positions = Json::array();
  for (std::size_t a : R.first_buy) {
    if (!(R.shares[a] > 0.0)) continue;
    const double px = ds.prices[a][T - 1], value = R.shares[a] * px;
    Json pj = Json::object();
    pj["symbol"] = ds.assets[a].symbol;
    pj["shares"] = svc::num(R.shares[a]);
    pj["price"] = svc::num(px);
    pj["value"] = svc::num(value);
    pj["weight"] = v_end > 0.0 ? svc::num(value / v_end) : Json();
    pj["cost_basis"] = svc::num(basis[a]);
    pj["unrealised"] = svc::num(value - basis[a]);
    positions.push_back(std::move(pj));
  }
  out["positions"] = std::move(positions);

  // --- the same ledger under each lot method ----------------------------------
  Json methods = Json::array();
  std::optional<double> hifo_realised;
  for (LotMethod m : {LotMethod::fifo, LotMethod::lifo, LotMethod::hifo, LotMethod::average}) {
    const LedgerReplay alt = m == opt.lot_method ? R : replay_ledger(ds, src.transactions, m);
    double st = 0.0, lt = 0.0, cost = 0.0, value = 0.0;
    for (const RealisedSale& s : alt.realised) st += s.short_term, lt += s.long_term;
    for (const Lot& l : alt.open_lots) {
      cost += l.shares * l.cost_per_share;
      value += l.shares * ds.prices[l.asset][T - 1];
    }
    if (m == LotMethod::hifo) hifo_realised = st + lt;
    Json mj = Json::object();
    mj["method"] = lot_method_name(m);
    mj["realised_total"] = svc::num(st + lt);
    mj["short_term"] = svc::num(st);
    mj["long_term"] = svc::num(lt);
    mj["unrealised"] = svc::num(value - cost);
    methods.push_back(std::move(mj));
  }
  out["methods"] = std::move(methods);

  // --- notes ------------------------------------------------------------------
  Json notes = Json::array();
  if (ds.synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");
  if (const std::string t = timing_note(P, ds); !t.empty()) notes.push_back(t);
  if (!P.own.mwr_total)
    notes.push_back("Your own (money-weighted) return has no value here: it needs money going in and value coming "
                    "out over at least a day, and no rate made the two balance.");
  if (!P.own.twr_ann)
    notes.push_back("The history is shorter than a year, so returns are for the whole period and not annualised "
                    "(GIPS).");
  {
    std::string s = "You put in a net " + money_text(invested_end) + " (" + money_text(R.deposits) + " deposited";
    if (R.withdrawals > 0.0) s += ", " + money_text(R.withdrawals) + " withdrawn";
    s += "); the account is worth " + money_text(v_end) + ", " + (v_end >= invested_end ? "a gain" : "a loss") +
         " of " + money_text(std::fabs(v_end - invested_end));
    if (R.dividends > 0.0 || R.fees > 0.0) {
      s += " (";
      if (R.dividends > 0.0) s += "including " + money_text(R.dividends) + " of dividends";
      if (R.dividends > 0.0 && R.fees > 0.0) s += ", ";
      if (R.fees > 0.0) s += "after " + money_text(R.fees) + " of fees";
      s += ")";
    }
    notes.push_back(s + ".");
  }
  {
    const bool ann = P.own.twr_ann && P.benchmark.twr_ann;
    const double own = ann ? *P.own.twr_ann : P.own.twr_total;
    const double bm = ann ? *P.benchmark.twr_ann : P.benchmark.twr_total;
    const std::string unit = ann ? " a year" : "";
    std::string s = "With the same deposits and withdrawals, " + bench_label + " returned " + pct_text(bm) + unit +
                    " (time-weighted), ";
    if (std::fabs(own - bm) < kNearPoints / 2)
      s += "about the same as your holdings.";
    else
      s += points_text(own - bm) + (own > bm ? " less than" : " more than") + " your holdings.";
    notes.push_back(s);
    if (P.benchmark_exhausted)
      notes.push_back("A withdrawal on " + ds.dates[first + *P.benchmark_exhausted] +
                      " was larger than the benchmark account, which was emptied then; its money-weighted return "
                      "is not comparable.");
  }
  if (!R.realised.empty()) {
    std::string s = std::string("Selling under ") + lot_method_words(opt.lot_method) + " realised " +
                    gain_text(r_short + r_long) +
                    (std::fabs(r_short) < 0.005   ? std::string(" (all long term)")
                     : std::fabs(r_long) < 0.005 ? std::string(" (all short term)")
                                                 : " (" + money_text(r_long) + " long term, " + money_text(r_short) +
                                                       " short term)");
    if (opt.lot_method != LotMethod::hifo && hifo_realised && std::fabs(*hifo_realised - (r_short + r_long)) >= 1.0)
      s += "; taking the highest-cost lots first (HIFO) would have realised " + gain_text(*hifo_realised);
    notes.push_back(s + ".");
  }
  if (P.dd.max >= 0.01) {
    std::string s = "The worst fall of the holdings was " + pct_text(P.dd.max) + " (time-weighted), from " +
                    dates[P.dd.peak] + " to " + dates[P.dd.trough];
    s += P.dd.recovery ? "; they were back at the peak by " + dates[*P.dd.recovery] + "." : "; they have not recovered "
                                                                                             "it yet.";
    notes.push_back(s);
  }
  if (P.cash_weight_avg > 0.10)
    notes.push_back("On average " + pct_text(P.cash_weight_avg, 0) +
                    " of the account was cash, which earns nothing here and holds the returns back.");
  notes.push_back("Monthly and yearly figures use the Modified Dietz method, which weights each deposit by the "
                  "time it was invested; they can differ slightly from the daily-linked totals.");
  out["notes"] = std::move(notes);
  return out;
}

// ---------------------------------------------------------------------------
// /api/rebalance
// ---------------------------------------------------------------------------

Json rebalance_report(const Json& body, const Workspace& ws) {
  // Current positions: a saved portfolio (with its ledger's lots when it has
  // one), inline holdings, or an inline ledger.
  std::shared_ptr<const Dataset> ds;
  std::vector<std::pair<std::size_t, double>> held;  // asset, shares
  double cash = 0.0;
  std::vector<std::vector<Lot>> lots;
  bool has_ledger = false;
  std::string pid, pname;
  const LotMethod method = lot_method_field(body);
  std::vector<Transaction> txs;
  const Json* p = body.find("portfolio");
  if (p && !p->is_null()) {
    if (!p->is_string()) svc::type_error("portfolio", "a portfolio id (string)");
    for (const char* other : {"holdings", "transactions"})
      if (const Json* o = body.find(other); o && !o->is_null())
        svc::value_error("portfolio", std::string("give either a saved portfolio or '") + other + "', not both");
    const auto pf = ws.portfolio(p->as_string());
    if (!pf) throw ApiError::not_found("field 'portfolio': portfolio '" + p->as_string() + "' not found");
    ds = portfolio_dataset(ws, *pf);
    pid = pf->id;
    pname = pf->name;
    txs = pf->transactions;
    if (txs.empty()) {
      for (const Holding& h : pf->holdings)
        if (h.shares > 0.0) held.emplace_back(*ds->find(h.symbol), h.shares);
      cash = pf->cash;
    }
  } else {
    const Json* dsid = body.find("dataset");
    if (!dsid || dsid->is_null())
      throw ApiError::bad_request("select a portfolio: give 'portfolio', or 'dataset' with 'holdings' or "
                                  "'transactions'");
    if (!dsid->is_string()) svc::type_error("dataset", "a dataset id (string)");
    ds = require_dataset(ws, dsid->as_string(), "dataset");
    const Json* h = body.find("holdings");
    const Json* t = body.find("transactions");
    const bool has_h = h && !h->is_null(), has_t = t && !t->is_null();
    if (has_h == has_t) throw ApiError::bad_request("field 'dataset' needs either 'holdings' or 'transactions'");
    if (has_h) {
      for (const Holding& x : parse_holdings(*h, *ds, "holdings"))
        if (x.shares > 0.0) held.emplace_back(*ds->find(x.symbol), x.shares);
      cash = svc::number_field(body, "cash", 0.0, 0.0, 1e15);
    } else {
      txs = parse_transactions(*t, *ds, "transactions");
      if (txs.empty()) svc::value_error("transactions", "must hold at least one transaction");
    }
  }
  const std::size_t T = ds->n_obs();
  lots.assign(ds->n_assets(), {});
  if (!txs.empty()) {
    LedgerReplay R;
    try {
      R = replay_ledger(*ds, txs, method);
    } catch (const LedgerError& e) {
      if (!pid.empty()) throw ApiError::conflict(std::string("the stored ledger does not replay: ") + e.what());
      inline_ledger_error(e, "transactions");
    }
    has_ledger = true;
    for (std::size_t a : R.first_buy)
      if (R.shares[a] > 0.0) held.emplace_back(a, R.shares[a]);
    cash = R.final_cash;
    for (const Lot& l : R.open_lots) lots[l.asset].push_back(l);
  }

  // Targets.
  const Json* target = svc::object_field(body, "target");
  if (!target) throw ApiError::bad_request("missing required field 'target'");
  const Json* weights = svc::object_field(*target, "weights", "target");
  if (!weights) throw ApiError::bad_request("missing required field 'target.weights'");
  std::vector<std::pair<std::size_t, double>> tw;
  std::set<std::size_t> seen;
  double tsum = 0.0;
  for (const auto& [sym, w] : weights->as_object()) {
    const std::string item = "target.weights." + sym;
    if (!w.is_number()) svc::type_error(item, "a number");
    const double v = w.as_number();
    if (!std::isfinite(v) || v < 0.0) svc::value_error(item, "must be a finite number, zero or more");
    const auto a = ds->find(sym);
    if (!a) svc::value_error(item, "unknown symbol '" + sym + "' in dataset '" + ds->id + "'");
    if (!seen.insert(*a).second) svc::value_error(item, "duplicate symbol");
    tw.emplace_back(*a, v);
    tsum += v;
  }
  if (!(tsum > 1e-12)) svc::value_error("target.weights", "the weights must sum to a positive number");

  RebalanceOptions opt;
  opt.band = svc::number_field(body, "band", 0.02, 0.0, 1.0);
  opt.min_trade = svc::number_field(body, "min_trade", 0.0, 0.0, 1e12);
  opt.cash_buffer = svc::number_field(body, "cash_buffer", 0.0, 0.0, 0.95);
  opt.whole_shares = svc::bool_field(body, "whole_shares", true);
  opt.lot_aware = svc::bool_field(body, "lot_aware", true);
  opt.cost_bps = svc::number_field(body, "cost_bps", 0.0, 0.0, 1000.0);
  opt.lot_method = method;
  opt.as_of_day = *dates::parse_iso(ds->dates.back());

  // Positions: held assets first, in holding order, then the targeted ones not held.
  std::vector<RebalancePosition> pos;
  std::vector<std::size_t> asset_of_pos;
  auto add_position = [&](std::size_t a, double shares) {
    RebalancePosition rp;
    rp.symbol = ds->assets[a].symbol;
    rp.shares = shares;
    rp.price = ds->prices[a][T - 1];
    for (const auto& [ta, w] : tw)
      if (ta == a) rp.target = w / tsum;
    rp.lots = lots[a];
    pos.push_back(std::move(rp));
    asset_of_pos.push_back(a);
  };
  for (const auto& [a, sh] : held) add_position(a, sh);
  for (const auto& [a, w] : tw)
    if (std::none_of(held.begin(), held.end(), [&](const auto& h) { return h.first == a; })) add_position(a, 0.0);

  RebalancePlan plan;
  try {
    plan = plan_rebalance(pos, cash, opt);
  } catch (const std::invalid_argument& e) {
    throw ApiError::unprocessable(e.what());
  }

  // FIFO estimate of the same sells, for the lot-aware note.
  std::optional<double> fifo_gain;
  if (opt.lot_aware && has_ledger && plan.realised_gain) {
    double g = 0.0;
    bool ok = true;
    for (const RebalanceTrade& tr : plan.trades) {
      if (tr.buy) continue;
      std::vector<Lot> l = pos[tr.position].lots;
      double st = 0.0, lt = 0.0;
      try {
        consume_lots(l, tr.shares, method, tr.value - tr.cost, opt.as_of_day, st, lt);
      } catch (const std::invalid_argument&) {
        ok = false;
      }
      g += st + lt;
    }
    if (ok) fifo_gain = g;
  }

  Json out = Json::object();
  if (!pid.empty()) {
    Json pj = Json::object();
    pj["id"] = pid;
    pj["name"] = pname;
    out["portfolio"] = std::move(pj);
  } else {
    out["portfolio"] = Json();
  }
  out["dataset"] = ds->id;
  out["synthetic"] = ds->synthetic;
  out["as_of"] = ds->dates.back();
  out["has_ledger"] = has_ledger;
  Json oj = Json::object();
  oj["band"] = opt.band;
  oj["min_trade"] = opt.min_trade;
  oj["cash_buffer"] = opt.cash_buffer;
  oj["whole_shares"] = opt.whole_shares;
  oj["lot_aware"] = opt.lot_aware;
  oj["lot_method"] = lot_method_name(opt.lot_method);
  oj["cost_bps"] = opt.cost_bps;
  out["options"] = std::move(oj);

  Json trades = Json::array();
  for (const RebalanceTrade& tr : plan.trades) {
    Json tj = Json::object();
    tj["symbol"] = pos[tr.position].symbol;
    tj["side"] = tr.buy ? "buy" : "sell";
    tj["shares"] = svc::num(tr.shares);
    tj["price"] = svc::num(pos[tr.position].price);
    tj["value"] = svc::num(tr.value);
    tj["cost"] = svc::num(tr.cost);
    tj["est_realised_gain"] = opt_num(tr.realised_gain);
    tj["short_term"] = opt_num(tr.short_term);
    tj["long_term"] = opt_num(tr.long_term);
    trades.push_back(std::move(tj));
  }
  out["trades"] = std::move(trades);

  Json wj = Json::array();
  for (std::size_t i = 0; i < pos.size(); ++i) {
    const auto listed = [i](const std::vector<std::size_t>& v) { return std::find(v.begin(), v.end(), i) != v.end(); };
    const bool out_b = listed(plan.outside_before);
    const bool out_a = listed(plan.outside_after);
    Json j = Json::object();
    j["symbol"] = pos[i].symbol;
    j["shares_before"] = svc::num(pos[i].shares);
    double q = 0.0;
    for (const RebalanceTrade& tr : plan.trades)
      if (tr.position == i) q = tr.buy ? tr.shares : -tr.shares;
    j["shares_after"] = svc::num(pos[i].shares + q);
    j["price"] = svc::num(pos[i].price);
    j["target"] = svc::num(plan.target[i]);
    j["before"] = svc::num(plan.before[i]);
    j["after"] = svc::num(plan.after[i]);
    j["outside_before"] = out_b;
    j["outside_after"] = out_a;
    wj.push_back(std::move(j));
  }
  out["weights"] = std::move(wj);
  Json cj = Json::object();
  cj["target"] = svc::num(plan.cash_target);
  cj["before"] = svc::num(plan.cash_weight_before);
  cj["after"] = svc::num(plan.cash_weight_after);
  out["cash_weight"] = std::move(cj);
  out["value"] = svc::num(plan.value_before);
  out["value_after"] = svc::num(plan.value_after);
  out["cash_before"] = svc::num(plan.cash_before);
  out["cash_after"] = svc::num(plan.cash_after);
  out["traded_value"] = svc::num(plan.traded_value);
  out["turnover"] = svc::num(plan.turnover);
  out["est_cost"] = svc::num(plan.est_cost);
  out["est_realised_gain"] = opt_num(plan.realised_gain);
  out["max_abs_deviation"] = svc::num(plan.max_dev_after);
  out["max_abs_deviation_before"] = svc::num(plan.max_dev_before);
  out["distance_before"] = svc::num(plan.distance_before);
  out["distance_after"] = svc::num(plan.distance_after);
  out["rounding_cash"] = svc::num(plan.rounding_cash);

  // --- notes ------------------------------------------------------------------
  Json notes = Json::array();
  if (ds->synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");
  const std::string band = pct_text(opt.band);
  if (plan.trades.empty() && plan.outside_before.empty()) {
    notes.push_back("Every holding is within " + band + " of its target, so no trade is needed.");
  } else {
    std::vector<std::string> outs;
    for (std::size_t i : plan.outside_before)
      outs.push_back(pos[i].symbol + " (" + pct_text(plan.before[i]) + " against " + pct_text(plan.target[i]) + ")");
    if (!outs.empty())
      notes.push_back(std::to_string(outs.size()) + (outs.size() == 1 ? " position is" : " positions are") +
                      " more than " + band + " from target: " + list_text(outs) + ".");
    if (outs.empty() && !plan.trades.empty())
      notes.push_back("Every holding is within its band, but cash was outside its own, so it is moved toward target.");
    if (plan.outside_after.empty())
      notes.push_back("After the trades every holding is within its band; the largest gap to target is " +
                      pct_text(plan.max_dev_after) + ".");
    else {
      std::vector<std::string> left;
      for (std::size_t i : plan.outside_after) left.push_back(pos[i].symbol);
      notes.push_back(list_text(left) + (left.size() == 1 ? " stays" : " stay") +
                      " outside the band: whole shares, the minimum trade size or the cash available do not allow "
                      "a closer fit.");
    }
  }
  for (std::size_t i = 0; i < pos.size(); ++i)
    if (pos[i].target == 0.0 && pos[i].shares > 0.0) {
      const bool sold = std::any_of(plan.trades.begin(), plan.trades.end(),
                                    [&](const RebalanceTrade& tr) { return tr.position == i && !tr.buy; });
      notes.push_back(pos[i].symbol + " has no target weight" +
                      (sold ? std::string(", so it is sold.")
                            : ", but at " + pct_text(plan.before[i]) + " it is within the band, so it is kept."));
    }
  if (!plan.below_min_trade.empty()) {
    std::vector<std::string> names;
    for (std::size_t i : plan.below_min_trade) names.push_back(pos[i].symbol);
    notes.push_back("Trades smaller than the minimum of " + money_text(opt.min_trade) + " were skipped: " +
                    list_text(names) + ".");
  }
  if (opt.whole_shares && plan.rounding_cash >= 1.0 && !plan.trades.empty())
    notes.push_back("Whole-share rounding leaves " + money_text(plan.rounding_cash) +
                    " of cash above the target; no further share fits without overshooting.");
  if (plan.est_cost > 0.0)
    notes.push_back("Estimated trading cost " + money_text(plan.est_cost) + " (" + svc::grouped(opt.cost_bps, 1) +
                    " bp of the " + money_text(plan.traded_value) + " traded).");
  const bool any_sell =
      std::any_of(plan.trades.begin(), plan.trades.end(), [](const RebalanceTrade& tr) { return !tr.buy; });
  if (any_sell && !has_ledger)
    notes.push_back("The portfolio has no ledger, so the gains these sales would realise are unknown; start a ledger "
                    "to track cost basis.");
  if (any_sell && plan.realised_gain) {
    std::string s = "The sales would realise an estimated " + gain_text(*plan.realised_gain).substr(2);
    if (opt.lot_aware) {
      s += ", taking the highest-cost lots first";
      if (fifo_gain && std::fabs(*fifo_gain - *plan.realised_gain) >= 1.0)
        s += std::string(" (") + lot_method_short(method) + " would realise " + gain_text(*fifo_gain) + ")";
    }
    notes.push_back(s + ".");
  }
  if (std::fabs(tsum - 1.0) > 1e-6)
    notes.push_back("The target weights summed to " + pct_text(tsum) + " and were scaled to 100%.");
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace

void register_ledger_routes(net::Router& router, Workspace& ws) {
  Workspace* w = &ws;

  router.get("/api/portfolios/:id/transactions", [w](const HttpRequest& req) {
    return HttpResponse::json(ledger_response(require_portfolio(*w, req.param("id")), *w));
  });
  router.post("/api/portfolios/:id/transactions/import",
              [w](const HttpRequest& req) { return import_transactions(req, *w); });
  router.post("/api/portfolios/:id/transactions", [w](const HttpRequest& req) { return post_transactions(req, *w); });
  router.del("/api/portfolios/:id/transactions/:tid", [w](const HttpRequest& req) {
    const std::string& id = req.param("id");
    require_portfolio(*w, id);
    const auto p = w->remove_transaction(id, req.param("tid"));
    if (!p) throw ApiError::not_found("portfolio '" + id + "' not found");
    Json out = ledger_response(*p, *w);
    out["removed"] = req.param("tid");
    return HttpResponse::json(out);
  });
  router.post("/api/portfolios/:id/ledger/start", [w](const HttpRequest& req) { return start_ledger(req, *w); });
  router.post("/api/ledger/example", [w](const HttpRequest&) { return example_ledger_portfolio(*w); });
  router.post("/api/performance",
              [w](const HttpRequest& req) { return HttpResponse::json(performance_report(req.json(), *w)); });
  router.post("/api/rebalance",
              [w](const HttpRequest& req) { return HttpResponse::json(rebalance_report(req.json(), *w)); });
}

}  // namespace qm::app
