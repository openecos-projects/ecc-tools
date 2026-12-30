// SPDX-License-Identifier: MulanPSL-2.0
#include "lef/detail/AbstractPowerGrid.h"

#include <algorithm>
#include <boost/polygon/polygon.hpp>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <stdexcept>

#include "design/DesignStore.h"

namespace eccdb::lef_export_detail {
namespace {

namespace bp = boost::polygon;
using namespace bp::operators;
using Region = bp::polygon_90_set_data<int64_t>;
using Box = bp::rectangle_data<int64_t>;

Region outline(std::span<const Point> points, bool die = false)
{
  Region region;
  if (points.size() < (die ? 2 : 3)) {
    throw std::invalid_argument("missing abstract LEF outline");
  }
  if (points.size() == 2) {
    region.insert(Box(points[0].x, points[0].y, points[1].x, points[1].y));
    return region;
  }
  std::vector<bp::point_data<int64_t>> vertices;
  auto previous = points.back();
  for (const auto point : points) {
    if (point.x != previous.x && point.y != previous.y) {
      throw std::invalid_argument("abstract LEF requires rectilinear power and die geometry");
    }
    vertices.emplace_back(point.x, point.y);
    previous = point;
  }
  bp::polygon_90_data<int64_t> polygon;
  bp::set_points(polygon, vertices.begin(), vertices.end());
  region.insert(polygon);
  return region;
}

std::vector<Rect> rectangles(const Region& region, bp::orientation_2d orientation = bp::HORIZONTAL)
{
  std::vector<Box> boxes;
  region.get_rectangles(boxes, orientation);
  std::vector<Rect> result;
  result.reserve(boxes.size());
  for (const auto& box : boxes) {
    result.push_back({checkedDbu(bp::xl(box)), checkedDbu(bp::yl(box)), checkedDbu(bp::xh(box)), checkedDbu(bp::yh(box))});
  }
  return result;
}

// Keep each domain independent. An explicitly connected physical terminal
// already defines its interface and takes precedence over inferred stripes.
std::string pinName(const PhysicalDesignService& physical, DesignNetId id, bool single, std::set<std::string>& used)
{
  const auto& nets = physical.design().netlistStorage();
  const auto& net = nets.net(id);
  std::string existing;
  for (const auto term : nets.blockTerms(id)) {
    const auto& pin = nets.blockTerm(term);
    if (pin.use != net.use) {
      continue;
    }
    for (const auto port : nets.blockPins(term)) {
      const auto& geometry = nets.blockPin(port);
      if (hasPlacedGeometry(geometry)) {
        return {};
      }
    }
    if (existing.empty() || pin.name < existing) {
      existing = pin.name;
    }
  }
  if (!existing.empty()) {
    return existing;
  }
  std::string base = net.use == DesignSignalUse::kPower ? "vdd_stripe_generate" : "vss_stripe_generate";
  if (!single) {
    base += '_';
    for (const char c : net.name) {
      const bool alphanumeric = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
      base += alphanumeric ? c : '_';
    }
  }
  auto name = base;
  for (size_t suffix = 1; !used.insert(name).second; ++suffix) {
    name = base + "_" + std::to_string(suffix);
  }
  return name;
}

using Metals = std::map<uint32_t, Region>;

Metals powerMetal(const PhysicalDesignService& physical, DesignNetId net)
{
  const auto& routes = physical.design().routingStorage();
  Metals metal;
  const auto level = [&](TechRoutingLayerId layer) {
    const auto number = physical.routingLevel(layer);
    if (!number) {
      throw std::invalid_argument("abstract LEF supply uses a non-routing layer");
    }
    return *number;
  };
  const auto append = [&](TechRoutingLayerId layer, Rect rect) {
    if (rect.hasArea()) {
      metal[level(layer)].insert(Box(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y));
    }
  };
  routes.forEachNetGeometry(net, {.rectangle = [&](const DesignNetRectangle& shape) { append(shape.layer, shape.rectangle); },
                                  .polygon = [&](const DesignNetPolygon& shape) { metal[level(shape.layer)] += outline(shape.points); }});
  routes.forEachNetWireShape(
      net, [&](DesignWireId, const DesignWire&, DesignRouteShapeId id, const DesignRouteShape& shape, const DesignRouteShapeAttributes*) {
        if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
          const auto a = segment->begin.position;
          const auto b = segment->end.position;
          if (a.x != b.x && a.y != b.y) {
            throw std::invalid_argument("abstract LEF cannot infer a stripe for a diagonal supply wire");
          }
          append(shape.layer, routes.shapeBoundingBox(id));
        } else if (std::holds_alternative<DesignRoutePatch>(shape.geometry)) {
          append(shape.layer, routes.shapeBoundingBox(id));
        }
      });
  return metal;
}

Region accessWindows(const PhysicalDesignService& physical, TechRoutingLayerId layer, const Region& pins)
{
  // A non-overlapping tiling may split a continuous wide edge into narrow
  // slivers. Use maximal rectangles for spacing, never for the LEF PORT itself.
  std::vector<Box> cover;
  bp::get_max_rectangles(cover, pins);
  Region windows;
  for (const auto& box : cover) {
    const auto width = checkedDbu(bp::xh(box) - bp::xl(box));
    const auto height = checkedDbu(bp::yh(box) - bp::yl(box));
    const auto thickness = std::min(width, height);
    const auto dx = physical.routingSpacing(layer, thickness, height);
    const auto dy = physical.routingSpacing(layer, thickness, width);
    windows.insert(Box(bp::xl(box) - dx, bp::yl(box) - dy, bp::xh(box) + dx, bp::yh(box) + dy));
  }
  return windows;
}

}  // namespace

