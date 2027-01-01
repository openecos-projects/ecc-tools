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
// SPDX-License-Identifier: MulanPSL-2.0
#include <cctype>

#include "FastSTAClockGateResizePrivate.hh"

namespace icts {

auto FastSTA::queryCapStatus(FastStaContextId context_id, std::string_view net_name) const -> std::optional<FastStaCapStatus>
{
  std::scoped_lock lock(_context_query_mutex);
  const auto* context = queryContext(context_id);
  if (context == nullptr) {
    return std::nullopt;
  }
  const auto net_id = context->findNetId(std::string(net_name));
  return net_id < context->nets.size() ? fast_sta::QueryCapStatus(*context, net_id) : std::nullopt;
}

auto FastSTA::querySlewStatus(FastStaContextId context_id, std::string_view pin_name) const -> std::optional<FastStaSlewStatus>
{
  std::scoped_lock lock(_context_query_mutex);
  const auto* context = queryContext(context_id);
  if (context == nullptr) {
    return std::nullopt;
  }
  const auto node_id = context->findNodeId(std::string(pin_name));
  return node_id < context->nodes.size() ? fast_sta::QuerySlewStatus(*context, node_id) : std::nullopt;
}

namespace {
constexpr std::uint64_t kRelationSeed = 1469598103934665603ULL;
constexpr std::uint64_t kRelationMultiplier = 1099511628211ULL;

// Explicit timing graphs append their pins after the clock overlay. The
// same pin can therefore have different indices in cold and splice builds.
// Live graphs already have stable resident indices across transactions.
auto pinOrder(const FastStaContext& context, const FastStaGateResizeTarget& target) -> std::vector<FastStaNodeId>
{
  if (context.live_pins)
    return {};
  // Rank only timing endpoints. An inserted or bypassed repeater must
  // not renumber unrelated capture witnesses.
  std::map<std::string, FastStaNodeId> pins;
  const auto include = [&](FastStaNodeId id) -> void {
    if (id < context.nodes.size())
      pins.emplace(context.nodes[id].name(), id);
  };
  include(context.findNodeId(target.clock_pin));
  for (const auto& control : target.control_pins)
    include(context.findNodeId(control));
  for (const auto& launch : context.logicGraph().launches) {
    include(launch.output_node_id);
    include(launch.clock_node_id);
  }
  for (const auto& check : context.logicGraph().checks) {
    include(check.data_node_id);
    include(check.clock_node_id);
  }
  for (const auto& delay : context.constraints.io_delays)
    include(context.findNodeId(delay.port.name));
  std::vector<FastStaNodeId> order(context.nodes.size(), kInvalidFastStaNodeId);
  std::size_t slot = 0;
  for (const auto& [name, id] : pins)
    order[id] = slot++;
  return order;
}

}  // namespace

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
  // A gate resize changes the enable/test input loading as well as the clock
  // output driver. Include every control-pin net in the same electrical
  // certification so an upsized ICG cannot hide an enable-pin slew or cap
  // regression behind an otherwise legal clock output.
  for (const auto& pin : target.control_pins) {
    const auto control = context->findNodeId(pin);
    if (control >= context->nodes.size() || context->nodes.at(control).incoming_net_id >= changed_nets.size()) {
      return unavailable("missing_control_net");
    }
    changed_nets.at(context->nodes.at(control).incoming_net_id) = true;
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
  const auto order = pinOrder(*context, target);
  const auto pin = [&](FastStaNodeId id) -> FastStaNodeId { return id < order.size() ? order[id] : id; };
  result.relations.reserve(context->stored_checks.size() + context->timing_relations.size() + composed.size());
  const auto identity_hash = [](std::string_view identity) -> std::uint64_t {
    std::uint64_t hash = kRelationSeed;
    for (const auto byte : identity) {
      hash ^= static_cast<unsigned char>(byte);
      hash *= kRelationMultiplier;
    }
    return hash;
  };
  const auto relation_key = [&](const FastStaTimingRelationFact& fact) -> FastStaGateResizeMeasurements::RelationKey {
    return {.launch_node_id = pin(fact.launch_node_id),
            .capture_node_id = pin(fact.capture_node_id),
            .launch_clock_node_id = pin(fact.launch_clock_node_id),
            .capture_clock_node_id = pin(fact.capture_clock_node_id),
            .check = fact.check,
            .data_transition = fact.data_transition,
            .launch_clock_transition = fact.launch_clock_transition,
            .capture_clock_transition = fact.capture_clock_transition,
            .reference_transition = fact.reference_transition,
            .clock_gating = fact.clock_gating,
            .asynchronous = fact.asynchronous,
            .output_delay = fact.output_delay,
            .identity_hash = identity_hash(fact.relation_id)};
  };
  const auto stored_relation_key = [&](const FastStaStoredCheck& fact) -> FastStaGateResizeMeasurements::RelationKey {
    std::uint64_t hash = kRelationSeed;
    const auto mix = [&](std::uint64_t value) -> void {
      hash ^= value;
      hash *= kRelationMultiplier;
    };
    mix(fact.launch_node_id);
    mix(fact.capture_node_id);
    mix(fact.launch_clock_node_id);
    mix(fact.capture_clock_node_id);
    mix(fact.clocks);
    mix(static_cast<std::uint8_t>(fact.check));
    mix(static_cast<std::uint8_t>(fact.data_transition));
    mix(static_cast<std::uint8_t>(fact.launch_clock_transition));
    mix(static_cast<std::uint8_t>(fact.capture_clock_transition));
    mix(static_cast<std::uint8_t>(fact.reference_transition));
    mix(fact.clock_gating);
    mix(fact.asynchronous);
    mix(fact.output_delay);
    return {.launch_node_id = pin(fact.launch_node_id),
            .capture_node_id = pin(fact.capture_node_id),
            .launch_clock_node_id = pin(fact.launch_clock_node_id),
            .capture_clock_node_id = pin(fact.capture_clock_node_id),
            .check = fact.check,
            .data_transition = fact.data_transition,
            .launch_clock_transition = fact.launch_clock_transition,
            .capture_clock_transition = fact.capture_clock_transition,
            .reference_transition = fact.reference_transition,
            .clock_gating = fact.clock_gating,
            .asynchronous = fact.asynchronous,
            .output_delay = fact.output_delay,
            .identity_hash = hash};
  };
  const auto record_relation = [&](const auto& fact, const FastStaGateResizeMeasurements::RelationKey& key, std::string_view identity) -> bool {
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
        key, FastStaGateResizeMeasurements::Relation{fact.slack_ns, fact.adverse_clock_skew_ns, fact.check == FastStaTimingCheckKind::kHold});
    entry.first->second.slack_ns = std::min(entry.first->second.slack_ns, fact.slack_ns);
    entry.first->second.directed_skew_ns = std::max(entry.first->second.directed_skew_ns, fact.adverse_clock_skew_ns);
    if (fact.clock_gating && fact.capture_clock_node_id == clock && fact.check == FastStaTimingCheckKind::kHold) {
      const auto [hold_entry, hold_inserted] = result.hold_slack_ns.emplace(identity, fact.slack_ns);
      if (!hold_inserted) {
        hold_entry->second = std::min(hold_entry->second, fact.slack_ns);
      }
    }
    return true;
  };
  // Both resident publications are ordered by relation identity.
  const auto record_fact = [&](const auto& fact) -> bool { return record_relation(fact, relation_key(fact), fact.relation_id); };
  const auto record_stored = [&](const auto& fact) -> bool {
    if (!order.empty())
      return record_fact(fact.materialize(*context));
    const auto key = stored_relation_key(fact);
    const auto identity
        = fact.clock_gating && fact.capture_clock_node_id == clock && fact.check == FastStaTimingCheckKind::kHold ? fact.identity(*context) : std::string{};
    return record_relation(fact, key, identity);
  };
  const bool valid_relations = context->stored_checks.empty() ? std::ranges::all_of(context->timing_relations, record_fact)
                                                              : std::ranges::all_of(context->stored_checks, record_stored);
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

namespace {
auto isStaticConstantControlPin(const FastStaContext& context, FastStaNodeId control) -> bool
{
  if (control >= context.nodes.size() || context.nodes.at(control).case_value.has_value()) {
    return true;
  }
  const auto incoming = context.nodes.at(control).incoming_net_id;
  if (incoming >= context.nets.size()) {
    return false;
  }
  const auto driver = context.nets.at(incoming).driver_node_id;
  if (driver >= context.nodes.size()) {
    return false;
  }
  std::string function;
  for (const auto ch : context.nodes.at(driver).logicFunction()) {
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      function.push_back(ch);
    }
  }
  if (function != "0" && function != "1" && function != "1'b0" && function != "1'b1" && function != "1'h0" && function != "1'h1") {
    return false;
  }
  return std::ranges::none_of(context.logicGraph().arcs, [&](const auto& arc) -> bool { return arc.to_node_id == driver; });
}

auto findNodeByName(const FastStaContext& context, std::string_view name) -> FastStaNodeId
{
  auto id = context.findNodeId(std::string(name));
  if (id < context.nodes.size()) {
    return id;
  }
  const auto found = std::ranges::find_if(context.nodes, [&](const auto& node) -> bool { return node.name() == name; });
  return found == context.nodes.end() ? kInvalidFastStaNodeId : static_cast<FastStaNodeId>(found - context.nodes.begin());
}

}  // namespace
auto collectLocalGatingMargins(const FastStaContext& context, const FastStaGateResizeTarget& target, std::span<const FastStaTimingRelationFact> facts,
                               FastStaNodeId clock, FastStaNodeId output, std::span<const FastStaNodeId> controls, FastStaClockGateLocalMargins& result) -> void
{
  (void) output;
  result.setup_available = false;
  result.hold_available = false;
  result.setup_slack_ns = 0.0;
  result.hold_slack_ns = 0.0;
  if (target.control_pins.empty()) {
    return;
  }
  std::vector<FastStaNodeId> target_controls;
  target_controls.reserve(target.control_pins.size());
  for (const auto& pin : target.control_pins) {
    const auto id = findNodeByName(context, pin);
    if (id >= context.nodes.size() || std::ranges::find(controls, id) == controls.end()) {
      return;
    }
    target_controls.push_back(id);
  }
  std::vector<FastStaNodeId> active_controls;
  active_controls.reserve(target_controls.size());
  for (const auto id : target_controls) {
    if (!isStaticConstantControlPin(context, id)) {
      active_controls.push_back(id);
    }
  }
  if (active_controls.empty()) {
    return;
  }
  std::vector<bool> has_setup(active_controls.size(), false);
  std::vector<bool> has_hold(active_controls.size(), false);
  for (const auto& fact : facts) {
    if (!fact.clock_gating || fact.asynchronous || (fact.check != FastStaTimingCheckKind::kSetup && fact.check != FastStaTimingCheckKind::kHold)
        || fact.capture_clock_node_id != clock || fact.capture_node_id >= context.nodes.size() || !std::isfinite(fact.slack_ns)) {
      continue;
    }
    const auto active = std::ranges::find(active_controls, fact.capture_node_id);
    if (active == active_controls.end()) {
      continue;
    }
    const auto index = static_cast<std::size_t>(active - active_controls.begin());
    if (fact.check == FastStaTimingCheckKind::kSetup) {
      result.setup_slack_ns = has_setup[index] ? std::min(result.setup_slack_ns, fact.slack_ns) : fact.slack_ns;
      has_setup[index] = true;
    } else if (fact.check == FastStaTimingCheckKind::kHold) {
      result.hold_slack_ns = has_hold[index] ? std::min(result.hold_slack_ns, fact.slack_ns) : fact.slack_ns;
      has_hold[index] = true;
    }
  }
  result.setup_available = std::ranges::all_of(has_setup, [](bool value) -> bool { return value; });
  result.hold_available = std::ranges::all_of(has_hold, [](bool value) -> bool { return value; });
  if (!result.setup_available) {
    result.setup_slack_ns = 0.0;
  }
  if (!result.hold_available) {
    result.hold_slack_ns = 0.0;
  }
}

