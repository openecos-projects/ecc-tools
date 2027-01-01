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
/** @file ClockOptPassRunnerSteps.cc @brief Clock optimization pass transaction steps. */
#include <algorithm>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>

#include "ClockOptSession.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "data_manager/PostIcgTransaction.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "utility/Utility.hh"

namespace icts::optimization {

auto ClockOptPassState::saveCheckpoint(unsigned pass, std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress) const -> bool
{
  if (!retained || !facts || !allLegal(*retained))
    return false;
  history.push_back({pass, retained_design->clone(Design::ClockGraphClone::kDeferRebuild), layout, retained_design->get_clock_dag().is_built()});
  auto& saved = progress.emplace_back();
  saved.edits = accepted_edits;
  saved.optimized = clock_optimized;
  saved.balancing = facts->balancing_cells;
  saved.placement = facts->environment.placement;
  saved.gate_checks = gate_checks;
  // Trials only clear flags on reference negatives. The ordered groups, pages and
  // one-based negative indices stay fixed, so no transient FastSTA pointers are needed.
  for (const auto& [group, state] : batch.groups) {
    saved.floors.push_back(state.retained);
    for (const auto& [high, page] : state.pages)
      for (const auto& [index, slack] : page.negatives)
        saved.negative_keys.push_back(page.keys.at(index - 1U));
  }
  return true;
}

auto ClockOptPassState::advanceWithCheckpoint(Checkpoint checkpoint, std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress) -> EditCounts
{
  const bool saved = saveCheckpoint(static_cast<unsigned>(checkpoint) - 1U, history, progress);
  const auto edits = advance(checkpoint);
  if (saved && !edits.physical) {
    history.pop_back();
    progress.pop_back();
  }
  return edits;
}

auto ClockOptPassState::restoreProgress(std::vector<Progress>& progress, std::vector<ClockOptKey>* resized_clocks) -> bool
{
  if (!facts || progress.empty())
    return false;
  auto saved = std::move(progress.back());
  progress.pop_back();
  accepted_edits = saved.edits;
  clock_optimized = std::move(saved.optimized);
  facts->balancing_cells = std::move(saved.balancing);
  facts->environment.placement = std::move(saved.placement);
  gate_checks = std::move(saved.gate_checks);
  batch.recovered.clear();
  std::size_t floor = 0U, negative = 0U;
  for (auto& [group, state] : batch.groups) {
    state.retained = saved.floors.at(floor++);
    for (auto& [high, page] : state.pages)
      for (const auto& [index, slack] : page.negatives)
        page.keys.at(index - 1U) = saved.negative_keys.at(negative++);
  }
  if (saved.pre_resize_paths)
    facts->path_limits = std::move(*saved.pre_resize_paths);
  if (saved.resized_before && resized_clocks != nullptr && retained_design->preexisting_clock_edits().gate_resizes.empty()
      && resized_clocks->size() > *saved.resized_before)
    resized_clocks->resize(*saved.resized_before);
  return true;
}

namespace {

class PassRunnerTransaction
{
 public:
  PassRunnerTransaction(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits,
                        ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache, std::unordered_set<std::string>* balancing_cells,
                        ClockGateResizeBaseline* before_gate_resizes, std::vector<std::pair<std::string, std::string>>* resized_clocks,
                        ScopedFastStaContext* final_timing)
      : manager_(manager),
        retained_design_(retained_design),
        layout_(layout),
        track_sizing_edits_(track_sizing_edits),
        final_routes_(final_routes),
        placement_cache_(placement_cache),
        balancing_cells_(balancing_cells),
        before_gate_resizes_(before_gate_resizes),
        resized_clocks_(resized_clocks),
        final_timing_(final_timing)
  {
  }

  auto run() -> OptimizationSummary
  {
    if (auto failure = prepareInputs())
      return *failure;
    if (auto failure = captureInitial())
      return *failure;
    initializeState();
    makePass();
    if (auto failure = runPreCp2())
      return *failure;
    if (!checkBoundaryPadding())
      return makeFailureSummary("unified_opt_boundary_padding_over_budget");
    if (!runCheckpointsWithProgress())
      return makeFailureSummary("unified_opt_whole_tree_timing_failed");
    if (auto failure = verifyHistoryWithProgress())
      return *failure;
    return finalizeResult();
  }

 private:
  using ClockKey = std::pair<std::string, std::string>;
  using Phase = FastStaGateBatch::Phase;
  using Proposal = ClockOptProposal;

  struct GateTrialFallbackState
  {
    std::unique_ptr<Design> design;
    ClockLayout layout;
    decltype(ClockOptContext::path_limits) path_limits;
    ScopedFastStaContext routes;
  };

