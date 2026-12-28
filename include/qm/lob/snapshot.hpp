#pragma once
// Fixed-depth market-by-price snapshot (what a conflated L2 feed delivers).

#include <array>
#include <cstddef>

#include "qm/core/types.hpp"
#include "qm/lob/order_book.hpp"

namespace qm::lob {

struct BookLevel {
  Price price = kInvalidPrice;
  Qty qty = 0;
  bool operator==(const BookLevel&) const = default;
};

struct DepthSnapshot {
  static constexpr int kDepth = 5;
  double t = 0.0;  // capture time, seconds
  std::array<BookLevel, kDepth> bids{};
  std::array<BookLevel, kDepth> asks{};
  int n_bids = 0;
  int n_asks = 0;

  bool has_bid() const noexcept { return n_bids > 0; }
  bool has_ask() const noexcept { return n_asks > 0; }
  bool two_sided() const noexcept { return n_bids > 0 && n_asks > 0; }
  Price best_bid() const noexcept { return n_bids ? bids[0].price : kInvalidPrice; }
  Price best_ask() const noexcept { return n_asks ? asks[0].price : kInvalidPrice; }
  Qty bid_qty() const noexcept { return n_bids ? bids[0].qty : 0; }
  Qty ask_qty() const noexcept { return n_asks ? asks[0].qty : 0; }
  Price spread() const noexcept { return two_sided() ? asks[0].price - bids[0].price : kInvalidPrice; }
  double mid() const noexcept {
    if (two_sided()) return 0.5 * static_cast<double>(bids[0].price + asks[0].price);
    if (n_bids) return static_cast<double>(bids[0].price);
    if (n_asks) return static_cast<double>(asks[0].price);
    return 0.0;
  }
  /// Queue imbalance I = Qb / (Qb + Qa) in [0,1].
  double imbalance() const noexcept {
    const double b = static_cast<double>(bid_qty()), a = static_cast<double>(ask_qty());
    return a + b > 0 ? b / (a + b) : 0.5;
  }
  /// Size-weighted mid (a naive micro-price): leans toward the thinner side.
  double weighted_mid() const noexcept {
    if (!two_sided()) return mid();
    const double I = imbalance();
    return I * static_cast<double>(asks[0].price) + (1.0 - I) * static_cast<double>(bids[0].price);
  }
  /// Same levels and quantities (ignores the timestamp).
  bool same_book(const DepthSnapshot& o) const noexcept {
    return n_bids == o.n_bids && n_asks == o.n_asks && bids == o.bids && asks == o.asks;
  }
};

template <class Listener>
DepthSnapshot capture(const OrderBook<Listener>& book, double t) {
  DepthSnapshot s;
  s.t = t;
  book.for_each_level(Side::Buy, DepthSnapshot::kDepth, [&](Price p, Qty q, std::uint32_t) {
    s.bids[static_cast<std::size_t>(s.n_bids++)] = {p, q};
  });
  book.for_each_level(Side::Sell, DepthSnapshot::kDepth, [&](Price p, Qty q, std::uint32_t) {
    s.asks[static_cast<std::size_t>(s.n_asks++)] = {p, q};
  });
  return s;
}

}  // namespace qm::lob
