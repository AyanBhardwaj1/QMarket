#pragma once
// Route registration for the QMarket Desk services. The contract for every
// endpoint is docs/DESK_API.md; the executable (apps/qmarket_desk.cpp) builds
// one Router from these functions and hands it to the HTTP server.

#include "qm/net/http.hpp"

namespace qm::app {

inline constexpr const char* kDeskVersion = "0.1.0";

class Workspace;     // qm/app/workspace.hpp
class ArenaManager;  // qm/app/arena.hpp

/// /api/datasets*, /api/portfolios*
void register_workspace_routes(net::Router& router, Workspace& ws);
/// /api/risk, /api/optimize, /api/plan, /api/pairs/scan, /api/pairs/backtest
void register_analytics_routes(net::Router& router, Workspace& ws);
/// /api/regimes
void register_regime_routes(net::Router& router, Workspace& ws);

/// /api/lab/rules, /api/lab/run
void register_lab_routes(net::Router& router, Workspace& ws);
/// /api/options/price, /api/options/implied_vol, /api/options/strategy, /api/options/smile
void register_options_routes(net::Router& router);
/// /api/execution/plan
void register_execution_routes(net::Router& router);
/// /api/portfolios/:id/transactions*, /api/portfolios/:id/ledger/start,
/// /api/ledger/example, /api/performance, /api/rebalance
void register_ledger_routes(net::Router& router, Workspace& ws);
// The arena registers itself: ArenaManager::register_routes(net::Router&)
// adds /api/arena/* and the WebSocket route /ws/arena/:id.

}  // namespace qm::app
