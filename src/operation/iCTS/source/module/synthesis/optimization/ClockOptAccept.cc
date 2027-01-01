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
#include "data_manager/policy/ClockCellPolicyTiming.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
namespace {
constexpr double kSetupSkewToleranceScale = 0.01;
constexpr double kRawSlackToleranceNs = 1e-5;
constexpr double kAreaAllowanceRatio = 0.05;
}  // namespace

auto reportOptimizationResult(const Design& design, const std::vector<ClockEvalState>& clocks, const std::vector<std::optional<double>>& initial_skews,
                              double target_ns) -> std::vector<ClockTimingSummary>
{
  const auto owners = design.get_clocks();
  const auto target = ToLogTableCell(target_ns);
  std::unordered_set<std::string> violating_pads;
  bool pad_facts_available = true;
  std::vector<ClockTimingSummary> clock_timing;
  clock_timing.reserve(clocks.size());
  std::vector<bool> has_initial_skew;
  has_initial_skew.reserve(clocks.size());
  std::vector<bool> has_skew;
  has_skew.reserve(clocks.size());
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& clock = clocks[i];
    if (clock.external_pad_cap_violations) {
      violating_pads.insert(clock.external_pad_cap_violations->begin(), clock.external_pad_cap_violations->end());
    } else {
      pad_facts_available = false;
    }
    reportConnectedTiming(clock, target_ns);
    const auto skew = lateRiseSkew(clock);
    const auto& initial_skew = initial_skews[i];
    has_initial_skew.push_back(initial_skew.has_value());
    has_skew.push_back(skew.has_value());
    clock_timing.push_back(ClockTimingSummary{
        .clock = owners[i]->get_clock_name(),
        .sink_count = clock.late_rise_sinks,
        .target_skew_ns = target_ns,
        .initial_skew_ns = initial_skew.value_or(0.0),
        .optimized_skew_ns = skew.value_or(0.0),
        .min_insertion_latency_ns = skew ? clock.endpoints.min[2] : 0.0,
        .max_insertion_latency_ns = skew ? clock.endpoints.max[2] : 0.0,
        .mean_insertion_latency_ns = skew ? clock.late_rise_sum_ns / static_cast<double>(clock.late_rise_sinks) : 0.0,
        .target_met = skew && *skew <= target_ns + kTimingEpsilonNs,
        .electrical_violations = {clock.violations.cap, clock.violations.slew, clock.violations.fanout, clock.route_cap_violations},
    });
  }
  LogTableRows rows;
  rows.reserve(clock_timing.size());
  for (std::size_t i = 0; i < clock_timing.size(); ++i) {
    const auto& entry = clock_timing[i];
    rows.push_back({entry.clock, ToLogTableCell(entry.sink_count), has_initial_skew[i] ? ToLogTableCell(entry.initial_skew_ns) : "n/a",
                    has_skew[i] ? ToLogTableCell(entry.optimized_skew_ns) : "n/a", target, ToLogTableCell(entry.target_met),
                    has_skew[i] ? ToLogTableCell(entry.min_insertion_latency_ns) : "n/a", has_skew[i] ? ToLogTableCell(entry.max_insertion_latency_ns) : "n/a",
                    has_skew[i] ? ToLogTableCell(entry.mean_insertion_latency_ns) : "n/a", ToLogTableCell(entry.electrical_violations.cap),
                    ToLogTableCell(entry.electrical_violations.slew), ToLogTableCell(entry.electrical_violations.fanout),
                    ToLogTableCell(entry.electrical_violations.routed)});
  }
  EmitLogTable(Loc::current(), "CTS Optimization Setup", {"Property", "Value"},
               {{"Target Skew (ns)", target},
                {"Materialized Clock Electrical Legal", allLegal(clocks) ? "yes" : "no"},
                {"External PAD Cap Violations", pad_facts_available ? ToLogTableCell(violating_pads.size()) : "n/a"}});
  if (rows.empty()) {
    rows.push_back({"none", "0", "n/a", "n/a", target, "false", "n/a", "n/a", "n/a", "0", "0", "0", "0"});
  }
  EmitLogTable(Loc::current(), "CTS Optimization Result",
               {"Clock", "Sinks", "Initial Skew", "Optimized Skew", "Target", "Target Met", "Min Latency", "Max Latency", "Mean Latency", "Cap DRVs",
                "Slew DRVs", "Fanout DRVs", "Route DRVs"},
               rows);
  return clock_timing;
}

