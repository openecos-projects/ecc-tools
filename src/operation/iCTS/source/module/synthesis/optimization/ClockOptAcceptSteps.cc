// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockOptAcceptSteps.cc @brief Clock acceptance transaction steps. */
#include <algorithm>
#include <iomanip>
#include <limits>
#include <optional>
#include <ranges>
#include <vector>

#include "ClockOptSession.hh"
#include "Logger.hh"

namespace icts::optimization {
namespace {
constexpr double kSetupToleranceScale = 0.05;
constexpr double kHoldToleranceScale = 0.01;

struct AcceptanceState
{
  bool connected = false;
  bool balancing_paths = false;
  bool delay_reduction = false;
  bool improves_domain = false;
  bool preserves_domain = false;
  bool improves_sinks = false;
  bool preserves_frontier = false;
  bool window_accepted = false;
  double effective_target = 0.0;
  double window_skew_gain = 0.0;
  double setup_wns_floor = 0.0;
  std::vector<NodeId> groups;
  std::vector<double> group_ceiling;
  double setup_before = std::numeric_limits<double>::infinity();
  double setup_after = std::numeric_limits<double>::infinity();
  std::size_t slack_witnesses = 0U;
};

auto prepareAcceptance(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns,
                       std::optional<std::size_t> padding_depth_limit, std::vector<std::size_t>* failed_checks, std::vector<DelayConflict>* conflicts,
                       AcceptanceState& state) -> bool
{
  state.connected = std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks);
  state.balancing_paths = state.connected && checkpoint == Checkpoint::kSkewBalance;
  state.delay_reduction = checkpoint == Checkpoint::kDelayReduction;
  const auto old_rise = state.balancing_paths ? lateRiseSkew(before) : std::nullopt;
  const auto new_rise = state.balancing_paths ? lateRiseSkew(after) : std::nullopt;
  state.improves_domain = old_rise && new_rise && *new_rise < *old_rise - kTimingEpsilonNs;
  state.preserves_domain = old_rise && new_rise && *new_rise <= *old_rise + kTimingEpsilonNs;
  state.improves_sinks = improvesConnectedSinks(before, after, state.preserves_domain);
  const auto depth
      = state.improves_domain || state.improves_sinks ? padding_depth_limit.value_or(before.endpoints.generated_depth) : before.endpoints.generated_depth;
  state.preserves_frontier
      = before.endpoints.valid == after.endpoints.valid && before.endpoints.endpoints == after.endpoints.endpoints && after.endpoints.generated_depth <= depth;
  if (checkpoint >= Checkpoint::kDelayReduction && !preservesRawSlack(before, after, failed_checks, conflicts)) {
    CTSLOG.info(Loc::current(), "Clock raw slack rejected: clock=", before.clock_name, ", pass=", kCheckpoints[static_cast<unsigned>(checkpoint)]);
    return false;
  }
  state.window_accepted = PreservesMainRise(checkpoint, before, after, target_ns, conflicts);
  return state.window_accepted || failed_checks != nullptr;
}

auto acceptDelayWindow(const ClockEvalState& before, const ClockEvalState& after, double area_ceiling, double target_ns, const AcceptanceState& state,
                       std::vector<DelayConflict>* conflicts) -> std::optional<bool>
{
  if (!state.delay_reduction || !before.sharedBoundary()) {
    return std::nullopt;
  }
  const bool connected_budget = state.preserves_frontier && PreservesConnectedDelay(before, after, target_ns, conflicts);
  const bool accepted = connected_budget && after.violations.total() == 0U && after.route_cap_violations == 0U && after.projected_slew_violations == 0U
                        && AcceptAreaBudgetedDelayReduction(before, after, area_ceiling);
  if (!accepted) {
    CTSLOG.info(Loc::current(), "Clock delay budget rejected: clock=", before.clock_name, ", frontier_preserved=", state.preserves_frontier,
                ", connected_budget=", connected_budget, ", violations=", after.violations.total(), ", area_um2=", after.area_um2,
                ", ceiling_um2=", area_ceiling);
  }
  return accepted;
}

auto acceptWindows(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns, double area_ceiling,
                   std::vector<std::size_t>* failed_checks, std::vector<DelayConflict>* conflicts, AcceptanceState& state, bool allow_depth_relief) -> bool
{
  if (state.connected && checkpoint >= Checkpoint::kDelayReduction) {
    if (!preservesConnectedWindow(before, after, state.balancing_paths, state.delay_reduction, state.preserves_frontier, before.endpoints, after.endpoints)) {
      if (failed_checks == nullptr || !state.preserves_frontier) {
        return false;
      }
      state.window_accepted = false;
    }
  } else if (!PreservesCheckpointTiming(checkpoint, before.endpoints, after.endpoints, target_ns)) {
    return false;
  }
  if (checkpoint == Checkpoint::kElectricalClosure) {
    return acceptsElectricalClosure(before, after, allow_depth_relief);
  }
  if (after.violations.total() != 0U || after.area_um2 > area_ceiling + 1e-9 || before.clock_paths.size() != after.clock_paths.size()) {
    CTSLOG.info(Loc::current(), "Clock checkpoint budgets rejected: clock=", before.clock_name, ", violations=", after.violations.total(),
                ", before_paths=", before.clock_paths.size(), ", after_paths=", after.clock_paths.size(), ", area_ceiling_um2=", area_ceiling,
                ", area_after_um2=", after.area_um2);
    if (failed_checks == nullptr || before.clock_paths.size() != after.clock_paths.size()) {
      return false;
    }
    state.window_accepted = false;
  }
  return checkpoint != Checkpoint::kSkewBalance || state.connected || PreservesEditableSubtreeSkew(before, after, target_ns);
}

auto checkSkewProgress(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, const ClockRouteSegmentRc& rc, double target_ns,
                       double effective_skew_target_ns, double area_ceiling, std::vector<std::size_t>* failed_checks, AcceptanceState& state,
                       const std::optional<double>& old_rise, const std::optional<double>& new_rise) -> bool
{
  if (!state.balancing_paths) {
    return true;
  }
  const double effective_target = std::max(target_ns, effective_skew_target_ns);
  const auto improving_target = state.improves_domain || (before.sharedBoundary() && state.preserves_domain) ? std::optional{target_ns} : std::nullopt;
  const auto groups = ClockSkewGroups(before.clock_paths, before.branches.size());
  const bool improved = before.independent_routes ? improvesProjectedPathSkew(before, after, groups, target_ns, rc, effective_target)
                                                  : ImprovesConnectedClockPathSkew(before.clock_paths, after.clock_paths, groups, improving_target,
                                                                                   state.improves_sinks, failed_checks);
  if (improved) {
    return true;
  }
  if (failed_checks && !failed_checks->empty()) {
    const auto i = failed_checks->front();
    const auto& path = before.clock_paths[i];
    CTSLOG.info(Loc::current(), "Clock component rejected: clock=", before.clock_name, ", check=", i, ", component=", groups[path.late],
                ", edges=", unsigned(path.late_edge), "/", unsigned(path.early_edge), ", gate=", path.gate_check,
                ", late=", before.branches[path.late].inputPinName(), ", early=", before.branches[path.early].inputPinName(),
                ", skew_delta_ns=", after.clock_paths[i].timing.skew_ns - path.timing.skew_ns, ", area_headroom_um2=", area_ceiling - after.area_um2);
  }
  const auto original = reportConnectedTiming(before, target_ns, "Skew trial before");
  const auto proposed = reportConnectedTiming(after, target_ns, "Skew trial after");
  CTSLOG.info(Loc::current(), "Clock checkpoint connected skew rejected: clock=", before.clock_name, ", projected=", before.independent_routes,
              ", main_connected_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), original.main_connected_leaf_skew_ns,
              ", main_connected_after_ns=", proposed.main_connected_leaf_skew_ns, ", all_rise_before_ns=", old_rise.value_or(0.0),
              ", all_rise_after_ns=", new_rise.value_or(0.0));
  if (failed_checks == nullptr || !before.sharedBoundary()) {
    return false;
  }
  state.window_accepted = false;
  return true;
}

struct PathResult
{
  bool window_accepted;
  std::size_t slack_witnesses;
  double setup_before;
  double setup_after;
};

auto checkPath(const ClockPathBudget& previous, const ClockPathBudget& next, const ClockEvalState& before, const ClockEvalState& after,
               const AcceptanceState& state, double target_ns, double track_delay_ns, double window_skew_gain, double effective_target,
               std::span<const NodeId> groups, std::vector<double>* directed_slack_reserve, std::vector<std::size_t>* failed_checks, std::size_t index,
               PathResult& result) -> bool
{
  if (previous.late == kNoNode) {
    return true;
  }
  if (next.late == kNoNode) {
    if (failed_checks == nullptr) {
      return false;
    }
    failed_checks->push_back(index);
    result.window_accepted = false;
    return true;
  }
  const double ceiling
      = !groups.empty() && previous.connectsSinks() ? state.group_ceiling[groups[previous.late]] : std::max(target_ns, previous.timing.skew_ns);
  const double setup_bound = !groups.empty() && previous.connectsSinks() ? std::max(effective_target, ceiling) : effective_target;
  const bool balanced_setup = (state.delay_reduction || state.balancing_paths) && previous.ordinarySetup();
  const double slack_floor = balanced_setup
                                 ? BalancedSetupSlackFloor(previous.timing.slack_ns, previous.slack_at_zero_skew_ns, state.setup_wns_floor, setup_bound)
                                 : std::min(0.0, previous.timing.slack_ns);
  double tolerance = kTimingEpsilonNs;
  if (state.balancing_paths && before.independent_routes && previous.timing.slack_ns < 0.0 && window_skew_gain > kTimingEpsilonNs) {
    tolerance
        = previous.kind == FastStaTimingCheckKind::kSetup
              ? kTimingEpsilonNs + std::min(kSetupToleranceScale * window_skew_gain, std::max(track_delay_ns, kHoldToleranceScale * before.endpoints.skew()))
              : NegativeHoldReextractionToleranceNs(before.independent_routes, previous.timing.slack_ns, window_skew_gain, before.endpoints.skew(),
                                                    track_delay_ns);
  }
  const bool preserves_slack = std::isfinite(next.timing.slack_ns) && next.timing.slack_ns >= slack_floor - tolerance;
  const bool exceeds_skew = previous.connectsSinks() && !state.delay_reduction
                            && !previous.maskGate(state.improves_sinks, previous.timing.slack_ns, next.timing.slack_ns)
                            && next.timing.skew_ns > ceiling + kTimingEpsilonNs;
  const bool drift = exceeds_skew && previous.connectsSinks() && !state.balancing_paths
                     && previous.timing.coversRoutedDrift(next.timing, ceiling, target_ns, track_delay_ns);
  if (!preserves_slack || (exceeds_skew && !drift)) {
    if (result.slack_witnesses == 0U) {
      CTSLOG.info(Loc::current(), "Clock checkpoint path rejected: clock=", before.clock_name, ", late_pin=", before.branches[previous.late].inputPinName(),
                  ", early_pin=", before.branches[previous.early].inputPinName(), ", hold=", previous.kind == FastStaTimingCheckKind::kHold,
                  ", before_slack_ns=", previous.timing.slack_ns, ", after_slack_ns=", next.timing.slack_ns,
                  ", slack_delta_ns=", next.timing.slack_ns - previous.timing.slack_ns, ", before_skew_ns=", previous.timing.skew_ns,
                  ", after_skew_ns=", next.timing.skew_ns, ", reason=", preserves_slack ? "skew" : "slack", ", skew_ceiling_ns=", ceiling,
                  ", track_delay_ns=", track_delay_ns);
    }
    if (failed_checks != nullptr) {
      failed_checks->push_back(index);
    }
    if (!state.delay_reduction || directed_slack_reserve == nullptr) {
      if (failed_checks == nullptr) {
        return false;
      }
      ++result.slack_witnesses;
      return true;
    } else {
      if (directed_slack_reserve->empty()) {
        directed_slack_reserve->resize(before.clock_paths.size());
      }
      (*directed_slack_reserve)[index] = 2.0 * (std::min(0.0, previous.timing.slack_ns) - next.timing.slack_ns);
      ++result.slack_witnesses;
    }
  }
  if (previous.kind == FastStaTimingCheckKind::kSetup) {
    result.setup_before = std::min(result.setup_before, previous.timing.slack_ns);
    result.setup_after = std::min(result.setup_after, next.timing.slack_ns);
  }
  return true;
}

auto checkPaths(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns, double track_delay_ns,
                double effective_skew_target_ns, std::vector<double>* directed_slack_reserve, std::vector<std::size_t>* failed_checks, AcceptanceState& state)
    -> bool
{
  state.groups = state.connected ? ClockSkewGroups(before.clock_paths, before.branches.size()) : std::vector<NodeId>{};
  state.group_ceiling.assign(state.groups.size(), target_ns);
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    const auto& path = before.clock_paths[i];
    if (!state.groups.empty() && path.connectsSinks() && !path.maskGate(state.improves_sinks, path.timing.slack_ns, after.clock_paths[i].timing.slack_ns)) {
      state.group_ceiling[state.groups[path.late]] = std::max(state.group_ceiling[state.groups[path.late]], path.timing.skew_ns);
    }
  }
  for (const auto& path : before.clock_paths) {
    if (path.late != kNoNode && path.kind == FastStaTimingCheckKind::kSetup && std::isfinite(path.timing.slack_ns)) {
      state.setup_wns_floor = std::min(state.setup_wns_floor, path.timing.slack_ns);
    }
  }
  const double gain = std::max(0.0, before.endpoints.skew() - after.endpoints.skew());
  PathResult result{state.window_accepted, 0U, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
  const double effective_target = std::max(target_ns, effective_skew_target_ns);
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    if (!checkPath(before.clock_paths[i], after.clock_paths[i], before, after, state, target_ns, track_delay_ns, gain, effective_target, state.groups,
                   directed_slack_reserve, failed_checks, i, result)) {
      return false;
    }
  }
  state.window_accepted = result.window_accepted;
  state.slack_witnesses = result.slack_witnesses;
  state.setup_before = result.setup_before;
  state.setup_after = result.setup_after;
  return acceptsSetupSummary(before, result.slack_witnesses, result.setup_before, result.setup_after) && state.window_accepted;
}

}  // namespace

