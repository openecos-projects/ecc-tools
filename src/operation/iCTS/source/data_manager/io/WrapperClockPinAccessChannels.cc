// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may obtain a copy of the Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING, BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/** @file WrapperClockPinAccessChannels.cc
 *  @brief Channel obstruction data and pinched-channel indexing.
 */
#include "WrapperClockPinAccessChannels.hh"

#include <algorithm>
#include <iterator>
#include <limits>
#include <ranges>
#include <utility>

#include "boost/geometry/algorithms/intersects.hpp"
#include "boost/geometry/geometries/box.hpp"
#include "boost/geometry/geometries/point.hpp"
#include "boost/geometry/index/rtree.hpp"
namespace icts {
namespace {
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using IndexPoint = bg::model::point<int64_t, 2, bg::cs::cartesian>;
using IndexBox = bg::model::box<IndexPoint>;
using BoxIndex = bgi::rtree<IndexBox, bgi::quadratic<16>>;
auto indexBox(const ClockWireRect& box) -> IndexBox
{
  return {IndexPoint{box.xmin, box.ymin}, IndexPoint{box.xmax, box.ymax}};
}
auto acrossChannel(ClockWireRect box, bool vertical) -> ClockWireRect
{
  if (vertical) {
    return box;
  }
  std::swap(box.xmin, box.ymin);
  std::swap(box.xmax, box.ymax);
  return box;
}
auto appendPinchedPair(MacroRouteObstructions& lower, MacroRouteObstructions& upper, bool vertical, std::vector<ClockWireRect>& blocked,
                       bool placement_halo_only, int64_t reach, int64_t route_reach) -> void
{
  const auto& upper_boxes = upper.channelBoxes();
  for (const auto& first : lower.channelBoxes()) {
    const auto a = acrossChannel(first, vertical);
    for (const auto& second : upper_boxes) {
      const auto b = acrossChannel(second, vertical);
      const auto overlap_low = std::max(a.ymin, b.ymin);
      const auto overlap_high = std::min(a.ymax, b.ymax);
      const auto gap = b.xmin - a.xmax;
      if (gap <= 0 || gap > reach || (placement_halo_only && gap <= route_reach) || overlap_low >= overlap_high) {
        continue;
      }
      blocked.push_back(acrossChannel({a.xmin, overlap_low, b.xmax, overlap_high}, vertical));
    }
  }
}
}  // namespace
// Halo bridging needs individual face intersections instead of a slab union.
auto intersectObstructionFaces(const LayerBoxes& layers) -> std::vector<ClockWireRect>
{
  auto common = layers.front();
  for (std::size_t i = 1; i < layers.size() && !common.empty(); ++i) {
    std::vector<IndexBox> boxes;
    boxes.reserve(layers[i].size());
    std::ranges::transform(layers[i], std::back_inserter(boxes), indexBox);
    const BoxIndex index(boxes.begin(), boxes.end());
    std::vector<ClockWireRect> overlap;
    for (const auto& a : common) {
      for (auto it = index.qbegin(bgi::intersects(indexBox(a))); it != index.qend(); ++it) {
        const ClockWireRect rect{std::max(a.xmin, it->min_corner().get<0>()), std::max(a.ymin, it->min_corner().get<1>()),
                                 std::min(a.xmax, it->max_corner().get<0>()), std::min(a.ymax, it->max_corner().get<1>())};
        if (rect.xmin < rect.xmax && rect.ymin < rect.ymax) {
          overlap.push_back(rect);
        }
      }
    }
    common = std::move(overlap);
  }
  return common;
}
auto MacroRouteObstructions::channelBoxes() -> const std::vector<ClockWireRect>&
{
  if (layers.size() > 1) {
    layers.front() = intersectObstructionFaces(layers);
    layers.resize(1);
  }
  return layers.front();
}
auto appendPinchedChannels(std::vector<MacroRouteObstructions>& macros, bool vertical, std::vector<ClockWireRect>& blocked, bool placement_halo_only) -> void
{
  int64_t max_halo = std::numeric_limits<int64_t>::min();
  for (const auto& macro : macros) {
    max_halo = std::max({max_halo, macro.route_halo, macro.lower_halo, macro.upper_halo});
  }
  if (max_halo <= 0) {
    return;
  }
  const int64_t max_reach = 2 * max_halo;
  if (max_reach <= 0) {
    return;
  }
  using MacroIndex = std::pair<IndexBox, std::size_t>;
  std::vector<MacroIndex> entries;
  entries.reserve(macros.size());
  for (std::size_t id = 0; id < macros.size(); ++id) {
    entries.emplace_back(indexBox(acrossChannel(macros[id].bounds, vertical)), id);
  }
  const bgi::rtree<MacroIndex, bgi::quadratic<16>> index(entries.begin(), entries.end());
  for (std::size_t lower_id = 0; lower_id < macros.size(); ++lower_id) {
    auto& lower = macros[lower_id];
    const auto lower_bounds = acrossChannel(lower.bounds, vertical);
    const auto window = indexBox({lower_bounds.xmax, lower_bounds.ymin, lower_bounds.xmax + max_reach, lower_bounds.ymax});
    for (auto it = index.qbegin(bgi::intersects(window)); it != index.qend(); ++it) {
      const auto upper_id = it->second;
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
      const auto upper_bounds = acrossChannel(upper.bounds, vertical);
      if (lower_bounds.xmin >= upper_bounds.xmax || upper_bounds.xmin - lower_bounds.xmax > reach
          || std::max(lower_bounds.ymin, upper_bounds.ymin) >= std::min(lower_bounds.ymax, upper_bounds.ymax)) {
        continue;
      }
      appendPinchedPair(lower, upper, vertical, blocked, placement_halo_only, reach, route_reach);
    }
  }
}
}  // namespace icts
