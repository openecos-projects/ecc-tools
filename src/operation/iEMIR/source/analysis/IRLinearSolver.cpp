// SPDX-License-Identifier: MulanPSL-2.0
#include "IRLinearSolver.hpp"

#include <Eigen/IterativeLinearSolvers>
#include <Eigen/OrderingMethods>
#include <Eigen/SparseCholesky>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace iemir {
namespace {
using Matrix = IRLinearSolver::Matrix;
using Points = IRLinearSolver::Points;
using Permutation = Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, int>;
using Clock = std::chrono::steady_clock;

double elapsed(Clock::time_point start)
{
  return std::chrono::duration<double>(Clock::now() - start).count();
}

bool samePattern(const Matrix& a, const Matrix& b)
{
  return a.rows() == b.rows() && a.cols() == b.cols() && a.nonZeros() == b.nonZeros()
         && std::equal(a.outerIndexPtr(), a.outerIndexPtr() + a.outerSize() + 1, b.outerIndexPtr())
         && std::equal(a.innerIndexPtr(), a.innerIndexPtr() + a.nonZeros(), b.innerIndexPtr());
}

// A symmetric diagonally dominant conductance matrix is SPD when every
// connected component has a strictly dominant (grounded) row.
bool certifiedConductance(const Matrix& matrix)
{
  std::vector<bool> anchored(matrix.rows(), false), visited(matrix.rows(), false);
  for (int col = 0; col < matrix.outerSize(); ++col) {
    long double off_diagonal = 0;
    for (Matrix::InnerIterator it(matrix, col); it; ++it) {
      if (it.row() == col) {
        continue;
      }
      if (it.value() > 0) {
        return false;
      }
      off_diagonal -= static_cast<long double>(it.value());
    }
    const long double margin = static_cast<long double>(matrix.coeff(col, col)) - off_diagonal;
    if (margin < 0) {
      return false;
    }
    anchored[col] = margin > 0;
  }
  std::vector<int> pending;
  for (int root = 0; root < matrix.rows(); ++root) {
    if (visited[root]) {
      continue;
    }
    bool grounded = false;
    pending.push_back(root);
    visited[root] = true;
    while (!pending.empty()) {
      const int node = pending.back();
      pending.pop_back();
      grounded = grounded || anchored[node];
      for (Matrix::InnerIterator it(matrix, node); it; ++it) {
        if (it.value() != 0 && !visited[it.row()]) {
          visited[it.row()] = true;
          pending.push_back(it.row());
        }
      }
    }
    if (!grounded) {
      return false;
    }
  }
  return true;
}

class SeparatorOrdering
{
 public:
  SeparatorOrdering(const Matrix& matrix, const Points& points, int leaf_size, IRSolverStats& stats)
      : _matrix(matrix), _points(points), _leaf_size(leaf_size), _stats(stats), _side(matrix.rows(), -1), _local(matrix.rows(), -1)
  {
  }

  Permutation build()
  {
    std::vector<int> nodes(_matrix.rows());
    std::iota(nodes.begin(), nodes.end(), 0);
    _stats.partition_count = _stats.partition_depth = 0;
    divide(std::move(nodes), 0);
    Permutation p(_matrix.rows());
    for (int i = 0; i < static_cast<int>(_order.size()); ++i) {
      p.indices()[_order[i]] = i;
    }
    return p;
  }

