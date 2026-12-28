#include "qm/stats/kalman.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <utility>

#include "qm/math/optimize.hpp"
#include "qm/stats/regression.hpp"

namespace qm::stats {

KalmanFilter::KalmanFilter(Matrix F, Matrix Q, Matrix R, Vector x0, Matrix P0)
    : F_(std::move(F)), Q_(std::move(Q)), R_(std::move(R)), x_(std::move(x0)), P_(std::move(P0)) {
  const std::size_t n = x_.size();
  if (F_.rows() != n || F_.cols() != n || Q_.rows() != n || P_.rows() != n)
    throw std::invalid_argument("KalmanFilter: inconsistent state dimensions");
}

KalmanStep KalmanFilter::predict_only() {
  KalmanStep s;
  s.x_pred = F_ * x_;
  s.P_pred = F_ * P_ * F_.transpose() + Q_;
  x_ = s.x_pred;
  P_ = s.P_pred;
  s.x = x_;
  s.P = P_;
  return s;
}

KalmanStep KalmanFilter::step(const Vector& y, const Matrix& H) {
  const std::size_t n = x_.size(), m = y.size();
  if (H.rows() != m || H.cols() != n) throw std::invalid_argument("KalmanFilter::step: H shape");
  KalmanStep s;
  s.x_pred = F_ * x_;
  s.P_pred = F_ * P_ * F_.transpose() + Q_;

  const Matrix Ht = H.transpose();
  const Matrix PHt = s.P_pred * Ht;
  s.S = H * PHt + R_;
  const Vector yhat = H * s.x_pred;
  s.innovation.resize(m);
  for (std::size_t i = 0; i < m; ++i) s.innovation[i] = y[i] - yhat[i];

  // K = P H' S^-1 computed via Cholesky solves on S (symmetric PD).
  const auto L = math::cholesky(s.S);
  if (!L) throw std::runtime_error("KalmanFilter::step: innovation covariance not PD");
  Matrix K(n, m);
  for (std::size_t i = 0; i < n; ++i) {
    Vector row(m);
    for (std::size_t j = 0; j < m; ++j) row[j] = PHt(i, j);
    const Vector kr = math::cholesky_solve(*L, row);  // S symmetric -> (S^-1 row')'
    for (std::size_t j = 0; j < m; ++j) K(i, j) = kr[j];
  }
  s.x = s.x_pred;
  const Vector Kv = K * s.innovation;
  for (std::size_t i = 0; i < n; ++i) s.x[i] += Kv[i];

  // Joseph form: P = (I - K H) P_pred (I - K H)' + K R K'
  Matrix IKH = Matrix::identity(n) - K * H;
  s.P = IKH * s.P_pred * IKH.transpose() + K * R_ * K.transpose();

  // log-likelihood of the innovation
  const Vector Sinv_v = math::cholesky_solve(*L, s.innovation);
  double logdet = 0.0;
  for (std::size_t i = 0; i < m; ++i) logdet += 2.0 * std::log((*L)(i, i));
  s.loglik = -0.5 * (static_cast<double>(m) * std::log(2.0 * std::numbers::pi) + logdet +
                     math::dot(s.innovation, Sinv_v));
  total_ll_ += s.loglik;
  x_ = s.x;
  P_ = s.P;
  return s;
}

SmoothedStates rts_smooth(const std::vector<KalmanStep>& steps, const Matrix& F) {
  SmoothedStates out;
  const std::size_t T = steps.size();
  if (T == 0) return out;
  out.x.resize(T);
  out.P.resize(T);
  out.x[T - 1] = steps[T - 1].x;
  out.P[T - 1] = steps[T - 1].P;
  const Matrix Ft = F.transpose();
  for (std::size_t tt = T - 1; tt-- > 0;) {
    const Matrix C = steps[tt].P * Ft * math::inverse(steps[tt + 1].P_pred);
    Vector dx = out.x[tt + 1];
    for (std::size_t i = 0; i < dx.size(); ++i) dx[i] -= steps[tt + 1].x_pred[i];
    out.x[tt] = math::axpy(1.0, C * dx, steps[tt].x);
    out.P[tt] = steps[tt].P + C * (out.P[tt + 1] - steps[tt + 1].P_pred) * C.transpose();
  }
  return out;
}

DynamicHedgeRatio::DynamicHedgeRatio(double delta, double obs_var, double init_beta, double init_var)
    : kf_(Matrix::identity(2), Matrix::identity(2) * (delta / (1.0 - delta)), Matrix(1, 1, obs_var),
          Vector{0.0, init_beta}, Matrix::identity(2) * init_var) {}

HedgeRatioPoint DynamicHedgeRatio::update(double y, double x) {
  Matrix H(1, 2);
  H(0, 0) = 1.0;
  H(0, 1) = x;
  const KalmanStep s = kf_.step(Vector{y}, H);
  HedgeRatioPoint p;
  p.alpha = s.x[0];
  p.beta = s.x[1];
  p.spread = s.innovation[0];
  p.spread_var = s.S(0, 0);
  p.zscore = p.spread / std::sqrt(p.spread_var);
  return p;
}

HedgeNoiseFit fit_hedge_ratio_noise(const Vector& y, const Vector& x, bool estimate_alpha_noise) {
  const std::size_t n = y.size();
  if (x.size() != n || n < 30) throw std::invalid_argument("fit_hedge_ratio_noise: need >= 30 aligned points");
  Matrix X(n, 2);
  for (std::size_t t = 0; t < n; ++t) X(t, 0) = 1.0, X(t, 1) = x[t];
  const OLSResult o = ols(X, y);
  HedgeNoiseFit fit;
  fit.init_state = o.beta;
  fit.init_cov = o.cov * 10.0;
  // Parameters in logs: [log r, log q_beta (, log q_alpha)], relative to the OLS residual variance.
  const double s2 = o.sigma2;
  const double xbar2 = std::max(1e-12, math::dot(x, x) / static_cast<double>(n));
  auto negll = [&](const Vector& z) {
    const double r = s2 * std::exp(z[0]);
    const double qb = s2 / xbar2 * std::exp(z[1]);
    const double qa = estimate_alpha_noise ? s2 * std::exp(z[2]) : 0.0;
    Matrix Q(2, 2);
    Q(0, 0) = qa;
    Q(1, 1) = qb;
    KalmanFilter kf(Matrix::identity(2), Q, Matrix(1, 1, r), fit.init_state, fit.init_cov);
    Matrix H(1, 2);
    H(0, 0) = 1.0;
    for (std::size_t t = 0; t < n; ++t) {
      H(0, 1) = x[t];
      kf.step(Vector{y[t]}, H);
    }
    const double ll = kf.total_loglik();
    return std::isfinite(ll) ? -ll : 1e100;
  };
  Vector z0{std::log(0.5), std::log(1e-3)};
  if (estimate_alpha_noise) z0.push_back(std::log(1e-3));
  math::OptResult best = math::nelder_mead(negll, z0, 1.0, 1e-10, 3000);
  best = math::nelder_mead(negll, best.x, 0.2, 1e-12, 2000);
  fit.obs_var = s2 * std::exp(best.x[0]);
  fit.q_beta = s2 / xbar2 * std::exp(best.x[1]);
  fit.q_alpha = estimate_alpha_noise ? s2 * std::exp(best.x[2]) : 0.0;
  fit.loglik = -best.fx;
  return fit;
}

namespace {
KalmanFilter make_spread_filter(const SpreadModelParams& p) {
  Matrix F = Matrix::identity(3);
  F(2, 2) = p.phi;
  Matrix Q(3, 3);
  Q(1, 1) = p.q_beta;
  Q(2, 2) = p.spread_var;
  return KalmanFilter(F, Q, Matrix(1, 1, p.obs_var), p.init_state, p.init_cov);
}
}  // namespace

double spread_model_loglik(const SpreadModelParams& p, const Vector& y, const Vector& x) {
  // Hand-specialised filter: F = diag(1, 1, phi), Q = diag(0, q_beta, spread_var), H_t = [1, x_t, 1].
  double m[3] = {p.init_state[0], p.init_state[1], p.init_state[2]};
  double P[3][3];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) P[i][j] = p.init_cov(static_cast<std::size_t>(i), static_cast<std::size_t>(j));
  const double f[3] = {1.0, 1.0, p.phi};
  constexpr double l2pi = 1.8378770664093454836;
  double ll = 0.0;
  for (std::size_t t = 0; t < y.size(); ++t) {
    m[2] *= p.phi;
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) P[i][j] *= f[i] * f[j];
    P[1][1] += p.q_beta;
    P[2][2] += p.spread_var;
    const double h[3] = {1.0, x[t], 1.0};
    double ph[3];
    for (int i = 0; i < 3; ++i) ph[i] = P[i][0] * h[0] + P[i][1] * h[1] + P[i][2] * h[2];
    const double S = h[0] * ph[0] + h[1] * ph[1] + h[2] * ph[2] + p.obs_var;
    if (!(S > 0.0)) return -std::numeric_limits<double>::infinity();
    const double v = y[t] - (m[0] + h[1] * m[1] + m[2]);
    const double inv = 1.0 / S;
    for (int i = 0; i < 3; ++i) m[i] += ph[i] * inv * v;
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) P[i][j] -= ph[i] * ph[j] * inv;
    ll -= 0.5 * (l2pi + std::log(S) + v * v * inv);
  }
  return ll;
}

