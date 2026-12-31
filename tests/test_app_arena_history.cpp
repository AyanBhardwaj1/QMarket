// Arena history and replay: recorded sessions rebuild bit for bit from their
// configuration and stamped messages, however the live clock was chunked.

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "qm/app/arena.hpp"
#include "qm/app/arena_history.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;
using net::Json;

namespace {

class Conn final : public net::WsConnection {
 public:
  bool send_text(std::string_view m) override {
    frames.emplace_back(m);
    return true;
  }
  void close(std::uint16_t, std::string_view) override { open = false; }
  bool is_open() const noexcept override { return open; }
  std::vector<std::string> frames;
  bool open = true;
};

ArenaConfig config(ArenaScenario sc, std::uint64_t seed, bool bot, double duration) {
  ArenaConfig c;
  c.scenario = sc;
  c.seed = seed;
  c.bot = bot;
  c.duration_s = duration;
  c.player = "replayer";
  return c;
}

Json last_tick(const ArenaEngine::Outbox& out, Json prev) {
  for (const auto& m : out) {
    Json j = Json::parse(m);
    if (j["type"].as_string() == "tick") prev = std::move(j);
  }
  return prev;
}

/// A live session driven the way the scheduler drives one: uneven clock steps,
/// and player messages (orders near the touch, market orders, cancels,
/// flatten, pauses) arriving between steps. Ends by completion, or by the
/// player's `end` at about end_at when that is earlier.
void play(ArenaEngine& e, std::uint64_t script_seed, double end_at = 1e9) {
  Rng rng(script_seed);
  ArenaEngine::Outbox out;
  e.start();
  Json tick;
  int n = 0;
  while (e.state() != ArenaState::Ended) {
    const double dt = 0.01 + 0.34 * rng.uniform();
    out.clear();
    e.advance(dt, out);
    tick = last_tick(out, tick);
    if (e.state() == ArenaState::Ended) break;
    if (e.t() >= end_at) {
      e.handle(R"({"type":"control","action":"end"})", out);
      break;
    }
    if (!tick.is_object() || rng.uniform() > 0.35) continue;
    const auto& bids = tick["book"]["bids"];
    const auto& asks = tick["book"]["asks"];
    if (bids.size() == 0 || asks.size() == 0) continue;
    const double bid = bids.at(0).at(0).as_number(), ask = asks.at(0).at(0).as_number();
    const double u = rng.uniform();
    const std::string cid = "c" + std::to_string(++n);
    std::string msg;
    if (u < 0.40) {
      const bool buy = rng.uniform() < 0.5;
      const double px = buy ? bid - std::floor(3 * rng.uniform()) : ask + std::floor(3 * rng.uniform());
      msg = Json::object({{"type", "order"}, {"client_id", cid}, {"side", buy ? "buy" : "sell"}, {"kind", "limit"},
                          {"price", px}, {"qty", 1 + std::floor(5 * rng.uniform())}})
                .dump();
    } else if (u < 0.55) {
      msg = Json::object({{"type", "order"}, {"client_id", cid}, {"side", rng.uniform() < 0.5 ? "buy" : "sell"},
                          {"kind", rng.uniform() < 0.5 ? "market" : "ioc"}, {"price", bid}, {"qty", 2}})
                .dump();
    } else if (u < 0.65) {
      msg = R"({"type":"cancel_all"})";
    } else if (u < 0.70) {
      msg = R"({"type":"flatten"})";
    } else if (u < 0.75) {
      // A pause: messages handled while the clock stands still, then resume.
      e.handle(R"({"type":"control","action":"pause"})", out);
      e.handle(Json::object({{"type", "order"}, {"client_id", cid}, {"side", "buy"}, {"kind", "post_only"},
                             {"price", bid - 1}, {"qty", 1}})
                   .dump(),
               out);
      e.advance(5.0, out);  // no effect while paused
      msg = R"({"type":"control","action":"resume"})";
    } else if (u < 0.78) {
      msg = R"({"type":"control","action":"speed","value":4})";
    } else if (u < 0.80) {
      msg = R"({"type":"order","side":"buy","kind":"limit","price":1,"qty":1})";  // rejected: bad_price
    } else {
      msg = Json::object({{"type", "cancel"}, {"id", static_cast<double>(1 + std::floor(n * rng.uniform()))}}).dump();
    }
    e.handle(msg, out);
  }
}

std::filesystem::path temp_dir(const char* tag) {
  const auto p = std::filesystem::temp_directory_path() /
                 ("qm_history_" + std::string(tag) + "_" + std::to_string(Rng(std::random_device{}()).next() % 1000000007));
  std::filesystem::remove_all(p);
  std::filesystem::create_directories(p);
  return p;
}

net::HttpResponse call(net::Router& router, const std::string& method, const std::string& path,
                       const std::string& body = "") {
  net::HttpRequest req;
  req.method = method;
  req.path = path;
  req.target = path;
  req.body = body;
  if (!body.empty()) req.headers.emplace_back("content-type", "application/json");
  auto r = router.dispatch(req);
  if (!r) return net::HttpResponse::error(404, "not_found", "no route");
  return *r;
}

}  // namespace

