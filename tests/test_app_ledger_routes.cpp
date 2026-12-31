#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/demo_data.hpp"
#include "qm/app/ledger.hpp"
#include "qm/app/workspace.hpp"
#include "qm/net/http.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;
namespace fs = std::filesystem;

namespace {

struct TempDir {
  fs::path path;
  TempDir() {
    static std::atomic<int> counter{0};
    std::random_device rd;
    path = fs::temp_directory_path() / ("qm_app_ledger_" + std::to_string(rd()) + "_" + std::to_string(counter++));
    fs::remove_all(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct Api {
  net::Router router;
  explicit Api(Workspace& ws) {
    register_workspace_routes(router, ws);
    register_ledger_routes(router, ws);
  }
  HttpResponse call(const std::string& method, const std::string& path, const std::string& body = "") {
    HttpRequest req;
    req.method = method;
    req.path = path;
    req.target = path;
    req.body = body;
    req.headers = {{"content-type", "application/json"}};
    auto r = router.dispatch(req);
    REQUIRE(r.has_value());
    return *r;
  }
  HttpResponse call(const std::string& method, const std::string& path, const char* body) {
    return call(method, path, std::string(body));
  }
  HttpResponse call(const std::string& method, const std::string& path, const Json& body) {
    return call(method, path, body.dump());
  }
};

Json body(const HttpResponse& r) { return r.body.empty() ? Json() : Json::parse(r.body); }
std::string error_code(const HttpResponse& r) { return body(r)["error"]["code"].as_string(); }
std::string error_message(const HttpResponse& r) { return body(r)["error"]["message"].as_string(); }
bool mentions(const HttpResponse& r, const std::string& s) { return error_message(r).find(s) != std::string::npos; }

/// A small ledger on the demo dataset: 10,000 in, two buys, a later sale.
const char* kLedger = R"([
  {"date": "2018-01-02", "type": "deposit", "amount": 10000},
  {"date": "2018-01-02", "type": "buy", "symbol": "TECH-1", "shares": 20},
  {"date": "2018-01-02", "type": "buy", "symbol": "BOND-AGG", "shares": 30, "price": 110, "fee": 2},
  {"date": "2019-06-03", "type": "deposit", "amount": 2000, "note": "bonus"},
  {"date": "2020-03-02", "type": "sell", "symbol": "TECH-1", "shares": 5},
  {"date": "2021-12-15", "type": "dividend", "symbol": "BOND-AGG", "amount": 40}
])";

std::string make_ledger_portfolio(Api& api, const std::string& name = "Ledger") {
  Json p = Json::object();
  p["name"] = name;
  p["dataset"] = "demo";
  p["transactions"] = Json::parse(kLedger);
  const HttpResponse r = api.call("POST", "/api/portfolios", p);
  REQUIRE(r.status == 201);
  return body(r)["id"].as_string();
}

double close_of(const Dataset& ds, const std::string& sym, const std::string& date) {
  return ds.prices[*ds.find(sym)][*calendar_index(ds, date)];
}

bool has_keys(const Json& j, std::initializer_list<const char*> keys) {
  bool ok = j.is_object();
  for (const char* k : keys) {
    if (!j.contains(k)) {
      std::fprintf(stderr, "missing key '%s'\n", k);
      ok = false;
    }
  }
  return ok;
}

}  // namespace

TEST_CASE("app/ledger routes: portfolios with transactions derive holdings and cash") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  const auto demo = ws.dataset("demo");
  const std::string id = make_ledger_portfolio(api);
  const Json p = body(api.call("GET", "/api/portfolios/" + id));
  REQUIRE(p["transactions"].is_array());
  CHECK_EQ(p["transactions"].size(), std::size_t{6});
  CHECK_EQ(p["transactions"].at(0)["id"].as_string(), std::string("t1"));
  CHECK_EQ(p["transactions"].at(5)["id"].as_string(), std::string("t6"));
  // The price of the first buy defaults to the day's close.
  const double px = close_of(*demo, "TECH-1", "2018-01-02");
  CHECK_NEAR(p["transactions"].at(1)["price"].as_number(), px, 1e-12);
  CHECK_NEAR(p["transactions"].at(1)["value"].as_number(), 20 * px, 1e-9);
  CHECK(p["transactions"].at(0)["symbol"].is_null());
  // Holdings in order of first purchase, cash from the replay.
  REQUIRE(p["holdings"].size() == 2u);
  CHECK_EQ(p["holdings"].at(0)["symbol"].as_string(), std::string("TECH-1"));
  CHECK_NEAR(p["holdings"].at(0)["shares"].as_number(), 15, 1e-12);
  CHECK_NEAR(p["holdings"].at(1)["shares"].as_number(), 30, 1e-12);
  const double sell = 5 * close_of(*demo, "TECH-1", "2020-03-02");
  CHECK_NEAR(p["cash"].as_number(), 12000 - 20 * px - 3302 + sell + 40, 1e-6);

