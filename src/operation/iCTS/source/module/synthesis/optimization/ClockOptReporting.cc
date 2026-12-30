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
/** @file ClockOptimizer.cc @brief Optimize the clock tree and evaluate timing at each checkpoint. */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClockEvalState.hh"
#include "ClockOptSession.hh"
#include "ClockOptimizer.hh"
#include "FastSTALiberty.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
auto clockComponents(const ClockEvalState& clock, std::vector<NodeId>* membership, std::span<const Branch> proposal) -> ClockComponents
{
  ClockComponents result;
  auto& [unpaired_leaves, earliest_leaf_group, earliest_leaf_group_size, connected_groups, connected_path_count] = result;
  const auto branches = proposal.empty() ? std::span<const Branch>(clock.branches) : proposal;
  auto groups = ClockSkewGroups(clock.clock_paths, branches.size());
  connected_path_count = static_cast<std::size_t>(std::ranges::count_if(clock.clock_paths, &ClockPathBudget::connectsSinks));
  std::unordered_map<NodeId, ConnectedTiming> timing;
  double earliest = std::numeric_limits<double>::infinity();
  NodeId earliest_group = kNoNode;
  // readBranches stores incoming deltas, including the driver arc, relative
  // to the parent input. Visit every root and restore absolute sink times.
  struct Visit
  {
    NodeId id;
    TimingValues arrival;
    unsigned valid;
  };
  std::vector<Visit> pending;
  for (NodeId id = 0; id < branches.size(); ++id) {
    if (branches[id].parent == kNoNode) {
      pending.push_back({id, {}, branches[id].signal.valid});
    }
  }
  while (!pending.empty()) {
    auto [id, arrival, valid] = pending.back();
    pending.pop_back();
    const auto& branch = branches[id];
    valid &= branch.signal.valid;
    for (std::size_t edge = 0; edge < arrival.size(); ++edge) {
      arrival[edge] += branch.signal.arrival[edge];
    }
    for (const auto child : branch.driverData().children) {
      pending.push_back({child, arrival, valid});
    }
    if (!branch.endpoint || branch.parent == kNoNode || branch.clock_gate || branch.mux_output || branch.driver() || valid == 0U) {
      continue;
    }
    const auto group = groups.empty() ? kNoNode : groups[id];
    if ((valid & (1U << 2U)) != 0U && arrival[2] < earliest) {
      earliest = arrival[2];
      earliest_group = group;
    }
    if (group == kNoNode) {
      ++unpaired_leaves;
      continue;
    }
    auto& entry = timing[group];
    const std::string_view name = branch.input_pin.value();
    if (entry.first_leaf.empty() || name < entry.first_leaf) {
      entry.first_leaf = name;
    }
    entry.group = group;
    for (std::size_t edge = 0; edge < entry.early_leaf.size(); ++edge) {
      const auto state = edge + 2U;
      if ((valid & (1U << state)) == 0U) {
        continue;
      }
      if (entry.early_leaf[edge] == kNoNode || arrival[state] < entry.arrivals.min[state]) {
        entry.early_leaf[edge] = id;
      }
      if (entry.late_leaf[edge] == kNoNode || arrival[state] > entry.arrivals.max[state]) {
        entry.late_leaf[edge] = id;
      }
    }
    entry.arrivals.include({.valid = valid, .endpoints = 1U}, arrival);
  }
  for (const auto& [id, entry] : timing) {
    if (id == earliest_group) {
      earliest_leaf_group = entry.first_leaf;
      earliest_leaf_group_size = entry.arrivals.endpoints;
    }
    if (entry.arrivals.endpoints > 1U) {
      connected_groups.push_back(entry);
    } else {
      ++unpaired_leaves;
    }
  }
  std::ranges::sort(connected_groups, {}, &ConnectedTiming::first_leaf);
  if (membership) {
    *membership = std::move(groups);
  }
  return result;
}

