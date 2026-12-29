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
 * @file FastSTAContextQueries.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Export validated context timing, topology and electrical facts.
 */

#include "FastSTAContextQueries.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTAElectrical.hh"
#include "FastSTALiberty.hh"
#include "FastSTATimingLookup.hh"
#include "liberty_model/FastSTACondition.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "parasitics/FastSTAParasitics.hh"

namespace icts::fast_sta {
namespace {

auto clockOwnerMask(const FastStaContext& context, bool sinks = false) -> std::vector<bool>
{
  // Graph-only analyses may expose the resolved SDC clock domain. An explicit
  // physical view with no owner has no CTS tree, sinks or sizing membership.
  std::vector<bool> mask(context.nodes.size(), !context.owner_clock_scope_available && !context.propagate_all_clocks);
  if (context.owner_clock_scope_available) {
    for (const auto id : sinks ? context.owned_clock_sink_node_ids : context.owned_clock_node_ids) {
      if (id < mask.size()) {
        mask.at(id) = true;
      }
    }
  }
  return mask;
}

auto toSlewRole(FastStaNodeKind kind) -> FastStaSlewRole
{
  switch (kind) {
    case FastStaNodeKind::kBufferInput:
      return FastStaSlewRole::kBufferInput;
    case FastStaNodeKind::kSink:
      return FastStaSlewRole::kSink;
    case FastStaNodeKind::kSource:
    case FastStaNodeKind::kBufferOutput:
      return FastStaSlewRole::kUnknown;
  }
  return FastStaSlewRole::kUnknown;
}

auto toClockPointKind(FastStaNodeKind kind) -> FastStaClockPointKind
{
  switch (kind) {
    case FastStaNodeKind::kSource:
      return FastStaClockPointKind::kSource;
    case FastStaNodeKind::kBufferInput:
      return FastStaClockPointKind::kBufferInput;
    case FastStaNodeKind::kBufferOutput:
      return FastStaClockPointKind::kBufferOutput;
    case FastStaNodeKind::kSink:
      return FastStaClockPointKind::kSink;
  }
  return FastStaClockPointKind::kSink;
}

auto findBufferOutputForInput(const FastStaContext& context, FastStaNodeId node_id, const FastStaNode& node) -> FastStaNodeId
{
  if (const auto direct = context.clock_cell_output_by_input.find(node_id); direct != context.clock_cell_output_by_input.end()) {
    return direct->second;
  }
  if (!node.instName().empty()) {
    if (const auto fallback = context.buffer_output_node_id_by_inst.find(node.instName()); fallback != context.buffer_output_node_id_by_inst.end()) {
      return fallback->second;
    }
  }
  return kInvalidFastStaNodeId;
}

template <typename OwnerPred>
auto isOwnedClockSinkWith(const FastStaContext& context, FastStaNodeId node_id, const FastStaNode& node, OwnerPred&& is_owned) -> bool
{
  if (node.kind == FastStaNodeKind::kSink) {
    return true;
  }
  if (node.kind != FastStaNodeKind::kBufferInput) {
    return false;
  }
  const auto model = context.liberty_cell_by_master.find(node.cellMaster());
  if (model != context.liberty_cell_by_master.end() && model->second.clock_gate.has_value()) {
    return true;
  }
  const auto output_id = findBufferOutputForInput(context, node_id, node);
  if (output_id >= context.nodes.size()) {
    return true;
  }
  const auto& output = context.nodes.at(output_id);
  const bool same_owner_output = output.kind == FastStaNodeKind::kBufferOutput && output.side().clock_name == node.side().clock_name
                                 && (!context.owner_clock_scope_available || is_owned(output_id));
  return !same_owner_output;
}

auto activeIndexedClockScope(const FastStaContext& context) -> const FastStaClockScope*
{
  if (!context.owner_clock_scope_available || !context.active_clock_scope_index.has_value()
      || *context.active_clock_scope_index >= context.clock_scopes.size()) {
    return nullptr;
  }
  const auto& scope = context.clock_scopes.at(*context.active_clock_scope_index);
  return scope.query_index_valid ? &scope : nullptr;
}

auto visitClockTimingStates(const FastStaNode& node, const auto& visit) -> void
{
  const auto emit_state = [&](FastStaAnalysisKind analysis, std::size_t source_index, std::size_t local_index, const FastStaTimingPoint& point) -> void {
    if (!point.valid || !std::isfinite(point.arrival_ns) || !std::isfinite(point.slew_ns)) {
      return;
    }
    FastStaClockGraphTimingState state;
    state.analysis = analysis == FastStaAnalysisKind::kEarly ? FastStaClockGraphAnalysis::kEarly : FastStaClockGraphAnalysis::kLate;
    state.source_transition = source_index == 0U ? FastStaClockGraphTransition::kRise : FastStaClockGraphTransition::kFall;
    state.local_transition = local_index == 0U ? FastStaClockGraphTransition::kRise : FastStaClockGraphTransition::kFall;
    state.predecessor_node_id = point.stage_input_node_id == kInvalidFastStaPointIndex ? kInvalidFastStaNodeId : point.stage_input_node_id;
    state.arrival_ns = point.arrival_ns;
    state.slew_ns = point.slew_ns;
    if (!node.side().clock_worst_slew_timing.empty()) {
      const auto analysis_index = analysis == FastStaAnalysisKind::kEarly ? 0U : 1U;
      const auto& worst = node.side().clock_worst_slew_timing.at(analysis_index).at(source_index).at(local_index);
      if (worst.valid && std::isfinite(worst.slew_ns)) {
        state.worst_slew_ns = worst.slew_ns;
      }
    }
    visit(state);
  };
  for (const auto analysis : {FastStaAnalysisKind::kEarly, FastStaAnalysisKind::kLate}) {
    const auto& matrix = analysis == FastStaAnalysisKind::kEarly ? node.side().clock_early_timing : node.side().clock_late_timing;
    bool pushed_matrix = false;
    for (std::size_t source_index = 0U; source_index < matrix.size(); ++source_index) {
      for (std::size_t local_index = 0U; local_index < matrix.at(source_index).size(); ++local_index) {
        const auto& point = matrix.at(source_index).at(local_index);
        if (!point.valid || !std::isfinite(point.arrival_ns) || !std::isfinite(point.slew_ns)) {
          continue;
        }
        pushed_matrix = true;
        emit_state(analysis, source_index, local_index, point);
      }
    }
    if (pushed_matrix) {
      continue;
    }
    const auto& states = analysis == FastStaAnalysisKind::kEarly ? node.side().early_timing : node.side().late_timing;
    for (std::size_t local_index = 0U; local_index < states.size(); ++local_index) {
      const auto& point = states.at(local_index);
      const auto source_index = point.launch_clock_transition == FastStaTransition::kRise ? 0U : 1U;
      emit_state(analysis, source_index, local_index, point);
    }
  }
}

auto buildClockGraphNode(const FastStaContext& context, FastStaNodeId node_id, FastStaNodeId graph_id, bool is_sink, bool include_topology)
    -> FastStaClockGraphNode
{
  const auto& node = context.nodes.at(node_id);
  FastStaClockGraphNode fact;
  fact.id = graph_id;
  fact.name = node.name();
  if (include_topology) {
    fact.instance_name = node.instName();
    fact.pin_name = node.pinName().empty() ? node.portName() : node.pinName();
    fact.cell_master = node.cellMaster();
    fact.kind = toClockPointKind(node.kind);
    fact.location = node.location;
    fact.position_valid = node.location.x_dbu >= 0 && node.location.y_dbu >= 0;
  }
  fact.sink = is_sink;
  fact.inactive = node.clock_inactive;

  FastStaNodeId fallback_parent = kInvalidFastStaNodeId;
  if (include_topology && node.kind == FastStaNodeKind::kBufferOutput) {
    const auto input = context.buffer_input_node_id_by_inst.find(node.instName());
    if (input != context.buffer_input_node_id_by_inst.end()) {
      fallback_parent = input->second;
    }
  } else if (include_topology && node.incoming_net_id < context.nets.size()) {
    fallback_parent = context.nets.at(node.incoming_net_id).driver_node_id;
  }

  if (context.clock_timing_valid) {
    fact.timing_states.reserve(4U);
    visitClockTimingStates(node, [&](FastStaClockGraphTimingState state) {
      if (state.predecessor_node_id == kInvalidFastStaNodeId) {
        state.predecessor_node_id = fallback_parent;
      }
      fact.timing_states.push_back(state);

      const bool source_rise_late = state.analysis == FastStaClockGraphAnalysis::kLate && state.source_transition == FastStaClockGraphTransition::kRise;
      if (source_rise_late && (!fact.arrival_ns.has_value() || state.arrival_ns > *fact.arrival_ns)) {
        fact.arrival_ns = state.arrival_ns;
        fact.slew_ns = state.slew_ns;
      }
    });
    if (!fact.arrival_ns.has_value() && !fact.timing_states.empty()) {
      const auto& fallback = fact.timing_states.front();
      fact.arrival_ns = fallback.arrival_ns;
      fact.slew_ns = fallback.slew_ns;
    }
  }
  return fact;
}

auto finalizeClockGraph(const FastStaContext& context, FastStaClockGraph& graph, const std::unordered_map<FastStaNodeId, FastStaNodeId>& graph_id_by_context_id,
                        const std::vector<FastStaNodeId>& context_id_by_graph_id) -> void
{
  for (auto& node : graph.nodes) {
    for (auto& state : node.timing_states) {
      const auto predecessor = graph_id_by_context_id.find(state.predecessor_node_id);
      state.predecessor_node_id = predecessor == graph_id_by_context_id.end() ? kInvalidFastStaNodeId : predecessor->second;
    }
  }
  std::vector<std::size_t> incoming(graph.nodes.size(), 0U);
  for (const auto& edge : graph.edges) {
    if (edge.to_node_id < incoming.size()) {
      ++incoming.at(edge.to_node_id);
    }
  }
  for (FastStaNodeId graph_id = 0U; graph_id < incoming.size(); ++graph_id) {
    const auto context_id = context_id_by_graph_id.at(graph_id);
    if (incoming.at(graph_id) == 0U || context_id == context.source_node_id) {
      graph.root_node_ids.push_back(graph_id);
    }
  }
  if (graph.root_node_ids.empty() && !graph.nodes.empty()) {
    graph.root_node_ids.push_back(0U);
  }
}

}  // namespace

auto IsNegativeClockCellArc(const FastStaContext& context, FastStaNodeId input_id, FastStaNodeId output_id, const FastStaClockCellArc* resolved) -> bool
{
  if (input_id >= context.nodes.size() || output_id >= context.nodes.size()) {
    return false;
  }
  const auto& output = context.nodes.at(output_id);
  const auto cell = context.liberty_cell_by_master.find(output.cellMaster());
  if (cell == context.liberty_cell_by_master.end()) {
    return false;
  }
  const auto& input = context.nodes.at(input_id);
  const auto& from_port
      = resolved != nullptr && !resolved->from_port.empty() ? resolved->from_port : (input.pinName().empty() ? input.portName() : input.pinName());
  const auto& to_port
      = resolved != nullptr && !resolved->to_port.empty() ? resolved->to_port : (output.pinName().empty() ? output.portName() : output.pinName());
  const bool edge_triggered = resolved == nullptr ? output.clock_edge_triggered : resolved->edge_triggered;
  const auto trigger = resolved == nullptr ? output.clock_trigger_transition : resolved->trigger_transition;
  const auto lookup = FastStaConstraints::caseLookup(context, output.instName());
  const auto active = [&](const FastStaLibertyArc& arc) -> bool {
    return arc.from_port == from_port && arc.to_port == to_port && arc.edge_triggered == edge_triggered
           && (!edge_triggered || arc.trigger_transition == trigger)
           && (arc.when.empty() || FastStaCondition::evaluate(arc.when, lookup) != FastStaLogicValue::kZero);
  };
  const auto negative = [](const FastStaLibertyArc& arc) -> bool { return arc.negative_unate && !arc.positive_unate; };
  if (cell->second.timing_arcs.empty()) {
    return active(cell->second.timing_arc) && negative(cell->second.timing_arc);
  }
  bool found_negative = false;
  for (const auto& arc : cell->second.timing_arcs) {
    if (active(arc)) {
      if (!negative(arc)) {
        return false;
      }
      found_negative = true;
    }
  }
  return found_negative;
}

auto QueryClockElectricalScope(const FastStaContext& context) -> std::optional<FastStaClockElectricalScope>
{
  FastStaClockElectricalScope scope;
  if (const auto* active_scope = activeIndexedClockScope(context); active_scope != nullptr && context.propagate_all_clocks) {
    scope.net_ids = active_scope->electrical_net_ids;
    scope.external_pad_boundary_net_ids = active_scope->electrical_external_pad_boundary_net_ids;
    scope.declaration_only_net_ids = active_scope->electrical_declaration_only_net_ids;
    scope.node_ids.reserve(active_scope->electrical_candidate_node_ids.size());
    for (const auto node_id : active_scope->electrical_candidate_node_ids) {
      const bool inactive = context.clock_timing_valid && context.nodes.at(node_id).clock_inactive;
      if (!inactive) {
        scope.node_ids.push_back(node_id);
      }
    }
    return scope;
  }

  const auto owner = clockOwnerMask(context);
  // Graph-only consumers retain the SDC-resolved electrical scope. The explicit
  // CTS physical view additionally requires ownership of a materialized tree.
  auto included = context.propagate_all_clocks ? std::vector<bool>(context.nodes.size(), false) : owner;
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    included.at(node_id) = included.at(node_id) && context.nodes.at(node_id).domain == FastStaNodeDomain::kClock;
  }
  std::vector<bool> materialized(context.nets.size(), false);
  for (const auto net_id : context.clock_overlay_net_ids) {
    if (net_id >= materialized.size())
      return std::nullopt;
    materialized.at(net_id) = true;
  }
  for (FastStaNetId net_id = 0U; net_id < context.nets.size(); ++net_id) {
    const auto& net = context.nets.at(net_id);
    if (net.domain != FastStaNetDomain::kClock || net.driver_node_id >= owner.size()) {
      continue;
    }
    if (context.propagate_all_clocks && !context.owner_clock_scope_available) {
      // Preserve original declaration facts without borrowing another clock's
      // materialized overlay or its physical ownership certificate.
      if (!materialized.at(net_id))
        scope.declaration_only_net_ids.push_back(net_id);
      continue;
    }
    if (!owner.at(net.driver_node_id))
      continue;
    if (context.propagate_all_clocks && !materialized.at(net_id)) {
      scope.declaration_only_net_ids.push_back(net_id);
      continue;
    }
    if (net.external_pad_boundary)
      scope.external_pad_boundary_net_ids.push_back(net_id);
    else
      scope.net_ids.push_back(net_id);
    included.at(net.driver_node_id) = true;
    // Electrical loading belongs to the selected net even when a preserved
    // boundary pin is not itself an optimizable clock cell.
    for (const auto load_id : context.netLoads(net)) {
      if (load_id >= included.size()) {
        return std::nullopt;
      }
      included.at(load_id) = true;
    }
  }
  for (FastStaNodeId node_id = 0U; node_id < included.size(); ++node_id) {
    // A proven inactive path has no propagated transition to check. Its
    // physical nets and their receiver loads remain in the cap/fanout scope.
    const bool inactive = context.clock_timing_valid && context.nodes.at(node_id).clock_inactive;
    if (included.at(node_id) && !inactive) {
      scope.node_ids.push_back(node_id);
    }
  }
  return scope;
}

