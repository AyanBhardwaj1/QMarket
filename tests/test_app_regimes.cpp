#include <atomic>
#include <cmath>
#include <filesystem>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/dates.hpp"
#include "qm/app/demo_data.hpp"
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
    dir = fs::temp_directory_path() / ("qm_app_regimes_" + std::to_string(rd()) + "_" + std::to_string(counter++));
    fs::remove_all(dir);
    ws = std::make_unique<Workspace>(dir);
    register_workspace_routes(router, *ws);
    register_regime_routes(router, *ws);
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
  Json ok(const std::string& body) {
    const HttpResponse r = post("/api/regimes", body);
    if (r.status != 200) std::printf("unexpected %d: %s\n", r.status, r.body.c_str());
    REQUIRE(r.status == 200);
    return Json::parse(r.body);
  }
  int status(const std::string& body) { return post("/api/regimes", body).status; }
  std::string error(const std::string& body) { return post("/api/regimes", body).body; }
  std::string demo_portfolio() const { return ws->portfolios().front().id; }
  /// One asset with i.i.d. Gaussian log returns over `T` business days.
  std::string add_random_dataset(std::size_t T, std::uint64_t seed) {
    Dataset d;
    d.name = "random";
    std::int64_t day = *dates::parse_iso("2005-01-03");
    while (d.dates.size() < T) {
      if (dates::is_business_day(day)) d.dates.push_back(dates::to_iso(day));
      ++day;
    }
    Rng rng(seed);
    d.assets.push_back({"A0", "Asset 0", "equity", "Test"});
    std::vector<double> p(T);
    p[0] = 100.0;
    for (std::size_t t = 1; t < T; ++t) p[t] = p[t - 1] * std::exp(0.0002 + 0.01 * rng.normal());
    d.prices.push_back(std::move(p));
    return ws->add_dataset(std::move(d))->id;
  }
};

/// Every number is finite; nulls are allowed only where the contract says so.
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

/// True when some note contains `text`.
bool has_note(const Json& r, const std::string& text) {
  for (const Json& n : r["notes"].as_array())
    if (n.as_string().find(text) != std::string::npos) return true;
  return false;
}

double sum(const Json& arr) {
  double s = 0.0;
  for (const Json& v : arr.as_array()) s += v.as_number();
  return s;
}

/// The Viterbi state on each return date.
std::vector<int> decode_segments(const Json& r, const std::vector<std::string>& dates) {
  std::vector<int> out;
  std::size_t d = 0;
  for (const Json& seg : r["viterbi"].as_array()) {
    REQUIRE(d < dates.size());
    CHECK_EQ(dates[d], seg.string("start"));
    const auto days = static_cast<std::size_t>(seg.number("days"));
    REQUIRE(d + days <= dates.size());
    CHECK_EQ(dates[d + days - 1], seg.string("end"));
    for (std::size_t k = 0; k < days; ++k) out.push_back(static_cast<int>(seg.number("state")));
    d += days;
  }
  return out;
}

}  // namespace

