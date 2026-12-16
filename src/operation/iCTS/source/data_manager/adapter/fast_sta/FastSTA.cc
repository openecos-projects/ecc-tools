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

#include <algorithm>
#include <cstddef>
#include <cstdint>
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
#include "FastSTAClockState.hh"
#include "FastSTAContextQueries.hh"
#include "FastSTAContextStore.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTADriverResponseMemo.hh"
#include "FastSTAParasitics.hh"
#include "FastSTAPower.hh"
#include "FastSTATiming.hh"
#include "Logger.hh"
#include "constraints/TimingConstraints.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "timing/FastSTAConstraints.hh"
#include "timing/FastSTALogicAnalysis.hh"

namespace icts {
namespace {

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
  context.owner_clock_scope_available = true;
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

  std::vector<std::vector<std::size_t>> owned_scopes_by_node(node_count);
  std::vector<std::vector<std::size_t>> graph_scopes_by_node(node_count);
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
      owned_scopes_by_node.at(node_id).push_back(scope_idx);
      if (context.nodes.at(node_id).domain == FastStaNodeDomain::kClock) {
        scope.indexed_clock_node_ids.push_back(node_id);
        graph_scopes_by_node.at(node_id).push_back(scope_idx);
      }
    }
  }

  for (FastStaNetId net_id = 0U; net_id < net_count; ++net_id) {
    const auto& net = context.nets.at(net_id);
    if (net.domain != FastStaNetDomain::kClock || net.driver_node_id >= node_count) {
      continue;
    }
    for (const auto scope_idx : graph_scopes_by_node.at(net.driver_node_id)) {
      context.clock_scopes.at(scope_idx).indexed_clock_net_ids.push_back(net_id);
    }
    for (const auto scope_idx : owned_scopes_by_node.at(net.driver_node_id)) {
      auto& scope = context.clock_scopes.at(scope_idx);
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
      for (const auto load_id : net.load_node_ids) {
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
    if (from_id >= node_count || to_id >= node_count) {
      return;
    }
    const auto& from_scopes = graph_scopes_by_node.at(from_id);
    const auto& to_scopes = graph_scopes_by_node.at(to_id);
    if (from_scopes.empty() || to_scopes.empty()) {
      return;
    }
    const auto key = (static_cast<std::uint64_t>(from_id) << 32U) | static_cast<std::uint64_t>(to_id);
    std::optional<bool> negative_unate;
    std::size_t left = 0U;
    std::size_t right = 0U;
    while (left < from_scopes.size() && right < to_scopes.size()) {
      const auto a = from_scopes.at(left);
      const auto b = to_scopes.at(right);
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
        record_cell_edge(arc.input_node_id, output_id, context.nodes.at(output_id).cell_master,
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
      record_cell_edge(input->second, output_id, context.nodes.at(output_id).cell_master,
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
                                      const SdcClockData& constraints, std::optional<FastStaContextId> prepared_context, bool require_power)
    -> FastStaClockProposalBatch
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

  auto build = FastStaBuilder::buildSharedClockOverlay(*environment, draft, layout, constraints, prepared);
  if (!build.context.has_value()) {
    return fail_batch(std::move(build.failure_reason));
  }

  const auto& primary_authority = *authorities.front();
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
      FastStaBuilder::projectResidentClockBridges(*context, *authorities.at(index), &draft, &context->clock_scopes.at(index).owned_clock_node_ids);
    }
    if (!FastStaTiming::updateClockProjection(*context, primary_authority)) {
      const auto detail = context->timing_summary.fallback_reason.empty() ? context->clock_name : context->timing_summary.fallback_reason;
      return fail_batch("timing_analysis_unavailable:" + detail);
    }
    warnCombinationalLoopIfPresent(*context);
    indexSharedClockScopes(*context);
    context->active_clock_scope_index.reset();
    const auto context_id = _contexts->contexts.size();
    _contexts->contexts.push_back(std::move(context));
    _contexts->context_valid.push_back(true);
    return {.shared_context_id = context_id, .clock_context_ids = {}, .failure_reason = {}};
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
    FastStaBuilder::projectResidentClockBridges(*context, *authorities.at(index), &draft);
    if (!FastStaTiming::updateClockProjection(*context, *authorities.at(index))) {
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
                               std::optional<FastStaContextId> constraint_source) -> FastStaBuildResult
{
  if (input.clock == nullptr && input.timing_graph == nullptr) {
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
      && (authority == nullptr || !authority->timing_valid || input.timing_graph != nullptr || input.clock == nullptr || input.committed_design == nullptr
          || input.constraints == nullptr || !input.propagate_all_clocks || !authority->propagate_all_clocks
          || authority->input_constraints != *input.constraints || authority->clock_name != input.clock->get_clock_name()
          || authority->clock_net_name != input.clock->get_clock_net_name() || prepared == nullptr || prepared->clock_name != authority->clock_name
          || prepared->clock_net_name != authority->clock_net_name))
    return {.failure_reason = "clock_projection_complete_source_unavailable"};
  auto build = FastStaBuilder::buildContext(*environment, input, prepared);
  if (!build.context.has_value()) {
    return FastStaBuildResult{.failure_reason = std::move(build.failure_reason)};
  }
  auto context = std::make_unique<FastStaContext>(std::move(build.context).value());
  context->driver_response_memo = _contexts->driver_response_memo;
  if (authority != nullptr) {
    FastStaBuilder::projectResidentClockBridges(*context, *authority, input.committed_design);
  }
  if (!(authority != nullptr ? FastStaTiming::updateClockProjection(*context, *authority) : FastStaTiming::update(*context))) {
    const auto detail = context->timing_summary.fallback_reason.empty() ? context->clock_name : context->timing_summary.fallback_reason;
    return FastStaBuildResult{.failure_reason = "timing_analysis_unavailable:" + detail};
  }
  // A combinational loop is a netlist defect, not an analysis failure: the
  // loop-closing edges were disabled so propagation on the acyclic remainder
  // is well defined. Surface it because timing inside the loop is undefined.
  warnCombinationalLoopIfPresent(*context);
  if (input.require_power && !FastStaPower::update(*context)) {
    return FastStaBuildResult{.failure_reason = "power_analysis_unavailable:" + context->clock_name};
  }

  const auto context_id = _contexts->contexts.size();
  _contexts->contexts.push_back(std::move(context));
  _contexts->context_valid.push_back(true);
  return FastStaBuildResult{.context_id = context_id, .failure_reason = {}};
}

auto FastSTA::synchronizeClockContext(FastStaContextId pending_id, const FastStaBuildInput& input) -> FastStaBuildResult
{
  auto* context = mutableContext(pending_id);
  const auto transaction = _contexts->transactions.find(pending_id);
  if (context == nullptr || transaction == _contexts->transactions.end() || input.constraints == nullptr) {
    return {.failure_reason = "clock_topology_transaction_unavailable"};
  }
  if (context->input_constraints != *input.constraints || context->propagate_all_clocks != input.propagate_all_clocks) {
    return {.failure_reason = "clock_topology_constraint_input_changed"};
  }
  if (context->owner_clock_scope_available != (input.clock != nullptr)
      || (input.clock != nullptr
          && (context->clock_name != input.clock->get_clock_name() || context->clock_net_name != input.clock->get_clock_net_name()
              || context->clock_period_ns != input.clock->get_clock_period_ns() || context->source_node_id >= context->nodes.size()
              || context->nodes.at(context->source_node_id).name != Design::getPinFullName(input.clock->get_clock_source())))) {
    // Five comparisons can reject here, so name the one that did.
    if (input.clock != nullptr) {
      const auto source_name
          = context->source_node_id < context->nodes.size() ? context->nodes.at(context->source_node_id).name : std::string{"<out_of_range>"};
      CTSLOG.warn(Loc::current(), "FastSTA: clock input changed for \"", context->clock_name, "\": name \"", context->clock_name, "\" -> \"",
                  input.clock->get_clock_name(), "\", net \"", context->clock_net_name, "\" -> \"", input.clock->get_clock_net_name(), "\", period ",
                  context->clock_period_ns, " -> ", input.clock->get_clock_period_ns(), ", source \"", source_name, "\" -> \"",
                  Design::getPinFullName(input.clock->get_clock_source()), "\".");
    } else {
      CTSLOG.warn(Loc::current(), "FastSTA: clock scope changed for \"", context->clock_name, "\": the context had a clock scope and the input has none.");
    }
    return {.failure_reason = "clock_topology_clock_input_changed"};
  }
  if (FastStaBuilder::matchesClockInput(*context, input)) {
    if (input.require_power && !context->power_valid) {
      return {.failure_reason = "clock_topology_complete_power_unavailable"};
    }
    return {.context_id = pending_id, .failure_reason = {}};
  }
  auto clock_input = input;
  clock_input.timing_graph = nullptr;
  auto build = FastStaBuilder::buildContext(*requireEnvironment(_environment), clock_input, context);
  if (!build.context.has_value()) {
    return {.failure_reason = std::move(build.failure_reason)};
  }
  const auto* source_edits = input.committed_design == nullptr ? nullptr : &input.committed_design->preexisting_clock_edits();
  if (source_edits != nullptr && FastStaBuilder::needsResidentSourceEdits(*context, *source_edits)) {
    // Source normalization changes resident logic arc and signal RC ownership.
    // Journal the complete state once, then keep the usual incremental path for
    // subsequent edits on the normalized clock topology.
    FastStaContextStore::TimingEditState original(*context);
    auto failure = FastStaBuilder::spliceClockContext(*context, std::move(*build.context), *input.constraints, source_edits);
    if (!failure && (!FastStaTiming::update(*context) || (input.require_power && !FastStaPower::update(*context)))) {
      failure = "clock_source_normalization_analysis_failed:" + context->timing_summary.fallback_reason;
    }
    if (failure) {
      original.swap(*context);
      return {.failure_reason = *failure};
    }
    transaction->second.edits.push_back(std::move(original));
    return {.context_id = pending_id, .failure_reason = {}};
  }
  std::unordered_set<FastStaNodeId> nodes(context->clock_overlay_node_ids.begin(), context->clock_overlay_node_ids.end());
  std::unordered_set<FastStaNetId> nets(context->clock_overlay_net_ids.begin(), context->clock_overlay_net_ids.end());
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    if (context->nodes.at(id).domain == FastStaNodeDomain::kClock) {
      nodes.insert(id);
    }
  }
  for (FastStaNetId id = 0U; id < context->nets.size(); ++id) {
    if (context->nets.at(id).domain == FastStaNetDomain::kClock) {
      nets.insert(id);
    }
  }
  for (const auto& node : build.context->nodes) {
    if (const auto found = context->node_id_by_name.find(node.name); found != context->node_id_by_name.end()) {
      nodes.insert(found->second);
    }
  }
  FastStaDirtyRegion before_region{
      .valid = true, .node_ids = {nodes.begin(), nodes.end()}, .net_ids = {nets.begin(), nets.end()}, .load_update_net_ids = {}, .start_node_ids = {}};
  std::erase_if(before_region.node_ids, [&](auto id) -> bool { return id >= context->input_node_count; });
  std::erase_if(before_region.net_ids, [&](auto id) -> bool { return id >= context->input_net_count; });
  // Clock propagation precedes logic propagation. Journal logic only once the
  // actual changed launch waveforms and current dependency closure are known.
  // The empty roster still captures complete relation/summary rollback state.
  const std::vector<FastStaNodeId> deferred_logic;
  FastStaContextStore::TimingEditState original(*context, &before_region, &deferred_logic);
  original.topology = std::make_unique<FastStaContextStore::ClockTopologyState>(*context, nodes);
  // A topology update publishes complete clock power. Preserve all untouched
  // power scalars as well when the preceding context had not requested power.
  std::erase_if(original.additional_node_power, [&](const auto& entry) -> bool { return entry.first >= context->input_node_count; });
  std::erase_if(original.additional_net_power, [&](const auto& entry) -> bool { return entry.first >= context->input_net_count; });
  if (context->power_valid) {
    for (FastStaNodeId id = 0U; id < context->input_node_count; ++id) {
      if (!nodes.contains(id)) {
        const auto& node = context->nodes.at(id);
        original.additional_node_power.push_back({id, {node.internal_power_w, node.leakage_power_w, node.area_um2}});
      }
    }
    for (FastStaNetId id = 0U; id < context->input_net_count; ++id) {
      if (!nets.contains(id)) {
        original.additional_net_power.emplace_back(id, context->nets.at(id).switching_power_w);
      }
    }
  }
  std::vector<FastStaNetDomain> old_net_domains;
  old_net_domains.reserve(context->input_net_count);
  for (FastStaNetId id = 0U; id < context->input_net_count; ++id) {
    old_net_domains.push_back(context->nets.at(id).domain);
  }
  const auto previous_launch_clocks = FastStaTiming::captureLaunchClocks(*context);
  auto failure = FastStaBuilder::spliceClockContext(*context, std::move(*build.context), *input.constraints, source_edits);
  if (!failure.has_value()) {
    failure = FastStaConstraints::prepare(*context);
  }
  // Domain preparation can discover clock-as-data dependencies. Preserve any
  // newly reached original net before clock propagation mutates its reductions.
  for (FastStaNetId id = 0U; id < context->input_net_count; ++id) {
    if (!nets.contains(id) && context->nets.at(id).domain != old_net_domains.at(id)) {
      original.nets.emplace_back(id, context->nets.at(id));
      original.nets.back().second.domain = old_net_domains.at(id);
      nets.insert(id);
      std::erase_if(original.additional_net_power, [&](const auto& entry) -> bool { return entry.first == id; });
    }
  }
  if (!failure) {
    failure = FastStaParasitics::rejectPreexistingRoutedClocks(*context);
  }
  if (failure.has_value()) {
    original.swap(*context);
    return {.failure_reason = *failure};
  }
  // Splicing invalidates topology hints. Reuse only the journal-owned immutable
  // logic graph after exact matching against the fully prepared current domains.
  context->logic_preparation = original.topology->logic_preparation;
  if (!fast_sta::PrepareLogicTopology(*context)) {
    original.swap(*context);
    return {.failure_reason = "clock_topology_logic_dependencies_invalid"};
  }
  FastStaDirtyRegion region{.valid = true, .node_ids = {}, .net_ids = {}, .load_update_net_ids = {}, .start_node_ids = {}};
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    if (context->nodes.at(id).domain == FastStaNodeDomain::kClock || (id < context->input_node_count && nodes.contains(id))) {
      region.node_ids.push_back(id);
    }
  }
  for (FastStaNetId id = 0U; id < context->nets.size(); ++id) {
    auto& net = context->nets.at(id);
    if (net.domain == FastStaNetDomain::kClock) {
      region.net_ids.push_back(id);
    } else if (nets.contains(id)) {
      net.clock_worst_slew_driver_timing = FastStaClockSlewStates<FastStaDmpDriverResult>{};
    }
  }
  // Constraint/domain preparation can expose an original logic node as a
  // clock node. Preserve its timing before the clock queue reaches it; the
  // topology journal already owns its original preparation and power fields.
  for (const auto id : region.node_ids) {
    if (id < context->input_node_count && !nodes.contains(id))
      original.logic.emplace_back(id, context->nodes.at(id));
  }
  const auto capture_logic = [&](const std::vector<bool>& affected) -> void {
    for (FastStaNodeId id = 0U; id < context->input_node_count; ++id) {
      if (affected.at(id) && context->nodes.at(id).domain == FastStaNodeDomain::kLogic && !nodes.contains(id))
        original.logic.emplace_back(id, context->nodes.at(id));
    }
  };
  if (!FastStaTiming::updateClockTopology(*context, region, &previous_launch_clocks, capture_logic)) {
    const auto reason = context->timing_summary.fallback_reason;
    original.swap(*context);
    return {.failure_reason = "clock_topology_analysis_failed:" + reason};
  }
  if (input.require_power && !FastStaPower::update(*context)) {
    original.swap(*context);
    return {.failure_reason = "clock_topology_power_analysis_failed"};
  }
  const auto responses = context->driver_response_memo->counters();
  CTSLOG.info(Loc::current(), "FastSTA complete topology dependency update: clock=", context->clock_name.empty() ? "declaration" : context->clock_name,
              ", launches=", context->timing_launches.size(), ", updated_logic_nodes=", context->timing_summary.updated_logic_node_count,
              ", visited_logic_nodes=", context->timing_summary.visited_logic_node_count, ", journal_logic_nodes=", original.logic.size(),
              ", timing_s=", context->timing_summary.runtime_s, ", session_driver_queries=", responses.queries, ", session_driver_hits=", responses.hits,
              ", session_load_queries=", responses.load_queries, ", session_load_hits=", responses.load_hits, ", session_load_entries=", responses.load_entries,
              ".");
  transaction->second.edits.push_back(std::move(original));
  return {.context_id = pending_id, .failure_reason = {}};
}

auto FastSTA::beginContextTransaction(FastStaContextId context_id) -> FastStaBuildResult
{
  const auto* context = queryContext(context_id);
  if (context == nullptr || !context->timing_valid || _contexts->transactions.contains(context_id) || _contexts->pending_by_committed.contains(context_id)) {
    return {.failure_reason = "complete_context_transaction_unavailable"};
  }
  const auto pending_id = _contexts->contexts.size();
  _contexts->contexts.push_back(nullptr);
  _contexts->context_valid.push_back(true);
  _contexts->transactions.emplace(pending_id, FastStaContextStore::ContextTransaction{.committed_id = context_id, .pending_id = pending_id, .edits = {}});
  _contexts->pending_by_committed.emplace(context_id, pending_id);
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
  for (const auto pending_id : pending_ids) {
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
    if (!context->timing_valid) {
      restore();
      return false;
    }
  }
  for (const auto pending_id : pending_ids) {
    const auto found = _contexts->transactions.find(pending_id);
    auto& transaction = found->second;
    _contexts->contexts.at(pending_id) = std::move(_contexts->contexts.at(transaction.committed_id));
    _contexts->context_valid.at(transaction.committed_id) = false;
    _contexts->pending_by_committed.erase(transaction.committed_id);
    _contexts->transactions.erase(found);
  }
  return true;
}

auto FastSTA::discardContextTransaction(FastStaContextId pending_id) -> bool
{
  const auto found = _contexts->transactions.find(pending_id);
  if (found == _contexts->transactions.end()) {
    return false;
  }
  auto& transaction = found->second;
  transaction.activate(*_contexts->contexts.at(transaction.committed_id), false);
  _contexts->context_valid.at(pending_id) = false;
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
}

auto FastSTA::queryClockElectricalScope(FastStaContextId context_id) const -> std::optional<FastStaClockElectricalScope>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::QueryClockElectricalScope(*context) : std::nullopt;
}

auto FastSTA::collectClockGraph(FastStaContextId context_id) const -> std::optional<FastStaClockGraph>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::CollectClockGraph(*context) : std::nullopt;
}

