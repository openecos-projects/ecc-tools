// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <queue>
#include <ranges>
#include <set>
#include <span>
#include <string>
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
  if (table == tables.end() || !table->valid() || !std::isfinite(slew) || !std::isfinite(load) || slew < 0.0 || load < 0.0) {
    return std::nullopt;
  }
  for (const auto& axis : table->axes) {
    const auto x = axis.kind == FastStaLibertyAxisKind::kInputSlew ? slew : load;
    if ((axis.kind != FastStaLibertyAxisKind::kInputSlew && axis.kind != FastStaLibertyAxisKind::kOutputLoad) || x < axis.values.front()
        || x > axis.values.back()) {
      return std::nullopt;
    }
  }
  const auto value = table->lookup(slew, load);
  return value && std::isfinite(*value) ? value : std::nullopt;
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
  if (!target.combinational_active_clock_level || !target.combinational_active_control_level || output.output_net_ids.size() != 1U
      || control.domain != FastStaNodeDomain::kLogic) {
    return false;
  }
  const auto clock_model = FastStaLiberty::extractCellArc(*context.wrapper, output.cellMaster(), clock.portName(), output.portName());
  const auto control_model = FastStaLiberty::extractCellArc(*context.wrapper, output.cellMaster(), control.portName(), output.portName());
  if (!clock_model || !control_model) {
    return false;
  }
  const auto& net = context.nets.at(output.output_net_ids.front());
  if (!net.parasiticValid()) {
    return false;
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
  for (const bool setup : {true, false}) {
    const auto reference = setup ? opening : fast_sta::OppositeTransition(opening);
    const auto& clock_state = (setup ? clock.side().early_timing : clock.side().late_timing).at(TransitionIndex(reference));
    if (!clock_state.valid || clock_state.clockName().empty()) {
      return false;
    }
    const auto clock_delay = gateDelay(*clock_model, reference, clock_state.slew_ns, net, setup, clock_condition);
    if (!clock_delay) {
      return false;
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
        return false;
      }
      for (const auto& data : sources) {
        if (!data.valid || data.clockName().empty() || data.launch_clock_node_id >= context.nodes.size()) {
          return false;
        }
        const auto control_delay = gateDelay(*control_model, edge, data.slew_ns, net, !setup, control_condition);
        if (!control_delay) {
          return false;
        }
        const auto requirement = std::max(0.0, setup ? *control_delay - *clock_delay : *clock_delay - *control_delay);
        auto fact = FastStaEvents::relation(context, check, edge, data, clock_state, requirement, {});
        if (!fact || !std::isfinite(fact->slack_ns)) {
          return false;
        }
        relations.push_back(std::move(*fact));
      }
    }
  }
  return true;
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

