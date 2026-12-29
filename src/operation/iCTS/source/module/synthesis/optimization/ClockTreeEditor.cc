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
/** @file ClockTreeEditor.cc @brief Electrical validation and rollback of local clock edits. */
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

[[maybe_unused]] auto within(double before, double after, double limit, Objective objective) -> bool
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

[[maybe_unused]] auto anchoredSlew(ElectricalSlew modeled, const ElectricalSlew& measured, const ElectricalSlew& baseline, bool unchanged_net = false)
    -> ElectricalSlew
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

auto improves(Objective objective, const TimingWindow& before, const TimingWindow& after, const TimingWindow& old_focus, const TimingWindow& new_focus,
              double old_utilization, double new_utilization, double old_wire, double new_wire, double useful_delay_ns, bool before_skew_balance) -> bool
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

}  // namespace

auto ClockTreeModel::adjacentPinAccessCrossingUm(NodeId id, Point<int> output) const -> double
{
  const auto& node = _nodes[id];
  const auto& routing = *_environment->routing;
  const auto input = node.input + (output - node.driverData().output);
  double crossing = node.parent == kNoNode ? 0.0 : routing.pinAccessCrossingUm(_nodes[node.parent].driverData().output, input);
  for (const auto child : node.driverData().children) {
    crossing += routing.pinAccessCrossingUm(output, _nodes[child].input);
  }
  return crossing;
}

auto ClockTreeModel::objectiveValue(NodeId id, NodeId source, Objective objective, bool repair) const -> std::optional<double>
{
  const auto& node = _nodes[id];
  if (objective == Objective::kSourceLoad) {
    return std::max(_nodes[source].driverData().cap_pf, _nodes[source].driverData().timing_cap_pf);
  }
  if (objective == Objective::kSlewMargin) {
    return lateOutputSlew(id);
  }
  if (objective == Objective::kLoadedSlewMargin) {
    const auto response = routeLoadResponse(id, *node.driverData().cell);
    if (!response) {
      return std::nullopt;
    }
    return _environment->checkpoint == Checkpoint::kDelayReduction ? response->projected_delay_ns : response->delay_penalty_ns;
  }
  if (objective == Objective::kCriticalMargin) {
    return node.driverData().timing_cap_pf / node.driverData().cap_limit_pf;
  }
  if (objective == Objective::kTrunkHeadroom) {
    const auto timing = price(id);
    return timing ? std::optional{timing->projected_load_pf} : std::nullopt;
  }
  if (objective == Objective::kTrunkRecenter) {
    const auto extension
        = [&](NodeId stage) { return _environment->checkpoint == Checkpoint::kElectricalClosure || !leaf(stage) ? DriverExteriorDbu(_nodes, stage) : 0.0; };
    return extension(id) + (node.parent == kNoNode ? 0.0 : extension(node.parent));
  }
  if (objective == Objective::kPinAccess) {
    return adjacentPinAccessCrossingUm(id, node.driverData().output);
  }
  const double electrical_ratio = utilization(id, !repair);
  return objective == Objective::kMargin && !repair
             ? std::max(electrical_ratio, std::max(node.driverData().timing_cap_pf, node.driverData().route_load_pf) / node.driverData().cap_limit_pf)
             : electrical_ratio;
}

auto ClockTreeModel::collectAffectedNets(const std::vector<std::pair<NodeId, Branch>>& replacements, Objective objective, Trial& trial,
                                         std::set<NodeId>& primary, std::set<NodeId>& affected) const -> void
{
  // A pin change affects its upstream net. A load or driver change affects its
  // own net. Reprice one receiving stage below those nets for slew sensitivity.
  for (const auto& [id, next] : replacements) {
    if (id == _nodes.size()) {
      primary.insert(id);
      continue;
    }
    const auto& old = _nodes[id];
    if ((objective == Objective::kLateSubtree || objective == Objective::kTrunkRecenter) && old.driver() && !next.active) {
      primary.insert(id);
    }
    if (old.driver() && next.active
        && (old.driverData().children != next.driverData().children || old.driverData().output != next.driverData().output
            || old.driverData().cell != next.driverData().cell)) {
      primary.insert(id);
    }
    if (old.parent != kNoNode && next.active
        && (old.input != next.input || old.inputData().pin_cap_pf != next.inputData().pin_cap_pf || old.driverData().cell != next.driverData().cell)) {
      primary.insert(old.parent);
    }
    trial.roots.insert(root(id));
  }
  affected = primary;
  for (const auto driver : primary) {
    if (driver < _nodes.size()) {
      for (const auto child : _nodes[driver].driverData().children) {
        if (_nodes[child].driver() && _nodes[child].driverData().cell != nullptr) {
          affected.insert(child);
        }
      }
    }
  }
  if (isRecovery(objective) || objective == Objective::kLateSubtree || objective == Objective::kTrunkRecenter) {
    // A moved receiver sees the keeper's waveform. It is absent from the
    // keeper's incumbent load list, but its output timing also needs repricing.
    for (const auto& [id, next] : replacements) {
      if (id < _nodes.size() && next.active && next.driver() && next.driverData().cell != nullptr && next.parent != _nodes[id].parent) {
        affected.insert(id);
      }
    }
  }
}

auto ClockTreeModel::mainWindow(NodeId id) const -> TimingWindow
{
  TimingWindow result;
  const auto include = [&](NodeId child) {
    // A slot from an older proposal is valid only if this same node has
    // already been visited in the current child-before-parent order.
    const auto slot = _main_slots[child];
    const auto& window = slot < _main_trial.size() && _ready_nodes[slot] == child ? _main_trial[slot] : _main_windows[child];
    if (window.endpoints != 0U) {
      const auto& signal = _nodes[child].signal;
      auto downstream = window;
      downstream.valid &= signal.valid;
      result.include(downstream, signal.arrival);
    }
  };
  if (id == kNoNode) {
    for (auto root : _active_roots) {
      include(root);
    }
  } else {
    if (id < _main_sinks.size() && _main_sinks[id]) {
      constexpr unsigned late_edges = (1U << 2U) | (1U << 3U);
      result.valid = _nodes[id].signal.valid & late_edges;
      result.endpoints = 1U;
    }
    for (auto child : _nodes[id].driverData().children) {
      include(child);
    }
  }
  return result;
}

