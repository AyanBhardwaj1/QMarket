#include "qm/app/ledger.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numeric>
#include <set>
#include <utility>

#include "qm/app/csv_import.hpp"
#include "qm/app/dates.hpp"
#include "qm/app/service_util.hpp"
#include "qm/app/workspace.hpp"
#include "qm/math/optimize.hpp"
#include "qm/net/http.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::app {

using net::Json;

namespace {

constexpr double kTradingDays = 252.0;
constexpr std::int64_t kLongTermDays = 365;  // held more than this many calendar days: long term
constexpr double kShareTol = 1e-9;           // relative tolerance on share counts

/// 10, 10.5, 0.125: up to six decimals, trailing zeros dropped.
std::string qty_text(double x) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.6f", x);
  std::string s = buf;
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s == "-0" ? "0" : s;
}

std::string money_text(double x) {
  const std::string s = svc::grouped(std::fabs(x), 2);
  return x < 0 ? "-" + s : s;
}

std::int64_t day_of(const Dataset& ds, std::size_t t) { return *dates::parse_iso(ds.dates[t]); }

std::size_t asset_of(const Dataset& ds, const Transaction& t) {
  return has_symbol(t.type) ? *ds.find(t.symbol) : std::numeric_limits<std::size_t>::max();
}

}  // namespace

// ---------------------------------------------------------------------------
// Transactions
// ---------------------------------------------------------------------------

const char* tx_type_name(TxType t) noexcept {
  switch (t) {
    case TxType::buy:
      return "buy";
    case TxType::sell:
      return "sell";
    case TxType::deposit:
      return "deposit";
    case TxType::withdrawal:
      return "withdrawal";
    case TxType::dividend:
      return "dividend";
    case TxType::fee:
      return "fee";
  }
  return "deposit";
}

std::optional<TxType> tx_type_from_name(std::string_view s) noexcept {
  for (TxType t : {TxType::buy, TxType::sell, TxType::deposit, TxType::withdrawal, TxType::dividend, TxType::fee})
    if (s == tx_type_name(t)) return t;
  return std::nullopt;
}

double cash_effect(const Transaction& t) noexcept {
  switch (t.type) {
    case TxType::buy:
      return -(t.shares * t.price + t.fee);
    case TxType::sell:
      return t.shares * t.price - t.fee;
    case TxType::deposit:
    case TxType::dividend:
      return t.amount;
    case TxType::withdrawal:
    case TxType::fee:
      return -t.amount;
  }
  return 0.0;
}

double external_flow(const Transaction& t) noexcept {
  return t.type == TxType::deposit ? t.amount : t.type == TxType::withdrawal ? -t.amount : 0.0;
}

std::optional<std::size_t> calendar_index(const Dataset& ds, std::string_view date) noexcept {
  const auto it = std::lower_bound(ds.dates.begin(), ds.dates.end(), date,
                                   [](const std::string& a, std::string_view b) { return a < b; });
  if (it == ds.dates.end() || *it != date) return std::nullopt;
  return static_cast<std::size_t>(it - ds.dates.begin());
}

void validate_transaction(const Transaction& t, const Dataset& ds) {
  auto fail = [](const std::string& field, const std::string& why) { throw std::invalid_argument(field + ": " + why); };
  if (!dates::parse_iso(t.date)) fail("date", "'" + t.date + "' is not a date in YYYY-MM-DD form");
  if (!calendar_index(ds, t.date)) {
    const auto it = std::lower_bound(ds.dates.begin(), ds.dates.end(), t.date);
    std::string hint;
    if (it == ds.dates.begin())
      hint = "; the dataset starts on " + ds.dates.front();
    else if (it == ds.dates.end())
      hint = "; the dataset ends on " + ds.dates.back();
    else
      hint = "; the nearest trading days are " + *(it - 1) + " and " + *it;
    fail("date", "'" + t.date + "' is not a trading day of dataset '" + ds.id + "'" + hint);
  }
  if (has_symbol(t.type)) {
    if (t.symbol.empty()) fail("symbol", std::string("a ") + tx_type_name(t.type) + " needs a symbol");
    if (!ds.find(t.symbol)) fail("symbol", "unknown symbol '" + t.symbol + "' in dataset '" + ds.id + "'");
  }
  if (is_trade(t.type)) {
    if (!(std::isfinite(t.shares) && t.shares > 0.0)) fail("shares", "must be a positive number");
    if (!(std::isfinite(t.price) && t.price > 0.0)) fail("price", "must be a positive number");
    if (!(std::isfinite(t.fee) && t.fee >= 0.0)) fail("fee", "must be zero or positive");
  } else if (!(std::isfinite(t.amount) && t.amount > 0.0)) {
    fail("amount", "must be a positive number");
  }
}

std::string describe_transaction(const Transaction& t) {
  std::string s = tx_type_name(t.type);
  if (is_trade(t.type))
    s += " " + qty_text(t.shares) + " " + t.symbol;
  else if (t.type == TxType::dividend)
    s += " of " + money_text(t.amount) + " on " + t.symbol;
  else
    s += " of " + money_text(t.amount);
  return s + " on " + t.date;
}

Json transaction_json(const Transaction& t, bool served) {
  Json j = Json::object();
  j["id"] = t.id;
  j["date"] = t.date;
  j["type"] = tx_type_name(t.type);
  if (has_symbol(t.type)) j["symbol"] = t.symbol;
  if (is_trade(t.type)) {
    j["shares"] = t.shares;
    j["price"] = t.price;
    j["fee"] = t.fee;
  } else {
    j["amount"] = t.amount;
  }
  if (!t.note.empty()) j["note"] = t.note;
  if (served) {
    if (!has_symbol(t.type)) j["symbol"] = Json();
    if (!is_trade(t.type)) {
      j["shares"] = Json();
      j["price"] = Json();
      j["fee"] = 0.0;
    }
    if (t.note.empty()) j["note"] = "";
    j["value"] = svc::num(is_trade(t.type) ? t.shares * t.price : t.amount);
    j["cash_effect"] = svc::num(cash_effect(t));
  }
  return j;
}

Transaction transaction_from_json(const Json& j) {
  if (!j.is_object()) throw std::invalid_argument("a transaction must be an object");
  Transaction t;
  t.id = j.string_or("id", "");
  t.date = j.string_or("date", "");
  const auto type = tx_type_from_name(j.string_or("type", ""));
  if (!type) throw std::invalid_argument("unknown transaction type '" + j.string_or("type", "") + "'");
  t.type = *type;
  t.symbol = j.string_or("symbol", "");
  t.shares = j.number_or("shares", 0.0);
  t.price = j.number_or("price", 0.0);
  t.fee = j.number_or("fee", 0.0);
  t.amount = j.number_or("amount", 0.0);
  t.note = j.string_or("note", "");
  if (!has_symbol(t.type)) t.symbol.clear();
  if (!is_trade(t.type)) t.shares = t.price = t.fee = 0.0;
  if (is_trade(t.type)) t.amount = 0.0;
  return t;
}

