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
#include <omp.h>

#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "FastSTABuilder.hh"
#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAConstraints.hh"
#include "FastSTAContextStore.hh"
#include "FastSTADriverResponseMemo.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTAParasitics.hh"
#include "FastSTAPower.hh"
#include "FastSTATiming.hh"
#include "Logger.hh"
#include "Utility.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "session/FastSTAContextQueries.hh"
#include "state/FastSTADirtyRegion.hh"
#include "timing/FastSTAElectrical.hh"

namespace icts {
namespace {
auto applyClockScope(FastStaContext& context, const FastStaClockScope& scope) -> void
{
  context.scoped_view_cache.invalidate();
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

auto requireEnvironment(const std::optional<FastStaEnvironment>& environment) -> const FastStaEnvironment*
{
  return environment.has_value() ? &*environment : nullptr;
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

auto matchesLogicNode(const FastStaNode& a, const FastStaNode& b) -> bool
{
  if (a.domain != b.domain || a.case_value != b.case_value || a.kind != b.kind || a.top_level != b.top_level || a.input != b.input || a.output != b.output
      || a.source_pin != b.source_pin || a.incoming_net_id != b.incoming_net_id || !std::ranges::equal(a.output_net_ids, b.output_net_ids)
      || a.inputCapPf() != b.inputCapPf() || a.maxSlewNs() != b.maxSlewNs() || a.source_model != b.source_model || a.location != b.location
      || a.physical_orientation != b.physical_orientation) {
    return false;
  }
  if (a.domain != FastStaNodeDomain::kClock) {
    return true;
  }
  if (a.name() != b.name() || a.clock_inactive != b.clock_inactive || a.clockTiming() != b.clockTiming()) {
    return false;
  }
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    if (a.side().early_timing[edge] != b.side().early_timing[edge] || a.side().late_timing[edge] != b.side().late_timing[edge]) {
      return false;
    }
  }
  return true;
}

auto matchesLogicNet(const FastStaContext& source, const FastStaContext& target, const FastStaNet& a, const FastStaNet& b) -> bool
{
  if (a.domain != FastStaNetDomain::kLogic && b.domain != FastStaNetDomain::kLogic) {
    return true;
  }
  return a.domain == b.domain && a.name() == b.name() && a.driver_node_id == b.driver_node_id && a.external_pad_boundary == b.external_pad_boundary
         && std::ranges::equal(source.netLoads(a), target.netLoads(b)) && a.signal_rc == b.signal_rc && a.wire_cap_pf == b.wire_cap_pf
         && a.load_cap_pf == b.load_cap_pf && a.source_net == b.source_net && a.maxFanout() == b.maxFanout();
}

auto matchesLogicPublication(const FastStaContext& source, const FastStaContext& target) -> bool
{
  if (source.live_pins == nullptr || source.live_pins != target.live_pins || &source.logicGraph() != &target.logicGraph()
      || source.timing_clock_names != target.timing_clock_names || source.input_constraints != target.input_constraints
      || source.case_values != target.case_values || source.nodes.size() != target.nodes.size() || source.nets.size() != target.nets.size()
      || source.clock_overlay_node_ids != target.clock_overlay_node_ids || source.clock_overlay_net_ids != target.clock_overlay_net_ids) {
    return false;
  }
  for (FastStaNodeId id = 0U; id < source.nodes.size(); ++id) {
    if (!matchesLogicNode(source.nodes[id], target.nodes[id])) {
      return false;
    }
  }
  for (FastStaNetId id = 0U; id < source.nets.size(); ++id) {
    if (!matchesLogicNet(source, target, source.nets[id], target.nets[id])) {
      return false;
    }
  }
  return true;
}

}  // namespace

struct FastSTA::ClockContextFinishState
{
  std::span<FastStaClockPathCapture> inspect_paths;
  bool defer_logic_until_commit = false;
  std::optional<FastStaContextId> shared_logic_source;
  FastStaContextStore::TimingEditState* original = nullptr;
  FastStaDirtyRegion* region = nullptr;
  std::vector<bool>* nodes = nullptr;
  const FastStaLaunchClockSnapshot* previous_launch_clocks = nullptr;
  const PreexistingClockEdits* source_edits = nullptr;
};

namespace {

auto applyClockContextNetDomainEdits(FastStaContext& context, FastStaContextStore::TimingEditState& original, std::unordered_set<FastStaNetId>& nets,
                                     const std::vector<FastStaNetDomain>& old_domains) -> void
{
  for (FastStaNetId id = 0U; id < context.input_net_count; ++id) {
    if (!nets.contains(id) && context.nets.at(id).domain != old_domains.at(id)) {
      original.nets.emplace_back(id, context.nets.at(id));
      original.nets.back().second.domain = old_domains.at(id);
      nets.insert(id);
    }
  }
}

auto reduceEditedClockSignalNets(FastStaContext& context, const std::unordered_set<FastStaNetId>& edited_signal_nets) -> std::optional<std::string>
{
  for (const auto id : edited_signal_nets) {
    if (context.nets[id].domain == FastStaNetDomain::kLogic && !FastStaParasitics::reduceClockNets(context, std::span(&id, 1U))) {
      return "clock_topology_edited_signal_rc_unavailable";
    }
  }
  return std::nullopt;
}

}  // namespace

auto FastSTA::queryContext(FastStaContextId context_id, std::optional<std::size_t> scope_index) const -> const FastStaContext*
{
  std::scoped_lock lock(_context_query_mutex);
  if (context_id >= _contexts->contexts.size() || context_id >= _contexts->context_valid.size() || !_contexts->context_valid.at(context_id)) {
    return nullptr;
  }
  if (const auto view = _contexts->clock_scope_handles.find(context_id); view != _contexts->clock_scope_handles.end()) {
    context_id = view->second.owner;
    scope_index = view->second.scope;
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
auto FastSTA::queryContextShared(FastStaContextId context_id, std::optional<std::size_t> scope_index) const -> std::shared_ptr<const FastStaContext>
{
  std::scoped_lock lock(_context_query_mutex);
  const auto* context = queryContext(context_id, scope_index);
  if (context == nullptr) {
    return nullptr;
  }
  FastStaContextId owner = context_id;
  std::optional<std::size_t> selected_scope = scope_index;
  if (const auto view = _contexts->clock_scope_handles.find(context_id); view != _contexts->clock_scope_handles.end()) {
    owner = view->second.owner;
    selected_scope = view->second.scope;
  } else if (!selected_scope) {
    if (const auto primary = _contexts->primary_scope_indices.find(context_id); primary != _contexts->primary_scope_indices.end()) {
      selected_scope = primary->second;
    }
  }
  if (selected_scope && owner < _contexts->contexts.size() && _contexts->contexts.at(owner) != nullptr) {
    const auto& views = _contexts->contexts.at(owner)->scoped_view_cache.views;
    if (*selected_scope < views.size() && views.at(*selected_scope).get() == context) {
      return views.at(*selected_scope);
    }
  }
  for (const auto& stored : _contexts->contexts) {
    if (stored.get() == context) {
      return stored;
    }
  }
  return nullptr;
}
auto FastSTA::mutableContext(FastStaContextId context_id) -> FastStaContext*
{
  std::scoped_lock lock(_context_query_mutex);
  if (_contexts->pending_by_committed.contains(context_id) || queryContext(context_id) == nullptr) {
    return nullptr;
  }
  const auto transaction = _contexts->transactions.find(context_id);
  auto* context = _contexts->contexts.at(transaction == _contexts->transactions.end() ? context_id : transaction->second.committed_id).get();
  if (context != nullptr) {
    context->scoped_view_cache.invalidate();
  }
  return context;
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
  std::scoped_lock lock(_context_query_mutex);
  return collectSlewFacts<FastStaSlewStatus>(queryContext(context_id), nodes, true,
                                             [](auto& result, auto index, auto slew) -> void { result[index] = std::move(slew); });
}
auto FastSTA::collectClockSlewLimits(FastStaContextId context_id, std::span<const FastStaNodeId> nodes) const
    -> std::optional<std::vector<FastStaClockSlewLimit>>
{
  std::scoped_lock lock(_context_query_mutex);
  return collectSlewFacts<FastStaClockSlewLimit>(queryContext(context_id), nodes, false, [](auto& result, auto index, const auto& slew) -> void {
    const auto edge_limit = [&](std::size_t edge) -> double {
      return slew.constraint_available && slew.limit_available_by_edge[edge] ? slew.max_slew_by_edge_ns[edge] : std::numeric_limits<double>::infinity();
    };
    result[index] = {{edge_limit(0U), edge_limit(1U)}, true, slew.violated};
  });
}
auto FastSTA::collectParasiticNetFacts(FastStaContextId context_id) const -> std::vector<FastStaParasiticNetFact>
{
  std::scoped_lock lock(_context_query_mutex);
  const auto* context = queryContext(context_id);
  return context != nullptr ? fast_sta::CollectParasiticNetFacts(*context) : std::vector<FastStaParasiticNetFact>{};
}
auto FastSTA::setEndpointInsertionDelay(FastStaContextId context_id, FastStaNodeId node_id, double early_ns, double late_ns) -> bool
{
  std::scoped_lock lock(_context_query_mutex);
  auto* context = mutableContext(context_id);
  if (context == nullptr || node_id >= context->nodes.size() || !std::isfinite(early_ns) || !std::isfinite(late_ns)) {
    return false;
  }
  context->endpoint_insertion_delay_ns[node_id] = {early_ns, late_ns};
  return true;
}

namespace fast_sta {

namespace {

auto collectParasiticNetFact(const FastStaContext& context, const FastStaNet& net) -> std::optional<FastStaParasiticNetFact>
{
  if (!net.parasiticValid() || net.driver_node_id >= context.nodes.size()) {
    return std::nullopt;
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
  if (net.reducedSignal() != nullptr) {
    materialized = net;
    if (!FastStaParasitics::materializeSignalNet(context, *materialized)) {
      throw std::logic_error("FastSTA cannot reconstruct imported signal RC: " + net.name());
    }
  }
  const auto& parasitic = materialized.has_value() ? materialized->parasitic() : net.parasitic();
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
  return fact;
}

}  // namespace

auto CollectParasiticNetFacts(const FastStaContext& context) -> std::vector<FastStaParasiticNetFact>
{
  std::vector<FastStaParasiticNetFact> facts;
  facts.reserve(context.nets.size());
  for (const auto& net : context.nets) {
    if (const auto fact = collectParasiticNetFact(context, net); fact.has_value()) {
      facts.push_back(std::move(*fact));
    }
  }
  std::ranges::sort(facts, {}, &FastStaParasiticNetFact::net_name);
  return facts;
}

}  // namespace fast_sta

auto FastSTA::prepareClockContextBuild(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                       std::optional<FastStaContextId> route_source_context, std::unique_ptr<FastStaContext>* captured_routes,
                                       ScopedFastStaContext* last_route_owner, std::optional<FastStaContext>& build_context)
    -> std::optional<FastStaBuildResult>
{
  if (!_contexts->transactions.contains(pending_id)) {
    return FastStaBuildResult{.failure_reason = "clock_topology_transaction_unavailable"};
  }
  auto clock_input = input;
  clock_input.timing_graph = nullptr;
  const FastStaContext* route_source = nullptr;
  if (route_source_context.has_value() && !_contexts->transactions.contains(*route_source_context)
      && !_contexts->pending_by_committed.contains(*route_source_context)) {
    route_source = queryContext(*route_source_context);
  }
  auto build = FastStaBuilder::buildContext(*requireEnvironment(_environment), clock_input, &context, route_source);
  if (!build.context.has_value()) {
    return FastStaBuildResult{.failure_reason = std::move(build.failure_reason)};
  }
  if (last_route_owner != nullptr) {
    build.context->clock_wire_physical_environment.reset();
    last_route_owner->reset();
    (void) Utility::releaseMemory();
  }
  if (captured_routes != nullptr) {
    *captured_routes = makeRouteSource(*build.context);
  }
  build_context = std::move(build.context);
  return std::nullopt;
}

auto FastSTA::synchronizeClockContextBuildNormalized(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                                     std::span<FastStaClockPathCapture> inspect_paths, std::optional<FastStaContext>& build_context,
                                                     std::optional<FastStaBuildResult>& result) -> bool
{
  const auto* source_edits = input.committed_design == nullptr ? nullptr : &input.committed_design->preexisting_clock_edits();
  const bool normalize_source = source_edits != nullptr && FastStaBuilder::needsResidentSourceEdits(context, *source_edits);
  const bool journal_source_edits
      = normalize_source && input.compact_trial_timing && source_edits->absorbed_insts.empty() && source_edits->absorbed_preexisting_net_names.empty();
  if (!normalize_source || journal_source_edits) {
    return false;
  }
  const bool compact_timing = input.compact_trial_timing || !inspect_paths.empty();
  FastStaContextStore::TimingEditState original(context, nullptr, false, compact_timing);
  const auto logic_preparation = context.logic_preparation;
  if (!build_context.has_value()) {
    result = FastStaBuildResult{.failure_reason = "clock_context_build_unavailable"};
    return true;
  }
  auto failure = FastStaBuilder::spliceClockContext(context, std::move(*build_context), *input.constraints, source_edits, input.deferred_signal_net_filter);
  if (!failure) {
    context.logic_preparation = logic_preparation;
  }
  if (!failure) {
    const bool timed = FastStaTiming::update(context, input.defer_logic_timing, original.cold_state.get(), compact_timing);
    const bool power_ok = (!input.require_power && !input.optional_power) || FastStaPower::update(context) || !input.require_power;
    if (!timed || !power_ok) {
      failure = "clock_source_normalization_analysis_failed:" + context.timing_summary.fallback_reason;
    }
  }
  if (failure) {
    original.swap(context);
    result = FastStaBuildResult{.failure_reason = *failure};
    return true;
  }
  if (!inspect_paths.empty()) {
    if (inspect_paths.front().batch != nullptr && input.committed_design != nullptr && !validateReceipts(context, *input.committed_design)) {
      original.swap(context);
      result = FastStaBuildResult{.failure_reason = "clock_batch_receipt_invalid"};
      return true;
    }
    if (auto analysis = fast_sta::AnalyzeLogic(context, {}, inspect_paths); !analysis.complete()) {
      original.swap(context);
      result = FastStaBuildResult{.failure_reason = analysis.diagnostic};
      return true;
    }
  }
  _contexts->transactions.at(pending_id).edits.push_back(std::move(original));
  result = FastStaBuildResult{.context_id = pending_id, .failure_reason = {}};
  return true;
}

auto FastSTA::collectClockContextBuildInputs(FastStaContext& context, const FastStaContext& built, const FastStaBuildInput& input, std::vector<bool>& nodes,
                                             std::unordered_set<FastStaNetId>& nets, std::unordered_set<FastStaNetId>& edited_signal_nets) -> bool
{
  const auto* source_edits = input.committed_design == nullptr ? nullptr : &input.committed_design->preexisting_clock_edits();
  const bool normalize_source = source_edits != nullptr && FastStaBuilder::needsResidentSourceEdits(context, *source_edits);
  const bool journal_source_edits
      = normalize_source && input.compact_trial_timing && source_edits->absorbed_insts.empty() && source_edits->absorbed_preexisting_net_names.empty();
  nodes.assign(context.nodes.size(), false);
  nets = {context.clock_overlay_net_ids.begin(), context.clock_overlay_net_ids.end()};
  for (const auto id : context.clock_overlay_node_ids) {
    nodes.at(id) = true;
  }
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    nodes[id] = nodes[id] || context.nodes[id].domain == FastStaNodeDomain::kClock;
  }
  for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    if (context.nets[id].domain == FastStaNetDomain::kClock) {
      nets.insert(id);
    }
  }
  for (const auto& node : built.nodes) {
    if (const auto found = context.findNodeId(node.name()); found < context.nodes.size()) {
      nodes[found] = true;
    }
  }
  if (journal_source_edits) {
    for (FastStaNodeId id = 0U; id < context.input_node_count; ++id) {
      const auto& node = context.nodes[id];
      if (!source_edits->inst_edits.contains(node.instName())) {
        continue;
      }
      nodes[id] = true;
      const auto record = [&](FastStaNetId net) -> void {
        if (net < context.input_net_count && context.nets[net].domain == FastStaNetDomain::kLogic
            && (input.deferred_signal_net_filter == nullptr || input.deferred_signal_net_filter->contains(net))) {
          edited_signal_nets.insert(net);
        }
      };
      record(node.incoming_net_id);
      std::ranges::for_each(node.output_net_ids, record);
    }
    nets.insert(edited_signal_nets.begin(), edited_signal_nets.end());
  }
  if (input.deferred_signal_net_filter != nullptr) {
    for (const auto id : *input.deferred_signal_net_filter) {
      if (id < context.input_net_count && context.nets.at(id).domain == FastStaNetDomain::kLogic) {
        edited_signal_nets.insert(id);
        nets.insert(id);
      }
    }
  }
  return journal_source_edits;
}

namespace {

auto captureClockLogic(FastStaContextStore::TimingEditState& original, FastStaContext& context, const FastStaBuildInput& input, const std::vector<bool>& nodes,
                       const fast_sta::LogicAnalysis& analysis) -> void
{
  if (input.compact_trial_timing) {
    original.logic_publication.emplace(FastStaContextStore::TimingEditState::LogicPublication{
        std::move(context.logic_timing), std::move(context.compact_logic_timing), std::move(context.logic_tags_by_node)});
  } else if (analysis.baseline != nullptr) {
    original.logic.reserve(original.logic.size() + analysis.updated_logic_node_count);
    for (FastStaNodeId id = 0U; id < context.input_node_count; ++id) {
      if (analysis.includes(id) && context.nodes.at(id).domain == FastStaNodeDomain::kLogic && !nodes[id]) {
        original.logic.emplace_back(id, context, true);
      }
    }
  }
  original.relations = std::move(context.timing_relations);
  original.stored_checks = std::move(context.stored_checks);
  original.seeds = std::move(context.timing_relation_seeds);
  original.complete = true;
}

auto prepareClockContextConstraints(FastStaContext& context, const std::vector<bool>& nodes, FastStaContextStore::TimingEditState& original)
    -> std::optional<std::string>
{
  std::vector<bool> recorded(context.input_node_count);
  return FastStaConstraints::prepare(context, nullptr, [&](FastStaNodeId id) -> void {
    if (id < context.input_node_count && !nodes[id] && !recorded[id]) {
      original.topology->preparation.emplace_back(id, context.nodes[id]);
      recorded[id] = true;
    }
  });
}

}  // namespace

auto FastSTA::rejectClockTrial(const FastStaContext& context, const FastStaBuildInput& input, std::span<const FastStaClockPathCapture> inspect_paths,
                               const FastStaDirtyRegion& region, const PreexistingClockEdits* source_edits, bool& bypass_skew_rejected) -> bool
{
  if (!inspect_paths.empty() && inspect_paths.front().batch != nullptr && input.committed_design != nullptr
      && !validateReceipts(context, *input.committed_design)) {
    return true;
  }
  if (input.gate_trial_baseline == nullptr) {
    return false;
  }
  if (input.gate_bypass_trial) {
    bypass_skew_rejected = gateBypassFailsSkewChecks(context, input.gate_trial_baseline->bypass_skew_witnesses);
    return bypass_skew_rejected;
  }
  return source_edits != nullptr && !source_edits->gate_resizes.empty()
         && gateTrialFailsPulseChecks(context, region.node_ids, *input.gate_trial_baseline, source_edits->gate_resizes.back().resized_instances);
}

namespace {

auto recordClockContextLogic(FastStaContext& context, const FastStaDirtyRegion& region, const std::vector<bool>& nodes, const FastStaBuildInput& input,
                             FastStaContextStore::TimingEditState& original) -> void
{
  for (const auto id : region.node_ids) {
    if (id >= context.input_node_count || nodes[id]) {
      continue;
    }
    const auto& node = context.nodes[id];
    if ((input.require_power || input.optional_power) && node.kind == FastStaNodeKind::kBufferOutput && node.domain == FastStaNodeDomain::kClock) {
      const auto& side = node.side();
      original.additional_node_power.push_back({id, {side.internal_power_w, side.leakage_power_w, side.area_um2}});
    }
    original.logic.emplace_back(id, context, false);
  }
}

auto buildClockContextRegion(FastStaContext& context, const std::vector<bool>& nodes, std::unordered_set<FastStaNetId>& nets) -> FastStaDirtyRegion
{
  FastStaDirtyRegion region{.valid = true, .node_ids = {}, .net_ids = {}, .load_update_net_ids = {}, .start_node_ids = {}};
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    if (context.nodes.at(id).domain == FastStaNodeDomain::kClock || (id < context.input_node_count && nodes[id])) {
      region.node_ids.push_back(id);
    }
  }
  for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    auto& net = context.nets.at(id);
    if (net.domain == FastStaNetDomain::kClock) {
      region.net_ids.push_back(id);
    } else if (nets.contains(id)) {
      net.resetDriverTiming();
    }
  }
  return region;
}

}  // namespace

auto FastSTA::finishClockContextBuild(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                      const ClockContextFinishState& state) -> FastStaBuildResult
{
  auto inspect_paths = state.inspect_paths;
  const bool defer_logic_until_commit = state.defer_logic_until_commit;
  const auto shared_logic_source = state.shared_logic_source;
  auto& original = *state.original;
  auto& region = *state.region;
  auto& nodes = *state.nodes;
  const auto& previous_launch_clocks = *state.previous_launch_clocks;
  const auto* source_edits = state.source_edits;
  auto transaction = _contexts->transactions.find(pending_id);
  const auto capture_logic = [&](const fast_sta::LogicAnalysis& analysis) -> void { captureClockLogic(original, context, input, nodes, analysis); };
  const bool lazy_logic = input.defer_logic_timing && inspect_paths.empty();
  auto deferred = defer_logic_until_commit && !lazy_logic ? std::make_unique<fast_sta::PendingLogicPublication>() : nullptr;
  bool reused_logic = false;
  const auto reuse_logic = [&]() -> const FastStaTimingSummary* {
    if (!shared_logic_source || !deferred || context.logic_tags_valid || context.compact_logic_timing) {
      return nullptr;
    }
    const auto anchor = _contexts->transactions.find(*shared_logic_source);
    if (anchor == _contexts->transactions.end() || !anchor->second.deferred_logic || !anchor->second.deferred_logic->analysis.compact_publication) {
      return nullptr;
    }
    const auto* source = queryContext(*shared_logic_source);
    if (source == nullptr || !matchesLogicPublication(*source, context)) {
      return nullptr;
    }
    reused_logic = true;
    return &source->timing_summary;
  };
  bool bypass_skew_rejected = false;
  const auto reject_clock_trial = [&]() -> bool { return rejectClockTrial(context, input, inspect_paths, region, source_edits, bypass_skew_rejected); };
  if (!FastStaTiming::updateClockTopology(context, region, &previous_launch_clocks, capture_logic, inspect_paths, deferred.get(), lazy_logic, reuse_logic,
                                          input.compact_trial_timing, reject_clock_trial, input.require_power)) {
    const auto reason = bypass_skew_rejected ? "gate_trial_skew_rejected" : context.timing_summary.fallback_reason;
    original.swap(context);
    return {.failure_reason = "clock_topology_analysis_failed:" + reason};
  }
  if ((input.require_power || input.optional_power) && !FastStaPower::update(context) && input.require_power) {
    original.swap(context);
    return {.failure_reason = "clock_topology_power_analysis_failed"};
  }
  const auto responses = context.driver_response_memo->counters();
  CTSLOG.info(Loc::current(), "FastSTA complete topology dependency update: clock=", context.clock_name.empty() ? "declaration" : context.clock_name,
              ", launches=", context.logicGraph().launches.size(), ", updated_logic_nodes=", context.timing_summary.updated_logic_node_count,
              ", visited_logic_nodes=", context.timing_summary.visited_logic_node_count, ", journal_logic_nodes=", original.logic.size(),
              ", shared_logic=", reused_logic, ", timing_s=", context.timing_summary.runtime_s, ", session_driver_queries=", responses.queries,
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

auto FastSTA::synchronizeClockContextBuild(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                           const ClockContextBuildOptions& options) -> FastStaBuildResult
{
  const auto route_source_context = options.route_source_context;
  auto inspect_paths = options.inspect_paths;
  const bool defer_logic_until_commit = options.defer_logic_until_commit;
  auto* captured_routes = options.captured_routes;
  auto* last_route_owner = options.last_route_owner;
  const auto shared_logic_source = options.shared_logic_source;
  std::optional<FastStaContext> build_context;
  if (const auto failure = prepareClockContextBuild(pending_id, context, input, route_source_context, captured_routes, last_route_owner, build_context)) {
    return *failure;
  }
  std::optional<FastStaBuildResult> normalized_result;
  if (synchronizeClockContextBuildNormalized(pending_id, context, input, inspect_paths, build_context, normalized_result)) {
    return normalized_result.value_or(FastStaBuildResult{.failure_reason = "clock_context_normalization_unavailable"});
  }
  if (!build_context.has_value()) {
    return {.failure_reason = "clock_context_build_unavailable"};
  }
  const auto* source_edits = input.committed_design == nullptr ? nullptr : &input.committed_design->preexisting_clock_edits();
  std::vector<bool> nodes;
  std::unordered_set<FastStaNetId> nets;
  std::unordered_set<FastStaNetId> edited_signal_nets;
  collectClockContextBuildInputs(context, *build_context, input, nodes, nets, edited_signal_nets);
  FastStaDirtyRegion before_region{.valid = true, .node_ids = {}, .net_ids = {nets.begin(), nets.end()}, .load_update_net_ids = {}, .start_node_ids = {}};
  for (FastStaNodeId id = 0U; id < context.input_node_count; ++id) {
    if (nodes[id]) {
      before_region.node_ids.push_back(id);
    }
  }
  std::erase_if(before_region.net_ids, [&](auto id) -> bool { return id >= context.input_net_count; });
  FastStaContextStore::TimingEditState original(context, &before_region, false, input.compact_trial_timing);
  original.topology = std::make_unique<FastStaContextStore::ClockTopologyState>(context);
  if (!edited_signal_nets.empty()) {
    original.signal_rc_storage = context.signal_rc_storage;
  }
  std::vector<FastStaNetDomain> old_net_domains;
  old_net_domains.reserve(context.input_net_count);
  for (FastStaNetId id = 0U; id < context.input_net_count; ++id) {
    old_net_domains.push_back(context.nets.at(id).domain);
  }
  const auto previous_launch_clocks = input.compact_trial_timing ? FastStaLaunchClockSnapshot{} : FastStaTiming::captureLaunchClocks(context);
  auto failure = FastStaBuilder::spliceClockContext(context, std::move(*build_context), *input.constraints, source_edits, input.deferred_signal_net_filter);
  if (!failure.has_value()) {
    failure = prepareClockContextConstraints(context, nodes, original);
  }
  applyClockContextNetDomainEdits(context, original, nets, old_net_domains);
  decltype(old_net_domains){}.swap(old_net_domains);
  before_region = {};
  if (!failure) {
    failure = FastStaParasitics::rejectPreexistingRoutedClocks(context);
  }
  if (!failure && !edited_signal_nets.empty()) {
    failure = reduceEditedClockSignalNets(context, edited_signal_nets);
  }
  if (failure.has_value()) {
    original.swap(context);
    return {.failure_reason = *failure};
  }
  context.logic_preparation = original.topology->logic_preparation;
  FastStaDirtyRegion region = buildClockContextRegion(context, nodes, nets);
  recordClockContextLogic(context, region, nodes, input, original);
  decltype(nets){}.swap(nets);
  if (!inspect_paths.empty() || defer_logic_until_commit || input.compact_trial_timing) {
    decltype(nodes){}.swap(nodes);
  }
  return finishClockContextBuild(pending_id, context, input,
                                 {.inspect_paths = inspect_paths,
                                  .defer_logic_until_commit = defer_logic_until_commit,
                                  .shared_logic_source = shared_logic_source,
                                  .original = &original,
                                  .region = &region,
                                  .nodes = &nodes,
                                  .previous_launch_clocks = &previous_launch_clocks,
                                  .source_edits = source_edits});
}

}  // namespace icts
