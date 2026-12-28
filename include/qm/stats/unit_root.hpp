#pragma once
// Unit-root and cointegration tests.
//
//  * Augmented Dickey-Fuller with AIC/BIC/fixed lag selection
//  * MacKinnon (2010) response-surface finite-sample critical values
//  * MacKinnon (1994) approximate asymptotic p-values
//  * Engle-Granger (1987) two-step residual-based cointegration test
//  * Johansen (1991) trace and maximum-eigenvalue tests (unrestricted constant)

#include <cstddef>
#include <vector>

#include "qm/math/linalg.hpp"

namespace qm::stats {

using math::Matrix;
using math::Vector;

enum class Trend { None, Constant, ConstantTrend };
enum class LagSelection { Fixed, AIC, BIC };

/// Critical values at the 1%, 5% and 10% significance levels.
struct CriticalValues {
  double cv1 = 0, cv5 = 0, cv10 = 0;
};

/// MacKinnon (2010) finite-sample critical values for the Dickey-Fuller tau
/// statistic with `n_vars` integrated variables (1 = ADF, >1 = Engle-Granger).
/// Supported: None n=1, Constant and ConstantTrend n=1..6.
CriticalValues mackinnon_crit(Trend trend, int n_vars, std::size_t nobs);

/// MacKinnon (1994) approximate asymptotic p-value of a tau statistic.
/// Supported: None n=1, Constant/ConstantTrend n=1..6.
double mackinnon_pvalue(double tau, Trend trend, int n_vars);

struct ADFResult {
  double stat = 0;    // t-statistic on the lagged level
  double pvalue = 1;
  double gamma = 0;   // coefficient on y_{t-1} (rho - 1)
  int lags = 0;
  std::size_t nobs = 0;
  CriticalValues crit;
  bool reject(double level = 0.05) const { return pvalue < level; }
};

/// Schwert (1989) rule: ceil(12 (n/100)^(1/4)).
int schwert_max_lags(std::size_t n);

ADFResult adf_test(const Vector& y, Trend trend = Trend::Constant, int max_lags = -1,
                   LagSelection selection = LagSelection::AIC);

struct EngleGrangerResult {
  double stat = 0;
  double pvalue = 1;
  CriticalValues crit;
  Vector coint_vector;  // [const, b_1..b_k] from y = c + sum b_i x_i + u
  Vector resid;         // estimated equilibrium error u_t
  int lags = 0;
  bool reject(double level = 0.05) const { return pvalue < level; }
};

/// Engle-Granger: regress y on (const, x_1..x_k), ADF (no deterministic term)
/// on the residuals, inference with MacKinnon's N = k+1 surfaces.
EngleGrangerResult engle_granger(const Vector& y, const std::vector<Vector>& x, int max_lags = -1,
                                 LagSelection selection = LagSelection::AIC);

struct JohansenResult {
  Vector eigenvalues;      // descending
  Matrix eigenvectors;     // columns are cointegrating vectors (beta)
  Vector trace_stat;       // H0: rank <= r, r = 0..n-1
  Vector max_stat;         // H0: rank == r vs r+1
  std::vector<CriticalValues> trace_crit;  // cv1=99%, cv5=95%, cv10=90% quantiles
  std::vector<CriticalValues> max_crit;
  std::size_t nobs = 0;
  /// Cointegration rank selected by sequential trace testing.
  int rank_trace(double level = 0.05) const;
  int rank_max(double level = 0.05) const;
};

/// Johansen test on n series (n <= 6) with an unrestricted constant and
/// `k_ar_diff` lagged differences in the VECM.
JohansenResult johansen(const std::vector<Vector>& series, int k_ar_diff = 1);

}  // namespace qm::stats
