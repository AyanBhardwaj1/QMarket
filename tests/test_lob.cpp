#include <algorithm>
#include <map>
#include <thread>
#include <vector>

#include "qm/core/latency.hpp"
#include "qm/core/object_pool.hpp"
#include "qm/core/rng.hpp"
#include "qm/core/spsc_ring.hpp"
#include "qm/lob/order_book.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::lob;

namespace {

struct Recorder {
  std::vector<Trade> trades;
  std::vector<std::pair<OrderId, Qty>> cancels;
  void on_trade(const Trade& t) { trades.push_back(t); }
  void on_rest(const Order&) {}
  void on_cancel(const Order& o, Qty q) { cancels.emplace_back(o.id, q); }
  void on_reject(const OrderRequest&, RejectReason) {}
};

OrderRequest lim(OrderId id, Side s, Price p, Qty q, std::uint32_t owner = 0) {
  return OrderRequest{id, s, OrderType::Limit, p, q, owner, static_cast<Timestamp>(id)};
}

}  // namespace

TEST_CASE("core/hier_bitset: next/prev across all three levels") {
  HierBitset b(200000);
  CHECK(!b.any());
  for (std::size_t i : {0ul, 63ul, 64ul, 4095ul, 4096ul, 70000ul, 199999ul}) b.set(i);
  CHECK_EQ(b.next_ge(0), 0ul);
  CHECK_EQ(b.next_ge(1), 63ul);
  CHECK_EQ(b.next_ge(65), 4095ul);
  CHECK_EQ(b.next_ge(4097), 70000ul);
  CHECK_EQ(b.next_ge(70001), 199999ul);
  CHECK_EQ(b.prev_le(199998), 70000ul);
  CHECK_EQ(b.prev_le(69999), 4096ul);
  CHECK_EQ(b.prev_le(4095), 4095ul);
  CHECK_EQ(b.prev_le(62), 0ul);
  b.clear(0);
  CHECK_EQ(b.prev_le(62), HierBitset::npos);
  b.clear(199999);
  CHECK_EQ(b.next_ge(70001), HierBitset::npos);
  // brute-force cross-check
  Rng rng(3);
  HierBitset c(5000);
  std::vector<bool> ref(5000, false);
  for (int k = 0; k < 20000; ++k) {
    const auto i = static_cast<std::size_t>(rng.below(5000));
    if (rng.bernoulli(0.5)) c.set(i), ref[i] = true;
    else c.clear(i), ref[i] = false;
    const auto q = static_cast<std::size_t>(rng.below(5000));
    std::size_t up = HierBitset::npos, dn = HierBitset::npos;
    for (std::size_t j = q; j < 5000; ++j)
      if (ref[j]) { up = j; break; }
    for (std::size_t j = q + 1; j-- > 0;)
      if (ref[j]) { dn = j; break; }
    REQUIRE(c.next_ge(q) == up);
    REQUIRE(c.prev_le(q) == dn);
  }
}

TEST_CASE("core/flat_id_map: insert/find/erase with backward shift") {
  FlatIdMap<int> m(1000);
  std::vector<int> vals(3000);
  Rng rng(11);
  std::map<OrderId, int*> ref;
  for (int k = 0; k < 100000; ++k) {
    const OrderId id = 1 + rng.below(1500);
    if (rng.bernoulli(0.55) && ref.size() < 1000) {
      const bool ok = m.insert(id, &vals[id]);
      CHECK_EQ(ok, ref.find(id) == ref.end());
      ref.emplace(id, &vals[id]);
    } else {
      CHECK_EQ(m.erase(id), ref.erase(id) == 1);
    }
    if (k % 97 == 0) {
      for (auto& [key, v] : ref) REQUIRE(m.find(key) == v);
      REQUIRE(m.size() == ref.size());
    }
  }
}

TEST_CASE("core/object_pool and spsc ring") {
  ObjectPool<std::pair<int, double>> pool(4);
  auto* a = pool.acquire(1, 2.0);
  auto* b = pool.acquire(2, 3.0);
  CHECK_EQ(pool.live(), 2ul);
  pool.release(a);
  auto* c = pool.acquire(3, 4.0);
  CHECK(c == a);  // LIFO reuse keeps the hot slot in cache
  CHECK(pool.acquire(0, 0.0) && pool.acquire(0, 0.0));
  CHECK(pool.acquire(0, 0.0) == nullptr);
  (void)b;

  SpscRing<std::uint64_t> ring(1024);
  constexpr std::uint64_t N = 2'000'000;
  std::thread producer([&] {
    for (std::uint64_t i = 1; i <= N; ++i)
      while (!ring.push(i)) {
      }
  });
  std::uint64_t expect = 1, sum = 0;
  while (expect <= N) {
    if (auto v = ring.pop()) {
      if (*v != expect) break;
      sum += *v;
      ++expect;
    }
  }
  producer.join();
  CHECK_EQ(expect, N + 1);
  CHECK_EQ(sum, N * (N + 1) / 2);
}

