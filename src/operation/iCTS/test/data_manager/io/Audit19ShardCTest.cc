// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

#include "WrapperClockPinAccessChannels.hh"
#include "data_manager/summary/StageSummary.hh"
#include "gtest/gtest.h"
#include "synthesis/model/ClockLoad.hh"

namespace icts_test {

TEST(Audit19Shard, ClockLoadArrivalOffsetMovesAllFiniteWindows)
{
  icts::ClockLoad load;
  load.arrival_min_ns = 0.2;
  load.arrival_max_ns = 0.4;
  load.late_arrivals.min_ns = {0.3, std::numeric_limits<double>::infinity()};
  load.late_arrivals.max_ns = {0.5, -std::numeric_limits<double>::infinity()};

  load.applyArrivalOffset(0.25);

  EXPECT_DOUBLE_EQ(load.arrival_min_ns, 0.45);
  EXPECT_DOUBLE_EQ(load.arrival_max_ns, 0.65);
  EXPECT_DOUBLE_EQ(load.insertion_offset_ns, 0.25);
  EXPECT_DOUBLE_EQ(load.late_arrivals.min_ns[0], 0.55);
  EXPECT_DOUBLE_EQ(load.late_arrivals.max_ns[0], 0.75);
  EXPECT_TRUE(std::isinf(load.late_arrivals.min_ns[1]));
}

TEST(Audit19Shard, QoRSummaryRetains64BitWirelength)
{
  static_assert(sizeof(decltype(icts::QorSummary{}.max_clock_net_wirelength_dbu)) >= sizeof(std::int64_t));
  icts::QorSummary summary;
  summary.max_clock_net_wirelength_dbu = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) + 1000;
  EXPECT_GT(summary.max_clock_net_wirelength_dbu, std::numeric_limits<std::int32_t>::max());
}

}  // namespace icts_test

namespace {

using icts::ClockWireRect;
using icts::MacroRouteObstructions;

void AppendPinchedPairBrute(MacroRouteObstructions& lower, MacroRouteObstructions& upper, bool vertical, std::vector<ClockWireRect>& blocked,
                            bool placement_halo_only, int64_t reach, int64_t route_reach)
{
  const auto across_channel = [vertical](ClockWireRect box) -> ClockWireRect {
    if (!vertical) {
      std::swap(box.xmin, box.ymin);
      std::swap(box.xmax, box.ymax);
    }
    return box;
  };
  for (const auto& first : lower.channelBoxes()) {
    const auto a = across_channel(first);
    for (const auto& second : upper.channelBoxes()) {
      const auto b = across_channel(second);
      const auto overlap_low = std::max(a.ymin, b.ymin);
      const auto overlap_high = std::min(a.ymax, b.ymax);
      const auto gap = b.xmin - a.xmax;
      if (gap <= 0 || gap > reach || (placement_halo_only && gap <= route_reach) || overlap_low >= overlap_high) {
        continue;
      }
      blocked.push_back(across_channel({a.xmin, overlap_low, b.xmax, overlap_high}));
    }
  }
}

void AppendPinchedChannelsBrute(std::vector<MacroRouteObstructions>& macros, bool vertical, std::vector<ClockWireRect>& blocked, bool placement_halo_only)
{
  const auto across_channel = [vertical](ClockWireRect box) -> ClockWireRect {
    if (!vertical) {
      std::swap(box.xmin, box.ymin);
      std::swap(box.xmax, box.ymax);
    }
    return box;
  };
  for (std::size_t lower_id = 0; lower_id < macros.size(); ++lower_id) {
    auto& lower = macros[lower_id];
    const auto lower_bounds = across_channel(lower.bounds);
    for (std::size_t upper_id = 0; upper_id < macros.size(); ++upper_id) {
      if (upper_id == lower_id) {
        continue;
      }
      auto& upper = macros[upper_id];
      const auto route_reach = lower.route_halo + upper.route_halo;
      const auto full_reach = std::max(lower.route_halo, lower.upper_halo) + std::max(upper.route_halo, upper.lower_halo);
      const auto reach = placement_halo_only ? full_reach : route_reach;
      if (reach <= 0 || (placement_halo_only && full_reach <= route_reach)) {
        continue;
      }
      const auto upper_bounds = across_channel(upper.bounds);
      if (lower_bounds.xmin >= upper_bounds.xmax || upper_bounds.xmin - lower_bounds.xmax > reach
          || std::max(lower_bounds.ymin, upper_bounds.ymin) >= std::min(lower_bounds.ymax, upper_bounds.ymax)) {
        continue;
      }
      AppendPinchedPairBrute(lower, upper, vertical, blocked, placement_halo_only, reach, route_reach);
    }
  }
}

auto MakePinchedChannelMacros() -> std::vector<MacroRouteObstructions>
{
  const auto macro = [](ClockWireRect bounds, int64_t route_halo, int64_t lower_halo = 0, int64_t upper_halo = 0) -> MacroRouteObstructions {
    MacroRouteObstructions result;
    result.bounds = bounds;
    result.layers = {{bounds}};
    result.route_halo = route_halo;
    result.lower_halo = lower_halo;
    result.upper_halo = upper_halo;
    return result;
  };
  return {
      macro({15, 0, 25, 10}, 3),  macro({0, 0, 10, 10}, 3),        macro({30, 0, 40, 10}, 0),
      macro({15, 20, 25, 30}, 3), macro({50, 0, 60, 10}, 1, 0, 5), macro({65, 0, 75, 10}, 1, 5, 0),
  };
}

void ExpectPinchedChannelsMatchBrute(bool placement_halo_only)
{
  auto indexed_macros = MakePinchedChannelMacros();
  auto brute_macros = indexed_macros;
  std::vector<ClockWireRect> indexed;
  std::vector<ClockWireRect> brute;
  icts::appendPinchedChannels(indexed_macros, true, indexed, placement_halo_only);
  AppendPinchedChannelsBrute(brute_macros, true, brute, placement_halo_only);
  std::ranges::sort(indexed, {}, [](const auto& rect) -> std::array<int64_t, 4> { return {rect.xmin, rect.ymin, rect.xmax, rect.ymax}; });
  std::ranges::sort(brute, {}, [](const auto& rect) -> std::array<int64_t, 4> { return {rect.xmin, rect.ymin, rect.xmax, rect.ymax}; });
  EXPECT_EQ(indexed, brute);
}

}  // namespace

TEST(Audit19Shard, IndexedPinchedChannelsMatchBruteForceForBothHaloModes)
{
  ExpectPinchedChannelsMatchBrute(false);
  ExpectPinchedChannelsMatchBrute(true);
}
