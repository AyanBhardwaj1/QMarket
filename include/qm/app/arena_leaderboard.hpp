#pragma once
// Local Arena leaderboard: the best kMaxEntries ranked sessions by P&L,
// persisted as JSON ({"entries": [...]}, the GET /api/arena/leaderboard
// body). Every change rewrites the file atomically: the content goes to a
// uniquely named temporary file in the same directory, which is then renamed
// over the old one, so a crash leaves either the old or the new list. A
// missing or unreadable file starts an empty board; malformed entries are
// skipped. Thread-safe.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "qm/net/json.hpp"

namespace qm::app {

struct LeaderboardEntry {
  std::string player;
  std::string scenario;
  double pnl = 0.0;
  std::size_t fills = 0;
  double markout_5s = 0.0;
  std::string ended_at;  // ISO-8601 UTC, e.g. 2026-12-31T23:59:59Z
  std::uint64_t seed = 0;
  std::string session;  // id of the recorded session (arena_history.hpp); empty for older entries

  net::Json to_json() const;
};

/// Keeps [A-Za-z0-9 _.-], collapses runs of spaces, trims, and truncates to
/// 24 characters; an empty result becomes "anon".
std::string sanitize_player_name(std::string_view raw);
/// "YYYY-MM-DDTHH:MM:SSZ".
std::string iso8601_utc(std::chrono::system_clock::time_point tp);

class ArenaLeaderboard {
 public:
  static constexpr std::size_t kMaxEntries = 50;

  explicit ArenaLeaderboard(std::filesystem::path file);

  /// Inserts by P&L (ties keep the earlier entry first) and persists. Returns
  /// false if the file could not be written (the entry is kept in memory).
  bool add(LeaderboardEntry e);
  std::vector<LeaderboardEntry> entries() const;
  net::Json to_json() const;
  const std::filesystem::path& path() const noexcept { return file_; }

 private:
  bool save_locked() const;
  std::filesystem::path file_;
  mutable std::mutex mu_;
  std::vector<LeaderboardEntry> entries_;
};

}  // namespace qm::app
