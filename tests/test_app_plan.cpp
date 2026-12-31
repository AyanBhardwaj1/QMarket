#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/sampling.hpp"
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

struct Fixture {
  fs::path dir;
  std::unique_ptr<Workspace> ws;
  net::Router router;
  Fixture() {
    static std::atomic<int> counter{0};
    std::random_device rd;
    dir = fs::temp_directory_path() / ("qm_app_plan_" + std::to_string(rd()) + "_" + std::to_string(counter++));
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
    req.path = req.target = "/api/plan";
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

double last(const Json& arr) { return arr.at(arr.size() - 1).as_number(); }

/// Future value with monthly contributions at the start of each month,
/// growing once a year, and a constant monthly gross return g.
double closed_form_fv(double initial, double monthly, double growth, std::size_t years, double g) {
  // Initial capital compounds for 12 Y months. A contribution made in month m
  // (1-based) of year y (0-based) compounds for 12 Y - m + 1 months.
  // Year y contributes c (1 + growth)^y g^(12 (Y - y - 1)) * sum_{k=1..12} g^k.
  const double M = 12.0 * static_cast<double>(years);
  double fv = initial * std::pow(g, M);
  const double annuity = g * (std::pow(g, 12.0) - 1.0) / (g - 1.0);
  for (std::size_t y = 0; y < years; ++y)
    fv += monthly * std::pow(1.0 + growth, static_cast<double>(y)) *
          std::pow(g, 12.0 * static_cast<double>(years - y - 1)) * annuity;
  return fv;
}

}  // namespace

TEST_CASE("app/plan: zero volatility and zero fees match the closed form") {
  Fixture fx;
  const Json out = fx.ok(R"({"initial": 10000, "monthly_contribution": 500, "contribution_growth": 0.03, "years": 20,
      "inflation": 0.02, "fee_bps": 0, "target": 300000, "paths": 200,
      "model": {"type": "parametric", "annual_return": 0.06, "annual_vol": 0}})");
  const double g = std::pow(1.06, 1.0 / 12.0);
  const double fv = closed_form_fv(10000, 500, 0.03, 20, g);
  CHECK_REL(out["median_final"].as_number(), fv, 1e-10);
  CHECK_REL(out["mean_final"].as_number(), fv, 1e-10);
  for (const char* p : {"p5", "p25", "p50", "p75", "p95"}) CHECK_REL(last(out["nominal"][p]), fv, 1e-10);
  CHECK_REL(out["median_final_real"].as_number(), fv / std::pow(1.02, 20.0), 1e-10);
  CHECK_REL(last(out["real"]["p50"]), fv / std::pow(1.02, 20.0), 1e-10);
  double contributed = 10000;
  for (int y = 0; y < 20; ++y) contributed += 12 * 500 * std::pow(1.03, y);
  CHECK_REL(out["total_contributed"].as_number(), contributed, 1e-12);
  CHECK_EQ(out["target_probability"].as_number(), fv >= 300000 ? 1.0 : 0.0);
  CHECK_EQ(out["depletion_probability"].as_number(), 0.0);
  CHECK(out["sustainable_withdrawal"].is_null());
  CHECK_EQ(out["fee_drag"]["cost"].as_number(), 0.0);
  // Monthly series for <= 30 years: 0, 1, ..., 240.
  REQUIRE(out["months"].size() == 241);
  CHECK_EQ(out["months"].at(240).as_int(), 240);
  CHECK_EQ(out["nominal"]["p50"].size(), std::size_t{241});
  CHECK_NEAR(out["nominal"]["p50"].at(0).as_number(), 10000.0, 1e-9);
  CHECK(out["model"]["type"].as_string() == "parametric");
  CHECK_EQ(out["final_histogram"]["edges"].size(), std::size_t{31});
  double count = 0;
  for (const Json& c : out["final_histogram"]["counts"].as_array()) count += c.as_number();
  CHECK_EQ(count, 200.0);

  // Fees compound monthly: with zero volatility the drag is exact.
  const Json fees = fx.ok(R"({"initial": 10000, "monthly_contribution": 0, "years": 10, "fee_bps": 100, "paths": 100,
      "model": {"type": "parametric", "annual_return": 0.05, "annual_vol": 0}})");
  CHECK_REL(fees["median_final"].as_number(), 10000 * std::pow(1.05, 10) * std::pow(0.99, 10), 1e-10);
  CHECK_REL(fees["fee_drag"]["median_final_without_fees"].as_number(), 10000 * std::pow(1.05, 10), 1e-10);
}

