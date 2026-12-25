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

struct ClockTreeModel::Trial
{
  ClockTreeModel* tree;
  std::size_t original_size;
  std::vector<std::pair<NodeId, Branch>> saved;
  std::vector<SavedWindow> saved_windows;
  std::set<NodeId> roots;
  std::vector<NodeId> changed_arrivals;
  std::vector<NodeId> changed_route_drivers;
  bool verified_wide_forks = false;

  // Slots are one-based: positive for physical snapshots, negative for
  // ancestors whose only change is a new immutable timing window.
  explicit Trial(ClockTreeModel& model) : tree(&model), original_size(model._nodes.size())
  {
    if (model._saved_slots.size() < original_size) {
      model._saved_slots.resize(original_size);
    }
  }

  auto clearSlots() -> void
  {
    for (const auto& entry : saved) {
      tree->_saved_slots[entry.first] = 0;
    }
    for (const auto& entry : saved_windows) {
      tree->_saved_slots[entry.id] = 0;
    }
  }

  ~Trial() { clearSlots(); }

  auto save(NodeId id) -> void
  {
    if (id < original_size && tree->_saved_slots[id] == 0) {
      saved.emplace_back(id, tree->_nodes[id]);
      tree->_saved_slots[id] = std::ssize(saved);
    }
  }

  auto saveWindow(NodeId id) -> void
  {
    if (id < original_size && tree->_saved_slots[id] == 0) {
      const auto& node = tree->_nodes[id];
      saved_windows.push_back({id, node.downstream_window, node.timing_revision});
      tree->_saved_slots[id] = -std::ssize(saved_windows);
    }
  }

  [[nodiscard]] auto original(NodeId id) const -> const Branch&
  {
    const auto slot = id < original_size ? tree->_saved_slots[id] : 0;
    return slot > 0 ? saved[slot - 1].second : tree->_nodes[id];
  }

  [[nodiscard]] auto preservesPinAccess(NodeId id) const -> bool
  {
    const auto& routing = *tree->_environment->routing;
    const auto& nodes = tree->_nodes;
    const auto& driver = nodes[id].driverData();
    const auto& previous = original(id).driverData();
    const auto resized_in_place = [&](NodeId stage) {
      const auto& old = original(stage).driverData();
      const auto& next = nodes[stage].driverData();
      return old.cell != next.cell && old.placement && next.placement && old.placement->origin == next.placement->origin
             && old.placement->orientation == next.placement->orientation;
    };
    const bool same_loads = id < original_size && driver.children == previous.children;
    const bool same_output = driver.output == previous.output;
    bool pin_offsets_only = same_loads && (same_output || resized_in_place(id));
    double before = 0.0;
    double after = 0.0;
    // An unobstructed Manhattan bend does not imply a clear direct segment.
    // Unchanged edges cancel. A new edge has no inherited crossing budget.
    for (const auto child : driver.children) {
      const auto& prior = original(child);
      const bool existing = id < original_size && child < original_size && prior.parent == id;
      const bool same_input = prior.input == nodes[child].input;
      if (existing && same_output && same_input) {
        continue;
      }
      const double old_length = existing ? routing.pinAccessCrossingUm(previous.output, prior.input) : 0.0;
      const double length = routing.pinAccessCrossingUm(driver.output, nodes[child].input);
      if (old_length == 0.0 && length > 0.0) {
        return false;
      }
      before += old_length;
      after += length;
      pin_offsets_only &= same_input || resized_in_place(child);
    }
    if (pin_offsets_only || after <= before) {
      return true;
    }
    if (!same_loads && id < original_size) {
      for (const auto child : previous.children) {
        if (!nodes[child].active || nodes[child].parent != id) {
          before += routing.pinAccessCrossingUm(previous.output, original(child).input);
        }
      }
    }
    const auto roundoff = std::numeric_limits<double>::epsilon() * (previous.children.size() + driver.children.size()) * std::max(before, after);
    return after <= before + roundoff;
  }

  [[nodiscard]] auto originalWindow(NodeId id) const -> TimingWindow
  {
    const auto slot = id < original_size ? tree->_saved_slots[id] : 0;
    if (slot < 0 && saved_windows[-slot - 1].window) {
      return *saved_windows[-slot - 1].window;
    }
    return original(id).localWindow();
  }

