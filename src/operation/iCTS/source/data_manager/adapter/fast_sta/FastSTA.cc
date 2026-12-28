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
 * @file FastSTA.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief CTS-facing facade implementation for fast timing and power calculation.
 */

#include "FastSTA.hh"

#include <omp.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTABuilder.hh"
#include "FastSTAClockOverlay.hh"
#include "FastSTAClockPropagation.hh"
#include "FastSTAClockState.hh"
#include "FastSTAContextQueries.hh"
#include "FastSTAContextStore.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTADriverResponseMemo.hh"
#include "FastSTAParasitics.hh"
#include "FastSTAPower.hh"
#include "FastSTATiming.hh"
#include "Logger.hh"
#include "Utility.hh"
#include "constraints/TimingConstraints.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "timing/FastSTAConstraints.hh"
#include "timing/FastSTAElectrical.hh"
#include "timing/FastSTALogicAnalysis.hh"

namespace icts {
namespace {

auto shareLiveTimingGraph(const FastStaContext& base, const Clock* owner) -> FastStaBuilder::BuildResult
{
  FastStaContext context = base;
  context.owned_clock_node_ids.clear();
  context.owned_clock_sink_node_ids.clear();
  context.owner_clock_scope_available = owner != nullptr;
  context.clock_name.clear();
  context.clock_net_name.clear();
  context.clock_period_ns = 0.0;
  context.source_node_id = kInvalidFastStaNodeId;
  context.constraints = context.input_constraints;
  if (owner != nullptr) {
    FastStaContext owner_graph;
    std::string failure;
    if (!fast_sta::AppendClock(*owner, true, owner_graph, failure)) {
      return {.failure_reason = std::move(failure)};
    }
    const auto remap = [&](const auto& local_ids, auto& shared_ids) -> bool {
      shared_ids.reserve(local_ids.size());
      for (const auto id : local_ids) {
        const auto found = context.findNodeId(owner_graph.nodes[id].name());
        if (found == kInvalidFastStaNodeId) {
          return false;
        }
        shared_ids.push_back(found);
      }
      return true;
    };
    if (!remap(owner_graph.owned_clock_node_ids, context.owned_clock_node_ids)
        || !remap(owner_graph.owned_clock_sink_node_ids, context.owned_clock_sink_node_ids)) {
      return {.failure_reason = "shared_timing_graph_owner_unavailable"};
    }
    context.clock_name = owner->get_clock_name();
    context.clock_net_name = owner->get_clock_net_name();
    context.clock_period_ns = owner->get_clock_period_ns();
    context.source_node_id = context.findNodeId(Design::getPinFullName(owner->get_clock_source()));
  }
  return {.context = std::move(context), .failure_reason = {}};
}

// Commit candidates originate from the same live graph. Clock propagation
// still runs on each view. Reuse logic only when the graph and the observable
// clock waveforms have identical coordinates and values.
auto matchesLogicPublication(const FastStaContext& source, const FastStaContext& target) -> bool
{
  if (source.live_pins == nullptr || source.live_pins != target.live_pins || &source.logicGraph() != &target.logicGraph()
      || source.timing_clock_names != target.timing_clock_names || source.input_constraints != target.input_constraints
      || source.case_values != target.case_values || source.nodes.size() != target.nodes.size() || source.nets.size() != target.nets.size()
      || source.clock_overlay_node_ids != target.clock_overlay_node_ids || source.clock_overlay_net_ids != target.clock_overlay_net_ids) {
    return false;
  }
  for (FastStaNodeId id = 0U; id < source.nodes.size(); ++id) {
    const auto& a = source.nodes[id];
    const auto& b = target.nodes[id];
    if (a.domain != b.domain || a.case_value != b.case_value || a.kind != b.kind || a.top_level != b.top_level || a.input != b.input || a.output != b.output
        || a.source_pin != b.source_pin || a.incoming_net_id != b.incoming_net_id || !std::ranges::equal(a.output_net_ids, b.output_net_ids)
        || a.inputCapPf() != b.inputCapPf() || a.maxSlewNs() != b.maxSlewNs() || a.source_model != b.source_model || a.location != b.location
        || a.physical_orientation != b.physical_orientation) {
      return false;
    }
    if (a.domain == FastStaNodeDomain::kClock) {
      if (a.name() != b.name() || a.clock_inactive != b.clock_inactive || a.clockTiming() != b.clockTiming()) {
        return false;
      }
      for (std::size_t edge = 0; edge < 2U; ++edge) {
        if (a.side().early_timing[edge] != b.side().early_timing[edge] || a.side().late_timing[edge] != b.side().late_timing[edge]) {
          return false;
        }
      }
    }
  }
  for (FastStaNetId id = 0U; id < source.nets.size(); ++id) {
    const auto& a = source.nets[id];
    const auto& b = target.nets[id];
    if (a.domain != FastStaNetDomain::kLogic && b.domain != FastStaNetDomain::kLogic) {
      continue;
    }
    if (a.domain != b.domain || a.name() != b.name() || a.driver_node_id != b.driver_node_id || a.external_pad_boundary != b.external_pad_boundary
        || !std::ranges::equal(source.netLoads(a), target.netLoads(b)) || a.signal_rc != b.signal_rc || a.wire_cap_pf != b.wire_cap_pf
        || a.load_cap_pf != b.load_cap_pf || a.source_net != b.source_net || a.maxFanout() != b.maxFanout()) {
      return false;
    }
  }
  return true;
}

void shareLogicPublication(const FastStaContext& source, FastStaContext& target)
{
  target.compact_logic_timing = source.compact_logic_timing;
  target.stored_checks = source.stored_checks;
  target.timing_relations = source.timing_relations;
  target.timing_relation_seeds = source.timing_relation_seeds;
  target.logic_tags_valid = source.logic_tags_valid;
  target.logic_tags_by_node = source.logic_tags_by_node;
}

auto makeRouteSource(const FastStaContext& context) -> std::unique_ptr<FastStaContext>
{
  auto routes = std::make_unique<FastStaContext>();
  routes->wrapper = context.wrapper;
  routes->liberty_revision = context.liberty_revision;
  routes->dbu_per_um = context.dbu_per_um;
  routes->routing_layer = context.routing_layer;
  routes->clock_layers = context.clock_layers;
  routes->wire_width_um = context.wire_width_um;
  routes->clock_wire_technology = context.clock_wire_technology;
  routes->clock_wire_occupancy = context.clock_wire_occupancy;
  routes->clock_wire_physical_environment = context.clock_wire_physical_environment;
  routes->input_constraints = context.input_constraints;
  routes->propagate_all_clocks = context.propagate_all_clocks;
  return routes;
}

auto captureRouteNets(const FastStaContext& source, FastStaContext& routes) -> void
{
  routes.nets.reserve(source.clock_overlay_net_ids.size());
  routes.net_id_by_name.reserve(source.clock_overlay_net_ids.size());
  std::vector<FastStaNodeId> ids;
  for (const auto id : source.clock_overlay_net_ids) {
    const auto& net = source.nets[id];
    auto& copy = routes.nets.emplace_back();
    copy.setName(net.name());
    copy.setDriver(net.driver_node_id);
    const auto loads = source.netLoads(net);
    copy.mutableLoads().assign(loads.begin(), loads.end());
    copy.external_pad_boundary = net.external_pad_boundary;
    copy.has_routed_clock_geometry = net.has_routed_clock_geometry;
    copy.load_cap_pf = net.load_cap_pf;
    copy.shareLoadRcNodes(net);
    copy.reduction_captured = net.reduction_captured;
    copy.shareParasitic(net);
    routes.net_id_by_name.emplace(net.name(), routes.nets.size() - 1U);
    ids.push_back(net.driver_node_id);
    ids.insert(ids.end(), loads.begin(), loads.end());
  }
  std::ranges::sort(ids);
  ids.erase(std::ranges::unique(ids).begin(), ids.end());
  routes.route_source_nodes.reserve(ids.size());
  for (const auto id : ids) {
    const auto& node = source.nodes.at(id);
    routes.route_source_nodes.emplace(id, FastStaRouteTerminal{node.name(), node.cellMaster(), node.location, node.physical_orientation, node.kind});
  }
  routes.input_net_count = routes.nets.size();
}

auto requireEnvironment(const std::optional<FastStaEnvironment>& environment) -> const FastStaEnvironment*
{
  if (!environment.has_value()) {
    CTSLOG.error(Loc::current(), "FastSTA: runtime environment is not bound.");
    return nullptr;
  }
  if (environment->wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "FastSTA: bound Wrapper is null.");
    return nullptr;
  }
  if (environment->dbu_per_um <= 0) {
    CTSLOG.error(Loc::current(), "FastSTA: bound DBU-per-micron is invalid.");
    return nullptr;
  }
  if (environment->routing_layer <= 0) {
    CTSLOG.error(Loc::current(), "FastSTA: bound routing layer is invalid.");
    return nullptr;
  }
  return &*environment;
}

auto applyClockScope(FastStaContext& context, const FastStaClockScope& scope) -> void
{
  context.clock_name = scope.clock_name;
  context.clock_net_name = scope.clock_net_name;
  context.clock_period_ns = scope.clock_period_ns;
  context.source_node_id = scope.source_node_id;
  context.owned_clock_node_ids = scope.owned_clock_node_ids;
  context.owned_clock_sink_node_ids = scope.owned_clock_sink_node_ids;
  context.owner_clock_scope_available = scope.has_owner;
  if (scope.skew) {
    context.skew = *scope.skew;
    context.timing_summary.max_skew_ns = scope.skew->valid ? scope.skew->skew_ns : 0.0;
  }
  if (scope.power) {
    context.power = *scope.power;
  }
  context.has_resident_owned_clock_nodes = scope.has_resident_owned_nodes;
  context.has_reconvergent_clock_cells = scope.has_reconvergent_clock_cells;
}

auto indexSharedClockScopes(FastStaContext& context) -> void
{
  if (context.clock_scopes.empty() || !context.propagate_all_clocks) {
    return;
  }
  const auto node_count = context.nodes.size();
  const auto net_count = context.nets.size();
  std::vector<bool> materialized(net_count, false);
  for (const auto net_id : context.clock_overlay_net_ids) {
    if (net_id >= net_count) {
      return;
    }
    materialized.at(net_id) = true;
  }

  const bool single_scope = context.clock_scopes.size() == 1U;
  std::vector<bool> single_owner(single_scope ? node_count : 0U);
  std::unordered_map<FastStaNodeId, std::vector<std::size_t>> owned_scopes_by_node;
  const std::array<std::size_t, 1U> first_scope{0U};
  const auto owners = [&](FastStaNodeId id) -> std::span<const std::size_t> {
    if (single_scope) {
      return single_owner[id] ? std::span<const std::size_t>(first_scope) : std::span<const std::size_t>{};
    }
    const auto found = owned_scopes_by_node.find(id);
    return found == owned_scopes_by_node.end() ? std::span<const std::size_t>{} : std::span<const std::size_t>{found->second};
  };
  for (std::size_t scope_idx = 0U; scope_idx < context.clock_scopes.size(); ++scope_idx) {
    auto& scope = context.clock_scopes.at(scope_idx);
    scope.indexed_clock_node_ids.clear();
    scope.indexed_clock_net_ids.clear();
    scope.indexed_cell_edges.clear();
    scope.electrical_net_ids.clear();
    scope.electrical_external_pad_boundary_net_ids.clear();
    scope.electrical_declaration_only_net_ids.clear();
    scope.electrical_candidate_node_ids.clear();
    scope.query_index_valid = true;

    std::ranges::sort(scope.owned_clock_node_ids);
    const auto unique_owned = std::ranges::unique(scope.owned_clock_node_ids);
    scope.owned_clock_node_ids.erase(unique_owned.begin(), unique_owned.end());

    std::ranges::sort(scope.owned_clock_sink_node_ids);
    const auto unique_sinks = std::ranges::unique(scope.owned_clock_sink_node_ids);
    scope.owned_clock_sink_node_ids.erase(unique_sinks.begin(), unique_sinks.end());

    scope.indexed_clock_node_ids.reserve(scope.owned_clock_node_ids.size());
    for (const auto node_id : scope.owned_clock_node_ids) {
      if (node_id >= node_count) {
        continue;
      }
      if (single_scope) {
        single_owner[node_id] = true;
      } else {
        owned_scopes_by_node[node_id].push_back(scope_idx);
      }
      if (context.nodes.at(node_id).domain == FastStaNodeDomain::kClock) {
        scope.indexed_clock_node_ids.push_back(node_id);
      }
    }
  }

  for (FastStaNetId net_id = 0U; net_id < net_count; ++net_id) {
    const auto& net = context.nets.at(net_id);
    if (net.domain != FastStaNetDomain::kClock || net.driver_node_id >= node_count) {
      continue;
    }
    const bool graph_driver = context.nodes[net.driver_node_id].domain == FastStaNodeDomain::kClock;
    for (const auto scope_idx : owners(net.driver_node_id)) {
      auto& scope = context.clock_scopes.at(scope_idx);
      if (graph_driver) {
        scope.indexed_clock_net_ids.push_back(net_id);
      }
      if (!materialized.at(net_id)) {
        scope.electrical_declaration_only_net_ids.push_back(net_id);
        continue;
      }
      if (net.external_pad_boundary) {
        scope.electrical_external_pad_boundary_net_ids.push_back(net_id);
      } else {
        scope.electrical_net_ids.push_back(net_id);
      }
      scope.electrical_candidate_node_ids.push_back(net.driver_node_id);
      for (const auto load_id : context.netLoads(net)) {
        if (load_id >= node_count) {
          scope.query_index_valid = false;
        } else {
          scope.electrical_candidate_node_ids.push_back(load_id);
        }
      }
    }
  }

  for (auto& scope : context.clock_scopes) {
    std::ranges::sort(scope.electrical_candidate_node_ids);
    const auto unique_candidates = std::ranges::unique(scope.electrical_candidate_node_ids);
    scope.electrical_candidate_node_ids.erase(unique_candidates.begin(), unique_candidates.end());
  }

  std::vector<std::unordered_set<std::uint64_t>> cell_edge_keys_by_scope(context.clock_scopes.size());
  const auto record_cell_edge = [&](FastStaNodeId from_id, FastStaNodeId to_id, const std::string& cell_master, const auto& polarity) -> void {
    if (from_id >= node_count || to_id >= node_count || context.nodes[from_id].domain != FastStaNodeDomain::kClock
        || context.nodes[to_id].domain != FastStaNodeDomain::kClock) {
      return;
    }
    const auto from_scopes = owners(from_id);
    const auto to_scopes = owners(to_id);
    if (from_scopes.empty() || to_scopes.empty()) {
      return;
    }
    const auto key = (static_cast<std::uint64_t>(from_id) << 32U) | static_cast<std::uint64_t>(to_id);
    std::optional<bool> negative_unate;
    std::size_t left = 0U;
    std::size_t right = 0U;
    while (left < from_scopes.size() && right < to_scopes.size()) {
      const auto a = from_scopes[left];
      const auto b = to_scopes[right];
      if (a < b) {
        ++left;
      } else if (b < a) {
        ++right;
      } else {
        if (cell_edge_keys_by_scope.at(a).insert(key).second) {
          if (!negative_unate) {
            negative_unate = polarity();
          }
          context.clock_scopes.at(a).indexed_cell_edges.push_back(
              FastStaClockScopeCellEdge{.from_node_id = from_id, .to_node_id = to_id, .cell_master = cell_master, .negative_unate = *negative_unate});
        }
        ++left;
        ++right;
      }
    }
  };
  for (const auto& [output_id, arcs] : context.clock_cell_inputs_by_output) {
    if (output_id < node_count) {
      for (const auto& arc : arcs) {
        record_cell_edge(arc.input_node_id, output_id, context.nodes.at(output_id).cellMaster(),
                         [&]() -> bool { return fast_sta::IsNegativeClockCellArc(context, arc.input_node_id, output_id, &arc); });
      }
    }
  }
  for (const auto& [instance, output_id] : context.buffer_output_node_id_by_inst) {
    if (context.clock_cell_inputs_by_output.contains(output_id)) {
      continue;
    }
    const auto input = context.buffer_input_node_id_by_inst.find(instance);
    if (input != context.buffer_input_node_id_by_inst.end() && output_id < node_count) {
      record_cell_edge(input->second, output_id, context.nodes.at(output_id).cellMaster(),
                       [&]() -> bool { return fast_sta::IsNegativeClockCellArc(context, input->second, output_id); });
    }
  }
}

auto warnCombinationalLoopIfPresent(const FastStaContext& context) -> void
{
  if (context.logic_preparation != nullptr && context.logic_preparation->disabled_loop_edge_count > 0U) {
    CTSLOG.warn(Loc::current(), "FastSTA: clock \"", context.clock_name, "\" contains a combinational loop; disabled ",
                context.logic_preparation->disabled_loop_edge_count, " loop-closing edge(s); timing across the loop is undefined.");
  }
}

}  // namespace

