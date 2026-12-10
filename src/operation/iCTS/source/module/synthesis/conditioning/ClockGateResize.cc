// SPDX-License-Identifier: MulanPSL-2.0
#include "ClockGateResize.hh"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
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
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"

namespace icts {
namespace {

using ResizeMasterCache = std::map<std::tuple<std::string, std::string, std::string>, std::vector<std::string>>;

struct ResizeMember
{
  PreexistingInstEdit edit;
  std::vector<std::string> masters;
};

auto collectMember(const Design& design, const Wrapper& wrapper, const ClockPropagationArc& arc, bool gate, std::map<std::string_view, std::size_t>& rejections,
                   ResizeMasterCache& cache) -> std::optional<ResizeMember>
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
  const auto [masters, inserted] = cache.try_emplace({edit.original_master, edit.resize_input, edit.resize_output});
  if (inserted) {
    masters->second = wrapper.queryClockResizeMasters(edit.original_master, edit.resize_input, edit.resize_output);
  }
  if (masters->second.empty()) {
    ++rejections["no_masters"];
  }
  return ResizeMember{.edit = std::move(edit), .masters = masters->second};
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

auto noRegression(const std::map<std::string, double>& before, const std::map<std::string, double>& after, const std::function<bool(double, double)>& valid)
    -> bool
{
  return before.size() == after.size() && std::ranges::all_of(before, [&](const auto& entry) -> bool {
           const auto found = after.find(entry.first);
           return found != after.end() && valid(entry.second, found->second);
         });
}

auto passes(const FastStaGateResizeMeasurements& before, const FastStaGateResizeMeasurements& after, double skew_bound_ns) -> bool
{
  return noRegression(before.electrical_excess, after.electrical_excess, [](double from, double to) -> bool { return to <= 0.0 && from <= 0.0; })
         && noRegression(before.pulse_margin_ns, after.pulse_margin_ns, [](double from, double to) -> bool { return from >= 0.0 && to >= 0.0; })
         && noRegression(before.hold_slack_ns, after.hold_slack_ns, [](double from, double to) -> bool { return to >= from; })
         && noRegression(before.slack_ns, after.slack_ns, [](double from, double to) -> bool { return from < 0.0 ? to >= from : to >= 0.0; })
         && noRegression(before.directed_skew_ns, after.directed_skew_ns, [&](double from, double to) -> bool { return to <= std::max(from, skew_bound_ns); })
         && noRegression(before.arrival_ns, after.arrival_ns, [](double from, double to) -> bool { return to <= from; })
         && (after.gate_load_cap_excess_pf < before.gate_load_cap_excess_pf
             || std::ranges::any_of(after.arrival_ns, [&](const auto& entry) -> bool { return entry.second < before.arrival_ns.at(entry.first); }));
}

auto drivesSynthesizedBuffer(const Clock& clock, const ClockPropagationArc& gate) -> bool
{
  const auto* output = gate.output_pin == nullptr ? nullptr : gate.output_pin->get_net();
  return output != nullptr && std::ranges::any_of(output->get_loads(), [&](const auto* load) -> bool {
           const auto* arc = clock.findPropagationArc(load);
           return arc != nullptr && load == arc->input_pin && arc->origin == ClockPropagationOrigin::kSynthesized && arc->kind == ClockPropagationKind::kBuffer;
         });
}

}  // namespace

auto ClockGateResize::run(Wrapper& wrapper, FastSTA& sta, FastStaContextId source, const SdcClockData& constraints, double skew_bound_ns,
                          const std::string& clock_name, const std::string& clock_net_name, std::unique_ptr<Design>& retained, ClockLayout& layout,
                          ScopedFastStaContext& reusable_routes, ClockGateResizeBaseline* fallback, ClockPlacementCache* session_placement) -> std::size_t
{
  const auto* clock = retained == nullptr ? nullptr : retained->findClock(clock_name, clock_net_name);
  std::size_t candidates = 0U;
  std::size_t accepted = 0U;
  std::map<std::string_view, std::size_t> rejections;
  const auto log_summary = [&]() -> void {
    std::string counts;
    for (const auto& [reason, count] : rejections) {
      counts += std::string(", ") + std::string(reason) + "=" + std::to_string(count);
    }
    CTSLOG.info(Loc::current(), "Clock gate resize summary: clock=", clock_name, ", candidates=", candidates, ", accepted=", accepted, counts);
  };
  if (clock == nullptr || !retained->edit_constraints_resolved()) {
    ++rejections[clock == nullptr ? "clock_unavailable" : "constraints_unresolved"];
    log_summary();
    return 0U;
  }
  std::vector<std::string> gates;
  for (const auto& arc : clock->get_propagation_arcs()) {
    if (arc.inst != nullptr && arc.origin == ClockPropagationOrigin::kTracedInput
        && (arc.kind == ClockPropagationKind::kClockGate || (arc.kind == ClockPropagationKind::kClockMux && !arc.mode_selected_mux))) {
      gates.push_back(arc.inst->get_name());
    }
  }

  ScopedFastStaContext baseline_context;
  ClockPlacementCache standalone_placement;
  auto& placement_cache = session_placement == nullptr ? standalone_placement : *session_placement;
  ResizeMasterCache master_cache;
  const auto synchronize = [&](FastStaContextId id, const Design& design, const ClockLayout& projection) {
    return sta.synchronizeClockContext(id,
                                       {.clock = design.findClock(clock_name, clock_net_name),
                                        .constraints = &constraints,
                                        .require_power = true,
                                        .committed_design = &design,
                                        .committed_layout = &projection,
                                        .propagate_all_clocks = true},
                                       reusable_routes.id());
  };
  const auto baseline_id = [&]() -> std::optional<FastStaContextId> {
    if (!baseline_context.id()) {
      const auto pending = sta.beginContextTransaction(source);
      if (!pending.ok()) {
        return std::nullopt;
      }
      ScopedFastStaContext transaction(&sta, *pending.context_id);
      if (!synchronize(*pending.context_id, *retained, layout).ok()) {
        return std::nullopt;
      }
      baseline_context = std::move(transaction);
    }
    return baseline_context.id();
  };

  for (const auto& name : gates) {
    clock = retained->findClock(clock_name, clock_net_name);
    const auto* gate = clock->findPropagationArc(retained->findInst(name));
    if (gate == nullptr || gate->input_pin == nullptr || gate->output_pin == nullptr) {
      ++rejections["gate_binding"];
      continue;
    }
    if (!drivesSynthesizedBuffer(*clock, *gate)) {
      ++rejections["no_generated_load"];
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
    auto first = collectMember(*retained, wrapper, *gate, true, rejections, master_cache);
    std::vector<ResizeMember> chain;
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
      auto member = collectMember(*retained, wrapper, *stage, false, rejections, master_cache);
      if (!member) {
        break;
      }
      chain.push_back(std::move(*member));
    }
    if (chain.empty()) {
      continue;
    }

    // Cache baseline measurements per changed-instance set so each transaction
    // closes cleanly before synchronizing candidate contexts.
    std::map<std::vector<std::string>, std::optional<FastStaGateResizeMeasurements>> baseline_cache;
    std::vector<PreexistingInstEdit> proposal;
    const auto reject = [&](std::string_view reason) -> bool {
      ++rejections[reason];
      return false;
    };
    const auto try_proposal = [&]() -> bool {
      ++candidates;
      target.changed_instances.clear();
      for (const auto& edit : proposal) {
        target.changed_instances.push_back(edit.inst_name);
      }
      std::vector<std::string> overlapping_buffers;
      const auto placement = ValidateClockGateResizePlacements(*retained, wrapper, proposal, &overlapping_buffers, &placement_cache);
      if (!placement.valid && overlapping_buffers.empty()) {
        return reject("placement");
      }
      if (placement.valid && proposal.size() == 1U && proposal.front().inst_name == name && preservesUpstreamLoad(wrapper, proposal.front())
          && preservesOutputGeometry(wrapper, proposal.front())) {
        const auto timing = baseline_id();
        if (!timing || !sta.clockGateResizeCanImprove(*timing, target, proposal.front().new_master)) {
          return reject(timing ? "local_electrical" : "timing_unavailable");
        }
      }
      auto candidate = retained->clone(Design::ClockGraphClone::kDeferRebuild);
      const auto* candidate_clock = candidate->findClock(clock_name, clock_net_name);
      auto projected = layout;
      for (const auto& edit : proposal) {
        auto live = edit;
        if (!wrapper.captureClockResizePinBindings(live) || live.resize_pin_bindings != edit.resize_pin_bindings) {
          return reject("pin_bindings");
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
        if (!candidate->stageClockGateResize(*candidate_clock, edit, edit.inst_name == name, locations)) {
          return reject("staging");
        }
        for (auto& domain : projected.get_clocks()) {
          for (auto& inst : domain.insts) {
            if (inst.inst_name == edit.inst_name) {
              inst.cell_master = edit.new_master;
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
        const auto plan = PlanClockCellPlacements(*candidate, wrapper, movable, true, &placement_cache);
        if (!ApplyClockCellPlacementPlan(*candidate, plan).valid
            || !ValidateClockGateResizePlacements(*candidate, wrapper, proposal, nullptr, &placement_cache).valid) {
          return reject("placement");
        }
        for (const auto& update : plan.updates) {
          if (update.original_origin == update.placement.origin) {
            continue;
          }
          target.changed_instances.push_back(update.inst_name);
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
      if (!candidate->rebuildClockDAG() || !ClockLayoutProjection::refreshNetGeometry(projected, *candidate, retained.get()).ok()) {
        return reject("projection");
      }
      const auto timing = baseline_id();
      if (!timing) {
        return reject("timing_unavailable");
      }
      const auto [cached, inserted] = baseline_cache.try_emplace(target.changed_instances);
      if (inserted) {
        cached->second = sta.measureClockGateResize(*timing, target);
      }
      if (!cached->second) {
        return reject("timing_unavailable");
      }
      const auto& baseline = *cached->second;
      const auto measured = synchronize(*timing, *candidate, projected);
      if (!measured.ok()) {
        return reject("timing_unavailable");
      }
      const auto changed = sta.measureClockGateResize(*timing, target);
      if (!sta.rollbackClockContextUpdate(*timing)) {
        baseline_context.reset();
        return reject("timing_unavailable");
      }
      if (!changed) {
        return reject("timing_unavailable");
      }
      if (!passes(baseline, *changed, skew_bound_ns)) {
        return reject("passes_gate");
      }
      ClockGateResizeReceipt receipt{.gate = name, .resized_instances = {}, .buffer_moves = std::move(buffer_moves)};
      for (const auto& edit : proposal) {
        receipt.resized_instances.push_back(edit.inst_name);
      }
      candidate->_preexisting_clock_edits.gate_resizes.push_back(std::move(receipt));
      if (fallback != nullptr && fallback->design == nullptr) {
        fallback->design = std::move(retained);
        fallback->layout = std::move(layout);
        fallback->routes = std::move(reusable_routes);
      }
      baseline_context.reset();
      retained = std::move(candidate);
      layout = std::move(projected);
      reusable_routes.reset();
      const auto latest = [](const auto& measurement) -> double {
        return std::ranges::max_element(measurement.arrival_ns, {}, [](const auto& entry) { return entry.second; })->second;
      };
      CTSLOG.info(Loc::current(), "Clock gate resize accepted: gate=", name, ", resized_instances=", proposal.size(),
                  ", relocated_buffers=", overlapping_buffers.size(), ", baseline_arrival_ns=", latest(baseline), ", candidate_arrival_ns=", latest(*changed));
      return true;
    };
    const auto search = [&](const auto& self, std::size_t index) -> bool {
      if (index == chain.size()) {
        return false;
      }
      const auto& member = chain.at(index);
      for (const auto& replacement : member.masters) {
        auto edit = member.edit;
        edit.new_master = replacement;
        proposal.push_back(std::move(edit));
        // Prefer extending the chain when its upstream load changes. FastSTA
        // checks the affected driver and its fanout even for a single edit.
        const bool unchanged = preservesUpstreamLoad(wrapper, proposal.back());
        if (unchanged ? (try_proposal() || self(self, index + 1U)) : (self(self, index + 1U) || try_proposal())) {
          return true;
        }
        proposal.pop_back();
      }
      return false;
    };
    for (std::size_t start = 0U; start < chain.size(); ++start) {
      if (search(search, start)) {
        ++accepted;
        break;
      }
    }
  }
  log_summary();
  return accepted;
}

}  // namespace icts