 private:
  void leaf(const std::vector<int>& nodes)
  {
    if (nodes.empty()) {
      return;
    }
    for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
      _local[nodes[i]] = i;
    }
    std::vector<Eigen::Triplet<double>> triplets;
    for (int col : nodes) {
      for (Matrix::InnerIterator it(_matrix, col); it; ++it) {
        if (_local[it.row()] >= 0) {
          triplets.emplace_back(_local[it.row()], _local[col], it.value());
        }
      }
    }
    Matrix sub(nodes.size(), nodes.size());
    sub.setFromTriplets(triplets.begin(), triplets.end());
    Permutation inverse;
    Eigen::AMDOrdering<int>{}(sub, inverse);
    for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
      _order.push_back(nodes[inverse.indices()[i]]);
    }
    for (int node : nodes) {
      _local[node] = -1;
    }
  }

  void divide(std::vector<int> nodes, int depth)
  {
    _stats.partition_depth = std::max(_stats.partition_depth, depth);
    if (static_cast<int>(nodes.size()) <= _leaf_size || _points.empty()) {
      leaf(nodes);
      return;
    }
    auto low = _points[nodes.front()];
    auto high = low;
    for (int node : nodes) {
      for (int axis = 0; axis < 2; ++axis) {
        low[axis] = std::min(low[axis], _points[node][axis]);
        high[axis] = std::max(high[axis], _points[node][axis]);
      }
    }
    const int axis = high[0] - low[0] >= high[1] - low[1] ? 0 : 1;
    if (high[axis] == low[axis]) {
      leaf(nodes);
      return;
    }
    std::sort(nodes.begin(), nodes.end(), [&](int a, int b) {
      return _points[a][axis] != _points[b][axis] ? _points[a][axis] < _points[b][axis] : a < b;
    });
    const int half = static_cast<int>(nodes.size()) / 2;
    for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
      _side[nodes[i]] = i < half ? 0 : 1;
    }
    std::vector<int> left;
    std::vector<int> right(nodes.begin() + half, nodes.end());
    std::vector<int> separator;
    for (int i = 0; i < half; ++i) {
      const int node = nodes[i];
      bool boundary = false;
      for (Matrix::InnerIterator it(_matrix, node); it; ++it) {
        if (it.value() != 0 && _side[it.row()] == 1) {
          boundary = true;
          break;
        }
      }
      (boundary ? separator : left).push_back(node);
    }
    for (int node : nodes) {
      _side[node] = -1;
    }
    if (left.empty() || separator.size() > nodes.size() / 3) {
      leaf(nodes);
      return;
    }
    ++_stats.partition_count;
    divide(std::move(left), depth + 1);
    divide(std::move(right), depth + 1);
    leaf(separator);
  }

  const Matrix& _matrix;
  const Points& _points;
  int _leaf_size;
  IRSolverStats& _stats;
  std::vector<int> _side;
  std::vector<int> _local;
  std::vector<int> _order;
};

}  // namespace

struct IRLinearSolver::Impl
{
  Matrix matrix;
  Matrix permuted;
  Points points;
  IRSolverOptions options;
  IRSolverStats stats;
  Permutation permutation;
  Eigen::SimplicialLDLT<Matrix, Eigen::Lower, Eigen::NaturalOrdering<int>> direct;
  Eigen::ConjugateGradient<Matrix, Eigen::Lower | Eigen::Upper, Eigen::IncompleteCholesky<double>> cg;
  Eigen::VectorXd last;
  bool ready = false;
  bool direct_symbolic = false;
  bool cg_symbolic = false;
  bool direct_ready = false;
  bool force_direct = false;
  bool prepared_since_solve = false;

  void prepareDirect()
  {
    if (direct_ready) {
      return;
    }
    if (!direct_symbolic) {
      permutation = SeparatorOrdering(matrix, points, options.leaf_size, stats).build();
    }
    permuted = permutation * matrix * permutation.transpose();
    permuted.makeCompressed();
    if (!direct_symbolic) {
      direct.analyzePattern(permuted);
      direct_symbolic = true;
      ++stats.symbolic_preparations;
    }
    direct.factorize(permuted);
    ++stats.numeric_preparations;
    if (direct.info() != Eigen::Success || !direct.vectorD().allFinite() || (direct.vectorD().array() <= 0).any()) {
      throw std::runtime_error("IR operator is singular, indefinite, or failed sparse LDLT factorization");
    }
    direct_ready = true;
  }

  Eigen::VectorXd directSolve(const Eigen::VectorXd& b)
  {
    const Eigen::VectorXd permuted_rhs = permutation * b;
    const Eigen::VectorXd result = direct.solve(permuted_rhs);
    if (direct.info() != Eigen::Success) {
      throw std::runtime_error("IR sparse LDLT solve failed");
    }
    return permutation.transpose() * result;
  }

