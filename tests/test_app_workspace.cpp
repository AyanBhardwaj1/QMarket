#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/csv_import.hpp"
#include "qm/app/dates.hpp"
#include "qm/app/demo_data.hpp"
#include "qm/app/service_util.hpp"
#include "qm/app/workspace.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/stats/descriptive.hpp"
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
    path = fs::temp_directory_path() / ("qm_app_ws_" + std::to_string(rd()) + "_" + std::to_string(counter++));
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
    register_analytics_routes(router, ws);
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
  HttpResponse call(const std::string& method, const std::string& path, const Json& body) {
    return call(method, path, body.dump());
  }
};

Json body(const HttpResponse& r) { return r.body.empty() ? Json() : Json::parse(r.body); }

std::string error_code(const HttpResponse& r) { return body(r)["error"]["code"].as_string(); }
std::string error_message(const HttpResponse& r) { return body(r)["error"]["message"].as_string(); }

/// n business days from 2020-01-02 as day numbers.
std::vector<std::int64_t> business_days(std::size_t n) {
  std::vector<std::int64_t> d;
  std::int64_t day = *dates::parse_iso("2020-01-02");
  while (d.size() < n) {
    if (dates::is_business_day(day)) d.push_back(day);
    ++day;
  }
  return d;
}

std::string fmt_date(std::int64_t day, DateFormat f) {
  const dates::Civil c = dates::to_civil(day);
  char buf[32];
  switch (f) {
    case DateFormat::iso:
      std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", c.y, c.m, c.d);
      break;
    case DateFormat::ymd_slash:
      std::snprintf(buf, sizeof buf, "%04d/%02u/%02u", c.y, c.m, c.d);
      break;
    case DateFormat::mdy_slash:
      std::snprintf(buf, sizeof buf, "%02u/%02u/%04d", c.m, c.d, c.y);
      break;
    case DateFormat::dmy_slash:
      std::snprintf(buf, sizeof buf, "%02u/%02u/%04d", c.d, c.m, c.y);
      break;
    case DateFormat::dmy_dot:
      std::snprintf(buf, sizeof buf, "%02u.%02u.%04d", c.d, c.m, c.y);
      break;
  }
  return buf;
}

/// Smooth positive price path.
double price(std::size_t sym, std::size_t t) {
  return 50.0 + 10.0 * static_cast<double>(sym) +
         5.0 * std::sin(0.07 * static_cast<double>(t) + static_cast<double>(sym)) + 0.02 * static_cast<double>(t);
}

std::string num_text(double x, bool decimal_comma = false) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.4f", x);
  std::string s = buf;
  if (decimal_comma)
    for (char& c : s)
      if (c == '.') c = ',';
  return s;
}

