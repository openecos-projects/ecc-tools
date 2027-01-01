// SPDX-License-Identifier: MulanPSL-2.0
#include "FastSTAClockGateResizePrivate.hh"

namespace icts {

const auto measureClockGateResizeImpl = [](const FastStaContext* context, const FastStaGateResizeTarget& target,
                                           std::optional<double> bypass_skew_bound_ns) -> std::optional<FastStaGateResizeMeasurements> {
  using Clock = std::chrono::steady_clock;
  using Seconds = std::chrono::duration<double>;
  const auto start = Clock::now();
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
          || !simple_name(context->nodes[relation.launch_clock_node_id].name()) || !simple_name(context->nodes[relation.capture_clock_node_id].name())) {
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
};

auto FastSTA::measureClockGateResize(FastStaContextId context_id, const FastStaGateResizeTarget& target, std::optional<double> bypass_skew_bound_ns) const
    -> std::optional<FastStaGateResizeMeasurements>
{
  return measureClockGateResizeImpl(queryContext(context_id), target, bypass_skew_bound_ns);
}

}  // namespace icts

namespace icts {

namespace detail {

auto collectLocalGatingMargins(const FastStaContext& context, const FastStaGateResizeTarget& target, std::span<const FastStaTimingRelationFact> facts,
                               FastStaNodeId clock, FastStaNodeId output, std::span<const FastStaNodeId> controls, FastStaClockGateLocalMargins& result) -> void
{
  const auto& output_node = context.nodes.at(output);
  const bool output_is_changed = std::ranges::find(target.changed_instances, output_node.instName()) != target.changed_instances.end();
  const bool output_identity_matches = !target.output_pin.empty() && target.output_pin == output_node.name() && output_is_changed;
  const auto clock_name = context.nodes.at(clock).name();
  for (const auto& fact : facts) {
    if (!fact.clock_gating || fact.asynchronous || (fact.check != FastStaTimingCheckKind::kSetup && fact.check != FastStaTimingCheckKind::kHold)
        || !output_is_changed || fact.capture_clock_node_id != clock || fact.capture_node_id >= context.nodes.size() || !output_identity_matches
        || std::ranges::find(controls, fact.capture_node_id) == controls.end() || !std::isfinite(fact.slack_ns)) {
      continue;
    }
    const auto& capture_node = context.nodes.at(fact.capture_node_id);
    const auto capture_pin_name = fact.capture_pin_name.empty() ? capture_node.name() : fact.capture_pin_name;
    const bool control_identity_matches = std::ranges::find(target.control_pins, capture_pin_name) != target.control_pins.end();
    const bool clock_identity_matches = clock_name == target.clock_pin;
    const bool control_instance_matches = std::ranges::find(target.changed_instances, capture_node.instName()) != target.changed_instances.end();
    const bool belongs_to_gate = output_identity_matches && control_identity_matches && clock_identity_matches && control_instance_matches;
    if (!belongs_to_gate) {
      continue;
    }
    if (fact.check == FastStaTimingCheckKind::kSetup) {
      result.setup_slack_ns = result.setup_available ? std::min(result.setup_slack_ns, fact.slack_ns) : fact.slack_ns;
      result.setup_available = true;
    } else if (fact.check == FastStaTimingCheckKind::kHold) {
      result.hold_slack_ns = result.hold_available ? std::min(result.hold_slack_ns, fact.slack_ns) : fact.slack_ns;
      result.hold_available = true;
    }
  }
}

}  // namespace detail

auto FastSTA::applyLocalElectricalMargins(FastStaContextId context_id, std::string_view output_pin, FastStaClockGateLocalMargins& result) const -> void
{
  const auto* context = queryContext(context_id);
  if (context == nullptr) {
    return;
  }
  const auto output = context->findNodeId(std::string(output_pin));
  if (output >= context->nodes.size()) {
    return;
  }
  if (const auto status = querySlewStatus(context_id, output);
      status && status->constraint_available && std::isfinite(status->slew_ns) && std::isfinite(status->max_slew_ns)) {
    result.slew_margin_ns = status->max_slew_ns - status->slew_ns;
    result.slew_available = true;
  }
  const auto& node = context->nodes.at(output);
  if (node.output_net_ids.size() == 1U) {
    if (const auto status = queryCapStatus(context_id, node.output_net_ids.front());
        status && status->constraint_available && std::isfinite(status->load_cap_pf) && std::isfinite(status->max_cap_pf)) {
      result.cap_margin_pf = status->max_cap_pf - status->load_cap_pf;
      result.cap_available = true;
    }
  }
}

auto FastSTA::measureClockGateLocalMargins(FastStaContextId context_id, const FastStaGateResizeTarget& target) const -> FastStaClockGateLocalMargins
{
  FastStaClockGateLocalMargins result;
  const auto* context = queryContext(context_id);
  if (context == nullptr) {
    return result;
  }
  const auto clock = context->findNodeId(target.clock_pin);
  const auto output = context->findNodeId(target.output_pin);
  if (clock >= context->nodes.size() || output >= context->nodes.size()) {
    return result;
  }
  if (!target.changed_instances.empty()
      && std::ranges::find(target.changed_instances, context->nodes.at(output).instName()) == target.changed_instances.end()) {
    return result;
  }
  std::vector<FastStaNodeId> controls;
  for (const auto& pin : target.control_pins) {
    const auto id = context->findNodeId(pin);
    if (id < context->nodes.size()) {
      controls.push_back(id);
    }
  }
  std::vector<FastStaTimingRelationFact> local_relations;
  if (target.combinational_active_clock_level) {
    composedGateChecks(*context, target, clock, output, local_relations);
    detail::collectLocalGatingMargins(*context, target, local_relations, clock, output, controls, result);
  } else if (context->stored_checks.empty()) {
    detail::collectLocalGatingMargins(*context, target, context->timing_relations, clock, output, controls, result);
  } else {
    const auto facts = context->materializeTimingRelations();
    detail::collectLocalGatingMargins(*context, target, facts, clock, output, controls, result);
  }
  FastStaGateResizeMeasurements pulse;
  if (context->nodes.at(output).domain == FastStaNodeDomain::kClock && addPulseFacts(*context, context->nodes.at(output), pulse)) {
    for (const auto& [identity, margin] : pulse.pulse_margin_ns) {
      if (identity.starts_with(target.output_pin + "|") && std::isfinite(margin)) {
        result.pulse_margin_ns = result.pulse_available ? std::min(result.pulse_margin_ns, margin) : margin;
        result.pulse_available = true;
      }
    }
  }
  applyLocalElectricalMargins(context_id, target.output_pin, result);
  return result;
}

}  // namespace icts
