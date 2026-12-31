// /api/datasets* and /api/portfolios*: thin HTTP adapters over Workspace. The
// ledger sub-resources (/api/portfolios/:id/transactions*, .../ledger/*) are
// in ledger_routes.cpp.

#include <set>
#include <string>
#include <utility>

#include "qm/app/api.hpp"
#include "qm/app/csv_import.hpp"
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

constexpr std::size_t kMaxNameLength = 120;
constexpr std::size_t kMaxCsvBytes = std::size_t{32} << 20;

Json report_json(const CsvImportReport& r) {
  Json j = Json::object();
  j["rows_read"] = r.rows_read;
  j["rows_used"] = r.rows_used;
  Json dropped = Json::array();
  for (const CsvDroppedRow& d : r.dropped) {
    Json dj = Json::object();
    dj["row"] = d.row;
    dj["reason"] = d.reason;
    dropped.push_back(std::move(dj));
  }
  j["dropped"] = std::move(dropped);
  j["warnings"] = Json(r.warnings);
  j["dropped_total"] = r.dropped_total;
  j["layout"] = r.layout;
  j["date_format"] = r.date_format;
  j["separator"] = r.separator == '\t' ? std::string("tab") : std::string(1, r.separator);
  return j;
}

/// {"SYM": "<string>"} member, validated against the imported symbols.
std::vector<std::pair<std::string, std::string>> symbol_map(const Json& body, std::string_view key,
                                                            const std::set<std::string>& symbols) {
  std::vector<std::pair<std::string, std::string>> out;
  const Json* m = svc::object_field(body, key);
  if (!m) return out;
  for (const auto& [sym, v] : m->as_object()) {
    const std::string path = std::string(key) + "." + sym;
    if (!v.is_string()) svc::type_error(path, "a string");
    if (!symbols.count(sym)) svc::value_error(path, "'" + sym + "' is not a symbol in the imported file");
    out.emplace_back(sym, v.as_string());
  }
  return out;
}

HttpResponse import_dataset(const HttpRequest& req, Workspace& ws) {
  const Json body = req.json();
  const std::string name = svc::required_string(body, "name", kMaxNameLength);
  const Json& csv = body["csv"];
  if (csv.is_null()) throw ApiError::bad_request("missing required field 'csv'");
  if (!csv.is_string()) svc::type_error("csv", "the file contents as a string");
  if (csv.as_string().size() > kMaxCsvBytes) svc::value_error("csv", "the file is larger than 32 MiB");
  CsvImportOptions opt;
  opt.symbol = svc::string_field(body, "symbol", name, 40);
  CsvPriceTable table;
  try {
    table = parse_price_csv(csv.as_string(), opt);
  } catch (const CsvImportError& e) {
    svc::value_error("csv", e.what());
  }
  const std::set<std::string> symbols(table.symbols.begin(), table.symbols.end());
  const auto classes = symbol_map(body, "asset_classes", symbols);
  const auto sectors = symbol_map(body, "sectors", symbols);
  for (const auto& [sym, cls] : classes)
    if (!is_asset_class(cls))
      svc::value_error("asset_classes." + sym,
                       "'" + cls + "' is not one of equity, bond, commodity, real_estate, cash, other");

  Dataset d;
  d.name = name;
  d.source = "import";
  d.synthetic = false;
  for (const std::string& sym : table.symbols) {
    Asset a{sym, sym, "other", "Unclassified"};
    for (const auto& [s, c] : classes)
      if (s == sym) a.asset_class = c;
    for (const auto& [s, sec] : sectors)
      if (s == sym && !svc::trim(sec).empty()) a.sector = std::string(svc::trim(sec)).substr(0, kMaxNameLength);
    d.assets.push_back(std::move(a));
  }
  d.dates = std::move(table.dates);
  d.prices = std::move(table.prices);
  const auto stored = ws.add_dataset(std::move(d));
  Json out = Json::object();
  out["dataset"] = dataset_summary_json(*stored);
  out["report"] = report_json(table.report);
  return HttpResponse::json(out, 201);
}

struct PortfolioRequest {
  Portfolio portfolio;
  PortfolioEdit edit;
};

