// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockOptTrialSteps.cc @brief Clock trial transaction steps. */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

#include "ClockOptSession.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"

namespace icts::optimization {
namespace {

auto requireRetained(std::optional<std::vector<ClockEvalState>>& value) -> std::vector<ClockEvalState>&
{
  if (!value.has_value()) {
    throw std::logic_error("clock trial retained state is unavailable");
  }
  return value.value();
}

auto requireFacts(std::optional<ClockOptContext>& value) -> ClockOptContext&
{
  if (!value.has_value()) {
    throw std::logic_error("clock trial facts are unavailable");
  }
  return value.value();
}

struct TrialTransaction
{
  ClockOptTrialState& state;
  Checkpoint checkpoint;
  std::size_t clock;
  std::size_t repair_round;
  std::span<const double> slack_reserve;
  std::vector<double>* rejected_slack;
  ClockTrialScope scope;
  std::vector<NodeId>* exposed;
  bool require_count_drop;
  LateSubtreeSearch* search;
  std::vector<ClockTreeEdit>* replay;
  ClockOptProposal* staged;
  std::vector<ClockPathBudget>* witnesses;
  bool* reduced;
  std::span<const ClockOptProposal> peers;
  ElectricalStallState* stall;
  const ClockEvalState& before;
  std::optional<StageTimingModel> clock_timing;
  ClockOptEnv environment;
  std::vector<LocalLegalization::CellPlacement> foreign;
  std::optional<ClockRowRepair> row_repair;
  std::optional<ClockTreeModel> proposed;
  double area_ceiling = 0.0;
  std::pair<std::size_t, std::size_t> coupling_range{};
  bool coupled = false;
  bool replaying = false;
  bool timing_replay = false;
  bool retain_replay = false;
  std::vector<ClockTreeEdit> captured;
  std::unique_ptr<Design> clone;
  ClockLayout cloned_layout;
  std::unordered_set<std::string> dirty;
  std::unordered_set<std::string> edited;
  std::vector<bool> rechecked;
  ScopedFastStaContext next_context;
  std::optional<std::vector<ClockEvalState>> next;
  EditCounts edits;
  std::vector<std::size_t> failed_checks;
  std::vector<DelayConflict> conflicts;
  bool keep = false;
  bool residual = false;
  std::vector<ClockTreeEdit> reapplied;
  std::optional<ClockLayoutJournal> layout_undo;
  std::optional<ClockPlacementJournal> placement_undo;
  std::optional<ClockLayoutJournal> repair_layout_undo;
  std::optional<ClockPlacementJournal> repair_undo;
  std::optional<std::unordered_set<std::string>> previous_balancing;

  TrialTransaction(ClockOptTrialState& value, Checkpoint pass, std::size_t index, std::size_t round, std::span<const double> reserve,
                   std::vector<double>* rejected, ClockTrialScope trial_scope, std::vector<NodeId>* visible, bool count_drop, LateSubtreeSearch* late_search,
                   std::vector<ClockTreeEdit>* journal, ClockOptProposal* proposal, std::vector<ClockPathBudget>* path_witnesses, bool* was_reduced,
                   std::span<const ClockOptProposal> proposals, ElectricalStallState* stalled)
      : state(value),
        checkpoint(pass),
        clock(index),
        repair_round(round),
        slack_reserve(reserve),
        rejected_slack(rejected),
        scope(trial_scope),
        exposed(visible),
        require_count_drop(count_drop),
        search(late_search),
        replay(journal),
        staged(proposal),
        witnesses(path_witnesses),
        reduced(was_reduced),
        peers(proposals),
        stall(stalled),
        before(requireRetained(state.retained)[index]),
        environment(makeClockEnvironment(requireFacts(state.facts), before, clock_timing, checkpoint == Checkpoint::kPowerAreaRecovery))
  {
  }

