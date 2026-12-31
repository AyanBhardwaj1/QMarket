// HTTP request parser, SHA-1 and base64: socket-free unit tests.
#include <string>
#include <string_view>
#include <vector>

#include "qm/net/assets.hpp"
#include "qm/net/base64.hpp"
#include "qm/net/http_parser.hpp"
#include "qm/net/sha1.hpp"
#include "qm/test/qm_test.hpp"

using qm::net::HttpParser;
using qm::net::HttpParserLimits;
using qm::net::HttpRequest;

namespace {

/// Feeds `chunks` in order and returns the parser (it may be complete,
/// failed or still waiting); `consumed` receives the total bytes used.
HttpParser parse_chunks(const std::vector<std::string_view>& chunks, std::size_t* consumed = nullptr,
                        HttpParserLimits limits = {}) {
  HttpParser p(limits);
  std::size_t used = 0;
  for (std::string_view c : chunks) {
    std::size_t off = 0;
    while (off < c.size() && !p.complete() && !p.failed()) {
      const std::size_t n = p.feed(c.substr(off));
      if (n == 0) break;
      off += n;
    }
    used += off;
  }
  if (consumed) *consumed = used;
  return p;
}

HttpParser parse(std::string_view s, HttpParserLimits limits = {}) { return parse_chunks({s}, nullptr, limits); }

int status_of(std::string_view s, HttpParserLimits limits = {}) {
  HttpParser p = parse(s, limits);
  return p.failed() ? p.error_status() : (p.complete() ? 200 : 0);
}

bool same_request(const HttpRequest& a, const HttpRequest& b) {
  return a.method == b.method && a.target == b.target && a.path == b.path && a.query == b.query &&
         a.headers == b.headers && a.body == b.body;
}

std::string hex(const qm::net::Sha1Digest& d) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (std::uint8_t b : d) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0xF]);
  }
  return out;
}

}  // namespace

TEST_CASE("net/parser: request line, lower-cased headers, path and query") {
  HttpParser p = parse(
      "GET /api/datasets/demo%20x?limit=5&q=a%20b HTTP/1.1\r\n"
      "Host: 127.0.0.1:8740\r\n"
      "X-Custom-Header:   padded value \t\r\n"
      "Accept: */*\r\n"
      "\r\n");
  REQUIRE(p.complete());
  const HttpRequest& r = p.request();
  CHECK(r.method == "GET");
  CHECK(r.target == "/api/datasets/demo%20x?limit=5&q=a%20b");
  CHECK(r.path == "/api/datasets/demo x");
  CHECK(r.query == "limit=5&q=a%20b");
  CHECK(r.query_param("q").value() == "a b");
  REQUIRE(r.headers.size() == 3u);
  CHECK(r.headers[0].first == "host");
  CHECK(r.headers[1].first == "x-custom-header");
  CHECK(r.headers[1].second == "padded value");
  CHECK(r.header("X-CUSTOM-HEADER") == "padded value");
  CHECK(r.body.empty());
  CHECK(p.keep_alive());
  CHECK_EQ(p.http_minor(), 1);
  CHECK(!p.content_length().has_value());
}

TEST_CASE("net/parser: every split point gives the same request") {
  const std::string msg =
      "POST /api/risk?x=1 HTTP/1.1\r\n"
      "Host: localhost:8740\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: 27\r\n"
      "\r\n"
      "{\"portfolio\": \"demo\", \"a\":1}";
  HttpParser whole = parse(msg);
  REQUIRE(whole.complete());
  CHECK(whole.request().body == "{\"portfolio\": \"demo\", \"a\":1");
  for (std::size_t cut = 0; cut <= msg.size(); ++cut) {
    std::size_t used = 0;
    HttpParser p = parse_chunks({std::string_view(msg).substr(0, cut), std::string_view(msg).substr(cut)}, &used);
    CHECK(p.complete());
    CHECK(same_request(p.request(), whole.request()));
    CHECK_EQ(used, msg.size() - 1);  // the last byte is not part of the declared body
  }
  // Three-way splits through the header/body boundary.
  const std::size_t hb = msg.find("\r\n\r\n");
  for (std::size_t a = hb - 3; a <= hb + 5; ++a)
    for (std::size_t b = a; b <= hb + 8; ++b) {
      HttpParser p = parse_chunks({std::string_view(msg).substr(0, a), std::string_view(msg).substr(a, b - a),
                                   std::string_view(msg).substr(b)});
      CHECK(p.complete());
      CHECK(same_request(p.request(), whole.request()));
    }
}

