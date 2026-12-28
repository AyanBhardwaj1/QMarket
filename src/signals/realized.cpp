#include "qm/signals/realized.hpp"

#include <cmath>
#include <numbers>

namespace qm::signals {

double realized_variance(const std::vector<double>& x, std::size_t step, std::size_t offset) {
  double rv = 0.0;
  for (std::size_t i = offset + step; i < x.size(); i += step) {
    const double r = x[i] - x[i - step];
    rv += r * r;
  }
  return rv;
}

double bipower_variation(const std::vector<double>& x, std::size_t step) {
  double bv = 0.0, prev = 0.0;
  bool have = false;
  for (std::size_t i = step; i < x.size(); i += step) {
    const double r = std::fabs(x[i] - x[i - step]);
    if (have) bv += r * prev;
    prev = r;
    have = true;
  }
  return 0.5 * std::numbers::pi * bv;
}

double tsrv(const std::vector<double>& x, std::size_t K) {
  if (x.size() < 2 || K < 1) return 0.0;
  const double n = static_cast<double>(x.size() - 1);
  double avg = 0.0;
  for (std::size_t k = 0; k < K; ++k) avg += realized_variance(x, K, k);
  avg /= static_cast<double>(K);
  const double nbar = (n - static_cast<double>(K) + 1.0) / static_cast<double>(K);
  const double all = realized_variance(x, 1, 0);
  const double est = avg - (nbar / n) * all;
  return est / (1.0 - nbar / n);
}

std::vector<double> signature_plot(const std::vector<double>& x, const std::vector<std::size_t>& steps) {
  std::vector<double> out;
  out.reserve(steps.size());
  for (std::size_t s : steps) {
    // average over all offsets to use every observation
    double acc = 0.0;
    for (std::size_t o = 0; o < s; ++o) acc += realized_variance(x, s, o);
    out.push_back(acc / static_cast<double>(s));
  }
  return out;
}

double noise_variance(const std::vector<double>& x) {
  if (x.size() < 2) return 0.0;
  return realized_variance(x, 1, 0) / (2.0 * static_cast<double>(x.size() - 1));
}

double roll_spread(const std::vector<double>& p) {
  if (p.size() < 4) return 0.0;
  std::vector<double> d(p.size() - 1);
  for (std::size_t i = 1; i < p.size(); ++i) d[i - 1] = p[i] - p[i - 1];
  double m = 0;
  for (double v : d) m += v;
  m /= static_cast<double>(d.size());
  double c = 0;
  for (std::size_t i = 1; i < d.size(); ++i) c += (d[i] - m) * (d[i - 1] - m);
  c /= static_cast<double>(d.size() - 1);
  return c < 0 ? 2.0 * std::sqrt(-c) : 0.0;
}

}  // namespace qm::signals
