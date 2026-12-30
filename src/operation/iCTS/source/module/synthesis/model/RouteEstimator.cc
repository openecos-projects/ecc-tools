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
auto finishPi(FastStaPiModel* pi, FastStaRcMoments moments, double total_pf) -> bool;
auto finishEmptyRouteMeasurement(NetParasitics& net, FastStaPiModel* driver_pi) -> std::optional<NetParasitics>
{
  if (driver_pi != nullptr) {
    *driver_pi = {.near_cap_pf = net.timing_load_pf};
  }
  return net;
}
auto finishRouteTreeRoot(const auto& tree, const auto& node_via_res, const auto& subtree_cap, auto& delay, FastStaPiModel* driver_pi, auto& moments,
                         NetParasitics& net) -> bool
{
  const auto root = tree.get_root();
  delay[root] += node_via_res[root] * subtree_cap[root] * icts::kOhmPfToNs;
  if (driver_pi != nullptr && node_via_res[root] > 0.0) {
    FastStaRcMoments root_shifted;
    root_shifted.merge(moments[root], node_via_res[root]);
    moments[root] = root_shifted;
  }
  return driver_pi == nullptr || finishPi(driver_pi, moments[root], net.timing_load_pf);
}
}  // namespace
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
    const auto coupling = MeasureClockWireCoupling(layer, rho, area, perimeter);
    physical_cap = area * layer.area_capacitance_pf_per_um2 + perimeter * layer.edge_capacitance_pf_per_um + coupling.physicalPf();
    timing_cap = physical_cap + coupling.coplanar_pf;
  }
  net.wirelength_um += length;
  net.physical_load_pf += physical_cap;
  net.timing_load_pf += timing_cap;
  return {length * rc.resistance_per_um_ohm, timing_cap, end};
}
auto prependLeg(FastStaRcMoments& subtree, const WireLeg& leg, double downstream_pf) -> void
{
  subtree.y1 = downstream_pf + leg.cap_pf * 0.5;
  FastStaRcMoments parent{.y1 = leg.cap_pf * 0.5};
  parent.merge(subtree, leg.resistance_ohm);
  subtree = parent;
}
auto finishPi(FastStaPiModel* pi, FastStaRcMoments moments, double total_pf) -> bool
{
  if (pi == nullptr) {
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
      _has_track_promotion = true;
      break;
    }
  }
}
struct RouteEstimator::RouteTopology
{
  std::optional<FLUTERouter::ClockSteinerTreeType> tree;
  std::vector<std::size_t> load_nodes;
  std::vector<bool> macro_nodes;
  double pin_cap_pf = 0.0;
};
auto RouteEstimator::propagateRouteDelays(const RouteTopology& topology, const std::vector<std::size_t>& order, std::vector<double>& delay) -> void
{
  if (!topology.tree.has_value()) {
    return;
  }
  const auto& nodes = topology.tree->get_nodes();
  const auto& edges = topology.tree->get_edges();
  for (const auto child : std::span<const std::size_t>(order).subspan(1U)) {
    delay[child] += delay[edges[nodes[child].parent_edge_id].source_node_id];
  }
}
auto RouteEstimator::finalizeRouteMeasurement(const RouteTopology& topology, const std::vector<double>& delay, NetParasitics& net) -> void
{
  for (std::size_t index = 0U; index < topology.load_nodes.size(); ++index) {
    net.elmore_ns[index] = delay[topology.load_nodes[index]];
  }
}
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
    topology.macro_nodes.assign(topology.tree->node_count(), false);
    for (std::size_t index = 0U; index < loads.size(); ++index) {
      const auto node = topology.load_nodes.at(index);
      if (node < topology.macro_nodes.size()) {
        topology.macro_nodes.at(node) = topology.macro_nodes.at(node) || loads[index].kind == LoadKind::kSinkMacro;
      }
    }
  }
  return topology;
}
auto RouteEstimator::measureRouteLeg(const Point<int>& driver, const ClockLoad& load, const std::optional<std::vector<int32_t>>& driver_layers,
                                     const ClockRouteObstacles& router, FastStaPiModel* pi) const -> std::optional<NetParasitics>
{
  const auto& target = load.access_geom.point;
  NetParasitics net{.physical_load_pf = load.pin_cap_pf, .timing_load_pf = load.pin_cap_pf, .elmore_ns = {0.0}};
  if (driver == target) {
    if (pi != nullptr) {
      *pi = {.near_cap_pf = net.timing_load_pf};
    }
    return net;
  }
  thread_local ViaSites sites;
  sites.clear();
  const auto legs = wireLegs(driver, target, _leg_rc, router, true, true, net, _occupancy.get(), _technology.get(), sites);
  if (!legs) {
    return std::nullopt;
  }
  const auto take_via = [&](const Point<int>& point) -> std::pair<double, double> {
    auto* site = sites.find(pointKey(point));
    if (site == nullptr || site->low > site->high) {
      return {0.0, 0.0};
    }
    double resistance = 0.0;
    const auto cap = measureViaStack(point, site->low, site->high, net, &resistance);
    *site = {};
    return {cap, resistance};
  };
  FastStaRcMoments moments;
  double cap = load.pin_cap_pf;
  if (_technology != nullptr) {
    auto* driver_site = sites.find(pointKey(driver));
    if (driver_site != nullptr) {
      driver_site->attachPin(driver_layers, *_technology);
    }
    auto* target_site = sites.find(pointKey(target));
    if (target_site != nullptr) {
      target_site->attachPin(load.access_geom.pin_layers, *_technology);
    }
    const auto [target_via_cap, target_via_resistance] = take_via(target);
    cap += target_via_cap;
    net.elmore_ns.front() += target_via_resistance * cap * icts::kOhmPfToNs;
  }
  for (const auto& leg : *legs | std::views::reverse) {
    if (_technology != nullptr) {
      const auto [via_cap, via_resistance] = take_via(leg.end);
      cap += via_cap;
      net.elmore_ns.front() += via_resistance * cap * icts::kOhmPfToNs;
      if (via_resistance > 0.0) {
        FastStaRcMoments via_shifted;
        via_shifted.merge(moments, via_resistance);
        moments = via_shifted;
      }
    }
    if (pi != nullptr) {
      prependLeg(moments, leg, cap);
    }
    net.elmore_ns.front() += leg.resistance_ohm * (cap + leg.cap_pf * 0.5) * icts::kOhmPfToNs;
    cap += leg.cap_pf;
  }
  if (_technology != nullptr) {
    const auto [driver_via_cap, driver_via_resistance] = take_via(driver);
    cap += driver_via_cap;
    net.elmore_ns.front() += driver_via_resistance * cap * icts::kOhmPfToNs;
    if (driver_via_resistance > 0.0) {
      FastStaRcMoments via_shifted;
      via_shifted.merge(moments, driver_via_resistance);
      moments = via_shifted;
    }
  }
  if (!finishPi(pi, moments, net.timing_load_pf)) {
    return std::nullopt;
  }
  return net;
}