FastSTA::FastSTA() : _contexts(std::make_unique<FastStaContextStore>())
{
  _contexts->driver_response_memo = std::make_shared<FastStaDriverResponseMemo>();
}

FastSTA::~FastSTA() = default;

auto FastSTA::bindEnvironment(const FastStaEnvironment& environment) -> void
{
  if (environment.wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "FastSTA: cannot bind a null Wrapper.");
  }
  if (environment.dbu_per_um <= 0) {
    CTSLOG.error(Loc::current(), "FastSTA: cannot bind invalid DBU-per-micron.");
  }
  if (environment.routing_layer <= 0) {
    CTSLOG.error(Loc::current(), "FastSTA: cannot bind invalid routing layer.");
  }
  if (!_environment) {
    _contexts->driver_response_memo = std::make_shared<FastStaDriverResponseMemo>(environment.worker_count);
  }
  _environment = environment;
}

auto FastSTA::buildContext(const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context) -> FastStaBuildResult
{
  return buildContextImpl(input, prepared_context);
}

auto FastSTA::buildClockProposalContext(FastStaContextId source_context_id, const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context)
    -> FastStaBuildResult
{
  return buildContextImpl(input, prepared_context.value_or(source_context_id), source_context_id);
}

auto FastSTA::buildClockProposalBatch(std::span<const FastStaContextId> source_context_ids, const Design& draft, const ClockLayout& layout,
                                      const SdcClockData& constraints, std::optional<FastStaContextId> prepared_context, bool require_power,
                                      const std::unordered_set<std::string>* dirty_nets) -> FastStaClockProposalBatch
{
  const auto fail_batch = [](std::string reason) -> FastStaClockProposalBatch {
    return FastStaClockProposalBatch{.shared_context_id = std::nullopt, .clock_context_ids = {}, .failure_reason = std::move(reason)};
  };
  const auto* environment = requireEnvironment(_environment);
  if (environment == nullptr) {
    return fail_batch("fast_sta_environment_unavailable");
  }
  const auto& clocks = draft.get_clocks();
  if (clocks.empty() || source_context_ids.size() != clocks.size()) {
    return fail_batch("clock_proposal_batch_input_mismatch");
  }
  std::vector<const FastStaContext*> authorities(clocks.size(), nullptr);
  for (std::size_t index = 0U; index < clocks.size(); ++index) {
    const auto* clock = clocks.at(index);
    const auto* authority = queryContext(source_context_ids[index]);
    if (clock == nullptr || authority == nullptr || !authority->timing_valid || !authority->propagate_all_clocks || authority->input_constraints != constraints
        || authority->clock_name != clock->get_clock_name() || authority->clock_net_name != clock->get_clock_net_name()) {
      return fail_batch("clock_projection_complete_source_unavailable");
    }
    authorities.at(index) = authority;
  }
  const auto* prepared = prepared_context ? queryContext(*prepared_context) : authorities.front();
  if (prepared_context && (prepared == nullptr || prepared->input_constraints != constraints || !prepared->propagate_all_clocks)) {
    return fail_batch("prepared_context_input_unavailable_or_changed");
  }

  const bool reuse_initial_overlay = prepared_context && dirty_nets != nullptr && dirty_nets->empty() && !prepared->clock_timing_valid
                                     && prepared->clock_routes_complete
                                     && std::ranges::equal(clocks, prepared->clock_scopes, [](const Clock* clock, const FastStaClockScope& scope) {
                                          return clock->get_clock_name() == scope.clock_name && clock->get_clock_net_name() == scope.clock_net_name
                                                 && clock->get_clock_period_ns() == scope.clock_period_ns;
                                        });
  auto build = reuse_initial_overlay
                   ? FastStaBuilder::BuildResult{.context = *prepared, .failure_reason = {}}
                   : FastStaBuilder::buildSharedClockOverlay(*environment, draft, layout, constraints, prepared, prepared_context ? dirty_nets : nullptr);
  if (reuse_initial_overlay) {
    CTSLOG.info(Loc::current(), "FastSTA reused captured initial clock overlay: clocks=", clocks.size(), ", clock_nets=", prepared->nets.size());
  }
  if (!build.context.has_value()) {
    return fail_batch(std::move(build.failure_reason));
  }

  const auto& primary_authority = *queryContext(source_context_ids.front());
  bool can_share = !require_power;
  if (can_share && clocks.size() > 1U) {
    const bool authorities_match = std::ranges::all_of(authorities, [&](const FastStaContext* authority) -> bool {
      return authority->constraints == primary_authority.constraints && authority->case_values == primary_authority.case_values;
    });
    std::unordered_set<std::string_view> declarations;
    declarations.reserve(primary_authority.constraints.clocks.size());
    for (const auto& declaration : primary_authority.constraints.clocks) {
      declarations.insert(declaration.clock_name);
    }
    const bool all_declared = std::ranges::all_of(clocks, [&](const Clock* clock) -> bool { return declarations.contains(clock->get_clock_name()); });
    can_share = authorities_match && all_declared;
  }

  if (can_share) {
    auto context = std::make_unique<FastStaContext>(std::move(*build.context));
    context->driver_response_memo = _contexts->driver_response_memo;
    for (std::size_t index = 0U; index < clocks.size(); ++index) {
      FastStaBuilder::projectResidentClockBridges(*context, *queryContext(source_context_ids[index]), &draft,
                                                  &context->clock_scopes.at(index).owned_clock_node_ids);
    }
    std::vector<bool> updated_scopes;
    if (!FastStaTiming::updateClockProjection(*context, *queryContext(source_context_ids.front()), prepared, dirty_nets, &updated_scopes)) {
      const auto detail = context->timing_summary.fallback_reason.empty() ? context->clock_name : context->timing_summary.fallback_reason;
      return fail_batch("timing_analysis_unavailable:" + detail);
    }
    warnCombinationalLoopIfPresent(*context);
    indexSharedClockScopes(*context);
    context->active_clock_scope_index.reset();
    const auto context_id = _contexts->contexts.size();
    _contexts->contexts.push_back(std::move(context));
    _contexts->context_valid.push_back(true);
    return {.shared_context_id = context_id, .clock_context_ids = {}, .failure_reason = {}, .updated_scopes = std::move(updated_scopes)};
  }

  FastStaContext base = std::move(*build.context);
  std::vector<FastStaContextId> context_ids;
  context_ids.reserve(clocks.size());
  const auto rollback_fallback = [&]() -> void {
    for (const auto id : context_ids) {
      (void) eraseContext(id);
    }
  };
  for (std::size_t index = 0U; index < clocks.size(); ++index) {
    auto context = std::make_unique<FastStaContext>(base);
    context->driver_response_memo = _contexts->driver_response_memo;
    applyClockScope(*context, context->clock_scopes.at(index));
    context->clock_scopes.clear();
    context->active_clock_scope_index.reset();
    FastStaBuilder::projectResidentClockBridges(*context, *queryContext(source_context_ids[index]), &draft);
    if (!FastStaTiming::updateClockProjection(*context, *queryContext(source_context_ids[index]))) {
      const auto detail = context->timing_summary.fallback_reason.empty() ? context->clock_name : context->timing_summary.fallback_reason;
      rollback_fallback();
      return fail_batch("timing_analysis_unavailable:" + detail);
    }
    warnCombinationalLoopIfPresent(*context);
    if (require_power && !FastStaPower::update(*context)) {
      rollback_fallback();
      return fail_batch("power_analysis_unavailable:" + context->clock_name);
    }
    const auto context_id = _contexts->contexts.size();
    _contexts->contexts.push_back(std::move(context));
    _contexts->context_valid.push_back(true);
    context_ids.push_back(context_id);
  }
  return {.shared_context_id = std::nullopt, .clock_context_ids = std::move(context_ids), .failure_reason = {}};
}

