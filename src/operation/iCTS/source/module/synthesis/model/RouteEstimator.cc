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
 * @file RouteEstimator.cc
 * @brief Measure FLUTE routes with affine wire RC and per-terminal Elmore delay.
 */

#include "RouteEstimator.hh"

#include <algorithm>
#include <array>
#include <boost/container/small_vector.hpp>
#include <boost/polygon/polygon.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FLUTERouter.hh"
#include "parasitics/FastSTAParasitics.hh"
#include "wire/ClockRouteSegmentRC.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {

auto pointKey(const Point<int>& point) -> std::uint64_t
{
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(point.get_x())) << 32U) | static_cast<std::uint32_t>(point.get_y());
}

auto liesOnLeg(const Point<int>& from, const Point<int>& to, const Point<int>& point) -> bool
{
  const bool horizontal = from.get_y() == to.get_y() && from.get_y() == point.get_y();
  const bool vertical = from.get_x() == to.get_x() && from.get_x() == point.get_x();
  return (horizontal || vertical) && Rect<int>(from, to).contains(point);
}

struct WireLeg
{
  double resistance_ohm;
  double cap_pf;
  Point<int> end;
};

struct ViaSite
{
  std::size_t low = std::numeric_limits<std::size_t>::max();
  std::size_t high = 0U;

  auto attach(std::size_t layer) -> void
  {
    low = std::min(low, layer);
    high = std::max(high, layer);
  }

  auto attachPin(const std::optional<std::vector<int32_t>>& pin_layers, const ClockWireTechnology& technology) -> void
  {
    if (low > high || !pin_layers) {
      return;
    }
    std::optional<std::pair<std::size_t, std::size_t>> best;
    for (std::size_t layer = 0U; layer < technology.layers.size(); ++layer) {
      if (std::ranges::find(*pin_layers, technology.layers[layer].id) != pin_layers->end()) {
        const auto distance = layer < low ? low - layer : layer - std::min(layer, high);
        const std::pair rank{distance, layer};
        if (!best || rank < *best) {
          best = rank;
        }
      }
    }
    if (best) {
      attach(best->second);
    }
  }
};

class ViaSites
{
 public:
  auto clear() -> void
  {
    _local.clear();
    _overflow.clear();
  }

  auto find(std::uint64_t key) -> ViaSite*
  {
    if (_overflow.empty()) {
      const auto site = std::ranges::find(_local, key, &Entry::first);
      return site == _local.end() ? nullptr : &site->second;
    }
    const auto site = _overflow.find(key);
    return site == _overflow.end() ? nullptr : &site->second;
  }

  auto operator[](std::uint64_t key) -> ViaSite&
  {
    if (auto* site = find(key)) {
      return *site;
    }
    if (_overflow.empty()) {
      if (_local.size() < _local.capacity()) {
        return _local.emplace_back(key, ViaSite{}).second;
      }
      _overflow.insert(_local.begin(), _local.end());
      _local.clear();
    }
    return _overflow[key];
  }

 private:
  using Entry = std::pair<std::uint64_t, ViaSite>;
  boost::container::small_vector<Entry, 32U> _local;
  boost::unordered_flat_map<std::uint64_t, ViaSite> _overflow;
};

auto registerWire(ViaSites& sites, const ClockWireTechnology* technology, const Point<int>& a, const Point<int>& b) -> void
{
  if (technology != nullptr) {
    const auto layer = a.get_y() == b.get_y() ? technology->horizontal_layer : technology->vertical_layer;
    sites[pointKey(a)].attach(layer);
    sites[pointKey(b)].attach(layer);
  }
}

auto spatialCoupling(const ClockWireCouplingLayer& layer, const ClockWireOccupancy& occupancy, long double area, long double perimeter, NetParasitics& net)
    -> ClockWireCoupling
{
  const auto modeled = MeasureClockWireCoupling(layer, occupancy, area, perimeter);
  const auto full = MeasureClockWireCoupling(layer, {1.0, 1.0}, area, perimeter);
  net.remaining_coupling.vertical_pf += full.vertical_pf - modeled.vertical_pf;
  net.remaining_coupling.coplanar_pf += full.coplanar_pf - modeled.coplanar_pf;
  net.occupied_sidewall_cap_pf += modeled.coplanar_pf;
  return modeled;
}

auto measureLeg(const Point<int>& start, const Point<int>& end, const ClockRouteSegmentRc& rc, const ClockWireOccupancyMap* occupancy, NetParasitics& net)
    -> WireLeg
{
  const double length = ManhattanDbu(start, end) / rc.dbu_per_um;
  double physical_cap = length * rc.capacitance_per_um_pf + rc.capacitance_end_pf;
  double timing_cap = length * rc.timing_capacitance_per_um_pf + rc.timing_capacitance_end_pf;
  if (occupancy != nullptr && rc.coupling_layer) {
    const auto& layer = *rc.coupling_layer;
    const auto rho = occupancy->querySegmentOccupancy({std::min(start.get_x(), end.get_x()), std::min(start.get_y(), end.get_y()),
                                                       std::max(start.get_x(), end.get_x()), std::max(start.get_y(), end.get_y())});
    const auto width = rc.metal_width_um;
    const auto area = width * (length + width);
    const auto perimeter = 2.0 * (length + 2.0 * width);
    const auto remaining = net.remaining_coupling.physicalPf();
    const auto coupling = spatialCoupling(layer, rho, area, perimeter, net);
    physical_cap = area * layer.area_capacitance_pf_per_um2 + perimeter * layer.edge_capacitance_pf_per_um + coupling.physicalPf();
    timing_cap = physical_cap + coupling.coplanar_pf;
    // An occupied track on either side can force the access jog onto the
    // other direction. When both are occupied, price the exit and return.
    const auto occupied = rho.forDirection(layer.horizontal);
    net.access_detour_reserve_pf += 2.0 * occupied * occupied * (physical_cap + net.remaining_coupling.physicalPf() - remaining);
  }
  net.wirelength_um += length;
  net.physical_load_pf += physical_cap;
  net.timing_load_pf += timing_cap;
  return {length * rc.resistance_per_um_ohm, timing_cap, end};
}

// Walk distributed segments towards the driver using the same three
// admittance moments as FastSTA. Each leg has half its C at each end.
// The Elmore traversal already counts the downstream pin and via loads.
auto prependLeg(FastStaRcMoments& subtree, const WireLeg& leg, double downstream_pf) -> void
{
  subtree.y1 = downstream_pf + leg.cap_pf * 0.5;
  FastStaRcMoments parent{.y1 = leg.cap_pf * 0.5};
  parent.merge(subtree, leg.resistance_ohm);
  subtree = parent;
}

auto finishPi(FastStaPiModel* pi, FastStaRcMoments moments, double total_pf) -> bool
{
  if (!pi) {
    return true;
  }
  moments.y1 = total_pf;
  const auto reduced = moments.driverPi();
  if (!reduced) {
    return false;
  }
  *pi = *reduced;
  return true;
}

