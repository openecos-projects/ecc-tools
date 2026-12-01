// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <entt/container/dense_map.hpp>

#include "design/DesignRegistry.h"
#include "design/netlist/model/NetlistComponents.h"
#include "geometry/GeometryRegistry.h"

namespace eccdb {

class DesignRoutingStorage;
class LibraryRegistry;
class TechRegistry;

class DesignNetlistStorage
{
 public:
  using registry_type = DesignRegistry::registry_type;

  DesignNetlistStorage(DesignRegistry& design_registry, const TechRegistry& tech_registry, const LibraryRegistry& library_registry,
                       const DesignRoutingStorage& routing)
      : _design_registry(design_registry), _registry(design_registry.registry()), _tech_registry(tech_registry),
        _library_registry(library_registry), _routing(routing), _symbols(design_registry.symbols())
  {
  }

  [[nodiscard]] DesignInstanceId createInstance(DesignInstance instance, std::span<const Rect> region_bounds = {});
  void updateInstance(DesignInstanceId id, DesignInstance instance, std::span<const Rect> region_bounds = {});
  // Retarget same-name terminals without replacing their IDs or records.
  // Requires the same terminal names, directions and uses in both masters.
  void swapMasterCompatible(DesignInstanceId id, LibraryCellMasterId master);
  [[nodiscard]] bool destroyInstance(DesignInstanceId id);
  [[nodiscard]] bool contains(DesignInstanceId id) const;
  [[nodiscard]] DesignInstanceId findInstance(std::string_view name) const;
  [[nodiscard]] const DesignInstance& instance(DesignInstanceId id) const;
  // The returned view is invalidated when this instance's Pin storage changes.
  [[nodiscard]] std::span<const DesignInstancePinId> instancePins(DesignInstanceId id) const;
  [[nodiscard]] std::vector<DesignInstanceId> instances() const;

  // Callbacks must not mutate instance or instance-pin storage while it is
  // being visited. The callback receives the dense component values directly
  // and a non-owning view of the instance's ordered pin IDs.
  template <typename Function>
    requires std::invocable<Function&, DesignInstanceId, const DesignInstance&, std::span<const DesignInstancePinId>>
  void forEachInstance(Function&& function) const
  {
    const auto view = _registry.view<const DesignInstance, const DesignInstancePins>();
    view.each([&function](const auto entity, const DesignInstance& instance, const DesignInstancePins& pins) {
      std::invoke(function, DesignInstanceId{entity}, instance, std::span<const DesignInstancePinId>{pins.values});
    });
  }

  [[nodiscard]] bool contains(DesignInstancePinId id) const;
  [[nodiscard]] const DesignInstancePin& instancePin(DesignInstancePinId id) const;
  [[nodiscard]] DesignInstancePinId findInstancePin(DesignInstanceId instance, LibraryMasterTermId term) const;
  // Requires a live instance and library cache. Master-term membership/order
  // must remain unchanged after instance creation; missing names return null.
  [[nodiscard]] DesignInstancePinId findInstancePin(DesignInstanceId instance, std::string_view term_name) const;
  // The returned view is invalidated when this net's connectivity changes.
  [[nodiscard]] std::span<const DesignInstancePinId> instancePins(DesignNetId net) const;

  // OpenDB-aligned dbITerm spellings. The legacy InstancePin API remains a
  // source-compatible view of the same independent instance-term component.
  // Like dbITerm lookup by OID, requires a live Term entity from this storage.
  // The legacy instancePin accessor retains its checked-ID behavior.
  [[nodiscard]] const DesignInstanceTerm& instanceTerm(DesignInstanceTermId id) const
  {
    return uncheckedInstancePin(id);
  }
  [[nodiscard]] DesignInstanceTermId findInstanceTerm(DesignInstanceId instance, LibraryMasterTermId term) const
  {
    return findInstancePin(instance, term);
  }
  [[nodiscard]] DesignInstanceTermId findInstanceTerm(DesignInstanceId instance, std::string_view term_name) const
  {
    return findInstancePin(instance, term_name);
  }
  // Returns the stable Term component directly. The pointer remains valid
  // until this term itself is destroyed.
  [[nodiscard]] const DesignInstanceTerm* findInstanceTermData(DesignInstanceId instance, std::string_view term_name) const;
  [[nodiscard]] std::span<const DesignInstanceTermId> instanceTerms(DesignInstanceId instance) const
  {
    return instancePins(instance);
  }
  [[nodiscard]] std::span<const DesignInstanceTermId> instanceTerms(DesignNetId net) const { return instancePins(net); }

