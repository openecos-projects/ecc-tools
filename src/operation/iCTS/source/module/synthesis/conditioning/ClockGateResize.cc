// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#include "ClockGateResize.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "monitor/Monitor.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/realization/BufferInsertion.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "synthesis/realization/ClockNetlistOps.hh"
#include "utility/Utility.hh"

namespace icts {
namespace {
constexpr std::size_t kMaxPreCp2EvaluatedGates = 128U;
constexpr double kMaxPreCp2WallSeconds = 150.0;

// Approximate load by fanout, then wire span, before any trial timing or cloning.
auto gatePriority(const ClockPropagationArc& arc) -> detail::GatePriority
{
  detail::GatePriority priority{arc.inst->get_name(), 0U, 0};
  const auto* net = arc.output_pin ? arc.output_pin->get_net() : nullptr;
  if (!net) {
    return priority;
  }
  const auto origin = arc.output_pin->get_location();
  int xmin = origin.get_x(), xmax = xmin, ymin = origin.get_y(), ymax = ymin;
  for (const auto* pin : net->get_loads()) {
    if (!pin)
      continue;
    ++priority.fanout;
    const auto point = pin->get_location();
    xmin = std::min(xmin, point.get_x());
    xmax = std::max(xmax, point.get_x());
    ymin = std::min(ymin, point.get_y());
    ymax = std::max(ymax, point.get_y());
  }
  priority.hpwl_dbu = static_cast<std::int64_t>(xmax) - xmin + ymax - ymin;
  return priority;
}

using ResizeMasterCache = std::map<std::tuple<std::string, std::string, std::string>, std::vector<std::string>>;

auto collectMember(const Design& design, const Wrapper& wrapper, const ClockPropagationArc& arc, bool gate, std::map<std::string_view, std::size_t>& rejections)
    -> std::optional<PreexistingInstEdit>
{
  const auto* inst = arc.inst;
  const auto action = gate ? InstEditAction::kResizeClockGate : InstEditAction::kResize;
  if (inst == nullptr || arc.input_pin == nullptr || arc.output_pin == nullptr || arc.origin != ClockPropagationOrigin::kTracedInput
      || design.preexisting_clock_edits().inst_edits.contains(inst->get_name()) || inst->get_placement_status() != PlacementStatus::kPlaced
      || !JudgeInstEdit(
              *inst, action,
              {.constraints_unresolved = !design.edit_constraints_resolved(),
               .locked_connection = wrapper.hasPreexistingRoutedInstConnection(inst->get_name()) || wrapper.hasNonPgSpecialNetConnection(inst->get_name())})
              .allowed) {
    ++rejections["edit_authority"];
    return std::nullopt;
  }
  const auto orientation = wrapper.queryInstOrientation(inst->get_name());
  if (!orientation || (inst->get_orientation() && inst->get_orientation() != orientation)) {
    ++rejections["orientation"];
    return std::nullopt;
  }
  PreexistingInstEdit edit{.inst_name = inst->get_name(),
                           .original_master = inst->get_cell_master(),
                           .new_master = inst->get_cell_master(),
                           .original_location = inst->get_location(),
                           .new_location = inst->get_location(),
                           .original_orientation = orientation,
                           .new_orientation = orientation,
                           .resize_input = arc.input_pin->get_name(),
                           .resize_output = arc.output_pin->get_name()};
  if (!wrapper.captureClockResizePinBindings(edit)) {
    ++rejections["pin_bindings"];
    return std::nullopt;
  }
  const auto active_pin = [&](const std::string& port) -> bool {
    const auto found = edit.resize_pin_bindings.find(port);
    return found != edit.resize_pin_bindings.end() && wrapper.countClockNetDrivers(found->second.net) == 1U;
  };
  if (!active_pin(edit.resize_input) || !active_pin(edit.resize_output)
      || std::ranges::any_of(edit.resize_pin_bindings, [&](const auto& entry) -> bool { return design.dont_touch_nets().contains(entry.second.net); })) {
    ++rejections["locked_or_ambiguous_net"];
    return std::nullopt;
  }
  return edit;
}

auto preservesUpstreamLoad(const Wrapper& wrapper, const PreexistingInstEdit& edit) -> bool
{
  const auto old_master = wrapper.queryCellMasterGeometry(edit.original_master);
  const auto new_master = wrapper.queryCellMasterGeometry(edit.new_master);
  const auto before = old_master && edit.original_orientation ? old_master->oriented(*edit.original_orientation) : std::nullopt;
  const auto after = new_master && edit.new_orientation ? new_master->oriented(*edit.new_orientation) : std::nullopt;
  if (!before || !after || !before->signal_pin_offsets.contains(edit.resize_input) || !after->signal_pin_offsets.contains(edit.resize_input)) {
    return false;
  }
  const auto old_location = edit.original_location + before->signal_pin_offsets.at(edit.resize_input);
  const auto new_location = edit.new_location + after->signal_pin_offsets.at(edit.resize_input);
  if (old_location != new_location) {
    return false;
  }
  const auto old_metal = wrapper.queryClockPinAccess(edit.inst_name, edit.original_master, edit.resize_input, old_location, edit.original_orientation);
  const auto new_metal = wrapper.queryClockPinAccess(edit.inst_name, edit.new_master, edit.resize_input, new_location, edit.new_orientation);
  const auto shape
      = [](const ClockWirePinMetal& metal) { return std::tie(metal.layer_id, metal.rect.xmin, metal.rect.ymin, metal.rect.xmax, metal.rect.ymax); };
  if (!old_metal || !new_metal || !std::ranges::equal(*old_metal, *new_metal, {}, shape, shape)) {
    return false;
  }
  Inst old_cell(edit.inst_name, edit.original_master, InstType::kUnknown, edit.original_location);
  Inst new_cell(edit.inst_name, edit.new_master, InstType::kUnknown, edit.new_location);
  const Pin old_pin(edit.resize_input, PinType::kIn, edit.original_location, &old_cell);
  const Pin new_pin(edit.resize_input, PinType::kIn, edit.new_location, &new_cell);
  for (const bool early : {true, false}) {
    for (const auto edge : {WrapperTimingTransition::kRise, WrapperTimingTransition::kFall}) {
      const auto old_cap = wrapper.queryPinCapacitance(&old_pin, early, edge);
      const auto new_cap = wrapper.queryPinCapacitance(&new_pin, early, edge);
      if (!old_cap || !new_cap || *old_cap != *new_cap) {
        return false;
      }
    }
  }
  return true;
}

auto preservesOutputGeometry(const Wrapper& wrapper, const PreexistingInstEdit& edit) -> bool
{
  const auto original = wrapper.queryCellMasterGeometry(edit.original_master);
  const auto replacement = wrapper.queryCellMasterGeometry(edit.new_master);
  const auto before = original && edit.original_orientation ? original->oriented(*edit.original_orientation) : std::nullopt;
  const auto after = replacement && edit.new_orientation ? replacement->oriented(*edit.new_orientation) : std::nullopt;
  if (!before || !after || !before->signal_pin_offsets.contains(edit.resize_output) || !after->signal_pin_offsets.contains(edit.resize_output)) {
    return false;
  }
  const auto from = edit.original_location + before->signal_pin_offsets.at(edit.resize_output);
  const auto to = edit.new_location + after->signal_pin_offsets.at(edit.resize_output);
  if (from != to) {
    return false;
  }
  const auto old_metal = wrapper.queryClockPinAccess(edit.inst_name, edit.original_master, edit.resize_output, from, edit.original_orientation);
  const auto new_metal = wrapper.queryClockPinAccess(edit.inst_name, edit.new_master, edit.resize_output, to, edit.new_orientation);
  const auto shape
      = [](const ClockWirePinMetal& metal) { return std::tie(metal.layer_id, metal.rect.xmin, metal.rect.ymin, metal.rect.xmax, metal.rect.ymax); };
  return old_metal && new_metal && std::ranges::equal(*old_metal, *new_metal, {}, shape, shape);
}

template <typename Map, typename Predicate>
auto noRegression(const Map& before, const Map& after, const Predicate& valid, std::span<const std::string> retired = {}) -> bool
{
  auto found = after.begin();
  for (const auto& [key, value] : before) {
    if constexpr (std::is_same_v<typename Map::key_type, std::string>) {
      if (std::ranges::any_of(retired, [&](const auto& prefix) -> bool { return key.starts_with(prefix); })) {
        continue;
      }
    }
    if (found == after.end() || found->first != key || !valid(value, found->second)) {
      return false;
    }
    ++found;
  }
  return found == after.end();
}

struct GateTimingChecks
{
  bool electrical;
  bool pulse;
  bool hold;
  bool setup;
  bool skew;
  bool arrival;