TEST_CASE("app/arena/history: advance(dt) is advance_to(t + dt), bit for bit") {
  ArenaEngine a(config(ArenaScenario::Normal, 7, true, 60.0)), b(config(ArenaScenario::Normal, 7, true, 60.0));
  a.start();
  b.start();
  ArenaEngine::Outbox oa, ob;
  Rng rng(3);
  while (a.state() != ArenaState::Ended) {
    const double dt = 0.003 + 0.4 * rng.uniform();
    a.advance(dt, oa);
    b.advance_to(b.t() + dt, ob);
    REQUIRE(a.t() == b.t());
  }
  CHECK(b.state() == ArenaState::Ended);
  CHECK(a.digest() == b.digest());
  CHECK(a.report().dump() == b.report().dump());
  // advance_to never moves the clock backwards.
  ArenaEngine c(config(ArenaScenario::Calm, 1, false, 60.0));
  c.start();
  c.advance_to(10.0, oa);
  c.advance_to(4.0, oa);
  CHECK(c.t() == 10.0);
}

TEST_CASE("app/arena/history: a replay reproduces the live session exactly, in every scenario") {
  const ArenaScenario scenarios[] = {ArenaScenario::Calm, ArenaScenario::Normal, ArenaScenario::Volatile,
                                     ArenaScenario::News};
  int k = 0;
  for (const ArenaScenario sc : scenarios) {
    for (const bool bot : {false, true}) {
      ++k;
      ArenaEngine live(config(sc, 500 + static_cast<std::uint64_t>(k), bot, 90.0));
      play(live, 9000 + static_cast<std::uint64_t>(k), k % 3 == 0 ? 61.3 : 1e9);
      REQUIRE(live.state() == ArenaState::Ended);
      CHECK(live.journal().size() > 20);
      CHECK(live.journal_complete());
      const ArenaRecord rec = make_arena_record("rec" + std::to_string(k), live, "2026-12-31T12:00:00Z");
      CHECK(rec.end_t == live.t());
      CHECK(rec.fills == live.result().fills);
      // Through the stored form, as the history serves it.
      const ArenaRecord back = ArenaRecord::from_json(Json::parse(rec.to_json().dump()));
      REQUIRE(back.journal.size() == rec.journal.size());
      for (std::size_t i = 0; i < rec.journal.size(); ++i) {
        CHECK(back.journal[i].t == rec.journal[i].t);  // exact: shortest round-trip doubles
        CHECK(back.journal[i].text == rec.journal[i].text);
      }
      const Json rep = replay_arena_record(back);
      CHECK(rep["verified"].as_bool());
      CHECK(rep["digest"].as_string() == digest_hex(live.digest()));
      CHECK(rep["report"].dump() == live.report().dump());
      CHECK(rep["end"]["reason"].as_string() == std::string(k % 3 == 0 ? "player" : "completed"));
      // Pause, resume and speed controls are skipped; everything else is applied.
      CHECK(rep["actions"]["applied"].as_number() <= rep["actions"]["recorded"].as_number());
      CHECK(rep["actions"]["applied"].as_number() > 0);
    }
  }
}