bool numbers_finite(const Json& j) {
  switch (j.type()) {
    case Json::Type::Number:
      return std::isfinite(j.as_number());
    case Json::Type::Array:
      for (const Json& e : j.as_array())
        if (!numbers_finite(e)) return false;
      return true;
    case Json::Type::Object:
      for (const auto& [k, v] : j.as_object())
        if (!numbers_finite(v)) return false;
      return true;
    default:
      return true;
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Demo data
// ---------------------------------------------------------------------------

TEST_CASE("app/workspace: demo dataset is deterministic and well formed") {
  const Dataset a = make_demo_dataset(), b = make_demo_dataset();
  CHECK_EQ(a.n_assets(), std::size_t{12});
  CHECK_EQ(a.n_obs(), kDemoDays);
  CHECK(a.prices == b.prices);
  CHECK(a.dates == b.dates);
  CHECK(a.synthetic);
  CHECK(a.name.find("(synthetic)") != std::string::npos);
  CHECK(a.dates.front() == "2016-01-04");
  bool weekdays = true;
  for (const std::string& d : a.dates) weekdays = weekdays && dates::is_business_day(*dates::parse_iso(d));
  CHECK(weekdays);
  a.validate();  // throws on any non-positive price or misordered date
  double min_price = 1e300;
  for (const auto& p : a.prices)
    for (double v : p) min_price = std::min(min_price, v);
  CHECK(min_price > 0.0);
  const char* expected[] = {"TECH-1", "TECH-2", "HLTH-1",   "HLTH-2",    "ENRG-1",    "FINS-1",
                            "CONS-1", "UTIL-1", "BOND-AGG", "BOND-LONG", "GOLD-SPOT", "REIT-1"};
  for (std::size_t i = 0; i < 12; ++i) CHECK(a.assets[i].symbol == expected[i]);
  // Realised volatility and drift by asset class.
  for (std::size_t i = 0; i < a.n_assets(); ++i) {
    std::vector<double> r;
    for (std::size_t t = 1; t < a.n_obs(); ++t) r.push_back(std::log(a.prices[i][t] / a.prices[i][t - 1]));
    const double vol = qm::stats::stddev(r) * std::sqrt(252.0);
    const std::string& cls = a.assets[i].asset_class;
    if (cls == "equity" || cls == "real_estate") {
      CHECK(vol > 0.15 && vol < 0.30);
    } else if (cls == "bond") {
      CHECK(vol > 0.04 && vol < 0.12);
    } else {
      CHECK(vol > 0.12 && vol < 0.18);  // gold
    }
  }
  // The equity crash: the equity sleeve loses at least 20% over the crash leg.
  double crash = 0.0;
  for (std::size_t i = 0; i < 8; ++i) crash += (a.prices[i][1072] / a.prices[i][1049] - 1.0) / 8.0;
  CHECK(crash < -0.20);
  // The rate shock hurts long bonds more than aggregate bonds.
  CHECK(a.prices[9][1710] / a.prices[9][1649] < a.prices[8][1710] / a.prices[8][1649]);
}

TEST_CASE("app/workspace: first open creates the demo portfolio") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  CHECK(fs::exists(tmp.path / "datasets"));
  CHECK(fs::exists(tmp.path / "portfolios"));
  CHECK(fs::exists(tmp.path / "workspace.json"));
  const HttpResponse r = api.call("GET", "/api/portfolios");
  CHECK_EQ(r.status, 200);
  const Json list = body(r)["portfolios"];
  REQUIRE(list.size() == 1);
  const Json& p = list.at(0);
  CHECK(p["name"].as_string() == kDemoPortfolioName);
  CHECK(p["dataset"].as_string() == "demo");
  CHECK_EQ(p["cash"].as_number(), 2000.0);
  CHECK(p["value"].as_number() > 95000.0 && p["value"].as_number() < 110000.0);
  CHECK(p["as_of"].as_string() == make_demo_dataset().dates.back());
  CHECK_EQ(p["holdings"].size(), std::size_t{12});
  // About 60% equities, 30% bonds and 10% gold and real estate.
  const Dataset demo = make_demo_dataset();
  double eq = 0, bonds = 0, other = 0, total = 0;
  for (const Json& h : p["holdings"].as_array()) {
    const std::size_t i = *demo.find(h["symbol"].as_string());
    const double v = h["shares"].as_number() * demo.last_price(i);
    total += v;
    const std::string& cls = demo.assets[i].asset_class;
    (cls == "equity" ? eq : cls == "bond" ? bonds : other) += v;
  }
  CHECK_NEAR(eq / total, 0.60, 0.03);
  CHECK_NEAR(bonds / total, 0.30, 0.03);
  CHECK_NEAR(other / total, 0.10, 0.03);
}

// ---------------------------------------------------------------------------
// Datasets
// ---------------------------------------------------------------------------

TEST_CASE("app/datasets: list, get and demo protection") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  const Json list = body(api.call("GET", "/api/datasets"));
  REQUIRE(list["datasets"].size() == 1);
  const Json& s = list["datasets"].at(0);
  CHECK(s["id"].as_string() == "demo");
  CHECK(s["source"].as_string() == "demo");
  CHECK(s["synthetic"].as_bool());
  CHECK_EQ(s["n_obs"].as_int(), 2520);
  CHECK(s["start"].as_string() == "2016-01-04");
  CHECK_EQ(s["symbols"].size(), std::size_t{12});

  const HttpResponse g = api.call("GET", "/api/datasets/demo");
  CHECK_EQ(g.status, 200);
  const Json d = body(g);
  CHECK_EQ(d["assets"].size(), std::size_t{12});
  CHECK(d["assets"].at(8)["name"].as_string() == "Aggregate bonds");
  CHECK(d["assets"].at(8)["asset_class"].as_string() == "bond");
  CHECK(d["assets"].at(10)["asset_class"].as_string() == "commodity");
  CHECK(d["assets"].at(11)["asset_class"].as_string() == "real_estate");
  CHECK_EQ(d["dates"].size(), std::size_t{2520});
  CHECK_EQ(d["prices"]["TECH-1"].size(), std::size_t{2520});

  CHECK_EQ(api.call("GET", "/api/datasets/nope").status, 404);
  const HttpResponse del = api.call("DELETE", "/api/datasets/demo");
  CHECK_EQ(del.status, 409);
  CHECK(error_code(del) == "conflict");
  CHECK_EQ(api.call("DELETE", "/api/datasets/0badf00d").status, 404);
  CHECK_EQ(api.call("PATCH", "/api/datasets/demo").status, 405);
}

