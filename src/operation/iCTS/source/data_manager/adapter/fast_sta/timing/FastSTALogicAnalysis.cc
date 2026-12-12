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
 * @file FastSTALogicAnalysis.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Build logic traversal and publish signed timing relations and summaries.
 */

#include "FastSTALogicAnalysis.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTAEvents.hh"
#include "FastSTALiberty.hh"
#include "FastSTATiming.hh"
#include "FastSTATimingLookup.hh"
#include "TimingConstraints.hh"
#include "timing/FastSTAElectrical.hh"

namespace icts {
namespace fast_sta {

namespace {

// Combinational loops cannot be ordered for timing propagation. A loop in the
// netlist (for example a gate whose output feeds its own input) is a design
// defect, but it must not abort timing for the whole clock: the standard
// treatment is to find the back edge that closes each loop, disable it, and
// propagate on the remaining acyclic graph.
//
// Back edges are found with a depth-first search over the logic nodes, marking
// nodes gray while they sit on the current search path and black once their
// subtree is finished. An edge reaching a gray node closes a loop. Removal is
// deliberately confined to those edges: the graph is only relaxed as far as
// needed to become orderable, so an acyclic design is never affected.
auto CollectLoopClosingEdges(const FastStaContext& context, const std::vector<std::vector<LogicEdge>>& outgoing,
                             std::set<std::pair<FastStaNodeId, std::size_t>>& disabled_edges) -> void
{
  enum class VisitState : unsigned char
  {
    kUnvisited,
    kOnPath,
    kFinished
  };
  std::vector<VisitState> state(context.nodes.size(), VisitState::kUnvisited);
  // Explicit stack keeps deeply chained logic graphs off the call stack.
  std::vector<std::pair<FastStaNodeId, std::size_t>> pending;
  const auto is_logic = [&](FastStaNodeId node_id) -> bool { return context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic; };
  for (FastStaNodeId root_id = 0U; root_id < context.nodes.size(); ++root_id) {
    if (!is_logic(root_id) || state.at(root_id) != VisitState::kUnvisited) {
      continue;
    }
    state.at(root_id) = VisitState::kOnPath;
    pending.emplace_back(root_id, 0U);
    while (!pending.empty()) {
      auto& entry = pending.back();
      const auto node_id = entry.first;
      const auto& edges = outgoing.at(node_id);
      if (entry.second >= edges.size()) {
        state.at(node_id) = VisitState::kFinished;
        pending.pop_back();
        continue;
      }
      const auto edge_index = entry.second++;
      const auto to_node_id = edges.at(edge_index).to_node_id;
      if (to_node_id >= context.nodes.size()) {
        continue;
      }
      switch (state.at(to_node_id)) {
        case VisitState::kOnPath:
          disabled_edges.emplace(node_id, edge_index);
          break;
        case VisitState::kFinished:
          break;
        case VisitState::kUnvisited:
          state.at(to_node_id) = VisitState::kOnPath;
          pending.emplace_back(to_node_id, 0U);
          break;
      }
    }
  }
}

template <typename Visitor>
auto VisitLogicEdges(const FastStaContext& context, const Visitor& visit, std::string& diagnostic) -> bool
{
  for (std::size_t index = 0U; index < context.timing_arcs.size(); ++index) {
    const auto& arc = context.timing_arcs.at(index);
    if (arc.from_node_id >= context.nodes.size() || arc.to_node_id >= context.nodes.size()) {
      diagnostic = "timing_arc_node_id_out_of_range";
      return false;
    }
    if (context.nodes.at(arc.to_node_id).domain != FastStaNodeDomain::kLogic) {
      continue;
    }
    if (!visit(arc.from_node_id, LogicEdge{.to_node_id = arc.to_node_id, .model_index = index, .net = false})) {
      return false;
    }
  }
  for (std::size_t index = 0U; index < context.nets.size(); ++index) {
    const auto& net = context.nets.at(index);
    if (net.domain != FastStaNetDomain::kLogic) {
      continue;
    }
    if (net.driver_node_id >= context.nodes.size() || !net.parasitic.valid) {
      diagnostic = "logic_net_parasitic_unavailable:" + net.name;
      return false;
    }
    for (std::size_t load_index = 0U; load_index < net.load_node_ids.size(); ++load_index) {
      const auto load_id = net.load_node_ids.at(load_index);
      if (load_id >= context.nodes.size()) {
        diagnostic = "logic_net_node_id_out_of_range:" + net.name;
        return false;
      }
      if (context.nodes.at(load_id).domain != FastStaNodeDomain::kLogic) {
        continue;
      }
      if (!visit(net.driver_node_id, LogicEdge{.to_node_id = load_id, .model_index = index, .load_index = load_index, .net = true})) {
        return false;
      }
    }
  }
  return true;
}

auto makeLogicOrder(const FastStaContext& context, std::vector<std::vector<LogicEdge>>& outgoing, std::vector<std::size_t>& indegree, std::string& diagnostic,
                    std::size_t& disabled_loop_edge_count) -> std::vector<FastStaNodeId>
{
  outgoing.resize(context.nodes.size());
  indegree.assign(context.nodes.size(), 0U);
  std::size_t logic_node_count = 0U;
  for (const auto& node : context.nodes) {
    logic_node_count += node.domain == FastStaNodeDomain::kLogic ? 1U : 0U;
  }
  std::vector<std::size_t> remaining(context.nodes.size(), 0U);
  if (!VisitLogicEdges(
          context,
          [&](FastStaNodeId from, const LogicEdge& edge) -> bool {
            outgoing.at(from).push_back(edge);
            ++indegree.at(edge.to_node_id);
            if (context.nodes.at(from).domain == FastStaNodeDomain::kLogic) {
              ++remaining.at(edge.to_node_id);
            }
            return true;
          },
          diagnostic)) {
    return {};
  }
  std::priority_queue<FastStaNodeId, std::vector<FastStaNodeId>, std::greater<>> ready;
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    if (context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic && remaining.at(node_id) == 0U) {
      ready.push(node_id);
    }
  }
  std::vector<FastStaNodeId> order;
  order.reserve(logic_node_count);
  std::size_t logic_ordered_count = 0U;
  std::set<std::pair<FastStaNodeId, std::size_t>> disabled_edges;
  while (true) {
    while (!ready.empty()) {
      const auto node_id = ready.top();
      ready.pop();
      if (context.nodes.at(node_id).domain != FastStaNodeDomain::kLogic) {
        continue;
      }
      order.push_back(node_id);
      ++logic_ordered_count;
      const auto& edges = outgoing.at(node_id);
      for (std::size_t edge_index = 0U; edge_index < edges.size(); ++edge_index) {
        if (disabled_edges.contains(std::make_pair(node_id, edge_index))) {
          continue;
        }
        const auto to_node_id = edges.at(edge_index).to_node_id;
        if (--remaining.at(to_node_id) == 0U) {
          ready.push(to_node_id);
        }
      }
    }
    if (logic_ordered_count == logic_node_count) {
      disabled_loop_edge_count = disabled_edges.size();
      return order;
    }
    // The ordering stalled, so the remaining nodes sit on at least one loop.
    // Disable the back edges that close those loops and order again.
    const auto disabled_before = disabled_edges.size();
    CollectLoopClosingEdges(context, outgoing, disabled_edges);
    if (disabled_edges.size() == disabled_before) {
      // No back edge could be identified. A stall without a closing edge means
      // an unprocessed edge still feeds a node that can never be released; that
      // is a domain-crossing edge, not a loop, so report which one it is.
      std::size_t mixed_domain_edges = 0U;
      std::string mixed_domain_samples;
      for (FastStaNodeId source_id = 0U; source_id < context.nodes.size(); ++source_id) {
        const auto& source = context.nodes.at(source_id);
        const auto& edges = outgoing.at(source_id);
        for (std::size_t edge_index = 0U; edge_index < edges.size(); ++edge_index) {
          const auto to_node_id = edges.at(edge_index).to_node_id;
          if (disabled_edges.contains(std::make_pair(source_id, edge_index)) || remaining.at(to_node_id) == 0U) {
            continue;
          }
          const auto& sink = context.nodes.at(to_node_id);
          if (source.domain == sink.domain) {
            continue;
          }
          if (mixed_domain_edges < 4U) {
            mixed_domain_samples += ':';
            mixed_domain_samples += source.name;
            mixed_domain_samples += "->";
            mixed_domain_samples += sink.name;
          }
          ++mixed_domain_edges;
        }
      }
      if (mixed_domain_edges > 0U) {
        diagnostic = "logic_ordering_stalled_on_mixed_domain_edges:";
        diagnostic += std::to_string(mixed_domain_edges);
        diagnostic += mixed_domain_samples;
      } else {
        diagnostic = "logic_timing_graph_contains_cycle:";
        diagnostic += std::to_string(logic_ordered_count);
        diagnostic += '/';
        diagnostic += std::to_string(logic_node_count);
      }
      return {};
    }
    std::ranges::fill(remaining, 0U);
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      if (context.nodes.at(node_id).domain != FastStaNodeDomain::kLogic) {
        continue;
      }
      const auto& edges = outgoing.at(node_id);
      for (std::size_t edge_index = 0U; edge_index < edges.size(); ++edge_index) {
        if (disabled_edges.contains(std::make_pair(node_id, edge_index))) {
          continue;
        }
        ++remaining.at(edges.at(edge_index).to_node_id);
      }
    }
    order.clear();
    logic_ordered_count = 0U;
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      if (context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic && remaining.at(node_id) == 0U) {
        ready.push(node_id);
      }
    }
  }
}

