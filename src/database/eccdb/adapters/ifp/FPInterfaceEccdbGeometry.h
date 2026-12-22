// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "adapters/common/PolygonRectDecomposer.h"
#include "service/geometry/PhysicalDesignService.h"

namespace ifp::eccdb_detail {

// iFP represents pin metal and obstructions as routing rectangles. Expand
// polygons only while visiting the source, after any placement transform.
template <typename Inspect>
eccdb::PhysicalGeometryVisitor routingRectangles(const eccdb::PhysicalDesignService& physical, Inspect inspect)
{
  return {
      .rectangle = [&physical, inspect](const eccdb::PhysicalLayerRect& rect) {
        if (physical.layerKind(rect.layer) == eccdb::GeometryLayerKind::kRouting) {
          inspect(rect);
        }
      },
      .polygon = [&physical, inspect](const eccdb::PhysicalLayerPolygon& polygon) {
        if (physical.layerKind(polygon.layer) != eccdb::GeometryLayerKind::kRouting) {
          return;
        }
        for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) {
          inspect(eccdb::PhysicalLayerRect{.layer = polygon.layer,
                                           .rectangle = rect,
                                           .source = polygon.source,
                                           .flags = polygon.flags,
                                           .mask = polygon.mask,
                                           .spacing = polygon.spacing,
                                           .design_rule_width = polygon.design_rule_width});
        }
      }};
}

}  // namespace ifp::eccdb_detail
