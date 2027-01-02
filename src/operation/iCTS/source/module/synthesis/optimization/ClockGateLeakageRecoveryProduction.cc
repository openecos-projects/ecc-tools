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
 * @file ClockGateLeakageRecoveryProduction.cc @brief Production clock-gate leakage recovery pass. */
#include <iterator>
#include <memory>
#include <queue>
#include <unordered_set>

#include "ClockOptSession.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "synthesis/conditioning/ClockGateLeakageRecovery.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
namespace {

auto subtreeAdjacency(const FastStaClockGraph& graph) -> std::vector<std::vector<FastStaNodeId>>
{
  std::vector<std::vector<FastStaNodeId>> outgoing(graph.nodes.size());
  for (const auto& edge : graph.edges) {
    if (edge.from_node_id < outgoing.size() && edge.to_node_id < graph.nodes.size()) {
      outgoing[edge.from_node_id].push_back(edge.to_node_id);
    }
  }
  return outgoing;
}
auto querySubtreeLatest(const FastStaClockGraph& graph, std::string_view output_name) -> std::optional<double>
{
  const auto output = std::ranges::find_if(graph.nodes, [&](const auto& node) -> bool { return node.name == output_name; });
  if (output == graph.nodes.end()) {
    return std::nullopt;
  }
  const auto outgoing = subtreeAdjacency(graph);
  std::queue<FastStaNodeId> pending;
  std::unordered_set<FastStaNodeId> visited;
  pending.push(output->id);
  std::optional<double> latest;
  while (!pending.empty()) {
    const auto id = pending.front();
    pending.pop();
    if (!visited.insert(id).second || id >= graph.nodes.size()) {
      continue;
    }
    const auto& node = graph.nodes[id];
    if (outgoing[id].empty() || node.sink) {
      for (const auto& state : node.timing_states) {
        if (state.analysis == FastStaClockGraphAnalysis::kLate && std::isfinite(state.arrival_ns)) {
          latest = std::max(latest.value_or(state.arrival_ns), state.arrival_ns);
        }
      }
      if (!latest && node.arrival_ns && std::isfinite(*node.arrival_ns)) {
        latest = node.arrival_ns;
      }
    }
    for (const auto next : outgoing[id]) {
      pending.push(next);
    }
  }
  return latest;
}

auto queryGateMargins(DataManager& manager, FastStaContextId context, std::optional<FastStaContextId> fallback, const FastStaGateResizeTarget& target)
    -> LeakageRecoveryMargins
{
  LeakageRecoveryMargins margins;
  auto local = manager.getFastSTA().measureClockGateLocalMargins(context, target);
  if (!local.available() && fallback && *fallback != context) {
    const auto alternate = manager.getFastSTA().measureClockGateLocalMargins(*fallback, target);
    const auto available_count = [](const auto& value) -> unsigned {
      return static_cast<unsigned>(value.setup_available) + static_cast<unsigned>(value.hold_available) + static_cast<unsigned>(value.pulse_available)
             + static_cast<unsigned>(value.slew_available) + static_cast<unsigned>(value.cap_available);
    };
    if (available_count(alternate) > available_count(local)) {
      local = alternate;
    }
  }
  margins.setup_slack_ns = local.setup_slack_ns;
  margins.hold_slack_ns = local.hold_slack_ns;
  margins.pulse_margin_ns = local.pulse_margin_ns;
  margins.slew_margin_ns = local.slew_margin_ns;
  margins.cap_margin_pf = local.cap_margin_pf;
  margins.setup_available = local.setup_available;
  margins.hold_available = local.hold_available;
  margins.pulse_available = local.pulse_available;
  margins.slew_available = local.slew_available;
  margins.cap_available = local.cap_available;
  return margins;
}

struct RecoveryTrialContext
{
  DataManager* manager;
  std::unique_ptr<Design>* retained_design;
  ClockLayout* layout;
  std::optional<std::vector<ClockEvalState>>* retained;
  std::optional<ClockOptContext>* facts;
  ScopedFastStaContext* retained_context;
  std::function<bool(std::size_t, std::string_view, const std::string&)> certify_override;
  std::vector<ScopedFastStaContext> measurement_contexts;
  std::map<std::string, std::size_t> candidate_filter_rejections;
};

void updateRecoveryReceipt(PreexistingClockEdits& edits, const Inst* inst, const PreexistingInstEdit& edit, const auto& existing)
{
  auto receipt = std::ranges::find_if(edits.gate_resizes, [&](const auto& item) -> bool { return item.gate == inst->get_name(); });
  if (receipt == edits.gate_resizes.end()) {
    edits.gate_resizes.push_back({inst->get_name(), {inst->get_name()}, {}, {}});
    receipt = std::prev(edits.gate_resizes.end());
  } else if (std::ranges::find(receipt->resized_instances, inst->get_name()) == receipt->resized_instances.end()) {
    receipt->resized_instances.push_back(inst->get_name());
  }
  if (edit.new_master == edit.original_master && edit.new_location == edit.original_location && edit.new_orientation == edit.original_orientation
      && receipt != edits.gate_resizes.end() && receipt->moved_neighbors.empty() && receipt->buffer_moves.empty()) {
    edits.inst_edits.erase(existing);
    std::erase_if(edits.gate_resizes, [&](const auto& item) -> bool { return item.gate == inst->get_name(); });
  }
}

void applyRecoveryGeometry(Inst* inst, std::string_view master, CellOrientation orientation, const WrapperCellMasterGeometry& geometry)
{
  inst->set_cell_master(std::string(master));
  inst->set_orientation(orientation);
  inst->set_master_pin_geometry(orientation);
  for (auto* pin : inst->get_pins()) {
    if (pin != nullptr && geometry.signal_pin_offsets.contains(pin->get_name())) {
      pin->set_location(inst->get_location() + geometry.signal_pin_offsets.at(pin->get_name()));
    }
  }
}

auto applyRecoverySwap(Design& design, Wrapper& wrapper, std::size_t clock_index, std::string_view instance_name, std::string_view master) -> bool
{
  const auto clocks = design.get_clocks();
  if (clock_index >= clocks.size() || clocks[clock_index] == nullptr) {
    return false;
  }
  auto* inst = design.findInst(std::string(instance_name));
  const auto* arc = inst == nullptr ? nullptr : clocks[clock_index]->findPropagationArc(inst);
  if (inst == nullptr || arc == nullptr || arc->input_pin == nullptr || arc->output_pin == nullptr) {
    return false;
  }
  auto& edits = design.mutable_preexisting_clock_edits();
  if (inst->get_cell_master() == master) {
    return true;
  }
  const auto orientation = inst->get_orientation().has_value() ? inst->get_orientation() : wrapper.queryInstOrientation(inst->get_name());
  if (!orientation) {
    return false;
  }
  const auto geometry = wrapper.queryCellMasterGeometry(std::string(master));
  const auto oriented = geometry ? geometry->oriented(*orientation) : std::nullopt;
  if (!oriented) {
    return false;
  }
  const auto hasDontTouchNet = [&](const PreexistingInstEdit& edit) -> bool {
    return std::ranges::any_of(edit.resize_pin_bindings, [&](const auto& entry) -> bool { return design.dont_touch_nets().contains(entry.second.net); });
  };
  auto existing = edits.inst_edits.find(inst->get_name());
  if (existing != edits.inst_edits.end()) {
    auto& edit = existing->second;
    if (edit.resize_input.empty()) {
      edit.resize_input = arc->input_pin->get_name();
    }
    if (edit.resize_output.empty()) {
      edit.resize_output = arc->output_pin->get_name();
    }
    edit.new_master = std::string(master);
    edit.new_orientation = orientation;
    if (!wrapper.captureClockResizePinBindings(edit)) {
      return false;
    }
    if (hasDontTouchNet(edit)) {
      return false;
    }
    applyRecoveryGeometry(inst, master, *orientation, *oriented);
    updateRecoveryReceipt(edits, inst, edit, existing);
    return true;
  }
  PreexistingInstEdit edit{.inst_name = inst->get_name(),
                           .original_master = inst->get_cell_master(),
                           .new_master = std::string(master),
                           .original_location = inst->get_location(),
                           .new_location = inst->get_location(),
                           .original_orientation = orientation,
                           .new_orientation = orientation,
                           .resize_input = arc->input_pin->get_name(),
                           .resize_output = arc->output_pin->get_name()};
  if (!wrapper.captureClockResizePinBindings(edit)) {
    return false;
  }
  if (hasDontTouchNet(edit)) {
    return false;
  }
  applyRecoveryGeometry(inst, master, *orientation, *oriented);
  edits.inst_edits.emplace(edit.inst_name, std::move(edit));
  edits.gate_resizes.push_back({inst->get_name(), {inst->get_name()}, {}, {}});
  return true;
}

auto tryRecoverGateMaster(RecoveryTrialContext& context, std::size_t clock_index, std::string_view instance_name, const std::string& master) -> bool
{
  if (context.certify_override) {
    return context.certify_override(clock_index, instance_name, master);
  }
  auto trial = context.retained_design->get()->clone();
  auto* inst = trial->findInst(std::string(instance_name));
  if (inst == nullptr) {
    return false;
  }
  if (!applyRecoverySwap(*trial, context.manager->getWrapper(), clock_index, instance_name, master)) {
    return false;
  }
  ScopedFastStaContext measured_context;
  if (!context.facts->has_value() || !context.retained->has_value()) {
    return false;
  }
  auto trial_layout = *context.layout;
  if (!ClockLayoutProjection::refreshNetGeometry(trial_layout, *trial, context.retained_design->get()).ok()) {
    return false;
  }
  auto measured = collect(*context.manager, *trial, trial_layout, **context.facts, measured_context, std::nullopt, nullptr, nullptr);
  if (!measured || clock_index >= measured->size() || clock_index >= context.retained->value().size()) {
    return false;
  }
  const auto& before = context.retained->value().at(clock_index);
  const auto& after = measured->at(clock_index);
  if (after.violations.total() > before.violations.total() || after.native_violations > before.native_violations
      || after.endpoints.latest() > before.endpoints.latest() + kTimingEpsilonNs || riseSpan(after.endpoints) > riseSpan(before.endpoints) + kTimingEpsilonNs
      || after.endpoints.skew() > before.endpoints.skew() + kTimingEpsilonNs) {
    return false;
  }
  const auto path_count = std::min(before.clock_paths.size(), after.clock_paths.size());
  for (std::size_t path = 0U; path < path_count; ++path) {
    const double allowed_slack = std::min(before.clock_paths[path].timing.slack_ns, 0.0);
    if (after.clock_paths[path].timing.slack_ns < allowed_slack - kTimingEpsilonNs) {
      return false;
    }
  }
  *context.layout = std::move(trial_layout);
  context.retained_design->swap(trial);
  *context.retained = std::move(measured);
  *context.retained_context = std::move(measured_context);
  (void) Utility::releaseMemory();
  return true;
}

auto checkRecoveredTiming(const ClockEvalState& before, const ClockEvalState& after) -> LeakageBatchCertification
{
  const auto reject = [&](std::string_view reason) -> LeakageBatchCertification {
    CTSLOG.info(Loc::current(), "Clock gate leakage recovery batch rejected: clock=", before.clock_name, ", reason=", reason,
                ", latest_before=", before.endpoints.latest(), ", latest_after=", after.endpoints.latest(), ", rise_span_before=", riseSpan(before.endpoints),
                ", rise_span_after=", riseSpan(after.endpoints), ", skew_before=", before.endpoints.skew(), ", skew_after=", after.endpoints.skew(),
                ", drv_before=", before.violations.total(), ", drv_after=", after.violations.total(), ", native_before=", before.native_violations[0], "/",
                before.native_violations[1], "/", before.native_violations[2], ", native_after=", after.native_violations[0], "/", after.native_violations[1],
                "/", after.native_violations[2]);
    (void) Utility::releaseMemory();
    return {.accepted = false, .reason = std::string(reason)};
  };
  if (after.violations.total() > before.violations.total() || after.native_violations > before.native_violations) {
    return reject("drv");
  }
  if (after.endpoints.latest() > before.endpoints.latest() + kTimingEpsilonNs) {
    return reject("latest");
  }
  if (riseSpan(after.endpoints) > riseSpan(before.endpoints) + kTimingEpsilonNs) {
    return reject("rise_span");
  }
  if (after.endpoints.skew() > before.endpoints.skew() + kTimingEpsilonNs) {
    return reject("skew");
  }
  const auto path_count = std::min(before.clock_paths.size(), after.clock_paths.size());
  for (std::size_t path = 0U; path < path_count; ++path) {
    const double allowed_slack = std::min(before.clock_paths[path].timing.slack_ns, 0.0);
    if (after.clock_paths[path].timing.slack_ns < allowed_slack - kTimingEpsilonNs) {
      return reject("negative_slack_regression");
    }
  }
  return {.accepted = true};
}

auto certifyRecoveryBatch(RecoveryTrialContext& context, std::span<const LeakageSwapProposal> proposals) -> LeakageBatchCertification
{
  if (proposals.empty()) {
    return {.accepted = false, .reason = "empty_batch"};
  }
  if (context.certify_override) {
    for (const auto& proposal : proposals) {
      if (!context.certify_override(proposal.clock_index, proposal.instance_name, proposal.master)) {
        return {.accepted = false, .reason = "override_rejected"};
      }
    }
    return {.accepted = true};
  }
  if (!context.facts->has_value() || !context.retained->has_value()) {
    return {.accepted = false, .reason = "missing_facts"};
  }
  auto trial = context.retained_design->get()->clone();
  for (const auto& proposal : proposals) {
    if (!applyRecoverySwap(*trial, context.manager->getWrapper(), proposal.clock_index, proposal.instance_name, proposal.master)) {
      return {.accepted = false, .reason = "preexisting_edit_sync_failed"};
    }
  }
  auto trial_layout = *context.layout;
  if (!ClockLayoutProjection::refreshNetGeometry(trial_layout, *trial, context.retained_design->get()).ok()) {
    (void) Utility::releaseMemory();
    return {.accepted = false, .reason = "projection_failed"};
  }
  ScopedFastStaContext measured_context;
  auto measured = collect(*context.manager, *trial, trial_layout, **context.facts, measured_context, std::nullopt, nullptr, nullptr);
  if (!measured || measured->size() != context.retained->value().size()) {
    (void) Utility::releaseMemory();
    return {.accepted = false, .reason = "collection_failed"};
  }
  for (std::size_t index = 0U; index < measured->size(); ++index) {
    const auto& before = context.retained->value().at(index);
    const auto& after = measured->at(index);
    if (auto check = checkRecoveredTiming(before, after); !check.accepted) {
      return check;
    }
  }
  *context.layout = std::move(trial_layout);
  context.retained_design->swap(trial);
  *context.retained = std::move(*measured);
  *context.retained_context = std::move(measured_context);
  (void) Utility::releaseMemory();
  return {.accepted = true};
}

auto makeRecoveryCertifier(RecoveryTrialContext& trial, std::size_t clock_index, std::string instance_name) -> LeakageSwapCertifier
{
  return [&trial, clock_index, instance_name = std::move(instance_name)](const std::string& master) mutable -> bool {
    return tryRecoverGateMaster(trial, clock_index, instance_name, master);
  };
}

auto recoveryTarget(DataManager& manager, const ClockPropagationArc& arc) -> FastStaGateResizeTarget
{
  FastStaGateResizeTarget target{.clock_pin = Design::getPinFullName(arc.input_pin),
                                 .output_pin = Design::getPinFullName(arc.output_pin),
                                 .control_pins = {},
                                 .combinational_active_clock_level = std::nullopt,
                                 .combinational_active_control_level = std::nullopt,
                                 .changed_instances = {arc.inst->get_name()}};
  auto controls
      = manager.getWrapper().queryIntegratedClockGateControlsForTiming(arc.inst->get_cell_master(), arc.input_pin->get_name(), arc.output_pin->get_name());
  if (!controls) {
    std::vector<std::string> netlist_controls;
    for (const auto* pin : arc.inst->get_pins()) {
      if (pin != nullptr && pin != arc.input_pin && pin != arc.output_pin && pin->get_type() != PinType::kOut) {
        netlist_controls.push_back(pin->get_name());
      }
    }
    if (!netlist_controls.empty()) {
      controls = std::move(netlist_controls);
    }
  }
  if (controls) {
    for (const auto& port : *controls) {
      target.control_pins.push_back(arc.inst->get_name() + "/" + port);
    }
  }
  return target;
}
auto recoveryOutputLoad(DataManager& manager, FastStaContextId context_id, const ClockPropagationArc& arc) -> double
{
  double output_load_pf = 0.0;
  if (arc.output_pin->get_net() != nullptr) {
    for (const auto* load : arc.output_pin->get_net()->get_loads()) {
      output_load_pf += manager.getWrapper().queryPinCapacitance(load).value_or(0.0);
    }
    if (const auto status = manager.getFastSTA().queryCapStatus(context_id, arc.output_pin->get_net()->get_name());
        status && std::isfinite(status->load_cap_pf)) {
      output_load_pf = status->load_cap_pf;
    }
  }
  return output_load_pf;
}
struct RecoveryClock
{
  const Clock* clock;
  FastStaContextId context_id;
  std::optional<FastStaContextId> context;
  std::shared_ptr<const FastStaClockGraph> timing_graph;
  double clock_latest_before;
};
auto acceptsRecoveryGeometry(RecoveryTrialContext& trial, Wrapper& wrapper, const std::optional<WrapperCellMasterGeometry>& current, const std::string& name)
    -> bool
{
  if (!current) {
    ++trial.candidate_filter_rejections["geometry"];
    return false;
  }
  const auto geometry = wrapper.queryCellMasterGeometry(name);
  if (!geometry) {
    ++trial.candidate_filter_rejections["geometry_missing"];
  } else if (geometry->footprint.site_name != current->footprint.site_name) {
    ++trial.candidate_filter_rejections["geometry_site"];
  } else if (geometry->footprint.height_dbu != current->footprint.height_dbu) {
    ++trial.candidate_filter_rejections["geometry_height"];
  } else if (geometry->footprint.width_dbu > current->footprint.width_dbu) {
    ++trial.candidate_filter_rejections["geometry_width"];
  } else {
    return true;
  }
  return false;
}
auto recoveryFilter(DataManager& manager, RecoveryTrialContext& trial, const ClockPropagationArc& arc, const ClockCellCandidate& current_value,
                    const RecoveryClock& timing) -> std::pair<LeakageRecoveryMargins, std::function<bool(const ClockCellCandidate&)>>
{
  const auto* clock = timing.clock;
  const auto context_id = timing.context_id;
  const auto context = timing.context;
  const auto target = recoveryTarget(manager, arc);
  const auto current_geometry = manager.getWrapper().queryCellMasterGeometry(arc.inst->get_cell_master());
  const double output_load_pf = recoveryOutputLoad(manager, context_id, arc);
  const double current_delay_ns = std::ranges::max(current_value.metrics.delay_ns);
  const auto input_status = manager.getFastSTA().querySlewStatus(context_id, Design::getPinFullName(arc.input_pin));
  const double input_slew_ns = input_status && std::isfinite(input_status->slew_ns) ? input_status->slew_ns : std::ranges::max(current_value.metrics.slew_ns);
  const double slew_budget_ns = manager.getConfig().get_clock_buf_tran(clock->get_clock_name());
  const auto local_margins = queryGateMargins(manager, context_id, context, target);
  const auto candidate_filter
      = [&manager, &trial, timing_graph = timing.timing_graph, clock_latest_before = timing.clock_latest_before, current_geometry, output_load_pf,
         current_delay_ns, input_slew_ns, slew_budget_ns, local_margins, clock_port = arc.input_pin->get_name(), output_port = arc.output_pin->get_name(),
         output_name = Design::getPinFullName(arc.output_pin), instance_name = arc.inst->get_name(), current_master = arc.inst->get_cell_master(),
         timing_context = context_id](const ClockCellCandidate& candidate) -> bool {
    if (!acceptsRecoveryGeometry(trial, manager.getWrapper(), current_geometry, candidate.name)) {
      return false;
    }
    FastStaLibertyCell cell;
    if (!manager.getFastSTA().resolveClockArcCell(timing_context, instance_name, candidate.name, std::string(clock_port), std::string(output_port), cell)) {
      ++trial.candidate_filter_rejections["arc_resolution"];
      return false;
    }
    const auto wave = StageTimingModel::evaluateDriver(cell, {input_slew_ns, input_slew_ns}, output_load_pf, FastStaAnalysisKind::kLate);
    const auto electrical = manager.getWrapper().queryLibertyElectricalPin(candidate.name, std::string(output_port));
    if (!wave) {
      ++trial.candidate_filter_rejections["waveform_missing"];
      return false;
    }
    if (electrical.max_cap_pf && output_load_pf > *electrical.max_cap_pf) {
      ++trial.candidate_filter_rejections["cap_limit"];
      return false;
    }
    if (std::ranges::max(wave->slew_ns) > slew_budget_ns + kTimingEpsilonNs) {
      ++trial.candidate_filter_rejections["slew_limit"];
      return false;
    }
    FastStaLibertyCell current_cell;
    const auto current_wave = manager.getFastSTA().resolveClockArcCell(timing_context, instance_name, current_master, std::string(clock_port),
                                                                       std::string(output_port), current_cell)
                                  ? StageTimingModel::evaluateDriver(current_cell, {input_slew_ns, input_slew_ns}, output_load_pf, FastStaAnalysisKind::kLate)
                                  : std::nullopt;
    const double baseline_delay_ns = current_wave ? std::ranges::max(current_wave->delay_ns) : current_delay_ns;
    const double delay_delta_ns = std::ranges::max(wave->delay_ns) - baseline_delay_ns;
    if (!(delay_delta_ns < local_margins.setup_slack_ns)) {
      ++trial.candidate_filter_rejections["setup_slack"];
      return false;
    }
    if (timing_graph) {
      const auto subtree_latest_ns = querySubtreeLatest(*timing_graph, output_name);
      if (subtree_latest_ns && delay_delta_ns > clock_latest_before - *subtree_latest_ns - kTimingEpsilonNs) {
        ++trial.candidate_filter_rejections["late_frontier"];
        return false;
      }
    }
    return true;
  };
  return std::pair{local_margins, candidate_filter};
}

auto collectRecoveryRequests(DataManager& manager, std::unique_ptr<Design>& retained_design, std::optional<std::vector<ClockEvalState>>& retained,
                             std::optional<ClockOptContext>& facts, ScopedFastStaContext& retained_context, RecoveryTrialContext& trial)
    -> std::vector<ClockGateLeakageRecoveryRequest>
{
  std::vector<ClockGateLeakageRecoveryRequest> requests;
  std::unordered_set<std::string> seen;
  const auto& policy = manager.getClockCellPolicy();
  const auto find_current = [&](const std::string& master) -> const ClockCellCandidate* {
    const auto found = std::ranges::find_if(
        policy.discovered, [&](const auto& candidate) -> bool { return candidate.name == master && candidate.role == ClockCellRole::kClockGate; });
    return found == policy.discovered.end() ? nullptr : &*found;
  };
  if (!retained.has_value() || !facts.has_value()) {
    return requests;
  }
  const auto& retained_states = *retained;
  const auto clocks = retained_design->get_clocks();
  for (std::size_t clock_index = 0U; clock_index < clocks.size(); ++clock_index) {
    const auto* clock = clocks[clock_index];
    if (clock == nullptr) {
      continue;
    }
    const auto placement_locked = [](const Inst* inst) -> bool {
      return inst == nullptr || inst->get_placement_status() == PlacementStatus::kFixed || inst->get_placement_status() == PlacementStatus::kCover
             || inst->get_placement_status() == PlacementStatus::kUnknown;
    };
    const bool has_mutable_clock_gate = std::ranges::any_of(clock->get_propagation_arcs(), [&](const auto& arc) -> bool {
      return arc.kind == ClockPropagationKind::kClockGate && arc.inst != nullptr && !arc.inst->is_dont_touch() && !arc.inst->is_size_only()
             && !placement_locked(arc.inst);
    });
    const auto state = std::ranges::find_if(retained_states, [&](const auto& item) -> bool { return item.clock_name == clock->get_clock_name(); });
    const auto context = manager.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
    // The request is bound to the retained design after clock optimization.
    // Measure it in the retained proposal context first, then fall back to the
    // committed publication when a proposal context is unavailable.
    ScopedFastStaContext complete_context;
    auto measurement_context = context;
    if (context && has_mutable_clock_gate) {
      const auto pending = manager.getFastSTA().beginContextTransaction(*context);
      if (pending.ok() && pending.context_id) {
        ScopedFastStaContext transaction(&manager.getFastSTA(), *pending.context_id);
        const auto synchronized = manager.getFastSTA().synchronizeClockContext(*pending.context_id,
                                                                               {.clock = clock,
                                                                                .constraints = &manager.getTimingConstraints(),
                                                                                .require_power = false,
                                                                                .committed_design = retained_design.get(),
                                                                                .committed_layout = trial.layout,
                                                                                .propagate_all_clocks = true,
                                                                                .compact_trial_timing = true},
                                                                               retained_context.id());
        if (synchronized.ok()) {
          complete_context = std::move(transaction);
          trial.measurement_contexts.push_back(std::move(complete_context));
          measurement_context = trial.measurement_contexts.back().id();
        }
      }
    }
    const auto context_id = measurement_context.value_or(retained_context.id().value_or(FastStaContextId{}));
    if (state == retained_states.end() || (!context.has_value() && !retained_context.id().has_value())) {
      continue;
    }
    const auto graph = manager.getFastSTA().collectClockGraph(context_id);
    const auto timing_graph = graph ? std::make_shared<const FastStaClockGraph>(std::move(*graph)) : nullptr;
    const double clock_latest_before = state->endpoints.latest();
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.kind != ClockPropagationKind::kClockGate || arc.inst == nullptr || !seen.insert(arc.inst->get_name()).second) {
        continue;
      }
      const auto* current = find_current(arc.inst->get_cell_master());
      ClockCellCandidate current_value;
      std::vector<ClockCellCandidate> candidates;
      if (current == nullptr) {
        current_value = {.name = arc.inst->get_cell_master(), .role = ClockCellRole::kClockGate};
      } else {
        current_value = *current;
        candidates = ClockCellPolicy::lowerLeakageCandidates(current_value, policy);
      }
      const auto [local_margins, candidate_filter]
          = recoveryFilter(manager, trial, arc, current_value, {clock, context_id, context, timing_graph, clock_latest_before});
      requests.push_back({.instance_name = arc.inst->get_name(),
                          .clock_index = clock_index,
                          .dont_touch = arc.inst->is_dont_touch(),
                          .size_only = arc.inst->is_size_only(),
                          .placement_locked = placement_locked(arc.inst),
                          .current = std::move(current_value),
                          .candidates = std::move(candidates),
                          .margins = local_margins,
                          .certify = {}});
      auto& request = requests.back();
      request.certify = makeRecoveryCertifier(trial, clock_index, request.instance_name);
      request.candidate_filter = candidate_filter;
    }
  }
  return requests;
}

}  // namespace

