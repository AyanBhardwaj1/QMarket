#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "qm/app/arena.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/sim/market_simulator.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;
using net::Json;

namespace {

/// Records every frame it is sent.
class FakeConnection final : public net::WsConnection {
 public:
  bool send_text(std::string_view m) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (!open_) return false;
    frames_.emplace_back(m);
    return true;
  }
  void close(std::uint16_t code, std::string_view) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (open_) close_code_ = code;
    open_ = false;
  }
  bool is_open() const noexcept override {
    std::lock_guard<std::mutex> lk(mu_);
    return open_;
  }
  /// Parsed frames received since the previous take().
  std::vector<Json> take() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Json> out;
    for (std::size_t i = taken_; i < frames_.size(); ++i) out.push_back(Json::parse(frames_[i]));
    taken_ = frames_.size();
    return out;
  }
  std::vector<std::string> frames() const {
    std::lock_guard<std::mutex> lk(mu_);
    return frames_;
  }
  std::size_t count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return frames_.size();
  }
  int close_code() const {
    std::lock_guard<std::mutex> lk(mu_);
    return close_code_;
  }

 private:
  mutable std::mutex mu_;
  std::vector<std::string> frames_;
  std::size_t taken_ = 0;
  bool open_ = true;
  int close_code_ = 0;
};

ArenaConfig base_config(std::uint64_t seed = 42, bool bot = false, double duration = 300.0) {
  ArenaConfig c;
  c.scenario = ArenaScenario::Normal;
  c.seed = seed;
  c.duration_s = duration;
  c.bot = bot;
  c.player = "tester";
  return c;
}

struct Rig {
  std::shared_ptr<ArenaSession> s;
  std::shared_ptr<FakeConnection> conn = std::make_shared<FakeConnection>();
  std::shared_ptr<net::WsSession> socket;
  explicit Rig(const ArenaConfig& cfg) : s(std::make_shared<ArenaSession>("test", cfg)) { socket = s->attach(conn); }
  void send(const std::string& text) { s->handle_message(text); }
};

std::vector<Json> of_type(const std::vector<Json>& v, std::string_view type) {
  std::vector<Json> out;
  for (const Json& j : v)
    if (j["type"].is_string() && j["type"].as_string() == type) out.push_back(j);
  return out;
}

Json last_of(const std::vector<Json>& v, std::string_view type) {
  const auto all = of_type(v, type);
  return all.empty() ? Json() : all.back();
}

bool has_key(const Json& j, std::string_view key) {
  if (j.is_object()) {
    for (const auto& [k, v] : j.as_object())
      if (k == key || has_key(v, key)) return true;
  } else if (j.is_array()) {
    for (const Json& e : j.as_array())
      if (has_key(e, key)) return true;
  }
  return false;
}

/// Paths of null values, skipping the members that may legitimately be null.
void find_nulls(const Json& j, const std::string& path, std::vector<std::string>& out) {
  if (j.is_null()) {
    out.push_back(path);
  } else if (j.is_object()) {
    for (const auto& [k, v] : j.as_object())
      if (k != "client_id") find_nulls(v, path + "." + k, out);
  } else if (j.is_array()) {
    for (std::size_t i = 0; i < j.size(); ++i) find_nulls(j.at(i), path + "[" + std::to_string(i) + "]", out);
  }
}

std::string order_msg(const char* cid, const char* side, const char* kind, double price, double qty) {
  return Json::object({{"type", "order"}, {"client_id", cid}, {"side", side}, {"kind", kind}, {"price", price}, {"qty", qty}})
      .dump();
}

Json best(const Json& tick, const char* side) { return tick["book"][side].at(0); }

/// Advances in `step` increments until the session ends; returns every frame.
std::vector<Json> run_to_end(Rig& r, double step = 1.0) {
  std::vector<Json> all;
  for (int i = 0; i < 100000 && r.s->state() != ArenaState::Ended; ++i) {
    r.s->advance(step);
    for (auto& j : r.conn->take()) all.push_back(std::move(j));
  }
  return all;
}

std::filesystem::path temp_dir(const char* tag) {
  const auto p = std::filesystem::temp_directory_path() /
                 ("qm_arena_" + std::string(tag) + "_" + std::to_string(qm::Rng(std::random_device{}()).next() % 1000000007));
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

std::shared_ptr<net::WsSession> ws_connect(net::Router& router, const std::string& id,
                                           const std::shared_ptr<FakeConnection>& conn) {
  net::HttpRequest req;
  req.method = "GET";
  req.path = "/ws/arena/" + id;
  req.target = req.path;
  const net::WsAcceptor* acc = router.match_ws(req);
  if (!acc) return nullptr;
  return (*acc)(req, conn);
}

}  // namespace

TEST_CASE("app/arena/hello on connect, then ticks after advance") {
  Rig r(base_config(42, true));
  auto msgs = r.conn->take();
  REQUIRE(msgs.size() >= 2);
  const Json& hello = msgs[0];
  CHECK(hello["type"].as_string() == "hello");
  CHECK(hello["session"].as_string() == "test");
  CHECK(hello["state"].as_string() == "running");
  const Json& cfg = hello["config"];
  CHECK(cfg["scenario"].as_string() == "normal");
  CHECK_EQ(cfg["seed"].as_int(), 42);
  CHECK_NEAR(cfg["duration_s"].as_number(), 300.0, 0);
  CHECK_NEAR(cfg["tick_size"].as_number(), 0.01, 0);
  CHECK_NEAR(cfg["lot_shares"].as_number(), 100.0, 0);
  CHECK_NEAR(cfg["maker_rebate_ticks"].as_number(), 0.2, 0);
  CHECK_NEAR(cfg["taker_fee_ticks"].as_number(), 0.3, 0);
  CHECK_EQ(cfg["limits"]["max_position"].as_int(), 100);
  CHECK_EQ(cfg["limits"]["max_order_qty"].as_int(), 50);
  CHECK_EQ(cfg["limits"]["max_open_orders"].as_int(), 20);
  CHECK(msgs[1]["type"].as_string() == "tick");

  r.s->advance(1.0);
  msgs = r.conn->take();
  REQUIRE(msgs.size() == 1);
  const Json& tick = msgs[0];
  CHECK(tick["type"].as_string() == "tick");
  CHECK_NEAR(tick["t"].as_number(), 1.0, 1e-9);
  CHECK_NEAR(tick["remaining"].as_number(), 299.0, 1e-9);
  CHECK(tick["state"].as_string() == "running");
  CHECK_NEAR(tick["speed"].as_number(), 1.0, 0);
  CHECK(tick["seq"].as_int() >= 2);
  const Json& bids = tick["book"]["bids"];
  const Json& asks = tick["book"]["asks"];
  REQUIRE(bids.size() > 0 && asks.size() > 0);
  CHECK(bids.size() <= 10 && asks.size() <= 10);
  for (std::size_t i = 1; i < bids.size(); ++i) CHECK(bids.at(i).at(0).as_int() < bids.at(i - 1).at(0).as_int());
  for (std::size_t i = 1; i < asks.size(); ++i) CHECK(asks.at(i).at(0).as_int() > asks.at(i - 1).at(0).as_int());
  const double bb = bids.at(0).at(0).as_number(), ba = asks.at(0).at(0).as_number();
  CHECK(bb < ba);
  CHECK_NEAR(tick["mid"].as_number(), 0.5 * (bb + ba), 1e-9);
  // The tape carries the prints since the previous tick.
  std::size_t prints = 0;
  Json t_k = tick;
  for (int k = 1; k <= 5; ++k) {
    for (const Json& tr : t_k["last_trades"].as_array()) {
      REQUIRE(tr.size() == 4);
      CHECK(tr.at(0).as_number() >= k - 1.0 && tr.at(0).as_number() <= k);
      CHECK(std::abs(tr.at(1).as_int()) == 1);
      CHECK(tr.at(3).as_int() > 0);
      ++prints;
    }
    r.s->advance(1.0);
    t_k = last_of(r.conn->take(), "tick");
  }
  CHECK(prints > 0);
  const Json& you = tick["you"];
  CHECK_EQ(you["position"].as_int(), 0);
  CHECK_NEAR(you["pnl"].as_number(), 0.0, 0);
  CHECK(you["orders"].is_array());
  CHECK(tick["bot"].is_object());
  CHECK(tick["bot"].contains("position") && tick["bot"].contains("pnl") && tick["bot"].contains("bid") &&
        tick["bot"].contains("ask"));
  // The hidden value never leaves the server before the end.
  CHECK(!has_key(tick, "fair_value") && !has_key(tick, "fundamental"));
}

