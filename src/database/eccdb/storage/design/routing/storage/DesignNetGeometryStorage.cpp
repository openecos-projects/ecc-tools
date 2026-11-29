// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include <algorithm>
#include <stdexcept>

#include "design/geometry/DesignGeometryComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "tech/TechRegistry.h"
#include "tech/common/TechLayerTypes.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {
namespace {

bool isValidNetGeometryStatus(DesignWireStatus status)
{
  return status == DesignWireStatus::kRouted || status == DesignWireStatus::kFixed || status == DesignWireStatus::kCover
         || status == DesignWireStatus::kShield;
}

void validateNetGeometryOptions(DesignWireStatus status, uint32_t flags, uint32_t mask, const std::string& shield_net,
                                const std::string& shape)
{
  constexpr uint32_t kKnownFlags = DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape;
  const bool has_mask = (flags & DesignNetGeometryFlag::kHasMask) != 0u;
  const bool has_shape = (flags & DesignNetGeometryFlag::kHasShape) != 0u;
  if (!isValidNetGeometryStatus(status) || (flags & ~kKnownFlags) != 0u || has_mask != (mask != 0u) || has_shape == shape.empty()
      || (status == DesignWireStatus::kShield) == shield_net.empty()) {
    throw std::invalid_argument("standalone net geometry options are inconsistent");
  }
}

}  // namespace

DesignNetGeometry& DesignRoutingStorage::ensureNetGeometry(DesignNetId net)
{
  if (!_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design Net id");
  }
  if (!_registry.all_of<DesignSpecialNet>(net.entity())) {
    throw std::invalid_argument("standalone geometry requires a SPECIALNET owner");
  }
  return _registry.get_or_emplace<DesignNetGeometry>(net.entity());
}

DesignNetGeometry* DesignRoutingStorage::netGeometry(DesignNetId net)
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design net id");
  }
  return _registry.try_get<DesignNetGeometry>(net.entity());
}

bool DesignRoutingStorage::pruneEmptyNetGeometry(DesignNetId net)
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design net id");
  }
  auto* relation = _registry.try_get<DesignNetGeometry>(net.entity());
  if (relation == nullptr || !relation->shapes.empty()) {
    return false;
  }
  _registry.remove<DesignNetGeometry>(net.entity());
  markGeometryChanged();
  return true;
}

void DesignRoutingStorage::setNetGeometry(DesignNetId net, DesignNetGeometry geometry)
{
  validateNetGeometry(net, geometry);

  // A net relation owns the lifetime of its standalone geometry entities. Do
  // not leave the previous SPECIALNET payloads orphaned when a DEF import or
  // an editor replaces the relation. IDs that are retained by the new
  // relation remain alive, which also makes a no-op replacement cheap.
  if (const auto* previous = _registry.try_get<const DesignNetGeometry>(net.entity()); previous != nullptr) {
    for (const auto id : previous->shapes) {
      if (std::find(geometry.shapes.begin(), geometry.shapes.end(), id) == geometry.shapes.end()) {
        static_cast<void>(_geometry_registry.destroy(id));
      }
    }
  }
  _registry.emplace_or_replace<DesignNetGeometry>(net.entity(), std::move(geometry));
  markGeometryChanged();
}


const DesignNetGeometry* DesignRoutingStorage::netGeometry(DesignNetId net) const
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design net id");
  }
  return _registry.try_get<const DesignNetGeometry>(net.entity());
}

void DesignRoutingStorage::validateNetShape(const DesignNetRectangle& rectangle) const
{
  const auto& tech = _tech_registry.registry();
  validateNetGeometryOptions(rectangle.route_status, rectangle.flags, rectangle.mask, rectangle.shield_net, rectangle.shape);
  if (!rectangle.layer || !tech.valid(rectangle.layer.entity())
      || !tech.all_of<TechLayerInfo, TechRoutingLayer>(rectangle.layer.entity()) || !rectangle.rectangle.hasArea()) {
    throw std::invalid_argument("standalone net rectangle is invalid");
  }
}

void DesignRoutingStorage::validateNetShape(const DesignNetPolygon& polygon) const
{
  const auto& tech = _tech_registry.registry();
  validateNetGeometryOptions(polygon.route_status, polygon.flags, polygon.mask, polygon.shield_net, polygon.shape);
  if (!polygon.layer || !tech.valid(polygon.layer.entity())
      || !tech.all_of<TechLayerInfo, TechRoutingLayer>(polygon.layer.entity()) || polygon.points.size() < 3u) {
    throw std::invalid_argument("standalone net polygon is invalid");
  }
}

void DesignRoutingStorage::validateNetShape(const DesignNetVia& via) const
{
  const auto& tech = _tech_registry.registry();
  validateNetGeometryOptions(via.route_status, via.flags, via.top_mask || via.cut_mask || via.bottom_mask,
                             via.shield_net, via.shape);
  const bool has_tech_via = static_cast<bool>(via.tech_via);
  const bool has_design_via = static_cast<bool>(via.design_via);
  if (has_tech_via == has_design_via || via.origins.empty() || !isValidDesignOrientation(via.orientation)
      || (has_tech_via && (!tech.valid(via.tech_via.entity()) || !tech.all_of<TechViaMaster>(via.tech_via.entity())))
      || (has_design_via && !contains(via.design_via))) {
    throw std::invalid_argument("standalone net VIA is invalid");
  }
}

void DesignRoutingStorage::validateNetGeometry(DesignNetId net, const DesignNetGeometry& geometry) const
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet, DesignSpecialNet>(net.entity())) {
    throw std::invalid_argument("standalone net geometry requires a valid SPECIALNET owner");
  }
  if (geometry.shapes.empty()) {
    throw std::invalid_argument("standalone net geometry cannot be empty");
  }

  for (const auto id : geometry.shapes) {
    if (!_geometry_registry.contains(id)) {
      throw std::invalid_argument("SPECIALNET references a missing geometry entity");
    }
    const auto& metadata = _geometry_registry.shape(id);
    const auto expected_owner = designNetOwner(net);
    if (metadata.owner.domain != expected_owner.domain || metadata.owner.value != expected_owner.value) {
      throw std::invalid_argument("SPECIALNET geometry owner relation is inconsistent");
    }
    switch (metadata.kind) {
      case GeometryShapeKind::kRectangle: {
        const auto* rectangle = _geometry_registry.tryGet<DesignGeometryRectangle>(id);
        if (rectangle == nullptr) {
          throw std::invalid_argument("SPECIALNET rectangle payload is missing");
        }
        validateNetShape(*rectangle);
        break;
      }
      case GeometryShapeKind::kPolygon: {
        const auto* polygon = _geometry_registry.tryGet<DesignGeometryPolygon>(id);
        if (polygon == nullptr) {
          throw std::invalid_argument("SPECIALNET polygon payload is missing");
        }
        validateNetShape(*polygon);
        break;
      }
      case GeometryShapeKind::kNetVia: {
        const auto* via = _geometry_registry.tryGet<DesignGeometryNetVia>(id);
        if (via == nullptr) {
          throw std::invalid_argument("SPECIALNET VIA payload is missing");
        }
        validateNetShape(*via);
        break;
      }
      default:
        throw std::invalid_argument("SPECIALNET relation contains a non-standalone geometry kind");
    }
  }
}

}  // namespace eccdb
