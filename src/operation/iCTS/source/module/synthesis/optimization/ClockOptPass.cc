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
/** @file ClockOptPass.cc @brief Clock pass orchestration methods. */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClockOptSession.hh"
#include "FastSTALiberty.hh"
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

namespace {

auto eligibleForPass(const ClockEvalState& clock, bool closure) -> bool
{
  const bool legal = clock.violations.total() == 0U;
  return closure ? !legal : legal;
}

auto seedBatchProposals(ClockOptPassState& state, Checkpoint checkpoint, bool closure, std::size_t count, std::vector<ClockOptPassState::Proposal>& proposals,
                        std::vector<bool>& completed) -> void
{
  if (!state.retained.has_value() || !state.facts.has_value()) {
    return;
  }
  auto& retained = state.retained.value();
  for (std::size_t i = 0; i < count; ++i) {
    const auto& current = retained[i];
    if (!eligibleForPass(current, closure)) {
      continue;
    }
    // SkewBalance proposals can be rejected by one timing cone even when the
    // remaining edits reduce clock skew. Capture the edit journal for every
    // balancing proposal so the normal culprit filter can replay a legal
    // subset instead of discarding the whole transaction.
    const bool filter = !closure && (current.sharedBoundary() || checkpoint == Checkpoint::kSkewBalance);
    std::vector<ClockTreeEdit> journal;
    LateSubtreeSearch search;
    state.trial.tryClock(checkpoint, i, 1U, {}, nullptr, ClockOptPassState::TrialScope::kFull, nullptr, false, &search, filter ? &journal : nullptr,
                         &proposals[i]);
    completed[i] = proposals[i].nodes.empty() && current.violations.total() == 0U;
  }
}

auto retryRejectedBatch(ClockOptPassState& state, Checkpoint checkpoint, std::size_t count, bool replaying, bool can_filter,
                        std::vector<ClockOptPassState::Proposal>& proposals, std::vector<bool>& completed, std::vector<bool>& handled,
                        std::vector<bool>& rejected, std::vector<ClockOptPassState::DelayRetry>& pending, std::vector<std::vector<ClockTreeEdit>>& retries,
                        std::vector<std::vector<ClockPathBudget>>& witnesses) -> std::optional<EditCounts>
{
  if (!state.retained.has_value()) {
    return std::nullopt;
  }
  auto& retained = state.retained.value();
  for (std::size_t i = 0; i < count; ++i) {
    if (!rejected[i]) {
      continue;
    }
    const bool screened = !retries[i].empty() || !witnesses[i].empty();
    proposals[i] = {};
    const auto& before = retained[i];
    if (can_filter && screened) {
      if (checkpoint == Checkpoint::kDelayReduction && before.sharedBoundary()) {
        pending[i] = {std::move(retries[i]), std::move(witnesses[i])};
      } else {
        state.trial.tryClock(checkpoint, i, 1U, {}, nullptr, ClockOptPassState::TrialScope::kFull, nullptr, false, nullptr, &retries[i], &proposals[i],
                             &witnesses[i]);
      }
    }
    completed[i] = before.violations.total() == 0U;
    handled[i] = completed[i] && proposals[i].nodes.empty();
  }
  const auto screened = [](const ClockOptPassState::DelayRetry& retry) { return !retry.journal.empty() || !retry.witnesses.empty(); };
  const auto has_proposal = [](const ClockOptPassState::Proposal& proposal) { return !proposal.nodes.empty(); };
  if (replaying || checkpoint != Checkpoint::kDelayReduction || std::ranges::count_if(pending, screened) != 1
      || !std::ranges::any_of(proposals, has_proposal)) {
    return std::nullopt;
  }
  const auto i = static_cast<std::size_t>(std::ranges::find_if(pending, screened) - pending.begin());
  auto retry = std::exchange(pending[i], ClockOptPassState::DelayRetry{});
  const auto joint = state.tryFiltered(checkpoint, i, 1U, {}, nullptr, retry.journal, retry.witnesses, proposals);
  CTSLOG.info(Loc::current(), "Clock joint delay replay: clock=", retained[i].clock_name, ", accepted_edits=", joint.physical);
  if (!joint.physical) {
    return std::nullopt;
  }
  handled = completed;
  for (std::size_t j = 0; j < count; ++j) {
    if (!proposals[j].nodes.empty()) {
      handled[j] = true;
    }
  }
  return joint;
}

auto evaluateBatchProposals(ClockOptPassState& state, Checkpoint checkpoint, std::size_t index, std::size_t count, bool closure, bool can_filter,
                            bool replaying, bool balance, bool setup_safe, const std::vector<ClockEvalState>& next,
                            std::vector<ClockOptPassState::Proposal>& proposals, const std::vector<bool>& checked,
                            std::vector<std::vector<ClockPathBudget>>& witnesses, std::vector<bool>& rejected, std::vector<std::vector<ClockTreeEdit>>& retries,
                            std::size_t& failures) -> bool
{
  if (!state.retained.has_value() || !state.facts.has_value()) {
    return false;
  }
  auto& retained = state.retained.value();
  auto& facts = state.facts.value();
  const double floor = setup_safe ? 0.0 : MeasureClockWns(retained).setup;
  const double batch_effective_target = std::max(facts.environment.target_ns, facts.environment.unit_buffer_delay_ns);
  for (std::size_t i = 0; i < count; ++i) {
    auto& proposal = proposals[i];
    const auto& before = retained[i];
    const auto& after = next[i];
    if (proposal.nodes.empty()) {
      if (!closure && !PreservesClockWindows(before, after, checkpoint, facts.environment.target_ns)) {
        return false;
      }
      if (checked[i]
          && !(closure || before.violations.total() != 0U
                   ? PreservesMaterializedElectrical(before, after)
                   : acceptClock(checkpoint == Checkpoint::kSkewBalance ? Checkpoint::kPolish : checkpoint, before, after, before.area_um2,
                                 facts.environment.target_ns, facts.routing->rc(), 0.0, std::nullopt, nullptr, nullptr, nullptr, batch_effective_target))) {
        return false;
      }
      continue;
    }
    if (!setup_safe) {
      witnesses[i] = state.setup_witnesses(before, after, floor);
    }
    std::vector<std::size_t> failed;
    std::vector<DelayConflict> conflicts;
    const bool accepted
        = acceptClock(checkpoint, before, after, proposal.ceiling, facts.environment.target_ns, facts.routing->rc(), proposal.track_delay,
                      proposal.padding_limit, nullptr, !can_filter || proposal.journal.empty() ? nullptr : &failed, &conflicts, batch_effective_target)
          && witnesses[i].empty();
    if (accepted && (closure || PreservesClockWindows(before, after, checkpoint, facts.environment.target_ns, &conflicts))) {
      continue;
    }
    rejected[i] = true;
    ++failures;
    CTSLOG.info(Loc::current(), "Clock batch rejected scope: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", edits=", proposal.edits.physical,
                ", violations=", after.violations.total(), ", native_drvs=", after.native_violations[0], "/", after.native_violations[1], "/",
                after.native_violations[2], ", projected_drvs=", after.route_cap_violations, "/", after.projected_slew_violations);
    const bool residual = replaying && balance && accepted && !conflicts.empty();
    if (can_filter && !proposal.journal.empty() && (!replaying || !balance || residual)) {
      const auto offered = proposal.journal.size();
      ExcludeRefinementCulprits(proposal.journal, before, after, before.endpoints.latest() + kTimingEpsilonNs, std::numeric_limits<double>::infinity(), false,
                                facts.environment.target_ns, failed, conflicts, supplyTrace(checkpoint, residual));
      if (proposal.journal.size() < offered) {
        CTSLOG.info(Loc::current(), "Clock filtered proposal: clock=", before.clock_name, ", captured=", offered,
                    ", excluded=", offered - proposal.journal.size());
        retries[i] = std::move(proposal.journal);
      }
    }
  }
  return true;
}

auto recoverInvalidBatch(ClockOptPassState& state, Checkpoint checkpoint, std::size_t count, std::vector<bool>& completed, std::vector<bool>& handled,
                         std::vector<ClockOptPassState::Proposal>& proposals, std::vector<ClockOptPassState::Proposal>& culprit_base,
                         std::string& culprit_group, unsigned& culprit_step, unsigned& replay_round, Design& candidate, ClockLayout& projection) -> int
{
  if (!state.retained.has_value() || !state.facts.has_value()) {
    return -1;
  }
  auto& retained = state.retained.value();
  auto& facts = state.facts.value();
  FastStaGateBatch checked = state.batch;
  checked.begin(FastStaGateBatch::Phase::kFinal, state.batch.node_count);
  decltype(facts.path_limits) paths;
  ScopedFastStaContext final_routes;
  captureClockPaths(state.manager, candidate, projection, paths, final_routes, &checked);
  if (checked.valid) {
    return -1;
  }
  const auto& from = std::get<0>(checked.rejected);
  const auto& to = std::get<1>(checked.rejected);
  const auto group = from + "/" + to;
  if (culprit_group != group) {
    culprit_group = group;
    culprit_base = proposals;
    culprit_step = 0U;
  }
  std::vector<std::string> names(count);
  for (std::size_t i = 0; i < count; ++i) {
    if (!culprit_base[i].nodes.empty()) {
      names[i] = retained[i].clock_name;
    }
  }
  const auto order = finalCulpritClocks(names, from, to);
  if (!applyFinalCulpritStep(completed, handled, order, culprit_step)) {
    return 0;
  }
  if (culprit_step) {
    proposals = culprit_base;
    for (const auto i : order) {
      completed[i] = handled[i] = false;
    }
  }
  if (culprit_step == order.size()) {
    for (const auto i : order) {
      proposals[i] = {};
    }
  } else {
    proposals[order[culprit_step]] = {};
  }
  ++culprit_step;
  ++replay_round;
  return 1;
}

auto invalidateStalledNets(const std::unordered_set<std::string>& dirty_nets, const ClockEvalState& state, std::unordered_set<std::string>& stalled_nets)
    -> void
{
  if (stalled_nets.empty() || dirty_nets.empty()) {
    return;
  }
  std::vector<std::pair<Point<int>, double>> edited_sites;
  for (const auto& branch : state.branches) {
    if (!branch.active || !branch.driver() || !dirty_nets.contains(branch.netName())) {
      continue;
    }
    const double radius = branch.driverData().placement ? 20.0 * static_cast<double>(branch.driverData().placement->geometry.height_dbu) : 50000.0;
    edited_sites.emplace_back(branch.driverData().output, radius);
  }
  for (NodeId id = 0; id < state.branches.size(); ++id) {
    const auto& branch = state.branches[id];
    if (!branch.active || !branch.driver() || !stalled_nets.contains(branch.netName())) {
      continue;
    }
    bool wake = dirty_nets.contains(branch.netName());
    if (!wake && branch.parent != kNoNode) {
      const auto& parent = state.branches[branch.parent];
      wake = dirty_nets.contains(parent.netName()) || std::ranges::any_of(parent.driverData().children, [&](NodeId sibling) -> bool {
               return state.branches[sibling].driver() && dirty_nets.contains(state.branches[sibling].netName());
             });
    }
    if (!wake) {
      wake = std::ranges::any_of(branch.driverData().children,
                                 [&](NodeId child) -> bool { return state.branches[child].driver() && dirty_nets.contains(state.branches[child].netName()); });
    }
    if (!wake) {
      const auto output = branch.driverData().output;
      wake = std::ranges::any_of(edited_sites, [&](const auto& site) -> bool { return ManhattanDbu(output, site.first) <= site.second; });
    }
    if (wake) {
      stalled_nets.erase(branch.netName());
    }
  }
}

auto runElectricalRounds(ClockOptPassState& state, Checkpoint checkpoint, std::size_t clock, bool closure, const std::vector<std::size_t>& initial_violations,
                         const std::vector<bool>& handled, EditCounts& edits) -> std::size_t
{
  if (!state.retained.has_value() || !state.facts.has_value()) {
    return 0U;
  }
  auto& retained = state.retained.value();
  auto& facts = state.facts.value();
  constexpr std::size_t max_equal_count_electrical_rounds = 8U;
  std::size_t equal_count_steps = handled[clock] && initial_violations[clock] == retained[clock].violations.total() ? 1U : 0U;
  std::size_t round = handled[clock] ? 2U : 1U;
  std::unordered_set<std::string> stalled_nets;
  ClockOptPassState::TrialScope stalled_scope = ClockOptPassState::TrialScope::kFull;
  for (; !closure || retained[clock].violations.total() != 0U; ++round) {
    const auto& before = retained[clock];
    const auto initial_count = before.violations.total();
    const double before_skew = before.endpoints.skew();
    const bool before_independent = before.independent_routes;
    // Exhausting the incremental budget requires a count drop on
    // the next transaction, including any retry with row movement.
    const bool require_count_drop = closure && equal_count_steps >= std::min(initial_count, max_equal_count_electrical_rounds);
    const bool calibrate = checkpoint == Checkpoint::kDelayReduction && !before.independent_routes && facts.routing->hasPinAccessObstructions();
    std::vector<double> rejected_slack;
    std::vector<NodeId> exposed;
    LateSubtreeSearch search;
    std::vector<ClockTreeEdit> replay;
    const bool filter = !closure && !before.independent_routes && before.has_fixed_subtree_boundary;
    std::vector<ClockPathBudget> witnesses;
    std::unordered_set<std::string> round_stalled;
    std::unordered_set<std::string> round_dirty;
    if (closure && stalled_scope != ClockOptPassState::TrialScope::kFull) {
      stalled_nets.clear();
      stalled_scope = ClockTrialScope::kFull;
    }
    ElectricalStallState full_stall{&stalled_nets, &round_stalled, &round_dirty};
    auto accepted = state.trial.tryClock(checkpoint, clock, round, {}, calibrate ? &rejected_slack : nullptr, ClockOptPassState::TrialScope::kFull,
                                         closure ? &exposed : nullptr, require_count_drop, &search, filter ? &replay : nullptr, nullptr, &witnesses, nullptr,
                                         {}, closure ? &full_stall : nullptr);
    if (closure && accepted.physical > 0U) {
      stalled_nets.merge(round_stalled);
      invalidateStalledNets(round_dirty, retained[clock], stalled_nets);
    }
    if (!exposed.empty()) {
      stalled_nets.clear();
      accepted = state.trial.tryClock(checkpoint, clock, round, {}, nullptr, ClockOptPassState::TrialScope::kFull, &exposed, require_count_drop);
    }
    // Only after the vacancy-only pass stalls, try the same repair
    // with movable row neighbours. Score the complete transaction,
    // including the changed signal-pin locations, before committing.
    if (closure && !accepted.physical && state.placement_cache && state.retained_design->edit_constraints_resolved()) {
      if (stalled_scope != ClockOptPassState::TrialScope::kRowRepair) {
        stalled_nets.clear();
        stalled_scope = ClockOptPassState::TrialScope::kRowRepair;
      }
      round_stalled.clear();
      round_dirty.clear();
      ElectricalStallState row_stall{&stalled_nets, &round_stalled, &round_dirty};
      accepted = state.trial.tryClock(checkpoint, clock, round, {}, nullptr, ClockOptPassState::TrialScope::kRowRepair, nullptr, require_count_drop, nullptr,
                                      nullptr, nullptr, nullptr, {}, std::span<const ClockOptProposal>{}, &row_stall);
      if (accepted.physical > 0U) {
        stalled_nets.merge(round_stalled);
        invalidateStalledNets(round_dirty, retained[clock], stalled_nets);
      }
    }
    // Only after all depth-preserving vacancy and row-neighbor repairs
    // stall with residual materialized DRVs, allow one relief stage on
    // the remaining violating nets when it strictly drops DRV count.
    if (closure && !accepted.physical && retained[clock].violations.total() != 0U) {
      stalled_nets.clear();
      stalled_scope = ClockOptPassState::TrialScope::kDepthRelief;
      accepted = state.trial.tryClock(checkpoint, clock, round, {}, nullptr, ClockOptPassState::TrialScope::kDepthRelief, nullptr, true);
    }
    if (!replay.empty() || !witnesses.empty()) {
      accepted = state.tryFiltered(checkpoint, clock, round, rejected_slack, &search, replay, witnesses);
    } else if (!rejected_slack.empty()) {
      CTSLOG.info(Loc::current(), "Clock delay directed reserve: clock=", before.clock_name, ", max_reserve_ps=", std::ranges::max(rejected_slack) * 1000.0);
      accepted = state.trial.tryClock(checkpoint, clock, round, rejected_slack, nullptr, ClockOptPassState::TrialScope::kFull, nullptr, false, &search);
    }
    edits.physical += accepted.physical;
    edits.sizing += accepted.sizing;
    const double skew_floor = std::max(facts.environment.target_ns, facts.environment.unit_buffer_delay_ns);
    const double pad_trigger = skew_floor + facts.environment.min_stage_delay_ns;
    const bool continue_reanchored_skew = checkpoint == Checkpoint::kSkewBalance && before_independent && accepted.physical != 0U && round < 3U
                                          && retained[clock].endpoints.skew() > pad_trigger + kTimingEpsilonNs
                                          && retained[clock].endpoints.skew() < before_skew - 0.05 * skew_floor;
    if ((!closure && !continue_reanchored_skew) || accepted.physical == 0U) {
      break;
    }
    if (!closure) {
      continue;
    }
    if (retained[clock].violations.total() < initial_count) {
      equal_count_steps = 0U;
    } else {
      ++equal_count_steps;
    }
  }
  return round;
}

auto advanceClock(ClockOptPassState& state, Checkpoint checkpoint, std::size_t clock, const std::vector<std::size_t>& initial_violations,
                  std::vector<bool>& handled, std::vector<ClockOptPassState::DelayRetry>& pending, EditCounts& edits) -> void
{
  if (!state.retained.has_value() || !state.facts.has_value()) {
    return;
  }
  auto& retained = state.retained.value();
  auto& facts = state.facts.value();
  const bool closure = checkpoint == Checkpoint::kElectricalClosure;
  if (closure && initial_violations[clock] == 0U)
    return;
  const bool legal = retained[clock].violations.total() == 0U;
  if (handled[clock] && legal) {
    auto& retry = pending[clock];
    if (!retry.journal.empty() || !retry.witnesses.empty()) {
      const auto accepted = state.tryFiltered(checkpoint, clock, 1U, {}, nullptr, retry.journal, retry.witnesses);
      edits.physical += accepted.physical;
      edits.sizing += accepted.sizing;
    }
    if (closure && retained[clock].independent_routes && facts.routing->hasTrackPromotion()) {
      const auto compacted = state.trial.tryClock(checkpoint, clock, 1U, {}, nullptr, ClockOptPassState::TrialScope::kCompactTrunks);
      edits.physical += compacted.physical;
      edits.sizing += compacted.sizing;
    }
    if (checkpoint == Checkpoint::kPolish && !retained[clock].independent_routes && !state.combine_pin_access(clock)
        && facts.routing->hasPinAccessObstructions()) {
      const auto access = state.refineAccess(checkpoint, clock, 1U);
      edits.physical += access.physical;
      edits.sizing += access.sizing;
    }
    return;
  }
  if (!eligibleForPass(retained[clock], closure)) {
    return;
  }
  const auto round = runElectricalRounds(state, checkpoint, clock, closure, initial_violations, handled, edits);
  // Judge corner clearance on the retained tree. A rejected bulk
  // timing update must not discard otherwise safe pin-access moves.
  if (checkpoint == Checkpoint::kPolish && !retained[clock].independent_routes && !state.combine_pin_access(clock)
      && facts.routing->hasPinAccessObstructions()) {
    const auto access = state.refineAccess(checkpoint, clock, round);
    edits.physical += access.physical;
    edits.sizing += access.sizing;
  }
  if (closure && retained[clock].violations.total() == 0U && retained[clock].independent_routes && facts.routing->hasTrackPromotion()) {
    const auto compacted = state.trial.tryClock(checkpoint, clock, round, {}, nullptr, ClockOptPassState::TrialScope::kCompactTrunks);
    edits.physical += compacted.physical;
    edits.sizing += compacted.sizing;
  }
}

}  // namespace

