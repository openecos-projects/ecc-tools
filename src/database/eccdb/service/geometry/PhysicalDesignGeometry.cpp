// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <stdexcept>
#include <type_traits>

#include "design/DesignStore.h"
#include "geometry/DomainGeometryComponents.h"
#include "geometry/GeometryRegistry.h"
#include "geometry/PhysicalDesignService.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace eccdb {

namespace {

struct ShapeAttributes
{
  uint32_t flags = 0;
  uint32_t mask = 0;
  int32_t spacing = 0;
  int32_t design_rule_width = 0;
};

struct IdentityTransform
{
  Point operator()(Point point) const noexcept { return point; }
};

[[nodiscard]] int32_t checkedCoordinate(int64_t value)
{
  if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error("physical geometry coordinate exceeds int32 range");
  }
  return static_cast<int32_t>(value);
}

[[nodiscard]] Point checkedPoint(int64_t x, int64_t y)
{
  return Point{.x = checkedCoordinate(x), .y = checkedCoordinate(y)};
}

[[nodiscard]] Point transformAroundOrigin(Point point, Point origin, DesignOrientation orientation)
{
  const int64_t x = point.x;
  const int64_t y = point.y;
  int64_t transformed_x = 0;
  int64_t transformed_y = 0;
  switch (orientation) {
    case DesignOrientation::kN:
      transformed_x = x;
      transformed_y = y;
      break;
    case DesignOrientation::kS:
      transformed_x = -x;
      transformed_y = -y;
      break;
    case DesignOrientation::kE:
      transformed_x = y;
      transformed_y = -x;
      break;
    case DesignOrientation::kW:
      transformed_x = -y;
      transformed_y = x;
      break;
    case DesignOrientation::kFN:
      transformed_x = -x;
      transformed_y = y;
      break;
    case DesignOrientation::kFS:
      transformed_x = x;
      transformed_y = -y;
      break;
    case DesignOrientation::kFE:
      transformed_x = -y;
      transformed_y = -x;
      break;
    case DesignOrientation::kFW:
      transformed_x = y;
      transformed_y = x;
      break;
    default:
      throw std::invalid_argument("physical geometry has an invalid orientation");
  }
  return checkedPoint(transformed_x + origin.x, transformed_y + origin.y);
}

[[nodiscard]] Point placeMasterPoint(Point point, Point origin, DesignOrientation orientation, uint32_t width, uint32_t height)
{
  const int64_t x = point.x;
  const int64_t y = point.y;
  const int64_t master_width = width;
  const int64_t master_height = height;
  int64_t transformed_x = 0;
  int64_t transformed_y = 0;
  switch (orientation) {
    case DesignOrientation::kN:
      transformed_x = x;
      transformed_y = y;
      break;
    case DesignOrientation::kW:
      transformed_x = -y + master_height;
      transformed_y = x;
      break;
    case DesignOrientation::kS:
      transformed_x = -x + master_width;
      transformed_y = -y + master_height;
      break;
    case DesignOrientation::kE:
      transformed_x = y;
      transformed_y = -x + master_width;
      break;
    case DesignOrientation::kFN:
      transformed_x = -x + master_width;
      transformed_y = y;
      break;
    case DesignOrientation::kFS:
      transformed_x = x;
      transformed_y = -y + master_height;
      break;
    case DesignOrientation::kFW:
      transformed_x = y;
      transformed_y = x;
      break;
    case DesignOrientation::kFE:
      transformed_x = -y + master_height;
      transformed_y = -x + master_width;
      break;
    default:
      throw std::invalid_argument("physical geometry has an invalid orientation");
  }
  return checkedPoint(transformed_x + origin.x, transformed_y + origin.y);
}

template <typename Transform>
[[nodiscard]] Rect transformRectangle(Rect rectangle, Transform&& transform)
{
  const std::array corners{std::invoke(transform, Point{.x = rectangle.ll_x, .y = rectangle.ll_y}),
                           std::invoke(transform, Point{.x = rectangle.ll_x, .y = rectangle.ur_y}),
                           std::invoke(transform, Point{.x = rectangle.ur_x, .y = rectangle.ll_y}),
                           std::invoke(transform, Point{.x = rectangle.ur_x, .y = rectangle.ur_y})};
  Rect result{.ll_x = corners.front().x, .ll_y = corners.front().y, .ur_x = corners.front().x, .ur_y = corners.front().y};
  for (const auto corner : corners) {
    result.ll_x = std::min(result.ll_x, corner.x);
    result.ll_y = std::min(result.ll_y, corner.y);
    result.ur_x = std::max(result.ur_x, corner.x);
    result.ur_y = std::max(result.ur_y, corner.y);
  }
  return result;
}

