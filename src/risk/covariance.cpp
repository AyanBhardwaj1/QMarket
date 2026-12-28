#include "qm/risk/covariance.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace qm::risk {

Vector column_means(const Matrix& X) {
  Vector m(X.cols(), 0.0);
  for (std::size_t t = 0; t < X.rows(); ++t)
    for (std::size_t j = 0; j < X.cols(); ++j) m[j] += X(t, j);
  for (auto& v : m) v /= static_cast<double>(X.rows());
  return m;
}

namespace {
Matrix demeaned(const Matrix& X) {
  const Vector m = column_means(X);
  Matrix Y = X;
  for (std::size_t t = 0; t < X.rows(); ++t)
    for (std::size_t j = 0; j < X.cols(); ++j) Y(t, j) -= m[j];
  return Y;
}
}  // namespace

Matrix sample_covariance(const Matrix& X, int ddof) {
  if (X.rows() <= static_cast<std::size_t>(ddof)) throw std::invalid_argument("sample_covariance: too few rows");
  const Matrix Y = demeaned(X);
  Matrix S = Y.transpose() * Y;
  S *= 1.0 / static_cast<double>(X.rows() - static_cast<std::size_t>(ddof));
  return S;
}

Matrix cov_to_corr(const Matrix& cov) {
  const std::size_t n = cov.rows();
  Matrix c(n, n);
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t j = 0; j < n; ++j) c(i, j) = cov(i, j) / std::sqrt(cov(i, i) * cov(j, j));
  return c;
}

Matrix corr_to_cov(const Matrix& corr, const Vector& vols) {
  const std::size_t n = corr.rows();
  Matrix c(n, n);
  for (std::size_t i = 0; i < n; ++i)
    for (std::size_t j = 0; j < n; ++j) c(i, j) = corr(i, j) * vols[i] * vols[j];
  return c;
}

ShrinkageResult ledoit_wolf_identity(const Matrix& X) {
  const std::size_t T = X.rows(), N = X.cols();
  const Matrix Y = demeaned(X);
  const double dT = static_cast<double>(T), dN = static_cast<double>(N);
  Matrix S = Y.transpose() * Y;
  S *= 1.0 / dT;
  double mu = 0.0;
  for (std::size_t i = 0; i < N; ++i) mu += S(i, i);
  mu /= dN;
  // d^2 = ||S - mu I||_F^2 / N
  double d2 = 0.0;
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) {
      const double v = S(i, j) - (i == j ? mu : 0.0);
      d2 += v * v;
    }
  d2 /= dN;
  // b^2 = (1/T^2) sum_t ||y_t y_t' - S||_F^2 / N
  double b2 = 0.0;
  for (std::size_t t = 0; t < T; ++t) {
    const double* y = Y.row(t);
    for (std::size_t i = 0; i < N; ++i)
      for (std::size_t j = 0; j < N; ++j) {
        const double v = y[i] * y[j] - S(i, j);
        b2 += v * v;
      }
  }
  b2 /= dT * dT * dN;
  b2 = std::min(b2, d2);
  ShrinkageResult r;
  r.intensity = d2 > 0 ? b2 / d2 : 0.0;
  r.cov = S * (1.0 - r.intensity);
  for (std::size_t i = 0; i < N; ++i) r.cov(i, i) += r.intensity * mu;
  return r;
}

