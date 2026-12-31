#include "qm/net/http_parser.hpp"

#include <algorithm>
#include <limits>
#include <vector>

namespace qm::net {

namespace {

// A few blank lines before a request line are tolerated (RFC 9112 §2.2: a
// server SHOULD ignore at least one); an endless stream of them is not.
constexpr int kMaxLeadingBlankLines = 8;
// Chunk-size lines are short; anything longer is garbage or an attack.
constexpr std::size_t kMaxChunkLine = 4096;

bool is_tchar(char c) noexcept {
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
  switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
    case '-': case '.': case '^': case '_': case '`': case '|': case '~':
      return true;
    default:
      return false;
  }
}

bool is_token(std::string_view s) noexcept {
  return !s.empty() && std::all_of(s.begin(), s.end(), is_tchar);
}

bool is_ctl(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  return u < 0x20 || u == 0x7F;
}

char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string to_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = lower(c);
  return out;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (lower(a[i]) != lower(b[i])) return false;
  return true;
}

bool istarts_with(std::string_view s, std::string_view prefix) noexcept {
  return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

std::string_view trim_ows(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

/// Calls f(element) for each trimmed element of a comma-separated list.
template <class F>
void for_each_list_element(std::string_view v, F&& f) {
  while (true) {
    const std::size_t comma = v.find(',');
    f(trim_ows(v.substr(0, comma)));
    if (comma == std::string_view::npos) break;
    v.remove_prefix(comma + 1);
  }
}

/// Resolves "." and ".." segments and collapses repeated slashes. nullopt
/// when a ".." would climb above the root. A trailing slash is kept.
std::optional<std::string> normalise_path(std::string_view p) {
  std::vector<std::string_view> stack;
  bool trailing = false;
  std::size_t start = 0;
  for (;;) {
    const std::size_t end = std::min(p.find('/', start), p.size());
    const std::string_view seg = p.substr(start, end - start);
    trailing = seg.empty() || seg == "." || seg == "..";
    if (seg == "..") {
      if (stack.empty()) return std::nullopt;
      stack.pop_back();
    } else if (!seg.empty() && seg != ".") {
      stack.push_back(seg);
    }
    if (end == p.size()) break;
    start = end + 1;
  }
  std::string out;
  for (std::string_view s : stack) {
    out.push_back('/');
    out.append(s);
  }
  if (out.empty()) return std::string("/");
  if (trailing) out.push_back('/');
  return out;
}

}  // namespace

bool HttpParser::fail(int status, std::string message) {
  state_ = State::Error;
  error_status_ = status;
  error_message_ = std::move(message);
  return false;
}

void HttpParser::reset() {
  state_ = State::Headers;
  req_ = HttpRequest{};
  if (head_.capacity() > 8192) std::string().swap(head_);  // don't pin a 64 KiB buffer per idle connection
  else head_.clear();
  line_start_ = 0;
  leading_blank_lines_ = 0;
  authority_.clear();
  minor_ = 1;
  keep_alive_ = true;
  expect_continue_ = false;
  body_mode_ = BodyMode::None;
  content_length_.reset();
  remaining_ = 0;
  chunk_ = Chunk::Size;
  line_.clear();
  trailer_bytes_ = 0;
  error_status_ = 0;
  error_message_.clear();
}

std::size_t HttpParser::feed(std::string_view data) {
  std::size_t used = 0;
  while (used < data.size()) {
    if (state_ == State::Headers) {
      used += feed_head(data.substr(used));
      if (state_ == State::Headers) break;
    } else if (state_ == State::Body) {
      used += feed_body(data.substr(used));
      if (state_ == State::Body) break;
    } else {
      break;
    }
  }
  return used;
}

std::size_t HttpParser::feed_head(std::string_view data) {
  std::size_t used = 0;
  while (used < data.size()) {
    const std::string_view rest = data.substr(used);
    const std::size_t nl = rest.find('\n');
    const std::size_t take = nl == std::string_view::npos ? rest.size() : nl + 1;
    if (head_.size() + take > limits_.max_header_bytes) {
      fail(431, "request header section exceeds " + std::to_string(limits_.max_header_bytes) + " bytes");
      return used;
    }
    head_.append(rest.data(), take);
    used += take;
    if (nl == std::string_view::npos) break;

    std::string_view line(head_.data() + line_start_, head_.size() - 1 - line_start_);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (!line.empty()) {
      line_start_ = head_.size();
      continue;
    }
    if (line_start_ == 0) {  // blank line before the request line
      head_.clear();
      if (++leading_blank_lines_ > kMaxLeadingBlankLines) {
        fail(400, "too many blank lines before the request line");
        return used;
      }
      continue;
    }
    parse_head();
    return used;
  }
  return used;
}

bool HttpParser::parse_head() {
  std::vector<std::string_view> lines;
  const std::string_view h = head_;
  std::size_t pos = 0;
  while (pos < h.size()) {
    const std::size_t nl = h.find('\n', pos);
    std::string_view line = h.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    lines.push_back(line);
    pos = nl + 1;
  }
  lines.pop_back();  // the terminating blank line
  for (std::string_view l : lines)
    if (l.find('\r') != std::string_view::npos) return fail(400, "bare CR in the header section");

  if (!parse_request_line(lines.front())) return false;
  req_.headers.reserve(lines.size() - 1);
  for (std::size_t i = 1; i < lines.size(); ++i) {
    const std::string_view l = lines[i];
    if (l.front() == ' ' || l.front() == '\t') return fail(400, "obsolete line folding in header field");
    const std::size_t colon = l.find(':');
    if (colon == std::string_view::npos) return fail(400, "header field without a colon");
    const std::string_view name = l.substr(0, colon);
    if (!is_token(name)) return fail(400, "invalid header field name");
    const std::string_view value = trim_ows(l.substr(colon + 1));
    for (const char c : value)
      if (is_ctl(c) && c != '\t') return fail(400, "control character in header field value");
    req_.headers.emplace_back(to_lower(name), std::string(value));
  }
  if (!interpret_fields()) return false;

  if (body_mode_ == BodyMode::None) {
    state_ = State::Complete;
  } else {
    state_ = State::Body;
  }
  head_.clear();
  return true;
}

bool HttpParser::parse_request_line(std::string_view line) {
  const std::size_t sp1 = line.find(' ');
  if (sp1 == std::string_view::npos) return fail(400, "malformed request line");
  const std::size_t sp2 = line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos || line.find(' ', sp2 + 1) != std::string_view::npos)
    return fail(400, "malformed request line");
  const std::string_view method = line.substr(0, sp1);
  const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string_view version = line.substr(sp2 + 1);

  if (!is_token(method)) return fail(400, "invalid request method");
  // "HTTP/" major ["." minor]. Any well-formed version other than 1.x is
  // 505 (HTTP/2 prior knowledge, HTTP/0.9, ...); 1.x must be HTTP/1.DIGIT.
  if (version.substr(0, 5) != "HTTP/") return fail(400, "malformed HTTP version");
  std::string_view v = version.substr(5);
  const std::size_t dot = v.find('.');
  const std::string_view major = v.substr(0, dot);
  const std::string_view minor = dot == std::string_view::npos ? std::string_view{} : v.substr(dot + 1);
  const bool digits_ok = !major.empty() && std::all_of(major.begin(), major.end(), is_digit) &&
                         (dot == std::string_view::npos ||
                          (!minor.empty() && std::all_of(minor.begin(), minor.end(), is_digit)));
  if (!digits_ok) return fail(400, "malformed HTTP version");
  if (major != "1") return fail(505, "HTTP version not supported");
  if (minor.size() != 1) return fail(400, "malformed HTTP version");
  minor_ = minor[0] == '0' ? 0 : 1;  // 1.x with x > 1 is processed as 1.1

  if (target.empty()) return fail(400, "empty request target");
  for (const char c : target)
    if (is_ctl(c)) return fail(400, "control character in request target");
  req_.method = std::string(method);
  req_.target = std::string(target);
  return parse_target(target);
}

