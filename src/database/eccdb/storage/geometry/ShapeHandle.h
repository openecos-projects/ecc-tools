// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstdint>

#include "geometry/GeometryEntity.h"

namespace eccdb {

struct ShapeHandle
{
  static constexpr uint32_t kOrderMask = (1u << 20) - 1;
  static constexpr uint32_t kGenerationMask = (1u << 12) - 1;
  static constexpr uint32_t kWireMask = (1u << 28) - 1;
  static constexpr uint64_t kWireTag = uint64_t{1} << 60;

  uint64_t raw = UINT64_MAX;

  constexpr ShapeHandle() noexcept = default;
  explicit constexpr ShapeHandle(uint64_t value) noexcept : raw(value) {}
  // Compatibility with clients that carry a raw shape ID across the design
  // boundary. Only registry handles may be passed to GeometryRegistry.
  ShapeHandle(GeometryShapeId id) noexcept : raw(id ? id.packed() : UINT64_MAX) {}
  explicit ShapeHandle(GeometryEntity entity) noexcept : ShapeHandle(GeometryShapeId{entity}) {}
  operator GeometryShapeId() const noexcept { return GeometryShapeId{entity()}; }

  [[nodiscard]] static constexpr ShapeHandle compactWire(uint32_t slot, uint32_t generation, uint32_t index) noexcept
  {
    if (slot > kWireMask || generation > kGenerationMask || index > kOrderMask) return {};
    return ShapeHandle{kWireTag | (uint64_t{slot} << 32) | (uint64_t{generation} << 20) | index};
  }

  [[nodiscard]] constexpr bool isCompactWire() const noexcept { return (raw >> 60) == 1; }
  [[nodiscard]] constexpr bool isRegistry() const noexcept { return (raw >> 60) == 0; }
  [[nodiscard]] constexpr uint32_t wireSlot() const noexcept { return (raw >> 32) & kWireMask; }
  [[nodiscard]] constexpr uint32_t wireGeneration() const noexcept { return (raw >> 20) & kGenerationMask; }
  [[nodiscard]] constexpr uint32_t orderIndex() const noexcept { return raw & kOrderMask; }
  [[nodiscard]] constexpr uint64_t packed() const noexcept { return raw; }
  [[nodiscard]] constexpr GeometryEntity entity() const noexcept { return static_cast<GeometryEntity>(raw); }
  explicit constexpr operator bool() const noexcept { return isRegistry() || isCompactWire(); }
  friend constexpr bool operator==(ShapeHandle, ShapeHandle) = default;
  friend bool operator==(ShapeHandle lhs, GeometryShapeId rhs) noexcept { return lhs == ShapeHandle{rhs}; }
};

static_assert(sizeof(ShapeHandle) == 8);

}  // namespace eccdb