TEST_CASE("app/datasets: import, report, delete and validation") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  const auto days = business_days(80);
  std::string csv = "Date,AAA,BBB\n";
  for (std::size_t t = 0; t < days.size(); ++t) {
    std::string a = num_text(price(0, t)), b = num_text(price(1, t));
    if (t == 10) a = "";     // missing
    if (t == 20) b = "-3";   // non-positive
    if (t == 30) a = "abc";  // not a number
    csv += fmt_date(days[t], DateFormat::iso) + "," + a + "," + b + "\n";
  }
  Json req = Json::object();
  req["name"] = "Two stocks";
  req["csv"] = csv;
  req["asset_classes"]["AAA"] = "equity";
  req["sectors"]["BBB"] = "Industrials";
  const HttpResponse r = api.call("POST", "/api/datasets/import", req);
  REQUIRE(r.status == 201);
  const Json out = body(r);
  const Json& ds = out["dataset"];
  CHECK(ds["source"].as_string() == "import");
  CHECK(!ds["synthetic"].as_bool());
  CHECK_EQ(ds["n_obs"].as_int(), 77);
  CHECK_EQ(ds["id"].as_string().size(), std::size_t{8});
  const Json& rep = out["report"];
  CHECK_EQ(rep["rows_read"].as_int(), 80);
  CHECK_EQ(rep["rows_used"].as_int(), 77);
  REQUIRE(rep["dropped"].size() == 3);
  CHECK_EQ(rep["dropped"].at(0)["row"].as_int(), 12);  // header is line 1, t = 10 is line 12
  CHECK(rep["dropped"].at(0)["reason"].as_string().find("AAA: missing price") != std::string::npos);
  CHECK(rep["dropped"].at(1)["reason"].as_string().find("non-positive") != std::string::npos);
  CHECK(rep["dropped"].at(2)["reason"].as_string().find("not a number") != std::string::npos);
  CHECK(rep["warnings"].is_array());

  const std::string id = ds["id"].as_string();
  const Json full = body(api.call("GET", "/api/datasets/" + id));
  CHECK(full["assets"].at(0)["asset_class"].as_string() == "equity");
  CHECK(full["assets"].at(1)["asset_class"].as_string() == "other");
  CHECK(full["assets"].at(1)["sector"].as_string() == "Industrials");
  CHECK_EQ(body(api.call("GET", "/api/datasets"))["datasets"].size(), std::size_t{2});
  CHECK(fs::exists(tmp.path / "datasets" / (id + ".json")));

  // Validation.
  Json bad = req;
  bad["asset_classes"]["AAA"] = "crypto";
  CHECK_EQ(api.call("POST", "/api/datasets/import", bad).status, 422);
  bad = req;
  bad["asset_classes"] = Json::object();
  bad["asset_classes"]["ZZZ"] = "equity";
  CHECK_EQ(api.call("POST", "/api/datasets/import", bad).status, 422);
  bad = req;
  bad.erase("csv");
  CHECK_EQ(api.call("POST", "/api/datasets/import", bad).status, 400);
  bad = req;
  bad["csv"] = 5;
  CHECK_EQ(api.call("POST", "/api/datasets/import", bad).status, 400);
  bad = req;
  bad["name"] = "  ";
  CHECK_EQ(api.call("POST", "/api/datasets/import", bad).status, 422);
  bad = req;
  bad["csv"] = "Date,AAA\n2020-01-02,1\n2020-01-03,2\n";
  const HttpResponse short_r = api.call("POST", "/api/datasets/import", bad);
  CHECK_EQ(short_r.status, 422);
  CHECK(error_message(short_r).find("csv") != std::string::npos);
  CHECK(error_message(short_r).find("at least 60") != std::string::npos);
  bad["csv"] = "when,what\nx,y\n";
  CHECK_EQ(api.call("POST", "/api/datasets/import", bad).status, 422);
  CHECK_EQ(api.call("POST", "/api/datasets/import", std::string("{not json")).status, 400);

  // Delete.
  CHECK_EQ(api.call("DELETE", "/api/datasets/" + id).status, 204);
  CHECK(!fs::exists(tmp.path / "datasets" / (id + ".json")));
  CHECK_EQ(api.call("GET", "/api/datasets/" + id).status, 404);
}

