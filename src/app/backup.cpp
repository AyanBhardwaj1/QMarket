#include "qm/app/backup.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#include "qm/app/api.hpp"
#include "qm/app/arena_leaderboard.hpp"
#include "qm/app/service_util.hpp"
#include "qm/core/sha256.hpp"
#include "qm/net/base64.hpp"

namespace qm::app {

namespace fs = std::filesystem;
using net::ApiError;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;

namespace {

constexpr std::string_view kRoot = "qmarket-backup/";
constexpr std::string_view kManifest = "manifest.json";
constexpr const char* kPending = ".restore-pending";
constexpr const char* kReady = ".ready";
constexpr const char* kPhase1 = ".phase1";
constexpr const char* kPhase2 = ".phase2";
constexpr const char* kSummary = ".backup.json";
constexpr const char* kKeptPrefix = ".before-restore-";
constexpr std::size_t kKeepPrevious = 3;
constexpr std::size_t kMaxDepth = 8;
constexpr std::size_t kBlock = 512;

[[noreturn]] void bad(const std::string& why) { throw ApiError::unprocessable("not a usable QMarket Desk backup: " + why); }

bool name_char(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

// A workspace-relative path that is safe to create and that a backup may hold.
bool safe_path(std::string_view p) noexcept {
  if (p.empty() || p.size() > 240 || p.front() == '/' || p.back() == '/') return false;
  std::size_t depth = 0, start = 0;
  while (start <= p.size()) {
    const std::size_t slash = p.find('/', start);
    const std::string_view part = p.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
    if (part.empty() || part.size() > 100 || part.front() == '.') return false;
    for (char c : part)
      if (!name_char(c)) return false;
    if (++depth > kMaxDepth) return false;
    if (slash == std::string_view::npos) break;
    start = slash + 1;
  }
  return true;
}

bool backed_up(std::string_view rel) noexcept {
  return safe_path(rel) && rel.size() > 5 && rel.substr(rel.size() - 5) == ".json" &&
         rel.find(".tmp.") == std::string_view::npos;
}

std::string read_file(const fs::path& p, bool& ok) {
  std::ifstream in(p, std::ios::binary);
  ok = static_cast<bool>(in);
  if (!ok) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  ok = !in.bad();
  return ss.str();
}

// ------------------------------------------------------------------ ustar
void put_octal(char* field, std::size_t width, std::uint64_t v) {
  // width - 1 digits and a NUL.
  for (std::size_t i = width - 1; i-- > 0;) {
    field[i] = static_cast<char>('0' + (v & 7));
    v >>= 3;
  }
  field[width - 1] = '\0';
}

void put_header(std::string& out, const std::string& name, std::uint64_t size, std::uint64_t mtime, char type) {
  char h[kBlock];
  std::memset(h, 0, sizeof h);
  // name[100] at 0, prefix[155] at 345: split at a '/' when the name is long.
  std::string nm = name, prefix;
  if (nm.size() > 100) {
    std::size_t cut = std::string::npos;
    for (std::size_t s = nm.find('/'); s != std::string::npos && cut == std::string::npos; s = nm.find('/', s + 1))
      if (s <= 155 && nm.size() - s - 1 <= 100) cut = s;
    if (cut == std::string::npos) throw std::runtime_error("path too long for a tar header: " + name);
    prefix = nm.substr(0, cut);
    nm = nm.substr(cut + 1);
  }
  std::memcpy(h, nm.data(), nm.size());
  put_octal(h + 100, 8, type == '5' ? 0755 : 0644);
  put_octal(h + 108, 8, 0);
  put_octal(h + 116, 8, 0);
  put_octal(h + 124, 12, size);
  put_octal(h + 136, 12, mtime);
  std::memset(h + 148, ' ', 8);
  h[156] = type;
  std::memcpy(h + 257, "ustar", 6);  // with its NUL
  std::memcpy(h + 263, "00", 2);
  std::memcpy(h + 265, "qmarket", 7);
  std::memcpy(h + 297, "qmarket", 7);
  std::memcpy(h + 345, prefix.data(), prefix.size());
  unsigned sum = 0;
  for (unsigned char c : h) sum += c;
  // Six octal digits, a NUL and a space.
  for (int i = 5; i >= 0; --i) {
    h[148 + i] = static_cast<char>('0' + (sum & 7));
    sum >>= 3;
  }
  h[154] = '\0';
  h[155] = ' ';
  out.append(h, sizeof h);
}

void put_file(std::string& out, const std::string& name, std::string_view content, std::uint64_t mtime) {
  put_header(out, name, content.size(), mtime, '0');
  out.append(content);
  out.append((kBlock - content.size() % kBlock) % kBlock, '\0');
}

std::optional<std::uint64_t> get_octal(const char* f, std::size_t width) {
  std::size_t i = 0;
  while (i < width && f[i] == ' ') ++i;
  std::uint64_t v = 0;
  bool any = false;
  for (; i < width && f[i] >= '0' && f[i] <= '7'; ++i) {
    if (v > (std::uint64_t{1} << 60)) return std::nullopt;
    v = v * 8 + static_cast<std::uint64_t>(f[i] - '0');
    any = true;
  }
  for (; i < width; ++i)
    if (f[i] != '\0' && f[i] != ' ') return std::nullopt;  // base-256 and junk
  if (!any) return std::nullopt;
  return v;
}

std::string field(const char* f, std::size_t width) { return std::string(f, strnlen(f, width)); }

// The records of a pax extended header: "<length> <key>=<value>\n", the
// length counting the whole record.
std::vector<std::pair<std::string, std::string>> pax_records(std::string_view s) {
  std::vector<std::pair<std::string, std::string>> out;
  while (!s.empty()) {
    if (s.find_first_not_of('\0') == std::string_view::npos) break;  // padding
    std::size_t len = 0, i = 0;
    while (i < s.size() && i < 12 && s[i] >= '0' && s[i] <= '9') len = len * 10 + static_cast<std::size_t>(s[i++] - '0');
    if (i == 0 || i >= s.size() || s[i] != ' ' || len <= i + 1 || len > s.size() || s[len - 1] != '\n')
      bad("a pax header is malformed");
    const std::string_view rec = s.substr(i + 1, len - i - 2);
    const std::size_t eq = rec.find('=');
    if (eq == std::string_view::npos || eq == 0) bad("a pax header is malformed");
    out.emplace_back(std::string(rec.substr(0, eq)), std::string(rec.substr(eq + 1)));
    s.remove_prefix(len);
  }
  return out;
}

// AppleDouble files (._name) and .DS_Store, inside the backup folder.
bool apple_metadata(std::string_view name) noexcept {
  if (name.rfind(kRoot, 0) != 0) return false;
  const std::size_t slash = name.rfind('/');
  const std::string_view base = name.substr(slash + 1);
  return base.rfind("._", 0) == 0 || base == ".DS_Store";
}

std::string stamp_utc(std::chrono::system_clock::time_point tp) {
  const std::time_t t = std::chrono::system_clock::to_time_t(tp);
  std::tm tm{};
  gmtime_r(&t, &tm);
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y%m%dT%H%M%SZ", &tm);
  return buf;
}

// A name for a kept workspace that sorts after every kept name already
// there, so that pruning by name removes the oldest. Several restores in one
// second get suffixes -001, -002, ... after the highest one in use, never a
// freed lower one.
std::string kept_name(const fs::path& dir, std::chrono::system_clock::time_point now) {
  const std::string base = std::string(kKeptPrefix) + stamp_utc(now);
  int next = -1;  // -1: the bare name is free
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    const std::string n = e.path().filename().string();
    if (n.compare(0, base.size(), base) != 0) continue;
    if (n.size() == base.size()) next = std::max(next, 1);
    else if (n.size() == base.size() + 4 && n[base.size()] == '-')
      next = std::max(next, std::atoi(n.c_str() + base.size() + 1) + 1);
  }
  if (next < 0) return base;
  char suffix[16];
  std::snprintf(suffix, sizeof suffix, "-%03d", next);
  return base + suffix;
}

// Moves src to dst; if dst exists, to dst.1, dst.2, ... Never deletes.
void move_aside(const fs::path& src, const fs::path& dst) {
  fs::path target = dst;
  for (int k = 1; fs::exists(fs::symlink_status(target)); ++k) target = dst.string() + "." + std::to_string(k);
  fs::rename(src, target);
}

std::vector<std::string> top_level(const fs::path& dir) {
  std::vector<std::string> names;
  for (const auto& e : fs::directory_iterator(dir)) {
    const std::string n = e.path().filename().string();
    if (!n.empty() && n.front() != '.') names.push_back(n);
  }
  std::sort(names.begin(), names.end());
  return names;
}

}  // namespace

// ------------------------------------------------------------------ Backup
std::size_t Backup::bytes() const noexcept {
  std::size_t n = 0;
  for (const auto& f : files) n += f.content.size();
  return n;
}

Json Backup::summary_json() const {
  return Json::object({{"created_at", created_at}, {"desk_version", desk_version}, {"files", files.size()}, {"bytes", bytes()}});
}

Json RestoreResult::to_json() const { return Json::object({{"backup", backup}, {"previous", previous}}); }

std::string write_backup(const fs::path& dir, std::chrono::system_clock::time_point now) {
  Backup b;
  b.created_at = iso8601_utc(now);
  b.desk_version = kDeskVersion;
  std::error_code ec;
  if (fs::is_directory(dir, ec)) {
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      const fs::directory_entry& e = *it;
      const std::string name = e.path().filename().string();
      if (e.is_symlink(ec)) {
        if (e.is_directory(ec)) it.disable_recursion_pending();
        continue;
      }
      if (e.is_directory(ec)) {
        if (!name.empty() && name.front() == '.') it.disable_recursion_pending();
        continue;
      }
      if (!e.is_regular_file(ec)) continue;
      const std::string rel = e.path().lexically_relative(dir).generic_string();
      if (!backed_up(rel)) continue;
      bool ok = false;
      std::string content = read_file(e.path(), ok);
      if (!ok) continue;  // removed while listing
      b.files.push_back({rel, std::move(content)});
      if (b.files.size() > kMaxBackupFiles) throw std::runtime_error("the workspace has more than 20,000 files");
    }
  }
  std::sort(b.files.begin(), b.files.end(), [](const Backup::File& x, const Backup::File& y) { return x.path < y.path; });