auto RunClockGateLeakageRecoveryProduction(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout,
                                           std::optional<std::vector<ClockEvalState>>& retained, std::optional<ClockOptContext>& facts,
                                           ScopedFastStaContext& retained_context, bool* modified) -> bool
{
  if (modified != nullptr) {
    *modified = false;
  }
  if (!manager.getConfig().get_enable_clock_gate_resize()) {
    EmitLogTable(Loc::current(), "CTS Clock Leakage Recovery", {"Property", "Value"},
                 {{"total_gates", "0"},
                  {"skipped_dont_touch", "0"},
                  {"attempted", "0"},
                  {"accepted", "0"},
                  {"rejected_by_reason", "disabled_by_config"},
                  {"leakage_before", "0"},
                  {"leakage_after", "0"}});
    return true;
  }
  if (!retained.has_value() || !facts.has_value() || retained_design == nullptr) {
    return true;
  }
  RecoveryTrialContext trial{&manager, &retained_design, &layout, &retained, &facts, &retained_context, {}};
  auto requests = collectRecoveryRequests(manager, retained_design, retained, facts, retained_context, trial);
  std::size_t setup_available = 0U;
  std::size_t hold_available = 0U;
  std::size_t pulse_available = 0U;
  std::size_t slew_available = 0U;
  std::size_t cap_available = 0U;
  for (const auto& request : requests) {
    setup_available += static_cast<std::size_t>(request.margins.setup_available);
    hold_available += static_cast<std::size_t>(request.margins.hold_available);
    pulse_available += static_cast<std::size_t>(request.margins.pulse_available);
    slew_available += static_cast<std::size_t>(request.margins.slew_available);
    cap_available += static_cast<std::size_t>(request.margins.cap_available);
  }
  CTSLOG.info(Loc::current(), "Clock gate local margin coverage: requests=", requests.size(), ", setup=", setup_available, ", hold=", hold_available,
              ", pulse=", pulse_available, ", slew=", slew_available, ", cap=", cap_available);
  const auto stats = RunClockGateLeakageRecoveryBatch(requests, [&](std::span<const LeakageSwapProposal> proposals) -> LeakageBatchCertification {
    const auto result = certifyRecoveryBatch(trial, proposals);
    CTSLOG.info(Loc::current(), "Clock gate leakage recovery certification: proposals=", proposals.size(), ", accepted=", result.accepted ? "true" : "false",
                ", reason=", result.reason.empty() ? "accepted" : result.reason);
    return result;
  });
  if (modified != nullptr) {
    *modified = stats.accepted > 0U;
  }
  std::ostringstream filter_summary;
  for (const auto& [reason, count] : trial.candidate_filter_rejections) {
    if (!filter_summary.str().empty()) {
      filter_summary << ',';
    }
    filter_summary << reason << '=' << count;
  }
  CTSLOG.info(Loc::current(), "Clock gate leakage recovery candidate filter: ", filter_summary.str().empty() ? "none" : filter_summary.str());
  std::ostringstream rejection_summary;
  for (const auto& [reason, count] : stats.rejected_by_reason) {
    if (!rejection_summary.str().empty()) {
      rejection_summary << ',';
    }
    rejection_summary << reason << '=' << count;
  }
  EmitLogTable(Loc::current(), "CTS Clock Leakage Recovery", {"Property", "Value"},
               {{"total_gates", ToLogTableCell(stats.total_gates)},
                {"skipped_dont_touch", ToLogTableCell(stats.skipped_dont_touch)},
                {"attempted", ToLogTableCell(stats.attempted)},
                {"accepted", ToLogTableCell(stats.accepted)},
                {"rejected_by_reason", rejection_summary.str()},
                {"leakage_before", ToLogTableCell(stats.leakage_before)},
                {"leakage_after", ToLogTableCell(stats.leakage_after)}});
  return true;
}

