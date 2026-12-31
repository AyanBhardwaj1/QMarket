#pragma once
// Transaction ledgers: replay, tax lots, performance measurement and
// rebalancing for QMarket Desk portfolios.
//
// Ledger. A portfolio may keep a list of dated transactions (buy, sell,
// deposit, withdrawal, dividend, fee), each on a date of its dataset's
// calendar. Replaying them gives the positions and cash on every day:
//   * transactions are applied in date order and, within a date, in the order
//     they were entered (a stable sort, so a deposit entered before a buy on
//     the same day funds it);
//   * a sell of more shares than are held at that point is refused;
//   * cash may not end a day below zero: the ledger has no margin account, so
//     a buy must be funded by a deposit, a dividend or a sale on or before its
//     day. Within a day cash may dip below zero, which lets a sale and the buy
//     it funds be entered in either order;
//   * buys and sells carry an optional fee, which is part of their cash effect;
//     a buy's fee is added to the cost basis of its lot and a sell's fee is
//     deducted from its proceeds.
//
// Tax lots. Every buy opens a lot (shares, cost per share including the fee).
// A sell consumes lots by the chosen method: first in first out, last in
// first out, highest cost first (HIFO, which realises the least gain), or
// average cost (the pool's average cost per share is the basis; for the
// holding period the shares sold are taken first in, first out, as for the
// US average basis method, IRS Publication 550). A realised gain is long term
// when the lot was held more than 365 calendar days, short term otherwise.
// The method changes realised and unrealised gains, never the positions.
//
// Time-weighted return (TWR). The return of the holdings, independent of the
// size and timing of the investor's deposits and withdrawals: the period is cut
// at every day and the daily returns are chain-linked (the "true" TWR of the
// CFA Institute's GIPS standards, with daily valuation). External flows
// (deposits and withdrawals; dividends and fees are part of the return) are
// treated by default as arriving at the start of their day:
//     r_t = V_t / (V_{t-1} + F_t) - 1,     TWR = prod_t (1 + r_t) - 1,
// with V_t the value at the close of day t and F_t the day's net flow. A
// deposit invested only at that day's close therefore sits in cash for the day,
// which is how GIPS treats cash the manager could have invested. The
// end-of-day convention, r_t = (V_t - F_t) / V_{t-1} - 1, is also available.
// Either way TWR is invariant to flows when they are invested at the price
// prevailing at the flow (the previous close for start-of-day flows, the
// day's close for end-of-day flows) and prices move uniformly.
//
// Money-weighted return (MWR). The investor's own return: the annual rate r
// that makes the net present value of the dated flows and the ending value zero
// (the internal rate of return, XIRR, Actual/365):
//     sum_i a_i (1 + r)^(-(d_i - d_0)/365) = 0,
// with deposits negative, withdrawals positive and the final value positive.
// The root is found on y = ln(growth over the whole period), so that a short
// period with a large annual rate is still bracketed: NPV(y) is scanned on a
// grid over |y| <= 20 for sign changes, the bracket nearest y = 0 is refined
// with Brent's method (Brent 1973), and the result is undefined (nullopt)
// when NPV never changes sign, for example when every flow has the same sign.
// Flows that change sign more than once can have several roots; the one
// closest to zero growth is reported. Following GIPS, returns over periods
// shorter than a year are not annualised.
//
// Modified Dietz (Dietz 1968). The return of a month or a year without daily
// valuation inside it:
//     R = (V_E - V_B - F) / (V_B + sum_i w_i F_i),   w_i = (CD - D_i) / CD,
// with CD the calendar days from the start valuation (the previous period's
// last close) to the period's last close, and D_i the days from that start to
// the flow (a start-of-day flow on day d counts from the end of d - 1). It
// approximates the period's TWR and is what the calendar table shows.
//
// Benchmark. Like for like: the same dated external flows buy and sell a
// benchmark at its closes (one symbol, or the equal-weight universe rebalanced
// daily), and the benchmark account is measured with the same TWR and MWR.
//
// Rebalancing (tolerance bands as in Masters 2003 and Daryanani 2008). Targets
// are weights of the risky assets (normalised to sum to one) plus a cash
// buffer, the target weight of cash. An asset whose weight is
// more than `band` (absolute weight) from its target is traded back to target;
// assets inside their band are left alone. Cash is the balancing item: when the
// trades leave cash outside its band (or negative), the assets inside their
// bands whose gap points the right way (underweight ones to absorb excess cash,
// overweight ones to raise it) are moved toward target by a common fraction,
// chosen in closed form so that cash returns to its target. Trades smaller
// than `min_trade` are dropped. With whole shares, buys are rounded down and
// sells to the nearest share (a position whose target is zero is sold
// entirely, fractions included); the cash left over is then spent greedily,
// one share at a time, on the asset with the largest shortfall to target,
// only while a share narrows that gap and never below the cash floor. A final
// guard removes buy shares (or adds sell shares) until cash is not negative.
// With lot-aware selling, sells take the highest-cost lots first, which
// realises the least gain, and each sell reports its estimated gain.
//
// References:
//   Dietz, P. (1968). Components of a measurement model: rate of return, risk
//     and timing. Journal of Finance 23(2).
//   CFA Institute (2020). Global Investment Performance Standards (GIPS) for
//     Firms, section 2 (input data and calculation methodology), and the GIPS
//     guidance statement on calculation methodology.
//   Bacon, C. (2008). Practical Portfolio Performance Measurement and
//     Attribution, 2nd ed. Wiley, chapter 2.
//   Brent, R. (1973). Algorithms for Minimization without Derivatives.
//   IRS Publication 550, Investment Income and Expenses (holding period and
//     average basis).
//   Masters, S. (2003). Rebalancing. Journal of Portfolio Management 29(3).
//   Daryanani, G. (2008). Opportunistic rebalancing: a new paradigm for wealth
//     managers. Journal of Financial Planning 21(1).

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "qm/net/json.hpp"