  Json list = Json::array();
  for (const auto& f : b.files)
    list.push_back(Json::object({{"path", f.path}, {"size", f.content.size()}, {"sha256", sha256_hex(f.content)}}));
  Json manifest = Json::object({{"format", kBackupFormat},
                                {"version", kBackupVersion},
                                {"desk_version", b.desk_version},
                                {"created_at", b.created_at},
                                {"files", std::move(list)}});
  const auto mtime = static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count()));
  std::string out;
  out.reserve(b.bytes() + (b.files.size() + 4) * 2 * kBlock);
  put_header(out, std::string(kRoot.substr(0, kRoot.size() - 1)), 0, mtime, '5');
  put_file(out, std::string(kRoot) + std::string(kManifest), manifest.dump(2) + "\n", mtime);
  std::set<std::string> dirs;
  for (const auto& f : b.files) {
    // Directory entries, so that extracting with tar recreates empty folders' parents in order.
    for (std::size_t s = f.path.find('/'); s != std::string::npos; s = f.path.find('/', s + 1)) {
      const std::string d = f.path.substr(0, s);
      if (dirs.insert(d).second) put_header(out, std::string(kRoot) + d, 0, mtime, '5');
    }
    put_file(out, std::string(kRoot) + f.path, f.content, mtime);
  }
  out.append(2 * kBlock, '\0');
  return out;
}

