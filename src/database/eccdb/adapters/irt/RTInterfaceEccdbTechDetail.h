// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "tech/TechStore.h"

namespace eccdb {
class DesignStore;
class LibraryStore;
}  // namespace eccdb

namespace irt {
class Database;
}

namespace irt::eccdb_detail {

struct EccdbLayerIndex
{
  uint32_t packed = 0;
  int32_t wrap_idx = -1;
  int32_t order = -1;
  bool routing = false;
  bool cut = false;
};

class EccdbLayerTable
{
 public:
  explicit EccdbLayerTable(const eccdb::TechStore& tech)
  {
    int32_t routing_idx = 0;
    int32_t cut_idx = 0;
    const auto& sequence = tech.layerSequence();
    uint32_t max_entity = 0;
    for (const auto layer : sequence) {
      max_entity = std::max(max_entity, static_cast<uint32_t>(entt::to_entity(layer.entity())));
    }
    _by_entity.resize(sequence.empty() ? 0u : static_cast<size_t>(max_entity) + 1u);
    for (int32_t order = 0; order < static_cast<int32_t>(sequence.size()); ++order) {
      const auto layer = sequence[static_cast<size_t>(order)];
      EccdbLayerIndex index;
      index.packed = static_cast<uint32_t>(layer.packed());
      index.order = order;
      if (tech.routingLayerStorage().contains(eccdb::TechRoutingLayerId{layer.entity()})) {
        index.routing = true;
        index.wrap_idx = routing_idx++;
      } else if (tech.cutLayerStorage().contains(eccdb::TechCutLayerId{layer.entity()})) {
        index.cut = true;
        index.wrap_idx = cut_idx++;
      }
      _by_entity[static_cast<size_t>(entt::to_entity(layer.entity()))] = index;
    }
    _routing_count = routing_idx;
    _cut_count = cut_idx;
  }

  [[nodiscard]] const EccdbLayerIndex* find(eccdb::TechLayerId layer) const
  {
    if (!layer) {
      return nullptr;
    }
    const auto entity = static_cast<size_t>(entt::to_entity(layer.entity()));
    if (entity >= _by_entity.size()) {
      return nullptr;
    }
    const auto& index = _by_entity[entity];
    return index.order < 0 || index.packed != static_cast<uint32_t>(layer.packed()) ? nullptr : &index;
  }

  [[nodiscard]] int32_t routingCount() const { return _routing_count; }

 private:
  std::vector<EccdbLayerIndex> _by_entity;
  int32_t _routing_count = 0;
  int32_t _cut_count = 0;
};

void wrapTechnology(Database& database, const eccdb::DesignStore& design, const eccdb::TechStore& tech, const eccdb::LibraryStore& library,
                    const EccdbLayerTable& layers);

}  // namespace irt::eccdb_detail
