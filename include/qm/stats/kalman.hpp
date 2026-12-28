#pragma once
// Linear-Gaussian state-space filtering and smoothing.
//
//   x_t = F x_{t-1} + w_t,   w_t ~ N(0, Q)
//   y_t = H_t x_t   + v_t,   v_t ~ N(0, R)
//
// The observation matrix may vary per step (needed for regression-type models
// such as a dynamic hedge ratio where H_t = [1, x_t]). Covariance updates use
// the Joseph stabilised form so P stays symmetric positive semi-definite.

#include <cmath>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::stats {

using math::Matrix;
using math::Vector;

struct KalmanStep {
  Vector x_pred;      // E[x_t | y_{1:t-1}]
  Matrix P_pred;
  Vector innovation;  // y_t - H_t x_pred
  Matrix S;           // innovation covariance H P_pred H' + R
  Vector x;           // E[x_t | y_{1:t}]
  Matrix P;
  double loglik = 0;  // log N(innovation; 0, S)
};

class KalmanFilter {
 public:
  KalmanFilter(Matrix F, Matrix Q, Matrix R, Vector x0, Matrix P0);

  /// One predict + update cycle for observation y with observation matrix H.
  KalmanStep step(const Vector& y, const Matrix& H);
  /// Prediction only (missing observation).
  KalmanStep predict_only();

  const Vector& state() const noexcept { return x_; }
  const Matrix& covariance() const noexcept { return P_; }
  const Matrix& transition() const noexcept { return F_; }
  double total_loglik() const noexcept { return total_ll_; }

 private:
  Matrix F_, Q_, R_;
  Vector x_;
  Matrix P_;
  double total_ll_ = 0.0;
};

struct SmoothedStates {
  std::vector<Vector> x;
  std::vector<Matrix> P;
};

/// Rauch-Tung-Striebel fixed-interval smoother over a completed filter run.
SmoothedStates rts_smooth(const std::vector<KalmanStep>& steps, const Matrix& F);

/// Dynamic hedge-ratio regression y_t = alpha_t + beta_t x_t + v_t with
/// random-walk coefficients (Q = delta/(1-delta) I, R = obs_var).
struct HedgeRatioPoint {
  double alpha = 0;
  double beta = 0;
  double spread = 0;    // one-step-ahead forecast error (innovation)
  double spread_var = 0;
  double zscore = 0;    // spread / sqrt(spread_var)
};

class DynamicHedgeRatio {
 public:
  explicit DynamicHedgeRatio(double delta = 1e-4, double obs_var = 1e-3, double init_beta = 0.0,
                             double init_var = 1.0);
  HedgeRatioPoint update(double y, double x);
  const KalmanFilter& filter() const noexcept { return kf_; }

 private:
  KalmanFilter kf_;
};

/// Maximum-likelihood state/observation noise for the hedge-ratio model,
/// via the prediction-error decomposition of the Kalman likelihood.
struct HedgeNoiseFit {
  double q_alpha = 0;   // intercept random-walk variance per step
  double q_beta = 0;    // hedge-ratio random-walk variance per step
  double obs_var = 0;   // observation noise variance
  double loglik = 0;
  Vector init_state;    // OLS (alpha, beta) used as the prior mean
  Matrix init_cov;
};
HedgeNoiseFit fit_hedge_ratio_noise(const Vector& y, const Vector& x, bool estimate_alpha_noise = false);

/// Latent mean-reverting spread model (partial cointegration in state-space
/// form, cf. Elliott, van der Hoek & Malcolm 2005; Clegg & Krauss 2018):
///
///   y_t = alpha + beta_t x_t + s_t + e_t,   e_t ~ N(0, obs_var)
///   beta_t = beta_{t-1} + u_t,              u_t ~ N(0, q_beta)
///   s_t = phi s_{t-1} + eta_t,              eta_t ~ N(0, spread_var)
///
/// The AR(1) spread and the random-walk hedge ratio are separated by their
/// dynamics, so the filter does not absorb the tradable mean reversion.
struct SpreadModelParams {
  double q_beta = 0;
  double phi = 0.9;
  double spread_var = 0;  // innovation variance of s
  double obs_var = 0;
  double loglik = 0;
  Vector init_state;      // (alpha, beta, s)
  Matrix init_cov;
  double spread_sd() const { return std::sqrt(spread_var / (1.0 - phi * phi)); }
  double half_life() const { return std::log(0.5) / std::log(phi); }
};
/// MLE of the spread model. `warm_start` (optional) seeds the optimiser with a
/// previous solution, which makes walk-forward recalibration cheap.
SpreadModelParams fit_spread_model(const Vector& y, const Vector& x, const SpreadModelParams* warm_start = nullptr);
/// Exact Gaussian log-likelihood of the spread model (allocation-free 3-state filter).
double spread_model_loglik(const SpreadModelParams& p, const Vector& y, const Vector& x);

struct LatentSpreadPoint {
  double alpha = 0, beta = 0;
  double spread = 0;     // filtered E[s_t | y_1..t]
  double spread_sd = 0;  // stationary sd of s
  double zscore = 0;     // spread / spread_sd
};

class LatentSpreadFilter {
 public:
  explicit LatentSpreadFilter(const SpreadModelParams& p);
  LatentSpreadPoint update(double y, double x);
  const KalmanFilter& filter() const noexcept { return kf_; }

 private:
  KalmanFilter kf_;
  double sd_;
};

/// Run the hedge-ratio filter over full series.
std::vector<HedgeRatioPoint> dynamic_hedge_ratio(const Vector& y, const Vector& x, double delta = 1e-4,
                                                 double obs_var = 1e-3);

}  // namespace qm::stats
