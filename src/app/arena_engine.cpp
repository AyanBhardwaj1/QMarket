#include "qm/app/arena_engine.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace qm::app {

using net::Json;

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kTimeEps = 1e-9;
constexpr double kCalibrationSeconds = 1800.0;
constexpr std::uint64_t kCalibrationSeed = 0xCA11B4A7E0000000ULL;

double round_to(double x, double scale) { return std::isfinite(x) ? std::round(x * scale) / scale : 0.0; }
double r2(double x) { return round_to(x, 100.0); }
double r3(double x) { return round_to(x, 1000.0); }
double r4(double x) { return round_to(x, 10000.0); }

const char* side_name(Side s) noexcept { return s == Side::Buy ? "buy" : "sell"; }

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// 64-bit FNV-1a (Fowler, Noll and Vo).
struct Fnv1a {
  std::uint64_t h = 0xcbf29ce484222325ULL;
  void bytes(const void* p, std::size_t n) {
    const auto* c = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ c[i]) * 0x100000001b3ULL;
  }
  void u64(std::uint64_t x) { bytes(&x, sizeof x); }
  void i64(std::int64_t x) { u64(static_cast<std::uint64_t>(x)); }
  void f64(double x) { u64(std::bit_cast<std::uint64_t>(x)); }
};

}  // namespace

// ----------------------------------------------------------------- names
std::optional<ArenaScenario> parse_scenario(std::string_view s) noexcept {
  if (s == "calm") return ArenaScenario::Calm;
  if (s == "normal") return ArenaScenario::Normal;
  if (s == "volatile") return ArenaScenario::Volatile;
  if (s == "news") return ArenaScenario::News;
  return std::nullopt;
}

const char* scenario_name(ArenaScenario s) noexcept {
  switch (s) {
    case ArenaScenario::Calm: return "calm";
    case ArenaScenario::Normal: return "normal";
    case ArenaScenario::Volatile: return "volatile";
    case ArenaScenario::News: return "news";
  }
  return "normal";
}

const char* state_name(ArenaState s) noexcept {
  switch (s) {
    case ArenaState::Waiting: return "waiting";
    case ArenaState::Running: return "running";
    case ArenaState::Paused: return "paused";
    case ArenaState::Ended: return "ended";
  }
  return "ended";
}

const char* end_reason_name(EndReason r) noexcept {
  switch (r) {
    case EndReason::Completed: return "completed";
    case EndReason::Player: return "player";
    case EndReason::Deleted: return "deleted";
    case EndReason::Abandoned: return "abandoned";
    case EndReason::Shutdown: return "shutdown";
  }
  return "completed";
}

sim::MarketSimConfig scenario_config(ArenaScenario s, std::uint64_t seed) {
  sim::MarketSimConfig c;
  c.seed = seed;
  // A +-4096-tick band and 32k order slots are ample for an hour of play
  // (the price wanders ~100 ticks, a few hundred orders rest) and keep a
  // session's book at ~3 MB instead of ~12 MB.
  c.num_ticks = std::size_t{1} << 13;
  c.max_orders = std::size_t{1} << 15;
  switch (s) {
    case ArenaScenario::Calm:
      c.fundamental_vol = 0.6;
      c.informed_intensity = 1.5;
      break;
    case ArenaScenario::Normal:
      break;
    case ArenaScenario::Volatile:
      c.fundamental_vol = 2.0;
      c.informed_intensity = 5.0;
      c.flow.mu[0] = c.flow.mu[1] = 0.8;
      c.market_size_mean = 4.0;
      break;
    case ArenaScenario::News:
      c.jump_rate = 1.0 / 60.0;
      c.jump_min = 3.0;
      c.jump_max = 8.0;
      break;
  }
  return c;
}

std::shared_ptr<const ArenaBotModel> scenario_bot_model(ArenaScenario s) {
  static std::mutex mu;
  static std::shared_ptr<const ArenaBotModel> cache[4];
  const auto i = static_cast<std::size_t>(s);
  std::lock_guard<std::mutex> lk(mu);
  if (!cache[i])
    cache[i] = std::make_shared<const ArenaBotModel>(
        calibrate_bot_model(scenario_config(s, kCalibrationSeed + i), kCalibrationSeconds));
  return cache[i];
}

