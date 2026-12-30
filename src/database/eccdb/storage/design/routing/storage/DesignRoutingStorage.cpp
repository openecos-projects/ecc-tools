// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "design/routing/via/ViaReference.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/view/DefPathState.h"
#include "tech/TechRegistry.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {
namespace {

constexpr uint32_t kShapeValueFlags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask
                                      | DesignWirePathFlag::kHasTaperRule | DesignWirePathFlag::kHasShape
                                      | DesignWirePathFlag::kHasStyle;
constexpr uint32_t kKnownPathFlags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask | DesignWirePathFlag::kTaper
                                     | DesignWirePathFlag::kHasTaperRule | DesignWirePathFlag::kHasShape
                                     | DesignWirePathFlag::kHasStyle;
constexpr uint32_t kKnownPointFlags = DesignWirePointFlag::kHasExtension | DesignWirePointFlag::kVirtual;
constexpr uint32_t kKnownViaFlags = DesignWireViaFlag::kHasMask | DesignWireViaFlag::kHasArray;
constexpr uint32_t kUnassignedSourcePath = std::numeric_limits<uint32_t>::max();

bool isValidWireStatus(DesignWireStatus status)
{
  switch (status) {
    case DesignWireStatus::kRouted:
    case DesignWireStatus::kFixed:
    case DesignWireStatus::kCover:
    case DesignWireStatus::kShield:
    case DesignWireStatus::kNoShield:
      return true;
  }
  return false;
}

bool hasShapeValueAttributes(uint32_t flags) noexcept
{
  return (flags & kShapeValueFlags) != 0u;
}

void validateWireMetadata(const DesignRoutingStorage::registry_type& registry, const DesignWire& wire)
{
  if (!wire.net || !registry.valid(wire.net.entity()) || !registry.all_of<DesignNet>(wire.net.entity())) {
    throw std::invalid_argument("design wire references an invalid net");
  }
  if (!isValidWireStatus(wire.status) || (wire.status == DesignWireStatus::kShield) == (wire.shield_net == SymbolId::kInvalid)) {
    throw std::invalid_argument("design wire status or shield name is invalid");
  }
}

void validatePointValue(DesignWirePoint point)
{
  const bool has_extension = (point.flags & DesignWirePointFlag::kHasExtension) != 0u;
  const bool is_virtual = (point.flags & DesignWirePointFlag::kVirtual) != 0u;
  if ((point.flags & ~kKnownPointFlags) != 0u || (!has_extension && point.extension != 0) || (has_extension && is_virtual)) {
    throw std::invalid_argument("design wire point extension and flags are inconsistent");
  }
}

void validateWireVia(const DesignRoutingStorage::registry_type& design, const TechRegistry::registry_type& tech,
                     const DesignWireVia& via)
{
  if (!isValidDesignOrientation(via.orientation)) {
    throw std::invalid_argument("design wire via anchor or orientation is invalid");
  }
  const bool has_tech_via = static_cast<bool>(via.tech_via);
  const bool has_design_via = static_cast<bool>(via.design_via);
  if (has_tech_via == has_design_via) {
    throw std::invalid_argument("design wire via must reference exactly one Tech or Design via");
  }
  if (has_tech_via && !detail::containsVia(tech, via.tech_via)) {
    throw std::invalid_argument("design wire references an invalid technology via");
  }
  if (has_design_via && !detail::containsVia(design, via.design_via)) {
    throw std::invalid_argument("design wire references an invalid design via");
  }
  const bool has_mask = (via.flags & DesignWireViaFlag::kHasMask) != 0u;
  const bool has_array = (via.flags & DesignWireViaFlag::kHasArray) != 0u;
  const bool any_mask = via.top_mask != 0u || via.cut_mask != 0u || via.bottom_mask != 0u;
  if ((via.flags & ~kKnownViaFlags) != 0u || has_mask != any_mask || (has_array && (via.rows == 0u || via.columns == 0u))
      || (!has_array && (via.rows != 1u || via.columns != 1u || via.step_x != 0 || via.step_y != 0))) {
    throw std::invalid_argument("design wire via optional fields and flags are inconsistent");
  }
}

std::size_t dynamicStringCapacityBytes(const std::string& value) noexcept
{
  const auto data = reinterpret_cast<uintptr_t>(value.data());
  const auto object = reinterpret_cast<uintptr_t>(&value);
  return data >= object && data < object + sizeof(value) ? 0u : value.capacity() + 1u;
}

void validateShapeValue(const DesignRoutingStorage::registry_type& design, const TechRegistry::registry_type& tech,
                        const DesignWire& wire, const DesignRouteShape& shape,
                        const DesignRouteShapeAttributes* attributes)
{
  if (!shape.layer || !tech.valid(shape.layer.entity()) || !tech.all_of<TechLayerInfo, TechRoutingLayer>(shape.layer.entity())) {
    throw std::invalid_argument("route Shape references an invalid routing layer");
  }
  if (hasShapeValueAttributes(shape.flags) != (attributes != nullptr)) {
    throw std::invalid_argument("route Shape attributes do not match its flags");
  }
  if ((shape.flags & ~kKnownPathFlags) != 0u) {
    throw std::invalid_argument("design wire path flags or points are invalid");
  }
  if (attributes) {
    const auto has = [&](uint32_t flag) { return (shape.flags & flag) != 0u; };
    const bool has_width = has(DesignWirePathFlag::kHasWidth);
    const auto width = attributes->width;
    if (has_width ? width < 0 || (width == 0 && !std::holds_alternative<DesignRouteVia>(shape.geometry)) : width != 0) {
      throw std::invalid_argument("design wire path width and flags are inconsistent");
    }
    if (has(DesignWirePathFlag::kHasMask) != (attributes->mask != 0u)
        || has(DesignWirePathFlag::kHasTaperRule) == attributes->taper_rule.empty()
        || has(DesignWirePathFlag::kHasShape) == attributes->shape.empty()
        || (!has(DesignWirePathFlag::kHasStyle) && attributes->style != 0)) {
      throw std::invalid_argument("design wire path optional fields and flags are inconsistent");
    }
  }

  std::visit([&](const auto& geometry) {
    using Geometry = std::remove_cvref_t<decltype(geometry)>;
    if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
      validatePointValue(geometry.begin);
      validatePointValue(geometry.end);
      if (geometry.end.flags & DesignWirePointFlag::kVirtual) {
        throw std::invalid_argument("a VIRTUAL jump must be a standalone route point, not a segment endpoint");
      }
    } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
      validatePointValue(geometry.origin);
      validateWireVia(design, tech, geometry.via);
    } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
      validatePointValue(geometry.anchor);
      if (!geometry.rectangle.isValid()) {
        throw std::invalid_argument("design wire rectangle anchor or delta is invalid");
      }
      // The absolute patch must be representable as a DEF delta.
      const auto& rect = geometry.rectangle;
      const auto anchor = geometry.anchor.position;
      static_cast<void>(checkedDbu(int64_t{rect.ll_x} - anchor.x));
      static_cast<void>(checkedDbu(int64_t{rect.ll_y} - anchor.y));
      static_cast<void>(checkedDbu(int64_t{rect.ur_x} - anchor.x));
      static_cast<void>(checkedDbu(int64_t{rect.ur_y} - anchor.y));
    } else {
      validatePointValue(geometry.point);
      if ((geometry.point.flags & DesignWirePointFlag::kVirtual) && (shape.flags & DesignWirePathFlag::kHasMask)) {
        throw std::invalid_argument("a VIRTUAL jump cannot carry a routing mask");
      }
    }
  }, shape.geometry);

  const bool special_net = design.all_of<DesignSpecialNet>(wire.net.entity());
  const bool has_width = (shape.flags & DesignWirePathFlag::kHasWidth) != 0u;
  const bool has_shape = (shape.flags & DesignWirePathFlag::kHasShape) != 0u;
  if (special_net != has_width || (!special_net && has_shape)) {
    throw std::invalid_argument("route Shape fields do not match NET or SPECIALNET syntax");
  }
  if (!special_net) {
    if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry);
        via != nullptr && (via->via.flags & DesignWireViaFlag::kHasArray) != 0u) {
      throw std::invalid_argument("VIA arrays are only valid in SPECIALNET Shapes");
    }
  }
}