  DataManager& manager_;
  std::unique_ptr<Design>& retained_design_;
  ClockLayout& layout_;
  bool track_sizing_edits_;
  ScopedFastStaContext* final_routes_;
  ClockPlacementCache* placement_cache_;
  std::unordered_set<std::string>* balancing_cells_;
  ClockGateResizeBaseline* before_gate_resizes_;
  std::vector<std::pair<std::string, std::string>>* resized_clocks_;
  ScopedFastStaContext* final_timing_;
  Monitor initial_monitor_;
  decltype(ClockOptContext::path_limits) path_limits_;
  ScopedFastStaContext captured_routes_;
  ScopedFastStaContext retained_context_;
  FastStaGateBatch batch_;
  std::function<bool(Design&, ClockLayout&, ClockPlacementCache*)> legalize_;
  std::optional<ClockOptContext> facts_;
  std::optional<std::vector<ClockEvalState>> retained_;
  ScopedFastStaContext pre_cp2_timing_;
  EditCounts accepted_edits_;
  std::vector<bool> clock_optimized_;
  std::vector<double> recovered_area_;
  std::vector<double> delay_area_limit_;
  std::vector<double> cp2_area_;
  std::vector<std::optional<std::size_t>> skew_depth_limit_;
  std::vector<std::optional<double>> skew_area_limit_;
  std::vector<bool> needs_trunk_reclamation_;
  std::vector<bool> coupling_committed_;
  std::vector<bool> hidden_minimum_;
  std::map<ClockKey, std::vector<ClockGateHoldCheck>> gate_checks_;
  std::vector<std::optional<double>> initial_skews_;
  std::filesystem::path statistics_dir_;
  ClockOptTrialState::PeerFn apply_peers_;
  std::function<bool(std::size_t)> combine_pin_access_;
  double final_target_ns_ = 0.0;
  ClockOptTrialState::RouteLoadFn routed_loads_;
  ClockOptTrialState::RecordAreaFn record_area_;
  ClockOptTrialState::WitnessFn setup_witnesses_;
  ClockOptTrialState::HoldFn preserves_hold_;
  ClockOptTrialState::SetupFn preserves_setup_;
  std::unique_ptr<ClockOptTrialState> trial_;
  std::unique_ptr<ClockOptPassState> pass_;
  std::vector<ClockCheckpoint> history_;
  bool shared_resize_baseline_ = false;
  bool gate_trial_fell_back_ = false;
  std::optional<PostIcgTransaction> post_icg_transaction_;
  std::size_t archived_nets_ = 0U;

  auto prepareInputs() -> std::optional<OptimizationSummary>
  {
    if (!retained_design_->get_clock_dag().is_valid() && !retained_design_->rebuildClockDAG())
      return makeFailureSummary("unified_opt_inputs_unavailable");
    legalize_ = [this](Design& tree, ClockLayout& projection, ClockPlacementCache* cache) -> bool { return legalize(tree, projection, cache); };
    const auto& edits = retained_design_->preexisting_clock_edits();
    if (edits.gate_resizes.empty())
      return std::nullopt;
    post_icg_transaction_.emplace(manager_.getDesignGeneration(), manager_.getTimingContextPolicy());
    if (!post_icg_transaction_->begin())
      return makeFailureSummary("post_icg_transaction_begin_failed");
    std::unordered_set<std::string> gates;
    for (const auto& receipt : edits.gate_resizes)
      gates.insert(receipt.gate);
    auto original = retained_design_->clone(Design::ClockGraphClone::kDeferRebuild);
    auto projection = layout_;
    ClockPlacementCache occupied;
    if (!ClockGateResize::restoreSources(*original, projection, manager_.getDesign(), manager_.getWrapper(), gates, before_gate_resizes_)
        || !occupied.refreshOccupied(*original, manager_.getWrapper()))
      return makeFailureSummary("unified_opt_original_gate_placement");
    if (!legalize_(*original, projection, &occupied))
      return makeFailureSummary("unified_opt_original_gate_electrical");
    ScopedFastStaContext routes;
    captureClockPaths(manager_, *original, projection, path_limits_, routes, &batch_);
    if (path_limits_.size() != original->get_clocks().size())
      return makeFailureSummary("unified_opt_original_gate_timing");
    auto fallback = std::make_shared<GateTrialFallbackState>(
        GateTrialFallbackState{std::move(original), std::move(projection), std::move(path_limits_), std::move(routes)});
    const auto& current_edits = retained_design_->preexisting_clock_edits();
    if (!post_icg_transaction_->stageIfChanged("inst_delta", std::to_string(fallback->design->get_insts().size()),
                                               std::to_string(retained_design_->get_insts().size()))
        || !post_icg_transaction_->stageIfChanged("pin_delta", std::to_string(fallback->design->get_pins().size()),
                                                  std::to_string(retained_design_->get_pins().size()))
        || !post_icg_transaction_->stageIfChanged("net_delta", std::to_string(fallback->design->get_nets().size()),
                                                  std::to_string(retained_design_->get_nets().size()))
        || !post_icg_transaction_->stageIfChanged("layout_delta", std::to_string(fallback->layout.get_clocks().size()),
                                                  std::to_string(layout_.get_clocks().size()))
        || !post_icg_transaction_->stageIfChanged("receipt_delta", std::to_string(current_edits.gate_resizes.size()), std::to_string(edits.gate_resizes.size()))
        || !post_icg_transaction_->stageRollbackActions(
            [this, fallback]() -> bool {
              retained_design_ = std::move(fallback->design);
              layout_ = std::move(fallback->layout);
              path_limits_ = std::move(fallback->path_limits);
              captured_routes_ = std::move(fallback->routes);
              return true;
            },
            [fallback]() mutable -> void { fallback.reset(); })) {
      return makeFailureSummary("post_icg_transaction_stage_failed");
    }
    path_limits_.clear();
    batch_.phase = Phase::kTrial;
    return std::nullopt;
  }

