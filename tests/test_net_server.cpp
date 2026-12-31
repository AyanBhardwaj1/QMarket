// Socket-level tests of qm::net::HttpServer: HTTP/1.1 semantics, security
// checks, static serving, WebSocket sessions, concurrency and shutdown.
// Every server binds an ephemeral port on 127.0.0.1; client sockets carry
// receive/send timeouts so a broken server fails a test instead of hanging.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "qm/net/http.hpp"
#include "qm/net/http_server.hpp"
#include "qm/net/json.hpp"
#include "qm/net/websocket.hpp"
#include "qm/test/qm_test.hpp"

namespace net = qm::net;
namespace ws = qm::net::ws;
namespace fs = std::filesystem;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;
using Clock = std::chrono::steady_clock;

namespace {

// ---------------------------------------------------------------------------
// Raw socket client
// ---------------------------------------------------------------------------

struct Response {
  int status = 0;
  std::vector<std::pair<std::string, std::string>> headers;  // names lower-cased
  std::string body;

  std::string header(std::string_view name) const {
    for (const auto& [k, v] : headers)
      if (k == name) return v;
    return {};
  }
  bool has(std::string_view name) const {
    for (const auto& kv : headers)
      if (kv.first == name) return true;
    return false;
  }
  std::string error_code() const {
    try {
      return Json::parse(body)["error"]["code"].as_string();
    } catch (...) {
      return "<no error body>";
    }
  }
};

class Client {
 public:
  explicit Client(std::uint16_t port, int timeout_ms = 5000, int rcvbuf = 0) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (rcvbuf > 0) ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);  // before connect: sets the window
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    connected_ = ::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
  }
  ~Client() {
    if (fd_ >= 0) ::close(fd_);
  }
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  bool connected() const { return connected_; }
  int fd() const { return fd_; }
  std::string& buffer() { return buf_; }
  void close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  bool send(std::string_view s) {
    while (!s.empty()) {
      const ssize_t n = ::send(fd_, s.data(), s.size(), MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      s.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
  }

  /// Appends more bytes to the buffer; false on EOF, error or timeout.
  bool fill() {
    char tmp[16384];
    for (;;) {
      const ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
      if (n > 0) {
        buf_.append(tmp, static_cast<std::size_t>(n));
        return true;
      }
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
  }

  std::optional<Response> read_response(bool head_request = false) {
    std::size_t end;
    while ((end = buf_.find("\r\n\r\n")) == std::string::npos)
      if (!fill()) return std::nullopt;
    const std::string head = buf_.substr(0, end);
    buf_.erase(0, end + 4);
    Response r;
    if (head.size() < 12 || head.compare(0, 9, "HTTP/1.1 ") != 0) return std::nullopt;
    r.status = std::stoi(head.substr(9, 3));
    std::size_t pos = head.find("\r\n");
    while (pos != std::string::npos) {
      const std::size_t next = head.find("\r\n", pos + 2);
      const std::string line = head.substr(pos + 2, next == std::string::npos ? std::string::npos : next - pos - 2);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string name = line.substr(0, colon);
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string value = line.substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        r.headers.emplace_back(std::move(name), std::move(value));
      }
      pos = next;
    }
    if (head_request || r.status / 100 == 1 || r.status == 204 || r.status == 304) return r;
    const std::string cl = r.header("content-length");
    if (!cl.empty()) {
      const std::size_t n = std::stoul(cl);
      while (buf_.size() < n)
        if (!fill()) return std::nullopt;
      r.body = buf_.substr(0, n);
      buf_.erase(0, n);
    } else {
      while (fill()) {
      }
      r.body.swap(buf_);
    }
    return r;
  }

  /// True if the peer closes (EOF or reset) within the timeout; any data that
  /// arrives first is discarded.
  bool wait_closed(int timeout_ms = 3000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    buf_.clear();
    for (;;) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
      if (left <= 0) return false;
      pollfd p{fd_, POLLIN, 0};
      if (::poll(&p, 1, static_cast<int>(left)) <= 0) return false;
      char tmp[4096];
      const ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
      if (n == 0) return true;
      if (n < 0) return errno == ECONNRESET || errno == EPIPE;
    }
  }

 private:
  int fd_ = -1;
  bool connected_ = false;
  std::string buf_;
};

std::string host_header(std::uint16_t port) { return "Host: 127.0.0.1:" + std::to_string(port) + "\r\n"; }

std::string get_req(std::uint16_t port, std::string_view path, std::string_view extra = "") {
  return "GET " + std::string(path) + " HTTP/1.1\r\n" + host_header(port) + std::string(extra) + "\r\n";
}

std::string body_req(std::uint16_t port, std::string_view method, std::string_view path, std::string_view body,
                     std::string_view extra = "Content-Type: application/json\r\n") {
  return std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n" + host_header(port) + std::string(extra) +
         "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + std::string(body);
}

std::optional<Response> roundtrip(std::uint16_t port, const std::string& req, bool head = false) {
  Client c(port);
  if (!c.connected() || !c.send(req)) return std::nullopt;
  return c.read_response(head);
}