uint32_t nextSourcePath(const DesignWire& wire)
{
  if (wire.next_source_path == kUnassignedSourcePath) {
    throw std::overflow_error("route Shape source-path ID exceeds uint32 range");
  }
  return wire.next_source_path;
}

void observeSourcePath(DesignWire& wire, uint32_t source_path)
{
  if (source_path == kUnassignedSourcePath) {
    return;
  }
  if (source_path == std::numeric_limits<uint32_t>::max() - 1u) {
    wire.next_source_path = kUnassignedSourcePath;
    return;
  }
  wire.next_source_path = std::max(wire.next_source_path, source_path + 1u);
}

}  // namespace

DesignWireId DesignRoutingStorage::createWire(DesignWire wire)
{
  validateWireMetadata(_registry, wire);
  if (wire.shield_net != SymbolId::kInvalid && !_design_registry.symbols().valid(wire.shield_net)) {
    throw std::invalid_argument("invalid wire shield symbol");
  }
  const auto owner = wire.net;
  auto entity = _registry.create();
  // Keep exhausted slots reserved so a recycled wire can never revive a
  // stale handle. Other registry components still use the full generation.
  while (entt::to_version(entity) > DesignRouteShapeId::kGenerationMask) entity = _registry.create();
  try {
    if (!shapeHandle(DesignWireId{entity}, 0)) throw std::overflow_error("wire ID exceeds compact handle limits");
    _registry.emplace<DesignWire>(entity, std::move(wire));
    _wires_by_net[owner.packed()].emplace_back(entity);
  } catch (...) {
    const auto indexed = _wires_by_net.find(owner.packed());
    if (indexed != _wires_by_net.end() && indexed->second.empty()) {
      _wires_by_net.erase(indexed);
    }
    _registry.destroy(entity);
    throw;
  }
  markGeometryChanged();
  return DesignWireId{entity};
}