Transaction parse_transaction(const Json& j, const Dataset& ds, std::string_view path) {
  const std::string p(path);
  auto f = [&](const char* key) { return svc::field_path(p, key); };
  if (!j.is_object()) svc::type_error(p.empty() ? "body" : p, "a transaction object with 'date' and 'type'");
  Transaction t;
  const std::string type = svc::lower(svc::required_string(j, "type", 20, p));
  const auto tt = tx_type_from_name(type);
  if (!tt) svc::value_error(f("type"), "'" + type + "' is not one of buy, sell, deposit, withdrawal, dividend, fee");
  t.type = *tt;
  t.date = std::string(svc::trim(svc::required_string(j, "date", 32, p)));
  if (!dates::parse_iso(t.date)) svc::value_error(f("date"), "'" + t.date + "' is not a date in YYYY-MM-DD form");
  const auto at = calendar_index(ds, t.date);
  if (!at) {
    try {
      validate_transaction(t, ds);  // builds the message with the nearest trading days
    } catch (const std::invalid_argument& e) {
      const std::string m = e.what();
      svc::value_error(f("date"), m.substr(m.find(": ") + 2));
    }
  }
  t.note = svc::string_field(j, "note", "", 200, p);
  auto absent = [&](const char* key) {
    const Json* v = j.find(key);
    return !v || v->is_null();
  };
  if (has_symbol(t.type)) {
    t.symbol = std::string(svc::trim(svc::required_string(j, "symbol", 64, p)));
    if (!ds.find(t.symbol))
      svc::value_error(f("symbol"), "unknown symbol '" + t.symbol + "' in dataset '" + ds.id + "'");
  }
  if (is_trade(t.type)) {
    if (absent("shares")) throw net::ApiError::bad_request("missing required field '" + f("shares") + "'");
    t.shares = svc::number_field(j, "shares", 0.0, 0.0, 1e12, p);
    if (!(t.shares > 0.0)) svc::value_error(f("shares"), "must be a positive number");
    const auto px = svc::optional_number(j, "price", 0.0, 1e12, p);
    if (px && !(*px > 0.0)) svc::value_error(f("price"), "must be a positive number");
    t.price = px ? *px : ds.prices[*ds.find(t.symbol)][*at];
    t.fee = svc::number_field(j, "fee", 0.0, 0.0, 1e12, p);
  } else {
    if (absent("amount")) throw net::ApiError::bad_request("missing required field '" + f("amount") + "'");
    t.amount = svc::number_field(j, "amount", 0.0, 0.0, 1e15, p);
    if (!(t.amount > 0.0)) svc::value_error(f("amount"), "must be a positive number");
    if (svc::number_field(j, "fee", 0.0, 0.0, 1e12, p) != 0.0)
      svc::value_error(f("fee"), "only buys and sells carry a fee; record other costs as a 'fee' transaction");
  }
  return t;
}

std::vector<Transaction> parse_transactions(const Json& arr, const Dataset& ds, std::string_view path) {
  if (!arr.is_array()) svc::type_error(path, "an array of transactions");
  if (arr.size() > kMaxTransactions)
    svc::value_error(path, "at most " + std::to_string(kMaxTransactions) + " transactions are allowed");
  std::vector<Transaction> out;
  out.reserve(arr.size());
  for (std::size_t k = 0; k < arr.size(); ++k)
    out.push_back(parse_transaction(arr.at(k), ds, std::string(path) + "[" + std::to_string(k) + "]"));
  return out;
}

// ---------------------------------------------------------------------------
// Lots and replay
// ---------------------------------------------------------------------------

const char* lot_method_name(LotMethod m) noexcept {
  switch (m) {
    case LotMethod::fifo:
      return "fifo";
    case LotMethod::lifo:
      return "lifo";
    case LotMethod::hifo:
      return "hifo";
    case LotMethod::average:
      return "average";
  }
  return "fifo";
}

std::optional<LotMethod> lot_method_from_name(std::string_view s) noexcept {
  for (LotMethod m : {LotMethod::fifo, LotMethod::lifo, LotMethod::hifo, LotMethod::average})
    if (s == lot_method_name(m)) return m;
  return std::nullopt;
}

double consume_lots(std::vector<Lot>& lots, double shares, LotMethod method, double proceeds, std::int64_t day,
                    double& short_term, double& long_term) {
  double held = 0.0;
  for (const Lot& l : lots) held += l.shares;
  const double tol = kShareTol * std::max(1.0, held);
  if (shares > held + tol)
    throw std::invalid_argument("the lots hold " + qty_text(held) + " shares, fewer than the " + qty_text(shares) +
                                " sold");
  std::vector<std::size_t> order(lots.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  if (method == LotMethod::lifo) std::reverse(order.begin(), order.end());
  if (method == LotMethod::hifo)
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return lots[a].cost_per_share > lots[b].cost_per_share; });
  const bool all = shares >= held - tol;
  const double per_share = shares > 0.0 ? proceeds / shares : 0.0;
  double remaining = all ? held : shares, cost = 0.0;
  for (std::size_t i : order) {
    if (remaining <= 0.0) break;
    Lot& l = lots[i];
    const double take = (all || remaining >= l.shares - tol) ? std::min(l.shares, remaining + tol) : remaining;
    const double basis = take * l.cost_per_share;
    const double gain = take * per_share - basis;
    (day - l.open_day > kLongTermDays ? long_term : short_term) += gain;
    cost += basis;
    l.shares -= take;
    remaining -= take;
    if (l.shares <= tol) l.shares = 0.0;
  }
  lots.erase(std::remove_if(lots.begin(), lots.end(), [](const Lot& l) { return l.shares <= 0.0; }), lots.end());
  return cost;
}

