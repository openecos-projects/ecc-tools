// SPDX-License-Identifier: MulanPSL-2.0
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
#include "FastSTAContextQueries.hh"
#include "FastSTADmpCeff.hh"
#include "FastSTAElectrical.hh"
#include "FastSTAEvents.hh"
#include "FastSTATimingLookup.hh"
#include "Logger.hh"
#include "io/Wrapper.hh"
#include "liberty/FastSTALiberty.hh"

namespace icts {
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

auto validatesResizedClockArc(const FastStaContext& context, const FastStaNode& node) -> bool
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

auto composedGateChecks(const FastStaContext& context, const FastStaGateResizeTarget& target, FastStaNodeId clock_id, FastStaNodeId control_id,
                        FastStaNodeId output_id, std::vector<FastStaTimingRelationFact>& relations) -> bool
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
      const auto sources = context.logicTimingSources(control_id, !setup, TransitionIndex(edge), scratch);
      if (sources.empty()) {
        return unavailable("control_launch");
      }
      for (const auto& data : sources) {
        const auto* launch = data.launch_node_id < context.nodes.size() ? &context.nodes.at(data.launch_node_id) : nullptr;
        if (data.valid && data.clockName().empty() && launch != nullptr && launch->top_level && launch->input && launch->domain == FastStaNodeDomain::kLogic
            && !context.constraints.input_delay_ports.contains(launch->name())) {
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

auto composedGateChecks(const FastStaContext& context, const FastStaGateResizeTarget& target, FastStaNodeId clock, FastStaNodeId output,
                        std::vector<FastStaTimingRelationFact>& relations) -> bool
{
  return !target.control_pins.empty() && std::ranges::all_of(target.control_pins, [&](const auto& pin) {
    const auto control = context.findNodeId(pin);
    return control < context.nodes.size() && context.nodes.at(control).incoming_net_id < context.nets.size()
           && composedGateChecks(context, target, clock, control, output, relations);
  });
}

auto addPulseFacts(const FastStaContext& context, const FastStaNode& node, FastStaGateResizeMeasurements& measurements) -> bool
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
      if (std::ranges::none_of(relations, [&](const auto* relation) -> bool {
            const auto& fact = *relation;
            const auto& launch_clock = [&]() -> const std::string& {
              if constexpr (std::is_same_v<Relation, FastStaStoredCheck>) {
                return fact.launchClock(context);
              } else {
                return fact.launch_clock_name;
              }
            }();
            return check.data_node_id == fact.capture_node_id && check.clock_node_id == fact.capture_clock_node_id && check.kind == fact.check
                   && check.clock_gating == fact.clock_gating && check.asynchronous == fact.asynchronous && check.clock_transition == fact.reference_transition
                   && transition == fact.data_transition && point.launch_node_id == fact.launch_node_id && point.clockName() == launch_clock
                   && point.launch_clock_transition == fact.launch_clock_transition;
          })) {
        return false;
      }
    }
  }
  return true;
}

auto addElectricalFacts(const FastStaContext& context, const std::vector<bool>& incident_nets, FastStaGateResizeMeasurements& measurements) -> bool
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

