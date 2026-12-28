#include "qm/signals/microprice.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace qm::signals {

using math::Matrix;
using math::Vector;

MicropriceModel::MicropriceModel(int imbalance_buckets, int max_spread) : nb_(imbalance_buckets), ns_(max_spread) {
  if (nb_ < 2 || ns_ < 1) throw std::invalid_argument("MicropriceModel: bad grid");
}

int MicropriceModel::state(double imbalance, int spread) const {
  if (spread < 1 || spread > ns_) return -1;
  int b = static_cast<int>(std::floor(std::clamp(imbalance, 0.0, 1.0) * nb_));
  b = std::min(b, nb_ - 1);
  return (spread - 1) * nb_ + b;
}

void MicropriceModel::fit(const std::vector<BookSample>& samples) {
  const int n = nb_ * ns_;
  // Mid moves are measured in half ticks: K = {-2,-1,+1,+2} -> {-1,-0.5,+0.5,+1} ticks.
  constexpr int kMoves = 4;
  const double kvals[kMoves] = {-1.0, -0.5, 0.5, 1.0};
  Matrix Qc(static_cast<std::size_t>(n), static_cast<std::size_t>(n));
  Matrix Tc(static_cast<std::size_t>(n), static_cast<std::size_t>(n));
  Matrix Rc(static_cast<std::size_t>(n), kMoves);
  Vector tot(static_cast<std::size_t>(n), 0.0);
  used_ = 0;

  auto add = [&](int x, int y, double dm) {
    const auto xs = static_cast<std::size_t>(x), ys = static_cast<std::size_t>(y);
    tot[xs] += 1.0;
    if (std::fabs(dm) < 1e-9) {
      Qc(xs, ys) += 1.0;
      return;
    }
    const int h = static_cast<int>(std::lround(dm * 2.0));  // half ticks
    const int k = h == -2 ? 0 : h == -1 ? 1 : h == 1 ? 2 : 3;
    Rc(xs, static_cast<std::size_t>(k)) += 1.0;
    Tc(xs, ys) += 1.0;
  };

  for (std::size_t i = 0; i + 1 < samples.size(); ++i) {
    const auto& a = samples[i];
    const auto& b = samples[i + 1];
    const double dm = b.mid - a.mid;
    if (std::fabs(dm) > 1.0 + 1e-9) continue;
    const double ia = a.bid_qty + a.ask_qty > 0 ? a.bid_qty / (a.bid_qty + a.ask_qty) : 0.5;
    const double ib = b.bid_qty + b.ask_qty > 0 ? b.bid_qty / (b.bid_qty + b.ask_qty) : 0.5;
    const int x = state(ia, a.spread), y = state(ib, b.spread);
    if (x < 0 || y < 0) continue;
    // symmetrised twin: mirror imbalance, flip the mid move
    const int xm = state(1.0 - ia - 1e-12, a.spread), ym = state(1.0 - ib - 1e-12, b.spread);
    add(x, y, dm);
    add(xm, ym, -dm);
    ++used_;
  }
  if (used_ == 0) throw std::runtime_error("MicropriceModel: no usable transitions");

  const std::size_t N = static_cast<std::size_t>(n);
  Matrix IQ = Matrix::identity(N), T(N, N);
  Vector RK(N, 0.0);
  for (std::size_t x = 0; x < N; ++x) {
    if (tot[x] <= 0) continue;  // unvisited state: absorbing with zero adjustment
    for (std::size_t y = 0; y < N; ++y) {
      IQ(x, y) -= Qc(x, y) / tot[x];
      T(x, y) = Tc(x, y) / tot[x];
    }
    for (std::size_t k = 0; k < kMoves; ++k) RK[x] += Rc(x, k) / tot[x] * kvals[k];
  }
  // Tiny ridge keeps (1 - Q) invertible for states that almost never move.
  for (std::size_t x = 0; x < N; ++x) IQ(x, x) += 1e-12;
  const auto lu = math::lu_decompose(IQ);
  g1_ = lu.solve(RK);
  // B = (1 - Q)^{-1} T, applied column by column.
  Matrix B(N, N);
  for (std::size_t c = 0; c < N; ++c) {
    const Vector col = lu.solve(T.col(c));
    for (std::size_t r = 0; r < N; ++r) B(r, c) = col[r];
  }
  g_ = g1_;
  Vector term = g1_;
  terms_ = 1;
  for (; terms_ < 200; ++terms_) {
    term = B * term;
    double mx = 0.0;
    for (std::size_t i = 0; i < N; ++i) {
      g_[i] += term[i];
      mx = std::max(mx, std::fabs(term[i]));
    }
    if (mx < 1e-12) break;
  }
  fitted_ = true;
}

double MicropriceModel::adjustment(double imbalance, int spread) const {
  const int s = state(imbalance, spread);
  if (!fitted_ || s < 0) return 0.0;
  return g_[static_cast<std::size_t>(s)];
}

double MicropriceModel::first_order(double imbalance, int spread) const {
  const int s = state(imbalance, spread);
  if (!fitted_ || s < 0) return 0.0;
  return g1_[static_cast<std::size_t>(s)];
}

}  // namespace qm::signals