LedgerReplay replay_ledger(const Dataset& ds, const std::vector<Transaction>& txs, LotMethod method) {
  const std::size_t n = txs.size(), T = ds.n_obs(), A = ds.n_assets();
  LedgerReplay R;
  R.shares.assign(A, 0.0);
  std::vector<std::size_t> t_of(n);
  for (std::size_t k = 0; k < n; ++k) {
    try {
      validate_transaction(txs[k], ds);
    } catch (const std::invalid_argument& e) {
      const std::string m = e.what();
      const std::size_t colon = m.find(": ");
      if (colon == std::string::npos) throw LedgerError(k, m);
      throw LedgerError(k, m.substr(colon + 2), m.substr(0, colon));
    }
    t_of[k] = *calendar_index(ds, txs[k].date);
  }
  R.order.resize(n);
  std::iota(R.order.begin(), R.order.end(), std::size_t{0});
  std::stable_sort(R.order.begin(), R.order.end(), [&](std::size_t a, std::size_t b) { return t_of[a] < t_of[b]; });
  if (n == 0) {
    R.first = T;
    return R;
  }
  R.first = t_of[R.order.front()];
  const std::size_t days = T - R.first;
  R.cash.resize(days);
  R.value.resize(days);
  R.flow.assign(days, 0.0);
  R.invested.resize(days);

  std::vector<std::vector<Lot>> lots(A);
  std::vector<bool> bought(A, false);
  double cash = 0.0, invested = 0.0, gross = 0.0;
  std::size_t p = 0;
  for (std::size_t t = R.first; t < T; ++t) {
    const std::size_t k_day = t - R.first;
    std::optional<std::size_t> last;
    const std::int64_t day = p < n && t_of[R.order[p]] == t ? day_of(ds, t) : 0;
    while (p < n && t_of[R.order[p]] == t) {
      const std::size_t k = R.order[p++];
      const Transaction& x = txs[k];
      const std::size_t a = asset_of(ds, x);
      switch (x.type) {
        case TxType::buy: {
          const double cost = x.shares * x.price + x.fee;
          cash -= cost;
          R.shares[a] += x.shares;
          R.fees += x.fee;
          lots[a].push_back({a, x.symbol, x.id, day, x.shares, cost / x.shares});
          if (method == LotMethod::average) {
            double sh = 0.0, basis = 0.0;
            for (const Lot& l : lots[a]) sh += l.shares, basis += l.shares * l.cost_per_share;
            for (Lot& l : lots[a]) l.cost_per_share = basis / sh;
          }
          if (!bought[a]) bought[a] = true, R.first_buy.push_back(a);
          break;
        }
        case TxType::sell: {
          const double held = R.shares[a];
          if (x.shares > held + kShareTol * std::max(1.0, held))
            throw LedgerError(k, "sells " + qty_text(x.shares) + " shares of " + x.symbol + " on " + x.date +
                                     " but only " + qty_text(held) + " are held then");
          const double sh = std::min(x.shares, held);
          const double proceeds = sh * x.price - x.fee;
          cash += proceeds;
          R.fees += x.fee;
          RealisedSale s;
          s.transaction = x.id;
          s.date = x.date;
          s.day = day;
          s.asset = a;
          s.symbol = x.symbol;
          s.shares = sh;
          s.proceeds = proceeds;
          s.cost = consume_lots(lots[a], sh, method, proceeds, day, s.short_term, s.long_term);
          R.realised.push_back(std::move(s));
          R.shares[a] = held - sh;
          if (R.shares[a] <= kShareTol * std::max(1.0, held)) {
            R.shares[a] = 0.0;
            lots[a].clear();
          }
          break;
        }
        case TxType::deposit:
          cash += x.amount;
          invested += x.amount;
          R.flow[k_day] += x.amount;
          R.deposits += x.amount;
          break;
        case TxType::withdrawal:
          cash -= x.amount;
          invested -= x.amount;
          R.flow[k_day] -= x.amount;
          R.withdrawals += x.amount;
          break;
        case TxType::dividend:
          cash += x.amount;
          R.dividends += x.amount;
          break;
        case TxType::fee:
          cash -= x.amount;
          R.fees += x.amount;
          break;
      }
      gross += std::fabs(cash_effect(x));
      last = k;
    }
    if (last) {
      // Cash is checked at the close: within a day a sale may follow the buy it funds.
      if (cash < -1e-9 * std::max(1.0, gross))
        throw LedgerError(*last, "leaves cash at " + money_text(cash) + " at the close of " + ds.dates[t] +
                                     "; the ledger has no borrowing, so add a deposit or a sale on or before that day");
      if (cash < 0.0) cash = 0.0;
    }
    double v = cash;
    for (std::size_t a = 0; a < A; ++a)
      if (R.shares[a] != 0.0) v += R.shares[a] * ds.prices[a][t];
    R.cash[k_day] = cash;
    R.value[k_day] = v;
    R.invested[k_day] = invested;
  }
  R.final_cash = cash;
  for (const auto& ls : lots)
    for (const Lot& l : ls) R.open_lots.push_back(l);
  std::stable_sort(R.open_lots.begin(), R.open_lots.end(),
                   [](const Lot& a, const Lot& b) { return a.open_day < b.open_day; });
  return R;
}

// ---------------------------------------------------------------------------
// Returns
// ---------------------------------------------------------------------------

const char* flow_timing_name(FlowTiming f) noexcept {
  return f == FlowTiming::end_of_day ? "end_of_day" : "start_of_day";
}

std::vector<double> daily_twr_returns(const std::vector<double>& values, const std::vector<double>& flows,
                                      FlowTiming timing) {
  if (values.size() != flows.size()) throw std::invalid_argument("values and flows must have the same length");
  std::vector<double> r(values.size(), 0.0);
  double prev = 0.0;
  for (std::size_t k = 0; k < values.size(); ++k) {
    const double scale = std::max({1.0, std::fabs(prev), std::fabs(flows[k])});
    if (timing == FlowTiming::start_of_day) {
      const double base = prev + flows[k];
      if (base > 1e-12 * scale) r[k] = values[k] / base - 1.0;
    } else if (prev > 1e-12 * scale) {
      r[k] = (values[k] - flows[k]) / prev - 1.0;
    }
    prev = values[k];
  }
  return r;
}

std::optional<IrrResult> xirr(std::vector<DatedFlow> flows) {
  flows.erase(std::remove_if(flows.begin(), flows.end(), [](const DatedFlow& f) { return f.amount == 0.0; }),
              flows.end());
  if (flows.size() < 2) return std::nullopt;
  std::stable_sort(flows.begin(), flows.end(), [](const DatedFlow& a, const DatedFlow& b) { return a.day < b.day; });
  const std::int64_t span = flows.back().day - flows.front().day;
  if (span < 1) return std::nullopt;
  bool pos = false, neg = false;
  double scale = 0.0;
  for (const DatedFlow& f : flows) {
    pos = pos || f.amount > 0.0;
    neg = neg || f.amount < 0.0;
    scale = std::max(scale, std::fabs(f.amount));
  }
  if (!pos || !neg) return std::nullopt;
  // NPV as a function of y, the log growth over the whole span: discounting the
  // flow at fraction s of the span by exp(-y s) is (1 + r)^(-years s).
  std::vector<double> s(flows.size()), a(flows.size());
  for (std::size_t i = 0; i < flows.size(); ++i) {
    s[i] = static_cast<double>(flows[i].day - flows.front().day) / static_cast<double>(span);
    a[i] = flows[i].amount / scale;
  }
  auto npv = [&](double y) {
    double v = 0.0;
    for (std::size_t i = 0; i < s.size(); ++i) v += a[i] * std::exp(-y * s[i]);
    return v;
  };
  constexpr double kLimit = 20.0, kStep = 0.05;
  const int steps = static_cast<int>(std::lround(2.0 * kLimit / kStep));
  std::optional<double> best;
  double prev_y = -kLimit, prev_v = npv(prev_y);
  auto consider = [&](double y) {
    if (!best || std::fabs(y) < std::fabs(*best)) best = y;
  };
  if (prev_v == 0.0) consider(prev_y);
  for (int i = 1; i <= steps; ++i) {
    const double y = -kLimit + kStep * i, v = npv(y);
    if (v == 0.0) {
      consider(y);
    } else if ((v > 0.0) != (prev_v > 0.0) && prev_v != 0.0) {
      // Only refine a bracket that could beat the best root found so far.
      if (!best || std::min(std::fabs(prev_y), std::fabs(y)) < std::fabs(*best))
        consider(math::brent_root(npv, prev_y, y, 1e-14));
    }
    prev_y = y;
    prev_v = v;
  }
  if (!best) return std::nullopt;
  IrrResult res;
  res.years = static_cast<double>(span) / 365.0;
  res.total = std::expm1(*best);
  const double x = *best / res.years;
  res.annual = x > 700.0 ? std::numeric_limits<double>::infinity() : std::expm1(x);
  return res;
}

