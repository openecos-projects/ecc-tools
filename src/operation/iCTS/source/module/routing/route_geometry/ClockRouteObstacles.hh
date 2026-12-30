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
 * @file ClockRouteObstacles.hh
 * @brief Shortest rectilinear clock route around the hard-macro obstructions of the clock routing layers.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "Point.hh"
#include "SteinerTree.hh"
#include "wire/ClockWireTechnology.hh"

namespace icts {

// Each direction is blocked by the metal regions common to its available layers.
class ClockRouteObstacles
{
 public:
  enum class RouteStatus : std::uint8_t
  {
    kRouted,
    kUnroutable,
  };

  struct RouteResult
  {
    RouteStatus status = RouteStatus::kUnroutable;
    std::vector<Point<int>> points;

    [[nodiscard]] auto routed() const -> bool { return status == RouteStatus::kRouted; }
  };

  ClockRouteObstacles(std::vector<ClockWireRect> vertical_blocked, std::vector<ClockWireRect> horizontal_blocked, std::vector<ClockWireRect> via_blocked = {});
  ~ClockRouteObstacles();

  // The obstructions every later clock-route query of this process runs around; nullptr removes them.

  static auto install(std::shared_ptr<const ClockRouteObstacles> obstacles, std::shared_ptr<const ClockRouteObstacles> macro_access = nullptr) -> void;
  static auto installed() -> const ClockRouteObstacles*;
  static auto installedMacroAccess() -> const ClockRouteObstacles*;

  // Whether both bend orders clear the wire legs and any bend vias.
  [[nodiscard]] auto empty() const -> bool { return _xs.empty(); }
  auto direct(const Point<int>& from, const Point<int>& to) const -> bool;
  // A complete connection can use the plain path only if neither pin needs an access leg.
  auto plainConnection(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) const -> bool;
  auto containsWire(const Point<int>& point) const -> bool;
  auto contains(const Point<int>& point) const -> bool;
  auto projectOutside(const Point<int>& point) const -> Point<int>;
  // Boundary corners of vertical/horizontal obstacles intersecting the straight legs between from and to.
  auto escapeCorners(const Point<int>& from, const Point<int>& to) const -> std::vector<Point<int>>;
  // The corner points of the shortest route from one point to the other, both included; two points
  // that differ in both coordinates connect in either bend order. A pin inside a region is reached
  // from the nearest edge of that region; a junction is not.
  [[nodiscard]] auto routeResult(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) const -> RouteResult;
  auto route(const Point<int>& from, const Point<int>& to, bool from_is_pin, bool to_is_pin) const -> std::vector<Point<int>>;

 private:
  auto verticalClear(std::int64_t x, std::int64_t y_first, std::int64_t y_second) const -> bool;
  auto horizontalClear(std::int64_t y, std::int64_t x_first, std::int64_t x_second) const -> bool;
  auto viaClear(const Point<int>& point) const -> bool;
  auto needsDoor(const Point<int>& point, bool is_pin) const -> bool;
  auto bendClear(const Point<int>& from, const Point<int>& to, bool horizontal_first) const -> bool;
  auto search(const Point<int>& from, const Point<int>& to) const -> std::vector<Point<int>>;
  auto routeBetween(const Point<int>& start, const Point<int>& goal) const -> std::vector<Point<int>>;

  // Search keys preserve direction, since equal-length paths can tie differently.
  using DetourKey = std::array<int, 4U>;
  mutable std::mutex _detour_mutex;
  mutable std::map<DetourKey, std::vector<Point<int>>> _detours;
  struct RectangleIndex;
  std::unique_ptr<const RectangleIndex> _vertical_blocked;
  std::unique_ptr<const RectangleIndex> _horizontal_blocked;
  std::unique_ptr<const RectangleIndex> _via_blocked;
  std::vector<std::int64_t> _xs;
  std::vector<std::int64_t> _ys;
};

// The same queries against the installed obstructions; the direct connection when none are installed.
auto ClockRoutePath(const Point<int>& from, const Point<int>& to, bool from_is_pin = true, bool to_is_pin = true) -> std::vector<Point<int>>;
auto ClockRouteLengthDbu(const Point<int>& from, const Point<int>& to, bool from_is_pin = true, bool to_is_pin = true) -> std::int64_t;
// Join a node of a clock tree to its parent along that route: one node per corner, one edge per leg.
auto ConnectClockRoute(ClockSteinerTree<>& tree, std::size_t parent_id, std::size_t child_id) -> bool;
// Project shared Steiner junctions before routing any of their incident edges.
auto RouteClockTree(const ClockSteinerTree<>& topology, bool dedicated_macro_leaf = false) -> ClockSteinerTree<>;

auto RouteClockTree(const ClockSteinerTree<>& topology, const std::unordered_set<std::string>& macro_terminal_names) -> ClockSteinerTree<>;

}  // namespace icts