TEST_CASE("app/regimes: response contract on the demo portfolio") {
  Fixture f;
  const Json r = f.ok(R"({"portfolio":")" + f.demo_portfolio() + R"(","lookback_days":756})");
  const Dataset demo = make_demo_dataset();
  CHECK_EQ(r.string("as_of"), demo.dates.back());
  CHECK_EQ(r.number("n_obs"), 756.0);
  CHECK_EQ(r.string("start"), demo.dates[demo.n_obs() - 756]);
  CHECK_EQ(r["subject"].string("kind"), std::string("portfolio"));
  CHECK_EQ(r["subject"].string("name"), std::string("Demo balanced portfolio"));
  CHECK(r["subject"]["symbol"].is_null());
  CHECK(r["value"].as_number() > 0.0);
  const auto K = static_cast<std::size_t>(r.number("selected_states"));
  REQUIRE(K >= 1 && K <= 3);
  CHECK(r.bool_or("persistent_only", false));

  // Models: one per K, BIC consistent with the log-likelihood, choice the
  // lowest BIC among the persistent models.
  const Json& models = r["models"];
  REQUIRE(models.size() == 3);
  double best = INFINITY;
  std::size_t best_k = 0;
  for (std::size_t k = 0; k < 3; ++k) {
    const Json& m = models.at(k);
    CHECK_EQ(m.number("states"), double(k + 1));
    const double p = double((k + 1) * (k + 1) + 2 * (k + 1) - 1);
    CHECK_EQ(m.number("n_params"), p);
    CHECK_NEAR(m.number("bic"), -2.0 * m.number("loglik") + p * std::log(756.0), 1e-6);
    CHECK_NEAR(m.number("aic"), -2.0 * m.number("loglik") + 2.0 * p, 1e-6);
    CHECK(m["converged"].is_bool());
    CHECK(m.number("iterations") >= 1.0);
    if (m["persistent"].as_bool() && m.number("bic") < best) best = m.number("bic"), best_k = k + 1;
  }
  CHECK_EQ(best_k, K);
  CHECK_EQ(r.number("bic_states"), double(K));
  CHECK(models.at(0)["persistent"].as_bool());
  CHECK(models.at(0)["min_expected_duration_days"].is_null());  // never leaves its only state
  // Each EM fit is at least as good as the one-regime model it nests.
  CHECK(models.at(1).number("loglik") >= models.at(0).number("loglik"));

  // States.
  const Json& states = r["states"];
  REQUIRE(states.size() == K);
  const std::vector<std::string> labels =
      K == 1 ? std::vector<std::string>{"single"}
             : K == 2 ? std::vector<std::string>{"calm", "turbulent"}
                      : std::vector<std::string>{"calm", "normal", "turbulent"};
  double share = 0.0, stat = 0.0;
  for (std::size_t i = 0; i < K; ++i) {
    const Json& s = states.at(i);
    CHECK_EQ(s.number("index"), double(i));
    CHECK_EQ(s.string("label"), labels[i]);
    CHECK(s.number("vol_ann") > 0.0);
    if (i > 0) CHECK(s.number("vol_ann") > states.at(i - 1).number("vol_ann"));
    CHECK_NEAR(s.number("vol_ann"), s.number("vol_daily") * std::sqrt(252.0), 1e-12);
    CHECK_NEAR(s.number("mean_ann"), s.number("mean_daily") * 252.0, 1e-12);
    CHECK(s.number("expected_duration_days") >= 1.0);
    CHECK(s.number("var_99_1d") > 0.0);
    CHECK_NEAR(s.number("var_99_1d"), -std::expm1(s.number("mean_daily") - 2.3263478740408408 * s.number("vol_daily")),
               1e-12);
    share += s.number("share_of_time");
    stat += s.number("stationary_prob");
    CHECK(s.number("spells") >= 1.0);
    CHECK(s.number("avg_spell_days") >= 1.0);
  }
  CHECK_NEAR(share, 1.0, 1e-12);
  CHECK_NEAR(stat, 1.0, 1e-9);
  // Expected durations and stationary probabilities follow from the transition matrix.
  const Json& A = r["transition"];
  REQUIRE(A.size() == K);
  for (std::size_t i = 0; i < K; ++i) {
    REQUIRE(A.at(i).size() == K);
    CHECK_NEAR(sum(A.at(i)), 1.0, 1e-12);
    CHECK_NEAR(states.at(i).number("expected_duration_days"), 1.0 / (1.0 - A.at(i).at(i).as_number()), 1e-6);
    double pa = 0.0;
    for (std::size_t j = 0; j < K; ++j) pa += states.at(j).number("stationary_prob") * A.at(j).at(i).as_number();
    CHECK_NEAR(pa, states.at(i).number("stationary_prob"), 1e-9);
  }

  // Current regime and tomorrow.
  const Json& c = r["current"];
  CHECK_EQ(c.string("date"), demo.dates.back());
  REQUIRE(c["filtered"].size() == K);
  REQUIRE(c["predicted_next"].size() == K);
  CHECK_NEAR(sum(c["filtered"]), 1.0, 1e-12);
  CHECK_NEAR(sum(c["predicted_next"]), 1.0, 1e-12);
  const auto cur = static_cast<std::size_t>(c.number("state"));
  REQUIRE(cur < K);
  for (std::size_t i = 0; i < K; ++i) CHECK(c["filtered"].at(i).as_number() <= c.number("probability"));
  CHECK_EQ(c.string("label"), labels[cur]);
  CHECK_EQ(c.number("prob_stay"), c["predicted_next"].at(cur).as_number());
  double pred = 0.0;
  for (std::size_t i = 0; i < K; ++i) pred += c["filtered"].at(i).as_number() * A.at(i).at(cur).as_number();
  CHECK_NEAR(pred, c.number("prob_stay"), 1e-12);
  CHECK(c.number("var_99_next_day") > 0.0 && c.number("var_99_next_day") < 0.2);
  CHECK_NEAR(c.number("var_99_next_day_value"), c.number("var_99_next_day") * r.number("value"), 1e-6);
  CHECK(c.string("since") <= c.string("date"));
  CHECK(c.number("spell_days") >= 1.0);

  // Series: full-length smoothed probabilities, Viterbi segments that tile the
  // window, and the value series over the prices of the window.
  const Json& pr = r["probabilities"];
  CHECK_EQ(pr.number("stride"), 1.0);
  const std::vector<std::string> pdates = pr.strings("dates");
  REQUIRE(pdates.size() == 756);
  CHECK_EQ(pdates.front(), r.string("start"));
  CHECK_EQ(pdates.back(), demo.dates.back());
  REQUIRE(pr["smoothed"].size() == K);
  for (std::size_t i = 0; i < K; ++i) REQUIRE(pr["smoothed"].at(i).size() == 756);
  for (std::size_t t = 0; t < 756; t += 37) {
    double s = 0.0;
    for (std::size_t i = 0; i < K; ++i) s += pr["smoothed"].at(i).at(t).as_number();
    CHECK_NEAR(s, 1.0, 2e-4);  // rounded to four decimals
  }
  const std::vector<int> path = decode_segments(r, pdates);
  CHECK_EQ(path.size(), std::size_t{756});
  for (std::size_t i = 0; i < K; ++i) {
    std::size_t days = 0;
    for (int s : path) days += static_cast<std::size_t>(s) == i;
    CHECK_EQ(states.at(i).number("days"), double(days));
  }
  const Json& seg_last = r["viterbi"].at(r["viterbi"].size() - 1);
  if (static_cast<std::size_t>(seg_last.number("state")) == cur) CHECK_EQ(c.string("since"), seg_last.string("start"));
  const Json& price = r["price"];
  CHECK_EQ(price.string("kind"), std::string("value"));
  const std::vector<double> pv = price.numbers("values");
  REQUIRE(!pv.empty());
  CHECK_EQ(price.strings("dates").front(), demo.dates[demo.n_obs() - 757]);
  CHECK_EQ(price.strings("dates").back(), demo.dates.back());
  CHECK_EQ(pv.front(), r.number("value"));  // starts at today's value, as /api/risk's equity series

  // Notes: plain strings, the synthetic-data caveat first.
  REQUIRE(r["notes"].size() >= 3);
  for (const Json& n : r["notes"].as_array()) CHECK(n.is_string() && !n.as_string().empty());
  CHECK(r["notes"].at(0).as_string().find("synthetic") != std::string::npos);
  CHECK(all_finite(r));
}