auto largestGroup(const std::vector<ConnectedTiming>& groups) -> std::vector<ConnectedTiming>::const_iterator
{
  return std::ranges::max_element(groups, {}, [](const auto& group) { return group.arrivals.endpoints; });
}
auto needsConnectedDelayGuard(const ClockComponents& components) -> bool
{
  const auto largest = largestGroup(components.groups);
  return largest != components.groups.end() && largest->first_leaf != components.earliest_leaf_group;
}

auto filtersRecovery(Checkpoint checkpoint) -> bool
{
  return checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kPolish;
}

auto addConnectedDelayConflicts(const std::vector<ConnectedTiming>& before, const std::vector<ConnectedTiming>& after, double target_ns,
                                std::vector<DelayConflict>& conflicts) -> void
{
  for (std::size_t i = 0; i < before.size(); ++i) {
    const auto& candidate = after[i];
    const double bound = std::max(before[i].arrivals.skew(), target_ns);
    for (std::size_t edge = 0; edge < candidate.early_leaf.size(); ++edge) {
      const auto state = edge + 2U;
      if (candidate.early_leaf[edge] != kNoNode && candidate.arrivals.max[state] - candidate.arrivals.min[state] > bound + kTimingEpsilonNs) {
        conflicts.push_back({candidate.early_leaf[edge], candidate.late_leaf[edge]});
      }
    }
  }
}

auto supplyTrace(Checkpoint checkpoint, bool residual) -> SupplyTrace
{
  if (residual) {
    return SupplyTrace::kWindow;
  }
  return filtersRecovery(checkpoint) ? SupplyTrace::kElectrical : SupplyTrace::kNone;
}

auto guardsMainRise(Checkpoint checkpoint, const ClockEvalState& before) -> bool
{
  return filtersRecovery(checkpoint) && !before.independent_routes && std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks);
}

auto riseSpan(const TimingWindow& window) -> double
{
  return window.max[2] - window.min[2];
}

auto ClockTreeModel::protectConnectedDelay(const ClockEvalState& before) -> bool
{
  const bool recovery = guardsMainRise(_environment->checkpoint, before);
  if (!recovery && (_environment->checkpoint != Checkpoint::kDelayReduction || !before.sharedBoundary() || before.clock_paths.empty())) {
    return false;
  }
  std::vector<NodeId> membership;
  const auto prior = clockComponents(before, &membership);
  if (prior.groups.empty() || (!recovery && !needsConnectedDelayGuard(prior))) {
    return false;
  }
  const auto& main = *largestGroup(prior.groups);
  if (recovery && main.early_leaf[0] == kNoNode) {
    return false;
  }
  _main_sinks.resize(_nodes.size());
  for (NodeId id = 0; id < membership.size(); ++id) {
    _main_sinks[id] = _nodes[id].endpoint && membership[id] == main.group;
  }
  std::vector<NodeId> order(_active_roots.begin(), _active_roots.end());
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& children = _nodes[order[i]].driverData().children;
    order.insert(order.end(), children.begin(), children.end());
  }
  _main_windows.resize(_nodes.size());
  _main_slots.assign(_nodes.size(), kNoNode);
  _main_trial.clear();
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    _main_windows[*it] = mainWindow(*it);
  }
  _main_current = mainWindow(kNoNode);
  _main_skew_limit = std::max(recovery ? riseSpan(main.arrivals) : _main_current.skew(), _environment->target_ns);
  CTSLOG.info(Loc::current(), "Clock delay guard: clock=", before.clock_name, ", groups=", prior.groups.size(), ", main_sinks=", _main_current.endpoints,
              ", main_rise_min_ns=", _main_current.min[2], ", main_fall_min_ns=", _main_current.min[3], ", main_skew_ns=", _main_current.skew(),
              ", main_latest_ns=", _main_current.latest(), ", skew_limit_ns=", _main_skew_limit);
  return true;
}

