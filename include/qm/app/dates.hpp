#pragma once
// Proleptic Gregorian calendar arithmetic on serial day numbers (days since
// 1970-01-01), using Howard Hinnant's branch-light civil-date algorithms
// (http://howardhinnant.github.io/date_algorithms.html). Everything here is
// pure and thread-safe; in particular the UTC timestamp avoids gmtime().

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace qm::app::dates {

struct Civil {
  int y = 1970;
  unsigned m = 1;  // 1..12
  unsigned d = 1;  // 1..31
};

constexpr bool is_leap(int y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

constexpr unsigned days_in_month(int y, unsigned m) noexcept {
  constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return m == 2 && is_leap(y) ? 29u : kDays[(m - 1) % 12];
}

constexpr bool valid(int y, unsigned m, unsigned d) noexcept {
  return m >= 1 && m <= 12 && d >= 1 && d <= days_in_month(y, m);
}

/// Serial day number of y-m-d (1970-01-01 is 0).
constexpr std::int64_t from_civil(int y, unsigned m, unsigned d) noexcept {
  y -= m <= 2 ? 1 : 0;
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);                 // [0, 399]
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;  // [0, 365]
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            // [0, 146096]
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

constexpr Civil to_civil(std::int64_t z) noexcept {
  z += 719468;
  const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const auto doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  const auto y = static_cast<int>(static_cast<std::int64_t>(yoe) + era * 400 + (m <= 2 ? 1 : 0));
  return {y, m, d};
}

/// 0 = Sunday ... 6 = Saturday.
constexpr unsigned weekday(std::int64_t z) noexcept {
  return static_cast<unsigned>(z >= -4 ? (z + 4) % 7 : (z + 5) % 7 + 6);
}

constexpr bool is_business_day(std::int64_t z) noexcept {
  const unsigned w = weekday(z);
  return w != 0 && w != 6;
}

inline std::string to_iso(std::int64_t z) {
  const Civil c = to_civil(z);
  char buf[48];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", c.y, c.m, c.d);
  return buf;
}

/// Strict "YYYY-MM-DD" with a valid calendar date.
inline std::optional<std::int64_t> parse_iso(std::string_view s) noexcept {
  if (s.size() != 10 || s[4] != '-' || s[7] != '-') return std::nullopt;
  int v[3] = {0, 0, 0};
  const std::size_t start[3] = {0, 5, 8}, len[3] = {4, 2, 2};
  for (int k = 0; k < 3; ++k) {
    for (std::size_t i = 0; i < len[k]; ++i) {
      const char c = s[start[k] + i];
      if (c < '0' || c > '9') return std::nullopt;
      v[k] = v[k] * 10 + (c - '0');
    }
  }
  const auto m = static_cast<unsigned>(v[1]), d = static_cast<unsigned>(v[2]);
  if (!valid(v[0], m, d)) return std::nullopt;
  return from_civil(v[0], m, d);
}

/// Current UTC time as "YYYY-MM-DDTHH:MM:SSZ".
inline std::string utc_timestamp() {
  const auto now = std::chrono::system_clock::now();
  const std::int64_t secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
  std::int64_t days = secs / 86400, rem = secs % 86400;
  if (rem < 0) rem += 86400, --days;
  const Civil c = to_civil(days);
  char buf[64];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02dZ", c.y, c.m, c.d, static_cast<int>(rem / 3600),
                static_cast<int>(rem / 60 % 60), static_cast<int>(rem % 60));
  return buf;
}

}  // namespace qm::app::dates
