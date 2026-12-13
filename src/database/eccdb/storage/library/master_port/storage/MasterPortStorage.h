// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "library/LibraryRegistry.h"
#include "library/master_port/model/MasterPortComponents.h"

namespace eccdb {

class TechRegistry;

class LibraryMasterPortStorage
{
 public:
  using registry_type = LibraryRegistry::registry_type;

  LibraryMasterPortStorage(LibraryRegistry& registry, const TechRegistry& tech_registry)
      : _registry(registry.registry()), _tech_registry(tech_registry)
  {
  }

  [[nodiscard]] LibraryMasterPortId createMasterPort(LibraryMasterTermId owner, LibraryMasterPort port = {});
  [[nodiscard]] bool contains(LibraryMasterPortId id) const;
  [[nodiscard]] LibraryMasterPortId findMasterPortById(uint32_t id) const;
  [[nodiscard]] std::vector<LibraryMasterPortId> masterPorts() const;
  [[nodiscard]] std::vector<LibraryMasterPortId> masterPorts(LibraryMasterTermId owner) const;
  [[nodiscard]] std::size_t masterPortCount() const;

  [[nodiscard]] const LibraryMasterPort& masterPort(LibraryMasterPortId id) const;
  [[nodiscard]] LibraryMasterTermId owner(LibraryMasterPortId id) const;
  [[nodiscard]] std::optional<Rect> boundingBox(LibraryMasterPortId id) const;
  void updateMasterPort(LibraryMasterPortId id, LibraryMasterPort port);
  [[nodiscard]] bool destroyMasterPort(LibraryMasterPortId id);

 private:
  friend class LibraryStore;
  void ensureMasterTerm(LibraryMasterTermId id) const;
  void ensureMasterPort(LibraryMasterPortId id) const;
  void validateMasterPort(const LibraryMasterPort& port) const;
  registry_type& _registry;
  const TechRegistry& _tech_registry;
};

}  // namespace eccdb
