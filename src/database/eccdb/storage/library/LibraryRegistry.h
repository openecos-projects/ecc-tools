// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <entt/entt.hpp>

#include "common/SymbolTable.h"

#include "library/common/LibraryTypes.h"

namespace eccdb {

// One registry owns all complete entities for one loaded cell library.
class LibraryRegistry
{
 public:
  using entity_type = LibraryEntity;
  using registry_type = entt::basic_registry<entity_type>;

  [[nodiscard]] registry_type& registry() noexcept { return _registry; }
  [[nodiscard]] const registry_type& registry() const noexcept { return _registry; }

  [[nodiscard]] SymbolTable& symbols() noexcept { return _symbols; }
  [[nodiscard]] const SymbolTable& symbols() const noexcept { return _symbols; }

 private:
  SymbolTable _symbols;
  registry_type _registry;
};

}  // namespace eccdb
