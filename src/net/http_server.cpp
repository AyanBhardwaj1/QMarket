#include "qm/net/http_server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "qm/net/http_parser.hpp"
#include "qm/net/websocket.hpp"

// Linux uses epoll + eventfd; everything else (or a build with
// -DQM_NET_USE_POLL, used to exercise the fallback) uses poll() + a pipe.
#if defined(__linux__) && !defined(QM_NET_USE_POLL)
#define QM_NET_EPOLL 1
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <poll.h>
#endif

namespace qm::net {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using std::chrono::milliseconds;

constexpr std::uint64_t kListenKey = 0;
constexpr std::uint64_t kWakeKey = 1;
constexpr std::uint64_t kFirstConnKey = 2;

constexpr std::size_t kReadChunk = 64 * 1024;
constexpr std::size_t kReadBudget = 256 * 1024;      // per connection per readiness event (fairness)
constexpr std::size_t kWsPullHighWater = 256 * 1024;  // stop draining a WebSocket outbox above this
constexpr int kLingerMs = 1000;                       // wait for the peer's FIN after our last response
constexpr int kAcceptBackoffMs = 100;                 // after EMFILE and friends
constexpr int kMaxAcceptsPerWake = 64;
constexpr int kMaxPollMs = 1000;
constexpr std::size_t kMaxStaticFileBytes = std::size_t{64} << 20;
constexpr int kStrandBatch = 16;  // callbacks run per strand turn before yielding the worker

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // SO_NOSIGPIPE is set on each socket instead
#endif

// Set on the I/O thread and the workers of a server, so stop() can tell that
// it is being called from inside one of them.
thread_local const void* tl_server = nullptr;

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

void set_thread_name(const char* name) {
#if defined(__linux__)
  pthread_setname_np(pthread_self(), name);
#elif defined(__APPLE__)
  pthread_setname_np(name);
#else
  (void)name;
#endif
}

bool set_nonblocking(int fd) {
  const int fl = ::fcntl(fd, F_GETFL, 0);
  return fl >= 0 && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

void set_cloexec(int fd) {
  const int fl = ::fcntl(fd, F_GETFD, 0);
  if (fl >= 0) ::fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

// ---------------------------------------------------------------------------
// Small string helpers
// ---------------------------------------------------------------------------

char lower_ascii(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string to_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = lower_ascii(c);
  return out;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  return true;
}

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

/// Case-insensitive membership of `token` in a comma-separated header value.
bool has_token(std::string_view value, std::string_view token) noexcept {
  while (true) {
    const std::size_t comma = value.find(',');
    if (iequals(trim(value.substr(0, comma)), token)) return true;
    if (comma == std::string_view::npos) return false;
    value.remove_prefix(comma + 1);
  }
}

/// Header lookup that distinguishes "absent" from "present but empty".
/// Names in a parsed request are already lower case.
const std::string* find_header(const HttpRequest& r, std::string_view lname) noexcept {
  for (const auto& [k, v] : r.headers)
    if (k == lname) return &v;
  return nullptr;
}

bool is_token_char(char c) noexcept {
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
  return std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool starts_with_path(std::string_view path, std::string_view prefix) noexcept {
  // "/api" matches "/api" and "/api/..." but not "/apix".
  return path == prefix || (path.size() > prefix.size() && path.substr(0, prefix.size()) == prefix &&
                            path[prefix.size()] == '/');
}

bool is_api_path(std::string_view p) noexcept { return starts_with_path(p, "/api"); }
bool is_ws_path(std::string_view p) noexcept { return starts_with_path(p, "/ws"); }

bool has_extension(std::string_view path) noexcept {
  const std::size_t slash = path.rfind('/');
  const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
  // Any dot counts, so dotfiles ("/.env") are 404 rather than the app shell.
  return name.find('.') != std::string_view::npos;
}

/// Methods that may change state, and therefore need a same-origin check.
/// Everything except the safe methods, so unknown methods are covered too.
bool is_unsafe_method(std::string_view m) noexcept {
  return !(m == "GET" || m == "HEAD" || m == "OPTIONS" || m == "TRACE");
}

bool requires_json_body(std::string_view m) noexcept { return m == "POST" || m == "PUT" || m == "PATCH"; }

bool is_json_content_type(std::string_view ct) noexcept {
  const std::size_t semi = ct.find(';');
  return iequals(trim(ct.substr(0, semi)), "application/json");
}

/// Any request asking for a WebSocket, whatever its method or path: used for
/// the Origin check, which must not depend on how well-formed the upgrade is.
bool wants_websocket(const HttpRequest& r) noexcept { return has_token(r.header("upgrade"), "websocket"); }

bool is_websocket_upgrade(const HttpRequest& r) noexcept {
  return r.method == "GET" && wants_websocket(r) && has_token(r.header("connection"), "upgrade");
}

bool etag_matches(std::string_view if_none_match, std::string_view etag) noexcept {
  if (if_none_match.empty()) return false;
  while (true) {
    const std::size_t comma = if_none_match.find(',');
    std::string_view e = trim(if_none_match.substr(0, comma));
    if (e == "*") return true;
    if (e.size() > 2 && e[0] == 'W' && e[1] == '/') e.remove_prefix(2);  // weak comparison (RFC 9110 §13.1.2)
    if (e == etag) return true;
    if (comma == std::string_view::npos) return false;
    if_none_match.remove_prefix(comma + 1);
  }
}

std::string_view error_code_for(int status) noexcept {
  switch (status) {
    case 400: return "bad_request";
    case 403: return "forbidden";
    case 404: return "not_found";
    case 405: return "method_not_allowed";
    case 408: return "request_timeout";
    case 413: return "payload_too_large";
    case 415: return "unsupported_media_type";
    case 426: return "upgrade_required";
    case 431: return "headers_too_large";
    case 501: return "not_implemented";
    case 503: return "unavailable";
    case 505: return "http_version_not_supported";
    default: return status >= 500 ? "internal" : "bad_request";
  }
}

/// The request's Host, reduced to characters that are safe inside a CSP
/// source expression; empty if anything else is present.
std::string csp_host_for(const HttpRequest& r) {
  const std::string* h = find_header(r, "host");
  if (!h || h->empty()) return {};
  for (const char c : *h) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                    c == '-' || c == ':' || c == '[' || c == ']';
    if (!ok) return {};
  }
  return to_lower(*h);
}

std::string format_peer(const sockaddr_storage& ss) {
  char buf[INET6_ADDRSTRLEN] = {0};
  if (ss.ss_family == AF_INET) {
    const auto& a = reinterpret_cast<const sockaddr_in&>(ss);
    ::inet_ntop(AF_INET, &a.sin_addr, buf, sizeof buf);
    return std::string(buf) + ":" + std::to_string(ntohs(a.sin_port));
  }
  if (ss.ss_family == AF_INET6) {
    const auto& a = reinterpret_cast<const sockaddr_in6&>(ss);
    ::inet_ntop(AF_INET6, &a.sin6_addr, buf, sizeof buf);
    return "[" + std::string(buf) + "]:" + std::to_string(ntohs(a.sin6_port));
  }
  return "?";
}

const std::string kNotBuiltPage =
    "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\"><title>QMarket Desk</title></head>\n"
    "<body><h1>QMarket Desk</h1>\n"
    "<p>The web UI was not built into this binary. Rebuild with the <code>web/</code> directory present to "
    "embed it, or start the server with a web root. The JSON API is available under <code>/api/</code>.</p>\n"
    "</body></html>\n";

// ---------------------------------------------------------------------------
// Waker: wakes the I/O loop from any thread, or from a signal handler.
// ---------------------------------------------------------------------------

class Waker {
 public:
  Waker() {
#ifdef QM_NET_EPOLL
    read_fd_ = write_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (read_fd_ < 0) throw_errno("eventfd");
#else
    int p[2];
    if (::pipe(p) != 0) throw_errno("pipe");
    for (int fd : p) {
      set_nonblocking(fd);
      set_cloexec(fd);
    }
    read_fd_ = p[0];
    write_fd_ = p[1];
#endif
  }
  ~Waker() {
    ::close(read_fd_);
    if (write_fd_ != read_fd_) ::close(write_fd_);
  }
  Waker(const Waker&) = delete;
  Waker& operator=(const Waker&) = delete;

  int fd() const noexcept { return read_fd_; }

  /// Async-signal-safe: one write(2), errno preserved. A full pipe or a
  /// saturated eventfd counter already means "readable", so EAGAIN is fine.
  void notify() const noexcept {
    const int saved = errno;
#ifdef QM_NET_EPOLL
    const std::uint64_t one = 1;
    const ssize_t r = ::write(write_fd_, &one, sizeof one);
#else
    const char one = 1;
    const ssize_t r = ::write(write_fd_, &one, 1);
#endif
    (void)r;
    errno = saved;
  }

  void drain() const noexcept {
    char buf[64];
    while (::read(read_fd_, buf, sizeof buf) > 0) {
    }
  }

 private:
  int read_fd_ = -1;
  int write_fd_ = -1;
};

// ---------------------------------------------------------------------------
// Poller: level-triggered readiness over (fd, key) registrations.
// ---------------------------------------------------------------------------

struct PollEvent {
  std::uint64_t key = 0;
  bool readable = false, writable = false, hangup = false, error = false;
};

#ifdef QM_NET_EPOLL
class Poller {
 public:
  Poller() : fd_(::epoll_create1(EPOLL_CLOEXEC)) {
    if (fd_ < 0) throw_errno("epoll_create1");
  }
  ~Poller() { ::close(fd_); }
  Poller(const Poller&) = delete;
  Poller& operator=(const Poller&) = delete;

  bool add(int fd, std::uint64_t key, bool rd, bool wr) { return ctl(EPOLL_CTL_ADD, fd, key, rd, wr); }
  bool modify(int fd, std::uint64_t key, bool rd, bool wr) { return ctl(EPOLL_CTL_MOD, fd, key, rd, wr); }
  void remove(int fd) { ::epoll_ctl(fd_, EPOLL_CTL_DEL, fd, nullptr); }

  void wait(std::vector<PollEvent>& out, int timeout_ms) {
    out.clear();
    epoll_event evs[256];
    const int n = ::epoll_wait(fd_, evs, 256, timeout_ms);
    if (n < 0) {
      if (errno == EINTR) return;
      throw_errno("epoll_wait");
    }
    for (int i = 0; i < n; ++i) {
      const std::uint32_t e = evs[i].events;
      out.push_back(PollEvent{evs[i].data.u64, (e & EPOLLIN) != 0, (e & EPOLLOUT) != 0, (e & EPOLLHUP) != 0,
                              (e & EPOLLERR) != 0});
    }
  }

 private:
  bool ctl(int op, int fd, std::uint64_t key, bool rd, bool wr) {
    epoll_event ev{};
    ev.events = (rd ? static_cast<std::uint32_t>(EPOLLIN) : 0u) | (wr ? static_cast<std::uint32_t>(EPOLLOUT) : 0u);
    ev.data.u64 = key;
    return ::epoll_ctl(fd_, op, fd, &ev) == 0;
  }
  int fd_;
};
#else
class Poller {
 public:
  bool add(int fd, std::uint64_t key, bool rd, bool wr) {
    fds_[fd] = Entry{key, rd, wr};
    return true;
  }
  bool modify(int fd, std::uint64_t key, bool rd, bool wr) { return add(fd, key, rd, wr); }
  void remove(int fd) { fds_.erase(fd); }

  void wait(std::vector<PollEvent>& out, int timeout_ms) {
    out.clear();
    pfds_.clear();
    keys_.clear();
    for (const auto& [fd, e] : fds_) {
      pollfd p{};
      p.fd = fd;
      p.events = static_cast<short>((e.rd ? POLLIN : 0) | (e.wr ? POLLOUT : 0));
      pfds_.push_back(p);
      keys_.push_back(e.key);
    }
    const int n = ::poll(pfds_.data(), static_cast<nfds_t>(pfds_.size()), timeout_ms);
    if (n < 0) {
      if (errno == EINTR) return;
      throw_errno("poll");
    }
    for (std::size_t i = 0; i < pfds_.size(); ++i) {
      const short r = pfds_[i].revents;
      if (r == 0) continue;
      out.push_back(PollEvent{keys_[i], (r & POLLIN) != 0, (r & POLLOUT) != 0, (r & POLLHUP) != 0,
                              (r & (POLLERR | POLLNVAL)) != 0});
    }
  }

 private:
  struct Entry {
    std::uint64_t key;
    bool rd, wr;
  };
  std::unordered_map<int, Entry> fds_;
  std::vector<pollfd> pfds_;
  std::vector<std::uint64_t> keys_;
};
#endif

// ---------------------------------------------------------------------------
// Worker pool and strands
// ---------------------------------------------------------------------------

class WorkerPool {
 public:
  WorkerPool() = default;
  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;
  ~WorkerPool() { shutdown(); }

  void start(unsigned n, const void* owner) {
    owner_ = owner;
    threads_.reserve(n);
    for (unsigned i = 0; i < n; ++i) threads_.emplace_back([this] { run(); });
  }

  void post(std::function<void()> task) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!joined_) {
        q_.push_back(std::move(task));
        cv_.notify_one();
        return;
      }
    }
    // The pool is gone (final teardown): run inline. Nothing else can be
    // running at that point, so ordering guarantees still hold.
    run_task(task);
  }