  // GET .../transactions
  const Json list = body(api.call("GET", "/api/portfolios/" + id + "/transactions"));
  CHECK(has_keys(list, {"portfolio", "transactions", "count"}));
  CHECK_EQ(list["count"].as_number(), 6.0);

  // Name-only edits keep the ledger; hand-entered holdings are refused.
  Json rename = Json::object();
  rename["name"] = "Renamed";
  rename["dataset"] = "demo";
  const HttpResponse ok = api.call("PUT", "/api/portfolios/" + id, rename);
  CHECK_EQ(ok.status, 200);
  CHECK_EQ(body(ok)["transactions"].size(), std::size_t{6});
  CHECK_EQ(body(ok)["name"].as_string(), std::string("Renamed"));
  Json hand = rename;
  hand["holdings"] = Json::parse(R"([{"symbol": "TECH-1", "shares": 1}])");
  const HttpResponse conflict = api.call("PUT", "/api/portfolios/" + id, hand);
  CHECK_EQ(conflict.status, 409);
  CHECK_EQ(error_code(conflict), std::string("conflict"));
  CHECK(mentions(conflict, "ledger"));
  Json cash_only = rename;
  cash_only["cash"] = 5;
  CHECK_EQ(api.call("PUT", "/api/portfolios/" + id, cash_only).status, 409);
  // Both at once is a 422.
  Json both = hand;
  both["transactions"] = Json::parse(kLedger);
  const HttpResponse b = api.call("PUT", "/api/portfolios/" + id, both);
  CHECK_EQ(b.status, 422);
  CHECK(mentions(b, "not both"));
  // A transaction list replaces the ledger.
  Json replace = rename;
  replace["transactions"] = Json::parse(R"([{"date": "2019-01-02", "type": "deposit", "amount": 500}])");
  const Json replaced = body(api.call("PUT", "/api/portfolios/" + id, replace));
  CHECK_EQ(replaced["transactions"].size(), std::size_t{1});
  CHECK_EQ(replaced["holdings"].size(), std::size_t{0});
  CHECK_NEAR(replaced["cash"].as_number(), 500, 1e-12);
  // An empty list ends the ledger; the portfolio then takes holdings again.
  replace["transactions"] = Json::array();
  CHECK_EQ(body(api.call("PUT", "/api/portfolios/" + id, replace))["transactions"].size(), std::size_t{0});
  CHECK_EQ(api.call("PUT", "/api/portfolios/" + id, hand).status, 200);
}