auto projectedPathArrivals(std::span<const Branch> branches, const ClockRouteSegmentRc& rc) -> std::vector<TimingValues>
{
  std::vector<TimingValues> arrivals(branches.size());
  std::vector<NodeId> order;
  order.reserve(branches.size());
  for (NodeId id = 0; id < branches.size(); ++id) {
    if (branches[id].parent == kNoNode) {
      order.push_back(id);
    }
  }
  for (std::size_t index = 0; index < order.size(); ++index) {
    const auto id = order[index];
    const auto& branch = branches[id];
    const auto& driver = branch.driverData();
    const double reserve = driver.route_load_pf - driver.timing_cap_pf;
    const auto delay = DetailedRouteDelay(branch, reserve);
    for (std::size_t edge = 0; edge < arrivals[id].size(); ++edge) {
      arrivals[id][edge] += branch.signal.arrival[edge];
    }
    for (const auto child : driver.children) {
      arrivals[child] = arrivals[id];
      const double wire = DetailedRouteWireDelay(rc, branch, branches[child], reserve);
      arrivals[child][2] += delay[2] + wire;
      arrivals[child][3] += delay[3] + wire;
      order.push_back(child);
    }
  }
  return arrivals;
}

auto projectedSetupFloor(const ClockEvalState& before, const std::vector<TimingValues>& previous) -> double
{
  double floor = 0.0;
  for (const auto& path : before.clock_paths) {
    if (!path.connectsSinks() || path.kind != FastStaTimingCheckKind::kSetup) {
      continue;
    }
    const auto id = path.common_ancestor;
    const auto* common = id != kNoNode && path.sharesTransition(before.branches[id].signal) ? &previous[id] : nullptr;
    const auto timing = path.measure(previous[path.late], previous[path.early], common);
    if (std::isfinite(timing.slack_ns)) {
      floor = std::min(floor, timing.slack_ns);
    }
  }
  return floor;
}

