#include "qm/app/demo_data.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "qm/app/dates.hpp"
#include "qm/core/rng.hpp"

namespace qm::app {

namespace {

constexpr double kDaysPerYear = 252.0;
constexpr double kDof = 5.0;  // Student-t tail index of the daily shocks

enum Sector : int { kTech, kHealth, kNone = -1 };
constexpr int kSectorFactors = 2;  // only sectors with more than one member need a common factor

struct Spec {
  const char* symbol;
  const char* name;
  const char* asset_class;
  const char* sector;
  double drift;   // expected annual simple return
  double vol;     // unconditional annual volatility of the GARCH process
  double start;   // first price
  double b_mkt;   // loading on the market shock
  double b_rate;  // loading on the rates (bond-price) shock
  double b_sec;   // loading on the sector shock
  int sector_factor;
  double g_alpha, g_beta;  // GARCH(1,1) reaction and persistence
  double crash;            // total log return over the crash leg
  double rate_shock;       // total log return over the rate-shock leg
  double crisis_var;       // crisis variance multiplier slope (variance x (1 + k c))
};

// Index 3 (HLTH-2) is derived from HLTH-1; its row only supplies metadata.
// clang-format off
constexpr std::array<Spec, 12> kSpecs{{
    // symbol, name, class, sector, drift, vol, start, b_mkt, b_rate, b_sec, sector, alpha, beta, crash, rate shock, crisis var
    {"TECH-1", "Technology 1", "equity", "Technology", 0.11, 0.235, 120.0, 0.72, 0.10, 0.45, kTech, 0.08, 0.90, -0.36, -0.16, 2.0},
    {"TECH-2", "Technology 2", "equity", "Technology", 0.10, 0.265, 85.0, 0.70, 0.10, 0.45, kTech, 0.08, 0.90, -0.42, -0.20, 2.0},
    {"HLTH-1", "Healthcare 1", "equity", "Healthcare", 0.08, 0.175, 95.0, 0.60, 0.05, 0.40, kHealth, 0.07, 0.91, -0.20, -0.06, 1.6},
    {"HLTH-2", "Healthcare 2", "equity", "Healthcare", 0.08, 0.175, 57.0, 0.0, 0.0, 0.0, kNone, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"ENRG-1", "Energy 1", "equity", "Energy", 0.06, 0.265, 70.0, 0.52, -0.15, 0.0, kNone, 0.08, 0.90, -0.48, 0.06, 2.0},
    {"FINS-1", "Financials 1", "equity", "Financials", 0.08, 0.225, 60.0, 0.75, -0.25, 0.0, kNone, 0.08, 0.90, -0.40, 0.03, 2.2},
    {"CONS-1", "Consumer staples 1", "equity", "Consumer staples", 0.07, 0.165, 110.0, 0.60, 0.10, 0.0, kNone, 0.07, 0.91, -0.16, -0.05, 1.5},
    {"UTIL-1", "Utilities 1", "equity", "Utilities", 0.055, 0.165, 55.0, 0.45, 0.35, 0.0, kNone, 0.06, 0.92, -0.18, -0.10, 1.5},
    {"BOND-AGG", "Aggregate bonds", "bond", "Fixed income", 0.03, 0.048, 100.0, 0.0, 0.92, 0.0, kNone, 0.05, 0.93, 0.02, -0.07, 0.6},
    {"BOND-LONG", "Long bonds", "bond", "Fixed income", 0.04, 0.10, 120.0, 0.0, 0.97, 0.0, kNone, 0.05, 0.93, 0.07, -0.20, 0.8},
    {"GOLD-SPOT", "Gold", "commodity", "Precious metals", 0.05, 0.145, 1100.0, 0.05, 0.30, 0.0, kNone, 0.06, 0.92, 0.03, -0.06, 1.0},
    {"REIT-1", "Real estate 1", "real_estate", "Real estate", 0.07, 0.205, 80.0, 0.60, 0.35, 0.0, kNone, 0.07, 0.91, -0.33, -0.14, 2.0},
}};
// clang-format on
constexpr std::size_t kPairBase = 2, kPairDerived = 3;
constexpr double kPairRatio = 0.6;     // HLTH-2 / HLTH-1 price ratio at equilibrium
constexpr double kPairPhi = 0.92;      // daily AR(1) coefficient of the log basis (half-life 8.3 days)
constexpr double kPairBasisSd = 0.03;  // stationary standard deviation of the log basis

// Episode timing (day indices).
constexpr std::size_t kCrashStart = 1050, kCrashDays = 22, kReboundDays = 60;
constexpr std::size_t kRateStart = 1650, kRateDays = 60;
constexpr double kRebound = 0.45;  // share of the crash loss recovered during the rebound

/// Crisis intensity in [0, 1]: a five-day ramp, a plateau, then exponential decay.
double intensity(std::size_t t, std::size_t start, std::size_t plateau, double decay_days) {
  if (t + 5 < start) return 0.0;
  if (t < start) return static_cast<double>(t + 5 - start) / 5.0;
  if (t < start + plateau) return 1.0;
  return std::exp(-static_cast<double>(t - start - plateau) / decay_days);
}

double round_cents(double p) { return std::max(0.01, std::round(p * 100.0) / 100.0); }

}  // namespace

Dataset make_demo_dataset() {
  Dataset d;
  d.id = kDemoDatasetId;
  d.name = "Demo universe (synthetic)";
  d.source = "demo";
  d.synthetic = true;
  d.created_at = "2016-01-04T00:00:00Z";
  for (const Spec& s : kSpecs) d.assets.push_back({s.symbol, s.name, s.asset_class, s.sector});

  // Business days (Monday to Friday) from the first date on.
  std::int64_t day = *dates::parse_iso(kDemoStartDate);
  d.dates.reserve(kDemoDays);
  while (d.dates.size() < kDemoDays) {
    if (dates::is_business_day(day)) d.dates.push_back(dates::to_iso(day));
    ++day;
  }

  const std::size_t n = kSpecs.size(), T = kDemoDays;
  Rng rng(0x51a7'2016'0104'0001ULL);
  std::array<double, 12> h{}, mu{}, omega{}, hbar{};
  std::vector<std::vector<double>> logp(n, std::vector<double>(T));
  for (std::size_t i = 0; i < n; ++i) {
    const Spec& s = kSpecs[i];
    hbar[i] = s.vol * s.vol / kDaysPerYear;
    omega[i] = hbar[i] * (1.0 - s.g_alpha - s.g_beta);
    h[i] = hbar[i];
    mu[i] = std::log1p(s.drift) / kDaysPerYear;
    logp[i][0] = std::log(s.start);
  }
  std::vector<double> basis(T, 0.0);
  const double basis_innov = kPairBasisSd * std::sqrt(1.0 - kPairPhi * kPairPhi);

  for (std::size_t t = 1; t < T; ++t) {
    const double crisis = intensity(t, kCrashStart, kCrashDays + 25, 25.0);
    const double rates = intensity(t, kRateStart, kRateDays, 30.0);
    // Correlation of the rates shock with the market shock: mildly negative
    // normally, strongly negative in the crash, positive in the rate shock.
    const double rho = std::clamp(-0.10 - 0.45 * crisis + 0.60 * rates, -0.9, 0.9);
    const double mkt_boost = 1.0 + 0.6 * crisis;

    // Gaussian factor shocks, then one chi-square mixing variable for the day.
    const double z_m = rng.normal();
    const double z_r = rho * z_m + std::sqrt(1.0 - rho * rho) * rng.normal();
    std::array<double, kSectorFactors> z_s{};
    for (double& z : z_s) z = rng.normal();
    double chi2 = 0.0;
    for (int k = 0; k < static_cast<int>(kDof); ++k) {
      const double u = rng.normal();
      chi2 += u * u;
    }
    const double mix = std::sqrt((kDof - 2.0) / chi2);

    // Episode drifts as a daily log-return per unit of the asset's episode impact.
    double crash_leg = 0.0, rate_leg = 0.0;
    if (t >= kCrashStart && t < kCrashStart + kCrashDays)
      crash_leg = 1.0 / static_cast<double>(kCrashDays);
    else if (t >= kCrashStart + kCrashDays && t < kCrashStart + kCrashDays + kReboundDays)
      crash_leg = -kRebound / static_cast<double>(kReboundDays);
    if (t >= kRateStart && t < kRateStart + kRateDays) rate_leg = 1.0 / static_cast<double>(kRateDays);

    for (std::size_t i = 0; i < n; ++i) {
      if (i == kPairDerived) continue;
      const Spec& s = kSpecs[i];
      const double a_m = s.b_mkt * mkt_boost;
      const double a_e2 = std::max(0.0, 1.0 - s.b_mkt * s.b_mkt - s.b_rate * s.b_rate - s.b_sec * s.b_sec);
      double x = a_m * z_m + s.b_rate * z_r + std::sqrt(a_e2) * rng.normal();
      if (s.sector_factor >= 0) x += s.b_sec * z_s[static_cast<std::size_t>(s.sector_factor)];
      const double var_x = a_m * a_m + s.b_rate * s.b_rate + 2.0 * a_m * s.b_rate * rho + s.b_sec * s.b_sec + a_e2;
      x *= mix / std::sqrt(var_x);
      // Bonds get the rate-shock variance boost; risk assets the crash boost.
      const bool is_bond = s.asset_class[0] == 'b';
      const double m = 1.0 + s.crisis_var * (is_bond ? 0.3 * crisis + 2.5 * rates : crisis + 0.3 * rates);
      // The GARCH recursion is driven by its own innovation sqrt(h) x; the
      // crisis multiplier scales only the realised return. Feeding the
      // scaled shock back would make alpha * m + beta exceed one during an
      // episode and the variance would explode.
      const double innov = std::sqrt(h[i]) * x;
      logp[i][t] =
          logp[i][t - 1] + mu[i] - 0.5 * hbar[i] + s.crash * crash_leg + s.rate_shock * rate_leg + std::sqrt(m) * innov;
      h[i] = omega[i] + s.g_alpha * innov * innov + s.g_beta * h[i];
    }
    basis[t] = kPairPhi * basis[t - 1] + basis_innov * rng.normal();
  }

  // Moment matching: over ten years the sampling error of a mean return is
  // about vol / sqrt(10) (8% a year for a 25%-vol stock), which would swamp
  // the risk premia the demo is meant to show. A linear drift correction makes
  // each path's total log return equal its expectation, (T - 1)(mu - h_bar/2),
  // without touching volatility clustering, correlations or the episodes.
  for (std::size_t i = 0; i < n; ++i) {
    if (i == kPairDerived) continue;
    const double expected = static_cast<double>(T - 1) * (mu[i] - 0.5 * hbar[i]);
    const double per_day = (expected - (logp[i][T - 1] - logp[i][0])) / static_cast<double>(T - 1);
    for (std::size_t t = 1; t < T; ++t) logp[i][t] += per_day * static_cast<double>(t);
  }
  for (std::size_t t = 0; t < T; ++t) logp[kPairDerived][t] = logp[kPairBase][t] + std::log(kPairRatio) + basis[t];

  d.prices.assign(n, std::vector<double>(T));
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t t = 0; t < T; ++t) d.prices[i][t] = round_cents(std::exp(logp[i][t]));
  return d;
}

Portfolio make_demo_portfolio(const Dataset& demo) {
  struct Target {
    const char* symbol;
    double weight;
  };
  static constexpr Target kTargets[] = {
      {"TECH-1", 0.10},   {"TECH-2", 0.07},    {"HLTH-1", 0.08},    {"HLTH-2", 0.04},
      {"ENRG-1", 0.06},   {"FINS-1", 0.09},    {"CONS-1", 0.08},    {"UTIL-1", 0.08},
      {"BOND-AGG", 0.20}, {"BOND-LONG", 0.10}, {"GOLD-SPOT", 0.05}, {"REIT-1", 0.05},
  };
  constexpr double kInvested = 100000.0;
  Portfolio p;
  p.name = kDemoPortfolioName;
  p.dataset = demo.id;
  p.cash = 2000.0;
  for (const Target& tg : kTargets) {
    const auto i = demo.find(tg.symbol);
    if (!i) continue;
    const double shares = std::round(tg.weight * kInvested / demo.last_price(*i));
    if (shares > 0) p.holdings.push_back({tg.symbol, shares});
  }
  return p;
}

}  // namespace qm::app
