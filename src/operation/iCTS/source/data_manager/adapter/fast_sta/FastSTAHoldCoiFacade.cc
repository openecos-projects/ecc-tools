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
 * @file FastSTAHoldCoiFacade.cc
 * @brief FastSTA hold-cone facade methods.
 */
#include <cmath>
#include <queue>
#include <ranges>

#include "FastSTA.hh"
#include "FastSTAClockState.hh"
#include "FastSTAContextStore.hh"
#include "Utility.hh"
#include "timing/FastSTAClockGateResizePrivate.hh"
#include "timing/FastSTAHoldCoi.hh"
#include "timing/FastSTALogicAnalysis.hh"
#include "timing/FastSTATimingLookup.hh"

namespace icts {

namespace {

auto transitionName(FastStaTransition transition) -> const char*
{
  return transition == FastStaTransition::kRise ? "rise" : "fall";
}

auto buildBackwardCone(const FastStaContext& context, const FastStaLogicPreparation& preparation, const FastStaGateResizeTarget& target)
    -> std::optional<std::vector<bool>>
{
  std::vector<bool> cone_nodes(context.nodes.size(), false);
  std::queue<FastStaNodeId> pending;
  const auto enqueue = [&](FastStaNodeId id) -> void {
    if (id < cone_nodes.size() && !cone_nodes[id]) {
      cone_nodes[id] = true;
      pending.push(id);
    }
  };
  const auto clock = context.findNodeId(target.clock_pin);
  const auto output = context.findNodeId(target.output_pin);
  if (clock >= context.nodes.size() || output >= context.nodes.size()) {
    return std::nullopt;
  }
  // Clock and output pins are context endpoints. Only controls seed the
  // backward traversal, which keeps unrelated data cones out of the analysis.
  cone_nodes[clock] = true;
  cone_nodes[output] = true;
  for (const auto& pin : target.control_pins) {
    const auto control = context.findNodeId(pin);
    if (control >= context.nodes.size() || context.nodes[control].case_value.has_value()) {
      continue;
    }
    enqueue(control);
  }
  bool active_control = false;
  while (!pending.empty()) {
    const auto id = pending.front();
    pending.pop();
    active_control = true;
    if (id >= preparation.traversal.incoming.size()) {
      return std::nullopt;
    }
    for (const auto& [predecessor, _] : preparation.traversal.incoming.at(id)) {
      enqueue(static_cast<FastStaNodeId>(predecessor));
    }
  }
  return active_control ? std::optional{std::move(cone_nodes)} : std::nullopt;
}

auto collectConeSignalNets(const FastStaContext& context, const std::vector<bool>& cone, const PreexistingClockEdits& edits) -> std::unordered_set<FastStaNetId>
{
  std::unordered_set<FastStaNetId> nets;
  for (FastStaNodeId id = 0U; id < context.nodes.size() && id < cone.size(); ++id) {
    if (!cone[id] || !edits.inst_edits.contains(context.nodes[id].instName())) {
      continue;
    }
    const auto add = [&](FastStaNetId net) -> void {
      if (net < context.input_net_count && context.nets[net].domain == FastStaNetDomain::kLogic) {
        nets.insert(net);
      }
    };
    add(context.nodes[id].incoming_net_id);
    for (const auto net : context.nodes[id].output_net_ids) {
      add(net);
    }
  }
  return nets;
}

auto addRelation(FastStaGateResizeMeasurements& result, const FastStaTimingRelationFact& fact, FastStaNodeId clock, std::span<const FastStaNodeId> controls)
    -> void
{
  if (fact.check != FastStaTimingCheckKind::kHold || !fact.clock_gating || fact.capture_clock_node_id != clock
      || std::ranges::find(controls, fact.capture_node_id) == controls.end() || !std::isfinite(fact.slack_ns)) {
    return;
  }
  constexpr std::uint64_t kRelationSeed = 1469598103934665603ULL;
  constexpr std::uint64_t kRelationMultiplier = 1099511628211ULL;
  std::uint64_t identity_hash = kRelationSeed;
  for (const auto byte : fact.relation_id) {
    identity_hash ^= static_cast<unsigned char>(byte);
    identity_hash *= kRelationMultiplier;
  }
  const FastStaGateResizeMeasurements::RelationKey key{.launch_node_id = fact.launch_node_id,
                                                       .capture_node_id = fact.capture_node_id,
                                                       .launch_clock_node_id = fact.launch_clock_node_id,
                                                       .capture_clock_node_id = fact.capture_clock_node_id,
                                                       .check = fact.check,
                                                       .data_transition = fact.data_transition,
                                                       .launch_clock_transition = fact.launch_clock_transition,
                                                       .capture_clock_transition = fact.capture_clock_transition,
                                                       .reference_transition = fact.reference_transition,
                                                       .clock_gating = fact.clock_gating,
                                                       .asynchronous = fact.asynchronous,
                                                       .output_delay = fact.output_delay,
                                                       .identity_hash = identity_hash};
  result.relations[key] = {fact.slack_ns, fact.adverse_clock_skew_ns, true};
  const auto [it, inserted] = result.hold_slack_ns.emplace(fact.relation_id, fact.slack_ns);
  if (!inserted) {
    it->second = std::min(it->second, fact.slack_ns);
  }
}

auto propagateHoldCone(const FastStaContext* context, const std::vector<bool>& cone, const fast_sta::LogicTraversal& traversal, fast_sta::LogicAnalysis& result)
    -> bool
{
  // A COI only needs local Liberty responses. Avoid materializing the
  // design-wide response memo for this short-lived cone transaction.
  fast_sta::LogicResponseCache response_cache;
  fast_sta::LogicAnalysis slew_analysis;
  slew_analysis.initialize(*context, false, &cone, true, true, {}, &traversal, false, false);
  fast_sta::SeedLogicRootSlew(*context, traversal, slew_analysis);
  fast_sta::LogicSlewSnapshot slew_snapshot;
  if (!fast_sta::SeedLogicTiming(*context, {}, slew_analysis, &response_cache)
      || !fast_sta::PropagateLogicTiming(*context, traversal, slew_analysis, &response_cache, nullptr, &slew_snapshot)) {
    CTSLOG.info(Loc::current(), "Clock gate hold COI direct slew propagation failed: diagnostic=", slew_analysis.diagnostic);
    return false;
  }
  slew_snapshot.retainIndex(slew_analysis);
  slew_analysis = {};
  response_cache.releaseSlewSamples();

  // Keep launch-output storage explicit for the certified result.  The slew
  // pass may use path-only compaction, but collapsing launch outputs here can
  // discard one of the exact launch identities needed by gating hold checks.
  result.initialize(*context, !context->constraints.clocks.empty(), &cone, false, false, {}, &traversal, false, false);
  if (!fast_sta::SeedLogicTiming(*context, {}, result, &response_cache)
      || !fast_sta::PropagateLogicTiming(*context, traversal, result, &response_cache, &slew_snapshot)) {
    CTSLOG.info(Loc::current(), "Clock gate hold COI direct timing propagation failed: diagnostic=", result.diagnostic);
    return false;
  }
  return true;
}

auto recordIntegratedHold(const FastStaContext* context, const FastStaTimingCheck& check, const FastStaTimingPoint& capture, const FastStaTimingPoint& data,
                          FastStaTransition transition, std::span<const FastStaNodeId> controls, FastStaGateResizeMeasurements& measurements) -> bool
{
  const auto control = check.data_node_id;
  auto requirement = std::isnan(check.requirement_override_ns) ? std::optional<double>{} : std::optional{check.requirement_override_ns};
  if (!requirement && context->wrapper != nullptr) {
    const auto& data_node = context->nodes.at(control);
    const auto& master = data_node.cellMaster().empty() ? context->symbol(check.cell_master) : data_node.cellMaster();
    std::size_t fallback_count = 0U;
    std::size_t extrema_count = 0U;
    const auto measured = FastStaLiberty::queryTimingCheck(*context->wrapper, master, context->symbol(check.clock_port), context->symbol(check.data_port),
                                                           check.kind, check.clock_transition, transition, capture.slew_ns, data.slew_ns, fallback_count,
                                                           extrema_count, FastStaConstraints::caseLookup(*context, data_node.instName()), check.asynchronous);
    if (measured.status == FastStaCheckStatus::kInactive) {
      return true;
    }
    if (measured.status == FastStaCheckStatus::kMeasured) {
      requirement = measured.requirement_ns;
    }
  }
  if (!requirement) {
    return false;
  }
  *requirement = FastStaConstraints::applyDerate(*requirement, *context, true, false, transition, SdcDerateDelayKind::kCheck,
                                                 context->nodes.at(control).instName(), context->nodes.at(control).cellMaster());
  if (const auto fact = FastStaEvents::relation(*context, check, transition, data, capture, *requirement, {})) {
    addRelation(measurements, *fact, check.clock_node_id, controls);
  }
  return true;
}

auto collectIntegratedHolds(const FastStaContext* context, FastStaNodeId clock, std::span<const FastStaNodeId> controls, const fast_sta::LogicAnalysis& result,
                            FastStaGateResizeMeasurements& measurements) -> bool
{
  for (const auto& check : context->logicGraph().checks) {
    const auto control = check.data_node_id;
    if (!check.clock_gating || check.kind != FastStaTimingCheckKind::kHold || check.clock_node_id != clock
        || std::ranges::find(controls, control) == controls.end()) {
      continue;
    }
    const auto& capture_node = context->nodes.at(check.clock_node_id);
    const auto capture = capture_node.side().late_timing.at(fast_sta::TransitionIndex(check.clock_transition));
    if (!capture.valid) {
      return false;
    }
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      FastStaTimingPoint scratch;
      const auto sources = fast_sta::TimingSources(result, control, fast_sta::TransitionIndex(transition), true, scratch);
      for (const auto& data : sources) {
        if (!data.valid) {
          continue;
        }
        const auto rule = FastStaEvents::rule(*context, check, transition, data, capture);
        if (rule.exempt) {
          continue;
        }
        if (!recordIntegratedHold(context, check, capture, data, transition, controls, measurements))
          return false;
      }
    }
  }
  return true;
}

void collectHoldArrivals(const FastStaNode& output_node, FastStaGateResizeMeasurements& measurements)
{
  for (const bool early : {true, false}) {
    for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto& point = (early ? output_node.side().early_timing : output_node.side().late_timing).at(fast_sta::TransitionIndex(edge));
      if (point.valid && std::isfinite(point.arrival_ns) && !point.clockName().empty()) {
        const auto key
            = std::string(early ? "early|" : "late|") + transitionName(edge) + "|" + point.clockName() + "|" + transitionName(point.launch_clock_transition);
        measurements.arrival_ns.emplace(key, point.arrival_ns);
      }
    }
  }
}

