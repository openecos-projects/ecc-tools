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
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <span>
#include <utility>

#include "ClockTreeModel.hh"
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
  std::map<NodeId, Branch> saved;
  std::set<NodeId> roots;
  std::vector<NodeId> changed_arrivals;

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
    std::ranges::fill(_retained_path_arrivals, PathArrival{});
    for (auto& edit : *_padding_journal | std::views::reverse) {
      for (const auto root : edit.roots) {
        indexRoot(root, false);
      }
      for (auto& [id, node] : edit.nodes) {
        _nodes[id] = std::move(node);
      }
      _nodes.resize(edit.node_count);
      for (const auto root : edit.roots) {
        indexRoot(root, true);
      }
      for (const auto path : edit.drifted_paths) {
        _drifted_clock_paths.erase(path);
      }
      _captured_edits.resize(edit.captured_count);
      _sizing_edits = edit.sizing_count;
      _area = edit.area;
      --_edits;
    }
  }
  _padding_journal.reset();
}

auto ClockTreeModel::protectClockPaths(std::span<const ClockPathBudget> paths, double target_ns) -> void
{
  _clock_paths.reset();
  _changed_path_arrivals.clear();
  _retained_path_arrivals.clear();
  _drifted_clock_paths.clear();
  if (paths.empty()) {
    return;
  }
  auto index = std::make_shared<ClockPathIndex>();
  index->target_ns = target_ns;
  index->paths.reserve(paths.size());
  index->endpoint_offsets.resize(_nodes.size() + 1U);
  index->initial_arrivals.resize(_nodes.size());
  _changed_path_arrivals.resize(_nodes.size(), false);
  _retained_path_arrivals.resize(_nodes.size());
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    index->initial_arrivals[id] = pathArrival(id);
  }
  for (const auto& path : paths) {
    if (path.late == kNoNode || path.early == kNoNode || (path.late == path.early && path.late_edge == path.early_edge)) {
      continue;
    }
    auto baseline = path;
    baseline.timing = baseline.measure(index->initial_arrivals[baseline.late].values, index->initial_arrivals[baseline.early].values);
    index->edge_pairs[2U * baseline.late_edge + baseline.early_edge] = true;
    ++index->endpoint_offsets[baseline.late + 1U];
    if (baseline.early != baseline.late) {
      ++index->endpoint_offsets[baseline.early + 1U];
    }
    index->paths.push_back(baseline);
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
  _clock_paths = std::move(index);
}

auto ClockTreeModel::preservesPaddedClockPaths() const -> bool
{
  return preservesClockPaths(nullptr, window(), Objective::kBalance);
}

auto ClockTreeModel::pathArrival(NodeId id) const -> PathArrival
{
  PathArrival arrival;
  // Preserve sink-to-root addition order for directed clock checks.
  for (auto cursor = id; cursor != kNoNode; cursor = _nodes[cursor].parent) {
    for (std::size_t edge = 0U; edge < arrival.values.size(); ++edge) {
      arrival.values[edge] += _nodes[cursor].signal.arrival[edge];
    }
    ++arrival.depth;
  }
  return arrival;
}

