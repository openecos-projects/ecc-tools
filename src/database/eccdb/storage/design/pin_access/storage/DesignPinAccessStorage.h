// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "design/DesignRegistry.h"
#include "design/pin_access/model/PinAccessComponents.h"

namespace eccdb {

class LibraryRegistry;
class TechRegistry;
class DesignNetlistStorage;

// Design-scope storage for TritonRoute/OpenDB-style pin-access data.  Library
// PORT candidates live once on DesignRoot; preferred selections are sparse
// entries attached to their owning DesignInstance.
class DesignPinAccessStorage
{
 public:
  using registry_type = DesignRegistry::registry_type;

  DesignPinAccessStorage(DesignRegistry& design_registry,
                         const TechRegistry& tech_registry,
                         const LibraryRegistry& library_registry,
                         const DesignNetlistStorage& netlist,
                         DesignRootId root)
      : _registry(design_registry.registry()),
        _tech_registry(tech_registry),
        _library_registry(library_registry),
        _netlist(netlist),
        _root(root)
  {
  }

  [[nodiscard]] DesignRootId rootId() const noexcept { return _root; }
  void rebindRoot(DesignRootId root) noexcept { _root = root; }

  [[nodiscard]] const DesignPinAccessCatalog* catalog() const;
  // Discard router-derived candidates and selections after routing tracks
  // change. Clears only PA components; entity identities remain unchanged.
  void invalidateAll() noexcept;
  // Validates references against the proposed candidate/selection state, then
  // publishes complete values for the explicitly listed owners.
  void replacePinAccess(DesignPinAccessUpdate update);

  // Master-port candidate points use master-local coordinates.  The group
  // index is an explicit ODB/TritonRoute pin-access index, not a vector slot.
  void setMasterPortCandidateGroup(LibraryMasterPortId master_port,
                                   uint32_t group_index,
                                   std::vector<DesignPinAccessPoint> points);
  [[nodiscard]] bool hasMasterPortCandidateGroup(LibraryMasterPortId master_port, uint32_t group_index) const;
  [[nodiscard]] std::span<const DesignPinAccessCandidateGroup> masterPortCandidateGroups(LibraryMasterPortId master_port) const;
  [[nodiscard]] const DesignPinAccessCandidateGroup& masterPortCandidateGroup(LibraryMasterPortId master_port,
                                                                                 uint32_t group_index) const;
  // A referenced candidate group cannot be removed until the corresponding
  // instance-pin preferences are cleared.
  [[nodiscard]] bool clearMasterPortCandidateGroup(LibraryMasterPortId master_port, uint32_t group_index);
  [[nodiscard]] bool clearMasterPortCandidateGroups(LibraryMasterPortId master_port);

  // Block-pin candidate points use block-absolute coordinates. Each ODB
  // dbBPin is an independent DesignBlockPin entity, so its groups are stored
  // directly on that entity instead of in a BTerm-side port-index table.
  void setBlockPinCandidateGroup(DesignBlockPinId pin,
                                 uint32_t group_index,
                                 std::vector<DesignPinAccessPoint> points);
  // Mirrors repeated dbAccessPoint::create(dbBPin*): points are appended in
  // call order and duplicate candidates are retained. The target candidate
  // group is created when it does not exist.
  void appendBlockPinCandidatePoints(DesignBlockPinId pin,
                                     uint32_t group_index,
                                     std::vector<DesignPinAccessPoint> points);
  [[nodiscard]] bool hasBlockPinCandidateGroup(DesignBlockPinId pin, uint32_t group_index) const;
  [[nodiscard]] std::span<const DesignPinAccessCandidateGroup> blockPinCandidateGroups(DesignBlockPinId pin) const;
  [[nodiscard]] const DesignPinAccessCandidateGroup& blockPinCandidateGroup(DesignBlockPinId pin,
                                                                               uint32_t group_index) const;
  [[nodiscard]] bool clearBlockPinCandidateGroup(DesignBlockPinId pin, uint32_t group_index);
  [[nodiscard]] bool clearBlockPinCandidateGroups(DesignBlockPinId pin);