bool HttpParser::parse_target(std::string_view target) {
  if (target.find('#') != std::string_view::npos) return fail(400, "fragment in request target");
  std::string_view rest = target;
  if (rest.front() != '/') {
    std::size_t scheme = 0;
    if (istarts_with(rest, "http://")) scheme = 7;
    else if (istarts_with(rest, "https://")) scheme = 8;
    if (scheme == 0) return fail(400, "request target must be origin-form or absolute-form");
    rest.remove_prefix(scheme);
    const std::size_t end = rest.find_first_of("/?");
    const std::string_view authority = rest.substr(0, end);
    if (authority.empty() || authority.find('@') != std::string_view::npos)
      return fail(400, "invalid authority in request target");
    authority_ = std::string(authority);
    rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end);
  }
  const std::size_t q = rest.find('?');
  std::string_view raw_path = rest.substr(0, q);
  req_.query = q == std::string_view::npos ? std::string() : std::string(rest.substr(q + 1));
  if (raw_path.empty()) raw_path = "/";
  if (raw_path.front() != '/') return fail(400, "request path must start with '/'");

  for (std::size_t i = 0; i < raw_path.size(); ++i) {
    if (raw_path[i] != '%') continue;
    if (i + 2 >= raw_path.size() || hex_digit(raw_path[i + 1]) < 0 || hex_digit(raw_path[i + 2]) < 0)
      return fail(400, "malformed percent-escape in path");
    i += 2;
  }
  const std::string decoded = percent_decode(raw_path);
  for (const char c : decoded) {
    if (c == '\0') return fail(400, "NUL byte in path");
    if (is_ctl(c)) return fail(400, "control character in path");
  }
  auto norm = normalise_path(decoded);
  if (!norm) return fail(400, "path escapes the root");
  req_.path = std::move(*norm);
  return true;
}

