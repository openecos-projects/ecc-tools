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
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <span>
#include <utility>

#include "ClockTreeModel.hh"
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
  if (objective == Objective::kMargin && before > limit) {
    return after <= limit || after < before - kElectricalEpsilon;
  }
  return after <= limit + kElectricalEpsilon;
}

auto anchoredSlew(ElectricalSlew modeled, const ElectricalSlew& measured, const ElectricalSlew& baseline) -> ElectricalSlew
{
  for (std::size_t edge = 0; edge < modeled.values.size(); ++edge) {
    if (!present(measured.valid, edge)) {
      continue;
    }
    if (present(modeled.valid & baseline.valid, edge)) {
      modeled.include(edge, measured.values[edge] + modeled.values[edge] - baseline.values[edge]);
    } else if (!present(baseline.valid, edge)) {
      modeled.include(edge, measured.values[edge]);
    }
  }
  return modeled;
}

auto improves(Objective objective, const TimingWindow& before, const TimingWindow& after, const TimingWindow& old_focus, const TimingWindow& new_focus,
              double old_utilization, double new_utilization, double old_wire, double new_wire, double useful_delay_ns) -> bool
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
    case Objective::kCriticalDelay:
      return improvesLateEdge(before, after, useful_delay_ns) && before.preservesDelaySkewBudget(after);
    case Objective::kEarlyDownsize:
      return after.endpoints == before.endpoints && before.preservesDelaySkewBudget(after);
    case Objective::kRepeaterCollapse:
      return after.endpoints == before.endpoints && after.skew() <= before.skew() + kTimingEpsilonNs;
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
    case Objective::kSourceLoad:
      return new_utilization < old_utilization - kElectricalEpsilon && after.skew() <= before.skew() + kTimingEpsilonNs
             && new_wire <= old_wire + kElectricalEpsilon;
    case Objective::kLoadedSlewMargin:
    case Objective::kMargin:
      return false;
  }
  return false;
}

}  // namespace

struct ClockTreeModel::Trial
{
  ClockTreeModel* tree;
  std::size_t original_size;
  std::map<NodeId, Branch> saved;
  std::set<NodeId> roots;

  auto save(NodeId id) -> void
  {
    if (id < original_size && !saved.contains(id)) {
      saved.emplace(id, tree->_nodes[id]);
    }
  }

  [[nodiscard]] auto original(NodeId id) const -> const Branch&
  {
    const auto found = saved.find(id);
    return found == saved.end() ? tree->_nodes[id] : found->second;
  }

  auto finish(bool accepted) -> void
  {
    if (!accepted) {
      for (auto& [id, original] : saved) {
        tree->_nodes[id] = std::move(original);
      }
      tree->_nodes.resize(original_size);
    }
    for (const auto id : roots) {
      tree->indexRoot(id, true);
    }
  }
};

struct ClockTreeModel::EditContext
{
  SizingCache* sizing_cache;
  std::span<const std::pair<NodeId, Branch>> replacements;
  NodeId focus = kNoNode;
  NodeId source = kNoNode;
  Objective objective = Objective::kMargin;
  InsertionTrial* insertion = nullptr;
  const TimingWindow* recovery_baseline = nullptr;
  CutTrial* cut = nullptr;
  std::span<const NodeId> padded;
  std::span<const TimingWindow> padding_limits;
  double next_area = 0.0;
  bool strict_recovery = false;
  bool repair = false;
  TimingWindow before{};
  TimingWindow old_focus{};
  std::vector<TimingWindow> old_padded;
  double old_utilization = 0.0;
  std::optional<TimingWindow> before_coupled = std::nullopt;
  std::set<NodeId> primary;
  std::set<NodeId> affected;
  std::map<NodeId, NetTiming> previous;
  std::map<NodeId, double> critical_drivers;
  std::map<NodeId, TimingWindow> route_limits;
  double old_wire = 0.0;
  double new_wire = 0.0;
  bool insertion_exceeds_robust_slew = false;
};

