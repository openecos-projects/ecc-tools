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
 * @file CostDrivenKMeans.hh
 * @brief Spatially indexed, capacity-guarded clock load assignment.
 */

#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "synthesis/model/ClockLoad.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::clustering {

using LoadGroup = std::vector<std::size_t>;

struct AssignmentWork
{
  std::size_t nearest_queries = 0U;
  std::size_t candidates_scored = 0U;
};

struct AssignmentSplits
{
  std::size_t fanout = 0U;
  std::size_t cap = 0U;
  std::size_t full_track = 0U;
};

auto AssignClockLoads(std::span<const ClockLoad> loads, const RouteEstimator& routing, const MasterTiming& capacity, unsigned max_fanout,
                      std::size_t minimum_clusters, AssignmentWork& work, std::span<const double> pull_budgets_dbu = {}, AssignmentSplits* splits = nullptr,
                      bool leaf_adjacent = false, bool promoted_trunks = false, bool promoted_partitions = false, bool promoted_reach = false)
    -> std::vector<LoadGroup>;

auto PullToward(const Point<int>& origin, const Point<int>& target, double budget_dbu) -> Point<int>;

auto NearestGroups(std::span<const Point<int>> centers) -> std::vector<LoadGroup>;
auto NearestGroups(std::span<const Point<int>> centers, std::span<const Point<int>> query_points) -> std::vector<LoadGroup>;

}  // namespace icts::clustering