void FastSTA::compactClockProposalTiming(FastStaContextId context_id)
{
  auto* context = mutableContext(context_id);
  if (context != nullptr && !context->clock_scopes.empty() && !context->live_pins && context->logicGraph().arcs.empty()) {
    if (context->clock_scopes.size() > 1U && context->has_reconvergent_clock_cells) {
      retainClockProposalRoutes(context_id);
      return;
    }
    fast_sta::CompactClockProjectionTiming(*context);
  }
}

void FastSTA::retainClockProposalRoutes(FastStaContextId context_id)
{
  if (_contexts->transactions.contains(context_id) || _contexts->pending_by_committed.contains(context_id)) {
    return;
  }
  auto* context = mutableContext(context_id);
  if (context == nullptr || context->clock_scopes.empty() || context->live_pins || !context->logicGraph().arcs.empty()) {
    return;
  }
  auto routes = makeRouteSource(*context);
  captureRouteNets(*context, *routes);
  routes->clock_routes = std::move(context->clock_routes);
  routes->clock_routes_complete = context->clock_routes_complete;
  _contexts->contexts.at(context_id) = std::move(routes);
}

auto FastSTA::extractClockProposalRoutes(FastStaContextId context_id, const Design& draft, const ClockLayout& layout) -> std::size_t
{
  if (_contexts->transactions.contains(context_id) || _contexts->pending_by_committed.contains(context_id)) {
    return 0U;
  }
  auto* context = mutableContext(context_id);
  if (context == nullptr || context->live_pins || !context->logicGraph().arcs.empty()) {
    return 0U;
  }
  if (context->nodes.empty()) {
    if (!context->clock_routes_complete) {
      context->clock_routes = fast_sta::CollectRoutes({.committed_design = &draft, .committed_layout = &layout});
      context->clock_routes_complete = true;
    }
    _contexts->driver_response_memo->releaseLoadResponses();
    return context->nets.size();
  }
  auto routes = makeRouteSource(*context);
  captureRouteNets(*context, *routes);
  routes->clock_routes
      = context->clock_routes_complete ? std::move(context->clock_routes) : fast_sta::CollectRoutes({.committed_design = &draft, .committed_layout = &layout});
  const auto count = routes->nets.size();
  _contexts->contexts.at(context_id) = std::move(routes);
  _contexts->driver_response_memo->releaseLoadResponses();
  return count;
}