auto ClockTreeModel::protectClockPaths(std::span<const ClockPathBudget> paths, double target_ns) -> void
{
  _clock_paths.reset();
  if (paths.empty()) {
    return;
  }
  auto index = std::make_shared<ClockPathIndex>();
  index->target_ns = target_ns;
  index->by_endpoint.resize(_nodes.size());
  for (const auto& path : paths) {
    if (path.late == kNoNode || path.early == kNoNode || (path.late == path.early && path.late_edge == path.early_edge)) {
      continue;
    }
    index->edge_pairs[2U * path.late_edge + path.early_edge] = true;
    index->by_endpoint[path.late].push_back(index->paths.size());
    if (path.early != path.late) {
      index->by_endpoint[path.early].push_back(index->paths.size());
    }
    index->paths.push_back(path);
  }
  _clock_paths = std::move(index);
}

auto ClockTreeModel::preservesClockPaths(const Trial& trial, const TimingWindow& clock) const -> bool
{
  if (!_clock_paths) {
    return true;
  }
  const auto& limits = *_clock_paths;
  // Compare the edited subtree against the clock in both directions. Common
  // insertion cancels in each analysis. An overlapping envelope needs the
  // actual incident setup/hold paths, including any that changed branches.
  const auto exposed = [&](const TimingWindow& subtree, const TimingValues& offset) -> bool {
    for (std::size_t pair = 0; pair < limits.edge_pairs.size(); ++pair) {
      if (!limits.edge_pairs[pair]) {
        continue;
      }
      for (const auto corner : {0U, 2U}) {
        const auto high = corner + pair / 2U;
        const auto low = corner + pair % 2U;
        if ((present(subtree.valid, high) && present(clock.valid, low) && subtree.max[high] + offset[high] - clock.min[low] > limits.target_ns)
            || (present(clock.valid, high) && present(subtree.valid, low) && clock.max[high] - subtree.min[low] - offset[low] > limits.target_ns)) {
          return true;
        }
      }
    }
    return false;
  };
  if (!exposed(clock, {})) {
    return true;
  }
  const auto arrival = [&](NodeId id, bool original) -> TimingValues {
    TimingValues sum{};
    while (id != kNoNode) {
      const auto& node = original ? trial.original(id) : _nodes[id];
      for (std::size_t i = 0; i < sum.size(); ++i) {
        sum[i] += node.signal.arrival[i];
      }
      id = node.parent;
    }
    return sum;
  };
  // A changed parent or incoming delay moves every descendant. Subtree
  // windows alone can change on an ancestor while its own arrival is fixed.
  std::vector<NodeId> changed;
  for (const auto& [id, previous] : trial.saved) {
    const auto& next = _nodes[id];
    if (next.active && (previous.parent != next.parent || previous.signal.arrival != next.signal.arrival || previous.signal.valid != next.signal.valid)) {
      changed.push_back(id);
    }
  }
  std::vector<NodeId> pending;
  for (const auto id : changed) {
    auto parent = _nodes[id].parent;
    while (parent != kNoNode && !std::ranges::binary_search(changed, parent)) {
      parent = _nodes[parent].parent;
    }
    if (parent == kNoNode) {
      pending.push_back(id);
    }
  }
  std::unordered_map<NodeId, std::pair<TimingValues, TimingValues>> samples;
  const auto sample = [&](NodeId id) -> const std::pair<TimingValues, TimingValues>& {
    const auto [it, inserted] = samples.try_emplace(id);
    if (inserted) {
      it->second = {arrival(id, true), arrival(id, false)};
    }
    return it->second;
  };
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    const auto& node = _nodes[id];
    if (!node.endpoint && !exposed(node.window, arrival(id, false))) {
      continue;
    }
    pending.insert(pending.end(), node.children.begin(), node.children.end());
    if (!node.endpoint || id >= limits.by_endpoint.size()) {
      continue;
    }
    for (const auto check : limits.by_endpoint[id]) {
      const auto& path = limits.paths[check];
      const auto& [late_before, late_after] = sample(path.late);
      const auto& [early_before, early_after] = sample(path.early);
      const auto next = path.measure(late_after, early_after);
      if (!path.measure(late_before, early_before).preserves(next, limits.target_ns)) {
        return false;
      }
    }
  }
  return true;
}