// ---------------------------------------------------------------------------
// CSV import
// ---------------------------------------------------------------------------

TEST_CASE("app/csv: wide layout, all date formats") {
  const auto days = business_days(70);
  for (DateFormat f :
       {DateFormat::iso, DateFormat::ymd_slash, DateFormat::mdy_slash, DateFormat::dmy_slash, DateFormat::dmy_dot}) {
    std::string csv = "date,X,Y,Z\n";
    for (std::size_t t = 0; t < days.size(); ++t)
      csv += fmt_date(days[t], f) + "," + num_text(price(0, t)) + "," + num_text(price(1, t)) + "," +
             num_text(price(2, t)) + "\n";
    const CsvPriceTable tab = parse_price_csv(csv);
    CHECK(tab.report.layout == "wide");
    CHECK(tab.report.date_format == date_format_name(f));
    REQUIRE(tab.dates.size() == 70);
    CHECK(tab.dates.front() == "2020-01-02");
    CHECK(tab.dates.back() == dates::to_iso(days.back()));
    CHECK_EQ(tab.symbols.size(), std::size_t{3});
    CHECK_NEAR(tab.prices[2][5], price(2, 5), 1e-4);
    CHECK_EQ(tab.report.rows_used, std::size_t{70});
    CHECK(tab.report.dropped.empty());
  }
}

TEST_CASE("app/csv: long layout with semicolons, decimal commas and an inner join") {
  const auto days = business_days(75);
  std::string csv = "Date;Ticker;Close\n";
  // Grouped by symbol; BBB misses three dates and has one duplicate.
  for (std::size_t s = 0; s < 2; ++s)
    for (std::size_t t = 0; t < days.size(); ++t) {
      if (s == 1 && (t == 5 || t == 6 || t == 40)) continue;
      csv +=
          fmt_date(days[t], DateFormat::dmy_dot) + ";" + (s ? "BBB" : "AAA") + ";" + num_text(price(s, t), true) + "\n";
      if (s == 1 && t == 50)
        csv += fmt_date(days[t], DateFormat::dmy_dot) + ";BBB;" + num_text(price(s, t), true) + "\n";
    }
  const CsvPriceTable tab = parse_price_csv(csv);
  CHECK(tab.report.layout == "long");
  CHECK(tab.report.separator == ';');
  CHECK(tab.report.date_format == "DD.MM.YYYY");
  CHECK_EQ(tab.dates.size(), std::size_t{72});
  CHECK_NEAR(tab.prices[1][0], price(1, 0), 1e-4);  // "12,3456" read as 12.3456
  CHECK_EQ(tab.report.rows_read, std::size_t{75 + 72 + 1});
  CHECK_EQ(tab.report.rows_used, std::size_t{144});
  // Three AAA rows lost to the join, one BBB duplicate.
  CHECK_EQ(tab.report.dropped_total, std::size_t{4});
  bool join_warning = false, dup_warning = false;
  for (const auto& w : tab.report.warnings) {
    join_warning = join_warning || w.find("aligning dates") != std::string::npos;
    dup_warning = dup_warning || w.find("duplicate") != std::string::npos;
  }
  CHECK(join_warning);
  CHECK(dup_warning);
  // Dates are inner-joined: neither of the dates BBB lacks survives.
  for (const std::string& d : tab.dates) CHECK(d != dates::to_iso(days[5]));
}

