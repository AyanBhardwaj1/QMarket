#pragma once
// Minimal self-registering unit test framework (zero external dependencies).
//
//   TEST_CASE("lob/fifo priority") { CHECK(x == 1); CHECK_NEAR(a, b, 1e-12); }
//
// CHECK* records a failure and continues; REQUIRE* aborts the current test.

#include <cmath>
#include <cstdio>
#include <exception>
#include <sstream>
#include <string>
#include <vector>

namespace qm::test {

struct TestCase {
  const char* name;
  const char* file;
  int line;
  void (*fn)();
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> r;
  return r;
}

struct State {
  int failures = 0;
  long checks = 0;
};
inline State& state() {
  static State s;
  return s;
}

struct Registrar {
  Registrar(const char* name, const char* file, int line, void (*fn)()) {
    registry().push_back({name, file, line, fn});
  }
};

struct RequireFailed : std::exception {
  const char* what() const noexcept override { return "REQUIRE failed"; }
};

inline void report(const char* file, int line, const std::string& msg) {
  ++state().failures;
  std::fprintf(stderr, "    %s:%d: FAILED: %s\n", file, line, msg.c_str());
}

template <class A, class B>
std::string fmt_pair(const char* ea, const char* eb, const A& a, const B& b, const char* op) {
  std::ostringstream os;
  os.precision(17);
  os << ea << " " << op << " " << eb << "  (" << a << " vs " << b << ")";
  return os.str();
}

inline bool near(double a, double b, double tol) {
  if (std::isnan(a) || std::isnan(b)) return false;
  return std::fabs(a - b) <= tol;
}
inline bool rel_near(double a, double b, double rtol) {
  if (std::isnan(a) || std::isnan(b)) return false;
  return std::fabs(a - b) <= rtol * std::max(1.0, std::max(std::fabs(a), std::fabs(b)));
}

}  // namespace qm::test

#define QM_TEST_CAT_(a, b) a##b
#define QM_TEST_CAT(a, b) QM_TEST_CAT_(a, b)

#define TEST_CASE(name)                                                                        \
  static void QM_TEST_CAT(qm_test_fn_, __LINE__)();                                            \
  static ::qm::test::Registrar QM_TEST_CAT(qm_test_reg_, __LINE__)(name, __FILE__, __LINE__, \
                                                                   &QM_TEST_CAT(qm_test_fn_, __LINE__)); \
  static void QM_TEST_CAT(qm_test_fn_, __LINE__)()

#define QM_CHECK_IMPL(cond, msg, fatal)                                   \
  do {                                                                    \
    ++::qm::test::state().checks;                                         \
    if (!(cond)) {                                                        \
      ::qm::test::report(__FILE__, __LINE__, (msg));                      \
      if (fatal) throw ::qm::test::RequireFailed{};                       \
    }                                                                     \
  } while (0)

#define CHECK(cond) QM_CHECK_IMPL((cond), #cond, false)
#define REQUIRE(cond) QM_CHECK_IMPL((cond), #cond, true)

#define CHECK_EQ(a, b) \
  QM_CHECK_IMPL(((a) == (b)), ::qm::test::fmt_pair(#a, #b, (a), (b), "=="), false)

#define CHECK_NEAR(a, b, tol)                                                                   \
  QM_CHECK_IMPL(::qm::test::near(static_cast<double>(a), static_cast<double>(b), (tol)),        \
                ::qm::test::fmt_pair(#a, #b, static_cast<double>(a), static_cast<double>(b), "~="), \
                false)

#define CHECK_REL(a, b, rtol)                                                                   \
  QM_CHECK_IMPL(::qm::test::rel_near(static_cast<double>(a), static_cast<double>(b), (rtol)),   \
                ::qm::test::fmt_pair(#a, #b, static_cast<double>(a), static_cast<double>(b), "~=rel"), \
                false)

#define CHECK_THROWS(expr)                         \
  do {                                             \
    bool qm_threw_ = false;                        \
    try {                                          \
      (void)(expr);                                \
    } catch (...) {                                \
      qm_threw_ = true;                            \
    }                                              \
    QM_CHECK_IMPL(qm_threw_, "expected throw: " #expr, false); \
  } while (0)