DesignRouteShapeId DesignRoutingStorage::shapeHandle(DesignWireId wire, uint32_t index) noexcept
{
  return DesignRouteShapeId::compactWire(entt::to_entity(wire.entity()), entt::to_version(wire.entity()), index);
}

DesignWireId DesignRoutingStorage::shapeWire(DesignRouteShapeId id) noexcept
{
  if (!id.isCompactWire() || id.wireSlot() >= ActiveDesignEntitySchema::entity_mask
      || id.wireGeneration() >= ActiveDesignEntitySchema::version_mask) return {};
  return DesignWireId{entt::entt_traits<DesignEntity>::construct(id.wireSlot(), id.wireGeneration())};
}

void DesignRoutingStorage::appendShape(DesignWire& owner, DesignRouteShape value,
                                       std::optional<DesignRouteShapeAttributes> attributes) const
{
  if (owner.order.size() > DesignRouteShapeId::kOrderMask) throw std::overflow_error("compact wire order is full");
  if (value.source_path == kUnassignedSourcePath) value.source_path = nextSourcePath(owner);
  if (auto* via = std::get_if<DesignRouteVia>(&value.geometry)) {
    normalizeVia(value.layer, *via);
  }
  validateShapeValue(_registry, _tech_registry.registry(), owner, value, attributes ? &*attributes : nullptr);
  owner.store(static_cast<uint32_t>(owner.order.size()), value, std::move(attributes));
  observeSourcePath(owner, value.source_path);
}

DesignRouteShapeId DesignRoutingStorage::createShape(DesignWireId wire_id, DesignRouteShape value,
                                            std::optional<DesignRouteShapeAttributes> attributes)
{
  if (value.wire && value.wire != wire_id) throw std::invalid_argument("route Shape belongs to a different Wire");
  auto& owner = mutableWire(wire_id);
  const auto handle = shapeHandle(wire_id, static_cast<uint32_t>(owner.order.size()));
  appendShape(owner, std::move(value), std::move(attributes));
  markGeometryChanged();
  return handle;
}

