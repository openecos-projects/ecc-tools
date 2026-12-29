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

#include <omp.h>

#include <algorithm>
#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <ranges>
#include <utility>
#include <vector>

#include "FastSTALiberty.hh"
#include "Logger.hh"
#include "config/Config.hh"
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

constexpr unsigned kAllTimingStateBits = (1U << TimingValues{}.size()) - 1U;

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

static auto PreservesElectricalCounts(const ClockEvalState& before, const ClockEvalState& after) -> bool
{
  // the union must not hide a new failure in either measurement.
  for (std::size_t i = 0; i < before.native_violations.size(); ++i) {
    if (after.native_violations[i] > before.native_violations[i]) {
      return false;
    }
  }
  return after.violations.cap <= before.violations.cap && after.violations.slew <= before.violations.slew && after.violations.fanout <= before.violations.fanout
         && after.route_cap_violations <= before.route_cap_violations && after.projected_slew_violations <= before.projected_slew_violations;
}

auto PreservesMaterializedElectrical(const ClockEvalState& before, const ClockEvalState& after) -> bool
{
  if (!PreservesElectricalCounts(before, after)) {
    return false;
  }
  if (after.violations.diagnostics.empty()) {
    return true;
  }
  using ViolationKey = std::tuple<std::string_view, std::string_view, std::string_view>;
  std::map<ViolationKey, std::size_t> previous;
  for (const auto& violation : before.violations.diagnostics) {
    ++previous[{violation.kind, violation.net, violation.pin}];
  }
  for (const auto& violation : after.violations.diagnostics) {
    const auto found = previous.find({violation.kind, violation.net, violation.pin});
    if (found == previous.end() || found->second == 0U) {
      return false;
    }
    --found->second;
  }
  return true;
}

auto AcceptElectricalRepair(const ClockEvalState& before, const ClockEvalState& after) -> bool
{
  if (before.endpoints.valid != after.endpoints.valid || before.endpoints.endpoints != after.endpoints.endpoints
      || !PreservesMaterializedElectrical(before, after)) {
    return false;
  }
  if (after.violations.total() < before.violations.total()) {
    return true;
  }
  // At equal counts a missing observation is not a repair. Compare the
  // same multiset of keys, normalized by each actual electrical limit.
  if (before.violations.total() == 0U || after.violations.diagnostics.size() != before.violations.diagnostics.size()
      || before.violations.diagnostics.size() < before.violations.total()) {
    return false;
  }
  const auto excess = [](const Electrical& electrical) -> std::optional<long double> {
    std::vector<long double> terms;
    for (const auto& v : electrical.diagnostics) {
      if (v.kind == "fanout") {
        continue;
      }
      if (!(v.limit > 0.0) || !std::isfinite(v.limit) || !std::isfinite(v.measured) || v.measured < 0.0) {
        return std::nullopt;
      }
      terms.push_back(std::max(0.0L, (static_cast<long double>(v.measured) - v.limit) / v.limit));
    }
    // FastSTA may enumerate the same pins in a different order.
    std::ranges::sort(terms);
    return std::accumulate(terms.begin(), terms.end(), 0.0L);
  };
  const auto prior = excess(before.violations);
  const auto next = excess(after.violations);
  return prior && next && *next < *prior;
}

auto AcceptAreaBudgetedDelayReduction(const ClockEvalState& before, const ClockEvalState& after, double area_ceiling) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  if (!PreservesMaterializedElectrical(before, after)) {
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
  return PreservesMaterializedElectrical(before, after) && from.valid == to.valid && from.endpoints == to.endpoints && (improves_skew || recovers_area)
         && to.latest() <= from.latest() + kTimingEpsilonNs;
}

auto PreservesEditableSubtreeSkew(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool
{
  return std::ranges::all_of(before.editable_subtrees, [&](const auto& prior) {
    const auto next = std::ranges::find(after.editable_subtrees, prior.root_instance, &ClockEvalState::EditableSubtreeTiming::root_instance);
    return next != after.editable_subtrees.end() && next->skew_ns <= std::max(prior.skew_ns, target_ns) + kTimingEpsilonNs;
  });
}

auto AcceptEditableSubtreeSkewBalance(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool
{
  if (!PreservesMaterializedElectrical(before, after) || before.endpoints.valid != after.endpoints.valid
      || before.endpoints.endpoints != after.endpoints.endpoints || after.endpoints.skew() > before.endpoints.skew() + kTimingEpsilonNs
      || after.endpoints.latest() > before.endpoints.latest() + kTimingEpsilonNs || after.area_um2 > before.area_um2 + kFigureOfMeritTolerance
      || !PreservesEditableSubtreeSkew(before, after, target_ns)) {
    return false;
  }
  for (const auto& prior : before.editable_subtrees) {
    if (prior.skew_ns <= target_ns + kTimingEpsilonNs) {
      continue;
    }
    const auto next = std::ranges::find(after.editable_subtrees, prior.root_instance, &ClockEvalState::EditableSubtreeTiming::root_instance);
    if (next != after.editable_subtrees.end() && next->skew_ns < prior.skew_ns - kTimingEpsilonNs) {
      return true;
    }
  }
  return false;
}

auto AcceptAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double delay_baseline_ns, double target_ns) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  return PreservesMaterializedElectrical(before, after) && from.valid == to.valid && from.endpoints == to.endpoints && after.area_um2 < before.area_um2 - 1e-6
         && to.skew() <= from.skew() + kTimingEpsilonNs && to.latest() + to.skew() <= from.latest() + from.skew() + kTimingEpsilonNs
         && to.latest() <= delay_baseline_ns + std::max(0.0, from.skew() - to.skew()) + kTimingEpsilonNs
         && (!before.has_fixed_subtree_boundary || PreservesEditableSubtreeSkew(before, after, target_ns));
}

auto AcceptFinalAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  return PreservesMaterializedElectrical(before, after) && from.valid == to.valid && from.endpoints == to.endpoints && after.area_um2 < before.area_um2 - 1e-6
         && from.acceptsFinalAreaRecovery(to, target_ns) && (!before.has_fixed_subtree_boundary || PreservesEditableSubtreeSkew(before, after, target_ns));
}

