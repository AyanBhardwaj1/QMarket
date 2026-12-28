#pragma once
// Market-making strategies for the event-driven backtester.
//
//  QuotingStrategy   - shared quote management (cancel/replace with
//                      hysteresis, post-only, crossing guards), online
//                      volatility and fill-intensity calibration from the tape.
//  NaiveMaker        - join the touch on both sides, hard inventory limit.
//  AvellanedaStoikov - reservation-price market maker (2008).
//  GlftMaker         - Guéant-Lehalle-Fernandez-Tapia closed-form quotes with
//                      online (A, k, sigma) calibration around a pluggable fair
//                      value: mid, size-weighted mid, Stoikov micro-price, or a
//                      fitted linear short-horizon alpha (book + flow signals).

#include <memory>
#include <string>

#include "qm/backtest/backtester.hpp"
#include "qm/signals/alpha.hpp"
#include "qm/signals/microprice.hpp"
#include "qm/strategy/market_making.hpp"

namespace qm::strategy {

using backtest::Context;
using backtest::DepthSnapshot;
using backtest::TradePrint;

struct Quote {
  bool bid_on = false, ask_on = false;
  Price bid = 0, ask = 0;
  Qty bid_qty = 0, ask_qty = 0;
};

class QuotingStrategy : public backtest::Strategy {
 public:
  explicit QuotingStrategy(Price requote_tolerance = 0) : tol_(requote_tolerance) {}
  void on_market_data(const DepthSnapshot& book, const std::vector<TradePrint>& prints, Context& ctx) override;
  void on_timer(Context& ctx) override;

  const FillIntensityEstimator& intensity() const noexcept { return intensity_; }
  const EwmaVolatility& volatility() const noexcept { return vol_; }

 protected:
  virtual Quote quote(const DepthSnapshot& book, Context& ctx) = 0;
  /// sigma in ticks / sqrt(s) with a fallback until the estimator warms up.
  double sigma(double fallback = 1.0) const { return vol_.samples() >= 30 ? vol_.sigma() : fallback; }

 private:
  void observe(const DepthSnapshot& book, const std::vector<TradePrint>& prints);
  void manage_side(Side s, bool on, Price px, Qty qty, Context& ctx);

  Price tol_;
  EwmaVolatility vol_{120.0};
  FillIntensityEstimator intensity_;
  DepthSnapshot last_book_{};
  bool have_book_ = false;
  double last_md_t_ = 0.0, last_vol_t_ = 0.0;
};

class NaiveMaker final : public QuotingStrategy {
 public:
  NaiveMaker(Qty size, Qty max_inventory) : size_(size), max_inv_(max_inventory) {}
  std::string name() const override { return "Naive (join touch)"; }

 protected:
  Quote quote(const DepthSnapshot& book, Context& ctx) override;

 private:
  Qty size_, max_inv_;
};

struct ASParams {
  double gamma = 0.05;  // risk aversion (1 / (tick * quote-unit))
  double k = 0.8;       // fill-intensity decay (1/tick)
  double tau = 30.0;    // rolling horizon, seconds
  Qty size = 5;
  Qty max_inventory = 60;
};

class AvellanedaStoikovMaker final : public QuotingStrategy {
 public:
  explicit AvellanedaStoikovMaker(ASParams p) : p_(p) {}
  std::string name() const override { return "Avellaneda-Stoikov"; }

 protected:
  Quote quote(const DepthSnapshot& book, Context& ctx) override;

 private:
  ASParams p_;
};

enum class FairValue { Mid, WeightedMid, Microprice, Alpha };

struct GlftParams {
  double gamma = 0.05;
  double A = 1.0;            // initial fill intensity at the mid (1/s)
  double k = 0.8;            // initial decay (1/tick)
  bool calibrate = true;     // re-fit (A, k) from the tape every recalib_interval
  double recalib_interval = 60.0;
  Qty size = 5;
  Qty max_inventory = 60;
  FairValue fair = FairValue::Mid;
  std::shared_ptr<const signals::MicropriceModel> micro;  // required for Microprice
  std::shared_ptr<const signals::LinearAlpha> alpha;      // required for Alpha
  double alpha_cap = 2.0;                                 // |fair - mid| cap, ticks
};

class GlftMaker final : public QuotingStrategy {
 public:
  explicit GlftMaker(GlftParams p);
  std::string name() const override;
  double A() const noexcept { return A_; }
  double k() const noexcept { return k_; }
  void on_timer(Context& ctx) override;
  void on_market_data(const DepthSnapshot& book, const std::vector<TradePrint>& prints, Context& ctx) override;

 protected:
  Quote quote(const DepthSnapshot& book, Context& ctx) override;

 private:
  GlftParams p_;
  signals::AlphaFeatures features_;
  double A_, k_;
  double last_calib_ = 0.0;
};

}  // namespace qm::strategy