void DesignRoutingStorage::updateShape(DesignRouteShapeId id, DesignRouteShape value,
                                      std::optional<DesignRouteShapeAttributes> attributes)
{
  if (!contains(id)) throw std::out_of_range("invalid route Shape id");
  const auto wire_id = shapeWire(id);
  auto& owner = mutableWire(wire_id);
  if (value.wire && value.wire != wire_id) throw std::invalid_argument("route Shape cannot change owner Wire");
  if (value.source_path == kUnassignedSourcePath) value.source_path = owner.sourcePath(id.orderIndex());
  if (auto* via = std::get_if<DesignRouteVia>(&value.geometry)) {
    normalizeVia(value.layer, *via);
  }
  if (!hasShapeValueAttributes(value.flags)) attributes.reset();
  else if (!attributes) {
    if (const auto* existing = owner.attributes(id.orderIndex())) attributes = *existing;
  }
  validateShapeValue(_registry, _tech_registry.registry(), owner, value, attributes ? &*attributes : nullptr);
  owner.store(id.orderIndex(), value, std::move(attributes));
  observeSourcePath(owner, value.source_path);
  markGeometryChanged();
}

void DesignRoutingStorage::applyTranslations(std::span<const RouteTranslation> moves) noexcept
{
  for (const auto& [id, dx, dy] : moves) {
    auto& wire = _registry.get<DesignWire>(shapeWire(id).entity());
    const auto order = wire.order[id.orderIndex()];
    const auto index = wireTypedIndex(order);
    if (wireOrderKind(order) == RoutePrimitiveKind::kSegment) {
      auto& segment = wire.segments[index];
      segment.x0 = static_cast<int32_t>(segment.x0 + dx);
      segment.y0 = static_cast<int32_t>(segment.y0 + dy);
      segment.x1 = static_cast<int32_t>(segment.x1 + dx);
      segment.y1 = static_cast<int32_t>(segment.y1 + dy);
    } else {
      auto& via = wire.vias[index];
      via.x = static_cast<int32_t>(via.x + dx);
      via.y = static_cast<int32_t>(via.y + dy);
    }
  }
  markGeometryChanged();
}

bool DesignRoutingStorage::destroyShape(DesignRouteShapeId id)
{
  const auto write = designRegistry().writeGuard();
  if (!contains(id)) return false;
  mutableWire(shapeWire(id)).setDeleted(id.orderIndex(), true);
  markGeometryChanged();
  return true;
}

bool DesignRoutingStorage::contains(DesignRouteShapeId id) const noexcept
{
  const auto wire_id = shapeWire(id);
  if (!contains(wire_id)) return false;
  const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
  return id.orderIndex() < owner.order.size() && !owner.deleted(id.orderIndex());
}

DesignRouteShape DesignRoutingStorage::shape(DesignRouteShapeId id) const
{
  if (!contains(id)) throw std::out_of_range("invalid route Shape id");
  const auto wire_id = shapeWire(id);
  const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
  return owner.decode(wire_id, id.orderIndex(), owner.sourcePath(id.orderIndex()));
}

const DesignRouteShapeAttributes* DesignRoutingStorage::shapeAttributes(DesignRouteShapeId id) const
{
  if (!contains(id)) return nullptr;
  return _registry.get<const DesignWire>(shapeWire(id).entity()).attributes(id.orderIndex());
}

std::vector<DesignRouteShapeId> DesignRoutingStorage::shapeIds(DesignWireId id) const
{
  if (!contains(id)) return {};
  std::vector<DesignRouteShapeId> ids;
  ids.reserve(wire(id).order.size());
  forEachShapeId(id, [&](DesignRouteShapeId handle) { ids.push_back(handle); });
  return ids;
}

