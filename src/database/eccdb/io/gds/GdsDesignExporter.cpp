// SPDX-License-Identifier: MulanPSL-2.0
#include "GdsDesignExporter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <stdexcept>

#include "GdsLayerMap.h"
#include "GdsLibrary.h"
#include "GdsWriter.h"
#include "design/DesignStore.h"
#include "design/fill/model/FillComponents.h"
#include "geometry/PhysicalDesignService.h"

namespace eccdb {
namespace {

using ecc::gds::GdsLayerMapValue;
using gds_detail::coordinate;

GdsLayerMapValue mappedLayer(const ecc::gds::GdsLayerMap& map, const std::string& layer, const std::string& purpose)
{
  GdsLayerMapValue value;
  if (!map.resolve(layer, purpose, value))
    throw std::runtime_error("missing GDS layer mapping: " + layer + "/" + purpose);
  return value;
}

ecc::gds::Transform instanceTransform(DesignOrientation orientation)
{
  switch (orientation) {
    case DesignOrientation::kN:
      return {};
    case DesignOrientation::kW:
      return {.angle_degrees = 90};
    case DesignOrientation::kS:
      return {.angle_degrees = 180};
    case DesignOrientation::kE:
      return {.angle_degrees = 270};
    case DesignOrientation::kFN:
      return {.reflect_x = true, .angle_degrees = 180};
    case DesignOrientation::kFS:
      return {.reflect_x = true};
    case DesignOrientation::kFW:
      return {.reflect_x = true, .angle_degrees = 90};
    case DesignOrientation::kFE:
      return {.reflect_x = true, .angle_degrees = 270};
  }
  throw std::invalid_argument("invalid GDS instance orientation");
}

class ExportGeometry
{
 public:
  ExportGeometry(const PhysicalDesignService& physical, ecc::gds::GdsWriter& writer, const GdsDesignExportOptions& options)
      : _physical(physical), _writer(writer), _mapped(!options.layer_map.empty())
  {
    if (_mapped && !_map.load(options.layer_map.string()))
      throw std::runtime_error(_map.error());
  }

  void die()
  {
    if (!_physical.hasDieArea())
      return;
    const auto layer = virtualLayer("DIEAREA", 2);
    const auto boundary = _physical.dieBoundary();
    if (boundary.size() == 2)
      rectangle(layer, _physical.dieBounds());
    else
      polygon(layer, boundary);
  }

  void instance(DesignInstanceId id, const DesignInstance& instance, std::span<const DesignInstanceTermId> terms,
                const gds_detail::Library& library)
  {
    if (!_physical.isPlaced(id))
      return;
    const auto& master = _physical.master(instance.master);
    const auto origin = _physical.placeInstanceMasterPoint(id, {});
    if (library.structures.contains(master.name)) {
      _writer.sref(master.name, {origin.x, origin.y}, instanceTransform(instance.orientation));
      return;
    }
    const auto opposite = _physical.placeInstanceMasterPoint(id, {coordinate(master.width), coordinate(master.height)});
    rectangle(virtualLayer("COMP", 0), Rect{origin.x, origin.y, opposite.x, opposite.y}.normalized());
    for (const auto term : terms)
      _physical.forEachPlacedInstancePinGeometry(term, visitor("LEFPIN", "LEFPIN"));
    _physical.forEachPlacedMasterObstructionGeometry(id, visitor("LEFOBS", "LEFOBS"));
  }

  void ioPin(DesignIoPinId id) { _physical.forEachIoPinGeometry(id, visitor("PIN", "VIA")); }

  void net(DesignNetId id, bool special)
  {
    const std::string purpose = special ? "SPNET" : "NET";
    _physical.forEachNetGeometry(
        id,
        {.rectangle
         = [&](const DesignGeometryRectangle& value) { rectangle(layer(TechLayerId{value.layer.entity()}, purpose), value.rectangle); },
         .polygon = [&](const DesignGeometryPolygon& value) { polygon(layer(TechLayerId{value.layer.entity()}, purpose), value.points); },
         .via =
             [&](const DesignGeometryNetVia& value) {
               for (const auto origin : value.origins)
                 via(value.tech_via, value.design_via, origin, value.orientation, "VIA");
             }});
    _physical.forEachNetWireShape(id, [&](DesignWireId, const DesignWire&, DesignRouteShapeId shape_id, const DesignRouteShape& shape,
                                          const DesignRouteShapeAttributes* attributes) {
      if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
        rectangle(layer(TechLayerId{shape.layer.entity()}, purpose), patch->rectangle);
      } else if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
        const auto mapping = layer(TechLayerId{shape.layer.entity()}, purpose);
        if (segment->begin.position.x == segment->end.position.x || segment->begin.position.y == segment->end.position.y) {
          auto bounds = _physical.routeShapeBounds(shape_id);
          // DEF default extensions use the integer half width at both ends.
          const bool horizontal = segment->begin.position.y == segment->end.position.y;
          const auto width = horizontal ? static_cast<int64_t>(bounds.ur_y) - bounds.ll_y : static_cast<int64_t>(bounds.ur_x) - bounds.ll_x;
          const auto& high = horizontal ? (segment->begin.position.x > segment->end.position.x ? segment->begin : segment->end)
                                        : (segment->begin.position.y > segment->end.position.y ? segment->begin : segment->end);
          if (!special && segment->begin.position != segment->end.position && (width & 1)
              && !(high.flags & DesignWirePointFlag::kHasExtension)) {
            --(horizontal ? bounds.ur_x : bounds.ur_y);
          }
          rectangle(mapping, bounds);
        } else {
          diagonal(mapping, *segment, wireWidth(id, shape, attributes), special);
        }
      } else if (const auto* placement = std::get_if<DesignRouteVia>(&shape.geometry)) {
        const auto& definition = placement->via;
        const auto origin = placement->origin.position;
        const bool array = (definition.flags & DesignWireViaFlag::kHasArray) != 0;
        for (uint32_t row = 0; row < (array ? definition.rows : 1); ++row) {
          for (uint32_t col = 0; col < (array ? definition.columns : 1); ++col) {
            const Point point{coordinate(origin.x + static_cast<double>(col) * definition.step_x),
                              coordinate(origin.y + static_cast<double>(row) * definition.step_y)};
            via(definition.tech_via, definition.design_via, point, definition.orientation, "VIA");
          }
        }
      }
    });
  }

