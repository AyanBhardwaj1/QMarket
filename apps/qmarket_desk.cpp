// QMarket Desk: a local, private quantitative workstation.
//
// One executable: an HTTP/1.1 + WebSocket server (qm::net), the Desk services
// (qm::app) and the browser interface, embedded at build time. Everything
// runs on this machine; the server binds to the loopback interface unless
// --host says otherwise, and workspace data lives in --data-dir.
//
//   qmarket_desk                      serve on http://127.0.0.1:8740
//   qmarket_desk --port 0 --open      ephemeral port, open the browser
//   qmarket_desk --check              self-test every service and exit
//   qmarket_desk --backup FILE        write a backup of the workspace and exit
//   qmarket_desk --restore FILE       restore a backup, then start
//
// Launching it again while it runs is safe: when the port already belongs to
// a QMarket Desk on the same workspace, the second launch opens the browser on
// it (with --open) and exits. When another program holds the default port,
// the Desk moves to a free one.
//
// See docs/DESK_PRD.md for the product and docs/DESK_API.md for the API.

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/file.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <system_error>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "qm/app/api.hpp"
#include "qm/app/backup.hpp"
#include "qm/app/arena.hpp"
#include "qm/app/workspace.hpp"
#include "qm/net/assets.hpp"
#include "qm/net/http_server.hpp"

namespace fs = std::filesystem;
using qm::net::HttpRequest;
using qm::net::HttpResponse;
using qm::net::Json;

namespace {

qm::net::HttpServer* g_server = nullptr;

extern "C" void on_signal(int) {
  if (g_server) g_server->request_stop();
}

struct Options {
  std::string host = "127.0.0.1";
  int port = 8740;
  fs::path data_dir;
  fs::path web_root;
  unsigned threads = 0;
  bool open_browser = false;
  bool verbose = false;
  bool check = false;
  fs::path backup_out;          // --backup FILE
  fs::path restore_in;          // --restore FILE
  bool port_given = false;      // --port on the command line: never move to another port
  bool data_dir_given = false;  // --data-dir on the command line
};

[[noreturn]] void usage(int code) {
  std::fprintf(code ? stderr : stdout,
               "QMarket Desk %s: a local quantitative workstation\n\n"
               "usage: qmarket_desk [options]\n"
               "  --host ADDR       interface to bind (default 127.0.0.1)\n"
               "  --port N          port, 0 for any free port (default 8740, or a free port\n"
               "                    when 8740 is taken by another program)\n"
               "  --data-dir DIR    workspace folder (default $QMARKET_HOME or ~/.qmarket)\n"
               "  --web-root DIR    serve the interface from DIR instead of the embedded copy\n"
               "  --threads N       worker threads (default: number of cores, at least 2)\n"
               "  --open            open the interface in the default browser; if the Desk is\n"
               "                    already running, open that one and exit\n"
               "  --verbose         log every request\n"
               "  --check           start, exercise every service over HTTP, report and exit\n"
               "  --backup FILE     write a backup of the workspace to FILE (a tar archive) and exit;\n"
               "                    safe while the Desk runs\n"
               "  --restore FILE    check FILE and restore it before starting; the current workspace\n"
               "                    is kept in a .before-restore-<time> folder inside it\n"
               "  --version, --help\n",
               qm::app::kDeskVersion);
  std::exit(code);
}

fs::path default_data_dir() {
  if (const char* h = std::getenv("QMARKET_HOME"); h && *h) return h;
  if (const char* home = std::getenv("HOME"); home && *home) return fs::path(home) / ".qmarket";
  return fs::current_path() / "qmarket-data";
}

Options parse_args(int argc, char** argv) {
  Options o;
  auto need = [&](int& i) -> std::string {
    if (i + 1 >= argc) {
      std::fprintf(stderr, "qmarket_desk: %s needs a value\n", argv[i]);
      usage(2);
    }
    return argv[++i];
  };
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    try {
      if (a == "--host") o.host = need(i);
      else if (a == "--port") o.port = std::stoi(need(i)), o.port_given = true;
      else if (a == "--data-dir") o.data_dir = need(i), o.data_dir_given = true;
      else if (a == "--web-root") o.web_root = need(i);
      else if (a == "--threads") o.threads = static_cast<unsigned>(std::stoul(need(i)));
      else if (a == "--open") o.open_browser = true;
      else if (a == "--verbose") o.verbose = true;
      else if (a == "--check") o.check = true;
      else if (a == "--backup") o.backup_out = need(i);
      else if (a == "--restore") o.restore_in = need(i);
      else if (a == "--version") {
        std::printf("qmarket_desk %s\n", qm::app::kDeskVersion);
        std::exit(0);
      } else if (a == "--help" || a == "-h") usage(0);
      else {
        std::fprintf(stderr, "qmarket_desk: unknown option %s\n", a.c_str());
        usage(2);
      }
    } catch (const std::logic_error&) {
      std::fprintf(stderr, "qmarket_desk: invalid value for %s\n", a.c_str());
      usage(2);
    }
  }
  if (o.port < 0 || o.port > 65535) {
    std::fprintf(stderr, "qmarket_desk: port out of range\n");
    usage(2);
  }
  if (o.data_dir.empty()) {
    // A workspace named by QMARKET_HOME is as deliberate as --data-dir.
    if (const char* h = std::getenv("QMARKET_HOME"); h && *h) o.data_dir_given = true;
    o.data_dir = default_data_dir();
  }
  return o;
}

