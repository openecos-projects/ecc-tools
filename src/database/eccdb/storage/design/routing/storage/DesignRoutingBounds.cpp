// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/RouteViaArray.h"
#include "design/routing/via/GeneratedViaGeometry.h"
#include "design/routing/via/ViaReference.h"
#include "design/GeometryTransform.h"
#include "tech/TechRegistry.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {
namespace {

Rect checkedRect(int64_t ll_x, int64_t ll_y, int64_t ur_x, int64_t ur_y)
{
  const auto checked = [](int64_t value) -> int32_t {
    if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
      throw std::overflow_error("wire shape coordinate exceeds int32 range");
    }
    return static_cast<int32_t>(value);
  };
  return Rect{.ll_x = checked(ll_x), .ll_y = checked(ll_y), .ur_x = checked(ur_x), .ur_y = checked(ur_y)};
}

Rect polygonBounds(std::span<const Point> points)
{
  if (points.empty()) {
    throw std::invalid_argument("via polygon has no points");
  }
  return pointBounds(points);
}

bool isTechnologyLayer(const TechRegistry::registry_type& tech, TechLayerId layer)
{
  return layer && tech.valid(layer.entity()) && tech.all_of<TechLayerInfo>(layer.entity());
}

bool visitTechViaGeometry(const TechRegistry::registry_type& tech,
                          TechLayerId layer, const PlanarGeometry& geometry, Point origin,
                          DesignOrientation orientation, const DesignRoutingStorage::ViaLayerBoundsVisitor& visitor)
{
  if (!isTechnologyLayer(tech, layer)) {
    return false;
  }
  bool emitted = false;
  for (const auto rectangle : geometry.rects) {
    visitor(layer, placeOrientedRect(rectangle, origin, orientation));
    emitted = true;
  }
  for (const auto& polygon : geometry.polygons) {
    visitor(layer, placeOrientedRect(polygonBounds(polygon.points), origin, orientation));
    emitted = true;
  }
  return emitted;
}

bool visitGeneratedDesignVia(const DesignGeneratedVia& via, Point origin, DesignOrientation orientation,
                             const DesignRoutingStorage::ViaLayerBoundsVisitor& visitor, bool cut_envelope)
{
  if (!detail::hasValidGeneratedViaDimensions(via)) return false;
  detail::visitGeneratedViaRectangles(via, cut_envelope, [&](TechLayerId layer, Rect local) {
    if (layer) visitor(layer, placeOrientedRect(local, origin, orientation));
  });
  return true;
}

bool visitViaDefinition(const DesignRoutingStorage::registry_type& design,
                        const TechRegistry::registry_type& tech,
                        TechViaMasterId tech_via, DesignViaId design_via, Point origin, DesignOrientation orientation,
                        const DesignRoutingStorage::ViaLayerBoundsVisitor& visitor, bool cut_envelope)
{
  if (tech_via) {
    if (!tech.valid(tech_via.entity()) || !tech.all_of<TechViaGeometry>(tech_via.entity())) {
      return false;
    }
    const auto& geometry = tech.get<const TechViaGeometry>(tech_via.entity());
    bool emitted = false;
    emitted = visitTechViaGeometry(tech, geometry.bottom_layer.layer(), geometry.bottom_geometry,
                                   origin, orientation, visitor)
              || emitted;
    emitted = visitTechViaGeometry(tech, TechLayerId{geometry.cut_layer.entity()}, geometry.cut_geometry,
                                   origin, orientation, visitor)
              || emitted;
    emitted = visitTechViaGeometry(tech, geometry.top_layer.layer(), geometry.top_geometry,
                                   origin, orientation, visitor)
              || emitted;
    return emitted;
  }
  if (!design_via || !design.valid(design_via.entity()) || !design.all_of<DesignVia>(design_via.entity())) {
    return false;
  }
  const auto& definition = design.get<const DesignVia>(design_via.entity());
  if ((definition.flags & DesignViaFlag::kGenerated) != 0u) {
    return visitGeneratedDesignVia(definition.generated, origin, orientation, visitor, cut_envelope);
  }

  bool emitted = false;
  for (const auto& rectangle : definition.rectangles) {
    if (!isTechnologyLayer(tech, rectangle.layer)) {
      return false;
    }
    visitor(rectangle.layer, placeOrientedRect(rectangle.rectangle, origin, orientation));
    emitted = true;
  }
  for (const auto& polygon : definition.polygons) {
    if (!isTechnologyLayer(tech, polygon.layer)) {
      return false;
    }
    visitor(polygon.layer, placeOrientedRect(polygonBounds(polygon.points), origin, orientation));
    emitted = true;
  }
  return emitted;
}

