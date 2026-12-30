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
#include "RootClosureEscape.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <tuple>
#include <vector>

#include "ClusterLevel.hh"
#include "ClusterSynthesizer.hh"
#include "geometry/Point.hh"
#include "geometry/Rect.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::clustering {
namespace {

auto targetInPlacementRegion(const std::optional<Rect<int>>& region, const Point<int>& target) -> bool
{
  return !region.has_value() || region->contains(target);
}

auto segmentIntersectsBox(const Point<int>& a, const Point<int>& b, const Rect<int>& box) -> bool
{
  const int min_x = std::min(a.get_x(), b.get_x());
  const int max_x = std::max(a.get_x(), b.get_x());
  const int min_y = std::min(a.get_y(), b.get_y());
  const int max_y = std::max(a.get_y(), b.get_y());
  return max_x >= box.get_min_x() && min_x <= box.get_max_x() && max_y >= box.get_min_y() && min_y <= box.get_max_y();
}

auto pathIntersectsBox(std::span<const Point<int>> path, const Rect<int>& box) -> bool
{
  for (std::size_t i = 1U; i < path.size(); ++i) {
    if (segmentIntersectsBox(path[i - 1U], path[i], box)) {
      return true;
    }
  }
  return false;
}

}  // namespace

namespace {

template <typename AddCorner>
auto appendIntersectionSide(const Rect<int>& first, const Rect<int>& second, int margin, const AddCorner& add_corner) -> void
{
  for (const int x : {first.get_min_x(), first.get_max_x()}) {
    for (const int y : {second.get_min_y(), second.get_max_y()}) {
      if (x < second.get_min_x() || x > second.get_max_x() || y < first.get_min_y() || y > first.get_max_y()) {
        continue;
      }
      for (const int dx : {-margin, margin}) {
        for (const int dy : {-margin, margin}) {
          add_corner(x + dx, y + dy);
        }
      }
    }
  }
}

template <typename AddCorner>
auto appendIntersectionCorners(const Rect<int>& a, const Rect<int>& b, int margin, const AddCorner& add_corner) -> void
{
  appendIntersectionSide(a, b, margin, add_corner);
  appendIntersectionSide(b, a, margin, add_corner);
}

}  // namespace

namespace {

auto mergeMacroEscapeObstacles(std::vector<Rect<int>>& obstacles, int gap_pad) -> void
{
  const auto mergeable = [gap_pad](const Rect<int>& a, const Rect<int>& b) -> bool {
    const bool same_x = a.get_min_x() == b.get_min_x() && a.get_max_x() == b.get_max_x();
    const bool same_y = a.get_min_y() == b.get_min_y() && a.get_max_y() == b.get_max_y();
    const auto y_gap = std::max(0, std::max(a.get_min_y(), b.get_min_y()) - std::min(a.get_max_y(), b.get_max_y()));
    const auto x_gap = std::max(0, std::max(a.get_min_x(), b.get_min_x()) - std::min(a.get_max_x(), b.get_max_x()));
    return (same_x && y_gap <= gap_pad) || (same_y && x_gap <= gap_pad);
  };
  bool merged = true;
  while (merged) {
    merged = false;
    for (std::size_t i = 0U; i < obstacles.size() && !merged; ++i) {
      for (std::size_t j = i + 1U; j < obstacles.size(); ++j) {
        if (!mergeable(obstacles[i], obstacles[j])) {
          continue;
        }
        const auto& a = obstacles[i];
        const auto& b = obstacles[j];
        obstacles[i] = Rect<int>{std::min(a.get_min_x(), b.get_min_x()), std::min(a.get_min_y(), b.get_min_y()), std::max(a.get_max_x(), b.get_max_x()),
                                 std::max(a.get_max_y(), b.get_max_y())};
        obstacles.erase(obstacles.begin() + static_cast<std::ptrdiff_t>(j));
        merged = true;
        break;
      }
    }
  }
}

}  // namespace