  template <typename Function>
    requires std::invocable<Function&, DesignInstanceTermId, const DesignInstanceTerm&>
  void forEachInstanceTerm(Function&& function) const
  {
    const auto view = _registry.view<const DesignInstanceTerm>();
    view.each([&function](const auto entity, const DesignInstanceTerm& term) {
      std::invoke(function, DesignInstanceTermId{entity}, term);
    });
  }

  // Callbacks must not mutate instance-term storage while it is being visited.
  template <typename Function>
    requires std::invocable<Function&, DesignInstancePinId, const DesignInstancePin&>
  void forEachInstancePin(Function&& function) const
  {
    forEachInstanceTerm(std::forward<Function>(function));
  }

  [[nodiscard]] DesignIoPinId createIoPin(DesignIoPin pin, std::vector<DesignBlockPinInput> pins = {});
  void updateIoPin(DesignIoPinId id, DesignIoPin pin);
  [[nodiscard]] bool destroyIoPin(DesignIoPinId id);
  [[nodiscard]] bool contains(DesignIoPinId id) const;
  [[nodiscard]] DesignIoPinId findIoPin(std::string_view name) const;
  [[nodiscard]] const DesignIoPin& ioPin(DesignIoPinId id) const;
  [[nodiscard]] std::vector<DesignIoPinId> ioPins() const;
  // The returned view is invalidated when this net's connectivity changes.
  [[nodiscard]] std::span<const DesignIoPinId> ioPins(DesignNetId net) const;

  // OpenDB-aligned dbBTerm spellings. The legacy IoPin API remains a
  // source-compatible view of the same block-term storage.
  [[nodiscard]] DesignBlockTermId createBlockTerm(DesignBlockTerm term, std::vector<DesignBlockPinInput> pins = {})
  {
    return createIoPin(std::move(term), std::move(pins));
  }
  void updateBlockTerm(DesignBlockTermId id, DesignBlockTerm term) { updateIoPin(id, std::move(term)); }
  [[nodiscard]] bool destroyBlockTerm(DesignBlockTermId id) { return destroyIoPin(id); }
  [[nodiscard]] DesignBlockTermId findBlockTerm(std::string_view name) const { return findIoPin(name); }
  [[nodiscard]] const DesignBlockTerm& blockTerm(DesignBlockTermId id) const { return ioPin(id); }
  [[nodiscard]] std::vector<DesignBlockTermId> blockTerms() const { return ioPins(); }
  [[nodiscard]] std::span<const DesignBlockTermId> blockTerms(DesignNetId net) const { return ioPins(net); }

  // Callbacks must not mutate IO-pin storage while it is being visited.
  template <typename Function>
  void forEachIoPin(Function&& function) const
  {
    const auto view = _registry.view<const DesignIoPin>();
    view.each([&function](const auto entity, const DesignIoPin& pin) {
      std::invoke(function, DesignIoPinId{entity}, pin);
    });
  }

  template <typename Function>
    requires std::invocable<Function&, DesignBlockTermId, const DesignBlockTerm&>
  void forEachBlockTerm(Function&& function) const
  {
    forEachIoPin(std::forward<Function>(function));
  }

  [[nodiscard]] bool contains(DesignBlockPinId id) const;
  [[nodiscard]] const DesignBlockPin& blockPin(DesignBlockPinId id) const;
  [[nodiscard]] GeometryRegistry& geometryRegistry() noexcept { return _design_registry.geometryRegistry(); }
  [[nodiscard]] const GeometryRegistry& geometryRegistry() const noexcept { return _design_registry.geometryRegistry(); }
  [[nodiscard]] const DesignPinRectangle& blockPinRectangle(GeometryShapeId id) const noexcept
  {
    return geometryRegistry().get<const DesignPinRectangle>(id);
  }
  [[nodiscard]] const DesignPinPolygon& blockPinPolygon(GeometryShapeId id) const noexcept
  {
    return geometryRegistry().get<const DesignPinPolygon>(id);
  }
  [[nodiscard]] const DesignPinVia& blockPinVia(GeometryShapeId id) const noexcept
  {
    return geometryRegistry().get<const DesignPinVia>(id);
  }
  // The returned view is invalidated when this block term's Pin storage changes.
  [[nodiscard]] std::span<const DesignBlockPinId> blockPins(DesignBlockTermId term) const;
  [[nodiscard]] DesignBlockPinId createBlockPin(DesignBlockTermId term, DesignBlockPinInput pin);
  void updateBlockPin(DesignBlockPinId id, DesignBlockPinInput pin);
  [[nodiscard]] bool destroyBlockPin(DesignBlockPinId id);
  // Atomically replaces a selected subset of a block term's physical ports.
  // The old BPin IDs in `retired` must belong to `term`; new IDs are returned
  // in input order. Unselected ports retain both identity and relative order.
  // All replacement geometry is staged before the old ports are retired, so
  // the final explicit/implicit PORT relation is validated as one state.
  [[nodiscard]] std::vector<DesignBlockPinId> replaceBlockPins(DesignBlockTermId term,
                                                                std::span<const DesignBlockPinId> retired,
                                                                std::vector<DesignBlockPinInput> replacements);