  auto legalize(Design& tree, ClockLayout& projection, ClockPlacementCache* cache) -> bool
  {
    auto reference = captureFacts(manager_, cache);
    if (!reference)
      return false;
    reference->environment.routing = reference->routing.get();
    reference->environment.masters = reference->masters;
    reference->environment.timing = reference->timing ? &*reference->timing : nullptr;
    ScopedFastStaContext routes;
    auto measured = collect(manager_, tree, projection, *reference, routes);
    auto& environment = reference->environment;
    bool stalled = false;
    environment.preserve_closure_depth = true;
    while (measured && !allLegal(*measured)) {
      std::optional<ClockRowRepair> rows;
      std::vector<LocalLegalization::CellPlacement> generated;
      if (stalled)
        rows.emplace(tree, manager_.getWrapper(), generated);
      environment.row_repair = rows ? &*rows : nullptr;
      std::unordered_set<std::string> dirty;
      const auto repaired = repairMaterializedViolations(tree, projection, *reference, *measured, false, dirty);
      environment.row_repair = nullptr;
      if (!repaired)
        return false;
      if (!repaired->physical) {
        if (!environment.preserve_closure_depth)
          break;
        environment.preserve_closure_depth = !stalled;
        stalled = true;
        continue;
      }
      routes.reset();
      auto next = collect(manager_, tree, projection, *reference, routes);
      if (!next)
        return false;
      if (rows) {
        appendGeneratedPlacements(*next, generated);
        if (!rows->stage(tree, generated))
          return false;
        rows->commit(*cache);
        environment.placement = cache->preparedOccupied(manager_.getWrapper());
      }
      if (!verifyPlacement(tree, manager_.getWrapper()).valid)
        return false;
      const bool progress = repairProgress(*measured, *next);
      measured = std::move(next);
      if (!progress && !environment.preserve_closure_depth)
        break;
      environment.preserve_closure_depth = progress || !stalled;
      stalled = !progress;
    }
    if (!measured || allLegal(*measured))
      return measured.has_value();
    reportResidualViolations(*measured);
    return batch_.phase == Phase::kInput && tree.preexisting_clock_edits().gate_resizes.empty();
  }

  auto appendGeneratedPlacements(const std::vector<ClockEvalState>& states, std::vector<LocalLegalization::CellPlacement>& generated) const -> void
  {
    for (const auto& state : states) {
      for (const auto& node : state.branches) {
        if (node.generated && node.driverData().placement)
          generated.push_back(*node.driverData().placement);
      }
    }
  }

  auto repairProgress(const std::vector<ClockEvalState>& before, const std::vector<ClockEvalState>& after) const -> bool
  {
    bool progress = countViolations(after) < countViolations(before);
    for (std::size_t i = 0; i < after.size(); ++i) {
      progress |= AcceptElectricalRepair(before[i], after[i])
                  || (after[i].violations.cap < before[i].violations.cap && after[i].violations.slew > before[i].violations.slew);
    }
    return progress;
  }

