// QMarket Desk execution planner: endpoint tests through Router::dispatch
// plus direct tests of the service functions.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/execution_service.hpp"
#include "qm/net/http.hpp"
#include "qm/strategy/almgren_chriss.hpp"
#include "qm/test/qm_test.hpp"

using qm::net::Json;

namespace {

struct Reply {
  int status = 0;
  Json body;
};

const qm::net::Router& execution_router() {
  static const qm::net::Router r = [] {
    qm::net::Router x;
    qm::app::register_execution_routes(x);
    return x;
  }();
  return r;
}

Reply send(const std::string& method, const std::string& body) {
  qm::net::HttpRequest req;
  req.method = method;
  req.path = req.target = "/api/execution/plan";
  req.body = body;
  req.headers.emplace_back("content-type", "application/json");
  const auto resp = execution_router().dispatch(req);
  REQUIRE(resp.has_value());
  return {resp->status, resp->body.empty() ? Json() : Json::parse(resp->body)};
}

Reply plan(const Json& body) { return send("POST", body.dump()); }

double num(const Json& j, const char* key) { return j[key].as_number(); }

std::vector<double> numbers(const Json& arr) {
  std::vector<double> v;
  for (const auto& e : arr.as_array()) v.push_back(e.as_number());
  return v;
}

// Almgren & Chriss (2000), section 4 example: 1e6 shares at 50 over 5 days,
// spread 1/8 (25 bps), ADV 5e6, daily vol 0.95 / 50 = 1.9%.
Json paper_request() {
  return Json::object({{"side", "sell"},
                       {"shares", 1e6},
                       {"price", 50.0},
                       {"adv", 5e6},
                       {"daily_vol", 0.019},
                       {"spread_bps", 25},
                       {"days", 5},
                       {"periods", 5},
                       {"risk_aversion", 1e-6}});
}

qm::strategy::AlmgrenChrissParams paper_params(double lambda) {
  qm::strategy::AlmgrenChrissParams p;
  p.shares = 1e6;
  p.horizon = 5;
  p.periods = 5;
  p.sigma = 0.95;
  p.eta = 2.5e-6;
  p.gamma = 2.5e-7;
  p.epsilon = 0.0625;
  p.lambda = lambda;
  return p;
}

}  // namespace

