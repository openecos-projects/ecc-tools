// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "geometry/PhysicalDesignService.h"

#include <array>
#include <functional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "design/DesignStore.h"
#include "design/GeometryTransform.h"
#include "design/routing/via/GeneratedViaGeometry.h"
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

template <typename Transform>
[[nodiscard]] Rect transformRectangle(Rect rectangle, Transform&& transform)
{
  const std::array corners{std::invoke(transform, Point{.x = rectangle.ll_x, .y = rectangle.ll_y}),
                           std::invoke(transform, Point{.x = rectangle.ll_x, .y = rectangle.ur_y}),
                           std::invoke(transform, Point{.x = rectangle.ur_x, .y = rectangle.ll_y}),
                           std::invoke(transform, Point{.x = rectangle.ur_x, .y = rectangle.ur_y})};
  return pointBounds(corners);
}

template <typename Transform>
void visitGeometry(const PlanarGeometry& geometry, TechLayerId layer,
                   PhysicalGeometrySource source, ShapeAttributes attributes, Transform&& transform,
                   const PhysicalGeometryVisitor& visitor)
{
  if (visitor.rectangle) {
    for (const auto rectangle : geometry.rects) {
      visitor.rectangle(PhysicalLayerRect{.layer = layer,
                                          .rectangle = transformRectangle(rectangle, transform),
                                          .source = source,
                                          .flags = attributes.flags,
                                          .mask = attributes.mask,
                                          .spacing = attributes.spacing,
                                          .design_rule_width = attributes.design_rule_width});
    }
  }
  if (visitor.polygon) {
    for (const auto& polygon : geometry.polygons) {
      std::vector<Point> points;
      points.reserve(polygon.points.size());
      for (const auto point : polygon.points) {
        points.push_back(std::invoke(transform, point));
      }
      visitor.polygon(PhysicalLayerPolygon{.layer = layer,
                                            .points = points,
                                            .source = source,
                                            .flags = attributes.flags,
                                            .mask = attributes.mask,
                                            .spacing = attributes.spacing,
                                            .design_rule_width = attributes.design_rule_width});
    }
  }
}

