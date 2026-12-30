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
/**
 * @file ClusterTree.hh
 * @brief Bottom-up tree records used for top closure and topology materialization.
 */

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "ClusterLevel.hh"
#include "ClusterSynthesizer.hh"

namespace icts::clustering {

inline constexpr double kClosureTolerance = 1e-9;

enum class TrunkOrigin : std::uint8_t
{
  kNone,
  kJunction,
  kRepeater,
  kPadding
};

struct ClusterNode
{
  ClockLoad load;
  LoadGroup children;
  std::optional<DriverChoice> driver = std::nullopt;
  std::size_t height = 0U;
  TrunkOrigin origin = TrunkOrigin::kNone;
};

enum class ClosureMemoization : std::uint8_t
{
  kEnabled,
  kDisabled,
};

struct ClosedTree
{
  LoadGroup roots;
  ClusterSynthMetrics metrics;
  std::size_t direct_roots = 0U;
  std::string_view candidate_kind = "direct";
  DriverAnchorPullStats pulls{};
};

struct ContractionRouteReserve
{
  double wire_um = 0.0;
  std::optional<double> exterior_um = std::nullopt;

  [[nodiscard]] auto permits(double wire_delta_um, double exterior_delta_um) const -> bool
  {
    if (exterior_um) {
      return wire_delta_um <= wire_um && exterior_delta_um <= *exterior_um;
    }
    return std::max(0.0, wire_delta_um) + std::max(0.0, exterior_delta_um) <= wire_um;
  }
};

struct RadialTree
{
  std::vector<ClusterNode> nodes;
  ClosedTree tree;
};

struct DirectClosureRejections
{
  std::size_t fanout = 0U;
  std::size_t polarity = 0U;
  std::size_t route = 0U;
  std::size_t cap = 0U;
  std::size_t driver_model = 0U;
  std::size_t driver_slew = 0U;
  std::size_t child_slew = 0U;
};

struct TreeLevel
{
  std::array<LoadGroup, 2U> cohorts{};
  std::array<std::vector<PlacedCluster>, 2U> clusters{};
};

using ArrivalFrontier = std::set<std::pair<double, std::size_t>>;

auto AdvanceStalledFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                            const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, bool early_only) -> bool;

struct DeliveredSlew
{
  EdgeValues late{};
  EdgeValues early{};
};

auto RefreshPlacedTiming(const ClusterSynthInput& input, const RouteEstimator& routing, const std::vector<ClusterNode>& nodes, ClosedTree& tree) -> bool;

auto ClosedDriverSlews(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClusterNode> nodes, const LoadGroup& roots)
    -> std::vector<DeliveredSlew>;

auto BuildTreeLevel(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, TreeLevel& level, AssignmentWork& work, bool price_trunk_depth = false, bool compress_trunks = false)
    -> bool;

auto AppendCluster(std::vector<ClusterNode>& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t;

auto DiscardUnusedHubs(std::vector<ClusterNode>& nodes, std::size_t before, LoadGroup& roots) -> void;

auto BetterClosure(const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent) -> bool;

auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent) -> bool;
auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent, double target_skew_ns, bool prioritize_depth = false, double stage_delay_ns = 0.0)
    -> bool;

auto TargetRadialDepth(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, std::span<const ClusterNode> nodes,
                       const LoadGroup& frontier) -> std::size_t;

auto PlanRadialTree(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, const LoadGroup& frontier, std::size_t max_depth, const ClusterSynthMetrics* incumbent = nullptr,
                    std::size_t incumbent_entries = 0U, double exterior_limit_um = std::numeric_limits<double>::infinity()) -> std::optional<RadialTree>;

auto CertifyRadialTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, LoadGroup& roots) -> std::optional<ClusterSynthMetrics>;

