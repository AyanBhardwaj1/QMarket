#include <atomic>
#include <cmath>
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
    dir = fs::temp_directory_path() / ("qm_app_pairs_" + std::to_string(rd()) + "_" + std::to_string(counter++));
    fs::remove_all(dir);
    ws = std::make_unique<Workspace>(dir);
    register_workspace_routes(router, *ws);
    register_analytics_routes(router, *ws);
  }
  ~Fixture() {
    ws.reset();
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  HttpResponse post(const std::string& path, const std::string& body) {
    HttpRequest req;
    req.method = "POST";
    req.path = req.target = path;
    req.body = body;
    auto r = router.dispatch(req);
    REQUIRE(r.has_value());
    return *r;
  }
  Json ok(const std::string& path, const std::string& body) {
    const HttpResponse r = post(path, body);
    if (r.status != 200) std::printf("unexpected %d: %s\n", r.status, r.body.c_str());
    REQUIRE(r.status == 200);
    return Json::parse(r.body);
  }
  /// Six independent random walks, except that log(P3) = 0.2 + 1.5 log(P1) + AR(1)
  /// noise with a half-life of five days.
  std::string add_planted_dataset(std::size_t T) {
    Dataset d;
    d.name = "planted";
    std::int64_t day = *dates::parse_iso("2018-01-02");
    while (d.dates.size() < T) {
      if (dates::is_business_day(day)) d.dates.push_back(dates::to_iso(day));
      ++day;
    }
    Rng rng(2024);
    std::vector<std::vector<double>> logp(6, std::vector<double>(T, std::log(50.0)));
    for (std::size_t t = 1; t < T; ++t)
      for (std::size_t i = 0; i < 6; ++i) logp[i][t] = logp[i][t - 1] + 0.0002 + 0.015 * rng.normal();
    const double phi = std::exp(-std::log(2.0) / 5.0);
    Rng noise(77);
    double u = 0.0;
    for (std::size_t t = 0; t < T; ++t) {
      u = phi * u + 0.01 * noise.normal();
      logp[3][t] = 0.2 + 1.5 * logp[1][t] + u;
    }
    for (std::size_t i = 0; i < 6; ++i) {
      d.assets.push_back({"S" + std::to_string(i), "Stock " + std::to_string(i), "equity", "Test"});
      std::vector<double> p(T);
      for (std::size_t t = 0; t < T; ++t) p[t] = std::exp(logp[i][t]);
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

}  // namespace

TEST_CASE("app/pairs: scan ranks a planted cointegrated pair first") {
  Fixture fx;
  const std::string id = fx.add_planted_dataset(700);
  const Json out = fx.ok("/api/pairs/scan", R"({"dataset": ")" + id + R"(", "lookback_days": 0})");
  CHECK(all_finite(out));
  CHECK_EQ(out["tested"].as_int(), 15);
  CHECK_NEAR(out["bonferroni_p"].as_number(), 0.05 / 15, 1e-15);
  CHECK_NEAR(out["expected_false_positives"].as_number(), 0.75, 1e-12);
  REQUIRE(out["pairs"].size() == 15);
  const Json& top = out["pairs"].at(0);
  const std::string a = top["a"].as_string(), b = top["b"].as_string();
  CHECK((a == "S1" && b == "S3") || (a == "S3" && b == "S1"));
  CHECK(top["pvalue"].as_number() < 1e-4);
  CHECK(top["significant_bonferroni"].as_bool());
  CHECK(top["eg_stat"].as_number() < -4.0);
  // log(a) on log(b): 1.5 for S3 on S1, about 1/1.5 the other way round.
  const double expected_hedge = a == "S3" ? 1.5 : 1.0 / 1.5;
  CHECK_NEAR(top["hedge_ratio"].as_number(), expected_hedge, 0.08 * expected_hedge);
  CHECK(top["half_life"].as_number() > 3.0 && top["half_life"].as_number() < 8.0);
  CHECK(top["hurst"].as_number() < 0.5);
  CHECK(top["correlation"].as_number() > 0.8);
  // Sorted by p-value, q-values monotone and no smaller than p-values.
  for (std::size_t k = 1; k < 15; ++k) {
    CHECK(out["pairs"].at(k)["pvalue"].as_number() >= out["pairs"].at(k - 1)["pvalue"].as_number());
    CHECK(out["pairs"].at(k)["qvalue"].as_number() >= out["pairs"].at(k - 1)["qvalue"].as_number());
    CHECK(out["pairs"].at(k)["qvalue"].as_number() >= out["pairs"].at(k)["pvalue"].as_number() - 1e-15);
  }
  // The planted pair is the only one that survives Bonferroni.
  std::size_t bonf = 0;
  for (const Json& p : out["pairs"].as_array()) bonf += p["significant_bonferroni"].as_bool();
  CHECK_EQ(bonf, std::size_t{1});
  CHECK(out["notes"].size() >= 2);
  // Subsets and max_results.
  const Json sub =
      fx.ok("/api/pairs/scan", R"({"dataset": ")" + id + R"(", "symbols": ["S0", "S1", "S3"], "max_results": 2,
      "lookback_days": 500})");
  CHECK_EQ(sub["tested"].as_int(), 3);
  CHECK_EQ(sub["pairs"].size(), std::size_t{2});
  CHECK_EQ(sub["lookback_days"].as_int(), 500);
  CHECK(sub["pairs"].at(0)["a"].as_string() == "S1");
  CHECK(sub["pairs"].at(0)["b"].as_string() == "S3");
}

TEST_CASE("app/pairs: demo scan and backtest of the share-class pair") {
  Fixture fx;
  const Json scan = fx.ok("/api/pairs/scan", R"({"dataset": "demo"})");
  CHECK_EQ(scan["tested"].as_int(), 66);
  CHECK_EQ(scan["pairs"].size(), std::size_t{20});
  const Json& top = scan["pairs"].at(0);
  CHECK(top["a"].as_string() == "HLTH-1");
  CHECK(top["b"].as_string() == "HLTH-2");
  CHECK(top["significant_bonferroni"].as_bool());

  const Json bt = fx.ok("/api/pairs/backtest", R"({"dataset": "demo", "a": "HLTH-2", "b": "HLTH-1"})");
  CHECK(all_finite(bt));
  const Json& st = bt["stats"];
  // HLTH-2 carries the planted basis (AR(1), phi 0.92): modelled against
  // HLTH-1 it is recovered, and the edge survives deflation for 66 pairs.
  CHECK(bt["y"].as_string() == "HLTH-2");
  CHECK_NEAR(bt["phi"].as_number(), 0.92, 0.03);
  CHECK(st["sharpe_ci"].at(0).as_number() > 0.0);
  CHECK(st["dsr"].as_number() > 0.95);
  for (const char* k : {"sharpe", "sortino", "cagr", "ann_vol", "max_drawdown", "psr", "dsr"}) {
    REQUIRE(st[k].is_number());
    CHECK(std::isfinite(st[k].as_number()));
  }
  CHECK(st["trades"].as_int() > 5);
  CHECK(st["psr"].as_number() >= 0.0 && st["psr"].as_number() <= 1.0);
  CHECK(st["dsr"].as_number() >= 0.0 && st["dsr"].as_number() <= st["psr"].as_number() + 1e-12);
  REQUIRE(st["sharpe_ci"].size() == 2);
  CHECK(st["sharpe_ci"].at(0).as_number() <= st["sharpe"].as_number());
  CHECK(st["sharpe_ci"].at(1).as_number() >= st["sharpe"].as_number());
  for (const char* s : {"equity", "spread_z", "hedge_ratio", "position"}) {
    CHECK(bt[s]["dates"].size() <= 1000);
    CHECK_EQ(bt[s]["dates"].size(), bt[s]["values"].size());
    CHECK(bt[s]["dates"].at(bt[s]["dates"].size() - 1).as_string() == "2025-08-29");
  }
  CHECK_EQ(bt["equity"]["values"].at(0).as_number(), 1.0);
  for (const Json& p : bt["position"]["values"].as_array()) {
    const double v = p.as_number();
    CHECK(v == -1.0 || v == 0.0 || v == 1.0);
  }
  const double phi = bt["phi"].as_number();
  CHECK(phi > 0.0 && phi < 1.0);
  CHECK_NEAR(bt["half_life"].as_number(), std::log(0.5) / std::log(phi), 1e-9);
}

TEST_CASE("app/pairs: backtest responds to trials, costs and calibration") {
  Fixture fx;
  const std::string id = fx.add_planted_dataset(700);
  const std::string pair = R"({"dataset": ")" + id + R"(", "a": "S3", "b": "S1", "calibration_days": 250)";
  const Json base = fx.ok("/api/pairs/backtest", pair + "}");
  const Json& st = base["stats"];
  CHECK(all_finite(base));
  CHECK(st["trades"].as_int() >= 3);  // about five 2-sigma excursions are expected in 450 days
  CHECK(st["sharpe"].as_number() > 0.5);  // the planted spread reverts quickly
  CHECK_EQ(base["equity"]["dates"].size(), std::size_t{450});
  CHECK_EQ(st["days"].as_int(), 449);
  // S3 is built from S1, so S3 is modelled against S1, and the model recovers
  // the planted log-price spread: elasticity 1.5, half-life 5 days.
  CHECK(base["y"].as_string() == "S3");
  CHECK(base["x"].as_string() == "S1");
  CHECK(base["direction_loglik"]["a_on_b"].as_number() > base["direction_loglik"]["b_on_a"].as_number());
  CHECK_NEAR(base["hedge_ratio"]["values"].at(449).as_number(), 1.5, 0.1);
  CHECK_NEAR(base["half_life"].as_number(), 5.0, 1.5);
  // The order the legs are given in does not matter.
  const Json swapped = fx.ok("/api/pairs/backtest", R"({"dataset": ")" + id + R"(", "a": "S1", "b": "S3", "calibration_days": 250})");
  CHECK(swapped["y"].as_string() == "S3");
  CHECK_EQ(swapped["stats"]["sharpe"].as_number(), st["sharpe"].as_number());
  CHECK_EQ(swapped["phi"].as_number(), base["phi"].as_number());
  // n_trials defaults to all pairs of the dataset; more trials deflate more.
  const Json fifteen = fx.ok("/api/pairs/backtest", pair + R"(, "n_trials": 15})");
  CHECK_EQ(fifteen["stats"]["dsr"].as_number(), st["dsr"].as_number());
  const Json more = fx.ok("/api/pairs/backtest", pair + R"(, "n_trials": 5000})");
  CHECK(more["stats"]["dsr"].as_number() < st["dsr"].as_number());
  CHECK_EQ(more["stats"]["sharpe"].as_number(), st["sharpe"].as_number());
  // Higher costs, lower returns.
  const Json costly = fx.ok("/api/pairs/backtest", pair + R"(, "cost_bps": 20})");
  CHECK(costly["stats"]["cagr"].as_number() < st["cagr"].as_number());
  CHECK(costly["stats"]["total_cost"].as_number() > st["total_cost"].as_number());
  // An unrelated pair still produces finite statistics.
  const Json other = fx.ok("/api/pairs/backtest", R"({"dataset": ")" + id + R"(", "a": "S0", "b": "S2",
      "calibration_days": 300, "entry_z": 1.5, "exit_z": 0.2, "stop_z": 3})");
  CHECK(all_finite(other));
  CHECK_EQ(other["equity"]["dates"].size(), std::size_t{400});
  CHECK_EQ(other["stats"]["days"].as_int(), 399);
}

