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
#include <boost/polygon/polygon.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FLUTERouter.hh"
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

auto flute(const ClockRoutingTerminal& driver, const std::vector<ClockRoutingTerminal>& loads) -> FLUTERouter::ClockSteinerTreeType
{
  // SALT lazily initializes process-wide FLUTE lookup tables.
  static std::mutex flute_mutex;
  const std::scoped_lock lock(flute_mutex);
  return FLUTERouter::buildTree(driver, loads);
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

using ViaSites = std::unordered_map<std::uint64_t, ViaSite>;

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
    const auto coupling = spatialCoupling(layer, rho, area, perimeter, net);
    physical_cap = area * layer.area_capacitance_pf_per_um2 + perimeter * layer.edge_capacitance_pf_per_um + coupling.physicalPf();
    timing_cap = physical_cap + coupling.coplanar_pf;
  }
  net.wirelength_um += length;
  net.physical_load_pf += physical_cap;
  net.timing_load_pf += timing_cap;
  return {length * rc.resistance_per_um_ohm, timing_cap, end};
}

auto wireLegs(const Point<int>& from, const Point<int>& to, const std::array<ClockRouteSegmentRc, 2U>& leg_rc, const ClockRouteObstacles& router, bool from_pin,
              bool to_pin, NetParasitics& net, const ClockWireOccupancyMap* occupancy, const ClockWireTechnology* technology, ViaSites& sites)
    -> std::optional<std::vector<WireLeg>>
{
  const bool direct = router.plainConnection(from, to, from_pin, to_pin);
  const auto path = direct ? std::vector{from, to} : router.route(from, to, from_pin, to_pin);
  if (path.size() < 2U) {
    return std::nullopt;
  }
  std::vector<WireLeg> legs;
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
  if (!pin_access.vertical_blocked.empty() || !pin_access.horizontal_blocked.empty()) {
    _pin_access = std::make_unique<ClockRouteObstacles>(pin_access.vertical_blocked, pin_access.horizontal_blocked);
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
    timing += physical + coupled.coplanar_pf;
  }
  net.timing_load_pf += timing;
  return timing;
}

auto RouteEstimator::measure(const Point<int>& driver, std::span<const ClockLoad> loads, const std::optional<std::vector<int32_t>>& driver_layers) const
    -> std::optional<NetParasitics>
{
  auto route = measureOn(_router, driver, loads, driver_layers);
  if (!route || !_pin_access || loads.empty()) {
    return route;
  }
  const bool has_macro = std::ranges::any_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kSinkMacro; });
  const bool all_flip_flops = std::ranges::all_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kSinkFF; });
  if (!has_macro && !all_flip_flops) {
    return route;
  }
  // Price the base-pair detour to terminal pins when it carries more load.
  // For a dedicated single-macro leaf whose physical pin-access edge is
  // swallowed by a halo-pinched channel in _router, use the physical
  // macro-OBS route instead of wrapping to a distant opposite macro face.
  auto access = measureOn(*_pin_access, driver, loads, driver_layers);
  if (access) {
    bool pin_edge_buried = false;
    if (loads.size() == 1U && has_macro) {
      const auto pin_edge = _pin_access->projectOutside(loads.front().access_geom.point);
      pin_edge_buried = !_pin_access->containsWire(pin_edge) && _router.containsWire(pin_edge);
    }
    if (pin_edge_buried || std::max(access->physical_load_pf, access->timing_load_pf) > std::max(route->physical_load_pf, route->timing_load_pf)) {
      return access;
    }
  }
  return route;
}

