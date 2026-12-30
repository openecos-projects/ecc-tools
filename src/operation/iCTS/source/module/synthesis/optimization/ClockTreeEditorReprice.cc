// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockTreeEditorReprice.cc @brief Clock-tree edit validation helpers. */
#include <omp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <span>
#include <utility>

#include "ClockTreeEditorDetails.hh"
#include "ClockTreeModel.hh"
#include "Logger.hh"
#include "io/Wrapper.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::optimization {
namespace {

constexpr double kElectricalEpsilon = 1e-10;

auto present(unsigned mask, std::size_t state) -> bool
{
  return (mask & (1U << state)) != 0U;
}

auto noLater(const TimingWindow& old, const TimingWindow& next) -> bool
{
  for (std::size_t state = 2; state < 4; ++state) {
    if (present(old.valid, state) && (!present(next.valid, state) || next.max[state] > old.max[state] + kTimingEpsilonNs)) {
      return false;
    }
  }
  return true;
}

auto improvesLateEdge(const TimingWindow& old, const TimingWindow& next, double useful_delay_ns) -> bool
{
  for (const auto state : {2U, 3U}) {
    if (present(old.valid, state) && present(next.valid, state) && next.max[state] < old.max[state] - useful_delay_ns) {
      return true;
    }
  }
  return false;
}

auto isFinalDownsize(Objective objective) -> bool
{
  return objective == Objective::kFinalDownsize || objective == Objective::kSlewFundingDownsize;
}

auto isRecovery(Objective objective) -> bool
{
  return objective == Objective::kRecovery || objective == Objective::kFinalMerge || objective == Objective::kDownsize || isFinalDownsize(objective)
         || objective == Objective::kEarlyDownsize || objective == Objective::kRepeaterCollapse;
}

auto within(double before, double after, double limit, Objective objective) -> bool
{
  if (!std::isfinite(after) || after < 0.0 || limit < 0.0) {
    return false;
  }
  if (limit == 0.0) {
    return after == 0.0;
  }
  if ((objective == Objective::kMargin || objective == Objective::kMaterializedMargin) && before > limit) {
    return after <= limit || after < before - kElectricalEpsilon;
  }
  return after <= limit + kElectricalEpsilon;
}

auto anchoredSlew(ElectricalSlew modeled, const ElectricalSlew& measured, const ElectricalSlew& baseline, bool unchanged_net = false) -> ElectricalSlew
{
  for (std::size_t edge = 0; edge < modeled.values.size(); ++edge) {
    if (!present(measured.valid, edge)) {
      continue;
    }
    if (present(modeled.valid & baseline.valid, edge)) {
      if (unchanged_net) {
        // Only the incoming waveform changed. The measured pin slew already
        // includes this driver's distributed RC, including at zero delta.
        modeled.values[edge] = std::max(0.0, measured.values[edge] + (modeled.values[edge] - baseline.values[edge]));
      } else {
        modeled.include(edge, measured.values[edge] + modeled.values[edge] - baseline.values[edge]);
      }
    } else if (!present(baseline.valid, edge)) {
      modeled.include(edge, measured.values[edge]);
    }
  }
  return modeled;
}

[[maybe_unused]] auto improves(Objective objective, const TimingWindow& before, const TimingWindow& after, const TimingWindow& old_focus,
                               const TimingWindow& new_focus, double old_utilization, double new_utilization, double old_wire, double new_wire,
                               double useful_delay_ns, bool before_skew_balance) -> bool
{
  if (before.valid != after.valid || !std::isfinite(after.latest())) {
    return false;
  }
  if (objective == Objective::kMargin) {
    return new_utilization < old_utilization - kElectricalEpsilon;
  }
  if (objective == Objective::kLoadedSlewMargin) {
    if (new_utilization >= old_utilization - kTimingEpsilonNs || after.latest() > before.latest() + kTimingEpsilonNs
        || after.skew() > before.skew() + kTimingEpsilonNs) {
      return false;
    }
    // A resize may load a sibling on the non-limiting edge. When the focus
    // threatens the late frontier, judge the repriced arrival including its
    // coupled delay while keeping the whole-clock arrival and skew bounded.
    const double old_risk = old_focus.latest() + old_utilization;
    const double new_risk = new_focus.latest() + new_utilization;
    if (old_risk > before.latest()) {
      return std::max(after.latest(), new_risk) < old_risk - kTimingEpsilonNs;
    }
    return noLater(before, after) && before.preservesDelaySkewBudget(after);
  }
  if (!isFinalDownsize(objective) && objective != Objective::kFinalMerge && !noLater(before, after)) {
    return false;
  }
  switch (objective) {
    case Objective::kSlewMargin:
    case Objective::kCriticalMargin:
      return new_utilization < old_utilization - kElectricalEpsilon;
    case Objective::kDelay:
      return new_focus.latest() < old_focus.latest() - useful_delay_ns;
    case Objective::kTrunkSizing:
      return before_skew_balance || before.preservesDelaySkewBudget(after);
    case Objective::kTrunkHeadroom:
      return new_utilization < old_utilization - kElectricalEpsilon && after.skew() <= before.skew() + kTimingEpsilonNs;
    case Objective::kTrunkRecenter:
      return new_utilization < old_utilization && new_wire <= old_wire + kElectricalEpsilon && after.skew() <= before.skew() + kTimingEpsilonNs;
    case Objective::kCriticalDelay:
      return improvesLateEdge(before, after, useful_delay_ns) && before.preservesDelaySkewBudget(after);
    case Objective::kEarlyDownsize:
      return after.endpoints == before.endpoints && before.preservesDelaySkewBudget(after);
    case Objective::kRepeaterCollapse:
      return after.endpoints == before.endpoints && after.skew() <= before.skew() + kTimingEpsilonNs;
    case Objective::kLateSubtree:
      return after.skew() <= before.skew() + kTimingEpsilonNs
             && std::ranges::all_of(std::views::iota(0U, 4U),
                                    [&](unsigned edge) { return !present(before.valid, edge) || after.min[edge] >= before.min[edge] - kTimingEpsilonNs; })
             && (improvesLateEdge(before, after, useful_delay_ns) || improvesLateEdge(old_focus, new_focus, useful_delay_ns));
    case Objective::kDownsize:
      for (std::size_t state = 2; state < 4; ++state) {
        if (present(new_focus.valid, state)
            && new_focus.max[state] + std::max(0.0, new_focus.max[state] - old_focus.max[state]) >= before.max[state] - kTimingEpsilonNs) {
          return false;
        }
      }
      return true;
    case Objective::kFinalDownsize:
    case Objective::kSlewFundingDownsize:
      if (old_focus.valid != new_focus.valid) {
        return false;
      }
      for (std::size_t state = 2U; state < new_focus.max.size(); ++state) {
        if (!present(new_focus.valid, state)) {
          continue;
        }
        const double sensitivity = new_focus.max[state] - old_focus.max[state];
        if (sensitivity > kTimingEpsilonNs && new_focus.max[state] + sensitivity >= before.max[state] - kTimingEpsilonNs) {
          return false;
        }
      }
      return true;
    case Objective::kRecovery:
    case Objective::kFinalMerge:
      return true;
    case Objective::kBalance:
      return after.skew() <= before.skew() + kTimingEpsilonNs
             && (after.skew() < before.skew() - kTimingEpsilonNs || after.latest() < before.latest() - kTimingEpsilonNs
                 || new_focus.skew() < old_focus.skew() - kTimingEpsilonNs || new_focus.latest() < old_focus.latest() - kTimingEpsilonNs);
    case Objective::kPadding:
      // Each padded branch has its own timing bounds. A wider window in
      // the early region can still shrink the whole clock's skew.
      return after.skew() <= before.skew() + kTimingEpsilonNs;
    case Objective::kCoalesce:
      return after.skew() <= before.skew() + kTimingEpsilonNs && new_focus.skew() <= old_focus.skew() + kTimingEpsilonNs;
    case Objective::kStraighten:
      return new_wire < old_wire - kElectricalEpsilon && before.preservesDelaySkewBudget(after) && new_focus.skew() <= old_focus.skew() + kTimingEpsilonNs
             && noLater(old_focus, new_focus);
    case Objective::kPolish:
      return new_wire < old_wire - kElectricalEpsilon && after.skew() <= before.skew() + kTimingEpsilonNs
             && new_focus.skew() <= old_focus.skew() + kTimingEpsilonNs && noLater(old_focus, new_focus);
    case Objective::kPinAccess:
      return new_utilization < old_utilization && new_wire <= old_wire + kElectricalEpsilon && after.skew() <= before.skew() + kTimingEpsilonNs;
    case Objective::kSourceLoad:
      return new_utilization < old_utilization - kElectricalEpsilon && after.skew() <= before.skew() + kTimingEpsilonNs
             && new_wire <= old_wire + kElectricalEpsilon;
    case Objective::kLoadedSlewMargin:
    case Objective::kMargin:
    case Objective::kMaterializedMargin:
      return false;
  }
  return false;
}

struct RepriceAffectedNets
{
  template <class Context, class ContextType, class TrialType>
  static auto run(Context& c, ContextType& ctx, TrialType& trial)
  {
    const auto length_limit = [&](const Branch& branch) -> double {
      const auto* master = c.masterTiming(branch);
      return master == nullptr ? std::numeric_limits<double>::infinity() : master->wireLimitUm(DrivesOnlyTerminals(branch, c.nodes));
    };
    std::vector<std::pair<std::size_t, NodeId>> ordered_nets;
    for (const auto id : ctx.affected) {
      if (c.nodes[id].active) {
        ordered_nets.emplace_back(c.depth(id), id);
      } else if (ctx.objective == Objective::kLateSubtree || ctx.objective == Objective::kTrunkRecenter) {
        ctx.old_wire += ctx.previous.at(id)->wire_cap_pf;
      }
    }
    std::ranges::sort(ordered_nets);

    const auto checkpoint = c.environment.checkpoint;
    const bool pipeline = checkpoint != Checkpoint::kInitial;
    const bool recovery = isRecovery(ctx.objective);
    // Funding and final downsizing price the actual load response, slew and
    // directed path budgets, including for wire-dominated trunks.
    // An early skew edit explicitly wants the added delay and prices the
    // weaker driver and its supply against projected cap and slew limits.
    const bool early_trunk_balance = checkpoint == Checkpoint::kSkewBalance && ctx.objective == Objective::kEarlyDownsize && c.connected_paths
                                     && !c.environment.independent_routes && c.environment.routing->hasPinAccessObstructions();
    if (pipeline && recovery && !isFinalDownsize(ctx.objective) && !early_trunk_balance && ctx.focus < trial.original_size) {
      const auto& previous = trial.original(ctx.focus);
      const bool reduces_drive = previous.driverData().cell != c.nodes[ctx.focus].driverData().cell;
      if (reduces_drive && IsSupplyBranch(previous, c.nodes) && c.wireDominates(ctx.focus, previous.driverData().route_load_pf)) {
        c.downsize_reason = "recovery.wire_dominated";
        return c.kRecovery;
      }
    }
    const bool balancing = ctx.objective == Objective::kBalance || ctx.objective == Objective::kPadding;
    const bool downsizing = ctx.objective == Objective::kDownsize || ctx.objective == Objective::kEarlyDownsize || isFinalDownsize(ctx.objective);
    const bool has_downsize_workpoint = downsizing && c.masterTiming(c.nodes[ctx.focus]) != nullptr;
    if (downsizing && c.environment.timing != nullptr && !has_downsize_workpoint) {
      c.downsize_reason = "output_slew.missing_workpoint";
      return c.kOutputSlew;
    }
    const auto downsize_parent = downsizing ? c.nodes[ctx.focus].parent : kNoNode;
    for (const auto& [level, id] : ordered_nets) {
      auto& node = c.nodes[id];
      const auto* master = c.masterTiming(node);
      const bool terminal_net = master && master->hasOperatingLimits() && DrivesOnlyTerminals(node, c.nodes);
      const double workpoint_slew = master == nullptr ? c.environment.robust_slew_limit_ns : master->slewLimitNs(terminal_net);
      const bool existed = id < trial.original_size;
      const bool changed_load = ctx.primary.contains(id);
      trial.save(id);
      const auto& old = trial.original(id);
      const auto base = ctx.previous.find(id);
      const auto timing = c.price(id, ctx.sizing_cache);
      if (!timing) {
        return c.kAfterTiming;
      }
      if (node.driverData().children.size() > node.driverData().fanout_limit || (changed_load && (!node.edit_net || node.driverData().children.empty()))) {
        return c.kNet;
      }
      // Once the ordinary pass has stalled, use the actual pin and
      // Liberty limits for the entire candidate, including its supply.
      // The preferred workpoint is not a DRV. All hard limits, affected
      // output and input transitions and the projected load still apply.
      const bool retry_electrical = checkpoint == Checkpoint::kElectricalClosure && c.environment.row_repair && ctx.objective == Objective::kMaterializedMargin;
      const auto record_slew = [&](NodeId node_id, std::size_t edge, double before, double after, double limit, double modeled) {
        if (ctx.sizing_cache != nullptr && ctx.sizing_cache->slew_rejection != nullptr) {
          *ctx.sizing_cache->slew_rejection = {id, node_id, edge, before, after, limit, modeled};
        }
      };
      const bool mixed_balance = checkpoint == Checkpoint::kSkewBalance && !c.environment.independent_routes && c.connected_paths
                                 && (ctx.objective == Objective::kPadding || ctx.objective == Objective::kLateSubtree);
      const bool use_design_limits = (ctx.strict_recovery && id == ctx.focus) || retry_electrical || mixed_balance;
      const bool certify_skew_drive = early_trunk_balance && id == ctx.focus;
      // All refinement phases share the site certificate. Preserve
      // headroom on collateral nets too. Compare deficits to the old
      // master, not to a new limit applied retroactively to the parent.
      if (node.generated && master && master->hasOperatingLimits() && (changed_load || !existed || (downsizing && id == ctx.focus))) {
        const auto* previous = existed && old.driver() ? c.masterTiming(old) : nullptr;
        const bool baseline = previous && previous->hasOperatingLimits() && base != ctx.previous.end();
        const bool recover = downsizing && id == ctx.focus;
        const bool old_leaf = baseline && DrivesOnlyTerminals(old, c.nodes);
        const auto cap_deficit = baseline && !recover ? std::max(0.0, base->second->operating_load_pf - previous->loadLimitPf(old_leaf)) : 0.0;
        const auto slew_deficit = baseline && !recover ? std::max(0.0, base->second->operating_slew_ns - previous->operatingLimitNs(old_leaf)) : 0.0;
        // Materialized electrical closure must still be able to eliminate
        // a real DRV. Its native and projected checks below remain binding.
        if (!retry_electrical && !mixed_balance) {
          if (timing->operating_load_pf > master->loadLimitPf(terminal_net) + cap_deficit + kElectricalEpsilon) {
            c.downsize_reason = "cap.operating";
            return c.kTrunkCap;
          }
          if (timing->operating_slew_ns > master->operatingLimitNs(terminal_net) + slew_deficit + kElectricalEpsilon) {
            c.downsize_reason = "output_slew.operating";
            return c.kOutputSlew;
          }
        }
      }
      const bool protect_trunk_drive = checkpoint == Checkpoint::kPowerAreaRecovery && downsizing && id == ctx.focus && RequiresDetailedTrunkCap(node, c.nodes);
      if (protect_trunk_drive && c.environment.independent_routes && old.driverData().cell != nullptr && node.driverData().cell != nullptr) {
        const auto projected = std::max(timing->timing_cap_pf, timing->projected_load_pf);
        const auto before = c.loadResponse(old, *old.driverData().cell, timing->timing_cap_pf, projected);
        const auto after = c.loadResponse(node, *node.driverData().cell, timing->timing_cap_pf, projected);
        if (!before || !after || after->delay_penalty_ns > before->delay_penalty_ns + kTimingEpsilonNs) {
          c.downsize_reason = "recovery.load_response";
          return c.kRecovery;
        }
      }
      const bool certify_projected_load
          = pipeline
            && (ctx.objective == Objective::kMaterializedMargin || ctx.objective == Objective::kLoadedSlewMargin || ctx.objective == Objective::kTrunkSizing
                || ctx.objective == Objective::kTrunkHeadroom || ctx.objective == Objective::kTrunkRecenter || ctx.objective == Objective::kLateSubtree);
      double max_length = use_design_limits || certify_projected_load ? std::numeric_limits<double>::infinity() : length_limit(node);
      if (base != ctx.previous.end() && (ctx.objective == Objective::kTrunkSizing || base->second->wirelength_um > length_limit(old))) {
        // Sizing an existing trunk may keep its current reach. Its resized
        max_length = std::max(max_length, base->second->wirelength_um);
      }
      const auto old_pin_access_detours = base == ctx.previous.end() ? 0U : base->second->pin_access_detours;
      const bool repair_route = pipeline && ctx.objective == Objective::kMaterializedMargin;
      if (timing->wirelength_um > max_length || (!repair_route && timing->pin_access_detours > old_pin_access_detours)
          || (changed_load && !repair_route && !c.environment.independent_routes && c.environment.routing->hasPinAccessObstructions()
              && !trial.preservesPinAccess(id))) {
        return c.kRoute;
      }
      const double cap
          = base == ctx.previous.end() ? timing->cap_pf : std::max(timing->cap_pf, old.driverData().cap_pf + timing->cap_pf - base->second->cap_pf);
      const double timing_cap
          = base == ctx.previous.end()
                ? (existed && old.driverData().route_load_pf > 0.0 && timing->timing_cap_pf == 0.0 ? old.driverData().timingAtRoute(timing->projected_load_pf)
                                                                                                   : timing->timing_cap_pf)
                : std::max(timing->timing_cap_pf, old.driverData().timing_cap_pf + timing->timing_cap_pf - base->second->timing_cap_pf);
      const double previous_cap = existed ? std::max(old.driverData().cap_pf, old.driverData().timing_cap_pf) : 0.0;
      const double next_cap = std::max(cap, timing_cap);
      if (node.driverData().driver_cap_limit_pf) {
        node.editDriver().cap_limit_pf = *node.driverData().driver_cap_limit_pf;
        if (!node.driverData().driver_cap_forced) {
          for (const auto child : node.driverData().children) {
            node.editDriver().cap_limit_pf
                = std::min(node.driverData().cap_limit_pf, c.nodes[child].inputData().receiver_cap_limit_pf.value_or(node.driverData().cap_limit_pf));
          }
        }
      }
      if (master != nullptr && node.generated) {
        node.editDriver().cap_limit_pf = std::min(node.driverData().cap_limit_pf, master->hard_cap_pf);
      }
      if (changed_load) {
        const bool trunk = IsSupplyBranch(node, c.nodes);
        node.editDriver().route_load_pf = pipeline || trunk ? timing->projected_load_pf : 0.0;
        node.editDriver().route_load_reserve_pf = node.generated ? timing->route_load_reserve_pf : 0.0;
        if (checkpoint == Checkpoint::kPowerAreaRecovery && !trunk && RequiresDetailedLeafCap(node, c.nodes) && base != ctx.previous.end()
            && timing->projected_load_pf > std::max(base->second->projected_load_pf, node.driverData().cap_limit_pf) + kElectricalEpsilon) {
          return c.kTrunkCap;
        }
        if (ctx.objective == Objective::kTrunkHeadroom && trunk && base != ctx.previous.end()) {
          const auto cap_limit = node.driverData().cap_limit_pf;
          const auto previous_projection = base->second->projected_load_pf;
          const auto projection = timing->projected_load_pf;
          // Keep the redistributed wire from increasing an exposed trunk's
          // actual cap, even if its estimated routing exposure improves.
          if ((id == ctx.focus && timing->projected_load_pf > base->second->projected_load_pf + kElectricalEpsilon)
              || (id != ctx.focus && projection > std::max(cap_limit, previous_projection) + kElectricalEpsilon)) {
            return c.kTrunkCap;
          }
        }
        if (!within(old.driverData().route_load_pf, node.driverData().route_load_pf, node.driverData().cap_limit_pf, ctx.objective)) {
          if (ctx.sizing_cache != nullptr) {
            ctx.sizing_cache->rejected_trunk = id;
          }
          return c.kTrunkCap;
        }
      }
      const bool cap_repair
          = (ctx.objective == Objective::kMargin || ctx.objective == Objective::kMaterializedMargin) && existed && previous_cap > old.driverData().cap_limit_pf;
      if (next_cap > node.driverData().cap_limit_pf && (!cap_repair || next_cap >= previous_cap - kElectricalEpsilon)) {
        return c.kCap;
      }
      node.editDriver().cap_pf = cap;
      node.editDriver().timing_cap_pf = timing_cap;
      double recovery_slew_limit = workpoint_slew;
      if (const auto critical = ctx.critical_drivers.find(id);
          master == nullptr && recovery && critical != ctx.critical_drivers.end() && c.wireDominates(id, cap)) {
        recovery_slew_limit = c.loadedSlewLimit(critical->second);
      }
      // Source load moves trade wire between the port net and the moved root.
      if (ctx.source == kNoNode || id == ctx.source || id == ctx.focus) {
        ctx.old_wire += base == ctx.previous.end() ? 0.0 : base->second->wire_cap_pf;
        ctx.new_wire += timing->wire_cap_pf;
      }
      const bool protects_robust_slew = recovery || (balancing && existed) || (ctx.source != kNoNode && (id == ctx.source || id == ctx.focus));
      const bool certify_sizing
          = checkpoint == Checkpoint::kDelayReduction && (ctx.objective == Objective::kTrunkSizing || ctx.objective == Objective::kLoadedSlewMargin);
      const bool certify_electrical_geometry = c.environment.independent_routes && checkpoint == Checkpoint::kElectricalClosure
                                               && (ctx.objective == Objective::kMaterializedMargin || ctx.objective == Objective::kTrunkRecenter);
      const bool protects_slew_target = c.environment.slew_target_ns > 0.0 && ctx.objective != Objective::kMargin && ctx.objective != Objective::kSlewMargin
                                        && !certify_sizing && !certify_electrical_geometry;
      node.editDriver().output_slew
          = base == ctx.previous.end() ? timing->output_slew : anchoredSlew(timing->output_slew, old.driverData().output_slew, base->second->output_slew);
      for (std::size_t edge = 0; edge < node.driverData().output_slew.values.size(); ++edge) {
        if (!present(node.driverData().output_slew.valid, edge)) {
          continue;
        }
        const double slew = node.editDriver().output_slew.values[edge];
        const double old_slew = old.driverData().output_slew.values[edge];
        if (downsizing && id == ctx.focus && !certify_skew_drive && master != nullptr && slew > workpoint_slew + kElectricalEpsilon) {
          c.downsize_reason = "output_slew.workpoint";
          return c.kOutputSlew;
        }
        if (edge >= 2U) {
          const double robust_limit = c.environment.robust_slew_limit_ns;
          if (!existed && slew > robust_limit + kElectricalEpsilon) {
            ctx.insertion_exceeds_robust_slew = true;
          }
          // Repricing an unchanged output load only propagates the new input
          // waveform. Compare that collateral change at timing resolution.
          const double slew_epsilon = ctx.objective == Objective::kPadding && !changed_load ? kTimingEpsilonNs : kElectricalEpsilon;
          if (downsizing && !certify_skew_drive && slew > std::max(workpoint_slew, old_slew) + slew_epsilon) {
            c.downsize_reason = "output_slew.workpoint";
            return c.kOutputSlew;
          }
          if (!use_design_limits && protects_robust_slew && slew > std::max(recovery_slew_limit, old_slew) + slew_epsilon) {
            c.downsize_reason = "output_slew.workpoint";
            return c.kOutputSlew;
          }
          if (!use_design_limits && protects_slew_target && existed && slew > std::max(c.environment.slew_target_ns, old_slew) + slew_epsilon) {
            c.downsize_reason = "output_slew.workpoint";
            return c.kOutputSlew;
          }
        }
        const bool falling = (edge & 1U) != 0U;
        const double new_limit = node.outputLimitNs(falling);
        const double previous_slew = existed && old_slew > old.outputLimitNs(falling) ? old_slew : std::min(old_slew, new_limit);
        if (!within(previous_slew, slew, new_limit, ctx.objective)) {
          record_slew(id, edge, old_slew, slew, new_limit, timing->output_slew.values[edge]);
          c.downsize_reason = "output_slew.hard_limit";
          return c.kOutputSlew;
        }
        if (protect_trunk_drive && edge >= 2U) {
          const double projected = present(timing->projected_output_slew.valid, edge)
                                       ? slew + timing->projected_output_slew.values[edge] - timing->output_slew.values[edge]
                                       : slew;
          const double workpoint = c.environment.independent_routes ? c.loadedSlewLimit(0.0) : c.environment.robust_slew_limit_ns;
          const auto si_limit = std::min({new_limit, workpoint_slew, workpoint});
          if (projected > si_limit + kElectricalEpsilon) {
            c.downsize_reason = "output_slew.projected_workpoint";
            return c.kOutputSlew;
          }
        }
        if (pipeline && present(timing->projected_output_slew.valid, edge)) {
          const double delta = timing->projected_output_slew.values[edge] - timing->output_slew.values[edge];
          const double baseline = base == ctx.previous.end() ? 0.0 : base->second->projected_output_slew.values[edge];
          const double projected = std::max(slew + delta, timing->distributed_projected_slew.values[edge]);
          if (!within(baseline, projected, new_limit, ctx.objective)) {
            record_slew(id, edge, baseline, projected, new_limit, timing->distributed_projected_slew.values[edge]);
            c.downsize_reason = "output_slew.distributed_projected";
            return c.kOutputSlew;
          }
        }
      }
      // Saving a child may grow the flat snapshot vector. The old
      // driver's separately owned data remains stable across those moves.
      const auto& old_driver = old.driverData();
      for (std::size_t state = 0; state < timing->output_delay.size(); ++state) {
        node.editDriver().output_delay[state]
            = timing->output_delay[state] + (base == ctx.previous.end() ? 0.0 : old_driver.output_delay[state] - base->second->output_delay[state]);
      }
      for (std::size_t k = 0; k < node.driverData().children.size(); ++k) {
        const auto child = node.editDriver().children[k];
        const auto& old_child = trial.original(child);
        const Signal* reference = nullptr;
        if (existed && base != ctx.previous.end()) {
          const auto& old_children = old_driver.children;
          if (k < old_children.size() && old_children[k] == child) {
            reference = &base->second->children[k];
          } else if (const auto predecessor = std::ranges::find(old_children, child); predecessor != old_children.end()) {
            reference = &base->second->children[static_cast<std::size_t>(predecessor - old_children.begin())];
          }
        }
        Signal signal = timing->children[k];
        signal.valid &= old_child.signal.valid;
        const auto old_electrical = old_child.signal.electricalSlew();
        if (child < trial.original_size && old_electrical.valid == 0U) {
          signal.worst_slew = {};
        } else if (reference != nullptr) {
          const bool unchanged_net = retry_electrical && !changed_load && timing->timing_cap_pf == base->second->timing_cap_pf
                                     && timing->wirelength_um == base->second->wirelength_um;
          signal.worst_slew = anchoredSlew(signal.worst_slew, old_electrical, reference->worst_slew, unchanged_net);
        }
        if (reference != nullptr) {
          for (std::size_t state = 0; state < signal.arrival.size(); ++state) {
            if (!present(signal.valid, state)) {
              continue;
            }
            if (signal.falling[state] != old_child.signal.falling[state] || reference->falling[state] != old_child.signal.falling[state]) {
              // The measured winner used a different polarity from the modeled input waveform.
              signal.arrival[state] = old_child.signal.arrival[state];
              signal.slew[state] = old_child.signal.slew[state];
              signal.falling[state] = old_child.signal.falling[state];
              continue;
            }
            signal.arrival[state] += old_child.signal.arrival[state] - reference->arrival[state];
            // The connected early-skew objective checks the recomputed
            // endpoint floor after both interacting nets have settled.
            const bool protect_sibling
                = !early_trunk_balance && id == downsize_parent && child != ctx.focus && (ctx.objective == Objective::kDownsize || state >= 2U);
            const bool protect_merge_branch = ctx.objective == Objective::kRecovery && changed_load;
            const double direct_advance = old_child.signal.arrival[state] - signal.arrival[state];
            if ((protect_sibling || protect_merge_branch) && direct_advance > kTimingEpsilonNs
                && present(ctx.before.valid & old_child.localWindow().valid & signal.valid, state)) {
              // Use the incumbent branch and path before any speculative
              // repricing, including a change to the receiving cell's slew.
              double earliest = old_child.localWindow().min[state];
              for (auto ancestor = child; ancestor != kNoNode; ancestor = trial.original(ancestor).parent) {
                earliest += trial.original(ancestor).signal.arrival[state];
              }
              if (earliest - direct_advance < ctx.before.min[state] - kTimingEpsilonNs) {
                c.downsize_reason = "recovery.early_edge";
                return c.kRecovery;
              }
            }
            // Apply the modeled delta to the measured nominal waveform. A
            // zero-delta edit must retain the measured slew even when the
            // local RC estimate is slower. Electrical checks still use the
            // separately bounded worst-case slew.
            signal.slew[state] = std::max(0.0, old_child.signal.slew[state] + signal.slew[state] - reference->slew[state]);
          }
        }
        const auto electrical = signal.electricalSlew();
        const bool trunk_child = c.nodes[child].generated && c.nodes[child].driver();
        const double child_slew_epsilon = ctx.objective == Objective::kPadding && !changed_load ? kTimingEpsilonNs : kElectricalEpsilon;
        for (std::size_t edge = 0; edge < electrical.values.size(); ++edge) {
          const bool falling = (edge & 1U) != 0U;
          const double old_input_slew_limit = old_child.inputLimitNs(falling);
          const double input_slew_limit = c.nodes[child].inputLimitNs(falling);
          const double slew = electrical.values[edge];
          const double old_slew = old_electrical.values[edge];
          if (!present(electrical.valid, edge)) {
            continue;
          }
          if (edge >= 2U && trunk_child) {
            const double wire_slew_limit = RobustTrunkWireSlewLimit(ctx.insertion == nullptr ? workpoint_slew : c.environment.robust_slew_limit_ns);
            const double driver_slew = present(node.driverData().output_slew.valid, edge) ? node.editDriver().output_slew.values[edge] : 0.0;
            const double wire_slew = std::max(0.0, slew - driver_slew);
            const double old_driver_slew = reference != nullptr && present(old_driver.output_slew.valid, edge) ? old_driver.output_slew.values[edge] : 0.0;
            const double old_wire_slew = reference != nullptr ? std::max(0.0, old_slew - old_driver_slew) : 0.0;
            if (child >= trial.original_size && wire_slew > wire_slew_limit + kElectricalEpsilon) {
              ctx.insertion_exceeds_robust_slew = true;
            }
            if (!use_design_limits && !ctx.repair && (changed_load || reference == nullptr) && child < trial.original_size
                && wire_slew > std::max(wire_slew_limit, old_wire_slew) + child_slew_epsilon) {
              return c.kInputSlew;
            }
          }
          if (!within(old_slew > old_input_slew_limit ? old_slew : std::min(input_slew_limit, old_slew), slew, input_slew_limit, ctx.objective)
              || (downsizing && !has_downsize_workpoint && edge >= 2U && slew > std::max(c.environment.robust_slew_limit_ns, old_slew) + kElectricalEpsilon)
              || (!use_design_limits && protects_slew_target && child < trial.original_size
                  && slew > std::max(c.environment.slew_target_ns, old_slew) + kElectricalEpsilon)) {
            record_slew(child, edge, old_slew, slew, input_slew_limit, timing->children[k].electricalSlew().values[edge]);
            return c.kInputSlew;
          }
        }
        trial.save(child);
        c.nodes[child].signal = signal;
      }
    }
    return c.kNone;
  }
};

}  // namespace

