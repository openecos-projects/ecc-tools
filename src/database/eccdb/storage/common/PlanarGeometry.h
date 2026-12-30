// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <vector>

#include "common/Polygon.h"

namespace eccdb {

// Rectangles and polygons belonging to one group, such as a LEF layer clause.
struct PlanarGeometry
{
  std::vector<Rect> rects;
  std::vector<Polygon> polygons;

  [[nodiscard]] bool empty() const noexcept { return rects.empty() && polygons.empty(); }
};

}  // namespace eccdb