Backup read_backup(std::string_view a) {
  const auto starts = [&](std::string_view magic) { return a.substr(0, magic.size()) == magic; };
  if (starts("\x1f\x8b")) bad("it is gzip-compressed; decompress it to a .tar first");
  if (starts("BZh")) bad("it is bzip2-compressed; decompress it to a .tar first");
  if (starts(std::string_view("\xfd" "7zXZ\0", 6))) bad("it is xz-compressed; decompress it to a .tar first");
  if (starts("\x28\xb5\x2f\xfd")) bad("it is zstd-compressed; decompress it to a .tar first");
  if (starts("PK\x03\x04") || starts("PK\x05\x06")) bad("it is a zip file, and backups are .tar files");
  if (a.size() < kBlock) bad("the file is too short to be a tar archive");
  // Regular files as named in the archive, without any leading "./".
  std::vector<std::pair<std::string, std::string_view>> raw;
  std::optional<std::string> pax_path;  // from a pax header, for the next entry
  std::size_t off = 0;
  bool ended = false;
  while (off + kBlock <= a.size()) {
    const char* h = a.data() + off;
    if (std::all_of(h, h + kBlock, [](char c) { return c == '\0'; })) {
      ended = true;
      break;
    }
    const auto chk = get_octal(h + 148, 8);
    unsigned sum = 0;
    for (std::size_t i = 0; i < kBlock; ++i) sum += (i >= 148 && i < 156) ? ' ' : static_cast<unsigned char>(h[i]);
    if (!chk || *chk != sum) bad("a tar header checksum does not match (the file is damaged)");
    if (std::memcmp(h + 257, "ustar", 5) != 0) bad("not a POSIX tar archive");
    const auto size = get_octal(h + 124, 12);
    if (!size) bad("a tar header has an unreadable size");
    const char type = h[156];
    std::string name = field(h, 100);
    const std::string prefix = field(h + 345, 155);
    if (!prefix.empty()) name = prefix + "/" + name;
    const std::size_t data = off + kBlock;
    if (*size > a.size() - data) bad("the archive is truncated");
    const std::size_t padded = static_cast<std::size_t>((*size + kBlock - 1) / kBlock * kBlock);
    if (type != 'x' && pax_path) {
      name = std::move(*pax_path);
      pax_path.reset();
    }
    if (type == 'x' || type == 'g') {
      // A pax extended header (macOS tar and tar --format=pax write them).
      // Times, owners and attributes are ignored; a path applies to the next
      // entry and is checked like any other name.
      for (const auto& [key, value] : pax_records(a.substr(data, static_cast<std::size_t>(*size)))) {
        if (key == "path" && type == 'x') pax_path = value;
        else if (key == "path" || key == "size" || key == "linkpath" || key.rfind("GNU.sparse", 0) == 0)
          bad("it uses a pax '" + key + "' record, which this Desk does not read");
      }
    } else if (type == '5') {
      if (*size != 0) bad("a directory entry has contents");
    } else if ((type == '0' || type == '\0') && apple_metadata(name)) {
      // macOS tar adds ._name files for extended attributes; they are not workspace files.
    } else if (type == '0' || type == '\0') {
      while (name.rfind("./", 0) == 0) name.erase(0, 2);
      if (raw.size() > kMaxBackupFiles) bad("it holds more than 20,000 files");
      raw.emplace_back(std::move(name), a.substr(data, static_cast<std::size_t>(*size)));
    } else {
      bad(std::string("it contains an entry of tar type '") + (type >= 32 && type < 127 ? std::string(1, type) : "?") +
          "' (only files and folders are allowed)");
    }
    off = data + std::min(padded, a.size() - data);
  }
  if (!ended) bad("the archive has no end marker (it may be truncated)");
  if (pax_path) bad("a pax header is not followed by an entry");

  // The files sit in a qmarket-backup folder, as the Desk writes them, or at
  // the top level, as when the folder's contents are archived again.
  std::string root;
  for (const auto& [name, content] : raw)
    if (name == std::string(kRoot) + std::string(kManifest)) root = kRoot;
  std::map<std::string, std::string> files;  // path -> content, manifest included
  for (const auto& [name, content] : raw) {
    if (name.rfind(root, 0) != 0) bad("'" + name + "' is outside the qmarket-backup folder");
    const std::string rel = name.substr(root.size());
    if (rel != kManifest && !backed_up(rel)) bad("'" + name + "' is not a workspace file name");
    if (!files.emplace(rel, std::string(content)).second) bad("'" + name + "' appears twice");
  }

  const auto mit = files.find(std::string(kManifest));
  if (mit == files.end()) bad("it has no manifest.json");
  Json m;
  try {
    m = Json::parse(mit->second);
  } catch (const std::exception&) {
    bad("its manifest is not valid JSON");
  }
  if (!m.is_object() || m.string_or("format", "") != kBackupFormat) bad("its manifest is not a QMarket Desk manifest");
  if (m.number_or("version", 0) != kBackupVersion)
    bad("it was written in backup format " + Json(m.number_or("version", 0)).dump() + ", and this Desk reads format 1");
  const Json* listed = m.find("files");
  if (!listed || !listed->is_array()) bad("its manifest has no file list");

  Backup b;
  b.created_at = m.string_or("created_at", "");
  b.desk_version = m.string_or("desk_version", "");
  std::set<std::string> seen;
  for (std::size_t i = 0; i < listed->size(); ++i) {
    const Json& e = listed->at(i);
    if (!e.is_object() || !e.find("path") || !e["path"].is_string()) bad("its manifest has a malformed entry");
    const std::string path = e["path"].as_string();
    const auto it = files.find(path);
    if (path == kManifest || it == files.end()) bad("'" + path + "' is listed in the manifest but missing");
    if (!seen.insert(path).second) bad("'" + path + "' is listed twice");
    if (e.number_or("size", -1) != static_cast<double>(it->second.size())) bad("'" + path + "' has the wrong size");
    if (e.string_or("sha256", "") != sha256_hex(it->second)) bad("'" + path + "' does not match its SHA-256 checksum");
    try {
      (void)Json::parse(it->second);
    } catch (const std::exception&) {
      bad("'" + path + "' is not valid JSON");
    }
    b.files.push_back({path, it->second});
  }
  if (seen.size() + 1 != files.size())
    for (const auto& [path, content] : files)
      if (path != kManifest && !seen.count(path)) bad("'" + path + "' is not listed in the manifest");
  std::sort(b.files.begin(), b.files.end(), [](const Backup::File& x, const Backup::File& y) { return x.path < y.path; });
  return b;
}