  /// Runs everything already queued (and anything those tasks post), then
  /// joins the threads. Idempotent.
  void shutdown() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (joined_) return;
      stopping_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_)
      if (t.joinable()) t.join();
    std::deque<std::function<void()>> rest;
    {
      std::lock_guard<std::mutex> lk(mu_);
      joined_ = true;
      rest.swap(q_);
    }
    for (auto& t : rest) run_task(t);
  }

 private:
  void run() {
    tl_server = owner_;
    set_thread_name("qm-http-worker");
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return stopping_ || !q_.empty(); });
        if (q_.empty()) return;
        task = std::move(q_.front());
        q_.pop_front();
      }
      run_task(task);
    }
  }
  static void run_task(std::function<void()>& t) noexcept {
    try {
      t();
    } catch (...) {
    }
  }

  const void* owner_ = nullptr;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> q_;
  bool stopping_ = false;
  bool joined_ = false;
  std::vector<std::thread> threads_;
};

/// Serialises tasks on the pool: FIFO, at most one running at a time. After
/// kStrandBatch tasks the strand re-queues itself so one busy WebSocket
/// cannot monopolise a worker.
class Strand : public std::enable_shared_from_this<Strand> {
 public:
  explicit Strand(WorkerPool& pool) : pool_(pool) {}

  void post(std::function<void()> f) {
    bool schedule = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      q_.push_back(std::move(f));
      if (!running_) running_ = schedule = true;
    }
    if (schedule) pool_.post([self = shared_from_this()] { self->drain(); });
  }

 private:
  void drain() {
    for (int i = 0; i < kStrandBatch; ++i) {
      std::function<void()> f;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (q_.empty()) {
          running_ = false;
          return;
        }
        f = std::move(q_.front());
        q_.pop_front();
      }
      try {
        f();
      } catch (...) {
      }
    }
    pool_.post([self = shared_from_this()] { self->drain(); });
  }

  WorkerPool& pool_;
  std::mutex mu_;
  std::deque<std::function<void()>> q_;
  bool running_ = false;
};

// ---------------------------------------------------------------------------
// Cross-thread hand-off into the I/O loop
// ---------------------------------------------------------------------------

class WsConnectionImpl;

struct ResponseMeta {
  bool head = false;          // HEAD request: headers only
  bool static_asset = false;  // revalidated asset (no-cache) rather than API data (no-store)
  std::string csp_host;       // Host for the CSP connect-src
};

/// A finished request, produced on a worker and consumed by the I/O thread.
struct Completion {
  std::uint64_t conn_id = 0;
  HttpResponse response;
  /// Embedded assets are sent straight from static storage, without a copy.
  std::string_view static_body;
  bool use_static_body = false;
  ResponseMeta meta;
  /// Set for an accepted WebSocket upgrade.
  std::shared_ptr<WsConnectionImpl> ws_conn;
  std::shared_ptr<WsSession> ws_session;
};

/// State shared between the I/O loop and everything that talks to it. It is
/// reference-counted because application code may keep a WsConnection after
/// the server is gone; the eventfd stays valid until the last reference.
class LoopShared {
 public:
  Waker waker;
  std::atomic<bool> stop_requested{false};

  void post_completion(Completion&& c) {
    push([&] { completions_.push_back(std::move(c)); });
  }
  void post_ws_ready(std::uint64_t id) {
    push([&] { ready_.push_back(id); });
  }
  void post_resume(std::uint64_t id) {
    push([&] { resume_.push_back(id); });
  }

  void take(std::vector<Completion>& completions, std::vector<std::uint64_t>& ready,
            std::vector<std::uint64_t>& resume) {
    completions.clear();
    ready.clear();
    resume.clear();
    std::lock_guard<std::mutex> lk(mu_);
    completions.swap(completions_);
    ready.swap(ready_);
    resume.swap(resume_);
    signalled_ = false;
  }

 private:
  template <class F>
  void push(F&& f) {
    bool wake = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      f();
      wake = !signalled_;
      signalled_ = true;
    }
    if (wake) waker.notify();
  }

  std::mutex mu_;
  std::vector<Completion> completions_;
  std::vector<std::uint64_t> ready_, resume_;
  bool signalled_ = false;
};

/// The application's handle on a WebSocket. Frames are encoded on the
/// calling thread into a bounded outbox that the I/O thread drains.
class WsConnectionImpl final : public WsConnection {
 public:
  WsConnectionImpl(std::shared_ptr<LoopShared> loop, std::uint64_t id, std::size_t max_buffer)
      : loop_(std::move(loop)), id_(id), max_buffer_(max_buffer) {}

  bool send_text(std::string_view message) override {
    if (!ws::is_valid_utf8(message)) return false;  // a browser would fail the connection
    std::unique_lock<std::mutex> lk(mu_);
    if (state_.load(std::memory_order_relaxed) != kOpen) return false;
    const std::size_t frame = ws::frame_header_size(message.size(), false) + message.size();
    if (!outbox_.empty() && outbox_.size() + frame > max_buffer_) {
      // The peer is not keeping up. Dropping messages would silently corrupt
      // a stream, so the connection is dropped instead.
      overflow_.store(true, std::memory_order_release);
      state_.store(kClosed, std::memory_order_release);
      outbox_.clear();
      lk.unlock();
      loop_->post_ws_ready(id_);
      return false;
    }
    ws::append_frame(outbox_, ws::Opcode::Text, message);
    notify(lk);
    return true;
  }