  // Callbacks must not mutate block-pin storage while it is being visited.
  template <typename Function>
    requires std::invocable<Function&, DesignBlockPinId, const DesignBlockPin&>
  void forEachBlockPin(DesignBlockTermId term, Function&& function) const
  {
    for (const auto pin : blockPins(term)) {
      std::invoke(function, pin, blockPin(pin));
    }
  }

  template <typename Function>
    requires std::invocable<Function&, DesignBlockPinId, const DesignBlockPin&>
  void forEachBlockPin(Function&& function) const
  {
    const auto view = _registry.view<const DesignBlockPin>();
    view.each([&function](const auto entity, const DesignBlockPin& pin) {
      std::invoke(function, DesignBlockPinId{entity}, pin);
    });
  }

  [[nodiscard]] DesignNetId createNet(DesignNet net);
  [[nodiscard]] DesignNetId createSpecialNet(DesignNet net);
  void updateNet(DesignNetId id, DesignNet net);
  [[nodiscard]] bool destroyNet(DesignNetId id);
  [[nodiscard]] bool contains(DesignNetId id) const;
  [[nodiscard]] bool isSpecialNet(DesignNetId id) const;
  [[nodiscard]] DesignNetId findNet(std::string_view name) const;
  [[nodiscard]] DesignNetId findRegularNet(std::string_view name) const;
  [[nodiscard]] DesignNetId findSpecialNet(std::string_view name) const;
  [[nodiscard]] const DesignNet& net(DesignNetId id) const;
  [[nodiscard]] std::vector<DesignNetId> nets() const;
  [[nodiscard]] std::vector<DesignNetId> regularNets() const;
  [[nodiscard]] std::vector<DesignNetId> specialNets() const;

  // These traversal APIs preserve the registry's dense order. They do not
  // sort by name and do not allocate an intermediate ID vector.
  template <typename Function>
    requires std::invocable<Function&, DesignNetId, const DesignNet&>
  void forEachRegularNet(Function&& function) const
  {
    const auto view = _registry.view<const DesignNet>(entt::exclude<DesignSpecialNet>);
    view.each([&function](const auto entity, const DesignNet& net) {
      std::invoke(function, DesignNetId{entity}, net);
    });
  }

  template <typename Function>
    requires std::invocable<Function&, DesignNetId, const DesignNet&>
  void forEachSpecialNet(Function&& function) const
  {
    const auto view = _registry.view<const DesignNet, const DesignSpecialNet>();
    view.each([&function](const auto entity, const DesignNet& net) {
      std::invoke(function, DesignNetId{entity}, net);
    });
  }
  void setNetOptions(DesignNetId net, DesignNetOptions options);
  [[nodiscard]] const DesignNetOptions* netOptions(DesignNetId net) const;
  // Empty aliases remove the optional provenance component. Names do not
  // participate in findNet() or either canonical name index.
  void setNetAliases(DesignNetId net, DesignNetAliases aliases);
  [[nodiscard]] const DesignNetAliases* netAliases(DesignNetId net) const;

  // Stored reverse links contain explicit connections. Resolve DEF
  // wildcard selectors on demand when reading effective connectivity.
  void addSpecialNetWildcard(DesignNetId net, std::string_view term_name);
  void clearSpecialNetWildcards(DesignNetId net);
  [[nodiscard]] const DesignSpecialNetWildcard* specialNetWildcard(DesignNetId net) const;
  [[nodiscard]] DesignNetId specialNetForInstancePin(DesignInstancePinId pin) const;
  void forEachConnectedInstancePin(DesignNetId net, const std::function<void(DesignInstancePinId)>& visitor) const;
  [[nodiscard]] std::vector<DesignInstancePinId> resolvedInstancePins(DesignNetId net) const;
  void rebuildSpecialNetWildcards();