std::optional<double> modified_dietz(double v_begin, double v_end, const std::vector<DatedFlow>& flows,
                                     std::int64_t start, std::int64_t end, FlowTiming timing) {
  if (end <= start) return std::nullopt;
  const double cd = static_cast<double>(end - start);
  double f = 0.0, weighted = 0.0;
  for (const DatedFlow& fl : flows) {
    // Days from the start valuation to the flow: a start-of-day flow on day d
    // happens at the end of day d - 1.
    const double elapsed = static_cast<double>(fl.day - start) - (timing == FlowTiming::start_of_day ? 1.0 : 0.0);
    const double w = std::clamp((cd - elapsed) / cd, 0.0, 1.0);
    f += fl.amount;
    weighted += w * fl.amount;
  }
  const double denom = v_begin + weighted;
  const double scale = std::max({1.0, std::fabs(v_begin), std::fabs(v_end)});
  if (!(denom > 1e-9 * scale)) return std::nullopt;
  return (v_end - v_begin - f) / denom;
}

std::vector<CalendarYear> dietz_calendar(const Dataset& ds, std::size_t first, const std::vector<double>& values,
                                         const std::vector<double>& flows, FlowTiming timing) {
  std::vector<CalendarYear> out;
  const std::size_t n = values.size();
  if (n == 0 || flows.size() != n || first + n > ds.n_obs()) return out;
  std::vector<std::int64_t> day(n);
  std::vector<dates::Civil> civ(n);
  for (std::size_t k = 0; k < n; ++k) {
    day[k] = day_of(ds, first + k);
    civ[k] = dates::to_civil(day[k]);
  }
  // Return over days [k0, k1] of the ledger, valued from the close before k0.
  auto period = [&](std::size_t k0, std::size_t k1) {
    const double vb = k0 > 0 ? values[k0 - 1] : 0.0;
    const std::int64_t start = k0 > 0 ? day[k0 - 1] : day[0] - 1;
    std::vector<DatedFlow> fl;
    for (std::size_t k = k0; k <= k1; ++k)
      if (flows[k] != 0.0) fl.push_back({day[k], flows[k]});
    return modified_dietz(vb, values[k1], fl, start, day[k1], timing);
  };
  for (int y = civ.front().y; y <= civ.back().y; ++y) out.push_back({y, {}, std::nullopt});
  std::size_t k = 0;
  while (k < n) {
    std::size_t e = k;
    while (e + 1 < n && civ[e + 1].y == civ[k].y && civ[e + 1].m == civ[k].m) ++e;
    out[static_cast<std::size_t>(civ[k].y - civ.front().y)].months[civ[k].m - 1] = period(k, e);
    k = e + 1;
  }
  k = 0;
  while (k < n) {
    std::size_t e = k;
    while (e + 1 < n && civ[e + 1].y == civ[k].y) ++e;
    out[static_cast<std::size_t>(civ[k].y - civ.front().y)].year_return = period(k, e);
    k = e + 1;
  }
  return out;
}

Drawdown max_drawdown(const std::vector<double>& index) {
  Drawdown d;
  if (index.empty()) return d;
  std::size_t peak = 0;
  for (std::size_t t = 1; t < index.size(); ++t) {
    if (index[t] > index[peak]) peak = t;
    const double dd = index[peak] > 0.0 ? 1.0 - index[t] / index[peak] : 0.0;
    if (dd > d.max) d.max = dd, d.peak = peak, d.trough = t;
  }
  if (d.max > 0.0)
    for (std::size_t t = d.trough + 1; t < index.size(); ++t)
      if (index[t] >= index[d.peak]) {
        d.recovery = t;
        break;
      }
  return d;
}

namespace {

ReturnSet return_set(const std::vector<double>& returns, const std::vector<double>& values,
                     const std::vector<double>& flows, const Dataset& ds, std::size_t first, std::int64_t period_days) {
  ReturnSet rs;
  double growth = 1.0;
  for (double r : returns) growth *= 1.0 + r;
  rs.twr_total = growth - 1.0;
  const bool annualise = period_days >= 365;
  if (annualise) rs.twr_ann = std::pow(growth, 365.0 / static_cast<double>(period_days)) - 1.0;
  std::vector<DatedFlow> fl;
  for (std::size_t k = 0; k < flows.size(); ++k)
    if (flows[k] != 0.0) fl.push_back({day_of(ds, first + k), -flows[k]});
  if (!values.empty()) fl.push_back({day_of(ds, first + values.size() - 1), values.back()});
  if (const auto irr = xirr(std::move(fl))) {
    rs.mwr_total = irr->total;
    if (annualise && std::isfinite(irr->annual)) rs.mwr_ann = irr->annual;
  }
  return rs;
}

}  // namespace

PerformanceResult measure_performance(const Dataset& ds, const std::vector<Transaction>& txs,
                                      const PerformanceOptions& opt) {
  if (txs.empty()) throw std::invalid_argument("the ledger has no transactions");
  if (opt.benchmark_asset && *opt.benchmark_asset >= ds.n_assets())
    throw std::invalid_argument("benchmark asset out of range");
  PerformanceResult P;
  P.replay = replay_ledger(ds, txs, opt.lot_method);
  const LedgerReplay& R = P.replay;
  const std::size_t T = ds.n_obs(), first = R.first, days = T - first;
  P.first = first;
  P.value = R.value;
  P.invested = R.invested;
  P.cash = R.cash;
  P.flow = R.flow;
  P.period_days = day_of(ds, T - 1) - day_of(ds, first);

  P.twr_returns = daily_twr_returns(P.value, P.flow, opt.timing);
  P.twr_index.resize(days);
  P.drawdown.resize(days);
  double idx = 1.0, peak = 1.0;
  for (std::size_t k = 0; k < days; ++k) {
    idx *= 1.0 + P.twr_returns[k];
    peak = std::max(peak, idx);
    P.twr_index[k] = idx;
    P.drawdown[k] = idx / peak - 1.0;
  }
  P.dd = max_drawdown(P.twr_index);
  if (days > 2) {
    const std::vector<double> tail(P.twr_returns.begin() + 1, P.twr_returns.end());
    P.ann_vol = stats::stddev(tail) * std::sqrt(kTradingDays);
  }
  double cw = 0.0;
  std::size_t cw_n = 0;
  for (std::size_t k = 0; k < days; ++k)
    if (P.value[k] > 0.0) cw += P.cash[k] / P.value[k], ++cw_n;
  P.cash_weight_avg = cw_n ? cw / static_cast<double>(cw_n) : 0.0;
  P.own = return_set(P.twr_returns, P.value, P.flow, ds, first, P.period_days);

  // Benchmark: a price series from the first day, bought and sold with the same flows at its closes.
  std::vector<double> bp(days);
  if (opt.benchmark_asset) {
    for (std::size_t k = 0; k < days; ++k) bp[k] = ds.prices[*opt.benchmark_asset][first + k];
  } else {
    bp[0] = 1.0;
    const double na = static_cast<double>(ds.n_assets());
    for (std::size_t k = 1; k < days; ++k) {
      double r = 0.0;
      for (std::size_t a = 0; a < ds.n_assets(); ++a) r += ds.prices[a][first + k] / ds.prices[a][first + k - 1] - 1.0;
      bp[k] = bp[k - 1] * (1.0 + r / na);
    }
  }
  P.benchmark_value.resize(days);
  double units = 0.0;
  for (std::size_t k = 0; k < days; ++k) {
    units += P.flow[k] / bp[k];
    if (units < 0.0) {
      if (!P.benchmark_exhausted && units * bp[k] < -1e-9 * std::max(1.0, std::fabs(P.flow[k])))
        P.benchmark_exhausted = k;
      units = 0.0;
    }
    P.benchmark_value[k] = units * bp[k];
  }
  P.benchmark_returns = daily_twr_returns(P.benchmark_value, P.flow, opt.timing);
  P.benchmark = return_set(P.benchmark_returns, P.benchmark_value, P.flow, ds, first, P.period_days);
  P.calendar = dietz_calendar(ds, first, P.value, P.flow, opt.timing);
  return P;
}

