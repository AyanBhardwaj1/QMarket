// /api/risk, /api/optimize, /api/plan, /api/pairs/scan, /api/pairs/backtest.

#include "qm/app/analytics.hpp"
#include "qm/app/api.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

using net::HttpRequest;
using net::HttpResponse;

void register_analytics_routes(net::Router& router, Workspace& ws) {
  const Workspace* w = &ws;
  router.post("/api/risk", [w](const HttpRequest& req) { return HttpResponse::json(risk_report(req.json(), *w)); });
  router.post("/api/optimize",
              [w](const HttpRequest& req) { return HttpResponse::json(optimize_report(req.json(), *w)); });
  router.post("/api/plan", [w](const HttpRequest& req) { return HttpResponse::json(plan_report(req.json(), *w)); });
  router.post("/api/pairs/scan",
              [w](const HttpRequest& req) { return HttpResponse::json(pairs_scan_report(req.json(), *w)); });
  router.post("/api/pairs/backtest",
              [w](const HttpRequest& req) { return HttpResponse::json(pairs_backtest_report(req.json(), *w)); });
}

}  // namespace qm::app
