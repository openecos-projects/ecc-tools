// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "EMIRInterfaceEccdb.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/Polygon.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"
#include "storage/design/DesignStore.h"
#include "storage/library/LibraryStore.h"
#include "storage/tech/TechStore.h"

namespace iemir {
namespace {

[[nodiscard]] std::optional<NetType> toNetType(const eccdb::DesignSignalUse use)
{
  if (use == eccdb::DesignSignalUse::kPower) {
    return NetType::kPower;
  }
  if (use == eccdb::DesignSignalUse::kGround) {
    return NetType::kGround;
  }
  return std::nullopt;
}

[[nodiscard]] int32_t layerIndex(const eccdb::TechLayerId layer)
{
  return static_cast<int32_t>(layer.packed());
}

void appendSegment(PhysicalNet& power_net, const eccdb::PhysicalDesignService& physical, const eccdb::TechRoutingLayerId layer,
                   const eccdb::Point begin, const eccdb::Point end, const int32_t width)
{
  if (width <= 0) {
    throw std::invalid_argument("Native EMIR requires positive power wire width on " + power_net.name);
  }
  if (begin.x != end.x && begin.y != end.y) {
    throw std::invalid_argument("Native EMIR requires Manhattan power segments on " + power_net.name);
  }
  const auto id = eccdb::TechLayerId{layer.entity()};
  power_net.wires.push_back({.layer_id = layerIndex(id),
                             .layer_name = physical.layerInfo(id).name,
                             .start = {begin.x, begin.y},
                             .end = {end.x, end.y},
                             .width = width});
}

void appendRectangle(PhysicalNet& power_net, const eccdb::PhysicalDesignService& physical, const eccdb::TechRoutingLayerId layer,
                     const eccdb::Rect rectangle)
{
  // Each EMIR edge stores both its length and width in signed DBU.
  const auto width_x = eccdb::checkedDbu(rectangle.width());
  const auto width_y = eccdb::checkedDbu(rectangle.height());
  const auto center = rectangle.center();
  if (width_x >= width_y) {
    appendSegment(power_net, physical, layer, {.x = rectangle.ll_x, .y = center.y},
                  {.x = rectangle.ur_x, .y = center.y}, width_y);
  } else {
    appendSegment(power_net, physical, layer, {.x = center.x, .y = rectangle.ll_y},
                  {.x = center.x, .y = rectangle.ur_y}, width_x);
  }
}

void appendPolygon(PhysicalNet& power_net, const eccdb::PhysicalDesignService& physical,
                   const eccdb::TechRoutingLayerId layer, std::span<const eccdb::Point> source)
{
  const auto points = eccdb::openPolygonPoints(source);
  for (std::size_t index = 0; index < points.size(); ++index) {
    const auto begin = points[index];
    const auto end = points[(index + 1) % points.size()];
    if (begin.x != end.x && begin.y != end.y) {
      throw std::invalid_argument("Native EMIR requires Manhattan special-net polygons on " + power_net.name);
    }
  }
  // A staircase cover would change conductor area and resistance. Only exact
  // Manhattan decomposition is supported by EMIR's segment representation.
  for (const auto rectangle : eccdb::decomposePolygonToRectangles(source)) {
    appendRectangle(power_net, physical, layer, rectangle);
  }
}

struct ViaData
{
  std::optional<eccdb::TechLayerId> cut_layer;
  std::optional<eccdb::Rect> cut_bounds;
  int32_t cut_count = 0;
  double cut_area_um2 = 0.0;
};

void includeBounds(std::optional<eccdb::Rect>& bounds, const eccdb::Rect rectangle)
{
  if (!bounds) {
    bounds = rectangle;
    return;
  }
  bounds->ll_x = std::min(bounds->ll_x, rectangle.ll_x);
  bounds->ll_y = std::min(bounds->ll_y, rectangle.ll_y);
  bounds->ur_x = std::max(bounds->ur_x, rectangle.ur_x);
  bounds->ur_y = std::max(bounds->ur_y, rectangle.ur_y);
}

Rect relativeBox(eccdb::Rect bounds, eccdb::Point origin)
{
  return {eccdb::checkedDbu(int64_t{bounds.ll_x} - origin.x), eccdb::checkedDbu(int64_t{bounds.ll_y} - origin.y),
          eccdb::checkedDbu(int64_t{bounds.ur_x} - origin.x), eccdb::checkedDbu(int64_t{bounds.ur_y} - origin.y)};
}

// Preserve gaps in orthogonal contacts. The EMIR pin model only has boxes,
// so keep the existing per-polygon envelope for diagonal library geometry.
void visitContactBoxes(const eccdb::PhysicalLayerPolygon& polygon, const auto& append)
{
  const auto points = eccdb::openPolygonPoints(polygon.points);
  for (std::size_t i = 0; i < points.size(); ++i) {
    const auto next = points[(i + 1) % points.size()];
    if (points[i].x != next.x && points[i].y != next.y) {
      append(eccdb::PhysicalLayerRect{polygon.layer, eccdb::pointBounds(points)});
      return;
    }
  }
  for (const auto box : eccdb::decomposePolygonToRectangles(points)) {
    append(eccdb::PhysicalLayerRect{polygon.layer, box});
  }
}

void appendVia(PhysicalNet& power_net, const eccdb::PhysicalDesignService& physical, const eccdb::PhysicalViaPlacement& placement)
{
  const auto layers = physical.routingViaLayers(placement.tech_via, placement.design_via);
  const auto bottom_layer = eccdb::TechLayerId{layers.bottom.entity()};
  const auto top_layer = eccdb::TechLayerId{layers.top.entity()};
  ViaData data;
  PhysicalVia target;
  target.has_explicit_landing_geometry = true;
  target.name = std::string{physical.viaName(placement.tech_via, placement.design_via)};
  target.bottom_layer_name = physical.layerInfo(bottom_layer).name;
  target.top_layer_name = physical.layerInfo(top_layer).name;
  target.bottom_layer_id = layerIndex(bottom_layer);
  target.top_layer_id = layerIndex(top_layer);
  target.location.x = placement.origin.x;
  target.location.y = placement.origin.y;
  const int32_t dbu_per_micron = physical.databaseUnitsPerMicron();
  const auto append_cut = [&](const eccdb::TechLayerId layer, const eccdb::Rect bounds, double area_dbu2) {
    data.cut_layer = layer;
    ++data.cut_count;
    includeBounds(data.cut_bounds, bounds);
    data.cut_area_um2 += area_dbu2 / dbu_per_micron / dbu_per_micron;
  };
  const auto append_metal_rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
    if (rectangle.layer == bottom_layer) {
      target.bottom_boxes.push_back(relativeBox(rectangle.rectangle, placement.origin));
    } else if (rectangle.layer == top_layer) {
      target.top_boxes.push_back(relativeBox(rectangle.rectangle, placement.origin));
    } else {
      append_cut(rectangle.layer, rectangle.rectangle,
                 static_cast<double>(rectangle.rectangle.width()) * static_cast<double>(rectangle.rectangle.height()));
    }
  };
  const eccdb::PhysicalGeometryVisitor visitor{
      .rectangle = append_metal_rectangle,
      .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
        if (polygon.layer == bottom_layer || polygon.layer == top_layer) {
          visitContactBoxes(polygon, append_metal_rectangle);
          return;
        }
        const auto twice_area = eccdb::polygonTwiceSignedArea(polygon.points);
        // A polygon is one original cut, regardless of how many rectangles a
        // consumer might need to cover it. Preserve its exact physical area.
        append_cut(polygon.layer, eccdb::pointBounds(polygon.points),
                   static_cast<double>(twice_area < 0 ? -twice_area : twice_area) / 2.0);
      }};
  if (placement.tech_via) {
    physical.forEachTechViaGeometry(placement.tech_via, placement.origin, placement.orientation, visitor);
  } else if (placement.design_via) {
    physical.forEachDesignViaGeometry(placement.design_via, placement.origin, placement.orientation, visitor);
  }
  if (data.cut_layer) {
    target.cut_layer_name = physical.layerInfo(*data.cut_layer).name;
  }
  target.cut_count = data.cut_count;
  if (data.cut_bounds) {
    target.cut_box = relativeBox(*data.cut_bounds, placement.origin);
  }
  target.cut_area_um2 = data.cut_area_um2;
  power_net.vias.push_back(std::move(target));
}

