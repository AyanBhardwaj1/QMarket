#pragma once
// Synthetic market generators with known ground truth, used to validate
// statistical-arbitrage estimators and strategies.

#include <cstddef>

#include "qm/core/rng.hpp"
#include "qm/math/linalg.hpp"

namespace qm::statarb {

using math::Matrix;
using math::Vector;

struct PairSpec {
  double x0 = 50.0;           // initial price of the hedge leg
  double x_vol = 0.012;       // daily log-vol of the hedge leg (GBM)
  double alpha = 5.0;         // intercept of the cointegrating relation
  double beta = 1.5;          // initial hedge ratio
  double beta_vol = 0.0;      // daily random-walk vol of the hedge ratio
  double spread_kappa = 0.08; // daily mean-reversion speed of the spread (AR(1): 1 - kappa)
  double spread_vol = 0.35;   // daily spread innovation sd (price units)
};

struct PairSeries {
  Vector x, y;          // prices
  Vector beta;          // true hedge ratio path
  Vector spread;        // true stationary spread y - alpha - beta x
};

/// y_t = alpha + beta_t x_t + s_t with GBM x, random-walk beta and OU spread s.
PairSeries simulate_cointegrated_pair(std::size_t n, Rng& rng, const PairSpec& spec = {});

struct UniverseSpec {
  std::size_t n_assets = 50;
  std::size_t n_factors = 3;
  double market_vol = 0.010;     // daily vol of the first (market) factor
  double factor_vol = 0.005;     // daily vol of remaining factors
  double idio_kappa_min = 8.0;   // annualised OU speed range of idiosyncratic log-price
  double idio_kappa_max = 30.0;
  double idio_vol = 0.25;        // annualised OU diffusion of idiosyncratic component
  double noise_vol = 0.003;      // additional daily white noise in returns
};

struct Universe {
  Matrix returns;   // T x N simple returns (row 0 is zero)
  Matrix prices;    // T x N prices starting at 100
  Matrix loadings;  // N x K true factor loadings
  Vector kappa;     // true annualised mean-reversion speed of each residual
};

Universe simulate_factor_universe(std::size_t n_days, Rng& rng, const UniverseSpec& spec = {});

/// Simple returns from a price path (first element 0).
Vector simple_returns(const Vector& prices);

}  // namespace qm::statarb