  auto finish(bool accepted) -> void
  {
    if (!accepted) {
      for (auto& [id, original] : saved) {
        tree->_nodes[id] = std::move(original);
      }
      for (const auto& window : saved_windows) {
        window.restore(tree->_nodes[window.id]);
      }
      tree->_nodes.resize(original_size);
      if (!tree->_path_route_delays.empty()) {
        tree->_path_route_delays.resize(original_size);
        for (const auto& entry : saved) {
          tree->_path_route_delays[entry.first] = tree->stageRouteDelay(entry.first);
        }
      }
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
  bool before_skew_balance = false;
  bool repair = false;
  TimingWindow before{};
  TimingWindow old_focus{};
  std::vector<TimingWindow> old_padded;
  double old_utilization = 0.0;
  std::optional<TimingWindow> before_coupled = std::nullopt;
  std::set<NodeId> primary;
  std::set<NodeId> affected;
  std::map<NodeId, std::shared_ptr<const NetTiming>> previous;
  std::map<NodeId, double> critical_drivers;
  std::map<NodeId, TimingWindow> route_limits;
  double old_wire = 0.0;
  double new_wire = 0.0;
  bool insertion_exceeds_robust_slew = false;
};

auto ClockTreeModel::beginPaddingJournal() -> void
{
  _padding_journal.emplace();
}

auto ClockTreeModel::keepPaddingPrefix() -> void
{
  _padding_journal->clear();
}

auto ClockTreeModel::finishPaddingJournal(bool keep) -> void
{
  if (!keep) {
    _occupied.reset();
    _retained_wide_forks_verified = false;
    for (auto& edit : *_padding_journal | std::views::reverse) {
      for (const auto root : edit.roots) {
        indexRoot(root, false);
      }
      for (auto& [id, node] : edit.nodes) {
        _nodes[id] = std::move(node);
      }
      for (const auto& window : edit.windows) {
        window.restore(_nodes[window.id]);
      }
      _nodes.resize(edit.node_count);
      for (const auto root : edit.roots) {
        indexRoot(root, true);
      }
      for (const auto path : edit.drifted_paths) {
        _drifted_clock_paths.erase(path);
        _drifted_forks_with_new_ancestors.erase(path);
      }
      _captured_edits.resize(edit.captured_count);
      _sizing_edits = edit.sizing_count;
      _area = edit.area;
      _topology_edited = edit.topology_edited;
      _coupled_snapshot.reset();
      --_edits;
      _rejected_late_sizes.clear();
    }
    if (!_padding_journal->empty() && _clock_paths) {
      // An earlier accepted padding stage can itself be the common
      // ancestor. Drop all values from the rejected suffix, even when
      // a future insertion happens to reuse its node identifier.
      if (!_path_route_delays.empty()) {
        _path_route_delays.resize(_nodes.size());
        for (const auto id : stageIds()) {
          _path_route_delays[id] = stageRouteDelay(id);
        }
      }
      _changed_path_arrivals.assign(_nodes.size(), true);
      _retained_path_arrivals.resize(_nodes.size());
      for (NodeId id = 0; id < _nodes.size(); ++id) {
        if (_nodes[id].active) {
          _retained_path_arrivals[id] = pathArrival(id);
        }
      }
    }
  }
  _padding_journal.reset();
}

auto ClockTreeModel::protectClockPaths(std::span<const ClockPathBudget> paths, double target_ns, std::span<const double> slack_reserve,
                                       std::span<const ClockPathBudget> retained_paths) -> void
{
  _clock_paths.reset();
  _rejected_late_sizes.clear();
  _changed_path_arrivals.clear();
  _retained_path_arrivals.clear();
  _path_route_delays.clear();
  _drifted_clock_paths.clear();
  _fork_path_topology_changed.clear();
  _drifted_forks_with_new_ancestors.clear();
  _retained_wide_forks_verified = false;
  if (paths.empty()) {
    return;
  }
  auto index = std::make_shared<ClockPathIndex>();
  index->target_ns = target_ns;
  index->paths.reserve(paths.size());
  index->fork_legs.reserve(paths.size());
  index->endpoint_offsets.resize(_nodes.size() + 1U);
  index->fork_offsets.resize(_nodes.size() + 1U);
  index->initial_arrivals.resize(_nodes.size());
  _changed_path_arrivals.resize(_nodes.size(), false);
  _retained_path_arrivals.resize(_nodes.size());
  if (_environment->checkpoint == Checkpoint::kSkewBalance && std::ranges::any_of(paths, &ClockPathBudget::connectsSinks)) {
    _path_route_delays.resize(_nodes.size());
    for (const auto id : stageIds()) {
      _path_route_delays[id] = stageRouteDelay(id);
    }
  }
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    index->initial_arrivals[id] = pathArrival(id);
  }
  for (std::size_t i = 0U; i < paths.size(); ++i) {
    const auto& path = paths[i];
    if (path.late == kNoNode || path.early == kNoNode || (path.late == path.early && path.late_edge == path.early_edge)) {
      continue;
    }
    auto baseline = path;
    const auto& from = index->initial_arrivals[path.late];
    const auto& to = index->initial_arrivals[path.early];
    const auto fork = FindClockFork(_nodes, path.late, from.depth, path.early, to.depth);
    baseline.common_ancestor = fork.ancestor;
    const auto ancestor = baseline.common_ancestor;
    baseline.timing
        = baseline.measure(from.values, to.values,
                           ancestor != kNoNode && baseline.sharesTransition(_nodes[ancestor].signal) ? &index->initial_arrivals[ancestor].values : nullptr);
    if (!retained_paths.empty() && retained_paths[i].late != kNoNode) {
      // A repair cannot spend slack already lost by the measured proposal.
      const double floor = std::min(0.0, retained_paths[i].timing.slack_ns);
      baseline.timing.slack_ns = std::max(baseline.timing.slack_ns, floor);
    }
    index->edge_pairs[2U * baseline.late_edge + baseline.early_edge] = true;
    ++index->endpoint_offsets[baseline.late + 1U];
    if (baseline.early != baseline.late) {
      ++index->endpoint_offsets[baseline.early + 1U];
    }
    index->paths.push_back(baseline);
    if (!slack_reserve.empty()) {
      index->slack_reserve.push_back(i < slack_reserve.size() ? slack_reserve[i] : 0.0);
    }
    const std::pair legs{fork.late_leg, fork.early_leg};
    index->fork_legs.push_back(legs);
    for (const auto leg : {legs.first, legs.second}) {
      if (leg != kNoNode) {
        ++index->fork_offsets[leg + 1U];
      }
    }
  }
  auto& offsets = index->endpoint_offsets;
  std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
  index->endpoint_paths.resize(offsets.back());
  auto slots = offsets;
  for (std::size_t check = 0; check < index->paths.size(); ++check) {
    const auto& path = index->paths[check];
    index->endpoint_paths[slots[path.late]++] = static_cast<std::uint32_t>(check);
    if (path.early != path.late) {
      index->endpoint_paths[slots[path.early]++] = static_cast<std::uint32_t>(check);
    }
  }
  auto& fork_offsets = index->fork_offsets;
  std::partial_sum(fork_offsets.begin(), fork_offsets.end(), fork_offsets.begin());
  index->fork_paths.resize(fork_offsets.back());
  slots = fork_offsets;
  for (std::size_t check = 0U; check < index->fork_legs.size(); ++check) {
    const auto [high, low] = index->fork_legs[check];
    for (const auto leg : {high, low}) {
      if (leg != kNoNode) {
        index->fork_paths[slots[leg]++] = static_cast<std::uint32_t>(check);
      }
    }
  }
  if (_environment->checkpoint >= Checkpoint::kDelayReduction && std::ranges::any_of(index->paths, &ClockPathBudget::connectsSinks)) {
    index->sink_groups = ClockSkewGroups(index->paths, _nodes.size());
    index->group_skew_ceiling_ns.resize(_nodes.size(), target_ns);
    if (!_path_route_delays.empty()) {
      index->projected_group_skew_ceiling_ns.resize(_nodes.size(), target_ns);
    }
    const bool protect_hold_margin = _environment->independent_routes && _environment->checkpoint == Checkpoint::kSkewBalance && !_path_route_delays.empty()
                                     && _environment->routing->hasSpatialCoupling();
    double hold_floor = std::numeric_limits<double>::infinity();
    double projected_hold_floor = hold_floor;
    double setup_wns_floor = 0.0;
    double projected_setup_wns_floor = 0.0;
    for (const auto& path : index->paths) {
      if (path.kind == FastStaTimingCheckKind::kSetup && std::isfinite(path.timing.slack_ns)) {
        setup_wns_floor = std::min(setup_wns_floor, path.timing.slack_ns);
      }
      if (path.connectsSinks()) {
        const auto group = index->sink_groups[path.late];
        auto& ceiling = index->group_skew_ceiling_ns[group];
        ceiling = std::max(ceiling, path.timing.skew_ns);
        if (!_path_route_delays.empty()) {
          auto& projected = index->projected_group_skew_ceiling_ns[group];
          const auto id = path.common_ancestor;
          const bool shared = id != kNoNode && path.sharesTransition(_nodes[id].signal);
          const auto prefix = shared ? index->initial_arrivals[id].projected() : TimingValues{};
          const auto timing
              = path.measure(index->initial_arrivals[path.late].projected(), index->initial_arrivals[path.early].projected(), shared ? &prefix : nullptr);
          projected = std::max(projected, timing.skew_ns);
          if (path.kind == FastStaTimingCheckKind::kSetup && std::isfinite(timing.slack_ns)) {
            projected_setup_wns_floor = std::min(projected_setup_wns_floor, timing.slack_ns);
          }
          if (protect_hold_margin && path.kind == FastStaTimingCheckKind::kHold) {
            hold_floor = std::min(hold_floor, path.timing.slack_ns);
            projected_hold_floor = std::min(projected_hold_floor, timing.slack_ns);
          }
        }
      }
    }
    if (std::isfinite(hold_floor)) {
      index->hold_floor_ns = hold_floor;
      index->projected_hold_floor_ns = projected_hold_floor;
    }
    index->setup_wns_floor_ns = setup_wns_floor;
    index->projected_setup_wns_floor_ns = projected_setup_wns_floor;
  }
  _fork_path_topology_changed.resize(index->paths.size());
  _clock_paths = std::move(index);
}

auto ClockTreeModel::skewCandidates(std::size_t budget, bool require_padding_depth) const -> std::vector<ClockPathBudget>
{
  if (!hasConnectedClockPaths() || budget == 0U) {
    return {};
  }
  const auto& index = *_clock_paths;
  const auto rank = [&](const ClockPathBudget& path) {
    const double hold = path.kind == FastStaTimingCheckKind::kHold ? std::min(0.0, path.timing.slack_ns) : 0.0;
    return std::tuple{hold, -path.timing.skew_ns, path.late, path.early, path.late_edge, path.early_edge};
  };
  std::vector<std::optional<ClockPathBudget>> frontier(_nodes.size());
  std::vector<PathArrival> arrivals(_nodes.size());
  std::vector<std::optional<std::size_t>> depths(require_padding_depth ? _nodes.size() : 0U);
  const auto pad_depth = [&](NodeId id) {
    auto& depth = depths[id];
    if (!depth) {
      depth = generatedDepth(id);
    }
    return *depth;
  };
  const auto sample = [&](NodeId id) -> TimingValues {
    auto& arrival = arrivals[id];
    if (arrival.depth == 0U) {
      arrival = pathArrival(id);
    }
    return arrival.projected();
  };
  for (auto path : index.paths) {
    if (!path.connectsSinks()) {
      continue;
    }
    const auto ancestor = FindClockFork(_nodes, path.late, depth(path.late) + 1U, path.early, depth(path.early) + 1U).ancestor;
    const auto shared = ancestor != kNoNode && path.sharesTransition(_nodes[ancestor].signal);
    const auto prefix = shared ? sample(ancestor) : TimingValues{};
    path.timing = path.measure(sample(path.late), sample(path.early), shared ? &prefix : nullptr);
    if (!path.needsBalance(path.timing, index.target_ns)) {
      continue;
    }
    // Late-leg resizing and early-leg padding act on different sites.
    if (require_padding_depth && pad_depth(path.early) >= pad_depth(path.late)) {
      continue;
    }
    const auto endpoint = require_padding_depth ? path.early : path.late;
    const auto parent = _nodes[endpoint].parent;
    auto& best = frontier[parent == kNoNode ? endpoint : parent];
    if (!best || rank(path) < rank(*best)) {
      best = path;
    }
  }
  std::vector<ClockPathBudget> candidates;
  for (auto& path : frontier) {
    if (path) {
      candidates.push_back(std::move(*path));
    }
  }
  std::ranges::sort(candidates, {}, rank);
  std::vector<bool> seen(_nodes.size());
  std::vector<ClockPathBudget> selected;
  selected.reserve(std::min(budget, candidates.size()));
  // Give each timing-connected component a candidate before spending the
  // remaining work on repeated branches of a large component.
  for (const auto& path : candidates) {
    const auto group = index.sink_groups[path.late];
    if (!seen[group]) {
      selected.push_back(path);
      seen[group] = true;
    }
    if (selected.size() == budget) {
      return selected;
    }
  }
  for (const auto& path : candidates) {
    const auto group = index.sink_groups[path.late];
    if (!seen[group]) {
      selected.push_back(path);
    }
    seen[group] = false;
    if (selected.size() == budget) {
      break;
    }
  }
  std::ranges::sort(selected, {}, rank);
  return selected;
}

auto ClockTreeModel::preservesPaddedClockPaths() const -> bool
{
  return preservesClockPaths(nullptr, window(), Objective::kBalance);
}

auto ClockTreeModel::pathArrival(NodeId id) const -> PathArrival
{
  PathArrival arrival;
  // Preserve sink-to-root addition order for directed clock checks.
  for (auto cursor = id, receiver = id; cursor != kNoNode; receiver = cursor, cursor = _nodes[cursor].parent) {
    for (std::size_t edge = 0U; edge < arrival.values.size(); ++edge) {
      arrival.values[edge] += _nodes[cursor].signal.arrival[edge];
    }
    ++arrival.depth;
    if (!_path_route_delays.empty() && cursor != id) {
      const auto& driver = _nodes[cursor];
      const double wire = _environment->independent_routes
                              ? DetailedRouteWireDelay(_environment->routing->rc(), driver, _nodes[receiver], driver.driverData().route_load_reserve_pf)
                              : 0.0;
      arrival.route_delay[0] += _path_route_delays[cursor][2] + wire;
      arrival.route_delay[1] += _path_route_delays[cursor][3] + wire;
    }
  }
  return arrival;
}

auto ClockTreeModel::extendPathArrival(NodeId id, PathArrival prefix) const -> PathArrival
{
  const auto& node = _nodes[id];
  if (node.parent != kNoNode && !_path_route_delays.empty()) {
    const auto& driver = _nodes[node.parent];
    const double wire
        = _environment->independent_routes ? DetailedRouteWireDelay(_environment->routing->rc(), driver, node, driver.driverData().route_load_reserve_pf) : 0.0;
    prefix.route_delay[0] += _path_route_delays[node.parent][2] + wire;
    prefix.route_delay[1] += _path_route_delays[node.parent][3] + wire;
  }
  for (std::size_t edge = 0; edge < prefix.values.size(); ++edge) {
    prefix.values[edge] += node.signal.arrival[edge];
  }
  ++prefix.depth;
  return prefix;
}

auto ClockTreeModel::propagatePathArrivals(std::span<const NodeId> changed, std::span<PathArrival> samples) const -> void
{
  // Invalidate just the prefixes we will read. A clean parent shared by
  // several dirty roots needs only one cold walk, even across sibling edits.
  for (const auto id : changed) {
    if (const auto parent = _nodes[id].parent; parent != kNoNode) {
      samples[parent].depth = 0U;
    }
  }
  for (const auto id : changed) {
    const auto parent = _nodes[id].parent;
    if (parent != kNoNode && samples[parent].depth == 0U) {
      samples[parent] = pathArrival(parent);
    }
    samples[id] = extendPathArrival(id, parent == kNoNode ? PathArrival{} : samples[parent]);
  }
}

auto ClockTreeModel::preservesClockPaths(Trial* trial, const TimingWindow& clock, Objective objective, std::vector<std::size_t>* newly_drifted,
                                         std::vector<NodeId>* padding_blocked, SizingCache* sizing_cache, bool improves_domain_skew) const -> bool
{
  if (!_clock_paths) {
    return true;
  }
  const auto& limits = *_clock_paths;
  const bool connected_scope = trial != nullptr && hasConnectedClockPaths();
  const bool connected_balance = connected_scope && _environment->checkpoint == Checkpoint::kSkewBalance;
  std::atomic<bool> improves_hold{false};
  std::atomic<double> skew_reduction_ns{0.0};
  const auto makes_progress = [&] {
    return !connected_balance || improves_domain_skew || improves_hold.load(std::memory_order_relaxed)
           || skew_reduction_ns.load(std::memory_order_relaxed) > kTimingEpsilonNs;
  };
  // Compare the clock envelope in both directions. Common insertion cancels in
  // each analysis; if the whole clock fits within target_ns for every active
  // edge pair, both nominal skew and every divergent fork bound fit as well.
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
  const bool wide_clock = !connected_scope && exposed(clock, {});
  if (trial != nullptr) {
    trial->verified_wide_forks = wide_clock && objective != Objective::kPadding;
  }
  const bool can_reuse_forks = trial != nullptr && _retained_wide_forks_verified;
  auto& samples = _path_scratch.arrivals;
  auto& sampled = _path_scratch.sampled;
  auto& sample_epoch = _path_scratch.sample_epoch;
  if (++sample_epoch == 0U) {
    std::ranges::fill(sampled, 0U);
    ++sample_epoch;
  }
  if (samples.size() < _nodes.size()) {
    samples.resize(_nodes.size());
    sampled.resize(_nodes.size());
  }
  enum class ArrivalChange : unsigned char
  {
    kUnknown,
    kUnchanged,
    kChanged,
  };
  std::vector<ArrivalChange> changes(trial == nullptr ? 0U : _nodes.size());
  bool prepared_changes = false;
  const auto dirtied = [&](NodeId id) {
    if (trial == nullptr) {
      return false;
    }
    if (prepared_changes) {
      return changes[id] == ArrivalChange::kChanged;
    }
    auto ancestor = id;
    while (ancestor != kNoNode && changes[ancestor] == ArrivalChange::kUnknown) {
      ancestor = _nodes[ancestor].parent;
    }
    const auto state = ancestor == kNoNode ? ArrivalChange::kUnchanged : changes[ancestor];
    for (auto node = id; node != ancestor; node = _nodes[node].parent) {
      changes[node] = state;
    }
    return state == ArrivalChange::kChanged;
  };
  const auto sample = [&](NodeId id) -> PathArrival {
    if (id < _changed_path_arrivals.size() && !dirtied(id)) {
      if (!_changed_path_arrivals[id]) {
        return limits.initial_arrivals[id];
      }
      if (_retained_path_arrivals[id].depth != 0U) {
        return _retained_path_arrivals[id];
      }
    }
    if (prepared_changes || sampled[id] == sample_epoch) {
      return samples[id];
    }
    // Price a missing prefix once, without recursive calls on deep trunks.
    auto& prefix = _path_scratch.prefix;
    prefix.clear();
    auto ancestor = id;
    while (ancestor != kNoNode && sampled[ancestor] != sample_epoch) {
      prefix.push_back(ancestor);
      ancestor = _nodes[ancestor].parent;
    }
    auto value = ancestor == kNoNode ? PathArrival{} : samples[ancestor];
    for (const auto node : prefix | std::views::reverse) {
      value = extendPathArrival(node, value);
      samples[node] = value;
      sampled[node] = sample_epoch;
    }
    return value;
  };
  const auto fork_bound = [&](const ClockPathBudget& path, const TimingValues& late_after, const TimingValues& early_after) -> double {
    const auto leg_bound = [&](NodeId leg, bool take_max) -> TimingValues {
      const auto& offset = sample(leg).values;
      const auto& win = take_max ? _nodes[leg].localWindow().max : _nodes[leg].localWindow().min;
      TimingValues result{};
      for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = win[i] + offset[i];
      }
      return result;
    };
    return ClockForkBound(
        path, _nodes, late_after, early_after, [&](NodeId id) { return sample(id).depth; },
        [&](NodeId leg, bool take_max) { return leg_bound(leg, take_max); });
  };
  enum class CheckResult : unsigned char
  {
    kPreserved,
    kDrifted,
    kRejected,
    kSkewCeiling,
  };
  // The path index stores the exact common ancestor and both fork legs.
  // Retained reparentings invalidate their incident paths. An uncommitted
  // change of parent also requires a fresh walk for the proposed tree.
  const bool trial_reparented
      = trial && std::ranges::any_of(trial->saved, [&](const auto& saved) { return saved.second.parent != _nodes[saved.first].parent; });
  const auto verify_check = [&](std::size_t check, bool drifted_before) -> CheckResult {
    const auto& path = limits.paths[check];
    const auto unchanged = [&](NodeId id) { return !_changed_path_arrivals[id] && !dirtied(id); };
    if (unchanged(path.late) && unchanged(path.early)) {
      return CheckResult::kPreserved;
    }
    if (can_reuse_forks && drifted_before && !_fork_path_topology_changed[check] && !dirtied(path.late) && !dirtied(path.early)) {
      const auto [high, low] = limits.fork_legs[check];
      const auto unchanged_window = [&](NodeId leg, bool upper) {
        if (leg == kNoNode) {
          return true;
        }
        const auto& before = trial->originalWindow(leg);
        const auto& after = _nodes[leg].localWindow();
        return upper ? before.max == after.max : before.min == after.min;
      };
      // No endpoint moved relative to the retained tree, so its ancestors
      // and their arrival offsets are identical. The only inputs that could
      // invalidate the retained fork certificate are its two branch windows.
      if (unchanged_window(high, true) && unchanged_window(low, false)) {
        return CheckResult::kPreserved;
      }
    }
    const auto late_sample = sample(path.late);
    const auto early_sample = sample(path.early);
    const auto& late_after = late_sample.values;
    const auto& early_after = early_sample.values;
    const bool indexed = trial != nullptr && !_fork_path_topology_changed[check];
    const auto fork = indexed && !trial_reparented ? ClockFork{path.common_ancestor, limits.fork_legs[check].first, limits.fork_legs[check].second}
                                                   : FindClockFork(_nodes, path.late, late_sample.depth, path.early, early_sample.depth);
    const bool shared = fork.ancestor != kNoNode && path.sharesTransition(_nodes[fork.ancestor].signal);
    const auto shared_arrival = shared ? sample(fork.ancestor) : PathArrival{};
    const auto* common = shared ? &shared_arrival.values : nullptr;
    const auto next = path.measure(late_after, early_after, common);
    if (connected_scope) {
      const auto retained_arrival
          = [&](NodeId id) -> const PathArrival& { return _changed_path_arrivals[id] ? _retained_path_arrivals[id] : limits.initial_arrivals[id]; };
      const auto& late_retained = retained_arrival(path.late);
      const auto& early_retained = retained_arrival(path.early);
      const auto& baseline = *trial;
      const auto previous = [&](NodeId id) -> const Branch& { return id < baseline.original_size ? baseline.original(id) : _nodes[id]; };
      const auto prior
          = indexed ? path.common_ancestor : FindClockForkByParent(path.late, late_retained.depth, path.early, early_retained.depth, [&](NodeId id) {
                                               return previous(id).parent;
                                             }).ancestor;
      const auto* prefix = prior != kNoNode && path.sharesTransition(previous(prior).signal) ? &retained_arrival(prior).values : nullptr;
      const auto retained = path.measure(late_retained.values, early_retained.values, prefix);
      const double ceiling = path.connectsSinks() ? limits.group_skew_ceiling_ns[limits.sink_groups[path.late]] : std::max(limits.target_ns, retained.skew_ns);
      const bool checks_skew = _environment->checkpoint != Checkpoint::kDelayReduction;
      const auto affected = !limits.slack_reserve.empty() && (dirtied(path.late) || dirtied(path.early));
      const double reserve = affected ? limits.slack_reserve[check] : 0.0;
      const double effective_target = _environment->padding_skew_bound_ns.value_or(limits.target_ns);
      const double setup_skew_bound = std::max(effective_target, ceiling);
      const bool relax_setup = (_environment->checkpoint == Checkpoint::kDelayReduction || _environment->checkpoint == Checkpoint::kSkewBalance)
                               && path.kind == FastStaTimingCheckKind::kSetup && reserve == 0.0;
      const double retained_floor = relax_setup
                                        ? BalancedSetupSlackFloor(retained.slack_ns, path.slack_at_zero_skew_ns, limits.setup_wns_floor_ns, setup_skew_bound)
                                        : std::min(0.0, retained.slack_ns) + reserve;
      if (next.slack_ns < retained_floor - kTimingEpsilonNs || (checks_skew && next.skew_ns > ceiling + kTimingEpsilonNs)) {
        if (sizing_cache != nullptr) {
          sizing_cache->rejected_path_excess_ns
              = checks_skew ? std::max(retained_floor - next.slack_ns, next.skew_ns - ceiling) : retained_floor - next.slack_ns;
        }
        return next.slack_ns < retained_floor - kTimingEpsilonNs ? CheckResult::kRejected : CheckResult::kSkewCeiling;
      }
      if (connected_balance && path.connectsSinks()) {
        const auto old_projected = prefix ? retained_arrival(prior).projected() : TimingValues{};
        const auto new_projected = common ? shared_arrival.projected() : TimingValues{};
        const auto projected_before = path.measure(late_retained.projected(), early_retained.projected(), prefix ? &old_projected : nullptr);
        const auto projected_after = path.measure(late_sample.projected(), early_sample.projected(), common ? &new_projected : nullptr);
        const auto projected_ceiling = limits.projected_group_skew_ceiling_ns[limits.sink_groups[path.late]];
        const double projected_setup_skew_bound = std::max(effective_target, projected_ceiling);
        const bool hold = path.kind == FastStaTimingCheckKind::kHold;
        double slack_floor = std::min(0.0, projected_before.slack_ns);
        if (hold) {
          slack_floor = std::max(limits.projected_hold_floor_ns, slack_floor);
        } else if (relax_setup) {
          slack_floor
              = BalancedSetupSlackFloor(projected_before.slack_ns, path.slack_at_zero_skew_ns, limits.projected_setup_wns_floor_ns, projected_setup_skew_bound);
        }
        if (projected_after.skew_ns > projected_ceiling + kTimingEpsilonNs || projected_after.slack_ns < slack_floor - kTimingEpsilonNs
            || (hold && next.slack_ns < limits.hold_floor_ns - kTimingEpsilonNs)) {
          if (sizing_cache != nullptr) {
            const double excess = std::max(projected_after.skew_ns - projected_ceiling, slack_floor - projected_after.slack_ns);
            sizing_cache->rejected_path_excess_ns = hold ? std::max(excess, limits.hold_floor_ns - next.slack_ns) : excess;
          }
          return CheckResult::kRejected;
        }
        if (path.kind == FastStaTimingCheckKind::kHold && retained.slack_ns < -kTimingEpsilonNs && next.slack_ns > retained.slack_ns + kTimingEpsilonNs) {
          improves_hold.store(true, std::memory_order_relaxed);
        }
        // The materialized checkpoint scores shared clock groups on
        // directed timing. Keep the projected limits as independent guards.
        const double previous_skew = _environment->independent_routes ? projected_before.skew_ns : retained.skew_ns;
        const double next_skew = _environment->independent_routes ? projected_after.skew_ns : next.skew_ns;
        const double delta = std::max(0.0, previous_skew - limits.target_ns) - std::max(0.0, next_skew - limits.target_ns);
        if (delta != 0.0) {
          skew_reduction_ns.fetch_add(delta, std::memory_order_relaxed);
        }
      }
      return CheckResult::kPreserved;
    }
    if (!path.timing.preserves(next, limits.target_ns)) {
      return next.slack_ns < std::min(0.0, path.timing.slack_ns) - kTimingEpsilonNs ? CheckResult::kRejected : CheckResult::kSkewCeiling;
    }
    // The fork can only change the result when the measured timing would
    // violate a wide fork's budget.
    if (objective != Objective::kPadding && !path.timing.preservesWithWideFork(next)) {
      const auto bound = wide_clock ? fork_bound(path, late_after, early_after) : 0.0;
      if (!(bound <= limits.target_ns + kTimingEpsilonNs) && !(_environment->allow_slack_funded_forks && next.coversForkSpread(bound, limits.target_ns))) {
        return CheckResult::kSkewCeiling;
      }
    }
    const bool drifted = newly_drifted != nullptr
                         && (next.slack_ns < std::min(0.0, path.timing.slack_ns) - kTimingEpsilonNs
                             || (next.skew_ns > path.timing.skew_ns + kTimingEpsilonNs && next.slack_ns < path.timing.slack_ns - kTimingEpsilonNs));
    return drifted ? CheckResult::kDrifted : CheckResult::kPreserved;
  };
  const auto selection_start = std::chrono::steady_clock::now();
  std::vector<NodeId> pending;
  // A changed parent or incoming delay moves every descendant. Mark the
  // roots before any directed check so either endpoint can be sampled on demand.
  if (trial != nullptr) {
    auto changed = trial->changed_route_drivers;
    // New drivers can sit between two changed nodes. Visit them with their
    // descendants so a parallel reader never samples an unpriced prefix.
    for (auto id = trial->original_size; id < _nodes.size(); ++id) {
      changed.push_back(id);
    }
    for (const auto id : changed) {
      changes[id] = ArrivalChange::kChanged;
    }
    for (const auto& [id, previous] : trial->saved) {
      const auto& next = _nodes[id];
      if (next.active && changes[id] != ArrivalChange::kChanged
          && (previous.parent != next.parent || previous.signal.arrival != next.signal.arrival || previous.signal.valid != next.signal.valid)) {
        changed.push_back(id);
        changes[id] = ArrivalChange::kChanged;
      }
    }
    for (const auto id : changed) {
      auto parent = _nodes[id].parent;
      while (parent != kNoNode && changes[parent] != ArrivalChange::kChanged) {
        parent = _nodes[parent].parent;
      }
      if (parent == kNoNode) {
        pending.push_back(id);
      }
    }
  }