TEST_CASE("app/arena/limit order is acknowledged after the latency and rests") {
  Rig r(base_config());
  const Json tick = last_of(r.conn->take(), "tick");
  const double bid = best(tick, "bids").at(0).as_number();
  r.send(order_msg("c1", "buy", "limit", bid - 5, 3));
  CHECK(r.conn->take().empty());  // no immediate reply to a valid order
  r.s->advance(0.03);             // still travelling (50 ms)
  CHECK(of_type(r.conn->take(), "ack").empty());
  r.s->advance(0.05);
  const auto msgs = r.conn->take();
  const Json ack = last_of(msgs, "ack");
  REQUIRE(ack.is_object());
  CHECK(ack["client_id"].as_string() == "c1");
  CHECK(ack["status"].as_string() == "resting");
  CHECK_EQ(ack["filled"].as_int(), 0);
  const auto id = ack["order_id"].as_int();
  CHECK(id >= 1);
  const Json t2 = last_of(msgs, "tick");
  REQUIRE(t2["you"]["orders"].size() == 1);
  const Json& o = t2["you"]["orders"].at(0);
  CHECK_EQ(o["id"].as_int(), id);
  CHECK(o["client_id"].as_string() == "c1");
  CHECK(o["side"].as_string() == "buy");
  CHECK_NEAR(o["price"].as_number(), bid - 5, 0);
  CHECK_EQ(o["qty"].as_int(), 3);
  CHECK_EQ(o["filled"].as_int(), 0);
  // The order is visible in the book at its level.
  bool seen = false;
  for (const Json& lv : t2["book"]["bids"].as_array())
    if (lv.at(0).as_number() == bid - 5) seen = lv.at(1).as_int() >= 3;
  CHECK(seen);
}

TEST_CASE("app/arena/marketable orders fill as taker and pay the fee") {
  Rig r(base_config(7));
  Json tick = last_of(r.conn->take(), "tick");
  r.send(Json::object({{"type", "order"}, {"client_id", "m1"}, {"side", "buy"}, {"kind", "market"}, {"qty", 5}}).dump());
  r.s->advance(0.1);
  auto msgs = r.conn->take();
  const Json ack = last_of(msgs, "ack");
  REQUIRE(ack.is_object());
  CHECK(ack["status"].as_string() == "filled");
  CHECK_EQ(ack["filled"].as_int(), 5);
  const auto fills = of_type(msgs, "fill");
  REQUIRE(!fills.empty());
  std::int64_t q = 0;
  double notional = 0;
  for (const Json& f : fills) {
    CHECK(f["liquidity"].as_string() == "taker");
    CHECK(f["side"].as_string() == "buy");
    CHECK(f["client_id"].as_string() == "m1");
    CHECK_EQ(f["order_id"].as_int(), ack["order_id"].as_int());
    CHECK_NEAR(f["t"].as_number(), 0.05, 1e-9);
    q += f["qty"].as_int();
    notional += f["price"].as_number() * f["qty"].as_number();
  }
  CHECK_EQ(q, 5);
  // The ack precedes its fills.
  std::size_t ack_at = 0, first_fill = 0;
  for (std::size_t i = 0; i < msgs.size(); ++i) {
    if (msgs[i]["type"].as_string() == "ack") ack_at = i;
    if (msgs[i]["type"].as_string() == "fill" && first_fill == 0) first_fill = i;
  }
  CHECK(ack_at < first_fill);
  tick = last_of(msgs, "tick");
  const Json& you = tick["you"];
  CHECK_EQ(you["position"].as_int(), 5);
  CHECK_EQ(you["volume"].as_int(), 5);
  CHECK_NEAR(you["fees"].as_number(), 5 * 0.3, 1e-9);  // 0.3 ticks x 5 lots x (0.01 x 100)
  CHECK_NEAR(you["cash"].as_number(), -notional - 1.5, 1e-6);
  CHECK_NEAR(you["pnl"].as_number(), -notional - 1.5 + 5 * tick["mid"].as_number(), 0.011);

  // IOC that cannot trade: acknowledged as cancelled, remainder reported.
  const double bid = best(tick, "bids").at(0).as_number();
  r.send(order_msg("i1", "buy", "ioc", bid - 3, 4));
  r.s->advance(0.1);
  msgs = r.conn->take();
  const Json ack2 = last_of(msgs, "ack");
  CHECK(ack2["status"].as_string() == "cancelled");
  CHECK_EQ(ack2["filled"].as_int(), 0);
  const Json c = last_of(msgs, "cancelled");
  CHECK_EQ(c["order_id"].as_int(), ack2["order_id"].as_int());
  CHECK_EQ(c["qty"].as_int(), 4);

  // A limit buy through the ask fills what is there and rests the remainder.
  tick = last_of(msgs, "tick");
  const Json a0 = best(tick, "asks");
  const auto want = std::min<std::int64_t>(50, a0.at(1).as_int() + 3);
  r.send(order_msg("l1", "buy", "limit", a0.at(0).as_number(), static_cast<double>(want)));
  r.s->advance(0.1);
  msgs = r.conn->take();
  const Json ack3 = last_of(msgs, "ack");
  REQUIRE(ack3.is_object());
  const std::string st = ack3["status"].as_string();
  CHECK(st == "partial" || st == "filled");
  CHECK(ack3["filled"].as_int() > 0);
  // Every lot filled is reported in a fill; the remainder of a partial rests
  // (and may fill further as a maker before the tick).
  std::int64_t filled = 0;
  for (const Json& f : of_type(msgs, "fill"))
    if (f["order_id"].as_int() == ack3["order_id"].as_int()) filled += f["qty"].as_int();
  CHECK(filled >= ack3["filled"].as_int());
  const Json t3 = last_of(msgs, "tick");
  if (st == "partial" && filled < want) {
    REQUIRE(t3["you"]["orders"].size() == 1);
    CHECK_EQ(t3["you"]["orders"].at(0)["filled"].as_int(), filled);
    CHECK_EQ(t3["you"]["orders"].at(0)["qty"].as_int(), want);
  } else {
    CHECK(t3["you"]["orders"].size() == 0);
  }
}