auto PreservesMainRise(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns,
                       std::vector<DelayConflict>* conflicts) -> bool
{
  if (!guardsMainRise(checkpoint, before)) {
    return true;
  }
  const auto prior = clockComponents(before);
  const auto main = largestGroup(prior.groups);
  if (main == prior.groups.end() || main->early_leaf[0] == kNoNode) {
    return true;
  }
  const auto next = clockComponents(after);
  const auto candidate = largestGroup(next.groups);
  if (candidate == next.groups.end() || candidate->first_leaf != main->first_leaf || candidate->arrivals.endpoints != main->arrivals.endpoints
      || candidate->early_leaf[0] == kNoNode) {
    return false;
  }
  const auto limit = std::max(target_ns, riseSpan(main->arrivals));
  const bool keep = riseSpan(candidate->arrivals) <= limit + kTimingEpsilonNs;
  CTSLOG.info(Loc::current(), "Clock main rise budget: clock=", before.clock_name, ", pass=", kCheckpoints[static_cast<unsigned>(checkpoint)],
              ", before_ns=", riseSpan(main->arrivals), ", after_ns=", riseSpan(candidate->arrivals), ", limit_ns=", limit, ", accepted=", keep);
  if (!keep && conflicts) {
    conflicts->push_back({candidate->early_leaf[0], candidate->late_leaf[0]});
  }
  return keep;
}

auto PreservesConnectedDelay(const ClockEvalState& before, const ClockEvalState& after, double target_ns, std::vector<DelayConflict>* conflicts) -> bool
{
  const auto reject = [&](std::string_view reason) {
    CTSLOG.info(Loc::current(), "Clock connected delay rejected: clock=", before.clock_name, ", reason=", reason, ", checks_before=", before.clock_paths.size(),
                ", checks_after=", after.clock_paths.size());
    return false;
  };
  if (!before.endpoints.preservesDelaySkewBudget(after.endpoints)) {
    CTSLOG.info(Loc::current(), "Clock delay endpoint budget: clock=", before.clock_name, ", skew_before_ns=", before.endpoints.skew(),
                ", skew_after_ns=", after.endpoints.skew(), ", latest_before_ns=", before.endpoints.latest(), ", latest_after_ns=", after.endpoints.latest());
    return reject("endpoints_budget");
  }
  if (before.clock_paths.size() != after.clock_paths.size()) {
    return reject("path_count");
  }
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    if (before.clock_paths[i].late != kNoNode && (after.clock_paths[i].late == kNoNode || !std::isfinite(after.clock_paths[i].timing.slack_ns))) {
      return reject("missing_or_invalid_path");
    }
  }
  if (before.clock_paths.empty()) {
    return true;
  }
  const auto prior = clockComponents(before);
  const auto largest = largestGroup(prior.groups);
  // The whole-domain budget already covers a limiting component which
  // owns the earliest edge. Otherwise the hidden minimum needs a guard.
  if (!needsConnectedDelayGuard(prior)) {
    return true;
  }
  const auto candidate = clockComponents(after);
  if (prior.groups.size() != candidate.groups.size() || prior.unpaired_leaves != candidate.unpaired_leaves) {
    CTSLOG.info(Loc::current(), "Clock delay components: clock=", before.clock_name, ", groups_before=", prior.groups.size(),
                ", groups_after=", candidate.groups.size(), ", unpaired_before=", prior.unpaired_leaves, ", unpaired_after=", candidate.unpaired_leaves);
    return reject("group_count");
  }
  double worst_before = 0.0, worst_after = 0.0, excess_gain = 0.0, growth = 0.0;
  for (std::size_t i = 0; i < prior.groups.size(); ++i) {
    const auto& from = prior.groups[i];
    const auto& to = candidate.groups[i];
    if (from.first_leaf != to.first_leaf || from.arrivals.endpoints != to.arrivals.endpoints) {
      return reject("group_identity");
    }
    const double old_skew = from.arrivals.skew(), new_skew = to.arrivals.skew();
    worst_before = std::max(worst_before, old_skew);
    worst_after = std::max(worst_after, new_skew);
    excess_gain += std::max(old_skew, target_ns) - std::max(new_skew, target_ns);
    growth = std::max(growth, new_skew - std::max(old_skew, target_ns));
  }
  // A regression must be paid for in both worst and aggregate excess.
  const bool accepted = growth <= kTimingEpsilonNs || growth < std::min(worst_before - worst_after, excess_gain) - kTimingEpsilonNs;
  const auto& main = candidate.groups[largest - prior.groups.begin()].arrivals;
  CTSLOG.info(Loc::current(), "Clock connected delay budget: clock=", before.clock_name, ", groups=", prior.groups.size(),
              ", main_before_ns=", largest->arrivals.skew(), ", main_after_ns=", main.skew(),
              ", main_rise_before_ns=", largest->arrivals.max[2] - largest->arrivals.min[2], ", main_rise_after_ns=", main.max[2] - main.min[2],
              ", worst_before_ns=", worst_before, ", worst_after_ns=", worst_after, ", growth_ns=", growth, ", excess_gain_ns=", excess_gain,
              ", accepted=", accepted);
  if (!accepted && conflicts && main.skew() <= std::max(largest->arrivals.skew(), target_ns) + kTimingEpsilonNs) {
    addConnectedDelayConflicts(prior.groups, candidate.groups, target_ns, *conflicts);
  }
  return accepted;
}

