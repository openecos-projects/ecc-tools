// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <concepts>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "design/common/DesignGeometryValidation.h"
#include "design/geometry/DesignGeometryComponents.h"
#include "design/guide/model/GuideComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "design/via/component/ViaComponents.h"
#include "geometry/DomainGeometryComponents.h"

namespace eccdb {

using GeometryShapeHandle = ShapeHandle;

using DesignGeometryPayload = std::variant<std::monostate,
                                           DesignRouteShape,
                                           const DesignGeometryRectangle*,
                                           const DesignGeometryPolygon*,
                                           const DesignGeometryNetVia*,
                                           const GeometryRectangle*,
                                           const GeometryPolygon*,
                                           const GeometryBoundary*,
                                           const DesignPinRectangle*,
                                           const DesignPinPolygon*,
                                           const DesignPinVia*,
                                           const DesignViaRectangle*,
                                           const DesignViaPolygon*,
                                           const DesignRouteGuide*,
                                           const DesignTrackAssignmentShape*>;

struct DesignGeometryShapeView
{
  GeometryShapeHandle handle;
  GeometryShape metadata;
  DesignGeometryPayload payload;

  [[nodiscard]] bool valid() const noexcept { return metadata.kind != GeometryShapeKind::kInvalid && !std::holds_alternative<std::monostate>(payload); }
};

// Design-domain view/edit API over DesignRegistry's shared GeometryRegistry.
// Registry payloads are borrowed. Compact route payloads are decoded into
// the returned view, so both kinds can be read without allocating.
class DesignGeometryStorage
{
 public:
  using ViaLayerBoundsVisitor = DesignRoutingStorage::ViaLayerBoundsVisitor;

  explicit DesignGeometryStorage(DesignRoutingStorage& routing) noexcept : _routing(routing) {}

  [[nodiscard]] GeometryRegistry& registry() noexcept { return _routing.geometryRegistry(); }
  [[nodiscard]] const GeometryRegistry& registry() const noexcept { return _routing.geometryRegistry(); }
  [[nodiscard]] bool contains(ShapeHandle id) const noexcept
  {
    return id.isCompactWire() ? _routing.contains(id) : id.isRegistry() && registry().contains(id);
  }
  [[nodiscard]] GeometryOwner owner(ShapeHandle id) const noexcept;
  [[nodiscard]] GeometryShape metadata(ShapeHandle id) const;

  // Geometry edits share the routing storage revision. A caller can keep a
  // snapshot and detect stale GUI/query views without a transaction layer.
  [[nodiscard]] uint64_t geometryEpoch() const noexcept { return _routing.geometryEpoch(); }
  [[nodiscard]] bool dirtySince(uint64_t epoch) const noexcept { return geometryEpoch() != epoch; }

  [[nodiscard]] DesignGeometryShapeView shape(ShapeHandle id) const;
  // Layer metadata on generic owner shapes may be absent. Resolve the
  // canonical typed payload/owner rather than treating an invalid layer as M1.
  [[nodiscard]] TechLayerId effectiveLayer(ShapeHandle id) const;
  [[nodiscard]] Rect bounds(ShapeHandle id) const;
  // Compute a box without populating the per-shape Bounds cache.  Cold
  // derived indexes use this path so a full-chip rebuild does not materialize
  // a runtime component for every shape merely to copy its box into R-tree
  // nodes.
  [[nodiscard]] Rect boundsUncached(ShapeHandle id) const;
  // Resolves only placed VIA shapes. It visits canonical per-layer primitive
  // bounds without constructing a detached physical-geometry payload.
  [[nodiscard]] bool forEachViaLayerBounds(ShapeHandle id, const ViaLayerBoundsVisitor& visitor) const;
  [[nodiscard]] std::map<uint64_t, Rect> viaLayerEnvelopes(ShapeHandle id) const;
  [[nodiscard]] Rect localBounds(ShapeHandle id) const;
  [[nodiscard]] static Point placeBlockPinPoint(Point point, const DesignBlockPin& pin);
  void validateRestoredState() const;
  [[nodiscard]] std::vector<GeometryShapeId> shapes(GeometryOwner owner) const;