  void close(std::uint16_t code, std::string_view reason) override {
    std::unique_lock<std::mutex> lk(mu_);
    if (state_.load(std::memory_order_relaxed) != kOpen) return;
    state_.store(kClosing, std::memory_order_release);
    close_code_ = ws::valid_close_code(code) ? code : ws::close_code::kNormal;
    close_reason_ = std::string(reason);
    close_requested_ = true;
    notify(lk);
  }

  bool is_open() const noexcept override { return state_.load(std::memory_order_acquire) == kOpen; }

  // --- I/O thread side ---------------------------------------------------
  struct Pulled {
    std::string frames;
    bool close_requested = false;
    std::uint16_t code = ws::close_code::kNormal;
    std::string reason;
  };
  Pulled pull() {
    Pulled p;
    std::lock_guard<std::mutex> lk(mu_);
    p.frames.swap(outbox_);
    if (close_requested_) {
      p.close_requested = true;
      p.code = close_code_;
      p.reason = std::move(close_reason_);
      close_requested_ = false;
    }
    notified_ = false;
    return p;
  }
  bool overflowed() const noexcept { return overflow_.load(std::memory_order_acquire); }
  /// The server began the closing handshake: sends fail from now on.
  void set_closing() noexcept {
    int open = kOpen;
    state_.compare_exchange_strong(open, kClosing, std::memory_order_acq_rel);
  }
  /// The connection is gone; anything still queued is dropped.
  void set_closed() noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    state_.store(kClosed, std::memory_order_release);
    outbox_.clear();
    close_requested_ = false;
  }

 private:
  void notify(std::unique_lock<std::mutex>& lk) {
    if (notified_) return;
    notified_ = true;
    lk.unlock();
    loop_->post_ws_ready(id_);
  }

  static constexpr int kOpen = 0, kClosing = 1, kClosed = 2;
  std::shared_ptr<LoopShared> loop_;
  const std::uint64_t id_;
  const std::size_t max_buffer_;
  std::mutex mu_;
  std::string outbox_;
  bool notified_ = false;  // a wake-up is pending in the loop for this connection
  bool close_requested_ = false;
  std::uint16_t close_code_ = ws::close_code::kNormal;
  std::string close_reason_;
  std::atomic<int> state_{kOpen};
  std::atomic<bool> overflow_{false};
};

void safe_on_close(const std::shared_ptr<WsSession>& s) noexcept {
  try {
    s->on_close();
  } catch (...) {
  }
}

// ---------------------------------------------------------------------------
// Per-connection state (owned by the I/O thread)
// ---------------------------------------------------------------------------

/// Output as a list of chunks written with one sendmsg(2): response heads
/// and bodies are never concatenated, and embedded assets are referenced in
/// place.
class WriteQueue {
 public:
  bool empty() const noexcept { return bytes_ == 0; }
  std::size_t bytes() const noexcept { return bytes_; }

  void push(std::string s) {
    if (s.empty()) return;
    bytes_ += s.size();
    chunks_.push_back(Chunk{std::move(s), {}, true});
  }
  void push_view(std::string_view v) {
    if (v.empty()) return;
    bytes_ += v.size();
    chunks_.push_back(Chunk{{}, v, false});
  }

  int fill(iovec* iov, int max) const noexcept {
    int n = 0;
    std::size_t skip = offset_;
    for (const Chunk& c : chunks_) {
      if (n == max) break;
      const std::string_view d = c.data();
      iov[n].iov_base = const_cast<char*>(d.data() + skip);
      iov[n].iov_len = d.size() - skip;
      skip = 0;
      ++n;
    }
    return n;
  }

  void consume(std::size_t n) noexcept {
    bytes_ -= n;
    while (n > 0) {
      const std::size_t left = chunks_.front().data().size() - offset_;
      if (n < left) {
        offset_ += n;
        return;
      }
      n -= left;
      offset_ = 0;
      chunks_.pop_front();
    }
  }

  void clear() noexcept {
    chunks_.clear();
    offset_ = bytes_ = 0;
  }

 private:
  struct Chunk {
    std::string owned;
    std::string_view view;
    bool is_owned;
    std::string_view data() const noexcept { return is_owned ? std::string_view(owned) : view; }
  };
  std::deque<Chunk> chunks_;
  std::size_t offset_ = 0;
  std::size_t bytes_ = 0;
};

/// Inbound bytes delivered to a session but not yet processed by it.
struct InboundGauge {
  std::atomic<std::size_t> bytes{0};
  std::atomic<bool> paused{false};
};

struct WsState {
  explicit WsState(ws::DecoderOptions o) : decoder(o) {}
  ws::Decoder decoder;
  std::shared_ptr<WsConnectionImpl> conn;
  std::shared_ptr<WsSession> session;
  std::shared_ptr<Strand> strand;
  std::shared_ptr<InboundGauge> gauge;
  bool close_sent = false;      // our Close frame is queued
  bool close_received = false;  // the peer's Close (or a protocol error) ended input
  bool finished = false;        // on_close has been scheduled
  bool pull_deferred = false;   // outbox not drained because the socket is backed up
  bool read_paused = false;     // the session is behind; input is not read
  bool ping_outstanding = false;
  std::uint64_t pings = 0;
  TimePoint last_rx{}, ping_sent{}, close_deadline{};
};

enum class Phase : std::uint8_t {
  Reading,    // waiting for (the rest of) a request
  Busy,       // a worker owns the request; the socket is not read
  Writing,    // sending a response
  WebSocket,  // upgraded
  Lingering,  // final response sent and write side shut; draining until the peer's FIN
};

struct Conn {
  explicit Conn(HttpParserLimits limits) : parser(limits) {}
  std::uint64_t id = 0;
  int fd = -1;
  std::string remote;
  Phase phase = Phase::Reading;
  HttpParser parser;
  std::string in;  // read but not yet consumed by the parser (pipelined bytes)
  WriteQueue out;
  bool dead = false, peer_eof = false, close_after_write = false;
  bool read_interest = false, write_interest = false;
  bool prechecked = false, continue_sent = false, in_drive = false;
  bool keep_alive = false;
  TimePoint last_activity{}, last_write{}, linger_deadline{};
  std::string log_method, log_path;
  TimePoint request_start{};
  std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
  std::unique_ptr<WsState> ws;
};

struct RequestInfo {
  std::uint64_t conn_id = 0;
  int http_minor = 1;
  std::shared_ptr<std::atomic<bool>> alive;
};

}  // namespace

// ===========================================================================
// HttpServer::Impl
// ===========================================================================

struct HttpServer::Impl {
  Impl(ServerConfig c, const Router& r);
  ~Impl();

  void start();
  void stop();
  void wait();
  void request_stop() noexcept {
    shared_->stop_requested.store(true);
    shared_->waker.notify();
  }
  ServerStats stats() const;

  // --- I/O thread ---------------------------------------------------------
  void run();
  void loop();
  void open_listener();
  void compute_allowed_hosts();
  void accept_ready();
  void reject_at_capacity(int fd);
  void process_shared();
  void on_conn_event(Conn& c, const PollEvent& ev);
  void on_readable(Conn& c);
  void on_bytes(Conn& c, std::string_view data);
  void on_eof(Conn& c);
  void drive(Conn& c);
  std::optional<HttpResponse> precheck_headers(const HttpParser& p) const;
  std::optional<HttpResponse> precheck_body(const HttpParser& p) const;
  void dispatch(Conn& c);
  void respond_now(Conn& c, HttpResponse r, bool close);
  void on_completion(Completion& comp);
  void queue_response(Conn& c, HttpResponse& r, const ResponseMeta& meta, const std::string_view* static_body,
                      bool keep_alive);
  void append_head(std::string& out, const HttpResponse& r, const ResponseMeta& m, std::size_t body_len,
                   bool keep_alive);
  void flush(Conn& c);
  void on_drained(Conn& c);
  void begin_close(Conn& c);
  void teardown(Conn& c);
  void finish_ws(Conn& c);
  void update_interest(Conn& c);
  bool wants_read(const Conn& c) const noexcept;
  void start_websocket(Conn& c, Completion& comp);
  void ws_input(Conn& c, std::string_view data);
  void deliver(Conn& c, std::string text);
  void pump_outbox(Conn& c);
  void send_ws_close(Conn& c, std::uint16_t code, std::string_view reason, bool wait_reply);
  void sweep();
  void ws_timers(Conn& c);
  void begin_shutdown();
  void reap();
  void note_deadline(TimePoint t) noexcept { next_deadline_ = std::min(next_deadline_, t); }
  Conn* find_conn(std::uint64_t id) noexcept;
  const std::string& date_header();

  // --- workers ------------------------------------------------------------
  Completion process(HttpRequest& req, const RequestInfo& info);
  void process_ws(HttpRequest& req, const RequestInfo& info, Completion& out);
  void serve_static(const HttpRequest& req, Completion& out);
  void serve_disk(const HttpRequest& req, Completion& out);
  std::optional<std::string> read_web_file(std::string_view rel, std::string& name) const;

  // --- any thread ---------------------------------------------------------
  bool host_allowed(std::string_view host) const;
  bool origin_allowed(std::string_view origin) const;
  void log_line(std::string_view line) const;
  void log_access(const Conn& c, int status, std::size_t bytes);