auto FastSTA::clockGateResizeCanImprove(FastStaContextId context_id, const FastStaGateResizeTarget& target, const std::string& master) const -> bool
{
  const auto* context = queryContext(context_id);
  if (context == nullptr || !context->clock_timing_valid || !context->electrical_limits) {
    return true;
  }
  const auto input_id = context->findNodeId(target.clock_pin);
  const auto output_id = context->findNodeId(target.output_pin);
  if (input_id >= context->nodes.size() || output_id >= context->nodes.size()) {
    return true;
  }
  const auto& input = context->nodes[input_id];
  const auto& output = context->nodes[output_id];
  if (output.output_net_ids.size() != 1U) {
    return true;
  }
  const auto net_id = output.output_net_ids.front();
  const auto old_cap = fast_sta::QueryCapStatus(*context, net_id);
  if (!old_cap || !old_cap->constraint_available || old_cap->violated) {
    // The baseline itself has to pass its electrical checks.
    return false;
  }
  FastStaLibertyCell before;
  FastStaLibertyCell after;
  if (!fast_sta::ResolveClockArcCell(*context, output.instName(), output.cellMaster(), input.portName(), output.portName(), before)
      || !fast_sta::ResolveClockArcCell(*context, output.instName(), master, input.portName(), output.portName(), after) || before.timing_arcs.size() != 1U
      || after.timing_arcs.size() != 1U) {
    return true;
  }
  const auto input_waveform = [](const auto& model) {
    return std::tie(model.library_name, model.input_threshold_rise, model.input_threshold_fall, model.slew_lower_threshold_rise,
                    model.slew_lower_threshold_fall, model.slew_upper_threshold_rise, model.slew_upper_threshold_fall, model.slew_derate_from_library);
  };
  if (input_waveform(before) != input_waveform(after) || before.timing_arc.negative_unate != after.timing_arc.negative_unate) {
    return true;
  }
  const auto& net = context->nets[net_id];
  auto electrical = context->wrapper->queryLibertyElectricalPin(master, output.portName());
  electrical.max_cap_pf = TighterElectricalLimit(electrical.max_cap_pf, UsableElectricalLimit(after.output_cap_limit_pf));
  bool possible_cap_gain = true;
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    const auto limit = context->electrical_limits->resolve(SdcElectricalRule::kCapacitance, {target.output_pin, master, output.portName(), false}, electrical,
                                                           output.side().clock_name, true, edge, context->configured_max_cap_pf, context->sdc_max_cap_pf);
    // Receiver limits can only further tighten the candidate's driver limit.
    if (limit.value && *limit.value <= old_cap->max_cap_pf) {
      possible_cap_gain = false;
    }
  }
  bool possible_delay_gain = false;
  for (const bool early : {true, false}) {
    const auto& matrix = early ? input.side().clock_early_timing : input.side().clock_late_timing;
    const auto& old_output = early ? output.side().clock_early_timing : output.side().clock_late_timing;
    for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto out = TransitionIndex(edge);
      const auto in = after.timing_arc.negative_unate ? 1U - out : out;
      const auto& pi = net.driverPi(early ? 0U : 1U, out);
      for (std::size_t source = 0U; source < matrix.size(); ++source) {
        const auto& point = matrix.at(source).at(in);
        if (!point.valid) {
          continue;
        }
        const auto& prior = old_output.at(source).at(out);
        if (!prior.valid || prior.stage_input_node_id != input_id || prior.clock != point.clock) {
          return true;
        }
        const auto response = FastStaDmpCeff::calcDriverTiming(after, after.timing_arc, pi, edge, point.slew_ns);
        if (!response.valid || !characterizedLookup(after.timing_arc.delay_tables, edge, point.slew_ns, response.ceff_pf)
            || !characterizedLookup(after.timing_arc.slew_tables, edge, point.slew_ns, response.ceff_pf)) {
          return false;
        }
        possible_delay_gain |= point.arrival_ns + response.gate_delay_ns < prior.arrival_ns;
      }
    }
  }
  return possible_cap_gain || possible_delay_gain;
}

auto FastSTA::clockGateResizeResponse(FastStaContextId context_id, const FastStaGateResizeTarget& target, const std::string& master) const
    -> std::optional<std::array<double, 3U>>
{
  const auto* context = queryContext(context_id);
  if (context == nullptr || !context->clock_timing_valid) {
    return std::nullopt;
  }
  const auto input_id = context->findNodeId(target.clock_pin);
  const auto output_id = context->findNodeId(target.output_pin);
  if (input_id >= context->nodes.size() || output_id >= context->nodes.size()) {
    return std::nullopt;
  }
  const auto& input = context->nodes[input_id];
  const auto& output = context->nodes[output_id];
  if (output.output_net_ids.size() != 1U) {
    return std::nullopt;
  }
  FastStaLibertyCell model;
  if (!fast_sta::ResolveClockArcCell(*context, output.instName(), master, input.portName(), output.portName(), model)) {
    return std::nullopt;
  }
  const auto& net = context->nets[output.output_net_ids.front()];
  const auto condition = FastStaConstraints::caseLookup(*context, output.instName());
  std::array<double, 3U> result{0.0, 0.0, model.input_cap_pf};
  for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    const auto out = TransitionIndex(edge);
    std::optional<double> delay;
    std::optional<double> slew;
    for (const auto& arc : model.timing_arcs) {
      if (FastStaCondition::evaluate(arc.when, condition) == FastStaLogicValue::kZero || arc.positive_unate == arc.negative_unate || arc.edge_triggered
          || (arc.rise_only && out != 0U) || (arc.fall_only && out == 0U)) {
        continue;
      }
      const auto in = arc.negative_unate ? 1U - out : out;
      const auto& point = input.side().late_timing.at(in);
      if (!point.valid) {
        continue;
      }
      const auto response = FastStaDmpCeff::calcDriverTiming(model, arc, net.driverPi(1U, out), edge, point.slew_ns);
      if (!response.valid) {
        continue;
      }
      delay = std::max(delay.value_or(response.gate_delay_ns), response.gate_delay_ns);
      slew = std::max(slew.value_or(response.driver_slew_ns), response.driver_slew_ns);
    }
    if (!delay || !slew) {
      return std::nullopt;
    }
    result[0] = std::max(result[0], *delay);
    result[1] = std::max(result[1], *slew);
  }
  return result;
}

