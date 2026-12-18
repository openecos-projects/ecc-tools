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
 * @file RouteEstimator.hh
 * @brief Estimates clock-route parasitics and obstacle detours.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "ClockLoad.hh"
#include "MacroCrossings.hh"
#include "StageTimingModel.hh"
#include "routing/route_geometry/ClockRouteObstacles.hh"

namespace icts {

struct FastStaPiModel;

enum class PinAccessLoads
{
  kFixedSinks,
  kBuiltBuffers,
  kAll,
};

class RouteEstimator
{
 public:
  RouteEstimator(const ClockRouteSegmentRc& rc, const ClockRouteObstructions& obstructions, const ClockRouteObstructions& pin_access = {},
                 std::shared_ptr<const ClockWireOccupancyMap> occupancy = nullptr, std::shared_ptr<const ClockWireTechnology> technology = nullptr);

  [[nodiscard]] auto rc() const -> const ClockRouteSegmentRc& { return _rc; }
  [[nodiscard]] auto minimumRoutePitchDbu() const -> double;
  [[nodiscard]] auto minFullTrackCapPerUm() const -> double;
  [[nodiscard]] auto minWireCapPerUm() const -> double;
  [[nodiscard]] auto minTimingCapPerUm() const -> double;
  [[nodiscard]] auto fullTrackExtensionCapPf(double distance_dbu) const -> double;
  [[nodiscard]] auto promotedTrackExtensionCapPf(double distance_dbu) const -> double;
  [[nodiscard]] auto hasTrackPromotion() const -> bool { return _promoted_track_cap_rates.front() > 0.0 || _promoted_track_cap_rates.back() > 0.0; }
  [[nodiscard]] static auto projectedDetailedLoadPf(const NetParasitics& route, double cap_limit_pf, bool independent_route = false) -> double;
  [[nodiscard]] static auto projectedDriverLoadPf(const NetParasitics& route, double cap_limit_pf, bool trunk, bool leaf, bool independent_route) -> double;
  [[nodiscard]] static auto projectedLeafLoadPf(const NetParasitics& route, double cap_limit_pf, bool independent_route) -> double;
  [[nodiscard]] auto detailedTrunkReservePf(double longest_span_dbu, std::size_t receiver_drops) const -> double;
  [[nodiscard]] auto hasSpatialCoupling() const -> bool { return _occupancy != nullptr && _rc.coupling_layer.has_value(); }
  [[nodiscard]] auto hasPinAccessObstructions() const -> bool { return _pin_access != nullptr; }
  [[nodiscard]] auto hasRoutingObstructions() const -> bool { return !_router.empty() || (_macro_access_router && !_macro_access_router->empty()); }
  [[nodiscard]] auto pinAccessCrossingUm(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto trunkPinAccessCrossingUm(const Point<int>& from, std::span<const ClockLoad> loads) const -> double;
  [[nodiscard]] auto measure(const Point<int>& driver, std::span<const ClockLoad> loads,
                             const std::optional<std::vector<int32_t>>& driver_layers = std::nullopt, FastStaPiModel* driver_pi = nullptr) const
      -> std::optional<NetParasitics>;
  [[nodiscard]] auto pinAccessDetours(const Point<int>& driver, std::span<const ClockLoad> loads, PinAccessLoads scope = PinAccessLoads::kFixedSinks) const
      -> std::size_t;
  [[nodiscard]] auto pinAccessDetourLowerBound(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto blocksPinAccessMove(const Point<int>& from, const Point<int>& to) const -> bool;
  [[nodiscard]] auto blocksTrunkAccessMove(const Point<int>& from, const Point<int>& to) const -> bool;
  [[nodiscard]] auto trunkAccessTarget(const Point<int>& from, const Point<int>& to) const -> Point<int>;
  [[nodiscard]] auto hasPinAccessDetour(const Point<int>& driver, std::span<const ClockLoad> loads) const -> bool;
  [[nodiscard]] auto path(const Point<int>& from, const ClockLoad& load) const -> std::vector<Point<int>>;
  [[nodiscard]] auto repeaterPath(const Point<int>& from, const ClockLoad& load) const -> std::vector<Point<int>>;
  [[nodiscard]] auto alternatePath(const Point<int>& from, const ClockLoad& load) const -> std::vector<Point<int>>;
  [[nodiscard]] auto detourLowerBound(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto detourLowerBound(const Point<int>& from, const LoadAccessGeometry& access) const -> double { return detourLowerBound(from, access.point); }
  [[nodiscard]] auto distance(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto intersectsObstructions(const Rect<int>& bounds) const -> bool;
  [[nodiscard]] auto outsideObstructions(const Point<int>& point) const -> bool;
  [[nodiscard]] auto escapeAnchor(const Point<int>& anchor, std::span<const ClockLoad> loads) const -> std::optional<Point<int>>;
  [[nodiscard]] auto detourEscapeAnchors(const Point<int>& driver, std::span<const ClockLoad> loads) const -> std::vector<Point<int>>;

 private:
  [[nodiscard]] auto singleLoadRouter(const ClockLoad& load) const -> const ClockRouteObstacles&;
  [[nodiscard]] auto wireCapFloors() const -> std::array<double, 2>;
  [[nodiscard]] auto requiresPinAccessDetour(const Point<int>& from, const Point<int>& target) const -> bool;

  enum class PathMode
  {
    kHorizontalFirst,
    kClearDiagonal,
    kVerticalFirst,
  };

  [[nodiscard]] auto buildPath(const Point<int>& from, const ClockLoad& load, PathMode mode) const -> std::vector<Point<int>>;
  struct RouteTopology;
  [[nodiscard]] static auto buildTopology(const Point<int>& driver, std::span<const ClockLoad> loads) -> RouteTopology;
  [[nodiscard]] auto measureOn(const ClockRouteObstacles& router, const RouteTopology& topology, const Point<int>& driver, std::span<const ClockLoad> loads,
                               const std::optional<std::vector<int32_t>>& driver_layers, FastStaPiModel* driver_pi) const -> std::optional<NetParasitics>;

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

  double _upper_plane_cap_delta_per_um = 0.0;
  std::array<double, 2U> _promoted_track_cap_rates{};
  double _receiver_drop_cap_pf = 0.0;
  double _upper_plane_pitch_dbu = 0.0;
  bool _upper_plane_horizontal = false;
  ClockRouteSegmentRc _rc;
  std::array<ClockRouteSegmentRc, 2U> _leg_rc;
  std::array<double, 2U> _full_track_cap_rates{};
  std::shared_ptr<const ClockWireOccupancyMap> _occupancy;
  std::shared_ptr<const ClockWireTechnology> _technology;
  std::vector<ViaLayerMetal> _via_metal;
  ClockRouteObstacles _router;
  std::unique_ptr<ClockRouteObstacles> _macro_access_router;
  std::unique_ptr<ClockRouteObstacles> _pin_access;
  std::unique_ptr<MacroCrossings> _pin_access_horizontal;
  std::unique_ptr<MacroCrossings> _pin_access_vertical;
  std::unique_ptr<MacroCrossings> _pin_access_crossings;
  MacroCrossings _horizontal;
  MacroCrossings _vertical;
};

auto ManhattanDbu(const Point<int>& a, const Point<int>& b) -> double;
auto RectilinearJunction(const Point<int>& source, const Point<int>& first, const Point<int>& second) -> Point<int>;
auto RoutePathDistances(std::span<const Point<int>> path) -> std::vector<double>;
auto RoutePathPoint(std::span<const Point<int>> path, std::span<const double> distances, double position) -> Point<int>;

}  // namespace icts
