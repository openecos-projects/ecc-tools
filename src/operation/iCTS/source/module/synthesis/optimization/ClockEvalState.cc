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
/** @file ClockEvalState.cc @brief Read materialized electrical facts and checkpoint pin waveforms. */
#include "ClockEvalState.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <ranges>
#include <utility>
#include <vector>

#include "FastSTALiberty.hh"
#include "Logger.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "synthesis/model/ClockLoad.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::optimization {

namespace {

auto logDelayRejection(const ClockEvalState& before, const ClockEvalState& after, double area_ceiling, std::string_view reason,
                       std::optional<std::size_t> failed_edge = std::nullopt) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  std::string_view failed_edge_name = "n/a";
  if (failed_edge) {
    failed_edge_name = *failed_edge == 2U ? "late_rise" : "late_fall";
  }
  CTSLOG.info(Loc::current(), "CP5 materialized batch rejected: clock=", before.clock_name, ", predicate=", reason, ", failed_edge=", failed_edge_name,
              ", valid_before=", from.valid, ", valid_after=", to.valid, ", endpoints_before=", from.endpoints, ", endpoints_after=", to.endpoints,
              ", cap_violations=", after.violations.cap, ", slew_violations=", after.violations.slew, ", fanout_violations=", after.violations.fanout,
              ", area_before_um2=", before.area_um2, ", area_after_um2=", after.area_um2, ", area_budget_um2=", area_ceiling);
  for (const auto state : {2U, 3U}) {
    if ((from.valid & to.valid & (1U << state)) == 0U) {
      continue;
    }
    const double skew_before = from.max[state] - from.min[state];
    CTSLOG.info(Loc::current(), "CP5 materialized timing: clock=", before.clock_name, ", edge=", state == 2U ? "late_rise" : "late_fall",
                ", min_before_ns=", from.min[state], ", min_after_ns=", to.min[state], ", max_before_ns=", from.max[state], ", max_after_ns=", to.max[state],
                ", max_budget_ns=", from.max[state] + kTimingEpsilonNs, ", skew_before_ns=", skew_before, ", skew_after_ns=", to.max[state] - to.min[state],
                ", skew_budget_ns=", skew_before + std::max(0.0, from.max[state] - to.max[state]) + kTimingEpsilonNs);
  }
  return false;
}

}  // namespace

auto AcceptAreaBudgetedDelayReduction(const ClockEvalState& before, const ClockEvalState& after, double area_ceiling) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  if (after.violations.total() != 0U) {
    return logDelayRejection(before, after, area_ceiling, "electrical_limits");
  }
  if (from.valid != to.valid) {
    return logDelayRejection(before, after, area_ceiling, "timing_states");
  }
  if (from.endpoints != to.endpoints) {
    return logDelayRejection(before, after, area_ceiling, "endpoint_count");
  }
  if (const auto edge = from.firstDelaySkewBudgetViolation(to)) {
    return logDelayRejection(before, after, area_ceiling, "delay_skew_budget", edge);
  }
  for (const auto state : {2U, 3U}) {
    if ((from.valid & (1U << state)) != 0U && to.max[state] > from.max[state] + kTimingEpsilonNs) {
      return logDelayRejection(before, after, area_ceiling, "late_arrival_budget", state);
    }
  }
  if (after.area_um2 <= area_ceiling + 1e-9) {
    return true;
  }
  return logDelayRejection(before, after, area_ceiling, "area_budget");
}

auto AcceptSkewBalance(const ClockEvalState& before, const ClockEvalState& after) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  const bool improves_skew = to.skew() < from.skew() - kTimingEpsilonNs;
  const bool recovers_area = to.skew() <= from.skew() + kTimingEpsilonNs && after.area_um2 < before.area_um2;
  return after.violations.total() == 0U && from.valid == to.valid && from.endpoints == to.endpoints && (improves_skew || recovers_area)
         && to.latest() <= from.latest() + kTimingEpsilonNs;
}

auto AcceptAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double delay_baseline_ns) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  return after.violations.total() == 0U && from.valid == to.valid && from.endpoints == to.endpoints && after.area_um2 < before.area_um2 - 1e-6
         && to.skew() <= from.skew() + kTimingEpsilonNs && to.latest() + to.skew() <= from.latest() + from.skew() + kTimingEpsilonNs
         && to.latest() <= delay_baseline_ns + std::max(0.0, from.skew() - to.skew()) + kTimingEpsilonNs;
}

auto AcceptFinalAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  return after.violations.total() == 0U && from.valid == to.valid && from.endpoints == to.endpoints && after.area_um2 < before.area_um2 - 1e-6
         && from.acceptsFinalAreaRecovery(to, target_ns);
}

