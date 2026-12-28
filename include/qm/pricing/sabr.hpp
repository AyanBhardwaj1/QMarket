#pragma once
// SABR stochastic-alpha-beta-rho model (Hagan, Kumar, Lesniewski & Woodward 2002)
//
//   dF = alpha F^beta dW1,   d alpha = nu alpha dW2,   d<W1,W2> = rho dt
//
// Asymptotic Black implied volatility: Hagan et al. (2002) eq. (2.17a) and the
// Obloj (2008) refinement of the leading-order term, which is exact in the
// beta -> 1, nu -> 0 limits and better behaved for low strikes.

#include <vector>

namespace qm::pricing {

struct SabrParams {
  double alpha = 0.2;
  double beta = 0.5;
  double rho = -0.3;
  double nu = 0.4;
};

enum class SabrFormula { Hagan2002, Obloj2008 };

/// Black (lognormal) implied vol for strike K, forward F, expiry T.
double sabr_implied_vol(double F, double K, double T, const SabrParams& p,
                        SabrFormula formula = SabrFormula::Obloj2008);

struct SabrQuote {
  double K;
  double vol;
  double weight = 1.0;
};

struct SabrCalibration {
  SabrParams params;
  double rmse_vol = 0.0;
  int iterations = 0;
  bool converged = false;
};

/// Calibrate (alpha, rho, nu) with beta fixed, by bounded Levenberg-Marquardt.
/// Alpha is initialised from the ATM vol by inverting the leading-order term.
SabrCalibration calibrate_sabr(double F, double T, double beta, const std::vector<SabrQuote>& quotes,
                               SabrFormula formula = SabrFormula::Obloj2008);

}  // namespace qm::pricing
