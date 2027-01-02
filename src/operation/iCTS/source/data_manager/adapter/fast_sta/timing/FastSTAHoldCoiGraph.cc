// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file FastSTAHoldCoiGraph.cc
 * @brief Certified structural cone construction for clock-gate hold trials.
 */

#include "FastSTAHoldCoiGraph.hh"

#include <algorithm>
#include <queue>
#include <ranges>
#include <unordered_set>

#include "FastSTAClockState.hh"
#include "FastSTALogicAnalysis.hh"

namespace icts {
namespace {

auto fail(FastStaHoldCoiCertificate result, std::string reason) -> FastStaHoldCoiCertificate
{
  result.stats.fallback_reason = std::move(reason);
  return result;
}

auto materializedRelations(const FastStaContext& context) -> std::vector<FastStaTimingRelationFact>
{
  return context.materializeTimingRelations();
}

auto enqueueCoiNode(FastStaNodeId id, std::vector<bool>& visited, std::queue<FastStaNodeId>& pending) -> void
{
  if (id < visited.size() && !visited[id]) {
    visited[id] = true;
    pending.push(id);
  }
}

auto seedCoiTargets(const FastStaContext& context, std::span<const FastStaGateResizeTarget> targets, std::vector<bool>& visited,
                    std::queue<FastStaNodeId>& pending, std::size_t& covered_instances) -> std::string
{
  for (const auto& target : targets) {
    const auto clock = context.findNodeId(target.clock_pin);
    const auto output = context.findNodeId(target.output_pin);
    if (clock >= context.nodes.size() || output >= context.nodes.size()) {
      return "coi_clock_pin_unavailable";
    }
    enqueueCoiNode(clock, visited, pending);
    enqueueCoiNode(output, visited, pending);
    for (const auto& control_pin : target.control_pins) {
      const auto control = context.findNodeId(control_pin);
      if (control >= context.nodes.size()) {
        return "coi_control_pin_unavailable";
      }
      if (!context.nodes.at(control).case_value) {
        enqueueCoiNode(control, visited, pending);
      }
    }
    for (const auto& instance : target.changed_instances) {
      bool found = false;
      for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
        if (context.nodes[id].instName() == instance) {
          enqueueCoiNode(id, visited, pending);
          found = true;
        }
      }
      if (!found) {
        return "coi_changed_instance_unavailable";
      }
      ++covered_instances;
    }
  }
  return covered_instances == 0U ? "coi_changed_instance_empty" : std::string{};
}

auto expandBackwardCoi(const FastStaContext& context, const FastStaLogicPreparation& preparation, std::vector<bool>& visited,
                       std::queue<FastStaNodeId>& pending) -> void
{
  while (!pending.empty()) {
    const auto id = pending.front();
    pending.pop();
    if (id < preparation.traversal.incoming.size()) {
      for (const auto& [from, _] : preparation.traversal.incoming.at(id)) {
        const auto predecessor = static_cast<FastStaNodeId>(from);
        if (predecessor < context.nodes.size()) {
          enqueueCoiNode(predecessor, visited, pending);
        }
      }
    }
  }
}

auto relationTouchesVisited(const FastStaTimingRelationFact& relation, const std::vector<bool>& visited) -> bool
{
  const auto is_visited = [&visited](FastStaNodeId id) -> bool { return id < visited.size() && visited[id]; };
  const bool data_pair = is_visited(relation.launch_node_id) && is_visited(relation.capture_node_id);
  // Launch-clock arrivals are already resident in the reusable route context.
  // The backward cone only needs to cover the data path and the gate's capture
  // clock endpoint.
  return data_pair && is_visited(relation.capture_clock_node_id);
}

auto conservativeDomainFailure(const FastStaContext& context, const std::vector<FastStaTimingRelationFact>& relations) -> std::string
{
  if (!context.clock_domain_initialized || context.clock_source_node_ids.size() != 1U) {
    return "coi_multi_clock_domain_ambiguous";
  }
  for (const auto& relation : relations) {
    if (relation.check != FastStaTimingCheckKind::kHold) {
      continue;
    }
    if (relation.launch_node_id == kInvalidFastStaNodeId || relation.capture_node_id == kInvalidFastStaNodeId
        || relation.launch_clock_node_id == kInvalidFastStaNodeId || relation.capture_clock_node_id == kInvalidFastStaNodeId) {
      return "coi_capture_launch_swap_ambiguous";
    }
    if (relation.launch_clock_name.empty() || relation.capture_clock_name.empty() || relation.launch_clock_name != relation.capture_clock_name) {
      return "coi_generated_clock_ambiguity";
    }
    if (relation.asynchronous || relation.output_delay) {
      return "coi_clock_domain_crossing";
    }
  }
  return {};
}

auto selectHoldRelations(const std::vector<FastStaTimingRelationFact>& relations, const std::vector<bool>& visited,
                         std::span<const std::string> required_relations, FastStaHoldCoiCertificate& result) -> std::string
{
  std::unordered_set<std::string> required(required_relations.begin(), required_relations.end());
  std::unordered_set<std::string> selected;
  for (const auto& relation : relations) {
    if (relation.check == FastStaTimingCheckKind::kHold && relationTouchesVisited(relation, visited)) {
      selected.insert(relation.relation_id);
      result.relation_ids.push_back(relation.relation_id);
    }
  }
  std::ranges::sort(result.relation_ids);
  result.relation_ids.erase(std::ranges::unique(result.relation_ids).begin(), result.relation_ids.end());
  for (const auto& relation : required) {
    if (!selected.contains(relation)) {
      return "coi_relation_coverage_incomplete";
    }
  }
  return result.relation_ids.empty() ? "coi_hold_relation_empty" : std::string{};
}

auto populateCoiStats(const FastStaContext& context, const FastStaLogicPreparation& preparation, const std::vector<bool>& visited,
                      FastStaHoldCoiCertificate& result) -> void
{
  for (FastStaNodeId id = 0U; id < visited.size(); ++id) {
    if (!visited[id]) {
      continue;
    }
    if (context.nodes[id].domain == FastStaNodeDomain::kLogic) {
      ++result.stats.visited_logic_node_count;
    }
    if (id >= preparation.traversal.incoming.size()) {
      continue;
    }
    for (const auto& edge : preparation.traversal.incoming.at(id)) {
      if (edge.first >= visited.size() || !visited[edge.first]) {
        ++result.stats.boundary_count;
        break;
      }
    }
  }
  result.stats.selected_relation_count = result.relation_ids.size();
  result.stats.workspace_bytes
      = visited.size() * sizeof(bool) + result.relation_ids.size() * sizeof(std::string) + preparation.outgoing.edges.size() * sizeof(FastStaLogicEdge);
}

}  // namespace