auto makeLogicTraversal(const FastStaContext& context, const std::vector<FastStaNodeId>& order, const std::vector<std::vector<LogicEdge>>& outgoing)
    -> LogicTraversal
{
  LogicTraversal traversal;
  traversal.incoming.resize(context.nodes.size());
  std::vector<std::size_t> node_level(context.nodes.size(), 0U);
  std::size_t maximum_level = 0U;
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    if (context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic) {
      continue;
    }
    for (const auto& edge : outgoing.at(node_id)) {
      traversal.incoming.at(edge.to_node_id).emplace_back(node_id, edge);
    }
  }
  for (const auto node_id : order) {
    for (const auto& edge : outgoing.at(node_id)) {
      traversal.incoming.at(edge.to_node_id).emplace_back(node_id, edge);
      node_level.at(edge.to_node_id) = std::max(node_level.at(edge.to_node_id), node_level.at(node_id) + 1U);
      maximum_level = std::max(maximum_level, node_level.at(edge.to_node_id));
    }
  }
  for (auto& node_incoming : traversal.incoming) {
    std::ranges::sort(node_incoming, [](const auto& lhs, const auto& rhs) -> bool {
      return std::tuple(lhs.first, lhs.second.net, lhs.second.model_index, lhs.second.load_index)
             < std::tuple(rhs.first, rhs.second.net, rhs.second.model_index, rhs.second.load_index);
    });
  }
  traversal.nodes_by_level.resize(maximum_level + 1U);
  for (const auto node_id : order) {
    traversal.nodes_by_level.at(node_level.at(node_id)).push_back(node_id);
  }
  return traversal;
}

