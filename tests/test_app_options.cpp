// QMarket Desk options lab: endpoint tests through Router::dispatch plus
// direct tests of the service functions.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/options_service.hpp"
#include "qm/math/special.hpp"
#include "qm/net/http.hpp"
#include "qm/pricing/american.hpp"
#include "qm/pricing/black_scholes.hpp"
#include "qm/pricing/heston.hpp"
#include "qm/test/qm_test.hpp"
#include "qm/vol/svi.hpp"

using qm::net::Json;
using qm::pricing::OptionType;

namespace {

struct Reply {
  int status = 0;
  Json body;
};

const qm::net::Router& options_router() {
  static const qm::net::Router r = [] {
    qm::net::Router x;
    qm::app::register_options_routes(x);
    return x;
  }();
  return r;
}

Reply send(const std::string& method, const std::string& path, const std::string& body) {
  qm::net::HttpRequest req;
  req.method = method;
  req.path = path;
  req.target = path;
  req.body = body;
  req.headers.emplace_back("content-type", "application/json");
  const auto resp = options_router().dispatch(req);
  REQUIRE(resp.has_value());
  return {resp->status, resp->body.empty() ? Json() : Json::parse(resp->body)};
}

Reply post(const std::string& path, const Json& body) { return send("POST", path, body.dump()); }

double num(const Json& j, const char* key) { return j[key].as_number(); }

int count_nulls(const Json& j) {
  if (j.is_null()) return 1;
  int n = 0;
  if (j.is_array())
    for (const auto& e : j.as_array()) n += count_nulls(e);
  if (j.is_object())
    for (const auto& [k, v] : j.as_object()) n += count_nulls(v);
  return n;
}

Json price_request(const char* type, double spot, double strike, double days, double rate, double dividend,
                   double vol) {
  return Json::object({{"type", type},
                       {"spot", spot},
                       {"strike", strike},
                       {"days", days},
                       {"rate", rate},
                       {"dividend", dividend},
                       {"vol", vol}});
}

Json heston_request(const char* type, double spot, double strike, double days, double rate, double dividend,
                    const qm::pricing::HestonParams& h) {
  Json j = Json::object({{"type", type},
                         {"model", "heston"},
                         {"spot", spot},
                         {"strike", strike},
                         {"days", days},
                         {"rate", rate},
                         {"dividend", dividend}});
  j["heston"] = Json::object({{"v0", h.v0}, {"kappa", h.kappa}, {"theta", h.theta}, {"sigma", h.sigma}, {"rho", h.rho}});
  return j;
}

double endpoint_price(const Json& req) {
  const Reply r = post("/api/options/price", req);
  REQUIRE(r.status == 200);
  return num(r.body, "price");
}

Json leg(const char* instrument, const char* side, double quantity, double strike = 0.0, double days = 0.0) {
  Json j = Json::object({{"instrument", instrument}, {"side", side}, {"quantity", quantity}});
  if (strike > 0.0) j["strike"] = strike;
  if (days > 0.0) j["days"] = days;
  return j;
}

Json strategy_request(std::vector<Json> legs, double spot = 100.0, double rate = 0.04, double vol = 0.25) {
  Json j = Json::object({{"spot", spot}, {"rate", rate}, {"dividend", 0.0}, {"vol", vol}, {"multiplier", 100}});
  j["legs"] = Json(Json::Array(std::move(legs)));
  return j;
}

double bs(OptionType t, double S, double K, double days, double r, double q, double vol) {
  return qm::pricing::bs_price(t, S, K, days / 365.0, r, q, vol);
}

// Implied vol at the log-moneyness with Black forward delta N(d1) = delta, by bisection.
double smile_vol_at_delta(const qm::vol::SviRaw& s, double T, double delta) {
  const double z = qm::math::inv_norm_cdf(delta);
  double lo = -5.0, hi = 5.0;  // d1(k) - z is decreasing in k
  for (int i = 0; i < 200; ++i) {
    const double k = 0.5 * (lo + hi), sw = std::sqrt(s.w(k));
    ((-k / sw + 0.5 * sw - z) > 0.0 ? lo : hi) = k;
  }
  return std::sqrt(s.w(0.5 * (lo + hi)) / T);
}

}  // namespace

// ---------------------------------------------------------------------------
// Pricer
// ---------------------------------------------------------------------------

TEST_CASE("app/options/price: European Black-Scholes equals the library and satisfies parity") {
  const double S = 100, K = 105, days = 45, r = 0.04, q = 0.015, vol = 0.27, T = days / 365.0;
  const Reply c = post("/api/options/price", price_request("call", S, K, days, r, q, vol));
  const Reply p = post("/api/options/price", price_request("put", S, K, days, r, q, vol));
  REQUIRE(c.status == 200);
  REQUIRE(p.status == 200);
  const auto gc = qm::pricing::bs_greeks(OptionType::Call, S, K, T, r, q, vol);
  CHECK_NEAR(num(c.body, "price"), qm::pricing::bs_price(OptionType::Call, S, K, T, r, q, vol), 1e-12);
  CHECK_NEAR(num(c.body["greeks"], "delta"), gc.delta, 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "gamma"), gc.gamma, 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "vega"), 0.01 * gc.vega, 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "theta"), gc.theta / 365.0, 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "rho"), 0.01 * gc.rho, 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "vanna"), 0.01 * gc.vanna, 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "volga"), 1e-4 * gc.volga, 1e-14);

  // Put-call parity on prices, deltas and probabilities.
  const double C = num(c.body, "price"), P = num(p.body, "price");
  CHECK_NEAR(C - P, S * std::exp(-q * T) - K * std::exp(-r * T), 1e-12);
  CHECK_NEAR(num(c.body["greeks"], "delta") - num(p.body["greeks"], "delta"), std::exp(-q * T), 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "gamma"), num(p.body["greeks"], "gamma"), 1e-14);
  CHECK_NEAR(num(c.body["greeks"], "vega"), num(p.body["greeks"], "vega"), 1e-14);
  CHECK_NEAR(num(c.body, "prob_itm") + num(p.body, "prob_itm"), 1.0, 1e-14);
  const double sd = vol * std::sqrt(T);
  const double d2 = (std::log(S / K) + (r - q) * T) / sd - 0.5 * sd;
  CHECK_NEAR(num(c.body, "prob_itm"), qm::math::norm_cdf(d2), 1e-14);

  CHECK_NEAR(num(c.body, "breakeven"), K + C, 1e-12);
  CHECK_NEAR(num(p.body, "breakeven"), K - P, 1e-12);
  CHECK_EQ(num(c.body, "intrinsic"), 0.0);
  CHECK_NEAR(num(p.body, "intrinsic"), 5.0, 1e-14);
  CHECK_NEAR(num(p.body, "time_value"), P - 5.0, 1e-12);
  CHECK(c.body["early_exercise_premium"].is_null());
  CHECK_EQ(num(c.body, "implied_vol"), vol);
  CHECK(c.body["model"].as_string() == "black_scholes");
  CHECK_EQ(count_nulls(c.body), 1);  // only early_exercise_premium
}