auto macroEscapeObstacles(const CellPlacementEnvironment& placement, const StageTimingModel& timing) -> std::vector<Rect<int>>
{
  int stdcell_height = 0;
  int min_cell_span = std::numeric_limits<int>::max();
  for (const auto& row : placement.rows) {
    stdcell_height = std::max(stdcell_height, row.site_height_dbu);
  }
  for (const auto& master : timing.masters()) {
    stdcell_height = std::max(stdcell_height, master.driver.geometry.height_dbu);
    min_cell_span = std::min({min_cell_span, master.driver.geometry.width_dbu, master.driver.geometry.height_dbu});
  }
  const int gap_pad = min_cell_span == std::numeric_limits<int>::max() ? 0 : min_cell_span;
  std::vector<Rect<int>> obstacles;
  const auto collect_box = [&](const Rect<int>& box) -> void {
    if (box.get_max_x() <= box.get_min_x() || box.get_max_y() <= box.get_min_y()) {
      return;
    }
    if (stdcell_height > 0 && box.get_max_y() - box.get_min_y() <= stdcell_height) {
      return;
    }
    obstacles.push_back(box);
  };
  placement.visitFootprints([&](const auto& bounds, bool hard_obstacle) -> auto {
    if (hard_obstacle) {
      collect_box(bounds);
    }
  });
  for (const auto& blockage : placement.blockages) {
    if (!blockage.soft) {
      collect_box(blockage.bounds);
    }
  }
  mergeMacroEscapeObstacles(obstacles, gap_pad);
  return obstacles;
}

auto macroEscapeCorners(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const Rect<int>> obstacles, const Point<int>& origin,
                        const Point<int>& toward, const MacroEscapeConstraints& constraints) -> std::vector<Point<int>>
{
  const Rect<int> span{std::min(origin.get_x(), toward.get_x()), std::min(origin.get_y(), toward.get_y()), std::max(origin.get_x(), toward.get_x()),
                       std::max(origin.get_y(), toward.get_y())};
  std::vector<Point<int>> corners;
  const int margin = static_cast<int>(std::ceil(input.minimum_route_pitch_dbu));
  const auto add_corner = [&](int x, int y) -> void {
    const Point<int> point{x, y};
    if (targetInPlacementRegion(constraints.placement_region, point)
        && std::ranges::none_of(obstacles, [&](const auto& box) -> bool { return box.contains(point); })) {
      corners.push_back(point);
    }
  };
  for (const auto& box : obstacles) {
    if (box.get_max_x() < span.get_min_x() - constraints.clearance_dbu || box.get_min_x() > span.get_max_x() + constraints.clearance_dbu
        || box.get_max_y() < span.get_min_y() - constraints.clearance_dbu || box.get_min_y() > span.get_max_y() + constraints.clearance_dbu) {
      continue;
    }
    if (constraints.blocked_path.size() >= 2U) {
      const auto padding = static_cast<int>(std::ceil(constraints.clearance_dbu));
      const Rect<int> corridor{box.get_min_x() - padding, box.get_min_y() - padding, box.get_max_x() + padding, box.get_max_y() + padding};
      if (!pathIntersectsBox(constraints.blocked_path, corridor)) {
        continue;
      }
    }
    add_corner(box.get_min_x() - margin, box.get_min_y() - margin);
    add_corner(box.get_min_x() - margin, box.get_max_y() + margin);
    add_corner(box.get_max_x() + margin, box.get_min_y() - margin);
    add_corner(box.get_max_x() + margin, box.get_max_y() + margin);
  }
  for (std::size_t first = 0U; first < obstacles.size(); ++first) {
    for (std::size_t second = first + 1U; second < obstacles.size(); ++second) {
      const auto& a = obstacles[first];
      const auto& b = obstacles[second];
      appendIntersectionCorners(a, b, margin, add_corner);
    }
  }
  std::ranges::sort(corners, {}, [](const Point<int>& point) -> std::pair<int, int> { return std::pair{point.get_x(), point.get_y()}; });
  const auto unique_corners = std::ranges::unique(corners);
  corners.erase(unique_corners.begin(), unique_corners.end());
  std::vector<std::tuple<double, double, int, int>> ranked;
  ranked.reserve(corners.size());
  for (const auto& corner : corners) {
    const double from = routing.distance(origin, corner);
    ranked.emplace_back(from + routing.distance(corner, toward), from, corner.get_x(), corner.get_y());
  }
  std::ranges::sort(ranked);
  std::ranges::transform(ranked, corners.begin(), [](const auto& item) -> Point<int> { return {std::get<2>(item), std::get<3>(item)}; });
  return corners;
}

}  // namespace icts::clustering