// ------------------------------------------------------------ construction
ArenaEngine::ArenaEngine(const ArenaConfig& cfg) : cfg_(cfg), speed_(cfg.speed) {
  if (!(cfg_.duration_s > 0) || !std::isfinite(cfg_.duration_s))
    throw std::invalid_argument("ArenaEngine: duration_s must be positive");
  if (!(cfg_.latency_s >= 0) || !(cfg_.warmup_s >= 0) || !(cfg_.tick_size > 0) || !(cfg_.lot_shares > 0))
    throw std::invalid_argument("ArenaEngine: bad market conventions");
  sim_ = std::make_unique<sim::MarketSimulator>(scenario_config(cfg_.scenario, cfg_.seed));
  last_mid_ = static_cast<double>(sim_->config().initial_mid);
  while (sim_->peek_next_time() <= cfg_.warmup_s) sim_->step();
  sim_->set_observer(this);
  if (cfg_.bot) bot_ = std::make_unique<ArenaBot>(scenario_bot_model(cfg_.scenario), cfg_.bot_params, kBotIdBase);
  after_event();
  fv_start_ = sim_->fundamental();
  mid_start_ = mark_mid();
  sample(0.0);
  next_sample_ = 1.0;
  next_bot_ = 0.0;
}

ArenaEngine::~ArenaEngine() {
  if (sim_) sim_->set_observer(nullptr);
}

// ---------------------------------------------------------------- queries
double ArenaEngine::mark_mid() const noexcept {
  if (sim_) {
    const auto& b = sim_->book();
    if (b.has_bid() && b.has_ask()) return b.mid();
  }
  return last_mid_;
}

double ArenaEngine::remaining() const noexcept {
  return state_ == ArenaState::Ended ? 0.0 : std::max(0.0, cfg_.duration_s - t_);
}

double ArenaEngine::pnl() const { return player_.value(mark_mid()) * scale(); }

double ArenaEngine::bot_pnl() const { return bot_acct_.value(mark_mid()) * scale(); }

ArenaResult ArenaEngine::result() const {
  ArenaResult r;
  r.player = cfg_.player;
  r.t = t_;
  r.scenario = cfg_.scenario;
  r.seed = cfg_.seed;
  r.pnl = r2(pnl());
  r.fills = player_.fills;
  r.markout_5s = player_.markout_qty[1] > 0 ? r4(player_.markout_sum[1] / player_.markout_qty[1]) : 0.0;
  r.reason = end_reason_.value_or(EndReason::Completed);
  r.forked = !cfg_.forked_from.empty();
  return r;
}

Qty ArenaEngine::open_qty(Side s) const {
  Qty q = 0;
  for (const auto& [id, o] : orders_)
    if (o.side == s) q += o.qty - o.filled;
  return q;
}

int ArenaEngine::open_resting_capable() const {
  int n = 0;
  for (const auto& [id, o] : orders_)
    if (o.kind == Kind::Limit || o.kind == Kind::PostOnly) ++n;
  return n;
}

Json ArenaEngine::config_json() const {
  Json limits = Json::object({{"max_position", cfg_.limits.max_position},
                              {"max_order_qty", cfg_.limits.max_order_qty},
                              {"max_open_orders", cfg_.limits.max_open_orders}});
  Json j = Json::object({{"scenario", scenario_name(cfg_.scenario)},
                         {"seed", static_cast<double>(cfg_.seed)},
                         {"duration_s", cfg_.duration_s},
                         {"tick_size", cfg_.tick_size},
                         {"lot_shares", cfg_.lot_shares},
                         {"maker_rebate_ticks", cfg_.maker_rebate_ticks},
                         {"taker_fee_ticks", cfg_.taker_fee_ticks},
                         {"limits", std::move(limits)}});
  if (!cfg_.forked_from.empty()) {
    j["forked_from"] = cfg_.forked_from;
    j["forked_at"] = cfg_.forked_at;
  }
  return j;
}

// -------------------------------------------------------------- lifecycle
void ArenaEngine::start() {
  if (state_ == ArenaState::Waiting || state_ == ArenaState::Paused) state_ = ArenaState::Running;
}

void ArenaEngine::pause() {
  if (state_ == ArenaState::Running) state_ = ArenaState::Paused;
}

void ArenaEngine::advance(double sim_dt, Outbox& out) {
  if (!(sim_dt > 0)) sim_dt = 0.0;  // also maps NaN to 0
  advance_to(t_ + sim_dt, out);
}