auto FastSTA::hasCombinationalClockGateTiming(FastStaContextId context_id, const FastStaGateResizeTarget& target) const -> bool
{
  const auto* context = queryContext(context_id);
  if (context == nullptr || context->wrapper == nullptr || !context->timing_valid || !context->clock_timing_valid || !context->logic_tags_valid) {
    return false;
  }
  const auto clock = context->findNodeId(target.clock_pin);
  const auto output = context->findNodeId(target.output_pin);
  std::vector<FastStaTimingRelationFact> relations;
  return clock < context->nodes.size() && output < context->nodes.size() && composedGateChecks(*context, target, clock, output, relations);
}

auto FastSTA::gateTrialFailsPulseChecks(const FastStaContext& context, std::span<const FastStaNodeId> clock_nodes,
                                        const FastStaGateResizeMeasurements& baseline, std::span<const std::string> resized_instances) -> bool
{
  if (context.wrapper == nullptr || resized_instances.empty()) {
    return false;
  }
  std::vector<bool> reached(context.nodes.size());
  std::vector<FastStaNodeId> pending;
  const auto visit = [&](FastStaNodeId id) {
    if (id < reached.size() && !reached[id] && context.nodes[id].domain == FastStaNodeDomain::kClock) {
      reached[id] = true;
      pending.push_back(id);
    }
  };
  for (const auto id : clock_nodes) {
    const auto& node = context.nodes[id];
    if (std::ranges::find(resized_instances, node.instName()) != resized_instances.end()) {
      visit(id);
      if (node.incoming_net_id < context.nets.size()) {
        visit(context.nets[node.incoming_net_id].driver_node_id);
      }
    }
  }

  // This walk is a subset of the complete measurement's dependency walk.
  // A missing or new pulse key on a reached pin already rules out acceptance.
  std::unordered_multimap<FastStaNodeId, FastStaNodeId> cell_outputs;
  for (const auto& [output, arcs] : context.clock_cell_inputs_by_output) {
    for (const auto& arc : arcs) {
      cell_outputs.emplace(arc.input_node_id, output);
    }
  }
  FastStaGateResizeMeasurements pulse;
  for (std::size_t i = 0U; i < pending.size(); ++i) {
    const auto id = pending[i];
    const auto& node = context.nodes[id];
    if (!node.clock_inactive) {
      pulse.pulse_margin_ns.clear();
      if (!addPulseFacts(context, node, pulse) || std::ranges::any_of(pulse.pulse_margin_ns, [&](const auto& entry) {
            return entry.second < 0.0 || !baseline.pulse_margin_ns.contains(entry.first);
          })) {
        return true;
      }
    }
    const auto [first, last] = cell_outputs.equal_range(id);
    for (auto next = first; next != last; ++next) {
      visit(next->second);
    }
    for (const auto net_id : node.output_net_ids) {
      const auto& net = context.nets[net_id];
      if (net.driver_node_id == id) {
        std::ranges::for_each(context.netLoads(net), visit);
      }
    }
  }
  return false;
}

