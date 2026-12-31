#include "qm/app/arena.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace qm::app {

using net::ApiError;
using net::Json;

namespace {

constexpr double kMaxSeed = 9007199254740992.0;  // 2^53: seeds round-trip through JSON

std::uint64_t entropy() {
  std::random_device rd;
  const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  return (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^ (now * 0x9E3779B97F4A7C15ULL);
}

}  // namespace

ArenaManager::ArenaManager(std::filesystem::path data_dir, ArenaOptions opt)
    : data_dir_(std::move(data_dir)),
      board_path_(data_dir_ / "arena" / "leaderboard.json"),
      opt_(opt),
      board_(std::make_shared<ArenaLeaderboard>(board_path_)),
      history_(std::make_shared<ArenaHistory>(data_dir_ / "arena" / "history", opt.history_max)),
      rng_(entropy()) {
  if (opt_.max_sessions == 0) opt_.max_sessions = 1;
  if (!(opt_.tick_hz > 0) || !std::isfinite(opt_.tick_hz)) opt_.tick_hz = 10.0;
  opt_.tick_hz = std::clamp(opt_.tick_hz, 1.0, 100.0);
  if (opt_.background_threads) scheduler_ = std::thread([this] { scheduler_loop(); });
}

ArenaManager::~ArenaManager() { shutdown(); }

// ------------------------------------------------------------- lifecycle
void ArenaManager::shutdown() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stopped_) return;
    stopped_ = true;
  }
  {
    std::lock_guard<std::mutex> lk(sched_mu_);
    sched_stop_ = true;
  }
  sched_cv_.notify_all();
  if (scheduler_.joinable()) scheduler_.join();
  for (const auto& s : snapshot()) {
    s->end(EndReason::Shutdown);
    s->disconnect(1001, "server shutting down");
  }
}

void ArenaManager::scheduler_loop() {
  using Clock = std::chrono::steady_clock;
  const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / opt_.tick_hz));
  auto prev = Clock::now();
  auto next = prev + period;
  auto last_reap = prev;
  std::unique_lock<std::mutex> lk(sched_mu_);
  while (!sched_stop_) {
    sched_cv_.wait_until(lk, next, [this] { return sched_stop_; });
    if (sched_stop_) break;
    lk.unlock();
    const auto now = Clock::now();
    const double wall = std::min(0.25, std::chrono::duration<double>(now - prev).count());
    prev = now;
    pump(wall);
    if (now - last_reap >= std::chrono::seconds(1)) {
      reap();
      last_reap = now;
    }
    next += period;
    if (next < now) next = now + period;  // fell behind: do not try to catch up
    lk.lock();
  }
}

std::vector<std::shared_ptr<ArenaSession>> ArenaManager::snapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  std::vector<std::shared_ptr<ArenaSession>> v;
  v.reserve(sessions_.size());
  for (const auto& [id, s] : sessions_) v.push_back(s);
  return v;
}

void ArenaManager::pump(double wall_seconds) {
  for (const auto& s : snapshot()) s->pump(wall_seconds);
}

