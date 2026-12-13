// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <entt/container/dense_map.hpp>

#include "design/DesignRegistry.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"

namespace eccdb {

class TechRegistry;

struct DesignRoutingArrayStatistics
{
  std::size_t count = 0;
  std::size_t capacity = 0;
  std::size_t element_size = 0;
  std::size_t capacity_bytes = 0;
  std::size_t allocation_usable_bytes = 0;
  std::size_t buffer_count = 0;
};

struct DesignRoutingStatistics
{
  // Canonical geometry and relation counts. Legacy fields below describe only
  // derived DEF projections and are retained for existing diagnostic clients.
  DesignRoutingArrayStatistics shapes;
  DesignRoutingArrayStatistics wire_shape_ids;
  DesignRoutingArrayStatistics paths;
  DesignRoutingArrayStatistics path_extras;
  DesignRoutingArrayStatistics points;
  DesignRoutingArrayStatistics vias;
  DesignRoutingArrayStatistics rectangles;
  std::size_t dynamic_string_capacity_bytes = 0;
};

class DesignRoutingStorage
{
 public:
  using registry_type = DesignRegistry::registry_type;
  // Called synchronously while canonical VIA geometry is borrowed. The
  // callback must not mutate the design or technology source records.
  using ViaLayerBoundsVisitor = std::function<void(TechLayerId, Rect)>;

  struct NetGeometryVisitor
  {
    // References borrow the current record from the Net's ordered geometry list.
    std::function<void(const DesignNetRectangle&)> rectangle;
    std::function<void(const DesignNetPolygon&)> polygon;
    std::function<void(const DesignNetVia&)> via;
  };

  DesignRoutingStorage(DesignRegistry& design_registry, const TechRegistry& tech_registry)
      : _design_registry(design_registry),
        _registry(design_registry.registry()),
        _tech_registry(tech_registry)
  {
  }

  [[nodiscard]] DesignViaId createVia(DesignVia via);
  void updateVia(DesignViaId id, DesignVia via);
  [[nodiscard]] bool destroyVia(DesignViaId id);
  [[nodiscard]] bool contains(DesignViaId id) const;
  [[nodiscard]] DesignViaId findVia(std::string_view name) const;
  [[nodiscard]] const DesignVia& via(DesignViaId id) const;
  [[nodiscard]] std::vector<DesignViaId> vias() const;

  [[nodiscard]] DesignNonDefaultRuleId createNonDefaultRule(DesignNonDefaultRule rule);
  void updateNonDefaultRule(DesignNonDefaultRuleId id, DesignNonDefaultRule rule);
  [[nodiscard]] bool destroyNonDefaultRule(DesignNonDefaultRuleId id);
  [[nodiscard]] bool contains(DesignNonDefaultRuleId id) const;
  [[nodiscard]] DesignNonDefaultRuleId findNonDefaultRule(std::string_view name) const;
  [[nodiscard]] const DesignNonDefaultRule& nonDefaultRule(DesignNonDefaultRuleId id) const;
  [[nodiscard]] std::vector<DesignNonDefaultRuleId> nonDefaultRules() const;

