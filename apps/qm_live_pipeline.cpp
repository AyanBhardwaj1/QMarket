// Production-style threaded pipeline with lock-free hand-offs:
//
//   [feed thread]  simulator -> L2 snapshots --SPSC-->  [strategy thread]
//   GLFT quoting on the micro-structure state  --SPSC-->  [gateway thread]
//
// The gateway timestamps every order intent against the wall-clock stamp of
// the market-data event that caused it, giving an internal tick-to-trade
// latency distribution (queueing + decision + two cross-core hand-offs).
//
// Usage: qm_live_pipeline [events=2000000]

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "qm/core/latency.hpp"
#include "qm/core/spsc_ring.hpp"
#include "qm/lob/snapshot.hpp"
#include "qm/sim/market_simulator.hpp"
#include "qm/strategy/market_making.hpp"

using namespace qm;

namespace {

inline std::uint64_t wall_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

struct MdEvent {
  std::uint64_t stamp;  // wall clock at publication
  lob::DepthSnapshot snap;
  bool last;
};

struct OrderIntent {
  std::uint64_t md_stamp;
  Side side;
  Price price;
  Qty qty;
  bool last;
};

template <class T>
void spin_push(SpscRing<T>& q, const T& v) {
  while (!q.push(v)) {
  }
}

}  // namespace

int main(int argc, char** argv) {
  const long events = argc > 1 ? std::atol(argv[1]) : 2'000'000;
  SpscRing<MdEvent> md_q(1 << 12);
  SpscRing<OrderIntent> ord_q(1 << 12);
  std::atomic<long> published{0};
  LatencyHistogram t2t, decide;
  long intents = 0;

  Stopwatch wall;
  std::thread feed([&] {
    sim::MarketSimConfig cfg;
    cfg.seed = 99;
    sim::MarketSimulator sim(cfg);
    lob::DepthSnapshot last{};
    for (long i = 0; i < events; ++i) {
      sim.step();
      const auto s = lob::capture(sim.book(), sim.now());
      if (s.same_book(last)) continue;
      last = s;
      spin_push(md_q, MdEvent{wall_ns(), s, false});
      published.fetch_add(1, std::memory_order_relaxed);
    }
    spin_push(md_q, MdEvent{wall_ns(), {}, true});
  });

  std::thread strategy([&] {
    const auto c = strategy::glft_coefficients(0.7, 0.1, 25.0, 3.0);
    Price last_bid = kInvalidPrice, last_ask = kInvalidPrice;
    for (;;) {
      auto ev = md_q.pop();
      if (!ev) continue;
      if (ev->last) {
        spin_push(ord_q, OrderIntent{0, Side::Buy, 0, 0, true});
        return;
      }
      const auto t0 = wall_ns();
      const auto& b = ev->snap;
      if (!b.two_sided()) continue;
      const double fair = b.weighted_mid();
      const auto [db, da] = strategy::glft_offsets(0.0, c);
      const Price bid = std::min(static_cast<Price>(std::floor(fair - db)), b.best_ask() - 1);
      const Price ask = std::max(static_cast<Price>(std::ceil(fair + da)), b.best_bid() + 1);
      if (bid != last_bid) spin_push(ord_q, OrderIntent{ev->stamp, Side::Buy, bid, 5, false});
      if (ask != last_ask) spin_push(ord_q, OrderIntent{ev->stamp, Side::Sell, ask, 5, false});
      last_bid = bid;
      last_ask = ask;
      decide.record(wall_ns() - t0);
    }
  });

  std::thread gateway([&] {
    for (;;) {
      auto o = ord_q.pop();
      if (!o) continue;
      if (o->last) return;
      t2t.record(wall_ns() - o->md_stamp);
      ++intents;
    }
  });

  feed.join();
  strategy.join();
  gateway.join();
  const double secs = wall.elapsed_s();
  std::printf("pipeline: %ld simulator events -> %ld L2 updates -> %ld order intents in %.3fs\n", events,
              published.load(), intents, secs);
  std::printf("feed throughput     : %.2f M md updates/s\n", static_cast<double>(published.load()) / secs / 1e6);
  std::printf("strategy decision   : %s\n", decide.summary().c_str());
  std::printf("tick-to-trade (int.): %s\n", t2t.summary().c_str());
  std::printf("(includes queueing behind bursts; measured on whatever cores the OS provides)\n");
  return 0;
}
