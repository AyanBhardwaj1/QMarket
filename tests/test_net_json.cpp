#include <cmath>
#include <string>

#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/net/json.hpp"
#include "qm/test/qm_test.hpp"

using qm::net::Json;
using qm::net::JsonError;

TEST_CASE("net/json: scalars, containers and round trip") {
  const Json j = Json::parse(R"( {"a": 1, "b": [true, false, null], "c": "x\ny", "d": -2.5e-3, "e": {}} )");
  CHECK(j.is_object());
  CHECK_EQ(j.size(), 5u);
  CHECK_EQ(j["a"].as_int(), 1);
  CHECK(j["b"].at(0).as_bool());
  CHECK(j["b"].at(2).is_null());
  CHECK(j["c"].as_string() == "x\ny");
  CHECK_NEAR(j["d"].as_number(), -0.0025, 1e-18);
  CHECK(j["missing"].is_null());
  CHECK(j["e"].is_object());
  CHECK(Json::parse(j.dump()) == j);
  CHECK(Json::parse(j.dump(2)) == j);
  // Insertion order is preserved in the output.
  CHECK(j.dump() == R"({"a":1,"b":[true,false,null],"c":"x\ny","d":-0.0025,"e":{}})");
}

TEST_CASE("net/json: number formatting is canonical and round-trips") {
  CHECK(Json(0.0).dump() == "0");
  CHECK(Json(-0.0).dump() == "0");
  CHECK(Json(42).dump() == "42");
  CHECK(Json(-7.0).dump() == "-7");
  CHECK(Json(1e300).dump() == "1e+300");
  CHECK(Json(std::nan("")).dump() == "null");
  CHECK(Json(INFINITY).dump() == "null");
  CHECK(Json(9007199254740991.0).dump() == "9007199254740991");
  qm::Rng rng(99);
  for (int i = 0; i < 20000; ++i) {
    const double x = (rng.uniform() - 0.5) * std::pow(10.0, rng.uniform() * 40.0 - 20.0);
    const double y = Json::parse(Json(x).dump()).as_number();
    CHECK(x == y);
  }
}

TEST_CASE("net/json: strings, escapes and UTF-8") {
  CHECK(Json::parse(R"("\u00e9\u4e2d\ud83d\ude00")").as_string() == "\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80");
  CHECK(Json::parse("\"\xC3\xA9\"").as_string() == "\xC3\xA9");
  CHECK(Json(std::string("a\"b\\c\x01")).dump() == R"("a\"b\\c\u0001")");
  CHECK(Json::parse(R"("\/\b\f\r\t")").as_string() == "/\b\f\r\t");
  CHECK_THROWS(Json::parse("\"\xC0\xAF\""));            // overlong
  CHECK_THROWS(Json::parse("\"\xED\xA0\x80\""));        // encoded surrogate
  CHECK_THROWS(Json::parse("\"\xF4\x90\x80\x80\""));    // > U+10FFFF
  CHECK_THROWS(Json::parse("\"\x80\""));                // stray continuation
  CHECK_THROWS(Json::parse(R"("\ud83d")"));             // unpaired high surrogate
  CHECK_THROWS(Json::parse(R"("\ude00")"));             // unpaired low surrogate
  CHECK_THROWS(Json::parse("\"a\nb\""));                // raw control character
  CHECK_THROWS(Json::parse(R"("\x")"));                 // bad escape
}

TEST_CASE("net/json: rejects malformed documents") {
  const char* bad[] = {"",      "{",        "[1,]",     "{\"a\":1,}", "01",    "1.",    ".5",    "-",
                       "1e",    "+1",       "tru",      "nul",        "[1 2]", "{1:2}", "\"abc", "{\"a\" 1}",
                       "1 2",   "[[[]]",    "NaN",      "Infinity",   "1e999", "{}x",   "\x01"};
  for (const char* s : bad) CHECK_THROWS(Json::parse(s));
  // Depth bound.
  std::string deep(300, '[');
  deep += std::string(300, ']');
  CHECK_THROWS(Json::parse(deep));
  std::string ok(200, '[');
  ok += std::string(200, ']');
  CHECK(Json::parse(ok).is_array());
  CHECK(Json::parse("1e-400").as_number() == 0.0);  // underflow rounds to zero
  try {
    Json::parse("[1, 2, x]");
    CHECK(false);
  } catch (const JsonError& e) {
    CHECK_EQ(e.position(), 7u);
  }
}