namespace {
void measureLocalCap(const FastSTA& sta, FastStaContextId context_id, const FastStaContext* context, FastStaNodeId output,
                     const FastStaGateResizeTarget& target, FastStaClockGateLocalMargins& result)
{
  bool cap_ok = true;
  bool any_cap = false;
  double min_cap_margin = 0.0;
  const auto measure_net = [&](FastStaNetId net_id) -> void {
    if (const auto status = sta.queryCapStatus(context_id, net_id);
        status && status->constraint_available && std::isfinite(status->load_cap_pf) && std::isfinite(status->max_cap_pf)) {
      const double margin = status->max_cap_pf - status->load_cap_pf;
      min_cap_margin = any_cap ? std::min(min_cap_margin, margin) : margin;
      any_cap = true;
    } else {
      cap_ok = false;
    }
  };
  const auto& output_node = context->nodes.at(output);
  if (output_node.output_net_ids.size() == 1U) {
    measure_net(output_node.output_net_ids.front());
  } else {
    cap_ok = false;
  }
  for (const auto& pin : target.control_pins) {
    const auto control = detail::findNodeByName(*context, pin);
    if (control < context->nodes.size() && !detail::isStaticConstantControlPin(*context, control)) {
      const auto incoming = context->nodes.at(control).incoming_net_id;
      if (incoming < context->nets.size()) {
        measure_net(incoming);
      } else {
        cap_ok = false;
      }
    } else if (control >= context->nodes.size()) {
      cap_ok = false;
    }
  }
  result.cap_available = cap_ok && any_cap;
  result.cap_margin_pf = result.cap_available ? min_cap_margin : 0.0;
}
}  // namespace
}  // namespace detail

