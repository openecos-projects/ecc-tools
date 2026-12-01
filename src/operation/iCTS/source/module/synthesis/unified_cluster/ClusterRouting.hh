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
 * @file ClusterRouting.hh
 * @brief FLUTE parasitics and obstacle queries shared by clustering and placement.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "ClockRouteObstacles.hh"
#include "MacroCrossings.hh"
#include "TierTimingModel.hh"
#include "TimedClockLoad.hh"

namespace icts::unified_cluster {

class ClusterRouting
{
 public:
  ClusterRouting(const ClockRouteSegmentRc& rc, const ClockRouteObstructions& obstructions, const ClockRouteObstructions& pin_access = {},
                 std::shared_ptr<const ClockWireOccupancyMap> occupancy = nullptr, std::shared_ptr<const ClockWireTechnology> technology = nullptr);

  [[nodiscard]] auto rc() const -> const ClockRouteSegmentRc& { return _rc; }
  [[nodiscard]] auto hasSpatialCoupling() const -> bool { return _occupancy != nullptr && _rc.coupling_layer.has_value(); }
  [[nodiscard]] auto measure(const Point<int>& driver, std::span<const TimedClockLoad> loads,
                             const std::optional<std::vector<int32_t>>& driver_layers = std::nullopt) const -> std::optional<NetParasitics>;
  [[nodiscard]] auto pinAccessDetours(const Point<int>& driver, std::span<const TimedClockLoad> loads) const -> std::size_t;
  [[nodiscard]] auto path(const Point<int>& from, const TimedClockLoad& load) const -> std::vector<Point<int>>;
  [[nodiscard]] auto detourLowerBound(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto detourLowerBound(const Point<int>& from, const LoadAccessGeometry& access) const -> double { return detourLowerBound(from, access.point); }
  [[nodiscard]] auto distance(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto intersectsObstructions(const Rect<int>& bounds) const -> bool;
  [[nodiscard]] auto outsideObstructions(const Point<int>& point) const -> bool;
  [[nodiscard]] auto escapeAnchor(const Point<int>& anchor, std::span<const TimedClockLoad> loads) const -> std::optional<Point<int>>;

 private:
  [[nodiscard]] auto measureOn(const ClockRouteObstacles& router, const Point<int>& driver, std::span<const TimedClockLoad> loads,
                               const std::optional<std::vector<int32_t>>& driver_layers) const -> std::optional<NetParasitics>;

  struct ViaFootprint
  {
    long double area_um2 = 0.0;
    long double perimeter_um = 0.0;
  };

  struct ViaLayerMetal
  {
    ClockWireCouplingLayer coupling;
    ViaFootprint lower;
    ViaFootprint upper;
    ViaFootprint joined;
  };

  [[nodiscard]] auto measureViaStack(const Point<int>& point, std::size_t low, std::size_t high, NetParasitics& net) const -> double;

  ClockRouteSegmentRc _rc;
  std::shared_ptr<const ClockWireOccupancyMap> _occupancy;
  std::shared_ptr<const ClockWireTechnology> _technology;
  std::vector<ViaLayerMetal> _via_metal;
  ClockRouteObstacles _router;
  std::unique_ptr<ClockRouteObstacles> _pin_access;
  MacroCrossings _horizontal;
  MacroCrossings _vertical;
};

auto ManhattanDbu(const Point<int>& a, const Point<int>& b) -> double;
auto RectilinearJunction(const Point<int>& source, const Point<int>& first, const Point<int>& second) -> Point<int>;

}  // namespace icts::unified_cluster