bool DesignRoutingStorage::destroyWire(DesignWireId id)
{
  if (!contains(id)) {
    return false;
  }
  auto& wire_value = _registry.get<DesignWire>(id.entity());
  const auto net = wire_value.net;
  auto found = _wires_by_net.find(net.packed());
  if (found != _wires_by_net.end()) {
    std::erase(found->second, id);
    if (found->second.empty()) {
      _wires_by_net.erase(found);
    }
  }
  constexpr auto last_generation = std::min<uint64_t>(DesignRouteShapeId::kGenerationMask, ActiveDesignEntitySchema::version_mask - 1);
  if (entt::to_version(id.entity()) == last_generation) {
    _registry.remove<DesignWire>(id.entity());
  } else {
    _registry.destroy(id.entity());
  }
  markGeometryChanged();
  return true;
}

bool DesignRoutingStorage::contains(DesignWireId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignWire>(id.entity());
}

const DesignWire& DesignRoutingStorage::wire(DesignWireId id) const
{
  ensureWire(id);
  return _registry.get<const DesignWire>(id.entity());
}

DesignWire& DesignRoutingStorage::mutableWire(DesignWireId id)
{
  ensureWire(id);
  return _registry.get<DesignWire>(id.entity());
}

std::vector<DesignWireId> DesignRoutingStorage::wires() const
{
  const auto view = _registry.view<const DesignWire>();
  std::vector<DesignWireId> result;
  result.reserve(view.size());
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

std::vector<DesignWireId> DesignRoutingStorage::wires(DesignNetId owner) const
{
  const auto ids = wireIds(owner);
  return std::vector<DesignWireId>(ids.begin(), ids.end());
}

std::vector<DesignWireId> DesignRoutingStorage::wiresInNetOrder() const
{
  std::vector<DesignWireId> ordered;
  ordered.reserve(wireCount());
  for (const auto entity : _registry.view<const DesignNet>()) {
    const auto found = _wires_by_net.find(DesignNetId{entity}.packed());
    if (found != _wires_by_net.end()) {
      ordered.insert(ordered.end(), found->second.begin(), found->second.end());
    }
  }
  if (ordered.size() != wireCount()) {
    throw std::logic_error("Wire index does not cover the live Wire records");
  }
  return ordered;
}

std::span<const DesignWireId> DesignRoutingStorage::wireIds(DesignNetId owner) const
{
  if (!owner || !_registry.valid(owner.entity()) || !_registry.all_of<DesignNet>(owner.entity())) {
    throw std::out_of_range("invalid design net id");
  }
  const auto found = _wires_by_net.find(owner.packed());
  return found == _wires_by_net.end() ? std::span<const DesignWireId>{} : std::span<const DesignWireId>{found->second};
}

void DesignRoutingStorage::rebuildWireIndex()
{
  decltype(_wires_by_net) rebuilt;
  for (const auto [entity, wire] : _registry.storage<DesignWire>().reach()) {
    rebuilt[wire.net.packed()].emplace_back(entity);
  }
  _wires_by_net.swap(rebuilt);
}

void DesignRoutingStorage::shrinkRoutingToFit()
{
  const auto wires = _registry.view<DesignWire>();
  for (const auto entity : wires) {
    auto& value = wires.get<DesignWire>(entity);
    value.order.shrink_to_fit();
    value.segments.shrink_to_fit();
    value.vias.shrink_to_fit();
    value.patches.shrink_to_fit();
    value.lone_points.shrink_to_fit();
    if (value.cold) value.cold->extras.shrink_to_fit();
  }
}

DesignRoutingStatistics DesignRoutingStorage::routingStatistics() const
{
  DesignRoutingStatistics result;
  const auto measure = [](DesignRoutingArrayStatistics& stat, const auto& vector) {
    stat.element_size = sizeof(typename std::remove_cvref_t<decltype(vector)>::value_type);
    stat.count += vector.size();
    stat.capacity += vector.capacity();
    stat.capacity_bytes += vector.capacity() * stat.element_size;
    stat.buffer_count += !vector.empty();
  };
  const auto wire_view = _registry.view<const DesignWire>();
  for (const auto entity : wire_view) {
    const auto& wire_value = wire_view.get<const DesignWire>(entity);
    measure(result.wire_shape_ids, wire_value.order);
    measure(result.shapes, wire_value.segments);
    measure(result.shapes, wire_value.vias);
    measure(result.shapes, wire_value.patches);
    measure(result.shapes, wire_value.lone_points);
    if (wire_value.cold) measure(result.path_extras, wire_value.cold->extras);
    DefPathState path;
    forEachShape(DesignWireId{entity}, [&](DesignRouteShapeId, const DesignRouteShape& value, const DesignRouteShapeAttributes* attributes) {
      if (attributes) {
        result.dynamic_string_capacity_bytes += dynamicStringCapacityBytes(attributes->taper_rule);
        result.dynamic_string_capacity_bytes += dynamicStringCapacityBytes(attributes->shape);
      }
      if (!path.advance(value, attributes).previous) {
        ++result.paths.count;
        ++result.points.count;
      } else if (std::holds_alternative<DesignRoutePoint>(value.geometry)) {
        ++result.points.count;
      }
      result.points.count += std::holds_alternative<DesignRouteSegment>(value.geometry);
      result.vias.count += std::holds_alternative<DesignRouteVia>(value.geometry);
      result.rectangles.count += std::holds_alternative<DesignRoutePatch>(value.geometry);
    });
  }
  // paths/points/vias/rectangles are materialized compatibility projections.
  // They deliberately do not report capacity or allocation bytes as storage.
  return result;
}

void DesignRoutingStorage::validateRestoredRoutingState() const
{
  const auto wire_view = _registry.view<const DesignWire>();
  for (const auto entity : wire_view) {
    const DesignWireId wire_id{entity};
    const auto& wire_value = wire_view.get<const DesignWire>(entity);
    try {
      validateWireMetadata(_registry, wire_value);
      wire_value.validateBuffers();
      if (!shapeHandle(wire_id, 0)) throw std::invalid_argument("wire ID exceeds compact handle limits");
      if (wire_value.shield_net != SymbolId::kInvalid && !_design_registry.symbols().valid(wire_value.shield_net)) {
        throw std::invalid_argument("invalid wire shield symbol");
      }
      uint32_t highest_source = 0u;
      bool has_source = false;
      forEachShape(wire_id, [&](DesignRouteShapeId, const DesignRouteShape& shape_value, const DesignRouteShapeAttributes* value) {
        validateShapeValue(_registry, _tech_registry.registry(), wire_value, shape_value, value);
        if (const auto* via = std::get_if<DesignRouteVia>(&shape_value.geometry); via != nullptr) {
          auto normalized = *via;
          normalizeVia(shape_value.layer, normalized);
          if (normalized.exit_layer != via->exit_layer) throw std::invalid_argument("missing route VIA exit layer");
        }
        if (shape_value.source_path != kUnassignedSourcePath) {
          highest_source = has_source ? std::max(highest_source, shape_value.source_path) : shape_value.source_path;
          has_source = true;
        }
      });
      if (has_source && wire_value.next_source_path != kUnassignedSourcePath && highest_source >= wire_value.next_source_path) {
        throw std::invalid_argument("Wire source-path counter is inconsistent");
      }
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string{"binary design has invalid Wire Shape state: "} + error.what());
    }
  }

  const auto definition_via_view = _registry.view<const DesignVia>();
  for (const auto entity : definition_via_view) {
    try {
      validateVia(definition_via_view.get<const DesignVia>(entity), DesignViaId{entity});
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string{"binary design has invalid design VIA state: "} + error.what());
    }
  }

  const auto net_geometry_view = _registry.view<const DesignNetGeometry>();
  for (const auto entity : net_geometry_view) {
    try {
      const auto& geometry = net_geometry_view.get<const DesignNetGeometry>(entity);
      validateNetGeometry(DesignNetId{entity}, geometry);
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string{"binary design has invalid SPECIALNET geometry state: "} + error.what());
    }
  }
}

uint32_t DesignRoutingStorage::wireCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignWire>().size());
}

void DesignRoutingStorage::ensureWire(DesignWireId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design wire id");
  }
}

}  // namespace eccdb
