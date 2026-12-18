// SPDX-License-Identifier: MulanPSL-2.0
#include "Analysis.hpp"

#include <cmath>
#include <stdexcept>

namespace iemir {
namespace {

EMRuleMatch classifyMatch(const std::string& queried, const std::string& declared)
{
  return queried == declared ? EMRuleMatch::kExact : EMRuleMatch::kCaseFolded;
}

EdgeEMEvaluation evaluateEdge(const Design& design, const Technology& technology, const NetGrid& net_grid,
                              const NetIRSolution& ir_sol, const GridEdge& edge, double threshold_percent)
{
  EdgeEMEvaluation eval;
  const std::size_t node_count = ir_sol.node_voltages_v.size();

  if (!edge.em_checkable) {
    eval.status = EMEvalStatus::kExcluded;
    if (edge.first_node < node_count && edge.second_node < node_count
        && std::isfinite(edge.resistance_ohm) && edge.resistance_ohm > 0.0) {
      eval.voltage_delta_v = ir_sol.node_voltages_v[edge.first_node] - ir_sol.node_voltages_v[edge.second_node];
      eval.signed_current_a = eval.voltage_delta_v / edge.resistance_ohm;
      const double abs_current = std::abs(eval.signed_current_a);
      if (std::isfinite(abs_current)) {
        eval.current_a = abs_current;
      }
    }
    return eval;
  }

  if (edge.first_node >= node_count || edge.second_node >= node_count) {
    eval.status = EMEvalStatus::kInvalidNode;
    return eval;
  }
  if (!std::isfinite(edge.resistance_ohm) || edge.resistance_ohm <= 0.0) {
    eval.status = EMEvalStatus::kInvalidResistance;
    return eval;
  }

  const double delta_v = ir_sol.node_voltages_v[edge.first_node] - ir_sol.node_voltages_v[edge.second_node];
  eval.voltage_delta_v = delta_v;
  eval.signed_current_a = delta_v / edge.resistance_ohm;
  const double abs_current = std::abs(eval.signed_current_a);
  if (!std::isfinite(delta_v) || !std::isfinite(eval.signed_current_a) || !std::isfinite(abs_current)) {
    eval.status = EMEvalStatus::kNonFiniteInput;
    return eval;
  }
  eval.current_a = abs_current;

  double limit_a = std::numeric_limits<double>::quiet_NaN();
  if (edge.kind == EdgeKind::kWire) {
    const MetalRule* rule = technology.findMetal(edge.wire.layer_name);
    if (rule == nullptr || !rule->has_em_rule) {
      eval.status = EMEvalStatus::kNoRule;
      return eval;
    }
    eval.match = classifyMatch(edge.wire.layer_name, rule->name);
    eval.rule_name = rule->name;
    eval.effective_width_um = design.dbuToMicron(edge.wire.width) * technology.halfNodeScaleFactor() - rule->em_adjust_um;
    if (design.micron_dbu <= 0 || edge.wire.width <= 0 || !std::isfinite(eval.effective_width_um) || eval.effective_width_um <= 0.0) {
      eval.status = EMEvalStatus::kInvalidGeometry;
      return eval;
    }
    limit_a = rule->em_limit_ma_per_um * eval.effective_width_um / 1000.0;
  } else if (edge.kind == EdgeKind::kVia) {
    const ViaRule* rule = technology.findVia(edge.via.cut_layer_name);
    if (rule == nullptr || !rule->has_em_rule) {
      eval.status = EMEvalStatus::kNoRule;
      return eval;
    }
    eval.match = classifyMatch(edge.via.cut_layer_name, rule->name);
    eval.rule_name = rule->name;
    if (edge.via.cut_count <= 0) {
      eval.status = EMEvalStatus::kInvalidGeometry;
      return eval;
    }
    limit_a = rule->em_limit_ma * static_cast<double>(edge.via.cut_count) / 1000.0;
  } else {
    eval.status = EMEvalStatus::kInvalidGeometry;
    return eval;
  }

  eval.em_limit_a = limit_a;
  if (!std::isfinite(limit_a) || limit_a <= 0.0) {
    eval.status = EMEvalStatus::kInvalidLimit;
    return eval;
  }
  const double ratio = 100.0 * (abs_current / limit_a);
  if (!std::isfinite(ratio)) {
    eval.status = EMEvalStatus::kInvalidLimit;
    return eval;
  }
  eval.status = EMEvalStatus::kEvaluated;
  eval.em_ratio_percent = ratio;
  eval.is_violation = ratio > threshold_percent;
  return eval;
}

}  // namespace

EMResult evaluateEM(const Design& design, const PowerGrid& grid, const Technology& technology, const Snapshot& snapshot,
                    double threshold_percent)
{
  if (grid.nets.size() != snapshot.nets.size()) {
    throw std::logic_error("PowerGrid and Snapshot net count mismatch");
  }
  EMResult result;
  result.summary.threshold_percent = threshold_percent;
  result.nets.reserve(grid.nets.size());

  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
    const auto& ir_sol = snapshot.nets[net_idx];
    NetEMResult net_em;
    net_em.net_name = net_grid.net_name;
    net_em.edges.reserve(net_grid.edges.size());

    for (const auto& edge : net_grid.edges) {
      EdgeEMEvaluation eval = evaluateEdge(design, technology, net_grid, ir_sol, edge, threshold_percent);
      if (!edge.em_checkable) {
        ++result.summary.excluded;
      } else {
        ++result.summary.applicable;
        if (eval.isEvaluated()) {
          ++result.summary.evaluated;
          if (eval.is_violation) {
            ++result.summary.violations;
          }
        } else if (eval.status == EMEvalStatus::kNoRule) {
          ++result.summary.no_rule;
        } else {
          ++result.summary.invalid_input;
        }
      }
      net_em.edges.push_back(std::move(eval));
    }
    result.nets.push_back(std::move(net_em));
  }

  return result;
}

}  // namespace iemir
