// SPDX-License-Identifier: MulanPSL-2.0
#include "Analysis.hpp"

#include <cmath>
#include <optional>
#include <stdexcept>

namespace iemir {

WindowAnalysisResult analyzeIRFrames(const Design& design, const PowerGrid& grid, std::optional<PreparedIR>& prepared,
                                     const SolverConfig& solver_config, InstancePowerStream& stream,
                                     const std::filesystem::path& power_path,
                                     const std::map<std::string, std::string>& supply_ground_nets,
                                     bool allow_unmapped_pg_pins)
{
  if (grid.nets.empty()) {
    throw std::runtime_error("IR analysis requires at least one selected power or ground graph");
  }

  // Precompute immutable design/grid pin mappings once across all power windows.
  const SupplyLookup supply_lookup = buildSupplyLookup(design, grid);
  validateSupplyGroundNetsAgainstDesign(supply_ground_nets, supply_lookup.connectivity);

  WindowAnalysisResult result;
  SupplyConsistencyTracker tracker;
  std::optional<Snapshot> worst;
  double worst_drop = -1.0;

  while (stream.hasNext()) {
    InstancePowerWindow window;
    const auto records = stream.readNext(&window);
    const FrameLoads loads
        = mapPowerRecords(design, supply_lookup.connectivity, window, records, power_path, supply_ground_nets, &tracker);

    Snapshot snapshot;
    try {
      // Validate logical/physical supply coverage before factoring the solver matrix.
      const SupplyCoverage coverage
          = computeSupplyCoverage(design, grid, loads, allow_unmapped_pg_pins, &supply_lookup);
      if (!prepared) {
        prepared = prepareIR(grid, solver_config);
      }
      snapshot = solveIRSnapshot(design, grid, *prepared, loads, allow_unmapped_pg_pins, &supply_lookup, &coverage);
    } catch (const std::exception& error) {
      if (window.mode == ecc::PowerMode::kWindowed) {
        throw std::runtime_error("IR window " + std::to_string(window.index) + ": " + error.what());
      }
      throw;
    }

    for (const auto& net_sol : snapshot.nets) {
      result.all_diagnostics.push_back(net_sol.diagnostic);
      if (window.mode == ecc::PowerMode::kWindowed) {
        if (net_sol.node_voltages_v.empty()) {
          throw std::runtime_error("No nodes in IR graph " + net_sol.net_name);
        }
        result.window_history.push_back(WindowSummaryRow{
            window.index,
            window.begin_ns,
            window.end_ns,
            net_sol.net_name,
            net_sol.net_type,
            std::abs(net_sol.total_current_a),
            net_sol.source_voltage_v,
            net_sol.worst_node_id,
            net_sol.node_voltages_v[net_sol.worst_node_id],
            net_sol.max_drop_v,
        });
      }
    }

    const double frame_max_drop = snapshot.maxDrop();
    if (!worst || frame_max_drop > worst_drop) {
      worst_drop = frame_max_drop;
      worst = std::move(snapshot);
    }
  }

  if (!worst) {
    throw std::runtime_error("No power frames available for IR analysis");
  }
  result.selected_snapshot = std::move(*worst);
  return result;
}

}  // namespace iemir
