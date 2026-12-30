// SPDX-License-Identifier: MulanPSL-2.0
#include "FastSTAClockGateResizePrivate.hh"

namespace icts {

auto FastSTA::collectGateControls(const FastStaContext& context, const fast_sta::LogicAnalysis& result, std::vector<FastStaTimingRelationFact>& composed)
    -> bool
{
  for (const auto& [in, outputs] : context.clock_cell_output_by_input) {
    for (const auto out : outputs) {
      if (out >= context.nodes.size()) {
        continue;
      }
      const auto& cell = context.nodes[out];
      if (cell.clock_inactive || cell.clock_edge_triggered || cell.instName().empty())
        continue;
      const auto& clock = context.nodes[in];
      const auto control = context.wrapper->queryCombinationalClockGate(cell.cellMaster(), clock.portName(), cell.portName());
      if (!control)
        continue;
      const auto id = context.findNodeId(cell.instName() + "/" + control->control_port);
      if (id >= context.nodes.size() || context.nodes[id].domain != FastStaNodeDomain::kLogic || context.nodes[id].case_value)
        continue;
      FastStaGateResizeTarget target{clock.name(), cell.name(), {context.nodes[id].name()}, control->active_clock_level, control->active_control_level, {}};
      if (!composedGateChecks(context, target, in, id, out, composed, &result)) {
        return false;
      }
    }
  }
  return true;
}

auto FastSTA::validateReceipts(const FastStaContext& context, const Design& design) -> bool
{
  const auto& edits = design.preexisting_clock_edits();
  std::unordered_set<std::string> members;
  for (const auto& receipt : edits.gate_resizes) {
    if (std::ranges::find(receipt.resized_instances, receipt.gate) == receipt.resized_instances.end())
      return false;
    for (const auto& name : receipt.resized_instances) {
      if (!members.insert(name).second || !edits.inst_edits.contains(name))
        return false;
      const auto& edit = edits.inst_edits.at(name);
      const auto* inst = design.findInst(name);
      if (!inst || inst->get_cell_master() != edit.new_master || inst->get_orientation() != edit.new_orientation || inst->get_location() != edit.new_location)
        return false;
      FastStaGateResizeMeasurements pulse;
      for (const auto& port : {edit.resize_input, edit.resize_output}) {
        const auto id = context.findNodeId(name + "/" + port);
        if (id >= context.nodes.size() || context.nodes[id].cellMaster() != edit.new_master || !addPulseFacts(context, context.nodes[id], pulse))
          return false;
      }
      if (std::ranges::any_of(pulse.pulse_margin_ns, [](const auto& item) { return !std::isfinite(item.second) || item.second < 0.0; }))
        return false;
    }
  }
  return std::ranges::all_of(edits.inst_edits, [&](const auto& item) { return item.second.resize_input.empty() || members.contains(item.first); });
}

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
    const double crpr_ns = FastStaEvents::crpr(context, launch.clock, check.launch_clock, check.launch_edge, launch.edge, check.capture, check.capture_clock,
                                               check.capture_edge, check.reference_edge, check.setup);
    const double skew = (check.setup ? 1.0 : -1.0) * (from.arrival_ns - to.arrival_ns) - crpr_ns;
    if (skew > check.allowed_ns) {
      CTSLOG.info(Loc::current(), "Clock gate bypass skew witness: launch=", output.name(), ", capture=", capture.name(), ", skew_ns=", skew,
                  ", limit_ns=", check.allowed_ns);
      return true;
    }
  }
  return false;
}

}  // namespace icts