void ArenaEngine::advance_to(double T, Outbox& out) {
  if (state_ != ArenaState::Running || !sim_) return;
  if (!(T > t_)) T = t_;  // also maps NaN to the current time
  event_out_ = &out;
  const double target = std::min(cfg_.duration_s, T);
  run_until(target, out);
  t_ = target;
  if (t_ >= cfg_.duration_s - kTimeEps) {
    t_ = cfg_.duration_s;
    finish(EndReason::Completed, out);
  } else {
    out.push_back(tick_message());
  }
  event_out_ = nullptr;
}

void ArenaEngine::end(EndReason why, Outbox& out) {
  event_out_ = &out;
  finish(why, out);
  event_out_ = nullptr;
}

void ArenaEngine::finish(EndReason why, Outbox& out) {
  if (state_ == ArenaState::Ended) return;
  // Requests still travelling to the venue never arrive.
  for (const Action& a : actions_)
    if (a.type == ActionType::PlayerNew) reject(a.client_id, "session_ended", out);
  actions_.clear();
  player_actions_ = 0;
  state_ = ArenaState::Ended;
  end_reason_ = why;
  if (path_t_.empty() || path_t_.back() < t_ - kTimeEps) sample(t_);
  final_tick_ = tick_message();  // closing book and account
  out.push_back(final_tick_);
  report_ = build_report();
  end_message_ = Json::object({{"type", "end"}, {"report", report_}}).dump();
  out.push_back(end_message_);
  // The report is all that is needed from here on: release the market.
  last_mid_ = mark_mid();
  sim_->set_observer(nullptr);
  sim_.reset();
  bot_.reset();
  orders_.clear();
  tape_.clear();
  for (auto& q : markouts_) q.clear();
}

// --------------------------------------------------------------- messages
std::string ArenaEngine::hello_message(std::string_view session_id) const {
  return Json::object({{"type", "hello"},
                       {"session", std::string(session_id)},
                       {"config", config_json()},
                       {"state", state_name(state_)}})
      .dump();
}

std::string ArenaEngine::end_message() const { return end_message_; }

Json ArenaEngine::account_json(const Account& a, double mid) const {
  return Json::object({{"position", a.position},
                       {"cash", r2(a.cash * scale())},
                       {"pnl", r2(a.value(mid) * scale())},
                       {"fees", r2(a.fees * scale())},
                       {"volume", a.volume}});
}

std::string ArenaEngine::tick_message() {
  if (!final_tick_.empty()) return final_tick_;  // ended: the closing snapshot
  const double mid = mark_mid();
  Json bids = Json::array(), asks = Json::array();
  if (sim_) {
    sim_->book().for_each_level(Side::Buy, 10, [&](Price p, Qty q, std::uint32_t) {
      bids.push_back(Json(Json::Array{Json(p), Json(q)}));
    });
    sim_->book().for_each_level(Side::Sell, 10, [&](Price p, Qty q, std::uint32_t) {
      asks.push_back(Json(Json::Array{Json(p), Json(q)}));
    });
  }
  Json trades = Json::array();
  for (const TapeEntry& e : tape_) trades.push_back(Json(Json::Array{Json(r3(e.t)), Json(e.side), Json(e.price), Json(e.qty)}));
  tape_.clear();

  Json you = account_json(player_, mid);
  Json orders = Json::array();
  for (const auto& [id, o] : orders_) {
    if (!o.live) continue;
    orders.push_back(Json::object({{"id", static_cast<double>(o.id)},
                                   {"client_id", o.client_id},
                                   {"side", side_name(o.side)},
                                   {"price", o.price},
                                   {"qty", o.qty},
                                   {"filled", o.filled}}));
  }
  you["orders"] = std::move(orders);

  Json bot;  // null without a bot
  if (cfg_.bot) {
    bot = Json::object({{"position", bot_acct_.position}, {"pnl", r2(bot_acct_.value(mid) * scale())}});
    const auto b = bot_ ? bot_->working_bid() : std::nullopt;
    const auto a = bot_ ? bot_->working_ask() : std::nullopt;
    bot["bid"] = b ? Json(*b) : Json();
    bot["ask"] = a ? Json(*a) : Json();
  }

  Json j = Json::object({{"type", "tick"},
                         {"seq", static_cast<double>(++seq_)},
                         {"t", r3(t_)},
                         {"state", state_name(state_)},
                         {"speed", speed_},
                         {"remaining", r3(remaining())}});
  j["book"] = Json::object({{"bids", std::move(bids)}, {"asks", std::move(asks)}});
  j["mid"] = mid;
  j["last_trades"] = std::move(trades);
  j["you"] = std::move(you);
  j["bot"] = std::move(bot);
  return j.dump();
}

