#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <random>
#include <set>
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
    dir = fs::temp_directory_path() / ("qm_app_risk_" + std::to_string(rd()) + "_" + std::to_string(counter++));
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
  std::string demo_portfolio() const { return ws->portfolios().front().id; }
  /// A dataset of `n` assets and `T` business days of i.i.d. Student-t-ish returns.
  std::string add_random_dataset(std::size_t n, std::size_t T, std::uint64_t seed) {
    Dataset d;
    d.name = "random";
    std::int64_t day = *dates::parse_iso("2015-01-02");
    while (d.dates.size() < T) {
      if (dates::is_business_day(day)) d.dates.push_back(dates::to_iso(day));
      ++day;
    }
    Rng rng(seed);
    for (std::size_t i = 0; i < n; ++i) {
      d.assets.push_back({"A" + std::to_string(i), "Asset " + std::to_string(i), "equity", "Test"});
      std::vector<double> p(T);
      p[0] = 100.0;
      for (std::size_t t = 1; t < T; ++t) p[t] = p[t - 1] * std::exp(0.0002 + 0.01 * (1.0 + 0.2 * i) * rng.normal());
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

const Json* model(const Json& out, const std::string& key) {
  for (const Json& m : out["var"].as_array())
    if (m["model"].as_string() == key) return &m;
  return nullptr;
}

void check_series(const Json& s) {
  REQUIRE(s.is_object());
  CHECK_EQ(s["dates"].size(), s["values"].size());
  CHECK(s["dates"].size() <= 1000);
  CHECK(s["dates"].size() >= 2);
}

}  // namespace

TEST_CASE("app/risk: demo portfolio report") {
  Fixture fx;
  const std::string pid = fx.demo_portfolio();
  const Json out = fx.ok("/api/risk", R"({"portfolio": ")" + pid + R"(", "scenarios": [
      {"name": "Tech sell-off", "shocks": {"TECH-1": -0.3, "TECH-2": -0.3}},
      {"name": "Bonds down", "shocks": {"bond": -0.1, "BOND-LONG": -0.2}}]})");
  CHECK(all_finite(out));
  CHECK(out["as_of"].as_string() == "2025-08-29");
  const double value = out["value"].as_number();
  CHECK(value > 90000.0);
  // Weights: risky weights sum to one, cash is separate.
  double wsum = 0.0;
  for (const auto& [k, v] : out["weights"].as_object()) wsum += v.as_number();
  CHECK_NEAR(wsum, 1.0, 1e-12);
  const double cash_w = out["cash_weight"].as_number();
  CHECK_NEAR(cash_w, 2000.0 / value, 1e-12);

  const Json& st = out["stats"];
  for (const char* k : {"ann_return", "ann_vol", "sharpe", "sortino", "max_drawdown", "calmar", "cagr", "psr", "skew",
                        "excess_kurtosis", "n_days", "best_day", "worst_day"})
    CHECK(st[k].is_number());
  CHECK_EQ(st["n_days"].as_int(), 756);
  CHECK(st["ann_vol"].as_number() > 0.04 && st["ann_vol"].as_number() < 0.25);
  CHECK(st["worst_day"].as_number() < 0.0 && st["best_day"].as_number() > 0.0);

  // VaR models: positive loss fractions, ES >= VaR, backtests over the last 256 days.
  REQUIRE(out["var"].size() == 5);
  for (const char* key : {"historical", "gaussian", "cornish_fisher", "fhs_garch", "fhs_gjr"}) {
    const Json* m = model(out, key);
    REQUIRE(m != nullptr);
    const double v = (*m)["var"].as_number(), es = (*m)["es"].as_number();
    CHECK(v > 0.0 && v < 0.2);
    CHECK(es >= v);
    CHECK_NEAR((*m)["var_value"].as_number(), v * value, 1e-6 * value);
    const Json& bt = (*m)["backtest"];
    REQUIRE(bt.is_object());
    CHECK_EQ(bt["days"].as_int(), 256);
    CHECK_NEAR(bt["expected"].as_number(), 2.56, 1e-9);
    CHECK_NEAR(bt["rate"].as_number(), bt["exceptions"].as_number() / 256.0, 1e-12);
    for (const char* p : {"kupiec_p", "christoffersen_p", "cc_p"})
      CHECK(bt[p].as_number() >= 0.0 && bt[p].as_number() <= 1.0);
    CHECK(bt["pass"].as_bool() == (bt["cc_p"].as_number() > 0.05));
  }
  // The recommendation follows the documented rule: among the models that
  // pass, the lowest average VaR, where a model must beat the earlier one by
  // more than 0.01% to displace it.
  const std::string rec = out["recommended_model"].as_string();
  std::string expect;
  double best = 0.0;
  bool any_pass = false;
  for (const Json& m : out["var"].as_array()) any_pass = any_pass || m["backtest"]["pass"].as_bool();
  for (const Json& m : out["var"].as_array()) {
    const Json& bt = m["backtest"];
    if (any_pass && !bt["pass"].as_bool()) continue;
    const double score = any_pass ? bt["avg_var"].as_number() : bt["cc_p"].as_number();
    const bool better = any_pass ? score < best * (1.0 - 1e-4) : score > best;
    if (expect.empty() || better) expect = m["model"].as_string(), best = score;
  }
  CHECK(rec == expect);

  // Fitted volatility models: GARCH has no asymmetry term, GJR has one, and
  // both are covariance stationary with a sensible next-day forecast.
  for (const char* key : {"fhs_garch", "fhs_gjr"}) {
    const Json& f = (*model(out, key))["fit"];
    REQUIRE(f.is_object());
    CHECK(f["converged"].as_bool());
    CHECK(f["alpha"].as_number() >= 0.0 && f["beta"].as_number() >= 0.0);
    CHECK(f["persistence"].as_number() > 0.0 && f["persistence"].as_number() < 1.0);
    CHECK_NEAR(f["half_life_days"].as_number(), std::log(0.5) / std::log(f["persistence"].as_number()), 1e-9);
    CHECK(f["next_day_vol"].as_number() > 0.01 && f["next_day_vol"].as_number() < 1.0);
    CHECK(f["long_run_vol"].as_number() > 0.01 && f["long_run_vol"].as_number() < 1.0);
  }
  CHECK((*model(out, "fhs_garch"))["fit"]["gamma"].is_null());
  CHECK((*model(out, "fhs_gjr"))["fit"]["gamma"].as_number() >= 0.0);
  // GJR nests GARCH, so its likelihood is never meaningfully lower.
  CHECK((*model(out, "fhs_gjr"))["fit"]["loglik"].as_number() >=
        (*model(out, "fhs_garch"))["fit"]["loglik"].as_number() - 1e-3);
  // The demo has no leverage effect: GJR collapses to GARCH, the note says
  // so, and the tie goes to the simpler model.
  CHECK((*model(out, "fhs_gjr"))["fit"]["gamma"].as_number() < 1e-4);
  CHECK(rec != "fhs_gjr");
  bool gjr_note = false, vol_note = false;
  for (const Json& n : out["notes"].as_array()) {
    gjr_note = gjr_note || n.as_string().find("reduces to GARCH") != std::string::npos;
    vol_note = vol_note || n.as_string().find("half-life of about") != std::string::npos;
  }
  CHECK(gjr_note);
  CHECK(vol_note);

  // Risk contributions add up to the ex-ante volatility; shares add up to one.
  double csum = 0.0, psum = 0.0, rw = 0.0;
  for (const Json& c : out["risk_contributions"].as_array()) {
    csum += c["contribution"].as_number();
    psum += c["pct"].as_number();
    rw += c["weight"].as_number();
  }
  CHECK_EQ(out["risk_contributions"].size(), std::size_t{12});
  CHECK_NEAR(csum, out["ex_ante_vol"].as_number(), 1e-10);
  CHECK_NEAR(psum, 1.0, 1e-10);
  CHECK_NEAR(rw, 1.0, 1e-12);
  const auto& rcs = out["risk_contributions"].as_array();
  for (std::size_t k = 1; k < rcs.size(); ++k)
    CHECK(rcs[k - 1]["contribution"].as_number() >= rcs[k]["contribution"].as_number());

  // Correlation: symmetric, unit diagonal, within [-1, 1].
  const Json& corr = out["correlation"];
  CHECK(corr["method"].as_string() == "ledoit_wolf");
  CHECK(corr["shrinkage"].as_number() >= 0.0 && corr["shrinkage"].as_number() <= 1.0);
  REQUIRE(corr["matrix"].size() == 12);
  for (std::size_t i = 0; i < 12; ++i)
    for (std::size_t j = 0; j < 12; ++j) {
      const double c = corr["matrix"].at(i).at(j).as_number();
      CHECK(c >= -1.0 && c <= 1.0);
      CHECK_NEAR(c, corr["matrix"].at(j).at(i).as_number(), 1e-12);
      if (i == j) CHECK_EQ(c, 1.0);
    }

  // Series.
  check_series(out["equity"]);
  check_series(out["drawdown"]);
  check_series(out["rolling_vol"]);
  CHECK_NEAR(out["equity"]["values"].at(0).as_number(), value, 1e-6);
  CHECK(out["equity"]["dates"].at(out["equity"]["dates"].size() - 1).as_string() == "2025-08-29");
  double min_dd = 0.0;
  for (const Json& v : out["drawdown"]["values"].as_array()) {
    CHECK(v.as_number() <= 0.0);
    min_dd = std::min(min_dd, v.as_number());
  }
  CHECK_NEAR(-min_dd, st["max_drawdown"].as_number(), 1e-9);

  // Stress.
  const Json& stress = out["stress"];
  REQUIRE(stress["worst_days"].size() == 5);
  CHECK_NEAR(stress["worst_days"].at(0)["return"].as_number(), st["worst_day"].as_number(), 1e-15);
  for (std::size_t k = 1; k < 5; ++k)
    CHECK(stress["worst_days"].at(k)["return"].as_number() >= stress["worst_days"].at(k - 1)["return"].as_number());
  REQUIRE(stress["worst_windows"].size() == 5);
  std::vector<std::pair<std::string, std::string>> spans;
  for (const Json& w : stress["worst_windows"].as_array()) {
    for (const auto& [s, e] : spans) CHECK(w["end"].as_string() <= s || w["start"].as_string() >= e);
    spans.emplace_back(w["start"].as_string(), w["end"].as_string());
    CHECK(w["return"].as_number() < 0.0);
  }
  const Json& sc = stress["scenarios"];
  REQUIRE(sc.size() >= 2);
  CHECK(sc.at(0)["name"].as_string() == "Tech sell-off");
  const Json& wts = out["weights"];
  const double tech = -0.3 * (wts["TECH-1"].as_number() + wts["TECH-2"].as_number()) * (1.0 - cash_w);
  CHECK_NEAR(sc.at(0)["return"].as_number(), tech, 1e-12);
  CHECK_NEAR(sc.at(0)["value"].as_number(), tech * value, 1e-6);
  CHECK_EQ(sc.at(0)["by_symbol"].size(), std::size_t{2});
  // A sector or asset-class key applies to every member; a symbol key overrides it.
  const double bonds = (-0.1 * wts["BOND-AGG"].as_number() - 0.2 * wts["BOND-LONG"].as_number()) * (1.0 - cash_w);
  CHECK_NEAR(sc.at(1)["return"].as_number(), bonds, 1e-12);
  CHECK(!sc.at(0)["preset"].as_bool());
  bool replay = false;
  for (const Json& s : sc.as_array()) replay = replay || s["preset"].as_bool();
  CHECK(replay);
  CHECK(out["notes"].size() >= 1);
}