TEST_CASE("app/ledger routes: invalid ledgers are 422s naming the transaction") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  Json p = Json::object();
  p["name"] = "Bad";
  p["dataset"] = "demo";
  // A sale of more than is held.
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "deposit", "amount": 1000},
                                     {"date": "2018-01-02", "type": "buy", "symbol": "BOND-AGG", "shares": 2},
                                     {"date": "2018-02-01", "type": "sell", "symbol": "BOND-AGG", "shares": 3}])");
  HttpResponse r = api.call("POST", "/api/portfolios", p);
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "field 'transactions[2]'"));
  CHECK(mentions(r, "only 2 are held"));
  // Negative cash.
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "deposit", "amount": 100},
                                     {"date": "2018-01-02", "type": "buy", "symbol": "TECH-1", "shares": 1}])");
  r = api.call("POST", "/api/portfolios", p);
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "field 'transactions[1]'"));
  CHECK(mentions(r, "leaves cash at -"));
  // A date off the calendar, with the nearest trading days.
  p["transactions"] = Json::parse(R"([{"date": "2018-01-06", "type": "deposit", "amount": 100}])");
  r = api.call("POST", "/api/portfolios", p);
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "field 'transactions[0].date'"));
  CHECK(mentions(r, "2018-01-05 and 2018-01-08"));
  // Field types and domains.
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "gift", "amount": 100}])");
  CHECK_EQ(api.call("POST", "/api/portfolios", p).status, 422);
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "deposit", "amount": "100"}])");
  CHECK_EQ(api.call("POST", "/api/portfolios", p).status, 400);
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "buy", "symbol": "NOPE", "shares": 1}])");
  r = api.call("POST", "/api/portfolios", p);
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "transactions[0].symbol"));
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "buy", "symbol": "TECH-1"}])");
  CHECK_EQ(api.call("POST", "/api/portfolios", p).status, 400);
  p["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "deposit", "amount": 0}])");
  CHECK_EQ(api.call("POST", "/api/portfolios", p).status, 422);
  p["transactions"] = Json::parse(R"({"date": "2018-01-02"})");
  CHECK_EQ(api.call("POST", "/api/portfolios", p).status, 400);
  CHECK_EQ(ws.portfolios().size(), std::size_t{1});  // only the demo portfolio
}

TEST_CASE("app/ledger routes: append, delete and start a ledger") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  const std::string id = make_ledger_portfolio(api);
  const std::string base = "/api/portfolios/" + id + "/transactions";
  // One transaction, the body being the transaction.
  HttpResponse r = api.call("POST", base, R"({"date": "2022-01-03", "type": "fee", "amount": 25, "note": "custody"})");
  CHECK_EQ(r.status, 201);
  Json j = body(r);
  CHECK(has_keys(j, {"portfolio", "transactions", "count", "added"}));
  CHECK_EQ(j["added"].at(0).as_string(), std::string("t7"));
  // Several at once, out of date order: stored in replay order.
  r = api.call("POST", base,
               R"({"transactions": [{"date": "2023-05-01", "type": "buy", "symbol": "GOLD-SPOT", "shares": 1},
                                    {"date": "2023-04-03", "type": "deposit", "amount": 5000}]})");
  CHECK_EQ(r.status, 201);
  j = body(r);
  CHECK_EQ(j["added"].size(), std::size_t{2});
  CHECK_EQ(j["count"].as_number(), 9.0);
  const Json& txs = j["transactions"];
  for (std::size_t k = 1; k < txs.size(); ++k)
    CHECK(txs.at(k - 1)["date"].as_string() <= txs.at(k)["date"].as_string());
  CHECK_EQ(j["portfolio"]["holdings"].size(), std::size_t{3});
  // Rejected appends name the new transaction and leave the ledger unchanged.
  r = api.call("POST", base, R"({"date": "2023-05-02", "type": "sell", "symbol": "GOLD-SPOT", "shares": 2})");
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "the new transaction"));
  r = api.call("POST", base, R"({"transactions": [{"date": "2023-05-02", "type": "withdrawal", "amount": 1},
                                                  {"date": "2023-05-02", "type": "withdrawal", "amount": 1e9}]})");
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "field 'transactions[1]'"));
  r = api.call("POST", base, R"({"date": "2031-01-02", "type": "deposit", "amount": 1})");
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "field 'date'"));
  CHECK_EQ(body(api.call("GET", base))["count"].as_number(), 9.0);

  // Delete: unknown ids, deletions that break the ledger, and good ones.
  CHECK_EQ(api.call("DELETE", base + "/t99").status, 404);
  CHECK_EQ(api.call("DELETE", "/api/portfolios/nope/transactions/t1").status, 404);
  r = api.call("DELETE", base + "/t1");  // the opening deposit funds everything
  CHECK_EQ(r.status, 409);
  CHECK(mentions(r, "cannot delete transaction t1"));
  r = api.call("DELETE", base + "/t5");  // the sale of 5 TECH-1
  CHECK_EQ(r.status, 200);
  j = body(r);
  CHECK_EQ(j["removed"].as_string(), std::string("t5"));
  CHECK_NEAR(j["portfolio"]["holdings"].at(0)["shares"].as_number(), 20, 1e-12);
  // Ids are never reused.
  r = api.call("POST", base, R"({"date": "2024-01-02", "type": "deposit", "amount": 10})");
  CHECK_EQ(body(r)["added"].at(0).as_string(), std::string("t10"));

  // A hand-entered portfolio takes no transactions until its ledger is started.
  const std::string demo_id = ws.portfolios().front().id;
  const Portfolio demo = ws.portfolios().front();
  const std::string dbase = "/api/portfolios/" + demo_id;
  r = api.call("POST", dbase + "/transactions", R"({"date": "2024-01-02", "type": "deposit", "amount": 10})");
  CHECK_EQ(r.status, 409);
  CHECK(mentions(r, "ledger/start"));
  r = api.call("POST", dbase + "/ledger/start", R"({"date": "2024-01-06"})");
  CHECK_EQ(r.status, 422);
  r = api.call("POST", dbase + "/ledger/start", R"({"date": "2024-01-02"})");
  CHECK_EQ(r.status, 201);
  j = body(r);
  CHECK_EQ(j["count"].as_number(), static_cast<double>(demo.holdings.size() + 1));
  CHECK_EQ(j["transactions"].at(0)["type"].as_string(), std::string("deposit"));
  // The holdings and cash are unchanged.
  REQUIRE(j["portfolio"]["holdings"].size() == demo.holdings.size());
  for (std::size_t k = 0; k < demo.holdings.size(); ++k) {
    CHECK_EQ(j["portfolio"]["holdings"].at(k)["symbol"].as_string(), demo.holdings.at(k).symbol);
    CHECK_NEAR(j["portfolio"]["holdings"].at(k)["shares"].as_number(), demo.holdings.at(k).shares, 1e-9);
  }
  CHECK_NEAR(j["portfolio"]["cash"].as_number(), demo.cash, 1e-6);
  CHECK_EQ(api.call("POST", dbase + "/ledger/start", R"({"date": "2024-01-02"})").status, 409);
  CHECK_EQ(api.call("POST", dbase + "/ledger/start", R"({"date": "2020-01-02", "replace": true})").status, 201);
  CHECK_EQ(api.call("POST", "/api/portfolios/nope/ledger/start", R"({"date": "2020-01-02"})").status, 404);
}

