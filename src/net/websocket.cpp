#include "qm/net/websocket.hpp"

#include <algorithm>
#include <span>

#include "qm/net/base64.hpp"
#include "qm/net/sha1.hpp"

namespace qm::net::ws {

namespace {

constexpr std::size_t kMaxControlPayload = 125;

bool known_opcode(std::uint8_t op) noexcept {
  return op <= 0x2 || (op >= 0x8 && op <= 0xA);
}

}  // namespace

std::string accept_key(std::string_view client_key) {
  Sha1 h;
  h.update(client_key);
  h.update(kHandshakeGuid);
  const Sha1Digest d = h.finish();
  return base64_encode(std::span<const std::uint8_t>(d.data(), d.size()));
}

bool valid_client_key(std::string_view key) {
  const auto raw = base64_decode(key);
  return raw && raw->size() == 16;
}

bool valid_close_code(std::uint16_t code) noexcept {
  if (code >= 1000 && code <= 1003) return true;
  if (code >= 1007 && code <= 1014) return true;
  return code >= 3000 && code <= 4999;
}

std::size_t frame_header_size(std::size_t n, bool masked) noexcept {
  const std::size_t len_bytes = n < 126 ? 0 : (n <= 0xFFFF ? 2 : 8);
  return 2 + len_bytes + (masked ? 4 : 0);
}

void append_frame(std::string& out, Opcode op, std::string_view payload, bool fin,
                  const std::optional<MaskKey>& mask) {
  const std::size_t n = payload.size();
  out.reserve(out.size() + frame_header_size(n, mask.has_value()) + n);
  out.push_back(static_cast<char>((fin ? 0x80 : 0x00) | (static_cast<std::uint8_t>(op) & 0x0F)));
  const std::uint8_t mask_bit = mask ? 0x80 : 0x00;
  if (n < 126) {
    out.push_back(static_cast<char>(mask_bit | n));
  } else if (n <= 0xFFFF) {
    out.push_back(static_cast<char>(mask_bit | 126));
    out.push_back(static_cast<char>((n >> 8) & 0xFF));
    out.push_back(static_cast<char>(n & 0xFF));
  } else {
    out.push_back(static_cast<char>(mask_bit | 127));
    const auto n64 = static_cast<std::uint64_t>(n);
    for (int i = 7; i >= 0; --i) out.push_back(static_cast<char>((n64 >> (8 * i)) & 0xFF));
  }
  if (!mask) {
    out.append(payload);
    return;
  }
  for (std::uint8_t b : *mask) out.push_back(static_cast<char>(b));
  const std::size_t start = out.size();
  out.append(payload);
  for (std::size_t i = 0; i < n; ++i) out[start + i] = static_cast<char>(out[start + i] ^ (*mask)[i & 3]);
}

std::string encode_frame(Opcode op, std::string_view payload, bool fin, const std::optional<MaskKey>& mask) {
  std::string out;
  append_frame(out, op, payload, fin, mask);
  return out;
}

std::string close_payload(std::uint16_t code, std::string_view reason) {
  std::string out;
  out.push_back(static_cast<char>(code >> 8));
  out.push_back(static_cast<char>(code & 0xFF));
  if (!is_valid_utf8(reason)) return out;
  std::size_t n = std::min(reason.size(), kMaxControlPayload - 2);
  // Back off to a code-point boundary: never end on a lead or middle byte.
  while (n > 0 && n < reason.size() && (static_cast<unsigned char>(reason[n]) & 0xC0) == 0x80) --n;
  out.append(reason.substr(0, n));
  return out;
}

bool Utf8Validator::feed(std::string_view s) noexcept {
  if (bad_) return false;
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    if (need_ == 0) {
      if (c < 0x80) continue;
      if (c >= 0xC2 && c <= 0xDF) {
        need_ = 1;
      } else if (c == 0xE0) {
        need_ = 2;
        lo_ = 0xA0;  // excludes overlong 3-byte forms
      } else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) {
        need_ = 2;
      } else if (c == 0xED) {
        need_ = 2;
        hi_ = 0x9F;  // excludes UTF-16 surrogates U+D800..U+DFFF
      } else if (c == 0xF0) {
        need_ = 3;
        lo_ = 0x90;  // excludes overlong 4-byte forms
      } else if (c >= 0xF1 && c <= 0xF3) {
        need_ = 3;
      } else if (c == 0xF4) {
        need_ = 3;
        hi_ = 0x8F;  // caps at U+10FFFF
      } else {
        bad_ = true;  // continuation byte, C0/C1 overlong lead, or F5..FF
        return false;
      }
    } else {
      if (c < lo_ || c > hi_) {
        bad_ = true;
        return false;
      }
      lo_ = 0x80;
      hi_ = 0xBF;
      --need_;
    }
  }
  return true;
}

bool is_valid_utf8(std::string_view s) noexcept {
  Utf8Validator v;
  return v.feed(s) && v.complete();
}

Decoder::Step Decoder::fail(std::vector<Event>& out, std::uint16_t code, std::string_view why) {
  done_ = true;
  out.push_back(Event{Event::Kind::Error, std::string(why), code});
  return Step::Stop;
}

