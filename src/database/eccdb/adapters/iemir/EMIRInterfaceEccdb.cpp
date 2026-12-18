// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "EMIRInterfaceEccdb.h"

#include <algorithm>
#include <array>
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
  if (begin.x != end.x && begin.y != end.y) {
    throw std::invalid_argument("Native EMIR requires Manhattan power segments on " + power_net.name);
  }
  const auto id = eccdb::TechLayerId{layer.entity()};
  power_net.wires.push_back({.layer_id = layerIndex(id),
                             .layer_name = physical.layerInfo(id).name,
                             .start = {begin.x, begin.y},
                             .end = {end.x, end.y},
                             .width = width > 0 ? width : physical.routingLayer(layer).width});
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

void appendVia(PhysicalNet& power_net, const eccdb::PhysicalDesignService& physical, const eccdb::PhysicalViaPlacement& placement)
{
  const auto layers = physical.routingViaLayers(placement.tech_via, placement.design_via);
  const auto bottom_layer = eccdb::TechLayerId{layers.bottom.entity()};
  const auto top_layer = eccdb::TechLayerId{layers.top.entity()};
  ViaData data;
  PhysicalVia target;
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
    if (dbu_per_micron > 0) {
      data.cut_area_um2 += area_dbu2 / static_cast<double>(dbu_per_micron) / static_cast<double>(dbu_per_micron);
    }
  };
  const auto append_metal_rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
    if (rectangle.layer.entity() != layers.bottom.entity() && rectangle.layer.entity() != layers.top.entity()) {
      append_cut(rectangle.layer, rectangle.rectangle,
                 static_cast<double>(rectangle.rectangle.width()) * static_cast<double>(rectangle.rectangle.height()));
    }
  };
  const eccdb::PhysicalGeometryVisitor visitor{
      .rectangle = append_metal_rectangle,
      .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
        if (polygon.layer.entity() == layers.bottom.entity() || polygon.layer.entity() == layers.top.entity()) return;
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
    target.cut_box.low_x = data.cut_bounds->ll_x - placement.origin.x;
    target.cut_box.low_y = data.cut_bounds->ll_y - placement.origin.y;
    target.cut_box.high_x = data.cut_bounds->ur_x - placement.origin.x;
    target.cut_box.high_y = data.cut_bounds->ur_y - placement.origin.y;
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

void appendPin(PhysicalNet& net, uint64_t instance_id, const std::string& name, const eccdb::PhysicalLayerRect& rectangle, bool source)
{
  const auto& box = rectangle.rectangle;
  net.pin_shapes.push_back({.instance_id = instance_id,
                            .pin_name = name,
                            .layer_id = layerIndex(rectangle.layer),
                            .center = {static_cast<int32_t>((int64_t{box.ll_x} + box.ur_x) / 2),
                                       static_cast<int32_t>((int64_t{box.ll_y} + box.ur_y) / 2)},
                            .box = {box.ll_x, box.ll_y, box.ur_x, box.ur_y},
                            .is_source = source});
}

[[nodiscard]] eccdb::Rect placedBounds(const eccdb::PhysicalDesignService& physical, const eccdb::DesignInstanceId instance,
                                       const eccdb::Rect rectangle)
{
  const std::array corners{eccdb::Point{.x = rectangle.ll_x, .y = rectangle.ll_y},
                           eccdb::Point{.x = rectangle.ll_x, .y = rectangle.ur_y},
                           eccdb::Point{.x = rectangle.ur_x, .y = rectangle.ll_y},
                           eccdb::Point{.x = rectangle.ur_x, .y = rectangle.ur_y}};
  const auto first = physical.placeInstanceMasterPoint(instance, corners.front());
  eccdb::Rect result{.ll_x = first.x, .ll_y = first.y, .ur_x = first.x, .ur_y = first.y};
  for (const auto point : corners) {
    const auto transformed = physical.placeInstanceMasterPoint(instance, point);
    result.ll_x = std::min(result.ll_x, transformed.x);
    result.ll_y = std::min(result.ll_y, transformed.y);
    result.ur_x = std::max(result.ur_x, transformed.x);
    result.ur_y = std::max(result.ur_y, transformed.y);
  }
  return result;
}

// DesignBlockPin currently preserves a DEF PORT boundary, but not repeated
// LAYER-clause ordinals within that PORT. This is therefore the closest main
// projection possible without changing EccDB storage: one bbox per layer.
struct PinLayerBox
{
  eccdb::TechLayerId layer;
  eccdb::Rect bounds;
};

void addPinLayerBox(std::vector<PinLayerBox>& boxes, const eccdb::PhysicalLayerRect& rectangle)
{
  const auto iter = std::find_if(boxes.begin(), boxes.end(), [&](const PinLayerBox& item) {
    return item.layer.entity() == rectangle.layer.entity();
  });
  if (iter == boxes.end()) {
    boxes.push_back({rectangle.layer, rectangle.rectangle});
  } else {
    iter->bounds = iter->bounds.united(rectangle.rectangle);
  }
}

void addViaPinLayerBoxes(std::vector<PinLayerBox>& boxes, const eccdb::PhysicalDesignService& physical,
                         const eccdb::PhysicalViaPlacement& via)
{
  const eccdb::PhysicalGeometryVisitor visitor{
      .rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
        if (physical.tech().routingLayerStorage().contains(eccdb::TechRoutingLayerId{rectangle.layer.entity()})) {
          addPinLayerBox(boxes, rectangle);
        }
      },
      .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
        if (physical.tech().routingLayerStorage().contains(eccdb::TechRoutingLayerId{polygon.layer.entity()})) {
          addPinLayerBox(boxes, {.layer = polygon.layer, .rectangle = eccdb::pointBounds(polygon.points)});
        }
      }};
  if (via.tech_via) {
    physical.forEachTechViaGeometry(via.tech_via, via.origin, via.orientation, visitor);
  } else if (via.design_via) {
    physical.forEachDesignViaGeometry(via.design_via, via.origin, via.orientation, visitor);
  }
}

}  // namespace