SpreadModelParams fit_spread_model(const Vector& y, const Vector& x, const SpreadModelParams* warm) {
  const std::size_t n = y.size();
  if (x.size() != n || n < 60) throw std::invalid_argument("fit_spread_model: need >= 60 aligned points");
  Matrix X(n, 2);
  for (std::size_t t = 0; t < n; ++t) X(t, 0) = 1.0, X(t, 1) = x[t];
  const OLSResult o = ols(X, y);
  const double s2 = o.sigma2;
  const double xbar2 = std::max(1e-12, math::dot(x, x) / static_cast<double>(n));
  SpreadModelParams base;
  base.init_state = Vector{o.beta[0], o.beta[1], 0.0};
  base.init_cov = Matrix(3, 3);
  for (std::size_t i = 0; i < 2; ++i)
    for (std::size_t j = 0; j < 2; ++j) base.init_cov(i, j) = 10.0 * o.cov(i, j);
  base.init_cov(2, 2) = s2;

  // z = [logit(phi/0.999), log(spread_var/s2), log(q_beta xbar2/s2), log(obs_var/s2)]
  auto decode = [&](const Vector& z) {
    SpreadModelParams p = base;
    p.phi = 0.999 / (1.0 + std::exp(-z[0]));
    p.spread_var = s2 * std::exp(z[1]);
    p.q_beta = s2 / xbar2 * std::exp(std::max(z[2], -40.0));
    p.obs_var = s2 * std::exp(std::max(z[3], -40.0));
    return p;
  };
  auto encode = [&](const SpreadModelParams& p) {
    const double ph = std::clamp(p.phi, 1e-3, 0.998);
    return Vector{std::log(ph / (0.999 - ph)), std::log(p.spread_var / s2),
                  std::log(std::max(p.q_beta * xbar2 / s2, 1e-17)), std::log(std::max(p.obs_var / s2, 1e-17))};
  };
  auto negll = [&](const Vector& z) {
    const double ll = spread_model_loglik(decode(z), y, x);
    return std::isfinite(ll) ? -ll : 1e100;
  };
  math::OptResult best;
  best.fx = std::numeric_limits<double>::infinity();
  std::vector<Vector> starts;
  if (warm) starts.push_back(encode(*warm));
  // Cold multi-start grid; when warm-started, a single cold start guards against drift.
  const std::vector<std::pair<double, double>> grid =
      warm ? std::vector<std::pair<double, double>>{{0.95, 1e-4}}
           : std::vector<std::pair<double, double>>{{0.8, 1e-2}, {0.8, 1e-5}, {0.95, 1e-2}, {0.95, 1e-5}};
  for (const auto& [phi0, qb0] : grid)
    starts.push_back(encode([&] {
      SpreadModelParams p = base;
      p.phi = phi0;
      p.spread_var = s2 * (1.0 - phi0 * phi0);
      p.q_beta = s2 / xbar2 * qb0;
      p.obs_var = 1e-2 * s2;
      return p;
    }()));
  for (std::size_t k = 0; k < starts.size(); ++k) {
    const bool is_warm = warm && k == 0;
    math::OptResult r = math::nelder_mead(negll, starts[k], is_warm ? 0.3 : 1.0, 1e-9, is_warm ? 800 : 1500);
    r = math::nelder_mead(negll, r.x, 0.2, 1e-11, 800);
    if (r.fx < best.fx) best = r;
  }
  SpreadModelParams p = decode(best.x);
  p.loglik = -best.fx;
  return p;
}

LatentSpreadFilter::LatentSpreadFilter(const SpreadModelParams& p) : kf_(make_spread_filter(p)), sd_(p.spread_sd()) {}

LatentSpreadPoint LatentSpreadFilter::update(double y, double x) {
  Matrix H(1, 3);
  H(0, 0) = 1.0;
  H(0, 1) = x;
  H(0, 2) = 1.0;
  const KalmanStep s = kf_.step(Vector{y}, H);
  LatentSpreadPoint pt;
  pt.alpha = s.x[0];
  pt.beta = s.x[1];
  pt.spread = s.x[2];
  pt.spread_sd = sd_;
  pt.zscore = pt.spread / sd_;
  return pt;
}

std::vector<HedgeRatioPoint> dynamic_hedge_ratio(const Vector& y, const Vector& x, double delta,
                                                 double obs_var) {
  if (y.size() != x.size()) throw std::invalid_argument("dynamic_hedge_ratio: size mismatch");
  DynamicHedgeRatio model(delta, obs_var);
  std::vector<HedgeRatioPoint> out;
  out.reserve(y.size());
  for (std::size_t t = 0; t < y.size(); ++t) out.push_back(model.update(y[t], x[t]));
  return out;
}

}  // namespace qm::stats