auto CollectClockPathLimits(const FastStaContext& context) -> std::optional<FastStaClockPathLimits>
{
  return context.timing_valid ? std::optional{ProjectClockPathLimits(context)} : std::nullopt;
}

static auto projectClockPathLimits(const FastStaContext& context, const auto& relations, std::string_view clock_name) -> FastStaClockPathLimits
{
  FastStaClockPathLimits result;
  std::unordered_map<FastStaNodeId, std::size_t> pins;
  const auto pin = [&](FastStaNodeId id) -> std::size_t {
    const auto [it, inserted] = pins.try_emplace(id, result.pins.size());
    if (inserted) {
      result.pins.push_back(context.nodes[id].name());
    }
    return it->second;
  };
  // Several data transitions/checks can impose the same signed clock bound.
  // Preserve the tightest slack after removing the measured clock insertion.
  result.checks.reserve(relations.size());
  for (const auto& relation : relations) {
    const bool same_clock = [&] {
      if constexpr (std::is_same_v<std::remove_cvref_t<decltype(relation)>, FastStaStoredCheck>) {
        return relation.launchClock(context) == clock_name && relation.captureClock(context) == clock_name;
      } else {
        return relation.launch_clock_name == clock_name && relation.capture_clock_name == clock_name;
      }
    }();
    if (relation.launch_clock_node_id >= context.nodes.size() || relation.capture_clock_node_id >= context.nodes.size() || !same_clock) {
      continue;
    }
    const bool setup = relation.check == FastStaTimingCheckKind::kSetup;
    const auto launch = pin(relation.launch_clock_node_id);
    const auto capture = pin(relation.capture_clock_node_id);
    const double slack = relation.slack_ns + relation.adverse_clock_skew_ns;
    result.checks.push_back(setup ? FastStaClockPathLimit{launch, capture, relation.launch_clock_transition, relation.capture_clock_transition, slack}
                                  : FastStaClockPathLimit{capture, launch, relation.capture_clock_transition, relation.launch_clock_transition, slack,
                                                          FastStaTimingCheckKind::kHold});
  }
  const auto ends = [](const FastStaClockPathLimit& check) { return std::tie(check.late_pin, check.early_pin, check.late_edge, check.early_edge, check.kind); };
  auto& checks = result.checks;
  std::ranges::stable_sort(checks, {}, ends);
  auto output = checks.begin();
  for (const auto& check : checks) {
    if (output == checks.begin() || ends(*std::prev(output)) != ends(check)) {
      *output++ = check;
    } else {
      auto& minimum = std::prev(output)->slack_at_zero_skew_ns;
      minimum = std::min(minimum, check.slack_at_zero_skew_ns);
    }
  }
  checks.erase(output, checks.end());
  return result;
}