  auto captureInitial() -> std::optional<OptimizationSummary>
  {
    const auto clocks = retained_design_->get_clocks();
    const bool retain_gate_resize_timing = manager_.getConfig().get_enable_clock_gate_resize() && clocks.size() == 1U && placement_cache_ != nullptr
                                           && before_gate_resizes_ != nullptr && resized_clocks_ != nullptr
                                           && retained_design_->preexisting_clock_edits().gate_resizes.empty()
                                           && std::ranges::any_of(clocks.front()->get_propagation_arcs(), ClockGateResize::isResizeGate);
    const auto capture = [&]() {
      path_limits_.clear();
      captured_routes_.reset();
      pre_cp2_timing_.reset();
      batch_.failed_clock_pins.clear();
      if (placement_cache_ && (!legalize_(*retained_design_, layout_, placement_cache_)))
        return false;
      captureClockPaths(manager_, *retained_design_, layout_, path_limits_, captured_routes_, &batch_, retain_gate_resize_timing ? &pre_cp2_timing_ : nullptr);
      return path_limits_.size() == clocks.size();
    };
    if (!RunClockGateTrial(*retained_design_, layout_, manager_.getDesign(), manager_.getWrapper(), placement_cache_, before_gate_resizes_,
                           manager_.getConfig().get_buffer_types(), batch_, capture)) {
      if (post_icg_transaction_.has_value() && post_icg_transaction_->restoreStagedState()) {
        CTSLOG.warn(Loc::current(), "Clock gate trial rejected; restoring pre-resize legal clock tree");
        if (placement_cache_ && !placement_cache_->refreshOccupied(*retained_design_, manager_.getWrapper())) {
          return makeFailureSummary("unified_opt_original_gate_placement");
        }
        batch_.failed_pin.clear();
        batch_.failed_clock_pins.clear();
        batch_.failures.clear();
        batch_.reason.clear();
        batch_.failed_group.clear();
        batch_.valid = true;
        batch_.phase = Phase::kReference;
        gate_trial_fell_back_ = true;
        pre_cp2_timing_.reset();
      } else {
        return makeFailureSummary("unified_opt_clock_path_capture_unavailable");
      }
    }
    if (post_icg_transaction_.has_value())
      post_icg_transaction_->releaseStagedState();
    if (before_gate_resizes_)
      before_gate_resizes_->originals.clear();
    Monitor facts_monitor;
    facts_ = captureFacts(manager_, placement_cache_);
    CTSLOG.info(Loc::current(), "CTS optimization facts: wall_s=", facts_monitor.getElapsedSeconds(), ", cpu_s=", facts_monitor.getCPUSeconds(),
                ", rss_mib=", Utility::currentRssMb().value_or(0.0));
    if (!facts_.has_value())
      return makeFailureSummary("unified_opt_inputs_unavailable");
    auto& facts = facts_.value();
    facts.path_limits = std::move(path_limits_);
    facts.environment.routing = facts.routing.get();
    facts.environment.masters = facts.masters;
    facts.environment.timing = facts.timing ? &*facts.timing : nullptr;
    (void) Utility::releaseMemory();
    const std::unordered_set<std::string> unchanged_initial_routes;
    retained_ = collect(manager_, *retained_design_, layout_, facts, retained_context_, captured_routes_.id(),
                        captured_routes_.id() ? &unchanged_initial_routes : nullptr);
    captured_routes_.reset();
    CTSLOG.info(Loc::current(), "CTS after CP1 proposal build: rss_mib=", Utility::currentRssMb().value_or(0.0));
    if (!retained_)
      return makeFailureSummary("unified_opt_initial_checkpoint_unavailable");
    return std::nullopt;
  }

  auto initializeState() -> void
  {
    if (!retained_.has_value() || !facts_.has_value()) {
      return;
    }
    auto& retained = retained_.value();
    auto& facts = facts_.value();
    accepted_edits_ = {};
    clock_optimized_.assign(retained.size(), false);
    recovered_area_.assign(retained.size(), 0.0);
    reportInitialState();
    statistics_dir_ = manager_.getConfig().get_statistics_dir();
    initial_skews_.reserve(retained.size());
    std::ranges::transform(retained, std::back_inserter(initial_skews_), lateRiseSkew);
    if (!writeCapacitance(statistics_dir_ / "clock_initial_capacitance.tsv", *retained_design_, layout_, retained)) {
      CTSLOG.warn(Loc::current(), "Unified optimization initial capacitance report unavailable");
    }
    delay_area_limit_.resize(retained.size());
    cp2_area_.resize(retained.size());
    skew_depth_limit_.resize(retained.size());
    skew_area_limit_.resize(retained.size());
    needs_trunk_reclamation_.reserve(retained.size());
    for (const auto& clock : retained) {
      needs_trunk_reclamation_.push_back(clock.independent_routes && clock.route_cap_violations != 0U && facts.routing->hasTrackPromotion());
    }
    makeCallbacks();
  }

  auto reportInitialState() -> void
  {
    if (!retained_.has_value() || !facts_.has_value()) {
      return;
    }
    auto& retained = retained_.value();
    auto& facts = facts_.value();
    for (const auto& clock : retained) {
      const Electrical::Violation* worst = nullptr;
      for (const auto& diagnostic : clock.violations.diagnostics) {
        if (diagnostic.kind == "projected_slew" && (!worst || diagnostic.measured - diagnostic.limit > worst->measured - worst->limit))
          worst = &diagnostic;
      }
      if (worst)
        logWorstSlew(clock, *worst);
    }
    report(*retained_design_, retained, Checkpoint::kInitial, initial_monitor_.getElapsedSeconds(), initial_monitor_.getCPUSeconds(), 0U, true);
    for (const auto& clock : retained)
      reportConnectedTiming(clock, facts.environment.target_ns, "Construction clock timing connectivity");
  }