auto ClockTreeModel::proposeMainWindow() -> TimingWindow
{
  // Never write speculative timing into the committed cache. Dropping
  // the overlay on rejection (or after a sizing probe) needs no undo walk.
  _main_trial.clear();
  if (_main_slots.size() < _nodes.size()) {
    _main_slots.resize(_nodes.size(), kNoNode);
    _main_windows.resize(_nodes.size());
  }
  for (const auto id : _ready_nodes) {
    _main_slots[id] = _main_trial.size();
    _main_trial.push_back(mainWindow(id));
  }
  return mainWindow(kNoNode);
}

auto ClockTreeModel::preservesMainWindow(const TimingWindow& next, Objective objective) const -> bool
{
  if (_environment->checkpoint == Checkpoint::kPowerAreaRecovery || _environment->checkpoint == Checkpoint::kPolish) {
    return next.endpoints == _main_current.endpoints && (next.valid & (1U << 2U)) && next.max[2] - next.min[2] <= _main_skew_limit + kTimingEpsilonNs;
  }
  const double limit = objective == Objective::kSlewFundingDownsize ? std::min(_main_skew_limit, _main_current.skew()) : _main_skew_limit;
  return next.endpoints == _main_current.endpoints && _main_current.preservesDelaySkewBudget(next) && next.skew() <= limit + kTimingEpsilonNs
         && next.latest() <= _main_current.latest() + kTimingEpsilonNs;
}

auto ClockTreeModel::recomputeDirtyWindows(const EditContext& ctx, Trial& trial) -> void
{
  ++_timing_revision;
  // Keep dense child counts across trials and reset only visited slots.
  // Each ancestor enters the work list once, independent of fanout.
  constexpr auto unseen = std::numeric_limits<std::uint32_t>::max();
  auto& pending = _pending_children;
  auto& dirty = _dirty_nodes;
  auto& ready = _ready_nodes;
  if (pending.size() < _nodes.size()) {
    pending.resize(_nodes.size(), unseen);
  }
  dirty.clear();
  ready.clear();
  const auto mark_ancestors = [&](NodeId id) {
    while (id != kNoNode && pending[id] == unseen) {
      pending[id] = 0U;
      dirty.push_back(id);
      id = _nodes[id].parent;
    }
  };
  for (const auto& [id, old] : trial.saved) {
    if (_nodes[id].active) {
      mark_ancestors(id);
    }
  }
  for (const auto& [id, next] : ctx.replacements) {
    if (id >= trial.original_size) {
      mark_ancestors(id);
    }
  }
  for (const auto id : dirty) {
    if (const auto parent = _nodes[id].parent; parent != kNoNode) {
      ++pending[parent];
    }
  }
  for (const auto id : dirty) {
    if (pending[id] == 0U) {
      ready.push_back(id);
    }
  }
  trial.saved_windows.reserve(dirty.size());
  for (std::size_t i = 0U; i < ready.size(); ++i) {
    const auto id = ready[i];
    trial.saveWindow(id);
    _nodes[id].setLocalWindow(recalculate(id));
    _nodes[id].timing_revision = _timing_revision;
    pending[id] = unseen;
    const auto parent = _nodes[id].parent;
    if (parent != kNoNode && --pending[parent] == 0U) {
      ready.push_back(parent);
    }
  }
  for (const auto id : trial.roots) {
    indexRoot(id, true);
  }
}