auto improvesProjectedPathSkew(const ClockEvalState& before, const ClockEvalState& after, std::span<const NodeId> groups, double target_ns,
                               const ClockRouteSegmentRc& rc, double effective_skew_target_ns) -> bool
{
  const auto previous = projectedPathArrivals(before.branches, rc);
  const auto next = projectedPathArrivals(after.branches, rc);
  const double effective_target = std::max(target_ns, effective_skew_target_ns);
  const auto common = [](const ClockPathBudget& budget, const ClockEvalState& state, const auto& arrivals) {
    const auto id = budget.common_ancestor;
    return id != kNoNode && budget.sharesTransition(state.branches[id].signal) ? &arrivals[id] : nullptr;
  };
  const double projected_setup_wns_floor = projectedSetupFloor(before, previous);
  std::vector<double> old_skews(groups.size(), target_ns);
  std::vector<double> new_skews(groups.size(), target_ns);
  double native_hold_floor = std::numeric_limits<double>::infinity();
  double projected_hold_floor = native_hold_floor;
  double next_native_hold = native_hold_floor;
  double next_projected_hold = native_hold_floor;
  double old_excess = 0.0;
  double new_excess = 0.0;
  struct SetupSample
  {
    NodeId group;
    double before_slack_ns;
    double after_slack_ns;
    double slack_at_zero_skew_ns;
  };
  struct HoldSample
  {
    std::size_t index;
    NodeId group;
    double before_slack_ns;
    double after_slack_ns;
    double before_skew_ns;
    double after_skew_ns;
  };
  std::vector<SetupSample> setup_checks;
  std::vector<HoldSample> hold_checks;
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    const auto& old = before.clock_paths[i];
    const auto& path = after.clock_paths[i];
    if (!old.connectsSinks()) {
      continue;
    }
    if (!path.connectsSinks()) {
      return false;
    }
    const auto a = old.measure(previous[old.late], previous[old.early], common(old, before, previous));
    const auto b = path.measure(next[path.late], next[path.early], common(path, after, next));
    const auto group = groups[old.late];
    if (old.kind == FastStaTimingCheckKind::kSetup) {
      setup_checks.push_back({group, a.slack_ns, b.slack_ns, old.slack_at_zero_skew_ns});
    } else {
      hold_checks.push_back({i, group, a.slack_ns, b.slack_ns, a.skew_ns, b.skew_ns});
    }
    if (old.kind == FastStaTimingCheckKind::kHold) {
      native_hold_floor = std::min(native_hold_floor, old.timing.slack_ns);
      projected_hold_floor = std::min(projected_hold_floor, a.slack_ns);
      next_native_hold = std::min(next_native_hold, path.timing.slack_ns);
      next_projected_hold = std::min(next_projected_hold, b.slack_ns);
    }
    old_skews[group] = std::max(old_skews[group], a.skew_ns);
    new_skews[group] = std::max(new_skews[group], b.skew_ns);
    old_excess += std::max(0.0, a.skew_ns - target_ns);
    new_excess += std::max(0.0, b.skew_ns - target_ns);
  }
  const double skew_gain = std::max(0.0, std::ranges::max(old_skews) - std::ranges::max(new_skews));
  const double domain_skew_gain = std::max(0.0, before.endpoints.skew() - after.endpoints.skew());
  const double effective_skew_gain = std::max(skew_gain, domain_skew_gain);
  for (const auto& check : hold_checks) {
    const double hold_tol = NegativeHoldReextractionToleranceNs(before.independent_routes, check.before_slack_ns, effective_skew_gain,
                                                                std::max(old_skews[check.group], before.endpoints.skew()));
    if (check.after_slack_ns < std::min(0.0, check.before_slack_ns) - hold_tol) {
      const auto& old = before.clock_paths[check.index];
      CTSLOG.info(Loc::current(), "Projected clock path check rejected: clock=", before.clock_name, ", kind=hold",
                  ", late_pin=", before.branches[old.late].inputPinName(), ", early_pin=", before.branches[old.early].inputPinName(),
                  ", before_slack_ns=", check.before_slack_ns, ", after_slack_ns=", check.after_slack_ns,
                  ", slack_delta_ns=", check.after_slack_ns - check.before_slack_ns, ", tolerance_ns=", hold_tol, ", before_skew_ns=", check.before_skew_ns,
                  ", after_skew_ns=", check.after_skew_ns);
      return false;
    }
  }
  for (const auto& check : setup_checks) {
    const double skew_bound = std::max(effective_target, old_skews[check.group]);
    const double slack_floor = BalancedSetupSlackFloor(check.before_slack_ns, check.slack_at_zero_skew_ns, projected_setup_wns_floor, skew_bound);
    const double setup_tolerance
        = before.independent_routes && effective_skew_gain > kTimingEpsilonNs && check.before_slack_ns < 0.0
              ? kTimingEpsilonNs
                    + std::min(kAreaAllowanceRatio * effective_skew_gain, kSetupSkewToleranceScale * std::max(old_skews[check.group], before.endpoints.skew()))
              : kTimingEpsilonNs;
    if (check.after_slack_ns < slack_floor - setup_tolerance) {
      CTSLOG.info(Loc::current(), "Projected clock path check rejected: clock=", before.clock_name, ", kind=setup", ", before_slack_ns=", check.before_slack_ns,
                  ", after_slack_ns=", check.after_slack_ns, ", slack_floor_ns=", slack_floor, ", tolerance_ns=", setup_tolerance);
      return false;
    }
  }
  const auto hold_tolerance = [&](double floor) -> double {
    if (!std::isfinite(floor) || !(effective_skew_gain > kTimingEpsilonNs)) {
      return kTimingEpsilonNs;
    }
    if (floor < 0.0) {
      return NegativeHoldReextractionToleranceNs(before.independent_routes, floor, effective_skew_gain,
                                                 std::max(std::ranges::max(old_skews), before.endpoints.skew()));
    }
    if (!(floor > 0.0) || !(skew_gain > kTimingEpsilonNs)) {
      return kTimingEpsilonNs;
    }
    return std::max(kTimingEpsilonNs, std::min(0.5 * floor, kSetupSkewToleranceScale * skew_gain));
  };
  const bool preserves_hold = next_native_hold >= native_hold_floor - hold_tolerance(native_hold_floor)
                              && next_projected_hold >= projected_hold_floor - hold_tolerance(projected_hold_floor);
  const bool preserves_skew = std::ranges::equal(old_skews, new_skews, [](double old, double next) { return next <= old + kTimingEpsilonNs; });
  const bool improves_skew = std::ranges::max(new_skews) < std::ranges::max(old_skews) - kTimingEpsilonNs || new_excess < old_excess - kTimingEpsilonNs;
  CTSLOG.info(Loc::current(), "Projected clock path check: clock=", before.clock_name, ", max_skew_before_ns=", std::ranges::max(old_skews),
              ", max_skew_after_ns=", std::ranges::max(new_skews), ", hold_before_ns=", native_hold_floor, ", hold_after_ns=", next_native_hold,
              ", projected_hold_before_ns=", projected_hold_floor, ", projected_hold_after_ns=", next_projected_hold,
              ", retained=", preserves_hold && preserves_skew && improves_skew);
  return preserves_hold && preserves_skew && improves_skew;
}