  auto configureSkewLimits(double padding_bound) -> void
  {
    if (checkpoint == Checkpoint::kSkewBalance && !environment.independent_routes && environment.routing->hasPinAccessObstructions()
        && std::ranges::any_of(before.branches, [](const Branch& branch) { return !branch.generated && (branch.clock_gate || branch.mux_output); })) {
      environment.padding_depth_limit = before.endpoints.generated_depth + 1U;
      return;
    }
    if (checkpoint == Checkpoint::kSkewBalance && environment.independent_routes
        && before.endpoints.skew() > padding_bound + environment.min_stage_delay_ns + kTimingEpsilonNs) {
      if (!state.skew_depth_limit[clock]) {
        const double stage_step = std::max({environment.unit_buffer_delay_ns, environment.min_stage_delay_ns, kTimingEpsilonNs});
        const auto extra_tiers = std::clamp<std::size_t>(static_cast<std::size_t>(std::ceil((before.endpoints.skew() - padding_bound) / stage_step)), 1U, 6U);
        state.skew_depth_limit[clock] = before.endpoints.generated_depth + extra_tiers;
      }
      environment.padding_depth_limit = state.skew_depth_limit[clock];
    }
  }

  auto skewAreaCeiling(double area_ceiling, double padding_bound) -> double
  {
    auto& skew_limit = state.skew_area_limit[clock];
    if (!skew_limit) {
      const double anchor = state.cp2_area[clock];
      const double grant = before.endpoints.skew() > padding_bound + environment.min_stage_delay_ns + kTimingEpsilonNs ? 0.05 * anchor : 0.0;
      const double allowance = std::max(grant, area_ceiling - before.area_um2);
      const auto minimum = std::ranges::find_if(environment.masters, [](const auto& master) { return master.liberty.timing_arc.positive_unate; });
      const double absolute = std::min(PaddingCeiling(anchor, minimum == environment.masters.end() ? 0.0 : minimum->liberty.area_um2),
                                       std::max(anchor + allowance, state.delay_area_limit[clock]));
      skew_limit = environment.independent_routes ? std::min(absolute, area_ceiling) : absolute;
    }
    return skew_limit.value();
  }

  auto setup() -> bool
  {
    if (!state.retained.has_value() || !state.facts.has_value()) {
      return false;
    }
    auto& retained_states = state.retained.value();
    auto& facts = state.facts.value();
    const bool compact_repaired_trunks = scope == ClockTrialScope::kCompactTrunks;
    std::vector<LocalLegalization::CellPlacement> foreign_cells;
    for (std::size_t other = 0; other < retained_states.size(); ++other) {
      if (other == clock)
        continue;
      const auto& nodes = !peers.empty() && !peers[other].nodes.empty() ? peers[other].nodes : retained_states[other].branches;
      for (const auto& branch : nodes) {
        if (branch.active && branch.generated && branch.driverData().placement)
          foreign_cells.push_back(*branch.driverData().placement);
      }
    }
    if (!foreign_cells.empty())
      environment.placement = LocalLegalization::reserveCellPlacements(environment.placement, foreign_cells);
    if (scope == ClockTrialScope::kRowRepair || scope == ClockTrialScope::kDepthRelief) {
      row_repair.emplace(*state.retained_design, state.manager.getWrapper(), foreign_cells);
      environment.row_repair = &row_repair.value();
    }
    environment.checkpoint = checkpoint;
    environment.preserve_closure_depth = checkpoint == Checkpoint::kElectricalClosure && scope != ClockTrialScope::kDepthRelief;
    environment.compact_repaired_trunks = compact_repaired_trunks || (checkpoint == Checkpoint::kPolish && state.needs_trunk_reclamation[clock]);
    const double padding_bound = std::max(environment.target_ns, environment.unit_buffer_delay_ns);
    environment.padding_skew_bound_ns = padding_bound;
    configureSkewLimits(padding_bound);
    area_ceiling = areaCeiling(checkpoint, before, environment, state.recovered_area[clock]);
    if (checkpoint == Checkpoint::kDelayReduction) {
      if (state.delay_area_limit[clock] == 0.0)
        state.delay_area_limit[clock] = area_ceiling;
      area_ceiling = state.delay_area_limit[clock];
    }
    if (checkpoint == Checkpoint::kSkewBalance)
      area_ceiling = skewAreaCeiling(area_ceiling, padding_bound);
    proposed.emplace(environment, before.branches, area_ceiling);
    auto& tree = proposed.value();
    if (checkpoint == Checkpoint::kDelayReduction)
      state.hidden_minimum[clock] = tree.protectConnectedDelay(before);
    if (checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kPolish)
      tree.protectConnectedDelay(before);
    if (checkpoint != Checkpoint::kElectricalClosure && !(checkpoint == Checkpoint::kDelayReduction && before.sharedBoundary())) {
      tree.protectClockPaths(before.clock_paths, facts.environment.target_ns, slack_reserve);
    } else if (witnesses && !witnesses->empty()) {
      tree.protectClockPaths(*witnesses, facts.environment.target_ns);
    }
    if (state.track_sizing_edits)
      tree.trackSizingEdits();
    return true;
  }