/// Polls `pred` every few milliseconds until it holds or `timeout_ms` passes.
bool wait_until(const std::function<bool()>& pred, int timeout_ms = 3000) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (Clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

double ms_since(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

// ---------------------------------------------------------------------------
// WebSocket client
// ---------------------------------------------------------------------------

constexpr std::string_view kWsKey = "dGhlIHNhbXBsZSBub25jZQ==";

std::string upgrade_req(std::uint16_t port, std::string_view path, std::string_view extra = "") {
  return "GET " + std::string(path) + " HTTP/1.1\r\n" + host_header(port) +
         "Upgrade: websocket\r\nConnection: keep-alive, Upgrade\r\nSec-WebSocket-Key: " + std::string(kWsKey) +
         "\r\nSec-WebSocket-Version: 13\r\n" + std::string(extra) + "\r\n";
}

class WsClient {
 public:
  explicit WsClient(std::uint16_t port, int timeout_ms = 5000) : c_(port, timeout_ms), port_(port) {
    ws::DecoderOptions o;
    o.expect_masked = false;
    o.allow_binary = true;
    o.max_message_bytes = std::size_t{64} << 20;
    dec_ = ws::Decoder(o);
  }

  /// Performs the opening handshake; returns the HTTP response.
  std::optional<Response> open(std::string_view path, std::string_view extra = "") {
    if (!c_.send(upgrade_req(port_, path, extra))) return std::nullopt;
    return c_.read_response();
  }
  bool open_ok(std::string_view path) {
    const auto r = open(path);
    return r && r->status == 101 && r->header("sec-websocket-accept") == ws::accept_key(kWsKey);
  }

  bool send(ws::Opcode op, std::string_view payload, bool fin = true) {
    return c_.send(ws::encode_frame(op, payload, fin, mask()));
  }
  bool send_text(std::string_view s) { return send(ws::Opcode::Text, s); }
  bool send_close(std::uint16_t code, std::string_view reason = {}) {
    return send(ws::Opcode::Close, ws::close_payload(code, reason));
  }
  bool send_raw(std::string_view bytes) { return c_.send(bytes); }

  /// Next frame-level event from the server, or nullopt on EOF/timeout.
  std::optional<ws::Event> next() {
    for (;;) {
      if (!pending_.empty()) {
        ws::Event e = std::move(pending_.front());
        pending_.erase(pending_.begin());
        return e;
      }
      if (dec_.done()) return std::nullopt;
      if (c_.buffer().empty() && !c_.fill()) return std::nullopt;
      std::string b;
      b.swap(c_.buffer());
      dec_.feed(b, pending_);
    }
  }
  /// Next text message, answering pings on the way.
  std::optional<std::string> next_text() {
    for (;;) {
      auto e = next();
      if (!e) return std::nullopt;
      if (e->kind == ws::Event::Kind::Ping) {
        send(ws::Opcode::Pong, e->payload);
        continue;
      }
      if (e->kind == ws::Event::Kind::Text) return e->payload;
      return std::nullopt;
    }
  }
  bool wait_closed(int timeout_ms = 3000) { return c_.wait_closed(timeout_ms); }
  Client& raw() { return c_; }

 private:
  ws::MaskKey mask() {
    seed_ = seed_ * 6364136223846793005ull + 1442695040888963407ull;
    return {static_cast<std::uint8_t>(seed_ >> 56), static_cast<std::uint8_t>(seed_ >> 48),
            static_cast<std::uint8_t>(seed_ >> 40), static_cast<std::uint8_t>(seed_ >> 32)};
  }
  Client c_;
  std::uint16_t port_;
  ws::Decoder dec_;
  std::vector<ws::Event> pending_;
  std::uint64_t seed_ = 0x9E3779B97F4A7C15ull;
};

// ---------------------------------------------------------------------------
// Server fixture and test sessions
// ---------------------------------------------------------------------------

struct Fixture {
  net::Router router;
  std::unique_ptr<net::HttpServer> server;
  std::mutex log_mu;
  std::vector<std::string> logs;

  Fixture() {
    router.get("/api/hello", [](const HttpRequest&) { return HttpResponse::json(Json::object({{"hello", "world"}})); });
    router.post("/api/echo", [](const HttpRequest& r) {
      return HttpResponse::json(Json::object({{"len", r.body.size()}, {"body", r.body}}));
    });
    router.del("/api/items/:id", [](const HttpRequest&) { return HttpResponse::no_content(); });
  }

  void start(net::ServerConfig cfg = {}) {
    cfg.port = 0;
    if (cfg.threads == 0) cfg.threads = 4;
    if (!cfg.log)
      cfg.log = [this](std::string_view l) {
        std::lock_guard<std::mutex> lk(log_mu);
        logs.emplace_back(l);
      };
    server = std::make_unique<net::HttpServer>(std::move(cfg), router);
    server->start();
  }
  std::uint16_t port() const { return server->port(); }
  bool logged(std::string_view needle) {
    std::lock_guard<std::mutex> lk(log_mu);
    for (const auto& l : logs)
      if (l.find(needle) != std::string::npos) return true;
    return false;
  }
};

struct SessionLog {
  std::atomic<int> opened{0}, closed{0}, messages{0}, overlaps{0};
  std::atomic<bool> send_after_close_failed{false};
};

class EchoSession : public net::WsSession {
 public:
  EchoSession(std::shared_ptr<net::WsConnection> c, std::shared_ptr<SessionLog> log)
      : conn_(std::move(c)), log_(std::move(log)) {
    log_->opened.fetch_add(1);
  }
  void on_message(std::string_view m) override {
    if (inside_.exchange(true)) log_->overlaps.fetch_add(1);
    if (m == "close-me") {
      conn_->close(4000, "requested");
      log_->send_after_close_failed = !conn_->send_text("too late");
    } else {
      conn_->send_text("echo:" + std::string(m));
    }
    log_->messages.fetch_add(1);  // last, so a waiter sees everything above
    inside_.store(false);
  }
  void on_close() override { log_->closed.fetch_add(1); }

 private:
  std::shared_ptr<net::WsConnection> conn_;
  std::shared_ptr<SessionLog> log_;
  std::atomic<bool> inside_{false};
};

void add_echo_route(net::Router& r, const std::shared_ptr<SessionLog>& log) {
  r.ws("/ws/echo", [log](const HttpRequest&, std::shared_ptr<net::WsConnection> c) -> std::shared_ptr<net::WsSession> {
    return std::make_shared<EchoSession>(std::move(c), log);
  });
}

class TempDir {
 public:
  TempDir() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("qm_net_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    fs::remove_all(path_);
    fs::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  const fs::path& path() const { return path_; }
  void write(const fs::path& rel, std::string_view content) const {
    fs::create_directories((path_ / rel).parent_path());
    std::ofstream(path_ / rel, std::ios::binary) << content;
  }

 private:
  fs::path path_;
};

const char kIndexHtml[] = "<!doctype html><title>Desk</title><script src=\"/js/app.js\"></script>";
const char kAppJs[] = "console.log('desk');";

}  // namespace

// ===========================================================================
// HTTP
// ===========================================================================

TEST_CASE("net/server: keep-alive, pipelining and HTTP/1.0") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  {
    Client c(port);
    REQUIRE(c.connected());
    for (int i = 0; i < 2; ++i) {
      REQUIRE(c.send(get_req(port, "/api/hello")));
      const auto r = c.read_response();
      REQUIRE(r.has_value());
      CHECK_EQ(r->status, 200);
      CHECK(r->header("connection") == "keep-alive");
      CHECK(Json::parse(r->body)["hello"].as_string() == "world");
    }
    // Three pipelined requests in one write come back in order.
    REQUIRE(c.send(get_req(port, "/api/hello") + body_req(port, "POST", "/api/echo", "{\"a\":1}") +
                   get_req(port, "/api/hello")));
    const auto a = c.read_response(), b = c.read_response(), d = c.read_response();
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    REQUIRE(d.has_value());
    CHECK_EQ(a->status, 200);
    CHECK_EQ(Json::parse(b->body)["len"].as_int(), 7);
    CHECK_EQ(d->status, 200);
    // Connection: close is honoured.
    REQUIRE(c.send(get_req(port, "/api/hello", "Connection: close\r\n")));
    const auto last = c.read_response();
    REQUIRE(last.has_value());
    CHECK(last->header("connection") == "close");
    CHECK(c.wait_closed());
  }
  {
    // HTTP/1.0 defaults to close; keep-alive must be asked for.
    Client c(port);
    REQUIRE(c.send("GET /api/hello HTTP/1.0\r\n" + host_header(port) + "\r\n"));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK(r->header("connection") == "close");
    CHECK(c.wait_closed());
    Client k(port);
    REQUIRE(k.send("GET /api/hello HTTP/1.0\r\n" + host_header(port) + "Connection: keep-alive\r\n\r\n"));
    const auto r2 = k.read_response();
    REQUIRE(r2.has_value());
    CHECK(r2->header("connection") == "keep-alive");
  }
  {
    // A client that half-closes after its request still gets the answer.
    Client c(port);
    REQUIRE(c.send(get_req(port, "/api/hello")));
    ::shutdown(c.fd(), SHUT_WR);
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK(c.wait_closed());
  }
}

TEST_CASE("net/server: JSON 404 for unknown API paths and 405 from the router") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  auto r = roundtrip(port, get_req(port, "/api/does/not/exist"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 404);
  CHECK(r->error_code() == "not_found");
  CHECK(r->header("content-type").find("application/json") == 0);
  r = roundtrip(port, get_req(port, "/api"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 404);
  r = roundtrip(port, body_req(port, "POST", "/api/hello", "{}"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 405);
  CHECK(r->error_code() == "method_not_allowed");
  CHECK(r->header("allow") == "GET");
  r = roundtrip(port, "DELETE /api/items/7 HTTP/1.1\r\n" + host_header(port) + "\r\n");
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 204);
  CHECK(!r->has("content-length"));
  // Non-GET to a non-API path is a JSON 404, not a static lookup.
  r = roundtrip(port, body_req(port, "POST", "/somewhere", "{}"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 404);
}

TEST_CASE("net/server: Host header must name the server") {
  Fixture f;
  net::ServerConfig cfg;
  cfg.extra_allowed_hosts = {"desk.local:9999"};
  f.start(cfg);
  const std::uint16_t port = f.port();
  const std::string p = std::to_string(port);
  auto with_host = [&](const std::string& host) {
    return roundtrip(port, "GET /api/hello HTTP/1.1\r\nHost: " + host + "\r\n\r\n");
  };
  for (const std::string& ok : {"127.0.0.1:" + p, "localhost:" + p, "LOCALHOST:" + p, "[::1]:" + p,
                               std::string("desk.local:9999")}) {
    const auto r = with_host(ok);
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
  }
  for (const std::string& bad : {std::string("evil.example"), "evil.example:" + p, "127.0.0.1:" + std::to_string(port + 1),
                                std::string("127.0.0.1"), "localhost.:" + p, "attacker.127.0.0.1.nip.io:" + p}) {
    const auto r = with_host(bad);
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 403);
    CHECK(r->error_code() == "forbidden");
  }
  // HTTP/1.0 without Host cannot prove it targets this server.
  const auto r10 = roundtrip(port, "GET /api/hello HTTP/1.0\r\n\r\n");
  REQUIRE(r10.has_value());
  CHECK_EQ(r10->status, 403);
  // Absolute-form targets are checked against their authority.
  const auto abs = roundtrip(port, "GET http://evil.example/api/hello HTTP/1.1\r\n" + host_header(port) + "\r\n");
  REQUIRE(abs.has_value());
  CHECK_EQ(abs->status, 403);
  // Disabled enforcement accepts anything.
  Fixture g;
  net::ServerConfig open;
  open.enforce_host = false;
  g.start(open);
  const auto any = roundtrip(g.port(), "GET /api/hello HTTP/1.1\r\nHost: whatever\r\n\r\n");
  REQUIRE(any.has_value());
  CHECK_EQ(any->status, 200);
}

TEST_CASE("net/server: Origin is checked on state-changing requests") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  const std::string own = "Origin: http://127.0.0.1:" + std::to_string(port) + "\r\n";
  const std::string json = "Content-Type: application/json\r\n";
  auto r = roundtrip(port, body_req(port, "POST", "/api/echo", "{}", json + "Origin: http://evil.example\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 403);
  CHECK(r->error_code() == "forbidden");
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "{}", json + "Origin: null\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 403);
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "{}",
                               json + "Origin: http://localhost:" + std::to_string(port + 1) + "\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 403);
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "{}", json + "Origin: https://127.0.0.1:" +
                                                                    std::to_string(port) + "\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 403);
  r = roundtrip(port, "DELETE /api/items/1 HTTP/1.1\r\n" + host_header(port) + "Origin: http://evil.example\r\n\r\n");
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 403);
  // Same origin, or no Origin at all (curl, scripts), is fine.
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "{}", json + own));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "{}", json));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
  // Safe methods are not origin-checked (the Host check still applies).
  r = roundtrip(port, get_req(port, "/api/hello", "Origin: http://evil.example\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
}

TEST_CASE("net/server: request bodies must be JSON (415 for form posts)") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  auto r = roundtrip(port, body_req(port, "POST", "/api/echo", "a=1&b=2",
                                    "Content-Type: application/x-www-form-urlencoded\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 415);
  CHECK(r->error_code() == "unsupported_media_type");
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "a", "Content-Type: text/plain\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 415);
  r = roundtrip(port, body_req(port, "PUT", "/api/echo", "{}", ""));  // no Content-Type at all
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 415);
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "{\"x\":1}", "Content-Type: Application/JSON; charset=utf-8\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
  // Bodiless POSTs need no Content-Type.
  r = roundtrip(port, body_req(port, "POST", "/api/echo", "", ""));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
  // Chunked form posts are caught once the body is known to be non-empty.
  r = roundtrip(port, "POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                          "Content-Type: multipart/form-data; boundary=x\r\nTransfer-Encoding: chunked\r\n\r\n"
                          "3\r\nabc\r\n0\r\n\r\n");
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 415);
  // A rejected request without a body leaves the connection usable.
  Client c(port);
  REQUIRE(c.send(body_req(port, "POST", "/api/echo", "x=1", "Content-Type: text/plain\r\n") + get_req(port, "/api/hello")));
  const auto first = c.read_response();
  REQUIRE(first.has_value());
  CHECK_EQ(first->status, 415);
  const auto second = c.read_response();
  REQUIRE(second.has_value());
  CHECK_EQ(second->status, 200);
}

