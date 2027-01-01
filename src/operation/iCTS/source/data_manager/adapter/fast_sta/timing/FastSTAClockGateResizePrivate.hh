// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <omp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>
#include <numeric>
#include <optional>
#include <queue>
#include <ranges>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "FastSTAClockState.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADmpCeff.hh"
#include "FastSTAElectrical.hh"
#include "FastSTAEvents.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTATimingLookup.hh"
#include "Logger.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "liberty/FastSTALiberty.hh"
#include "session/FastSTAContextQueries.hh"

namespace icts {

namespace detail {

auto collectLocalGatingMargins(const FastStaContext& context, const FastStaGateResizeTarget& target, std::span<const FastStaTimingRelationFact> facts,
                               FastStaNodeId clock, FastStaNodeId output, std::span<const FastStaNodeId> controls, FastStaClockGateLocalMargins& result)
    -> void;

}  // namespace detail

namespace {
using fast_sta::TransitionIndex;

auto edgeName(FastStaTransition edge) -> const char*
{
  return edge == FastStaTransition::kRise ? "rise" : "fall";
}

auto characterizedLookup(const std::vector<FastStaLibertyTable>& tables, FastStaTransition edge, double slew, double load) -> std::optional<double>
{
  const auto table = std::ranges::find(tables, edge, &FastStaLibertyTable::transition);
  if (table == tables.end() || !std::isfinite(slew) || !std::isfinite(load) || slew < 0.0 || load < 0.0) {
    return std::nullopt;
  }
  for (const auto& axis : table->axes) {
    if (axis.kind != FastStaLibertyAxisKind::kInputSlew && axis.kind != FastStaLibertyAxisKind::kOutputLoad) {
      return std::nullopt;
    }
  }
  const auto value = table->lookup(slew, load);
  return value && std::isfinite(*value) && *value >= 0.0 ? value : std::nullopt;
}

[[maybe_unused]] auto validatesResizedClockArc(const FastStaContext& context, const FastStaNode& node) -> bool
{
  const auto model = context.liberty_cell_by_master.find(node.cellMaster());
  if (model == context.liberty_cell_by_master.end() || node.output_net_ids.size() != 1U) {
    return false;
  }
  const auto& net = context.nets.at(node.output_net_ids.front());
  for (const bool early : {true, false}) {
    const auto analysis = early ? 0U : 1U;
    const auto& timing = early ? node.side().clock_early_timing : node.side().clock_late_timing;
    for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto output = TransitionIndex(edge);
      bool found = false;
      for (std::size_t source = 0U; source < timing.size(); ++source) {
        const auto& point = timing.at(source).at(output);
        if (!point.valid) {
          continue;
        }
        const auto& driver = net.clockState().clock_driver_timing_by_state.at(analysis).at(source).at(output);
        if (!driver.valid || point.driver_arc_variant_index >= model->second.timing_arcs.size()) {
          return false;
        }
        const auto& arc = model->second.timing_arcs.at(point.driver_arc_variant_index);
        if (!characterizedLookup(arc.delay_tables, edge, point.driver_input_slew_ns, driver.ceff_pf)
            || !characterizedLookup(arc.slew_tables, edge, point.driver_input_slew_ns, driver.ceff_pf)) {
          return false;
        }
        found = true;
      }
      if (!found) {
        return false;
      }
    }
  }
  return true;
}

auto gateDelay(const FastStaLibertyCell& model, FastStaTransition input_edge, double slew, const FastStaNet& net, bool early,
               const FastStaCondition::PinValueLookup& condition) -> std::optional<double>
{
  std::optional<double> result;
  for (const auto& arc : model.timing_arcs) {
    const auto active = FastStaCondition::evaluate(arc.when, condition);
    if (active == FastStaLogicValue::kZero) {
      continue;
    }
    if (active != FastStaLogicValue::kOne || arc.positive_unate == arc.negative_unate || arc.edge_triggered) {
      return std::nullopt;
    }
    const auto edge = arc.negative_unate ? fast_sta::OppositeTransition(input_edge) : input_edge;
    if ((arc.rise_only && edge != FastStaTransition::kRise) || (arc.fall_only && edge != FastStaTransition::kFall)) {
      continue;
    }
    const auto& pi = net.driverPi(early ? 0U : 1U, TransitionIndex(edge));
    const double load = pi.near_cap_pf + pi.far_cap_pf;
    const auto delay = characterizedLookup(arc.delay_tables, edge, slew, load);
    const auto output_slew = characterizedLookup(arc.slew_tables, edge, slew, load);
    if (!delay || !output_slew) {
      return std::nullopt;
    }
    result = result ? (early ? std::min(*result, *delay) : std::max(*result, *delay)) : *delay;
  }
  return result;
}

auto skipUnconstrainedPrimaryInput(const FastStaContext& context, const FastStaTimingPoint& data, const FastStaNode* launch) -> bool;

auto composedGateChecks(const FastStaContext& context, const FastStaGateResizeTarget& target, FastStaNodeId clock_id, FastStaNodeId control_id,
                        FastStaNodeId output_id, std::vector<FastStaTimingRelationFact>& relations, const fast_sta::LogicAnalysis* analysis = nullptr) -> bool
{
  const auto& clock = context.nodes.at(clock_id);
  const auto& control = context.nodes.at(control_id);
  const auto& output = context.nodes.at(output_id);
  const auto unavailable = [&](std::string_view reason) {
    CTSLOG.info(Loc::current(), "Clock gate timing unavailable: output=", output.name(), ", control=", control.name(), ", reason=", reason);
    return false;
  };
  if (!target.combinational_active_clock_level || !target.combinational_active_control_level || output.output_net_ids.size() != 1U
      || control.domain != FastStaNodeDomain::kLogic) {
    return unavailable("control_binding");
  }
  const auto clock_model = FastStaLiberty::extractCellArc(*context.wrapper, output.cellMaster(), clock.portName(), output.portName());
  const auto control_model = FastStaLiberty::extractCellArc(*context.wrapper, output.cellMaster(), control.portName(), output.portName());
  if (!clock_model || !control_model) {
    return unavailable("liberty_arc");
  }
  const auto& net = context.nets.at(output.output_net_ids.front());
  if (!net.parasiticValid()) {
    return unavailable("output_parasitics");
  }
  const auto opening = *target.combinational_active_clock_level ? FastStaTransition::kRise : FastStaTransition::kFall;
  const auto other_cases = FastStaConstraints::caseLookup(context, output.instName());
  // The active pulse opens and closes at opposite clock transitions. Evaluate
  // both sensitized paths, and require the control to be stable both at the
  // inputs and at the characterized output threshold over that pulse.
  const auto clock_condition = [&](const std::string& port) -> std::optional<bool> {
    return port == control.portName() ? target.combinational_active_control_level : other_cases(port);
  };
  const auto control_condition
      = [&](const std::string& port) -> std::optional<bool> { return port == clock.portName() ? target.combinational_active_clock_level : other_cases(port); };
  std::size_t skipped_inputs = 0U;
  for (const bool setup : {true, false}) {
    const auto reference = setup ? opening : fast_sta::OppositeTransition(opening);
    const auto& clock_state = (setup ? clock.side().early_timing : clock.side().late_timing).at(TransitionIndex(reference));
    if (!clock_state.valid || clock_state.clockName().empty()) {
      return unavailable("clock_reference");
    }
    const auto clock_delay = gateDelay(*clock_model, reference, clock_state.slew_ns, net, setup, clock_condition);
    if (!clock_delay) {
      return unavailable("clock_arc_characterization");
    }
    const FastStaTimingCheck check{.data_node_id = FastStaPointIndexOf(control_id),
                                   .clock_node_id = FastStaPointIndexOf(clock_id),
                                   .kind = setup ? FastStaTimingCheckKind::kSetup : FastStaTimingCheckKind::kHold,
                                   .clock_transition = reference,
                                   .clock_gating = true};
    for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      FastStaTimingPoint scratch;
      const auto sources = analysis ? fast_sta::TimingSources(*analysis, control_id, TransitionIndex(edge), !setup, scratch)
                                    : context.logicTimingSources(control_id, !setup, TransitionIndex(edge), scratch);
      if (sources.empty()) {
        return unavailable("control_launch");
      }
      for (const auto& data : sources) {
        const auto* launch = data.launch_node_id < context.nodes.size() ? &context.nodes.at(data.launch_node_id) : nullptr;
        if (skipUnconstrainedPrimaryInput(context, data, launch)) {
          ++skipped_inputs;
          continue;
        }
        if (!data.valid || launch == nullptr || data.clockName().empty() || data.launch_clock_node_id >= context.nodes.size()) {
          CTSLOG.info(Loc::current(), "Clock gate control launch: output=", output.name(), ", control=", control.name(),
                      ", launch=", launch != nullptr ? launch->name() : "<unavailable>",
                      ", launch_clock=", data.clockName().empty() ? "<unavailable>" : data.clockName(), ", check=", setup ? "setup" : "hold",
                      ", edge=", edgeName(edge));
          return unavailable("control_reference");
        }
        if (FastStaEvents::rule(context, check, edge, data, clock_state).exempt)
          continue;
        const auto control_delay = gateDelay(*control_model, edge, data.slew_ns, net, !setup, control_condition);
        if (!control_delay) {
          return unavailable("control_arc_characterization");
        }
        const auto requirement = std::max(0.0, setup ? *control_delay - *clock_delay : *clock_delay - *control_delay);
        auto fact = FastStaEvents::relation(context, check, edge, data, clock_state, requirement, {});
        if (!fact || !std::isfinite(fact->slack_ns)) {
          return unavailable("gating_relation");
        }
        relations.push_back(std::move(*fact));
      }
    }
  }
  if (skipped_inputs > 0U) {
    CTSLOG.info(Loc::current(), "Clock gate control coverage: output=", output.name(), ", control=", control.name(),
                ", skipped_unconstrained_primary_input_count=", skipped_inputs);
  }
  return true;
}