  const auto verification_start = std::chrono::steady_clock::now();
  ++_path_work.trials;
  _path_work.selection += verification_start - selection_start;
  struct VerificationTimer
  {
    std::chrono::steady_clock::duration& elapsed;
    std::chrono::steady_clock::time_point start;
    ~VerificationTimer() { elapsed += std::chrono::steady_clock::now() - start; }
  } verify_timer{_path_work.verification, verification_start};
  const auto failed = [](CheckResult result) { return result == CheckResult::kRejected || result == CheckResult::kSkewCeiling; };
  const auto publish = [&](std::size_t check, CheckResult result) {
    if (failed(result) && isFinalDownsize(objective)) {
      _downsize_reason = result == CheckResult::kSkewCeiling                         ? "clock_paths.skew_ceiling"
                         : limits.paths[check].kind == FastStaTimingCheckKind::kHold ? "clock_paths.hold"
                                                                                     : "clock_paths.setup";
    }
    if (result == CheckResult::kDrifted) {
      newly_drifted->push_back(check);
    }
    if (failed(result) && padding_blocked != nullptr) {
      padding_blocked->push_back(limits.paths[check].early);
      padding_blocked->push_back(limits.paths[check].late);
    }
    if (failed(result) && sizing_cache != nullptr) {
      sizing_cache->rejected_late = limits.paths[check].late;
      sizing_cache->rejected_early = limits.paths[check].early;
      sizing_cache->rejected_path = check;
      sizing_cache->rejected_hold = limits.paths[check].kind == FastStaTimingCheckKind::kHold;
    }
    return !failed(result);
  };