auto reportConnectedTiming(const ClockEvalState& clock, double target_ns, std::string_view label) -> ConnectedTimingSummary
{
  if (clock.clock_paths.empty()) {
    CTSLOG.info(Loc::current(), label, ": clock=", clock.clock_name, ", available=0");
    return {};
  }
  // Reporting owns only transient group summaries. Use the same sink
  // components as the optimizer without mutating the retained clock.
  const auto [unpaired_leaves, earliest_leaf_group, earliest_leaf_group_size, connected_groups, connected_path_count] = clockComponents(clock);
  const auto largest = largestGroup(connected_groups);
  const bool has_group = largest != connected_groups.end();
  const auto latest_rise_skew = [](const TimingWindow& window) { return (window.valid & (1U << 2U)) != 0U ? window.max[2] - window.min[2] : 0.0; };
  double worst_rise = 0.0;
  std::size_t over_target = 0U;
  for (const auto& group : connected_groups) {
    worst_rise = std::max(worst_rise, latest_rise_skew(group.arrivals));
    over_target += group.arrivals.skew() > target_ns + kTimingEpsilonNs;
  }
  const auto leaf_name = [&](NodeId node) -> std::string_view { return node == kNoNode ? std::string_view{} : clock.branches[node].input_pin.value(); };
  const double main_skew = has_group ? latest_rise_skew(largest->arrivals) : 0.0;
  const auto unmapped = std::ranges::count_if(clock.clock_paths, [](const auto& path) { return path.late == kNoNode || path.early == kNoNode; });
  CTSLOG.info(Loc::current(), label, ": clock=", clock.clock_name, ", available=1, active_path_checks=", connected_path_count,
              ", self_checks=", clock.clock_paths.size() - connected_path_count - static_cast<std::size_t>(unmapped), ", unmapped_checks=", unmapped,
              ", windows_complete=", clock.windows_complete, ", connected_groups=", connected_groups.size(), ", over_target=", over_target,
              ", unpaired_leaves=", unpaired_leaves, ", largest_group_leaves=", has_group ? largest->arrivals.endpoints : 0U,
              ", main_connected_leaf_skew_ns=", main_skew, ", worst_connected_leaf_skew_ns=", worst_rise,
              ", largest_group_first_leaf=", has_group ? largest->first_leaf : std::string_view{},
              ", largest_group_early_pin=", has_group ? leaf_name(largest->early_leaf[0]) : std::string_view{},
              ", largest_group_late_pin=", has_group ? leaf_name(largest->late_leaf[0]) : std::string_view{}, ", earliest_leaf_group=", earliest_leaf_group,
              ", earliest_leaf_group_leaves=", earliest_leaf_group_size,
              ", earliest_leaf_in_largest_group=", has_group && largest->first_leaf == earliest_leaf_group);
  return {connected_groups.size(), unpaired_leaves, main_skew};
}

}  // namespace icts::optimization
