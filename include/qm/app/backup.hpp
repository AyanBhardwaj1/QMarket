#pragma once
// Workspace backups: the whole workspace folder as one POSIX ustar archive,
// readable by any tar, with a manifest giving every file's size and SHA-256.
//
// Layout. qmarket-backup/manifest.json comes first, then every workspace file
// as qmarket-backup/<path>, in path order. A file is included when it is a
// regular file (links are not followed), no component of its path starts
// with '.' (temporaries, a staged restore and kept workspaces all do), its
// name has no ".tmp." and it ends in ".json". Each file is read whole; the
// services write by atomic rename, so a backup taken while the Desk runs
// holds a complete version of every file.
//
// Reading checks everything before anything is written:
//   * the tar structure: header checksums, octal fields, sizes against the
//     archive length, regular files and directories only (no links,
//     devices, sparse files or GNU long-name entries), no duplicates, at
//     most 20,000 files. Pax extended headers are read for a path and
//     otherwise ignored, and macOS ._ metadata files are skipped, so an
//     archive repacked by GNU or macOS tar still reads;
//   * every path: under qmarket-backup/, relative, components of
//     [A-Za-z0-9._-] not starting with '.', at most 8 deep;
//   * the manifest: its format, and that it lists exactly the files present
//     with the right sizes and SHA-256 digests;
//   * every file parses as JSON.
//
// Restoring is two-phase, so a running Desk never has its files replaced
// under it, and an interruption at any point leaves a state that the next
// start completes:
//   1. stage_restore() writes the checked files to <dir>/.restore-pending/
//      and, last, the marker .ready;
//   2. apply_pending_restore() runs at startup, before any service opens the
//      workspace. It names a kept folder, <dir>/.before-restore-<UTC stamp>/,
//      in the marker .phase1, moves the current top-level entries into it,
//      writes .phase2, moves the staged entries into place and removes the
//      staging folder. Rerun after an interruption, it resumes from the
//      phase reached, with the same kept folder. A staging folder without
//      .ready is an interrupted upload and is discarded. The three most
//      recent kept workspaces are retained.

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qm/net/http.hpp"
#include "qm/net/json.hpp"

namespace qm::app {

inline constexpr const char* kBackupFormat = "qmarket-backup";
inline constexpr int kBackupVersion = 1;
inline constexpr std::size_t kMaxBackupFiles = 20000;

struct Backup {
  struct File {
    std::string path;  // relative to the workspace, '/'-separated
    std::string content;
  };
  std::string created_at;    // ISO-8601 UTC
  std::string desk_version;  // of the Desk that wrote it
  std::vector<File> files;   // in path order
  std::size_t bytes() const noexcept;
  /// {"created_at", "desk_version", "files", "bytes"}.
  net::Json summary_json() const;
};

/// The workspace at `dir` as a backup archive.
std::string write_backup(const std::filesystem::path& dir, std::chrono::system_clock::time_point now);

/// Checks an archive as described above. Throws net::ApiError (422) naming
/// the first problem found.
Backup read_backup(std::string_view archive);

/// Phase 1: writes a checked backup to <dir>/.restore-pending/, replacing any
/// restore already staged.
void stage_restore(const std::filesystem::path& dir, const Backup& b);
/// The summary of the staged restore, if one is ready.
std::optional<net::Json> pending_restore(const std::filesystem::path& dir);
/// Discards a staged restore; false if there was none.
bool cancel_pending_restore(const std::filesystem::path& dir);

struct RestoreResult {
  net::Json backup;      // the restored backup's summary
  std::string previous;  // the folder, inside dir, holding the replaced workspace
  net::Json to_json() const;
};
/// Phase 2, at startup: completes a staged restore, if any.
std::optional<RestoreResult> apply_pending_restore(const std::filesystem::path& dir);

/// GET /api/backup, POST /api/backup/restore, GET and DELETE
/// /api/backup/pending. `restored` is what this process restored at
/// startup, reported by GET /api/backup/pending.
void register_backup_routes(net::Router& router, std::filesystem::path dir, std::optional<RestoreResult> restored);

}  // namespace qm::app