auto MatchesLogicTopology(const FastStaContext& context, const FastStaLogicPreparation& prepared) -> bool
{
  const auto size = context.nodes.size();
  if (!prepared.diagnostic.empty() || prepared.node_domains.size() != size || prepared.outgoing.size() != size || prepared.indegree.size() != size
      || prepared.traversal.incoming.size() != size) {
    return false;
  }
  for (FastStaNodeId id = 0U; id < size; ++id) {
    if (prepared.node_domains.at(id) != context.nodes.at(id).domain) {
      return false;
    }
  }
  std::vector<std::size_t> used(size, 0U);
  std::string diagnostic;
  if (!VisitLogicEdges(
          context,
          [&](FastStaNodeId from, const LogicEdge& edge) -> bool {
            auto& index = used.at(from);
            const auto& edges = prepared.outgoing.at(from);
            if (index >= edges.size()) {
              return false;
            }
            const auto& previous = edges.at(index++);
            return previous.to_node_id == edge.to_node_id && previous.model_index == edge.model_index && previous.load_index == edge.load_index
                   && previous.net == edge.net;
          },
          diagnostic)) {
    return false;
  }
  for (FastStaNodeId id = 0U; id < size; ++id) {
    if (used.at(id) != prepared.outgoing.at(id).size()) {
      return false;
    }
  }
  return true;
}

}  // namespace

