#pragma once
// Base64 (RFC 4648 §4, standard alphabet, padded).
//
// The decoder is strict, because its one job in the server is validating a
// Sec-WebSocket-Key: the length must be a multiple of four, '=' may appear
// only as final padding, no whitespace or URL-safe characters are accepted,
// and the unused bits of the last quantum must be zero (§3.5), so every byte
// string has exactly one accepted encoding.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace qm::net {

std::string base64_encode(std::string_view bytes);
inline std::string base64_encode(std::span<const std::uint8_t> bytes) {
  return base64_encode(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

/// nullopt on any deviation from the canonical padded encoding.
std::optional<std::string> base64_decode(std::string_view text);

}  // namespace qm::net