void appendRouteShape(PhysicalNet& power_net, const eccdb::PhysicalDesignService& physical, const eccdb::DesignRouteShape& shape,
                      const eccdb::DesignRouteShapeAttributes* attributes)
{
  std::visit(
      [&](const auto& geometry) {
        using Geometry = std::remove_cvref_t<decltype(geometry)>;
        if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteSegment>) {
          const int32_t width = attributes != nullptr && (shape.flags & eccdb::DesignWirePathFlag::kHasWidth) != 0u
                                    ? attributes->width
                                    : physical.routingLayer(shape.layer).width;
          appendSegment(power_net, physical, shape.layer, geometry.begin.position, geometry.end.position, width);
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRoutePatch>) {
          appendRectangle(power_net, physical, shape.layer, geometry.rectangle);
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteVia>) {
          eccdb::forEachRouteViaPlacement(geometry, [&](const auto& via) { appendVia(power_net, physical, via); });
        }
      },
      shape.geometry);
}

void appendPin(PhysicalNet& net, uint64_t instance_id, const std::string& name, const eccdb::PhysicalLayerRect& rectangle)
{
  const auto& box = rectangle.rectangle;
  net.pin_shapes.push_back({.instance_id = instance_id,
                            .pin_name = name,
                            .layer_id = layerIndex(rectangle.layer),
                            .center = {static_cast<int32_t>((int64_t{box.ll_x} + box.ur_x) / 2),
                                       static_cast<int32_t>((int64_t{box.ll_y} + box.ur_y) / 2)},
                            .box = {box.ll_x, box.ll_y, box.ur_x, box.ur_y}});
}