auto MakeLogicPreparation(const FastStaContext& context) -> std::shared_ptr<const FastStaLogicPreparation>
{
  auto prepared = std::make_shared<FastStaLogicPreparation>();
  prepared->node_domains.reserve(context.nodes.size());
  for (const auto& node : context.nodes) {
    prepared->node_domains.push_back(node.domain);
  }
  const auto order = makeLogicOrder(context, prepared->outgoing, prepared->indegree, prepared->diagnostic, prepared->disabled_loop_edge_count);
  if (prepared->diagnostic.empty()) {
    prepared->traversal = makeLogicTraversal(context, order, prepared->outgoing);
  }
  return prepared;
}

auto PrepareLogicTopology(FastStaContext& context) -> bool
{
  if (context.logic_preparation == nullptr || !MatchesLogicTopology(context, *context.logic_preparation)) {
    context.logic_preparation = MakeLogicPreparation(context);
  }
  return context.logic_preparation->diagnostic.empty();
}

namespace {

auto extractLogicRelations(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, LogicAnalysis& result) -> bool
{
  for (const auto& check : context.timing_checks) {
    if (check.data_node_id >= context.nodes.size() || check.clock_node_id >= context.nodes.size()) {
      result.diagnostic = "timing_check_node_out_of_range";
      return false;
    }
    const auto& capture_node = context.nodes.at(check.clock_node_id);
    if (capture_node.clock_inactive || capture_node.domain != FastStaNodeDomain::kClock || context.nodes.at(check.data_node_id).case_value.has_value()) {
      continue;
    }
    const auto setup = check.kind == FastStaTimingCheckKind::kSetup;
    const auto& capture
        = setup ? capture_node.early_timing.at(TransitionIndex(check.clock_transition)) : capture_node.late_timing.at(TransitionIndex(check.clock_transition));
    if (!capture.valid) {
      result.diagnostic = "capture_clock_state_unavailable:" + capture_node.name;
      return false;
    }
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      for (const auto& data : TimingSources(result, check.data_node_id, TransitionIndex(transition), !setup)) {
        if (!data.valid || (data.launch_clock_node_id == kInvalidFastStaNodeId && data.clock_name.empty())) {
          continue;
        }
        auto requirement = check.requirement_override_ns;
        if (!requirement.has_value() && context.wrapper != nullptr) {
          const auto measured = FastStaLiberty::queryTimingCheck(*context.wrapper, check.cell_master, check.clock_port, check.data_port, check.kind,
                                                                 check.clock_transition, transition, capture.slew_ns, data.slew_ns,
                                                                 result.conditional_fallback_arc_count, result.conditional_extrema_bundle_count,
                                                                 FastStaConstraints::caseLookup(context, context.nodes.at(check.data_node_id).inst_name));
          if (measured.status == FastStaCheckStatus::kInactive) {
            continue;
          }
          if (measured.status == FastStaCheckStatus::kMeasured) {
            requirement = measured.requirement_ns;
          }
        }
        if (!requirement.has_value()) {
          result.diagnostic = "timing_check_table_unavailable:" + check.cell_master + ":" + check.clock_port + ":" + check.data_port;
          return false;
        }
        if (auto relation = FastStaEvents::relation(context, check, transition, data, capture, *requirement, clock_deltas); relation.has_value()) {
          result.relations.push_back(std::move(*relation));
        }
      }
    }
  }
  std::ranges::sort(result.relations,
                    [](const auto& lhs, const auto& rhs) -> bool { return std::tie(lhs.relation_id, lhs.slack_ns) < std::tie(rhs.relation_id, rhs.slack_ns); });
  result.relations.erase(std::ranges::unique(result.relations, {}, &FastStaTimingRelationFact::relation_id).begin(), result.relations.end());
  return true;
}

}  // namespace

