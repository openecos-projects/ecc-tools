// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "Design.hpp"
#include "InstancePowerReader.hpp"

namespace iemir {

struct IRSolverStats
{
  std::string method;
  bool reused_matrix = false;
  bool reused_symbolic = false;
  bool fallback = false;
  int iterations = 0;
  int partition_count = 0;
  int partition_depth = 0;
  std::uint64_t symbolic_preparations = 0;
  std::uint64_t numeric_preparations = 0;
  std::uint64_t solves = 0;
  double prepare_seconds = 0.0;
  double solve_seconds = 0.0;
  double relative_residual = 0.0;
  double max_abs_residual = 0.0;
  double l2_residual = 0.0;
  double residual_sum = 0.0;
};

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

struct EdgeEMEvaluation
{
  EMEvalStatus status = EMEvalStatus::kNotEvaluated;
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

}  // namespace iemir