bool is_loopback(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1" || host.rfind("127.", 0) == 0;
}


// ---------------------------------------------------------------------------
// --check: a blocking loopback client, used only by the self-test.
// ---------------------------------------------------------------------------

struct ClientResponse {
  int status = 0;
  std::string body;
};

ClientResponse http_call(std::uint16_t port, const std::string& method, const std::string& path,
                         const std::string& body = {}, int timeout_s = 30) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) throw std::runtime_error("socket() failed");
  timeval tv{};
  tv.tv_sec = timeout_s;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    ::close(fd);
    throw std::runtime_error("connect() failed");
  }
  std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                    "\r\nConnection: close\r\n";
  if (!body.empty())
    req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
  req += "\r\n" + body;
  for (std::size_t off = 0; off < req.size();) {
    const ssize_t n = ::send(fd, req.data() + off, req.size() - off, 0);
    if (n <= 0) break;
    off += static_cast<std::size_t>(n);
  }
  std::string raw;
  char buf[16384];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n <= 0) break;
    raw.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  ClientResponse r;
  if (raw.size() > 12 && raw.compare(0, 5, "HTTP/") == 0) r.status = std::atoi(raw.c_str() + 9);
  const std::size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end != std::string::npos) r.body = raw.substr(hdr_end + 4);
  return r;
}

void open_in_browser(const std::string& url) {
#if defined(__APPLE__)
  const std::string cmd = "open '" + url + "' >/dev/null 2>&1 &";
#else
  const std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
#endif
  if (std::system(cmd.c_str()) != 0) std::printf("  open %s in your browser\n", url.c_str());
}

bool same_path(const fs::path& a, const fs::path& b) {
  std::error_code ea, eb;
  const fs::path ca = fs::weakly_canonical(a, ea), cb = fs::weakly_canonical(b, eb);
  return !ea && !eb ? ca == cb : a == b;
}

// What is listening on a loopback port: nothing, a QMarket Desk (with its
// workspace), or some other program.
struct PortOwner {
  enum Kind { Free, Desk, Other } kind = Free;
  fs::path data_dir;
};

