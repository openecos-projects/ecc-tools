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
/** @file ClockOptPassRunnerPreCp2.cc @brief Pre-CP2 gate resize transaction steps. */
#include <algorithm>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockOptSession.hh"
#include "Logger.hh"
#include "Utility.hh"
#include "synthesis/conditioning/ClockGateResize.hh"

namespace icts::optimization {
namespace {

class PreCp2Transaction
{
 public:
  PreCp2Transaction(DataManager& manager, std::unique_ptr<Design>& design, ClockLayout& layout, ClockPlacementCache* placement_cache,
                    ClockGateResizeBaseline* baseline, std::vector<std::pair<std::string, std::string>>* resized, ScopedFastStaContext& retained_context,
                    std::optional<std::vector<ClockEvalState>>& retained, std::optional<ClockOptContext>& facts, FastStaGateBatch& batch,
                    std::map<std::pair<std::string, std::string>, std::vector<ClockGateHoldCheck>>& gate_checks, ScopedFastStaContext& baseline_timing)
      : manager_(manager),
        design_(design),
        layout_(layout),
        placement_cache_(placement_cache),
        baseline_(baseline),
        resized_(resized),
        retained_context_(retained_context),
        retained_(retained),
        facts_(facts),
        batch_(batch),
        gate_checks_(gate_checks),
        baseline_timing_(&baseline_timing)
  {
  }

  auto run() -> std::optional<OptimizationSummary>
  {
    if (const auto id = retained_context_.id()) {
      manager_.getFastSTA().extractClockProposalRoutes(*id, *design_, layout_);
    }
    (void) Utility::releaseMemory();
    collectCp1Drivers();
    runGateSearch();
    return refreshTiming();
  }

 private:
  DataManager& manager_;
  std::unique_ptr<Design>& design_;
  ClockLayout& layout_;
  ClockPlacementCache* placement_cache_;
  ClockGateResizeBaseline* baseline_;
  std::vector<std::pair<std::string, std::string>>* resized_;
  ScopedFastStaContext& retained_context_;
  std::optional<ClockGateResize::PathTrial> accepted_paths_;
  std::optional<std::vector<ClockEvalState>>& retained_;
  std::optional<ClockOptContext>& facts_;
  FastStaGateBatch& batch_;
  std::map<std::pair<std::string, std::string>, std::vector<ClockGateHoldCheck>>& gate_checks_;
  ScopedFastStaContext* baseline_timing_;
  RouteLoads cp1_loads_;
  struct Cp1Driver
  {
    const Branch* branch = nullptr;
    const std::vector<Branch>* branches = nullptr;
  };
  std::unordered_map<std::string_view, Cp1Driver> cp1_drivers_;

  auto collectCp1Drivers() -> void
  {
    if (!retained_.has_value()) {
      return;
    }
    auto& retained = retained_.value();
    for (const auto& clock : retained) {
      for (const auto& branch : clock.branches) {
        if (!branch.driver()) {
          continue;
        }
        cp1_drivers_.try_emplace(branch.netName(), Cp1Driver{.branch = &branch, .branches = &clock.branches});
        if (branch.driverData().route_load_pf > 0.0) {
          cp1_loads_.emplace(branch.netName(), branch.driverData().route_load_pf);
        }
      }
    }
  }

  auto certifyCandidate(const Design& candidate, const ClockLayout& projection, ScopedFastStaContext& routes,
                        const std::unordered_set<std::string>& touched_nets) -> bool
  {
    if (!facts_.has_value()) {
      return false;
    }
    auto& facts = facts_.value();
    const auto route_id = routes.id();
    auto measured = collect(manager_, candidate, projection, facts, routes, retained_context_.id(), retained_context_.id() ? &touched_nets : nullptr);
    if (!measured || !allLegal(*measured) || !route_id) {
      return false;
    }
    manager_.getFastSTA().extractClockProposalRoutes(*route_id, candidate, projection);
    return true;
  }