auto skipUnconstrainedPrimaryInput(const FastStaContext& context, const FastStaTimingPoint& data, const FastStaNode* launch) -> bool
{
  if (!data.valid || launch == nullptr || !data.clockName().empty() || !launch->top_level || !launch->input) {
    return false;
  }
  if (launch->domain != FastStaNodeDomain::kLogic) {
    return false;
  }
  if (!context.constraints.input_delay_ports.contains(launch->name())) {
    return true;
  }
  bool matching_delay = false;
  for (const auto& delay : context.constraints.io_delays) {
    if (!delay.input || delay.port.name != launch->name()) {
      continue;
    }
    matching_delay = true;
    const auto* clock = FastStaConstraints::clock(context, delay.clock_name);
    if (clock == nullptr || !clock->is_virtual) {
      return false;
    }
  }
  return matching_delay;
}

[[maybe_unused]] auto composedGateChecks(const FastStaContext& context, const FastStaGateResizeTarget& target, FastStaNodeId clock, FastStaNodeId output,
                                         std::vector<FastStaTimingRelationFact>& relations) -> bool
{
  return !target.control_pins.empty() && std::ranges::all_of(target.control_pins, [&](const auto& pin) {
    const auto control = context.findNodeId(pin);
    return control < context.nodes.size() && context.nodes.at(control).incoming_net_id < context.nets.size()
           && composedGateChecks(context, target, clock, control, output, relations);
  });
}