TEST_CASE("app/arena/resting order is filled by background flow as maker and earns the rebate") {
  Rig r(base_config(11));
  Json tick = last_of(r.conn->take(), "tick");
  std::int64_t maker_qty = 0;
  int placed = 0;
  for (int step = 0; step < 300 && maker_qty == 0; ++step) {
    if (tick["you"]["orders"].size() == 0) {  // (re)join the best bid
      r.send(order_msg("j", "buy", "limit", best(tick, "bids").at(0).as_number(), 2));
      ++placed;
    }
    r.s->advance(1.0);
    const auto msgs = r.conn->take();
    for (const Json& f : of_type(msgs, "fill")) {
      CHECK(f["liquidity"].as_string() == "maker");
      maker_qty += f["qty"].as_int();
    }
    tick = last_of(msgs, "tick");
    if (maker_qty == 0 && tick["you"]["orders"].size() > 0) {
      // re-peg if the market moved away
      const Json& o = tick["you"]["orders"].at(0);
      if (o["price"].as_number() < best(tick, "bids").at(0).as_number() - 2) {
        r.send(Json::object({{"type", "cancel"}, {"order_id", o["id"]}}).dump());
        r.s->advance(0.1);
        tick = last_of(r.conn->take(), "tick");
      }
    }
  }
  REQUIRE(maker_qty > 0);
  CHECK(placed >= 1);
  CHECK_EQ(tick["you"]["position"].as_int(), maker_qty);
  CHECK_NEAR(tick["you"]["fees"].as_number(), -0.2 * static_cast<double>(maker_qty), 1e-9);  // a rebate
}

TEST_CASE("app/arena/cancel and cancel_all") {
  Rig r(base_config(5));
  const Json tick = last_of(r.conn->take(), "tick");
  const double bid = best(tick, "bids").at(0).as_number();
  for (int k = 0; k < 3; ++k) r.send(order_msg(("k" + std::to_string(k)).c_str(), "buy", "limit", bid - 10 - k, 1));
  r.s->advance(0.1);
  auto acks = of_type(r.conn->take(), "ack");
  REQUIRE(acks.size() == 3);
  const auto id0 = acks[0]["order_id"].as_int();
  r.send(Json::object({{"type", "cancel"}, {"order_id", id0}}).dump());
  r.s->advance(0.1);
  auto msgs = r.conn->take();
  auto cancels = of_type(msgs, "cancelled");
  REQUIRE(cancels.size() == 1);
  CHECK_EQ(cancels[0]["order_id"].as_int(), id0);
  CHECK_EQ(cancels[0]["qty"].as_int(), 1);
  CHECK(last_of(msgs, "tick")["you"]["orders"].size() == 2);

  // A second cancel of the same id is rejected up front.
  r.send(Json::object({{"type", "cancel"}, {"order_id", id0}}).dump());
  Json rej = last_of(r.conn->take(), "reject");
  CHECK(rej["reason"].as_string() == "unknown_order");
  r.send(R"({"type":"cancel","order_id":987654})");
  rej = last_of(r.conn->take(), "reject");
  CHECK(rej["reason"].as_string() == "unknown_order");

  r.send(R"({"type":"cancel_all"})");
  r.s->advance(0.1);
  msgs = r.conn->take();
  CHECK(of_type(msgs, "cancelled").size() == 2);
  CHECK(last_of(msgs, "tick")["you"]["orders"].size() == 0);
  CHECK(r.s->inspect([](const ArenaEngine& e) { return e.open_orders(); }) == 0);
}

TEST_CASE("app/arena/flatten cancels working orders and brings the position to zero") {
  Rig r(base_config(9));
  Json tick = last_of(r.conn->take(), "tick");
  r.send(Json::object({{"type", "order"}, {"side", "buy"}, {"kind", "market"}, {"qty", 30}}).dump());
  r.send(Json::object({{"type", "order"}, {"side", "buy"}, {"kind", "market"}, {"qty", 27}}).dump());
  r.send(order_msg("far", "sell", "limit", best(tick, "asks").at(0).as_number() + 25, 4));
  r.s->advance(0.2);
  tick = last_of(r.conn->take(), "tick");
  CHECK_EQ(tick["you"]["position"].as_int(), 57);
  CHECK(tick["you"]["orders"].size() == 1);
  r.send(R"({"type":"flatten","client_id":"flat"})");
  r.s->advance(0.2);
  const auto msgs = r.conn->take();
  CHECK(of_type(msgs, "cancelled").size() == 1);
  const Json ack = last_of(msgs, "ack");
  CHECK(ack["client_id"].as_string() == "flat");
  CHECK(ack["status"].as_string() == "filled");
  CHECK_EQ(ack["filled"].as_int(), 57);  // exempt from the 50-lot order size
  std::int64_t sold = 0;
  for (const Json& f : of_type(msgs, "fill")) {
    CHECK(f["side"].as_string() == "sell");
    sold += f["qty"].as_int();
  }
  CHECK_EQ(sold, 57);
  tick = last_of(msgs, "tick");
  CHECK_EQ(tick["you"]["position"].as_int(), 0);
  CHECK(tick["you"]["orders"].size() == 0);
  // Flat: P&L no longer depends on the mid.
  CHECK_NEAR(tick["you"]["pnl"].as_number(), tick["you"]["cash"].as_number(), 1e-9);
}