namespace {

struct Limits
{
  struct NetLimits
  {
    FastStaCapStatus cap;
    FastStaFanoutStatus fanout;
  };
  std::vector<NetLimits> nets;
  std::vector<std::size_t> net_slots;
  static constexpr auto invalid_slot = std::numeric_limits<std::size_t>::max();
  auto net(FastStaNetId id) const -> const NetLimits* { return id < net_slots.size() && net_slots[id] != invalid_slot ? &nets[net_slots[id]] : nullptr; }
  auto net(const std::string& name) const -> const NetLimits* { return net(pins->netId(name)); }
  auto netViolated(FastStaNetId id) const -> bool
  {
    const auto* status = net(id);
    return status != nullptr && (status->cap.violated || status->fanout.violated);
  }
  std::vector<FastStaClockSlewLimit> slews;
  std::vector<FastStaSlewStatus> violating_slews;
  const FastStaClockTimingView* pins = nullptr;

  auto slew(const std::string& name) const -> const FastStaClockSlewLimit*
  {
    const auto id = pins->nodeId(name);
    return id < slews.size() && slews[id].available ? &slews[id] : nullptr;
  }

  Electrical violations;
  std::optional<std::vector<std::string>> external_pad_cap_violations;
};

auto readLimits(const FastSTA& sta, FastStaContextId timing, const FastStaClockTimingView& pins) -> std::optional<Limits>
{
  const auto scope = sta.queryClockElectricalScope(timing);
  if (!scope) {
    return std::nullopt;
  }
  Limits result;
  result.pins = &pins;
  result.nets.reserve(scope->net_ids.size());
  if (!scope->net_ids.empty()) {
    result.net_slots.resize(*std::ranges::max_element(scope->net_ids) + 1U, Limits::invalid_slot);
  }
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
    result.violations.cap += static_cast<std::size_t>(cap->violated);
    result.violations.fanout += static_cast<std::size_t>(fanout->violated);
    result.net_slots[id] = result.nets.size();
    result.nets.push_back({std::move(*cap), std::move(*fanout)});
  }
  const auto slews = sta.collectClockSlewLimits(timing, scope->node_ids);
  if (!slews) {
    return std::nullopt;
  }
  if (!scope->node_ids.empty()) {
    result.slews.resize(*std::ranges::max_element(scope->node_ids) + 1U);
    for (std::size_t index = 0U; index < scope->node_ids.size(); ++index) {
      result.slews[scope->node_ids[index]] = (*slews)[index];
      result.violations.slew += static_cast<std::size_t>((*slews)[index].violated);
      if ((*slews)[index].violated) {
        auto status = sta.querySlewStatus(timing, scope->node_ids[index]);
        if (!status) {
          return std::nullopt;
        }
        result.violating_slews.push_back(std::move(*status));
      }
    }
  }
  return result;
}

auto sourceStateIndex(const FastStaClockGraphTimingState& state) -> std::size_t
{
  return (state.analysis == FastStaClockGraphAnalysis::kLate ? 2U : 0U) + (state.source_transition == FastStaClockGraphTransition::kFall ? 1U : 0U);
}

auto signal(FastStaClockPinTiming pin) -> Signal
{
  Signal result;
  pin.visitStates([&](const auto& state) {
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
      return;
    }
    const bool occupied = (result.valid & (1U << index)) != 0U;
    if (!occupied || (late ? state.arrival_ns > result.arrival[index] : state.arrival_ns < result.arrival[index])) {
      result.arrival[index] = state.arrival_ns;
      result.slew[index] = state.slew_ns;
      result.falling[index] = falling;
      result.valid |= 1U << index;
    }
  });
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

auto pointLimits(const Limits& limits, const std::string& pin, const std::array<double, 2>& fallback, bool& resolved) -> std::array<double, 2>
{
  const auto* found = limits.slew(pin);
  resolved = found != nullptr;
  return resolved ? found->edges : fallback;
}

auto minEdgeLimit(const std::array<double, 2>& edge_limits) -> double
{
  return std::min(edge_limits[0], edge_limits[1]);
}

struct Bindings
{
  const Design* design;
  const FastSTA* sta;
  FastStaContextId timing;
  const FastStaClockTimingView* pins;
  std::unordered_map<const Pin*, const ClockPropagationArc*> arcs;
  const DesignNetOwnership* ownership = nullptr;
  const std::set<std::string>* dont_touch_nets = nullptr;
};

auto bind(const Design& design, const Clock& clock, const FastStaClockTimingView& pins, const DesignNetOwnership& ownership, const FastSTA& sta,
          FastStaContextId timing) -> Bindings
{
  Bindings result{.design = &design, .sta = &sta, .timing = timing, .pins = &pins, .arcs = {}};
  result.arcs.reserve(clock.get_propagation_arcs().size());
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
    const auto point = binding.pins->find(Design::getPinFullName(input));
    bool has_states = false;
    point.visitStates([&](const auto&) { has_states = true; });
    if (has_states) {
      FastStaLibertyCell model;
      if (binding.sta->resolveClockArcCell(binding.timing, arc.inst->get_name(), arc.inst->get_cell_master(), input->get_name(), arc.output_pin->get_name(),
                                           model)) {
        return true;
      }
    }
  }
  return false;
}

auto slewViolated(const Limits& limits, const std::string& pin) -> bool
{
  const auto* slew = limits.slew(pin);
  return slew != nullptr && slew->violated;
}

auto needsOutputRepair(const Net& net, const Limits& limits, const std::string& driver) -> bool
{
  return limits.netViolated(limits.pins->netId(net.get_name())) || slewViolated(limits, driver)
         || std::ranges::any_of(net.get_loads(), [&](const Pin* load) -> bool { return slewViolated(limits, Design::getPinFullName(load)); });
}

auto hasMixedMuxWaveform(const ClockPropagationArc* arc, const FastStaClockPinTiming& output_pin, const Signal& output_signal) -> bool
{
  if (arc == nullptr || arc->kind != ClockPropagationKind::kClockMux) {
    return false;
  }
  bool mixed = false;
  output_pin.visitStates([&](const auto& state) {
    const auto index = sourceStateIndex(state);
    mixed |= (output_signal.valid & (1U << index)) != 0U && output_signal.falling[index] != (state.local_transition == FastStaClockGraphTransition::kFall);
  });
  return mixed;
}

