#pragma once
// Root finding and unconstrained / box-constrained optimisation.

#include <functional>
#include <limits>

#include "qm/math/linalg.hpp"

namespace qm::math {

using ScalarFn = std::function<double(double)>;
using ObjectiveFn = std::function<double(const Vector&)>;
using ResidualFn = std::function<Vector(const Vector&)>;

/// Brent's method (inverse quadratic interpolation + bisection safeguard).
/// Requires f(a) and f(b) of opposite sign. Throws std::domain_error otherwise.
double brent_root(const ScalarFn& f, double a, double b, double tol = 1e-12, int max_iter = 200);

/// Safeguarded Newton: falls back to bisection when a step leaves [lo, hi].
double newton_bracketed(const ScalarFn& f, const ScalarFn& df, double x0, double lo, double hi,
                        double tol = 1e-12, int max_iter = 100);

/// Golden-section search for the minimum of a unimodal function on [a, b].
double golden_section_min(const ScalarFn& f, double a, double b, double tol = 1e-10);

struct OptResult {
  Vector x;
  double fx = std::numeric_limits<double>::quiet_NaN();
  int iterations = 0;
  bool converged = false;
};

/// Nelder-Mead simplex (adaptive coefficients of Gao & Han 2012 for n > 2).
OptResult nelder_mead(const ObjectiveFn& f, const Vector& x0, double step = 0.1,
                      double tol = 1e-10, int max_iter = 5000);

struct LMOptions {
  Vector lower;           // optional box constraints (empty = unbounded)
  Vector upper;
  double ftol = 1e-14;    // relative reduction in sum of squares
  double xtol = 1e-12;    // relative step size
  double gtol = 1e-12;    // gradient infinity-norm
  int max_iter = 500;
  double fd_step = 1e-7;  // relative finite-difference step for the Jacobian
};

/// Levenberg-Marquardt for nonlinear least squares min 0.5*||r(x)||^2 with
/// Nielsen's damping update and projection onto optional box constraints.
/// `fx` in the result is the sum of squared residuals.
OptResult levenberg_marquardt(const ResidualFn& r, const Vector& x0, const LMOptions& opt = {});

/// Forward-difference Jacobian of a residual function.
Matrix numerical_jacobian(const ResidualFn& r, const Vector& x, const Vector& rx, double rel_step);

}  // namespace qm::math
