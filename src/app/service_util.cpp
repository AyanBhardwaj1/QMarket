#include "qm/app/service_util.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>

#include "qm/net/http.hpp"

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#define QM_APP_POSIX_IO 1
#else
#include <fstream>
#endif

namespace qm::app::svc {

using net::ApiError;
using net::Json;

namespace {

std::string fmt_num(double x) {
  std::string s;
  net::json_number(s, x);
  return s;
}

const Json* member(const Json& obj, std::string_view key) {
  const Json* j = obj.find(key);
  return j && !j->is_null() ? j : nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// Request validation
// ---------------------------------------------------------------------------

std::string field_path(std::string_view parent, std::string_view key) {
  if (parent.empty()) return std::string(key);
  std::string p(parent);
  if (!key.empty()) {
    if (key.front() != '[') p.push_back('.');
    p.append(key);
  }
  return p;
}

void type_error(std::string_view path, std::string_view want) {
  throw ApiError::bad_request("field '" + std::string(path) + "': expected " + std::string(want));
}

void value_error(std::string_view path, std::string_view why) {
  throw ApiError::unprocessable("field '" + std::string(path) + "': " + std::string(why));
}

double number_field(const Json& obj, std::string_view key, double def, double lo, double hi, std::string_view parent) {
  const std::optional<double> v = optional_number(obj, key, lo, hi, parent);
  return v ? *v : def;
}

std::optional<double> optional_number(const Json& obj, std::string_view key, double lo, double hi,
                                      std::string_view parent) {
  const Json* j = member(obj, key);
  if (!j) return std::nullopt;
  const std::string path = field_path(parent, key);
  if (!j->is_number()) type_error(path, "a number");
  const double v = j->as_number();
  if (!std::isfinite(v)) value_error(path, "must be a finite number");
  if (v < lo || v > hi) value_error(path, "must be between " + fmt_num(lo) + " and " + fmt_num(hi));
  return v;
}

std::int64_t int_field(const Json& obj, std::string_view key, std::int64_t def, std::int64_t lo, std::int64_t hi,
                       std::string_view parent) {
  const Json* j = member(obj, key);
  if (!j) return def;
  const std::string path = field_path(parent, key);
  if (!j->is_number()) type_error(path, "an integer");
  const double d = j->as_number();
  if (!std::isfinite(d) || d != std::floor(d)) type_error(path, "an integer");
  if (d < static_cast<double>(lo) || d > static_cast<double>(hi))
    value_error(path, "must be between " + std::to_string(lo) + " and " + std::to_string(hi));
  return static_cast<std::int64_t>(d);
}

bool bool_field(const Json& obj, std::string_view key, bool def, std::string_view parent) {
  const Json* j = member(obj, key);
  if (!j) return def;
  if (!j->is_bool()) type_error(field_path(parent, key), "a boolean");
  return j->as_bool();
}

std::string string_field(const Json& obj, std::string_view key, std::string_view def, std::size_t max_len,
                         std::string_view parent) {
  const Json* j = member(obj, key);
  if (!j) return std::string(def);
  const std::string path = field_path(parent, key);
  if (!j->is_string()) type_error(path, "a string");
  if (j->as_string().size() > max_len) value_error(path, "is longer than " + std::to_string(max_len) + " bytes");
  return j->as_string();
}

std::string required_string(const Json& obj, std::string_view key, std::size_t max_len, std::string_view parent) {
  const std::string path = field_path(parent, key);
  const Json* j = member(obj, key);
  if (!j) throw ApiError::bad_request("missing required field '" + path + "'");
  if (!j->is_string()) type_error(path, "a string");
  const std::string_view t = trim(j->as_string());
  if (t.empty()) value_error(path, "must not be empty");
  if (t.size() > max_len) value_error(path, "is longer than " + std::to_string(max_len) + " bytes");
  return std::string(t);
}

std::vector<std::string> string_list(const Json& obj, std::string_view key, std::string_view parent) {
  std::vector<std::string> out;
  const Json* j = member(obj, key);
  if (!j) return out;
  const std::string path = field_path(parent, key);
  if (!j->is_array()) type_error(path, "an array of strings");
  out.reserve(j->size());
  for (const Json& e : j->as_array()) {
    if (!e.is_string()) type_error(path, "an array of strings");
    out.push_back(e.as_string());
  }
  return out;
}

const Json* object_field(const Json& obj, std::string_view key, std::string_view parent) {
  const Json* j = member(obj, key);
  if (!j) return nullptr;
  if (!j->is_object()) type_error(field_path(parent, key), "an object");
  return j;
}

std::string_view trim(std::string_view s) noexcept {
  auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; };
  while (!s.empty() && blank(s.front())) s.remove_prefix(1);
  while (!s.empty() && blank(s.back())) s.remove_suffix(1);
  return s;
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

std::string grouped(double x, int decimals) {
  if (!std::isfinite(x)) return "n/a";
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.*f", std::clamp(decimals, 0, 6), std::fabs(x));
  std::string digits(buf), frac;
  if (const auto dot = digits.find('.'); dot != std::string::npos) frac = digits.substr(dot), digits.resize(dot);
  std::string out;
  for (std::size_t i = 0; i < digits.size(); ++i) {
    if (i && (digits.size() - i) % 3 == 0) out.push_back(',');
    out.push_back(digits[i]);
  }
  const bool negative = x < 0 && std::strtod(buf, nullptr) != 0.0;
  return (negative ? "-" : "") + out + frac;
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

Json num(double x) { return std::isfinite(x) ? Json(x) : Json(nullptr); }

Json num_array(const std::vector<double>& xs) {
  Json::Array a;
  a.reserve(xs.size());
  for (double x : xs) a.push_back(num(x));
  return Json(std::move(a));
}

std::vector<std::size_t> lttb_indices(const std::vector<double>& y, std::size_t max_points) {
  const std::size_t n = y.size();
  std::vector<std::size_t> out;
  if (n == 0) return out;
  if (n <= max_points) {
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = i;
    return out;
  }
  if (max_points < 3) {
    out.push_back(0);
    if (max_points == 2) out.push_back(n - 1);
    return out;
  }
  auto val = [&](std::size_t i) { return std::isfinite(y[i]) ? y[i] : 0.0; };
  out.reserve(max_points);
  out.push_back(0);
  // Interior points fall in max_points - 2 equal buckets over (0, n-1).
  const double every = static_cast<double>(n - 2) / static_cast<double>(max_points - 2);
  std::size_t a = 0;
  for (std::size_t b = 0; b + 2 < max_points; ++b) {
    const auto lo = static_cast<std::size_t>(std::floor(static_cast<double>(b) * every)) + 1;
    const auto hi = std::min(static_cast<std::size_t>(std::floor(static_cast<double>(b + 1) * every)) + 1, n - 1);
    // Average of the next bucket (or the last point for the final bucket) is the third vertex.
    const std::size_t nlo = hi;
    const std::size_t nhi = std::min(static_cast<std::size_t>(std::floor(static_cast<double>(b + 2) * every)) + 1, n);
    double cx = 0.0, cy = 0.0;
    if (nhi > nlo && b + 3 < max_points) {
      for (std::size_t i = nlo; i < nhi; ++i) cx += static_cast<double>(i), cy += val(i);
      cx /= static_cast<double>(nhi - nlo);
      cy /= static_cast<double>(nhi - nlo);
    } else {
      cx = static_cast<double>(n - 1);
      cy = val(n - 1);
    }
    const double ax = static_cast<double>(a), ay = val(a);
    double best = -1.0;
    std::size_t pick = lo;
    for (std::size_t i = lo; i < std::max(hi, lo + 1) && i < n - 1; ++i) {
      const double area = std::fabs((ax - cx) * (val(i) - ay) - (ax - static_cast<double>(i)) * (cy - ay));
      if (area > best) best = area, pick = i;
    }
    if (pick > a && pick < n - 1) {
      out.push_back(pick);
      a = pick;
    }
  }
  out.push_back(n - 1);
  return out;
}

Json series_json(const std::vector<std::string>& dates, const std::vector<double>& values, std::size_t max_points) {
  const std::size_t n = std::min(dates.size(), values.size());
  const std::vector<double> head(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(n));
  const std::vector<std::size_t> idx = lttb_indices(head, max_points);
  Json::Array d, v;
  d.reserve(idx.size());
  v.reserve(idx.size());
  for (std::size_t i : idx) {
    d.emplace_back(dates[i]);
    v.push_back(num(values[i]));
  }
  Json out = Json::object();
  out["dates"] = Json(std::move(d));
  out["values"] = Json(std::move(v));
  return out;
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

double percentile(std::vector<double> x, double p) {
  std::vector<double> out;
  percentiles_inplace(x, {p}, out);
  return out.front();
}

void percentiles_inplace(std::vector<double>& x, const std::vector<double>& probs, std::vector<double>& out) {
  out.assign(probs.size(), std::numeric_limits<double>::quiet_NaN());
  const std::size_t n = x.size();
  if (n == 0) return;
  // Invariant: no element of x[0, left) exceeds any element of x[left, n), and
  // x[left - 1] is the (left - 1)-th order statistic. Ascending probabilities
  // therefore only ever partition the shrinking tail.
  std::size_t left = 0;
  for (std::size_t k = 0; k < probs.size(); ++k) {
    const double h = static_cast<double>(n - 1) * std::clamp(probs[k], 0.0, 1.0);
    const auto lo = static_cast<std::size_t>(std::floor(h));
    const double frac = h - static_cast<double>(lo);
    const auto begin = x.begin();
    if (lo >= left) {
      std::nth_element(begin + static_cast<std::ptrdiff_t>(left), begin + static_cast<std::ptrdiff_t>(lo), x.end());
      left = lo + 1;
    }
    double v = x[lo];
    if (lo + 1 < n && frac > 0.0) {
      if (left <= lo + 1) {
        // Move the minimum of the unpartitioned tail into place lo + 1.
        const auto it = std::min_element(begin + static_cast<std::ptrdiff_t>(lo + 1), x.end());
        std::iter_swap(begin + static_cast<std::ptrdiff_t>(lo + 1), it);
        left = lo + 2;
      }
      v += frac * (x[lo + 1] - x[lo]);
    }
    out[k] = v;
  }
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------

void parallel_for(std::size_t n, const std::function<void(std::size_t)>& fn, std::size_t max_threads) {
  if (n == 0) return;
  std::size_t threads = max_threads ? max_threads : std::max(1u, std::thread::hardware_concurrency());
  threads = std::min({threads, n, std::size_t{8}});
  if (threads <= 1) {
    for (std::size_t i = 0; i < n; ++i) fn(i);
    return;
  }
  std::atomic<std::size_t> next{0};
  std::exception_ptr error;
  std::mutex error_mu;
  auto worker = [&] {
    for (;;) {
      const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
      if (i >= n) return;
      try {
        fn(i);
      } catch (...) {
        std::lock_guard<std::mutex> lk(error_mu);
        if (!error) error = std::current_exception();
        next.store(n, std::memory_order_relaxed);  // stop handing out work
      }
    }
  };
  std::vector<std::thread> pool;
  pool.reserve(threads - 1);
  for (std::size_t t = 0; t + 1 < threads; ++t) pool.emplace_back(worker);
  worker();
  for (auto& th : pool) th.join();
  if (error) std::rethrow_exception(error);
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

void write_file_atomic(const std::filesystem::path& path, std::string_view content) {
  namespace fs = std::filesystem;
  static std::atomic<std::uint64_t> counter{0};
  const fs::path dir = path.has_parent_path() ? path.parent_path() : fs::path(".");
  const auto stamp = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  const fs::path tmp =
      dir / ("." + path.filename().string() + ".tmp-" + std::to_string(stamp) + "-" + std::to_string(counter++));
  auto fail = [&](const std::string& what, int err) {
    std::error_code ec;
    fs::remove(tmp, ec);
    throw std::runtime_error(what + " " + path.string() + ": " + std::generic_category().message(err));
  };
#if defined(QM_APP_POSIX_IO)
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) fail("cannot create a temporary file for", errno);
  std::size_t off = 0;
  while (off < content.size()) {
    const ssize_t w = ::write(fd, content.data() + off, content.size() - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      const int err = errno;
      ::close(fd);
      fail("cannot write", err);
    }
    off += static_cast<std::size_t>(w);
  }
  if (::fsync(fd) != 0) {
    const int err = errno;
    ::close(fd);
    fail("cannot flush", err);
  }
  if (::close(fd) != 0) fail("cannot close", errno);
  if (::rename(tmp.c_str(), path.c_str()) != 0) fail("cannot replace", errno);
  // Make the rename itself durable.
  const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    (void)::fsync(dfd);
    ::close(dfd);
  }
#else
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) fail("cannot create a temporary file for", EIO);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) fail("cannot write", EIO);
  }
  std::error_code ec;
  fs::rename(tmp, path, ec);
  if (ec) fail("cannot replace", ec.value());
#endif
}

}  // namespace qm::app::svc