TEST_CASE("app/regimes: the turbulent regime covers the demo crash") {
  Fixture f;
  const Json r = f.ok(R"({"portfolio":")" + f.demo_portfolio() + R"("})");  // full history by default
  const Dataset demo = make_demo_dataset();
  CHECK_EQ(r.number("n_obs"), double(demo.n_obs() - 1));
  const auto K = static_cast<std::size_t>(r.number("selected_states"));
  REQUIRE(K >= 2);
  const std::vector<std::string> pdates = r["probabilities"].strings("dates");
  REQUIRE(pdates.size() == demo.n_obs() - 1);
  const std::vector<int> path = decode_segments(r, pdates);
  REQUIRE(path.size() == pdates.size());
  // The crash: returns on price days 1050 .. 1071, i.e. return index t - 1.
  const Json& top = r["probabilities"]["smoothed"].at(K - 1);
  std::size_t covered = 0;
  double p = 0.0;
  for (std::size_t t = 1050; t < 1072; ++t) {
    covered += static_cast<std::size_t>(path[t - 1]) == K - 1;
    p += top.at(t - 1).as_number();
  }
  CHECK_EQ(covered, std::size_t{22});
  CHECK(p / 22.0 > 0.8);
  // The model that BIC alone prefers has a state that lasts under two days,
  // so the note explains why it was set aside.
  CHECK(r.number("bic_states") == 3.0 || has_note(r, "models whose regimes persist"));
  // Payload: a full-length probability series and a downsampled value chart.
  CHECK(r["price"]["dates"].size() <= 1000);
  CHECK(r.dump().size() < 300000);
}