TEST_CASE("app/options/price: Greeks agree with finite differences of the endpoint price") {
  struct Case {
    const char* name;
    Json req;
    double rel;  // tolerance relative to max(|greek|, scale)
  };
  qm::pricing::HestonParams hp{0.05, 2.0, 0.06, 0.5, -0.6};
  Json american = price_request("put", 100, 105, 120, 0.05, 0.01, 0.3);
  american["style"] = "american";
  std::vector<Case> cases = {
      {"bs call", price_request("call", 100, 95, 60, 0.03, 0.01, 0.22), 2e-4},
      {"bs put", price_request("put", 120, 100, 200, 0.05, 0.0, 0.4), 2e-4},
      {"american put", american, 3e-3},
      {"heston call", heston_request("call", 100, 110, 180, 0.03, 0.01, hp), 1e-3},
  };
  for (const auto& tc : cases) {
    const Reply base = post("/api/options/price", tc.req);
    REQUIRE(base.status == 200);
    const Json& g = base.body["greeks"];
    const bool heston = tc.req["model"].is_string();
    auto priced = [&](auto&& edit) {
      Json j = tc.req;
      edit(j);
      return endpoint_price(j);
    };
    auto vol_shift = [&](Json& j, double dv) {
      if (heston) {
        j["heston"]["v0"] = std::pow(std::sqrt(hp.v0) + dv, 2);
        j["heston"]["theta"] = std::pow(std::sqrt(hp.theta) + dv, 2);
      } else {
        j["vol"] = num(tc.req, "vol") + dv;
      }
    };
    const double S = num(tc.req, "spot"), hS = 0.004 * S;
    const double up = priced([&](Json& j) { j["spot"] = S + hS; });
    const double dn = priced([&](Json& j) { j["spot"] = S - hS; });
    const double mid = num(base.body, "price");
    const double hv = heston ? 2e-3 : 0.005;
    const double vu = priced([&](Json& j) { vol_shift(j, hv); });
    const double vd = priced([&](Json& j) { vol_shift(j, -hv); });
    const double days = num(tc.req, "days");
    const double t_up = priced([&](Json& j) { j["days"] = days + 1.0; });
    const double t_dn = priced([&](Json& j) { j["days"] = days - 1.0; });
    const double r = num(tc.req, "rate");
    const double r_up = priced([&](Json& j) { j["rate"] = r + 1e-3; });
    const double r_dn = priced([&](Json& j) { j["rate"] = r - 1e-3; });

    const double fd_delta = (up - dn) / (2 * hS);
    const double fd_gamma = (up - 2 * mid + dn) / (hS * hS);
    const double fd_vega = 0.01 * (vu - vd) / (2 * hv);
    const double fd_theta = (t_dn - t_up) / 2.0;
    const double fd_rho = 0.01 * (r_up - r_dn) / 2e-3;
    CHECK_NEAR(num(g, "delta"), fd_delta, tc.rel * 1.0);
    CHECK_NEAR(num(g, "gamma"), fd_gamma, tc.rel * std::max(std::fabs(fd_gamma), 0.01) * 10);
    CHECK_NEAR(num(g, "vega"), fd_vega, tc.rel * std::max(std::fabs(fd_vega), 0.1));
    CHECK_NEAR(num(g, "theta"), fd_theta, tc.rel * std::max(std::fabs(fd_theta), 0.01) * 5);
    CHECK_NEAR(num(g, "rho"), fd_rho, tc.rel * std::max(std::fabs(fd_rho), 0.1));

    // Second-order vol Greeks from the endpoint's own first-order Greeks.
    Json jup = tc.req, jdn = tc.req;
    vol_shift(jup, hv);
    vol_shift(jdn, -hv);
    const Json gu = post("/api/options/price", jup).body["greeks"];
    const Json gd = post("/api/options/price", jdn).body["greeks"];
    const double fd_vanna = 0.01 * (num(gu, "delta") - num(gd, "delta")) / (2 * hv);
    const double fd_volga = 0.01 * (num(gu, "vega") - num(gd, "vega")) / (2 * hv);
    const double loose = tc.req["style"].is_string() ? 0.1 : 0.01;  // tree Greeks of Greeks are noisier
    CHECK_NEAR(num(g, "vanna"), fd_vanna, loose * std::max(std::fabs(fd_vanna), 0.005));
    CHECK_NEAR(num(g, "volga"), fd_volga, loose * std::max(std::fabs(fd_volga), 0.005));
  }
}

TEST_CASE("app/options/american: tree price, early-exercise premium and the no-dividend call") {
  const double S = 100, K = 110, days = 180, r = 0.05, q = 0.0, vol = 0.3, T = days / 365.0;
  Json put = price_request("put", S, K, days, r, q, vol);
  put["style"] = "american";
  const Reply p = post("/api/options/price", put);
  REQUIRE(p.status == 200);
  const double amer = qm::pricing::binomial_price(OptionType::Put, S, K, T, r, q, vol, 1001, true,
                                                  qm::pricing::Lattice::LeisenReimer);
  const double euro_tree = qm::pricing::binomial_price(OptionType::Put, S, K, T, r, q, vol, 1001, false,
                                                       qm::pricing::Lattice::LeisenReimer);
  CHECK_EQ(num(p.body, "price"), amer);
  CHECK_NEAR(num(p.body, "early_exercise_premium"), amer - euro_tree, 1e-14);
  CHECK(num(p.body, "early_exercise_premium") > 0.1);
  CHECK(num(p.body, "price") >= bs(OptionType::Put, S, K, days, r, q, vol));
  CHECK(num(p.body, "price") >= K - S);
  CHECK_EQ(count_nulls(p.body), 0);

  // Without dividends an American call is never exercised early.
  Json call = price_request("call", S, 95, days, r, 0.0, vol);
  call["style"] = "american";
  const Reply c = post("/api/options/price", call);
  REQUIRE(c.status == 200);
  CHECK_EQ(num(c.body, "early_exercise_premium"), 0.0);
  CHECK_NEAR(num(c.body, "price"), bs(OptionType::Call, S, 95, days, r, 0.0, vol), 2e-5);
  CHECK_NEAR(num(c.body["greeks"], "delta"),
             qm::pricing::bs_greeks(OptionType::Call, S, 95, T, r, 0.0, vol).delta, 2e-4);
  // A high dividend yield makes early exercise of a deep in-the-money call worth something.
  call["dividend"] = 0.08;
  call["strike"] = 70.0;
  const Reply cd = post("/api/options/price", call);
  CHECK(num(cd.body, "early_exercise_premium") > 0.05);
  CHECK(num(cd.body, "price") >= num(cd.body, "intrinsic"));
}