auto configureDriver(const Net& net, const Clock& clock, const Bindings& binding, const Limits& limits, Wrapper& wrapper, ClockOptContext& facts,
                     const std::array<double, 2>& clock_slew_limit_by_edge_ns, const std::shared_ptr<BranchName::Table>& names) -> Branch
{
  const auto* pin = net.get_driver();
  const auto output_name = Design::getPinFullName(pin);
  const auto drive = binding.arcs.find(pin);
  const auto* arc = drive == binding.arcs.end() ? nullptr : drive->second;
  const auto* input = arc == nullptr ? pin : arc->input_pin;
  Branch branch;
  branch.editDriver().net = BranchName::intern(names, net.get_name());
  branch.editDriver().output = pin->get_location();
  branch.input_pin = BranchName::intern(names, Design::getPinFullName(input));
  branch.input = input->get_location();
  branch.editInput().input_layers = wrapper.queryClockPinLayers(*input);
  branch.editDriver().output_layers = wrapper.queryClockPinLayers(*pin);
  branch.mux_output = arc != nullptr && arc->kind == ClockPropagationKind::kClockMux;
  branch.clock_gate = arc != nullptr && arc->kind == ClockPropagationKind::kClockGate;
  const auto output_pin = binding.pins->find(output_name);
  const auto output_signal = signal(output_pin);
  // A single input arc cannot reprice the reconvergent MUX's two waveforms per source edge.
  const bool mixed_mux = hasMixedMuxWaveform(arc, output_pin, output_signal);
  if (!mixed_mux && (!branch.mux_output || !hasOtherActiveMuxInput(*arc, binding))) {
    branch.editDriver().cell = findMaster(arc, wrapper, facts, *binding.sta, binding.timing);
  }
  if (const auto* inst = input->get_inst(); inst != nullptr) {
    branch.editInput().receiver_cell = facts.receiver_cells.get(wrapper, inst->get_cell_master());
  }
  branch.editDriver().output_slew = output_signal.worst_slew;
  branch.editDriver().output_pin = BranchName::intern(names, output_name);
  branch.editDriver().output_delay = output_signal.arrival;
  branch.editInput().input_limit_by_edge_ns
      = pointLimits(limits, branch.input_pin.value(), clock_slew_limit_by_edge_ns, branch.editInput().input_edge_limits_resolved);
  branch.editDriver().output_limit_by_edge_ns = pointLimits(limits, output_name, clock_slew_limit_by_edge_ns, branch.editDriver().output_edge_limits_resolved);
  branch.editInput().input_limit_ns = minEdgeLimit(branch.inputData().input_limit_by_edge_ns);
  branch.editDriver().output_limit_ns = minEdgeLimit(branch.driverData().output_limit_by_edge_ns);
  branch.editDriver().fanout_limit = facts.environment.fanout_limit;
  const auto* status = limits.net(net.get_name());
  if (status != nullptr) {
    if (status->fanout.constraint_available) {
      branch.editDriver().fanout_limit = static_cast<std::size_t>(status->fanout.max_fanout);
    }
    const auto& cap = status->cap;
    branch.editDriver().cap_pf = cap.load_cap_pf - cap.coplanar_miller_cap_pf.value_or(0.0);
    branch.editDriver().cap_limit_pf = cap.max_cap_pf;
    branch.editDriver().driver_cap_limit_pf = cap.driver_max_cap_pf.value_or(std::numeric_limits<double>::infinity());
    branch.editDriver().driver_cap_forced = cap.driver_limit_forced;
    branch.editDriver().timing_cap_pf = cap.load_cap_pf;
  }
  const auto net_owners = binding.ownership->net_owners.find(&net);
  const bool unique = net_owners == binding.ownership->net_owners.end() || net_owners->second == 1U;
  const bool net_protected = binding.dont_touch_nets != nullptr && binding.dont_touch_nets->contains(net.get_name());
  const bool net_routed = wrapper.isPreexistingRoutedNet(net.get_name());
  branch.edit_net = unique && !net_protected && !net_routed && status != nullptr && status->cap.constraint_available && net.get_ignore_loads().empty()
                    && !clock.isExternalPadBoundaryNet(net);
  branch.source_net = binding.ownership->source_nets.contains(&net) && !clock.isExternalPadBoundaryNet(net) && !net_routed && status != nullptr
                      && status->cap.constraint_available;
  if (branch.source_net && pin->is_io() && pin->get_inst() == nullptr) {
    const auto source = facts.electrical_limits.clockPin({output_name, {}, pin->get_name(), true}, wrapper.queryLibertyElectricalPin({}, pin->get_name()),
                                                         clock.get_clock_name(), std::nullopt, UsableElectricalLimit(facts.environment.cap_limit_pf),
                                                         facts.environment.design_slew_limit_ns, facts.environment.design_cap_limit_pf);
    if (source.cap_pf) {
      auto& driver = branch.editDriver();
      driver.cap_limit_pf = std::min(driver.cap_limit_pf, *source.cap_pf);
      driver.driver_cap_limit_pf = TighterElectricalLimit(driver.driver_cap_limit_pf, source.cap_pf);
    }
  }
  branch.generated = arc != nullptr && arc->origin == ClockPropagationOrigin::kSynthesized;
  if (!branch.generated) {
    // An unresolved preserved arc can still carry fixed checkpoint timing. Its
    // output waveform is unsuitable for predicting a changed load.
    branch.edit_net = branch.edit_net && (arc == nullptr || branch.driverData().cell != nullptr);
    if (branch.edit_net && branch.driverData().cell != nullptr
        && std::ranges::any_of(branch.driverData().cell->timing_arcs, [](const auto& variant) -> bool { return !variant.when.empty(); })) {
      // Reprice a preserved conditional cell when its input waveform changes.
      // Rebuild its output wiring only to repair an observed electrical violation.
      branch.conditional_output_repair = true;
      branch.edit_net = needsOutputRepair(net, limits, output_name);
    }
    if (arc != nullptr && arc->inst != nullptr && input != nullptr && !input->is_io() && !arc->inst->is_dont_touch() && !arc->inst->is_size_only()) {
      if (const auto* input_net = input->get_net(); input_net != nullptr) {
        const bool input_protected = binding.dont_touch_nets != nullptr && binding.dont_touch_nets->contains(input_net->get_name());
        const bool input_routed = wrapper.isPreexistingRoutedNet(input_net->get_name()) || wrapper.hasPreexistingRoutedInstConnection(arc->inst->get_name());
        branch.repair_reconnect = !input_protected && !input_routed && !clock.isExternalPadBoundaryNet(*input_net);
      }
    }
    return branch;
  }
  const auto& instance = *arc->inst;
  branch.editDriver().instance = BranchName::intern(names, instance.get_name());
  branch.boundary_delay = instance.is_boundary_delay();
  branch.balancing = facts.balancing_cells.contains(branch.driverData().instance.value());
  const InstEditContext policy{
      .input_driver_count = input->get_net() != nullptr && input->get_net()->get_driver() != nullptr ? 1U : 0U,
      .output_net_is_constrained = binding.ownership->source_nets.contains(&net),
      .polarity_flip = arc->kind != ClockPropagationKind::kBuffer,
  };
  if (const auto orientation = instance.get_orientation(); branch.driverData().cell != nullptr && orientation.has_value()) {
    const auto master = std::ranges::find_if(facts.masters, [&](const auto& item) -> bool { return &item.liberty == branch.driverData().cell; });
    if (master != facts.masters.end()) {
      if (const auto geometry = OrientClockCellGeometry(master->geometry, *orientation)) {
        branch.editDriver().placement = LocalLegalization::CellPlacement{.origin = instance.get_location(), .orientation = *orientation, .geometry = *geometry};
      }
    }
  }
  const auto* input_net = input->get_net();
  const bool routed_connection = net_routed || (input_net != nullptr && wrapper.isPreexistingRoutedNet(input_net->get_name()))
                                 || wrapper.hasPreexistingRoutedInstConnection(branch.driverData().instance.value());
  branch.resize = !routed_connection && branch.driverData().placement && JudgeInstEdit(instance, InstEditAction::kResize, policy).allowed;
  branch.move = !routed_connection && branch.driverData().placement && JudgeInstEdit(instance, InstEditAction::kMove, policy).allowed;
  branch.remove = !routed_connection && branch.edit_net && JudgeInstEdit(instance, InstEditAction::kRemove, policy).allowed;
  // The generated propagation record and the policy above already establish
  // clock-input ownership. Reconnection also consumes move/remove authority.
  branch.reconnect = branch.remove;
  return branch;
}