auto ClockOptPassState::tryFiltered(Checkpoint checkpoint, std::size_t clock, std::size_t round, std::span<const double> reserve, LateSubtreeSearch* search,
                                    std::vector<ClockTreeEdit>& replay, std::vector<ClockPathBudget>& witnesses, std::span<const Proposal> peers) -> EditCounts
{
  bool reduced = false;
  auto result
      = trial.tryClock(checkpoint, clock, round, reserve, nullptr, TrialScope::kFull, nullptr, false, search, &replay, nullptr, &witnesses, &reduced, peers);
  while (reduced) {
    reduced = false;
    result = trial.tryClock(checkpoint, clock, round, reserve, nullptr, TrialScope::kFull, nullptr, false, search, &replay, nullptr, &witnesses,
                            filtersRecovery(checkpoint) ? nullptr : &reduced, peers);
  }
  return result;
}

auto ClockOptPassState::tryBatch(Checkpoint checkpoint, std::vector<bool>& handled, std::vector<DelayRetry>& pending) -> EditCounts
{
  if (!retained.has_value() || !facts.has_value())
    return {};
  auto& retained_states = retained.value();
  auto& facts_state = facts.value();
  const bool closure = checkpoint == Checkpoint::kElectricalClosure;
  const auto count = retained_states.size();
  const auto index = static_cast<unsigned>(checkpoint);
  const auto eligible = [closure](const ClockEvalState& clock) { return eligibleForPass(clock, closure); };
  if (std::ranges::count_if(retained_states, eligible) < 2) {
    return {};
  }
  std::vector<Proposal> proposals(count);
  std::vector<bool> completed(count);
  seedBatchProposals(*this, checkpoint, closure, count, proposals, completed);
  const bool balance = checkpoint == Checkpoint::kSkewBalance;
  unsigned replay_round = 0U;
  std::vector<Proposal> culprit_base;
  std::string culprit_group;
  unsigned culprit_step = 0U;
  for (;;) {
    const bool replaying = replay_round != 0U;
    const bool can_filter = !replaying || balance || (filtersRecovery(checkpoint) && replay_round == 1U);
    const auto active = std::ranges::count_if(proposals, [](const Proposal& p) { return !p.nodes.empty(); });
    if (active == 0) {
      handled = completed;
      return {};
    }
    auto candidate = retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
    auto projection = layout;
    auto balancing = facts_state.balancing_cells;
    std::unordered_set<std::string> edited;
    if (!apply_peers(*candidate, projection, proposals, index, balancing, edited)) {
      return {};
    }
    auto dirty = edited;
    if (!candidate->rebuildClockDAG() || !ClockLayoutProjection::refreshNetGeometry(projection, *candidate, retained_design.get(), &dirty, &edited).ok()
        || !verifyPlacement(*candidate, manager.getWrapper()).valid) {
      CTSLOG.info(Loc::current(), "Clock batch isolated: pass=", kCheckpoints[index], ", reason=placement_or_geometry");
      return {};
    }
    auto loads = routed_loads(retained_states);
    std::vector<bool> checked;
    ScopedFastStaContext routes;
    std::swap(balancing, facts_state.balancing_cells);
    auto next = collect(manager, *candidate, projection, facts_state, routes, retained_context.id(), &dirty, &retained_states, &loads, &checked);
    std::swap(balancing, facts_state.balancing_cells);
    if (!next) {
      return {};
    }
    const bool setup_safe = preserves_setup(checkpoint, *next);
    std::vector<std::vector<ClockPathBudget>> witnesses(count);
    std::vector<bool> rejected(count);
    std::vector<std::vector<ClockTreeEdit>> retries(count);
    std::size_t failures = 0U;
    if (!evaluateBatchProposals(*this, checkpoint, index, count, closure, can_filter, replaying, balance, setup_safe, *next, proposals, checked, witnesses,
                                rejected, retries, failures)) {
      return {};
    }
    CTSLOG.info(Loc::current(), "Clock checkpoint batch: pass=", kCheckpoints[index], ", edited_clocks=", active, ", rejected=", failures,
                ", replay=", replay_round);
    const int culprit = !failures && balance ? recoverInvalidBatch(*this, checkpoint, count, completed, handled, proposals, culprit_base, culprit_group,
                                                                   culprit_step, replay_round, *candidate, projection)
                                             : -1;
    if (culprit == 0) {
      return {};
    }
    if (culprit > 0) {
      continue;
    }
    if (failures != 0U) {
      next.reset();
      routes.reset();
      candidate.reset();
      if (const auto joint
          = retryRejectedBatch(*this, checkpoint, count, replaying, can_filter, proposals, completed, handled, rejected, pending, retries, witnesses)) {
        return *joint;
      }
      ++replay_round;
      continue;
    }
    if (!setup_safe || !preserves_hold(*candidate, projection, routes, nullptr)) {
      return {};
    }
    EditCounts total;
    for (std::size_t i = 0; i < count; ++i) {
      const auto& p = proposals[i];
      if (p.nodes.empty()) {
        continue;
      }
      const auto& before = retained_states[i];
      const auto& after = (*next)[i];
      record_area(checkpoint, i, before, after);
      if (checkpoint == Checkpoint::kDelayReduction) {
        coupling_committed[i] = p.coupled;
      }
      if (closure) {
        CTSLOG.info(Loc::current(), "Materialized DRV repair: round=1, before=", before.violations.total(), ", after=", after.violations.total(),
                    ", edits=", p.edits.physical, ", retained=1");
      }
      CTSLOG.info(Loc::current(), "Clock checkpoint transaction: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", edits=", p.edits.physical,
                  ", accepted=1, batched=1");
      completed[i] = true;
      clock_optimized[i] = true;
      total.physical += p.edits.physical;
      total.sizing += p.edits.sizing;
    }
    handled = completed;
    facts_state.balancing_cells = std::move(balancing);
    retained_design = std::move(candidate);
    layout = std::move(projection);
    retained = std::move(next);
    retained_context = std::move(routes);
    return total;
  }
}

