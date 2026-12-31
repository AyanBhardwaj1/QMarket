#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/demo_data.hpp"
#include "qm/app/portfolio_math.hpp"
#include "qm/app/workspace.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/risk/portfolio.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;
using math::Matrix;
using math::Vector;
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
    dir = fs::temp_directory_path() / ("qm_app_opt_" + std::to_string(rd()) + "_" + std::to_string(counter++));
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
  HttpResponse post(const std::string& body) {
    HttpRequest req;
    req.method = "POST";
    req.path = req.target = "/api/optimize";
    req.body = body;
    auto r = router.dispatch(req);
    REQUIRE(r.has_value());
    return *r;
  }
  Json ok(const std::string& body) {
    const HttpResponse r = post(body);
    if (r.status != 200) std::printf("unexpected %d: %s\n", r.status, r.body.c_str());
    REQUIRE(r.status == 200);
    return Json::parse(r.body);
  }
};

const Json& method(const Json& out, const char* key) {
  for (const Json& m : out["methods"].as_array())
    if (m["method"].as_string() == key) return m;
  REQUIRE(false);
  return out;
}

double sum_weights(const Json& w) {
  double s = 0.0;
  for (const auto& [k, v] : w.as_object()) s += v.as_number();
  return s;
}

/// Random positive-definite covariance with a factor structure.
Matrix random_cov(std::size_t n, std::uint64_t seed) {
  Rng rng(seed);
  Matrix B(n, 3);
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t k = 0; k < 3; ++k) B(i, k) = 0.1 * rng.normal();
  Matrix C(n, n);
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t j = 0; j < n; ++j) {
      double s = 0.0;
      for (std::size_t k = 0; k < 3; ++k) s += B(i, k) * B(j, k);
      C(i, j) = s + (i == j ? 0.002 + 0.01 * rng.uniform() : 0.0);
    }
  return C;
}

double variance(const Vector& w, const Matrix& C) {
  double v = 0.0;
  for (std::size_t i = 0; i < w.size(); ++i)
    for (std::size_t j = 0; j < w.size(); ++j) v += w[i] * C(i, j) * w[j];
  return v;
}

}  // namespace

TEST_CASE("app/optimize: all seven methods on the demo universe") {
  Fixture fx;
  const std::string pid = fx.ws->portfolios().front().id;
  const Json out = fx.ok(R"({"dataset": "demo", "current": {"portfolio": ")" + pid + R"("}})");
  CHECK(out["as_of"].as_string() == "2025-08-29");
  CHECK_EQ(out["symbols"].size(), std::size_t{12});
  REQUIRE(out["methods"].size() == 7);
  const char* keys[] = {"equal",       "inverse_vol", "min_variance",       "min_variance_long_only",
                        "risk_parity", "hrp",         "max_diversification"};
  double min_vol = 1e9;
  std::string min_key;
  for (const char* k : keys) {
    const Json& m = method(out, k);
    CHECK(!m["label"].as_string().empty());
    CHECK(!m.contains("error"));
    CHECK_NEAR(sum_weights(m["weights"]), 1.0, 1e-8);
    CHECK_NEAR(sum_weights(m["risk_pct"]), 1.0, 1e-8);
    CHECK_EQ(m["weights"].size(), std::size_t{12});
    double sq = 0.0, mx = -1e9;
    for (const auto& [s, w] : m["weights"].as_object()) {
      sq += w.as_number() * w.as_number();
      mx = std::max(mx, w.as_number());
      if (std::string(k) != "min_variance") CHECK(w.as_number() >= -1e-12);
    }
    CHECK_NEAR(m["effective_n"].as_number(), 1.0 / sq, 1e-9);
    CHECK_NEAR(m["max_weight"].as_number(), mx, 1e-15);
    const double vol = m["ex_ante_vol"].as_number();
    CHECK(vol > 0.0 && vol < 0.3);
    if (vol < min_vol) min_vol = vol, min_key = k;
    // Backtest.
    const Json& bt = m["backtest"];
    REQUIRE(bt.is_object());
    for (const char* f : {"ann_return", "ann_vol", "sharpe", "max_drawdown", "turnover", "psr"})
      CHECK(bt[f].is_number());
    CHECK(bt["ann_vol"].as_number() > 0.0);
    CHECK(bt["max_drawdown"].as_number() >= 0.0 && bt["max_drawdown"].as_number() < 1.0);
    CHECK(bt["turnover"].as_number() >= 0.0);
    const Json& eq = bt["equity"];
    CHECK(eq["dates"].size() <= 1000);
    CHECK(eq["dates"].at(0).as_string() == make_demo_dataset().dates[504]);
    CHECK(eq["dates"].at(eq["dates"].size() - 1).as_string() == "2025-08-29");
    // Trades: applying them moves the account to (about) the target weights.
    CHECK(m["trades"].size() > 0);
    CHECK(m["est_cost"].as_number() > 0.0);
    for (const Json& t : m["trades"].as_array()) {
      CHECK_EQ(t["shares"].as_number(), std::round(t["shares"].as_number()));
      CHECK_NEAR(t["to_weight"].as_number(), m["weights"][t["symbol"].as_string()].as_number(), 1e-15);
    }
  }
  // Unconstrained minimum variance has the lowest ex-ante volatility.
  CHECK(min_key == "min_variance");
  CHECK(method(out, "min_variance_long_only")["ex_ante_vol"].as_number() <=
        method(out, "inverse_vol")["ex_ante_vol"].as_number());
  // Equal risk contribution: every asset carries the same share of risk.
  for (const auto& [s, p] : method(out, "risk_parity")["risk_pct"].as_object())
    CHECK_NEAR(p.as_number(), 1.0 / 12, 1e-4);
  // Maximum diversification has the highest diversification ratio of the long-only rules.
  const double dr_max = method(out, "max_diversification")["diversification_ratio"].as_number();
  for (const char* k : {"equal", "inverse_vol", "min_variance_long_only", "risk_parity", "hrp"})
    CHECK(dr_max >= method(out, k)["diversification_ratio"].as_number() - 1e-9);
  CHECK_NEAR(method(out, "equal")["effective_n"].as_number(), 12.0, 1e-9);
  // Equal weight still trades between rebalances (prices drift) and so has turnover.
  CHECK(method(out, "equal")["backtest"]["turnover"].as_number() > 0.0);
}