TEST_CASE("app/ledger routes: CSV import") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  Json p = Json::object();
  p["name"] = "Imported";
  p["dataset"] = "demo";
  const std::string id = body(api.call("POST", "/api/portfolios", p))["id"].as_string();
  const std::string url = "/api/portfolios/" + id + "/transactions/import";
  Json req = Json::object();
  req["csv"] =
      "Date,Action,Symbol,Quantity,Price,Fees,Amount\n"
      "2019-03-01,Deposit,,,,,5000\n"
      "2019-03-01,Buy,TECH-1,10,,1,\n"
      "2019-03-02,Buy,BOND-AGG,5,,,\n"  // a Saturday: moved to 2019-03-04
      "2019-09-02,Sell,TECH-1,4,,1,\n";
  HttpResponse r = api.call("POST", url, req);
  CHECK_EQ(r.status, 201);
  Json j = body(r);
  CHECK(has_keys(j, {"portfolio", "transactions", "count", "added", "report"}));
  CHECK(has_keys(j["report"], {"rows_read", "imported", "mode", "date_format", "separator", "warnings"}));
  CHECK_EQ(j["count"].as_number(), 4.0);
  CHECK_EQ(j["report"]["warnings"].size(), std::size_t{1});
  CHECK_EQ(j["transactions"].at(2)["date"].as_string(), std::string("2019-03-04"));
  CHECK_NEAR(j["portfolio"]["holdings"].at(0)["shares"].as_number(), 6, 1e-12);
  // A row that does not replay names its line; one that does not parse too.
  req["csv"] = "date,type,symbol,shares\n2019-10-01,sell,TECH-1,1\n2019-10-02,sell,TECH-1,100\n";
  r = api.call("POST", url, req);
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "field 'csv': line 3"));
  req["csv"] = "date,type,amount\n2019-10-01,deposit,abc\n";
  r = api.call("POST", url, req);
  CHECK_EQ(r.status, 422);
  CHECK(mentions(r, "line 2"));
  // Replace mode.
  req["csv"] = "date,type,amount\n2019-10-01,deposit,100\n";
  req["mode"] = "replace";
  j = body(api.call("POST", url, req));
  CHECK_EQ(j["count"].as_number(), 1.0);
  CHECK_NEAR(j["portfolio"]["cash"].as_number(), 100, 1e-12);
  req["mode"] = "merge";
  CHECK_EQ(api.call("POST", url, req).status, 422);
  // Appending to hand-entered holdings needs an explicit replace.
  const std::string demo_id = ws.portfolios().front().id;
  req["mode"] = "append";
  CHECK_EQ(api.call("POST", "/api/portfolios/" + demo_id + "/transactions/import", req).status, 409);
}