TEST_CASE("net/parser: byte-at-a-time feeding and pipelined requests") {
  const std::string two =
      "GET /a HTTP/1.1\r\nHost: h\r\n\r\n"
      "POST /b HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nxyzGET /c HTTP/1.1\r\nHost: h\r\n\r\n";
  std::vector<HttpRequest> got;
  HttpParser p;
  std::size_t i = 0;
  while (i < two.size()) {
    const std::size_t n = p.feed(std::string_view(two).substr(i, 1));
    i += n;
    if (p.complete()) {
      got.push_back(p.request());
      p.reset();
    }
    REQUIRE(!p.failed());
    REQUIRE(n == 1);
  }
  REQUIRE(got.size() == 3u);
  CHECK(got[0].path == "/a");
  CHECK(got[1].path == "/b");
  CHECK(got[1].body == "xyz");
  CHECK(got[2].path == "/c");

  // One feed of everything stops exactly at the end of the first request.
  HttpParser q;
  const std::size_t n1 = q.feed(two);
  REQUIRE(q.complete());
  CHECK_EQ(n1, two.find("POST"));
}

TEST_CASE("net/parser: chunked request bodies") {
  const std::string msg =
      "POST /api/x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n"
      "5\r\nhello\r\n"
      "1A;ext=1;name=\"v\"\r\n"
      "abcdefghijklmnopqrstuvwxyz\r\n"
      "0\r\n"
      "X-Trailer: yes\r\n"
      "\r\n";
  HttpParser whole = parse(msg);
  REQUIRE(whole.complete());
  CHECK(whole.chunked());
  CHECK(whole.request().body == "helloabcdefghijklmnopqrstuvwxyz");
  for (std::size_t cut = 0; cut <= msg.size(); ++cut) {
    std::size_t used = 0;
    HttpParser p = parse_chunks({std::string_view(msg).substr(0, cut), std::string_view(msg).substr(cut)}, &used);
    CHECK(p.complete());
    CHECK(p.request().body == whole.request().body);
    CHECK_EQ(used, msg.size());
  }
  // Bare LF line endings are accepted in the framing too.
  CHECK_EQ(status_of("POST / HTTP/1.1\nHost: h\nTransfer-Encoding: chunked\n\n3\nabc\n0\n\n"), 200);
  // Malformed framing.
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n"), 400);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcX\r\n"), 400);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n3 x\r\nabc\r\n"), 400);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(5000, '1')),
           400);
  // Chunked must be the final coding; other codings are not implemented.
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: gzip\r\n\r\n"), 400);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"), 501);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: Chunked\r\n\r\n0\r\n\r\n"), 200);
}

TEST_CASE("net/parser: header and body limits") {
  HttpParserLimits lim;
  lim.max_header_bytes = 256;
  lim.max_body_bytes = 100;
  const std::string base = "GET / HTTP/1.1\r\nHost: h\r\n";
  // A header section just within the limit parses; one byte more is 431.
  std::string fits = base + "X: ";
  fits += std::string(256 - fits.size() - 4, 'a') + "\r\n\r\n";
  REQUIRE(fits.size() == 256u);
  CHECK_EQ(status_of(fits, lim), 200);
  std::string over = base + "X: ";
  over += std::string(256 - over.size() - 3, 'a') + "\r\n\r\n";
  CHECK_EQ(status_of(over, lim), 431);
  // An unterminated header line that never ends is caught at the limit.
  CHECK_EQ(status_of(base + "X: " + std::string(1000, 'a'), lim), 431);
  // Byte-by-byte feeding hits the same limit.
  {
    HttpParser p(lim);
    const std::string big = base + "X: " + std::string(1000, 'a');
    for (char c : big) {
      p.feed(std::string_view(&c, 1));
      if (p.failed()) break;
    }
    CHECK(p.failed());
    CHECK_EQ(p.error_status(), 431);
  }
  // Content-Length over the limit is refused as soon as the headers are in.
  {
    HttpParser p(lim);
    p.feed("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 101\r\n\r\n");
    CHECK(p.failed());
    CHECK_EQ(p.error_status(), 413);
  }
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 100\r\n\r\n" + std::string(100, 'x'), lim), 200);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 99999999999999999999999\r\n\r\n", lim), 413);
  // Chunked bodies are limited by their running total.
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n32\r\n" + std::string(50, 'x') +
                         "\r\n33\r\n",
                     lim),
           413);
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFFFFF\r\n", lim),
           413);
  // Trailers count against the header limit.
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nT: " +
                         std::string(300, 'x') + "\r\n\r\n",
                     lim),
           431);
}