bool HttpParser::interpret_fields() {
  int hosts = 0;
  std::optional<std::uint64_t> length;
  bool length_overflow = false;
  bool has_te = false;
  std::vector<std::string> codings;
  bool conn_close = false, conn_keep_alive = false;

  for (const auto& [name, value] : req_.headers) {
    if (name == "host") {
      ++hosts;
    } else if (name == "content-length") {
      bool bad = false;
      for_each_list_element(value, [&](std::string_view e) {
        if (bad) return;
        if (e.empty() || !std::all_of(e.begin(), e.end(), is_digit)) {
          bad = true;
          return;
        }
        std::uint64_t v = 0;
        for (const char c : e) {
          const auto d = static_cast<std::uint64_t>(c - '0');
          if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10) {
            length_overflow = true;
            v = std::numeric_limits<std::uint64_t>::max();
            break;
          }
          v = v * 10 + d;
        }
        if (length && *length != v) bad = true;
        length = v;
      });
      if (bad) return fail(400, "invalid or conflicting Content-Length");
    } else if (name == "transfer-encoding") {
      has_te = true;
      for_each_list_element(value, [&](std::string_view e) {
        if (!e.empty()) codings.push_back(to_lower(e));
      });
    } else if (name == "connection") {
      for_each_list_element(value, [&](std::string_view e) {
        if (iequals(e, "close")) conn_close = true;
        else if (iequals(e, "keep-alive")) conn_keep_alive = true;
      });
    } else if (name == "expect") {
      if (iequals(trim_ows(value), "100-continue")) expect_continue_ = true;
    }
  }

  if (hosts > 1) return fail(400, "multiple Host header fields");
  if (!authority_.empty()) {
    // RFC 9112 §3.2.2: the authority of an absolute-form target replaces Host.
    auto it = std::find_if(req_.headers.begin(), req_.headers.end(), [](const auto& kv) { return kv.first == "host"; });
    if (it != req_.headers.end()) it->second = authority_;
    else req_.headers.emplace_back("host", authority_);
  } else if (minor_ >= 1 && hosts == 0) {
    return fail(400, "missing Host header field");
  }

  if (has_te) {
    if (length) return fail(400, "both Content-Length and Transfer-Encoding present");
    if (minor_ == 0) return fail(400, "Transfer-Encoding in an HTTP/1.0 request");
    if (codings.empty() || codings.back() != "chunked") return fail(400, "chunked must be the final transfer coding");
    if (codings.size() > 1) return fail(501, "unsupported transfer coding");
    body_mode_ = BodyMode::Chunked;
    chunk_ = Chunk::Size;
  } else if (length) {
    if (length_overflow || *length > limits_.max_body_bytes)
      return fail(413, "request body exceeds " + std::to_string(limits_.max_body_bytes) + " bytes");
    content_length_ = length;
    remaining_ = *length;
    body_mode_ = *length > 0 ? BodyMode::Length : BodyMode::None;
    if (*length > 0) req_.body.reserve(static_cast<std::size_t>(*length));
  }
  keep_alive_ = minor_ >= 1 ? !conn_close : (conn_keep_alive && !conn_close);
  return true;
}