std::size_t ArenaManager::reap() {
  const auto now = ArenaSession::Clock::now();
  const auto secs = [](auto d) { return std::chrono::duration<double>(d).count(); };
  std::size_t n = 0;
  for (const auto& s : snapshot()) {
    if (s->state() != ArenaState::Ended && !s->attached() && secs(now - s->idle_since()) >= opt_.idle_reap_s) {
      s->end(EndReason::Abandoned);
      ++n;
    }
  }
  std::vector<std::shared_ptr<ArenaSession>> gone;
  {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      const auto ended = it->second->ended_at();
      if (ended && secs(now - *ended) >= opt_.ended_reap_s) {
        gone.push_back(std::move(it->second));
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto& s : gone) s->disconnect(1000, "session expired");
  return n + gone.size();
}

// --------------------------------------------------------------- sessions
std::string ArenaManager::new_id_locked() {
  static constexpr char kHex[] = "0123456789abcdef";
  for (;;) {
    std::string id(12, '0');
    std::uint64_t x = rng_.next();
    for (char& c : id) {
      c = kHex[x & 0xF];
      x >>= 4;
    }
    if (sessions_.find(id) == sessions_.end() && !history_->contains(id)) return id;
  }
}

std::shared_ptr<ArenaSession> ArenaManager::create(const Json& req) {
  ArenaConfig cfg;
  bool has_seed = false;
  // A fork takes its market (scenario, seed, length, bot) from the record;
  // only the speed and the name may change.
  std::optional<ArenaRecord> origin;
  if (const Json* from = req.find("from"); from && !from->is_null()) {
    if (!from->is_object()) throw net::JsonTypeError("field 'from': expected {\"session\", \"t\"}");
    for (const char* k : {"scenario", "seed", "duration_s", "bot"})
      if (req.find(k)) throw ApiError::unprocessable(std::string("field '") + k + "' cannot be combined with 'from': a fork keeps the recorded market");
    const Json* sid = from->find("session");
    if (!sid || !sid->is_string()) throw net::JsonTypeError("field 'from.session': expected a session id");
    const Json* ft = from->find("t");
    if (!ft || !ft->is_number()) throw net::JsonTypeError("field 'from.t': expected a number of seconds");
    origin = history_->load(sid->as_string());
    if (!origin) throw ApiError::not_found("no recorded arena session '" + sid->as_string() + "'");
    cfg = fork_config(*origin, ft->as_number());
    has_seed = true;
    cfg.player = sanitize_player_name(req.string_or("player", cfg.player));
  } else {
    const std::string scenario = req.string_or("scenario", "normal");
    const auto sc = parse_scenario(scenario);
    if (!sc) throw ApiError::unprocessable("field 'scenario' must be one of calm, normal, volatile, news");
    cfg.scenario = *sc;

    const Json* seed = req.find("seed");
    has_seed = seed && !seed->is_null();
    if (has_seed) {
      if (!seed->is_number()) throw net::JsonTypeError("field 'seed': expected an integer");
      const double s = seed->as_number();
      if (!std::isfinite(s) || s != std::trunc(s)) throw net::JsonTypeError("field 'seed': expected an integer");
      if (s < 0 || s > kMaxSeed) throw ApiError::unprocessable("field 'seed' must be an integer between 0 and 2^53");
      cfg.seed = static_cast<std::uint64_t>(s);
    }

    cfg.duration_s = req.number_or("duration_s", 300.0);
    if (!(cfg.duration_s >= 60.0 && cfg.duration_s <= 3600.0))
      throw ApiError::unprocessable("field 'duration_s' must be between 60 and 3600 simulated seconds");
    cfg.bot = req.bool_or("bot", true);
    cfg.player = sanitize_player_name(req.string_or("player", "anon"));
  }
  cfg.speed = req.number_or("speed", 1.0);
  if (!(cfg.speed >= 0.25 && cfg.speed <= 20.0))
    throw ApiError::unprocessable("field 'speed' must be between 0.25 and 20");

  std::string id;
  std::vector<std::shared_ptr<ArenaSession>> evicted;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stopped_) throw ApiError::conflict("the arena is shutting down");
    std::size_t active = reserved_;
    for (const auto& [sid, s] : sessions_) active += s->state() != ArenaState::Ended;
    if (active >= opt_.max_sessions)
      throw ApiError::conflict("too many active arena sessions (limit " + std::to_string(opt_.max_sessions) +
                               "); end one or wait for idle ones to be reaped");
    // Retention cap: forget the oldest ended sessions first.
    const std::size_t cap = 4 * opt_.max_sessions + 32;
    while (sessions_.size() + reserved_ >= cap) {
      auto oldest = sessions_.end();
      std::optional<ArenaSession::Clock::time_point> oldest_t;
      for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        const auto e = it->second->ended_at();
        if (e && (!oldest_t || *e < *oldest_t)) {
          oldest = it;
          oldest_t = e;
        }
      }
      if (oldest == sessions_.end()) break;
      evicted.push_back(std::move(oldest->second));
      sessions_.erase(oldest);
    }
    if (!has_seed) cfg.seed = 1 + rng_.below(999'999'999);
    id = new_id_locked();
    ++reserved_;
  }
  for (const auto& s : evicted) s->disconnect(1000, "session expired");

  // Building the market (warm-up, and the bot's calibration on first use of a
  // scenario) happens outside the lock; the slot is already reserved.
  std::shared_ptr<ArenaSession> session;
  try {
    session = std::make_shared<ArenaSession>(id, cfg);
    // Set after construction so that the callback can reach the engine for
    // the record; nothing can end the session before it is published below.
    session->set_end_callback([board = board_, history = history_, id, weak = std::weak_ptr<ArenaSession>(session)](
                                  const ArenaResult& r) {
      const std::string ended_at = iso8601_utc(std::chrono::system_clock::now());
      bool recorded = false;
      if (r.t > 0)
        if (const auto s = weak.lock())
          recorded = history->add(s->inspect([&](const ArenaEngine& e) { return make_arena_record(id, e, ended_at); }));
      if (!r.ranked()) return;
      LeaderboardEntry e;
      e.player = r.player;
      e.scenario = scenario_name(r.scenario);
      e.pnl = r.pnl;
      e.fills = r.fills;
      e.markout_5s = r.markout_5s;
      e.ended_at = ended_at;
      e.seed = r.seed;
      if (recorded) e.session = id;
      board->add(std::move(e));
    });
    // Rebuilt before publication: no client can see the session until it
    // stands, paused, at the fork time.
    if (origin) session->prepare([&](ArenaEngine& e) { return fork_arena_record(*origin, e); });
  } catch (...) {
    std::lock_guard<std::mutex> lk(mu_);
    --reserved_;
    throw;
  }
  std::lock_guard<std::mutex> lk(mu_);
  --reserved_;
  if (stopped_) throw ApiError::conflict("the arena is shutting down");
  sessions_.emplace(id, session);
  return session;
}