PortOwner probe_port(std::uint16_t port) {
  PortOwner o;
  ClientResponse r;
  try {
    r = http_call(port, "GET", "/api/health", {}, 2);
  } catch (const std::exception&) {
    return o;  // connection refused: the port is free
  }
  o.kind = PortOwner::Other;
  if (r.status != 200) return o;
  try {
    const Json j = Json::parse(r.body);
    if (j.is_object() && j.contains("app") && j["app"].is_string() && j["app"].as_string() == "qmarket-desk") {
      o.kind = PortOwner::Desk;
      if (j.contains("data_dir") && j["data_dir"].is_string()) o.data_dir = j["data_dir"].as_string();
    }
  } catch (const std::exception&) {
  }
  return o;
}

bool address_in_use(const std::system_error& e) {
  return e.code().value() == EADDRINUSE &&
         (e.code().category() == std::generic_category() || e.code().category() == std::system_category());
}

// Takes <dir>/.desk.lock and records this process in it; -1, with a message,
// if another Desk holds it. The descriptor stays open for the process's life.
int lock_workspace(const fs::path& dir) {
  const fs::path p = dir / ".desk.lock";
  const int fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    std::fprintf(stderr, "qmarket_desk: cannot open %s: %s\n", p.c_str(), std::strerror(errno));
    return -1;
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    char buf[64] = {};
    const ssize_t n = ::pread(fd, buf, sizeof buf - 1, 0);
    const long pid = n > 0 ? std::strtol(buf, nullptr, 10) : 0;
    std::fprintf(stderr,
                 "qmarket_desk: the workspace %s is in use by another QMarket Desk%s; stop it first, or choose "
                 "another folder with --data-dir\n",
                 dir.c_str(), pid > 0 ? (" (process " + std::to_string(pid) + ")").c_str() : "");
    ::close(fd);
    return -1;
  }
  const std::string me = std::to_string(::getpid()) + "\n";
  if (::ftruncate(fd, 0) != 0 || ::pwrite(fd, me.data(), me.size(), 0) != static_cast<ssize_t>(me.size())) {
    // The lock holds regardless; the pid is only for the message above.
  }
  return fd;
}

