// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockTreeEditorJournal.cc @brief Clock-tree journal and path preservation state. */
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

[[maybe_unused]] auto isRecovery(Objective objective) -> bool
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

struct ClockPathIndexBuilder
{
  static auto appendPaths(ClockTreeModel::ClockPathIndex& index, std::span<const ClockPathBudget> paths, double target_ns,
                          std::span<const double> slack_reserve, std::span<const ClockPathBudget> retained_paths, const std::vector<Branch>& nodes,
                          const ClockOptEnv& environment, std::span<const TimingValues> route_delays) -> void
  {
    for (std::size_t i = 0U; i < paths.size(); ++i) {
      const auto& path = paths[i];
      if (path.late == kNoNode || path.early == kNoNode || (!path.driver_exit && path.late == path.early && path.late_edge == path.early_edge)) {
        continue;
      }
      auto baseline = path;
      const auto& from = index.initial_arrivals[path.late];
      const auto& to = index.initial_arrivals[path.early];
      const auto fork = FindClockFork(nodes, path.late, from.depth, path.early, to.depth);
      baseline.common_ancestor = fork.ancestor;
      const auto ancestor = baseline.common_ancestor;
      const auto prefix = ancestor != kNoNode ? path.sharedArrival(ancestor, index.initial_arrivals[ancestor].values, nodes[ancestor]) : TimingValues{};
      baseline.timing = baseline.measure(path.arrivals(path.late, from.values, nodes[path.late]), path.arrivals(path.early, to.values, nodes[path.early]),
                                         ancestor != kNoNode && baseline.sharesTransition(nodes[ancestor].signal) ? &prefix : nullptr);
      if (!retained_paths.empty() && retained_paths[i].late != kNoNode) {
        // A repair cannot spend slack already lost by the measured proposal.
        const double floor = std::min(0.0, retained_paths[i].timing.slack_ns);
        baseline.timing.slack_ns = std::max(baseline.timing.slack_ns, floor);
      }
      index.edge_pairs[2U * baseline.late_edge + baseline.early_edge] = true;
      ++index.endpoint_offsets[baseline.late + 1U];
      if (baseline.early != baseline.late) {
        ++index.endpoint_offsets[baseline.early + 1U];
      }
      index.paths.push_back(baseline);
      if (!slack_reserve.empty()) {
        index.slack_reserve.push_back(i < slack_reserve.size() ? slack_reserve[i] : 0.0);
      }
      const std::pair legs{fork.late_leg, fork.early_leg};
      index.fork_legs.push_back(legs);
      for (const auto leg : {legs.first, legs.second}) {
        if (leg != kNoNode) {
          ++index.fork_offsets[leg + 1U];
        }
      }
    }
  }

  static auto indexRelations(ClockTreeModel::ClockPathIndex& index) -> void
  {
    auto& offsets = index.endpoint_offsets;
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    index.endpoint_paths.resize(offsets.back());
    auto slots = offsets;
    for (std::size_t check = 0; check < index.paths.size(); ++check) {
      const auto& path = index.paths[check];
      index.endpoint_paths[slots[path.late]++] = static_cast<std::uint32_t>(check);
      if (path.early != path.late) {
        index.endpoint_paths[slots[path.early]++] = static_cast<std::uint32_t>(check);
      }
    }
    auto& fork_offsets = index.fork_offsets;
    std::partial_sum(fork_offsets.begin(), fork_offsets.end(), fork_offsets.begin());
    index.fork_paths.resize(fork_offsets.back());
    slots = fork_offsets;
    for (std::size_t check = 0U; check < index.fork_legs.size(); ++check) {
      const auto [high, low] = index.fork_legs[check];
      for (const auto leg : {high, low}) {
        if (leg != kNoNode) {
          index.fork_paths[slots[leg]++] = static_cast<std::uint32_t>(check);
        }
      }
    }
  }