auto ExcludeRefinementCulprits(std::vector<ClockTreeEdit>& edits, const ClockEvalState& before, const ClockEvalState& after, double allowed_latest_ns,
                               double allowed_skew_ns) -> void
{
  const auto& nodes = after.branches;
  std::vector<bool> timing_path(nodes.size(), false);
  const auto& timing = after.endpoints;
  if (timing.latest() > allowed_latest_ns || timing.skew() > allowed_skew_ns) {
    struct Arrival
    {
      NodeId id;
      TimingValues times;
      unsigned valid;
    };
    std::vector<Arrival> pending;
    for (NodeId id = 0; id < nodes.size(); ++id) {
      if (nodes[id].parent == kNoNode) {
        pending.push_back({id, nodes[id].signal.arrival, nodes[id].signal.valid});
      }
    }
    while (!pending.empty()) {
      const auto arrival = pending.back();
      pending.pop_back();
      const auto& node = nodes[arrival.id];
      if (node.endpoint) {
        for (std::size_t state = 2U; state < arrival.times.size(); ++state) {
          if ((timing.valid & arrival.valid & (1U << state)) != 0U
              && (arrival.times[state] > allowed_latest_ns || arrival.times[state] < timing.max[state] - allowed_skew_ns)) {
            for (auto id = arrival.id; id != kNoNode && !timing_path[id]; id = nodes[id].parent) {
              timing_path[id] = true;
            }
            break;
          }
        }
      }
      for (const auto child : node.children) {
        auto times = arrival.times;
        for (std::size_t state = 2U; state < times.size(); ++state) {
          times[state] += nodes[child].signal.arrival[state];
        }
        pending.push_back({child, times, arrival.valid & nodes[child].signal.valid});
      }
    }
  }
  std::unordered_set<std::string_view> violating_names;
  const auto mark = [&](NodeId id) -> void {
    const auto& branch = nodes[id];
    for (const auto* name : {&branch.net, &branch.instance, &branch.input_pin}) {
      if (!name->empty()) {
        violating_names.insert(*name);
      }
    }
  };
  for (const auto id : after.violations.violating_nodes) {
    mark(id);
  }
  for (NodeId id = 0; id < timing_path.size(); ++id) {
    if (timing_path[id]) {
      mark(id);
    }
  }
  const auto matches = [&](NodeId id) -> bool {
    if (id == kNoNode) {
      return false;
    }
    const auto& branch = before.branches[id];
    return violating_names.contains(branch.net) || violating_names.contains(branch.instance) || violating_names.contains(branch.input_pin);
  };
  if (std::erase_if(edits, [&](const auto& edit) -> bool { return std::ranges::any_of(edit.direct_nodes, matches); }) > 0U) {
    return;
  }
  const auto upstream = [&](const ClockTreeEdit& edit) -> bool { return matches(edit.upstream_parent); };
  const auto count = std::ranges::count_if(edits, upstream);
  if (count != 0 && (edits.size() == 1U || static_cast<std::size_t>(count) < edits.size())) {
    std::erase_if(edits, upstream);
  } else {
    // Polish records the area-reducing merges before geometry moves.
    edits.erase(edits.begin() + static_cast<std::ptrdiff_t>(edits.size() / 2U), edits.end());
  }
}