namespace qm::app {

struct Dataset;  // qm/app/workspace.hpp

// ---------------------------------------------------------------------------
// Transactions
// ---------------------------------------------------------------------------

enum class TxType { buy, sell, deposit, withdrawal, dividend, fee };

const char* tx_type_name(TxType t) noexcept;
/// Canonical names only: buy, sell, deposit, withdrawal, dividend, fee.
std::optional<TxType> tx_type_from_name(std::string_view s) noexcept;
/// buy and sell carry symbol, shares, price and fee.
constexpr bool is_trade(TxType t) noexcept { return t == TxType::buy || t == TxType::sell; }
/// buy, sell and dividend name a symbol.
constexpr bool has_symbol(TxType t) noexcept { return is_trade(t) || t == TxType::dividend; }

struct Transaction {
  std::string id;  // "t<n>", unique within its portfolio; assigned by the Workspace
  std::string date;
  TxType type = TxType::deposit;
  std::string symbol;  // buy, sell, dividend
  double shares = 0;   // buy, sell: > 0
  double price = 0;    // buy, sell: > 0
  double fee = 0;      // buy, sell: >= 0
  double amount = 0;   // deposit, withdrawal, dividend, fee: > 0
  std::string note;
};

/// Signed change in cash: -(shares * price + fee) for a buy, shares * price -
/// fee for a sell, +amount for deposits and dividends, -amount otherwise.
double cash_effect(const Transaction& t) noexcept;
/// Net external flow into the portfolio: +amount for a deposit, -amount for a
/// withdrawal, 0 for everything else.
double external_flow(const Transaction& t) noexcept;

/// A ledger that cannot be replayed. index() is the position of the offending
/// transaction in the list given to replay_ledger, and the message does not
/// name it. field() is the field that failed validation ("date", "shares",
/// ...); it is empty when the transaction is valid on its own but does not
/// replay, and the message is then a phrase such as "sells 15 shares of X on
/// 2019-03-01 but only 10 are held then".
class LedgerError : public std::runtime_error {
 public:
  LedgerError(std::size_t index, const std::string& message, std::string field = {})
      : std::runtime_error(message), index_(index), field_(std::move(field)) {}
  std::size_t index() const noexcept { return index_; }
  const std::string& field() const noexcept { return field_; }

