// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once


#include "design/DesignRegistry.h"
#include "design/constraint/storage/DesignConstraintStorage.h"
#include "design/fill/storage/DesignFillStorage.h"
#include "design/floorplan/storage/DesignFloorplanStorage.h"
#include "design/netlist/storage/DesignInstanceSpatialIndex.h"
#include "design/global/storage/DesignGlobalStorage.h"
#include "design/guide/storage/DesignGuideStorage.h"
#include "design/netlist/storage/DesignNetlistStorage.h"
#include "design/pin_access/storage/DesignPinAccessStorage.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "library/LibraryRegistry.h"
#include "tech/TechRegistry.h"

namespace eccdb {

class BinaryDatabaseImporter;
namespace binary_v3 {
class BinaryV3Archive;
}

// Composition root for one physical design. Tech and Library registries are
// non-owning dependencies and must outlive this database. Instance terminals
// refer to their library terms by ID. Keep referenced definitions alive.
class DesignStore
{
 public:
  DesignStore(const TechRegistry& tech_registry, const LibraryRegistry& library_registry);
  DesignStore(const DesignStore&) = delete;
  DesignStore& operator=(const DesignStore&) = delete;
  DesignStore(DesignStore&&) = delete;
  DesignStore& operator=(DesignStore&&) = delete;

  // Borrowed mutable storage and raw registry references require caller
  // serialization. Service mutations hold writeGuard() for their duration.
  [[nodiscard]] auto writeGuard() { return _registry.writeGuard(); }
  [[nodiscard]] auto tryWriteGuard() { return _registry.tryWriteGuard(); }
  void waitForWriteTurn() const { _registry.waitForWriteTurn(); }
  [[nodiscard]] auto freezeReads() const { return _registry.freezeReads(); }

  [[nodiscard]] const TechRegistry& techRegistry() const noexcept { return _tech_registry; }
  [[nodiscard]] const LibraryRegistry& libraryRegistry() const noexcept { return _library_registry; }
  [[nodiscard]] DesignRegistry& designRegistry()
  {
    _registry.checkWritable();
    return _registry;
  }
  [[nodiscard]] const DesignRegistry& designRegistry() const noexcept { return _registry; }
  // Explicit semantic diagnostics for a restored design. Binary open skips this scan.
  void validate() const;

  [[nodiscard]] DesignRootId rootId() const noexcept { return _root; }

  [[nodiscard]] DesignGlobalStorage& globalStorage()
  {
    _registry.checkWritable();
    return _global;
  }
  [[nodiscard]] const DesignGlobalStorage& globalStorage() const noexcept { return _global; }
  [[nodiscard]] DesignFloorplanStorage& floorplanStorage()
  {
    _registry.checkWritable();
    return _floorplan;
  }
  [[nodiscard]] const DesignFloorplanStorage& floorplanStorage() const noexcept { return _floorplan; }
  [[nodiscard]] DesignNetlistStorage& netlistStorage()
  {
    _registry.checkWritable();
    return _netlist;
  }
  [[nodiscard]] const DesignNetlistStorage& netlistStorage() const noexcept { return _netlist; }
  [[nodiscard]] DesignRoutingStorage& routingStorage()
  {
    _registry.checkWritable();
    return _routing;
  }
  [[nodiscard]] const DesignRoutingStorage& routingStorage() const noexcept { return _routing; }
  [[nodiscard]] const DesignInstanceSpatialIndex& instanceIndex() const noexcept { return _instance_index; }
  [[nodiscard]] DesignGuideStorage& guideStorage()
  {
    _registry.checkWritable();
    return _guides;
  }
  [[nodiscard]] const DesignGuideStorage& guideStorage() const noexcept { return _guides; }
  [[nodiscard]] DesignPinAccessStorage& pinAccessStorage()
  {
    _registry.checkWritable();
    return _pin_access;
  }
  [[nodiscard]] const DesignPinAccessStorage& pinAccessStorage() const noexcept { return _pin_access; }
  [[nodiscard]] DesignConstraintStorage& constraintStorage()
  {
    _registry.checkWritable();
    return _constraints;
  }
  [[nodiscard]] const DesignConstraintStorage& constraintStorage() const noexcept { return _constraints; }
  [[nodiscard]] DesignFillStorage& fillStorage()
  {
    _registry.checkWritable();
    return _fills;
  }
  [[nodiscard]] const DesignFillStorage& fillStorage() const noexcept { return _fills; }

 private:
  friend class BinaryDatabaseImporter;
  friend class binary_v3::BinaryV3Archive;

  void resetForBinaryLoad();
  void bindBinaryLoadedRoot();

  const TechRegistry& _tech_registry;
  const LibraryRegistry& _library_registry;
  DesignRegistry _registry;
  DesignRootId _root;
  DesignGlobalStorage _global;
  DesignFloorplanStorage _floorplan;
  DesignRoutingStorage _routing;
  DesignNetlistStorage _netlist;
  DesignInstanceSpatialIndex _instance_index;
  DesignGuideStorage _guides;
  DesignPinAccessStorage _pin_access;
  DesignConstraintStorage _constraints;
  DesignFillStorage _fills;
};

}  // namespace eccdb