TEST_CASE("app/risk: confidence, horizon and value-free weights") {
  Fixture fx;
  const std::string base = R"({"dataset": "demo", "weights": {"TECH-1": 3, "BOND-AGG": 2, "GOLD-SPOT": 1},
      "preset_scenarios": false, "lookback_days": 600)";
  const Json r95 = fx.ok("/api/risk", base + R"(, "confidence": 0.95})");
  const Json r99 = fx.ok("/api/risk", base + R"(, "confidence": 0.99})");
  const Json r99h = fx.ok("/api/risk", base + R"(, "confidence": 0.99, "horizon_days": 10})");
  CHECK(r95["value"].is_null());
  CHECK_NEAR(r95["weights"]["TECH-1"].as_number(), 0.5, 1e-12);
  CHECK_EQ(r95["cash_weight"].as_number(), 0.0);
  CHECK_EQ(r95["risk_contributions"].size(), std::size_t{3});
  for (const char* key : {"historical", "gaussian", "cornish_fisher", "fhs_garch", "fhs_gjr"}) {
    const Json* a = model(r95, key);
    const Json* b = model(r99, key);
    const Json* c = model(r99h, key);
    REQUIRE(a && b && c);
    CHECK((*b)["var"].as_number() >= (*a)["var"].as_number());
    CHECK((*b)["es"].as_number() >= (*a)["es"].as_number());
    CHECK((*a)["es"].as_number() >= (*a)["var"].as_number());
    CHECK((*a)["var_value"].is_null());
    CHECK((*a)["es_value"].is_null());
    CHECK_REL((*c)["var"].as_number(), std::sqrt(10.0) * (*b)["var"].as_number(), 1e-12);
    CHECK_EQ((*a)["backtest"]["days"].as_int(), 100);
  }
  CHECK(r95["stress"]["scenarios"].size() == 0);
  CHECK(r95["stress"]["worst_days"].at(0)["value"].is_null());
  bool horizon_note = false;
  for (const Json& n : r99h["notes"].as_array())
    horizon_note = horizon_note || n.as_string().find("square root") != std::string::npos;
  CHECK(horizon_note);
  // Every covariance method produces a valid decomposition.
  for (const char* m : {"sample", "ledoit_wolf", "ledoit_wolf_cc", "denoised"}) {
    const Json out = fx.ok("/api/risk", R"({"dataset": "demo", "weights": {"TECH-1": 3, "BOND-AGG": 2, "GOLD-SPOT": 1},
        "preset_scenarios": false, "lookback_days": 300, "cov_method": ")" +
                                            std::string(m) + "\"}");
    double psum = 0.0;
    for (const Json& c : out["risk_contributions"].as_array()) psum += c["pct"].as_number();
    CHECK_NEAR(psum, 1.0, 1e-9);
    CHECK(out["correlation"]["method"].as_string() == m);
  }
}