TEST_CASE("core/latency_histogram: percentiles within bucket precision") {
  LatencyHistogram h;
  for (std::uint64_t v = 1; v <= 100000; ++v) h.record(v);
  CHECK_REL(static_cast<double>(h.percentile(0.5)), 50000.0, 0.02);
  CHECK_REL(static_cast<double>(h.percentile(0.99)), 99000.0, 0.02);
  CHECK_EQ(h.max(), 100000ul);
  CHECK_NEAR(h.mean(), 50000.5, 1e-9);
}

TEST_CASE("lob: price-time priority and partial fills") {
  Recorder rec;
  OrderBook<Recorder> book({0, 1000, 1000, true}, &rec);
  CHECK(book.submit(lim(1, Side::Sell, 101, 5)).status == Status::Resting);
  CHECK(book.submit(lim(2, Side::Sell, 101, 7)).status == Status::Resting);
  CHECK(book.submit(lim(3, Side::Sell, 102, 4)).status == Status::Resting);
  CHECK(book.submit(lim(4, Side::Buy, 99, 3)).status == Status::Resting);
  CHECK_EQ(book.best_ask(), 101);
  CHECK_EQ(book.best_bid(), 99);
  CHECK_EQ(book.depth(Side::Sell, 101), 12);
  CHECK_EQ(book.queue_ahead(2), 5);

  auto r = book.submit(lim(5, Side::Buy, 102, 14));
  CHECK(r.status == Status::Filled);
  REQUIRE(rec.trades.size() == 3u);
  CHECK_EQ(rec.trades[0].maker_id, 1ul);  // FIFO: order 1 before order 2
  CHECK_EQ(rec.trades[0].qty, 5);
  CHECK_EQ(rec.trades[1].maker_id, 2ul);
  CHECK_EQ(rec.trades[1].qty, 7);
  CHECK_EQ(rec.trades[2].maker_id, 3ul);
  CHECK_EQ(rec.trades[2].price, 102);
  CHECK_EQ(rec.trades[2].qty, 2);
  CHECK_EQ(rec.trades[2].maker_leaves, 2);
  CHECK_EQ(book.best_ask(), 102);
  CHECK_EQ(book.best_ask_qty(), 2);
}

TEST_CASE("lob: order types IOC / FOK / Market / PostOnly") {
  OrderBook<> book({0, 1000, 1000, true});
  book.submit(lim(1, Side::Sell, 100, 5));
  book.submit(lim(2, Side::Sell, 101, 5));
  // PostOnly that would cross is rejected
  auto po = book.submit({3, Side::Buy, OrderType::PostOnly, 100, 1, 0, 0});
  CHECK(po.status == Status::Rejected);
  CHECK(po.reason == RejectReason::WouldCross);
  // FOK for more than available within limit -> killed, book untouched
  auto fok = book.submit({4, Side::Buy, OrderType::FOK, 100, 6, 0, 0});
  CHECK(fok.status == Status::Cancelled);
  CHECK_EQ(book.depth(Side::Sell, 100), 5);
  // FOK that fits -> filled across two levels
  auto fok2 = book.submit({5, Side::Buy, OrderType::FOK, 101, 6, 0, 0});
  CHECK(fok2.status == Status::Filled);
  CHECK_EQ(book.best_ask(), 101);
  CHECK_EQ(book.best_ask_qty(), 4);
  // IOC remainder cancelled, nothing rests
  auto ioc = book.submit({6, Side::Buy, OrderType::IOC, 101, 10, 0, 0});
  CHECK(ioc.status == Status::Cancelled);
  CHECK_EQ(ioc.filled, 4);
  CHECK(!book.has_ask());
  CHECK(!book.has_bid());
  // Market sweeps whatever exists
  book.submit(lim(7, Side::Buy, 90, 3));
  book.submit(lim(8, Side::Buy, 80, 3));
  auto mkt = book.submit({9, Side::Sell, OrderType::Market, 0, 5, 0, 0});
  CHECK_EQ(mkt.filled, 5);
  CHECK_EQ(book.best_bid(), 80);
  CHECK_EQ(book.best_bid_qty(), 1);
}