TEST_CASE("app/arena/history: a changed journal no longer verifies") {
  ArenaEngine live(config(ArenaScenario::Volatile, 77, true, 60.0));
  play(live, 4242);
  ArenaRecord rec = make_arena_record("tamper", live, "2026-12-31T12:00:00Z");
  REQUIRE(replay_arena_record(rec)["verified"].as_bool());
  // Drop the first market order: the account and the fills change.
  bool dropped = false;
  for (std::size_t i = 0; i < rec.journal.size() && !dropped; ++i)
    if (rec.journal[i].text.find("\"market\"") != std::string::npos) {
      rec.journal.erase(rec.journal.begin() + static_cast<std::ptrdiff_t>(i));
      dropped = true;
    }
  REQUIRE(dropped);
  const Json rep = replay_arena_record(rec);
  CHECK(!rep["verified"].as_bool());
  CHECK(rep["digest"].as_string() != rep["recorded_digest"].as_string());
  // An incomplete journal is refused.
  rec.journal_complete = false;
  bool refused = false;
  try {
    replay_arena_record(rec);
  } catch (const net::ApiError& e) {
    refused = e.status() == 409;
  }
  CHECK(refused);
}

TEST_CASE("app/arena/history: replay depth, account path and per-fill markouts are consistent") {
  ArenaEngine live(config(ArenaScenario::Normal, 31, true, 120.0));
  play(live, 77);
  const Json rep = replay_arena_record(make_arena_record("depth", live, "2026-12-31T12:00:00Z"));
  REQUIRE(rep["verified"].as_bool());
  const Json& r = rep["report"];
  const Json& mid_t = r["mid"]["t"];
  const Json& d = rep["depth"];
  REQUIRE(d["t"].size() == mid_t.size());
  CHECK(r["account_path"]["position"].size() == mid_t.size());
  CHECK(r["account_path"]["pnl"].size() == mid_t.size());
  CHECK(r["account_path"]["bot_pnl"].size() == mid_t.size());
  // The last P&L sample is the reported P&L.
  CHECK(std::fabs(r["account_path"]["pnl"].at(mid_t.size() - 1).as_number() - r["pnl"].as_number()) < 0.011);
  std::size_t own_seen = 0;
  for (std::size_t i = 0; i < d["t"].size(); ++i) {
    CHECK(d["t"].at(i).as_number() == mid_t.at(i).as_number());
    const Json& b = d["bids"].at(i);
    const Json& a = d["asks"].at(i);
    CHECK(b.size() <= 5);
    CHECK(a.size() <= 5);
    for (std::size_t j = 1; j < b.size(); ++j) CHECK(b.at(j).at(0).as_number() < b.at(j - 1).at(0).as_number());
    for (std::size_t j = 1; j < a.size(); ++j) CHECK(a.at(j).at(0).as_number() > a.at(j - 1).at(0).as_number());
    if (b.size() && a.size()) CHECK(b.at(0).at(0).as_number() < a.at(0).at(0).as_number());
    own_seen += d["own"].at(i).size();
  }
  CHECK(own_seen > 0);  // the script leaves limit orders resting
  // Quantity-weighted per-fill 5 s markouts give the reported average.
  double sum = 0, qty = 0;
  for (const Json& f : r["fills_list"].as_array())
    if (f["markout_5s"].is_number()) {
      sum += f["markout_5s"].as_number() * f["qty"].as_number();
      qty += f["qty"].as_number();
    }
  REQUIRE(qty > 0);
  CHECK(std::fabs(sum / qty - r["markouts"]["5"].as_number()) < 1e-3);
}

