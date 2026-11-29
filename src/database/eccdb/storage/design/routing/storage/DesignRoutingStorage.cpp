// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include "common/GeometryBounds.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "design/geometry/DesignGeometryComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "tech/TechRegistry.h"
#include "tech/common/TechLayerTypes.h"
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

bool samePoint(const DesignWirePoint& lhs, const DesignWirePoint& rhs) noexcept
{
  return lhs.position == rhs.position && lhs.flags == rhs.flags && lhs.extension == rhs.extension;
}

bool sameAttributes(const DesignWirePathExtra& lhs, const DesignWirePathExtra& rhs) noexcept
{
  return lhs.width == rhs.width && lhs.mask == rhs.mask && lhs.taper_rule == rhs.taper_rule && lhs.shape == rhs.shape
         && lhs.style == rhs.style;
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

void validatePathValue(const DesignRoutingStorage::registry_type& design, const TechRegistry::registry_type& tech,
                       DesignWirePathView path)
{
  if (!path.layer() || !tech.valid(path.layer().entity()) || !tech.all_of<TechLayerInfo, TechRoutingLayer>(path.layer().entity())) {
    throw std::invalid_argument("design wire path references an invalid routing layer");
  }
  if ((path.flags() & ~kKnownPathFlags) != 0u || path.points().empty()) {
    throw std::invalid_argument("design wire path flags or points are invalid");
  }
  const bool has_width = (path.flags() & DesignWirePathFlag::kHasWidth) != 0u;
  const bool zero_width_via_path
      = has_width && path.width() == 0 && path.points().size() == 1u && !path.vias().empty() && path.rectangles().empty();
  if ((has_width && path.width() < 0) || (has_width && path.width() == 0 && !zero_width_via_path)
      || (!has_width && path.width() != 0)) {
    throw std::invalid_argument("design wire path width and flags are inconsistent");
  }
  const bool has_mask = (path.flags() & DesignWirePathFlag::kHasMask) != 0u;
  const bool has_taper_rule = (path.flags() & DesignWirePathFlag::kHasTaperRule) != 0u;
  const bool has_shape = (path.flags() & DesignWirePathFlag::kHasShape) != 0u;
  const bool has_style = (path.flags() & DesignWirePathFlag::kHasStyle) != 0u;
  if (has_mask != (path.mask() != 0u) || has_taper_rule == path.taperRule().empty() || has_shape == path.shape().empty()
      || (!has_style && path.style() != 0)) {
    throw std::invalid_argument("design wire path optional fields and flags are inconsistent");
  }
  for (const auto point : path.points()) {
    validatePointValue(point);
  }
  for (const auto via : path.vias()) {
    if (via.point_index >= path.points().size() || !isValidDesignOrientation(via.orientation)) {
      throw std::invalid_argument("design wire via anchor or orientation is invalid");
    }
    const bool has_tech_via = static_cast<bool>(via.tech_via);
    const bool has_design_via = static_cast<bool>(via.design_via);
    if (has_tech_via == has_design_via) {
      throw std::invalid_argument("design wire via must reference exactly one Tech or Design via");
    }
    if (has_tech_via && (!tech.valid(via.tech_via.entity()) || !tech.all_of<TechViaMaster>(via.tech_via.entity()))) {
      throw std::invalid_argument("design wire references an invalid technology via");
    }
    if (has_design_via && (!design.valid(via.design_via.entity()) || !design.all_of<DesignVia>(via.design_via.entity()))) {
      throw std::invalid_argument("design wire references an invalid design via");
    }
    const bool has_via_mask = (via.flags & DesignWireViaFlag::kHasMask) != 0u;
    const bool has_array = (via.flags & DesignWireViaFlag::kHasArray) != 0u;
    const bool any_via_mask = via.top_mask != 0u || via.cut_mask != 0u || via.bottom_mask != 0u;
    if ((via.flags & ~kKnownViaFlags) != 0u || has_via_mask != any_via_mask || (has_array && (via.rows == 0u || via.columns == 0u))
        || (!has_array && (via.rows != 1u || via.columns != 1u || via.step_x != 0 || via.step_y != 0))) {
      throw std::invalid_argument("design wire via optional fields and flags are inconsistent");
    }
  }
  for (const auto rectangle : path.rectangles()) {
    if (rectangle.point_index >= path.points().size() || !rectangle.delta.isValid()) {
      throw std::invalid_argument("design wire rectangle anchor or delta is invalid");
    }
  }
}

DesignWireRectangle relativePatch(Rect rectangle, DesignWirePoint anchor)
{
  const auto checked = [](int64_t value) {
    if (value < INT32_MIN || value > INT32_MAX) throw std::overflow_error("wire patch delta exceeds int32 range");
    return static_cast<int32_t>(value);
  };
  return {.point_index = 0u,
          .delta = {checked(static_cast<int64_t>(rectangle.ll_x) - anchor.position.x),
                    checked(static_cast<int64_t>(rectangle.ll_y) - anchor.position.y),
                    checked(static_cast<int64_t>(rectangle.ur_x) - anchor.position.x),
                    checked(static_cast<int64_t>(rectangle.ur_y) - anchor.position.y)}};
}

std::size_t dynamicStringCapacityBytes(const std::string& value) noexcept
{
  const auto data = reinterpret_cast<uintptr_t>(value.data());
  const auto object = reinterpret_cast<uintptr_t>(&value);
  return data >= object && data < object + sizeof(value) ? 0u : value.capacity() + 1u;
}

void validateShapeValue(const DesignRoutingStorage::registry_type& design, const TechRegistry::registry_type& tech,
                        const DesignWire& wire, const DesignRouteShape& shape,
                        const std::optional<DesignRouteShapeAttributes>& attributes)
{
  if (!shape.layer || !tech.valid(shape.layer.entity()) || !tech.all_of<TechLayerInfo, TechRoutingLayer>(shape.layer.entity())) {
    throw std::invalid_argument("route Shape references an invalid routing layer");
  }
  if (hasShapeValueAttributes(shape.flags) != attributes.has_value()) {
    throw std::invalid_argument("route Shape attributes do not match its flags");
  }

  std::array<DesignWirePoint, 2> points;
  std::array<DesignWireVia, 1> vias;
  std::array<DesignWireRectangle, 1> rectangles;
  std::size_t point_count = 0u;
  std::size_t via_count = 0u;
  std::size_t rectangle_count = 0u;
  std::visit(
      [&](const auto& geometry) {
        using Geometry = std::remove_cvref_t<decltype(geometry)>;
        if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
          points = {geometry.begin, geometry.end};
          point_count = 2u;
        } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
          points[0] = geometry.origin;
          vias[0] = geometry.via;
          vias[0].point_index = 0u;
          point_count = 1u;
          via_count = 1u;
        } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
          points[0] = geometry.anchor;
          rectangles[0] = relativePatch(geometry.rectangle, geometry.anchor);
          point_count = 1u;
          rectangle_count = 1u;
        } else {
          points[0] = geometry.point;
          point_count = 1u;
        }
      },
      shape.geometry);
  validatePathValue(design, tech,
                    DesignWirePathView::create(shape.layer, shape.flags,
                                               attributes.has_value() ? &*attributes : nullptr,
                                               DesignWirePointRange::fromValues(
                                                   std::span<const DesignWirePoint>{points.data(), point_count}),
                                               DesignWireViaRange::fromValues(std::span<const DesignWireVia>{vias.data(), via_count}),
                                               std::span<const DesignWireRectangle>{rectangles.data(), rectangle_count}));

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
  while (entt::to_version(entity) > ShapeHandle::kGenerationMask) entity = _registry.create();
  try {
    if (!shapeHandle(DesignWireId{entity}, 0)) throw std::overflow_error("wire ID exceeds compact handle limits");
    _registry.emplace<DesignWire>(entity, std::move(wire));
    _registry.emplace<GeometryBounds>(entity);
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

ShapeHandle DesignRoutingStorage::shapeHandle(DesignWireId wire, uint32_t index) noexcept
{
  return ShapeHandle::compactWire(entt::to_entity(wire.entity()), entt::to_version(wire.entity()), index);
}

DesignWireId DesignRoutingStorage::shapeWire(ShapeHandle id) noexcept
{
  if (!id.isCompactWire() || id.wireSlot() >= ActiveDesignEntitySchema::entity_mask
      || id.wireGeneration() >= ActiveDesignEntitySchema::version_mask) return {};
  return DesignWireId{entt::entt_traits<DesignEntity>::construct(id.wireSlot(), id.wireGeneration())};
}

void DesignRoutingStorage::appendShape(DesignWire& owner, DesignRouteShape value,
                                       std::optional<DesignRouteShapeAttributes> attributes) const
{
  if (owner.order.size() > ShapeHandle::kOrderMask) throw std::overflow_error("compact wire order is full");
  if (value.source_path == kUnassignedSourcePath) value.source_path = nextSourcePath(owner);
  if (auto* via = std::get_if<DesignRouteVia>(&value.geometry)) {
    normalizeVia(value.layer, *via);
  }
  validateShapeValue(_registry, _tech_registry.registry(), owner, value, attributes);
  owner.store(static_cast<uint32_t>(owner.order.size()), value, std::move(attributes));
  observeSourcePath(owner, value.source_path);
}

ShapeHandle DesignRoutingStorage::createShape(DesignWireId wire_id, DesignRouteShape value,
                                            std::optional<DesignRouteShapeAttributes> attributes)
{
  if (value.wire && value.wire != wire_id) throw std::invalid_argument("route Shape belongs to a different Wire");
  auto& owner = wire(wire_id);
  const auto handle = shapeHandle(wire_id, static_cast<uint32_t>(owner.order.size()));
  appendShape(owner, std::move(value), std::move(attributes));
  markGeometryChanged();
  return handle;
}

void DesignRoutingStorage::updateShape(ShapeHandle id, DesignRouteShape value,
                                      std::optional<DesignRouteShapeAttributes> attributes)
{
  if (!contains(id)) throw std::out_of_range("invalid route Shape id");
  const auto wire_id = shapeWire(id);
  auto& owner = wire(wire_id);
  if (value.wire && value.wire != wire_id) throw std::invalid_argument("route Shape cannot change owner Wire");
  if (value.source_path == kUnassignedSourcePath) value.source_path = owner.sourcePath(id.orderIndex());
  if (auto* via = std::get_if<DesignRouteVia>(&value.geometry)) {
    normalizeVia(value.layer, *via);
  }
  if (!hasShapeValueAttributes(value.flags)) attributes.reset();
  else if (!attributes) {
    if (const auto* existing = owner.attributes(id.orderIndex())) attributes = *existing;
  }
  validateShapeValue(_registry, _tech_registry.registry(), owner, value, attributes);
  owner.store(id.orderIndex(), value, std::move(attributes));
  observeSourcePath(owner, value.source_path);
  markGeometryChanged();
}

bool DesignRoutingStorage::destroyShape(ShapeHandle id)
{
  if (!contains(id)) return false;
  wire(shapeWire(id)).setDeleted(id.orderIndex(), true);
  markGeometryChanged();
  return true;
}

bool DesignRoutingStorage::restoreShape(ShapeHandle id)
{
  const auto wire_id = shapeWire(id);
  if (!contains(wire_id)) return false;
  auto& owner = wire(wire_id);
  const auto slot = id.orderIndex();
  if (slot >= owner.order.size() || !owner.deleted(slot)) return false;
  if (wireOrderKind(owner.order[slot]) == RoutePrimitiveKind::kVia) {
    const auto value = owner.decode(wire_id, slot, 0);
    const auto& via = std::get<DesignRouteVia>(value.geometry).via;
    if (via.design_via && !contains(via.design_via)) return false;
    if (via.tech_via && !_tech_registry.registry().all_of<TechViaMaster>(via.tech_via.entity())) return false;
  }
  owner.setDeleted(slot, false);
  markGeometryChanged();
  return true;
}

bool DesignRoutingStorage::contains(ShapeHandle id) const noexcept
{
  const auto wire_id = shapeWire(id);
  if (!contains(wire_id)) return false;
  const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
  return id.orderIndex() < owner.order.size() && !owner.deleted(id.orderIndex());
}

DesignRouteShape DesignRoutingStorage::shape(ShapeHandle id) const
{
  if (!contains(id)) throw std::out_of_range("invalid route Shape id");
  const auto wire_id = shapeWire(id);
  const auto& owner = _registry.get<const DesignWire>(wire_id.entity());
  return owner.decode(wire_id, id.orderIndex(), owner.sourcePath(id.orderIndex()));
}

const DesignRouteShapeAttributes* DesignRoutingStorage::shapeAttributes(ShapeHandle id) const
{
  if (!contains(id)) return nullptr;
  return _registry.get<const DesignWire>(shapeWire(id).entity()).attributes(id.orderIndex());
}

std::vector<GeometryShapeId> DesignRoutingStorage::shapeIds(DesignWireId id) const
{
  if (!contains(id)) return {};
  std::vector<GeometryShapeId> ids;
  ids.reserve(wire(id).order.size());
  forEachShapeId(id, [&](ShapeHandle handle) { ids.push_back(handle); });
  return ids;
}

void DesignRoutingStorage::reorderShapes(DesignWireId id, std::span<const GeometryShapeId> order)
{
  auto& owner = wire(id);
  std::vector<bool> visited(owner.order.size());
  for (const ShapeHandle handle : order) {
    if (shapeWire(handle) != id || handle.orderIndex() >= visited.size() || owner.deleted(handle.orderIndex())
        || visited[handle.orderIndex()]) {
      throw std::invalid_argument("invalid compact wire shape order");
    }
    visited[handle.orderIndex()] = true;
  }
  std::vector<uint32_t> permutation;
  permutation.reserve(owner.order.size());
  std::size_t live = 0;
  const auto* previous = owner.cold && !owner.cold->permutation.empty() ? &owner.cold->permutation : nullptr;
  for (uint32_t ordinal = 0; ordinal < owner.order.size(); ++ordinal) {
    const auto slot = previous ? (*previous)[ordinal] : ordinal;
    if (owner.deleted(slot)) permutation.push_back(slot);
    else {
      if (live == order.size()) throw std::invalid_argument("compact wire shape order omits a live shape");
      permutation.push_back(ShapeHandle{order[live++]}.orderIndex());
    }
  }
  if (!owner.cold) owner.cold = std::make_unique<CompactWireColdData>();
  owner.cold->permutation = std::move(permutation);
  markGeometryChanged();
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
  constexpr auto last_generation = std::min<uint64_t>(ShapeHandle::kGenerationMask, ActiveDesignEntitySchema::version_mask - 1);
  if (entt::to_version(id.entity()) == last_generation) {
    _registry.remove<DesignWire, GeometryBounds>(id.entity());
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

DesignWire& DesignRoutingStorage::wire(DesignWireId id)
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
  const auto view = _registry.view<const DesignWire>();
  for (const auto entity : view) {
    rebuilt[view.get<const DesignWire>(entity).net.packed()].emplace_back(entity);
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
    if (wire_value.cold) measure(result.path_extras, wire_value.cold->extras);
    bool open = false;
    uint32_t source_path = kUnassignedSourcePath;
    uint32_t path_flags = 0;
    TechRoutingLayerId active_layer;
    std::optional<DesignWirePoint> last_point;
    const DesignRouteShapeAttributes* current_attributes = nullptr;
    const auto compatible = [&](const DesignRouteShape& value, const DesignRouteShapeAttributes* attributes) {
      if (!open || source_path != value.source_path || active_layer != value.layer || path_flags != value.flags) {
        return false;
      }
      return attributes == nullptr || current_attributes == nullptr ? attributes == current_attributes
                                                                     : sameAttributes(*current_attributes, *attributes);
    };
    const auto begin = [&](const DesignRouteShape& value, const DesignRouteShapeAttributes* attributes,
                           DesignWirePoint point) {
      ++result.paths.count;
      ++result.points.count;
      open = true;
      source_path = value.source_path;
      path_flags = value.flags;
      active_layer = value.layer;
      current_attributes = attributes;
      last_point = point;
    };
    forEachShape(DesignWireId{entity}, [&](ShapeHandle, const DesignRouteShape& value, const DesignRouteShapeAttributes* attributes) {
      if (attributes) {
        result.dynamic_string_capacity_bytes += dynamicStringCapacityBytes(attributes->taper_rule);
        result.dynamic_string_capacity_bytes += dynamicStringCapacityBytes(attributes->shape);
      }
      std::visit(
          [&](const auto& geometry) {
            using Geometry = std::remove_cvref_t<decltype(geometry)>;
            if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
              if (!compatible(value, attributes) || !last_point.has_value() || !samePoint(*last_point, geometry.begin)) {
                begin(value, attributes, geometry.begin);
              }
              ++result.points.count;
              last_point = geometry.end;
            } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
              if (!compatible(value, attributes) || !last_point.has_value() || !samePoint(*last_point, geometry.origin)) {
                begin(value, attributes, geometry.origin);
              }
              ++result.vias.count;
              active_layer = geometry.exit_layer;
              last_point = geometry.origin;
            } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
              if (!compatible(value, attributes) || !last_point.has_value() || !samePoint(*last_point, geometry.anchor)) {
                begin(value, attributes, geometry.anchor);
              }
              ++result.rectangles.count;
              last_point = geometry.anchor;
            } else if (!compatible(value, attributes) || !last_point.has_value() || !samePoint(*last_point, geometry.point)) {
              begin(value, attributes, geometry.point);
            }
          },
          value.geometry);
    });
  }
  // paths/points/vias/rectangles are materialized compatibility projections.
  // They deliberately do not report capacity or allocation bytes as storage.
  return result;
}