TEST_CASE("app/options/heston: COS price, Gil-Pelaez probability and the Black-Scholes limit") {
  const qm::pricing::HestonParams hp{0.04, 1.5, 0.05, 0.7, -0.7};
  const double S = 100, r = 0.03, q = 0.01;
  for (double days : {7.0, 90.0, 730.0}) {
    for (double K : {80.0, 100.0, 125.0}) {
      const double T = days / 365.0;
      const Reply c = post("/api/options/price", heston_request("call", S, K, days, r, q, hp));
      REQUIRE(c.status == 200);
      const double price = qm::pricing::heston_price_cos(OptionType::Call, S, K, T, r, q, hp);
      CHECK_EQ(num(c.body, "price"), price);
      // P2 = -e^{rT} dC/dK, from COS prices (the O(h^2) error needs a small step).
      const double h = 1e-5 * K;
      const double dCdK = (qm::pricing::heston_price_cos(OptionType::Call, S, K + h, T, r, q, hp) -
                           qm::pricing::heston_price_cos(OptionType::Call, S, K - h, T, r, q, hp)) / (2 * h);
      CHECK_NEAR(num(c.body, "prob_itm"), -std::exp(r * T) * dCdK, 1e-7);
      // implied_vol reprices the Heston premium under Black-Scholes.
      if (price > 1e-6)
        CHECK_NEAR(bs(OptionType::Call, S, K, days, r, q, num(c.body, "implied_vol")), price, 1e-9);
    }
  }
  // Put probability is the complement.
  const Reply p = post("/api/options/price", heston_request("put", S, 100, 90, r, q, hp));
  const Reply c = post("/api/options/price", heston_request("call", S, 100, 90, r, q, hp));
  CHECK_NEAR(num(p.body, "prob_itm") + num(c.body, "prob_itm"), 1.0, 1e-12);
  CHECK(p.body["model"].as_string() == "heston");

  // With a tiny vol of vol and v0 = theta the model is Black-Scholes at sqrt(v0).
  const qm::pricing::HestonParams flat{0.0625, 2.0, 0.0625, 1e-3, 0.0};
  for (double K : {85.0, 100.0, 115.0}) {
    const double days = 120, T = days / 365.0;
    const Reply t = post("/api/options/price", heston_request("call", S, K, days, r, q, flat));
    REQUIRE(t.status == 200);
    const auto g = qm::pricing::bs_greeks(OptionType::Call, S, K, T, r, q, 0.25);
    CHECK_NEAR(num(t.body, "price"), g.price, 1e-5);
    CHECK_NEAR(num(t.body, "implied_vol"), 0.25, 1e-5);
    CHECK_NEAR(num(t.body["greeks"], "delta"), g.delta, 1e-5);
    CHECK_NEAR(num(t.body["greeks"], "gamma"), g.gamma, 1e-5);
    CHECK_NEAR(num(t.body["greeks"], "vega"), 0.01 * g.vega, 1e-4);
    const double sd = 0.25 * std::sqrt(T);
    CHECK_NEAR(num(t.body, "prob_itm"), qm::math::norm_cdf((std::log(S / K) + (r - q) * T) / sd - 0.5 * sd), 1e-6);
  }
}

// ---------------------------------------------------------------------------
// Implied volatility
// ---------------------------------------------------------------------------

TEST_CASE("app/options/implied_vol: European and American round trips") {
  for (const char* type : {"call", "put"})
    for (double K : {70.0, 100.0, 140.0})
      for (double vol : {0.08, 0.35, 1.2}) {
        const OptionType t = std::string(type) == "call" ? OptionType::Call : OptionType::Put;
        const double price = bs(t, 100, K, 60, 0.03, 0.01, vol);
        // Skip quotes whose time value is lost to rounding: they carry no vol information.
        const auto bounds = qm::app::european_premium_bounds(t, 100, K, 60 / 365.0, 0.03, 0.01);
        if (price - bounds.lower < 1e-6) continue;
        Json req = Json::object({{"type", type}, {"price", price}, {"spot", 100}, {"strike", K},
                                 {"days", 60}, {"rate", 0.03}, {"dividend", 0.01}});
        const Reply r = post("/api/options/implied_vol", req);
        REQUIRE(r.status == 200);
        CHECK_NEAR(num(r.body, "implied_vol"), vol, 1e-8);
      }
  // American: the tree price from /price inverts back to its vol.
  for (double K : {90.0, 100.0, 120.0}) {
    Json pr = price_request("put", 100, K, 120, 0.05, 0.0, 0.32);
    pr["style"] = "american";
    const double price = endpoint_price(pr);
    Json req = Json::object({{"type", "put"}, {"style", "american"}, {"price", price}, {"spot", 100},
                             {"strike", K}, {"days", 120}, {"rate", 0.05}});
    const Reply r = post("/api/options/implied_vol", req);
    REQUIRE(r.status == 200);
    CHECK_NEAR(num(r.body, "implied_vol"), 0.32, 1e-7);
    // The European inversion of an American price overstates the vol.
    req["style"] = "european";
    CHECK(num(post("/api/options/implied_vol", req).body, "implied_vol") > 0.32);
  }
}

