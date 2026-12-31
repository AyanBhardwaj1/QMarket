// Workspace backups: SHA-256 against the FIPS 180-4 examples, the archive
// format, the strict reader (every corruption and every unsafe entry it must
// refuse), the two-phase restore including resumption after an interruption
// at each step, and the HTTP routes.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/backup.hpp"
#include "qm/core/rng.hpp"
#include "qm/core/sha256.hpp"
#include "qm/net/base64.hpp"
#include "qm/net/http.hpp"
#include "qm/net/json.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;
namespace fs = std::filesystem;
using net::Json;

namespace {

fs::path temp_dir(const char* tag) {
  const auto p = fs::temp_directory_path() /
                 ("qm_backup_" + std::string(tag) + "_" + std::to_string(Rng(std::random_device{}()).next() % 1000000007));
  fs::remove_all(p);
  fs::create_directories(p);
  return p;
}

void put(const fs::path& p, const std::string& s) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << s;
}

std::string get(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Every regular file under dir, relative path -> content.
std::map<std::string, std::string> tree(const fs::path& dir) {
  std::map<std::string, std::string> out;
  for (const auto& e : fs::recursive_directory_iterator(dir))
    if (e.is_regular_file()) out[e.path().lexically_relative(dir).generic_string()] = get(e.path());
  return out;
}

const auto kNow = std::chrono::system_clock::time_point(std::chrono::seconds(1767225600));  // 2026-01-01

// An independent ustar writer, for archives the Desk would never write.
struct Tar {
  std::string out;
  void entry(const std::string& name, const std::string& content, char type = '0', const std::string& prefix = "") {
    char h[512] = {};
    std::memcpy(h, name.data(), std::min<std::size_t>(name.size(), 100));
    std::snprintf(h + 100, 8, "%07o", 0644);
    std::snprintf(h + 108, 8, "%07o", 0);
    std::snprintf(h + 116, 8, "%07o", 0);
    std::snprintf(h + 124, 12, "%011o", static_cast<unsigned>(content.size()));
    std::snprintf(h + 136, 12, "%011o", 0u);
    std::memset(h + 148, ' ', 8);
    h[156] = type;
    std::memcpy(h + 257, "ustar", 6);
    std::memcpy(h + 263, "00", 2);
    std::memcpy(h + 345, prefix.data(), std::min<std::size_t>(prefix.size(), 155));
    unsigned sum = 0;
    for (unsigned char c : h) sum += c;
    std::snprintf(h + 148, 8, "%06o", sum);
    out.append(h, 512);
    out += content;
    out.append((512 - content.size() % 512) % 512, '\0');
  }
  std::string end() const { return out + std::string(1024, '\0'); }
};

std::string manifest(const std::vector<std::pair<std::string, std::string>>& files, int version = 1) {
  Json list = Json::array();
  for (const auto& [p, c] : files)
    list.push_back(Json::object({{"path", p}, {"size", c.size()}, {"sha256", sha256_hex(c)}}));
  return Json::object({{"format", "qmarket-backup"}, {"version", version}, {"desk_version", "0.1.0"},
                       {"created_at", "2026-01-01T00:00:00Z"}, {"files", std::move(list)}})
      .dump();
}

std::string archive(const std::vector<std::pair<std::string, std::string>>& files) {
  Tar t;
  t.entry("qmarket-backup/manifest.json", manifest(files));
  for (const auto& [p, c] : files) t.entry("qmarket-backup/" + p, c);
  return t.end();
}

std::string refusal(const std::string& tar) {
  try {
    (void)read_backup(tar);
  } catch (const net::ApiError& e) {
    return std::to_string(e.status()) + " " + e.what();
  } catch (const std::exception& e) {
    return std::string("other ") + e.what();
  }
  return "accepted";
}

bool refused_for(const std::string& tar, const std::string& why) {
  const std::string r = refusal(tar);
  const bool ok = r.rfind("422 ", 0) == 0 && r.find(why) != std::string::npos;
  if (!ok) std::fprintf(stderr, "    expected a 422 naming '%s', got: %s\n", why.c_str(), r.c_str());
  return ok;
}

void sample_workspace(const fs::path& d) {
  put(d / "workspace.json", R"({"version":1,"portfolios":[{"id":"p1","name":"Mine"}]})");
  put(d / "datasets" / "mine.json", R"({"id":"mine","closes":[1,2,3]})");
  put(d / "arena" / "history" / "s1.json", R"({"id":"s1","journal":[]})");
  put(d / "arena" / "leaderboard.json", "[]");
  put(d / "notes.txt", "not JSON, not backed up");
  put(d / ".server.lock", "{}");
  put(d / "workspace.json.tmp.123", "{}");
  put(d / ".hidden" / "x.json", "{}");
  put(d / ".before-restore-20250101T000000Z" / "workspace.json", "{}");
}

net::HttpResponse call(net::Router& router, const std::string& method, const std::string& path, const std::string& body = "") {
  net::HttpRequest req;
  req.method = method;
  req.path = path;
  req.target = path;
  req.body = body;
  if (!body.empty()) req.headers.emplace_back("content-type", "application/json");
  auto r = router.dispatch(req);
  if (!r) return net::HttpResponse::error(404, "not_found", "no route");
  return *r;
}

std::string header_of(const net::HttpResponse& r, const std::string& name) {
  for (const auto& [k, v] : r.headers)
    if (k == name) return v;
  return {};
}

}  // namespace