auto makeClockGateLeakageRecoveryTestRequests() -> std::vector<ClockGateLeakageRecoveryRequest>
{
  const auto margins = LeakageRecoveryMargins{.setup_slack_ns = 1.0, .hold_slack_ns = 1.0, .pulse_margin_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  const auto current = ClockCellCandidate{.name = "test_gate_high_leakage",
                                          .family_key = "gate_family",
                                          .role = ClockCellRole::kClockGate,
                                          .metrics = {.area_um2 = 2.0, .leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "test_gate_low_leakage";
  lower.metrics.leakage = 1.0;
  RecoveryTrialContext trial{};
  trial.certify_override = [](std::size_t, std::string_view, const std::string& master) -> bool { return master == "test_gate_low_leakage"; };
  std::vector<ClockGateLeakageRecoveryRequest> requests;
  const auto add_request = [&](std::string name, bool dont_touch, bool size_only, bool placement_locked) -> void {
    requests.push_back({.instance_name = std::move(name),
                        .dont_touch = dont_touch,
                        .size_only = size_only,
                        .placement_locked = placement_locked,
                        .current = current,
                        .candidates = {lower},
                        .margins = margins,
                        .certify = {}});
    requests.back().certify = makeRecoveryCertifier(trial, requests.size() - 1U, requests.back().instance_name);
  };
  add_request("mutable", false, false, false);
  add_request("size_only", false, true, false);
  add_request("dont_touch", true, false, false);
  add_request("fixed", false, false, true);
  add_request("cover", false, false, true);
  add_request("unknown", false, false, true);
  return requests;
}

}  // namespace icts::optimization
