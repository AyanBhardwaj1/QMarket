#include "qm/strategy/makers.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_map>

namespace qm::strategy {

using backtest::LocalOrder;

// ---------------------------------------------------------- QuotingStrategy
void QuotingStrategy::observe(const DepthSnapshot& book, const std::vector<TradePrint>& prints) {
  if (have_book_) {
    intensity_.add_time(book.t - last_md_t_);
    if (!prints.empty() && last_book_.two_sided()) {
      // Aggregate fills per aggressor: the deepest price it reached vs the pre-trade mid.
      const double m = last_book_.mid();
      std::unordered_map<OrderId, double> depth;
      for (const auto& p : prints) {
        const double d = p.taker_side == Side::Buy ? static_cast<double>(p.price) - m
                                                   : m - static_cast<double>(p.price);
        auto [it, ins] = depth.emplace(p.taker_id, d);
        if (!ins) it->second = std::max(it->second, d);
      }
      for (const auto& [id, d] : depth) intensity_.on_market_order(d);
    }
  }
  last_book_ = book;
  last_md_t_ = book.t;
  have_book_ = true;
}

void QuotingStrategy::on_market_data(const DepthSnapshot& book, const std::vector<TradePrint>& prints, Context& ctx) {
  observe(book, prints);
  if (!book.two_sided()) return;
  Quote q = quote(book, ctx);
  // Post-only safety: never cross the (known) opposite touch.
  if (q.bid_on) q.bid = std::min(q.bid, book.best_ask() - 1);
  if (q.ask_on) q.ask = std::max(q.ask, book.best_bid() + 1);
  if (q.bid_on && q.ask_on && q.ask <= q.bid) q.ask = q.bid + 1;
  manage_side(Side::Buy, q.bid_on, q.bid, q.bid_qty, ctx);
  manage_side(Side::Sell, q.ask_on, q.ask, q.ask_qty, ctx);
}

void QuotingStrategy::on_timer(Context& ctx) {
  if (have_book_) {
    vol_.update(last_book_.mid(), ctx.now() - last_vol_t_);
    last_vol_t_ = ctx.now();
  }
}

void QuotingStrategy::manage_side(Side s, bool on, Price px, Qty qty, Context& ctx) {
  std::vector<OrderId> to_cancel;
  bool keep = false;
  for (const auto& [id, o] : ctx.orders()) {
    if (o.side != s || o.state == LocalOrder::State::PendingCancel) continue;
    if (on && !keep && std::llabs(o.price - px) <= tol_) keep = true;
    else to_cancel.push_back(id);
  }
  for (OrderId id : to_cancel) ctx.cancel(id);
  if (on && !keep && qty > 0) ctx.send(s, px, qty, lob::OrderType::PostOnly);
}

// --------------------------------------------------------------- NaiveMaker
Quote NaiveMaker::quote(const DepthSnapshot& book, Context& ctx) {
  Quote q;
  const Qty pos = ctx.position();
  q.bid_on = pos < max_inv_;
  q.ask_on = pos > -max_inv_;
  q.bid = book.best_bid();
  q.ask = book.best_ask();
  q.bid_qty = q.ask_qty = size_;
  return q;
}

// ------------------------------------------------------ Avellaneda-Stoikov
Quote AvellanedaStoikovMaker::quote(const DepthSnapshot& book, Context& ctx) {
  Quote q;
  const double inv = static_cast<double>(ctx.position()) / static_cast<double>(p_.size);
  const ASQuote a = avellaneda_stoikov(book.mid(), inv, sigma(), p_.gamma, p_.k, p_.tau);
  q.bid = static_cast<Price>(std::floor(a.bid));
  q.ask = static_cast<Price>(std::ceil(a.ask));
  q.bid_on = ctx.position() < p_.max_inventory;
  q.ask_on = ctx.position() > -p_.max_inventory;
  q.bid_qty = q.ask_qty = p_.size;
  return q;
}

// ---------------------------------------------------------------- GlftMaker
GlftMaker::GlftMaker(GlftParams p) : p_(std::move(p)), A_(p_.A), k_(p_.k) {
  if (p_.fair == FairValue::Microprice && (!p_.micro || !p_.micro->fitted()))
    throw std::invalid_argument("GlftMaker: micro-price fair value needs a fitted model");
  if (p_.fair == FairValue::Alpha && (!p_.alpha || !p_.alpha->fitted()))
    throw std::invalid_argument("GlftMaker: alpha fair value needs a fitted model");
}

void GlftMaker::on_market_data(const DepthSnapshot& book, const std::vector<TradePrint>& prints, Context& ctx) {
  for (const auto& p : prints) features_.on_trade(p.taker_side, p.qty, p.t);
  features_.on_book(book);
  QuotingStrategy::on_market_data(book, prints, ctx);
}

std::string GlftMaker::name() const {
  switch (p_.fair) {
    case FairValue::Mid: return "GLFT (mid)";
    case FairValue::WeightedMid: return "GLFT (weighted mid)";
    case FairValue::Microprice: return "GLFT (Stoikov micro-price)";
    case FairValue::Alpha: return "GLFT (linear alpha)";
  }
  return "GLFT";
}

void GlftMaker::on_timer(Context& ctx) {
  QuotingStrategy::on_timer(ctx);
  if (p_.calibrate && ctx.now() - last_calib_ >= p_.recalib_interval && intensity().elapsed() > 30.0) {
    const auto f = intensity().fit();
    if (f.ok && f.k > 0.05 && f.k < 20.0) {
      A_ = f.A;
      k_ = f.k;
    }
    last_calib_ = ctx.now();
  }
}

Quote GlftMaker::quote(const DepthSnapshot& book, Context& ctx) {
  Quote q;
  double fair = book.mid();
  if (p_.fair == FairValue::WeightedMid) fair = book.weighted_mid();
  else if (p_.fair == FairValue::Microprice)
    fair = p_.micro->microprice(book.mid(), book.imbalance(), static_cast<int>(book.spread()));
  else if (p_.fair == FairValue::Alpha)
    fair = book.mid() + std::clamp(p_.alpha->predict(features_), -p_.alpha_cap, p_.alpha_cap);
  const double inv = static_cast<double>(ctx.position()) / static_cast<double>(p_.size);
  const auto c = glft_coefficients(sigma(), p_.gamma, A_, k_);
  const auto [db, da] = glft_offsets(inv, c);
  q.bid = static_cast<Price>(std::floor(fair - db));
  q.ask = static_cast<Price>(std::ceil(fair + da));
  q.bid_on = ctx.position() < p_.max_inventory;
  q.ask_on = ctx.position() > -p_.max_inventory;
  q.bid_qty = q.ask_qty = p_.size;
  return q;
}

}  // namespace qm::strategy
