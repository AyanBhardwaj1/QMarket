#pragma once
// Realised-volatility estimators for high-frequency (noisy) prices.
//
//  * Realised variance RV and the volatility signature plot (Andersen,
//    Bollerslev, Diebold & Labys 2000): RV inflates at high sampling
//    frequency in the presence of microstructure noise.
//  * Bipower variation (Barndorff-Nielsen & Shephard 2004): jump-robust.
//  * Two-Scales Realised Variance (Zhang, Mykland & Aït-Sahalia 2005): the
//    first consistent estimator of integrated variance under i.i.d. noise.
//  * Noise variance estimate RV/(2n) and Roll (1984) effective spread.

#include <vector>

namespace qm::signals {

/// Sum of squared increments of x sampled every `step` observations, starting at `offset`.
double realized_variance(const std::vector<double>& x, std::size_t step = 1, std::size_t offset = 0);

/// (pi/2) * sum |r_i| |r_{i-1}|.
double bipower_variation(const std::vector<double>& x, std::size_t step = 1);

/// Two-scales RV with K slow-scale subsamples (small-sample bias adjusted).
double tsrv(const std::vector<double>& x, std::size_t K);

/// Signature plot: RV for each sampling step.
std::vector<double> signature_plot(const std::vector<double>& x, const std::vector<std::size_t>& steps);

/// Microstructure noise variance estimate: RV_all / (2 n).
double noise_variance(const std::vector<double>& x);

/// Roll's implied effective spread 2 sqrt(-cov(dp_t, dp_{t-1})) (0 if cov >= 0).
double roll_spread(const std::vector<double>& prices);

}  // namespace qm::signals