std::shared_ptr<ArenaSession> ArenaManager::find(std::string_view id) const {
  std::lock_guard<std::mutex> lk(mu_);
  const auto it = sessions_.find(id);
  return it == sessions_.end() ? nullptr : it->second;
}

bool ArenaManager::end_session(std::string_view id) {
  const auto s = find(id);
  if (!s) return false;
  s->end(EndReason::Deleted);
  return true;
}

Json ArenaManager::leaderboard_json() const { return board_->to_json(); }

std::size_t ArenaManager::active_sessions() const {
  std::size_t n = 0;
  for (const auto& s : snapshot()) n += s->state() != ArenaState::Ended;
  return n;
}

std::size_t ArenaManager::session_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  return sessions_.size();
}

// ----------------------------------------------------------------- routes
void ArenaManager::register_routes(net::Router& r) {
  r.post("/api/arena/sessions", [this](const net::HttpRequest& req) {
    const auto s = create(req.json());
    return net::HttpResponse::json(
        Json::object({{"id", s->id()}, {"ws", "/ws/arena/" + s->id()}, {"config", s->config_json()}}), 201);
  });
  r.get("/api/arena/sessions/:id", [this](const net::HttpRequest& req) {
    const auto s = find(req.param("id"));
    if (!s) throw ApiError::not_found("no such arena session");
    return net::HttpResponse::json(s->info());
  });
  r.del("/api/arena/sessions/:id", [this](const net::HttpRequest& req) {
    if (!end_session(req.param("id"))) throw ApiError::not_found("no such arena session");
    return net::HttpResponse::no_content();
  });
  r.get("/api/arena/leaderboard", [this](const net::HttpRequest&) { return net::HttpResponse::json(leaderboard_json()); });
  r.get("/api/arena/history", [this](const net::HttpRequest&) {
    Json list = Json::array();
    for (auto& s : history_->list()) list.push_back(std::move(s));
    return net::HttpResponse::json(Json::object({{"sessions", std::move(list)}}));
  });
  r.get("/api/arena/history/:id", [this](const net::HttpRequest& req) {
    const auto rec = history_->load(req.param("id"));
    if (!rec) throw ApiError::not_found("no such recorded session");
    return net::HttpResponse::json(rec->summary_json());
  });
  r.get("/api/arena/history/:id/replay", [this](const net::HttpRequest& req) {
    const auto rec = history_->load(req.param("id"));
    if (!rec) throw ApiError::not_found("no such recorded session");
    return net::HttpResponse::json(replay_arena_record(*rec));
  });
  r.del("/api/arena/history/:id", [this](const net::HttpRequest& req) {
    if (!history_->remove(req.param("id"))) throw ApiError::not_found("no such recorded session");
    return net::HttpResponse::no_content();
  });
  r.ws("/ws/arena/:id",
       [this](const net::HttpRequest& req, std::shared_ptr<net::WsConnection> conn) -> std::shared_ptr<net::WsSession> {
         std::string id;
         for (const auto& [k, v] : req.params)
           if (k == "id") id = v;
         {
           std::lock_guard<std::mutex> lk(mu_);
           if (stopped_) return nullptr;
         }
         const auto s = find(id);
         if (!s) return nullptr;
         return s->attach(std::move(conn));
       });
}

}  // namespace qm::app
