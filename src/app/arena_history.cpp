#include "qm/app/arena_history.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "qm/app/api.hpp"
#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

using net::Json;

namespace {

std::optional<EndReason> parse_end_reason(std::string_view s) noexcept {
  for (EndReason r : {EndReason::Completed, EndReason::Player, EndReason::Deleted, EndReason::Abandoned,
                      EndReason::Shutdown})
    if (s == end_reason_name(r)) return r;
  return std::nullopt;
}

std::optional<std::uint64_t> parse_digest(std::string_view s) noexcept {
  if (s.size() != 16) return std::nullopt;
  std::uint64_t v = 0;
  for (char c : s) {
    int d;
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
    else return std::nullopt;
    v = (v << 4) | static_cast<std::uint64_t>(d);
  }
  return v;
}

// Ids come from the session table ([a-z0-9]); anything else never names a file.
bool safe_id(std::string_view id) noexcept {
  if (id.empty() || id.size() > 64) return false;
  for (char c : id)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
      return false;
  return true;
}

Json config_of(const ArenaConfig& c) {
  Json j = Json::object({{"scenario", scenario_name(c.scenario)},
                         {"seed", static_cast<double>(c.seed)},
                         {"duration_s", c.duration_s},
                         {"speed", c.speed},
                         {"bot", c.bot},
                         {"player", c.player}});
  if (!c.forked_from.empty()) {
    j["forked_from"] = c.forked_from;
    j["forked_at"] = c.forked_at;
  }
  return j;
}

// A message is replayed unless it is a control that moves no simulated time.
bool replayed(std::string_view text) {
  if (text.find("\"control\"") == std::string_view::npos) return true;
  try {
    const Json m = Json::parse(text);
    if (const Json* ty = m.find("type"); ty && ty->is_string() && ty->as_string() == "control")
      if (const Json* a = m.find("action"); a && a->is_string())
        return !(a->as_string() == "pause" || a->as_string() == "resume" || a->as_string() == "speed");
  } catch (const std::exception&) {
  }
  return true;
}

}  // namespace

std::string digest_hex(std::uint64_t d) {
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(d));
  return buf;
}

// ------------------------------------------------------------------ record
Json ArenaRecord::summary_json() const {
  Json j = Json::object();
  j["id"] = id;
  j["ended_at"] = ended_at;
  j["player"] = config.player;
  j["scenario"] = scenario_name(config.scenario);
  j["seed"] = static_cast<double>(config.seed);
  j["duration_s"] = config.duration_s;
  j["bot"] = config.bot;
  j["forked_from"] = config.forked_from.empty() ? Json() : Json(config.forked_from);
  j["forked_at"] = config.forked_from.empty() ? Json() : Json(config.forked_at);
  j["end_t"] = end_t;
  j["reason"] = end_reason_name(reason);
  j["ranked"] = ranked();
  j["pnl"] = pnl;
  j["fills"] = fills;
  j["markout_5s"] = markout_5s;
  j["bot_pnl"] = bot_pnl ? Json(*bot_pnl) : Json();
  j["actions"] = journal.size();
  j["replayable"] = journal_complete;
  j["desk_version"] = desk_version;
  return j;
}

Json ArenaRecord::to_json() const {
  Json j = Json::object();
  j["format"] = kFormat;
  j["id"] = id;
  j["seq"] = static_cast<double>(seq);
  j["desk_version"] = desk_version;
  j["ended_at"] = ended_at;
  j["config"] = config_of(config);
  j["end"] = Json::object({{"t", end_t}, {"reason", end_reason_name(reason)}});
  j["result"] = Json::object({{"pnl", pnl},
                              {"fills", fills},
                              {"markout_5s", markout_5s},
                              {"bot_pnl", bot_pnl ? Json(*bot_pnl) : Json()}});
  j["digest"] = digest_hex(digest);
  Json js = Json::array();
  js.as_array().reserve(journal.size());
  for (const auto& e : journal) js.push_back(Json(Json::Array{Json(e.t), Json(e.text)}));
  j["journal"] = std::move(js);
  j["journal_complete"] = journal_complete;
  return j;
}

