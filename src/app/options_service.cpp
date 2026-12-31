#include "qm/app/options_service.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>
#include <tuple>

#include "qm/core/rng.hpp"
#include "qm/math/optimize.hpp"
#include "qm/math/special.hpp"
#include "qm/pricing/american.hpp"
#include "qm/pricing/quadrature.hpp"

namespace qm::app {

using pricing::OptionType;

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kMaxYears = 50.0;
constexpr double kMinVol = 1e-3;
constexpr double kMaxVol = 5.0;

std::string fmt(double x) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.6g", x);
  return buf;
}

[[noreturn]] void fail(const std::string& field, const std::string& what) {
  throw std::domain_error("field '" + field + "': " + what);
}

void require_positive(double x, const std::string& field, double max = 1e12) {
  if (!(x > 0.0) || !std::isfinite(x)) fail(field, "must be positive (got " + fmt(x) + ")");
  if (x > max) fail(field, "must be at most " + fmt(max) + " (got " + fmt(x) + ")");
}

void require_range(double x, double lo, double hi, const std::string& field) {
  if (!(x >= lo && x <= hi)) fail(field, "must be between " + fmt(lo) + " and " + fmt(hi) + " (got " + fmt(x) + ")");
}

void require_days(double days, const std::string& field) {
  require_positive(days, field, kMaxYears * kDaysPerYear);
}

void require_vol(double v, const std::string& field) {
  if (!(v >= kMinVol && v <= kMaxVol))
    fail(field, "must be between " + fmt(kMinVol) + " and " + fmt(kMaxVol) + " (got " + fmt(v) + ")");
}

void require_carry(double rate, double dividend) {
  require_range(rate, -1.0, 1.0, "rate");
  require_range(dividend, -1.0, 1.0, "dividend");
}

const char* type_name(OptionType t) { return t == OptionType::Call ? "call" : "put"; }

double intrinsic_value(OptionType type, double S, double K) noexcept {
  return std::max(pricing::payoff_sign(type) * (S - K), 0.0);
}

double bs_d2(double S, double K, double T, double r, double q, double sigma) noexcept {
  const double sd = sigma * std::sqrt(T);
  return (std::log(S / K) + (r - q) * T) / sd - 0.5 * sd;
}

double lr_tree(OptionType type, double S, double K, double T, double r, double q, double sigma, bool american) {
  try {
    return pricing::binomial_price(type, S, K, T, r, q, sigma, kAmericanTreeSteps, american,
                                   pricing::Lattice::LeisenReimer);
  } catch (const std::domain_error&) {
    throw std::domain_error(
        "the Leisen-Reimer tree has no arbitrage-free branching for these inputs; the volatility is too low "
        "relative to the carry over one time step");
  }
}

// Central-difference Greeks of a pricing function f(S, dvol, T, r), where
// dvol is an additive shift of the model's volatility. Delta and gamma use
// separate spot bumps: the truncation error of either scales with
// (h / (sigma sqrt(T) S))^2, while lattice noise from the exercise boundary
// is amplified by 1/h for delta but 1/h^2 for gamma.
struct Bumps {
  double delta_S, gamma_S, vol, T, r;
};

template <class F>
DisplayGreeks bump_greeks(F&& f, double S, double T, double r, const Bumps& h, double base) {
  DisplayGreeks g;
  g.delta = (f(S + h.delta_S, 0.0, T, r) - f(S - h.delta_S, 0.0, T, r)) / (2.0 * h.delta_S);
  const double up = f(S + h.gamma_S, 0.0, T, r), dn = f(S - h.gamma_S, 0.0, T, r);
  g.gamma = (up - 2.0 * base + dn) / (h.gamma_S * h.gamma_S);
  const double vu = f(S, h.vol, T, r), vd = f(S, -h.vol, T, r);
  g.vega = 0.01 * (vu - vd) / (2.0 * h.vol);
  g.volga = 1e-4 * (vu - 2.0 * base + vd) / (h.vol * h.vol);
  const double cross = f(S + h.gamma_S, h.vol, T, r) - f(S + h.gamma_S, -h.vol, T, r) -
                       f(S - h.gamma_S, h.vol, T, r) + f(S - h.gamma_S, -h.vol, T, r);
  g.vanna = 0.01 * cross / (4.0 * h.gamma_S * h.vol);
  g.theta = -(f(S, 0.0, T + h.T, r) - f(S, 0.0, T - h.T, r)) / (2.0 * h.T) / kDaysPerYear;
  g.rho = 0.01 * (f(S, 0.0, T, r + h.r) - f(S, 0.0, T, r - h.r)) / (2.0 * h.r);
  return g;
}

