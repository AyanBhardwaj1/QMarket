#pragma once
// Arena history: a record of every session that ran, and its exact replay.
//
// A record is small. It holds:
//   * the session's configuration (scenario, seed, length, bot, player);
//   * the journal of client messages with the session time at which each was
//     handled;
//   * when and why the session ended;
//   * the headline result;
//   * the engine's outcome digest.
// It holds no prices. The engine is deterministic given the seed and the
// stamped messages (arena_engine.hpp), so the whole session is rebuilt on
// demand:
//   1. a fresh engine with the recorded configuration starts at t = 0;
//   2. for each journal entry it advances to the entry's time and handles
//      the message (pause, resume and speed controls move no simulated time
//      and are skipped);
//   3. it advances to the recorded end time, and ends with the recorded
//      reason when that was not completion.
// The replay's digest is compared with the recorded one. Equal digests prove
// that every fill, both accounts and the clock came out the same. A
// difference means the record was made by a build whose market or bot
// behaves differently; the replay is still shown, marked as not matching.
// This is event sourcing: the input log is the source of truth, and every
// derived view (book replay, P&L path, per-fill markouts) comes from it.
//
// Storage: data_dir/arena/history/<id>.json, one file per session, written
// atomically, numbered in the order recorded. The newest max_records are kept;
// older files are deleted. Files that fail to parse are skipped at load.
// Thread-safe.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qm/app/arena_engine.hpp"
#include "qm/net/json.hpp"

namespace qm::app {

struct ArenaRecord {
  static constexpr int kFormat = 1;

  std::string id;
  std::uint64_t seq = 0;  // assigned by ArenaHistory::add: the order of recording
  std::string desk_version;
  std::string ended_at;  // ISO-8601 UTC
  ArenaConfig config;    // scenario, seed, duration_s, speed, bot and player; the rest default
  double end_t = 0.0;    // session time at the end
  EndReason reason = EndReason::Completed;
  double pnl = 0.0;
  std::size_t fills = 0;
  double markout_5s = 0.0;
  std::optional<double> bot_pnl;
  std::uint64_t digest = 0;
  std::vector<ArenaEngine::JournalEntry> journal;
  bool journal_complete = true;

  bool ranked() const noexcept {
    return (reason == EndReason::Completed || reason == EndReason::Player) && fills > 0 && config.forked_from.empty();
  }
  /// The stored file.
  net::Json to_json() const;
  /// The list entry: everything except the journal, with its length.
  net::Json summary_json() const;
  /// Throws std::invalid_argument (or net::JsonTypeError) on a malformed record.
  static ArenaRecord from_json(const net::Json& j);
};

/// The record of an engine that has ended.
ArenaRecord make_arena_record(std::string id, const ArenaEngine& e, std::string ended_at);

/// "0123456789abcdef".
std::string digest_hex(std::uint64_t d);

/// Forking: a new live session that continues `rec` from session time t.
/// fork_config() checks t (0 <= t < end, with at least a second left) and the
/// journal (409 when incomplete) and returns the record's configuration
/// marked as a fork. fork_arena_record() then rebuilds, in a fresh engine
/// built from that configuration, the market and the player's state at t by
/// applying the journal up to and including t, exactly as a replay does, and
/// leaves the engine paused there with the player's resting and in-flight
/// orders live. The applied messages are journaled again, so the fork's own
/// record replays from t = 0. Returns the number of messages applied.
ArenaConfig fork_config(const ArenaRecord& rec, double t);
std::size_t fork_arena_record(const ArenaRecord& rec, ArenaEngine& e);

/// Rebuilds a recorded session. The result is:
///   {"id", "verified", "digest", "recorded_digest", "recorded_with", "config",
///    "end": {"t", "reason"}, "actions", "report", "depth": {"t", "bids", "asks", "own"}}
/// "report" is the end report (mid, fair value and account paths, fills with
/// markouts, insights). "depth" holds the top five levels and the player's
/// resting orders at each 1-second sample, aligned with report.mid.t. Throws
/// net::ApiError 409 when the journal is incomplete.
net::Json replay_arena_record(const ArenaRecord& rec);

class ArenaHistory {
 public:
  /// Loads dir/*.json (creating dir if needed).
  ArenaHistory(std::filesystem::path dir, std::size_t max_records = 100);

  /// Numbers, persists and indexes `rec`, then deletes the oldest records
  /// beyond the limit. Returns false if the file could not be written.
  bool add(ArenaRecord rec);
  /// Summaries, newest first.
  std::vector<net::Json> list() const;
  std::optional<ArenaRecord> load(std::string_view id) const;
  bool remove(std::string_view id);
  bool contains(std::string_view id) const;
  std::size_t size() const;
  const std::filesystem::path& dir() const noexcept { return dir_; }

 private:
  struct Entry {
    std::uint64_t seq;
    net::Json summary;
  };
  std::filesystem::path file_of(std::string_view id) const;

  std::filesystem::path dir_;
  std::size_t max_records_;
  mutable std::mutex mu_;
  std::map<std::string, Entry, std::less<>> index_;
  std::uint64_t next_seq_ = 1;
};

}  // namespace qm::app