auto measureHoldCone(const FastStaContext* context, const FastStaGateResizeTarget& target, const fast_sta::LogicAnalysis& result)
    -> std::optional<FastStaGateResizeMeasurements>
{
  const auto clock = context->findNodeId(target.clock_pin);
  const auto output = context->findNodeId(target.output_pin);
  if (clock >= context->nodes.size() || output >= context->nodes.size()) {
    return std::nullopt;
  }
  std::vector<FastStaNodeId> controls;
  controls.reserve(target.control_pins.size());
  for (const auto& pin : target.control_pins) {
    const auto control = context->findNodeId(pin);
    if (control < context->nodes.size() && !context->nodes[control].case_value.has_value()) {
      controls.push_back(control);
    }
  }
  if (controls.empty()) {
    return std::nullopt;
  }
  FastStaGateResizeMeasurements measurements;
  if (target.combinational_active_clock_level) {
    std::vector<FastStaTimingRelationFact> composed;
    for (const auto control : controls) {
      if (!composedGateChecks(*context, target, clock, control, output, composed, &result)) {
        return std::nullopt;
      }
    }
    for (const auto& fact : composed) {
      addRelation(measurements, fact, clock, controls);
    }
  } else if (!collectIntegratedHolds(context, clock, controls, result, measurements)) {
    return std::nullopt;
  }
  if (measurements.hold_slack_ns.empty()) {
    CTSLOG.info(Loc::current(), "Clock gate hold COI direct relation extraction empty");
    return std::nullopt;
  }
  collectHoldArrivals(context->nodes[output], measurements);
  CTSLOG.info(Loc::current(), "Clock gate hold COI: certified=1, visited_logic_node_count=", result.visited_logic_node_count,
              ", checked_relations=", measurements.hold_slack_ns.size(),
              ", minimum_slack_ns=", std::ranges::min_element(measurements.hold_slack_ns, {}, [](const auto& item) -> double { return item.second; })->second);
  return measurements;
}