auto ClockOptPassState::refineAccess(Checkpoint checkpoint, std::size_t clock, std::size_t round) -> EditCounts
{
  std::vector<ClockTreeEdit> replay;
  auto edits = trial.tryClock(checkpoint, clock, round, {}, nullptr, TrialScope::kPinAccess, nullptr, false, nullptr, &replay);
  if (!replay.empty()) {
    bool reduced = false;
    edits = trial.tryClock(checkpoint, clock, round, {}, nullptr, TrialScope::kPinAccess, nullptr, false, nullptr, &replay, nullptr, nullptr, &reduced);
    if (reduced) {
      edits = trial.tryClock(checkpoint, clock, round, {}, nullptr, TrialScope::kPinAccess, nullptr, false, nullptr, &replay);
    }
  }
  return edits;
}

auto ClockOptPassState::advance(Checkpoint checkpoint) -> EditCounts
{
  if (!retained.has_value() || !facts.has_value()) {
    return {};
  }
  auto& retained_states = retained.value();
  auto& facts_state = facts.value();
  const auto start_wns = checkpoint == Checkpoint::kDelayReduction ? MeasureClockWns(retained_states) : ClockWns{};
  if (checkpoint == Checkpoint::kDelayReduction) {
    for (const auto& state : retained_states) {
      const auto& limits = facts_state.path_limits;
      const auto source = std::ranges::find_if(limits, [&](const auto& entry) { return entry.first.first == state.clock_name; });
      if (source == limits.end() || source->second.checks.size() != state.clock_paths.size()) {
        continue;
      }
      const ClockPathBudget* worst = nullptr;
      for (const auto& path : state.clock_paths) {
        if (path.kind == FastStaTimingCheckKind::kSetup && path.late != kNoNode && (!worst || path.timing.slack_ns < worst->timing.slack_ns)) {
          worst = &path;
        }
      }
      if (worst) {
        const auto& check = source->second.checks[worst - state.clock_paths.data()];
        CTSLOG.info(Loc::current(), "Clock delay setup bound: clock=", state.clock_name, ", launch=", source->second.pins[check.late_pin],
                    ", capture=", source->second.pins[check.early_pin],
                    ", slack_at_zero_skew_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), worst->slack_at_zero_skew_ns,
                    ", slack_ns=", worst->timing.slack_ns);
      }
    }
  }
  Monitor monitor;
  std::vector<bool> handled(retained_states.size());
  std::vector<std::size_t> initial_violations;
  for (const auto& state : retained_states) {
    initial_violations.push_back(state.violations.total());
  }
  std::vector<DelayRetry> pending(retained_states.size());
  auto edits = tryBatch(checkpoint, handled, pending);
  for (std::size_t clock = 0; clock < retained_states.size(); ++clock) {
    advanceClock(*this, checkpoint, clock, initial_violations, handled, pending, edits);
  }
  if (checkpoint == Checkpoint::kDelayReduction) {
    const auto after = MeasureClockWns(retained_states);
    CTSLOG.info(Loc::current(), "Clock delay WNS retained: setup_wns_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), start_wns.setup,
                ", setup_wns_after_ns=", after.setup, ", hold_wns_before_ns=", start_wns.hold, ", hold_wns_after_ns=", after.hold,
                ", gate_checks=", gate_checks.size());
  }
  accepted_edits.physical += edits.physical;
  accepted_edits.sizing += edits.sizing;
  report(*retained_design, retained_states, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), edits.physical, true);
  return edits;
}

}  // namespace icts::optimization