auto ProjectClockPathLimits(const FastStaContext& context, std::span<const FastStaTimingRelationFact> relations) -> FastStaClockPathLimits
{
  return projectClockPathLimits(context, relations, context.clock_name);
}

auto ProjectClockPathLimits(const FastStaContext& context) -> FastStaClockPathLimits
{
  return ProjectClockPathLimits(context, context.clock_name);
}

auto ProjectClockPathLimits(const FastStaContext& context, std::string_view clock_name) -> FastStaClockPathLimits
{
  return context.stored_checks.empty() ? projectClockPathLimits(context, context.timing_relations, clock_name)
                                       : projectClockPathLimits(context, context.stored_checks, clock_name);
}

auto CollectClockGraph(const FastStaContext& context, bool include_topology) -> std::optional<FastStaClockGraph>
{
  if (context.propagate_all_clocks && !context.owner_clock_scope_available) {
    return std::nullopt;
  }

  FastStaClockGraph graph;
  graph.clock_name = context.clock_name;
  graph.clock_net_name = context.clock_net_name;
  graph.timing_available = context.clock_timing_valid;
  if (!context.clock_timing_valid) {
    graph.diagnostic = "committed CTS FastSTA clock timing is unavailable";
  }

  if (const auto* active_scope = activeIndexedClockScope(context); active_scope != nullptr) {
    const auto owned_node_count = active_scope->indexed_clock_node_ids.size();
    if (!include_topology) {
      graph.nodes.resize(owned_node_count);
      const auto& ids = active_scope->indexed_clock_node_ids;
      const auto is_owned = [&](FastStaNodeId id) { return std::ranges::binary_search(active_scope->owned_clock_node_ids, id); };
      std::exception_ptr error;
      const auto workers = static_cast<int>(context.worker_count);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && ids.size() > 1024U)
      for (std::ptrdiff_t index = 0; index < std::ssize(ids); ++index) {
        try {
          const auto id = ids[index];
          const bool is_sink
              = std::ranges::binary_search(active_scope->owned_clock_sink_node_ids, id) && isOwnedClockSinkWith(context, id, context.nodes[id], is_owned);
          graph.nodes[index] = buildClockGraphNode(context, id, index, is_sink, false);
        } catch (...) {
#pragma omp critical(icts_clock_graph_query_failure)
          if (!error) {
            error = std::current_exception();
          }
        }
      }
      if (error) {
        std::rethrow_exception(error);
      }
      return graph;
    }
    graph.nodes.reserve(owned_node_count);
    std::unordered_map<FastStaNodeId, FastStaNodeId> graph_id_by_context_id;
    graph_id_by_context_id.reserve(owned_node_count);
    std::vector<FastStaNodeId> context_id_by_graph_id;
    context_id_by_graph_id.reserve(owned_node_count);

    const auto is_owned = [&](FastStaNodeId id) -> bool { return std::ranges::binary_search(active_scope->owned_clock_node_ids, id); };
    for (const auto node_id : active_scope->indexed_clock_node_ids) {
      const auto& node = context.nodes.at(node_id);
      const auto graph_id = static_cast<FastStaNodeId>(graph.nodes.size());
      graph_id_by_context_id.emplace(node_id, graph_id);
      context_id_by_graph_id.push_back(node_id);
      const bool is_sink
          = std::ranges::binary_search(active_scope->owned_clock_sink_node_ids, node_id) && isOwnedClockSinkWith(context, node_id, node, is_owned);
      graph.nodes.push_back(buildClockGraphNode(context, node_id, graph_id, is_sink, include_topology));
    }

    for (const auto net_id : active_scope->indexed_clock_net_ids) {
      const auto& net = context.nets.at(net_id);
      const auto driver_it = graph_id_by_context_id.find(net.driver_node_id);
      if (driver_it == graph_id_by_context_id.end()) {
        continue;
      }
      for (const auto load_id : context.netLoads(net)) {
        const auto load_it = graph_id_by_context_id.find(load_id);
        if (load_it == graph_id_by_context_id.end()) {
          continue;
        }
        graph.edges.push_back(FastStaClockGraphEdge{.from_node_id = driver_it->second,
                                                    .to_node_id = load_it->second,
                                                    .cell_arc = false,
                                                    .negative_unate = false,
                                                    .net_name = net.name(),
                                                    .cell_master = {}});
      }
    }

    for (const auto& edge : active_scope->indexed_cell_edges) {
      const auto from_it = graph_id_by_context_id.find(edge.from_node_id);
      const auto to_it = graph_id_by_context_id.find(edge.to_node_id);
      if (from_it == graph_id_by_context_id.end() || to_it == graph_id_by_context_id.end()) {
        continue;
      }
      graph.edges.push_back(FastStaClockGraphEdge{.from_node_id = from_it->second,
                                                  .to_node_id = to_it->second,
                                                  .cell_arc = true,
                                                  .negative_unate = edge.negative_unate,
                                                  .net_name = {},
                                                  .cell_master = edge.cell_master});
    }

    finalizeClockGraph(context, graph, graph_id_by_context_id, context_id_by_graph_id);
    return graph;
  }

  const auto owned_nodes = clockOwnerMask(context, false);
  const std::unordered_set<FastStaNodeId> owned_sinks(context.owned_clock_sink_node_ids.begin(), context.owned_clock_sink_node_ids.end());
  std::vector<bool> included(context.nodes.size(), false);
  std::unordered_map<FastStaNodeId, FastStaNodeId> graph_id_by_context_id;
  std::vector<FastStaNodeId> context_id_by_graph_id;
  const auto is_owned = [&](FastStaNodeId id) -> bool { return owned_nodes.at(id); };

  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    const auto& node = context.nodes.at(node_id);
    if (node.domain != FastStaNodeDomain::kClock || (context.owner_clock_scope_available && !owned_nodes.at(node_id))) {
      continue;
    }
    included.at(node_id) = true;
    const auto graph_id = static_cast<FastStaNodeId>(graph.nodes.size());
    graph_id_by_context_id.emplace(node_id, graph_id);
    context_id_by_graph_id.push_back(node_id);
    const bool is_sink = context.owner_clock_scope_available ? (owned_sinks.contains(node_id) && isOwnedClockSinkWith(context, node_id, node, is_owned))
                                                             : node.kind == FastStaNodeKind::kSink;
    graph.nodes.push_back(buildClockGraphNode(context, node_id, graph_id, is_sink, include_topology));
  }

  if (!include_topology) {
    return graph;
  }
  std::unordered_set<std::uint64_t> cell_edge_keys;
  for (const auto& net : context.nets) {
    if (net.domain != FastStaNetDomain::kClock || net.driver_node_id >= included.size() || !included.at(net.driver_node_id)) {
      continue;
    }
    const auto driver_graph_id = graph_id_by_context_id.at(net.driver_node_id);
    for (const auto load_id : context.netLoads(net)) {
      if (load_id >= included.size() || !included.at(load_id)) {
        continue;
      }
      graph.edges.push_back(FastStaClockGraphEdge{.from_node_id = driver_graph_id,
                                                  .to_node_id = graph_id_by_context_id.at(load_id),
                                                  .cell_arc = false,
                                                  .negative_unate = false,
                                                  .net_name = net.name(),
                                                  .cell_master = {}});
    }
  }

  const auto append_cell_edge = [&](FastStaNodeId from_id, FastStaNodeId to_id, const std::string& cell_master, const auto& polarity) -> void {
    if (from_id >= included.size() || to_id >= included.size() || !included.at(from_id) || !included.at(to_id)) {
      return;
    }
    const auto key = (static_cast<std::uint64_t>(from_id) << 32U) | static_cast<std::uint64_t>(to_id);
    if (!cell_edge_keys.insert(key).second) {
      return;
    }
    graph.edges.push_back(FastStaClockGraphEdge{.from_node_id = graph_id_by_context_id.at(from_id),
                                                .to_node_id = graph_id_by_context_id.at(to_id),
                                                .cell_arc = true,
                                                .negative_unate = polarity(),
                                                .net_name = {},
                                                .cell_master = cell_master});
  };
  for (const auto& [output_id, arcs] : context.clock_cell_inputs_by_output) {
    if (output_id < context.nodes.size()) {
      for (const auto& arc : arcs) {
        append_cell_edge(arc.input_node_id, output_id, context.nodes.at(output_id).cellMaster(),
                         [&]() -> bool { return IsNegativeClockCellArc(context, arc.input_node_id, output_id, &arc); });
      }
    }
  }
  for (const auto& [instance, output_id] : context.buffer_output_node_id_by_inst) {
    if (context.clock_cell_inputs_by_output.contains(output_id)) {
      continue;
    }
    const auto input = context.buffer_input_node_id_by_inst.find(instance);
    if (input != context.buffer_input_node_id_by_inst.end() && output_id < context.nodes.size()) {
      append_cell_edge(input->second, output_id, context.nodes.at(output_id).cellMaster(),
                       [&]() -> bool { return IsNegativeClockCellArc(context, input->second, output_id); });
    }
  }

  finalizeClockGraph(context, graph, graph_id_by_context_id, context_id_by_graph_id);
  return graph;
}

