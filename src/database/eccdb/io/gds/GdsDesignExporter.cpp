// SPDX-License-Identifier: MulanPSL-2.0
#include "GdsDesignExporter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "GdsLayerMap.h"
#include "GdsLibrary.h"
#include "GdsWriter.h"
#include "design/DesignStore.h"
#include "design/fill/model/FillComponents.h"
#include "design/routing/RouteViaArray.h"
#include "geometry/PhysicalDesignService.h"

namespace eccdb {
namespace {

using ecc::gds::GdsLayerMapValue;
using gds_detail::coordinate;

enum class Purpose : uint8_t
{
  kNet,
  kSpnet,
  kPin,
  kVia,
  kViaFill,
  kFill,
  kSlot,
  kLefPin,
  kLefObs,
};

constexpr std::array kPurposeNames{"NET", "SPNET", "PIN", "VIA", "VIAFILL", "FILL", "slot", "LEFPIN", "LEFOBS"};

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

struct MasterReference
{
  std::string name;
};

using MasterReferences = std::unordered_map<LibraryEntity, MasterReference>;

class ExportGeometry
{
 public:
  ExportGeometry(const PhysicalDesignService& physical, ecc::gds::GdsWriter& writer, const gds_detail::Library& library,
                 const MasterReferences& master_references, const GdsDesignExportOptions& options)
      : _physical(physical), _writer(writer), _library(library), _master_references(master_references), _mapped(!options.layer_map.empty())
  {
    if (_mapped && !_map.load(options.layer_map.string()))
      throw std::runtime_error(_map.error());
    _die_layer = virtualLayer("DIEAREA", 2);
    _component_layer = virtualLayer("COMP", 0);
    for (std::size_t index = 0; index < _visitors.size(); ++index)
      _visitors[index] = makeVisitor(static_cast<Purpose>(index));
  }

  void die()
  {
    if (!_physical.hasDieArea())
      return;
    const auto boundary = _physical.dieBoundary();
    if (boundary.size() == 2)
      rectangle(_die_layer, _physical.dieBounds());
    else
      polygon(_die_layer, boundary);
  }

  void instance(DesignInstanceId id, const DesignInstance& instance) const
  {
    if (!_physical.isPlaced(id))
      return;
    const auto& reference = _master_references.at(instance.master.entity());
    // The SREF translates the master-local geometry by the same offset as placement.
    const auto origin = _physical.placeInstanceMasterPoint(id, {});
    _writer.sref(reference.name, {origin.x, origin.y}, instanceTransform(instance.orientation));
  }

  void writeReferencedStructures(std::ostream& stream, const std::map<std::string, LibraryCellMasterId>& abstract_masters,
                                 const std::set<std::string>& reachable)
  {
    for (const auto& [name, id] : abstract_masters)
      abstractMaster(name, id);
    for (const auto& name : reachable) {
      const auto& structure = _library.structures.at(name);
      stream.write(structure.data(), structure.size());
    }
  }

  void blockTerm(DesignBlockTermId id) { _physical.forEachIoPinGeometry(id, visitor(Purpose::kPin)); }

  void net(DesignNetId id, bool special)
  {
    const auto& routing = _physical.design().routingStorage();
    const auto purpose = special ? Purpose::kSpnet : Purpose::kNet;
    routing.forEachNetGeometry(
        id,
        {.rectangle
         = [&](const DesignNetRectangle& value) { rectangle(layer(TechLayerId{value.layer.entity()}, purpose), value.rectangle); },
         .polygon = [&](const DesignNetPolygon& value) { polygon(layer(TechLayerId{value.layer.entity()}, purpose), value.points); },
         .via =
             [&](const DesignNetVia& value) {
               for (const auto origin : value.origins)
                 via(value.tech_via, value.design_via, origin, value.orientation, Purpose::kVia);
             }});
    routing.forEachNetWireShape(id, [&](DesignWireId, const DesignWire&, DesignRouteShapeId shape_id, const DesignRouteShape& shape,
                                          const DesignRouteShapeAttributes* attributes) {
      if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
        rectangle(layer(TechLayerId{shape.layer.entity()}, purpose), patch->rectangle);
      } else if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
        const auto mapping = layer(TechLayerId{shape.layer.entity()}, purpose);
        if (segment->begin.position.x == segment->end.position.x || segment->begin.position.y == segment->end.position.y) {
          auto bounds = routing.shapeBoundingBox(shape_id);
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
        forEachRouteViaOrigin(*placement, [&](Point origin) {
          via(definition.tech_via, definition.design_via, origin, definition.orientation, Purpose::kVia);
        });
      }
    });
  }

