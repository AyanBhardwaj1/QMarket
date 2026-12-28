#pragma once
// Black-Scholes-Merton (continuous dividend yield) and Bachelier (normal) models:
// prices, first/second-order Greeks and a robust implied-volatility inversion.

namespace qm::pricing {

enum class OptionType { Call, Put };

constexpr double payoff_sign(OptionType t) noexcept { return t == OptionType::Call ? 1.0 : -1.0; }

struct Greeks {
  double price = 0;
  double delta = 0;  // dV/dS
  double gamma = 0;  // d2V/dS2
  double vega = 0;   // dV/dsigma
  double theta = 0;  // dV/dt (calendar time; = -dV/dT)
  double rho = 0;    // dV/dr
  double vanna = 0;  // d2V/dS dsigma
  double volga = 0;  // d2V/dsigma2 (a.k.a. vomma)
};

/// Black-Scholes-Merton price. S spot, K strike, T years, r rate, q dividend yield.
double bs_price(OptionType type, double S, double K, double T, double r, double q, double sigma);

/// Black (1976) price on the forward F with discount factor df.
double black_price(OptionType type, double F, double K, double T, double sigma, double df = 1.0);

/// Closed-form Greeks for BSM.
Greeks bs_greeks(OptionType type, double S, double K, double T, double r, double q, double sigma);

/// Bachelier (arithmetic Brownian motion) price on the forward with normal vol sigma_n.
double bachelier_price(OptionType type, double F, double K, double T, double sigma_n, double df = 1.0);

/// Bachelier vega dV/dsigma_n.
double bachelier_vega(double F, double K, double T, double sigma_n, double df = 1.0);

struct ImpliedVolOptions {
  double tol = 1e-13;      // tolerance on sigma
  int max_iter = 100;
  double sigma_max = 20.0;  // upper bracket (2000% vol)
};

/// Black-Scholes implied volatility.
///
/// Strategy: map to the out-of-the-money option via put-call parity (the more
/// informative price), then run a safeguarded Newton iteration on
/// f(s) = log C_otm(s) - log C_target, which is concave in s, so after at most
/// one overshoot the iterates converge monotonically and quadratically.
/// A bracket [lo, hi] is maintained throughout and Brent's method is the
/// fallback. Returns NaN when the price violates the no-arbitrage bounds
/// intrinsic <= V < S e^{-qT} (call) / K e^{-rT} (put); returns 0 at intrinsic.
double implied_vol(OptionType type, double price, double S, double K, double T, double r, double q,
                   const ImpliedVolOptions& opt = {});

/// Bachelier implied normal volatility (monotone Newton + bisection safeguard).
double bachelier_implied_vol(OptionType type, double price, double F, double K, double T,
                             double df = 1.0);

}  // namespace qm::pricing
