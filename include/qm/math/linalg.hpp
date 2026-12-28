#pragma once
// Compact dense linear algebra for research workloads (n up to a few hundred).
// Row-major storage; all routines are deterministic and allocation-explicit.

#include <cstddef>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <vector>

namespace qm::math {

using Vector = std::vector<double>;

class Matrix {
 public:
  Matrix() = default;
  Matrix(std::size_t rows, std::size_t cols, double value = 0.0)
      : r_(rows), c_(cols), d_(rows * cols, value) {}
  Matrix(std::initializer_list<std::initializer_list<double>> rows);

  static Matrix identity(std::size_t n);
  static Matrix diag(const Vector& v);

  std::size_t rows() const noexcept { return r_; }
  std::size_t cols() const noexcept { return c_; }
  bool square() const noexcept { return r_ == c_; }

  double& operator()(std::size_t i, std::size_t j) noexcept { return d_[i * c_ + j]; }
  double operator()(std::size_t i, std::size_t j) const noexcept { return d_[i * c_ + j]; }

  double* row(std::size_t i) noexcept { return d_.data() + i * c_; }
  const double* row(std::size_t i) const noexcept { return d_.data() + i * c_; }
  double* data() noexcept { return d_.data(); }
  const double* data() const noexcept { return d_.data(); }

  Vector col(std::size_t j) const;
  Vector diagonal() const;
  Matrix transpose() const;

  Matrix& operator+=(const Matrix& o);
  Matrix& operator-=(const Matrix& o);
  Matrix& operator*=(double s);

 private:
  std::size_t r_ = 0, c_ = 0;
  std::vector<double> d_;
};

Matrix operator+(Matrix a, const Matrix& b);
Matrix operator-(Matrix a, const Matrix& b);
Matrix operator*(Matrix a, double s);
Matrix operator*(double s, Matrix a);
Matrix operator*(const Matrix& a, const Matrix& b);
Vector operator*(const Matrix& a, const Vector& x);

double dot(const Vector& a, const Vector& b);
double norm2(const Vector& a);
Vector axpy(double alpha, const Vector& x, const Vector& y);  // alpha*x + y

/// Lower-triangular Cholesky factor L with A = L L^T, or nullopt if A is not SPD.
std::optional<Matrix> cholesky(const Matrix& a);
/// Solve (L L^T) x = b given the Cholesky factor.
Vector cholesky_solve(const Matrix& L, const Vector& b);

/// LU decomposition with partial pivoting; throws std::runtime_error if singular.
struct LU {
  Matrix lu;
  std::vector<std::size_t> perm;
  int sign = 1;
  Vector solve(const Vector& b) const;
  double determinant() const;
};
LU lu_decompose(const Matrix& a);
Vector solve(const Matrix& a, const Vector& b);
Matrix inverse(const Matrix& a);

/// Eigen-decomposition of a symmetric matrix (cyclic Jacobi). Eigenvalues sorted
/// descending; eigenvectors are the columns of `vectors`.
struct EigenSym {
  Vector values;
  Matrix vectors;
};
EigenSym eigen_sym(const Matrix& a, double tol = 1e-14, int max_sweeps = 100);

/// Least squares min ||X b - y|| via Householder QR (numerically stable).
Vector lstsq(const Matrix& X, const Vector& y);

/// Nearest correlation-like SPD repair: clip eigenvalues below `floor`.
Matrix make_spd(const Matrix& a, double floor = 1e-10);

}  // namespace qm::math