auto FastSTA::selectClockScope(FastStaContextId context_id, std::size_t scope_index) -> bool
{
  if (_contexts->transactions.contains(context_id)) {
    return false;
  }
  auto* context = mutableContext(context_id);
  if (context == nullptr || scope_index >= context->clock_scopes.size()) {
    return false;
  }
  applyClockScope(*context, context->clock_scopes.at(scope_index));
  context->active_clock_scope_index = scope_index;
  return true;
}

auto FastSTA::buildContextImpl(const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context,
                               std::optional<FastStaContextId> constraint_source, const FastStaContext* live_graph_source) -> FastStaBuildResult
{
  if (input.clock == nullptr && input.timing_graph == nullptr && !input.read_live_timing_graph) {
    return FastStaBuildResult{.failure_reason = "clock_and_timing_graph_unavailable"};
  }
  const auto* environment = requireEnvironment(_environment);
  if (environment == nullptr) {
    return FastStaBuildResult{.failure_reason = "fast_sta_environment_unavailable"};
  }
  const auto* prepared = prepared_context ? queryContext(*prepared_context) : nullptr;
  if (prepared_context
      && (prepared == nullptr || input.constraints == nullptr || prepared->input_constraints != *input.constraints
          || prepared->propagate_all_clocks != input.propagate_all_clocks))
    return {.failure_reason = "prepared_context_input_unavailable_or_changed"};
  const auto* authority = constraint_source ? queryContext(*constraint_source) : nullptr;
  if (constraint_source
      && (authority == nullptr || !authority->timing_valid || input.timing_graph != nullptr || input.read_live_timing_graph || input.clock == nullptr
          || input.committed_design == nullptr || input.constraints == nullptr || !input.propagate_all_clocks || !authority->propagate_all_clocks
          || authority->input_constraints != *input.constraints || authority->clock_name != input.clock->get_clock_name()
          || authority->clock_net_name != input.clock->get_clock_net_name() || prepared == nullptr || prepared->clock_name != authority->clock_name
          || prepared->clock_net_name != authority->clock_net_name))
    return {.failure_reason = "clock_projection_complete_source_unavailable"};
  auto build
      = live_graph_source != nullptr ? shareLiveTimingGraph(*live_graph_source, input.clock) : FastStaBuilder::buildContext(*environment, input, prepared);
  if (!build.context.has_value()) {
    return FastStaBuildResult{.failure_reason = std::move(build.failure_reason)};
  }
  if (input.release_timing_graph) {
    input.release_timing_graph();
  }
  auto context = std::make_unique<FastStaContext>(std::move(build.context).value());
  context->driver_response_memo = _contexts->driver_response_memo;
  if (authority != nullptr) {
    FastStaBuilder::projectResidentClockBridges(*context, *authority, input.committed_design);
  }
  const bool timed = authority != nullptr ? FastStaTiming::updateClockProjection(*context, *authority)
                                          : FastStaTiming::update(*context, input.defer_logic_timing, live_graph_source);
  if (!timed) {
    const auto detail = context->timing_summary.fallback_reason.empty() ? context->clock_name : context->timing_summary.fallback_reason;
    return FastStaBuildResult{.failure_reason = "timing_analysis_unavailable:" + detail};
  }
  // A combinational loop is a netlist defect, not an analysis failure: the
  // loop-closing edges were disabled so propagation on the acyclic remainder
  // is well defined. Surface it because timing inside the loop is undefined.
  warnCombinationalLoopIfPresent(*context);
  if (input.require_power || input.optional_power) {
    if (!FastStaPower::update(*context) && input.require_power) {
      return FastStaBuildResult{.failure_reason = "power_analysis_unavailable:" + context->clock_name};
    }
  }

  const auto context_id = _contexts->contexts.size();
  if (input.read_live_timing_graph) {
    _environment->clock_wire_occupancy = context->clock_wire_occupancy;
  }
  _contexts->contexts.push_back(std::move(context));
  _contexts->context_valid.push_back(true);
  return FastStaBuildResult{.context_id = context_id, .failure_reason = {}};
}

auto FastSTA::synchronizeClockContext(FastStaContextId pending_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context)
    -> FastStaBuildResult
{
  return synchronizeClockContextImpl(pending_id, input, route_source_context, {});
}

auto FastSTA::captureClockPathLimits(FastStaContextId committed_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context,
                                     FastStaClockPathLimits& limits, ScopedFastStaContext* captured_routes) -> FastStaBuildResult
{
  FastStaClockPathCapture capture{.clock_name = input.clock == nullptr ? std::string_view{} : input.clock->get_clock_name(), .limits = {}};
  const auto result = captureAllClockPathLimits(committed_id, input, route_source_context, std::span{&capture, 1U}, captured_routes);
  if (result.ok()) {
    limits = std::move(capture.limits);
  }
  return result;
}

auto FastSTA::captureAllClockPathLimits(FastStaContextId committed_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context,
                                        std::span<FastStaClockPathCapture> captures, ScopedFastStaContext* captured_routes,
                                        ScopedFastStaContext* captured_timing) -> FastStaBuildResult
{
  if (captures.empty() || (captures.size() > 1U && (!input.propagate_all_clocks || input.committed_design == nullptr))) {
    return {.failure_reason = "clock_path_capture_inputs_unavailable"};
  }
  std::unordered_set<std::string_view> clocks;
  for (auto& capture : captures) {
    capture.limits = {};
    if (!clocks.insert(capture.clock_name).second) {
      return {.failure_reason = "clock_path_capture_identity_ambiguous"};
    }
  }
  auto pending = beginContextTransaction(committed_id);
  if (!pending.context_id) {
    return pending;
  }
  ScopedFastStaContext transaction(this, *pending.context_id);
  std::unique_ptr<FastStaContext> routes;
  auto timing_input = input;
  timing_input.compact_trial_timing |= captured_timing != nullptr;
  const auto result = synchronizeClockContextImpl(*pending.context_id, timing_input, route_source_context,
                                                  captured_timing == nullptr ? captures : std::span<FastStaClockPathCapture>{}, false,
                                                  captured_routes == nullptr ? nullptr : &routes);
  _contexts->driver_response_memo->releaseLoadResponses();
  if (!result.ok()) {
    return result;
  }
  if (routes != nullptr) {
    if (routes->clock_scopes.empty()) {
      const auto* measured = queryContext(*pending.context_id);
      routes->clock_routes = measured->clock_routes;
      captureRouteNets(*measured, *routes);
    }
    const auto id = _contexts->contexts.size();
    _contexts->contexts.push_back(std::move(routes));
    _contexts->context_valid.push_back(true);
    *captured_routes = ScopedFastStaContext(this, id);
  }
  if (captured_timing != nullptr) {
    const auto* context = queryContext(*pending.context_id);
    for (auto& capture : captures) {
      capture.limits = fast_sta::ProjectClockPathLimits(*context, capture.clock_name);
    }
    *captured_timing = std::move(transaction);
  }
  return {.context_id = committed_id, .failure_reason = {}};
}