  auto certifyResize(Design& candidate, ClockLayout& projection, ScopedFastStaContext& routes, const std::unordered_set<std::string>& touched_nets,
                     bool& modified) -> bool
  {
    if (!facts_.has_value()) {
      return false;
    }
    auto& facts = facts_.value();
    const auto* existing = design_->preexisting_clock_edits().gate_resizes.empty() && !cp1_loads_.empty() ? &cp1_loads_ : nullptr;
    if (!certifyPreDelayGateResize(manager_, candidate, projection, facts, retained_context_.id(), routes, touched_nets, modified, existing))
      return false;
    // Subsequent electrical checks only use branches and route loads. Free
    // CP1's merge graph before allocating its replacement. A rejected search
    // restores it from the unchanged tree before any optimization checkpoint.
    if (design_->get_clocks().size() == 1U) {
      if (!retained_ || retained_->empty()) {
        return false;
      }
      facts.path_limits.clear();
      auto& state = retained_.value().front();
      decltype(state.clock_paths){}.swap(state.clock_paths);
      decltype(state.window_violations){}.swap(state.window_violations);
      decltype(state.raw_slack){}.swap(state.raw_slack);
      if (routes.id())
        retained_context_.reset();
      placement_cache_->releaseInputInstances();
    }
    return true;
  }

  auto supplyHeadroom(std::string_view net) const -> std::optional<double>
  {
    if (!retained_.has_value()) {
      return std::nullopt;
    }
    auto& retained = retained_.value();
    for (const auto& clock : retained) {
      const auto driver = std::ranges::find_if(clock.branches, [&](const auto& branch) {
        return branch.driver() && branch.driverData().net.value() == net && branch.driverData().route_load_pf > 0.0;
      });
      if (driver != clock.branches.end()) {
        return driver->driverData().cap_limit_pf - driver->driverData().route_load_pf;
      }
    }
    return std::nullopt;
  }

  auto supplyPrecheck(std::span<const PreexistingInstEdit> edits) const -> bool
  {
    if (!retained_.has_value()) {
      return true;
    }
    if (cp1_drivers_.empty() || !design_->preexisting_clock_edits().gate_resizes.empty()) {
      return true;
    }
    const auto& wrapper = manager_.getWrapper();
    for (const auto& edit : edits) {
      if (edit.placement_only) {
        continue;
      }
      const auto* pin = design_->findPin(edit.inst_name + "/" + edit.resize_input);
      if (pin == nullptr || pin->get_net() == nullptr) {
        continue;
      }
      const auto& supply = *pin->get_net();
      const auto found = cp1_drivers_.find(supply.get_name());
      if (found == cp1_drivers_.end() || supply.get_driver() == nullptr || !supply.get_ignore_loads().empty()
          || std::ranges::any_of(edits, [&](const auto& candidate) {
               return supply.get_driver()->get_inst() != nullptr && supply.get_driver()->get_inst()->get_name() == candidate.inst_name;
             })) {
        continue;
      }
      if (found->second.branch == nullptr || found->second.branches == nullptr
          || !checkSupplyRoute(supply, *found->second.branch, *found->second.branches, edits, wrapper)) {
        return false;
      }
    }
    return true;
  }

  auto checkSupplyRoute(const Net& supply, const Branch& driver, const std::vector<Branch>& branches, std::span<const PreexistingInstEdit> edits,
                        const Wrapper& wrapper) const -> bool
  {
    if (!facts_.has_value()) {
      return true;
    }
    auto& facts = facts_.value();
    if (!driver.driverData().driver_cap_limit_pf || driver.driverData().children.size() != supply.get_loads().size()) {
      return true;
    }
    std::vector<ClockLoad> loads;
    loads.reserve(driver.driverData().children.size());
    for (std::size_t slot = 0; slot < driver.driverData().children.size(); ++slot) {
      auto load = makeClockLoad(branches[driver.driverData().children[slot]], supply.get_loads()[slot], edits, wrapper);
      if (!load) {
        return true;
      }
      loads.push_back(std::move(*load));
    }
    const auto route = facts.routing->measure(driver.driverData().output, loads, driver.driverData().output_layers.value());
    if (route && route->loadPf() > *driver.driverData().driver_cap_limit_pf) {
      CTSLOG.info(Loc::current(), "Clock gate local supply route exceeds limit: net=", supply.get_name(),
                  ", limit_pf=", *driver.driverData().driver_cap_limit_pf, ", routed_pf=", route->loadPf());
      return false;
    }
    return true;
  }