TEST_CASE("app/ledger routes: performance contract") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  const std::string id = make_ledger_portfolio(api);
  Json req = Json::object();
  req["portfolio"] = id;
  req["benchmark"] = "BOND-AGG";
  req["lot_method"] = "hifo";
  const HttpResponse r = api.call("POST", "/api/performance", req);
  REQUIRE(r.status == 200);
  const Json j = body(r);
  CHECK(has_keys(j, {"portfolio", "dataset", "synthetic", "start", "end", "period_days", "years", "annualised",
                     "lot_method", "flow_timing", "transactions", "benchmark", "series", "returns", "summary", "risk",
                     "calendar", "realised", "lots", "unrealised", "positions", "methods", "notes"}));
  CHECK_EQ(j["start"].as_string(), std::string("2018-01-02"));
  CHECK_EQ(j["lot_method"].as_string(), std::string("hifo"));
  CHECK(j["synthetic"].as_bool());
  CHECK(has_keys(j["benchmark"], {"kind", "symbol", "label", "exhausted_on"}));
  CHECK_EQ(j["benchmark"]["symbol"].as_string(), std::string("BOND-AGG"));
  CHECK(has_keys(j["series"], {"value", "invested", "cash", "benchmark", "twr", "drawdown"}));
  for (const char* s : {"value", "invested", "cash", "benchmark"}) {
    CHECK(j["series"][s]["dates"].size() <= 1000u);
    CHECK_EQ(j["series"][s]["dates"].size(), j["series"][s]["values"].size());
  }
  CHECK(has_keys(j["returns"], {"twr_total", "twr_ann", "mwr_total", "mwr_ann", "benchmark_twr_total",
                                "benchmark_twr_ann", "benchmark_mwr_total", "benchmark_mwr_ann"}));
  CHECK(j["returns"]["twr_ann"].is_number());
  CHECK(j["returns"]["mwr_ann"].is_number());
  CHECK(has_keys(j["summary"], {"value", "cash", "deposits", "withdrawals", "net_contributions", "gain", "dividends",
                                "fees", "benchmark_value", "cash_weight_avg"}));
  CHECK_NEAR(j["summary"]["deposits"].as_number(), 12000, 1e-9);
  CHECK_NEAR(j["summary"]["gain"].as_number(),
             j["summary"]["value"].as_number() - j["summary"]["net_contributions"].as_number(), 1e-6);
  CHECK(has_keys(j["risk"], {"max_drawdown", "peak", "trough", "recovery", "ann_vol"}));
  // Calendar: one entry per year, twelve months each, null before the start.
  const Json& cal = j["calendar"];
  REQUIRE(cal.size() >= 7u);
  CHECK_EQ(cal.at(0)["year"].as_number(), 2018.0);
  for (std::size_t y = 0; y < cal.size(); ++y) CHECK_EQ(cal.at(y)["months"].size(), std::size_t{12});
  CHECK(cal.at(0)["months"].at(0).is_number());
  CHECK(cal.at(cal.size() - 1)["months"].at(11).is_null());  // the demo data ends in 2025
  // Realised: one sale in 2020, short or long by holding period (bought 2018: long).
  CHECK(has_keys(j["realised"], {"total", "short_term", "long_term", "by_year", "sales"}));
  CHECK_EQ(j["realised"]["by_year"].size(), std::size_t{1});
  CHECK_EQ(j["realised"]["by_year"].at(0)["year"].as_number(), 2020.0);
  CHECK_NEAR(j["realised"]["short_term"].as_number(), 0, 1e-12);
  // Lots: TECH-1 and BOND-AGG.
  REQUIRE(j["lots"].size() == 2u);
  CHECK(has_keys(j["lots"].at(0), {"symbol", "transaction", "opened", "shares", "cost_per_share", "cost_basis", "price",
                                "value", "unrealised", "unrealised_pct", "holding_days", "term"}));
  CHECK_EQ(j["lots"].at(0)["term"].as_string(), std::string("long"));
  CHECK_NEAR(j["lots"].at(1)["cost_per_share"].as_number(), (30 * 110 + 2) / 30.0, 1e-9);
  CHECK_EQ(j["methods"].size(), std::size_t{4});
  // Realised plus unrealised is the same under every method.
  const double total0 =
      j["methods"].at(0)["realised_total"].as_number() + j["methods"].at(0)["unrealised"].as_number();
  for (std::size_t m = 1; m < 4; ++m)
    CHECK_NEAR(j["methods"].at(m)["realised_total"].as_number() + j["methods"].at(m)["unrealised"].as_number(), total0,
               1e-6);
  CHECK(j["notes"].size() >= 3u);
  for (std::size_t k = 0; k < j["notes"].size(); ++k) {
    const std::string n = j["notes"].at(k).as_string();
    CHECK(n.find("nan") == std::string::npos && n.find("inf%") == std::string::npos);
  }
  // Deterministic.
  CHECK(api.call("POST", "/api/performance", req).body == r.body);

  // Inline ledgers, defaults and errors.
  Json inl = Json::object();
  inl["dataset"] = "demo";
  inl["transactions"] = Json::parse(kLedger);
  const Json ij = body(api.call("POST", "/api/performance", inl));
  CHECK_EQ(ij["benchmark"]["kind"].as_string(), std::string("equal_weight"));
  CHECK(ij["portfolio"].is_null());
  CHECK_NEAR(ij["returns"]["twr_total"].as_number(), body(r)["returns"]["twr_total"].as_number(), 1e-12);
  inl["transactions"] = Json::parse(R"([{"date": "2018-01-02", "type": "sell", "symbol": "TECH-1", "shares": 1}])");
  const HttpResponse bad = api.call("POST", "/api/performance", inl);
  CHECK_EQ(bad.status, 422);
  CHECK(mentions(bad, "transactions[0]"));
  req["lot_method"] = "random";
  CHECK_EQ(api.call("POST", "/api/performance", req).status, 422);
  req["lot_method"] = "fifo";
  req["benchmark"] = "NOPE";
  CHECK_EQ(api.call("POST", "/api/performance", req).status, 422);
  req["benchmark"] = "equal_weight";
  req["flow_timing"] = "noon";
  CHECK_EQ(api.call("POST", "/api/performance", req).status, 422);
  req["flow_timing"] = "end_of_day";
  CHECK_EQ(api.call("POST", "/api/performance", req).status, 200);
  // A portfolio without a ledger, an unknown one, and no selection.
  Json demo = Json::object();
  demo["portfolio"] = ws.portfolios().front().id;
  CHECK_EQ(api.call("POST", "/api/performance", demo).status, 409);
  demo["portfolio"] = "nope";
  CHECK_EQ(api.call("POST", "/api/performance", demo).status, 404);
  CHECK_EQ(api.call("POST", "/api/performance", "{}").status, 400);
  CHECK_EQ(api.call("POST", "/api/performance", "[").status, 400);
}