// ------------------------------------------------------------------ restore
void stage_restore(const fs::path& dir, const Backup& b) {
  const fs::path pend = dir / kPending;
  fs::remove_all(pend);
  fs::create_directories(pend);
  for (const auto& f : b.files) {
    if (!backed_up(f.path)) throw std::invalid_argument("unsafe path in backup: " + f.path);
    const fs::path p = pend / fs::path(f.path);
    fs::create_directories(p.parent_path());
    svc::write_file_atomic(p, f.content);
  }
  svc::write_file_atomic(pend / kSummary, b.summary_json().dump());
  svc::write_file_atomic(pend / kReady, "ready\n");
}

std::optional<Json> pending_restore(const fs::path& dir) {
  const fs::path pend = dir / kPending;
  std::error_code ec;
  if (!fs::exists(pend / kReady, ec)) return std::nullopt;
  bool ok = false;
  const std::string s = read_file(pend / kSummary, ok);
  try {
    if (ok) return Json::parse(s);
  } catch (const std::exception&) {
  }
  return Json::object();
}

bool cancel_pending_restore(const fs::path& dir) {
  const fs::path pend = dir / kPending;
  std::error_code ec;
  if (!fs::exists(pend, ec)) return false;
  // Only before phase 2 starts; afterwards the restore must finish.
  if (fs::exists(pend / kPhase2, ec)) return false;
  fs::remove_all(pend, ec);
  return !ec;
}

