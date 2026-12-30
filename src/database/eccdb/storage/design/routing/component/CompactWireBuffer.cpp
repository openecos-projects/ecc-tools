// SPDX-License-Identifier: MulanPSL-2.0

#include "design/routing/component/RoutingComponents.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace eccdb {
namespace {

using namespace CompactRouteFlag;

template <typename Wire, typename Callback>
decltype(auto) visitPrimitive(Wire& wire, uint32_t index, Callback&& callback)
{
  const auto entry = wire.order.at(index);
  const auto typed_index = wireTypedIndex(entry);
  switch (wireOrderKind(entry)) {
    case RoutePrimitiveKind::kSegment: return callback(wire.segments.at(typed_index));
    case RoutePrimitiveKind::kVia: return callback(wire.vias.at(typed_index));
    case RoutePrimitiveKind::kPatch: return callback(wire.patches.at(typed_index));
    case RoutePrimitiveKind::kPoint: return callback(wire.lone_points.at(typed_index));
  }
  throw std::logic_error("invalid compact route kind");
}

template <typename Overrides>
auto findSourceOverride(Overrides& overrides, uint32_t index)
{
  return std::lower_bound(overrides.begin(), overrides.end(), index,
                          [](const CompactRouteSourceOverride& entry, uint32_t value) { return entry.order_index < value; });
}

template <typename T>
void reserveRouteSlots(std::vector<T>& values, std::size_t extra)
{
  if (values.capacity() - values.size() < extra) {
    values.reserve(std::max(values.size() + extra, values.capacity() * 2));
  }
}

DesignWirePoint point(int32_t x, int32_t y, bool extension, bool virtual_point, int32_t ext)
{
  return {{x, y}, (extension ? DesignWirePointFlag::kHasExtension : 0u)
                      | (virtual_point ? DesignWirePointFlag::kVirtual : 0u), ext};
}

uint16_t pointBits(const DesignWirePoint& value, uint16_t extension, uint16_t virtual_point)
{
  return ((value.flags & DesignWirePointFlag::kHasExtension) ? extension : 0u)
         | ((value.flags & DesignWirePointFlag::kVirtual) ? virtual_point : 0u);
}

}  // namespace

uint16_t DesignWire::primitiveFlags(uint32_t index) const
{
  return visitPrimitive(*this, index, [](const auto& value) { return static_cast<uint16_t>(value.flags); });
}

uint32_t DesignWire::sourcePath(uint32_t index) const
{
  while ((primitiveFlags(index) & kSameSource) != 0u) {
    if (index == 0) throw std::invalid_argument("first compact route primitive has no previous path");
    --index;
  }
  if (cold) {
    const auto& overrides = cold->source_overrides;
    const auto found = findSourceOverride(overrides, index);
    if (found != overrides.end() && found->order_index == index) return found->source_path;
  }
  return index;
}

bool DesignWire::deleted(uint32_t index) const
{
  return (primitiveFlags(index) & kDeleted) != 0u;
}

void DesignWire::setDeleted(uint32_t index, bool deleted)
{
  visitPrimitive(*this, index, [deleted](auto& value) {
    if (deleted) value.flags |= kDeleted;
    else value.flags &= ~kDeleted;
  });
}

const CompactRouteExtra* DesignWire::extra(uint32_t index) const
{
  const auto cold_index = visitPrimitive(*this, index, [](const auto& value) -> uint16_t {
    if constexpr (requires { value.cold_index; }) return value.cold_index;
    else return (value.flags & kHasColdPath) != 0u ? kOverflowCold : kNoCold;
  });
  if (cold_index == kNoCold) return nullptr;
  if (!cold) throw std::invalid_argument("missing compact route cold data");
  if (cold_index == kOverflowCold) return &cold->overflow_extras.at(index);
  return &cold->extras.at(cold_index);
}

const DesignWirePathExtra* DesignWire::attributes(uint32_t index) const
{
  const auto* data = extra(index);
  return data != nullptr && data->attributes ? &*data->attributes : nullptr;
}

