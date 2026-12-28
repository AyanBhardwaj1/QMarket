#pragma once
// Monte Carlo and randomised quasi-Monte Carlo engines.
//
//  * GBM: exact log-normal simulation; antithetic variates.
//  * Arithmetic Asian: control variate on the discretely monitored geometric
//    Asian (Kemna & Vorst 1990 closed form), optimal beta estimated in-sample.
//  * RQMC: Sobol' (Joe-Kuo) + random digital shifts; Brownian-bridge path
//    construction; error bars from independent replications.
//  * Heston: Andersen (2008) Quadratic-Exponential variance scheme with the
//    martingale-corrected log-price drift (Andersen 2008, s.7.2).

#include <cstddef>
#include <cstdint>

#include "qm/pricing/black_scholes.hpp"
#include "qm/pricing/heston.hpp"

namespace qm::pricing {

struct MCResult {
  double price = 0.0;
  double std_error = 0.0;
  std::size_t samples = 0;  // independent samples (pairs if antithetic, replications if RQMC)
};

MCResult mc_european_gbm(OptionType type, double S, double K, double T, double r, double q, double sigma,
                         std::size_t paths, std::uint64_t seed = 1, bool antithetic = true);

/// Discretely monitored geometric-average Asian option (fixings at iT/n, i=1..n).
double asian_geometric_price(OptionType type, double S, double K, double T, double r, double q,
                             double sigma, int fixings);

struct AsianMCOptions {
  int fixings = 12;
  std::size_t paths = 100'000;
  std::uint64_t seed = 1;
  bool antithetic = true;
  bool control_variate = true;
};

MCResult mc_asian_arithmetic(OptionType type, double S, double K, double T, double r, double q,
                             double sigma, const AsianMCOptions& opt = {});

struct QmcOptions {
  std::size_t points = 1u << 14;  // Sobol' points per replication (power of 2 recommended)
  int replications = 16;          // independent digital shifts
  bool brownian_bridge = true;
  std::uint64_t seed = 7;
};

MCResult qmc_european_gbm(OptionType type, double S, double K, double T, double r, double q,
                          double sigma, const QmcOptions& opt = {});

MCResult qmc_asian_arithmetic(OptionType type, double S, double K, double T, double r, double q,
                              double sigma, int fixings, const QmcOptions& opt = {});

struct HestonMCOptions {
  int steps = 64;
  std::size_t paths = 100'000;
  std::uint64_t seed = 1;
  bool antithetic = true;
  bool martingale_correction = true;
  double psi_c = 1.5;  // QE switching threshold
};

MCResult mc_european_heston_qe(OptionType type, double S, double K, double T, double r, double q,
                               const HestonParams& p, const HestonMCOptions& opt = {});

/// E[S_T] under QE (for martingale diagnostics); std_error is that of the mean.
MCResult mc_heston_qe_forward(double S, double T, double r, double q, const HestonParams& p,
                              const HestonMCOptions& opt = {});

}  // namespace qm::pricing
