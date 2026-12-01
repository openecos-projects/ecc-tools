// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

#include "design/geometry/DesignGeometryComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "tech/TechRegistry.h"
#include "tech/common/TechLayerTypes.h"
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

Point checkedPoint(int64_t x, int64_t y)
{
  const auto point = checkedRect(x, y, x, y);
  return {.x = point.ll_x, .y = point.ll_y};
}

Point transformPoint(Point point, Point origin, DesignOrientation orientation)
{
  const int64_t x = point.x;
  const int64_t y = point.y;
  int64_t transformed_x = 0;
  int64_t transformed_y = 0;
  switch (orientation) {
    case DesignOrientation::kN: transformed_x = x; transformed_y = y; break;
    case DesignOrientation::kS: transformed_x = -x; transformed_y = -y; break;
    case DesignOrientation::kE: transformed_x = y; transformed_y = -x; break;
    case DesignOrientation::kW: transformed_x = -y; transformed_y = x; break;
    case DesignOrientation::kFN: transformed_x = -x; transformed_y = y; break;
    case DesignOrientation::kFS: transformed_x = x; transformed_y = -y; break;
    case DesignOrientation::kFE: transformed_x = -y; transformed_y = -x; break;
    case DesignOrientation::kFW: transformed_x = y; transformed_y = x; break;
    default: throw std::invalid_argument("wire VIA orientation is invalid");
  }
  return checkedPoint(transformed_x + origin.x, transformed_y + origin.y);
}

Rect orientedBounds(Rect rectangle, Point origin, DesignOrientation orientation)
{
  const std::array<Point, 4> corners{transformPoint({rectangle.ll_x, rectangle.ll_y}, origin, orientation),
                                     transformPoint({rectangle.ll_x, rectangle.ur_y}, origin, orientation),
                                     transformPoint({rectangle.ur_x, rectangle.ll_y}, origin, orientation),
                                     transformPoint({rectangle.ur_x, rectangle.ur_y}, origin, orientation)};
  int64_t min_x = corners.front().x;
  int64_t min_y = corners.front().y;
  int64_t max_x = corners.front().x;
  int64_t max_y = corners.front().y;
  for (const auto corner : corners) {
    min_x = std::min<int64_t>(min_x, corner.x);
    min_y = std::min<int64_t>(min_y, corner.y);
    max_x = std::max<int64_t>(max_x, corner.x);
    max_y = std::max<int64_t>(max_y, corner.y);
  }
  return checkedRect(min_x, min_y, max_x, max_y);
}

Rect offsetRect(Rect rectangle, int64_t dx, int64_t dy)
{
  return checkedRect(static_cast<int64_t>(rectangle.ll_x) + dx, static_cast<int64_t>(rectangle.ll_y) + dy,
                     static_cast<int64_t>(rectangle.ur_x) + dx, static_cast<int64_t>(rectangle.ur_y) + dy);
}

Rect polygonBounds(std::span<const Point> points)
{
  if (points.empty()) {
    throw std::invalid_argument("via polygon has no points");
  }
  int64_t min_x = points.front().x;
  int64_t min_y = points.front().y;
  int64_t max_x = points.front().x;
  int64_t max_y = points.front().y;
  for (const auto point : points) {
    min_x = std::min<int64_t>(min_x, point.x);
    min_y = std::min<int64_t>(min_y, point.y);
    max_x = std::max<int64_t>(max_x, point.x);
    max_y = std::max<int64_t>(max_y, point.y);
  }
  return checkedRect(min_x, min_y, max_x, max_y);
}

bool isTechnologyLayer(const TechRegistry::registry_type& tech, TechLayerId layer)
{
  return layer && tech.valid(layer.entity()) && tech.all_of<TechLayerInfo>(layer.entity());
}