auto AnalyzeLogic(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas) -> LogicAnalysis
{
  const auto propagation_start = std::chrono::steady_clock::now();
  LogicAnalysis slew_analysis;
  slew_analysis.initialize(context, false);
  const auto prepared = context.logic_preparation != nullptr ? context.logic_preparation : MakeLogicPreparation(context);
  slew_analysis.diagnostic = prepared->diagnostic;
  if (!slew_analysis.complete()) {
    return slew_analysis;
  }
  const auto& traversal = prepared->traversal;
  SeedLogicRootSlew(context, prepared->indegree, slew_analysis);
  LogicResponseCache response_cache;
  if (context.driver_response_memo)
    response_cache.driver_memo = context.driver_response_memo->prepare(context.liberty_cell_by_master);
  if (!SeedLogicTiming(context, clock_deltas, slew_analysis, &response_cache) || !PropagateLogicTiming(context, traversal, slew_analysis, &response_cache)) {
    return slew_analysis;
  }

  LogicAnalysis result;
  result.initialize(context, !context.constraints.clocks.empty());
  if (!SeedLogicTiming(context, clock_deltas, result, &response_cache) || !PropagateLogicTiming(context, traversal, result, &response_cache, &slew_analysis)) {
    return result;
  }
  result.visited_logic_node_count += slew_analysis.visited_logic_node_count;
  result.propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - propagation_start).count();
  const auto relation_start = std::chrono::steady_clock::now();
  if (!extractLogicRelations(context, clock_deltas, result)) {
    return result;
  }
  result.relation_extraction_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - relation_start).count();
  return result;
}

auto AffectedLogicNodes(const FastStaContext& context, const FastStaDirtyRegion& dirty_region, const std::vector<std::vector<LogicEdge>>& outgoing,
                        const std::vector<FastStaNodeId>* changed_launch_clocks) -> std::vector<bool>
{
  std::vector<bool> dirty_clock_nodes(context.nodes.size(), false);
  for (const auto node_id : changed_launch_clocks == nullptr ? dirty_region.node_ids : *changed_launch_clocks) {
    if (node_id < context.nodes.size()) {
      dirty_clock_nodes.at(node_id) = true;
    }
  }
  std::vector<bool> affected_nodes(context.nodes.size(), false);
  std::queue<FastStaNodeId> ready;
  const auto enqueue = [&](FastStaNodeId node_id) -> void {
    if (node_id < affected_nodes.size() && !affected_nodes.at(node_id)) {
      affected_nodes.at(node_id) = true;
      ready.push(node_id);
    }
  };
  // Clock pins can directly drive data paths and gating checks. They need not
  // have a sequential launch row to be a dependency of logic propagation.
  for (const auto node_id : dirty_region.node_ids) {
    enqueue(node_id);
  }
  for (const auto& launch : context.timing_launches) {
    if (launch.clock_node_id < dirty_clock_nodes.size() && dirty_clock_nodes.at(launch.clock_node_id)) {
      enqueue(launch.output_node_id);
    }
  }
  while (!ready.empty()) {
    const auto node_id = ready.front();
    ready.pop();
    for (const auto& edge : outgoing.at(node_id)) {
      enqueue(edge.to_node_id);
    }
  }
  return affected_nodes;
}