// Spot bumps proportional to the terminal standard deviation sigma sqrt(T) S.
// The lattice needs wider bumps than the (smooth, ~1e-13 accurate) COS prices.
Bumps bump_sizes(double S, double T, double vol_scale, double vol_bump, bool lattice) {
  const double sd = vol_scale * std::sqrt(T);
  Bumps h;
  if (lattice) {
    h.delta_S = S * std::clamp(0.03 * sd, 1e-4, 3e-3);
    h.gamma_S = S * std::clamp(0.05 * sd, 2e-4, 5e-3);
  } else {
    h.delta_S = S * std::clamp(0.01 * sd, 1e-5, 1e-3);
    h.gamma_S = S * std::clamp(0.02 * sd, 1e-4, 2e-3);
  }
  h.vol = vol_bump;
  h.T = std::min(0.5 / kDaysPerYear, 0.25 * T);
  h.r = 1e-4;
  return h;
}

pricing::HestonParams shift_vol(pricing::HestonParams p, double dv) noexcept {
  p.v0 = std::pow(std::sqrt(p.v0) + dv, 2);
  p.theta = std::pow(std::sqrt(p.theta) + dv, 2);
  return p;
}

}  // namespace

// ---------------------------------------------------------------------------
// Single option
// ---------------------------------------------------------------------------

DisplayGreeks to_display(const pricing::Greeks& g) noexcept {
  DisplayGreeks d;
  d.delta = g.delta;
  d.gamma = g.gamma;
  d.vega = 0.01 * g.vega;
  d.theta = g.theta / kDaysPerYear;
  d.rho = 0.01 * g.rho;
  d.vanna = 0.01 * g.vanna;
  d.volga = 1e-4 * g.volga;
  return d;
}

void validate_contract(const OptionContract& c) {
  require_positive(c.spot, "spot");
  require_positive(c.strike, "strike");
  require_days(c.days, "days");
  require_carry(c.rate, c.dividend);
  if (c.model == PricingModel::BlackScholes) {
    require_vol(c.vol, "vol");
    return;
  }
  if (c.style == ExerciseStyle::American)
    fail("model", "heston prices European options only; American options use the Leisen-Reimer tree "
                  "under black_scholes");
  const auto& h = c.heston;
  require_positive(h.v0, "heston.v0", 4.0);
  require_positive(h.kappa, "heston.kappa", 100.0);
  require_positive(h.theta, "heston.theta", 4.0);
  if (!(h.sigma >= kMinVol && h.sigma <= kMaxVol))
    fail("heston.sigma", "must be between " + fmt(kMinVol) + " and " + fmt(kMaxVol) + " (got " + fmt(h.sigma) +
                             "); use black_scholes for constant volatility");
  if (!(std::fabs(h.rho) < 1.0)) fail("heston.rho", "must be strictly between -1 and 1 (got " + fmt(h.rho) + ")");
}

double option_price(const OptionContract& c) {
  validate_contract(c);
  const double T = c.years();
  if (c.model == PricingModel::Heston)
    return pricing::heston_price_cos(c.type, c.spot, c.strike, T, c.rate, c.dividend, c.heston);
  if (c.style == ExerciseStyle::American)
    return lr_tree(c.type, c.spot, c.strike, T, c.rate, c.dividend, c.vol, true);
  return pricing::bs_price(c.type, c.spot, c.strike, T, c.rate, c.dividend, c.vol);
}