  auto passed() const -> bool { return electrical && pulse && hold && setup && skew && arrival; }
};

auto compareGateTiming(const FastStaGateResizeMeasurements& before, const FastStaGateResizeMeasurements& after, double skew_bound_ns,
                       std::span<const std::string> retired = {}) -> GateTimingChecks
{
  GateTimingChecks checks{
      .electrical = noRegression(
          before.electrical_excess, after.electrical_excess, [](double, double to) { return to <= 0.0; }, retired),
      .pulse = noRegression(
          before.pulse_margin_ns, after.pulse_margin_ns, [](double from, double to) { return from >= 0.0 && to >= 0.0; }, retired),
      .hold = true,
      .setup = true,
      .skew = true,
      .arrival = noRegression(before.arrival_ns, after.arrival_ns, [](double from, double to) { return to <= from; }),
  };
  using Relation = FastStaGateResizeMeasurements::Relation;
  constexpr double epsilon_ns = 1e-10;
  const auto compare = [&](const Relation& from, const Relation& to, bool gate_hold) {
    const double floor = std::min(0.0, from.slack_ns);
    checks.hold &= !from.hold || to.slack_ns >= (gate_hold ? from.slack_ns : floor) - epsilon_ns;
    checks.setup &= from.hold || to.slack_ns >= floor - epsilon_ns;
    const double skew_excess = to.directed_skew_ns - std::max(from.directed_skew_ns, skew_bound_ns);
    checks.skew &= skew_excess <= epsilon_ns || (!gate_hold && to.slack_ns >= skew_excess);
  };
  using RelationKey = FastStaGateResizeMeasurements::RelationKey;
  using WitnessKey = std::tuple<FastStaNodeId, FastStaNodeId, FastStaTimingCheckKind>;
  std::map<WitnessKey, std::array<std::optional<Relation>, 2U>> changed_witnesses;
  const auto witness_changed
      = [&](const RelationKey& key) -> void { changed_witnesses.try_emplace({key.capture_clock_node_id, key.capture_node_id, key.check}); };
  auto previous = before.relations.begin();
  auto next = after.relations.begin();
  while (previous != before.relations.end() && next != after.relations.end()) {
    if (previous->first < next->first) {
      witness_changed((previous++)->first);
    } else if (next->first < previous->first) {
      witness_changed((next++)->first);
    } else {
      const bool gate_hold = previous->first.clock_gating && previous->first.check == FastStaTimingCheckKind::kHold;
      compare(previous++->second, next++->second, gate_hold);
    }
  }
  for (; previous != before.relations.end(); ++previous) {
    witness_changed(previous->first);
  }
  for (; next != after.relations.end(); ++next) {
    witness_changed(next->first);
  }
  if (!changed_witnesses.empty()) {
    // Both proposals certify the active checks. A different limiting
    // launch must still cover the same capture check and slack floor.
    const auto collect = [&](const auto& relations, std::size_t side) {
      for (const auto& [identity, relation] : relations) {
        const auto found = changed_witnesses.find({identity.capture_clock_node_id, identity.capture_node_id, identity.check});
        if (found == changed_witnesses.end())
          continue;
        auto& bound = found->second[side];
        if (!bound) {
          bound = relation;
        } else {
          bound->slack_ns = std::min(bound->slack_ns, relation.slack_ns);
          bound->directed_skew_ns = std::max(bound->directed_skew_ns, relation.directed_skew_ns);
        }
      }
    };
    collect(before.relations, 0U);
    collect(after.relations, 1U);
    for (const auto& [key, bounds] : changed_witnesses) {
      if (!bounds[0] || !bounds[1]) {
        checks.hold = checks.setup = checks.skew = false;
      } else {
        compare(*bounds[0], *bounds[1], false);
      }
    }
  }
  return checks;
}

struct SinkArrivals
{
  double latest = -std::numeric_limits<double>::infinity();
  double rise_sum = 0.0;
  std::size_t rise_count = 0U;
};

auto sinkArrivals(const FastSTA& sta, FastStaContextId context) -> SinkArrivals
{
  SinkArrivals arrivals;
  if (const auto view = sta.clockTimingView(context)) {
    view->visitSinks([&](FastStaClockPinTiming pin) {
      auto rise = -std::numeric_limits<double>::infinity();
      pin.visitStates([&](const FastStaClockGraphTimingState& state) {
        if (state.analysis == FastStaClockGraphAnalysis::kLate && std::isfinite(state.arrival_ns) && std::isfinite(state.slew_ns)) {
          arrivals.latest = std::max(arrivals.latest, state.arrival_ns);
          if (state.source_transition == FastStaClockGraphTransition::kRise) {
            rise = std::max(rise, state.arrival_ns);
          }
        }
      });
      if (std::isfinite(rise)) {
        arrivals.rise_sum += rise;
        ++arrivals.rise_count;
      }
    });
  }
  return arrivals;
}

struct TimingTrial
{
  ScopedFastStaContext* session = nullptr;
  bool retained = false;

