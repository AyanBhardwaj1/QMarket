// HTTP binding of the options lab (docs/DESK_API.md, "Options"). Handlers
// parse the body into the service structs of qm/app/options_service.hpp and
// serialise the result; they hold no logic of their own.
//
// Status codes: a missing field or a value of the wrong JSON type is 400
// (JsonTypeError); a well-typed but meaningless value is 422, from the
// std::domain_error thrown by the service validators.

#include <cmath>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "qm/app/api.hpp"
#include "qm/app/options_service.hpp"

namespace qm::app {

namespace {

using net::ApiError;
using net::HttpRequest;
using net::HttpResponse;
using net::Json;
using net::JsonTypeError;
using pricing::OptionType;

const char* json_type_name(Json::Type t) {
  switch (t) {
    case Json::Type::Null: return "null";
    case Json::Type::Bool: return "boolean";
    case Json::Type::Number: return "number";
    case Json::Type::String: return "string";
    case Json::Type::Array: return "array";
    case Json::Type::Object: return "object";
  }
  return "value";
}

// --- Field access. Errors name the full path, e.g. 'legs[2].strike'. --------

const Json* present(const Json& obj, std::string_view key) {
  const Json* j = obj.find(key);
  return j && !j->is_null() ? j : nullptr;
}

[[noreturn]] void wrong_type(const std::string& path, const char* want, const Json& got) {
  throw JsonTypeError("field '" + path + "': expected " + want + ", got " + json_type_name(got.type()));
}

[[noreturn]] void missing(const std::string& path) { throw JsonTypeError("missing required field '" + path + "'"); }

double req_number(const Json& obj, std::string_view key, const std::string& prefix = {}) {
  const Json* j = present(obj, key);
  if (!j) missing(prefix + std::string(key));
  if (!j->is_number()) wrong_type(prefix + std::string(key), "number", *j);
  return j->as_number();
}

std::optional<double> opt_number(const Json& obj, std::string_view key, const std::string& prefix = {}) {
  const Json* j = present(obj, key);
  if (!j) return std::nullopt;
  if (!j->is_number()) wrong_type(prefix + std::string(key), "number", *j);
  return j->as_number();
}

double number_or(const Json& obj, std::string_view key, double def, const std::string& prefix = {}) {
  return opt_number(obj, key, prefix).value_or(def);
}

std::optional<std::string> opt_string(const Json& obj, std::string_view key, const std::string& prefix = {}) {
  const Json* j = present(obj, key);
  if (!j) return std::nullopt;
  if (!j->is_string()) wrong_type(prefix + std::string(key), "string", *j);
  return j->as_string();
}

std::string req_string(const Json& obj, std::string_view key, const std::string& prefix = {}) {
  auto s = opt_string(obj, key, prefix);
  if (!s) missing(prefix + std::string(key));
  return *s;
}

const Json::Array& req_array(const Json& obj, std::string_view key) {
  const Json* j = present(obj, key);
  if (!j) missing(std::string(key));
  if (!j->is_array()) wrong_type(std::string(key), "array", *j);
  return j->as_array();
}

const Json& req_object(const Json& obj, std::string_view key) {
  const Json* j = present(obj, key);
  if (!j) missing(std::string(key));
  if (!j->is_object()) wrong_type(std::string(key), "object", *j);
  return *j;
}

template <class E>
E parse_enum(const std::string& value, std::initializer_list<std::pair<const char*, E>> options,
             const std::string& field) {
  std::string allowed;
  for (const auto& [name, e] : options) {
    if (value == name) return e;
    if (!allowed.empty()) allowed += ", ";
    allowed += name;
  }
  throw std::domain_error("field '" + field + "': must be one of " + allowed + " (got '" + value + "')");
}

OptionType parse_type(const std::string& s, const std::string& field) {
  return parse_enum<OptionType>(s, {{"call", OptionType::Call}, {"put", OptionType::Put}}, field);
}

ExerciseStyle parse_style(const Json& body) {
  return parse_enum<ExerciseStyle>(opt_string(body, "style").value_or("european"),
                                   {{"european", ExerciseStyle::European}, {"american", ExerciseStyle::American}},
                                   "style");
}

Json nullable(double x) { return std::isfinite(x) ? Json(x) : Json(); }

/// Runs a handler body, mapping semantic validation failures to 422.
template <class F>
HttpResponse guarded(F&& body) {
  try {
    return body();
  } catch (const std::domain_error& e) {
    throw ApiError::unprocessable(e.what());
  }
}

// --- Serialisation -----------------------------------------------------------

Json greeks_json(const DisplayGreeks& g) {
  return Json::object({{"delta", g.delta},
                       {"gamma", g.gamma},
                       {"vega", g.vega},
                       {"theta", g.theta},
                       {"rho", g.rho},
                       {"vanna", g.vanna},
                       {"volga", g.volga}});
}

Json position_greeks_json(const PositionGreeks& g) {
  return Json::object({{"delta", g.delta}, {"gamma", g.gamma}, {"vega", g.vega}, {"theta", g.theta}});
}

// --- Handlers ------------------------------------------------------------------

HttpResponse price_handler(const HttpRequest& req) {
  const Json body = req.json();
  return guarded([&] {
    OptionContract c;
    c.type = parse_type(req_string(body, "type"), "type");
    c.style = parse_style(body);
    c.model = parse_enum<PricingModel>(opt_string(body, "model").value_or("black_scholes"),
                                       {{"black_scholes", PricingModel::BlackScholes}, {"heston", PricingModel::Heston}},
                                       "model");
    c.spot = req_number(body, "spot");
    c.strike = req_number(body, "strike");
    c.days = req_number(body, "days");
    c.rate = number_or(body, "rate", 0.0);
    c.dividend = number_or(body, "dividend", 0.0);
    if (c.model == PricingModel::BlackScholes) {
      c.vol = req_number(body, "vol");
    } else {
      c.vol = number_or(body, "vol", 0.0);  // type-checked, unused
      const Json& h = req_object(body, "heston");
      c.heston = {req_number(h, "v0", "heston."), req_number(h, "kappa", "heston."), req_number(h, "theta", "heston."),
                  req_number(h, "sigma", "heston."), req_number(h, "rho", "heston.")};
    }
    const OptionValuation v = value_option(c);
    return HttpResponse::json(Json::object({
        {"price", v.price},
        {"intrinsic", v.intrinsic},
        {"time_value", v.time_value},
        {"early_exercise_premium", v.early_exercise_premium ? Json(*v.early_exercise_premium) : Json()},
        {"greeks", greeks_json(v.greeks)},
        {"prob_itm", v.prob_itm},
        {"breakeven", v.breakeven},
        {"implied_vol", nullable(v.implied_vol)},
        {"model", c.model == PricingModel::Heston ? "heston" : "black_scholes"},
    }));
  });
}

HttpResponse implied_vol_handler(const HttpRequest& req) {
  const Json body = req.json();
  return guarded([&] {
    ImpliedVolRequest r;
    r.type = parse_type(req_string(body, "type"), "type");
    r.style = parse_style(body);
    r.price = req_number(body, "price");
    r.spot = req_number(body, "spot");
    r.strike = req_number(body, "strike");
    r.days = req_number(body, "days");
    r.rate = number_or(body, "rate", 0.0);
    r.dividend = number_or(body, "dividend", 0.0);
    return HttpResponse::json(Json::object({{"implied_vol", implied_vol_from_price(r)}}));
  });
}

HttpResponse strategy_handler(const HttpRequest& req) {
  const Json body = req.json();
  return guarded([&] {
    StrategySpec s;
    s.spot = req_number(body, "spot");
    s.rate = number_or(body, "rate", 0.0);
    s.dividend = number_or(body, "dividend", 0.0);
    s.vol = req_number(body, "vol");
    s.multiplier = number_or(body, "multiplier", 100.0);
    s.eval_days = number_or(body, "eval_days", 0.0);
    s.prob_model = parse_enum<PriceModel>(opt_string(body, "prob_model").value_or("lognormal"),
                                          {{"lognormal", PriceModel::Lognormal}, {"student_t", PriceModel::StudentT}},
                                          "prob_model");
    s.dof = number_or(body, "dof", 4.0);
    const Json::Array& legs = req_array(body, "legs");
    for (std::size_t i = 0; i < legs.size(); ++i) {
      const std::string p = "legs[" + std::to_string(i) + "].";
      const Json& lj = legs[i];
      if (!lj.is_object()) wrong_type("legs[" + std::to_string(i) + "]", "object", lj);
      StrategyLeg leg;
      leg.instrument = parse_enum<LegInstrument>(
          req_string(lj, "instrument", p),
          {{"call", LegInstrument::Call}, {"put", LegInstrument::Put}, {"stock", LegInstrument::Stock}},
          p + "instrument");
      leg.side = parse_enum<int>(opt_string(lj, "side", p).value_or("long"), {{"long", 1}, {"short", -1}}, p + "side");
      leg.quantity = number_or(lj, "quantity", 1.0, p);
      if (leg.instrument == LegInstrument::Stock) {
        (void)opt_number(lj, "strike", p);
        (void)opt_number(lj, "days", p);
      } else {
        leg.strike = req_number(lj, "strike", p);
        leg.days = req_number(lj, "days", p);
      }
      leg.premium = opt_number(lj, "premium", p);
      leg.vol = opt_number(lj, "vol", p);
      s.legs.push_back(leg);
    }
    if (const Json* pr = present(body, "price_range")) {
      if (!pr->is_array()) wrong_type("price_range", "array", *pr);
      for (const Json& e : pr->as_array())
        if (!e.is_number()) wrong_type("price_range", "array of numbers", e);
      if (pr->size() != 2) throw std::domain_error("field 'price_range': must hold exactly two numbers [low, high]");
      s.price_range = std::make_pair(pr->at(0).as_number(), pr->at(1).as_number());
    }

    const StrategyResult r = analyze_strategy(s);
    Json legs_out = Json::array();
    for (std::size_t i = 0; i < r.legs.size(); ++i)
      legs_out.push_back(Json::object({{"index", i},
                                       {"price", r.legs[i].price},
                                       {"cost", r.legs[i].cost},
                                       {"greeks", position_greeks_json(r.legs[i].greeks)}}));
    return HttpResponse::json(Json::object({
        {"net_premium", r.net_premium},
        {"legs", std::move(legs_out)},
        {"grid", Json::object({{"prices", Json(r.prices)},
                               {"expiry_pnl", Json(r.expiry_pnl)},
                               {"horizon_pnl", Json(r.horizon_pnl)},
                               {"today_pnl", Json(r.today_pnl)}})},
        {"horizon_days", r.horizon_days},
        {"expiry_days", r.expiry_days},
        {"breakevens", Json(r.breakevens)},
        {"max_profit", r.max_profit},
        {"max_loss", r.max_loss},
        {"profit_unbounded", r.profit_unbounded},
        {"loss_unbounded", r.loss_unbounded},
        {"greeks", position_greeks_json(r.greeks)},
        {"prob_profit", r.prob_profit},
        {"expected_pnl", r.expected_pnl},
    }));
  });
}

HttpResponse smile_handler(const HttpRequest& req) {
  const Json body = req.json();
  return guarded([&] {
    SmileSpec s;
    s.spot = req_number(body, "spot");
    s.days = req_number(body, "days");
    s.rate = number_or(body, "rate", 0.0);
    s.dividend = number_or(body, "dividend", 0.0);
    const Json::Array& quotes = req_array(body, "quotes");
    for (std::size_t i = 0; i < quotes.size(); ++i) {
      const std::string p = "quotes[" + std::to_string(i) + "].";
      const Json& qj = quotes[i];
      if (!qj.is_object()) wrong_type("quotes[" + std::to_string(i) + "]", "object", qj);
      SmileQuote q;
      q.strike = req_number(qj, "strike", p);
      q.iv = opt_number(qj, "iv", p);
      q.price = opt_number(qj, "price", p);
      if (q.price) {
        if (const auto t = opt_string(qj, "type", p)) q.type = parse_type(*t, p + "type");
        else if (!q.iv) missing(p + "type");  // with both iv and price the validator reports the conflict
      }
      s.quotes.push_back(q);
    }

    const SmileResult r = fit_smile(s);
    Json points = Json::array(), curve = Json::array(), density = Json::array();
    for (const auto& pt : r.points)
      points.push_back(Json::object({{"strike", pt.strike}, {"iv", pt.iv}, {"fitted_iv", pt.fitted_iv}}));
    for (const auto& [K, iv] : r.curve) curve.push_back(Json::object({{"strike", K}, {"iv", iv}}));
    for (const auto& [K, pdf] : r.density) density.push_back(Json::object({{"strike", K}, {"pdf", pdf}}));
    return HttpResponse::json(Json::object({
        {"forward", r.forward},
        {"svi", Json::object({{"a", r.svi.a}, {"b", r.svi.b}, {"rho", r.svi.rho}, {"m", r.svi.m}, {"sigma", r.svi.sigma}})},
        {"rmse_vol", r.rmse_vol},
        {"points", std::move(points)},
        {"curve", std::move(curve)},
        {"density", std::move(density)},
        {"butterfly", Json::object({{"arbitrage_free", r.arbitrage_free},
                                    {"min_g", r.min_g},
                                    {"at_strike", r.min_g_strike}})},
        {"atm_vol", nullable(r.atm_vol)},
        {"skew_25d", nullable(r.skew_25d)},
    }));
  });
}

}  // namespace

void register_options_routes(net::Router& router) {
  router.post("/api/options/price", price_handler);
  router.post("/api/options/implied_vol", implied_vol_handler);
  router.post("/api/options/strategy", strategy_handler);
  router.post("/api/options/smile", smile_handler);
}

}  // namespace qm::app
