#include "qm/stats/unit_root.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "qm/math/special.hpp"
#include "qm/stats/regression.hpp"

namespace qm::stats {

namespace {

// ---------------------------------------------------------------------------
// MacKinnon (2010), "Critical Values for Cointegration Tests", Queen's
// Economics Department WP 1227, Table 2. cv(T) = b_inf + b1/T + b2/T^2 + b3/T^3.
// Index: [N-1][level: 1%, 5%, 10%][coefficient].
// ---------------------------------------------------------------------------
constexpr double kTauNc[1][3][4] = {
    {{-2.56574, -2.2358, -3.627, 0.0}, {-1.94100, -0.2686, -3.365, 31.223}, {-1.61682, 0.2656, -2.714, 25.364}}};

constexpr double kTauC[6][3][4] = {
    {{-3.43035, -6.5393, -16.786, -79.433}, {-2.86154, -2.8903, -4.234, -40.040}, {-2.56677, -1.5384, -2.809, 0.0}},
    {{-3.89644, -10.9519, -33.527, 0.0}, {-3.33613, -6.1101, -6.823, 0.0}, {-3.04445, -4.2412, -2.720, 0.0}},
    {{-4.29374, -14.4354, -33.195, 47.433}, {-3.74066, -8.5632, -10.852, 27.982}, {-3.45218, -6.2143, -3.718, 0.0}},
    {{-4.64332, -18.1031, -37.972, 0.0}, {-4.09600, -11.2349, -11.175, 0.0}, {-3.81020, -8.3931, -4.137, 0.0}},
    {{-4.95756, -21.8883, -45.142, 0.0}, {-4.41519, -14.0405, -12.575, 0.0}, {-4.13157, -10.7417, -3.784, 0.0}},
    {{-5.24568, -25.6688, -57.737, 88.639}, {-4.70693, -16.9178, -17.492, 60.007}, {-4.42501, -13.1875, -5.104, 27.877}}};

constexpr double kTauCt[6][3][4] = {
    {{-3.95877, -9.0531, -28.428, -134.155}, {-3.41049, -4.3904, -9.036, -45.374}, {-3.12705, -2.5856, -3.925, -22.380}},
    {{-4.32762, -15.4387, -35.679, 0.0}, {-3.78057, -9.5106, -12.074, 0.0}, {-3.49631, -7.0815, -7.538, 21.892}},
    {{-4.66305, -18.7688, -49.793, 104.244}, {-4.11890, -11.8922, -19.031, 77.332}, {-3.83511, -9.0723, -8.504, 35.403}},
    {{-4.96940, -22.4694, -52.599, 51.314}, {-4.42871, -14.5876, -18.228, 39.647}, {-4.14633, -11.2500, -9.873, 54.109}},
    {{-5.25276, -26.2183, -59.631, 50.646}, {-4.71537, -17.3569, -22.660, 91.359}, {-4.43422, -13.6078, -10.238, 76.781}},
    {{-5.51727, -29.9760, -75.222, 202.253}, {-4.98228, -20.3050, -25.224, 132.030}, {-4.70233, -16.1253, -9.836, 94.272}}};

// ---------------------------------------------------------------------------
// MacKinnon (1994), "Approximate asymptotic distribution functions for
// unit-root and cointegration tests", JBES 12(2). p = Phi(poly(tau)) with a
// quadratic below tau* and a cubic above.
// ---------------------------------------------------------------------------
struct PTable {
  double tau_star, tau_min, tau_max;
  double small[3];
  double large[4];
  bool has_large;
};

constexpr PTable kPNc[1] = {{-1.04, -19.04, std::numeric_limits<double>::infinity(), {0.6344, 1.2378, 0.032496}, {0.4797, 0.93557, -0.06999, 0.033066}, true}};

constexpr PTable kPC[6] = {
    {-1.61, -18.83, 2.74, {2.1659, 1.4412, 0.038269}, {1.7339, 0.93202, -0.12745, -0.010368}, true},
    {-2.62, -18.86, 0.92, {2.92, 1.5012, 0.039796}, {2.1945, 0.64695, -0.29198, -0.042377}, true},
    {-3.13, -23.48, 0.55, {3.4699, 1.4856, 0.03164}, {2.5893, 0.45168, -0.36529, -0.050074}, true},
    {-3.47, -28.07, 0.61, {3.9673, 1.4777, 0.026315}, {3.0387, 0.45452, -0.33666, -0.041921}, true},
    {-3.78, -25.96, 0.79, {4.5509, 1.5338, 0.029545}, {3.5049, 0.52098, -0.29158, -0.033468}, true},
    {-3.93, -23.27, 1.00, {5.1399, 1.6036, 0.034445}, {3.9489, 0.58933, -0.25359, -0.027210}, true}};

constexpr PTable kPCt[6] = {
    {-2.89, -16.18, 0.70, {3.2512, 1.6047, 0.049588}, {2.5261, 0.61654, -0.37956, -0.060285}, true},
    {-3.19, -21.15, 0.63, {3.6646, 1.5419, 0.036448}, {2.8500, 0.52720, -0.36622, -0.051695}, true},
    {-3.50, -25.37, 0.71, {4.0983, 1.5173, 0.029898}, {3.2210, 0.52550, -0.32685, -0.041501}, true},
    {-3.65, -26.63, 0.93, {4.5844, 1.5338, 0.028796}, {3.6520, 0.59758, -0.27483, -0.032081}, true},
    {-3.80, -26.53, 1.19, {5.0722, 1.5634, 0.029472}, {4.0712, 0.66428, -0.23464, -0.025460}, true},
    {-4.36, -26.18, 1.42, {5.53, 1.5914, 0.030392}, {4.4735, 0.71757, -0.20681, -0.021196}, true}};

// Osterwald-Lenum (1992) / MacKinnon-Haug-Michelis (1999) quantiles for the
// Johansen statistics, unrestricted constant. Row = n - r (1..6); cols 90/95/99%.
constexpr double kJohTrace[6][3] = {{2.7055, 3.8415, 6.6349},     {13.4294, 15.4943, 19.9349},
                                    {27.0669, 29.7961, 35.4628},  {44.4929, 47.8545, 54.6815},
                                    {65.8202, 69.8189, 77.8202},  {91.1090, 95.7542, 104.9637}};
constexpr double kJohMax[6][3] = {{2.7055, 3.8415, 6.6349},    {12.2971, 14.2639, 18.5200},
                                  {18.8928, 21.1314, 25.8650}, {25.1236, 27.5858, 32.7172},
                                  {31.2379, 33.8777, 39.3693}, {37.2786, 40.0763, 45.8662}};

double crit_value(const double (&c)[4], double T) {
  return c[0] + c[1] / T + c[2] / (T * T) + c[3] / (T * T * T);
}

double pick(const CriticalValues& cv, double level) {
  if (level <= 0.01) return cv.cv1;
  if (level <= 0.05) return cv.cv5;
  return cv.cv10;
}

struct Design {
  Matrix X;
  Vector y;
};

// ADF regression: dy[t] = gamma*y[t] + sum_i delta_i dy[t-i] (+ c) (+ trend), t = start..n-2
Design adf_design(const Vector& y, const Vector& dy, int p, std::size_t start, Trend trend) {
  const std::size_t rows = dy.size() - start;
  const std::size_t det = trend == Trend::None ? 0 : (trend == Trend::Constant ? 1 : 2);
  const std::size_t cols = 1 + static_cast<std::size_t>(p) + det;
  Design d{Matrix(rows, cols), Vector(rows)};
  for (std::size_t r = 0; r < rows; ++r) {
    const std::size_t t = start + r;
    d.y[r] = dy[t];
    d.X(r, 0) = y[t];
    for (int i = 1; i <= p; ++i) d.X(r, static_cast<std::size_t>(i)) = dy[t - static_cast<std::size_t>(i)];
    std::size_t c = 1 + static_cast<std::size_t>(p);
    if (det >= 1) d.X(r, c++) = 1.0;
    if (det == 2) d.X(r, c) = static_cast<double>(t + 1);
  }
  return d;
}

}  // namespace

CriticalValues mackinnon_crit(Trend trend, int n_vars, std::size_t nobs) {
  const double T = static_cast<double>(nobs);
  const double(*tab)[4] = nullptr;
  if (trend == Trend::None) {
    if (n_vars != 1) throw std::invalid_argument("mackinnon_crit: None supports n_vars == 1");
    tab = kTauNc[0];
  } else if (trend == Trend::Constant) {
    if (n_vars < 1 || n_vars > 6) throw std::invalid_argument("mackinnon_crit: Constant supports 1..6");
    tab = kTauC[n_vars - 1];
  } else {
    if (n_vars < 1 || n_vars > 6) throw std::invalid_argument("mackinnon_crit: ConstantTrend supports 1..6");
    tab = kTauCt[n_vars - 1];
  }
  return {crit_value(tab[0], T), crit_value(tab[1], T), crit_value(tab[2], T)};
}

double mackinnon_pvalue(double tau, Trend trend, int n_vars) {
  const PTable* t = nullptr;
  if (trend == Trend::None) {
    if (n_vars != 1) throw std::invalid_argument("mackinnon_pvalue: None supports n_vars == 1");
    t = &kPNc[0];
  } else {
    if (n_vars < 1 || n_vars > 6) throw std::invalid_argument("mackinnon_pvalue: supports 1..6");
    t = trend == Trend::Constant ? &kPC[n_vars - 1] : &kPCt[n_vars - 1];
  }
  if (tau > t->tau_max) return 1.0;
  if (tau < t->tau_min) return 0.0;
  double z;
  if (tau <= t->tau_star || !t->has_large) {
    z = t->small[0] + tau * (t->small[1] + tau * t->small[2]);
  } else {
    z = t->large[0] + tau * (t->large[1] + tau * (t->large[2] + tau * t->large[3]));
  }
  return math::norm_cdf(z);
}

int schwert_max_lags(std::size_t n) {
  return static_cast<int>(std::ceil(12.0 * std::pow(static_cast<double>(n) / 100.0, 0.25)));
}

ADFResult adf_test(const Vector& y, Trend trend, int max_lags, LagSelection selection) {
  const std::size_t n = y.size();
  if (n < 10) throw std::invalid_argument("adf_test: series too short");
  const int ntrend = trend == Trend::None ? 0 : (trend == Trend::Constant ? 1 : 2);
  if (max_lags < 0) max_lags = schwert_max_lags(n);
  max_lags = std::max(0, std::min(max_lags, static_cast<int>(n) / 2 - ntrend - 2));

  Vector dy(n - 1);
  for (std::size_t i = 0; i + 1 < n; ++i) dy[i] = y[i + 1] - y[i];

  int best = max_lags;
  if (selection != LagSelection::Fixed) {
    double best_ic = std::numeric_limits<double>::infinity();
    const auto start = static_cast<std::size_t>(max_lags);
    for (int p = 0; p <= max_lags; ++p) {
      const Design d = adf_design(y, dy, p, start, trend);
      const OLSResult fit = ols(d.X, d.y);
      const double ic = selection == LagSelection::AIC ? fit.aic : fit.bic;
      if (ic < best_ic - 1e-12) {
        best_ic = ic;
        best = p;
      }
    }
  }
  const Design d = adf_design(y, dy, best, static_cast<std::size_t>(best), trend);
  const OLSResult fit = ols(d.X, d.y);
  ADFResult r;
  r.gamma = fit.beta[0];
  r.stat = fit.tstat[0];
  r.lags = best;
  r.nobs = d.y.size();
  r.pvalue = mackinnon_pvalue(r.stat, trend, 1);
  r.crit = mackinnon_crit(trend, 1, r.nobs);
  return r;
}

EngleGrangerResult engle_granger(const Vector& y, const std::vector<Vector>& x, int max_lags,
                                 LagSelection selection) {
  if (x.empty()) throw std::invalid_argument("engle_granger: need at least one regressor");
  const Matrix X = add_constant(from_columns(x));
  const OLSResult coint = ols(X, y);
  EngleGrangerResult r;
  r.coint_vector = coint.beta;
  r.resid = coint.resid;
  const ADFResult adf = adf_test(coint.resid, Trend::None, max_lags, selection);
  const int nv = static_cast<int>(x.size()) + 1;
  r.stat = adf.stat;
  r.lags = adf.lags;
  r.pvalue = mackinnon_pvalue(adf.stat, Trend::Constant, nv);
  r.crit = mackinnon_crit(Trend::Constant, nv, y.size() - 1);  // statsmodels convention
  return r;
}

int JohansenResult::rank_trace(double level) const {
  for (std::size_t r = 0; r < trace_stat.size(); ++r)
    if (trace_stat[r] < pick(trace_crit[r], level)) return static_cast<int>(r);
  return static_cast<int>(trace_stat.size());
}

int JohansenResult::rank_max(double level) const {
  for (std::size_t r = 0; r < max_stat.size(); ++r)
    if (max_stat[r] < pick(max_crit[r], level)) return static_cast<int>(r);
  return static_cast<int>(max_stat.size());
}

JohansenResult johansen(const std::vector<Vector>& series, int k_ar_diff) {
  const std::size_t n = series.size();
  if (n < 1 || n > 6) throw std::invalid_argument("johansen: supports 1..6 series");
  if (k_ar_diff < 0) throw std::invalid_argument("johansen: k_ar_diff must be >= 0");
  const std::size_t T0 = series[0].size();
  const auto k = static_cast<std::size_t>(k_ar_diff);
  if (T0 < k + 10 + n) throw std::invalid_argument("johansen: series too short");
  for (const auto& s : series)
    if (s.size() != T0) throw std::invalid_argument("johansen: series length mismatch");

  const std::size_t T = T0 - 1 - k;
  Matrix DY(T, n), LY(T, n), Z(T, 1 + n * k);
  for (std::size_t r = 0; r < T; ++r) {
    const std::size_t t = r + k + 1;  // index into levels; dY_t = Y_t - Y_{t-1}
    Z(r, 0) = 1.0;
    for (std::size_t j = 0; j < n; ++j) {
      DY(r, j) = series[j][t] - series[j][t - 1];
      LY(r, j) = series[j][t - 1];
      for (std::size_t l = 1; l <= k; ++l) Z(r, 1 + (l - 1) * n + j) = series[j][t - l] - series[j][t - l - 1];
    }
  }
  const Matrix R0 = residualize(DY, Z);
  const Matrix R1 = residualize(LY, Z);
  const double dT = static_cast<double>(T);
  const Matrix S00 = (R0.transpose() * R0) * (1.0 / dT);
  const Matrix S11 = (R1.transpose() * R1) * (1.0 / dT);
  const Matrix S01 = (R0.transpose() * R1) * (1.0 / dT);
  const Matrix M = S01.transpose() * math::inverse(S00) * S01;
  const auto L = math::cholesky(S11);
  if (!L) throw std::runtime_error("johansen: S11 not positive definite");
  const Matrix Linv = math::inverse(*L);
  Matrix A = Linv * M * Linv.transpose();
  for (std::size_t i = 0; i < n; ++i)  // symmetrise against round-off
    for (std::size_t j = i + 1; j < n; ++j) A(i, j) = A(j, i) = 0.5 * (A(i, j) + A(j, i));
  const math::EigenSym es = math::eigen_sym(A);

  JohansenResult res;
  res.nobs = T;
  res.eigenvalues = es.values;
  for (auto& l : res.eigenvalues) l = std::clamp(l, 0.0, 1.0 - 1e-15);
  res.eigenvectors = Linv.transpose() * es.vectors;
  res.trace_stat.assign(n, 0.0);
  res.max_stat.assign(n, 0.0);
  for (std::size_t r = 0; r < n; ++r) {
    res.max_stat[r] = -dT * std::log(1.0 - res.eigenvalues[r]);
    for (std::size_t i = r; i < n; ++i) res.trace_stat[r] -= dT * std::log(1.0 - res.eigenvalues[i]);
    const std::size_t row = n - r - 1;
    res.trace_crit.push_back({kJohTrace[row][2], kJohTrace[row][1], kJohTrace[row][0]});
    res.max_crit.push_back({kJohMax[row][2], kJohMax[row][1], kJohMax[row][0]});
  }
  return res;
}

}  // namespace qm::stats