auto recordViolation(ClockEvalState& state, std::string_view kind, const Net* net, const Pin* pin, const Branch* driver, double measured, double limit) -> void
{
  const auto* output = net == nullptr ? nullptr : net->get_driver();
  const auto* instance = output == nullptr ? nullptr : output->get_inst();
  state.violations.diagnostics.push_back({
      .kind = kind,
      .net = net == nullptr ? "<unknown>" : net->get_name(),
      .pin = pin == nullptr ? "<unknown>" : Design::getPinFullName(pin),
      .driver_master = instance == nullptr ? "<none>" : instance->get_cell_master(),
      .measured = measured,
      .limit = limit,
      .editable = driver != nullptr && (driver->edit_net || driver->resize || driver->move),
  });
}

auto readBranches(const Design& design, const Clock& clock, Wrapper& wrapper, ClockOptContext& facts, const Bindings& binding, const Limits& limits,
                  ClockEvalState& eval_state, const FastStaClockPathLimits* paths, const RouteLoads* unchanged_routed,
                  const std::unordered_set<std::string>* dirty_nets) -> bool
{
  auto& nodes = eval_state.branches;
  std::unordered_map<const Pin*, NodeId> drivers;
  boost::unordered_flat_set<const Pin*> terminals(clock.get_loads().begin(), clock.get_loads().end());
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
  std::size_t branch_capacity = nets.size();
  for (const auto* net : nets) {
    branch_capacity += net->get_loads().size();
  }
  nodes.reserve(branch_capacity);
  if (!facts.branch_names) {
    facts.branch_names = std::make_shared<BranchName::Table>();
  }
  const auto& names = facts.branch_names;
  names->reserve(std::max(names->size(), branch_capacity + 2U * nets.size()));
  std::vector<Signal> driver_signals;
  driver_signals.reserve(nets.size());
  const bool has_existing_branch
      = std::ranges::any_of(clock.get_propagation_arcs(), [](const auto& arc) { return arc.origin == ClockPropagationOrigin::kTracedInput; });
  std::vector<NodeId> unbuffered_primary_ports;
  std::unordered_set<const Net*> resized_chain_nets;
  std::unordered_set<std::string_view> gate_legalization_buffers;
  const auto& edits = design.preexisting_clock_edits();
  for (const auto& receipt : edits.gate_resizes) {
    for (const auto& move : receipt.buffer_moves) {
      gate_legalization_buffers.insert(move.inst_name);
    }
    for (const auto& name : receipt.resized_instances) {
      const auto& edit = edits.inst_edits.at(name);
      for (const auto& port : {edit.resize_input, edit.resize_output}) {
        if (const auto* pin = design.findPin(name + "/" + port); pin != nullptr && pin->get_net() != nullptr) {
          resized_chain_nets.insert(pin->get_net());
        }
      }
    }
  }
  for (const auto* net : nets) {
    auto branch = configureDriver(*net, clock, binding, limits, wrapper, facts, eval_state.slew_limit_by_edge_ns, names);
    branch.resized_chain_net = resized_chain_nets.contains(net);
    if (branch.generated && gate_legalization_buffers.contains(branch.driverData().instance.value())) {
      // The gate placement receipt certifies this buffer's pose and bindings.
      branch.resize = branch.move = branch.remove = branch.reconnect = branch.edit_net = false;
    }
    const auto arc = binding.arcs.find(net->get_driver());
    const auto* input = arc == binding.arcs.end() ? net->get_driver() : arc->second->input_pin;
    branch.signal = signal(binding.pins->find(branch.input_pin.value()));
    for (std::size_t state = 0; state < branch.signal.arrival.size(); ++state) {
      branch.editDriver().output_delay[state] -= branch.signal.arrival[state];
    }
    driver_signals.push_back(branch.signal);
    if (eval_state.violations.total() != 0U) {
      branch.materialized_input_drv = input != net->get_driver() && slewViolated(limits, branch.input_pin.value());
      branch.materialized_output_drv
          = limits.netViolated(binding.pins->netId(net->get_name())) || slewViolated(limits, Design::getPinFullName(net->get_driver()));
      if (branch.materialized_input_drv || branch.materialized_output_drv) {
        eval_state.violations.violating_nodes.push_back(nodes.size());
      }
    }
    if (branch.generated) {
      if (branch.driverData().cell == nullptr) {
        return false;
      }
      ++eval_state.buffers;
      eval_state.area_um2 += branch.driverData().cell->area_um2;
    }
    if (arc != binding.arcs.end() && !drivers.emplace(input, nodes.size()).second) {
      return false;
    }
    const auto* driver_pin = net->get_driver();
    const bool explicit_port_cap = driver_pin != nullptr
                                   && (branch.driverData().driver_cap_forced
                                       || facts.electrical_limits.hasExplicitPortLimit(SdcElectricalRule::kCapacitance, Design::getPinFullName(driver_pin)));
    const auto source_slew = branch.signal.electricalSlew();
    const bool ideal_port_waveform = source_slew.valid == 0b1111U && source_slew.values == TimingValues{};
    const bool unbuffered_synthesized_primary_port
        = driver_pin != nullptr && driver_pin->is_io() && driver_pin->get_inst() == nullptr && arc == binding.arcs.end() && !explicit_port_cap
          && !has_existing_branch && !ideal_port_waveform && !net->get_loads().empty() && std::ranges::all_of(net->get_loads(), [&](const Pin* load) -> bool {
               const auto* load_arc = clock.findPropagationArc(load);
               return load_arc != nullptr && load_arc->input_pin == load && load_arc->origin == ClockPropagationOrigin::kSynthesized;
             });
    if (unbuffered_synthesized_primary_port) {
      unbuffered_primary_ports.push_back(nodes.size());
    }
    nodes.push_back(std::move(branch));
  }
  struct PinFacts
  {
    const FastStaLibertyCell* receiver = nullptr;
    BranchPinLayers routing_layers;
    std::optional<double> pin_cap_pf;
    std::optional<double> cap_limit_pf;
  };
  std::unordered_map<std::string_view, std::unordered_map<std::string_view, PinFacts>> port_facts;
  using InputKey
      = std::tuple<const FastStaLibertyCell*, const std::optional<std::vector<int32_t>>*, double, std::optional<double>, std::array<double, 2U>, bool>;
  std::map<InputKey, std::shared_ptr<BranchInputData>> inputs;
  const bool named_pin_limits = facts.electrical_limits.hasNamedPinLimits(false);
  const auto pin_cap_limit = [&](const Pin& pin, const std::string& name, const std::string& master) {
    return facts.electrical_limits
        .clockPin({name, master, pin.get_name(), pin.is_io()}, wrapper.queryLibertyElectricalPin(master, pin.get_name()), clock.get_clock_name(), std::nullopt,
                  std::nullopt, std::nullopt, facts.environment.design_cap_limit_pf)
        .cap_pf;
  };
  for (NodeId id = 0; id < nets.size(); ++id) {
    for (const auto* pin : nets[id]->get_loads()) {
      const auto input_name = BranchName::intern(names, Design::getPinFullName(pin));
      const auto& name = input_name.value();
      const auto* inst = pin->get_inst();
      static const std::string empty_master;
      const auto& master = inst == nullptr ? empty_master : inst->get_cell_master();
      const PinFacts* cached = nullptr;
      if (inst != nullptr && !pin->is_io()) {
        auto [entry, inserted] = port_facts[master].try_emplace(pin->get_name());
        if (inserted) {
          entry->second.receiver = facts.receiver_cells.get(wrapper, master);
          entry->second.routing_layers = wrapper.queryClockPinLayers(*pin);
          entry->second.pin_cap_pf = wrapper.queryPinCapacitance(pin);
          if (!named_pin_limits) {
            entry->second.cap_limit_pf = pin_cap_limit(*pin, name, master);
          }
        }
        cached = &entry->second;
      }
      const auto known = drivers.find(pin);
      const auto receiver_cap = cached != nullptr && !named_pin_limits ? cached->cap_limit_pf : pin_cap_limit(*pin, name, master);
      const auto cap = known != drivers.end() && nodes[known->second].driverData().cell != nullptr
                           ? std::optional{nodes[known->second].driverData().cell->input_cap_pf}
                           : (cached != nullptr ? cached->pin_cap_pf : wrapper.queryPinCapacitance(pin));
      const auto child = known == drivers.end() ? nodes.size() : known->second;
      if (known == drivers.end()) {
        const auto graph_pin = binding.pins->find(name);
        const bool is_terminal = graph_pin.sink && graph_pin.active();
        const bool can_reconnect = terminals.contains(pin) && inst != nullptr && !pin->is_io() && !inst->is_dont_touch() && !inst->is_size_only();
        Branch endpoint;
        endpoint.input_pin = input_name;
        endpoint.signal = signal(graph_pin);
        endpoint.input = pin->get_location();
        BranchInputData input;
        input.input_layers = cached != nullptr ? cached->routing_layers : BranchPinLayers(wrapper.queryClockPinLayers(*pin));
        input.receiver_cell = cached != nullptr ? cached->receiver : (inst != nullptr ? facts.receiver_cells.get(wrapper, master) : nullptr);
        input.input_limit_by_edge_ns = pointLimits(limits, name, eval_state.slew_limit_by_edge_ns, input.input_edge_limits_resolved);
        input.input_limit_ns = minEdgeLimit(input.input_limit_by_edge_ns);
        input.receiver_cap_limit_pf = receiver_cap;
        input.pin_cap_pf = cap.value_or(0.0);
        if (cached != nullptr) {
          const InputKey key{input.receiver_cell,         &input.input_layers.value(),  input.pin_cap_pf,
                             input.receiver_cap_limit_pf, input.input_limit_by_edge_ns, input.input_edge_limits_resolved};
          auto [entry, inserted] = inputs.try_emplace(key);
          if (inserted) {
            entry->second = std::make_shared<BranchInputData>(std::move(input));
          }
          endpoint.setInputData(entry->second);
        } else {
          endpoint.editInput() = std::move(input);
        }
        endpoint.endpoint = is_terminal;
        endpoint.virtual_delay_ns = (is_terminal && facts.config != nullptr) ? static_cast<float>(facts.config->virtualSinkDelayNs(name)) : 0.0F;
        endpoint.macro = inst != nullptr && inst->is_macro_block();
        endpoint.reconnect = can_reconnect;
        if (eval_state.violations.slew != 0U && slewViolated(limits, name)) {
          eval_state.violations.violating_nodes.push_back(child);
        }
        nodes.push_back(std::move(endpoint));
      }
      if (nodes[child].parent != kNoNode || child == id) {
        return false;
      }
      auto& branch = nodes[child];
      if (known != drivers.end()) {
        branch.editInput().receiver_cap_limit_pf = receiver_cap;
        branch.editInput().pin_cap_pf = cap.value_or(0.0);
      }
      if (!cap) {
        nodes[id].edit_net = false;
      }
      branch.parent = id;
      nodes[id].editDriver().children.push_back(child);
    }
  }
  if (eval_state.violations.total() != 0U) {
    std::unordered_map<const Net*, NodeId> net_indices;
    net_indices.reserve(nets.size());
    for (NodeId id = 0; id < nets.size(); ++id) {
      net_indices.emplace(nets[id], id);
    }
    const auto driver_for = [&](const Net* net) -> const Branch* {
      const auto found = net_indices.find(net);
      return found == net_indices.end() ? nullptr : &nodes[found->second];
    };
    for (const auto& [cap, fanout] : limits.nets) {
      if (cap.violated) {
        const auto& name = cap.net_name;
        const auto* net = binding.design->findNet(name);
        recordViolation(eval_state, "cap", net, net == nullptr ? nullptr : net->get_driver(), driver_for(net), cap.load_cap_pf, cap.max_cap_pf);
        eval_state.violations.diagnostics.back().net = name;
      }
    }
    for (const auto& [cap, fanout] : limits.nets) {
      if (fanout.violated) {
        const auto& name = fanout.net_name;
        const auto* net = binding.design->findNet(name);
        recordViolation(eval_state, "fanout", net, net == nullptr ? nullptr : net->get_driver(), driver_for(net), static_cast<double>(fanout.fanout),
                        fanout.max_fanout);
        eval_state.violations.diagnostics.back().net = name;
      }
    }
    for (const auto& slew : limits.violating_slews) {
      const auto* pin = binding.design->findPin(slew.node_name);
      const auto* net = pin == nullptr ? nullptr : pin->get_net();
      recordViolation(eval_state, "slew", net, pin, driver_for(net), slew.slew_ns, slew.max_slew_ns);
      eval_state.violations.diagnostics.back().pin = slew.node_name;
    }
  }
  const auto modeled_route = [&](const Branch& driver) -> std::optional<NetParasitics> {
    if (facts.routing == nullptr) {
      return std::nullopt;
    }
    std::vector<ClockLoad> loads;
    loads.reserve(driver.driverData().children.size());
    for (const auto child : driver.driverData().children) {
      const auto& load = nodes[child];
      auto kind = load.endpoint && !load.driver() ? LoadKind::kSinkFF : load.generated ? LoadKind::kBuiltBuffer : LoadKind::kExistingClockBranch;
      if (load.macro) {
        kind = LoadKind::kSinkMacro;
      }
      loads.push_back(
          {.kind = kind, .access_geom = {.point = load.input, .pin_layers = load.inputData().input_layers.value()}, .pin_cap_pf = load.inputData().pin_cap_pf});
    }
    return facts.routing->measure(driver.driverData().output, loads, driver.driverData().output_layers.value());
  };
  // Conditional source arcs couple the downstream clock regions. Those
  // trees retain the projection used by their gate timing certificate.
  eval_state.independent_routes = !std::ranges::any_of(nodes, [](const Branch& branch) { return branch.clock_gate || branch.mux_output; });
  // Placement and writeback can change the pin geometry used in a trial.
  // Recheck route exposure on the materialized topology at each checkpoint.
  if (facts.routing != nullptr) {
    std::vector<NodeId> trunks;
    for (NodeId id = 0; id < nodes.size(); ++id) {
      const auto& branch = nodes[id];
      if (branch.driver() && branch.driverData().cap_limit_pf > 0.0
          && (IsSupplyBranch(branch, nodes) || RequiresDetailedTrunkCap(branch, nodes) || RequiresDetailedLeafCap(branch, nodes))) {
        trunks.push_back(id);
      }
    }
    std::vector<std::optional<double>> loads(trunks.size());
    std::vector<std::exception_ptr> errors(trunks.size());
    const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && trunks.size() >= 32U)
    for (std::ptrdiff_t index = 0; index < std::ssize(trunks); ++index) {
      try {
        const auto& branch = nodes[trunks[index]];
        if (unchanged_routed != nullptr && dirty_nets != nullptr && !dirty_nets->contains(branch.netName())) {
          const auto prior = unchanged_routed->find(branch.netName());
          if (prior != unchanged_routed->end()) {
            loads[index] = prior->second;
            continue;
          }
        }
        if (const auto route = modeled_route(branch)) {
          loads[static_cast<std::size_t>(index)] = route->loadPf();
        }
      } catch (...) {
        errors[index] = std::current_exception();
      }
    }
    for (std::size_t index = 0U; index < trunks.size(); ++index) {
      const auto id = trunks[index];
      auto& branch = nodes[id];
      if (errors[index]) {
        std::rethrow_exception(errors[index]);
      }
      if (!loads[index]) {
        CTSLOG.warn(Loc::current(), "Materialized clock route unavailable: net=", branch.driverData().net.value());
        return false;
      }
      branch.editDriver().route_load_pf = *loads[index];
      if (const double routed_limit = branch.driverData().cap_limit_pf; branch.driverData().route_load_pf > routed_limit) {
        CTSLOG.warn(Loc::current(), "Materialized clock net fails projected capacitance check: net=", branch.driverData().net.value(),
                    ", limit_pf=", routed_limit, ", routed_pf=", branch.driverData().route_load_pf);
        ++eval_state.route_cap_violations;
        branch.edit_net = branch.edit_net || branch.conditional_output_repair;
        const auto* status = limits.net(branch.driverData().net.value());
        if (status == nullptr || !status->cap.violated) {
          ++eval_state.violations.cap;
          branch.materialized_output_drv = true;
          eval_state.violations.violating_nodes.push_back(id);
        }
        recordViolation(eval_state, "routed_cap", nets[id], nets[id]->get_driver(), &branch, *loads[index], routed_limit);
      }
      if (RequiresDetailedTrunkCap(branch, nodes) && branch.hasOutputLimit() && branch.driverData().cell != nullptr
          && *loads[index] > branch.driverData().timing_cap_pf) {
        const auto& driver = branch.driverData();
        const auto slew = DetailedOutputSlew(branch, driver.timing_cap_pf, *loads[index], driver.output_slew);
        if (!slew) {
          return false;
        }
        for (std::size_t edge = 0; edge < slew->values.size(); ++edge) {
          const auto limit = branch.outputLimitNs((edge & 1U) != 0U);
          if ((slew->valid & (1U << edge)) != 0U && slew->values[edge] > limit + kTimingEpsilonNs) {
            ++eval_state.projected_slew_violations;
            ++eval_state.violations.slew;
            branch.edit_net = branch.edit_net || branch.conditional_output_repair;
            branch.materialized_output_drv = true;
            eval_state.violations.violating_nodes.push_back(id);
            recordViolation(eval_state, "projected_slew", nets[id], nets[id]->get_driver(), &branch, slew->values[edge], limit);
          }
        }
      }
    }
  }
  for (const auto id : unbuffered_primary_ports) {
    if (!facts.timing.has_value() || nodes[id].driverData().cap_limit_pf <= 0.0) {
      continue;
    }
    const double port_budget = facts.timing->unbufferedPortCapLimit(nodes[id].driverData().cap_limit_pf);
    double modeled_cap = 0.0;
    if (const auto route = modeled_route(nodes[id])) {
      const double coupled_delta = std::max(0.0, route->timing_load_pf - route->physical_load_pf);
      modeled_cap = std::max({route->physical_load_pf, route->timing_load_pf, nodes[id].driverData().cap_pf + coupled_delta});
    }
    const double current_cap = std::max({nodes[id].driverData().cap_pf, nodes[id].driverData().timing_cap_pf, modeled_cap});
    const std::string key = clock.get_clock_name() + '\n' + nodes[id].driverData().net.value();
    const auto [it, inserted]
        = facts.unbuffered_port_cap_ceilings.try_emplace(key, current_cap > port_budget ? current_cap + kFigureOfMeritTolerance : port_budget);
    const double effective_limit = std::min(nodes[id].driverData().cap_limit_pf, it->second);
    nodes[id].editDriver().cap_limit_pf = effective_limit;
    nodes[id].editDriver().driver_cap_limit_pf = std::min(nodes[id].driverData().driver_cap_limit_pf.value_or(effective_limit), effective_limit);
  }
  EvaluateClockWindows(eval_state, paths);
  // The design DAG already validated acyclicity. Keep exact incoming timing
  // differences so untouched links retain their materialized Tier-2 arrivals.
  for (auto& branch : nodes) {
    if (branch.parent == kNoNode) {
      continue;
    }
    const auto& upstream = driver_signals[branch.parent];
    branch.signal.valid &= upstream.valid;
    for (std::size_t state = 0; state < 4; ++state) {
      branch.signal.arrival[state] -= upstream.arrival[state];
    }
  }
  return true;
}

