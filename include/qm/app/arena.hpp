#pragma once
// Arena service: live simulated-market sessions over REST and WebSocket
// (docs/DESK_API.md, "Arena"; docs/DESK_PRD.md section 3.8).
//
//   POST   /api/arena/sessions       create (201), validates every field
//   GET    /api/arena/sessions/:id   {"id", "state", "t", "report"}
//   DELETE /api/arena/sessions/:id   ends the session (204); kept until reaped
//   GET    /api/arena/leaderboard    top 50 ranked sessions by P&L
//   GET    /api/arena/history        recorded sessions, newest first
//   GET    /api/arena/history/:id    one record's summary
//   GET    /api/arena/history/:id/replay   the session rebuilt from its record
//   DELETE /api/arena/history/:id    forgets a record (204)
//   WS     /ws/arena/:id             attach; `hello` is sent at once
//
// Validation. Wrong JSON types are 400 (the message names the field); a
// value out of range is 422: scenario not in calm|normal|volatile|news, seed
// outside [0, 2^53], duration_s outside [60, 3600], speed outside
// [0.25, 20]. More than max_sessions sessions that have not ended is a 409.
// Player names are sanitised (arena_leaderboard.hpp). A missing seed is drawn
// at random and reported in the config.
//
// Scheduling. With background_threads, one scheduler thread runs every
// session: about tick_hz times per wall second it advances each running
// session by speed x elapsed wall time (a stall is capped at 0.25 s, so the
// simulated clock lags instead of jumping) and sends its tick; once a second
// it reaps. Without background_threads nothing runs on its own: callers drive
// sessions through pump(), reap() or the sessions' deterministic API.
//
// Reaping. A session with no WebSocket attached for idle_reap_s is ended
// (unranked); an ended session is forgotten ended_reap_s after it ended. At
// most 4 x max_sessions + 32 sessions are retained; the oldest ended ones are
// forgotten first when a new session needs room.
//
// Leaderboard. A session that completes, or that the player ends with
// `control: end`, is ranked if it has at least one fill. Results are written
// to data_dir/arena/leaderboard.json.
//
// History. Every session whose clock ran is recorded when it ends, ranked or
// not, in data_dir/arena/history (arena_history.hpp): its configuration and
// stamped messages, from which the replay rebuilds it exactly.
//
// Lifetime. Routes capture the manager: it must outlive the server that
// dispatches to them. shutdown() (also run by the destructor) stops and
// joins the scheduler, ends every session (their connections receive the
// `end` report) and closes the connections; it is idempotent, and afterwards
// creation is refused and WebSocket upgrades are declined.

#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "qm/app/arena_history.hpp"
#include "qm/app/arena_leaderboard.hpp"
#include "qm/app/arena_session.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

struct ArenaOptions {
  std::size_t max_sessions = 8;
  double tick_hz = 10.0;
  double idle_reap_s = 120.0;
  double ended_reap_s = 600.0;
  bool background_threads = true;
  std::size_t history_max = 100;  // recorded sessions kept
};

class ArenaManager {
 public:
  /// The leaderboard lives at data_dir/arena/leaderboard.json.
  explicit ArenaManager(std::filesystem::path data_dir, ArenaOptions opt = {});
  ~ArenaManager();
  ArenaManager(const ArenaManager&) = delete;
  ArenaManager& operator=(const ArenaManager&) = delete;

  /// POST/GET/DELETE /api/arena/sessions[/:id], GET /api/arena/leaderboard,
  /// WS /ws/arena/:id.
  void register_routes(net::Router& r);
  /// Stops the scheduler, ends every session; idempotent.
  void shutdown();

  // Programmatic interface (used by the routes; also for tools and tests).
  /// Validates a create request and starts a session; throws net::ApiError
  /// (and JsonTypeError for mistyped fields).
  std::shared_ptr<ArenaSession> create(const net::Json& request);
  std::shared_ptr<ArenaSession> find(std::string_view id) const;
  /// DELETE semantics: ends the session; false if the id is unknown.
  bool end_session(std::string_view id);
  net::Json leaderboard_json() const;
  const ArenaHistory& history() const noexcept { return *history_; }
  /// Sessions that have not ended.
  std::size_t active_sessions() const;
  std::size_t session_count() const;
  /// One scheduler round: every session advances by `wall_seconds`.
  void pump(double wall_seconds);
  /// Ends idle sessions and forgets expired ones; returns the number of
  /// sessions ended plus the number forgotten.
  std::size_t reap();

  const ArenaOptions& options() const noexcept { return opt_; }
  const std::filesystem::path& leaderboard_path() const noexcept { return board_path_; }

 private:
  void scheduler_loop();
  std::string new_id_locked();
  std::vector<std::shared_ptr<ArenaSession>> snapshot() const;

  std::filesystem::path data_dir_;
  std::filesystem::path board_path_;
  ArenaOptions opt_;
  std::shared_ptr<ArenaLeaderboard> board_;
  std::shared_ptr<ArenaHistory> history_;

  mutable std::mutex mu_;  // sessions_, reserved_, rng_, stopped_
  std::map<std::string, std::shared_ptr<ArenaSession>, std::less<>> sessions_;
  std::size_t reserved_ = 0;  // creations in progress (counted against max_sessions)
  Rng rng_;
  bool stopped_ = false;

  std::mutex sched_mu_;
  std::condition_variable sched_cv_;
  bool sched_stop_ = false;
  std::thread scheduler_;
};

}  // namespace qm::app