auto ResolveClockArcCell(const FastStaContext& context, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                         const std::string& output_port, FastStaLibertyCell& out) -> bool
{
  if (context.wrapper == nullptr || inst_name.empty()) {
    return false;
  }
  auto cell = FastStaLiberty::extractCellArc(*context.wrapper, cell_master, input_port, output_port);
  if (!cell) {
    return false;
  }
  if (cell->clock_gate.has_value() && FastStaConstraints::gateActive(context, inst_name, *cell->clock_gate) == FastStaLogicValue::kZero) {
    return false;
  }
  const auto lookup = FastStaConstraints::caseLookup(context, inst_name);
  const auto matches_arc
      = [&](const FastStaLibertyArc& arc) -> bool { return !arc.edge_triggered && arc.from_port == input_port && arc.to_port == output_port; };
  std::vector<FastStaLibertyArc> active_arcs;
  if (cell->timing_arcs.empty()) {
    if (!matches_arc(cell->timing_arc)) {
      return false;
    }
    const auto status = FastStaCondition::evaluate(cell->timing_arc.when, lookup);
    if (status == FastStaLogicValue::kInvalid || status == FastStaLogicValue::kZero) {
      return false;
    }
    active_arcs.push_back(cell->timing_arc);
  } else {
    for (const auto& arc : cell->timing_arcs) {
      if (matches_arc(arc) && FastStaCondition::evaluate(arc.when, lookup) == FastStaLogicValue::kInvalid) {
        return false;
      }
    }
    const auto selection = SelectArcIndexes(
        *cell, [&](const auto& arc) -> bool { return matches_arc(arc) && FastStaCondition::evaluate(arc.when, lookup) != FastStaLogicValue::kZero; });
    active_arcs.reserve(selection.indexes.size());
    for (const auto index : selection.indexes) {
      active_arcs.push_back(cell->timing_arcs.at(index));
    }
  }
  if (active_arcs.empty()) {
    return false;
  }
  const bool positive = active_arcs.front().positive_unate;
  const auto has_edge_tables = [](const FastStaLibertyArc& arc, FastStaTransition transition) -> bool {
    const auto matches = [transition](const auto& table) -> bool { return table.transition == transition; };
    return std::ranges::any_of(arc.delay_tables, matches) && std::ranges::any_of(arc.slew_tables, matches);
  };
  bool has_rise = false;
  bool has_fall = false;
  std::optional<std::size_t> full_arc_index;
  for (std::size_t index = 0U; index < active_arcs.size(); ++index) {
    auto& arc = active_arcs.at(index);
    if (arc.edge_triggered || (arc.rise_only && arc.fall_only) || arc.positive_unate == arc.negative_unate || arc.positive_unate != positive
        || arc.delay_tables.empty() || arc.slew_tables.empty()) {
      return false;
    }
    const bool arc_rise = !arc.fall_only && has_edge_tables(arc, FastStaTransition::kRise);
    const bool arc_fall = !arc.rise_only && has_edge_tables(arc, FastStaTransition::kFall);
    if ((!arc.fall_only && !arc_rise) || (!arc.rise_only && !arc_fall)) {
      return false;
    }
    has_rise |= arc_rise;
    has_fall |= arc_fall;
    if (!full_arc_index.has_value() && arc_rise && arc_fall) {
      full_arc_index = index;
    }
    arc.conditional = false;
  }
  if (!has_rise || !has_fall) {
    return false;
  }
  cell->timing_arcs = std::move(active_arcs);
  cell->timing_arc = cell->timing_arcs.at(full_arc_index.value_or(0U));
  out = std::move(*cell);
  return true;
}