TEST_CASE("net/server: oversized bodies are 413 and oversized headers 431") {
  Fixture f;
  net::ServerConfig cfg;
  cfg.max_body_bytes = 1024;
  cfg.max_header_bytes = 2048;
  f.start(cfg);
  const std::uint16_t port = f.port();
  {
    // Refused from the headers alone, before the body is sent.
    Client c(port);
    REQUIRE(c.send("POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                   "Content-Type: application/json\r\nContent-Length: 1025\r\n\r\n"));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 413);
    CHECK(r->error_code() == "payload_too_large");
    CHECK(r->header("connection") == "close");
    // The client keeps uploading; the server discards it and closes.
    c.send(std::string(1025, 'x'));
    CHECK(c.wait_closed());
  }
  {
    const auto r = roundtrip(port, body_req(port, "POST", "/api/echo", "\"" + std::string(1022, 'x') + "\""));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
  }
  {
    Client c(port);
    REQUIRE(c.send("POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                   "Content-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n400\r\n" +
                   std::string(1024, 'x') + "\r\n1\r\nx\r\n0\r\n\r\n"));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 413);
  }
  {
    const auto r = roundtrip(port, get_req(port, "/api/hello", "X-Big: " + std::string(3000, 'a') + "\r\n"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 431);
    CHECK(r->error_code() == "headers_too_large");
  }
}

TEST_CASE("net/server: HEAD sends headers only") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  Client c(port);
  REQUIRE(c.send(get_req(port, "/api/hello")));
  const auto g = c.read_response();
  REQUIRE(g.has_value());
  REQUIRE(c.send("HEAD /api/hello HTTP/1.1\r\n" + host_header(port) + "\r\n"));
  const auto h = c.read_response(/*head_request=*/true);
  REQUIRE(h.has_value());
  CHECK_EQ(h->status, 200);
  CHECK(h->header("content-length") == std::to_string(g->body.size()));
  CHECK(h->body.empty());
  // Had a body been sent, it would now be parsed as the next status line.
  REQUIRE(c.send(get_req(port, "/api/hello")));
  const auto after = c.read_response();
  REQUIRE(after.has_value());
  CHECK_EQ(after->status, 200);
  CHECK(after->body == g->body);
}

TEST_CASE("net/server: security headers, cache policy and header sanitising") {
  Fixture f;
  f.router.get("/api/inject", [](const HttpRequest&) {
    HttpResponse r = HttpResponse::json(Json::object());
    r.set_header("X-Note", "a\r\nInjected: 1");
    r.set_header("Content-Length", "999");
    return r;
  });
  f.router.get("/api/page", [](const HttpRequest&) {
    return HttpResponse::text("<p>hi</p>", 200, "text/html; charset=utf-8");
  });
  f.start();
  const std::uint16_t port = f.port();
  const auto r = roundtrip(port, get_req(port, "/api/hello"));
  REQUIRE(r.has_value());
  CHECK(r->header("x-content-type-options") == "nosniff");
  CHECK(r->header("referrer-policy") == "no-referrer");
  CHECK(r->header("x-frame-options") == "DENY");
  CHECK(r->header("cross-origin-opener-policy") == "same-origin");
  CHECK(r->header("cache-control") == "no-store");
  CHECK(r->header("content-type") == "application/json; charset=utf-8");
  CHECK(r->header("date").size() == 29u);  // IMF-fixdate
  CHECK(!r->has("content-security-policy"));
  const auto inj = roundtrip(port, get_req(port, "/api/inject"));
  REQUIRE(inj.has_value());
  CHECK(!inj->has("injected"));
  CHECK(inj->header("x-note") == "a  Injected: 1");
  CHECK(inj->header("content-length") == "2");
  const auto page = roundtrip(port, get_req(port, "/api/page"));
  REQUIRE(page.has_value());
  CHECK(page->header("content-security-policy") ==
        "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; "
        "connect-src 'self' ws://127.0.0.1:" +
            std::to_string(port) +
            "; font-src 'self'; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'");
}

TEST_CASE("net/server: embedded assets, ETag revalidation and SPA fallback") {
  const std::string index_etag = net::make_etag(kIndexHtml);
  const std::string js_etag = net::make_etag(kAppJs);
  const net::StaticAsset assets[] = {
      {"/index.html", net::mime_type_for("/index.html"), reinterpret_cast<const unsigned char*>(kIndexHtml),
       sizeof kIndexHtml - 1, index_etag},
      {"/js/app.js", net::mime_type_for("/js/app.js"), reinterpret_cast<const unsigned char*>(kAppJs),
       sizeof kAppJs - 1, js_etag},
  };
  Fixture f;
  net::ServerConfig cfg;
  cfg.assets = assets;
  f.start(cfg);
  const std::uint16_t port = f.port();
  Client c(port);
  REQUIRE(c.send(get_req(port, "/js/app.js")));
  const auto js = c.read_response();
  REQUIRE(js.has_value());
  CHECK_EQ(js->status, 200);
  CHECK(js->body == kAppJs);
  CHECK(js->header("content-type") == "text/javascript; charset=utf-8");
  CHECK(js->header("etag") == js_etag);
  CHECK(js->header("cache-control") == "no-cache");
  CHECK(js->header("x-content-type-options") == "nosniff");
  // Revalidation.
  REQUIRE(c.send(get_req(port, "/js/app.js", "If-None-Match: " + js_etag + "\r\n")));
  const auto nm = c.read_response();
  REQUIRE(nm.has_value());
  CHECK_EQ(nm->status, 304);
  CHECK(nm->body.empty());
  CHECK(nm->header("etag") == js_etag);
  REQUIRE(c.send(get_req(port, "/js/app.js", "If-None-Match: \"other\", W/" + js_etag + "\r\n")));
  const auto weak = c.read_response();
  REQUIRE(weak.has_value());
  CHECK_EQ(weak->status, 304);
  REQUIRE(c.send(get_req(port, "/js/app.js", "If-None-Match: \"stale\"\r\n")));
  const auto stale = c.read_response();
  REQUIRE(stale.has_value());
  CHECK_EQ(stale->status, 200);
  // "/" and extension-less client-side routes serve the app shell.
  for (const char* p : {"/", "/index.html", "/portfolio/123", "/options/lab?x=1"}) {
    REQUIRE(c.send(get_req(port, p)));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK(r->body == kIndexHtml);
    CHECK(r->header("content-type") == "text/html; charset=utf-8");
    CHECK(r->header("content-security-policy").find("connect-src 'self' ws://127.0.0.1:" + std::to_string(port)) !=
          std::string::npos);
  }
  // Missing files with an extension are 404, as are API paths.
  REQUIRE(c.send(get_req(port, "/missing.png")));
  const auto miss = c.read_response();
  REQUIRE(miss.has_value());
  CHECK_EQ(miss->status, 404);
  REQUIRE(c.send(get_req(port, "/api/nope")));
  const auto api = c.read_response();
  REQUIRE(api.has_value());
  CHECK_EQ(api->status, 404);
  CHECK(api->header("content-type").find("application/json") == 0);
  // HEAD of an asset reports its length.
  REQUIRE(c.send("HEAD /js/app.js HTTP/1.1\r\n" + host_header(port) + "\r\n"));
  const auto head = c.read_response(true);
  REQUIRE(head.has_value());
  CHECK(head->header("content-length") == std::to_string(sizeof kAppJs - 1));
}

TEST_CASE("net/server: placeholder page when no UI is built in") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  auto r = roundtrip(port, get_req(port, "/"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
  CHECK(r->header("content-type") == "text/html; charset=utf-8");
  CHECK(r->body.find("not built into this binary") != std::string::npos);
  CHECK(r->has("content-security-policy"));
  r = roundtrip(port, get_req(port, "/app.js"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 404);
}

TEST_CASE("net/server: web_root serving blocks traversal and escaping symlinks") {
  TempDir tmp;
  tmp.write("web/index.html", kIndexHtml);
  tmp.write("web/app.js", kAppJs);
  tmp.write("web/sub/index.html", "<p>sub</p>");
  tmp.write("web/.env", "SECRET=1");
  tmp.write("outside/secret.txt", "TOP SECRET");
  fs::create_symlink(tmp.path() / "outside" / "secret.txt", tmp.path() / "web" / "link.txt");
  fs::create_symlink(tmp.path() / "outside", tmp.path() / "web" / "dirlink");
  fs::create_symlink(tmp.path() / "web" / "app.js", tmp.path() / "web" / "alias.js");
  Fixture f;
  net::ServerConfig cfg;
  cfg.web_root = tmp.path() / "web";
  f.start(cfg);
  const std::uint16_t port = f.port();

  auto fetch = [&](const std::string& path, const std::string& extra = "") {
    const auto r = roundtrip(port, get_req(port, path, extra));
    return r ? *r : Response{};
  };
  Response r = fetch("/app.js");
  CHECK_EQ(r.status, 200);
  CHECK(r.body == kAppJs);
  CHECK(r.header("content-type") == "text/javascript; charset=utf-8");
  CHECK(r.header("etag") == net::make_etag(kAppJs));
  CHECK_EQ(fetch("/app.js", "If-None-Match: " + net::make_etag(kAppJs) + "\r\n").status, 304);
  CHECK(fetch("/sub/").body == "<p>sub</p>");
  CHECK(fetch("/sub").body == "<p>sub</p>");
  CHECK(fetch("/").body == kIndexHtml);
  CHECK(fetch("/some/client/route").body == kIndexHtml);
  CHECK(fetch("/alias.js").body == kAppJs);  // a symlink inside the root is fine
  CHECK_EQ(fetch("/missing.css").status, 404);
  for (const char* evil : {"/../outside/secret.txt", "/%2e%2e/outside/secret.txt", "/sub/../../outside/secret.txt",
                           "/link.txt", "/dirlink/secret.txt", "/.env", "/sub/%2e%2e/%2e%2e/outside/secret.txt"}) {
    const Response e = fetch(evil);
    CHECK(e.status == 400 || e.status == 404);
    CHECK(e.body.find("SECRET") == std::string::npos);
    if (e.status != 400 && e.status != 404) std::fprintf(stderr, "      %s -> %d\n", evil, e.status);
  }
}

TEST_CASE("net/server: malformed requests get 400 and the connection closes") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  for (const std::string& bad : {std::string("GARBAGE\r\n\r\n"), std::string("GET / HTTP/1.1\r\n\r\n"),
                                "GET /a b HTTP/1.1\r\n" + host_header(port) + "\r\n",
                                "GET /%00 HTTP/1.1\r\n" + host_header(port) + "\r\n",
                                "GET / HTTP/1.1\r\n" + host_header(port) + " folded\r\n\r\n"}) {
    Client c(port);
    REQUIRE(c.send(bad));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 400);
    CHECK(r->error_code() == "bad_request");
    CHECK(r->header("connection") == "close");
    CHECK(c.wait_closed());
  }
  const auto v = roundtrip(port, "GET / HTTP/2.0\r\n" + host_header(port) + "\r\n");
  REQUIRE(v.has_value());
  CHECK_EQ(v->status, 505);
  const auto te = roundtrip(port, "POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                                      "Transfer-Encoding: gzip, chunked\r\n\r\n");
  REQUIRE(te.has_value());
  CHECK_EQ(te->status, 501);
}

TEST_CASE("net/server: idle timeout closes quiet connections, 408 for stalled requests") {
  Fixture f;
  net::ServerConfig cfg;
  cfg.idle_timeout_ms = 120;
  f.start(cfg);
  const std::uint16_t port = f.port();
  const auto t0 = Clock::now();
  Client quiet(port);
  Client stalled(port);
  Client served(port);
  REQUIRE(stalled.send("GET /api/hello HTTP/1.1\r\nHo"));
  REQUIRE(served.send(get_req(port, "/api/hello")));
  REQUIRE(served.read_response().has_value());
  CHECK(quiet.wait_closed(3000));
  CHECK(ms_since(t0) >= 100.0);
  const auto r = stalled.read_response();
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 408);
  CHECK(stalled.wait_closed(3000));
  CHECK(served.wait_closed(3000));  // idle after its response
}

TEST_CASE("net/server: a client that stops reading is disconnected (write-stall timeout)") {
  Fixture f;
  f.router.get("/api/huge", [](const HttpRequest&) {
    // Outlives the idle timeout, so a timer sweep runs while the only
    // connection is with a worker; the stall deadline must still be armed
    // once the write blocks.
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    return HttpResponse::text(std::string(std::size_t{32} << 20, 'h'));
  });
  net::ServerConfig cfg;
  cfg.idle_timeout_ms = 60;
  f.start(cfg);
  Client c(f.port(), 5000, 4096);
  REQUIRE(c.send(get_req(f.port(), "/api/huge")));
  REQUIRE(wait_until([&] { return f.server->stats().requests == 1; }));
  CHECK(wait_until([&] { return f.server->stats().open_connections == 0; }, 3000));
  CHECK(f.logged("write stalled"));
  CHECK(f.server->stats().bytes_out < (std::uint64_t{32} << 20));
}

TEST_CASE("net/server: connection cap answers 503") {
  Fixture f;
  net::ServerConfig cfg;
  cfg.max_connections = 2;
  f.start(cfg);
  const std::uint16_t port = f.port();
  auto a = std::make_unique<Client>(port);
  Client b(port);
  for (Client* c : {a.get(), &b}) {
    REQUIRE(c->send(get_req(port, "/api/hello")));
    REQUIRE(c->read_response().has_value());
  }
  {
    Client extra(port);
    extra.send(get_req(port, "/api/hello"));
    const auto r = extra.read_response();
    // Either the 503 arrives or the reset beats it; never a 200.
    if (r) {
      CHECK_EQ(r->status, 503);
      CHECK(r->error_code() == "unavailable");
    }
  }
  CHECK(wait_until([&] { return f.server->stats().connections_rejected >= 1; }));
  a.reset();  // frees a slot
  CHECK(wait_until([&] { return f.server->stats().open_connections <= 1; }));
  const auto ok = roundtrip(port, get_req(port, "/api/hello"));
  REQUIRE(ok.has_value());
  CHECK_EQ(ok->status, 200);
}

TEST_CASE("net/server: chunked request bodies and Expect: 100-continue") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  {
    Client c(port);
    REQUIRE(c.send("POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                   "Content-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n"
                   "4\r\n{\"a\"\r\n"
                   "4;ext\r\n:12}\r\n"
                   "0\r\n\r\n"));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK(Json::parse(r->body)["body"].as_string() == "{\"a\":12}");
  }
  {
    Client c(port);
    REQUIRE(c.send("POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                   "Content-Type: application/json\r\nContent-Length: 2\r\nExpect: 100-continue\r\n\r\n"));
    const auto interim = c.read_response();
    REQUIRE(interim.has_value());
    CHECK_EQ(interim->status, 100);
    REQUIRE(c.send("{}"));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK_EQ(Json::parse(r->body)["len"].as_int(), 2);
  }
  {
    // A request that fails the checks gets its final status instead of 100.
    Client c(port);
    REQUIRE(c.send("POST /api/echo HTTP/1.1\r\n" + host_header(port) +
                   "Content-Type: text/plain\r\nContent-Length: 2\r\nExpect: 100-continue\r\n\r\n"));
    const auto r = c.read_response();
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 415);
  }
}

TEST_CASE("net/server: a slow handler does not stall other connections") {
  Fixture f;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<bool> entered{false};
  f.router.get("/api/block", [&](const HttpRequest&) {
    entered = true;
    released.wait_for(std::chrono::seconds(5));
    return HttpResponse::json(Json::object({{"done", true}}));
  });
  net::ServerConfig cfg;
  cfg.threads = 2;
  f.start(cfg);
  const std::uint16_t port = f.port();
  Client slow(port);
  REQUIRE(slow.send(get_req(port, "/api/block")));
  REQUIRE(wait_until([&] { return entered.load(); }));
  // While the worker is blocked, other connections are served, repeatedly.
  for (int i = 0; i < 5; ++i) {
    const auto r = roundtrip(port, get_req(port, "/api/hello"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
  }
  release.set_value();
  const auto r = slow.read_response();
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
}

TEST_CASE("net/server: 16 clients x 50 requests against a sleeping handler") {
  Fixture f;
  std::atomic<int> active{0}, peak{0};
  f.router.get("/api/work", [&](const HttpRequest& req) {
    const int now = active.fetch_add(1) + 1;
    int p = peak.load();
    while (now > p && !peak.compare_exchange_weak(p, now)) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    active.fetch_sub(1);
    return HttpResponse::json(Json::object({{"t", req.query_param("t").value_or("")},
                                            {"i", req.query_param("i").value_or("")}}));
  });
  net::ServerConfig cfg;
  cfg.threads = 4;
  f.start(cfg);
  const std::uint16_t port = f.port();
  constexpr int kThreads = 16, kRequests = 50;
  std::atomic<int> ok{0}, mismatched{0};
  std::vector<std::thread> clients;
  for (int t = 0; t < kThreads; ++t) {
    clients.emplace_back([&, t] {
      // Even threads keep one connection alive; odd threads reconnect each time.
      std::unique_ptr<Client> keep = t % 2 == 0 ? std::make_unique<Client>(port) : nullptr;
      for (int i = 0; i < kRequests; ++i) {
        const std::string path = "/api/work?t=" + std::to_string(t) + "&i=" + std::to_string(i);
        std::unique_ptr<Client> fresh = keep ? nullptr : std::make_unique<Client>(port);
        Client& c = keep ? *keep : *fresh;
        if (!c.send(get_req(port, path))) continue;
        const auto r = c.read_response();
        if (!r || r->status != 200) continue;
        const Json j = Json::parse(r->body);
        if (j["t"].as_string() == std::to_string(t) && j["i"].as_string() == std::to_string(i)) ok.fetch_add(1);
        else mismatched.fetch_add(1);
      }
    });
  }
  for (auto& th : clients) th.join();
  CHECK_EQ(ok.load(), kThreads * kRequests);
  CHECK_EQ(mismatched.load(), 0);
  CHECK(peak.load() >= 2);  // handlers really ran in parallel
  CHECK(f.server->stats().requests >= static_cast<std::uint64_t>(kThreads * kRequests));
}

TEST_CASE("net/server: access log and statistics") {
  Fixture f;
  f.start();
  const std::uint16_t port = f.port();
  for (int i = 0; i < 3; ++i) REQUIRE(roundtrip(port, get_req(port, "/api/hello")).has_value());
  REQUIRE(roundtrip(port, get_req(port, "/api/missing")).has_value());
  CHECK(wait_until([&] { return f.logged("GET /api/missing 404"); }));
  CHECK(f.logged("GET /api/hello 200"));
  {
    std::lock_guard<std::mutex> lk(f.log_mu);
    bool has_ms = false;
    for (const auto& l : f.logs) has_ms = has_ms || (l.find("127.0.0.1:") == 0 && l.find("ms") != std::string::npos);
    CHECK(has_ms);
  }
  CHECK(wait_until([&] { return f.server->stats().open_connections == 0; }));
  const net::ServerStats s = f.server->stats();
  CHECK(s.connections_accepted >= 4u);
  CHECK(s.requests >= 4u);
  CHECK(s.bytes_in > 0u);
  CHECK(s.bytes_out > s.bytes_in);
  CHECK_EQ(s.ws_sessions, 0u);
}

TEST_CASE("net/server: start errors and lifecycle") {
  net::Router router;
  {
    net::ServerConfig any_port;
    any_port.port = 0;
    net::HttpServer a(any_port, router);
    a.start();
    net::ServerConfig same;
    same.port = a.port();
    net::HttpServer b(same, router);
    CHECK_THROWS(b.start());  // port in use
    CHECK_THROWS(a.start());  // already started
    a.stop();
    a.stop();  // idempotent
    a.wait();  // returns at once after stop
  }
  {
    net::ServerConfig bad;
    bad.port = 0;
    bad.host = "not a host name";
    net::HttpServer s(bad, router);
    CHECK_THROWS(s.start());
  }
  {
    net::ServerConfig missing;
    missing.port = 0;
    missing.web_root = "/definitely/not/here";
    net::HttpServer s(missing, router);
    CHECK_THROWS(s.start());
  }
  {
    net::HttpServer never(net::ServerConfig{}, router);
    never.wait();  // never started: returns immediately
    never.stop();
  }
  {
    // IPv6 loopback, when the host supports it.
    net::ServerConfig v6;
    v6.port = 0;
    v6.host = "::1";
    net::HttpServer s(v6, router);
    try {
      s.start();
      CHECK(s.port() != 0);
    } catch (const std::system_error&) {
      // no IPv6 on this machine
    }
  }
}

TEST_CASE("net/server: request_stop from another thread wakes wait()") {
  Fixture f;
  f.start();
  std::atomic<bool> returned{false};
  std::thread waiter([&] {
    f.server->wait();
    returned = true;
  });
  REQUIRE(roundtrip(f.port(), get_req(f.port(), "/api/hello")).has_value());
  CHECK(!returned.load());
  const auto t0 = Clock::now();
  f.server->request_stop();
  CHECK(wait_until([&] { return returned.load(); }, 3000));
  waiter.join();
  CHECK(ms_since(t0) < 2000.0);
  f.server->stop();
  Client late(f.port(), 500);
  CHECK(!late.connected() || !late.send(get_req(f.port(), "/api/hello")) || !late.read_response().has_value());
}

TEST_CASE("net/server: stop() with connected clients returns promptly") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  net::ServerConfig cfg;
  cfg.ws_close_timeout_ms = 200;
  f.start(cfg);
  const std::uint16_t port = f.port();
  std::vector<std::unique_ptr<Client>> idle;
  for (int i = 0; i < 4; ++i) {
    idle.push_back(std::make_unique<Client>(port));
    REQUIRE(idle.back()->send(get_req(port, "/api/hello")));
    REQUIRE(idle.back()->read_response().has_value());
  }
  Client partial(port);
  REQUIRE(partial.send("GET /api/hello HTTP/1.1\r\n"));
  WsClient silent(port);  // never answers the server's Close
  REQUIRE(silent.open_ok("/ws/echo"));
  REQUIRE(wait_until([&] { return log->opened.load() == 1; }));
  const auto t0 = Clock::now();
  f.server->stop();
  const double took = ms_since(t0);
  CHECK(took < 1500.0);
  for (auto& c : idle) CHECK(c->wait_closed(1000));
  CHECK(partial.wait_closed(1000));
  const auto e = silent.next();
  REQUIRE(e.has_value());
  CHECK(e->kind == ws::Event::Kind::Close);
  CHECK_EQ(e->code, ws::close_code::kGoingAway);
  CHECK_EQ(log->closed.load(), 1);
}

// ===========================================================================
// WebSocket
// ===========================================================================

TEST_CASE("net/ws-server: upgrade validation") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  f.router.ws("/ws/refuse", [](const HttpRequest&, std::shared_ptr<net::WsConnection>) { return nullptr; });
  f.router.ws("/ws/null", nullptr);
  f.router.ws("/ws/throws", [](const HttpRequest&, std::shared_ptr<net::WsConnection>) -> std::shared_ptr<net::WsSession> {
    throw net::ApiError::not_found("no such session");
  });
  f.start();
  const std::uint16_t port = f.port();
  auto r = roundtrip(port, get_req(port, "/ws/echo"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 426);
  CHECK(r->header("upgrade") == "websocket");
  r = roundtrip(port, body_req(port, "POST", "/ws/echo", "{}"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 426);
  for (const char* path : {"/ws/nowhere", "/ws/refuse", "/ws/null", "/ws/throws"}) {
    r = roundtrip(port, upgrade_req(port, path));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 404);
  }
  r = roundtrip(port, "GET /ws/echo HTTP/1.1\r\n" + host_header(port) +
                          "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + std::string(kWsKey) +
                          "\r\nSec-WebSocket-Version: 8\r\n\r\n");
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 426);
  CHECK(r->header("sec-websocket-version") == "13");
  r = roundtrip(port, "GET /ws/echo HTTP/1.1\r\n" + host_header(port) +
                          "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: short\r\n"
                          "Sec-WebSocket-Version: 13\r\n\r\n");
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 400);
  // Cross-origin upgrades are refused; same-origin ones succeed.
  r = roundtrip(port, upgrade_req(port, "/ws/echo", "Origin: http://evil.example\r\n"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 403);
  CHECK(r->error_code() == "forbidden");
  {
    WsClient c(port);
    const auto ok = c.open("/ws/echo", "Origin: http://localhost:" + std::to_string(port) + "\r\n");
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->status, 101);
    CHECK(ok->header("sec-websocket-accept") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    CHECK(ok->header("upgrade") == "websocket");
  }
  // Upgrade headers on an ordinary route are ignored.
  r = roundtrip(port, upgrade_req(port, "/api/hello"));
  REQUIRE(r.has_value());
  CHECK_EQ(r->status, 200);
  CHECK(wait_until([&] { return log->closed.load() == log->opened.load(); }));
  CHECK_EQ(log->opened.load(), 1);
}

TEST_CASE("net/ws-server: echo round trip, fragments and pings") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  f.router.ws("/ws/hello", [log](const HttpRequest& req, std::shared_ptr<net::WsConnection> c)
                               -> std::shared_ptr<net::WsSession> {
    c->send_text("hello " + req.query);  // sent before the 101 is even written
    return std::make_shared<EchoSession>(std::move(c), log);
  });
  f.start();
  const std::uint16_t port = f.port();
  WsClient c(port);
  REQUIRE(c.open_ok("/ws/hello?id=7"));
  CHECK(c.next_text().value_or("") == "hello id=7");
  REQUIRE(c.send_text("one"));
  CHECK(c.next_text().value_or("") == "echo:one");
  REQUIRE(c.send(ws::Opcode::Text, "Hel", false));
  REQUIRE(c.send(ws::Opcode::Ping, "mid"));
  REQUIRE(c.send(ws::Opcode::Continuation, "lo \xE2\x82", false));
  REQUIRE(c.send(ws::Opcode::Continuation, "\xAC", true));
  auto pong = c.next();
  REQUIRE(pong.has_value());
  CHECK(pong->kind == ws::Event::Kind::Pong);
  CHECK(pong->payload == "mid");
  CHECK(c.next_text().value_or("") == "echo:Hello \xE2\x82\xAC");
  const std::string big(200000, 'q');  // 64-bit length frames both ways
  REQUIRE(c.send_text(big));
  CHECK(c.next_text().value_or("") == "echo:" + big);
  CHECK_EQ(f.server->stats().ws_sessions, 1u);
}