auto FastSTA::applyLocalElectricalMargins(FastStaContextId context_id, const FastStaGateResizeTarget& target, FastStaClockGateLocalMargins& result) const
    -> void
{
  const auto* context = queryContext(context_id);
  if (context == nullptr) {
    return;
  }
  const auto output = detail::findNodeByName(*context, target.output_pin);
  if (output >= context->nodes.size()) {
    return;
  }
  bool slew_ok = true;
  bool any_slew = false;
  double min_slew_margin = 0.0;
  const auto measure_pin = [&](FastStaNodeId id) -> void {
    if (const auto status = querySlewStatus(context_id, id);
        status && status->constraint_available && std::isfinite(status->slew_ns) && std::isfinite(status->max_slew_ns)) {
      const double margin = status->max_slew_ns - status->slew_ns;
      min_slew_margin = any_slew ? std::min(min_slew_margin, margin) : margin;
      any_slew = true;
    } else {
      slew_ok = false;
    }
  };
  measure_pin(output);
  for (const auto& pin : target.control_pins) {
    const auto control = detail::findNodeByName(*context, pin);
    if (control < context->nodes.size() && !detail::isStaticConstantControlPin(*context, control)) {
      measure_pin(control);
    } else if (control >= context->nodes.size()) {
      slew_ok = false;
    }
  }
  result.slew_available = slew_ok && any_slew;
  result.slew_margin_ns = result.slew_available ? min_slew_margin : 0.0;
  detail::measureLocalCap(*this, context_id, context, output, target, result);
}

auto FastSTA::measureClockGateLocalMargins(FastStaContextId context_id, const FastStaGateResizeTarget& target) const -> FastStaClockGateLocalMargins
{
  FastStaClockGateLocalMargins result;
  const auto* context = queryContext(context_id);
  if (context == nullptr) {
    return result;
  }
  const auto clock = detail::findNodeByName(*context, target.clock_pin);
  const auto output = detail::findNodeByName(*context, target.output_pin);
  if (clock >= context->nodes.size() || output >= context->nodes.size()) {
    return result;
  }
  if (!target.changed_instances.empty()
      && std::ranges::find(target.changed_instances, context->nodes.at(output).instName()) == target.changed_instances.end()) {
    return result;
  }
  std::vector<FastStaNodeId> controls;
  for (const auto& pin : target.control_pins) {
    const auto id = detail::findNodeByName(*context, pin);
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
  applyLocalElectricalMargins(context_id, target, result);
  return result;
}

}  // namespace icts
