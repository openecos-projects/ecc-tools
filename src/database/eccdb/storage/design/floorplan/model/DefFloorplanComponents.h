// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "tech/layer/LayerGeometry.h"
#include "design/floorplan/model/FloorplanComponents.h"

namespace eccdb {

struct DesignPropertyDefinition
{
  std::string object_type;
  std::string name;
  DesignPropertyType type;
  std::optional<std::pair<double, double>> range;
  std::optional<double> number;
  std::optional<std::string> text;
  bool name_map_string = false;
};

struct DesignObjectProperties
{
  std::vector<DesignProperty> values;
};

struct DesignPinProperties
{
  std::string instance;
  std::string pin;
  DesignObjectProperties properties;
};

// Sparse DEF statements attached to the design root.
struct DefFloorplanExtensions
{
  std::vector<LayerGeometry> slots;
  std::vector<DesignPropertyDefinition> property_definitions;
  std::vector<DesignPinProperties> pin_properties;
};

}  // namespace eccdb