// A direct rectilinear connection has at most one leg in each direction.
using WireLegs = boost::container::small_vector<WireLeg, 2U>;

auto wireLegs(const Point<int>& from, const Point<int>& to, const std::array<ClockRouteSegmentRc, 2U>& leg_rc, const ClockRouteObstacles& router, bool from_pin,
              bool to_pin, NetParasitics& net, const ClockWireOccupancyMap* occupancy, const ClockWireTechnology* technology, ViaSites& sites)
    -> std::optional<WireLegs>
{
  const bool direct = router.plainConnection(from, to, from_pin, to_pin);
  const std::array direct_path{from, to};
  const auto detour = direct ? std::vector<Point<int>>{} : router.route(from, to, from_pin, to_pin);
  const std::span<const Point<int>> path = direct ? std::span<const Point<int>>(direct_path) : std::span<const Point<int>>(detour);
  if (path.size() < 2U) {
    return std::nullopt;
  }
  WireLegs legs;
  for (std::size_t index = 1U; index < path.size(); ++index) {
    const auto& a = path[index - 1U];
    const auto& b = path[index];
    if (!direct && !router.direct(a, b)) {
      // Only the access leg inside the pin's own macro may be blocked.
      const auto start = index == 1U && from_pin ? router.projectOutside(a) : a;
      const auto end = index + 1U == path.size() && to_pin ? router.projectOutside(b) : b;
      if (!liesOnLeg(a, b, start) || !liesOnLeg(a, b, end) || !router.direct(start, end)) {
        return std::nullopt;
      }
    }
    const Point<int> bend(b.get_x(), a.get_y());
    if (a != bend) {
      legs.push_back(measureLeg(a, bend, leg_rc[0], occupancy, net));
      registerWire(sites, technology, a, bend);
    }
    if (bend != b) {
      legs.push_back(measureLeg(bend, b, leg_rc[1], occupancy, net));
      registerWire(sites, technology, bend, b);
    }
  }
  return legs;
}

}  // namespace

auto ManhattanDbu(const Point<int>& a, const Point<int>& b) -> double
{
  return std::abs(static_cast<double>(a.get_x()) - b.get_x()) + std::abs(static_cast<double>(a.get_y()) - b.get_y());
}

auto RectilinearJunction(const Point<int>& source, const Point<int>& first, const Point<int>& second) -> Point<int>
{
  // The coordinate-wise median lies on a shortest path between each pair.
  return Rect<int>(std::min(first.get_x(), second.get_x()), std::min(first.get_y(), second.get_y()), std::max(first.get_x(), second.get_x()),
                   std::max(first.get_y(), second.get_y()))
      .clamp(source);
}

auto RoutePathDistances(std::span<const Point<int>> path) -> std::vector<double>
{
  std::vector<double> distances(path.size(), 0.0);
  for (std::size_t i = 1U; i < path.size(); ++i) {
    distances[i] = distances[i - 1U] + ManhattanDbu(path[i - 1U], path[i]);
  }
  return distances;
}

auto RoutePathPoint(std::span<const Point<int>> path, std::span<const double> distances, double position) -> Point<int>
{
  if (position <= distances.front()) {
    return path.front();
  }
  const auto next = static_cast<std::size_t>(std::ranges::upper_bound(distances, position) - distances.begin());
  if (next == path.size()) {
    return path.back();
  }
  const auto& a = path[next - 1U];
  const auto& b = path[next];
  const double ratio = (position - distances[next - 1U]) / (distances[next] - distances[next - 1U]);
  return {static_cast<int>(std::round(std::lerp(a.get_x(), b.get_x(), ratio))), static_cast<int>(std::round(std::lerp(a.get_y(), b.get_y(), ratio)))};
}

