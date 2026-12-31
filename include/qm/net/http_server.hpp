#pragma once
// HTTP/1.1 + WebSocket (RFC 6455) server on POSIX sockets.
//
// Threading model
//  * One I/O thread runs a readiness loop (epoll on Linux, poll() elsewhere)
//    over non-blocking sockets. It owns every connection: it reads, parses
//    (HttpParser, ws::Decoder), runs the cheap security checks, writes, and
//    enforces timeouts. It never runs application code.
//  * A pool of worker threads runs Router handlers, static-file reads and
//    WebSocket callbacks, so a request that takes seconds stalls only its own
//    connection. Results come back to the I/O thread through a queue and an
//    eventfd (a pipe elsewhere) that wakes the loop.
//  * Requests on one connection are handled strictly in order: while a
//    request is with a worker the connection is not read, so pipelined bytes
//    wait in the kernel buffer (TCP backpressure) and are parsed later.
//  * WsSession::on_message and on_close for one connection run on a strand,
//    a per-connection FIFO executed on the pool one task at a time: calls are
//    ordered and never concurrent, and on_close is always the last call,
//    exactly once, whether the peer closed, the connection failed or the
//    server stopped. If the session falls behind, the connection stops being
//    read until it catches up.
//  * WsConnection::send_text may be called from any thread: it encodes the
//    frame into a bounded per-connection outbox and wakes the loop. A peer
//    that stops reading eventually overflows the outbox and is disconnected
//    rather than growing memory without bound.
//
// Security (a localhost app is reachable by every page the browser opens)
//  * Host must name this server (DNS-rebinding defence), else 403.
//  * Unsafe methods and WebSocket upgrades that carry an Origin must come
//    from http://<allowed host>, else 403 (cross-site request defence).
//  * Non-empty POST/PUT/PATCH bodies must be application/json, else 415,
//    which rules out HTML form posts.
//  * Size limits (431/413), idle timeouts, a connection cap (503), static
//    files served traversal-safe, security headers and a CSP on HTML.
//
// Lifecycle: start() binds and launches the threads. stop() (or
// request_stop(), which is async-signal-safe) stops accepting, answers
// in-flight requests with Connection: close, closes WebSockets with 1001,
// waits up to shutdown_grace_ms for that to drain, then closes what is left,
// runs the pending on_close callbacks and joins all threads. A server runs
// once; it cannot be restarted.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "qm/net/assets.hpp"
#include "qm/net/http.hpp"

namespace qm::net {

struct ServerConfig {
  /// Address to bind: an IPv4 or IPv6 literal ("::1" or "[::1]") or a host
  /// name resolved with getaddrinfo.
  std::string host = "127.0.0.1";
  std::uint16_t port = 8740;  // 0 = ephemeral; see HttpServer::port()

  unsigned threads = 0;  // worker threads for handlers; 0 = max(2, hardware_concurrency)
  std::size_t max_body_bytes = 16u << 20, max_header_bytes = 64u << 10, max_connections = 256;
  std::size_t max_ws_message_bytes = 1u << 20;
  /// Idle keep-alive connections and stalled writes are closed after this;
  /// it is also how long a WebSocket peer has to answer a ping.
  int idle_timeout_ms = 30000;

  bool enforce_host = true, enforce_origin = true;
  std::vector<std::string> extra_allowed_hosts;  // host[:port] values also accepted

  std::filesystem::path web_root;       // non-empty: serve static files from disk (dev mode)
  std::span<const StaticAsset> assets;  // embedded assets (used when web_root is empty)

  /// Optional log sink (access lines and errors). Calls are serialised.
  std::function<void(std::string_view)> log;

  // --- additional tuning ---------------------------------------------------
  /// A WebSocket that has received nothing for this long is pinged.
  int ws_ping_interval_ms = 30000;
  /// How long to wait for the peer's Close after sending ours.
  int ws_close_timeout_ms = 1000;
  /// Bytes a WebSocket may have queued for sending before it is dropped.
  std::size_t max_ws_send_buffer = 8u << 20;
  /// Upper bound on how long stop() waits for in-flight requests and closing
  /// handshakes before closing connections forcibly.
  int shutdown_grace_ms = 3000;
};

struct ServerStats {
  std::uint64_t connections_accepted = 0, requests = 0, ws_sessions = 0, bytes_in = 0, bytes_out = 0;
  std::size_t open_connections = 0;
  std::uint64_t connections_rejected = 0;  // refused at the connection cap
};

class HttpServer {
 public:
  /// `router` must outlive the server and must not be modified once start()
  /// has been called.
  HttpServer(ServerConfig cfg, const Router& router);
  ~HttpServer();  // calls stop()
  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  /// Bind + listen + launch threads; throws std::system_error on failure
  /// (address in use, unresolvable host, missing web_root) and
  /// std::logic_error if the server was already started.
  void start();
  /// Idempotent: stop accepting, close WebSockets with 1001, drain, join.
  /// Called from a handler or WebSocket callback it only requests the stop
  /// (a thread cannot join itself).
  void stop();
  /// Blocks until a stop (from stop(), request_stop() or another thread) has
  /// completed. Returns immediately if the server was never started.
  void wait();
  /// Async-signal-safe trigger for stop (sets a flag and writes to the
  /// loop's eventfd or pipe). The shutdown itself runs on the I/O thread.
  void request_stop() noexcept;

  std::uint16_t port() const noexcept;  // actual bound port
  ServerStats stats() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace qm::net