DesignRouteShape DesignWire::decode(DesignWireId wire, uint32_t index, uint32_t source) const
{
  const auto entry = order[index];
  const auto typed_index = wireTypedIndex(entry);
  const auto* data = extra(index);
  const auto flags = primitiveFlags(index);
  DesignRouteShape result{.wire = wire,
                          .flags = (data ? data->path_flags : 0u)
                                   | ((flags & kTaper) ? DesignWirePathFlag::kTaper : 0u),
                          .source_path = source};
  switch (wireOrderKind(entry)) {
    case RoutePrimitiveKind::kSegment: {
      const auto& value = segments[typed_index];
      result.layer = value.layer;
      result.geometry = DesignRouteSegment{
          point(value.x0, value.y0, flags & CompactRouteSegment::kHasBeginExt, flags & CompactRouteSegment::kVirtual,
                data ? data->begin_extension : 0),
          point(value.x1, value.y1, flags & CompactRouteSegment::kHasEndExt, flags & CompactRouteSegment::kVirtualEnd,
                data ? data->end_extension : 0)};
      break;
    }
    case RoutePrimitiveKind::kVia: {
      const auto& value = vias[typed_index];
      const uint64_t packed = data && data->full_via_id ? data->full_via_id : value.via_def_packed & ~CompactRouteVia::kDesignVia;
      DesignWireVia via{.orientation = static_cast<DesignOrientation>(value.orient)};
      if (value.via_def_packed & CompactRouteVia::kDesignVia) via.design_via = DesignViaId{static_cast<DesignEntity>(packed)};
      else via.tech_via = TechViaMasterId{static_cast<TechEntity>(packed)};
      if (data) {
        via.flags = data->via_flags;
        via.top_mask = data->top_mask;
        via.cut_mask = data->cut_mask;
        via.bottom_mask = data->bottom_mask;
        via.rows = data->rows;
        via.columns = data->columns;
        via.step_x = data->step_x;
        via.step_y = data->step_y;
      }
      result.layer = value.layer;
      result.geometry = DesignRouteVia{
          point(value.x, value.y, flags & CompactRouteVia::kHasExtension, flags & CompactRouteVia::kVirtual,
                data ? data->begin_extension : 0),
          via, value.exit_layer};
      break;
    }
    case RoutePrimitiveKind::kPatch: {
      const auto& value = patches[typed_index];
      result.layer = value.layer;
      result.geometry = DesignRoutePatch{data ? data->patch_anchor : DesignWirePoint{{value.rect.ll_x, value.rect.ll_y}},
                                         value.rect};
      break;
    }
    case RoutePrimitiveKind::kPoint: {
      auto value = lone_points[typed_index];
      value.flags &= DesignWirePointFlag::kHasExtension | DesignWirePointFlag::kVirtual;
      result.layer = cold->point_layers[typed_index];
      result.geometry = DesignRoutePoint{value};
      break;
    }
  }
  return result;
}

