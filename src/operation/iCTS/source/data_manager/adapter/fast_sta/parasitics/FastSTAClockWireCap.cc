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
/** @file FastSTAClockWireCap.cc
 *  @brief Local ownership of LEF area/fringe capacitance on the metal union.
 */
#include <algorithm>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <boost/polygon/polygon.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockWire.hh"

namespace icts {
namespace {
namespace bp = boost::polygon;
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using Coordinate = int64_t;
using Point = bg::model::point<Coordinate, 2, bg::cs::cartesian>;
using Box = bg::model::box<Point>;
using IndexValue = std::pair<Box, std::size_t>;
using Index = bgi::rtree<IndexValue, bgi::quadratic<16>>;
using PolygonSet = bp::polygon_90_set_data<Coordinate>;

struct Measure
{
  long double area = 0;
  long double perimeter = 0;
};
struct BoundaryEvent
{
  Coordinate position;
  std::size_t owner;
  int delta;
};

auto box(const ClockWireRect& r) -> Box
{
  return {{r.xmin, r.ymin}, {r.xmax, r.ymax}};
}

auto area(const PolygonSet& geometry) -> long double
{
  std::vector<bp::rectangle_data<Coordinate>> rectangles;
  geometry.get_rectangles(rectangles);
  long double result = 0;
  for (const auto& r : rectangles) {
    result += static_cast<long double>(bp::xh(r) - bp::xl(r)) * (bp::yh(r) - bp::yl(r));
  }
  return result;
}

auto shareBoundary(const Index& index, const std::vector<const ClockWireMetal*>& pieces, const ClockWireRect& line, bool horizontal,
                   std::vector<Measure>& measures) -> bool
{
  std::vector<IndexValue> touching;
  index.query(bgi::intersects(box(line)), std::back_inserter(touching));
  const auto low = horizontal ? line.xmin : line.ymin;
  const auto high = horizontal ? line.xmax : line.ymax;
  std::vector<BoundaryEvent> events;
  for (const auto& [bounds, id] : touching) {
    const auto& piece = *pieces[id];
    const auto a = std::max(low, horizontal ? piece.rect.xmin : piece.rect.ymin);
    const auto b = std::min(high, horizontal ? piece.rect.xmax : piece.rect.ymax);
    if (a < b) {
      events.push_back({a, piece.edge, 1});
      events.push_back({b, piece.edge, -1});
    }
  }
  std::ranges::sort(events, [](const auto& lhs, const auto& rhs) -> bool {
    return std::tie(lhs.position, lhs.owner, lhs.delta) < std::tie(rhs.position, rhs.owner, rhs.delta);
  });
  std::map<std::size_t, int> owners;
  auto previous = low;
  for (std::size_t i = 0; i < events.size();) {
    const auto position = events[i].position;
    if (position > previous) {
      if (owners.empty())
        return false;
      const auto share = static_cast<long double>(position - previous) / owners.size();
      for (const auto& [owner, count] : owners)
        measures[owner].perimeter += share;
    }
    while (i < events.size() && events[i].position == position) {
      const auto& event = events[i++];
      auto& count = owners[event.owner];
      count += event.delta;
      if (count < 0)
        return false;
      if (count == 0)
        owners.erase(event.owner);
    }
    previous = position;
  }
  return previous == high && owners.empty();
}

template <typename Polygon>
auto shareOutline(const Polygon& polygon, const Index& index, const std::vector<const ClockWireMetal*>& pieces, std::vector<Measure>& measures) -> bool
{
  std::vector<bp::point_data<Coordinate>> points(bp::begin_points(polygon), bp::end_points(polygon));
  for (std::size_t i = 0; i < points.size(); ++i) {
    const auto& a = points[i];
    const auto& b = points[(i + 1) % points.size()];
    if (a == b)
      continue;
    const bool horizontal = bp::y(a) == bp::y(b);
    if (!horizontal && bp::x(a) != bp::x(b))
      return false;
    const ClockWireRect line{std::min(bp::x(a), bp::x(b)), std::min(bp::y(a), bp::y(b)), std::max(bp::x(a), bp::x(b)), std::max(bp::y(a), bp::y(b))};
    if (!shareBoundary(index, pieces, line, horizontal, measures))
      return false;
  }
  return true;
}

auto layerMeasures(const std::vector<const ClockWireMetal*>& pieces, std::vector<Measure>& measures) -> bool
{
  PolygonSet whole;
  std::map<std::size_t, PolygonSet> by_owner;
  std::vector<IndexValue> entries;
  entries.reserve(pieces.size());
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    const auto& r = pieces[i]->rect;
    const bp::rectangle_data<Coordinate> rectangle(r.xmin, r.ymin, r.xmax, r.ymax);
    whole.insert(rectangle);
    by_owner[pieces[i]->edge].insert(rectangle);
    entries.emplace_back(box(r), i);
  }
  bp::property_merge_90<Coordinate, std::size_t> overlay;
  for (auto& [owner, metal] : by_owner) {
    metal.clean();
    overlay.insert(metal, owner);
  }
  std::map<std::set<std::size_t>, PolygonSet> regions;
  overlay.merge(regions);
  for (const auto& [owners, geometry] : regions) {
    if (owners.empty())
      return false;
    const auto share = area(geometry) / owners.size();
    for (const auto owner : owners)
      measures[owner].area += share;
  }
  const Index index(entries.begin(), entries.end());
  std::vector<bp::polygon_90_with_holes_data<Coordinate>> outlines;
  whole.get(outlines);
  for (const auto& polygon : outlines) {
    if (!shareOutline(polygon, index, pieces, measures))
      return false;
    for (auto hole = bp::begin_holes(polygon); hole != bp::end_holes(polygon); ++hole) {
      if (!shareOutline(*hole, index, pieces, measures))
        return false;
    }
  }
  return true;
}
}  // namespace