auto ClockTreeModel::evaluateEditAcceptance(const EditContext& ctx, const TimingWindow& after, const Branch& old_stage) -> bool
{
  const auto checkpoint = _environment->checkpoint;
  const bool timed = hasConnectedClockPaths();
  const bool connected = checkpoint == Checkpoint::kSkewBalance && timed;
  auto timing_before = ctx.before;
  if (connected && ctx.objective == Objective::kPadding && _environment->padding_depth_limit) {
    timing_before.generated_depth = *_environment->padding_depth_limit;
  }
  if ((_environment->preserve_closure_depth && after.generated_depth > ctx.before.generated_depth)
      || !PreservesCheckpointTiming(checkpoint, timing_before, after, timed && !connected ? std::numeric_limits<double>::infinity() : _environment->target_ns)
      || (_retained_skew_bound_ns && after.skew() > *_retained_skew_bound_ns + kTimingEpsilonNs)
      || (connected && after.skew() > ctx.before.skew() + kTimingEpsilonNs)) {
    return false;
  }
  const bool trunk_upsize = ctx.objective == Objective::kTrunkSizing || ctx.objective == Objective::kLoadedSlewMargin;
  const bool protects_early_edges = checkpoint == Checkpoint::kDelayReduction && trunk_upsize && !_environment->independent_routes
                                    && _environment->routing->hasPinAccessObstructions() && ctx.before.skew() > _environment->target_ns;
  if (protects_early_edges && !ctx.before.preservesEarlyEdges(after)) {
    return false;
  }
  for (const auto& [id, limit] : ctx.route_limits) {
    if (_nodes[id].active && !noLater(limit, exposedLateWindow(id))) {
      if (isFinalDownsize(ctx.objective)) {
        _downsize_reason = "objective.route_no_later";
      }
      return false;
    }
  }
  const double useful_delay_ns = kTimingEpsilonNs;
  const auto exceeds_padding_limit
      = [&](NodeId id) -> bool { return !ctx.padding_limits.empty() && !noLater(ctx.padding_limits[id], routeExposedBranchWindow(id)); };
  // An independently routed subgroup can improve its own early edge while
  // another subgroup still holds the same minimum at their common ancestor.
  const auto delays_early_edge = [&](NodeId id, const TimingWindow& old) -> bool {
    const auto next = window(id);
    if (exceeds_padding_limit(id)) {
      return false;
    }
    bool delayed = false;
    for (std::size_t state = 2U; state < 4U; ++state) {
      if (present(old.valid, state)) {
        if (!present(next.valid, state) || next.min[state] < old.min[state] - kTimingEpsilonNs) {
          return false;
        }
        delayed = delayed || next.min[state] > old.min[state] + useful_delay_ns;
      }
    }
    return delayed;
  };
  const bool protect_margin_skew
      = (ctx.objective == Objective::kMargin && !ctx.repair) || ctx.objective == Objective::kSlewMargin || ctx.objective == Objective::kDelay;
  bool within_final_budget = true;
  if (isFinalDownsize(ctx.objective) || ctx.objective == Objective::kFinalMerge) {
    within_final_budget = ctx.recovery_baseline == nullptr ? noLater(ctx.before, after) && ctx.before.preservesDelaySkewBudget(after, false)
                                                           : ctx.recovery_baseline->acceptsFinalAreaRecovery(after, _environment->target_ns, true);
  }
  bool preserves_early_edges = true;
  if (ctx.objective == Objective::kDownsize || ctx.objective == Objective::kRecovery) {
    for (std::size_t state = 0U; state < ctx.before.min.size(); ++state) {
      if (present(ctx.before.valid & after.valid, state) && after.min[state] < ctx.before.min[state] - kTimingEpsilonNs) {
        preserves_early_edges = false;
        break;
      }
    }
  }
  const auto new_utilization = objectiveValue(ctx.focus, ctx.source, ctx.objective, ctx.repair);
  const auto improves_materialized_margin = [&] {
    const auto& old = old_stage.driverData();
    const auto& next = _nodes[ctx.focus].driverData();
    const auto load = [](const BranchDriverData& stage) { return std::max({stage.cap_pf, stage.timing_cap_pf, stage.route_load_pf}); };
    // A change to upstream slew alone can oscillate indefinitely while
    // the over-capacitive trunk stays at exactly the same utilization.
    if (old.route_load_pf > old.cap_limit_pf && _environment->preserve_closure_depth) {
      return ctx.before.valid == after.valid && std::isfinite(after.latest()) && new_utilization
             && next.route_load_pf - next.cap_limit_pf < old.route_load_pf - old.cap_limit_pf - kElectricalEpsilon;
    }
    const bool slew_improved = std::ranges::any_of(std::views::iota(std::size_t{0}, old.output_slew.values.size()), [&](std::size_t edge) {
      return present(old.output_slew.valid & next.output_slew.valid, edge) && next.output_slew.values[edge] < old.output_slew.values[edge] - kElectricalEpsilon;
    });
    return ctx.before.valid == after.valid && std::isfinite(after.latest()) && new_utilization
           && (*new_utilization < ctx.old_utilization - kElectricalEpsilon || slew_improved || load(next) < load(old) - kElectricalEpsilon);
  };
  const auto padded_leaves
      = std::accumulate(ctx.old_padded.begin(), ctx.old_padded.end(), std::size_t{0},
                        [](std::size_t count, const TimingWindow& branch_window) -> std::size_t { return count + branch_window.leaf_stages; });
  const bool useful_padding = ctx.objective != Objective::kPadding || padded_leaves > 1U || after.skew() < ctx.before.skew() - kTimingEpsilonNs;
  const bool improves_fom = (after.latest() + after.skew()) * ctx.next_area < (ctx.before.latest() + ctx.before.skew()) * _area;
  const auto improves_other_edit = [&]() -> bool {
    if (connected && (ctx.objective == Objective::kBalance || ctx.objective == Objective::kPadding || ctx.objective == Objective::kEarlyDownsize)) {
      return std::ranges::equal(ctx.padded, ctx.old_padded, delays_early_edge);
    }
    if (ctx.objective == Objective::kMaterializedMargin) {
      return improves_materialized_margin();
    }
    if (ctx.objective == Objective::kTrunkRecenter && _environment->independent_routes) {
      if (_environment->compact_repaired_trunks) {
        return true;
      }
      return new_utilization && *new_utilization < ctx.old_utilization
             && (checkpoint == Checkpoint::kElectricalClosure ? ctx.new_wire <= ctx.old_wire + kElectricalEpsilon
                                                              : after.skew() <= ctx.before.skew() + kTimingEpsilonNs);
    }
    if (checkpoint == Checkpoint::kDelayReduction && ctx.objective == Objective::kLoadedSlewMargin) {
      const auto before_slew = old_stage.driverData().output_slew;
      const auto after_slew = _nodes[ctx.focus].driverData().output_slew;
      return new_utilization && *new_utilization < ctx.old_utilization - useful_delay_ns
             && std::ranges::all_of(
                 std::views::iota(std::size_t{2}, before_slew.values.size()),
                 [&](std::size_t edge) {
                   return !present(before_slew.valid, edge) || (present(after_slew.valid, edge) && after_slew.values[edge] <= before_slew.values[edge]);
                 });
    }
    return within_final_budget && preserves_early_edges && useful_padding && new_utilization
           && (!protect_margin_skew || ctx.before.preservesDelaySkewBudget(after))
           && improves(ctx.objective, ctx.before, after, ctx.old_focus, window(ctx.focus), ctx.old_utilization, *new_utilization, ctx.old_wire, ctx.new_wire,
                       useful_delay_ns, ctx.before_skew_balance)
           && std::ranges::equal(ctx.padded, ctx.old_padded, delays_early_edge) && (!ctx.before_coupled || [&]() -> bool {
                const auto after_coupled = coupledClockWindow();
                return std::isfinite(ctx.before_coupled->latest()) && std::isfinite(after_coupled.latest()) && noLater(*ctx.before_coupled, after_coupled)
                       && (ctx.objective == Objective::kEarlyDownsize ? ctx.before_coupled->preservesDelaySkewBudget(after_coupled)
                                                                      : after_coupled.skew() <= ctx.before_coupled->skew() + kTimingEpsilonNs);
              }());
  };
  const auto improves_cut = [&]() -> bool {
    ctx.cut->after = after;
    if (!(after.latest() < ctx.before.latest() - useful_delay_ns) || !std::isfinite(after.latest())) {
      ctx.cut->rejection = "clock_latest_not_lower";
    } else if (!ctx.before.preservesDelaySkewBudget(after)) {
      ctx.cut->rejection = "skew_budget";
    } else if (!improves_fom) {
      ctx.cut->rejection = "figure_of_merit";
    } else {
      ctx.cut->rejection = {};
      return true;
    }
    return false;
  };
  const bool trunk_cut = ctx.cut != nullptr && ctx.objective == Objective::kTrunkSizing;
  const bool improves_tree = ctx.cut == nullptr || trunk_cut ? improves_other_edit() : improves_cut();
  if (trunk_cut) {
    ctx.cut->after = after;
    ctx.cut->rejection = improves_tree ? "" : "timing_window";
  }
  const bool defer_insertion = ctx.insertion != nullptr && ctx.insertion_exceeds_robust_slew;
  if (ctx.insertion != nullptr) {
    ctx.insertion->electrically_legal = !defer_insertion;
    ctx.insertion->above_robust_slew = improves_tree && defer_insertion;
    if (ctx.objective == Objective::kPadding && !defer_insertion && !improves_tree) {
      for (const auto id : ctx.padded) {
        const auto next = window(id);
        if (exceeds_padding_limit(id) || !noLater(ctx.before, next)) {
          ctx.insertion->late_overflow.push_back(id);
        }
      }
    }
  }
  return improves_tree && !defer_insertion && (ctx.cut == nullptr || !ctx.cut->observe_only);
}