void DesignWire::store(uint32_t index, const DesignRouteShape& shape, std::optional<DesignWirePathExtra> attributes)
{
  const bool append = index == order.size();
  const auto kind = static_cast<RoutePrimitiveKind>(shape.geometry.index());
  const bool reuse = !append && wireOrderKind(order[index]) == kind;
  const auto old_index = reuse ? wireTypedIndex(order[index]) : 0u;
  const auto old_source = append ? UINT32_MAX : sourcePath(index);
  const auto previous_source = index == 0 ? UINT32_MAX : (append ? last_source_path : sourcePath(index - 1));
  const bool continuation = shape.source_path == previous_source;
  uint16_t flags = (continuation ? kSameSource : 0u) | ((shape.flags & DesignWirePathFlag::kTaper) ? kTaper : 0u);

  const auto ensure_cold = [&]() -> CompactWireColdData& {
    if (!cold) cold = std::make_unique<CompactWireColdData>();
    return *cold;
  };
  const bool detach_next = !append && old_source != shape.source_path && index + 1 < order.size()
                           && (primitiveFlags(index + 1) & kSameSource);
  const auto encoded_source = continuation ? index : shape.source_path;
  const auto new_overrides = static_cast<std::size_t>(encoded_source != index)
                             + static_cast<std::size_t>(detach_next && old_source != index + 1);
  if (new_overrides != 0) reserveRouteSlots(ensure_cold().source_overrides, new_overrides);

  const auto set_source_override = [&](uint32_t slot, uint32_t source) {
    if (!cold || (cold->source_overrides.empty() && source == slot)) return;
    auto& overrides = cold->source_overrides;
    const auto found = findSourceOverride(overrides, slot);
    if (found != overrides.end() && found->order_index == slot) {
      if (source == slot) overrides.erase(found);
      else found->source_path = source;
    } else if (source != slot) {
      overrides.insert(found, {slot, source});
    }
  };

  if (append) {
    reserveRouteSlots(order, 1);
    if (cold && !cold->permutation.empty()) reserveRouteSlots(cold->permutation, 1);
  }

  CompactRouteExtra data{.path_flags = shape.flags & ~DesignWirePathFlag::kTaper, .attributes = std::move(attributes)};
  const auto add_extra = [&](bool needed) -> uint16_t {
    if (!needed && data.path_flags == 0) return kNoCold;
    auto& destination = ensure_cold();
    flags |= kHasColdPath;
    if (reuse) {
      const auto entry = order[index];
      const auto typed = wireTypedIndex(entry);
      uint16_t existing = kNoCold;
      switch (kind) {
        case RoutePrimitiveKind::kSegment: existing = segments[typed].cold_index; break;
        case RoutePrimitiveKind::kVia: existing = vias[typed].cold_index; break;
        case RoutePrimitiveKind::kPatch: existing = patches[typed].cold_index; break;
        case RoutePrimitiveKind::kPoint: break;
      }
      if (existing < kOverflowCold) {
        destination.extras.at(existing) = std::move(data);
        return existing;
      }
    }
    if (kind == RoutePrimitiveKind::kPoint || destination.extras.size() >= kOverflowCold) {
      destination.overflow_extras.insert_or_assign(index, std::move(data));
      return kOverflowCold;
    }
    const auto slot = static_cast<uint16_t>(destination.extras.size());
    destination.extras.push_back(std::move(data));
    return slot;
  };

  const auto store_value = [&](auto& values, auto value) {
    if (reuse) {
      values[old_index] = value;
      return old_index;
    }
    const auto slot = static_cast<uint32_t>(values.size());
    values.push_back(value);
    return slot;
  };

  uint32_t typed_index = 0;
  switch (kind) {
    case RoutePrimitiveKind::kSegment: {
      const auto& value = std::get<DesignRouteSegment>(shape.geometry);
      if (!reuse) reserveRouteSlots(segments, 1);
      flags |= pointBits(value.begin, CompactRouteSegment::kHasBeginExt, CompactRouteSegment::kVirtual);
      flags |= pointBits(value.end, CompactRouteSegment::kHasEndExt, CompactRouteSegment::kVirtualEnd);
      data.begin_extension = value.begin.extension;
      data.end_extension = value.end.extension;
      const auto slot = add_extra(data.begin_extension != 0 || data.end_extension != 0);
      typed_index = store_value(segments, CompactRouteSegment{shape.layer, value.begin.position.x, value.begin.position.y,
                                                            value.end.position.x, value.end.position.y, flags, slot});
      break;
    }
    case RoutePrimitiveKind::kVia: {
      const auto& value = std::get<DesignRouteVia>(shape.geometry);
      if (!reuse) reserveRouteSlots(vias, 1);
      const auto& via = value.via;
      const auto packed = via.design_via ? uint64_t{via.design_via.packed()} : uint64_t{via.tech_via.packed()};
      const auto slot = via.design_via ? entt::to_entity(via.design_via.entity()) : entt::to_entity(via.tech_via.entity());
      if (packed != slot || slot >= CompactRouteVia::kDesignVia) data.full_via_id = packed;
      flags |= pointBits(value.origin, CompactRouteVia::kHasExtension, CompactRouteVia::kVirtual);
      if (via.flags & DesignWireViaFlag::kHasArray) flags |= CompactRouteVia::kHasArray;
      if (via.flags & DesignWireViaFlag::kHasMask) flags |= CompactRouteVia::kHasMask;
      data.begin_extension = value.origin.extension;
      data.via_flags = via.flags;
      data.top_mask = via.top_mask;
      data.cut_mask = via.cut_mask;
      data.bottom_mask = via.bottom_mask;
      data.rows = via.rows;
      data.columns = via.columns;
      data.step_x = via.step_x;
      data.step_y = via.step_y;
      const auto extra_slot = add_extra(data.full_via_id != 0 || data.begin_extension != 0 || data.via_flags != 0);
      typed_index = store_value(vias, CompactRouteVia{shape.layer, value.exit_layer, value.origin.position.x,
                                                    value.origin.position.y,
                                                    static_cast<uint32_t>(slot & ~CompactRouteVia::kDesignVia) | (via.design_via ? CompactRouteVia::kDesignVia : 0u),
                                                    static_cast<uint8_t>(via.orientation), static_cast<uint8_t>(flags), extra_slot});
      break;
    }
    case RoutePrimitiveKind::kPatch: {
      const auto& value = std::get<DesignRoutePatch>(shape.geometry);
      if (!reuse) reserveRouteSlots(patches, 1);
      data.patch_anchor = value.anchor;
      const auto slot = add_extra(value.anchor.flags != 0 || value.anchor.position != Point{value.rectangle.ll_x, value.rectangle.ll_y});
      typed_index = store_value(patches, CompactRoutePatch{shape.layer, value.rectangle, flags, slot});
      break;
    }
    case RoutePrimitiveKind::kPoint: {
      auto value = std::get<DesignRoutePoint>(shape.geometry).point;
      auto& layers = ensure_cold().point_layers;
      if (!reuse) {
        reserveRouteSlots(lone_points, 1);
        reserveRouteSlots(layers, 1);
      }
      static_cast<void>(add_extra(false));
      value.flags |= flags;
      typed_index = store_value(lone_points, value);
      if (reuse) layers[typed_index] = shape.layer;
      else layers.push_back(shape.layer);
      break;
    }
  }

  if (detach_next) {
    set_source_override(index + 1, old_source);
    visitPrimitive(*this, index + 1, [](auto& value) { value.flags &= ~kSameSource; });
  }
  set_source_override(index, encoded_source);
  const auto entry = wireOrder(kind, typed_index);
  if (append) {
    order.push_back(entry);
    if (cold && !cold->permutation.empty()) cold->permutation.push_back(index);
  } else {
    order[index] = entry;
  }
  if (index + 1 == order.size()) last_source_path = shape.source_path;
}