TEST_CASE("app/regimes: a single symbol, forced state counts and weights") {
  Fixture f;
  const Dataset demo = make_demo_dataset();
  const Json s = f.ok(R"({"dataset":"demo","symbol":"TECH-1","lookback_days":1260,"max_states":3})");
  CHECK_EQ(s["subject"].string("kind"), std::string("symbol"));
  CHECK_EQ(s["subject"].string("symbol"), std::string("TECH-1"));
  CHECK(!s["subject"].string("name").empty());
  CHECK(s["value"].is_null());
  CHECK(s["current"]["var_99_next_day_value"].is_null());
  CHECK_EQ(s["price"].string("kind"), std::string("price"));
  CHECK_EQ(s["price"].numbers("values").back(), demo.last_price(*demo.find("TECH-1")));
  CHECK(all_finite(s));

  const Json k3 = f.ok(R"({"dataset":"demo","symbol":"TECH-1","lookback_days":1260,"states":3})");
  CHECK_EQ(k3.number("selected_states"), 3.0);
  CHECK_EQ(k3["states"].at(1).string("label"), std::string("normal"));
  CHECK(has_note(k3, "fixed at 3"));

  const Json k1 = f.ok(R"({"dataset":"demo","symbol":"BOND-AGG","states":1,"max_states":1})");
  CHECK_EQ(k1.number("selected_states"), 1.0);
  CHECK_EQ(k1["models"].size(), std::size_t{1});
  CHECK_EQ(k1["states"].at(0).string("label"), std::string("single"));
  CHECK_EQ(k1["viterbi"].size(), std::size_t{1});
  CHECK_EQ(k1["current"].number("probability"), 1.0);
  CHECK_EQ(k1["states"].at(0).number("share_of_time"), 1.0);
  CHECK(all_finite(k1));

  const Json w = f.ok(R"({"dataset":"demo","weights":{"TECH-1":0.5,"BOND-AGG":0.5},"lookback_days":504})");
  CHECK(w["value"].is_null());
  CHECK_EQ(w["price"].string("kind"), std::string("growth"));
  CHECK_EQ(w["price"].numbers("values").front(), 1.0);
  CHECK(w["current"]["var_99_next_day_value"].is_null());
  CHECK(has_note(w, "given as weights"));

  // A lookback longer than the data uses all of it, with a note.
  const Json all = f.ok(R"({"dataset":"demo","symbol":"GOLD-SPOT","lookback_days":99999,"max_states":2})");
  CHECK_EQ(all.number("n_obs"), double(demo.n_obs() - 1));
  CHECK(all["notes"].at(0).as_string().find("longer than the data") != std::string::npos);
}

TEST_CASE("app/regimes: no regimes in i.i.d. returns; long histories are strided") {
  Fixture f;
  const std::string id = f.add_random_dataset(1500, 77);
  const Json r = f.ok(R"({"dataset":")" + id + R"(","symbol":"A0"})");
  CHECK_EQ(r.number("selected_states"), 1.0);
  CHECK(r["subject"]["symbol"].as_string() == "A0");
  CHECK(has_note(r, "no distinct regimes"));
  CHECK(r["notes"].at(0).as_string().find("synthetic") == std::string::npos);  // an imported dataset

  const std::string big = f.add_random_dataset(5301, 78);
  const Json b = f.ok(R"({"dataset":")" + big + R"(","symbol":"A0","max_states":2})");
  CHECK_EQ(b.number("n_obs"), 5300.0);
  const Json& pr = b["probabilities"];
  CHECK_EQ(pr.number("stride"), 3.0);
  const std::vector<std::string> d = pr.strings("dates");
  CHECK(d.size() <= 2600 && d.size() >= 1767);
  CHECK_EQ(d.back(), b.string("as_of"));
  CHECK_EQ(pr["smoothed"].at(0).size(), d.size());
}