auto ClockTreeModel::edit(const std::vector<std::pair<NodeId, Branch>>& replacements, NodeId focus, Objective objective, InsertionTrial* insertion,
                          const TimingWindow* recovery_baseline, CutTrial* cut, SourceLoadMoveScore* source_load_trial, SizingCache* sizing_cache,
                          double* sizing_gain, bool before_skew_balance, bool probe_trunk_sizing) -> bool
{
  if (sizing_cache != nullptr) {
    sizing_cache->rejection = EditRejection::kNone;
    sizing_cache->rejected_trunk = kNoNode;
    sizing_cache->rejected_late = kNoNode;
    sizing_cache->rejected_early = kNoNode;
    sizing_cache->rejected_path.reset();
    sizing_cache->rejected_path_excess_ns = 0.0;
    sizing_cache->rejected_hold = false;
  }
  if (objective == Objective::kLateSubtree) {
    ++_path_work.late_trials;
  }
  const auto reject = [&](EditRejection reason) -> bool {
    if (isFinalDownsize(objective) && _downsize_reason.empty()) {
      constexpr std::array<std::string_view, static_cast<std::size_t>(EditRejection::kCount)> names{
          "accepted",          "placement",  "area",     "before_timing",   "after_timing",     "net", "route", "trunk_cap", "cap",
          "output_slew.other", "input_slew", "recovery", "objective.other", "clock_paths.other"};
      _downsize_reason = names[static_cast<std::size_t>(reason)];
    }
    if (_environment->row_repair && _environment->preserve_closure_depth) {
      ++_repair_rejections[static_cast<std::size_t>(reason)];
    }
    if (sizing_cache != nullptr) {
      sizing_cache->rejection = reason;
    }
    if (objective == Objective::kLateSubtree) {
      _path_work.late_paths += reason == EditRejection::kClockPaths;
      _path_work.late_cap += reason == EditRejection::kTrunkCap || reason == EditRejection::kCap;
      _path_work.late_slew += reason == EditRejection::kInputSlew || reason == EditRejection::kOutputSlew;
    }
    return false;
  };
  const auto source = objective == Objective::kSourceLoad ? _nodes[focus].parent : kNoNode;
  if (objective == Objective::kSourceLoad
      && (source == kNoNode || !_nodes[source].active || _nodes[source].parent != kNoNode || _nodes[source].driverData().cell != nullptr
          || !_nodes[source].edit_net)) {
    return false;
  }
  const auto padded = insertion == nullptr ? std::span<const NodeId>{} : insertion->padded;
  const auto padding_limits = insertion == nullptr ? std::span<const TimingWindow>{} : insertion->padding_limits;
  double next_area = _area;
  for (const auto& [id, next] : replacements) {
    if (id < _nodes.size() && _nodes[id].generated && _nodes[id].active) {
      next_area -= _nodes[id].driverData().cell->area_um2;
    }
    if (next.generated && next.active) {
      next_area += next.driverData().cell->area_um2;
    }
  }
  if (cut != nullptr) {
    cut->area_um2 = next_area;
  }
  if (next_area > _area_ceiling + 1e-9) {
    if (cut != nullptr) {
      cut->rejection = "area_ceiling";
    }
    return reject(EditRejection::kArea);
  }
  // Independently priced replacements can pick the same hole. Check
  // simultaneous ownership before mutating the timing or placement state.
  // Reparenting changes connectivity, not occupancy. Keep stationary
  // receivers in the retained index, including other members of this edit.
  std::vector<NodeId> moving;
  for (const auto& [id, replacement] : replacements) {
    if (!replacement.generated) {
      continue;
    }
    const auto& cell = replacement.driverData().placement;
    const auto* old = id < _nodes.size() && _nodes[id].active && _nodes[id].driverData().placement ? &*_nodes[id].driverData().placement : nullptr;
    if (!replacement.active || !cell || !old || old->origin != cell->origin || old->geometry.width_dbu != cell->geometry.width_dbu
        || old->geometry.height_dbu != cell->geometry.height_dbu) {
      moving.push_back(id);
    }
  }
  LocalLegalization::OccupiedRows staged;
  for (const auto& [id, replacement] : replacements) {
    if (!replacement.active || !replacement.generated || !replacement.driverData().placement || std::ranges::find(moving, id) == moving.end()) {
      continue;
    }
    const auto& cell = *replacement.driverData().placement;
    if (occupied().overlaps(cell, moving) || staged.overlaps(cell)) {
      return reject(EditRejection::kPlacement);
    }
    staged.insert(id, cell);
  }
  const bool strict_recovery = objective == Objective::kEarlyDownsize || objective == Objective::kRepeaterCollapse;
  const bool coupled_locally = _environment->routing->hasSpatialCoupling();
  const auto before_coupled = strict_recovery && !coupled_locally ? std::optional{coupledClockWindow()} : std::nullopt;
  const auto before = window();
  const bool trunk_sizing = objective == Objective::kTrunkSizing;
  const bool trunk_downsize
      = !leaf(focus) && next_area < _area && (objective == Objective::kDownsize || objective == Objective::kEarlyDownsize || isFinalDownsize(objective));
  const bool headroom
      = objective == Objective::kTrunkHeadroom
        || (objective == Objective::kTrunkRecenter && (_environment->checkpoint != Checkpoint::kElectricalClosure || _environment->compact_repaired_trunks));
  const bool route_sizing = _environment->checkpoint == Checkpoint::kDelayReduction && objective == Objective::kLoadedSlewMargin;
  const bool route_recovery = _environment->checkpoint == Checkpoint::kPowerAreaRecovery && trunk_downsize;
  const bool measure_gain = trunk_sizing || trunk_downsize || headroom || route_sizing;
  const double before_sum = measure_gain ? totalLateArrival() : 0.0;
  const auto old_focus = window(focus);
  std::vector<TimingWindow> old_padded;
  old_padded.reserve(padded.size());
  for (const auto id : padded) {
    old_padded.push_back(window(id));
  }
  const bool repair = objective == Objective::kMaterializedMargin || (objective == Objective::kMargin && utilization(focus, false) > 1.0);
  const auto old_utilization = objectiveValue(focus, source, objective, repair);
  if (!old_utilization) {
    return reject(EditRejection::kObjective);
  }
  EditContext ctx{
      .sizing_cache = sizing_cache,
      .replacements = replacements,
      .focus = focus,
      .source = source,
      .objective = objective,
      .insertion = insertion,
      .recovery_baseline = recovery_baseline,
      .cut = cut,
      .padded = padded,
      .padding_limits = padding_limits,
      .next_area = next_area,
      .strict_recovery = strict_recovery,
      .before_skew_balance = before_skew_balance,
      .repair = repair,
      .before = before,
      .old_focus = old_focus,
      .old_padded = std::move(old_padded),
      .old_utilization = *old_utilization,
      .before_coupled = before_coupled,
      .primary = {},
      .affected = {},
      .previous = {},
      .critical_drivers = {},
      .route_limits = {},
      .old_wire = 0.0,
      .new_wire = 0.0,
      .insertion_exceeds_robust_slew = false,
  };
  Trial trial(*this);
  collectAffectedNets(replacements, objective, trial, ctx.primary, ctx.affected);
  const auto exterior = [&] {
    return std::accumulate(ctx.primary.begin(), ctx.primary.end(), 0.0, [&](double sum, NodeId id) {
      return id < _nodes.size() && _nodes[id].active && !leaf(id) ? sum + DriverExteriorDbu(_nodes, id) : sum;
    });
  };
  const bool reclaim_exterior = _environment->compact_repaired_trunks && objective == Objective::kTrunkRecenter;
  const double old_exterior = reclaim_exterior ? exterior() : 0.0;
  for (const auto id : ctx.affected) {
    if (id == _nodes.size()) {
      continue;
    }
    if (auto timing = price(id, sizing_cache)) {
      ctx.previous.emplace(id, std::move(timing));
    } else {
      return reject(EditRejection::kBeforeTiming);
    }
    if (isRecovery(objective) && ctx.primary.contains(id)) {
      if (coupled_locally && _nodes[id].generated && _nodes[id].driverData().cell != nullptr) {
        // Area recovery may consume independent routing margin up to the late frontier.
        auto limit = exposedLateWindow(id);
        const bool critical_trunk = _environment->checkpoint == Checkpoint::kPowerAreaRecovery && id == focus && RequiresDetailedTrunkCap(_nodes[id], _nodes)
                                    && before.latest() - limit.latest() <= _environment->min_stage_delay_ns;
        for (std::size_t edge = 2; edge < limit.max.size(); ++edge) {
          if (!critical_trunk) {
            limit.max[edge] = std::max(limit.max[edge], before.max[edge]);
          }
        }
        ctx.route_limits.emplace(id, limit);
      }
      const double late_slack = before.latest() - window(id).latest();
      if (late_slack <= _environment->target_ns) {
        ctx.critical_drivers.emplace(id, late_slack);
      }
    }
  }
  for (const auto& [id, next] : replacements) {
    trial.save(id);
    if (id == _nodes.size()) {
      _nodes.push_back(next);
    } else {
      _nodes[id] = next;
    }
  }
  for (const auto id : trial.roots) {
    indexRoot(id, false);
  }
  if (const auto rejection = repriceAffectedNets(ctx, trial); rejection != EditRejection::kNone) {
    trial.finish(false);
    return reject(rejection);
  }
  recomputeDirtyWindows(ctx, trial);
  if (!_path_route_delays.empty()) {
    // Price edited drivers before the path checks start. Parallel readers
    // use only the published delays, including when their clock leg is shared.
    _path_route_delays.resize(_nodes.size());
    for (const auto& entry : trial.saved) {
      const auto id = entry.first;
      const auto delay = stageRouteDelay(id);
      const auto& original = entry.second.driverData();
      const auto& current = _nodes[id].driverData();
      const bool wire_changed
          = _environment->independent_routes && (original.output != current.output || original.route_load_reserve_pf != current.route_load_reserve_pf);
      if (_nodes[id].active && (delay != _path_route_delays[id] || wire_changed)) {
        trial.changed_route_drivers.push_back(id);
      }
      _path_route_delays[id] = delay;
    }
    for (auto id = trial.original_size; id < _nodes.size(); ++id) {
      _path_route_delays[id] = stageRouteDelay(id);
    }
  }
  const auto undo = [&]() {
    for (const auto id : trial.roots) {
      indexRoot(id, false);
    }
    trial.finish(false);
  };
  const auto after = window();
  if (objective == Objective::kLateSubtree) {
    // A resize can change pin offsets within a cell footprint. Its full
    // route is still checked for cap, slew and access. A topology change
    // must pay for its joined route with the wire it replaces.
    const bool changes_topology = std::ranges::any_of(replacements, [](const auto& entry) { return !entry.second.active; });
    if (changes_topology && ctx.new_wire > ctx.old_wire + kElectricalEpsilon) {
      undo();
      return reject(EditRejection::kRoute);
    }
  }
  const double after_sum = measure_gain ? totalLateArrival() : 0.0;
  const double arrival_gain = before_sum - after_sum;
  // A batch member may fail noLater or split a launch/capture pair. This
  // probe measures its electrical and ADP contribution without publishing it.
  if (sizing_gain != nullptr) {
    *sizing_gain = arrival_gain;
  }
  if (probe_trunk_sizing) {
    undo();
    return true;
  }
  // The sink count is unchanged by a resize, so the arrival sum and
  // mean induce the same order. Compare products using the two actual areas.
  const bool improves_adp = next_area * after_sum < _area * before_sum;
  bool within_sizing_budget = true;
  if (trunk_sizing) {
    within_sizing_budget = improves_adp;
    if (within_sizing_budget && before_skew_balance) {
      std::size_t samples = 0U;
      for (const auto id : _active_roots) {
        samples += _nodes[id].localWindow().endpoints;
      }
      const double mean_gain = arrival_gain / std::max<std::size_t>(1U, samples);
      const bool shared_access = !_environment->independent_routes && _environment->routing->hasPinAccessObstructions();
      const double funded_growth = shared_access ? 0.0 : std::max(0.0, before.latest() - after.latest()) + mean_gain;
      within_sizing_budget = after.skew() <= std::max(before.skew(), _environment->target_ns) + funded_growth + kTimingEpsilonNs;
    }
  } else if (trunk_downsize) {
    within_sizing_budget = (_environment->checkpoint == Checkpoint::kSkewBalance && hasConnectedClockPaths()) || improves_adp
                           || improvesEarlyBranchSkew(objective, before, after);
  }
  if (within_sizing_budget && coupled_locally && _environment->independent_routes && (route_sizing || route_recovery || headroom)) {
    // Only changed stages can change their contribution to the projected
    // mean. Weight each stage by the sinks reached through its output.
    const auto contribution = [](const Branch& branch, std::size_t endpoints) {
      if (!branch.active || endpoints == 0U) {
        return 0.0;
      }
      const double sinks = endpoints - static_cast<std::size_t>(branch.endpoint);
      const auto delay = DetailedRouteDelay(branch, branch.driverData().route_load_reserve_pf);
      return sinks * std::midpoint(delay[2], delay[3]);
    };
    double projected_gain = arrival_gain;
    for (const auto& [id, original] : trial.saved) {
      projected_gain += contribution(original, original.localWindow().endpoints) - contribution(_nodes[id], _nodes[id].localWindow().endpoints);
    }
    for (const auto& previous : trial.saved_windows) {
      const auto& node = _nodes[previous.id];
      const auto count = trial.originalWindow(previous.id).endpoints;
      if (count != node.localWindow().endpoints) {
        projected_gain += contribution(node, count) - contribution(node, node.localWindow().endpoints);
      }
    }
    const double tolerance = before.endpoints * kTimingEpsilonNs;
    within_sizing_budget = projected_gain >= (route_sizing ? 0.0 : -tolerance);
  }
  const bool preserves_repaired_timing = !reclaim_exterior || (before.generated_depth == after.generated_depth && noLater(before, after));
  const bool reclaims_exterior = !reclaim_exterior || exterior() < old_exterior;
  // Squared cap utilization favors sharing wire with drivers that have more
  // room for the detailed route's additional load.
  const auto route_pressure = [](const Branch& branch) {
    const auto& driver = branch.driverData();
    const double utilization = branch.active && driver.cap_limit_pf > 0.0 ? driver.route_load_pf / driver.cap_limit_pf : 0.0;
    return utilization * utilization;
  };
  const bool shares_wire = ctx.new_wire < ctx.old_wire - kElectricalEpsilon;
  const bool reduces_pressure = reclaim_exterior && std::ranges::all_of(ctx.primary, [&](NodeId id) { return id < trial.original_size; })
                                && std::accumulate(ctx.primary.begin(), ctx.primary.end(), 0.0, [&](double gain, NodeId id) {
                                     return gain + route_pressure(trial.original(id)) - route_pressure(_nodes[id]);
                                   }) > kElectricalEpsilon;
  const bool preserves_mean = within_sizing_budget && (!headroom || after_sum <= before_sum + kTimingEpsilonNs);
  const bool wire_neutral = preserves_mean && ctx.new_wire <= ctx.old_wire + kElectricalEpsilon;
  const bool route_gain = reclaim_exterior && (shares_wire || reduces_pressure || wire_neutral)
                          && after.skew() <= std::max(before.skew(), _environment->target_ns) + kTimingEpsilonNs;
  const bool improves = (route_gain || (!reclaim_exterior && preserves_mean)) && preserves_repaired_timing && reclaims_exterior
                        && evaluateEditAcceptance(ctx, after, trial.original(focus));
  if (cut != nullptr && trunk_sizing && !within_sizing_budget) {
    cut->after = after;
    cut->rejection = improves_adp ? "skew_budget" : "area_delay_product";
  }
  const auto* observe = insertion == nullptr ? nullptr : insertion->observe;
  std::vector<std::size_t> newly_drifted;
  std::vector<NodeId> padding_blocked;
  const double skew_bound = _environment->padding_skew_bound_ns.value_or(_environment->target_ns);
  const bool shared_skew_deficit
      = !_environment->independent_routes && _environment->routing->hasPinAccessObstructions() && before.skew() > _environment->target_ns;
  const bool independent_skew_deficit = _environment->independent_routes && _environment->checkpoint == Checkpoint::kSkewBalance
                                        && _environment->padding_depth_limit.has_value() && before.skew() > skew_bound;
  const bool improves_domain_skew = (objective == Objective::kBalance || objective == Objective::kPadding || objective == Objective::kLateSubtree)
                                    && (shared_skew_deficit || independent_skew_deficit) && after.skew() < before.skew() - kTimingEpsilonNs;
  const bool advances_tied_early_leg = [&]() -> bool {
    if (!improves || (!shared_skew_deficit && !independent_skew_deficit) || _environment->checkpoint != Checkpoint::kSkewBalance) {
      return false;
    }
    if (objective == Objective::kPadding && before.preservesEarlyEdges(after)) {
      for (std::size_t i = 0U; i < padded.size(); ++i) {
        const auto next = window(padded[i]);
        const auto& old = ctx.old_padded[i];
        if (old.preservesEarlyEdges(next) && std::ranges::any_of(std::array{2U, 3U}, [&](const auto edge) -> bool {
              return present(before.valid & old.valid, edge) && before.max[edge] - before.min[edge] > skew_bound
                     && old.min[edge] <= before.min[edge] + kTimingEpsilonNs && next.min[edge] > old.min[edge] + kTimingEpsilonNs;
            })) {
          return true;
        }
      }
      return false;
    }
    if ((objective != Objective::kBalance && objective != Objective::kEarlyDownsize) || !_nodes[focus].active) {
      return false;
    }
    const auto next = window(focus);
    const double deficit_bound = shared_skew_deficit ? _environment->target_ns : skew_bound;
    // Another early leg can hold the domain minimum while this leg is
    // delayed. Each leg still has to preserve its directed path budgets.
    return before.preservesEarlyEdges(after) && old_focus.preservesEarlyEdges(next) && std::ranges::any_of(std::array{2U, 3U}, [&](const auto edge) {
             return present(before.valid & old_focus.valid, edge) && before.max[edge] - before.min[edge] > deficit_bound
                    && old_focus.min[edge] <= before.min[edge] + kTimingEpsilonNs && next.min[edge] > old_focus.min[edge] + kTimingEpsilonNs;
           });
  }();
  const bool weakens_early_trunk = objective == Objective::kEarlyDownsize && !leaf(focus) && (shared_skew_deficit || independent_skew_deficit)
                                   && _environment->checkpoint == Checkpoint::kSkewBalance;
  const bool useful_edit = improves && (!weakens_early_trunk || advances_tied_early_leg);
  const bool paths_preserved = (!useful_edit && (insertion == nullptr || objective != Objective::kPadding))
                               || preservesClockPaths(&trial, after, ctx.objective, source_load_trial == nullptr ? &newly_drifted : nullptr,
                                                      insertion != nullptr && objective == Objective::kPadding ? &padding_blocked : nullptr, sizing_cache,
                                                      improves_domain_skew || advances_tied_early_leg);
  const bool check_main = useful_edit && paths_preserved && !_main_windows.empty();
  const auto main_after = check_main ? proposeMainWindow() : TimingWindow{};
  const bool accepted = useful_edit && paths_preserved && (!check_main || preservesMainWindow(main_after, objective));
  if (check_main && !accepted) {
    _downsize_reason = "connected_window";
  }
  if (accepted && objective == Objective::kLateSubtree) {
    ++_path_work.late_accepted;
  }
  if (!accepted) {
    if (!paths_preserved && insertion != nullptr && objective == Objective::kPadding) {
      for (const auto padded : insertion->padded) {
        const bool blocks_path = std::ranges::any_of(padding_blocked, [&](NodeId endpoint) {
          for (auto node = endpoint; node != kNoNode; node = _nodes[node].parent) {
            if (node == padded) {
              return true;
            }
          }
          return false;
        });
        if (blocks_path && std::ranges::find(insertion->late_overflow, padded) == insertion->late_overflow.end()) {
          insertion->late_overflow.push_back(padded);
        }
      }
    }
    if (cut != nullptr && improves && !paths_preserved) {
      cut->rejection = "clock_paths";
    }
    if (isFinalDownsize(objective) && !improves && _downsize_reason.empty()) {
      const auto& budget = recovery_baseline ? *recovery_baseline : before;
      if (!within_sizing_budget) {
        _downsize_reason = "objective.area_delay_product";
      } else if (!noLater(before, after) || !noLater(budget, after)) {
        _downsize_reason = "objective.no_later";
      } else if ((recovery_baseline && !budget.acceptsFinalAreaRecovery(after, _environment->target_ns, true))
                 || (!recovery_baseline && !before.preservesDelaySkewBudget(after, false))) {
        _downsize_reason = "objective.skew_budget";
      }
    }
    (void) reject(improves ? EditRejection::kClockPaths : EditRejection::kObjective);
  }
  if (accepted && source_load_trial != nullptr) {
    *source_load_trial = {std::max(_nodes[source].driverData().cap_pf, _nodes[source].driverData().timing_cap_pf), ctx.new_wire, after.skew(), after.latest()};
  }
  if (accepted && observe != nullptr) {
    try {
      (*observe)(*this, next_area);
    } catch (...) {
      undo();
      throw;
    }
  }
  if (accepted && source_load_trial == nullptr && observe == nullptr && sizing_gain == nullptr) {
    if (_clock_paths && _nodes.size() > trial.original_size) {
      // A new driver can become the shared clock prefix on the next edit.
      _changed_path_arrivals.resize(_nodes.size(), true);
      _retained_path_arrivals.resize(_nodes.size());
    }
    propagatePathArrivals(trial.changed_arrivals, _retained_path_arrivals);
    for (const auto id : trial.changed_arrivals) {
      _changed_path_arrivals[id] = true;
    }
    _retained_wide_forks_verified = trial.verified_wide_forks;
    // Only committed edits update the row index. Rejected pricing probes
    // and failed candidate batches never publish their tentative sites.
    if (_occupied) {
      for (const auto id : moving) {
        const auto& next = _nodes[id];
        if (id < trial.original_size) {
          const auto& old = trial.original(id);
          if (old.generated && old.active && old.driverData().placement) {
            _occupied->erase(id, *old.driverData().placement);
          }
        }
        if (next.generated && next.active && next.driverData().placement) {
          _occupied->insert(id, *next.driverData().placement);
        }
      }
    }
    const auto old_sizing_count = _sizing_edits;
    _coupled_snapshot.reset();
    ++_edits;
    _rejected_late_sizes.clear();
    const bool old_topology_edited = _topology_edited;
    if (!_topology_edited) {
      _topology_edited = _nodes.size() != trial.original_size || std::ranges::any_of(trial.saved, [&](const auto& item) {
                           const auto& [id, before] = item;
                           const auto& after = _nodes[id];
                           return before.active != after.active || before.parent != after.parent || before.driverData().children != after.driverData().children;
                         });
    }
    if (_track_sizing_edits) {
      // The rollback snapshots contain each modified pre-existing node once.
      for (const auto& [id, before] : trial.saved) {
        const auto& retained = _nodes[id];
        if (before.active && retained.active && before.driverData().cell != nullptr && retained.driverData().cell != nullptr
            && before.driverData().cell != retained.driverData().cell && before.driverData().cell->cell_master != retained.driverData().cell->cell_master) {
          ++_sizing_edits;
        }
      }
    }
    if (_clock_paths) {
      // Keep the original fork index for paths whose ancestry is unchanged.
      // A reparent only invalidates entries incident to its descendants.
      std::vector<NodeId> reparented;
      for (const auto& [id, before] : trial.saved) {
        if (before.parent != _nodes[id].parent) {
          reparented.push_back(id);
        }
      }
      if (!reparented.empty()) {
        const auto& limits = *_clock_paths;
        std::vector<bool> visited(_nodes.size());
        while (!reparented.empty()) {
          const auto node = reparented.back();
          reparented.pop_back();
          if (visited[node]) {
            continue;
          }
          visited[node] = true;
          const auto& children = _nodes[node].driverData().children;
          reparented.insert(reparented.end(), children.begin(), children.end());
          if (node + 1U >= limits.endpoint_offsets.size()) {
            continue;
          }
          const auto begin = limits.endpoint_offsets[node];
          const auto checks = std::span(limits.endpoint_paths).subspan(begin, limits.endpoint_offsets[node + 1U] - begin);
          for (const auto check : checks) {
            if (!_fork_path_topology_changed[check] && _drifted_clock_paths.contains(check)) {
              _drifted_forks_with_new_ancestors.insert(check);
            }
            _fork_path_topology_changed[check] = true;
          }
        }
      }
      for (const auto check : newly_drifted) {
        if (_fork_path_topology_changed[check]) {
          _drifted_forks_with_new_ancestors.insert(check);
        }
      }
    }
    if (_padding_journal) {
      std::erase_if(newly_drifted, [&](std::size_t path) { return !_drifted_clock_paths.insert(path).second; });
      trial.clearSlots();
      _padding_journal->push_back({trial.original_size, std::move(trial.saved), std::move(trial.saved_windows), std::move(trial.roots),
                                   std::move(newly_drifted), _captured_edits.size(), old_sizing_count, _area, old_topology_edited});
    } else {
      _drifted_clock_paths.insert(newly_drifted.begin(), newly_drifted.end());
    }
    if (_capture_edits && (cut || (trunk_sizing && replacements.size() > 1U) || (sizing_cache && sizing_cache->capture_resize_group))) {
      ClockTreeEdit captured{.kind = EditKind::kResizeBatch,
                             .objective = objective,
                             .target = focus,
                             .desired_output = {},
                             .chain_outputs = {},
                             .direct_nodes = {},
                             .upstream_parent = _nodes[focus].parent,
                             .before_skew_balance = before_skew_balance};
      for (const auto& [id, next] : replacements) {
        const auto master = std::ranges::find_if(_environment->masters, [&](const auto& candidate) { return &candidate.liberty == next.driverData().cell; });
        captured.direct_nodes.push_back(id);
        captured.chain_outputs.push_back(next.driverData().output);
        captured.batch_masters.push_back(static_cast<std::size_t>(master - _environment->masters.begin()));
        if (_nodes[id].parent != captured.upstream_parent) {
          captured.upstream_parent = kNoNode;
        }
      }
      captured.delay_cut = cut != nullptr;
      _captured_edits.push_back(std::move(captured));
    }
    if (check_main) {
      for (std::size_t i = 0; i < _ready_nodes.size(); ++i) {
        _main_windows[_ready_nodes[i]] = _main_trial[i];
      }
      _main_current = main_after;
    }
    _area = next_area;
  } else {
    undo();
  }
  return accepted;
}

}  // namespace icts::optimization
