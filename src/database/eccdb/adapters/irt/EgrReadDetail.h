// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>

#include "FixedRouting.h"

namespace eccdb::adapters::egr_detail {

struct LayerGeometry
{
  bool horizontal;
  int32_t width;
  int32_t spacing;
  int32_t pitch;
};

inline LayerGeometry layerGeometry(const PhysicalDesignService& physical, TechRoutingLayerId id)
{
  const auto& layer = physical.routingLayer(id);
  const bool horizontal = layer.direction == TechRoutingDirection::kHorizontal;
  const auto width = (layer.flags & TechRoutingLayerFlag::kHasMinWidth) ? layer.min_width : layer.width;
  const auto spacing = physical.routingSpacing(id, width);
  auto pitch = horizontal ? layer.pitch_y : layer.pitch_x;
  if (pitch <= 0)
    pitch = horizontal ? layer.pitch_x : layer.pitch_y;
  if (pitch <= 0)
    pitch = std::max(1, width + spacing);
  return {horizontal, std::max(0, width), std::max(0, spacing), pitch};
}

inline bool isPad(LibraryCellMasterType type)
{
  return type >= LibraryCellMasterType::kPad && type <= LibraryCellMasterType::kPadAreaIo;
}

inline bool isBlock(LibraryCellMasterType type)
{
  return type >= LibraryCellMasterType::kBlock && type <= LibraryCellMasterType::kBlockSoft;
}

// Net-owned shapes are stored separately from wire paths.
template <typename Append, typename Via>
void visitNetGeometry(const PhysicalDesignService& physical, DesignNetId id, Append append, Via via)
{
  physical.design().routingStorage().forEachNetGeometry(
      id, {.rectangle = [&](const auto& shape) { append(TechLayerId{shape.layer.entity()}, shape.rectangle); },
           .polygon =
               [&](const auto& polygon) {
                 for (auto rect : decomposePolygonToRectangles(polygon.points))
                   append(TechLayerId{polygon.layer.entity()}, rect);
               },
           .via =
               [&](const auto& shape) {
                 for (auto origin : shape.origins)
                   via(PhysicalViaPlacement{
                       .tech_via = shape.tech_via, .design_via = shape.design_via, .origin = origin, .orientation = shape.orientation});
               }});
}

}  // namespace eccdb::adapters::egr_detail
