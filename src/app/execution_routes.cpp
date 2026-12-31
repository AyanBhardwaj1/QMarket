// HTTP binding of the execution planner (docs/DESK_API.md, "Execution").
// Missing or mistyped fields are 400; invalid values are 422.

#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "qm/app/api.hpp"
#include "qm/app/execution_service.hpp"

namespace qm::app {

namespace {

using net::ApiError;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;

// Nullable number: absent or null -> nullopt; Json::number reports a wrong type.
std::optional<double> opt_number(const Json& obj, std::string_view key) {
  const Json* j = obj.find(key);
  if (!j || j->is_null()) return std::nullopt;
  return obj.number(key);
}

Json nullable(double x) { return std::isfinite(x) ? Json(x) : Json(); }

Json cost_json(const CostSummary& c) {
  return Json::object({{"expected_cost", c.expected_cost},
                       {"cost_sd", c.cost_sd},
                       {"cost_bps", c.cost_bps},
                       {"cost_sd_bps", c.cost_sd_bps}});
}

HttpResponse plan_handler(const HttpRequest& req) {
  const Json body = req.json();
  try {
    ExecutionRequest r;
    const std::string side = body.string_or("side", "sell");
    if (side == "sell") r.side = TradeSide::Sell;
    else if (side == "buy") r.side = TradeSide::Buy;
    else throw std::domain_error("field 'side': must be one of sell, buy (got '" + side + "')");
    r.shares = body.number("shares");
    r.price = body.number("price");
    r.adv = body.number("adv");
    r.daily_vol = body.number("daily_vol");
    r.spread_bps = body.number("spread_bps");
    r.days = body.number("days");
    const std::int64_t periods = body.int_or("periods", 20);
    if (periods < 1 || periods > 2000)
      throw std::domain_error("field 'periods': must be between 1 and 2000 (got " + std::to_string(periods) + ")");
    r.periods = static_cast<int>(periods);
    r.risk_aversion = body.number_or("risk_aversion", 1e-6);
    r.eta = opt_number(body, "eta");
    r.gamma = opt_number(body, "gamma");

    const ExecutionPlan p = plan_execution(r);
    Json frontier = Json::array();
    for (const auto& f : p.frontier)
      frontier.push_back(Json::object(
          {{"risk_aversion", f.risk_aversion}, {"expected_cost", f.expected_cost}, {"cost_sd", f.cost_sd}}));
    Json notes = Json::array();
    for (const auto& n : p.notes) notes.push_back(n);
    Json out = Json::object({
        {"params", Json::object({{"eta", p.params.eta},
                                 {"gamma", p.params.gamma},
                                 {"epsilon", p.params.epsilon},
                                 {"sigma", p.params.sigma},
                                 {"kappa", p.kappa}})},
        {"schedule", Json::object({{"t", Json(p.t)}, {"holdings", Json(p.holdings)}, {"trades", Json(p.trades)}})},
    });
    const Json cost = cost_json(p.cost);
    for (const auto& [k, v] : cost.as_object()) out[k] = v;
    out["twap"] = cost_json(p.twap);
    out["frontier"] = std::move(frontier);
    out["max_participation"] = p.max_participation;
    out["half_life_periods"] = nullable(p.half_life_periods);
    out["notes"] = std::move(notes);
    return HttpResponse::json(out);
  } catch (const std::domain_error& e) {
    throw ApiError::unprocessable(e.what());
  }
}

}  // namespace

void register_execution_routes(net::Router& router) { router.post("/api/execution/plan", plan_handler); }

}  // namespace qm::app