  auto buildProposal() -> bool
  {
    if (!proposed.has_value() || !state.facts.has_value()) {
      return false;
    }
    auto& tree = proposed.value();
    auto& facts = state.facts.value();

    replaying = replay && !replay->empty();
    timing_replay = replaying && (checkpoint == Checkpoint::kDelayReduction || checkpoint == Checkpoint::kSkewBalance);
    retain_replay = replaying && (timing_replay || filtersRecovery(checkpoint)) && (staged || reduced);
    if (replaying) {
      const auto baseline = tree.window();
      for (const auto& edit : *replay) {
        if (edit.target >= before.branches.size() || (edit.keeper != kNoNode && edit.keeper >= before.branches.size())
            || std::ranges::any_of(edit.direct_nodes, [&](auto id) { return id >= before.branches.size(); }))
          continue;
        if (tree.replayEdit(edit, &baseline)) {
          coupled |= edit.coupling_recovery;
          if (retain_replay)
            reapplied.push_back(edit);
        }
      }
      CTSLOG.info(Loc::current(), "Clock filtered replay: clock=", before.clock_name, ", offered=", replay->size(), ", replayed=", tree.edits());
    } else if (scope == ClockTrialScope::kPinAccess) {
      if (replay)
        tree.captureEdits();
      RefineClockPinAccess(tree);
    } else {
      if (replay)
        tree.captureEdits();
      runCheckpoint(checkpoint, tree, before, area_ceiling, search, state.combine_pin_access(clock), state.coupling_committed[clock], coupling_range, stall);
      coupled = coupling_range.second > coupling_range.first;
      if (exposed && !exposed->empty())
        RepairClockDrv(tree, *exposed);
    }
    const auto index = static_cast<unsigned>(checkpoint);
    const auto& path_work = tree.clockPathWork();
    CTSLOG.info(Loc::current(), "Clock checkpoint model: checkpoint=", index + 1U, ", clock=", before.clock_name, ", trials=", path_work.trials,
                ", selected_checks=", path_work.checks, ", verification_s=", std::chrono::duration<double>(path_work.verification).count());
    if (path_work.late_trials || path_work.directed_repairs) {
      CTSLOG.info(Loc::current(), "Clock late subtree summary: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", trials=", path_work.late_trials,
                  ", accepted=", path_work.late_accepted, ", rejected_paths=", path_work.late_paths, ", rejected_cap=", path_work.late_cap,
                  ", rejected_slew=", path_work.late_slew, ", pruned=", path_work.late_pruned, ", directed_repairs=", path_work.directed_repairs);
    }
    if (!tree.changed())
      return false;
    if (checkpoint == Checkpoint::kSkewBalance && !before.independent_routes && tree.hasConnectedClockPaths()) {
      const auto prior = clockComponents(before);
      const auto proposed_groups = clockComponents(before, nullptr, tree.nodes());
      const auto a = largestGroup(prior.groups);
      const auto b = largestGroup(proposed_groups.groups);
      if (a != prior.groups.end() && b != proposed_groups.groups.end() && a->first_leaf == b->first_leaf && a->arrivals.endpoints == b->arrivals.endpoints
          && riseSpan(b->arrivals) >= riseSpan(a->arrivals) - kTimingEpsilonNs && !tree.hasDirectedSkewProgress(before)) {
        CTSLOG.info(Loc::current(), "Clock skew proposal unchanged: clock=", before.clock_name, ", dropped_edits=", tree.edits(),
                    ", before_ns=", riseSpan(a->arrivals), ", after_ns=", riseSpan(b->arrivals));
        return false;
      }
    }
    captured = retain_replay ? std::move(reapplied) : tree.takeCapturedEdits();
    if (retain_replay && captured.size() != tree.edits())
      captured.clear();
    if (replay && !replaying) {
      CTSLOG.info(Loc::current(), "Clock proposal journal: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", captured=", captured.size(),
                  ", edits=", tree.edits());
      if (captured.size() != tree.edits()) {
        CTSLOG.warn(Loc::current(), "Clock incomplete journal: clock=", before.clock_name, ", captured=", captured.size(), ", edits=", tree.edits());
        captured.clear();
      }
    }
    if (!captured.empty()) {
      for (auto i = coupling_range.first; i < coupling_range.second; ++i)
        captured[i].coupling_recovery = true;
    }
    if (staged) {
      staged->coupled = coupled;
      const auto& rc = facts.routing->rc();
      staged->edits = {tree.edits(), state.track_sizing_edits ? tree.sizingEdits() : 0U};
      staged->ceiling = area_ceiling;
      staged->padding_limit = environment.padding_depth_limit;
      staged->track_delay
          = environment.timing && rc.dbu_per_um > 0 ? environment.timing->bufferedDelayPerUm() * facts.routing->minimumRoutePitchDbu() / rc.dbu_per_um : 0.0;
      staged->topology = tree.hasTopologyEdits();
      staged->journal = std::move(captured);
      staged->nodes = std::move(tree).takeNodes();
      return true;
    }
    return true;
  }