auto ResolveClockRootCell(const FastStaContext& context, const std::string& output_pin) -> std::optional<FastStaClockRootCell>
{
  const auto output_id = context.findNodeId(output_pin);
  const auto inputs = context.clock_cell_inputs_by_output.find(output_id);
  // With several clock inputs, only the propagated timing knows which one is active.
  if (context.wrapper == nullptr || output_id >= context.nodes.size() || inputs == context.clock_cell_inputs_by_output.end() || inputs->second.size() != 1U) {
    return std::nullopt;
  }
  const auto& arc = inputs->second.front();
  if (arc.input_node_id >= context.nodes.size() || context.nodes.at(arc.input_node_id).clock_inactive) {
    return std::nullopt;
  }
  const auto& output = context.nodes.at(output_id);
  FastStaClockRootCell root{.input_pin = context.nodes.at(arc.input_node_id).name(), .cell = {}};
  if (!arc.edge_triggered) {
    return ResolveClockArcCell(context, output.instName(), output.cellMaster(), arc.from_port, arc.to_port, root.cell) ? std::optional{std::move(root)}
                                                                                                                       : std::nullopt;
  }
  auto launch = FastStaLiberty::extractLaunchArc(*context.wrapper, output.cellMaster(), arc.from_port, arc.to_port, arc.trigger_transition);
  if (!launch) {
    return std::nullopt;
  }
  const auto lookup = FastStaConstraints::caseLookup(context, output.instName());
  std::vector<FastStaLibertyArc> active;
  for (auto& variant : launch->timing_arcs) {
    if (FastStaCondition::evaluate(variant.when, lookup) == FastStaLogicValue::kZero) {
      continue;
    }
    // Both output edges follow the trigger edge, whatever sense Liberty declares.
    variant.positive_unate = true;
    variant.negative_unate = false;
    variant.conditional = false;
    active.push_back(std::move(variant));
  }
  if (active.empty()) {
    return std::nullopt;
  }
  launch->timing_arc = active.front();
  launch->timing_arcs = std::move(active);
  root.cell = std::move(*launch);
  return root;
}

