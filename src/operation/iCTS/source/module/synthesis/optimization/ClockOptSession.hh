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
/** @file ClockOptSession.hh @brief Internal state and cross-unit optimizer contracts. */
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockEvalState.hh"
#include "ClockOptimizer.hh"
#include "ClockTreeModel.hh"
#include "FastSTALiberty.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"

namespace icts::optimization {

struct ConnectedTiming
{
  std::string_view first_leaf;
  TimingWindow arrivals;
  NodeId group = kNoNode;
  std::array<NodeId, 2> early_leaf{kNoNode, kNoNode};
  std::array<NodeId, 2> late_leaf{kNoNode, kNoNode};
};

struct ClockComponents
{
  std::size_t unpaired_leaves = 0U;
  std::string_view earliest_leaf_group;
  std::size_t earliest_leaf_group_size = 0U;
  std::vector<ConnectedTiming> groups;
  std::size_t path_count = 0U;
};

struct EditCounts
{
  std::size_t physical = 0U;
  std::size_t sizing = 0U;
};

struct ElectricalStallState
{
  const std::unordered_set<std::string>* skip_nets = nullptr;
  std::unordered_set<std::string>* stalled_nets = nullptr;
  std::unordered_set<std::string>* dirty_nets = nullptr;
};

inline constexpr std::array<std::string_view, 6> kCheckpoints{"Initial", "ElectricalClosure", "DelayReduction", "PowerAreaRecovery", "SkewBalance", "Polish"};

auto ClockSlewLimitByEdge(const Config&, const SdcClockData&, const std::string&) -> std::array<double, 2>;
auto extractClockPathLimits(const Clock&, FastStaClockPathLimits&&, decltype(ClockOptContext::path_limits)&) -> void;
auto captureClockPaths(DataManager&, const Design&, const ClockLayout&, decltype(ClockOptContext::path_limits)&, ScopedFastStaContext&,
                       FastStaGateBatch* = nullptr, ScopedFastStaContext* = nullptr) -> void;
auto collect(DataManager&, const Design&, const ClockLayout&, ClockOptContext&, ScopedFastStaContext&, std::optional<FastStaContextId> = {},
             const std::unordered_set<std::string>* = nullptr, const std::vector<ClockEvalState>* = nullptr, const RouteLoads* = nullptr,
             std::vector<bool>* = nullptr) -> std::optional<std::vector<ClockEvalState>>;
auto leafWindow(const ClockEvalState&) -> TimingWindow;
auto report(const Design&, const std::vector<ClockEvalState>&, Checkpoint, double, double, std::size_t, bool) -> void;
auto reportPreservedClockBoundaryTiming(const Design&, const ClockEvalState&) -> void;
auto reportCheckpointDepth(const Design&, const ClockEvalState&, std::string_view = "Unified optimization retained") -> void;
auto writeCapacitance(const std::filesystem::path&, const Design&, const ClockLayout&, const std::vector<ClockEvalState>&) -> bool;
auto buildClockRouteEstimator(DataManager&) -> std::unique_ptr<icts::RouteEstimator>;
auto copyPathLimitChecksOnly(const decltype(ClockOptContext::path_limits)&) -> decltype(ClockOptContext::path_limits);
auto stripPathLimitWindows(decltype(ClockOptContext::path_limits)&) -> void;
auto shouldPreservePathLimitsOnRestore(const decltype(ClockOptContext::path_limits)&, const decltype(ClockOptContext::path_limits)&) -> bool;
auto captureFacts(DataManager&, ClockPlacementCache*) -> std::optional<ClockOptContext>;
auto countViolations(const std::vector<ClockEvalState>&) -> std::size_t;
auto countPlacementOnlyEdits(const Design&) -> std::size_t;
auto allLegal(const std::vector<ClockEvalState>&) -> bool;
auto reportResidualViolations(const std::vector<ClockEvalState>&) -> void;
auto lateRiseSkew(const ClockEvalState&) -> std::optional<double>;
auto MeasureClockWns(std::span<const ClockEvalState>) -> ClockWns;
auto clockComponents(const ClockEvalState&, std::vector<NodeId>* = nullptr, std::span<const Branch> = {}) -> ClockComponents;
auto largestGroup(const std::vector<ConnectedTiming>&) -> std::vector<ConnectedTiming>::const_iterator;
auto needsConnectedDelayGuard(const ClockComponents&) -> bool;
auto filtersRecovery(Checkpoint) -> bool;
auto supplyTrace(Checkpoint, bool) -> SupplyTrace;
auto guardsMainRise(Checkpoint, const ClockEvalState&) -> bool;
auto riseSpan(const TimingWindow&) -> double;
auto PreservesMainRise(Checkpoint, const ClockEvalState&, const ClockEvalState&, double, std::vector<DelayConflict>*) -> bool;
auto PreservesConnectedDelay(const ClockEvalState&, const ClockEvalState&, double, std::vector<DelayConflict>*) -> bool;
auto reportConnectedTiming(const ClockEvalState&, double, std::string_view) -> ConnectedTimingSummary;
auto reportOptimizationResult(const Design&, const std::vector<ClockEvalState>&, const std::vector<std::optional<double>>&, double)
    -> std::vector<ClockTimingSummary>;
auto projectedPathArrivals(std::span<const Branch>, const ClockRouteSegmentRc&) -> std::vector<TimingValues>;
auto improvesProjectedPathSkew(const ClockEvalState&, const ClockEvalState&, std::span<const NodeId>, double, const ClockRouteSegmentRc&, double = 0.0) -> bool;
auto preservesRawSlack(const ClockEvalState&, const ClockEvalState&, std::vector<std::size_t>*, std::vector<DelayConflict>*) -> bool;
auto improvesConnectedSinks(const ClockEvalState&, const ClockEvalState&, bool) -> bool;
auto preservesConnectedWindow(const ClockEvalState&, const ClockEvalState&, bool, bool, bool, const TimingWindow&, const TimingWindow&) -> bool;
auto acceptsSetupSummary(const ClockEvalState&, std::size_t, double, double) -> bool;
auto acceptsElectricalClosure(const ClockEvalState&, const ClockEvalState&, bool) -> bool;
auto acceptClockTransaction(Checkpoint, const ClockEvalState&, const ClockEvalState&, double, double, const ClockRouteSegmentRc&, double,
                            std::optional<std::size_t>, std::vector<double>*, std::vector<std::size_t>*, std::vector<DelayConflict>*, double, bool) -> bool;
auto acceptClock(Checkpoint, const ClockEvalState&, const ClockEvalState&, double, double, const ClockRouteSegmentRc&, double,
                 std::optional<std::size_t> = std::nullopt, std::vector<double>* = nullptr, std::vector<std::size_t>* = nullptr,
                 std::vector<DelayConflict>* = nullptr, double = 0.0, bool = false) -> bool;
auto certifyPreDelayGateResize(DataManager&, Design&, ClockLayout&, ClockOptContext&, std::optional<FastStaContextId>, ScopedFastStaContext&,
                               const std::unordered_set<std::string>&, bool&, const RouteLoads*) -> bool;
auto verifyPlacement(const Design&, const Wrapper&) -> ClockCellPlacementStatus;
auto makeClockEnvironment(const ClockOptContext&, const ClockEvalState&, std::optional<StageTimingModel>&, bool recovery_pool = false) -> ClockOptEnv;
auto makeFailureSummary(std::string) -> OptimizationSummary;
auto repairMaterializedViolations(Design&, ClockLayout&, ClockOptContext&, const std::vector<ClockEvalState>&, bool, std::unordered_set<std::string>&,
                                  std::vector<bool>* = nullptr) -> std::optional<EditCounts>;
auto runCheckpoint(Checkpoint, ClockTreeModel&, const ClockEvalState&, double, LateSubtreeSearch*, bool, bool, std::pair<std::size_t, std::size_t>&,
                   const ElectricalStallState*) -> void;
auto areaCeiling(Checkpoint, const ClockEvalState&, const ClockOptEnv&, double) -> double;
auto ExceedsSkewTarget(const TimingWindow&, double) -> bool;
auto RunClockGateLeakageRecoveryProduction(DataManager&, std::unique_ptr<Design>&, ClockLayout&, std::optional<std::vector<ClockEvalState>>&,
                                           std::optional<ClockOptContext>&, ScopedFastStaContext&, bool* = nullptr) -> bool;
auto runOptimizeClockTree(DataManager&, std::unique_ptr<Design>&, ClockLayout&, bool, ScopedFastStaContext*, ClockPlacementCache*,
                          std::unordered_set<std::string>*, ClockGateResizeBaseline*, std::vector<std::pair<std::string, std::string>>*, ScopedFastStaContext*)
    -> OptimizationSummary;
auto runPreCp2GateResize(DataManager&, std::unique_ptr<Design>&, ClockLayout&, ClockPlacementCache*, ClockGateResizeBaseline*,
                         std::vector<std::pair<std::string, std::string>>*, ScopedFastStaContext&, std::optional<std::vector<ClockEvalState>>&,
                         std::optional<ClockOptContext>&, FastStaGateBatch&, std::map<std::pair<std::string, std::string>, std::vector<ClockGateHoldCheck>>&,
                         ScopedFastStaContext&) -> std::optional<OptimizationSummary>;

using ClockOptKey = std::pair<std::string, std::string>;

struct ClockOptProposal
{
  std::vector<Branch> nodes;
  std::vector<ClockTreeEdit> journal;
  EditCounts edits;
  double ceiling = 0.0;
  double track_delay = 0.0;
  std::optional<std::size_t> padding_limit;
  bool topology = false;
  bool coupled = false;
};

enum class ClockTrialScope
{
  kFull,
  kCompactTrunks,
  kRowRepair,
  kDepthRelief,
  kPinAccess
};

struct ClockOptTrialState
{
  using Proposal = ClockOptProposal;
  using TrialScope = ClockTrialScope;
  using RouteLoadFn = std::function<RouteLoads(const std::vector<ClockEvalState>&)>;
  using RecordAreaFn = std::function<void(Checkpoint, std::size_t, const ClockEvalState&, const ClockEvalState&)>;
  using WitnessFn = std::function<std::vector<ClockPathBudget>(const ClockEvalState&, const ClockEvalState&, double)>;
  using HoldFn = std::function<bool(const Design&, const ClockLayout&, const ScopedFastStaContext&, ScopedFastStaContext*)>;
  using SetupFn = std::function<bool(Checkpoint, const std::vector<ClockEvalState>&)>;
  using PeerFn
      = std::function<bool(Design&, ClockLayout&, std::span<const Proposal>, unsigned, std::unordered_set<std::string>&, std::unordered_set<std::string>&)>;
  DataManager& manager;
  std::unique_ptr<Design>& retained_design;
  ClockLayout& layout;
  bool track_sizing_edits;
  ClockPlacementCache* placement_cache;
  std::optional<ClockOptContext>& facts;
  std::optional<std::vector<ClockEvalState>>& retained;
  ScopedFastStaContext& retained_context;
  std::vector<double>& delay_area_limit;
  std::vector<double>& cp2_area;
  std::vector<std::optional<std::size_t>>& skew_depth_limit;
  std::vector<std::optional<double>>& skew_area_limit;
  std::vector<double>& recovered_area;
  std::vector<bool>& needs_trunk_reclamation;
  std::vector<bool>& coupling_committed;
  std::vector<bool>& hidden_minimum;
  std::vector<bool>& clock_optimized;
  std::map<ClockOptKey, std::vector<ClockGateHoldCheck>>& gate_checks;
  FastStaGateBatch& batch;
  PeerFn apply_peers;
  std::function<bool(std::size_t)> combine_pin_access;
  RouteLoadFn routed_loads;
  RecordAreaFn record_area;
  WitnessFn setup_witnesses;
  HoldFn preserves_hold;
  SetupFn preserves_setup;
  auto tryClock(Checkpoint, std::size_t, std::size_t, std::span<const double> = {}, std::vector<double>* = nullptr, ClockTrialScope = ClockTrialScope::kFull,
                std::vector<NodeId>* = nullptr, bool = false, LateSubtreeSearch* = nullptr, std::vector<ClockTreeEdit>* = nullptr, ClockOptProposal* = nullptr,
                std::vector<ClockPathBudget>* = nullptr, bool* = nullptr, std::span<const ClockOptProposal> = {}, ElectricalStallState* = nullptr)
      -> EditCounts;
};

auto runClockOptTrial(ClockOptTrialState&, Checkpoint, std::size_t, std::size_t, std::span<const double>, std::vector<double>*, ClockTrialScope,
                      std::vector<NodeId>*, bool, LateSubtreeSearch*, std::vector<ClockTreeEdit>*, ClockOptProposal*, std::vector<ClockPathBudget>*, bool*,
                      std::span<const ClockOptProposal>, ElectricalStallState*) -> EditCounts;

struct ClockOptPassState
{
  using Proposal = ClockOptProposal;
  using TrialScope = ClockTrialScope;
  struct Progress
  {
    EditCounts edits;
    std::vector<bool> optimized;
    std::unordered_set<std::string> balancing;
    decltype(ClockOptEnv::placement) placement;
    std::map<ClockOptKey, std::vector<ClockGateHoldCheck>> gate_checks;
    std::vector<decltype(FastStaGateBatch::State::retained)> floors;
    std::vector<std::uint64_t> negative_keys;
    std::vector<bool> windows_complete;
    std::optional<decltype(ClockOptContext::path_limits)> pre_resize_paths;
    std::optional<std::size_t> resized_before;
  };
  struct DelayRetry
  {
    std::vector<ClockTreeEdit> journal;
    std::vector<ClockPathBudget> witnesses;
  };
  DataManager& manager;
  std::unique_ptr<Design>& retained_design;
  ClockLayout& layout;
  bool track_sizing_edits;
  ClockPlacementCache* placement_cache;
  std::optional<ClockOptContext>& facts;
  std::optional<std::vector<ClockEvalState>>& retained;
  ScopedFastStaContext& retained_context;
  FastStaGateBatch& batch;
  std::vector<bool>& coupling_committed;
  std::vector<bool>& hidden_minimum;
  std::vector<bool>& clock_optimized;
  EditCounts& accepted_edits;
  std::vector<double>& delay_area_limit;
  std::vector<double>& cp2_area;
  std::vector<std::optional<std::size_t>>& skew_depth_limit;
  std::vector<std::optional<double>>& skew_area_limit;
  std::vector<double>& recovered_area;
  std::map<ClockOptKey, std::vector<ClockGateHoldCheck>>& gate_checks;
  ClockOptTrialState& trial;
  ClockOptTrialState::PeerFn apply_peers;
  std::function<bool(std::size_t)> combine_pin_access;
  ClockOptTrialState::RouteLoadFn routed_loads;
  ClockOptTrialState::RecordAreaFn record_area;
  ClockOptTrialState::WitnessFn setup_witnesses;
  ClockOptTrialState::HoldFn preserves_hold;
  ClockOptTrialState::SetupFn preserves_setup;
  auto tryFiltered(Checkpoint, std::size_t, std::size_t, std::span<const double>, LateSubtreeSearch*, std::vector<ClockTreeEdit>&,
                   std::vector<ClockPathBudget>&, std::span<const Proposal> = {}) -> EditCounts;
  auto tryBatch(Checkpoint, std::vector<bool>&, std::vector<DelayRetry>&) -> EditCounts;
  auto refineAccess(Checkpoint, std::size_t, std::size_t) -> EditCounts;
  auto saveCheckpoint(unsigned pass, std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress) const -> bool;
  auto advanceWithCheckpoint(Checkpoint checkpoint, std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress, bool compact = true) -> EditCounts;
  auto runPreCp2WithCheckpoint(std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress, std::vector<ClockOptKey>& resized_clocks,
                               const std::function<std::optional<OptimizationSummary>()>& resize, bool cache_pre_resize_paths = true)
      -> std::optional<OptimizationSummary>;
  auto restoreProgress(std::vector<Progress>& progress, std::vector<ClockOptKey>* resized_clocks = nullptr) -> bool;
  auto advance(Checkpoint) -> EditCounts;
};

auto ReleaseTransientOptimizationState(DataManager& manager, std::optional<ClockOptContext>& facts, std::optional<std::vector<ClockEvalState>>& retained,
                                       std::vector<ClockOptPassState::Progress>& progress, ScopedFastStaContext& retained_context,
                                       ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache) -> void;

}  // namespace icts::optimization