TEST_CASE("app/optimize: max_weight caps the long-only methods") {
  Fixture fx;
  const Json out = fx.ok(R"({"dataset": "demo", "max_weight": 0.15, "value": 100000, "rebalance_days": 63,
      "lookback_days": 252, "cov_method": "ledoit_wolf_cc"})");
  for (const char* k : {"min_variance_long_only", "risk_parity", "hrp", "max_diversification"}) {
    const Json& m = method(out, k);
    CHECK(m["max_weight"].as_number() <= 0.15 + 1e-9);
    CHECK_NEAR(sum_weights(m["weights"]), 1.0, 1e-9);
  }
  // Uncapped rules are reported as they are.
  CHECK(method(out, "inverse_vol")["max_weight"].as_number() > 0.15);
  // Trades from cash: a buy list worth about the requested value.
  const Json& eqw = method(out, "equal");
  double bought = 0.0;
  for (const Json& t : eqw["trades"].as_array()) {
    CHECK(t["shares"].as_number() > 0.0);
    CHECK_EQ(t["from_weight"].as_number(), 0.0);
    bought += t["notional"].as_number();
  }
  CHECK_NEAR(bought, 100000.0, 2000.0);
  CHECK_NEAR(eqw["est_cost"].as_number(), bought * 5e-4, 1e-6);
  CHECK_NEAR(eqw["backtest"]["equity"]["values"].at(0).as_number(), 100000.0, 1e-9);

  // Subsets, method lists and no trades without a portfolio or value.
  const Json sub = fx.ok(R"({"dataset": "demo", "symbols": ["TECH-1", "BOND-AGG", "GOLD-SPOT"],
      "methods": ["min_variance", "hrp"], "cost_bps": 0})");
  REQUIRE(sub["methods"].size() == 2);
  CHECK_EQ(sub["symbols"].size(), std::size_t{3});
  CHECK(sub["methods"].at(0)["trades"].size() == 0);
  CHECK(sub["methods"].at(0)["est_cost"].is_null());
  // Costs reduce returns: compare against the same request with high costs.
  const Json costly = fx.ok(R"({"dataset": "demo", "symbols": ["TECH-1", "BOND-AGG", "GOLD-SPOT"],
      "methods": ["min_variance", "hrp"], "cost_bps": 100})");
  CHECK(costly["methods"].at(1)["backtest"]["ann_return"].as_number() <
        sub["methods"].at(1)["backtest"]["ann_return"].as_number());
  CHECK_NEAR(costly["methods"].at(1)["backtest"]["turnover"].as_number(),
             sub["methods"].at(1)["backtest"]["turnover"].as_number(), 0.05);
}