RouteEstimator::RouteEstimator(const ClockRouteSegmentRc& rc, const ClockRouteObstructions& obstructions, const ClockRouteObstructions& pin_access,
                               std::shared_ptr<const ClockWireOccupancyMap> occupancy, std::shared_ptr<const ClockWireTechnology> technology)
    : _rc(rc),
      _leg_rc{rc, rc},
      _occupancy(std::move(occupancy)),
      _technology(std::move(technology)),
      _router(obstructions.vertical_blocked, obstructions.horizontal_blocked, obstructions.via_blocked),
      _horizontal(obstructions.horizontal_blocked, true),
      _vertical(obstructions.vertical_blocked, false)
{
  if (obstructions.has_placement_halo_pinch) {
    _macro_access_router
        = std::make_unique<ClockRouteObstacles>(obstructions.physical_vertical_blocked, obstructions.physical_horizontal_blocked, obstructions.via_blocked);
  }
  if (!pin_access.vertical_blocked.empty() || !pin_access.horizontal_blocked.empty()) {
    _pin_access = std::make_unique<ClockRouteObstacles>(pin_access.vertical_blocked, pin_access.horizontal_blocked);
    _pin_access_horizontal = std::make_unique<MacroCrossings>(pin_access.horizontal_blocked, true);
    _pin_access_vertical = std::make_unique<MacroCrossings>(pin_access.vertical_blocked, false);
    auto blocked = pin_access.horizontal_blocked;
    blocked.insert(blocked.end(), pin_access.vertical_blocked.begin(), pin_access.vertical_blocked.end());
    _pin_access_crossings = std::make_unique<MacroCrossings>(blocked, true, MacroCrossings::Geometry::kRectangles);
  }
  if (_occupancy && rc.coupling_layer && _technology && _technology->dbu_per_um > 0) {
    const std::array axes{_technology->horizontal_layer, _technology->vertical_layer};
    for (std::size_t axis = 0; axis < axes.size(); ++axis) {
      const auto layer = axes[axis];
      if (layer >= _technology->layers.size()) {
        continue;
      }
      const auto width = std::round(ClockWireWidthDbu(*_technology, layer, rc.configured_width_um));
      if (width > 0.0 && std::isfinite(width)) {
        auto& leg = _leg_rc[axis];
        leg.metal_width_um = width / _technology->dbu_per_um;
        leg.coupling_layer = DescribeClockWireCoupling(*_technology, layer);
        leg.resistance_per_um_ohm = _technology->layers[layer].sheet_resistance_ohm / leg.metal_width_um;
      }
    }
  }
  std::ranges::transform(_leg_rc, _full_track_cap_rates.begin(), [&](const ClockRouteSegmentRc& leg) {
    if (_occupancy && leg.coupling_layer && leg.metal_width_um > 0.0) {
      const auto& layer = *leg.coupling_layer;
      const auto full = MeasureClockWireCoupling(layer, {1.0, 1.0}, leg.metal_width_um, 2.0);
      return leg.metal_width_um * layer.area_capacitance_pf_per_um2 + 2.0 * layer.edge_capacitance_pf_per_um + full.physicalPf();
    }
    return std::max(leg.capacitance_per_um_pf, leg.timing_capacitance_per_um_pf);
  });
  if (_technology == nullptr || _technology->dbu_per_um <= 0
      || std::ranges::none_of(_technology->vias, [](const auto& via) -> bool { return via.has_value(); })) {
    _technology.reset();
    return;
  }
  const auto& tech = *_technology;
  const auto footprint = [&](std::span<const ClockWireRect> lower, std::span<const ClockWireRect> upper) -> ViaFootprint {
    namespace bp = boost::polygon;
    bp::polygon_90_set_data<int64_t> metal;
    for (const auto rectangles : {lower, upper}) {
      for (const auto& rect : rectangles) {
        metal.insert(bp::rectangle_data<int64_t>(rect.xmin, rect.ymin, rect.xmax, rect.ymax));
      }
    }
    // Intermediate layers may share the adjacent vias' enclosures.
    const auto scale = static_cast<long double>(tech.dbu_per_um);
    std::vector<bp::polygon_90_with_holes_data<int64_t>> polygons;
    metal.get(polygons);
    ViaFootprint result;
    for (const auto& polygon : polygons) {
      result.area_um2 += static_cast<long double>(bp::area(polygon)) / (scale * scale);
      result.perimeter_um += static_cast<long double>(bp::perimeter(polygon)) / scale;
    }
    return result;
  };
  const auto metal = [&](std::size_t via, bool top) -> std::span<const ClockWireRect> {
    if (via >= tech.vias.size()) {
      return {};
    }
    const auto& connection = tech.vias[via];
    if (!connection) {
      return {};
    }
    return top ? connection->top_metal : connection->bottom_metal;
  };
  for (std::size_t layer = 0U; layer < tech.layers.size(); ++layer) {
    const auto lower = layer > 0U ? metal(layer - 1U, true) : std::span<const ClockWireRect>{};
    const auto upper = metal(layer, false);
    _via_metal.push_back({DescribeClockWireCoupling(tech, layer), footprint(lower, {}), footprint({}, upper), footprint(lower, upper)});
  }
  if (_occupancy && _rc.coupling_layer) {
    const auto first = std::max(tech.horizontal_layer, tech.vertical_layer);
    for (auto layer = first + 1U; layer < tech.layers.size() && layer - 1U < tech.vias.size() && tech.vias[layer - 1U]; ++layer) {
      if (!tech.layers[layer].macro_bypass_eligible) {
        continue;
      }
      const auto width = std::round(ClockWireWidthDbu(tech, layer, rc.configured_width_um)) / tech.dbu_per_um;
      const auto& coupling = _via_metal[layer].coupling;
      const auto full = MeasureClockWireCoupling(coupling, {1.0, 1.0}, width, 2.0);
      const double rate = width * coupling.area_capacitance_pf_per_um2 + 2.0 * coupling.edge_capacitance_pf_per_um + full.physicalPf();
      auto& projected = _promoted_track_cap_rates[tech.layers[layer].horizontal ? 0U : 1U];
      projected = std::max(projected, rate);
    }
  }
  // An alternate lane above the provisional clock pair introduces an
  // extra landing per receiver. Price its enclosure and the expected
  // access stubs from the routing tracks, using the adjacent usable plane.
  if (_rc.coupling_layer) {
    const auto lower = std::max(tech.horizontal_layer, tech.vertical_layer);
    const auto upper = lower + 1U;
    if (upper < tech.layers.size() && lower < tech.vias.size() && tech.vias[lower]) {
      const auto& preferred = tech.layers[lower];
      const auto enclosure = metal(lower, false);
      // A single-track promotion requires a via landing inside the
      // preferred plane's track. A via spanning neighboring tracks needs
      // a separately planned corridor and is already priced if present.
      const auto fits_track = [&](const ClockWireRect& rect) {
        return preferred.horizontal ? rect.ymax - rect.ymin <= preferred.preferred_pitch_dbu : rect.xmax - rect.xmin <= preferred.preferred_pitch_dbu;
      };
      if (enclosure.empty() || !std::ranges::all_of(enclosure, fits_track)) {
        return;
      }
      const auto& alternate = tech.layers[upper];
      const auto width_um = ClockWireWidthDbu(tech, upper, rc.configured_width_um) / tech.dbu_per_um;
      const auto& coupling = _via_metal[upper].coupling;
      const auto full = MeasureClockWireCoupling(coupling, {1.0, 1.0}, width_um, 2.0);
      const double rate = width_um * coupling.area_capacitance_pf_per_um2 + 2.0 * coupling.edge_capacitance_pf_per_um + full.physicalPf();
      _upper_plane_horizontal = alternate.horizontal;
      _upper_plane_pitch_dbu = alternate.preferred_pitch_dbu;
      const auto axis = alternate.horizontal ? 0U : 1U;
      _upper_plane_cap_delta_per_um = std::max(0.0, rate - _full_track_cap_rates[axis]);
      const auto pitch = static_cast<double>(tech.layers[tech.horizontal_layer].preferred_pitch_dbu) + tech.layers[tech.vertical_layer].preferred_pitch_dbu
                         + alternate.preferred_pitch_dbu;
      const auto landing_cap = [&](const ViaLayerMetal& metal, const ViaFootprint& shape) {
        const auto& coeff = metal.coupling;
        return static_cast<double>(shape.area_um2 * coeff.area_capacitance_pf_per_um2 + shape.perimeter_um * coeff.edge_capacitance_pf_per_um)
               + MeasureClockWireCoupling(coeff, {1.0, 1.0}, shape.area_um2, shape.perimeter_um).physicalPf();
      };
      _receiver_drop_cap_pf
          = fullTrackExtensionCapPf(pitch) + landing_cap(_via_metal[lower], _via_metal[lower].upper) + landing_cap(_via_metal[upper], _via_metal[upper].lower);
    }
  }
}

auto RouteEstimator::measureViaStack(const Point<int>& point, std::size_t low, std::size_t high, NetParasitics& net) const -> double
{
  if (low >= high) {
    return 0.0;
  }
  ClockWireOccupancy rho;
  if (_occupancy) {
    const auto& tech = *_technology;
    const auto x = NearestClockTrack(tech.layers[tech.vertical_layer], true, point.get_x(), std::numeric_limits<int>::min(), std::numeric_limits<int>::max())
                       .value_or(point.get_x());
    const auto y = NearestClockTrack(tech.layers[tech.horizontal_layer], false, point.get_y(), std::numeric_limits<int>::min(), std::numeric_limits<int>::max())
                       .value_or(point.get_y());
    rho = _occupancy->querySegmentOccupancy({x, y, x, y});
  }
  double timing = 0.0;
  for (std::size_t layer = low; layer <= high; ++layer) {
    const auto& metal = _via_metal[layer];
    const auto& below_high = layer == low ? metal.upper : metal.joined;
    const auto& shape = layer == high ? metal.lower : below_high;
    const auto& coefficients = metal.coupling;
    const auto coupled = _occupancy ? spatialCoupling(coefficients, rho, shape.area_um2, shape.perimeter_um, net) : ClockWireCoupling{};
    const auto physical
        = static_cast<double>(shape.area_um2 * coefficients.area_capacitance_pf_per_um2 + shape.perimeter_um * coefficients.edge_capacitance_pf_per_um)
          + coupled.physicalPf();
    net.physical_load_pf += physical;
    net.via_cap_pf += physical;
    timing += physical + coupled.coplanar_pf;
  }
  net.timing_load_pf += timing;
  return timing;
}

