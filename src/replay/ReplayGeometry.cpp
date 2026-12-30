// SPDX-License-Identifier: MulanPSL-2.0

#include "ReplayCapture.h"

#include <algorithm>
#include <optional>
#include <string_view>
#include <unordered_map>

#include "ReplayShapeKey.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"

namespace ecc::replay {
namespace {
using Json = nlohmann::json;
using namespace eccdb;

Json bounds(Rect box)
{
  return {box.ll_x, box.ll_y, box.ur_x, box.ur_y};
}

Json position(Point point)
{
  return {point.x, point.y};
}

Rect polygonBounds(std::span<const Point> points)
{
  Rect box{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
  for (const auto point : points) {
    box = box.united({point.x, point.y, point.x, point.y});
  }
  return box;
}

int replayOrientation(DesignOrientation orientation)
{
  // Replay integers follow PlacementOrientation and the original DEF capture.
  switch (orientation) {
    case DesignOrientation::kN: return 1;
    case DesignOrientation::kW: return 2;
    case DesignOrientation::kS: return 3;
    case DesignOrientation::kE: return 4;
    case DesignOrientation::kFN: return 5;
    case DesignOrientation::kFE: return 6;
    case DesignOrientation::kFS: return 7;
    case DesignOrientation::kFW: return 8;
  }
  return 0;
}

struct MasterTermSummary
{
  std::optional<Point> local_center;
  bool has_via = false;
};

using MasterTermCache = std::unordered_map<LibraryEntity, MasterTermSummary>;

MasterTermSummary summarizeMasterTerm(const PhysicalDesignService& service, LibraryMasterTermId term, bool track_vias)
{
  MasterTermSummary summary;
  int64_t x = 0, y = 0, count = 0;
  const auto add = [&](Point point) {
    x += point.x;
    y += point.y;
    ++count;
  };
  PhysicalGeometryVisitor geometry{
      .rectangle = [&](const PhysicalLayerRect& shape) {
        const auto& box = shape.rectangle;
        add({box.ll_x, box.ll_y});
        add({box.ur_x, box.ur_y});
      },
      .polygon = [&](const PhysicalLayerPolygon& shape) {
        for (const auto point : shape.points) add(point);
      },
      .via = {}};
  if (track_vias) geometry.via = [&](const PhysicalViaPlacement&) { summary.has_via = true; };
  for (const auto port : service.masterPorts(term)) {
    service.forEachMasterPinGeometry(port, geometry);
  }
  if (count) summary.local_center = Point{static_cast<int32_t>(x / count), static_cast<int32_t>(y / count)};
  return summary;
}

const MasterTermSummary& cachedMasterTermSummary(const PhysicalDesignService& service, LibraryMasterTermId term,
                                                MasterTermCache& cache)
{
  const auto [it, inserted] = cache.try_emplace(term.entity());
  if (inserted) it->second = summarizeMasterTerm(service, term, true);
  return it->second;
}

Json segment(Point begin, Point end, int32_t width)
{
  return {{"begin", position(begin)}, {"end", position(end)}, {"width", width}};
}

Json captureInstance(const PhysicalDesignService& service, DesignInstanceId id, MasterTermCache* cache)
{
  const auto& inst = service.instance(id);
  const auto& master = service.master(inst.master);
  const auto box = placedInstanceBounds(service.design().libraryRegistry(), inst);
  const auto& netlist = service.design().netlistStorage();
  const bool placed = service.isPlaced(id);
  Json pins = Json::object();
  for (const auto term : service.instanceTerms(id)) {
    const auto& pin = service.instanceTerm(term);
    const auto net = pin.net ? pin.net : pin.special_net;
    auto center = inst.origin;
    if (placed) {
      const auto local_center = cache ? cachedMasterTermSummary(service, pin.master_term, *cache).local_center
                                      : summarizeMasterTerm(service, pin.master_term, false).local_center;
      if (local_center) center = service.placeInstanceMasterPoint(id, *local_center);
    }
    pins[service.masterTerm(pin.master_term).name] = {
        {"net", net ? netlist.net(net).name : ""}, {"position", position(center)}};
  }
  const bool macro = master.type == LibraryCellMasterType::kBlock || master.type == LibraryCellMasterType::kBlockBlackbox
                     || master.type == LibraryCellMasterType::kBlockSoft;
  return {{"kind", macro ? "macro" : "instance"},
          {"name", inst.name},
          {"master", master.name},
          {"bbox", bounds(box.value_or(Rect{}))},
          {"orient", replayOrientation(inst.orientation)},
          {"fixed", inst.placement_status == DesignPlacementStatus::kFixed},
          {"placed", placed},
          {"pins", std::move(pins)}};
}

}  // namespace

Json instance(const eccdb::PhysicalDesignService& service, eccdb::DesignInstanceId id)
{
  return captureInstance(service, id, nullptr);
}

void visitGeometry(const eccdb::PhysicalDesignService& service, const GeometryVisitor& visitor)
{
  ShapeKeys keys;
  const auto put = [&](std::string_view kind, std::string_view name, Rect box, TechLayerId layer = {},
                       std::string_view net_kind = {}, Json line = {}, std::span<const Point> polygon = {}) {
    if (!box.isValid() || (box.width() == 0 && box.height() == 0)) return;
    Json object = {{"kind", kind}, {"name", name}, {"bbox", bounds(box)}, {"layer", layer ? service.layerInfo(layer).name : "0"}};
    if (!net_kind.empty()) object["net_kind"] = net_kind;
    if (!line.is_null()) object["segment"] = std::move(line);
    if (!polygon.empty()) {
      auto vertices = Json::array();
      for (const auto point : polygon) vertices.push_back(position(point));
      object["polygon"] = std::move(vertices);
    }
    std::string key;
    if (kind == "die" || kind == "core") {
      key = kind;
    } else if (kind == "halo") {
      key = "halo:" + std::string(name);
    } else {
      key = keys.next("g:" + std::string(kind) + ":", object.dump());
    }
    visitor(std::move(key), std::move(object));
  };

  const auto die = service.hasDieArea() ? service.dieBounds() : Rect{};
  const auto core = service.hasCoreArea() ? service.coreBounds() : Rect{};
  put("die", "", die);
  put("core", "", core);
  const auto grid_bounds = die.hasArea() ? die : core;
  if (grid_bounds.hasArea()) {
    const auto grid_line = [&](std::string_view kind, DesignAxis axis, int32_t coordinate, TechLayerId layer = {}) {
      const Point begin = axis == DesignAxis::kX ? Point{coordinate, grid_bounds.ll_y} : Point{grid_bounds.ll_x, coordinate};
      const Point end = axis == DesignAxis::kX ? Point{coordinate, grid_bounds.ur_y} : Point{grid_bounds.ur_x, coordinate};
      const auto extend = [](int32_t value, int32_t delta) {
        return static_cast<int32_t>(std::clamp(static_cast<int64_t>(value) + delta, int64_t{INT32_MIN}, int64_t{INT32_MAX}));
      };
      put(kind, "", {extend(begin.x, -1), extend(begin.y, -1), extend(end.x, 1), extend(end.y, 1)}, layer, {},
          segment(begin, end, 1));
    };
    const auto& floorplan = service.design().floorplanStorage();
    floorplan.forEachTrackGrid([&](DesignTrackGridId id, const DesignTrackGrid& grid) {
      for (const auto coordinate : floorplan.trackCoordinates(id)) {
        if (grid.layers.empty()) grid_line("track_grid", grid.axis, coordinate);
        for (const auto layer : grid.layers) grid_line("track_grid", grid.axis, coordinate, TechLayerId{layer.entity()});
      }
    });
    floorplan.forEachGCellGrid([&](DesignGCellGridId, const DesignGCellGrid& grid) {
      for (uint32_t i = 0; i < grid.line_count; ++i) {
        const auto coordinate = static_cast<int64_t>(grid.start) + static_cast<int64_t>(i) * grid.step;
        if (coordinate >= INT32_MIN && coordinate <= INT32_MAX) grid_line("gcell_grid", grid.axis, static_cast<int32_t>(coordinate));
      }
    });
  }
  service.forEachRow([&](DesignRowId id, const DesignRow&) { put("row", "", service.rowBounds(id)); });

  const auto expand_via = [&](std::string_view name, std::string_view net_kind, TechViaMasterId tech, DesignViaId design,
                              Point origin, DesignOrientation orient) {
    const PhysicalGeometryVisitor shapes{
        .rectangle = [&](const PhysicalLayerRect& shape) { put("via", name, shape.rectangle, shape.layer, net_kind); },
        .polygon = [&](const PhysicalLayerPolygon& shape) { put("via", name, polygonBounds(shape.points), shape.layer, net_kind); },
        .via = {}};
    if (tech) service.forEachTechViaGeometry(tech, origin, orient, shapes);
    if (design) service.forEachDesignViaGeometry(design, origin, orient, shapes);
  };
  const auto pin_via = [&](const std::string& name, const PhysicalViaPlacement& via) {
    expand_via(name, "pin", via.tech_via, via.design_via, via.origin, via.orientation);
  };
  // Masters repeat across the design. Reuse library-local values for this
  // capture, while each instance retains its own placement and orientation.
  MasterTermCache term_cache;
  service.forEachInstance([&](DesignInstanceId id, const DesignInstance& inst, std::span<const DesignInstanceTermId> pins) {
    visitor("inst:" + inst.name, captureInstance(service, id, &term_cache));
    if (!service.isPlaced(id)) return;
    if ((inst.flags & DesignInstanceFlag::kHasHalo) != 0u) {
      if (const auto box = placedInstanceBounds(service.design().libraryRegistry(), inst)) {
        const auto& h = inst.halo;
        put("halo", inst.name, box->enlarged(h.left, h.bottom, h.right, h.top));
      }
    }
    for (const auto pin : pins) {
      const auto term = service.instanceTerm(pin).master_term;
      if (!cachedMasterTermSummary(service, term, term_cache).has_via) continue;
      const auto& name = service.masterTerm(term).name;
      service.forEachPlacedInstancePinGeometry(pin, {
          .rectangle = {},
          .polygon = {},
          .via = [&](const PhysicalViaPlacement& via) { pin_via(name, via); }});
    }
  });
  service.forEachBlockTerm([&](DesignBlockTermId id, const DesignBlockTerm& pin) {
    service.forEachIoPinGeometry(id, {
        .rectangle = [&](const PhysicalLayerRect& shape) { put("pin", pin.name, shape.rectangle, shape.layer); },
        .polygon = [&](const PhysicalLayerPolygon& shape) { put("pin", pin.name, polygonBounds(shape.points), shape.layer); },
        .via = [&](const PhysicalViaPlacement& via) { pin_via(pin.name, via); }});
  });

  const auto& routing = service.design().routingStorage();
  const auto net_shapes = [&](DesignNetId id, std::string_view name, std::string_view kind, std::string_view net_kind) {
    routing.forEachNetWireShape(id, [&](DesignWireId, const DesignWire&, DesignRouteShapeId shape_id,
                                       const DesignRouteShape& shape, const DesignRouteShapeAttributes* attrs) {
      if (const auto* line = std::get_if<DesignRouteSegment>(&shape.geometry)) {
        put(kind, name, routing.shapeBoundingBox(shape_id), TechLayerId{shape.layer.entity()}, {},
            segment(line->begin.position, line->end.position, routing.segmentWidth(shape, attrs)));
      } else if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
        put(kind, name, patch->rectangle, TechLayerId{shape.layer.entity()});
      } else if (std::holds_alternative<DesignRouteVia>(shape.geometry)) {
        (void) routing.forEachViaLayerBounds(shape_id, [&](TechLayerId layer, Rect box) { put("via", name, box, layer, net_kind); });
      }
    });
    routing.forEachNetGeometry(id, {
        .rectangle = [&](const DesignNetRectangle& shape) { put(kind, name, shape.rectangle, TechLayerId{shape.layer.entity()}); },
        .polygon = [&](const DesignNetPolygon& shape) {
          put(kind, name, polygonBounds(shape.points), TechLayerId{shape.layer.entity()});
        },
        .via = [&](const DesignNetVia& via) {
          for (const auto origin : via.origins) expand_via(name, net_kind, via.tech_via, via.design_via, origin, via.orientation);
        }});
  };
  service.forEachRegularNet([&](DesignNetId id, const DesignNet& net) { net_shapes(id, net.name, "wire", "signal"); });
  service.forEachSpecialNet([&](DesignNetId id, const DesignNet& net) { net_shapes(id, net.name, "pdn", "power"); });

