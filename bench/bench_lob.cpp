// Matching-engine and infrastructure micro-benchmarks.
//
//  1. Order book: per-operation latency distribution (add / cancel / aggressive
//     match) under a realistic steady-state workload, plus raw throughput.
//  2. SPSC ring: cross-thread message throughput and one-way latency.
//  3. Simulator: end-to-end Hawkes-driven events per second.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "qm/core/latency.hpp"
#include "qm/core/rng.hpp"
#include "qm/core/spsc_ring.hpp"
#include "qm/lob/order_book.hpp"
#include "qm/sim/market_simulator.hpp"

using namespace qm;
using namespace qm::lob;

namespace {

__extension__ using u128 = unsigned __int128;

inline std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void bench_book() {
  constexpr int kOps = 3'000'000;
  OrderBook<> book({0, 1 << 16, 1 << 20, false});
  Rng rng(1);
  std::vector<OrderId> live;
  live.reserve(1 << 20);
  OrderId next = 1;
  const Price mid = 1 << 15;
  // seed a deep book
  for (int i = 0; i < 20000; ++i) {
    const Side s = (i & 1) ? Side::Buy : Side::Sell;
    const Price p = s == Side::Buy ? mid - 1 - static_cast<Price>(rng.below(50)) : mid + 1 + static_cast<Price>(rng.below(50));
    book.submit({next, s, OrderType::Limit, p, 1 + static_cast<Qty>(rng.below(10)), 0, 0});
    live.push_back(next++);
  }
  LatencyHistogram h_add, h_cancel, h_match;
  // pre-generate the workload so RNG cost is not timed
  struct Op {
    int kind;
    Side s;
    Price p;
    Qty q;
    std::uint64_t r;
  };
  std::vector<Op> ops(kOps);
  for (auto& op : ops) {
    const double u = rng.uniform();
    op.kind = u < 0.50 ? 0 : (u < 0.90 ? 1 : 2);
    op.s = rng.bernoulli(0.5) ? Side::Buy : Side::Sell;
    op.p = static_cast<Price>(rng.below(50));
    op.q = 1 + static_cast<Qty>(rng.below(10));
    op.r = rng.next();
  }
  const auto t0 = now_ns();
  for (const auto& op : ops) {
    if (op.kind == 0 || live.empty()) {  // passive add
      const Price bb = book.has_bid() ? book.best_bid() : mid - 1;
      const Price ba = book.has_ask() ? book.best_ask() : mid + 1;
      const Price p = op.s == Side::Buy ? std::min(ba - 1, bb - op.p + 2) : std::max(bb + 1, ba + op.p - 2);
      const auto s = now_ns();
      book.submit({next, op.s, OrderType::Limit, p, op.q, 0, 0});
      h_add.record(now_ns() - s);
      live.push_back(next++);
    } else if (op.kind == 1) {  // cancel random
      const auto k = static_cast<std::size_t>((static_cast<u128>(op.r) * live.size()) >> 64);
      const OrderId id = live[k];
      live[k] = live.back();
      live.pop_back();
      const auto s = now_ns();
      book.cancel(id);
      h_cancel.record(now_ns() - s);
    } else {  // aggressive IOC
      const auto s = now_ns();
      book.submit({next++, op.s, OrderType::IOC, op.s == Side::Buy ? (1 << 16) - 1 : 0, op.q, 0, 0});
      h_match.record(now_ns() - s);
    }
  }
  const double secs = static_cast<double>(now_ns() - t0) * 1e-9;
  std::printf("Order book (%d ops: 50%% add, 40%% cancel, 10%% IOC; %zu resting at end)\n", kOps, book.order_count());
  std::printf("  add    : %s\n", h_add.summary().c_str());
  std::printf("  cancel : %s\n", h_cancel.summary().c_str());
  std::printf("  match  : %s\n", h_match.summary().c_str());
  std::printf("  (timer overhead included: ~%d ns per sample)\n", [] {
    std::uint64_t best = ~0ull;
    for (int i = 0; i < 1000; ++i) {
      const auto a = now_ns();
      best = std::min(best, now_ns() - a);
    }
    return static_cast<int>(best);
  }());

  // untimed-loop throughput
  OrderBook<> b2({0, 1 << 16, 1 << 20, false});
  std::vector<OrderId> l2;
  l2.reserve(1 << 20);
  next = 1;
  const auto t1 = now_ns();
  for (const auto& op : ops) {
    if (op.kind == 0 || l2.empty()) {
      const Price bb = b2.has_bid() ? b2.best_bid() : mid - 1;
      const Price ba = b2.has_ask() ? b2.best_ask() : mid + 1;
      const Price p = op.s == Side::Buy ? std::min(ba - 1, bb - op.p + 2) : std::max(bb + 1, ba + op.p - 2);
      b2.submit({next, op.s, OrderType::Limit, p, op.q, 0, 0});
      l2.push_back(next++);
    } else if (op.kind == 1) {
      const auto k = static_cast<std::size_t>((static_cast<u128>(op.r) * l2.size()) >> 64);
      b2.cancel(l2[k]);
      l2[k] = l2.back();
      l2.pop_back();
    } else {
      b2.submit({next++, op.s, OrderType::IOC, op.s == Side::Buy ? (1 << 16) - 1 : 0, op.q, 0, 0});
    }
  }
  const double s2 = static_cast<double>(now_ns() - t1) * 1e-9;
  std::printf("  throughput: %.1f M ops/s (untimed loop), %.1f M ops/s (with per-op timing)\n\n", kOps / s2 / 1e6,
              kOps / secs / 1e6);
}

void bench_spsc() {
  constexpr std::uint64_t N = 20'000'000;
  SpscRing<std::uint64_t> ring(1 << 14);
  const auto t0 = now_ns();
  std::thread prod([&] {
    for (std::uint64_t i = 0; i < N; ++i)
      while (!ring.push(i)) {
      }
  });
  std::uint64_t got = 0, sum = 0;
  while (got < N)
    if (auto v = ring.pop()) {
      sum += *v;
      ++got;
    }
  prod.join();
  const double secs = static_cast<double>(now_ns() - t0) * 1e-9;
  std::printf("SPSC ring: %.1f M msgs/s cross-thread (checksum %s)\n", N / secs / 1e6,
              sum == N * (N - 1) / 2 ? "ok" : "BAD");

  // one-way latency: producer stamps, consumer measures (same clock)
  SpscRing<std::uint64_t> r2(1 << 10);
  LatencyHistogram h;
  std::atomic<bool> done{false};
  std::thread cons([&] {
    std::uint64_t n = 0;
    while (n < 200000)
      if (auto v = r2.pop()) {
        h.record(now_ns() - *v);
        ++n;
      }
    done = true;
  });
  for (int i = 0; i < 200000; ++i) {
    while (!r2.push(now_ns())) {
    }
    const auto spin = now_ns() + 200;  // pace the producer so we measure latency, not queueing
    while (now_ns() < spin) {
    }
  }
  cons.join();
  std::printf("SPSC one-way latency: %s\n\n", h.summary().c_str());
}

void bench_sim() {
  sim::MarketSimConfig cfg;
  cfg.seed = 3;
  sim::MarketSimulator s(cfg);
  Stopwatch sw;
  std::uint64_t n = 0;
  while (s.now() < 4 * 3600.0) {
    s.step();
    ++n;
  }
  std::printf("Simulator: %llu events (4 simulated hours) in %.3fs -> %.2f M events/s, %.0fx real time\n",
              static_cast<unsigned long long>(n), sw.elapsed_s(), static_cast<double>(n) / sw.elapsed_s() / 1e6,
              4 * 3600.0 / sw.elapsed_s());
}

}  // namespace

int main() {
  bench_book();
  bench_spsc();
  bench_sim();
  return 0;
}