template <typename Transform>
void visitGeometry(const DomainGeometryStorage& storage, std::span<const GeometryShapeId> ids, TechLayerId layer,
                   PhysicalGeometrySource source, ShapeAttributes attributes, Transform&& transform, const PhysicalGeometryVisitor& visitor)
{
  for (const auto id : ids) {
    const auto kind = storage.geometryRegistry().shape(id).kind;
    if (kind == GeometryShapeKind::kRectangle && visitor.rectangle) {
      const auto& rectangle = storage.rectangle(id);
      PhysicalLayerRect shape{.layer = layer,
                              .rectangle = rectangle.rectangle,
                              .source = source,
                              .flags = attributes.flags,
                              .mask = attributes.mask,
                              .spacing = attributes.spacing,
                              .design_rule_width = attributes.design_rule_width};
      if constexpr (!std::is_same_v<std::remove_cvref_t<Transform>, IdentityTransform>)
        shape.rectangle = transformRectangle(rectangle.rectangle, transform);
      visitor.rectangle(shape);
    } else if (kind == GeometryShapeKind::kPolygon && visitor.polygon) {
      const auto& polygon = storage.polygon(id);
      PhysicalLayerPolygon shape{.layer = layer,
                                 .points = polygon.points,
                                 .source = source,
                                 .flags = attributes.flags,
                                 .mask = attributes.mask,
                                 .spacing = attributes.spacing,
                                 .design_rule_width = attributes.design_rule_width};
      if constexpr (std::is_same_v<std::remove_cvref_t<Transform>, IdentityTransform>) {
        visitor.polygon(shape);
      } else {
        std::vector<Point> points;
        points.reserve(polygon.points.size());
        for (const auto point : polygon.points) {
          points.push_back(std::invoke(transform, point));
        }
        shape.points = points;
        visitor.polygon(shape);
      }
    }
  }
}

template <typename Transform>
void visitDesignGeometry(const GeometryRegistry& registry, std::span<const GeometryShapeId> rectangles,
                         std::span<const GeometryShapeId> polygons, PhysicalGeometrySource source, Transform&& transform,
                         const PhysicalGeometryVisitor& visitor)
{
  if (visitor.rectangle) {
    for (const auto id : rectangles) {
      const auto& rectangle = registry.get<DesignViaRectangle>(id);
      visitor.rectangle(PhysicalLayerRect{.layer = rectangle.layer,
                                          .rectangle = transformRectangle(rectangle.rectangle, transform),
                                          .source = source,
                                          .mask = rectangle.mask});
    }
  }
  if (visitor.polygon) {
    for (const auto id : polygons) {
      const auto& polygon = registry.get<DesignViaPolygon>(id);
      std::vector<Point> points;
      points.reserve(polygon.points.size());
      for (const auto point : polygon.points) {
        points.push_back(std::invoke(transform, point));
      }
      visitor.polygon(PhysicalLayerPolygon{.layer = polygon.layer, .points = points, .source = source, .mask = polygon.mask});
    }
  }
}