[[nodiscard]] auto CompactTierDepthAllowance(const ClusterSynthMetrics& tier, const ClusterSynthMetrics& direct, double stage_delay_ns) -> std::size_t;
// One extra compact tier may still share wire after the initial fanout
// search. Stop once the frontier fits the source or three tiers are priced.
[[nodiscard]] constexpr auto ExtendCompactTierSearch(unsigned step, unsigned limit, std::size_t active, std::size_t fanout, bool saves_buffers, bool saves_wire)
    -> bool
{
  return step == limit && step <= 2U && active > fanout && active <= 2U * fanout * fanout && saves_buffers && saves_wire;
}

[[nodiscard]] auto KeepLowerCostTier(const ClusterSynthMetrics& tier, const ClusterSynthMetrics& direct, double stage_delay_ns, double target_skew_ns) -> bool;

// A local winner may itself be ineligible for the handoff.
[[nodiscard]] inline auto WinsProjectedHandoff(const ClusterSynthMetrics& projected, const ClusterSynthMetrics& local, const ClusterSynthMetrics* incumbent,
                                               double stage_delay_ns, double target_skew_ns, bool expensive_padding, std::size_t balance_depth) -> bool
{
  const auto budget = incumbent ? incumbent->max_path_depth : balance_depth;
  const auto count = [](const auto& m) { return m.internal_fanouts.size() + m.leaf_fanouts.size(); };
  // Shared delay pads consume both wire and sites. Price their alternative
  // inside the full depth allowance, even if the local tree could win.
  if (expensive_padding && projected.max_path_depth <= budget && count(projected) < count(local) && projected.routed_wirelength_um < local.routed_wirelength_um
      && projected.skewNs() <= local.skewNs()
      && projected.routed_wirelength_um * projected.arrival_max_ns < local.routed_wirelength_um * local.arrival_max_ns) {
    return true;
  }
  return incumbent && !KeepLowerCostTier(local, *incumbent, stage_delay_ns, target_skew_ns)
         && KeepLowerCostTier(projected, *incumbent, stage_delay_ns, target_skew_ns);
}

[[nodiscard]] auto ShouldDropRootRepeater(const ClusterSynthMetrics& dropped, const ClusterSynthMetrics& incumbent, double target_skew_ns) -> bool;

[[nodiscard]] auto TrunkExtensionDbu(std::span<const ClusterNode> nodes, const LoadGroup& roots) -> double;

auto PrefersDepthCompression(const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent, double area_allowance, double target_skew_ns) -> bool;
auto BetterDrivenSourceClosure(const ClosedTree& candidate, const ClosedTree& incumbent, double target_skew_ns) -> bool;

auto CanCloseFrontier(std::size_t count, std::size_t fanout) -> bool;

auto PullDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id,
                       DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns = 0.0) -> void;
auto PullFrontierDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                               std::span<const std::size_t> hubs, DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns) -> void;

auto AbsorbBuiltChildren(const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id, unsigned max_fanout, double target_skew_ns)
    -> bool;

auto RepeaterReachUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um) -> double;
auto RepeaterReachUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, const ClockLoad& child) -> double;
auto LoadedRadialAdvanceUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, double pin_cap_pf,
                           double receiver_span_dbu) -> double;
struct RadialPullCoverage
{
  std::size_t depth;
  double source_um;
  double stage_um;
  std::size_t moved;
};

auto PullRadialDeficitLeaves(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                             std::vector<ClusterNode>& nodes, LoadGroup& frontier, std::size_t depth, std::size_t source_entries)
    -> std::optional<RadialPullCoverage>;

class RootClosureCache;

struct WideClosure
{
  ClosedTree tree;
  std::vector<ClusterNode> suffix;
  std::size_t before = 0U;
};