template <typename Transform>
void visitDesignGeometry(std::span<const DesignViaRectangle> rectangles,
                         std::span<const DesignViaPolygon> polygons, PhysicalGeometrySource source, Transform&& transform,
                         const PhysicalGeometryVisitor& visitor)
{
  if (visitor.rectangle) {
    for (const auto& rectangle : rectangles) {
      visitor.rectangle(PhysicalLayerRect{.layer = rectangle.layer,
                                          .rectangle = transformRectangle(rectangle.rectangle, transform),
                                          .source = source,
                                          .mask = rectangle.mask});
    }
  }
  if (visitor.polygon) {
    for (const auto& polygon : polygons) {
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

  detail::visitGeneratedViaRectangles(via, false, [&](TechLayerId layer, Rect local) {
    visitor.rectangle(PhysicalLayerRect{.layer = layer,
                                        .rectangle = transformRectangle(local, transform),
                                        .source = PhysicalGeometrySource::kDesignVia});
  });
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
void visitMasterPinGeometry(const LibraryStore& library, LibraryMasterPortId pin_id, Transform&& transform,
                            DesignOrientation via_orientation, const PhysicalGeometryVisitor& visitor)
{
  const auto& pin = library.masterPortStorage().masterPort(pin_id);
  for (const auto& clause : pin.layer_clauses) {
    visitGeometry(clause.geometry, clause.layer, PhysicalGeometrySource::kMasterPort, {}, transform, visitor);
  }
  if (!visitor.via) return;
  for (const auto& via : pin.vias) {
    visitor.via(PhysicalViaPlacement{.tech_via = via.via,
                                     .design_via = {},
                                     .origin = std::invoke(transform, via.origin),
                                     .orientation = via_orientation,
                                     .source = PhysicalGeometrySource::kMasterPort});
  }
}

template <typename Transform>
void visitMasterObstruction(const LibraryStore& library, LibraryCellMasterId master, Transform&& transform,
                            DesignOrientation orientation, const PhysicalGeometryVisitor& visitor)
{
  if (!library.cellMasterStorage().hasObs(master)) return;
  const auto& obstruction = library.cellMasterStorage().obs(master);
  for (const auto& clause : obstruction.layer_clauses) {
    visitGeometry(clause.geometry, clause.layer, PhysicalGeometrySource::kMasterObstruction,
                  ShapeAttributes{.flags = clause.flags,
                                  .spacing = clause.spacing,
                                  .design_rule_width = clause.design_rule_width},
                  transform, visitor);
  }
  if (visitor.via) {
    for (const auto& via : obstruction.vias) {
      visitor.via(PhysicalViaPlacement{.tech_via = via.via,
                                       .design_via = {},
                                       .origin = transform(via.origin),
                                       .orientation = orientation,
                                       .source = PhysicalGeometrySource::kMasterObstruction});
    }
  }
}

}  // namespace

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

void PhysicalDesignService::forEachMasterPinGeometry(LibraryMasterPortId pin, const PhysicalGeometryVisitor& visitor) const
{
  const auto identity = [](Point point) { return point; };
  visitMasterPinGeometry(_library, pin, identity, DesignOrientation::kN, visitor);
}

void PhysicalDesignService::forEachPlacedInstanceMasterPinGeometry(DesignInstanceTermId iterm_id, LibraryMasterPortId pin_id,
                                                                    const PhysicalGeometryVisitor& visitor) const
{
  const auto& netlist = _design.netlistStorage();
  const auto& iterm = netlist.instanceTerm(iterm_id);
  const auto& instance = netlist.instance(iterm.instance);
  requirePlaced(instance);
  const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
  const auto& term = _library.masterTermStorage().masterTerm(iterm.master_term);
  const auto& pin = _library.masterPortStorage().masterPort(pin_id);
  if (term.master != instance.master || pin.term != iterm.master_term) {
    throw std::logic_error("placed instance master pin does not belong to its instance term");
  }

  const auto transform = [&instance, &master](Point point) {
    return placeMasterPoint(point, instance.origin, instance.orientation, master.width, master.height);
  };
  visitMasterPinGeometry(_library, pin_id, transform, instance.orientation, visitor);
}

void PhysicalDesignService::forEachPlacedInstancePinGeometry(DesignInstanceTermId pin_id,
                                                              const PhysicalGeometryVisitor& visitor) const
{
  const auto& netlist = _design.netlistStorage();
  const auto& pin = netlist.instanceTerm(pin_id);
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
  const bool has_placement = (pin.flags & DesignBlockPinFlag::kHasPlacement) != 0u;
  const Point origin = has_placement ? pin.origin : Point{};
  const DesignOrientation orientation = has_placement ? pin.orientation : DesignOrientation::kN;
  const auto transform = [origin, orientation](Point point) { return placeOrientedPoint(point, origin, orientation); };
  for (const auto& rectangle : pin.rectangles) {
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
    for (const auto& polygon : pin.polygons) {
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
    for (const auto& via : pin.vias) {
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

void PhysicalDesignService::forEachIoPinGeometry(DesignBlockTermId pin_id, const PhysicalGeometryVisitor& visitor) const
{
  _design.netlistStorage().forEachBlockPin(pin_id, [this, &visitor](DesignBlockPinId block_pin, const DesignBlockPin&) {
    forEachBlockPinGeometry(block_pin, visitor);
  });
}

void PhysicalDesignService::forEachMasterObstructionGeometry(LibraryCellMasterId master,
                                                              const PhysicalGeometryVisitor& visitor) const
{
  visitMasterObstruction(_library, master, [](Point point) { return point; }, DesignOrientation::kN, visitor);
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
  visitMasterObstruction(_library, instance.master, transform, instance.orientation, visitor);
}

void PhysicalDesignService::forEachRoutingBlockage(const RoutingBlockageVisitor& visitor) const
{
  forEachLayerBlockage(GeometryLayerKind::kRouting, visitor);
}

void PhysicalDesignService::forEachCutBlockage(const RoutingBlockageVisitor& visitor) const
{
  forEachLayerBlockage(GeometryLayerKind::kCut, visitor);
}

void PhysicalDesignService::forEachLayerBlockage(GeometryLayerKind kind, const RoutingBlockageVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  const auto view = _design.designRegistry().registry().view<const DesignBlockage>();
  view.each([&](const auto entity, const DesignBlockage& blockage) {
    if (blockage.kind == DesignBlockageKind::kRouting && layerKind(blockage.layer) == kind) {
      visitor(DesignBlockageId{entity}, blockage);
    }
  });
}

void PhysicalDesignService::forEachRoutingBlockageGeometry(DesignBlockageId blockage_id,
                                                            const PhysicalGeometryVisitor& visitor) const
{
  const auto& blockage = _design.constraintStorage().blockage(blockage_id);
  if (blockage.kind != DesignBlockageKind::kRouting || layerKind(blockage.layer) != GeometryLayerKind::kRouting) {
    throw std::invalid_argument("physical routing blockage geometry requires a routing blockage");
  }
  const auto layer = blockage.layer;
  if (visitor.rectangle) {
    for (const auto rectangle : blockage.geometry.rects) {
      visitor.rectangle(PhysicalLayerRect{.layer = layer,
                                          .rectangle = rectangle,
                                          .source = PhysicalGeometrySource::kRoutingBlockage,
                                          .flags = blockage.flags,
                                          .mask = blockage.mask,
                                          .spacing = blockage.spacing,
                                          .design_rule_width = blockage.design_rule_width});
    }
  }
  if (visitor.polygon) {
    for (const auto& polygon : blockage.geometry.polygons) {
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

void PhysicalDesignService::forEachTechViaGeometry(TechViaMasterId via, const PhysicalGeometryVisitor& visitor) const
{
  forEachTechViaGeometry(via, {}, DesignOrientation::kN, visitor);
}

void PhysicalDesignService::forEachTechViaGeometry(TechViaMasterId via, Point origin, DesignOrientation orientation,
                                                    const PhysicalGeometryVisitor& visitor) const
{
  const auto& storage = _tech.viaMasterStorage();
  const auto& geometry = storage.geometry(via);
  const auto transform = [origin, orientation](Point point) { return placeOrientedPoint(point, origin, orientation); };
  const auto visit_layer = [&](TechLayerId layer, const PlanarGeometry& geometry) {
    if (layer) visitGeometry(geometry, layer, PhysicalGeometrySource::kTechVia, {}, transform, visitor);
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
  const auto transform = [origin, orientation](Point point) { return placeOrientedPoint(point, origin, orientation); };
  if ((value.flags & DesignViaFlag::kGenerated) != 0u) {
    visitGeneratedDesignViaGeometry(value.generated, transform, visitor);
    return;
  }
  visitDesignGeometry(value.rectangles, value.polygons, PhysicalGeometrySource::kDesignVia,
                      transform, visitor);
}

}  // namespace eccdb