  // Replace a non-route payload in place. Relations and handle identity stay
  // unchanged; route edits retain their dedicated DEF-attribute API.
  template <typename Payload>
  void replaceShape(GeometryShapeId id, Payload value)
  {
    const auto write = _routing.designRegistry().writeGuard();
    if (!registry().has<Payload>(id)) throw std::invalid_argument("geometry payload type cannot change in place");
    validatePayload(value);
    registry().replace(id, std::move(value));
    notifyEdit(id);
  }
  // Wire IDs are projected from stable order slots. Standalone net IDs
  // can be borrowed directly from the owner's relation.
  [[nodiscard]] std::vector<GeometryShapeId> wireShapeIds(DesignWireId wire) const;
  [[nodiscard]] std::span<const GeometryShapeId> netShapeIds(DesignNetId net) const;
  [[nodiscard]] std::vector<GeometryShapeId> shapes(DesignNetId net) const;
  [[nodiscard]] std::vector<GeometryShapeId> query(DesignNetId net, Rect box) const;

  template <typename Function>
    requires std::invocable<Function&, GeometryShapeId, DesignGeometryShapeView>
  void forEachNetShape(DesignNetId net, Function&& function) const
  {
    for (const auto wire : _routing.wireIds(net)) {
      _routing.forEachShapeId(wire, [&](ShapeHandle id) { std::invoke(function, id, shape(id)); });
    }
    for (const auto id : netShapeIds(net)) std::invoke(function, id, shape(id));
  }

  template <typename Function>
    requires std::invocable<Function&, GeometryShapeId, DesignGeometryShapeView>
  void forEach(DesignNetId net, Function&& function) const
  {
    forEachNetShape(net, std::forward<Function>(function));
  }

  [[nodiscard]] ShapeHandle createRouteShape(DesignWireId wire, DesignRouteShape value,
                                                 std::optional<DesignRouteShapeAttributes> attributes = std::nullopt)
  {
    const auto write = _routing.designRegistry().writeGuard();
    return _routing.createShape(wire, std::move(value), std::move(attributes));
  }
  void updateRouteShape(ShapeHandle id, DesignRouteShape value,
                        std::optional<DesignRouteShapeAttributes> attributes = std::nullopt)
  {
    const auto write = _routing.designRegistry().writeGuard();
    _routing.updateShape(id, std::move(value), std::move(attributes));
  }
  // Replace the geometry in place while preserving the entity handle.  The
  // operation is the canonical edit boundary for GUI and router clients;
  // callers must not mutate a payload pointer returned by shape().
  void moveShape(ShapeHandle id, int32_t dx, int32_t dy);
  // Reorders traversal while preserving stable handles and GUI selections.
  void reorderWireShapes(DesignWireId wire, std::span<const GeometryShapeId> order);
  [[nodiscard]] bool destroy(ShapeHandle id);

  [[nodiscard]] GeometryShapeId appendNetShape(DesignNetId net, DesignNetRectangle value);
  [[nodiscard]] GeometryShapeId appendNetShape(DesignNetId net, DesignNetPolygon value);
  [[nodiscard]] GeometryShapeId appendNetShape(DesignNetId net, DesignNetVia value);
  void replaceNetShape(GeometryShapeId id, DesignNetRectangle value);
  void replaceNetShape(GeometryShapeId id, DesignNetPolygon value);
  void replaceNetShape(GeometryShapeId id, DesignNetVia value);

 private:
  [[nodiscard]] DesignNetGeometry& netGeometry(DesignNetId net);
  [[nodiscard]] static bool intersects(Rect lhs, Rect rhs) noexcept;
  [[nodiscard]] static Rect polygonBounds(const std::vector<Point>& points);
  [[nodiscard]] Rect viaBounds(const DesignGeometryNetVia& via) const;
  [[nodiscard]] Rect computeLocalBounds(ShapeHandle id) const;
  [[nodiscard]] GeometryShapeId createNetPayload(DesignNetId net, DesignGeometryRectangle value);
  [[nodiscard]] GeometryShapeId createNetPayload(DesignNetId net, DesignGeometryPolygon value);
  [[nodiscard]] GeometryShapeId createNetPayload(DesignNetId net, DesignGeometryNetVia value);

  template <typename Payload>
  static void validatePayload(const Payload& value)
  {
    if constexpr (std::is_same_v<Payload, GeometryBoundary>) {
      static_cast<void>(validateDesignOrthogonalBoundary(value.points, "design boundary"));
    } else if constexpr (requires { value.rectangle; }) {
      if (!value.rectangle.hasArea()) throw std::invalid_argument("geometry rectangle must have area");
    } else if constexpr (requires { value.points; }) {
      if (value.points.size() < 3u) throw std::invalid_argument("geometry has too few points");
    } else if constexpr (requires { value.box; }) {
      if (!value.box.isValid()) throw std::invalid_argument("geometry box is invalid");
    }
  }
  void notifyEdit(GeometryShapeId id);

  DesignRoutingStorage& _routing;
};

}  // namespace eccdb
