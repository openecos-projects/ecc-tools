// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "library/LibraryGeometry.h"

#include <stdexcept>

#include "common/PlanarGeometry.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/TechRegistry.h"

namespace eccdb {

namespace {

void validateLayer(const TechRegistry& tech_registry, TechLayerId layer)
{
  const auto& registry = tech_registry.registry();
  if (!layer || !registry.valid(layer.entity()) || !registry.all_of<TechLayerInfo>(layer.entity())) {
    throw std::invalid_argument("library geometry references an invalid tech layer");
  }
}

}  // namespace

void validateLibraryViaPlacements(const TechRegistry& tech_registry, std::span<const LibraryViaPlacement> placements)
{
  const auto& registry = tech_registry.registry();
  for (const auto& placement : placements) {
    if (!placement.via || !registry.valid(placement.via.entity())
        || !registry.all_of<TechViaMaster, TechViaGeometry>(placement.via.entity())) {
      throw std::invalid_argument("library geometry references an invalid tech via master");
    }
    if (!registry.get<const TechViaGeometry>(placement.via.entity()).bounding_box.hasArea()) {
      throw std::invalid_argument("library geometry references a via master without geometry");
    }
  }
}

void validateLibraryLayerGeometry(const TechRegistry& tech_registry, TechLayerId layer, const PlanarGeometry& geometry)
{
  validateLayer(tech_registry, layer);
  if (geometry.empty()) {
    throw std::invalid_argument("library LAYER clause must contain geometry");
  }
  for (const auto rect : geometry.rects) {
    if (!rect.hasArea()) {
      throw std::invalid_argument("library rectangle must have area");
    }
  }
  for (const auto& polygon : geometry.polygons) {
    polygon.validate();
  }
}

}  // namespace eccdb