struct RouteEstimator::RouteTopology
{
  std::optional<FLUTERouter::ClockSteinerTreeType> tree;
  std::vector<std::size_t> load_nodes;
  double pin_cap_pf = 0.0;
};

auto RouteEstimator::buildTopology(const Point<int>& driver, std::span<const ClockLoad> loads) -> RouteTopology
{
  RouteTopology topology;
  std::vector<ClockRoutingTerminal> terminals;
  std::unordered_map<std::uint64_t, std::size_t> locations{{pointKey(driver), 0U}};
  for (const auto& load : loads) {
    const auto point = load.access_geom.point;
    const auto [position, inserted] = locations.try_emplace(pointKey(point), terminals.size() + 1U);
    const auto id = position->second;
    if (inserted) {
      terminals.push_back({{std::to_string(id), point}, load.pin_cap_pf, 0.0});
    } else if (id != 0U) {
      terminals[id - 1U].pin_cap += load.pin_cap_pf;
    }
    topology.load_nodes.push_back(id);
    topology.pin_cap_pf += load.pin_cap_pf;
  }
  if (!terminals.empty()) {
    topology.tree.emplace(FLUTERouter::buildTree({{"driver", driver}, 0.0, 0.0}, terminals));
  }
  return topology;
}

auto RouteEstimator::measure(const Point<int>& driver, std::span<const ClockLoad> loads, const std::optional<std::vector<int32_t>>& driver_layers,
                             FastStaPiModel* driver_pi) const -> std::optional<NetParasitics>
{
  const auto project = [&](std::optional<NetParasitics> route) {
    if (route && !loads.empty() && route->wirelength_um > 0.0 && (hasTrackPromotion() || _upper_plane_cap_delta_per_um > 0.0 || _receiver_drop_cap_pf > 0.0)) {
      auto low = loads.front().access_geom.point;
      auto high = low;
      double span_dbu = 0.0;
      double geometric_span_dbu = 0.0;
      double promoted_run_dbu = 0.0;
      double detour_run_dbu = 0.0;
      std::size_t receiver_drops = 0U;
      std::size_t movable_drops = 0U;
      std::size_t sink_drops = 0U;
      double drop_pressure = 0.0;
      bool has_macro = false;
      bool all_built = true;
      for (const auto& load : loads) {
        route->receiver_cap_pf += load.pin_cap_pf;
        has_macro |= load.kind == LoadKind::kSinkMacro;
        all_built &= load.kind == LoadKind::kBuiltBuffer;
        const auto& point = load.access_geom.point;
        low = {std::min(low.get_x(), point.get_x()), std::min(low.get_y(), point.get_y())};
        high = {std::max(high.get_x(), point.get_x()), std::max(high.get_y(), point.get_y())};
        const auto axis = _upper_plane_horizontal ? std::abs(static_cast<double>(driver.get_x()) - point.get_x())
                                                  : std::abs(static_cast<double>(driver.get_y()) - point.get_y());
        const auto reach_dbu = ManhattanDbu(driver, point);
        // On a single leg the measured path includes both pin escapes and
        // all detours. The slab bound can include the terminal's own keepout.
        const auto detour_dbu = loads.size() == 1U && hasPinAccessObstructions() ? std::max(0.0, route->wirelength_um * _rc.dbu_per_um - reach_dbu)
                                                                                 : detourLowerBound(driver, point);
        detour_run_dbu = std::max(detour_run_dbu, detour_dbu);
        geometric_span_dbu = std::max(geometric_span_dbu, reach_dbu);
        span_dbu = std::max(span_dbu, reach_dbu + detour_dbu);
        promoted_run_dbu = std::max(promoted_run_dbu, axis + detour_dbu);
        receiver_drops += axis >= _upper_plane_pitch_dbu;
        movable_drops += axis >= _upper_plane_pitch_dbu && load.kind == LoadKind::kBuiltBuffer;
        sink_drops += axis >= _upper_plane_pitch_dbu && load.kind == LoadKind::kSinkFF;
        if (_occupancy && axis >= _upper_plane_pitch_dbu && load.kind == LoadKind::kBuiltBuffer) {
          const auto local = _occupancy->querySegmentOccupancy({point.get_x(), point.get_y(), point.get_x(), point.get_y()});
          drop_pressure += local.horizontal * local.vertical;
        }
      }
      // A single adjacent routing plane can carry the matching preferred
      // direction. Orthogonal legs retain the capacitance of their own layer.
      // The measured tree includes its detours, so add only uncovered reach.
      const double extra_dbu = std::max(0.0, span_dbu - route->wirelength_um * _rc.dbu_per_um);
      const double route_dbu = route->wirelength_um * _rc.dbu_per_um;
      const double run_fraction = std::clamp(promoted_run_dbu / route_dbu, 0.0, 1.0);
      // An adjacent wire can run beside this section continuously. Account
      // for its switching load using the full sidewall seen on the tree.
      const double coherent_sidewall_pf = run_fraction * (route->occupied_sidewall_cap_pf + route->remaining_coupling.coplanar_pf);
      const double preferred_wire_cap = std::max(0.0, route->fullTrackLoadPf() - route->receiver_cap_pf);
      // A detour required by the capacity-aware map remains part of the route
      // budget even on an axis with no available promotion.
      const double macro_escape_reserve_pf = fullTrackExtensionCapPf(extra_dbu);
      route->detailed_route_reserve_pf = detailedTrunkReservePf(promoted_run_dbu, receiver_drops);
      route->macro_escape_reserve_pf = macro_escape_reserve_pf;
      // A repeater with one receiver has no shared exterior run. It
      // uses a single corridor unless the obstacle model requires a detour.
      const bool branched = loads.size() > 1U;
      const Rect<int> receiver_box{low, high};
      const auto closest = receiver_box.clamp(driver);
      const double outside = branched ? ManhattanDbu(driver, closest) : detour_run_dbu;
      const double exterior_fraction = std::clamp(outside / route_dbu, 0.0, 1.0);
      if (all_built && hasTrackPromotion()) {
        // A point-to-point trunk can promote its entire run. On a fork,
        // only the common approach to the box uses this pessimistic plane.
        const double horizontal = std::abs(static_cast<double>(driver.get_x()) - closest.get_x());
        const double vertical = std::abs(static_cast<double>(driver.get_y()) - closest.get_y());
        const double exposed = horizontal + vertical;
        const double run = std::min(route_dbu, exposed);
        const double horizontal_rate = std::max(_promoted_track_cap_rates.front(), _full_track_cap_rates.front());
        const double vertical_rate = std::max(_promoted_track_cap_rates.back(), _full_track_cap_rates.back());
        const double approach_cap = exposed > 0.0 ? (horizontal_rate * horizontal + vertical_rate * vertical) * (run / exposed) / _rc.dbu_per_um : 0.0;
        const double preferred_wire_only = std::max(0.0, preferred_wire_cap - route->via_cap_pf);
        route->promoted_exterior_load_pf = route->receiver_cap_pf + route->via_cap_pf + detailedTrunkReservePf(0.0, loads.size()) + approach_cap
                                           + preferred_wire_only * (1.0 - run / route_dbu) + promotedTrackExtensionCapPf(extra_dbu);
      }
      // Outside the receiver box, the common run can detour onto another
      // routing plane before branching. Price both the promoted run and
      // a parallel-track detour over the exposed part of the route.
      route->exterior_route_reserve_pf = exterior_fraction * (route->detailed_route_reserve_pf + exterior_fraction * coherent_sidewall_pf);
      const bool fixed_receivers = std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kExistingClockBranch; });
      const double built_share = fixed_receivers ? static_cast<double>(movable_drops) / std::max<std::size_t>(1U, receiver_drops) : 1.0;
      if (fixed_receivers) {
        route->exterior_route_reserve_pf *= built_share;
        route->detailed_route_reserve_pf *= built_share;
        route->macro_escape_reserve_pf *= built_share;
      }
      route->preferred_run_cap_pf = fullTrackExtensionCapPf(branched ? span_dbu : detour_run_dbu);
      const bool detour_corridor = branched && (intersectsObstructions(receiver_box) || intersectsObstructions(Rect<int>{driver, closest}));
      if (branched) {
        route->preferred_wire_cap_pf = detour_corridor ? built_share * preferred_wire_cap : 0.0;
        // At a junction the preferred pair can depart in four directions.
        // Additional distinct drops share corridors or take another via
        // stack. Price their landing and parallel-wire exposure together.
        constexpr std::size_t preferred_directions = 4U;
        const auto dense_drops = movable_drops - std::min(movable_drops, preferred_directions);
        const auto dense_sinks = sink_drops - std::min(sink_drops, preferred_directions);
        const double density = static_cast<double>(dense_drops) / loads.size();
        // Each competing drop can require a landing and a jog on both
        // preferred axes. The extra wire shares the crowded receiver box.
        const double occupied_access = drop_pressure / std::max<std::size_t>(1U, movable_drops);
        const double shared_access_pf = _receiver_drop_cap_pf * drop_pressure * dense_drops / std::max<std::size_t>(1U, movable_drops);
        route->dense_drop_reserve_pf = detailedTrunkReservePf(0.0, dense_drops) + density * coherent_sidewall_pf + shared_access_pf;
        // A shared pin-access corridor can carry another run when
        // receivers compete for both escape directions. Its demand grows
        // with the fraction of drops on already shared tracks.
        route->competing_access_reserve_pf = density * occupied_access * preferred_wire_cap;
        if ((has_macro && sink_drops != 0U) || (detour_corridor && dense_sinks != 0U)) {
          // A terminal group can promote a long escape even when it has
          // no downstream repeater. Bound the escape by geometric reach.
          const double shared_run_dbu = std::min(route_dbu, geometric_span_dbu);
          route->terminal_escape_cap_pf = fullTrackExtensionCapPf(shared_run_dbu) + detailedTrunkReservePf(shared_run_dbu, 0U);
        }
        route->terminal_detour_reserve_pf = static_cast<double>(dense_sinks) / loads.size() * route->access_detour_reserve_pf;
        if (detour_corridor) {
          route->detailed_route_reserve_pf += built_share * run_fraction * route->occupied_sidewall_cap_pf;
        }
        if (movable_drops != 0U) {
          // Long shared runs may be promoted inside the receiver envelope.
          route->detailed_route_reserve_pf += built_share * coherent_sidewall_pf;
        }
      }
    }
    return route;
  };
  if (loads.size() == 1U) {
    const auto& load = loads.front();
    const auto& target = load.access_geom.point;
    const auto measure_leg = [&](const ClockRouteObstacles& router, FastStaPiModel* pi) -> std::optional<NetParasitics> {
      NetParasitics net{.physical_load_pf = load.pin_cap_pf, .timing_load_pf = load.pin_cap_pf, .elmore_ns = {0.0}};
      if (driver == target) {
        if (pi) {
          *pi = {.near_cap_pf = net.timing_load_pf};
        }
        return net;
      }
      // A two-terminal FLUTE tree has one edge. Use the same physical leg,
      // pin vias and Elmore accumulation without allocating a Steiner tree.
      thread_local ViaSites sites;
      sites.clear();
      const auto legs = wireLegs(driver, target, _leg_rc, router, true, true, net, _occupancy.get(), _technology.get(), sites);
      if (!legs) {
        return std::nullopt;
      }
      const auto take_via_cap = [&](const Point<int>& point) -> double {
        auto* site = sites.find(pointKey(point));
        if (site == nullptr || site->low > site->high) {
          return 0.0;
        }
        const auto cap = measureViaStack(point, site->low, site->high, net);
        *site = {};
        return cap;
      };
      FastStaRcMoments moments;
      double cap = load.pin_cap_pf;
      if (_technology) {
        if (auto* site = sites.find(pointKey(driver))) {
          site->attachPin(driver_layers, *_technology);
        }
        if (auto* site = sites.find(pointKey(target))) {
          site->attachPin(load.access_geom.pin_layers, *_technology);
        }
        (void) take_via_cap(driver);
        cap += take_via_cap(target);
      }
      for (const auto& leg : *legs | std::views::reverse) {
        if (_technology) {
          cap += take_via_cap(leg.end);
        }
        if (pi) {
          prependLeg(moments, leg, cap);
        }
        net.elmore_ns.front() += leg.resistance_ohm * (cap + leg.cap_pf * 0.5) * icts::kOhmPfToNs;
        cap += leg.cap_pf;
      }
      if (!finishPi(pi, moments, net.timing_load_pf)) {
        return std::nullopt;
      }
      return net;
    };
    const auto& active_router = singleLoadRouter(load);
    auto route = measure_leg(active_router, driver_pi);
    if (route && !_macro_access_router && _pin_access && load.kind == LoadKind::kSinkMacro) {
      const auto pin_edge = _pin_access->projectOutside(target);
      const bool buried = !_pin_access->containsWire(pin_edge) && active_router.containsWire(pin_edge);
      if (buried) {
        FastStaPiModel access_pi;
        if (auto access = measure_leg(*_pin_access, driver_pi ? &access_pi : nullptr)) {
          if (driver_pi) {
            *driver_pi = access_pi;
          }
          return project(std::move(access));
        }
      }
    }
    return project(std::move(route));
  }
  // Terminal ordering and capacitance determine the initial tree. The two
  // obstruction models independently project and route that same topology.
  const auto topology = buildTopology(driver, loads);
  auto route = measureOn(_router, topology, driver, loads, driver_layers, driver_pi);
  if (!route || !_pin_access || loads.empty()) {
    return project(std::move(route));
  }
  const bool has_macro = std::ranges::any_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kSinkMacro; });
  const bool all_flip_flops = std::ranges::all_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kSinkFF; });
  if (!has_macro && !all_flip_flops) {
    return project(std::move(route));
  }
  // Price the base-pair detour for shared terminal leaves when it carries more load.
  FastStaPiModel access_pi;
  auto access = measureOn(*_pin_access, topology, driver, loads, driver_layers, driver_pi ? &access_pi : nullptr);
  if (access && std::max(access->physical_load_pf, access->timing_load_pf) > std::max(route->physical_load_pf, route->timing_load_pf)) {
    if (driver_pi) {
      *driver_pi = access_pi;
    }
    return project(std::move(access));
  }
  return project(std::move(route));
}