// ---------------------------------------------------------------------------
// Rebalancing
// ---------------------------------------------------------------------------

RebalancePlan plan_rebalance(const std::vector<RebalancePosition>& pos, double cash, const RebalanceOptions& opt) {
  const std::size_t n = pos.size();
  if (!(std::isfinite(cash) && cash >= 0.0)) throw std::invalid_argument("cash must be zero or positive");
  if (!(opt.band >= 0.0 && opt.min_trade >= 0.0 && opt.cash_buffer >= 0.0 && opt.cash_buffer < 1.0 &&
        opt.cost_bps >= 0.0))
    throw std::invalid_argument("invalid rebalance options");
  double tsum = 0.0, invested = 0.0;
  for (const RebalancePosition& p : pos) {
    if (!(std::isfinite(p.price) && p.price > 0.0))
      throw std::invalid_argument(p.symbol + ": the price must be positive");
    if (!(std::isfinite(p.shares) && p.shares >= 0.0)) throw std::invalid_argument(p.symbol + ": negative shares");
    if (!(std::isfinite(p.target) && p.target >= 0.0)) throw std::invalid_argument(p.symbol + ": negative target");
    tsum += p.target;
    invested += p.shares * p.price;
  }
  if (!(tsum > 0.0)) throw std::invalid_argument("the target weights must sum to a positive number");
  const double V = invested + cash;
  if (!(V > 0.0)) throw std::invalid_argument("the portfolio has no value");
  const double c = opt.cost_bps / 1e4, band = opt.band, b = opt.cash_buffer;
  const double eps = 1e-12 * V;

  RebalancePlan plan;
  plan.value_before = V;
  plan.cash_before = cash;
  plan.cash_target = b;
  plan.cash_weight_before = cash / V;
  std::vector<double> v(n), T(n), x(n);
  plan.target.resize(n);
  plan.before.resize(n);
  std::vector<bool> breached(n, false);
  for (std::size_t i = 0; i < n; ++i) {
    v[i] = pos[i].shares * pos[i].price;
    plan.target[i] = (1.0 - b) * pos[i].target / tsum;
    T[i] = plan.target[i] * V;
    plan.before[i] = v[i] / V;
    breached[i] = std::fabs(v[i] - T[i]) > band * V + eps;
    if (breached[i]) plan.outside_before.push_back(i);
  }
  const double Tc = b * V;
  const bool cash_outside = std::fabs(cash - Tc) > band * V + eps;

  // --- fractional plan ------------------------------------------------------
  x = v;
  auto cash_of = [&](const std::vector<double>& xs) {
    double C = cash;
    for (std::size_t i = 0; i < n; ++i) {
      const double d = xs[i] - v[i];
      C -= d + c * std::fabs(d);
    }
    return C;
  };
  if (!plan.outside_before.empty() || cash_outside) {
    for (std::size_t i : plan.outside_before) x[i] = T[i];
    const double C1 = cash_of(x);
    const bool c_out = C1 < 0.0 || std::fabs(C1 - Tc) > band * V + eps;
    if (c_out && C1 > Tc) {
      // Excess cash: buy the underweight assets inside their bands, a common share of each gap.
      double G = 0.0;
      for (std::size_t i = 0; i < n; ++i)
        if (!breached[i] && T[i] > x[i]) G += T[i] - x[i];
      if (G > 0.0) {
        const double lambda = std::min(1.0, (C1 - Tc) / ((1.0 + c) * G));
        for (std::size_t i = 0; i < n; ++i)
          if (!breached[i] && T[i] > x[i]) x[i] += lambda * (T[i] - x[i]);
      }
    } else if (c_out) {
      // Short of cash: sell the overweight assets inside their bands.
      double G = 0.0;
      for (std::size_t i = 0; i < n; ++i)
        if (!breached[i] && x[i] > T[i]) G += x[i] - T[i];
      if (G > 0.0) {
        const double lambda = std::min(1.0, (Tc - C1) / ((1.0 - c) * G));
        for (std::size_t i = 0; i < n; ++i)
          if (!breached[i] && x[i] > T[i]) x[i] -= lambda * (x[i] - T[i]);
      }
    }
  }
  std::vector<double> delta(n);
  for (std::size_t i = 0; i < n; ++i) {
    delta[i] = x[i] - v[i];
    if (std::fabs(delta[i]) <= 1e-9 * V) delta[i] = 0.0;
    if (delta[i] != 0.0 && std::fabs(delta[i]) < opt.min_trade) {
      delta[i] = 0.0;
      plan.below_min_trade.push_back(i);
    }
  }
  const std::vector<double> planned = delta;  // the trades the fractional plan wants

  // --- shares -----------------------------------------------------------------
  std::vector<double> q(n, 0.0);
  double cash_after = cash;
  auto trade_cash = [&](std::size_t i, double qi) {
    const double val = qi * pos[i].price;
    return -(val + c * std::fabs(val));
  };
  if (opt.whole_shares) {
    for (std::size_t i = 0; i < n; ++i) {
      if (delta[i] == 0.0) continue;
      const double qf = delta[i] / pos[i].price;
      if (qf > 0.0) {
        q[i] = std::floor(qf + 1e-9);
      } else if (x[i] <= 1e-9 * V) {
        q[i] = -pos[i].shares;  // the target is zero: sell everything, fractions included
      } else {
        q[i] = -std::min(pos[i].shares, std::round(-qf));
      }
      if (q[i] != 0.0 && std::fabs(q[i]) * pos[i].price < opt.min_trade) {
        q[i] = 0.0;
        plan.below_min_trade.push_back(i);
      }
    }
    for (std::size_t i = 0; i < n; ++i) cash_after += trade_cash(i, q[i]);
    // Spend what rounding left over, one share at a time, where a share narrows the largest gap.
    const double floor_cash = std::max(0.0, Tc);
    for (int guard = 0; guard < 1000000; ++guard) {
      std::optional<std::size_t> best;
      double best_gap = 0.0;
      for (std::size_t i = 0; i < n; ++i) {
        if (planned[i] == 0.0 || pos[i].target <= 0.0) continue;
        const double px = pos[i].price;
        const double gap = T[i] - (pos[i].shares + q[i]) * px;
        if (gap <= 0.5 * px) continue;
        const double spend = q[i] >= 0.0 ? px * (1.0 + c) : px * (1.0 - c);
        if (cash_after - spend < floor_cash - eps) continue;
        if (q[i] == 0.0 && px < opt.min_trade) continue;
        if (!best || gap > best_gap) best = i, best_gap = gap;
      }
      if (!best) break;
      const std::size_t i = *best;
      cash_after -= trade_cash(i, q[i]);
      q[i] += 1.0;
      if (std::fabs(q[i]) < 1e-12) q[i] = 0.0;
      cash_after += trade_cash(i, q[i]);
    }
    // Guard: never overdraw cash. Undo buy shares, most overweight first; then sell more.
    for (int guard = 0; guard < 1000000 && cash_after < -eps; ++guard) {
      std::optional<std::size_t> pick;
      double worst = 0.0;
      for (std::size_t i = 0; i < n; ++i) {
        if (q[i] < 1.0) continue;
        const double over = (pos[i].shares + q[i]) * pos[i].price - T[i];
        if (!pick || over > worst) pick = i, worst = over;
      }
      if (!pick) {
        for (std::size_t i = 0; i < n; ++i) {
          if (pos[i].shares + q[i] < 1.0) continue;
          const double over = (pos[i].shares + q[i]) * pos[i].price - T[i];
          if (!pick || over > worst) pick = i, worst = over;
        }
      }
      if (!pick) break;
      const std::size_t i = *pick;
      cash_after -= trade_cash(i, q[i]);
      q[i] -= 1.0;
      if (std::fabs(q[i]) < 1e-12) q[i] = 0.0;
      cash_after += trade_cash(i, q[i]);
    }
  } else {
    for (std::size_t i = 0; i < n; ++i) cash_after -= delta[i] + c * std::fabs(delta[i]);
    if (cash_after < 0.0) {
      double buys = 0.0;
      for (std::size_t i = 0; i < n; ++i)
        if (delta[i] > 0.0) buys += delta[i] * (1.0 + c);
      const double phi = buys > 0.0 ? std::max(0.0, (buys + cash_after) / buys) : 1.0;
      cash_after = cash;
      for (std::size_t i = 0; i < n; ++i) {
        if (delta[i] > 0.0) delta[i] *= phi;
        cash_after -= delta[i] + c * std::fabs(delta[i]);
      }
    }
    for (std::size_t i = 0; i < n; ++i) q[i] = delta[i] / pos[i].price;
  }
  if (cash_after < 0.0 && cash_after > -1e-6 * V) cash_after = 0.0;

  // --- trades and the result --------------------------------------------------
  bool gains_known = true;
  double gains = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    if (std::fabs(q[i]) <= 1e-12) continue;
    RebalanceTrade tr;
    tr.position = i;
    tr.buy = q[i] > 0.0;
    tr.shares = std::fabs(q[i]);
    tr.value = tr.shares * pos[i].price;
    tr.cost = c * tr.value;
    if (!tr.buy) {
      if (pos[i].lots.empty()) {
        gains_known = false;
      } else {
        std::vector<Lot> lots = pos[i].lots;
        double st = 0.0, lt = 0.0;
        try {
          consume_lots(lots, tr.shares, opt.lot_aware ? LotMethod::hifo : opt.lot_method, tr.value - tr.cost,
                       opt.as_of_day, st, lt);
          tr.short_term = st;
          tr.long_term = lt;
          tr.realised_gain = st + lt;
          gains += st + lt;
        } catch (const std::invalid_argument&) {
          gains_known = false;
        }
      }
    }
    plan.traded_value += tr.value;
    plan.est_cost += tr.cost;
    plan.trades.push_back(tr);
  }
  bool any_sell = false;
  for (const RebalanceTrade& tr : plan.trades) any_sell = any_sell || !tr.buy;
  if (gains_known) plan.realised_gain = any_sell ? gains : 0.0;
  plan.cash_after = cash_after;
  double invested_after = 0.0;
  std::vector<double> va(n);
  for (std::size_t i = 0; i < n; ++i) {
    va[i] = (pos[i].shares + q[i]) * pos[i].price;
    invested_after += va[i];
  }
  const double Va = invested_after + cash_after;
  plan.value_after = Va;
  plan.after.resize(n);
  for (std::size_t i = 0; i < n; ++i) plan.after[i] = Va > 0.0 ? va[i] / Va : 0.0;
  plan.cash_weight_after = Va > 0.0 ? cash_after / Va : 0.0;
  plan.turnover = plan.traded_value / V;
  auto deviations = [&](const std::vector<double>& w, double cw, double& mx, double& dist) {
    mx = std::fabs(cw - b);
    dist = std::fabs(cw - b);
    for (std::size_t i = 0; i < n; ++i) {
      const double d = std::fabs(w[i] - plan.target[i]);
      mx = std::max(mx, d);
      dist += d;
    }
    dist *= 0.5;
  };
  deviations(plan.before, plan.cash_weight_before, plan.max_dev_before, plan.distance_before);
  deviations(plan.after, plan.cash_weight_after, plan.max_dev_after, plan.distance_after);
  for (std::size_t i = 0; i < n; ++i)
    if (std::fabs(plan.after[i] - plan.target[i]) > band + 1e-9) plan.outside_after.push_back(i);
  if (opt.whole_shares) plan.rounding_cash = std::max(0.0, cash_after - b * Va);
  std::sort(plan.below_min_trade.begin(), plan.below_min_trade.end());
  plan.below_min_trade.erase(std::unique(plan.below_min_trade.begin(), plan.below_min_trade.end()),
                             plan.below_min_trade.end());
  return plan;
}

