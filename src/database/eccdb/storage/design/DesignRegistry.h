// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <entt/entt.hpp>

#include "common/SymbolTable.h"
#include "design/DesignAccess.h"
#include "design/common/DesignTypes.h"
#include "geometry/GeometryRegistry.h"

namespace eccdb {

class DesignInstanceSpatialIndex;

class DesignRegistry
{
 public:
  using entity_type = DesignEntity;
  using registry_type = entt::basic_registry<entity_type>;

  [[nodiscard]] registry_type& registry() noexcept { return _registry; }
  [[nodiscard]] const registry_type& registry() const noexcept { return _registry; }
  [[nodiscard]] GeometryRegistry& geometryRegistry() noexcept { return _geometry; }
  [[nodiscard]] const GeometryRegistry& geometryRegistry() const noexcept { return _geometry; }

  [[nodiscard]] auto writeGuard() { return DesignAccess::WriteGuard{_access}; }
  [[nodiscard]] auto tryWriteGuard() { return _access.tryWriteGuard(); }
  void waitForWriteTurn() const { _access.waitForWriteTurn(); }
  [[nodiscard]] auto freezeReads() const { return DesignAccess::ReadFreezeGuard{_access}; }
  void checkWritable() const { _access.checkWritable(); }
  void bindInstanceIndex(DesignInstanceSpatialIndex& index) noexcept { _instance_index = &index; }
  void markInstanceChanged(DesignInstanceId id) noexcept;
  [[nodiscard]] uint64_t instancesEpoch() const noexcept { return _instances_epoch; }

  // Geometry also depends on Design metadata, such as a Net's NDR width.
  // Keep one runtime revision for both routing and netlist edits.
  [[nodiscard]] uint64_t geometryEpoch() const noexcept { return _geometry_epoch; }
  void markGeometryChanged() noexcept { ++_geometry_epoch; }

  [[nodiscard]] SymbolTable& symbols() noexcept { return _symbols; }
  [[nodiscard]] const SymbolTable& symbols() const noexcept { return _symbols; }

 private:
  DesignAccess _access;
  DesignInstanceSpatialIndex* _instance_index = nullptr;
  uint64_t _instances_epoch = 1;
  SymbolTable _symbols;
  registry_type _registry;
  GeometryRegistry _geometry;
  uint64_t _geometry_epoch = 1;
};

}  // namespace eccdb