namespace {

struct Limits
{
  std::unordered_map<std::string, FastStaCapStatus> caps;
  std::unordered_map<std::string, FastStaFanoutStatus> fanouts;
  std::unordered_map<std::string, FastStaSlewStatus> slews;
  Electrical violations;
  std::optional<std::vector<std::string>> external_pad_cap_violations;
};

auto readLimits(const FastSTA& sta, FastStaContextId timing) -> std::optional<Limits>
{
  const auto scope = sta.queryClockElectricalScope(timing);
  if (!scope) {
    return std::nullopt;
  }
  Limits result;
  result.external_pad_cap_violations.emplace();
  for (const auto id : scope->external_pad_boundary_net_ids) {
    const auto cap = sta.queryCapStatus(timing, id);
    if (!cap || !std::isfinite(cap->load_cap_pf) || cap->load_cap_pf < 0.0 || !std::isfinite(cap->max_cap_pf) || cap->max_cap_pf < 0.0) {
      result.external_pad_cap_violations.reset();
      break;
    }
    if (cap->violated) {
      result.external_pad_cap_violations->push_back(cap->net_name);
    }
  }
  for (const auto id : scope->net_ids) {
    const auto cap = sta.queryCapStatus(timing, id);
    const auto fanout = sta.queryFanoutStatus(timing, id);
    if (!cap || !fanout) {
      return std::nullopt;
    }
    result.caps.emplace(cap->net_name, *cap);
    result.fanouts.emplace(fanout->net_name, *fanout);
    result.violations.cap += static_cast<std::size_t>(cap->violated);
    result.violations.fanout += static_cast<std::size_t>(fanout->violated);
  }
  for (const auto id : scope->node_ids) {
    const auto slew = sta.querySlewStatus(timing, id);
    if (!slew) {
      return std::nullopt;
    }
    result.slews.emplace(slew->node_name, *slew);
    result.violations.slew += static_cast<std::size_t>(slew->violated);
  }
  return result;
}

auto sourceStateIndex(const FastStaClockGraphTimingState& state) -> std::size_t
{
  return (state.analysis == FastStaClockGraphAnalysis::kLate ? 2U : 0U) + (state.source_transition == FastStaClockGraphTransition::kFall ? 1U : 0U);
}

auto signal(const FastStaClockGraphNode* pin) -> Signal
{
  Signal result;
  if (pin == nullptr || pin->inactive) {
    return result;
  }
  for (const auto& state : pin->timing_states) {
    const bool late = state.analysis == FastStaClockGraphAnalysis::kLate;
    const bool falling = state.local_transition == FastStaClockGraphTransition::kFall;
    const auto electrical_edge = (late ? 2U : 0U) + static_cast<unsigned>(falling);
    const auto index = sourceStateIndex(state);
    if (std::isfinite(state.slew_ns)) {
      result.worst_slew.include(electrical_edge, state.slew_ns);
    }
    if (state.worst_slew_ns && std::isfinite(*state.worst_slew_ns)) {
      result.worst_slew.include(electrical_edge, *state.worst_slew_ns);
    }
    if (!std::isfinite(state.arrival_ns) || !std::isfinite(state.slew_ns)) {
      continue;
    }
    const bool occupied = (result.valid & (1U << index)) != 0U;
    if (!occupied || (late ? state.arrival_ns > result.arrival[index] : state.arrival_ns < result.arrival[index])) {
      result.arrival[index] = state.arrival_ns;
      result.slew[index] = state.slew_ns;
      result.falling[index] = falling;
      result.valid |= 1U << index;
    }
  }
  return result;
}

auto findMaster(const ClockPropagationArc* arc, Wrapper& wrapper, ClockOptContext& facts, const FastSTA& sta, FastStaContextId timing)
    -> const FastStaLibertyCell*
{
  if (arc == nullptr) {
    return nullptr;
  }
  const auto& name = arc->inst->get_cell_master();
  const auto known = std::ranges::find(facts.masters, name, [](const auto& item) -> const std::string& { return item.liberty.cell_master; });
  if (known != facts.masters.end()) {
    return &known->liberty;
  }
  const auto& input = arc->input_pin->get_name();
  const auto& output = arc->output_pin->get_name();
  auto key = name + "/" + input + "/" + output;
  const auto found = facts.fixed_cells.find(key);
  if (found != facts.fixed_cells.end()) {
    return &found->second;
  }
  auto liberty = FastStaLiberty::extractCellArc(wrapper, name, input, output);
  if (!liberty) {
    return nullptr;
  }
  if (liberty->clock_gate || liberty->timing_arc.conditional || std::ranges::any_of(liberty->timing_arcs, &FastStaLibertyArc::conditional)) {
    // Preserve the active Liberty variants of this instance at the measured checkpoint.
    if (!sta.resolveClockArcCell(timing, arc->inst->get_name(), name, input, output, *liberty)) {
      return nullptr;
    }
    for (const auto& variant : liberty->timing_arcs) {
      key += "/" + std::to_string(variant.variant_index);
    }
  } else if (liberty->timing_arc.positive_unate == liberty->timing_arc.negative_unate) {
    return nullptr;
  }
  return &facts.fixed_cells.try_emplace(std::move(key), std::move(*liberty)).first->second;
}

auto pointLimits(const Limits& limits, const std::string& pin, const std::array<double, 2>& fallback) -> std::array<double, 2>
{
  const auto found = limits.slews.find(pin);
  if (found == limits.slews.end()) {
    return fallback;
  }
  if (!found->second.constraint_available) {
    const double inf = std::numeric_limits<double>::infinity();
    return {inf, inf};
  }
  return {
      found->second.limit_available_by_edge[0] ? found->second.max_slew_by_edge_ns[0] : std::numeric_limits<double>::infinity(),
      found->second.limit_available_by_edge[1] ? found->second.max_slew_by_edge_ns[1] : std::numeric_limits<double>::infinity(),
  };
}

auto minEdgeLimit(const std::array<double, 2>& edge_limits) -> double
{
  return std::min(edge_limits[0], edge_limits[1]);
}

struct Bindings
{
  const FastSTA* sta;
  FastStaContextId timing;
  std::unordered_map<std::string, const FastStaClockGraphNode*> pins;
  std::unordered_map<const Pin*, const ClockPropagationArc*> arcs;
  const DesignNetOwnership* ownership = nullptr;
  const std::set<std::string>* dont_touch_nets = nullptr;
};

auto bind(const Design& design, const Clock& clock, const FastStaClockGraph& graph, const DesignNetOwnership& ownership, const FastSTA& sta,
          FastStaContextId timing) -> Bindings
{
  Bindings result{.sta = &sta, .timing = timing, .pins = {}, .arcs = {}};
  for (const auto& pin : graph.nodes) {
    result.pins.emplace(pin.name, &pin);
  }
  for (const auto& arc : clock.get_propagation_arcs()) {
    result.arcs.emplace(arc.output_pin, &arc);
  }
  result.ownership = &ownership;
  result.dont_touch_nets = &design.dont_touch_nets();
  return result;
}

auto hasOtherActiveMuxInput(const ClockPropagationArc& arc, const Bindings& binding) -> bool
{
  for (const auto* input : arc.inst->get_pins()) {
    if (input == arc.input_pin || input == arc.output_pin) {
      continue;
    }
    const auto point = binding.pins.find(Design::getPinFullName(input));
    if (point != binding.pins.end() && !point->second->inactive && !point->second->timing_states.empty()) {
      FastStaLibertyCell model;
      if (binding.sta->resolveClockArcCell(binding.timing, arc.inst->get_name(), arc.inst->get_cell_master(), input->get_name(), arc.output_pin->get_name(),
                                           model)) {
        return true;
      }
    }
  }
  return false;
}

auto violated(const auto& statuses, const std::string& name) -> bool
{
  const auto status = statuses.find(name);
  return status != statuses.end() && status->second.violated;
}

auto needsOutputRepair(const Net& net, const Limits& limits, const std::string& driver) -> bool
{
  return violated(limits.caps, net.get_name()) || violated(limits.fanouts, net.get_name()) || violated(limits.slews, driver)
         || std::ranges::any_of(net.get_loads(), [&](const Pin* load) -> bool { return violated(limits.slews, Design::getPinFullName(load)); });
}

auto configureDriver(const Net& net, const Clock& clock, const Bindings& binding, const Limits& limits, Wrapper& wrapper, ClockOptContext& facts,
                     const std::array<double, 2>& clock_slew_limit_by_edge_ns) -> Branch
{
  const auto* pin = net.get_driver();
  const auto output_name = Design::getPinFullName(pin);
  const auto output = binding.pins.find(output_name);
  const auto drive = binding.arcs.find(pin);
  const auto* arc = drive == binding.arcs.end() ? nullptr : drive->second;
  const auto* input = arc == nullptr ? pin : arc->input_pin;
  Branch branch;
  branch.net = net.get_name();
  branch.output = pin->get_location();
  branch.input_pin = Design::getPinFullName(input);
  branch.input = input->get_location();
  branch.input_layers = wrapper.queryClockPinLayers(*input);
  branch.output_layers = wrapper.queryClockPinLayers(*pin);
  branch.mux_output = arc != nullptr && arc->kind == ClockPropagationKind::kClockMux;
  branch.clock_gate = arc != nullptr && arc->kind == ClockPropagationKind::kClockGate;
  const auto* output_pin = output == binding.pins.end() ? nullptr : output->second;
  const auto output_signal = signal(output_pin);
  // A single input arc cannot reprice the reconvergent MUX's two waveforms per source edge.
  const bool mixed_mux
      = branch.mux_output && output_pin != nullptr && std::ranges::any_of(output_pin->timing_states, [&](const auto& state) -> bool {
          const auto index = sourceStateIndex(state);
          return (output_signal.valid & (1U << index)) != 0U && output_signal.falling[index] != (state.local_transition == FastStaClockGraphTransition::kFall);
        });
  if (!mixed_mux && (!branch.mux_output || !hasOtherActiveMuxInput(*arc, binding))) {
    branch.cell = findMaster(arc, wrapper, facts, *binding.sta, binding.timing);
  }
  if (const auto* inst = input->get_inst(); inst != nullptr) {
    branch.receiver_cell = facts.receiver_cells.get(wrapper, inst->get_cell_master());
  }
  branch.output_slew = output_signal.worst_slew;
  branch.input_limit_by_edge_ns = pointLimits(limits, branch.input_pin, clock_slew_limit_by_edge_ns);
  branch.output_limit_by_edge_ns = pointLimits(limits, output_name, clock_slew_limit_by_edge_ns);
  branch.input_edge_limits_resolved = limits.slews.contains(branch.input_pin);
  branch.output_edge_limits_resolved = limits.slews.contains(output_name);
  branch.input_limit_ns = minEdgeLimit(branch.input_limit_by_edge_ns);
  branch.output_limit_ns = minEdgeLimit(branch.output_limit_by_edge_ns);
  branch.fanout_limit = facts.environment.fanout_limit;
  if (const auto fanout = limits.fanouts.find(branch.net); fanout != limits.fanouts.end() && fanout->second.constraint_available) {
    branch.fanout_limit = static_cast<std::size_t>(fanout->second.max_fanout);
  }
  const auto cap = limits.caps.find(branch.net);
  if (cap != limits.caps.end()) {
    branch.cap_pf = cap->second.load_cap_pf - cap->second.coplanar_miller_cap_pf.value_or(0.0);
    branch.cap_limit_pf = cap->second.max_cap_pf;
    branch.driver_cap_limit_pf = cap->second.driver_max_cap_pf.value_or(std::numeric_limits<double>::infinity());
    branch.driver_cap_forced = cap->second.driver_limit_forced;
    if (cap->second.coplanar_miller_cap_pf) {
      branch.timing_cap_pf = cap->second.load_cap_pf;
    }
  }
  const auto net_owners = binding.ownership->net_owners.find(&net);
  const bool unique = net_owners == binding.ownership->net_owners.end() || net_owners->second == 1U;
  const bool net_protected = binding.dont_touch_nets != nullptr && binding.dont_touch_nets->contains(net.get_name());
  const bool net_routed = wrapper.isPreexistingRoutedNet(net.get_name());
  branch.edit_net = unique && !net_protected && !net_routed && cap != limits.caps.end() && cap->second.constraint_available && net.get_ignore_loads().empty()
                    && !clock.isExternalPadBoundaryNet(net);
  branch.generated = arc != nullptr && arc->origin == ClockPropagationOrigin::kSynthesized;
  if (!branch.generated) {
    // An unresolved preserved arc can still carry fixed checkpoint timing. Its
    // output waveform is unsuitable for predicting a changed load.
    branch.edit_net = branch.edit_net && (arc == nullptr || branch.cell != nullptr);
    if (branch.edit_net && branch.cell != nullptr
        && std::ranges::any_of(branch.cell->timing_arcs, [](const auto& variant) -> bool { return !variant.when.empty(); })) {
      // Reprice a preserved conditional cell when its input waveform changes.
      // Rebuild its output wiring only to repair an observed electrical violation.
      branch.edit_net = needsOutputRepair(net, limits, output_name);
    }
    return branch;
  }
  const auto& instance = *arc->inst;
  branch.instance = instance.get_name();
  branch.balancing = facts.balancing_cells.contains(branch.instance);
  const InstEditContext policy{
      .input_driver_count = input->get_net() != nullptr && input->get_net()->get_driver() != nullptr ? 1U : 0U,
      .output_net_is_constrained = binding.ownership->source_nets.contains(&net),
      .polarity_flip = arc->kind != ClockPropagationKind::kBuffer,
  };
  if (const auto orientation = instance.get_orientation(); branch.cell != nullptr && orientation.has_value()) {
    const auto master = std::ranges::find_if(facts.masters, [&](const auto& item) -> bool { return &item.liberty == branch.cell; });
    if (master != facts.masters.end()) {
      if (const auto geometry = OrientClockCellGeometry(master->geometry, *orientation)) {
        branch.placement = LocalLegalization::CellPlacement{.origin = instance.get_location(), .orientation = *orientation, .geometry = *geometry};
      }
    }
  }
  const auto* input_net = input->get_net();
  const bool routed_connection = net_routed || (input_net != nullptr && wrapper.isPreexistingRoutedNet(input_net->get_name()))
                                 || wrapper.hasPreexistingRoutedInstConnection(branch.instance);
  branch.resize = !routed_connection && branch.placement && JudgeInstEdit(instance, InstEditAction::kResize, policy).allowed;
  branch.move = !routed_connection && branch.placement && JudgeInstEdit(instance, InstEditAction::kMove, policy).allowed;
  branch.remove = !routed_connection && branch.edit_net && JudgeInstEdit(instance, InstEditAction::kRemove, policy).allowed;
  // The generated propagation record and the policy above already establish
  // clock-input ownership. Reconnection also consumes move/remove authority.
  branch.reconnect = branch.remove;
  return branch;
}

auto readBranches(const Clock& clock, Wrapper& wrapper, ClockOptContext& facts, const Bindings& binding, const Limits& limits, ClockEvalState& eval_state)
    -> bool
{
  auto& nodes = eval_state.branches;
  std::unordered_map<const Pin*, NodeId> drivers;
  std::unordered_set<const Pin*> terminals(clock.get_loads().begin(), clock.get_loads().end());
  std::vector<const Net*> nets;
  for (const auto* net : clock.get_nets()) {
    if (net != nullptr && net->get_driver() != nullptr) {
      nets.push_back(net);
    }
  }
  const auto* source = clock.get_clock_source_net();
  if (source != nullptr && source->get_driver() != nullptr && std::ranges::find(nets, source) == nets.end()) {
    nets.push_back(source);
  }
  std::vector<NodeId> unbuffered_primary_ports;
  for (const auto* net : nets) {
    auto branch = configureDriver(*net, clock, binding, limits, wrapper, facts, eval_state.slew_limit_by_edge_ns);
    const auto arc = binding.arcs.find(net->get_driver());
    const auto* input = arc == binding.arcs.end() ? net->get_driver() : arc->second->input_pin;
    const auto point = binding.pins.find(branch.input_pin);
    branch.signal = signal(point == binding.pins.end() ? nullptr : point->second);
    if (eval_state.violations.total() != 0U
        && (violated(limits.caps, branch.net) || violated(limits.fanouts, branch.net) || violated(limits.slews, branch.input_pin)
            || violated(limits.slews, Design::getPinFullName(net->get_driver())))) {
      eval_state.violations.violating_nodes.push_back(nodes.size());
    }
    if (branch.generated) {
      if (branch.cell == nullptr) {
        return false;
      }
      ++eval_state.buffers;
      eval_state.area_um2 += branch.cell->area_um2;
    }
    if (arc != binding.arcs.end() && !drivers.emplace(input, nodes.size()).second) {
      return false;
    }
    const auto* driver_pin = net->get_driver();
    const bool explicit_port_cap
        = driver_pin != nullptr
          && (branch.driver_cap_forced || facts.electrical_limits.hasExplicitPortLimit(SdcElectricalRule::kCapacitance, Design::getPinFullName(driver_pin)));
    const bool unbuffered_synthesized_primary_port
        = driver_pin != nullptr && driver_pin->is_io() && driver_pin->get_inst() == nullptr && arc == binding.arcs.end() && !explicit_port_cap
          && !net->get_loads().empty() && std::ranges::all_of(net->get_loads(), [&](const Pin* load) -> bool {
               const auto* load_arc = clock.findPropagationArc(load);
               return load_arc != nullptr && load_arc->input_pin == load && load_arc->origin == ClockPropagationOrigin::kSynthesized;
             });
    if (unbuffered_synthesized_primary_port) {
      unbuffered_primary_ports.push_back(nodes.size());
    }
    nodes.push_back(std::move(branch));
  }
  for (NodeId id = 0; id < nets.size(); ++id) {
    for (const auto* pin : nets[id]->get_loads()) {
      const auto name = Design::getPinFullName(pin);
      const auto point = binding.pins.find(name);
      const auto* graph_pin = point == binding.pins.end() ? nullptr : point->second;
      const auto known = drivers.find(pin);
      const auto child = known == drivers.end() ? nodes.size() : known->second;
      if (known == drivers.end()) {
        const bool is_terminal = graph_pin != nullptr && graph_pin->sink && !graph_pin->inactive;
        const auto* inst = pin->get_inst();
        const bool can_reconnect = terminals.contains(pin) && inst != nullptr && !pin->is_io() && !inst->is_dont_touch() && !inst->is_size_only();
        Branch endpoint;
        endpoint.input_pin = name;
        endpoint.signal = signal(graph_pin);
        endpoint.input = pin->get_location();
        endpoint.input_layers = wrapper.queryClockPinLayers(*pin);
        if (inst != nullptr) {
          endpoint.receiver_cell = facts.receiver_cells.get(wrapper, inst->get_cell_master());
        }
        endpoint.input_limit_by_edge_ns = pointLimits(limits, name, eval_state.slew_limit_by_edge_ns);
        endpoint.input_edge_limits_resolved = limits.slews.contains(name);
        endpoint.input_limit_ns = minEdgeLimit(endpoint.input_limit_by_edge_ns);
        endpoint.endpoint = is_terminal;
        endpoint.macro = inst != nullptr && inst->is_macro_block();
        endpoint.reconnect = can_reconnect;
        if (eval_state.violations.slew != 0U && violated(limits.slews, name)) {
          eval_state.violations.violating_nodes.push_back(child);
        }
        nodes.push_back(std::move(endpoint));
      }
      if (nodes[child].parent != kNoNode || child == id) {
        return false;
      }
      auto& branch = nodes[child];
      const auto* inst = pin->get_inst();
      const auto master = inst == nullptr ? std::string{} : inst->get_cell_master();
      branch.receiver_cap_limit_pf = facts.electrical_limits
                                         .clockPin({name, master, pin->get_name(), pin->is_io()}, wrapper.queryLibertyElectricalPin(master, pin->get_name()),
                                                   clock.get_clock_name(), std::nullopt, std::nullopt, std::nullopt, facts.environment.design_cap_limit_pf)
                                         .cap_pf;
      const auto cap = branch.cell == nullptr ? wrapper.queryPinCapacitance(pin) : std::optional{branch.cell->input_cap_pf};
      if (!cap) {
        nodes[id].edit_net = false;
      }
      branch.pin_cap_pf = cap.value_or(0.0);
      branch.parent = id;
      nodes[id].children.push_back(child);
    }
  }
  for (const auto id : unbuffered_primary_ports) {
    if (!facts.timing.has_value() || nodes[id].cap_limit_pf <= 0.0) {
      continue;
    }
    const double port_budget = facts.timing->unbufferedPortCapLimit(nodes[id].cap_limit_pf);
    double modeled_cap = 0.0;
    if (facts.routing != nullptr) {
      std::vector<icts::ClockLoad> loads;
      loads.reserve(nodes[id].children.size());
      for (const auto child : nodes[id].children) {
        const auto& load = nodes[child];
        auto kind = load.endpoint && !load.driver() ? icts::LoadKind::kSinkFF : icts::LoadKind::kBuiltBuffer;
        if (load.macro) {
          kind = icts::LoadKind::kSinkMacro;
        }
        loads.push_back({.kind = kind, .access_geom = {.point = load.input, .pin_layers = load.input_layers}, .pin_cap_pf = load.pin_cap_pf});
      }
      if (const auto route = facts.routing->measure(nodes[id].output, loads, nodes[id].output_layers)) {
        const double coupled_delta = std::max(0.0, route->timing_load_pf - route->physical_load_pf);
        modeled_cap = std::max({route->physical_load_pf, route->timing_load_pf, nodes[id].cap_pf + coupled_delta});
      }
    }
    const double current_cap = std::max({nodes[id].cap_pf, nodes[id].timing_cap_pf, modeled_cap});
    const std::string key = clock.get_clock_name() + '\n' + nodes[id].net;
    const auto [it, inserted]
        = facts.unbuffered_port_cap_ceilings.try_emplace(key, current_cap > port_budget ? current_cap + kFigureOfMeritTolerance : port_budget);
    const double effective_limit = std::min(nodes[id].cap_limit_pf, it->second);
    nodes[id].cap_limit_pf = effective_limit;
    nodes[id].driver_cap_limit_pf = std::min(nodes[id].driver_cap_limit_pf.value_or(effective_limit), effective_limit);
  }
  // The design DAG already validated acyclicity. Keep exact incoming timing
  // differences so untouched links retain their materialized Tier-2 arrivals.
  for (auto& branch : nodes) {
    if (branch.parent == kNoNode) {
      continue;
    }
    const auto& parent = nodes[branch.parent];
    const auto point = binding.pins.find(parent.input_pin);
    const auto upstream = signal(point == binding.pins.end() ? nullptr : point->second);
    branch.signal.valid &= upstream.valid;
    for (std::size_t state = 0; state < 4; ++state) {
      branch.signal.arrival[state] -= upstream.arrival[state];
    }
  }
  return true;
}

// Absolute endpoint windows let a directed fork bound cancel a shared
// clock prefix in the same analysis. Roots in separate trees have no prefix.
struct ClockForkWindows
{
  std::vector<std::size_t> levels;
  std::vector<TimingWindow> windows;