TEST_CASE("app/csv: OHLCV export with BOM, tabs, quotes and adj close") {
  const auto days = business_days(65);
  std::string csv = "\xEF\xBB\xBF\"Date\"\tOpen\tHigh\tLow\tClose\tAdj Close\tVolume\r\n";
  // Newest first, as many sites export.
  for (std::size_t k = days.size(); k-- > 0;) {
    const double c = price(0, k);
    csv += "\"" + fmt_date(days[k], DateFormat::mdy_slash) + "\"\t" + num_text(c) + "\t" + num_text(c + 1) + "\t" +
           num_text(c - 1) + "\t" + num_text(c) + "\t" + num_text(c * 0.5) + "\t\"1,000\"\r\n";
  }
  CsvImportOptions opt;
  opt.symbol = "SPY";
  const CsvPriceTable tab = parse_price_csv(csv, opt);
  CHECK(tab.report.layout == "ohlcv");
  CHECK(tab.report.separator == '\t');
  REQUIRE(tab.symbols.size() == 1);
  CHECK(tab.symbols[0] == "SPY");
  CHECK_EQ(tab.dates.size(), std::size_t{65});
  CHECK(tab.dates.front() < tab.dates.back());
  CHECK_NEAR(tab.prices[0][0], 0.5 * price(0, 0), 1e-4);  // adj close wins over close
}

TEST_CASE("app/csv: ambiguous day/month order is resolved and reported") {
  // Dates within the first twelve days of each month fit both readings.
  std::vector<std::int64_t> days;
  for (int m = 1; m <= 12; ++m)
    for (unsigned d = 1; d <= 12; ++d) {
      const std::int64_t z = dates::from_civil(2021, static_cast<unsigned>(m), d);
      if (dates::is_business_day(z)) days.push_back(z);
    }
  std::string csv = "date,X\n";
  for (std::size_t t = 0; t < days.size(); ++t)
    csv += fmt_date(days[t], DateFormat::dmy_slash) + "," + num_text(price(0, t)) + "\n";
  const CsvPriceTable tab = parse_price_csv(csv);
  CHECK(tab.report.date_format == "DD/MM/YYYY");  // day-first reading gives daily spacing
  bool reported = false;
  for (const auto& w : tab.report.warnings) reported = reported || w.find("fit both") != std::string::npos;
  CHECK(reported);
  CHECK(tab.dates.front() == "2021-01-01");
}

