#include "qm/app/arena_leaderboard.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <system_error>
#include <thread>

namespace qm::app {

using net::Json;

Json LeaderboardEntry::to_json() const {
  return Json::object({{"player", player},
                       {"scenario", scenario},
                       {"pnl", pnl},
                       {"fills", fills},
                       {"markout_5s", markout_5s},
                       {"ended_at", ended_at},
                       {"seed", static_cast<double>(seed)},
                       {"session", session.empty() ? Json() : Json(session)}});
}

std::string sanitize_player_name(std::string_view raw) {
  constexpr std::size_t kMax = 24;
  std::string out;
  for (const char ch : raw) {
    const auto c = static_cast<unsigned char>(ch);
    const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                      c == '-' || c == '.';
    if (keep) {
      out.push_back(ch);
    } else if ((c == ' ' || c == '\t') && !out.empty() && out.back() != ' ') {
      out.push_back(' ');
    }
    if (out.size() >= kMax) break;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out.empty() ? std::string("anon") : out;
}

std::string iso8601_utc(std::chrono::system_clock::time_point tp) {
  using namespace std::chrono;
  const auto secs = floor<seconds>(tp);
  const auto day = floor<days>(secs);
  const year_month_day ymd{day};
  const hh_mm_ss<seconds> hms{secs - day};
  char buf[32];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02dZ", static_cast<int>(ymd.year()),
                static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()),
                static_cast<int>(hms.hours().count()), static_cast<int>(hms.minutes().count()),
                static_cast<int>(hms.seconds().count()));
  return buf;
}

namespace {

bool parse_entry(const Json& j, LeaderboardEntry& e) {
  try {
    if (!j.is_object()) return false;
    e.player = sanitize_player_name(j.string_or("player", "anon"));
    e.scenario = j.string("scenario");
    e.pnl = j.number("pnl");
    const double fills = j.number_or("fills", 0.0);
    e.fills = fills > 0 && std::isfinite(fills) ? static_cast<std::size_t>(fills) : 0;
    e.markout_5s = j.number_or("markout_5s", 0.0);
    e.ended_at = j.string_or("ended_at", "");
    const std::int64_t seed = j.int_or("seed", 0);
    e.seed = seed > 0 ? static_cast<std::uint64_t>(seed) : 0;
    e.session = j.string_or("session", "");
    return std::isfinite(e.pnl) && e.scenario.size() <= 16 && e.ended_at.size() <= 32 && e.session.size() <= 64;
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace

ArenaLeaderboard::ArenaLeaderboard(std::filesystem::path file) : file_(std::move(file)) {
  std::ifstream in(file_, std::ios::binary);
  if (!in) return;
  std::ostringstream ss;
  ss << in.rdbuf();
  try {
    const Json doc = Json::parse(ss.str());
    const Json& list = doc["entries"];
    if (!list.is_array()) return;
    for (const Json& j : list.as_array()) {
      LeaderboardEntry e;
      if (parse_entry(j, e)) entries_.push_back(std::move(e));
    }
  } catch (const std::exception&) {
    entries_.clear();  // unreadable: start over; the next save replaces it
  }
  std::stable_sort(entries_.begin(), entries_.end(),
                   [](const LeaderboardEntry& a, const LeaderboardEntry& b) { return a.pnl > b.pnl; });
  if (entries_.size() > kMaxEntries) entries_.resize(kMaxEntries);
}

bool ArenaLeaderboard::add(LeaderboardEntry e) {
  std::lock_guard<std::mutex> lk(mu_);
  e.player = sanitize_player_name(e.player);
  const auto pos = std::upper_bound(entries_.begin(), entries_.end(), e.pnl,
                                    [](double p, const LeaderboardEntry& x) { return p > x.pnl; });
  if (static_cast<std::size_t>(pos - entries_.begin()) >= kMaxEntries) return true;  // not good enough
  entries_.insert(pos, std::move(e));
  if (entries_.size() > kMaxEntries) entries_.resize(kMaxEntries);
  return save_locked();
}

std::vector<LeaderboardEntry> ArenaLeaderboard::entries() const {
  std::lock_guard<std::mutex> lk(mu_);
  return entries_;
}

Json ArenaLeaderboard::to_json() const {
  std::lock_guard<std::mutex> lk(mu_);
  Json list = Json::array();
  for (const auto& e : entries_) list.push_back(e.to_json());
  return Json::object({{"entries", std::move(list)}});
}

bool ArenaLeaderboard::save_locked() const {
  static std::atomic<std::uint64_t> counter{0};
  static const std::uint64_t salt = (static_cast<std::uint64_t>(std::random_device{}()) << 32) ^
                                    static_cast<std::uint64_t>(std::random_device{}());
  std::error_code ec;
  const auto dir = file_.parent_path();
  if (!dir.empty()) std::filesystem::create_directories(dir, ec);
  Json list = Json::array();
  for (const auto& e : entries_) list.push_back(e.to_json());
  const std::string text = Json::object({{"entries", std::move(list)}}).dump(2) + "\n";
  // Unique per process, thread and call, so concurrent writers never share a
  // temporary file.
  const auto tag = salt ^ std::hash<std::thread::id>{}(std::this_thread::get_id()) ^
                   (counter.fetch_add(1, std::memory_order_relaxed) * 0x9E3779B97F4A7C15ULL);
  auto tmp = file_;
  tmp += ".tmp." + std::to_string(tag);
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) {
      out.close();
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
  std::filesystem::rename(tmp, file_, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
}

}  // namespace qm::app