TEST_CASE("app/plan: fees, withdrawals and the sustainable withdrawal") {
  Fixture fx;
  const std::string base = R"({"initial": 400000, "monthly_contribution": 0, "years": 30, "paths": 2000, "seed": 3,
      "model": {"type": "parametric", "annual_return": 0.05, "annual_vol": 0.12, "dof": 5})";
  const Json no_fee = fx.ok(base + R"(, "fee_bps": 0})");
  const Json fee = fx.ok(base + R"(, "fee_bps": 75})");
  CHECK(fee["fee_drag"]["cost"].as_number() > 0.0);
  CHECK_NEAR(fee["fee_drag"]["median_final_without_fees"].as_number(), no_fee["median_final"].as_number(), 1e-6);
  CHECK(fee["median_final"].as_number() < no_fee["median_final"].as_number());
  // Fee drag over 30 years at 0.75% is roughly 1 - 0.9925^30, about 20%.
  const double drag = fee["fee_drag"]["cost"].as_number() / no_fee["median_final"].as_number();
  CHECK(drag > 0.15 && drag < 0.25);
  // Percentile bands are ordered.
  for (std::size_t t = 0; t < fee["months"].size(); ++t) {
    double prev = -1.0;
    for (const char* p : {"p5", "p25", "p50", "p75", "p95"}) {
      const double v = fee["nominal"][p].at(t).as_number();
      CHECK(v >= prev);
      prev = v;
    }
  }
  // Same seed, same answer; different seed, different answer.
  CHECK(fx.ok(base + R"(, "fee_bps": 75})") == fee);
  CHECK(fx.ok(base + R"(, "fee_bps": 75, "seed": 4})")["median_final"] != fee["median_final"]);

  // Larger withdrawals deplete more often.
  auto with = [&](int monthly) {
    return fx.ok(base + R"(, "withdrawal": {"start_year": 0, "monthly": )" + std::to_string(monthly) +
                 R"(, "inflation_adjusted": true}})");
  };
  const Json w1 = with(600), w2 = with(1200), w3 = with(2000);
  const double d1 = w1["depletion_probability"].as_number(), d2 = w2["depletion_probability"].as_number(),
               d3 = w3["depletion_probability"].as_number();
  CHECK(d1 < d2);
  CHECK(d2 < d3);
  CHECK(d3 > 0.2);
  CHECK(w1["mean_final"].as_number() > w2["mean_final"].as_number());
  CHECK(w2["mean_final"].as_number() > w3["mean_final"].as_number());
  // The sustainable withdrawal is the same for every requested level, and
  // withdrawing exactly that much depletes 10% of the paths.
  const Json& sw = w2["sustainable_withdrawal"];
  REQUIRE(sw.is_object());
  CHECK_NEAR(sw["success"].as_number(), 0.9, 1e-12);
  CHECK_NEAR(w1["sustainable_withdrawal"]["monthly"].as_number(), sw["monthly"].as_number(), 1e-6);
  const double s = sw["monthly"].as_number();
  CHECK(s > 500 && s < 3500);
  // Re-simulate just below and just above it (same random numbers).
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.6f", s * 0.999);
  const Json below = fx.ok(base + R"(, "withdrawal": {"start_year": 0, "monthly": )" + std::string(buf) + "}}");
  std::snprintf(buf, sizeof buf, "%.6f", s * 1.001);
  const Json above = fx.ok(base + R"(, "withdrawal": {"start_year": 0, "monthly": )" + std::string(buf) + "}}");
  CHECK(below["depletion_probability"].as_number() <= 0.1);
  CHECK(above["depletion_probability"].as_number() > 0.1 - 1e-12);
  CHECK(above["depletion_probability"].as_number() < 0.12);
  // A depleted path ends at exactly zero.
  CHECK_EQ(w3["nominal"]["p5"].at(w3["months"].size() - 1).as_number(), 0.0);
}

TEST_CASE("app/plan: bootstrap from the demo portfolio") {
  Fixture fx;
  const std::string pid = fx.ws->portfolios().front().id;
  const Json out = fx.ok(R"({"initial": 50000, "monthly_contribution": 1000, "contribution_growth": 0.02, "years": 30,
      "withdrawal": {"start_year": 25, "monthly": 3000, "inflation_adjusted": true},
      "inflation": 0.025, "fee_bps": 50, "target": 1000000, "paths": 5000, "seed": 7,
      "model": {"type": "bootstrap", "portfolio": ")" +
                         pid + R"(", "block_months": 6}})");
  const Json& m = out["model"];
  CHECK(m["type"].as_string() == "bootstrap");
  CHECK(m["annual_return"].as_number() > 0.0 && m["annual_return"].as_number() < 0.2);
  CHECK(m["annual_vol"].as_number() > 0.04 && m["annual_vol"].as_number() < 0.25);
  CHECK(m["months"].as_int() >= 110);
  const double tp = out["target_probability"].as_number();
  CHECK(tp > 0.0 && tp < 1.0);
  CHECK(out["target_probability_real"].as_number() <= tp);
  CHECK(out["sustainable_withdrawal"]["monthly"].as_number() > 0.0);
  CHECK(out["median_final_real"].as_number() < out["median_final"].as_number());
  CHECK(out["fee_drag"]["cost"].as_number() > 0.0);
  CHECK_EQ(out["months"].size(), std::size_t{361});
  // Contributions stop when withdrawals start: 25 years of growing contributions.
  double contributed = 50000;
  for (int y = 0; y < 25; ++y) contributed += 12 * 1000 * std::pow(1.02, y);
  CHECK_REL(out["total_contributed"].as_number(), contributed, 1e-12);
  // Bootstrap from explicit weights works too, and long horizons are yearly.
  const Json yearly = fx.ok(R"({"initial": 1000, "years": 45, "paths": 300,
      "model": {"type": "bootstrap", "dataset": "demo", "weights": {"BOND-AGG": 1}}})");
  CHECK_EQ(yearly["months"].size(), std::size_t{46});
  CHECK_EQ(yearly["months"].at(1).as_int(), 12);
  CHECK(yearly["model"]["annual_vol"].as_number() < 0.08);
  CHECK(yearly["target_probability"].is_null());
}