TEST_CASE("app/ledger routes: rebalance contract") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  const std::string id = make_ledger_portfolio(api);
  Json req = Json::object();
  req["portfolio"] = id;
  req["target"] = Json::parse(R"({"weights": {"TECH-1": 0.3, "BOND-AGG": 0.5, "UTIL-1": 0.2}})");
  req["cost_bps"] = 10;
  const HttpResponse r = api.call("POST", "/api/rebalance", req);
  REQUIRE(r.status == 200);
  const Json j = body(r);
  CHECK(has_keys(j, {"portfolio", "dataset", "synthetic", "as_of", "has_ledger", "options", "trades", "weights",
                     "cash_weight", "value", "value_after", "cash_before", "cash_after", "traded_value", "turnover",
                     "est_cost", "est_realised_gain", "max_abs_deviation", "max_abs_deviation_before", "notes"}));
  CHECK(j["has_ledger"].as_bool());
  REQUIRE(j["trades"].size() >= 2u);
  for (std::size_t k = 0; k < j["trades"].size(); ++k) {
    const Json& t = j["trades"].at(k);
    CHECK(has_keys(t, {"symbol", "side", "shares", "price", "value", "cost", "est_realised_gain"}));
    CHECK_EQ(t["shares"].as_number(), std::round(t["shares"].as_number()));
    CHECK(t["side"].as_string() == "buy" || t["est_realised_gain"].is_number());
  }
  CHECK(j["cash_after"].as_number() >= 0.0);
  CHECK(j["max_abs_deviation"].as_number() <= 0.02 + 1e-9);
  REQUIRE(j["weights"].size() == 3u);
  CHECK(has_keys(j["weights"].at(0), {"symbol", "target", "before", "after", "outside_before", "outside_after"}));
  CHECK_NEAR(j["weights"].at(2)["before"].as_number(), 0, 1e-12);  // UTIL-1 is not held yet
  CHECK(api.call("POST", "/api/rebalance", req).body == r.body);
  // Inline holdings: gains unknown, and the note says so.
  Json inl = Json::object();
  inl["dataset"] = "demo";
  inl["holdings"] = Json::parse(R"([{"symbol": "TECH-1", "shares": 100}])");
  inl["target"] = Json::parse(R"({"weights": {"TECH-1": 1, "BOND-AGG": 1}})");
  inl["whole_shares"] = false;
  const Json ij = body(api.call("POST", "/api/rebalance", inl));
  CHECK(!ij["has_ledger"].as_bool());
  CHECK(ij["est_realised_gain"].is_null());
  CHECK_NEAR(ij["weights"].at(0)["after"].as_number(), 0.5, 1e-9);
  bool unknown_note = false;
  for (std::size_t k = 0; k < ij["notes"].size(); ++k)
    unknown_note = unknown_note || ij["notes"].at(k).as_string().find("no ledger") != std::string::npos;
  CHECK(unknown_note);
  // Errors.
  Json bad = req;
  bad["target"] = Json::parse(R"({"weights": {"NOPE": 1}})");
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 422);
  bad["target"] = Json::parse(R"({"weights": {"TECH-1": 0}})");
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 422);
  bad["target"] = Json::parse(R"({"weights": {"TECH-1": -1, "BOND-AGG": 2}})");
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 422);
  bad["target"] = Json::parse(R"({"weights": {"TECH-1": "a lot"}})");
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 400);
  bad = Json::object();
  bad["portfolio"] = id;
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 400);
  bad = req;
  bad["band"] = 2;
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 422);
  bad = req;
  bad["portfolio"] = "nope";
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 404);
  // A portfolio with nothing in it.
  Json empty = Json::object();
  empty["name"] = "Empty";
  empty["dataset"] = "demo";
  bad = req;
  bad["portfolio"] = body(api.call("POST", "/api/portfolios", empty))["id"];
  CHECK_EQ(api.call("POST", "/api/rebalance", bad).status, 422);
}