TEST_CASE("app/execution/calibration: rules of thumb give the Almgren-Chriss (2000) example parameters") {
  qm::app::ExecutionRequest r;
  r.shares = 1e6, r.price = 50, r.adv = 5e6, r.daily_vol = 0.019, r.spread_bps = 25, r.days = 5, r.periods = 5;
  const auto ip = qm::app::calibrate_impact(r);
  CHECK_REL(ip.eta, 2.5e-6, 1e-12);
  CHECK_REL(ip.gamma, 2.5e-7, 1e-12);
  CHECK_REL(ip.epsilon, 0.0625, 1e-12);
  CHECK_REL(ip.sigma, 0.95, 1e-12);
  CHECK(ip.eta_calibrated && ip.gamma_calibrated);

  const Reply res = plan(paper_request());
  REQUIRE(res.status == 200);
  const Json& b = res.body;
  CHECK_REL(num(b["params"], "eta"), 2.5e-6, 1e-12);
  CHECK_REL(num(b["params"], "gamma"), 2.5e-7, 1e-12);
  CHECK_REL(num(b["params"], "epsilon"), 0.0625, 1e-12);
  CHECK_REL(num(b["params"], "sigma"), 0.95, 1e-12);

  // The schedule and costs are the library's for the paper's parameters.
  const auto lib = qm::strategy::almgren_chriss(paper_params(1e-6));
  CHECK_REL(num(b["params"], "kappa"), lib.kappa, 1e-12);
  CHECK_NEAR(num(b["params"], "kappa"), 0.6, 0.01);  // the paper's kappa ~ 0.6 per day
  const auto t = numbers(b["schedule"]["t"]), x = numbers(b["schedule"]["holdings"]), n = numbers(b["schedule"]["trades"]);
  REQUIRE(x.size() == 6u);
  REQUIRE(n.size() == 5u);
  for (std::size_t j = 0; j < x.size(); ++j) {
    CHECK_NEAR(t[j], static_cast<double>(j), 1e-12);
    CHECK_REL(x[j] + 1.0, lib.holdings[j] + 1.0, 1e-12);
  }
  for (std::size_t j = 0; j < n.size(); ++j) CHECK_REL(n[j], lib.trades[j], 1e-12);
  CHECK_REL(x.front(), 1e6, 1e-15);
  CHECK_NEAR(x.back(), 0.0, 1e-6);
  CHECK_REL(num(b, "expected_cost"), lib.expected_cost, 1e-12);
  CHECK_REL(num(b, "cost_sd"), std::sqrt(lib.variance), 1e-12);
  CHECK_REL(num(b, "cost_bps"), 1e4 * lib.expected_cost / 5e7, 1e-12);
  CHECK_REL(num(b, "cost_sd_bps"), 1e4 * std::sqrt(lib.variance) / 5e7, 1e-12);
  CHECK_REL(num(b, "half_life_periods"), 1.0 / lib.kappa, 1e-12);  // tau = 1 day
  CHECK_REL(num(b, "max_participation"), n.front() / 5e6, 1e-12);   // front-loaded: first slice is largest
  CHECK(num(b, "expected_cost") > 0.0);
  CHECK(b["notes"].size() >= 2u);

  // The closed-form cost is the mean implementation shortfall of the schedule.
  qm::strategy::ExecutionSchedule s;
  s.trades = n;
  const auto [mc_mean, mc_var] = qm::strategy::simulate_shortfall(paper_params(1e-6), s, 40000, 5);
  CHECK_REL(mc_mean, num(b, "expected_cost"), 0.03);
  CHECK_REL(std::sqrt(mc_var), num(b, "cost_sd"), 0.02);
}

TEST_CASE("app/execution/frontier: expected cost rises and risk falls with risk aversion") {
  const Reply res = plan(paper_request());
  REQUIRE(res.status == 200);
  const Json& fr = res.body["frontier"];
  REQUIRE(fr.size() == 12u);
  CHECK_REL(num(fr.at(0), "risk_aversion"), 1e-8, 1e-12);
  CHECK_REL(num(fr.at(11), "risk_aversion"), 1e-4, 1e-12);
  const double ratio = num(fr.at(1), "risk_aversion") / num(fr.at(0), "risk_aversion");
  for (std::size_t i = 1; i < fr.size(); ++i) {
    CHECK_REL(num(fr.at(i), "risk_aversion") / num(fr.at(i - 1), "risk_aversion"), ratio, 1e-12);
    CHECK(num(fr.at(i), "expected_cost") > num(fr.at(i - 1), "expected_cost"));
    CHECK(num(fr.at(i), "cost_sd") < num(fr.at(i - 1), "cost_sd"));
  }
  // TWAP is the cheapest and riskiest point of all.
  const Json& twap = res.body["twap"];
  for (const auto& p : fr.as_array()) {
    CHECK(num(p, "expected_cost") >= num(twap, "expected_cost"));
    CHECK(num(p, "cost_sd") <= num(twap, "cost_sd"));
  }
  CHECK(num(res.body, "expected_cost") > num(twap, "expected_cost"));
  CHECK(num(res.body, "cost_sd") < num(twap, "cost_sd"));
}