TEST_CASE("app/arena/history: sessions are recorded, listed, replayed, linked from the board and kept within the limit") {
  const auto dir = temp_dir("routes");
  ArenaOptions opt;
  opt.background_threads = false;
  opt.history_max = 2;
  std::vector<std::string> ids;
  {
    ArenaManager m(dir, opt);
    net::Router router;
    m.register_routes(router);
    // A session whose clock never ran is not recorded.
    const auto idle = call(router, "POST", "/api/arena/sessions", R"({"seed":5,"duration_s":60,"bot":false})");
    CHECK(call(router, "DELETE", "/api/arena/sessions/" + Json::parse(idle.body)["id"].as_string()).status == 204);
    CHECK(Json::parse(call(router, "GET", "/api/arena/history").body)["sessions"].size() == 0);

    for (int i = 0; i < 3; ++i) {
      const auto res = call(router, "POST", "/api/arena/sessions",
                            R"({"scenario":"normal","seed":)" + std::to_string(11 + i) + R"(,"duration_s":60,"player":"p)" +
                                std::to_string(i) + R"("})");
      REQUIRE(res.status == 201);
      const std::string id = Json::parse(res.body)["id"].as_string();
      ids.push_back(id);
      const auto s = m.find(id);
      auto conn = std::make_shared<Conn>();
      s->attach(conn);
      s->advance(3.0);
      s->handle_message(R"({"type":"order","side":"buy","kind":"market","qty":4})");
      s->advance(10.0);
      s->handle_message(R"({"type":"control","action":"pause"})");
      s->handle_message(R"({"type":"control","action":"resume"})");
      s->handle_message(R"({"type":"order","side":"sell","kind":"market","qty":2})");
      s->advance(5.0);
      if (i == 1) s->handle_message(R"({"type":"control","action":"end"})");
      else CHECK(call(router, "DELETE", "/api/arena/sessions/" + id).status == 204);
    }
    const Json list = Json::parse(call(router, "GET", "/api/arena/history").body)["sessions"];
    REQUIRE(list.size() == 2);  // the oldest was dropped
    CHECK(list.at(0)["id"].as_string() == ids[2]);
    CHECK(list.at(1)["id"].as_string() == ids[1]);
    CHECK(list.at(1)["reason"].as_string() == "player");
    CHECK(list.at(1)["ranked"].as_bool());
    CHECK(list.at(0)["reason"].as_string() == "deleted");
    CHECK(!list.at(0)["ranked"].as_bool());
    CHECK(list.at(1)["actions"].as_number() == 5);
    CHECK(list.at(1)["replayable"].as_bool());
    CHECK(!list.at(1).contains("journal"));
    CHECK(call(router, "GET", "/api/arena/history/" + ids[0]).status == 404);
    CHECK(!std::filesystem::exists(dir / "arena" / "history" / (ids[0] + ".json")));

    const Json one = Json::parse(call(router, "GET", "/api/arena/history/" + ids[1]).body);
    CHECK(one["player"].as_string() == "p1");
    CHECK(one["seed"].as_number() == 12);
    const auto rr = call(router, "GET", "/api/arena/history/" + ids[1] + "/replay");
    REQUIRE(rr.status == 200);
    const Json rep = Json::parse(rr.body);
    CHECK(rep["verified"].as_bool());
    CHECK(rep["report"]["pnl"].as_number() == one["pnl"].as_number());
    CHECK(rep["config"]["seed"].as_number() == 12);
    CHECK(std::fabs(rep["end"]["t"].as_number() - 18.0) < 1e-9);
    // The ranked session's leaderboard entry links to its record.
    const Json board = Json::parse(call(router, "GET", "/api/arena/leaderboard").body)["entries"];
    REQUIRE(board.size() == 1);
    CHECK(board.at(0)["session"].as_string() == ids[1]);

    CHECK(call(router, "GET", "/api/arena/history/..%2Fleaderboard/replay").status == 404);
    CHECK(call(router, "GET", "/api/arena/history/nope").status == 404);
  }
  // A corrupt file is skipped; the records survive a restart.
  {
    std::ofstream(dir / "arena" / "history" / "broken.json") << "{\"format\":1,";
    ArenaManager m(dir, opt);
    net::Router router;
    m.register_routes(router);
    const Json list = Json::parse(call(router, "GET", "/api/arena/history").body)["sessions"];
    REQUIRE(list.size() == 2);
    CHECK(list.at(0)["id"].as_string() == ids[2]);
    CHECK(Json::parse(call(router, "GET", "/api/arena/history/" + ids[2] + "/replay").body)["verified"].as_bool());
    CHECK(call(router, "DELETE", "/api/arena/history/" + ids[2]).status == 204);
    CHECK(call(router, "DELETE", "/api/arena/history/" + ids[2]).status == 404);
    CHECK(Json::parse(call(router, "GET", "/api/arena/history").body)["sessions"].size() == 1);
  }
  std::filesystem::remove_all(dir);
}