auto checkCoverage(const FastStaContext& context, const FastStaTimingCheck& check, std::span<const FastStaTimingRelationFact* const> relations) -> bool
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
            return check.data_node_id == fact.capture_node_id && check.clock_node_id == fact.capture_clock_node_id && check.kind == fact.check
                   && check.clock_gating == fact.clock_gating && check.asynchronous == fact.asynchronous && check.clock_transition == fact.reference_transition
                   && transition == fact.data_transition && point.launch_node_id == fact.launch_node_id && point.clockName() == fact.launch_clock_name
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
  std::set<FastStaNodeId> terminals;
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
    if (cap->violated) {
      return false;
    }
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
    terminals.insert(net.driver_node_id);
    terminals.insert(context.netLoads(net).begin(), context.netLoads(net).end());
  }
  for (const auto id : terminals) {
    const auto& pin = context.nodes.at(id);
    if (pin.case_value || pin.clock_inactive) {
      continue;
    }
    const auto slew = fast_sta::QuerySlewStatus(context, id);
    if (!slew || slew->violated || !std::ranges::all_of(slew->limit_available_by_edge, std::identity{})) {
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

auto FastSTA::measureClockGateResize(FastStaContextId context_id, const FastStaGateResizeTarget& target) const -> std::optional<FastStaGateResizeMeasurements>
{
  const auto* context = queryContext(context_id);
  if (context == nullptr || context->wrapper == nullptr || !context->timing_valid || !context->clock_timing_valid || !context->logic_tags_valid
      || context->timing_summary.skipped_launch_arc_count > 0U || target.control_pins.empty() || target.changed_instances.empty()) {
    return std::nullopt;
  }
  const auto lookup = [&](const std::string& name) -> FastStaNodeId { return context->findNodeId(name); };
  const auto clock = lookup(target.clock_pin);
  const auto output = lookup(target.output_pin);
  if (clock >= context->nodes.size() || output >= context->nodes.size()) {
    return std::nullopt;
  }
  const auto expanded = context->stored_checks.empty() ? std::vector<FastStaTimingRelationFact>{} : context->materializeTimingRelations();
  const auto& relations = context->stored_checks.empty() ? context->timing_relations : expanded;
  std::vector<FastStaTimingRelationFact> composed;
  for (const auto& pin : target.control_pins) {
    const auto control = lookup(pin);
    if (control >= context->nodes.size() || context->nodes.at(control).incoming_net_id >= context->nets.size()) {
      return std::nullopt;
    }
    if (target.combinational_active_clock_level) {
      if (!composedGateChecks(*context, target, clock, control, output, composed)) {
        return std::nullopt;
      }
      continue;
    }
    if (context->nodes.at(control).case_value) {
      continue;
    }
    for (const auto kind : {FastStaTimingCheckKind::kSetup, FastStaTimingCheckKind::kHold}) {
      for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
        if (std::ranges::none_of(relations, [&](const auto& fact) -> bool {
              return fact.clock_gating && !fact.asynchronous && fact.check == kind && fact.capture_clock_node_id == clock && fact.capture_node_id == control
                     && fact.data_transition == edge && fact.launch_clock_node_id < context->nodes.size();
            })) {
          return std::nullopt;
        }
      }
    }
  }

  std::vector<bool> changed_nets(context->nets.size(), false);
  std::vector<bool> affected(context->nodes.size(), false);
  std::vector<std::vector<FastStaNodeId>> successors(context->nodes.size());
  std::queue<FastStaNodeId> queue;
  const auto visit = [&](FastStaNodeId id) -> void {
    if (id < affected.size() && !affected.at(id)) {
      affected.at(id) = true;
      queue.push(id);
    }
  };
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    const auto& node = context->nodes.at(id);
    if (std::ranges::find(target.changed_instances, node.instName()) == target.changed_instances.end()) {
      continue;
    }
    if (node.kind == FastStaNodeKind::kBufferOutput && node.domain == FastStaNodeDomain::kClock && !validatesResizedClockArc(*context, node)) {
      return std::nullopt;
    }
    visit(id);
    if (node.incoming_net_id < changed_nets.size()) {
      changed_nets.at(node.incoming_net_id) = true;
    }
    for (const auto net : node.output_net_ids) {
      changed_nets.at(net) = true;
    }
  }
  for (FastStaNetId id = 0U; id < context->nets.size(); ++id) {
    const auto& net = context->nets.at(id);
    if (net.driver_node_id >= successors.size()) {
      continue;
    }
    auto& next = successors.at(net.driver_node_id);
    next.insert(next.end(), context->netLoads(net).begin(), context->netLoads(net).end());
    if (changed_nets.at(id)) {
      visit(net.driver_node_id);
    }
  }
  for (const auto& [id, arcs] : context->clock_cell_inputs_by_output) {
    for (const auto& arc : arcs) {
      successors.at(arc.input_node_id).push_back(id);
    }
  }
  for (const auto& arc : context->logicGraph().arcs) {
    successors.at(arc.from_node_id).push_back(arc.to_node_id);
  }
  for (const auto& launch : context->logicGraph().launches) {
    successors.at(launch.clock_node_id).push_back(launch.output_node_id);
  }
  auto measured_nets = changed_nets;
  while (!queue.empty()) {
    const auto id = queue.front();
    queue.pop();
    for (const auto next : successors.at(id)) {
      visit(next);
    }
    for (const auto net : context->nodes.at(id).output_net_ids) {
      measured_nets.at(net) = true;
    }
  }

  FastStaGateResizeMeasurements result;
  if (!addElectricalFacts(*context, measured_nets, result)) {
    return std::nullopt;
  }
  for (FastStaNodeId id = 0U; id < context->nodes.size(); ++id) {
    const auto& node = context->nodes.at(id);
    if (affected.at(id) && node.domain == FastStaNodeDomain::kClock && !node.clock_inactive && !addPulseFacts(*context, node, result)) {
      return std::nullopt;
    }
  }
  std::vector<std::vector<const FastStaTimingRelationFact*>> relations_by_endpoint(context->nodes.size());
  for (const auto& relation : relations) {
    if (relation.capture_node_id < relations_by_endpoint.size()) {
      relations_by_endpoint.at(relation.capture_node_id).push_back(&relation);
    }
  }
  for (const auto& check : context->logicGraph().checks) {
    const auto& capture = context->nodes.at(check.clock_node_id);
    const auto& data = context->nodes.at(check.data_node_id);
    if ((!affected.at(check.clock_node_id) && !affected.at(check.data_node_id)) || capture.clock_inactive || data.case_value) {
      continue;
    }
    if (!checkCoverage(*context, check, relations_by_endpoint.at(check.data_node_id))) {
      return std::nullopt;
    }
  }
  const auto& composed_relations = std::as_const(composed);
  for (const auto* facts : {&relations, &composed_relations}) {
    for (const auto& fact : *facts) {
      if (!std::isfinite(fact.slack_ns) || !std::isfinite(fact.adverse_clock_skew_ns)
          || (fact.clock_gating && fact.capture_clock_node_id == clock && fact.slack_ns < 0.0)) {
        return std::nullopt;
      }
      const auto [entry, inserted] = result.slack_ns.emplace(fact.relation_id, fact.slack_ns);
      if (!inserted) {
        entry->second = std::min(entry->second, fact.slack_ns);
      }
      if (fact.check == FastStaTimingCheckKind::kHold) {
        const auto [hold_entry, hold_inserted] = result.hold_slack_ns.emplace(fact.relation_id, fact.slack_ns);
        if (!hold_inserted) {
          hold_entry->second = std::min(hold_entry->second, fact.slack_ns);
        }
      }
      const auto [skew, new_relation] = result.directed_skew_ns.emplace(fact.relation_id, fact.adverse_clock_skew_ns);
      if (!new_relation) {
        skew->second = std::max(skew->second, fact.adverse_clock_skew_ns);
      }
    }
  }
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