// ---------------------------------------------------------------------------
// Ledgers built for the user
// ---------------------------------------------------------------------------

std::vector<Transaction> opening_ledger(const Dataset& ds, std::size_t t,
                                        const std::vector<std::pair<std::string, double>>& holdings, double cash) {
  if (t >= ds.n_obs()) throw std::invalid_argument("date out of range");
  double value = cash;
  for (const auto& [sym, sh] : holdings) {
    const auto a = ds.find(sym);
    if (!a) throw std::invalid_argument("unknown symbol '" + sym + "'");
    if (sh > 0.0) value += sh * ds.prices[*a][t];
  }
  if (!(value > 0.0))
    throw std::invalid_argument(
        "the portfolio holds no shares and no cash, so there is nothing to start a ledger from");
  std::vector<Transaction> out;
  Transaction dep;
  dep.date = ds.dates[t];
  dep.type = TxType::deposit;
  dep.amount = value;
  dep.note = "Opening balance";
  out.push_back(dep);
  for (const auto& [sym, sh] : holdings) {
    if (!(sh > 0.0)) continue;
    Transaction b;
    b.date = ds.dates[t];
    b.type = TxType::buy;
    b.symbol = sym;
    b.shares = sh;
    b.price = ds.prices[*ds.find(sym)][t];
    b.note = "Opening position";
    out.push_back(b);
  }
  return out;
}

