// /api/lab/run and /api/lab/rules through the router: the response contract,
// validation, determinism and what the diagnostics say on known data.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/dates.hpp"
#include "qm/app/workspace.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;
namespace fs = std::filesystem;

namespace {

struct Fixture {
  fs::path dir;
  std::unique_ptr<Workspace> ws;
  net::Router router;
  Fixture() {
    static std::atomic<int> counter{0};
    std::random_device rd;
    dir = fs::temp_directory_path() / ("qm_app_lab_" + std::to_string(rd()) + "_" + std::to_string(counter++));
    fs::remove_all(dir);
    ws = std::make_unique<Workspace>(dir);
    register_workspace_routes(router, *ws);
    register_lab_routes(router, *ws);
  }
  ~Fixture() {
    ws.reset();
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  HttpResponse send(const std::string& method, const std::string& path, const std::string& body) {
    HttpRequest req;
    req.method = method;
    req.path = req.target = path;
    req.body = body;
    auto r = router.dispatch(req);
    REQUIRE(r.has_value());
    return *r;
  }
  Json ok(const std::string& body) {
    const HttpResponse r = send("POST", "/api/lab/run", body);
    if (r.status != 200) std::printf("unexpected %d: %s\n", r.status, r.body.c_str());
    REQUIRE(r.status == 200);
    return Json::parse(r.body);
  }
  /// Status and error message of a request expected to fail.
  std::pair<int, std::string> fail(const std::string& body) {
    const HttpResponse r = send("POST", "/api/lab/run", body);
    if (r.status == 200) return {200, ""};
    return {r.status, Json::parse(r.body)["error"]["message"].as_string()};
  }
  /// `n` random walks of T business days; asset 0 drifts up strongly when `trend`.
  std::string add_dataset(const std::string& name, std::size_t T, std::size_t n, bool trend) {
    Dataset d;
    d.name = name;
    std::int64_t day = *dates::parse_iso("2015-01-02");
    while (d.dates.size() < T) {
      if (dates::is_business_day(day)) d.dates.push_back(dates::to_iso(day));
      ++day;
    }
    Rng rng(99);
    for (std::size_t i = 0; i < n; ++i) {
      d.assets.push_back({"A" + std::to_string(i), "Asset " + std::to_string(i), "equity", "Test"});
      std::vector<double> p(T);
      double lp = std::log(40.0);
      for (std::size_t t = 0; t < T; ++t) {
        if (t > 0) lp += (trend && i == 0 ? 0.0015 : 0.0) + 0.01 * rng.normal();
        p[t] = std::exp(lp);
      }
      d.prices.push_back(std::move(p));
    }
    return ws->add_dataset(std::move(d))->id;
  }
};

bool all_finite(const Json& j) {
  switch (j.type()) {
    case Json::Type::Number:
      return std::isfinite(j.as_number());
    case Json::Type::Array:
      for (const Json& e : j.as_array())
        if (!all_finite(e)) return false;
      return true;
    case Json::Type::Object:
      for (const auto& [k, v] : j.as_object())
        if (!all_finite(v)) return false;
      return true;
    default:
      return true;
  }
}

bool mentions(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

void check_block(const Json& b, bool with_dsr) {
  const Json& st = b["stats"];
  for (const char* k : {"sharpe", "psr", "ann_return", "ann_vol", "cagr", "max_drawdown", "turnover", "total_cost"})
    CHECK(st[k].is_number());
  REQUIRE(st["sharpe_ci"].size() == 2);
  CHECK(st["sharpe_ci"].at(0).as_number() <= st["sharpe_ci"].at(1).as_number());
  CHECK(with_dsr ? st["dsr"].is_number() : st["dsr"].is_null());
  CHECK(st["psr"].as_number() >= 0.0 && st["psr"].as_number() <= 1.0);
  const Json& eq = b["equity"];
  REQUIRE(eq["dates"].size() == eq["values"].size());
  CHECK(eq["dates"].size() >= 2 && eq["dates"].size() <= 1000);
  CHECK_NEAR(eq["values"].at(0).as_number(), 1.0, 0.0);
}

}  // namespace

TEST_CASE("app/lab: rule catalogue") {
  Fixture f;
  const HttpResponse r = f.send("GET", "/api/lab/rules", "");
  REQUIRE(r.status == 200);
  const Json j = Json::parse(r.body);
  REQUIRE(j["rules"].size() == 5);
  std::vector<std::string> keys;
  for (const Json& rule : j["rules"].as_array()) {
    keys.push_back(rule["rule"].as_string());
    CHECK(!rule["label"].as_string().empty());
    CHECK(!rule["source"].as_string().empty());
    CHECK(rule["params"].size() >= 2);
    double product = 1;
    for (const Json& p : rule["params"].as_array()) {
      CHECK(!p["help"].as_string().empty());
      CHECK(p["preset"].size() >= 1);
      product *= static_cast<double>(p["preset"].size());
    }
    CHECK(product >= 2 && product <= 200);  // every preset grid can be run and tested for overfitting
  }
  CHECK((keys == std::vector<std::string>{"ts_momentum", "ma_crossover", "xs_momentum", "reversal", "vol_target"}));
  CHECK_EQ(j["limits"]["max_configs"].as_number(), 200.0);
  CHECK_EQ(j["limits"]["default_blocks"].as_number(), 16.0);
}

TEST_CASE("app/lab: demo run of every rule honours the contract") {
  Fixture f;
  for (const char* rule : {"ts_momentum", "ma_crossover", "xs_momentum", "reversal", "vol_target"}) {
    const Json j = f.ok(std::string(R"({"dataset":"demo","rule":")") + rule + R"("})");
    CHECK(all_finite(j));
    CHECK_EQ(j["rule"].as_string(), std::string(rule));
    CHECK_EQ(j["symbols"].size(), std::size_t{12});
    CHECK_EQ(j["end"].as_string(), std::string("2025-08-29"));
    const auto N = static_cast<std::size_t>(j["n_configs"].as_number());
    REQUIRE(j["configs"].size() == N);
    CHECK(N >= 2 && N <= 200);
    // The best configuration is the one with the highest Sharpe ratio.
    double top = -1e300;
    for (const Json& c : j["configs"].as_array()) {
      top = std::max(top, c["sharpe"].as_number());
      for (const char* k : {"sharpe", "ann_return", "ann_vol", "max_drawdown", "turnover"}) CHECK(c[k].is_number());
      CHECK_EQ(c["params"].size(), j["grid"].size());
    }
    CHECK_NEAR(j["best"]["stats"]["sharpe"].as_number(), top, 0.0);
    check_block(j["best"], true);
    check_block(j["median"], false);
    check_block(j["benchmark"], false);
    CHECK(j["median"]["stats"]["sharpe"].as_number() <= top);
    // Deflating for the trials can only lower the probability.
    CHECK(j["best"]["stats"]["dsr"].as_number() <= j["best"]["stats"]["psr"].as_number() + 1e-12);
    CHECK_EQ(j["deflation"]["n_trials"].as_number(), static_cast<double>(N));
    CHECK_EQ(j["best"]["equity"]["dates"].at(0).as_string(), j["start"].as_string());
    // The test window: every configuration over the same days, after the longest warm-up.
    CHECK_NEAR(j["days"].as_number() + j["warmup_days"].as_number(), 2519.0, 0.0);

    const Json& p = j["pbo"];
    REQUIRE(p.is_object());
    const double pbo = p["value"].as_number();
    CHECK(pbo >= 0.0 && pbo <= 1.0);
    CHECK_EQ(p["n_splits"].as_number(), 12870.0);
    CHECK_EQ(p["blocks"].as_number(), 16.0);
    const Json& h = p["lambda_histogram"];
    REQUIRE(h["edges"].size() == h["counts"].size() + 1);
    double total = 0, left = 0;
    for (std::size_t k = 0; k < h["counts"].size(); ++k) {
      total += h["counts"].at(k).as_number();
      if (h["edges"].at(k + 1).as_number() <= 1e-12) left += h["counts"].at(k).as_number();
    }
    CHECK_NEAR(total, 12870.0, 0.0);
    CHECK_NEAR(left, std::round(pbo * 12870.0), 0.0);
    CHECK(p["points"]["is"].size() == 500);
    CHECK(p["points"]["oos"].size() == 500);
    CHECK(p["prob_oos_loss"].as_number() >= 0.0 && p["prob_oos_loss"].as_number() <= 1.0);
    CHECK(p["degradation"]["slope"].is_number());
    const std::string level = p["verdict"]["level"].as_string();
    CHECK(level == (pbo >= 0.5 ? "bad" : pbo >= 0.2 ? "warn" : "good"));
    CHECK(mentions(p["verdict"]["text"].as_string(), std::to_string(static_cast<int>(std::lround(100 * pbo))) + "%"));
    CHECK(p["top_winners"].size() >= 1 && p["top_winners"].size() <= 5);

    const Json& hm = j["heatmap"];
    REQUIRE(hm.is_object());
    const std::size_t rows = hm["y"].is_null() ? 1 : hm["y_values"].size();
    REQUIRE(hm["sharpe"].size() == rows);
    for (std::size_t r = 0; r < rows; ++r) CHECK_EQ(hm["sharpe"].at(r).size(), hm["x_values"].size());

    REQUIRE(j["notes"].size() >= 4);
    bool synthetic = false;
    for (const Json& n : j["notes"].as_array()) {
      const std::string s = n.as_string();
      synthetic = synthetic || mentions(s, "synthetic");
      for (const char* bad : {"NaN", "nan%", " inf", "lambda", "PBO", "_"}) CHECK(!mentions(s, bad));
    }
    CHECK(synthetic);
    CHECK_EQ(j.find("base") != nullptr, std::string(rule) == "vol_target");
  }
}

TEST_CASE("app/lab: responses are deterministic") {
  Fixture f;
  const std::string body = R"({"dataset":"demo","rule":"reversal","cost_bps":3})";
  const HttpResponse a = f.send("POST", "/api/lab/run", body);
  const HttpResponse b = f.send("POST", "/api/lab/run", body);
  REQUIRE(a.status == 200);
  CHECK(a.body == b.body);
}

TEST_CASE("app/lab: realistic behaviour on the demo universe") {
  Fixture f;
  // Volatility targeting reaches roughly its target: each configuration's
  // realised volatility within -10% / +20% of the volatility it aims at.
  const Json vt = f.ok(R"({"dataset":"demo","rule":"vol_target"})");
  for (const Json& c : vt["configs"].as_array()) {
    const double ratio = c["ann_vol"].as_number() / c["params"]["vol_target"].as_number();
    CHECK(ratio > 0.9 && ratio < 1.2);
  }
  // The base portfolio is equal weights over the 12 assets, held unscaled.
  REQUIRE(vt["base"]["weights"].size() == 12);
  CHECK_NEAR(vt["base"]["weights"]["TECH-1"].as_number(), 1.0 / 12.0, 1e-12);

  // The benchmark: equal amounts bought on the first test day and held,
  // recomputed here from the prices.
  const Json ma = f.ok(R"({"dataset":"demo","rule":"ma_crossover","cost_bps":0})");
  const auto ds = f.ws->dataset("demo");
  const auto it = std::find(ds->dates.begin(), ds->dates.end(), ma["start"].as_string());
  REQUIRE(it != ds->dates.end());
  const auto s = static_cast<std::size_t>(it - ds->dates.begin());
  const std::size_t n = ds->assets.size();
  double end_value = 0;
  for (std::size_t i = 0; i < n; ++i) end_value += ds->prices[i].back() / ds->prices[i][s];
  end_value /= static_cast<double>(n);
  const double days = ma["days"].as_number();
  CHECK_NEAR(ma["benchmark"]["stats"]["cagr"].as_number(), std::pow(end_value, 252.0 / days) - 1.0, 1e-9);
  CHECK_NEAR(ma["benchmark"]["equity"]["values"].as_array().back().as_number(), end_value, 1e-9);
  CHECK_NEAR(ma["benchmark"]["stats"]["total_cost"].as_number(), 0.0, 0.0);

  // Costs only lower Sharpe ratios, and a rule that trades more pays more.
  const Json ma5 = f.ok(R"({"dataset":"demo","rule":"ma_crossover","cost_bps":25})");
  for (std::size_t k = 0; k < ma["configs"].size(); ++k)
    CHECK(ma5["configs"].at(k)["sharpe"].as_number() < ma["configs"].at(k)["sharpe"].as_number());

  // When the no-skill hurdle of the deflated Sharpe ratio is above the best
  // result, a note explains it, and for short-term reversal, whose daily
  // settings lose to costs, it names turnover. Volatility targeting's settings
  // are nearly identical, so its hurdle is low and there is no such note.
  const auto note_with = [](const Json& r, const std::string& text) {
    for (const Json& note : r["notes"].as_array())
      if (note.as_string().find(text) != std::string::npos) return true;
    return false;
  };
  const Json rv = f.ok(R"({"dataset":"demo","rule":"reversal","cost_bps":5})");
  REQUIRE(rv["deflation"]["expected_max_sharpe"].as_number() > rv["best"]["stats"]["sharpe"].as_number());
  CHECK(note_with(rv, "by luck alone"));
  CHECK(note_with(rv, "follows trading costs"));
  const Json rv0 = f.ok(R"({"dataset":"demo","rule":"reversal","cost_bps":0})");
  CHECK(!note_with(rv0, "follows trading costs"));
  CHECK(vt["deflation"]["expected_max_sharpe"].as_number() < vt["best"]["stats"]["sharpe"].as_number());
  CHECK(!note_with(vt, "by luck alone"));

  // A vol-targeted demo portfolio, from the workspace.
  const Json list = Json::parse(f.send("GET", "/api/portfolios", "").body);
  REQUIRE(list["portfolios"].size() >= 1);
  const std::string pid = list["portfolios"].at(0)["id"].as_string();
  const Json vp = f.ok(R"({"dataset":"demo","rule":"vol_target","base":{"portfolio":")" + pid + R"("}})");
  double wsum = 0;
  for (const auto& [sym, w] : vp["base"]["weights"].as_object()) wsum += w.as_number();
  CHECK(wsum > 0.9 && wsum <= 1.0 + 1e-12);  // the portfolio's cash stays cash
}

TEST_CASE("app/lab: one configuration with a planted edge is not flagged as overfit") {
  Fixture f;
  // Asset 0 drifts up at 0.15% a day (an annual Sharpe ratio near 2.4) among
  // random walks. Time-series momentum on that asset alone is long nearly
  // all the time with every lookback: whichever configuration wins
  // in-sample keeps making money out of sample, and the deflated Sharpe
  // ratio stays high despite the 32 trials.
  const std::string id = f.add_dataset("trend", 2520, 5, true);
  const Json j = f.ok(R"({"dataset":")" + id + R"(","rule":"ts_momentum","symbols":["A0"]})");
  CHECK(j["best"]["stats"]["sharpe"].as_number() > 1.0);
  CHECK(j["pbo"]["prob_oos_loss"].as_number() < 0.05);
  CHECK(j["best"]["stats"]["dsr"].as_number() > 0.95);
  // Cross-sectional momentum on the five assets: holding the trending asset
  // is the edge; long-only beats long-short in most splits.
  const Json x = f.ok(R"({"dataset":")" + id + R"(","rule":"xs_momentum","grid":{"top_fraction":[0.2,0.4,0.6,0.8,1.0]}})");
  CHECK(x["pbo"]["value"].as_number() < 0.2);
  CHECK_EQ(x["best"]["params"]["top_fraction"].as_number(), 0.2);
}

TEST_CASE("app/lab: single configuration, skipped combinations, heat map and windows") {
  Fixture f;
  const Json one = f.ok(R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":10,"slow":[50]}})");
  CHECK_EQ(one["n_configs"].as_number(), 1.0);
  CHECK(one["pbo"].is_null());
  CHECK(one["heatmap"].is_null());
  CHECK(all_finite(one));
  CHECK(one["best"]["stats"]["dsr"].is_number());

  const Json sk = f.ok(R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[10,60],"slow":[50,100]}})");
  CHECK_EQ(sk["n_configs"].as_number(), 3.0);
  CHECK_EQ(sk["skipped"].as_number(), 1.0);
  const Json& hm = sk["heatmap"];
  CHECK_EQ(hm["x"].as_string(), std::string("fast"));
  CHECK_EQ(hm["y"].as_string(), std::string("slow"));
  CHECK(hm["sharpe"].at(0).at(1).is_null());  // fast 60, slow 50
  CHECK_EQ(hm["counts"].at(0).at(1).as_number(), 0.0);
  CHECK(hm["sharpe"].at(1).at(1).is_number());
  CHECK_EQ(sk["configs"].at(2)["params"]["fast"].as_number(), 60.0);

