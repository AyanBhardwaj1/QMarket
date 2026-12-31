// POST /api/regimes
//
// Market regimes: a Gaussian hidden Markov model (Hamilton 1989) fitted to
// the daily log returns of a portfolio, held at today's weights as in
// /api/risk, or of one symbol. The library side is qm/stats/hmm.hpp; this
// file chooses the number of regimes, derives what a desk reads off the model
// and puts it in plain words.
//
//  * Models with 1 to max_states regimes are fitted by Baum-Welch EM from
//    n_starts starting values each (quantile-based and seeded random ones);
//    the number of regimes minimises BIC (Schwarz 1978) unless `states` fixes
//    it. BIC's per-observation penalty grows with log n, so on a short window
//    it settles for fewer regimes than on a long one.
//  * Persistence. Within a regime daily returns are still fat-tailed, and a
//    Gaussian HMM with a spare state often spends it on isolated large moves:
//    a "state" that is left again after a day or two (a_ii well below 1/2).
//    That improves the likelihood but is a description of the tails, not a
//    regime (on sojourn times of HMMs for daily returns see Bulla & Bulla
//    2006, Computational Statistics & Data Analysis 51(4)). By default BIC
//    therefore chooses among the models whose every state is more likely to
//    persist than to end on any given day, a_ii >= 1/2 (an expected spell of
//    at least two days); `persistent_only: false` drops the rule. The
//    one-regime model always qualifies.
//  * States are ordered by volatility and labelled calm / turbulent, or calm
//    / normal / turbulent, from the calmest up.
//  * The regime path is the Viterbi decoding (Viterbi 1967): the single most
//    likely sequence of regimes given the whole window. Smoothed
//    probabilities P(S_t = i | x_1..x_T) also use the whole window. Neither
//    is what a trader could have known at the time; the "current" block uses
//    only the filtered probabilities P(S_T = i | x_1..x_T), the forecast
//    P(S_T+1 = j | x_1..x_T) = sum_i P(S_T = i | ...) a_ij, and its Gaussian
//    mixture for tomorrow's return. VaR is reported as a loss in simple-return
//    terms, -expm1(q), where q is the mixture's 1% log-return quantile.
//  * "Typical duration" is the model's expected spell length 1 / (1 - a_ii)
//    (a spell's length is geometric under a Markov chain); avg_spell_days is
//    the average length of the completed spells in the Viterbi path.
//
// Cost. One EM iteration costs O(n K^2): about 0.2 ms for K = 2 and 0.25 ms
// for K = 3 on 2,500 days. Every start gets 30 iterations and the best three
// run to convergence (stats::fit_gaussian_hmm); the runs for each K are spread
// over threads with svc::parallel_for. On the demo portfolio the endpoint
// takes about 0.1 s for the full history (2,519 returns, K up to 3) and about
// 0.04 s for three years.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "qm/app/analytics.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/math/special.hpp"
#include "qm/net/http.hpp"
#include "qm/stats/hmm.hpp"

namespace qm::app {

using net::Json;
using svc::num;

namespace {

constexpr double kTradingDays = 252.0;
constexpr std::size_t kMinReturns = 250;
constexpr std::size_t kMaxProbPoints = 2600;
constexpr double kVarTail = 0.01;
constexpr std::int64_t kDefaultSeed = 1;
constexpr std::int64_t kMaxSeed = 9007199254740991;  // 2^53 - 1, exact in JSON
constexpr double kMinStay = 0.5;                      // a_ii of a persistent regime

/// The series being modelled.
struct Subject {
  std::string kind;    // "portfolio" or "symbol"
  std::string name;    // portfolio name, or the symbol's long name
  std::string symbol;  // "symbol" only
  std::shared_ptr<const Dataset> dataset;
  std::vector<double> log_returns;  // ending on dates first + 1 .. n_obs - 1
  std::vector<double> level;        // prices or portfolio value on dates first .. n_obs - 1
  std::string level_kind;           // "price", "value" or "growth"
  std::optional<double> value;      // portfolio value (holdings or saved portfolio)
};

const char* state_label(std::size_t i, std::size_t K) {
  if (K == 1) return "single";
  if (i == 0) return "calm";
  return i + 1 == K ? "turbulent" : "normal";
}

std::string pct_text(double x, int digits = 1) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.*f%%", digits, 100.0 * x);
  return buf;
}

/// "2025-03-03" -> "3 March 2025".
std::string long_date(const std::string& iso) {
  static const char* const kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                        "July",    "August",   "September", "October", "November", "December"};
  if (iso.size() != 10) return iso;
  const int month = std::atoi(iso.substr(5, 2).c_str());
  const int day = std::atoi(iso.substr(8, 2).c_str());
  if (month < 1 || month > 12 || day < 1) return iso;
  return std::to_string(day) + " " + kMonths[month - 1] + " " + iso.substr(0, 4);
}