  void floorplan()
  {
    const auto& design = _physical.design();
    const auto& constraints = design.constraintStorage();
    for (const auto id : constraints.blockages()) {
      const auto& blockage = constraints.blockage(id);
      const auto mapping
          = blockage.kind == DesignBlockageKind::kRouting ? layer(TechLayerId{blockage.layer.entity()}, Purpose::kLefObs) : _component_layer;
      for (const auto rect : blockage.geometry.rects)
        rectangle(mapping, rect);
      for (const auto& contour : blockage.geometry.polygons)
        polygon(mapping, contour.points);
    }
    const auto& storage = design.fillStorage();
    for (const auto id : storage.fills()) {
      const auto& fill = storage.fill(id);
      if (fill.isVia()) {
        for (const auto origin : fill.origins)
          via(fill.tech_via, fill.design_via, origin, DesignOrientation::kN, Purpose::kViaFill);
      } else {
        const auto mapping = layer(fill.layer, Purpose::kFill);
        for (const auto rect : fill.geometry.rects) rectangle(mapping, rect);
        for (const auto& contour : fill.geometry.polygons) polygon(mapping, contour.points);
      }
    }
    if (const auto* extensions = design.floorplanStorage().defExtensions()) {
      for (const auto& slot : extensions->slots) {
        const auto mapping = layer(slot.layer, Purpose::kSlot);
        for (const auto rect : slot.geometry.rects)
          rectangle(mapping, rect);
        for (const auto& contour : slot.geometry.polygons)
          polygon(mapping, contour.points);
      }

    }
  }

 private:
  void abstractMaster(const std::string& name, LibraryCellMasterId id)
  {
    const auto& master = _physical.master(id);
    _writer.beginStructure(name);
    rectangle(_component_layer, {0, 0, coordinate(master.width), coordinate(master.height)});
    for (const auto term : master.terms) {
      for (const auto pin : _physical.masterPorts(term))
        _physical.forEachMasterPinGeometry(pin, visitor(Purpose::kLefPin));
    }
    _physical.forEachMasterObstructionGeometry(id, visitor(Purpose::kLefObs));
    _writer.endStructure();
  }

  GdsLayerMapValue layer(TechLayerId id, Purpose purpose)
  {
    const auto index = static_cast<std::size_t>(purpose);
    auto& mapping = _layer_cache[id.entity()][index];
    if (!mapping)
      mapping = resolveLayer(id, kPurposeNames[index]);
    return *mapping;
  }

  GdsLayerMapValue resolveLayer(TechLayerId id, const std::string& purpose) const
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
    _polygon_scratch.clear();
    _polygon_scratch.reserve(points.size());
    for (const auto point : points)
      _polygon_scratch.push_back({point.x, point.y});
    _writer.boundary(mapping.layer, mapping.datatype, _polygon_scratch);
  }

  void via(TechViaMasterId tech, DesignViaId design, Point point, DesignOrientation orientation, Purpose purpose)
  {
    const auto& shapes = visitor(purpose);
    if (tech)
      _physical.forEachTechViaGeometry(tech, point, orientation, shapes);
    else
      _physical.forEachDesignViaGeometry(design, point, orientation, shapes);
  }

  const PhysicalGeometryVisitor& visitor(Purpose purpose) const { return _visitors[static_cast<std::size_t>(purpose)]; }

  PhysicalGeometryVisitor makeVisitor(Purpose purpose)
  {
    const auto via_purpose = purpose == Purpose::kPin ? Purpose::kVia : purpose;
    return {.rectangle = [this, purpose](const PhysicalLayerRect& value) { rectangle(layer(value.layer, purpose), value.rectangle); },
            .polygon = [this, purpose](const PhysicalLayerPolygon& value) { polygon(layer(value.layer, purpose), value.points); },
            .via =
                [this, via_purpose](const PhysicalViaPlacement& value) {
                  via(value.tech_via, value.design_via, value.origin, value.orientation, via_purpose);
                }};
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
  const gds_detail::Library& _library;
  const MasterReferences& _master_references;
  bool _mapped;
  ecc::gds::GdsLayerMap _map;
  GdsLayerMapValue _die_layer;
  GdsLayerMapValue _component_layer;
  std::unordered_map<TechEntity, std::array<std::optional<GdsLayerMapValue>, kPurposeNames.size()>> _layer_cache;
  std::array<PhysicalGeometryVisitor, kPurposeNames.size()> _visitors;
  std::vector<ecc::gds::Point> _polygon_scratch;
};

}  // namespace