auto AnalyzeLogicRegion(const FastStaContext& context, const FastStaDirtyRegion& dirty_region, const std::vector<FastStaNodeId>* changed_launch_clocks,
                        const std::function<void(const std::vector<bool>&)>& before_logic) -> LogicAnalysis
{
  const auto propagation_start = std::chrono::steady_clock::now();
  LogicAnalysis result;
  const auto prepared = context.logic_preparation != nullptr ? context.logic_preparation : MakeLogicPreparation(context);
  result.diagnostic = prepared->diagnostic;
  if (!result.complete()) {
    return result;
  }
  const auto& traversal = prepared->traversal;
  const auto affected_nodes = AffectedLogicNodes(context, dirty_region, prepared->outgoing, changed_launch_clocks);
  if (before_logic)
    before_logic(affected_nodes);
  result.initialize(context, !context.constraints.clocks.empty(), &affected_nodes);

  LogicAnalysis slew_analysis;
  slew_analysis.initialize(context, false, &affected_nodes);
  SeedLogicRootSlew(context, prepared->indegree, slew_analysis);
  LogicResponseCache response_cache;
  if (context.driver_response_memo)
    response_cache.driver_memo = context.driver_response_memo->prepare(context.liberty_cell_by_master);
  if (!SeedLogicTiming(context, {}, slew_analysis, &response_cache) || !PropagateLogicTiming(context, traversal, slew_analysis, &response_cache)) {
    return slew_analysis;
  }
  if (!SeedLogicTiming(context, {}, result, &response_cache) || !PropagateLogicTiming(context, traversal, result, &response_cache, &slew_analysis)) {
    return result;
  }
  result.visited_logic_node_count += slew_analysis.visited_logic_node_count;
  result.propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - propagation_start).count();
  const auto relation_start = std::chrono::steady_clock::now();
  if (!extractLogicRelations(context, {}, result)) {
    return result;
  }
  result.relation_extraction_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - relation_start).count();
  return result;
}

namespace {

auto buildSeedSet(const std::vector<FastStaTimingRelationFact>& relations) -> FastStaTimingSeedSet
{
  FastStaTimingSeedSet seeds;
  std::unordered_map<std::string, std::size_t> limiting;
  for (std::size_t index = 0U; index < relations.size(); ++index) {
    const auto& relation = relations.at(index);
    if (relation.slack_ns < 0.0) {
      seeds.relation_indexes.push_back(index);
    }
    const auto key = std::to_string(relation.capture_node_id) + "|" + (relation.check == FastStaTimingCheckKind::kSetup ? "setup" : "hold");
    const auto iter = limiting.find(key);
    if (iter == limiting.end() || relation.slack_ns < relations.at(iter->second).slack_ns
        || (relation.slack_ns == relations.at(iter->second).slack_ns && relation.relation_id < relations.at(iter->second).relation_id)) {
      limiting[key] = index;
    }
  }
  for (const auto& [key, index] : limiting) {
    (void) key;
    seeds.relation_indexes.push_back(index);
  }
  std::ranges::sort(seeds.relation_indexes);
  seeds.relation_indexes.erase(std::ranges::unique(seeds.relation_indexes).begin(), seeds.relation_indexes.end());
  return seeds;
}

}  // namespace