auto FastSTA::synchronizeClockContextImpl(FastStaContextId pending_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context,
                                          std::span<FastStaClockPathCapture> inspect_paths, bool defer_logic_until_commit,
                                          std::unique_ptr<FastStaContext>* captured_routes, ScopedFastStaContext* last_route_owner,
                                          std::optional<FastStaContextId> shared_logic_source) -> FastStaBuildResult
{
  auto* context = mutableContext(pending_id);
  const auto transaction = _contexts->transactions.find(pending_id);
  if (context == nullptr || transaction == _contexts->transactions.end() || input.constraints == nullptr
      || (transaction->second.deferred_logic || transaction->second.shared_logic_source)) {
    return {.failure_reason = "clock_topology_transaction_unavailable"};
  }
  if (context->input_constraints != *input.constraints || context->propagate_all_clocks != input.propagate_all_clocks) {
    return {.failure_reason = "clock_topology_constraint_input_changed"};
  }
  if (context->owner_clock_scope_available != (input.clock != nullptr)
      || (input.clock != nullptr
          && (context->clock_name != input.clock->get_clock_name() || context->clock_net_name != input.clock->get_clock_net_name()
              || context->clock_period_ns != input.clock->get_clock_period_ns() || context->source_node_id >= context->nodes.size()
              || context->nodes.at(context->source_node_id).name() != Design::getPinFullName(input.clock->get_clock_source())))) {
    // Five comparisons can reject here, so name the one that did.
    if (input.clock != nullptr) {
      const auto source_name
          = context->source_node_id < context->nodes.size() ? context->nodes.at(context->source_node_id).name() : std::string{"<out_of_range>"};
      CTSLOG.warn(Loc::current(), "FastSTA: clock input changed for \"", context->clock_name, "\": name \"", context->clock_name, "\" -> \"",
                  input.clock->get_clock_name(), "\", net \"", context->clock_net_name, "\" -> \"", input.clock->get_clock_net_name(), "\", period ",
                  context->clock_period_ns, " -> ", input.clock->get_clock_period_ns(), ", source \"", source_name, "\" -> \"",
                  Design::getPinFullName(input.clock->get_clock_source()), "\".");
    } else {
      CTSLOG.warn(Loc::current(), "FastSTA: clock scope changed for \"", context->clock_name, "\": the context had a clock scope and the input has none.");
    }
    return {.failure_reason = "clock_topology_clock_input_changed"};
  }
  if (!input.collect_clock_scopes && (context->logic_tags_valid || (input.defer_logic_timing && inspect_paths.empty()))
      && FastStaBuilder::matchesClockInput(*context, input)) {
    if (input.require_power && !context->power_valid) {
      return {.failure_reason = "clock_topology_complete_power_unavailable"};
    }
    for (auto& capture : inspect_paths) {
      capture.limits = fast_sta::ProjectClockPathLimits(*context, capture.clock_name);
    }
    return {.context_id = pending_id, .failure_reason = {}};
  }
  auto clock_input = input;
  clock_input.timing_graph = nullptr;
  const FastStaContext* route_source = nullptr;
  if (route_source_context && !_contexts->transactions.contains(*route_source_context) && !_contexts->pending_by_committed.contains(*route_source_context)) {
    // A proposal owns independent storage. Querying the original committed
    // or pending context here could swap the transaction's active state.
    route_source = queryContext(*route_source_context);
  }
  auto build = FastStaBuilder::buildContext(*requireEnvironment(_environment), clock_input, context, route_source);
  if (!build.context.has_value()) {
    return {.failure_reason = std::move(build.failure_reason)};
  }
  if (last_route_owner != nullptr) {
    // The overlay now owns all RC it reused. Release the proposal before
    // remapping the overlay onto resident nodes and running dependency timing.
    build.context->clock_wire_physical_environment.reset();
    last_route_owner->reset();
    (void) Utility::releaseMemory();
  }
  if (captured_routes != nullptr) {
    *captured_routes = makeRouteSource(*build.context);
  }
  const auto* source_edits = input.committed_design == nullptr ? nullptr : &input.committed_design->preexisting_clock_edits();
  const bool normalize_source = source_edits != nullptr && FastStaBuilder::needsResidentSourceEdits(*context, *source_edits);
  const bool journal_source_edits
      = normalize_source && input.compact_trial_timing && source_edits->absorbed_insts.empty() && source_edits->absorbed_preexisting_net_names.empty();
  if (normalize_source && !journal_source_edits) {
    // Source normalization changes resident logic arc and signal RC ownership.
    // Journal the complete state once, then keep the usual incremental path for
    // subsequent edits on the normalized clock topology.
    const bool compact_timing = input.compact_trial_timing || !inspect_paths.empty();
    FastStaContextStore::TimingEditState original(*context, nullptr, false, compact_timing);
    const auto logic_preparation = context->logic_preparation;
    auto failure = FastStaBuilder::spliceClockContext(*context, std::move(*build.context), *input.constraints, source_edits);
    if (!failure) {
      context->logic_preparation = logic_preparation;
    }
    if (!failure) {
      const bool timed = FastStaTiming::update(*context, input.defer_logic_timing, original.cold_state.get(), compact_timing);
      const bool power_ok = (!input.require_power && !input.optional_power) || FastStaPower::update(*context) || !input.require_power;
      if (!timed || !power_ok) {
        failure = "clock_source_normalization_analysis_failed:" + context->timing_summary.fallback_reason;
      }
    }
    if (failure) {
      original.swap(*context);
      return {.failure_reason = *failure};
    }
    for (auto& capture : inspect_paths) {
      capture.limits = fast_sta::ProjectClockPathLimits(*context, capture.clock_name);
    }
    transaction->second.edits.push_back(std::move(original));
    return {.context_id = pending_id, .failure_reason = {}};
  }
  std::vector<bool> nodes(context->nodes.size());
  std::unordered_set<FastStaNetId> nets(context->clock_overlay_net_ids.begin(), context->clock_overlay_net_ids.end());
  for (const auto id : context->clock_overlay_node_ids) {
    nodes.at(id) = true;
  }
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    if (context->nodes[id].domain == FastStaNodeDomain::kClock) {
      nodes[id] = true;
    }
  }
  for (FastStaNetId id = 0U; id < context->nets.size(); ++id) {
    if (context->nets[id].domain == FastStaNetDomain::kClock) {
      nets.insert(id);
    }
  }
  for (const auto& node : build.context->nodes) {
    if (const auto found = context->findNodeId(node.name()); found < context->nodes.size()) {
      nodes[found] = true;
    }
  }
  std::unordered_set<FastStaNetId> edited_signal_nets;
  if (journal_source_edits) {
    for (FastStaNodeId id = 0U; id < context->input_node_count; ++id) {
      const auto& node = context->nodes[id];
      if (!source_edits->inst_edits.contains(node.instName())) {
        continue;
      }
      nodes[id] = true;
      const auto record = [&](FastStaNetId net) {
        if (net < context->input_net_count && context->nets[net].domain == FastStaNetDomain::kLogic) {
          edited_signal_nets.insert(net);
        }
      };
      record(node.incoming_net_id);
      std::ranges::for_each(node.output_net_ids, record);
    }
    nets.insert(edited_signal_nets.begin(), edited_signal_nets.end());
  }
  FastStaDirtyRegion before_region{.valid = true, .node_ids = {}, .net_ids = {nets.begin(), nets.end()}, .load_update_net_ids = {}, .start_node_ids = {}};
  for (FastStaNodeId id = 0U; id < context->input_node_count; ++id) {
    if (nodes[id]) {
      before_region.node_ids.push_back(id);
    }
  }
  std::erase_if(before_region.net_ids, [&](auto id) -> bool { return id >= context->input_net_count; });
  FastStaContextStore::TimingEditState original(*context, &before_region, false, input.compact_trial_timing);
  original.topology = std::make_unique<FastStaContextStore::ClockTopologyState>(*context);
  if (!edited_signal_nets.empty()) {
    original.signal_rc_storage = context->signal_rc_storage;
  }
  std::vector<FastStaNetDomain> old_net_domains;
  old_net_domains.reserve(context->input_net_count);
  for (FastStaNetId id = 0U; id < context->input_net_count; ++id) {
    old_net_domains.push_back(context->nets.at(id).domain);
  }
  const auto previous_launch_clocks = input.compact_trial_timing ? FastStaLaunchClockSnapshot{} : FastStaTiming::captureLaunchClocks(*context);
  auto failure = FastStaBuilder::spliceClockContext(*context, std::move(*build.context), *input.constraints, source_edits);
  if (!failure.has_value()) {
    std::vector<bool> recorded(context->input_node_count);
    failure = FastStaConstraints::prepare(*context, nullptr, [&](FastStaNodeId id) {
      if (id < context->input_node_count && !nodes[id] && !recorded[id]) {
        original.topology->preparation.emplace_back(id, context->nodes[id]);
        recorded[id] = true;
      }
    });
  }
  // Domain preparation can discover clock-as-data dependencies. Preserve any
  // newly reached original net before clock propagation mutates its reductions.
  for (FastStaNetId id = 0U; id < context->input_net_count; ++id) {
    if (!nets.contains(id) && context->nets.at(id).domain != old_net_domains.at(id)) {
      original.nets.emplace_back(id, context->nets.at(id));
      original.nets.back().second.domain = old_net_domains.at(id);
      nets.insert(id);
    }
  }
  decltype(old_net_domains){}.swap(old_net_domains);
  before_region = {};
  if (!failure) {
    failure = FastStaParasitics::rejectPreexistingRoutedClocks(*context);
  }
  if (!failure && !edited_signal_nets.empty()) {
    for (const auto id : edited_signal_nets) {
      // Each signal reduction adds an owner to the resident RC storage.
      if (context->nets[id].domain == FastStaNetDomain::kLogic && !FastStaParasitics::reduceClockNets(*context, std::span(&id, 1U))) {
        failure = "clock_topology_edited_signal_rc_unavailable";
        break;
      }
    }
  }
  if (failure.has_value()) {
    original.swap(*context);
    return {.failure_reason = *failure};
  }
  // Splicing invalidates topology hints. Reuse only the journal-owned immutable
  // logic graph after exact matching against the fully prepared current domains.
  context->logic_preparation = original.topology->logic_preparation;
  FastStaDirtyRegion region{.valid = true, .node_ids = {}, .net_ids = {}, .load_update_net_ids = {}, .start_node_ids = {}};
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    if (context->nodes.at(id).domain == FastStaNodeDomain::kClock || (id < context->input_node_count && nodes[id])) {
      region.node_ids.push_back(id);
    }
  }
  for (FastStaNetId id = 0U; id < context->nets.size(); ++id) {
    auto& net = context->nets.at(id);
    if (net.domain == FastStaNetDomain::kClock) {
      region.net_ids.push_back(id);
    } else if (nets.contains(id)) {
      net.resetDriverTiming();
    }
  }
  // Constraint/domain preparation can expose an original logic node as a
  // clock node. Preserve its timing before the clock queue reaches it; the
  // topology journal already owns its original preparation and power fields.
  for (const auto id : region.node_ids) {
    if (id < context->input_node_count && !nodes[id]) {
      const auto& node = context->nodes[id];
      if ((input.require_power || input.optional_power) && node.kind == FastStaNodeKind::kBufferOutput && node.domain == FastStaNodeDomain::kClock) {
        const auto& side = node.side();
        original.additional_node_power.push_back({id, {side.internal_power_w, side.leakage_power_w, side.area_um2}});
      }
      original.logic.emplace_back(id, *context, false);
    }
  }
  decltype(nets){}.swap(nets);
  if (!inspect_paths.empty() || defer_logic_until_commit || input.compact_trial_timing) {
    // Only immediate publication needs the old node set to journal logic rows.
    decltype(nodes){}.swap(nodes);
  }
  original.topology->pruneUnchangedPreparation(*context);
  const auto capture_logic = [&](const fast_sta::LogicAnalysis& analysis) -> void {
    if (input.compact_trial_timing) {
      // This analysis covers every logic node. Keep the incumbent publication
      // intact so rollback can exchange ownership without expanding its rows.
      original.logic_publication.emplace(FastStaContextStore::TimingEditState::LogicPublication{
          std::move(context->logic_timing), std::move(context->compact_logic_timing), std::move(context->logic_tags_by_node)});
    } else if (analysis.baseline != nullptr) {
      original.logic.reserve(original.logic.size() + analysis.updated_logic_node_count);
      for (FastStaNodeId id = 0U; id < context->input_node_count; ++id) {
        if (analysis.includes(id) && context->nodes.at(id).domain == FastStaNodeDomain::kLogic && !nodes[id]) {
          original.logic.emplace_back(id, *context, true);
        }
      }
    }
    original.relations = std::move(context->timing_relations);
    original.stored_checks = std::move(context->stored_checks);
    original.seeds = std::move(context->timing_relation_seeds);
    original.complete = true;
  };
  // Final synthesis validation reads the clock/electrical state. Keep the
  // unpublished logic result in scratch until all pending contexts validate.
  const bool lazy_logic = input.defer_logic_timing && inspect_paths.empty();
  auto deferred = defer_logic_until_commit && !lazy_logic ? std::make_unique<fast_sta::PendingLogicPublication>() : nullptr;
  bool reused_logic = false;
  const auto reuse_logic = [&]() -> const FastStaTimingSummary* {
    if (!shared_logic_source || !deferred || context->logic_tags_valid || context->compact_logic_timing) {
      return nullptr;
    }
    const auto anchor = _contexts->transactions.find(*shared_logic_source);
    if (anchor == _contexts->transactions.end() || !anchor->second.deferred_logic || !anchor->second.deferred_logic->analysis.compact_publication) {
      return nullptr;
    }
    const auto* source = queryContext(*shared_logic_source);
    if (source == nullptr || !matchesLogicPublication(*source, *context)) {
      return nullptr;
    }
    reused_logic = true;
    return &source->timing_summary;
  };
  bool bypass_skew_rejected = false;
  const auto reject_clock_trial = [&]() {
    if (input.gate_trial_baseline == nullptr) {
      return false;
    }
    if (input.gate_bypass_trial) {
      bypass_skew_rejected = gateBypassFailsSkewChecks(*context, input.gate_trial_baseline->bypass_skew_witnesses);
      return bypass_skew_rejected;
    }
    return source_edits != nullptr && !source_edits->gate_resizes.empty()
           && gateTrialFailsPulseChecks(*context, region.node_ids, *input.gate_trial_baseline, source_edits->gate_resizes.back().resized_instances);
  };
  if (!FastStaTiming::updateClockTopology(*context, region, &previous_launch_clocks, capture_logic, inspect_paths, deferred.get(), lazy_logic, reuse_logic,
                                          input.compact_trial_timing, reject_clock_trial)) {
    const auto reason = bypass_skew_rejected ? "gate_trial_skew_rejected" : context->timing_summary.fallback_reason;
    original.swap(*context);
    return {.failure_reason = "clock_topology_analysis_failed:" + reason};
  }
  if ((input.require_power || input.optional_power) && !FastStaPower::update(*context) && input.require_power) {
    original.swap(*context);
    return {.failure_reason = "clock_topology_power_analysis_failed"};
  }
  const auto responses = context->driver_response_memo->counters();
  CTSLOG.info(Loc::current(), "FastSTA complete topology dependency update: clock=", context->clock_name.empty() ? "declaration" : context->clock_name,
              ", launches=", context->logicGraph().launches.size(), ", updated_logic_nodes=", context->timing_summary.updated_logic_node_count,
              ", visited_logic_nodes=", context->timing_summary.visited_logic_node_count, ", journal_logic_nodes=", original.logic.size(),
              ", shared_logic=", reused_logic, ", timing_s=", context->timing_summary.runtime_s, ", session_driver_queries=", responses.queries,
              ", session_driver_hits=", responses.hits, ", session_load_queries=", responses.load_queries, ", session_load_hits=", responses.load_hits,
              ", session_load_entries=", responses.load_entries, ".");
  transaction->second.edits.push_back(std::move(original));
  if (reused_logic) {
    transaction->second.shared_logic_source = shared_logic_source;
  } else {
    transaction->second.deferred_logic = std::move(deferred);
  }
  return {.context_id = pending_id, .failure_reason = {}};
}