auto FastSTA::gateBypassFailsSkewChecks(const FastStaContext& context, std::span<const FastStaGateResizeMeasurements::SkewWitness> witnesses) -> bool
{
  if (witnesses.empty()) {
    return false;
  }
  // Resolve each sequential output's only possible launch clock input and
  // cell edge. Multiple launch arcs may share that same clock waveform.
  struct Launch
  {
    FastStaNodeId clock = kInvalidFastStaNodeId;
    FastStaTransition edge{};
    bool ambiguous = false;
  };
  std::vector<Launch> launches(context.input_node_count);
  for (const auto& arc : context.logicGraph().launches) {
    if (arc.output_node_id >= launches.size() || arc.clock_node_id >= context.nodes.size()) {
      continue;
    }
    auto& launch = launches[arc.output_node_id];
    if (launch.clock == kInvalidFastStaNodeId) {
      launch.clock = arc.clock_node_id;
      launch.edge = arc.clock_transition;
    } else {
      launch.ambiguous |= launch.clock != arc.clock_node_id || launch.edge != arc.clock_transition;
    }
  }
  const auto matches = [](const FastStaTimingPoint& point, const std::string& clock, FastStaTransition edge) {
    return point.valid && point.clockName() == clock && point.launch_clock_transition == edge;
  };
  for (const auto& check : witnesses) {
    if (check.launch >= launches.size() || check.capture >= launches.size()) {
      continue;
    }
    const auto& launch = launches[check.launch];
    const auto& output = context.nodes[check.launch];
    const auto& capture = context.nodes[check.capture];
    if (launch.clock == kInvalidFastStaNodeId || launch.ambiguous || output.top_level || output.domain != FastStaNodeDomain::kLogic
        || capture.domain != FastStaNodeDomain::kClock) {
      continue;
    }
    const auto& source = context.nodes[launch.clock];
    if (source.domain != FastStaNodeDomain::kClock || source.clock_inactive || capture.clock_inactive) {
      continue;
    }
    const auto& from = (check.setup ? source.side().late_timing : source.side().early_timing).at(TransitionIndex(launch.edge));
    const auto& to = (check.setup ? capture.side().early_timing : capture.side().late_timing).at(TransitionIndex(check.reference_edge));
    if (!matches(from, check.launch_clock, check.launch_edge) || !matches(to, check.capture_clock, check.capture_edge)) {
      continue;
    }
    // Signal propagation can change which paths survive. The full check
    // requires this identity to survive, and for any path with the identity
    // these two clock waveforms determine its adverse skew.
    const double skew = (check.setup ? 1.0 : -1.0) * (from.arrival_ns - to.arrival_ns);
    if (skew > check.allowed_ns) {
      CTSLOG.info(Loc::current(), "Clock gate bypass skew witness: launch=", output.name(), ", capture=", capture.name(), ", skew_ns=", skew,
                  ", limit_ns=", check.allowed_ns);
      return true;
    }
  }
  return false;
}

