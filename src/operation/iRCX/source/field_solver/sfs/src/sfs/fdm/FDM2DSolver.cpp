#include "sfs/fdm/FDM2DSolver.hpp"

#include <Eigen/Sparse>
#include <Eigen/SparseCholesky>
#include <algorithm>
#include <chrono>
#include <limits>

#include "TensorGrid.hpp"

namespace sfs::fdm {

FDM2DSolver::FDM2DSolver(const FDM2DConfig& config) : _config(config) {
  _config.validate();
}

FDM2DSolver::FDM2DSolver(const ParamTable& table) {
  _config.set_config(table);
}

void FDM2DSolver::set_config(const FDM2DConfig& config) {
  config.validate();
  _config = config;
}

double FDM2DSolver::compute_open_padding_xy(double z_span) const noexcept {
  if (_config.grid.open_padding_xy <= 0.0) {
    return 0.0;
  }
  return std::max(_config.grid.open_padding_xy, 3.0 * z_span);
}

SolveResult FDM2DSolver::solve(const Scene2D& scene, int master_id) const {
  using Clock = std::chrono::steady_clock;
  const auto t_start = Clock::now();

  ensure_ok(check_support(scene));
  _config.validate();

  const int n_cond = static_cast<int>(scene.conductors.size());
  if (master_id < 0 || master_id >= n_cond) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::fdm::FDM2DSolver::solve(): master_id out of range"));
  }

  const DomainBoundary2D& bnd = scene.boundary;

  std::vector<double> x_anchors;
  std::vector<double> z_anchors;

  double min_xl = std::numeric_limits<double>::infinity();
  double max_xr = -std::numeric_limits<double>::infinity();
  double min_cond_zl = std::numeric_limits<double>::infinity();
  double max_cond_zr = -std::numeric_limits<double>::infinity();

  for (const Conductor2D& cond : scene.conductors) {
    for (const Box2D& b : cond.blocks) {
      x_anchors.push_back(b.xl);
      x_anchors.push_back(b.xr);
      z_anchors.push_back(b.zl);
      z_anchors.push_back(b.zr);

      min_xl = std::min(min_xl, b.xl);
      max_xr = std::max(max_xr, b.xr);
      min_cond_zl = std::min(min_cond_zl, b.zl);
      max_cond_zr = std::max(max_cond_zr, b.zr);
    }
  }
  for (const Box2D& g : scene.ground_shields) {
    x_anchors.push_back(g.xl);
    x_anchors.push_back(g.xr);
    z_anchors.push_back(g.zl);
    z_anchors.push_back(g.zr);

    min_xl = std::min(min_xl, g.xl);
    max_xr = std::max(max_xr, g.xr);
    min_cond_zl = std::min(min_cond_zl, g.zl);
    max_cond_zr = std::max(max_cond_zr, g.zr);
  }

  double min_diel_z0 = std::numeric_limits<double>::infinity();
  double max_diel_z1 = -std::numeric_limits<double>::infinity();
  for (const DielectricLayer& layer : scene.dielectric_layers) {
    z_anchors.push_back(layer.z0);
    z_anchors.push_back(layer.z1);
    min_diel_z0 = std::min(min_diel_z0, layer.z0);
    max_diel_z1 = std::max(max_diel_z1, layer.z1);
  }

  if (bnd.explicit_domain.has_value()) {
    const Box2D& dom = *bnd.explicit_domain;
    x_anchors.push_back(dom.xl);
    x_anchors.push_back(dom.xr);
    z_anchors.push_back(dom.zl);
    z_anchors.push_back(dom.zr);
    min_xl = std::min(min_xl, dom.xl);
    max_xr = std::max(max_xr, dom.xr);
    min_diel_z0 = std::min(min_diel_z0, dom.zl);
    max_diel_z1 = std::max(max_diel_z1, dom.zr);
    min_cond_zl = std::min(min_cond_zl, dom.zl);
    max_cond_zr = std::max(max_cond_zr, dom.zr);
  }

  const double z_base_ref = std::min(min_diel_z0, min_cond_zl);
  const double pad_z = _config.grid.open_padding_z;

  if (bnd.zr == BoundaryMode::Open && pad_z > 0.0 && max_diel_z1 < max_cond_zr + pad_z) {
    z_anchors.push_back(max_cond_zr + pad_z);
  }
  if (bnd.zl == BoundaryMode::Open && pad_z > 0.0 && z_base_ref > min_cond_zl - pad_z) {
    z_anchors.push_back(min_cond_zl - pad_z);
  }

