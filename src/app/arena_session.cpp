#include "qm/app/arena_session.hpp"

#include <cmath>
#include <utility>

namespace qm::app {

using net::Json;

/// WebSocket handler bound to one connection generation: frames from a
/// connection that has since been replaced are ignored.
class ArenaSession::Socket final : public net::WsSession {
 public:
  Socket(std::shared_ptr<ArenaSession> s, std::uint64_t generation) : s_(std::move(s)), gen_(generation) {}
  void on_message(std::string_view text) override { s_->on_socket_message(gen_, text); }
  void on_close() override { s_->on_socket_closed(gen_); }

 private:
  std::shared_ptr<ArenaSession> s_;
  std::uint64_t gen_;
};

ArenaSession::ArenaSession(std::string id, const ArenaConfig& cfg, EndCallback on_end)
    : id_(std::move(id)), cfg_(cfg), engine_(cfg), idle_since_(Clock::now()), on_end_(std::move(on_end)) {}

ArenaSession::~ArenaSession() = default;

// ---------------------------------------------------------------- driving
void ArenaSession::advance(double sim_seconds) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (engine_.state() == ArenaState::Ended) return;
    if (engine_.state() == ArenaState::Running) engine_.advance(sim_seconds, scratch_);
    else scratch_.push_back(engine_.tick_message());
    commit_locked();
  }
  deliver();
}

void ArenaSession::send_tick() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (engine_.state() == ArenaState::Ended) return;
    scratch_.push_back(engine_.tick_message());
    commit_locked();
  }
  deliver();
}

void ArenaSession::handle_message(std::string_view text) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    engine_.handle(text, scratch_);
    commit_locked();
  }
  deliver();
}

void ArenaSession::end(EndReason why) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    engine_.end(why, scratch_);
    commit_locked();
  }
  deliver();
}

void ArenaSession::pump(double wall_seconds) {
  if (!(wall_seconds > 0)) return;
  {
    std::lock_guard<std::mutex> lk(mu_);
    switch (engine_.state()) {
      case ArenaState::Running:
        heartbeat_ = 0.0;
        engine_.advance(engine_.speed() * wall_seconds, scratch_);
        break;
      case ArenaState::Waiting:
      case ArenaState::Paused:
        heartbeat_ += wall_seconds;
        if (heartbeat_ >= 1.0 && conn_) {
          heartbeat_ = 0.0;
          scratch_.push_back(engine_.tick_message());
        }
        break;
      case ArenaState::Ended:
        break;
    }
    commit_locked();
  }
  deliver();
}

// ------------------------------------------------------------ connections
std::shared_ptr<net::WsSession> ArenaSession::attach(std::shared_ptr<net::WsConnection> conn) {
  if (!conn) return nullptr;
  std::uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (conn_ && conn_ != conn)
      outbox_.push_back({std::move(conn_), "replaced by a newer connection", true, kReplacedCloseCode});
    conn_ = std::move(conn);
    gen = ++generation_;
    const ArenaState s = engine_.state();
    if (s == ArenaState::Waiting || (s == ArenaState::Paused && auto_paused_)) engine_.start();
    auto_paused_ = false;
    heartbeat_ = 0.0;
    outbox_.push_back({conn_, engine_.hello_message(id_)});
    if (engine_.state() == ArenaState::Ended) outbox_.push_back({conn_, engine_.end_message()});
    else outbox_.push_back({conn_, engine_.tick_message()});
  }
  deliver();
  return std::make_shared<Socket>(shared_from_this(), gen);
}

bool ArenaSession::attached() const {
  std::lock_guard<std::mutex> lk(mu_);
  return conn_ != nullptr;
}

void ArenaSession::disconnect(std::uint16_t code, std::string_view reason) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (conn_) outbox_.push_back({std::move(conn_), std::string(reason), true, code});
    conn_.reset();
    ++generation_;  // frames still in flight from it are ignored
    idle_since_ = Clock::now();
    if (engine_.state() == ArenaState::Running) {
      engine_.pause();
      auto_paused_ = true;
    }
  }
  deliver();
}

void ArenaSession::on_socket_message(std::uint64_t generation, std::string_view text) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (generation != generation_) return;
    engine_.handle(text, scratch_);
    commit_locked();
  }
  deliver();
}

void ArenaSession::on_socket_closed(std::uint64_t generation) {
  std::lock_guard<std::mutex> lk(mu_);
  if (generation != generation_) return;  // a replaced connection going away
  conn_.reset();
  idle_since_ = Clock::now();
  if (engine_.state() == ArenaState::Running) {
    engine_.pause();
    auto_paused_ = true;
  }
}

// --------------------------------------------------------------- delivery
void ArenaSession::commit_locked() {
  for (std::string& m : scratch_)
    if (conn_) outbox_.push_back({conn_, std::move(m)});
  scratch_.clear();
  if (engine_.state() == ArenaState::Ended && !ended_at_) {
    ended_at_ = Clock::now();
    pending_result_ = engine_.result();
  }
}

void ArenaSession::flush() {
  for (;;) {
    bool expected = false;
    if (!draining_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    for (;;) {
      std::deque<Outgoing> batch;
      {
        std::lock_guard<std::mutex> lk(mu_);
        batch.swap(outbox_);
      }
      if (batch.empty()) break;
      for (Outgoing& m : batch) {
        try {
          if (m.close) m.conn->close(m.code, m.text);
          else m.conn->send_text(m.text);
        } catch (...) {
          // A failing transport must not wedge delivery for the session.
        }
      }
    }
    draining_.store(false, std::memory_order_release);
    // Anything queued after the last swap by a thread that found the flag
    // taken is ours to send.
    std::lock_guard<std::mutex> lk(mu_);
    if (outbox_.empty()) return;
  }
}

void ArenaSession::deliver() {
  flush();
  std::optional<ArenaResult> r;
  EndCallback cb;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!pending_result_) return;
    r = std::move(pending_result_);
    pending_result_.reset();
    cb = on_end_;
  }
  if (cb) cb(*r);
}

// ----------------------------------------------------------------- queries
ArenaState ArenaSession::state() const {
  std::lock_guard<std::mutex> lk(mu_);
  return engine_.state();
}

double ArenaSession::t() const {
  std::lock_guard<std::mutex> lk(mu_);
  return engine_.t();
}

double ArenaSession::speed() const {
  std::lock_guard<std::mutex> lk(mu_);
  return engine_.speed();
}

Json ArenaSession::info() const {
  std::lock_guard<std::mutex> lk(mu_);
  return Json::object({{"id", id_},
                       {"state", state_name(engine_.state())},
                       {"t", std::round(engine_.t() * 1000.0) / 1000.0},
                       {"report", engine_.report()}});
}

Json ArenaSession::config_json() const {
  std::lock_guard<std::mutex> lk(mu_);
  return engine_.config_json();
}

std::optional<ArenaResult> ArenaSession::result() const {
  std::lock_guard<std::mutex> lk(mu_);
  if (engine_.state() != ArenaState::Ended) return std::nullopt;
  return engine_.result();
}

ArenaSession::Clock::time_point ArenaSession::idle_since() const {
  std::lock_guard<std::mutex> lk(mu_);
  return idle_since_;
}

std::optional<ArenaSession::Clock::time_point> ArenaSession::ended_at() const {
  std::lock_guard<std::mutex> lk(mu_);
  return ended_at_;
}

void ArenaSession::set_end_callback(EndCallback cb) {
  std::lock_guard<std::mutex> lk(mu_);
  on_end_ = std::move(cb);
}

}  // namespace qm::app
