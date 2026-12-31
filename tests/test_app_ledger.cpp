#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "qm/app/csv_import.hpp"
#include "qm/app/dates.hpp"
#include "qm/app/demo_data.hpp"
#include "qm/app/ledger.hpp"
#include "qm/app/workspace.hpp"
#include "qm/test/qm_test.hpp"

using namespace qm;
using namespace qm::app;

namespace {

/// A dataset of business days from 2020-01-02 with the given price paths.
Dataset make_dataset(const std::vector<std::string>& symbols, const std::vector<std::vector<double>>& prices) {
  Dataset d;
  d.id = "t";
  d.name = "test";
  d.source = "import";
  for (const std::string& s : symbols) d.assets.push_back({s, s, "equity", "Test"});
  d.prices = prices;
  std::int64_t day = *dates::parse_iso("2020-01-02");
  while (d.dates.size() < prices.front().size()) {
    if (dates::is_business_day(day)) d.dates.push_back(dates::to_iso(day));
    ++day;
  }
  return d;
}

/// A wavy, trending path: p_t = start * exp(drift t + amp sin(t / period)).
std::vector<double> path(std::size_t n, double start, double drift, double amp, double period) {
  std::vector<double> p(n);
  for (std::size_t t = 0; t < n; ++t)
    p[t] = start * std::exp(drift * static_cast<double>(t) + amp * std::sin(static_cast<double>(t) / period));
  return p;
}

Transaction cash_tx(const Dataset& ds, std::size_t t, TxType type, double amount) {
  Transaction x;
  x.date = ds.dates[t];
  x.type = type;
  x.amount = amount;
  return x;
}

Transaction trade(const Dataset& ds, std::size_t t, TxType type, const std::string& sym, double shares,
                  std::optional<double> price = std::nullopt, double fee = 0.0) {
  Transaction x;
  x.date = ds.dates[t];
  x.type = type;
  x.symbol = sym;
  x.shares = shares;
  x.price = price ? *price : ds.prices[*ds.find(sym)][t];
  x.fee = fee;
  return x;
}

std::int64_t day_of(const Dataset& ds, std::size_t t) { return *dates::parse_iso(ds.dates[t]); }

/// Three lots of X (10 @ 100, 10 @ 120, 10 @ 90) and a sale of 15 @ 130 more
/// than a year after the first buy and less than a year after the others.
struct ThreeLots {
  Dataset ds = make_dataset({"X"}, {std::vector<double>(320, 100.0)});
  std::vector<Transaction> txs;
  ThreeLots() {
    txs.push_back(cash_tx(ds, 0, TxType::deposit, 5000));
    txs.push_back(trade(ds, 0, TxType::buy, "X", 10, 100.0));
    txs.push_back(trade(ds, 100, TxType::buy, "X", 10, 120.0));
    txs.push_back(trade(ds, 200, TxType::buy, "X", 10, 90.0));
    txs.push_back(trade(ds, 300, TxType::sell, "X", 15, 130.0));
    for (std::size_t k = 0; k < txs.size(); ++k) txs[k].id = "t" + std::to_string(k + 1);
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// Returns
// ---------------------------------------------------------------------------

TEST_CASE("app/ledger: a single deposit gives TWR = MWR = the asset's return") {
  const Dataset ds = make_dataset({"A", "B"}, {path(400, 50.0, 0.0006, 0.08, 23.0), path(400, 80.0, 0.0, 0.1, 9.0)});
  const double p0 = ds.prices[0][0], pn = ds.prices[0].back();
  const std::vector<Transaction> txs = {cash_tx(ds, 0, TxType::deposit, 10 * p0), trade(ds, 0, TxType::buy, "A", 10)};
  const PerformanceResult r = measure_performance(ds, txs);
  const double asset = pn / p0 - 1.0;
  CHECK(r.period_days >= 365);
  CHECK_NEAR(r.own.twr_total, asset, 1e-12);
  REQUIRE(r.own.mwr_total.has_value());
  CHECK_NEAR(*r.own.mwr_total, asset, 1e-9);
  REQUIRE(r.own.twr_ann.has_value() && r.own.mwr_ann.has_value());
  const double ann = std::pow(1.0 + asset, 365.0 / static_cast<double>(r.period_days)) - 1.0;
  CHECK_NEAR(*r.own.twr_ann, ann, 1e-12);
  CHECK_NEAR(*r.own.mwr_ann, ann, 1e-9);
  CHECK_NEAR(r.value.back(), 10 * pn, 1e-9);
  // Same flows into the same asset: the benchmark is the portfolio.
  PerformanceOptions opt;
  opt.benchmark_asset = 0;
  const PerformanceResult b = measure_performance(ds, txs, opt);
  CHECK_NEAR(b.benchmark.twr_total, asset, 1e-12);
  CHECK_NEAR(b.benchmark_value.back(), b.value.back(), 1e-9);
  CHECK_NEAR(*b.benchmark.mwr_ann, *b.own.mwr_ann, 1e-9);
}

TEST_CASE("app/ledger: XIRR on hand-checked flow sets") {
  auto d = [](const char* iso) { return *dates::parse_iso(iso); };
  // The worked example of the XIRR spreadsheet function: 37.3362535%.
  const auto x = xirr({{d("2008-01-01"), -10000},
                       {d("2008-03-01"), 2750},
                       {d("2008-10-30"), 4250},
                       {d("2009-02-15"), 3250},
                       {d("2009-04-01"), 2750}});
  REQUIRE(x.has_value());
  CHECK_NEAR(x->annual, 0.373362535, 1e-8);
  // 1000 grows to 1100 in 365 days: 10%; to 1210 in 730 days: 10% a year.
  CHECK_NEAR(xirr({{0, -1000}, {365, 1100}})->annual, 0.10, 1e-12);
  const auto two = xirr({{0, -1000}, {730, 1210}});
  CHECK_NEAR(two->annual, 0.10, 1e-12);
  CHECK_NEAR(two->total, 0.21, 1e-12);
  CHECK_NEAR(two->years, 2.0, 1e-12);
  // -1000 now, -1000 in a year, 2310 in two years: 10% a year.
  CHECK_NEAR(xirr({{0, -1000}, {365, -1000}, {730, 2310}})->annual, 0.10, 1e-12);
  // A loss and a large short-period rate are bracketed too.
  CHECK_NEAR(xirr({{0, -1000}, {365, 500}})->annual, -0.5, 1e-12);
  CHECK_NEAR(xirr({{0, -100}, {30, 200}})->total, 1.0, 1e-12);
  // Undefined: one sign only, a single flow, or no time between flows.
  CHECK(!xirr({{0, -1000}, {365, -100}}).has_value());
  CHECK(!xirr({{0, 1000}}).has_value());
  CHECK(!xirr({{5, -1000}, {5, 1100}}).has_value());
  CHECK(!xirr({}).has_value());
}

TEST_CASE("app/ledger: TWR is invariant to flow size and timing under uniform price moves") {
  // Two assets with the same returns; flows invested at the price prevailing at the flow.
  const std::vector<double> pa = path(300, 40.0, 0.0004, 0.12, 11.0);
  std::vector<double> pb(pa.size());
  for (std::size_t t = 0; t < pa.size(); ++t) pb[t] = 2.5 * pa[t];
  const Dataset ds = make_dataset({"A", "B"}, {pa, pb});
  const double asset = pa.back() / pa.front() - 1.0;
  for (FlowTiming timing : {FlowTiming::start_of_day, FlowTiming::end_of_day}) {
    // The price prevailing at a flow on day t: the previous close at the start of
    // the day, the day's close at its end.
    auto px = [&](const std::string& sym, std::size_t t) {
      const std::size_t a = *ds.find(sym);
      return timing == FlowTiming::start_of_day && t > 0 ? ds.prices[a][t - 1] : ds.prices[a][t];
    };
    auto invest = [&](std::vector<Transaction>& txs, std::size_t t, double amount, const std::string& sym) {
      txs.push_back(cash_tx(ds, t, TxType::deposit, amount));
      txs.push_back(trade(ds, t, TxType::buy, sym, amount / px(sym, t), px(sym, t)));
    };
    std::vector<Transaction> one, many;
    invest(one, 0, 1000, "A");
    invest(many, 0, 50, "B");
    invest(many, 17, 25000, "A");
    invest(many, 120, 3, "B");
    invest(many, 121, 900, "A");
    invest(many, 250, 7777, "B");
    // A withdrawal funded by a sale at the prevailing price.
    const double sh = 1000 / px("A", 200);
    many.push_back(trade(ds, 200, TxType::sell, "A", sh, px("A", 200)));
    many.push_back(cash_tx(ds, 200, TxType::withdrawal, sh * px("A", 200)));
    PerformanceOptions opt;
    opt.timing = timing;
    const PerformanceResult r1 = measure_performance(ds, one, opt), r2 = measure_performance(ds, many, opt);
    CHECK_NEAR(r1.own.twr_total, asset, 1e-10);
    CHECK_NEAR(r2.own.twr_total, asset, 1e-10);
    for (std::size_t k = 1; k < r1.twr_returns.size(); ++k) CHECK_NEAR(r2.twr_returns[k], r1.twr_returns[k], 1e-10);
    // The money-weighted return does depend on the flows.
    CHECK(std::fabs(*r2.own.mwr_total - *r1.own.mwr_total) > 1e-3);
  }
}

TEST_CASE("app/ledger: start- and end-of-day flow conventions and Modified Dietz") {
  // r = V / (V_prev + F) - 1 at the start of the day, (V - F) / V_prev - 1 at its end.
  const std::vector<double> v = {100, 110, 230, 220}, f = {100, 0, 100, -20};
  const auto s = daily_twr_returns(v, f, FlowTiming::start_of_day);
  CHECK_NEAR(s[0], 0.0, 1e-15);
  CHECK_NEAR(s[1], 0.1, 1e-15);
  CHECK_NEAR(s[2], 230.0 / 210.0 - 1.0, 1e-15);
  CHECK_NEAR(s[3], 220.0 / 210.0 - 1.0, 1e-15);
  const auto e = daily_twr_returns(v, f, FlowTiming::end_of_day);
  CHECK_NEAR(e[0], 0.0, 1e-15);
  CHECK_NEAR(e[2], 130.0 / 110.0 - 1.0, 1e-15);
  CHECK_NEAR(e[3], 240.0 / 230.0 - 1.0, 1e-15);
  // Modified Dietz: V_B 1000, V_E 1150, +100 half way through a 30-day period.
  const auto md = modified_dietz(1000, 1150, {{15, 100}}, 0, 30, FlowTiming::end_of_day);
  CHECK_NEAR(*md, 50.0 / 1050.0, 1e-15);
  // At the start of day 16 is the end of day 15.
  CHECK_NEAR(*modified_dietz(1000, 1150, {{16, 100}}, 0, 30), 50.0 / 1050.0, 1e-15);
  // Without flows it is the simple return; with nothing invested it is undefined.
  CHECK_NEAR(*modified_dietz(1000, 1100, {}, 0, 30), 0.1, 1e-15);
  CHECK(!modified_dietz(0, 0, {}, 0, 30).has_value());
  CHECK(!modified_dietz(1000, 1100, {}, 5, 5).has_value());
}

TEST_CASE("app/ledger: calendar, drawdown and benchmark accounts") {
  const Dataset ds = make_dataset({"A", "B"}, {path(400, 50.0, 0.0005, 0.2, 30.0), path(400, 20.0, -0.0002, 0.05, 7)});
  // Start in the middle of February 2020 (dataset day 30).
  const std::vector<Transaction> txs = {cash_tx(ds, 30, TxType::deposit, 1000), trade(ds, 30, TxType::buy, "A", 10),
                                        cash_tx(ds, 200, TxType::deposit, 500)};
  const PerformanceResult r = measure_performance(ds, txs);
  REQUIRE(!r.calendar.empty());
  CHECK_EQ(r.calendar.front().year, 2020);
  CHECK(!r.calendar.front().months[0].has_value());  // January: before the first transaction
  CHECK(r.calendar.front().months[1].has_value());
  // The last year stops at the dataset's end: later months are null.
  const CalendarYear& last = r.calendar.back();
  const dates::Civil end = dates::to_civil(day_of(ds, ds.n_obs() - 1));
  CHECK_EQ(last.year, end.y);
  for (unsigned m = end.m; m < 12; ++m) CHECK(!last.months[m].has_value());
  // Without flows in a month, Modified Dietz is the month's simple value change.
  for (std::size_t k = 1; k + 1 < r.value.size(); ++k) {
    const auto c0 = dates::to_civil(day_of(ds, r.first + k - 1)), c1 = dates::to_civil(day_of(ds, r.first + k));
    if (c0.m == c1.m) continue;  // k is the first day of a month
    std::size_t e = k;
    while (e + 1 < r.value.size() && dates::to_civil(day_of(ds, r.first + e + 1)).m == c1.m) ++e;
    bool flows = false;
    for (std::size_t j = k; j <= e; ++j) flows = flows || r.flow[j] != 0.0;
    if (flows || e + 1 == r.value.size()) continue;
    const auto& cy = r.calendar[static_cast<std::size_t>(c1.y - r.calendar.front().year)];
    CHECK_NEAR(*cy.months[c1.m - 1], r.value[e] / r.value[k - 1] - 1.0, 1e-12);
    break;
  }
  // Drawdown of a hand-made index.
  const Drawdown dd = max_drawdown({1.0, 1.2, 0.9, 1.0, 1.3, 1.1});
  CHECK_NEAR(dd.max, 0.25, 1e-15);
  CHECK_EQ(dd.peak, 1u);
  CHECK_EQ(dd.trough, 2u);
  CHECK(dd.recovery.has_value() && *dd.recovery == 4u);
  // The equal-weight benchmark gets the same flows.
  double fsum = 0.0;
  for (double f : r.flow) fsum += f;
  CHECK_NEAR(fsum, 1500, 1e-9);
  CHECK(r.benchmark_value.front() > 999.0);
  CHECK(!r.benchmark_exhausted.has_value());
}

// ---------------------------------------------------------------------------
// Lots
// ---------------------------------------------------------------------------

TEST_CASE("app/ledger: FIFO, LIFO and HIFO gains on three lots") {
  const ThreeLots L;
  // Proceeds 15 x 130 = 1950.
  {
    // FIFO: 10 @ 100 (held > 1 year) and 5 @ 120.
    const LedgerReplay r = replay_ledger(L.ds, L.txs, LotMethod::fifo);
    REQUIRE(r.realised.size() == 1u);
    const RealisedSale& s = r.realised.front();
    CHECK_NEAR(s.proceeds, 1950, 1e-9);
    CHECK_NEAR(s.cost, 1600, 1e-9);
    CHECK_NEAR(s.gain(), 350, 1e-9);
    CHECK_NEAR(s.long_term, 300, 1e-9);
    CHECK_NEAR(s.short_term, 50, 1e-9);
    REQUIRE(r.open_lots.size() == 2u);
    CHECK_NEAR(r.open_lots[0].shares, 5, 1e-12);
    CHECK_NEAR(r.open_lots[0].cost_per_share, 120, 1e-12);
    CHECK_EQ(r.open_lots[0].transaction, std::string("t3"));
    CHECK_NEAR(r.open_lots[1].shares, 10, 1e-12);
    CHECK_NEAR(r.open_lots[1].cost_per_share, 90, 1e-12);
  }
  {
    // HIFO: 10 @ 120 and 5 @ 100.
    const LedgerReplay r = replay_ledger(L.ds, L.txs, LotMethod::hifo);
    const RealisedSale& s = r.realised.front();
    CHECK_NEAR(s.cost, 1700, 1e-9);
    CHECK_NEAR(s.gain(), 250, 1e-9);
    CHECK_NEAR(s.short_term, 100, 1e-9);
    CHECK_NEAR(s.long_term, 150, 1e-9);
    REQUIRE(r.open_lots.size() == 2u);
    CHECK_NEAR(r.open_lots[0].cost_per_share, 100, 1e-12);
    CHECK_NEAR(r.open_lots[0].shares, 5, 1e-12);
    CHECK_NEAR(r.open_lots[1].cost_per_share, 90, 1e-12);
  }
  {
    // LIFO: 10 @ 90 and 5 @ 120, all short term.
    const LedgerReplay r = replay_ledger(L.ds, L.txs, LotMethod::lifo);
    const RealisedSale& s = r.realised.front();
    CHECK_NEAR(s.cost, 1500, 1e-9);
    CHECK_NEAR(s.gain(), 450, 1e-9);
    CHECK_NEAR(s.short_term, 450, 1e-9);
    CHECK_NEAR(s.long_term, 0, 1e-12);
  }
  // The method never changes the positions or the cash.
  for (LotMethod m : {LotMethod::fifo, LotMethod::lifo, LotMethod::hifo, LotMethod::average}) {
    const LedgerReplay r = replay_ledger(L.ds, L.txs, m);
    CHECK_NEAR(r.shares[0], 15, 1e-12);
    CHECK_NEAR(r.final_cash, 5000 - 1000 - 1200 - 900 + 1950, 1e-9);
  }
}

TEST_CASE("app/ledger: average cost and fees in the cost basis") {
  const ThreeLots L;
  const LedgerReplay r = replay_ledger(L.ds, L.txs, LotMethod::average);
  const RealisedSale& s = r.realised.front();
  // Pool average (1000 + 1200 + 900) / 30 = 103.33; 15 shares cost 1550.
  CHECK_NEAR(s.cost, 1550, 1e-9);
  CHECK_NEAR(s.gain(), 400, 1e-9);
  // Holding periods first in, first out: 10 shares from the first lot are long term.
  CHECK_NEAR(s.long_term, 10 * (130 - 3100.0 / 30), 1e-9);
  CHECK_NEAR(s.short_term, 5 * (130 - 3100.0 / 30), 1e-9);
  double remaining = 0.0;
  for (const Lot& l : r.open_lots) {
    CHECK_NEAR(l.cost_per_share, 3100.0 / 30, 1e-9);
    remaining += l.shares;
  }
  CHECK_NEAR(remaining, 15, 1e-12);
  // A later buy re-averages the pool.
  std::vector<Transaction> more = L.txs;
  more.push_back(trade(L.ds, 310, TxType::buy, "X", 5, 200.0));
  const LedgerReplay r2 = replay_ledger(L.ds, more, LotMethod::average);
  for (const Lot& l : r2.open_lots) CHECK_NEAR(l.cost_per_share, (1550.0 + 1000.0) / 20, 1e-9);

  // Fees: a buy's fee is basis, a sell's fee reduces proceeds.
  const Dataset ds = make_dataset({"X"}, {std::vector<double>(50, 10.0)});
  const std::vector<Transaction> txs = {cash_tx(ds, 0, TxType::deposit, 1000),
                                        trade(ds, 0, TxType::buy, "X", 10, 10.0, 5.0),
                                        trade(ds, 10, TxType::sell, "X", 4, 12.0, 2.0)};
  const LedgerReplay f = replay_ledger(ds, txs);
  CHECK_NEAR(f.open_lots.front().cost_per_share, 10.5, 1e-12);
  CHECK_NEAR(f.realised.front().proceeds, 46, 1e-12);
  CHECK_NEAR(f.realised.front().gain(), 46 - 42, 1e-12);
  CHECK_NEAR(f.final_cash, 1000 - 105 + 46, 1e-12);
  CHECK_NEAR(f.fees, 7, 1e-12);
}

// ---------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------

TEST_CASE("app/ledger: replay reproduces holdings and cash") {
  const Dataset ds = make_dataset({"A", "B", "C"}, {path(260, 30, 0.0003, 0.1, 13), path(260, 70, 0.0, 0.2, 31),
                                                    path(260, 5, 0.001, 0.05, 5)});
  std::mt19937_64 rng(42);
  std::vector<Transaction> txs = {cash_tx(ds, 0, TxType::deposit, 50000)};
  std::vector<double> shares(3, 0.0);
  double cash = 50000;
  for (std::size_t t = 1; t < ds.n_obs(); t += 3) {
    const std::size_t a = rng() % 3;
    const std::string sym = ds.assets[a].symbol;
    const double px = ds.prices[a][t];
    if (rng() % 3 == 0 && shares[a] >= 2) {
      const double sh = std::floor(shares[a] / 2);
      txs.push_back(trade(ds, t, TxType::sell, sym, sh, std::nullopt, 1.0));
      shares[a] -= sh;
      cash += sh * px - 1.0;
    } else if (cash > 2000) {
      const double sh = std::floor(1000 / px);
      txs.push_back(trade(ds, t, TxType::buy, sym, sh, std::nullopt, 1.0));
      shares[a] += sh;
      cash -= sh * px + 1.0;
    }
    if (t % 60 == 1) {
      txs.push_back(cash_tx(ds, t, TxType::dividend, 12.5));
      txs.back().symbol = sym;
      cash += 12.5;
    }
  }
  const LedgerReplay r = replay_ledger(ds, txs);
  for (std::size_t a = 0; a < 3; ++a) CHECK_NEAR(r.shares[a], shares[a], 1e-9);
  CHECK_NEAR(r.final_cash, cash, 1e-6);
  double v = cash;
  for (std::size_t a = 0; a < 3; ++a) v += shares[a] * ds.prices[a].back();
  CHECK_NEAR(r.value.back(), v, 1e-6);
  double lot_shares = 0.0;
  for (const Lot& l : r.open_lots) lot_shares += l.shares;
  CHECK_NEAR(lot_shares, shares[0] + shares[1] + shares[2], 1e-9);

  // Entry order within a day is kept; the input order across days does not matter.
  std::vector<Transaction> shuffled = txs;
  std::stable_sort(shuffled.begin(), shuffled.end(),
                   [](const Transaction& x, const Transaction& y) { return x.date > y.date; });
  const LedgerReplay rs = replay_ledger(ds, shuffled);
  CHECK_NEAR(rs.final_cash, r.final_cash, 1e-9);
  for (std::size_t k = 0; k < rs.order.size(); ++k) CHECK(shuffled[rs.order[k]].date == txs[k].date);

  // An opening ledger reproduces a set of holdings exactly.
  const std::vector<std::pair<std::string, double>> h = {{"A", 12.5}, {"C", 300}};
  const std::vector<Transaction> open = opening_ledger(ds, 40, h, 777.25);
  const LedgerReplay ro = replay_ledger(ds, open);
  CHECK_NEAR(ro.shares[0], 12.5, 1e-12);
  CHECK_NEAR(ro.shares[1], 0.0, 1e-12);
  CHECK_NEAR(ro.shares[2], 300, 1e-12);
  CHECK_NEAR(ro.final_cash, 777.25, 1e-9);
  CHECK_EQ(ro.first, 40u);
  CHECK_THROWS(opening_ledger(ds, 40, {}, 0.0));
}

TEST_CASE("app/ledger: replay refuses sells beyond holdings and negative cash") {
  const Dataset ds = make_dataset({"A"}, {std::vector<double>(30, 10.0)});
  auto fails_at = [&](const std::vector<Transaction>& txs) -> std::optional<std::size_t> {
    try {
      replay_ledger(ds, txs);
    } catch (const LedgerError& e) {
      return e.index();
    }
    return std::nullopt;
  };
  const Transaction dep = cash_tx(ds, 0, TxType::deposit, 100);
  // Selling 11 of 10 shares.
  CHECK(fails_at({dep, trade(ds, 1, TxType::buy, "A", 10), trade(ds, 2, TxType::sell, "A", 11)}) == 2u);
  // A sale before the buy, in date order, even when entered after it.
  CHECK(fails_at({dep, trade(ds, 5, TxType::buy, "A", 5), trade(ds, 3, TxType::sell, "A", 1)}) == 2u);
  // A buy of 101 with 100 in cash fails on its day; a same-day sale may fund it in either order.
  CHECK(fails_at({dep, trade(ds, 1, TxType::buy, "A", 10, 10.1)}) == 1u);
  CHECK(!fails_at({dep, trade(ds, 1, TxType::buy, "A", 10), trade(ds, 2, TxType::buy, "A", 0.5),
                   trade(ds, 2, TxType::sell, "A", 1)})
             .has_value());
  // Withdrawing more than the cash.
  CHECK(fails_at({dep, cash_tx(ds, 3, TxType::withdrawal, 100.01)}) == 1u);
  CHECK(!fails_at({dep, cash_tx(ds, 3, TxType::withdrawal, 100)}).has_value());
  // Field validation: dates off the calendar, unknown symbols, non-positive numbers.
  Transaction weekend = dep;
  weekend.date = "2020-01-04";
  try {
    replay_ledger(ds, {dep, weekend});
    CHECK(false);
  } catch (const LedgerError& e) {
    CHECK_EQ(e.index(), 1u);
    CHECK_EQ(e.field(), std::string("date"));
    CHECK(std::string(e.what()).find("2020-01-03") != std::string::npos);  // the nearest trading day
  }
  Transaction unknown = trade(ds, 1, TxType::buy, "A", 1);
  unknown.symbol = "ZZZ";
  CHECK(fails_at({dep, unknown}) == 1u);
  Transaction zero = trade(ds, 1, TxType::buy, "A", 1);
  zero.shares = 0;
  CHECK(fails_at({dep, zero}) == 1u);
  Transaction neg = dep;
  neg.amount = -5;
  CHECK(fails_at({neg}) == 0u);
}

TEST_CASE("app/ledger: transaction JSON round trip") {
  const Dataset ds = make_dataset({"A"}, {std::vector<double>(5, 10.0)});
  Transaction t = trade(ds, 2, TxType::sell, "A", 3.5, 11.25, 0.5);
  t.id = "t9";
  t.note = "partial";
  const Transaction back = transaction_from_json(transaction_json(t));
  CHECK_EQ(back.id, t.id);
  CHECK_EQ(back.date, t.date);
  CHECK(back.type == TxType::sell);
  CHECK_EQ(back.symbol, t.symbol);
  CHECK_EQ(back.shares, t.shares);
  CHECK_EQ(back.price, t.price);
  CHECK_EQ(back.fee, t.fee);
  CHECK_EQ(back.note, t.note);
  const net::Json served = transaction_json(t, true);
  CHECK_NEAR(served["value"].as_number(), 3.5 * 11.25, 1e-12);
  CHECK_NEAR(served["cash_effect"].as_number(), 3.5 * 11.25 - 0.5, 1e-12);
  const Transaction d = transaction_from_json(transaction_json(cash_tx(ds, 1, TxType::fee, 4)));
  CHECK(d.type == TxType::fee);
  CHECK_EQ(d.amount, 4.0);
  CHECK(d.symbol.empty());
  CHECK_THROWS(transaction_from_json(net::Json::parse(R"({"type":"gift","date":"2020-01-02"})")));
}

// ---------------------------------------------------------------------------
// Rebalancing
// ---------------------------------------------------------------------------

namespace {

std::vector<RebalancePosition> random_positions(std::mt19937_64& rng, std::size_t n, double lo_px, double hi_px) {
  std::uniform_real_distribution<double> px(lo_px, hi_px), w(0.0, 1.0), sh(0.0, 400.0);
  std::vector<RebalancePosition> pos(n);
  double sum = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    pos[i].symbol = "S" + std::to_string(i);
    pos[i].price = std::round(px(rng) * 100) / 100;
    pos[i].shares = std::floor(sh(rng));
    pos[i].target = w(rng);
    sum += pos[i].target;
  }
  for (auto& p : pos) p.target /= sum;
  return pos;
}

double cash_after_trades(const std::vector<RebalancePosition>& pos, double cash, const RebalancePlan& plan,
                         double bps) {
  for (const RebalanceTrade& t : plan.trades) {
    const double v = t.shares * pos[t.position].price;
    cash += t.buy ? -v * (1 + bps / 1e4) : v * (1 - bps / 1e4);
  }
  return cash;
}

}  // namespace

TEST_CASE("app/ledger: rebalancing lands inside the bands") {
  std::mt19937_64 rng(7);
  int whole_checked = 0;
  for (int round = 0; round < 200; ++round) {
    const std::size_t n = 2 + rng() % 8;
    const auto pos = random_positions(rng, n, 5.0, 60.0);
    const double cash = static_cast<double>(rng() % 20000);
    double value = cash, max_px = 0.0;
    for (const auto& p : pos) value += p.shares * p.price, max_px = std::max(max_px, p.price);
    for (bool whole : {false, true}) {
      RebalanceOptions opt;
      opt.whole_shares = whole;
      opt.band = 0.02 + 0.01 * static_cast<double>(rng() % 3);
      opt.cash_buffer = (rng() % 2) ? 0.05 : 0.0;
      opt.cost_bps = static_cast<double>(rng() % 20);
      // Whole shares can land inside the bands only when a share is small against them.
      if (whole && static_cast<double>(n) * max_px > 0.5 * opt.band * value) continue;
      whole_checked += whole;
      const RebalancePlan plan = plan_rebalance(pos, cash, opt);
      CHECK(plan.outside_after.empty());
      for (std::size_t i = 0; i < n; ++i) CHECK(std::fabs(plan.after[i] - plan.target[i]) <= opt.band + 1e-9);
      CHECK(std::fabs(plan.cash_weight_after - opt.cash_buffer) <= opt.band + 1e-9);
      CHECK(plan.max_dev_after <= opt.band + 1e-9);
    }
  }
  CHECK(whole_checked > 100);
  // Already inside the bands: no trades.
  std::vector<RebalancePosition> pos = {{"A", 10, 50, 0.5, {}}, {"B", 25, 20, 0.5, {}}};
  const RebalancePlan quiet = plan_rebalance(pos, 0.0, {});
  CHECK(quiet.trades.empty());
  CHECK(quiet.outside_before.empty());
  // A holding without a target and outside the band is sold entirely, fractions included.
  pos.push_back({"C", 2.75, 40, 0.0, {}});
  const RebalancePlan sold = plan_rebalance(pos, 0.0, {});
  bool sold_c = false;
  for (const RebalanceTrade& t : sold.trades)
    if (t.position == 2) sold_c = !t.buy && std::fabs(t.shares - 2.75) < 1e-12;
  CHECK(sold_c);
}

TEST_CASE("app/ledger: whole-share rounding never overdraws cash") {
  std::mt19937_64 rng(11);
  for (int round = 0; round < 300; ++round) {
    const std::size_t n = 2 + rng() % 6;
    auto pos = random_positions(rng, n, 50.0, 3000.0);
    for (auto& p : pos) p.shares = std::floor(p.shares / 20);
    const double cash = static_cast<double>(rng() % 5000);
    RebalanceOptions opt;
    opt.band = 0.01 * static_cast<double>(rng() % 5);
    opt.cost_bps = static_cast<double>(rng() % 50);
    opt.cash_buffer = (rng() % 3 == 0) ? 0.1 : 0.0;
    opt.min_trade = (rng() % 2) ? 0.0 : 200.0;
    double v = cash;
    for (const auto& p : pos) v += p.shares * p.price;
    if (!(v > 0.0)) continue;
    const RebalancePlan plan = plan_rebalance(pos, cash, opt);
    CHECK(plan.cash_after >= -1e-9);
    CHECK_NEAR(plan.cash_after, cash_after_trades(pos, cash, plan, opt.cost_bps), 1e-6);
    for (const RebalanceTrade& t : plan.trades) {
      CHECK(t.shares > 0.0);
      CHECK_EQ(t.shares, std::round(t.shares));
      if (!t.buy) CHECK(t.shares <= pos[t.position].shares + 1e-12);
    }
  }
}

TEST_CASE("app/ledger: minimum trade size is respected") {
  // Value 1,000 with 100 in cash: A 10 over its target, B 10 under, C 100 under.
  std::vector<RebalancePosition> pos = {{"A", 26, 10, 0.25, {}}, {"B", 24, 10, 0.25, {}}, {"C", 40, 10, 0.5, {}}};
  RebalanceOptions opt;
  opt.band = 0.0;      // trade everything back to target ...
  opt.min_trade = 50;  // ... but not for less than 50
  opt.whole_shares = false;
  const RebalancePlan plan = plan_rebalance(pos, 100.0, opt);
  for (const RebalanceTrade& t : plan.trades) CHECK(t.value >= opt.min_trade - 1e-9);
  // A's and B's trades are 10 each: dropped and reported.
  CHECK_EQ(plan.below_min_trade.size(), 2u);
  REQUIRE(plan.trades.size() == 1u);
  CHECK_EQ(plan.trades.front().position, 2u);
  CHECK_NEAR(plan.trades.front().value, 100, 1e-9);
  CHECK_NEAR(plan.cash_after, 0, 1e-9);
  // Random cases, whole and fractional shares.
  std::mt19937_64 rng(3);
  for (int round = 0; round < 200; ++round) {
    const auto rp = random_positions(rng, 2 + rng() % 6, 5.0, 400.0);
    RebalanceOptions o;
    o.min_trade = static_cast<double>(rng() % 1000);
    o.whole_shares = rng() % 2;
    o.band = 0.01;
    const RebalancePlan p = plan_rebalance(rp, static_cast<double>(rng() % 3000), o);
    for (const RebalanceTrade& t : p.trades) CHECK(t.value >= o.min_trade - 1e-9);
  }
}

TEST_CASE("app/ledger: lot-aware sells realise the least gain") {
  const ThreeLots L;
  const LedgerReplay r = replay_ledger(L.ds, L.txs);
  std::vector<RebalancePosition> pos = {{"X", r.shares[0], 130.0, 0.5, r.open_lots}, {"Y", 0, 50.0, 0.5, {}}};
  RebalanceOptions opt;
  opt.whole_shares = true;
  opt.as_of_day = day_of(L.ds, 310);
  const RebalancePlan aware = plan_rebalance(pos, 0.0, opt);
  opt.lot_aware = false;
  const RebalancePlan fifo = plan_rebalance(pos, 0.0, opt);
  REQUIRE(aware.realised_gain.has_value() && fifo.realised_gain.has_value());
  CHECK(*aware.realised_gain <= *fifo.realised_gain + 1e-9);
  // Lots left after FIFO history: 5 @ 120, 10 @ 90. Selling 7 or 8 shares at 130:
  // highest cost first takes the 120 lot first.
  const RebalanceTrade& sell = aware.trades.front();
  CHECK(!sell.buy);
  const double sh = sell.shares;
  const double expect = std::min(sh, 5.0) * 10.0 + std::max(0.0, sh - 5.0) * 40.0;
  CHECK_NEAR(*sell.realised_gain, expect, 1e-9);
  // Without lots the gain is unknown.
  pos[0].lots.clear();
  CHECK(!plan_rebalance(pos, 0.0, {}).realised_gain.has_value());
}

// ---------------------------------------------------------------------------
// Example ledger and CSV import
// ---------------------------------------------------------------------------

TEST_CASE("app/ledger: the example ledger is deterministic and replays") {
  const Dataset demo = make_demo_dataset();
  const std::vector<Transaction> a = example_ledger(demo), b = example_ledger(demo);
  REQUIRE(a.size() == b.size());
  CHECK(a.size() > 150u);
  for (std::size_t k = 0; k < a.size(); ++k) CHECK(transaction_json(a[k]).dump() == transaction_json(b[k]).dump());
  CHECK(a.front().date.compare(0, 4, "2018") == 0);
  int sells = 0, withdrawals = 0, dividends = 0, fees = 0;
  for (const Transaction& t : a) {
    sells += t.type == TxType::sell;
    withdrawals += t.type == TxType::withdrawal;
    dividends += t.type == TxType::dividend;
    fees += t.type == TxType::fee;
  }
  CHECK_EQ(sells, 1);
  CHECK_EQ(withdrawals, 1);
  CHECK(dividends >= 5);
  CHECK(fees >= 5);
  const PerformanceResult r = measure_performance(demo, a);
  CHECK(r.replay.final_cash >= 0.0);
  CHECK(r.own.mwr_ann.has_value());
  CHECK(r.own.twr_ann.has_value());
  CHECK_EQ(r.replay.realised.size(), 1u);
  for (double c : r.cash) CHECK(c >= 0.0);
}

TEST_CASE("app/ledger: realised plus unrealised gain does not depend on the lot method") {
  // The lot method decides only when a gain is realised: realised plus
  // unrealised gain is the same under all four, and so are the shares and
  // cash, on the example ledger and on one with many partial sells.
  const Dataset demo = make_demo_dataset();
  const auto total_gain = [&](const LedgerReplay& r) {
    double g = 0.0;
    for (const RealisedSale& s : r.realised) g += s.gain();
    for (const Lot& l : r.open_lots) g += l.shares * (demo.last_price(l.asset) - l.cost_per_share);
    return g;
  };
  std::vector<Transaction> busy = example_ledger(demo);
  // Sell a slice of every open position each quarter, so every method draws on
  // different lots, with fees and some lots inside the one-year horizon.
  {
    const LedgerReplay base = replay_ledger(demo, busy);
    std::vector<double> held(demo.n_assets(), 0.0);
    std::vector<Transaction> extra;
    std::size_t k = 0;
    for (const std::size_t i : base.order) {
      const Transaction& t = busy[i];
      if (!is_trade(t.type)) continue;
      const std::size_t a = *demo.find(t.symbol);
      held[a] += t.type == TxType::buy ? t.shares : -t.shares;
      if (t.type == TxType::buy && ++k % 9 == 0 && held[a] >= 4.0) {
        Transaction s = t;
        s.id = "slice-" + std::to_string(k);
        s.type = TxType::sell;
        s.shares = std::floor(held[a] / 4.0);
        s.fee = 1.5;
        held[a] -= s.shares;
        extra.push_back(s);
      }
    }
    REQUIRE(extra.size() >= 5u);
    busy.insert(busy.end(), extra.begin(), extra.end());
  }
  const LedgerReplay ref = replay_ledger(demo, busy, LotMethod::fifo);
  REQUIRE(ref.realised.size() >= 5u);
  const double busy_gain = total_gain(ref);
  double realised_ref = 0.0, spread = 0.0;
  for (const RealisedSale& s : ref.realised) realised_ref += s.gain();
  for (LotMethod m : {LotMethod::lifo, LotMethod::hifo, LotMethod::average}) {
    const LedgerReplay r = replay_ledger(demo, busy, m);
    CHECK_NEAR(total_gain(r), busy_gain, 1e-6 * std::max(1.0, std::fabs(busy_gain)));
    CHECK_NEAR(r.final_cash, ref.final_cash, 1e-9);
    for (std::size_t a = 0; a < demo.n_assets(); ++a) CHECK_NEAR(r.shares[a], ref.shares[a], 1e-9);
    double realised = 0.0;
    for (const RealisedSale& s : r.realised) realised += s.gain();
    spread = std::max(spread, std::fabs(realised - realised_ref));
  }
  CHECK(spread > 1.0);  // the methods do realise different gains
  const std::vector<Transaction> example = example_ledger(demo);
  const double g = total_gain(replay_ledger(demo, example, LotMethod::fifo));
  for (LotMethod m : {LotMethod::lifo, LotMethod::hifo, LotMethod::average})
    CHECK_NEAR(total_gain(replay_ledger(demo, example, m)), g, 1e-6 * std::max(1.0, std::fabs(g)));
}

TEST_CASE("app/ledger: CSV import of transactions") {
  const Dataset ds = make_dataset({"AAA", "BBB"}, {std::vector<double>(40, 10.0), std::vector<double>(40, 20.0)});
  const std::string csv =
      "Trade Date,Action,Ticker,Quantity,Price,Commission,Amount,Memo\n"
      "2020-01-02,Contribution,,,,,\"1,000.00\",first\n"
      "2020-01-02,Bought,AAA,10,10.5,1,,\n"
      "2020-01-04,buy,bbb,5,,,,weekend\n"   // a Saturday: moved to Monday 2020-01-06; price from the close
      "\n"
      "2020-01-07,SOLD,AAA,-4,11,0.5,,\n"
      "2020-01-08,Distribution,BBB,,,,2.5,\n"
      "2020-01-09,Fee,,,,,3,\n"
      "2020-01-10,Withdrawal,,,,,-50,\n";
  const LedgerCsvResult r = parse_ledger_csv(csv, ds);
  REQUIRE(r.transactions.size() == 7u);
  CHECK_EQ(r.rows_read, 7u);
  CHECK(r.transactions[0].type == TxType::deposit);
  CHECK_EQ(r.transactions[0].amount, 1000.0);
  CHECK_EQ(r.transactions[1].fee, 1.0);
  CHECK_EQ(r.transactions[2].date, std::string("2020-01-06"));
  CHECK_EQ(r.transactions[2].symbol, std::string("BBB"));
  CHECK_EQ(r.transactions[2].price, 20.0);
  CHECK(r.transactions[3].type == TxType::sell);
  CHECK_EQ(r.transactions[3].shares, 4.0);
  CHECK(r.transactions[4].type == TxType::dividend);
  CHECK(r.transactions[6].type == TxType::withdrawal);
  CHECK_EQ(r.transactions[6].amount, 50.0);
  CHECK_EQ(r.lines[2], 4u);
  CHECK_EQ(r.lines[3], 6u);
  CHECK_EQ(r.warnings.size(), 1u);
  const LedgerReplay rp = replay_ledger(ds, r.transactions);
  CHECK_NEAR(rp.shares[0], 6, 1e-12);
  CHECK_NEAR(rp.shares[1], 5, 1e-12);
  // Semicolons and decimal commas; day-first dates.
  const LedgerCsvResult eu = parse_ledger_csv("date;type;symbol;shares;price;amount\n"
                                              "13.01.2020;deposit;;;;100,50\n"
                                              "14.01.2020;buy;AAA;2;10,25;\n",
                                              ds);
  CHECK_EQ(eu.transactions[0].amount, 100.5);
  CHECK_EQ(eu.transactions[1].price, 10.25);
  CHECK_EQ(eu.transactions[0].date, std::string("2020-01-13"));
  // Errors name the line.
  auto error_of = [&](const std::string& text) {
    try {
      parse_ledger_csv(text, ds);
    } catch (const CsvImportError& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(error_of("date,type\n2020-01-02,deposit\n").find("line 2") != std::string::npos);
  CHECK(error_of("date,type,amount\n2020-01-02,deposit,5\n2020-01-03,gift,5\n").find("line 3") != std::string::npos);
  CHECK(error_of("date,type,symbol,shares\n2020-01-02,buy,ZZZ,1\n").find("unknown symbol") != std::string::npos);
  CHECK(error_of("when,what\n2020-01-02,deposit\n").find("'date' and 'type'") != std::string::npos);
  CHECK(error_of("date,type,amount\n2019-06-03,deposit,5\n").find("before the dataset") != std::string::npos);
  CHECK(error_of("date,type,amount\n").find("no transactions") != std::string::npos);
}