  const double pad_x = compute_open_padding_xy(max_cond_zr - min_diel_z0);
  if (bnd.xl == BoundaryMode::Open && pad_x > 0.0) {
    x_anchors.push_back(min_xl - pad_x);
  }
  if (bnd.xr == BoundaryMode::Open && pad_x > 0.0) {
    x_anchors.push_back(max_xr + pad_x);
  }

  if (bnd.explicit_domain.has_value()) {
    const Box2D& dom = *bnd.explicit_domain;
    auto clip_vec = [](std::vector<double>& v, bool clip_lo, double lo, bool clip_hi, double hi) {
      for (double& c : v) {
        if (clip_lo && c < lo) c = lo;
        if (clip_hi && c > hi) c = hi;
      }
    };
    clip_vec(x_anchors, bnd.xl != BoundaryMode::Open, dom.xl, bnd.xr != BoundaryMode::Open, dom.xr);
    clip_vec(z_anchors, bnd.zl != BoundaryMode::Open, dom.zl, bnd.zr != BoundaryMode::Open, dom.zr);
  }

  const std::vector<double> X = build_axis_1d(x_anchors, _config.grid);
  const std::vector<double> Z = build_axis_1d(z_anchors, _config.grid);
  const int Nx = static_cast<int>(X.size());
  const int Nz = static_cast<int>(Z.size());

  std::vector<double> layer_eps(std::max(0, Nz - 1), 0.0);
  for (int k = 0; k < Nz - 1; ++k) {
    layer_eps[k] =
        lookup_eps_at_z(scene.dielectric_layers, 0.5 * (Z[k] + Z[k + 1]), scene.background_er);
  }

  auto dx_at = [&](int i) -> double { return (i >= 0 && i < Nx - 1) ? (X[i + 1] - X[i]) : 0.0; };
  auto dz_at = [&](int k) -> double { return (k >= 0 && k < Nz - 1) ? (Z[k + 1] - Z[k]) : 0.0; };
  auto eps_at = [&](int i, int k) -> double {
    return (i >= 0 && i < Nx - 1 && k >= 0 && k < Nz - 1) ? layer_eps[k] : 0.0;
  };

  const int total_nodes = Nx * Nz;
  std::vector<int> node_cond(total_nodes, -1);
  std::vector<int> dof_id(total_nodes, -1);
  std::vector<double> fixed_volt(total_nodes, 0.0);

  const double tol = _config.grid.coord_eps;
  auto find_enclosing_conductor = [&](double x, double z) -> int {
    for (int cid = 0; cid < n_cond; ++cid) {
      for (const Box2D& b : scene.conductors[cid].blocks) {
        if (x >= b.xl - tol && x <= b.xr + tol && z >= b.zl - tol && z <= b.zr + tol) {
          return cid;
        }
      }
    }
    return -1;
  };

  auto is_in_ground_shield = [&](double x, double z) -> bool {
    for (const Box2D& g : scene.ground_shields) {
      if (x >= g.xl - tol && x <= g.xr + tol && z >= g.zl - tol && z <= g.zr + tol) {
        return true;
      }
    }
    return false;
  };

  auto is_on_grounded_wall = [&](int i, int k) -> bool {
    return (bnd.zl == BoundaryMode::Grounded && k == 0) ||
           (bnd.zr == BoundaryMode::Grounded && k == Nz - 1) ||
           (bnd.xl == BoundaryMode::Grounded && i == 0) ||
           (bnd.xr == BoundaryMode::Grounded && i == Nx - 1);
  };

  int num_unk = 0;
  for (int k = 0; k < Nz; ++k) {
    for (int i = 0; i < Nx; ++i) {
      const int p = k * Nx + i;
      const int cid = find_enclosing_conductor(X[i], Z[k]);
      if (cid >= 0) {
        node_cond[p] = cid;
        fixed_volt[p] = (cid == master_id) ? 1.0 : 0.0;
      } else if (is_on_grounded_wall(i, k) || is_in_ground_shield(X[i], Z[k])) {
        node_cond[p] = -2;
        fixed_volt[p] = 0.0;
      } else {
        dof_id[p] = num_unk++;
      }
    }
  }