struct ClosureSelectionState
{
  std::optional<ClosedTree> best = std::nullopt;
  std::optional<ClosedTree> best_mixed = std::nullopt;
  std::vector<ClusterNode> best_suffix;
  std::size_t best_before = 0U;
  std::optional<ClosedTree> best_legal_mixed = std::nullopt;
  std::vector<ClusterNode> best_legal_mixed_suffix;
  std::size_t best_legal_mixed_before = 0U;
  std::optional<WideClosure> best_two_stage = std::nullopt;
  DirectClosureRejections direct_rejections{};
  std::set<LoadGroup> priced_direct_frontiers;
  bool prioritize_depth = false;
  bool balance_depth = false;
  bool price_driven_source = false;
  bool price_source_headroom = false;
  bool contract_frontier_closures = false;
  bool compress_trunks = false;
  std::size_t priced_frontiers = 0;
  std::size_t pruned_frontiers = 0;
  bool preserve_balanced_skew = false;
  std::size_t geometric_depth = 0U;
  std::shared_ptr<RootClosureCache> cache;
  std::chrono::steady_clock::duration closure_time{};

  // Tier candidates use separate caches and frontiers, but all must
  // measure pin access against the same driven source.
  [[nodiscard]] auto takeTier() -> ClosureSelectionState
  {
    auto incumbent = std::exchange(*this, ClosureSelectionState{});
    price_driven_source = incumbent.price_driven_source;
    return incumbent;
  }
};

auto AdvanceIsolatedLoad(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         const ClockLoad& load, const Point<int>& toward, bool allow_lateral_escape = false, std::span<const Point<int>> forbidden = {},
                         RootClosureCache* cache = nullptr) -> std::optional<DriverChoice>;

// One cache belongs to one immutable input, timing model, router and append-only ascent.
void ResetRootClosureFrontier(RootClosureCache& cache);
auto MakeRootClosureCache(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing) -> std::shared_ptr<RootClosureCache>;

enum class GeometricTiming
{
  kSpatialCorridor,
  kSpatialUnsplit,
  kShortestRoute,
  kArrivalBalanced,
  kProjectedCohorts,
  kCompactArrivalBalanced,
  kCompactShiftedHubs,
  kDepthNeutral,
  kBalanceOnShortestRoute,
};

// Along an editable edge, shared_ns is the part of the remaining
// deficit that can be lifted before the latest descendant hits its limit.
struct ArmDemand
{
  double deficit_ns;
  double shared_ns;
};

struct PadAllocation
{
  std::size_t slots = 0U;
  double delay_ns = 0.0;
  double uncovered_ns = 0.0;

  [[nodiscard]] auto rate(std::size_t remaining, double required, std::size_t depth_room) const -> double
  {
    return std::max(remaining ? delay_ns / remaining : 0.0, depth_room ? required / depth_room : 0.0);
  }
};

[[nodiscard]] auto AllocateSharedPads(std::span<const ArmDemand> arms, double stage_delay_ns, std::size_t budget) -> PadAllocation;

struct GeometricTrunkStats
{
  std::size_t inserted_pads = 0U;
  std::size_t pad_budget = 0U;
  std::size_t base_pad_budget = 0U;
  std::size_t extended_pads = 0U;
  std::size_t subtree_buffers = 0U;
  std::size_t arrival_splits = 0U;
  std::size_t shifted_hubs = 0U;
  std::size_t feeder_stages = 0U;
  EdgeValues entry_slew_ns{};
  bool source_facing = false;
  bool radial_split = false;
  double max_split_spread_ns = 0.0;
  std::size_t edge_attempts = 0U;
  std::size_t mixed_forks = 0U;
  std::size_t mixed_descents_before_padding = 0U;
  std::size_t mixed_fork_padded_endpoints = 0U;
  std::size_t first_padded_endpoints = 0U;
  std::size_t max_padded_endpoints = 0U;
  std::size_t reloaded_stages = 0U;
  std::size_t requeued_edges = 0U;
  std::size_t depth_limited_edges = 0U;
  std::size_t rejected_pad_edges = 0U;
  std::size_t retained_early_edges = 0U;
  double initial_skew_ns = 0.0;
  double retained_window_floor_ns = 0.0;
  double final_skew_ns = 0.0;
  double target_arrival_ns = 0.0;
  double final_latest_ns = 0.0;
  std::size_t initial_depth = 0U;
  std::size_t depth_cap = 0U;
  std::size_t final_depth = 0U;
};