  [[nodiscard]] DesignWireId createWire(DesignWire wire);
  [[nodiscard]] DesignRouteShapeId createShape(DesignWireId wire, DesignRouteShape shape,
                                        std::optional<DesignRouteShapeAttributes> attributes = std::nullopt);
  void updateShape(DesignRouteShapeId id, DesignRouteShape shape,
                   std::optional<DesignRouteShapeAttributes> attributes = std::nullopt);
  [[nodiscard]] bool destroyShape(DesignRouteShapeId id);
  [[nodiscard]] bool contains(DesignRouteShapeId id) const noexcept;
  [[nodiscard]] DesignRouteShape shape(DesignRouteShapeId id) const;
  [[nodiscard]] const DesignRouteShapeAttributes* shapeAttributes(DesignRouteShapeId id) const;
  [[nodiscard]] static DesignRouteShapeId shapeHandle(DesignWireId wire, uint32_t index) noexcept;
  [[nodiscard]] static DesignWireId shapeWire(DesignRouteShapeId id) noexcept;
  [[nodiscard]] std::vector<DesignRouteShapeId> shapeIds(DesignWireId wire) const;
  [[nodiscard]] Rect shapeBoundingBox(DesignRouteShapeId id) const;
  [[nodiscard]] int32_t segmentWidth(const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) const;
  [[nodiscard]] std::string_view shieldNet(const DesignWire& wire) const noexcept
  {
    return _design_registry.symbols().view(wire.shield_net);
  }
  [[nodiscard]] std::string_view shieldNet(DesignWireId id) const { return shieldNet(wire(id)); }
  // For already constructed wire buffers, append the validated primitive with
  // no registry lookup or epoch update. createWire publishes the finished wire.
  void appendShape(DesignWire& wire, DesignRouteShape shape,
                   std::optional<DesignRouteShapeAttributes> attributes = std::nullopt) const;
  [[nodiscard]] std::optional<std::array<TechRoutingLayerId, 2>> viaRoutingLayers(TechViaMasterId tech_via,
                                                                               DesignViaId design_via) const;
  [[nodiscard]] Rect viaPlacementBounds(TechViaMasterId tech_via, DesignViaId design_via,
                                        Point origin, DesignOrientation orientation) const;
  // Expand one placed VIA shape into physical per-layer primitive bounds.
  // Returns false when the source has no resolved VIA geometry.
  [[nodiscard]] bool forEachViaLayerBounds(DesignRouteShapeId id, const ViaLayerBoundsVisitor& visitor, bool array_envelope = false) const;
  // Visit every SPECIALNET origin in source order. Envelope mode uses one
  // cut envelope for each generated VIA placement.
  [[nodiscard]] bool forEachViaLayerBounds(const DesignNetVia& via, const ViaLayerBoundsVisitor& visitor,
                                           bool envelope = false) const;
  // Derived BBox indexes use this revision to detect geometry edits.
  [[nodiscard]] uint64_t geometryEpoch() const noexcept { return _design_registry.geometryEpoch(); }
  void markGeometryChanged() noexcept { _design_registry.markGeometryChanged(); }
  template <typename Function>
  void forEachShapeId(DesignWireId id, Function&& function) const
  {
    const auto& wire = _registry.get<const DesignWire>(id.entity());
    const auto* permutation = wire.cold && !wire.cold->permutation.empty() ? &wire.cold->permutation : nullptr;
    for (uint32_t ordinal = 0; ordinal < wire.order.size(); ++ordinal) {
      const auto index = permutation ? (*permutation)[ordinal] : ordinal;
      if (!wire.deleted(index)) std::invoke(function, shapeHandle(id, index));
    }
  }

  // Each decoded payload and its attributes are borrowed for the duration of
  // the callback. Callbacks must not mutate wire storage.
  template <typename Function>
  void forEachShape(DesignWireId id, Function&& function) const
  {
    const auto& wire = _registry.get<const DesignWire>(id.entity());
    const auto* permutation = wire.cold && !wire.cold->permutation.empty() ? &wire.cold->permutation : nullptr;
    uint32_t source = 0;
    for (uint32_t ordinal = 0; ordinal < wire.order.size(); ++ordinal) {
      const auto index = permutation ? (*permutation)[ordinal] : ordinal;
      const auto flags = wire.primitiveFlags(index);
      if (permutation || !(flags & CompactRouteFlag::kSameSource)) source = wire.sourcePath(index);
      if (!(flags & CompactRouteFlag::kDeleted)) {
        std::invoke(function, shapeHandle(id, index), wire.decode(id, index, source), wire.attributes(index));
      }
    }
  }

  [[nodiscard]] bool destroyWire(DesignWireId id);
  [[nodiscard]] bool contains(DesignWireId id) const;
  [[nodiscard]] const DesignWire& wire(DesignWireId id) const;
  [[nodiscard]] std::vector<DesignWireId> wires() const;
  // Archive order preserves the order of Wires within each Net.
  [[nodiscard]] std::vector<DesignWireId> wiresInNetOrder() const;
  [[nodiscard]] std::vector<DesignWireId> wires(DesignNetId net) const;
  // The returned view is invalidated when this Net's Wire storage changes.
  [[nodiscard]] std::span<const DesignWireId> wireIds(DesignNetId net) const;