  auto applyPhysical() -> bool
  {
    if (!proposed.has_value() || !state.retained.has_value() || !state.facts.has_value()) {
      return false;
    }
    auto& tree = proposed.value();
    auto& retained_states = state.retained.value();
    auto& facts = state.facts.value();

    const bool changes_objects
        = tree.hasTopologyEdits() && std::ranges::any_of(tree.nodes(), [](const Branch& branch) { return branch.new_buffer ? branch.active : !branch.active; });
    if (changes_objects || !peers.empty())
      clone = state.retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
    auto& candidate = clone ? *clone : *state.retained_design;
    if (clone)
      cloned_layout = state.layout;
    auto& projection = clone ? cloned_layout : state.layout;
    placement_undo.emplace();
    layout_undo.emplace();
    auto& placement_undo_value = placement_undo.value();
    auto& layout_undo_value = layout_undo.value();
    auto balancing = facts.balancing_cells;
    if (!ApplyClockTreeEdits(candidate, projection, clock, static_cast<unsigned>(checkpoint), tree, balancing, clone ? nullptr : &placement_undo_value, &edited,
                             clone ? nullptr : &layout_undo_value)
        || (!peers.empty() && (edited.empty() || !state.apply_peers(candidate, projection, peers, static_cast<unsigned>(checkpoint), balancing, edited)))
        || !(clone ? candidate.rebuildClockDAG() : placement_undo_value.rebuild(candidate))) {
      CTSLOG.warn(Loc::current(), "Unified optimization rejected physical edit batch: pass=", kCheckpoints[static_cast<unsigned>(checkpoint)],
                  ", clock=", before.clock_name);
      return false;
    }
    if (edited.empty() && !changes_objects && !row_repair)
      return false;
    if (row_repair) {
      std::vector<LocalLegalization::CellPlacement> generated;
      for (const auto& node : tree.nodes())
        if (node.active && node.generated && node.driverData().placement)
          generated.push_back(*node.driverData().placement);
      if (!row_repair->stage(candidate, generated)) {
        CTSLOG.info(Loc::current(), "Clock repair rejected conflicting row reservations: clock=", before.clock_name);
        return false;
      }
    }
    edits = {tree.edits(), state.track_sizing_edits ? tree.sizingEdits() : 0U};
    proposed.reset();
    dirty = edited;
    if (!ClockLayoutProjection::refreshNetGeometry(projection, candidate, clone ? state.retained_design.get() : nullptr, &dirty, &edited,
                                                   clone ? nullptr : &layout_undo_value)
             .ok()
        || !verifyPlacement(candidate, state.manager.getWrapper()).valid)
      return false;
    previous_balancing = std::exchange(facts.balancing_cells, std::move(balancing));
    auto retained_loads = state.routed_loads(retained_states);
    next = collect(state.manager, candidate, projection, facts, next_context, state.retained_context.id(), &dirty, &retained_states, &retained_loads,
                   &rechecked);
    return true;
  }