auto prepareHoldCone(const FastStaContext* candidate, const FastStaGateResizeTarget& target, const Design& design, std::optional<std::vector<bool>>& cone,
                     std::unordered_set<FastStaNetId>& signal_net_filter) -> bool
{
  if (candidate == nullptr) {
    return false;
  }
  const auto preparation = candidate->logic_preparation != nullptr ? candidate->logic_preparation : fast_sta::MakeLogicPreparation(*candidate);
  if (preparation == nullptr || !preparation->diagnostic.empty()) {
    return false;
  }
  cone = buildBackwardCone(*candidate, *preparation, target);
  if (!cone) {
    return false;
  }
  signal_net_filter = collectConeSignalNets(*candidate, *cone, design.preexisting_clock_edits());
  return true;
}

auto evaluatePreparedCone(const FastStaContext* context, const FastStaGateResizeTarget& target, const Design& design, std::optional<std::vector<bool>>& cone,
                          std::unordered_set<FastStaNetId>& signal_net_filter) -> std::optional<FastStaGateResizeMeasurements>
{
  if (context == nullptr || !context->timing_valid || !context->clock_timing_valid || context->wrapper == nullptr || target.control_pins.empty()) {
    return std::nullopt;
  }
  if ((!cone || cone->size() > context->nodes.size()) && !prepareHoldCone(context, target, design, cone, signal_net_filter)) {
    return std::nullopt;
  }
  if (!cone) {
    return std::nullopt;
  }
  cone->resize(context->nodes.size(), false);
  for (const auto& launch : context->logicGraph().launches) {
    if (launch.output_node_id < cone->size() && (*cone)[launch.output_node_id] && launch.clock_node_id < cone->size()) {
      (*cone)[launch.clock_node_id] = true;
    }
  }
  const auto preparation = context->logic_preparation != nullptr ? context->logic_preparation : fast_sta::MakeLogicPreparation(*context);
  if (preparation == nullptr || !preparation->diagnostic.empty()) {
    return std::nullopt;
  }
  fast_sta::LogicAnalysis result;
  if (!propagateHoldCone(context, *cone, preparation->traversal, result))
    return std::nullopt;
  return measureHoldCone(context, target, result);
}

}  // namespace