// Compare completed source connections, including their electrical recovery.
// A timing partition must pay for its extra entrances on the routed tree.
[[nodiscard]] inline auto KeepSourceFlight(const ClusterSynthMetrics& split, const GeometricTrunkStats& split_stats, const ClusterSynthMetrics& whole,
                                           const GeometricTrunkStats& whole_stats, double goal) -> bool
{
  if (split.max_path_depth > whole.max_path_depth || split_stats.feeder_stages > whole_stats.feeder_stages)
    return false;
  const auto before = std::max(whole.skewNs(), goal);
  const auto after = std::max(split.skewNs(), goal);
  const bool exhausted = whole_stats.pad_budget != 0U && whole_stats.inserted_pads >= whole_stats.pad_budget;
  if (exhausted && before > goal && after <= goal)
    return true;
  if (before <= goal && after > goal)
    return false;
  // Price both completed trees on the same wire-time envelope as the
  // tier comparison. Spending extra metal also requires a shorter
  // critical path and a lower area-delay product.
  if (split.routed_wirelength_um >= whole.routed_wirelength_um
      && (after >= before || split.arrival_max_ns >= whole.arrival_max_ns
          || split.buffer_area_um2 * split.arrival_max_ns >= whole.buffer_area_um2 * whole.arrival_max_ns))
    return false;
  return split.routed_wirelength_um * (split.arrival_max_ns + after) < whole.routed_wirelength_um * (whole.arrival_max_ns + before);
}

auto BuildGeometricTrunk(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         std::vector<ClusterNode>& nodes, const LoadGroup& frontier, RootClosureCache& cache,
                         GeometricTiming objective = GeometricTiming::kArrivalBalanced, GeometricTrunkStats* stats = nullptr, std::size_t max_depth_cap = 0U)
    -> std::optional<LoadGroup>;

auto BalanceGeometricTrunk(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                           std::vector<ClusterNode>& nodes, std::size_t first, const LoadGroup& roots, std::size_t frontier_size, RootClosureCache& cache,
                           GeometricTrunkStats& stats, std::size_t max_depth_cap = 0U) -> bool;

auto JoinSparseTrunkCorridors(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                              std::vector<ClusterNode>& nodes, LoadGroup& frontier, RootClosureCache* cache = nullptr) -> bool;

auto BufferedLegStageLimit(double length, double spacing, double station_pitch, double reach, double source_reach_dbu, double snap_dbu, double minimum)
    -> double;

auto CanRetainMixedRoots(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClusterNode> nodes, const LoadGroup& roots) -> bool;

auto CloseTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
               std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const TreeLevel* level = nullptr,
               DirectClosureRejections* direct_rejections = nullptr, RootClosureCache* cache = nullptr, ClosureMemoization reuse = ClosureMemoization::kEnabled,
               bool prefer_shallow = false, bool price_driven_source = false) -> std::optional<ClosedTree>;

auto RecoverSourceClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                          std::vector<ClusterNode>& nodes, const LoadGroup& frontier) -> std::optional<ClosedTree>;

auto CompactClosedTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree, ClosureMemoization reuse = ClosureMemoization::kEnabled, bool compress_depth = false,
                       std::optional<double> skew_ceiling_ns = std::nullopt) -> void;

auto ContractTreeDepth(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree) -> void;

auto CompactPromotedTrunks(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                           ClosedTree& tree) -> void;

auto BalanceDrivenRootStages(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                             ClosedTree& tree) -> void;

auto AlignBoundaryBranches(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                           std::vector<ClusterNode>& nodes, ClosedTree& tree, LoadGroup& delay_nodes) -> std::size_t;

auto MaterializeTree(const ClusterSynthInput& input, std::span<const ClusterNode> nodes, std::span<const std::size_t> roots,
                     std::span<const std::size_t> delay_nodes = {}) -> ClockBuildResult;

}  // namespace icts::clustering