  ServerConfig cfg_;
  const Router& router_;
  std::shared_ptr<LoopShared> shared_ = std::make_shared<LoopShared>();
  Poller poller_;
  WorkerPool pool_;
  int listen_fd_ = -1;
  std::atomic<std::uint16_t> port_{0};
  std::thread io_thread_;

  // Immutable after start().
  std::unordered_map<std::string_view, const StaticAsset*> assets_;
  fs::path web_root_;
  std::vector<std::string> allowed_hosts_;
  HttpParserLimits limits_;
  milliseconds idle_{}, ping_interval_{};
  std::size_t inbound_high_ = 0, inbound_low_ = 0;

  // I/O thread only.
  std::unordered_map<std::uint64_t, std::unique_ptr<Conn>> conns_;
  std::uint64_t next_id_ = kFirstConnKey;
  std::vector<std::uint64_t> dead_;
  std::vector<char> read_buf_ = std::vector<char>(kReadChunk);
  std::vector<ws::Event> ws_events_;
  std::vector<Completion> completions_;
  std::vector<std::uint64_t> ready_, resume_;
  TimePoint now_{}, next_deadline_ = TimePoint::max();
  bool stopping_ = false;
  TimePoint stop_deadline_{};
  bool accept_paused_ = false;
  TimePoint accept_resume_at_{};
  std::size_t open_ = 0;
  std::string date_;
  std::time_t date_sec_ = 0;

  // Lifecycle.
  std::mutex life_mu_;
  std::condition_variable life_cv_;
  bool started_ = false, finished_ = false;
  std::mutex join_mu_;

  // Statistics.
  std::atomic<std::uint64_t> st_accepted_{0}, st_rejected_{0}, st_requests_{0}, st_ws_{0}, st_in_{0}, st_out_{0};
  std::atomic<std::size_t> st_open_{0};
  mutable std::mutex log_mu_;
};

HttpServer::Impl::Impl(ServerConfig c, const Router& r) : cfg_(std::move(c)), router_(r) {
  limits_.max_header_bytes = cfg_.max_header_bytes;
  limits_.max_body_bytes = cfg_.max_body_bytes;
  constexpr auto kForever = milliseconds(std::int64_t{365} * 24 * 3600 * 1000);
  idle_ = cfg_.idle_timeout_ms > 0 ? milliseconds(cfg_.idle_timeout_ms) : kForever;
  ping_interval_ = cfg_.ws_ping_interval_ms > 0 ? milliseconds(cfg_.ws_ping_interval_ms) : kForever;
  inbound_high_ = std::max<std::size_t>(4 * cfg_.max_ws_message_bytes, std::size_t{1} << 20);
  inbound_low_ = inbound_high_ / 4;
  for (const StaticAsset& a : cfg_.assets) assets_.emplace(a.path, &a);
}

HttpServer::Impl::~Impl() {
  if (listen_fd_ >= 0) ::close(listen_fd_);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void HttpServer::Impl::start() {
  {
    std::lock_guard<std::mutex> lk(life_mu_);
    if (started_) throw std::logic_error("HttpServer::start: a server can only be started once");
  }
  if (!cfg_.web_root.empty()) {
    std::error_code ec;
    fs::path canon = fs::canonical(cfg_.web_root, ec);
    if (!ec && !fs::is_directory(canon, ec)) ec = std::make_error_code(std::errc::not_a_directory);
    if (ec) throw std::system_error(ec, "web root " + cfg_.web_root.string());
    web_root_ = std::move(canon);
  }
  open_listener();
  compute_allowed_hosts();
  if (!poller_.add(listen_fd_, kListenKey, true, false) || !poller_.add(shared_->waker.fd(), kWakeKey, true, false))
    throw_errno("register listener");
  const unsigned n = cfg_.threads ? cfg_.threads : std::max(2u, std::thread::hardware_concurrency());
  pool_.start(n, this);
  try {
    io_thread_ = std::thread([this] { run(); });
  } catch (...) {
    pool_.shutdown();
    throw;
  }
  std::lock_guard<std::mutex> lk(life_mu_);
  started_ = true;
}

void HttpServer::Impl::stop() {
  request_stop();
  if (tl_server == this) return;  // from a handler or callback: the I/O thread does the rest
  std::lock_guard<std::mutex> lk(join_mu_);
  if (io_thread_.joinable()) io_thread_.join();
}

void HttpServer::Impl::wait() {
  std::unique_lock<std::mutex> lk(life_mu_);
  life_cv_.wait(lk, [&] { return !started_ || finished_; });
}

ServerStats HttpServer::Impl::stats() const {
  ServerStats s;
  s.connections_accepted = st_accepted_.load(std::memory_order_relaxed);
  s.connections_rejected = st_rejected_.load(std::memory_order_relaxed);
  s.requests = st_requests_.load(std::memory_order_relaxed);
  s.ws_sessions = st_ws_.load(std::memory_order_relaxed);
  s.bytes_in = st_in_.load(std::memory_order_relaxed);
  s.bytes_out = st_out_.load(std::memory_order_relaxed);
  s.open_connections = st_open_.load(std::memory_order_relaxed);
  return s;
}

void HttpServer::Impl::open_listener() {
  std::string host = cfg_.host;
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
  sockaddr_storage ss{};
  socklen_t len = 0;
  auto* v4 = reinterpret_cast<sockaddr_in*>(&ss);
  auto* v6 = reinterpret_cast<sockaddr_in6*>(&ss);
  if (host == "localhost") host = "127.0.0.1";
  if (::inet_pton(AF_INET, host.c_str(), &v4->sin_addr) == 1) {
    v4->sin_family = AF_INET;
    v4->sin_port = htons(cfg_.port);
    len = sizeof(sockaddr_in);
  } else if (::inet_pton(AF_INET6, host.c_str(), &v6->sin6_addr) == 1) {
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(cfg_.port);
    len = sizeof(sockaddr_in6);
  } else {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (rc != 0 || !res)
      throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                              "cannot resolve '" + host + "': " + ::gai_strerror(rc));
    std::memcpy(&ss, res->ai_addr, res->ai_addrlen);
    len = static_cast<socklen_t>(res->ai_addrlen);
    ::freeaddrinfo(res);
    if (ss.ss_family == AF_INET) v4->sin_port = htons(cfg_.port);
    else v6->sin6_port = htons(cfg_.port);
  }

  const int fd = ::socket(ss.ss_family, SOCK_STREAM, 0);
  if (fd < 0) throw_errno("socket");
  auto fail = [fd](const std::string& what) {
    const int err = errno;
    ::close(fd);
    errno = err;
    throw_errno(what);
  };
  set_cloexec(fd);
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (!set_nonblocking(fd)) fail("fcntl");
  const std::string where = cfg_.host + ":" + std::to_string(cfg_.port);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&ss), len) != 0) fail("bind " + where);
  if (::listen(fd, SOMAXCONN) != 0) fail("listen " + where);
  sockaddr_storage bound{};
  socklen_t blen = sizeof bound;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) fail("getsockname");
  const std::uint16_t p = bound.ss_family == AF_INET ? ntohs(reinterpret_cast<sockaddr_in&>(bound).sin_port)
                                                     : ntohs(reinterpret_cast<sockaddr_in6&>(bound).sin6_port);
  listen_fd_ = fd;
  port_.store(p);
}

void HttpServer::Impl::compute_allowed_hosts() {
  const std::string p = std::to_string(port_.load());
  std::string own = cfg_.host;
  if (own.find(':') != std::string::npos && own.front() != '[') own = "[" + own + "]";  // IPv6 literal
  for (const std::string& h : {std::string("127.0.0.1"), std::string("localhost"), std::string("[::1]"), own}) {
    allowed_hosts_.push_back(to_lower(h) + ":" + p);
    if (p == "80") allowed_hosts_.push_back(to_lower(h));  // browsers omit the default port
  }
  for (const std::string& h : cfg_.extra_allowed_hosts) allowed_hosts_.push_back(to_lower(h));
}

bool HttpServer::Impl::host_allowed(std::string_view host) const {
  const std::string h = to_lower(trim(host));
  return std::find(allowed_hosts_.begin(), allowed_hosts_.end(), h) != allowed_hosts_.end();
}

bool HttpServer::Impl::origin_allowed(std::string_view origin) const {
  const std::string o = to_lower(trim(origin));
  constexpr std::string_view kScheme = "http://";
  if (o.size() <= kScheme.size() || o.compare(0, kScheme.size(), kScheme) != 0) return false;
  return host_allowed(std::string_view(o).substr(kScheme.size()));
}

void HttpServer::Impl::log_line(std::string_view line) const {
  if (!cfg_.log) return;
  std::lock_guard<std::mutex> lk(log_mu_);
  try {
    cfg_.log(line);
  } catch (...) {
  }
}

void HttpServer::Impl::log_access(const Conn& c, int status, std::size_t bytes) {
  if (!cfg_.log) return;
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - c.request_start).count();
  char tail[96];
  std::snprintf(tail, sizeof tail, " %d %zu %.2fms", status, bytes, ms);
  std::string line = c.remote;
  line += ' ';
  line += c.log_method.empty() ? "-" : c.log_method;
  line += ' ';
  line += c.log_path.empty() ? "-" : c.log_path;
  line += tail;
  log_line(line);
}

// ---------------------------------------------------------------------------
// The loop
// ---------------------------------------------------------------------------

