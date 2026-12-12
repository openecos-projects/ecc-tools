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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "PGModel.hpp"
#include "Row.hpp"

namespace ifp {

using PGIntervals = std::vector<std::pair<int32_t, int32_t>>;

inline void mergePGIntervals(PGIntervals& intervals)
{
  std::sort(intervals.begin(), intervals.end());
  size_t count = 0;
  for (const auto& [low, high] : intervals) {
    if (count > 0 && low <= intervals[count - 1].second) {
      intervals[count - 1].second = std::max(high, intervals[count - 1].second);
    } else {
      intervals[count++] = {low, high};
    }
  }
  intervals.resize(count);
}

inline auto firstOverlappingInterval(const PGIntervals& intervals, int32_t low)
{
  return std::upper_bound(intervals.begin(), intervals.end(), low, [](int32_t x, const auto& span) { return x < span.second; });
}

inline const std::string& rowRailNet(const PGModel& model, const Row& row, bool top)
{
  const bool flat = row.get_orient() == PlacementOrientation::kN || row.get_orient() == PlacementOrientation::kFN;
  return flat == top ? model.get_default_power_net_name() : model.get_default_ground_net_name();
}

}  // namespace ifp