TEST_CASE("app/options/implied_vol: prices outside the no-arbitrage bounds are 422") {
  auto iv = [](const char* type, double price, double spot, double strike) {
    return post("/api/options/implied_vol", Json::object({{"type", type}, {"price", price}, {"spot", spot},
                                                          {"strike", strike}, {"days", 90}, {"rate", 0.04}}));
  };
  const Reply below = iv("call", 0.5, 110, 100);  // intrinsic is about 11
  CHECK_EQ(below.status, 422);
  CHECK(below.body["error"]["code"].as_string() == "unprocessable");
  CHECK(below.body["error"]["message"].as_string().find("no-arbitrage") != std::string::npos);
  CHECK_EQ(iv("call", 101.0, 100, 100).status, 422);  // above the spot
  CHECK_EQ(iv("put", 99.5, 100, 100).status, 422);    // above the discounted strike
  CHECK_EQ(iv("put", 0.0, 100, 100).status, 422);
  CHECK_EQ(iv("put", -1.0, 100, 100).status, 422);
  CHECK_EQ(iv("put", 3.0, 100, 100).status, 200);
  // Direct service call names the bounds.
  qm::app::ImpliedVolRequest r;
  r.type = OptionType::Call;
  r.price = 120.0;
  CHECK_THROWS(qm::app::implied_vol_from_price(r));
}

// ---------------------------------------------------------------------------
// Strategy builder
// ---------------------------------------------------------------------------

TEST_CASE("app/options/strategy: long call breakeven, bounded loss and probability of profit") {
  const double S = 100, K = 105, days = 30, r = 0.04, vol = 0.25;
  const Reply res = post("/api/options/strategy", strategy_request({leg("call", "long", 1, K, days)}));
  REQUIRE(res.status == 200);
  const Json& b = res.body;
  const double c = bs(OptionType::Call, S, K, days, r, 0.0, vol);
  CHECK_NEAR(num(b["legs"].at(0), "price"), c, 1e-12);
  CHECK_NEAR(num(b["legs"].at(0), "cost"), 100 * c, 1e-10);
  CHECK_NEAR(num(b, "net_premium"), -100 * c, 1e-10);
  REQUIRE(b["breakevens"].size() == 1u);
  CHECK_NEAR(b["breakevens"].at(0).as_number(), K + c, 1e-8);
  CHECK_NEAR(num(b, "max_loss"), -100 * c, 1e-9);
  CHECK(b["profit_unbounded"].as_bool());
  CHECK(!b["loss_unbounded"].as_bool());
  CHECK_EQ(num(b, "horizon_days"), days);
  CHECK_EQ(b["grid"]["prices"].size(), 241u);
  CHECK(b["grid"]["expiry_pnl"] == b["grid"]["horizon_pnl"]);
  CHECK_NEAR(num(b["greeks"], "delta"), 100 * qm::pricing::bs_greeks(OptionType::Call, S, K, days / 365, r, 0, vol).delta,
             1e-10);
  CHECK_EQ(count_nulls(b), 0);

  // Probability of profit: Q(S_H > K + c) = N(d2) at the breakeven strike.
  const double T = days / 365.0, sd = vol * std::sqrt(T), be = K + c;
  const double exact = qm::math::norm_cdf((std::log(S / be) + r * T) / sd - 0.5 * sd);
  CHECK_NEAR(num(b, "prob_profit"), exact, 4.0 * std::sqrt(exact * (1 - exact) / 200000.0));
  // Expected P&L of a fairly priced option under Q is the interest carry c (e^{rT} - 1).
  qm::app::StrategySpec spec;
  spec.spot = S, spec.rate = r, spec.vol = vol;
  spec.legs.push_back({qm::app::LegInstrument::Call, 1, 1.0, K, days, std::nullopt, std::nullopt});
  const auto direct = qm::app::analyze_strategy(spec);
  CHECK_NEAR(direct.prob_profit, num(b, "prob_profit"), 1e-15);
  CHECK_NEAR(direct.expected_pnl, 100 * c * (std::exp(r * T) - 1.0), 4.0 * direct.expected_pnl_se);
  CHECK(direct.prob_profit_se > 0.0 && direct.prob_profit_se < 0.0015);
}

TEST_CASE("app/options/strategy: bull call spread has the analytic bounded extremes") {
  const Reply res = post("/api/options/strategy",
                         strategy_request({leg("call", "long", 2, 95, 45), leg("call", "short", 2, 105, 45)}));
  REQUIRE(res.status == 200);
  const Json& b = res.body;
  const double debit = bs(OptionType::Call, 100, 95, 45, 0.04, 0, 0.25) - bs(OptionType::Call, 100, 105, 45, 0.04, 0, 0.25);
  CHECK_NEAR(num(b, "net_premium"), -200 * debit, 1e-9);
  CHECK_NEAR(num(b, "max_profit"), 200 * (10 - debit), 1e-8);
  CHECK_NEAR(num(b, "max_loss"), -200 * debit, 1e-8);
  CHECK(!b["profit_unbounded"].as_bool());
  CHECK(!b["loss_unbounded"].as_bool());
  REQUIRE(b["breakevens"].size() == 1u);
  CHECK_NEAR(b["breakevens"].at(0).as_number(), 95 + debit, 1e-8);
  CHECK_NEAR(num(b["greeks"], "delta"), num(b["legs"].at(0)["greeks"], "delta") + num(b["legs"].at(1)["greeks"], "delta"),
             1e-12);
}

TEST_CASE("app/options/strategy: iron condor has two breakevens at the short strikes -+ credit") {
  const Reply res = post("/api/options/strategy",
                         strategy_request({leg("put", "long", 1, 90, 30), leg("put", "short", 1, 95, 30),
                                           leg("call", "short", 1, 105, 30), leg("call", "long", 1, 110, 30)}));
  REQUIRE(res.status == 200);
  const Json& b = res.body;
  auto px = [](OptionType t, double K) { return bs(t, 100, K, 30, 0.04, 0, 0.25); };
  const double credit = px(OptionType::Put, 95) - px(OptionType::Put, 90) + px(OptionType::Call, 105) -
                        px(OptionType::Call, 110);
  CHECK_NEAR(num(b, "net_premium"), 100 * credit, 1e-9);
  REQUIRE(b["breakevens"].size() == 2u);
  CHECK_NEAR(b["breakevens"].at(0).as_number(), 95 - credit, 1e-8);
  CHECK_NEAR(b["breakevens"].at(1).as_number(), 105 + credit, 1e-8);
  CHECK_NEAR(num(b, "max_profit"), 100 * credit, 1e-8);
  CHECK_NEAR(num(b, "max_loss"), -100 * (5 - credit), 1e-8);
  CHECK(!b["profit_unbounded"].as_bool());
  CHECK(!b["loss_unbounded"].as_bool());
  // Probability of finishing between the breakevens, under the lognormal.
  const double T = 30 / 365.0, sd = 0.25 * std::sqrt(T);
  auto above = [&](double x) { return qm::math::norm_cdf((std::log(100 / x) + 0.04 * T) / sd - 0.5 * sd); };
  const double exact = above(95 - credit) - above(105 + credit);
  CHECK_NEAR(num(b, "prob_profit"), exact, 0.004);
}