void ArenaEngine::reject(const Json& client_id, std::string_view reason, Outbox& out) const {
  out.push_back(Json::object({{"type", "reject"}, {"client_id", client_id}, {"reason", std::string(reason)}}).dump());
}

void ArenaEngine::handle(std::string_view text, Outbox& out) {
  event_out_ = &out;
  struct Reset {
    Outbox*& p;
    ~Reset() { p = nullptr; }
  } reset{event_out_};

  const Json null_id;
  if (text.size() > kMaxMessageBytes) return reject(null_id, "bad_request", out);
  Json m;
  try {
    net::JsonParseOptions opt;
    opt.max_depth = 16;
    opt.max_length = kMaxMessageBytes;
    m = Json::parse(text, opt);
  } catch (const std::exception&) {
    return reject(null_id, "bad_request", out);
  }
  const Json* type = m.find("type");  // nullptr unless m is an object with "type"
  Json client_id;
  if (const Json* c = m.find("client_id")) {
    if (c->is_string() && c->as_string().size() > 64) return reject(null_id, "bad_request", out);
    if (c->is_string() || c->is_number()) client_id = *c;
  }
  if (!type || !type->is_string()) return reject(client_id, "bad_request", out);
  const std::string& ty = type->as_string();
  if (state_ == ArenaState::Ended) return reject(client_id, "session_ended", out);
  if (journal_.size() < kMaxJournal) journal_.push_back({t_, std::string(text)});
  else journal_overflow_ = true;
  // Requests pile up while the clock is paused; bound what can be in flight.
  if (ty != "control" && player_actions_ >= kMaxPendingActions) return reject(client_id, "bad_request", out);
  try {
    if (ty == "order") {
      handle_order(m, client_id, out);
    } else if (ty == "cancel") {
      handle_cancel(m, client_id, out);
    } else if (ty == "cancel_all") {
      push_action({t_ + cfg_.latency_s, ActionType::PlayerCancelAll, 0, Side::Buy, 0, 0, client_id});
    } else if (ty == "flatten") {
      push_action({t_ + cfg_.latency_s, ActionType::PlayerFlatten, 0, Side::Buy, 0, 0, client_id});
    } else if (ty == "control") {
      handle_control(m, client_id, out);
    } else {
      reject(client_id, "bad_request", out);
    }
  } catch (const std::exception&) {
    reject(client_id, "bad_request", out);
  }
}

void ArenaEngine::handle_order(const Json& m, const Json& client_id, Outbox& out) {
  const Json& side_j = m["side"];
  if (!side_j.is_string() || (side_j.as_string() != "buy" && side_j.as_string() != "sell"))
    return reject(client_id, "bad_request", out);
  const Side side = side_j.as_string() == "buy" ? Side::Buy : Side::Sell;

  Kind kind = Kind::Limit;
  if (const Json& k = m["kind"]; !k.is_null()) {
    if (!k.is_string()) return reject(client_id, "bad_request", out);
    const std::string& ks = k.as_string();
    if (ks == "limit") kind = Kind::Limit;
    else if (ks == "market") kind = Kind::Market;
    else if (ks == "ioc") kind = Kind::Ioc;
    else if (ks == "post_only") kind = Kind::PostOnly;
    else return reject(client_id, "bad_request", out);
  }

  const Json& qty_j = m["qty"];
  if (!qty_j.is_number()) return reject(client_id, "bad_request", out);
  const double qd = qty_j.as_number();
  if (!std::isfinite(qd) || qd != std::trunc(qd)) return reject(client_id, "bad_request", out);
  if (qd < 1.0 || qd > static_cast<double>(cfg_.limits.max_order_qty)) return reject(client_id, "order_size", out);
  const auto qty = static_cast<Qty>(qd);

  Price price = 0;
  if (kind != Kind::Market) {
    const Json& px = m["price"];
    if (!px.is_number()) return reject(client_id, "bad_price", out);
    const double pd = px.as_number();
    if (!std::isfinite(pd) || pd != std::trunc(pd) || std::fabs(pd) > 1e12) return reject(client_id, "bad_price", out);
    price = static_cast<Price>(pd);
    if (!sim_->book().in_band(price) || std::fabs(static_cast<double>(price) - mark_mid()) > kPriceCollar)
      return reject(client_id, "bad_price", out);
  }

  if ((kind == Kind::Limit || kind == Kind::PostOnly) && open_resting_capable() >= cfg_.limits.max_open_orders)
    return reject(client_id, "open_orders", out);

  const Qty pos = player_.position;
  const Qty projected = pos + side_sign(side) * (open_qty(side) + qty);
  if (std::llabs(projected) > cfg_.limits.max_position && std::llabs(projected) > std::llabs(pos))
    return reject(client_id, "position_limit", out);

  const std::uint64_t id = next_order_id_++;
  PlayerOrder o;
  o.id = id;
  o.client_id = client_id;
  o.side = side;
  o.kind = kind;
  o.price = price;
  o.qty = qty;
  orders_.emplace(id, std::move(o));
  push_action({t_ + cfg_.latency_s, ActionType::PlayerNew, id, side, price, qty, client_id});
}

