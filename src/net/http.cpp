#include "qm/net/http.hpp"

#include <cctype>

namespace qm::net {

namespace {

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  return true;
}

int hexval(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::vector<std::string_view> split_path(std::string_view p) {
  std::vector<std::string_view> out;
  std::size_t i = 0;
  while (i < p.size()) {
    while (i < p.size() && p[i] == '/') ++i;
    if (i >= p.size()) break;
    const std::size_t j = p.find('/', i);
    const std::size_t end = j == std::string_view::npos ? p.size() : j;
    out.push_back(p.substr(i, end - i));
    i = end;
  }
  return out;
}

}  // namespace

std::string percent_decode(std::string_view s, bool plus_space) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '%' && i + 2 < s.size()) {
      const int hi = hexval(s[i + 1]), lo = hexval(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
        continue;
      }
    }
    out.push_back(plus_space && c == '+' ? ' ' : c);
  }
  return out;
}

std::string_view HttpRequest::header(std::string_view name) const noexcept {
  for (const auto& [k, v] : headers)
    if (iequals(k, name)) return v;
  return {};
}

std::optional<std::string> HttpRequest::query_param(std::string_view name) const {
  std::string_view q = query;
  while (!q.empty()) {
    const std::size_t amp = q.find('&');
    const std::string_view pair = q.substr(0, amp);
    const std::size_t eq = pair.find('=');
    const std::string key = percent_decode(pair.substr(0, eq), true);
    if (key == name) return eq == std::string_view::npos ? std::string() : percent_decode(pair.substr(eq + 1), true);
    if (amp == std::string_view::npos) break;
    q.remove_prefix(amp + 1);
  }
  return std::nullopt;
}

const std::string& HttpRequest::param(std::string_view name) const {
  for (const auto& [k, v] : params)
    if (k == name) return v;
  throw ApiError::bad_request("missing route parameter '" + std::string(name) + "'");
}

Json HttpRequest::json() const {
  if (body.empty()) return Json::object();
  Json j;
  try {
    j = Json::parse(body);
  } catch (const JsonError& e) {
    throw ApiError::bad_request(std::string("malformed JSON body: ") + e.what());
  }
  if (!j.is_object()) throw ApiError::bad_request("JSON body must be an object");
  return j;
}

void HttpResponse::set_header(std::string name, std::string value) {
  for (auto& [k, v] : headers) {
    if (iequals(k, name)) {
      v = std::move(value);
      return;
    }
  }
  headers.emplace_back(std::move(name), std::move(value));
}

HttpResponse HttpResponse::json(const Json& j, int status) {
  HttpResponse r;
  r.status = status;
  r.body = j.dump();
  return r;
}

HttpResponse HttpResponse::text(std::string body, int status, std::string type) {
  HttpResponse r;
  r.status = status;
  r.content_type = std::move(type);
  r.body = std::move(body);
  return r;
}

HttpResponse HttpResponse::error(int status, std::string_view code, std::string_view message) {
  Json err = Json::object();
  err["error"]["code"] = std::string(code);
  err["error"]["message"] = std::string(message);
  return json(err, status);
}

HttpResponse HttpResponse::no_content() {
  HttpResponse r;
  r.status = 204;
  r.content_type.clear();
  return r;
}

std::string_view status_reason(int status) noexcept {
  switch (status) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 421: return "Misdirected Request";
    case 422: return "Unprocessable Content";
    case 426: return "Upgrade Required";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "Unknown";
  }
}

Router::Route Router::compile(std::string method, std::string_view pattern) {
  Route r;
  r.method = std::move(method);
  for (std::string_view seg : split_path(pattern)) {
    if (seg == "*") {
      r.wildcard = true;
      break;
    }
    r.segments.emplace_back(seg);
  }
  return r;
}

void Router::add(std::string method, std::string pattern, Handler h) {
  Route r = compile(std::move(method), pattern);
  r.handler = std::move(h);
  routes_.push_back(std::move(r));
}

void Router::ws(std::string pattern, WsAcceptor a) {
  Route r = compile("GET", pattern);
  r.acceptor = std::move(a);
  ws_routes_.push_back(std::move(r));
}

bool Router::match(const Route& r, std::string_view path, std::vector<std::pair<std::string, std::string>>& params) {
  const auto segs = split_path(path);
  if (r.wildcard ? segs.size() < r.segments.size() : segs.size() != r.segments.size()) return false;
  std::vector<std::pair<std::string, std::string>> captured;
  for (std::size_t i = 0; i < r.segments.size(); ++i) {
    const std::string& pat = r.segments[i];
    if (!pat.empty() && pat[0] == ':') {
      captured.emplace_back(pat.substr(1), std::string(segs[i]));
    } else if (pat != segs[i]) {
      return false;
    }
  }
  if (r.wildcard) {
    std::string rest;
    for (std::size_t i = r.segments.size(); i < segs.size(); ++i) {
      if (!rest.empty()) rest.push_back('/');
      rest.append(segs[i]);
    }
    captured.emplace_back("*", std::move(rest));
  }
  params = std::move(captured);
  return true;
}

std::optional<HttpResponse> Router::dispatch(HttpRequest& req) const {
  bool path_matched = false;
  std::string allowed;
  for (const Route& r : routes_) {
    std::vector<std::pair<std::string, std::string>> params;
    if (!match(r, req.path, params)) continue;
    const bool method_ok = r.method == req.method || (req.method == "HEAD" && r.method == "GET");
    if (!method_ok) {
      path_matched = true;
      if (allowed.find(r.method) == std::string::npos) {
        if (!allowed.empty()) allowed += ", ";
        allowed += r.method;
      }
      continue;
    }
    req.params = std::move(params);
    try {
      return r.handler(req);
    } catch (const ApiError& e) {
      return HttpResponse::error(e.status(), e.code(), e.what());
    } catch (const JsonError& e) {
      return HttpResponse::error(400, "bad_request", e.what());
    } catch (const JsonTypeError& e) {
      return HttpResponse::error(400, "bad_request", e.what());
    } catch (const std::invalid_argument& e) {
      return HttpResponse::error(400, "bad_request", e.what());
    } catch (const std::out_of_range& e) {
      return HttpResponse::error(400, "bad_request", e.what());
    } catch (const std::exception& e) {
      return HttpResponse::error(500, "internal", e.what());
    }
  }
  if (path_matched) {
    HttpResponse r = HttpResponse::error(405, "method_not_allowed", "method " + req.method + " not allowed");
    r.set_header("Allow", allowed);
    return r;
  }
  return std::nullopt;
}

const WsAcceptor* Router::match_ws(HttpRequest& req) const {
  for (const Route& r : ws_routes_) {
    std::vector<std::pair<std::string, std::string>> params;
    if (match(r, req.path, params)) {
      req.params = std::move(params);
      return &r.acceptor;
    }
  }
  return nullptr;
}

}  // namespace qm::net