TEST_CASE("app/options/strategy: covered call, protective put and naked short call flags") {
  const double c = bs(OptionType::Call, 100, 105, 30, 0.04, 0, 0.25);
  const Reply cc = post("/api/options/strategy", strategy_request({leg("stock", "long", 1), leg("call", "short", 1, 105, 30)}));
  REQUIRE(cc.status == 200);
  CHECK(!cc.body["profit_unbounded"].as_bool());
  CHECK(!cc.body["loss_unbounded"].as_bool());
  CHECK_NEAR(num(cc.body, "max_profit"), 100 * (5 + c), 1e-8);
  CHECK_NEAR(num(cc.body, "max_loss"), 100 * (c - 100), 1e-8);  // the stock goes to zero
  CHECK_NEAR(num(cc.body, "net_premium"), -100 * (100 - c), 1e-9);
  REQUIRE(cc.body["breakevens"].size() == 1u);
  CHECK_NEAR(cc.body["breakevens"].at(0).as_number(), 100 - c, 1e-8);
  CHECK_NEAR(num(cc.body["legs"].at(0), "price"), 100.0, 0.0);
  CHECK_NEAR(num(cc.body["legs"].at(0)["greeks"], "delta"), 100.0, 0.0);

  const double p = bs(OptionType::Put, 100, 95, 30, 0.04, 0, 0.25);
  const Reply pp = post("/api/options/strategy", strategy_request({leg("stock", "long", 1), leg("put", "long", 1, 95, 30)}));
  CHECK(pp.body["profit_unbounded"].as_bool());
  CHECK(!pp.body["loss_unbounded"].as_bool());
  CHECK_NEAR(num(pp.body, "max_loss"), -100 * (5 + p), 1e-8);

  const Reply sc = post("/api/options/strategy", strategy_request({leg("call", "short", 3, 110, 30)}));
  CHECK(!sc.body["profit_unbounded"].as_bool());
  CHECK(sc.body["loss_unbounded"].as_bool());
  CHECK_NEAR(num(sc.body, "max_profit"), 300 * bs(OptionType::Call, 100, 110, 30, 0.04, 0, 0.25), 1e-8);

  // A straddle: two breakevens, unbounded profit, loss limited to the debit.
  const Reply st = post("/api/options/strategy", strategy_request({leg("call", "long", 1, 100, 30), leg("put", "long", 1, 100, 30)}));
  const double debit = bs(OptionType::Call, 100, 100, 30, 0.04, 0, 0.25) + bs(OptionType::Put, 100, 100, 30, 0.04, 0, 0.25);
  REQUIRE(st.body["breakevens"].size() == 2u);
  CHECK_NEAR(st.body["breakevens"].at(0).as_number(), 100 - debit, 1e-8);
  CHECK_NEAR(st.body["breakevens"].at(1).as_number(), 100 + debit, 1e-8);
  CHECK_NEAR(num(st.body, "max_loss"), -100 * debit, 1e-8);
  CHECK(st.body["profit_unbounded"].as_bool());
}

TEST_CASE("app/options/strategy: breakevens are found beyond the display grid") {
  // Market premium far above model value: breakeven at 112, outside [95, 105].
  Json j = strategy_request({leg("call", "long", 1, 100, 30)});
  j["legs"].at(0)["premium"] = 12.0;
  j["price_range"] = Json(std::vector<double>{95.0, 105.0});
  Reply r = post("/api/options/strategy", j);
  REQUIRE(r.status == 200);
  CHECK_EQ(r.body["grid"]["prices"].at(0).as_number(), 95.0);
  CHECK_EQ(r.body["grid"]["prices"].at(240).as_number(), 105.0);
  REQUIRE(r.body["breakevens"].size() == 1u);
  CHECK_NEAR(r.body["breakevens"].at(0).as_number(), 112.0, 1e-8);
  // Model value now differs from the premium paid: today's P&L at spot shows it.
  const double c = bs(OptionType::Call, 100, 100, 30, 0.04, 0, 0.25);
  CHECK_NEAR(r.body["grid"]["today_pnl"].at(120).as_number(), 100 * (c - 12.0), 1e-9);

  // Breakeven beyond the 20 x spot search window: followed outwards.
  j["legs"].at(0)["premium"] = 2500.0;
  r = post("/api/options/strategy", j);
  REQUIRE(r.body["breakevens"].size() == 1u);
  CHECK_NEAR(r.body["breakevens"].at(0).as_number(), 2600.0, 1e-6);

  // Short put: breakeven below the window.
  Json sp = strategy_request({leg("put", "short", 1, 100, 30)});
  sp["legs"].at(0)["premium"] = 1.5;
  sp["price_range"] = Json(std::vector<double>{100.0, 130.0});
  r = post("/api/options/strategy", sp);
  REQUIRE(r.body["breakevens"].size() == 1u);
  CHECK_NEAR(r.body["breakevens"].at(0).as_number(), 98.5, 1e-8);
  CHECK_NEAR(num(r.body, "max_loss"), -100 * (100 - 1.5), 1e-8);
  CHECK(!r.body["loss_unbounded"].as_bool());
}