void ArenaEngine::handle_cancel(const Json& m, const Json& client_id, Outbox& out) {
  const Json& id_j = m["order_id"];
  if (!id_j.is_number()) return reject(client_id, "bad_request", out);
  const double d = id_j.as_number();
  if (!std::isfinite(d) || d != std::trunc(d)) return reject(client_id, "bad_request", out);
  if (d < 1.0 || d > 9007199254740992.0) return reject(client_id, "unknown_order", out);
  const auto id = static_cast<std::uint64_t>(d);
  if (orders_.find(id) == orders_.end()) return reject(client_id, "unknown_order", out);
  push_action({t_ + cfg_.latency_s, ActionType::PlayerCancel, id, Side::Buy, 0, 0, client_id});
}

void ArenaEngine::handle_control(const Json& m, const Json& client_id, Outbox& out) {
  const Json& a = m["action"];
  if (!a.is_string()) return reject(client_id, "bad_request", out);
  const std::string& action = a.as_string();
  if (action == "pause") {
    pause();
  } else if (action == "resume") {
    start();
  } else if (action == "speed") {
    const Json& v = m["value"];
    if (!v.is_number() || !(v.as_number() >= 0.25 && v.as_number() <= 20.0)) return reject(client_id, "bad_request", out);
    speed_ = v.as_number();
  } else if (action == "end") {
    return finish(EndReason::Player, out);
  } else {
    return reject(client_id, "bad_request", out);
  }
  out.push_back(tick_message());
}

void ArenaEngine::push_action(Action a) {
  if (a.type != ActionType::BotNew && a.type != ActionType::BotCancel) ++player_actions_;
  // Equal latency keeps arrivals almost sorted; upper_bound keeps FIFO order
  // among equal arrival times.
  const auto it = std::upper_bound(actions_.begin(), actions_.end(), a.arrival,
                                   [](double x, const Action& b) { return x < b.arrival; });
  actions_.insert(it, std::move(a));
}

// ------------------------------------------------------------- event loop
void ArenaEngine::run_until(double T, Outbox& out) {
  const double interval = bot_ ? bot_->params().decision_interval : kInf;
  for (;;) {
    const double t_sim = sim_->peek_next_time() - cfg_.warmup_s;
    const double t_act = actions_.empty() ? kInf : actions_.front().arrival;
    const double t_bot = bot_ ? next_bot_ : kInf;
    double t_mk = kInf;
    for (const auto& q : markouts_)
      if (!q.empty()) t_mk = std::min(t_mk, q.front().due);
    const double t = std::min({t_sim, t_act, t_bot, t_mk, next_sample_});
    if (t > T) break;
    event_t_ = t;
    if (t == t_mk) {
      const double mid = mark_mid();
      for (std::size_t h = 0; h < 3; ++h) {
        auto& q = markouts_[h];
        while (!q.empty() && q.front().due <= t) {
          const PendingMarkout& pm = q.front();
          pm.account->markout_sum[h] += pm.sign * (mid - pm.mid_pre) * static_cast<double>(pm.qty);
          pm.account->markout_qty[h] += static_cast<double>(pm.qty);
          if (pm.fill != kNoFill) fills_[pm.fill].markout[h] = pm.sign * (mid - pm.mid_pre);
          q.pop_front();
        }
      }
    } else if (t == next_sample_) {
      sample(t);
      next_sample_ = static_cast<double>(++sample_index_ + 1);
    } else if (t == t_act) {
      const Action a = std::move(actions_.front());
      actions_.pop_front();
      if (a.type != ActionType::BotNew && a.type != ActionType::BotCancel) --player_actions_;
      process_action(a, out);
    } else if (t == t_bot) {
      bot_decide(t);
      next_bot_ = static_cast<double>(++bot_steps_) * interval;
    } else {
      pre_mid_ = mark_mid();
      agg_depth_ = -1.0;
      if (sim_->step() == sim::FlowEvent::Jump) {
        ++jumps_;
        max_jump_ = std::max(max_jump_, std::fabs(sim_->last_jump()));
      }
      flush_aggressor();
      after_event();
    }
  }
}

