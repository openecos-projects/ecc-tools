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
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <tuple>
#include <utility>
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

auto rectilinearHorizontalStrips(std::span<const Rect<int>> input) -> std::vector<Rect<int>>
{
  if (input.empty()) {
    return {};
  }
  std::vector<int> ys;
  ys.reserve(input.size() * 2U);
  for (const auto& box : input) {
    if (box.get_max_x() > box.get_min_x() && box.get_max_y() > box.get_min_y()) {
      ys.push_back(box.get_min_y());
      ys.push_back(box.get_max_y());
    }
  }
  if (ys.size() < 2U) {
    return {};
  }
  std::ranges::sort(ys);
  ys.erase(std::ranges::unique(ys).begin(), ys.end());

  std::vector<Rect<int>> sorted(input.begin(), input.end());
  std::erase_if(sorted, [](const Rect<int>& box) { return box.get_max_x() <= box.get_min_x() || box.get_max_y() <= box.get_min_y(); });
  std::ranges::sort(sorted, {}, &Rect<int>::get_min_y);

  std::vector<Rect<int>> result;
  std::vector<Rect<int>> active;
  std::size_t next_box = 0U;
  std::map<std::pair<int, int>, int> open_strips;
  std::vector<std::pair<int, int>> spans;
  std::vector<std::pair<int, int>> merged_spans;

  for (std::size_t idx = 0U; idx + 1U < ys.size(); ++idx) {
    const int y_lo = ys[idx];
    const int y_hi = ys[idx + 1U];
    if (y_hi <= y_lo) {
      continue;
    }
    std::erase_if(active, [y_lo](const Rect<int>& box) { return box.get_max_y() <= y_lo; });
    while (next_box < sorted.size() && sorted[next_box].get_min_y() <= y_lo) {
      if (sorted[next_box].get_max_y() > y_lo) {
        active.push_back(sorted[next_box]);
      }
      ++next_box;
    }
    spans.clear();
    for (const auto& box : active) {
      spans.emplace_back(box.get_min_x(), box.get_max_x());
    }
    std::ranges::sort(spans);
    merged_spans.clear();
    for (const auto& span : spans) {
      if (merged_spans.empty() || span.first > merged_spans.back().second) {
        merged_spans.push_back(span);
      } else {
        merged_spans.back().second = std::max(merged_spans.back().second, span.second);
      }
    }
    for (auto it = open_strips.begin(); it != open_strips.end();) {
      if (!std::ranges::binary_search(merged_spans, it->first)) {
        result.emplace_back(it->first.first, it->second, it->first.second, y_lo);
        it = open_strips.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto& span : merged_spans) {
      open_strips.try_emplace(span, y_lo);
    }
  }
  for (const auto& [span, start_y] : open_strips) {
    result.emplace_back(span.first, start_y, span.second, ys.back());
  }
  return result;
}

auto sealAxisGaps(std::vector<Rect<int>>& boxes, int gap_pad, bool horizontal_gap) -> void
{
  if (gap_pad <= 0 || boxes.size() < 2U) {
    return;
  }
  std::vector<Rect<int>> fillers;
  if (horizontal_gap) {
    std::ranges::sort(boxes, {}, &Rect<int>::get_min_x);
    for (std::size_t i = 0U; i < boxes.size(); ++i) {
      const auto& a = boxes[i];
      const auto limit_x = static_cast<std::int64_t>(a.get_max_x()) + gap_pad;
      for (std::size_t j = i + 1U; j < boxes.size() && boxes[j].get_min_x() <= limit_x; ++j) {
        const auto& b = boxes[j];
        if (b.get_min_x() <= a.get_max_x()) {
          continue;
        }
        const int oy0 = std::max(a.get_min_y(), b.get_min_y());
        const int oy1 = std::min(a.get_max_y(), b.get_max_y());
        if (oy1 > oy0) {
          fillers.emplace_back(a.get_max_x(), oy0, b.get_min_x(), oy1);
        }
      }
    }
  } else {
    std::ranges::sort(boxes, {}, &Rect<int>::get_min_y);
    for (std::size_t i = 0U; i < boxes.size(); ++i) {
      const auto& a = boxes[i];
      const auto limit_y = static_cast<std::int64_t>(a.get_max_y()) + gap_pad;
      for (std::size_t j = i + 1U; j < boxes.size() && boxes[j].get_min_y() <= limit_y; ++j) {
        const auto& b = boxes[j];
        if (b.get_min_y() <= a.get_max_y()) {
          continue;
        }
        const int ox0 = std::max(a.get_min_x(), b.get_min_x());
        const int ox1 = std::min(a.get_max_x(), b.get_max_x());
        if (ox1 > ox0) {
          fillers.emplace_back(ox0, a.get_max_y(), ox1, b.get_min_y());
        }
      }
    }
  }
  boxes.insert(boxes.end(), fillers.begin(), fillers.end());
}

auto mergeMacroEscapeObstacles(std::vector<Rect<int>>& obstacles, int gap_pad) -> void
{
  // Compute an exact gap-sealed rectilinear union rather than merging pairs into
  // their outer AABB, so concave L/U/ring macro banks keep central stdcell bays open.
  if (obstacles.empty()) {
    return;
  }
  obstacles = rectilinearHorizontalStrips(obstacles);
  if (gap_pad > 0 && obstacles.size() > 1U) {
    sealAxisGaps(obstacles, gap_pad, true);
    obstacles = rectilinearHorizontalStrips(obstacles);
    sealAxisGaps(obstacles, gap_pad, false);
    obstacles = rectilinearHorizontalStrips(obstacles);
    sealAxisGaps(obstacles, gap_pad, true);
    obstacles = rectilinearHorizontalStrips(obstacles);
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