TEST_CASE("app/options/strategy: a horizon before expiry revalues live legs with Black-Scholes") {
  // Calendar: short 30-day call, long 60-day call, viewed after 10 days.
  Json j = strategy_request({leg("call", "short", 1, 100, 30), leg("call", "long", 1, 100, 60)});
  j["eval_days"] = 10;
  j["price_range"] = Json(std::vector<double>{50.0, 150.0});
  const Reply r = post("/api/options/strategy", j);
  REQUIRE(r.status == 200);
  const Json& g = r.body["grid"];
  CHECK_EQ(num(r.body, "horizon_days"), 10.0);
  CHECK_EQ(num(r.body, "expiry_days"), 30.0);
  const double p_short = bs(OptionType::Call, 100, 100, 30, 0.04, 0, 0.25);
  const double p_long = bs(OptionType::Call, 100, 100, 60, 0.04, 0, 0.25);
  for (std::size_t i : {0u, 60u, 120u, 200u, 240u}) {
    const double S = g["prices"].at(i).as_number();
    const double horizon = 100 * ((bs(OptionType::Call, S, 100, 50, 0.04, 0, 0.25) - p_long) -
                                  (bs(OptionType::Call, S, 100, 20, 0.04, 0, 0.25) - p_short));
    const double expiry = 100 * ((bs(OptionType::Call, S, 100, 30, 0.04, 0, 0.25) - p_long) -
                                 (std::max(S - 100, 0.0) - p_short));
    CHECK_NEAR(g["horizon_pnl"].at(i).as_number(), horizon, 1e-8);
    CHECK_NEAR(g["expiry_pnl"].at(i).as_number(), expiry, 1e-8);
  }
  CHECK_NEAR(g["prices"].at(120).as_number(), 100.0, 1e-12);
  CHECK_NEAR(g["today_pnl"].at(120).as_number(), 0.0, 1e-9);  // model premiums: no edge today
  CHECK(!r.body["profit_unbounded"].as_bool());
  CHECK(!r.body["loss_unbounded"].as_bool());
  CHECK_EQ(r.body["breakevens"].size(), 2u);
  CHECK(num(r.body, "max_profit") > 0.0);
  CHECK(num(r.body, "max_loss") >= -100 * (p_long - p_short) - 1e-9);  // loss limited to the debit

  // A horizon after the first expiry is rejected.
  j["eval_days"] = 31;
  CHECK_EQ(post("/api/options/strategy", j).status, 422);
}

TEST_CASE("app/options/strategy: Student-t model fattens the tails and is reproducible") {
  // Deep out-of-the-money call: profit needs a move of about 3 standard deviations.
  Json j = strategy_request({leg("call", "long", 1, 125, 30)});
  const Reply ln = post("/api/options/strategy", j);
  j["prob_model"] = "student_t";
  j["dof"] = 3.5;
  const Reply t1 = post("/api/options/strategy", j);
  const Reply t2 = post("/api/options/strategy", j);
  REQUIRE(ln.status == 200);
  REQUIRE(t1.status == 200);
  CHECK(num(t1.body, "prob_profit") > num(ln.body, "prob_profit"));
  CHECK_EQ(num(t1.body, "prob_profit"), num(t2.body, "prob_profit"));
  CHECK_EQ(num(t1.body, "expected_pnl"), num(t2.body, "expected_pnl"));
  CHECK(std::isfinite(num(t1.body, "expected_pnl")));
  // The payoff grid does not depend on the probability model.
  CHECK(t1.body["grid"] == ln.body["grid"]);
}

// ---------------------------------------------------------------------------
// Smile fitter
// ---------------------------------------------------------------------------

namespace {
// Quotes on a known SVI slice; every other one as a premium of the OTM option.
Json smile_request(const qm::vol::SviRaw& truth, double days, double kmin, double kmax, int n, bool mix_prices) {
  const double S = 100, r = 0.03, q = 0.01, T = days / 365.0, F = S * std::exp((r - q) * T);
  Json quotes = Json::array();
  for (int i = 0; i < n; ++i) {
    const double k = kmin + (kmax - kmin) * i / (n - 1);
    const double K = F * std::exp(k), iv = std::sqrt(truth.w(k) / T);
    if (mix_prices && i % 2 == 1) {
      const OptionType t = K >= F ? OptionType::Call : OptionType::Put;
      quotes.push_back(Json::object({{"strike", K},
                                     {"price", qm::pricing::bs_price(t, S, K, T, r, q, iv)},
                                     {"type", t == OptionType::Call ? "call" : "put"}}));
    } else {
      quotes.push_back(Json::object({{"strike", K}, {"iv", iv}}));
    }
  }
  Json j = Json::object({{"spot", S}, {"days", days}, {"rate", r}, {"dividend", q}});
  j["quotes"] = std::move(quotes);
  return j;
}
}  // namespace

TEST_CASE("app/options/smile: quotes from a known SVI slice are recovered") {
  const qm::vol::SviRaw truth{0.01, 0.08, -0.4, 0.02, 0.15};  // total variance at T = 0.25
  const double days = 91.25, T = 0.25;
  const Reply r = post("/api/options/smile", smile_request(truth, days, -0.4, 0.3, 15, true));
  REQUIRE(r.status == 200);
  const Json& b = r.body;
  CHECK_NEAR(num(b["svi"], "a"), truth.a, 1e-5);
  CHECK_NEAR(num(b["svi"], "b"), truth.b, 1e-5);
  CHECK_NEAR(num(b["svi"], "rho"), truth.rho, 1e-4);
  CHECK_NEAR(num(b["svi"], "m"), truth.m, 1e-4);
  CHECK_NEAR(num(b["svi"], "sigma"), truth.sigma, 1e-4);
  CHECK(num(b, "rmse_vol") < 1e-6);
  CHECK_NEAR(num(b, "forward"), 100 * std::exp(0.02 * T), 1e-12);
  REQUIRE(b["points"].size() == 15u);
  for (const auto& p : b["points"].as_array()) CHECK_NEAR(num(p, "iv"), num(p, "fitted_iv"), 1e-6);
  CHECK_EQ(b["curve"].size(), 101u);
  CHECK_EQ(b["density"].size(), 101u);
  // Curve spans the quoted log-strike range widened by 20% on each side.
  const double F = num(b, "forward");
  CHECK_NEAR(std::log(b["curve"].at(0)["strike"].as_number() / F), -0.4 - 0.14, 1e-12);
  CHECK_NEAR(std::log(b["curve"].at(100)["strike"].as_number() / F), 0.3 + 0.14, 1e-12);
  CHECK(b["butterfly"]["arbitrage_free"].as_bool());
  CHECK(num(b["butterfly"], "min_g") > 0.0);
  CHECK_NEAR(num(b, "atm_vol"), std::sqrt(truth.w(0.0) / T), 1e-6);
  const double skew = smile_vol_at_delta(truth, T, 0.75) - smile_vol_at_delta(truth, T, 0.25);
  CHECK_NEAR(num(b, "skew_25d"), skew, 1e-5);
  CHECK(num(b, "skew_25d") > 0.0);  // equity-style skew: puts richer than calls
  CHECK_EQ(count_nulls(b), 0);
}