auto BuildFastStaHoldCoiCertificate(const FastStaContext& context, std::span<const FastStaGateResizeTarget> targets,
                                    std::span<const std::string> required_relations) -> FastStaHoldCoiCertificate
{
  FastStaHoldCoiCertificate result;
  if (targets.empty()) {
    return fail(std::move(result), "coi_targets_empty");
  }
  // The reusable route publication carries the exact clock arrivals needed by
  // the cone evaluator.  Logic tags are an optional dense publication and are
  // deliberately not required for a hold COI certificate.
  if (!context.timing_valid || !context.clock_timing_valid) {
    return fail(std::move(result), "coi_source_timing_incomplete");
  }
  if (!context.logic_tags_valid) {
    return fail(std::move(result), "coi_source_timing_incomplete");
  }
  if (context.has_reconvergent_crpr_winners) {
    return fail(std::move(result), "coi_crpr_reconvergence_requires_oracle");
  }
  // CRPR winners are already materialized in the route publication and are
  // consumed by the same event equations in the cone evaluator.
  const auto preparation = context.logic_preparation != nullptr ? context.logic_preparation : fast_sta::MakeLogicPreparation(context);
  if (preparation == nullptr || !preparation->diagnostic.empty() || preparation->disabled_loop_edge_count != 0U) {
    return fail(std::move(result), "coi_logic_order_unavailable");
  }

  std::vector<bool> visited(context.nodes.size(), false);
  std::queue<FastStaNodeId> pending;
  std::size_t covered_instances = 0U;
  const auto seed_failure = seedCoiTargets(context, targets, visited, pending, covered_instances);
  if (!seed_failure.empty()) {
    return fail(std::move(result), seed_failure);
  }
  // Production targets always carry control pins.  Keep the legacy output
  // closure only for synthetic callers that omit controls, where there is no
  // control endpoint from which to construct a backward cone.
  if (std::ranges::all_of(targets, [](const auto& target) -> bool { return target.control_pins.empty(); })) {
    while (!pending.empty()) {
      const auto id = pending.front();
      pending.pop();
      if (id < preparation->outgoing.size()) {
        for (const auto& edge : preparation->outgoing.at(id)) {
          enqueueCoiNode(edge.to_node_id, visited, pending);
        }
      }
    }
  } else {
    expandBackwardCoi(context, *preparation, visited, pending);
  }

  const auto relations = materializedRelations(context);
  const auto domain_failure = conservativeDomainFailure(context, relations);
  if (!domain_failure.empty()) {
    return fail(std::move(result), domain_failure);
  }
  const auto relation_failure = selectHoldRelations(relations, visited, required_relations, result);
  if (!relation_failure.empty()) {
    return fail(std::move(result), relation_failure);
  }
  populateCoiStats(context, *preparation, visited, result);
  result.certified = true;
  return result;
}

}  // namespace icts