  auto runCleanup() -> void
  {
    if (!state.retained.has_value() || !state.facts.has_value()) {
      return;
    }
    auto& retained_states = state.retained.value();
    auto& facts = state.facts.value();
    const bool cleanup = checkpoint == Checkpoint::kDelayReduction || checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kPolish;
    const bool filterable = replay && !timing_replay && !captured.empty();
    if (!cleanup || filterable || edits.physical <= 1U || !next || before.violations.total() != 0U)
      return;
    auto& next_states = next.value();
    if (next_states[clock].violations.total() == 0U || before.clock_paths.size() != next_states[clock].clock_paths.size())
      return;
    const auto& measured = next_states[clock];
    std::vector<NodeId> targets;
    for (const auto id : measured.violations.violating_nodes) {
      for (auto driver = id; driver != kNoNode; driver = measured.branches[driver].parent) {
        const auto& branch = measured.branches[driver];
        if (branch.driver() && dirty.contains(branch.netName())) {
          targets.push_back(id);
          break;
        }
      }
    }
    if (targets.empty())
      return;
    std::optional<StageTimingModel> repair_timing;
    auto repair_environment = makeClockEnvironment(facts, measured, repair_timing);
    repair_environment.checkpoint = Checkpoint::kElectricalClosure;
    repair_environment.preserve_closure_depth = true;
    repair_environment.placement = environment.placement;
    ClockTreeModel repair(repair_environment, measured.branches, areaCeiling(checkpoint, before, environment, state.recovered_area[clock]));
    if (checkpoint == Checkpoint::kDelayReduction && before.sharedBoundary()) {
      const auto floor = MeasureClockWns(retained_states);
      const auto current = MeasureClockWns(next_states);
      std::vector<ClockPathBudget> active;
      std::vector<ClockPathBudget> baseline;
      for (std::size_t i = 0; i < measured.clock_paths.size(); ++i) {
        const auto& path = measured.clock_paths[i];
        const auto& original = before.clock_paths[i];
        const bool hold = path.kind == FastStaTimingCheckKind::kHold;
        if (path.late != kNoNode && original.late != kNoNode
            && (original.timing.slack_ns <= (hold ? floor.hold : floor.setup) + kTimingEpsilonNs
                || path.timing.slack_ns <= (hold ? current.hold : current.setup) + kTimingEpsilonNs)) {
          active.push_back(path);
          baseline.push_back(original);
        }
      }
      repair.protectClockPaths(active, facts.environment.target_ns, {}, baseline);
      CTSLOG.info(Loc::current(), "Clock cleanup WNS witnesses: clock=", before.clock_name, ", checks=", active.size());
    } else {
      repair.protectClockPaths(measured.clock_paths, facts.environment.target_ns, {}, before.clock_paths);
    }
    RepairClockDrv(repair, targets, true);
    const auto failures = measured.violations.total();
    if (repair.changed()) {
      auto& candidate = clone ? *clone : *state.retained_design;
      auto& projection = clone ? cloned_layout : state.layout;
      std::unordered_set<std::string> repaired_nets;
      std::unordered_set<std::string> repair_dirty;
      repair_undo.emplace();
      repair_layout_undo.emplace();
      auto& repair_undo_value = repair_undo.value();
      auto& repair_layout_undo_value = repair_layout_undo.value();
      if (!ApplyClockTreeEdits(candidate, projection, clock, static_cast<unsigned>(checkpoint), repair, facts.balancing_cells,
                               clone ? nullptr : &repair_undo_value, &repaired_nets, clone ? nullptr : &repair_layout_undo_value)
          || !(clone ? candidate.rebuildClockDAG() : repair_undo_value.rebuild(candidate))
          || !ClockLayoutProjection::refreshNetGeometry(projection, candidate, nullptr, &repair_dirty, &repaired_nets,
                                                        clone ? nullptr : &repair_layout_undo_value)
                  .ok()
          || !verifyPlacement(candidate, state.manager.getWrapper()).valid) {
        if (previous_balancing)
          facts.balancing_cells = std::move(previous_balancing.value());
        next.reset();
        return;
      }
      repair_dirty.insert(repaired_nets.begin(), repaired_nets.end());
      if (!repair_dirty.empty()) {
        edits.physical += repair.edits();
        if (state.track_sizing_edits)
          edits.sizing += repair.sizingEdits();
        dirty.insert(repair_dirty.begin(), repair_dirty.end());
        auto retained_loads = state.routed_loads(retained_states);
        next = collect(state.manager, candidate, projection, facts, next_context, state.retained_context.id(), &dirty, &retained_states, &retained_loads,
                       &rechecked);
      }
    }
    CTSLOG.info(Loc::current(), "Clock checkpoint electrical cleanup: clock=", before.clock_name, ", pass=", kCheckpoints[static_cast<unsigned>(checkpoint)],
                ", targets=", targets.size(), ", edits=", repair.edits(), ", before=", failures, ", measured=", next.has_value(),
                ", after=", next ? next.value()[clock].violations.total() : failures);
  }