auto preservesRawSlack(const ClockEvalState& before, const ClockEvalState& after, std::vector<std::size_t>* failed_checks,
                       std::vector<DelayConflict>* conflicts) -> bool
{
  if (before.raw_slack.size() != after.raw_slack.size()) {
    return false;
  }
  bool safe = true;
  const auto windows = after.window_violations.size();
  for (std::size_t i = 0; i < after.raw_slack.size(); ++i) {
    if (after.raw_slack[i] >= before.raw_slack[i] - (before.raw_slack[i] < 0 ? kRawSlackToleranceNs : 0.0)) {
      continue;
    }
    safe = false;
    if (i >= windows && failed_checks) {
      failed_checks->push_back(i - windows);
    }
    if (i < windows && conflicts) {
      const auto& row = after.window_violations[i];
      if (row.early != kNoNode && row.late != kNoNode) {
        conflicts->push_back({row.early, row.late});
      }
    }
  }
  return safe;
}

auto improvesConnectedSinks(const ClockEvalState& before, const ClockEvalState& after, bool preserves_domain) -> bool
{
  if (!before.sharedBoundary() || !preserves_domain) {
    return false;
  }
  const auto prior = clockComponents(before);
  const auto next = clockComponents(after);
  const auto a = largestGroup(prior.groups);
  const auto b = largestGroup(next.groups);
  return a != prior.groups.end() && b != next.groups.end() && a->first_leaf == b->first_leaf && a->arrivals.endpoints == b->arrivals.endpoints
         && a->early_leaf[0] != kNoNode && b->early_leaf[0] != kNoNode && riseSpan(b->arrivals) < riseSpan(a->arrivals) - kTimingEpsilonNs;
}

