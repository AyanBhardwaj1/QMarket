#include "qm/stats/regression.hpp"

#include <cmath>
#include <numbers>
#include <stdexcept>

namespace qm::stats {

int newey_west_default_lags(std::size_t n) {
  return static_cast<int>(std::floor(4.0 * std::pow(static_cast<double>(n) / 100.0, 2.0 / 9.0)));
}

Matrix add_constant(const Matrix& X) {
  Matrix out(X.rows(), X.cols() + 1);
  for (std::size_t i = 0; i < X.rows(); ++i) {
    out(i, 0) = 1.0;
    for (std::size_t j = 0; j < X.cols(); ++j) out(i, j + 1) = X(i, j);
  }
  return out;
}

Matrix from_columns(const std::vector<Vector>& cols) {
  if (cols.empty()) return {};
  const std::size_t n = cols[0].size();
  Matrix X(n, cols.size());
  for (std::size_t j = 0; j < cols.size(); ++j) {
    if (cols[j].size() != n) throw std::invalid_argument("from_columns: ragged columns");
    for (std::size_t i = 0; i < n; ++i) X(i, j) = cols[j][i];
  }
  return X;
}

OLSResult ols(const Matrix& X, const Vector& y, CovType cov, int nw_lags) {
  const std::size_t n = X.rows(), k = X.cols();
  if (y.size() != n) throw std::invalid_argument("ols: size mismatch");
  if (n <= k) throw std::invalid_argument("ols: need more observations than regressors");

  OLSResult r;
  r.nobs = n;
  r.k = k;
  r.beta = math::lstsq(X, y);
  const Vector fitted = X * r.beta;
  r.resid.resize(n);
  double ybar = 0.0;
  for (double v : y) ybar += v;
  ybar /= static_cast<double>(n);
  double sst = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    r.resid[i] = y[i] - fitted[i];
    r.ssr += r.resid[i] * r.resid[i];
    sst += (y[i] - ybar) * (y[i] - ybar);
  }
  const double dn = static_cast<double>(n), dk = static_cast<double>(k);
  r.sigma2 = r.ssr / (dn - dk);
  r.r2 = sst > 0 ? 1.0 - r.ssr / sst : 0.0;
  r.adj_r2 = 1.0 - (1.0 - r.r2) * (dn - 1.0) / (dn - dk);
  r.loglik = -0.5 * dn * (std::log(2.0 * std::numbers::pi) + std::log(r.ssr / dn) + 1.0);
  r.aic = -2.0 * r.loglik + 2.0 * dk;
  r.bic = -2.0 * r.loglik + dk * std::log(dn);

  const Matrix XtX_inv = math::inverse(X.transpose() * X);
  if (cov == CovType::Classic) {
    r.cov = XtX_inv * r.sigma2;
  } else {
    // Meat of the sandwich: S = sum_t e_t^2 x_t x_t' + sum_l w_l sum_t e_t e_{t-l}(x_t x_{t-l}' + x_{t-l} x_t')
    Matrix S(k, k);
    for (std::size_t t = 0; t < n; ++t) {
      const double e2 = r.resid[t] * r.resid[t];
      const double* xt = X.row(t);
      for (std::size_t a = 0; a < k; ++a)
        for (std::size_t b = 0; b < k; ++b) S(a, b) += e2 * xt[a] * xt[b];
    }
    int L = 0;
    if (cov == CovType::NeweyWest) {
      L = nw_lags < 0 ? newey_west_default_lags(n) : nw_lags;
      for (int l = 1; l <= L; ++l) {
        const double w = 1.0 - static_cast<double>(l) / static_cast<double>(L + 1);
        for (std::size_t t = static_cast<std::size_t>(l); t < n; ++t) {
          const double ee = r.resid[t] * r.resid[t - static_cast<std::size_t>(l)];
          const double* xt = X.row(t);
          const double* xl = X.row(t - static_cast<std::size_t>(l));
          for (std::size_t a = 0; a < k; ++a)
            for (std::size_t b = 0; b < k; ++b) S(a, b) += w * ee * (xt[a] * xl[b] + xl[a] * xt[b]);
        }
      }
    }
    r.hac_lags = L;
    r.cov = XtX_inv * S * XtX_inv;  // no d.o.f. scaling (matches HC0 / NW definitions)
  }
  r.se.resize(k);
  r.tstat.resize(k);
  for (std::size_t j = 0; j < k; ++j) {
    r.se[j] = std::sqrt(std::max(r.cov(j, j), 0.0));
    r.tstat[j] = r.se[j] > 0 ? r.beta[j] / r.se[j] : 0.0;
  }
  return r;
}

Matrix residualize(const Matrix& Y, const Matrix& X) {
  Matrix R(Y.rows(), Y.cols());
  for (std::size_t j = 0; j < Y.cols(); ++j) {
    const Vector y = Y.col(j);
    const Vector b = math::lstsq(X, y);
    const Vector f = X * b;
    for (std::size_t i = 0; i < Y.rows(); ++i) R(i, j) = y[i] - f[i];
  }
  return R;
}

}  // namespace qm::stats