auto FastSTA::collectClockPathLimits(FastStaContextId context_id) const -> std::optional<FastStaClockPathLimits>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::CollectClockPathLimits(*context) : std::nullopt;
}

auto FastSTA::resolveClockArcCell(FastStaContextId context_id, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                                  const std::string& output_port, FastStaLibertyCell& out) const -> bool
{
  const auto* context = queryContext(context_id);
  return context != nullptr && fast_sta::ResolveClockArcCell(*context, inst_name, cell_master, input_port, output_port, out);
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

auto FastSTA::collectParasiticNetFacts(FastStaContextId context_id) const -> std::vector<FastStaParasiticNetFact>
{
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::CollectParasiticNetFacts(*context) : std::vector<FastStaParasiticNetFact>{};
}

auto FastSTA::queryContext(FastStaContextId context_id) const -> const FastStaContext*
{
  if (context_id >= _contexts->contexts.size() || context_id >= _contexts->context_valid.size() || !_contexts->context_valid.at(context_id)) {
    return nullptr;
  }
  auto storage_id = context_id;
  if (const auto transaction = _contexts->transactions.find(context_id); transaction != _contexts->transactions.end()) {
    storage_id = transaction->second.committed_id;
    transaction->second.activate(*_contexts->contexts.at(storage_id), true);
  } else if (const auto pending = _contexts->pending_by_committed.find(context_id); pending != _contexts->pending_by_committed.end()) {
    _contexts->transactions.at(pending->second).activate(*_contexts->contexts.at(storage_id), false);
  }
  const auto* context = _contexts->contexts.at(storage_id).get();
  if (context == nullptr) {
    return nullptr;
  }
  if (context->wrapper != nullptr && context->liberty_revision != 0U && context->liberty_revision != context->wrapper->queryLibertyRevision()) {
    return nullptr;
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
