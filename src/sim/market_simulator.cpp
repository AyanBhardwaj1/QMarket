#include "qm/sim/market_simulator.hpp"

#include <algorithm>
#include <cmath>

namespace qm::sim {

HawkesParams MarketSimConfig::default_flow() {
  HawkesParams p;
  p.mu = {0.5, 0.5, 4.0, 4.0};
  constexpr double beta = 3.0;
  // Branching ratios n(i <- j): mean number of type-i children of a type-j event.
  //                     MB    MS    LB    LS
  const double n[4][4] = {{0.30, 0.05, 0.00, 0.05},   // MB: herding in buy flow
                          {0.05, 0.30, 0.05, 0.00},   // MS: herding in sell flow
                          {0.05, 0.40, 0.20, 0.05},   // LB: bid replenishment after sells
                          {0.40, 0.05, 0.05, 0.20}};  // LS: ask replenishment after buys
  p.alpha = math::Matrix(4, 4);
  p.beta = math::Matrix(4, 4, beta);
  for (std::size_t i = 0; i < 4; ++i)
    for (std::size_t j = 0; j < 4; ++j) p.alpha(i, j) = n[i][j] * beta;
  return p;
}

void SimBookHook::on_trade(const lob::Trade& t) {
  if (sim) sim->handle_trade(t);
}
void SimBookHook::on_cancel(const lob::Order& o, Qty q) {
  if (sim) sim->handle_cancel(o, q);
}

MarketSimulator::MarketSimulator(const MarketSimConfig& cfg)
    : cfg_(cfg),
      hook_{},
      book_(lob::BookConfig{cfg.initial_mid - static_cast<Price>(cfg.num_ticks / 2), cfg.num_ticks,
                            cfg.max_orders, true},
            &hook_),
      hawkes_(cfg.flow, cfg.seed ^ 0xA5A5A5A5DEADBEEFULL),
      rng_(cfg.seed),
      jump_rng_(cfg.seed ^ 0x6A09E667F3BCC909ULL) {
  hook_.sim = this;
  fundamental_ = static_cast<double>(cfg_.initial_mid);
  for (int l = 1; l <= cfg_.initial_levels; ++l) {
    place_limit(Side::Buy, cfg_.initial_mid - l, cfg_.initial_level_qty);
    place_limit(Side::Sell, cfg_.initial_mid + l, cfg_.initial_level_qty);
  }
  rearm(0.0);
  if (cfg_.jump_rate > 0) next_jump_ = jump_rng_.exponential(cfg_.jump_rate);
}

void MarketSimulator::handle_trade(const lob::Trade& t) {
  ++counters_.trades;
  counters_.volume += t.qty;
  if (observer_) observer_->on_trade(t);
}

void MarketSimulator::handle_cancel(const lob::Order& o, Qty q) {
  if (observer_) observer_->on_cancel(o, q);
}

void MarketSimulator::evolve_fundamental(double t) {
  const double dt = t - fundamental_t_;
  if (dt > 0) {
    fundamental_ += cfg_.fundamental_vol * std::sqrt(dt) * rng_.normal();
    fundamental_t_ = t;
  }
}

void MarketSimulator::rearm(double t) {
  const double n = static_cast<double>(live_.size());
  next_cancel_ = n > 0 ? t + rng_.exponential(cfg_.cancel_rate * n) : std::numeric_limits<double>::infinity();
  const double mis = std::fabs(fundamental_ - book_.mid()) - cfg_.informed_threshold;
  const double rate = cfg_.informed_intensity * std::max(0.0, mis);
  next_informed_ = rate > 0 ? t + rng_.exponential(rate) : std::numeric_limits<double>::infinity();
}

void MarketSimulator::on_external_event(double t) {
  if (t > now_) now_ = t;
  evolve_fundamental(now_);
  rearm(now_);
}

double MarketSimulator::peek_next_time() {
  return std::min({hawkes_.peek().t, next_cancel_, next_informed_, next_jump_});
}

Qty MarketSimulator::draw_size(double mean, double sigma) {
  const double x = std::exp(std::log(mean) - 0.5 * sigma * sigma + sigma * rng_.normal());
  return std::max<Qty>(1, std::llround(x));
}

Price MarketSimulator::draw_limit_price(Side s) {
  const Price fref = std::llround(fundamental_);
  const Price bid = book_.has_bid() ? book_.best_bid() : (book_.has_ask() ? book_.best_ask() - 1 : fref - 1);
  Price ask = book_.has_ask() ? book_.best_ask() : (book_.has_bid() ? book_.best_bid() + 1 : fref + 1);
  if (ask <= bid) ask = bid + 1;
  const Price spread = ask - bid;
  if (spread > 1 && rng_.uniform() < cfg_.inside_prob) {
    const Price off = 1 + static_cast<Price>(rng_.below(static_cast<std::uint64_t>(spread - 1)));
    return s == Side::Buy ? bid + off : ask - off;
  }
  const double u = rng_.uniform();
  const double raw = cfg_.depth_scale * (std::pow(u, -1.0 / cfg_.depth_tail) - 1.0);
  const auto d = static_cast<Price>(std::min<double>(cfg_.max_depth, std::floor(raw)));
  return s == Side::Buy ? bid - d : ask + d;
}

void MarketSimulator::place_limit(Side s, Price p, Qty q) {
  if (!book_.in_band(p)) return;
  const OrderId id = next_id_++;
  const auto r = book_.submit({id, s, lob::OrderType::Limit, p, q, 0, now_ns()});
  if (r.status == lob::Status::Resting) live_.push_back(id);
}

FlowEvent MarketSimulator::step() {
  const double th = hawkes_.peek().t;
  const double t = std::min({th, next_cancel_, next_informed_, next_jump_});
  now_ = t;
  evolve_fundamental(t);
  FlowEvent ev = FlowEvent::None;

  if (t == next_cancel_) {
    ev = FlowEvent::Cancel;
    if (!live_.empty()) {
      const auto k = static_cast<std::size_t>(rng_.below(live_.size()));
      const OrderId id = live_[k];
      live_[k] = live_.back();
      live_.pop_back();
      // Dead ids (already filled) are thinned out: a no-op keeps the per-order
      // cancellation hazard exactly equal to cancel_rate.
      if (book_.find(id)) book_.cancel(id);
      else ev = FlowEvent::None;
    }
  } else if (t == next_informed_) {
    ev = FlowEvent::Informed;
    const Side s = fundamental_ > book_.mid() ? Side::Buy : Side::Sell;
    Price limit = s == Side::Buy ? static_cast<Price>(std::floor(fundamental_))
                                 : static_cast<Price>(std::ceil(fundamental_));
    limit = std::clamp(limit, book_.min_price(), book_.max_price());
    book_.submit({next_id_++, s, lob::OrderType::IOC, limit, draw_size(cfg_.informed_size_mean, 0.5), 0,
                  now_ns()});
  } else if (t == next_jump_) {
    // News: the efficient price gaps; the book only learns of it through the
    // informed flow re-armed below at the new mispricing.
    ev = FlowEvent::Jump;
    const double size = jump_rng_.uniform(cfg_.jump_min, cfg_.jump_max);
    last_jump_ = jump_rng_.uniform() < 0.5 ? -size : size;
    fundamental_ += last_jump_;
    next_jump_ = t + jump_rng_.exponential(cfg_.jump_rate);
  } else {
    const HawkesEvent e = hawkes_.next();
    switch (e.type) {
      case 0:
        ev = FlowEvent::MarketBuy;
        book_.submit({next_id_++, Side::Buy, lob::OrderType::Market, 0,
                      draw_size(cfg_.market_size_mean, cfg_.market_size_sigma), 0, now_ns()});
        break;
      case 1:
        ev = FlowEvent::MarketSell;
        book_.submit({next_id_++, Side::Sell, lob::OrderType::Market, 0,
                      draw_size(cfg_.market_size_mean, cfg_.market_size_sigma), 0, now_ns()});
        break;
      case 2:
      default: {
        // The size is drawn before the price, in separate statements: the
        // order of evaluation of function arguments is unspecified, and
        // leaving both draws in one call made the event stream differ
        // between compilers for the same seed.
        const Side s = e.type == 2 ? Side::Buy : Side::Sell;
        ev = e.type == 2 ? FlowEvent::LimitBuy : FlowEvent::LimitSell;
        const Qty q = draw_size(cfg_.limit_size_mean, cfg_.limit_size_sigma);
        const Price p = draw_limit_price(s);
        place_limit(s, p, q);
        break;
      }
    }
  }
  ++counters_.events[static_cast<int>(ev)];
  rearm(t);
  return ev;
}

void MarketSimulator::advance_to(double t) {
  while (peek_next_time() <= t) step();
  if (t > now_) {
    now_ = t;
    evolve_fundamental(t);
  }
}

}  // namespace qm::sim
