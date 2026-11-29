// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "design/floorplan/model/FloorplanComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"

namespace eccdb {

struct DesignLayerShapes
{
  TechLayerId layer;
  std::vector<Rect> rectangles;
  std::vector<std::vector<Point>> polygons;
};

struct DesignLayerFillPolygons
{
  std::vector<std::vector<Point>> polygons;
};

struct DesignPolygonFill
{
  TechLayerId layer;
  bool opc = false;
  int mask = 0;
  DesignLayerFillPolygons geometry;
};

struct DesignViaFill
{
  TechViaMasterId tech_via;
  DesignViaId design_via;
  bool opc = false;
  int mask = 0;
  std::vector<Point> origins;
};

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
  std::vector<DesignLayerShapes> slots;
  std::vector<DesignPolygonFill> polygon_fills;
  std::vector<DesignViaFill> via_fills;
  std::vector<DesignPropertyDefinition> property_definitions;
  std::vector<DesignPinProperties> pin_properties;
};

}  // namespace eccdb