void DesignRoutingStorage::validateRestoredRoutingState() const
{
  constexpr uint8_t kNetMembership = 2u;
  const auto& geometry_registry = _geometry_registry.registry();
  const auto metadata_view = geometry_registry.view<const GeometryShape>();
  entt::dense_map<GeometryEntity, uint8_t> membership;
  membership.reserve(metadata_view.size());
  const auto addMembership = [&membership](GeometryShapeId id, uint8_t relation) {
    if (!membership.emplace(id.entity(), relation).second) {
      throw std::runtime_error("binary design geometry entity occurs in multiple owner relations");
    }
  };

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
      forEachShape(wire_id, [&](ShapeHandle, const DesignRouteShape& shape_value, const DesignRouteShapeAttributes* value) {
        const auto attributes = value ? std::optional<DesignRouteShapeAttributes>{*value} : std::nullopt;
        validateShapeValue(_registry, _tech_registry.registry(), wire_value, shape_value, attributes);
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
      for (const auto id : geometry.shapes) {
        addMembership(id, kNetMembership);
      }
      validateNetGeometry(DesignNetId{entity}, geometry);
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string{"binary design has invalid SPECIALNET geometry state: "} + error.what());
    }
  }

  const auto rectangle_view = geometry_registry.view<const DesignGeometryRectangle>();
  for (const auto entity : rectangle_view) {
    if (!geometry_registry.all_of<GeometryShape>(entity)) {
      throw std::runtime_error("binary design standalone rectangle has no GeometryShape metadata");
    }
    const auto membership_it = membership.find(entity);
    if (membership_it == membership.end() || membership_it->second != kNetMembership) {
      throw std::runtime_error("binary design standalone rectangle has inconsistent SPECIALNET membership");
    }
    const auto& value = rectangle_view.get<const DesignGeometryRectangle>(entity);
    const auto& metadata = geometry_registry.get<const GeometryShape>(entity);
    if (metadata.kind != GeometryShapeKind::kRectangle || metadata.layer != value.layer || metadata.flags != value.flags
        || metadata.source_path != kUnassignedSourcePath) {
      throw std::runtime_error("binary design standalone rectangle metadata is inconsistent with its payload");
    }
  }

  const auto polygon_view = geometry_registry.view<const DesignGeometryPolygon>();
  for (const auto entity : polygon_view) {
    if (!geometry_registry.all_of<GeometryShape>(entity)) {
      throw std::runtime_error("binary design standalone polygon has no GeometryShape metadata");
    }
    const auto membership_it = membership.find(entity);
    if (membership_it == membership.end() || membership_it->second != kNetMembership) {
      throw std::runtime_error("binary design standalone polygon has inconsistent SPECIALNET membership");
    }
    const auto& value = polygon_view.get<const DesignGeometryPolygon>(entity);
    const auto& metadata = geometry_registry.get<const GeometryShape>(entity);
    if (metadata.kind != GeometryShapeKind::kPolygon || metadata.layer != value.layer || metadata.flags != value.flags
        || metadata.source_path != kUnassignedSourcePath) {
      throw std::runtime_error("binary design standalone polygon metadata is inconsistent with its payload");
    }
  }

  const auto via_view = geometry_registry.view<const DesignGeometryNetVia>();
  for (const auto entity : via_view) {
    if (!geometry_registry.all_of<GeometryShape>(entity)) {
      throw std::runtime_error("binary design standalone VIA has no GeometryShape metadata");
    }
    const auto membership_it = membership.find(entity);
    if (membership_it == membership.end() || membership_it->second != kNetMembership) {
      throw std::runtime_error("binary design standalone VIA has inconsistent SPECIALNET membership");
    }
    const auto& value = via_view.get<const DesignGeometryNetVia>(entity);
    const auto& metadata = geometry_registry.get<const GeometryShape>(entity);
    if (metadata.kind != GeometryShapeKind::kNetVia || metadata.layer != TechRoutingLayerId{}
        || metadata.flags != value.flags || metadata.source_path != kUnassignedSourcePath) {
      throw std::runtime_error("binary design standalone VIA metadata is inconsistent with its payload");
    }
  }

  for (const auto entity : metadata_view) {
    const auto& metadata = metadata_view.get<const GeometryShape>(entity);
    if (metadata.owner.domain != GeometryOwnerDomain::kDesignWire && metadata.owner.domain != GeometryOwnerDomain::kDesignNet) {
      continue;
    }
    if (!membership.contains(entity)) {
      throw std::runtime_error("binary design geometry entity has no owner relation");
    }
    const auto payload_count = static_cast<unsigned>(geometry_registry.all_of<DesignGeometryRectangle>(entity))
                               + static_cast<unsigned>(geometry_registry.all_of<DesignGeometryPolygon>(entity))
                               + static_cast<unsigned>(geometry_registry.all_of<DesignGeometryNetVia>(entity));
    if (payload_count != 1u) {
      throw std::runtime_error("binary design geometry entity has missing or extra typed payloads");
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