  bool acceptable(const Eigen::VectorXd& x, const Eigen::VectorXd& b, double rhs_norm)
  {
    if (!x.allFinite()) {
      return false;
    }
    const Eigen::VectorXd residual = matrix * x - b;
    const double norm = residual.stableNorm();
    stats.l2_residual = norm;
    stats.residual_sum = residual.sum();
    stats.relative_residual = norm / std::max(rhs_norm, 1.e-300);
    stats.max_abs_residual = residual.size() ? residual.cwiseAbs().maxCoeff() : 0.0;
    return residual.allFinite() && std::isfinite(norm)
           && norm <= options.absolute_tolerance + options.relative_tolerance * rhs_norm;
  }
};

IRLinearSolver::IRLinearSolver() : _impl(std::make_unique<Impl>()) {}
IRLinearSolver::~IRLinearSolver() = default;

const IRSolverStats& IRLinearSolver::stats() const
{
  return _impl->stats;
}

void IRLinearSolver::validateOptions(const IRSolverOptions& options)
{
  if (options.method != SolverMethod::kHierarchical && options.method != SolverMethod::kIccg) {
    throw std::invalid_argument("IR solver must be hierarchical or iccg");
  }
  if (!std::isfinite(options.relative_tolerance) || options.relative_tolerance <= 0.0 || options.relative_tolerance >= 1.0
      || !std::isfinite(options.absolute_tolerance) || options.absolute_tolerance < 0.0
      || options.max_iterations < 1 || options.leaf_size < 2) {
    throw std::invalid_argument("Invalid IR solver tolerance, iteration limit, or partition size");
  }
}

void IRLinearSolver::prepare(const Matrix& input, const Points& points, const IRSolverOptions& options)
{
  const auto start = Clock::now();
  auto& s = *_impl;
  const bool was_ready = s.ready;
  s.prepared_since_solve = true;
  s.ready = false;  // A failed preparation must not leave a stale usable operator.
  validateOptions(options);
  if (input.rows() != input.cols()) {
    throw std::invalid_argument("IR operator must be square");
  }
  if (!points.empty() && points.size() != static_cast<std::size_t>(input.rows())) {
    throw std::invalid_argument("IR coordinate count mismatch");
  }
  for (const auto& point : points) {
    if (!std::isfinite(point[0]) || !std::isfinite(point[1])) {
      throw std::invalid_argument("Nonfinite IR coordinates");
    }
  }
  Matrix matrix = input;
  matrix.makeCompressed();
  for (int col = 0; col < matrix.outerSize(); ++col) {
    if (!std::isfinite(matrix.coeff(col, col)) || matrix.coeff(col, col) <= 0.0) {
      throw std::invalid_argument("IR operator requires a positive finite diagonal");
    }
    for (Matrix::InnerIterator it(matrix, col); it; ++it) {
      if (!std::isfinite(it.value())) {
        throw std::invalid_argument("Nonfinite IR conductance");
      }
      const double other = matrix.coeff(col, it.row());
      if (std::abs(it.value() - other) > 1.e-13 * std::max(std::abs(it.value()), std::abs(other))) {
        throw std::invalid_argument("IR operator must be fully stored and symmetric");
      }
    }
  }
  const bool same_structure = was_ready && options == s.options && points == s.points && samePattern(matrix, s.matrix);
  const bool identical = same_structure && std::equal(matrix.valuePtr(), matrix.valuePtr() + matrix.nonZeros(), s.matrix.valuePtr());
  s.stats.reused_matrix = identical;
  s.stats.reused_symbolic = same_structure;
  if (identical) {
    s.ready = true;
    s.stats.prepare_seconds = elapsed(start);
    return;
  }
  if (!same_structure) {
    s.direct_symbolic = false;
    s.cg_symbolic = false;
    s.last.resize(0);
    s.stats.partition_count = 0;
    s.stats.partition_depth = 0;
  }
  s.matrix = std::move(matrix);
  s.points = points;
  s.options = options;
  s.direct_ready = false;
  s.force_direct = false;
  s.stats.fallback = false;
  s.stats.method = std::string(solverMethodName(options.method));
  if (s.matrix.rows() > 0) {
    if (options.method == SolverMethod::kIccg) {
      if (!certifiedConductance(s.matrix)) {
        s.prepareDirect();
      }
      s.cg.setTolerance(options.relative_tolerance);
      s.cg.setMaxIterations(options.max_iterations);
      if (!s.cg_symbolic) {
        s.cg.analyzePattern(s.matrix);
        s.cg_symbolic = true;
        ++s.stats.symbolic_preparations;
      }
      s.cg.factorize(s.matrix);
      ++s.stats.numeric_preparations;
      if (s.cg.info() != Eigen::Success) {
        s.force_direct = true;
        s.stats.fallback = true;
        s.prepareDirect();
      }
    } else {
      s.prepareDirect();
    }
  }
  s.ready = true;
  s.stats.prepare_seconds = elapsed(start);
}