TEST_CASE("app/execution/twap: zero risk aversion gives the linear schedule") {
  Json req = paper_request();
  req["risk_aversion"] = 0.0;
  req["periods"] = 10;
  const Reply res = plan(req);
  REQUIRE(res.status == 200);
  const Json& b = res.body;
  const auto x = numbers(b["schedule"]["holdings"]), n = numbers(b["schedule"]["trades"]);
  REQUIRE(x.size() == 11u);
  for (std::size_t j = 0; j < x.size(); ++j) CHECK_NEAR(x[j], 1e6 * (1.0 - j / 10.0), 1e-6);
  for (double v : n) CHECK_REL(v, 1e5, 1e-12);
  CHECK_EQ(num(b["params"], "kappa"), 0.0);
  CHECK(b["half_life_periods"].is_null());
  // E[cost] = gamma X^2 / 2 + eps X + (eta - gamma tau / 2) X^2 / T.
  const double tau = 0.5, X = 1e6;
  const double analytic = 0.5 * 2.5e-7 * X * X + 0.0625 * X + (2.5e-6 - 0.5 * 2.5e-7 * tau) * X * X / 5.0;
  CHECK_REL(num(b, "expected_cost"), analytic, 1e-12);
  CHECK_REL(num(b["twap"], "expected_cost"), analytic, 1e-12);
  CHECK_REL(num(b["twap"], "cost_sd"), num(b, "cost_sd"), 1e-12);
  CHECK_REL(num(b, "max_participation"), 1e5 / (5e6 * tau), 1e-12);
  // The frontier is centred where kappa T = 1.
  const Json& fr = b["frontier"];
  REQUIRE(fr.size() == 12u);
  const double centre = std::sqrt(num(fr.at(0), "risk_aversion") * num(fr.at(11), "risk_aversion"));
  auto p = paper_params(centre);
  p.periods = 10;
  CHECK_REL(qm::strategy::almgren_chriss(p).kappa * 5.0, 1.0, 1e-9);

  // lambda -> 0 converges to TWAP.
  req["risk_aversion"] = 1e-14;
  const auto near = numbers(plan(req).body["schedule"]["holdings"]);
  for (std::size_t j = 0; j < near.size(); ++j) CHECK_NEAR(near[j], 1e6 * (1.0 - j / 10.0), 1.0);
}

TEST_CASE("app/execution/buy: a buy program mirrors the signs of the sell schedule") {
  Json req = paper_request();
  req["periods"] = 8;
  const Reply sell = plan(req);
  req["side"] = "buy";
  const Reply buy = plan(req);
  REQUIRE(sell.status == 200);
  REQUIRE(buy.status == 200);
  const auto xs = numbers(sell.body["schedule"]["holdings"]), xb = numbers(buy.body["schedule"]["holdings"]);
  const auto ns = numbers(sell.body["schedule"]["trades"]), nb = numbers(buy.body["schedule"]["trades"]);
  for (std::size_t j = 0; j < xs.size(); ++j) CHECK_EQ(xb[j], -xs[j]);
  for (std::size_t j = 0; j < ns.size(); ++j) {
    CHECK_EQ(nb[j], -ns[j]);
    CHECK(ns[j] > 0.0);
  }
  for (const char* k : {"expected_cost", "cost_sd", "cost_bps", "max_participation"})
    CHECK_EQ(num(buy.body, k), num(sell.body, k));
  CHECK(num(buy.body, "expected_cost") > 0.0);
  CHECK(buy.body["frontier"] == sell.body["frontier"]);
}

TEST_CASE("app/execution/overrides: user impact parameters replace the calibrated ones") {
  Json req = paper_request();
  req["eta"] = 5e-6;
  const Reply a = plan(req);
  REQUIRE(a.status == 200);
  CHECK_EQ(num(a.body["params"], "eta"), 5e-6);
  CHECK_REL(num(a.body["params"], "gamma"), 2.5e-7, 1e-12);
  CHECK(a.body["notes"].at(0).as_string().find("as given") != std::string::npos);
  // Higher temporary impact: a slower schedule (smaller kappa) than the calibrated one.
  CHECK(num(a.body["params"], "kappa") < num(plan(paper_request()).body["params"], "kappa"));
  req["gamma"] = 0.0;
  const Reply b = plan(req);
  CHECK_EQ(num(b.body["params"], "gamma"), 0.0);
  // No spread needed when eta is given.
  req["spread_bps"] = 0;
  const Reply c = plan(req);
  CHECK_EQ(c.status, 200);
  CHECK_EQ(num(c.body["params"], "epsilon"), 0.0);

  qm::app::ExecutionRequest r;
  r.shares = 5e5, r.price = 20, r.adv = 1e6, r.daily_vol = 0.03, r.spread_bps = 10, r.days = 1, r.periods = 13;
  r.risk_aversion = 2e-6;
  const auto pl = qm::app::plan_execution(r);
  double peak = 0.0;
  for (double v : pl.trades) peak = std::max(peak, std::fabs(v));
  CHECK_REL(pl.max_participation, peak / (1e6 / 13.0), 1e-12);
  CHECK_EQ(pl.frontier.size(), 12u);
  // 50% of ADV in one day: the participation warning is raised.
  bool warned = false;
  for (const auto& note : pl.notes) warned |= note.find("Peak participation") != std::string::npos;
  CHECK(warned);
}

