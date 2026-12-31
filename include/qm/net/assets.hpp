#pragma once
// Static web assets compiled into the executable.
//
// The table returned by embedded_web_assets() is generated at build time by
// cmake/embed_assets.cmake from every file under web/ and is compiled into
// the separate qm_web_assets library, which only the qmarket_desk
// executable links. libqmarket and the tests never depend on a built UI;
// tests hand the server explicit asset tables instead.
//
// mime_type_for() is constexpr so the generated table can use it: the
// embedder and the development-mode disk server share one extension table.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qm::net {

struct StaticAsset {
  std::string_view path;  // served path, e.g. "/index.html", "/js/app.js"
  std::string_view mime;  // Content-Type
  const unsigned char* data;
  std::size_t size;
  std::string_view etag;  // quoted strong validator, e.g. "\"9f2c...\""

  std::string_view bytes() const noexcept { return {reinterpret_cast<const char*>(data), size}; }
};

/// Defined in the build-generated qm_web_assets.cpp, not in libqmarket.
std::span<const StaticAsset> embedded_web_assets();

namespace detail {
constexpr bool ext_is(std::string_view ext, std::string_view want) noexcept {
  if (ext.size() != want.size()) return false;
  for (std::size_t i = 0; i < ext.size(); ++i) {
    char c = ext[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (c != want[i]) return false;
  }
  return true;
}
}  // namespace detail

/// Content-Type by file extension (case-insensitive). Text types carry
/// charset=utf-8; unknown extensions are application/octet-stream, which
/// together with nosniff keeps browsers from guessing.
constexpr std::string_view mime_type_for(std::string_view path) noexcept {
  const std::size_t slash = path.rfind('/');
  const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
  const std::size_t dot = name.rfind('.');
  if (dot == std::string_view::npos) return "application/octet-stream";
  const std::string_view ext = name.substr(dot + 1);
  using detail::ext_is;
  if (ext_is(ext, "html") || ext_is(ext, "htm")) return "text/html; charset=utf-8";
  if (ext_is(ext, "js") || ext_is(ext, "mjs")) return "text/javascript; charset=utf-8";
  if (ext_is(ext, "css")) return "text/css; charset=utf-8";
  if (ext_is(ext, "svg")) return "image/svg+xml";
  if (ext_is(ext, "png")) return "image/png";
  if (ext_is(ext, "json") || ext_is(ext, "map")) return "application/json; charset=utf-8";
  if (ext_is(ext, "ico")) return "image/x-icon";
  if (ext_is(ext, "woff2")) return "font/woff2";
  if (ext_is(ext, "woff")) return "font/woff";
  if (ext_is(ext, "txt")) return "text/plain; charset=utf-8";
  if (ext_is(ext, "jpg") || ext_is(ext, "jpeg")) return "image/jpeg";
  if (ext_is(ext, "gif")) return "image/gif";
  if (ext_is(ext, "webp")) return "image/webp";
  if (ext_is(ext, "wasm")) return "application/wasm";
  if (ext_is(ext, "webmanifest")) return "application/manifest+json";
  return "application/octet-stream";
}

/// 64-bit FNV-1a, the content hash behind every ETag (embedded or on disk).
constexpr std::uint64_t fnv1a64(std::string_view data) noexcept {
  std::uint64_t h = 0xcbf29ce484222325ull;
  for (const char c : data) {
    h ^= static_cast<unsigned char>(c);
    h *= 0x100000001b3ull;
  }
  return h;
}

/// Quoted strong ETag: '"' + 16 lower-case hex digits of fnv1a64 + '"'.
std::string make_etag(std::string_view content);

/// Exact-path lookup (linear; the server builds its own index).
const StaticAsset* find_asset(std::span<const StaticAsset> assets, std::string_view path) noexcept;

}  // namespace qm::net
