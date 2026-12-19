// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <Eigen/SparseCore>
#include <array>
#include <memory>
#include <vector>

#include "AnalysisResults.hpp"
#include "EMIRConfig.hpp"

namespace iemir {

struct IRSolverOptions
{
  SolverMethod method = SolverMethod::kHierarchical;
  double relative_tolerance = 1.e-10;
  double absolute_tolerance = 1.e-14;
  int max_iterations = 2000;
  int leaf_size = 256;
  bool operator==(const IRSolverOptions&) const = default;
};

// Owns the effective SPD operator and its preparation. Call prepare when the
// network/operator changes; call solve for each current vector or time step.
// Same-pattern numeric changes reuse symbolic work; identical operators reuse
// all factors. Instances are independent, not thread-safe for concurrent calls.
class IRLinearSolver
{
 public:
  using Matrix = Eigen::SparseMatrix<double>;
  using Points = std::vector<std::array<double, 2>>;

  IRLinearSolver();
  ~IRLinearSolver();
  IRLinearSolver(const IRLinearSolver&) = delete;
  IRLinearSolver& operator=(const IRLinearSolver&) = delete;

  void prepare(const Matrix& matrix, const Points& points = {}, const IRSolverOptions& options = {});
  Eigen::VectorXd solve(const Eigen::VectorXd& rhs, const Eigen::VectorXd* initial_guess = nullptr);
  const IRSolverStats& stats() const;
  static void validateOptions(const IRSolverOptions& options);

 private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

}  // namespace iemir