TEST_CASE("app/risk: short histories skip the backtests") {
  Fixture fx;
  const std::string id = fx.add_random_dataset(3, 300, 11);
  const Json out = fx.ok("/api/risk", R"({"dataset": ")" + id + R"(", "holdings": [{"symbol": "A0", "shares": 10},
      {"symbol": "A2", "shares": 5}], "cash": 100, "lookback_days": 0})");
  CHECK(all_finite(out));
  CHECK_EQ(out["stats"]["n_days"].as_int(), 299);
  CHECK(out["recommended_model"].is_null());
  for (const Json& m : out["var"].as_array()) {
    CHECK(m["backtest"].is_null());
    CHECK(m["var"].as_number() > 0.0);
  }
  CHECK(out["value"].as_number() > 0.0);
  // lookback longer than the data is capped, with a note.
  const Json capped =
      fx.ok("/api/risk", R"({"dataset": ")" + id + R"(", "weights": {"A1": 1}, "lookback_days": 5000})");
  CHECK_EQ(capped["stats"]["n_days"].as_int(), 299);
  CHECK(capped["correlation"]["matrix"].size() == 1);
}

TEST_CASE("app/risk: validation") {
  Fixture fx;
  const std::string pid = fx.demo_portfolio();
  auto status = [&](const std::string& body) { return fx.post("/api/risk", body).status; };
  auto message = [&](const std::string& body) {
    return Json::parse(fx.post("/api/risk", body).body)["error"]["message"].as_string();
  };
  CHECK_EQ(status("{}"), 400);
  CHECK_EQ(status("[]"), 400);
  CHECK_EQ(status("not json"), 400);
  CHECK_EQ(status(R"({"portfolio": "ffffffff"})"), 404);
  CHECK_EQ(status(R"({"portfolio": 12})"), 400);
  CHECK_EQ(status(R"({"dataset": "nope", "weights": {"X": 1}})"), 404);
  CHECK_EQ(status(R"({"dataset": "demo", "weights": {"NOPE": 1}})"), 422);
  CHECK(message(R"({"dataset": "demo", "weights": {"NOPE": 1}})").find("weights") != std::string::npos);
  CHECK_EQ(status(R"({"dataset": "demo", "weights": {"TECH-1": -1}})"), 422);
  CHECK_EQ(status(R"({"dataset": "demo", "weights": {"TECH-1": "half"}})"), 400);
  CHECK_EQ(status(R"({"dataset": "demo", "weights": {"TECH-1": 1}, "holdings": []})"), 422);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "dataset": "demo", "weights": {"TECH-1": 1}})"), 422);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "confidence": 1.5})"), 422);
  CHECK(message(R"({"portfolio": ")" + pid + R"(", "confidence": 1.5})").find("confidence") != std::string::npos);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "confidence": "high"})"), 400);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "horizon_days": 0})"), 422);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "horizon_days": 2.5})"), 400);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "lookback_days": 30})"), 422);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "cov_method": "magic"})"), 422);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "scenarios": {}})"), 400);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "scenarios": [{"name": "x", "shocks": {"NOPE": -0.1}}]})"), 422);
  CHECK(message(R"({"portfolio": ")" + pid + R"(", "scenarios": [{"name": "x", "shocks": {"NOPE": -0.1}}]})")
            .find("scenarios[0].shocks.NOPE") != std::string::npos);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "scenarios": [{"name": "x", "shocks": {"TECH-1": -2}}]})"), 422);
  CHECK_EQ(status(R"({"portfolio": ")" + pid + R"(", "scenarios": [{"name": "x"}]})"), 400);
  // A portfolio with nothing in it.
  Json empty = Json::object();
  empty["dataset"] = "demo";
  empty["holdings"] = Json::array();
  empty["cash"] = 100;
  CHECK_EQ(fx.post("/api/risk", empty.dump()).status, 422);
  // Wrong method.
  HttpRequest get;
  get.method = "GET";
  get.path = "/api/risk";
  CHECK_EQ(fx.router.dispatch(get)->status, 405);
}