bool isRoutingLayer(const TechRegistry::registry_type& tech, TechRoutingLayerId layer)
{
  return layer && tech.valid(layer.entity()) && tech.all_of<TechLayerInfo, TechRoutingLayer>(layer.entity());
}

void appendRoutingLayer(const TechRegistry::registry_type& tech, TechLayerId layer,
                        std::array<TechRoutingLayerId, 2>& layers, std::size_t& count)
{
  const TechRoutingLayerId routing_layer{layer.entity()};
  if (!isRoutingLayer(tech, routing_layer)) {
    return;
  }
  if (count > layers.size()) {
    return;
  }
  for (std::size_t index = 0; index < count; ++index) {
    if (layers[index] == routing_layer) {
      return;
    }
  }
  if (count < layers.size()) {
    layers[count++] = routing_layer;
  } else {
    count = layers.size() + 1u;
  }
}

std::optional<std::array<TechRoutingLayerId, 2>> routingLayersForVia(const DesignRoutingStorage::registry_type& design,
                                                                   const TechRegistry::registry_type& tech,
                                                                   TechViaMasterId tech_via, DesignViaId design_via)
{
  if (tech_via) {
    if (design_via || !tech.valid(tech_via.entity()) || !tech.all_of<TechViaGeometry>(tech_via.entity())) {
      return std::nullopt;
    }
    const auto& geometry = tech.get<const TechViaGeometry>(tech_via.entity());
    if (geometry.bottom_layer.kind != TechConductorLayerKind::kRouting
        || geometry.top_layer.kind != TechConductorLayerKind::kRouting) {
      return std::nullopt;
    }
    return std::array{TechRoutingLayerId{geometry.bottom_layer.entity}, TechRoutingLayerId{geometry.top_layer.entity}};
  }
  if (!detail::containsVia(design, design_via)) {
    return std::nullopt;
  }
  const auto& definition = design.get<const DesignVia>(design_via.entity());
  if ((definition.flags & DesignViaFlag::kGenerated) != 0u) {
    return std::array{definition.generated.bottom_layer, definition.generated.top_layer};
  }
  std::array<TechRoutingLayerId, 2> layers{};
  std::size_t count = 0u;
  for (const auto& rectangle : definition.rectangles) {
    appendRoutingLayer(tech, rectangle.layer, layers, count);
  }
  for (const auto& polygon : definition.polygons) {
    appendRoutingLayer(tech, polygon.layer, layers, count);
  }
  if (count != 2u) {
    return std::nullopt;
  }
  return layers;
}

Rect generatedDesignViaBounds(const DesignGeneratedVia& via)
{
  Rect result{1, 1, 0, 0};
  detail::visitGeneratedViaRectangles(via, true, [&](TechLayerId, Rect local) {
    result = result.united(local);
  });
  return result;
}

Rect fixedDesignViaBounds(const DesignVia& via)
{
  std::optional<Rect> result;
  const auto append = [&result](Rect rectangle) {
    result = result.has_value() ? result->united(rectangle) : rectangle;
  };
  for (const auto& rectangle : via.rectangles) {
    append(rectangle.rectangle);
  }
  for (const auto& polygon : via.polygons) {
    if (polygon.points.empty()) {
      continue;
    }
    append(pointBounds(polygon.points));
  }
  if (!result.has_value()) {
    throw std::invalid_argument("design via has no physical geometry");
  }
  return *result;
}

Rect viaBounds(const DesignRoutingStorage::registry_type& design,
               const TechRegistry::registry_type& tech, const DesignRouteVia& shape)
{
  Rect local;
  if (shape.via.tech_via) {
    if (!tech.valid(shape.via.tech_via.entity()) || !tech.all_of<TechViaGeometry>(shape.via.tech_via.entity())) {
      throw std::invalid_argument("route VIA references an invalid technology geometry");
    }
    local = tech.get<const TechViaGeometry>(shape.via.tech_via.entity()).bounding_box;
  } else {
    if (!shape.via.design_via || !design.valid(shape.via.design_via.entity()) || !design.all_of<DesignVia>(shape.via.design_via.entity())) {
      throw std::invalid_argument("route VIA references an invalid design geometry");
    }
    const auto& definition = design.get<const DesignVia>(shape.via.design_via.entity());
    local = (definition.flags & DesignViaFlag::kGenerated) != 0u ? generatedDesignViaBounds(definition.generated)
                                                                   : fixedDesignViaBounds(definition);
  }
  Rect result{1, 1, 0, 0};
  forEachRouteViaOrigin(shape, [&](Point origin) {
    result = result.united(placeOrientedRect(local, origin, shape.via.orientation));
  }, true);
  return result;
}