void HttpServer::Impl::run() {
  tl_server = this;
  set_thread_name("qm-http-io");
  try {
    loop();
  } catch (const std::exception& e) {
    log_line(std::string("http: I/O loop failed: ") + e.what());
  } catch (...) {
    log_line("http: I/O loop failed");
  }
  // Whatever is left goes now. Every WebSocket gets its on_close queued on
  // its strand before the pool drains, so it runs after any pending
  // on_message and before the threads are joined.
  stopping_ = true;
  for (auto& kv : conns_) teardown(*kv.second);
  reap();
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  pool_.shutdown();
  // Upgrades accepted by a worker after their connection was already gone.
  shared_->take(completions_, ready_, resume_);
  for (Completion& comp : completions_) {
    if (comp.ws_session) {
      comp.ws_conn->set_closed();
      safe_on_close(comp.ws_session);
    }
  }
  completions_.clear();
  {
    std::lock_guard<std::mutex> lk(life_mu_);
    finished_ = true;
  }
  life_cv_.notify_all();
}

void HttpServer::Impl::loop() {
  std::vector<PollEvent> events;
  events.reserve(256);
  now_ = Clock::now();
  for (;;) {
    if (!stopping_ && shared_->stop_requested.load()) begin_shutdown();
    if (stopping_ && conns_.empty()) return;

    int timeout = kMaxPollMs;
    if (next_deadline_ != TimePoint::max()) {
      const auto left = std::chrono::ceil<milliseconds>(next_deadline_ - now_).count();
      timeout = static_cast<int>(std::clamp<std::int64_t>(left, 0, kMaxPollMs));
    }
    poller_.wait(events, timeout);
    now_ = Clock::now();

    for (const PollEvent& ev : events) {
      if (ev.key == kListenKey) {
        if (!stopping_) accept_ready();
      } else if (ev.key == kWakeKey) {
        shared_->waker.drain();
        process_shared();
      } else if (Conn* c = find_conn(ev.key)) {
        on_conn_event(*c, ev);
      }
    }
    if (now_ >= next_deadline_) sweep();
    reap();
  }
}

Conn* HttpServer::Impl::find_conn(std::uint64_t id) noexcept {
  auto it = conns_.find(id);
  if (it == conns_.end() || it->second->dead) return nullptr;
  return it->second.get();
}

void HttpServer::Impl::reap() {
  for (std::uint64_t id : dead_) conns_.erase(id);
  dead_.clear();
}

const std::string& HttpServer::Impl::date_header() {
  const std::time_t t = std::time(nullptr);
  if (t != date_sec_ || date_.empty()) {
    static constexpr const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    std::tm tm{};
    ::gmtime_r(&t, &tm);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%s, %02d %s %04d %02d:%02d:%02d GMT", kDays[tm.tm_wday % 7], tm.tm_mday,
                  kMonths[tm.tm_mon % 12], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
    date_ = buf;
    date_sec_ = t;
  }
  return date_;
}

void HttpServer::Impl::process_shared() {
  shared_->take(completions_, ready_, resume_);
  for (Completion& comp : completions_) on_completion(comp);
  completions_.clear();
  for (std::uint64_t id : ready_) {
    Conn* c = find_conn(id);
    if (c && c->phase == Phase::WebSocket) pump_outbox(*c);
  }
  for (std::uint64_t id : resume_) {
    Conn* c = find_conn(id);
    if (c && c->ws && c->ws->read_paused) {
      c->ws->read_paused = false;
      update_interest(*c);
      note_deadline(c->ws->last_rx + ping_interval_);  // timers were idle while paused
    }
  }
}

// ---------------------------------------------------------------------------
// Accepting
// ---------------------------------------------------------------------------

void HttpServer::Impl::accept_ready() {
  for (int i = 0; i < kMaxAcceptsPerWake; ++i) {
    sockaddr_storage ss{};
    socklen_t len = sizeof ss;
#ifdef __linux__
    const int fd = ::accept4(listen_fd_, reinterpret_cast<sockaddr*>(&ss), &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    const int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&ss), &len);
    if (fd >= 0) {
      set_nonblocking(fd);
      set_cloexec(fd);
    }
#endif
    if (fd < 0) {
      const int err = errno;  // log_line runs application code
      if (err == EINTR || err == ECONNABORTED) continue;
      if (err == EAGAIN || err == EWOULDBLOCK) return;
      log_line(std::string("http: accept: ") + std::strerror(err));
      if (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM) {
        // Out of descriptors: the listener would stay readable and spin the
        // loop, so stop watching it for a moment.
        accept_paused_ = true;
        accept_resume_at_ = now_ + milliseconds(kAcceptBackoffMs);
        poller_.modify(listen_fd_, kListenKey, false, false);
        note_deadline(accept_resume_at_);
      }
      return;
    }
    if (open_ >= cfg_.max_connections) {
      reject_at_capacity(fd);
      continue;
    }
    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    auto c = std::make_unique<Conn>(limits_);
    c->id = next_id_++;
    c->fd = fd;
    c->remote = format_peer(ss);
    c->last_activity = now_;
    if (!poller_.add(fd, c->id, true, false)) {
      log_line(std::string("http: epoll_ctl: ") + std::strerror(errno));
      ::close(fd);
      continue;
    }
    c->read_interest = true;
    note_deadline(now_ + idle_);
    conns_.emplace(c->id, std::move(c));
    ++open_;
    st_open_.store(open_, std::memory_order_relaxed);
    st_accepted_.fetch_add(1, std::memory_order_relaxed);
  }
}

void HttpServer::Impl::reject_at_capacity(int fd) {
  st_rejected_.fetch_add(1, std::memory_order_relaxed);
  // Read whatever already arrived, so closing does not turn into a reset
  // that could destroy the 503 before the client reads it.
  char sink[4096];
  while (::recv(fd, sink, sizeof sink, 0) > 0) {
  }
  HttpResponse r = HttpResponse::error(503, "unavailable", "connection limit reached");
  r.set_header("Retry-After", "1");
  std::string out;
  append_head(out, r, ResponseMeta{}, r.body.size(), false);
  out += r.body;
  const ssize_t w = ::send(fd, out.data(), out.size(), kSendFlags);
  (void)w;
  ::shutdown(fd, SHUT_WR);
  ::close(fd);
  log_line("http: connection limit reached, refused a connection");
}

// ---------------------------------------------------------------------------
// Reading and HTTP request handling
// ---------------------------------------------------------------------------

bool HttpServer::Impl::wants_read(const Conn& c) const noexcept {
  if (c.dead || c.peer_eof) return false;
  switch (c.phase) {
    case Phase::Reading:
    case Phase::Lingering:
      return true;
    case Phase::WebSocket:
      return !c.ws->read_paused && !c.ws->close_received;
    default:
      return false;
  }
}

void HttpServer::Impl::update_interest(Conn& c) {
  if (c.dead) return;
  const bool rd = wants_read(c), wr = !c.out.empty();
  if (rd == c.read_interest && wr == c.write_interest) return;
  c.read_interest = rd;
  c.write_interest = wr;
  if (!poller_.modify(c.fd, c.id, rd, wr)) teardown(c);
}

void HttpServer::Impl::on_conn_event(Conn& c, const PollEvent& ev) {
  if (ev.error) {
    teardown(c);
    return;
  }
  if (ev.writable) flush(c);
  if (!c.dead && ev.hangup) {
    // Both directions are gone; read what is left (it may hold a Close
    // frame or EOF) and finish.
    if (wants_read(c)) on_readable(c);
    teardown(c);
    return;
  }
  if (!c.dead && ev.readable) on_readable(c);
  update_interest(c);
}