std::vector<Transaction> example_ledger(const Dataset& demo) {
  struct Fund {
    const char* symbol;
    double weight;
    std::size_t asset;
  };
  Fund funds[] = {{"TECH-1", 0.25, 0}, {"CONS-1", 0.25, 0}, {"BOND-AGG", 0.35, 0}, {"REIT-1", 0.15, 0}};
  for (Fund& f : funds) {
    const auto a = demo.find(f.symbol);
    if (!a) throw std::invalid_argument(std::string("the example ledger needs the demo symbol ") + f.symbol);
    f.asset = *a;
  }
  const auto start = std::lower_bound(demo.dates.begin(), demo.dates.end(), std::string("2018-01-01"));
  if (start == demo.dates.end() || start->compare(0, 4, "2018") != 0)
    throw std::invalid_argument("the example ledger needs prices in 2018");
  constexpr double kInitial = 10000.0, kMonthly = 750.0, kFee = 1.0, kAccountFee = 30.0;
  constexpr double kWithdrawal = 3000.0, kSellShare = 0.4, kDividendYield = 0.03;
  const std::size_t t0 = static_cast<std::size_t>(start - demo.dates.begin());
  std::vector<Transaction> out;
  double cash = 0.0;
  double shares[4] = {0, 0, 0, 0};
  auto push = [&](Transaction t) {
    cash += cash_effect(t);
    if (is_trade(t.type)) {
      for (std::size_t f = 0; f < 4; ++f)
        if (funds[f].symbol == t.symbol) shares[f] += t.type == TxType::buy ? t.shares : -t.shares;
    }
    out.push_back(std::move(t));
  };
  auto cash_tx = [](const std::string& date, TxType type, double amount, const char* note) {
    Transaction t;
    t.date = date;
    t.type = type;
    t.amount = amount;
    t.note = note;
    return t;
  };
  auto trade = [&](const std::string& date, TxType type, std::size_t f, double sh, double px) {
    Transaction t;
    t.date = date;
    t.type = type;
    t.symbol = funds[f].symbol;
    t.shares = sh;
    t.price = px;
    t.fee = kFee;
    return t;
  };
  bool first_month = true;
  int last_month = -1, last_div_year = 0;
  for (std::size_t t = t0; t < demo.n_obs(); ++t) {
    const std::string& date = demo.dates[t];
    const dates::Civil cv = dates::to_civil(*dates::parse_iso(date));
    const int month_key = cv.y * 12 + static_cast<int>(cv.m);
    const auto px = [&](std::size_t f) { return demo.prices[funds[f].asset][t]; };
    if (cv.m == 12 && cv.d >= 15 && last_div_year != cv.y) {
      // The first trading day on or after 15 December.
      last_div_year = cv.y;
      const double amount = std::round(kDividendYield * shares[3] * px(3) * 100.0) / 100.0;
      if (amount > 0.0) {
        Transaction d = cash_tx(date, TxType::dividend, amount, "Annual distribution");
        d.symbol = funds[3].symbol;
        push(d);
      }
    }
    if (month_key == last_month) continue;
    last_month = month_key;
    // First trading day of a month.
    push(cash_tx(date, TxType::deposit, first_month ? kInitial : kMonthly,
                 first_month ? "Initial deposit" : "Monthly saving"));
    if (cv.m == 1 && cv.y > 2018) push(cash_tx(date, TxType::fee, kAccountFee, "Annual account fee"));
    if (cv.y == 2021 && cv.m == 7) {
      const double sh = std::floor(kSellShare * shares[0]);
      if (sh >= 1.0) push(trade(date, TxType::sell, 0, sh, px(0)));
      if (cash >= kWithdrawal) push(cash_tx(date, TxType::withdrawal, kWithdrawal, "Withdrawal for a planned expense"));
    }
    if (first_month) {
      const double budget = cash;
      for (std::size_t f = 0; f < 4; ++f) {
        const double sh = std::floor((budget * funds[f].weight - kFee) / px(f));
        if (sh >= 1.0) push(trade(date, TxType::buy, f, sh, px(f)));
      }
      first_month = false;
      continue;
    }
    // Monthly: buy the fund furthest below its target weight with the cash available.
    double total = cash;
    for (std::size_t f = 0; f < 4; ++f) total += shares[f] * px(f);
    std::size_t pick = 0;
    double gap = -std::numeric_limits<double>::infinity();
    for (std::size_t f = 0; f < 4; ++f) {
      const double g = funds[f].weight - shares[f] * px(f) / total;
      if (g > gap) gap = g, pick = f;
    }
    const double sh = std::floor((cash - kFee) / px(pick));
    if (sh >= 1.0) push(trade(date, TxType::buy, pick, sh, px(pick)));
  }
  return out;
}

// ---------------------------------------------------------------------------
// CSV import
// ---------------------------------------------------------------------------

