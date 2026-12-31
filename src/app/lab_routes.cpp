// /api/lab/rules and /api/lab/run: the strategy lab (docs/DESK_API.md, "Strategy lab").

#include "qm/app/analytics.hpp"
#include "qm/app/api.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

using net::HttpRequest;
using net::HttpResponse;

void register_lab_routes(net::Router& router, Workspace& ws) {
  const Workspace* w = &ws;
  router.get("/api/lab/rules", [](const HttpRequest&) { return HttpResponse::json(lab_rules_catalog()); });
  router.post("/api/lab/run", [w](const HttpRequest& req) { return HttpResponse::json(lab_run_report(req.json(), *w)); });
}

}  // namespace qm::app