bool visitTechViaGeometry(const GeometryRegistry& geometry_registry, const TechRegistry::registry_type& tech,
                          TechLayerId layer, std::span<const GeometryShapeId> ids, Point origin,
                          DesignOrientation orientation, const DesignRoutingStorage::ViaLayerBoundsVisitor& visitor)
{
  if (!isTechnologyLayer(tech, layer)) {
    return false;
  }
  bool emitted = false;
  for (const auto id : ids) {
    if (const auto* rectangle = geometry_registry.tryGet<GeometryRectangle>(id); rectangle != nullptr) {
      visitor(layer, orientedBounds(rectangle->rectangle, origin, orientation));
      emitted = true;
      continue;
    }
    if (const auto* polygon = geometry_registry.tryGet<GeometryPolygon>(id); polygon != nullptr) {
      visitor(layer, orientedBounds(polygonBounds(polygon->points), origin, orientation));
      emitted = true;
      continue;
    }
    // Technology VIA IDs belong to a separate geometry registry. Never try
    // the design registry as a fallback: the matching raw entity value may
    // describe unrelated design geometry.
    return false;
  }
  return emitted;
}

bool visitGeneratedDesignVia(const DesignGeneratedVia& via, Point origin, DesignOrientation orientation,
                             const DesignRoutingStorage::ViaLayerBoundsVisitor& visitor)
{
  if (via.row_count == 0u || via.column_count == 0u || via.cut_size_x <= 0 || via.cut_size_y <= 0
      || via.cut_spacing_x < 0 || via.cut_spacing_y < 0 || via.bottom_enclosure_x < 0 || via.bottom_enclosure_y < 0
      || via.top_enclosure_x < 0 || via.top_enclosure_y < 0) {
    return false;
  }
  const uint64_t array_width = static_cast<uint64_t>(via.column_count) * static_cast<uint64_t>(via.cut_size_x)
                               + static_cast<uint64_t>(via.column_count - 1u) * static_cast<uint64_t>(via.cut_spacing_x);
  const uint64_t array_height = static_cast<uint64_t>(via.row_count) * static_cast<uint64_t>(via.cut_size_y)
                                + static_cast<uint64_t>(via.row_count - 1u) * static_cast<uint64_t>(via.cut_spacing_y);
  const int64_t min_x = -static_cast<int64_t>(array_width / 2u);
  const int64_t min_y = -static_cast<int64_t>(array_height / 2u);
  const int64_t max_x = min_x + static_cast<int64_t>(array_width);
  const int64_t max_y = min_y + static_cast<int64_t>(array_height);
  const int64_t origin_x = (via.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u ? via.origin.x : 0;
  const int64_t origin_y = (via.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u ? via.origin.y : 0;
  const int64_t bottom_offset_x = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.bottom_offset.x : 0;
  const int64_t bottom_offset_y = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.bottom_offset.y : 0;
  const int64_t top_offset_x = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.top_offset.x : 0;
  const int64_t top_offset_y = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.top_offset.y : 0;
  const auto emit = [&](TechLayerId layer, int64_t ll_x, int64_t ll_y, int64_t ur_x, int64_t ur_y) {
    if (!layer) {
      return;
    }
    visitor(layer, orientedBounds(checkedRect(ll_x, ll_y, ur_x, ur_y), origin, orientation));
  };

  emit(TechLayerId{via.bottom_layer.entity()}, min_x - via.bottom_enclosure_x + origin_x + bottom_offset_x,
       min_y - via.bottom_enclosure_y + origin_y + bottom_offset_y,
       max_x + via.bottom_enclosure_x + origin_x + bottom_offset_x,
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

  emit(TechLayerId{via.top_layer.entity()}, min_x - via.top_enclosure_x + origin_x + top_offset_x,
       min_y - via.top_enclosure_y + origin_y + top_offset_y,
       max_x + via.top_enclosure_x + origin_x + top_offset_x,
       max_y + via.top_enclosure_y + origin_y + top_offset_y);
  return true;
}

bool visitViaDefinition(const DesignRoutingStorage::registry_type& design, const GeometryRegistry& design_geometry_registry,
                        const GeometryRegistry* tech_geometry_registry, const TechRegistry::registry_type& tech,
                        TechViaMasterId tech_via, DesignViaId design_via, Point origin, DesignOrientation orientation,
                        const DesignRoutingStorage::ViaLayerBoundsVisitor& visitor)
{
  if (tech_via) {
    if (tech_geometry_registry == nullptr || !tech.valid(tech_via.entity()) || !tech.all_of<TechViaGeometry>(tech_via.entity())) {
      return false;
    }
    const auto& geometry = tech.get<const TechViaGeometry>(tech_via.entity());
    bool emitted = false;
    emitted = visitTechViaGeometry(*tech_geometry_registry, tech, geometry.bottom_layer.layer(), geometry.bottom_geometry,
                                   origin, orientation, visitor)
              || emitted;
    emitted = visitTechViaGeometry(*tech_geometry_registry, tech, TechLayerId{geometry.cut_layer.entity()}, geometry.cut_geometry,
                                   origin, orientation, visitor)
              || emitted;
    emitted = visitTechViaGeometry(*tech_geometry_registry, tech, geometry.top_layer.layer(), geometry.top_geometry,
                                   origin, orientation, visitor)
              || emitted;
    return emitted;
  }
  if (!design_via || !design.valid(design_via.entity()) || !design.all_of<DesignVia>(design_via.entity())) {
    return false;
  }
  const auto& definition = design.get<const DesignVia>(design_via.entity());
  if ((definition.flags & DesignViaFlag::kGenerated) != 0u) {
    return visitGeneratedDesignVia(definition.generated, origin, orientation, visitor);
  }

  bool emitted = false;
  for (const auto id : definition.rectangles) {
    const auto* rectangle = design_geometry_registry.tryGet<DesignViaRectangle>(id);
    if (rectangle == nullptr || !isTechnologyLayer(tech, rectangle->layer)) {
      return false;
    }
    visitor(rectangle->layer, orientedBounds(rectangle->rectangle, origin, orientation));
    emitted = true;
  }
  for (const auto id : definition.polygons) {
    const auto* polygon = design_geometry_registry.tryGet<DesignViaPolygon>(id);
    if (polygon == nullptr || !isTechnologyLayer(tech, polygon->layer)) {
      return false;
    }
    visitor(polygon->layer, orientedBounds(polygonBounds(polygon->points), origin, orientation));
    emitted = true;
  }
  return emitted;
}

struct ViaRoutingLayers
{
  TechRoutingLayerId first;
  TechRoutingLayerId second;
};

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

std::optional<ViaRoutingLayers> routingLayersForVia(const DesignRoutingStorage::registry_type& design,
                                                     const GeometryRegistry& geometry_registry,
                                                     const TechRegistry::registry_type& tech,
                                                     const DesignWireVia& via)
{
  if (via.tech_via) {
    if (!tech.valid(via.tech_via.entity()) || !tech.all_of<TechViaGeometry>(via.tech_via.entity())) {
      return std::nullopt;
    }
    const auto& geometry = tech.get<const TechViaGeometry>(via.tech_via.entity());
    if (geometry.bottom_layer.kind != TechConductorLayerKind::kRouting
        || geometry.top_layer.kind != TechConductorLayerKind::kRouting) {
      return std::nullopt;
    }
    return ViaRoutingLayers{.first = TechRoutingLayerId{geometry.bottom_layer.entity},
                            .second = TechRoutingLayerId{geometry.top_layer.entity}};
  }
  if (!via.design_via || !design.valid(via.design_via.entity()) || !design.all_of<DesignVia>(via.design_via.entity())) {
    return std::nullopt;
  }
  const auto& definition = design.get<const DesignVia>(via.design_via.entity());
  if ((definition.flags & DesignViaFlag::kGenerated) != 0u) {
    return ViaRoutingLayers{.first = definition.generated.bottom_layer, .second = definition.generated.top_layer};
  }
  std::array<TechRoutingLayerId, 2> layers{};
  std::size_t count = 0u;
  for (const auto id : definition.rectangles) {
    const auto* rectangle = geometry_registry.tryGet<DesignViaRectangle>(id);
    if (rectangle == nullptr) {
      return std::nullopt;
    }
    appendRoutingLayer(tech, rectangle->layer, layers, count);
  }
  for (const auto id : definition.polygons) {
    const auto* polygon = geometry_registry.tryGet<DesignViaPolygon>(id);
    if (polygon == nullptr) {
      return std::nullopt;
    }
    appendRoutingLayer(tech, polygon->layer, layers, count);
  }
  if (count != 2u) {
    return std::nullopt;
  }
  return ViaRoutingLayers{.first = layers[0], .second = layers[1]};
}

Rect generatedDesignViaBounds(const DesignGeneratedVia& via)
{
  if (via.row_count == 0u || via.column_count == 0u || via.cut_size_x <= 0 || via.cut_size_y <= 0
      || via.cut_spacing_x < 0 || via.cut_spacing_y < 0 || via.bottom_enclosure_x < 0 || via.bottom_enclosure_y < 0
      || via.top_enclosure_x < 0 || via.top_enclosure_y < 0) {
    throw std::invalid_argument("generated design via geometry is invalid");
  }
  const uint64_t array_width = static_cast<uint64_t>(via.column_count) * static_cast<uint64_t>(via.cut_size_x)
                               + static_cast<uint64_t>(via.column_count - 1u) * static_cast<uint64_t>(via.cut_spacing_x);
  const uint64_t array_height = static_cast<uint64_t>(via.row_count) * static_cast<uint64_t>(via.cut_size_y)
                                + static_cast<uint64_t>(via.row_count - 1u) * static_cast<uint64_t>(via.cut_spacing_y);
  const int64_t min_x = -static_cast<int64_t>(array_width / 2u);
  const int64_t min_y = -static_cast<int64_t>(array_height / 2u);
  const int64_t max_x = min_x + static_cast<int64_t>(array_width);
  const int64_t max_y = min_y + static_cast<int64_t>(array_height);
  const int64_t origin_x = (via.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u ? via.origin.x : 0;
  const int64_t origin_y = (via.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u ? via.origin.y : 0;
  const int64_t bottom_x = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.bottom_offset.x : 0;
  const int64_t bottom_y = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.bottom_offset.y : 0;
  const int64_t top_x = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.top_offset.x : 0;
  const int64_t top_y = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0u ? via.top_offset.y : 0;
  const Rect bottom = checkedRect(min_x - via.bottom_enclosure_x + origin_x + bottom_x,
                                  min_y - via.bottom_enclosure_y + origin_y + bottom_y,
                                  max_x + via.bottom_enclosure_x + origin_x + bottom_x,
                                  max_y + via.bottom_enclosure_y + origin_y + bottom_y);
  const Rect cut = checkedRect(min_x + origin_x, min_y + origin_y, max_x + origin_x, max_y + origin_y);
  const Rect top = checkedRect(min_x - via.top_enclosure_x + origin_x + top_x,
                               min_y - via.top_enclosure_y + origin_y + top_y,
                               max_x + via.top_enclosure_x + origin_x + top_x,
                               max_y + via.top_enclosure_y + origin_y + top_y);
  return bottom.united(cut).united(top);
}

Rect fixedDesignViaBounds(const GeometryRegistry& geometry_registry, const DesignVia& via)
{
  std::optional<Rect> result;
  const auto append = [&result](Rect rectangle) {
    result = result.has_value() ? result->united(rectangle) : rectangle;
  };
  for (const auto id : via.rectangles) {
    const auto* rectangle = geometry_registry.tryGet<DesignViaRectangle>(id);
    if (rectangle == nullptr) {
      throw std::invalid_argument("design via has an invalid rectangle geometry ID");
    }
    append(rectangle->rectangle);
  }
  for (const auto id : via.polygons) {
    const auto* polygon = geometry_registry.tryGet<DesignViaPolygon>(id);
    if (polygon == nullptr) {
      throw std::invalid_argument("design via has an invalid polygon geometry ID");
    }
    if (polygon->points.empty()) {
      continue;
    }
    int64_t min_x = polygon->points.front().x;
    int64_t min_y = polygon->points.front().y;
    int64_t max_x = polygon->points.front().x;
    int64_t max_y = polygon->points.front().y;
    for (const auto point : polygon->points) {
      min_x = std::min<int64_t>(min_x, point.x);
      min_y = std::min<int64_t>(min_y, point.y);
      max_x = std::max<int64_t>(max_x, point.x);
      max_y = std::max<int64_t>(max_y, point.y);
    }
    append(checkedRect(min_x, min_y, max_x, max_y));
  }
  if (!result.has_value()) {
    throw std::invalid_argument("design via has no physical geometry");
  }
  return *result;
}

Rect viaBounds(const DesignRoutingStorage::registry_type& design, const GeometryRegistry& geometry_registry,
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
                                                                   : fixedDesignViaBounds(geometry_registry, definition);
  }
  auto result = orientedBounds(local, shape.origin.position, shape.via.orientation);
  if ((shape.via.flags & DesignWireViaFlag::kHasArray) == 0u) {
    return result;
  }
  if (shape.via.rows == 0u || shape.via.columns == 0u) {
    throw std::invalid_argument("route VIA array dimensions are invalid");
  }
  const int64_t last_x = static_cast<int64_t>(shape.via.step_x) * static_cast<int64_t>(shape.via.columns - 1u);
  const int64_t last_y = static_cast<int64_t>(shape.via.step_y) * static_cast<int64_t>(shape.via.rows - 1u);
  return result.united(offsetRect(result, std::min<int64_t>(0, last_x), std::min<int64_t>(0, last_y)))
      .united(offsetRect(result, std::max<int64_t>(0, last_x), std::max<int64_t>(0, last_y)));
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

Rect DesignRoutingStorage::shapeBoundingBox(ShapeHandle id) const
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
          return viaBounds(_registry, _geometry_registry, _tech_registry.registry(), geometry);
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
  return viaBounds(_registry, _geometry_registry, _tech_registry.registry(),
                   DesignRouteVia{.origin = {.position = origin},
                                   .via = {.tech_via = tech_via, .design_via = design_via, .orientation = orientation}});
}

bool DesignRoutingStorage::forEachViaLayerBounds(ShapeHandle id, const ViaLayerBoundsVisitor& visitor, bool array_envelope) const
{
  if (!visitor || (id.isCompactWire() ? !contains(id) : !_geometry_registry.contains(id))) return false;
  const auto kind = id.isCompactWire() ? GeometryShapeKind::kVia : _geometry_registry.shape(id).kind;
  const auto& tech = _tech_registry.registry();
  const auto visit_definition = [&](TechViaMasterId tech_via, DesignViaId design_via, Point origin,
                                    DesignOrientation orientation, const ViaLayerBoundsVisitor& callback) {
    return visitViaDefinition(_registry, _geometry_registry, _tech_geometry_registry, tech, tech_via, design_via,
                              origin, orientation, callback);
  };

  switch (kind) {
    case GeometryShapeKind::kVia: {
      if (!id.isCompactWire()) return false;
      const auto wire_id = shapeWire(id);
      const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
      if (wireOrderKind(owner.order[id.orderIndex()]) != RoutePrimitiveKind::kVia) return false;
      const auto route_shape = owner.decode(wire_id, id.orderIndex(), 0);
      const auto* route_via = std::get_if<DesignRouteVia>(&route_shape.geometry);
      if (route_via == nullptr) {
        return false;
      }
      if ((route_via->via.flags & DesignWireViaFlag::kHasArray) == 0u) {
        return visit_definition(route_via->via.tech_via, route_via->via.design_via, route_via->origin.position,
                                route_via->via.orientation, visitor);
      }
      if (route_via->via.rows == 0u || route_via->via.columns == 0u) {
        return false;
      }
      const auto visit_at = [&](uint32_t row, uint32_t column) {
        const auto origin
            = checkedPoint(static_cast<int64_t>(route_via->origin.position.x) + static_cast<int64_t>(column) * route_via->via.step_x,
                           static_cast<int64_t>(route_via->origin.position.y) + static_cast<int64_t>(row) * route_via->via.step_y);
        return visit_definition(route_via->via.tech_via, route_via->via.design_via, origin, route_via->via.orientation, visitor);
      };
      if (array_envelope) {
        // Unioning the two extreme placements covers every translated
        // occurrence, regardless of the signs of the array steps.
        const auto first = visit_at(0, 0);
        const auto last = visit_at(route_via->via.rows - 1, route_via->via.columns - 1);
        return first || last;
      }
      bool emitted = false;
      for (uint32_t row = 0; row < route_via->via.rows; ++row) {
        for (uint32_t column = 0; column < route_via->via.columns; ++column) {
          emitted = visit_at(row, column) || emitted;
        }
      }
      return emitted;
    }
    case GeometryShapeKind::kNetVia: {
      const auto* via = _geometry_registry.tryGet<DesignGeometryNetVia>(id);
      if (via == nullptr || via->origins.empty()) {
        return false;
      }
      bool emitted = false;
      for (const auto origin : via->origins) {
        emitted = visit_definition(via->tech_via, via->design_via, origin, via->orientation, visitor) || emitted;
      }
      return emitted;
    }
    case GeometryShapeKind::kPinVia: {
      const auto& metadata = _geometry_registry.shape(id);
      const auto* via = _geometry_registry.tryGet<DesignPinVia>(id);
      if (via == nullptr || metadata.owner.domain != GeometryOwnerDomain::kDesignBlockPin) {
        return false;
      }
      const auto entity = static_cast<DesignEntity>(metadata.owner.value);
      if (!_registry.valid(entity)) {
        return false;
      }
      const auto* pin = _registry.try_get<const DesignBlockPin>(entity);
      if (pin == nullptr) {
        return false;
      }
      const ViaLayerBoundsVisitor place_pin_via = [pin, &visitor](TechLayerId layer, Rect bounds) {
        visitor(layer, orientedBounds(bounds, pin->origin, pin->orientation));
      };
      return visit_definition(via->tech_via, via->design_via, via->origin, DesignOrientation::kN, place_pin_via);
    }
    default: return false;
  }
}

void DesignRoutingStorage::setTechnologyGeometryRegistry(const GeometryRegistry* tech_geometry_registry) noexcept
{
  if (_tech_geometry_registry == tech_geometry_registry) {
    return;
  }
  _tech_geometry_registry = tech_geometry_registry;
  markGeometryChanged();
}

TechRoutingLayerId DesignRoutingStorage::viaExitLayer(TechRoutingLayerId layer, const DesignWireVia& via) const
{
  const auto layers = routingLayersForVia(_registry, _geometry_registry, _tech_registry.registry(), via);
  if (!layers.has_value()) {
    return layer;
  }
  if (layer == layers->first) {
    return layers->second;
  }
  if (layer == layers->second) {
    return layers->first;
  }
  throw std::invalid_argument("wire VIA does not touch its routing layer");
}

void DesignRoutingStorage::normalizeVia(TechRoutingLayerId layer, DesignRouteVia& via) const
{
  const auto& tech = _tech_registry.registry();
  const auto layers = routingLayersForVia(_registry, _geometry_registry, tech, via.via);
  auto expected = layer;
  if (layers && layer == layers->first) expected = layers->second;
  else if (layers && layer == layers->second) expected = layers->first;
  if (!via.exit_layer) via.exit_layer = expected;
  else if (!isRoutingLayer(tech, via.exit_layer)) throw std::invalid_argument("route VIA exit layer is invalid");
  else if (layers && via.exit_layer != expected) throw std::invalid_argument("route VIA exit layer is inconsistent");
}

}  // namespace eccdb
