#pragma once
// Execution planner for QMarket Desk: an Almgren & Chriss (2000) optimal
// schedule for selling or buying a block of shares, with impact parameters
// calibrated from the quoted spread and average daily volume.
//
// Units. Time is in trading days: the horizon is `days`, split into
// `periods` intervals of tau = days / periods. Prices are arithmetic with
// daily vol sigma = price * daily_vol (currency per share per sqrt(day)).
//
// Calibration (Almgren & Chriss 2000, section 3, "rules of thumb"), with
// spread = price * spread_bps / 1e4 in currency:
//   epsilon = spread / 2                fixed cost per share: half the spread
//   gamma   = spread / (0.1 * ADV)      permanent impact: trading 10% of ADV
//                                        moves the price by one spread
//   eta     = spread / (0.01 * ADV)     temporary impact: trading 1% of ADV
//                                        per day costs one spread per share
// eta and gamma given in the request replace their calibrated values.
// The paper's example (price 50, spread 0.125, ADV 5e6, daily vol 1.9%)
// gives eta = 2.5e-6, gamma = 2.5e-7, epsilon = 0.0625, sigma = 0.95.
//
// Sign conventions. A buy is the mirror image of a sell (covering a short of
// `shares`): the cost model is symmetric, so expected cost and variance are
// the same and costs are always reported positive. In the schedule,
// holdings[j] is the position still to trade at t[j] (j = 0..N, from
// `shares` down to 0) and trades[j] the shares traded over (t[j], t[j+1]]
// (j = 0..N-1); both are positive for a sell and negative for a buy.
//
// Errors: inputs that are well typed but invalid throw std::domain_error
// naming the field; the route maps it to 422.

#include <optional>
#include <string>
#include <vector>

namespace qm::app {

enum class TradeSide { Sell, Buy };

struct ExecutionRequest {
  TradeSide side = TradeSide::Sell;
  double shares = 0.0;
  double price = 0.0;
  double adv = 0.0;        // average daily volume, shares
  double daily_vol = 0.0;  // daily return volatility (0.02 = 2%)
  double spread_bps = 0.0;
  double days = 1.0;       // horizon T in trading days
  int periods = 20;        // N
  double risk_aversion = 1e-6;  // lambda, per currency
  std::optional<double> eta;    // overrides the calibrated temporary impact
  std::optional<double> gamma;  // overrides the calibrated permanent impact
};

struct ImpactParams {
  double eta = 0.0, gamma = 0.0, epsilon = 0.0, sigma = 0.0;
  bool eta_calibrated = true, gamma_calibrated = true;
};

/// Almgren-Chriss rules of thumb, overridden by eta/gamma when given.
ImpactParams calibrate_impact(const ExecutionRequest& req);

struct CostSummary {
  double expected_cost = 0.0;  // currency, positive
  double cost_sd = 0.0;        // currency
  double cost_bps = 0.0;       // expected cost in bps of notional
  double cost_sd_bps = 0.0;    // standard deviation in bps of notional
};

struct FrontierPoint {
  double risk_aversion = 0.0, expected_cost = 0.0, cost_sd = 0.0;
};

struct ExecutionPlan {
  ImpactParams params;
  double kappa = 0.0;  // urgency, per day
  std::vector<double> t, holdings, trades;
  CostSummary cost;
  CostSummary twap;
  std::vector<FrontierPoint> frontier;
  double max_participation = 0.0;  // largest |trade| / (ADV * tau)
  double half_life_periods = 0.0;  // 1 / (kappa tau); +inf for TWAP
  std::vector<std::string> notes;
};

void validate_execution(const ExecutionRequest& req);

/// Optimal schedule at the requested risk aversion, the TWAP comparison
/// (lambda = 0) and a 12-point efficient frontier over lambda * 10^[-2, 2]
/// (log-spaced). With lambda = 0 the frontier is centred on the risk
/// aversion at which kappa T = 1, where the trade-off is most visible.
/// Frontier points whose schedule would need kappa T above 700 (sinh
/// overflow) are left out.
ExecutionPlan plan_execution(const ExecutionRequest& req);

}  // namespace qm::app