  ClockForkWindows(const std::vector<Branch>& branches, const Bindings& bindings) : levels(branches.size()), windows(branches.size())
  {
    std::vector<NodeId> order;
    for (NodeId id = 0; id < branches.size(); ++id) {
      const auto& branch = branches[id];
      if (branch.parent == kNoNode) {
        order.push_back(id);
      }
      if (branch.endpoint) {
        const auto pin = bindings.pins.find(branch.input_pin);
        const auto point = signal(pin == bindings.pins.end() ? nullptr : pin->second);
        windows[id] = {.min = point.arrival, .max = point.arrival, .valid = point.valid, .endpoints = 1U};
      }
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
      const auto id = order[i];
      for (const auto child : branches[id].children) {
        levels[child] = levels[id] + 1U;
        order.push_back(child);
      }
    }
    for (const auto id : order | std::views::reverse) {
      const auto parent = branches[id].parent;
      if (parent != kNoNode) {
        windows[parent].include(windows[id], {});
      }
    }
  }

  [[nodiscard]] auto bound(const ClockPathBudget& path, const std::vector<Branch>& branches, const TimingValues& high_pin, const TimingValues& low_pin) const
      -> double
  {
    auto high = path.late;
    auto low = path.early;
    NodeId high_leg = kNoNode;
    NodeId low_leg = kNoNode;
    while (high != low) {
      const bool up_high = levels[high] >= levels[low];
      const bool up_low = levels[low] >= levels[high];
      if (up_high) {
        high_leg = high;
        high = branches[high].parent;
      }
      if (up_low) {
        low_leg = low;
        low = branches[low].parent;
      }
    }
    const auto& latest = high_leg == kNoNode ? high_pin : windows[high_leg].max;
    const auto& earliest = low_leg == kNoNode ? low_pin : windows[low_leg].min;
    return std::max(latest[path.late_edge] - earliest[path.early_edge], latest[2U + path.late_edge] - earliest[2U + path.early_edge]);
  }
};

auto bindClockPaths(ClockEvalState& eval_state, const FastStaClockPathLimits& paths, const Bindings& bindings) -> void
{
  std::unordered_map<std::string_view, NodeId> endpoints;
  for (NodeId id = 0; id < eval_state.branches.size(); ++id) {
    const auto& branch = eval_state.branches[id];
    if (branch.endpoint) {
      endpoints.emplace(branch.input_pin, id);
    }
  }
  std::vector<std::pair<NodeId, Signal>> pins;
  pins.reserve(paths.pins.size());
  for (const auto& name : paths.pins) {
    const auto endpoint = endpoints.find(name);
    const auto measured = bindings.pins.find(name);
    pins.emplace_back(endpoint == endpoints.end() ? kNoNode : endpoint->second, signal(measured == bindings.pins.end() ? nullptr : measured->second));
  }
  const ClockForkWindows forks(eval_state.branches, bindings);
  eval_state.clock_paths.reserve(paths.checks.size());
  for (const auto& check : paths.checks) {
    const auto& [late, late_signal] = pins[check.late_pin];
    const auto& [early, early_signal] = pins[check.early_pin];
    const auto high = static_cast<std::size_t>(check.late_edge == FastStaTransition::kFall);
    const auto low = static_cast<std::size_t>(check.early_edge == FastStaTransition::kFall);
    const auto has_edge = [](const Signal& point, std::size_t edge) -> bool { return (point.valid & (5U << edge)) == (5U << edge); };
    auto& path = eval_state.clock_paths.emplace_back();
    if (late != kNoNode && early != kNoNode && has_edge(late_signal, high) && has_edge(early_signal, low)) {
      path = {.late = late, .early = early, .late_edge = high, .early_edge = low, .slack_at_zero_skew_ns = check.slack_at_zero_skew_ns, .timing = {}};
      path.timing = path.measure(late_signal.arrival, early_signal.arrival);
      path.fork_bound_ns = forks.bound(path, eval_state.branches, late_signal.arrival, early_signal.arrival);
    }
  }
}

}  // namespace