TEST_CASE("lob: cancel, reduce keeps priority, self-trade prevention") {
  Recorder rec;
  OrderBook<Recorder> book({0, 1000, 1000, true}, &rec);
  book.submit(lim(1, Side::Buy, 50, 10, 7));
  book.submit(lim(2, Side::Buy, 50, 10, 8));
  CHECK(book.reduce(1, 4));
  CHECK_EQ(book.depth(Side::Buy, 50), 14);
  CHECK_EQ(book.queue_ahead(2), 4);  // order 1 still first
  // Owner 7 sells into its own bid: STP cancels resting order 1, trades with 2
  auto r = book.submit(lim(3, Side::Sell, 50, 6, 7));
  CHECK(r.status == Status::Filled);
  REQUIRE(rec.trades.size() == 1u);
  CHECK_EQ(rec.trades[0].maker_id, 2ul);
  CHECK(book.find(1) == nullptr);
  CHECK(book.cancel(2));
  CHECK(!book.cancel(2));
  CHECK(!book.has_bid());
  CHECK_EQ(book.order_count(), 0ul);
  CHECK(book.submit(lim(4, Side::Buy, 5000, 1)).reason == RejectReason::OutOfBand);
}

// --------------------------------------------------------------------------
// Differential test: random order flow vs. a brute-force reference matcher.
// --------------------------------------------------------------------------
namespace {
struct RefOrder {
  OrderId id;
  Side side;
  Price price;
  Qty qty;
  std::uint64_t seq;
};
struct RefBook {
  std::vector<RefOrder> orders;
  std::uint64_t seq = 0;
  std::vector<std::tuple<OrderId, OrderId, Price, Qty>> trades;

  void submit(OrderId id, Side s, Price p, Qty q, bool rest) {
    for (;;) {
      if (q == 0) break;
      // best opposite order by price then seq
      int best = -1;
      for (int i = 0; i < static_cast<int>(orders.size()); ++i) {
        const auto& o = orders[static_cast<std::size_t>(i)];
        if (o.side == s) continue;
        const bool ok = s == Side::Buy ? o.price <= p : o.price >= p;
        if (!ok) continue;
        if (best < 0) { best = i; continue; }
        const auto& b = orders[static_cast<std::size_t>(best)];
        const bool better = s == Side::Buy ? (o.price < b.price || (o.price == b.price && o.seq < b.seq))
                                           : (o.price > b.price || (o.price == b.price && o.seq < b.seq));
        if (better) best = i;
      }
      if (best < 0) break;
      auto& m = orders[static_cast<std::size_t>(best)];
      const Qty f = std::min(q, m.qty);
      trades.emplace_back(m.id, id, m.price, f);
      m.qty -= f;
      q -= f;
      if (m.qty == 0) orders.erase(orders.begin() + best);
    }
    if (q > 0 && rest) orders.push_back({id, s, p, q, seq++});
  }
  bool cancel(OrderId id) {
    for (auto it = orders.begin(); it != orders.end(); ++it)
      if (it->id == id) { orders.erase(it); return true; }
    return false;
  }
  Qty depth(Side s, Price p) const {
    Qty d = 0;
    for (auto& o : orders) if (o.side == s && o.price == p) d += o.qty;
    return d;
  }
};
}  // namespace

TEST_CASE("lob: randomized differential test vs reference matcher") {
  Recorder rec;
  OrderBook<Recorder> book({900, 200, 10000, false}, &rec);
  RefBook ref;
  Rng rng(2024);
  std::vector<OrderId> ids;
  OrderId next = 1;
  for (int step = 0; step < 20000; ++step) {
    const double u = rng.uniform();
    if (u < 0.6 || ids.empty()) {
      const Side s = rng.bernoulli(0.5) ? Side::Buy : Side::Sell;
      const Price p = 1000 + static_cast<Price>(rng.below(21)) - 10;
      const Qty q = 1 + static_cast<Qty>(rng.below(9));
      const bool ioc = rng.bernoulli(0.15);
      const OrderId id = next++;
      book.submit({id, s, ioc ? OrderType::IOC : OrderType::Limit, p, q, 0, 0});
      ref.submit(id, s, p, q, !ioc);
      if (!ioc) ids.push_back(id);
    } else {
      const std::size_t k = static_cast<std::size_t>(rng.below(ids.size()));
      const OrderId id = ids[k];
      ids[k] = ids.back();
      ids.pop_back();
      CHECK_EQ(book.cancel(id), ref.cancel(id));
    }
    if (step % 50 == 0) {
      for (Price p = 985; p <= 1015; ++p) {
        REQUIRE(book.depth(Side::Buy, p) == ref.depth(Side::Buy, p));
        REQUIRE(book.depth(Side::Sell, p) == ref.depth(Side::Sell, p));
      }
    }
  }
  REQUIRE(rec.trades.size() == ref.trades.size());
  for (std::size_t i = 0; i < ref.trades.size(); ++i) {
    const auto& [mk, tk, p, q] = ref.trades[i];
    REQUIRE(rec.trades[i].maker_id == mk);
    REQUIRE(rec.trades[i].taker_id == tk);
    REQUIRE(rec.trades[i].price == p);
    REQUIRE(rec.trades[i].qty == q);
  }
  CHECK(book.order_count() == ref.orders.size());
  CHECK(!book.has_bid() || !book.has_ask() || book.best_bid() < book.best_ask());
}
