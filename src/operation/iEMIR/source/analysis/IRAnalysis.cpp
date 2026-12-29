// SPDX-License-Identifier: MulanPSL-2.0
#include "Analysis.hpp"

#include <Eigen/Sparse>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "IRLinearSolver.hpp"

namespace iemir {
namespace {

constexpr std::size_t kInvalidMatrixIndex = std::numeric_limits<std::size_t>::max();

IRSolverOptions buildSolverOptions(const SolverConfig& config)
{
  IRSolverOptions options;
  options.method = config.method;
  options.relative_tolerance = config.relative_tolerance;
  options.max_iterations = config.max_iterations;
  IRLinearSolver::validateOptions(options);
  if (options.relative_tolerance > 1.e-8) {
    throw std::invalid_argument("ir_solver_tolerance must be <= 1e-8 to preserve IR residual/current-balance checks");
  }
  return options;
}

PreparedNetIR prepareNet(std::size_t net_index, const NetGrid& net_grid, const IRSolverOptions& options)
{
  PreparedNetIR prepared;
  prepared.net_index = net_index;
  prepared.configured_method = options.method;
  const std::size_t n = net_grid.nodes.size();
  prepared.is_source.assign(n, 0);
  for (std::size_t src_id : net_grid.source_node_ids) {
    if (src_id >= n) {
      throw std::runtime_error("Source node id out of range on net " + net_grid.net_name);
    }
    prepared.is_source[src_id] = 1;
  }

  prepared.node_to_matrix_idx.assign(n, kInvalidMatrixIndex);
  prepared.matrix_idx_to_node.reserve(n);
  for (std::size_t node_id = 0; node_id < n; ++node_id) {
    if (prepared.is_source[node_id]) {
      continue;
    }
    const std::size_t mat_idx = prepared.matrix_idx_to_node.size();
    prepared.node_to_matrix_idx[node_id] = mat_idx;
    prepared.matrix_idx_to_node.push_back(node_id);
  }

  const std::size_t matrix_size = prepared.matrix_idx_to_node.size();
  prepared.solver = std::make_unique<IRLinearSolver>();
  if (matrix_size == 0) {
    return prepared;
  }

  Eigen::SparseMatrix<double> conductance_matrix(static_cast<Eigen::Index>(matrix_size), static_cast<Eigen::Index>(matrix_size));
  std::vector<Eigen::Triplet<double>> triplets;
  triplets.reserve(net_grid.edges.size() * 4);
  for (const auto& edge : net_grid.edges) {
    if (!std::isfinite(edge.resistance_ohm) || edge.resistance_ohm <= 0.0) {
      throw std::runtime_error("Invalid edge resistance on net " + net_grid.net_name);
    }
    const double g = 1.0 / edge.resistance_ohm;
    if (!std::isfinite(g) || g <= 0.0) {
      throw std::runtime_error("Non-finite edge conductance on net " + net_grid.net_name);
    }
    const bool first_src = prepared.is_source[edge.first_node] != 0;
    const bool second_src = prepared.is_source[edge.second_node] != 0;
    if (!first_src) {
      const auto i = static_cast<Eigen::Index>(prepared.node_to_matrix_idx[edge.first_node]);
      triplets.emplace_back(i, i, g);
      if (!second_src) {
        const auto j = static_cast<Eigen::Index>(prepared.node_to_matrix_idx[edge.second_node]);
        triplets.emplace_back(i, j, -g);
      }
    }
    if (!second_src) {
      const auto j = static_cast<Eigen::Index>(prepared.node_to_matrix_idx[edge.second_node]);
      triplets.emplace_back(j, j, g);
      if (!first_src) {
        const auto i = static_cast<Eigen::Index>(prepared.node_to_matrix_idx[edge.first_node]);
        triplets.emplace_back(j, i, -g);
      }
    }
  }
  conductance_matrix.setFromTriplets(triplets.begin(), triplets.end());

  IRLinearSolver::Points points(matrix_size);
  for (std::size_t mat_idx = 0; mat_idx < matrix_size; ++mat_idx) {
    const auto& node = net_grid.nodes[prepared.matrix_idx_to_node[mat_idx]];
    points[mat_idx] = {static_cast<double>(node.location.x), static_cast<double>(node.location.y)};
  }

  try {
    prepared.solver->prepare(conductance_matrix, points, options);
  } catch (const std::exception& error) {
    throw std::runtime_error("IR solve failed for net " + net_grid.net_name + ": " + error.what());
  }
  return prepared;
}

NetIRSolution solveNet(const PowerGrid& grid, const NetGrid& net_grid, PreparedNetIR& prepared, const FrameLoads& loads,
                       const SupplyLookup* lookup)
{
  NetIRSolution sol;
  sol.net_name = net_grid.net_name;
  sol.net_type = net_grid.net_type;
  sol.source_voltage_v = resolveNetSourceVoltage(net_grid, loads);

  double pin_mapped_current = 0.0;
  double generic_current = 0.0;
  buildNetCurrentVector(grid, net_grid, loads, sol.node_currents_a, pin_mapped_current, generic_current, lookup);

  const std::size_t n = net_grid.nodes.size();
  sol.node_voltages_v.assign(n, sol.source_voltage_v);
  const std::size_t matrix_size = prepared.matrix_idx_to_node.size();

  double load_current = 0.0;
  double source_node_load_current = 0.0;
  Eigen::VectorXd rhs = Eigen::VectorXd::Zero(static_cast<Eigen::Index>(matrix_size));
  for (std::size_t node_id = 0; node_id < n; ++node_id) {
    const double current = sol.node_currents_a[node_id];
    if (prepared.is_source[node_id]) {
      source_node_load_current += current;
    } else {
      const std::size_t mat_idx = prepared.node_to_matrix_idx[node_id];
      rhs[static_cast<Eigen::Index>(mat_idx)] += current;
      load_current += current;
    }
  }

  const double classified = pin_mapped_current + generic_current;
  const double pin_coverage = classified > 1.0e-30 ? 100.0 * pin_mapped_current / classified : 0.0;

  sol.diagnostic.window_index = loads.window.index;
  sol.diagnostic.net_name = net_grid.net_name;
  sol.diagnostic.net_type = net_grid.net_type;
  sol.diagnostic.node_count = n;
  sol.diagnostic.edge_count = net_grid.edges.size();
  sol.diagnostic.source_count = net_grid.source_node_ids.size();
  sol.diagnostic.pin_mapped_current_a = pin_mapped_current;
  sol.diagnostic.generic_current_a = generic_current;
  sol.diagnostic.pin_current_coverage_pct = pin_coverage;
  sol.diagnostic.load_current_a = load_current;
  sol.diagnostic.source_node_load_current_a = source_node_load_current;
  sol.diagnostic.total_load_current_a = load_current + source_node_load_current;

  if (matrix_size > 0) {
    Eigen::VectorXd delta_v;
    try {
      delta_v = prepared.solver->solve(rhs);
    } catch (const std::exception& error) {
      throw std::runtime_error("IR solve failed for net " + net_grid.net_name + ": " + error.what());
    }
    const auto& stats = prepared.solver->stats();
    const double relative_l2_residual = stats.l2_residual / std::max(rhs.norm(), 1.0e-30);
    // Residual is defined as r = G*x - b; KCL at non-source nodes gives sum(G*x) + I_source = 0
    // => I_source = -sum(b) - sum(r).
    const double current_balance_error = stats.residual_sum;
    const double source_current = -load_current - current_balance_error;
    const double current_balance_relative = std::abs(current_balance_error) / std::max(std::abs(load_current), 1.0e-30);

    sol.diagnostic.source_current_a = source_current;
    sol.diagnostic.current_balance_error_a = current_balance_error;
    sol.diagnostic.current_balance_relative = current_balance_relative;
    sol.diagnostic.max_abs_residual_a = stats.max_abs_residual;
    sol.diagnostic.l2_residual_a = stats.l2_residual;
    sol.diagnostic.relative_l2_residual = relative_l2_residual;
    sol.diagnostic.solver = stats;

    if (!std::isfinite(relative_l2_residual) || !std::isfinite(current_balance_relative)
        || relative_l2_residual > 1.0e-6 || current_balance_relative > 1.0e-4) {
      throw std::runtime_error("IR solve failed residual/current-balance validation for net " + net_grid.net_name);
    }

    for (std::size_t mat_idx = 0; mat_idx < matrix_size; ++mat_idx) {
      sol.node_voltages_v[prepared.matrix_idx_to_node[mat_idx]] = sol.source_voltage_v + delta_v[static_cast<Eigen::Index>(mat_idx)];
    }
  } else {
    sol.diagnostic.solver.method = std::string(solverMethodName(prepared.configured_method));
  }

  double max_drop = -1.0;
  std::size_t worst_node = 0;
  double total_current = 0.0;
  for (std::size_t node_id = 0; node_id < n; ++node_id) {
    total_current += sol.node_currents_a[node_id];
    const double drop = std::abs(sol.node_voltages_v[node_id] - sol.source_voltage_v);
    if (drop > max_drop) {
      max_drop = drop;
      worst_node = node_id;
    }
  }
  sol.max_drop_v = std::max(0.0, max_drop);
  sol.worst_node_id = worst_node;
  sol.total_current_a = total_current;
  return sol;
}

}  // namespace

PreparedNetIR::PreparedNetIR() = default;
PreparedNetIR::~PreparedNetIR() = default;
PreparedNetIR::PreparedNetIR(PreparedNetIR&&) noexcept = default;
PreparedNetIR& PreparedNetIR::operator=(PreparedNetIR&&) noexcept = default;

void validateIRSolverConfig(const SolverConfig& solver_config)
{
  (void) buildSolverOptions(solver_config);
}

PreparedIR prepareIR(const PowerGrid& grid, const SolverConfig& solver_config)
{
  const IRSolverOptions options = buildSolverOptions(solver_config);
  PreparedIR prepared;
  prepared.nets.reserve(grid.nets.size());
  for (std::size_t i = 0; i < grid.nets.size(); ++i) {
    prepared.nets.push_back(prepareNet(i, grid.nets[i], options));
  }
  return prepared;
}

Snapshot solveIRSnapshot(const Design& design, const PowerGrid& grid, PreparedIR& prepared, const FrameLoads& loads,
                         bool allow_unmapped_pg_pins, const SupplyLookup* lookup,
                         const SupplyCoverage* precomputed_coverage)
{
  if (prepared.nets.size() != grid.nets.size()) {
    throw std::logic_error("PreparedIR net count mismatch");
  }
  Snapshot snapshot;
  snapshot.window = loads.window;
  snapshot.coverage = precomputed_coverage != nullptr
                          ? *precomputed_coverage
                          : computeSupplyCoverage(design, grid, loads, allow_unmapped_pg_pins, lookup);
  snapshot.nets.reserve(grid.nets.size());
  for (std::size_t i = 0; i < grid.nets.size(); ++i) {
    snapshot.nets.push_back(solveNet(grid, grid.nets[i], prepared.nets[i], loads, lookup));
  }
  return snapshot;
}

}  // namespace iemir
