#pragma once
// Transport-independent HTTP types: requests, responses, a method + path
// router with `:param` captures, and the WebSocket session interfaces.
// The socket server (http_server.hpp) parses bytes into HttpRequest, asks the
// Router for a response, and serializes it; handlers never touch sockets, so
// every API handler can be unit-tested by calling Router::dispatch directly.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "qm/net/json.hpp"

namespace qm::net {

/// Throw from a handler to produce a JSON error response with this status.
/// `code` is a stable machine-readable identifier (e.g. "not_found").
class ApiError : public std::runtime_error {
 public:
  ApiError(int status, std::string code, const std::string& message)
      : std::runtime_error(message), status_(status), code_(std::move(code)) {}
  int status() const noexcept { return status_; }
  const std::string& code() const noexcept { return code_; }

  static ApiError bad_request(const std::string& msg) { return {400, "bad_request", msg}; }
  static ApiError not_found(const std::string& msg) { return {404, "not_found", msg}; }
  static ApiError conflict(const std::string& msg) { return {409, "conflict", msg}; }
  static ApiError unprocessable(const std::string& msg) { return {422, "unprocessable", msg}; }

 private:
  int status_;
  std::string code_;
};

using HeaderList = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
  std::string method;  // upper case: GET, POST, ...
  std::string target;  // raw request target, e.g. /api/x?y=1
  std::string path;    // percent-decoded path without the query
  std::string query;   // raw query string (no '?')
  HeaderList headers;  // names lower-cased by the parser
  std::string body;
  std::string remote;  // peer address, informational
  /// Route captures filled by Router (":id" -> params["id"]).
  std::vector<std::pair<std::string, std::string>> params;

  /// Case-insensitive header lookup; empty if absent.
  std::string_view header(std::string_view name) const noexcept;
  /// Percent-decoded query parameter (first occurrence), if present.
  std::optional<std::string> query_param(std::string_view name) const;
  /// Route parameter captured by the router; throws ApiError(400) if absent.
  const std::string& param(std::string_view name) const;
  /// Parses the body as JSON (empty body -> empty object). Throws
  /// ApiError(400) on malformed JSON or a body that is not an object.
  Json json() const;
};

struct HttpResponse {
  int status = 200;
  std::string content_type = "application/json; charset=utf-8";
  HeaderList headers;
  std::string body;

  void set_header(std::string name, std::string value);

  static HttpResponse json(const Json& j, int status = 200);
  static HttpResponse text(std::string body, int status = 200, std::string type = "text/plain; charset=utf-8");
  /// {"error": {"code": code, "message": message}}
  static HttpResponse error(int status, std::string_view code, std::string_view message);
  static HttpResponse no_content();
};

std::string_view status_reason(int status) noexcept;
/// Decodes %XX escapes (and '+' as space when `plus_space`). Invalid escapes
/// are kept literally.
std::string percent_decode(std::string_view s, bool plus_space = false);

// ---------------------------------------------------------------------------
// WebSocket session interfaces
// ---------------------------------------------------------------------------

/// Server side of an open WebSocket. Implementations are thread-safe: any
/// thread may call send_text/close at any time.
class WsConnection {
 public:
  virtual ~WsConnection() = default;
  /// Queues a text frame; returns false once the connection is closed.
  virtual bool send_text(std::string_view message) = 0;
  /// Starts the closing handshake; further sends fail.
  virtual void close(std::uint16_t code = 1000, std::string_view reason = {}) = 0;
  virtual bool is_open() const noexcept = 0;
};

/// Application side of a WebSocket. Callbacks arrive on server I/O threads,
/// never concurrently for the same session.
class WsSession {
 public:
  virtual ~WsSession() = default;
  virtual void on_message(std::string_view text) = 0;
  /// Called exactly once when the connection ends, for any reason.
  virtual void on_close() {}
};

/// Called on the upgrade request; return nullptr to refuse (404).
using WsAcceptor =
    std::function<std::shared_ptr<WsSession>(const HttpRequest& upgrade, std::shared_ptr<WsConnection> conn)>;

using Handler = std::function<HttpResponse(const HttpRequest&)>;

// ---------------------------------------------------------------------------
// Router
// ---------------------------------------------------------------------------

/// Patterns are '/'-separated literal segments, ":name" captures one segment,
/// and a final "*" matches the remainder. Routes are tried in insertion order.
class Router {
 public:
  void add(std::string method, std::string pattern, Handler h);
  void get(std::string pattern, Handler h) { add("GET", std::move(pattern), std::move(h)); }
  void post(std::string pattern, Handler h) { add("POST", std::move(pattern), std::move(h)); }
  void put(std::string pattern, Handler h) { add("PUT", std::move(pattern), std::move(h)); }
  void del(std::string pattern, Handler h) { add("DELETE", std::move(pattern), std::move(h)); }
  void ws(std::string pattern, WsAcceptor a);

  /// Runs the matching handler. Returns nullopt when no route matches the
  /// path; a path that matches with another method yields 405. Exceptions
  /// become JSON errors: ApiError -> its status, JsonError/JsonTypeError/
  /// std::invalid_argument/std::out_of_range -> 400, anything else -> 500.
  std::optional<HttpResponse> dispatch(HttpRequest& req) const;
  /// Finds a WebSocket route and fills req.params; nullptr if none.
  const WsAcceptor* match_ws(HttpRequest& req) const;

  std::size_t size() const noexcept { return routes_.size(); }

 private:
  struct Route {
    std::string method;
    std::vector<std::string> segments;
    bool wildcard = false;
    Handler handler;
    WsAcceptor acceptor;
  };
  static bool match(const Route& r, std::string_view path,
                    std::vector<std::pair<std::string, std::string>>& params);
  static Route compile(std::string method, std::string_view pattern);
  std::vector<Route> routes_;
  std::vector<Route> ws_routes_;
};

}  // namespace qm::net