auto preservesConnectedWindow(const ClockEvalState& before, const ClockEvalState& after, bool balancing_paths, bool delay_reduction, bool preserves_frontier,
                              const TimingWindow& previous_window, const TimingWindow& next_window) -> bool
{
  const bool saves_adp
      = !before.independent_routes && after.area_um2 < before.area_um2 && after.late_rise_sum_ns * after.area_um2 < before.late_rise_sum_ns * before.area_um2;
  const auto old_leaves = leafWindow(before);
  const auto new_leaves = leafWindow(after);
  const double skew_gain = std::max(0.0, old_leaves.skew() - new_leaves.skew());
  const double latest_tolerance = balancing_paths && before.independent_routes && skew_gain > kTimingEpsilonNs
                                      ? kTimingEpsilonNs + std::min(0.1 * skew_gain, 0.01 * previous_window.skew())
                                      : kTimingEpsilonNs;
  const bool rejected
      = !preserves_frontier || next_window.latest() > previous_window.latest() + latest_tolerance
        || (balancing_paths && (old_leaves.endpoints != new_leaves.endpoints || new_leaves.skew() > old_leaves.skew() + kTimingEpsilonNs))
        || (delay_reduction
            && (after.late_rise_sinks != before.late_rise_sinks
                || (!saves_adp && after.late_rise_sum_ns > before.late_rise_sum_ns + static_cast<double>(before.late_rise_sinks) * kTimingEpsilonNs)));
  if (!rejected) {
    return true;
  }
  CTSLOG.info(Loc::current(), "Clock checkpoint arrival window rejected: clock=", before.clock_name, ", frontier_preserved=", preserves_frontier,
              ", skew_before_ns=", previous_window.skew(), ", skew_after_ns=", next_window.skew(),
              ", latest_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), previous_window.latest(),
              ", latest_after_ns=", next_window.latest());
  return false;
}

auto acceptsSetupSummary(const ClockEvalState& before, std::size_t slack_witnesses, double setup_before, double setup_after) -> bool
{
  if (slack_witnesses != 0U) {
    CTSLOG.info(Loc::current(), "Clock checkpoint slack witnesses: clock=", before.clock_name, ", count=", slack_witnesses);
    return false;
  }
  if (setup_after < std::min(0.0, setup_before) - kTimingEpsilonNs) {
    CTSLOG.info(Loc::current(), "Clock checkpoint setup WNS rejected: clock=", before.clock_name, ", before_ns=", setup_before, ", after_ns=", setup_after);
    return false;
  }
  return true;
}

auto acceptsElectricalClosure(const ClockEvalState& before, const ClockEvalState& after, bool allow_depth_relief) -> bool
{
  const bool reduced_count = after.violations.total() < before.violations.total();
  const bool reduced_excess = !reduced_count && AcceptElectricalRepair(before, after);
  const auto exterior = [](const ClockEvalState& clock) {
    double total = 0.0;
    for (NodeId id = 0; id < clock.branches.size(); ++id) {
      total += DriverExteriorDbu(clock.branches, id);
    }
    return total;
  };
  const bool compacted = before.independent_routes && before.violations.total() == 0U && after.violations.total() == 0U && exterior(after) < exterior(before);
  return (reduced_count || reduced_excess || compacted) && after.route_cap_violations <= before.route_cap_violations
         && after.projected_slew_violations <= before.projected_slew_violations
         && std::ranges::equal(after.native_violations, before.native_violations, std::less_equal<>{})
         && (allow_depth_relief ? after.endpoints.generated_depth <= before.endpoints.generated_depth + 1U
                                : after.endpoints.generated_depth <= before.endpoints.generated_depth);
}

auto acceptClock(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double area_ceiling, double target_ns,
                 const ClockRouteSegmentRc& rc, double track_delay_ns, std::optional<std::size_t> padding_depth_limit,
                 std::vector<double>* directed_slack_reserve, std::vector<std::size_t>* failed_checks, std::vector<DelayConflict>* conflicts,
                 double effective_skew_target_ns, bool allow_depth_relief) -> bool
{
  return acceptClockTransaction(checkpoint, before, after, area_ceiling, target_ns, rc, track_delay_ns, padding_depth_limit, directed_slack_reserve,
                                failed_checks, conflicts, effective_skew_target_ns, allow_depth_relief);
}

auto verifyPlacement(const Design& design, const Wrapper& wrapper) -> ClockCellPlacementStatus
{
  std::unordered_set<std::string> names;
  for (const auto* clock : design.get_clocks()) {
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.origin == ClockPropagationOrigin::kSynthesized) {
        names.insert(arc.inst->get_name());
      }
    }
  }
  std::vector<std::string> ordered(names.begin(), names.end());
  std::ranges::sort(ordered);
  if (auto status = ValidateClockCellPlacements(design, wrapper, ordered); !status.valid)
    return status;
  return ClockPlacementCache{}.checkOccupancy(design, wrapper);
}