TEST_CASE("app/csv: jump warnings, gaps and building blocks") {
  const auto days = business_days(90);
  std::string csv = "date,JUMP\n";
  for (std::size_t t = 0; t < days.size(); ++t) {
    if (t >= 40 && t < 50) continue;  // a two-week hole
    double p = price(0, t);
    if (t >= 60) p *= 2.0;  // a split-like jump
    if (t == 70) p *= 0.5;  // and a one-day spike down and back up
    csv += fmt_date(days[t], DateFormat::iso) + "," + num_text(p) + "\n";
  }
  const CsvPriceTable tab = parse_price_csv(csv);
  bool jumps = false, gaps = false;
  for (const auto& w : tab.report.warnings) {
    jumps = jumps || w == "JUMP: 3 daily moves above 25%";
    gaps = gaps || w.find("gap(s) longer than a week") != std::string::npos;
  }
  CHECK(jumps);
  CHECK(gaps);

  CHECK(detect_separator("a;b;c\n1,2;3;4") == ';');
  CHECK(detect_separator("a\tb\n") == '\t');
  CHECK(detect_separator("\"a;b\",c,d\n") == ',');
  const auto recs = split_csv("h1,h2\n\"multi\nline\",\"say \"\"hi\"\"\"\n\n# comment\nx,y", ',');
  REQUIRE(recs.size() == 3);
  CHECK(recs[1].fields[0] == "multi\nline");
  CHECK(recs[1].fields[1] == "say \"hi\"");
  CHECK_EQ(recs[2].line, std::size_t{6});
  CHECK_THROWS(split_csv("a,\"open", ','));
  double v = 0;
  CHECK(parse_price("1,234.5", false, v) == PriceParse::ok && v == 1234.5);
  CHECK(parse_price("1.234,5", true, v) == PriceParse::ok && v == 1234.5);
  CHECK(parse_price("12,5", true, v) == PriceParse::ok && v == 12.5);
  CHECK(parse_price(" $7 ", false, v) == PriceParse::ok && v == 7.0);
  CHECK(parse_price("N/A", false, v) == PriceParse::missing);
  CHECK(parse_price("", false, v) == PriceParse::missing);
  CHECK(parse_price("12x", false, v) == PriceParse::invalid);
  CHECK(parse_date("2024-02-29", DateFormat::iso).has_value());
  CHECK(!parse_date("2023-02-29", DateFormat::iso).has_value());
  CHECK(parse_date("2024-01-02T16:00:00Z", DateFormat::iso) == parse_date("01/02/2024", DateFormat::mdy_slash));
  CHECK(!parse_date("13/01/2024", DateFormat::mdy_slash).has_value());
  CHECK(parse_date("13/01/2024", DateFormat::dmy_slash) == dates::parse_iso("2024-01-13"));
  CHECK(parse_date("31.12.1999", DateFormat::dmy_dot) == dates::parse_iso("1999-12-31"));
  CHECK_THROWS(parse_price_csv("date,a\n"));
  CHECK_THROWS(parse_price_csv("price,volume\n1,2\n"));
}

// ---------------------------------------------------------------------------
// Portfolios
// ---------------------------------------------------------------------------

TEST_CASE("app/portfolios: create, read, update, delete and validation") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  Json req = Json::parse(R"({"name": "Tech tilt", "dataset": "demo", "cash": 500,
    "holdings": [{"symbol": "TECH-1", "shares": 10}, {"symbol": "BOND-AGG", "shares": 5.5}]})");
  const HttpResponse c = api.call("POST", "/api/portfolios", req);
  REQUIRE(c.status == 201);
  const Json p = body(c);
  const std::string id = p["id"].as_string();
  CHECK_EQ(id.size(), std::size_t{8});
  CHECK(p["name"].as_string() == "Tech tilt");
  const Dataset demo = make_demo_dataset();
  const double expect = 500 + 10 * demo.last_price(0) + 5.5 * demo.last_price(8);
  CHECK_NEAR(p["value"].as_number(), expect, 1e-6);
  CHECK(!p["updated_at"].as_string().empty());

  CHECK_EQ(api.call("GET", "/api/portfolios/" + id).status, 200);
  CHECK_EQ(body(api.call("GET", "/api/portfolios"))["portfolios"].size(), std::size_t{2});

  req["name"] = "Tech tilt v2";
  req["holdings"].at(0)["shares"] = 20;
  const HttpResponse u = api.call("PUT", "/api/portfolios/" + id, req);
  CHECK_EQ(u.status, 200);
  CHECK(body(u)["name"].as_string() == "Tech tilt v2");
  CHECK_EQ(body(u)["holdings"].at(0)["shares"].as_number(), 20.0);
  CHECK(body(u)["id"].as_string() == id);

  auto status_of = [&](const char* json) { return api.call("POST", "/api/portfolios", std::string(json)).status; };
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "demo", "holdings": [{"symbol": "NOPE", "shares": 1}]})"), 422);
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "demo", "holdings": [{"symbol": "TECH-1", "shares": -1}]})"), 422);
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "demo", "holdings": [{"symbol": "TECH-1", "shares": 1},
                                                                      {"symbol": "TECH-1", "shares": 2}]})"),
           422);
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "demo", "cash": -5})"), 422);
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "nope"})"), 404);
  CHECK_EQ(status_of(R"({"dataset": "demo"})"), 400);
  CHECK_EQ(status_of(R"({"name": 7, "dataset": "demo"})"), 400);
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "demo", "holdings": {"TECH-1": 1}})"), 400);
  CHECK_EQ(status_of(R"({"name": "x", "dataset": "demo", "holdings": [{"symbol": "TECH-1", "shares": "1"}]})"), 400);
  CHECK_EQ(status_of(R"([1, 2])"), 400);
  const HttpResponse bad =
      api.call("POST", "/api/portfolios",
               std::string(R"({"name": "x", "dataset": "demo", "holdings": [{"symbol": "Q", "shares": 1}]})"));
  CHECK(error_message(bad).find("holdings[0].symbol") != std::string::npos);
  CHECK_EQ(api.call("PUT", "/api/portfolios/ffffffff", req).status, 404);
  CHECK_EQ(api.call("GET", "/api/portfolios/ffffffff").status, 404);

  CHECK_EQ(api.call("DELETE", "/api/portfolios/" + id).status, 204);
  CHECK_EQ(api.call("GET", "/api/portfolios/" + id).status, 404);
  CHECK_EQ(api.call("DELETE", "/api/portfolios/" + id).status, 404);
  CHECK(!fs::exists(tmp.path / "portfolios" / (id + ".json")));
}