TEST_CASE("net/ws-server: server-initiated sends from other threads") {
  Fixture f;
  std::mutex mu;
  std::condition_variable cv;
  std::shared_ptr<net::WsConnection> conn;
  auto log = std::make_shared<SessionLog>();
  f.router.ws("/ws/feed", [&](const HttpRequest&, std::shared_ptr<net::WsConnection> c)
                              -> std::shared_ptr<net::WsSession> {
    {
      std::lock_guard<std::mutex> lk(mu);
      conn = c;
    }
    cv.notify_all();
    return std::make_shared<EchoSession>(std::move(c), log);
  });
  f.start();
  WsClient c(f.port());
  REQUIRE(c.open_ok("/ws/feed"));
  {
    std::unique_lock<std::mutex> lk(mu);
    REQUIRE(cv.wait_for(lk, std::chrono::seconds(3), [&] { return conn != nullptr; }));
  }
  constexpr int kSenders = 4, kEach = 200;
  std::vector<std::thread> senders;
  for (int t = 0; t < kSenders; ++t)
    senders.emplace_back([&, t] {
      for (int i = 0; i < kEach; ++i) conn->send_text(std::to_string(t) + ":" + std::to_string(i));
    });
  std::vector<int> last(kSenders, -1);
  bool ordered = true;
  int received = 0;
  for (; received < kSenders * kEach; ++received) {
    const auto m = c.next_text();
    if (!m) break;
    const int t = std::stoi(m->substr(0, m->find(':')));
    const int i = std::stoi(m->substr(m->find(':') + 1));
    ordered = ordered && i == last[static_cast<std::size_t>(t)] + 1;
    last[static_cast<std::size_t>(t)] = i;
  }
  for (auto& th : senders) th.join();
  CHECK_EQ(received, kSenders * kEach);
  CHECK(ordered);  // per-thread order is preserved
  CHECK(conn->is_open());
  CHECK(!conn->send_text(std::string("\xFF", 1)));  // invalid UTF-8 is refused
  c.raw().close();
  CHECK(wait_until([&] { return !conn->is_open(); }));
  CHECK(wait_until([&] { return log->closed.load() == 1; }));
  CHECK(!conn->send_text("after close"));
}