  auto checkPeers(const ClockRouteSegmentRc& rc, double track_delay_ns) -> void
  {
    if (!keep || !next.has_value() || !state.retained.has_value() || !state.facts.has_value()) {
      return;
    }
    auto& next_states = next.value();
    auto& retained_states = state.retained.value();
    auto& facts = state.facts.value();
    if (!keep)
      return;
    for (std::size_t other = 0; other < next_states.size(); ++other) {
      if (!peers.empty() && !peers[other].nodes.empty()) {
        const auto& peer = peers[other];
        keep = keep
               && acceptClock(checkpoint, retained_states[other], next_states[other], peer.ceiling, facts.environment.target_ns, rc, peer.track_delay,
                              peer.padding_limit, nullptr, nullptr, nullptr, environment.padding_skew_bound_ns.value_or(environment.target_ns));
      } else if (other != clock && rechecked[other]) {
        const auto& previous = retained_states[other];
        const auto& after = next_states[other];
        keep = keep
               && (checkpoint == Checkpoint::kElectricalClosure || previous.violations.total() != 0U
                       ? PreservesMaterializedElectrical(previous, after)
                       : acceptClock(checkpoint == Checkpoint::kSkewBalance ? Checkpoint::kPolish : checkpoint, previous, after, previous.area_um2,
                                     facts.environment.target_ns, rc, track_delay_ns, std::nullopt, nullptr, nullptr, nullptr,
                                     environment.padding_skew_bound_ns.value_or(environment.target_ns)));
      }
    }
  }