  // The heat map averages over the other parameters.
  const Json xs = f.ok(R"({"dataset":"demo","rule":"xs_momentum","heatmap":{"x":"formation"}})");
  CHECK(xs["heatmap"]["y"].is_null());
  CHECK_EQ(xs["heatmap"]["counts"].at(0).at(0).as_number(), 8.0);  // 2 skips x 2 fractions x 2 sides
  CHECK_EQ(xs["heatmap"]["aggregate"].as_string(), std::string("mean"));
  double mean = 0;
  for (const Json& c : xs["configs"].as_array())
    if (c["params"]["formation"].as_number() == 63.0) mean += c["sharpe"].as_number() / 8.0;
  CHECK_NEAR(xs["heatmap"]["sharpe"].at(0).at(0).as_number(), mean, 1e-12);

  // lookback_days shortens the test window; blocks follow.
  const Json lb = f.ok(R"({"dataset":"demo","rule":"ma_crossover","lookback_days":504,"cscv_blocks":8})");
  CHECK_EQ(lb["days"].as_number(), 504.0);
  CHECK_EQ(lb["pbo"]["n_splits"].as_number(), 70.0);
  CHECK_EQ(lb["pbo"]["block_days"].as_number(), 63.0);
  CHECK_EQ(lb["best"]["equity"]["dates"].size(), std::size_t{505});
}

TEST_CASE("app/lab: validation") {
  Fixture f;
  const std::string short_ds = f.add_dataset("short", 300, 3, false);
  struct Case {
    std::string body;
    int status;
    std::string field;
  };
  const std::vector<Case> cases = {
      {R"({"rule":"ma_crossover"})", 400, "dataset"},
      {R"({"dataset":"nope","rule":"ma_crossover"})", 404, "dataset"},
      {R"({"dataset":"demo"})", 400, "rule"},
      {R"({"dataset":"demo","rule":"bogus"})", 422, "rule"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":[1]})", 400, "grid"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"foo":[1]}})", 422, "grid.foo"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[5,2000]}})", 422, "grid.fast[1]"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[5,5]}})", 422, "grid.fast[1]"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":["5"]}})", 400, "grid.fast[0]"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[5.5]}})", 400, "grid.fast[0]"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[]}})", 422, "grid.fast"},
      {R"({"dataset":"demo","rule":"xs_momentum","grid":{"long_short":["yes"]}})", 400, "grid.long_short[0]"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[100],"slow":[50]}})", 422, "grid"},
      {R"({"dataset":"demo","rule":"ma_crossover","grid":{"fast":[1,2,3,4,5,6,7,8,9,10,11],)"
       R"("slow":[50,60,70,80,90,100,110,120,130,140,150,160,170,180,190,200,210,220,230]}})",
       400, "grid"},
      {R"({"dataset":"demo","rule":"ma_crossover","cscv_blocks":7})", 422, "cscv_blocks"},
      {R"({"dataset":"demo","rule":"ma_crossover","cscv_blocks":22})", 422, "cscv_blocks"},
      {R"({"dataset":"demo","rule":"ma_crossover","cscv_blocks":"16"})", 400, "cscv_blocks"},
      {R"({"dataset":"demo","rule":"ma_crossover","lookback_days":300})", 422, "cscv_blocks"},
      {R"({"dataset":"demo","rule":"ma_crossover","lookback_days":30})", 422, "lookback_days"},
      {R"({"dataset":"demo","rule":"ma_crossover","cost_bps":-1})", 422, "cost_bps"},
      {R"({"dataset":"demo","rule":"ma_crossover","symbols":["NOPE"]})", 422, "symbols[0]"},
      {R"({"dataset":"demo","rule":"xs_momentum","symbols":["TECH-1"]})", 422, "symbols"},
      {R"({"dataset":"demo","rule":"reversal","symbols":["TECH-1"]})", 422, "symbols"},
      {R"({"dataset":"demo","rule":"ma_crossover","base":{"weights":{"TECH-1":1}}})", 422, "base"},
      {R"({"dataset":"demo","rule":"vol_target","symbols":["TECH-1"],"base":{"weights":{"TECH-1":1}}})", 422,
       "symbols"},
      {R"({"dataset":"demo","rule":"vol_target","base":{}})", 400, "base"},
      {R"({"dataset":"demo","rule":"vol_target","base":{"portfolio":"nope"}})", 404, "base.portfolio"},
      {R"({"dataset":"demo","rule":"vol_target","base":{"weights":{"NOPE":1}}})", 422, "base.weights.NOPE"},
      {R"({"dataset":"demo","rule":"ma_crossover","heatmap":{"x":"slow","y":"slow"}})", 422, "heatmap.y"},
      {R"({"dataset":"demo","rule":"ma_crossover","heatmap":{"x":"zzz"}})", 422, "heatmap.x"},
      // 300 prices: a 252-day lookback leaves too little to test.
      {R"({"dataset":")" + short_ds + R"(","rule":"ts_momentum","grid":{"lookback":[21,252]}})", 422, "grid"},
      // 300 prices, a 49-day warm-up: 250 test days are too few for 16 blocks of 20 days.
      {R"({"dataset":")" + short_ds + R"(","rule":"ma_crossover","grid":{"fast":[5,10],"slow":[50]}})", 422,
       "cscv_blocks"},
  };
  for (const Case& c : cases) {
    const auto [status, message] = f.fail(c.body);
    if (status != c.status || !mentions(message, "'" + c.field + "'"))
      std::printf("  %s -> %d %s\n", c.body.c_str(), status, message.c_str());
    CHECK_EQ(status, c.status);
    CHECK(mentions(message, "'" + c.field + "'"));
  }
  // Fewer blocks fit the short history.
  const Json j = f.ok(R"({"dataset":")" + short_ds + R"(","rule":"ma_crossover","grid":{"fast":[5,10],"slow":[50]},)"
                      R"("cscv_blocks":8})");
  CHECK_EQ(j["pbo"]["n_splits"].as_number(), 70.0);
}