TEST_CASE("net/ws-server: client-initiated close handshake") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  f.start();
  WsClient c(f.port());
  REQUIRE(c.open_ok("/ws/echo"));
  REQUIRE(c.send_text("x"));
  CHECK(c.next_text().value_or("") == "echo:x");
  REQUIRE(c.send_close(1000, "bye"));
  const auto e = c.next();
  REQUIRE(e.has_value());
  CHECK(e->kind == ws::Event::Kind::Close);
  CHECK_EQ(e->code, 1000);  // echoed
  CHECK(c.wait_closed());   // and the server closes TCP
  CHECK(wait_until([&] { return log->closed.load() == 1; }));
  // A Close without a status code is answered with an empty Close.
  WsClient d(f.port());
  REQUIRE(d.open_ok("/ws/echo"));
  REQUIRE(d.send(ws::Opcode::Close, ""));
  const auto e2 = d.next();
  REQUIRE(e2.has_value());
  CHECK(e2->kind == ws::Event::Kind::Close);
  CHECK_EQ(e2->code, ws::close_code::kNoStatus);
  CHECK(d.wait_closed());
  CHECK(wait_until([&] { return log->closed.load() == 2; }));
  // A peer that just disconnects still produces exactly one on_close.
  {
    WsClient gone(f.port());
    REQUIRE(gone.open_ok("/ws/echo"));
  }
  CHECK(wait_until([&] { return log->closed.load() == 3; }));
  CHECK_EQ(log->opened.load(), 3);
  CHECK_EQ(log->closed.load(), 3);
}

