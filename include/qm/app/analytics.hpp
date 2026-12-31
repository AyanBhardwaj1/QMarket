#pragma once
// Analytics services behind /api/risk, /api/optimize, /api/plan,
// /api/pairs/scan, /api/pairs/backtest, /api/regimes and /api/lab/*. Each
// takes the parsed request body and returns the response body specified in
// docs/DESK_API.md; invalid input
// raises net::ApiError naming the field. The functions are reentrant and only
// read the Workspace, so any number may run concurrently.

#include "qm/app/workspace.hpp"
#include "qm/net/json.hpp"

namespace qm::app {

/// POST /api/risk: headline statistics, VaR/ES from five models with
/// rolling backtests, risk decomposition, correlation, charts and stress tests.
net::Json risk_report(const net::Json& req, const Workspace& ws);

/// POST /api/optimize: seven allocation methods, each with ex-ante risk,
/// a walk-forward backtest and the trades from the current portfolio.
net::Json optimize_report(const net::Json& req, const Workspace& ws);

/// POST /api/plan: Monte Carlo projection of a savings and withdrawal plan.
net::Json plan_report(const net::Json& req, const Workspace& ws);

/// POST /api/pairs/scan: Engle-Granger tests over every pair of symbols.
net::Json pairs_scan_report(const net::Json& req, const Workspace& ws);

/// POST /api/pairs/backtest: walk-forward Kalman latent-spread backtest of one pair.
net::Json pairs_backtest_report(const net::Json& req, const Workspace& ws);

/// POST /api/regimes: Gaussian hidden Markov model of a portfolio's or a
/// symbol's daily returns, with the number of regimes chosen by BIC.
net::Json regimes_report(const net::Json& req, const Workspace& ws);

/// POST /api/lab/run: one trading rule over a parameter grid, with the
/// probability of backtest overfitting (CSCV), the deflated Sharpe ratio of
/// the best configuration and a buy-and-hold benchmark.
net::Json lab_run_report(const net::Json& req, const Workspace& ws);

/// GET /api/lab/rules: the rules, their parameters, bounds and preset grids.
net::Json lab_rules_catalog();

}  // namespace qm::app
