#pragma once
// Options lab for QMarket Desk: single-option valuation, implied volatility,
// multi-leg strategy analysis and smile fitting, written as plain functions
// over the pricing and vol libraries. src/app/options_routes.cpp only turns
// JSON into these structs and back; everything here can be tested without a
// router.
//
// Errors. Inputs that are well typed but meaningless (a negative strike, a
// price outside the no-arbitrage bounds, an unknown leg type) throw
// std::domain_error with a message naming the field; the routes turn it into
// 422 Unprocessable.
//
// Time. `days` are calendar days and T = days / 365.
//
// Greek units, as shown to users (per option; in a strategy, per position):
//   delta  dV/dS
//   gamma  d2V/dS2
//   vega   dV/dsigma per vol point:              0.01 * dV/dsigma
//   theta  value change per calendar day:        -(dV/dT) / 365
//   rho    dV/dr per 1% move in the rate:        0.01 * dV/dr
//   vanna  change in delta per vol point:        0.01 * d2V/dS dsigma
//   volga  change in vega (per point) per point: 1e-4 * d2V/dsigma2
//
// Methods.
// * European Black-Scholes: closed-form price and Greeks.
// * American: Leisen-Reimer tree with 1,001 steps under Black-Scholes
//   dynamics. The early-exercise premium is the American minus the European
//   price of the same lattice, so the tree's discretisation error cancels and
//   a call without dividends shows a premium of exactly zero. Greeks are
//   central differences of the tree; the bumps are wide enough (spot 0.1% to
//   1%, one vol point) to step over the exercise-boundary noise.
// * Heston European: COS method. Greeks are central differences; "vol" in
//   vega, vanna and volga is a parallel shift of sqrt(v0) and sqrt(theta),
//   that is, of the whole volatility term structure.
// * Probability of finishing in the money is risk-neutral: N(+-d2) under
//   Black-Scholes (also for American style, where it is the probability at
//   expiry), and the Gil-Pelaez integral for P2 = Q(S_T > K) under Heston,
//   with the truncation point chosen from the decay of |phi(u)|.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "qm/pricing/black_scholes.hpp"
#include "qm/pricing/heston.hpp"
#include "qm/vol/svi.hpp"

namespace qm::app {

inline constexpr double kDaysPerYear = 365.0;
inline constexpr int kAmericanTreeSteps = 1001;

enum class ExerciseStyle { European, American };
enum class PricingModel { BlackScholes, Heston };

// ---------------------------------------------------------------------------
// Single option
// ---------------------------------------------------------------------------

struct OptionContract {
  pricing::OptionType type = pricing::OptionType::Call;
  ExerciseStyle style = ExerciseStyle::European;
  PricingModel model = PricingModel::BlackScholes;
  double spot = 100.0;
  double strike = 100.0;
  double days = 30.0;
  double rate = 0.0;
  double dividend = 0.0;
  double vol = 0.2;                // Black-Scholes volatility (unused by Heston)
  pricing::HestonParams heston{};  // used when model == Heston