double heston_prob_above(double S, double K, double T, double r, double q, const pricing::HestonParams& p) {
  using cd = std::complex<double>;
  const double x = std::log(S / K);
  // Truncate where the integrand envelope |phi(u)|/u is negligible.
  double umax = 8.0;
  while (umax < 1e5 && std::abs(pricing::heston_cf(cd(umax, 0.0), T, r, q, p)) / umax > 1e-14) umax *= 1.5;
  const double width = std::min(0.5, 1.0 / (std::fabs(x) + std::fabs((r - q) * T) + 1.0));
  const int panels = std::min(20'000, static_cast<int>(std::ceil(umax / width)));
  auto integrand = [&](double u) {
    const cd v = cd(std::cos(u * x), std::sin(u * x)) * pricing::heston_cf(cd(u, 0.0), T, r, q, p) / cd(0.0, u);
    return v.real();
  };
  const double P2 = 0.5 + pricing::gauss_legendre_composite(integrand, 0.0, umax, panels) / std::numbers::pi;
  return std::clamp(P2, 0.0, 1.0);
}

OptionValuation value_option(const OptionContract& c) {
  validate_contract(c);
  const double S = c.spot, K = c.strike, T = c.years(), r = c.rate, q = c.dividend;
  const double w = pricing::payoff_sign(c.type);
  OptionValuation v;
  v.intrinsic = intrinsic_value(c.type, S, K);

  if (c.model == PricingModel::Heston) {
    const auto& hp = c.heston;
    auto f = [&](double s, double dv, double t, double rr) {
      return pricing::heston_price_cos(c.type, s, K, t, rr, q, dv == 0.0 ? hp : shift_vol(hp, dv));
    };
    v.price = f(S, 0.0, T, r);
    const double hv = std::min({1e-3, 0.5 * std::sqrt(hp.v0), 0.5 * std::sqrt(hp.theta)});
    v.greeks = bump_greeks(f, S, T, r, bump_sizes(S, T, std::sqrt(std::max(hp.v0, hp.theta)), hv, false), v.price);
    const double above = heston_prob_above(S, K, T, r, q, hp);
    v.prob_itm = c.type == OptionType::Call ? above : 1.0 - above;
    v.implied_vol = pricing::implied_vol(c.type, v.price, S, K, T, r, q);
  } else if (c.style == ExerciseStyle::American) {
    auto f = [&](double s, double dv, double t, double rr) { return lr_tree(c.type, s, K, t, rr, q, c.vol + dv, true); };
    v.price = f(S, 0.0, T, r);
    const double european = lr_tree(c.type, S, K, T, r, q, c.vol, false);
    v.early_exercise_premium = std::max(v.price - european, 0.0);
    v.greeks = bump_greeks(f, S, T, r, bump_sizes(S, T, c.vol, std::min(0.01, 0.5 * c.vol), true), v.price);
    v.prob_itm = math::norm_cdf(w * bs_d2(S, K, T, r, q, c.vol));
    v.implied_vol = c.vol;
  } else {
    const pricing::Greeks g = pricing::bs_greeks(c.type, S, K, T, r, q, c.vol);
    v.price = g.price;
    v.greeks = to_display(g);
    v.prob_itm = math::norm_cdf(w * bs_d2(S, K, T, r, q, c.vol));
    v.implied_vol = c.vol;
  }
  v.time_value = v.price - v.intrinsic;
  v.breakeven = K + w * v.price;
  return v;
}

// ---------------------------------------------------------------------------
// Implied volatility
// ---------------------------------------------------------------------------

PremiumBounds european_premium_bounds(OptionType type, double S, double K, double T, double r, double q) {
  const double fs = S * std::exp(-q * T), fk = K * std::exp(-r * T);
  const double w = pricing::payoff_sign(type);
  return {std::max(w * (fs - fk), 0.0), type == OptionType::Call ? fs : fk};
}

PremiumBounds american_premium_bounds(OptionType type, double S, double K, double T, double r, double q) {
  const PremiumBounds eu = european_premium_bounds(type, S, K, T, r, q);
  return {std::max(intrinsic_value(type, S, K), eu.lower), type == OptionType::Call ? S : K};
}

double implied_vol_from_price(const ImpliedVolRequest& req) {
  require_positive(req.spot, "spot");
  require_positive(req.strike, "strike");
  require_days(req.days, "days");
  require_carry(req.rate, req.dividend);
  require_positive(req.price, "price");
  const double S = req.spot, K = req.strike, T = req.days / kDaysPerYear, r = req.rate, q = req.dividend;
  const bool american = req.style == ExerciseStyle::American;
  const PremiumBounds b = american ? american_premium_bounds(req.type, S, K, T, r, q)
                                   : european_premium_bounds(req.type, S, K, T, r, q);
  const double slack = 1e-12 * std::max(S, K);
  if (req.price < b.lower - slack || req.price >= b.upper)
    fail("price", fmt(req.price) + " is outside the no-arbitrage range for this " +
                      std::string(american ? "American " : "European ") + type_name(req.type) + ": it must be at least " +
                      fmt(b.lower) + (american ? " (the larger of intrinsic and discounted intrinsic value)"
                                               : " (the discounted intrinsic value)") +
                      " and below " + fmt(b.upper));

  const double european = pricing::implied_vol(req.type, req.price, S, K, T, r, q);
  if (!american) {
    if (!std::isfinite(european)) fail("price", fmt(req.price) + " implies a volatility above 2000%");
    return european;
  }

  // American: the LR price is increasing in sigma, and at a given sigma it is
  // worth at least the European, so the European implied vol is an upper bracket.
  auto f = [&](double s) { return lr_tree(req.type, S, K, T, r, q, s, true) - req.price; };
  double hi = std::isfinite(european) && european > 0.0 ? std::max(european, 2.0 * kMinVol) : 1.0;
  double fhi = f(hi);
  while (fhi < 0.0) {
    if (hi >= kMaxVol) fail("price", fmt(req.price) + " implies a volatility above " + fmt(100 * kMaxVol) + "%");
    hi = std::min(1.5 * hi, kMaxVol);
    fhi = f(hi);
  }
  double lo = 0.5 * hi;
  for (;;) {
    double flo;
    try {
      flo = f(lo);
    } catch (const std::domain_error&) {
      flo = 1.0;  // lattice undefined at this vol: treat as too low to bracket
    }
    if (flo < 0.0) break;
    if (lo <= kMinVol)
      fail("price", fmt(req.price) + " is at or below the American value at " + fmt(100 * kMinVol) +
                        "% volatility, so no implied volatility exists");
    hi = lo;
    lo = std::max(0.5 * lo, kMinVol);
  }
  return math::brent_root(f, lo, hi, 1e-9, 100);
}

// ---------------------------------------------------------------------------
// Strategy builder
// ---------------------------------------------------------------------------

namespace {

constexpr double kExpired = 1e-9;  // remaining days treated as expiry

struct PreparedLeg {
  LegInstrument instrument;
  OptionType type;
  double units;  // side * quantity * multiplier
  double strike, days, vol, premium;
};

class Position {
 public:
  explicit Position(const StrategySpec& s) : spot_(s.spot), r_(s.rate), q_(s.dividend) {
    for (const auto& leg : s.legs) {
      PreparedLeg p;
      p.instrument = leg.instrument;
      p.type = leg.instrument == LegInstrument::Put ? OptionType::Put : OptionType::Call;
      p.units = leg.side * leg.quantity * s.multiplier;
      p.strike = leg.strike;
      p.days = leg.days;
      p.vol = leg.vol.value_or(s.vol);
      if (leg.instrument == LegInstrument::Stock) {
        p.premium = s.spot;
      } else {
        p.premium = leg.premium ? *leg.premium
                                : pricing::bs_price(p.type, s.spot, p.strike, p.days / kDaysPerYear, r_, q_, p.vol);
        has_options_ = true;
        earliest_ = std::min(earliest_, p.days);
      }
      legs_.push_back(p);
    }
  }

  const std::vector<PreparedLeg>& legs() const noexcept { return legs_; }
  double spot() const noexcept { return spot_; }
  double rate() const noexcept { return r_; }
  double dividend() const noexcept { return q_; }
  bool has_options() const noexcept { return has_options_; }
  double earliest_expiry() const noexcept { return earliest_; }

  /// Net long calls plus long stock lots: the slope of the P&L as S -> inf.
  double upside_exposure() const noexcept {
    double n = 0.0;
    for (const auto& l : legs_)
      if (l.instrument != LegInstrument::Put) n += l.units;
    return n;
  }

 private:
  double spot_, r_, q_;
  std::vector<PreparedLeg> legs_;
  bool has_options_ = false;
  double earliest_ = std::numeric_limits<double>::infinity();
};

/// P&L in currency at a fixed time t (days from now) as a function of the
/// spot. Option legs with no life left pay intrinsic value; the others are
/// Black-Scholes values with their constants cached, so an evaluation costs
/// one log plus two erfc per live leg (the Monte Carlo calls it 200,000 times).
class PnlCurve {
 public:
  PnlCurve(const Position& pos, double t) {
    const double r = pos.rate(), q = pos.dividend();
    for (const auto& l : pos.legs()) {
      if (l.instrument == LegInstrument::Stock) {
        linear_ += l.units;
        constant_ -= l.units * pos.spot();
        continue;
      }
      constant_ -= l.units * l.premium;
      const double w = pricing::payoff_sign(l.type);
      const double rem = l.days - t;
      if (rem <= kExpired) {
        expired_.push_back({l.units, w, l.strike});
        continue;
      }
      const double tau = rem / kDaysPerYear;
      live_.push_back({l.units, w, std::log(l.strike), l.strike * std::exp(-r * tau), std::exp(-q * tau),
                       l.vol * std::sqrt(tau), (r - q) * tau});
    }
  }

  double operator()(double S) const {
    double total = constant_ + linear_ * S;
    for (const auto& e : expired_) total += e.units * std::max(e.w * (S - e.K), 0.0);
    if (live_.empty()) return total;
    if (!(S > 0.0)) {
      for (const auto& l : live_)
        if (l.w < 0.0) total += l.units * l.Kdf;  // a put is worth K e^{-r tau} at S = 0
      return total;
    }
    const double lnS = std::log(S);
    for (const auto& l : live_) {
      const double d1 = (lnS - l.logK + l.mu) / l.sd + 0.5 * l.sd;
      total += l.units * l.w * (S * l.dq * math::norm_cdf(l.w * d1) - l.Kdf * math::norm_cdf(l.w * (d1 - l.sd)));
    }
    return total;
  }

 private:
  struct Live {
    double units, w, logK, Kdf, dq, sd, mu;
  };
  struct Expired {
    double units, w, K;
  };
  std::vector<Live> live_;
  std::vector<Expired> expired_;
  double linear_ = 0.0;    // stock units: slope in S
  double constant_ = 0.0;  // minus the inception cost
};

// Marsaglia & Tsang (2000) Gamma(a, 1) for a >= 1.
double gamma_variate(double a, Rng& rng) {
  const double d = a - 1.0 / 3.0, c = 1.0 / std::sqrt(9.0 * d);
  for (;;) {
    double x, v;
    do {
      x = rng.normal();
      v = 1.0 + c * x;
    } while (v <= 0.0);
    v = v * v * v;
    const double u = rng.uniform();
    if (u < 1.0 - 0.0331 * x * x * x * x) return d * v;
    if (std::log(u) < 0.5 * x * x + d * (1.0 - v + std::log(v))) return d * v;
  }
}

std::vector<double> linspace(double lo, double hi, int n) {
  std::vector<double> x(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) x[static_cast<std::size_t>(i)] = lo + (hi - lo) * i / (n - 1);
  x.back() = hi;
  return x;
}

}  // namespace

void validate_strategy(const StrategySpec& s) {
  require_positive(s.spot, "spot");
  require_vol(s.vol, "vol");
  require_carry(s.rate, s.dividend);
  require_positive(s.multiplier, "multiplier", 1e6);
  if (s.legs.empty()) fail("legs", "at least one leg is required");
  if (s.legs.size() > 16) fail("legs", "at most 16 legs are supported");
  double earliest = std::numeric_limits<double>::infinity();
  for (std::size_t i = 0; i < s.legs.size(); ++i) {
    const auto& l = s.legs[i];
    const std::string p = "legs[" + std::to_string(i) + "].";
    if (l.side != 1 && l.side != -1) fail(p + "side", "must be long or short");
    require_positive(l.quantity, p + "quantity", 1e6);
    if (l.vol) require_vol(*l.vol, p + "vol");
    if (l.instrument == LegInstrument::Stock) continue;
    require_positive(l.strike, p + "strike");
    require_days(l.days, p + "days");
    if (l.premium && !(*l.premium >= 0.0 && std::isfinite(*l.premium)))
      fail(p + "premium", "must be non-negative (got " + fmt(*l.premium) + ")");
    earliest = std::min(earliest, l.days);
  }
  if (!(s.eval_days >= 0.0) || s.eval_days > kMaxYears * kDaysPerYear)
    fail("eval_days", "must be between 0 and " + fmt(kMaxYears * kDaysPerYear) + " (got " + fmt(s.eval_days) + ")");
  if (std::isfinite(earliest) && s.eval_days > earliest + kExpired)
    fail("eval_days", fmt(s.eval_days) + " is after the earliest option expiry (" + fmt(earliest) +
                          " days); past an expiry the P&L depends on the price path");
  if (s.prob_model == PriceModel::StudentT && !(s.dof > 2.0 && s.dof <= 1000.0))
    fail("dof", "must be above 2 and at most 1000 (got " + fmt(s.dof) + ")");
  if (s.price_range) {
    const auto [lo, hi] = *s.price_range;
    if (!(lo >= 0.0 && hi > lo && std::isfinite(hi)))
      fail("price_range", "must be [low, high] with 0 <= low < high");
    if (hi > 100.0 * s.spot) fail("price_range", "the upper end may be at most 100 x spot");
  }
  if (s.grid_points < 2 || s.grid_points > 10'001) fail("grid_points", "must be between 2 and 10001");
  if (s.paths < 2 || s.paths > 4'000'000) fail("paths", "must be between 2 and 4,000,000");
}

StrategyResult analyze_strategy(const StrategySpec& s) {
  validate_strategy(s);
  const Position pos(s);
  StrategyResult out;
  const double S0 = s.spot;

  out.expiry_days = pos.has_options() ? pos.earliest_expiry() : (s.eval_days > 0.0 ? s.eval_days : 30.0);
  out.horizon_days = s.eval_days > 0.0 ? s.eval_days : out.expiry_days;
  const double E = out.expiry_days, H = out.horizon_days;

  // Legs: premiums, costs and Greeks today.
  double max_vol = s.vol, kmin = std::numeric_limits<double>::infinity(), kmax = 0.0;
  for (const auto& l : pos.legs()) {
    LegResult lr;
    lr.price = l.premium;
    lr.cost = l.units * l.premium;
    if (l.instrument == LegInstrument::Stock) {
      lr.greeks.delta = l.units;
    } else {
      const auto g = pricing::bs_greeks(l.type, S0, l.strike, l.days / kDaysPerYear, s.rate, s.dividend, l.vol);
      lr.greeks = {l.units * g.delta, l.units * g.gamma, l.units * 0.01 * g.vega, l.units * g.theta / kDaysPerYear};
      max_vol = std::max(max_vol, l.vol);
      kmin = std::min(kmin, l.strike);
      kmax = std::max(kmax, l.strike);
    }
    out.net_premium -= lr.cost;
    out.greeks.delta += lr.greeks.delta;
    out.greeks.gamma += lr.greeks.gamma;
    out.greeks.vega += lr.greeks.vega;
    out.greeks.theta += lr.greeks.theta;
    out.legs.push_back(lr);
  }

  // Display grid.
  double lo, hi;
  if (s.price_range) {
    std::tie(lo, hi) = *s.price_range;
  } else {
    const double band = std::clamp(4.0 * max_vol * std::sqrt(H / kDaysPerYear), 0.05, 3.0);
    lo = S0 * std::exp(-band);
    hi = S0 * std::exp(band);
    if (kmax > 0.0) {
      lo = std::min(lo, 0.9 * kmin);
      hi = std::max(hi, 1.1 * kmax);
    }
    hi = std::min(hi, 20.0 * S0);
    lo = std::max(lo, 0.0);
  }
  out.prices = linspace(lo, hi, s.grid_points);
  out.expiry_pnl.reserve(out.prices.size());
  out.horizon_pnl.reserve(out.prices.size());
  out.today_pnl.reserve(out.prices.size());
  const PnlCurve at_expiry(pos, E), at_horizon(pos, H), now(pos, 0.0);
  for (double S : out.prices) {
    out.expiry_pnl.push_back(at_expiry(S));
    out.horizon_pnl.push_back(H == E ? out.expiry_pnl.back() : at_horizon(S));
    out.today_pnl.push_back(now(S));
  }

  // Search grid on [0, 20 S]: display grid, strikes and a geometric grid.
  const double wide = 20.0 * S0;
  std::vector<double> xs{0.0, wide};
  for (double S : out.prices)
    if (S <= wide) xs.push_back(S);
  for (const auto& l : pos.legs())
    if (l.instrument != LegInstrument::Stock && l.strike <= wide) xs.push_back(l.strike);
  for (int i = 0; i < 600; ++i) xs.push_back(1e-3 * S0 * std::pow(2e4, i / 599.0));
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end(), [&](double a, double b) { return b - a <= 1e-12 * S0; }), xs.end());
  auto f = [&](double S) { return at_horizon(S); };
  std::vector<double> fx(xs.size());
  for (std::size_t i = 0; i < xs.size(); ++i) fx[i] = f(xs[i]);

  // Breakevens: sign changes between non-zero samples. Values below `zero`
  // are treated as exact zeros, so flat zero stretches are not reported as
  // a continuum of roots.
  double scale = 0.0;
  for (const auto& l : pos.legs()) scale += std::fabs(l.units) * std::max(S0, l.strike);
  const double zero = 1e-12 * std::max(scale, 1.0);
  const double rtol = 1e-10 * S0;
  std::ptrdiff_t prev = -1;  // last index with a non-zero value
  for (std::size_t i = 0; i < xs.size(); ++i) {
    if (std::fabs(fx[i]) <= zero) continue;
    if (prev >= 0 && (fx[static_cast<std::size_t>(prev)] > 0.0) != (fx[i] > 0.0)) {
      const auto a = static_cast<std::size_t>(prev);
      out.breakevens.push_back(a + 1 == i ? math::brent_root(f, xs[a], xs[i], rtol) : xs[a + 1]);
    }
    prev = static_cast<std::ptrdiff_t>(i);
  }
  // Beyond the window the P&L is asymptotically linear: follow it outwards.
  const double up = pos.upside_exposure();
  if (std::fabs(fx.back()) > zero && up != 0.0 && (fx.back() > 0.0) != (up > 0.0)) {
    double a = wide, b = 2.0 * wide;
    while ((f(b) > 0.0) == (fx.back() > 0.0) && b < 1e7 * S0) a = b, b *= 2.0;
    if ((f(b) > 0.0) != (fx.back() > 0.0)) out.breakevens.push_back(math::brent_root(f, a, b, rtol));
  }

  // Extremes on [0, 20 S], polished between grid neighbours.
  const auto imax = static_cast<std::size_t>(std::max_element(fx.begin(), fx.end()) - fx.begin());
  const auto imin = static_cast<std::size_t>(std::min_element(fx.begin(), fx.end()) - fx.begin());
  out.max_profit = fx[imax];
  out.max_loss = fx[imin];
  if (imax > 0 && imax + 1 < xs.size()) {
    const double x = math::golden_section_min([&](double S) { return -f(S); }, xs[imax - 1], xs[imax + 1], 1e-10);
    out.max_profit = std::max(out.max_profit, f(x));
  }
  if (imin > 0 && imin + 1 < xs.size()) {
    const double x = math::golden_section_min(f, xs[imin - 1], xs[imin + 1], 1e-10);
    out.max_loss = std::min(out.max_loss, f(x));
  }
  const double exposure_tol = 1e-12 * s.multiplier;
  out.profit_unbounded = up > exposure_tol;
  out.loss_unbounded = up < -exposure_tol;

  // Probability of profit: antithetic terminal prices at H.
  const double Ty = H / kDaysPerYear;
  const double mu = (s.rate - s.dividend - 0.5 * s.vol * s.vol) * Ty, sd = s.vol * std::sqrt(Ty);
  const bool student = s.prob_model == PriceModel::StudentT;
  const double t_scale = student ? std::sqrt((s.dof - 2.0) / s.dof) : 1.0;
  Rng rng(s.seed);
  const std::size_t pairs = s.paths / 2;
  double sum = 0.0, sum2 = 0.0, wins = 0.0, wins2 = 0.0;
  for (std::size_t i = 0; i < pairs; ++i) {
    double z = rng.normal();
    if (student) z = std::clamp(z / std::sqrt(2.0 * gamma_variate(0.5 * s.dof, rng) / s.dof) * t_scale, -10.0, 10.0);
    const double p1 = f(S0 * std::exp(mu + sd * z)), p2 = f(S0 * std::exp(mu - sd * z));
    const double m = 0.5 * (p1 + p2);
    const double hit = 0.5 * ((p1 > 0.0 ? 1.0 : 0.0) + (p2 > 0.0 ? 1.0 : 0.0));
    sum += m, sum2 += m * m;
    wins += hit, wins2 += hit * hit;
  }
  const double n = static_cast<double>(pairs);
  out.expected_pnl = sum / n;
  out.prob_profit = wins / n;
  out.expected_pnl_se = std::sqrt(std::max(sum2 / n - out.expected_pnl * out.expected_pnl, 0.0) / n);
  out.prob_profit_se = std::sqrt(std::max(wins2 / n - out.prob_profit * out.prob_profit, 0.0) / n);
  return out;
}