bool hasPlacedGeometry(const DesignBlockPin& pin)
{
  if (!(pin.flags & DesignBlockPinFlag::kHasPlacement) || pin.placement_status == DesignPlacementStatus::kUnplaced) {
    return false;
  }
  return std::ranges::any_of(pin.rectangles, [](const auto& shape) { return shape.rectangle.hasArea(); })
         || std::ranges::any_of(pin.polygons, [](const auto& shape) { return pointBounds(shape.points).hasArea(); });
}

AbstractPowerGrid abstractPowerGrid(const PhysicalDesignService& physical)
{
  const auto& nets = physical.design().netlistStorage();
  AbstractPowerGrid grid;
  struct Supply
  {
    DesignNetId id;
    uint32_t level;
    Region stripes;
  };
  std::map<std::string, Supply> supplies;
  std::map<DesignSignalUse, size_t> counts;
  uint32_t bottom = UINT32_MAX;
  uint32_t top = 0;
  const auto die = outline(physical.dieBoundary(), true);
  physical.forEachSpecialNet([&](DesignNetId id, const DesignNet& net) {
    if (net.use != DesignSignalUse::kPower && net.use != DesignSignalUse::kGround) {
      return;
    }
    auto metal = powerMetal(physical, id);
    for (auto& [layer, region] : metal) {
      region &= die;
    }
    std::erase_if(metal, [](const auto& item) { return item.second.empty(); });
    if (metal.empty()) {
      return;
    }
    bottom = std::min(bottom, metal.begin()->first);
    auto& [level, stripes] = *metal.rbegin();
    top = std::max(top, level);
    supplies.emplace(net.name, Supply{id, level, std::move(stripes)});
    ++counts[net.use];
  });
  if (supplies.empty()) {
    return grid;
  }
  std::set<std::string> names;
  for (const auto id : nets.blockTerms()) {
    names.insert(nets.blockTerm(id).name);
  }
  Metals pins;
  for (const auto& [name, supply] : supplies) {
    const auto& [id, level, stripes] = supply;
    const auto& net = nets.net(id);
    const auto pin = pinName(physical, id, counts.at(net.use) == 1, names);
    if (pin.empty()) {
      continue;
    }
    physical.forEachRoutingLayer([&](TechRoutingLayerId layer, uint32_t, uint32_t index, const auto&, const TechRoutingLayer& info) {
      if (index != level) {
        return;
      }
      const TechLayerId layer_id{layer.entity()};
      const auto axis = info.direction == TechRoutingDirection::kVertical ? bp::VERTICAL : bp::HORIZONTAL;
      grid.pins.push_back({pin, net.use, layer_id, rectangles(stripes, axis)});
      pins[level] += stripes;
    });
  }
  for (const auto term : nets.blockTerms()) {
    for (const auto port : nets.blockPins(term)) {
      if (!hasPlacedGeometry(nets.blockPin(port))) {
        continue;
      }
      physical.forEachBlockPinGeometry(port,
                                       {.rectangle =
                                            [&](const PhysicalLayerRect& shape) {
                                              if (const auto level = physical.routingLevel(TechRoutingLayerId{shape.layer.entity()})) {
                                                const auto& rect = shape.rectangle;
                                                pins[*level].insert(Box(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y));
                                              }
                                            },
                                        .polygon =
                                            [&](const PhysicalLayerPolygon& shape) {
                                              if (const auto level = physical.routingLevel(TechRoutingLayerId{shape.layer.entity()})) {
                                                pins[*level] += outline(shape.points);
                                              }
                                            }});
    }
  }
  physical.forEachRoutingLayer([&](TechRoutingLayerId layer, uint32_t, uint32_t level, const auto&, const TechRoutingLayer& info) {
    if (level < bottom || level > top) {
      return;
    }
    grid.covered_layers.push_back(layer);
    const auto axis = info.direction == TechRoutingDirection::kVertical ? bp::VERTICAL : bp::HORIZONTAL;
    for (const auto& rect : rectangles(die - accessWindows(physical, layer, pins[level]), axis)) {
      grid.obstructions.push_back({TechLayerId{layer.entity()}, rect, PhysicalGeometrySource::kRoutingBlockage});
    }
  });
  return grid;
}

}  // namespace eccdb::lef_export_detail
