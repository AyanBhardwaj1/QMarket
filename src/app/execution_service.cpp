#include "qm/app/execution_service.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

#include "qm/strategy/almgren_chriss.hpp"

namespace qm::app {

namespace {

constexpr double kMaxKappaT = 700.0;  // sinh(kappa T) overflows near 710
constexpr int kFrontierPoints = 12;

std::string fmt(double x) {
  char buf[48];
  std::snprintf(buf, sizeof buf, "%.6g", x);
  return buf;
}

std::string pct(double x) {
  char buf[48];
  std::snprintf(buf, sizeof buf, "%.3g%%", 100.0 * x);
  return buf;
}

std::string money(double x) {
  char buf[48];
  std::snprintf(buf, sizeof buf, "%.0f", x);
  return buf;
}

std::string bps(double x) {
  char buf[48];
  std::snprintf(buf, sizeof buf, "%.2f bps", x);
  return buf;
}

[[noreturn]] void fail(const std::string& field, const std::string& what) {
  throw std::domain_error("field '" + field + "': " + what);
}

void require_positive(double x, const std::string& field, double max) {
  if (!(x > 0.0) || !std::isfinite(x)) fail(field, "must be positive (got " + fmt(x) + ")");
  if (x > max) fail(field, "must be at most " + fmt(max) + " (got " + fmt(x) + ")");
}

strategy::AlmgrenChrissParams model_params(const ExecutionRequest& req, const ImpactParams& ip, double lambda) {
  strategy::AlmgrenChrissParams p;
  p.shares = req.shares;
  p.horizon = req.days;
  p.periods = req.periods;
  p.sigma = ip.sigma;
  p.eta = ip.eta;
  p.gamma = ip.gamma;
  p.epsilon = ip.epsilon;
  p.lambda = lambda;
  return p;
}

double eta_tilde(const strategy::AlmgrenChrissParams& p) { return p.eta - 0.5 * p.gamma * p.horizon / p.periods; }

// kappa from cosh(kappa tau) = 1 + kappa_tilde^2 tau^2 / 2, as in the library.
double kappa_of(double lambda, const strategy::AlmgrenChrissParams& p) {
  const double tau = p.horizon / p.periods;
  const double kt2 = lambda * p.sigma * p.sigma / eta_tilde(p);
  return kt2 > 0.0 ? std::acosh(1.0 + 0.5 * kt2 * tau * tau) / tau : 0.0;
}

// Inverse of kappa_of: the risk aversion that gives urgency kappa.
double lambda_of(double kappa, const strategy::AlmgrenChrissParams& p) {
  const double tau = p.horizon / p.periods;
  const double kt2 = 2.0 * (std::cosh(kappa * tau) - 1.0) / (tau * tau);
  return kt2 * eta_tilde(p) / (p.sigma * p.sigma);
}

CostSummary summarize(const strategy::ExecutionSchedule& s, double notional) {
  CostSummary c;
  c.expected_cost = s.expected_cost;
  c.cost_sd = std::sqrt(std::max(s.variance, 0.0));
  c.cost_bps = 1e4 * c.expected_cost / notional;
  c.cost_sd_bps = 1e4 * c.cost_sd / notional;
  return c;
}

}  // namespace

ImpactParams calibrate_impact(const ExecutionRequest& req) {
  const double spread = req.price * req.spread_bps * 1e-4;
  ImpactParams ip;
  ip.epsilon = 0.5 * spread;
  ip.sigma = req.price * req.daily_vol;
  ip.gamma_calibrated = !req.gamma.has_value();
  ip.eta_calibrated = !req.eta.has_value();
  ip.gamma = req.gamma ? *req.gamma : spread / (0.1 * req.adv);
  ip.eta = req.eta ? *req.eta : spread / (0.01 * req.adv);
  return ip;
}

void validate_execution(const ExecutionRequest& req) {
  require_positive(req.shares, "shares", 1e12);
  require_positive(req.price, "price", 1e9);
  require_positive(req.adv, "adv", 1e13);
  require_positive(req.daily_vol, "daily_vol", 1.0);
  if (!(req.spread_bps >= 0.0 && req.spread_bps < 1e4))
    fail("spread_bps", "must be between 0 and 10000 (got " + fmt(req.spread_bps) + ")");
  require_positive(req.days, "days", 3650.0);
  if (req.periods < 1 || req.periods > 2000)
    fail("periods", "must be between 1 and 2000 (got " + std::to_string(req.periods) + ")");
  if (!(req.risk_aversion >= 0.0) || !std::isfinite(req.risk_aversion))
    fail("risk_aversion", "must be zero or positive (got " + fmt(req.risk_aversion) + ")");
  if (req.eta && !(*req.eta > 0.0 && std::isfinite(*req.eta)))
    fail("eta", "must be positive (got " + fmt(*req.eta) + ")");
  if (req.gamma && !(*req.gamma >= 0.0 && std::isfinite(*req.gamma)))
    fail("gamma", "must be zero or positive (got " + fmt(*req.gamma) + ")");
  if (!req.eta && !(req.spread_bps > 0.0))
    fail("spread_bps", "must be positive unless eta is given: temporary impact is calibrated from the spread");

  const ImpactParams ip = calibrate_impact(req);
  const auto p = model_params(req, ip, req.risk_aversion);
  if (!(eta_tilde(p) > 0.0))
    fail("eta", "temporary impact " + fmt(ip.eta) + " must exceed gamma * tau / 2 = " +
                    fmt(0.5 * ip.gamma * req.days / req.periods) + "; use more periods or a smaller gamma");
  if (kappa_of(req.risk_aversion, p) * req.days > kMaxKappaT)
    fail("risk_aversion", fmt(req.risk_aversion) +
                              " is so large that the whole order would trade at once; use a smaller value");
}

ExecutionPlan plan_execution(const ExecutionRequest& req) {
  validate_execution(req);
  ExecutionPlan plan;
  plan.params = calibrate_impact(req);
  const double notional = req.shares * req.price;
  const double tau = req.days / req.periods;
  const double sign = req.side == TradeSide::Sell ? 1.0 : -1.0;

  auto p = model_params(req, plan.params, req.risk_aversion);
  const strategy::ExecutionSchedule s = strategy::almgren_chriss(p);
  plan.kappa = s.kappa;
  plan.t = s.times;
  plan.holdings.reserve(s.holdings.size());
  for (double x : s.holdings) plan.holdings.push_back(sign * x);
  plan.trades.reserve(s.trades.size());
  double peak = 0.0;
  for (double n : s.trades) {
    plan.trades.push_back(sign * n);
    peak = std::max(peak, std::fabs(n));
  }
  plan.cost = summarize(s, notional);
  plan.max_participation = peak / (req.adv * tau);
  plan.half_life_periods = s.kappa > 0.0 ? 1.0 / (s.kappa * tau) : std::numeric_limits<double>::infinity();

  p.lambda = 0.0;
  plan.twap = summarize(strategy::almgren_chriss(p), notional);

  // Frontier: lambda * 10^[-2, 2], log-spaced, increasing in risk aversion.
  const double centre = req.risk_aversion > 0.0 ? req.risk_aversion : lambda_of(1.0 / req.days, p);
  for (int i = 0; i < kFrontierPoints; ++i) {
    const double lambda = centre * std::pow(10.0, -2.0 + 4.0 * i / (kFrontierPoints - 1));
    if (kappa_of(lambda, p) * req.days > kMaxKappaT) continue;
    p.lambda = lambda;
    const auto fs = strategy::almgren_chriss(p);
    plan.frontier.push_back({lambda, fs.expected_cost, std::sqrt(std::max(fs.variance, 0.0))});
  }

  // Plain-language notes.
  const auto& ip = plan.params;
  if (ip.eta_calibrated && ip.gamma_calibrated) {
    plan.notes.push_back(
        "Impact calibrated from the spread and ADV with the Almgren-Chriss (2000) rules of thumb: epsilon is half "
        "the spread, gamma = spread / (10% of ADV), eta = spread / (1% of ADV).");
  } else {
    plan.notes.push_back(std::string("Impact: eta ") + (ip.eta_calibrated ? "calibrated from the spread and ADV" : "as given") +
                         ", gamma " + (ip.gamma_calibrated ? "calibrated from the spread and ADV" : "as given") +
                         "; epsilon is half the spread.");
  }
  plan.notes.push_back("The order is " + pct(req.shares / req.adv) + " of ADV, " +
                       pct(req.shares / (req.adv * req.days)) + " of the volume expected over the horizon.");
  if (plan.max_participation > 0.25)
    plan.notes.push_back("Peak participation is " + pct(plan.max_participation) +
                         " of expected volume. Linear impact understates costs at this rate; a longer horizon or more "
                         "periods would spread the order.");
  else if (plan.max_participation > 0.1)
    plan.notes.push_back("Peak participation is " + pct(plan.max_participation) +
                         " of expected volume; above about 10% impact tends to grow faster than linearly.");
  if (req.risk_aversion > 0.0) {
    plan.notes.push_back("Compared with even (TWAP) trading, this schedule costs " +
                         money(plan.cost.expected_cost - plan.twap.expected_cost) + " (" +
                         bps(plan.cost.cost_bps - plan.twap.cost_bps) + ") more on average and lowers the "
                         "cost standard deviation by " + money(plan.twap.cost_sd - plan.cost.cost_sd) + " (" +
                         pct(1.0 - plan.cost.cost_sd / plan.twap.cost_sd) + ").");
  } else {
    plan.notes.push_back("With zero risk aversion the optimal schedule is even (TWAP) trading.");
  }
  return plan;
}

}  // namespace qm::app
