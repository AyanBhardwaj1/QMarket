#include "qm/backtest/backtester.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace qm::backtest {

namespace {
constexpr double kInf = std::numeric_limits<double>::infinity();
Timestamp to_ns(double t) { return static_cast<Timestamp>(t * 1e9); }
}  // namespace

// ------------------------------------------------------------------ Context
double Context::now() const noexcept { return bt_->now_; }
double Context::tick_size() const noexcept { return bt_->sim_.config().tick_size; }

Qty Context::open_qty(Side s) const {
  Qty q = 0;
  for (const auto& [id, o] : orders_)
    if (o.side == s) q += o.leaves;
  return q;
}

OrderId Context::send(Side side, Price price, Qty qty, lob::OrderType type) {
  if (qty <= 0) return kInvalidOrder;
  const Qty projected = position_ + side_sign(side) * (open_qty(side) + qty);
  if (std::llabs(projected) > bt_->cfg_.max_position && std::llabs(projected) > std::llabs(position_))
    return kInvalidOrder;  // local pre-trade risk check
  const OrderId id = bt_->next_id_++;
  orders_.emplace(id, LocalOrder{id, side, price, qty, qty, type, LocalOrder::State::PendingNew});
  bt_->actions_.push_back({bt_->now_ + bt_->cfg_.order_latency, false, id, side, price, qty, type});
  ++bt_->orders_sent_;
  return id;
}

bool Context::cancel(OrderId id) {
  auto it = orders_.find(id);
  if (it == orders_.end() || it->second.state == LocalOrder::State::PendingCancel) return false;
  it->second.state = LocalOrder::State::PendingCancel;
  bt_->actions_.push_back({bt_->now_ + bt_->cfg_.order_latency, true, id, it->second.side, it->second.price, 0,
                           it->second.type});
  ++bt_->cancels_sent_;
  return true;
}

void Context::cancel_all() {
  std::vector<OrderId> ids;
  ids.reserve(orders_.size());
  for (const auto& [id, o] : orders_) ids.push_back(id);
  for (OrderId id : ids) cancel(id);
}

void Context::apply(const ExecReport& r) {
  auto it = orders_.find(r.id);
  switch (r.type) {
    case ExecType::New:
      if (it != orders_.end() && it->second.state == LocalOrder::State::PendingNew)
        it->second.state = LocalOrder::State::Live;
      break;
    case ExecType::Fill: {
      const int sg = side_sign(r.side);
      position_ += sg * r.qty;
      cash_ -= sg * static_cast<double>(r.price) * static_cast<double>(r.qty);
      cash_ += (r.maker ? bt_->cfg_.maker_rebate : -bt_->cfg_.taker_fee) * static_cast<double>(r.qty);
      if (it != orders_.end()) {
        it->second.leaves = r.leaves;
        if (r.leaves == 0) orders_.erase(it);
      }
      break;
    }
    case ExecType::Cancelled:
    case ExecType::Rejected:
      if (it != orders_.end()) orders_.erase(it);
      break;
    case ExecType::CancelRejected:
      if (it != orders_.end() && it->second.state == LocalOrder::State::PendingCancel)
        it->second.state = LocalOrder::State::Live;
      break;
  }
}

// --------------------------------------------------------------- Backtester
Backtester::Backtester(sim::MarketSimulator& sim, BacktestConfig cfg) : sim_(sim), cfg_(std::move(cfg)), ctx_(this) {}

void Backtester::enqueue(const ExecReport& r) { execs_.push_back({r.exch_time + cfg_.feed_latency, r}); }

void Backtester::on_trade(const lob::Trade& t) {
  tape_.push_back({now_, t.taker_id, t.taker_side, t.price, t.qty});
  const bool maker_us = t.maker_owner == kStrategyOwner;
  const bool taker_us = t.taker_owner == kStrategyOwner;
  if (!maker_us && !taker_us) return;
  const Side side = maker_us ? opposite(t.taker_side) : t.taker_side;
  const OrderId id = maker_us ? t.maker_id : t.taker_id;
  const int sg = side_sign(side);
  const double q = static_cast<double>(t.qty);
  pos_ += sg * t.qty;
  cash_ -= sg * static_cast<double>(t.price) * q;
  const double fee = maker_us ? -cfg_.maker_rebate * q : cfg_.taker_fee * q;
  cash_ -= fee;
  fees_ += fee;
  fills_.push_back({now_, side, t.price, t.qty, maker_us, last_capture_.mid()});
  Qty leaves = t.maker_leaves;
  if (!maker_us) {
    auto it = ctx_.orders_.find(id);
    leaves = 0;  // taker leaves are reconciled by the strategy from its own order record
    if (it != ctx_.orders_.end()) leaves = std::max<Qty>(0, it->second.leaves - taker_filled_so_far_ - t.qty);
    taker_filled_so_far_ += t.qty;
  }
  const ExecReport r{ExecType::Fill, id, side, t.price, t.qty, leaves, maker_us, now_};
  if (in_submit_) submit_buf_.push_back(r);
  else enqueue(r);
}

