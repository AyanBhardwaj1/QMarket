// POST /api/plan
//
// Monte Carlo projection of a savings plan with an optional withdrawal phase.
//
// Timing within month m = 1..M: the contribution arrives at the start, the
// month's return and fee apply, and the withdrawal leaves at the end:
//   W_m = (W_{m-1} + c_m) g_m f - w k_m,
// with g_m the gross return, f = (1 - fee)^(1/12), and k_m = (1 + infl)^(m/12)
// for inflation-adjusted withdrawals (1 otherwise). Contributions stop when
// withdrawals start. A path whose wealth would go negative is floored at
// zero and marked depleted.
//
// Until a path is depleted its wealth is affine in the withdrawal amount:
// W_m = A_m - w B_m, where A follows the recursion without withdrawals and
// B_m = B_{m-1} g_m f + k_m accumulates a unit withdrawal. The path survives
// a withdrawal w exactly when w <= w*_p = min over withdrawal months of
// A_m / B_m. So one simulation pass gives every path's critical withdrawal,
// the success probability of any withdrawal level is the share of paths with
// w*_p >= w, and the sustainable withdrawal at 90% success is the 10th
// percentile of w*. This is the fixed point that a bisection on the
// withdrawal (re-simulating with common random numbers) converges to, found
// without the re-simulation. The same pass also tracks the no-fee wealth for
// the fee-drag figure, so fees, withdrawals and percentiles all see the same
// random returns.
//
// Return models:
//  * parametric: monthly log returns mu + s z with z a unit-variance
//    Student-t(dof), s = vol / sqrt(12) and mu = ln(1 + annual_return)/12 - s^2/2,
//    so the expected gross monthly return is (1 + annual_return)^(1/12) to
//    second order (and exactly when vol = 0);
//  * bootstrap: calendar-month returns of the portfolio (compounded from its
//    daily returns at constant weights), resampled with the stationary
//    bootstrap so volatility clustering and fat tails within blocks survive.
//
// The simulation runs month by month across all paths, with per-path random
// streams, so memory is O(paths) and percentiles are taken as the months go.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "qm/app/analytics.hpp"
#include "qm/app/sampling.hpp"
#include "qm/app/selection.hpp"
#include "qm/app/service_util.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/http.hpp"
#include "qm/stats/descriptive.hpp"