TEST_CASE("app/ledger routes: ledgers persist and old files still load") {
  TempDir tmp;
  std::string id;
  Json before;
  {
    Workspace ws(tmp.path);
    Api api(ws);
    id = make_ledger_portfolio(api);
    api.call("POST", "/api/portfolios/" + id + "/transactions",
             R"({"date": "2022-01-03", "type": "fee", "amount": 5})");
    api.call("DELETE", "/api/portfolios/" + id + "/transactions/t6");
    before = body(api.call("GET", "/api/portfolios/" + id));
  }
  {
    Workspace ws(tmp.path);
    Api api(ws);
    CHECK(ws.load_warnings().empty());
    const Json after = body(api.call("GET", "/api/portfolios/" + id));
    CHECK(after == before);
    CHECK_EQ(after["transactions"].size(), std::size_t{6});
    // The next id continues after the highest one.
    const Json j = body(api.call("POST", "/api/portfolios/" + id + "/transactions",
                                 R"({"date": "2022-02-01", "type": "deposit", "amount": 5})"));
    CHECK_EQ(j["added"].at(0).as_string(), std::string("t8"));
  }
  {
    // A file written before ledgers existed: no "transactions" member.
    const fs::path file = tmp.path / "portfolios" / "0a1b2c3d.json";
    std::ofstream(file) << R"({"format": 1, "id": "0a1b2c3d", "name": "Old file", "dataset": "demo",
      "holdings": [{"symbol": "TECH-1", "shares": 7}], "cash": 250.5,
      "created_at": "2024-01-01T00:00:00Z", "updated_at": "2024-01-01T00:00:00Z"})";
    // And a stored ledger that no longer replays is skipped with a warning.
    std::ofstream(tmp.path / "portfolios" / "0badf00d.json") << R"({"format": 1, "id": "0badf00d", "name": "Broken",
      "dataset": "demo", "holdings": [], "cash": 0, "transactions": [
        {"id": "t1", "date": "2018-01-02", "type": "sell", "symbol": "TECH-1", "shares": 1, "price": 10, "fee": 0}],
      "created_at": "2024-01-01T00:00:00Z", "updated_at": "2024-01-01T00:00:00Z"})";
    Workspace ws(tmp.path);
    Api api(ws);
    CHECK_EQ(ws.load_warnings().size(), std::size_t{1});
    CHECK(ws.load_warnings().front().find("0badf00d") != std::string::npos);
    const HttpResponse r = api.call("GET", "/api/portfolios/0a1b2c3d");
    REQUIRE(r.status == 200);
    const Json old = body(r);
    CHECK_EQ(old["transactions"].size(), std::size_t{0});
    CHECK_NEAR(old["holdings"].at(0)["shares"].as_number(), 7, 1e-12);
    CHECK_NEAR(old["cash"].as_number(), 250.5, 1e-12);
    // It can still be edited by hand, and can start a ledger.
    Json edit = Json::object();
    edit["name"] = "Old file";
    edit["dataset"] = "demo";
    edit["holdings"] = Json::parse(R"([{"symbol": "TECH-1", "shares": 8}])");
    CHECK_EQ(api.call("PUT", "/api/portfolios/0a1b2c3d", edit).status, 200);
    CHECK_EQ(api.call("POST", "/api/portfolios/0a1b2c3d/ledger/start", R"({"date": "2025-01-02"})").status, 201);
  }
  {
    Workspace ws(tmp.path);
    const auto p = ws.portfolio("0a1b2c3d");
    REQUIRE(p.has_value());
    CHECK_EQ(p->transactions.size(), std::size_t{2});
    CHECK_NEAR(p->holdings.front().shares, 8, 1e-12);
    // The stored file carries the ledger.
    std::ifstream in(tmp.path / "portfolios" / "0a1b2c3d.json");
    std::stringstream ss;
    ss << in.rdbuf();
    CHECK(Json::parse(ss.str())["transactions"].size() == 2u);
  }
}