auto FastSTA::makeClockScopeHandle(FastStaContextId owner, std::size_t scope) -> FastStaContextId
{
  const auto id = _contexts->contexts.size();
  _contexts->contexts.push_back(nullptr);
  _contexts->context_valid.push_back(true);
  _contexts->clock_scope_handles.emplace(id, FastStaContextStore::ClockScopeHandle{owner, scope});
  return id;
}

auto FastSTA::prepareClockScopes(FastStaContextId owner, bool include_declarations) -> bool
{
  auto* context = mutableContext(owner);
  if (context == nullptr || context->clock_scopes.empty()) {
    return false;
  }
  indexSharedClockScopes(*context);
  if (include_declarations) {
    context->clock_scopes.emplace_back().has_owner = false;
  }
  const auto switching_power_w = context->power.switching_power_w;
  const auto original_scope = std::ranges::find(context->clock_scopes, context->clock_name, &FastStaClockScope::clock_name);
  for (auto& scope : context->clock_scopes) {
    applyClockScope(*context, scope);
    scope.skew = FastStaTiming::calcSkew(*context);
    if (context->power_valid) {
      scope.power = FastStaPower::summarizeScope(*context, switching_power_w);
    }
  }
  if (original_scope == context->clock_scopes.end()) {
    return false;
  }
  const auto scope_index = static_cast<std::size_t>(original_scope - context->clock_scopes.begin());
  applyClockScope(*context, *original_scope);
  context->active_clock_scope_index = scope_index;
  _contexts->primary_scope_indices.insert_or_assign(owner, scope_index);
  return true;
}