int32_t defaultSegmentWidth(const DesignRoutingStorage::registry_type& design, const TechRegistry::registry_type& tech,
                            const DesignRouteShape& shape)
{
  const auto& owner = design.get<const DesignWire>(shape.wire.entity());
  const auto& net = design.get<const DesignNet>(owner.net.entity());
  if (net.design_non_default_rule && design.valid(net.design_non_default_rule.entity())
      && design.all_of<DesignNonDefaultRule>(net.design_non_default_rule.entity())) {
    const auto& rule = design.get<const DesignNonDefaultRule>(net.design_non_default_rule.entity());
    for (const auto& layer_rule : rule.layer_rules) {
      if (layer_rule.layer.entity() == shape.layer.entity() && layer_rule.width > 0) {
        return layer_rule.width;
      }
    }
  }
  if (net.non_default_rule && tech.valid(net.non_default_rule.entity())
      && tech.all_of<TechNdrRoutingRules>(net.non_default_rule.entity())) {
    const auto& rules = tech.get<const TechNdrRoutingRules>(net.non_default_rule.entity()).values;
    for (const auto& layer_rule : rules) {
      if (layer_rule.layer == shape.layer && layer_rule.width > 0) {
        return layer_rule.width;
      }
    }
  }
  // The current technology model has no distinct wrong-direction width.
  return tech.get<const TechRoutingLayer>(shape.layer.entity()).width;
}

Rect segmentBounds(const DesignRoutingStorage::registry_type& design, const DesignRouteShape& shape, int32_t width)
{
  const auto& segment = std::get<DesignRouteSegment>(shape.geometry);
  const int64_t lower_half = static_cast<int64_t>(width) / 2;
  const int64_t upper_half = static_cast<int64_t>(width) - lower_half;
  const int64_t begin_x = segment.begin.position.x;
  const int64_t begin_y = segment.begin.position.y;
  const int64_t end_x = segment.end.position.x;
  const int64_t end_y = segment.end.position.y;
  // Manhattan DEF SPECIALNETS default to flush endpoints, even without SHAPE.
  // An explicit endpoint extension overrides that default, including on STRIPE
  // and FOLLOWPIN paths. Regular NETS default to a half-width extension.
  const auto& wire = design.get<const DesignWire>(shape.wire.entity());
  const bool truncated = design.all_of<DesignSpecialNet>(wire.net.entity()) && (begin_x == end_x || begin_y == end_y);
  const bool begin_has_extension = truncated || (segment.begin.flags & DesignWirePointFlag::kHasExtension) != 0u;
  const bool end_has_extension = truncated || (segment.end.flags & DesignWirePointFlag::kHasExtension) != 0u;
  const int64_t begin_extension = (segment.begin.flags & DesignWirePointFlag::kHasExtension) != 0u ? segment.begin.extension : 0;
  const int64_t end_extension = (segment.end.flags & DesignWirePointFlag::kHasExtension) != 0u ? segment.end.extension : 0;
  if (begin_y == end_y && begin_x != end_x) {
    const int64_t left = begin_x < end_x ? begin_x - (begin_has_extension ? begin_extension : lower_half)
                                         : end_x - (end_has_extension ? end_extension : lower_half);
    const int64_t right = begin_x < end_x ? end_x + (end_has_extension ? end_extension : upper_half)
                                          : begin_x + (begin_has_extension ? begin_extension : upper_half);
    return checkedRect(left, begin_y - lower_half, right, begin_y + upper_half);
  } else if (begin_x == end_x && begin_y != end_y) {
    const int64_t bottom = begin_y < end_y ? begin_y - (begin_has_extension ? begin_extension : lower_half)
                                           : end_y - (end_has_extension ? end_extension : lower_half);
    const int64_t top = begin_y < end_y ? end_y + (end_has_extension ? end_extension : upper_half)
                                        : begin_y + (begin_has_extension ? begin_extension : upper_half);
    return checkedRect(begin_x - lower_half, bottom, begin_x + upper_half, top);
  }
  // A diagonal square cap extends in both X and Y. Include its default
  // half-width as well as any explicit extension in the broad-phase bounds.
  // A zero-length segment remains the canonical width x width patch.
  const auto diagonal_extension = begin_x == end_x && begin_y == end_y ? int64_t{0}
      : std::max<int64_t>({0, begin_has_extension ? begin_extension : upper_half,
                             end_has_extension ? end_extension : upper_half});
  return checkedRect(std::min(begin_x, end_x) - lower_half - diagonal_extension,
                     std::min(begin_y, end_y) - lower_half - diagonal_extension,
                     std::max(begin_x, end_x) + upper_half + diagonal_extension,
                     std::max(begin_y, end_y) + upper_half + diagonal_extension);
}

}  // namespace

