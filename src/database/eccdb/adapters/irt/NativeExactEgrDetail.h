// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <unordered_map>
#include <unordered_set>

#include "ExactEgr.hpp"
#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters::egr_detail {

struct ExactReader
{
  const PhysicalDesignService& physical;
  const irt::ExactEgrConfig& config;
  irt::ExactEgrDesignSpec spec;
  std::unordered_map<uint64_t, int8_t> indices;
  std::unordered_set<uint64_t> active_nets;
  int32_t bottom = 0;
  int32_t top = 0;

  void readFloorplan();
  void obstacle(TechLayerId layer, Rect rect, irt::ExactEgrObstacleClass cls);
  void readPins(DesignNetId id, irt::ExactEgrNetSpec& net, bool keep_shapes);
  void readMetal(DesignNetId id, irt::ExactEgrObstacleClass cls, bool fixed_only, irt::ExactEgrNetSpec* partial = nullptr);
  void readNets();
  void readObstacles();
};

}  // namespace eccdb::adapters::egr_detail