  auto evaluate() -> bool
  {
    if (!next.has_value() || !state.retained.has_value() || !state.facts.has_value()) {
      return false;
    }
    auto& next_states = next.value();
    auto& retained_states = state.retained.value();
    auto& facts = state.facts.value();
    if (!next)
      return false;
    const auto& rc = facts.routing->rc();
    const double track_delay_ns
        = environment.timing && rc.dbu_per_um > 0 ? environment.timing->bufferedDelayPerUm() * facts.routing->minimumRoutePitchDbu() / rc.dbu_per_um : 0.0;
    const bool filterable = replay && !timing_replay && !captured.empty();
    keep = (!require_count_drop || next_states[clock].violations.total() < before.violations.total())
           && acceptClock(checkpoint, before, next_states[clock], area_ceiling, facts.environment.target_ns, rc, track_delay_ns,
                          environment.padding_depth_limit, rejected_slack, filterable ? &failed_checks : nullptr, &conflicts,
                          environment.padding_skew_bound_ns.value_or(environment.target_ns), scope == ClockTrialScope::kDepthRelief);
    if (!state.preserves_setup(checkpoint, next_states)) {
      if (witnesses && witnesses->empty())
        *witnesses = state.setup_witnesses(before, next_states[clock], MeasureClockWns(retained_states).setup);
      keep = false;
    }
    if (keep && checkpoint >= Checkpoint::kDelayReduction) {
      for (std::size_t i = 0; keep && i < next_states.size(); ++i) {
        keep = PreservesClockWindows(retained_states[i], next_states[i], checkpoint, environment.target_ns, i == clock ? &conflicts : nullptr);
        residual = timing_replay && !keep && i == clock && !conflicts.empty();
      }
    }
    if (keep && scope == ClockTrialScope::kCompactTrunks) {
      const auto& compacted = next_states[clock];
      keep = compacted.endpoints.generated_depth == before.endpoints.generated_depth && compacted.late_rise_sinks == before.late_rise_sinks
             && compacted.late_rise_sum_ns <= before.late_rise_sum_ns + static_cast<double>(before.late_rise_sinks) * kTimingEpsilonNs
             && compacted.endpoints.latest() <= before.endpoints.latest() + kTimingEpsilonNs;
    }
    checkPeers(rc, track_delay_ns);
    if (keep && !state.preserves_hold(clone ? *clone : *state.retained_design, clone ? cloned_layout : state.layout, next_context, nullptr)) {
      CTSLOG.info(Loc::current(), "Clock checkpoint gate check rejected: pass=", kCheckpoints[static_cast<unsigned>(checkpoint)],
                  ", clock=", before.clock_name);
      keep = false;
    }
    return keep;
  }

  auto handleRejected() -> EditCounts
  {
    if (!state.facts.has_value()) {
      return {};
    }
    auto& facts = state.facts.value();
    if (checkpoint == Checkpoint::kElectricalClosure && next) {
      const auto& measured = next.value()[clock];
      if (!keep && exposed && exposed->empty() && measured.violations.cap < before.violations.cap && measured.violations.slew > before.violations.slew) {
        std::set<std::string> nets;
        for (const auto& diagnostic : measured.violations.diagnostics) {
          if (diagnostic.kind == "slew" || diagnostic.kind == "projected_slew")
            nets.emplace(diagnostic.net);
        }
        for (const auto id : before.violations.violating_nodes) {
          if (nets.contains(std::string{before.branches[id].netName()}))
            exposed->push_back(id);
        }
      }
    }
    if (next && !keep && checkpoint != Checkpoint::kElectricalClosure) {
      const auto& after = next.value()[clock];
      CTSLOG.info(Loc::current(), "Clock checkpoint measurement rejected: pass=", kCheckpoints[static_cast<unsigned>(checkpoint)],
                  ", clock=", before.clock_name, ", native_drvs=", after.native_violations[0], "/", after.native_violations[1], "/", after.native_violations[2],
                  ", projected_drvs=", after.route_cap_violations, "/", after.projected_slew_violations, ", depth_before=", before.endpoints.generated_depth,
                  ", depth_after=", after.endpoints.generated_depth, ", latest_before_ns=", before.endpoints.latest(),
                  ", latest_after_ns=", after.endpoints.latest(), ", area_ceiling_um2=", area_ceiling, ", area_after_um2=", after.area_um2);
    }
    const bool filterable = replay && !timing_replay && !captured.empty();
    if (next && (filterable || (residual && captured.size() == edits.physical))) {
      const auto offered = captured.size();
      ExcludeRefinementCulprits(captured, before, next.value()[clock], before.endpoints.latest() + kTimingEpsilonNs, std::numeric_limits<double>::infinity(),
                                false, facts.environment.target_ns, failed_checks, conflicts, supplyTrace(checkpoint, residual));
      if (captured.size() < offered) {
        CTSLOG.info(Loc::current(), "Clock filtered proposal: clock=", before.clock_name, ", captured=", offered, ", excluded=", offered - captured.size());
        if (reduced != nullptr)
          *reduced = !captured.empty();
        if (replay != nullptr)
          *replay = std::move(captured);
      }
    }
    if (previous_balancing)
      facts.balancing_cells = std::move(previous_balancing.value());
    return {};
  }