auto QueryCapStatus(const FastStaContext& context, FastStaNetId net_id) -> std::optional<FastStaCapStatus>
{
  if (!context.clock_timing_valid || net_id >= context.nets.size() || !context.nets.at(net_id).parasiticValid()) {
    return std::nullopt;
  }
  const auto& net = context.nets.at(net_id);
  // Spatial clock routing checks the full late load, including the extra
  // coplanar coupling share. Isolated contexts retain their nominal load rule.
  const bool spatial = context.clock_wire_occupancy != nullptr;
  constexpr std::size_t late_analysis = 1U;
  double load_cap = 0.0;
  std::optional<double> tightest_limit;
  std::optional<double> tightest_driver_limit;
  bool violated = false;
  bool from_master = false;
  bool forced_driver = false;
  const auto& driver = context.nodes.at(net.driver_node_id);
  const bool clock_path = net.domain == FastStaNetDomain::kClock;
  const bool clock_scoped = context.electrical_limits && context.electrical_limits->clockScoped(SdcElectricalRule::kCapacitance, clock_path);
  std::array<std::optional<NetCapLimit>, 2U> common_limits{};
  for (std::size_t analysis = spatial ? late_analysis : 0U; analysis < std::tuple_size_v<FastStaTimingPiModels>; ++analysis) {
    const double coupled_share = !spatial && analysis == late_analysis ? net.lateralCapPf() : 0.0;
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      const auto& pi = net.driverPi(analysis, edge);
      const double cap = pi.near_cap_pf + pi.far_cap_pf - coupled_share;
      load_cap = std::max(load_cap, cap);
      const auto compare = [&](std::string_view clock) -> void {
        auto& cached = common_limits.at(edge);
        if (clock_scoped || !cached) {
          cached = ResolveNetCapLimit(context, net, clock, clock_path, edge);
        }
        const auto& limits = *cached;
        tightest_driver_limit = TighterElectricalLimit(tightest_driver_limit, limits.driver.value);
        forced_driver |= limits.driver.forced;
        if (limits.net.value) {
          if (!tightest_limit || *limits.net.value < *tightest_limit) {
            tightest_limit = limits.net.value;
            from_master = limits.net.from_liberty;
          }
          violated |= cap > *limits.net.value;
        }
      };
      if (!clock_scoped || clock_path) {
        compare(driver.side().clock_name);
      } else {
        FastStaTimingPoint scratch;
        const auto states = context.logicTimingSources(net.driver_node_id, analysis != late_analysis, edge, scratch);
        if (states.empty()) {
          const auto point = context.nodeTiming(net.driver_node_id, analysis != late_analysis).at(edge);
          compare(point.clockName());
        } else {
          for (const auto& state : states) {
            compare(state.clockName());
          }
        }
      }
    }
  }
  return FastStaCapStatus{.net_id = net_id,
                          .net_name = net.name(),
                          .load_cap_pf = load_cap,
                          .max_cap_pf = tightest_limit.value_or(0.0),
                          .violated = violated,
                          .constraint_available = tightest_limit.has_value(),
                          .limit_from_master = from_master,
                          .coplanar_miller_cap_pf = spatial ? std::optional{net.lateralCapPf()} : std::nullopt,
                          .driver_max_cap_pf = tightest_driver_limit,
                          .driver_limit_forced = forced_driver};
}