void appendPinContacts(PhysicalNet& net, const eccdb::PhysicalDesignService& physical, eccdb::DesignInstanceTermId pin,
                       uint64_t instance_id, const std::string& name)
{
  auto& has_geometry = net.pin_has_geometry[{instance_id, name}];
  const auto append = [&](const eccdb::PhysicalLayerRect& box) {
    const auto layer = box.layer;
    if (physical.isMastersliceLayer(layer)
        || physical.tech().implantLayerStorage().contains(eccdb::TechImplantLayerId{layer.entity()})) return;
    has_geometry = true;
    if (physical.tech().routingLayerStorage().contains(eccdb::TechRoutingLayerId{layer.entity()})) {
      appendPin(net, instance_id, name, box);
    }
  };
  const auto polygon = [&](const eccdb::PhysicalLayerPolygon& shape) { visitContactBoxes(shape, append); };
  const eccdb::PhysicalGeometryVisitor contacts{.rectangle = append, .polygon = polygon};
  const auto via = [&](const eccdb::PhysicalViaPlacement& placement) {
    has_geometry = true;
    if (placement.tech_via) {
      physical.forEachTechViaGeometry(placement.tech_via, placement.origin, placement.orientation, contacts);
    } else if (placement.design_via) {
      physical.forEachDesignViaGeometry(placement.design_via, placement.origin, placement.orientation, contacts);
    }
  };
  physical.forEachPlacedInstancePinGeometry(pin, {.rectangle = append, .polygon = polygon, .via = via});
}

}  // namespace

static Design projectDesign(eccdb::DatabaseContext& context)
{
  if (context.technology() == nullptr || context.library() == nullptr) {
    throw std::invalid_argument("Native iEMIR requires EccDB Design, Tech, and Library stores.");
  }

  const eccdb::PhysicalDesignService physical{context};
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  Design database;
  if (!physical.hasDesignInfo() || physical.databaseUnitsPerMicron() <= 0) {
    throw std::invalid_argument("Native EMIR requires a positive design DBU per micron");
  }
  database.name = physical.designInfo().name;
  database.micron_dbu = physical.databaseUnitsPerMicron();
  physical.forEachRoutingLayer([&](auto id, auto, auto, const auto& info, const auto&) {
    database.layer_names.emplace(layerIndex(eccdb::TechLayerId{id.entity()}), info.name);
  });
  netlist.forEachInstance([&](const auto id, const auto& instance, const auto) {
    const auto instance_id = static_cast<uint64_t>(id.packed());
    database.instance_name_to_id.emplace(instance.name, instance_id);
    database.instance_id_to_name.emplace(instance_id, instance.name);
  });

  physical.forEachSpecialNet([&](const auto net_id, const auto& net) {
    const auto type = toNetType(net.use);
    if (!type) {
      return;
    }
    PhysicalNet target;
    target.name = net.name;
    target.type = *type;
    physical.design().routingStorage().forEachNetWireShape(net_id, [&](const auto, const auto&, const auto, const auto& shape, const auto* attributes) {
      appendRouteShape(target, physical, shape, attributes);
    });
    physical.design().routingStorage().forEachNetGeometry(
        net_id,
        {.rectangle = [&](const eccdb::DesignNetRectangle& rectangle) { appendRectangle(target, physical, rectangle.layer, rectangle.rectangle); },
         .polygon = [&](const eccdb::DesignNetPolygon& polygon) {
           appendPolygon(target, physical, polygon.layer, polygon.points);
         },
         .via = [&](const eccdb::DesignNetVia& via) {
           for (const auto origin : via.origins) {
             appendVia(target, physical, {.tech_via = via.tech_via, .design_via = via.design_via, .origin = origin, .orientation = via.orientation});
           }
         }});
    physical.forEachNetPin(
        net_id,
        {.instance_pin = [&](const auto pin_id, const auto& instance_pin, const auto&, const auto& term) {
           const auto instance_id = static_cast<uint64_t>(instance_pin.instance.packed());
           if (!physical.isPlaced(instance_pin.instance)) {
             target.pin_has_geometry[{instance_id, term.name}] = true;
             return;
           }
           appendPinContacts(target, physical, pin_id, instance_id, term.name);
         }});
    if (!target.wires.empty() || !target.vias.empty() || !target.pin_shapes.empty() || !target.pin_has_geometry.empty()) {
      database.nets.push_back(std::move(target));
    }
  });
  return database;
}

}  // namespace iemir

namespace eccdb::adapters {

iemir::Design extractEmirDesign(DatabaseContext& context)
{
  return iemir::projectDesign(context);
}

}  // namespace eccdb::adapters