std::optional<RestoreResult> apply_pending_restore(const fs::path& dir) {
  const fs::path pend = dir / kPending;
  std::error_code ec;
  if (!fs::is_directory(pend, ec)) return std::nullopt;
  if (!fs::exists(pend / kReady, ec) && !fs::exists(pend / kPhase2, ec)) {
    fs::remove_all(pend, ec);  // an upload interrupted before it was complete
    return std::nullopt;
  }
  RestoreResult r;
  bool ok = false;
  const std::string summary = read_file(pend / kSummary, ok);
  try {
    r.backup = ok ? Json::parse(summary) : Json::object();
  } catch (const std::exception&) {
    r.backup = Json::object();
  }

  // The kept folder's name is written before anything moves, so a rerun
  // after an interruption in either phase continues with the same folder.
  const auto marker = [&](const char* m) {
    std::string n = std::string(svc::trim(read_file(pend / m, ok)));
    if (!ok || n.rfind(kKeptPrefix, 0) != 0 || n.find('/') != std::string::npos)
      throw std::runtime_error("restore marker " + (pend / m).string() + " is damaged");
    return n;
  };
  if (fs::exists(pend / kPhase2, ec)) {
    r.previous = marker(kPhase2);
  } else {
    if (fs::exists(pend / kPhase1, ec)) {
      r.previous = marker(kPhase1);
    } else {
      r.previous = kept_name(dir, std::chrono::system_clock::now());
      svc::write_file_atomic(pend / kPhase1, r.previous + "\n");
    }
    fs::create_directories(dir / r.previous);
    for (const std::string& n : top_level(dir)) move_aside(dir / n, dir / r.previous / n);
    svc::write_file_atomic(pend / kPhase2, r.previous + "\n");
  }
  for (const std::string& n : top_level(pend)) {
    if (fs::exists(fs::symlink_status(dir / n))) move_aside(dir / n, dir / r.previous / n);
    fs::rename(pend / n, dir / n);
  }
  fs::remove_all(pend);

  // Keep the three most recent replaced workspaces.
  std::vector<std::string> kept;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    const std::string n = e.path().filename().string();
    if (n.rfind(kKeptPrefix, 0) == 0 && e.is_directory(ec)) kept.push_back(n);
  }
  std::sort(kept.begin(), kept.end());
  while (kept.size() > kKeepPrevious) {
    fs::remove_all(dir / kept.front(), ec);
    kept.erase(kept.begin());
  }
  return r;
}

