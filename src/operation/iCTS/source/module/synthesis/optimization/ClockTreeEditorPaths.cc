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
using PathArrival = ClockTreeModel::PathArrival;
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

struct PreserveClockPaths
{
  template <class Context, class TrialType, class DriftedType, class BlockedType, class CacheType>
  static auto run(Context& c, TrialType* trial, const TimingWindow& clock, Objective objective, DriftedType* newly_drifted, BlockedType* padding_blocked,
                  CacheType* sizing_cache, bool improves_domain_skew) -> bool
  {
    const auto& limits = c.limits;
    const bool connected_scope = trial != nullptr && c.connected_paths;
    const bool connected_balance = connected_scope && c.environment.checkpoint == Checkpoint::kSkewBalance;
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
    const bool can_reuse_forks = trial != nullptr && c.retained_wide_forks_verified;
    auto& samples = c.samples;
    auto& sampled = c.sampled;
    auto& sample_epoch = c.sample_epoch;
    if (++sample_epoch == 0U) {
      std::ranges::fill(sampled, 0U);
      ++sample_epoch;
    }
    if (samples.size() < c.nodes.size()) {
      samples.resize(c.nodes.size());
      sampled.resize(c.nodes.size());
    }
    enum class ArrivalChange : unsigned char
    {
      kUnknown,
      kUnchanged,
      kChanged,
    };
    std::vector<ArrivalChange> changes(trial == nullptr ? 0U : c.nodes.size());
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
        ancestor = c.nodes[ancestor].parent;
      }
      const auto state = ancestor == kNoNode ? ArrivalChange::kUnchanged : changes[ancestor];
      for (auto node = id; node != ancestor; node = c.nodes[node].parent) {
        changes[node] = state;
      }
      return state == ArrivalChange::kChanged;
    };
    const auto sample = [&](NodeId id) -> PathArrival {
      if (id < c.changed_path_arrivals.size() && !dirtied(id)) {
        if (!c.changed_path_arrivals[id]) {
          return limits.initial_arrivals[id];
        }
        if (c.retained_path_arrivals[id].depth != 0U) {
          return c.retained_path_arrivals[id];
        }
      }
      if (prepared_changes || sampled[id] == sample_epoch) {
        return samples[id];
      }
      // Price a missing prefix once, without recursive calls on deep trunks.
      auto& prefix = c.prefix;
      prefix.clear();
      auto ancestor = id;
      while (ancestor != kNoNode && sampled[ancestor] != sample_epoch) {
        prefix.push_back(ancestor);
        ancestor = c.nodes[ancestor].parent;
      }
      auto value = ancestor == kNoNode ? PathArrival{} : samples[ancestor];
      for (const auto node : prefix | std::views::reverse) {
        value = c.extend(node, value);
        samples[node] = value;
        sampled[node] = sample_epoch;
      }
      return value;
    };
    const auto fork_bound = [&](const ClockPathBudget& path, const TimingValues& late_after, const TimingValues& early_after) -> double {
      const auto leg_bound = [&](NodeId leg, bool take_max) -> TimingValues {
        const auto& offset = sample(leg).values;
        const auto& win = take_max ? c.nodes[leg].localWindow().max : c.nodes[leg].localWindow().min;
        TimingValues result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
          result[i] = win[i] + offset[i];
        }
        return result;
      };
      return ClockForkBound(
          path, c.nodes, late_after, early_after, [&](NodeId id) { return sample(id).depth; },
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
        = trial && std::ranges::any_of(trial->saved, [&](const auto& saved) { return saved.second.parent != c.nodes[saved.first].parent; });
    const auto verify_check = [&](std::size_t check, bool drifted_before) -> CheckResult {
      const auto& path = limits.paths[check];
      const auto unchanged = [&](NodeId id) { return !c.changed_path_arrivals[id] && !dirtied(id); };
      if (unchanged(path.late) && unchanged(path.early)) {
        return CheckResult::kPreserved;
      }
      if (can_reuse_forks && drifted_before && !c.fork_path_topology_changed[check] && !dirtied(path.late) && !dirtied(path.early)) {
        const auto [high, low] = limits.fork_legs[check];
        const auto unchanged_window = [&](NodeId leg, bool upper) {
          if (leg == kNoNode) {
            return true;
          }
          const auto& before = trial->originalWindow(leg);
          const auto& after = c.nodes[leg].localWindow();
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
      const auto late_after = path.arrivals(path.late, late_sample.values, c.nodes[path.late]);
      const auto early_after = path.arrivals(path.early, early_sample.values, c.nodes[path.early]);
      const bool indexed = trial != nullptr && !c.fork_path_topology_changed[check];
      const auto fork = indexed && !trial_reparented ? ClockFork{path.common_ancestor, limits.fork_legs[check].first, limits.fork_legs[check].second}
                                                     : FindClockFork(c.nodes, path.late, late_sample.depth, path.early, early_sample.depth);
      const bool shared = fork.ancestor != kNoNode && path.sharesTransition(c.nodes[fork.ancestor].signal);
      const auto shared_arrival = shared ? sample(fork.ancestor) : PathArrival{};
      const auto common_values = shared ? path.sharedArrival(fork.ancestor, shared_arrival.values, c.nodes[fork.ancestor]) : TimingValues{};
      const auto* common = shared ? &common_values : nullptr;
      const auto next = path.measure(late_after, early_after, common);
      if (connected_scope) {
        const auto retained_arrival
            = [&](NodeId id) -> const PathArrival& { return c.changed_path_arrivals[id] ? c.retained_path_arrivals[id] : limits.initial_arrivals[id]; };
        const auto& late_retained = retained_arrival(path.late);
        const auto& early_retained = retained_arrival(path.early);
        const auto& baseline = *trial;
        const auto previous = [&](NodeId id) -> const Branch& { return id < baseline.original_size ? baseline.original(id) : c.nodes[id]; };
        const auto prior
            = indexed ? path.common_ancestor : FindClockForkByParent(path.late, late_retained.depth, path.early, early_retained.depth, [&](NodeId id) {
                                                 return previous(id).parent;
                                               }).ancestor;
        const auto old_common = prior != kNoNode ? path.sharedArrival(prior, retained_arrival(prior).values, previous(prior)) : TimingValues{};
        const auto* prefix = prior != kNoNode && path.sharesTransition(previous(prior).signal) ? &old_common : nullptr;
        const auto retained = path.measure(path.arrivals(path.late, late_retained.values, previous(path.late)),
                                           path.arrivals(path.early, early_retained.values, previous(path.early)), prefix);
        const double ceiling
            = path.connectsSinks() ? limits.group_skew_ceiling_ns[limits.sink_groups[path.late]] : std::max(limits.target_ns, retained.skew_ns);
        const bool checks_skew = path.connectsSinks() && c.environment.checkpoint != Checkpoint::kDelayReduction;
        const auto affected = !limits.slack_reserve.empty() && (dirtied(path.late) || dirtied(path.early));
        const double reserve = affected ? limits.slack_reserve[check] : 0.0;
        const double effective_target = c.environment.padding_skew_bound_ns.value_or(limits.target_ns);
        const double setup_skew_bound = std::max(effective_target, ceiling);
        const bool relax_setup = (c.environment.checkpoint == Checkpoint::kDelayReduction || c.environment.checkpoint == Checkpoint::kSkewBalance)
                                 && path.ordinarySetup() && reserve == 0.0;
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
            slack_floor = BalancedSetupSlackFloor(projected_before.slack_ns, path.slack_at_zero_skew_ns, limits.projected_setup_wns_floor_ns,
                                                  projected_setup_skew_bound);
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
          const double previous_skew = c.environment.independent_routes ? projected_before.skew_ns : retained.skew_ns;
          const double next_skew = c.environment.independent_routes ? projected_after.skew_ns : next.skew_ns;
          const double delta = std::max(0.0, previous_skew - limits.target_ns) - std::max(0.0, next_skew - limits.target_ns);
          if (delta != 0.0) {
            skew_reduction_ns.fetch_add(delta, std::memory_order_relaxed);
          }
        }
        return CheckResult::kPreserved;
      }
      if (!path.connectsSinks()) {
        return next.slack_ns >= std::min(0.0, path.timing.slack_ns) - kTimingEpsilonNs ? CheckResult::kPreserved : CheckResult::kRejected;
      }
      if (!path.timing.preserves(next, limits.target_ns)) {
        return next.slack_ns < std::min(0.0, path.timing.slack_ns) - kTimingEpsilonNs ? CheckResult::kRejected : CheckResult::kSkewCeiling;
      }
      // The fork can only change the result when the measured timing would
      // violate a wide fork's budget.
      if (objective != Objective::kPadding && !path.timing.preservesWithWideFork(next)) {
        const auto bound = wide_clock ? fork_bound(path, late_after, early_after) : 0.0;
        if (!(bound <= limits.target_ns + kTimingEpsilonNs) && !(c.environment.allow_slack_funded_forks && next.coversForkSpread(bound, limits.target_ns))) {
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
      for (auto id = trial->original_size; id < c.nodes.size(); ++id) {
        changed.push_back(id);
      }
      for (const auto id : changed) {
        changes[id] = ArrivalChange::kChanged;
      }
      for (const auto& [id, previous] : trial->saved) {
        const auto& next = c.nodes[id];
        if (next.active && changes[id] != ArrivalChange::kChanged
            && (previous.parent != next.parent || previous.signal.arrival != next.signal.arrival || previous.signal.valid != next.signal.valid)) {
          changed.push_back(id);
          changes[id] = ArrivalChange::kChanged;
        }
      }
      for (const auto id : changed) {
        auto parent = c.nodes[id].parent;
        while (parent != kNoNode && changes[parent] != ArrivalChange::kChanged) {
          parent = c.nodes[parent].parent;
        }
        if (parent == kNoNode) {
          pending.push_back(id);
        }
      }
    }

    const auto verification_start = std::chrono::steady_clock::now();
    ++c.path_work.trials;
    c.path_work.selection += verification_start - selection_start;
    struct VerificationTimer
    {
      std::chrono::steady_clock::duration& elapsed;
      std::chrono::steady_clock::time_point start;
      ~VerificationTimer() { elapsed += std::chrono::steady_clock::now() - start; }
    } verify_timer{c.path_work.verification, verification_start};
    const auto failed = [](CheckResult result) { return result == CheckResult::kRejected || result == CheckResult::kSkewCeiling; };
    const auto publish = [&](std::size_t check, CheckResult result) {
      if (failed(result) && isFinalDownsize(objective)) {
        c.downsize_reason = result == CheckResult::kSkewCeiling                         ? "clock_paths.skew_ceiling"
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

    auto& checked = c.checked;
    auto& epoch = c.check_epoch;
    if (++epoch == 0U) {
      std::ranges::fill(checked, 0U);
      ++epoch;
    }
    if (checked.size() < limits.paths.size()) {
      checked.resize(limits.paths.size());
    }
    const auto workers = c.environment.wrapper ? static_cast<int>(Wrapper::queryParallelWorkerCount()) : 1;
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
      ++c.path_work.checks;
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
      if (trial != nullptr && can_reuse_forks && sizing_cache == nullptr && padding_blocked == nullptr && !c.drifted_clock_paths.empty()) {
        for (const auto check : c.drifted_forks_with_new_ancestors) {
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
          const auto current = c.nodes[id].localWindow();
          const auto previous = trial->originalWindow(id);
          if (current.min == previous.min && current.max == previous.max) {
            return true;
          }
          const auto begin = limits.fork_offsets[id];
          const auto checks = std::span(limits.fork_paths).subspan(begin, limits.fork_offsets[id + 1U] - begin);
          for (const auto check : checks) {
            if (c.drifted_clock_paths.contains(check) && !add_check(check, true)) {
              return false;
            }
          }
          return true;
        };
        if (!std::ranges::all_of(trial->saved, verify_window, &std::pair<NodeId, Branch>::first)
            || !std::ranges::all_of(trial->saved_windows, verify_window, [](const auto& window) { return window.id; })) {
          return false;
        }
      } else {
        for (const auto check : c.drifted_clock_paths) {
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
      const auto& node = c.nodes[id];
      changes[id] = ArrivalChange::kChanged;
      if (trial != nullptr) {
        trial->changed_arrivals.push_back(id);
      }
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
      c.propagate(trial->changed_arrivals, samples);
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
};

}  // namespace

auto ClockTreeModel::preservesClockPaths(Trial* trial, const TimingWindow& clock, Objective objective, std::vector<std::size_t>* newly_drifted,
                                         std::vector<NodeId>* padding_blocked, SizingCache* sizing_cache, bool improves_domain_skew) const -> bool
{
  if (!_clock_paths) {
    return true;
  }
  struct PreserveContext
  {
    const ClockPathIndex& limits;
    const ClockOptEnv& environment;
    const std::vector<Branch>& nodes;
    bool connected_paths;
    const std::vector<bool>& changed_path_arrivals;
    const std::vector<PathArrival>& retained_path_arrivals;
    const std::vector<bool>& fork_path_topology_changed;
    const std::unordered_set<std::size_t>& drifted_clock_paths;
    const std::unordered_set<std::size_t>& drifted_forks_with_new_ancestors;
    const bool& retained_wide_forks_verified;
    std::vector<PathArrival>& samples;
    std::vector<std::uint64_t>& sampled;
    std::uint64_t& sample_epoch;
    std::vector<NodeId>& prefix;
    std::vector<std::uint32_t>& checked;
    std::uint32_t& check_epoch;
    ClockPathWork& path_work;
    std::string_view& downsize_reason;
    std::function<PathArrival(NodeId, PathArrival)> extend;
    std::function<void(std::span<const NodeId>, std::span<PathArrival>)> propagate;
  };
  PreserveContext context{*_clock_paths,
                          *_environment,
                          _nodes,
                          hasConnectedClockPaths(),
                          _changed_path_arrivals,
                          _retained_path_arrivals,
                          _fork_path_topology_changed,
                          _drifted_clock_paths,
                          _drifted_forks_with_new_ancestors,
                          _retained_wide_forks_verified,
                          _path_scratch.arrivals,
                          _path_scratch.sampled,
                          _path_scratch.sample_epoch,
                          _path_scratch.prefix,
                          _path_scratch.checked,
                          _path_scratch.check_epoch,
                          _path_work,
                          _downsize_reason,
                          [this](NodeId id, PathArrival prefix) { return extendPathArrival(id, prefix); },
                          [this](std::span<const NodeId> changed, std::span<PathArrival> samples) { propagatePathArrivals(changed, samples); }};
  return PreserveClockPaths::run(context, trial, clock, objective, newly_drifted, padding_blocked, sizing_cache, improves_domain_skew);
}

}  // namespace icts::optimization