auto RouteEstimator::measureSingleLoad(const Point<int>& driver, const ClockLoad& load, const std::optional<std::vector<int32_t>>& driver_layers,
                                       FastStaPiModel* driver_pi) const -> std::optional<NetParasitics>
{
  const auto& target = load.access_geom.point;
  const auto& active_router = singleLoadRouter(load);
  auto route = measureRouteLeg(driver, load, driver_layers, active_router, driver_pi);
  if (route && !_macro_access_router && _pin_access && load.kind == LoadKind::kSinkMacro) {
    const auto pin_edge = _pin_access->projectOutside(target);
    if (!_pin_access->containsWire(pin_edge) && active_router.containsWire(pin_edge)) {
      FastStaPiModel access_pi;
      auto access = measureRouteLeg(driver, load, driver_layers, *_pin_access, driver_pi != nullptr ? &access_pi : nullptr);
      if (access) {
        if (driver_pi != nullptr) {
          *driver_pi = access_pi;
        }
        return access;
      }
    }
  }
  return route;
}
auto RouteEstimator::measure(const Point<int>& driver, std::span<const ClockLoad> loads, const std::optional<std::vector<int32_t>>& driver_layers,
                             FastStaPiModel* driver_pi) const -> std::optional<NetParasitics>
{
  if (loads.size() == 1U) {
    return measureSingleLoad(driver, loads.front(), driver_layers, driver_pi);
  }
  const auto topology = buildTopology(driver, loads);
  auto route = measureOn(_router, topology, driver, loads, driver_layers, driver_pi);
  if (!route || !_pin_access || loads.empty()) {
    return route;
  }
  const bool has_macro = std::ranges::any_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kSinkMacro; });
  const bool all_flip_flops = std::ranges::all_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kSinkFF; });
  if (!has_macro && !all_flip_flops) {
    return route;
  }
  FastStaPiModel access_pi;
  auto access = measureOn(*_pin_access, topology, driver, loads, driver_layers, (driver_pi != nullptr) ? &access_pi : nullptr);
  if (access && std::max(access->physical_load_pf, access->timing_load_pf) > std::max(route->physical_load_pf, route->timing_load_pf)) {
    if (driver_pi != nullptr) {
      *driver_pi = access_pi;
    }
    return access;
  }
  return route;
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
    return finishEmptyRouteMeasurement(net, driver_pi);
  }
  const auto& tree = *topology.tree;
  const auto& nodes = tree.get_nodes();
  const auto& edges = tree.get_edges();
  const auto macro_router = [&](std::size_t node_id) -> const ClockRouteObstacles* {
    return &router == &_router && _macro_access_router && node_id < topology.macro_nodes.size() && topology.macro_nodes.at(node_id) ? _macro_access_router.get()
                                                                                                                                    : &router;
  };
  struct RouteScratch
  {
    std::vector<Point<int>> coordinates;
    std::vector<double> subtree_cap;
    std::vector<double> delay;
    std::vector<double> node_via_res;
    std::vector<WireLegs> legs;
    std::vector<std::size_t> order;
    ViaSites sites;
  };
  thread_local RouteScratch scratch;
  auto& [coordinates, subtree_cap, delay, node_via_res, legs, order, sites] = scratch;
  coordinates.clear(), subtree_cap.clear();
  coordinates.reserve(nodes.size()), subtree_cap.reserve(nodes.size());
  node_via_res.clear(), node_via_res.resize(nodes.size(), 0.0);
  for (const auto& node : nodes) {
    coordinates.push_back(node.is_terminal ? node.location : router.projectOutside(node.location));
    subtree_cap.push_back(node.pin_cap);
  }
  sites.clear(), legs.resize(edges.size()), order.assign(1U, tree.get_root());
  for (std::size_t index = 0U; index < order.size(); ++index) {
    const auto parent = order[index];
    for (const auto edge_id : nodes[parent].child_edge_ids) {
      const auto child = edges[edge_id].target_node_id;
      const auto* edge_router
          = macro_router(parent) == _macro_access_router.get() || macro_router(child) == _macro_access_router.get() ? _macro_access_router.get() : &router;
      auto segments = wireLegs(coordinates[parent], coordinates[child], _leg_rc, *edge_router, nodes[parent].is_terminal, nodes[child].is_terminal, net,
                               _occupancy.get(), _technology.get(), sites);
      if (!segments)
        return std::nullopt;
      legs[edge_id] = std::move(*segments);
      order.push_back(child);
    }
  }
  const auto attach_pin = [&](const Point<int>& point, const std::optional<std::vector<int32_t>>& layers) -> void {
    if (auto* site = sites.find(pointKey(point))) {
      site->attachPin(layers, *_technology);
    }
  };
  const auto take_via = [&](const Point<int>& point) -> std::pair<double, double> {
    auto* site = sites.find(pointKey(point));
    if (site == nullptr || site->low > site->high) {
      return {0.0, 0.0};
    }
    double resistance = 0.0;
    const double cap = measureViaStack(point, site->low, site->high, net, &resistance);
    *site = {};
    return {cap, resistance};
  };
  if (_technology) {
    attach_pin(driver, driver_layers);
    for (const auto& load : loads) {
      attach_pin(load.access_geom.point, load.access_geom.pin_layers);
    }
    for (const auto id : order) {
      const auto [via_cap, via_res] = take_via(coordinates[id]);
      subtree_cap[id] += via_cap;
      node_via_res[id] = via_res;
    }
  }
  std::vector<FastStaRcMoments> moments(driver_pi != nullptr ? nodes.size() : 0U);
  delay.assign(nodes.size(), 0.0);
  for (std::size_t index = order.size(); index > 1U; --index) {
    const auto child = order[index - 1U];
    const auto edge = nodes[child].parent_edge_id;
    auto cap = subtree_cap[child];
    delay[child] += node_via_res[child] * cap * icts::kOhmPfToNs;
    if (driver_pi != nullptr && node_via_res[child] > 0.0) {
      FastStaRcMoments via_shifted;
      via_shifted.merge(moments[child], node_via_res[child]);
      moments[child] = via_shifted;
    }
    for (const auto& leg : legs[edge] | std::views::reverse) {
      if (_technology) {
        const auto [via_cap, via_res] = take_via(leg.end);
        cap += via_cap;
        delay[child] += via_res * cap * icts::kOhmPfToNs;
        if (driver_pi != nullptr && via_res > 0.0) {
          FastStaRcMoments via_shifted;
          via_shifted.merge(moments[child], via_res);
          moments[child] = via_shifted;
        }
      }
      if (driver_pi != nullptr) {
        prependLeg(moments[child], leg, cap);
      }
      delay[child] += leg.resistance_ohm * (cap + leg.cap_pf * 0.5) * icts::kOhmPfToNs;
      cap += leg.cap_pf;
    }
    subtree_cap[child] = cap;
    const auto parent = edges[edge].source_node_id;
    subtree_cap[parent] += subtree_cap[child];
    if (driver_pi != nullptr) {
      moments[parent].merge(moments[child], 0.0);
    }
  }
  if (!finishRouteTreeRoot(tree, node_via_res, subtree_cap, delay, driver_pi, moments, net)) {
    return std::nullopt;
  }
  propagateRouteDelays(topology, order, delay);
  finalizeRouteMeasurement(topology, delay, net);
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
  return std::isfinite(pitch) ? pitch : 1.0;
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
auto RouteEstimator::extensionCapPf(double distance_dbu) const -> double
{
  return _rc.dbu_per_um > 0.0 ? distance_dbu / _rc.dbu_per_um * std::max(_rc.capacitance_per_um_pf, _rc.timing_capacitance_per_um_pf) : 0.0;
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