TEST_CASE("app/arena/pre-trade checks reject with the documented reasons") {
  Rig r(base_config(3));
  const Json tick = last_of(r.conn->take(), "tick");
  const double bid = best(tick, "bids").at(0).as_number();
  const double ask = best(tick, "asks").at(0).as_number();
  auto reason_of = [&](const std::string& msg) {
    r.send(msg);
    const Json rej = last_of(r.conn->take(), "reject");
    return rej.is_object() ? rej["reason"].as_string() : std::string("none");
  };
  CHECK(reason_of(order_msg("a", "buy", "limit", bid, 51)) == "order_size");
  CHECK(reason_of(order_msg("a", "buy", "limit", bid, 0)) == "order_size");
  CHECK(reason_of(order_msg("a", "buy", "limit", bid, -3)) == "order_size");
  CHECK(reason_of(R"({"type":"order","client_id":"a","side":"buy","kind":"limit","qty":1})") == "bad_price");
  CHECK(reason_of(order_msg("a", "buy", "limit", bid + 0.5, 1)) == "bad_price");
  CHECK(reason_of(order_msg("a", "buy", "limit", bid - 5000, 1)) == "bad_price");
  CHECK(reason_of(order_msg("a", "sell", "post_only", 1e300, 1)) == "bad_price");
  CHECK(reason_of(order_msg("a", "up", "limit", bid, 1)) == "bad_request");
  CHECK(reason_of(order_msg("a", "buy", "stop", bid, 1)) == "bad_request");
  CHECK(reason_of(order_msg("a", "buy", "limit", bid, 1.5)) == "bad_request");
  CHECK(reason_of(R"({"type":"order","side":"buy","kind":"limit","price":10000,"qty":"5"})") == "bad_request");
  CHECK(reason_of("{not json") == "bad_request");
  CHECK(reason_of("[1,2,3]") == "bad_request");
  CHECK(reason_of(R"({"client_id":"x"})") == "bad_request");
  CHECK(reason_of(R"({"type":"teleport"})") == "bad_request");
  CHECK(reason_of(R"({"type":"control","action":"rewind"})") == "bad_request");
  CHECK(reason_of(R"({"type":"cancel","order_id":"x"})") == "bad_request");
  CHECK(reason_of(std::string(9000, ' ')) == "bad_request");
  // The client id is echoed on rejects.
  r.send(order_msg("echo-me", "buy", "limit", bid, 99));
  CHECK(last_of(r.conn->take(), "reject")["client_id"].as_string() == "echo-me");

  // position_limit counts open orders that add exposure (pending ones too).
  r.send(order_msg("p1", "buy", "limit", bid - 30, 50));
  r.send(order_msg("p2", "buy", "limit", bid - 31, 50));
  CHECK(reason_of(order_msg("p3", "buy", "limit", bid - 32, 1)) == "position_limit");
  CHECK(reason_of(order_msg("p4", "buy", "market", 0, 1)) == "position_limit");
  CHECK(reason_of(order_msg("p5", "sell", "limit", ask + 30, 50)) == "none");  // the other side is fine

  // open_orders: at most 20 resting-capable orders.
  for (int k = 0; k < 17; ++k) CHECK(reason_of(order_msg("o", "sell", "limit", ask + 40 + k, 1)) == "none");
  CHECK(reason_of(order_msg("o21", "sell", "post_only", ask + 60, 1)) == "open_orders");

  // post_only_would_cross is decided by the venue on arrival.
  Rig r2(base_config(4));
  const Json t2 = last_of(r2.conn->take(), "tick");
  r2.send(order_msg("po", "buy", "post_only", best(t2, "asks").at(0).as_number() + 3, 1));
  CHECK(r2.conn->take().empty());
  r2.s->advance(0.1);
  const Json rej = last_of(r2.conn->take(), "reject");
  CHECK(rej["reason"].as_string() == "post_only_would_cross");
  CHECK(rej["client_id"].as_string() == "po");
  // A post-only order that does not cross rests.
  r2.send(order_msg("po2", "buy", "post_only", best(t2, "bids").at(0).as_number() - 2, 1));
  r2.s->advance(0.1);
  CHECK(last_of(r2.conn->take(), "ack")["status"].as_string() == "resting");

  // session_ended after the end.
  r2.send(R"({"type":"control","action":"end"})");
  r2.conn->take();
  r2.send(order_msg("late", "buy", "limit", 10000, 1));
  CHECK(last_of(r2.conn->take(), "reject")["reason"].as_string() == "session_ended");
  r2.send(R"({"type":"flatten"})");
  CHECK(last_of(r2.conn->take(), "reject")["reason"].as_string() == "session_ended");
}

TEST_CASE("app/arena/pause stops the clock; speed and resume") {
  Rig r(base_config());
  r.s->advance(2.0);
  r.conn->take();
  r.send(R"({"type":"control","action":"pause"})");
  Json tick = last_of(r.conn->take(), "tick");
  CHECK(tick["state"].as_string() == "paused");
  CHECK(r.s->state() == ArenaState::Paused);
  r.s->advance(5.0);
  r.s->pump(3.0);
  tick = last_of(r.conn->take(), "tick");
  CHECK_NEAR(tick["t"].as_number(), 2.0, 1e-9);
  CHECK_NEAR(r.s->t(), 2.0, 1e-9);
  CHECK(tick["state"].as_string() == "paused");

  r.send(R"({"type":"control","action":"speed","value":4})");
  CHECK_NEAR(last_of(r.conn->take(), "tick")["speed"].as_number(), 4.0, 0);
  r.send(R"({"type":"control","action":"speed","value":100})");
  CHECK(last_of(r.conn->take(), "reject")["reason"].as_string() == "bad_request");
  CHECK_NEAR(r.s->speed(), 4.0, 0);

  r.send(R"({"type":"control","action":"resume"})");
  CHECK(last_of(r.conn->take(), "tick")["state"].as_string() == "running");
  r.s->advance(1.0);
  CHECK_NEAR(last_of(r.conn->take(), "tick")["t"].as_number(), 3.0, 1e-9);
  // pump() converts wall time with the speed: 0.5 s x 4 = 2 simulated seconds.
  r.s->pump(0.5);
  CHECK_NEAR(r.s->t(), 5.0, 1e-9);
}