auto acceptClockTransaction(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double area_ceiling, double target_ns,
                            const ClockRouteSegmentRc& rc, double track_delay_ns, std::optional<std::size_t> padding_depth_limit,
                            std::vector<double>* directed_slack_reserve, std::vector<std::size_t>* failed_checks, std::vector<DelayConflict>* conflicts,
                            double effective_skew_target_ns, bool allow_depth_relief) -> bool
{
  AcceptanceState state;
  if (!prepareAcceptance(checkpoint, before, after, target_ns, padding_depth_limit, failed_checks, conflicts, state)) {
    return false;
  }
  if (const auto delay_result = acceptDelayWindow(before, after, area_ceiling, target_ns, state, conflicts)) {
    return *delay_result;
  }
  if (!acceptWindows(checkpoint, before, after, target_ns, area_ceiling, failed_checks, conflicts, state, allow_depth_relief)) {
    return false;
  }
  const auto old_rise = state.balancing_paths ? lateRiseSkew(before) : std::nullopt;
  const auto new_rise = state.balancing_paths ? lateRiseSkew(after) : std::nullopt;
  if (!checkSkewProgress(checkpoint, before, after, rc, target_ns, effective_skew_target_ns, area_ceiling, failed_checks, state, old_rise, new_rise)) {
    return false;
  }
  return checkPaths(checkpoint, before, after, target_ns, track_delay_ns, effective_skew_target_ns, directed_slack_reserve, failed_checks, state);
}

}  // namespace icts::optimization
