// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "Design.hpp"
#include "EMIRConfig.hpp"
#include "IRLinearSolver.hpp"
#include "InstancePowerReader.hpp"
#include "LoadMapping.hpp"
#include "PowerGrid.hpp"
#include "Technology.hpp"

namespace iemir {

struct SupplyGap
{
  std::size_t window_index = 0;
  uint64_t instance_id = 0;
  std::string instance_name;
  std::string power_pin;
  std::string ground_pin;
  double voltage_v = 0.0;
  double current_a = 0.0;
  std::string power_net;
  std::string ground_net;
  bool power_analyzed = false;
  bool ground_analyzed = false;
};

struct SupplyCoverage
{
  bool allow_unmapped_pg_pins = false;
  double total_explicit_supply_power_w = 0.0;
  double power_side_analyzed_w = 0.0;
  double incomplete_supply_power_w = 0.0;
  double unmapped_power_current_a = 0.0;
  double unmapped_ground_current_a = 0.0;
  std::size_t supplies_without_both_contacts = 0;
  std::vector<SupplyGap> gaps;
};

struct NetSolverDiagnostic
{
  std::size_t window_index = 0;
  std::string net_name;
  NetType net_type = NetType::kPower;
  std::size_t node_count = 0;
  std::size_t edge_count = 0;
  std::size_t source_count = 0;
  double pin_mapped_current_a = 0.0;
  double generic_current_a = 0.0;
  double pin_current_coverage_pct = 0.0;
  double load_current_a = 0.0;
  double source_current_a = 0.0;
  double current_balance_error_a = 0.0;
  double current_balance_relative = 0.0;
  double max_abs_residual_a = 0.0;
  double l2_residual_a = 0.0;
  double relative_l2_residual = 0.0;
  double source_node_load_current_a = 0.0;
  double total_load_current_a = 0.0;
  IRSolverStats solver;
};

struct NetIRSolution
{
  std::string net_name;
  NetType net_type = NetType::kPower;
  double source_voltage_v = 0.0;
  std::vector<double> node_voltages_v;
  std::vector<double> node_currents_a;
  double max_drop_v = 0.0;
  std::size_t worst_node_id = 0;
  double total_current_a = 0.0;
  NetSolverDiagnostic diagnostic;
};

struct WindowSummaryRow
{
  std::size_t window_index = 0;
  double begin_time_ns = 0.0;
  double end_time_ns = 0.0;
  std::string net_name;
  NetType net_type = NetType::kPower;
  double load_current_a = 0.0;
  double source_voltage_v = 0.0;
  std::size_t worst_node_id = 0;
  double worst_voltage_v = 0.0;
  double max_drop_v = 0.0;
};

struct Snapshot
{
  InstancePowerWindow window;
  std::vector<NetIRSolution> nets;
  SupplyCoverage coverage;

  double maxDrop() const
  {
    double worst = 0.0;
    for (const auto& net : nets) {
      if (net.max_drop_v > worst) {
        worst = net.max_drop_v;
      }
    }
    return worst;
  }
};

struct WindowAnalysisResult
{
  Snapshot selected_snapshot;
  std::vector<WindowSummaryRow> window_history;
  std::vector<NetSolverDiagnostic> all_diagnostics;
};

struct PreparedNetIR
{
  std::size_t net_index = 0;
  std::vector<uint8_t> is_source;
  std::vector<std::size_t> node_to_matrix_idx;
  std::vector<std::size_t> matrix_idx_to_node;
  std::unique_ptr<IRLinearSolver> solver;
};

struct PreparedIR
{
  std::vector<PreparedNetIR> nets;
};

enum class EMEvalStatus
{
  kNotEvaluated,
  kEvaluated,
  kNoRule,
  kExcluded,
  kInvalidNode,
  kInvalidResistance,
  kInvalidGeometry,
  kInvalidLimit,
  kNonFiniteInput,
};

enum class EMRuleMatch
{
  kNone,
  kExact,
  kCaseFolded,
};

inline const char* emStatusName(EMEvalStatus status)
{
  switch (status) {
    case EMEvalStatus::kNotEvaluated: return "NOT_EVALUATED";
    case EMEvalStatus::kEvaluated: return "EVALUATED";
    case EMEvalStatus::kNoRule: return "NO_RULE";
    case EMEvalStatus::kExcluded: return "EXCLUDED";
    case EMEvalStatus::kInvalidNode: return "INVALID_NODE";
    case EMEvalStatus::kInvalidResistance: return "INVALID_RESISTANCE";
    case EMEvalStatus::kInvalidGeometry: return "INVALID_GEOMETRY";
    case EMEvalStatus::kInvalidLimit: return "INVALID_LIMIT";
    case EMEvalStatus::kNonFiniteInput: return "NON_FINITE_INPUT";
  }
  return "UNKNOWN";
}

inline const char* emMatchName(EMRuleMatch match)
{
  switch (match) {
    case EMRuleMatch::kNone: return "NONE";
    case EMRuleMatch::kExact: return "EXACT";
    case EMRuleMatch::kCaseFolded: return "CASE_FOLDED";
  }
  return "UNKNOWN";
}

struct EdgeEMEvaluation
{
  EMEvalStatus status = EMEvalStatus::kNotEvaluated;
  EMRuleMatch match = EMRuleMatch::kNone;
  std::string rule_name;
  double voltage_delta_v = std::numeric_limits<double>::quiet_NaN();
  double signed_current_a = std::numeric_limits<double>::quiet_NaN();
  double current_a = std::numeric_limits<double>::quiet_NaN();
  double effective_width_um = std::numeric_limits<double>::quiet_NaN();
  double em_limit_a = std::numeric_limits<double>::quiet_NaN();
  double em_ratio_percent = std::numeric_limits<double>::quiet_NaN();
  bool is_violation = false;

  bool isEvaluated() const { return status == EMEvalStatus::kEvaluated; }
};

struct NetEMResult
{
  std::string net_name;
  std::vector<EdgeEMEvaluation> edges;
};

struct EMSummary
{
  std::size_t applicable = 0;
  std::size_t evaluated = 0;
  std::size_t no_rule = 0;
  std::size_t invalid_input = 0;
  std::size_t excluded = 0;
  std::size_t violations = 0;
  double threshold_percent = 100.0;
};

struct EMResult
{
  std::vector<NetEMResult> nets;
  EMSummary summary;
};

double resolveNetSourceVoltage(const NetGrid& net_grid, const FrameLoads& loads);
SupplyCoverage computeSupplyCoverage(const Design& design, const PowerGrid& grid, const FrameLoads& loads,
                                     bool allow_unmapped_pg_pins);
void buildNetCurrentVector(const PowerGrid& grid, const NetGrid& net_grid, const FrameLoads& loads,
                           std::vector<double>& node_currents, double& pin_mapped_current_a, double& generic_current_a);

PreparedIR prepareIR(const PowerGrid& grid, const SolverConfig& solver_config);
Snapshot solveIRSnapshot(const Design& design, const PowerGrid& grid, PreparedIR& prepared, const FrameLoads& loads,
                         bool allow_unmapped_pg_pins);
WindowAnalysisResult analyzeIRFrames(const Design& design, const PowerGrid& grid, PreparedIR& prepared,
                                     InstancePowerStream& stream, const std::filesystem::path& power_path,
                                     bool allow_unmapped_pg_pins);
EMResult evaluateEM(const Design& design, const PowerGrid& grid, const Technology& technology, const Snapshot& snapshot,
                    double threshold_percent);

}  // namespace iemir