// ------------------------------------------------------------------ routes
void register_backup_routes(net::Router& router, fs::path dir, std::optional<RestoreResult> restored) {
  const auto d = std::make_shared<const fs::path>(std::move(dir));
  const auto done = std::make_shared<const std::optional<RestoreResult>>(std::move(restored));

  router.get("/api/backup", [d](const HttpRequest&) {
    const auto now = std::chrono::system_clock::now();
    HttpResponse r;
    r.status = 200;
    r.body = write_backup(*d, now);
    std::string name = "qmarket-backup-" + stamp_utc(now) + ".tar";
    r.content_type = "application/x-tar";
    r.set_header("Content-Disposition", "attachment; filename=\"" + name + "\"");
    r.set_header("Cache-Control", "no-store");
    return r;
  });

  router.post("/api/backup/restore", [d](const HttpRequest& req) {
    const Json body = req.json();
    const Json* a = body.find("archive");
    if (!a || !a->is_string()) throw net::JsonTypeError("field 'archive': expected the backup file, base64-encoded");
    const auto bytes = net::base64_decode(a->as_string());
    if (!bytes) throw ApiError::bad_request("field 'archive' is not canonical base64");
    const Backup b = read_backup(*bytes);
    stage_restore(*d, b);
    Json out = Json::object();
    out["staged"] = b.summary_json();
    out["restart_required"] = true;
    return HttpResponse::json(out, 202);
  });

  router.get("/api/backup/pending", [d, done](const HttpRequest&) {
    Json out = Json::object();
    const auto p = pending_restore(*d);
    out["pending"] = p ? *p : Json();
    out["restored"] = *done ? (*done)->to_json() : Json();
    return HttpResponse::json(out);
  });

  router.del("/api/backup/pending", [d](const HttpRequest&) {
    if (!cancel_pending_restore(*d)) throw ApiError::not_found("no restore is waiting");
    return HttpResponse::no_content();
  });
}

}  // namespace qm::app