TEST_CASE("net/parser: malformed request lines and fields") {
  const char* bad[] = {
      "GARBAGE\r\n\r\n",
      "GET /\r\nHost: h\r\n\r\n",
      "GET  / HTTP/1.1\r\nHost: h\r\n\r\n",          // double space
      "GET / HTTP/1.1 \r\nHost: h\r\n\r\n",          // trailing space
      "G(T / HTTP/1.1\r\nHost: h\r\n\r\n",           // not a token
      "GET / http/1.1\r\nHost: h\r\n\r\n",           // case-sensitive version
      "GET / HTTP/1\r\nHost: h\r\n\r\n",
      "GET / FTP/1.1\r\nHost: h\r\n\r\n",
      "GET relative HTTP/1.1\r\nHost: h\r\n\r\n",    // not origin-form
      "GET * HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET /a#frag HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET /a\x01 HTTP/1.1\r\nHost: h\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nBad Name: x\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nName : x\r\n\r\n",  // space before colon
      "GET / HTTP/1.1\r\nHost: h\r\nNoColon\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nX: a\r\n folded\r\n\r\n",
      "GET / HTTP/1.1\r\nHost: h\r\nX: a\rb\r\n\r\n",  // bare CR
      "GET / HTTP/1.1\r\nHost: h\r\nX: a\x7f\r\n\r\n",
      "GET / HTTP/1.1\r\n\r\n",                         // HTTP/1.1 without Host
      "GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: -1\r\n\r\n",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1x\r\n\r\n",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: \r\n\r\n",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n",
      "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n",
      "GET http://user@h/ HTTP/1.1\r\n\r\n",
  };
  for (const char* b : bad) {
    HttpParser p = parse(b);
    CHECK(p.failed());
    CHECK_EQ(p.error_status(), 400);
    CHECK(!p.error_message().empty());
    if (p.error_status() != 400) std::fprintf(stderr, "      input: %s\n", b);
  }
  // Repeated identical Content-Length values are allowed (RFC 9112 §6.3).
  CHECK_EQ(status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 2, 2\r\nContent-Length: 2\r\n\r\nab"), 200);
  // Leading blank lines are tolerated, an endless stream of them is not.
  CHECK_EQ(status_of("\r\n\r\nGET / HTTP/1.1\r\nHost: h\r\n\r\n"), 200);
  CHECK_EQ(status_of(std::string(40, '\n') + "GET / HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
}

TEST_CASE("net/parser: HTTP versions and keep-alive defaults") {
  CHECK_EQ(status_of("GET / HTTP/2.0\r\nHost: h\r\n\r\n"), 505);
  CHECK_EQ(status_of("GET / HTTP/0.9\r\nHost: h\r\n\r\n"), 505);
  CHECK_EQ(status_of("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"), 505);
  CHECK_EQ(status_of("GET / HTTP/3\r\nHost: h\r\n\r\n"), 505);
  {
    HttpParser p = parse("GET / HTTP/1.0\r\n\r\n");  // Host is optional in 1.0
    REQUIRE(p.complete());
    CHECK_EQ(p.http_minor(), 0);
    CHECK(!p.keep_alive());
  }
  CHECK(parse("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n").keep_alive());
  CHECK(!parse("GET / HTTP/1.1\r\nHost: h\r\nConnection: foo, close\r\n\r\n").keep_alive());
  CHECK(parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n").keep_alive());
  {
    HttpParser p = parse("GET / HTTP/1.2\r\nHost: h\r\n\r\n");  // a higher 1.x minor is handled as 1.1
    REQUIRE(p.complete());
    CHECK_EQ(p.http_minor(), 1);
  }
  CHECK(parse("POST / HTTP/1.1\r\nHost: h\r\nExpect: 100-Continue\r\nContent-Length: 1\r\n\r\n").expect_continue());
}

TEST_CASE("net/parser: path decoding, normalisation and traversal") {
  auto path_of = [](std::string_view target) {
    HttpParser p = parse("GET " + std::string(target) + " HTTP/1.1\r\nHost: h\r\n\r\n");
    return p.complete() ? p.request().path : std::string("<error ") + std::to_string(p.error_status()) + ">";
  };
  CHECK(path_of("/") == "/");
  CHECK(path_of("/a/b") == "/a/b");
  CHECK(path_of("/a/b/") == "/a/b/");
  CHECK(path_of("//a///b") == "/a/b");
  CHECK(path_of("/a/./b") == "/a/b");
  CHECK(path_of("/a/b/../c") == "/a/c");
  CHECK(path_of("/a/b/..") == "/a/");
  CHECK(path_of("/a/..") == "/");
  CHECK(path_of("/%7Euser/%E2%82%AC") == "/~user/\xE2\x82\xAC");
  CHECK(path_of("/a%2fb") == "/a/b");
  CHECK(path_of("/a+b") == "/a+b");  // '+' is literal in paths
  CHECK(path_of("/..") == "<error 400>");
  CHECK(path_of("/../etc/passwd") == "<error 400>");
  CHECK(path_of("/a/../../etc/passwd") == "<error 400>");
  CHECK(path_of("/%2e%2e/secret") == "<error 400>");
  CHECK(path_of("/a/%2E%2E/%2e%2E/x") == "<error 400>");
  CHECK(path_of("/..%2fsecret") == "<error 400>");
  CHECK(path_of("/a%00b") == "<error 400>");
  CHECK(path_of("/a%0Ab") == "<error 400>");
  CHECK(path_of("/a%zz") == "<error 400>");
  CHECK(path_of("/a%4") == "<error 400>");
  // Query is kept raw; dots in it are not path segments.
  HttpParser q = parse("GET /x?p=../../y&z=%00 HTTP/1.1\r\nHost: h\r\n\r\n");
  REQUIRE(q.complete());
  CHECK(q.request().path == "/x");
  CHECK(q.request().query == "p=../../y&z=%00");
  // Absolute-form: the authority replaces Host.
  HttpParser abs = parse("GET http://127.0.0.1:8740/api/x?y=1 HTTP/1.1\r\nHost: evil.example\r\n\r\n");
  REQUIRE(abs.complete());
  CHECK(abs.request().path == "/api/x");
  CHECK(abs.request().query == "y=1");
  CHECK(abs.request().header("host") == "127.0.0.1:8740");
  HttpParser abs2 = parse("GET http://localhost HTTP/1.1\r\n\r\n");
  REQUIRE(abs2.complete());
  CHECK(abs2.request().path == "/");
}

TEST_CASE("net/parser: reset reuses the parser and in_progress tracks partial input") {
  HttpParser p;
  CHECK(!p.in_progress());
  p.feed("\r\n");
  CHECK(!p.in_progress());  // a stray blank line is not a request
  p.feed("GET /x HT");
  CHECK(p.in_progress());
  p.feed("TP/1.1\r\nHost: h\r\n\r\n");
  REQUIRE(p.complete());
  CHECK_EQ(p.feed("GET /y HTTP/1.1\r\n"), 0u);  // nothing is consumed past a complete request
  p.reset();
  CHECK(!p.in_progress());
  p.feed("GET /y HTTP/1.1\r\nHost: h\r\n\r\n");
  REQUIRE(p.complete());
  CHECK(p.request().path == "/y");
  p.reset();
  p.feed("BAD\r\n\r\n");
  CHECK(p.failed());
  p.reset();
  CHECK(!p.failed());
  CHECK_EQ(p.error_status(), 0);
}

TEST_CASE("net/sha1: FIPS 180 test vectors") {
  using qm::net::sha1;
  CHECK(hex(sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  CHECK(hex(sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
  CHECK(hex(sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
        "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
  CHECK(hex(sha1("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrst"
                 "nopqrstu")) == "a49b2446a02c645bf419f995b67091253a04a259");
  CHECK(hex(sha1(std::string(1000000, 'a'))) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
  CHECK(qm::net::sha1_hex("The quick brown fox jumps over the lazy dog") ==
        "2fd4e1c67a2d28fced849ee1bb76e7391b93eb12");
  // Streaming in uneven pieces (crossing block boundaries) matches one shot.
  qm::net::Sha1 h;
  const std::string m(1000000, 'a');
  std::size_t off = 0, step = 1;
  while (off < m.size()) {
    const std::size_t n = std::min(step, m.size() - off);
    h.update(std::string_view(m).substr(off, n));
    off += n;
    step = step * 3 % 997 + 1;
  }
  CHECK(hex(h.finish()) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
  // finish() resets the state.
  h.update("abc");
  CHECK(hex(h.finish()) == "a9993e364706816aba3e25717850c26c9cd0d89d");
  // Lengths around the padding boundary (55, 56, 63, 64 bytes).
  for (std::size_t n : {55u, 56u, 57u, 63u, 64u, 65u, 119u, 120u}) {
    const std::string s(n, 'x');
    qm::net::Sha1 a;
    for (char c : s) a.update(std::string_view(&c, 1));
    CHECK(hex(a.finish()) == hex(sha1(s)));
  }
}

TEST_CASE("net/base64: RFC 4648 test vectors and strict decoding") {
  using qm::net::base64_decode;
  using qm::net::base64_encode;
  const std::pair<const char*, const char*> vec[] = {{"", ""},         {"f", "Zg=="},       {"fo", "Zm8="},
                                                     {"foo", "Zm9v"},  {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="},
                                                     {"foobar", "Zm9vYmFy"}};
  for (const auto& [plain, enc] : vec) {
    CHECK(base64_encode(std::string_view(plain)) == enc);
    const auto d = base64_decode(enc);
    REQUIRE(d.has_value());
    CHECK(*d == plain);
  }
  // All byte values round-trip.
  std::string all;
  for (int i = 0; i < 256; ++i) all.push_back(static_cast<char>(i));
  CHECK(base64_decode(base64_encode(all)).value() == all);
  CHECK(base64_encode(std::string_view("\xff\xfe\xfd", 3)) == "//79");
  // Strictness.
  CHECK(!base64_decode("Zg").has_value());        // missing padding
  CHECK(!base64_decode("Zg=").has_value());
  CHECK(!base64_decode("Z===").has_value());
  CHECK(!base64_decode("Zh==").has_value());      // non-zero trailing bits
  CHECK(!base64_decode("Zm9=").has_value());
  CHECK(!base64_decode("Zg==Zg==").has_value());  // padding in the middle
  CHECK(!base64_decode("Zm9v\n").has_value());
  CHECK(!base64_decode("Zm-v").has_value());      // URL-safe alphabet
  CHECK(!base64_decode("Zm 9").has_value());
}

TEST_CASE("net/assets: MIME table and ETags") {
  using qm::net::mime_type_for;
  CHECK(mime_type_for("/index.html") == "text/html; charset=utf-8");
  CHECK(mime_type_for("/js/app.JS") == "text/javascript; charset=utf-8");
  CHECK(mime_type_for("/css/site.css") == "text/css; charset=utf-8");
  CHECK(mime_type_for("/img/logo.svg") == "image/svg+xml");
  CHECK(mime_type_for("/img/a.png") == "image/png");
  CHECK(mime_type_for("/data.json") == "application/json; charset=utf-8");
  CHECK(mime_type_for("/favicon.ico") == "image/x-icon");
  CHECK(mime_type_for("/f/inter.woff2") == "font/woff2");
  CHECK(mime_type_for("/robots.txt") == "text/plain; charset=utf-8");
  CHECK(mime_type_for("/js/app.js.map") == "application/json; charset=utf-8");
  CHECK(mime_type_for("/LICENSE") == "application/octet-stream");
  CHECK(mime_type_for("/dir.d/file") == "application/octet-stream");
  static_assert(qm::net::mime_type_for("a.html") == "text/html; charset=utf-8");
  // FNV-1a 64 reference values.
  static_assert(qm::net::fnv1a64("") == 0xcbf29ce484222325ull);
  static_assert(qm::net::fnv1a64("a") == 0xaf63dc4c8601ec8cull);
  static_assert(qm::net::fnv1a64("foobar") == 0x85944171f73967e8ull);
  CHECK(qm::net::make_etag("foobar") == "\"85944171f73967e8\"");
  CHECK(qm::net::make_etag("") == "\"cbf29ce484222325\"");
  const qm::net::StaticAsset table[] = {
      {"/a.js", "text/javascript", reinterpret_cast<const unsigned char*>("x"), 1, "\"1\""},
      {"/b.css", "text/css", reinterpret_cast<const unsigned char*>("y"), 1, "\"2\""}};
  CHECK(qm::net::find_asset(table, "/b.css") == &table[1]);
  CHECK(qm::net::find_asset(table, "/c") == nullptr);
  CHECK(table[0].bytes() == "x");
}