TEST_CASE("app/arena/session ends at its duration with a complete report") {
  ArenaConfig cfg = base_config(21, true, 60.0);
  Rig r(cfg);
  std::vector<Json> all = r.conn->take();
  r.s->advance(1.0);
  for (auto& j : r.conn->take()) all.push_back(std::move(j));
  r.send(Json::object({{"type", "order"}, {"client_id", "b"}, {"side", "buy"}, {"kind", "market"}, {"qty", 6}}).dump());
  Json tick = last_of(all, "tick");
  r.send(order_msg("s", "sell", "limit", best(tick, "asks").at(0).as_number(), 3));
  r.s->advance(10.0);
  for (auto& j : r.conn->take()) all.push_back(std::move(j));
  r.send(Json::object({{"type", "order"}, {"side", "sell"}, {"kind", "market"}, {"qty", 2}}).dump());
  for (auto& j : run_to_end(r, 1.0)) all.push_back(std::move(j));

  REQUIRE(r.s->state() == ArenaState::Ended);
  REQUIRE(all.size() >= 2);
  CHECK(all[all.size() - 1]["type"].as_string() == "end");
  CHECK(all[all.size() - 2]["type"].as_string() == "tick");
  CHECK(all[all.size() - 2]["state"].as_string() == "ended");
  CHECK_NEAR(all[all.size() - 2]["remaining"].as_number(), 0.0, 0);
  for (std::size_t i = 0; i + 1 < all.size(); ++i) {
    CHECK(!has_key(all[i], "fair_value"));
    CHECK(!has_key(all[i], "fundamental"));
  }
  const Json& rep = all.back()["report"];
  std::vector<std::string> nulls;
  find_nulls(rep, "report", nulls);
  for (const auto& p : nulls) std::fprintf(stderr, "      null at %s\n", p.c_str());
  CHECK(nulls.empty());
  for (const char* k : {"pnl", "fills", "volume", "maker_share", "edge_ticks", "max_abs_position", "max_drawdown"})
    CHECK(rep[k].is_number());
  CHECK(rep["fills"].as_int() >= 2);
  CHECK(rep["volume"].as_int() >= 8);
  CHECK(rep["maker_share"].as_number() >= 0.0 && rep["maker_share"].as_number() <= 1.0);
  CHECK(rep["max_drawdown"].as_number() >= 0.0);
  CHECK(rep["max_abs_position"].as_int() >= 6);
  for (const char* h : {"1", "5", "30"}) CHECK(rep["markouts"][h].is_number());
  CHECK(rep["bot"]["pnl"].is_number() && rep["bot"]["fills"].is_number());
  const Json& fv = rep["fair_value"];
  const Json& mid = rep["mid"];
  CHECK(fv["t"].size() == 61);
  CHECK(fv["value"].size() == fv["t"].size());
  CHECK(mid["t"].size() == fv["t"].size() && mid["value"].size() == fv["t"].size());
  CHECK_NEAR(fv["t"].at(60).as_number(), 60.0, 1e-9);
  // The revealed fair value tracks the mid (informed traders arbitrage it).
  double gap = 0;
  for (std::size_t i = 0; i < fv["value"].size(); ++i)
    gap = std::max(gap, std::fabs(fv["value"].at(i).as_number() - mid["value"].at(i).as_number()));
  CHECK(gap < 25.0);
  CHECK_EQ(rep["fills_list"].size(), static_cast<std::size_t>(rep["fills"].as_int()));
  for (const Json& f : rep["fills_list"].as_array()) {
    CHECK(f["side"].is_string() && f["price"].is_number() && f["qty"].is_number() && f["t"].is_number());
    CHECK(f["liquidity"].as_string() == "maker" || f["liquidity"].as_string() == "taker");
  }
  const Json& ins = rep["insights"];
  CHECK(ins.size() >= 3 && ins.size() <= 6);
  for (const Json& s : ins.as_array()) CHECK(s.is_string() && s.as_string().size() > 20);
  // The closing P&L matches the last tick.
  CHECK_NEAR(rep["pnl"].as_number(), all[all.size() - 2]["you"]["pnl"].as_number(), 1e-9);

  // After the end: the clock is frozen, the report is served, requests are refused.
  r.s->advance(5.0);
  CHECK(r.conn->take().empty());
  const Json info = r.s->info();
  CHECK(info["state"].as_string() == "ended");
  CHECK_NEAR(info["t"].as_number(), 60.0, 1e-9);
  CHECK(info["report"] == rep);
  const auto res = r.s->result();
  REQUIRE(res.has_value());
  CHECK(res->reason == EndReason::Completed);
  CHECK(res->ranked());
}

TEST_CASE("app/arena/report without fills still explains the session") {
  ArenaEngine e(base_config(8, true, 60.0));
  e.start();
  ArenaEngine::Outbox out;
  while (e.state() != ArenaState::Ended) e.advance(7.0, out);
  const Json& rep = e.report();
  CHECK_EQ(rep["fills"].as_int(), 0);
  CHECK_NEAR(rep["pnl"].as_number(), 0.0, 0);
  CHECK_NEAR(rep["edge_ticks"].as_number(), 0.0, 0);
  CHECK(rep["insights"].size() >= 3 && rep["insights"].size() <= 6);
  CHECK(!e.result().ranked());
  CHECK(e.simulator() == nullptr);  // the market is released once ended
}

TEST_CASE("app/arena/news scenario jumps the hidden value") {
  ArenaConfig cfg = base_config(77, false, 600.0);
  cfg.scenario = ArenaScenario::News;
  ArenaEngine e(cfg);
  e.start();
  ArenaEngine::Outbox out;
  while (e.state() != ArenaState::Ended) e.advance(5.0, out);
  CHECK(e.jumps() >= 3);  // ~10 expected in 600 s
  CHECK(e.max_jump() >= 3.0 && e.max_jump() <= 8.0);
  bool mentioned = false;
  for (const Json& s : e.report()["insights"].as_array()) mentioned = mentioned || s.as_string().find("jumped") != std::string::npos;
  CHECK(mentioned);
  // The revealed path shows a gap: some 1-second change of at least 3 ticks.
  const Json& fv = e.report()["fair_value"]["value"];
  double biggest = 0;
  for (std::size_t i = 1; i < fv.size(); ++i) biggest = std::max(biggest, std::fabs(fv.at(i).as_number() - fv.at(i - 1).as_number()));
  CHECK(biggest >= 3.0);

  ArenaEngine calm(base_config(77, false, 600.0));
  calm.start();
  while (calm.state() != ArenaState::Ended) calm.advance(5.0, out);
  CHECK_EQ(calm.jumps(), 0u);

  // Simulator level: jumps only exist when enabled.
  sim::MarketSimConfig sc;
  sc.seed = 5;
  sc.jump_rate = 0.5;
  sim::MarketSimulator s(sc);
  s.advance_to(200.0);
  const auto njump = s.counters().events[static_cast<int>(sim::FlowEvent::Jump)];
  CHECK(njump > 50 && njump < 160);  // Poisson(100)
  CHECK(std::fabs(s.last_jump()) >= 3.0 && std::fabs(s.last_jump()) <= 8.0);
  sim::MarketSimConfig plain;
  plain.seed = 5;
  sim::MarketSimulator p(plain);
  p.advance_to(200.0);
  CHECK_EQ(p.counters().events[static_cast<int>(sim::FlowEvent::Jump)], 0u);
  CHECK_NEAR(p.last_jump(), 0.0, 0);
}