  auto logWorstSlew(const ClockEvalState& clock, const Electrical::Violation& worst) const -> void
  {
    const auto it = std::ranges::find_if(clock.branches, [&](const auto& branch) { return branch.driver() && branch.netName() == worst.net; });
    if (it == clock.branches.end())
      return;
    const auto& driver = it->driverData();
    const auto input_slew = it->signal.electricalSlew();
    CTSLOG.info(Loc::current(), "Initial projected transition maximum excess: clock=", clock.clock_name, ", net=", worst.net, ", driver=", worst.driver_master,
                ", receivers=", driver.children.size(), ", input_ns=", std::ranges::max(input_slew.values), ", timing_pf=", driver.timing_cap_pf,
                ", projected_pf=", driver.route_load_pf, ", slew_ns=", worst.measured, ", limit_ns=", worst.limit);
  }

  auto makeCallbacks() -> void
  {
    if (!retained_.has_value() || !facts_.has_value()) {
      return;
    }
    auto& retained = retained_.value();
    auto& facts = facts_.value();
    preserves_hold_ = [&](const Design& design, const ClockLayout& projection, const ScopedFastStaContext& routes, ScopedFastStaContext* timing) {
      if (!gate_checks_.empty() && routes.id())
        manager_.getFastSTA().extractClockProposalRoutes(*routes.id(), design, projection);
      return std::ranges::all_of(gate_checks_, [&](const auto& entry) {
        const auto& [name, net] = entry.first;
        const auto source = manager_.getClockTimingContext(name, net);
        return source
               && ClockGateResize::verifyHold(manager_.getFastSTA(),
                                              {.source = *source,
                                               .constraints = manager_.getTimingConstraints(),
                                               .design = design,
                                               .layout = projection,
                                               .clock_name = name,
                                               .net_name = net,
                                               .checks = entry.second,
                                               .reusable_routes = routes.id(),
                                               .verified_timing = gate_checks_.size() == 1U && retained.size() == 1U ? timing : nullptr});
      });
    };
    preserves_setup_ = [&](Checkpoint checkpoint, const std::vector<ClockEvalState>& proposed) {
      if (checkpoint != Checkpoint::kDelayReduction)
        return true;
      const auto before = MeasureClockWns(retained);
      const auto after = MeasureClockWns(proposed);
      const bool safe = before.valid && after.valid && after.setup >= before.setup - kTimingEpsilonNs;
      CTSLOG.info(Loc::current(), "Clock delay WNS trial: setup_wns_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), before.setup,
                  ", setup_wns_after_ns=", after.setup, ", hold_wns_before_ns=", before.hold, ", hold_wns_after_ns=", after.hold, ", setup_safe=", safe);
      return safe;
    };
    routed_loads_ = [](const std::vector<ClockEvalState>& states) {
      RouteLoads loads;
      for (const auto& state : states) {
        for (const auto& branch : state.branches) {
          if (branch.driverData().route_load_pf > 0.0)
            loads.emplace(branch.netName(), branch.driverData().route_load_pf);
        }
      }
      return loads;
    };
    record_area_ = [&](Checkpoint checkpoint, std::size_t clock, const ClockEvalState& before, const ClockEvalState& after) {
      if (checkpoint == Checkpoint::kPowerAreaRecovery && facts.routing->hasPinAccessObstructions()) {
        const auto leaf_area = [](const ClockEvalState& state) {
          double area = 0.0;
          for (const auto& branch : state.branches)
            if (branch.active && RequiresDetailedLeafCap(branch, state.branches) && branch.driverData().cell)
              area += branch.driverData().cell->area_um2;
          return area;
        };
        const double saved = before.area_um2 - after.area_um2;
        recovered_area_[clock] = std::max(0.0, before.independent_routes ? std::min(leaf_area(before) - leaf_area(after), saved) : saved);
      }
    };
    setup_witnesses_ = [](const ClockEvalState& before, const ClockEvalState& after, double floor) {
      std::vector<ClockPathBudget> checks;
      if (before.sharedBoundary() && before.clock_paths.size() == after.clock_paths.size()) {
        for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
          const auto& original = before.clock_paths[i];
          const auto& measured = after.clock_paths[i];
          if (original.late != kNoNode && measured.late != kNoNode && measured.kind == FastStaTimingCheckKind::kSetup
              && measured.timing.slack_ns < floor - kTimingEpsilonNs) {
            checks.push_back(original);
            checks.back().slack_at_zero_skew_ns -= floor;
          }
        }
      }
      if (!checks.empty())
        CTSLOG.info(Loc::current(), "Clock delay WNS witnesses: clock=", before.clock_name, ", checks=", checks.size(), ", floor_ns=", floor);
      return checks;
    };
    apply_peers_ = [&](Design& candidate, ClockLayout& projection, std::span<const Proposal> proposals, unsigned index, auto& balancing,
                       std::unordered_set<std::string>& edited) { return applyPeerProposals(candidate, projection, proposals, index, balancing, edited); };
    coupling_committed_.assign(retained.size(), false);
    hidden_minimum_.assign(retained.size(), false);
    combine_pin_access_ = [&](std::size_t clock) { return !retained[clock].independent_routes && hidden_minimum_[clock]; };
  }