std::size_t HttpParser::feed_body(std::string_view data) {
  if (body_mode_ == BodyMode::Chunked) return feed_chunked(data);
  const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, data.size()));
  req_.body.append(data.data(), take);
  remaining_ -= take;
  if (remaining_ == 0) state_ = State::Complete;
  return take;
}

std::size_t HttpParser::feed_chunked(std::string_view data) {
  std::size_t used = 0;
  while (used < data.size() && state_ == State::Body) {
    if (chunk_ == Chunk::Data) {
      const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, data.size() - used));
      req_.body.append(data.data() + used, take);
      used += take;
      remaining_ -= take;
      if (remaining_ == 0) chunk_ = Chunk::DataEnd;
      continue;
    }
    // Size, DataEnd and Trailer are line-oriented.
    const std::string_view rest = data.substr(used);
    const std::size_t nl = rest.find('\n');
    const std::size_t take = nl == std::string_view::npos ? rest.size() : nl + 1;
    if (chunk_ == Chunk::Trailer) {
      if (trailer_bytes_ + line_.size() + take > limits_.max_header_bytes) {
        fail(431, "chunked trailer section exceeds " + std::to_string(limits_.max_header_bytes) + " bytes");
        return used;
      }
    } else if (line_.size() + take > kMaxChunkLine) {
      fail(400, "chunk size line too long");
      return used;
    }
    line_.append(rest.data(), take);
    used += take;
    if (nl == std::string_view::npos) break;

    std::string_view line(line_);
    line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.find('\r') != std::string_view::npos) {
      fail(400, "bare CR in chunked framing");
      return used;
    }
    bool ok = true;
    if (chunk_ == Chunk::Size) {
      ok = on_chunk_size_line(line);
    } else if (chunk_ == Chunk::DataEnd) {
      if (!line.empty()) ok = fail(400, "missing CRLF after chunk data");
      else chunk_ = Chunk::Size;
    } else {
      trailer_bytes_ += line_.size();
      ok = on_trailer_line(line);
    }
    line_.clear();
    if (!ok) return used;
  }
  return used;
}

bool HttpParser::on_chunk_size_line(std::string_view line) {
  std::uint64_t size = 0;
  std::size_t i = 0;
  for (; i < line.size(); ++i) {
    const int d = hex_digit(line[i]);
    if (d < 0) break;
    if (size > (std::numeric_limits<std::uint64_t>::max() >> 4)) {
      return fail(413, "request body exceeds " + std::to_string(limits_.max_body_bytes) + " bytes");
    }
    size = (size << 4) | static_cast<std::uint64_t>(d);
  }
  if (i == 0) return fail(400, "invalid chunk size");
  std::string_view ext = line.substr(i);
  while (!ext.empty() && (ext.front() == ' ' || ext.front() == '\t')) ext.remove_prefix(1);
  if (!ext.empty()) {
    if (ext.front() != ';') return fail(400, "invalid chunk size");
    for (const char c : ext)
      if (is_ctl(c) && c != '\t') return fail(400, "control character in chunk extension");
  }
  if (size == 0) {
    chunk_ = Chunk::Trailer;
    return true;
  }
  if (req_.body.size() + size > limits_.max_body_bytes)
    return fail(413, "request body exceeds " + std::to_string(limits_.max_body_bytes) + " bytes");
  remaining_ = size;
  chunk_ = Chunk::Data;
  return true;
}

bool HttpParser::on_trailer_line(std::string_view line) {
  if (line.empty()) {
    state_ = State::Complete;
    return true;
  }
  // Trailer fields are validated like header fields and then discarded:
  // nothing in this server consumes them, and merging them into the headers
  // after the security checks ran would be a hazard.
  if (line.front() == ' ' || line.front() == '\t') return fail(400, "obsolete line folding in trailer");
  const std::size_t colon = line.find(':');
  if (colon == std::string_view::npos || !is_token(line.substr(0, colon)))
    return fail(400, "malformed trailer field");
  for (const char c : line.substr(colon + 1))
    if (is_ctl(c) && c != '\t') return fail(400, "control character in trailer field");
  return true;
}

}  // namespace qm::net
