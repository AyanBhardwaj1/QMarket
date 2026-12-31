#pragma once
// Incremental HTTP/1.x request parser (RFC 9112), independent of sockets.
//
// feed() accepts bytes in arbitrary chunks and returns how many it consumed.
// It stops at the end of a complete request, so bytes that belong to the
// next pipelined request (or to a WebSocket stream after an upgrade) are
// left with the caller. After complete() or failed(), call reset() before
// parsing the next request.
//
// The parser is deliberately strict, because a request it accepts is handed
// to application code on a server reachable by every web page the user
// visits:
//  * request line: exactly `method SP target SP HTTP/d.d`; a token method;
//    origin-form or absolute-form targets only; no control characters;
//  * header fields: token names (lower-cased into HttpRequest::headers), no
//    whitespace before the colon, no obs-fold, no bare CR, no control
//    characters in values;
//  * framing: Content-Length (repeated values must agree) or chunked
//    Transfer-Encoding, never both (request smuggling); other transfer
//    codings are 501; HTTP/1.1 requires exactly one Host;
//  * path: escapes must be well formed, the decoded path may not contain
//    NUL or other control characters, and dot segments are resolved, with a
//    path that climbs above the root rejected. HttpRequest::path is the
//    decoded, normalised path; HttpRequest::query is the raw query.
//
// Errors carry the status to answer with: 400 malformed, 413 body over the
// limit, 431 header section over the limit, 501 unsupported transfer coding,
// 505 unsupported HTTP version.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "qm/net/http.hpp"

namespace qm::net {

struct HttpParserLimits {
  /// Request line plus header fields (and, separately, chunked trailers).
  std::size_t max_header_bytes = std::size_t{64} << 10;
  std::size_t max_body_bytes = std::size_t{16} << 20;
};

class HttpParser {
 public:
  enum class State : std::uint8_t { Headers, Body, Complete, Error };

  explicit HttpParser(HttpParserLimits limits = {}) : limits_(limits) {}

  /// Consumes bytes and returns the number used; never reads past the end of
  /// the current request. Returns 0 once complete or failed.
  std::size_t feed(std::string_view data);
  /// Clears all per-request state (limits are kept).
  void reset();

  State state() const noexcept { return state_; }
  bool headers_complete() const noexcept { return state_ == State::Body || state_ == State::Complete; }
  bool complete() const noexcept { return state_ == State::Complete; }
  bool failed() const noexcept { return state_ == State::Error; }
  /// True once any byte of a request (other than leading blank lines) has
  /// been consumed; distinguishes an idle connection from a stalled request.
  bool in_progress() const noexcept { return state_ != State::Headers || !head_.empty(); }

  /// 400, 413, 431, 501 or 505 when failed(); 0 otherwise.
  int error_status() const noexcept { return error_status_; }
  const std::string& error_message() const noexcept { return error_message_; }

  /// The request; fields are valid once headers_complete(), the body once
  /// complete(). The caller may move from it before reset().
  HttpRequest& request() noexcept { return req_; }
  const HttpRequest& request() const noexcept { return req_; }

  int http_minor() const noexcept { return minor_; }
  /// HTTP/1.1 defaults to persistent unless "Connection: close"; HTTP/1.0
  /// is persistent only with "Connection: keep-alive".
  bool keep_alive() const noexcept { return keep_alive_; }
  bool chunked() const noexcept { return body_mode_ == BodyMode::Chunked; }
  std::optional<std::uint64_t> content_length() const noexcept { return content_length_; }
  bool expect_continue() const noexcept { return expect_continue_; }

 private:
  enum class BodyMode : std::uint8_t { None, Length, Chunked };
  enum class Chunk : std::uint8_t { Size, Data, DataEnd, Trailer };

  std::size_t feed_head(std::string_view data);
  std::size_t feed_body(std::string_view data);
  std::size_t feed_chunked(std::string_view data);
  bool parse_head();
  bool parse_request_line(std::string_view line);
  bool parse_target(std::string_view target);
  bool interpret_fields();
  bool on_chunk_size_line(std::string_view line);
  bool on_trailer_line(std::string_view line);
  bool fail(int status, std::string message);

  HttpParserLimits limits_;
  State state_ = State::Headers;
  HttpRequest req_;

  std::string head_;            // raw request line + fields, through the blank line
  std::size_t line_start_ = 0;  // start of the current line inside head_
  int leading_blank_lines_ = 0;
  std::string authority_;       // from an absolute-form target

  int minor_ = 1;
  bool keep_alive_ = true;
  bool expect_continue_ = false;
  BodyMode body_mode_ = BodyMode::None;
  std::optional<std::uint64_t> content_length_;
  std::uint64_t remaining_ = 0;  // Content-Length bytes or bytes left in the current chunk

  Chunk chunk_ = Chunk::Size;
  std::string line_;             // partial chunk-size / trailer line
  std::size_t trailer_bytes_ = 0;

  int error_status_ = 0;
  std::string error_message_;
};

}  // namespace qm::net