auto ClockTreeModel::preservesClockPaths(Trial* trial, const TimingWindow& clock, Objective objective, std::vector<std::size_t>* newly_drifted,
                                         std::vector<NodeId>* padding_blocked) const -> bool
{
  if (!_clock_paths) {
    return true;
  }
  const auto& limits = *_clock_paths;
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
  const bool wide_clock = exposed(clock, {});
  if (!wide_clock && newly_drifted == nullptr) {
    return true;
  }
  struct EndpointSample
  {
    PathArrival arrival;
    std::uint64_t epoch = 0U;
    NodeId node = kNoNode;
  };
  constexpr std::size_t sample_slots = 32768U;
  thread_local std::vector<EndpointSample> arrivals;
  thread_local std::uint64_t sample_epoch = 0U;
  const auto start_samples = [&] {
    if (++sample_epoch == 0U) {
      arrivals.clear();
      ++sample_epoch;
    }
    const auto required = std::min(_nodes.size(), sample_slots);
    if (arrivals.size() < required) {
      arrivals.resize(required);
    }
  };
  std::vector<bool> dirty_arrivals(trial == nullptr ? 0U : limits.initial_arrivals.size());
  std::span<const PathArrival> prepared_arrivals;
  const auto sample = [&](NodeId id) -> const PathArrival& {
    if (id < limits.initial_arrivals.size() && (trial == nullptr || !dirty_arrivals[id])) {
      if (!_changed_path_arrivals[id]) {
        return limits.initial_arrivals[id];
      }
      if (_retained_path_arrivals[id].depth != 0U) {
        return _retained_path_arrivals[id];
      }
    }
    if (!prepared_arrivals.empty() && id < dirty_arrivals.size() && dirty_arrivals[id]) {
      return prepared_arrivals[id];
    }
    auto& result = arrivals[id % sample_slots];
    if (result.epoch != sample_epoch || result.node != id) {
      result = {.arrival = pathArrival(id), .epoch = sample_epoch, .node = id};
    }
    return result.arrival;
  };
  const auto fork_bound = [&](const ClockPathBudget& path, const TimingValues& late_after, const TimingValues& early_after) -> double {
    auto high = path.late;
    auto low = path.early;
    auto high_depth = sample(high).depth;
    auto low_depth = sample(low).depth;
    NodeId high_leg = kNoNode;
    NodeId low_leg = kNoNode;
    while (high != low) {
      const bool up_high = high_depth >= low_depth;
      const bool up_low = low_depth >= high_depth;
      if (up_high) {
        high_leg = high;
        high = _nodes[high].parent;
        --high_depth;
      }
      if (up_low) {
        low_leg = low;
        low = _nodes[low].parent;
        --low_depth;
      }
    }
    const auto leg_bound = [&](NodeId leg, const TimingValues& fallback, bool take_max) -> TimingValues {
      if (leg == kNoNode) {
        return fallback;
      }
      const auto& offset = sample(leg).values;
      const auto& win = take_max ? _nodes[leg].localWindow().max : _nodes[leg].localWindow().min;
      TimingValues result{};
      for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = win[i] + offset[i];
      }
      return result;
    };
    const auto latest = leg_bound(high_leg, late_after, true);
    const auto earliest = leg_bound(low_leg, early_after, false);
    return std::max(latest[path.late_edge] - earliest[path.early_edge], latest[2U + path.late_edge] - earliest[2U + path.early_edge]);
  };
  enum class CheckResult : unsigned char
  {
    kPreserved,
    kDrifted,
    kRejected,
  };
  const auto verify_check = [&](std::size_t check) -> CheckResult {
    const auto& path = limits.paths[check];
    const auto unchanged = [&](NodeId id) { return !_changed_path_arrivals[id] && (trial == nullptr || !dirty_arrivals[id]); };
    if (unchanged(path.late) && unchanged(path.early)) {
      return CheckResult::kPreserved;
    }
    const auto late_after = sample(path.late).values;
    const auto early_after = sample(path.early).values;
    const auto next = path.measure(late_after, early_after);
    if (!path.timing.preserves(next, limits.target_ns)) {
      return CheckResult::kRejected;
    }
    // The fork can only change the result when the measured timing would
    // violate a wide fork's budget.
    if (objective != Objective::kPadding && !path.timing.preservesWithWideFork(next)) {
      const auto bound = wide_clock ? fork_bound(path, late_after, early_after) : 0.0;
      if (!(bound <= limits.target_ns + kTimingEpsilonNs)) {
        return CheckResult::kRejected;
      }
    }
    const bool drifted = newly_drifted != nullptr
                         && (next.slack_ns < std::min(0.0, path.timing.slack_ns) - kTimingEpsilonNs
                             || (next.skew_ns > path.timing.skew_ns + kTimingEpsilonNs && next.slack_ns < path.timing.slack_ns - kTimingEpsilonNs));
    return drifted ? CheckResult::kDrifted : CheckResult::kPreserved;
  };
  const auto selection_start = std::chrono::steady_clock::now();
  std::vector<NodeId> endpoints;
  // A changed parent or incoming delay moves every descendant. Subtree
  // windows alone can change on an ancestor while its own arrival is fixed.
  if (trial != nullptr) {
    std::vector<NodeId> changed;
    for (const auto& [id, previous] : trial->saved) {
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
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      const auto& node = _nodes[id];
      if (id < dirty_arrivals.size()) {
        dirty_arrivals[id] = true;
        trial->changed_arrivals.push_back(id);
      }
      pending.insert(pending.end(), node.driverData().children.begin(), node.driverData().children.end());
      if (!node.endpoint || id + 1U >= limits.endpoint_offsets.size()) {
        continue;
      }
      if (limits.endpoint_offsets[id] != limits.endpoint_offsets[id + 1U]) {
        endpoints.push_back(id);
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
  start_samples();
  const auto publish = [&](std::size_t check, CheckResult result) {
    if (result == CheckResult::kDrifted) {
      newly_drifted->push_back(check);
    }
    if (result == CheckResult::kRejected && padding_blocked != nullptr) {
      padding_blocked->push_back(limits.paths[check].early);
      padding_blocked->push_back(limits.paths[check].late);
    }
    return result != CheckResult::kRejected;
  };

  thread_local std::vector<std::uint32_t> checked;
  thread_local std::uint32_t epoch = 0U;
  if (++epoch == 0U) {
    std::ranges::fill(checked, 0U);
    ++epoch;
  }
  if (checked.size() < limits.paths.size()) {
    checked.resize(limits.paths.size());
  }
  const auto workers = _environment->wrapper ? static_cast<int>(Wrapper::queryParallelWorkerCount()) : 1;
  std::vector<std::size_t> checks;
  std::size_t verified = 0U;
  const auto add_check = [&](std::size_t check) {
    if (checked[check] == epoch) {
      return true;
    }
    checked[check] = epoch;
    ++_path_work.checks;
    if (workers == 1 || verified < 128U) {
      ++verified;
      return publish(check, verify_check(check));
    }
    checks.push_back(check);
    return true;
  };
  // Padding can invalidate the nominal predicate only on paths incident to
  // changed arrivals. Other objectives also check previously drifted forks.
  if (trial == nullptr || objective != Objective::kPadding) {
    for (const auto check : _drifted_clock_paths) {
      if (!add_check(check)) {
        return false;
      }
    }
  }
  for (const auto id : endpoints) {
    const auto begin = limits.endpoint_offsets[id];
    const auto end = limits.endpoint_offsets[id + 1U];
    for (const auto check : std::span(limits.endpoint_paths).subspan(begin, end - begin)) {
      if (!add_check(check)) {
        return false;
      }
    }
  }
  if (checks.size() < 4096U || padding_blocked != nullptr) {
    return std::ranges::all_of(checks, [&](auto check) { return publish(check, verify_check(check)); });
  }
  std::vector<CheckResult> results(checks.size());
  std::atomic<bool> rejected{false};
  // Compute each changed arrival once for the parallel checks. Preserve the
  // sink-to-root sum for every endpoint, including divergent fork legs.
  thread_local std::vector<PathArrival> trial_samples;
  const std::span<const NodeId> changed = trial == nullptr ? std::span<const NodeId>{} : std::span<const NodeId>{trial->changed_arrivals};
  if (!changed.empty()) {
    if (trial_samples.size() < dirty_arrivals.size()) {
      trial_samples.resize(dirty_arrivals.size());
    }
    prepared_arrivals = trial_samples;
  }
  // Bind the caller's scratch explicitly. Referencing the thread-local name
  // inside the parallel region would select a different vector per worker.
  auto* samples = trial_samples.data();
#pragma omp parallel num_threads(workers) if (!omp_in_parallel())
  {
    start_samples();
#pragma omp for schedule(static)
    for (std::ptrdiff_t index = 0; index < std::ssize(changed); ++index) {
      const auto id = changed[index];
      samples[id] = pathArrival(id);
    }
    // The accepted batch publishes in canonical order below. A rejection has
    // no path effects to publish, so each worker stops once one finds a failure.
    const auto worker = static_cast<std::size_t>(omp_get_thread_num());
    const auto team_size = static_cast<std::size_t>(omp_get_num_threads());
    const auto begin = results.size() * worker / team_size;
    const auto end = results.size() * (worker + 1U) / team_size;
    for (auto index = begin; index < end && !rejected.load(std::memory_order_relaxed); ++index) {
      if ((results[index] = verify_check(checks[index])) == CheckResult::kRejected) {
        rejected.store(true, std::memory_order_relaxed);
        break;
      }
    }
  }
  if (rejected.load(std::memory_order_relaxed)) {
    return false;
  }
  for (std::size_t index = 0U; index < results.size(); ++index) {
    if (!publish(checks[index], results[index])) {
      return false;
    }
  }
  return true;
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
    return response ? std::optional{response->delay_penalty_ns} : std::nullopt;
  }
  if (objective == Objective::kCriticalMargin) {
    return node.driverData().timing_cap_pf / node.driverData().cap_limit_pf;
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
  if (isRecovery(objective)) {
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
    return master == nullptr ? std::numeric_limits<double>::infinity() : master->safe_wirelength_um;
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
  const bool has_downsize_workpoint = downsizing && masterTiming(_nodes[ctx.focus]) != nullptr;
  if (downsizing && _environment->timing != nullptr && !has_downsize_workpoint) {
    return EditRejection::kOutputSlew;
  }
  const auto downsize_parent = downsizing ? _nodes[ctx.focus].parent : kNoNode;
  for (const auto& [level, id] : ordered_nets) {
    auto& node = _nodes[id];
    const auto* master = masterTiming(node);
    const double workpoint_slew = master == nullptr ? _environment->robust_slew_limit_ns : master->safe_slew_ns;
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
    const bool use_design_limits = ctx.strict_recovery && id == ctx.focus;
    double max_length = use_design_limits ? std::numeric_limits<double>::infinity() : length_limit(node);
    if (base != ctx.previous.end() && base->second->wirelength_um > length_limit(old)) {
      max_length = std::max(max_length, base->second->wirelength_um);
    }
    const auto old_pin_access_detours = base == ctx.previous.end() ? 0U : base->second->pin_access_detours;
    if (timing->wirelength_um > max_length || timing->pin_access_detours > old_pin_access_detours) {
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
      const bool trunk = node.generated && std::ranges::any_of(node.driverData().children, [&](auto child) -> bool { return _nodes[child].generated; });
      node.editDriver().full_track_trunk_load_pf = trunk ? timing->full_track_load_pf : 0.0;
      node.editDriver().route_load_reserve_pf = node.generated ? timing->route_load_reserve_pf : 0.0;
      if (node.driverData().full_track_trunk_load_pf > node.driverData().cap_limit_pf) {
        if (ctx.sizing_cache != nullptr) {
          ctx.sizing_cache->rejected_trunk = id;
        }
        return EditRejection::kTrunkCap;
      }
    }
    const bool cap_repair = ctx.objective == Objective::kMargin && existed && previous_cap > old.driverData().cap_limit_pf;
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
    const bool protects_slew_target = _environment->slew_target_ns > 0.0 && ctx.objective != Objective::kMargin && ctx.objective != Objective::kSlewMargin;
    node.editDriver().output_slew
        = base == ctx.previous.end() ? timing->output_slew : anchoredSlew(timing->output_slew, old.driverData().output_slew, base->second->output_slew);
    for (std::size_t edge = 0; edge < node.driverData().output_slew.values.size(); ++edge) {
      if (!present(node.driverData().output_slew.valid, edge)) {
        continue;
      }
      const double slew = node.editDriver().output_slew.values[edge];
      const double old_slew = old.driverData().output_slew.values[edge];
      if (downsizing && id == ctx.focus && master != nullptr && slew > workpoint_slew + kElectricalEpsilon) {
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
        if (downsizing && slew > std::max(workpoint_slew, old_slew) + slew_epsilon) {
          return EditRejection::kOutputSlew;
        }
        if (!use_design_limits && protects_robust_slew && slew > std::max(recovery_slew_limit, old_slew) + slew_epsilon) {
          return EditRejection::kOutputSlew;
        }
        if (!use_design_limits && protects_slew_target && existed && slew > std::max(_environment->slew_target_ns, old_slew) + slew_epsilon) {
          return EditRejection::kOutputSlew;
        }
      }
      const bool falling = (edge & 1U) != 0U;
      const double new_limit = node.outputLimitNs(falling);
      const double previous_slew = existed && old_slew > old.outputLimitNs(falling) ? old_slew : std::min(old_slew, new_limit);
      if (!within(previous_slew, slew, new_limit, ctx.objective)) {
        return EditRejection::kOutputSlew;
      }
    }
    for (std::size_t k = 0; k < node.driverData().children.size(); ++k) {
      const auto child = node.editDriver().children[k];
      const auto& old_child = trial.original(child);
      const Signal* reference = nullptr;
      if (existed && base != ctx.previous.end()) {
        const auto& old_children = old.driverData().children;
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
              && present(ctx.before.valid & old_child.localWindow().valid & signal.valid, state)) {
            // Use the incumbent branch and path before any speculative
            // repricing, including a change to the receiving cell's slew.
            double earliest = old_child.localWindow().min[state];
            for (auto ancestor = child; ancestor != kNoNode; ancestor = trial.original(ancestor).parent) {
              earliest += trial.original(ancestor).signal.arrival[state];
            }
            if (earliest - direct_advance < ctx.before.min[state] - kTimingEpsilonNs) {
              return EditRejection::kRecovery;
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
          const double wire_slew_limit = RobustTrunkWireSlewLimit(ctx.insertion == nullptr ? workpoint_slew : _environment->robust_slew_limit_ns);
          const double driver_slew = present(node.driverData().output_slew.valid, edge) ? node.editDriver().output_slew.values[edge] : 0.0;
          const double wire_slew = std::max(0.0, slew - driver_slew);
          const double old_driver_slew
              = reference != nullptr && present(old.driverData().output_slew.valid, edge) ? old.driverData().output_slew.values[edge] : 0.0;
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
          return EditRejection::kInputSlew;
        }
      }
      trial.save(child);
      _nodes[child].signal = signal;
    }
  }
  return EditRejection::kNone;
}

auto ClockTreeModel::recomputeDirtyWindows(const EditContext& ctx, Trial& trial) -> void
{
  ++_timing_revision;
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
    _nodes[id].setLocalWindow(recalculate(id));
    _nodes[id].timing_revision = _timing_revision;
    const auto parent = _nodes[id].parent;
    if (parent != kNoNode && --pending_children.at(parent) == 0U) {
      ready.push_back(parent);
    }
  }
  for (const auto id : trial.roots) {
    indexRoot(id, true);
  }
}

auto ClockTreeModel::evaluateEditAcceptance(const EditContext& ctx, const TimingWindow& after, const Branch& old_stage) -> bool
{
  for (const auto& [id, limit] : ctx.route_limits) {
    if (_nodes[id].active && !noLater(limit, exposedLateWindow(id))) {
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
    const auto load = [](const BranchDriverData& stage) { return std::max(stage.cap_pf, stage.timing_cap_pf); };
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
    if (ctx.objective == Objective::kMaterializedMargin) {
      return improves_materialized_margin();
    }
    return within_final_budget && preserves_early_edges && useful_padding && new_utilization
           && (!protect_margin_skew || ctx.before.preservesDelaySkewBudget(after))
           && improves(ctx.objective, ctx.before, after, ctx.old_focus, window(ctx.focus), ctx.old_utilization, *new_utilization, ctx.old_wire, ctx.new_wire,
                       useful_delay_ns)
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
  const bool improves_tree = ctx.cut == nullptr ? improves_other_edit() : improves_cut();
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
                          const TimingWindow* recovery_baseline, CutTrial* cut, SourceLoadMoveScore* source_load_trial, SizingCache* sizing_cache) -> bool
{
  const auto reject = [&](EditRejection reason) -> bool {
    if (sizing_cache != nullptr) {
      sizing_cache->rejection = reason;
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
  const bool strict_recovery = objective == Objective::kEarlyDownsize || objective == Objective::kRepeaterCollapse;
  const bool coupled_locally = _environment->routing->hasSpatialCoupling();
  const auto before_coupled = strict_recovery && !coupled_locally ? std::optional{coupledClockWindow()} : std::nullopt;
  const auto before = window();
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
  Trial trial{.tree = this, .original_size = _nodes.size(), .saved = {}, .roots = {}, .changed_arrivals = {}};
  collectAffectedNets(replacements, objective, trial, ctx.primary, ctx.affected);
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
  if (const auto rejection = repriceAffectedNets(ctx, trial); rejection != EditRejection::kNone) {
    trial.finish(false);
    return reject(rejection);
  }
  recomputeDirtyWindows(ctx, trial);
  const auto after = window();
  const bool improves = evaluateEditAcceptance(ctx, after, trial.original(focus));
  const auto* observe = insertion == nullptr ? nullptr : insertion->observe;
  std::vector<std::size_t> newly_drifted;
  std::vector<NodeId> padding_blocked;
  const bool paths_preserved = (!improves && (insertion == nullptr || objective != Objective::kPadding))
                               || preservesClockPaths(&trial, after, ctx.objective, source_load_trial == nullptr ? &newly_drifted : nullptr,
                                                      insertion != nullptr && objective == Objective::kPadding ? &padding_blocked : nullptr);
  const bool accepted = improves && paths_preserved;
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
    (void) reject(improves ? EditRejection::kClockPaths : EditRejection::kObjective);
  }
  if (accepted && source_load_trial != nullptr) {
    *source_load_trial = {std::max(_nodes[source].driverData().cap_pf, _nodes[source].driverData().timing_cap_pf), ctx.new_wire, after.skew(), after.latest()};
  }
  const auto undo = [&]() {
    for (const auto id : trial.roots) {
      indexRoot(id, false);
    }
    trial.finish(false);
  };
  if (accepted && observe != nullptr) {
    try {
      (*observe)(*this, next_area);
    } catch (...) {
      undo();
      throw;
    }
  }
  if (accepted && source_load_trial == nullptr && observe == nullptr) {
    const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && trial.changed_arrivals.size() >= 4096U)
    for (std::ptrdiff_t index = 0; index < std::ssize(trial.changed_arrivals); ++index) {
      const auto id = trial.changed_arrivals[index];
      if (_nodes[id].endpoint) {
        _retained_path_arrivals[id] = pathArrival(id);
      }
    }
    for (const auto id : trial.changed_arrivals) {
      _changed_path_arrivals[id] = true;
    }
    const auto old_sizing_count = _sizing_edits;
    ++_edits;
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
    if (_padding_journal) {
      std::erase_if(newly_drifted, [&](std::size_t path) { return !_drifted_clock_paths.insert(path).second; });
      _padding_journal->push_back(
          {trial.original_size, std::move(trial.saved), std::move(trial.roots), std::move(newly_drifted), _captured_edits.size(), old_sizing_count, _area});
    } else {
      _drifted_clock_paths.insert(newly_drifted.begin(), newly_drifted.end());
    }
    _area = next_area;
  } else {
    undo();
  }
  return accepted;
}

}  // namespace icts::optimization
