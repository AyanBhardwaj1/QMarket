#include "qm/statarb/strategies.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>

#include "qm/stats/descriptive.hpp"
#include "qm/stats/regression.hpp"

namespace qm::statarb {

PairsResult run_kalman_pairs(const Vector& py, const Vector& px, const PairsConfig& cfg) {
  const std::size_t T = py.size();
  if (px.size() != T) throw std::invalid_argument("run_kalman_pairs: size mismatch");
  if (T < cfg.calibration + 10) throw std::invalid_argument("run_kalman_pairs: series too short");
  // y and x are the series the model is fitted to; py and px are the prices traded.
  Vector ly, lx;
  if (cfg.log_prices) {
    ly.resize(T);
    lx.resize(T);
    for (std::size_t t = 0; t < T; ++t) {
      if (!(py[t] > 0.0) || !(px[t] > 0.0)) throw std::invalid_argument("run_kalman_pairs: log_prices needs positive prices");
      ly[t] = std::log(py[t]);
      lx[t] = std::log(px[t]);
    }
  }
  const Vector& y = cfg.log_prices ? ly : py;
  const Vector& x = cfg.log_prices ? lx : px;
  PairsResult res;
  const std::size_t w = std::max<std::size_t>(cfg.calibration, 60);
  const Vector yc(y.begin(), y.begin() + static_cast<std::ptrdiff_t>(w));
  const Vector xc(x.begin(), x.begin() + static_cast<std::ptrdiff_t>(w));

  // Per-day signal generator: returns (alpha, beta, z).
  std::function<void(std::size_t, double&, double&, double&)> signal;
  std::unique_ptr<stats::LatentSpreadFilter> latent;
  std::unique_ptr<stats::KalmanFilter> innov;
  if (cfg.signal == PairsSignal::LatentSpread) {
    res.spread_model = stats::fit_spread_model(yc, xc);
    latent = std::make_unique<stats::LatentSpreadFilter>(res.spread_model);
    signal = [&](std::size_t t, double& a, double& b, double& z) {
      // Walk-forward: re-estimate on the trailing window ending at t-1, then
      // replay that window through a fresh filter to obtain today's state.
      if (cfg.recalibrate_every > 0 && t > cfg.calibration && (t - cfg.calibration) % cfg.recalibrate_every == 0) {
        const std::size_t s0 = t > cfg.calibration_window ? t - cfg.calibration_window : 0;
        const Vector yw(y.begin() + static_cast<std::ptrdiff_t>(s0), y.begin() + static_cast<std::ptrdiff_t>(t));
        const Vector xw(x.begin() + static_cast<std::ptrdiff_t>(s0), x.begin() + static_cast<std::ptrdiff_t>(t));
        res.spread_model = stats::fit_spread_model(yw, xw, &res.spread_model);
        latent = std::make_unique<stats::LatentSpreadFilter>(res.spread_model);
        for (std::size_t k = 0; k < yw.size(); ++k) latent->update(yw[k], xw[k]);
        ++res.n_recalibrations;
      }
      const stats::LatentSpreadPoint p = latent->update(y[t], x[t]);
      a = p.alpha, b = p.beta, z = p.zscore;
    };
  } else {
    res.noise_fit = stats::fit_hedge_ratio_noise(yc, xc, cfg.alpha_noise < 0);
    Matrix Q(2, 2);
    Q(0, 0) = cfg.alpha_noise < 0 ? res.noise_fit.q_alpha : cfg.alpha_noise;
    Q(1, 1) = cfg.beta_noise > 0 ? cfg.beta_noise : res.noise_fit.q_beta;
    const double r = cfg.obs_var > 0 ? cfg.obs_var : res.noise_fit.obs_var;
    innov = std::make_unique<stats::KalmanFilter>(Matrix::identity(2), Q, Matrix(1, 1, r), res.noise_fit.init_state,
                                                  res.noise_fit.init_cov);
    signal = [&](std::size_t t, double& a, double& b, double& z) {
      Matrix H(1, 2);
      H(0, 0) = 1.0;
      H(0, 1) = x[t];
      const stats::KalmanStep s = innov->step(Vector{y[t]}, H);
      a = s.x[0], b = s.x[1], z = s.innovation[0] / std::sqrt(s.S(0, 0));
    };
  }

  res.alpha.assign(T, 0.0);
  res.beta.assign(T, 0.0);
  res.zscore.assign(T, 0.0);
  res.position.assign(T, 0.0);
  res.weights = Matrix(T, 2);
  double pos = 0.0;
  for (std::size_t t = 0; t < T; ++t) {
    signal(t, res.alpha[t], res.beta[t], res.zscore[t]);
    if (t < cfg.calibration) continue;
    const double z = res.zscore[t];
    const double prev = pos;
    if (pos == 0.0) {
      if (z > cfg.entry_z && z < cfg.stop_z) pos = -1.0;
      else if (z < -cfg.entry_z && z > -cfg.stop_z) pos = +1.0;
    } else if (pos > 0.0) {
      if (z > -cfg.exit_z || z < -cfg.stop_z) pos = 0.0;
    } else {
      if (z < cfg.exit_z || z > cfg.stop_z) pos = 0.0;
    }
    if (pos != prev && pos != 0.0) ++res.n_trades;
    res.position[t] = pos;
    // Dollar weights normalised to unit gross: long 1 share of y vs short beta
    // shares of x (prices), or 1$ of y vs beta $ of x (log prices).
    const double b = res.beta[t];
    const double dy = cfg.log_prices ? 1.0 : py[t];
    const double dx = cfg.log_prices ? b : b * px[t];
    const double gross = dy + std::fabs(dx);
    res.weights(t, 0) = pos * dy / gross;
    res.weights(t, 1) = -pos * dx / gross;
  }
  Matrix R(T, 2);
  for (std::size_t t = 1; t < T; ++t) {
    R(t, 0) = py[t] / py[t - 1] - 1.0;
    R(t, 1) = px[t] / px[t - 1] - 1.0;
  }
  res.backtest = backtest_weights(R, res.weights, cfg.cost_bps);
  return res;
}

AvellanedaLeeResult run_avellaneda_lee(const Matrix& R, const AvellanedaLeeConfig& cfg) {
  const std::size_t T = R.rows(), N = R.cols(), K = cfg.n_factors;
  const std::size_t start = std::max(cfg.pca_window, cfg.reg_window);
  if (T <= start + 1) throw std::invalid_argument("run_avellaneda_lee: not enough history");
  if (K == 0 || K >= N) throw std::invalid_argument("run_avellaneda_lee: need 0 < n_factors < n_assets");

  AvellanedaLeeResult res;
  res.weights = Matrix(T, N);
  res.sscore = Matrix(T, N, std::numeric_limits<double>::quiet_NaN());
  Matrix Q(K, N);  // eigenportfolio dollar weights
  std::vector<int> pos(N, 0);
  std::size_t pca_count = 0, active_days = 0;
  double active_sum = 0.0;
  Vector half_lives;
  const std::size_t L = cfg.reg_window;

  for (std::size_t t = start; t < T; ++t) {
    // 1) Eigenportfolios from the correlation matrix of the trailing window (t-W, t].
    if ((t - start) % cfg.recompute_every == 0) {
      const std::size_t W = cfg.pca_window;
      Vector mu(N, 0.0), sd(N, 0.0);
      for (std::size_t s = t + 1 - W; s <= t; ++s)
        for (std::size_t i = 0; i < N; ++i) mu[i] += R(s, i);
      for (auto& v : mu) v /= static_cast<double>(W);
      for (std::size_t s = t + 1 - W; s <= t; ++s)
        for (std::size_t i = 0; i < N; ++i) sd[i] += (R(s, i) - mu[i]) * (R(s, i) - mu[i]);
      for (auto& v : sd) v = std::sqrt(v / static_cast<double>(W - 1));
      Matrix C(N, N);
      for (std::size_t s = t + 1 - W; s <= t; ++s)
        for (std::size_t i = 0; i < N; ++i) {
          const double zi = (R(s, i) - mu[i]) / sd[i];
          for (std::size_t j = i; j < N; ++j) C(i, j) += zi * (R(s, j) - mu[j]) / sd[j];
        }
      for (std::size_t i = 0; i < N; ++i)
        for (std::size_t j = i; j < N; ++j) C(j, i) = (C(i, j) /= static_cast<double>(W - 1));
      const math::EigenSym es = math::eigen_sym(C, 1e-10, 50);
      double top = 0.0;
      for (std::size_t k = 0; k < K; ++k) top += es.values[k];
      res.avg_explained_var += top / static_cast<double>(N);
      ++pca_count;
      for (std::size_t k = 0; k < K; ++k) {
        // Sign convention: make each eigenportfolio net long.
        double sgn = 0.0;
        for (std::size_t i = 0; i < N; ++i) sgn += es.vectors(i, k);
        sgn = sgn < 0 ? -1.0 : 1.0;
        for (std::size_t i = 0; i < N; ++i) Q(k, i) = sgn * es.vectors(i, k) / sd[i];
      }
    }

    // 2) Factor returns over the regression window and residual OU fits.
    Matrix F(L, K + 1);
    for (std::size_t r = 0; r < L; ++r) {
      const std::size_t s = t + 1 - L + r;
      F(r, 0) = 1.0;
      for (std::size_t k = 0; k < K; ++k) {
        double f = 0.0;
        for (std::size_t i = 0; i < N; ++i) f += Q(k, i) * R(s, i);
        F(r, k + 1) = f;
      }
    }
    Matrix betas(N, K);
    Vector m(N, 0.0), sig_eq(N, 0.0), xlast(N, 0.0);
    std::vector<bool> valid(N, false);
    Vector yv(L);
    for (std::size_t i = 0; i < N; ++i) {
      for (std::size_t r = 0; r < L; ++r) yv[r] = R(t + 1 - L + r, i);
      const Vector b = math::lstsq(F, yv);
      for (std::size_t k = 0; k < K; ++k) betas(i, k) = b[k + 1];
      const Vector fit = F * b;
      Vector X(L);
      double c = 0.0;
      for (std::size_t r = 0; r < L; ++r) X[r] = (c += yv[r] - fit[r]);
      // AR(1) on the auxiliary process X.
      double sx = 0, sy = 0, sxx = 0, sxy = 0;
      const double n1 = static_cast<double>(L - 1);
      for (std::size_t r = 0; r + 1 < L; ++r) {
        sx += X[r];
        sy += X[r + 1];
        sxx += X[r] * X[r];
        sxy += X[r] * X[r + 1];
      }
      const double bb = (n1 * sxy - sx * sy) / (n1 * sxx - sx * sx);
      const double aa = (sy - bb * sx) / n1;
      if (!(bb > 0.0 && bb < 1.0)) continue;
      double vz = 0.0;
      for (std::size_t r = 0; r + 1 < L; ++r) {
        const double e = X[r + 1] - aa - bb * X[r];
        vz += e * e;
      }
      vz /= n1;
      const double kappa = -std::log(bb) * 252.0;
      if (kappa < cfg.kappa_min) continue;
      valid[i] = true;
      m[i] = aa / (1.0 - bb);
      sig_eq[i] = std::sqrt(vz / (1.0 - bb * bb));
      xlast[i] = X[L - 1];
      half_lives.push_back(std::log(2.0) / (kappa / 252.0));
    }
    double mbar = 0.0;
    std::size_t nv = 0;
    for (std::size_t i = 0; i < N; ++i)
      if (valid[i]) mbar += m[i], ++nv;
    if (nv) mbar /= static_cast<double>(nv);

    // 3) s-scores, trading bands, factor-hedged positions.
    Vector w(N, 0.0);
    std::size_t active = 0;
    for (std::size_t i = 0; i < N; ++i) {
      const int prev = pos[i];
      if (!valid[i]) {
        pos[i] = 0;
      } else {
        const double s = (xlast[i] - (m[i] - mbar)) / sig_eq[i];
        res.sscore(t, i) = s;
        if (pos[i] == 0) {
          if (s < -cfg.s_open) pos[i] = +1;
          else if (s > cfg.s_open) pos[i] = -1;
        } else if (pos[i] > 0 && s > -cfg.s_close_long) {
          pos[i] = 0;
        } else if (pos[i] < 0 && s < cfg.s_close_short) {
          pos[i] = 0;
        }
      }
      if (pos[i] != prev && pos[i] != 0) ++res.n_trades;
      if (pos[i] == 0) continue;
      ++active;
      // Long 1$ of stock i, short beta_ik units of eigenportfolio k (dollar weights Q_k),
      // which neutralises the position's exposure to every estimated factor.
      w[i] += pos[i];
      for (std::size_t k = 0; k < K; ++k)
        for (std::size_t j = 0; j < N; ++j) w[j] -= pos[i] * betas(i, k) * Q(k, j);
    }
    double gross = 0.0;
    for (double v : w) gross += std::fabs(v);
    if (gross > 0)
      for (std::size_t j = 0; j < N; ++j) res.weights(t, j) = cfg.leverage * w[j] / gross;
    active_sum += static_cast<double>(active);
    ++active_days;
  }
  res.avg_active = active_days ? active_sum / static_cast<double>(active_days) : 0.0;
  res.avg_explained_var = pca_count ? res.avg_explained_var / static_cast<double>(pca_count) : 0.0;
  if (!half_lives.empty()) res.median_half_life = stats::quantile(half_lives, 0.5);
  res.backtest = backtest_weights(R, res.weights, cfg.cost_bps);
  return res;
}

}  // namespace qm::statarb