  void floorplan()
  {
    const auto& design = _physical.design();
    const auto& geometry = design.geometryRegistry();
    const auto& constraints = design.constraintStorage();
    for (const auto id : constraints.blockages()) {
      const auto& blockage = constraints.blockage(id);
      const auto mapping
          = blockage.kind == DesignBlockageKind::kRouting ? layer(TechLayerId{blockage.layer.entity()}, "LEFOBS") : virtualLayer("COMP", 0);
      for (const auto shape : blockage.rectangles)
        rectangle(mapping, geometry.get<GeometryRectangle>(shape).rectangle);
      for (const auto shape : blockage.polygons)
        polygon(mapping, geometry.get<GeometryPolygon>(shape).points);
    }
    const auto& storage = design.fillStorage();
    for (const auto id : storage.fills()) {
      const auto& fill = storage.fill(id);
      const auto mapping = layer(fill.layer, "FILL");
      for (const auto shape : fill.rectangles)
        rectangle(mapping, geometry.get<GeometryRectangle>(shape).rectangle);
      if (const auto* polygons = design.designRegistry().registry().try_get<DesignLayerFillPolygons>(id.entity())) {
        for (const auto& points : polygons->polygons)
          polygon(mapping, points);
      }
    }
    if (const auto* extensions = design.floorplanStorage().defExtensions()) {
      for (const auto& slot : extensions->slots) {
        const auto mapping = layer(slot.layer, "slot");
        for (const auto rect : slot.rectangles)
          rectangle(mapping, rect);
        for (const auto& points : slot.polygons)
          polygon(mapping, points);
      }
      for (const auto& fill : extensions->polygon_fills) {
        for (const auto& points : fill.geometry.polygons)
          polygon(layer(fill.layer, "FILL"), points);
      }
      for (const auto& fill : extensions->via_fills) {
        for (const auto origin : fill.origins)
          via(fill.tech_via, fill.design_via, origin, DesignOrientation::kN, "VIAFILL");
      }
    }
  }

 private:
  GdsLayerMapValue layer(TechLayerId id, const std::string& purpose) const
  {
    if (_mapped)
      return mappedLayer(_map, _physical.layerInfo(id).name, purpose);
    const auto position = _physical.layerPosition(id);
    if (!position || *position > UINT16_MAX)
      throw std::runtime_error("GDS layer position out of range");
    return {*position, 0};
  }

  GdsLayerMapValue virtualLayer(const std::string& name, uint32_t datatype) const
  {
    if (!_mapped)
      return {0, datatype};
    GdsLayerMapValue value;
    if (_map.resolve(name, "ALL", value) || _map.resolve("CHIPBLK", "mark", value))
      return value;
    // A drawing-only layer map can still represent the design outlines.
    return {0, datatype};
  }

  void rectangle(GdsLayerMapValue mapping, Rect rect)
  {
    const std::array points{ecc::gds::Point{rect.ll_x, rect.ll_y}, ecc::gds::Point{rect.ur_x, rect.ll_y},
                            ecc::gds::Point{rect.ur_x, rect.ur_y}, ecc::gds::Point{rect.ll_x, rect.ur_y}};
    _writer.boundary(mapping.layer, mapping.datatype, points);
  }

  void polygon(GdsLayerMapValue mapping, std::span<const Point> points)
  {
    std::vector<ecc::gds::Point> xy;
    xy.reserve(points.size());
    for (const auto point : points)
      xy.push_back({point.x, point.y});
    _writer.boundary(mapping.layer, mapping.datatype, xy);
  }

  void via(TechViaMasterId tech, DesignViaId design, Point point, DesignOrientation orientation, const std::string& purpose)
  {
    const auto shapes = visitor(purpose, purpose);
    if (tech)
      _physical.forEachTechViaGeometry(tech, point, orientation, shapes);
    else
      _physical.forEachDesignViaGeometry(design, point, orientation, shapes);
  }