auto RouteEstimator::pinAccessCrossingUm(const Point<int>& from, const Point<int>& to) const -> double
{
  if (!_pin_access_crossings) {
    return 0.0;
  }
  return _pin_access_crossings->interiorLengthDbu(_pin_access->projectOutside(from), _pin_access->projectOutside(to)) / _rc.dbu_per_um;
}

auto RouteEstimator::trunkPinAccessCrossingUm(const Point<int>& from, std::span<const ClockLoad> loads) const -> double
{
  if (!_pin_access_crossings) {
    return 0.0;
  }
  double sum = 0.0;
  for (const auto& load : loads) {
    if (load.kind == LoadKind::kBuiltBuffer || load.kind == LoadKind::kExistingClockBranch) {
      sum += pinAccessCrossingUm(from, load.access_geom.point);
    }
  }
  return sum;
}

auto RouteEstimator::pinAccessDetourLowerBound(const Point<int>& from, const Point<int>& to) const -> double
{
  if (!_pin_access) {
    return 0.0;
  }
  return std::max(_pin_access_horizontal->crossing(from, to).detour_dbu, _pin_access_vertical->crossing(from, to).detour_dbu);
}

auto RouteEstimator::blocksPinAccessMove(const Point<int>& from, const Point<int>& to) const -> bool
{
  return _pin_access && (pinAccessDetourLowerBound(from, to) > 0.0 || (_pin_access->containsWire(to) && !_pin_access->containsWire(from)));
}

