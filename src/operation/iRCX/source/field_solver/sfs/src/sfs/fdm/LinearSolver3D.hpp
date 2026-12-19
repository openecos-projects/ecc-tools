#pragma once

#include <Eigen/SparseCore>

#include "sfs/core/Result.hpp"
#include "sfs/fdm/FDMConfig.hpp"

namespace sfs::fdm {

// Only the lower triangle of the symmetric seven-point operator is stored.
Eigen::VectorXd solve_spd_system_3d(const Eigen::SparseMatrix<double>& lower,
                                    const Eigen::VectorXd& rhs,
                                    const FDM3DConfig& config,
                                    SolveStats& stats);

}  // namespace sfs::fdm