auto RouteEstimator::pinAccessDetours(const Point<int>& driver, std::span<const ClockLoad> loads) const -> std::size_t
{
  if (_pin_access == nullptr || loads.size() <= 1U) {
    return 0U;
  }
  // A shared leaf must reach its fixed terminals without a forced reversal
  // on the pin-access pair. A repeater can start a new local branch beyond
  // the obstruction. Trunks still use the available bypass layers.
  return static_cast<std::size_t>(std::ranges::count_if(loads, [&](const auto& load) -> bool {
    if (load.kind != LoadKind::kSinkFF && load.kind != LoadKind::kSinkMacro) {
      return false;
    }
    const auto target = load.access_geom.point;
    const auto from = _pin_access->projectOutside(driver);
    const auto to = _pin_access->projectOutside(target);
    if (_pin_access->plainConnection(from, to, false, false)) {
      return false;
    }
    const auto points = _pin_access->route(from, to, false, false);
    if (points.size() <= 2U) {
      return true;
    }
    const auto distance = std::inner_product(points.begin(), std::prev(points.end()), std::next(points.begin()), 0.0, std::plus<>{}, ManhattanDbu);
    return distance > ManhattanDbu(from, to);
  }));
}

auto RouteEstimator::measureOn(const ClockRouteObstacles& router, const Point<int>& driver, std::span<const ClockLoad> loads,
                               const std::optional<std::vector<int32_t>>& driver_layers) const -> std::optional<NetParasitics>
{
  NetParasitics net;
  std::vector<ClockRoutingTerminal> terminals;
  std::vector<std::size_t> load_nodes;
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
    load_nodes.push_back(id);
    net.physical_load_pf += load.pin_cap_pf;
    net.timing_load_pf += load.pin_cap_pf;
  }
  net.elmore_ns.resize(loads.size());
  if (terminals.empty()) {
    return net;
  }

  const auto tree = flute({{"driver", driver}, 0.0, 0.0}, terminals);
  const auto& nodes = tree.get_nodes();
  const auto& edges = tree.get_edges();
  std::vector<Point<int>> coordinates;
  std::vector<double> subtree_cap;
  for (const auto& node : nodes) {
    coordinates.push_back(node.is_terminal ? node.location : router.projectOutside(node.location));
    subtree_cap.push_back(node.pin_cap);
  }
  ViaSites sites;
  std::vector<std::vector<WireLeg>> legs(edges.size());
  std::vector<std::size_t> order{tree.get_root()};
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
    if (const auto site = sites.find(pointKey(point)); site != sites.end()) {
      site->second.attachPin(layers, *_technology);
    }
  };
  const auto take_via_cap = [&](const Point<int>& point) -> double {
    const auto site = sites.find(pointKey(point));
    if (site == sites.end()) {
      return 0.0;
    }
    const double cap = measureViaStack(point, site->second.low, site->second.high, net);
    sites.erase(site);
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
  std::vector<double> delay(nodes.size());
  for (std::size_t index = order.size(); index > 1U; --index) {
    const auto child = order[index - 1U];
    const auto edge = nodes[child].parent_edge_id;
    auto cap = subtree_cap[child];
    for (const auto& leg : legs[edge] | std::views::reverse) {
      if (_technology) {
        cap += take_via_cap(leg.end);
      }
      delay[child] += leg.resistance_ohm * (cap + leg.cap_pf * 0.5) * icts::kOhmPfToNs;
      cap += leg.cap_pf;
    }
    subtree_cap[edges[edge].source_node_id] += cap;
  }
  for (const auto child : std::span<const std::size_t>(order).subspan(1U)) {
    delay[child] += delay[edges[nodes[child].parent_edge_id].source_node_id];
  }
  for (std::size_t index = 0U; index < load_nodes.size(); ++index) {
    net.elmore_ns[index] = delay[load_nodes[index]];
  }
  return net;
}

auto RouteEstimator::buildPath(const Point<int>& from, const ClockLoad& load, PathMode mode) const -> std::vector<Point<int>>
{
  const auto route = _router.route(from, load.access_geom.point, true, true);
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
        if (_router.direct(start, first) && _router.direct(first, end)) {
          path.push_back(first);
        } else if (_router.direct(start, second) && _router.direct(second, end)) {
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

}  // namespace icts