TEST_CASE("app/workspace: persistence across reopen") {
  TempDir tmp;
  std::string pid, did;
  Json stored_portfolio, stored_dataset;
  {
    Workspace ws(tmp.path);
    Api api(ws);
    const auto days = business_days(70);
    std::string csv = "date,P,Q\n";
    for (std::size_t t = 0; t < days.size(); ++t)
      csv += fmt_date(days[t], DateFormat::iso) + "," + num_text(price(0, t)) + "," + num_text(price(1, t)) + "\n";
    Json imp = Json::object();
    imp["name"] = "Saved data";
    imp["csv"] = csv;
    did = body(api.call("POST", "/api/datasets/import", imp))["dataset"]["id"].as_string();
    Json p = Json::object();
    p["name"] = "On imported data";
    p["dataset"] = did;
    p["holdings"] = Json::parse(R"([{"symbol": "P", "shares": 3}, {"symbol": "Q", "shares": 4}])");
    p["cash"] = 12.5;
    const Json created = body(api.call("POST", "/api/portfolios", p));
    pid = created["id"].as_string();
    stored_portfolio = created;
    stored_dataset = body(api.call("GET", "/api/datasets/" + did));
    // A dataset in use cannot be deleted.
    const HttpResponse del = api.call("DELETE", "/api/datasets/" + did);
    CHECK_EQ(del.status, 409);
    CHECK(error_message(del).find("On imported data") != std::string::npos);
  }
  {
    Workspace ws(tmp.path);
    Api api(ws);
    CHECK(ws.load_warnings().empty());
    const Json list = body(api.call("GET", "/api/portfolios"))["portfolios"];
    CHECK_EQ(list.size(), std::size_t{2});  // the demo portfolio is not created twice
    CHECK(body(api.call("GET", "/api/portfolios/" + pid)) == stored_portfolio);
    CHECK(body(api.call("GET", "/api/datasets/" + did)) == stored_dataset);
    // Delete the demo portfolio: it must not come back on the next open.
    const std::string demo_id = list.at(0)["id"].as_string();
    CHECK_EQ(api.call("DELETE", "/api/portfolios/" + demo_id).status, 204);
  }
  {
    // Corrupt and stray files are skipped with a warning; temporary files are cleaned.
    std::ofstream(tmp.path / "portfolios" / "deadbeef.json") << "{ not json";
    std::ofstream(tmp.path / "datasets" / ".x.json.tmp-1") << "partial";
    Workspace ws(tmp.path);
    CHECK_EQ(ws.portfolios().size(), std::size_t{1});
    CHECK_EQ(ws.load_warnings().size(), std::size_t{1});
    CHECK(!fs::exists(tmp.path / "datasets" / ".x.json.tmp-1"));
    CHECK(ws.dataset(did) != nullptr);
  }
}

