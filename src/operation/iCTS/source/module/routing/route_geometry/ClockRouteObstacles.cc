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
 * @file ClockRouteObstacles.cc
 * @brief Shortest rectilinear clock route around the hard-macro obstructions of the clock routing layers.
 */

#include "ClockRouteObstacles.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Point.hh"
#include "SteinerTree.hh"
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
constexpr std::size_t kMaxCachedDetours = 8192U;

auto Slot() -> std::shared_ptr<const ClockRouteObstacles>&
{
  static std::shared_ptr<const ClockRouteObstacles> installed;
  return installed;
}

auto MacroAccessSlot() -> std::shared_ptr<const ClockRouteObstacles>&
{
  static std::shared_ptr<const ClockRouteObstacles> installed;
  return installed;
}

auto ClampIntCoordinate(std::int64_t value) -> int
{
  return static_cast<int>(std::clamp<std::int64_t>(value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

auto LengthDbu(const Point<int>& from, const Point<int>& to) -> std::int64_t
{
  return std::abs(static_cast<std::int64_t>(from.get_x()) - to.get_x()) + std::abs(static_cast<std::int64_t>(from.get_y()) - to.get_y());
}

auto SortUniqueCoordinates(std::vector<std::int64_t>& coordinates) -> void
{
  std::ranges::sort(coordinates);
  const auto duplicates = std::ranges::unique(coordinates);
  coordinates.erase(duplicates.begin(), duplicates.end());
}

auto NearestClearCoordinate(const std::vector<std::int64_t>& edges, std::int64_t low, std::int64_t high, const auto& clear) -> std::optional<std::int64_t>
{
  auto left = std::ranges::lower_bound(edges, low);
  auto right = std::ranges::upper_bound(edges, high);
  if (const auto between = std::ranges::find_if(left, right, clear); between != right) {
    return *between;
  }
  while (left != edges.begin() || right != edges.end()) {
    const bool use_left = right == edges.end() || (left != edges.begin() && low - *(left - 1) <= *right - high);
    const auto coordinate = use_left ? *--left : *right++;
    if (clear(coordinate)) {
      return coordinate;
    }
  }
  return std::nullopt;
}

// Drop repeated points and the middle point of three on one line: the corners that remain are the route.
auto Corners(const std::vector<Point<int>>& points) -> std::vector<Point<int>>
{
  std::vector<Point<int>> corners;
  for (const auto& point : points) {
    if (!corners.empty() && corners.back() == point) {
      continue;
    }
    while (corners.size() >= 2U) {
      const auto& first = corners[corners.size() - 2U];
      const auto& middle = corners.back();
      const bool one_column = first.get_x() == middle.get_x() && middle.get_x() == point.get_x();
      const bool one_row = first.get_y() == middle.get_y() && middle.get_y() == point.get_y();
      if (!one_column && !one_row) {
        break;
      }
      corners.pop_back();
    }
    corners.push_back(point);
  }
  return corners;
}

}  // namespace

struct ClockRouteObstacles::RectangleIndex
{
  bgi::rtree<IndexBox, bgi::quadratic<16>> tree;

  explicit RectangleIndex(const std::vector<ClockWireRect>& rects)
  {
    std::vector<IndexBox> boxes;
    boxes.reserve(rects.size());
    for (const auto& rect : rects) {
      boxes.emplace_back(IndexPoint{rect.xmin, rect.ymin}, IndexPoint{rect.xmax, rect.ymax});
    }
    tree = decltype(tree)(boxes.begin(), boxes.end());
  }

  [[nodiscard]] auto hits(const IndexBox& query, const auto& crosses) const -> bool
  {
    if (tree.empty()) {
      return false;
    }
    auto expanded = query;
    if (expanded.min_corner().get<0>() == expanded.max_corner().get<0>()) {
      expanded.min_corner().set<0>(expanded.min_corner().get<0>() - 1);
      expanded.max_corner().set<0>(expanded.max_corner().get<0>() + 1);
    }
    if (expanded.min_corner().get<1>() == expanded.max_corner().get<1>()) {
      expanded.min_corner().set<1>(expanded.min_corner().get<1>() - 1);
      expanded.max_corner().set<1>(expanded.max_corner().get<1>() + 1);
    }
    return tree.qbegin(bgi::intersects(expanded) && bgi::satisfies(crosses)) != tree.qend();
  }
  auto appendWindowCoordinates(const IndexBox& window, std::vector<std::int64_t>& xs, std::vector<std::int64_t>& ys) const -> void
  {
    for (auto it = tree.qbegin(bgi::intersects(window)); it != tree.qend(); ++it) {
      for (const auto x : {it->min_corner().get<0>(), it->max_corner().get<0>()}) {
        if (window.min_corner().get<0>() <= x && x <= window.max_corner().get<0>()) {
          xs.push_back(x);
        }
      }
      for (const auto y : {it->min_corner().get<1>(), it->max_corner().get<1>()}) {
        if (window.min_corner().get<1>() <= y && y <= window.max_corner().get<1>()) {
          ys.push_back(y);
        }
      }
    }
  }
  [[nodiscard]] auto contains(const Point<int>& point) const -> bool
  {
    const auto query = IndexBox{IndexPoint{point.get_x(), point.get_y()}, IndexPoint{point.get_x(), point.get_y()}};
    return tree.qbegin(bgi::intersects(query) && bgi::satisfies([&](const IndexBox& box) -> bool {
                         const auto xmin = box.min_corner().get<0>();
                         const auto xmax = box.max_corner().get<0>();
                         const auto ymin = box.min_corner().get<1>();
                         const auto ymax = box.max_corner().get<1>();
                         const bool inside_x = xmin == xmax ? point.get_x() == xmin : xmin < point.get_x() && point.get_x() < xmax;
                         const bool inside_y = ymin == ymax ? point.get_y() == ymin : ymin < point.get_y() && point.get_y() < ymax;
                         return inside_x && inside_y;
                       }))
           != tree.qend();
  }
  [[nodiscard]] auto containsInclusive(const Point<int>& point) const -> bool
  {
    const auto query = IndexBox{IndexPoint{point.get_x(), point.get_y()}, IndexPoint{point.get_x(), point.get_y()}};
    return tree.qbegin(bgi::intersects(query) && bgi::satisfies([&](const IndexBox& box) -> bool {
                         return box.min_corner().get<0>() <= point.get_x() && point.get_x() <= box.max_corner().get<0>()
                                && box.min_corner().get<1>() <= point.get_y() && point.get_y() <= box.max_corner().get<1>();
                       }))
           != tree.qend();
  }
};

ClockRouteObstacles::ClockRouteObstacles(std::vector<ClockWireRect> vertical_blocked, std::vector<ClockWireRect> horizontal_blocked,
                                         std::vector<ClockWireRect> via_blocked)
{
  _vertical_blocked = std::make_unique<RectangleIndex>(vertical_blocked);
  _horizontal_blocked = std::make_unique<RectangleIndex>(horizontal_blocked);
  _via_blocked = std::make_unique<RectangleIndex>(via_blocked);
  for (const auto* rects : {&vertical_blocked, &horizontal_blocked, &via_blocked}) {
    for (const auto& rect : *rects) {
      _xs.insert(_xs.end(), {rect.xmin, rect.xmax});
      _ys.insert(_ys.end(), {rect.ymin, rect.ymax});
    }
  }
  SortUniqueCoordinates(_xs);
  SortUniqueCoordinates(_ys);
}

ClockRouteObstacles::~ClockRouteObstacles() = default;

auto ClockRouteObstacles::install(std::shared_ptr<const ClockRouteObstacles> obstacles, std::shared_ptr<const ClockRouteObstacles> macro_access) -> void
{
  Slot() = std::move(obstacles);
  MacroAccessSlot() = Slot() ? std::move(macro_access) : nullptr;
}

auto ClockRouteObstacles::installed() -> const ClockRouteObstacles*
{
  return Slot().get();
}

auto ClockRouteObstacles::installedMacroAccess() -> const ClockRouteObstacles*
{
  return MacroAccessSlot().get();
}

auto ClockRouteObstacles::verticalClear(std::int64_t x, std::int64_t y_first, std::int64_t y_second) const -> bool
{
  const auto low = std::min(y_first, y_second);
  const auto high = std::max(y_first, y_second);
  return low == high || !_vertical_blocked->hits(IndexBox{IndexPoint{x, low}, IndexPoint{x, high}}, [&](const IndexBox& box) -> bool {
    const auto xmin = box.min_corner().get<0>();
    const auto xmax = box.max_corner().get<0>();
    const bool crosses_x = xmin == xmax ? x == xmin : xmin < x && x < xmax;
    return crosses_x && low < box.max_corner().get<1>() && high > box.min_corner().get<1>();
  });
}

auto ClockRouteObstacles::horizontalClear(std::int64_t y, std::int64_t x_first, std::int64_t x_second) const -> bool
{
  const auto low = std::min(x_first, x_second);
  const auto high = std::max(x_first, x_second);
  return low == high || !_horizontal_blocked->hits(IndexBox{IndexPoint{low, y}, IndexPoint{high, y}}, [&](const IndexBox& box) -> bool {
    const auto ymin = box.min_corner().get<1>();
    const auto ymax = box.max_corner().get<1>();
    const bool crosses_y = ymin == ymax ? y == ymin : ymin < y && y < ymax;
    return crosses_y && low < box.max_corner().get<0>() && high > box.min_corner().get<0>();
  });
}

auto ClockRouteObstacles::viaClear(const Point<int>& point) const -> bool
{
  return !_via_blocked->contains(point);
}

auto ClockRouteObstacles::bendClear(const Point<int>& from, const Point<int>& to, bool horizontal_first) const -> bool
{
  if (from.get_x() == to.get_x()) {
    return verticalClear(from.get_x(), from.get_y(), to.get_y());
  }
  if (from.get_y() == to.get_y()) {
    return horizontalClear(from.get_y(), from.get_x(), to.get_x());
  }
  if (horizontal_first) {
    return viaClear({to.get_x(), from.get_y()}) && horizontalClear(from.get_y(), from.get_x(), to.get_x())
           && verticalClear(to.get_x(), from.get_y(), to.get_y());
  }
  return viaClear({from.get_x(), to.get_y()}) && verticalClear(from.get_x(), from.get_y(), to.get_y()) && horizontalClear(to.get_y(), from.get_x(), to.get_x());
}

auto ClockRouteObstacles::direct(const Point<int>& from, const Point<int>& to) const -> bool
{
  return bendClear(from, to, true) && bendClear(from, to, false);
}

auto ClockRouteObstacles::needsDoor(const Point<int>& point, bool is_pin) const -> bool
{
  return is_pin && !viaClear(point);
}

auto ClockRouteObstacles::plainConnection(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) const -> bool
{
  return !needsDoor(from, from_is_pin) && !needsDoor(to, to_is_pin) && direct(from, to);
}

auto ClockRouteObstacles::containsWire(const Point<int>& point) const -> bool
{
  const std::int64_t x = point.get_x();
  const std::int64_t y = point.get_y();
  return (!verticalClear(x, y - 1, y) && !verticalClear(x, y, y + 1)) || (!horizontalClear(y, x - 1, x) && !horizontalClear(y, x, x + 1));
}

auto ClockRouteObstacles::contains(const Point<int>& point) const -> bool
{
  return _vertical_blocked->contains(point) || _horizontal_blocked->contains(point) || containsWire(point) || !viaClear(point);
}

auto ClockRouteObstacles::projectOutside(const Point<int>& point) const -> Point<int>
{
  const auto blocked = [&](const Point<int>& candidate) -> bool {
    return _vertical_blocked->contains(candidate) || _horizontal_blocked->contains(candidate) || containsWire(candidate) || !viaClear(candidate);
  };
  if (!blocked(point)) {
    return point;
  }
  const std::int64_t x = point.get_x();
  const std::int64_t y = point.get_y();
  const auto column = NearestClearCoordinate(_xs, x, x, [&](std::int64_t candidate) -> bool { return !blocked({static_cast<int>(candidate), point.get_y()}); });
  const auto row = NearestClearCoordinate(_ys, y, y, [&](std::int64_t candidate) -> bool { return !blocked({point.get_x(), static_cast<int>(candidate)}); });
  if (column && (!row || std::abs(*column - x) <= std::abs(*row - y))) {
    return {static_cast<int>(*column), point.get_y()};
  }
  return row ? Point<int>(point.get_x(), static_cast<int>(*row)) : point;
}

// A shortest route keeps its bends on the coordinates of the region edges and of its two ends: a
// leg between two bends can be slid sideways without lengthening the route until it reaches one.
auto ClockRouteObstacles::search(const Point<int>& from, const Point<int>& to) const -> std::vector<Point<int>>
{
  // A single crossing inside the endpoint interval attains Manhattan length.
  // Otherwise its length bounds the grid for a search with multiple crossings.
  std::optional<std::int64_t> detour_slack;
  {
    const auto [low, high] = std::minmax({from.get_x(), to.get_x()});
    const auto x = NearestClearCoordinate(_xs, low, high, [&](std::int64_t coordinate) -> bool {
      return verticalClear(coordinate, from.get_y(), to.get_y()) && horizontalClear(from.get_y(), from.get_x(), coordinate)
             && horizontalClear(to.get_y(), coordinate, to.get_x()) && (coordinate == from.get_x() || viaClear({static_cast<int>(coordinate), from.get_y()}))
             && (coordinate == to.get_x() || viaClear({static_cast<int>(coordinate), to.get_y()}));
    });
    if (x) {
      detour_slack = std::max<std::int64_t>({0, low - *x, *x - high});
      if (*detour_slack == 0) {
        return Corners({from, {static_cast<int>(*x), from.get_y()}, {static_cast<int>(*x), to.get_y()}, to});
      }
    }
  }
  {
    const auto [low, high] = std::minmax({from.get_y(), to.get_y()});
    const auto y = NearestClearCoordinate(_ys, low, high, [&](std::int64_t coordinate) -> bool {
      return horizontalClear(coordinate, from.get_x(), to.get_x()) && verticalClear(from.get_x(), from.get_y(), coordinate)
             && verticalClear(to.get_x(), coordinate, to.get_y()) && (coordinate == from.get_y() || viaClear({from.get_x(), static_cast<int>(coordinate)}))
             && (coordinate == to.get_y() || viaClear({to.get_x(), static_cast<int>(coordinate)}));
    });
    if (y) {
      const auto slack = std::max<std::int64_t>({0, low - *y, *y - high});
      detour_slack = std::min(detour_slack.value_or(slack), slack);
      if (slack == 0) {
        return Corners({from, {from.get_x(), static_cast<int>(*y)}, {to.get_x(), static_cast<int>(*y)}, to});
      }
    }
  }
  std::vector<std::int64_t> xs;
  std::vector<std::int64_t> ys;
  if (detour_slack) {
    const auto slack = *detour_slack;
    const IndexBox window{IndexPoint{std::min(from.get_x(), to.get_x()) - slack, std::min(from.get_y(), to.get_y()) - slack},
                          IndexPoint{std::max(from.get_x(), to.get_x()) + slack, std::max(from.get_y(), to.get_y()) + slack}};
    for (const auto* regions : {_vertical_blocked.get(), _horizontal_blocked.get(), _via_blocked.get()}) {
      regions->appendWindowCoordinates(window, xs, ys);
    }
  } else {
    xs = _xs;
    ys = _ys;
  }
  xs.insert(xs.end(), {from.get_x(), to.get_x()});
  ys.insert(ys.end(), {from.get_y(), to.get_y()});
  SortUniqueCoordinates(xs);
  SortUniqueCoordinates(ys);
  const std::size_t column_count = xs.size();
  const std::size_t row_count = ys.size();
  const auto index_of = [&](const Point<int>& point) -> std::size_t {
    const auto column = static_cast<std::size_t>(std::ranges::lower_bound(xs, point.get_x()) - xs.begin());
    const auto row = static_cast<std::size_t>(std::ranges::lower_bound(ys, point.get_y()) - ys.begin());
    return column * row_count + row;
  };
  const auto remaining
      = [&](std::size_t index) -> std::int64_t { return std::abs(xs[index / row_count] - to.get_x()) + std::abs(ys[index % row_count] - to.get_y()); };
  constexpr auto no_index = std::numeric_limits<std::size_t>::max();
  struct Visit
  {
    std::int64_t travelled;
    std::size_t previous;
    bool settled = false;
  };
  std::unordered_map<std::size_t, Visit> visits;
  using Entry = std::tuple<std::int64_t, std::int64_t, std::size_t>;  // Travelled plus remaining, remaining, grid point.
  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
  // A point occupied by via metal can still be traversed by a straight
  // wire. Remember which direction reached it so only legal turns are taken.
  const auto start = index_of(from);
  const auto target = index_of(to);
  auto goal = no_index;
  for (const auto direction : {0U, 1U}) {
    const auto state = start * 2U + direction;
    visits.emplace(state, Visit{0, no_index});
    open.emplace(remaining(start), remaining(start), state);
  }
  while (!open.empty()) {
    const auto state = std::get<2>(open.top());
    open.pop();
    auto& visit = visits.at(state);
    if (visit.settled) {
      continue;
    }
    visit.settled = true;
    const auto index = state / 2U;
    if (index == target) {
      goal = state;
      break;
    }
    const auto column = index / row_count;
    const auto row = index % row_count;
    const auto offer = [&](std::size_t next_column, std::size_t next_row) -> void {
      const bool sideways = next_row == row;
      if (static_cast<std::size_t>(sideways) != state % 2U && !viaClear({static_cast<int>(xs[column]), static_cast<int>(ys[row])})) {
        return;
      }
      if (sideways ? !horizontalClear(ys[row], xs[column], xs[next_column]) : !verticalClear(xs[column], ys[row], ys[next_row])) {
        return;
      }
      const auto next_point = next_column * row_count + next_row;
      const auto next = next_point * 2U + static_cast<std::size_t>(sideways);
      const auto length = visit.travelled + std::abs(xs[next_column] - xs[column]) + std::abs(ys[next_row] - ys[row]);
      const auto [found, inserted] = visits.try_emplace(next, Visit{length, state});
      if (inserted || (!found->second.settled && length < found->second.travelled)) {
        found->second = Visit{length, state};
        open.emplace(length + remaining(next_point), remaining(next_point), next);
      }
    };
    if (column > 0U) {
      offer(column - 1U, row);
    }
    if (column + 1U < column_count) {
      offer(column + 1U, row);
    }
    if (row > 0U) {
      offer(column, row - 1U);
    }
    if (row + 1U < row_count) {
      offer(column, row + 1U);
    }
  }
  if (goal == no_index) {
    return {};
  }
  std::vector<Point<int>> points;
  for (auto state = goal; state != no_index; state = visits.at(state).previous) {
    const auto index = state / 2U;
    points.emplace_back(static_cast<int>(xs[index / row_count]), static_cast<int>(ys[index % row_count]));
  }
  std::ranges::reverse(points);
  // Among routes of one length the search has no preference. Where two bends in a row can be
  // one without lengthening the route, they are: the route that remains has the fewest corners.
  auto corners = Corners(points);
  for (std::size_t first = 0U; first + 3U < corners.size();) {
    const auto& from_corner = corners[first];
    const auto& to_corner = corners[first + 3U];
    const auto length
        = LengthDbu(from_corner, corners[first + 1U]) + LengthDbu(corners[first + 1U], corners[first + 2U]) + LengthDbu(corners[first + 2U], to_corner);
    std::optional<Point<int>> single;
    if (length == LengthDbu(from_corner, to_corner)) {
      if (bendClear(from_corner, to_corner, true)) {
        single = Point<int>(to_corner.get_x(), from_corner.get_y());
      } else if (bendClear(from_corner, to_corner, false)) {
        single = Point<int>(from_corner.get_x(), to_corner.get_y());
      }
    }
    if (!single) {
      ++first;
      continue;
    }
    corners[first + 1U] = *single;
    corners.erase(corners.begin() + static_cast<std::ptrdiff_t>(first) + 2);
    corners = Corners(corners);
    first = 0U;
  }
  return corners;
}

auto ClockRouteObstacles::escapeCorners(const Point<int>& from, const Point<int>& to) const -> std::vector<Point<int>>
{
  std::vector<Point<int>> corners;
  const auto append = [&](std::int64_t x, std::int64_t y) -> void {
    const Point<int> point(ClampIntCoordinate(x), ClampIntCoordinate(y));
    if (point != from && point != to && std::ranges::find(corners, point) == corners.end()) {
      corners.push_back(point);
    }
  };
  const std::int64_t low_y = std::min(from.get_y(), to.get_y());
  const std::int64_t high_y = std::max(from.get_y(), to.get_y());
  if (low_y < high_y && !_vertical_blocked->tree.empty()) {
    const std::array<std::int64_t, 2U> xs{from.get_x(), to.get_x()};
    const std::size_t count = xs[0] == xs[1] ? 1U : 2U;
    for (std::size_t i = 0U; i < count; ++i) {
      const auto x = xs[i];
      const IndexBox query{IndexPoint{x, low_y}, IndexPoint{x, high_y}};
      for (auto it = _vertical_blocked->tree.qbegin(bgi::intersects(query)); it != _vertical_blocked->tree.qend(); ++it) {
        const auto xmin = it->min_corner().get<0>();
        const auto ymin = it->min_corner().get<1>();
        const auto xmax = it->max_corner().get<0>();
        const auto ymax = it->max_corner().get<1>();
        if (xmin < x && x < xmax && low_y < ymax && high_y > ymin) {
          append(xmin, from.get_y());
          append(xmax, from.get_y());
          append(xmin, to.get_y());
          append(xmax, to.get_y());
        }
      }
    }
  }
  const std::int64_t low_x = std::min(from.get_x(), to.get_x());
  const std::int64_t high_x = std::max(from.get_x(), to.get_x());
  if (low_x < high_x && !_horizontal_blocked->tree.empty()) {
    const std::array<std::int64_t, 2U> ys{from.get_y(), to.get_y()};
    const std::size_t count = ys[0] == ys[1] ? 1U : 2U;
    for (std::size_t i = 0U; i < count; ++i) {
      const auto y = ys[i];
      const IndexBox query{IndexPoint{low_x, y}, IndexPoint{high_x, y}};
      for (auto it = _horizontal_blocked->tree.qbegin(bgi::intersects(query)); it != _horizontal_blocked->tree.qend(); ++it) {
        const auto xmin = it->min_corner().get<0>();
        const auto ymin = it->min_corner().get<1>();
        const auto xmax = it->max_corner().get<0>();
        const auto ymax = it->max_corner().get<1>();
        if (ymin < y && y < ymax && low_x < xmax && high_x > xmin) {
          append(from.get_x(), ymin);
          append(from.get_x(), ymax);
          append(to.get_x(), ymin);
          append(to.get_x(), ymax);
        }
      }
    }
  }
  std::ranges::sort(corners, {},
                    [&](const Point<int>& point) -> std::tuple<std::int64_t, int, int> { return {LengthDbu(point, to), point.get_x(), point.get_y()}; });
  return corners;
}

auto ClockRouteObstacles::routeBetween(const Point<int>& start, const Point<int>& goal) const -> std::vector<Point<int>>
{
  const bool horizontal_first = bendClear(start, goal, true);
  const bool vertical_first = bendClear(start, goal, false);
  if (horizontal_first && vertical_first) {
    return {start, goal};
  }
  if (horizontal_first) {
    return {start, Point<int>(goal.get_x(), start.get_y()), goal};
  }
  if (vertical_first) {
    return {start, Point<int>(start.get_x(), goal.get_y()), goal};
  }
  const DetourKey key{start.get_x(), start.get_y(), goal.get_x(), goal.get_y()};
  {
    const std::scoped_lock lock(_detour_mutex);
    if (const auto found = _detours.find(key); found != _detours.end()) {
      return found->second;
    }
  }
  auto path = search(start, goal);
  {
    const std::scoped_lock lock(_detour_mutex);
    if (_detours.size() < kMaxCachedDetours) {
      _detours.try_emplace(key, path);
    }
  }
  return path;
}

auto ClockRouteObstacles::routeResult(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) const -> RouteResult
{
  if (!from_is_pin && !to_is_pin && (contains(from) || contains(to))) {
    return {RouteStatus::kUnroutable, {}};
  }
  if (plainConnection(from, to, from_is_pin, to_is_pin)) {
    return {RouteStatus::kRouted, {from, to}};
  }
  const bool from_door = needsDoor(from, from_is_pin);
  const bool to_door = needsDoor(to, to_is_pin);
  const auto start = from_is_pin ? projectOutside(from) : from;
  const auto goal = to_is_pin ? projectOutside(to) : to;
  auto middle = routeBetween(start, goal);
  if (middle.empty() && !(from_is_pin && to_is_pin)) {
    // A junction enclosed by the regions of both directions has no leg of its own to leave on.
    middle = routeBetween(projectOutside(from), projectOutside(to));
  }
  if (middle.empty()) {
    return {RouteStatus::kUnroutable, {}};
  }
  if (!from_door) {
    middle.insert(middle.begin(), from);
  }
  if (!to_door) {
    middle.push_back(to);
  }
  auto corners = Corners(middle);
  // Keep each door as an explicit vertex even when the access leg is collinear.
  if (from_door && from != corners.front()) {
    corners.insert(corners.begin(), from);
  }
  if (to_door && to != corners.back()) {
    corners.push_back(to);
  }
  if (corners.size() < 2U) {
    return {RouteStatus::kUnroutable, {}};
  }
  return {RouteStatus::kRouted, std::move(corners)};
}

auto ClockRouteObstacles::route(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) const -> std::vector<Point<int>>
{
  auto result = routeResult(from, to, from_is_pin, to_is_pin);
  return result.routed() ? std::move(result.points) : std::vector<Point<int>>{};
}

auto ClockRoutePath(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) -> std::vector<Point<int>>
{
  const auto* obstacles = ClockRouteObstacles::installed();
  if (obstacles == nullptr) {
    return {from, to};
  }
  return obstacles->route(from, to, from_is_pin, to_is_pin);
}

auto ClockRouteLengthDbu(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) -> std::int64_t
{
  const auto* obstacles = ClockRouteObstacles::installed();
  if (obstacles == nullptr || obstacles->plainConnection(from, to, from_is_pin, to_is_pin)) {
    return LengthDbu(from, to);
  }
  const auto path = obstacles->route(from, to, from_is_pin, to_is_pin);
  if (path.size() < 2U) {
    return -1;
  }
  std::int64_t length = 0;
  for (std::size_t index = 1U; index < path.size(); ++index) {
    length += LengthDbu(path[index - 1U], path[index]);
  }
  return length;
}

namespace {

auto ConnectClockRouteOn(ClockSteinerTree<>& tree, std::size_t parent_id, std::size_t child_id, const ClockRouteObstacles* obstacles) -> bool
{
  const auto* parent = tree.get_node(parent_id);
  const auto* child = tree.get_node(child_id);
  if (parent == nullptr || child == nullptr) {
    return false;
  }
  const auto child_location = child->location;
  const auto route = obstacles == nullptr ? ClockRouteObstacles::RouteResult{ClockRouteObstacles::RouteStatus::kRouted, {parent->location, child_location}}
                                          : obstacles->routeResult(parent->location, child_location, parent->is_terminal, child->is_terminal);
  if (!route.routed()) {
    return false;
  }
  const auto& path = route.points;
  auto last_id = parent_id;
  auto last_location = parent->location;
  // The nodes above are not read again: adding a corner may move them.
  for (std::size_t corner = 1U; corner + 1U < path.size(); ++corner) {
    const auto corner_id = tree.addNode("route_corner_" + std::to_string(child_id) + "_" + std::to_string(corner), path[corner], false, 0.0, 0.0);
    const auto distance = static_cast<int>(LengthDbu(last_location, path[corner]));
    if (corner_id == ClockSteinerTree<>::kInvalidId || tree.addEdge(last_id, corner_id, distance, distance) == ClockSteinerTree<>::kInvalidId) {
      return false;
    }
    last_id = corner_id;
    last_location = path[corner];
  }
  const auto distance = static_cast<int>(LengthDbu(last_location, child_location));
  return tree.addEdge(last_id, child_id, distance, distance) != ClockSteinerTree<>::kInvalidId;
}

}  // namespace

auto ConnectClockRoute(ClockSteinerTree<>& tree, std::size_t parent_id, std::size_t child_id) -> bool
{
  return ConnectClockRouteOn(tree, parent_id, child_id, ClockRouteObstacles::installed());
}

auto RouteClockTree(const ClockSteinerTree<>& topology, bool dedicated_macro_leaf) -> ClockSteinerTree<>
{
  if (!dedicated_macro_leaf) {
    return RouteClockTree(topology, std::unordered_set<std::string>{});
  }
  const auto* macro_access = ClockRouteObstacles::installedMacroAccess();
  const auto* obstacles = ClockRouteObstacles::installed();
  if (macro_access == nullptr || obstacles == nullptr || topology.node_count() == 0U) {
    return topology;
  }
  ClockSteinerTree<> routed;
  for (const auto& node : topology.get_nodes()) {
    const auto location = node.is_terminal ? node.location : obstacles->projectOutside(node.location);
    if (routed.addNode(node.name, location, node.is_terminal, node.pin_cap, node.insertion_delay) != node.id) {
      return {};
    }
  }
  routed.setRoot(topology.get_root());
  for (const auto& edge : topology.get_edges()) {
    if (!ConnectClockRouteOn(routed, edge.source_node_id, edge.target_node_id, macro_access)) {
      return {};
    }
  }
  return routed;
}

auto RouteClockTree(const ClockSteinerTree<>& topology, const std::unordered_set<std::string>& macro_terminal_names) -> ClockSteinerTree<>
{
  const auto* obstacles = ClockRouteObstacles::installed();
  if (obstacles == nullptr || topology.node_count() == 0U) {
    return topology;
  }
  const auto* macro_access = ClockRouteObstacles::installedMacroAccess();
  const auto obstacle_for_node = [&](const auto& node) -> const ClockRouteObstacles* {
    return macro_access != nullptr && node.is_terminal && macro_terminal_names.contains(node.name) ? macro_access : obstacles;
  };
  ClockSteinerTree<> routed;
  for (const auto& node : topology.get_nodes()) {
    const auto location = node.is_terminal ? node.location : obstacles->projectOutside(node.location);
    if (routed.addNode(node.name, location, node.is_terminal, node.pin_cap, node.insertion_delay) != node.id) {
      return {};
    }
  }
  routed.setRoot(topology.get_root());
  for (const auto& edge : topology.get_edges()) {
    const auto& source = topology.get_nodes().at(edge.source_node_id);
    const auto& target = topology.get_nodes().at(edge.target_node_id);
    const auto* edge_obstacles = obstacle_for_node(source) == macro_access || obstacle_for_node(target) == macro_access ? macro_access : obstacles;
    if (!ConnectClockRouteOn(routed, edge.source_node_id, edge.target_node_id, edge_obstacles)) {
      return {};
    }
  }
  return routed;
}

}  // namespace icts