static Design projectDesign(eccdb::DatabaseContext& context, bool include_top_def_sources)
{
  if (context.technology() == nullptr || context.library() == nullptr) {
    throw std::invalid_argument("Native iEMIR requires EccDB Design, Tech, and Library stores.");
  }

  const eccdb::PhysicalDesignService physical{context};
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  Design database;
  if (physical.hasDesignInfo()) {
    database.name = design.globalStorage().info().name;
    database.micron_dbu = physical.databaseUnitsPerMicron();
  }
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
           bool& has_geometry = target.pin_has_geometry[{instance_id, term.name}];
           if (!physical.isPlaced(instance_pin.instance)) {
             has_geometry = true;
             return;
           }
           for (const auto master_pin : physical.masterPorts(instance_pin.master_term)) {
             const auto& port = physical.library().masterPortStorage().masterPort(master_pin);
             for (const auto& clause : port.layer_clauses) {
               if (physical.isMastersliceLayer(clause.layer)
                   || physical.tech().implantLayerStorage().contains(eccdb::TechImplantLayerId{clause.layer.entity()})) {
                 continue;
               }
               has_geometry |= !clause.geometry.empty();
               std::optional<eccdb::Rect> bounds;
               for (const auto rectangle : clause.geometry.rects) {
                 includeBounds(bounds, placedBounds(physical, instance_pin.instance, rectangle));
               }
               for (const auto& polygon : clause.geometry.polygons) {
                 includeBounds(bounds, placedBounds(physical, instance_pin.instance, polygon.bounds()));
               }
               if (bounds) {
                 appendPin(target, instance_id, term.name,
                           eccdb::PhysicalLayerRect{.layer = clause.layer, .rectangle = *bounds}, false);
               }
             }
             physical.forEachPlacedInstanceMasterPinGeometry(
                 pin_id, master_pin,
                 {.via = [&](const eccdb::PhysicalViaPlacement& via) {
                   std::vector<PinLayerBox> boxes;
                   addViaPinLayerBoxes(boxes, physical, via);
                   has_geometry |= !boxes.empty();
                   for (const auto& box : boxes) {
                     appendPin(target, instance_id, term.name,
                               eccdb::PhysicalLayerRect{.layer = box.layer, .rectangle = box.bounds}, false);
                   }
                 }});
           }
         },
         .io_pin = [&](const auto pin_id, const auto& pin) {
           if (!include_top_def_sources) {
             return;
           }
           for (const auto block_pin : physical.blockPins(pin_id)) {
             std::vector<PinLayerBox> boxes;
             physical.forEachBlockPinGeometry(
                 block_pin,
                 {.rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
                    addPinLayerBox(boxes, rectangle);
                  },
                  .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
                    addPinLayerBox(boxes, {.layer = polygon.layer, .rectangle = eccdb::pointBounds(polygon.points)});
                  },
                  .via = [&](const eccdb::PhysicalViaPlacement& via) { addViaPinLayerBoxes(boxes, physical, via); }});
             for (const auto& box : boxes) {
               appendPin(target, 0, pin.name, eccdb::PhysicalLayerRect{.layer = box.layer, .rectangle = box.bounds}, true);
             }
           }
         }});
    if (!target.wires.empty() || !target.vias.empty() || !target.pin_shapes.empty() || !target.pin_has_geometry.empty()) {
      database.nets.push_back(std::move(target));
    }
  });
  return database;
}

}  // namespace iemir

namespace eccdb::adapters {

iemir::Design extractEmirDesign(DatabaseContext& context, bool include_top_def_sources)
{
  return iemir::projectDesign(context, include_top_def_sources);
}

}  // namespace eccdb::adapters
