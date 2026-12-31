#include "qm/app/arena_bot.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <exception>

namespace qm::app {

// ----------------------------------------------------------- calibration
ArenaBotModel calibrate_bot_model(const sim::MarketSimConfig& cfg, double seconds) {
  constexpr double kDt = 0.25, kHorizon = 5.0;
  sim::MarketSimulator sim(cfg);
  struct Tape final : sim::BookObserver {
    std::vector<lob::Trade> trades;
    void on_trade(const lob::Trade& t) override { trades.push_back(t); }
    void on_cancel(const lob::Order&, Qty) override {}
  } tape;
  sim.set_observer(&tape);

  strategy::FillIntensityEstimator est;
  signals::AlphaFeatures af;
  std::vector<signals::BookSample> samples;
  std::vector<lob::DepthSnapshot> snaps;
  std::vector<signals::AlphaFeatures::Vec> feats;
  const auto n = static_cast<std::size_t>(seconds / kDt);
  samples.reserve(n);
  snaps.reserve(n);
  feats.reserve(n);
  double var_acc = 0.0, last_mid = sim.book().mid();
  std::size_t var_n = 0;
  for (std::size_t i = 1; i <= n; ++i) {
    const double t = static_cast<double>(i) * kDt;
    while (sim.peek_next_time() <= t) {
      const double m = sim.book().mid();
      tape.trades.clear();
      sim.step();
      if (tape.trades.empty()) continue;
      double d = 0.0;
      for (const auto& tr : tape.trades) {
        d = std::max(d, tr.taker_side == Side::Buy ? static_cast<double>(tr.price) - m
                                                   : m - static_cast<double>(tr.price));
        af.on_trade(tr.taker_side, tr.qty, sim.now());
      }
      est.on_market_order(d);
    }
    sim.advance_to(t);
    const auto snap = lob::capture(sim.book(), t);
    af.on_book(snap);
    snaps.push_back(snap);
    feats.push_back(af.features(nullptr));  // f0 is filled in once the micro-price is fitted
    if (snap.two_sided())
      samples.push_back({snap.mid(), static_cast<double>(snap.bid_qty()), static_cast<double>(snap.ask_qty()),
                         static_cast<int>(snap.spread())});
    if (i % 4 == 0) {  // 1-second mid variance
      const double m = sim.book().mid();
      var_acc += (m - last_mid) * (m - last_mid);
      last_mid = m;
      ++var_n;
    }
  }
  est.add_time(seconds);

  ArenaBotModel model;
  if (const auto f = est.fit(); f.ok && f.k > 0.05 && f.k < 20.0) {
    model.A = f.A;
    model.k = f.k;
  }
  if (var_n > 0) model.sigma = std::max(0.05, std::sqrt(var_acc / static_cast<double>(var_n)));
  try {
    auto micro = std::make_shared<signals::MicropriceModel>(10, 2);
    micro->fit(samples);
    const auto lag = static_cast<std::size_t>(kHorizon / kDt);
    std::vector<signals::AlphaFeatures::Vec> X;
    std::vector<double> y;
    for (std::size_t i = 0; i + lag < snaps.size(); ++i) {
      if (!snaps[i].two_sided() || !snaps[i + lag].two_sided()) continue;
      auto f = feats[i];
      f[0] = micro->adjustment(snaps[i].imbalance(), static_cast<int>(snaps[i].spread()));
      X.push_back(f);
      y.push_back(snaps[i + lag].mid() - snaps[i].mid());
    }
    auto alpha = std::make_shared<signals::LinearAlpha>(micro, kHorizon);
    model.alpha_r2 = alpha->fit(X, y);
    model.micro = std::move(micro);
    model.alpha = std::move(alpha);
  } catch (const std::exception&) {
    // Too little data for the chain or the regression: the bot falls back to
    // quoting around the mid.
    model.micro.reset();
    model.alpha.reset();
  }
  return model;
}

// ------------------------------------------------------------------- bot
ArenaBot::ArenaBot(std::shared_ptr<const ArenaBotModel> model, ArenaBotParams params, OrderId first_id)
    : model_(std::move(model)), p_(params), next_id_(first_id), A_(model_->A), k_(model_->k) {
  p_.size = std::max<Qty>(1, p_.size);
  p_.decision_interval = std::max(1e-3, p_.decision_interval);
}

double ArenaBot::sigma() const noexcept { return vol_.samples() >= 30 ? vol_.sigma() : model_->sigma; }

void ArenaBot::on_trade(Side taker_side, Qty qty, double t) { features_.on_trade(taker_side, qty, t); }

void ArenaBot::on_aggressor(double depth) { intensity_.on_market_order(depth); }

ArenaBot::WorkingOrder* ArenaBot::find(OrderId id) noexcept {
  for (auto& o : orders_)
    if (o.id == id) return &o;
  return nullptr;
}

void ArenaBot::on_accepted(OrderId id) {
  if (WorkingOrder* o = find(id)) o->live = true;
}

void ArenaBot::on_fill(OrderId id, Side side, Qty qty, Qty leaves) {
  position_ += side_sign(side) * qty;
  if (WorkingOrder* o = find(id)) {
    o->leaves = leaves >= 0 ? leaves : std::max<Qty>(0, o->leaves - qty);
    if (o->leaves <= 0) on_done(id);
  }
}

void ArenaBot::on_done(OrderId id) {
  orders_.erase(std::remove_if(orders_.begin(), orders_.end(), [id](const WorkingOrder& o) { return o.id == id; }),
                orders_.end());
}

std::optional<Price> ArenaBot::working(Side s) const noexcept {
  for (const auto& o : orders_)
    if (o.side == s && o.live && !o.cancel_sent) return o.price;
  return std::nullopt;
}

void ArenaBot::manage(Side s, bool on, Price px, std::vector<Command>& out) {
  bool keep = false;
  for (auto& o : orders_) {
    if (o.side != s || o.cancel_sent) continue;
    if (on && !keep && std::llabs(o.price - px) <= p_.requote_tolerance) {
      keep = true;
    } else {
      o.cancel_sent = true;
      out.push_back({true, o.id, o.side, o.price, 0});
    }
  }
  if (on && !keep) {
    const OrderId id = next_id_++;
    orders_.push_back({id, s, px, p_.size, false, false});
    out.push_back({false, id, s, px, p_.size});
  }
}

void ArenaBot::decide(const lob::DepthSnapshot& book, double t, std::vector<Command>& out) {
  if (!started_) {
    started_ = true;
    last_t_ = last_vol_t_ = last_calib_ = t;
    vol_.update(book.mid(), 0.0);
  } else {
    intensity_.add_time(t - last_t_);
    last_t_ = t;
    if (t - last_vol_t_ >= 1.0 - 1e-9) {
      vol_.update(book.mid(), t - last_vol_t_);
      last_vol_t_ = t;
    }
    if (t - last_calib_ >= p_.recalib_interval && intensity_.elapsed() > 30.0) {
      const auto f = intensity_.fit();
      if (f.ok && f.k > 0.05 && f.k < 20.0 && std::isfinite(f.A) && f.A > 0) {
        A_ = f.A;
        k_ = f.k;
      }
      last_calib_ = t;
    }
  }
  features_.on_book(book);
  if (!book.two_sided()) return;  // keep what is working until the book is whole again

  const double mid = book.mid();
  double lean = 0.0;
  if (model_->alpha) lean = model_->alpha->predict(features_);
  else if (model_->micro) lean = model_->micro->adjustment(book.imbalance(), static_cast<int>(book.spread()));
  if (!std::isfinite(lean)) lean = 0.0;
  fair_ = mid + std::clamp(lean, -p_.alpha_cap, p_.alpha_cap);

  const double q = static_cast<double>(position_) / static_cast<double>(p_.size);
  const auto c = strategy::glft_coefficients(sigma(), p_.gamma, A_, k_);
  auto [db, da] = strategy::glft_offsets(q, c);
  if (!std::isfinite(db) || !std::isfinite(da)) db = da = 1.0;
  // A badly conditioned (sigma, A, k) can make the closed form explode; keep
  // the quotes within a sane distance of the fair value.
  db = std::clamp(db, -5.0, 20.0);
  da = std::clamp(da, -5.0, 20.0);
  Price bid = static_cast<Price>(std::floor(fair_ - db));
  Price ask = static_cast<Price>(std::ceil(fair_ + da));
  bid = std::min(bid, book.best_ask() - 1);
  ask = std::max(ask, book.best_bid() + 1);
  if (ask <= bid) ask = bid + 1;
  const bool bid_on = position_ + p_.size <= p_.max_inventory;
  const bool ask_on = position_ - p_.size >= -p_.max_inventory;
  manage(Side::Buy, bid_on, bid, out);
  manage(Side::Sell, ask_on, ask, out);
}

}  // namespace qm::app