void GdsDesignExporter::write(std::ostream& stream, const GdsDesignExportOptions& options, GdsDesignExportReport* report) const
{
  write(stream, options, report, nullptr);
}

void GdsDesignExporter::write(std::ostream& stream, const GdsDesignExportOptions& options, GdsDesignExportReport* report,
                              std::vector<std::string>* merged_masters) const
{
  if (merged_masters)
    merged_masters->clear();
  if (report)
    *report = {};
  if (const auto id = _design.netlistStorage().findUnmodeledRouting()) {
    throw std::runtime_error("cannot export unmodeled GDSII routing on net " + _design.netlistStorage().net(id).name);
  }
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

  MasterReferences master_references;
  std::set<std::string> referenced_lib_cells;
  std::map<std::string, LibraryCellMasterId> abstract_masters;
  physical.forEachInstance([&](DesignInstanceId id, const DesignInstance& instance, auto) {
    if (!physical.isPlaced(id))
      return;
    const auto [reference, inserted] = master_references.try_emplace(instance.master.entity());
    if (!inserted)
      return;
    const auto& master = physical.master(instance.master);
    const bool in_library = library.structures.contains(master.name);
    reference->second.name = in_library ? master.name : "Master_" + master.name;
    if (in_library)
      referenced_lib_cells.insert(reference->second.name);
    else
      abstract_masters.emplace(reference->second.name, instance.master);
  });
  const auto reachable = library.reachableStructures(referenced_lib_cells);
  for (const auto& [name, id] : abstract_masters) {
    if (name == info.name || reachable.contains(name))
      throw std::runtime_error("GDSII abstract master name collides with another structure: " + name);
  }

  std::tm timestamp{};
  timestamp.tm_year = 100;
  timestamp.tm_mday = 1;
  ecc::gds::GdsWriter writer(stream, "ecc", user_units, meters, timestamp);
  ExportGeometry geometry(physical, writer, library, master_references, options);
  writer.beginStructure(info.name);
  geometry.die();
  physical.forEachInstance([&](DesignInstanceId id, const DesignInstance& instance, auto) { geometry.instance(id, instance); });
  physical.forEachBlockTerm([&](DesignBlockTermId id, const DesignBlockTerm&) { geometry.blockTerm(id); });
  physical.forEachSpecialNet([&](DesignNetId id, const DesignNet&) { geometry.net(id, true); });
  physical.forEachRegularNet([&](DesignNetId id, const DesignNet&) { geometry.net(id, false); });
  geometry.floorplan();
  writer.endStructure();
  geometry.writeReferencedStructures(stream, abstract_masters, reachable);
  writer.finish();
  if (!stream)
    throw std::runtime_error("failed to write GDSII output stream");
  if (report) {
    std::vector<std::string> names;
    names.reserve(abstract_masters.size());
    // The unique structure names are ordered by the common Master_ prefix plus the LEF name.
    for (const auto& [name, id] : abstract_masters)
      names.push_back(physical.master(id).name);
    report->abstract_masters = std::move(names);
  }
  if (merged_masters)
    merged_masters->assign(referenced_lib_cells.begin(), referenced_lib_cells.end());
}

void GdsDesignExporter::write(const std::filesystem::path& path, const GdsDesignExportOptions& options, GdsDesignExportReport* report) const
{
  write(path, options, report, nullptr);
}

void GdsDesignExporter::write(const std::filesystem::path& path, const GdsDesignExportOptions& options, GdsDesignExportReport* report,
                              std::vector<std::string>* merged_masters) const
{
  if (merged_masters)
    merged_masters->clear();
  if (report)
    *report = {};
  if (const auto id = _design.netlistStorage().findUnmodeledRouting()) {
    throw std::runtime_error("cannot export unmodeled GDSII routing on net " + _design.netlistStorage().net(id).name);
  }
  GdsDesignExportReport pending;
  std::ofstream stream(path, std::ios::binary);
  std::vector<std::string> merged;
  write(stream, options, report ? &pending : nullptr, merged_masters ? &merged : nullptr);
  stream.close();
  if (!stream)
    throw std::runtime_error("failed to close GDSII output: " + path.string());
  if (report)
    *report = std::move(pending);
  if (merged_masters)
    *merged_masters = std::move(merged);
}

}  // namespace eccdb