void ArenaEngine::flush_aggressor() {
  if (agg_depth_ >= 0.0 && bot_) bot_->on_aggressor(agg_depth_);
  agg_depth_ = -1.0;
}

void ArenaEngine::after_event() {
  const auto& b = sim_->book();
  if (b.has_bid() && b.has_ask()) last_mid_ = b.mid();
  for (Account* a : {&player_, &bot_acct_}) {
    const double v = a->value(last_mid_);
    a->peak = std::max(a->peak, v);
    a->max_drawdown = std::max(a->max_drawdown, a->peak - v);
  }
}

void ArenaEngine::sample(double t) {
  const double mid = mark_mid();
  path_t_.push_back(r3(t));
  path_mid_.push_back(mid);
  path_fv_.push_back(r4(sim_ ? sim_->fundamental() : (path_fv_.empty() ? 0.0 : path_fv_.back())));
  path_pos_.push_back(static_cast<double>(player_.position));
  path_pnl_.push_back(r2(player_.value(mid) * scale()));
  if (cfg_.bot) path_bot_pnl_.push_back(r2(bot_acct_.value(mid) * scale()));
  if (record_depth_ && sim_) {
    const auto snap = lob::capture(sim_->book(), t);
    DepthSample d;
    d.t = r3(t);
    d.bids.assign(snap.bids.begin(), snap.bids.begin() + snap.n_bids);
    d.asks.assign(snap.asks.begin(), snap.asks.begin() + snap.n_asks);
    for (const auto& [id, o] : orders_)
      if (o.live) d.own.push_back({o.side, o.price, o.qty - o.filled});
    depth_.push_back(std::move(d));
  }
}

void ArenaEngine::record_depth(bool on) {
  record_depth_ = on;
  if (!on || !sim_ || t_ > 0.0 || depth_.size() >= path_t_.size()) return;
  const auto snap = lob::capture(sim_->book(), 0.0);
  DepthSample d;
  d.bids.assign(snap.bids.begin(), snap.bids.begin() + snap.n_bids);
  d.asks.assign(snap.asks.begin(), snap.asks.begin() + snap.n_asks);
  while (depth_.size() < path_t_.size()) {
    d.t = path_t_[depth_.size()];
    depth_.push_back(d);
  }
}

std::uint64_t ArenaEngine::digest() const {
  Fnv1a f;
  for (const FillRecord& r : fills_) {
    f.f64(r.t);
    f.u64(r.side == Side::Buy ? 1 : 2);
    f.i64(r.price);
    f.i64(r.qty);
    f.u64(r.maker ? 1 : 0);
  }
  f.u64(fills_dropped_);
  for (const Account* a : {&player_, &bot_acct_}) {
    f.i64(a->position);
    f.f64(a->cash);
    f.i64(a->volume);
    f.u64(a->fills);
    f.f64(a->edge);
  }
  f.f64(t_);
  f.u64(end_reason_ ? 1 + static_cast<std::uint64_t>(*end_reason_) : 0);
  return f.h;
}

void ArenaEngine::bot_decide(double t) {
  const auto snap = lob::capture(sim_->book(), t);
  bot_cmds_.clear();
  bot_->decide(snap, t, bot_cmds_);
  for (const auto& c : bot_cmds_)
    push_action({t + cfg_.latency_s, c.cancel ? ActionType::BotCancel : ActionType::BotNew, c.id, c.side, c.price, c.qty,
                 Json()});
}