// ---------------------------------------------------------------------------
// Smile fitter
// ---------------------------------------------------------------------------

double svi_density(const vol::SviRaw& s, double forward, double K) noexcept {
  if (!(K > 0.0)) return 0.0;
  const double k = std::log(K / forward);
  const double w = s.w(k);
  if (!(w > 0.0)) return 0.0;
  const double sw = std::sqrt(w);
  const double dm = -k / sw - 0.5 * sw;
  return vol::svi_g(s, k) / (K * math::kSqrt2Pi * sw) * std::exp(-0.5 * dm * dm);
}

double svi_delta_k(const vol::SviRaw& s, double call_delta) noexcept {
  const double z = math::inv_norm_cdf(call_delta);
  auto f = [&](double k) {
    const double w = s.w(k);
    if (!(w > 0.0)) return kNaN;
    const double sw = std::sqrt(w);
    return -k / sw + 0.5 * sw - z;
  };
  const double w0 = s.w(0.0);
  if (!(w0 > 0.0)) return kNaN;
  const double sw0 = std::sqrt(w0);
  const double k0 = std::clamp(sw0 * (0.5 * sw0 - z), -10.0, 10.0);  // flat-smile solution
  double step = std::max(0.05, sw0);
  for (int it = 0; it < 12; ++it, step *= 2.0) {
    const double a = std::max(k0 - step, -10.0), b = std::min(k0 + step, 10.0);
    const double fa = f(a), fb = f(b);
    if (!std::isfinite(fa) || !std::isfinite(fb)) return kNaN;
    if ((fa > 0.0) != (fb > 0.0)) {
      try {
        return math::brent_root(f, a, b, 1e-12, 200);
      } catch (const std::exception&) {
        return kNaN;
      }
    }
  }
  return kNaN;
}