TEST_CASE("app/plan: validation") {
  Fixture fx;
  const std::string model = R"("model": {"type": "parametric", "annual_return": 0.05, "annual_vol": 0.1})";
  auto status = [&](const std::string& fields) { return fx.post("{" + fields + "}").status; };
  CHECK_EQ(status(model), 200);
  CHECK_EQ(status(R"("years": 10)"), 400);  // no model
  CHECK_EQ(status(R"("model": {"type": "magic"})"), 422);
  CHECK_EQ(status(R"("model": {"annual_return": 0.05})"), 400);
  CHECK_EQ(status(R"("model": {"type": "parametric", "dof": 2})"), 422);
  CHECK_EQ(status(R"("model": {"type": "parametric", "annual_vol": -0.1})"), 422);
  CHECK_EQ(status(R"("model": {"type": "parametric", "annual_vol": "high"})"), 400);
  CHECK_EQ(status(R"("model": {"type": "bootstrap"})"), 400);
  CHECK_EQ(status(R"("model": {"type": "bootstrap", "portfolio": "ffffffff"})"), 404);
  CHECK_EQ(status(R"("model": {"type": "bootstrap", "dataset": "demo", "weights": {"NOPE": 1}})"), 422);
  CHECK_EQ(status(R"("years": 61, )" + model), 422);
  CHECK_EQ(status(R"("years": 0, )" + model), 422);
  CHECK_EQ(status(R"("years": 10.5, )" + model), 400);
  CHECK_EQ(status(R"("paths": 50001, )" + model), 422);
  CHECK_EQ(status(R"("initial": -1, )" + model), 422);
  CHECK_EQ(status(R"("fee_bps": -1, )" + model), 422);
  CHECK_EQ(status(R"("withdrawal": {"start_year": 30, "monthly": 100}, )" + model), 422);
  CHECK_EQ(status(R"("withdrawal": {"start_year": 5, "monthly": -100}, )" + model), 422);
  CHECK_EQ(status(R"("withdrawal": 5, )" + model), 400);
  const HttpResponse r = fx.post(R"({"withdrawal": {"start_year": 30, "monthly": 100}, )" + model + "}");
  CHECK(Json::parse(r.body)["error"]["message"].as_string().find("withdrawal.start_year") != std::string::npos);
}

TEST_CASE("app/plan: Student-t and gamma samplers") {
  Rng rng(42);
  // Gamma(k, 1): mean k, variance k, for shapes below and above one.
  for (double k : {0.5, 2.5, 7.0}) {
    std::vector<double> x(200000);
    for (double& v : x) v = sample_gamma(k, rng);
    CHECK_NEAR(stats::mean(x), k, 0.02 * k + 0.01);
    CHECK_NEAR(stats::variance(x), k, 0.05 * k + 0.02);
    CHECK(*std::min_element(x.begin(), x.end()) > 0.0);
  }
  // Unit-variance t(5): variance 1, excess kurtosis 6, symmetric; tail
  // probability P(T > 3.365 * sqrt(3/5)) = 1% for the standardised t(5).
  std::vector<double> t(400000);
  for (double& v : t) v = sample_unit_student_t(5.0, rng);
  CHECK_NEAR(stats::mean(t), 0.0, 0.01);
  CHECK_NEAR(stats::variance(t), 1.0, 0.03);
  std::size_t tail = 0;
  const double q = 3.3649 * std::sqrt(3.0 / 5.0);
  for (double v : t) tail += v > q;
  CHECK_NEAR(static_cast<double>(tail) / static_cast<double>(t.size()), 0.01, 0.001);
  // Raw t(10): variance 10 / 8.
  std::vector<double> r(200000);
  for (double& v : r) v = sample_student_t(10.0, rng);
  CHECK_NEAR(stats::variance(r), 1.25, 0.04);
  // Stationary bootstrap stream: draws come from the history, blocks are contiguous.
  const std::vector<double> hist = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  StationaryBootstrapStream boot(&hist, 4.0, rng);
  std::size_t continued = 0, n = 20000;
  double prev = boot.next(rng);
  for (std::size_t i = 0; i < n; ++i) {
    const double v = boot.next(rng);
    CHECK(v >= 1.0 && v <= 10.0);
    continued += v == prev + 1.0 || (prev == 10.0 && v == 1.0);
    prev = v;
  }
  // A block continues with probability 1 - 1/4 (plus 1/10 for a restart that lands on the successor).
  CHECK_NEAR(static_cast<double>(continued) / static_cast<double>(n), 0.75 + 0.25 * 0.1, 0.02);
}