void DesignWire::checkBufferBounds() const
{
  if (order.size() > ShapeHandle::kOrderMask + 1u || (cold ? cold->point_layers.size() : 0u) != lone_points.size()) {
    throw std::invalid_argument("invalid compact wire buffer size");
  }
  const std::array sizes{segments.size(), vias.size(), patches.size(), lone_points.size()};
  for (uint32_t index = 0; index < order.size(); ++index) {
    const auto kind = wireOrderKind(order[index]);
    const auto typed = wireTypedIndex(order[index]);
    if (typed >= sizes[static_cast<std::size_t>(kind)]) {
      throw std::invalid_argument("invalid compact wire typed index");
    }
    // Packed restores bypass shape creation. A virtual jump has no metal.
    if (kind == RoutePrimitiveKind::kSegment && (segments[typed].flags & CompactRouteSegment::kVirtualEnd)) {
      throw std::invalid_argument("invalid compact wire virtual segment endpoint");
    }
    if (kind == RoutePrimitiveKind::kPoint && (lone_points[typed].flags & DesignWirePointFlag::kVirtual)) {
      if (const auto* data = extra(index); data && (data->path_flags & DesignWirePathFlag::kHasMask)) {
        throw std::invalid_argument("invalid compact wire masked virtual jump");
      }
    }
  }
  if (cold && !cold->permutation.empty()) {
    if (cold->permutation.size() != order.size()) throw std::invalid_argument("invalid compact wire permutation size");
    for (const auto index : cold->permutation) {
      if (index >= order.size()) throw std::invalid_argument("invalid compact wire permutation index");
    }
  }
}

void DesignWire::validateBuffers() const
{
  checkBufferBounds();
  const std::array sizes{segments.size(), vias.size(), patches.size(), lone_points.size()};
  std::array<std::vector<bool>, 4> seen;
  for (std::size_t kind = 0; kind < sizes.size(); ++kind) seen[kind].resize(sizes[kind]);
  for (uint32_t index = 0; index < order.size(); ++index) {
    const auto kind = static_cast<std::size_t>(wireOrderKind(order[index]));
    const auto typed = wireTypedIndex(order[index]);
    if (seen[kind][typed]) throw std::invalid_argument("invalid compact wire typed index");
    seen[kind][typed] = true;
    const auto flags = primitiveFlags(index);
    if (((flags & kHasColdPath) != 0u) != (extra(index) != nullptr) || (index == 0 && (flags & kSameSource))) {
      throw std::invalid_argument("invalid compact wire primitive flags");
    }
  }
  if (cold) {
    uint32_t prior = 0;
    bool first = true;
    for (const auto& entry : cold->source_overrides) {
      if (entry.order_index >= order.size() || (!first && entry.order_index <= prior)
          || (primitiveFlags(entry.order_index) & kSameSource) || entry.source_path == UINT32_MAX) {
        throw std::invalid_argument("invalid compact wire source override");
      }
      first = false;
      prior = entry.order_index;
    }
  }
  if (cold && !cold->permutation.empty()) {
    std::vector<bool> visited(order.size());
    for (const auto index : cold->permutation) {
      if (visited[index]) throw std::invalid_argument("invalid compact wire permutation");
      visited[index] = true;
    }
  }
  if (!order.empty() && last_source_path != sourcePath(static_cast<uint32_t>(order.size() - 1))) {
    throw std::invalid_argument("invalid compact wire final source path");
  }
}

}  // namespace eccdb