TEST_CASE("app/ledger routes: the example ledger") {
  TempDir a, b;
  Json ja, jb;
  {
    Workspace ws(a.path);
    Api api(ws);
    const HttpResponse r = api.call("POST", "/api/ledger/example");
    CHECK_EQ(r.status, 201);
    ja = body(r);
    CHECK(ja["created"].as_bool());
    CHECK_EQ(ja["portfolio"]["name"].as_string(), std::string(kExampleLedgerName));
    CHECK(ja["portfolio"]["transactions"].size() > 150u);
    // Asking again returns the same portfolio.
    const HttpResponse again = api.call("POST", "/api/ledger/example");
    CHECK_EQ(again.status, 200);
    CHECK(!body(again)["created"].as_bool());
    CHECK_EQ(body(again)["portfolio"]["id"].as_string(), ja["portfolio"]["id"].as_string());
    Json req = Json::object();
    req["portfolio"] = ja["portfolio"]["id"];
    const Json perf = body(api.call("POST", "/api/performance", req));
    CHECK(perf["returns"]["mwr_ann"].is_number());
    CHECK(perf["realised"]["sales"].size() == 1u);
  }
  {
    Workspace ws(b.path);
    Api api(ws);
    jb = body(api.call("POST", "/api/ledger/example"));
  }
  CHECK(ja["portfolio"]["transactions"] == jb["portfolio"]["transactions"]);
  CHECK(ja["portfolio"]["holdings"] == jb["portfolio"]["holdings"]);
}