int run_check(std::uint16_t port, bool have_ui) {
  struct Probe {
    const char* name;
    const char* method;
    const char* path;
    std::string body;
  };
  const std::vector<Probe> probes = {
      {"health", "GET", "/api/health", {}},
      {"datasets", "GET", "/api/datasets", {}},
      {"dataset detail", "GET", "/api/datasets/demo", {}},
      {"portfolios", "GET", "/api/portfolios", {}},
      {"risk", "POST", "/api/risk",
       R"({"dataset":"demo","weights":{"TECH-1":0.3,"BOND-AGG":0.4,"GOLD-SPOT":0.3},"confidence":0.99})"},
      {"optimise", "POST", "/api/optimize", R"({"dataset":"demo","methods":["min_variance_long_only","hrp"]})"},
      {"plan", "POST", "/api/plan",
       R"({"initial":10000,"monthly_contribution":500,"years":20,"paths":2000,)"
       R"("model":{"type":"parametric","annual_return":0.06,"annual_vol":0.14,"dof":5}})"},
      {"option price", "POST", "/api/options/price",
       R"({"type":"call","style":"american","spot":100,"strike":105,"days":90,"rate":0.04,"dividend":0.01,"vol":0.25})"},
      {"option strategy", "POST", "/api/options/strategy",
       R"({"spot":100,"rate":0.04,"vol":0.25,"legs":[{"instrument":"call","side":"long","quantity":1,"strike":100,"days":30},)"
       R"({"instrument":"call","side":"short","quantity":1,"strike":110,"days":30}]})"},
      {"pairs scan", "POST", "/api/pairs/scan", R"({"dataset":"demo","max_results":5})"},
      {"performance", "POST", "/api/performance",
       R"({"dataset":"demo","benchmark":"BOND-AGG","transactions":[)"
       R"({"date":"2018-01-02","type":"deposit","amount":10000},)"
       R"({"date":"2018-01-02","type":"buy","symbol":"TECH-1","shares":30},)"
       R"({"date":"2020-06-01","type":"deposit","amount":5000},)"
       R"({"date":"2020-06-01","type":"buy","symbol":"BOND-AGG","shares":30},)"
       R"({"date":"2022-03-01","type":"sell","symbol":"TECH-1","shares":10}]})"},
      {"regimes", "POST", "/api/regimes",
       R"({"dataset":"demo","weights":{"TECH-1":0.3,"BOND-AGG":0.4,"GOLD-SPOT":0.3},"lookback_days":756})"},
      {"strategy lab", "POST", "/api/lab/run", R"({"dataset":"demo","rule":"ma_crossover","cost_bps":5})"},
      {"execution", "POST", "/api/execution/plan",
       R"({"side":"sell","shares":200000,"price":50,"adv":2000000,"daily_vol":0.02,"spread_bps":5,"days":2,"periods":20,"risk_aversion":1e-6})"},
      {"arena", "POST", "/api/arena/sessions", R"({"scenario":"normal","duration_s":60,"seed":7})"},
      {"leaderboard", "GET", "/api/arena/leaderboard", {}},
      {"arena history", "GET", "/api/arena/history", {}},
  };
  int failures = 0;
  for (const auto& p : probes) {
    const auto t0 = std::chrono::steady_clock::now();
    ClientResponse r;
    std::string err;
    try {
      r = http_call(port, p.method, p.path, p.body);
    } catch (const std::exception& e) {
      err = e.what();
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    bool ok = err.empty() && r.status >= 200 && r.status < 300;
    if (ok) {
      try {
        (void)Json::parse(r.body);
      } catch (const std::exception& e) {
        ok = false;
        err = std::string("invalid JSON: ") + e.what();
      }
    } else if (err.empty()) {
      err = "HTTP " + std::to_string(r.status) + " " + r.body.substr(0, 200);
    }
    std::printf("  %-4s %-16s %-24s %8.1f ms  %s\n", ok ? "ok" : "FAIL", p.name, p.path, ms,
                ok ? "" : err.c_str());
    failures += ok ? 0 : 1;
  }
  {
    // A backup round trip: download the workspace and check it as a restore would.
    const auto t0 = std::chrono::steady_clock::now();
    std::string err;
    std::size_t n = 0;
    try {
      const ClientResponse b = http_call(port, "GET", "/api/backup");
      if (b.status != 200) err = "HTTP " + std::to_string(b.status);
      else n = qm::app::read_backup(b.body).files.size();
      if (err.empty() && n == 0) err = "the backup holds no files";
    } catch (const std::exception& e) {
      err = e.what();
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  %-4s %-16s %-24s %8.1f ms  %s\n", err.empty() ? "ok" : "FAIL", "backup", "/api/backup", ms, err.c_str());
    failures += err.empty() ? 0 : 1;
  }
  const ClientResponse ui = http_call(port, "GET", "/");
  const bool ui_ok = ui.status == 200 && (!have_ui || ui.body.find("<html") != std::string::npos ||
                                          ui.body.find("<!DOCTYPE") != std::string::npos ||
                                          ui.body.find("<!doctype") != std::string::npos);
  std::printf("  %-4s %-16s %-24s %s\n", ui_ok ? "ok" : "FAIL", "interface", "/",
              have_ui ? "embedded" : "not embedded in this build");
  failures += ui_ok ? 0 : 1;
  std::printf("%s: %d of %zu checks failed\n", failures ? "FAILED" : "PASSED", failures, probes.size() + 2);
  return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt = parse_args(argc, argv);
  if (opt.check) {
    // Self-test in a throwaway workspace on an ephemeral port.
    opt.port = 0;
    opt.host = "127.0.0.1";
    opt.data_dir = fs::temp_directory_path() / ("qmarket-check-" + std::to_string(::getpid()));
  }

  if (!opt.backup_out.empty()) {
    // Files are written by atomic rename, so this is safe while a Desk runs.
    try {
      const std::string tar = qm::app::write_backup(opt.data_dir, std::chrono::system_clock::now());
      const qm::app::Backup b = qm::app::read_backup(tar);
      const fs::path tmp = opt.backup_out.string() + ".partial";
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(tar.data(), static_cast<std::streamsize>(tar.size()));
        if (!out) throw std::runtime_error("cannot write " + tmp.string());
      }
      fs::rename(tmp, opt.backup_out);
      std::printf("backed up %zu files (%zu bytes) from %s\n  to %s\n", b.files.size(), b.bytes(),
                  opt.data_dir.string().c_str(), opt.backup_out.string().c_str());
      return 0;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "qmarket_desk: %s\n", e.what());
      return 1;
    }
  }
  if (!opt.restore_in.empty()) {
    try {
      std::ifstream in(opt.restore_in, std::ios::binary);
      if (!in) throw std::runtime_error("cannot open " + opt.restore_in.string());
      const std::string tar((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const qm::app::Backup b = qm::app::read_backup(tar);
      fs::create_directories(opt.data_dir);
      qm::app::stage_restore(opt.data_dir, b);
      std::printf("checked %s: %zu files from a backup of %s\n", opt.restore_in.string().c_str(), b.files.size(),
                  b.created_at.c_str());
    } catch (const std::exception& e) {
      std::fprintf(stderr, "qmarket_desk: %s\n", e.what());
      return 1;
    }
  }

  // A second launch joins the Desk that already runs, instead of failing on
  // the busy port. Only IPv4 loopback is probed; the bind below still catches
  // everything else.
  int moved_from = 0;
  std::string moved_reason = "another program";
  if (!opt.check && opt.port != 0 && is_loopback(opt.host) && opt.host != "::1") {
    const PortOwner owner = probe_port(static_cast<std::uint16_t>(opt.port));
    const bool same_workspace = !opt.data_dir_given || owner.data_dir.empty() || same_path(owner.data_dir, opt.data_dir);
    if (owner.kind == PortOwner::Desk && same_workspace) {
      const std::string url = "http://127.0.0.1:" + std::to_string(opt.port) + "/";
      std::printf("QMarket Desk is already running\n  interface  %s\n  workspace  %s\n", url.c_str(),
                  owner.data_dir.string().c_str());
      if (!opt.restore_in.empty())
        std::printf("  note       the restore is staged: stop the running Desk and start it again to finish\n");
      if (opt.open_browser) open_in_browser(url);
      return 0;
    }
    if (owner.kind != PortOwner::Free) {
      const char* who = owner.kind == PortOwner::Desk ? "a QMarket Desk on another workspace" : "another program";
      if (opt.port_given) {
        std::fprintf(stderr, "qmarket_desk: port %d is in use by %s; choose another with --port\n", opt.port, who);
        return 1;
      }
      moved_from = opt.port;
      moved_reason = who;
      opt.port = 0;
    }
  }

  try {
    fs::create_directories(opt.data_dir);
    // One Desk per workspace, whatever its port: an advisory lock held until
    // the process ends (the kernel drops it if the process dies).
    const int lock_fd = lock_workspace(opt.data_dir);
    if (lock_fd < 0) {
      if (!opt.restore_in.empty())
        std::fprintf(stderr, "  the restore is staged and is applied when that Desk is restarted\n");
      return 1;
    }
    // Before any service opens the workspace.
    const std::optional<qm::app::RestoreResult> restored = qm::app::apply_pending_restore(opt.data_dir);
    qm::app::Workspace workspace(opt.data_dir);
    qm::app::ArenaManager arena(opt.data_dir);

    qm::net::Router router;
    const auto started = std::chrono::steady_clock::now();
    router.get("/api/health", [&](const HttpRequest&) {
      Json j = Json::object();
      j["ok"] = true;
      j["app"] = "qmarket-desk";
      j["version"] = qm::app::kDeskVersion;
      j["uptime_s"] = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
      j["data_dir"] = opt.data_dir.string();
      j["restored"] = restored ? restored->to_json() : Json();
      return HttpResponse::json(j);
    });
    qm::app::register_workspace_routes(router, workspace);
    qm::app::register_analytics_routes(router, workspace);
    qm::app::register_regime_routes(router, workspace);
    qm::app::register_lab_routes(router, workspace);
    qm::app::register_options_routes(router);
    qm::app::register_execution_routes(router);
    qm::app::register_ledger_routes(router, workspace);
    arena.register_routes(router);
    qm::app::register_backup_routes(router, opt.data_dir, restored);

    qm::net::ServerConfig cfg;
    cfg.host = opt.host;
    cfg.port = static_cast<std::uint16_t>(opt.port);
    cfg.threads = opt.threads;
    cfg.web_root = opt.web_root;
    cfg.assets = qm::net::embedded_web_assets();
    // CSV imports go up to 32 MiB and backups are restored in one request, as
    // base64 inside JSON; larger backups use --restore.
    cfg.max_body_bytes = std::size_t{48} << 20;
    if (opt.verbose) cfg.log = [](std::string_view line) { std::cerr << line << '\n'; };

    auto server = std::make_unique<qm::net::HttpServer>(cfg, router);
    try {
      server->start();
    } catch (const std::system_error& e) {
      // Lost a race for the default port, or it is taken on another address.
      if (!address_in_use(e) || opt.port_given || opt.check || cfg.port == 0) throw;
      moved_from = cfg.port;
      cfg.port = 0;
      server = std::make_unique<qm::net::HttpServer>(cfg, router);
      server->start();
    }
    g_server = server.get();
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    // Closing the terminal stops the Desk cleanly, unless hangups were already
    // ignored (nohup), in which case they stay ignored.
    if (std::signal(SIGHUP, on_signal) == SIG_IGN) std::signal(SIGHUP, SIG_IGN);
    std::signal(SIGPIPE, SIG_IGN);

    const bool have_ui = !opt.web_root.empty() || !cfg.assets.empty();
    const std::string shown_host = opt.host.find(':') != std::string::npos ? "[" + opt.host + "]" : opt.host;
    const std::string url = "http://" + shown_host + ":" + std::to_string(server->port()) + "/";

    if (opt.check) {
      std::printf("QMarket Desk %s self-test on %s\n", qm::app::kDeskVersion, url.c_str());
      const int rc = run_check(server->port(), have_ui);
      server->stop();
      arena.shutdown();
      g_server = nullptr;
      std::error_code ec;
      fs::remove_all(opt.data_dir, ec);
      return rc;
    }

    std::printf("QMarket Desk %s\n  interface  %s\n  workspace  %s\n", qm::app::kDeskVersion, url.c_str(),
                opt.data_dir.string().c_str());
    if (!have_ui) std::printf("  note       the interface is not embedded in this build; use --web-root\n");
    if (restored)
      std::printf("  restored   a backup of %s (%.0f files); the replaced workspace is in %s\n",
                  restored->backup.string_or("created_at", "unknown date").c_str(),
                  restored->backup.number_or("files", 0), (opt.data_dir / restored->previous).string().c_str());
    if (moved_from)
      std::printf("  note       port %d is in use by %s, so the Desk is on port %u\n", moved_from,
                  moved_reason.c_str(), static_cast<unsigned>(server->port()));
    if (!is_loopback(opt.host))
      std::printf("  warning    listening on %s: other machines on your network can reach this server\n",
                  opt.host.c_str());
    std::printf("  press Ctrl+C to stop\n");
    std::fflush(stdout);

    if (opt.open_browser) open_in_browser(url);

    server->wait();
    g_server = nullptr;
    arena.shutdown();
    std::printf("stopped\n");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "qmarket_desk: %s\n", e.what());
    return 1;
  }
  return 0;
}