// ------------------------------------------------------------------ SHA-256
TEST_CASE("core/sha256: FIPS 180-4 examples and incremental updates") {
  CHECK(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(sha256_hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
        "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  CHECK(sha256_hex(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

  // Every split of a message across two updates, around the 55/56/64-byte
  // padding boundaries, gives the one-shot digest.
  Rng rng(11);
  for (std::size_t n : {0u, 1u, 55u, 56u, 57u, 63u, 64u, 65u, 119u, 120u, 128u, 1000u}) {
    std::string msg(n, '\0');
    for (char& c : msg) c = static_cast<char>(rng.next() & 0xff);
    const std::string want = sha256_hex(msg);
    bool all = true;
    for (std::size_t cut = 0; cut <= n; ++cut) {
      Sha256 h;
      h.update(std::string_view(msg).substr(0, cut));
      h.update(std::string_view(msg).substr(cut));
      all = all && to_hex(h.finish()) == want;
    }
    CHECK(all);
  }
}

// ------------------------------------------------------------------ format
TEST_CASE("app/backup: a backup holds exactly the workspace's JSON files and reads back byte for byte") {
  const auto d = temp_dir("fmt");
  sample_workspace(d);
  fs::create_directory_symlink(d / "datasets", d / "linked");
  fs::create_symlink(d / "workspace.json", d / "link.json");

  const std::string tar = write_backup(d, kNow);
  CHECK(tar.size() % 512 == 0);
  CHECK(std::memcmp(tar.data() + 257, "ustar", 5) == 0);
  // The tail is two zero blocks.
  CHECK(std::all_of(tar.end() - 1024, tar.end(), [](char c) { return c == '\0'; }));

  const Backup b = read_backup(tar);
  CHECK(b.created_at == "2026-01-01T00:00:00Z");
  CHECK(b.desk_version == kDeskVersion);
  std::vector<std::string> paths;
  for (const auto& f : b.files) paths.push_back(f.path);
  CHECK(paths == (std::vector<std::string>{"arena/history/s1.json", "arena/leaderboard.json", "datasets/mine.json",
                                           "workspace.json"}));
  const auto t = tree(d);
  for (const auto& f : b.files) CHECK(f.content == t.at(f.path));
  CHECK(b.bytes() == t.at("arena/history/s1.json").size() + 2 + t.at("datasets/mine.json").size() +
                         t.at("workspace.json").size());
  CHECK(b.summary_json()["files"].as_number() == 4);

  // The same workspace at the same time gives the same bytes.
  CHECK(write_backup(d, kNow) == tar);
  // An empty or missing workspace is a valid, empty backup.
  CHECK(read_backup(write_backup(d / "missing", kNow)).files.empty());
  fs::remove_all(d);
}

TEST_CASE("app/backup: paths longer than a tar name field use the ustar prefix") {
  const auto d = temp_dir("long");
  std::string rel;
  for (int i = 0; i < 6; ++i) rel += std::string(30, static_cast<char>('a' + i)) + "/";
  rel += "leaf.json";  // 195 characters
  put(d / rel, R"({"deep":true})");
  const std::string tar = write_backup(d, kNow);
  const Backup b = read_backup(tar);
  REQUIRE(b.files.size() == 1);
  CHECK(b.files[0].path == rel);
  CHECK(b.files[0].content == R"({"deep":true})");
  fs::remove_all(d);
}

TEST_CASE("app/backup: the reader refuses damaged, foreign and unsafe archives") {
  const std::vector<std::pair<std::string, std::string>> good = {{"workspace.json", R"({"a":1})"},
                                                                 {"datasets/x.json", "[1,2]"}};
  const std::string ok = archive(good);
  CHECK(read_backup(ok).files.size() == 2);

  // Structure.
  CHECK(refused_for("", "too short"));
  CHECK(refused_for(std::string(2048, 'x'), "checksum"));
  {
    std::string t = ok;
    t[10] ^= 1;  // inside the first header's name
    CHECK(refused_for(t, "checksum"));
  }
  CHECK(refused_for(ok.substr(0, 600), "truncated"));
  CHECK(refused_for(ok.substr(0, ok.size() - 1024), "end marker"));
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest(good));
    std::string s = t.end();
    std::memcpy(s.data() + 257, "xxxxx", 5);
    CHECK(refused_for(s, ""));  // the checksum no longer matches, or the magic is wrong
  }

  // Content: a flipped byte in a file is caught by its digest.
  {
    std::string t = ok;
    const std::size_t at = t.find(R"({"a":1})");
    REQUIRE(at != std::string::npos);
    t[at + 5] = '2';
    CHECK(refused_for(t, "SHA-256"));
  }

  // Entries other than files and folders.
  for (char type : {'1', '2', '3', '4', '6', '7', 'S', 'L', 'K', 'V'}) {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("qmarket-backup/evil.json", "", type);
    CHECK(refused_for(t.end(), "only files and folders"));
  }

  // Paths.
  for (const std::string bad :
       {"qmarket-backup/../escape.json", "qmarket-backup/a/../../escape.json", "/etc/passwd", "other/x.json",
        "qmarket-backup/.hidden.json", "qmarket-backup/a/.ssh/x.json", "qmarket-backup/x.json.tmp.1.json",
        "qmarket-backup/notes.txt", "qmarket-backup/sp ace.json", "qmarket-backup/a//b.json",
        "qmarket-backup/a/b/c/d/e/f/g/h/i.json"}) {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({{bad.substr(std::min<std::size_t>(bad.size(), 15)), "{}"}}));
    t.entry(bad, "{}");
    CHECK(refused_for(t.end(), "'" + bad + "'"));
  }
  {
    // A prefix field cannot smuggle a path out either.
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("x.json", "{}", '0', "qmarket-backup/..");
    CHECK(refused_for(t.end(), "not a workspace file name"));
  }

  // Manifest.
  {
    Tar t;
    t.entry("qmarket-backup/workspace.json", "{}");
    CHECK(refused_for(t.end(), "no manifest"));
  }
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", "{not json");
    CHECK(refused_for(t.end(), "not valid JSON"));
  }
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", R"({"format":"zip","version":1,"files":[]})");
    CHECK(refused_for(t.end(), "not a QMarket Desk manifest"));
  }
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}, 2));
    CHECK(refused_for(t.end(), "format 2"));
  }
  {
    Tar t;  // listed but missing
    t.entry("qmarket-backup/manifest.json", manifest(good));
    t.entry("qmarket-backup/workspace.json", good[0].second);
    CHECK(refused_for(t.end(), "missing"));
  }
  {
    Tar t;  // present but not listed
    t.entry("qmarket-backup/manifest.json", manifest({good[0]}));
    for (const auto& [p, c] : good) t.entry("qmarket-backup/" + p, c);
    CHECK(refused_for(t.end(), "not listed"));
  }
  {
    Tar t;  // listed twice
    t.entry("qmarket-backup/manifest.json", manifest({good[0], good[0]}));
    t.entry("qmarket-backup/workspace.json", good[0].second);
    CHECK(refused_for(t.end(), "listed twice"));
  }
  {
    Tar t;  // present twice
    t.entry("qmarket-backup/manifest.json", manifest({good[0]}));
    t.entry("qmarket-backup/workspace.json", good[0].second);
    t.entry("qmarket-backup/workspace.json", good[0].second);
    CHECK(refused_for(t.end(), "appears twice"));
  }
  {
    // Right digest, wrong JSON: the manifest cannot vouch for a file the Desk cannot read.
    CHECK(refused_for(archive({{"workspace.json", "{oops"}}), "not valid JSON"));
  }
  {
    Json m = Json::parse(manifest(good));
    m["files"].at(0)["size"] = 999;
    Tar t;
    t.entry("qmarket-backup/manifest.json", m.dump());
    for (const auto& [p, c] : good) t.entry("qmarket-backup/" + p, c);
    CHECK(refused_for(t.end(), "wrong size"));
  }

  // Pax headers: times and attributes are ignored, a path renames the next
  // entry and is checked, and records the reader cannot honour are refused.
  const auto pax = [](std::initializer_list<std::string> kv) {
    std::string out;
    for (const std::string& r : kv) {
      std::size_t len = r.size() + 3;
      if (std::to_string(len).size() + r.size() + 2 != len) ++len;
      out += std::to_string(len) + " " + r + "\n";
    }
    return out;
  };
  {
    Tar t;
    t.entry("pax_global_header", pax({"comment=made elsewhere"}), 'g');
    t.entry("qmarket-backup/PaxHeaders/manifest.json", pax({"mtime=1767225600.25", "SCHILY.xattr.user.x=1"}), 'x');
    t.entry("qmarket-backup/manifest.json", manifest(good));
    t.entry("qmarket-backup/PaxHeaders/w", pax({"path=qmarket-backup/workspace.json"}), 'x');
    t.entry("qmarket-backup/truncated-name", good[0].second);
    t.entry("qmarket-backup/datasets/x.json", good[1].second);
    t.entry("qmarket-backup/._workspace.json", "\x00\x05\x16\x07 AppleDouble");
    t.entry("qmarket-backup/.DS_Store", "Bud1");
    const Backup b = read_backup(t.end());
    REQUIRE(b.files.size() == 2);
    CHECK(b.files[1].path == "workspace.json");
    CHECK(b.files[1].content == good[0].second);
  }
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("x", pax({"path=qmarket-backup/../../evil.json"}), 'x');
    t.entry("qmarket-backup/fine.json", "{}");
    CHECK(refused_for(t.end(), "'qmarket-backup/../../evil.json'"));
  }
  for (const std::string rec : {"size=10", "linkpath=/etc", "GNU.sparse.map=0,1"}) {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("x", pax({rec}), 'x');
    t.entry("qmarket-backup/fine.json", "{}");
    CHECK(refused_for(t.end(), "pax '" + rec.substr(0, rec.find('=')) + "' record"));
  }
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("x", "99 path=short\n", 'x');
    CHECK(refused_for(t.end(), "pax header is malformed"));
  }
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("x", pax({"path=qmarket-backup/a.json"}), 'x');
    CHECK(refused_for(t.end(), "not followed by an entry"));
  }
  // AppleDouble names outside the backup folder are not excused.
  {
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("elsewhere/._x", "");
    CHECK(refused_for(t.end(), "outside"));
  }

  // Compressed files are named as such rather than called damaged.
  CHECK(refused_for(std::string("\x1f\x8b\x08\x00", 4) + std::string(600, 'x'), "gzip-compressed"));
  CHECK(refused_for("PK\x03\x04" + std::string(600, 'x'), "zip file"));
  CHECK(refused_for(std::string("\xfd" "7zXZ\0", 6) + std::string(600, 'x'), "xz-compressed"));

  // The folder's contents archived again, from inside it ("./" names) or not.
  for (const std::string lead : {"", "./", "././"}) {
    Tar t;
    t.entry(lead.empty() ? "." : lead, "", '5');
    t.entry(lead + "manifest.json", manifest(good));
    for (const auto& [p, c] : good) t.entry(lead + p, c);
    CHECK(read_backup(t.end()).files.size() == 2);
  }
  {
    // But a top-level archive is still all workspace files.
    Tar t;
    t.entry("manifest.json", manifest({}));
    t.entry("../x.json", "{}");
    CHECK(refused_for(t.end(), "'../x.json' is not a workspace file name"));
  }
  {
    // And with the folder present, nothing may sit beside it.
    Tar t;
    t.entry("qmarket-backup/manifest.json", manifest({}));
    t.entry("manifest.json", manifest({}));
    CHECK(refused_for(t.end(), "'manifest.json' is outside"));
  }

  // Directory entries are fine, and the reader does not depend on order.
  {
    Tar t;
    t.entry("qmarket-backup", "", '5');
    t.entry("qmarket-backup/datasets", "", '5');
    t.entry("qmarket-backup/datasets/x.json", good[1].second);
    t.entry("qmarket-backup/manifest.json", manifest(good));
    t.entry("qmarket-backup/workspace.json", good[0].second);
    CHECK(read_backup(t.end()).files.size() == 2);
  }
}