  auto makeClockLoad(const Branch& receiver, const Pin* load_pin, std::span<const PreexistingInstEdit> edits, const Wrapper& wrapper) const
      -> std::optional<ClockLoad>
  {
    auto kind = receiver.endpoint && !receiver.driver() ? LoadKind::kSinkFF : LoadKind::kBuiltBuffer;
    if (receiver.macro) {
      kind = LoadKind::kSinkMacro;
    }
    ClockLoad load{.kind = kind,
                   .access_geom = {.point = receiver.input, .pin_layers = receiver.inputData().input_layers.value()},
                   .pin_cap_pf = receiver.inputData().pin_cap_pf};
    const auto* inst = load_pin->get_inst();
    const auto changed = inst == nullptr ? edits.end() : std::ranges::find(edits, inst->get_name(), &PreexistingInstEdit::inst_name);
    if (changed == edits.end()) {
      return load;
    }
    const auto geometry = wrapper.queryCellMasterGeometry(changed->new_master);
    const auto oriented = geometry && changed->new_orientation ? geometry->oriented(*changed->new_orientation) : std::nullopt;
    const auto cap = wrapper.queryMasterPinCapacitance(changed->new_master, load_pin->get_name());
    if (!oriented || !oriented->signal_pin_offsets.contains(load_pin->get_name()) || !cap) {
      return std::nullopt;
    }
    load.access_geom.point = changed->new_location + oriented->signal_pin_offsets.at(load_pin->get_name());
    load.access_geom.pin_layers = wrapper.queryPinRoutingLayers(changed->new_master, load_pin->get_name());
    load.pin_cap_pf = *cap;
    return load;
  }

  auto runGateSearch() -> void
  {
    std::vector<std::pair<std::string, std::string>> clock_ids;
    for (const auto* clock : design_->get_clocks()) {
      clock_ids.emplace_back(clock->get_clock_name(), clock->get_clock_net_name());
    }
    for (const auto& key : clock_ids) {
      runClockResize(key);
    }
  }

  auto runClockResize(const std::pair<std::string, std::string>& key) -> void
  {
    if (!facts_.has_value()) {
      return;
    }
    auto& facts = facts_.value();
    const auto& [name, net] = key;
    const auto source = manager_.getClockTimingContext(name, net);
    if (!source) {
      return;
    }
    std::vector<ClockGateHoldCheck> checks;
    const auto bypass = [&](const Design& candidate, const ClockLayout& projection, ScopedFastStaContext& routes,
                            const std::unordered_set<std::string>& touched_nets) { return certifyCandidate(candidate, projection, routes, touched_nets); };
    const auto resize = [&](Design& candidate, ClockLayout& projection, ScopedFastStaContext& routes, const std::unordered_set<std::string>& touched_nets,
                            bool& modified) { return certifyResize(candidate, projection, routes, touched_nets, modified); };
    const auto* reference = design_->get_clocks().size() == 1U ? &batch_ : nullptr;
    const auto accepted = ClockGateResize::run(
        manager_.getWrapper(), manager_.getFastSTA(), *source, manager_.getTimingConstraints(), facts.environment.target_ns, name, net, design_, layout_,
        retained_context_, baseline_, placement_cache_, bypass, facts.balancing_cells, resize, &checks,
        [&](std::string_view supply) -> std::optional<double> { return supplyHeadroom(supply); }, std::move(*baseline_timing_),
        [&](std::span<const PreexistingInstEdit> edits) -> bool { return supplyPrecheck(edits); }, reference, &accepted_paths_);
    if (accepted != 0U) {
      gate_checks_.emplace(key, std::move(checks));
    }
  }

  auto restorePaths(ClockOptContext& facts, std::vector<ClockEvalState>& retained) -> std::optional<OptimizationSummary>
  {
    auto& paths = facts.path_limits;
    paths.clear();
    captureClockPaths(manager_, *design_, layout_, paths, retained_context_);
    if (paths.size() != retained.size())
      return makeFailureSummary("unified_opt_rollback_timing");
    if (paths.size() == 1U)
      EvaluateClockWindows(retained.front(), &paths.begin()->second);
    return std::nullopt;
  }