/// The body of POST /api/portfolios and PUT /api/portfolios/:id. A ledger
/// portfolio sends "transactions" instead of "holdings" and "cash".
PortfolioRequest portfolio_from_request(const HttpRequest& req, const Workspace& ws) {
  const Json body = req.json();
  PortfolioRequest r;
  Portfolio& p = r.portfolio;
  p.name = svc::required_string(body, "name", kMaxNameLength);
  p.dataset = svc::required_string(body, "dataset", 64);
  const auto ds = require_dataset(ws, p.dataset, "dataset");
  const Json& holdings = body["holdings"];
  if (!holdings.is_null()) p.holdings = parse_holdings(holdings, *ds, "holdings");
  p.cash = svc::number_field(body, "cash", 0.0, 0.0, 1e15);
  const Json& txs = body["transactions"];
  r.edit.holdings = !holdings.is_null() || !body["cash"].is_null();
  r.edit.transactions = !txs.is_null();
  if (r.edit.transactions) p.transactions = parse_transactions(txs, *ds, "transactions");
  if (!p.transactions.empty() && r.edit.holdings)
    svc::value_error("transactions", "give either 'transactions' or 'holdings' and 'cash', not both: a ledger "
                                     "portfolio's holdings and cash come from replaying its transactions");
  return r;
}

Json priced_portfolio(const Portfolio& p, const Workspace& ws) {
  const auto ds = ws.dataset(p.dataset);
  return portfolio_json(p, ds.get());
}

}  // namespace

void register_workspace_routes(net::Router& router, Workspace& ws) {
  Workspace* w = &ws;

  router.get("/api/datasets", [w](const HttpRequest&) {
    Json list = Json::array();
    for (const auto& d : w->datasets()) list.push_back(dataset_summary_json(*d));
    Json out = Json::object();
    out["datasets"] = std::move(list);
    return HttpResponse::json(out);
  });

  router.post("/api/datasets/import", [w](const HttpRequest& req) { return import_dataset(req, *w); });

  router.get("/api/datasets/:id", [w](const HttpRequest& req) {
    const std::string& id = req.param("id");
    const auto d = w->dataset(id);
    if (!d) throw ApiError::not_found("dataset '" + id + "' not found");
    return HttpResponse::json(dataset_json(*d));
  });

  router.del("/api/datasets/:id", [w](const HttpRequest& req) {
    const std::string& id = req.param("id");
    if (!w->remove_dataset(id)) throw ApiError::not_found("dataset '" + id + "' not found");
    return HttpResponse::no_content();
  });

  router.get("/api/portfolios", [w](const HttpRequest&) {
    Json list = Json::array();
    for (const Portfolio& p : w->portfolios()) list.push_back(priced_portfolio(p, *w));
    Json out = Json::object();
    out["portfolios"] = std::move(list);
    return HttpResponse::json(out);
  });

  router.post("/api/portfolios", [w](const HttpRequest& req) {
    const Portfolio p = w->create_portfolio(portfolio_from_request(req, *w).portfolio);
    return HttpResponse::json(priced_portfolio(p, *w), 201);
  });

  router.get("/api/portfolios/:id", [w](const HttpRequest& req) {
    const std::string& id = req.param("id");
    const auto p = w->portfolio(id);
    if (!p) throw ApiError::not_found("portfolio '" + id + "' not found");
    return HttpResponse::json(priced_portfolio(*p, *w));
  });

  router.put("/api/portfolios/:id", [w](const HttpRequest& req) {
    const std::string& id = req.param("id");
    if (!w->portfolio(id)) throw ApiError::not_found("portfolio '" + id + "' not found");
    PortfolioRequest r = portfolio_from_request(req, *w);
    const auto p = w->update_portfolio(id, std::move(r.portfolio), r.edit);
    if (!p) throw ApiError::not_found("portfolio '" + id + "' not found");
    return HttpResponse::json(priced_portfolio(*p, *w));
  });

  router.del("/api/portfolios/:id", [w](const HttpRequest& req) {
    const std::string& id = req.param("id");
    if (!w->remove_portfolio(id)) throw ApiError::not_found("portfolio '" + id + "' not found");
    return HttpResponse::no_content();
  });
}

}  // namespace qm::app