void HttpServer::Impl::on_readable(Conn& c) {
  std::size_t total = 0;
  while (wants_read(c) && total < kReadBudget) {
    const ssize_t n = ::recv(c.fd, read_buf_.data(), read_buf_.size(), 0);
    if (n > 0) {
      total += static_cast<std::size_t>(n);
      st_in_.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
      c.last_activity = now_;
      on_bytes(c, std::string_view(read_buf_.data(), static_cast<std::size_t>(n)));
      continue;
    }
    if (n == 0) {
      on_eof(c);
      return;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return;
    teardown(c);  // ECONNRESET and friends
    return;
  }
}

void HttpServer::Impl::on_bytes(Conn& c, std::string_view data) {
  switch (c.phase) {
    case Phase::Reading:
      c.in.append(data);
      drive(c);
      break;
    case Phase::Busy:
    case Phase::Writing:
      c.in.append(data);  // pipelined: parsed once the current response is out
      break;
    case Phase::WebSocket:
      ws_input(c, data);
      break;
    case Phase::Lingering:
      break;  // discarded
  }
}

void HttpServer::Impl::on_eof(Conn& c) {
  c.peer_eof = true;
  switch (c.phase) {
    case Phase::Busy:
    case Phase::Writing:
      c.close_after_write = true;  // answer the request, then close
      update_interest(c);
      break;
    default:
      teardown(c);  // idle, partial request, lingering, or a WebSocket peer that vanished
      break;
  }
}

std::optional<HttpResponse> HttpServer::Impl::precheck_headers(const HttpParser& p) const {
  const HttpRequest& r = p.request();
  if (cfg_.enforce_host) {
    const std::string* h = find_header(r, "host");
    if (!h || !host_allowed(*h)) return HttpResponse::error(403, "forbidden", "Host header does not name this server");
  }
  if (cfg_.enforce_origin && (is_unsafe_method(r.method) || wants_websocket(r))) {
    const std::string* o = find_header(r, "origin");
    if (o && !origin_allowed(*o)) return HttpResponse::error(403, "forbidden", "cross-origin request refused");
  }
  if (requires_json_body(r.method) && !p.chunked() && p.content_length().value_or(0) > 0 &&
      !is_json_content_type(r.header("content-type")))
    return HttpResponse::error(415, "unsupported_media_type", "request body must be application/json");
  return std::nullopt;
}

std::optional<HttpResponse> HttpServer::Impl::precheck_body(const HttpParser& p) const {
  // Chunked bodies: only now is it known whether the body is empty.
  const HttpRequest& r = p.request();
  if (p.chunked() && requires_json_body(r.method) && !r.body.empty() && !is_json_content_type(r.header("content-type")))
    return HttpResponse::error(415, "unsupported_media_type", "request body must be application/json");
  return std::nullopt;
}

void HttpServer::Impl::drive(Conn& c) {
  if (c.in_drive) return;
  c.in_drive = true;
  while (!c.dead && c.phase == Phase::Reading) {
    HttpParser& p = c.parser;
    if (!c.in.empty()) {
      const std::size_t n = p.feed(c.in);
      c.in.erase(0, n);
    }
    if (p.failed()) {
      c.request_start = now_;
      c.log_method = p.request().method;
      c.log_path = p.request().path;
      const int status = p.error_status();
      respond_now(c, HttpResponse::error(status, error_code_for(status), p.error_message()), true);
      break;
    }
    if (!p.headers_complete()) break;
    if (!c.prechecked) {
      c.prechecked = true;
      c.request_start = now_;
      c.log_method = p.request().method;
      c.log_path = p.request().path;
      if (auto err = precheck_headers(p)) {
        // Rejected before the body was read: the connection can be reused
        // only if there was no body to skip.
        respond_now(c, std::move(*err), !p.complete());
        continue;
      }
      if (!p.complete() && p.expect_continue() && p.http_minor() >= 1 && !c.continue_sent) {
        c.continue_sent = true;
        c.out.push("HTTP/1.1 100 Continue\r\n\r\n");
        flush(c);
        if (c.dead) break;
      }
    }
    if (!p.complete()) break;  // everything buffered has been consumed
    if (auto err = precheck_body(p)) {
      respond_now(c, std::move(*err), false);
      continue;
    }
    dispatch(c);
  }
  c.in_drive = false;
}

void HttpServer::Impl::dispatch(Conn& c) {
  HttpParser& p = c.parser;
  c.phase = Phase::Busy;
  c.keep_alive = p.keep_alive();
  st_requests_.fetch_add(1, std::memory_order_relaxed);
  RequestInfo info{c.id, p.http_minor(), c.alive};
  HttpRequest req = std::move(p.request());
  req.remote = c.remote;
  pool_.post([this, req = std::move(req), info = std::move(info)]() mutable {
    if (!info.alive->load(std::memory_order_acquire)) return;  // connection closed while queued
    Completion comp = process(req, info);
    shared_->post_completion(std::move(comp));
  });
  update_interest(c);
}

void HttpServer::Impl::respond_now(Conn& c, HttpResponse r, bool close) {
  st_requests_.fetch_add(1, std::memory_order_relaxed);
  ResponseMeta meta;
  meta.head = c.parser.request().method == "HEAD";
  meta.csp_host = csp_host_for(c.parser.request());
  log_access(c, r.status, r.body.size());
  const bool keep = !close && !stopping_ && !c.peer_eof && c.parser.keep_alive();
  queue_response(c, r, meta, nullptr, keep);
}

void HttpServer::Impl::on_completion(Completion& comp) {
  Conn* c = find_conn(comp.conn_id);
  if (!c || c->phase != Phase::Busy) {
    if (comp.ws_session) {  // accepted, but the connection went away meanwhile
      comp.ws_conn->set_closed();
      pool_.post([s = comp.ws_session] { safe_on_close(s); });
    }
    return;
  }
  const std::size_t bytes = comp.use_static_body ? comp.static_body.size() : comp.response.body.size();
  log_access(*c, comp.response.status, bytes);
  if (comp.ws_session) {
    start_websocket(*c, comp);
    return;
  }
  const bool keep = c->keep_alive && !stopping_ && !c->peer_eof;
  queue_response(*c, comp.response, comp.meta, comp.use_static_body ? &comp.static_body : nullptr, keep);
}

void HttpServer::Impl::append_head(std::string& out, const HttpResponse& r, const ResponseMeta& m,
                                   std::size_t body_len, bool keep_alive) {
  auto has = [&](std::string_view name) {
    return std::any_of(r.headers.begin(), r.headers.end(), [&](const auto& kv) { return iequals(kv.first, name); });
  };
  out += "HTTP/1.1 ";
  out += std::to_string(r.status);
  out += ' ';
  out += status_reason(r.status);
  out += "\r\nDate: ";
  out += date_header();
  out += "\r\n";
  const bool upgrade = r.status == 101;
  const bool bodyless_status = r.status < 200 || r.status == 204 || r.status == 304;
  if (!upgrade) {
    if (!bodyless_status) {
      if (!r.content_type.empty()) {
        out += "Content-Type: ";
        out += r.content_type;
        out += "\r\n";
      }
      out += "Content-Length: ";
      out += std::to_string(body_len);
      out += "\r\n";
    }
    out += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    out +=
        "X-Content-Type-Options: nosniff\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "X-Frame-Options: DENY\r\n"
        "Cross-Origin-Opener-Policy: same-origin\r\n";
    if (!has("cache-control")) out += m.static_asset ? "Cache-Control: no-cache\r\n" : "Cache-Control: no-store\r\n";
    const bool html = iequals(trim(std::string_view(r.content_type).substr(0, r.content_type.find(';'))), "text/html");
    if (html && !has("content-security-policy")) {
      out +=
          "Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
          "img-src 'self' data: blob:; connect-src 'self'";
      if (!m.csp_host.empty()) {
        out += " ws://";
        out += m.csp_host;
      }
      out += "; font-src 'self'; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'\r\n";
    }
  }
  for (const auto& [name, value] : r.headers) {
    if (name.empty() || !std::all_of(name.begin(), name.end(), is_token_char)) continue;
    if (!upgrade) {
      // Framing and connection management belong to the server.
      // Upgrade is only meaningful next to 426 (RFC 9110 §15.5.22).
      static constexpr std::string_view kManaged[] = {"content-length", "transfer-encoding", "connection",
                                                      "keep-alive",     "date",              "content-type"};
      if (std::any_of(std::begin(kManaged), std::end(kManaged), [&](std::string_view k) { return iequals(name, k); }))
        continue;
      if (iequals(name, "upgrade") && r.status != 426) continue;
    }
    out += name;
    out += ": ";
    for (const char ch : value) out.push_back(ch == '\r' || ch == '\n' ? ' ' : ch);  // no header injection
    out += "\r\n";
  }
  out += "\r\n";
}

void HttpServer::Impl::queue_response(Conn& c, HttpResponse& r, const ResponseMeta& meta,
                                      const std::string_view* static_body, bool keep_alive) {
  const std::size_t body_len = static_body ? static_body->size() : r.body.size();
  std::string head;
  head.reserve(640);
  append_head(head, r, meta, body_len, keep_alive);
  c.out.push(std::move(head));
  const bool bodyless = meta.head || r.status < 200 || r.status == 204 || r.status == 304;
  if (!bodyless) {
    if (static_body) c.out.push_view(*static_body);
    else c.out.push(std::move(r.body));
  }
  c.phase = Phase::Writing;
  c.close_after_write = !keep_alive;
  flush(c);
}

// ---------------------------------------------------------------------------
// Writing and closing
// ---------------------------------------------------------------------------

void HttpServer::Impl::flush(Conn& c) {
  if (c.dead) return;
  if (!c.write_interest) c.last_write = now_;  // a fresh write: the stall clock starts now
  while (!c.out.empty()) {
    iovec iov[16];
    const int n = c.out.fill(iov, 16);
    msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(n);
    const ssize_t w = ::sendmsg(c.fd, &msg, kSendFlags);
    if (w > 0) {
      c.out.consume(static_cast<std::size_t>(w));
      st_out_.fetch_add(static_cast<std::uint64_t>(w), std::memory_order_relaxed);
      c.last_write = now_;
      continue;
    }
    if (w < 0 && errno == EINTR) continue;
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      update_interest(c);  // wait for EPOLLOUT
      note_deadline(c.last_write + idle_);  // stall timeout, even if no sweep is pending
      return;
    }
    teardown(c);  // EPIPE, ECONNRESET
    return;
  }
  on_drained(c);
  update_interest(c);
}

void HttpServer::Impl::on_drained(Conn& c) {
  switch (c.phase) {
    case Phase::Writing:
      if (c.close_after_write) {
        begin_close(c);
        return;
      }
      c.phase = Phase::Reading;
      c.parser.reset();
      c.prechecked = false;
      c.continue_sent = false;
      c.last_activity = now_;
      note_deadline(now_ + idle_);
      drive(c);  // pipelined requests already buffered (no-op when called from drive)
      return;
    case Phase::WebSocket:
      if (c.close_after_write) {
        begin_close(c);
        return;
      }
      if (c.ws->pull_deferred) pump_outbox(c);
      return;
    default:
      return;
  }
}