TEST_CASE("net/ws-server: server-initiated close handshake") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  f.start();
  WsClient c(f.port());
  REQUIRE(c.open_ok("/ws/echo"));
  REQUIRE(c.send_text("close-me"));
  const auto e = c.next();
  REQUIRE(e.has_value());
  CHECK(e->kind == ws::Event::Kind::Close);
  CHECK_EQ(e->code, 4000);
  CHECK(e->payload == "requested");
  CHECK(wait_until([&] { return log->messages.load() == 1; }));
  CHECK(log->send_after_close_failed.load());
  REQUIRE(c.send_close(4000));
  CHECK(c.wait_closed());
  CHECK(wait_until([&] { return log->closed.load() == 1; }));
  // If the peer never answers, the server gives up after ws_close_timeout_ms.
  Fixture g;
  auto log2 = std::make_shared<SessionLog>();
  add_echo_route(g.router, log2);
  net::ServerConfig cfg;
  cfg.ws_close_timeout_ms = 100;
  g.start(cfg);
  WsClient d(g.port());
  REQUIRE(d.open_ok("/ws/echo"));
  REQUIRE(d.send_text("close-me"));
  const auto t0 = Clock::now();
  CHECK(d.wait_closed(3000));
  CHECK(ms_since(t0) >= 80.0);
  CHECK(wait_until([&] { return log2->closed.load() == 1; }));
}