void Backtester::on_cancel(const lob::Order& o, Qty cancelled) {
  if (o.owner != kStrategyOwner) return;
  const ExecReport r{ExecType::Cancelled, o.id, o.side, o.price, cancelled, o.qty - cancelled, false, now_};
  if (in_submit_) submit_buf_.push_back(r);
  else enqueue(r);
}

void Backtester::process_action(const Action& a) {
  now_ = a.arrival;
  if (a.is_cancel) {
    if (!sim_.book().cancel(a.id))  // already filled: exchange rejects the cancel
      enqueue({ExecType::CancelRejected, a.id, a.side, a.price, 0, 0, false, now_});
  } else {
    in_submit_ = true;
    submit_buf_.clear();
    taker_filled_so_far_ = 0;
    const auto res =
        sim_.book().submit({a.id, a.side, a.type, a.price, a.qty, kStrategyOwner, to_ns(now_)});
    in_submit_ = false;
    if (res.status == lob::Status::Rejected) {
      enqueue({ExecType::Rejected, a.id, a.side, a.price, a.qty, 0, false, now_});
    } else {
      enqueue({ExecType::New, a.id, a.side, a.price, a.qty, a.qty, false, now_});
      for (const auto& r : submit_buf_) enqueue(r);
      if (res.status == lob::Status::Cancelled && a.qty > res.filled)
        enqueue({ExecType::Cancelled, a.id, a.side, a.price, a.qty - res.filled, 0, false, now_});
    }
  }
  sim_.on_external_event(now_);
}

void Backtester::capture_if_changed() {
  const DepthSnapshot s = lob::capture(sim_.book(), now_);
  if (!s.same_book(last_capture_)) {
    last_capture_ = s;
    snaps_.push_back(s);
    mid_path_.emplace_back(now_, s.mid());
  }
}

void Backtester::deliver_market_data() {
  // Use exactly the scheduler's arithmetic (t + latency <= now) so the due
  // snapshot is always consumed; conflate everything else that has matured.
  DepthSnapshot latest = snaps_.front();
  snaps_.pop_front();
  while (!snaps_.empty() && snaps_.front().t + cfg_.feed_latency <= now_) {
    latest = snaps_.front();
    snaps_.pop_front();
  }
  prints_buf_.clear();
  while (!tape_.empty() && tape_.front().t <= latest.t) {
    prints_buf_.push_back(tape_.front());
    tape_.pop_front();
  }
  ++md_updates_;
  strategy_->on_market_data(latest, prints_buf_, ctx_);
}

void Backtester::sample() {
  const double m = last_capture_.mid();
  const double scale = sim_.config().tick_size * cfg_.lot_size;
  times_.push_back(now_);
  pnl_.push_back((cash_ + static_cast<double>(pos_) * m) * scale);
  inv_.push_back(static_cast<double>(pos_));
  mids_.push_back(m * sim_.config().tick_size);
}

BacktestResult Backtester::run(Strategy& strategy) {
  strategy_ = &strategy;
  sim_.advance_to(cfg_.warmup);
  sim_.set_observer(this);
  now_ = sim_.now();
  last_capture_ = lob::capture(sim_.book(), now_);
  mid_path_.emplace_back(now_, last_capture_.mid());
  snaps_.push_back(last_capture_);
  const double t_end = now_ + cfg_.duration;
  double next_timer = now_ + cfg_.timer_interval;
  double next_sample = now_;
  strategy.on_start(ctx_);

  for (;;) {
    const double t_sim = sim_.peek_next_time();
    const double t_act = actions_.empty() ? kInf : actions_.front().arrival;
    const double t_exec = execs_.empty() ? kInf : execs_.front().deliver;
    const double t_md = snaps_.empty() ? kInf : snaps_.front().t + cfg_.feed_latency;
    const double t = std::min({t_sim, t_act, t_exec, t_md, next_timer, next_sample});
    if (t > t_end) break;
    if (t == next_sample) {
      now_ = t;
      sample();
      next_sample += cfg_.sample_interval;
    } else if (t == t_exec) {
      now_ = t;
      const ExecReport r = execs_.front().report;
      execs_.pop_front();
      ctx_.apply(r);
      strategy.on_exec(r, ctx_);
    } else if (t == t_md) {
      now_ = t;
      deliver_market_data();
    } else if (t == t_act) {
      const Action a = actions_.front();
      actions_.pop_front();
      process_action(a);
      capture_if_changed();
    } else if (t == next_timer) {
      now_ = t;
      strategy.on_timer(ctx_);
      next_timer += cfg_.timer_interval;
    } else {
      now_ = t_sim;
      sim_.step();
      capture_if_changed();
    }
  }
  now_ = t_end;
  sample();
  sim_.set_observer(nullptr);
  return finalize(strategy.name());
}