auto FastSTA::beginContextTransaction(FastStaContextId context_id) -> FastStaBuildResult
{
  const auto* context = queryContext(context_id);
  const auto handle = _contexts->clock_scope_handles.find(context_id);
  const auto owner = handle == _contexts->clock_scope_handles.end() ? context_id : handle->second.owner;
  if (context == nullptr || !context->timing_valid || _contexts->transactions.contains(owner) || _contexts->pending_by_committed.contains(owner)) {
    return {.failure_reason = "complete_context_transaction_unavailable"};
  }
  const auto pending_id = _contexts->contexts.size();
  _contexts->contexts.push_back(nullptr);
  _contexts->context_valid.push_back(true);
  _contexts->transactions.emplace(
      pending_id,
      FastStaContextStore::ContextTransaction{.committed_id = owner, .pending_id = pending_id, .edits = {}, .deferred_logic = {}, .shared_logic_source = {}});
  _contexts->pending_by_committed.emplace(owner, pending_id);
  if (context->active_clock_scope_index) {
    _contexts->primary_scope_indices.emplace(pending_id, *context->active_clock_scope_index);
  }
  return {.context_id = pending_id, .failure_reason = {}};
}

auto FastSTA::commitContextTransaction(FastStaContextId pending_id) -> bool
{
  return commitContextTransactions(std::span<const FastStaContextId>(&pending_id, 1U));
}

auto FastSTA::commitContextTransactions(std::span<const FastStaContextId> pending_ids) -> bool
{
  std::unordered_set<FastStaContextId> seen;
  seen.reserve(pending_ids.size());
  struct RollbackEntry
  {
    FastStaContextStore::ContextTransaction* transaction;
    FastStaContext* context;
    bool previously_active;
  };
  std::vector<RollbackEntry> activated;
  activated.reserve(pending_ids.size());
  const auto restore = [&]() -> void {
    for (auto iter = activated.rbegin(); iter != activated.rend(); ++iter) {
      iter->transaction->activate(*iter->context, iter->previously_active);
    }
  };
  std::vector<FastStaContextId> transactions;
  transactions.reserve(pending_ids.size());
  for (const auto id : pending_ids) {
    if (const auto view = _contexts->clock_scope_handles.find(id); view != _contexts->clock_scope_handles.end()) {
      if (std::ranges::find(pending_ids, view->second.owner) == pending_ids.end()) {
        restore();
        return false;
      }
    } else {
      transactions.push_back(id);
    }
  }
  for (const auto pending_id : transactions) {
    if (!seen.insert(pending_id).second) {
      restore();
      return false;
    }
    const auto found = _contexts->transactions.find(pending_id);
    if (found == _contexts->transactions.end()) {
      restore();
      return false;
    }
    auto& transaction = found->second;
    if (transaction.committed_id >= _contexts->contexts.size() || transaction.committed_id >= _contexts->context_valid.size()
        || !_contexts->context_valid.at(transaction.committed_id) || _contexts->contexts.at(transaction.committed_id) == nullptr
        || pending_id >= _contexts->contexts.size() || pending_id >= _contexts->context_valid.size() || !_contexts->context_valid.at(pending_id)) {
      restore();
      return false;
    }
    auto* context = _contexts->contexts.at(transaction.committed_id).get();
    const bool previously_active = transaction.pending_active;
    transaction.activate(*context, true);
    activated.push_back({&transaction, context, previously_active});
    if (!context->timing_valid || (transaction.shared_logic_source && std::ranges::find(pending_ids, *transaction.shared_logic_source) == pending_ids.end())) {
      restore();
      return false;
    }
  }
  for (const auto& entry : activated) {
    if (entry.transaction->deferred_logic) {
      std::move(*entry.transaction->deferred_logic).apply(*entry.context);
    }
  }
  for (const auto& entry : activated) {
    if (const auto source_id = entry.transaction->shared_logic_source) {
      const auto& source = _contexts->transactions.at(*source_id);
      shareLogicPublication(*_contexts->contexts.at(source.committed_id), *entry.context);
    }
  }
  for (const auto pending_id : transactions) {
    const auto found = _contexts->transactions.find(pending_id);
    auto& transaction = found->second;
    _contexts->contexts.at(pending_id) = std::move(_contexts->contexts.at(transaction.committed_id));
    _contexts->context_valid.at(transaction.committed_id) = false;
    _contexts->primary_scope_indices.erase(transaction.committed_id);
    _contexts->pending_by_committed.erase(transaction.committed_id);
    _contexts->transactions.erase(found);
  }
  _contexts->driver_response_memo->releaseLoadResponses();
  return true;
}

auto FastSTA::rollbackClockContextUpdate(FastStaContextId pending_id) -> bool
{
  const auto found = _contexts->transactions.find(pending_id);
  if (found == _contexts->transactions.end() || found->second.edits.empty() || found->second.deferred_logic || found->second.shared_logic_source) {
    return false;
  }
  auto* context = mutableContext(pending_id);
  if (context == nullptr) {
    return false;
  }
  auto& edits = found->second.edits;
  edits.back().swap(*context);
  edits.pop_back();
  return true;
}

auto FastSTA::discardContextTransaction(FastStaContextId pending_id) -> bool
{
  if (const auto scope = _contexts->clock_scope_handles.find(pending_id); scope != _contexts->clock_scope_handles.end()) {
    pending_id = scope->second.owner;
  }
  const auto found = _contexts->transactions.find(pending_id);
  if (found == _contexts->transactions.end()) {
    return false;
  }
  auto& transaction = found->second;
  transaction.activate(*_contexts->contexts.at(transaction.committed_id), false);
  _contexts->context_valid.at(pending_id) = false;
  _contexts->primary_scope_indices.erase(pending_id);
  _contexts->pending_by_committed.erase(transaction.committed_id);
  _contexts->transactions.erase(found);
  return true;
}

auto FastSTA::collectClockRouteGeometry(const ClockLayout& layout, std::size_t clock_index) -> FastStaClockRouteGeometry
{
  return fast_sta::CollectClockRouteGeometry(layout, clock_index);
}

auto FastSTA::eraseContext(FastStaContextId context_id) -> bool
{
  if (_contexts->clock_scope_handles.erase(context_id) != 0U) {
    _contexts->context_valid.at(context_id) = false;
    return true;
  }
  if (_contexts->transactions.contains(context_id)) {
    return discardContextTransaction(context_id);
  }
  if (const auto pending = _contexts->pending_by_committed.find(context_id); pending != _contexts->pending_by_committed.end()) {
    (void) discardContextTransaction(pending->second);
  }
  if (context_id >= _contexts->contexts.size() || context_id >= _contexts->context_valid.size() || !_contexts->context_valid.at(context_id)
      || _contexts->contexts.at(context_id) == nullptr) {
    return false;
  }
  _contexts->context_valid.at(context_id) = false;
  _contexts->primary_scope_indices.erase(context_id);
  _contexts->contexts.at(context_id).reset();
  return true;
}

auto FastSTA::reset() -> void
{
  // IDs are monotonic for this authority's lifetime.  Tombstones prevent an
  // old borrowed ID from aliasing a new Design after reset/reinput.
  for (auto& context : _contexts->contexts) {
    context.reset();
  }
  std::fill(_contexts->context_valid.begin(), _contexts->context_valid.end(), false);
  _environment = std::nullopt;
  _contexts->driver_response_memo = std::make_shared<FastStaDriverResponseMemo>();
  _contexts->transactions.clear();
  _contexts->pending_by_committed.clear();
  _contexts->clock_scope_handles.clear();
  _contexts->primary_scope_indices.clear();
}