Eigen::VectorXd IRLinearSolver::solve(const Eigen::VectorXd& rhs, const Eigen::VectorXd* initial_guess)
{
  const auto start = Clock::now();
  auto& s = *_impl;
  if (!s.ready) {
    throw std::logic_error("IR solver is not prepared");
  }
  if (rhs.size() != s.matrix.rows() || !rhs.allFinite()) {
    throw std::invalid_argument("Invalid IR current vector");
  }
  if (initial_guess != nullptr && (initial_guess->size() != rhs.size() || !initial_guess->allFinite())) {
    throw std::invalid_argument("Invalid IR voltage initial guess");
  }
  if (!s.prepared_since_solve) {
    s.stats.reused_matrix = true;
    s.stats.reused_symbolic = true;
    s.stats.prepare_seconds = 0.0;
  }
  s.prepared_since_solve = false;
  double fallback_seconds = 0.0;
  auto fallback = [&] {
    s.force_direct = true;
    s.stats.fallback = true;
    if (!s.direct_ready) {
      const auto begin = Clock::now();
      s.stats.reused_matrix = false;
      s.stats.reused_symbolic = s.direct_symbolic;
      s.prepareDirect();
      fallback_seconds = elapsed(begin);
      s.stats.prepare_seconds += fallback_seconds;
    }
    s.stats.method = "hierarchical";
  };
  s.stats.iterations = 0;
  s.stats.method = s.force_direct ? "hierarchical" : std::string(solverMethodName(s.options.method));
  const double rhs_norm = rhs.stableNorm();
  bool ok = false;
  Eigen::VectorXd x;
  if (rhs.size() == 0 || rhs.isZero(0)) {
    x = Eigen::VectorXd::Zero(rhs.size());
    ok = s.acceptable(x, rhs, rhs_norm);
  } else if (s.options.method == SolverMethod::kIccg && !s.force_direct) {
    const Eigen::VectorXd guess = initial_guess != nullptr ? *initial_guess
                                  : (s.last.size() == rhs.size() ? s.last : Eigen::VectorXd::Zero(rhs.size()));
    x = s.cg.solveWithGuess(rhs, guess);
    s.stats.iterations = static_cast<int>(s.cg.iterations());
    ok = s.cg.info() == Eigen::Success && s.acceptable(x, rhs, rhs_norm);
    if (!ok) {
      fallback();
      x = s.directSolve(rhs);
      ok = s.acceptable(x, rhs, rhs_norm);
    }
  } else {
    x = s.directSolve(rhs);
    ok = s.acceptable(x, rhs, rhs_norm);
  }
  for (int refinement = 0; !ok && refinement < 3; ++refinement) {
    if (s.options.method == SolverMethod::kIccg && !s.force_direct) {
      fallback();
    }
    const Eigen::VectorXd residual = rhs - s.matrix * x;
    x += s.directSolve(residual);
    ok = s.acceptable(x, rhs, rhs_norm);
  }
  if (!ok) {
    throw std::runtime_error("IR solve failed true-residual validation");
  }
  s.last = x;
  ++s.stats.solves;
  s.stats.solve_seconds = elapsed(start) - fallback_seconds;
  return x;
}

}  // namespace iemir