namespace qm::app {

using net::ApiError;
using net::Json;
using svc::num;

namespace {

constexpr std::size_t kHistogramBins = 30;
constexpr std::size_t kMinHistoryMonths = 24;
constexpr std::size_t kMinDaysPerMonth = 15;

struct MonthlyHistory {
  std::vector<double> returns;
  std::size_t dropped_partial = 0;
};

/// Calendar-month compound returns; a first or last month with fewer than
/// 15 trading days is dropped as partial.
MonthlyHistory monthly_returns(const Dataset& ds, const std::vector<double>& daily) {
  MonthlyHistory h;
  struct Month {
    double growth = 1.0;
    std::size_t days = 0;
  };
  std::vector<Month> months;
  std::string current;
  for (std::size_t t = 0; t < daily.size(); ++t) {
    const std::string ym = ds.dates[t + 1].substr(0, 7);
    if (ym != current) {
      months.emplace_back();
      current = ym;
    }
    months.back().growth *= 1.0 + daily[t];
    ++months.back().days;
  }
  for (std::size_t k = 0; k < months.size(); ++k) {
    const bool edge = k == 0 || k + 1 == months.size();
    if (edge && months[k].days < kMinDaysPerMonth) {
      ++h.dropped_partial;
      continue;
    }
    h.returns.push_back(months[k].growth - 1.0);
  }
  return h;
}

struct PathState {
  Rng rng;
  StationaryBootstrapStream boot;
  double a = 0, b = 0;    // with fees: wealth without withdrawals, unit-withdrawal accumulator
  double a0 = 0, b0 = 0;  // the same without fees
  double crit = std::numeric_limits<double>::infinity();  // critical withdrawal w*_p (with fees)
  bool depleted = false, depleted0 = false;
};

}  // namespace

Json plan_report(const Json& req, const Workspace& ws) {
  const double initial = svc::number_field(req, "initial", 0.0, 0.0, 1e13);
  const double monthly = svc::number_field(req, "monthly_contribution", 0.0, 0.0, 1e11);
  const double growth = svc::number_field(req, "contribution_growth", 0.0, -0.5, 1.0);
  const auto years = static_cast<std::size_t>(svc::int_field(req, "years", 30, 1, 60));
  const double inflation = svc::number_field(req, "inflation", 0.025, -0.05, 0.25);
  const double fee_bps = svc::number_field(req, "fee_bps", 0.0, 0.0, 1000.0);
  const std::optional<double> target = svc::optional_number(req, "target", 0.0, 1e15);
  const auto paths = static_cast<std::size_t>(svc::int_field(req, "paths", 5000, 100, 50000));
  const auto seed = static_cast<std::uint64_t>(svc::int_field(req, "seed", 7, 0, std::int64_t{1} << 53));
  const std::size_t M = years * 12;

  bool has_withdrawal = false;
  std::size_t w_start = M;  // withdrawals at the end of months w_start + 1 .. M
  double w_amount = 0.0;
  bool w_real = true;
  if (const Json* w = svc::object_field(req, "withdrawal")) {
    has_withdrawal = true;
    const auto sy = svc::int_field(*w, "start_year", 0, 0, 60, "withdrawal");
    if (static_cast<std::size_t>(sy) >= years)
      svc::value_error("withdrawal.start_year", "must be below years (" + std::to_string(years) + ")");
    w_start = static_cast<std::size_t>(sy) * 12;
    w_amount = svc::number_field(*w, "monthly", 0.0, 0.0, 1e11, "withdrawal");
    w_real = svc::bool_field(*w, "inflation_adjusted", true, "withdrawal");
  }

  // --- return model ----------------------------------------------------------
  const Json* model = svc::object_field(req, "model");
  if (!model) throw ApiError::bad_request("missing required field 'model'");
  const std::string type = svc::required_string(*model, "type", 32, "model");
  Json model_out = Json::object();
  model_out["type"] = type;
  Json notes = Json::array();
  double mu = 0.0, sigma = 0.0, dof = 5.0, block = 6.0;
  MonthlyHistory history;
  if (type == "parametric") {
    const double ann_ret = svc::number_field(*model, "annual_return", 0.06, -0.5, 1.0, "model");
    const double ann_vol = svc::number_field(*model, "annual_vol", 0.15, 0.0, 1.0, "model");
    dof = svc::number_field(*model, "dof", 5.0, 0.0, 1e6, "model");
    if (!(dof > 2.0)) svc::value_error("model.dof", "must be greater than 2 (the variance is infinite otherwise)");
    sigma = ann_vol / std::sqrt(12.0);
    mu = std::log1p(ann_ret) / 12.0 - 0.5 * sigma * sigma;
    model_out["annual_return"] = ann_ret;
    model_out["annual_vol"] = ann_vol;
    model_out["dof"] = dof;
  } else if (type == "bootstrap") {
    const PortfolioSelection sel = select_portfolio(*model, ws, "model");
    block = svc::number_field(*model, "block_months", 6.0, 1.0, 60.0, "model");
    history = monthly_returns(*sel.dataset, sel.daily_returns(0));
    if (history.returns.size() < kMinHistoryMonths)
      svc::value_error("model", "the bootstrap needs at least " + std::to_string(kMinHistoryMonths) +
                                    " months of history; the portfolio's dataset has " +
                                    std::to_string(history.returns.size()));
    const double m = stats::mean(history.returns), sd = stats::stddev(history.returns);
    model_out["annual_return"] = num(std::pow(1.0 + m, 12.0) - 1.0);
    model_out["annual_vol"] = num(sd * std::sqrt(12.0));
    model_out["block_months"] = block;
    model_out["months"] = history.returns.size();
    model_out["dataset"] = sel.dataset->id;
    model_out["portfolio"] = sel.portfolio_id.empty() ? Json() : Json(sel.portfolio_id);
    if (sel.dataset->synthetic)
      notes.push_back("Returns are resampled from the synthetic demo dataset, not from real market history.");
  } else {
    svc::value_error("model.type", "must be 'bootstrap' or 'parametric'");
  }

  // --- simulation --------------------------------------------------------------
  const double fee_factor = std::pow(1.0 - fee_bps * 1e-4, 1.0 / 12.0);
  const bool monthly_series = years <= 30;
  const std::size_t step = monthly_series ? 1 : 12;
  const std::vector<double> probs = {0.05, 0.25, 0.50, 0.75, 0.95};
  std::vector<std::vector<double>> nominal(probs.size()), real(probs.size());
  Json months_json = Json::array();
  auto record = [&](std::size_t m, const std::vector<double>& pct) {
    const double deflator = std::pow(1.0 + inflation, static_cast<double>(m) / 12.0);
    for (std::size_t k = 0; k < probs.size(); ++k) {
      nominal[k].push_back(pct[k]);
      real[k].push_back(pct[k] / deflator);
    }
    months_json.push_back(m);
  };

  // Cash-flow schedule, shared by all paths.
  std::vector<double> contribution(M + 1, 0.0), unit_withdrawal(M + 1, 0.0);
  double contributed = initial;
  for (std::size_t m = 1; m <= M; ++m) {
    const bool withdraw = has_withdrawal && m > w_start;
    contribution[m] = withdraw ? 0.0 : monthly * std::pow(1.0 + growth, static_cast<double>((m - 1) / 12));
    unit_withdrawal[m] = !withdraw ? 0.0 : w_real ? std::pow(1.0 + inflation, static_cast<double>(m) / 12.0) : 1.0;
    contributed += contribution[m];
  }

  const bool bootstrap = type == "bootstrap";
  std::vector<PathState> st(paths);
  for (std::size_t p = 0; p < paths; ++p) {
    st[p].rng.reseed(SplitMix64(seed ^ (0x9e3779b97f4a7c15ULL * (p + 1))).next());
    if (bootstrap) st[p].boot = StationaryBootstrapStream(&history.returns, block, st[p].rng);
    st[p].a = st[p].a0 = initial;
  }
  std::vector<double> wealth(paths, initial), wealth0(paths, initial);
  {
    std::vector<double> x = wealth, pct;
    svc::percentiles_inplace(x, probs, pct);
    record(0, pct);
  }

  // Paths are advanced a year at a time in parallel chunks (each path owns
  // its random stream, so the result does not depend on the thread count);
  // the recorded months of the block are kept as snapshots and their
  // percentiles are then taken in parallel too.
  constexpr std::size_t kBlockMonths = 12, kChunk = 256;
  const std::size_t n_chunks = (paths + kChunk - 1) / kChunk;
  std::vector<double> snapshot;
  for (std::size_t m0 = 1; m0 <= M; m0 += kBlockMonths) {
    const std::size_t m1 = std::min(M, m0 + kBlockMonths - 1);
    std::vector<std::size_t> recorded;
    for (std::size_t m = m0; m <= m1; ++m)
      if (m % step == 0 || m == M) recorded.push_back(m);
    snapshot.assign(recorded.size() * paths, 0.0);
    svc::parallel_for(n_chunks, [&](std::size_t chunk) {
      const std::size_t p_end = std::min(paths, (chunk + 1) * kChunk);
      for (std::size_t p = chunk * kChunk; p < p_end; ++p) {
        PathState& s = st[p];
        double w = wealth[p], w0 = wealth0[p];
        std::size_t r = 0;
        for (std::size_t m = m0; m <= m1; ++m) {
          const double c = contribution[m], k = unit_withdrawal[m];
          const double g = bootstrap ? 1.0 + s.boot.next(s.rng)
                                     : std::exp(mu + (sigma > 0.0 ? sigma * sample_unit_student_t(dof, s.rng) : 0.0));
          s.a = (s.a + c) * g * fee_factor;
          s.a0 = (s.a0 + c) * g;
          s.b = s.b * g * fee_factor + k;
          s.b0 = s.b0 * g + k;
          if (k > 0.0) s.crit = std::min(s.crit, s.a / s.b);
          w = s.a - w_amount * s.b;
          w0 = s.a0 - w_amount * s.b0;
          if (s.depleted || w < 0.0) s.depleted = true, w = 0.0;
          if (s.depleted0 || w0 < 0.0) s.depleted0 = true, w0 = 0.0;
          if (r < recorded.size() && recorded[r] == m) snapshot[r++ * paths + p] = w;
        }
        wealth[p] = w;
        wealth0[p] = w0;
      }
    });
    std::vector<std::vector<double>> pct(recorded.size());
    svc::parallel_for(recorded.size(), [&](std::size_t r) {
      std::vector<double> x(snapshot.begin() + static_cast<std::ptrdiff_t>(r * paths),
                            snapshot.begin() + static_cast<std::ptrdiff_t>((r + 1) * paths));
      svc::percentiles_inplace(x, probs, pct[r]);
    });
    for (std::size_t r = 0; r < recorded.size(); ++r) record(recorded[r], pct[r]);
  }

  // --- summaries ---------------------------------------------------------------
  const double deflator_M = std::pow(1.0 + inflation, static_cast<double>(M) / 12.0);
  std::size_t hit = 0, hit_real = 0, depleted = 0;
  double mean_final = 0.0;
  for (std::size_t p = 0; p < paths; ++p) {
    mean_final += wealth[p] / static_cast<double>(paths);
    if (target && wealth[p] >= *target) ++hit;
    if (target && wealth[p] / deflator_M >= *target) ++hit_real;
    if (st[p].depleted) ++depleted;
  }
  const double median_final = svc::percentile(wealth, 0.5);
  const double median_final0 = svc::percentile(wealth0, 0.5);

  Json hist = Json::object();
  {
    double hi = svc::percentile(wealth, 0.99);
    if (!(hi > 0.0)) hi = 1.0;
    std::vector<double> edges(kHistogramBins + 1), counts(kHistogramBins, 0.0);
    for (std::size_t b = 0; b <= kHistogramBins; ++b) edges[b] = hi * static_cast<double>(b) / kHistogramBins;
    for (double w : wealth) {
      const auto b = static_cast<std::size_t>(std::clamp(w / hi * kHistogramBins, 0.0, kHistogramBins - 1.0));
      counts[b] += 1.0;
    }
    hist["edges"] = svc::num_array(edges);
    hist["counts"] = svc::num_array(counts);
  }

  Json sustainable;
  if (has_withdrawal) {
    std::vector<double> crit(paths);
    for (std::size_t p = 0; p < paths; ++p) crit[p] = st[p].crit;
    std::sort(crit.begin(), crit.end());
    const auto kth = static_cast<std::size_t>(std::floor(0.1 * static_cast<double>(paths)));
    const double w90 = std::max(0.0, crit[kth]);
    const auto survivors = static_cast<std::size_t>(crit.end() - std::lower_bound(crit.begin(), crit.end(), w90));
    sustainable = Json::object();
    sustainable["monthly"] = num(w90);
    sustainable["success"] = num(static_cast<double>(survivors) / static_cast<double>(paths));
  }

  auto fan = [&](const std::vector<std::vector<double>>& series) {
    Json f = Json::object();
    const char* names[] = {"p5", "p25", "p50", "p75", "p95"};
    for (std::size_t k = 0; k < probs.size(); ++k) f[names[k]] = svc::num_array(series[k]);
    return f;
  };
  Json fee = Json::object();
  fee["median_final_without_fees"] = num(median_final0);
  fee["cost"] = num(median_final0 - median_final);

  if (fee_bps > 0) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "Fees of %.2f%% a year cost about ", fee_bps / 100.0);
    notes.push_back(std::string(buf) + svc::grouped(median_final0 - median_final) + " of median final wealth.");
  }
  if (has_withdrawal)
    notes.push_back(
        std::string("Withdrawals start after year ") + std::to_string(w_start / 12) +
        (w_real ? " and rise with inflation (amounts are in today's money)." : " and stay fixed in nominal terms."));
  notes.push_back("Each percentile line is a cross-section of the paths at that date; no single path follows it.");
  if (target)
    notes.push_back("The chance of reaching the target counts final wealth in future money. Counted in today's money "
                    "it is " + svc::grouped(100.0 * static_cast<double>(hit_real) / static_cast<double>(paths), 1) +
                    "%.");

  Json out = Json::object();
  out["months"] = std::move(months_json);
  out["nominal"] = fan(nominal);
  out["real"] = fan(real);
  out["target_probability"] = target ? num(static_cast<double>(hit) / static_cast<double>(paths)) : Json();
  out["target_probability_real"] = target ? num(static_cast<double>(hit_real) / static_cast<double>(paths)) : Json();
  out["depletion_probability"] = num(static_cast<double>(depleted) / static_cast<double>(paths));
  out["median_final"] = num(median_final);
  out["median_final_real"] = num(median_final / deflator_M);
  out["mean_final"] = num(mean_final);
  out["final_histogram"] = std::move(hist);
  out["fee_drag"] = std::move(fee);
  out["sustainable_withdrawal"] = std::move(sustainable);
  out["total_contributed"] = num(contributed);
  out["model"] = std::move(model_out);
  out["paths"] = paths;
  out["notes"] = std::move(notes);
  return out;
}

}  // namespace qm::app