  auto refreshTiming() -> std::optional<OptimizationSummary>
  {
    if (!retained_.has_value() || !facts_.has_value()) {
      return std::nullopt;
    }
    auto& retained = retained_.value();
    auto& facts = facts_.value();
    placement_cache_->releaseInputInstances();
    if (gate_checks_.empty())
      return facts.path_limits.empty() ? restorePaths(facts, retained) : std::nullopt;
    const auto memory = Utility::releaseMemory();
    CTSLOG.info(Loc::current(), "CTS after gate placement: rss_before_trim_mib=", memory.rss_before_mb, ", rss_after_trim_mib=", memory.rss_after_mb);
    auto resized_routes = std::move(retained_context_);
    facts.path_limits.clear();
    (void) Utility::releaseMemory();
    ClockGateResize::PathTrial* accepted = nullptr;
    if (accepted_paths_) {
      accepted = &*accepted_paths_;
      extractClockPathLimits(*design_->get_clocks().front(), std::move(accepted_paths_->limits), facts.path_limits);
    } else {
      // A bypass or another clock changed the scope. Validate that complete
      // tree against CP1, keeping rejected trial mutations private as well.
      auto& trial = accepted_paths_.emplace();
      accepted = &trial;
      trial.batch = batch_;
      trial.batch.phase = FastStaGateBatch::Phase::kTrial;
      captureClockPaths(manager_, *design_, layout_, facts.path_limits, resized_routes, &trial.batch);
    }
    ScopedFastStaContext resized_context;
    const std::unordered_set<std::string> unchanged_routes;
    auto resized = collect(manager_, *design_, layout_, facts, resized_context, resized_routes.id(), resized_routes.id() ? &unchanged_routes : nullptr);
    if (resized && allLegal(*resized) && facts.path_limits.size() == retained.size()) {
      baseline_->routes.reset();
      retained = std::move(*resized);
      retained_context_ = std::move(resized_context);
      if (!reserveRelocatedCells()) {
        return makeFailureSummary("unified_opt_gate_footprint_unavailable");
      }
      batch_ = std::move(accepted->batch);
      return std::nullopt;
    }
    design_ = std::move(baseline_->design);
    layout_ = std::move(baseline_->layout);
    retained_context_ = std::move(baseline_->routes);
    gate_checks_.clear();
    CTSLOG.warn(Loc::current(), "Pre-CP2 clock gate sizing could not refresh certified timing");
    return restorePaths(facts, retained);
  }

  auto reserveRelocatedCells() -> bool
  {
    if (!facts_.has_value()) {
      return false;
    }
    auto& facts = facts_.value();
    if (const auto id = retained_context_.id()) {
      manager_.getFastSTA().extractClockProposalRoutes(*id, *design_, layout_);
    }
    std::vector<LocalLegalization::CellPlacement> relocated;
    for (const auto& [name, edit] : design_->preexisting_clock_edits().inst_edits) {
      if (edit.slot_width_dbu > 0)
        continue;
      const auto master = manager_.getWrapper().queryCellMasterGeometry(edit.new_master);
      const auto pose = master && edit.new_orientation ? OrientClockCellGeometry(master->footprint, *edit.new_orientation) : std::nullopt;
      if (!pose)
        return false;
      relocated.push_back({edit.new_location, *edit.new_orientation, *pose});
    }
    facts.environment.placement = LocalLegalization::reserveCellPlacements(facts.environment.placement, relocated);
    for (const auto& [key, checks] : gate_checks_)
      resized_->push_back(key);
    CTSLOG.info(Loc::current(), "Pre-CP2 clock gate sizing retained: clocks=", gate_checks_.size());
    return true;
  }
};

}  // namespace

auto ClockOptPassState::runPreCp2WithCheckpoint(std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress,
                                                std::vector<ClockOptKey>& resized_clocks, const std::function<std::optional<OptimizationSummary>()>& resize,
                                                bool cache_pre_resize_paths) -> std::optional<OptimizationSummary>
{
  if (!retained || !facts || !allLegal(*retained) || !retained_design->preexisting_clock_edits().gate_resizes.empty())
    return std::nullopt;

  // Electrical closure discards its checkpoint when CP1 was already legal.
  const bool saved_pre_resize = (history.empty() || history.back().pass != 0U) && saveCheckpoint(0U, history, progress);
  if (cache_pre_resize_paths)
    progress.back().pre_resize_paths = facts->path_limits;
  progress.back().resized_before = resized_clocks.size();
  auto failure = resize();
  if (saved_pre_resize && (failure || retained_design->preexisting_clock_edits().gate_resizes.empty())) {
    history.pop_back();
    // A rejected resize can already have advanced the timing floors.
    restoreProgress(progress, &resized_clocks);
  }
  return failure;
}

auto runPreCp2GateResize(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, ClockPlacementCache* placement_cache,
                         ClockGateResizeBaseline* before_gate_resizes, std::vector<std::pair<std::string, std::string>>* resized_clocks,
                         ScopedFastStaContext& retained_context, std::optional<std::vector<ClockEvalState>>& retained, std::optional<ClockOptContext>& facts,
                         FastStaGateBatch& batch, std::map<std::pair<std::string, std::string>, std::vector<ClockGateHoldCheck>>& gate_checks,
                         ScopedFastStaContext& baseline_timing) -> std::optional<OptimizationSummary>
{
  return PreCp2Transaction(manager, retained_design, layout, placement_cache, before_gate_resizes, resized_clocks, retained_context, retained, facts, batch,
                           gate_checks, baseline_timing)
      .run();
}

}  // namespace icts::optimization