  auto& checked = _path_scratch.checked;
  auto& epoch = _path_scratch.check_epoch;
  if (++epoch == 0U) {
    std::ranges::fill(checked, 0U);
    ++epoch;
  }
  if (checked.size() < limits.paths.size()) {
    checked.resize(limits.paths.size());
  }
  const auto workers = _environment->wrapper ? static_cast<int>(Wrapper::queryParallelWorkerCount()) : 1;
  const bool can_batch = workers > 1 && !omp_in_parallel() && sizing_cache == nullptr;
  std::vector<std::uint32_t> batch;
  std::size_t verified = 0U;
  // Verify while reading the index when the caller needs the first failing
  // relation, and probe the first checks before building a larger work batch.
  const auto add_check = [&](std::uint32_t check, bool drifted_before = false) {
    if (checked[check] == epoch) {
      return true;
    }
    checked[check] = epoch;
    ++_path_work.checks;
    if (can_batch && verified >= 256U) {
      batch.push_back(check);
      return true;
    }
    ++verified;
    return publish(check, verify_check(check, drifted_before));
  };
  if (sizing_cache != nullptr && sizing_cache->verify_path_first && !add_check(static_cast<std::uint32_t>(*sizing_cache->verify_path_first))) {
    return false;
  }
  // Padding can invalidate the nominal predicate only on paths incident to
  // changed arrivals. Other objectives also check previously drifted forks.
  if (trial == nullptr || objective != Objective::kPadding) {
    if (can_reuse_forks && sizing_cache == nullptr && padding_blocked == nullptr && !_drifted_clock_paths.empty()) {
      for (const auto check : _drifted_forks_with_new_ancestors) {
        if (!add_check(static_cast<std::uint32_t>(check), true)) {
          return false;
        }
      }
      // Changed arrivals select their own incident paths below. For stable
      // ancestors, only changes to the divergent legs' windows can affect
      // a previously verified wide fork.
      const auto verify_window = [&](NodeId id) {
        if (id + 1U >= limits.fork_offsets.size()) {
          return true;
        }
        const auto current = _nodes[id].localWindow();
        const auto previous = trial->originalWindow(id);
        if (current.min == previous.min && current.max == previous.max) {
          return true;
        }
        const auto begin = limits.fork_offsets[id];
        const auto checks = std::span(limits.fork_paths).subspan(begin, limits.fork_offsets[id + 1U] - begin);
        for (const auto check : checks) {
          if (_drifted_clock_paths.contains(check) && !add_check(check, true)) {
            return false;
          }
        }
        return true;
      };
      if (!std::ranges::all_of(trial->saved, verify_window, &std::pair<NodeId, Branch>::first)
          || !std::ranges::all_of(trial->saved_windows, verify_window, &SavedWindow::id)) {
        return false;
      }
    } else {
      for (const auto check : _drifted_clock_paths) {
        if (!add_check(static_cast<std::uint32_t>(check), true)) {
          return false;
        }
      }
    }
  }
  const auto drifted_batch_size = batch.size();
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    const auto& node = _nodes[id];
    changes[id] = ArrivalChange::kChanged;
    trial->changed_arrivals.push_back(id);
    pending.insert(pending.end(), node.driverData().children.begin(), node.driverData().children.end());
    if (id + 1U >= limits.endpoint_offsets.size()) {
      continue;
    }
    const auto begin = limits.endpoint_offsets[id];
    const auto end = limits.endpoint_offsets[id + 1U];
    for (const auto check : std::span(limits.endpoint_paths).subspan(begin, end - begin)) {
      if (!add_check(check)) {
        return false;
      }
    }
  }
  if (batch.size() < 32768U) {
    for (std::size_t i = 0U; i < batch.size(); ++i) {
      if (!publish(batch[i], verify_check(batch[i], i < drifted_batch_size))) {
        return false;
      }
    }
    return makes_progress();
  }

  // The DFS has visited each parent before its children. Publish the
  // resulting samples before parallel verification starts.
  prepared_changes = true;
  if (trial != nullptr) {
    propagatePathArrivals(trial->changed_arrivals, samples);
  }
  std::vector<CheckResult> results(batch.size());
  // Publish the earliest witness in serial order even when a later worker
  // detects a failure first. Only work beyond a known failure can stop.
  std::atomic<std::size_t> first_failure{batch.size()};
  std::exception_ptr worker_exception;