ShrinkageResult ledoit_wolf_constant_correlation(const Matrix& X) {
  const std::size_t T = X.rows(), N = X.cols();
  const Matrix Y = demeaned(X);
  const double dT = static_cast<double>(T), dN = static_cast<double>(N);
  Matrix S = Y.transpose() * Y;
  S *= 1.0 / dT;
  Vector sd(N);
  for (std::size_t i = 0; i < N; ++i) sd[i] = std::sqrt(S(i, i));
  double rbar = 0.0;
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = i + 1; j < N; ++j) rbar += S(i, j) / (sd[i] * sd[j]);
  rbar *= 2.0 / (dN * (dN - 1.0));
  Matrix F(N, N);
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) F(i, j) = i == j ? S(i, i) : rbar * sd[i] * sd[j];

  // pi_hat = sum_ij Var(sqrt(T) s_ij); rho_hat = sum_ii pi_ii + sum_{i!=j} (rbar/2)(...)
  Matrix Y2(T, N);
  for (std::size_t t = 0; t < T; ++t)
    for (std::size_t i = 0; i < N; ++i) Y2(t, i) = Y(t, i) * Y(t, i);
  double pi_hat = 0.0;
  Matrix pi_mat(N, N);
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) {
      double s = 0.0;
      for (std::size_t t = 0; t < T; ++t) {
        const double v = Y(t, i) * Y(t, j) - S(i, j);
        s += v * v;
      }
      pi_mat(i, j) = s / dT;
      pi_hat += pi_mat(i, j);
    }
  double rho_hat = 0.0;
  for (std::size_t i = 0; i < N; ++i) rho_hat += pi_mat(i, i);
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) {
      if (i == j) continue;
      double th_ii = 0.0, th_jj = 0.0;
      for (std::size_t t = 0; t < T; ++t) {
        const double cij = Y(t, i) * Y(t, j) - S(i, j);
        th_ii += (Y2(t, i) - S(i, i)) * cij;
        th_jj += (Y2(t, j) - S(j, j)) * cij;
      }
      th_ii /= dT;
      th_jj /= dT;
      rho_hat += 0.5 * rbar * (sd[j] / sd[i] * th_ii + sd[i] / sd[j] * th_jj);
    }
  double gamma_hat = 0.0;
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) gamma_hat += (F(i, j) - S(i, j)) * (F(i, j) - S(i, j));
  ShrinkageResult r;
  const double kappa = gamma_hat > 0 ? (pi_hat - rho_hat) / gamma_hat : 0.0;
  r.intensity = std::clamp(kappa / dT, 0.0, 1.0);
  r.cov = F * r.intensity + S * (1.0 - r.intensity);
  return r;
}

DenoiseResult marchenko_pastur_denoise(const Matrix& X, double sigma2) {
  const std::size_t T = X.rows(), N = X.cols();
  const Matrix S = sample_covariance(X);
  Vector vols(N);
  for (std::size_t i = 0; i < N; ++i) vols[i] = std::sqrt(S(i, i));
  const Matrix C = cov_to_corr(S);
  const math::EigenSym es = math::eigen_sym(C);
  const double q = static_cast<double>(N) / static_cast<double>(T);
  if (sigma2 <= 0) sigma2 = std::max(1e-3, 1.0 - es.values[0] / static_cast<double>(N));
  DenoiseResult r;
  r.lambda_plus = sigma2 * (1.0 + std::sqrt(q)) * (1.0 + std::sqrt(q));
  std::size_t k = 0;
  while (k < N && es.values[k] > r.lambda_plus) ++k;
  r.n_signal = k;
  Vector lam = es.values;
  if (k < N) {
    double avg = 0.0;
    for (std::size_t i = k; i < N; ++i) avg += lam[i];
    avg /= static_cast<double>(N - k);
    for (std::size_t i = k; i < N; ++i) lam[i] = avg;
  }
  Matrix Cd(N, N);
  for (std::size_t e = 0; e < N; ++e)
    for (std::size_t i = 0; i < N; ++i)
      for (std::size_t j = 0; j < N; ++j) Cd(i, j) += lam[e] * es.vectors(i, e) * es.vectors(j, e);
  // Re-normalise to unit diagonal.
  Vector dg(N);
  for (std::size_t i = 0; i < N; ++i) dg[i] = std::sqrt(Cd(i, i));
  for (std::size_t i = 0; i < N; ++i)
    for (std::size_t j = 0; j < N; ++j) Cd(i, j) /= dg[i] * dg[j];
  r.cov = corr_to_cov(Cd, vols);
  return r;
}

double condition_number(const Matrix& S) {
  const math::EigenSym es = math::eigen_sym(S);
  const double lmin = es.values.back();
  return lmin > 0 ? es.values.front() / lmin : std::numeric_limits<double>::infinity();
}

}  // namespace qm::risk