// ------------------------------------------------------------------ restore
TEST_CASE("app/backup: a restore replaces the workspace and keeps the old one") {
  const auto src = temp_dir("src");
  const auto dst = temp_dir("dst");
  sample_workspace(src);
  put(dst / "workspace.json", R"({"version":1,"portfolios":[]})");
  put(dst / "datasets" / "old.json", "{}");
  put(dst / "arena" / "history" / "old.json", "{}");
  const auto before = tree(dst);

  const Backup b = read_backup(write_backup(src, kNow));
  CHECK(!pending_restore(dst));
  stage_restore(dst, b);
  // Staging changes nothing in the live workspace.
  for (const auto& [p, c] : before) CHECK(get(dst / p) == c);
  const auto pend = pending_restore(dst);
  REQUIRE(pend.has_value());
  CHECK((*pend)["files"].as_number() == 4);

  const auto r = apply_pending_restore(dst);
  REQUIRE(r.has_value());
  CHECK(r->previous.rfind(".before-restore-", 0) == 0);
  CHECK(r->backup["created_at"].as_string() == "2026-01-01T00:00:00Z");
  CHECK(!fs::exists(dst / ".restore-pending"));
  // The workspace is now exactly the backup ...
  std::map<std::string, std::string> live;
  for (const auto& [p, c] : tree(dst))
    if (p.rfind(".before-restore-", 0) != 0) live[p] = c;
  std::map<std::string, std::string> want;
  for (const auto& f : b.files) want[f.path] = f.content;
  CHECK(live == want);
  // ... and the old one is kept whole.
  std::map<std::string, std::string> kept;
  for (const auto& [p, c] : tree(dst / r->previous)) kept[p] = c;
  CHECK(kept == before);
  // Nothing to do on the next start.
  CHECK(!apply_pending_restore(dst));
  fs::remove_all(src);
  fs::remove_all(dst);
}