auto QueryFanoutStatus(const FastStaContext& context, FastStaNetId net_id) -> std::optional<FastStaFanoutStatus>
{
  if (!context.clock_timing_valid || net_id >= context.nets.size())
    return std::nullopt;
  const auto& net = context.nets.at(net_id);
  if (net.clockState().ignore_terminals.size() > std::numeric_limits<std::size_t>::max() - context.netLoads(net).size()) {
    return std::nullopt;
  }
  const auto fanout = context.netLoads(net).size() + net.clockState().ignore_terminals.size();
  return FastStaFanoutStatus{.net_id = net_id,
                             .net_name = net.name(),
                             .fanout = fanout,
                             .max_fanout = net.maxFanout(),
                             .violated = net.maxFanout() > 0.0 && static_cast<double>(fanout) > net.maxFanout(),
                             .constraint_available = net.maxFanout() > 0.0};
}

auto QuerySlewStatus(const FastStaContext& context, FastStaNodeId node_id, LibertyElectricalLookup* lookup, bool include_name)
    -> std::optional<FastStaSlewStatus>
{
  if (!context.clock_timing_valid || node_id >= context.nodes.size()) {
    return std::nullopt;
  }
  const auto& node = context.nodes.at(node_id);
  std::array<std::optional<double>, 2U> slew_by_edge{};
  ElectricalEdgeLimits limits_by_edge{};
  std::optional<double> budget;
  bool violated = false;
  double worst_excess = -std::numeric_limits<double>::infinity();
  double best_ratio = -std::numeric_limits<double>::infinity();
  double reported_slew = 0.0;
  std::optional<double> reported_limit;
  bool reported_from_master = false;
  const bool clock_path = node.domain == FastStaNodeDomain::kClock;
  const bool clock_scoped = context.electrical_limits && context.electrical_limits->clockScoped(SdcElectricalRule::kTransition, clock_path);
  std::array<std::optional<ResolvedElectricalLimit>, 2U> common_limits{};
  const auto compare = [&](const auto& point, std::size_t edge) -> void {
    if (!point.valid) {
      return;
    }
    const auto clock = point.clockName().empty() && clock_path ? std::string_view(node.side().clock_name) : std::string_view(point.clockName());
    auto& cached = common_limits.at(edge);
    if (clock_scoped || !cached) {
      cached = ResolvePinSlewLimit(context, node, clock, clock_path, edge, lookup);
    }
    const auto& limit = *cached;
    slew_by_edge[edge] = std::max(slew_by_edge[edge].value_or(0.0), point.slew_ns);
    limits_by_edge[edge] = TighterElectricalLimit(limits_by_edge[edge], limit.value);
    if (clock_path && !node.top_level) {
      auto target = limit.value;
      if (context.clock_slew_targets_ns) {
        const auto declared = context.clock_slew_targets_ns->find(std::string(clock));
        if (declared != context.clock_slew_targets_ns->end()) {
          target = TighterElectricalLimit(target, UsableElectricalLimit(declared->second));
        }
      }
      budget = TighterElectricalLimit(budget, target);
    }
    if (limit.value) {
      const double excess = point.slew_ns - *limit.value;
      const double ratio = *limit.value == 0.0 ? 0.0 : point.slew_ns / *limit.value;
      if ((excess > 0.0 && (!violated || excess > worst_excess))
          || (!violated && (!reported_limit || ratio > best_ratio || (ratio == best_ratio && point.slew_ns > reported_slew)))) {
        reported_slew = point.slew_ns;
        reported_limit = limit.value;
        reported_from_master = limit.from_liberty;
        worst_excess = excess;
        best_ratio = ratio;
      }
      violated |= excess > 0.0;
    } else if (!reported_limit) {
      reported_slew = std::max(reported_slew, point.slew_ns);
    }
  };
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    if (clock_path) {
      for (const auto* matrix : {&node.side().clock_early_timing, &node.side().clock_late_timing}) {
        for (const auto& row : matrix->values()) {
          compare(row.at(edge), edge);
        }
      }
      for (const auto& matrix : node.side().clock_worst_slew_timing) {
        for (const auto& row : matrix) {
          compare(row.at(edge), edge);
        }
      }
    } else {
      for (const bool early : {true, false}) {
        FastStaTimingPoint scratch;
        for (const auto& point : context.logicTimingSources(node_id, early, edge, scratch)) {
          compare(point, edge);
        }
      }
    }
    if (!slew_by_edge[edge]) {
      compare(context.nodeTiming(node_id, true).at(edge), edge);
      compare(context.nodeTiming(node_id, false).at(edge), edge);
    }
    if (!slew_by_edge[edge] && clock_path) {
      limits_by_edge[edge] = ResolvePinSlewLimit(context, node, node.side().clock_name, true, edge).value;
    }
  }
  if (!slew_by_edge[0] && !slew_by_edge[1]) {
    return std::nullopt;
  }
  return FastStaSlewStatus{.node_id = node_id,
                           .node_name = include_name ? node.name() : std::string{},
                           .role = toSlewRole(node.kind),
                           .slew_ns = reported_slew,
                           .max_slew_ns = reported_limit.value_or(0.0),
                           .clock_slew_budget_ns = budget.value_or(0.0),
                           .violated = violated,
                           .constraint_available = limits_by_edge[0].has_value() || limits_by_edge[1].has_value(),
                           .limit_from_master = reported_from_master,
                           .slew_by_edge_ns = slew_by_edge,
                           .max_slew_by_edge_ns = {limits_by_edge[0].value_or(0.0), limits_by_edge[1].value_or(0.0)},
                           .limit_available_by_edge = {limits_by_edge[0].has_value(), limits_by_edge[1].has_value()}};
}