TEST_CASE("app/execution/validation: type errors are 400 and semantic errors 422") {
  auto with = [](const char* key, Json v) {
    Json j = paper_request();
    j[key] = std::move(v);
    return plan(j);
  };
  CHECK_EQ(with("shares", "1e6").status, 400);
  CHECK_EQ(with("periods", 2.5).status, 400);
  CHECK_EQ(with("side", 1).status, 400);
  CHECK_EQ(with("eta", "auto").status, 400);
  Json no_price = paper_request();
  no_price.erase("price");
  const Reply missing = plan(no_price);
  CHECK_EQ(missing.status, 400);
  CHECK(missing.body["error"]["message"].as_string().find("price") != std::string::npos);
  CHECK_EQ(send("POST", "not json").status, 400);
  CHECK_EQ(send("GET", "").status, 405);

  const Reply neg = with("shares", -1.0);
  CHECK_EQ(neg.status, 422);
  CHECK(neg.body["error"]["code"].as_string() == "unprocessable");
  CHECK(neg.body["error"]["message"].as_string().find("shares") != std::string::npos);
  CHECK_EQ(with("side", "hold").status, 422);
  CHECK_EQ(with("periods", 0).status, 422);
  CHECK_EQ(with("periods", 5000).status, 422);
  CHECK_EQ(with("adv", 0.0).status, 422);
  CHECK_EQ(with("daily_vol", 0.0).status, 422);
  CHECK_EQ(with("days", -2.0).status, 422);
  CHECK_EQ(with("spread_bps", 0.0).status, 422);  // nothing to calibrate eta from
  CHECK_EQ(with("risk_aversion", -1e-6).status, 422);
  // Extreme urgency on a fine grid would overflow sinh(kappa T): kappa T is about 2,800 here.
  Json urgent = paper_request();
  urgent["periods"] = 2000;
  urgent["risk_aversion"] = 1.0;
  CHECK_EQ(plan(urgent).status, 422);
  // Very high but representable urgency trades almost everything in the first period.
  const Reply fast = with("risk_aversion", 1e3);
  REQUIRE(fast.status == 200);
  CHECK(fast.body["schedule"]["trades"].at(0).as_number() > 0.999 * 1e6);
  CHECK_EQ(fast.body["frontier"].size(), 12u);
  CHECK_EQ(with("eta", 0.0).status, 422);
  CHECK_EQ(with("gamma", -1.0).status, 422);
  Json bad_tilde = paper_request();
  bad_tilde["eta"] = 1e-7;
  bad_tilde["gamma"] = 1e-6;  // eta - gamma tau / 2 < 0
  CHECK_EQ(plan(bad_tilde).status, 422);
}

TEST_CASE("app/execution/contract: the response carries every field documented in DESK_API.md") {
  const Json b = plan(paper_request()).body;
  for (const char* k : {"params", "schedule", "expected_cost", "cost_sd", "cost_bps", "twap", "frontier",
                        "max_participation", "half_life_periods", "notes"})
    CHECK(b.contains(k));
  for (const char* k : {"eta", "gamma", "epsilon", "sigma", "kappa"}) CHECK(b["params"].contains(k));
  for (const char* k : {"t", "holdings", "trades"}) CHECK(b["schedule"].contains(k));
  for (const char* k : {"expected_cost", "cost_sd", "cost_bps"}) CHECK(b["twap"].contains(k));
  for (const char* k : {"risk_aversion", "expected_cost", "cost_sd"}) CHECK(b["frontier"].at(0).contains(k));
}
