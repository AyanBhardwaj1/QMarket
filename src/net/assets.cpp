#include "qm/net/assets.hpp"

namespace qm::net {

std::string make_etag(std::string_view content) {
  static constexpr char kHex[] = "0123456789abcdef";
  const std::uint64_t h = fnv1a64(content);
  std::string out(18, '"');
  for (int i = 0; i < 16; ++i) out[static_cast<std::size_t>(1 + i)] = kHex[(h >> (60 - 4 * i)) & 0xF];
  return out;
}

const StaticAsset* find_asset(std::span<const StaticAsset> assets, std::string_view path) noexcept {
  for (const StaticAsset& a : assets)
    if (a.path == path) return &a;
  return nullptr;
}

}  // namespace qm::net