auto makeClockEnvironment(const ClockOptContext& facts, const ClockEvalState& eval_state, std::optional<icts::StageTimingModel>& clock_timing,
                          bool recovery_pool) -> ClockOptEnv
{
  const auto slew_target_ns = eval_state.slew_target_ns;
  const auto& slew_limit_by_edge_ns = eval_state.slew_limit_by_edge_ns;
  auto environment = facts.environment;
  environment.allow_slack_funded_forks = !eval_state.has_fixed_subtree_boundary;
  environment.independent_routes = eval_state.independent_routes;
  environment.has_fixed_subtree_boundary = eval_state.has_fixed_subtree_boundary;
  environment.clock_name = eval_state.clock_name;
  environment.electrical_limits = &facts.electrical_limits;
  environment.slew_target_ns = slew_target_ns;
  environment.slew_limit_by_edge_ns = slew_limit_by_edge_ns;
  const double effective_limit = std::min({slew_target_ns > 0.0 ? slew_target_ns : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[0] > 0.0 ? slew_limit_by_edge_ns[0] : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[1] > 0.0 ? slew_limit_by_edge_ns[1] : facts.environment.slew_limit_ns});
  // Recovery must recalibrate from the recovery frontier even when the
  // checkpoint's electrical limit equals the configured limit.  The active
  // timing model intentionally excludes cells that are valid downsize targets,
  // so retaining it here leaves those targets without a timing workpoint.
  if (effective_limit < facts.environment.slew_limit_ns || recovery_pool) {
    if (facts.cell_policy == nullptr) {
      clock_timing = icts::StageTimingModel::calibrate(facts.masters, facts.routing->rc(), facts.environment.cap_limit_pf, effective_limit,
                                                       facts.environment.slew_limit_ns);
    } else if (recovery_pool) {
      clock_timing = icts::CalibrateTimingRecoveryPool(facts.masters, *facts.cell_policy, facts.routing->rc(), facts.environment.cap_limit_pf, effective_limit,
                                                       facts.environment.slew_limit_ns);
    } else {
      clock_timing = icts::CalibrateTimingActivePool(facts.masters, *facts.cell_policy, facts.routing->rc(), facts.environment.cap_limit_pf, effective_limit,
                                                     facts.environment.slew_limit_ns);
    }
    if (clock_timing) {
      environment.timing = &*clock_timing;
      const auto stage = icts::MeasureLibraryStageTiming(facts.masters, facts.environment.cap_limit_pf, effective_limit, &facts.routing->rc());
      if (stage) {
        environment.robust_slew_limit_ns = stage->robust_slew_limit_ns;
        environment.nominal_slew_ns = stage->median_slew_ns;
        environment.min_stage_delay_ns = stage->fastest_delay_ns;
        environment.unit_buffer_delay_ns = stage->unit_buffer_delay_ns;
      } else {
        environment.robust_slew_limit_ns = std::min(environment.robust_slew_limit_ns, effective_limit);
      }
    }
  }
  return environment;
}

auto makeFailureSummary(std::string reason) -> OptimizationSummary
{
  return OptimizationSummary{
      .success = false,
      .optimized = false,
      .clock_count = 0U,
      .optimized_clock_count = 0U,
      .accepted_edit_count = 0U,
      .status = "failed",
      .reason = std::move(reason),
      .clock_timing = {},
  };
}