auto FillLogicSummary(const FastStaContext& context, const LogicAnalysis& analysis, FastStaTimingSummary& summary) -> void
{
  summary.skipped_launch_arc_count = analysis.skipped_launch_arc_count;
  summary.conditional_fallback_arc_count = analysis.conditional_fallback_arc_count;
  summary.conditional_extrema_bundle_count = analysis.conditional_extrema_bundle_count;
  summary.logic_propagation_runtime_s = analysis.propagation_runtime_s;
  summary.relation_extraction_runtime_s = analysis.relation_extraction_runtime_s;
  summary.updated_logic_node_count = analysis.updated_logic_node_count;
  summary.visited_logic_node_count = analysis.visited_logic_node_count;
  summary.relation_count = analysis.relations.size();
  summary.launch_count = context.timing_launches.size();
  std::unordered_set<FastStaNodeId> endpoints;
  auto setup_wns = std::numeric_limits<double>::infinity();
  auto hold_wns = std::numeric_limits<double>::infinity();
  std::unordered_map<std::string, double> setup_by_endpoint;
  std::unordered_map<std::string, double> hold_by_endpoint;
  for (const auto& relation : analysis.relations) {
    endpoints.insert(relation.capture_node_id);
    auto& endpoint_slacks = relation.check == FastStaTimingCheckKind::kSetup ? setup_by_endpoint : hold_by_endpoint;
    const auto* endpoint_kind = relation.output_delay ? "|output" : "|cell";
    if (relation.clock_gating) {
      endpoint_kind = "|gating";
    }
    const auto endpoint_key = std::to_string(relation.capture_node_id) + "|" + relation.capture_clock_name + endpoint_kind;
    const auto [iter, inserted] = endpoint_slacks.emplace(endpoint_key, relation.slack_ns);
    if (!inserted) {
      iter->second = std::min(iter->second, relation.slack_ns);
    }
    if (relation.check == FastStaTimingCheckKind::kSetup) {
      ++summary.setup_relation_count;
      setup_wns = std::min(setup_wns, relation.slack_ns);
    } else {
      ++summary.hold_relation_count;
      hold_wns = std::min(hold_wns, relation.slack_ns);
    }
  }
  for (const auto& [endpoint, slack] : setup_by_endpoint) {
    (void) endpoint;
    summary.setup_tns_ns += std::min(0.0, slack);
    summary.setup_violation_count += slack < 0.0 ? 1U : 0U;
  }
  for (const auto& [endpoint, slack] : hold_by_endpoint) {
    (void) endpoint;
    summary.hold_tns_ns += std::min(0.0, slack);
    summary.hold_violation_count += slack < 0.0 ? 1U : 0U;
  }
  summary.endpoint_count = endpoints.size();
  summary.setup_min_slack_ns = std::isfinite(setup_wns) ? std::optional{setup_wns} : std::nullopt;
  summary.hold_min_slack_ns = std::isfinite(hold_wns) ? std::optional{hold_wns} : std::nullopt;
  summary.setup_wns_ns = std::isfinite(setup_wns) ? setup_wns : 0.0;
  summary.hold_wns_ns = std::isfinite(hold_wns) ? hold_wns : 0.0;
  const bool clock_scoped_slew = context.electrical_limits && context.electrical_limits->clockScoped(SdcElectricalRule::kTransition, false);
  const bool clock_scoped_cap = context.electrical_limits && context.electrical_limits->clockScoped(SdcElectricalRule::kCapacitance, false);
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    const auto& node = context.nodes.at(node_id);
    if (node.domain != FastStaNodeDomain::kLogic) {
      continue;
    }
    ++summary.node_count;
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto index = TransitionIndex(transition);
      summary.max_slew_ns
          = std::max({summary.max_slew_ns, analysis.states(node_id, true).at(index).slew_ns, analysis.states(node_id, false).at(index).slew_ns});
      bool violated = false;
      std::optional<ResolvedElectricalLimit> common_limit;
      for (const bool early : {true, false}) {
        for (const auto& point : TimingSources(analysis, node_id, index, early)) {
          if (point.valid) {
            if (clock_scoped_slew || !common_limit) {
              common_limit = ResolvePinSlewLimit(context, node, point.clock_name, false, index);
            }
            violated |= common_limit->value && point.slew_ns > *common_limit->value;
          }
        }
      }
      summary.slew_violation_count += static_cast<std::size_t>(violated);
    }
  }
  for (const auto& net : context.nets) {
    if (net.domain != FastStaNetDomain::kLogic) {
      continue;
    }
    ++summary.net_count;
    summary.logic_rc_node_count += net.parasitic.rc_nodes.size();
    summary.logic_rc_edge_count += net.parasitic.rc_edges.size();
    for (const auto& rc_node : net.parasitic.rc_nodes) {
      summary.logic_pin_cap_count += rc_node.pin_cap_pf > 0.0 ? rc_node.terminal_node_ids.size() : 0U;
    }
    const auto cap_pf = LogicNetLoad(context, net);
    summary.max_cap_pf = std::max(summary.max_cap_pf, cap_pf);
    summary.max_fanout = std::max(summary.max_fanout, static_cast<double>(net.load_node_ids.size()));
    bool violated = false;
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      if (!clock_scoped_cap) {
        const auto& early = net.parasitic.driver_pi_by_timing[0U][edge];
        const auto& late = net.parasitic.driver_pi_by_timing[1U][edge];
        const auto limit = ResolveNetCapLimit(context, net, {}, false, edge).net.value;
        violated |= limit && std::max(early.near_cap_pf + early.far_cap_pf, late.near_cap_pf + late.far_cap_pf) > *limit;
        continue;
      }
      for (const bool early : {true, false}) {
        const auto& pi = net.parasitic.driver_pi_by_timing[early ? 0U : 1U][edge];
        const double edge_cap = pi.near_cap_pf + pi.far_cap_pf;
        const auto compare = [&](std::string_view clock_name) -> void {
          const auto limit = ResolveNetCapLimit(context, net, clock_name, false, edge).net.value;
          violated |= limit && edge_cap > *limit;
        };
        const auto points = TimingSources(analysis, net.driver_node_id, edge, early);
        if (points.empty()) {
          compare({});
        } else {
          for (const auto& point : points) {
            compare(point.clock_name);
          }
        }
      }
    }
    summary.cap_violation_count += static_cast<std::size_t>(violated);
    summary.fanout_violation_count += net.max_fanout > 0.0 && static_cast<double>(net.load_node_ids.size()) > net.max_fanout ? 1U : 0U;
  }
  struct Projection
  {
    double lower_ns = -std::numeric_limits<double>::infinity();
    double upper_ns = std::numeric_limits<double>::infinity();
  };
  std::unordered_map<FastStaNodeId, Projection> projections;
  for (const auto& relation : analysis.relations) {
    auto& projection = projections[relation.capture_clock_node_id];
    if (relation.check == FastStaTimingCheckKind::kSetup) {
      projection.lower_ns = std::max(projection.lower_ns, -relation.slack_ns);
    } else {
      projection.upper_ns = std::min(projection.upper_ns, relation.slack_ns);
    }
  }
  std::vector<double> widths;
  for (const auto& [node_id, projection] : projections) {
    (void) node_id;
    if (projection.lower_ns > projection.upper_ns) {
      ++summary.window_conflict_count;
    } else if (std::isfinite(projection.lower_ns) && std::isfinite(projection.upper_ns)) {
      widths.push_back(projection.upper_ns - projection.lower_ns);
    }
  }
  if (!widths.empty()) {
    std::ranges::sort(widths);
    summary.window_width_min_ns = widths.front();
    summary.window_width_median_ns = widths.at((widths.size() - 1U) / 2U);
    summary.window_width_p95_ns = widths.at(static_cast<std::size_t>(std::floor(0.95 * static_cast<double>(widths.size() - 1U))));
    summary.window_width_max_ns = widths.back();
  }
}

auto PublishLogicAnalysis(FastStaContext& context, LogicAnalysis analysis) -> void
{
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    if (context.nodes.at(node_id).domain != FastStaNodeDomain::kLogic || !analysis.includes(node_id)) {
      continue;
    }
    auto& node = context.nodes.at(node_id);
    node.early_timing = std::move(analysis.mutableStates(node_id, true));
    node.late_timing = std::move(analysis.mutableStates(node_id, false));
    if (analysis.tagged) {
      node.tagged_early_timing = std::move(analysis.mutableTagStates(node_id, true));
      node.tagged_late_timing = std::move(analysis.mutableTagStates(node_id, false));
    } else {
      node.tagged_early_timing = {};
      node.tagged_late_timing = {};
    }
  }
  context.logic_tags_valid = true;
  context.timing_relations = std::move(analysis.relations);
  context.timing_relation_seeds = buildSeedSet(context.timing_relations);
}

}  // namespace fast_sta

}  // namespace icts