template <typename Transform>
void visitGeneratedDesignViaGeometry(const DesignGeneratedVia& via, Transform&& transform, const PhysicalGeometryVisitor& visitor)
{
  if (!visitor.rectangle) {
    return;
  }

  // Match OpenDB's DEF via boxes: center the cut array, then offset each metal enclosure independently.
  const uint64_t width
      = static_cast<uint64_t>(via.column_count) * via.cut_size_x + static_cast<uint64_t>(via.column_count - 1u) * via.cut_spacing_x;
  const uint64_t height
      = static_cast<uint64_t>(via.row_count) * via.cut_size_y + static_cast<uint64_t>(via.row_count - 1u) * via.cut_spacing_y;
  if (width > std::numeric_limits<uint32_t>::max() || height > std::numeric_limits<uint32_t>::max()) {
    throw std::overflow_error("generated via geometry exceeds int32 coordinate range");
  }

  const int64_t min_x = -static_cast<int64_t>(width / 2u);
  const int64_t min_y = -static_cast<int64_t>(height / 2u);
  const int64_t max_x = min_x + static_cast<int64_t>(width);
  const int64_t max_y = min_y + static_cast<int64_t>(height);
  const int64_t origin_x = (via.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u ? via.origin.x : 0;
  const int64_t origin_y = (via.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u ? via.origin.y : 0;

  const auto emit = [&](TechLayerId layer, int64_t ll_x, int64_t ll_y, int64_t ur_x, int64_t ur_y) {
    const Rect rectangle{checkedCoordinate(ll_x), checkedCoordinate(ll_y), checkedCoordinate(ur_x), checkedCoordinate(ur_y)};
    visitor.rectangle(PhysicalLayerRect{
        .layer = layer, .rectangle = transformRectangle(rectangle, transform), .source = PhysicalGeometrySource::kDesignVia});
  };

  const int64_t bottom_offset_x = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.bottom_offset.x : 0;
  const int64_t bottom_offset_y = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.bottom_offset.y : 0;
  emit(TechLayerId{via.bottom_layer.entity()}, min_x - via.bottom_enclosure_x + origin_x + bottom_offset_x,
       min_y - via.bottom_enclosure_y + origin_y + bottom_offset_y, max_x + via.bottom_enclosure_x + origin_x + bottom_offset_x,
       max_y + via.bottom_enclosure_y + origin_y + bottom_offset_y);

  const int64_t step_x = static_cast<int64_t>(via.cut_size_x) + via.cut_spacing_x;
  const int64_t step_y = static_cast<int64_t>(via.cut_size_y) + via.cut_spacing_y;
  for (uint32_t row = 0; row < via.row_count; ++row) {
    for (uint32_t column = 0; column < via.column_count; ++column) {
      const int64_t x = min_x + origin_x + static_cast<int64_t>(column) * step_x;
      const int64_t y = min_y + origin_y + static_cast<int64_t>(row) * step_y;
      emit(TechLayerId{via.cut_layer.entity()}, x, y, x + via.cut_size_x, y + via.cut_size_y);
    }
  }

  const int64_t top_offset_x = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.top_offset.x : 0;
  const int64_t top_offset_y = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.top_offset.y : 0;
  emit(TechLayerId{via.top_layer.entity()}, min_x - via.top_enclosure_x + origin_x + top_offset_x,
       min_y - via.top_enclosure_y + origin_y + top_offset_y, max_x + via.top_enclosure_x + origin_x + top_offset_x,
       max_y + via.top_enclosure_y + origin_y + top_offset_y);
}

[[nodiscard]] bool isPlacedStatus(DesignPlacementStatus status) noexcept
{
  return status == DesignPlacementStatus::kPlaced || status == DesignPlacementStatus::kFixed || status == DesignPlacementStatus::kCover;
}

[[nodiscard]] TechLayerId layerId(TechConductorLayerRef layer) noexcept
{
  return layer ? layer.layer() : TechLayerId{};
}

void requirePlaced(const DesignInstance& instance)
{
  if (!isPlacedStatus(instance.placement_status)) {
    throw std::invalid_argument("physical geometry requires a placed design instance");
  }
}

template <typename Transform>
void visitMasterPinGeometry(const LibraryStore& library, LibraryMasterPinId pin_id, Transform&& transform,
                            DesignOrientation via_orientation, const PhysicalGeometryVisitor& visitor)
{
  const auto& pin = library.masterPortStorage().masterPin(pin_id);
  for (const auto& clause : pin.layer_clauses) {
    visitGeometry(library.geometryStorage(), clause.geometry, clause.layer, PhysicalGeometrySource::kMasterPort, {}, transform, visitor);
  }
  if (!visitor.via)
    return;
  for (const auto shape : pin.vias) {
    const auto& via = library.geometryRegistry().get<LibraryViaPlacement>(shape);
    visitor.via(PhysicalViaPlacement{.tech_via = via.via,
                                     .design_via = {},
                                     .origin = std::invoke(transform, via.origin),
                                     .orientation = via_orientation,
                                     .source = PhysicalGeometrySource::kMasterPort});
  }
}

template <typename Transform>
void visitMasterObstructionGeometry(const LibraryStore& library, LibraryCellMasterId master, Transform&& transform,
                                    DesignOrientation via_orientation, const PhysicalGeometryVisitor& visitor)
{
  if (!library.cellMasterStorage().hasObs(master))
    return;

  const auto& obstruction = library.cellMasterStorage().obs(master);
  for (const auto& clause : obstruction.layer_clauses) {
    visitGeometry(library.geometryStorage(), clause.geometry, clause.layer, PhysicalGeometrySource::kMasterObstruction,
                  ShapeAttributes{.flags = clause.flags, .spacing = clause.spacing, .design_rule_width = clause.design_rule_width},
                  transform, visitor);
  }
  if (visitor.via) {
    for (const auto shape : obstruction.vias) {
      const auto& via = library.geometryRegistry().get<LibraryViaPlacement>(shape);
      visitor.via(PhysicalViaPlacement{.tech_via = via.via,
                                       .design_via = {},
                                       .origin = transform(via.origin),
                                       .orientation = via_orientation,
                                       .source = PhysicalGeometrySource::kMasterObstruction});
    }
  }
}

}  // namespace

bool PhysicalDesignService::isNetConnectedByAbutment(DesignNetId net) const
{
  const auto& netlist = _design.netlistStorage();
  const auto instance_pins = netlist.instancePins(net);
  if (instance_pins.size() > 2u || !netlist.ioPins(net).empty() || netlist.specialNetWildcard(net) != nullptr) {
    return false;
  }

  bool first_term = true;
  std::vector<Rect> first_pin_boxes;
  for (const auto pin_id : instance_pins) {
    const auto& pin = netlist.instancePin(pin_id);
    const auto& instance = netlist.instance(pin.instance);
    const auto& term = _library.masterTermStorage().masterTerm(pin.master_term);
    const auto& master = _library.cellMasterStorage().cellMaster(term.master);
    if (master.type != LibraryCellMasterType::kBlock && master.type != LibraryCellMasterType::kBlockBlackbox
        && master.type != LibraryCellMasterType::kBlockSoft) {
      return false;
    }

    bool overlaps_first_term = false;
    if (isPlacedStatus(instance.placement_status)) {
      forEachPlacedInstancePinGeometry(
          pin_id,
          PhysicalGeometryVisitor{.rectangle =
                                      [&](const PhysicalLayerRect& shape) {
                                        if (overlaps_first_term) {
                                          return;
                                        }
                                        if (layerKind(shape.layer) != GeometryLayerKind::kRouting) {
                                          return;
                                        }
                                        if (first_term) {
                                          first_pin_boxes.push_back(shape.rectangle);
                                          return;
                                        }
                                        for (const auto first_pin_box : first_pin_boxes) {
                                          if (shape.rectangle.intersects(first_pin_box)) {
                                            overlaps_first_term = true;
                                            return;
                                          }
                                        }
                                      },
                                  .polygon =
                                      [&](const PhysicalLayerPolygon& shape) {
                                        if (!overlaps_first_term && layerKind(shape.layer) == GeometryLayerKind::kRouting) {
                                          throw std::logic_error("routing master-port polygons are unsupported by net abutment detection");
                                        }
                                      }});
    }
    if (overlaps_first_term) {
      return true;
    }
    first_term = false;
  }
  return false;
}

bool PhysicalDesignService::isPlaced(DesignInstanceId instance) const
{
  return isPlacedStatus(_design.netlistStorage().instance(instance).placement_status);
}

Point PhysicalDesignService::placeInstanceMasterPoint(DesignInstanceId instance_id, Point point) const
{
  const auto& instance = _design.netlistStorage().instance(instance_id);
  requirePlaced(instance);
  const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
  return placeMasterPoint(point, instance.origin, instance.orientation, master.width, master.height);
}

void PhysicalDesignService::forEachMasterPinGeometry(LibraryMasterPinId pin, const PhysicalGeometryVisitor& visitor) const
{
  visitMasterPinGeometry(_library, pin, IdentityTransform{}, DesignOrientation::kN, visitor);
}

void PhysicalDesignService::forEachPlacedInstanceMasterPinGeometry(DesignInstanceTermId iterm_id, LibraryMasterPinId pin_id,
                                                                   const PhysicalGeometryVisitor& visitor) const
{
  const auto& netlist = _design.netlistStorage();
  const auto& iterm = netlist.instancePin(iterm_id);
  const auto& instance = netlist.instance(iterm.instance);
  requirePlaced(instance);
  const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
  const auto& term = _library.masterTermStorage().masterTerm(iterm.master_term);
  const auto& pin = _library.masterPortStorage().masterPin(pin_id);
  if (term.master != instance.master || pin.term != iterm.master_term) {
    throw std::logic_error("placed instance master pin does not belong to its instance term");
  }

  const auto transform = [&instance, &master](Point point) {
    return placeMasterPoint(point, instance.origin, instance.orientation, master.width, master.height);
  };
  visitMasterPinGeometry(_library, pin_id, transform, instance.orientation, visitor);
}

void PhysicalDesignService::forEachPlacedInstancePinGeometry(DesignInstancePinId pin_id, const PhysicalGeometryVisitor& visitor) const
{
  const auto& netlist = _design.netlistStorage();
  const auto& pin = netlist.instancePin(pin_id);
  const auto& instance = netlist.instance(pin.instance);
  requirePlaced(instance);
  const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
  const auto& term = _library.masterTermStorage().masterTerm(pin.master_term);
  if (term.master != instance.master) {
    throw std::logic_error("design instance pin does not belong to its instance master");
  }

  const auto transform = [&instance, &master](Point point) {
    return placeMasterPoint(point, instance.origin, instance.orientation, master.width, master.height);
  };
  for (const auto port_id : term.ports) {
    visitMasterPinGeometry(_library, port_id, transform, instance.orientation, visitor);
  }
}

void PhysicalDesignService::forEachBlockPinGeometry(DesignBlockPinId pin_id, const PhysicalGeometryVisitor& visitor) const
{
  const auto& pin = _design.netlistStorage().blockPin(pin_id);
  const auto& geometry = _design.geometryRegistry();
  const bool has_placement = (pin.flags & DesignIoPinPortFlag::kHasPlacement) != 0u;
  const Point origin = has_placement ? pin.origin : Point{};
  const DesignOrientation orientation = has_placement ? pin.orientation : DesignOrientation::kN;
  const auto transform = [origin, orientation](Point point) { return transformAroundOrigin(point, origin, orientation); };
  for (const auto id : pin.rectangles) {
    const auto& rectangle = geometry.get<DesignPinRectangle>(id);
    if (visitor.rectangle) {
      visitor.rectangle(PhysicalLayerRect{.layer = rectangle.layer,
                                          .rectangle = transformRectangle(rectangle.rectangle, transform),
                                          .source = PhysicalGeometrySource::kIoPin,
                                          .flags = rectangle.flags,
                                          .mask = rectangle.mask,
                                          .spacing = rectangle.spacing,
                                          .design_rule_width = rectangle.design_rule_width});
    }
  }
  if (visitor.polygon) {
    for (const auto id : pin.polygons) {
      const auto& polygon = geometry.get<DesignPinPolygon>(id);
      std::vector<Point> points;
      points.reserve(polygon.points.size());
      for (const auto point : polygon.points) {
        points.push_back(transform(point));
      }
      visitor.polygon(PhysicalLayerPolygon{.layer = polygon.layer,
                                           .points = points,
                                           .source = PhysicalGeometrySource::kIoPin,
                                           .flags = polygon.flags,
                                           .mask = polygon.mask,
                                           .spacing = polygon.spacing,
                                           .design_rule_width = polygon.design_rule_width});
    }
  }
  if (visitor.via) {
    for (const auto id : pin.vias) {
      const auto& via = geometry.get<DesignPinVia>(id);
      visitor.via(PhysicalViaPlacement{.tech_via = via.tech_via,
                                       .design_via = via.design_via,
                                       .origin = transform(via.origin),
                                       .orientation = orientation,
                                       .source = PhysicalGeometrySource::kIoPin,
                                       .flags = via.flags,
                                       .top_mask = via.top_mask,
                                       .cut_mask = via.cut_mask,
                                       .bottom_mask = via.bottom_mask});
    }
  }
}

void PhysicalDesignService::forEachIoPinGeometry(DesignIoPinId pin_id, const PhysicalGeometryVisitor& visitor) const
{
  _design.netlistStorage().forEachBlockPin(
      pin_id, [this, &visitor](DesignBlockPinId block_pin, const DesignBlockPin&) { forEachBlockPinGeometry(block_pin, visitor); });
}

void PhysicalDesignService::forEachMasterObstructionGeometry(LibraryCellMasterId master, const PhysicalGeometryVisitor& visitor) const
{
  visitMasterObstructionGeometry(_library, master, IdentityTransform{}, DesignOrientation::kN, visitor);
}

void PhysicalDesignService::forEachPlacedMasterObstructionGeometry(DesignInstanceId instance_id,
                                                                   const PhysicalGeometryVisitor& visitor) const
{
  const auto& instance = _design.netlistStorage().instance(instance_id);
  requirePlaced(instance);
  const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
  const auto transform = [&instance, &master](Point point) {
    return placeMasterPoint(point, instance.origin, instance.orientation, master.width, master.height);
  };
  visitMasterObstructionGeometry(_library, instance.master, transform, instance.orientation, visitor);
}

void PhysicalDesignService::forEachRoutingBlockage(const RoutingBlockageVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  const auto view = _design.designRegistry().registry().view<const DesignBlockage>();
  view.each([&visitor](const auto entity, const DesignBlockage& blockage) {
    if (blockage.kind == DesignBlockageKind::kRouting) {
      visitor(DesignBlockageId{entity}, blockage);
    }
  });
}

void PhysicalDesignService::forEachRoutingBlockageGeometry(DesignBlockageId blockage_id, const PhysicalGeometryVisitor& visitor) const
{
  const auto& blockage = _design.constraintStorage().blockage(blockage_id);
  if (blockage.kind != DesignBlockageKind::kRouting) {
    throw std::invalid_argument("physical routing blockage geometry requires a routing blockage");
  }
  const auto identity = [](Point point) { return point; };
  const auto layer = TechLayerId{blockage.layer.entity()};
  const auto& geometry = _design.geometryRegistry();
  if (visitor.rectangle) {
    for (const auto id : blockage.rectangles) {
      const auto& rectangle = geometry.get<GeometryRectangle>(id);
      visitor.rectangle(PhysicalLayerRect{.layer = layer,
                                          .rectangle = transformRectangle(rectangle.rectangle, identity),
                                          .source = PhysicalGeometrySource::kRoutingBlockage,
                                          .flags = blockage.flags,
                                          .mask = blockage.mask,
                                          .spacing = blockage.spacing,
                                          .design_rule_width = blockage.design_rule_width});
    }
  }
  if (visitor.polygon) {
    for (const auto id : blockage.polygons) {
      const auto& polygon = geometry.get<GeometryPolygon>(id);
      visitor.polygon(PhysicalLayerPolygon{.layer = layer,
                                           .points = polygon.points,
                                           .source = PhysicalGeometrySource::kRoutingBlockage,
                                           .flags = blockage.flags,
                                           .mask = blockage.mask,
                                           .spacing = blockage.spacing,
                                           .design_rule_width = blockage.design_rule_width});
    }
  }
}

void PhysicalDesignService::forEachDesignVia(const DesignViaVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  const auto view = _design.designRegistry().registry().view<const DesignVia>();
  view.each([&visitor](const auto entity, const DesignVia& via) { visitor(DesignViaId{entity}, via); });
}

void PhysicalDesignService::forEachTechViaGeometry(TechViaMasterId via, const PhysicalGeometryVisitor& visitor) const
{
  forEachTechViaGeometry(via, {}, DesignOrientation::kN, visitor);
}

void PhysicalDesignService::forEachTechViaGeometry(TechViaMasterId via, Point origin, DesignOrientation orientation,
                                                   const PhysicalGeometryVisitor& visitor) const
{
  const auto& storage = _tech.viaMasterStorage();
  const auto& geometry = storage.geometry(via);
  const auto transform = [origin, orientation](Point point) { return transformAroundOrigin(point, origin, orientation); };
  const auto visit_layer = [&](TechLayerId layer, std::span<const GeometryShapeId> ids) {
    if (layer) {
      visitGeometry(_tech.geometryStorage(), ids, layer, PhysicalGeometrySource::kTechVia, {}, transform, visitor);
    }
  };
  visit_layer(layerId(geometry.bottom_layer), geometry.bottom_geometry);
  visit_layer(TechLayerId{geometry.cut_layer.entity()}, geometry.cut_geometry);
  visit_layer(layerId(geometry.top_layer), geometry.top_geometry);
}

void PhysicalDesignService::forEachDesignViaGeometry(DesignViaId via, const PhysicalGeometryVisitor& visitor) const
{
  forEachDesignViaGeometry(via, {}, DesignOrientation::kN, visitor);
}

void PhysicalDesignService::forEachDesignViaGeometry(DesignViaId via, Point origin, DesignOrientation orientation,
                                                     const PhysicalGeometryVisitor& visitor) const
{
  const auto& value = _design.routingStorage().via(via);
  const auto transform = [origin, orientation](Point point) { return transformAroundOrigin(point, origin, orientation); };
  if ((value.flags & DesignViaFlag::kGenerated) != 0u) {
    visitGeneratedDesignViaGeometry(value.generated, transform, visitor);
    return;
  }
  visitDesignGeometry(_design.geometryRegistry(), value.rectangles, value.polygons, PhysicalGeometrySource::kDesignVia, transform, visitor);
}

}  // namespace eccdb