auto CollectParasiticNetFacts(const FastStaContext& context) -> std::vector<FastStaParasiticNetFact>
{
  std::vector<FastStaParasiticNetFact> facts;
  facts.reserve(context.nets.size());
  for (const auto& net : context.nets) {
    if (!net.parasiticValid() || net.driver_node_id >= context.nodes.size()) {
      continue;
    }
    FastStaParasiticNetFact fact;
    fact.net_name = net.name();
    fact.driver_pin_name = context.nodes.at(net.driver_node_id).name();
    fact.load_pin_names.reserve(context.netLoads(net).size());
    for (const auto load_node_id : context.netLoads(net)) {
      if (load_node_id < context.nodes.size()) {
        fact.load_pin_names.push_back(context.nodes.at(load_node_id).name());
      }
    }
    std::optional<FastStaNet> materialized;
    if (net.reducedSignal()) {
      materialized = net;
      if (!FastStaParasitics::materializeSignalNet(context, *materialized)) {
        throw std::logic_error("FastSTA cannot reconstruct imported signal RC: " + net.name());
      }
    }
    const auto& parasitic = materialized ? materialized->parasitic() : net.parasitic();
    fact.nodes.reserve(parasitic.rc_nodes.size());
    for (const auto& rc_node : parasitic.rc_nodes) {
      FastStaParasiticNodeFact node_fact;
      node_fact.node_name = FastStaRcNodeName(net.name(), rc_node);
      node_fact.location = rc_node.location;
      node_fact.routing_layer = rc_node.details().routing_layer;
      node_fact.capacitance_pf = rc_node.details().cap_pf;
      node_fact.wire_capacitance_pf = rc_node.wire_cap_pf;
      node_fact.pin_capacitance_pf = rc_node.pin_cap_pf;
      auto terminal_ids = rc_node.details().terminals;
      if (rc_node.terminal_node_id != kInvalidFastStaNodeId) {
        terminal_ids.push_back(rc_node.terminal_node_id);
      }
      for (auto& id : terminal_ids) {
        id = net.resolveRcTerminal(id, context.netLoads(net));
      }
      std::ranges::sort(terminal_ids);
      terminal_ids.erase(std::ranges::unique(terminal_ids).begin(), terminal_ids.end());
      for (const auto terminal_id : terminal_ids) {
        if (terminal_id < context.nodes.size()) {
          node_fact.terminal_pin_names.push_back(context.nodes.at(terminal_id).name());
        }
      }
      fact.nodes.push_back(std::move(node_fact));
    }
    fact.edges.reserve(parasitic.rc_edges.size());
    for (const auto& edge : parasitic.rc_edges) {
      if (edge.from < fact.nodes.size() && edge.to < fact.nodes.size()) {
        fact.edges.push_back(FastStaParasiticEdgeFact{.source_node_index = edge.from,
                                                      .target_node_index = edge.to,
                                                      .resistance_ohm = edge.resistance_ohm,
                                                      .capacitance_pf = edge.capacitance_pf,
                                                      .ground_capacitance_pf = edge.ground_capacitance_pf,
                                                      .coupling_capacitance_pf = edge.coupling_capacitance_pf});
      }
    }
    facts.push_back(std::move(fact));
  }
  std::ranges::sort(facts, {}, &FastStaParasiticNetFact::net_name);
  return facts;
}

}  // namespace icts::fast_sta

namespace icts {

auto FastStaClockPinTiming::active() const -> bool
{
  return node != nullptr && !node->clock_inactive;
}

auto FastStaClockPinTiming::name() const -> std::string
{
  return node != nullptr ? node->name() : std::string{};
}

auto FastStaClockPinTiming::visitStates(const std::function<void(const FastStaClockGraphTimingState&)>& visit) const -> void
{
  if (active()) {
    fast_sta::visitClockTimingStates(*node, visit);
  }
}

FastStaClockTimingView::FastStaClockTimingView(const FastStaContext& context) : _context(&context), _scope(fast_sta::activeIndexedClockScope(context))
{
  if (_scope != nullptr) {
    _indexed_nodes.resize(context.nodes.size());
    _owned_nodes.resize(context.nodes.size());
    _owned_sinks.resize(context.nodes.size());
    for (const auto id : _scope->indexed_clock_node_ids) {
      _indexed_nodes[id] = true;
    }
    for (const auto id : _scope->owned_clock_node_ids) {
      if (id < _owned_nodes.size()) {
        _owned_nodes[id] = true;
      }
    }
    for (const auto id : _scope->owned_clock_sink_node_ids) {
      if (id < _owned_sinks.size()) {
        _owned_sinks[id] = true;
      }
    }
  } else if (context.owner_clock_scope_available) {
    _owned_nodes = fast_sta::clockOwnerMask(context);
    _owned_sinks = fast_sta::clockOwnerMask(context, true);
  }
}

auto FastStaClockTimingView::isOwned(FastStaNodeId id) const -> bool
{
  return id < _owned_nodes.size() && _owned_nodes[id];
}

auto FastStaClockTimingView::isSink(FastStaNodeId id) const -> bool
{
  const auto& node = _context->nodes[id];
  if (!_context->owner_clock_scope_available) {
    return node.kind == FastStaNodeKind::kSink;
  }
  return _owned_sinks[id] && fast_sta::isOwnedClockSinkWith(*_context, id, node, [&](FastStaNodeId output) { return isOwned(output); });
}

auto FastStaClockTimingView::find(const std::string& name) const -> FastStaClockPinTiming
{
  const auto id = nodeId(name);
  if (id >= _context->nodes.size()) {
    return {};
  }
  const auto& node = _context->nodes[id];
  if (_scope != nullptr ? !_indexed_nodes[id] : (node.domain != FastStaNodeDomain::kClock || (_context->owner_clock_scope_available && !isOwned(id)))) {
    return {};
  }
  return {&node, isSink(id)};
}

auto FastStaClockTimingView::nodeId(const std::string& name) const -> FastStaNodeId
{
  return _context->findNodeId(name);
}

auto FastStaClockTimingView::netId(const std::string& name) const -> FastStaNetId
{
  return _context->findNetId(name);
}

auto FastStaClockTimingView::visitSinks(const std::function<void(FastStaClockPinTiming)>& visit) const -> void
{
  if (_scope != nullptr) {
    // Both rosters are sorted by context ID, which is the graph's node order.
    for (const auto id : _scope->owned_clock_sink_node_ids) {
      if (id < _indexed_nodes.size() && _indexed_nodes[id] && !_context->nodes[id].clock_inactive && isSink(id)) {
        visit({&_context->nodes[id], true});
      }
    }
    return;
  }
  for (FastStaNodeId id = 0; id < _context->nodes.size(); ++id) {
    const auto& node = _context->nodes[id];
    if (node.domain == FastStaNodeDomain::kClock && !node.clock_inactive && (!_context->owner_clock_scope_available || isOwned(id)) && isSink(id)) {
      visit({&node, true});
    }
  }
}

}  // namespace icts