TEST_CASE("net/ws-server: protocol violations close with the right code") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  net::ServerConfig cfg;
  cfg.max_ws_message_bytes = 1024;
  f.start(cfg);
  const std::uint16_t port = f.port();
  struct Case {
    std::string frame;
    std::uint16_t code;
  };
  const ws::MaskKey m{1, 2, 3, 4};
  const std::vector<Case> cases = {
      {ws::encode_frame(ws::Opcode::Text, "unmasked"), ws::close_code::kProtocolError},
      {ws::encode_frame(ws::Opcode::Binary, "bin", true, m), ws::close_code::kUnsupportedData},
      {ws::encode_frame(ws::Opcode::Text, std::string(1025, 'a'), true, m), ws::close_code::kMessageTooBig},
      {ws::encode_frame(ws::Opcode::Text, "\xC3\x28", true, m), ws::close_code::kInvalidPayload},
      {ws::encode_frame(ws::Opcode::Continuation, "x", true, m), ws::close_code::kProtocolError},
      {ws::encode_frame(static_cast<ws::Opcode>(0x5), "x", true, m), ws::close_code::kProtocolError},
  };
  int expected_closes = 0;
  for (const Case& k : cases) {
    WsClient c(port);
    REQUIRE(c.open_ok("/ws/echo"));
    ++expected_closes;
    REQUIRE(c.send_raw(k.frame));
    const auto e = c.next();
    REQUIRE(e.has_value());
    CHECK(e->kind == ws::Event::Kind::Close);
    CHECK_EQ(e->code, k.code);
    CHECK(c.wait_closed());
  }
  CHECK(wait_until([&] { return log->closed.load() == expected_closes; }));
  CHECK_EQ(log->messages.load(), 0);
}