TEST_CASE("app/options/smile: SVI density integrates to one with the forward as its mean") {
  const qm::vol::SviRaw truth{0.01, 0.08, -0.4, 0.02, 0.15};
  const Reply r = post("/api/options/smile", smile_request(truth, 91.25, -0.4, 0.3, 15, false));
  REQUIRE(r.status == 200);
  const qm::vol::SviRaw fit{num(r.body["svi"], "a"), num(r.body["svi"], "b"), num(r.body["svi"], "rho"),
                            num(r.body["svi"], "m"), num(r.body["svi"], "sigma")};
  const double F = num(r.body, "forward");
  // Trapezoid in K over a range holding all but a negligible tail.
  double mass = 0.0, mean = 0.0;
  const int n = 40000;
  const double lo = F * std::exp(-3.0), hi = F * std::exp(3.0), h = (hi - lo) / n;
  for (int i = 0; i <= n; ++i) {
    const double K = lo + h * i, wt = (i == 0 || i == n) ? 0.5 : 1.0;
    const double p = qm::app::svi_density(fit, F, K);
    CHECK(p >= 0.0);
    mass += wt * h * p;
    mean += wt * h * K * p;
  }
  CHECK_NEAR(mass, 1.0, 0.02);
  CHECK_NEAR(mass, 1.0, 1e-4);
  CHECK_REL(mean, F, 1e-3);

  // The closed form equals the Breeden-Litzenberger second difference of call prices.
  const double T = 0.25, df = std::exp(-0.03 * T);
  auto call = [&](double K) {
    const double iv = std::sqrt(fit.w(std::log(K / F)) / T);
    return qm::pricing::black_price(OptionType::Call, F, K, T, iv, df);
  };
  for (double K : {80.0, 95.0, 101.0, 110.0, 125.0}) {
    const double dk = 0.05;
    const double bl = (call(K + dk) - 2 * call(K) + call(K - dk)) / (dk * dk) / df;
    CHECK_REL(qm::app::svi_density(fit, F, K), bl, 1e-4);
  }
  // The reported density covers most of the mass within the plotted range.
  const Json& d = r.body["density"];
  double shown = 0.0;
  for (std::size_t i = 0; i + 1 < d.size(); ++i)
    shown += 0.5 * (d.at(i + 1)["strike"].as_number() - d.at(i)["strike"].as_number()) *
             (d.at(i + 1)["pdf"].as_number() + d.at(i)["pdf"].as_number());
  CHECK(shown > 0.95 && shown < 1.0);
}

TEST_CASE("app/options/smile: butterfly arbitrage is flagged") {
  // Gatheral & Jacquier (2014), example 3.1: g < 0 for k in about (0.6, 1.3).
  const qm::vol::SviRaw bad{-0.0410, 0.1331, 0.3060, 0.3586, 0.4153};
  const Reply r = post("/api/options/smile", smile_request(bad, 365.0, -1.0, 1.2, 23, false));
  REQUIRE(r.status == 200);
  const Json& bf = r.body["butterfly"];
  CHECK(!bf["arbitrage_free"].as_bool());
  CHECK(num(bf, "min_g") < 0.0);
  const double F = num(r.body, "forward");
  CHECK(num(bf, "at_strike") > F * std::exp(0.5));
  CHECK(num(bf, "at_strike") < F * std::exp(1.3));
  // The density is negative exactly where the arbitrage is.
  bool negative = false;
  for (const auto& p : r.body["density"].as_array()) negative |= p["pdf"].as_number() < 0.0;
  CHECK(negative);
}

TEST_CASE("app/options/smile: invalid quotes") {
  const qm::vol::SviRaw truth{0.01, 0.08, -0.4, 0.02, 0.15};
  Json j = smile_request(truth, 91.25, -0.4, 0.3, 4, false);
  CHECK_EQ(post("/api/options/smile", j).status, 422);  // fewer than 5
  j = smile_request(truth, 91.25, -0.4, 0.3, 8, false);
  j["quotes"].at(2)["price"] = 1.0;  // both iv and price
  CHECK_EQ(post("/api/options/smile", j).status, 422);
  j = smile_request(truth, 91.25, -0.4, 0.3, 8, false);
  j["quotes"].at(3) = Json::object({{"strike", 60.0}, {"price", 1.0}, {"type", "call"}});  // below intrinsic
  const Reply bad = post("/api/options/smile", j);
  CHECK_EQ(bad.status, 422);
  CHECK(bad.body["error"]["message"].as_string().find("quotes[3].price") != std::string::npos);
  j["quotes"].at(3) = Json::object({{"strike", 60.0}, {"price", 41.0}});  // price without type
  CHECK_EQ(post("/api/options/smile", j).status, 400);
  j["quotes"] = "90:0.2";
  CHECK_EQ(post("/api/options/smile", j).status, 400);
}

// ---------------------------------------------------------------------------
// Validation and robustness
// ---------------------------------------------------------------------------