TEST_CASE("app/regimes: deterministic for a fixed seed") {
  Fixture f;
  const std::string body = R"({"dataset":"demo","symbol":"ENRG-1","lookback_days":756,"n_starts":6,"seed":42})";
  const HttpResponse a = f.post("/api/regimes", body), b = f.post("/api/regimes", body);
  REQUIRE(a.status == 200);
  CHECK(a.body == b.body);
  const Json other = f.ok(R"({"dataset":"demo","symbol":"ENRG-1","lookback_days":756,"n_starts":6,"seed":43})");
  CHECK_EQ(other.number("seed"), 43.0);
  CHECK_EQ(Json::parse(a.body).number("seed"), 42.0);
  // The likelihood optimum does not depend on the seed here: the
  // quantile-based starts already find it.
  CHECK_NEAR(other["models"].at(1).number("loglik"), Json::parse(a.body)["models"].at(1).number("loglik"), 1e-4);
}

TEST_CASE("app/regimes: validation") {
  Fixture f;
  const std::string pf = R"("portfolio":")" + f.demo_portfolio() + R"(")";
  auto body = [&](const std::string& extra) { return "{" + pf + "," + extra + "}"; };
  CHECK_EQ(f.status(body(R"("lookback_days":100)")), 422);
  CHECK(f.error(body(R"("lookback_days":100)")).find("lookback_days") != std::string::npos);
  CHECK_EQ(f.status(body(R"("lookback_days":-1)")), 422);
  CHECK_EQ(f.status(body(R"("lookback_days":"all")")), 400);
  CHECK_EQ(f.status(body(R"("lookback_days":300.5)")), 400);
  CHECK_EQ(f.status(body(R"("max_states":4)")), 422);
  CHECK(f.error(body(R"("max_states":4)")).find("max_states") != std::string::npos);
  CHECK_EQ(f.status(body(R"("max_states":0)")), 422);
  CHECK_EQ(f.status(body(R"("states":0)")), 422);
  CHECK_EQ(f.status(body(R"("states":3,"max_states":2)")), 422);
  CHECK(f.error(body(R"("states":3,"max_states":2)")).find("states") != std::string::npos);
  CHECK_EQ(f.status(body(R"("states":"two")")), 400);
  CHECK_EQ(f.status(body(R"("n_starts":0)")), 422);
  CHECK_EQ(f.status(body(R"("n_starts":33)")), 422);
  CHECK_EQ(f.status(body(R"("seed":-1)")), 422);
  CHECK_EQ(f.status(body(R"("seed":1.5)")), 400);
  CHECK_EQ(f.status(body(R"("persistent_only":"yes")")), 400);
  // Subject selection.
  CHECK_EQ(f.status(R"({})"), 400);
  CHECK_EQ(f.status(R"({"portfolio":"nope"})"), 404);
  CHECK_EQ(f.status(R"({"symbol":"TECH-1"})"), 400);  // needs a dataset
  CHECK(f.error(R"({"symbol":"TECH-1"})").find("dataset") != std::string::npos);
  CHECK_EQ(f.status(R"({"dataset":"demo","symbol":"NOPE"})"), 422);
  CHECK(f.error(R"({"dataset":"demo","symbol":"NOPE"})").find("symbol") != std::string::npos);
  CHECK_EQ(f.status(R"({"dataset":"demo","symbol":7})"), 400);
  CHECK_EQ(f.status(R"({"dataset":"demo","symbol":"  "})"), 422);
  CHECK_EQ(f.status(R"({"dataset":"missing","symbol":"TECH-1"})"), 404);
  CHECK_EQ(f.status(body(R"("dataset":"demo","symbol":"TECH-1")")), 422);
  CHECK_EQ(f.status(R"({"dataset":"demo","symbol":"TECH-1","weights":{"TECH-1":1}})"), 422);
  // Too little data.
  const std::string small = f.add_random_dataset(200, 5);
  CHECK_EQ(f.status(R"({"dataset":")" + small + R"(","symbol":"A0"})"), 422);
  CHECK(f.error(R"({"dataset":")" + small + R"(","symbol":"A0"})").find("at least 251 prices") != std::string::npos);
  CHECK_EQ(f.status(R"({"dataset":")" + small + R"(","weights":{"A0":1}})"), 422);
  // Non-object body.
  CHECK_EQ(f.status("[1,2]"), 400);
}
