// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <span>
#include <vector>

#include "common/PlanarGeometry.h"

namespace eccdb {

// Converts one LEF POLYGON with the same Boost.Polygon polygon_90 algorithm
// used by legacy iDB. This is a rectangle-only storage compatibility path;
// LEF-permitted 45-degree edges become Boost's deterministic staircase cover.
// Use native Polygon storage when the original boundary must be preserved.
[[nodiscard]] std::vector<Rect> decomposePolygonToRectangles(std::span<const Point> points);

// Rectangle-only consumers visit source rectangles first, then the cover of
// each polygon. The source geometry is never modified.
template <typename Visitor>
void forEachGeometryRect(const PlanarGeometry& geometry, Visitor&& visit)
{
  for (const auto& rect : geometry.rects) visit(rect);
  for (const auto& polygon : geometry.polygons) {
    for (const auto& rect : decomposePolygonToRectangles(polygon.points)) visit(rect);
  }
}

[[nodiscard]] std::vector<Rect> geometryRects(const PlanarGeometry& geometry);

}  // namespace eccdb
