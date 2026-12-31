// WebSocket (RFC 6455) handshake, frame codec and UTF-8 validation: tests
// that need no socket.
#include <string>
#include <string_view>
#include <vector>

#include "qm/net/websocket.hpp"
#include "qm/test/qm_test.hpp"

namespace ws = qm::net::ws;
using ws::Event;
using ws::Opcode;

namespace {

const ws::MaskKey kMask{0x37, 0xfa, 0x21, 0x3d};

std::string client_frame(Opcode op, std::string_view payload, bool fin = true) {
  return ws::encode_frame(op, payload, fin, kMask);
}

std::vector<Event> decode(std::string_view bytes, ws::DecoderOptions opt = {}) {
  ws::Decoder d(opt);
  std::vector<Event> out;
  d.feed(bytes, out);
  return out;
}

/// The close code of the single Error event a stream produces (0 if none).
std::uint16_t error_code(std::string_view bytes, ws::DecoderOptions opt = {}) {
  for (const Event& e : decode(bytes, opt))
    if (e.kind == Event::Kind::Error) return e.code;
  return 0;
}

}  // namespace

TEST_CASE("net/ws: handshake accept key (RFC 6455 section 1.3 example)") {
  CHECK(ws::accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  CHECK(ws::valid_client_key("dGhlIHNhbXBsZSBub25jZQ=="));
  CHECK(!ws::valid_client_key(""));
  CHECK(!ws::valid_client_key("dGhlIHNhbXBsZSBub25jZQ"));      // missing padding
  CHECK(!ws::valid_client_key("dGhlIHNhbXBsZSBub25jZXM="));    // 17 bytes
  CHECK(!ws::valid_client_key("not base64 at all!!!!!!!"));
}

TEST_CASE("net/ws: RFC 6455 section 5.7 example frames") {
  // Unmasked "Hello" (server to client) and the masked variant.
  CHECK(ws::encode_frame(Opcode::Text, "Hello") == std::string("\x81\x05\x48\x65\x6c\x6c\x6f", 7));
  CHECK(client_frame(Opcode::Text, "Hello") == std::string("\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58", 11));
  // Fragmented unmasked "Hel" + "lo".
  const std::string frag = std::string("\x01\x03\x48\x65\x6c", 5) + std::string("\x80\x02\x6c\x6f", 4);
  ws::DecoderOptions client;
  client.expect_masked = false;
  auto ev = decode(frag, client);
  REQUIRE(ev.size() == 1u);
  CHECK(ev[0].kind == Event::Kind::Text);
  CHECK(ev[0].payload == "Hello");
  // Unmasked ping with "Hello", and the masked pong response.
  ev = decode(std::string("\x89\x05\x48\x65\x6c\x6c\x6f", 7), client);
  REQUIRE(ev.size() == 1u);
  CHECK(ev[0].kind == Event::Kind::Ping);
  CHECK(ev[0].payload == "Hello");
  ev = decode(std::string("\x8a\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58", 11));
  REQUIRE(ev.size() == 1u);
  CHECK(ev[0].kind == Event::Kind::Pong);
  CHECK(ev[0].payload == "Hello");
  // 256 bytes and 64 KiB binary headers from section 5.7.
  CHECK(ws::encode_frame(Opcode::Binary, std::string(256, 'x')).substr(0, 4) == std::string("\x82\x7E\x01\x00", 4));
  CHECK(ws::encode_frame(Opcode::Binary, std::string(65536, 'x')).substr(0, 10) ==
        std::string("\x82\x7F\x00\x00\x00\x00\x00\x01\x00\x00", 10));
}

TEST_CASE("net/ws: length encodings and masks round-trip at every split point") {
  for (std::size_t n : {0u, 1u, 125u, 126u, 127u, 1000u, 65535u, 65536u, 70000u}) {
    std::string payload(n, '\0');
    for (std::size_t i = 0; i < n; ++i) payload[i] = static_cast<char>('a' + i % 26);
    const std::string f = client_frame(Opcode::Text, payload);
    CHECK_EQ(f.size(), ws::frame_header_size(n, true) + n);
    if (n < 126) CHECK_EQ(ws::frame_header_size(n, true), 6u);
    else if (n <= 65535) CHECK_EQ(ws::frame_header_size(n, true), 8u);
    else CHECK_EQ(ws::frame_header_size(n, true), 14u);
    const auto ev = decode(f);
    REQUIRE(ev.size() == 1u);
    CHECK(ev[0].kind == Event::Kind::Text);
    CHECK(ev[0].payload == payload);
  }
  // Every two-way split of a frame sequence yields the same events.
  const std::string stream = client_frame(Opcode::Text, "first") + client_frame(Opcode::Ping, "p") +
                             client_frame(Opcode::Text, std::string(300, 'z')) +
                             client_frame(Opcode::Close, ws::close_payload(1000, "bye"));
  for (std::size_t cut = 0; cut <= stream.size(); ++cut) {
    ws::Decoder d;
    std::vector<Event> ev;
    d.feed(std::string_view(stream).substr(0, cut), ev);
    d.feed(std::string_view(stream).substr(cut), ev);
    REQUIRE(ev.size() == 4u);
    CHECK(ev[0].payload == "first");
    CHECK(ev[1].kind == Event::Kind::Ping);
    CHECK(ev[2].payload == std::string(300, 'z'));
    CHECK(ev[3].kind == Event::Kind::Close);
    CHECK_EQ(ev[3].code, 1000);
    CHECK(ev[3].payload == "bye");
    CHECK(d.done());
  }
  // Byte at a time.
  ws::Decoder d;
  std::vector<Event> ev;
  for (char c : stream) d.feed(std::string_view(&c, 1), ev);
  CHECK_EQ(ev.size(), 4u);
}

TEST_CASE("net/ws: fragmentation with interleaved control frames") {
  const std::string s = client_frame(Opcode::Text, "Hel", false) + client_frame(Opcode::Ping, "x") +
                        client_frame(Opcode::Continuation, "lo, ", false) + client_frame(Opcode::Pong, "") +
                        client_frame(Opcode::Continuation, "world", true) + client_frame(Opcode::Text, "next");
  const auto ev = decode(s);
  REQUIRE(ev.size() == 4u);
  CHECK(ev[0].kind == Event::Kind::Ping);
  CHECK(ev[0].payload == "x");
  CHECK(ev[1].kind == Event::Kind::Pong);
  CHECK(ev[2].kind == Event::Kind::Text);
  CHECK(ev[2].payload == "Hello, world");
  CHECK(ev[3].payload == "next");
  // Empty fragments are legal.
  const auto e2 = decode(client_frame(Opcode::Text, "", false) + client_frame(Opcode::Continuation, "", true));
  REQUIRE(e2.size() == 1u);
  CHECK(e2[0].payload.empty());
  // A close frame in the middle of a fragmented message ends the stream.
  const auto e3 = decode(client_frame(Opcode::Text, "a", false) + client_frame(Opcode::Close, ""));
  REQUIRE(e3.size() == 1u);
  CHECK(e3[0].kind == Event::Kind::Close);
  CHECK_EQ(e3[0].code, ws::close_code::kNoStatus);
}

TEST_CASE("net/ws: protocol errors map to the right close codes") {
  using namespace ws::close_code;
  // Client frames must be masked; server frames must not be.
  CHECK_EQ(error_code(ws::encode_frame(Opcode::Text, "hi")), kProtocolError);
  ws::DecoderOptions client;
  client.expect_masked = false;
  CHECK_EQ(error_code(client_frame(Opcode::Text, "hi"), client), kProtocolError);
  // Reserved bits without an extension.
  for (unsigned char rsv : {0x40, 0x20, 0x10}) {
    std::string f = client_frame(Opcode::Text, "hi");
    f[0] = static_cast<char>(f[0] | rsv);
    CHECK_EQ(error_code(f), kProtocolError);
  }
  // Reserved opcodes.
  for (int op : {3, 4, 5, 6, 7, 0xB, 0xC, 0xD, 0xE, 0xF})
    CHECK_EQ(error_code(client_frame(static_cast<Opcode>(op), "x")), kProtocolError);
  // Control frames: no fragmentation, at most 125 bytes.
  CHECK_EQ(error_code(client_frame(Opcode::Ping, "x", false)), kProtocolError);
  CHECK_EQ(error_code(client_frame(Opcode::Ping, std::string(126, 'p'))), kProtocolError);
  CHECK_EQ(error_code(client_frame(Opcode::Ping, std::string(125, 'p'))), 0);
  // Broken fragmentation.
  CHECK_EQ(error_code(client_frame(Opcode::Continuation, "x")), kProtocolError);
  CHECK_EQ(error_code(client_frame(Opcode::Text, "a", false) + client_frame(Opcode::Text, "b")), kProtocolError);
  // Binary data is refused with 1003 unless allowed.
  CHECK_EQ(error_code(client_frame(Opcode::Binary, "\x01\x02")), kUnsupportedData);
  ws::DecoderOptions bin;
  bin.allow_binary = true;
  const auto eb = decode(client_frame(Opcode::Binary, std::string("\x00\xff", 2)), bin);
  REQUIRE(eb.size() == 1u);
  CHECK(eb[0].kind == Event::Kind::Binary);
  CHECK(eb[0].payload == std::string("\x00\xff", 2));
  // Size limit: single frame and accumulated fragments, checked from the
  // header alone (the payload need not have arrived).
  ws::DecoderOptions small;
  small.max_message_bytes = 10;
  CHECK_EQ(error_code(client_frame(Opcode::Text, std::string(10, 'a')), small), 0);
  CHECK_EQ(error_code(client_frame(Opcode::Text, std::string(11, 'a')), small), kMessageTooBig);
  CHECK_EQ(error_code(client_frame(Opcode::Text, "123456", false) + client_frame(Opcode::Continuation, "78901"), small),
           kMessageTooBig);
  {
    const std::string big = client_frame(Opcode::Text, std::string(1 << 20, 'a'));
    ws::Decoder d(small);
    std::vector<Event> ev;
    d.feed(std::string_view(big).substr(0, 10), ev);  // opcode and length only: no mask, no payload
    REQUIRE(ev.size() == 1u);
    CHECK_EQ(ev[0].code, kMessageTooBig);
  }
  // 64-bit length with the top bit set.
  std::string huge = "\x81\xFF";
  huge += std::string("\x80\x00\x00\x00\x00\x00\x00\x00", 8);
  huge += std::string(reinterpret_cast<const char*>(kMask.data()), 4);
  CHECK_EQ(error_code(huge), kProtocolError);
  // After an error, further input is ignored.
  ws::Decoder d;
  std::vector<Event> ev;
  d.feed(ws::encode_frame(Opcode::Text, "unmasked"), ev);
  d.feed(client_frame(Opcode::Text, "ignored"), ev);
  CHECK_EQ(ev.size(), 1u);
  CHECK(d.done());
}

TEST_CASE("net/ws: invalid UTF-8 in text messages is 1007") {
  using ws::close_code::kInvalidPayload;
  CHECK_EQ(error_code(client_frame(Opcode::Text, "\xC3\x28")), kInvalidPayload);
  CHECK_EQ(error_code(client_frame(Opcode::Text, "\xC0\xAF")), kInvalidPayload);        // overlong
  CHECK_EQ(error_code(client_frame(Opcode::Text, "\xED\xA0\x80")), kInvalidPayload);    // surrogate
  CHECK_EQ(error_code(client_frame(Opcode::Text, "\xF4\x90\x80\x80")), kInvalidPayload);  // > U+10FFFF
  CHECK_EQ(error_code(client_frame(Opcode::Text, "ok\xE2\x82")), kInvalidPayload);      // truncated at the end
  // A code point split across fragments is valid...
  const std::string euro = "\xE2\x82\xAC";
  const auto ok = decode(client_frame(Opcode::Text, euro.substr(0, 1), false) +
                         client_frame(Opcode::Continuation, euro.substr(1, 1), false) +
                         client_frame(Opcode::Continuation, euro.substr(2), true));
  REQUIRE(ok.size() == 1u);
  CHECK(ok[0].payload == euro);
  // ...and an invalid fragment fails at once, before the message is finished.
  {
    ws::Decoder d;
    std::vector<Event> ev;
    d.feed(client_frame(Opcode::Text, "fine", false), ev);
    CHECK(ev.empty());
    d.feed(client_frame(Opcode::Continuation, "\xFF", false), ev);
    REQUIRE(ev.size() == 1u);
    CHECK_EQ(ev[0].code, kInvalidPayload);
  }
  // Close reasons must be UTF-8 too.
  CHECK_EQ(error_code(client_frame(Opcode::Close, std::string("\x03\xE8\xFF", 3))), kInvalidPayload);
}

TEST_CASE("net/ws: close frame payloads") {
  using namespace ws::close_code;
  auto close_event = [](std::string_view payload) {
    const auto ev = decode(client_frame(Opcode::Close, payload));
    return ev.empty() ? Event{Event::Kind::Error, "none", 0} : ev[0];
  };
  Event e = close_event("");
  CHECK(e.kind == Event::Kind::Close);
  CHECK_EQ(e.code, kNoStatus);
  e = close_event(ws::close_payload(4000, "custom"));
  CHECK(e.kind == Event::Kind::Close);
  CHECK_EQ(e.code, 4000);
  CHECK(e.payload == "custom");
  CHECK(close_event("\x03").kind == Event::Kind::Error);  // one-byte payload
  for (std::uint16_t bad : {0, 999, 1004, 1005, 1006, 1015, 1100, 2999, 5000}) {
    const Event b = close_event(ws::close_payload(bad, ""));
    CHECK(b.kind == Event::Kind::Error);
    CHECK_EQ(b.code, kProtocolError);
  }
  for (std::uint16_t good : {1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011, 3000, 4999})
    CHECK(close_event(ws::close_payload(good, "")).kind == Event::Kind::Close);
  // Reasons are truncated to fit a control frame, never inside a code point.
  std::string long_reason;
  for (int i = 0; i < 60; ++i) long_reason += "\xC3\xA9";  // 120 bytes of 'é'
  long_reason = "ab" + long_reason;                        // 122 bytes: shifts the boundary
  long_reason += "\xE2\x82\xAC";                           // 125 bytes
  const std::string p = ws::close_payload(1000, long_reason);
  CHECK(p.size() <= 125u);
  CHECK(ws::is_valid_utf8(std::string_view(p).substr(2)));
  CHECK_EQ(p.size(), 2u + 122u);
  CHECK(ws::close_payload(1000, "\xFF").size() == 2u);  // invalid reasons are dropped
}

TEST_CASE("net/ws: UTF-8 validator") {
  CHECK(ws::is_valid_utf8(""));
  CHECK(ws::is_valid_utf8("plain ASCII"));
  CHECK(ws::is_valid_utf8("\xC2\x80\xDF\xBF"));                  // U+0080, U+07FF
  CHECK(ws::is_valid_utf8("\xE0\xA0\x80\xEF\xBF\xBF"));          // U+0800, U+FFFF
  CHECK(ws::is_valid_utf8("\xED\x9F\xBF\xEE\x80\x80"));          // around the surrogates
  CHECK(ws::is_valid_utf8("\xF0\x90\x80\x80\xF4\x8F\xBF\xBF"));  // U+10000, U+10FFFF
  CHECK(!ws::is_valid_utf8("\x80"));
  CHECK(!ws::is_valid_utf8("\xC1\xBF"));
  CHECK(!ws::is_valid_utf8("\xE0\x9F\xBF"));
  CHECK(!ws::is_valid_utf8("\xED\xBF\xBF"));
  CHECK(!ws::is_valid_utf8("\xF0\x8F\xBF\xBF"));
  CHECK(!ws::is_valid_utf8("\xF5\x80\x80\x80"));
  CHECK(!ws::is_valid_utf8("\xFE"));
  CHECK(!ws::is_valid_utf8("\xE2\x82"));
  // Incremental feeding across every split of a multi-byte string.
  const std::string s = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80z";
  for (std::size_t cut = 0; cut <= s.size(); ++cut) {
    ws::Utf8Validator v;
    CHECK(v.feed(std::string_view(s).substr(0, cut)));
    CHECK(v.feed(std::string_view(s).substr(cut)));
    CHECK(v.complete());
  }
  ws::Utf8Validator v;
  CHECK(v.feed("\xE2\x82"));
  CHECK(!v.complete());
  CHECK(!v.feed("\x41"));
  CHECK(!v.complete());
  v.reset();
  CHECK(v.complete());
}
