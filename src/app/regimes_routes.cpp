// /api/regimes.

#include "qm/app/analytics.hpp"
#include "qm/app/api.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

using net::HttpRequest;
using net::HttpResponse;

void register_regime_routes(net::Router& router, Workspace& ws) {
  const Workspace* w = &ws;
  router.post("/api/regimes",
              [w](const HttpRequest& req) { return HttpResponse::json(regimes_report(req.json(), *w)); });
}

}  // namespace qm::app
