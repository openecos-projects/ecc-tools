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
 * @file ClusterLevel.hh
 * @brief Cluster split and bounded, monotonic neighbor repair with exact DRV checks.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "CostDrivenKMeans.hh"
#include "DriverPlacement.hh"

namespace icts::clustering {

struct ClusterNode;

struct PulledChild
{
  std::size_t member;
  DriverChoice driver;
};

struct PlacedCluster
{
  LoadGroup members;
  std::optional<DriverChoice> driver;
  std::vector<PulledChild> pulled_children{};
};

class ClusterHuddler
{
 public:
  struct MoveCache
  {
    Point<int> target;
    bool extend_leaves = false;
    std::array<std::vector<std::optional<std::pair<double, std::optional<DriverChoice>>>>, 2U> furthest{};
  };

  ClusterHuddler(std::span<const ClusterNode> nodes, std::span<const std::size_t> ids, const StageTimingModel& timing, const RouteEstimator& routing,
                 double minimum_route_pitch_dbu);

  [[nodiscard]] auto leafAdjacent() const -> bool { return _leaf_adjacent; }
  [[nodiscard]] auto pullBudgetsDbu() const -> std::span<const double> { return _pull_budgets_dbu; }
  [[nodiscard]] auto huddleCluster(const LoadGroup& members, const DriverPlacement& placement, Polarity upstream_polarity, bool extend_leaves = false,
                                   std::optional<Point<int>> toward = std::nullopt, MoveCache* move_cache = nullptr) const -> std::optional<PlacedCluster>;

 private:
  struct MemberSnapshot
  {
    ClockLoad load;
    std::optional<DriverChoice> driver;
    std::vector<ClockLoad> child_loads;
    Rect<int> child_bounds;
    bool trunk = false;
  };

  std::vector<MemberSnapshot> _members;
  std::vector<double> _own_budgets_dbu;
  std::vector<double> _electrical_budgets_dbu;
  std::vector<double> _pull_budgets_dbu;
  double _min_step_dbu;
  bool _leaf_adjacent = true;
  double _min_full_track_cap_per_um = 0.0;
  double _min_routed_cap_per_um = 0.0;
  double _max_hard_cap_pf = 0.0;
  double _dbu_per_um = 0.0;
};

struct ClusterLevelOptions
{
  unsigned max_fanout = 0U;
  Polarity upstream_polarity = Polarity::kNonInverted;
  std::size_t minimum_clusters = 1U;
  bool price_trunk_depth = false;
  std::optional<Point<int>> compression_target;
};

auto BuildClusterLevel(std::span<const ClockLoad> loads, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                       const ClusterLevelOptions& options, AssignmentWork& work, const ClusterHuddler* huddler = nullptr)
    -> std::optional<std::vector<PlacedCluster>>;

}  // namespace icts::clustering