auto RouteEstimator::blocksTrunkAccessMove(const Point<int>& from, const Point<int>& to) const -> bool
{
  // The capacity-aware map keeps horizontal, vertical, and via obstacles
  // separate. The pin-access map can close a corridor that still has
  // an orthogonal route on an upper plane.
  return detourLowerBound(from, to) > 0.0 || (_router.contains(to) && !_router.contains(from));
}

auto RouteEstimator::trunkAccessTarget(const Point<int>& from, const Point<int>& to) const -> Point<int>
{
  if (!blocksTrunkAccessMove(from, to)) {
    return to;
  }
  const Point<int> horizontal{to.get_x(), from.get_y()};
  const Point<int> vertical{from.get_x(), to.get_y()};
  const bool horizontal_clear = !blocksTrunkAccessMove(from, horizontal);
  const bool vertical_clear = !blocksTrunkAccessMove(from, vertical);
  if (horizontal_clear && (!vertical_clear || ManhattanDbu(from, horizontal) >= ManhattanDbu(from, vertical))) {
    return horizontal;
  }
  return vertical_clear ? vertical : from;
}

auto RouteEstimator::requiresPinAccessDetour(const Point<int>& from, const Point<int>& target) const -> bool
{
  const auto to = _pin_access->projectOutside(target);
  if (_pin_access->plainConnection(from, to, false, false)) {
    return false;
  }
  if (pinAccessDetourLowerBound(from, to) > 0.0) {
    return true;
  }
  const auto points = _pin_access->route(from, to, false, false);
  if (points.size() <= 2U) {
    return true;
  }
  const auto distance = std::inner_product(points.begin(), std::prev(points.end()), std::next(points.begin()), 0.0, std::plus<>{}, ManhattanDbu);
  return distance > ManhattanDbu(from, to);
}

auto RouteEstimator::pinAccessDetours(const Point<int>& driver, std::span<const ClockLoad> loads, PinAccessLoads scope) const -> std::size_t
{
  if (!_pin_access || loads.empty() || (loads.size() == 1U && loads.front().kind != LoadKind::kBuiltBuffer)) {
    return 0U;
  }
  const auto from = _pin_access->projectOutside(driver);
  return static_cast<std::size_t>(std::ranges::count_if(loads, [&](const auto& load) -> bool {
    const bool fixed_sink = load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
    const bool selected = scope == PinAccessLoads::kAll || (scope == PinAccessLoads::kFixedSinks && fixed_sink)
                          || (scope == PinAccessLoads::kBuiltBuffers && load.kind == LoadKind::kBuiltBuffer);
    return selected && requiresPinAccessDetour(from, load.access_geom.point);
  }));
}

auto RouteEstimator::hasPinAccessDetour(const Point<int>& driver, std::span<const ClockLoad> loads) const -> bool
{
  if (_pin_access == nullptr || loads.size() <= 1U) {
    return false;
  }
  const auto from = _pin_access->projectOutside(driver);
  return std::ranges::any_of(loads, [&](const auto& load) -> bool {
    return (load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro) && requiresPinAccessDetour(from, load.access_geom.point);
  });
}

