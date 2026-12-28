#pragma once
// Brownian-bridge path construction on an arbitrary time grid.
//
// The first Gaussian input fixes the terminal value W(t_n); subsequent inputs
// fill mid-points by bisection (breadth first). Combined with Sobol points this
// assigns the best-distributed low dimensions to the coarse path structure
// that explains most of the payoff variance, sharply reducing the effective
// dimension of the integrand (Moskowitz & Caflisch 1996; Glasserman 2004 s.5.5).

#include <cmath>
#include <cstddef>
#include <deque>
#include <stdexcept>
#include <utility>
#include <vector>

namespace qm::pricing {

class BrownianBridge {
 public:
  /// times: strictly increasing, t_1 > 0 (W(0) = 0 implicitly).
  explicit BrownianBridge(std::vector<double> times) : t_(std::move(times)) {
    const std::size_t n = t_.size();
    if (n == 0) throw std::invalid_argument("BrownianBridge: empty grid");
    for (std::size_t i = 0; i < n; ++i)
      if (t_[i] <= (i ? t_[i - 1] : 0.0)) throw std::invalid_argument("BrownianBridge: non-increasing grid");
    steps_.reserve(n);
    steps_.push_back({static_cast<long>(n - 1), -1, -1, 0.0, 0.0, std::sqrt(t_[n - 1])});
    std::deque<std::pair<long, long>> q{{-1, static_cast<long>(n - 1)}};
    while (!q.empty()) {
      const auto [l, r] = q.front();
      q.pop_front();
      if (r - l < 2) continue;
      const long m = l + (r - l) / 2;
      const double tl = l < 0 ? 0.0 : t_[static_cast<std::size_t>(l)];
      const double tm = t_[static_cast<std::size_t>(m)], tr = t_[static_cast<std::size_t>(r)];
      steps_.push_back({m, l, r, (tr - tm) / (tr - tl), (tm - tl) / (tr - tl),
                        std::sqrt((tm - tl) * (tr - tm) / (tr - tl))});
      q.push_back({l, m});
      q.push_back({m, r});
    }
  }

  std::size_t size() const noexcept { return t_.size(); }
  const std::vector<double>& times() const noexcept { return t_; }

  /// z: n standard normals (z[0] most important). W: output Brownian path at t_i.
  void build(const double* z, double* W) const {
    for (std::size_t k = 0; k < steps_.size(); ++k) {
      const Step& s = steps_[k];
      const double wl = s.left < 0 ? 0.0 : W[s.left];
      const double wr = s.right < 0 ? 0.0 : W[s.right];
      W[s.idx] = s.wl * wl + s.wr * wr + s.sd * z[k];
    }
  }

 private:
  struct Step {
    long idx, left, right;
    double wl, wr, sd;
  };
  std::vector<double> t_;
  std::vector<Step> steps_;
};

}  // namespace qm::pricing
