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
  // A non-empty span replaces inline REGION bounds. Without a span, a
  // non-empty owner value replaces them and an empty value preserves them.
  void updateInstance(DesignInstanceId id, DesignInstance instance, std::span<const Rect> region_bounds = {});
  // Retarget same-name terminals without replacing their IDs or records.
  // Requires the same terminal names, directions and uses in both masters.
  void swapMasterCompatible(DesignInstanceId id, LibraryCellMasterId master);
  [[nodiscard]] bool destroyInstance(DesignInstanceId id);
  [[nodiscard]] bool contains(DesignInstanceId id) const;
  [[nodiscard]] DesignInstanceId findInstance(std::string_view name) const;
  [[nodiscard]] const DesignInstance& instance(DesignInstanceId id) const;
  // The returned view is invalidated when this instance's terminals change.
  [[nodiscard]] std::span<const DesignInstanceTermId> instanceTerms(DesignInstanceId id) const;
  [[nodiscard]] std::vector<DesignInstanceId> instances() const;

  // Callbacks must not mutate instance or instance-pin storage while it is
  // being visited. The callback receives the dense component values directly
  // and a non-owning view of the instance's ordered pin IDs.
  template <typename Function>
    requires std::invocable<Function&, DesignInstanceId, const DesignInstance&, std::span<const DesignInstanceTermId>>
  void forEachInstance(Function&& function) const
  {
    const auto view = _registry.view<const DesignInstance, const DesignInstanceTerms>();
    view.each([&function](const auto entity, const DesignInstance& instance, const DesignInstanceTerms& pins) {
      std::invoke(function, DesignInstanceId{entity}, instance, std::span<const DesignInstanceTermId>{pins.values});
    });
  }

  [[nodiscard]] bool contains(DesignInstanceTermId id) const;
  [[nodiscard]] const DesignInstanceTerm& instanceTerm(DesignInstanceTermId id) const;
  [[nodiscard]] DesignInstanceTermId findInstanceTerm(DesignInstanceId instance, LibraryMasterTermId term) const;
  // Requires a live instance and library cache. Master-term membership/order
  // must remain unchanged after instance creation; missing names return null.
  [[nodiscard]] DesignInstanceTermId findInstanceTerm(DesignInstanceId instance, std::string_view term_name) const;
  // The returned view is invalidated when this net's connectivity changes.
  [[nodiscard]] std::span<const DesignInstanceTermId> instanceTerms(DesignNetId net) const;

  // Returns the stable Term component directly. The pointer remains valid
  // until this term itself is destroyed.
  [[nodiscard]] const DesignInstanceTerm* findInstanceTermData(DesignInstanceId instance, std::string_view term_name) const;

  // Callbacks must not mutate instance terms while they are being visited.
  template <typename Function>
    requires std::invocable<Function&, DesignInstanceTermId, const DesignInstanceTerm&>
  void forEachInstanceTerm(Function&& function) const
  {
    const auto view = _registry.view<const DesignInstanceTerm>();
    view.each([&function](const auto entity, const DesignInstanceTerm& term) {
      std::invoke(function, DesignInstanceTermId{entity}, term);
    });
  }

  [[nodiscard]] DesignBlockTermId createBlockTerm(DesignBlockTerm pin, std::vector<DesignBlockPin> pins = {});
  void updateBlockTerm(DesignBlockTermId id, DesignBlockTerm pin);
  [[nodiscard]] bool destroyBlockTerm(DesignBlockTermId id);
  [[nodiscard]] bool contains(DesignBlockTermId id) const;
  [[nodiscard]] DesignBlockTermId findBlockTerm(std::string_view name) const;
  [[nodiscard]] const DesignBlockTerm& blockTerm(DesignBlockTermId id) const;
  [[nodiscard]] std::vector<DesignBlockTermId> blockTerms() const;
  // The returned view is invalidated when this net's connectivity changes.
  [[nodiscard]] std::span<const DesignBlockTermId> blockTerms(DesignNetId net) const;

  // Callbacks must not mutate block terms while they are being visited.
  template <typename Function>
    requires std::invocable<Function&, DesignBlockTermId, const DesignBlockTerm&>
  void forEachBlockTerm(Function&& function) const
  {
    const auto view = _registry.view<const DesignBlockTerm>();
    view.each([&function](const auto entity, const DesignBlockTerm& pin) {
      std::invoke(function, DesignBlockTermId{entity}, pin);
    });
  }

  [[nodiscard]] bool contains(DesignBlockPinId id) const;
  [[nodiscard]] const DesignBlockPin& blockPin(DesignBlockPinId id) const;
  // The returned view is invalidated when this block term's Pin storage changes.
  [[nodiscard]] std::span<const DesignBlockPinId> blockPins(DesignBlockTermId term) const;
  [[nodiscard]] DesignBlockPinId createBlockPin(DesignBlockTermId term, DesignBlockPin pin);
  void updateBlockPin(DesignBlockPinId id, DesignBlockPin pin);
  [[nodiscard]] bool destroyBlockPin(DesignBlockPinId id);
  // Atomically replaces a selected subset of a block term's physical ports.
  // The old BPin IDs in `retired` must belong to `term`; new IDs are returned
  // in input order. Unselected ports retain both identity and relative order.
  // All replacement geometry is staged before the old ports are retired, so
  // the final explicit/implicit PORT relation is validated as one state.
  [[nodiscard]] std::vector<DesignBlockPinId> replaceBlockPins(DesignBlockTermId term,
                                                                std::span<const DesignBlockPinId> retired,
                                                                std::vector<DesignBlockPin> replacements);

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
  [[nodiscard]] DesignNetId specialNetForInstanceTerm(DesignInstanceTermId pin) const;
  void forEachConnectedInstanceTerm(DesignNetId net, const std::function<void(DesignInstanceTermId)>& visitor) const;
  [[nodiscard]] std::vector<DesignInstanceTermId> resolvedInstanceTerms(DesignNetId net) const;
  void rebuildSpecialNetWildcards();

  // Unchecked: IDs must be live in this storage. Moves an existing explicit
  // connection of the same kind. Caller guarantees valid MUSTJOIN connectivity.
  void connect(DesignInstanceTermId pin, DesignNetId net);
  void disconnect(DesignInstanceTermId pin);
  void disconnect(DesignInstanceTermId pin, DesignNetId net);
  // Same connection contract as the instance-pin overload.
  void connect(DesignBlockTermId pin, DesignNetId net);
  void disconnect(DesignBlockTermId pin);
  void disconnect(DesignBlockTermId pin, DesignNetId net);

  // Linear bulk primitives. IDs must be live; replacement arrays must be
  // unique. Replacement prepares target and affected source arrays before
  // changing connectivity. The other (regular/special) relation is preserved.
  void disconnectAll(DesignNetId net);
  void replaceConnections(DesignNetId net, std::span<const DesignInstanceTermId> instance_terms,
                          std::span<const DesignBlockTermId> block_terms);

  [[nodiscard]] bool referencesMaster(LibraryCellMasterId master) const;
  [[nodiscard]] bool referencesMasterTerm(LibraryMasterTermId term) const;
  [[nodiscard]] uint32_t instanceCount() const;
  [[nodiscard]] uint32_t instanceTermCount() const;
  [[nodiscard]] uint32_t blockTermCount() const;
  [[nodiscard]] uint32_t blockPinCount() const;
  // A regular or special net with omitted conductors makes whole-design
  // collision checks and lossless routing export unsafe.
  [[nodiscard]] DesignNetId findUnmodeledRouting() const noexcept { return _unmodeled_routing; }
  [[nodiscard]] uint32_t netCount() const;

  // Name indexes are derived acceleration data. Rebuild them after a direct
  // registry restore or rollback; they are intentionally not serialized.
  void rebuildNameIndexes();
  // Ordinals and the live count are derived, including after rollback.
  void rebuildInstanceTerms();
  void validateRestoredInstanceTerms() const;
  void validateRestoredInstances() const;
  void validateRestoredBlockPins() const;

 private:
  // The connectivity service validates the complete retirement group under
  // the same write guard before entering these allocation-free finalizers.
  friend class ConnectivityService;
  friend class InstanceService;
  void createInstanceTerms(DesignInstanceId id, LibraryCellMasterId master, DesignInstanceTerms& terms);
  bool trySwapMasterCompatible(DesignInstanceId id, LibraryCellMasterId master);
  void replaceMasterTerms(DesignInstanceId id, LibraryCellMasterId master, bool preserve_pins,
                          const std::function<void()>& before_retire);
  void destroyDetachedInstance(DesignInstanceId id, std::span<const DesignInstanceTermId> terms) noexcept;
  void destroyDetachedNet(DesignNetId id) noexcept;
  [[nodiscard]] DesignNetId createNet(DesignNet net, bool special);
  void validateInstance(const DesignInstance& instance, DesignInstanceId ignored = {}) const;
  void validateBlockTerm(const DesignBlockTerm& pin, DesignBlockTermId ignored = {}) const;
  void validateBlockPin(const DesignBlockPin& pin) const;
  void validateBlockPinRelation(DesignBlockTermId term, const DesignBlockPin& pin, DesignBlockPinId ignored = {}) const;
  void validateBlockPinReplacement(DesignBlockTermId term,
                                   std::span<const DesignBlockPinId> retired,
                                   std::span<const DesignBlockPin> replacements) const;
  void validateNet(const DesignNet& net, bool special, DesignNetId ignored = {}) const;
  void validateNetOptions(DesignNetId net, const DesignNetOptions& options) const;
  [[nodiscard]] bool instanceNameInUse(std::string_view name, DesignInstanceId ignored = {}) const;
  [[nodiscard]] bool blockTermNameInUse(std::string_view name, DesignBlockTermId ignored = {}) const;
  [[nodiscard]] bool netNameInUse(std::string_view name, bool special, DesignNetId ignored = {}) const;
  void ensureInstance(DesignInstanceId id) const;
  void ensureInstanceTerm(DesignInstanceTermId id) const;
  void ensureBlockTerm(DesignBlockTermId id) const;
  void ensureBlockPin(DesignBlockPinId id) const;
  void ensureNet(DesignNetId id) const;
  [[nodiscard]] DesignInstanceTerm& uncheckedInstanceTerm(DesignInstanceTermId id) noexcept;
  [[nodiscard]] const DesignInstanceTerm& uncheckedInstanceTerm(DesignInstanceTermId id) const noexcept;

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
  entt::dense_map<SymbolId, DesignBlockTermId> _io_pin_names;
  // Protected nets cannot be deleted or lose the flag. A single witness
  // suffices for constant-time checks during interactive route previews.
  DesignNetId _unmodeled_routing;
  entt::dense_map<SymbolId, DesignNetId> _regular_net_names;
  entt::dense_map<SymbolId, DesignNetId> _special_net_names;
};

}  // namespace eccdb
