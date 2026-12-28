#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "qm/math/sobol.hpp"
#include "qm/test/qm_test.hpp"

using qm::math::Sobol;

namespace {
// Order of x modulo the GF(2) polynomial `poly` of degree s: primitive iff 2^s - 1.
bool is_primitive(std::uint64_t poly, unsigned s) {
  const std::uint64_t period = (std::uint64_t{1} << s) - 1;
  std::uint64_t x = 1;
  for (std::uint64_t e = 1; e <= period; ++e) {
    x <<= 1;
    if (x >> s & 1u) x ^= poly;
    if (x == 1) return e == period;
  }
  return false;
}
}  // namespace

TEST_CASE("math/sobol: direction-number table is a valid Sobol' construction") {
  Sobol sob(Sobol::kMaxDim);
  for (unsigned d = 1; d < Sobol::kMaxDim; ++d) {
    unsigned s, a;
    Sobol::polynomial(d, s, a);
    const std::uint64_t poly = (std::uint64_t{1} << s) | (std::uint64_t{a} << 1) | 1u;
    REQUIRE(is_primitive(poly, s));
    const std::uint32_t* V = sob.directions(d);
    for (unsigned k = 0; k < 32; ++k) {
      // m_k = V_k >> (32 - k) must be odd and < 2^k: bit (31 - k) set, higher bits clear
      const std::uint32_t mk = V[k] >> (31 - k);
      REQUIRE((mk & 1u) == 1u);
    }
  }
}

TEST_CASE("math/sobol: first points match the reference sequence") {
  Sobol sob(3, 0, false);
  const double expect[][3] = {{0, 0, 0}, {0.5, 0.5, 0.5}, {0.75, 0.25, 0.25}, {0.25, 0.75, 0.75},
                              {0.375, 0.375, 0.625}, {0.875, 0.875, 0.125}};
  for (const auto& e : expect) {
    const auto& raw = sob.next_raw();
    for (int d = 0; d < 3; ++d) CHECK_NEAR(raw[static_cast<std::size_t>(d)] / 4294967296.0, e[d], 1e-15);
  }
}

TEST_CASE("math/sobol: every dimension is stratified over dyadic blocks") {
  // Any 2^m consecutive points starting at index 0 hit each interval [j/2^m, (j+1)/2^m) once.
  const unsigned dims = 256, m = 10;
  Sobol sob(dims, 0, false);
  std::vector<std::vector<int>> hits(dims, std::vector<int>(1u << m, 0));
  for (unsigned i = 0; i < (1u << m); ++i) {
    const auto& raw = sob.next_raw();
    for (unsigned d = 0; d < dims; ++d) ++hits[d][raw[d] >> (32 - m)];
  }
  bool ok = true;
  for (const auto& h : hits) ok = ok && std::all_of(h.begin(), h.end(), [](int c) { return c == 1; });
  CHECK(ok);
}

TEST_CASE("math/sobol: digital shift preserves stratification; QMC beats MC on a smooth integral") {
  // int_[0,1]^8 prod_i (1 + (x_i - 1/2)) dx = 1 exactly
  const unsigned D = 8;
  Sobol shifted(D, 12345, false);
  std::vector<int> hits(1u << 8, 0);
  double sum = 0.0;
  const unsigned N = 1u << 14;
  std::vector<double> x(D);
  for (unsigned i = 0; i < N; ++i) {
    shifted.next(x.data());
    if (i < 256) ++hits[static_cast<std::size_t>(x[3] * 256)];
    double f = 1.0;
    for (double xi : x) f *= 1.0 + (xi - 0.5);
    sum += f;
  }
  CHECK(std::all_of(hits.begin(), hits.end(), [](int c) { return c == 1; }));
  CHECK_NEAR(sum / N, 1.0, 2e-4);  // plain MC error would be ~ 0.29/sqrt(N) = 2.3e-3
}
