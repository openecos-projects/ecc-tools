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

#include <array>
#include <cstddef>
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

struct ClusterNode
{
  ClockLoad load;
  LoadGroup children;
  std::optional<DriverChoice> driver = std::nullopt;
  std::size_t height = 0U;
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

auto BuildTreeLevel(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, TreeLevel& level, AssignmentWork& work) -> bool;

auto AppendCluster(std::vector<ClusterNode>& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t;

auto DiscardUnusedHubs(std::vector<ClusterNode>& nodes, std::size_t before, LoadGroup& roots) -> void;

auto BetterClosure(const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent) -> bool;

auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent) -> bool;
auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent, double target_skew_ns, bool prioritize_depth = false) -> bool;

[[nodiscard]] auto ShouldDropRootRepeater(const ClusterSynthMetrics& dropped, const ClusterSynthMetrics& incumbent, double target_skew_ns) -> bool;

auto CanCloseFrontier(std::size_t count, std::size_t fanout) -> bool;

auto PullDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id,
                       DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns = 0.0) -> void;
auto PullFrontierDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                               std::span<const std::size_t> hubs, DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns) -> void;

auto AbsorbBuiltChildren(const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id, unsigned max_fanout, double target_skew_ns)
    -> bool;

auto RepeaterReachUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um) -> double;
auto RepeaterReachUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, const ClockLoad& child) -> double;

class RootClosureCache;

auto AdvanceIsolatedLoad(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         const ClockLoad& load, const Point<int>& toward, bool allow_lateral_escape = false, std::span<const Point<int>> forbidden = {},
                         RootClosureCache* cache = nullptr) -> std::optional<DriverChoice>;

// One cache belongs to one immutable input, timing model, router and append-only ascent.
void ResetRootClosureFrontier(RootClosureCache& cache);
auto MakeRootClosureCache(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing) -> std::shared_ptr<RootClosureCache>;

auto CloseTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
               std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const TreeLevel* level = nullptr,
               DirectClosureRejections* direct_rejections = nullptr, RootClosureCache* cache = nullptr, ClosureMemoization reuse = ClosureMemoization::kEnabled)
    -> std::optional<ClosedTree>;

auto RecoverSourceClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                          std::vector<ClusterNode>& nodes, const LoadGroup& frontier) -> std::optional<ClosedTree>;

auto CompactClosedTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree, ClosureMemoization reuse = ClosureMemoization::kEnabled) -> void;

auto MaterializeTree(const ClusterSynthInput& input, std::span<const ClusterNode> nodes, std::span<const std::size_t> roots) -> ClockBuildResult;

}  // namespace icts::clustering