  auto calc_Gx = [&](int i, int k) -> double {
    if (i < 0 || i >= Nx - 1) return 0.0;
    return (eps_at(i, k) * dz_at(k) + eps_at(i, k - 1) * dz_at(k - 1)) / (2.0 * dx_at(i));
  };
  auto calc_Gz = [&](int i, int k) -> double {
    if (k < 0 || k >= Nz - 1) return 0.0;
    return (eps_at(i, k) * dx_at(i) + eps_at(i - 1, k) * dx_at(i - 1)) / (2.0 * dz_at(k));
  };

  struct Neighbor2D {
    int ni;
    int nk;
    double G;
  };

  std::vector<Eigen::Triplet<double>> triplets;
  triplets.reserve(static_cast<std::size_t>(num_unk) * 5);
  Eigen::VectorXd rhs = Eigen::VectorXd::Zero(num_unk);

  for (int k = 0; k < Nz; ++k) {
    for (int i = 0; i < Nx; ++i) {
      const int p = k * Nx + i;
      const int row = dof_id[p];
      if (row < 0) continue;

      const Neighbor2D nbrs[4] = {
          {i + 1, k, calc_Gx(i, k)},
          {i - 1, k, calc_Gx(i - 1, k)},
          {i, k + 1, calc_Gz(i, k)},
          {i, k - 1, calc_Gz(i, k - 1)},
      };

      double diag = 0.0;
      for (const Neighbor2D& nb : nbrs) {
        if (nb.G == 0.0) continue;
        diag += nb.G;
        const int q = nb.nk * Nx + nb.ni;
        if (dof_id[q] >= 0) {
          triplets.emplace_back(row, dof_id[q], -nb.G);
        } else {
          rhs[row] += nb.G * fixed_volt[q];
        }
      }
      triplets.emplace_back(row, row, diag);
    }
  }

  Eigen::SparseMatrix<double> A(num_unk, num_unk);
  A.setFromTriplets(triplets.begin(), triplets.end());
  const auto t_setup_done = Clock::now();

  Eigen::VectorXd u;
  if (num_unk > 0) {
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> solver;
    solver.compute(A);
    if (solver.info() != Eigen::Success) {
      throw_status_error(Status::error(
          ErrorCode::NumericalBreakdown,
          "sfs::fdm::FDM2DSolver::solve(): SimplicialLDLT decomposition failed"));
    }
    u = solver.solve(rhs);
    if (solver.info() != Eigen::Success || !u.allFinite()) {
      throw_status_error(Status::error(
          ErrorCode::NumericalBreakdown,
          "sfs::fdm::FDM2DSolver::solve(): SimplicialLDLT solve failed"));
    }
  }
  const auto t_solve_done = Clock::now();

  std::vector<double> phi(total_nodes, 0.0);
  for (int p = 0; p < total_nodes; ++p) {
    phi[p] = (dof_id[p] >= 0) ? u[dof_id[p]] : fixed_volt[p];
  }

  SolveResult result;
  result.master_id = master_id;
  result.capacitances.assign(static_cast<std::size_t>(n_cond), 0.0);
  result.std_errors.assign(static_cast<std::size_t>(n_cond), 0.0);

  for (int k = 0; k < Nz; ++k) {
    for (int i = 0; i < Nx; ++i) {
      const int p = k * Nx + i;
      const int cid = node_cond[p];
      if (cid < 0) continue;

      const Neighbor2D nbrs[4] = {
          {i + 1, k, calc_Gx(i, k)},
          {i - 1, k, calc_Gx(i - 1, k)},
          {i, k + 1, calc_Gz(i, k)},
          {i, k - 1, calc_Gz(i, k - 1)},
      };

      for (const Neighbor2D& nb : nbrs) {
        if (nb.G == 0.0) continue;
        const int q = nb.nk * Nx + nb.ni;
        if (node_cond[q] != cid) {
          result.capacitances[cid] += nb.G * (phi[p] - phi[q]);
        }
      }
    }
  }

  const auto t_end = Clock::now();
  result.stats.setup_ms = std::chrono::duration<double, std::milli>(t_setup_done - t_start).count();
  result.stats.solve_ms =
      std::chrono::duration<double, std::milli>(t_solve_done - t_setup_done).count();
  result.stats.total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
  result.stats.num_unknowns = static_cast<std::size_t>(num_unk);
  result.stats.iterations = 1;
  result.stats.converged = true;
  result.stats.achieved_error = 0.0;
  return result;
}

}  // namespace sfs::fdm
