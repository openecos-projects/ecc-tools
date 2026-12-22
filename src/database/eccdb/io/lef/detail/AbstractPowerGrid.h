// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string>
#include <vector>

#include "geometry/PhysicalDesignService.h"

namespace eccdb::lef_export_detail {

struct AbstractSupply
{
  std::string name;
  DesignSignalUse use;
  TechLayerId layer;
  std::vector<Rect> stripes;
};

struct AbstractPowerGrid
{
  std::vector<AbstractSupply> pins;
  std::vector<TechRoutingLayerId> covered_layers;
  std::vector<PhysicalLayerRect> obstructions;
};

bool hasPlacedGeometry(const DesignBlockPin& pin);

AbstractPowerGrid abstractPowerGrid(const PhysicalDesignService& physical);

}  // namespace eccdb::lef_export_detail