  ~TimingTrial()
  {
    if (!retained)
      session->reset();
  }
};

auto synchronizeResize(FastSTA& sta, FastStaContextId source, ScopedFastStaContext& session, const FastStaBuildInput& input,
                       std::optional<FastStaContextId> routes, const FastStaGateBatch* reference, ClockGateResize::PathTrial* trial) -> FastStaBuildResult
{
  if (trial != nullptr) {
    trial->batch = *reference;
    trial->batch.phase = FastStaGateBatch::Phase::kTrial;
    FastStaClockPathCapture capture{.clock_name = input.clock->get_clock_name(), .limits = {}, .batch = &trial->batch, .retain_gate_timing = true};
    auto result = sta.captureAllClockPathLimits(source, input, routes, std::span{&capture, 1U}, nullptr, &session);
    if (result.ok())
      trial->limits = std::move(capture.limits);
    return result;
  }
  if (const auto active = session.id()) {
    return sta.synchronizeClockContext(*active, input, routes);
  }
  auto pending = sta.beginContextTransaction(source);
  if (!pending.context_id) {
    return pending;
  }
  session = ScopedFastStaContext(&sta, *pending.context_id);
  return sta.synchronizeClockContext(*pending.context_id, input, routes);
}

}  // namespace

void detail::rankAndLimitGates(std::vector<GatePriority>& gates)
{
  std::ranges::sort(gates, [](const auto& a, const auto& b) {
    const auto lhs = std::tie(a.fanout, a.hpwl_dbu);
    const auto rhs = std::tie(b.fanout, b.hpwl_dbu);
    return lhs != rhs ? lhs > rhs : a.name < b.name;
  });
  if (gates.size() > kMaxPreCp2EvaluatedGates)
    gates.resize(kMaxPreCp2EvaluatedGates);
}

auto detail::gateTimeBudgetExpired(std::size_t eligible, std::size_t evaluated, double elapsed_seconds) -> bool
{
  return eligible > kMaxPreCp2EvaluatedGates && evaluated > 0U && elapsed_seconds >= kMaxPreCp2WallSeconds;
}

auto ClockGateResize::isResizeGate(const ClockPropagationArc& arc) -> bool
{
  return arc.inst != nullptr && arc.origin == ClockPropagationOrigin::kTracedInput
         && (arc.kind == ClockPropagationKind::kClockGate || (arc.kind == ClockPropagationKind::kClockMux && !arc.mode_selected_mux));
}

auto ClockGateResize::run(Wrapper& wrapper, FastSTA& sta, FastStaContextId source, const SdcClockData& constraints, double skew_bound_ns,
                          const std::string& clock_name, const std::string& clock_net_name, std::unique_ptr<Design>& retained, ClockLayout& layout,
                          ScopedFastStaContext& reusable_routes, ClockGateResizeBaseline* fallback, ClockPlacementCache* session_placement,
                          const RouteCertification& certify_bypass, const std::unordered_set<std::string>& balancing_cells,
                          const ResizeCertification& certify_resize, std::vector<ClockGateHoldCheck>* hold_checks, const SupplyHeadroom& supply_headroom,
                          ScopedFastStaContext timing_session, const SupplyPrecheck& supply_precheck, const FastStaGateBatch* reference,
                          std::optional<PathTrial>* accepted_paths) -> std::size_t
{
  const auto* clock = retained == nullptr ? nullptr : retained->findClock(clock_name, clock_net_name);
  Monitor monitor;
  using ClockTimer = std::chrono::steady_clock;
  using Seconds = std::chrono::duration<double>;
  ClockTimer::duration placement_time{}, search_time{}, clone_time{}, route_time{}, timing_time{};
  const auto timed = [](auto& elapsed, auto&& operation) {
    const auto start = ClockTimer::now();
    auto result = operation();
    elapsed += ClockTimer::now() - start;
    return result;
  };
  std::size_t eligible = 0U;
  std::size_t evaluated = 0U;
  std::size_t timing_trials = 0U;
  std::size_t candidates = 0U;
  std::size_t accepted = 0U;
  std::map<std::string_view, std::size_t> rejections;
  const auto log_summary = [&]() -> void {
    std::string counts;
    for (const auto& [reason, count] : rejections) {
      counts += std::string(", ") + std::string(reason) + "=" + std::to_string(count);
    }
    CTSLOG.info(Loc::current(), "Clock gate resize summary: clock=", clock_name, ", candidates=", candidates, ", accepted=", accepted,
                ", timing_trials=", timing_trials, ", wall_s=", monitor.getElapsedSeconds(), ", eligible=", eligible, ", evaluated=", evaluated, counts);
    CTSLOG.info(Loc::current(), "Clock gate resize work: clock=", clock_name, ", placement_s=", Seconds(placement_time).count(),
                ", legalization_search_s=", Seconds(search_time).count(), ", clone_s=", Seconds(clone_time).count(),
                ", route_certification_s=", Seconds(route_time).count(), ", synchronization_s=", Seconds(timing_time).count());
  };
  if (clock == nullptr || !retained->edit_constraints_resolved()) {
    ++rejections[clock == nullptr ? "clock_unavailable" : "constraints_unresolved"];
    log_summary();
    return 0U;
  }
  std::vector<detail::GatePriority> gates;
  for (const auto& arc : clock->get_propagation_arcs()) {
    if (isResizeGate(arc)) {
      gates.push_back(gatePriority(arc));
    }
  }

  eligible = gates.size();
  detail::rankAndLimitGates(gates);

  bool baseline_ready = timing_session.id().has_value();
  ClockPlacementCache standalone_placement;
  auto& placement_cache = session_placement == nullptr ? standalone_placement : *session_placement;
  ResizeMasterCache master_cache;
  const auto synchronize
      = [&](const Design& design, const ClockLayout& projection, std::optional<FastStaContextId> proposal_routes = std::nullopt,
            const FastStaGateResizeMeasurements* incumbent = nullptr, bool bypass = false, PathTrial* trial = nullptr) -> FastStaBuildResult {
    if (proposal_routes) {
      sta.retainClockProposalRoutes(*proposal_routes);
    }
    if (reusable_routes.id()) {
      sta.retainClockProposalRoutes(*reusable_routes.id());
    }
    // Candidate synchronization keeps only the compact certified route
    // views. Drop load-response samples from the preceding baseline and
    // route certification before allocating candidate timing scratch.
    sta.releaseDriverResponseLoadResponses();
    (void) Utility::releaseMemory();
    return timed(timing_time, [&]() -> FastStaBuildResult {
      const FastStaBuildInput input{.clock = design.findClock(clock_name, clock_net_name),
                                    .constraints = &constraints,
                                    .require_power = false,
                                    .committed_design = &design,
                                    .committed_layout = &projection,
                                    .propagate_all_clocks = true,
                                    .use_design_clock_order = trial != nullptr,
                                    .collect_clock_scopes = trial != nullptr,
                                    .compact_trial_timing = true,
                                    .gate_trial_baseline = incumbent,
                                    .gate_bypass_trial = bypass};
      const auto routes = proposal_routes ? proposal_routes : reusable_routes.id();
      return synchronizeResize(sta, source, timing_session, input, routes, reference, trial);
    });
  };
  const auto baseline_id = [&]() -> std::optional<FastStaContextId> {
    if (!baseline_ready)
      baseline_ready = synchronize(*retained, layout).ok();
    return baseline_ready ? timing_session.id() : std::nullopt;
  };
  const auto restore_session = [&]() {
    // The cached measurements own their values. Discard the pending graph
    // and its publication before certifying the next pose.
    timing_session.reset();
    baseline_ready = false;
    (void) Utility::releaseMemory();
  };
  for (const auto& priority : gates) {
    if (detail::gateTimeBudgetExpired(eligible, evaluated, monitor.getElapsedSeconds()))
      break;
    ++evaluated;
    const auto& name = priority.name;
    clock = retained->findClock(clock_name, clock_net_name);
    const auto* gate = clock->findPropagationArc(retained->findInst(name));
    if (gate == nullptr || gate->input_pin == nullptr || gate->output_pin == nullptr) {
      ++rejections["gate_binding"];
      continue;
    }
    const auto& master = gate->inst->get_cell_master();
    const auto& input = gate->input_pin->get_name();
    const auto& output = gate->output_pin->get_name();
    FastStaGateResizeTarget target{.clock_pin = Design::getPinFullName(gate->input_pin),
                                   .output_pin = Design::getPinFullName(gate->output_pin),
                                   .control_pins = {},
                                   .combinational_active_clock_level = std::nullopt,
                                   .combinational_active_control_level = std::nullopt,
                                   .changed_instances = {}};
    if (gate->kind == ClockPropagationKind::kClockGate) {
      const auto controls = wrapper.queryIntegratedClockGateControls(master, input, output);
      if (!controls) {
        ++rejections["gate_controls"];
        continue;
      }
      for (const auto& port : *controls) {
        target.control_pins.push_back(name + "/" + port);
      }
    } else {
      const auto control = wrapper.queryCombinationalClockGate(master, input, output);
      if (!control) {
        ++rejections["gate_controls"];
        continue;
      }
      target.control_pins.push_back(name + "/" + control->control_port);
      target.combinational_active_clock_level = control->active_clock_level;
      target.combinational_active_control_level = control->active_control_level;
    }
    auto first = collectMember(*retained, wrapper, *gate, true, rejections);
    std::vector<PreexistingInstEdit> chain;
    if (first) {
      chain.push_back(std::move(*first));
    }
    std::set<std::string> visited{name};
    const auto* stage = gate;
    while (stage->input_pin != nullptr && stage->input_pin->get_net() != nullptr) {
      const auto* driver = stage->input_pin->get_net()->get_driver();
      stage = driver == nullptr ? nullptr : clock->findPropagationArc(driver);
      if (stage == nullptr || driver != stage->output_pin || stage->inst == nullptr || !visited.insert(stage->inst->get_name()).second
          || stage->origin != ClockPropagationOrigin::kTracedInput
          || (stage->kind != ClockPropagationKind::kBuffer && stage->kind != ClockPropagationKind::kInverter)) {
        break;
      }
      auto member = collectMember(*retained, wrapper, *stage, false, rejections);
      if (!member) {
        break;
      }
      chain.push_back(std::move(*member));
    }
    if (chain.empty()) {
      continue;
    }

    // Load matching masters for the whole chain in one Liberty parse.
    if (chain.size() > 1U) {
      wrapper.preloadClockResizeMasters(chain);
    }

    // A candidate and its incumbent use the same affected-instance coverage.
    std::map<std::vector<std::string>, std::optional<FastStaGateResizeMeasurements>> baseline_cache;
    std::vector<PreexistingInstEdit> proposal;
    // Keep repairable poses in proposal order. An over-capacity supply
    // cannot pass as placed, but can still use the certified repair path
    // when the direct placements do not produce an acceptable resize.
    std::vector<std::pair<std::vector<PreexistingInstEdit>, std::string_view>> deferred_repairs;
    bool try_supply_repairs = false;
    // Full data-path certification can dominate clock synthesis. Keep a
    // ranked alternative in case the fastest physically legal chain fails
    // a control check that is absent from the clock-arc model.
    const auto gate_timing_limit = timing_trials + 2U;
    std::unique_ptr<Design> spare_draft;
    ClockLayout spare_projection;
    const auto reject = [&](std::string_view reason) -> bool {
      ++rejections[reason];
      return false;
    };
    const auto baseline_measurement = [&]() -> const std::optional<FastStaGateResizeMeasurements>& {
      const auto [cached, inserted] = baseline_cache.try_emplace(target.changed_instances);
      if (inserted) {
        if (const auto timing = baseline_id()) {
          cached->second = sta.measureClockGateResize(*timing, target);
        }
      }
      return cached->second;
    };
    const auto try_bypass = [&]() -> void {
      if (!certify_bypass) {
        return;
      }
      auto* retained_clock = retained->findClock(clock_name, clock_net_name);
      const auto* resized = retained_clock->findPropagationArc(retained->findInst(name));
      const auto* parent = resized == nullptr || resized->output_pin == nullptr ? nullptr : resized->output_pin->get_net();
      if (parent == nullptr || parent->get_driver() != resized->output_pin || parent->get_loads().size() != 1U || !parent->get_ignore_loads().empty()
          || retained->dont_touch_nets().contains(parent->get_name()) || wrapper.isPreexistingRoutedNet(parent->get_name())) {
        return;
      }
      const auto* repeater = retained_clock->findPropagationArc(parent->get_loads().front());
      if (repeater == nullptr || repeater->origin != ClockPropagationOrigin::kSynthesized || repeater->kind != ClockPropagationKind::kBuffer
          || repeater->input_pin != parent->get_loads().front() || repeater->inst == nullptr || repeater->output_pin == nullptr
          || balancing_cells.contains(repeater->inst->get_name())) {
        return;
      }
      const auto* child = repeater->output_pin->get_net();
      if (child == nullptr || child->get_loads().empty() || !child->get_ignore_loads().empty() || retained->dont_touch_nets().contains(child->get_name())
          || retained->constrained_nets().contains(child->get_name()) || wrapper.isPreexistingRoutedNet(child->get_name())) {
        return;
      }
      const auto timing = baseline_id();
      FastStaLibertyCell model;
      const auto& repeater_name = repeater->inst->get_name();
      if (!timing
          || !sta.resolveClockArcCell(*timing, repeater_name, repeater->inst->get_cell_master(), repeater->input_pin->get_name(),
                                      repeater->output_pin->get_name(), model)
          || !model.timing_arc.positive_unate || model.timing_arc.negative_unate
          || std::ranges::any_of(model.timing_arcs, [](const auto& arc) { return !arc.positive_unate || arc.negative_unate; })) {
        return;
      }
      // Include the retiring stage in incumbent coverage so its downstream
      // net and persistent receivers are also measured before contraction.
      target.changed_instances = {name, repeater_name};
      const auto baseline = sta.measureClockGateResize(*timing, target, skew_bound_ns);
      target.changed_instances = {name};
      const auto before_sinks = sinkArrivals(sta, *timing);
      if (!baseline || before_sinks.rise_count == 0U) {
        return;
      }
      restore_session();

      auto candidate = timed(clone_time, [&] { return retained->clone(Design::ClockGraphClone::kDeferRebuild); });
      auto* candidate_clock = candidate->findClock(clock_name, clock_net_name);
      auto* upstream = candidate->findNet(parent->get_name());
      const auto child_name = child->get_name();
      auto* downstream = candidate->findNet(child_name);
      auto* inst = candidate->findInst(repeater_name);
      const auto* arc = candidate_clock->findPropagationArc(inst);
      auto* input = arc->input_pin;
      const auto loads = downstream->get_loads();
      const std::array retired_facts{child_name + "|", Design::getPinFullName(input) + "|", Design::getPinFullName(arc->output_pin) + "|"};
      topology::ReconnectExistingNet({.net = downstream, .driver = downstream->get_driver(), .sinks = {}});
      topology::ReconnectExistingNet({.net = upstream, .driver = upstream->get_driver(), .sinks = loads});
      input->set_net(upstream);
      if (!candidate->retireDisconnectedClockBuffer(*candidate_clock, *inst, *downstream, {}).valid || !candidate->rebuildClockDAG()) {
        return;
      }
      auto projected = layout;
      for (auto& domain : projected.get_clocks()) {
        std::erase_if(domain.insts, [&](const auto& inst) { return inst.inst_name == repeater_name; });
        std::erase_if(domain.nets, [&](const auto& net) { return net.net_name == child_name; });
      }
      for (auto& receipt : candidate->_preexisting_clock_edits.gate_resizes) {
        std::erase_if(receipt.buffer_moves, [&](const auto& move) { return move.inst_name == repeater_name; });
        for (auto& move : receipt.buffer_moves) {
          for (auto& [port, net] : move.pin_nets) {
            if (net == child_name) {
              net = upstream->get_name();
            }
          }
        }
      }
      const std::unordered_set<std::string> touched_nets{upstream->get_name(), child_name};
      if (!ClockLayoutProjection::refreshNetGeometry(projected, *candidate, retained.get(), nullptr, &touched_nets).ok()) {
        return;
      }
      const auto measured = synchronize(*candidate, projected, std::nullopt, &*baseline, true);
      const auto candidate_timing = timing_session.id();
      if (!measured.ok()) {
        CTSLOG.info(Loc::current(), "Clock gate buffer bypass rejected: gate=", name, ", buffer=", repeater_name, ", reason=", measured.failure_reason);
        return;
      }
      TimingTrial trial{&timing_session};
      const auto changed = sta.measureClockGateResize(*candidate_timing, target);
      const auto after_sinks = sinkArrivals(sta, *candidate_timing);
      const bool faster
          = after_sinks.rise_count == before_sinks.rise_count && after_sinks.latest < before_sinks.latest && after_sinks.rise_sum < before_sinks.rise_sum;
      if (!changed) {
        return;
      }
      const auto checks = compareGateTiming(*baseline, *changed, skew_bound_ns, retired_facts);
      const bool nonnegative_hold
          = std::ranges::all_of(changed->relations, [](const auto& entry) { return !entry.second.hold || entry.second.slack_ns >= 0.0; });
      if (!faster || !checks.electrical || !checks.pulse || !checks.hold || !nonnegative_hold || !checks.setup || !checks.skew) {
        CTSLOG.info(Loc::current(), "Clock gate buffer bypass rejected: gate=", name, ", buffer=", repeater_name, ", faster=", faster,
                    ", electrical=", checks.electrical, ", pulse=", checks.pulse, ", hold=", checks.hold, ", setup=", checks.setup, ", skew=", checks.skew);
        return;
      }
      // The timing screen can rule out the bypass using the candidate's
      // exact clock projection. Certify routing before committing any survivor.
      ScopedFastStaContext certified_routes;
      if (!timed(route_time, [&] { return certify_bypass(*candidate, projected, certified_routes, touched_nets); })) {
        CTSLOG.info(Loc::current(), "Clock gate buffer bypass rejected: gate=", name, ", buffer=", repeater_name, ", routed=0");
        return;
      }
      trial.retained = true;
      baseline_ready = true;
      if (accepted_paths)
        accepted_paths->reset();
      CTSLOG.info(Loc::current(), "Clock gate buffer bypass accepted: gate=", name, ", buffer=", repeater_name,
                  ", latest_gain_ns=", before_sinks.latest - after_sinks.latest,
                  ", late_rise_mean_gain_ns=", (before_sinks.rise_sum - after_sinks.rise_sum) / before_sinks.rise_count);
      retained = std::move(candidate);
      layout = std::move(projected);
      reusable_routes = std::move(certified_routes);
    };
    const auto verify_proposal = [&](const std::vector<PreexistingInstEdit>& proposal, std::string_view legalization, bool* movable_overlap = nullptr,
                                     const ClockCellPlacementStatus* inspected = nullptr, std::span<const std::string> generated = {}) -> bool {
      target.changed_instances.clear();
      for (const auto& edit : proposal) {
        target.changed_instances.push_back(edit.inst_name);
      }
      std::vector<std::string> overlapping_buffers(generated.begin(), generated.end());
      const auto placement
          = inspected == nullptr
                ? timed(placement_time, [&] { return ValidateClockGateResizePlacements(*retained, wrapper, proposal, &overlapping_buffers, &placement_cache); })
                : *inspected;
      if (!placement.valid && overlapping_buffers.empty()) {
        return reject("placement");
      }
      if (placement.valid && !try_supply_repairs && supply_precheck && !supply_precheck(proposal)) {
        deferred_repairs.emplace_back(proposal, legalization);
        return reject("local_routed");
      }
      if (placement.valid && proposal.size() == 1U && proposal.front().inst_name == name && preservesUpstreamLoad(wrapper, proposal.front())
          && preservesOutputGeometry(wrapper, proposal.front())) {
        const auto timing = baseline_id();
        if (!timing || !sta.clockGateResizeCanImprove(*timing, target, proposal.front().new_master)) {
          return reject(timing ? "local_electrical" : "timing_unavailable");
        }
      }
      // The original clock chain must have complete timing coverage even
      // when exact validation later adds relocated generated buffers.
      if (!baseline_measurement()) {
        return reject("baseline_timing_unavailable");
      }
      std::unordered_set<std::string> touched_nets;
      std::vector<std::string> moved_neighbors;
      auto candidate = std::move(spare_draft);
      auto projected = candidate ? std::move(spare_projection) : layout;
      if (!candidate) {
        candidate = timed(clone_time, [&] { return retained->clone(Design::ClockGraphClone::kDeferRebuild); });
      }
      const auto* candidate_clock = candidate->findClock(clock_name, clock_net_name);
      ClockLayoutJournal projection_edits;
      struct DraftEdits
      {
        struct Pose
        {
          Inst* inst;
          std::string master;
          Point<int> origin;
          InstPinGeometry geometry;
          std::optional<CellOrientation> orientation;
          std::vector<std::pair<Pin*, Point<int>>> pins;
        };
        std::unique_ptr<Design>& draft;
        ClockLayout& projection;
        std::unique_ptr<Design>& spare_draft;
        ClockLayout& spare_projection;
        ClockLayoutJournal& projection_edits;
        ClockPlacementCache& placement;
        PreexistingClockEdits& edits;
        std::size_t original_receipts;
        std::vector<Pose> poses;
        std::vector<std::string> staged;
        bool modified = false;
        bool moved_buffers = false;

        auto record(Inst& inst) -> void
        {
          auto& pose = poses.emplace_back(Pose{&inst, inst.get_cell_master(), inst.get_location(), inst.get_pin_geometry(), inst.get_orientation(), {}});
          for (auto* pin : inst.get_pins()) {
            pose.pins.emplace_back(pin, pin->get_location());
          }
        }

        ~DraftEdits()
        {
          if (moved_buffers) {
            placement.releaseGenerated();
          }
          if (modified || !draft) {
            projection_edits.commit();
            return;
          }
          projection_edits.rollback();
          for (auto& pose : poses) {
            pose.inst->swap_cell_master(pose.master);
            pose.inst->set_location(pose.origin);
            pose.inst->set_orientation(pose.orientation);
            pose.inst->set_pin_geometry(pose.geometry);
            for (const auto& [pin, point] : pose.pins) {
              pin->set_location(point);
            }
          }
          for (const auto& name : staged) {
            edits.inst_edits.erase(name);
          }
          edits.gate_resizes.resize(original_receipts);
          spare_draft = std::move(draft);
          spare_projection = std::move(projection);
        }
      } draft_edits{candidate,
                    projected,
                    spare_draft,
                    spare_projection,
                    projection_edits,
                    placement_cache,
                    candidate->_preexisting_clock_edits,
                    candidate->preexisting_clock_edits().gate_resizes.size(),
                    {},
                    {}};
      for (const auto& edit : proposal) {
        auto live = edit;
        if (!wrapper.captureClockResizePinBindings(live) || live.resize_pin_bindings != edit.resize_pin_bindings) {
          return reject("pin_bindings");
        }
        for (const auto& [port, binding] : edit.resize_pin_bindings) {
          touched_nets.insert(binding.net);
        }
        if (edit.placement_only) {
          if (candidate->_preexisting_clock_edits.inst_edits.emplace(edit.inst_name, edit).second) {
            draft_edits.staged.push_back(edit.inst_name);
          }
          moved_neighbors.push_back(edit.inst_name);
          continue;
        }
        // The source bindings name iDB nets. CTS may already have moved
        // these same pins onto a synthesized clock net in the live draft.
        if (const auto* inst = candidate->findInst(edit.inst_name)) {
          for (const auto* pin : inst->get_pins()) {
            if (pin != nullptr && pin->get_net() != nullptr) {
              touched_nets.insert(pin->get_net()->get_name());
            }
          }
        }
        const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
        const auto oriented = geometry ? geometry->oriented(*edit.new_orientation) : std::nullopt;
        if (!oriented) {
          return reject("placement");
        }
        auto locations = oriented->signal_pin_offsets;
        for (auto& [port, point] : locations) {
          point = point + edit.new_location;
        }
        if (auto* inst = candidate->findInst(edit.inst_name)) {
          draft_edits.record(*inst);
        }
        if (!candidate->stageClockGateResize(*candidate_clock, edit, edit.inst_name == name, locations)) {
          return reject("staging");
        }
        draft_edits.staged.push_back(edit.inst_name);
        for (auto& domain : projected.get_clocks()) {
          for (auto& inst : domain.insts) {
            if (inst.inst_name == edit.inst_name) {
              projection_edits.record(inst);
              inst.cell_master = edit.new_master;
              inst.origin = edit.new_location;
              inst.width_dbu = oriented->footprint.width_dbu;
              inst.height_dbu = oriented->footprint.height_dbu;
            }
          }
        }
      }
      std::vector<ClockGateBufferMove> buffer_moves;
      if (!placement.valid) {
        std::vector<ClockCellPlacementTarget> movable;
        for (const auto& buffer_name : overlapping_buffers) {
          const auto* buffer = candidate->findInst(buffer_name);
          if (buffer == nullptr || buffer->is_size_only() || !buffer->get_orientation()
              || !JudgeInstEdit(*buffer, InstEditAction::kMove, {.constraints_unresolved = !candidate->edit_constraints_resolved()}).allowed
              || std::ranges::any_of(buffer->get_pins(), [&](const auto* pin) -> bool {
                   return pin == nullptr || pin->get_net() == nullptr || wrapper.isPreexistingRoutedNet(pin->get_net()->get_name())
                          || candidate->dont_touch_nets().contains(pin->get_net()->get_name());
                 })) {
            return reject("placement");
          }
          const auto prior_move = std::ranges::any_of(candidate->preexisting_clock_edits().gate_resizes, [&](const auto& receipt) -> bool {
            return std::ranges::find(receipt.buffer_moves, buffer->get_name(), &ClockGateBufferMove::inst_name) != receipt.buffer_moves.end();
          });
          if (prior_move) {
            return reject("placement");
          }
          movable.push_back({.inst_name = buffer_name, .required_orientation = buffer->get_orientation()});
        }
        if (movable_overlap != nullptr) {
          *movable_overlap = true;
        }
        const auto plan = PlanClockCellPlacements(*candidate, wrapper, movable, true, &placement_cache);
        for (const auto& update : plan.updates) {
          draft_edits.record(*update.inst);
        }
        if (!ApplyClockCellPlacementPlan(*candidate, plan).valid) {
          return reject("placement");
        }
        draft_edits.moved_buffers = !plan.updates.empty();
        if (draft_edits.moved_buffers) {
          placement_cache.releaseGenerated();
        }
        if (!ValidateClockGateResizePlacements(*candidate, wrapper, proposal, nullptr, &placement_cache).valid) {
          return reject("placement");
        }
        for (const auto& update : plan.updates) {
          if (update.original_origin == update.placement.origin) {
            continue;
          }
          target.changed_instances.push_back(update.inst_name);
          touched_nets.insert(update.input->get_net()->get_name());
          touched_nets.insert(update.output->get_net()->get_name());
          buffer_moves.push_back(
              {.inst_name = update.inst_name,
               .master = update.cell_master,
               .original_origin = update.original_origin,
               .new_origin = update.placement.origin,
               .orientation = update.placement.orientation,
               .pin_nets = {{update.input_name, update.input->get_net()->get_name()}, {update.output_name, update.output->get_net()->get_name()}}});
          for (auto& domain : projected.get_clocks()) {
            for (auto& inst : domain.insts) {
              if (inst.inst_name == update.inst_name) {
                inst.origin = update.placement.origin;
              }
            }
          }
        }
      }
      // Resize and placement leave bindings intact. Validate the DAG before
      // retaining the candidate, and avoid rebuilding it for rejected poses.
      if (!ClockLayoutProjection::refreshNetGeometry(projected, *candidate, retained.get(), nullptr, &touched_nets, &projection_edits).ok()) {
        return reject("projection");
      }
      ClockGateResizeReceipt receipt{
          .gate = name, .resized_instances = {}, .buffer_moves = std::move(buffer_moves), .moved_neighbors = std::move(moved_neighbors)};
      for (const auto& edit : proposal) {
        if (!edit.placement_only) {
          receipt.resized_instances.push_back(edit.inst_name);
        }
      }
      candidate->_preexisting_clock_edits.gate_resizes.push_back(std::move(receipt));
      const auto& baseline = baseline_measurement();
      if (!baseline) {
        return reject("baseline_timing_unavailable");
      }
      restore_session();
      ScopedFastStaContext certified_routes;
      if (certify_resize && !timed(route_time, [&] { return certify_resize(*candidate, projected, certified_routes, touched_nets, draft_edits.modified); })) {
        CTSLOG.info(Loc::current(), "Clock gate resize candidate rejected: gate=", name, ", routed=0, legalization=", legalization);
        return reject("routed");
      }
      std::optional<PathTrial> paths;
      // Only the last gate can provide the final tree. Intermediate trials
      // still receive full local timing and the final capture covers them all.
      if (reference != nullptr && accepted_paths != nullptr && &priority == &gates.back())
        paths.emplace();
      ++timing_trials;
      const auto measured = synchronize(*candidate, projected, certified_routes.id(), &*baseline, false, paths ? &*paths : nullptr);
      const auto candidate_timing = timing_session.id();
      if (!measured.ok()) {
        if (measured.failure_reason == "clock_topology_analysis_failed:gate_trial_pulse_rejected") {
          CTSLOG.info(Loc::current(), "Clock gate resize candidate rejected: gate=", name, ", pulse=0");
          return reject("passes_gate");
        }
        CTSLOG.info(Loc::current(), "Clock gate resize context rejected: gate=", name, ", reason=", measured.failure_reason);
        return reject("candidate_context_unavailable");
      }
      TimingTrial trial{&timing_session};
      auto changed = sta.measureClockGateResize(*candidate_timing, target);
      if (!changed) {
        return reject("timing_unavailable");
      }
      const bool preserves_neighbor_paths = candidate->preexisting_clock_edits().gate_resizes.back().moved_neighbors.empty()
                                            || noRegression(baseline->relations, changed->relations,
                                                            [](const auto& from, const auto& to) { return to.slack_ns >= std::max(0.0, from.slack_ns); });
      const auto checks = compareGateTiming(*baseline, *changed, skew_bound_ns);
      const auto latest = [](const auto& measurement) -> double {
        return std::ranges::max_element(measurement.arrival_ns, {}, [](const auto& entry) { return entry.second; })->second;
      };
      const bool relocated = std::ranges::any_of(proposal, [](const auto& edit) { return edit.original_location != edit.new_location; });
      const bool faster
          = checks.arrival && std::ranges::any_of(changed->arrival_ns, [&](const auto& entry) { return entry.second < baseline->arrival_ns.at(entry.first); });
      const bool improved
          = relocated ? faster && latest(*changed) < latest(*baseline) : faster || changed->gate_load_cap_excess_pf < baseline->gate_load_cap_excess_pf;
      if (!checks.passed() || !improved || !preserves_neighbor_paths) {
        CTSLOG.info(Loc::current(), "Clock gate resize candidate rejected: gate=", name, ", electrical=", checks.electrical, ", pulse=", checks.pulse,
                    ", hold=", checks.hold, ", setup=", checks.setup, ", skew=", checks.skew, ", arrival=", checks.arrival, ", improved=", improved,
                    ", neighbor_paths=", preserves_neighbor_paths);
        const auto loc = Loc::current();
        const auto report_relation = [&](std::string_view check, const auto& valid, const auto& value) {
          const auto failed = std::ranges::find_if(baseline->relations, [&](const auto& entry) {
            const auto measured = changed->relations.find(entry.first);
            return measured == changed->relations.end() || !valid(entry.second, measured->second);
          });
          if (failed != baseline->relations.end()) {
            const auto measured = changed->relations.find(failed->first);
            CTSLOG.info(loc, "Clock gate resize timing rejection: gate=", name, ", check=", check, ", capture_node=", failed->first.capture_node_id,
                        ", before_ns=", std::invoke(value, failed->second),
                        ", after_ns=", measured == changed->relations.end() ? std::numeric_limits<double>::quiet_NaN() : std::invoke(value, measured->second));
          } else if (baseline->relations.size() != changed->relations.size()) {
            CTSLOG.info(loc, "Clock gate resize timing coverage: gate=", name, ", check=", check, ", before=", baseline->relations.size(),
                        ", after=", changed->relations.size());
          }
        };
        using Relation = FastStaGateResizeMeasurements::Relation;
        if (!checks.hold) {
          report_relation("hold", [](const Relation& from, const Relation& to) { return !from.hold || to.slack_ns >= from.slack_ns; }, &Relation::slack_ns);
        }
        if (!checks.setup) {
          report_relation("setup", [](const Relation& from, const Relation& to) { return to.slack_ns >= std::min(from.slack_ns, 0.0); }, &Relation::slack_ns);
        }
        if (!checks.skew) {
          report_relation(
              "skew", [&](const Relation& from, const Relation& to) { return to.directed_skew_ns <= std::max(from.directed_skew_ns, skew_bound_ns); },
              &Relation::directed_skew_ns);
        }
        return reject("passes_gate");
      }
      if (!candidate->rebuildClockDAG()) {
        return reject("projection");
      }
      if (fallback != nullptr && fallback->design == nullptr) {
        fallback->design = std::move(retained);
        fallback->layout = std::move(layout);
        fallback->routes = std::move(reusable_routes);
      }
      trial.retained = true;
      baseline_ready = true;
      if (accepted_paths)
        *accepted_paths = std::move(paths);
      retained = std::move(candidate);
      layout = std::move(projected);
      reusable_routes = std::move(certified_routes);
      const auto gating_hold = [](const auto& measured) -> double {
        double margin = std::numeric_limits<double>::infinity();
        for (const auto& [relation, slack] : measured.hold_slack_ns) {
          if (relation.find("gating_hold") != std::string::npos) {
            margin = std::min(margin, slack);
          }
        }
        return margin;
      };
      CTSLOG.info(Loc::current(), "Clock gate resize accepted: gate=", name, ", resized_instances=", proposal.size(),
                  ", relocated_buffers=", overlapping_buffers.size(), ", legalization=", legalization, ", baseline_arrival_ns=", latest(*baseline),
                  ", candidate_arrival_ns=", latest(*changed), ", arrival_gain_ns=", latest(*baseline) - latest(*changed),
                  ", baseline_gating_hold_ns=", gating_hold(*baseline), ", candidate_gating_hold_ns=", gating_hold(*changed));
      for (const auto& edit : proposal) {
        if (!edit.placement_only) {
          CTSLOG.info(Loc::current(), "Clock gate chain edit: gate=", name, ", inst=", edit.inst_name, ", original_master=", edit.original_master,
                      ", new_master=", edit.new_master, ", original_x_dbu=", edit.original_location.get_x(),
                      ", original_y_dbu=", edit.original_location.get_y(), ", new_x_dbu=", edit.new_location.get_x(),
                      ", new_y_dbu=", edit.new_location.get_y());
        }
      }
      if (hold_checks != nullptr) {
        ClockGateHoldCheck check{.target = target, .minimum_slack_ns = {}};
        // The gate and its control bindings survive downstream topology edits.
        check.target.changed_instances = {name};
        for (const auto& [relation, slack] : baseline->hold_slack_ns) {
          if (relation.find("|gating_hold|") != std::string::npos) {
            // The resize itself was compared to the original waveform.
            // Downstream optimization can spend positive slack. Protect the
            // tighter violation floor and require the same check identity.
            const auto resized = changed->hold_slack_ns.find(relation);
            const double retained = resized != changed->hold_slack_ns.end() ? std::max(slack, resized->second) : slack;
            check.minimum_slack_ns.emplace(relation, std::min(0.0, retained));
          }
        }
        hold_checks->push_back(std::move(check));
      }
      baseline_cache.clear();
      changed.reset();
      if (std::ranges::find(proposal, name, &PreexistingInstEdit::inst_name) != proposal.end()) {
        try_bypass();
      }
      return true;
    };
    const auto try_proposal = [&]() {
      ++candidates;
      std::vector<std::string> generated;
      const auto original
          = timed(placement_time, [&] { return ValidateClockGateResizePlacements(*retained, wrapper, proposal, &generated, &placement_cache); });
      const auto route_rejections = [&] { return rejections["routed"] + rejections["local_routed"]; };
      const auto prior_route_rejections = route_rejections();
      if (original.valid || !generated.empty()) {
        bool movable_overlap = false;
        if (verify_proposal(proposal, original.valid ? "in_place" : "generated_buffer_moves", &movable_overlap, &original, generated)) {
          return true;
        }
        if (timing_trials == gate_timing_limit || (!movable_overlap && route_rejections() == prior_route_rejections)) {
          return false;
        }
      }
      for (const bool displace_neighbors : {false, true}) {
        const auto legal = timed(search_time, [&] { return PlanClockGateResizePlacement(*retained, wrapper, proposal, displace_neighbors, placement_cache); });
        const bool different_pose
            = legal && (legal->size() != proposal.size() || !std::ranges::equal(*legal, proposal, [](const auto& lhs, const auto& rhs) {
                          return lhs.inst_name == rhs.inst_name && lhs.new_location == rhs.new_location && lhs.new_orientation == rhs.new_orientation;
                        }));
        if (different_pose && verify_proposal(*legal, displace_neighbors ? "neighbor_displacement" : "open_sites")) {
          return true;
        }
        if (timing_trials == gate_timing_limit) {
          return false;
        }
      }
      return reject("placement");
    };
    const auto timing = baseline_id();
    if (!timing) {
      ++rejections["baseline_context_unavailable"];
      continue;
    }
    // A replacement cannot supply a missing reference event on the original
    // control path. Check it before legalizing and preparing every variant.
    if (target.combinational_active_clock_level && !sta.hasCombinationalClockGateTiming(*timing, target)) {
      ++rejections["baseline_gating_timing_unavailable"];
      continue;
    }
    struct ResizeOption
    {
      std::vector<PreexistingInstEdit> edits;
      std::array<double, 4U> change{};
      double estimated_supply_excess_pf = 0.0;
    };
    const auto dominates = [](const ResizeOption& lhs, const ResizeOption& rhs) {
      if (lhs.estimated_supply_excess_pf > rhs.estimated_supply_excess_pf) {
        return false;
      }
      bool improves = lhs.estimated_supply_excess_pf < rhs.estimated_supply_excess_pf;
      for (std::size_t i = 0U; i < lhs.change.size(); ++i) {
        if (lhs.change[i] > rhs.change[i]) {
          return false;
        }
        improves |= lhs.change[i] < rhs.change[i];
      }
      return improves;
    };
    const auto paretoFront = [&](std::vector<ResizeOption> options) {
      std::vector<ResizeOption> frontier;
      for (auto& option : options) {
        if (std::ranges::any_of(frontier, [&](const auto& other) { return other.edits.size() == option.edits.size() && dominates(other, option); })) {
          continue;
        }
        std::erase_if(frontier, [&](const auto& other) { return other.edits.size() == option.edits.size() && dominates(option, other); });
        frontier.push_back(std::move(option));
      }
      return frontier;
    };
    std::vector<ResizeOption> options(1U);
    std::vector<ResizeOption> single_edits;
    for (const auto& member : chain) {
      const auto [masters, inserted] = master_cache.try_emplace({member.original_master, member.resize_input, member.resize_output});
      if (inserted) {
        masters->second = wrapper.queryClockResizeMasters(member.original_master, member.resize_input, member.resize_output);
      }
      if (masters->second.empty()) {
        ++rejections["no_masters"];
        continue;
      }
      auto arc = target;
      arc.clock_pin = member.inst_name + "/" + member.resize_input;
      arc.output_pin = member.inst_name + "/" + member.resize_output;
      const auto measured = sta.clockGateResizeResponse(*timing, arc, member.original_master);
      const auto previous_area = wrapper.queryCellAreaUm2(member.original_master);
      const auto cap_room = supply_headroom ? supply_headroom(member.resize_pin_bindings.at(member.resize_input).net) : std::nullopt;
      std::vector<ResizeOption> variants;
      for (const auto& master : masters->second) {
        const auto response = sta.clockGateResizeResponse(*timing, arc, master);
        const auto area = wrapper.queryCellAreaUm2(master);
        auto edit = member;
        edit.new_master = master;
        if (!measured || !response || !area || !previous_area) {
          continue;
        }
        ResizeOption variant{{std::move(edit)}, {}};
        for (std::size_t i = 0U; i < measured->size(); ++i) {
          variant.change[i] = (*response)[i] - (*measured)[i];
        }
        variant.change.back() = *area - *previous_area;
        if (cap_room) {
          variant.estimated_supply_excess_pf = std::max(0.0, variant.change[2] - *cap_room);
        }
        single_edits.push_back(variant);
        variants.push_back(std::move(variant));
      }
      variants = paretoFront(std::move(variants));
      std::vector<ResizeOption> expanded;
      expanded.reserve(options.size() * variants.size() + options.size());
      for (const auto& option : options) {
        expanded.push_back(option);
      }
      for (const auto& prefix : options) {
        for (const auto& variant : variants) {
          auto combined = prefix;
          combined.edits.push_back(variant.edits.front());
          combined.estimated_supply_excess_pf += variant.estimated_supply_excess_pf;
          for (std::size_t i = 0U; i < combined.change.size(); ++i) {
            combined.change[i] += variant.change[i];
          }
          expanded.push_back(std::move(combined));
        }
      }
      options = paretoFront(std::move(expanded));
    }
    // The active clock arc model cannot dominate the gating setup/hold arcs
    // or the placement of a single replacement. Preserve those alternatives.
    std::erase_if(options, [](const auto& option) { return option.edits.size() <= 1U; });
    options.insert(options.end(), std::make_move_iterator(single_edits.begin()), std::make_move_iterator(single_edits.end()));
    CTSLOG.info(Loc::current(), "Clock gate resize Pareto screen: gate=", name, ", chain_members=", chain.size(), ", combinations=", options.size());
    std::vector<std::size_t> order(options.size());
    std::iota(order.begin(), order.end(), 0U);
    std::ranges::stable_sort(order, {}, [&](std::size_t i) {
      const auto& option = options[i];
      // Rank promising choices using the measured supply route at its
      // incumbent pose. Placement and route certification can change it.
      return std::tuple{std::numeric_limits<std::size_t>::max() - option.edits.size(), option.estimated_supply_excess_pf, option.change[0], option.change[1],
                        option.change[3]};
    });
    bool accepted_gate = false;
    for (const auto index : order) {
      auto& option = options[index];
      if (option.edits.empty()) {
        continue;
      }
      proposal = std::move(option.edits);
      if (try_proposal()) {
        accepted_gate = true;
        break;
      }
      if (timing_trials == gate_timing_limit) {
        break;
      }
    }
    if (timing_trials < gate_timing_limit && !accepted_gate) {
      try_supply_repairs = true;
      for (const auto& [edits, legalization] : deferred_repairs) {
        accepted_gate = verify_proposal(edits, legalization);
        if (accepted_gate || timing_trials == gate_timing_limit) {
          break;
        }
      }
    }
    accepted += accepted_gate;
  }
  if (evaluated < eligible)
    rejections["budget_capped"] = eligible - evaluated;
  log_summary();
  return accepted;
}

}  // namespace icts