void validate_smile(const SmileSpec& s) {
  require_positive(s.spot, "spot");
  require_days(s.days, "days");
  require_carry(s.rate, s.dividend);
  if (s.quotes.size() < 5) fail("quotes", "at least 5 quotes are required (got " + std::to_string(s.quotes.size()) + ")");
  if (s.quotes.size() > 500) fail("quotes", "at most 500 quotes are supported");
  std::vector<double> strikes;
  for (std::size_t i = 0; i < s.quotes.size(); ++i) {
    const auto& q = s.quotes[i];
    const std::string p = "quotes[" + std::to_string(i) + "].";
    require_positive(q.strike, p + "strike");
    if (q.iv.has_value() == q.price.has_value()) fail(p + "iv", "give exactly one of iv and price");
    if (q.iv) require_vol(*q.iv, p + "iv");
    if (q.price) require_positive(*q.price, p + "price");
    strikes.push_back(q.strike);
  }
  std::sort(strikes.begin(), strikes.end());
  const auto distinct = std::unique(strikes.begin(), strikes.end()) - strikes.begin();
  if (distinct < 5) fail("quotes", "at least 5 distinct strikes are required (got " + std::to_string(distinct) + ")");
}

SmileResult fit_smile(const SmileSpec& s) {
  validate_smile(s);
  const double T = s.days / kDaysPerYear;
  SmileResult out;
  out.forward = s.spot * std::exp((s.rate - s.dividend) * T);
  const double F = out.forward;

  const std::size_t n = s.quotes.size();
  std::vector<double> k(n), w(n), wt(n), iv(n);
  double wsum = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const auto& q = s.quotes[i];
    if (q.iv) {
      iv[i] = *q.iv;
    } else {
      iv[i] = pricing::implied_vol(q.type, *q.price, s.spot, q.strike, T, s.rate, s.dividend);
      if (!(iv[i] > 0.0) || !std::isfinite(iv[i])) {
        const PremiumBounds b = european_premium_bounds(q.type, s.spot, q.strike, T, s.rate, s.dividend);
        fail("quotes[" + std::to_string(i) + "].price",
             fmt(*q.price) + " has no implied volatility: a European " + type_name(q.type) + " at strike " +
                 fmt(q.strike) + " must be priced above " + fmt(b.lower) + " and below " + fmt(b.upper));
      }
      if (iv[i] > kMaxVol)
        fail("quotes[" + std::to_string(i) + "].price", fmt(*q.price) + " implies a volatility above 500%");
    }
    k[i] = std::log(q.strike / F);
    w[i] = iv[i] * iv[i] * T;
    wt[i] = 1.0 / std::pow(2.0 * iv[i] * T, 2);
    wsum += wt[i];
  }
  for (auto& x : wt) x *= static_cast<double>(n) / wsum;

  const vol::SviFit fit = vol::calibrate_svi(k, w, wt);
  out.svi = fit.params;
  auto smile_vol = [&](double kk) { return std::sqrt(std::max(out.svi.w(kk), 0.0) / T); };

  double se = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const double fv = smile_vol(k[i]);
    out.points.push_back({s.quotes[i].strike, iv[i], fv});
    se += (fv - iv[i]) * (fv - iv[i]);
  }
  out.rmse_vol = std::sqrt(se / static_cast<double>(n));

  const double kq_lo = *std::min_element(k.begin(), k.end()), kq_hi = *std::max_element(k.begin(), k.end());
  const double pad = 0.2 * (kq_hi - kq_lo);
  const double K_lo = F * std::exp(kq_lo - pad), K_hi = F * std::exp(kq_hi + pad);
  for (double K : linspace(K_lo, K_hi, 101)) {
    out.curve.emplace_back(K, smile_vol(std::log(K / F)));
    out.density.emplace_back(K, svi_density(out.svi, F, K));
  }

  const double w0 = out.svi.w(0.0);
  const double band = 6.0 * std::sqrt(std::max(w0, 0.0));
  const vol::ButterflyReport bf =
      vol::check_butterfly(out.svi, std::min(kq_lo - pad, -band), std::max(kq_hi + pad, band), 2001);
  out.arbitrage_free = bf.arbitrage_free;
  out.min_g = bf.min_g;
  out.min_g_strike = F * std::exp(bf.argmin_k);

  out.atm_vol = w0 > 0.0 ? std::sqrt(w0 / T) : kNaN;
  const double k_call = svi_delta_k(out.svi, 0.25), k_put = svi_delta_k(out.svi, 0.75);
  out.skew_25d = std::isfinite(k_call) && std::isfinite(k_put) ? smile_vol(k_put) - smile_vol(k_call) : kNaN;
  return out;
}

}  // namespace qm::app