namespace {

/// A scripted game: orders at fixed times, advancing in 0.25 s steps.
std::string scripted_report(std::uint64_t seed) {
  ArenaConfig cfg = base_config(seed, true, 90.0);
  cfg.scenario = ArenaScenario::Volatile;
  Rig r(cfg);
  r.conn->take();
  int step = 0;
  Json tick;
  while (r.s->state() != ArenaState::Ended) {
    if (step == 4) r.send(Json::object({{"type", "order"}, {"side", "buy"}, {"kind", "market"}, {"qty", 10}}).dump());
    if (step == 40 && tick.is_object())
      r.send(order_msg("q", "sell", "limit", best(tick, "asks").at(0).as_number(), 5));
    if (step == 120) r.send(R"({"type":"flatten"})");
    if (step == 200 && tick.is_object())
      r.send(order_msg("q2", "buy", "post_only", best(tick, "bids").at(0).as_number(), 8));
    r.s->advance(0.25);
    const Json t = last_of(r.conn->take(), "tick");
    if (t.is_object()) tick = t;
    ++step;
  }
  const auto frames = r.conn->frames();
  return frames.back();
}

}  // namespace

TEST_CASE("app/arena/same seed and actions give identical reports") {
  const std::string a = scripted_report(1234);
  const std::string b = scripted_report(1234);
  const std::string c = scripted_report(1235);
  CHECK(a == b);
  CHECK(a != c);
  CHECK(a.find("\"type\":\"end\"") != std::string::npos);

  // With no player input the market does not depend on how the clock is chunked.
  auto run = [](double step) {
    ArenaEngine e(base_config(99, true, 120.0));
    e.start();
    ArenaEngine::Outbox out;
    while (e.state() != ArenaState::Ended) e.advance(step, out);
    return e.report().dump();
  };
  CHECK(run(0.1) == run(120.0));
  CHECK(run(0.1) == run(0.7));
}

TEST_CASE("app/arena/bot quotes in the book and trades") {
  ArenaEngine e(base_config(1000, true, 300.0));
  e.start();
  ArenaEngine::Outbox out;
  int two_sided = 0, ticks = 0;
  while (e.state() != ArenaState::Ended) {
    out.clear();
    e.advance(1.0, out);
    for (const auto& m : out) {
      const Json j = Json::parse(m);
      if (j["type"].as_string() != "tick" || !j["bot"].is_object()) continue;
      ++ticks;
      const Json& b = j["bot"];
      if (b["bid"].is_number() && b["ask"].is_number()) {
        ++two_sided;
        CHECK(b["bid"].as_number() < b["ask"].as_number());
      }
      CHECK(std::llabs(b["position"].as_int()) <= 32);
    }
  }
  CHECK(ticks >= 299);
  CHECK(two_sided > ticks / 2);
  const Json& bot = e.report()["bot"];
  CHECK(bot["fills"].as_int() > 50);
  CHECK(std::fabs(bot["pnl"].as_number()) < 5000.0);
}

TEST_CASE("app/arena/a new connection replaces the old one; closing pauses") {
  auto s = std::make_shared<ArenaSession>("swap", base_config());
  auto a = std::make_shared<FakeConnection>();
  auto b = std::make_shared<FakeConnection>();
  auto sock_a = s->attach(a);
  s->advance(1.0);
  auto sock_b = s->attach(b);
  CHECK(!a->is_open());
  CHECK_EQ(a->close_code(), static_cast<int>(ArenaSession::kReplacedCloseCode));
  auto mb = b->take();
  REQUIRE(!mb.empty());
  CHECK(mb[0]["type"].as_string() == "hello");
  // Frames from the replaced connection are ignored.
  sock_a->on_message(R"({"type":"control","action":"pause"})");
  CHECK(s->state() == ArenaState::Running);
  sock_a->on_close();
  CHECK(s->state() == ArenaState::Running);
  // The active connection closing pauses the clock; the next attach resumes it.
  sock_b->on_close();
  CHECK(s->state() == ArenaState::Paused);
  CHECK(!s->attached());
  s->advance(3.0);
  CHECK_NEAR(s->t(), 1.0, 1e-9);
  auto c = std::make_shared<FakeConnection>();
  auto sock_c = s->attach(c);
  CHECK(s->state() == ArenaState::Running);
  sock_c->on_message(R"({"type":"control","action":"pause"})");
  CHECK(s->state() == ArenaState::Paused);
  // An explicit pause survives a reconnect.
  sock_c->on_close();
  auto d = std::make_shared<FakeConnection>();
  s->attach(d);
  CHECK(s->state() == ArenaState::Paused);
  s->end(EndReason::Deleted);
  // Attaching to an ended session sends hello and the report.
  auto e = std::make_shared<FakeConnection>();
  s->attach(e);
  const auto me = e->take();
  REQUIRE(me.size() == 2);
  CHECK(me[0]["state"].as_string() == "ended");
  CHECK(me[1]["type"].as_string() == "end");
}

TEST_CASE("app/arena/malformed messages never crash the session") {
  Rig r(base_config(13));
  qm::Rng rng(2024);
  const std::string alphabet = "{}[]\":,0123456789.eE+-truefalsnl typeordercancelcontrolbuysellqtyprice\\u";
  const char* templates[] = {
      R"({"type":"order","side":"buy","kind":"limit","price":%s,"qty":%s})",
      R"({"type":"cancel","order_id":%s})",
      R"({"type":"control","action":"speed","value":%s})",
      R"({"type":"order","side":%s,"kind":%s,"qty":1,"price":10000})",
  };
  const char* values[] = {"null", "true", "\"x\"", "[]", "{}", "-1", "0", "1e309", "-0", "9007199254740993",
                          "1.0000001", "\"buy\"", "\"market\"", "[1,2]", "{\"a\":1}"};
  for (int i = 0; i < 1500; ++i) {
    std::string msg;
    if (i % 3 == 0) {
      const auto n = 1 + rng.below(60);
      for (std::uint64_t k = 0; k < n; ++k) msg.push_back(alphabet[rng.below(alphabet.size())]);
    } else {
      char buf[256];
      const char* t = templates[rng.below(4)];
      std::snprintf(buf, sizeof buf, t, values[rng.below(15)], values[rng.below(15)]);
      msg = buf;
    }
    r.send(msg);
    for (const Json& j : r.conn->take()) {
      if (j["type"].as_string() == "reject") {
        const std::string why = j["reason"].as_string();
        CHECK(why == "bad_request" || why == "bad_price" || why == "order_size" || why == "unknown_order" ||
              why == "position_limit" || why == "open_orders");
      }
    }
    if (i % 100 == 0) r.s->advance(0.5);
  }
  r.s->advance(1.0);
  CHECK(r.s->state() == ArenaState::Running || r.s->state() == ArenaState::Paused);
  CHECK(!of_type(r.conn->take(), "tick").empty());
}