  const auto& fills = service.design().fillStorage();
  const auto put_polygon = [&](std::string_view kind, TechLayerId layer, std::span<const Point> polygon) {
    if (polygon.size() >= 3) put(kind, "", polygonBounds(polygon), layer, {}, {}, polygon);
  };
  const auto put_geometry = [&](std::string_view kind, TechLayerId layer, const PlanarGeometry& geometry) {
    for (const auto rect : geometry.rects) put(kind, "", rect, layer);
    for (const auto& polygon : geometry.polygons) put_polygon(kind, layer, polygon.points);
  };
  const PhysicalGeometryVisitor via_fill{
      .rectangle = [&](const PhysicalLayerRect& rect) { put("fill", "", rect.rectangle, rect.layer); },
      .polygon = [&](const PhysicalLayerPolygon& polygon) { put_polygon("fill", polygon.layer, polygon.points); },
      .via = {}};
  for (const auto id : fills.fills()) {
    const auto& fill = fills.fill(id);
    put_geometry("fill", fill.layer, fill.geometry);
    for (const auto origin : fill.origins) {
      if (fill.tech_via) service.forEachTechViaGeometry(fill.tech_via, origin, DesignOrientation::kN, via_fill);
      else service.forEachDesignViaGeometry(fill.design_via, origin, DesignOrientation::kN, via_fill);
    }
  }
  if (const auto* extensions = service.design().floorplanStorage().defExtensions()) {
    for (const auto& slot : extensions->slots) {
      put_geometry("slot", slot.layer, slot.geometry);
    }
  }
  const auto& constraints = service.design().constraintStorage();
  for (const auto id : constraints.regions()) {
    const auto& region = constraints.region(id);
    for (const auto rect : region.rectangles) put("region", region.name, rect);
  }
  for (const auto id : constraints.blockages()) {
    const auto& blockage = constraints.blockage(id);
    put_geometry("blockage", TechLayerId{blockage.layer.entity()}, blockage.geometry);
  }
}

Json geometry(const eccdb::PhysicalDesignService& service)
{
  Json objects = Json::object();
  visitGeometry(service, [&](std::string key, Json object) { objects[std::move(key)] = std::move(object); });
  return objects;
}
}  // namespace ecc::replay