TEST_CASE("net/ws-server: on_close runs exactly once per session when the server stops") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  net::ServerConfig cfg;
  cfg.ws_close_timeout_ms = 300;
  f.start(cfg);
  const std::uint16_t port = f.port();
  std::vector<std::unique_ptr<WsClient>> clients;
  for (int i = 0; i < 3; ++i) {
    clients.push_back(std::make_unique<WsClient>(port));
    REQUIRE(clients.back()->open_ok("/ws/echo"));
  }
  // One well-behaved peer answers the server's Close from its own thread.
  WsClient polite(port);
  REQUIRE(polite.open_ok("/ws/echo"));
  std::atomic<bool> polite_got_close{false};
  std::thread responder([&] {
    for (;;) {
      auto e = polite.next();
      if (!e) break;
      if (e->kind == ws::Event::Kind::Close) {
        polite_got_close = e->code == ws::close_code::kGoingAway;
        polite.send_close(e->code);
        break;
      }
    }
  });
  REQUIRE(wait_until([&] { return log->opened.load() == 4; }));
  f.server->stop();
  responder.join();
  CHECK(polite_got_close.load());
  CHECK_EQ(log->closed.load(), 4);  // all of them, and synchronously with stop()
  for (auto& c : clients) {
    const auto e = c->next();
    REQUIRE(e.has_value());
    CHECK(e->kind == ws::Event::Kind::Close);
    CHECK_EQ(e->code, ws::close_code::kGoingAway);
  }
  f.server.reset();
  CHECK_EQ(log->closed.load(), 4);
}

TEST_CASE("net/ws-server: server pings idle peers and drops ones that stop answering") {
  Fixture f;
  auto log = std::make_shared<SessionLog>();
  add_echo_route(f.router, log);
  net::ServerConfig cfg;
  cfg.ws_ping_interval_ms = 40;
  cfg.idle_timeout_ms = 250;
  f.start(cfg);
  WsClient c(f.port());
  REQUIRE(c.open_ok("/ws/echo"));
  auto p1 = c.next();
  REQUIRE(p1.has_value());
  CHECK(p1->kind == ws::Event::Kind::Ping);
  REQUIRE(c.send(ws::Opcode::Pong, p1->payload));
  const auto ponged = Clock::now();
  auto p2 = c.next();  // answered pings keep the schedule going
  REQUIRE(p2.has_value());
  CHECK(p2->kind == ws::Event::Kind::Ping);
  CHECK(p2->payload != p1->payload);
  CHECK(ms_since(ponged) < 200.0);  // one ping interval after the pong, not after the pong timeout
  const auto t0 = Clock::now();
  CHECK(c.wait_closed(3000));  // no pong this time
  CHECK(ms_since(t0) >= 150.0);
  CHECK(wait_until([&] { return log->closed.load() == 1; }));
}

TEST_CASE("net/ws-server: callbacks are serialised and ordered per connection") {
  Fixture f;
  struct Seq : net::WsSession {
    std::atomic<bool> inside{false};
    std::atomic<int> overlaps{0}, count{0}, disorder{0}, closes{0};
    std::atomic<std::uint64_t> sink{0};
    int expect = 0;
    std::shared_ptr<net::WsConnection> conn;
    void on_message(std::string_view m) override {
      if (inside.exchange(true)) overlaps.fetch_add(1);
      if (std::stoi(std::string(m)) != expect) disorder.fetch_add(1);
      ++expect;
      std::uint64_t spin = static_cast<std::uint64_t>(count.load());
      for (int k = 0; k < 2000; ++k) spin = spin * 6364136223846793005ull + 1;
      sink.store(spin, std::memory_order_relaxed);
      if (count.fetch_add(1) + 1 == 500) conn->send_text("done");
      inside.store(false);
    }
    void on_close() override {
      if (inside.load()) overlaps.fetch_add(1);
      closes.fetch_add(1);
    }
  };
  auto session = std::make_shared<Seq>();
  f.router.ws("/ws/seq", [&](const HttpRequest&, std::shared_ptr<net::WsConnection> c) -> std::shared_ptr<net::WsSession> {
    session->conn = std::move(c);
    return session;
  });
  net::ServerConfig cfg;
  cfg.threads = 8;
  f.start(cfg);
  WsClient c(f.port());
  REQUIRE(c.open_ok("/ws/seq"));
  std::string burst;
  for (int i = 0; i < 500; ++i) burst += ws::encode_frame(ws::Opcode::Text, std::to_string(i), true, ws::MaskKey{9, 8, 7, 6});
  REQUIRE(c.send_raw(burst));
  CHECK(c.next_text().value_or("") == "done");
  c.raw().close();
  CHECK(wait_until([&] { return session->closes.load() == 1; }));
  CHECK_EQ(session->count.load(), 500);
  CHECK_EQ(session->overlaps.load(), 0);
  CHECK_EQ(session->disorder.load(), 0);
  session->conn.reset();
}

TEST_CASE("net/ws-server: a peer that stops reading is dropped, not buffered forever") {
  Fixture f;
  std::mutex mu;
  std::shared_ptr<net::WsConnection> conn;
  auto log = std::make_shared<SessionLog>();
  f.router.ws("/ws/flood", [&](const HttpRequest&, std::shared_ptr<net::WsConnection> c)
                               -> std::shared_ptr<net::WsSession> {
    std::lock_guard<std::mutex> lk(mu);
    conn = c;
    return std::make_shared<EchoSession>(std::move(c), log);
  });
  net::ServerConfig cfg;
  cfg.max_ws_send_buffer = 64 * 1024;
  f.start(cfg);
  WsClient c(f.port());
  REQUIRE(c.open_ok("/ws/flood"));
  std::shared_ptr<net::WsConnection> k;
  REQUIRE(wait_until([&] {
    std::lock_guard<std::mutex> lk(mu);
    k = conn;
    return k != nullptr;
  }));
  const std::string chunk(16 * 1024, 'f');
  std::size_t sent = 0;
  bool refused = false;
  for (int i = 0; i < 8192 && !refused; ++i) {  // at most 128 MiB
    if (k->send_text(chunk)) sent += chunk.size();
    else refused = true;
  }
  CHECK(refused);
  CHECK(sent < std::size_t{128} << 20);
  CHECK(wait_until([&] { return log->closed.load() == 1; }));
  CHECK(!k->is_open());
}