auto repairMaterializedViolations(Design& candidate, ClockLayout& layout, ClockOptContext& facts, const std::vector<ClockEvalState>& measured,
                                  bool track_sizing_edits, std::unordered_set<std::string>& dirty_rc_nets, std::vector<bool>* repaired_clocks)
    -> std::optional<EditCounts>
{
  EditCounts edits;
  for (std::size_t clock = 0; clock < measured.size(); ++clock) {
    if (measured[clock].violations.total() == 0U) {
      continue;
    }
    std::optional<icts::StageTimingModel> clock_timing;
    auto environment = makeClockEnvironment(facts, measured[clock], clock_timing);
    environment.checkpoint = Checkpoint::kElectricalClosure;
    ClockTreeModel tree(environment, measured[clock].branches);
    if (track_sizing_edits) {
      tree.trackSizingEdits();
    }
    RepairClockDrv(tree, measured[clock].violations.violating_nodes);
    if (!tree.changed()) {
      continue;
    }
    if (!ApplyClockTreeEdits(candidate, layout, clock, static_cast<unsigned>(Checkpoint::kElectricalClosure), tree, facts.balancing_cells, nullptr,
                             &dirty_rc_nets)) {
      return std::nullopt;
    }
    edits.physical += tree.edits();
    if (track_sizing_edits) {
      edits.sizing += tree.sizingEdits();
    }
    if (repaired_clocks != nullptr && tree.edits() > 0U) {
      (*repaired_clocks)[clock] = true;
    }
  }
  if (edits.physical > 0U
      && (!candidate.rebuildClockDAG() || !ClockLayoutProjection::refreshNetGeometry(layout, candidate, nullptr, &dirty_rc_nets, &dirty_rc_nets).ok())) {
    return std::nullopt;
  }
  return edits;
}

auto runCheckpoint(Checkpoint checkpoint, ClockTreeModel& tree, const ClockEvalState& before, double area_ceiling, LateSubtreeSearch* search,
                   bool combine_pin_access, bool coupling_recovered, std::pair<std::size_t, std::size_t>& coupling_range, const ElectricalStallState* stall)
    -> void
{
  switch (checkpoint) {
    case Checkpoint::kElectricalClosure:
      if (!tree.environment().compact_repaired_trunks) {
        const bool measured_only = !tree.environment().preserve_closure_depth;
        RepairClockDrv(tree, before.violations.violating_nodes, measured_only, stall != nullptr ? stall->skip_nets : nullptr,
                       stall != nullptr ? stall->stalled_nets : nullptr);
      }
      if (tree.environment().independent_routes && tree.environment().routing->hasTrackPromotion()) {
        CompactClosedRoutes(tree);
      }
      break;
    case Checkpoint::kDelayReduction: {
      const auto initial = tree.window();
      double preceding_skew = initial.skew();
      for (std::size_t sweep = 0; !before.sharedBoundary() && sweep < initial.generated_depth; ++sweep) {
        BalanceUnpaddedClockFrontier(tree, before.clock_name, search);
        const double skew = tree.window().skew();
        if (skew <= tree.environment().target_ns || skew >= preceding_skew - kTimingEpsilonNs) {
          break;
        }
        preceding_skew = skew;
      }
      const auto balanced = tree.window();
      const double improved_skew = balanced.skew();
      if (improved_skew < initial.skew() - kTimingEpsilonNs) {
        // The remaining delay search can advance the common insertion
        // or the late edge without giving back the skew it just gained.
        tree.retainSkewBound(std::max(improved_skew, tree.environment().target_ns));
      }
      if (tree.environment().independent_routes) {
        tree.sizeDetailedRouteTrunks(area_ceiling);
      }
      tree.trimLateBoundaryDelay();
      OptimizeClockDelay(tree, false, before.clock_name);
      tree.trimLateBoundaryDelay();
      if (before.sharedBoundary() && std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks)) {
        // Funding and coupling recovery share the pre-funding area ceiling.
        coupling_range.first = tree.edits();
        const auto result = RecoverCouplingMargin(tree, std::min(tree.area(), area_ceiling));
        coupling_range.second = tree.edits();
        CTSLOG.info(Loc::current(), "Clock coupling recovery: clock=", before.clock_name, ", funding=", result.funding_downsizes,
                    ", freed_um2=", result.freed_area_um2, ", upsizes=", result.sensitivity_upsizes, ", spent_um2=", result.spent_area_um2,
                    ", penalty_reduction_ns=", result.sensitivity_reduced_ns);
      }
      tree.sizeDetailedRouteTrunks(area_ceiling);
      break;
    }
    case Checkpoint::kPowerAreaRecovery:
      CTSLOG.info(Loc::current(), "Clock area recovery: clock=", before.clock_name, ", topology_only=", coupling_recovered);
      RecoverClockArea(tree, true, coupling_recovered);
      break;
    case Checkpoint::kSkewBalance:
      BalanceClockSkew(tree, area_ceiling, before.clock_name, static_cast<unsigned>(checkpoint) + 1U, combine_pin_access);
      tree.trimLateBoundaryDelay();
      break;
    case Checkpoint::kPolish:
      RefineClockTree(tree);
      if (tree.environment().independent_routes && tree.environment().routing->hasPinAccessObstructions()) {
        CompactClosedRoutes(tree);
      }
      tree.recoverTrunkHeadroom();
      // A disconnected clock minimum is not a reason to reopen the
      // whole-domain acceleration search after skew balance. Price corner
      // clearance in the same transaction as the other geometric edits.
      if (combine_pin_access) {
        if (tree.environment().routing->hasPinAccessObstructions()) {
          RefineClockPinAccess(tree);
        }
      } else {
        AccelerateLateSubtrees(tree, before.clock_name);
      }
      break;
    case Checkpoint::kInitial:
      break;
  }
}

