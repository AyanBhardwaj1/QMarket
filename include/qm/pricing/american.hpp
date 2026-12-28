#pragma once
// American option pricing.
//
//  * Binomial lattices: Cox-Ross-Rubinstein (1979) and Leisen-Reimer (1996,
//    Peizer-Pratt method 2 inversion), the latter with smooth O(1/n^2)-like
//    convergence; both support early exercise and European mode.
//  * Longstaff & Schwartz (2001) least-squares Monte Carlo: backward
//    induction regressing discounted continuation values on a polynomial or
//    weighted-Laguerre basis of moneyness, in-the-money paths only.

#include <cstddef>
#include <cstdint>

#include "qm/pricing/black_scholes.hpp"
#include "qm/pricing/monte_carlo.hpp"

namespace qm::pricing {

enum class Lattice { CRR, LeisenReimer };

double binomial_price(OptionType type, double S, double K, double T, double r, double q, double sigma,
                      int steps, bool american = true, Lattice lattice = Lattice::LeisenReimer);

enum class LsmBasis { Monomial, Laguerre };

struct LsmOptions {
  int exercise_dates = 50;
  std::size_t paths = 100'000;
  int basis_degree = 3;
  LsmBasis basis = LsmBasis::Laguerre;
  std::uint64_t seed = 11;
  bool antithetic = true;
};

/// American option on GBM by Longstaff-Schwartz. Bermudan with
/// `exercise_dates` equally spaced exercise opportunities.
MCResult lsm_american_gbm(OptionType type, double S, double K, double T, double r, double q,
                          double sigma, const LsmOptions& opt = {});

}  // namespace qm::pricing