  auto applyPeerProposals(Design& candidate, ClockLayout& projection, std::span<const Proposal> proposals, unsigned index, auto& balancing,
                          std::unordered_set<std::string>& edited) -> bool
  {
    if (!facts_.has_value()) {
      return false;
    }
    auto& facts = facts_.value();
    for (std::size_t i = 0; i < proposals.size(); ++i) {
      const auto& proposal = proposals[i];
      if (proposal.nodes.empty())
        continue;
      std::unordered_set<std::string> nets;
      if (!ApplyClockTreeEdits(candidate, projection, i, index, ClockEditView{proposal.nodes, facts.environment.wrapper, proposal.topology}, balancing, nullptr,
                               &nets)
          || std::ranges::any_of(nets, [&](const auto& net) { return edited.contains(net); })) {
        CTSLOG.info(Loc::current(), "Clock batch isolated: pass=", kCheckpoints[index], ", reason=shared_edit");
        return false;
      }
      edited.merge(nets);
    }
    return true;
  }

  auto makePass() -> void
  {
    trial_ = std::make_unique<ClockOptTrialState>(ClockOptTrialState{manager_,
                                                                     retained_design_,
                                                                     layout_,
                                                                     track_sizing_edits_,
                                                                     placement_cache_,
                                                                     facts_,
                                                                     retained_,
                                                                     retained_context_,
                                                                     delay_area_limit_,
                                                                     cp2_area_,
                                                                     skew_depth_limit_,
                                                                     skew_area_limit_,
                                                                     recovered_area_,
                                                                     needs_trunk_reclamation_,
                                                                     coupling_committed_,
                                                                     hidden_minimum_,
                                                                     clock_optimized_,
                                                                     gate_checks_,
                                                                     batch_,
                                                                     apply_peers_,
                                                                     combine_pin_access_,
                                                                     routed_loads_,
                                                                     record_area_,
                                                                     setup_witnesses_,
                                                                     preserves_hold_,
                                                                     preserves_setup_});
    pass_ = std::make_unique<ClockOptPassState>(
        ClockOptPassState{manager_,         retained_design_,  layout_,         track_sizing_edits_, placement_cache_, facts_,
                          retained_,        retained_context_, batch_,          coupling_committed_, hidden_minimum_,  clock_optimized_,
                          accepted_edits_,  delay_area_limit_, cp2_area_,       skew_depth_limit_,   skew_area_limit_, recovered_area_,
                          gate_checks_,     *trial_,           apply_peers_,    combine_pin_access_, routed_loads_,    record_area_,
                          setup_witnesses_, preserves_hold_,   preserves_setup_});
    if (pass_->advanceWithCheckpoint(kCheckpointPlan.front(), history_, progress_).physical != 0U)
      pre_cp2_timing_.reset();
  }

  auto runPreCp2() -> std::optional<OptimizationSummary>
  {
    if (!manager_.getConfig().get_enable_clock_gate_resize() || gate_trial_fell_back_ || before_gate_resizes_ == nullptr || placement_cache_ == nullptr
        || resized_clocks_ == nullptr) {
      return std::nullopt;
    }
    auto initial_timing = std::move(pre_cp2_timing_);
    // An existing pass zero precedes electrical edits and must remain distinct.
    const bool new_checkpoint = history_.empty();
    const auto resize = [&]() -> std::optional<OptimizationSummary> {
      return runPreCp2GateResize(manager_, retained_design_, layout_, placement_cache_, before_gate_resizes_, resized_clocks_, retained_context_, retained_,
                                 facts_, batch_, gate_checks_, initial_timing);
    };
    auto failure = pass_->runPreCp2WithCheckpoint(history_, progress_, *resized_clocks_, resize, false);
    if (!failure && new_checkpoint && !history_.empty() && history_.front().pass == 0U && before_gate_resizes_->design
        && !retained_design_->preexisting_clock_edits().gate_resizes.empty()) {
      history_.front() = {0U, std::move(before_gate_resizes_->design), std::move(before_gate_resizes_->layout)};
      shared_resize_baseline_ = true;
    }
    return failure;
  }

  auto validateFinalGatePlacement() -> std::optional<OptimizationSummary>
  {
    if (retained_design_->preexisting_clock_edits().gate_resizes.empty())
      return std::nullopt;
    if (!placement_cache_)
      return makeFailureSummary("unified_opt_final_gate_placement_unavailable");
    std::vector<PreexistingInstEdit> source_edits;
    for (const auto& [name, edit] : retained_design_->preexisting_clock_edits().inst_edits) {
      if (edit.placement_only || !edit.resize_input.empty())
        source_edits.push_back(edit);
    }
    placement_cache_->releaseGenerated();
    if (!ValidateClockGateResizePlacements(*retained_design_, manager_.getWrapper(), source_edits, nullptr, placement_cache_).valid) {
      return makeFailureSummary("unified_opt_final_gate_placement_invalid");
    }
    placement_cache_->releaseInputInstances();
    return std::nullopt;
  }

  std::vector<ClockOptPassState::Progress> progress_;