auto FastSTA::collectHoldCoi(FastStaContextId context_id, std::span<const FastStaGateResizeTarget> targets,
                             std::span<const std::string> required_relations) const -> FastStaHoldCoiCertificate
{
  const auto* context = queryContext(context_id);
  return context == nullptr ? FastStaHoldCoiCertificate{.certified = false, .stats = {.fallback_reason = "coi_context_unavailable"}}
                            : BuildFastStaHoldCoi(*context, targets, required_relations);
}

auto FastSTA::releaseDriverResponseLoadResponses() -> void
{
  std::scoped_lock lock(_context_query_mutex);
  if (_contexts != nullptr && _contexts->driver_response_memo != nullptr) {
    _contexts->driver_response_memo->releaseLoadResponses();
  }
}

auto FastSTA::contextRequiresPower(FastStaContextId context_id) const -> bool
{
  const auto* context = queryContext(context_id);
  return context != nullptr && context->power_valid;
}

auto FastSTA::contextTimingPolicy(FastStaContextId context_id) const -> std::optional<TimingContextPolicy>
{
  const auto* context = queryContext(context_id);
  return context == nullptr ? std::nullopt : context->built_timing_policy;
}

auto FastSTA::evaluateHoldCoi(FastStaContextId source, const FastStaGateResizeTarget& target, const SdcClockData& constraints, const Design& design,
                              const ClockLayout& layout, std::optional<FastStaContextId> reusable_routes) -> std::optional<FastStaGateResizeMeasurements>
{
  // Proposal-route contexts intentionally contain only the physical clock
  // overlay.  They are useful as a route source, but cannot answer a logic
  // cone query by themselves.  Rebuild that overlay into a scoped transaction
  // on the complete source context and defer the unrelated logic publication.
  // The transaction is discarded on return, so this verification never changes
  // the incumbent context.
  std::optional<ScopedFastStaContext> transaction;
  const FastStaContext* context = nullptr;
  std::optional<std::vector<bool>> cone;
  std::unordered_set<FastStaNetId> signal_net_filter;
  if (reusable_routes) {
    const auto* routes = queryContext(*reusable_routes);
    if (routes != nullptr && routes->timing_valid && routes->clock_timing_valid
        && (!routes->logicGraph().arcs.empty() || !routes->logicGraph().launches.empty() || !routes->logicGraph().checks.empty())) {
      context = routes;
    }
  }
  // The pending overlay and the committed graph share storage. Querying the
  // source while a candidate is active would switch its timing back to CP1.
  (void) prepareHoldCone(context != nullptr ? context : queryContext(source), target, design, cone, signal_net_filter);
  if (context == nullptr) {
    (void) Utility::releaseMemory();
    const auto pending = beginContextTransaction(source);
    if (!pending.ok() || !pending.context_id) {
      return std::nullopt;
    }
    transaction.emplace(this, *pending.context_id);
    const auto* source_context = queryContext(source);
    if (source_context == nullptr || !source_context->timing_valid || source_context->clock_name.empty() || source_context->clock_net_name.empty()) {
      return std::nullopt;
    }
    const auto* clock = design.findClock(source_context->clock_name, source_context->clock_net_name);
    if (clock == nullptr) {
      return std::nullopt;
    }
    const auto synchronized = synchronizeClockContext(*pending.context_id,
                                                      {.clock = clock,
                                                       .constraints = &constraints,
                                                       .require_power = false,
                                                       .committed_design = &design,
                                                       .committed_layout = &layout,
                                                       .propagate_all_clocks = true,
                                                       .defer_logic_timing = true,
                                                       .compact_trial_timing = true,
                                                       .optional_power = false,
                                                       .deferred_signal_net_filter = &signal_net_filter},
                                                      reusable_routes);
    if (!synchronized.ok()) {
      CTSLOG.info(Loc::current(), "Clock gate hold COI direct synchronization failed: reason=", synchronized.failure_reason);
      return std::nullopt;
    }
    context = queryContext(*pending.context_id);
  }
  return evaluatePreparedCone(context, target, design, cone, signal_net_filter);
}

}  // namespace icts