TEST_CASE("app/backup: a restore interrupted at any step finishes on the next start") {
  const auto src = temp_dir("isrc");
  sample_workspace(src);
  const Backup b = read_backup(write_backup(src, kNow));
  std::map<std::string, std::string> want;
  for (const auto& f : b.files) want[f.path] = f.content;

  const auto check_done = [&](const fs::path& d, const std::map<std::string, std::string>& old) {
    const auto r = apply_pending_restore(d);
    REQUIRE(r.has_value());
    std::map<std::string, std::string> live, kept;
    for (const auto& [p, c] : tree(d))
      if (p.rfind(".before-restore-", 0) != 0) live[p] = c;
    for (const auto& [p, c] : tree(d / r->previous)) kept[p] = c;
    CHECK(live == want);
    CHECK(kept == old);
    CHECK(!fs::exists(d / ".restore-pending"));
    // Exactly one kept folder: the interruption did not start a second.
    int n = 0;
    for (const auto& e : fs::directory_iterator(d)) n += e.path().filename().string().rfind(".before-restore-", 0) == 0;
    CHECK(n == 1);
  };
  const auto fresh = [&](const char* tag) {
    const auto d = temp_dir(tag);
    put(d / "workspace.json", R"({"old":true})");
    put(d / "datasets" / "old.json", "{}");
    put(d / "zz.json", "{}");
    stage_restore(d, b);
    return d;
  };

  // Interrupted after phase 1 named its folder but before anything moved.
  {
    const auto d = fresh("i1");
    const auto old = tree(d);
    std::map<std::string, std::string> old_live;
    for (const auto& [p, c] : old)
      if (p.rfind(".restore-pending", 0) != 0) old_live[p] = c;
    put(d / ".restore-pending" / ".phase1", ".before-restore-20260101T000000Z\n");
    check_done(d, old_live);
    CHECK(fs::exists(d / ".before-restore-20260101T000000Z"));
    fs::remove_all(d);
  }
  // Interrupted part way through moving the old workspace aside.
  {
    const auto d = fresh("i2");
    std::map<std::string, std::string> old_live;
    for (const auto& [p, c] : tree(d))
      if (p.rfind(".restore-pending", 0) != 0) old_live[p] = c;
    put(d / ".restore-pending" / ".phase1", ".before-restore-20260101T000000Z\n");
    fs::create_directories(d / ".before-restore-20260101T000000Z");
    fs::rename(d / "datasets", d / ".before-restore-20260101T000000Z" / "datasets");
    check_done(d, old_live);
    fs::remove_all(d);
  }
  // Interrupted part way through moving the backup into place.
  {
    const auto d = fresh("i3");
    std::map<std::string, std::string> old_live;
    for (const auto& [p, c] : tree(d))
      if (p.rfind(".restore-pending", 0) != 0) old_live[p] = c;
    const fs::path kept = d / ".before-restore-20260101T000000Z";
    fs::create_directories(kept);
    for (const char* n : {"workspace.json", "datasets", "zz.json"}) fs::rename(d / n, kept / n);
    put(d / ".restore-pending" / ".phase1", ".before-restore-20260101T000000Z\n");
    put(d / ".restore-pending" / ".phase2", ".before-restore-20260101T000000Z\n");
    fs::rename(d / ".restore-pending" / "arena", d / "arena");
    check_done(d, old_live);
    fs::remove_all(d);
  }
  // An upload that never finished staging is discarded, and the workspace is untouched.
  {
    const auto d = temp_dir("i4");
    put(d / "workspace.json", R"({"old":true})");
    put(d / ".restore-pending" / "workspace.json", R"({"half":true})");
    CHECK(!pending_restore(d));
    CHECK(!apply_pending_restore(d));
    CHECK(!fs::exists(d / ".restore-pending"));
    CHECK(get(d / "workspace.json") == R"({"old":true})");
    fs::remove_all(d);
  }
  // A damaged marker stops the start rather than guessing.
  {
    const auto d = fresh("i5");
    put(d / ".restore-pending" / ".phase2", "../../etc\n");
    CHECK_THROWS(apply_pending_restore(d));
    fs::remove_all(d);
  }
  fs::remove_all(src);
}