[[maybe_unused]] auto addPulseFacts(const FastStaContext& context, const FastStaNode& node, FastStaGateResizeMeasurements& measurements) -> bool
{
  const auto duty = [&](FastStaTransition leading) -> bool {
    const auto trailing = fast_sta::OppositeTransition(leading);
    const auto index = TransitionIndex(leading);
    const auto other = TransitionIndex(trailing);
    const auto& start = node.side().late_timing.at(index);
    const auto& end = node.side().early_timing.at(other);
    if (!start.valid || !end.valid || start.clockName().empty() || start.clockName() != end.clockName()
        || start.launch_clock_transition == end.launch_clock_transition) {
      return false;
    }
    const auto period = FastStaConstraints::period(context, start.clockName());
    if (!(period > 0.0) || !std::isfinite(period)) {
      return false;
    }
    auto duration = FastStaConstraints::phase(context, end.clockName(), end.launch_clock_transition)
                    - FastStaConstraints::phase(context, start.clockName(), start.launch_clock_transition);
    if (duration <= 0.0) {
      duration += period;
    }
    duration += end.arrival_ns - start.arrival_ns;
    const auto margin = context.wrapper->queryClockResizePulseMargin(node.cellMaster(), node.portName(), leading == FastStaTransition::kRise, start.slew_ns,
                                                                     end.slew_ns, duration, period);
    if (!margin) {
      return false;
    }
    const auto key = node.name() + "|" + start.clockName() + "|" + edgeName(leading) + "|" + edgeName(start.launch_clock_transition);
    measurements.pulse_margin_ns.emplace(key, *margin);
    return true;
  };
  return duty(FastStaTransition::kRise) && duty(FastStaTransition::kFall);
}

template <typename Relation>
auto relationMatchesCoverage(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition, const FastStaTimingPoint& point,
                             const Relation& fact) -> bool
{
  const auto& launch_clock = [&]() -> const std::string& {
    if constexpr (std::is_same_v<Relation, FastStaStoredCheck>) {
      return fact.launchClock(context);
    } else {
      return fact.launch_clock_name;
    }
  }();
  return check.data_node_id == fact.capture_node_id && check.clock_node_id == fact.capture_clock_node_id && check.kind == fact.check
         && check.clock_gating == fact.clock_gating && check.asynchronous == fact.asynchronous && check.clock_transition == fact.reference_transition
         && transition == fact.data_transition && point.launch_node_id == fact.launch_node_id && point.launch_clock_node_id == fact.launch_clock_node_id
         && point.clockName() == launch_clock && point.launch_clock_transition == fact.launch_clock_transition;
}