ArenaRecord ArenaRecord::from_json(const Json& j) {
  if (!j.is_object()) throw std::invalid_argument("not an object");
  if (j.number_or("format", 0) != kFormat) throw std::invalid_argument("unknown record format");
  ArenaRecord r;
  r.id = j["id"].as_string();
  if (!safe_id(r.id)) throw std::invalid_argument("bad id");
  const double seq = j.number_or("seq", 0.0);
  r.seq = seq >= 0 && seq < 9007199254740992.0 ? static_cast<std::uint64_t>(seq) : 0;
  r.desk_version = j.string_or("desk_version", "");
  r.ended_at = j.string_or("ended_at", "");
  const Json& c = j["config"];
  const auto sc = parse_scenario(c["scenario"].as_string());
  if (!sc) throw std::invalid_argument("bad scenario");
  r.config.scenario = *sc;
  const double seed = c["seed"].as_number();
  if (!(seed >= 0 && seed <= 9007199254740992.0) || seed != std::floor(seed)) throw std::invalid_argument("bad seed");
  r.config.seed = static_cast<std::uint64_t>(seed);
  r.config.duration_s = c["duration_s"].as_number();
  if (!(r.config.duration_s >= 1 && r.config.duration_s <= 86400)) throw std::invalid_argument("bad duration");
  r.config.speed = c.number_or("speed", 1.0);
  r.config.bot = c["bot"].as_bool();
  r.config.player = c.string_or("player", "anon");
  if (const Json* f = c.find("forked_from"); f && f->is_string()) {
    r.config.forked_from = f->as_string();
    if (!safe_id(r.config.forked_from)) throw std::invalid_argument("bad fork origin");
    r.config.forked_at = c["forked_at"].as_number();
    if (!(r.config.forked_at >= 0 && r.config.forked_at <= r.config.duration_s))
      throw std::invalid_argument("bad fork time");
  }
  const Json& end = j["end"];
  r.end_t = end["t"].as_number();
  if (!(r.end_t >= 0 && r.end_t <= r.config.duration_s)) throw std::invalid_argument("bad end time");
  const auto reason = parse_end_reason(end["reason"].as_string());
  if (!reason) throw std::invalid_argument("bad end reason");
  r.reason = *reason;
  const Json& res = j["result"];
  r.pnl = res["pnl"].as_number();
  r.fills = static_cast<std::size_t>(res["fills"].as_number());
  r.markout_5s = res.number_or("markout_5s", 0.0);
  if (const Json* b = res.find("bot_pnl"); b && b->is_number()) r.bot_pnl = b->as_number();
  const auto dg = parse_digest(j["digest"].as_string());
  if (!dg) throw std::invalid_argument("bad digest");
  r.digest = *dg;
  const Json& js = j["journal"];
  if (!js.is_array()) throw std::invalid_argument("bad journal");
  double prev = 0.0;
  for (const Json& e : js.as_array()) {
    if (!e.is_array() || e.as_array().size() != 2) throw std::invalid_argument("bad journal entry");
    const double t = e.as_array()[0].as_number();
    if (!(t >= prev && t <= r.end_t)) throw std::invalid_argument("journal times out of order");
    prev = t;
    r.journal.push_back({t, e.as_array()[1].as_string()});
  }
  r.journal_complete = j.bool_or("journal_complete", true);
  return r;
}

ArenaRecord make_arena_record(std::string id, const ArenaEngine& e, std::string ended_at) {
  ArenaRecord r;
  r.id = std::move(id);
  r.desk_version = kDeskVersion;
  r.ended_at = std::move(ended_at);
  const ArenaConfig& c = e.config();
  r.config.scenario = c.scenario;
  r.config.seed = c.seed;
  r.config.duration_s = c.duration_s;
  r.config.speed = c.speed;
  r.config.bot = c.bot;
  r.config.player = c.player;
  r.config.forked_from = c.forked_from;
  r.config.forked_at = c.forked_at;
  const ArenaResult res = e.result();
  r.end_t = res.t;
  r.reason = res.reason;
  r.pnl = res.pnl;
  r.fills = res.fills;
  r.markout_5s = res.markout_5s;
  if (c.bot) {
    const Json& rep = e.report();
    if (const Json* b = rep.find("bot"); b && b->is_object()) r.bot_pnl = b->number_or("pnl", 0.0);
  }
  r.digest = e.digest();
  r.journal = e.journal();
  r.journal_complete = e.journal_complete();
  return r;
}

