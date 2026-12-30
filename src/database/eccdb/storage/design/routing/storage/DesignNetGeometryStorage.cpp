// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include <algorithm>
#include <stdexcept>
#include <type_traits>
#include <variant>

#include "design/routing/via/ViaReference.h"
#include "design/netlist/model/NetlistComponents.h"
#include "tech/TechRegistry.h"
#include "tech/layer/TechLayerTypes.h"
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

template <class Payload>
DesignNetShapeId DesignRoutingStorage::appendNetPayload(DesignNetId net, Payload value)
{
  const auto write = designRegistry().writeGuard();
  if (!_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design Net id");
  }
  if (!_registry.all_of<DesignSpecialNet>(net.entity())) {
    throw std::invalid_argument("standalone geometry requires a SPECIALNET owner");
  }
  validateNetShape(value);
  auto& owner = _registry.get_or_emplace<DesignNetGeometry>(net.entity());
  if (owner.next_shape_id == UINT64_MAX) throw std::overflow_error("SPECIALNET geometry record IDs are exhausted");
  const DesignNetShapeId id{owner.next_shape_id};
  owner.shapes.push_back({.id = id, .shape = std::move(value)});
  ++owner.next_shape_id;
  markGeometryChanged();
  return id;
}

DesignNetShapeId DesignRoutingStorage::appendNetShape(DesignNetId net, DesignNetRectangle value)
{
  return appendNetPayload(net, std::move(value));
}

DesignNetShapeId DesignRoutingStorage::appendNetShape(DesignNetId net, DesignNetPolygon value)
{
  return appendNetPayload(net, std::move(value));
}

DesignNetShapeId DesignRoutingStorage::appendNetShape(DesignNetId net, DesignNetVia value)
{
  return appendNetPayload(net, std::move(value));
}

bool DesignRoutingStorage::destroyNetShape(DesignNetId net, DesignNetShapeId id)
{
  const auto write = designRegistry().writeGuard();
  if (!_registry.valid(net.entity()) || !_registry.all_of<DesignNet, DesignSpecialNet>(net.entity())) {
    return false;
  }
  auto* relation = _registry.try_get<DesignNetGeometry>(net.entity());
  if (relation == nullptr) {
    return false;
  }
  const auto record = std::ranges::lower_bound(relation->shapes, id.value, {}, [](const auto& shape) { return shape.id.value; });
  if (record == relation->shapes.end() || record->id != id) return false;
  relation->shapes.erase(record);
  markGeometryChanged();
  return true;
}

void DesignRoutingStorage::clearNetGeometry(DesignNetId net)
{
  const auto write = designRegistry().writeGuard();
  if (netGeometry(net)) {
    _registry.get<DesignNetGeometry>(net.entity()).shapes.clear();
    markGeometryChanged();
  }
}

const DesignNetGeometry* DesignRoutingStorage::netGeometry(DesignNetId net) const
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design net id");
  }
  const auto* geometry = _registry.try_get<const DesignNetGeometry>(net.entity());
  return geometry && !geometry->shapes.empty() ? geometry : nullptr;
}

std::span<const DesignNetGeometryRecord> DesignRoutingStorage::netShapes(DesignNetId net) const
{
  const auto* geometry = netGeometry(net);
  return geometry ? std::span<const DesignNetGeometryRecord>{geometry->shapes} : std::span<const DesignNetGeometryRecord>{};
}

void DesignRoutingStorage::forEachNetWireShape(DesignNetId net, const NetWireShapeVisitor& visitor) const
{
  if (!visitor) return;
  forEachWire(net, [&](DesignWireId wire_id, const DesignWire& wire) {
    forEachShape(wire_id, [&](DesignRouteShapeId id, const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) {
      visitor(wire_id, wire, id, shape, attributes);
    });
  });
}

void DesignRoutingStorage::forEachNetGeometry(DesignNetId net, const NetGeometryVisitor& visitor) const
{
  for (const auto& record : netShapes(net)) {
    std::visit([&](const auto& value) {
      using Value = std::remove_cvref_t<decltype(value)>;
      if constexpr (std::is_same_v<Value, DesignNetRectangle>) {
        if (visitor.rectangle) visitor.rectangle(value);
      } else if constexpr (std::is_same_v<Value, DesignNetPolygon>) {
        if (visitor.polygon) visitor.polygon(value);
      } else if constexpr (std::is_same_v<Value, DesignNetVia>) {
        if (visitor.via) visitor.via(value);
      }
    }, record.shape);
  }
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
  if (via.origins.empty() || !isValidDesignOrientation(via.orientation)
      || !detail::hasValidViaReference(_registry, tech, via.tech_via, via.design_via)) {
    throw std::invalid_argument("standalone net VIA is invalid");
  }
}

void DesignRoutingStorage::validateNetGeometry(DesignNetId net, const DesignNetGeometry& geometry) const
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet, DesignSpecialNet>(net.entity())) {
    throw std::invalid_argument("standalone net geometry requires a valid SPECIALNET owner");
  }
  uint64_t previous_id = 0;
  bool first = true;
  for (const auto& record : geometry.shapes) {
    if (!record.id || record.id.value >= geometry.next_shape_id || (!first && record.id.value <= previous_id)) {
      throw std::invalid_argument("SPECIALNET geometry record IDs are invalid or unordered");
    }
    std::visit([this](const auto& value) { validateNetShape(value); }, record.shape);
    previous_id = record.id.value;
    first = false;
  }
}

}  // namespace eccdb
