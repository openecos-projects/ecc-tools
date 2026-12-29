// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AnalysisResults.hpp"
#include "Design.hpp"
#include "EMIRConfig.hpp"
#include "InstancePowerReader.hpp"
#include "LoadMapping.hpp"
#include "PowerGrid.hpp"
#include "SupplyBinding.hpp"
#include "Technology.hpp"

namespace iemir {

class IRLinearSolver;

struct SupplyLookup
{
  PGConnectivityIndex connectivity;
  std::unordered_map<uint64_t, int32_t> power_graph_counts;
  std::unordered_map<uint64_t, int32_t> ground_graph_counts;
};

struct PreparedNetIR
{
  std::size_t net_index = 0;
  SolverMethod configured_method = SolverMethod::kHierarchical;
  std::vector<uint8_t> is_source;
  std::vector<std::size_t> node_to_matrix_idx;
  std::vector<std::size_t> matrix_idx_to_node;
  std::unique_ptr<IRLinearSolver> solver;

  PreparedNetIR();
  ~PreparedNetIR();
  PreparedNetIR(PreparedNetIR&&) noexcept;
  PreparedNetIR& operator=(PreparedNetIR&&) noexcept;
};

struct PreparedIR
{
  std::vector<PreparedNetIR> nets;
};

void validateIRSolverConfig(const SolverConfig& solver_config);
SupplyLookup buildSupplyLookup(const Design& design, const PowerGrid& grid);

double resolveNetSourceVoltage(const NetGrid& net_grid, const FrameLoads& loads);
SupplyCoverage computeSupplyCoverage(const Design& design, const PowerGrid& grid, const FrameLoads& loads,
                                     bool allow_unmapped_pg_pins, const SupplyLookup* lookup = nullptr);
void buildNetCurrentVector(const PowerGrid& grid, const NetGrid& net_grid, const FrameLoads& loads,
                           std::vector<double>& node_currents, double& pin_mapped_current_a, double& generic_current_a,
                           const SupplyLookup* lookup = nullptr);

PreparedIR prepareIR(const PowerGrid& grid, const SolverConfig& solver_config);
Snapshot solveIRSnapshot(const Design& design, const PowerGrid& grid, PreparedIR& prepared, const FrameLoads& loads,
                         bool allow_unmapped_pg_pins, const SupplyLookup* lookup = nullptr,
                         const SupplyCoverage* precomputed_coverage = nullptr);
WindowAnalysisResult analyzeIRFrames(const Design& design, const PowerGrid& grid, std::optional<PreparedIR>& prepared,
                                     const SolverConfig& solver_config, InstancePowerStream& stream,
                                     const std::filesystem::path& power_path,
                                     const std::map<std::string, std::string>& supply_ground_nets,
                                     bool allow_unmapped_pg_pins);
EMResult evaluateEM(const Design& design, const PowerGrid& grid, const Technology& technology, const Snapshot& snapshot,
                    double threshold_percent);

}  // namespace iemir