auto BuildDesignNetOwnership(const Design& design) -> DesignNetOwnership
{
  DesignNetOwnership ownership;
  for (const auto* owner : design.get_clocks()) {
    ownership.source_nets.insert(owner->get_clock_source_net());
    for (const auto* net : owner->get_nets()) {
      ++ownership.net_owners[net];
    }
  }
  return ownership;
}

auto EvaluateClockState(const Design& design, const Clock& clock, Wrapper& wrapper, ClockOptContext& facts, const FastSTA& sta, FastStaContextId timing,
                        double slew_target_ns, const std::array<double, 2>& hard_slew_limit_by_edge_ns, const DesignNetOwnership* ownership)
    -> std::optional<ClockEvalState>
{
  const auto graph = sta.collectClockGraph(timing);
  const auto limits = readLimits(sta, timing);
  if (!graph || !graph->timing_available || !limits) {
    return std::nullopt;
  }
  ClockEvalState eval_state;
  eval_state.clock_name = clock.get_clock_name();
  eval_state.violations = limits->violations;
  eval_state.slew_target_ns = slew_target_ns;
  eval_state.slew_limit_by_edge_ns = hard_slew_limit_by_edge_ns;
  eval_state.external_pad_cap_violations = limits->external_pad_cap_violations;
  for (const auto& point : graph->nodes) {
    if (point.sink && !point.inactive) {
      const auto state = signal(&point);
      eval_state.endpoints.include({.min = state.arrival, .max = state.arrival, .valid = state.valid, .endpoints = 1U}, {});
      if ((state.valid & (1U << 2U)) != 0U) {
        eval_state.late_rise_sum_ns += state.arrival[2];
        ++eval_state.late_rise_sinks;
      }
    }
  }
  std::optional<DesignNetOwnership> local_ownership;
  const DesignNetOwnership* resolved_ownership = ownership;
  if (resolved_ownership == nullptr) {
    local_ownership = BuildDesignNetOwnership(design);
    resolved_ownership = &*local_ownership;
  }
  const auto bindings = bind(design, clock, *graph, *resolved_ownership, sta, timing);
  if (!readBranches(clock, wrapper, facts, bindings, *limits, eval_state)) {
    return std::nullopt;
  }
  const auto constraints = facts.path_limits.find({clock.get_clock_name(), clock.get_clock_net_name()});
  if (constraints != facts.path_limits.end()) {
    bindClockPaths(eval_state, constraints->second, bindings);
  }
  return eval_state;
}

}  // namespace icts::optimization
