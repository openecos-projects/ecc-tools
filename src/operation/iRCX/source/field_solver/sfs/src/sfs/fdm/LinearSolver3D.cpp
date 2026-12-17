#include "LinearSolver3D.hpp"

#include <Eigen/IterativeLinearSolvers>
#include <Eigen/SparseCholesky>
#include <cmath>

namespace sfs::fdm {

Eigen::VectorXd solve_spd_system_3d(const Eigen::SparseMatrix<double>& lower,
                                    const Eigen::VectorXd& rhs,
                                    const FDM3DConfig& config,
                                    SolveStats& stats) {
  const double rhs_norm = rhs.norm();
  if (rhs_norm == 0.0) {
    return Eigen::VectorXd::Zero(rhs.size());
  }

  using Matrix = Eigen::SparseMatrix<double>;
  Eigen::VectorXd u;
  if (config.linear_solver == LinearSolver3D::EIGEN_LDLT) {
    Eigen::SimplicialLDLT<Matrix> ldlt(lower);
    if (ldlt.info() != Eigen::Success) {
      throw_status_error(Status::error(ErrorCode::NumericalBreakdown,
                                       "sfs::fdm: 3D LDLT factorization failed"));
    }
    u = ldlt.solve(rhs);
    stats.iterations = 1;
  } else {
    auto solve_cg = [&](auto& cg) {
      cg.setTolerance(config.rtol);
      cg.setMaxIterations(config.max_iters);
      u = cg.solve(rhs);
      stats.iterations = static_cast<std::size_t>(cg.iterations());
    };
    // Keep adjacent X nodes together in the triangular solves. IC already limits fill;
    // unlike direct LDLT it does not need a fill-reducing permutation here.
    using GridIC = Eigen::IncompleteCholesky<double, Eigen::Lower, Eigen::NaturalOrdering<int>>;
    Eigen::ConjugateGradient<Matrix, Eigen::Lower, GridIC> iccg(lower);
    if (iccg.info() == Eigen::Success) {
      solve_cg(iccg);
    } else {
      // Fall back only on a failed factorization, not after spending the iteration budget.
      stats.warning_flags |= SolveWarning::kFallbackPreconditioner;
      Eigen::ConjugateGradient<Matrix, Eigen::Lower> diagonal_cg(lower);
      solve_cg(diagonal_cg);
    }
  }

  // Compare both backends using the true residual, not CG's recursive estimate.
  stats.achieved_error = (rhs - lower.selfadjointView<Eigen::Lower>() * u).norm() / rhs_norm;
  if (!std::isfinite(stats.achieved_error)) {
    throw_status_error(Status::error(ErrorCode::NumericalBreakdown,
                                     "sfs::fdm: non-finite 3D potential residual"));
  }
  stats.converged = stats.achieved_error <= config.rtol;
  if (!stats.converged && config.linear_solver != LinearSolver3D::EIGEN_LDLT &&
      stats.iterations >= static_cast<std::size_t>(config.max_iters)) {
    stats.warning_flags |= SolveWarning::kMaxItersReached;
  }
  return u;
}

}  // namespace sfs::fdm