  // Callbacks must not mutate wire storage while it is being visited. This
  // preserves the net-local order without copying the indexed wire IDs.
  template <typename Function>
    requires std::invocable<Function&, DesignWireId, const DesignWire&>
  void forEachWire(DesignNetId net, Function&& function) const
  {
    for (const auto wire_id : wireIds(net)) {
      std::invoke(function, wire_id, _registry.get<const DesignWire>(wire_id.entity()));
    }
  }

  void rebuildWireIndex();
  void shrinkRoutingToFit();
  [[nodiscard]] DesignRoutingStatistics routingStatistics() const;
  void validateRestoredRoutingState() const;

  [[nodiscard]] DesignNetShapeId appendNetShape(DesignNetId net, DesignNetRectangle value);
  [[nodiscard]] DesignNetShapeId appendNetShape(DesignNetId net, DesignNetPolygon value);
  [[nodiscard]] DesignNetShapeId appendNetShape(DesignNetId net, DesignNetVia value);
  [[nodiscard]] bool destroyNetShape(DesignNetId net, DesignNetShapeId id);
  void clearNetGeometry(DesignNetId net);
  [[nodiscard]] std::span<const DesignNetGeometryRecord> netShapes(DesignNetId net) const;
  [[nodiscard]] const DesignNetGeometry* netGeometry(DesignNetId net) const;

  using NetWireShapeVisitor = std::function<void(DesignWireId, const DesignWire&, DesignRouteShapeId,
                                                const DesignRouteShape&, const DesignRouteShapeAttributes*)>;
  // Visit decoded Wire records and independent SPECIALNET clauses in source
  // order. Callback data is borrowed and the source may not be mutated.
  void forEachNetWireShape(DesignNetId net, const NetWireShapeVisitor& visitor) const;
  void forEachNetGeometry(DesignNetId net, const NetGeometryVisitor& visitor) const;

  [[nodiscard]] uint32_t viaCount() const;
  [[nodiscard]] uint32_t nonDefaultRuleCount() const;
  [[nodiscard]] uint32_t wireCount() const;

  [[nodiscard]] DesignRegistry& designRegistry() noexcept { return _design_registry; }
  [[nodiscard]] const DesignRegistry& designRegistry() const noexcept { return _design_registry; }

 private:
  friend class RoutingService;
  // Called only after the whole batch was checked under the context write guard.
  void applyTranslations(std::span<const RouteTranslation> moves) noexcept;

  template <class Payload>
  [[nodiscard]] DesignNetShapeId appendNetPayload(DesignNetId net, Payload value);
  void validateNetShape(const DesignNetRectangle& rectangle) const;
  void validateNetShape(const DesignNetPolygon& polygon) const;
  void validateNetShape(const DesignNetVia& via) const;
  void validateVia(const DesignVia& via, DesignViaId ignored = {}) const;
  void validateNonDefaultRule(const DesignNonDefaultRule& rule, DesignNonDefaultRuleId ignored = {}) const;
  void normalizeVia(TechRoutingLayerId layer, DesignRouteVia& via) const;
  void validateNetGeometry(DesignNetId net, const DesignNetGeometry& geometry) const;
  [[nodiscard]] bool viaNameInUse(std::string_view name, DesignViaId ignored = {}) const;
  [[nodiscard]] bool nonDefaultRuleNameInUse(std::string_view name, DesignNonDefaultRuleId ignored = {}) const;
  [[nodiscard]] bool referencesVia(DesignViaId id) const;
  void ensureVia(DesignViaId id) const;
  void ensureNonDefaultRule(DesignNonDefaultRuleId id) const;
  void ensureWire(DesignWireId id) const;
  [[nodiscard]] DesignWire& mutableWire(DesignWireId id);

  DesignRegistry& _design_registry;
  registry_type& _registry;
  const TechRegistry& _tech_registry;
  entt::dense_map<uint64_t, std::vector<DesignWireId>> _wires_by_net;
};

}  // namespace eccdb