TEST_CASE("app/optimize: trades from holdings, including symbols outside the universe") {
  Fixture fx;
  const std::string request = R"({"dataset": "demo", "symbols": ["TECH-1", "BOND-AGG"], "methods": ["equal"],
      "current": {"holdings": [{"symbol": "TECH-1", "shares": 100}, {"symbol": "GOLD-SPOT", "shares": 2}],
                  "cash": 5000})";
  const Json out = fx.ok(request + "}");
  const Json& m = out["methods"].at(0);
  std::map<std::string, double> shares;
  for (const Json& t : m["trades"].as_array()) shares[t["symbol"].as_string()] = t["shares"].as_number();
  CHECK_EQ(shares["GOLD-SPOT"], -2.0);  // sold: outside the optimised symbols
  CHECK(shares["BOND-AGG"] > 0.0);
  CHECK(shares["TECH-1"] < 0.0);
  bool note = false;
  for (const Json& n : out["notes"].as_array()) note = note || n.as_string().find("outside") != std::string::npos;
  CHECK(note);
  // Investing the cash as well buys more.
  const Json all = fx.ok(request + R"(, "invest_cash": true})");
  double net = 0.0, net_all = 0.0;
  for (const Json& t : m["trades"].as_array()) net += t["notional"].as_number();
  for (const Json& t : all["methods"].at(0)["trades"].as_array()) net_all += t["notional"].as_number();
  CHECK_NEAR(net, 0.0, 300.0);
  CHECK_NEAR(net_all, 5000.0, 300.0);
  // A cash-only account invests its cash; an empty one falls back to `value`.
  auto bought = [&](const std::string& body) {
    double total = 0.0;
    const Json res = fx.ok(body);
    for (const Json& t : res["methods"].at(0)["trades"].as_array()) {
      CHECK(t["shares"].as_number() > 0.0);
      total += t["notional"].as_number();
    }
    return total;
  };
  CHECK_NEAR(bought(R"({"dataset": "demo", "symbols": ["TECH-1", "BOND-AGG"], "methods": ["equal"],
      "current": {"holdings": [], "cash": 10000}})"),
             10000.0, 300.0);
  CHECK_NEAR(bought(R"({"dataset": "demo", "symbols": ["TECH-1", "BOND-AGG"], "methods": ["equal"],
      "current": {"holdings": []}, "value": 20000})"),
             20000.0, 300.0);
}

TEST_CASE("app/optimize: validation") {
  Fixture fx;
  CHECK_EQ(fx.post("{}").status, 400);
  CHECK_EQ(fx.post(R"({"dataset": 3})").status, 400);
  CHECK_EQ(fx.post(R"({"dataset": "nope"})").status, 404);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "symbols": ["TECH-1"]})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "symbols": ["TECH-1", "NOPE"]})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "symbols": ["TECH-1", "TECH-1"]})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "symbols": "TECH-1"})").status, 400);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "methods": ["magic"]})").status, 422);
  const HttpResponse r = fx.post(R"({"dataset": "demo", "methods": ["hrp", "magic"]})");
  CHECK(Json::parse(r.body)["error"]["message"].as_string().find("methods[1]") != std::string::npos);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "max_weight": 0.05})").status, 422);  // 12 x 0.05 < 1
  CHECK_EQ(fx.post(R"({"dataset": "demo", "max_weight": 0})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "max_weight": 1.5})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "lookback_days": 10})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "rebalance_days": 0})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "cost_bps": -1})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "cov_method": "nope"})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "current": {"portfolio": "ffffffff"}})").status, 404);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "current": {}})").status, 400);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "current": {"holdings": [{"symbol": "X", "shares": 1}]}})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "value": -5})").status, 422);
  CHECK_EQ(fx.post(R"({"dataset": "demo", "value": "lots"})").status, 400);
}