namespace {

std::string norm_word(std::string_view s) {
  s = svc::trim(s);
  if (s.substr(0, 3) == "\xEF\xBB\xBF") s.remove_prefix(3);
  std::string out;
  bool space = false;
  for (char c : s) {
    if (c == '_' || c == '-' || c == ' ' || c == '\t') {
      space = !out.empty();
      continue;
    }
    if (space) out.push_back(' ');
    space = false;
    out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

std::optional<TxType> loose_type(std::string_view word) {
  const std::string w = norm_word(word);
  static const std::pair<const char*, TxType> kWords[] = {
      {"buy", TxType::buy},           {"bought", TxType::buy},          {"purchase", TxType::buy},
      {"purchased", TxType::buy},     {"b", TxType::buy},               {"sell", TxType::sell},
      {"sold", TxType::sell},         {"sale", TxType::sell},           {"s", TxType::sell},
      {"deposit", TxType::deposit},   {"contribution", TxType::deposit}, {"transfer in", TxType::deposit},
      {"cash in", TxType::deposit},   {"withdrawal", TxType::withdrawal}, {"withdraw", TxType::withdrawal},
      {"transfer out", TxType::withdrawal}, {"cash out", TxType::withdrawal}, {"dividend", TxType::dividend},
      {"div", TxType::dividend},      {"distribution", TxType::dividend}, {"fee", TxType::fee},
      {"charge", TxType::fee},        {"account fee", TxType::fee},
  };
  for (const auto& [name, type] : kWords)
    if (w == name) return type;
  return std::nullopt;
}

}  // namespace

LedgerCsvResult parse_ledger_csv(std::string_view text, const Dataset& ds) {
  constexpr std::size_t kMaxRows = 20000;
  LedgerCsvResult res;
  res.separator = detect_separator(text);
  const std::vector<CsvRecord> recs = split_csv(text, res.separator);
  if (recs.empty()) throw CsvImportError("the file is empty");
  const std::vector<std::string>& header = recs.front().fields;
  std::vector<std::string> h;
  for (const std::string& f : header) h.push_back(norm_word(f));
  auto col = [&](std::initializer_list<const char*> names) -> std::optional<std::size_t> {
    for (const char* nm : names)
      for (std::size_t i = 0; i < h.size(); ++i)
        if (h[i] == nm) return i;
    return std::nullopt;
  };
  const auto c_date = col({"date", "trade date", "transaction date", "day"});
  const auto c_type = col({"type", "action", "transaction type", "transaction", "activity", "side"});
  const auto c_sym = col({"symbol", "ticker", "security", "instrument"});
  const auto c_sh = col({"shares", "quantity", "qty", "units"});
  const auto c_px = col({"price", "unit price", "price per share"});
  const auto c_amt = col({"amount", "value", "total", "net amount"});
  const auto c_fee = col({"fee", "fees", "commission", "commissions"});
  const auto c_note = col({"note", "notes", "description", "memo", "comment"});
  if (!c_date || !c_type) {
    std::string found;
    for (const std::string& f : header) found += (found.empty() ? "" : ", ") + std::string(svc::trim(f)).substr(0, 30);
    throw CsvImportError("the header row needs 'date' and 'type' columns (found: " + found + ")");
  }
  if (recs.size() - 1 > kMaxRows)
    throw CsvImportError("the file has " + std::to_string(recs.size() - 1) + " rows; at most " +
                         std::to_string(kMaxRows) + " can be imported");
  auto cell = [](const CsvRecord& r, const std::optional<std::size_t>& c) -> std::string_view {
    if (!c || *c >= r.fields.size()) return {};
    return svc::trim(r.fields[*c]);
  };
  // Date format: the one that reads the most cells (ties between month-first
  // and day-first slash dates are reported and read month first).
  static constexpr DateFormat kFormats[] = {DateFormat::iso, DateFormat::ymd_slash, DateFormat::mdy_slash,
                                            DateFormat::dmy_slash, DateFormat::dmy_dot};
  std::size_t counts[5] = {0, 0, 0, 0, 0};
  for (std::size_t r = 1; r < recs.size(); ++r)
    for (std::size_t f = 0; f < 5; ++f)
      if (parse_date(cell(recs[r], c_date), kFormats[f])) ++counts[f];
  std::size_t best = 0;
  for (std::size_t f = 1; f < 5; ++f)
    if (counts[f] > counts[best]) best = f;
  if (best == 3 && counts[2] == counts[3]) best = 2;
  if (best == 2 && counts[3] == counts[2] && counts[2] > 0)
    res.warnings.push_back("dates fit both MM/DD/YYYY and DD/MM/YYYY; read as MM/DD/YYYY");
  const DateFormat fmt = kFormats[best];
  res.date_format = date_format_name(fmt);
  const bool decimal_comma = res.separator != ',';
  std::vector<std::int64_t> cal(ds.n_obs());
  for (std::size_t t = 0; t < ds.n_obs(); ++t) cal[t] = day_of(ds, t);
  std::size_t moved = 0;
  std::string first_move;

  for (std::size_t r = 1; r < recs.size(); ++r) {
    const CsvRecord& rec = recs[r];
    bool blank = true;
    for (const std::string& f : rec.fields) blank = blank && svc::trim(f).empty();
    if (blank) continue;
    ++res.rows_read;
    const std::string where = "line " + std::to_string(rec.line) + ": ";
    auto fail = [&](const std::string& why) { throw CsvImportError(where + why); };
    const std::string_view type_cell = cell(rec, c_type);
    const auto type = loose_type(type_cell);
    if (!type)
      fail("unknown type '" + std::string(type_cell.substr(0, 30)) +
           "'; use buy, sell, deposit, withdrawal, dividend or fee");
    const std::string_view date_cell = cell(rec, c_date);
    const auto day = parse_date(date_cell, fmt);
    if (!day) fail("'" + std::string(date_cell.substr(0, 30)) + "' is not a date in " + res.date_format + " form");
    if (*day < cal.front())
      fail(dates::to_iso(*day) + " is before the dataset's first date (" + ds.dates.front() + ")");
    if (*day > cal.back()) fail(dates::to_iso(*day) + " is after the dataset's last date (" + ds.dates.back() + ")");
    const auto it = std::lower_bound(cal.begin(), cal.end(), *day);
    if (*it - *day > 7) fail(dates::to_iso(*day) + " is not a trading day, and none follows within a week");
    const auto t = static_cast<std::size_t>(it - cal.begin());
    if (*it != *day) {
      if (moved++ == 0)
        first_move = "line " + std::to_string(rec.line) + ": " + dates::to_iso(*day) + " to " + ds.dates[t];
    }
    auto number = [&](const std::optional<std::size_t>& c, const char* name) -> std::optional<double> {
      const std::string_view s = cell(rec, c);
      double v = 0.0;
      switch (parse_price(s, decimal_comma, v)) {
        case PriceParse::ok:
          return std::fabs(v);  // exports often sign sells and withdrawals
        case PriceParse::missing:
          return std::nullopt;
        case PriceParse::invalid:
          fail("'" + std::string(s.substr(0, 30)) + "' is not a number in the " + name + " column");
      }
      return std::nullopt;
    };
    Transaction tx;
    tx.date = ds.dates[t];
    tx.type = *type;
    tx.note = std::string(cell(rec, c_note).substr(0, 200));
    if (has_symbol(tx.type)) {
      const std::string sym(cell(rec, c_sym));
      if (sym.empty()) fail(std::string("a ") + tx_type_name(tx.type) + " needs a symbol");
      std::optional<std::size_t> a = ds.find(sym);
      if (!a)
        for (std::size_t k = 0; k < ds.n_assets() && !a; ++k)
          if (svc::lower(ds.assets[k].symbol) == svc::lower(sym)) a = k;
      if (!a) fail("unknown symbol '" + sym.substr(0, 40) + "' in dataset '" + ds.id + "'");
      tx.symbol = ds.assets[*a].symbol;
      if (is_trade(tx.type)) {
        const auto sh = number(c_sh, "shares");
        if (!sh || !(*sh > 0.0)) fail(std::string("a ") + tx_type_name(tx.type) + " needs a positive number of shares");
        tx.shares = *sh;
        const auto px = number(c_px, "price");
        tx.price = px && *px > 0.0 ? *px : ds.prices[*a][t];
        tx.fee = number(c_fee, "fee").value_or(0.0);
      }
    }
    if (!is_trade(tx.type)) {
      const auto amt = number(c_amt, "amount");
      if (!amt || !(*amt > 0.0)) fail(std::string("a ") + tx_type_name(tx.type) + " needs a positive amount");
      tx.amount = *amt;
    }
    try {
      validate_transaction(tx, ds);
    } catch (const std::invalid_argument& e) {
      fail(e.what());
    }
    res.transactions.push_back(std::move(tx));
    res.lines.push_back(rec.line);
  }
  if (res.transactions.empty()) throw CsvImportError("the file has no transactions");
  if (moved)
    res.warnings.push_back(std::to_string(moved) + (moved == 1 ? " date was" : " dates were") +
                           " not a trading day and moved to the next one (" + first_move + ")");
  return res;
}

}  // namespace qm::app