// ------------------------------------------------------------------ replay
namespace {
void require_complete(const ArenaRecord& rec) {
  if (!rec.journal_complete)
    throw net::ApiError::conflict("this session sent more than " + std::to_string(ArenaEngine::kMaxJournal) +
                                  " messages and was not recorded in full, so it cannot be replayed");
}
}  // namespace

ArenaConfig fork_config(const ArenaRecord& rec, double t) {
  require_complete(rec);
  if (!(t >= 0 && t < rec.end_t))
    throw net::ApiError::unprocessable("field 'from.t' must be at least 0 and before the session ended (" +
                                       net::Json(rec.end_t).dump() + " s)");
  if (!(t <= rec.config.duration_s - 1.0))
    throw net::ApiError::unprocessable("field 'from.t' must leave at least one second to play");
  ArenaConfig c = rec.config;
  c.forked_from = rec.id;
  c.forked_at = t;
  return c;
}

std::size_t fork_arena_record(const ArenaRecord& rec, ArenaEngine& e) {
  const double t = e.config().forked_at;
  ArenaEngine::Outbox out;
  e.start();
  std::size_t applied = 0;
  for (const auto& entry : rec.journal) {
    if (entry.t > t) break;
    e.advance_to(entry.t, out);
    if (e.state() == ArenaState::Ended) break;
    out.clear();
    if (!replayed(entry.text)) continue;
    e.handle(entry.text, out);
    ++applied;
    out.clear();
  }
  e.advance_to(t, out);
  e.pause();
  return applied;
}

Json replay_arena_record(const ArenaRecord& rec) {
  require_complete(rec);
  const auto t0 = std::chrono::steady_clock::now();
  ArenaEngine e(rec.config);
  e.record_depth(true);
  e.start();
  ArenaEngine::Outbox out;
  std::size_t applied = 0;
  for (const auto& entry : rec.journal) {
    e.advance_to(entry.t, out);
    if (e.state() == ArenaState::Ended) break;
    if (!replayed(entry.text)) continue;
    e.handle(entry.text, out);
    ++applied;
    out.clear();
  }
  if (e.state() != ArenaState::Ended) e.advance_to(rec.end_t, out);
  if (e.state() != ArenaState::Ended) e.end(rec.reason, out);
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

  const std::uint64_t d = e.digest();
  Json depth_t = Json::array(), bids = Json::array(), asks = Json::array(), own = Json::array();
  for (const auto& s : e.depth_samples()) {
    depth_t.push_back(s.t);
    Json b = Json::array(), a = Json::array(), o = Json::array();
    for (const auto& l : s.bids) b.push_back(Json(Json::Array{Json(l.price), Json(l.qty)}));
    for (const auto& l : s.asks) a.push_back(Json(Json::Array{Json(l.price), Json(l.qty)}));
    for (const auto& x : s.own)
      o.push_back(Json(Json::Array{Json(x.side == Side::Buy ? "buy" : "sell"), Json(x.price), Json(x.qty)}));
    bids.push_back(std::move(b));
    asks.push_back(std::move(a));
    own.push_back(std::move(o));
  }
  Json j = Json::object();
  j["id"] = rec.id;
  j["verified"] = d == rec.digest;
  j["digest"] = digest_hex(d);
  j["recorded_digest"] = digest_hex(rec.digest);
  j["recorded_with"] = rec.desk_version;
  j["replayed_with"] = kDeskVersion;
  j["config"] = e.config_json();
  j["config"]["bot"] = rec.config.bot;
  j["config"]["player"] = rec.config.player;
  j["ended_at"] = rec.ended_at;
  j["end"] = Json::object({{"t", rec.end_t}, {"reason", end_reason_name(rec.reason)}});
  j["actions"] = Json::object({{"recorded", rec.journal.size()}, {"applied", applied}});
  j["compute_ms"] = std::round(ms * 10.0) / 10.0;
  j["report"] = e.report();
  j["depth"] = Json::object(
      {{"t", std::move(depth_t)}, {"bids", std::move(bids)}, {"asks", std::move(asks)}, {"own", std::move(own)}});
  return j;
}