auto ClockTreeModel::objectiveValue(NodeId id, NodeId source, Objective objective, bool repair) const -> std::optional<double>
{
  const auto& node = _nodes[id];
  if (objective == Objective::kSourceLoad) {
    return std::max(_nodes[source].cap_pf, _nodes[source].timing_cap_pf);
  }
  if (objective == Objective::kSlewMargin) {
    return lateOutputSlew(id) / _environment->robust_slew_limit_ns;
  }
  if (objective == Objective::kLoadedSlewMargin) {
    const auto response = routeLoadResponse(id, *node.cell);
    return response ? std::optional{response->delay_penalty_ns} : std::nullopt;
  }
  if (objective == Objective::kCriticalMargin) {
    return node.timing_cap_pf / node.cap_limit_pf;
  }
  const double electrical_ratio = utilization(id, !repair);
  return objective == Objective::kMargin && !repair
             ? std::max(electrical_ratio, std::max(node.timing_cap_pf, node.full_track_trunk_load_pf) / node.cap_limit_pf)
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
    if (old.driver() && next.active && (old.children != next.children || old.output != next.output || old.cell != next.cell)) {
      primary.insert(id);
    }
    if (old.parent != kNoNode && next.active && (old.input != next.input || old.pin_cap_pf != next.pin_cap_pf || old.cell != next.cell)) {
      primary.insert(old.parent);
    }
    trial.roots.insert(root(id));
  }
  affected = primary;
  for (const auto driver : primary) {
    if (driver < _nodes.size()) {
      for (const auto child : _nodes[driver].children) {
        if (_nodes[child].driver() && _nodes[child].cell != nullptr) {
          affected.insert(child);
        }
      }
    }
  }
  if (isRecovery(objective)) {
    // A moved receiver sees the keeper's waveform. It is absent from the
    // keeper's incumbent load list, but its output timing also needs repricing.
    for (const auto& [id, next] : replacements) {
      if (id < _nodes.size() && next.active && next.driver() && next.cell != nullptr && next.parent != _nodes[id].parent) {
        affected.insert(id);
      }
    }
  }
}

