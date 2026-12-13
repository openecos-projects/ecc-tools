// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/fill/storage/DesignFillStorage.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

#include "tech/TechRegistry.h"
#include "design/routing/via/ViaReference.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/via_master/model/ViaMasterComponents.h"

namespace eccdb {

DesignFillId DesignFillStorage::createFill(DesignFill value)
{
  validateFill(value);
  if (_next_source_order == std::numeric_limits<uint64_t>::max()) {
    throw std::overflow_error("design fill source order is exhausted");
  }
  value.source_order = _next_source_order;
  const auto entity = _registry.create();
  const DesignFillId id{entity};
  try {
    _registry.emplace<DesignFill>(entity, std::move(value));
  } catch (...) {
    _registry.destroy(entity);
    throw;
  }
  ++_next_source_order;
  _design_registry.markGeometryChanged();
  return id;
}

void DesignFillStorage::updateFill(DesignFillId id, DesignFill value)
{
  ensureFill(id);
  validateFill(value);
  value.source_order = fill(id).source_order;
  _registry.replace<DesignFill>(id.entity(), std::move(value));
  _design_registry.markGeometryChanged();
}

bool DesignFillStorage::destroyFill(DesignFillId id)
{
  if (!contains(id)) {
    return false;
  }
  _registry.destroy(id.entity());
  _design_registry.markGeometryChanged();
  return true;
}

bool DesignFillStorage::contains(DesignFillId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignFill>(id.entity());
}

const DesignFill& DesignFillStorage::fill(DesignFillId id) const
{
  ensureFill(id);
  return _registry.get<const DesignFill>(id.entity());
}

std::vector<DesignFillId> DesignFillStorage::fills() const
{
  const auto& storage = _registry.storage<DesignFill>();
  std::vector<DesignFillId> result;
  result.reserve(storage.size());
  for (const auto [entity, value] : storage.reach()) {
    result.emplace_back(entity);
  }
  std::ranges::sort(result, {}, [&storage](DesignFillId id) { return storage.get(id.entity()).source_order; });
  return result;
}

uint32_t DesignFillStorage::fillCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignFill>().size());
}

void DesignFillStorage::rebuildSourceOrder()
{
  _next_source_order = 0;
  for (const auto [entity, fill] : _registry.view<const DesignFill>().each()) {
    if (fill.source_order == std::numeric_limits<uint64_t>::max()) {
      throw std::overflow_error("archived design fill source order overflow");
    }
    _next_source_order = std::max(_next_source_order, fill.source_order + 1);
  }
}

void DesignFillStorage::validateRestoredState() const
{
  uint64_t next = 0;
  for (const auto id : fills()) {
    const auto& value = fill(id);
    validateFill(value);
    if (value.source_order < next || value.source_order == std::numeric_limits<uint64_t>::max()) {
      throw std::invalid_argument("invalid archived design fill source order");
    }
    next = value.source_order + 1;
  }
}

void DesignFillStorage::validateFill(const DesignFill& value) const
{
  constexpr uint32_t kKnownFlags = DesignFillFlag::kOpc | DesignFillFlag::kHasMask;
  const auto& tech = _tech_registry.registry();
  const bool has_mask = (value.flags & DesignFillFlag::kHasMask) != 0u;
  if ((value.flags & ~kKnownFlags) != 0u || has_mask != (value.mask != 0u)) {
    throw std::invalid_argument("design fill mask and flags are inconsistent");
  }
  if (value.isVia()) {
    if (value.layer || !value.geometry.empty() || value.origins.empty() || value.mask > 999u
        || !detail::hasValidViaReference(_registry, tech, value.tech_via, value.design_via)) {
      throw std::invalid_argument("design VIA fill reference or geometry is invalid");
    }
    return;
  }
  if (!value.layer || value.geometry.empty() || !value.origins.empty()) {
    throw std::invalid_argument("design fill layer or geometry is invalid");
  }
  if (!tech.valid(value.layer.entity()) || !tech.all_of<TechLayerInfo>(value.layer.entity())) {
    throw std::invalid_argument("design fill references an invalid technology layer");
  }
  if (value.mask > 3u) {
    throw std::invalid_argument("design fill mask and flags are inconsistent");
  }
  for (const auto& polygon : value.geometry.polygons) {
    if (polygon.size() < 3) {
      throw std::invalid_argument("design fill polygon requires at least three points");
    }
  }
  for (const auto rectangle : value.geometry.rects) {
    if (!rectangle.hasArea()) {
      throw std::invalid_argument("design fill rectangle must have area");
    }
  }
}

void DesignFillStorage::ensureFill(DesignFillId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design fill id");
  }
}

}  // namespace eccdb