// ------------------------------------------------------------------- store
ArenaHistory::ArenaHistory(std::filesystem::path dir, std::size_t max_records)
    : dir_(std::move(dir)), max_records_(std::max<std::size_t>(1, max_records)) {
  std::error_code ec;
  std::filesystem::create_directories(dir_, ec);
  struct Found {
    std::string id, ended_at;
    std::uint64_t seq;
    Json summary;
  };
  std::vector<Found> found;
  for (const auto& de : std::filesystem::directory_iterator(dir_, ec)) {
    if (!de.is_regular_file() || de.path().extension() != ".json") continue;
    try {
      std::ifstream in(de.path(), std::ios::binary);
      std::stringstream ss;
      ss << in.rdbuf();
      const ArenaRecord r = ArenaRecord::from_json(Json::parse(ss.str()));
      if (de.path().stem().string() != r.id) continue;
      found.push_back({r.id, r.ended_at, r.seq, r.summary_json()});
    } catch (const std::exception&) {
      // unreadable or malformed: skipped
    }
  }
  // Recording order; files without a number sort first, by time.
  std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
    if (a.seq != b.seq) return a.seq < b.seq;
    return a.ended_at != b.ended_at ? a.ended_at < b.ended_at : a.id < b.id;
  });
  for (auto& f : found) {
    next_seq_ = std::max(next_seq_, f.seq + 1);
    index_.emplace(f.id, Entry{f.seq, std::move(f.summary)});
  }
  for (auto& f : found)  // renumber unnumbered files after the numbered ones, in sorted order
    if (f.seq == 0) index_.find(f.id)->second.seq = next_seq_++;
}

std::filesystem::path ArenaHistory::file_of(std::string_view id) const { return dir_ / (std::string(id) + ".json"); }

bool ArenaHistory::add(ArenaRecord rec) {
  if (!safe_id(rec.id)) return false;
  std::lock_guard<std::mutex> lk(mu_);
  rec.seq = next_seq_;
  try {
    svc::write_file_atomic(file_of(rec.id), rec.to_json().dump());
  } catch (const std::exception&) {
    return false;
  }
  ++next_seq_;
  index_.insert_or_assign(rec.id, Entry{rec.seq, rec.summary_json()});
  while (index_.size() > max_records_) {
    auto oldest = index_.begin();
    for (auto it = index_.begin(); it != index_.end(); ++it)
      if (it->second.seq < oldest->second.seq) oldest = it;
    std::error_code ec;
    std::filesystem::remove(file_of(oldest->first), ec);
    index_.erase(oldest);
  }
  return true;
}

std::vector<Json> ArenaHistory::list() const {
  std::lock_guard<std::mutex> lk(mu_);
  std::vector<const std::pair<const std::string, Entry>*> v;
  for (const auto& kv : index_) v.push_back(&kv);
  std::sort(v.begin(), v.end(), [](const auto* a, const auto* b) { return a->second.seq > b->second.seq; });
  std::vector<Json> out;
  out.reserve(v.size());
  for (const auto* kv : v) out.push_back(kv->second.summary);
  return out;
}

std::optional<ArenaRecord> ArenaHistory::load(std::string_view id) const {
  if (!safe_id(id)) return std::nullopt;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (index_.find(id) == index_.end()) return std::nullopt;
  }
  try {
    std::ifstream in(file_of(id), std::ios::binary);
    if (!in) return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    return ArenaRecord::from_json(Json::parse(ss.str()));
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool ArenaHistory::remove(std::string_view id) {
  std::lock_guard<std::mutex> lk(mu_);
  const auto it = index_.find(id);
  if (it == index_.end()) return false;
  std::error_code ec;
  std::filesystem::remove(file_of(id), ec);
  index_.erase(it);
  return true;
}

bool ArenaHistory::contains(std::string_view id) const {
  std::lock_guard<std::mutex> lk(mu_);
  return index_.find(id) != index_.end();
}

std::size_t ArenaHistory::size() const {
  std::lock_guard<std::mutex> lk(mu_);
  return index_.size();
}

}  // namespace qm::app
