#pragma once
// Heston (1993) stochastic volatility model
//
//   dS = (r - q) S dt + sqrt(v) S dW1
//   dv = kappa (theta - v) dt + sigma sqrt(v) dW2,     d<W1,W2> = rho dt
//
// * Characteristic function in the "little Heston trap" form of Albrecher,
//   Mayer, Schoutens & Tistaert (2007): continuous in u for all maturities.
// * COS method (Fang & Oosterlee 2008): Fourier-cosine expansion of the density,
//   exponential convergence in the number of terms; truncation range from
//   cumulants computed by finite differences of the cumulant generating function.
// * Reference pricer: Gil-Pelaez inversion (P1/P2 form) by composite
//   Gauss-Legendre quadrature -- independent of COS, used for validation.
// * Calibration to an implied-vol surface by bounded Levenberg-Marquardt.

#include <complex>
#include <vector>

#include "qm/pricing/black_scholes.hpp"

namespace qm::pricing {

struct HestonParams {
  double v0 = 0.04;     // initial variance
  double kappa = 1.5;   // mean-reversion speed
  double theta = 0.04;  // long-run variance
  double sigma = 0.5;   // vol of variance
  double rho = -0.7;    // spot/vol correlation

  bool feller_satisfied() const noexcept { return 2.0 * kappa * theta >= sigma * sigma; }
};

/// E[exp(i u ln(S_T / S_0))] under Q, including the (r-q) drift.
std::complex<double> heston_cf(std::complex<double> u, double T, double r, double q,
                               const HestonParams& p);

/// Cumulants c1, c2, c4 of ln(S_T/S_0), from central finite differences of the
/// cumulant-generating function log(phi). Works for any model with a CF.
struct Cumulants {
  double c1, c2, c4;
};
Cumulants heston_cumulants(double T, double r, double q, const HestonParams& p);

struct CosOptions {
  int N = 512;       // number of cosine terms
  double L = 12.0;   // truncation width in standard deviations
};

/// Heston European price by the COS method. Puts are priced directly (bounded
/// payoff, robust truncation); calls follow by put-call parity.
double heston_price_cos(OptionType type, double S, double K, double T, double r, double q,
                        const HestonParams& p, const CosOptions& opt = {});

/// Vectorised COS: many strikes, one maturity (CF evaluated once per term).
std::vector<double> heston_price_cos(OptionType type, double S, const std::vector<double>& K, double T,
                                     double r, double q, const HestonParams& p,
                                     const CosOptions& opt = {});

/// Reference price via Gil-Pelaez inversion: C = S e^{-qT} P1 - K e^{-rT} P2.
double heston_price_reference(OptionType type, double S, double K, double T, double r, double q,
                              const HestonParams& p, double u_max = 400.0, int panels = 800);

struct VolQuote {
  double K;
  double T;
  double vol;  // Black-Scholes implied vol
};

struct HestonCalibration {
  HestonParams params;
  double rmse_vol = 0.0;  // root-mean-square implied-vol error
  int iterations = 0;
  bool converged = false;
};

/// Calibrate to implied vols. Residuals are vega-normalised price errors
/// (first-order implied-vol errors), avoiding an inversion per evaluation.
HestonCalibration calibrate_heston(double S, double r, double q, const std::vector<VolQuote>& quotes,
                                   const HestonParams& initial, const CosOptions& opt = {256, 12.0});

}  // namespace qm::pricing
