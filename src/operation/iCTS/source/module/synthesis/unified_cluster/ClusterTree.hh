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
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "ClusterLevel.hh"
#include "UnifiedClusterEngine.hh"

namespace icts::unified_cluster {

struct ClusterNode
{
  TimedClockLoad load;
  LoadGroup children;
  std::optional<DriverChoice> driver = std::nullopt;
};

struct ClosedTree
{
  LoadGroup roots;
  UnifiedClusterMetrics metrics;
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

auto BuildTreeLevel(const UnifiedClusterInput& input, const TierTimingModel& timing, const ClusterRouting& routing, const DriverCandidatePlacement& placement,
                    std::span<const ClusterNode> nodes, TreeLevel& level, AssignmentWork& work) -> bool;

auto AppendCluster(std::vector<ClusterNode>& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t;

auto DiscardUnusedHubs(std::vector<ClusterNode>& nodes, std::size_t before, LoadGroup& roots) -> void;

auto BetterClosure(const UnifiedClusterMetrics& candidate, const UnifiedClusterMetrics& incumbent) -> bool;

auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent) -> bool;

[[nodiscard]] auto ShouldDropRootRepeater(const UnifiedClusterMetrics& dropped, const UnifiedClusterMetrics& incumbent, double target_skew_ns) -> bool;

auto CanCloseFrontier(std::size_t count, std::size_t fanout) -> bool;

auto PullDriverAnchors(const ClusterRouting& routing, const DriverCandidatePlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id,
                       DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns = 0.0) -> void;

auto AdvanceIsolatedLoad(const UnifiedClusterInput& input, const ClusterRouting& routing, const DriverCandidatePlacement& placement,
                         const TierTimingModel& timing, const TimedClockLoad& load, const Point<int>& toward) -> std::optional<DriverChoice>;

auto CloseTree(const UnifiedClusterInput& input, const ClusterRouting& routing, const DriverCandidatePlacement& placement, const TierTimingModel& timing,
               std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const TreeLevel* level = nullptr,
               DirectClosureRejections* direct_rejections = nullptr) -> std::optional<ClosedTree>;

auto MaterializeTree(const UnifiedClusterInput& input, std::span<const ClusterNode> nodes, std::span<const std::size_t> roots) -> Topology::Build;

}  // namespace icts::unified_cluster