auto areaCeiling(Checkpoint checkpoint, const ClockEvalState& before, const ClockOptEnv& environment, double recovered_area) -> double
{
  if (checkpoint == Checkpoint::kElectricalClosure) {
    return std::numeric_limits<double>::infinity();
  }
  if (checkpoint == Checkpoint::kDelayReduction) {
    double trunk_area = 0.0;
    std::size_t trunks = 0U;
    std::size_t fanout = 0U;
    for (const auto& branch : before.branches) {
      if (branch.generated && branch.resize && branch.driverData().cell != nullptr && RequiresDetailedTrunkCap(branch, before.branches)) {
        trunk_area += branch.driverData().cell->area_um2;
        fanout += branch.driverData().children.size();
        ++trunks;
      }
    }
    // Budget one equivalent tier feeding the existing trunks. The delay
    // sweep must also improve the area-delay product within this ceiling.
    const double tier = fanout == 0U ? 0.0 : trunk_area * static_cast<double>(trunks) / static_cast<double>(fanout);
    const double entrance = environment.masters.empty() ? 0.0 : environment.masters.front().liberty.area_um2;
    return before.area_um2 + std::max(entrance, tier);
  }
  if (checkpoint == Checkpoint::kSkewBalance && !environment.masters.empty()) {
    const auto stage_area = environment.masters.front().liberty.area_um2;
    const bool connected = std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks);
    if (!connected || environment.fanout_limit == 0U) {
      return before.area_um2 + stage_area;
    }
    const auto drivers = std::ranges::count_if(before.branches, [](const Branch& branch) { return branch.generated; });
    const auto fanout = static_cast<double>(environment.fanout_limit);
    const auto depth = std::max<std::size_t>(2U, before.endpoints.generated_depth);
    // Budget the minimum-size cells that could feed the existing drivers
    // through two tiers. Cap that reserve by the number of non-root tiers.
    // When global skew still exceeds the effective padding floor, allow a
    // bounded relative area reserve for upper-trunk sizing and shared padding.
    const auto stages = std::clamp(std::ceil(static_cast<double>(drivers) / (fanout * fanout)), 1.0, static_cast<double>(depth - 1U));
    const double padding_bound = environment.padding_skew_bound_ns.value_or(environment.target_ns);
    const double padding_trigger = padding_bound + environment.min_stage_delay_ns;
    double allowance = stage_area * stages;
    if (before.independent_routes && before.endpoints.skew() > padding_trigger + kTimingEpsilonNs) {
      allowance = std::max(allowance, kAreaAllowanceRatio * before.area_um2);
    }
    double balance_budget = allowance;
    if (environment.routing->hasPinAccessObstructions()) {
      // An obstruction-constrained shared clock can reuse the actual area
      // recovered from redundant earlier stages without growing that tree.
      balance_budget = environment.independent_routes ? std::clamp(recovered_area, stage_area, allowance) : std::max(recovered_area, allowance);
    }
    return before.area_um2 + balance_budget;
  }
  return before.area_um2;
}

}  // namespace icts::optimization