int32_t DesignRoutingStorage::segmentWidth(const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) const
{
  if ((shape.flags & DesignWirePathFlag::kHasWidth) == 0u) {
    return defaultSegmentWidth(_registry, _tech_registry.registry(), shape);
  }
  if (attributes == nullptr) {
    throw std::invalid_argument("route Shape width is missing");
  }
  return attributes->width;
}

Rect DesignRoutingStorage::shapeBoundingBox(DesignRouteShapeId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid route Shape id");
  }
  const auto wire_id = shapeWire(id);
  const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
  const auto value = owner.decode(wire_id, id.orderIndex(), 0);
  const auto* attributes = owner.attributes(id.orderIndex());
  return std::visit(
      [&](const auto& geometry) -> Rect {
        using Geometry = std::remove_cvref_t<decltype(geometry)>;
        if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
          return segmentBounds(_registry, value, segmentWidth(value, attributes));
        } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
          return viaBounds(_registry, _tech_registry.registry(), geometry);
        } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
          return geometry.rectangle;
        } else {
          return checkedRect(geometry.point.position.x, geometry.point.position.y, geometry.point.position.x,
                             geometry.point.position.y);
        }
      },
      value.geometry);
}

Rect DesignRoutingStorage::viaPlacementBounds(TechViaMasterId tech_via, DesignViaId design_via,
                                              Point origin, DesignOrientation orientation) const
{
  return viaBounds(_registry, _tech_registry.registry(),
                   DesignRouteVia{.origin = {.position = origin},
                                   .via = {.tech_via = tech_via, .design_via = design_via, .orientation = orientation}});
}

bool DesignRoutingStorage::forEachViaLayerBounds(DesignRouteShapeId id, const ViaLayerBoundsVisitor& visitor, bool array_envelope) const
{
  if (!visitor || !contains(id)) return false;
  const auto wire_id = shapeWire(id);
  const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
  if (wireOrderKind(owner.order[id.orderIndex()]) != RoutePrimitiveKind::kVia) return false;
  const auto route_shape = owner.decode(wire_id, id.orderIndex(), 0);
  const auto* route_via = std::get_if<DesignRouteVia>(&route_shape.geometry);
  if (route_via == nullptr) return false;

  const auto& tech = _tech_registry.registry();
  const auto visit_at = [&](Point origin) {
    return visitViaDefinition(_registry, tech, route_via->via.tech_via, route_via->via.design_via,
                              origin, route_via->via.orientation, visitor, array_envelope);
  };
  if ((route_via->via.flags & DesignWireViaFlag::kHasArray) != 0u
      && (route_via->via.rows == 0u || route_via->via.columns == 0u)) return false;
  bool emitted = false;
  forEachRouteViaOrigin(*route_via, [&](Point origin) { emitted = visit_at(origin) || emitted; }, array_envelope);
  return emitted;
}

bool DesignRoutingStorage::forEachViaLayerBounds(const DesignNetVia& via, const ViaLayerBoundsVisitor& visitor, bool envelope) const
{
  if (!visitor || via.origins.empty()) return false;
  bool emitted = false;
  for (const auto origin : via.origins) {
    emitted = visitViaDefinition(_registry, _tech_registry.registry(), via.tech_via, via.design_via,
                                 origin, via.orientation, visitor, envelope) || emitted;
  }
  return emitted;
}

std::optional<std::array<TechRoutingLayerId, 2>> DesignRoutingStorage::viaRoutingLayers(TechViaMasterId tech_via,
                                                                                      DesignViaId design_via) const
{
  return routingLayersForVia(_registry, _tech_registry.registry(), tech_via, design_via);
}

void DesignRoutingStorage::normalizeVia(TechRoutingLayerId layer, DesignRouteVia& via) const
{
  const auto& tech = _tech_registry.registry();
  const auto layers = viaRoutingLayers(via.via.tech_via, via.via.design_via);
  auto expected = layer;
  if (layers && layer == (*layers)[0]) expected = (*layers)[1];
  else if (layers && layer == (*layers)[1]) expected = (*layers)[0];
  if (!via.exit_layer) via.exit_layer = expected;
  else if (!isRoutingLayer(tech, via.exit_layer)) throw std::invalid_argument("route VIA exit layer is invalid");
  else if (layers && via.exit_layer != expected) throw std::invalid_argument("route VIA exit layer is inconsistent");
}

}  // namespace eccdb
