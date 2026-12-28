#include "qm/strategy/market_making.hpp"

#include <stdexcept>

namespace qm::strategy {

FillIntensityEstimator::FillIntensityEstimator(std::vector<double> grid) : grid_(std::move(grid)), counts_(grid_.size(), 0.0) {
  if (grid_.size() < 2) throw std::invalid_argument("FillIntensityEstimator: need >= 2 grid points");
}

void FillIntensityEstimator::on_market_order(double depth) {
  for (std::size_t i = 0; i < grid_.size(); ++i)
    if (depth >= grid_[i] - 1e-12) counts_[i] += 1.0;
}

FillIntensityEstimator::Fit FillIntensityEstimator::fit(double min_count) const {
  Fit f;
  if (elapsed_ <= 0) return f;
  // Weighted LS of y = log(lambda) on x = depth; Poisson counts -> weight ~ count.
  double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0;
  int used = 0;
  for (std::size_t i = 0; i < grid_.size(); ++i) {
    if (counts_[i] < min_count) continue;
    const double w = counts_[i];
    const double x = grid_[i], y = std::log(counts_[i] / elapsed_);
    sw += w, sx += w * x, sy += w * y, sxx += w * x * x, sxy += w * x * y, syy += w * y * y;
    ++used;
  }
  if (used < 2) return f;
  const double mx = sx / sw, my = sy / sw;
  const double vx = sxx / sw - mx * mx, vy = syy / sw - my * my, cxy = sxy / sw - mx * my;
  if (vx <= 0) return f;
  const double slope = cxy / vx;
  f.k = -slope;
  f.A = std::exp(my - slope * mx);
  f.r2 = vy > 0 ? cxy * cxy / (vx * vy) : 1.0;
  f.ok = f.k > 0 && std::isfinite(f.A);
  return f;
}

}  // namespace qm::strategy