template <typename Relation>
auto checkCoverage(const FastStaContext& context, const FastStaTimingCheck& check, std::span<const Relation* const> relations) -> bool
{
  const auto& capture = context.nodes.at(check.clock_node_id);
  const auto& data = context.nodes.at(check.data_node_id);
  if (capture.domain != FastStaNodeDomain::kClock) {
    return false;
  }
  const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
  const auto edge = TransitionIndex(check.clock_transition);
  const auto& reference = (setup ? capture.side().early_timing : capture.side().late_timing).at(edge);
  if (!reference.valid) {
    return false;
  }
  for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    const auto index = TransitionIndex(transition);
    FastStaTimingPoint scratch;
    const auto sources = context.logicTimingSources(check.data_node_id, !setup, index, scratch);
    if (sources.empty()) {
      return false;
    }
    std::size_t fallbacks = 0U;
    std::size_t conditional_extrema = 0U;
    for (const auto& point : sources) {
      if (FastStaEvents::rule(context, check, transition, point, reference).exempt)
        continue;
      const auto limit
          = FastStaLiberty::queryTimingCheck(*context.wrapper, data.cellMaster(), context.symbol(check.clock_port), context.symbol(check.data_port), check.kind,
                                             check.clock_transition, transition, reference.slew_ns, point.slew_ns, fallbacks, conditional_extrema,
                                             FastStaConstraints::caseLookup(context, data.instName()), check.asynchronous, true);
      if (!point.valid || point.clockName().empty() || (limit.status != FastStaCheckStatus::kMeasured && limit.status != FastStaCheckStatus::kInactive)) {
        return false;
      }
      if (limit.status == FastStaCheckStatus::kInactive) {
        continue;
      }
      if (std::ranges::none_of(relations,
                               [&](const auto* relation) -> bool { return relationMatchesCoverage(context, check, transition, point, *relation); })) {
        return false;
      }
    }
  }
  return true;
}

[[maybe_unused]] auto addElectricalFacts(const FastStaContext& context, const std::vector<bool>& incident_nets, FastStaGateResizeMeasurements& measurements)
    -> bool
{
  std::vector<bool> terminals(context.nodes.size());
  for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    if (!incident_nets.at(id)) {
      continue;
    }
    const auto cap = fast_sta::QueryCapStatus(context, id);
    const auto fanout = fast_sta::QueryFanoutStatus(context, id);
    if (!cap || !cap->constraint_available || !fanout || !fanout->constraint_available || !std::isfinite(cap->load_cap_pf)) {
      return false;
    }
    const auto& net = context.nets.at(id);
    const auto& driver = context.nodes.at(net.driver_node_id);
    const auto liberty_fanout = context.wrapper->queryLibertyFanoutLimit(driver.cellMaster(), driver.portName());
    const double cap_excess = cap->load_cap_pf - cap->max_cap_pf;
    measurements.electrical_excess.emplace(net.name() + "|cap", cap_excess);
    measurements.electrical_excess.emplace(net.name() + "|fanout", static_cast<double>(fanout->fanout) - fanout->max_fanout);
    if (liberty_fanout) {
      const auto external_load = context.wrapper->queryLibertyFanoutLoad({}, {});
      auto load = static_cast<double>(net.clockState().ignore_terminals.size()) * *external_load;
      for (const auto load_id : context.netLoads(net)) {
        const auto& load_pin = context.nodes.at(load_id);
        const auto weight = context.wrapper->queryLibertyFanoutLoad(load_pin.cellMaster(), load_pin.portName());
        if (!weight) {
          return false;
        }
        load += *weight;
      }
      measurements.electrical_excess.emplace(net.name() + "|liberty_fanout", load - *liberty_fanout);
    }
    terminals[net.driver_node_id] = true;
    for (const auto load : context.netLoads(net)) {
      terminals[load] = true;
    }
  }
  fast_sta::LibertyElectricalLookup lookup;
  for (FastStaNodeId id = 0U; id < terminals.size(); ++id) {
    if (!terminals[id]) {
      continue;
    }
    const auto& pin = context.nodes.at(id);
    if (pin.case_value || pin.clock_inactive) {
      continue;
    }
    const auto slew = fast_sta::QuerySlewStatus(context, id, &lookup, false);
    if (!slew || !std::ranges::all_of(slew->limit_available_by_edge, std::identity{})) {
      return false;
    }
    for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto index = TransitionIndex(edge);
      if (!slew->slew_by_edge_ns.at(index) || !std::isfinite(*slew->slew_by_edge_ns.at(index))) {
        return false;
      }
      measurements.electrical_excess.emplace(pin.name() + "|slew|" + edgeName(edge), *slew->slew_by_edge_ns.at(index) - slew->max_slew_by_edge_ns.at(index));
    }
  }
  return true;
}

}  // namespace

}  // namespace icts
