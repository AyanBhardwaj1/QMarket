#pragma once
// The built-in demo universe: twelve synthetic assets over ten years of
// business days, generated deterministically in memory at startup.
//
// Model (daily, per asset i):
//   r_it   = mu_i - h_bar_i / 2 + d_it + sqrt(m_it) e_it       (log return)
//   e_it   = sqrt(h_it) x_it
//   h_it+1 = omega_i + alpha_i e_it^2 + beta_i h_it           (GARCH(1,1))
// where x_t is a vector of unit-variance shocks with a factor structure
// (market, a rates factor that bonds load on, and sector factors) and
// multivariate Student-t(5) tails: one chi-square mixing variable per day
// scales the whole Gaussian vector, so every asset's shock is marginally a
// standardised t(5) and large moves arrive together. omega_i is set so the
// unconditional volatility matches the asset's target.
//
// Two stress episodes are layered on top through the deterministic drift d,
// the crisis variance multiplier m and time-varying factor loadings:
//   * an equity crash around day 1050: a 22-day sell-off, a partial rebound,
//     a market-loading spike that drives equity correlations up, and a
//     flight to quality in which the rates factor turns negatively
//     correlated with equities and bonds rally;
//   * a rate shock around day 1650: 60 days of rising yields that hit long
//     bonds hardest, with stock-bond correlation turning positive.
//
// Each path's drift is moment-matched so its total log return equals its
// expectation; without this, ten years of sampling noise would dominate the
// intended risk premia.
//
// HLTH-2 is built as a second share class of HLTH-1: its log price is HLTH-1's
// plus a stationary AR(1) basis (half-life about 8 days), so the pairs
// scanner has one genuinely cointegrated pair to find.

#include "qm/app/workspace.hpp"

namespace qm::app {

inline constexpr std::size_t kDemoDays = 2520;
inline constexpr const char* kDemoStartDate = "2016-01-04";
inline constexpr const char* kDemoPortfolioName = "Demo balanced portfolio";

/// Deterministic: every call returns identical prices.
Dataset make_demo_dataset();

/// "Demo balanced portfolio": about 60% equities across sectors, 30% bonds and
/// 10% gold and real estate, as whole share counts priced at the last date of
/// `demo`, plus 2,000 in cash.
Portfolio make_demo_portfolio(const Dataset& demo);

}  // namespace qm::app
