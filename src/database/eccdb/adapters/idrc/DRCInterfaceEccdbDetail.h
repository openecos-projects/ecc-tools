// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <entt/container/dense_map.hpp>

#include "tech/TechStore.h"

namespace eccdb {
class DesignStore;
}  // namespace eccdb

namespace idrc::eccdb_detail {

struct EccdbLayerIndex
{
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
    for (int32_t order = 0; order < static_cast<int32_t>(sequence.size()); ++order) {
      const auto layer = sequence[static_cast<size_t>(order)];
      EccdbLayerIndex index;
      index.order = order;
      const auto routing_id = eccdb::TechRoutingLayerId{layer.entity()};
      const auto cut_id = eccdb::TechCutLayerId{layer.entity()};
      if (tech.routingLayerStorage().contains(routing_id)) {
        index.routing = true;
        index.wrap_idx = routing_idx++;
      } else if (tech.cutLayerStorage().contains(cut_id)) {
        index.cut = true;
        index.wrap_idx = cut_idx++;
      }
      _by_entity.emplace(static_cast<uint32_t>(layer.packed()), index);
    }
  }

  [[nodiscard]] const EccdbLayerIndex* find(eccdb::TechLayerId layer) const
  {
    const auto it = _by_entity.find(static_cast<uint32_t>(layer.packed()));
    return it == _by_entity.end() ? nullptr : &it->second;
  }

  [[nodiscard]] int32_t routingWrapIdx(eccdb::TechRoutingLayerId layer) const
  {
    const auto* index = find(eccdb::TechLayerId{layer.entity()});
    return (index != nullptr && index->routing) ? index->wrap_idx : -1;
  }

 private:
  entt::dense_map<uint32_t, EccdbLayerIndex> _by_entity;
};

void wrapTechnology(const eccdb::DesignStore& design, const eccdb::TechStore& tech, const EccdbLayerTable& layers);

}  // namespace idrc::eccdb_detail