  // Compatibility entry points for callers that still identify a dbBPin by
  // its dbBTerm and ordinal. They resolve the ordinal once through the
  // term's ordered block-pin IDs, then delegate to the direct BPin APIs.
  void setIoPinPortCandidateGroup(DesignBlockTermId pin,
                                  uint32_t port_index,
                                  uint32_t group_index,
                                  std::vector<DesignPinAccessPoint> points);
  // Mirrors repeated dbAccessPoint::create(dbBPin*): points are appended in
  // call order and duplicate candidates are retained. The target candidate
  // group is created when it does not exist.
  void appendIoPinPortCandidatePoints(DesignBlockTermId pin,
                                      uint32_t port_index,
                                      uint32_t group_index,
                                      std::vector<DesignPinAccessPoint> points);
  [[nodiscard]] bool hasIoPinPortCandidateGroup(DesignBlockTermId pin, uint32_t port_index, uint32_t group_index) const;
  [[nodiscard]] std::span<const DesignPinAccessCandidateGroup> ioPinPortCandidateGroups(DesignBlockTermId pin,
                                                                                            uint32_t port_index) const;
  [[nodiscard]] const DesignPinAccessCandidateGroup& ioPinPortCandidateGroup(DesignBlockTermId pin,
                                                                                uint32_t port_index,
                                                                                uint32_t group_index) const;
  [[nodiscard]] bool clearIoPinPortCandidateGroup(DesignBlockTermId pin, uint32_t port_index, uint32_t group_index);
  [[nodiscard]] bool clearIoPinPortCandidateGroups(DesignBlockTermId pin, uint32_t port_index);

  // A group selection belongs to an instance.  Setting a selection requires
  // at least one physical library port of that instance's master to carry the
  // requested group index in the root catalog.
  void setInstancePinAccessGroup(DesignInstanceId instance, uint32_t group_index);
  [[nodiscard]] std::optional<uint32_t> instancePinAccessGroup(DesignInstanceId instance) const;
  [[nodiscard]] bool clearInstancePinAccessGroup(DesignInstanceId instance);

  // Preferred entries are owned by a logical instance terminal.  Each entry
  // identifies one candidate by (master_port, group_index, point_index).
  void setPreferredInstancePinAccess(DesignInstanceTermId pin, std::vector<DesignPreferredPinAccessRef> preferences);
  [[nodiscard]] std::span<const DesignPreferredPinAccessRef> preferredInstancePinAccess(DesignInstanceTermId pin) const;
  [[nodiscard]] bool clearPreferredInstancePinAccess(DesignInstanceTermId pin);

  // Design-local VIA ownership is relevant when routing storage considers
  // deleting a DesignVia.
  [[nodiscard]] bool referencesDesignVia(DesignViaId via) const;
  [[nodiscard]] static bool referencesDesignVia(const registry_type& registry, DesignViaId via);
  [[nodiscard]] std::vector<DesignViaId> referencedDesignVias() const;

  // Run after direct EnTT/binary restoration.  Normal mutating APIs validate
  // their complete replacement values before committing them.
  void validateRestoredState() const;

 private:
  void ensureRoot() const;
  void ensureInstance(DesignInstanceId id) const;
  void ensureInstanceTerm(DesignInstanceTermId id) const;
  void ensureBlockTerm(DesignBlockTermId id) const;
  void ensureBlockPin(DesignBlockPinId id) const;
  void ensureMasterPort(LibraryMasterPortId id) const;

  void validateAccessPoint(const DesignPinAccessPoint& point) const;
  void validateCandidateGroups(const std::vector<DesignPinAccessCandidateGroup>& groups) const;
  void validateCatalog(const DesignPinAccessCatalog& catalog) const;
  void validateBlockPinGroups(DesignBlockPinId pin, const DesignBlockPinAccessGroups& groups) const;
  void validateInstanceGroup(DesignInstanceId instance, uint32_t group_index) const;
  void validatePreferences(DesignInstanceTermId pin, const std::vector<DesignPreferredPinAccessRef>& preferences) const;
  void validatePreferredAccess(DesignInstanceId instance, const DesignInstancePreferredPinAccess& preferences) const;

  [[nodiscard]] const DesignMasterPortPinAccessGroups* findMasterPortGroups(LibraryMasterPortId master_port) const;
  [[nodiscard]] DesignMasterPortPinAccessGroups* findMasterPortGroups(DesignPinAccessCatalog& catalog,
                                                                        LibraryMasterPortId master_port) const;
  [[nodiscard]] DesignBlockPinId blockPinAt(DesignBlockTermId pin, uint32_t port_index) const;
  [[nodiscard]] const DesignPinAccessCandidateGroup* findCandidateGroup(LibraryMasterPortId master_port,
                                                                          uint32_t group_index) const;
  [[nodiscard]] bool isCandidateGroupReferenced(LibraryMasterPortId master_port, uint32_t group_index) const;
  [[nodiscard]] bool isCandidateGroupSelectedByInstance(LibraryMasterPortId master_port, uint32_t group_index) const;
  [[nodiscard]] bool instanceHasCandidateGroup(DesignInstanceId instance, uint32_t group_index) const;
  [[nodiscard]] bool masterPortBelongsToInstancePin(LibraryMasterPortId master_port, DesignInstanceTermId pin) const;

  registry_type& _registry;
  const TechRegistry& _tech_registry;
  const LibraryRegistry& _library_registry;
  const DesignNetlistStorage& _netlist;
  DesignRootId _root;
};

}  // namespace eccdb