auto editableSubtreeTimings(std::span<const Branch> branches, bool& has_fixed_boundary) -> std::vector<ClockEvalState::EditableSubtreeTiming>
{
  const auto editable = [](const Branch& branch) -> bool { return branch.generated && (branch.move || branch.resize || branch.edit_net || branch.reconnect); };
  std::vector<ClockEvalState::EditableSubtreeTiming> result;
  for (NodeId root = 0U; root < branches.size(); ++root) {
    const auto& branch = branches[root];
    if (!editable(branch) || (branch.parent != kNoNode && editable(branches[branch.parent]))) {
      continue;
    }
    struct Pending
    {
      NodeId id;
      TimingValues arrival;
      unsigned valid;
    };
    std::vector<Pending> pending{{root, {}, kAllTimingStateBits}};
    TimingWindow window;
    while (!pending.empty()) {
      auto current = std::move(pending.back());
      pending.pop_back();
      const auto& node = branches[current.id];
      current.valid &= node.signal.valid;
      for (std::size_t state = 0U; state < current.arrival.size(); ++state) {
        current.arrival[state] += node.signal.arrival[state];
      }
      if (node.endpoint) {
        auto shifted = current.arrival;
        if (node.virtual_delay_ns != 0.0) {
          for (auto& t : shifted) {
            t += node.virtual_delay_ns;
          }
        }
        window.include({.min = shifted, .max = shifted, .valid = current.valid, .endpoints = 1U}, {});
      }
      for (const auto child : node.driverData().children) {
        const auto& descendant = branches[child];
        if (descendant.endpoint || (descendant.driver() && editable(descendant))) {
          pending.push_back({child, current.arrival, current.valid});
        }
      }
    }
    if (window.endpoints != 0U && !branch.driverData().instance.empty()) {
      result.push_back({.root_instance = branch.driverData().instance.value(), .skew_ns = window.skew(), .latest_ns = window.latest()});
      if (branch.parent != kNoNode) {
        const auto& parent = branches[branch.parent];
        has_fixed_boundary |= parent.clock_gate || parent.parent != kNoNode;
      }
    }
  }
  return result;
}

}  // namespace

