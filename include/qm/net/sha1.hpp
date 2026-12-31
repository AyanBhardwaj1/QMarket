#pragma once
// SHA-1 (FIPS 180-4).
//
// The only consumer is the WebSocket opening handshake (RFC 6455 §4.2.2),
// where SHA-1 is a fixed part of the protocol rather than a security
// primitive: Sec-WebSocket-Accept proves the server understood the upgrade,
// nothing more. Do not use it where collision resistance matters.
//
// Streaming interface: update() any number of times, then finish(), which
// pads, returns the digest and resets the state so the object can be reused.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace qm::net {

using Sha1Digest = std::array<std::uint8_t, 20>;

class Sha1 {
 public:
  Sha1() noexcept { reset(); }

  void reset() noexcept;
  void update(const void* data, std::size_t n) noexcept;
  void update(std::string_view s) noexcept { update(s.data(), s.size()); }
  Sha1Digest finish() noexcept;

 private:
  void compress(const std::uint8_t* block) noexcept;

  std::array<std::uint32_t, 5> h_{};
  std::array<std::uint8_t, 64> buf_{};
  std::size_t buf_len_ = 0;
  std::uint64_t total_bytes_ = 0;
};

Sha1Digest sha1(std::string_view data) noexcept;
/// Lower-case hex of the digest (40 characters).
std::string sha1_hex(std::string_view data);

}  // namespace qm::net