TEST_CASE("app/optimize: capped weights, capped simplex and maximum diversification") {
  // cap_weights: water-filling keeps the order and the sum.
  const Vector w = cap_weights({0.5, 0.3, 0.1, 0.1}, 0.3);
  CHECK_NEAR(w[0], 0.3, 1e-12);
  CHECK_NEAR(w[1], 0.3, 1e-12);
  CHECK_NEAR(w[2], 0.2, 1e-12);
  CHECK_NEAR(w[3], 0.2, 1e-12);
  const Vector w2 = cap_weights({0.7, 0.2, 0.1}, 0.4);
  CHECK_NEAR(w2[0], 0.4, 1e-12);
  CHECK_NEAR(w2[1], 0.4, 1e-12);
  CHECK_NEAR(w2[2], 0.2, 1e-12);
  CHECK_THROWS(cap_weights({0.5, 0.5}, 0.4));
  const Vector same = cap_weights({0.2, 0.8}, 1.0);
  CHECK_NEAR(same[1], 0.8, 1e-15);

  // Capped-simplex projection: feasible and optimal (KKT: v - x = tau + mu_i, mu_i >= 0 at the cap).
  Rng rng(5);
  for (int trial = 0; trial < 50; ++trial) {
    Vector v(8);
    for (double& x : v) x = rng.normal();
    const double cap = 0.15 + 0.1 * rng.uniform();
    const Vector x = project_capped_simplex(v, cap);
    double s = 0.0;
    for (double xi : x) {
      s += xi;
      CHECK(xi >= -1e-12 && xi <= cap + 1e-12);
    }
    CHECK_NEAR(s, 1.0, 1e-10);
    double tau = NAN;
    for (std::size_t i = 0; i < 8; ++i)
      if (x[i] > 1e-9 && x[i] < cap - 1e-9) tau = v[i] - x[i];
    if (std::isfinite(tau))
      for (std::size_t i = 0; i < 8; ++i) {
        if (x[i] <= 1e-9)
          CHECK(v[i] - tau <= 1e-8);
        else if (x[i] >= cap - 1e-9)
          CHECK(v[i] - tau >= cap - 1e-8);
        else
          CHECK_NEAR(v[i] - tau, x[i], 1e-9);
      }
  }

  // The capped minimum-variance solution beats random feasible portfolios.
  const Matrix C = random_cov(10, 9);
  const double cap = 0.2;
  const Vector mv = min_variance_capped(C, cap);
  double s = 0.0;
  for (double x : mv) {
    s += x;
    CHECK(x >= -1e-9 && x <= cap + 1e-9);
  }
  CHECK_NEAR(s, 1.0, 1e-9);
  const double best = variance(mv, C);
  for (int trial = 0; trial < 200; ++trial) {
    Vector v(10);
    for (double& x : v) x = rng.uniform();
    const Vector feasible = project_capped_simplex(v, cap);
    CHECK(variance(feasible, C) >= best - 1e-12);
  }
  // Without a binding cap it agrees with the library's long-only solver.
  const Vector free = min_variance_capped(C, 1.0);
  const Vector lib = risk::min_variance_long_only(C);
  for (std::size_t i = 0; i < 10; ++i) CHECK_NEAR(free[i], lib[i], 1e-9);

  // Maximum diversification: on a diagonal covariance it is inverse volatility;
  // in general it beats every random long-only portfolio's ratio.
  Matrix D(3, 3);
  D(0, 0) = 0.04;
  D(1, 1) = 0.01;
  D(2, 2) = 0.09;
  const Vector md = max_diversification(D);
  const double inv[3] = {1 / 0.2, 1 / 0.1, 1 / 0.3};
  const double inv_sum = inv[0] + inv[1] + inv[2];
  for (std::size_t i = 0; i < 3; ++i) CHECK_NEAR(md[i], inv[i] / inv_sum, 1e-8);
  CHECK_NEAR(diversification_ratio(md, D), std::sqrt(3.0), 1e-8);
  const Vector mdc = max_diversification(C);
  const double dr = diversification_ratio(mdc, C);
  for (int trial = 0; trial < 200; ++trial) {
    Vector v(10);
    double t = 0.0;
    for (double& x : v) t += (x = rng.uniform());
    for (double& x : v) x /= t;
    CHECK(diversification_ratio(v, C) <= dr + 1e-9);
  }
  CHECK_NEAR(effective_n({0.5, 0.5}), 2.0, 1e-15);
  CHECK_NEAR(effective_n({1.0, 0.0, 0.0}), 1.0, 1e-15);
}