auto RouteEstimator::measureOn(const ClockRouteObstacles& router, const RouteTopology& topology, const Point<int>& driver, std::span<const ClockLoad> loads,
                               const std::optional<std::vector<int32_t>>& driver_layers, FastStaPiModel* driver_pi) const -> std::optional<NetParasitics>
{
  NetParasitics net{.physical_load_pf = topology.pin_cap_pf, .timing_load_pf = topology.pin_cap_pf, .elmore_ns = std::vector<double>(loads.size())};
  if (!topology.tree) {
    if (driver_pi) {
      *driver_pi = {.near_cap_pf = net.timing_load_pf};
    }
    return net;
  }

  const auto& tree = *topology.tree;
  const auto& nodes = tree.get_nodes();
  const auto& edges = tree.get_edges();
  struct RouteScratch
  {
    std::vector<Point<int>> coordinates;
    std::vector<double> subtree_cap;
    std::vector<double> delay;
    std::vector<WireLegs> legs;
    std::vector<std::size_t> order;
    ViaSites sites;
  };
  thread_local RouteScratch scratch;
  auto& [coordinates, subtree_cap, delay, legs, order, sites] = scratch;
  coordinates.clear();
  subtree_cap.clear();
  coordinates.reserve(nodes.size());
  subtree_cap.reserve(nodes.size());
  for (const auto& node : nodes) {
    coordinates.push_back(node.is_terminal ? node.location : router.projectOutside(node.location));
    subtree_cap.push_back(node.pin_cap);
  }
  sites.clear();
  legs.resize(edges.size());
  order.assign(1U, tree.get_root());
  for (std::size_t index = 0U; index < order.size(); ++index) {
    const auto parent = order[index];
    for (const auto edge_id : nodes[parent].child_edge_ids) {
      const auto child = edges[edge_id].target_node_id;
      auto segments = wireLegs(coordinates[parent], coordinates[child], _leg_rc, router, nodes[parent].is_terminal, nodes[child].is_terminal, net,
                               _occupancy.get(), _technology.get(), sites);
      if (!segments) {
        return std::nullopt;
      }
      legs[edge_id] = std::move(*segments);
      order.push_back(child);
    }
  }

  const auto attach_pin = [&](const Point<int>& point, const std::optional<std::vector<int32_t>>& layers) -> void {
    if (auto* site = sites.find(pointKey(point))) {
      site->attachPin(layers, *_technology);
    }
  };
  const auto take_via_cap = [&](const Point<int>& point) -> double {
    auto* site = sites.find(pointKey(point));
    if (site == nullptr || site->low > site->high) {
      return 0.0;
    }
    const double cap = measureViaStack(point, site->low, site->high, net);
    *site = {};
    return cap;
  };
  if (_technology) {
    attach_pin(driver, driver_layers);
    for (const auto& load : loads) {
      attach_pin(load.access_geom.point, load.access_geom.pin_layers);
    }
    for (const auto id : order) {
      subtree_cap[id] += take_via_cap(coordinates[id]);
    }
  }
  std::vector<FastStaRcMoments> moments(driver_pi ? nodes.size() : 0U);
  delay.assign(nodes.size(), 0.0);
  for (std::size_t index = order.size(); index > 1U; --index) {
    const auto child = order[index - 1U];
    const auto edge = nodes[child].parent_edge_id;
    auto cap = subtree_cap[child];
    for (const auto& leg : legs[edge] | std::views::reverse) {
      if (_technology) {
        cap += take_via_cap(leg.end);
      }
      if (driver_pi) {
        prependLeg(moments[child], leg, cap);
      }
      delay[child] += leg.resistance_ohm * (cap + leg.cap_pf * 0.5) * icts::kOhmPfToNs;
      cap += leg.cap_pf;
    }
    const auto parent = edges[edge].source_node_id;
    subtree_cap[parent] += cap;
    if (driver_pi) {
      moments[parent].merge(moments[child], 0.0);
    }
  }
  if (driver_pi && !finishPi(driver_pi, moments[tree.get_root()], net.timing_load_pf)) {
    return std::nullopt;
  }
  for (const auto child : std::span<const std::size_t>(order).subspan(1U)) {
    delay[child] += delay[edges[nodes[child].parent_edge_id].source_node_id];
  }
  for (std::size_t index = 0U; index < topology.load_nodes.size(); ++index) {
    net.elmore_ns[index] = delay[topology.load_nodes[index]];
  }
  return net;
}

auto RouteEstimator::singleLoadRouter(const ClockLoad& load) const -> const ClockRouteObstacles&
{
  return _macro_access_router && load.kind == LoadKind::kSinkMacro ? *_macro_access_router : _router;
}

auto RouteEstimator::buildPath(const Point<int>& from, const ClockLoad& load, PathMode mode) const -> std::vector<Point<int>>
{
  const auto& router = singleLoadRouter(load);
  const auto route = router.route(from, load.access_geom.point, true, true);
  std::vector<Point<int>> path;
  path.reserve(route.size());
  for (const auto& end : route) {
    if (!path.empty()) {
      const auto& start = path.back();
      if (start == end) {
        continue;
      }
      const bool keep_clear_diagonal = mode == PathMode::kClearDiagonal && !intersectsObstructions(Rect<int>{start, end});
      if (start.get_x() != end.get_x() && start.get_y() != end.get_y() && !keep_clear_diagonal) {
        // Expand an obstructed or requested diagonal into a routed orthogonal bend.
        const Point<int> horizontal{end.get_x(), start.get_y()};
        const Point<int> vertical{start.get_x(), end.get_y()};
        const auto& first = mode == PathMode::kVerticalFirst ? vertical : horizontal;
        const auto& second = mode == PathMode::kVerticalFirst ? horizontal : vertical;
        if (router.direct(start, first) && router.direct(first, end)) {
          path.push_back(first);
        } else if (router.direct(start, second) && router.direct(second, end)) {
          path.push_back(second);
        } else {
          return {};
        }
      }
    }
    path.push_back(end);
  }
  return path;
}

auto RouteEstimator::path(const Point<int>& from, const ClockLoad& load) const -> std::vector<Point<int>>
{
  return buildPath(from, load, PathMode::kHorizontalFirst);
}

auto RouteEstimator::repeaterPath(const Point<int>& from, const ClockLoad& load) const -> std::vector<Point<int>>
{
  return buildPath(from, load, PathMode::kClearDiagonal);
}

auto RouteEstimator::alternatePath(const Point<int>& from, const ClockLoad& load) const -> std::vector<Point<int>>
{
  return buildPath(from, load, PathMode::kVerticalFirst);
}

auto RouteEstimator::detourLowerBound(const Point<int>& from, const Point<int>& to) const -> double
{
  return std::max(_horizontal.crossing(from, to).detour_dbu, _vertical.crossing(from, to).detour_dbu);
}

auto RouteEstimator::distance(const Point<int>& from, const Point<int>& to) const -> double
{
  return ManhattanDbu(from, to) + detourLowerBound(from, to);
}

auto RouteEstimator::intersectsObstructions(const Rect<int>& bounds) const -> bool
{
  return _horizontal.intersects(bounds.get_lower_left(), bounds.get_upper_right()) || _vertical.intersects(bounds.get_lower_left(), bounds.get_upper_right());
}

auto RouteEstimator::outsideObstructions(const Point<int>& point) const -> bool
{
  return !_router.contains(point);
}

auto RouteEstimator::minimumRoutePitchDbu() const -> double
{
  double pitch = std::numeric_limits<double>::infinity();
  if (_technology != nullptr) {
    const std::array layers{_technology->horizontal_layer, _technology->vertical_layer};
    for (const auto layer : layers) {
      for (const auto& track : _technology->layers[layer].tracks) {
        if (track.pitch_dbu > 0) {
          pitch = std::min(pitch, static_cast<double>(track.pitch_dbu));
        }
      }
    }
  }
  // The obstruction router also supports designs with only a DBU grid.
  return std::isfinite(pitch) ? pitch : 1.0;
}

auto RouteEstimator::minFullTrackCapPerUm() const -> double
{
  return std::ranges::min(_full_track_cap_rates);
}