std::string count_word(std::size_t k) {
  static const char* const kWords[] = {"zero", "one", "two", "three"};
  return k < 4 ? kWords[k] : std::to_string(k);
}

std::string capitalised(std::string s) {
  if (!s.empty() && s[0] >= 'a' && s[0] <= 'z') s[0] = static_cast<char>(s[0] - 'a' + 'A');
  return s;
}

double round4(double p) { return std::round(p * 1e4) / 1e4; }

/// The state most likely to end on any given day.
std::size_t least_persistent(const stats::GaussianHmm& m) {
  std::size_t k = 0;
  for (std::size_t i = 1; i < m.states(); ++i)
    if (m.transition(i, i) < m.transition(k, k)) k = i;
  return k;
}

bool persistent(const stats::GaussianHmm& m) {
  const std::size_t k = least_persistent(m);
  return m.transition(k, k) >= kMinStay;
}

/// Reads the subject from the request and the window [first, n_obs).
Subject read_subject(const Json& req, const Workspace& ws, std::size_t& first, Json& notes) {
  const std::int64_t lookback = svc::int_field(req, "lookback_days", 0, 0, 100000);
  if (lookback > 0 && static_cast<std::size_t>(lookback) < kMinReturns)
    svc::value_error("lookback_days", "must be 0 (the full history) or at least " + std::to_string(kMinReturns));
  Subject s;
  const Json& sym = req["symbol"];
  std::shared_ptr<const Dataset> ds_ptr;
  std::optional<PortfolioSelection> sel;
  if (!sym.is_null()) {
    if (!sym.is_string()) svc::type_error("symbol", "a symbol (string)");
    for (const char* other : {"portfolio", "holdings", "weights"})
      if (!req[other].is_null())
        svc::value_error("symbol", std::string("give either 'symbol' (with 'dataset') or a portfolio, not '") +
                                       other + "' as well");
    ds_ptr = require_dataset(ws, svc::required_string(req, "dataset", 64), "dataset");
    s.symbol = std::string(svc::trim(sym.as_string()));
    if (s.symbol.empty()) svc::value_error("symbol", "must not be empty");
    if (!ds_ptr->find(s.symbol))
      svc::value_error("symbol", "unknown symbol '" + s.symbol + "' in dataset '" + ds_ptr->id + "'");
    s.kind = "symbol";
  } else {
    sel = select_portfolio(req, ws);
    ds_ptr = sel->dataset;
    s.kind = "portfolio";
    s.name = sel->name;
    s.value = sel->value;
  }
  const Dataset& ds = *ds_ptr;
  s.dataset = ds_ptr;
  const std::size_t available = ds.n_obs() > 0 ? ds.n_obs() - 1 : 0;
  if (available < kMinReturns)
    svc::value_error("dataset", "regime detection needs at least " + std::to_string(kMinReturns + 1) +
                                    " prices; this dataset has " + std::to_string(ds.n_obs()));
  const std::size_t n =
      lookback == 0 ? available : std::min<std::size_t>(static_cast<std::size_t>(lookback), available);
  if (lookback > 0 && static_cast<std::size_t>(lookback) > available)
    notes.push_back("The history requested is longer than the data; all " + svc::grouped(double(available)) +
                    " daily returns are used.");
  first = available - n;
  s.log_returns.resize(n);
  s.level.resize(n + 1);
  if (s.kind == "symbol") {
    const std::size_t a = *ds.find(s.symbol);
    s.name = ds.assets[a].name;
    const std::vector<double>& p = ds.prices[a];
    for (std::size_t t = 0; t < n; ++t) s.log_returns[t] = std::log(p[first + t + 1] / p[first + t]);
    for (std::size_t t = 0; t <= n; ++t) s.level[t] = p[first + t];
    s.level_kind = "price";
  } else {
    const std::vector<double> r = sel->daily_returns(first);
    s.level[0] = s.value.value_or(1.0);
    for (std::size_t t = 0; t < n; ++t) {
      s.log_returns[t] = std::log1p(r[t]);
      s.level[t + 1] = s.level[t] * (1.0 + r[t]);
    }
    s.level_kind = s.value ? "value" : "growth";
  }
  const auto [lo, hi] = std::minmax_element(s.log_returns.begin(), s.log_returns.end());
  if (!(*lo < *hi))
    svc::value_error(s.kind == "symbol" ? "symbol" : "portfolio", "the returns do not vary over the window");
  return s;
}

