#pragma once
// Short-horizon price-prediction features and a linear alpha model, in the
// spirit of Cartea, Donnelly & Jaimungal (2018), "Enhancing trading
// strategies with order book signals", and Kolm, Turiel & Westray (2023).
//
// The same AlphaFeatures object is used for in-sample fitting and live
// quoting, so features are computed identically in research and trading.
//
// Features (all in ticks or normalised units):
//   f0 = Stoikov micro-price adjustment g*(I, S)
//   f1 = exponentially-decayed signed aggressor volume (continuous-time EWMA)
//   f2 = depth imbalance over the top-5 levels, (Qb - Qa) / (Qb + Qa)
// Target: mid(t + h) - mid(t).

#include <array>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <vector>

#include "qm/lob/snapshot.hpp"
#include "qm/math/linalg.hpp"
#include "qm/signals/microprice.hpp"

namespace qm::signals {

class AlphaFeatures {
 public:
  static constexpr std::size_t kN = 3;
  using Vec = std::array<double, kN>;

  explicit AlphaFeatures(double flow_halflife = 2.0) : tau_(flow_halflife / std::log(2.0)) {}

  void on_trade(Side taker_side, Qty qty, double t) {
    decay_to(t);
    flow_ += side_sign(taker_side) * static_cast<double>(qty);
  }
  void on_book(const lob::DepthSnapshot& b) {
    decay_to(b.t);
    book_ = b;
  }

  Vec features(const MicropriceModel* mp) const {
    Vec f{};
    if (!book_.two_sided()) return f;
    f[0] = mp ? mp->adjustment(book_.imbalance(), static_cast<int>(book_.spread())) : 0.0;
    f[1] = flow_ / 10.0;
    double qb = 0, qa = 0;
    for (int i = 0; i < book_.n_bids; ++i) qb += static_cast<double>(book_.bids[static_cast<std::size_t>(i)].qty);
    for (int i = 0; i < book_.n_asks; ++i) qa += static_cast<double>(book_.asks[static_cast<std::size_t>(i)].qty);
    f[2] = qa + qb > 0 ? (qb - qa) / (qa + qb) : 0.0;
    return f;
  }
  const lob::DepthSnapshot& book() const noexcept { return book_; }

 private:
  void decay_to(double t) {
    if (t > t_) {
      flow_ *= std::exp(-(t - t_) / tau_);
      t_ = t;
    }
  }
  double tau_;
  double flow_ = 0.0, t_ = 0.0;
  lob::DepthSnapshot book_{};
};

/// alpha = b0 + b . f  (ticks of expected mid change over the fitted horizon)
class LinearAlpha {
 public:
  LinearAlpha() = default;
  LinearAlpha(std::shared_ptr<const MicropriceModel> mp, double horizon) : mp_(std::move(mp)), horizon_(horizon) {}

  /// OLS fit on (features, future mid change) pairs; returns in-sample R^2.
  double fit(const std::vector<AlphaFeatures::Vec>& X, const std::vector<double>& y) {
    if (X.size() != y.size() || X.size() < 10) throw std::invalid_argument("LinearAlpha::fit: bad sample");
    math::Matrix D(X.size(), AlphaFeatures::kN + 1);
    for (std::size_t i = 0; i < X.size(); ++i) {
      D(i, 0) = 1.0;
      for (std::size_t j = 0; j < AlphaFeatures::kN; ++j) D(i, j + 1) = X[i][j];
    }
    const auto b = math::lstsq(D, y);
    for (std::size_t j = 0; j <= AlphaFeatures::kN; ++j) beta_[j] = b[j];
    double ss = 0, st = 0, my = 0;
    for (double v : y) my += v;
    my /= static_cast<double>(y.size());
    for (std::size_t i = 0; i < y.size(); ++i) {
      const double e = y[i] - predict(X[i]);
      ss += e * e;
      st += (y[i] - my) * (y[i] - my);
    }
    fitted_ = true;
    r2_ = st > 0 ? 1.0 - ss / st : 0.0;
    return r2_;
  }

  double predict(const AlphaFeatures::Vec& f) const {
    double a = beta_[0];
    for (std::size_t j = 0; j < AlphaFeatures::kN; ++j) a += beta_[j + 1] * f[j];
    return a;
  }
  double predict(const AlphaFeatures& af) const { return predict(af.features(mp_.get())); }

  bool fitted() const noexcept { return fitted_; }
  double r2() const noexcept { return r2_; }
  double horizon() const noexcept { return horizon_; }
  const std::array<double, AlphaFeatures::kN + 1>& coefficients() const noexcept { return beta_; }
  const MicropriceModel* micro() const noexcept { return mp_.get(); }

 private:
  std::shared_ptr<const MicropriceModel> mp_;
  double horizon_ = 5.0;
  std::array<double, AlphaFeatures::kN + 1> beta_{};
  bool fitted_ = false;
  double r2_ = 0.0;
};

}  // namespace qm::signals