auto ClockTreeModel::repriceAffectedNets(EditContext& ctx, Trial& trial) -> EditRejection
{
  struct RepriceContext
  {
    using PriceResult = decltype(std::declval<const ClockTreeModel&>().price(std::declval<NodeId>(), std::declval<SizingCache*>()));
    using Rejection = EditRejection;
    std::vector<Branch>& nodes;
    const ClockOptEnv& environment;
    bool connected_paths;
    std::string_view& downsize_reason;
    Rejection kRecovery;
    Rejection kOutputSlew;
    Rejection kTrunkCap;
    Rejection kRoute;
    Rejection kCap;
    Rejection kInputSlew;
    Rejection kNone;
    Rejection kNet;
    Rejection kAfterTiming;
    std::function<std::size_t(NodeId)> depth;
    std::function<const MasterTiming*(const Branch&)> masterTiming;
    std::function<bool(NodeId, double)> wireDominates;
    std::function<std::optional<CouplingResponse>(const Branch&, const FastStaLibertyCell&, double, double)> loadResponse;
    std::function<double(double)> loadedSlewLimit;
    std::function<PriceResult(NodeId, SizingCache*)> price;
  };
  RepriceContext context{_nodes,
                         *_environment,
                         hasConnectedClockPaths(),
                         _downsize_reason,
                         EditRejection::kRecovery,
                         EditRejection::kOutputSlew,
                         EditRejection::kTrunkCap,
                         EditRejection::kRoute,
                         EditRejection::kCap,
                         EditRejection::kInputSlew,
                         EditRejection::kNone,
                         EditRejection::kNet,
                         EditRejection::kAfterTiming,
                         [this](NodeId id) { return depth(id); },
                         [this](const Branch& branch) { return masterTiming(branch); },
                         [this](NodeId id, double cap_pf) { return wireDominates(id, cap_pf); },
                         [](const Branch& stage, const FastStaLibertyCell& cell, double from_pf, double to_pf) {
                           return ClockTreeModel::loadResponse(stage, cell, from_pf, to_pf);
                         },
                         [this](double late_slack_ns) { return loadedSlewLimit(late_slack_ns); },
                         [this](NodeId id, SizingCache* cache) { return price(id, cache); }};
  return RepriceAffectedNets::run(context, ctx, trial);
}

}  // namespace icts::optimization