 private:
  std::size_t index_;
  std::string field_;
};

/// Dataset index of an ISO date, nullopt when it is not a trading day of `ds`.
std::optional<std::size_t> calendar_index(const Dataset& ds, std::string_view date) noexcept;

/// Checks one transaction against `ds` on its own: a date on the calendar, a
/// known symbol where one is needed, positive finite shares, price and amount,
/// a non-negative fee. Throws std::invalid_argument naming the field.
void validate_transaction(const Transaction& t, const Dataset& ds);

/// "sell 10 TECH-1 on 2019-03-01", for messages.
std::string describe_transaction(const Transaction& t);

/// Stored and served form: {"id", "date", "type", "symbol", "shares", "price",
/// "fee", "amount", "note"}, with the fields a type does not use left out.
/// With `served`, also "value" (shares * price for trades, else amount) and
/// "cash_effect".
net::Json transaction_json(const Transaction& t, bool served = false);
/// Inverse of transaction_json for stored files; throws std::invalid_argument.
Transaction transaction_from_json(const net::Json& j);

inline constexpr std::size_t kMaxTransactions = 20000;  // per portfolio

/// Request form of one transaction or an array of them (HTTP layer): "date",
/// "type" and the fields its type needs; "price" defaults to the day's close
/// and "fee" to 0; "id", "value" and "cash_effect" are ignored, and null stands
/// for a missing field. Throws net::ApiError naming the field with its path
/// (400 for a wrong JSON type, 422 for a value outside its domain).
Transaction parse_transaction(const net::Json& j, const Dataset& ds, std::string_view path);
std::vector<Transaction> parse_transactions(const net::Json& arr, const Dataset& ds, std::string_view path);

// ---------------------------------------------------------------------------
// Replay and tax lots
// ---------------------------------------------------------------------------

enum class LotMethod { fifo, lifo, hifo, average };
const char* lot_method_name(LotMethod m) noexcept;
/// fifo, lifo, hifo, average.
std::optional<LotMethod> lot_method_from_name(std::string_view s) noexcept;

struct Lot {
  std::size_t asset = 0;      // dataset index
  std::string symbol;
  std::string transaction;    // id of the opening buy
  std::int64_t open_day = 0;  // serial day number
  double shares = 0;
  double cost_per_share = 0;  // including the buy fee; the pool average under average cost
};

/// One sell, with the lots it consumed summarised.
struct RealisedSale {
  std::string transaction;
  std::string date;
  std::int64_t day = 0;
  std::size_t asset = 0;
  std::string symbol;
  double shares = 0;
  double proceeds = 0;  // shares * price - fee
  double cost = 0;      // cost basis of the shares sold
  double short_term = 0, long_term = 0;  // gain split by holding period; gain = short_term + long_term
  double gain() const noexcept { return short_term + long_term; }
};

struct LedgerReplay {
  std::vector<std::size_t> order;  // replay order: indices into the input list
  std::size_t first = 0;           // dataset index of the first transaction's date
  // Per day t = first .. n_obs - 1, at index t - first:
  std::vector<double> cash;      // at the close
  std::vector<double> value;     // cash + shares at the close
  std::vector<double> flow;      // net external flow (deposits - withdrawals)
  std::vector<double> invested;  // cumulative net external flow
  std::vector<double> shares;    // final shares per dataset asset (positions closed to 1e-9 are 0)
  double final_cash = 0;
  double deposits = 0, withdrawals = 0, dividends = 0, fees = 0;  // fees: fee transactions plus trade fees
  std::vector<Lot> open_lots;          // oldest first
  std::vector<RealisedSale> realised;  // in replay order
  std::vector<std::size_t> first_buy;  // dataset assets in order of their first purchase
};

/// Validates and replays `txs` against `ds` (see the header comment). Throws
/// LedgerError naming the first transaction that fails, in replay order.
LedgerReplay replay_ledger(const Dataset& ds, const std::vector<Transaction>& txs,
                           LotMethod method = LotMethod::fifo);

/// Consumes `shares` from `lots` (all of one asset) by `method`, updating the
/// lots in place and dropping emptied ones. Returns the cost basis of the
/// shares taken and adds their gain at `proceeds` (net) to short_term or
/// long_term by holding period at `day`. Throws std::invalid_argument when the
/// lots hold fewer shares than asked (beyond rounding).
double consume_lots(std::vector<Lot>& lots, double shares, LotMethod method, double proceeds, std::int64_t day,
                    double& short_term, double& long_term);

// ---------------------------------------------------------------------------
// Returns
// ---------------------------------------------------------------------------

enum class FlowTiming { start_of_day, end_of_day };
const char* flow_timing_name(FlowTiming f) noexcept;

/// Daily returns from closing values and same-day external flows (equal
/// lengths). A day without capital (denominator not positive) returns 0.
std::vector<double> daily_twr_returns(const std::vector<double>& values, const std::vector<double>& flows,
                                      FlowTiming timing = FlowTiming::start_of_day);

struct DatedFlow {
  std::int64_t day = 0;  // serial day number
  double amount = 0;     // investor's view: deposits negative, receipts positive
};

struct IrrResult {
  double annual = 0;  // (1 + annual)^years = 1 + total; +inf when it overflows
  double total = 0;   // growth over the whole period, minus one
  double years = 0;   // (last day - first day) / 365
};

/// XIRR of the flows (any order). nullopt when the flows span less than a day
/// or NPV has no sign change on the search grid.
std::optional<IrrResult> xirr(std::vector<DatedFlow> flows);

/// Modified Dietz return over the period from the close of `start` to the close
/// of `end` (serial days, end > start): v_begin and v_end are the values there,
/// flows are the external flows into the portfolio (deposits positive) dated
/// inside the period. nullopt when the weighted capital is not positive.
std::optional<double> modified_dietz(double v_begin, double v_end, const std::vector<DatedFlow>& flows,
                                     std::int64_t start, std::int64_t end,
                                     FlowTiming timing = FlowTiming::start_of_day);

struct CalendarYear {
  int year = 0;
  std::array<std::optional<double>, 12> months{};  // nullopt where the ledger has no data
  std::optional<double> year_return;
};

struct Drawdown {
  double max = 0;          // largest fall from a peak, as a positive fraction
  std::size_t peak = 0;    // indices into the series
  std::size_t trough = 0;
  std::optional<std::size_t> recovery;  // first index back at the peak level
};
Drawdown max_drawdown(const std::vector<double>& index);

struct ReturnSet {
  double twr_total = 0;
  std::optional<double> twr_ann;    // periods of a year or more only
  std::optional<double> mwr_total;  // nullopt when undefined
  std::optional<double> mwr_ann;    // periods of a year or more only
};

struct PerformanceOptions {
  LotMethod lot_method = LotMethod::fifo;
  FlowTiming timing = FlowTiming::start_of_day;
  std::optional<std::size_t> benchmark_asset;  // nullopt: the equal-weight universe
};

struct PerformanceResult {
  LedgerReplay replay;  // under options.lot_method
  std::size_t first = 0;
  std::int64_t period_days = 0;  // calendar days from the first date to the last
  // Per day from `first` to the dataset's last date:
  std::vector<double> value, invested, cash, flow;
  std::vector<double> twr_returns, twr_index, drawdown;  // index starts at 1 before day 0's return
  std::vector<double> benchmark_value, benchmark_returns;
  ReturnSet own, benchmark;
  Drawdown dd;                   // of twr_index (index positions are days from `first`, offset by one)
  double ann_vol = 0;            // of the daily TWR returns after the first day, x sqrt(252)
  double cash_weight_avg = 0;    // average cash / value over days with value
  std::optional<std::size_t> benchmark_exhausted;  // day a withdrawal exceeded the benchmark account
  std::vector<CalendarYear> calendar;
};

/// Everything the Performance page shows, over the days from the first
/// transaction to the dataset's last date. Throws LedgerError.
PerformanceResult measure_performance(const Dataset& ds, const std::vector<Transaction>& txs,
                                      const PerformanceOptions& opt = {});

/// Modified Dietz calendar from daily values and flows on dataset days
/// first .. first + values.size() - 1.
std::vector<CalendarYear> dietz_calendar(const Dataset& ds, std::size_t first, const std::vector<double>& values,
                                         const std::vector<double>& flows,
                                         FlowTiming timing = FlowTiming::start_of_day);

// ---------------------------------------------------------------------------
// Rebalancing
// ---------------------------------------------------------------------------

struct RebalanceOptions {
  double band = 0.02;        // absolute weight
  double min_trade = 0.0;    // currency
  double cash_buffer = 0.0;  // target cash weight
  bool whole_shares = true;
  bool lot_aware = true;                   // sells take the highest-cost lots
  LotMethod lot_method = LotMethod::fifo;  // lots taken by sells otherwise
  double cost_bps = 0.0;                   // per trade, on its value
  std::int64_t as_of_day = 0;              // for holding periods
};

struct RebalancePosition {
  std::string symbol;
  double shares = 0;
  double price = 0;        // > 0
  double target = 0;       // weight among risky assets; the targets sum to 1
  std::vector<Lot> lots;   // open lots; empty when gains are unknown
};

struct RebalanceTrade {
  std::size_t position = 0;
  bool buy = true;
  double shares = 0;  // > 0
  double value = 0;   // shares * price
  double cost = 0;
  std::optional<double> realised_gain, short_term, long_term;  // sells with lots
};

struct RebalancePlan {
  std::vector<RebalanceTrade> trades;      // in position order
  std::vector<double> target, before, after;  // weights of total value, per position
  double cash_target = 0, cash_weight_before = 0, cash_weight_after = 0;
  double value_before = 0, value_after = 0;   // after = before - costs
  double cash_before = 0, cash_after = 0;
  double traded_value = 0, est_cost = 0;
  double turnover = 0;                     // traded value / value before
  double max_dev_before = 0, max_dev_after = 0;    // max |weight - target| over positions and cash
  double distance_before = 0, distance_after = 0;  // half the sum of |weight - target|
  std::vector<std::size_t> outside_before, outside_after;  // positions outside their band
  std::vector<std::size_t> below_min_trade;  // positions whose trade was dropped by min_trade
  std::optional<double> realised_gain;       // sum over sells; nullopt when a sale has no lots
  double rounding_cash = 0;                  // cash left above target by whole-share rounding
};

/// Plans the trades (see the header comment). Throws std::invalid_argument
/// for non-positive prices, negative shares or targets, or no value.
RebalancePlan plan_rebalance(const std::vector<RebalancePosition>& positions, double cash,
                             const RebalanceOptions& opt);

// ---------------------------------------------------------------------------
// Ledgers built for the user
// ---------------------------------------------------------------------------

/// "Start a ledger from current holdings": one deposit of cash plus the
/// holdings' value at the closes of dataset day `t`, then a buy per holding at
/// those closes. Replaying it reproduces the holdings and the cash.
std::vector<Transaction> opening_ledger(const Dataset& ds, std::size_t t,
                                        const std::vector<std::pair<std::string, double>>& holdings, double cash);

inline constexpr const char* kExampleLedgerName = "Example ledger";

/// The example ledger on the demo dataset, deterministic: 10,000 deposited on
/// the first trading day of 2018 and 750 a month after that, each month's cash
/// spent on whole shares of the fund furthest below a 25/25/35/15 mix of
/// TECH-1, CONS-1, BOND-AGG and REIT-1 (1.00 fee per trade); a sale of 40% of
/// TECH-1 and a 3,000 withdrawal in July 2021; a REIT-1 dividend each December
/// (3% of the position's value); and a 30 account fee each January from 2019.
/// Throws std::invalid_argument when `demo` lacks those symbols or 2018.
std::vector<Transaction> example_ledger(const Dataset& demo);

// ---------------------------------------------------------------------------
// CSV import
// ---------------------------------------------------------------------------

struct LedgerCsvResult {
  std::vector<Transaction> transactions;
  std::vector<std::size_t> lines;  // the file line of each transaction (1-based)
  std::size_t rows_read = 0;
  std::vector<std::string> warnings;
  std::string date_format;
  char separator = ',';
};

/// Parses a transaction file: a header row naming at least date and type,
/// plus symbol, shares (or quantity, units), price, amount (or value, total),
/// fee (or commission) and note as needed, in any order and case. Separators,
/// quoting, byte-order marks, decimal commas and date formats are handled as
/// in csv_import.hpp. Type words are matched loosely (bought, purchase, sold,
/// contribution, transfer in, distribution, charge, ...). A missing price is
/// the day's close; a date that is not a trading day moves to the next one
/// within seven days (reported as a warning). Throws CsvImportError naming the
/// line of the first problem.
LedgerCsvResult parse_ledger_csv(std::string_view text, const Dataset& ds);

}  // namespace qm::app