auto FastSTA::measureClockGateResize(FastStaContextId context_id, const FastStaGateResizeTarget& target, std::optional<double> bypass_skew_bound_ns) const
    -> std::optional<FastStaGateResizeMeasurements>
{
  using Clock = std::chrono::steady_clock;
  using Seconds = std::chrono::duration<double>;
  const auto start = Clock::now();
  const auto* context = queryContext(context_id);
  const auto unavailable = [&](std::string_view reason) -> std::optional<FastStaGateResizeMeasurements> {
    CTSLOG.info(Loc::current(), "Clock gate measurement unavailable: output=", target.output_pin, ", reason=", reason);
    return std::nullopt;
  };
  if (context == nullptr || context->wrapper == nullptr || !context->timing_valid || !context->clock_timing_valid || !context->logic_tags_valid
      || context->timing_summary.skipped_launch_arc_count > 0U || target.control_pins.empty() || target.changed_instances.empty()) {
    return unavailable("incomplete_timing_context");
  }
  const auto lookup = [&](const std::string& name) -> FastStaNodeId { return context->findNodeId(name); };
  const auto clock = lookup(target.clock_pin);
  const auto output = lookup(target.output_pin);
  if (clock >= context->nodes.size() || output >= context->nodes.size()) {
    return std::nullopt;
  }
  std::vector<FastStaTimingRelationFact> composed;
  if (target.combinational_active_clock_level && !composedGateChecks(*context, target, clock, output, composed)) {
    return std::nullopt;
  }
  if (!target.combinational_active_clock_level) {
    for (const auto& pin : target.control_pins) {
      const auto control = lookup(pin);
      if (control >= context->nodes.size() || context->nodes.at(control).incoming_net_id >= context->nets.size()) {
        return unavailable("missing_control_net");
      }
      if (context->nodes.at(control).case_value) {
        continue;
      }
      for (const auto kind : {FastStaTimingCheckKind::kSetup, FastStaTimingCheckKind::kHold}) {
        for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
          const auto covered = [&](const auto& fact) -> bool {
            return fact.clock_gating && !fact.asynchronous && fact.check == kind && fact.capture_clock_node_id == clock && fact.capture_node_id == control
                   && fact.data_transition == edge && fact.launch_clock_node_id < context->nodes.size();
          };
          if (context->stored_checks.empty() ? std::ranges::none_of(context->timing_relations, covered)
                                             : std::ranges::none_of(context->stored_checks, covered)) {
            return std::nullopt;
          }
        }
      }
    }
  }

  const auto gating_done = Clock::now();
  std::vector<bool> changed_nets(context->nets.size(), false);
  std::vector<bool> affected(context->nodes.size(), false);
  std::vector<std::size_t> offsets(context->nodes.size() + 1U);
  std::queue<FastStaNodeId> queue;
  const auto visit = [&](FastStaNodeId id) -> void {
    if (id < affected.size() && !affected.at(id)) {
      affected.at(id) = true;
      queue.push(id);
    }
  };
  std::vector<bool> instance_covered(target.changed_instances.size(), false);
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    const auto& node = context->nodes.at(id);
    const auto changed = std::ranges::find(target.changed_instances, node.instName());
    if (changed == target.changed_instances.end()) {
      continue;
    }
    instance_covered[changed - target.changed_instances.begin()] = true;
    if (node.kind == FastStaNodeKind::kBufferOutput && node.domain == FastStaNodeDomain::kClock && !validatesResizedClockArc(*context, node)) {
      return unavailable("changed_clock_arc_characterization");
    }
    visit(id);
    if (node.incoming_net_id < changed_nets.size()) {
      changed_nets.at(node.incoming_net_id) = true;
    }
    for (const auto net : node.output_net_ids) {
      changed_nets.at(net) = true;
    }
  }
  if (std::ranges::find(instance_covered, false) != instance_covered.end()) {
    return unavailable("missing_changed_instance");
  }
  const auto visit_edges = [&](const auto& add) {
    for (const auto& net : context->nets) {
      if (net.driver_node_id >= context->nodes.size()) {
        continue;
      }
      for (const auto receiver : context->netLoads(net)) {
        add(net.driver_node_id, receiver);
      }
    }
    for (const auto& [id, arcs] : context->clock_cell_inputs_by_output) {
      for (const auto& arc : arcs) {
        add(arc.input_node_id, id);
      }
    }
    for (const auto& arc : context->logicGraph().arcs) {
      add(arc.from_node_id, arc.to_node_id);
    }
    for (const auto& launch : context->logicGraph().launches) {
      add(launch.clock_node_id, launch.output_node_id);
    }
  };
  visit_edges([&](auto from, auto) { ++offsets.at(from + 1U); });
  std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
  std::vector<FastStaPointIndex> successors(offsets.back());
  // Consume each bucket from its end, then move the resulting starts into place.
  visit_edges([&](auto from, auto to) { successors.at(--offsets.at(from + 1U)) = FastStaPointIndexOf(to); });
  std::shift_left(offsets.begin(), offsets.end(), 1);
  offsets.back() = successors.size();
  for (FastStaNetId id = 0U; id < context->nets.size(); ++id) {
    if (changed_nets[id]) {
      visit(context->nets[id].driver_node_id);
    }
  }
  auto measured_nets = changed_nets;
  while (!queue.empty()) {
    const auto id = queue.front();
    queue.pop();
    for (const auto next : std::span(successors).subspan(offsets[id], offsets[id + 1U] - offsets[id])) {
      visit(next);
    }
    for (const auto net : context->nodes.at(id).output_net_ids) {
      measured_nets.at(net) = true;
    }
  }
  decltype(offsets){}.swap(offsets);
  decltype(successors){}.swap(successors);

  const auto reachability_done = Clock::now();
  FastStaGateResizeMeasurements result;
  if (!addElectricalFacts(*context, measured_nets, result)) {
    return unavailable("electrical_coverage");
  }
  const auto electrical_done = Clock::now();
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    const auto& node = context->nodes.at(id);
    if (affected.at(id) && node.domain == FastStaNodeDomain::kClock && !node.clock_inactive && !addPulseFacts(*context, node, result)) {
      return unavailable("pulse_coverage");
    }
  }
  const auto pulse_done = Clock::now();
  const auto verify_coverage = [&]<typename Relation>(const std::vector<Relation>& relations) {
    const auto& checks = context->logicGraph().checks;
    const auto needs_coverage = [&](const FastStaTimingCheck& check) {
      const auto& capture = context->nodes.at(check.clock_node_id);
      const auto& data = context->nodes.at(check.data_node_id);
      return (affected.at(check.clock_node_id) || affected.at(check.data_node_id)) && !capture.clock_inactive && !data.case_value;
    };
    std::vector<bool> required(context->nodes.size());
    for (const auto& check : checks) {
      if (needs_coverage(check)) {
        required.at(check.data_node_id) = true;
      }
    }
    std::vector<std::size_t> endpoints(context->nodes.size() + 1U);
    for (const auto& relation : relations) {
      if (relation.capture_node_id < required.size() && required[relation.capture_node_id]) {
        ++endpoints[relation.capture_node_id + 1U];
      }
    }
    std::partial_sum(endpoints.begin(), endpoints.end(), endpoints.begin());
    std::vector<const Relation*> by_endpoint(endpoints.back());
    for (const auto& relation : relations) {
      if (relation.capture_node_id < required.size() && required[relation.capture_node_id]) {
        by_endpoint[--endpoints[relation.capture_node_id + 1U]] = &relation;
      }
    }
    std::shift_left(endpoints.begin(), endpoints.end(), 1);
    endpoints.back() = by_endpoint.size();
    (void) context->wrapper->queryLibertyRevision();
    const auto workers = static_cast<int>(context->worker_count);
    bool complete = true;
    std::exception_ptr error;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && checks.size() > 1024U) reduction(&& : complete)
    for (std::ptrdiff_t index = 0; index < std::ssize(checks); ++index) {
      if (!complete) {
        continue;
      }
      try {
        const auto& check = checks[index];
        if (needs_coverage(check)) {
          const auto id = check.data_node_id;
          const auto matches = std::span<const Relation* const>(by_endpoint).subspan(endpoints[id], endpoints[id + 1U] - endpoints[id]);
          complete = checkCoverage(*context, check, matches);
        }
      } catch (...) {
#pragma omp critical(icts_gate_check_coverage_failure)
        if (!error) {
          error = std::current_exception();
        }
        complete = false;
      }
    }
    if (error) {
      std::rethrow_exception(error);
    }
    return complete;
  };
  if (!(context->stored_checks.empty() ? verify_coverage(context->timing_relations) : verify_coverage(context->stored_checks))) {
    return unavailable("path_coverage");
  }
  const auto coverage_done = Clock::now();
  const auto record_relation = [&](const auto& fact, const std::string& identity, auto hint) {
    if (!std::isfinite(fact.slack_ns) || !std::isfinite(fact.adverse_clock_skew_ns)) {
      return false;
    }
    if (fact.clock_gating && fact.capture_clock_node_id == clock && fact.slack_ns < 0.0) {
      CTSLOG.info(Loc::current(), "Clock gate timing violation: output=", target.output_pin, ", launch=", context->nodes.at(fact.launch_node_id).name(),
                  ", control=", context->nodes.at(fact.capture_node_id).name(), ", check=", fact.check == FastStaTimingCheckKind::kHold ? "hold" : "setup",
                  ", slack_ns=", fact.slack_ns);
      return false;
    }
    const auto entry = result.relations.try_emplace(
        hint, identity, FastStaGateResizeMeasurements::Relation{fact.slack_ns, fact.adverse_clock_skew_ns, fact.check == FastStaTimingCheckKind::kHold});
    entry->second.slack_ns = std::min(entry->second.slack_ns, fact.slack_ns);
    entry->second.directed_skew_ns = std::max(entry->second.directed_skew_ns, fact.adverse_clock_skew_ns);
    if (fact.clock_gating && fact.capture_clock_node_id == clock && fact.check == FastStaTimingCheckKind::kHold) {
      const auto [hold_entry, hold_inserted] = result.hold_slack_ns.emplace(identity, fact.slack_ns);
      if (!hold_inserted) {
        hold_entry->second = std::min(hold_entry->second, fact.slack_ns);
      }
    }
    return true;
  };
  // Both resident publications are ordered by relation identity.
  const auto record_fact = [&](const auto& fact) { return record_relation(fact, fact.relation_id, result.relations.end()); };
  const bool valid_relations = context->stored_checks.empty() ? std::ranges::all_of(context->timing_relations, record_fact)
                                                              : std::ranges::all_of(context->stored_checks, [&](const auto& fact) {
                                                                  return record_relation(fact, fact.identity(*context), result.relations.end());
                                                                });
  if (!valid_relations || !std::ranges::all_of(composed, record_fact)) {
    return unavailable("invalid_path_or_negative_gating_slack");
  }
  if (bypass_skew_bound_ns) {
    result.bypass_skew_witnesses.reserve(context->stored_checks.size());
    const auto simple_name = [](const auto& name) { return name.find('|') == std::string::npos; };
    for (const auto& relation : context->stored_checks) {
      if (relation.clock_gating || relation.launch_node_id >= context->input_node_count || relation.capture_node_id >= context->input_node_count
          || relation.capture_clock_node_id >= context->input_node_count || relation.launch_clock_node_id >= context->input_node_count
          || !simple_name(relation.launchClock(*context)) || !simple_name(relation.captureClock(*context))
          || !simple_name(context->nodes[relation.launch_node_id].name()) || !simple_name(context->nodes[relation.capture_node_id].name())
          || !simple_name(context->nodes[relation.capture_clock_node_id].name())) {
        continue;
      }
      result.bypass_skew_witnesses.push_back({relation.launch_node_id, relation.capture_clock_node_id, relation.launchClock(*context),
                                              relation.captureClock(*context), relation.launch_clock_transition, relation.capture_clock_transition,
                                              relation.reference_transition, relation.check == FastStaTimingCheckKind::kSetup,
                                              std::max(relation.adverse_clock_skew_ns, *bypass_skew_bound_ns)});
    }
  }
  CTSLOG.info(Loc::current(), "Clock gate measurement work: output=", target.output_pin, ", instances=", target.changed_instances.size(),
              ", gating_s=", Seconds(gating_done - start).count(), ", reachability_s=", Seconds(reachability_done - gating_done).count(),
              ", electrical_s=", Seconds(electrical_done - reachability_done).count(), ", pulse_s=", Seconds(pulse_done - electrical_done).count(),
              ", coverage_s=", Seconds(coverage_done - pulse_done).count(), ", relation_s=", Seconds(Clock::now() - coverage_done).count());
  const auto& node = context->nodes.at(output);
  if (node.output_net_ids.size() != 1U) {
    return std::nullopt;
  }
  const auto& driver_net = context->nets.at(node.output_net_ids.front());
  const auto cap = result.electrical_excess.find(driver_net.name() + "|cap");
  if (cap == result.electrical_excess.end()) {
    return std::nullopt;
  }
  result.gate_load_cap_excess_pf = cap->second;
  for (const bool early : {true, false}) {
    for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto& point = (early ? node.side().early_timing : node.side().late_timing).at(TransitionIndex(edge));
      if (!point.valid || !std::isfinite(point.arrival_ns) || point.clockName().empty()) {
        return std::nullopt;
      }
      const auto key = std::string(early ? "early|" : "late|") + edgeName(edge) + "|" + point.clockName() + "|" + edgeName(point.launch_clock_transition);
      result.arrival_ns.emplace(key, point.arrival_ns);
    }
  }
  return result;
}

}  // namespace icts