  static auto updateSkewPath(ClockTreeModel::ClockPathIndex& index, const ClockPathBudget& path, const std::vector<Branch>& nodes,
                             std::span<const TimingValues> route_delays, bool protect_hold_margin, double& hold_floor, double& projected_hold_floor,
                             double& setup_wns_floor, double& projected_setup_wns_floor) -> void
  {
    if (path.kind == FastStaTimingCheckKind::kSetup && std::isfinite(path.timing.slack_ns)) {
      setup_wns_floor = std::min(setup_wns_floor, path.timing.slack_ns);
    }
    if (path.connectsSinks()) {
      const auto group = index.sink_groups[path.late];
      auto& ceiling = index.group_skew_ceiling_ns[group];
      ceiling = std::max(ceiling, path.timing.skew_ns);
      if (!route_delays.empty()) {
        auto& projected = index.projected_group_skew_ceiling_ns[group];
        const auto id = path.common_ancestor;
        const bool shared = id != kNoNode && path.sharesTransition(nodes[id].signal);
        const auto prefix = shared ? index.initial_arrivals[id].projected() : TimingValues{};
        const auto timing
            = path.measure(index.initial_arrivals[path.late].projected(), index.initial_arrivals[path.early].projected(), shared ? &prefix : nullptr);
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

  static auto setSkewFloors(ClockTreeModel::ClockPathIndex& index, double target_ns, const std::vector<Branch>& nodes, const ClockOptEnv& environment,
                            std::span<const TimingValues> route_delays) -> void
  {
    if (environment.checkpoint >= Checkpoint::kDelayReduction && std::ranges::any_of(index.paths, &ClockPathBudget::connectsSinks)) {
      index.sink_groups = ClockSkewGroups(index.paths, nodes.size());
      index.group_skew_ceiling_ns.resize(nodes.size(), target_ns);
      if (!route_delays.empty()) {
        index.projected_group_skew_ceiling_ns.resize(nodes.size(), target_ns);
      }
      const bool protect_hold_margin = environment.independent_routes && environment.checkpoint == Checkpoint::kSkewBalance && !route_delays.empty()
                                       && environment.routing->hasSpatialCoupling();
      double hold_floor = std::numeric_limits<double>::infinity();
      double projected_hold_floor = hold_floor;
      double setup_wns_floor = 0.0;
      double projected_setup_wns_floor = 0.0;
      for (const auto& path : index.paths) {
        updateSkewPath(index, path, nodes, route_delays, protect_hold_margin, hold_floor, projected_hold_floor, setup_wns_floor, projected_setup_wns_floor);
      }
      if (std::isfinite(hold_floor)) {
        index.hold_floor_ns = hold_floor;
        index.projected_hold_floor_ns = projected_hold_floor;
      }
      index.setup_wns_floor_ns = setup_wns_floor;
      index.projected_setup_wns_floor_ns = projected_setup_wns_floor;
    }
  }

  static auto run(ClockTreeModel::ClockPathIndex& index, std::span<const ClockPathBudget> paths, double target_ns, std::span<const double> slack_reserve,
                  std::span<const ClockPathBudget> retained_paths, const std::vector<Branch>& nodes, const ClockOptEnv& environment,
                  std::span<const TimingValues> route_delays) -> void
  {
    appendPaths(index, paths, target_ns, slack_reserve, retained_paths, nodes, environment, route_delays);
    indexRelations(index);
    setSkewFloors(index, target_ns, nodes, environment, route_delays);
  }
};

}  // namespace

auto ClockTreeModel::beginPaddingJournal() -> void
{
  _padding_journal.emplace();
}

auto ClockTreeModel::keepPaddingPrefix() -> void
{
  if (!_padding_journal) {
    return;
  }
  _padding_journal->clear();
}

auto ClockTreeModel::finishPaddingJournal(bool keep) -> void
{
  if (!_padding_journal) {
    return;
  }
  auto& padding_journal = _padding_journal.value();
  if (!keep) {
    _occupied.reset();
    _retained_wide_forks_verified = false;
    for (auto& edit : padding_journal | std::views::reverse) {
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
    if (!padding_journal.empty() && _clock_paths) {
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
  ClockPathIndexBuilder::run(*index, paths, target_ns, slack_reserve, retained_paths, _nodes, *_environment, _path_route_delays);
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
      if (_nodes[cursor].endpoint) {
        arrival.values[edge] += static_cast<double>(_nodes[cursor].virtual_delay_ns);
      }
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
    if (node.endpoint) {
      prefix.values[edge] += static_cast<double>(node.virtual_delay_ns);
    }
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

}  // namespace icts::optimization