void ArenaEngine::process_action(const Action& a, Outbox& out) {
  pre_mid_ = mark_mid();
  agg_depth_ = -1.0;
  auto& book = sim_->book();
  switch (a.type) {
    case ActionType::PlayerNew: {
      auto it = orders_.find(a.id);
      if (it != orders_.end()) submit_player(it->second, a.arrival, out);
      break;
    }
    case ActionType::PlayerCancel: {
      auto it = orders_.find(a.id);
      if (it != orders_.end() && it->second.live) book.cancel(kPlayerIdBase + a.id);  // on_cancel reports it
      else reject(a.client_id, "unknown_order", out);
      break;
    }
    case ActionType::PlayerCancelAll:
    case ActionType::PlayerFlatten: {
      std::vector<std::uint64_t> live;
      for (const auto& [id, o] : orders_)
        if (o.live) live.push_back(id);
      for (std::uint64_t id : live) book.cancel(kPlayerIdBase + id);
      if (a.type == ActionType::PlayerFlatten && player_.position != 0) {
        const std::uint64_t id = next_order_id_++;
        PlayerOrder o;
        o.id = id;
        o.client_id = a.client_id;
        o.side = player_.position > 0 ? Side::Sell : Side::Buy;
        o.kind = Kind::Market;
        o.qty = std::llabs(player_.position);
        auto [it, ok] = orders_.emplace(id, std::move(o));
        submit_player(it->second, a.arrival, out);
      }
      break;
    }
    case ActionType::BotNew: {
      const auto res = book.submit({a.id, a.side, lob::OrderType::PostOnly, a.price, a.qty, kBotOwner,
                                    static_cast<Timestamp>(sim_time(a.arrival) * 1e9)});
      if (bot_) {
        if (res.status == lob::Status::Resting) bot_->on_accepted(a.id);
        else if (res.status != lob::Status::Filled) bot_->on_done(a.id);
      }
      break;
    }
    case ActionType::BotCancel:
      book.cancel(a.id);  // a miss means it already filled; on_cancel reports a hit
      break;
  }
  flush_aggressor();
  sim_->on_external_event(sim_time(a.arrival));
  after_event();
}

void ArenaEngine::submit_player(PlayerOrder& o, double arrival, Outbox& out) {
  lob::OrderType type = lob::OrderType::Limit;
  switch (o.kind) {
    case Kind::Limit: type = lob::OrderType::Limit; break;
    case Kind::Market: type = lob::OrderType::Market; break;
    case Kind::Ioc: type = lob::OrderType::IOC; break;
    case Kind::PostOnly: type = lob::OrderType::PostOnly; break;
  }
  in_player_submit_ = true;
  submit_buf_.clear();
  const auto res = sim_->book().submit({kPlayerIdBase + o.id, o.side, type, o.kind == Kind::Market ? 0 : o.price,
                                        o.qty, kPlayerOwner, static_cast<Timestamp>(sim_time(arrival) * 1e9)});
  in_player_submit_ = false;
  const std::uint64_t id = o.id;
  if (res.status == lob::Status::Rejected) {
    const char* reason = res.reason == lob::RejectReason::WouldCross   ? "post_only_would_cross"
                         : res.reason == lob::RejectReason::OutOfBand ? "bad_price"
                                                                      : "bad_request";
    reject(o.client_id, reason, out);
    orders_.erase(id);
    return;
  }
  const char* status = "filled";
  if (res.status == lob::Status::Resting) status = res.filled > 0 ? "partial" : "resting";
  else if (res.status == lob::Status::Cancelled) status = res.filled > 0 ? "partial" : "cancelled";
  out.push_back(Json::object({{"type", "ack"},
                              {"client_id", o.client_id},
                              {"order_id", static_cast<double>(id)},
                              {"status", status},
                              {"filled", res.filled}})
                    .dump());
  for (auto& msg : submit_buf_) out.push_back(std::move(msg));
  submit_buf_.clear();
  if (res.status == lob::Status::Resting) {
    o.live = true;
    o.filled = res.filled;
    return;
  }
  if (res.status == lob::Status::Cancelled && o.qty > res.filled)
    out.push_back(Json::object({{"type", "cancelled"}, {"order_id", static_cast<double>(id)}, {"qty", o.qty - res.filled}})
                      .dump());
  orders_.erase(id);
}

// ------------------------------------------------------------- observers
void ArenaEngine::record_fill(Account& acc, Side side, Price price, Qty qty, bool maker) {
  const int sg = side_sign(side);
  const double q = static_cast<double>(qty);
  acc.position += sg * qty;
  acc.cash -= sg * static_cast<double>(price) * q;
  if (maker) {
    const double r = cfg_.maker_rebate_ticks * q;
    acc.cash += r;
    acc.rebates += r;
    acc.fees -= r;
    acc.maker_volume += qty;
  } else {
    const double f = cfg_.taker_fee_ticks * q;
    acc.cash -= f;
    acc.taker_fees += f;
    acc.fees += f;
  }
  acc.volume += qty;
  ++acc.fills;
  acc.edge += sg * (pre_mid_ - static_cast<double>(price)) * q;
  acc.max_abs_position = std::max<Qty>(acc.max_abs_position, std::llabs(acc.position));
  std::size_t index = kNoFill;
  if (&acc == &player_) {
    if (fills_.size() < kMaxFillRecords) {
      index = fills_.size();
      fills_.push_back({event_t_, side, price, qty, maker, {kNaN, kNaN, kNaN}});
    } else {
      ++fills_dropped_;
    }
  }
  for (std::size_t h = 0; h < 3; ++h)
    markouts_[h].push_back({event_t_ + kMarkoutHorizons[h], &acc, sg, pre_mid_, qty, index});
}