auto FastSTA::queryClockElectricalScope(FastStaContextId context_id) const -> std::optional<FastStaClockElectricalScope>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::QueryClockElectricalScope(*context) : std::nullopt;
}

auto FastSTA::collectClockGraph(FastStaContextId context_id, bool include_topology) const -> std::optional<FastStaClockGraph>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::CollectClockGraph(*context, include_topology) : std::nullopt;
}

auto FastSTA::clockTimingView(FastStaContextId context_id) const -> std::optional<FastStaClockTimingView>
{
  const auto* context = queryContext(context_id);
  if (context == nullptr || !context->clock_timing_valid || (context->propagate_all_clocks && !context->owner_clock_scope_available)) {
    return std::nullopt;
  }
  return FastStaClockTimingView(*context);
}

auto FastSTA::collectClockPathLimits(FastStaContextId context_id, std::span<const FastStaClockGraphNode* const> late,
                                     std::span<const FastStaClockGraphNode* const> early) const -> std::optional<FastStaClockPathLimits>
{
  const auto* context = queryContext(context_id);
  if (context != nullptr && context->timing_valid && !context->logic_tags_valid) {
    // Scope-local clock graph IDs are not the imported logic graph IDs.
    const auto resolve = [&](auto pins) {
      std::vector<FastStaNodeId> ids;
      ids.reserve(pins.size());
      for (const auto* pin : pins) {
        ids.push_back(context->findNodeId(pin->name));
      }
      return ids;
    };
    return fast_sta::CollectDeferredClockPathLimits(*context, resolve(late), resolve(early));
  }
  return context != nullptr ? fast_sta::CollectClockPathLimits(*context) : std::nullopt;
}

auto FastSTA::collectSharedClockPathLimits(std::span<const FastStaContextId> contexts, std::span<FastStaClockPathCapture> captures) const -> bool
{
  if (contexts.empty() || captures.size() != contexts.size()) {
    return false;
  }
  const auto* shared = queryContext(contexts.front());
  if (!shared || shared->clock_scopes.empty() || !shared->timing_valid || shared->logic_tags_valid) {
    return false;
  }
  // A scope handle changes the active view. Resolve all handles before
  // launching workers, and restore the first view for the common traversal.
  std::unordered_set<std::string_view> names;
  for (std::size_t i = 0; i < contexts.size(); ++i) {
    if (queryContext(contexts[i]) != shared || shared->clock_name != captures[i].clock_name || !names.insert(captures[i].clock_name).second) {
      return false;
    }
  }
  return queryContext(contexts.front()) == shared && fast_sta::AnalyzeLogic(*shared, {}, captures).complete();
}

auto FastSTA::resolveClockArcCell(FastStaContextId context_id, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                                  const std::string& output_port, FastStaLibertyCell& out) const -> bool
{
  const auto* context = queryContext(context_id);
  return context != nullptr && fast_sta::ResolveClockArcCell(*context, inst_name, cell_master, input_port, output_port, out);
}

auto FastSTA::resolveClockRootCell(FastStaContextId context_id, const std::string& output_pin) const -> std::optional<FastStaClockRootCell>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::ResolveClockRootCell(*context, output_pin) : std::nullopt;
}

auto FastSTA::queryCapStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaCapStatus>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::QueryCapStatus(*context, net_id) : std::nullopt;
}

auto FastSTA::queryFanoutStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaFanoutStatus>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::QueryFanoutStatus(*context, net_id) : std::nullopt;
}

auto FastSTA::querySlewStatus(FastStaContextId context_id, FastStaNodeId node_id) const -> std::optional<FastStaSlewStatus>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::QuerySlewStatus(*context, node_id) : std::nullopt;
}

namespace {

template <typename Result, typename Store>
auto collectSlewFacts(const FastStaContext* context, std::span<const FastStaNodeId> nodes, bool include_names, const Store& store)
    -> std::optional<std::vector<Result>>
{
  if (context == nullptr || !context->clock_timing_valid) {
    return std::nullopt;
  }
  std::vector<Result> result(nodes.size());
  std::exception_ptr error;
  bool missing = false;
  const auto workers = static_cast<int>(context->worker_count);
#pragma omp parallel num_threads(workers) if (!omp_in_parallel() && workers > 1 && nodes.size() > 1024U) reduction(|| : missing)
  {
    fast_sta::LibertyElectricalLookup lookup;
#pragma omp for schedule(static)
    for (std::ptrdiff_t index = 0; index < std::ssize(nodes); ++index) {
      try {
        if (auto slew = fast_sta::QuerySlewStatus(*context, nodes[index], &lookup, include_names)) {
          store(result, index, std::move(*slew));
        } else {
          missing = true;
        }
      } catch (...) {
#pragma omp critical(icts_slew_status_failure)
        if (!error) {
          error = std::current_exception();
        }
      }
    }
  }
  if (error) {
    std::rethrow_exception(error);
  }
  if (missing) {
    return std::nullopt;
  }
  return result;
}

}  // namespace

auto FastSTA::collectSlewStatuses(FastStaContextId context_id, std::span<const FastStaNodeId> nodes) const -> std::optional<std::vector<FastStaSlewStatus>>
{
  return collectSlewFacts<FastStaSlewStatus>(queryContext(context_id), nodes, true,
                                             [](auto& result, auto index, auto slew) { result[index] = std::move(slew); });
}

auto FastSTA::collectClockSlewLimits(FastStaContextId context_id, std::span<const FastStaNodeId> nodes) const
    -> std::optional<std::vector<FastStaClockSlewLimit>>
{
  return collectSlewFacts<FastStaClockSlewLimit>(queryContext(context_id), nodes, false, [](auto& result, auto index, const auto& slew) {
    const auto edge_limit = [&](std::size_t edge) {
      return slew.constraint_available && slew.limit_available_by_edge[edge] ? slew.max_slew_by_edge_ns[edge] : std::numeric_limits<double>::infinity();
    };
    result[index] = {{edge_limit(0U), edge_limit(1U)}, true, slew.violated};
  });
}

auto FastSTA::collectParasiticNetFacts(FastStaContextId context_id) const -> std::vector<FastStaParasiticNetFact>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::CollectParasiticNetFacts(*context) : std::vector<FastStaParasiticNetFact>{};
}

auto FastSTA::queryContext(FastStaContextId context_id, std::optional<std::size_t> scope_index) const -> const FastStaContext*
{
  if (context_id >= _contexts->contexts.size() || context_id >= _contexts->context_valid.size() || !_contexts->context_valid.at(context_id)) {
    return nullptr;
  }
  if (const auto view = _contexts->clock_scope_handles.find(context_id); view != _contexts->clock_scope_handles.end()) {
    return queryContext(view->second.owner, view->second.scope);
  }
  auto storage_id = context_id;
  if (const auto transaction = _contexts->transactions.find(context_id); transaction != _contexts->transactions.end()) {
    storage_id = transaction->second.committed_id;
    transaction->second.activate(*_contexts->contexts.at(storage_id), true);
  } else if (const auto pending = _contexts->pending_by_committed.find(context_id); pending != _contexts->pending_by_committed.end()) {
    _contexts->transactions.at(pending->second).activate(*_contexts->contexts.at(storage_id), false);
  }
  auto* context = _contexts->contexts.at(storage_id).get();
  if (context == nullptr) {
    return nullptr;
  }
  if (context->wrapper != nullptr && context->liberty_revision != 0U && context->liberty_revision != context->wrapper->queryLibertyRevision()) {
    return nullptr;
  }
  if (!scope_index) {
    if (const auto scope = _contexts->primary_scope_indices.find(context_id); scope != _contexts->primary_scope_indices.end()) {
      scope_index = scope->second;
    }
  }
  if (scope_index && *scope_index < context->clock_scopes.size() && context->active_clock_scope_index != scope_index) {
    applyClockScope(*context, context->clock_scopes[*scope_index]);
    context->active_clock_scope_index = scope_index;
  }
  return context;
}

auto FastSTA::mutableContext(FastStaContextId context_id) -> FastStaContext*
{
  if (_contexts->pending_by_committed.contains(context_id) || queryContext(context_id) == nullptr) {
    return nullptr;
  }
  const auto transaction = _contexts->transactions.find(context_id);
  return _contexts->contexts.at(transaction == _contexts->transactions.end() ? context_id : transaction->second.committed_id).get();
}

}  // namespace icts
