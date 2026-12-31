#pragma once
// One live Arena session: an ArenaEngine behind a mutex, wired to at most one
// WebSocket connection.
//
// Threading. Every public method may be called from any thread. Engine state
// is guarded by one mutex; nothing is sent while it is held. Messages are
// queued under the lock in the order they are produced, each tagged with the
// connection that was active at that moment, and drained by whichever thread
// finds the drain flag free. Frames therefore reach a connection in order
// even when the scheduler thread and a server I/O thread produce them
// concurrently, and a callback re-entering the session from inside
// send_text or close cannot deadlock.
//
// Connections. attach() makes a connection the active one, closes the one it
// replaces (code 4000) and sends `hello` followed by a tick (or the `end`
// report if the session is over). The first attach starts the clock. When the
// active connection closes, a running session pauses itself and resumes on
// the next attach; idle_since() tells the manager how long nobody has been
// connected.
//
// Ending. Once the engine ends (duration reached, `end` control, DELETE,
// reaping, shutdown) the end callback receives the result exactly once,
// outside the lock.
//
// Sessions must be owned by std::shared_ptr (attach() hands the WebSocket
// layer a handler that keeps the session alive).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "qm/app/arena_engine.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

class ArenaSession : public std::enable_shared_from_this<ArenaSession> {
 public:
  using Clock = std::chrono::steady_clock;
  using EndCallback = std::function<void(const ArenaResult&)>;

  /// Close code sent to a connection replaced by a newer one.
  static constexpr std::uint16_t kReplacedCloseCode = 4000;

  ArenaSession(std::string id, const ArenaConfig& cfg, EndCallback on_end = {});
  ~ArenaSession();
  ArenaSession(const ArenaSession&) = delete;
  ArenaSession& operator=(const ArenaSession&) = delete;

  const std::string& id() const noexcept { return id_; }
  const ArenaConfig& config() const noexcept { return cfg_; }

  // ------------------------------------------------ deterministic driving
  /// Runs the clock by `sim_seconds` if running and sends a tick (plus
  /// whatever the elapsed interval produced: acks, fills, the end report).
  void advance(double sim_seconds);
  /// Sends a tick without moving the clock (no-op once ended).
  void send_tick();
  /// A client text frame, as if received from the active connection.
  void handle_message(std::string_view text);
  void end(EndReason why);
  /// One scheduler round of `wall_seconds`: advances by speed x wall time when
  /// running; when waiting or paused, sends a heartbeat tick about once a second.
  void pump(double wall_seconds);

  // ---------------------------------------------------------- connections
  /// Makes `conn` the active connection; returns the handler the WebSocket
  /// layer delivers its frames to.
  std::shared_ptr<net::WsSession> attach(std::shared_ptr<net::WsConnection> conn);
  bool attached() const;
  /// Forgets the active connection and closes it after the frames already
  /// queued for it. A running session is paused, as when the client leaves.
  void disconnect(std::uint16_t code = 1001, std::string_view reason = "session closed");

  // --------------------------------------------------------------- queries
  ArenaState state() const;
  double t() const;
  double speed() const;
  /// GET /api/arena/sessions/:id body: {"id", "state", "t", "report"}.
  net::Json info() const;
  net::Json config_json() const;
  std::optional<ArenaResult> result() const;
  Clock::time_point idle_since() const;
  std::optional<Clock::time_point> ended_at() const;
  void set_end_callback(EndCallback cb);
  /// Runs `f(const ArenaEngine&)` under the session lock (inspection in tests).
  template <class F>
  auto inspect(F&& f) const {
    std::lock_guard<std::mutex> lk(mu_);
    return f(engine_);
  }
  /// Runs `f(ArenaEngine&)` under the session lock. Only for a session that
  /// is not yet published (forking): nothing it produces reaches a client.
  template <class F>
  auto prepare(F&& f) {
    std::lock_guard<std::mutex> lk(mu_);
    return f(engine_);
  }

 private:
  class Socket;
  struct Outgoing {  // a text frame, or (close) a close frame with `text` as the reason
    std::shared_ptr<net::WsConnection> conn;
    std::string text;
    bool close = false;
    std::uint16_t code = 1000;
  };

  void on_socket_message(std::uint64_t generation, std::string_view text);
  void on_socket_closed(std::uint64_t generation);
  /// Queues scratch_ for the active connection and notes an end. Lock held.
  void commit_locked();
  /// Drains the outbox and fires the end callback. Lock not held.
  void deliver();
  void flush();

  const std::string id_;
  const ArenaConfig cfg_;
  mutable std::mutex mu_;
  ArenaEngine engine_;
  ArenaEngine::Outbox scratch_;
  std::shared_ptr<net::WsConnection> conn_;
  std::uint64_t generation_ = 0;
  bool auto_paused_ = false;
  double heartbeat_ = 0.0;
  Clock::time_point idle_since_;
  std::optional<Clock::time_point> ended_at_;
  std::optional<ArenaResult> pending_result_;
  EndCallback on_end_;
  std::deque<Outgoing> outbox_;
  std::atomic<bool> draining_{false};
};

}  // namespace qm::app
