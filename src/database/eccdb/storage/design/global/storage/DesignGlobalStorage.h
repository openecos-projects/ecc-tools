// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <span>
#include <string_view>

#include "design/DesignRegistry.h"
#include "design/global/model/DesignGlobalComponents.h"

namespace eccdb {

class DesignGlobalStorage
{
 public:
  using registry_type = DesignRegistry::registry_type;

  DesignGlobalStorage(DesignRegistry& registry, DesignRootId root) : _design_registry(registry), _registry(registry.registry()), _root(root) {}

  [[nodiscard]] DesignRootId rootId() const noexcept { return _root; }
  [[nodiscard]] bool containsRoot() const noexcept;
  void rebindRoot(DesignRootId root) noexcept { _root = root; }

  [[nodiscard]] bool hasInfo() const noexcept;
  [[nodiscard]] const DesignInfo& info() const;
  void setInfo(DesignInfo info);
  [[nodiscard]] std::string_view defVersion() const noexcept;
  void setDefVersion(std::string value);

  [[nodiscard]] bool hasDieArea() const noexcept;
  [[nodiscard]] const DesignDieArea& dieArea() const;
  [[nodiscard]] std::span<const Point> dieBoundary() const;
  [[nodiscard]] Rect dieBounds() const;
  void setDieArea(DesignDieArea die_area);
  void validateRestoredDieArea() const;

 private:
  [[nodiscard]] DesignEntity rootEntity() const;
  static void validateInfo(const DesignInfo& info);

  DesignRegistry& _design_registry;
  registry_type& _registry;
  DesignRootId _root;
};

}  // namespace eccdb