TEST_CASE("app/pairs: validation") {
  Fixture fx;
  auto scan = [&](const std::string& b) { return fx.post("/api/pairs/scan", b).status; };
  auto bt = [&](const std::string& b) { return fx.post("/api/pairs/backtest", b).status; };
  CHECK_EQ(scan("{}"), 400);
  CHECK_EQ(scan(R"({"dataset": "nope"})"), 404);
  CHECK_EQ(scan(R"({"dataset": "demo", "symbols": ["TECH-1"]})"), 422);
  CHECK_EQ(scan(R"({"dataset": "demo", "symbols": ["TECH-1", "NOPE"]})"), 422);
  CHECK_EQ(scan(R"({"dataset": "demo", "lookback_days": 20})"), 422);
  CHECK_EQ(scan(R"({"dataset": "demo", "max_results": 0})"), 422);
  CHECK_EQ(scan(R"({"dataset": "demo", "max_results": "all"})"), 400);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1"})"), 400);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-1"})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "NOPE", "b": "HLTH-1"})"), 422);
  CHECK_EQ(bt(R"({"dataset": "nope", "a": "A", "b": "B"})"), 404);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "entry_z": 0.4, "exit_z": 0.5})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "stop_z": 1.5})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "cost_bps": -1})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "calibration_days": 50})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "calibration_days": 2450})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "n_trials": 0})"), 422);
  CHECK_EQ(bt(R"({"dataset": "demo", "a": 1, "b": "HLTH-2"})"), 400);
  const HttpResponse r =
      fx.post("/api/pairs/backtest", R"({"dataset": "demo", "a": "HLTH-1", "b": "HLTH-2", "stop_z": 1.5})");
  CHECK(Json::parse(r.body)["error"]["message"].as_string().find("stop_z") != std::string::npos);
}
