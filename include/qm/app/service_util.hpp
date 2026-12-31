#pragma once
// Helpers shared by the Desk workspace and analytics services:
//
//  * request-field readers that name the offending field in their errors
//    (400 for a wrong JSON type, 422 for a value outside its domain);
//  * finite-safe JSON output (non-finite numbers become null) and chart
//    series downsampled with Largest-Triangle-Three-Buckets;
//  * percentiles, a small fork-join helper and atomic file writes.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qm/net/json.hpp"

namespace qm::app::svc {

// ---------------------------------------------------------------------------
// Request validation
// ---------------------------------------------------------------------------

/// "parent.key" (or "key" when parent is empty), used in error messages.
std::string field_path(std::string_view parent, std::string_view key);

/// ApiError 400: "field '<path>': expected <want>".
[[noreturn]] void type_error(std::string_view path, std::string_view want);
/// ApiError 422: "field '<path>': <why>".
[[noreturn]] void value_error(std::string_view path, std::string_view why);

/// Optional number in [lo, hi]; `def` when missing or null.
double number_field(const net::Json& obj, std::string_view key, double def, double lo, double hi,
                    std::string_view parent = {});
/// Optional number in [lo, hi]; nullopt when missing or null.
std::optional<double> optional_number(const net::Json& obj, std::string_view key, double lo, double hi,
                                      std::string_view parent = {});
/// Optional integer in [lo, hi]; `def` when missing or null. Non-integral numbers are a 400.
std::int64_t int_field(const net::Json& obj, std::string_view key, std::int64_t def, std::int64_t lo, std::int64_t hi,
                       std::string_view parent = {});
bool bool_field(const net::Json& obj, std::string_view key, bool def, std::string_view parent = {});
/// Optional string of at most max_len bytes; `def` when missing or null.
std::string string_field(const net::Json& obj, std::string_view key, std::string_view def, std::size_t max_len,
                         std::string_view parent = {});
/// Required non-empty string (after trimming blanks) of at most max_len bytes.
std::string required_string(const net::Json& obj, std::string_view key, std::size_t max_len,
                            std::string_view parent = {});
/// Optional array of strings (empty when missing or null).
std::vector<std::string> string_list(const net::Json& obj, std::string_view key, std::string_view parent = {});
/// Optional object member: nullptr when missing or null, 400 when not an object.
const net::Json* object_field(const net::Json& obj, std::string_view key, std::string_view parent = {});

/// Trims ASCII blanks at both ends.
std::string_view trim(std::string_view s) noexcept;
/// ASCII lower case.
std::string lower(std::string_view s);
/// x with thousands separators and the given decimals, for prose: 1,234,567.
std::string grouped(double x, int decimals = 0);

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

/// The number, or null when it is NaN or infinite.
net::Json num(double x);
net::Json num_array(const std::vector<double>& xs);

/// Largest-Triangle-Three-Buckets point selection (Steinarsson 2013): at most
/// `max_points` strictly increasing indices into y that always include the
/// first and the last point. Series that already fit are returned whole.
/// Within each bucket LTTB keeps the point spanning the largest triangle with
/// its neighbours, which preserves peaks and troughs far better than striding.
std::vector<std::size_t> lttb_indices(const std::vector<double>& y, std::size_t max_points);

/// {"dates": [...], "values": [...]} with at most max_points points (LTTB).
net::Json series_json(const std::vector<std::string>& dates, const std::vector<double>& values,
                      std::size_t max_points = 1000);

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

/// Percentile with linear interpolation between order statistics (R type 7,
/// NumPy's default); p in [0, 1]. NaN for an empty sample.
double percentile(std::vector<double> x, double p);

/// Several type-7 percentiles at once. `probs` must be ascending; `x` is
/// reordered. Each percentile costs one nth_element on the part of the array
/// not yet partitioned, so k percentiles of n values take O(k n) time instead
/// of the O(n log n) of a full sort.
void percentiles_inplace(std::vector<double>& x, const std::vector<double>& probs, std::vector<double>& out);

// ---------------------------------------------------------------------------
// Concurrency and files
// ---------------------------------------------------------------------------

/// Runs fn(i) for every i in [0, n) on up to `max_threads` threads (0 means the
/// hardware concurrency, capped at 8). Work is handed out dynamically. The
/// first exception thrown by any task is rethrown once all threads have joined.
void parallel_for(std::size_t n, const std::function<void(std::size_t)>& fn, std::size_t max_threads = 0);

/// Writes `content` to `path` atomically: a uniquely named temporary file in
/// the same directory is written, fsync'ed and renamed over `path`, then the
/// directory is fsync'ed. Throws std::runtime_error on failure.
void write_file_atomic(const std::filesystem::path& path, std::string_view content);

}  // namespace qm::app::svc