  auto checkBoundaryPadding() -> bool
  {
    if (!retained_.has_value() || !facts_.has_value())
      return false;
    auto& retained = retained_.value();
    auto& facts = facts_.value();
    for (std::size_t i = 0; i < retained.size(); ++i) {
      const auto& clock = retained[i];
      cp2_area_[i] = clock.area_um2;
      for (const auto& branch : clock.branches) {
        if (branch.active && branch.generated && branch.boundary_delay && branch.driverData().cell)
          cp2_area_[i] -= branch.driverData().cell->area_um2;
      }
      const auto minimum = std::ranges::find_if(facts.masters, [](const auto& master) { return master.liberty.timing_arc.positive_unate; });
      if (clock.area_um2 > PaddingCeiling(cp2_area_[i], minimum == facts.masters.end() ? 0.0 : minimum->liberty.area_um2) + kTimingEpsilonNs)
        return false;
    }
    return true;
  }
  auto runCheckpointsWithProgress() -> bool
  {
    if (!retained_.has_value() || !facts_.has_value()) {
      return false;
    }
    for (const auto checkpoint : std::span(kCheckpointPlan).subspan(1)) {
      pass_->advanceWithCheckpoint(checkpoint, history_, progress_);
      if (checkpoint == Checkpoint::kPowerAreaRecovery
          && !RunClockGateLeakageRecoveryProduction(manager_, retained_design_, layout_, retained_, facts_, retained_context_))
        return false;
    }
    if (before_gate_resizes_)
      before_gate_resizes_->routes.reset();
    return true;
  }

  auto restoreHistoryStateWithProgress(ClockOptContext& facts, const std::vector<ClockEvalState>& retained) -> bool
  {
    if (!pass_->restoreProgress(progress_, resized_clocks_))
      return false;
    retained_context_.reset();
    if (placement_cache_ && !placement_cache_->refreshOccupied(*retained_design_, manager_.getWrapper()))
      return false;
    auto& paths = facts.path_limits;
    paths.clear();
    captureClockPaths(manager_, *retained_design_, layout_, paths, retained_context_);
    if (paths.size() != retained.size())
      return false;
    auto restored = collect(manager_, *retained_design_, layout_, facts, retained_context_);
    if (!restored || !allLegal(*restored))
      return false;
    retained_ = std::move(restored);
    return true;
  }

  auto verifyHistoryWithProgress() -> std::optional<OptimizationSummary>
  {
    if (!retained_.has_value() || !facts_.has_value()) {
      return makeFailureSummary("unified_opt_whole_tree_timing_failed");
    }
    auto& facts = facts_.value();
    const auto verify = [&]() {
      if (progress_.size() != history_.size() && !restoreHistoryStateWithProgress(*facts_, *retained_))
        return false;
      if (retained_context_.id())
        manager_.getFastSTA().extractClockProposalRoutes(*retained_context_.id(), *retained_design_, layout_);
      batch_.phase = Phase::kFinal;
      batch_.holds.clear();
      if (!retained_design_->preexisting_clock_edits().gate_resizes.empty()) {
        for (const auto& [clock, checks] : gate_checks_) {
          for (const auto& check : checks) {
            for (const auto& [key, slack] : check.minimum_slack_ns)
              batch_.holds.emplace(key, slack);
          }
        }
      }
      facts.path_limits.clear();
      (void) Utility::releaseMemory();
      path_limits_.clear();
      if (final_timing_ != nullptr)
        final_timing_->reset();
      retained_context_.reset();
      captureClockPaths(manager_, *retained_design_, layout_, path_limits_, retained_context_, &batch_, final_timing_);
      return path_limits_.size() == retained_->size();
    };
    if (!VerifyClockCheckpoints(retained_design_, layout_, history_, verify))
      return makeFailureSummary("unified_opt_whole_tree_timing_failed");
    if (shared_resize_baseline_ && !history_.empty() && history_.front().pass == 0U && !retained_design_->preexisting_clock_edits().gate_resizes.empty()) {
      before_gate_resizes_->design = std::move(history_.front().design);
      before_gate_resizes_->layout = std::move(history_.front().layout);
    }
    final_target_ns_ = facts.environment.target_ns;
    if (balancing_cells_ != nullptr)
      *balancing_cells_ = std::move(facts.balancing_cells);
    if (!verifyPlacement(*retained_design_, manager_.getWrapper()).valid)
      return makeFailureSummary("unified_opt_final_placement_invalid");
    if (const auto placement_failure = validateFinalGatePlacement(); placement_failure.has_value())
      return placement_failure;
    archived_nets_ = 0U;
    for (const auto& clock : layout_.get_clocks())
      archived_nets_ += clock.nets.size();
    if (final_routes_ != nullptr)
      final_routes_->reset();
    path_limits_.clear(), facts.routing.reset(), trial_.reset(), pass_.reset(), history_.clear(), progress_.clear();
    if (placement_cache_ != nullptr)
      placement_cache_->release(), placement_cache_ = nullptr;
    retained_context_.reset(), (void) Utility::releaseMemory();
    CTSLOG.info(Loc::current(), "Retained row shifts: cells=", countPlacementOnlyEdits(*retained_design_));
    return std::nullopt;
  }