BacktestResult Backtester::finalize(const std::string& name) {
  BacktestResult r;
  r.strategy = name;
  r.times = times_;
  r.pnl = pnl_;
  r.inventory = inv_;
  r.mid = mids_;
  r.fills = fills_;
  const double scale = sim_.config().tick_size * cfg_.lot_size;
  r.final_pnl = pnl_.empty() ? 0.0 : pnl_.back();
  r.pnl_per_hour = r.final_pnl / (cfg_.duration / 3600.0);
  r.fees = fees_ * scale;

  if (pnl_.size() > 2) {
    // Sharpe from 1-minute PnL increments (inventory PnL is autocorrelated at
    // the 1s sampling scale, which would inflate a naive annualisation).
    const std::size_t stride = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(60.0 / cfg_.sample_interval)));
    std::vector<double> inc;
    double step = static_cast<double>(stride) * cfg_.sample_interval;
    for (std::size_t i = stride; i < pnl_.size(); i += stride) inc.push_back(pnl_[i] - pnl_[i - stride]);
    if (inc.size() < 3) {  // short run: fall back to raw sampling
      inc.clear();
      step = cfg_.sample_interval;
      for (std::size_t i = 1; i < pnl_.size(); ++i) inc.push_back(pnl_[i] - pnl_[i - 1]);
    }
    double m = 0, s2 = 0;
    for (double v : inc) m += v;
    m /= static_cast<double>(inc.size());
    for (double v : inc) s2 += (v - m) * (v - m);
    const double sd = std::sqrt(s2 / static_cast<double>(inc.size() - 1));
    const double per_year = 252.0 * 6.5 * 3600.0 / step;
    r.sharpe = sd > 0 ? m / sd * std::sqrt(per_year) : 0.0;
    double peak = pnl_[0];
    for (double v : pnl_) {
      peak = std::max(peak, v);
      r.max_drawdown = std::max(r.max_drawdown, peak - v);
    }
  }
  double inv_abs = 0;
  for (double v : inv_) {
    inv_abs += std::fabs(v);
    r.max_abs_inventory = std::max<Qty>(r.max_abs_inventory, static_cast<Qty>(std::fabs(v)));
  }
  r.mean_abs_inventory = inv_.empty() ? 0.0 : inv_abs / static_cast<double>(inv_.size());

  r.n_fills = fills_.size();
  double cap = 0, qsum = 0;
  for (const auto& f : fills_) {
    (f.maker ? r.n_maker : r.n_taker)++;
    r.volume += f.qty;
    cap += side_sign(f.side) * (f.mid - static_cast<double>(f.price)) * static_cast<double>(f.qty);
    qsum += static_cast<double>(f.qty);
  }
  r.spread_capture = qsum > 0 ? cap / qsum : 0.0;

  auto mid_at = [&](double t) {
    auto it = std::upper_bound(mid_path_.begin(), mid_path_.end(), t,
                               [](double x, const std::pair<double, double>& p) { return x < p.first; });
    if (it == mid_path_.begin()) return mid_path_.front().second;
    return std::prev(it)->second;
  };
  for (double h : cfg_.markout_horizons) {
    double acc = 0;
    for (const auto& f : fills_)
      acc += side_sign(f.side) * (mid_at(f.t + h) - static_cast<double>(f.price)) * static_cast<double>(f.qty);
    r.markouts.push_back(qsum > 0 ? acc / qsum : 0.0);
  }
  r.orders_sent = orders_sent_;
  r.cancels_sent = cancels_sent_;
  r.order_to_trade = static_cast<double>(orders_sent_) / static_cast<double>(std::max<std::size_t>(1, r.n_fills));
  r.md_updates = md_updates_;
  return r;
}

}  // namespace qm::backtest
