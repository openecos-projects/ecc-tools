// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <memory>
#include <string>
#include <limits>
#include <type_traits>
#include <variant>
#include <vector>

#include "common/GeometryTypes.h"
#include "common/SymbolTable.h"
#include "design/DesignIds.h"
#include "design/Orientation.h"
#include "design/routing/component/ShapeHandle.h"
#include "design/routing/component/CompactWireBuffer.h"
#include "design/GeometryOwner.h"
#include "tech/TechIds.h"

namespace eccdb {

enum class DesignWireStatus : uint8_t
{
  kRouted,
  kFixed,
  kCover,
  kShield,
  kNoShield
};

struct DesignRouteShape;

struct DesignWire
{
  DesignNetId net;
  DesignWireStatus status = DesignWireStatus::kRouted;
  SymbolId shield_net = SymbolId::kInvalid;
  std::vector<uint32_t> order;
  std::vector<CompactRouteSegment> segments;
  std::vector<CompactRouteVia> vias;
  std::vector<CompactRoutePatch> patches;
  std::vector<DesignWirePoint> lone_points;
  std::unique_ptr<CompactWireColdData> cold;
  uint32_t next_source_path = 0;
  uint32_t last_source_path = UINT32_MAX;

  [[nodiscard]] bool segmentsInOrder() const noexcept
  {
    return order.size() == segments.size() && vias.empty() && patches.empty() && lone_points.empty()
           && (!cold || cold->permutation.empty());
  }
  [[nodiscard]] uint16_t primitiveFlags(uint32_t index) const;
  [[nodiscard]] uint32_t sourcePath(uint32_t index) const;
  [[nodiscard]] const DesignWirePathExtra* attributes(uint32_t index) const;
  [[nodiscard]] DesignRouteShape decode(DesignWireId wire, uint32_t index, uint32_t source) const;
  [[nodiscard]] bool deleted(uint32_t index) const;
  void setDeleted(uint32_t index, bool deleted);
  void store(uint32_t index, const DesignRouteShape& shape, std::optional<DesignWirePathExtra> attributes);
  void checkBufferBounds() const;
  void validateBuffers() const;

 private:
  [[nodiscard]] const CompactRouteExtra* extra(uint32_t index) const;
};

// A difference of two DBU coordinates can exceed the signed 32-bit range.
struct RouteTranslation
{
  DesignRouteShapeId shape;
  int64_t dx;
  int64_t dy;
};

struct DesignRouteSegment
{
  DesignWirePoint begin;
  DesignWirePoint end;
};

struct DesignRouteVia
{
  DesignWirePoint origin;
  DesignWireVia via;
  TechRoutingLayerId exit_layer;
};

struct DesignRoutePatch
{
  DesignWirePoint anchor;
  Rect rectangle;  // absolute coordinates; anchor is only a DEF emission hint
};

// A lone or virtual DEF point can carry syntax without manufacturing metal.
struct DesignRoutePoint
{
  DesignWirePoint point;
};

using DesignRouteGeometry = std::variant<DesignRouteSegment, DesignRouteVia, DesignRoutePatch, DesignRoutePoint>;

struct DesignRouteShape
{
  DesignWireId wire;
  TechRoutingLayerId layer;
  uint32_t flags = 0;  // DesignWirePathFlag; cold values are a separate component
  // Import boundary hint only. Editing may split this group into multiple NEW
  // paths. No points, ranges or topology are stored per path.
  uint32_t source_path = std::numeric_limits<uint32_t>::max();
  DesignRouteGeometry geometry;
};

inline GeometryShapeKind routeShapeKind(const DesignRouteShape& shape) noexcept
{
  return std::visit(
      [](const auto& geometry) {
        using Geometry = std::remove_cvref_t<decltype(geometry)>;
        if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
          return GeometryShapeKind::kSegment;
        } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
          return GeometryShapeKind::kVia;
        } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
          return GeometryShapeKind::kPatch;
        } else {
          return GeometryShapeKind::kPoint;
        }
      },
      shape.geometry);
}

// Optional per-Shape DEF attributes. Ordinary routed geometry needs no strings.
using DesignRouteShapeAttributes = DesignWirePathExtra;

namespace DesignNetGeometryFlag {
constexpr uint32_t kHasMask = 1u << 0;
constexpr uint32_t kHasShape = 1u << 1;
}  // namespace DesignNetGeometryFlag

struct DesignNetRectangle
{
  TechRoutingLayerId layer;
  Rect rectangle;
  DesignWireStatus route_status = DesignWireStatus::kRouted;
  uint32_t flags = 0;
  uint32_t mask = 0;
  std::string shield_net;
  std::string shape;
};

struct DesignNetPolygon
{
  TechRoutingLayerId layer;
  std::vector<Point> points;
  DesignWireStatus route_status = DesignWireStatus::kRouted;
  uint32_t flags = 0;
  uint32_t mask = 0;
  std::string shield_net;
  std::string shape;
};

struct DesignNetVia
{
  TechViaMasterId tech_via;
  DesignViaId design_via;
  std::vector<Point> origins;
  DesignOrientation orientation = DesignOrientation::kN;
  DesignWireStatus route_status = DesignWireStatus::kRouted;
  uint32_t flags = 0;
  uint32_t top_mask = 0;
  uint32_t cut_mask = 0;
  uint32_t bottom_mask = 0;
  std::string shield_net;
  std::string shape;
};

struct DesignNetShapeId
{
  uint64_t value = UINT64_MAX;

  constexpr explicit operator bool() const noexcept { return value != UINT64_MAX; }
  friend constexpr bool operator==(DesignNetShapeId, DesignNetShapeId) = default;
};

constexpr GeometryShapeKind netShapeKind(const DesignNetRectangle&) noexcept { return GeometryShapeKind::kRectangle; }
constexpr GeometryShapeKind netShapeKind(const DesignNetPolygon&) noexcept { return GeometryShapeKind::kPolygon; }
constexpr GeometryShapeKind netShapeKind(const DesignNetVia&) noexcept { return GeometryShapeKind::kNetVia; }

using DesignNetShape = std::variant<DesignNetRectangle, DesignNetPolygon, DesignNetVia>;

struct DesignNetGeometryRecord
{
  DesignNetShapeId id;
  DesignNetShape shape;
};

// Ordered source geometry owned directly by its SPECIALNET. Record IDs are
// local to the Net and remain stable when an earlier record is deleted.
struct DesignNetGeometry
{
  uint64_t next_shape_id = 0;
  std::vector<DesignNetGeometryRecord> shapes;
};

[[nodiscard]] inline GeometryOwner designWireOwner(DesignWireId id) noexcept
{
  return GeometryOwner::from(GeometryOwnerDomain::kDesignWire, id);
}

[[nodiscard]] inline GeometryOwner designNetOwner(DesignNetId id) noexcept
{
  return GeometryOwner::from(GeometryOwnerDomain::kDesignNet, id);
}

}  // namespace eccdb