auto FastStaClockWire::assignMetalCapacitance(const ClockWireTechnology& technology, const std::vector<ClockWireMetal>& metal, FastStaNetParasitic& parasitic,
                                              const ClockWireOccupancyMap* occupancy) -> bool
{
  if (technology.dbu_per_um <= 0)
    return false;
  std::vector<std::vector<const ClockWireMetal*>> layers(technology.layers.size());
  for (const auto& piece : metal) {
    if (piece.layer >= layers.size() || piece.edge >= parasitic.rc_edges.size() || piece.rect.xmin >= piece.rect.xmax || piece.rect.ymin >= piece.rect.ymax)
      return false;
    layers[piece.layer].push_back(&piece);
  }
  const auto scale = 2 * static_cast<long double>(technology.dbu_per_um);
  std::vector<double> lateral_by_edge(parasitic.rc_edges.size(), 0.0);
  std::vector<ClockWireOccupancy> edge_occupancy;
  if (occupancy != nullptr) {
    edge_occupancy.reserve(parasitic.rc_edges.size());
    for (const auto& edge : parasitic.rc_edges) {
      const auto from = parasitic.rc_nodes.at(edge.from).location;
      const auto to = parasitic.rc_nodes.at(edge.to).location;
      edge_occupancy.push_back(occupancy->querySegmentOccupancy(
          {std::min(from.x_dbu, to.x_dbu), std::min(from.y_dbu, to.y_dbu), std::max(from.x_dbu, to.x_dbu), std::max(from.y_dbu, to.y_dbu)}));
    }
  }
  for (std::size_t i = 0; i < layers.size(); ++i) {
    if (layers[i].empty())
      continue;
    std::vector<Measure> measures(parasitic.rc_edges.size());
    if (!layerMeasures(layers[i], measures))
      return false;
    const auto& layer = technology.layers[i];
    const auto coupling_layer = occupancy != nullptr ? DescribeClockWireCoupling(technology, i) : ClockWireCouplingLayer{};
    for (std::size_t edge = 0; edge < measures.size(); ++edge) {
      const auto& measure = measures[edge];
      const auto lateral = static_cast<double>(measure.perimeter * layer.edge_capacitance_pf_per_um / scale);
      const auto cap = static_cast<double>(measure.area * layer.area_capacitance_pf_per_um2 / (scale * scale)) + lateral;
      if (!std::isfinite(cap) || cap < 0 || !std::isfinite(lateral) || lateral < 0)
        return false;
      parasitic.rc_edges[edge].capacitance_pf += cap;
      if (occupancy == nullptr) {
        lateral_by_edge[edge] += lateral;
      } else {
        const auto coupling = MeasureClockWireCoupling(coupling_layer, edge_occupancy[edge], measure.area / (scale * scale), measure.perimeter / scale);
        if (!std::isfinite(coupling.physicalPf()) || coupling.vertical_pf < 0 || coupling.coplanar_pf < 0) {
          return false;
        }
        parasitic.rc_edges[edge].coupling_capacitance_pf += coupling.physicalPf();
        lateral_by_edge[edge] += coupling.coplanar_pf;
      }
    }
  }
  for (std::size_t index = 0; index < parasitic.rc_edges.size(); ++index) {
    auto& edge = parasitic.rc_edges[index];
    edge.ground_capacitance_pf = edge.capacitance_pf;
    if (occupancy != nullptr) {
      edge.capacitance_pf += edge.coupling_capacitance_pf;
      edge.timing_coupling_factor = edge.coupling_capacitance_pf > 0.0 ? lateral_by_edge[index] / edge.coupling_capacitance_pf : 0.0;
    }
    edge.driver_capacitance_pf = edge.capacitance_pf;
    for (const auto id : {edge.from, edge.to}) {
      auto& node = parasitic.rc_nodes.at(id);
      node.editDetails().ground_cap_pf += edge.ground_capacitance_pf / 2;
      node.editDetails().coupling_cap_pf += edge.coupling_capacitance_pf / 2;
      node.wire_cap_pf += edge.capacitance_pf / 2;
      node.driver_wire_cap_pf += edge.capacitance_pf / 2;
      node.lateral_cap_pf += lateral_by_edge[index] / 2;
    }
  }
  return true;
}
}  // namespace icts