  auto finalizeResult() -> OptimizationSummary
  {
    if (!retained_.has_value()) {
      return makeFailureSummary("unified_opt_final_state_unavailable");
    }
    if (post_icg_transaction_.has_value() && !post_icg_transaction_->commit(manager_.getTimingContextPolicy())) {
      return makeFailureSummary("post_icg_transaction_commit_failed");
    }
    auto& retained = retained_.value();
    reportGateResizeResult();
    ClockElectricalViolations electrical_violations;
    for (const auto& clock : retained) {
      electrical_violations.cap += clock.violations.cap;
      electrical_violations.slew += clock.violations.slew;
      electrical_violations.fanout += clock.violations.fanout;
      electrical_violations.routed += clock.route_cap_violations;
    }
    const bool residual_drv = electrical_violations.total() != 0U;
    if (residual_drv) {
      reportResidualViolations(retained);
      CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Final materialized clock DRVs: cap/slew/fanout=", electrical_violations.cap, "/",
                   electrical_violations.slew, "/", electrical_violations.fanout, ", route_cap_violations=", electrical_violations.routed,
                   ", continuing CTS synthesis commit and export");
    }
    auto clock_timing = reportOptimizationResult(*retained_design_, retained, initial_skews_, final_target_ns_);
    if (!writeCapacitance(statistics_dir_ / "clock_final_capacitance.tsv", *retained_design_, layout_, retained)) {
      CTSLOG.warn(Loc::current(), "Unified optimization final capacitance report unavailable");
    }
    const auto optimized_clock_count = static_cast<std::size_t>(std::count(clock_optimized_.begin(), clock_optimized_.end(), true));
    const auto clock_count = retained.size();
    retained_context_.reset();
    retained_.reset();
    facts_.reset();
    trial_.reset();
    pass_.reset();
    history_.clear();
    progress_.clear();
    if (placement_cache_ != nullptr)
      placement_cache_->release();
    if (final_timing_ != nullptr) {
      if (retained_design_->get_clocks().size() == 1U) {
        if (!manager_.adoptOrPrepareVerifiedTimingContext(*retained_design_, layout_, *final_timing_))
          return makeFailureSummary("unified_opt_final_timing_context_unavailable");
      } else {
        final_timing_->reset();
      }
    }
    const auto memory = Utility::releaseMemory();
    CTSLOG.info(Loc::current(), "CTS after optimization release: archived_nets=", archived_nets_, ", rss_before_trim_mib=", memory.rss_before_mb,
                ", rss_after_trim_mib=", memory.rss_after_mb);
    return OptimizationSummary{.success = true,
                               .optimized = true,
                               .clock_count = clock_count,
                               .optimized_clock_count = optimized_clock_count,
                               .accepted_edit_count = accepted_edits_.physical,
                               .accepted_sizing_edit_count = track_sizing_edits_ ? std::optional{accepted_edits_.sizing} : std::nullopt,
                               .status = residual_drv ? "optimized_with_residual_drv" : "optimized",
                               .reason = residual_drv ? "residual_drv=" + std::to_string(electrical_violations.cap) + "/"
                                                            + std::to_string(electrical_violations.slew) + "/" + std::to_string(electrical_violations.fanout)
                                                      : "n/a",
                               .clock_timing = std::move(clock_timing),
                               .electrical_violations = electrical_violations};
  }

  auto reportGateResizeResult() -> void
  {
    if (!retained_.has_value()) {
      return;
    }
    auto& retained = retained_.value();
    if (gate_checks_.empty())
      return;
    if (!writeCapacitance(statistics_dir_ / "clock_gate_resize_capacitance.tsv", *retained_design_, layout_, retained)) {
      CTSLOG.warn(Loc::current(), "Clock gate resize routed capacitance report unavailable");
    }
    for (const auto& clock : retained) {
      reportCheckpointDepth(*retained_design_, clock, "Clock gate resize certified");
      CTSLOG.info(Loc::current(), "Clock gate resize certified metrics: clock=", clock.clock_name, ", area_um2=", clock.area_um2,
                  ", DRVs=", clock.violations.cap, "/", clock.violations.slew, "/", clock.violations.fanout);
    }
  }
};

}  // namespace

auto runOptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits,
                          ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache, std::unordered_set<std::string>* balancing_cells,
                          ClockGateResizeBaseline* before_gate_resizes, std::vector<std::pair<std::string, std::string>>* resized_clocks,
                          ScopedFastStaContext* final_timing) -> OptimizationSummary
{
  return PassRunnerTransaction(manager, retained_design, layout, track_sizing_edits, final_routes, placement_cache, balancing_cells, before_gate_resizes,
                               resized_clocks, final_timing)
      .run();
}

}  // namespace icts::optimization
