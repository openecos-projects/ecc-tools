// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include "design/hierarchy/HierarchyComponents.h"

namespace eccdb {

class DesignNetlistStorage;

// Opt-in hierarchy state, independent of flat DesignNetlistStorage.
namespace binary_v3 { class BinaryV3Archive; }

class DesignHierarchyStorage
{
 public:
  [[nodiscard]] DesignModuleId addModule(DesignModule module);
  [[nodiscard]] const DesignModule& module(DesignModuleId id) const { return _modules.at(id); }
  [[nodiscard]] std::size_t moduleCount() const noexcept { return _modules.size(); }
  [[nodiscard]] std::optional<DesignModuleId> top() const noexcept { return _top; }
  void setTop(DesignModuleId id);

  // Inserts the selected hierarchy using '/' for hierarchy paths and '[i]'
  // for bus bits. Existing flat objects are preserved on any failure.
  void flattenTo(DesignNetlistStorage& target) const;

 private:
  friend class binary_v3::BinaryV3Archive;
  std::vector<DesignModule> _modules;
  std::optional<DesignModuleId> _top;
};

}  // namespace eccdb