void Decoder::feed(std::string_view data, std::vector<Event>& out) {
  if (done_) return;
  buf_.append(data);
  for (;;) {
    const Step s = parse_frame(out);
    if (s != Step::Parsed) break;
  }
  if (done_) {
    buf_.clear();
    pos_ = 0;
    message_.clear();
    return;
  }
  if (pos_ > 0) {
    buf_.erase(0, pos_);
    pos_ = 0;
  }
}

Decoder::Step Decoder::parse_frame(std::vector<Event>& out) {
  using close_code::kInvalidPayload;
  using close_code::kMessageTooBig;
  using close_code::kProtocolError;
  using close_code::kUnsupportedData;

  const std::size_t avail = buf_.size() - pos_;
  if (avail < 2) return Step::NeedMore;
  const auto* p = reinterpret_cast<const std::uint8_t*>(buf_.data() + pos_);
  const bool fin = (p[0] & 0x80) != 0;
  const std::uint8_t rsv = p[0] & 0x70;
  const std::uint8_t op = p[0] & 0x0F;
  const bool masked = (p[1] & 0x80) != 0;
  const std::uint8_t len7 = p[1] & 0x7F;

  if (rsv != 0) return fail(out, kProtocolError, "reserved bits set without a negotiated extension");
  if (!known_opcode(op)) return fail(out, kProtocolError, "unknown opcode");
  const bool control = (op & 0x8) != 0;
  if (control && !fin) return fail(out, kProtocolError, "fragmented control frame");
  if (control && len7 > kMaxControlPayload) return fail(out, kProtocolError, "control frame payload over 125 bytes");
  if (masked != opt_.expect_masked)
    return fail(out, kProtocolError, opt_.expect_masked ? "client frame is not masked" : "server frame is masked");

  std::size_t header = 2;
  std::uint64_t len = len7;
  if (len7 == 126) {
    if (avail < 4) return Step::NeedMore;
    len = (std::uint64_t{p[2]} << 8) | p[3];
    header = 4;
  } else if (len7 == 127) {
    if (avail < 10) return Step::NeedMore;
    len = 0;
    for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
    if ((len >> 63) != 0) return fail(out, kProtocolError, "frame length has the most significant bit set");
    header = 10;
  }
  // Sequencing and size are decided from the length alone, so an oversized
  // frame is refused before its mask or payload arrives.
  if (!control) {
    if (op == 0x0) {
      if (!in_message_) return fail(out, kProtocolError, "continuation frame without a message in progress");
    } else {
      if (in_message_) return fail(out, kProtocolError, "new data frame inside a fragmented message");
      if (op == 0x2 && !opt_.allow_binary) return fail(out, kUnsupportedData, "binary messages are not supported");
    }
    const std::uint64_t so_far = op == 0x0 ? message_.size() : 0;
    if (len > opt_.max_message_bytes || so_far + len > opt_.max_message_bytes)
      return fail(out, kMessageTooBig, "message exceeds the size limit");
  }
  MaskKey key{};
  if (masked) {
    if (avail < header + 4) return Step::NeedMore;
    for (int i = 0; i < 4; ++i) key[static_cast<std::size_t>(i)] = p[header + static_cast<std::size_t>(i)];
    header += 4;
  }
  if (avail - header < len) return Step::NeedMore;

  const auto n = static_cast<std::size_t>(len);
  std::string payload(buf_, pos_ + header, n);
  if (masked)
    for (std::size_t i = 0; i < n; ++i) payload[i] = static_cast<char>(payload[i] ^ key[i & 3]);
  pos_ += header + n;

  if (control) {
    switch (static_cast<Opcode>(op)) {
      case Opcode::Ping:
        out.push_back(Event{Event::Kind::Ping, std::move(payload), 0});
        return Step::Parsed;
      case Opcode::Pong:
        out.push_back(Event{Event::Kind::Pong, std::move(payload), 0});
        return Step::Parsed;
      default: {  // Close
        if (n == 1) return fail(out, kProtocolError, "close frame with a one-byte payload");
        std::uint16_t code = close_code::kNoStatus;
        std::string reason;
        if (n >= 2) {
          code = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8) |
                                            static_cast<unsigned char>(payload[1]));
          if (!valid_close_code(code)) return fail(out, kProtocolError, "invalid close code");
          reason = payload.substr(2);
          if (!is_valid_utf8(reason)) return fail(out, kInvalidPayload, "close reason is not valid UTF-8");
        }
        done_ = true;
        out.push_back(Event{Event::Kind::Close, std::move(reason), code});
        return Step::Stop;
      }
    }
  }

  if (op != 0x0) {
    in_message_ = true;
    message_op_ = static_cast<Opcode>(op);
    message_.clear();
    utf8_.reset();
  }
  if (message_op_ == Opcode::Text && !utf8_.feed(payload))
    return fail(out, kInvalidPayload, "text message is not valid UTF-8");
  message_ += payload;
  if (fin) {
    if (message_op_ == Opcode::Text && !utf8_.complete())
      return fail(out, kInvalidPayload, "text message ends inside a UTF-8 sequence");
    in_message_ = false;
    out.push_back(Event{message_op_ == Opcode::Text ? Event::Kind::Text : Event::Kind::Binary, std::move(message_), 0});
    message_.clear();
  }
  return Step::Parsed;
}

}  // namespace qm::net::ws