  PhysicalGeometryVisitor visitor(std::string purpose, std::string via_purpose)
  {
    return {
        .rectangle = [this, purpose](
                         const PhysicalLayerRect& value) { rectangle(layer(TechLayerId{value.layer.entity()}, purpose), value.rectangle); },
        .polygon
        = [this, purpose](const PhysicalLayerPolygon& value) { polygon(layer(TechLayerId{value.layer.entity()}, purpose), value.points); },
        .via
        = [this, via_purpose](
              const PhysicalViaPlacement& value) { via(value.tech_via, value.design_via, value.origin, value.orientation, via_purpose); }};
  }

  int32_t wireWidth(DesignNetId net, const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) const
  {
    if ((shape.flags & DesignWirePathFlag::kHasWidth) != 0)
      return attributes->width;
    const auto ndr = _physical.nonDefaultRule(net);
    if (ndr.design_rule) {
      for (const auto& rule : _physical.design().routingStorage().nonDefaultRule(ndr.design_rule).layer_rules) {
        if (rule.layer.entity() == shape.layer.entity() && rule.width > 0)
          return rule.width;
      }
    }
    if (ndr.tech_rule) {
      const auto* rules = _physical.design().techRegistry().registry().try_get<const TechNdrRoutingRules>(ndr.tech_rule.entity());
      if (rules) {
        for (const auto& rule : rules->values) {
          if (rule.layer == shape.layer && rule.width > 0)
            return rule.width;
        }
      }
    }
    return _physical.routingLayer(shape.layer).width;
  }

  void diagonal(GdsLayerMapValue mapping, const DesignRouteSegment& segment, int32_t width, bool special)
  {
    const double dx = static_cast<double>(segment.end.position.x) - segment.begin.position.x;
    const double dy = static_cast<double>(segment.end.position.y) - segment.begin.position.y;
    const double length = std::hypot(dx, dy);
    const double ux = dx / length;
    const double uy = dy / length;
    const double half = width / 2.0;
    const auto cap = [&](const DesignWirePoint& point) {
      return (point.flags & DesignWirePointFlag::kHasExtension) ? point.extension : (special ? 0.0 : half);
    };
    const auto corner = [&](Point point, double extension, double side) {
      return ecc::gds::Point{coordinate(point.x + extension * ux - side * uy), coordinate(point.y + extension * uy + side * ux)};
    };
    const std::array xy{corner(segment.begin.position, -cap(segment.begin), -half), corner(segment.end.position, cap(segment.end), -half),
                        corner(segment.end.position, cap(segment.end), half), corner(segment.begin.position, -cap(segment.begin), half)};
    _writer.boundary(mapping.layer, mapping.datatype, xy);
  }

  const PhysicalDesignService& _physical;
  ecc::gds::GdsWriter& _writer;
  bool _mapped;
  ecc::gds::GdsLayerMap _map;
};

}  // namespace

void GdsDesignExporter::write(std::ostream& stream, const GdsDesignExportOptions& options) const
{
  if (!stream)
    throw std::invalid_argument("GDSII output stream is not writable");
  const PhysicalDesignService physical(_technology, _library, _design);
  const auto& info = physical.designInfo();
  const double user_units = 1.0 / info.database_units_per_micron;
  const double meters = user_units * 1e-6;
  gds_detail::Library library;
  for (const auto& file : options.lib_gds_paths)
    library.load(file, meters);
  if (library.structures.contains(info.name))
    throw std::runtime_error("GDSII library contains the top structure name: " + info.name);
  for (const auto& reference : library.references) {
    if (!library.structures.contains(reference))
      throw std::runtime_error("unresolved GDSII library reference: " + reference);
  }

  std::tm timestamp{};
  timestamp.tm_year = 100;
  timestamp.tm_mday = 1;
  ecc::gds::GdsWriter writer(stream, "ecc", user_units, meters, timestamp);
  ExportGeometry geometry(physical, writer, options);
  writer.beginStructure(info.name);
  geometry.die();
  physical.forEachInstance(
      [&](DesignInstanceId id, const DesignInstance& instance, auto terms) { geometry.instance(id, instance, terms, library); });
  physical.forEachBlockTerm([&](DesignBlockTermId id, const DesignBlockTerm&) { geometry.ioPin(id); });
  physical.forEachSpecialNet([&](DesignNetId id, const DesignNet&) { geometry.net(id, true); });
  physical.forEachRegularNet([&](DesignNetId id, const DesignNet&) { geometry.net(id, false); });
  geometry.floorplan();
  writer.endStructure();
  for (const auto& [name, structure] : library.structures)
    stream.write(structure.data(), structure.size());
  writer.finish();
  if (!stream)
    throw std::runtime_error("failed to write GDSII output stream");
}

void GdsDesignExporter::write(const std::filesystem::path& path, const GdsDesignExportOptions& options) const
{
  std::ofstream stream(path, std::ios::binary);
  write(stream, options);
  stream.close();
  if (!stream)
    throw std::runtime_error("failed to close GDSII output: " + path.string());
}

}  // namespace eccdb