auto RouteEstimator::wireCapFloors() const -> std::array<double, 2>
{
  const auto floor = [&](const ClockRouteSegmentRc& leg) -> std::array<double, 2> {
    if (_occupancy && leg.coupling_layer) {
      const auto& layer = *leg.coupling_layer;
      const auto ground = leg.metal_width_um * layer.area_capacitance_pf_per_um2 + 2.0 * layer.edge_capacitance_pf_per_um;
      return {ground, ground};
    }
    return {leg.capacitance_per_um_pf, leg.timing_capacitance_per_um_pf};
  };
  const auto h = floor(_leg_rc.front());
  const auto v = floor(_leg_rc.back());
  return {std::min(h[0], v[0]), std::min(h[1], v[1])};
}

auto RouteEstimator::minTimingCapPerUm() const -> double
{
  return wireCapFloors()[1];
}

auto RouteEstimator::minWireCapPerUm() const -> double
{
  return std::ranges::max(wireCapFloors());
}

auto RouteEstimator::fullTrackExtensionCapPf(double distance_dbu) const -> double
{
  return _rc.dbu_per_um > 0.0 ? distance_dbu / _rc.dbu_per_um * std::ranges::max(_full_track_cap_rates) : 0.0;
}

auto RouteEstimator::promotedTrackExtensionCapPf(double distance_dbu) const -> double
{
  return _rc.dbu_per_um > 0.0 ? distance_dbu / _rc.dbu_per_um * std::max(std::ranges::max(_promoted_track_cap_rates), std::ranges::max(_full_track_cap_rates))
                              : 0.0;
}

auto RouteEstimator::projectedDriverLoadPf(const NetParasitics& route, double cap_limit_pf, bool trunk, bool leaf, bool independent_route) -> double
{
  if (trunk) {
    return projectedDetailedLoadPf(route, cap_limit_pf, independent_route);
  }
  return leaf ? projectedLeafLoadPf(route, cap_limit_pf, independent_route) : route.fullTrackLoadPf();
}

auto RouteEstimator::projectedDetailedLoadPf(const NetParasitics& route, double cap_limit_pf, bool independent_route) -> double
{
  const double full_track = route.fullTrackLoadPf();
  if (!(cap_limit_pf > 0.0) || !std::isfinite(cap_limit_pf)) {
    return full_track;
  }
  // A long unbranched run uses the part of a two-leg wire budget that
  // would normally remain available for a turn or an alternate track.
  // Branch reach competes with pin load for the same capacitance budget.
  // Preserve the repeater model for a single corridor.
  const double receiver_budget = independent_route ? route.receiver_cap_pf : 0.0;
  const double preferred_run = (2.0 * route.preferred_run_cap_pf + receiver_budget) / cap_limit_pf - 1.0;
  const double wire_budget = cap_limit_pf - route.receiver_cap_pf;
  const double detour_exposure = wire_budget > 0.0 ? 2.0 * route.preferred_wire_cap_pf / wire_budget - 1.0 : 0.0;
  const double long_run = std::clamp(std::max(preferred_run, detour_exposure), 0.0, 1.0);
  const double promotion = std::max(route.exterior_route_reserve_pf, long_run * route.detailed_route_reserve_pf);
  const auto projected = full_track + route.macro_escape_reserve_pf + promotion;
  const auto trunk = independent_route ? std::max(projected, route.promoted_exterior_load_pf) + route.competing_access_reserve_pf : projected;
  return trunk + route.dense_drop_reserve_pf;
}

auto RouteEstimator::detailedTrunkReservePf(double longest_span_dbu, std::size_t receiver_drops) const -> double
{
  const double span_um = _rc.dbu_per_um > 0.0 ? longest_span_dbu / _rc.dbu_per_um : 0.0;
  return span_um * _upper_plane_cap_delta_per_um + receiver_drops * _receiver_drop_cap_pf;
}

auto RouteEstimator::projectedLeafLoadPf(const NetParasitics& route, double cap_limit_pf, bool independent_route) -> double
{
  const double local = std::max(route.physical_load_pf, route.timing_load_pf) + route.terminal_detour_reserve_pf;
  if (!independent_route || route.terminal_escape_cap_pf == 0.0 || cap_limit_pf <= route.receiver_cap_pf) {
    return local;
  }
  const double wire_budget = cap_limit_pf - route.receiver_cap_pf;
  const double exposure = std::clamp(2.0 * route.terminal_escape_cap_pf / wire_budget - 1.0, 0.0, 1.0);
  return std::max(local, route.fullTrackLoadPf() + exposure * route.terminal_escape_cap_pf);
}

auto RouteEstimator::escapeAnchor(const Point<int>& anchor, std::span<const ClockLoad> loads) const -> std::optional<Point<int>>
{
  const auto escaped = _router.projectOutside(anchor);
  if (escaped != anchor) {
    return escaped;
  }
  const auto blocked
      = std::ranges::find_if(loads, [&](const auto& load) -> bool { return !_router.plainConnection(anchor, load.access_geom.point, true, true); });
  if (blocked == loads.end()) {
    return std::nullopt;
  }
  const auto route = path(anchor, *blocked);
  for (std::size_t index = 1U; index + 1U < route.size(); ++index) {
    const auto& bend = route[index];
    if (bend.get_x() != anchor.get_x() && bend.get_y() != anchor.get_y()) {
      return bend;
    }
  }
  return route.size() > 2U ? std::optional{route[1]} : std::nullopt;
}

auto RouteEstimator::detourEscapeAnchors(const Point<int>& driver, std::span<const ClockLoad> loads) const -> std::vector<Point<int>>
{
  if (loads.size() != 1U) {
    return {};
  }
  const auto& load = loads.front();
  const auto& target = load.access_geom.point;
  const auto& router = singleLoadRouter(load);
  const auto goal = router.projectOutside(target);
  if (!router.contains(driver) && router.direct(driver, goal)) {
    return {};
  }
  std::vector<Point<int>> candidates;
  const auto append_unique = [&](const Point<int>& point) -> void {
    if (point != driver && point != target && std::ranges::find(candidates, point) == candidates.end()) {
      candidates.push_back(point);
    }
  };
  if (router.contains(driver)) {
    append_unique(router.projectOutside(driver));
  }
  for (const auto mode : {PathMode::kHorizontalFirst, PathMode::kVerticalFirst}) {
    const auto route = buildPath(driver, load, mode);
    if (route.size() <= 2U) {
      continue;
    }
    if (route.size() == 3U && ManhattanDbu(driver, route[1]) + ManhattanDbu(route[1], target) == ManhattanDbu(driver, target)) {
      continue;
    }
    for (std::size_t index = 1U; index + 1U < route.size(); ++index) {
      append_unique(route[index]);
    }
  }
  for (const auto& corner : router.escapeCorners(driver, goal)) {
    append_unique(corner);
  }
  return candidates;
}

}  // namespace icts