/// Maximal runs of equal states: (first index, last index, state).
struct Run {
  std::size_t begin, end;
  int state;
};

std::vector<Run> runs_of(const std::vector<int>& path) {
  std::vector<Run> out;
  for (std::size_t t = 0; t < path.size(); ++t) {
    if (out.empty() || out.back().state != path[t])
      out.push_back({t, t, path[t]});
    else
      out.back().end = t;
  }
  return out;
}

}  // namespace

Json regimes_report(const Json& req, const Workspace& ws) {
  Json notes = Json::array();
  std::size_t first = 0;
  const Subject subj = read_subject(req, ws, first, notes);
  const auto max_states = static_cast<int>(svc::int_field(req, "max_states", 3, 1, 3));
  const int fixed = static_cast<int>(svc::int_field(req, "states", 0, 1, 3));  // 0: chosen by BIC
  if (fixed > max_states)
    svc::value_error("states", "must not exceed max_states (" + std::to_string(max_states) + ")");
  const bool persistent_only = svc::bool_field(req, "persistent_only", true);
  const auto n_starts = static_cast<int>(svc::int_field(req, "n_starts", 8, 1, 32));
  const std::int64_t seed = svc::int_field(req, "seed", kDefaultSeed, 0, kMaxSeed);
  const std::shared_ptr<const Dataset>& ds = subj.dataset;

  const stats::Vector x(subj.log_returns.begin(), subj.log_returns.end());
  const std::size_t T = x.size();

  // --- fits for K = 1 .. max_states ----------------------------------------
  stats::HmmOptions opt;
  opt.n_starts = n_starts;
  opt.seed = static_cast<std::uint64_t>(seed);
  opt.parallel = [](std::size_t n, const std::function<void(std::size_t)>& fn) { svc::parallel_for(n, fn); };
  std::vector<stats::HmmFit> fits;
  for (int K = 1; K <= max_states; ++K) fits.push_back(stats::fit_gaussian_hmm(x, K, opt));
  // by_bic: the BIC choice under the persistence rule; raw_bic: without it.
  std::size_t by_bic = 0, raw_bic = 0;
  for (std::size_t k = 1; k < fits.size(); ++k) {
    if (fits[k].bic < fits[raw_bic].bic) raw_bic = k;
    if ((!persistent_only || persistent(fits[k].params)) && fits[k].bic < fits[by_bic].bic) by_bic = k;
  }
  const std::size_t chosen = fixed > 0 ? static_cast<std::size_t>(fixed - 1) : by_bic;
  const stats::HmmFit& fit = fits[chosen];
  const stats::GaussianHmm& m = fit.params;
  const std::size_t K = m.states();

  // --- inference -------------------------------------------------------------
  const stats::HmmFilter filt = stats::forward_filter(x, m);
  const stats::Matrix smoothed = stats::smooth(x, m);
  const std::vector<int> path = stats::viterbi(x, m);
  const stats::Vector stationary = stats::stationary_distribution(m.transition);
  const stats::Vector durations = stats::expected_durations(m.transition);
  const std::vector<Run> runs = runs_of(path);
  auto return_date = [&](std::size_t t) -> const std::string& { return ds->dates[first + 1 + t]; };

  // --- per-state summary -----------------------------------------------------
  const double z = math::inv_norm_cdf(kVarTail);
  Json states = Json::array();
  std::vector<double> avg_spell(K, std::nan(""));
  for (std::size_t i = 0; i < K; ++i) {
    std::size_t days = 0, spells = 0, closed_days = 0, closed = 0;
    for (std::size_t r = 0; r < runs.size(); ++r) {
      if (static_cast<std::size_t>(runs[r].state) != i) continue;
      const std::size_t len = runs[r].end - runs[r].begin + 1;
      days += len;
      ++spells;
      if (r + 1 < runs.size()) closed_days += len, ++closed;
    }
    if (closed > 0)
      avg_spell[i] = double(closed_days) / double(closed);
    else if (spells > 0)
      avg_spell[i] = double(days) / double(spells);
    const double sd = std::sqrt(m.variance[i]);
    Json st = Json::object();
    st["index"] = i;
    st["label"] = state_label(i, K);
    st["mean_ann"] = num(m.mean[i] * kTradingDays);
    st["vol_ann"] = num(sd * std::sqrt(kTradingDays));
    st["mean_daily"] = num(m.mean[i]);
    st["vol_daily"] = num(sd);
    st["expected_duration_days"] = num(durations[i]);
    st["stationary_prob"] = num(stationary[i]);
    st["share_of_time"] = num(double(days) / double(T));
    st["days"] = days;
    st["spells"] = spells;
    st["avg_spell_days"] = num(avg_spell[i]);
    st["var_99_1d"] = num(-std::expm1(m.mean[i] + sd * z));
    states.push_back(std::move(st));
  }
  Json transition = Json::array();
  for (std::size_t i = 0; i < K; ++i) {
    Json row = Json::array();
    for (std::size_t j = 0; j < K; ++j) row.push_back(num(m.transition(i, j)));
    transition.push_back(std::move(row));
  }

  // --- today and tomorrow ----------------------------------------------------
  stats::Vector now(K);
  for (std::size_t i = 0; i < K; ++i) now[i] = filt.prob(T - 1, i);
  const std::size_t cur = static_cast<std::size_t>(std::max_element(now.begin(), now.end()) - now.begin());
  // The current spell: the last Viterbi segment when it agrees with today's
  // most likely regime, otherwise the run of days whose filtered argmax is it.
  std::size_t since = T - 1;
  if (static_cast<std::size_t>(path.back()) == cur) {
    since = runs.back().begin;
  } else {
    while (since > 0) {
      std::size_t arg = 0;
      for (std::size_t i = 1; i < K; ++i)
        if (filt.prob(since - 1, i) > filt.prob(since - 1, arg)) arg = i;
      if (arg != cur) break;
      --since;
    }
  }
  const stats::Vector next = stats::predict_next(now, m.transition);
  const double var_next = -std::expm1(stats::mixture_quantile(next, m.mean, m.variance, kVarTail));
  Json current = Json::object();
  current["date"] = return_date(T - 1);
  current["state"] = cur;
  current["label"] = state_label(cur, K);
  current["probability"] = num(now[cur]);
  current["filtered"] = svc::num_array(now);
  current["since"] = return_date(since);
  current["spell_days"] = T - since;
  current["predicted_next"] = svc::num_array(next);
  current["prob_stay"] = num(next[cur]);
  current["var_99_next_day"] = num(var_next);
  current["var_99_next_day_value"] = subj.value ? num(var_next * *subj.value) : Json();

  // --- series ----------------------------------------------------------------
  const std::size_t stride = (T + kMaxProbPoints - 1) / kMaxProbPoints;
  std::vector<std::size_t> keep;
  for (std::size_t t = 0; t < T; t += stride) keep.push_back(t);
  if (keep.back() != T - 1) keep.push_back(T - 1);
  Json prob_dates = Json::array();
  for (std::size_t t : keep) prob_dates.push_back(return_date(t));
  Json smoothed_json = Json::array();
  for (std::size_t i = 0; i < K; ++i) {
    Json col = Json::array();
    for (std::size_t t : keep) col.push_back(round4(smoothed(t, i)));
    smoothed_json.push_back(std::move(col));
  }
  Json probabilities = Json::object();
  probabilities["dates"] = std::move(prob_dates);
  probabilities["smoothed"] = std::move(smoothed_json);
  probabilities["stride"] = stride;

  Json segments = Json::array();
  for (const Run& r : runs) {
    Json seg = Json::object();
    seg["start"] = return_date(r.begin);
    seg["end"] = return_date(r.end);
    seg["state"] = r.state;
    seg["days"] = r.end - r.begin + 1;
    segments.push_back(std::move(seg));
  }

  std::vector<std::string> level_dates(ds->dates.begin() + static_cast<std::ptrdiff_t>(first), ds->dates.end());
  Json price = svc::series_json(level_dates, subj.level);
  price["kind"] = subj.level_kind;

  Json models = Json::array();
  for (const stats::HmmFit& f : fits) {
    Json mj = Json::object();
    mj["states"] = f.params.states();
    mj["n_params"] = f.n_params;
    mj["loglik"] = num(f.loglik);
    mj["aic"] = num(f.aic);
    mj["bic"] = num(f.bic);
    mj["converged"] = f.converged;
    mj["iterations"] = f.iterations;
    mj["persistent"] = persistent(f.params);
    const std::size_t lp = least_persistent(f.params);
    mj["min_expected_duration_days"] = num(stats::expected_durations(f.params.transition)[lp]);
    models.push_back(std::move(mj));
  }

  // --- notes -----------------------------------------------------------------
  if (ds->synthetic) notes.push_back("The demo dataset is synthetic: these are not real market prices.");
  if (subj.kind == "portfolio" && !subj.value)
    notes.push_back("The portfolio was given as weights, so currency amounts are not available.");
  const std::string bic_word = by_bic == 0 ? "a single regime" : count_word(by_bic + 1) + " regimes";
  if (fixed > 0) {
    notes.push_back("The number of regimes was fixed at " + std::to_string(fixed) +
                    (static_cast<std::size_t>(fixed) == by_bic + 1 ? ", which is also BIC's choice."
                                                                    : "; BIC would choose " + bic_word + "."));
  } else if (raw_bic != by_bic) {
    const stats::GaussianHmm& r = fits[raw_bic].params;
    const std::size_t lp = least_persistent(r);
    notes.push_back("BIC alone would pick " + count_word(raw_bic + 1) + " regimes, but in that model the " +
                    state_label(lp, r.states()) + " state lasts " +
                    svc::grouped(stats::expected_durations(r.transition)[lp], 1) +
                    " days on average: it describes isolated large moves (the fat tails of daily returns) rather "
                    "than a regime. Among the models whose regimes persist, BIC prefers " + bic_word + ".");
  } else if (by_bic == 0) {
    notes.push_back("BIC finds no distinct regimes in this window: one Gaussian describes the returns as well as "
                    "a switching model once the extra parameters are paid for.");
  } else {
    notes.push_back("BIC prefers " + bic_word + (max_states > 1 ? " among the 1 to " + std::to_string(max_states) +
                                                                      " tried."
                                                                : "."));
  }
  if (K > 1) {
    const std::string label = state_label(cur, K);
    std::string line = capitalised(label) + " since " + long_date(return_date(since)) + " (" +
                       pct_text(now[cur], 0) + " probability today).";
    std::size_t closed = 0;
    for (std::size_t r = 0; r + 1 < runs.size(); ++r) closed += static_cast<std::size_t>(runs[r].state) == cur;
    if (closed > 0)
      line += " " + capitalised(label) + " spells have lasted " + svc::grouped(avg_spell[cur], 0) +
              " days on average.";
    else
      line += " This is the first " + label + " spell in the window.";
    notes.push_back(line);
    notes.push_back("Probability of being in the " + label + " regime tomorrow: " + pct_text(next[cur], 0) +
                    ". The one-day 99% VaR from tomorrow's regime mix is " + pct_text(var_next) +
                    (subj.value ? " (" + svc::grouped(var_next * *subj.value) + ")" : std::string()) + ".");
    const double lo_vol = std::sqrt(m.variance[0] * kTradingDays), hi_vol = std::sqrt(m.variance[K - 1] * kTradingDays);
    notes.push_back("Volatility in the turbulent regime is " + svc::grouped(hi_vol / lo_vol, 1) +
                    " times that of the calm regime (" + pct_text(hi_vol) + " against " + pct_text(lo_vol) +
                    " a year).");
    notes.push_back("The shading and the smoothed probabilities use the whole window, later days included; "
                    "today's probabilities and tomorrow's forecast use only data up to today.");
  } else {
    notes.push_back("With a single regime the next-day VaR is that of one Gaussian: " + pct_text(var_next) + ".");
  }
  for (const stats::HmmFit& f : fits)
    if (!f.converged)
      notes.push_back("EM stopped after " + std::to_string(f.iterations) + " iterations for the " +
                      std::to_string(f.params.states()) +
                      "-regime model without meeting its tolerance; its likelihood may be slightly low.");

  Json subject = Json::object();
  subject["kind"] = subj.kind;
  subject["name"] = subj.name;
  subject["symbol"] = subj.kind == "symbol" ? Json(subj.symbol) : Json();
  subject["dataset"] = ds->id;

  Json out = Json::object();
  out["as_of"] = ds->dates.back();
  out["subject"] = std::move(subject);
  out["value"] = subj.value ? num(*subj.value) : Json();
  out["start"] = return_date(0);
  out["n_obs"] = T;
  out["seed"] = seed;
  out["n_starts"] = n_starts;
  out["selected_states"] = K;
  out["bic_states"] = by_bic + 1;
  out["persistent_only"] = persistent_only;
  out["models"] = std::move(models);
  out["states"] = std::move(states);
  out["transition"] = std::move(transition);
  out["current"] = std::move(current);
  out["probabilities"] = std::move(probabilities);
  out["viterbi"] = std::move(segments);
  out["price"] = std::move(price);
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace qm::app