  auto commit() -> EditCounts
  {
    if (!next.has_value() || !state.retained.has_value() || !state.facts.has_value()) {
      return {};
    }
    auto& next_states = next.value();
    auto& retained_states = state.retained.value();
    auto& facts = state.facts.value();
    if (stall && stall->dirty_nets)
      *stall->dirty_nets = dirty;
    if (row_repair) {
      row_repair.value().commit(*state.placement_cache);
      facts.environment.placement = state.placement_cache->preparedOccupied(state.manager.getWrapper());
    }
    if (repair_undo.has_value())
      repair_undo.value().commit();
    if (repair_layout_undo.has_value())
      repair_layout_undo.value().commit();
    if (placement_undo.has_value())
      placement_undo.value().commit();
    if (layout_undo.has_value())
      layout_undo.value().commit();
    if (clone) {
      state.retained_design = std::move(clone);
      state.layout = std::move(cloned_layout);
    }
    state.record_area(checkpoint, clock, before, next_states[clock]);
    if (checkpoint == Checkpoint::kDelayReduction) {
      state.coupling_committed[clock] = coupled;
      for (std::size_t i = 0; i < peers.size(); ++i) {
        const auto& peer = peers[i];
        if (peer.nodes.empty())
          continue;
        state.record_area(checkpoint, i, retained_states[i], next_states[i]);
        state.clock_optimized[i] = true;
        state.coupling_committed[i] = peer.coupled;
        edits.physical += peer.edits.physical;
        edits.sizing += peer.edits.sizing;
      }
    }
    state.retained = std::move(next);
    state.retained_context = std::move(next_context);
    state.clock_optimized[clock] = true;
    return edits;
  }

  auto run() -> EditCounts
  {
    if (!setup() || !buildProposal() || !applyPhysical())
      return {};
    runCleanup();
    const bool keep = evaluate();
    if (checkpoint == Checkpoint::kElectricalClosure && next) {
      const auto& measured = next.value()[clock];
      CTSLOG.info(Loc::current(), "Materialized DRV repair: round=", repair_round, ", before=", before.violations.total(),
                  ", after=", measured.violations.total(), ", edits=", edits.physical, ", retained=", keep);
    }
    if (!keep) {
      const auto rejected = handleRejected();
      CTSLOG.info(Loc::current(), "Clock checkpoint transaction: pass=", kCheckpoints[static_cast<unsigned>(checkpoint)], ", clock=", before.clock_name,
                  ", edits=", edits.physical, ", accepted=0");
      return rejected;
    }
    CTSLOG.info(Loc::current(), "Clock checkpoint transaction: pass=", kCheckpoints[static_cast<unsigned>(checkpoint)], ", clock=", before.clock_name,
                ", edits=", edits.physical, ", accepted=1");
    return commit();
  }
};

}  // namespace

auto runClockOptTrial(ClockOptTrialState& state, Checkpoint checkpoint, std::size_t clock, std::size_t repair_round, std::span<const double> slack_reserve,
                      std::vector<double>* rejected_slack, ClockTrialScope scope, std::vector<NodeId>* exposed, bool require_count_drop,
                      LateSubtreeSearch* search, std::vector<ClockTreeEdit>* replay, ClockOptProposal* staged, std::vector<ClockPathBudget>* witnesses,
                      bool* reduced, std::span<const ClockOptProposal> peers, ElectricalStallState* stall) -> EditCounts
{
  return TrialTransaction(state, checkpoint, clock, repair_round, slack_reserve, rejected_slack, scope, exposed, require_count_drop, search, replay, staged,
                          witnesses, reduced, peers, stall)
      .run();
}

}  // namespace icts::optimization