TEST_CASE("app/workspace: concurrent readers and writers") {
  TempDir tmp;
  Workspace ws(tmp.path);
  Api api(ws);
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int k = 0; k < 4; ++k)
    threads.emplace_back([&, k] {
      for (int i = 0; i < 10; ++i) {
        Json p = Json::object();
        p["name"] = "p" + std::to_string(k) + "-" + std::to_string(i);
        p["dataset"] = "demo";
        p["holdings"] = Json::parse(R"([{"symbol": "GOLD-SPOT", "shares": 1}])");
        HttpRequest req;
        req.method = "POST";
        req.path = "/api/portfolios";
        req.body = p.dump();
        auto r = api.router.dispatch(req);
        if (!r || r->status != 201) ++failures;
        HttpRequest list;
        list.method = "GET";
        list.path = k % 2 ? "/api/portfolios" : "/api/datasets";
        auto l = api.router.dispatch(list);
        if (!l || l->status != 200) ++failures;
      }
    });
  for (auto& t : threads) t.join();
  CHECK_EQ(failures.load(), 0);
  CHECK_EQ(ws.portfolios().size(), std::size_t{41});
  std::size_t files = 0;
  for (const auto& e : fs::directory_iterator(tmp.path / "portfolios")) files += e.path().extension() == ".json";
  CHECK_EQ(files, std::size_t{41});
}

TEST_CASE("app/workspace: service utilities") {
  // LTTB keeps the first and last points, stays within the budget and keeps an isolated spike.
  std::vector<double> y(5000);
  for (std::size_t i = 0; i < y.size(); ++i) y[i] = std::sin(0.01 * static_cast<double>(i));
  y[2345] = 10.0;
  const auto idx = svc::lttb_indices(y, 1000);
  CHECK_EQ(idx.size(), std::size_t{1000});
  CHECK_EQ(idx.front(), std::size_t{0});
  CHECK_EQ(idx.back(), y.size() - 1);
  bool increasing = true, spike = false;
  for (std::size_t k = 1; k < idx.size(); ++k) increasing = increasing && idx[k] > idx[k - 1];
  for (std::size_t i : idx) spike = spike || i == 2345;
  CHECK(increasing);
  CHECK(spike);
  CHECK_EQ(svc::lttb_indices(std::vector<double>(10, 1.0), 1000).size(), std::size_t{10});
  const Json s = svc::series_json(std::vector<std::string>(3000, "d"), std::vector<double>(3000, 1.0));
  CHECK_EQ(s["dates"].size(), std::size_t{1000});
  // Percentiles agree with the type-7 definition.
  std::vector<double> x;
  qm::Rng rng(3);
  for (int i = 0; i < 1001; ++i) x.push_back(rng.normal());
  std::vector<double> sorted = x, out;
  std::sort(sorted.begin(), sorted.end());
  std::vector<double> xs = x;
  svc::percentiles_inplace(xs, {0.0, 0.05, 0.5, 0.501, 0.95, 1.0}, out);
  CHECK_NEAR(out[0], sorted.front(), 1e-15);
  CHECK_NEAR(out[1], sorted[50], 1e-15);
  CHECK_NEAR(out[2], sorted[500], 1e-15);
  CHECK_NEAR(out[3], sorted[501], 1e-12);  // h = 501.0 exactly
  CHECK_NEAR(out[4], sorted[950], 1e-15);
  CHECK_NEAR(out[5], sorted.back(), 1e-15);
  CHECK_NEAR(svc::percentile({1.0, 2.0, 3.0, 4.0}, 0.5), 2.5, 1e-15);
  CHECK(std::isnan(svc::percentile({}, 0.5)));
  CHECK(svc::num(std::nan("")).is_null());
  CHECK(numbers_finite(svc::num_array({1.0, INFINITY})));
  // parallel_for visits every index once and propagates exceptions.
  std::vector<int> hits(1000, 0);
  svc::parallel_for(hits.size(), [&](std::size_t i) { ++hits[i]; });
  CHECK(std::all_of(hits.begin(), hits.end(), [](int h) { return h == 1; }));
  CHECK_THROWS(svc::parallel_for(100, [](std::size_t i) {
    if (i == 37) throw std::runtime_error("boom");
  }));
}