#pragma omp parallel num_threads(workers) if (!omp_in_parallel())
  {
    try {
      const auto worker = static_cast<std::size_t>(omp_get_thread_num());
      const auto team = static_cast<std::size_t>(omp_get_num_threads());
      for (auto index = batch.size() * worker / team; index < batch.size() * (worker + 1U) / team && index < first_failure.load(std::memory_order_relaxed);
           ++index) {
        results[index] = verify_check(batch[index], index < drifted_batch_size);
        if (failed(results[index])) {
          auto first = first_failure.load(std::memory_order_relaxed);
          while (index < first && !first_failure.compare_exchange_weak(first, index, std::memory_order_relaxed)) {
          }
          break;
        }
      }
    } catch (...) {
#pragma omp critical
      if (!worker_exception) {
        worker_exception = std::current_exception();
      }
      first_failure.store(0U, std::memory_order_relaxed);
    }
  }
  if (worker_exception) {
    std::rethrow_exception(worker_exception);
  }
  if (const auto first = first_failure.load(); first != batch.size()) {
    if (isFinalDownsize(objective) || padding_blocked != nullptr) {
      publish(batch[first], results[first]);
    }
    return false;
  }
  for (std::size_t index = 0U; index < results.size(); ++index) {
    publish(batch[index], results[index]);
  }
  return makes_progress();
}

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
    return timing ? std::optional{timing->projectedTrunkLoadPf(node.driverData().cap_limit_pf)} : std::nullopt;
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
             ? std::max(electrical_ratio,
                        std::max(node.driverData().timing_cap_pf, node.driverData().full_track_trunk_load_pf) / node.driverData().cap_limit_pf)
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