void HttpServer::Impl::begin_close(Conn& c) {
  finish_ws(c);
  if (stopping_ || c.peer_eof) {
    teardown(c);
    return;
  }
  // Lingering close: shut our side and wait for the peer's FIN, discarding
  // input. Closing at once with unread input would send a reset, which can
  // destroy the response we just wrote before the client reads it.
  ::shutdown(c.fd, SHUT_WR);
  c.phase = Phase::Lingering;
  c.in.clear();
  c.linger_deadline = now_ + std::min(milliseconds(kLingerMs), idle_);
  note_deadline(c.linger_deadline);
  update_interest(c);
}

void HttpServer::Impl::finish_ws(Conn& c) {
  if (!c.ws || c.ws->finished) return;
  WsState& w = *c.ws;
  w.finished = true;
  w.conn->set_closed();
  w.strand->post([s = w.session] { safe_on_close(s); });
}

void HttpServer::Impl::teardown(Conn& c) {
  if (c.dead) return;
  c.dead = true;
  c.alive->store(false, std::memory_order_release);
  if (c.fd >= 0) {
    poller_.remove(c.fd);
    ::close(c.fd);
    c.fd = -1;
  }
  finish_ws(c);
  c.out.clear();
  dead_.push_back(c.id);
  --open_;
  st_open_.store(open_, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

void HttpServer::Impl::start_websocket(Conn& c, Completion& comp) {
  st_ws_.fetch_add(1, std::memory_order_relaxed);
  std::string head;
  append_head(head, comp.response, ResponseMeta{}, 0, false);
  c.out.push(std::move(head));
  c.phase = Phase::WebSocket;
  ws::DecoderOptions opt;
  opt.expect_masked = true;
  opt.max_message_bytes = cfg_.max_ws_message_bytes;
  opt.allow_binary = false;
  auto w = std::make_unique<WsState>(opt);
  w->conn = comp.ws_conn;
  w->session = comp.ws_session;
  w->strand = std::make_shared<Strand>(pool_);
  w->gauge = std::make_shared<InboundGauge>();
  w->last_rx = now_;
  note_deadline(now_ + ping_interval_);
  c.ws = std::move(w);
  c.parser.reset();
  // Frames the acceptor sent (a "hello") go out right behind the 101.
  pump_outbox(c);
  if (c.dead) return;
  if (stopping_ && !c.ws->close_sent) send_ws_close(c, ws::close_code::kGoingAway, "server shutting down", true);
  if (!c.in.empty()) {
    std::string early;
    early.swap(c.in);
    ws_input(c, early);
  }
  flush(c);
}

void HttpServer::Impl::ws_input(Conn& c, std::string_view data) {
  WsState& w = *c.ws;
  w.last_rx = now_;
  ws_events_.clear();
  w.decoder.feed(data, ws_events_);
  for (ws::Event& ev : ws_events_) {
    switch (ev.kind) {
      case ws::Event::Kind::Text:
        deliver(c, std::move(ev.payload));
        break;
      case ws::Event::Kind::Binary:
        break;  // not produced: binary frames fail the decoder with 1003
      case ws::Event::Kind::Ping:
        if (!w.close_sent) c.out.push(ws::encode_frame(ws::Opcode::Pong, ev.payload));
        break;
      case ws::Event::Kind::Pong:
        // The only deadline registered was the pong timeout, which is later
        // than the next ping is due.
        w.ping_outstanding = false;
        note_deadline(now_ + ping_interval_);
        break;
      case ws::Event::Kind::Close:
        w.close_received = true;
        if (!w.close_sent) send_ws_close(c, ev.code, {}, false);  // echo the peer's code
        else c.close_after_write = true;                          // the answer to our Close
        break;
      case ws::Event::Kind::Error:
        log_line("http: websocket " + c.remote + ": " + ev.payload);
        w.close_received = true;
        if (!w.close_sent) send_ws_close(c, ev.code, ev.payload, false);
        else c.close_after_write = true;
        break;
    }
  }
  flush(c);
}

void HttpServer::Impl::deliver(Conn& c, std::string text) {
  WsState& w = *c.ws;
  if (w.close_sent) return;  // closing: late messages are dropped
  const std::size_t n = text.size();
  const std::size_t queued = w.gauge->bytes.fetch_add(n) + n;
  w.strand->post([this, session = w.session, conn = w.conn, gauge = w.gauge, id = c.id, msg = std::move(text)] {
    try {
      session->on_message(msg);
    } catch (const std::exception& e) {
      log_line(std::string("http: websocket on_message threw: ") + e.what());
      conn->close(ws::close_code::kInternalError, "internal error");
    } catch (...) {
      conn->close(ws::close_code::kInternalError, "internal error");
    }
    const std::size_t left = gauge->bytes.fetch_sub(msg.size()) - msg.size();
    if (left <= inbound_low_ && gauge->paused.load() && gauge->paused.exchange(false)) shared_->post_resume(id);
  });
  if (queued > inbound_high_ && !w.read_paused) {
    // The session is behind: stop reading until its backlog drains. The
    // re-check pairs with the worker's (seq_cst on both sides), so exactly
    // one of the two clears the flag if the backlog drained in between.
    w.gauge->paused.store(true);
    if (!(w.gauge->bytes.load() <= inbound_low_ && w.gauge->paused.exchange(false))) w.read_paused = true;
  }
}

void HttpServer::Impl::pump_outbox(Conn& c) {
  WsState& w = *c.ws;
  if (w.conn->overflowed()) {
    log_line("http: websocket " + c.remote + ": send buffer overflow, dropping slow peer");
    teardown(c);
    return;
  }
  if (w.close_sent) {
    (void)w.conn->pull();  // nothing may follow our Close frame
    w.pull_deferred = false;
    return;
  }
  if (c.out.bytes() >= kWsPullHighWater) {
    w.pull_deferred = true;  // resumed from on_drained
    return;
  }
  WsConnectionImpl::Pulled p = w.conn->pull();
  w.pull_deferred = false;
  c.out.push(std::move(p.frames));
  if (p.close_requested) send_ws_close(c, p.code, p.reason, true);
  flush(c);
}

void HttpServer::Impl::send_ws_close(Conn& c, std::uint16_t code, std::string_view reason, bool wait_reply) {
  WsState& w = *c.ws;
  if (w.close_sent) return;
  w.close_sent = true;
  w.conn->set_closing();
  // A peer Close without a status code is answered with an empty one.
  c.out.push(ws::encode_frame(ws::Opcode::Close,
                              code == ws::close_code::kNoStatus ? std::string() : ws::close_payload(code, reason)));
  if (wait_reply) {
    w.close_deadline = now_ + milliseconds(std::max(cfg_.ws_close_timeout_ms, 0));
    if (stopping_) w.close_deadline = std::min(w.close_deadline, stop_deadline_);
    note_deadline(w.close_deadline);
  } else {
    c.close_after_write = true;
  }
}

// ---------------------------------------------------------------------------
// Timers and shutdown
// ---------------------------------------------------------------------------

void HttpServer::Impl::sweep() {
  next_deadline_ = TimePoint::max();
  for (auto& kv : conns_) {
    Conn& c = *kv.second;
    if (c.dead) continue;
    switch (c.phase) {
      case Phase::Reading: {
        const TimePoint dl = c.last_activity + idle_;
        if (now_ < dl) {
          note_deadline(dl);
        } else if (c.parser.in_progress() || !c.in.empty()) {
          respond_now(c, HttpResponse::error(408, "request_timeout", "request not received in time"), true);
        } else {
          teardown(c);  // idle keep-alive connection
        }
        break;
      }
      case Phase::Writing: {
        const TimePoint dl = c.last_write + idle_;
        if (now_ < dl) {
          note_deadline(dl);
        } else {
          log_line("http: " + c.remote + ": write stalled, closing");
          teardown(c);
        }
        break;
      }
      case Phase::Busy:
        break;  // handlers may take as long as they need
      case Phase::Lingering:
        if (now_ < c.linger_deadline) note_deadline(c.linger_deadline);
        else teardown(c);
        break;
      case Phase::WebSocket:
        ws_timers(c);
        break;
    }
  }
  if (accept_paused_) {
    if (now_ >= accept_resume_at_) {
      accept_paused_ = false;
      if (listen_fd_ >= 0) poller_.modify(listen_fd_, kListenKey, true, false);
    } else {
      note_deadline(accept_resume_at_);
    }
  }
  if (stopping_) {
    if (now_ >= stop_deadline_) {
      for (auto& kv : conns_) teardown(*kv.second);
    } else {
      note_deadline(stop_deadline_);
    }
  }
}

void HttpServer::Impl::ws_timers(Conn& c) {
  WsState& w = *c.ws;
  if (!c.out.empty()) {  // the peer is not reading what we send
    const TimePoint dl = c.last_write + idle_;
    if (now_ >= dl) {
      log_line("http: websocket " + c.remote + ": write stalled, closing");
      teardown(c);
      return;
    }
    note_deadline(dl);
  }
  if (w.close_sent && !c.close_after_write) {  // waiting for the peer's Close
    if (now_ >= w.close_deadline) teardown(c);
    else note_deadline(w.close_deadline);
    return;
  }
  if (w.close_sent || w.close_received || w.read_paused) return;
  if (w.ping_outstanding) {
    const TimePoint dl = w.ping_sent + idle_;
    if (now_ >= dl) {
      log_line("http: websocket " + c.remote + ": no pong, closing");
      teardown(c);
      return;
    }
    note_deadline(dl);
    return;
  }
  const TimePoint due = w.last_rx + ping_interval_;
  if (now_ < due) {
    note_deadline(due);
    return;
  }
  w.ping_outstanding = true;
  w.ping_sent = now_;
  c.out.push(ws::encode_frame(ws::Opcode::Ping, "qm" + std::to_string(++w.pings)));
  note_deadline(now_ + idle_);
  flush(c);
}

void HttpServer::Impl::begin_shutdown() {
  stopping_ = true;
  stop_deadline_ = now_ + milliseconds(std::max(cfg_.shutdown_grace_ms, 0));
  note_deadline(stop_deadline_);
  if (listen_fd_ >= 0) {
    poller_.remove(listen_fd_);
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  for (auto& kv : conns_) {
    Conn& c = *kv.second;
    if (c.dead) continue;
    switch (c.phase) {
      case Phase::Reading:
      case Phase::Lingering:
        teardown(c);
        break;
      case Phase::Busy:
        break;  // the completion is answered with Connection: close
      case Phase::Writing:
        c.close_after_write = true;
        break;
      case Phase::WebSocket:
        if (!c.ws->close_sent) {
          send_ws_close(c, ws::close_code::kGoingAway, "server shutting down", true);
          flush(c);
        } else {
          c.ws->close_deadline = std::min(c.ws->close_deadline, stop_deadline_);
        }
        break;
    }
  }
}

// ---------------------------------------------------------------------------
// Request processing (worker threads)
// ---------------------------------------------------------------------------

Completion HttpServer::Impl::process(HttpRequest& req, const RequestInfo& info) {
  Completion out;
  out.conn_id = info.conn_id;
  out.meta.head = req.method == "HEAD";
  out.meta.csp_host = csp_host_for(req);
  try {
    if (is_ws_path(req.path)) {
      process_ws(req, info, out);
      return out;
    }
    if (std::optional<HttpResponse> r = router_.dispatch(req)) {
      out.response = std::move(*r);
      return out;
    }
    if (is_api_path(req.path)) {
      out.response = HttpResponse::error(404, "not_found", "no API route for " + req.method + " " + req.path);
      return out;
    }
    if (req.method == "GET" || req.method == "HEAD") {
      serve_static(req, out);
      return out;
    }
    out.response = HttpResponse::error(404, "not_found", "no route for " + req.method + " " + req.path);
  } catch (const std::exception& e) {
    out.response = HttpResponse::error(500, "internal", e.what());
    out.use_static_body = false;
    out.meta.static_asset = false;
  } catch (...) {
    out.response = HttpResponse::error(500, "internal", "unexpected error");
    out.use_static_body = false;
    out.meta.static_asset = false;
  }
  return out;
}

void HttpServer::Impl::process_ws(HttpRequest& req, const RequestInfo& info, Completion& out) {
  auto upgrade_required = [&](const char* msg) {
    out.response = HttpResponse::error(426, "upgrade_required", msg);
    out.response.set_header("Upgrade", "websocket");
    out.response.set_header("Sec-WebSocket-Version", "13");
  };
  if (!is_websocket_upgrade(req)) return upgrade_required("this endpoint only accepts WebSocket upgrades");
  if (info.http_minor < 1) {
    out.response = HttpResponse::error(400, "bad_request", "WebSocket upgrade requires HTTP/1.1");
    return;
  }
  if (trim(req.header("sec-websocket-version")) != "13")
    return upgrade_required("unsupported WebSocket version (13 required)");
  const std::string key(trim(req.header("sec-websocket-key")));
  if (!ws::valid_client_key(key)) {
    out.response = HttpResponse::error(400, "bad_request", "missing or malformed Sec-WebSocket-Key");
    return;
  }
  const WsAcceptor* acceptor = router_.match_ws(req);
  if (!acceptor || !*acceptor) {
    out.response = HttpResponse::error(404, "not_found", "no WebSocket route for " + req.path);
    return;
  }
  auto conn = std::make_shared<WsConnectionImpl>(shared_, info.conn_id, cfg_.max_ws_send_buffer);
  std::shared_ptr<WsSession> session;
  try {
    session = (*acceptor)(req, conn);
  } catch (const ApiError& e) {
    conn->set_closed();
    out.response = HttpResponse::error(e.status(), e.code(), e.what());
    return;
  } catch (const std::exception& e) {
    conn->set_closed();
    out.response = HttpResponse::error(500, "internal", e.what());
    return;
  }
  if (!session) {
    conn->set_closed();
    out.response = HttpResponse::error(404, "not_found", "WebSocket session refused");
    return;
  }
  out.ws_conn = std::move(conn);
  out.ws_session = std::move(session);
  HttpResponse& r = out.response;
  r.status = 101;
  r.content_type.clear();
  r.body.clear();
  r.set_header("Upgrade", "websocket");
  r.set_header("Connection", "Upgrade");
  r.set_header("Sec-WebSocket-Accept", ws::accept_key(key));
}

void HttpServer::Impl::serve_static(const HttpRequest& req, Completion& out) {
  if (!web_root_.empty()) {
    serve_disk(req, out);
    return;
  }
  if (assets_.empty()) {
    if (req.path == "/" || req.path == "/index.html" || !has_extension(req.path)) {
      out.response = HttpResponse::text(kNotBuiltPage, 200, "text/html; charset=utf-8");
    } else {
      out.response = HttpResponse::error(404, "not_found", "no such file: " + req.path);
    }
    return;
  }
  std::string path = req.path;
  if (path.back() == '/') path += "index.html";
  auto it = assets_.find(path);
  if (it == assets_.end() && !has_extension(path)) it = assets_.find("/index.html");  // SPA fallback
  if (it == assets_.end()) {
    out.response = HttpResponse::error(404, "not_found", "no such file: " + req.path);
    return;
  }
  const StaticAsset& a = *it->second;
  HttpResponse& r = out.response;
  out.meta.static_asset = true;
  r.content_type = std::string(a.mime);
  r.set_header("ETag", std::string(a.etag));
  if (etag_matches(req.header("if-none-match"), a.etag)) {
    r.status = 304;
    return;
  }
  r.status = 200;
  out.static_body = a.bytes();
  out.use_static_body = true;
}

void HttpServer::Impl::serve_disk(const HttpRequest& req, Completion& out) {
  std::string name;
  std::optional<std::string> data = read_web_file(std::string_view(req.path).substr(1), name);
  if (!data && !has_extension(req.path)) data = read_web_file("index.html", name);  // SPA fallback
  if (!data) {
    out.response = HttpResponse::error(404, "not_found", "no such file: " + req.path);
    return;
  }
  const std::string etag = make_etag(*data);
  HttpResponse& r = out.response;
  out.meta.static_asset = true;
  r.content_type = std::string(mime_type_for(name));
  r.set_header("ETag", etag);
  if (etag_matches(req.header("if-none-match"), etag)) {
    r.status = 304;
    return;
  }
  r.status = 200;
  r.body = std::move(*data);
}

std::optional<std::string> HttpServer::Impl::read_web_file(std::string_view rel, std::string& name) const {
  // `rel` comes from a decoded path the parser has already normalised (no
  // "..", no NUL). On top of that: hidden files are never served, the
  // resolved path must stay under the canonical root (so symlinks pointing
  // outside are refused), and only regular files are read.
  std::string r(rel);
  if (r.empty() || r.back() == '/') r += "index.html";
  std::size_t start = 0;
  while (start < r.size()) {
    const std::size_t end = std::min(r.find('/', start), r.size());
    if (end > start && r[start] == '.') return std::nullopt;
    start = end + 1;
  }
  auto within_root = [&](const fs::path& p) {
    auto [a, b] = std::mismatch(web_root_.begin(), web_root_.end(), p.begin(), p.end());
    (void)b;
    return a == web_root_.end();
  };
  std::error_code ec;
  fs::path canon = fs::canonical(web_root_ / fs::path(r), ec);
  if (ec || !within_root(canon)) return std::nullopt;
  if (fs::is_directory(canon, ec)) {
    canon = fs::canonical(canon / "index.html", ec);
    if (ec || !within_root(canon)) return std::nullopt;
  }
  // O_NOFOLLOW closes the window in which the final component could be
  // swapped for a symlink after the check above.
  const int fd = ::open(canon.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return std::nullopt;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || static_cast<std::uint64_t>(st.st_size) > kMaxStaticFileBytes) {
    ::close(fd);
    return std::nullopt;
  }
  std::string data(static_cast<std::size_t>(st.st_size), '\0');
  std::size_t got = 0;
  while (got < data.size()) {
    const ssize_t n = ::read(fd, data.data() + got, data.size() - got);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    got += static_cast<std::size_t>(n);
  }
  ::close(fd);
  data.resize(got);
  name = canon.filename().string();
  return data;
}

// ===========================================================================
// HttpServer
// ===========================================================================

HttpServer::HttpServer(ServerConfig cfg, const Router& router) : impl_(std::make_unique<Impl>(std::move(cfg), router)) {}
HttpServer::~HttpServer() { stop(); }
void HttpServer::start() { impl_->start(); }
void HttpServer::stop() { impl_->stop(); }
void HttpServer::wait() { impl_->wait(); }
void HttpServer::request_stop() noexcept { impl_->request_stop(); }
std::uint16_t HttpServer::port() const noexcept { return impl_->port_.load(); }
ServerStats HttpServer::stats() const { return impl_->stats(); }

}  // namespace qm::net