TEST_CASE("app/backup: cancelling, replacing a staged restore, and keeping three old workspaces") {
  const auto d = temp_dir("keep");
  put(d / "workspace.json", R"({"n":0})");
  CHECK(!cancel_pending_restore(d));
  const Backup one = read_backup(archive({{"workspace.json", R"({"n":1})"}}));
  const Backup two = read_backup(archive({{"workspace.json", R"({"n":2})"}, {"extra.json", "{}"}}));
  stage_restore(d, one);
  stage_restore(d, two);  // replaces the first
  CHECK((*pending_restore(d))["files"].as_number() == 2);
  CHECK(cancel_pending_restore(d));
  CHECK(!pending_restore(d));
  CHECK(!apply_pending_restore(d));
  CHECK(get(d / "workspace.json") == R"({"n":0})");

  for (int i = 1; i <= 5; ++i) {
    stage_restore(d, read_backup(archive({{"workspace.json", "{\"n\":" + std::to_string(i) + "}"}})));
    REQUIRE(apply_pending_restore(d).has_value());
  }
  CHECK(get(d / "workspace.json") == R"({"n":5})");
  std::vector<std::string> kept;
  for (const auto& e : fs::directory_iterator(d)) {
    const std::string n = e.path().filename().string();
    if (n.rfind(".before-restore-", 0) == 0) kept.push_back(n);
  }
  std::sort(kept.begin(), kept.end());
  REQUIRE(kept.size() == 3);
  // The newest three: they held n = 2, 3 and 4.
  CHECK(get(d / kept[0] / "workspace.json") == R"({"n":2})");
  CHECK(get(d / kept[2] / "workspace.json") == R"({"n":4})");
  fs::remove_all(d);
}