auto PreservesClockWindows(const ClockEvalState& before, const ClockEvalState& after, Checkpoint checkpoint, double target_ns,
                           std::vector<DelayConflict>* conflicts) -> bool
{
  if (!before.windows_complete || !after.windows_complete || before.window_violations.size() != after.window_violations.size()
      || before.clock_paths.size() != after.clock_paths.size()) {
    return false;
  }
  const bool balance = checkpoint == Checkpoint::kDelayReduction || checkpoint == Checkpoint::kSkewBalance;
  const auto ordinary = [](const Branch& branch) -> bool { return !branch.clock_gate && !branch.mux_output; };
  bool safe = true;
  const auto check = [&](const auto& prev, const auto& next, double retained, double trial, double wns) -> auto {
    if (!std::isfinite(retained) || !std::isfinite(trial) || prev.kind != next.kind) {
      safe = false;
      return;
    }
    if (checkpoint >= Checkpoint::kSkewBalance && !prev.raw_negative && next.raw_negative) {
      safe = false;
      if (conflicts && next.late != kNoNode && next.early != kNoNode)
        conflicts->push_back({next.early, next.late});
      return;
    }
    if (!(retained >= 0.0 && trial < 0.0) && trial >= std::min(0.0, retained) - kTimingEpsilonNs) {
      return;
    }
    if (balance && !prev.gate_check && !prev.asynchronous && prev.role == FastStaLaunchRole::kRegister && prev.kind == FastStaTimingCheckKind::kSetup
        && retained < 0.0 && prev.late != kNoNode && next.late != kNoNode && prev.slack_at_zero_skew_ns == next.slack_at_zero_skew_ns
        && ordinary(before.branches[prev.late]) && ordinary(before.branches[prev.early])
        && before.branches[prev.late].inputPinName() == after.branches[next.late].inputPinName()
        && before.branches[prev.early].inputPinName() == after.branches[next.early].inputPinName()
        && trial >= BalancedSetupSlackFloor(retained, prev.slack_at_zero_skew_ns, wns, target_ns) - kTimingEpsilonNs) {
      return;
    }
    safe = false;
    if (conflicts != nullptr && next.late != kNoNode && next.early != kNoNode) {
      conflicts->push_back({next.early, next.late});
    }
  };
  double setup_floor = 0.0;
  for (const auto& row : before.window_violations) {
    if (row.kind == FastStaTimingCheckKind::kSetup) {
      setup_floor = std::min(setup_floor, row.slack_ns);
    }
  }
  for (std::size_t i = 0; i < before.window_violations.size(); ++i) {
    const auto& prev = before.window_violations[i];
    const auto& next = after.window_violations[i];
    check(prev, next, prev.slack_ns, next.slack_ns, setup_floor);
  }
  const auto directed = MeasureClockWns(std::span(&before, 1U));
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    const auto& prev = before.clock_paths[i];
    const auto& next = after.clock_paths[i];
    if (prev.late == kNoNode || next.late == kNoNode) {
      safe &= prev.late == next.late;
      continue;
    }
    check(prev, next, prev.timing.slack_ns, next.timing.slack_ns, directed.setup);
  }
  return safe && directed.valid;
}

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
                        double slew_target_ns, const std::array<double, 2>& hard_slew_limit_by_edge_ns, const DesignNetOwnership* ownership,
                        const RouteLoads* unchanged_routed, const std::unordered_set<std::string>* dirty_nets) -> std::optional<ClockEvalState>
{
  const auto pins = sta.clockTimingView(timing);
  if (!pins) {
    return std::nullopt;
  }
  const auto limits = readLimits(sta, timing, *pins);
  if (!limits) {
    return std::nullopt;
  }
  ClockEvalState eval_state;
  eval_state.clock_name = clock.get_clock_name();
  eval_state.violations = limits->violations;
  eval_state.native_violations = {limits->violations.cap, limits->violations.slew, limits->violations.fanout};
  eval_state.slew_target_ns = slew_target_ns;
  eval_state.slew_limit_by_edge_ns = hard_slew_limit_by_edge_ns;
  eval_state.external_pad_cap_violations = limits->external_pad_cap_violations;
  const bool has_vdelay = facts.config != nullptr && facts.config->has_sink_latency_offsets();
  const auto sink_signal = [&](const FastStaClockPinTiming& point) -> Signal {
    auto state = signal(point);
    const double vdelay = has_vdelay ? facts.config->virtualSinkDelayNs(point.name()) : 0.0;
    if (vdelay != 0.0) {
      for (auto& t : state.arrival) {
        t += vdelay;
      }
    }
    return state;
  };
  const auto accumulate_sink = [&](const Signal& state) {
    eval_state.endpoints.include({.min = state.arrival, .max = state.arrival, .valid = state.valid, .endpoints = 1U}, {});
    if ((state.valid & (1U << 2U)) != 0U) {
      eval_state.late_rise_sum_ns += state.arrival[2];
      ++eval_state.late_rise_sinks;
    }
  };
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (!omp_in_parallel() && workers > 1 && clock.get_loads().size() >= 1024U) {
    std::vector<FastStaClockPinTiming> sinks;
    sinks.reserve(clock.get_loads().size());
    pins->visitSinks([&](const auto& point) { sinks.push_back(point); });
    std::vector<Signal> timing(sinks.size());
    std::exception_ptr sink_exception;
#pragma omp parallel for schedule(static) num_threads(workers)
    for (std::ptrdiff_t slot = 0; slot < std::ssize(sinks); ++slot) {
      try {
        timing[slot] = sink_signal(sinks[slot]);
      } catch (...) {
#pragma omp critical
        if (!sink_exception) {
          sink_exception = std::current_exception();
        }
      }
    }
    if (sink_exception) {
      std::rethrow_exception(sink_exception);
    }
    for (const auto& state : timing) {
      accumulate_sink(state);
    }
  } else {
    pins->visitSinks([&](const auto& point) { accumulate_sink(sink_signal(point)); });
  }
  std::optional<DesignNetOwnership> local_ownership;
  const DesignNetOwnership* resolved_ownership = ownership;
  if (resolved_ownership == nullptr) {
    local_ownership = BuildDesignNetOwnership(design);
    resolved_ownership = &*local_ownership;
  }
  const auto bindings = bind(design, clock, *pins, *resolved_ownership, sta, timing);
  const auto constraints = facts.path_limits.find({clock.get_clock_name(), clock.get_clock_net_name()});
  const auto* paths = constraints == facts.path_limits.end() ? nullptr : &constraints->second;
  if (!readBranches(design, clock, wrapper, facts, bindings, *limits, eval_state, paths, unchanged_routed, dirty_nets)) {
    return std::nullopt;
  }
  std::vector<std::pair<NodeId, std::size_t>> depth_frontier;
  for (NodeId id = 0; id < eval_state.branches.size(); ++id) {
    if (eval_state.branches[id].parent == kNoNode) {
      depth_frontier.emplace_back(id, 0U);
    }
  }
  for (std::size_t i = 0; i < depth_frontier.size(); ++i) {
    const auto [id, depth] = depth_frontier[i];
    const auto& branch = eval_state.branches[id];
    if (branch.endpoint) {
      eval_state.endpoints.generated_depth = std::max(eval_state.endpoints.generated_depth, depth);
    }
    for (const auto child : branch.driverData().children) {
      depth_frontier.emplace_back(child, depth + static_cast<std::size_t>(branch.generated));
    }
  }

  eval_state.editable_subtrees = editableSubtreeTimings(eval_state.branches, eval_state.has_fixed_subtree_boundary);
  return eval_state;
}

}  // namespace icts::optimization