TEST_CASE("app/arena/REST endpoints through the router") {
  const auto dir = temp_dir("rest");
  {
    ArenaOptions opt;
    opt.max_sessions = 2;
    opt.background_threads = false;
    ArenaManager m(dir, opt);
    net::Router router;
    m.register_routes(router);

    auto res = call(router, "POST", "/api/arena/sessions",
                    R"({"scenario":"calm","seed":123,"duration_s":120,"speed":2,"bot":false,"player":"ann"})");
    REQUIRE(res.status == 201);
    Json body = Json::parse(res.body);
    const std::string id = body["id"].as_string();
    CHECK(id.size() == 12);
    CHECK(id.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(body["ws"].as_string() == "/ws/arena/" + id);
    CHECK(body["config"]["scenario"].as_string() == "calm");
    CHECK_EQ(body["config"]["seed"].as_int(), 123);
    CHECK_NEAR(body["config"]["duration_s"].as_number(), 120.0, 0);
    CHECK_EQ(body["config"]["limits"]["max_open_orders"].as_int(), 20);

    res = call(router, "GET", "/api/arena/sessions/" + id);
    REQUIRE(res.status == 200);
    body = Json::parse(res.body);
    CHECK(body["id"].as_string() == id);
    CHECK(body["state"].as_string() == "waiting");
    CHECK_NEAR(body["t"].as_number(), 0.0, 0);
    CHECK(body["report"].is_null());
    CHECK(call(router, "GET", "/api/arena/sessions/ffffffffffff").status == 404);

    // A random seed is assigned when none is given.
    res = call(router, "POST", "/api/arena/sessions", R"({"bot":false})");
    REQUIRE(res.status == 201);
    const Json b2 = Json::parse(res.body);
    CHECK(b2["config"]["seed"].as_number() >= 1);
    CHECK(b2["config"]["scenario"].as_string() == "normal");
    // The limit counts sessions that have not ended.
    res = call(router, "POST", "/api/arena/sessions", R"({"bot":false})");
    CHECK(res.status == 409);
    CHECK(Json::parse(res.body)["error"]["code"].as_string() == "conflict");
    CHECK(call(router, "DELETE", "/api/arena/sessions/" + b2["id"].as_string()).status == 204);
    CHECK(call(router, "POST", "/api/arena/sessions", R"({"bot":false})").status == 201);
    CHECK_EQ(m.active_sessions(), 2u);

    CHECK(call(router, "DELETE", "/api/arena/sessions/" + id).status == 204);
    CHECK(call(router, "DELETE", "/api/arena/sessions/" + id).status == 204);  // idempotent
    CHECK(call(router, "DELETE", "/api/arena/sessions/000000000000").status == 404);
    body = Json::parse(call(router, "GET", "/api/arena/sessions/" + id).body);
    CHECK(body["state"].as_string() == "ended");
    CHECK(body["report"].is_object());

    res = call(router, "GET", "/api/arena/leaderboard");
    CHECK(res.status == 200);
    CHECK(Json::parse(res.body)["entries"].is_array());

    auto code = [&](const std::string& b) {
      const auto r = call(router, "POST", "/api/arena/sessions", b);
      return std::make_pair(r.status, r.status >= 400 ? Json::parse(r.body)["error"]["message"].as_string() : "");
    };
    auto [s1, m1] = code(R"({"scenario":"bogus"})");
    CHECK(s1 == 422);
    CHECK(m1.find("scenario") != std::string::npos);
    auto [s2, m2] = code(R"({"duration_s":30})");
    CHECK(s2 == 422);
    CHECK(m2.find("duration_s") != std::string::npos);
    CHECK(code(R"({"duration_s":3601})").first == 422);
    auto [s3, m3] = code(R"({"speed":0.1})");
    CHECK(s3 == 422);
    CHECK(m3.find("speed") != std::string::npos);
    CHECK(code(R"({"speed":21})").first == 422);
    auto [s4, m4] = code(R"({"seed":"abc"})");
    CHECK(s4 == 400);
    CHECK(m4.find("seed") != std::string::npos);
    CHECK(code(R"({"seed":1.5})").first == 400);
    CHECK(code(R"({"seed":-1})").first == 422);
    CHECK(code(R"({"bot":"yes"})").first == 400);
    CHECK(code(R"({"duration_s":"long"})").first == 400);
    CHECK(code(R"({"player":7})").first == 400);
    CHECK(code("{oops").first == 400);
    CHECK(code("[1]").first == 400);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("app/arena/leaderboard persists across managers") {
  const auto dir = temp_dir("board");
  ArenaOptions opt;
  opt.background_threads = false;
  double pnl = 0;
  {
    ArenaManager m(dir, opt);
    net::Router router;
    m.register_routes(router);
    const auto res = call(router, "POST", "/api/arena/sessions",
                          R"({"scenario":"news","seed":4242,"duration_s":60,"bot":false,"player":"  Ada <script>alert(1)</script> Lovelace the Great "})");
    REQUIRE(res.status == 201);
    const std::string id = Json::parse(res.body)["id"].as_string();
    auto conn = std::make_shared<FakeConnection>();
    auto sock = ws_connect(router, id, conn);
    REQUIRE(sock != nullptr);
    CHECK(conn->take().at(0)["type"].as_string() == "hello");
    CHECK(ws_connect(router, "nope", std::make_shared<FakeConnection>()) == nullptr);
    sock->on_message(R"({"type":"order","side":"buy","kind":"market","qty":3})");
    m.find(id)->advance(2.0);
    sock->on_message(R"({"type":"control","action":"end"})");
    const auto end = last_of(conn->take(), "end");
    REQUIRE(end.is_object());
    pnl = end["report"]["pnl"].as_number();
    const Json board = Json::parse(call(router, "GET", "/api/arena/leaderboard").body);
    REQUIRE(board["entries"].size() == 1);
    // A deleted session is not ranked.
    const auto r2 = call(router, "POST", "/api/arena/sessions", R"({"seed":1,"duration_s":60,"bot":false})");
    const std::string id2 = Json::parse(r2.body)["id"].as_string();
    m.find(id2)->handle_message(R"({"type":"order","side":"buy","kind":"market","qty":3})");
    CHECK(call(router, "DELETE", "/api/arena/sessions/" + id2).status == 204);
    CHECK(Json::parse(call(router, "GET", "/api/arena/leaderboard").body)["entries"].size() == 1);
  }
  CHECK(std::filesystem::exists(dir / "arena" / "leaderboard.json"));
  // No temporary files left behind: the board, and the history folder holding
  // one <id>.json per recorded session.
  for (const auto& f : std::filesystem::directory_iterator(dir / "arena"))
    CHECK((f.path().filename() == "leaderboard.json" || (f.path().filename() == "history" && f.is_directory())));
  for (const auto& f : std::filesystem::directory_iterator(dir / "arena" / "history"))
    CHECK(f.path().extension() == ".json");
  {
    ArenaManager m(dir, opt);
    net::Router router;
    m.register_routes(router);
    const Json board = Json::parse(call(router, "GET", "/api/arena/leaderboard").body);
    REQUIRE(board["entries"].size() == 1);
    const Json& e = board["entries"].at(0);
    CHECK(e["player"].as_string() == "Ada scriptalert1script L");  // sanitised, 24 characters
    CHECK(e["player"].as_string().size() <= 24);
    CHECK(e["scenario"].as_string() == "news");
    CHECK_NEAR(e["pnl"].as_number(), pnl, 1e-9);
    CHECK(e["fills"].as_int() >= 1);
    CHECK(e["markout_5s"].is_number());
    CHECK_EQ(e["seed"].as_int(), 4242);
    const std::string ts = e["ended_at"].as_string();
    CHECK(ts.size() == 20 && ts[4] == '-' && ts[10] == 'T' && ts[19] == 'Z');
  }
  // Ordering and the 50-entry cap.
  {
    ArenaLeaderboard b(dir / "arena" / "leaderboard.json");
    for (int i = 0; i < 60; ++i) {
      LeaderboardEntry e;
      e.player = "p" + std::to_string(i);
      e.scenario = "normal";
      e.pnl = (i % 2 ? 1.0 : -1.0) * i;
      e.fills = 1;
      e.ended_at = "2026-01-01T00:00:00Z";
      CHECK(b.add(e));
    }
    const auto es = b.entries();
    CHECK_EQ(es.size(), ArenaLeaderboard::kMaxEntries);
    for (std::size_t i = 1; i < es.size(); ++i) CHECK(es[i - 1].pnl >= es[i].pnl);
    CHECK_NEAR(es.front().pnl, 59.0, 0);
  }
  CHECK_EQ(ArenaLeaderboard(dir / "arena" / "leaderboard.json").entries().size(), ArenaLeaderboard::kMaxEntries);
  // A corrupt file starts an empty board.
  {
    std::FILE* f = std::fopen((dir / "arena" / "leaderboard.json").string().c_str(), "wb");
    REQUIRE(f != nullptr);
    std::fputs("{\"entries\": [ {\"player\": ", f);
    std::fclose(f);
    CHECK(ArenaLeaderboard(dir / "arena" / "leaderboard.json").entries().empty());
  }
  CHECK(sanitize_player_name("") == "anon");
  CHECK(sanitize_player_name("   ") == "anon");
  CHECK(sanitize_player_name("\xC3\xA9t\xC3\xA9 trader") == "t trader");
  std::filesystem::remove_all(dir);
}

TEST_CASE("app/arena/reaping ends idle sessions and forgets ended ones") {
  const auto dir = temp_dir("reap");
  ArenaOptions opt;
  opt.background_threads = false;
  opt.idle_reap_s = 0.0;
  opt.ended_reap_s = 0.0;
  {
    ArenaManager m(dir, opt);
    ArenaManager keep(dir, [] {
      ArenaOptions o;
      o.background_threads = false;
      return o;
    }());
    const auto idle = m.create(Json::parse(R"({"bot":false,"seed":3})"));
    const auto live = m.create(Json::parse(R"({"bot":false,"seed":4})"));
    auto conn = std::make_shared<FakeConnection>();
    live->attach(conn);
    m.reap();
    CHECK(idle->state() == ArenaState::Ended);
    CHECK(idle->result()->reason == EndReason::Abandoned);
    CHECK(!idle->result()->ranked());
    CHECK(live->state() == ArenaState::Running);  // attached: not idle
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    m.reap();
    CHECK(m.find(idle->id()) == nullptr);
    CHECK(m.find(live->id()) != nullptr);
    m.pump(0.5);  // a scheduler round advances the attached session
    CHECK_NEAR(live->t(), 0.5, 1e-9);
    CHECK(Json::parse(keep.leaderboard_json().dump())["entries"].size() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("app/arena/background scheduler runs sessions and shuts down cleanly") {
  const auto dir = temp_dir("threads");
  auto conn = std::make_shared<FakeConnection>();
  {
    ArenaOptions opt;
    opt.background_threads = true;
    opt.tick_hz = 50.0;
    ArenaManager m(dir, opt);
    net::Router router;
    m.register_routes(router);
    const auto res = call(router, "POST", "/api/arena/sessions", R"({"seed":5,"duration_s":600,"speed":20,"bot":true})");
    REQUIRE(res.status == 201);
    const std::string id = Json::parse(res.body)["id"].as_string();
    auto sock = ws_connect(router, id, conn);
    REQUIRE(sock != nullptr);
    // Client traffic from this thread while the scheduler advances the market.
    std::atomic<bool> stop{false};
    std::thread client([&] {
      int k = 0;
      while (!stop.load()) {
        sock->on_message(k % 3 == 0 ? R"({"type":"order","side":"buy","kind":"market","qty":1})"
                                    : (k % 3 == 1 ? R"({"type":"order","side":"sell","kind":"market","qty":1})"
                                                  : R"({"type":"cancel_all"})"));
        (void)call(router, "GET", "/api/arena/sessions/" + id);
        ++k;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop = true;
    client.join();
    const auto s = m.find(id);
    REQUIRE(s != nullptr);
    CHECK(s->t() > 1.0);  // ~6 simulated seconds at 20x
    CHECK(s->state() == ArenaState::Running);
    m.shutdown();
    CHECK(s->state() == ArenaState::Ended);
    CHECK(s->result()->reason == EndReason::Shutdown);
    m.shutdown();  // idempotent
    CHECK(call(router, "POST", "/api/arena/sessions", "{}").status == 409);
    CHECK(ws_connect(router, id, std::make_shared<FakeConnection>()) == nullptr);
  }
  const auto msgs = conn->take();
  CHECK(of_type(msgs, "tick").size() > 5);
  CHECK(!of_type(msgs, "fill").empty());
  REQUIRE(!msgs.empty());
  CHECK(msgs.back()["type"].as_string() == "end");
  CHECK(!conn->is_open());
  // Ticks arrive in order.
  std::int64_t prev = 0;
  for (const Json& t : of_type(msgs, "tick")) {
    CHECK(t["seq"].as_int() > prev);
    prev = t["seq"].as_int();
  }
  std::filesystem::remove_all(dir);
}