// ------------------------------------------------------------------ routes
TEST_CASE("app/backup: routes download, stage, report and cancel a restore") {
  const auto d = temp_dir("routes");
  sample_workspace(d);
  net::Router router;
  register_backup_routes(router, d, std::nullopt);

  const auto get_r = call(router, "GET", "/api/backup");
  CHECK(get_r.status == 200);
  CHECK(get_r.content_type == "application/x-tar");
  CHECK(header_of(get_r, "Content-Disposition").find("attachment; filename=\"qmarket-backup-") == 0);
  CHECK(header_of(get_r, "Cache-Control") == "no-store");
  CHECK(read_backup(get_r.body).files.size() == 4);

  auto pending = Json::parse(call(router, "GET", "/api/backup/pending").body);
  CHECK(pending["pending"].is_null());
  CHECK(pending["restored"].is_null());

  const std::string body = Json::object({{"archive", net::base64_encode(get_r.body)}}).dump();
  const auto post = call(router, "POST", "/api/backup/restore", body);
  CHECK(post.status == 202);
  const Json staged = Json::parse(post.body);
  CHECK(staged["staged"]["files"].as_number() == 4);
  CHECK(staged["restart_required"].as_bool());
  pending = Json::parse(call(router, "GET", "/api/backup/pending").body);
  CHECK(pending["pending"]["files"].as_number() == 4);

  CHECK(call(router, "DELETE", "/api/backup/pending").status == 204);
  CHECK(call(router, "DELETE", "/api/backup/pending").status == 404);

  // Bad requests: no archive, not base64, base64 of something else.
  CHECK(call(router, "POST", "/api/backup/restore", "{}").status == 400);
  CHECK(call(router, "POST", "/api/backup/restore", R"({"archive":"%%%"})").status == 400);
  CHECK(call(router, "POST", "/api/backup/restore",
             Json::object({{"archive", net::base64_encode("hello, world")}}).dump())
            .status == 422);
  CHECK(!pending_restore(d));

  // What the process restored at startup is reported.
  RestoreResult done;
  done.backup = Json::object({{"files", 4}});
  done.previous = ".before-restore-x";
  net::Router r2;
  register_backup_routes(r2, d, done);
  pending = Json::parse(call(r2, "GET", "/api/backup/pending").body);
  CHECK(pending["restored"]["previous"].as_string() == ".before-restore-x");
  fs::remove_all(d);
}
