// Test runner. Usage: qm_tests [substring-filter]
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>

#include "qm/test/qm_test.hpp"

int main(int argc, char** argv) {
  using namespace qm::test;
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int run = 0, failed_tests = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (const auto& tc : registry()) {
    if (filter && !std::strstr(tc.name, filter)) continue;
    ++run;
    const int before = state().failures;
    const auto s = std::chrono::steady_clock::now();
    try {
      tc.fn();
    } catch (const RequireFailed&) {
    } catch (const std::exception& e) {
      report(tc.file, tc.line, std::string("uncaught exception: ") + e.what());
    } catch (...) {
      report(tc.file, tc.line, "uncaught non-std exception");
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s).count();
    const bool ok = state().failures == before;
    if (!ok) ++failed_tests;
    std::printf("[%s] %-60s %8.2f ms\n", ok ? " OK " : "FAIL", tc.name, ms);
  }
  const double total =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("\n%d tests, %ld checks, %d failed tests, %d failed checks (%.2fs)\n", run,
              state().checks, failed_tests, state().failures, total);
  return failed_tests == 0 ? 0 : 1;
}
