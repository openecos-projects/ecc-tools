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
 * @file MacroCrossings.cc
 * @brief Sample only proven macro crossings in the fast assignment model.
 */

#include "MacroCrossings.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

#include "boost/geometry/algorithms/intersects.hpp"
#include "boost/geometry/geometries/box.hpp"
#include "boost/geometry/geometries/point.hpp"
#include "boost/geometry/index/rtree.hpp"

namespace icts {
namespace {

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using IndexPoint = bg::model::point<std::int64_t, 2, bg::cs::cartesian>;
using IndexBox = bg::model::box<IndexPoint>;
using Interval = std::pair<std::int64_t, std::int64_t>;

auto axes(const Point<int>& point, bool across_x) -> Interval
{
  return across_x ? Interval{point.get_x(), point.get_y()} : Interval{point.get_y(), point.get_x()};
}

auto queryBox(const Interval& from, const Interval& to) -> IndexBox
{
  return {IndexPoint{std::min(from.first, to.first), std::min(from.second, to.second)},
          IndexPoint{std::max(from.first, to.first), std::max(from.second, to.second)}};
}

}  // namespace

struct MacroCrossings::Index
{
  bgi::rtree<IndexBox, bgi::quadratic<16>> slabs;

  Index(std::span<const ClockWireRect> boxes, bool across_x)
  {
    std::vector<IndexBox> indexed;
    indexed.reserve(boxes.size());
    for (const auto& box : boxes) {
      if (across_x) {
        indexed.emplace_back(IndexPoint{box.xmin, box.ymin}, IndexPoint{box.xmax, box.ymax});
      } else {
        indexed.emplace_back(IndexPoint{box.ymin, box.xmin}, IndexPoint{box.ymax, box.xmax});
      }
    }
    slabs = decltype(slabs)(indexed.begin(), indexed.end());
  }
};

MacroCrossings::MacroCrossings(std::span<const ClockWireRect> boxes, bool across_x, Geometry geometry) : _across_x(across_x)
{
  if (!boxes.empty()) {
    _index = geometry == Geometry::kSlabs ? std::make_unique<Index>(BuildClockWireBlockedSlabs(boxes, across_x), across_x)
                                          : std::make_unique<Index>(boxes, across_x);
  }
}

MacroCrossings::~MacroCrossings() = default;

auto MacroCrossings::crossing(const Point<int>& from, const Point<int>& to) const -> Crossing
{
  Crossing result;
  const auto start = axes(from, _across_x);
  const auto end = axes(to, _across_x);
  if (!_index || start.first == end.first) {
    return result;
  }

  const auto query = queryBox(start, end);
  const auto low = query.min_corner().get<0>();
  const auto high = query.max_corner().get<0>();
  const auto transverse_low = query.min_corner().get<1>();
  const auto transverse_high = query.max_corner().get<1>();
  const auto& slabs = _index->slabs;
  // Advancing through any blocked slice forces a transverse excursion.
  // Take the maximum because one excursion can bypass multiple slabs.
  for (auto it = slabs.qbegin(bgi::intersects(query)); it != slabs.qend(); ++it) {
    const auto near_face = it->min_corner().get<0>();
    const auto far_face = it->max_corner().get<0>();
    if (low >= far_face || high <= near_face) {
      continue;
    }
    const auto lower = it->min_corner().get<1>();
    const auto upper = it->max_corner().get<1>();
    const auto to_lower = transverse_low - lower;
    const auto to_upper = upper - transverse_high;
    const auto detour = 2.0 * static_cast<double>(std::min(to_lower, to_upper));
    if (detour <= 0.0) {
      continue;
    }
    const auto lateral = static_cast<int>(to_lower <= to_upper ? lower : upper);
    const auto face = static_cast<int>(start.first < end.first ? std::max(low, near_face) : std::min(high, far_face));
    const Point<int> corner = _across_x ? Point<int>{face, lateral} : Point<int>{lateral, face};
    if (std::tuple{-detour, corner.get_x(), corner.get_y()} < std::tuple{-result.detour_dbu, result.source_corner.get_x(), result.source_corner.get_y()}) {
      result = {detour, corner};
    }
  }
  return result;
}

auto MacroCrossings::interiorLengthDbu(const Point<int>& from, const Point<int>& to) const -> double
{
  if (!_index || from == to) {
    return 0.0;
  }
  const auto start = axes(from, _across_x);
  const auto end = axes(to, _across_x);
  const auto query = queryBox(start, end);
  const auto dx = end.first - start.first;
  const auto dy = end.second - start.second;
  std::vector<std::pair<double, double>> intersections;
  for (auto slab = _index->slabs.qbegin(bgi::intersects(query)); slab != _index->slabs.qend(); ++slab) {
    double enter = 0.0;
    double exit = 1.0;
    const auto clip = [&](std::int64_t origin, std::int64_t delta, std::int64_t min, std::int64_t max) {
      if (delta == 0) {
        return origin > min && origin < max;
      }
      const double a = static_cast<double>(min - origin) / delta;
      const double b = static_cast<double>(max - origin) / delta;
      enter = std::max(enter, std::min(a, b));
      exit = std::min(exit, std::max(a, b));
      return enter < exit;
    };
    if (clip(start.first, dx, slab->min_corner().get<0>(), slab->max_corner().get<0>())
        && clip(start.second, dy, slab->min_corner().get<1>(), slab->max_corner().get<1>())) {
      intersections.emplace_back(enter, exit);
    }
  }
  std::ranges::sort(intersections);
  double fraction = 0.0;
  double covered = 0.0;
  for (const auto& [enter, exit] : intersections) {
    fraction += std::max(0.0, exit - std::max(covered, enter));
    covered = std::max(covered, exit);
  }
  return std::hypot(dx, dy) * fraction;
}

auto MacroCrossings::intersects(const Point<int>& lower, const Point<int>& upper) const -> bool
{
  return _index && _index->slabs.qbegin(bgi::intersects(queryBox(axes(lower, _across_x), axes(upper, _across_x)))) != _index->slabs.qend();
}

}  // namespace icts