  // Unchecked: IDs must be live in this storage. Moves an existing explicit
  // connection of the same kind. Caller guarantees valid MUSTJOIN connectivity.
  void connect(DesignInstancePinId pin, DesignNetId net);
  void disconnect(DesignInstancePinId pin);
  void disconnect(DesignInstancePinId pin, DesignNetId net);
  // Same connection contract as the instance-pin overload.
  void connect(DesignIoPinId pin, DesignNetId net);
  void disconnect(DesignIoPinId pin);
  void disconnect(DesignIoPinId pin, DesignNetId net);

  // Linear bulk primitives. IDs must be live; replacement arrays must be
  // unique. Replacement prepares target and affected source arrays before
  // changing connectivity. The other (regular/special) relation is preserved.
  void disconnectAll(DesignNetId net);
  void replaceConnections(DesignNetId net, std::span<const DesignInstanceTermId> instance_terms,
                          std::span<const DesignBlockTermId> block_terms);

  [[nodiscard]] bool referencesMaster(LibraryCellMasterId master) const;
  [[nodiscard]] bool referencesMasterTerm(LibraryMasterTermId term) const;
  [[nodiscard]] uint32_t instanceCount() const;
  [[nodiscard]] uint32_t instancePinCount() const;
  [[nodiscard]] uint32_t ioPinCount() const;
  [[nodiscard]] uint32_t blockPinCount() const;
  [[nodiscard]] uint32_t netCount() const;

  // Name indexes are derived acceleration data. Rebuild them after a direct
  // registry restore or rollback; they are intentionally not serialized.
  void rebuildNameIndexes();
  // Validate stored pin IDs and restore derived ordinals and counts.
  void validateRestoredInstancePins();

 private:
  [[nodiscard]] DesignNetId createNet(DesignNet net, bool special);
  void validateInstance(const DesignInstance& instance, std::span<const Rect> region_bounds, DesignInstanceId ignored = {}) const;
  void validateIoPin(const DesignIoPin& pin, DesignIoPinId ignored = {}) const;
  void validateBlockPin(const DesignBlockPinInput& pin) const;
  void validateBlockPinRelation(DesignBlockTermId term, const DesignBlockPinInput& pin, DesignBlockPinId ignored = {}) const;
  void validateBlockPinReplacement(DesignBlockTermId term,
                                   std::span<const DesignBlockPinId> retired,
                                   std::span<const DesignBlockPinInput> replacements) const;
  [[nodiscard]] DesignBlockPin materializeBlockPin(DesignBlockPinId id, DesignBlockTermId term, DesignBlockPinInput pin);
  void destroyBlockPinGeometry(const DesignBlockPin& pin) noexcept;
  [[nodiscard]] std::vector<GeometryShapeId> materializeInstanceRegionBounds(DesignInstanceId id, std::span<const Rect> region_bounds);
  void validateNet(const DesignNet& net, bool special, DesignNetId ignored = {}) const;
  void validateNetOptions(DesignNetId net, const DesignNetOptions& options) const;
  [[nodiscard]] bool instanceNameInUse(std::string_view name, DesignInstanceId ignored = {}) const;
  [[nodiscard]] bool ioPinNameInUse(std::string_view name, DesignIoPinId ignored = {}) const;
  [[nodiscard]] bool netNameInUse(std::string_view name, bool special, DesignNetId ignored = {}) const;
  void ensureInstance(DesignInstanceId id) const;
  void ensureInstancePin(DesignInstancePinId id) const;
  void ensureIoPin(DesignIoPinId id) const;
  void ensureBlockPin(DesignBlockPinId id) const;
  void ensureNet(DesignNetId id) const;
  [[nodiscard]] DesignInstancePin& uncheckedInstancePin(DesignInstancePinId id) noexcept;
  [[nodiscard]] const DesignInstancePin& uncheckedInstancePin(DesignInstancePinId id) const noexcept;

  DesignRegistry& _design_registry;
  registry_type& _registry;
  const TechRegistry& _tech_registry;
  const LibraryRegistry& _library_registry;
  const DesignRoutingStorage& _routing;
  SymbolTable& _symbols;
  struct WildcardOwner
  {
    DesignNetId net;
    uint64_t order;
  };
  entt::dense_map<SymbolId, std::vector<WildcardOwner>> _wildcards_by_name;
  uint64_t _wildcard_order = 0;
  uint32_t _instance_pin_count = 0;
  entt::dense_map<SymbolId, DesignInstanceId> _instance_names;
  entt::dense_map<SymbolId, DesignIoPinId> _io_pin_names;
  entt::dense_map<SymbolId, DesignNetId> _regular_net_names;
  entt::dense_map<SymbolId, DesignNetId> _special_net_names;
};

}  // namespace eccdb