  double years() const noexcept { return days / kDaysPerYear; }
};

/// Greeks in display units (see the table at the top of this file).
struct DisplayGreeks {
  double delta = 0.0, gamma = 0.0, vega = 0.0, theta = 0.0, rho = 0.0, vanna = 0.0, volga = 0.0;
};

/// Converts library Greeks (per unit vol, per year, per unit rate) to display units.
DisplayGreeks to_display(const pricing::Greeks& g) noexcept;

struct OptionValuation {
  double price = 0.0;
  double intrinsic = 0.0;   // max(+-(S - K), 0) at today's spot
  double time_value = 0.0;  // price - intrinsic (negative for deep ITM European puts)
  std::optional<double> early_exercise_premium;  // American style only
  DisplayGreeks greeks;
  double prob_itm = 0.0;     // risk-neutral probability of finishing in the money
  double breakeven = 0.0;    // strike + price (call) or strike - price (put)
  double implied_vol = 0.0;  // BS vol of the price (the input vol under Black-Scholes)
};

/// Throws std::domain_error naming the first invalid field.
void validate_contract(const OptionContract& c);

OptionValuation value_option(const OptionContract& c);

/// Model price only (no Greeks): BS closed form, LR tree or Heston COS.
/// Validates like value_option.
double option_price(const OptionContract& c);

/// Q(S_T > K) under Heston by Gil-Pelaez inversion,
///   P2 = 1/2 + (1/pi) int_0^inf Re[ e^{i u ln(S/K)} phi(u) / (i u) ] du,
/// phi the characteristic function of ln(S_T/S_0). The integral is truncated
/// where |phi(u)|/u < 1e-14 and evaluated by composite Gauss-Legendre on
/// panels no wider than 0.5 or 1/(|ln(S/K)| + 1), so the oscillation of the
/// integrand is always resolved. The result is clamped to [0, 1].
double heston_prob_above(double S, double K, double T, double r, double q, const pricing::HestonParams& p);

// ---------------------------------------------------------------------------
// Implied volatility
// ---------------------------------------------------------------------------

struct PremiumBounds {
  double lower = 0.0;  // smallest arbitrage-free premium
  double upper = 0.0;  // supremum (not attained)
};

/// European bounds: max(+-(S e^{-qT} - K e^{-rT}), 0) <= V < S e^{-qT} (call) or K e^{-rT} (put).
PremiumBounds european_premium_bounds(pricing::OptionType type, double S, double K, double T, double r, double q);
/// American bounds: max(+-(S - K), lower European bound) <= V < S (call) or K (put).
PremiumBounds american_premium_bounds(pricing::OptionType type, double S, double K, double T, double r, double q);

struct ImpliedVolRequest {
  pricing::OptionType type = pricing::OptionType::Call;
  ExerciseStyle style = ExerciseStyle::European;
  double price = 0.0;
  double spot = 100.0, strike = 100.0, days = 30.0, rate = 0.0, dividend = 0.0;
};

/// Black-Scholes implied volatility of a premium. European style uses the
/// library inversion; American style solves the 1,001-step Leisen-Reimer
/// price for sigma with Brent's method, so it round-trips value_option.
/// Throws std::domain_error when the price is outside the no-arbitrage
/// bounds, with the bounds in the message.
double implied_vol_from_price(const ImpliedVolRequest& req);

// ---------------------------------------------------------------------------
// Strategy builder
// ---------------------------------------------------------------------------
//
// Conventions.
// * Quantities. An option leg's quantity is a number of contracts, each on
//   `multiplier` units of the underlying. A stock leg's quantity is in lots
//   of `multiplier` shares, so one stock lot covers one contract: a covered
//   call is {stock, long, 1} + {call, short, 1}.
// * Premiums are per unit of the underlying; currency figures include the
//   multiplier. A leg's `cost` is side * quantity * multiplier * price
//   (positive when paid) and net_premium = -sum(cost), negative when the
//   position costs money. Stock legs are bought or sold at spot.
// * Curves. P&L at time t (days from now) values every option leg with
//   remaining life zero at intrinsic and every other option leg with
//   Black-Scholes at its own vol and remaining life, minus its premium; stock
//   legs contribute S - spot per share. Dividends on stock and the carry of
//   premiums are ignored.
//     expiry_pnl   P&L at the earliest option expiry E
//     horizon_pnl  P&L at the horizon H = eval_days, or E when eval_days is 0
//                  (then horizon_pnl == expiry_pnl). eval_days may not exceed
//                  E: past an expiry the P&L depends on the price path.
//     today_pnl    P&L now (t = 0): the "T+0" line, non-zero at spot when
//                  premiums differ from model values
//   A position with no option legs uses E = eval_days, or 30 days when that
//   is 0.
// * The display grid has grid_points (241) prices, evenly spaced over
//   price_range or, by default, spot x exp(+-4 sigma sqrt(H)), sigma the
//   largest vol of the position, with the band at least +-5% and widened to
//   0.9 x the lowest and 1.1 x the highest strike, capped at 20 x spot.
// * Breakevens are the roots of horizon_pnl on [0, inf): sign changes on a
//   search grid (the display grid, every strike, and 600 geometric points on
//   [0.001, 20] x spot) refined by Brent; beyond 20 x spot the asymptotic
//   line is followed outwards until it crosses zero.
// * max_profit and max_loss are the extremes of horizon_pnl over
//   [0, 20 x spot] (refined by golden-section search between grid points).
//   profit_unbounded / loss_unbounded are set when the net count of long
//   calls plus long stock lots is positive / negative: the P&L then grows
//   without bound as S -> inf, and the reported value is the extreme on the
//   window only.
// * prob_profit and expected_pnl use `paths` terminal prices at H (default
//   200,000 with antithetic pairs and a fixed seed) drawn risk-neutrally at
//   the strategy vol: lognormal, or Student-t log returns scaled to unit
//   variance with the same mean log return (r - q - sigma^2/2) H. Student-t
//   shocks are winsorised at +-10 standard deviations, since a t log return
//   has no exponential moments and one draw could otherwise dominate the
//   mean. expected_pnl is undiscounted, in currency at H; for fairly priced
//   premiums it is about the interest carry, so it measures pricing edge.

enum class LegInstrument { Call, Put, Stock };
enum class PriceModel { Lognormal, StudentT };

struct StrategyLeg {
  LegInstrument instrument = LegInstrument::Call;
  int side = 1;                   // +1 long, -1 short
  double quantity = 1.0;          // contracts, or stock lots of `multiplier` shares
  double strike = 0.0;            // options only
  double days = 0.0;              // options only
  std::optional<double> premium;  // per unit; Black-Scholes value when absent
  std::optional<double> vol;      // per-leg vol; the strategy vol when absent
};

struct StrategySpec {
  double spot = 100.0;
  double rate = 0.0;
  double dividend = 0.0;
  double vol = 0.2;
  double multiplier = 100.0;
  std::vector<StrategyLeg> legs;
  double eval_days = 0.0;
  PriceModel prob_model = PriceModel::Lognormal;
  double dof = 4.0;
  std::optional<std::pair<double, double>> price_range;
  int grid_points = 241;
  std::size_t paths = 200'000;
  std::uint64_t seed = 0x51a7e9u;
};

/// Position Greeks in currency-aware units: delta and gamma in shares
/// (option delta x quantity x multiplier), vega per vol point and theta per
/// calendar day in currency.
struct PositionGreeks {
  double delta = 0.0, gamma = 0.0, vega = 0.0, theta = 0.0;
};

struct LegResult {
  double price = 0.0;  // per-unit premium used (spot for stock)
  double cost = 0.0;   // side * quantity * multiplier * price
  PositionGreeks greeks;
};

struct StrategyResult {
  double net_premium = 0.0;
  std::vector<LegResult> legs;
  std::vector<double> prices, expiry_pnl, horizon_pnl, today_pnl;
  double expiry_days = 0.0;
  double horizon_days = 0.0;
  std::vector<double> breakevens;
  double max_profit = 0.0;
  double max_loss = 0.0;
  bool profit_unbounded = false;
  bool loss_unbounded = false;
  PositionGreeks greeks;
  double prob_profit = 0.0;
  double expected_pnl = 0.0;
  double prob_profit_se = 0.0;   // Monte Carlo standard errors
  double expected_pnl_se = 0.0;
};

void validate_strategy(const StrategySpec& s);
StrategyResult analyze_strategy(const StrategySpec& s);

// ---------------------------------------------------------------------------
// Smile fitter
// ---------------------------------------------------------------------------
//
// * Quotes are implied vols, or premiums converted with the library inversion.
// * F = S e^{(r-q)T}, k = ln(K/F), w = iv^2 T; raw SVI is fitted with
//   calibrate_svi using weights 1/(2 iv T)^2, which makes the total-variance
//   least squares a first-order fit in vol, the units of rmse_vol.
// * curve: 101 strikes evenly spaced over the quoted range widened on each
//   side by 20% of its width in log-strike.
// * density: the risk-neutral density of S_T in closed form,
//     p(K) = g(k) / (K sqrt(2 pi w(k))) exp(-d_-(k)^2 / 2),
//     d_-(k) = -k / sqrt(w) - sqrt(w) / 2,
//   with Durrleman's g (Gatheral & Jacquier 2014); it is the
//   Breeden-Litzenberger second strike derivative of the SVI call prices,
//   taken analytically. It is reported as is, so it goes negative exactly
//   where g < 0.
// * butterfly: check_butterfly over the curve range, widened to at least six
//   ATM total standard deviations on each side of the forward.
// * skew_25d: implied vol at the 25-delta put strike minus that at the
//   25-delta call strike, deltas being Black forward deltas N(d1) solved
//   under the fitted smile. Positive for the usual equity skew.

struct SmileQuote {
  double strike = 0.0;
  std::optional<double> iv;
  std::optional<double> price;
  pricing::OptionType type = pricing::OptionType::Call;  // for price quotes
};

struct SmileSpec {
  double spot = 100.0;
  double days = 30.0;
  double rate = 0.0;
  double dividend = 0.0;
  std::vector<SmileQuote> quotes;
};

struct SmilePoint {
  double strike = 0.0, iv = 0.0, fitted_iv = 0.0;
};

struct SmileResult {
  double forward = 0.0;
  vol::SviRaw svi;
  double rmse_vol = 0.0;
  std::vector<SmilePoint> points;
  std::vector<std::pair<double, double>> curve;    // (strike, iv)
  std::vector<std::pair<double, double>> density;  // (strike, pdf)
  bool arbitrage_free = true;
  double min_g = 0.0;
  double min_g_strike = 0.0;
  double atm_vol = 0.0;
  double skew_25d = 0.0;
};

void validate_smile(const SmileSpec& s);
SmileResult fit_smile(const SmileSpec& s);

/// Risk-neutral density of S_T at strike K implied by an SVI slice (closed form above).
double svi_density(const vol::SviRaw& s, double forward, double K) noexcept;
/// Log-moneyness k with Black forward delta N(d1(k)) = call_delta under the
/// slice; NaN when no root exists in |k| <= 10.
double svi_delta_k(const vol::SviRaw& s, double call_delta) noexcept;

}  // namespace qm::app