auto ClockTreeModel::repriceAffectedNets(EditContext& ctx, Trial& trial) -> EditRejection
{
  const auto length_limit = [&](const Branch& branch) -> double {
    const auto* master = masterTiming(branch);
    return master == nullptr ? std::numeric_limits<double>::infinity() : master->wireLimitUm(DrivesOnlyTerminals(branch, _nodes));
  };
  std::vector<std::pair<std::size_t, NodeId>> ordered_nets;
  for (const auto id : ctx.affected) {
    if (_nodes[id].active) {
      ordered_nets.emplace_back(depth(id), id);
    } else if (ctx.objective == Objective::kLateSubtree || ctx.objective == Objective::kTrunkRecenter) {
      ctx.old_wire += ctx.previous.at(id)->wire_cap_pf;
    }
  }
  std::ranges::sort(ordered_nets);

  const auto checkpoint = _environment->checkpoint;
  const bool pipeline = checkpoint != Checkpoint::kInitial;
  const bool recovery = isRecovery(ctx.objective);
  // Funding and final downsizing price the actual load response, slew and
  // directed path budgets, including for wire-dominated trunks.
  // An early skew edit explicitly wants the added delay and prices the
  // weaker driver and its supply against projected cap and slew limits.
  const bool early_trunk_balance = checkpoint == Checkpoint::kSkewBalance && ctx.objective == Objective::kEarlyDownsize && hasConnectedClockPaths()
                                   && !_environment->independent_routes && _environment->routing->hasPinAccessObstructions();
  if (pipeline && recovery && !isFinalDownsize(ctx.objective) && !early_trunk_balance && ctx.focus < trial.original_size) {
    const auto& previous = trial.original(ctx.focus);
    const bool reduces_drive = previous.driverData().cell != _nodes[ctx.focus].driverData().cell;
    if (reduces_drive && RequiresFullTrackCap(previous, _nodes) && wireDominates(ctx.focus, previous.driverData().full_track_trunk_load_pf)) {
      _downsize_reason = "recovery.wire_dominated";
      return EditRejection::kRecovery;
    }
  }
  const bool balancing = ctx.objective == Objective::kBalance || ctx.objective == Objective::kPadding;
  const bool downsizing = ctx.objective == Objective::kDownsize || ctx.objective == Objective::kEarlyDownsize || isFinalDownsize(ctx.objective);
  const bool has_downsize_workpoint = downsizing && masterTiming(_nodes[ctx.focus]) != nullptr;
  if (downsizing && _environment->timing != nullptr && !has_downsize_workpoint) {
    _downsize_reason = "output_slew.missing_workpoint";
    return EditRejection::kOutputSlew;
  }
  const auto downsize_parent = downsizing ? _nodes[ctx.focus].parent : kNoNode;
  for (const auto& [level, id] : ordered_nets) {
    auto& node = _nodes[id];
    const auto* master = masterTiming(node);
    const bool terminal_net = master && master->reservesAccess() && DrivesOnlyTerminals(node, _nodes);
    const double workpoint_slew = master == nullptr ? _environment->robust_slew_limit_ns : master->slewLimitNs(terminal_net);
    const bool existed = id < trial.original_size;
    const bool changed_load = ctx.primary.contains(id);
    trial.save(id);
    const auto& old = trial.original(id);
    const auto base = ctx.previous.find(id);
    const auto timing = price(id, ctx.sizing_cache);
    if (!timing) {
      return EditRejection::kAfterTiming;
    }
    if (node.driverData().children.size() > node.driverData().fanout_limit || (changed_load && (!node.edit_net || node.driverData().children.empty()))) {
      return EditRejection::kNet;
    }
    // Once the ordinary pass has stalled, use the actual pin and
    // Liberty limits for the entire candidate, including its supply.
    // The preferred workpoint is not a DRV. All hard limits, affected
    // output and input transitions and the projected load still apply.
    const bool retry_electrical = checkpoint == Checkpoint::kElectricalClosure && _environment->row_repair && ctx.objective == Objective::kMaterializedMargin;
    const auto record_slew = [&](NodeId node_id, std::size_t edge, double before, double after, double limit, double modeled) {
      if (ctx.sizing_cache != nullptr && ctx.sizing_cache->slew_rejection != nullptr) {
        *ctx.sizing_cache->slew_rejection = {id, node_id, edge, before, after, limit, modeled};
      }
    };
    const bool use_design_limits = (ctx.strict_recovery && id == ctx.focus) || retry_electrical;
    const bool certify_skew_drive = early_trunk_balance && id == ctx.focus;
    // All refinement phases share the site certificate. Preserve
    // headroom on collateral nets too. Compare deficits to the old
    // master, not to a new limit applied retroactively to the parent.
    if (node.generated && master && master->reservesAccess() && (changed_load || !existed || (downsizing && id == ctx.focus))) {
      const auto* previous = existed && old.driver() ? masterTiming(old) : nullptr;
      const bool baseline = previous && previous->reservesAccess() && base != ctx.previous.end();
      const bool recover = downsizing && id == ctx.focus;
      const bool old_leaf = baseline && DrivesOnlyTerminals(old, _nodes);
      const auto cap_deficit = baseline && !recover ? std::max(0.0, base->second->operating_load_pf - previous->loadLimitPf(old_leaf)) : 0.0;
      const auto slew_deficit = baseline && !recover ? std::max(0.0, base->second->operating_slew_ns - previous->operatingLimitNs(old_leaf)) : 0.0;
      // Materialized electrical closure must still be able to eliminate
      // a real DRV. Its native and projected checks below remain binding.
      if (!retry_electrical) {
        if (timing->operating_load_pf > master->loadLimitPf(terminal_net) + cap_deficit + kElectricalEpsilon) {
          _downsize_reason = "cap.operating";
          return EditRejection::kTrunkCap;
        }
        if (timing->operating_slew_ns > master->operatingLimitNs(terminal_net) + slew_deficit + kElectricalEpsilon) {
          _downsize_reason = "output_slew.operating";
          return EditRejection::kOutputSlew;
        }
      }
    }
    const bool protect_trunk_drive = checkpoint == Checkpoint::kPowerAreaRecovery && downsizing && id == ctx.focus && RequiresDetailedTrunkCap(node, _nodes);
    if (protect_trunk_drive && _environment->independent_routes && old.driverData().cell != nullptr && node.driverData().cell != nullptr) {
      const auto projected = std::max(timing->timing_cap_pf, timing->projected_load_pf);
      const auto before = loadResponse(old, *old.driverData().cell, timing->timing_cap_pf, projected);
      const auto after = loadResponse(node, *node.driverData().cell, timing->timing_cap_pf, projected);
      if (!before || !after || after->delay_penalty_ns > before->delay_penalty_ns + kTimingEpsilonNs) {
        _downsize_reason = "recovery.load_response";
        return EditRejection::kRecovery;
      }
    }
    const bool certify_projected_load
        = pipeline
          && (ctx.objective == Objective::kMaterializedMargin || ctx.objective == Objective::kLoadedSlewMargin || ctx.objective == Objective::kTrunkSizing
              || ctx.objective == Objective::kTrunkHeadroom || ctx.objective == Objective::kTrunkRecenter || ctx.objective == Objective::kLateSubtree);
    double max_length = use_design_limits || certify_projected_load ? std::numeric_limits<double>::infinity() : length_limit(node);
    if (base != ctx.previous.end() && (ctx.objective == Objective::kTrunkSizing || base->second->wirelength_um > length_limit(old))) {
      // Sizing an existing trunk may keep its current reach. Its resized
      // input and output nets still need full-track and receiver certification.
      max_length = std::max(max_length, base->second->wirelength_um);
    }
    const auto old_pin_access_detours = base == ctx.previous.end() ? 0U : base->second->pin_access_detours;
    const bool repair_route = pipeline && ctx.objective == Objective::kMaterializedMargin;
    if (timing->wirelength_um > max_length || (!repair_route && timing->pin_access_detours > old_pin_access_detours)
        || (changed_load && !repair_route && !_environment->independent_routes && _environment->routing->hasPinAccessObstructions()
            && !trial.preservesPinAccess(id))) {
      return EditRejection::kRoute;
    }
    const double cap = base == ctx.previous.end() ? timing->cap_pf : std::max(timing->cap_pf, old.driverData().cap_pf + timing->cap_pf - base->second->cap_pf);
    const double timing_cap = base == ctx.previous.end()
                                  ? timing->timing_cap_pf
                                  : std::max(timing->timing_cap_pf, old.driverData().timing_cap_pf + timing->timing_cap_pf - base->second->timing_cap_pf);
    const double previous_cap = existed ? std::max(old.driverData().cap_pf, old.driverData().timing_cap_pf) : 0.0;
    const double next_cap = std::max(cap, timing_cap);
    if (node.driverData().driver_cap_limit_pf) {
      node.editDriver().cap_limit_pf = *node.driverData().driver_cap_limit_pf;
      if (!node.driverData().driver_cap_forced) {
        for (const auto child : node.driverData().children) {
          node.editDriver().cap_limit_pf
              = std::min(node.driverData().cap_limit_pf, _nodes[child].inputData().receiver_cap_limit_pf.value_or(node.driverData().cap_limit_pf));
        }
      }
    }
    if (master != nullptr && node.generated) {
      node.editDriver().cap_limit_pf = std::min(node.driverData().cap_limit_pf, master->hard_cap_pf);
    }
    if (changed_load) {
      const bool trunk = RequiresFullTrackCap(node, _nodes);
      node.editDriver().full_track_trunk_load_pf = pipeline ? timing->projected_load_pf : (trunk ? timing->full_track_load_pf : 0.0);
      node.editDriver().route_load_reserve_pf = node.generated ? timing->route_load_reserve_pf : 0.0;
      if (checkpoint == Checkpoint::kPowerAreaRecovery && !trunk && RequiresDetailedLeafCap(node, _nodes) && base != ctx.previous.end()
          && timing->full_track_load_pf > std::max(base->second->full_track_load_pf, node.driverData().cap_limit_pf) + kElectricalEpsilon) {
        return EditRejection::kTrunkCap;
      }
      if (ctx.objective == Objective::kTrunkHeadroom && trunk && base != ctx.previous.end()) {
        const auto cap_limit = node.driverData().cap_limit_pf;
        const auto previous_projection = base->second->projectedTrunkLoadPf(old.driverData().cap_limit_pf);
        const auto projection = timing->projectedTrunkLoadPf(cap_limit);
        // Keep the redistributed wire from increasing an exposed trunk's
        // actual cap, even if its estimated routing exposure improves.
        if ((id == ctx.focus && timing->full_track_load_pf > base->second->full_track_load_pf + kElectricalEpsilon)
            || (id != ctx.focus && projection > std::max(cap_limit, previous_projection) + kElectricalEpsilon)) {
          return EditRejection::kTrunkCap;
        }
      }
      if (!within(old.driverData().full_track_trunk_load_pf, node.driverData().full_track_trunk_load_pf, node.driverData().fullTrackCapLimitPf(),
                  ctx.objective)) {
        if (ctx.sizing_cache != nullptr) {
          ctx.sizing_cache->rejected_trunk = id;
        }
        return EditRejection::kTrunkCap;
      }
    }
    const bool cap_repair
        = (ctx.objective == Objective::kMargin || ctx.objective == Objective::kMaterializedMargin) && existed && previous_cap > old.driverData().cap_limit_pf;
    if (next_cap > node.driverData().cap_limit_pf && (!cap_repair || next_cap >= previous_cap - kElectricalEpsilon)) {
      return EditRejection::kCap;
    }
    node.editDriver().cap_pf = cap;
    node.editDriver().timing_cap_pf = timing_cap;
    double recovery_slew_limit = workpoint_slew;
    if (const auto critical = ctx.critical_drivers.find(id);
        master == nullptr && recovery && critical != ctx.critical_drivers.end() && wireDominates(id, cap)) {
      recovery_slew_limit = loadedSlewLimit(critical->second);
    }
    // Source load moves trade wire between the port net and the moved root.
    if (ctx.source == kNoNode || id == ctx.source || id == ctx.focus) {
      ctx.old_wire += base == ctx.previous.end() ? 0.0 : base->second->wire_cap_pf;
      ctx.new_wire += timing->wire_cap_pf;
    }
    const bool protects_robust_slew = recovery || (balancing && existed) || (ctx.source != kNoNode && (id == ctx.source || id == ctx.focus));
    const bool certify_sizing
        = checkpoint == Checkpoint::kDelayReduction && (ctx.objective == Objective::kTrunkSizing || ctx.objective == Objective::kLoadedSlewMargin);
    const bool certify_electrical_geometry = _environment->independent_routes && checkpoint == Checkpoint::kElectricalClosure
                                             && (ctx.objective == Objective::kMaterializedMargin || ctx.objective == Objective::kTrunkRecenter);
    const bool protects_slew_target = _environment->slew_target_ns > 0.0 && ctx.objective != Objective::kMargin && ctx.objective != Objective::kSlewMargin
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
        _downsize_reason = "output_slew.workpoint";
        return EditRejection::kOutputSlew;
      }
      if (edge >= 2U) {
        const double robust_limit = _environment->robust_slew_limit_ns;
        if (!existed && slew > robust_limit + kElectricalEpsilon) {
          ctx.insertion_exceeds_robust_slew = true;
        }
        // Repricing an unchanged output load only propagates the new input
        // waveform. Compare that collateral change at timing resolution.
        const double slew_epsilon = ctx.objective == Objective::kPadding && !changed_load ? kTimingEpsilonNs : kElectricalEpsilon;
        if (downsizing && !certify_skew_drive && slew > std::max(workpoint_slew, old_slew) + slew_epsilon) {
          _downsize_reason = "output_slew.workpoint";
          return EditRejection::kOutputSlew;
        }
        if (!use_design_limits && protects_robust_slew && slew > std::max(recovery_slew_limit, old_slew) + slew_epsilon) {
          _downsize_reason = "output_slew.workpoint";
          return EditRejection::kOutputSlew;
        }
        if (!use_design_limits && protects_slew_target && existed && slew > std::max(_environment->slew_target_ns, old_slew) + slew_epsilon) {
          _downsize_reason = "output_slew.workpoint";
          return EditRejection::kOutputSlew;
        }
      }
      const bool falling = (edge & 1U) != 0U;
      const double new_limit = node.outputLimitNs(falling);
      const double previous_slew = existed && old_slew > old.outputLimitNs(falling) ? old_slew : std::min(old_slew, new_limit);
      if (!within(previous_slew, slew, new_limit, ctx.objective)) {
        record_slew(id, edge, old_slew, slew, new_limit, timing->output_slew.values[edge]);
        _downsize_reason = "output_slew.hard_limit";
        return EditRejection::kOutputSlew;
      }
      if (protect_trunk_drive && edge >= 2U) {
        const double projected
            = present(timing->projected_output_slew.valid, edge) ? slew + timing->projected_output_slew.values[edge] - timing->output_slew.values[edge] : slew;
        const double workpoint = _environment->independent_routes ? loadedSlewLimit(0.0) : _environment->robust_slew_limit_ns;
        const auto si_limit = std::min({new_limit, workpoint_slew, workpoint});
        if (projected > si_limit + kElectricalEpsilon) {
          _downsize_reason = "output_slew.projected_workpoint";
          return EditRejection::kOutputSlew;
        }
      }
      if (pipeline && present(timing->projected_output_slew.valid, edge)) {
        const double delta = timing->projected_output_slew.values[edge] - timing->output_slew.values[edge];
        const double baseline = base == ctx.previous.end() ? 0.0 : base->second->projected_output_slew.values[edge];
        const double projected = std::max(slew + delta, timing->distributed_projected_slew.values[edge]);
        if (!within(baseline, projected, new_limit, ctx.objective)) {
          record_slew(id, edge, baseline, projected, new_limit, timing->distributed_projected_slew.values[edge]);
          _downsize_reason = "output_slew.distributed_projected";
          return EditRejection::kOutputSlew;
        }
      }
    }
    // Saving a child may grow the flat snapshot vector. The old
    // driver's separately owned data remains stable across those moves.
    const auto& old_driver = old.driverData();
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
        const bool unchanged_net
            = retry_electrical && !changed_load && timing->timing_cap_pf == base->second->timing_cap_pf && timing->wirelength_um == base->second->wirelength_um;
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
              _downsize_reason = "recovery.early_edge";
              return EditRejection::kRecovery;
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
          const double wire_slew_limit = RobustTrunkWireSlewLimit(ctx.insertion == nullptr ? workpoint_slew : _environment->robust_slew_limit_ns);
          const double driver_slew = present(node.driverData().output_slew.valid, edge) ? node.editDriver().output_slew.values[edge] : 0.0;
          const double wire_slew = std::max(0.0, slew - driver_slew);
          const double old_driver_slew = reference != nullptr && present(old_driver.output_slew.valid, edge) ? old_driver.output_slew.values[edge] : 0.0;
          const double old_wire_slew = reference != nullptr ? std::max(0.0, old_slew - old_driver_slew) : 0.0;
          if (child >= trial.original_size && wire_slew > wire_slew_limit + kElectricalEpsilon) {
            ctx.insertion_exceeds_robust_slew = true;
          }
          if (!use_design_limits && !ctx.repair && (changed_load || reference == nullptr) && child < trial.original_size
              && wire_slew > std::max(wire_slew_limit, old_wire_slew) + child_slew_epsilon) {
            return EditRejection::kInputSlew;
          }
        }
        if (!within(old_slew > old_input_slew_limit ? old_slew : std::min(input_slew_limit, old_slew), slew, input_slew_limit, ctx.objective)
            || (downsizing && !has_downsize_workpoint && edge >= 2U && slew > std::max(_environment->robust_slew_limit_ns, old_slew) + kElectricalEpsilon)
            || (!use_design_limits && protects_slew_target && child < trial.original_size
                && slew > std::max(_environment->slew_target_ns, old_slew) + kElectricalEpsilon)) {
          record_slew(child, edge, old_slew, slew, input_slew_limit, timing->children[k].electricalSlew().values[edge]);
          return EditRejection::kInputSlew;
        }
      }
      trial.save(child);
      _nodes[child].signal = signal;
    }
  }
  return EditRejection::kNone;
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
    const auto load = [](const BranchDriverData& stage) { return std::max({stage.cap_pf, stage.timing_cap_pf, stage.full_track_trunk_load_pf}); };
    // A change to upstream slew alone can oscillate indefinitely while
    // the over-capacitive trunk stays at exactly the same utilization.
    if (old.full_track_trunk_load_pf > old.cap_limit_pf && _environment->preserve_closure_depth) {
      return ctx.before.valid == after.valid && std::isfinite(after.latest()) && new_utilization
             && next.full_track_trunk_load_pf - next.cap_limit_pf < old.full_track_trunk_load_pf - old.cap_limit_pf - kElectricalEpsilon;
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
    const double utilization = branch.active && driver.cap_limit_pf > 0.0 ? driver.full_track_trunk_load_pf / driver.cap_limit_pf : 0.0;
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
    if (independent_skew_deficit && objective == Objective::kPadding && before.preservesEarlyEdges(after)) {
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