void ArenaEngine::on_trade(const lob::Trade& tr) {
  // Tape: consecutive prints of one aggressor at one price are merged.
  const int tside = side_sign(tr.taker_side);
  if (!tape_.empty() && tape_.back().taker == tr.taker_id && tape_.back().price == tr.price) {
    tape_.back().qty += tr.qty;
  } else {
    tape_.push_back({event_t_, tside, tr.price, tr.qty, tr.taker_id});
    if (tape_.size() > kMaxTapePerTick) tape_.pop_front();
  }
  const double depth = tside * (static_cast<double>(tr.price) - pre_mid_);
  agg_depth_ = std::max(agg_depth_, std::max(0.0, depth));
  if (bot_) bot_->on_trade(tr.taker_side, tr.qty, event_t_);

  const Side maker_side = opposite(tr.taker_side);
  if (tr.maker_owner == kPlayerOwner) {
    const std::uint64_t id = tr.maker_id - kPlayerIdBase;
    record_fill(player_, maker_side, tr.price, tr.qty, true);
    auto it = orders_.find(id);
    std::string msg = Json::object({{"type", "fill"},
                                    {"order_id", static_cast<double>(id)},
                                    {"client_id", it != orders_.end() ? it->second.client_id : Json()},
                                    {"side", side_name(maker_side)},
                                    {"price", tr.price},
                                    {"qty", tr.qty},
                                    {"liquidity", "maker"},
                                    {"t", r3(event_t_)}})
                          .dump();
    if (in_player_submit_) submit_buf_.push_back(std::move(msg));
    else if (event_out_) event_out_->push_back(std::move(msg));
    if (it != orders_.end()) {
      it->second.filled += tr.qty;
      if (tr.maker_leaves == 0) orders_.erase(it);
    }
  } else if (tr.maker_owner == kBotOwner) {
    record_fill(bot_acct_, maker_side, tr.price, tr.qty, true);
    if (bot_) bot_->on_fill(tr.maker_id, maker_side, tr.qty, tr.maker_leaves);
  }

  if (tr.taker_owner == kPlayerOwner) {
    const std::uint64_t id = tr.taker_id - kPlayerIdBase;
    record_fill(player_, tr.taker_side, tr.price, tr.qty, false);
    auto it = orders_.find(id);
    if (it != orders_.end()) it->second.filled += tr.qty;
    std::string msg = Json::object({{"type", "fill"},
                                    {"order_id", static_cast<double>(id)},
                                    {"client_id", it != orders_.end() ? it->second.client_id : Json()},
                                    {"side", side_name(tr.taker_side)},
                                    {"price", tr.price},
                                    {"qty", tr.qty},
                                    {"liquidity", "taker"},
                                    {"t", r3(event_t_)}})
                          .dump();
    if (in_player_submit_) submit_buf_.push_back(std::move(msg));
    else if (event_out_) event_out_->push_back(std::move(msg));
  } else if (tr.taker_owner == kBotOwner) {
    // The bot only sends post-only orders; kept for completeness.
    record_fill(bot_acct_, tr.taker_side, tr.price, tr.qty, false);
    if (bot_) bot_->on_fill(tr.taker_id, tr.taker_side, tr.qty, -1);
  }
}

void ArenaEngine::on_cancel(const lob::Order& o, Qty cancelled) {
  if (o.owner == kPlayerOwner) {
    const std::uint64_t id = o.id - kPlayerIdBase;
    std::string msg =
        Json::object({{"type", "cancelled"}, {"order_id", static_cast<double>(id)}, {"qty", cancelled}}).dump();
    if (in_player_submit_) submit_buf_.push_back(std::move(msg));
    else if (event_out_) event_out_->push_back(std::move(msg));
    orders_.erase(id);
  } else if (o.owner == kBotOwner) {
    if (bot_) bot_->on_done(o.id);
  }
}

}  // namespace qm::app
