// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/global/storage/DesignGlobalStorage.h"

#include <stdexcept>
#include <utility>

#include "design/floorplan/BoundaryValidation.h"

namespace eccdb {

bool DesignGlobalStorage::containsRoot() const noexcept
{
  return _registry.valid(_root.entity()) && _registry.all_of<DesignRoot>(_root.entity());
}

bool DesignGlobalStorage::hasInfo() const noexcept
{
  return containsRoot() && _registry.all_of<DesignInfo>(_root.entity());
}

const DesignInfo& DesignGlobalStorage::info() const
{
  if (!hasInfo()) {
    throw std::out_of_range("design information is absent");
  }
  return _registry.get<const DesignInfo>(_root.entity());
}

void DesignGlobalStorage::setInfo(DesignInfo info)
{
  validateInfo(info);
  _registry.emplace_or_replace<DesignInfo>(rootEntity(), std::move(info));
}

std::string_view DesignGlobalStorage::defVersion() const noexcept
{
  if (!containsRoot()) return {};
  const auto* version = _registry.try_get<const DesignDefVersion>(_root.entity());
  return version ? std::string_view(version->value) : std::string_view{};
}

void DesignGlobalStorage::setDefVersion(std::string value)
{
  if (value.empty()) {
    _registry.remove<DesignDefVersion>(rootEntity());
  } else {
    _registry.emplace_or_replace<DesignDefVersion>(rootEntity(), std::move(value));
  }
}

bool DesignGlobalStorage::hasDieArea() const noexcept
{
  return containsRoot() && _registry.all_of<DesignDieArea>(_root.entity());
}

const DesignDieArea& DesignGlobalStorage::dieArea() const
{
  if (!hasDieArea()) {
    throw std::out_of_range("design die area is absent");
  }
  return _registry.get<const DesignDieArea>(_root.entity());
}

std::span<const Point> DesignGlobalStorage::dieBoundary() const
{
  return dieArea().boundary;
}

Rect DesignGlobalStorage::dieBounds() const
{
  return pointBounds(dieBoundary());
}

void DesignGlobalStorage::setDieArea(DesignDieArea die_area)
{
  validateDesignOrthogonalBoundary(die_area.boundary, "design die area");
  _registry.emplace_or_replace<DesignDieArea>(rootEntity(), std::move(die_area));
  _design_registry.markGeometryChanged();
}

void DesignGlobalStorage::validateRestoredDieArea() const
{
  for (const auto [entity, area] : _registry.view<const DesignDieArea>().each()) {
    if (entity != _root.entity() || !containsRoot()) {
      throw std::runtime_error("binary die area is not owned by the design root");
    }
    validateDesignOrthogonalBoundary(area.boundary, "design die area");
  }
}

DesignEntity DesignGlobalStorage::rootEntity() const
{
  if (!containsRoot()) {
    throw std::logic_error("invalid design root id");
  }
  return _root.entity();
}

void DesignGlobalStorage::validateInfo(const DesignInfo& info)
{
  if (info.name.empty()) {
    throw std::invalid_argument("design name is required");
  }
  if (info.database_units_per_micron <= 0) {
    throw std::invalid_argument("design database units per micron must be positive");
  }
  if (info.divider_character.size() != 1u) {
    throw std::invalid_argument("design divider character must contain one character");
  }
  if (info.bus_bit_characters.size() != 2u) {
    throw std::invalid_argument("design bus bit characters must contain two characters");
  }
}

}  // namespace eccdb