TEST_CASE("app/options/validation: type errors are 400 and semantic errors 422") {
  const Json good = price_request("call", 100, 100, 30, 0.02, 0.0, 0.2);
  auto with = [&](const char* key, Json v) {
    Json j = good;
    j[key] = std::move(v);
    return post("/api/options/price", j);
  };
  CHECK_EQ(post("/api/options/price", good).status, 200);
  const Reply wrong = with("spot", "100");
  CHECK_EQ(wrong.status, 400);
  CHECK(wrong.body["error"]["code"].as_string() == "bad_request");
  CHECK(wrong.body["error"]["message"].as_string().find("spot") != std::string::npos);
  Json no_strike = good;
  no_strike.erase("strike");
  CHECK_EQ(post("/api/options/price", no_strike).status, 400);
  CHECK_EQ(send("POST", "/api/options/price", "{\"type\":").status, 400);
  CHECK_EQ(send("POST", "/api/options/price", "[1,2]").status, 400);
  CHECK_EQ(send("GET", "/api/options/price", "").status, 405);

  const Reply neg = with("spot", -5.0);
  CHECK_EQ(neg.status, 422);
  CHECK(neg.body["error"]["message"].as_string().find("spot") != std::string::npos);
  CHECK_EQ(with("strike", 0.0).status, 422);
  CHECK_EQ(with("days", 0.0).status, 422);
  CHECK_EQ(with("vol", 0.0).status, 422);
  CHECK_EQ(with("vol", 50.0).status, 422);
  CHECK_EQ(with("type", "straddle").status, 422);
  CHECK_EQ(with("style", "bermudan").status, 422);
  CHECK_EQ(with("model", "sabr").status, 422);

  const qm::pricing::HestonParams hp{0.04, 1.5, 0.04, 0.5, -0.7};
  Json h = heston_request("call", 100, 100, 30, 0.02, 0.0, hp);
  CHECK_EQ(post("/api/options/price", h).status, 200);
  h["style"] = "american";
  CHECK_EQ(post("/api/options/price", h).status, 422);
  h = heston_request("call", 100, 100, 30, 0.02, 0.0, hp);
  h["heston"]["rho"] = 1.0;
  CHECK_EQ(post("/api/options/price", h).status, 422);
  h["heston"]["rho"] = -0.5;
  h["heston"]["sigma"] = 0.0;
  CHECK_EQ(post("/api/options/price", h).status, 422);
  h["heston"]["sigma"] = 0.5;
  h["heston"]["v0"] = "high";
  const Reply hv = post("/api/options/price", h);
  CHECK_EQ(hv.status, 400);
  CHECK(hv.body["error"]["message"].as_string().find("heston.v0") != std::string::npos);
  h.erase("heston");
  CHECK_EQ(post("/api/options/price", h).status, 400);

  // Strategy.
  Json s = strategy_request({leg("call", "long", 1, 100, 30)});
  CHECK_EQ(post("/api/options/strategy", s).status, 200);
  Json t = s;
  t["legs"] = "call";
  CHECK_EQ(post("/api/options/strategy", t).status, 400);
  t["legs"] = Json(std::vector<double>{1.0});
  CHECK_EQ(post("/api/options/strategy", t).status, 400);
  t["legs"] = Json::array();
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t = s;
  t["legs"].at(0)["instrument"] = "future";
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t = s;
  t["legs"].at(0)["side"] = "flat";
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t = s;
  t["legs"].at(0)["quantity"] = -1.0;
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t = s;
  t["legs"].at(0).erase("strike");
  CHECK_EQ(post("/api/options/strategy", t).status, 400);
  t = s;
  t["prob_model"] = "student_t";
  t["dof"] = 2.0;
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t = s;
  t["price_range"] = Json(std::vector<double>{120.0, 80.0});
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t["price_range"] = Json(std::vector<double>{80.0});
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
  t["price_range"] = "80-120";
  CHECK_EQ(post("/api/options/strategy", t).status, 400);
  t = s;
  t["legs"].at(0)["premium"] = -2.0;
  CHECK_EQ(post("/api/options/strategy", t).status, 422);
}

TEST_CASE("app/options/robustness: extreme but valid inputs stay finite and fast") {
  std::vector<std::pair<std::string, Json>> requests;
  Json a = price_request("put", 100, 300, 3650, 0.08, 0.0, 1.5);
  a["style"] = "american";
  requests.emplace_back("/api/options/price", a);
  requests.emplace_back("/api/options/price", price_request("call", 100, 160, 0.5, 0.0, 0.0, 0.05));
  requests.emplace_back("/api/options/price",
                        heston_request("call", 100, 140, 2, 0.05, 0.0, {0.01, 5.0, 0.09, 2.0, -0.95}));
  requests.emplace_back("/api/options/price",
                        heston_request("put", 100, 60, 3650, 0.05, 0.02, {0.09, 0.3, 0.02, 0.3, 0.5}));
  Json many = strategy_request({leg("call", "long", 1, 90, 20), leg("call", "short", 2, 100, 40),
                                leg("call", "long", 1, 110, 60), leg("put", "long", 1, 95, 90),
                                leg("put", "short", 1, 85, 120), leg("stock", "short", 1),
                                leg("call", "long", 3, 120, 200), leg("put", "long", 2, 70, 365)});
  many["eval_days"] = 15;
  many["prob_model"] = "student_t";
  many["dof"] = 2.5;
  requests.emplace_back("/api/options/strategy", many);
  for (const auto& [path, body] : requests) {
    const auto t0 = std::chrono::steady_clock::now();
    const Reply r = post(path, body);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK_EQ(r.status, 200);
    CHECK(count_nulls(r.body) <= 1);  // early_exercise_premium for European style
    CHECK(ms < 500.0);
  }
}

TEST_CASE("app/options/contract: responses carry every field documented in DESK_API.md") {
  auto has = [](const Json& j, std::initializer_list<const char*> keys) {
    for (const char* k : keys) CHECK(j.contains(k));
  };
  Json am = price_request("put", 100, 100, 30, 0.02, 0.0, 0.2);
  am["style"] = "american";
  const Json p = post("/api/options/price", am).body;
  has(p, {"price", "intrinsic", "time_value", "early_exercise_premium", "greeks", "prob_itm", "breakeven",
          "implied_vol", "model"});
  has(p["greeks"], {"delta", "gamma", "vega", "theta", "rho", "vanna", "volga"});

  const Json iv = post("/api/options/implied_vol", Json::object({{"type", "call"}, {"price", 3.0}, {"spot", 100},
                                                                 {"strike", 100}, {"days", 30}}))
                      .body;
  has(iv, {"implied_vol"});

  const Json s = post("/api/options/strategy", strategy_request({leg("call", "long", 1, 100, 30)})).body;
  has(s, {"net_premium", "legs", "grid", "horizon_days", "breakevens", "max_profit", "max_loss", "profit_unbounded",
          "loss_unbounded", "greeks", "prob_profit", "expected_pnl"});
  has(s["legs"].at(0), {"index", "price", "cost", "greeks"});
  has(s["grid"], {"prices", "expiry_pnl", "horizon_pnl", "today_pnl"});
  has(s["greeks"], {"delta", "gamma", "vega", "theta"});

  const qm::vol::SviRaw truth{0.01, 0.08, -0.4, 0.02, 0.15};
  const Json m = post("/api/options/smile", smile_request(truth, 91.25, -0.4, 0.3, 9, false)).body;
  has(m, {"forward", "svi", "rmse_vol", "points", "curve", "density", "butterfly", "atm_vol", "skew_25d"});
  has(m["svi"], {"a", "b", "rho", "m", "sigma"});
  has(m["points"].at(0), {"strike", "iv", "fitted_iv"});
  has(m["curve"].at(0), {"strike", "iv"});
  has(m["density"].at(0), {"strike", "pdf"});
  has(m["butterfly"], {"arbitrage_free", "min_g", "at_strike"});
}
