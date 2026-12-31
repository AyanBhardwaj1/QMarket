#pragma once
// WebSocket protocol pieces (RFC 6455) that need no socket: the opening
// handshake key, a frame encoder, an incremental UTF-8 validator and an
// incremental message decoder. The server (http_server.cpp) owns the I/O and
// the closing-handshake state; everything here is pure and unit-testable.
//
// Decoder design:
//  * Bytes are fed in arbitrary chunks; complete frames are parsed out and
//    turned into events (whole text messages, pings, pongs, close, error).
//  * Every protocol violation maps to the close code the endpoint must send
//    when failing the connection: 1002 for framing errors (unmasked client
//    frame, reserved bits, unknown opcode, bad control frame, broken
//    fragmentation), 1003 for binary data when it is not accepted, 1007 for
//    invalid UTF-8 and 1009 for oversized messages. After a Close or Error
//    event the decoder ignores all further input.
//  * The size limit is checked against the frame header, before the payload
//    is buffered, so a peer cannot make us allocate more than the limit.
//  * UTF-8 is validated frame by frame as fragments arrive (a code point may
//    straddle fragments), so an invalid message fails at its first bad frame.
//  * Control frames may be interleaved with the fragments of a message.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qm::net::ws {

/// The GUID appended to Sec-WebSocket-Key (RFC 6455 §1.3).
inline constexpr std::string_view kHandshakeGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

/// base64(SHA-1(key + GUID)), the value of Sec-WebSocket-Accept.
std::string accept_key(std::string_view client_key);
/// A valid key is the base64 encoding of exactly 16 bytes (§4.1).
bool valid_client_key(std::string_view key);

enum class Opcode : std::uint8_t {
  Continuation = 0x0,
  Text = 0x1,
  Binary = 0x2,
  Close = 0x8,
  Ping = 0x9,
  Pong = 0xA,
};

namespace close_code {
inline constexpr std::uint16_t kNormal = 1000;
inline constexpr std::uint16_t kGoingAway = 1001;
inline constexpr std::uint16_t kProtocolError = 1002;
inline constexpr std::uint16_t kUnsupportedData = 1003;
inline constexpr std::uint16_t kNoStatus = 1005;  // never sent: "no code in the Close frame"
inline constexpr std::uint16_t kAbnormal = 1006;  // never sent: "closed without a Close frame"
inline constexpr std::uint16_t kInvalidPayload = 1007;
inline constexpr std::uint16_t kPolicyViolation = 1008;
inline constexpr std::uint16_t kMessageTooBig = 1009;
inline constexpr std::uint16_t kInternalError = 1011;
}  // namespace close_code

/// Codes a peer may legitimately put in a Close frame: 1000-1003, 1007-1014
/// and the registered/private ranges 3000-4999.
bool valid_close_code(std::uint16_t code) noexcept;

using MaskKey = std::array<std::uint8_t, 4>;

/// Size of the frame header for a payload of `n` bytes.
std::size_t frame_header_size(std::size_t n, bool masked) noexcept;
/// Appends one frame. Servers send unmasked frames (pass no mask); clients
/// must mask every frame.
void append_frame(std::string& out, Opcode op, std::string_view payload, bool fin = true,
                  const std::optional<MaskKey>& mask = std::nullopt);
std::string encode_frame(Opcode op, std::string_view payload, bool fin = true,
                         const std::optional<MaskKey>& mask = std::nullopt);
/// Close frame payload: big-endian code followed by the reason, truncated at
/// a UTF-8 boundary so the payload fits a control frame (125 bytes).
std::string close_payload(std::uint16_t code, std::string_view reason);

/// Incremental UTF-8 validator (Unicode Table 3-7: rejects overlong forms,
/// surrogates and code points above U+10FFFF).
class Utf8Validator {
 public:
  /// Returns false once the input seen so far cannot be valid UTF-8.
  bool feed(std::string_view s) noexcept;
  /// True when everything fed is valid and ends on a code-point boundary.
  bool complete() const noexcept { return !bad_ && need_ == 0; }
  void reset() noexcept { *this = Utf8Validator{}; }

 private:
  std::uint8_t need_ = 0;
  std::uint8_t lo_ = 0x80, hi_ = 0xBF;
  bool bad_ = false;
};
bool is_valid_utf8(std::string_view s) noexcept;

struct Event {
  enum class Kind : std::uint8_t { Text, Binary, Ping, Pong, Close, Error };
  Kind kind = Kind::Text;
  /// Message data, ping/pong payload, close reason or error description.
  std::string payload;
  /// Close: the peer's code (1005 when the frame had none). Error: the code
  /// to send when failing the connection.
  std::uint16_t code = 0;
};

struct DecoderOptions {
  /// Server role: frames from clients must be masked. A client decoding
  /// server frames sets this to false, and then masked frames are errors.
  bool expect_masked = true;
  std::size_t max_message_bytes = std::size_t{1} << 20;
  /// When false, a binary message fails the connection with 1003.
  bool allow_binary = false;
};

class Decoder {
 public:
  explicit Decoder(DecoderOptions opt = {}) : opt_(opt) {}

  /// Consumes all of `data`, appending zero or more events to `out`.
  void feed(std::string_view data, std::vector<Event>& out);
  /// True after a Close or Error event.
  bool done() const noexcept { return done_; }

 private:
  enum class Step : std::uint8_t { Parsed, NeedMore, Stop };
  Step parse_frame(std::vector<Event>& out);
  Step fail(std::vector<Event>& out, std::uint16_t code, std::string_view why);

  DecoderOptions opt_;
  std::string buf_;
  std::size_t pos_ = 0;
  bool in_message_ = false;
  Opcode message_op_ = Opcode::Text;
  std::string message_;
  Utf8Validator utf8_;
  bool done_ = false;
};

}  // namespace qm::net::ws