TEST_CASE("net/json: builders, typed getters and errors") {
  Json j = Json::object({{"n", 3}, {"s", "hi"}, {"v", std::vector<double>{1, 2, 3}}});
  j["nested"]["deep"] = true;
  j["list"].push_back(1);
  j["list"].push_back("two");
  CHECK_EQ(j.int_or("n", 0), 3);
  CHECK_EQ(j.int_or("absent", 9), 9);
  CHECK(j.string_or("s", "") == "hi");
  CHECK(j["nested"].bool_or("deep", false));
  CHECK_EQ(j.numbers("v").size(), 3u);
  CHECK_THROWS(j.number("s"));
  CHECK_THROWS(j.number("absent"));
  CHECK_THROWS(j.strings("v"));
  CHECK_THROWS(j["s"].as_number());
  CHECK(j.erase("s"));
  CHECK(!j.contains("s"));
  // Repeated keys: last wins, one member.
  const Json d = Json::parse(R"({"k":1,"k":2})");
  CHECK_EQ(d.size(), 1u);
  CHECK_EQ(d["k"].as_int(), 2);
  // Object equality ignores member order.
  CHECK(Json::parse(R"({"a":1,"b":2})") == Json::parse(R"({"b":2,"a":1})"));
}

TEST_CASE("net/router: captures, wildcard, 405 and error mapping") {
  using namespace qm::net;
  Router r;
  r.get("/api/items/:id", [](const HttpRequest& q) { return HttpResponse::json(Json::object({{"id", q.param("id")}})); });
  r.post("/api/items", [](const HttpRequest& q) {
    const Json body = q.json();
    if (body.number("qty") <= 0) throw ApiError::unprocessable("qty must be positive");
    return HttpResponse::json(body, 201);
  });
  r.get("/static/*", [](const HttpRequest& q) { return HttpResponse::text(q.param("*")); });
  r.get("/boom", [](const HttpRequest&) -> HttpResponse { throw std::runtime_error("kaput"); });

  HttpRequest a;
  a.method = "GET";
  a.path = "/api/items/abc";
  auto ra = r.dispatch(a);
  REQUIRE(ra.has_value());
  CHECK(Json::parse(ra->body)["id"].as_string() == "abc");

  HttpRequest b;
  b.method = "POST";
  b.path = "/api/items";
  b.body = R"({"qty": 0})";
  CHECK_EQ(r.dispatch(b)->status, 422);
  b.body = R"({"qty": 2})";
  CHECK_EQ(r.dispatch(b)->status, 201);
  b.body = "{not json";
  auto rb = r.dispatch(b);
  CHECK_EQ(rb->status, 400);
  CHECK(Json::parse(rb->body)["error"]["code"].as_string() == "bad_request");
  b.body = R"({"qty": "x"})";
  CHECK_EQ(r.dispatch(b)->status, 400);

  HttpRequest c;
  c.method = "DELETE";
  c.path = "/api/items/abc";
  auto rc = r.dispatch(c);
  CHECK_EQ(rc->status, 405);

  HttpRequest d;
  d.method = "GET";
  d.path = "/static/css/app.css";
  CHECK(r.dispatch(d)->body == "css/app.css");

  HttpRequest e;
  e.method = "GET";
  e.path = "/nowhere";
  CHECK(!r.dispatch(e).has_value());

  HttpRequest f;
  f.method = "GET";
  f.path = "/boom";
  CHECK_EQ(r.dispatch(f)->status, 500);

  HttpRequest g;
  g.query = "a=1&name=hello%20world&plus=a+b&flag";
  CHECK(g.query_param("name").value() == "hello world");
  CHECK(g.query_param("plus").value() == "a b");
  CHECK(g.query_param("flag").value().empty());
  CHECK(!g.query_param("zzz").has_value());
  CHECK(percent_decode("%41%zz%4") == "A%zz%4");
}