auto ClockTreeModel::repriceAffectedNets(EditContext& ctx, Trial& trial) -> bool
{
  const auto length_limit = [&](const Branch& branch) -> double {
    if (branch.cell != nullptr && _environment->timing != nullptr) {
      const auto& masters = _environment->timing->masters();
      const auto master
          = std::ranges::find_if(masters, [&](const auto& candidate) -> bool { return candidate.driver.liberty.cell_master == branch.cell->cell_master; });
      if (master != masters.end()) {
        return master->safe_wirelength_um;
      }
    }
    return std::numeric_limits<double>::infinity();
  };
  std::vector<std::pair<std::size_t, NodeId>> ordered_nets;
  for (const auto id : ctx.affected) {
    if (_nodes[id].active) {
      ordered_nets.emplace_back(depth(id), id);
    }
  }
  std::ranges::sort(ordered_nets);

  const bool recovery = isRecovery(ctx.objective);
  const bool balancing = ctx.objective == Objective::kBalance || ctx.objective == Objective::kPadding;
  const bool downsizing = ctx.objective == Objective::kDownsize || ctx.objective == Objective::kEarlyDownsize || isFinalDownsize(ctx.objective);
  const auto downsize_parent = downsizing ? _nodes[ctx.focus].parent : kNoNode;
  const auto downsize_slew_ok = [&](std::size_t state, double before_slew, double after_slew) -> bool {
    return !downsizing || state < 2U || after_slew <= std::max(_environment->robust_slew_limit_ns, before_slew) + kElectricalEpsilon;
  };
  for (const auto& [level, id] : ordered_nets) {
    auto& node = _nodes[id];
    const bool existed = id < trial.original_size;
    const bool changed_load = ctx.primary.contains(id);
    trial.save(id);
    const auto& old = trial.original(id);
    const auto base = ctx.previous.find(id);
    const auto timing = price(id, ctx.sizing_cache);
    if (!timing || node.children.size() > node.fanout_limit || (changed_load && (!node.edit_net || node.children.empty()))) {
      return false;
    }
    const bool use_design_limits = ctx.strict_recovery && id == ctx.focus;
    double max_length = use_design_limits ? std::numeric_limits<double>::infinity() : length_limit(node);
    if (base != ctx.previous.end() && base->second.wirelength_um > length_limit(old)) {
      max_length = std::max(max_length, base->second.wirelength_um);
    }
    const auto old_pin_access_detours = base == ctx.previous.end() ? 0U : base->second.pin_access_detours;
    if (timing->wirelength_um > max_length || timing->pin_access_detours > old_pin_access_detours) {
      return false;
    }
    const double cap = base == ctx.previous.end() ? timing->cap_pf : std::max(timing->cap_pf, old.cap_pf + timing->cap_pf - base->second.cap_pf);
    const double timing_cap = base == ctx.previous.end()
                                  ? timing->timing_cap_pf
                                  : std::max(timing->timing_cap_pf, old.timing_cap_pf + timing->timing_cap_pf - base->second.timing_cap_pf);
    const double previous_cap = existed ? std::max(old.cap_pf, old.timing_cap_pf) : 0.0;
    const double next_cap = std::max(cap, timing_cap);
    if (node.driver_cap_limit_pf) {
      node.cap_limit_pf = *node.driver_cap_limit_pf;
      if (!node.driver_cap_forced) {
        for (const auto child : node.children) {
          node.cap_limit_pf = std::min(node.cap_limit_pf, _nodes[child].receiver_cap_limit_pf.value_or(node.cap_limit_pf));
        }
      }
    }
    const bool cap_repair = ctx.objective == Objective::kMargin && existed && previous_cap > old.cap_limit_pf;
    if (changed_load && _environment->routing->hasSpatialCoupling()) {
      const bool trunk = node.generated && std::ranges::any_of(node.children, [&](auto child) -> bool { return _nodes[child].generated; });
      node.full_track_trunk_load_pf = trunk ? timing->full_track_load_pf : 0.0;
      node.route_load_reserve_pf = node.generated ? timing->route_load_reserve_pf : 0.0;
      if (node.full_track_trunk_load_pf > std::max(node.cap_limit_pf, old.full_track_trunk_load_pf) + kElectricalEpsilon
          && (!cap_repair || next_cap >= previous_cap - kElectricalEpsilon)) {
        if (ctx.sizing_cache != nullptr) {
          ctx.sizing_cache->rejected_trunk = id;
        }
        return false;
      }
    }
    if (next_cap > node.cap_limit_pf && (!cap_repair || next_cap >= previous_cap - kElectricalEpsilon)) {
      return false;
    }
    node.cap_pf = cap;
    node.timing_cap_pf = timing_cap;
    double recovery_slew_limit = _environment->robust_slew_limit_ns;
    if (const auto critical = ctx.critical_drivers.find(id); recovery && critical != ctx.critical_drivers.end() && wireDominates(id, cap)) {
      recovery_slew_limit = loadedSlewLimit(critical->second);
    }
    // Source load moves trade wire between the port net and the moved root.
    if (ctx.source == kNoNode || id == ctx.source || id == ctx.focus) {
      ctx.old_wire += base == ctx.previous.end() ? 0.0 : base->second.wire_cap_pf;
      ctx.new_wire += timing->wire_cap_pf;
    }
    const bool protects_robust_slew = recovery || (balancing && existed) || (ctx.source != kNoNode && (id == ctx.source || id == ctx.focus));
    const bool protects_slew_target = _environment->slew_target_ns > 0.0 && ctx.objective != Objective::kMargin && ctx.objective != Objective::kSlewMargin;
    node.output_slew = base == ctx.previous.end() ? timing->output_slew : anchoredSlew(timing->output_slew, old.output_slew, base->second.output_slew);
    for (std::size_t edge = 0; edge < node.output_slew.values.size(); ++edge) {
      if (!present(node.output_slew.valid, edge)) {
        continue;
      }
      const double slew = node.output_slew.values[edge];
      const double old_slew = old.output_slew.values[edge];
      if (edge >= 2U) {
        const double robust_limit = _environment->robust_slew_limit_ns;
        if (!existed && slew > robust_limit + kElectricalEpsilon) {
          ctx.insertion_exceeds_robust_slew = true;
        }
        // Repricing an unchanged output load only propagates the new input
        // waveform. Compare that collateral change at timing resolution.
        const double slew_epsilon = ctx.objective == Objective::kPadding && !changed_load ? kTimingEpsilonNs : kElectricalEpsilon;
        if (!use_design_limits && protects_robust_slew && slew > std::max(recovery_slew_limit, old_slew) + slew_epsilon) {
          return false;
        }
        if (!use_design_limits && protects_slew_target && existed && slew > std::max(_environment->slew_target_ns, old_slew) + slew_epsilon) {
          return false;
        }
      }
      const bool falling = (edge & 1U) != 0U;
      const double new_limit = node.outputLimitNs(falling);
      const double previous_slew = existed && old_slew > old.outputLimitNs(falling) ? old_slew : std::min(old_slew, new_limit);
      if (!downsize_slew_ok(edge, old_slew, slew) || !within(previous_slew, slew, new_limit, ctx.objective)) {
        return false;
      }
    }
    for (std::size_t k = 0; k < node.children.size(); ++k) {
      const auto child = node.children[k];
      const auto& old_child = trial.original(child);
      const auto predecessor = std::ranges::find(old.children, child);
      const auto* reference = existed && base != ctx.previous.end() && predecessor != old.children.end()
                                  ? &base->second.children[static_cast<std::size_t>(predecessor - old.children.begin())]
                                  : nullptr;
      Signal signal = timing->children[k];
      signal.valid &= old_child.signal.valid;
      const auto old_electrical = old_child.signal.electricalSlew();
      if (child < trial.original_size && old_electrical.valid == 0U) {
        signal.worst_slew = {};
      } else if (reference != nullptr) {
        signal.worst_slew = anchoredSlew(signal.worst_slew, old_electrical, reference->worst_slew);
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
          const bool protect_sibling = id == downsize_parent && child != ctx.focus && (ctx.objective == Objective::kDownsize || state >= 2U);
          const bool protect_merge_branch = ctx.objective == Objective::kRecovery && changed_load;
          const double direct_advance = old_child.signal.arrival[state] - signal.arrival[state];
          if ((protect_sibling || protect_merge_branch) && direct_advance > kTimingEpsilonNs
              && present(ctx.before.valid & old_child.window.valid & signal.valid, state)) {
            // Use the incumbent branch and path before any speculative
            // repricing, including a change to the receiving cell's slew.
            double earliest = old_child.window.min[state];
            for (auto ancestor = child; ancestor != kNoNode; ancestor = trial.original(ancestor).parent) {
              earliest += trial.original(ancestor).signal.arrival[state];
            }
            if (earliest - direct_advance < ctx.before.min[state] - kTimingEpsilonNs) {
              return false;
            }
          }
          signal.slew[state] = std::max(signal.slew[state], old_child.signal.slew[state] + signal.slew[state] - reference->slew[state]);
        }
      }
      const auto electrical = signal.electricalSlew();
      const bool trunk_child = _nodes[child].generated && _nodes[child].driver();
      const double child_slew_epsilon = ctx.objective == Objective::kPadding && !changed_load ? kTimingEpsilonNs : kElectricalEpsilon;
      for (std::size_t edge = 0; edge < electrical.values.size(); ++edge) {
        const bool falling = (edge & 1U) != 0U;
        const double old_input_slew_limit = old_child.inputLimitNs(falling);
        const double input_slew_limit = _nodes[child].inputLimitNs(falling);
        const double slew = electrical.values[edge];
        const double old_slew = old_electrical.values[edge];
        if (!present(electrical.valid, edge)) {
          continue;
        }
        if (edge >= 2U && trunk_child) {
          const double wire_slew_limit = RobustTrunkWireSlewLimit(_environment->robust_slew_limit_ns);
          const double driver_slew = present(node.output_slew.valid, edge) ? node.output_slew.values[edge] : 0.0;
          const double wire_slew = std::max(0.0, slew - driver_slew);
          const double old_driver_slew = reference != nullptr && present(old.output_slew.valid, edge) ? old.output_slew.values[edge] : 0.0;
          const double old_wire_slew = reference != nullptr ? std::max(0.0, old_slew - old_driver_slew) : 0.0;
          if (child >= trial.original_size && wire_slew > wire_slew_limit + kElectricalEpsilon) {
            ctx.insertion_exceeds_robust_slew = true;
          }
          if (!use_design_limits && !ctx.repair && (changed_load || reference == nullptr) && child < trial.original_size
              && wire_slew > std::max(wire_slew_limit, old_wire_slew) + child_slew_epsilon) {
            return false;
          }
        }
        if (!downsize_slew_ok(edge, old_slew, slew)
            || !within(old_slew > old_input_slew_limit ? old_slew : std::min(input_slew_limit, old_slew), slew, input_slew_limit, ctx.objective)
            || (!use_design_limits && protects_slew_target && child < trial.original_size
                && slew > std::max(_environment->slew_target_ns, old_slew) + kElectricalEpsilon)) {
          return false;
        }
      }
      trial.save(child);
      _nodes[child].signal = signal;
    }
  }
  return true;
}

auto ClockTreeModel::recomputeDirtyWindows(const EditContext& ctx, Trial& trial) -> void
{
  std::unordered_map<NodeId, std::size_t> pending_children;
  const auto mark_ancestors = [&](NodeId id) -> void {
    for (auto node = id; node != kNoNode && pending_children.try_emplace(node, 0U).second; node = _nodes[node].parent) {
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
  for (const auto& [id, count] : pending_children) {
    const auto parent = _nodes[id].parent;
    if (parent != kNoNode) {
      ++pending_children.at(parent);
    }
  }
  std::vector<NodeId> ready;
  for (const auto& [id, count] : pending_children) {
    if (count == 0U) {
      ready.push_back(id);
    }
  }
  for (std::size_t i = 0U; i < ready.size(); ++i) {
    const auto id = ready[i];
    trial.save(id);
    _nodes[id].window = recalculate(id);
    const auto parent = _nodes[id].parent;
    if (parent != kNoNode && --pending_children.at(parent) == 0U) {
      ready.push_back(parent);
    }
  }
  for (const auto id : trial.roots) {
    indexRoot(id, true);
  }
}

auto ClockTreeModel::evaluateEditAcceptance(const EditContext& ctx, const TimingWindow& after) -> bool
{
  for (const auto& [id, limit] : ctx.route_limits) {
    if (_nodes[id].active && !noLater(limit, exposedLateWindow(id))) {
      return false;
    }
  }
  const double useful_delay_ns = kTimingEpsilonNs;
  // An independently routed subgroup can improve its own early edge while
  // another subgroup still holds the same minimum at their common ancestor.
  const auto delays_early_edge = [&](NodeId id, const TimingWindow& old) -> bool {
    const auto next = window(id);
    if (!ctx.padding_limits.empty() && !noLater(ctx.padding_limits[id], next)) {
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
  const auto padded_leaves
      = std::accumulate(ctx.old_padded.begin(), ctx.old_padded.end(), std::size_t{0},
                        [](std::size_t count, const TimingWindow& branch_window) -> std::size_t { return count + branch_window.leaf_stages; });
  const bool useful_padding = ctx.objective != Objective::kPadding || padded_leaves > 1U || after.skew() < ctx.before.skew() - kTimingEpsilonNs;
  const bool improves_fom = (after.latest() + after.skew()) * ctx.next_area < (ctx.before.latest() + ctx.before.skew()) * _area;
  const auto improves_other_edit = [&]() -> bool {
    return within_final_budget && preserves_early_edges && useful_padding && new_utilization
           && (!protect_margin_skew || ctx.before.preservesDelaySkewBudget(after))
           && improves(ctx.objective, ctx.before, after, ctx.old_focus, window(ctx.focus), ctx.old_utilization, *new_utilization, ctx.old_wire, ctx.new_wire,
                       useful_delay_ns)
           && std::ranges::equal(ctx.padded, ctx.old_padded, delays_early_edge) && (!ctx.before_coupled || [&]() -> bool {
                const auto after_coupled = coupledTimingWindows().clock;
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
  const bool improves_tree = ctx.cut == nullptr ? improves_other_edit() : improves_cut();
  const bool defer_insertion = ctx.insertion != nullptr && ctx.insertion_exceeds_robust_slew;
  if (ctx.insertion != nullptr) {
    ctx.insertion->electrically_legal = !defer_insertion;
    ctx.insertion->above_robust_slew = improves_tree && defer_insertion;
    if (ctx.objective == Objective::kPadding && !defer_insertion && !improves_tree) {
      for (const auto id : ctx.padded) {
        const auto next = window(id);
        if ((!ctx.padding_limits.empty() && !noLater(ctx.padding_limits[id], next)) || !noLater(ctx.before, next)) {
          ctx.insertion->late_overflow.push_back(id);
        }
      }
    }
  }
  return improves_tree && !defer_insertion && (ctx.cut == nullptr || !ctx.cut->observe_only);
}

auto ClockTreeModel::edit(const std::vector<std::pair<NodeId, Branch>>& replacements, NodeId focus, Objective objective, InsertionTrial* insertion,
                          const TimingWindow* recovery_baseline, CutTrial* cut, SourceLoadMoveScore* source_load_trial, SizingCache* sizing_cache) -> bool
{
  const auto source = objective == Objective::kSourceLoad ? _nodes[focus].parent : kNoNode;
  if (objective == Objective::kSourceLoad
      && (source == kNoNode || !_nodes[source].active || _nodes[source].parent != kNoNode || _nodes[source].cell != nullptr || !_nodes[source].edit_net)) {
    return false;
  }
  const auto padded = insertion == nullptr ? std::span<const NodeId>{} : insertion->padded;
  const auto padding_limits = insertion == nullptr ? std::span<const TimingWindow>{} : insertion->padding_limits;
  double next_area = _area;
  for (const auto& [id, next] : replacements) {
    if (id < _nodes.size() && _nodes[id].generated && _nodes[id].active) {
      next_area -= _nodes[id].cell->area_um2;
    }
    if (next.generated && next.active) {
      next_area += next.cell->area_um2;
    }
  }
  if (cut != nullptr) {
    cut->area_um2 = next_area;
  }
  if (next_area > _area_ceiling + 1e-9) {
    if (cut != nullptr) {
      cut->rejection = "area_ceiling";
    }
    return false;
  }
  const bool strict_recovery = objective == Objective::kEarlyDownsize || objective == Objective::kRepeaterCollapse;
  const bool coupled_locally = _environment->routing->hasSpatialCoupling();
  const auto before_coupled = strict_recovery && !coupled_locally ? std::optional{coupledTimingWindows().clock} : std::nullopt;
  const auto before = window();
  const auto old_focus = window(focus);
  std::vector<TimingWindow> old_padded;
  old_padded.reserve(padded.size());
  for (const auto id : padded) {
    old_padded.push_back(window(id));
  }
  const bool repair = objective == Objective::kMargin && utilization(focus, false) > 1.0;
  const auto old_utilization = objectiveValue(focus, source, objective, repair);
  if (!old_utilization) {
    return false;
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
  Trial trial{.tree = this, .original_size = _nodes.size(), .saved = {}, .roots = {}};
  collectAffectedNets(replacements, objective, trial, ctx.primary, ctx.affected);
  for (const auto id : ctx.affected) {
    if (id == _nodes.size()) {
      continue;
    }
    if (const auto timing = price(id, sizing_cache)) {
      ctx.previous.emplace(id, *timing);
    } else {
      return false;
    }
    if (isRecovery(objective) && ctx.primary.contains(id)) {
      if (coupled_locally && _nodes[id].generated && _nodes[id].cell != nullptr) {
        // Area recovery may consume independent routing margin up to the late frontier.
        auto limit = exposedLateWindow(id);
        for (std::size_t edge = 2; edge < limit.max.size(); ++edge) {
          limit.max[edge] = std::max(limit.max[edge], before.max[edge]);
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
  if (!repriceAffectedNets(ctx, trial)) {
    trial.finish(false);
    return false;
  }
  recomputeDirtyWindows(ctx, trial);
  const auto after = window();
  const bool accepted = evaluateEditAcceptance(ctx, after) && preservesClockPaths(trial, after);
  if (accepted && source_load_trial != nullptr) {
    *source_load_trial = {std::max(_nodes[source].cap_pf, _nodes[source].timing_cap_pf), ctx.new_wire, after.skew(), after.latest()};
  }
  if (accepted && source_load_trial == nullptr) {
    _area = next_area;
    ++_edits;
    if (_track_sizing_edits) {
      // The rollback snapshots contain each modified pre-existing node once.
      for (const auto& [id, before] : trial.saved) {
        const auto& retained = _nodes[id];
        if (before.active && retained.active && before.cell != nullptr && retained.cell != nullptr && before.cell != retained.cell
            && before.cell->cell_master != retained.cell->cell_master) {
          ++_sizing_edits;
        }
      }
    }
  } else {
    for (const auto id : trial.roots) {
      indexRoot(id, false);
    }
    trial.finish(false);
  }
  return accepted;
}

}  // namespace icts::optimization
